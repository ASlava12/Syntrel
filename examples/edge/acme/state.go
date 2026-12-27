package main

import (
	"crypto/ecdsa"
	"crypto/tls"
	"crypto/x509"
	"encoding/json"
	"encoding/pem"
	"errors"
	"fmt"
	"os"
	"syscall"
)

// This journal belongs to one local test directory, account and hostname.
// Private keys stay in separate files. The policy program reads only metadata.
type checkpoint struct {
	Host       string `json:"host"`
	Directory  string `json:"directory"`
	Account    string `json:"account"`
	Generation int    `json:"generation"`
	Phase      string `json:"phase"`
	Order      string `json:"order"`
	Reused     bool   `json:"reused"`
	NotBefore  int64  `json:"not_before"`
	NotAfter   int64  `json:"not_after"`
}

func lock() (*os.File, error) {
	f, err := os.OpenFile("issuer.lock", os.O_CREATE|os.O_RDWR, 0600)
	if err != nil {
		return nil, err
	}
	if err = syscall.Flock(int(f.Fd()), syscall.LOCK_EX|syscall.LOCK_NB); err != nil {
		f.Close()
		return nil, fmt.Errorf("coordinator lock: %w", err)
	}
	return f, nil
}

func store(path string, data []byte) error {
	f, err := os.CreateTemp(".", ".staged-*")
	if err != nil {
		return err
	}
	defer os.Remove(f.Name())
	_, err = f.Write(data)
	if err == nil {
		err = f.Sync()
	}
	if err = errors.Join(err, f.Close()); err != nil {
		return err
	}
	if err = os.Rename(f.Name(), path); err != nil {
		return err
	}
	dir, err := os.Open(".")
	if err != nil {
		return err
	}
	return errors.Join(dir.Sync(), dir.Close())
}

func (s checkpoint) save() error {
	data, err := json.Marshal(s)
	if err != nil {
		return err
	}
	return store("order.json", data)
}

func load(directory string) (checkpoint, error) {
	var s checkpoint
	data, err := os.ReadFile("order.json")
	if errors.Is(err, os.ErrNotExist) {
		if _, keyErr := os.Stat("key1.pem"); !errors.Is(keyErr, os.ErrNotExist) {
			return s, errors.New("order journal missing for existing key")
		}
		return s, nil
	}
	if err != nil {
		return s, err
	}
	if err = json.Unmarshal(data, &s); err != nil {
		return s, err
	}
	if s.Host != host || s.Directory != directory || s.Generation < 1 || s.Account == "" || s.Order == "" ||
		(s.Phase != "pending" && s.Phase != "issued") {
		return s, errors.New("incomplete or foreign order journal")
	}
	if s.Phase == "issued" && s.NotAfter <= s.NotBefore {
		return s, errors.New("invalid validity period")
	}
	return s, nil
}

func (s checkpoint) checkPair(pool *x509.CertPool) error {
	pair, err := tls.LoadX509KeyPair(fmt.Sprintf("chain%d.pem", s.Generation), fmt.Sprintf("key%d.pem", s.Generation))
	if err != nil {
		return err
	}
	leaf, err := x509.ParseCertificate(pair.Certificate[0])
	if err != nil {
		return err
	}
	if leaf.NotBefore.Unix() != s.NotBefore || leaf.NotAfter.Unix() != s.NotAfter {
		return errors.New("certificate does not match checkpoint")
	}
	intermediates := x509.NewCertPool()
	for _, der := range pair.Certificate[1:] {
		cert, err := x509.ParseCertificate(der)
		if err != nil {
			return err
		}
		intermediates.AddCert(cert)
	}
	_, err = leaf.Verify(x509.VerifyOptions{Roots: pool, Intermediates: intermediates, DNSName: s.Host})
	return err
}

func privateKey(path string, allowNew bool) (*ecdsa.PrivateKey, error) {
	data, err := os.ReadFile(path)
	if errors.Is(err, os.ErrNotExist) && allowNew {
		k := key()
		raw, err := x509.MarshalPKCS8PrivateKey(k)
		if err != nil {
			return nil, err
		}
		return k, store(path, pem.EncodeToMemory(&pem.Block{Type: "PRIVATE KEY", Bytes: raw}))
	}
	if err != nil {
		return nil, err
	}
	block, rest := pem.Decode(data)
	if block == nil || block.Type != "PRIVATE KEY" || len(rest) != 0 {
		return nil, errors.New("invalid key file")
	}
	parsed, err := x509.ParsePKCS8PrivateKey(block.Bytes)
	if err != nil {
		return nil, err
	}
	k, ok := parsed.(*ecdsa.PrivateKey)
	if !ok {
		return nil, errors.New("unexpected key type")
	}
	return k, nil
}
