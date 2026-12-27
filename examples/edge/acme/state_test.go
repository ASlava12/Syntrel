package main

import (
	"os"
	"testing"
)

func TestCheckpoint(t *testing.T) {
	t.Chdir(t.TempDir())
	s := checkpoint{Host: host, Directory: "test", Account: "account", Order: "order", Phase: "pending", Generation: 1}
	if err := s.save(); err != nil {
		t.Fatal(err)
	}
	restored, err := load("test")
	if err != nil || restored != s {
		t.Fatal("failed to restore", err)
	}
	if _, err := load("another"); err == nil {
		t.Fatal("accepted a different CA")
	}
	for _, phase := range []string{"creating", "unknown", "issued"} {
		s.Phase = phase
		if err := s.save(); err != nil {
			t.Fatal(err)
		}
		if _, err := load("test"); err == nil {
			t.Fatal("accepted incomplete state", phase)
		}
	}
	if err := store("order.json", []byte("{")); err != nil {
		t.Fatal(err)
	}
	if _, err := load("test"); err == nil {
		t.Fatal("accepted truncated journal")
	}
}

func TestKeyRecovery(t *testing.T) {
	t.Chdir(t.TempDir())
	if _, err := privateKey("key1.pem", false); err == nil {
		t.Fatal("regenerated missing key")
	}
	k, err := privateKey("key1.pem", true)
	if err != nil {
		t.Fatal(err)
	}
	restored, err := privateKey("key1.pem", false)
	if err != nil || !restored.Equal(k) {
		t.Fatal("lost original key", err)
	}
	info, err := os.Stat("key1.pem")
	if err != nil || info.Mode().Perm()&0077 != 0 {
		t.Fatal("key permissions", err)
	}
	if _, err := load("test"); err == nil {
		t.Fatal("accepted missing journal")
	}
	if err := store("key1.pem", []byte("incomplete")); err != nil {
		t.Fatal(err)
	}
	if _, err := privateKey("key1.pem", true); err == nil {
		t.Fatal("replaced a corrupt key")
	}
}
