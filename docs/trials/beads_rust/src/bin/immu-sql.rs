// SPDX-License-Identifier: AGPL-3.0-only
// Minimal SQL runner with immu-sqlite loaded: immu-sql EXT DB SQL...
// Each SQL argument runs as one batch; rows are printed '|'-separated
// (blobs as hex).
use rusqlite::{types::ValueRef, Connection, LoadExtensionGuard};

fn main() {
    let a: Vec<String> = std::env::args().collect();
    let c = Connection::open(&a[2]).unwrap();
    unsafe {
        let _g = LoadExtensionGuard::new(&c).unwrap();
        c.load_extension(&a[1], None::<&str>).unwrap();
    }
    let mut failed = false;
    for sql in &a[3..] {
        let mut batch = rusqlite::Batch::new(&c, sql);
        loop {
            match batch.next() {
                Ok(Some(mut st)) => {
                    let n = st.column_count();
                    let mut rows = st.raw_query();
                    loop {
                        match rows.next() {
                            Ok(Some(r)) => {
                                let v: Vec<String> = (0..n)
                                    .map(|i| match r.get_ref_unwrap(i) {
                                        ValueRef::Null => "NULL".into(),
                                        ValueRef::Integer(x) => x.to_string(),
                                        ValueRef::Real(x) => x.to_string(),
                                        ValueRef::Text(t) => String::from_utf8_lossy(t).into_owned(),
                                        ValueRef::Blob(b) => b.iter().map(|x| format!("{x:02x}")).collect(),
                                    })
                                    .collect();
                                println!("{}", v.join("|"));
                            }
                            Ok(None) => break,
                            Err(e) => {
                                println!("ERROR: {e}");
                                failed = true;
                                break;
                            }
                        }
                    }
                }
                Ok(None) => break,
                Err(e) => {
                    println!("ERROR: {e}");
                    failed = true;
                    break;
                }
            }
        }
    }
    std::process::exit(i32::from(failed));
}
