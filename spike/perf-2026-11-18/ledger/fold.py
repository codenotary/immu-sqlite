# SPDX-License-Identifier: AGPL-3.0-only
import re, sys
# fold a macOS `sample` call graph into "a;b;c count" lines (self counts at leaves)
lines = open(sys.argv[1]).read().split('\n')
start = next(i for i,l in enumerate(lines) if l.startswith('Call graph:'))
end = next(i for i,l in enumerate(lines) if i>start and l.startswith('Total number in stack'))
stack = []; nodes = []
for l in lines[start+1:end]:
    m = re.match(r'^([\s+!:|]*)(\d+)\s+(\S+)', l)
    if not m: continue
    depth = len(m.group(1)); cnt = int(m.group(2)); name = m.group(3)
    while stack and stack[-1][0] >= depth: stack.pop()
    if stack: stack[-1][2][0] -= cnt   # child samples are not parent's self
    rec = [depth, name, [cnt]]
    stack.append(rec)
    nodes.append((';'.join(n for _, n, _ in stack), rec[2]))
for path, c in nodes:
    if c[0] > 0: print(path, c[0])
