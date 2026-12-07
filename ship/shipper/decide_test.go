// SPDX-License-Identifier: AGPL-3.0-only

package shipper

import (
	"strings"
	"testing"
)

func TestDecide(t *testing.T) {
	a, b := []byte{1}, []byte{2}
	cases := []struct {
		name string
		f    Facts
		kind Kind
		from uint64
		msg  string
	}{
		{"fresh replica, empty file", Facts{}, Ship, 1, ""},
		{"fresh replica", Facts{F: 5}, Ship, 1, ""},
		{"in sync", Facts{R: 5, AlhR: a, F: 5, FileAlhR: a}, Ship, 6, ""},
		{"behind", Facts{R: 3, AlhR: a, F: 5, FileAlhR: a}, Ship, 4, ""},
		{"fork", Facts{R: 3, AlhR: a, F: 5, FileAlhR: b}, Freeze, 0, "fork at tx 3"},
		{"fork at head", Facts{R: 5, AlhR: a, F: 5, FileAlhR: b}, Freeze, 0, "fork at tx 5"},
		{"file rolled back", Facts{R: 7, AlhR: a, F: 5}, Freeze, 0, "file at tx 5 is behind replica at tx 7"},
		{"file rolled back to empty", Facts{R: 7, AlhR: a}, Freeze, 0, "behind replica"},
		{"fresh replica that acknowledged before", Facts{F: 5, MaxRecorded: 4}, Stop, 0, "lost data"},
		{"replica behind a recorded state", Facts{R: 2, AlhR: a, F: 5, FileAlhR: a, MaxRecorded: 4}, Stop, 0, "lost data"},
		{"replica at the recorded state", Facts{R: 4, AlhR: a, F: 5, FileAlhR: a, MaxRecorded: 4}, Ship, 5, ""},
		{"recorded state contradicted", Facts{R: 4, AlhR: a, F: 5, FileAlhR: a, Contradicted: "tx 3"}, Freeze, 0, "contradicted: tx 3"},
		{"contradicted wins over replica loss", Facts{F: 5, MaxRecorded: 4, Contradicted: "tx 4"}, Freeze, 0, "contradicted"},
	}
	for _, c := range cases {
		got := Decide(c.f)
		if got.Kind != c.kind || got.From != c.from || !strings.Contains(got.Reason, c.msg) {
			t.Errorf("%s: got %+v, want kind %d from %d reason ~%q", c.name, got, c.kind, c.from, c.msg)
		}
	}
}
