# SPDX-License-Identifier: AGPL-3.0-only
"""Merge benchmark JSONL from bench/sqlite and bench/immudb into Markdown.
Each (engine, fullfsync, workload) is reported as the median over its
repetitions. Stdlib only.
Usage: report.py [--reps N] RESULT.jsonl [...] > report.md"""
import json
import platform
import statistics
import subprocess
import sys

ENGINE_ORDER = [
    "sqlite-wal", "immu-sqlite-wal", "immu-sqlite-idx-wal",
    "sqlite-delete", "immu-sqlite-delete", "immu-sqlite-idx-delete",
    "sqlite-wal no-fullfsync", "immu-sqlite-wal no-fullfsync", "immu-sqlite-idx-wal no-fullfsync",
    "sqlite-delete no-fullfsync", "immu-sqlite-delete no-fullfsync", "immu-sqlite-idx-delete no-fullfsync",
    "immudb-embedded", "immudb-server",
]
# Phase 4: engines with the current-value index on (immu_init '{"index": true}').
INDEX_TAG = "-idx-"


def display(e):
    return e + (" (index on)" if INDEX_TAG in e else "")

WORKLOADS = [
    ("insert_single", "Single-row insert, one transaction each"),
    ("insert_batch", "Batch insert, 100 rows per transaction"),
    ("update_single", "Single-row update, one transaction each"),
    ("read_point", "Point read by primary key"),
    ("state", "Signed state"),
    ("prove_row", "Prove a row"),
    ("verify_row", "Verify a row"),
    ("verify_row_keytable", "Verify a row, cached key table (no memo)"),
    ("verify_row_memo", "Verify a row, cached key table and signature memo"),
    ("prove_verify_row", "Prove and verify a row (client)"),
    # Phase 4 (current-value index).
    ("prove_latest", "Prove the current value of a row"),
    ("verify_latest", "Verify the current value"),
    ("prove_absent", "Prove a key is absent"),
    ("alter_add_column", "ALTER TABLE ADD COLUMN"),
    ("enable_existing", "Make an existing 20,000-row table tamper-evident"),
    ("audit", "Full audit"),
    # Phase 3 (transport), bench/replication via bench/run-replication.sh.
    ("ship_catchup", "immu-ship catch-up of 2,000 committed transactions"),
    ("replicate_tx_direct", "One replicateTx call per transaction, sent directly"),
    ("immudb_replication", "immudb's own replication of the same 2,000 transactions"),
    ("ship_follow_lag", "Replication lag while following a writer"),
    ("ship_follow_commit", "Writer commit latency with and without immu-ship"),
]
# One line under the table title, for workloads whose columns need it.
NO_IMMUDB = ("immudb has no current-value or absence proof: VerifiableSQLGet (see prove_row) proves that an "
             "entry is included, not that it is the latest one, so there is no immudb line.")
WORKLOAD_NOTES = {
    "verify_row_keytable": "verify_row with an immu_verify_cache for the pinned key, memo off: every signature is "
                           "checked, with the key's precomputed table. immudb has no counterpart (its verify_row "
                           "line is the comparison).",
    "verify_row_memo": "verify_row with an immu_verify_cache, memo on: a (digest, signature) pair already verified "
                       "under the key is not checked again. immudb has no counterpart.",
    "prove_latest": "SELECT immu_verifiable_latest('orders', id, trusted), signed, 2,000 random existing ids, trusted = "
                    "previous answer's state. \"(index on)\" engines answer with an index proof (PROVEN); the others "
                    "with a signed latest claim (CLAIMED: the signer's statement, not a proof), signed per call. "
                    + NO_IMMUDB,
    "verify_latest": "immu_verify_latest on the prove_latest answers: IMMU_REQUIRE_PROOF on \"(index on)\" engines "
                     "(strength PROVEN); without the flag on the others (strength CLAIMED, a claim only). " + NO_IMMUDB,
    "prove_absent": "immu_verifiable_latest for 2,000 ids never written; index engines only, every answer verified "
                    "with IMMU_REQUIRE_PROOF as absent (verification p50/p99 in the JSONL notes). Without the index "
                    "absence can only be claimed. " + NO_IMMUDB,
    "enable_existing": "ops/s is rows per second; tx/s counts immudb transactions; p50/p99 are per call "
                       "(immu-sqlite: immu_enable, then each immu_backfill; immudb: CREATE TABLE, then each "
                       "INSERT of up to 1,000 rows). Plain SQLite has no counterpart.",
    "alter_add_column": "One ADD COLUMN per transaction, 20 fresh nullable columns on the 11,000-row orders "
                        "table. immu-sqlite goes through immu_alter.",
    "audit": "One SELECT count(*) FROM immu_audit over the whole ledger; immudb has no equivalent "
             "(verification is per proof, client side).",
    "ship_catchup": "File written before immu-ship starts; time from process start until the replica's "
                    "CurrentState equals immu_head(). ops/s is rows per second. p50/p99: per transaction, from a "
                    "1 ms CurrentState poller (gap between state advances / transactions advanced).",
    "replicate_tx_direct": "The same exports sent by the driver, one sequential replicateTx call each, "
                           "integrity checks on; p50/p99 per call.",
    "immudb_replication": "Same SQL on a primary immudb; a replica database on a second server, clock from "
                          "setting its primary (UpdateDatabaseV2) until its CurrentState equals the primary's. "
                          "immudb's default replication settings. Compared with immu-ship-wal's ship_catchup.",
    "ship_follow_lag": "Writer at a fixed rate; lag from the writer's COMMIT returning until a 1 ms "
                       "CurrentState poller sees that transaction on the replica. ops = transactions.",
    "ship_follow_commit": "The writer's BEGIN..COMMIT latency at the same fixed rate, alone and with immu-ship "
                          "following as a separate process. ops/s is rows per second.",
}
BASE = "sqlite-wal"
# Plain SQLite has no proofs: proof workloads are compared with immu-sqlite-wal.
PROOF_BASE = "immu-sqlite-wal"
PROOF_WORKLOADS = {"state", "prove_row", "verify_row", "verify_row_keytable", "verify_row_memo", "prove_verify_row"}
# Current-value workloads are compared with the index engine (the proven answer).
LATEST_BASE = "immu-sqlite-idx-wal"
LATEST_WORKLOADS = {"prove_latest", "verify_latest", "prove_absent"}
INDEX_COST_WORKLOADS = ["insert_single", "insert_batch", "update_single", "alter_add_column", "enable_existing"]
# Workloads without a plain SQLite line are compared with immu-sqlite-wal too.
IMMU_BASE_WORKLOADS = PROOF_WORKLOADS | {"enable_existing", "audit"}
# Phase 3 workloads: (base engine, workload the base row comes from); None
# means no ratio column is meaningful (rates and lags are not throughputs).
TRANSPORT_BASE = {
    "ship_catchup": ("immu-ship-wal", "ship_catchup"),
    "immudb_replication": ("immu-ship-wal", "ship_catchup"),
    "replicate_tx_direct": None,
    "ship_follow_lag": None,
    "ship_follow_commit": None,
}


def label(r):
    # fullfsync is only reported by the SQLite driver; absent means immudb,
    # which always syncs with F_FULLFSYNC on macOS.
    return r["engine"] + ("" if r.get("fullfsync", True) else " no-fullfsync")


def median(rows, key):
    vals = [r[key] for r in rows if r.get(key) is not None]
    return statistics.median(vals) if vals else None


def fmt(v, digits=0):
    if v is None:
        return "–"
    return f"{v:,.{digits}f}"


def machine():
    try:
        cpu = subprocess.run(["sysctl", "-n", "machdep.cpu.brand_string"], capture_output=True,
                             text=True, check=False).stdout.strip()
    except OSError:
        cpu = ""
    return f"{platform.system()} {platform.release()} {platform.machine()}" + (f", {cpu}" if cpu else "")


def main():
    args = sys.argv[1:]
    reps = None
    if args[:1] == ["--reps"]:
        reps, args = int(args[1]), args[2:]
    rows = []
    for p in args:
        with open(p) as f:
            rows += [json.loads(line) for line in f if line.strip()]
    groups = {}
    for r in rows:
        groups.setdefault((label(r), r["workload"]), []).append(r)
    labels = [e for e in ENGINE_ORDER if any(k[0] == e for k in groups)]
    labels += sorted({k[0] for k in groups} - set(labels))

    out = ["## Benchmark results", ""]
    out.append(f"Machine: {machine()}. Repetitions: {reps or 'see data'}; every figure is the median.")
    out.append("Durability: SQLite runs with `synchronous = FULL`; rows without \"no-fullfsync\" also set "
               "`fullfsync` and `checkpoint_fullfsync` (F_FULLFSYNC on macOS, as immudb's Go sync does). "
               "immudb runs with its defaults (synced commits, group-commit wait).")
    out.append("")
    for w, title in WORKLOADS:
        if not any((e, w) in groups for e in labels):
            continue
        out.append(f"### {title} (`{w}`)\n")
        if w in WORKLOAD_NOTES:
            out.append(WORKLOAD_NOTES[w] + "\n")
        base_name, base_w = (PROOF_BASE if w in IMMU_BASE_WORKLOADS else BASE), w
        if w in LATEST_WORKLOADS:
            base_name = LATEST_BASE
        if w in TRANSPORT_BASE:
            base_name, base_w = TRANSPORT_BASE[w] or (None, w)
        vs = "–" if base_name is None else f"vs {base_name}" + (f" ({base_w})" if base_w != w else "")
        out.append(f"| Engine | ops/s | tx/s | p50 ms | p99 ms | {vs} | disk MB |")
        out.append("| --- | ---: | ---: | ---: | ---: | ---: | ---: |")
        base = groups.get((base_name, base_w))
        base_ops = median(base, "ops_per_sec") if base else None
        for e in labels:
            g = groups.get((e, w))
            if not g:
                continue
            ops = median(g, "ops_per_sec")
            txs = median(g, "txs_per_sec") if any(r.get("txs") for r in g) else None
            rel = f"{ops / base_ops:.2f}×" if base_ops and ops else "–"
            disk = median(g, "bytes_on_disk")
            out.append("| {} | {} | {} | {} | {} | {} | {} |".format(
                display(e), fmt(ops), fmt(txs), fmt(median(g, "p50_ms"), 3), fmt(median(g, "p99_ms"), 3), rel,
                fmt(disk / 1e6 if disk is not None else None, 2)))
        out.append("")
    out += index_cost(groups)
    print("\n".join(out))


def index_cost(groups):
    """Phase 4: the same workload with the current-value index off and on."""
    pairs = []
    for journal in ("wal", "delete"):
        for sfx in ("", " no-fullfsync"):
            off, on = f"immu-sqlite-{journal}{sfx}", f"immu-sqlite-idx-{journal}{sfx}"
            if any(k[0] == on for k in groups):
                pairs.append((off, on))
    if not pairs:
        return []
    out = ["### Cost of the current-value index (index off vs on)\n",
           "p50 latency per call and disk size after the workload, immu-sqlite-* (off) vs immu-sqlite-idx-* (on); "
           "Δ is on minus off. WAL disk figures include the -wal file (not checkpointed during the run), so the "
           "DELETE rows are the better measure of file size.\n",
           "| Workload | Engine | p50 off ms | p50 on ms | Δ p50 ms | disk off MB | disk on MB |",
           "| --- | --- | ---: | ---: | ---: | ---: | ---: |"]
    for w in INDEX_COST_WORKLOADS + ["audit"]:
        for off, on in pairs:
            a, b = groups.get((off, w)), groups.get((on, w))
            if not a or not b:
                continue
            pa, pb = median(a, "p50_ms"), median(b, "p50_ms")
            da, db = median(a, "bytes_on_disk"), median(b, "bytes_on_disk")
            out.append("| {} | {} | {} | {} | {} | {} | {} |".format(
                w, on.replace("immu-sqlite-idx-", ""), fmt(pa, 3), fmt(pb, 3),
                fmt(pb - pa if pa is not None and pb is not None else None, 3),
                fmt(da / 1e6 if da is not None else None, 2), fmt(db / 1e6 if db is not None else None, 2)))
    out.append("")
    return out


if __name__ == "__main__":
    main()
