# SPDX-License-Identifier: AGPL-3.0-only
"""Compare two bench/run.sh result sets (results.jsonl), e.g. Phase 4 and Phase 5.

usage: python3 -I bench/p5/compare_phases.py OLD.jsonl NEW.jsonl [workload,...]

Per engine (fullfsync on/off) and workload: the median over repetitions of
p50 latency in each set, the ratio new/old, and the spread (min-max of the
per-repetition p50) of each set, so a difference can be read against the
run-to-run noise. A difference is flagged "noise" when the two spreads
overlap.
"""
import json
import statistics
import sys
from collections import defaultdict


def load(path):
    d = defaultdict(list)
    for line in open(path, encoding="utf-8"):
        line = line.strip()
        if not line:
            continue
        r = json.loads(line)
        name = r["engine"] + ("" if r.get("fullfsync", True) else " no-fullfsync")
        d[(r["workload"], name)].append(r["p50_ms"])
    return d


def main():
    old, new = load(sys.argv[1]), load(sys.argv[2])
    only = sys.argv[3].split(",") if len(sys.argv) > 3 else None
    workloads = []
    for w, _ in new:
        if w not in workloads and (only is None or w in only):
            workloads.append(w)
    print("| workload | engine | old p50 ms | new p50 ms | new/old | old spread | new spread | |")
    print("| --- | --- | ---: | ---: | ---: | --- | --- | --- |")
    for w in workloads:
        for (w2, e), v in new.items():
            if w2 != w or (w, e) not in old:
                continue
            o = old[(w, e)]
            mo, mn = statistics.median(o), statistics.median(v)
            overlap = min(v) <= max(o) and min(o) <= max(v)
            print("| `%s` | %s | %.4f | %.4f | %.3f | %.4f–%.4f | %.4f–%.4f | %s |" % (
                w, e, mo, mn, mn / mo if mo else float("nan"), min(o), max(o), min(v), max(v),
                "noise" if overlap else "**differs**"))


if __name__ == "__main__":
    main()
