// tiny.files core for the POSIX launchers (macOS and Linux): grants,
// path resolution that never follows a symlink, open files with the spec's
// locks, and the ops behind app://localhost/__tiny/files/<op>. No ObjC, no
// webview: the launcher's app:// handler parses a request into tf::Req,
// calls tf::handle() OFF the UI thread, and sends back tf::Resp (JSON, or
// a file range to stream). TODO-file-handles.md is the spec.
//
// Trust model. The page never names a path it wasn't given: every request
// carries a grant token (header X-Tiny-Files) minted by tf::grant() — from
// the backend (a picker the launcher ran, app.files.grant, a drop) or from
// the "appdir" op (the app's own files folder). A token belongs to one
// window and dies with its document (tf::revoke_win on navigation/close).
// Paths inside a grant are '/'-joined names (no '.', '..', '/', '\', NUL),
// walked from the grant's directory fd with O_NOFOLLOW at every step, so a
// symlink — even one swapped in after the grant — never leads out.
#pragma once
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#ifndef __APPLE__
#include <sys/random.h>
#endif

namespace tf {

struct Fd {
  int fd;
  explicit Fd(int f) : fd(f) {}
  ~Fd() { if (fd >= 0) ::close(fd); }
  Fd(const Fd &) = delete;
  Fd &operator=(const Fd &) = delete;
};
using FdP = std::shared_ptr<Fd>;

struct Grant {
  std::string token, win, path; // path: the real path at grant time
  bool dir = true, write = false;
  FdP base;          // dir grant: the directory; file grant: its parent
  std::string leaf;  // file grant: the file's name in base
};
using GrantP = std::shared_ptr<Grant>;

// An open file: a sync access handle, a writable's swap file, or a
// syncDirectory open. Locks are per inode, app-wide (not per window).
struct Open {
  std::string id, token, win, lockKey, lockMode;
  bool excl = false, write = false;
  FdP fd;
  // writable: fd is the swap file; close() renames it over target
  bool swap = false;
  FdP dir;
  std::string swapName, target;
};
using OpenP = std::shared_ptr<Open>;

struct UrlTok { std::string token, win, rel; };

struct Lock { std::string mode; bool excl; int n; };

struct State {
  std::mutex mx;
  std::map<std::string, GrantP> grants;
  std::map<std::string, OpenP> opens;
  std::map<std::string, UrlTok> urls;
  std::map<std::string, Lock> locks;
  std::string appdir;
};
inline State &S() { static State s; return s; }

inline std::string rand_hex(int bytes) {
  unsigned char b[32];
#ifdef __APPLE__
  arc4random_buf(b, (size_t)bytes);
#else
  if (getrandom(b, (size_t)bytes, 0) != bytes) abort(); // never a weak token
#endif
  static const char *hx = "0123456789abcdef";
  std::string s;
  for (int i = 0; i < bytes; i++) { s += hx[b[i] >> 4]; s += hx[b[i] & 15]; }
  return s;
}

inline std::string jstr(const std::string &s) {
  std::string o = "\"";
  for (unsigned char c : s) {
    if (c == '"' || c == '\\') { o += '\\'; o += (char)c; }
    else if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
    else o += (char)c;
  }
  return o + "\"";
}

// Error codes the client maps to the spec's DOMException names.
inline std::string ecode(int e) {
  switch (e) {
    case ENOENT: return "ENOENT";
    case EEXIST: return "EEXIST";
    case ENOTDIR: return "ENOTDIR";
    case EISDIR: return "EISDIR";
    case ENOTEMPTY: return "ENOTEMPTY";
    case EBADF: return "EBADF";
    case EINVAL: return "EINVAL";
    case EACCES: case EPERM: return "EACCES";
    case EROFS: return "EROFS";
    case ELOOP: return "ELOOP";
    case ENOSPC: return "ENOSPC";
    case EBUSY: return "ELOCKED";
    case EMFILE: return "EMFILE";
    case EXDEV: return "EXDEV";
    default: return "E" + std::to_string(e);
  }
}
inline std::string jerr(int e) { return "{\"err\":\"" + ecode(e) + "\"}"; }

// The spec's name rules, plus '\' everywhere (Windows can't hold one) and a
// byte cap that every filesystem we run on accepts.
inline bool valid_name(const std::string &s) {
  if (s.empty() || s == "." || s == ".." || s.size() > 255) return false;
  for (char c : s)
    if (c == '/' || c == '\\' || c == '\0') return false;
  return true;
}
inline bool split_rel(const std::string &rel, std::vector<std::string> &out) {
  out.clear();
  if (rel.empty()) return true;
  size_t i = 0;
  while (true) {
    size_t j = rel.find('/', i);
    std::string seg = rel.substr(i, j == std::string::npos ? std::string::npos : j - i);
    if (!valid_name(seg)) return false;
    out.push_back(seg);
    if (j == std::string::npos) return true;
    i = j + 1;
  }
}

// --- locks (the spec's: an exclusive holder excludes all; shared holders
// coexist only in the same mode) ----------------------------------------
inline std::string inode_key(int fd) {
  struct stat st;
  if (fstat(fd, &st) != 0) return "";
  return std::to_string((unsigned long long)st.st_dev) + ":" +
         std::to_string((unsigned long long)st.st_ino);
}
// with S().mx held
inline bool lock_take(const std::string &key, const std::string &mode, bool excl) {
  auto it = S().locks.find(key);
  if (it == S().locks.end()) { S().locks[key] = {mode, excl, 1}; return true; }
  if (excl || it->second.excl || it->second.mode != mode) return false;
  it->second.n++;
  return true;
}
inline void lock_drop(const std::string &key) {
  auto it = S().locks.find(key);
  if (it != S().locks.end() && --it->second.n <= 0) S().locks.erase(it);
}
inline bool locked_excl(const std::string &key) {
  auto it = S().locks.find(key);
  return it != S().locks.end() && (it->second.excl || it->second.mode == "siloed-x");
}
inline bool has_open_for_token(const std::string &token) {
  for (const auto &kv : S().opens)
    if (kv.second->token == token) return true;
  return false;
}
inline size_t count_opens_for_win(const std::string &win) {
  size_t n = 0;
  for (const auto &kv : S().opens)
    if (kv.second->win == win) n++;
  return n;
}
inline std::string pct_encode_seg(const std::string &s) {
  static const char *hx = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : s) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
        c == '-' || c == '_' || c == '.' || c == '~') {
      out += (char)c;
    } else {
      out += '%';
      out += hx[c >> 4];
      out += hx[c & 15];
    }
  }
  return out;
}
// close an open (with S().mx held): drop its lock, discard an uncommitted swap
inline void open_release(const OpenP &o) {
  lock_drop(o->lockKey);
  if (o->swap && o->dir) unlinkat(o->dir->fd, o->swapName.c_str(), 0);
  o->swap = false;
}

// --- grants ---------------------------------------------------------------
// kind: "file" | "directory" | "any". create: a file grant may create the
// file (the save picker's case); never truncates. Returns the JSON the
// backend relays to the page: {t,name,kind,write} or {err}.
inline std::string grant(const std::string &win, const std::string &path,
                         std::string kind, bool write, bool create) {
  if (path.empty() || path[0] != '/') return jerr(EINVAL);
  char real[PATH_MAX];
  std::string rp;
  struct stat st;
  if (realpath(path.c_str(), real)) {
    rp = real;
    if (stat(rp.c_str(), &st) != 0) return jerr(errno);
  } else if (errno == ENOENT && create && kind == "file") {
    // a new file: its folder must exist; create it there
    std::string dir = path.substr(0, path.rfind('/'));
    std::string leaf = path.substr(path.rfind('/') + 1);
    if (!valid_name(leaf) || !realpath(dir.empty() ? "/" : dir.c_str(), real)) return jerr(ENOENT);
    rp = std::string(real) + (std::string(real) == "/" ? "" : "/") + leaf;
    int fd = open(rp.c_str(), O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) return jerr(errno);
    fstat(fd, &st);
    close(fd);
  } else {
    return jerr(errno);
  }
  bool isdir = S_ISDIR(st.st_mode);
  if (!isdir && !S_ISREG(st.st_mode)) return jerr(EINVAL);
  if (kind == "any") kind = isdir ? "directory" : "file";
  if ((kind == "directory") != isdir) return jerr(isdir ? EISDIR : ENOTDIR);
  auto g = std::make_shared<Grant>();
  g->win = win; g->path = rp; g->dir = isdir; g->write = write;
  if (isdir) {
    int fd = open(rp.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return jerr(errno);
    g->base = std::make_shared<Fd>(fd);
  } else {
    size_t sl = rp.rfind('/');
    std::string dir = sl == 0 ? "/" : rp.substr(0, sl);
    g->leaf = rp.substr(sl + 1);
    int fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return jerr(errno);
    g->base = std::make_shared<Fd>(fd);
  }
  std::string name = rp == "/" ? "/" : rp.substr(rp.rfind('/') + 1);
  std::lock_guard<std::mutex> lk(S().mx);
  // the same thing granted to the same window again: the same token
  for (auto &kv : S().grants) {
    GrantP h = kv.second;
    if (h->win == win && h->path == rp && h->dir == isdir && h->write == write)
      return "{\"t\":" + jstr(h->token) + ",\"name\":" + jstr(name) + ",\"kind\":" +
             jstr(kind) + ",\"write\":" + (write ? "true" : "false") + "}";
  }
  g->token = rand_hex(16);
  S().grants[g->token] = g;
  return "{\"t\":" + jstr(g->token) + ",\"name\":" + jstr(name) + ",\"kind\":" + jstr(kind) +
         ",\"write\":" + (write ? "true" : "false") + "}";
}

// A window's document went away (navigation, reload, close): every grant,
// open file, lock and url it held goes with it.
inline void revoke_win(const std::string &win) {
  std::lock_guard<std::mutex> lk(S().mx);
  for (auto it = S().opens.begin(); it != S().opens.end();) {
    if (it->second->win == win) { open_release(it->second); it = S().opens.erase(it); }
    else ++it;
  }
  for (auto it = S().urls.begin(); it != S().urls.end();)
    it = it->second.win == win ? S().urls.erase(it) : std::next(it);
  for (auto it = S().grants.begin(); it != S().grants.end();)
    it = it->second->win == win ? S().grants.erase(it) : std::next(it);
}

// requestPermission({ mode: 'readwrite' }) on a read grant. The backend
// asks first with commit=false to learn what to name in its question, then
// (the user said yes) commit=true makes the grant read-write.
inline std::string upgrade(const std::string &win, const std::string &token, bool commit) {
  std::lock_guard<std::mutex> lk(S().mx);
  auto it = S().grants.find(token);
  if (it == S().grants.end() || it->second->win != win) return "{\"err\":\"EREVOKED\"}";
  GrantP g = it->second;
  if (commit && !g->write) {
    auto ng = std::make_shared<Grant>(*g);
    ng->write = true;
    it->second = ng;
    g = ng;
  }
  std::string name = g->dir ? g->path.substr(g->path.rfind('/') + 1) : g->leaf;
  return "{\"name\":" + jstr(name) + ",\"path\":" + jstr(g->path) + ",\"kind\":" +
         (g->dir ? "\"directory\"" : "\"file\"") + ",\"write\":" + (g->write ? "true" : "false") + "}";
}

inline void set_appdir(const std::string &d) {
  std::lock_guard<std::mutex> lk(S().mx);
  S().appdir = d;
}

// --- requests ---------------------------------------------------------------
struct Req {
  std::string win, method, op, token;
  std::map<std::string, std::string> q;
  std::string body;
  bool has_body = false;
};
struct Resp {
  std::string json;      // the answer, unless fd is set
  FdP fd;                // stream [at, at+len) of this file
  long long at = 0, len = 0, size = 0;
  double mtime = 0;
};

inline std::string qs(const Req &r, const char *k) {
  auto it = r.q.find(k);
  return it == r.q.end() ? "" : it->second;
}
inline long long qn(const Req &r, const char *k, long long def = 0) {
  auto it = r.q.find(k);
  if (it == r.q.end() || it->second.empty()) return def;
  return strtoll(it->second.c_str(), nullptr, 10);
}

// Resolve rel under a grant to (directory fd, leaf). leaf "" means the
// grant's root itself (a directory grant with rel ""). 0 or an errno.
inline int resolve(const Grant &g, const std::string &rel, FdP &dir, std::string &leaf) {
  std::vector<std::string> segs;
  if (!split_rel(rel, segs)) return EINVAL;
  if (!g.dir) {
    if (!segs.empty()) return ENOTDIR;
    dir = g.base; leaf = g.leaf;
    return 0;
  }
  dir = g.base;
  leaf.clear();
  if (segs.empty()) return 0;
  for (size_t i = 0; i + 1 < segs.size(); i++) {
    int fd = openat(dir->fd, segs[i].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
      // Linux says ENOTDIR for a symlink under O_DIRECTORY|O_NOFOLLOW
      // (macOS ELOOP); name it a link either way
      int e = errno;
      struct stat st;
      if (e == ENOTDIR && fstatat(dir->fd, segs[i].c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 &&
          S_ISLNK(st.st_mode))
        e = ELOOP;
      return e;
    }
    dir = std::make_shared<Fd>(fd);
  }
  leaf = segs.back();
  return 0;
}
inline int lstat_at(const FdP &dir, const std::string &leaf, struct stat *st) {
  if (leaf.empty()) return fstat(dir->fd, st) == 0 ? 0 : errno;
  if (fstatat(dir->fd, leaf.c_str(), st, AT_SYMLINK_NOFOLLOW) != 0) return errno;
  if (S_ISLNK(st->st_mode)) return ELOOP;
  return 0;
}
// open a regular file at (dir, leaf), never through a symlink (O_NONBLOCK avoids FIFO deadlocks)
inline int open_at(const FdP &dir, const std::string &leaf, int flags, FdP &out) {
  if (leaf.empty()) return EISDIR;
  int fd = openat(dir->fd, leaf.c_str(), flags | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0644);
  if (fd < 0) return errno == ELOOP ? ELOOP : errno;
  struct stat st;
  if (fstat(fd, &st) != 0) {
    int e = errno;
    close(fd);
    return e;
  }
  if (!S_ISREG(st.st_mode)) {
    int e = S_ISDIR(st.st_mode) ? EISDIR : EINVAL;
    close(fd);
    return e;
  }
  out = std::make_shared<Fd>(fd);
  return 0;
}
inline double mtime_ms(const struct stat &st) {
#ifdef __APPLE__
  return st.st_mtimespec.tv_sec * 1000.0 + st.st_mtimespec.tv_nsec / 1e6;
#else
  return st.st_mtim.tv_sec * 1000.0 + st.st_mtim.tv_nsec / 1e6;
#endif
}
inline std::string stat_json(const struct stat &st) {
  return std::string("{\"kind\":") + (S_ISDIR(st.st_mode) ? "\"directory\"" : "\"file\"") +
         ",\"size\":" + std::to_string((long long)st.st_size) +
         ",\"mtime\":" + std::to_string((long long)mtime_ms(st)) +
         ",\"mode\":" + std::to_string((unsigned)st.st_mode) +
         ",\"id\":\"" + std::to_string((unsigned long long)st.st_dev) + ":" +
         std::to_string((unsigned long long)st.st_ino) + "\"}";
}

inline int full_write(int fd, const char *p, long long n, long long at) {
  long long done = 0;
  while (done < n) {
    ssize_t w = pwrite(fd, p + done, (size_t)(n - done), at + done);
    if (w < 0 && errno == EINTR) continue;
    if (w < 0) return errno;
    done += w;
  }
  return 0;
}
inline int fsync_fd(int fd) {
#ifdef __APPLE__
  // fsync on macOS leaves data in the drive's cache; F_FULLFSYNC is what
  // survives a power cut (and what SQLite's fullfsync uses).
  if (fcntl(fd, F_FULLFSYNC) == 0) return 0;
#endif
  return fsync(fd) == 0 ? 0 : errno;
}

// rename that refuses to replace an existing target (EEXIST): a file
// grant may rename its file, but its folder isn't granted, so a sibling
// must never be overwritten through it.
inline int rename_noreplace(int fdir, const char *from, int tdir, const char *to) {
#ifdef __APPLE__
  return renameatx_np(fdir, from, tdir, to, RENAME_EXCL) == 0 ? 0 : errno;
#else
  return renameat2(fdir, from, tdir, to, RENAME_NOREPLACE) == 0 ? 0 : errno;
#endif
}
inline std::string inode_key_at(const FdP &dir, const std::string &leaf) {
  int fd = openat(dir->fd, leaf.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) return "";
  std::string k = inode_key(fd);
  close(fd);
  return k;
}

// Recursive delete under a directory fd, never following a symlink (unlinks it)
inline int remove_tree(int dfd, const std::string &name, int depth = 0) {
  if (depth >= 128) return ELOOP;
  int fd = openat(dfd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return unlinkat(dfd, name.c_str(), 0) == 0 ? 0 : errno;
  DIR *d = fdopendir(fd);
  if (!d) { close(fd); return errno; }
  std::vector<std::string> kids;
  while (struct dirent *de = readdir(d))
    if (strcmp(de->d_name, ".") && strcmp(de->d_name, "..")) kids.push_back(de->d_name);
  int e = 0;
  for (auto &k : kids) {
    struct stat st;
    if (fstatat(dirfd(d), k.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
    int r = S_ISDIR(st.st_mode) ? remove_tree(dirfd(d), k, depth + 1)
                                : (unlinkat(dirfd(d), k.c_str(), 0) == 0 ? 0 : errno);
    if (r && !e) e = r;
  }
  closedir(d);
  if (e) return e;
  return unlinkat(dfd, name.c_str(), AT_REMOVEDIR) == 0 ? 0 : errno;
}

// list a directory fd: files and directories only (symlinks and the rest
// can't be opened through a grant, so they aren't shown)
inline void list_dir(int dfd, const std::string &prefix, bool withStat, bool recursive,
                     std::string &out, bool &first, int depth = 0) {
  int fd = dup(dfd);
  if (fd < 0) return;
  DIR *d = fdopendir(fd);
  if (!d) { close(fd); return; }
  rewinddir(d);
  std::vector<std::pair<std::string, bool>> subdirs;
  while (struct dirent *de = readdir(d)) {
    if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
    struct stat st;
    if (fstatat(dirfd(d), de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
    bool isdir = S_ISDIR(st.st_mode);
    if (!isdir && !S_ISREG(st.st_mode)) continue;
    std::string p = prefix + de->d_name;
    out += first ? "" : ",";
    first = false;
    out += "{\"name\":" + jstr(p) + ",\"kind\":" + (isdir ? "\"directory\"" : "\"file\"");
    if (withStat)
      out += ",\"size\":" + std::to_string((long long)st.st_size) +
             ",\"mtime\":" + std::to_string((long long)mtime_ms(st));
    out += "}";
    if (isdir && recursive && depth < 64) subdirs.push_back({de->d_name, true});
  }
  for (auto &sd : subdirs) {
    int sfd = openat(dirfd(d), sd.first.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (sfd < 0) continue;
    list_dir(sfd, prefix + sd.first + "/", withStat, recursive, out, first, depth + 1);
    close(sfd);
  }
  closedir(d);
}

inline GrantP grant_for(const Req &r) {
  std::lock_guard<std::mutex> lk(S().mx);
  auto it = S().grants.find(r.token);
  if (it == S().grants.end() || it->second->win != r.win) return nullptr;
  return it->second;
}
inline OpenP open_for(const Req &r) {
  std::lock_guard<std::mutex> lk(S().mx);
  auto it = S().opens.find(qs(r, "f"));
  if (it == S().opens.end() || it->second->token != r.token || it->second->win != r.win)
    return nullptr;
  return it->second;
}

// The ops. Runs off the UI thread. Every answer is 200 + JSON ({err} on
// failure) except reads, which hand back a file range in resp.fd.
inline void handle(const Req &r, Resp &out) {
  const std::string &op = r.op;
  if (op == "appdir") {
    std::string d;
    { std::lock_guard<std::mutex> lk(S().mx); d = S().appdir; }
    if (d.empty()) { out.json = jerr(ENOENT); return; }
    // mkdir -p (the data dir exists; files/ under it may not)
    for (size_t i = 1; i <= d.size(); i++)
      if (i == d.size() || d[i] == '/') mkdir(d.substr(0, i).c_str(), 0755);
    out.json = grant(r.win, d, "directory", true, false);
    return;
  }
  GrantP g = grant_for(r);
  if (!g) { out.json = "{\"err\":\"EREVOKED\"}"; return; }
  const std::string p = qs(r, "p");

  if (op == "info") {
    std::string name = g->dir ? g->path.substr(g->path.rfind('/') + 1) : g->leaf;
    out.json = std::string("{\"kind\":") + (g->dir ? "\"directory\"" : "\"file\"") +
               ",\"name\":" + jstr(g->path == "/" ? "/" : name) +
               ",\"write\":" + (g->write ? "true" : "false") + "}";
    return;
  }

  // ops on an open file: f=<id>
  if (op == "read" && !qs(r, "f").empty()) {
    OpenP o = open_for(r);
    if (!o) { out.json = jerr(EBADF); return; }
    struct stat st;
    if (fstat(o->fd->fd, &st) != 0) { out.json = jerr(errno); return; }
    long long at = std::max(0LL, qn(r, "at")), len = qn(r, "len", -1);
    if (at > st.st_size) at = st.st_size;
    if (len < 0 || len > st.st_size - at) len = st.st_size - at;
    out.fd = o->fd; out.at = at; out.len = len; out.size = st.st_size; out.mtime = mtime_ms(st);
    return;
  }
  if (op == "write" || op == "ftruncate" || op == "fsize" || op == "flush" || op == "close") {
    if (op == "close") {
      // Atomically claim the open handle so a concurrent double-close can never
      // run lock_drop() twice and release another handle's inode lock.
      OpenP o;
      {
        std::lock_guard<std::mutex> lk(S().mx);
        auto it = S().opens.find(qs(r, "f"));
        if (it == S().opens.end() || it->second->token != r.token || it->second->win != r.win) {
          out.json = jerr(EBADF);
          return;
        }
        o = it->second;
        S().opens.erase(it);
      }
      int e = 0;
      bool commit = qs(r, "commit") == "1";
      if (o->swap && commit) fsync_fd(o->fd->fd);
      {
        std::lock_guard<std::mutex> lk(S().mx);
        if (o->swap && commit) {
          auto gi = S().grants.find(r.token);
          if (gi == S().grants.end() || gi->second->win != r.win ||
              (!gi->second->dir && gi->second->leaf != o->target)) {
            e = EACCES;
          } else if (renameat(o->dir->fd, o->swapName.c_str(), o->dir->fd, o->target.c_str()) != 0) {
            e = errno;
          } else {
            o->swap = false;
          }
        }
        open_release(o);
      }
      out.json = e ? jerr(e) : "{}";
      return;
    }
    OpenP o = open_for(r);
    if (!o) { out.json = jerr(EBADF); return; }
    int e = 0;
    if (op == "write") {
      if (!o->write) e = EACCES;
      else e = full_write(o->fd->fd, r.body.data(), (long long)r.body.size(), std::max(0LL, qn(r, "at")));
      out.json = e ? jerr(e) : "{\"n\":" + std::to_string(r.body.size()) + "}";
    } else if (op == "ftruncate") {
      if (!o->write) e = EACCES;
      else if (ftruncate(o->fd->fd, std::max(0LL, qn(r, "n"))) != 0) e = errno;
      out.json = e ? jerr(e) : "{}";
    } else if (op == "fsize") {
      struct stat st;
      out.json = fstat(o->fd->fd, &st) == 0 ? "{\"size\":" + std::to_string((long long)st.st_size) + "}"
                                            : jerr(errno);
    } else {
      e = o->write ? fsync_fd(o->fd->fd) : 0;
      out.json = e ? jerr(e) : "{}";
    }
    return;
  }

  FdP dir;
  std::string leaf;
  // mkdir -p walks (and creates) the parents itself
  const bool mkdirp = op == "mkdir" && qs(r, "recursive") == "1";
  int e = mkdirp ? 0 : resolve(*g, p, dir, leaf);
  if (e) { out.json = jerr(e); return; }
  struct stat st;
  const bool w = g->write;

  if (op == "stat") {
    e = lstat_at(dir, leaf, &st);
    out.json = e ? jerr(e) : stat_json(st);
  } else if (op == "get") {
    // getFileHandle / getDirectoryHandle: make sure it exists as that kind
    bool wantDir = qs(r, "kind") == "directory", create = qs(r, "create") == "1";
    e = lstat_at(dir, leaf, &st);
    if (e == ENOENT && create) {
      if (!w) e = EROFS;
      else if (wantDir) e = mkdirat(dir->fd, leaf.c_str(), 0755) == 0 ? 0 : errno;
      else {
        int fd = openat(dir->fd, leaf.c_str(), O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0644);
        e = fd < 0 ? errno : (close(fd), 0);
      }
      if (e == EEXIST) e = lstat_at(dir, leaf, &st);  // raced: check its kind below
      else if (!e) { out.json = "{}"; return; }
    }
    if (!e && S_ISDIR(st.st_mode) != wantDir) e = wantDir ? ENOTDIR : EISDIR;
    out.json = e ? jerr(e) : "{}";
  } else if (op == "list") {
    if (!leaf.empty() || !g->dir) {
      int fd = leaf.empty() ? -1 : openat(dir->fd, leaf.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      if (fd < 0) { out.json = jerr(leaf.empty() ? ENOTDIR : errno); return; }
      dir = std::make_shared<Fd>(fd);
    }
    std::string arr;
    bool first = true;
    list_dir(dir->fd, "", qs(r, "stat") == "1", qs(r, "recursive") == "1", arr, first);
    out.json = "{\"entries\":[" + arr + "]}";
  } else if (op == "remove" || op == "unlink" || op == "rmdir") {
    if (!w) { out.json = jerr(EROFS); return; }
    if (leaf.empty() || !g->dir) { out.json = jerr(EACCES); return; } // never the grant's own root
    e = lstat_at(dir, leaf, &st);
    if (!e) {
      int fd = S_ISREG(st.st_mode) ? openat(dir->fd, leaf.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK) : -1;
      if (fd >= 0) {
        std::string key = inode_key(fd);
        close(fd);
        std::lock_guard<std::mutex> lk(S().mx);
        if (locked_excl(key)) e = EBUSY;
      }
    }
    if (!e) {
      if (op == "unlink") e = S_ISDIR(st.st_mode) ? EISDIR : (unlinkat(dir->fd, leaf.c_str(), 0) ? errno : 0);
      else if (op == "rmdir") e = !S_ISDIR(st.st_mode) ? ENOTDIR : (unlinkat(dir->fd, leaf.c_str(), AT_REMOVEDIR) ? errno : 0);
      else if (!S_ISDIR(st.st_mode)) e = unlinkat(dir->fd, leaf.c_str(), 0) ? errno : 0;
      else if (qs(r, "recursive") == "1") e = remove_tree(dir->fd, leaf);
      else e = unlinkat(dir->fd, leaf.c_str(), AT_REMOVEDIR) ? errno : 0;
      if (e == EEXIST) e = ENOTEMPTY; // some systems say EEXIST for a non-empty rmdir
    }
    out.json = e ? jerr(e) : "{}";
  } else if (op == "mkdir") {
    if (!w) { out.json = jerr(EROFS); return; }
    if (mkdirp) {
      std::vector<std::string> segs;
      if (!split_rel(p, segs) || !g->dir || segs.size() > 128) { out.json = jerr(g->dir ? EINVAL : ENOTDIR); return; }
      FdP cur = g->base;
      for (auto &s : segs) {
        if (mkdirat(cur->fd, s.c_str(), 0755) != 0 && errno != EEXIST) { e = errno; break; }
        int fd = openat(cur->fd, s.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) { e = errno; break; }
        cur = std::make_shared<Fd>(fd);
      }
    } else if (leaf.empty()) {
      e = EEXIST;
    } else {
      e = mkdirat(dir->fd, leaf.c_str(), 0755) == 0 ? 0 : errno;
    }
    out.json = e ? jerr(e) : "{}";
  } else if (op == "move") {
    // to: a path in the same grant (a file grant: a new name beside it)
    if (!w) { out.json = jerr(EROFS); return; }
    if (leaf.empty()) { out.json = jerr(EACCES); return; }
    FdP tdir;
    std::string tleaf;
    std::string to = qs(r, "to");
    if (!g->dir) {
      if (!valid_name(to)) { out.json = jerr(EINVAL); return; }
      tdir = g->base; tleaf = to;
    } else if ((e = resolve(*g, to, tdir, tleaf)) || tleaf.empty()) {
      out.json = jerr(e ? e : EACCES);
      return;
    }
    e = lstat_at(dir, leaf, &st);
    if (!e) {
      // neither the file moving nor one it would replace may be locked; for a
      // single-file grant, block move while ANY handle (including siloed
      // writables) is open so a swap commit cannot materialize a second file
      // inside the ungranted parent directory.
      std::string k1 = S_ISREG(st.st_mode) ? inode_key_at(dir, leaf) : "";
      std::string k2 = inode_key_at(tdir, tleaf);
      std::lock_guard<std::mutex> lk(S().mx);
      if ((!g->dir && has_open_for_token(r.token)) ||
          (!k1.empty() && locked_excl(k1)) || (!k2.empty() && locked_excl(k2)))
        e = EBUSY;
    }
    if (!e) {
      if (!g->dir) e = rename_noreplace(dir->fd, leaf.c_str(), tdir->fd, tleaf.c_str());
      else if (renameat(dir->fd, leaf.c_str(), tdir->fd, tleaf.c_str()) != 0) e = errno;
    }
    if (!e && !g->dir) {
      std::lock_guard<std::mutex> lk(S().mx);
      auto gi = S().grants.find(r.token);
      if (gi != S().grants.end() && gi->second->win == r.win) {
        auto ng = std::make_shared<Grant>(*gi->second);
        ng->leaf = tleaf;
        ng->path = ng->path.substr(0, ng->path.rfind('/') + 1) + tleaf;
        gi->second = ng;
      }
    }
    out.json = e ? jerr(e) : "{}";
  } else if (op == "truncate") {
    if (!w) { out.json = jerr(EROFS); return; }
    FdP f;
    e = open_at(dir, leaf, O_WRONLY, f);
    if (!e) {
      std::string k = inode_key(f->fd);
      std::lock_guard<std::mutex> lk(S().mx);
      if (!k.empty() && locked_excl(k)) e = EBUSY;
    }
    if (!e && ftruncate(f->fd, std::max(0LL, qn(r, "n"))) != 0) e = errno;
    out.json = e ? jerr(e) : "{}";
  } else if (op == "fsync") {
    FdP f;
    e = open_at(dir, leaf, O_RDONLY, f);
    if (!e && w) e = fsync_fd(f->fd);
    out.json = e ? jerr(e) : "{}";
  } else if (op == "read") {
    // a path read (getFile, lazy files): no open handle needed
    FdP f;
    e = open_at(dir, leaf, O_RDONLY, f);
    if (e) { out.json = jerr(e); return; }
    fstat(f->fd, &st);
    long long at = std::max(0LL, qn(r, "at")), len = qn(r, "len", -1);
    if (at > st.st_size) at = st.st_size;
    if (len < 0 || len > st.st_size - at) len = st.st_size - at;
    out.fd = f; out.at = at; out.len = len; out.size = st.st_size; out.mtime = mtime_ms(st);
  } else if (op == "open") {
    // mode: readwrite (exclusive) | read-only | readwrite-unsafe (shared) —
    // the sync access handle's modes; unsafe is also syncDirectory's —
    // or writable (createWritable: a swap file, keep=1 copies the original).
    std::string mode = qs(r, "mode");
    bool create = qs(r, "create") == "1";
    bool writable = mode == "writable" || mode == "writable-x";
    if (mode != "readwrite" && mode != "read-only" && mode != "readwrite-unsafe" && !writable) {
      out.json = jerr(EINVAL);
      return;
    }
    bool wantWrite = mode != "read-only";
    if (wantWrite && !w) { out.json = jerr(EROFS); return; }
    FdP f;
    e = open_at(dir, leaf, (wantWrite && !writable ? O_RDWR : O_RDONLY) | (create && w ? O_CREAT : 0), f);
    if (e) { out.json = jerr(e); return; }
    auto o = std::make_shared<Open>();
    o->token = r.token; o->win = r.win; o->write = wantWrite;
    o->lockKey = inode_key(f->fd);
    o->lockMode = writable ? (mode == "writable-x" ? "siloed-x" : "siloed") : mode;
    o->excl = mode == "readwrite" || mode == "writable-x";
    if (writable) {
      fstat(f->fd, &st);
      o->dir = dir; o->target = leaf; o->swap = true;
      int sfd = -1;
      for (int i = 0; i < 8 && sfd < 0; i++) {
        o->swapName = leaf.substr(0, 200) + "." + rand_hex(3) + ".crswap";
        sfd = openat(dir->fd, o->swapName.c_str(), O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                     st.st_mode & 0777);
      }
      if (sfd < 0) { out.json = jerr(errno); return; }
      if (qs(r, "keep") == "1") {
        char buf[1 << 16];
        long long pos = 0;
        ssize_t n;
        while ((n = pread(f->fd, buf, sizeof buf, pos)) > 0) {
          if ((e = full_write(sfd, buf, n, pos))) break;
          pos += n;
        }
        if (e) { close(sfd); unlinkat(dir->fd, o->swapName.c_str(), 0); out.json = jerr(e); return; }
      }
      o->fd = std::make_shared<Fd>(sfd);
    } else {
      o->fd = f;
    }
    {
      std::lock_guard<std::mutex> lk(S().mx);
      auto gi = S().grants.find(r.token);
      if (gi == S().grants.end() || gi->second->win != r.win) {
        if (o->swap) unlinkat(dir->fd, o->swapName.c_str(), 0);
        out.json = "{\"err\":\"EREVOKED\"}";
        return;
      }
      if (count_opens_for_win(r.win) >= 256) {
        if (o->swap) unlinkat(dir->fd, o->swapName.c_str(), 0);
        out.json = jerr(EMFILE);
        return;
      }
      if (!lock_take(o->lockKey, o->lockMode, o->excl)) {
        if (o->swap) unlinkat(dir->fd, o->swapName.c_str(), 0);
        out.json = jerr(EBUSY);
        return;
      }
      o->id = rand_hex(8);
      S().opens[o->id] = o;
    }
    fstat(o->fd->fd, &st);
    out.json = "{\"f\":" + jstr(o->id) + ",\"size\":" + std::to_string((long long)st.st_size) + "}";
  } else if (op == "url") {
    // a read-only URL for one file (media src, range readers): its own
    // token, since a media element can't send headers
    e = lstat_at(dir, leaf, &st);
    if (!e && !S_ISREG(st.st_mode)) e = EISDIR;
    if (e) { out.json = jerr(e); return; }
    std::lock_guard<std::mutex> lk(S().mx);
    auto gi = S().grants.find(r.token);
    if (gi == S().grants.end() || gi->second->win != r.win) {
      out.json = "{\"err\":\"EREVOKED\"}";
      return;
    }
    std::string u = rand_hex(16);
    S().urls[u] = {r.token, r.win, p};
    out.json = "{\"url\":" + jstr("/__tiny/files/u/" + u + "/" + pct_encode_seg(leaf)) + "}";
  } else {
    out.json = jerr(EINVAL);
  }
}

// FileSystemObserver.observe(): validate (p) under the request's grant the
// same way every op does, then name the real path to watch. -1 = no such
// grant. isdir says what it is; the OS watcher lives in the launcher.
inline int watch_target(const Req &r, std::string &abs, bool &isdir) {
  GrantP g = grant_for(r);
  if (!g) return -1;
  FdP dir;
  std::string leaf;
  const std::string rel = qs(r, "p");
  int e = resolve(*g, rel, dir, leaf);
  struct stat st;
  if (!e) e = lstat_at(dir, leaf, &st);
  if (e) return e;
  isdir = S_ISDIR(st.st_mode);
  std::lock_guard<std::mutex> lk(S().mx);
  abs = !g->dir || rel.empty() ? g->path : g->path + "/" + rel;
  return 0;
}

// The window a url token belongs to ("" = none). For a transport that can't
// tell which webview asked (Linux's loopback media server).
inline std::string url_win(const std::string &utok) {
  std::lock_guard<std::mutex> lk(S().mx);
  auto it = S().urls.find(utok);
  return it == S().urls.end() ? "" : it->second.win;
}

// GET /__tiny/files/u/<utok>/<name>: resolve a url token to an open file
// (or an errno). The caller streams it with Range. out_name receives the
// granted file's real leaf name (so callers never trust the URL suffix).
inline int url_open(const std::string &win, const std::string &utok, FdP &f, struct stat *st,
                    std::string *out_name = nullptr) {
  UrlTok u;
  GrantP g;
  {
    std::lock_guard<std::mutex> lk(S().mx);
    auto it = S().urls.find(utok);
    if (it == S().urls.end() || it->second.win != win) return EACCES;
    u = it->second;
    auto gi = S().grants.find(u.token);
    if (gi == S().grants.end()) return EACCES;
    g = gi->second;
  }
  FdP dir;
  std::string leaf;
  int e = resolve(*g, u.rel, dir, leaf);
  if (!e) e = open_at(dir, leaf, O_RDONLY, f);
  if (!e && fstat(f->fd, st) != 0) e = errno;
  if (!e && out_name) *out_name = leaf;
  return e;
}

}  // namespace tf
