# SPDX-License-Identifier: AGPL-3.0-only
"""Median-of-repetitions tables for bench/p5/run.sh results (JSON lines)."""
import json
import statistics
import sys
from collections import defaultdict


def main(path):
    runs = defaultdict(list)
    order = []
    with open(path, encoding="utf-8") as f:
        for line in f:
            r = json.loads(line)
            k = (r["mode"], r["workload"], r["variant"])
            if k not in runs:
                order.append(k)
            runs[k].append(r)
    modes = []
    for m, _, _ in order:
        if m not in modes:
            modes.append(m)
    print("## bench/p5 results\n")
    print("Median over repetitions of each run's p50, p99 and mean (ms).\n")
    for m in modes:
        print("### mode `%s`\n" % m)
        print("| workload | variant | reps | n per rep | p50 ms | p99 ms | mean ms | p50 of each rep |")
        print("| --- | --- | ---: | ---: | ---: | ---: | ---: | --- |")
        for k in order:
            if k[0] != m:
                continue
            rs = runs[k]
            med = lambda f: statistics.median(r[f] for r in rs)  # noqa: E731
            print("| `%s` | %s | %d | %d | %.4f | %.4f | %.4f | %s |" % (
                k[1], k[2], len(rs), rs[0]["n"], med("p50_ms"), med("p99_ms"), med("mean_ms"),
                ", ".join("%.4f" % r["p50_ms"] for r in rs)))
        print()


if __name__ == "__main__":
    main(sys.argv[1])
