// SPDX-License-Identifier: AGPL-3.0-only
// Recording and reports for immu-monitor (usage: immu-monitor --help).
//
//   immu-monitor --db app.db --record DIR     record while serving the page
//   immu-monitor --report DIR                 write DIR/report.md and exit
//
// A recording is three files:
//   snapshots.jsonl  one compact line per second: rates, latencies, WAL, ledger
//   findings.jsonl   one line per finding episode: when it started and ended,
//                    how many seconds it was present, its worst moment
//   meta.json        database, start and end, the monitor's settings
// A finding episode is a health rule that fired, keyed by level, area and its
// title with the numbers taken out, so "Lock wait p99 463 ms" and "Lock wait
// p99 1.2 s" are the same finding at different severities.
import fs from "node:fs";
import { join } from "node:path";

const key = (h) => `${h.level}|${h.area}|${(h.title || h.text).replace(/[0-9][0-9.,]*\s*(ms|s|MiB|KiB|GiB|%)?/g, "#")}`;
const sev = (h) => { const m = (h.title || h.text).match(/([0-9][0-9.,]*)\s*(ms|s|MiB|GiB)?/); if (!m) return 0; const v = parseFloat(m[1].replace(/,/g, "")); return m[2] === "s" ? v * 1000 : m[2] === "GiB" ? v * 1024 : v; };

export class Recorder {
  constructor(dir, meta) {
    this.dir = dir;
    fs.mkdirSync(dir, { recursive: true });
    this.snaps = fs.openSync(join(dir, "snapshots.jsonl"), "a");
    this.finds = fs.openSync(join(dir, "findings.jsonl"), "a");
    this.open = new Map();
    this.meta = { ...meta, started: Date.now() };
    this.writeMeta();
  }
  writeMeta(extra = {}) {
    fs.writeFileSync(join(this.dir, "meta.json"), JSON.stringify({ ...this.meta, ...extra }, null, 2) + "\n");
  }
  record(s) {
    const a = s.app, f = s.file, l = s.ledger, P = a.probes > 0;
    const commits = P ? a.rate.commits : l.delta?.tx ?? 0;
    const line = {
      t: s.at, lvl: s.health.level, mood: s.health.mood, probes: a.probes, writers: a.writers,
      tx: r(commits), ltx: r(l.delta?.tx), ent: r(l.delta?.entries), lbytes: Math.round(l.delta?.bytes || 0),
      reads: r(a.rate.reads), busy: r(a.rate.busy), rb: r(a.rate.rollbacks), pub: r(a.rate.publish),
      lw50: r(a.lat.begin.p50), lw99: r(a.lat.begin.p99), lwmax: r(a.lat.begin.max), c99: r(a.lat.commit.p99), cmax: r(a.lat.commit.max),
      tx99: r(a.lat.tx.p99), rd99: r(a.lat.read.p99), wr99: r(a.lat.write.p99), ck99: r(a.lat.checkpoint.p99), pub99: r(a.lat.publish.p99),
      open_tx: a.open_tx_ms || 0,
      wal_used: f.wal_used_bytes ?? null, wal_pend: f.wal_pending_bytes ?? null, wal_file: f.wal_file_bytes ?? null,
      wal_w: f.wal_written_bytes ?? 0, ckpt: f.ckpt_bytes ?? 0, rs: f.wal_restarts ?? 0,
      ppc: commits > 0 && f.page_size ? r(f.wal_written_bytes / (f.page_size + 24) / commits) : null,
      db: f.db_bytes, head: l.head ?? null, frozen: !!l.frozen, collect: r(s.collect_ms),
    };
    fs.writeSync(this.snaps, JSON.stringify(line) + "\n");
    const seen = new Set();
    for (const h of s.health.items) {
      if (h.level === "info") continue;
      const k = key(h); seen.add(k);
      const e = this.open.get(k);
      if (!e) this.open.set(k, { key: k, level: h.level, area: h.area, first: s.at, last: s.at, seconds: 1, worst: h.title || h.text, worst_v: sev(h), fix: h.fix || null });
      else { e.last = s.at; e.seconds++; const v = sev(h); if (v > e.worst_v) { e.worst_v = v; e.worst = h.title || h.text; } }
    }
    for (const [k, e] of this.open) if (!seen.has(k)) { this.close(e, false); this.open.delete(k); }
  }
  close(e, stillOpen) {
    fs.writeSync(this.finds, JSON.stringify({ ...e, still_open: stillOpen, until: e.last }) + "\n");
  }
  stop() {
    for (const e of this.open.values()) this.close(e, true);
    this.open.clear();
    this.writeMeta({ ended: Date.now() });
    fs.closeSync(this.snaps); fs.closeSync(this.finds);
  }
}
const r = (x) => (typeof x === "number" && isFinite(x) ? Math.round(x * 100) / 100 : null);

// ---------------------------------------------------------------- report

function pct(xs, p) { const v = xs.filter((x) => typeof x === "number").sort((a, b) => a - b); return v.length ? v[Math.min(v.length - 1, Math.floor(p * v.length))] : null; }
const max = (xs) => { const v = xs.filter((x) => typeof x === "number"); return v.length ? Math.max(...v) : null; };
const sum = (xs) => xs.reduce((a, x) => a + (typeof x === "number" ? x : 0), 0);
const fms = (x) => (x == null ? "–" : x >= 1000 ? (x / 1000).toFixed(1) + " s" : x >= 10 ? Math.round(x) + " ms" : x.toFixed(1) + " ms");
const fmb = (x) => (x == null ? "–" : (x / 1048576).toFixed(x < 10485760 ? 1 : 0) + " MiB");
const fn = (x, d = 1) => (x == null ? "–" : Number(x).toFixed(d));
const dur = (s) => (s >= 3600 ? `${Math.floor(s / 3600)} h ${Math.round((s % 3600) / 60)} min` : s >= 60 ? `${Math.floor(s / 60)} min ${Math.round(s % 60)} s` : `${Math.round(s)} s`);
const iso = (t) => new Date(t).toISOString().replace("T", " ").slice(0, 19) + " UTC";

/** Summary numbers of a recording (also used by the overnight harness). */
export function summarize(dir) {
  const snaps = fs.existsSync(join(dir, "snapshots.jsonl")) ? fs.readFileSync(join(dir, "snapshots.jsonl"), "utf8").trim().split("\n").filter(Boolean).map((l) => JSON.parse(l)) : [];
  const finds = fs.existsSync(join(dir, "findings.jsonl")) ? fs.readFileSync(join(dir, "findings.jsonl"), "utf8").trim().split("\n").filter(Boolean).map((l) => JSON.parse(l)) : [];
  const meta = fs.existsSync(join(dir, "meta.json")) ? JSON.parse(fs.readFileSync(join(dir, "meta.json"), "utf8")) : {};
  const busy = snaps.filter((s) => s.tx > 0);
  const col = (k, xs = busy) => xs.map((s) => s[k]);
  const levels = { ok: 0, warn: 0, crit: 0 };
  for (const s of snaps) levels[s.lvl] = (levels[s.lvl] || 0) + 1;
  const groups = new Map();
  for (const f of finds) {
    const g = groups.get(f.key) || { key: f.key, level: f.level, area: f.area, episodes: 0, seconds: 0, longest: 0, worst: f.worst, worst_v: -1, fix: f.fix, first: f.first };
    g.episodes++; g.seconds += f.seconds; g.longest = Math.max(g.longest, f.seconds);
    if (f.worst_v > g.worst_v) { g.worst_v = f.worst_v; g.worst = f.worst; }
    groups.set(f.key, g);
  }
  return {
    meta, seconds: snaps.length, busy_seconds: busy.length, levels,
    tx: { p50: pct(col("tx"), 0.5), p99: pct(col("tx"), 0.99), max: max(col("tx")), total: Math.round(sum(col("tx"))) },
    ledger_tx: { total: Math.round(sum(col("ltx", snaps))), max: max(col("ltx", snaps)) },
    lock_wait: { p99_median: pct(col("lw99"), 0.5), p99_p99: pct(col("lw99"), 0.99), max: max(col("lwmax")) },
    commit: { p99_median: pct(col("c99"), 0.5), max: max(col("cmax")) },
    tx_p99_median: pct(col("tx99"), 0.5), read_p99_median: pct(col("rd99"), 0.5), publish_p99_median: pct(col("pub99"), 0.5),
    checkpoint_p99_max: max(col("ck99", snaps)),
    wal: { used_max: max(col("wal_used", snaps)), pending_max: max(col("wal_pend", snaps)), file_max: max(col("wal_file", snaps)), restarts: sum(col("rs", snaps)),
      written: sum(col("wal_w", snaps)), checkpointed: sum(col("ckpt", snaps)) },
    pages_per_commit_median: pct(col("ppc"), 0.5),
    busy_total: Math.round(sum(col("busy", snaps)) * 10) / 10, rollbacks_total: Math.round(sum(col("rb", snaps)) * 10) / 10,
    open_tx_max: max(col("open_tx", snaps)), db_bytes_end: snaps.length ? snaps[snaps.length - 1].db : null,
    collect_ms_max: max(col("collect", snaps)),
    findings: [...groups.values()].sort((a, b) => (b.level === "crit") - (a.level === "crit") || b.seconds - a.seconds),
  };
}

export function report(dir) {
  const s = summarize(dir), m = s.meta;
  const L = [];
  L.push(`# immu-monitor report`, "");
  L.push(`- **Database:** \`${m.db || "?"}\`${m.label ? ` (${m.label})` : ""}`);
  if (m.started) L.push(`- **Recorded:** ${iso(m.started)} to ${m.ended ? iso(m.ended) : "still running"}: ${dur(s.seconds)} of snapshots, ${dur(s.busy_seconds)} with commits`);
  L.push(`- **Health:** ok ${s.levels.ok || 0} s, warn ${s.levels.warn || 0} s, crit ${s.levels.crit || 0} s`, "");
  L.push(`## Throughput and latency (seconds with commits)`, "");
  L.push(`| Measure | Value |`, `| --- | ---: |`);
  L.push(`| Commits / s, median · p99 · max | ${fn(s.tx.p50)} · ${fn(s.tx.p99)} · ${fn(s.tx.max)} |`);
  L.push(`| Commits, total · ledger transactions | ${s.tx.total} · ${s.ledger_tx.total} |`);
  L.push(`| Lock wait p99, median second · worst seconds (p99) · max | ${fms(s.lock_wait.p99_median)} · ${fms(s.lock_wait.p99_p99)} · ${fms(s.lock_wait.max)} |`);
  L.push(`| Commit p99, median second · max | ${fms(s.commit.p99_median)} · ${fms(s.commit.max)} |`);
  L.push(`| Transaction p99 · read p99 · publication p99 (median second) | ${fms(s.tx_p99_median)} · ${fms(s.read_p99_median)} · ${fms(s.publish_p99_median)} |`);
  L.push(`| SQLITE_BUSY · rollbacks, total | ${s.busy_total} · ${s.rollbacks_total} |`);
  L.push(`| Longest open transaction | ${fms(s.open_tx_max)} |`);
  L.push(`| WAL pages written per commit (median) | ${fn(s.pages_per_commit_median)} |`, "");
  L.push(`## WAL and checkpoints`, "");
  L.push(`| Measure | Value |`, `| --- | ---: |`);
  L.push(`| WAL in use, max · waiting, max · file, max | ${fmb(s.wal.used_max)} · ${fmb(s.wal.pending_max)} · ${fmb(s.wal.file_max)} |`);
  L.push(`| Written · checkpointed | ${fmb(s.wal.written)} · ${fmb(s.wal.checkpointed)} |`);
  L.push(`| WAL restarts · checkpoint p99, max | ${s.wal.restarts} · ${fms(s.checkpoint_p99_max)} |`);
  L.push(`| Database file at the end | ${fmb(s.db_bytes_end)} |`);
  L.push(`| Monitor collector, slowest second | ${fms(s.collect_ms_max)} |`, "");
  L.push(`## Findings`, "");
  if (!s.findings.length) L.push("None at warn or crit level.");
  else {
    L.push(`| Level | Area | Finding (worst) | Episodes | Total | Longest |`, `| --- | --- | --- | ---: | ---: | ---: |`);
    for (const g of s.findings) L.push(`| ${g.level} | ${g.area} | ${g.worst.replace(/\|/g, "\\|")} | ${g.episodes} | ${dur(g.seconds)} | ${dur(g.longest)} |`);
    const fixes = s.findings.filter((g) => g.fix);
    if (fixes.length) { L.push("", "Fixes:", ""); for (const g of fixes) L.push(`- **${g.area}** (${g.worst.split(/[.:]/)[0]}): ${g.fix}`); }
  }
  L.push("");
  fs.writeFileSync(join(dir, "report.md"), L.join("\n"));
  return join(dir, "report.md");
}
