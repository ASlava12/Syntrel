package main

import (
	"bytes"
	"context"
	"crypto/tls"
	"crypto/x509"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"os/exec"
	"slices"
	"strconv"
	"strings"
	"time"
)

// Local integration only. Control and public TLS use distinct trust roots.
type control struct {
	proofs  map[string]proofUpdate
	Node    string
	Allowed []string
	Policy  string
	gw      *gateway
	bundles map[string]bundle
}
type bundle struct {
	Node       string
	Host       string
	Generation int64
	Chain      string
	Key        string
}

func (b bundle) pair() (*tls.Certificate, error) {
	pair, err := tls.X509KeyPair([]byte(b.Chain), []byte(b.Key))
	if err != nil {
		return nil, err
	}
	leaf, err := x509.ParseCertificate(pair.Certificate[0])
	if err != nil {
		return nil, err
	}
	// This pilot enrolls one exact DNS identity per site, never shared keys.
	if len(leaf.DNSNames) != 1 || leaf.DNSNames[0] != b.Host || strings.Contains(b.Host, "*") || len(leaf.IPAddresses)+len(leaf.URIs)+len(leaf.EmailAddresses) > 0 {
		return nil, errors.New("expected a single site identity")
	}
	pem, err := os.ReadFile("issuer.pem")
	if err != nil {
		return nil, err
	}
	roots := x509.NewCertPool()
	if !roots.AppendCertsFromPEM(pem) {
		return nil, errors.New("missing issuer")
	}
	intermediates := x509.NewCertPool()
	for _, raw := range pair.Certificate[1:] {
		cert, err := x509.ParseCertificate(raw)
		if err != nil {
			return nil, err
		}
		intermediates.AddCert(cert)
	}
	if _, err = leaf.Verify(x509.VerifyOptions{Roots: roots, Intermediates: intermediates, DNSName: b.Host}); err != nil {
		return nil, err
	}
	pair.Leaf = leaf
	return &pair, nil
}

func (c *control) restore(w *worker) error {
	for name, b := range c.bundles {
		if b.Host != name || b.Node != c.Node || b.Generation <= 0 {
			return errors.New("invalid delivery state")
		}
		if !slices.Contains(w.hosts, name) || !slices.Contains(c.Allowed, name) {
			continue
		}
		if w.certs[name] != nil {
			return errors.New("conflicting local and managed certificate")
		}
		pair, err := b.pair()
		if err != nil {
			// Keep the high-water mark but let the control endpoint accept
			// a replacement if the node was down past the expiry date.
			var invalid x509.CertificateInvalidError
			if errors.As(err, &invalid) && invalid.Reason == x509.Expired {
				continue
			}
			return err
		}
		w.certs[name] = pair
	}
	return nil
}

// The file is the commit point. If syncing the directory fails after rename,
// keep memory consistent with disk and report the uncertain durability.
func persist(path string, next any) (bool, error) {
	f, err := os.CreateTemp(".", ".delivery-*")
	if err != nil {
		return false, err
	}
	defer os.Remove(f.Name())
	err = json.NewEncoder(f).Encode(next)
	if err == nil {
		err = f.Sync()
	}
	if err = errors.Join(err, f.Close()); err != nil {
		return false, err
	}
	if err = os.Rename(f.Name(), path); err != nil {
		return false, err
	}
	return true, syncDirectory()
}
func syncDirectory() error {
	dir, err := os.Open(".")
	if err != nil {
		return err
	}
	return errors.Join(dir.Sync(), dir.Close())
}

func (c *control) decide(ctx context.Context, metadata map[string]any, change any) int {
	data, err := json.Marshal(map[string]any{"update": metadata, "proof": change})
	if err != nil {
		return 500
	}
	cmd := exec.CommandContext(ctx, c.Policy)
	cmd.Stdin = bytes.NewReader(append(data, '\n'))
	output, err := cmd.Output()
	if err != nil {
		return 503
	}
	status, err := strconv.Atoi(strings.TrimSpace(string(output)))
	if err != nil {
		return 503
	}
	return status
}

func (c *control) apply(ctx context.Context, b bundle) int {
	g := c.gw
	g.updates.Lock()
	defer g.updates.Unlock()
	g.mu.Lock()
	w := g.active
	g.mu.Unlock()
	if w == nil {
		return 503
	}
	prev := c.bundles[b.Host]
	metadata := map[string]any{"local": c.Node, "target": b.Node, "host": b.Host, "allowed": c.Allowed,
		"served": w.hosts, "current": prev.Generation, "incoming": b.Generation, "identical": prev == b}
	status := c.decide(ctx, metadata, nil)
	switch status {
	case 403, 409:
		return status
	case 204:
		if w.certs[b.Host] == nil || !time.Now().Before(w.certs[b.Host].Leaf.NotAfter) {
			return 422
		}
		if syncDirectory() != nil {
			return 503
		}
		return 204
	case 201:
	default:
		return 503
	}
	if prev.Generation == 0 && w.certs[b.Host] != nil {
		return 409
	}
	pair, err := b.pair()
	if err != nil {
		return 422
	}
	next := make(map[string]bundle, len(c.bundles)+1)
	for host, old := range c.bundles {
		next[host] = old
	}
	next[b.Host] = b
	committed, err := persist("delivery.json", next)
	if committed {
		g.mu.Lock()
		c.bundles = next
		w.certs[b.Host] = pair
		g.mu.Unlock()
	}
	if err != nil {
		return 503
	}
	return 201
}

func (c *control) ServeHTTP(out http.ResponseWriter, r *http.Request) {
	if r.Method != "PUT" || (r.URL.Path != "/certificate" && r.URL.Path != "/challenge") || r.URL.RawQuery != "" {
		out.WriteHeader(404)
		return
	}
	// Control traffic contains test private material. Never log the body.
	body := http.MaxBytesReader(out, r.Body, 1<<20)
	ctx, cancel := context.WithTimeout(r.Context(), 10*time.Second)
	defer cancel()
	if r.URL.Path == "/challenge" {
		data, err := io.ReadAll(body)
		if err != nil {
			out.WriteHeader(400)
			return
		}
		p, status := c.normalize(ctx, data)
		if status != 0 {
			out.WriteHeader(status)
			return
		}
		out.WriteHeader(c.challenge(ctx, p))
		return
	}
	decoder := json.NewDecoder(body)
	decoder.DisallowUnknownFields()
	var b bundle
	if decoder.Decode(&b) != nil || decoder.Decode(new(any)) != io.EOF {
		out.WriteHeader(400)
		return
	}
	out.WriteHeader(c.apply(ctx, b))
}

func (c *control) listen(path string) (net.Listener, error) {
	config, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	if json.Unmarshal(config, c) != nil || c.Node == "" || len(c.Allowed) == 0 || c.Policy == "" {
		return nil, errors.New("invalid node settings")
	}
	pair, err := tls.LoadX509KeyPair("node.pem", "node.key")
	if err != nil {
		return nil, err
	}
	coordinator, err := os.ReadFile("coordinator.pem")
	if err != nil {
		return nil, err
	}
	roots := x509.NewCertPool()
	if !roots.AppendCertsFromPEM(coordinator) {
		return nil, errors.New("invalid coordinator identity")
	}
	raw, err := os.ReadFile("delivery.json")
	if err == nil {
		if json.Unmarshal(raw, &c.bundles) != nil || c.bundles == nil {
			return nil, errors.New("invalid delivery state")
		}
	} else if !errors.Is(err, os.ErrNotExist) {
		return nil, err
	}
	if err = c.loadProofs(); err != nil {
		return nil, err
	}
	if err = c.restore(c.gw.active); err != nil {
		return nil, fmt.Errorf("restore: %w", err)
	}
	return tls.Listen("tcp4", "127.0.0.1:0", &tls.Config{
		Certificates: []tls.Certificate{pair}, ClientCAs: roots, ClientAuth: tls.RequireAndVerifyClientCert,
		MinVersion: tls.VersionTLS13, SessionTicketsDisabled: true,
	})
}
