# SPDX-License-Identifier: AGPL-3.0-only
import sqlite3, sys
c = sqlite3.connect(sys.argv[1])
c.execute("CREATE TABLE _immu_nodes_p (pos INTEGER PRIMARY KEY, hash BLOB NOT NULL)")
for lv, ix, h in c.execute("SELECT level, idx, hash FROM _immu_nodes ORDER BY level, idx").fetchall():
    L = ((ix + 1) << lv) - 1
    c.execute("INSERT INTO _immu_nodes_p VALUES (?, ?)", (2 * L - bin(L).count('1') + lv, h))
c.commit(); c.close()
