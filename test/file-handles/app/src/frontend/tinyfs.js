// SPIKE(file-handles): a PGlite filesystem whose files are real files on
// disk, reached with synchronous XHR to the launcher's /__tiny/spike/fs/.
// Runs only in a Worker (blocking XHR). Every PGlite path is under dataDir.
import { BaseFilesystem } from './vendor/pglite/fs/base.js';
import { SBClient } from './sbclient.js';

const ERRNO = { EBADF: 8, EEXIST: 20, EINVAL: 28, EISDIR: 31, ENOENT: 44, ENOTDIR: 54, ENOTEMPTY: 55 };
class FsErr extends Error {
  constructor(name) { super(name); this.code = ERRNO[name] ?? ERRNO.EINVAL; }
}
const S_IFDIR = 0o040000, S_IFREG = 0o100000;

export class TinyFS extends BaseFilesystem {
  constructor(dataDir, { durable = 'wal', debug = false, sb = null } = {}) {
    super(dataDir, { debug });
    // Windows spike: an ArrayBuffer from the launcher's shared-buffer
    // transport replaces sync XHR (same ops, same answers; sbclient.js).
    this.sb = sb ? new SBClient(sb) : null;
    this.rel = dataDir.replace(/^\/+/, '');
    this.base = '/__tiny/spike/fs/' + dataDir;
    this.durable = durable;       // 'none' | 'wal' (fsync pg_wal on sync) | 'all'
    this.stats = { xhr: 0, reads: 0, writes: 0, meta: 0, fsyncs: 0, readBytes: 0, writeBytes: 0 };
    this.cache = new Map();       // path → FsStats (we are the only writer)
    this.fds = new Map();
    this.nextFd = 1;
    this.dirty = new Set();
  }

  // --- transport ----------------------------------------------------------
  #url(path, q) { return this.base + path + (q ? '?' + q : ''); }
  #post(path, q) {
    this.stats.xhr++; this.stats.meta++;
    if (this.sb) {
      const r = this.sb.json('POST', this.rel + path + (q ? '?' + q : ''));
      if (r.err) throw new FsErr(r.err);
      return r;
    }
    const x = new XMLHttpRequest();
    x.open('POST', this.#url(path, q), false);
    x.send();
    const r = JSON.parse(x.responseText || '{}');
    if (r.err) throw new FsErr(r.err);
    return r;
  }

  async init(pg, opts) {
    try { this.#post('', 'op=mkdir'); } catch (e) { if (e.message !== 'EEXIST') throw e; }
    return super.init(pg, opts);
  }

  async syncToFs(relaxed = false) {
    if (relaxed || this.durable === 'none') { this.dirty.clear(); return; }
    for (const p of this.dirty) {
      if (this.durable === 'all' || p.startsWith('/pg_wal')) {
        try { this.#post(p, 'op=fsync'); this.stats.fsyncs++; } catch { /* deleted since */ }
      }
    }
    this.dirty.clear();
  }

  // --- Filesystem API (blocking, Node-shaped) -----------------------------
  lstat(path) {
    const hit = this.cache.get(path);
    if (hit) return hit;
    const r = this.#post(path, 'op=stat');
    const size = r.size;
    const st = {
      dev: 0, ino: 0, mode: r.mode, nlink: 1, uid: 0, gid: 0, rdev: 0, size,
      blksize: 4096, blocks: Math.ceil(size / 4096), atime: r.mtime, mtime: r.mtime, ctime: r.mtime,
    };
    this.cache.set(path, st);
    return st;
  }
  fstat(fd) { return this.lstat(this.#fdPath(fd)); }
  chmod() {}
  utimes() {}

  open(path) {
    const st = this.lstat(path);
    if ((st.mode & 0o170000) === S_IFDIR) throw new FsErr('EISDIR');
    const fd = this.nextFd++;
    this.fds.set(fd, path);
    return fd;
  }
  close(fd) { this.fds.delete(fd); }

  read(fd, buffer, offset, length, position) {
    const path = this.#fdPath(fd);
    this.stats.xhr++; this.stats.reads++;
    if (this.sb) {
      const n = this.sb.call('GET', `${this.rel}${path}?at=${position}&len=${length}`);
      new Uint8Array(buffer.buffer, buffer.byteOffset + offset, n).set(this.sb.data(n));
      this.stats.readBytes += n;
      return n;
    }
    const x = new XMLHttpRequest();
    x.open('GET', this.#url(path, `at=${position}&len=${length}`), false);
    x.responseType = 'arraybuffer';
    x.send();
    const got = new Uint8Array(x.response);
    new Uint8Array(buffer.buffer, buffer.byteOffset + offset, got.length).set(got);
    this.stats.readBytes += got.length;
    return got.length;
  }

  // EMFS passes the WASM heap's ArrayBuffer here, not a view.
  write(fd, buffer, offset, length, position) {
    const path = this.#fdPath(fd);
    this.stats.xhr++; this.stats.writes++;
    let r;
    if (this.sb) {
      r = this.sb.json('PUT', `${this.rel}${path}?at=${position}`, new Uint8Array(buffer, offset, length));
    } else {
      const x = new XMLHttpRequest();
      x.open('PUT', this.#url(path, `at=${position}`), false);
      // A copy: WebKit won't send a view over the (growable) WASM memory.
      x.send(new Uint8Array(buffer, offset, length).slice());
      r = JSON.parse(x.responseText || '{}');
    }
    if (r.err) throw new FsErr(r.err);
    this.stats.writeBytes += r.n;
    const st = this.cache.get(path);
    if (st && position + r.n > st.size) { st.size = position + r.n; st.blocks = Math.ceil(st.size / 4096); }
    this.dirty.add(path);
    return r.n;
  }

  writeFile(path, data, opts) {
    this.#post(path, 'op=create');
    this.cache.delete(path);
    const bytes = typeof data === 'string' ? new TextEncoder().encode(data) : data;
    if (bytes.length) {
      this.#post(path, 'op=truncate&n=0');
      const fd = this.open(path);
      try { this.write(fd, bytes.buffer, bytes.byteOffset, bytes.length, 0); } finally { this.close(fd); }
    }
  }
  mkdir(path) { this.#post(path, 'op=mkdir'); this.cache.delete(path); }
  readdir(path) { return this.#post(path, 'op=readdir').names; }
  rename(from, to) {
    this.#post(from, 'op=rename&to=' + encodeURIComponent(this.dataDir + to));
    this.#forget(from); this.#forget(to);
  }
  rmdir(path) { this.#post(path, 'op=rmdir'); this.#forget(path); }
  unlink(path) { this.#post(path, 'op=unlink'); this.#forget(path); this.dirty.delete(path); }
  truncate(path, len = 0) {
    this.#post(path, `op=truncate&n=${len}`);
    const st = this.cache.get(path);
    if (st) { st.size = len; st.blocks = Math.ceil(len / 4096); }
    this.dirty.add(path);
  }

  #forget(path) {
    for (const k of this.cache.keys()) if (k === path || k.startsWith(path + '/')) this.cache.delete(k);
  }
  #fdPath(fd) {
    const p = this.fds.get(fd);
    if (!p) throw new FsErr('EBADF');
    return p;
  }
}
