// SPDX-License-Identifier: AGPL-3.0-only

package shipper

import (
	"bytes"
	"fmt"
)

// Facts are what one comparison sees, read from the replica (R, AlhR) and
// from the file in one read transaction (everything else).
type Facts struct {
	R    uint64 // replica's committed tx id
	AlhR []byte // replica's Alh at R
	F    uint64 // file's last committed tx id
	// FileAlhR is the file's Alh at R; set only when 0 < R <= F.
	FileAlhR []byte
	// MaxRecorded is the highest tx id recorded in _immu_states for this
	// replica's anchor (0 if none).
	MaxRecorded uint64
	// Contradicted names a _immu_states row whose alh is not the file's Alh
	// at that tx id ("" if none).
	Contradicted string
}

type Kind int

const (
	Ship   Kind = iota // ship From..F (nothing to do when From > F)
	Freeze             // freeze the file with Reason
	Stop               // stop with an error, do not freeze (the replica lost data)
)

type Action struct {
	Kind   Kind
	Reason string
	From   uint64 // first tx to ship
}

// Decide is the divergence table of docs/decisions/phase3-4.md section 3.
// Order: a contradicted recorded state is a fact about the file alone and
// freezes first; a replica behind a state it acknowledged has lost data,
// which is not the file's fault (stop, no freeze); then the head comparison.
func Decide(f Facts) Action {
	switch {
	case f.Contradicted != "":
		return Action{Kind: Freeze, Reason: "recorded state contradicted: " + f.Contradicted}
	case f.R < f.MaxRecorded:
		return Action{Kind: Stop, Reason: fmt.Sprintf(
			"replica is at tx %d but acknowledged tx %d earlier (recorded in _immu_states): the replica lost data; the file is not frozen", f.R, f.MaxRecorded)}
	case f.R > f.F:
		return Action{Kind: Freeze, Reason: fmt.Sprintf("file at tx %d is behind replica at tx %d", f.F, f.R)}
	case f.R == 0:
		return Action{Kind: Ship, From: 1}
	case !bytes.Equal(f.FileAlhR, f.AlhR):
		return Action{Kind: Freeze, Reason: fmt.Sprintf("fork at tx %d: file %x, replica %x", f.R, f.FileAlhR, f.AlhR)}
	default:
		return Action{Kind: Ship, From: f.R + 1}
	}
}
