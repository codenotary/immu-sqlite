# SPDX-License-Identifier: AGPL-3.0-only
import json,sys,collections
pat=sys.argv[1] if len(sys.argv)>1 else ''
g=collections.OrderedDict()
for l in open('/path/to/immu-sqlite/build/perf-research/system/results.jsonl'):
    j=json.loads(l)
    if pat not in j['label']: continue
    g.setdefault(j['label'],[]).append(j['r'])
def f(rs,k,fmt='{:.0f}'):
    v=[r[k] for r in rs]; return '/'.join(fmt.format(x) for x in v)
print('label | NOPM | write p50 | p99 | p99.9 | max ms | RESTART ok/gave | WAL used MiB | WAL file MiB | db MiB | ok')
for k,rs in g.items():
    print(k,'|',f(rs,'nopm'),'|',f(rs,'w_p50','{:.1f}'),'|',f(rs,'w_p99','{:.0f}'),'|',f(rs,'w_p999','{:.0f}'),'|',f(rs,'w_max','{:.0f}'),'|',
      '/'.join(f"{r['restarts']}:{r['gave_up']}" for r in rs),'|',f(rs,'wal_used_max_mib'),'|',f(rs,'wal_file_max_mib'),'|',f(rs,'db_mib'),'|',all(r['ok'] for r in rs))
