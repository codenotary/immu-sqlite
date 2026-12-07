// SPDX-License-Identifier: AGPL-3.0-only

package main

import (
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"errors"
	"fmt"
	"sort"
	"strconv"
)

// The encoding follows docs/plan.md ("Rows as immudb SQL entries") and
// src/immu_inspect.c (ins_decode_key, ins_parse_value, ins_decode_item),
// which is the decoder immu_history uses. The checker writes its own copy so
// that the rendering it compares against is independent of the extension's
// SQL functions.

// colRow is one row of _immu_columns.
type colRow struct {
	id, from, to, maxLen int64 // to 0 = current
	typ                  string
	pkPos                int64 // -1 = not a key column
	dropped              bool
	name                 string
}

// validAt is the historical rule: from_tx <= tx < to_tx, not a dropped marker.
func (r *colRow) validAt(tx int64) bool {
	return !r.dropped && r.from <= tx && (r.to == 0 || tx < r.to)
}

type table struct {
	id   int64
	name string
	cols []colRow // all rows, by col_id then from_tx
	pk   []colRow // current key columns, key order
}

type catalog struct {
	dbID   int64
	tables map[int64]*table
	byName map[string]*table
}

func asInt(v any) (int64, error) {
	n, ok := v.(int64)
	if !ok {
		return 0, fmt.Errorf("want integer, have %T", v)
	}
	return n, nil
}

func loadCatalog(db *DB) (*catalog, error) {
	c := &catalog{tables: map[int64]*table{}, byName: map[string]*table{}}
	_, rows, err := db.Rows("SELECT value FROM main._immu_meta WHERE key = 'sql_db_id'")
	if err != nil {
		return nil, err
	}
	if len(rows) != 1 {
		return nil, errors.New("_immu_meta has no sql_db_id")
	}
	if c.dbID, err = asInt(rows[0][0]); err != nil {
		return nil, err
	}
	_, rows, err = db.Rows("SELECT table_id, name FROM main._immu_tables ORDER BY table_id")
	if err != nil {
		return nil, err
	}
	for _, r := range rows {
		id, err := asInt(r[0])
		if err != nil {
			return nil, err
		}
		t := &table{id: id, name: r[1].(string)}
		c.tables[id] = t
		c.byName[t.name] = t
	}
	_, rows, err = db.Rows(`SELECT table_id, col_id, from_tx, coalesce(to_tx, 0), coalesce(max_len, 0), type,
		coalesce(pk_pos, -1), dropped, name FROM main._immu_columns ORDER BY table_id, col_id, from_tx`)
	if err != nil {
		return nil, err
	}
	for _, r := range rows {
		tid, _ := asInt(r[0])
		t := c.tables[tid]
		if t == nil {
			return nil, fmt.Errorf("_immu_columns row for unknown table_id %d", tid)
		}
		cr := colRow{typ: r[5].(string), name: r[8].(string)}
		cr.id, _ = asInt(r[1])
		cr.from, _ = asInt(r[2])
		cr.to, _ = asInt(r[3])
		cr.maxLen, _ = asInt(r[4])
		cr.pkPos, _ = asInt(r[6])
		d, _ := asInt(r[7])
		cr.dropped = d != 0
		t.cols = append(t.cols, cr)
	}
	for _, t := range c.tables {
		var pk []colRow
		for _, cr := range t.cols {
			if cr.to == 0 && !cr.dropped && cr.pkPos >= 0 {
				pk = append(pk, cr)
			}
		}
		sort.Slice(pk, func(i, j int) bool { return pk[i].pkPos < pk[j].pkPos })
		t.pk = pk
	}
	return c, nil
}

// pkVal is one key value: an INTEGER or a VARCHAR.
type pkVal struct {
	isInt bool
	i     int64
	s     string
}

func (p pkVal) String() string {
	if p.isInt {
		return strconv.FormatInt(p.i, 10)
	}
	return p.s
}

func u32(b []byte) uint32 { return binary.BigEndian.Uint32(b) }
func u64(b []byte) uint64 { return binary.BigEndian.Uint64(b) }

// isCatalogKey reports whether key is an immudb catalog entry (CTL.*).
func isCatalogKey(key []byte) bool {
	return len(key) >= 4 && key[0] == 0x02 && string(key[1:4]) == "CTL"
}

// decodeRowKey parses a row key: prefix 0x02 "R." dbID(4) tableID(4) index(4)=0,
// then for each key column 0x80 and the value (INTEGER: 8 bytes with the sign
// bit flipped; VARCHAR: max_len bytes then length(4)).
func (c *catalog) decodeRowKey(key []byte) (*table, []pkVal, error) {
	if len(key) < 15 || key[0] != 0x02 || string(key[1:3]) != "R." {
		return nil, nil, errors.New("not a row key")
	}
	if int64(u32(key[3:7])) != c.dbID {
		return nil, nil, fmt.Errorf("row key of database %d, the file is %d", u32(key[3:7]), c.dbID)
	}
	if u32(key[11:15]) != 0 {
		return nil, nil, fmt.Errorf("row key with index id %d", u32(key[11:15]))
	}
	t := c.tables[int64(u32(key[7:11]))]
	if t == nil {
		return nil, nil, fmt.Errorf("row key of unknown table_id %d", u32(key[7:11]))
	}
	if len(t.pk) == 0 {
		return nil, nil, fmt.Errorf("table %s has no key columns in the catalog", t.name)
	}
	off := 15
	vals := make([]pkVal, 0, len(t.pk))
	for _, cr := range t.pk {
		if off >= len(key) || key[off] != 0x80 {
			return nil, nil, fmt.Errorf("table %s: key does not decode", t.name)
		}
		off++
		switch cr.typ {
		case "INTEGER":
			if off+8 > len(key) {
				return nil, nil, fmt.Errorf("table %s: short integer key", t.name)
			}
			vals = append(vals, pkVal{isInt: true, i: int64(u64(key[off:]) ^ (1 << 63))})
			off += 8
		case "VARCHAR":
			ml := int(cr.maxLen)
			if ml <= 0 || off+ml+4 > len(key) {
				return nil, nil, fmt.Errorf("table %s: short text key", t.name)
			}
			ln := int(u32(key[off+ml:]))
			if ln > ml {
				return nil, nil, fmt.Errorf("table %s: text key length %d above max_len %d", t.name, ln, ml)
			}
			vals = append(vals, pkVal{s: string(key[off : off+ln])})
			off += ml + 4
		default:
			return nil, nil, fmt.Errorf("table %s: key column type %s is not supported by the checker", t.name, cr.typ)
		}
	}
	if off != len(key) {
		return nil, nil, fmt.Errorf("table %s: %d trailing key bytes", t.name, len(key)-off)
	}
	return t, vals, nil
}

type item struct {
	col uint32
	p   []byte
}

// renderRow decodes an encoded row value (column count(4), then per non-NULL
// column: id(4), length(4), bytes) at transaction tx and renders it the way
// soakd does (bench/soak/soakd.c, render_column): every column valid at tx in
// declaration (col_id) order; integer "i<dec>;", real "r<16 hex>;", text
// "t<len>:<bytes>", blob "b<len>:<bytes>", NULL "n;". It returns the SHA-256
// of the rendering as lower-case hex.
func (c *catalog) renderRow(t *table, tx int64, val []byte, items []item, buf []byte) (string, []item, []byte, error) {
	if len(val) < 4 {
		return "", items, buf, errors.New("value shorter than its column count")
	}
	cnt := int(u32(val))
	items = items[:0]
	off := 4
	for i := 0; i < cnt; i++ {
		if off+8 > len(val) {
			return "", items, buf, errors.New("value truncated in a column header")
		}
		col := u32(val[off:])
		ln := int(u32(val[off+4:]))
		off += 8
		if ln < 0 || ln > len(val)-off {
			return "", items, buf, errors.New("value truncated in a column")
		}
		items = append(items, item{col: col, p: val[off : off+ln]})
		off += ln
	}
	if off != len(val) {
		return "", items, buf, errors.New("value has trailing bytes")
	}
	buf = buf[:0]
	matched := 0
	for i := range t.cols {
		cr := &t.cols[i]
		if !cr.validAt(tx) {
			continue
		}
		var it *item
		for j := range items {
			if items[j].col == uint32(cr.id) {
				it = &items[j]
				break
			}
		}
		if it == nil {
			buf = append(buf, "n;"...)
			continue
		}
		matched++
		switch cr.typ {
		case "INTEGER":
			if len(it.p) != 8 {
				return "", items, buf, fmt.Errorf("column %s: integer of %d bytes", cr.name, len(it.p))
			}
			buf = append(buf, 'i')
			buf = strconv.AppendInt(buf, int64(u64(it.p)), 10)
			buf = append(buf, ';')
		case "FLOAT":
			if len(it.p) != 8 {
				return "", items, buf, fmt.Errorf("column %s: float of %d bytes", cr.name, len(it.p))
			}
			buf = append(buf, 'r')
			buf = fmt.Appendf(buf, "%016x", u64(it.p))
			buf = append(buf, ';')
		case "VARCHAR", "BLOB":
			tag := byte('t')
			if cr.typ == "BLOB" {
				tag = 'b'
			}
			buf = append(buf, tag)
			buf = strconv.AppendInt(buf, int64(len(it.p)), 10)
			buf = append(buf, ':')
			buf = append(buf, it.p...)
		default:
			return "", items, buf, fmt.Errorf("column %s: unknown type %s", cr.name, cr.typ)
		}
	}
	if matched != len(items) {
		return "", items, buf, fmt.Errorf("value holds %d columns, %d are valid at tx %d", len(items), matched, tx)
	}
	sum := sha256.Sum256(buf)
	return hex.EncodeToString(sum[:]), items, buf, nil
}
