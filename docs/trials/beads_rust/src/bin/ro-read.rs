// SPDX-License-Identifier: AGPL-3.0-only
// Reader loop: ro-read DB ro|rw EXT|none SECONDS SQL. Opens a fresh connection per
// read (as each br command does), runs SQL to completion, counts errors by text.
// Optional 6th arg: comma-separated suffixes ("", "-shm", "-wal"). After
// connecting, the reader opens and closes DB+suffix with std::fs, which drops
// the POSIX locks SQLite holds on that file in this process.
use rusqlite::{Connection, OpenFlags};
use std::collections::BTreeMap;
use std::time::{Duration, Instant};
fn main() {
    let a: Vec<String> = std::env::args().collect();
    let (db, mode, ext, secs, sql) = (&a[1], &a[2], &a[3], a[4].parse::<u64>().unwrap(), &a[5]);
    let end = Instant::now() + Duration::from_secs(secs);
    let (mut n, mut errs) = (0u64, BTreeMap::<String, u64>::new());
    while Instant::now() < end {
        n += 1;
        let r = (|| -> rusqlite::Result<()> {
            let flags = if mode == "ro" { OpenFlags::SQLITE_OPEN_READ_ONLY | OpenFlags::SQLITE_OPEN_URI | OpenFlags::SQLITE_OPEN_NO_MUTEX } else { OpenFlags::default() };
            let c = Connection::open_with_flags(db, flags)?;
            c.busy_timeout(Duration::from_millis(5000))?;
            if ext != "none" { unsafe { c.load_extension_enable()?; c.load_extension(ext, None::<&str>)?; } }
            c.query_row("PRAGMA user_version", [], |_| Ok(()))?;
            if let Some(sfx) = a.get(6) { for x in sfx.split(',') { let _ = std::fs::File::open(format!("{db}{x}")); } }
            let mut st = c.prepare(sql)?;
            let cols = st.column_count();
            let mut rows = st.query([])?;
            let mut first = true;
            while let Some(row) = rows.next()? {
                if first { first = false; } for i in 0..cols { let _ = row.get_ref(i)?; } }
            Ok(())
        })();
        if let Err(e) = r { *errs.entry(e.to_string()).or_default() += 1; }
    }
    println!("peek={:?} {mode} ext", a.get(6)); println!("{mode} ext={} reads={n} errors={:?}", if ext == "none" { "none" } else { "immu" }, errs);
}
