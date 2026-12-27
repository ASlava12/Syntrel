package main

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"os"
	"os/exec"
	"slices"
	"time"
)

type proofValue struct {
	Token  string `json:"token"`
	Answer string `json:"answer"`
}
type proofUpdate struct {
	Node       string `json:"node"`
	Host       string `json:"host"`
	Owner      string `json:"owner"`
	Generation int64  `json:"generation"`
	Expires    int64  `json:"expires"`
	Retire     bool   `json:"retire"`
	proofValue
}

// Only the normalized output of the Syntrel decoder reaches Go's JSON parser.
func (c *control) normalize(ctx context.Context, data []byte) (proofUpdate, int) {
	var p proofUpdate
	cmd := exec.CommandContext(ctx, c.Policy, "proof")
	cmd.Stdin = bytes.NewReader(data)
	raw, err := cmd.Output()
	if err != nil {
		var exit *exec.ExitError
		if errors.As(err, &exit) {
			switch exit.ExitCode() {
			case 2:
				return p, 400
			case 3:
				return p, 422
			}
		}
		return p, 503
	}
	if json.Unmarshal(raw, &p) != nil {
		return p, 503
	}
	return p, 0
}

func (c *control) loadProofs() error {
	raw, err := os.ReadFile("proofs.json")
	if errors.Is(err, os.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	if json.Unmarshal(raw, &c.proofs) != nil || c.proofs == nil {
		return errors.New("invalid challenge state")
	}
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	for host, p := range c.proofs {
		raw, err := json.Marshal(p)
		if err != nil {
			return err
		}
		normalized, status := c.normalize(ctx, raw)
		if p.Host != host || p.Node != c.Node || p.Generation <= 0 || status != 0 || normalized != p {
			return errors.New("invalid stored challenge")
		}
	}
	return nil
}

// Called under gateway.mu immediately before handing the request to Syntrel.
func (c *control) lookup(w *worker, host string, now int64) *proofValue {
	p, ok := c.proofs[host]
	if !ok || p.Retire || now >= p.Expires || p.Generation <= c.bundles[host].Generation ||
		!slices.Contains(c.Allowed, host) || w.owners[host] != p.Owner || c.gw.active != w {
		return nil
	}
	return &p.proofValue
}

func (c *control) challenge(ctx context.Context, p proofUpdate) int {
	g := c.gw
	g.updates.Lock()
	defer g.updates.Unlock()
	g.mu.Lock()
	w := g.active
	g.mu.Unlock()
	if w == nil {
		return 503
	}
	old := c.proofs[p.Host]
	metadata := map[string]any{"local": c.Node, "target": p.Node, "host": p.Host, "allowed": c.Allowed,
		"served": w.hosts, "current": old.Generation, "incoming": p.Generation, "identical": old == p}
	change := map[string]any{"retire": p.Retire, "retired": old.Retire, "same_token": old.Token == p.Token && old.Owner == p.Owner,
		"same_owner": w.owners[p.Host] == p.Owner, "expires": p.Expires, "now": time.Now().Unix(), "issued": c.bundles[p.Host].Generation}
	status := c.decide(ctx, metadata, change)
	switch status {
	case 403, 409, 422:
		return status
	case 204:
		if syncDirectory() != nil {
			return 503
		}
		return 204
	case 201:
	default:
		return 503
	}
	next := make(map[string]proofUpdate, len(c.proofs)+1)
	for host, entry := range c.proofs {
		next[host] = entry
	}
	next[p.Host] = p
	committed, err := persist("proofs.json", next)
	if committed {
		g.mu.Lock()
		c.proofs = next
		g.mu.Unlock()
	}
	if err != nil {
		return 503
	}
	return 201
}
