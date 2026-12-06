// tiny.files core for the Windows launcher: the twin of tiny_files.h (which
// is POSIX: openat + O_NOFOLLOW). Same grants, same ops, same JSON answers,
// same rules, so runtime/tiny-files.js can't tell the two apart. Change one,
// change the other. TODO-file-handles.md is the spec.
//
// Trust model (as tiny_files.h). The page never names a path it wasn't
// given: every request carries a grant token (header X-Tiny-Files) minted by
// tf::grant(). A token belongs to one window and dies with its document.
// Paths inside a grant are '/'-joined names, walked from the grant's
// directory HANDLE one name at a time with NtCreateFile(RootDirectory=…), so
// no path string is ever re-parsed from the top. Each step opens with
// FILE_OPEN_REPARSE_POINT: a symlink, junction or mount point (a "name
// surrogate" reparse point) is refused (ELOOP), even one swapped in after
// the grant. Other reparse points (OneDrive placeholders, dedup) are data,
// not links: those are reopened through, and the reopen must land on the
// same file id or it's refused too.
//
// Windows-only name rules on top of the spec's: no < > : " | ? * or control
// characters (':' would reach an NTFS alternate data stream), no trailing
// '.' or ' ', no DOS device names (CON, NUL, COM1, …).
#pragma once
#include <windows.h>
#include <winternl.h>
#include <errno.h>

#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#ifndef ELOOP
#define ELOOP 114
#endif

namespace tf {

// --- NT plumbing -----------------------------------------------------------
#ifndef FILE_OPEN
#define FILE_OPEN 0x00000001
#endif
#ifndef FILE_CREATE
#define FILE_CREATE 0x00000002
#endif
#ifndef FILE_OPEN_IF
#define FILE_OPEN_IF 0x00000003
#endif
#ifndef FILE_DIRECTORY_FILE
#define FILE_DIRECTORY_FILE 0x00000001
#endif
#ifndef FILE_SYNCHRONOUS_IO_NONALERT
#define FILE_SYNCHRONOUS_IO_NONALERT 0x00000020
#endif
#ifndef FILE_NON_DIRECTORY_FILE
#define FILE_NON_DIRECTORY_FILE 0x00000040
#endif
#ifndef FILE_OPEN_FOR_BACKUP_INTENT
#define FILE_OPEN_FOR_BACKUP_INTENT 0x00004000
#endif
#ifndef FILE_OPEN_REPARSE_POINT
#define FILE_OPEN_REPARSE_POINT 0x00200000
#endif
#ifndef OBJ_CASE_INSENSITIVE
#define OBJ_CASE_INSENSITIVE 0x00000040L
#endif

typedef NTSTATUS(NTAPI *NtCreateFileFn)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK,
                                        PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
typedef ULONG(NTAPI *RtlNtStatusToDosErrorFn)(NTSTATUS);
inline NtCreateFileFn nt_create_file() {
  static NtCreateFileFn f = (NtCreateFileFn)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreateFile");
  return f;
}
inline ULONG nt_to_dos(NTSTATUS s) {
  static RtlNtStatusToDosErrorFn f =
      (RtlNtStatusToDosErrorFn)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosError");
  return f ? f(s) : ERROR_GEN_FAILURE;
}

// SetFileInformationByHandle classes newer than some SDK headers
static const FILE_INFO_BY_HANDLE_CLASS kFileDispositionInfoEx = (FILE_INFO_BY_HANDLE_CLASS)21;
static const FILE_INFO_BY_HANDLE_CLASS kFileRenameInfoEx = (FILE_INFO_BY_HANDLE_CLASS)22;

struct Fd {
  HANDLE h;
  explicit Fd(HANDLE x) : h(x) {}
  ~Fd() { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); }
  Fd(const Fd &) = delete;
  Fd &operator=(const Fd &) = delete;
};
using FdP = std::shared_ptr<Fd>;

inline std::wstring w8(const std::string &s) {
  if (s.empty()) return L"";
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
  return w;
}
inline std::string n8(const std::wstring &w) {
  if (w.empty()) return "";
  int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
  std::string s(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
  return s;
}

// Win32 error -> the errno names tiny-files.js maps to DOMExceptions
inline int werr(DWORD e) {
  switch (e) {
    case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: case ERROR_INVALID_DRIVE:
    case ERROR_BAD_NETPATH: case ERROR_BAD_NET_NAME: case ERROR_DELETE_PENDING:
      return ENOENT;
    case ERROR_ALREADY_EXISTS: case ERROR_FILE_EXISTS: return EEXIST;
    case ERROR_DIRECTORY: return ENOTDIR;
    case ERROR_DIRECTORY_NOT_SUPPORTED: return EISDIR;
    case ERROR_DIR_NOT_EMPTY: return ENOTEMPTY;
    case ERROR_INVALID_HANDLE: return EBADF;
    case ERROR_ACCESS_DENIED: case ERROR_SHARING_VIOLATION: case ERROR_LOCK_VIOLATION:
    case ERROR_PRIVILEGE_NOT_HELD: case ERROR_CANNOT_MAKE:
      return EACCES;
    case ERROR_WRITE_PROTECT: return EROFS;
    case ERROR_DISK_FULL: case ERROR_HANDLE_DISK_FULL: return ENOSPC;
    case ERROR_NOT_SAME_DEVICE: return EXDEV;
    case ERROR_STOPPED_ON_SYMLINK: case ERROR_CANT_ACCESS_FILE: return ELOOP;
    case ERROR_INVALID_NAME: case ERROR_BAD_PATHNAME: case ERROR_FILENAME_EXCED_RANGE:
    case ERROR_INVALID_PARAMETER:
      return EINVAL;
    default: return 10000 + (int)e; // E<n> below: n = 10000 + the Win32 code
  }
}
inline int nterr(NTSTATUS s) {
  switch ((ULONG)s) {
    case 0xC00000BAu: return EISDIR;   // STATUS_FILE_IS_A_DIRECTORY
    case 0xC0000103u: return ENOTDIR;  // STATUS_NOT_A_DIRECTORY
    case 0xC0000101u: return ENOTEMPTY;// STATUS_DIRECTORY_NOT_EMPTY
    case 0xC000050Bu: return ELOOP;    // STATUS_REPARSE_POINT_ENCOUNTERED
    case 0x8000002Du: return ELOOP;    // STATUS_STOPPED_ON_SYMLINK
    case 0xC0000035u: return EEXIST;   // STATUS_OBJECT_NAME_COLLISION
    default: return werr(nt_to_dos(s));
  }
}

struct Grant {
  std::string token, win, path; // path: the final path at grant time (UTF-8, '\')
  bool dir = true, write = false;
  FdP base;          // dir grant: the directory; file grant: its parent
  std::string leaf;  // file grant: the file's name in base
};
using GrantP = std::shared_ptr<Grant>;

// An open file: a sync access handle, a writable's swap file, or a
// syncDirectory open. Locks are per file id, app-wide (not per window).
struct Open {
  std::string id, token, win, lockKey, lockMode;
  bool excl = false, write = false;
  FdP fd;
  bool swap = false; // writable: fd is the swap file; close() renames it over target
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
  if (bytes <= 0 || bytes > 32) abort();
  typedef BOOLEAN(WINAPI * RtlGenRandomFn)(PVOID, ULONG);
  static RtlGenRandomFn gen = []() -> RtlGenRandomFn {
    HMODULE m = LoadLibraryExW(L"advapi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return m ? (RtlGenRandomFn)(void *)GetProcAddress(m, "SystemFunction036") : nullptr;
  }();
  unsigned char b[32];
  if (!gen || !gen(b, (ULONG)bytes)) abort(); // never a weak token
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

// The spec's name rules, '\' everywhere, and what Win32 can't hold.
inline bool valid_name(const std::string &s) {
  if (s.empty() || s == "." || s == ".." || s.size() > 255) return false;
  for (unsigned char c : s)
    if (c < 0x20 || strchr("/\\<>:\"|?*", c)) return false;
  if (s.back() == '.' || s.back() == ' ') return false;
  std::string stem = s.substr(0, s.find('.'));
  while (!stem.empty() && stem.back() == ' ') stem.pop_back();
  for (auto &c : stem) c = (char)toupper((unsigned char)c);
  static const char *dev[] = {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$", nullptr};
  for (int i = 0; dev[i]; i++) if (stem == dev[i]) return false;
  if ((stem.rfind("COM", 0) == 0 || stem.rfind("LPT", 0) == 0) &&
      ((stem.size() == 4 && stem[3] >= '0' && stem[3] <= '9') ||
       (stem.size() == 5 && (unsigned char)stem[3] == 0xC2 &&
        ((unsigned char)stem[4] == 0xB9 || (unsigned char)stem[4] == 0xB2 || (unsigned char)stem[4] == 0xB3))))
    return false;
  return w8(s).size() <= 255;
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

// --- handle-relative opens ---------------------------------------------------
// One name under dir (an empty name reopens dir itself). Never follows a
// reparse point: the caller decides what one means. 0 or an errno.
inline int nt_open(HANDLE dir, const std::wstring &name, ACCESS_MASK access, ULONG disp, ULONG opts,
                   HANDLE &out, bool sync = true, ULONG_PTR *info = nullptr) {
  out = nullptr;
  NtCreateFileFn f = nt_create_file();
  if (!f) return ENOSYS;
  UNICODE_STRING us;
  us.Buffer = (PWSTR)name.c_str();
  us.Length = (USHORT)(name.size() * sizeof(wchar_t));
  us.MaximumLength = us.Length;
  OBJECT_ATTRIBUTES oa;
  InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE, dir, nullptr);
  IO_STATUS_BLOCK io = {};
  NTSTATUS st = f(&out, access | SYNCHRONIZE | FILE_READ_ATTRIBUTES, &oa, &io, nullptr, FILE_ATTRIBUTE_NORMAL,
                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, disp,
                  opts | FILE_OPEN_REPARSE_POINT | (sync ? FILE_SYNCHRONOUS_IO_NONALERT : 0), nullptr, 0);
  if (info) *info = io.Information;
  if (NT_SUCCESS(st)) return 0;
  out = nullptr;
  return nterr(st);
}
// FILE_ID_INFO / FileIdInfo (Windows 8+; the build's _WIN32_WINNT hides them)
struct FileIdInfo128 { ULONGLONG VolumeSerialNumber; struct { BYTE Identifier[16]; } FileId; };
static const FILE_INFO_BY_HANDLE_CLASS kFileIdInfo = (FILE_INFO_BY_HANDLE_CLASS)18;
inline bool file_id(HANDLE h, std::string &key) {
  FileIdInfo128 fi;
  if (GetFileInformationByHandleEx(h, kFileIdInfo, &fi, sizeof fi)) {
    char b[80];
    snprintf(b, sizeof b, "%016llx:", (unsigned long long)fi.VolumeSerialNumber);
    key = b;
    for (int i = 15; i >= 0; i--) { snprintf(b, sizeof b, "%02x", fi.FileId.Identifier[i]); key += b; }
    return true;
  }
  BY_HANDLE_FILE_INFORMATION bi;
  if (!GetFileInformationByHandle(h, &bi)) return false;
  char b[64];
  snprintf(b, sizeof b, "%08lx:%08lx%08lx", (unsigned long)bi.dwVolumeSerialNumber,
           (unsigned long)bi.nFileIndexHigh, (unsigned long)bi.nFileIndexLow);
  key = b;
  return true;
}
// Open (dir, leaf) without following a link. Name-surrogate reparse points
// (symlinks, junctions, mount points) are ELOOP; any other reparse point is
// opened through and must turn out to be the same file.
inline int open_at(HANDLE dir, const std::wstring &leaf, ACCESS_MASK access, ULONG disp, ULONG opts,
                   HANDLE &out, bool sync = true) {
  HANDLE h;
  int e = nt_open(dir, leaf, access, disp, opts, h, sync);
  if (e) return e;
  FILE_ATTRIBUTE_TAG_INFO ti;
  if (!GetFileInformationByHandleEx(h, FileAttributeTagInfo, &ti, sizeof ti)) {
    e = werr(GetLastError());
    CloseHandle(h);
    return e;
  }
  if (!(ti.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) { out = h; return 0; }
  if (IsReparseTagNameSurrogate(ti.ReparseTag)) { CloseHandle(h); return ELOOP; }
  std::string k1, k2;
  file_id(h, k1);
  CloseHandle(h);
  NtCreateFileFn f = nt_create_file();
  UNICODE_STRING us;
  us.Buffer = (PWSTR)leaf.c_str();
  us.Length = (USHORT)(leaf.size() * sizeof(wchar_t));
  us.MaximumLength = us.Length;
  OBJECT_ATTRIBUTES oa;
  InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE, dir, nullptr);
  IO_STATUS_BLOCK io = {};
  NTSTATUS st = f(&h, access | SYNCHRONIZE | FILE_READ_ATTRIBUTES, &oa, &io, nullptr, FILE_ATTRIBUTE_NORMAL,
                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
                  opts | (sync ? FILE_SYNCHRONOUS_IO_NONALERT : 0), nullptr, 0);
  if (!NT_SUCCESS(st)) return nterr(st);
  if (!file_id(h, k2) || k1.empty() || k1 != k2) { CloseHandle(h); return ELOOP; } // swapped meanwhile
  out = h;
  return 0;
}
inline int open_atP(const FdP &dir, const std::string &leaf, ACCESS_MASK access, ULONG disp, ULONG opts, FdP &out) {
  HANDLE h;
  int e = open_at(dir->h, w8(leaf), access, disp, opts, h);
  if (e) return e;
  out = std::make_shared<Fd>(h);
  return 0;
}
static const ACCESS_MASK kDirAccess = FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES;

// --- locks (as tiny_files.h) -------------------------------------------------
inline std::string inode_key(HANDLE h) {
  std::string k;
  return file_id(h, k) ? k : "";
}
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
// delete through an open handle (it needs DELETE access). POSIX semantics
// where the filesystem has them: the name goes now, even if open elsewhere.
inline int delete_handle(HANDLE h) {
  struct { DWORD Flags; } dx = {0x1 | 0x2}; // DELETE | POSIX_SEMANTICS
  if (SetFileInformationByHandle(h, kFileDispositionInfoEx, &dx, sizeof dx)) return 0;
  DWORD le = GetLastError();
  if (le == ERROR_DIR_NOT_EMPTY) return ENOTEMPTY;
  FILE_DISPOSITION_INFO d = {TRUE};
  if (SetFileInformationByHandle(h, FileDispositionInfo, &d, sizeof d)) return 0;
  return werr(GetLastError());
}
// rename the file open as h to (tdir, name). replace: as POSIX rename.
inline int rename_handle(HANDLE h, HANDLE tdir, const std::wstring &name, bool replace) {
  struct RenameInfo {
    union { BOOLEAN ReplaceIfExists; DWORD Flags; };
    HANDLE RootDirectory;
    DWORD FileNameLength;
    WCHAR FileName[1];
  };
  std::vector<char> buf(sizeof(RenameInfo) + name.size() * sizeof(wchar_t));
  RenameInfo *ri = (RenameInfo *)buf.data();
  ri->RootDirectory = tdir;
  ri->FileNameLength = (DWORD)(name.size() * sizeof(wchar_t));
  memcpy(ri->FileName, name.data(), name.size() * sizeof(wchar_t));
  // NtSetInformationFile, not SetFileInformationByHandle: kernel32 refuses a
  // rename with a RootDirectory (ERROR_INVALID_PARAMETER), and the handle-
  // relative target is the point (no path is re-parsed from the top).
  typedef NTSTATUS(NTAPI * NtSetInfoFn)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, ULONG);
  static NtSetInfoFn set = (NtSetInfoFn)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetInformationFile");
  if (!set) return ENOSYS;
  IO_STATUS_BLOCK io = {};
  ri->Flags = replace ? (0x1 | 0x2) : 0x2; // REPLACE_IF_EXISTS | POSIX_SEMANTICS
  NTSTATUS st = set(h, &io, ri, (ULONG)buf.size(), 65 /* FileRenameInformationEx */);
  if (NT_SUCCESS(st)) return 0;
  // older Windows / filesystems without the Ex class (FAT, some shares)
  if ((ULONG)st != 0xC0000003u /* INVALID_INFO_CLASS */ && (ULONG)st != 0xC00000BBu /* NOT_SUPPORTED */ &&
      (ULONG)st != 0xC000000Du /* INVALID_PARAMETER */)
    return nterr(st);
  ri->Flags = 0;
  ri->ReplaceIfExists = replace ? TRUE : FALSE;
  st = set(h, &io, ri, (ULONG)buf.size(), 10 /* FileRenameInformation */);
  return NT_SUCCESS(st) ? 0 : nterr(st);
}
// close an open (with S().mx held): drop its lock, discard an uncommitted swap
inline void open_release(const OpenP &o) {
  lock_drop(o->lockKey);
  if (o->swap && o->fd) delete_handle(o->fd->h);
  o->swap = false;
}

// --- paths at grant time -----------------------------------------------------
inline std::string final_path(HANDLE h) {
  wchar_t buf[32768];
  DWORD n = GetFinalPathNameByHandleW(h, buf, 32768, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  if (!n || n >= 32768) return "";
  std::wstring p(buf, n);
  if (p.rfind(L"\\\\?\\UNC\\", 0) == 0) p = L"\\\\" + p.substr(8);
  else if (p.rfind(L"\\\\?\\", 0) == 0) p = p.substr(4);
  return n8(p);
}
inline bool absolute_win(const std::wstring &p) {
  return (p.size() >= 3 && iswalpha(p[0]) && p[1] == L':' && (p[2] == L'\\' || p[2] == L'/')) ||
         (p.size() >= 2 && (p[0] == L'\\' || p[0] == L'/') && (p[1] == L'\\' || p[1] == L'/'));
}
inline std::wstring full_path(const std::string &path) {
  std::wstring w = w8(path);
  for (auto &c : w) if (c == L'/') c = L'\\';
  wchar_t buf[32768];
  DWORD n = GetFullPathNameW(w.c_str(), 32768, buf, nullptr);
  return n && n < 32768 ? std::wstring(buf, n) : L"";
}
inline HANDLE open_path_dir(const std::wstring &p) {
  return CreateFileW(p.c_str(), kDirAccess | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                     nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
}

// --- grants ------------------------------------------------------------------
// kind: "file" | "directory" | "any". create: a file grant may create the
// file (the save picker's case); never truncates. {t,name,kind,write} | {err}
inline std::string grant(const std::string &win, const std::string &path,
                         std::string kind, bool write, bool create) {
  std::wstring wp = w8(path);
  if (!absolute_win(wp) || wp.find(L'\0') != std::wstring::npos) return jerr(EINVAL);
  std::wstring fp = full_path(path);
  if (fp.empty() || fp.rfind(L"\\\\.\\", 0) == 0 || fp.rfind(L"\\\\?\\", 0) == 0) return jerr(EINVAL);
  // what it names now, links resolved (as realpath)
  HANDLE h = CreateFileW(fp.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    DWORD le = GetLastError();
    if (!(le == ERROR_FILE_NOT_FOUND && create && kind == "file")) return jerr(werr(le));
    // a new file: its folder must exist; create it there
    size_t sl = fp.find_last_of(L'\\');
    if (sl == std::wstring::npos) return jerr(ENOENT);
    std::wstring dir = fp.substr(0, sl + (sl == 2 ? 1 : 0)), leaf = fp.substr(sl + 1);
    if (!valid_name(n8(leaf))) return jerr(EINVAL);
    HANDLE dh = open_path_dir(dir);
    if (dh == INVALID_HANDLE_VALUE) return jerr(werr(GetLastError()));
    int e = open_at(dh, leaf, FILE_GENERIC_WRITE, FILE_OPEN_IF, FILE_NON_DIRECTORY_FILE, h);
    CloseHandle(dh);
    if (e) return jerr(e);
  }
  BY_HANDLE_FILE_INFORMATION bi;
  std::string rp = final_path(h);
  bool ok = GetFileInformationByHandle(h, &bi);
  CloseHandle(h);
  if (!ok || rp.empty()) return jerr(EINVAL);
  bool isdir = bi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
  if (kind == "any") kind = isdir ? "directory" : "file";
  if ((kind == "directory") != isdir) return jerr(isdir ? EISDIR : ENOTDIR);
  auto g = std::make_shared<Grant>();
  g->win = win; g->path = rp; g->dir = isdir; g->write = write;
  std::wstring wrp = w8(rp);
  if (isdir) {
    HANDLE dh = open_path_dir(wrp);
    if (dh == INVALID_HANDLE_VALUE) return jerr(werr(GetLastError()));
    g->base = std::make_shared<Fd>(dh);
  } else {
    size_t sl = wrp.find_last_of(L'\\');
    std::wstring dir = wrp.substr(0, sl + (sl == 2 ? 1 : 0)); // "C:\" keeps its slash
    g->leaf = n8(wrp.substr(sl + 1));
    HANDLE dh = open_path_dir(dir);
    if (dh == INVALID_HANDLE_VALUE) return jerr(werr(GetLastError()));
    g->base = std::make_shared<Fd>(dh);
  }
  size_t sl = rp.find_last_of('\\');
  std::string name = sl == std::string::npos || sl + 1 == rp.size() ? rp : rp.substr(sl + 1);
  auto answer = [&](const std::string &tok) {
    return "{\"t\":" + jstr(tok) + ",\"name\":" + jstr(name) + ",\"kind\":" + jstr(kind) +
           ",\"write\":" + (write ? "true" : "false") + "}";
  };
  std::lock_guard<std::mutex> lk(S().mx);
  for (auto &kv : S().grants) { // the same thing granted to the same window again: the same token
    GrantP o = kv.second;
    if (o->win == win && o->path == rp && o->dir == isdir && o->write == write) return answer(o->token);
  }
  g->token = rand_hex(16);
  S().grants[g->token] = g;
  return answer(g->token);
}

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

inline std::string grant_name(const Grant &g) {
  if (!g.dir) return g.leaf;
  size_t sl = g.path.find_last_of('\\');
  return sl == std::string::npos || sl + 1 == g.path.size() ? g.path : g.path.substr(sl + 1);
}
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
  return "{\"name\":" + jstr(grant_name(*g)) + ",\"path\":" + jstr(g->path) + ",\"kind\":" +
         (g->dir ? "\"directory\"" : "\"file\"") + ",\"write\":" + (g->write ? "true" : "false") + "}";
}

inline void set_appdir(const std::string &d) {
  std::string s = d;
  for (auto &c : s) if (c == '/') c = '\\';
  std::lock_guard<std::mutex> lk(S().mx);
  S().appdir = s;
}

// --- requests ----------------------------------------------------------------
struct Req {
  std::string win, method, op, token;
  std::map<std::string, std::string> q;
  std::string body;
  bool has_body = false;
};
struct Resp {
  std::string json; // the answer, unless fd is set
  FdP fd;           // send [at, at+len) of this file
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
  return _strtoi64(it->second.c_str(), nullptr, 10);
}

struct St {
  bool dir = false;
  long long size = 0;
  double mtime = 0;
  std::string id;
};
inline double ft_ms(const LARGE_INTEGER &t) { return (double)(t.QuadPart - 116444736000000000LL) / 10000.0; }
inline double ft_ms(const FILETIME &f) {
  LARGE_INTEGER t;
  t.LowPart = f.dwLowDateTime; t.HighPart = (LONG)f.dwHighDateTime;
  return ft_ms(t);
}
inline int fstat_h(HANDLE h, St &st) {
  BY_HANDLE_FILE_INFORMATION bi;
  if (!GetFileInformationByHandle(h, &bi)) return werr(GetLastError());
  st.dir = bi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
  st.size = st.dir ? 0 : (long long)(((unsigned long long)bi.nFileSizeHigh << 32) | bi.nFileSizeLow);
  st.mtime = ft_ms(bi.ftLastWriteTime);
  file_id(h, st.id);
  return 0;
}

// Resolve rel under a grant to (directory handle, leaf), as tiny_files.h.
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
    FdP next;
    int e = open_atP(dir, segs[i], kDirAccess, FILE_OPEN, FILE_DIRECTORY_FILE, next);
    if (e) return e;
    dir = next;
  }
  leaf = segs.back();
  return 0;
}
inline int lstat_at(const FdP &dir, const std::string &leaf, St &st) {
  if (leaf.empty()) return fstat_h(dir->h, st);
  FdP f;
  int e = open_atP(dir, leaf, FILE_READ_ATTRIBUTES, FILE_OPEN, 0, f);
  return e ? e : fstat_h(f->h, st);
}
inline std::string stat_json(const St &st) {
  return std::string("{\"kind\":") + (st.dir ? "\"directory\"" : "\"file\"") +
         ",\"size\":" + std::to_string(st.size) + ",\"mtime\":" + std::to_string((long long)st.mtime) +
         ",\"mode\":" + std::to_string(st.dir ? 040755 : 0100644) + ",\"id\":" + jstr(st.id) + "}";
}

inline int full_write(HANDLE h, const char *p, long long n, long long at) {
  long long done = 0;
  while (done < n) {
    OVERLAPPED ov = {};
    unsigned long long o = (unsigned long long)(at + done);
    ov.Offset = (DWORD)o; ov.OffsetHigh = (DWORD)(o >> 32);
    DWORD w = 0, want = (DWORD)std::min<long long>(n - done, 1LL << 30);
    if (!WriteFile(h, p + done, want, &w, &ov)) return werr(GetLastError());
    done += w;
  }
  return 0;
}
inline long long full_read(HANDLE h, char *p, long long n, long long at) {
  long long got = 0;
  while (got < n) {
    OVERLAPPED ov = {};
    unsigned long long o = (unsigned long long)(at + got);
    ov.Offset = (DWORD)o; ov.OffsetHigh = (DWORD)(o >> 32);
    DWORD r = 0, want = (DWORD)std::min<long long>(n - got, 1LL << 30);
    if (!ReadFile(h, p + got, want, &r, &ov) || !r) break; // ERROR_HANDLE_EOF
    got += r;
  }
  return got;
}
inline int set_size(HANDLE h, long long n) {
  FILE_END_OF_FILE_INFO e;
  e.EndOfFile.QuadPart = n;
  return SetFileInformationByHandle(h, FileEndOfFileInfo, &e, sizeof e) ? 0 : werr(GetLastError());
}
inline int fsync_h(HANDLE h) { return FlushFileBuffers(h) ? 0 : werr(GetLastError()); }

inline bool is_link_entry(DWORD attrs, DWORD tag) {
  return (attrs & FILE_ATTRIBUTE_REPARSE_POINT) && IsReparseTagNameSurrogate(tag);
}
// Every entry of a directory handle (a fresh handle: enumeration state lives
// on the handle, and grant handles are shared between threads).
template <class F> inline int each_entry(HANDLE dir, F fn) {
  HANDLE h;
  int e = nt_open(dir, L"", FILE_LIST_DIRECTORY, FILE_OPEN, FILE_DIRECTORY_FILE, h);
  if (e) return e;
  std::vector<char> buf(64 * 1024);
  bool first = true;
  for (;;) {
    if (!GetFileInformationByHandleEx(h, first ? FileIdBothDirectoryRestartInfo : FileIdBothDirectoryInfo,
                                      buf.data(), (DWORD)buf.size())) {
      DWORD le = GetLastError();
      CloseHandle(h);
      return le == ERROR_NO_MORE_FILES ? 0 : werr(le);
    }
    first = false;
    char *p = buf.data();
    for (;;) {
      FILE_ID_BOTH_DIR_INFO *fi = (FILE_ID_BOTH_DIR_INFO *)p;
      std::wstring nm(fi->FileName, fi->FileNameLength / sizeof(wchar_t));
      if (nm != L"." && nm != L"..") fn(nm, *fi);
      if (!fi->NextEntryOffset) break;
      p += fi->NextEntryOffset;
    }
  }
}
// list a directory: files and directories only (links aren't shown: they
// can't be opened through a grant)
inline void list_dir(HANDLE dh, const std::string &prefix, bool withStat, bool recursive, std::string &out,
                     bool &first, int depth = 0) {
  std::vector<std::wstring> subdirs;
  each_entry(dh, [&](const std::wstring &nm, const FILE_ID_BOTH_DIR_INFO &fi) {
    if (is_link_entry(fi.FileAttributes, fi.EaSize)) return; // EaSize holds the reparse tag
    if (fi.FileAttributes & FILE_ATTRIBUTE_DEVICE) return;
    bool isdir = fi.FileAttributes & FILE_ATTRIBUTE_DIRECTORY;
    std::string p = prefix + n8(nm);
    out += first ? "" : ",";
    first = false;
    out += "{\"name\":" + jstr(p) + ",\"kind\":" + (isdir ? "\"directory\"" : "\"file\"");
    if (withStat)
      out += ",\"size\":" + std::to_string(isdir ? 0LL : (long long)fi.EndOfFile.QuadPart) +
             ",\"mtime\":" + std::to_string((long long)ft_ms(fi.LastWriteTime));
    out += "}";
    if (isdir && recursive && depth < 64) subdirs.push_back(nm);
  });
  for (auto &sd : subdirs) {
    HANDLE sh;
    if (open_at(dh, sd, kDirAccess, FILE_OPEN, FILE_DIRECTORY_FILE, sh)) continue;
    list_dir(sh, prefix + n8(sd) + "/", withStat, recursive, out, first, depth + 1);
    CloseHandle(sh);
  }
}
// unlink (dir, leaf), a file, an empty directory or a link (the link itself)
inline int remove_one(HANDLE dir, const std::wstring &leaf, int wantDir /* -1 any, 0 file, 1 dir */) {
  HANDLE h;
  ULONG opts = wantDir == 1 ? FILE_DIRECTORY_FILE : wantDir == 0 ? FILE_NON_DIRECTORY_FILE : 0;
  int e = nt_open(dir, leaf, DELETE, FILE_OPEN, opts, h);
  if (e) return e;
  e = delete_handle(h);
  CloseHandle(h);
  return e;
}
// Recursive delete under a directory handle, never following a link
inline int remove_tree(HANDLE dir, const std::wstring &name, int depth = 0) {
  if (depth >= 128) return ELOOP;
  HANDLE h;
  int e = nt_open(dir, name, DELETE | FILE_LIST_DIRECTORY | FILE_TRAVERSE, FILE_OPEN, 0, h);
  if (e) return e;
  FILE_ATTRIBUTE_TAG_INFO ti = {};
  GetFileInformationByHandleEx(h, FileAttributeTagInfo, &ti, sizeof ti);
  bool isdir = ti.FileAttributes & FILE_ATTRIBUTE_DIRECTORY;
  bool link = (ti.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && IsReparseTagNameSurrogate(ti.ReparseTag);
  if (isdir && !link) {
    std::vector<std::wstring> kids;
    each_entry(h, [&](const std::wstring &nm, const FILE_ID_BOTH_DIR_INFO &) { kids.push_back(nm); });
    for (auto &k : kids) {
      int r = remove_tree(h, k, depth + 1);
      if (r && !e) e = r;
    }
  }
  if (!e) e = delete_handle(h);
  CloseHandle(h);
  return e;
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
  if (it == S().opens.end() || it->second->token != r.token || it->second->win != r.win) return nullptr;
  return it->second;
}
inline std::string inode_key_at(const FdP &dir, const std::string &leaf) {
  FdP f;
  if (open_atP(dir, leaf, FILE_READ_ATTRIBUTES, FILE_OPEN, 0, f)) return "";
  return inode_key(f->h);
}
inline void mkdir_p(const std::string &d) {
  std::wstring w = w8(d);
  for (size_t i = 3; i <= w.size(); i++)
    if (i == w.size() || w[i] == L'\\') CreateDirectoryW(w.substr(0, i).c_str(), nullptr);
}

// The ops, as tiny_files.h. Runs off the UI thread.
inline void handle(const Req &r, Resp &out) {
  const std::string &op = r.op;
  if (op == "appdir") {
    std::string d;
    { std::lock_guard<std::mutex> lk(S().mx); d = S().appdir; }
    if (d.empty()) { out.json = jerr(ENOENT); return; }
    mkdir_p(d);
    out.json = grant(r.win, d, "directory", true, false);
    return;
  }
  GrantP g = grant_for(r);
  if (!g) { out.json = "{\"err\":\"EREVOKED\"}"; return; }
  const std::string p = qs(r, "p");

  if (op == "info") {
    out.json = std::string("{\"kind\":") + (g->dir ? "\"directory\"" : "\"file\"") +
               ",\"name\":" + jstr(grant_name(*g)) + ",\"write\":" + (g->write ? "true" : "false") + "}";
    return;
  }

  // ops on an open file: f=<id>
  if (op == "read" && !qs(r, "f").empty()) {
    OpenP o = open_for(r);
    if (!o) { out.json = jerr(EBADF); return; }
    St st;
    int e = fstat_h(o->fd->h, st);
    if (e) { out.json = jerr(e); return; }
    long long at = std::max(0LL, qn(r, "at")), len = qn(r, "len", -1);
    if (at > st.size) at = st.size;
    if (len < 0 || len > st.size - at) len = st.size - at;
    out.fd = o->fd; out.at = at; out.len = len; out.size = st.size; out.mtime = st.mtime;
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
      if (o->swap && commit) fsync_h(o->fd->h);
      {
        std::lock_guard<std::mutex> lk(S().mx);
        if (o->swap && commit) {
          auto gi = S().grants.find(r.token);
          if (gi == S().grants.end() || gi->second->win != r.win ||
              (!gi->second->dir && gi->second->leaf != o->target)) {
            e = EACCES;
          } else {
            e = rename_handle(o->fd->h, o->dir->h, w8(o->target), true);
            if (!e) o->swap = false;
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
      else e = full_write(o->fd->h, r.body.data(), (long long)r.body.size(), std::max(0LL, qn(r, "at")));
      out.json = e ? jerr(e) : "{\"n\":" + std::to_string(r.body.size()) + "}";
    } else if (op == "ftruncate") {
      e = !o->write ? EACCES : set_size(o->fd->h, std::max(0LL, qn(r, "n")));
      out.json = e ? jerr(e) : "{}";
    } else if (op == "fsize") {
      St st;
      e = fstat_h(o->fd->h, st);
      out.json = e ? jerr(e) : "{\"size\":" + std::to_string(st.size) + "}";
    } else {
      e = o->write ? fsync_h(o->fd->h) : 0;
      out.json = e ? jerr(e) : "{}";
    }
    return;
  }

  FdP dir;
  std::string leaf;
  const bool mkdirp = op == "mkdir" && qs(r, "recursive") == "1";
  int e = mkdirp ? 0 : resolve(*g, p, dir, leaf);
  if (e) { out.json = jerr(e); return; }
  St st;
  const bool w = g->write;

  if (op == "stat") {
    e = lstat_at(dir, leaf, st);
    out.json = e ? jerr(e) : stat_json(st);
  } else if (op == "get") {
    bool wantDir = qs(r, "kind") == "directory", create = qs(r, "create") == "1";
    e = lstat_at(dir, leaf, st);
    if (e == ENOENT && create) {
      if (!w) e = EROFS;
      else {
        FdP f;
        e = open_atP(dir, leaf, wantDir ? kDirAccess : FILE_GENERIC_READ, FILE_CREATE,
                     wantDir ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE, f);
      }
      if (e == EEXIST) e = lstat_at(dir, leaf, st); // raced: check its kind below
      else if (!e) { out.json = "{}"; return; }
    }
    if (!e && st.dir != wantDir) e = wantDir ? ENOTDIR : EISDIR;
    out.json = e ? jerr(e) : "{}";
  } else if (op == "list") {
    if (!leaf.empty() || !g->dir) {
      if (leaf.empty()) { out.json = jerr(ENOTDIR); return; }
      FdP d;
      e = open_atP(dir, leaf, kDirAccess, FILE_OPEN, FILE_DIRECTORY_FILE, d);
      if (e) { out.json = jerr(e); return; }
      dir = d;
    }
    std::string arr;
    bool first = true;
    list_dir(dir->h, "", qs(r, "stat") == "1", qs(r, "recursive") == "1", arr, first);
    out.json = "{\"entries\":[" + arr + "]}";
  } else if (op == "remove" || op == "unlink" || op == "rmdir") {
    if (!w) { out.json = jerr(EROFS); return; }
    if (leaf.empty() || !g->dir) { out.json = jerr(EACCES); return; } // never the grant's own root
    e = lstat_at(dir, leaf, st);
    if (!e && !st.dir) {
      std::lock_guard<std::mutex> lk(S().mx);
      if (locked_excl(st.id)) e = EBUSY;
    }
    if (!e) {
      std::wstring wl = w8(leaf);
      if (op == "unlink") e = st.dir ? EISDIR : remove_one(dir->h, wl, 0);
      else if (op == "rmdir") e = !st.dir ? ENOTDIR : remove_one(dir->h, wl, 1);
      else if (!st.dir) e = remove_one(dir->h, wl, 0);
      else if (qs(r, "recursive") == "1") e = remove_tree(dir->h, wl);
      else e = remove_one(dir->h, wl, 1);
    }
    out.json = e ? jerr(e) : "{}";
  } else if (op == "mkdir") {
    if (!w) { out.json = jerr(EROFS); return; }
    if (mkdirp) {
      std::vector<std::string> segs;
      if (!split_rel(p, segs) || !g->dir || segs.size() > 128) { out.json = jerr(g->dir ? EINVAL : ENOTDIR); return; }
      FdP cur = g->base;
      for (auto &s : segs) {
        FdP next;
        e = open_atP(cur, s, kDirAccess, FILE_OPEN_IF, FILE_DIRECTORY_FILE, next);
        if (e) break;
        cur = next;
      }
    } else if (leaf.empty()) {
      e = EEXIST;
    } else {
      FdP d;
      e = open_atP(dir, leaf, kDirAccess, FILE_CREATE, FILE_DIRECTORY_FILE, d);
    }
    out.json = e ? jerr(e) : "{}";
  } else if (op == "move") {
    if (!w) { out.json = jerr(EROFS); return; }
    if (leaf.empty()) { out.json = jerr(EACCES); return; }
    FdP tdir;
    std::string tleaf, to = qs(r, "to");
    if (!g->dir) {
      if (!valid_name(to)) { out.json = jerr(EINVAL); return; }
      tdir = g->base; tleaf = to;
    } else if ((e = resolve(*g, to, tdir, tleaf)) || tleaf.empty()) {
      out.json = jerr(e ? e : EACCES);
      return;
    }
    e = lstat_at(dir, leaf, st);
    if (!e) {
      // neither the file moving nor one it would replace may be locked; for a
      // single-file grant, block move while ANY handle (including siloed
      // writables) is open so a swap commit cannot materialize a second file
      // inside the ungranted parent directory.
      std::string k1 = !st.dir ? st.id : "";
      std::string k2 = inode_key_at(tdir, tleaf);
      std::lock_guard<std::mutex> lk(S().mx);
      if ((!g->dir && has_open_for_token(r.token)) ||
          (!k1.empty() && locked_excl(k1)) || (!k2.empty() && locked_excl(k2)))
        e = EBUSY;
    }
    if (!e) {
      FdP src;
      e = open_atP(dir, leaf, DELETE, FILE_OPEN, 0, src);
      // a file grant never replaces a sibling it doesn't cover
      if (!e) e = rename_handle(src->h, tdir->h, w8(tleaf), g->dir);
    }
    if (!e && !g->dir) {
      std::lock_guard<std::mutex> lk(S().mx);
      auto gi = S().grants.find(r.token);
      if (gi != S().grants.end() && gi->second->win == r.win) {
        auto ng = std::make_shared<Grant>(*gi->second);
        ng->leaf = tleaf;
        ng->path = ng->path.substr(0, ng->path.find_last_of('\\') + 1) + tleaf;
        gi->second = ng;
      }
    }
    out.json = e ? jerr(e) : "{}";
  } else if (op == "truncate") {
    if (!w) { out.json = jerr(EROFS); return; }
    FdP f;
    e = open_atP(dir, leaf, FILE_GENERIC_WRITE, FILE_OPEN, FILE_NON_DIRECTORY_FILE, f);
    if (!e) {
      std::string k = inode_key(f->h);
      std::lock_guard<std::mutex> lk(S().mx);
      if (!k.empty() && locked_excl(k)) e = EBUSY;
    }
    if (!e) e = set_size(f->h, std::max(0LL, qn(r, "n")));
    out.json = e ? jerr(e) : "{}";
  } else if (op == "fsync") {
    FdP f;
    e = open_atP(dir, leaf, w ? FILE_GENERIC_WRITE : FILE_GENERIC_READ, FILE_OPEN, FILE_NON_DIRECTORY_FILE, f);
    if (!e && w) e = fsync_h(f->h);
    out.json = e ? jerr(e) : "{}";
  } else if (op == "read") {
    FdP f;
    e = leaf.empty() ? EISDIR : open_atP(dir, leaf, FILE_GENERIC_READ, FILE_OPEN, FILE_NON_DIRECTORY_FILE, f);
    if (!e) e = fstat_h(f->h, st);
    if (e) { out.json = jerr(e); return; }
    long long at = std::max(0LL, qn(r, "at")), len = qn(r, "len", -1);
    if (at > st.size) at = st.size;
    if (len < 0 || len > st.size - at) len = st.size - at;
    out.fd = f; out.at = at; out.len = len; out.size = st.size; out.mtime = st.mtime;
  } else if (op == "open") {
    std::string mode = qs(r, "mode");
    bool create = qs(r, "create") == "1";
    bool writable = mode == "writable" || mode == "writable-x";
    if (mode != "readwrite" && mode != "read-only" && mode != "readwrite-unsafe" && !writable) {
      out.json = jerr(EINVAL);
      return;
    }
    bool wantWrite = mode != "read-only";
    if (wantWrite && !w) { out.json = jerr(EROFS); return; }
    if (leaf.empty()) { out.json = jerr(EISDIR); return; }
    FdP f;
    e = open_atP(dir, leaf, FILE_GENERIC_READ | (wantWrite && !writable ? FILE_GENERIC_WRITE : 0),
                 create && w ? FILE_OPEN_IF : FILE_OPEN, FILE_NON_DIRECTORY_FILE, f);
    if (e) { out.json = jerr(e); return; }
    auto o = std::make_shared<Open>();
    o->token = r.token; o->win = r.win; o->write = wantWrite;
    o->lockKey = inode_key(f->h);
    o->lockMode = writable ? (mode == "writable-x" ? "siloed-x" : "siloed") : mode;
    o->excl = mode == "readwrite" || mode == "writable-x";
    if (writable) {
      o->dir = dir; o->target = leaf; o->swap = true;
      FdP sf;
      for (int i = 0; i < 8 && !sf; i++) {
        o->swapName = leaf.substr(0, 200) + "." + rand_hex(3) + ".crswap";
        e = open_atP(dir, o->swapName, FILE_GENERIC_READ | FILE_GENERIC_WRITE | DELETE, FILE_CREATE,
                     FILE_NON_DIRECTORY_FILE, sf);
        if (e && e != EEXIST) break;
      }
      if (!sf) { out.json = jerr(e ? e : EEXIST); return; }
      if (qs(r, "keep") == "1") {
        std::vector<char> buf(1 << 20);
        long long pos = 0, n;
        while ((n = full_read(f->h, buf.data(), (long long)buf.size(), pos)) > 0) {
          if ((e = full_write(sf->h, buf.data(), n, pos))) break;
          pos += n;
        }
        if (e) { delete_handle(sf->h); out.json = jerr(e); return; }
      }
      o->fd = sf;
    } else {
      o->fd = f;
    }
    {
      std::lock_guard<std::mutex> lk(S().mx);
      auto gi = S().grants.find(r.token);
      if (gi == S().grants.end() || gi->second->win != r.win) {
        if (o->swap) delete_handle(o->fd->h);
        out.json = "{\"err\":\"EREVOKED\"}";
        return;
      }
      if (count_opens_for_win(r.win) >= 256) {
        if (o->swap) delete_handle(o->fd->h);
        out.json = jerr(EMFILE);
        return;
      }
      if (!lock_take(o->lockKey, o->lockMode, o->excl)) {
        if (o->swap) delete_handle(o->fd->h);
        out.json = jerr(EBUSY);
        return;
      }
      o->id = rand_hex(8);
      S().opens[o->id] = o;
    }
    fstat_h(o->fd->h, st);
    out.json = "{\"f\":" + jstr(o->id) + ",\"size\":" + std::to_string(st.size) + "}";
  } else if (op == "url") {
    e = lstat_at(dir, leaf, st);
    if (!e && st.dir) e = EISDIR;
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

// FileSystemObserver.observe(): validate (p) under the request's grant, as
// every op does, then open the directory to watch (async, for
// ReadDirectoryChangesW). A file is watched through its folder: file names
// it. -1 = no such grant.
inline int watch_open(const Req &r, HANDLE &dirh, std::string &file) {
  GrantP g = grant_for(r);
  if (!g) return -1;
  FdP dir;
  std::string leaf;
  int e = resolve(*g, qs(r, "p"), dir, leaf);
  St st;
  if (!e) e = lstat_at(dir, leaf, st);
  if (e) return e;
  file.clear();
  if (st.dir) return open_at(dir->h, w8(leaf), FILE_LIST_DIRECTORY, FILE_OPEN, FILE_DIRECTORY_FILE, dirh, false);
  file = leaf;
  return open_at(dir->h, L"", FILE_LIST_DIRECTORY, FILE_OPEN, FILE_DIRECTORY_FILE, dirh, false);
}

// GET /__tiny/files/u/<utok>/<name>: a url token to an open file, or an errno
inline int url_open(const std::string &win, const std::string &utok, FdP &f, St &st) {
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
  if (!e) e = leaf.empty() ? EISDIR : open_atP(dir, leaf, FILE_GENERIC_READ, FILE_OPEN, FILE_NON_DIRECTORY_FILE, f);
  if (!e) e = fstat_h(f->h, st);
  return e;
}

}  // namespace tf
