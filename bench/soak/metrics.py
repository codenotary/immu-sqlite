#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
"""Status line and report for one Phase 6 soak run (docs/phase6-soak.md, 4, 5, 10).

  python3 -I bench/soak/metrics.py --status RUN_DIR   one line: fields, then OK, ALERT: ... or n/a: ...
  python3 -I bench/soak/metrics.py --report RUN_DIR   Markdown section for docs/bench-results.md

Inputs in RUN_DIR (all optional; a missing input gives n/a, never OK):
  metrics.jsonl, plain-metrics.jsonl   soakd lines (soakd.c header)
  host.jsonl                           supervisor samples every 60 s (supervisor.sh header)
  events.jsonl                         supervisor events
  checkpoints/N.json                   oracle results; keys read: violations, audit,
                                       check (count or list), row_proofs {checked, failed},
                                       replica_tx, file_tx (lag; all optional)
  verifier.jsonl                       external verifier lines
  pids                                 "name pid" per supervised process

Standard library only. Exit 0 after printing; 2 on a usage error.
"""

import argparse
import datetime
import json
import math
import os
import statistics
import sys
import time

HOUR = 3600.0
MB = 1024.0 * 1024.0
LONG_RUN_S = 2 * HOUR          # below this a run is "short" (first third after warm-up)
DRIFT_LIMIT = 1.5              # p99 ratio, last 24 h (or last third) vs hour 2
TWIN_LIMIT = 0.1               # absolute change of the immu/plain throughput ratio
PROOF_LIMIT = 2.0              # prove p50 at end vs at 100,000 tx
PROOF_TX = 100000
RSS_LIMIT_MB_PER_H = 1.0       # linear fit slope after warm-up
FILE_LIMIT = 0.10              # bytes per row, relative change
DISK_WARN_PCT = 25.0           # watcher alert
DISK_STOP_PCT = 20.0           # supervisor stops below this

PASS, ALERT, NA, NOT_APPLICABLE = "PASS", "ALERT", "n/a", "not applicable"


# ---------------------------------------------------------------- inputs

def read_jsonl(path):
    """List of dict rows, and the count of lines that did not parse (kill -9 can cut one)."""
    rows, bad = [], 0
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                row = json.loads(line)
            except ValueError:
                bad += 1
                continue
            if isinstance(row, dict):
                rows.append(row)
            else:
                bad += 1
    return rows, bad


class Run:
    def __init__(self, path):
        self.dir = os.path.abspath(path)
        self.bad = {}
        self.absent = []
        self.immu = self._jsonl("metrics.jsonl")
        self.plain = self._jsonl("plain-metrics.jsonl")
        self.host = self._jsonl("host.jsonl")
        self.events = self._jsonl("events.jsonl")
        self.verifier = self._jsonl("verifier.jsonl")
        self.ckpts = self._checkpoints()
        self.pids = self._pids()
        self.win = self._windows()

    def _jsonl(self, name):
        path = os.path.join(self.dir, name)
        if not os.path.exists(path):
            self.absent.append(name)
            return None
        rows, bad = read_jsonl(path)
        if bad:
            self.bad[name] = bad
        return rows

    def _checkpoints(self):
        out = {}
        d = os.path.join(self.dir, "checkpoints")
        if not os.path.isdir(d):
            return out
        for name in os.listdir(d):
            base, ext = os.path.splitext(name)
            if ext != ".json" or not base.isdigit():
                continue
            try:
                with open(os.path.join(d, name), encoding="utf-8") as f:
                    doc = json.load(f)
                if not isinstance(doc, dict):
                    raise ValueError("not an object")
            except (OSError, ValueError):
                doc = {"_unreadable": True}
            out[int(base)] = doc
        return out

    def _pids(self):
        path = os.path.join(self.dir, "pids")
        if not os.path.exists(path):
            return None
        out = []
        with open(path, encoding="utf-8", errors="replace") as f:
            for line in f:
                parts = line.split()
                if len(parts) == 2 and parts[1].isdigit():
                    out.append((parts[0], int(parts[1])))
        return out

    def _windows(self):
        """Hour-2 reference and the last-24-h (or last-third) window, as in section 5."""
        if not self.immu:
            return None
        ts = [secs(r) for r in self.immu if "t" in r]
        if not ts:
            return None
        t0, t1 = min(ts), max(ts)
        d = t1 - t0
        if d >= LONG_RUN_S:
            ref = (t0 + HOUR, t0 + 2 * HOUR)
            cur = (max(t1 - 24 * HOUR, t0 + 2 * HOUR), t1)
            mode, mem_from = "long", t0 + 2 * HOUR
        else:
            warm = 0.1 * d
            third = (d - warm) / 3.0
            ref = (t0 + warm, t0 + warm + third)
            cur = (t1 - third, t1)
            mode, mem_from = "short", t0 + warm
        return {"t0": t0, "t1": t1, "d": d, "mode": mode, "ref": ref, "cur": cur,
                "mem_from": mem_from}

    def events_of(self, kind=None, target=None):
        out = []
        for e in self.events or []:
            if kind is not None and e.get("event") != kind:
                continue
            if target is not None and e.get("target") != target:
                continue
            out.append(e)
        return out


# ---------------------------------------------------------------- helpers

def secs(row):
    return float(row["t"]) / 1e9


def count(v):
    """A checkpoint field given as a count or as a list of entries."""
    if isinstance(v, bool) or v is None:
        return None
    if isinstance(v, int):
        return v
    if isinstance(v, list):
        return len(v)
    return None


def as_int(v):
    try:
        return int(v)
    except (TypeError, ValueError):
        return 0


def role_rows(rows, role):
    return [r for r in rows or [] if r.get("role") == role]


def lat_p99(rows, op, a, b):
    """n-weighted mean of per-interval p99 values. Not an exact p99: soakd resets
    its histograms every 10 s, so the raw samples cannot be merged."""
    num = den = 0.0
    for r in rows or []:
        if r.get("role") != "writer" or not a <= secs(r) <= b:
            continue
        h = (r.get("lat_us") or {}).get(op) or {}
        n, p = h.get("n") or 0, h.get("p99")
        if n > 0 and p is not None:
            num += p * n
            den += n
    return num / den if den else None


def tx_sum(rows, a, b):
    found, total = False, 0
    for r in rows or []:
        if r.get("role") == "writer" and a <= secs(r) <= b:
            found = True
            total += as_int(r.get("tx"))
    return total if found else None


def op_p50s(rows, op, a, b):
    vals = []
    for r in rows or []:
        if not a <= secs(r) <= b:
            continue
        h = (r.get("lat_us") or {}).get(op) or {}
        if (h.get("n") or 0) > 0 and h.get("p50") is not None:
            vals.append(h["p50"])
    return vals


def slope_per_hour(points):
    """Least-squares slope of (hours, value) pairs."""
    n = len(points)
    if n < 3:
        return None
    sx = sum(x for x, _ in points)
    sy = sum(y for _, y in points)
    sxx = sum(x * x for x, _ in points)
    sxy = sum(x * y for x, y in points)
    den = n * sxx - sx * sx
    if den == 0:
        return None
    return (n * sxy - sx * sy) / den


def alive(pid):
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    except OSError:
        return False
    return True


def fmt(x, nd=2, unit=""):
    return "n/a" if x is None else f"{x:.{nd}f}{unit}"


def utc(s):
    return datetime.datetime.fromtimestamp(s, datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def is_replica(run):
    if run.pids and any(name in ("immudb", "immu-ship") for name, _ in run.pids):
        return True
    return any(e.get("target") in ("immudb", "immu-ship") for e in run.events or [])


def is_twin(run):
    return bool(run.plain)


def proc_series(run, name):
    out = []
    for h in run.host or []:
        for p in h.get("procs") or []:
            if p.get("name") == name and "rss_kb" in p:
                out.append((secs(h), p["rss_kb"] / 1024.0))
    return out


def file_bytes(sample):
    """The main file only: the WAL size swings between checkpoints."""
    files = sample.get("files") or {}
    return as_int(files.get("immu.db"))


def rows_upto(run, t):
    total = 0
    for r in run.immu or []:
        if r.get("role") == "writer" and secs(r) <= t:
            total += as_int(r.get("rows"))
    return total


def ckpt_violations(doc):
    """The oracle writes violation_count always and violations as null when clean."""
    if isinstance(doc.get("violation_count"), int):
        return doc["violation_count"]
    return count(doc.get("violations"))


def ckpt_clean(doc):
    if doc.get("_unreadable"):
        return None
    vals = [ckpt_violations(doc), count(doc.get("audit")), count(doc.get("check"))]
    if any(v is None for v in vals):
        return None
    return all(v == 0 for v in vals)


def ckpt_summary(doc):
    if doc.get("_unreadable"):
        return "unreadable"
    v = ckpt_violations(doc)
    a = count(doc.get("audit"))
    c = count(doc.get("check"))
    if v is None or a is None or c is None:
        return "incomplete"
    if v == 0 and a == 0 and c == 0:
        return "clean"
    return f"violations={v} audit={a} check={c}"


def last_host(run):
    return (run.host or [None])[-1] if run.host else None


# ---------------------------------------------------------------- criteria

def criteria(run):
    """List of (name, threshold, value, result). result is PASS, ALERT, n/a or not applicable."""
    out = []
    w = run.win
    replica = is_replica(run)
    twin = is_twin(run)
    ck = run.ckpts

    # Contract, oracle rules 1 to 4 (section 5)
    if ck:
        vals = [count(c.get("violations")) for c in ck.values()]
        known = [v for v in vals if v is not None]
        total = sum(known)
        if total > 0:
            res = ALERT
        elif known and len(known) == len(vals):
            res = PASS
        else:
            res = NA
        out.append(("contract (oracle rules 1-4)", "zero violations",
                    f"{total} violations in {len(known)}/{len(vals)} checkpoints", res))
        audits = [count(c.get("audit")) for c in ck.values()]
        checks = [count(c.get("check")) for c in ck.values()]
        known_a = [v for v in audits + checks if v is not None]
        if sum(known_a) > 0:
            res = ALERT
        elif known_a and len(known_a) == len(audits) + len(checks):
            res = PASS
        else:
            res = NA
        out.append(("immu_audit and immu_check empty", "every checkpoint",
                    f"{sum(known_a)} rows in {len(known_a)}/{len(audits) + len(checks)} results", res))
    else:
        out.append(("contract (oracle rules 1-4)", "zero violations", "no checkpoints", NA))
        out.append(("immu_audit and immu_check empty", "every checkpoint", "no checkpoints", NA))

    # External verifier (section 5, "never moved backwards")
    if run.verifier:
        rej = sum(as_int(r.get("rejected")) for r in run.verifier)
        checked = sum(as_int(r.get("checked")) for r in run.verifier)
        back = any(as_int(r.get("backwards")) for r in run.verifier)
        trusted = [as_int(r.get("trusted_tx")) for r in run.verifier]
        monotone = all(a <= b for a, b in zip(trusted, trusted[1:]))
        res = ALERT if (rej > 0 or back or not monotone) else PASS
        out.append(("external verifier", "zero rejected, never backwards",
                    f"checked {checked}, rejected {rej}, backwards {int(back)}, "
                    f"trusted_tx monotone {int(monotone)}", res))
    else:
        out.append(("external verifier", "zero rejected, never backwards",
                    "verifier.jsonl absent", NA))

    # immudb VerifyRow sample (replica runs only)
    if not replica:
        out.append(("immudb VerifyRow sample", "100% verify", "", NOT_APPLICABLE))
    else:
        rp = [c.get("row_proofs") for c in ck.values() if isinstance(c.get("row_proofs"), dict)]
        if not rp:
            out.append(("immudb VerifyRow sample", "100% verify", "no row_proofs in checkpoints", NA))
        else:
            checked = sum(as_int(x.get("checked")) for x in rp)
            failed = sum(as_int(x.get("failed")) for x in rp)
            res = ALERT if failed > 0 else (PASS if checked > 0 else NA)
            out.append(("immudb VerifyRow sample", "100% verify",
                        f"{checked} checked, {failed} failed", res))

    # Crashes: every restart reaches a clean audit
    restarts = run.events_of("restart", "soakd")
    fails = run.events_of("restart_failed", "soakd")
    if not restarts and not fails:
        out.append(("crashes: restart reaches clean audit", "every restart",
                    "no soakd restarts yet", NA))
    else:
        clean = pending = bad = 0
        ck_events = sorted(run.events_of("checkpoint", "oracle"), key=lambda e: e.get("t", 0))
        for r in restarts:
            later = [e for e in ck_events if e.get("t", 0) > r.get("t", 0)
                     and (e.get("detail") or {}).get("exit") == 0]
            if not later:
                pending += 1
                continue
            n = as_int((later[0].get("detail") or {}).get("n"))
            res = ckpt_clean(ck.get(n) or {"_unreadable": True})
            if res is None:
                pending += 1
            elif res:
                clean += 1
            else:
                bad += 1
        res = ALERT if (fails or bad) else (NA if pending else PASS)
        out.append(("crashes: restart reaches clean audit", "every restart",
                    f"{len(restarts)} restarts: {clean} clean, {bad} not clean, "
                    f"{pending} pending, {len(fails)} failed to start", res))

    # Write latency drift, last 24 h (or last third) vs hour 2 (or first third)
    for op in ("insert", "update"):
        if not w:
            out.append((f"write latency drift {op}", "p99 <= 1.5x hour 2", "no metrics", NA))
            continue
        ref = lat_p99(run.immu, op, *w["ref"])
        cur = lat_p99(run.immu, op, *w["cur"])
        if ref is None or cur is None or ref == 0:
            out.append((f"write latency drift {op}", "p99 <= 1.5x hour 2",
                        f"ref {fmt(ref, 0, ' us')}, cur {fmt(cur, 0, ' us')}", NA))
        else:
            ratio = cur / ref
            res = ALERT if ratio > DRIFT_LIMIT else PASS
            out.append((f"write latency drift {op}", "p99 <= 1.5x hour 2",
                        f"{ratio:.2f}x (ref {ref:.0f} us, cur {cur:.0f} us, {w['mode']} mode)", res))

    # Overhead vs twin
    if not twin:
        out.append(("overhead vs twin", "ratio within 0.1 of hour 2", "", NOT_APPLICABLE))
    elif not w:
        out.append(("overhead vs twin", "ratio within 0.1 of hour 2", "no metrics", NA))
    else:
        rr = []
        for win in (w["ref"], w["cur"]):
            ti = tx_sum(run.immu, *win)
            tp = tx_sum(run.plain, *win)
            rr.append(ti / tp if ti is not None and tp else None)
        if rr[0] is None or rr[1] is None:
            out.append(("overhead vs twin", "ratio within 0.1 of hour 2",
                        f"ref {fmt(rr[0], 3)}, cur {fmt(rr[1], 3)}", NA))
        else:
            diff = abs(rr[1] - rr[0])
            res = ALERT if diff > TWIN_LIMIT else PASS
            out.append(("overhead vs twin", "ratio within 0.1 of hour 2",
                        f"ref {rr[0]:.3f}, cur {rr[1]:.3f}, change {diff:.3f}", res))

    # Proof cost growth (prove from soakd metrics, verify from verifier.jsonl)
    out.append(proof_criterion(run))

    # Memory: RSS slope after warm-up
    for name in ("soakd", "immu-ship"):
        if name == "immu-ship" and not replica:
            out.append((f"memory slope {name}", "< 1 MB/h", "", NOT_APPLICABLE))
            continue
        if not w:
            out.append((f"memory slope {name}", "< 1 MB/h", "no metrics", NA))
            continue
        pts = [(((s - w["t0"]) / HOUR), rss) for s, rss in proc_series(run, name) if s >= w["mem_from"]]
        slope = slope_per_hour(pts)
        if slope is None:
            out.append((f"memory slope {name}", "< 1 MB/h",
                        f"{len(pts)} host samples after warm-up (need 3)", NA))
        else:
            res = ALERT if slope > RSS_LIMIT_MB_PER_H else PASS
            out.append((f"memory slope {name}", "< 1 MB/h",
                        f"{slope:.3f} MB/h over {len(pts)} samples", res))

    # File growth: bytes per row, whole file (not ledger only)
    out.append(file_criterion(run))

    # Replica lag and outage recovery: only lag_tx at checkpoints is recorded
    if not replica:
        out.append(("replica lag p99 seconds", "< 5 s", "", NOT_APPLICABLE))
        out.append(("replica catch-up after outage", "< 15 min", "", NOT_APPLICABLE))
    else:
        lag = last_lag(run)
        out.append(("replica lag p99 seconds", "< 5 s",
                    f"not sampled; lag_tx at last checkpoint: {fmt(lag, 0)}", NA))
        out.append(("replica catch-up after outage", "< 15 min", "not sampled", NA))

    out.append(("rollback injection", "frozen within one poll", "separate test, not run here",
                NOT_APPLICABLE))

    # Disk
    h = last_host(run)
    if h is None or "disk_free_pct" not in h:
        out.append(("disk free", ">= 25% (stop below 20%)", "no host samples", NA))
    else:
        pct = float(h["disk_free_pct"])
        res = ALERT if pct < DISK_WARN_PCT else PASS
        out.append(("disk free", ">= 25% (stop below 20%)", f"{pct:.1f}%", res))

    # Processes
    out.append(process_criterion(run))
    return out


def verify_p50s(run, t0, t1):
    """verify_us values (one per immu_verify_* call) from verifier lines in [t0, t1)."""
    out = []
    for r in run.verifier or []:
        if t0 <= secs(r) < t1:
            out += [v for v in (r.get("verify_us") or []) if isinstance(v, (int, float))]
    return out


def proof_criterion(run):
    name, thr = "proof cost growth", "prove and verify p50 at end <= 2x at 100,000 tx"
    w = run.win
    if not w or not run.immu:
        return (name, thr, "no metrics", NA)
    cum, t_hit = 0, None
    for r in sorted((r for r in run.immu if r.get("role") == "writer"), key=secs):
        cum += as_int(r.get("tx"))
        if cum >= PROOF_TX:
            t_hit = secs(r)
            break
    if t_hit is None:
        return (name, thr, f"not reached: {cum} tx, need {PROOF_TX}", NA)
    base = op_p50s(run.immu, "prove", t_hit, t_hit + HOUR)
    end = op_p50s(run.immu, "prove", w["t1"] - HOUR, w["t1"])
    vbase = verify_p50s(run, t_hit, t_hit + HOUR)
    vend = verify_p50s(run, w["t1"] - HOUR, w["t1"])
    if not base or not end or not vbase or not vend:
        return (name, thr, "prove or verify samples missing at one end", NA)
    b, e = statistics.median(base), statistics.median(end)
    vb, ve = statistics.median(vbase), statistics.median(vend)
    if not b or not vb:
        return (name, thr, "p50 at start is 0", NA)
    r1, r2 = e / b, ve / vb
    value = f"prove p50 {r1:.2f}x ({b:.0f} us -> {e:.0f} us), verify p50 {r2:.2f}x ({vb:.0f} us -> {ve:.0f} us)"
    return (name, thr, value, ALERT if max(r1, r2) > PROOF_LIMIT else PASS)


def file_criterion(run):
    name, thr = "file growth bytes per row", "within 10% of hour 2 (immu.db, whole file)"
    w = run.win
    if not w or not run.host:
        return (name, thr, "no host samples", NA)
    ref_t = w["ref"][1]
    ref_s = [h for h in run.host if secs(h) <= ref_t and "files" in h]
    end_s = [h for h in run.host if "files" in h]
    if not ref_s or not end_s:
        return (name, thr, "no file sizes in host.jsonl", NA)
    ref, end = ref_s[-1], end_s[-1]
    rr, re_ = rows_upto(run, secs(ref)), rows_upto(run, secs(end))
    if rr <= 0 or re_ <= rr:
        return (name, thr, "not enough rows between samples", NA)
    bref = file_bytes(ref) / rr
    bend = file_bytes(end) / re_
    rel = bend / bref - 1.0 if bref else None
    if rel is None:
        return (name, thr, "no bytes at reference", NA)
    res = ALERT if abs(rel) > FILE_LIMIT else PASS
    return (name, thr, f"{bref:.1f} -> {bend:.1f} bytes/row ({rel * 100:+.1f}%)", res)


def last_lag(run):
    for n in sorted(run.ckpts, reverse=True):
        doc = run.ckpts[n]
        if "replica_tx" in doc and "file_tx" in doc:
            return as_int(doc["file_tx"]) - as_int(doc["replica_tx"])
    return None


def process_criterion(run):
    name, thr = "processes up", "all supervised processes alive"
    if run.pids is None:
        return (name, thr, "no pids file", NA)
    if run.events_of("stop", "supervisor"):
        return (name, thr, "run stopped", NOT_APPLICABLE)
    outage = False
    ob = run.events_of("outage_start", "immudb")
    oe = run.events_of("outage_end", "immudb")
    if ob and (not oe or ob[-1].get("t", 0) > oe[-1].get("t", 0)):
        outage = True
    down = []
    for pname, pid in run.pids:
        if pname == "immudb" and outage:
            continue
        if not alive(pid):
            down.append(pname)
    if down:
        return (name, thr, "down: " + ", ".join(down), ALERT)
    return (name, thr, f"{len(run.pids)} listed, all alive", PASS)


# ---------------------------------------------------------------- status

def status_line(run):
    now = time.time()
    w = run.win
    parts = [f"time={utc(now)}"]
    if run.immu:
        parts.append("tx=" + str(sum(as_int(r.get("tx")) for r in role_rows(run.immu, "writer"))))
    if w:
        a = max(w["t0"], w["t1"] - 600)
        span = w["t1"] - a
        t = tx_sum(run.immu, a, w["t1"])
        parts.append("tx_s=" + (fmt(t / span, 1) if t is not None and span > 0 else "n/a"))
        p = lat_p99(run.immu, "insert", max(w["t0"], w["t1"] - 1800), w["t1"])
        parts.append("p99_insert_us=" + fmt(p, 0))
    else:
        parts.append("tx_s=n/a p99_insert_us=n/a")
    h = last_host(run)
    for name, label in (("soakd", "rss_soakd_mb"), ("immu-ship", "rss_ship_mb")):
        v = None
        if h:
            for p in h.get("procs") or []:
                if p.get("name") == name:
                    v = p.get("rss_kb", 0) / 1024.0
        parts.append(f"{label}={fmt(v, 1)}")
    parts.append("lag_tx=" + fmt(last_lag(run), 0))
    pct = h.get("disk_free_pct") if h else None
    parts.append("disk_free=" + (f"{float(pct):.1f}%" if pct is not None else "n/a"))
    if run.ckpts:
        n = max(run.ckpts)
        parts.append(f"ckpt={n}:{ckpt_summary(run.ckpts[n])}")
    else:
        parts.append("ckpt=n/a")
    if run.verifier:
        last = run.verifier[-1]
        parts.append(f"verifier=rejected {sum(as_int(r.get('rejected')) for r in run.verifier)}"
                     f" checked {sum(as_int(r.get('checked')) for r in run.verifier)}")
    else:
        parts.append("verifier=n/a")
    crit = criteria(run)
    alerts = [c for c in crit if c[3] == ALERT]
    missing = [c for c in crit if c[3] == NA]
    if alerts:
        verdict = "ALERT: " + "; ".join(f"{c[0]} ({c[2]})" for c in alerts)
    elif missing:
        verdict = "n/a: missing " + ", ".join(c[0] for c in missing)
    else:
        verdict = "OK"
    return " ".join(parts) + " | " + verdict


# ---------------------------------------------------------------- report

def table(header, rows):
    out = ["| " + " | ".join(header) + " |", "|" + "---|" * len(header)]
    for r in rows:
        out.append("| " + " | ".join(str(x) for x in r) + " |")
    return out


def when(x, w):
    """Offset from the first sample: hours for long runs, seconds for short ones."""
    if w["d"] >= LONG_RUN_S:
        return f"{x / HOUR:.2f} h"
    return f"{x:.0f} s"


def buckets(w):
    d = w["d"]
    size = HOUR if d >= 2 * HOUR else max(d / 6.0, 1.0)
    n = min(int(math.ceil(d / size)), 200)
    for k in range(n):
        a = w["t0"] + k * size
        yield a, min(a + size, w["t1"])


def report(run):
    out = []
    name = os.path.basename(run.dir)
    out.append(f"### Soak run `{name}`")
    out.append("")
    w = run.win
    if not w:
        out.append("No metrics.jsonl with timestamps: nothing to report.")
        return "\n".join(out)
    out.append(f"Span {w['d'] / HOUR:.2f} h, mode {w['mode']}; "
               f"hour-2 reference {utc(w['ref'][0])} to {utc(w['ref'][1])}; "
               f"current window {utc(w['cur'][0])} to {utc(w['cur'][1])}.")
    out.append("")
    if run.absent:
        out.append("Absent inputs (n/a where they are needed): " + ", ".join(run.absent) + ".")
    if run.bad:
        out.append("Unparseable lines skipped (a kill -9 can cut the last line): " +
                   ", ".join(f"{k} {v}" for k, v in sorted(run.bad.items())) + ".")
    out.append("")

    out.append("#### Criteria (section 5)")
    out.append("")
    out += table(["Criterion", "Threshold", "Measured", "Result"],
                 [(c[0], c[1], c[2] or "", c[3]) for c in criteria(run)])
    out.append("")

    out.append("#### Over time")
    out.append("")
    rows = []
    h0 = w["t0"]
    for a, b in buckets(w):
        span = b - a
        ti = tx_sum(run.immu, a, b)
        tp = tx_sum(run.plain, a, b) if run.plain is not None else None
        rate_i = ti / span if ti is not None and span > 0 else None
        rate_p = tp / span if tp is not None and span > 0 else None
        ratio = rate_i / rate_p if rate_i is not None and rate_p else None
        ins = lat_p99(run.immu, "insert", a, b)
        upd = lat_p99(run.immu, "update", a, b)
        samples = [h for h in run.host or [] if a <= secs(h) <= b]

        def rss(name):
            v = None
            for s in samples:
                for p in s.get("procs") or []:
                    if p.get("name") == name:
                        v = p.get("rss_kb", 0) / 1024.0
            return v
        disk = samples[-1].get("disk_free_pct") if samples else None
        rows.append((when(a - h0, w), fmt(rate_i, 1), fmt(rate_p, 1), fmt(ratio, 3),
                     fmt(ins, 0), fmt(upd, 0), fmt(rss("soakd"), 1), fmt(rss("immu-ship"), 1),
                     "n/a" if disk is None else f"{float(disk):.1f}"))
    out += table(["from", "immu tx/s", "plain tx/s", "immu/plain", "insert p99 us",
                  "update p99 us", "soakd RSS MB", "ship RSS MB", "disk free %"], rows)
    out.append("")

    out.append("#### Proof cost against transactions")
    out.append("")
    rows = []
    for a, b in buckets(w):
        vals = op_p50s(run.immu, "prove", a, b)
        cum = sum(as_int(r.get("tx")) for r in role_rows(run.immu, "writer") if secs(r) <= b)
        rows.append((when(b - h0, w), cum, fmt(statistics.median(vals), 0) if vals else "n/a"))
    out += table(["to", "cumulative tx", "prove p50 us (median of 10 s p50s)"], rows)
    out.append("verify timings come from verifier.jsonl (verify_us, one value per immu_verify_* call).")
    out.append("")

    out.append("#### Crashes and recovery")
    out.append("")
    rows = []
    pending = {}
    for e in run.events or []:
        kind, tgt, t = e.get("event"), e.get("target"), secs(e) if "t" in e else None
        if t is None:
            continue
        if kind == "kill":
            pending[tgt] = t
            how = (e.get("detail") or {}).get("reason", "")
            rows.append((when(t - h0, w), tgt, "kill " + how, "", ""))
        elif kind == "restart" and tgt in pending:
            rec = t - pending.pop(tgt)
            rows.append((when(t - h0, w), tgt, "restart", f"{rec:.1f}", "spawned"))
        elif kind == "restart_failed":
            rows.append((when(t - h0, w), tgt, "restart failed",
                         "", f"exit {(e.get('detail') or {}).get('exit')}"))
        elif kind == "exit" and (e.get("detail") or {}).get("unplanned"):
            rows.append((when(t - h0, w), tgt, "unplanned exit",
                         "", f"exit {(e.get('detail') or {}).get('exit')}"))
    if rows:
        out += table(["at", "target", "event", "seconds kill to spawn", "note"], rows)
    else:
        out.append("No faults recorded.")
    out.append("")

    out.append("#### Checkpoints")
    out.append("")
    rows = []
    for n in sorted(run.ckpts):
        doc = run.ckpts[n]
        lag = None
        if "replica_tx" in doc and "file_tx" in doc:
            lag = as_int(doc["file_tx"]) - as_int(doc["replica_tx"])
        rp = doc.get("row_proofs") if isinstance(doc.get("row_proofs"), dict) else {}
        rows.append((n, ckpt_summary(doc), fmt(lag, 0) if lag is not None else "n/a",
                     f"{as_int(rp.get('checked'))}/{as_int(rp.get('failed'))}" if rp else "n/a"))
    if rows:
        out += table(["checkpoint", "result", "replica lag tx", "row proofs checked/failed"], rows)
    else:
        out.append("No checkpoint results.")
    out.append("")

    out.append("#### Verifier")
    out.append("")
    if run.verifier:
        out.append(f"{len(run.verifier)} lines; checked "
                   f"{sum(as_int(r.get('checked')) for r in run.verifier)}, rejected "
                   f"{sum(as_int(r.get('rejected')) for r in run.verifier)}, backwards "
                   f"{int(any(as_int(r.get('backwards')) for r in run.verifier))}.")
    else:
        out.append("n/a: verifier.jsonl absent.")
    out.append("")

    out.append("#### Not measured by this report")
    out.append("")
    out.append("- Rollback injection (separate test, not run by the supervisor).")
    out.append("- Replica lag in seconds and catch-up time (not sampled; lag_tx only at checkpoints).")
    out.append("- A check for RSS steps that do not come back down (only the slope is computed).")
    out.append("- Bytes per row uses immu.db alone (no WAL): indexes and plain tables included, not ledger only.")
    out.append("- Percentiles are n-weighted means of 10 s p99 values, not merged histograms.")
    return "\n".join(out)


# ---------------------------------------------------------------- main

def main(argv):
    ap = argparse.ArgumentParser(prog="metrics.py", description=__doc__.split("\n")[0])
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--status", metavar="RUN_DIR", help="print one status line")
    g.add_argument("--report", metavar="RUN_DIR", help="print a Markdown report section")
    args = ap.parse_args(argv)
    path = args.status or args.report
    if not os.path.isdir(path):
        print(f"metrics.py: not a directory: {path}", file=sys.stderr)
        return 2
    run = Run(path)
    if args.status:
        if not run.immu:
            print(f"time={utc(time.time())} n/a: missing metrics.jsonl | n/a: no metrics")
        else:
            print(status_line(run))
    else:
        print(report(run))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
