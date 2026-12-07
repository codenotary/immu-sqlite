// SPDX-License-Identifier: AGPL-3.0-only

package shipper

import (
	"context"
	"encoding/hex"
	"fmt"
	"io"
	"time"

	"immu-sqlite/ship/wire"
)

// displayHead is the file's head for display. It is read through immu_head,
// which works while frozen and, on a file with group commit, syncs the WAL
// before it reads: the head shown is on disk (plan-changes 52).
func (f *file) displayHead() string {
	tx, alh, err := f.head()
	if err != nil {
		return "unreadable: " + err.Error()
	}
	return fmt.Sprintf("tx %d alh %x", tx, alh)
}

func replicaHead(ctx context.Context, cfg Config) (string, error) {
	c, err := wire.Dial(cfg.Addr, cfg.TLS, cfg.CA)
	if err != nil {
		return "", err
	}
	defer c.Close()
	ctx, cancel := context.WithTimeout(ctx, 30*time.Second)
	defer cancel()
	if err := c.OpenSession(ctx, []byte(cfg.User), []byte(cfg.Password), cfg.Database); err != nil {
		return "", err
	}
	defer c.CloseSession(ctx)
	st, err := c.CurrentState(ctx)
	if err != nil {
		return "", err
	}
	signed := "unsigned"
	if cfg.ServerKey != nil {
		if err := wire.VerifyState(st, cfg.Database, cfg.ServerKey); err != nil {
			signed = "SIGNATURE INVALID: " + err.Error()
		} else {
			signed = "signature verified"
		}
	} else if st.Signature != nil {
		signed = "signed (not checked, no --server-key)"
	}
	return fmt.Sprintf("tx %d alh %x (%s)", st.TxID, st.TxHash, signed), nil
}

// Status prints the file head, the replica head and the frozen flag. The
// replica part is skipped when cfg.Addr is empty.
func Status(ctx context.Context, cfg Config, w io.Writer) error {
	f, err := openFile(ctx, cfg.DB)
	if err != nil {
		return err
	}
	defer f.close()
	frozen, reason, err := f.frozen()
	if err != nil {
		return err
	}
	fmt.Fprintf(w, "file:    %s\n", f.displayHead())
	if cfg.Addr != "" {
		rh, err := replicaHead(ctx, cfg)
		if err != nil {
			rh = "unreachable: " + err.Error()
		}
		fmt.Fprintf(w, "replica: %s %s\n", cfg.Anchor(), rh)
	}
	if frozen {
		fmt.Fprintf(w, "frozen:  yes: %s\n", reason)
	} else {
		fmt.Fprintf(w, "frozen:  no\n")
	}
	return nil
}

// Unfreeze prints both heads and clears the frozen flag if tx:alh is the
// file's current head (the extension checks that).
func Unfreeze(ctx context.Context, cfg Config, tx uint64, alh []byte, w io.Writer) error {
	f, err := openFile(ctx, cfg.DB)
	if err != nil {
		return err
	}
	defer f.close()
	_, reason, _ := f.frozen()
	fmt.Fprintf(w, "file:    %s\n", f.displayHead())
	if cfg.Addr != "" {
		rh, err := replicaHead(ctx, cfg)
		if err != nil {
			rh = "unreachable: " + err.Error()
		}
		fmt.Fprintf(w, "replica: %s %s\n", cfg.Anchor(), rh)
	}
	fmt.Fprintf(w, "reason:  %s\n", reason)
	fmt.Fprintf(w, "accept:  tx %d alh %s\n", tx, hex.EncodeToString(alh))
	if err := f.db.Exec("SELECT immu_unfreeze(?1, ?2)", tx, alh); err != nil {
		return err
	}
	fmt.Fprintln(w, "unfrozen; the shipper re-freezes on its next comparison if the cause remains")
	return nil
}
