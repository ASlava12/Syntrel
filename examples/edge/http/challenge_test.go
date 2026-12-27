package main

import (
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"testing"
)

func TestProofLifecycle(t *testing.T) {
	policy := os.Getenv("EDGE_RECEIVE")
	if policy == "" {
		_, file, _, ok := runtime.Caller(0)
		if !ok {
			t.Fatal("cannot locate Edge sources")
		}
		root := filepath.Clean(filepath.Join(filepath.Dir(file), "../../.."))
		policy = filepath.Join(t.TempDir(), "receive")
		cmd := exec.Command(filepath.Join(root, "build-lsyn/compiler/syntrel"), "build", filepath.Join(root, "examples/edge/src/receive.lsyn"), policy)
		if out, err := cmd.CombinedOutput(); err != nil {
			t.Fatalf("build receive: %v: %s", err, out)
		}
	}
	t.Chdir(t.TempDir())
	const host = "alpha.test"
	w := &worker{owners: map[string]string{host: "alice"}}
	g := &gateway{active: w}
	c := &control{Policy: policy, gw: g, Allowed: []string{host}, Node: "node-1"}
	p := proofUpdate{Node: c.Node, Host: host, Owner: "alice", Generation: 2, Expires: 100, proofValue: proofValue{Token: "abc", Answer: "abc.response"}}
	save := func() {
		ok, err := persist("proofs.json", map[string]proofUpdate{host: p})
		if !ok || err != nil {
			t.Fatal(err)
		}
		if err = c.loadProofs(); err != nil {
			t.Fatal(err)
		}
	}
	save()
	if v := c.lookup(w, host, 99); v == nil || *v != p.proofValue {
		t.Fatal("missing proof after restart")
	}
	if c.lookup(w, host, 100) != nil {
		t.Fatal("served expired proof")
	}
	next := &worker{owners: map[string]string{host: "bob"}}
	g.active = next
	if c.lookup(w, host, 99) != nil || c.lookup(next, host, 99) != nil {
		t.Fatal("served proof after ownership change")
	}
	g.active = w
	c.bundles = map[string]bundle{host: {Generation: 2}}
	if c.lookup(w, host, 99) != nil {
		t.Fatal("served proof for installed certificate")
	}
	c.bundles = nil
	p.Retire = true
	p.Answer = ""
	p.Expires = 0
	save()
	if c.lookup(w, host, 99) != nil {
		t.Fatal("served retired proof after restart")
	}
	if err := os.WriteFile("proofs.json", []byte("{"), 0600); err != nil {
		t.Fatal(err)
	}
	if c.loadProofs() == nil {
		t.Fatal("accepted incomplete state")
	}
}
