// Local transport for the Syntrel pilot. All site selection runs in worker.lsyn.
package main

import (
	"bufio"
	"context"
	"crypto/tls"
	"crypto/x509"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"os"
	"os/exec"
	"os/signal"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"
)

type request struct {
	Managed bool        `json:"managed"`
	Proof   *proofValue `json:"proof,omitempty"`
	Host    string      `json:"host"`
	Path    string      `json:"path"`
}
type reply struct {
	Owners []string `json:"owners"`
	Hosts  []string `json:"hosts"`
	Status int      `json:"status"`
	Body   string   `json:"body"`
}
type worker struct {
	owners map[string]string
	hosts  []string
	certs  map[string]*tls.Certificate
	cmd    *exec.Cmd
	input  io.WriteCloser
	output *bufio.Reader
	// One request and one reply per turn, even if a client disconnects.
	turn   chan struct{}
	leases sync.WaitGroup
	failed bool
}

func (w *worker) exchange(q *request) (reply, error) {
	if w.failed {
		return reply{}, errors.New("worker unavailable")
	}
	timer := time.AfterFunc(10*time.Second, func() { w.cmd.Process.Kill() })
	defer timer.Stop()
	var r reply
	var err error
	if q != nil {
		err = json.NewEncoder(w.input).Encode(q)
	}
	if err == nil {
		var line []byte
		line, err = w.output.ReadBytes('\n')
		if err == nil {
			err = json.Unmarshal(line, &r)
		}
	}
	if err != nil {
		w.failed = true
		w.cmd.Process.Kill()
	}
	return r, err
}

func (w *worker) close() {
	w.leases.Wait()
	w.input.Close()
	timer := time.AfterFunc(5*time.Second, func() { w.cmd.Process.Kill() })
	defer timer.Stop()
	w.cmd.Wait()
}

// Operator-only key material. The worker receives no certificate data via IPC.
func certificates(path string, hosts []string) (map[string]*tls.Certificate, error) {
	if path == "" {
		return nil, nil
	}
	raw, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	var entries []struct{ Host, Chain, Key string }
	if err = json.Unmarshal(raw, &entries); err != nil {
		return nil, err
	}
	approved := make(map[string]bool)
	for _, host := range hosts {
		approved[host] = true
	}
	result := make(map[string]*tls.Certificate)
	for _, entry := range entries {
		if !approved[entry.Host] || result[entry.Host] != nil {
			return nil, errors.New("unknown or duplicate TLS host")
		}
		pair, err := tls.LoadX509KeyPair(entry.Chain, entry.Key)
		if err != nil {
			return nil, err
		}
		leaf, err := x509.ParseCertificate(pair.Certificate[0])
		if err != nil {
			return nil, err
		}
		now := time.Now()
		if now.Before(leaf.NotBefore) || !now.Before(leaf.NotAfter) || leaf.VerifyHostname(entry.Host) != nil {
			return nil, errors.New("certificate time or hostname mismatch")
		}
		pair.Leaf = leaf
		result[entry.Host] = &pair
	}
	return result, nil
}

func (g *gateway) certificate(hello *tls.ClientHelloInfo) (*tls.Certificate, error) {
	g.mu.Lock()
	defer g.mu.Unlock()
	if g.active != nil {
		cert := g.active.certs[strings.ToLower(hello.ServerName)]
		if cert != nil && time.Now().Before(cert.Leaf.NotAfter) {
			return cert, nil
		}
	}
	return nil, errors.New("no active certificate for SNI")
}

func start(binary, manifest, tlsFile string) (*worker, error) {
	cmd := exec.Command(binary, manifest)
	cmd.Stderr = os.Stderr
	in, err := cmd.StdinPipe()
	if err != nil {
		return nil, err
	}
	out, err := cmd.StdoutPipe()
	if err != nil {
		in.Close()
		return nil, err
	}
	if err = cmd.Start(); err != nil {
		return nil, err
	}
	w := &worker{cmd: cmd, input: in, output: bufio.NewReader(out), turn: make(chan struct{}, 1)}
	r, err := w.exchange(nil)
	if err != nil || r.Status != 0 || r.Body != "ready" {
		w.close()
		return nil, errors.New("worker rejected configuration or failed to start")
	}
	if len(r.Owners) != len(r.Hosts) {
		w.close()
		return nil, errors.New("invalid host bindings")
	}
	w.owners = make(map[string]string)
	for i, host := range r.Hosts {
		w.owners[host] = r.Owners[i]
	}
	w.hosts = r.Hosts
	w.certs, err = certificates(tlsFile, r.Hosts)
	if err != nil {
		w.close()
		return nil, err
	}
	return w, nil
}

type gateway struct {
	control *control
	updates sync.Mutex
	mu      sync.Mutex
	active  *worker
}

func (g *gateway) route(ctx context.Context, q request, secure bool) (reply, error) {
	g.mu.Lock()
	w := g.active
	if w == nil {
		g.mu.Unlock()
		return reply{}, errors.New("shutting down")
	}
	if secure && w.certs[q.Host] == nil {
		g.mu.Unlock()
		return reply{Status: 421}, nil
	}
	w.leases.Add(1)
	g.mu.Unlock()
	defer w.leases.Done()
	select {
	case w.turn <- struct{}{}:
		defer func() { <-w.turn }()
		if err := ctx.Err(); err != nil {
			return reply{}, err
		}
		if g.control != nil {
			q.Managed = true
			if strings.HasPrefix(q.Path, "/.well-known/acme-challenge/") {
				g.mu.Lock()
				q.Proof = g.control.lookup(w, q.Host, time.Now().Unix())
				g.mu.Unlock()
			}
		}
		return w.exchange(&q)
	case <-ctx.Done():
		return reply{}, ctx.Err()
	}
}

func (g *gateway) stop() {
	g.updates.Lock()
	defer g.updates.Unlock()
	g.mu.Lock()
	old := g.active
	g.active = nil
	g.mu.Unlock()
	old.close()
}

func (g *gateway) ServeHTTP(out http.ResponseWriter, r *http.Request) {
	if r.Method != "GET" && r.Method != "HEAD" {
		out.Header().Set("Allow", "GET, HEAD")
		out.WriteHeader(405)
		return
	}
	if r.ContentLength != 0 || r.URL.IsAbs() || r.URL.Host != "" {
		out.WriteHeader(400)
		return
	}
	host := r.Host
	if h, p, err := net.SplitHostPort(host); err == nil {
		if _, err = strconv.ParseUint(p, 10, 16); err != nil {
			out.WriteHeader(400)
			return
		}
		host = h
	}
	ctx, cancel := context.WithTimeout(r.Context(), 10*time.Second)
	defer cancel()
	host = strings.ToLower(host)
	if r.TLS != nil && strings.ToLower(r.TLS.ServerName) != host {
		out.WriteHeader(421)
		return
	}
	response, err := g.route(ctx, request{Host: host, Path: r.URL.EscapedPath()}, r.TLS != nil)
	if err != nil {
		out.WriteHeader(503)
		return
	}
	switch response.Status {
	case 200, 404, 421:
	default:
		out.WriteHeader(502)
		return
	}
	out.Header().Set("Content-Type", "text/plain; charset=utf-8")
	out.Header().Set("Content-Length", strconv.Itoa(len(response.Body)))
	out.Header().Set("Cache-Control", "no-store")
	out.WriteHeader(response.Status)
	if r.Method == "GET" {
		io.WriteString(out, response.Body)
	}
}

func main() {
	if len(os.Args) < 3 || len(os.Args) > 5 {
		log.Fatal("usage: edge WORKER MANIFEST [CERTIFICATES [CONTROL]]")
	}
	tlsFile := ""
	if len(os.Args) >= 4 {
		tlsFile = os.Args[3]
	}
	signals := make(chan os.Signal, 4)
	signal.Notify(signals, syscall.SIGHUP, syscall.SIGTERM, os.Interrupt)
	ln, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		log.Fatal(err)
	}
	first, err := start(os.Args[1], os.Args[2], tlsFile)
	if err != nil {
		log.Fatal(err)
	}
	g := &gateway{active: first}
	server := &http.Server{Handler: g, ReadHeaderTimeout: 5 * time.Second, WriteTimeout: 25 * time.Second, IdleTimeout: 30 * time.Second}
	done := make(chan error, 3)
	addresses := ln.Addr().String()
	var secure net.Listener
	if tlsFile != "" {
		secure, err = net.Listen("tcp4", "127.0.0.1:0")
		if err != nil {
			g.stop()
			log.Fatal(err)
		}
		addresses += " " + secure.Addr().String()

	}
	ctrl := &control{gw: g}
	var admin *http.Server
	if len(os.Args) == 5 {
		private, err := ctrl.listen(os.Args[4])
		if err != nil {
			g.stop()
			log.Fatal(err)
		}
		g.control = ctrl
		addresses += " " + private.Addr().String()
		admin = &http.Server{Handler: ctrl, ReadTimeout: 10 * time.Second, WriteTimeout: 15 * time.Second, IdleTimeout: 10 * time.Second}
		go func() { done <- admin.Serve(private) }()
	}
	if secure != nil {
		config := &tls.Config{GetCertificate: g.certificate, MinVersion: tls.VersionTLS12, SessionTicketsDisabled: true}
		go func() { done <- server.Serve(tls.NewListener(secure, config)) }()
	}
	go func() { done <- server.Serve(ln) }()
	fmt.Println("ready", addresses)
	for {
		select {
		case err := <-done:
			g.stop()
			log.Fatal(err)
		case sig := <-signals:
			if sig == syscall.SIGHUP {
				next, err := start(os.Args[1], os.Args[2], tlsFile)
				if err != nil {
					fmt.Println("rejected")
					continue
				}
				g.updates.Lock()
				if err = ctrl.restore(next); err != nil {
					g.updates.Unlock()
					next.close()
					fmt.Println("rejected")
					continue
				}
				g.mu.Lock()
				old := g.active
				g.active = next
				g.mu.Unlock()
				g.updates.Unlock()
				fmt.Println("reloaded")
				old.close()
				continue
			}
			ctx, cancel := context.WithTimeout(context.Background(), 25*time.Second)
			if admin != nil && admin.Shutdown(ctx) != nil {
				admin.Close()
			}
			if server.Shutdown(ctx) != nil {
				server.Close()
			}
			cancel()
			g.stop()
			return
		}
	}
}
