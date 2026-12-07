// SPDX-License-Identifier: AGPL-3.0-only

package main

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"math/rand"
	"net/url"
	"os"
	"path/filepath"
	"strconv"
	"strings"

	"github.com/codenotary/immudb/pkg/api/schema"
	immuclient "github.com/codenotary/immudb/pkg/client"
)

// This file is test code: it imports immudb's Go client (BUSL-1.1), which is
// never shipped. NOT TESTED against a server yet; see docs/phase6-soak.md.

type replicaSession struct {
	ctx   context.Context
	c     immuclient.ImmuClient
	url   string
	state *schema.ImmutableState
	seed  int64
}

type replicaReport struct {
	URL         string `json:"url"`
	ReplicaTx   uint64 `json:"replica_tx"`
	ReplicaAlh  string `json:"replica_alh"`
	AlhCompared int64  `json:"alh_compared"`
	Samples     int    `json:"samples"`
	Verified    int    `json:"verified"`
	Absent      int    `json:"absent"`
	Skipped     int    `json:"skipped"`
	Seed        int64  `json:"seed"`
	Signature   string `json:"signature"`
}

// createReplicaDB creates the replica database named in rawURL with
// replica=true and no primary, as tests/ship-conformance/e2e_test.go does,
// through a session on defaultdb. An existing database is left as it is;
// immu-ship itself refuses one that is not a replica.
func createReplicaDB(dir, rawURL, pwFile string) error {
	u, err := url.Parse(rawURL)
	if err != nil || u.Scheme != "immudb" || u.User == nil {
		return errors.New("-replica must look like immudb://user@host:port/db")
	}
	port, err := strconv.Atoi(u.Port())
	if err != nil {
		return errors.New("-replica needs a port")
	}
	db := strings.TrimPrefix(u.Path, "/")
	pw, err := os.ReadFile(pwFile)
	if err != nil {
		return err
	}
	sd := filepath.Join(dir, "immuclient-admin")
	if err := os.MkdirAll(sd, 0o755); err != nil {
		return err
	}
	ctx := context.Background()
	c := immuclient.NewClient().WithOptions(immuclient.DefaultOptions().
		WithAddress(u.Hostname()).WithPort(port).WithDir(sd))
	if err := c.OpenSession(ctx, []byte(u.User.Username()), []byte(strings.TrimRight(string(pw), "\r\n")), "defaultdb"); err != nil {
		return fmt.Errorf("open session: %v", err)
	}
	defer c.CloseSession(ctx)
	list, err := c.DatabaseListV2(ctx)
	if err != nil {
		return fmt.Errorf("DatabaseListV2: %v", err)
	}
	for _, d := range list.Databases {
		if d.Name == db {
			fmt.Printf("oracle: replica database %q exists\n", db)
			return nil
		}
	}
	if _, err := c.CreateDatabaseV2(ctx, db, &schema.DatabaseNullableSettings{
		ReplicationSettings: &schema.ReplicationNullableSettings{Replica: &schema.NullableBool{Value: true}},
	}); err != nil {
		return fmt.Errorf("CreateDatabaseV2: %v", err)
	}
	fmt.Printf("oracle: replica database %q created (replica=true, no primary)\n", db)
	return nil
}

// openReplica opens a session and reads the replica's state. It runs before
// the snapshot is copied: the replica can only hold transactions the file
// already had, so a snapshot taken afterwards covers every replica tx.
func openReplica(dir, ck, rawURL, pwFile string, seed int64) (*replicaSession, error) {
	u, err := url.Parse(rawURL)
	if err != nil || u.Scheme != "immudb" || u.User == nil {
		return nil, errors.New("-replica must look like immudb://user@host:port/db")
	}
	port, err := strconv.Atoi(u.Port())
	if err != nil {
		return nil, errors.New("-replica needs a port")
	}
	db := strings.TrimPrefix(u.Path, "/")
	if db == "" {
		return nil, errors.New("-replica needs a database name")
	}
	pw, err := os.ReadFile(pwFile)
	if err != nil {
		return nil, err
	}
	sd := filepath.Join(dir, "checkpoints", ck+"-immuclient")
	if err := os.MkdirAll(sd, 0o755); err != nil {
		return nil, err
	}
	ctx := context.Background()
	c := immuclient.NewClient().WithOptions(immuclient.DefaultOptions().
		WithAddress(u.Hostname()).WithPort(port).WithDir(sd))
	if err := c.OpenSession(ctx, []byte(u.User.Username()), []byte(strings.TrimRight(string(pw), "\r\n")), db); err != nil {
		return nil, fmt.Errorf("open session on %s: %v", rawURL, err)
	}
	st, err := c.CurrentState(ctx)
	if err != nil {
		c.CloseSession(ctx)
		return nil, fmt.Errorf("CurrentState: %v", err)
	}
	return &replicaSession{ctx: ctx, c: c, url: rawURL, state: st, seed: seed}, nil
}

func (r *replicaSession) close() {
	r.c.CloseSession(r.ctx)
}

// check compares the replica with the snapshot: the Alh of every transaction
// up to the replica's state, then immudb's VerifyRow on sampled rows.
func (r *replicaSession) check(db *DB, cat *catalog, c *checker, samples int) (*replicaReport, error) {
	rep := &replicaReport{URL: r.url, ReplicaTx: r.state.TxId, ReplicaAlh: fmt.Sprintf("%x", r.state.TxHash),
		Seed: r.seed, Signature: "not checked: no server signing key is configured"}
	rtx := int64(r.state.TxId)

	head, err := db.Prepare("SELECT coalesce(max(tx_id), 0) FROM _immu_tx")
	if err != nil {
		return nil, err
	}
	if ok, err := head.Step(); err != nil || !ok {
		head.Finalize()
		return nil, fmt.Errorf("snapshot head: %v", err)
	}
	snapHead := head.Int(0)
	head.Finalize()
	if rtx > snapHead {
		c.v("replica_ahead", -1, rtx, 0, "", "", fmt.Sprintf("replica state is tx %d, the snapshot ends at tx %d", rtx, snapHead))
	}
	limit := rtx
	if snapHead < limit {
		limit = snapHead
	}

	// Alh of every tx up to the limit, from the replica and from the file.
	local, err := db.Prepare("SELECT tx_id, immu_tx_alh(tx_id) FROM _immu_tx WHERE tx_id <= ?1 ORDER BY tx_id")
	if err != nil {
		return nil, err
	}
	defer local.Finalize()
	if err := local.BindInt(1, limit); err != nil {
		return nil, err
	}
	noEntries := &schema.EntriesSpec{KvEntriesSpec: &schema.EntryTypeSpec{Action: schema.EntryTypeAction_EXCLUDE}}
	for cursor := int64(1); cursor <= limit; {
		list, err := r.c.TxScan(r.ctx, &schema.TxScanRequest{InitialTx: uint64(cursor), Limit: 1000, EntriesSpec: noEntries})
		if err != nil {
			return nil, fmt.Errorf("TxScan from %d: %v", cursor, err)
		}
		if len(list.Txs) == 0 {
			c.v("replica_missing", -1, cursor, 0, "", "", "replica returned no transactions from this id")
			break
		}
		for _, tx := range list.Txs {
			id := int64(tx.Header.Id)
			if id > limit {
				cursor = limit + 1
				break
			}
			if id != cursor {
				c.v("replica_missing", -1, cursor, 0, "", "", fmt.Sprintf("replica returned tx %d, expected %d", id, cursor))
				return rep, nil
			}
			ok, err := local.Step()
			if err != nil {
				return nil, err
			}
			if !ok || local.Int(0) != id {
				c.v("replica_missing", -1, id, 0, "", "", "snapshot has no such transaction")
				return rep, nil
			}
			alh := schema.TxHeaderFromProto(tx.Header).Alh()
			want := local.Blob(1)
			rep.AlhCompared++
			if !bytes.Equal(alh[:], want) {
				c.v("replica_alh", -1, id, 0, "", "", fmt.Sprintf("replica Alh %x, immu_tx_alh %x", alh, want))
			}
			cursor = id + 1
		}
	}

	// Sampled rows: a random transaction up to the replica's state, one of
	// its row entries, then the replica's own row with VerifyRow.
	if rtx < 1 || limit < 1 {
		return rep, nil
	}
	pick, err := db.Prepare("SELECT key FROM _immu_entries WHERE tx_id = ?1 ORDER BY random() LIMIT 1")
	if err != nil {
		return nil, err
	}
	defer pick.Finalize()
	rnd := rand.New(rand.NewSource(r.seed))
	for i := 0; i < samples; i++ {
		rep.Samples++
		tx := 1 + rnd.Int63n(limit)
		if err := pick.BindInt(1, tx); err != nil {
			return nil, err
		}
		ok, err := pick.Step()
		if err != nil {
			return nil, err
		}
		var key []byte
		if ok {
			key = pick.Blob(0)
		}
		pick.Reset()
		if !ok || isCatalogKey(key) {
			rep.Skipped++
			continue
		}
		t, pks, err := cat.decodeRowKey(key)
		if err != nil {
			c.v("entry_decode", -1, tx, 0, "", "", err.Error())
			continue
		}
		if len(pks) != 1 || len(t.pk) != 1 {
			rep.Skipped++ // the sample covers single-column keys
			continue
		}
		var param any = pks[0].i
		var pkv *schema.SQLValue
		if pks[0].isInt {
			pkv = &schema.SQLValue{Value: &schema.SQLValue_N{N: pks[0].i}}
		} else {
			param = pks[0].s
			pkv = &schema.SQLValue{Value: &schema.SQLValue_S{S: pks[0].s}}
		}
		q := fmt.Sprintf(`SELECT * FROM "%s" WHERE "%s" = @pk`, t.name, t.pk[0].name)
		res, err := r.c.SQLQuery(r.ctx, q, map[string]interface{}{"pk": param}, true)
		if err != nil {
			c.v("replica_verify", -1, tx, 0, t.name, pks[0].String(), "query on replica: "+err.Error())
			continue
		}
		switch len(res.Rows) {
		case 0:
			rep.Absent++
			continue
		case 1:
		default:
			c.v("replica_verify", -1, tx, 0, t.name, pks[0].String(), fmt.Sprintf("%d rows on replica for one key", len(res.Rows)))
			continue
		}
		if err := r.c.VerifyRow(r.ctx, res.Rows[0], t.name, []*schema.SQLValue{pkv}); err != nil {
			c.v("replica_verify", -1, tx, 0, t.name, pks[0].String(), "VerifyRow: "+err.Error())
			continue
		}
		rep.Verified++
	}
	return rep, nil
}
