// SPDX-License-Identifier: AGPL-3.0-only
// A file system in memory for immu-sqlite.mjs: the reference implementation
// of the vfs interface, used by the tests. Nothing here is durable; a state
// published from a database on this VFS proves nothing about a disk.
//
// counters: { read, write, sync, open, delete } calls so far, for tests.

class MemFile {
  constructor(vfs, name) { this.vfs = vfs; this.name = name; }
  get #f() { return this.vfs.files.get(this.name); }

  read(buf, offset) {
    this.vfs.counters.read++;
    const f = this.#f;
    if (offset >= f.size) return 0;
    const n = Math.min(buf.length, f.size - offset);
    buf.set(f.data.subarray(offset, offset + n));
    return n;
  }

  write(buf, offset) {
    this.vfs.counters.write++;
    const f = this.#f, end = offset + buf.length;
    if (end > f.data.length) {
      const grown = new Uint8Array(Math.max(end, f.data.length * 2, 65536));
      grown.set(f.data.subarray(0, f.size));
      f.data = grown;
    }
    if (offset > f.size) f.data.fill(0, f.size, offset);
    f.data.set(buf, offset);
    if (end > f.size) f.size = end;
  }

  truncate(size) { const f = this.#f; if (size < f.size) f.size = size; }
  sync() { this.vfs.counters.sync++; }
  size() { return this.#f.size; }
  close() {}
}

export class MemVfs {
  constructor() {
    this.files = new Map(); // name -> { data: Uint8Array, size }
    this.counters = { read: 0, write: 0, sync: 0, open: 0, delete: 0 };
  }

  open(name, flags) {
    this.counters.open++;
    if (!this.files.has(name)) {
      if (!(flags & 0x4)) return null; // SQLITE_OPEN_CREATE
      this.files.set(name, { data: new Uint8Array(0), size: 0 });
    }
    return new MemFile(this, name);
  }

  delete(name) { this.counters.delete++; this.files.delete(name); }
  exists(name) { return this.files.has(name); }

  // The file's bytes (a copy), or undefined.
  export(name) { const f = this.files.get(name); return f && f.data.slice(0, f.size); }
  // Create or replace a file from bytes.
  import(name, bytes) { this.files.set(name, { data: Uint8Array.from(bytes), size: bytes.length }); }
}
