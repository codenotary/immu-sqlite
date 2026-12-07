// SPDX-License-Identifier: AGPL-3.0-only
// Loader for immu-sqlite.wasm: SQLite with immu-sqlite compiled in, and a
// file system supplied by the host (wasm/README.md). No dependencies; runs
// in Node, browsers and Cloudflare Workers.
//
//   const sqlite = await instantiate(wasm, vfs);   // wasm: bytes or WebAssembly.Module
//   const db = sqlite.open("app.db");
//   db.exec("CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT) STRICT");
//   const rows = db.all("SELECT * FROM t WHERE id = ?", [1n]);
//
// The vfs object (all methods synchronous):
//   open(name, flags)  -> file, or null if it cannot be opened
//   delete(name)       -> void
//   exists(name)       -> boolean
// and a file:
//   read(buf, offset)  -> number of bytes copied into buf (Uint8Array)
//   write(buf, offset), truncate(size), sync(flags), size(), close()
// buf is a view of the module's memory: copy from it, do not keep it.
//
// Values: INTEGER columns come back as number when safe, else bigint; BLOB as
// Uint8Array (a copy). A JS number that is an integer is bound as INTEGER, any
// other number as REAL, bigint as INTEGER, string as TEXT, Uint8Array as BLOB,
// null/undefined as NULL.

export const OPEN_READONLY = 0x1, OPEN_READWRITE = 0x2, OPEN_CREATE = 0x4;
const SQLITE_OK = 0, SQLITE_ROW = 100, SQLITE_DONE = 101, SQLITE_IOERR = 10;
const enc = new TextEncoder(), dec = new TextDecoder();

export class SqliteError extends Error {
  constructor(message, code) { super(message); this.name = "SqliteError"; this.code = code; }
}

export async function instantiate(wasm, vfs) {
  const files = new Map();
  let nextId = 1, x, hostError = null;
  const mem = () => new Uint8Array(x.memory.buffer);
  const cstr = (p) => { const m = mem(); let e = p; while (m[e]) e++; return dec.decode(m.subarray(p, e)); };
  // A host exception inside a VFS method becomes an I/O error for SQLite;
  // the exception itself is kept and attached to the SqliteError.
  const guard = (fail, fn) => (...a) => { try { return fn(...a); } catch (e) { hostError = e; return fail; } };
  const file = (id) => { const f = files.get(id); if (!f) throw new Error("immu-sqlite: unknown file id " + id); return f; };

  const immu = {
    vfs_open: guard(0, (name, flags) => {
      const f = vfs.open(cstr(name), flags);
      if (!f) return 0;
      files.set(nextId, f);
      return nextId++;
    }),
    vfs_close: guard(SQLITE_IOERR, (id) => { file(id).close?.(); files.delete(id); return SQLITE_OK; }),
    vfs_read: guard(-1, (id, p, n, off) => file(id).read(mem().subarray(p, p + n), off)),
    vfs_write: guard(SQLITE_IOERR, (id, p, n, off) => { file(id).write(mem().subarray(p, p + n), off); return SQLITE_OK; }),
    vfs_truncate: guard(SQLITE_IOERR, (id, size) => { file(id).truncate(size); return SQLITE_OK; }),
    vfs_sync: guard(SQLITE_IOERR, (id, flags) => { file(id).sync?.(flags); return SQLITE_OK; }),
    vfs_size: guard(-1, (id) => file(id).size()),
    vfs_delete: guard(SQLITE_IOERR, (name) => { vfs.delete(cstr(name)); return SQLITE_OK; }),
    vfs_access: guard(-1, (name) => (vfs.exists(cstr(name)) ? 1 : 0)),
    vfs_now: () => Date.now(),
    vfs_random: (p, n) => { for (let o = 0; o < n; o += 65536) crypto.getRandomValues(mem().subarray(p + o, p + Math.min(n, o + 65536))); },
  };
  // What libc itself imports: the clock for time(), an empty environment,
  // and fd_close for the standard streams it never opens. `make wasm` fails
  // if the module imports anything else (wasm/check-imports.mjs).
  const view = () => new DataView(x.memory.buffer);
  const wasi = {
    clock_time_get: (id, precision, out) => { view().setBigUint64(out, BigInt(Date.now()) * 1000000n, true); return 0; },
    environ_sizes_get: (count, size) => { view().setUint32(count, 0, true); view().setUint32(size, 0, true); return 0; },
    environ_get: () => 0,
    fd_close: () => 0,
  };
  const env = { emscripten_notify_memory_growth: () => {} };
  const module = wasm instanceof WebAssembly.Module ? wasm : await WebAssembly.compile(wasm);
  const instance = await WebAssembly.instantiate(module, { immu, wasi_snapshot_preview1: wasi, env });
  x = instance.exports;
  x._initialize?.();
  if (x.sqlite3_initialize() !== SQLITE_OK) throw new SqliteError("immu-sqlite: sqlite3_initialize failed", 1);

  const alloc = (n) => { const p = x.malloc(n || 1); if (!p) throw new SqliteError("immu-sqlite: out of memory", 7); return p; };
  const allocStr = (s) => { const b = enc.encode(s), p = alloc(b.length + 1); mem().set(b, p); mem()[p + b.length] = 0; return [p, b.length]; };
  const u32 = (p) => new DataView(x.memory.buffer).getUint32(p, true);

  class Database {
    constructor(h) { this.h = h; }

    #fail(rc) {
      const e = new SqliteError(cstr(x.sqlite3_errmsg(this.h)), rc);
      if (hostError) { e.cause = hostError; hostError = null; }
      return e;
    }

    #bind(st, i, v) {
      let rc;
      if (v === null || v === undefined) rc = x.sqlite3_bind_null(st, i);
      else if (typeof v === "bigint") rc = x.sqlite3_bind_int64(st, i, BigInt.asIntN(64, v));
      else if (typeof v === "number") rc = Number.isSafeInteger(v) ? x.sqlite3_bind_int64(st, i, BigInt(v)) : x.sqlite3_bind_double(st, i, v);
      else if (typeof v === "boolean") rc = x.sqlite3_bind_int64(st, i, v ? 1n : 0n);
      else if (typeof v === "string") { const [p, n] = allocStr(v); rc = x.immu_wasm_bind_text(st, i, p, n); x.free(p); }
      else if (v instanceof Uint8Array) { const p = alloc(v.length); mem().set(v, p); rc = x.immu_wasm_bind_blob(st, i, p, v.length); x.free(p); }
      else throw new TypeError("immu-sqlite: cannot bind a value of type " + typeof v);
      if (rc !== SQLITE_OK) throw this.#fail(rc);
    }

    #column(st, i) {
      switch (x.sqlite3_column_type(st, i)) {
        case 1: { const v = x.sqlite3_column_int64(st, i); return v >= -9007199254740991n && v <= 9007199254740991n ? Number(v) : v; }
        case 2: return x.sqlite3_column_double(st, i);
        case 3: { const p = x.sqlite3_column_text(st, i), n = x.sqlite3_column_bytes(st, i); return dec.decode(mem().subarray(p, p + n)); }
        case 4: { const p = x.sqlite3_column_blob(st, i), n = x.sqlite3_column_bytes(st, i); return mem().slice(p, p + n); }
        default: return null;
      }
    }

    // Runs every statement in sql. params (an array) are bound to the first
    // statement that has parameters. Returns the rows of the last statement
    // that returned any, as objects keyed by column name.
    all(sql, params) {
      const [zsql] = allocStr(sql), out = alloc(8);
      let rows = [], p = zsql;
      try {
        for (;;) {
          let rc = x.sqlite3_prepare_v2(this.h, p, -1, out, out + 4);
          if (rc !== SQLITE_OK) throw this.#fail(rc);
          const st = u32(out);
          p = u32(out + 4);
          if (!st) { if (!mem()[p]) break; continue; }
          try {
            const np = x.sqlite3_bind_parameter_count(st);
            if (np && params) {
              if (params.length !== np) throw new SqliteError(`immu-sqlite: statement has ${np} parameters, ${params.length} given`, 21);
              for (let i = 0; i < np; i++) this.#bind(st, i + 1, params[i]);
              params = undefined;
            }
            const nc = x.sqlite3_column_count(st), names = [];
            for (let i = 0; i < nc; i++) names.push(cstr(x.sqlite3_column_name(st, i)));
            const got = [];
            while ((rc = x.sqlite3_step(st)) === SQLITE_ROW) {
              const row = {};
              for (let i = 0; i < nc; i++) row[names[i]] = this.#column(st, i);
              got.push(row);
            }
            if (rc !== SQLITE_DONE) throw this.#fail(rc);
            if (nc) rows = got;
          } finally { x.sqlite3_finalize(st); }
        }
      } finally { x.free(zsql); x.free(out); }
      return rows;
    }

    exec(sql, params) { this.all(sql, params); }
    get(sql, params) { return this.all(sql, params)[0]; }
    // First column of the first row.
    value(sql, params) { const r = this.all(sql, params)[0]; return r === undefined ? undefined : Object.values(r)[0]; }

    close() {
      if (!this.h) return;
      const rc = x.sqlite3_close_v2(this.h);
      this.h = 0;
      if (rc !== SQLITE_OK) throw new SqliteError("immu-sqlite: close failed", rc);
    }
  }

  return {
    // The extension is registered on every connection opened here.
    open(name, flags = OPEN_READWRITE | OPEN_CREATE) {
      const [z] = allocStr(name), out = alloc(4);
      const rc = x.immu_wasm_open(z, flags, out);
      const h = u32(out);
      x.free(z); x.free(out);
      const db = new Database(h);
      if (rc !== SQLITE_OK) {
        const e = h ? new SqliteError(cstr(x.sqlite3_errmsg(h)), rc) : new SqliteError("immu-sqlite: out of memory", rc);
        if (hostError) { e.cause = hostError; hostError = null; }
        if (h) x.sqlite3_close_v2(h);
        throw e;
      }
      return db;
    },
    // SQLITE_IOCAP_* bits reported for every file; 0 unless the host sets it.
    setDeviceCharacteristics(bits) { x.immu_wasm_set_iocap(bits); },
    get memoryBytes() { return x.memory.buffer.byteLength; },
  };
}
