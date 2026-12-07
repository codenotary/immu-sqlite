# SPDX-License-Identifier: AGPL-3.0-only
import re, sys
# inclusive sample counts per function from a macOS `sample` call graph
fn = sys.argv[1]; want = sys.argv[2:] 
lines = open(fn).read().split('\n')
start = next(i for i,l in enumerate(lines) if l.startswith('Call graph:'))
end = next(i for i,l in enumerate(lines) if i>start and l.startswith('Total number in stack'))
pat = re.compile(r'^(\s*)[+!:|\s]*?(\d+)\s+(.+?)\s+\(in ')
stack = []  # (depth, name)
incl = {}; total = 0
for l in lines[start+1:end]:
    m = re.match(r'^([\s+!:|]*)(\d+)\s+(\S+)', l)
    if not m: continue
    depth = len(m.group(1)); cnt = int(m.group(2)); name = m.group(3)
    while stack and stack[-1][0] >= depth: stack.pop()
    if not stack: total += cnt if name.startswith('Thread') else 0
    anc = set(n for _, n in stack)
    if name not in anc: incl[name] = incl.get(name, 0) + cnt
    stack.append((depth, name))
main = incl.get('main', 1)
print('main samples', main)
for w in want:
    print('%-28s %6d %5.1f%%' % (w, incl.get(w, 0), 100.0*incl.get(w, 0)/main))
