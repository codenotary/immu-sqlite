// SPDX-License-Identifier: AGPL-3.0-only

// immu-ship replicates an immu-sqlite file to an immudb replica database.
//
//	immu-ship --db app.sqlite --to immudb://user@127.0.0.1:3322/db [--password-file F]
//	          [--server-key server.pub.pem] [--ca ca.pem] [--insecure]
//	          [--window 10] [--poll 10ms] [--batch 256] [--record-every 10s]
//	immu-ship status   --db app.sqlite [--to ...]
//	immu-ship unfreeze --db app.sqlite --accept <tx_id>:<alh_hex> [--to ...]
//
// The password comes from IMMU_SHIP_PASSWORD or --password-file, never argv.
package main

import (
	"context"
	"crypto/ecdsa"
	"crypto/x509"
	"encoding/hex"
	"encoding/pem"
	"errors"
	"flag"
	"fmt"
	"log"
	"net"
	"net/url"
	"os"
	"os/signal"
	"strconv"
	"strings"
	"syscall"
	"time"

	"immu-sqlite/ship/shipper"
)

func main() {
	log.SetFlags(log.LstdFlags | log.Lmicroseconds)
	log.SetPrefix("immu-ship: ")
	args := os.Args[1:]
	cmd := "run"
	if len(args) > 0 && (args[0] == "status" || args[0] == "unfreeze") {
		cmd, args = args[0], args[1:]
	}
	if err := run(cmd, args); err != nil {
		log.Print(err)
		os.Exit(1)
	}
}

func run(cmd string, args []string) error {
	fs := flag.NewFlagSet("immu-ship "+cmd, flag.ExitOnError)
	db := fs.String("db", "", "immu-sqlite file")
	to := fs.String("to", "", "replica: immudb://user@host:port/db (plaintext, loopback only) or immudbs://...")
	pwFile := fs.String("password-file", "", "file with the immudb password (else IMMU_SHIP_PASSWORD)")
	serverKey := fs.String("server-key", "", "PEM public key of the server's signing key; every state is checked")
	ca := fs.String("ca", "", "PEM CA bundle for immudbs:// (default: system roots)")
	insecure := fs.Bool("insecure", false, "allow plaintext immudb:// to a non-loopback address")
	poll := fs.Duration("poll", 10*time.Millisecond, "data_version poll interval")
	batch := fs.Int("batch", 256, "transactions exported per read transaction, at most")
	batchTime := fs.Duration("batch-time", shipper.DefaultBatchTime, "end the read transaction of a batch after this long (at least one transaction)")
	window := fs.Int("window", 10, fmt.Sprintf("concurrent replicateTx calls for consecutive transactions (1..%d; at most the replica's maxActiveTransactions)", shipper.MaxWindow))
	recordEvery := fs.Duration("record-every", 10*time.Second, "minimum interval between recorded states")
	accept := fs.String("accept", "", "unfreeze: the file's current head as <tx_id>:<alh_hex>")
	fs.Parse(args)
	if fs.NArg() > 0 {
		return fmt.Errorf("unexpected argument %q", fs.Arg(0))
	}
	if *db == "" {
		return errors.New("--db is required")
	}
	if *window < 1 || *window > shipper.MaxWindow {
		return fmt.Errorf("--window must be 1..%d", shipper.MaxWindow)
	}
	if *poll <= 0 || *batch < 1 || *batchTime <= 0 {
		return errors.New("--poll, --batch and --batch-time must be positive")
	}
	cfg := shipper.Config{DB: *db, CA: *ca, Poll: *poll, Batch: *batch, BatchTime: *batchTime, Window: *window, RecordEvery: *recordEvery,
		Logf: log.Printf}
	if *to == "" && cmd == "run" {
		return errors.New("--to is required")
	}
	if *to != "" {
		if err := parseTo(*to, *insecure, &cfg); err != nil {
			return err
		}
		pw, err := password(*pwFile)
		if err != nil {
			return err
		}
		cfg.Password = pw
	}
	if *serverKey != "" {
		k, err := readKey(*serverKey)
		if err != nil {
			return err
		}
		cfg.ServerKey = k
	}

	ctx, cancel := signal.NotifyContext(context.Background(), syscall.SIGINT, syscall.SIGTERM)
	defer cancel()
	switch cmd {
	case "status":
		return shipper.Status(ctx, cfg, os.Stdout)
	case "unfreeze":
		tx, alh, err := parseAccept(*accept)
		if err != nil {
			return err
		}
		return shipper.Unfreeze(ctx, cfg, tx, alh, os.Stdout)
	}
	log.Printf("shipping %s to %s (window %d, poll %s, batch %d)", cfg.DB, cfg.Anchor(), cfg.Window, cfg.Poll, cfg.Batch)
	if err := shipper.Run(ctx, cfg); err != nil {
		return err
	}
	log.Print("stopped")
	return nil
}

func parseTo(s string, insecure bool, cfg *shipper.Config) error {
	u, err := url.Parse(s)
	if err != nil {
		return fmt.Errorf("--to: %w", err)
	}
	switch u.Scheme {
	case "immudbs":
		cfg.TLS = true
	case "immudb":
	default:
		return fmt.Errorf("--to: scheme must be immudb:// or immudbs://")
	}
	if u.User == nil || u.User.Username() == "" {
		return errors.New("--to: user is required (immudb://user@host:port/db)")
	}
	if _, set := u.User.Password(); set {
		return errors.New("--to: no password in the URL; use IMMU_SHIP_PASSWORD or --password-file")
	}
	host, port := u.Hostname(), u.Port()
	if host == "" || port == "" {
		return errors.New("--to: host and port are required")
	}
	cfg.Database = strings.TrimPrefix(u.Path, "/")
	if cfg.Database == "" || strings.Contains(cfg.Database, "/") {
		return errors.New("--to: one database name is required as the path")
	}
	if !cfg.TLS && !insecure && !loopback(host) {
		return fmt.Errorf("--to: plaintext immudb:// only to a loopback address (use immudbs:// or --insecure)")
	}
	cfg.User = u.User.Username()
	cfg.Addr = net.JoinHostPort(host, port)
	return nil
}

func loopback(host string) bool {
	if host == "localhost" {
		return true
	}
	ip := net.ParseIP(host)
	return ip != nil && ip.IsLoopback()
}

func password(file string) (string, error) {
	if file != "" {
		b, err := os.ReadFile(file)
		if err != nil {
			return "", err
		}
		return strings.TrimRight(string(b), "\r\n"), nil
	}
	if pw, ok := os.LookupEnv("IMMU_SHIP_PASSWORD"); ok {
		return pw, nil
	}
	return "", errors.New("no password: set IMMU_SHIP_PASSWORD or --password-file")
}

func readKey(path string) (*ecdsa.PublicKey, error) {
	b, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	blk, _ := pem.Decode(b)
	if blk == nil {
		return nil, fmt.Errorf("%s: no PEM block", path)
	}
	k, err := x509.ParsePKIXPublicKey(blk.Bytes)
	if err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	ek, ok := k.(*ecdsa.PublicKey)
	if !ok {
		return nil, fmt.Errorf("%s: not an ECDSA public key", path)
	}
	return ek, nil
}

func parseAccept(s string) (uint64, []byte, error) {
	txs, alhs, ok := strings.Cut(s, ":")
	if !ok {
		return 0, nil, errors.New("--accept <tx_id>:<alh_hex> is required")
	}
	tx, err := strconv.ParseUint(txs, 10, 64)
	if err != nil {
		return 0, nil, fmt.Errorf("--accept: %w", err)
	}
	alh, err := hex.DecodeString(alhs)
	if err != nil || len(alh) != 32 {
		return 0, nil, errors.New("--accept: alh must be 64 hex characters")
	}
	return tx, alh, nil
}
