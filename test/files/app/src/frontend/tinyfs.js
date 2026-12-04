// TinyFS: a PGlite filesystem on real files, through tiny.files in a
// Worker. NOT part of tinyjs: this is the adapter the example app ships
// (copy it, or publish it). Works on any directory handle the page passed
// in (tiny.files.forWorker → files.fromMessage), e.g. a folder under
// tiny.files.getDirectory().
//
//   import { files } from '/__tiny/files.js';
//   const fs = new TinyFS(files.fromMessage(msg));
//   const db = await PGlite.create({ fs });
import { BaseFilesystem } from './vendor/pglite/fs/base.js';
import { files } from '/__tiny/files.js';

// Emscripten's errno numbers (what PGlite's FS layer expects in .code)
const ERRNO = { EBADF: 8, EEXIST: 20, EINVAL: 28, EISDIR: 31, ENOENT: 44, ENOTDIR: 54, ENOTEMPTY: 55, EACCES: 2 };
const NAME2ERRNO = {
  NotFoundError: 'ENOENT', TypeMismatchError: 'ENOTDIR', InvalidModificationError: 'ENOTEMPTY',
  NotAllowedError: 'EACCES', InvalidStateError: 'EBADF',
};
class FsErr extends Error {
  constructor(name) { super(name); this.code = ERRNO[name] ?? ERRNO.EINVAL; }
}
const wrap = (fn) => {
  try { return fn(); } catch (e) {
    if (e instanceof FsErr) throw e;
    throw new FsErr(e?.errno || NAME2ERRNO[e?.name] || 'EINVAL');
  }
};
const S_IFDIR = 0o040000;
const MAX_OPEN = 128; // held launcher-side file handles (an fd each)

export class TinyFS extends BaseFilesystem {
  // dir: a FileSystemDirectoryHandle (the data folder, PGDATA lives in it)
  // durable: 'wal' fsyncs WAL files on sync (default), 'all' every dirty
  // file, 'none' nothing (fast; a power cut can lose recent commits).
  constructor(dir, { durable = 'wal', debug = false } = {}) {
    super('', { debug });
    this.d = files.syncDirectory(dir);
    this.durable = durable;
    this.stats = { calls: 0, reads: 0, writes: 0, meta: 0, fsyncs: 0, writeBytes: 0 };
    this.cache = new Map();   // path → stat (we are the only writer)
    this.handles = new Map(); // path → open sync handle (LRU order)
    this.fds = new Map();     // pg fd → path
    this.nextFd = 1;
    this.dirty = new Set();
  }

  #meta(fn) { this.stats.calls++; this.stats.meta++; return wrap(fn); }
  #h(path) {
    let h = this.handles.get(path);
    if (h) { this.handles.delete(path); this.handles.set(path, h); return h; }
    h = this.#meta(() => this.d.open(path));
    this.handles.set(path, h);
    if (this.handles.size > MAX_OPEN) {
      const [old, oh] = this.handles.entries().next().value;
      this.handles.delete(old);
      oh.close();
    }
    return h;
  }
  #drop(path) {
    for (const [p, h] of this.handles) if (p === path || p.startsWith(path + '/')) { h.close(); this.handles.delete(p); }
    for (const k of this.cache.keys()) if (k === path || k.startsWith(path + '/')) this.cache.delete(k);
  }

  async syncToFs(relaxed = false) {
    if (relaxed || this.durable === 'none') { this.dirty.clear(); return; }
    for (const p of this.dirty) {
      if (this.durable === 'all' || p.startsWith('/pg_wal')) {
        const h = this.handles.get(p);
        try { h ? h.flush() : this.d.flush(p); this.stats.fsyncs++; } catch { /* deleted since */ }
      }
    }
    this.dirty.clear();
  }

  async closeFs() {
    for (const h of this.handles.values()) h.close();
    this.handles.clear();
  }

  // --- the blocking, Node-shaped FS PGlite calls ----------------------------
  lstat(path) {
    const hit = this.cache.get(path);
    if (hit) return hit;
    const r = this.#meta(() => this.d.stat(path));
    const st = {
      dev: 0, ino: 0, mode: r.mode, nlink: 1, uid: 0, gid: 0, rdev: 0, size: r.size,
      blksize: 4096, blocks: Math.ceil(r.size / 4096), atime: r.lastModified, mtime: r.lastModified, ctime: r.lastModified,
    };
    this.cache.set(path, st);
    return st;
  }
  fstat(fd) { return this.lstat(this.#path(fd)); }
  chmod() {}
  utimes() {}

  open(path) {
    if ((this.lstat(path).mode & 0o170000) === S_IFDIR) throw new FsErr('EISDIR');
    const fd = this.nextFd++;
    this.fds.set(fd, path);
    return fd;
  }
  close(fd) { this.fds.delete(fd); }

  read(fd, buffer, offset, length, position) {
    const path = this.#path(fd);
    this.stats.calls++; this.stats.reads++;
    return wrap(() => this.#h(path).read(new Uint8Array(buffer.buffer, buffer.byteOffset + offset, length), { at: position }));
  }
  // EMFS passes the WASM heap's ArrayBuffer here, not a view.
  write(fd, buffer, offset, length, position) {
    const path = this.#path(fd);
    this.stats.calls++; this.stats.writes++;
    const n = wrap(() => this.#h(path).write(new Uint8Array(buffer, offset, length), { at: position }));
    this.stats.writeBytes += n;
    const st = this.cache.get(path);
    if (st && position + n > st.size) { st.size = position + n; st.blocks = Math.ceil(st.size / 4096); }
    this.dirty.add(path);
    return n;
  }

  writeFile(path, data) {
    this.#drop(path);
    this.#meta(() => this.d.writeFile(path, typeof data === 'string' ? data : new Uint8Array(data)));
  }
  mkdir(path) { this.#meta(() => this.d.mkdir(path)); this.cache.delete(path); }
  readdir(path) { return this.#meta(() => this.d.readdir(path)); }
  rename(from, to) { this.#drop(from); this.#drop(to); this.#meta(() => this.d.rename(from, to)); }
  rmdir(path) { this.#drop(path); this.#meta(() => this.d.rmdir(path)); }
  unlink(path) { this.#drop(path); this.#meta(() => this.d.unlink(path)); this.dirty.delete(path); }
  truncate(path, len = 0) {
    const h = this.handles.get(path);
    this.#meta(() => (h ? h.truncate(len) : this.d.truncate(path, len)));
    const st = this.cache.get(path);
    if (st) { st.size = len; st.blocks = Math.ceil(len / 4096); }
    this.dirty.add(path);
  }

  #path(fd) {
    const p = this.fds.get(fd);
    if (!p) throw new FsErr('EBADF');
    return p;
  }
}
