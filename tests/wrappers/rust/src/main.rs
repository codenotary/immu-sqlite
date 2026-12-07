// SPDX-License-Identifier: AGPL-3.0-only
// W6: rusqlite + loadable extension.
// usage: immu-wrapper-rusqlite EXT WRAPPERS_DIR WORK_DIR OUT_FILE
use rusqlite::{Connection, LoadExtensionGuard};
use std::fs;
use std::path::Path;

fn main() {
    let a: Vec<String> = std::env::args().collect();
    let (ext, wdir, work, out) = (&a[1], Path::new(&a[2]), Path::new(&a[3]), &a[4]);
    let read = |n: &str| fs::read_to_string(wdir.join(n)).unwrap();
    let db = work.join("w6.db");
    for s in ["", "-wal", "-shm", "-journal"] {
        let _ = fs::remove_file(format!("{}{}", db.display(), s));
    }
    let connect = |with_ext: bool| -> Connection {
        let c = Connection::open(&db).unwrap();
        if with_ext {
            unsafe {
                let _g = LoadExtensionGuard::new(&c).unwrap();
                c.load_extension(ext, None::<&str>).unwrap();
            }
            c.execute_batch(&read("connect.sql")).unwrap();
        }
        c
    };

    let c = connect(true);
    c.execute_batch(&read("scenario.sql")).unwrap();
    drop(c);

    let checks_text = read("checks.tsv");
    let checks: Vec<Vec<&str>> = checks_text
        .lines()
        .filter(|l| !l.is_empty() && !l.starts_with('#'))
        .map(|l| l.splitn(3, '\t').collect())
        .collect();
    let mut failed = 0;
    for ch in &checks {
        let k = connect(ch[0] == "ext");
        let want = &ch[1]["error:".len()..];
        match k.execute_batch(ch[2]) {
            Ok(()) => { println!("CHECK FAIL (no error): {}", ch[2]); failed += 1; }
            Err(e) if e.to_string().contains(want) => println!("check ok: {} -> {}", ch[2], e),
            Err(e) => { println!("CHECK FAIL (wrong error): {} -> {}", ch[2], e); failed += 1; }
        }
    }

    let c = connect(true);
    let mut st = c.prepare(&read("report.sql")).unwrap();
    let rows: Vec<(String, String)> = st
        .query_map([], |r| Ok((r.get(0)?, r.get(1)?)))
        .unwrap()
        .map(|r| r.unwrap())
        .collect();
    let mut text = format!("wrapper=rusqlite 0.32.1 (bundled)\nchecks={}/{}\n", checks.len() - failed, checks.len());
    for (k, v) in rows {
        text.push_str(&format!("{}={}\n", k, v));
    }
    fs::write(out, text).unwrap();
    std::process::exit(if failed > 0 { 1 } else { 0 });
}
