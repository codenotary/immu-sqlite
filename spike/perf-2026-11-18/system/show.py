# SPDX-License-Identifier: AGPL-3.0-only
import json,sys
pat=sys.argv[1] if len(sys.argv)>1 else ''
print('label t nopm w_p50 w_p99 w_p999 w_max busy rst gave gp/gf bh_w/r/n walused walfile ok')
for l in open('/path/to/immu-sqlite/build/perf-research/system/results.jsonl'):
    j=json.loads(l); r=j['r']
    if pat not in j['label']: continue
    print(j['label'], j['t'], r['nopm'], r['w_p50'], r['w_p99'], r['w_p999'], r['w_max'], r['busy_retries'], r['restarts'], r['gave_up'], f"{r['gave_partial']}/{r['gave_full']}", f"{r['bh_writer']}/{r['bh_reader']}/{r['bh_none']}", r['wal_used_max_mib'], r['wal_file_max_mib'], r['ok'], r.get('wr_commits',''), r.get('wr_syncs',''))
