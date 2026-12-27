// Local Pebble integration client. Only the temporary test directory holds state.
package main

import (
	"bufio"
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"encoding/json"
	"encoding/pem"
	"errors"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"os"
	"os/exec"
	"strconv"
	"strings"
	"time"

	"golang.org/x/crypto/acme"
)

const host = "alpha.test"

type challenge struct {
	Host   string `json:"host"`
	Token  string `json:"token"`
	Answer string `json:"answer"`
}
type observation struct {
	Node   string `json:"node"`
	Host   string `json:"host"`
	Token  string `json:"token"`
	Status int    `json:"status"`
	Body   string `json:"body"`
}

func loopback(ctx context.Context, network, addr string) (net.Conn, error) {
	ip, _, err := net.SplitHostPort(addr)
	if err != nil || ip != "127.0.0.1" {
		return nil, errors.New("only loopback addresses allowed")
	}
	return (&net.Dialer{}).DialContext(ctx, network, addr)
}

func verify(ctx context.Context, client *http.Client, gate string, nodes []string, expected challenge) error {
	reports := []observation{}
	for _, node := range nodes {
		req, err := http.NewRequestWithContext(ctx, "GET", "http://"+node+"/.well-known/acme-challenge/"+expected.Token, nil)
		if err != nil {
			return err
		}
		req.Host = expected.Host
		res, err := client.Do(req)
		if err != nil {
			return err
		}
		body, err := io.ReadAll(io.LimitReader(res.Body, int64(len(expected.Answer)+1)))
		res.Body.Close()
		if err != nil {
			return err
		}
		reports = append(reports, observation{node, req.Host, expected.Token, res.StatusCode, string(body)})
	}
	input, err := json.Marshal(map[string]any{"expected": expected, "reports": reports})
	if err != nil {
		return err
	}
	cmd := exec.CommandContext(ctx, gate, nodes...)
	cmd.Stdin = strings.NewReader(string(input) + "\n")
	cmd.Stderr = os.Stderr
	return cmd.Run()
}

func roots(path string) *x509.CertPool {
	data, err := os.ReadFile(path)
	if err != nil {
		log.Fatal(err)
	}
	pool := x509.NewCertPool()
	if !pool.AppendCertsFromPEM(data) {
		log.Fatal("invalid local trust root")
	}
	return pool
}

func key() *ecdsa.PrivateKey {
	k, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		log.Fatal(err)
	}
	return k
}

func issue(ctx context.Context, c *acme.Client, pool *x509.CertPool, in *bufio.Scanner, round int, s *checkpoint) error {
	if s.Phase == "issued" && s.Generation == round {
		if err := s.checkPair(pool); err != nil {
			return err
		}
		fmt.Printf("stored %d\n", round)
		return nil
	}
	creating := s.Phase != "pending"
	if (creating && round != s.Generation+1) || (!creating && round != s.Generation) {
		return errors.New("generation mismatch")
	}
	leafKey, err := privateKey(fmt.Sprintf("key%d.pem", round), creating)
	if err != nil {
		return err
	}
	var order *acme.Order
	if creating {
		// A crash between newOrder and receiving its URL needs explicit recovery.
		// Never send another order automatically in that uncertain state.
		*s = checkpoint{Directory: c.DirectoryURL, Host: host, Account: string(c.KID), Generation: round, Phase: "creating"}
		if err = s.save(); err != nil {
			return err
		}
		order, err = c.AuthorizeOrder(ctx, acme.DomainIDs(host))
		if err != nil {
			return err
		}
		s.Order = order.URI
		s.Phase = "pending"
		if err = s.save(); err != nil {
			return err
		}
	} else {
		order, err = c.GetOrder(ctx, s.Order)
		if err != nil {
			return err
		}
	}
	if len(order.Identifiers) != 1 || order.Identifiers[0].Type != "dns" || order.Identifiers[0].Value != host {
		return errors.New("order identity mismatch")
	}
	if len(order.AuthzURLs) != 1 {
		return errors.New("expected one authorization")
	}
	auth, err := c.GetAuthorization(ctx, order.AuthzURLs[0])
	if err != nil {
		return err
	}
	if auth.Identifier.Type != "dns" || auth.Identifier.Value != host {
		return errors.New("unexpected identity")
	}
	if creating {
		s.Reused = auth.Status == acme.StatusValid
		if err = s.save(); err != nil {
			return err
		}
	}
	if order.Status == acme.StatusPending && auth.Status != acme.StatusValid {
		var chosen *acme.Challenge
		for _, item := range auth.Challenges {
			if item.Type == "http-01" {
				chosen = item
				break
			}
		}
		if chosen == nil {
			return errors.New("http-01 unavailable")
		}
		answer, err := c.HTTP01ChallengeResponse(chosen.Token)
		if err != nil {
			return err
		}
		expected := challenge{host, chosen.Token, answer}
		if err = json.NewEncoder(os.Stdout).Encode(expected); err != nil {
			return err
		}
		for {
			if !in.Scan() || in.Text() != "probe" {
				return errors.New("probe cancelled")
			}
			err = verify(ctx, c.HTTPClient, os.Args[4], os.Args[5:], expected)
			if err == nil {
				break
			}
			var exit *exec.ExitError
			if !errors.As(err, &exit) || exit.ExitCode() != 1 {
				return fmt.Errorf("gate failed: %w", err)
			}
			fmt.Println("pending")
		}
		if _, err = c.Accept(ctx, chosen); err != nil {
			return err
		}
		if auth, err = c.WaitAuthorization(ctx, auth.URI); err != nil {
			return err
		}
	}
	order, err = c.WaitOrder(ctx, order.URI)
	if err != nil {
		return err
	}
	var chain [][]byte
	switch order.Status {
	case acme.StatusValid:
		chain, err = c.FetchCert(ctx, order.CertURL, true)
	case acme.StatusReady:
		csr, e := x509.CreateCertificateRequest(rand.Reader, &x509.CertificateRequest{DNSNames: []string{host}}, leafKey)
		if e != nil {
			return e
		}
		chain, _, err = c.CreateCertFromOrder(ctx, order, csr, true)
		if err == nil {
			// Expose the exact restart boundary to the local failure-injection test.
			fmt.Println("finalized")
			if !in.Scan() || in.Text() != "store" {
				return errors.New("storage cancelled")
			}
		}
	default:
		return errors.New("unexpected order status")
	}
	if err != nil {
		return err
	}
	if len(chain) == 0 {
		return errors.New("empty chain")
	}
	intermediates := x509.NewCertPool()
	var bundle []byte
	var leaf *x509.Certificate
	for i, der := range chain {
		cert, err := x509.ParseCertificate(der)
		if err != nil {
			return err
		}
		if i == 0 {
			leaf = cert
		} else {
			intermediates.AddCert(cert)
		}
		bundle = append(bundle, pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der})...)
	}
	if _, err = leaf.Verify(x509.VerifyOptions{Roots: pool, Intermediates: intermediates, DNSName: host}); err != nil {
		return err
	}
	if !leafKey.PublicKey.Equal(leaf.PublicKey) {
		return errors.New("unexpected leaf key")
	}
	if err = store(fmt.Sprintf("chain%d.pem", round), bundle); err != nil {
		return err
	}
	// A zero Pebble reuse percentage can still reuse a valid authorization.
	// Retire the local test authorization, keeping the issued certificate live.
	if round == 1 && auth.Status == acme.StatusValid && os.Getenv("EDGE_TEST_FRESH") == "1" {
		if err := c.RevokeAuthorization(ctx, auth.URI); err != nil {
			return err
		}
	}
	s.Phase = "issued"
	s.NotBefore = leaf.NotBefore.Unix()
	s.NotAfter = leaf.NotAfter.Unix()
	if err = s.save(); err != nil {
		return err
	}
	fmt.Printf("issued %d reused=%t\n", round, s.Reused)
	return nil
}

func main() {
	if len(os.Args) < 6 {
		log.Fatal("usage: local-acme ADDRESS API_CA ISSUER_CA GATE NODE...")
	}
	transport := &http.Transport{DialContext: loopback, TLSClientConfig: &tls.Config{RootCAs: roots(os.Args[2])}}
	client := &http.Client{Transport: transport, Timeout: 10 * time.Second, CheckRedirect: func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse }}
	guard, err := lock()
	if err != nil {
		log.Fatal(err)
	}
	defer guard.Close()
	directory := "https://" + os.Args[1] + "/dir"
	s, err := load(directory)
	if err != nil {
		log.Fatal(err)
	}
	account, err := privateKey("account.pem", s.Generation == 0)
	if err != nil {
		log.Fatal(err)
	}
	c := &acme.Client{Key: account, HTTPClient: client, DirectoryURL: directory, KID: acme.KeyID(s.Account)}
	ctx, cancel := context.WithTimeout(context.Background(), 90*time.Second)
	defer cancel()
	if s.Generation == 0 {
		_, err = c.Register(ctx, &acme.Account{}, acme.AcceptTOS)
		if err != nil && !errors.Is(err, acme.ErrAccountAlreadyExists) {
			log.Fatal(err)
		}
	}
	input := bufio.NewScanner(os.Stdin)
	pool := roots(os.Args[3])
	for input.Scan() {
		cmd, value, ok := strings.Cut(input.Text(), " ")
		round, err := strconv.Atoi(value)
		if !ok || cmd != "ensure" || err != nil || round < 1 {
			log.Fatal("invalid request")
		}
		if err = issue(ctx, c, pool, input, round, &s); err != nil {
			log.Fatal(err)
		}
	}
	if err = input.Err(); err != nil {
		log.Fatal(err)
	}
}
