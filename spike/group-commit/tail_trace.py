#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
"""Plan-change 52: read a tpcc_sys -trace directory and say where the slow
write transactions come from.

  tail_trace.py PREFIX [SECONDS]     files PREFIX.<pid>; the last SECONDS of the trace count (default 60)

Lines: "S start end type" (slow write transaction, seen by a worker),
"P start end nlog nckpt" (PASSIVE), "R start lastwait end rc waits nlog left"
(RESTART; the write lock was taken at or after lastwait), "Y start end"
(the checkpointer's own sync of the database file, -cksync).
"""
import glob, sys, statistics as st
pre = sys.argv[1]; secs = float(sys.argv[2]) if len(sys.argv) > 2 else 60
S, P, R, Y = [], [], [], []
for f in glob.glob(pre + ".*"):
    for l in open(f, errors="replace"):
        a = l.split()
        if not a or len(a) < {"S": 4, "P": 5, "R": 8, "Y": 3}.get(a[0], 99): continue
        if a[0] == "S": S.append((float(a[1]), float(a[2])))
        elif a[0] == "P": P.append((float(a[1]), float(a[2]), int(a[3]), int(a[4])))
        elif a[0] == "Y": Y.append((float(a[1]), float(a[2])))
        elif a[0] == "R": R.append((float(a[1]), float(a[2]), float(a[3]), int(a[4]), int(a[5]), int(a[6]), int(a[7])))
t_end = max([s[1] for s in S] + [r[2] for r in R] + [p[1] for p in P]); t0 = t_end - secs
S = [s for s in S if s[0] >= t0]; P = sorted(p for p in P if p[0] >= t0); R = sorted(r for r in R if r[0] >= t0)
Y = sorted(y for y in Y if y[0] >= t0)
def ms(v): return "%.0f" % (1000 * v)
def dist(name, v):
    if not v: print("  %-44s none" % name); return
    v = sorted(v); print("  %-44s n %4d  median %6s  p90 %6s  max %6s ms" % (name, len(v), ms(st.median(v)), ms(v[int(0.9 * (len(v) - 1))]), ms(v[-1])))
ok = [r for r in R if r[3] == 0]
print("PASSIVE passes %d, RESTARTs %d (ok %d)" % (len(P), len(R), len(ok)))
dist("PASSIVE duration", [p[1] - p[0] for p in P])
dist("RESTART total", [r[2] - r[0] for r in ok])
dist("RESTART waiting for the write lock (at most)", [r[1] - r[0] for r in ok])
dist("RESTART from the last wait to the end", [r[2] - r[1] for r in ok])
if Y: dist("database sync by the checkpointer (no lock)", [y[1] - y[0] for y in Y])
left = [r[6] for r in ok if r[6] >= 0]
if left: print("  frames the PASSIVE before had left: median %d" % st.median(left))
for lim in (0.05, 0.1, 0.2):
    slow = [s for s in S if s[1] - s[0] >= lim]
    hit = sum(1 for s in slow if any(s[0] < r[2] and s[1] > r[0] for r in R))
    hitp = sum(1 for s in slow if any(s[0] < p[1] and s[1] > p[0] for p in P))
    hity = sum(1 for s in slow if any(s[0] < y[1] and s[1] > y[0] for y in Y))
    print("write transactions >= %3d ms: %5d, overlapping a RESTART %5d (%.1f %%), overlapping a PASSIVE %5d" % (lim * 1000, len(slow), hit, 100.0 * hit / max(1, len(slow)), hitp)
          + (", a database sync %5d" % hity if Y else ""))
