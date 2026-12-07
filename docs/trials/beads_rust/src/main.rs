// SPDX-License-Identifier: AGPL-3.0-only
// beads_rust trial: load immu-sqlite into a database created by `br init`,
// probe immu_enable on every table, enable a chosen set, replay br-shaped
// write transactions and check one ledger tx per committed SQLite tx.
//
// usage: beads-immu-trial EXT DB ENABLE_TSV WORKFLOW_SQL
//   ENABLE_TSV:   table <TAB> mode <TAB> options-json   ('-' = no options)
//   WORKFLOW_SQL: blocks separated by lines "-- tx: <name> expect=<n>",
//                 n = expected growth of the ledger head after the block.
use rusqlite::{Connection, LoadExtensionGuard};
use std::fs;

fn head(c: &Connection) -> i64 {
    let b: Option<Vec<u8>> = c.query_row("SELECT immu_head()", [], |r| r.get(0)).unwrap();
    b.map_or(0, |b| i64::from_be_bytes(b[..8].try_into().unwrap()))
}

fn main() {
    let a: Vec<String> = std::env::args().collect();
    let (ext, db, enable_tsv, workflow) = (&a[1], &a[2], &a[3], &a[4]);
    let c = Connection::open(db).unwrap();
    unsafe {
        let _g = LoadExtensionGuard::new(&c).unwrap();
        c.load_extension(ext, None::<&str>).unwrap();
    }
    let sv: String = c.query_row("SELECT sqlite_version()", [], |r| r.get(0)).unwrap();
    let iv: String = c.query_row("SELECT immu_version()", [], |r| r.get(0)).unwrap();
    let jm: String = c.query_row("PRAGMA journal_mode", [], |r| r.get(0)).unwrap();
    println!("sqlite_version={sv}\nimmu_version={iv}\njournal_mode={jm}");

    let init: i64 = c.query_row("SELECT immu_init('beads')", [], |r| r.get(0)).unwrap();
    println!("immu_init('beads') = {init}");

    // 1. Probe: immu_enable(t) with defaults, inside a savepoint that is rolled
    //    back, so the probe leaves nothing behind.
    let tables: Vec<String> = c
        .prepare("SELECT name FROM sqlite_schema WHERE type='table' AND name NOT LIKE 'sqlite_%' AND name NOT LIKE '\\_immu\\_%' ESCAPE '\\' ORDER BY name")
        .unwrap()
        .query_map([], |r| r.get(0))
        .unwrap()
        .map(|r| r.unwrap())
        .collect();
    println!("\n== probe: immu_enable(table) with no options ({} tables)", tables.len());
    for t in &tables {
        c.execute_batch("SAVEPOINT probe").unwrap();
        let r: rusqlite::Result<i64> = c.query_row("SELECT immu_enable(?1)", [t], |r| r.get(0));
        match r {
            Ok(id) => println!("ACCEPT {t}: table_id {id}"),
            Err(e) => println!("REFUSE {t}: {e}"),
        }
        c.execute_batch("ROLLBACK TO probe; RELEASE probe").unwrap();
    }

    // 2. Enable the chosen set with options, for real.
    println!("\n== enable");
    for line in fs::read_to_string(enable_tsv).unwrap().lines() {
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        let f: Vec<&str> = line.splitn(3, '\t').collect();
        let (t, mode, opts) = (f[0], f[1], f[2]);
        let before = head(&c);
        let r: rusqlite::Result<i64> = if opts == "-" {
            c.query_row("SELECT immu_enable(?1, ?2)", [t, mode], |r| r.get(0))
        } else {
            c.query_row("SELECT immu_enable(?1, ?2, ?3)", [t, mode, opts], |r| r.get(0))
        };
        match r {
            Ok(id) => println!("ENABLED {t} ({mode}, {opts}): table_id {id}, head {before} -> {}", head(&c)),
            Err(e) => println!("REFUSED {t} ({mode}, {opts}): {e}"),
        }
    }

    // 3. Workflow: one block per SQLite transaction, head growth checked.
    println!("\n== workflow");
    let text = fs::read_to_string(workflow).unwrap();
    let mut blocks: Vec<(String, i64, String)> = Vec::new();
    for line in text.lines() {
        if let Some(rest) = line.strip_prefix("-- tx: ") {
            let (name, exp) = rest.rsplit_once(" expect=").unwrap();
            blocks.push((name.to_string(), exp.trim().parse().unwrap(), String::new()));
        } else if let Some(b) = blocks.last_mut() {
            b.2.push_str(line);
            b.2.push('\n');
        }
    }
    let mut bad = 0;
    for (name, exp, sql) in &blocks {
        let before = head(&c);
        let res = c.execute_batch(sql);
        if res.is_err() && !c.is_autocommit() {
            c.execute_batch("ROLLBACK").unwrap();
        }
        let after = head(&c);
        let ok = after - before == *exp;
        if !ok {
            bad += 1;
        }
        println!(
            "{} {name}: head {before} -> {after} (expected +{exp}){}",
            if ok { "ok  " } else { "FAIL" },
            match res {
                Ok(()) => String::new(),
                Err(e) => format!(" error: {e}"),
            }
        );
    }

    // 4. Checks.
    println!("\n== immu_audit");
    let mut n = 0;
    let mut st = c.prepare("SELECT * FROM immu_audit").unwrap();
    let mut rows = st.query([]).unwrap();
    while let Some(r) = rows.next().unwrap() {
        n += 1;
        let v: Vec<String> = (0..5).map(|i| r.get::<_, Option<String>>(i).unwrap().unwrap_or_default()).collect();
        println!("audit: {}", v.join(" | "));
    }
    println!("immu_audit rows: {n}");
    drop(rows);
    drop(st);
    println!("\n== immu_check");
    let mut st = c.prepare("SELECT * FROM immu_check").unwrap();
    let mut rows = st.query([]).unwrap();
    let mut m = 0;
    while let Some(r) = rows.next().unwrap() {
        m += 1;
        let v: Vec<String> = (0..5).map(|i| r.get::<_, Option<String>>(i).unwrap().unwrap_or_default()).collect();
        println!("check: {}", v.join(" | "));
    }
    println!("immu_check rows: {m}");
    drop(rows);
    drop(st);
    let ic: String = c.query_row("PRAGMA integrity_check", [], |r| r.get(0)).unwrap();
    println!("\nPRAGMA integrity_check: {ic}");
    let txs: i64 = c.query_row("SELECT count(*) FROM _immu_tx", [], |r| r.get(0)).unwrap();
    println!("final head {} ; _immu_tx rows {txs}", head(&c));
    println!("workflow blocks: {} ok, {bad} failed", blocks.len() - bad);
    std::process::exit(if bad > 0 || n > 0 || ic != "ok" { 1 } else { 0 });
}
