# SPDX-License-Identifier: AGPL-3.0-only
import sys
# q.py FOLDED : summarize by bucket rules (first match wins, in order)
rules = [l.split('=',1) for l in sys.argv[2:]]
tot = 0; b = {}
for l in open(sys.argv[1]):
    path, c = l.rsplit(' ', 1); c = int(c)
    if ';main;' not in ';' + path + ';': continue
    tot += c
    fr = path.split(';')
    for name, cond in rules:
        ok = True
        for part in cond.split('&'):
            neg = part.startswith('!'); p = part.lstrip('!')
            hit = p in fr
            if hit == neg: ok = False; break
        if ok: b[name] = b.get(name, 0) + c; break
    else: b['other'] = b.get('other', 0) + c
for k, v in sorted(b.items(), key=lambda x: -x[1]): print('%-34s %6d %5.1f%%' % (k, v, 100.0*v/tot))
print('total', tot)
