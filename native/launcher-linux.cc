// tinyjs native launcher — Linux (GTK3 + WebKitGTK 4.1).
//
// Speaks the same newline-delimited wire protocol as launcher-macos.cc
// (macOS) and launcher-win.cc (Windows) over a unix domain socket the
// backend listens on:
//   launcher <html-file-or-url> <socket> [title] [WxH] [version]
//
// Also: `launcher --open <socket> <app-exe> [url-or-path]` — single-instance /
// deep-link forwarder for built apps (the .desktop Exec handler).
//
// Build: see setup.sh (pkg-config gtk+-3.0 webkit2gtk-4.1 [+appindicator, x11]).

#include <gtk/gtk.h>
#include <webkit2/webkit2.h>
#include <gdk/gdk.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <glib-unix.h>
#include <libsoup/soup.h>

#ifdef GDK_WINDOWING_X11
#include <gdk/gdkx.h>
#endif
#ifdef TINYJS_X11
#include <X11/Xlib.h>
#include <X11/extensions/XTest.h>
#include <X11/keysym.h>
#endif
#ifdef TINYJS_PIPEWIRE
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/audio/format-utils.h>
// tiny.audio.sampler decode: miniaudio's WAV/MP3/FLAC decoders + resampler
// only — MA_NO_DEVICE_IO drops its device layer (PipeWire is the output).
// Vendored at native/include/miniaudio.h (v0.11.22); -isystem in setup.sh.
#define MA_NO_DEVICE_IO
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#define MA_NO_ENGINE
#define MA_NO_NODE_GRAPH
#define MA_NO_RESOURCE_MANAGER
#define MINIAUDIO_IMPLEMENTATION
#include <miniaudio.h>
#endif
#ifdef TINYJS_APPINDICATOR
#include <libayatana-appindicator/app-indicator.h>
#endif

#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/random.h>
#include <sys/inotify.h>
#include <dirent.h>
#include <dlfcn.h>
#include <unistd.h>
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <mutex>
#include <thread>
#include <atomic>
#include <fstream>
#include <functional>

#include "tiny_client.h"  // TINY_CLIENT_JS, generated from runtime/tiny.js
#include "tiny_files.h"   // tiny.files: grants + ops behind app://localhost/__tiny/files/ (shared with macOS)
#include "combo.h"        // hotkey / keystroke combo parsing, shared by the three launchers

// ---------------------------------------------------------------- globals ---

static std::string g_app_name = "tinyjs";
static std::string g_app_version = "0.0.0";
static std::string g_app_id;          // TINYJS_APP_ID (WM class / notify identity)
static std::string g_target;          // html path or http(s) url
static bool g_target_is_url = false;
static int g_width = 960, g_height = 640;

static int g_sock = -1;
static std::mutex g_write_mutex;

static GtkWindow* g_win = nullptr;    // main window
static WebKitWebView* g_wv = nullptr; // main webview
static WebKitWebContext* web_ctx();    // the app's one context (portable or default)
static GtkWidget* g_vbox = nullptr;
static GtkWidget* g_menubar = nullptr;   // main's bar (== g_main_menu.bar)
static GtkAccelGroup* g_accel = nullptr; // main's accelerators

static bool g_hide_on_close = false;
// Quit requests (#121): see on_main_delete. Main-thread only.
static bool g_quit_hook = false;
static bool g_quit_pending = false;
static long g_quit_qid = 0;
static bool g_accessory = false;
// "mainWindow": false (TINYJS_NO_MAIN_WINDOW=1): no main window or WebView
// at all — g_win/g_wv stay null, so WebKit's processes don't start until the
// app opens a named window. Tray agents.
static bool g_windowless = false;
static bool g_quitting = false;

// chrome state (main window), reported by GET win
static bool g_fixed_main = false;      // app asked for setResizable(false)
static bool g_chrome_frame = true, g_chrome_traffic = true,
            g_chrome_transparent = false, g_chrome_square = false,
            g_chrome_first_mouse = false;
static std::string g_chrome_vibrancy;  // "" = none
static std::string g_level = "normal";
static bool g_click_through = false, g_all_spaces = false;

// Menu declarations (shared by menu bar / tray / context menu). Defined this
// early because a window carries its own menu — see WinMenu below.
struct MenuItemSpec {
  bool separator = false;
  bool submenu = false;
  std::string id, label, key, flags;
  std::string icon;  // ITEM 5th / SUB 3rd field: png path ('sf:' is macOS-only)
  std::string role;  // ROLEITEM: a stock editing item (copy, standard, …)
  std::vector<MenuItemSpec> children;
};
struct MenuSpec {
  std::string title;
  std::vector<MenuItemSpec> items;
};

// A window's menu bar. Every window has one — main included — and resolves
// its contents by inheritance: its OWN declaration if it made one
// (MENUBEGIN@<win>), otherwise the app menu (a bare MENUBEGIN, i.e.
// tiny.menu.set / app.setMenu). macOS has a single bar for the whole app;
// GTK, like Win32, draws the bar inside each toplevel, so each window gets
// its own copy of the same menu and an app that says nothing per-window sees
// the same thing everywhere.
//
// The widgets are BUILT even when the bar is hidden: accelerators live on
// them (per-window GtkAccelGroup), and Ctrl+S has to keep working in a
// window that merely doesn't show a bar — the macOS behaviour that
// chrome.menu:false is imitating.
struct WinMenu {
  std::vector<MenuSpec> own;
  bool has_own = false;
  bool visible = true;             // chrome.menu
  GtkWidget* bar = nullptr;        // GtkMenuBar, packed above the webview
  GtkAccelGroup* accel = nullptr;  // this window's accelerators
  bool room_given = false;         // page box repaid once (see apply_menus)
  int born_w = 0, born_h = 0;      // a setSize before that: the box to repay
};

struct SecWin {
  std::string id;
  GtkWindow* win = nullptr;
  WebKitWebView* wv = nullptr;
  bool frame = true, transparent = false, square = false, first_mouse = false;
  bool fixed = false;          // app asked for setResizable(false)
  std::string vibrancy;
  std::string level = "normal";
  bool click_through = false;
  WinMenu menu;
  int req_w = 0, req_h = 0;    // the page box win.open asked for
  // A window-mode popup runs its OPENER's content manager (WebKit builds the
  // page from the opener's configuration). Remember WHICH manager we marked
  // shared so the destroy path un-marks that one and not the popup's own.
  WebKitUserContentManager* shared_ucm = nullptr;
};
static std::map<std::string, SecWin*> g_secwins;
static WinMenu g_main_menu;                // main's; secondaries carry theirs
static std::vector<MenuSpec> g_app_menu;   // the app menu (bare MENUBEGIN)

// menu plumbing, defined in the menu-building section below
static WinMenu* menu_for(const std::string& winid);
static void apply_menus(const std::string& winid);
static int menubar_height(const std::string& winid);
static void set_content_size(const std::string& winid, int w, int h);
static void repay_page_box(const std::string& winid, int w, int h, bool guard_born);

// ------------------------------------------------------------------- utils --

static std::string wire_unescape(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '\\' && i + 1 < s.size()) {
      char c = s[++i];
      out += c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c;
    } else {
      out += s[i];
    }
  }
  return out;
}

static std::string wire_escape(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    if (c == '\\') out += "\\\\";
    else if (c == '\n') out += "\\n";
    else if (c == '\t') out += "\\t";
    else if (c == '\r') out += "\\r";
    else out += c;
  }
  return out;
}

static std::string json_escape(const std::string& in) {
  // A Linux filename is bytes, not text: a download named with an invalid
  // UTF-8 sequence would otherwise ride into the DOWNLOAD JSON as-is and the
  // bridge's parse would choke on the whole line. Substitute (U+FFFD) rather
  // than drop, so the name still reads.
  std::string s = in;
  if (!g_utf8_validate(in.data(), (gssize)in.size(), nullptr)) {
    char* fixed = g_utf8_make_valid(in.data(), (gssize)in.size());
    if (fixed) { s = fixed; g_free(fixed); }
  }
  std::string out = "\"";
  char buf[8];
  for (size_t i = 0; i < s.size(); i++) {
    unsigned char c = (unsigned char)s[i];
    if (c == '"') out += "\\\"";
    else if (c == '\\') out += "\\\\";
    else if (c == '<') out += "\\u003c";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else if (c == '\t') out += "\\t";
    else if (c == 0xE2 && i + 2 < s.size() && (unsigned char)s[i + 1] == 0x80 &&
             ((unsigned char)s[i + 2] == 0xA8 || (unsigned char)s[i + 2] == 0xA9)) {
      out += (unsigned char)s[i + 2] == 0xA8 ? "\\u2028" : "\\u2029";
      i += 2;
    } else if (c < 0x20) { snprintf(buf, sizeof buf, "\\u%04x", c); out += buf; }
    else out += (char)c;
  }
  out += "\"";
  return out;
}

static bool valid_win_id(const std::string& id) {
  if (id.empty() || id.size() > 64 || id == "main" || id == "*") return false;
  for (unsigned char c : id) {
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) return false;
  }
  return true;
}

static bool contains_ci(const std::string& hay, const char* needle) {
  if (!needle || !*needle) return true;
  size_t nlen = strlen(needle);
  if (hay.size() < nlen) return false;
  for (size_t i = 0; i + nlen <= hay.size(); i++) {
    if (g_ascii_strncasecmp(hay.c_str() + i, needle, nlen) == 0) return true;
  }
  return false;
}

static std::string g_private_tmp_dir;
static std::string private_tmp_dir() {
  if (!g_private_tmp_dir.empty()) return g_private_tmp_dir;
  const char* base = g_get_user_runtime_dir();
  if (!base || !*base) base = g_get_tmp_dir();
  std::string tmpl = std::string(base) + "/tinyjs-" + std::to_string(getpid()) + "-XXXXXX";
  std::vector<char> buf(tmpl.begin(), tmpl.end());
  buf.push_back('\0');
  if (char* d = mkdtemp(buf.data())) {
    chmod(d, 0700);
    g_private_tmp_dir = d;
  }
  return g_private_tmp_dir;
}

static void cleanup_private_tmp_dir() {
  if (g_private_tmp_dir.empty()) return;
  if (DIR* d = opendir(g_private_tmp_dir.c_str())) {
    while (struct dirent* de = readdir(d)) {
      if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
      unlink((g_private_tmp_dir + "/" + de->d_name).c_str());
    }
    closedir(d);
  }
  rmdir(g_private_tmp_dir.c_str());
  g_private_tmp_dir.clear();
}

static std::vector<std::string> split_tabs(const std::string& s) {
  std::vector<std::string> out;
  size_t start = 0;
  for (;;) {
    size_t i = s.find('\t', start);
    if (i == std::string::npos) { out.push_back(s.substr(start)); break; }
    out.push_back(s.substr(start, i - start));
    start = i + 1;
  }
  return out;
}

static std::string tab_field(const std::vector<std::string>& v, size_t i) {
  return i < v.size() ? v[i] : "";
}

static void pipe_write_line(const std::string& line) {
  // One line per message, always (#30.6). Every field that can carry a line
  // break is escaped before it gets here, so a raw CR/LF means a field
  // slipped through unescaped — and splitting it would hand the backend
  // lines nobody wrote. Drop the whole line instead.
  if (line.find_first_of("\r\n") != std::string::npos) {
    fprintf(stderr, "tinyjs: dropped a wire line with a raw line break\n");
    return;
  }
  std::lock_guard<std::mutex> lock(g_write_mutex);
  if (g_sock < 0) return;
  std::string data = line + "\n";
  const char* p = data.data();
  size_t left = data.size();
  while (left > 0) {
    ssize_t n = write(g_sock, p, left);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return;
    p += n;
    left -= (size_t)n;
  }
}

static void send_got(const std::string& qid, const std::string& json) {
  pipe_write_line("GOT " + qid + " " + json);
}

// Answer a capability op that this platform can't do. `why` is a specific,
// app-facing reason (e.g. "OCR isn't available on Linux") so callers can show
// something useful; it always carries "unsupported" so code can substring-match.
static void got_unsupported(const std::string& qid,
                            const std::string& why = "unsupported on linux") {
  send_got(qid, "{\"ok\":false,\"error\":" + json_escape(why) + "}");
}

// Run a function on the GTK main thread.
static void ui_dispatch(std::function<void()> fn) {
  auto* heap = new std::function<void()>(std::move(fn));
  g_idle_add([](gpointer data) -> gboolean {
    auto* f = (std::function<void()>*)data;
    (*f)();
    delete f;
    return G_SOURCE_REMOVE;
  }, heap);
}

static std::string home_dir() {
  const char* h = getenv("HOME");
  return h ? h : "/tmp";
}

static bool file_exists(const std::string& p) {
  struct stat st;
  return stat(p.c_str(), &st) == 0;
}

// Set a window's icon from a png, as a SCALED LIST rather than the file.
// gtk_window_set_icon_from_file() hands GDK the image at its natural size, and
// GDK only publishes _NET_WM_ICON — the property every modern shell reads —
// while it fits X11's per-request limit. Measured on GNOME/XWayland: a 256x256
// icon lands, 512x512 is dropped and the window keeps only the legacy WM_HINTS
// pixmap, which nothing reads. Every tinyjs app ships a 1024x1024 icon.png, so
// the natural-size call was a silent no-op for all of them. Offering a few
// sizes also lets the shell pick per use (titlebar vs alt-tab).
// Wayland has no per-window icon at all — the shell matches the toplevel to a
// .desktop by app id — so this is X11-only by nature, not by choice.
static void set_window_icon(GtkWindow* win, const std::string& path) {
  if (!win || path.empty()) return;
  GdkPixbuf* src = gdk_pixbuf_new_from_file(path.c_str(), nullptr);
  if (!src) return;
  const int w = gdk_pixbuf_get_width(src), h = gdk_pixbuf_get_height(src);
  const int longest = w > h ? w : h;
  GList* icons = nullptr;
  if (longest > 0 && longest <= 256) icons = g_list_prepend(icons, g_object_ref(src));
  for (int size : {256, 128, 64, 48, 32}) {
    if (longest <= size) continue;  // never upscale
    int sw = w * size / longest, sh = h * size / longest;
    GdkPixbuf* p = gdk_pixbuf_scale_simple(src, sw > 0 ? sw : 1, sh > 0 ? sh : 1,
                                           GDK_INTERP_BILINEAR);
    if (p) icons = g_list_prepend(icons, p);
  }
  if (icons) {
    gtk_window_set_icon_list(win, icons);
    g_list_free_full(icons, g_object_unref);
  }
  g_object_unref(src);
}

// The icon windows should wear right now: app.icon()'s, else the startup
// TINYJS_ICON. Named windows read it at open, so one opened after an
// app.icon() matches the rest (windowless apps have nothing but named ones).
static std::string g_icon_path; // app.icon() override; empty = TINYJS_ICON
static std::string app_icon_path() {
  if (!g_icon_path.empty()) return g_icon_path;
  const char* icon = getenv("TINYJS_ICON");
  return icon ? icon : "";
}

// True when GTK is driving a real X11 display (including XWayland). Wayland
// forbids a client from placing its own toplevels, so this is what decides
// whether setPosition/center can do anything.
static bool on_x11();

// The monitor a window sits on. Both obvious lookups can come up empty — an
// unrealized window has no GdkWindow, and Wayland compositors routinely expose
// no "primary" monitor — so fall back to the first monitor rather than leaving
// the caller with a 0x0 screen rect, which apps then size themselves from.
static GdkMonitor* monitor_for(GdkDisplay* d, GdkWindow* gw) {
  GdkMonitor* m = gw ? gdk_display_get_monitor_at_window(d, gw) : nullptr;
  if (!m) m = gdk_display_get_primary_monitor(d);
  if (!m && gdk_display_get_n_monitors(d) > 0) m = gdk_display_get_monitor(d, 0);
  return m;
}

// ----------------------------------------------------------- screens (#70) ---
// GDK's global space is already logical (application pixels = device pixels
// / the monitor's integer scale), the same units the wire speaks, so screens
// need no layout here — only identity. Caveat that matters for `pixels`:
// GTK3 only knows the INTEGER wl_output/GDK scale; a 125% fractional setup
// reports 1 or 2 depending on the compositor, and `pixels` are then the
// buffer pixels GTK draws at, not the panel's (TODO-screens.md).
static int monitor_index(GdkDisplay* d, GdkMonitor* m) {
  int n = gdk_display_get_n_monitors(d);
  for (int i = 0; i < n; i++)
    if (gdk_display_get_monitor(d, i) == m) return i;
  return 0;
}

// Connector (DP-1, eDP-1) from the plug name — XRandR's output name on X11,
// xdg_output.name on Wayland (GTK 3.24) — plus manufacturer/model, so the
// same port with a different monitor on it isn't "the same screen".
static std::string monitor_plug(GdkDisplay* d, int i) {
G_GNUC_BEGIN_IGNORE_DEPRECATIONS
  gchar* plug = gdk_screen_get_monitor_plug_name(gdk_display_get_default_screen(d), i);
G_GNUC_END_IGNORE_DEPRECATIONS
  std::string out = plug ? plug : "";
  g_free(plug);
  return out;
}

static std::string monitor_uid(GdkDisplay* d, int i) {
  GdkMonitor* m = gdk_display_get_monitor(d, i);
  const char* mf = gdk_monitor_get_manufacturer(m);
  const char* md = gdk_monitor_get_model(m);
  std::string plug = monitor_plug(d, i);
  if (plug.empty() && !mf && !md) return std::to_string(i);
  return plug + "/" + (mf ? mf : "") + "/" + (md ? md : "");
}

// laptop panels sit on embedded connectors
static bool monitor_internal(GdkDisplay* d, int i) {
  std::string plug = monitor_plug(d, i);
  return plug.rfind("eDP", 0) == 0 || plug.rfind("LVDS", 0) == 0 ||
         plug.rfind("DSI", 0) == 0;
}

// `"screenId":N,"local":{..},"pixels":{..}` — x/y is the window's global
// origin, w/h its page box.
static std::string window_screen_fields(GdkDisplay* d, GdkMonitor* m, int x, int y,
                                        int w, int h) {
  GdkRectangle geo = {0, 0, 0, 0};
  int sc = 1;
  if (m) { gdk_monitor_get_geometry(m, &geo); sc = gdk_monitor_get_scale_factor(m); }
  int lx = x - geo.x, ly = y - geo.y;
  return "\"screenId\":" + std::to_string(m ? monitor_index(d, m) : 0) +
         ",\"local\":{\"x\":" + std::to_string(lx) + ",\"y\":" + std::to_string(ly) + "}" +
         ",\"pixels\":{\"x\":" + std::to_string(lx * sc) + ",\"y\":" + std::to_string(ly * sc) +
         ",\"width\":" + std::to_string(w * sc) + ",\"height\":" + std::to_string(h * sc) + "}";
}

// -------------------------------------------------------- window registry ---

static WebKitWebView* wv_for(const std::string& winid) {
  if (winid.empty() || winid == "main") return g_wv;
  auto it = g_secwins.find(winid);
  return it == g_secwins.end() ? nullptr : it->second->wv;
}

static GtkWindow* win_for(const std::string& winid) {
  if (winid.empty() || winid == "main") return g_win;
  auto it = g_secwins.find(winid);
  return it == g_secwins.end() ? nullptr : it->second->win;
}

static SecWin* sec_for(const std::string& winid) {
  auto it = g_secwins.find(winid);
  return it == g_secwins.end() ? nullptr : it->second;
}

// The webview inside a toplevel; null = whichever of ours is active (main if
// none is), for menus that belong to no one window.
static WebKitWebView* wv_in(GtkWindow* win) {
  if (!win) {
    for (auto& kv : g_secwins)
      if (kv.second->win && gtk_window_is_active(kv.second->win)) return kv.second->wv;
    return g_wv;
  }
  if (win == g_win) return g_wv;
  for (auto& kv : g_secwins)
    if (kv.second->win == win) return kv.second->wv;
  return nullptr;
}

// Is this window meant to be user-fixed? (what the app asked for, which is not
// the same as GTK's resizable flag — see apply_fixed.)
static bool win_fixed(const std::string& winid) {
  if (winid.empty() || winid == "main") return g_fixed_main;
  SecWin* sw = sec_for(winid);
  return sw ? sw->fixed : false;
}

// setResizable(false) means "the user can't drag the edges". On macOS and
// Windows it leaves the app's own setSize alone; GTK conflates the two, sizing
// a non-resizable window to its child's natural request, so the app can no
// longer shrink its own window (a fixed deck collapsing to a titlebar just
// stayed put). Only enforce it at the toolkit level where the WM actually
// offers a resize affordance — on an undecorated window there is nothing to
// suppress, so leave GTK resizable and let setSize mean what it says. The
// app's intent is still what getState reports and what suppresses the
// client-side grips.
static void apply_fixed(const std::string& winid) {
  GtkWindow* win = win_for(winid);
  if (!win) return;
  bool enforce = win_fixed(winid) && gtk_window_get_decorated(win);
  gtk_window_set_resizable(win, enforce ? FALSE : TRUE);
}

static void eval_in(const std::string& winid, const std::string& js) {
  WebKitWebView* wv = wv_for(winid);
  if (!wv) return;
  webkit_web_view_evaluate_javascript(wv, js.c_str(), -1, nullptr, nullptr,
                                      nullptr, nullptr, nullptr);
}

static void eval_all(const std::string& js) {
  eval_in("main", js);
  for (auto& kv : g_secwins) eval_in(kv.first, js);
}

// Resolve/reject a page call: callid is "<winid>:<seq>".
static void reply_to_call(const std::string& callid, int status, const std::string& json) {
  // q<digits>: a dialog the BACKEND opened (#36, a page printToPDF's save
  // panel) — the answer goes back to it as a read-back, not into a page.
  if (callid.size() > 1 && callid[0] == 'q' &&
      callid.find_first_not_of("0123456789", 1) == std::string::npos) {
    pipe_write_line("GOT " + callid.substr(1) + " " + json);
    return;
  }
  size_t colon = callid.find(':');
  if (colon == std::string::npos) return;
  std::string winid = callid.substr(0, colon);
  std::string seq = callid.substr(colon + 1);
  if (seq.empty()) return;
  for (char c : seq) if (c < '0' || c > '9') return;
  std::string js = "window.__tinyResolve(" + seq + "," +
                   (status == 0 ? "true" : "false") + "," + json_escape(json) + ")";
  eval_in(winid, js);
}

// --------------------------------------------------------- page injection ---

static std::string tiny_shim_js(const std::string& winid) {
  // An undecorated GTK window has no resize edges — the WM draws none and the
  // WebView covers the whole surface — so a frameless app simply can't be
  // resized unless the page provides the grips. Tell the client which windows
  // need them (macOS/Windows get theirs from the platform).
  GtkWindow* w0 = win_for(winid);
  const char* frameless = (w0 && !gtk_window_get_decorated(w0)) ? "true" : "false";
  // Every message carries a per-DOCUMENT token the launcher planted in this
  // page (window.__TINY_TOK, set by assign_call_token at commit). The winid
  // baked in below cannot be trusted on its own: a window-mode popup runs
  // its OPENER's content manager — WebKit builds the new page from the
  // opener's PageConfiguration, so our fresh manager is ignored (measured,
  // and it's what WebKitWebView.cpp's configurationForNextRelatedView does)
  // — which means the popup's messages arrive on main's handler tagged
  // "main". Left there, a hostile popup's calls would be ATTRIBUTED TO THE
  // OPENER'S ORIGIN and inherit its "api" gate. The token is minted per
  // document by the launcher, so it names the real sender; calls made
  // before it lands are queued rather than sent under the wrong identity.
  return
    "(() => {\n"
    "  if (window.__tinyShim) return; window.__tinyShim = true;\n"
    // Don't clobber a label the launcher already planted: assign_call_token
    // runs just before this document's scripts, and in a popup its winid is
    // the right one while the baked value below is the opener's.
    "  window.__TINY_WIN = window.__TINY_WIN || " + json_escape(winid) + ";\n"
    "  window.__TINY_FRAMELESS = " + frameless + ";\n"
    "  let seq = 0, giveUp = false, q = []; const pending = {};\n"
    "  const post = (s, payload) => window.webkit.messageHandlers.tiny.postMessage(\n"
    "    (window.__TINY_TOK || '') + '|' + String(s) + ':' + String(payload));\n"
    "  window.__tinyFlush = () => { const a = q; q = []; for (const e of a) post(e[0], e[1]); };\n"
    // Last resort: a page that never gets a token (a document the launcher
    // never saw commit) falls back to the untokened form, which the launcher
    // accepts only from a window whose content manager it knows is not
    // shared AND that has never been handed a token (otherwise the sender
    // is a subframe — issues/18). Without this an unusual load would hang
    // the app's own boot.
    "  setTimeout(() => { giveUp = true; window.__tinyFlush(); }, 1500);\n"
    "  window.__invoke = (payload) => new Promise((res, rej) => {\n"
    "    const s = ++seq; pending[s] = { res, rej };\n"
    "    if (window.__TINY_TOK || giveUp) post(s, payload); else q.push([s, payload]);\n"
    "  });\n"
    "  window.__tinyResolve = (s, ok, jsonText) => {\n"
    "    const p = pending[s]; if (!p) return; delete pending[s];\n"
    "    let v = null; try { v = JSON.parse(jsonText); } catch (e) {}\n"
    "    ok ? p.res(v) : p.rej(v);\n"
    "  };\n"
    "})();\n";
}

// token -> the document that holds it, and each window's current token (one
// per document; a navigation mints a new one and retires the old). The ORIGIN
// is captured with the token, at commit, and never re-read live. WebKit says
// nothing binding about WHEN a view's active uri becomes the requested one:
// if it flips at provisional-load start, the old document is still running
// and still posting, and reading the uri at message time would stamp those
// in-flight calls with the DESTINATION's origin for a whole round trip — a
// page that picks a slow destination picks how long. (Measured on WebKitGTK
// 2.52.3 the flip is late, so that race isn't reachable there; pinning the
// origin to the document makes it not a question. TODO-site-wrapper.md.)
struct CallToken {
  std::string winid;
  std::string origin;
};
static std::map<std::string, CallToken> g_call_tokens;
static std::map<std::string, std::string> g_win_token;
// Content managers serving more than one page — i.e. an opener whose
// window-mode popup inherited it — with a count, because one opener can have
// several popups alive at once. Untokened messages arriving on one of these
// cannot be attributed and are dropped.
static std::map<WebKitUserContentManager*, int> g_shared_ucms;

// A page posted "<seq>:<payload>" from window `winid`.
static std::string origin_from_uri(const char* uri);  // browser affordances below

static void on_script_message(WebKitUserContentManager* ucm, WebKitJavascriptResult* res,
                              gpointer user_data) {
  const char* winid = (const char*)user_data;
  JSCValue* v = webkit_javascript_result_get_js_value(res);
  char* str = jsc_value_to_string(v);
  if (!str) return;
  std::string msg = str;
  g_free(str);
  // "<token>|<seq>:<payload>" — the token names the sending DOCUMENT (see
  // tiny_shim_js); an empty one means the page never got one.
  size_t bar = msg.find('|');
  if (bar == std::string::npos) return;
  std::string tok = msg.substr(0, bar);
  size_t colon = msg.find(':', bar + 1);
  if (colon == std::string::npos) return;
  std::string seq = msg.substr(bar + 1, colon - bar - 1);
  std::string payload = msg.substr(colon + 1);
  // The seq is the page's own counter and round-trips in RET, which only
  // accepts digits. Anything else isn't our client talking (#30.6).
  if (seq.empty() || seq.size() > 15 ||
      seq.find_first_not_of("0123456789") != std::string::npos)
    return;

  std::string from = winid;  // the manager's owner, the untokened fallback
  bool have_origin = false;
  std::string origin;
  if (!tok.empty()) {
    auto it = g_call_tokens.find(tok);
    if (it == g_call_tokens.end()) return;  // stale/forged token: not a window
    from = it->second.winid;
    origin = it->second.origin;  // the document's own, captured at commit
    have_origin = true;
  } else if (g_shared_ucms.count(ucm)) {
    // Ambiguous: this manager serves an opener AND its popup, so "whoever
    // owns the manager" is a guess, and guessing wrong hands one page's
    // origin gate to the other. Drop instead.
    if (getenv("TINYJS_DEBUG"))
      fprintf(stderr, "tinyjs: dropped an untokened call on a shared content manager\n");
    return;
  } else if (g_win_token.count(winid)) {
    // The manager's owner HAS a committed document holding a token, so an
    // untokened message isn't from that document — the shim there sends the
    // token. What's left is a SUBFRAME: the handler is registered for every
    // frame, the signal carries no frame, and a cross-origin iframe can't
    // read the top frame's __TINY_TOK. Accepting it would stamp the iframe
    // with the TOP frame's origin and hand it that origin's "api" gate
    // (issues/18). The fallback stays only for a window that has never had
    // a document commit — before which no subframe can exist either.
    if (getenv("TINYJS_DEBUG"))
      fprintf(stderr, "tinyjs: dropped an untokened call from a tokened window "
                      "(a subframe)\n");
    return;
  }

  // Last element: the calling page's origin, for the bridge's "api"
  // origin sub-gates. WebKitGTK's script-message signal carries no frame
  // info (unlike WKScriptMessage.frameInfo or WebView2's Source), so this
  // is the sending window's MAIN-FRAME origin — attested by the UI process
  // (page JS can't spoof it) but frame-blind. The tiny shim only injects
  // top-frame, and a subframe can't hold a token (it can't read the top
  // frame's, and the launcher sees no subframe commits to mint one from),
  // so subframes have no way in: untokened calls are dropped once the
  // window has a token, above. Tokened calls carry their document's
  // committed origin; only the untokened fallback (a window with no
  // committed document yet, on a manager it knows is not shared) reads the
  // view live.
  if (!have_origin) {
    WebKitWebView* wv = wv_for(from);
    origin = origin_from_uri(wv ? webkit_web_view_get_uri(wv) : nullptr);
  }
  pipe_write_line("CALL " + from + ":" + seq +
                  " [" + json_escape(payload) + "," + json_escape(origin) + "]");
}

// One token per document, planted at commit — the only thing that tells the
// launcher which page a message came from when a manager is shared.
static void assign_call_token(WebKitWebView* wv, const std::string& winid) {
  auto old = g_win_token.find(winid);
  if (old != g_win_token.end()) g_call_tokens.erase(old->second);
  char* uuid = g_uuid_string_random();
  std::string tok = uuid ? uuid : "";
  g_free(uuid);
  if (tok.empty()) return;
  // Captured HERE, where the active uri is the committed document's — not at
  // message time, where it may already be pointing at wherever the page just
  // asked to go.
  g_call_tokens[tok] = {winid, origin_from_uri(webkit_web_view_get_uri(wv))};
  g_win_token[winid] = tok;
  // __TINY_WIN rides along: the shim baked in the manager owner's id, which
  // is wrong in a popup sharing its opener's manager, and tiny.win.id reads
  // it. Routing never trusts it (that's the token's job) — this keeps the
  // page's own label honest.
  std::string js = "window.__TINY_TOK=" + json_escape(tok) +
                   ";window.__TINY_WIN=" + json_escape(winid) +
                   ";window.__tinyFlush&&window.__tinyFlush()";
  webkit_web_view_evaluate_javascript(wv, js.c_str(), -1, nullptr, nullptr,
                                      nullptr, nullptr, nullptr);
}

// pageOrigin "app" media server (Linux media over loopback, below).
static SoupServer* g_media_srv = nullptr;
static std::string g_media_host;    // "127.0.0.1:<port>"
static std::string g_media_secret;  // 32 hex chars
static std::string g_media_base;    // "http://" + host + "/" + secret

// Isolated script world holding the last DOM contextmenu point (make_ucm).
#define CTX_POS_WORLD "tinyjs-ctxpos"

// Build a UserContentManager with the full injection set for a window.
static WebKitUserContentManager* make_ucm(const std::string& winid) {
  WebKitUserContentManager* ucm = webkit_user_content_manager_new();
  auto add = [&](const std::string& src) {
    WebKitUserScript* s = webkit_user_script_new(
        src.c_str(), WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
        WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, nullptr, nullptr);
    webkit_user_content_manager_add_script(ucm, s);
    webkit_user_script_unref(s);
  };
  add(tiny_shim_js(winid));
  // pageOrigin "app": where tiny.js sends media elements (media_srv_cb).
  // Only app://localhost top documents learn the secret: the allow-list
  // keeps the script off every other page, and the script checks the
  // (unforgeable) location.origin itself as well.
  if (!g_media_base.empty()) {
    const char* allow[] = {"app://localhost/*", nullptr};
    std::string js = "if (location.origin === 'app://localhost') "
                     "Object.defineProperty(window, '__TINY_MEDIA_BASE', { value: " +
                     json_escape(g_media_base) + " });";
    WebKitUserScript* s = webkit_user_script_new(
        js.c_str(), WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
        WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, allow, nullptr);
    webkit_user_content_manager_add_script(ucm, s);
    webkit_user_script_unref(s);
  }
  add(TINY_CLIENT_JS);
  // #118: a keyboard-opened context menu (Shift+F10, Menu key) reaches
  // on_context_menu as a key press with no position, but WebKit has already
  // dispatched the DOM contextmenu event at the point it picked (the focused
  // element / selection). Remember that point in an isolated world — the
  // page can neither see nor overwrite it — for on_context_menu to read.
  {
    WebKitUserScript* s = webkit_user_script_new_for_world(
        "addEventListener('contextmenu', e => {"
        " globalThis.__tinyCtxPos = [e.clientX, e.clientY, performance.now()]; },"
        " true);",
        WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
        WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, CTX_POS_WORLD, nullptr, nullptr);
    webkit_user_content_manager_add_script(ucm, s);
    webkit_user_script_unref(s);
  }
  const char* inject = getenv("TINYJS_INJECT");
  if (inject && *inject) add(inject);
  g_signal_connect_data(ucm, "script-message-received::tiny",
                        G_CALLBACK(on_script_message), g_strdup(winid.c_str()),
                        [](gpointer data, GClosure*) { g_free(data); }, (GConnectFlags)0);
  webkit_user_content_manager_register_script_message_handler(ucm, "tiny");
  return ucm;
}

// ------------------------------------------------- context menu (all wins) ---

static std::vector<MenuItemSpec> g_ctx_items;   // custom right-click menu
static bool g_ctx_custom = false;
static bool g_ctx_suppress = false;

// live item registry (menu bar + tray + ctx), id -> widget (may be null for ctx)
struct RegItem {
  GtkWidget* widget = nullptr;   // GtkCheckMenuItem
  std::string label;
  bool checked = false, enabled = true;
  std::string kind;              // "menu" | "tray" | "ctx"
  GtkWindow* owner = nullptr;    // menu-bar items: the window whose bar holds
                                 // THIS copy. A GTK menu bar lives inside one
                                 // toplevel, so a menu shown in three windows
                                 // is three sets of widgets sharing ids.
                                 // null for tray / context.
};
// Hence a multimap: an app-wide MENUUPD patches every copy, MENUUPD@<win> one.
static std::multimap<std::string, RegItem> g_items;

static GtkWidget* build_gtk_menu(const std::vector<MenuItemSpec>& items,
                                 const std::string& kind, GtkWindow* owner,
                                 GtkAccelGroup* accel);
static void clear_registry_kind(const std::string& kind, GtkWindow* owner);

// The custom right-click menu is OUR GtkMenu, not WebKit's: a
// WebKitContextMenuItem takes no image (nor a check mark), so item icons and
// `checked` need the same builder as the menu bar. Stock roles ride the
// webview's editing commands there (add_stock_items), greyed per click.
// Rebuilt from g_ctx_items on every right-click; the previous one is kept
// until then, because its widgets are in g_items and menu.update reaches
// them (an update while it's open shows live).
static GtkWidget* g_ctx_menu = nullptr;

// #118: pop the custom menu where WebKit's own would go. A right-click
// (button press) is at the pointer; anything else — Shift+F10 or the Menu
// key arrive as a GDK_KEY_PRESS — is read back from the isolated world's
// record of the DOM event, which is in CSS px of the top frame (hence the
// zoom). The read is async, so the menu shows a moment later. Nothing to
// read (a focused iframe: the recorder is top-frame only) → the pointer,
// as before.
struct CtxPopup {
  GtkWidget* menu;
  WebKitWebView* wv;
  GdkEvent* event;
};
static void ctx_popup_at_pos(GObject* src, GAsyncResult* res, gpointer data) {
  CtxPopup* p = (CtxPopup*)data;
  JSCValue* v = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(src), res, nullptr);
  bool placed = false;
  // The menu may have been replaced (another right-click) or destroyed with
  // its window while we waited.
  if (p->menu == g_ctx_menu && g_ctx_menu && gtk_widget_get_window(GTK_WIDGET(p->wv))) {
    if (v && jsc_value_is_array(v)) {
      JSCValue* jx = jsc_value_object_get_property_at_index(v, 0);
      JSCValue* jy = jsc_value_object_get_property_at_index(v, 1);
      if (jsc_value_is_number(jx) && jsc_value_is_number(jy)) {
        double z = webkit_web_view_get_zoom_level(p->wv);
        GtkAllocation a;
        gtk_widget_get_allocation(GTK_WIDGET(p->wv), &a);
        // Clamped to the view: the point is ours, but cheap to be sure.
        double x = std::clamp(jsc_value_to_double(jx) * z, 0.0, (double)a.width);
        double y = std::clamp(jsc_value_to_double(jy) * z, 0.0, (double)a.height);
        GdkRectangle r = {(int)x, (int)y, 1, 1};
        if (!gtk_widget_get_has_window(GTK_WIDGET(p->wv))) { r.x += a.x; r.y += a.y; }
        gtk_menu_popup_at_rect(GTK_MENU(g_ctx_menu), gtk_widget_get_window(GTK_WIDGET(p->wv)),
                               &r, GDK_GRAVITY_NORTH_WEST, GDK_GRAVITY_NORTH_WEST, p->event);
        placed = true;
      }
      g_object_unref(jx);
      g_object_unref(jy);
    }
    if (!placed) gtk_menu_popup_at_pointer(GTK_MENU(g_ctx_menu), p->event);
  }
  if (v) g_object_unref(v);
  if (p->event) gdk_event_free(p->event);
  g_object_unref(p->wv);
  delete p;
}

static gboolean on_context_menu(WebKitWebView* wv, WebKitContextMenu*,
                                GdkEvent* event, WebKitHitTestResult*, gpointer) {
  if (g_ctx_custom) {
    clear_registry_kind("ctx", nullptr);
    if (g_ctx_menu) gtk_widget_destroy(g_ctx_menu);
    GtkWidget* top = gtk_widget_get_toplevel(GTK_WIDGET(wv));
    g_ctx_menu = build_gtk_menu(g_ctx_items, "ctx",
                                GTK_IS_WINDOW(top) ? GTK_WINDOW(top) : nullptr, nullptr);
    // The owner was for the stock items' webview; the registry keeps context
    // items window-less, so win.menu.* never patches this one popup.
    for (auto& kv : g_items)
      if (kv.second.kind == "ctx") kv.second.owner = nullptr;
    // Attached, it dies with its webview (a closed secondary window): forget
    // it then, or the next right-click destroys it twice.
    g_signal_connect(g_ctx_menu, "destroy", G_CALLBACK(+[](GtkWidget*, gpointer) {
      g_ctx_menu = nullptr;
      clear_registry_kind("ctx", nullptr);
    }), nullptr);
    gtk_menu_attach_to_widget(GTK_MENU(g_ctx_menu), GTK_WIDGET(wv), nullptr);
    gtk_widget_show_all(g_ctx_menu);
    if (event && event->type == GDK_BUTTON_PRESS) {
      gtk_menu_popup_at_pointer(GTK_MENU(g_ctx_menu), event);
    } else {
      // Only a point recorded just now is this menu's. An older one is from
      // an event that never reached here (the page called preventDefault, or
      // the default menu was on) or from the top frame when this menu's
      // event fired in an iframe (which records nothing up here).
      auto* p = new CtxPopup{g_ctx_menu, WEBKIT_WEB_VIEW(g_object_ref(wv)),
                             event ? gdk_event_copy(event) : nullptr};
      webkit_web_view_evaluate_javascript(
          wv, "(() => { const p = globalThis.__tinyCtxPos;"
              " globalThis.__tinyCtxPos = null;"
              " return p && performance.now() - p[2] < 1000 ? p : null; })()",
          -1, CTX_POS_WORLD, nullptr, nullptr, ctx_popup_at_pos, p);
    }
    return TRUE;  // ours is up; WebKit shows nothing
  }
  if (g_ctx_suppress) return TRUE;  // show nothing
  return FALSE;                     // default WebKit menu
}

// ------------------------------------------------------------ drop files ----

// WebKitGTK delivers HTML5 drops to the page itself but real filesystem paths
// only travel in the text/uri-list selection. WebKit requests that selection
// when a drag ENTERS the view (to answer dragover), not when it's released
// (#77: DROP fired on every drag-in) — so cache the paths per drag context
// and emit DROP from drag-drop. If the data is still in flight at drop time
// the drop is remembered and DROP goes out when it lands. Both slots hold a
// ref so a freed context's address can't alias the next drag's.
static GdkDragContext* g_drag_ctx = nullptr;   // context g_drag_json belongs to
static std::string g_drag_json;
static GdkDragContext* g_drop_waiting = nullptr;  // dropped before its data came

static void drag_slot_set(GdkDragContext** slot, GdkDragContext* ctx) {
  if (ctx) g_object_ref(ctx);
  if (*slot) g_object_unref(*slot);
  *slot = ctx;
}

static void on_drag_data_received(GtkWidget*, GdkDragContext* ctx, gint, gint,
                                  GtkSelectionData* data, guint, guint, gpointer) {
  GdkAtom target = gtk_selection_data_get_data_type(data);
  char* name = gdk_atom_name(target);
  bool is_uris = name && !strcmp(name, "text/uri-list");
  g_free(name);
  if (!is_uris) return;
  gchar** uris = gtk_selection_data_get_uris(data);
  if (!uris) return;
  std::string json = "[";
  bool any = false;
  for (int i = 0; uris[i]; i++) {
    char* path = g_filename_from_uri(uris[i], nullptr, nullptr);
    if (!path) continue;
    if (any) json += ",";
    json += json_escape(path);
    any = true;
    g_free(path);
  }
  json += "]";
  g_strfreev(uris);
  if (!any) return;
  if (ctx && ctx == g_drop_waiting) {
    drag_slot_set(&g_drop_waiting, nullptr);
    pipe_write_line("DROP " + json);
    return;
  }
  drag_slot_set(&g_drag_ctx, ctx);
  g_drag_json = json;
}

// Runs before WebKit's own drag-drop (class handler) and lets it proceed.
// GTK emits drag-leave just before drag-drop, so the cache can't be cleared
// on leave; a later drag simply replaces it.
static gboolean on_drag_drop(GtkWidget*, GdkDragContext* ctx, gint, gint, guint, gpointer) {
  if (ctx && ctx == g_drag_ctx) {
    std::string json = g_drag_json;
    drag_slot_set(&g_drag_ctx, nullptr);
    g_drag_json.clear();
    pipe_write_line("DROP " + json);
  } else {
    drag_slot_set(&g_drop_waiting, ctx);
  }
  return FALSE;
}

// ------------------------------------------------------------- webview ------

// The pointer button-press that a page drag region rides on is consumed by
// the WebView, and by the time `win.startDrag` round-trips through the backend
// there's no event context left — so gtk_window_begin_move_drag with
// GDK_CURRENT_TIME can't get a valid grab serial from the compositor (windows
// silently refuse to move on Wayland). Capture the live press here (device +
// timestamp) and hand it to begin_move_drag when DRAGWIN arrives.
static GWeakRef g_last_press_device;
static guint32 g_last_press_time = 0;

static gboolean on_button_press(GtkWidget*, GdkEventButton* ev, gpointer) {
  if (ev->button == 1) {
    g_weak_ref_set(&g_last_press_device, ev->device);
    g_last_press_time = ev->time;
  }
  return FALSE;  // let the WebView handle the click too
}

// getUserMedia: WebKit's default for an unhandled permission-request is deny,
// so a camera app fails silently. Unlike macOS (TCC prompt) and Windows
// (WebView2's own prompt) there is no OS consent layer underneath us here,
// so the grant is gated on the app's manifest instead: the backend forwards
// tinyjs.json's "permissions" block as TINYJS_MEDIA ("camera,microphone")
// and only what the app declared is allowed. Device-info (enumerateDevices
// labels, for camera pickers) rides the same gate.
// The manifest entitles the APP, not every page in it (#24): the requesting
// origin must also be trusted — the app's own file:// pages, the dev server,
// or an "api.origins" key that allows media.<kind> (TINYJS_MEDIA_ORIGINS,
// "<kind> <pattern>" lines, see mediaTrustLines in bridge.js). Anything else
// is denied: there's no prompt to fall back to. The origin is the webview's
// main-frame URI — frame-blind, like CALL stamping (TODO-site-wrapper.md),
// so a third-party iframe inside a trusted page still rides the page's grant.
// pageOrigin "app" (#123): the app's own pages load from app://localhost/
// instead of file://; app_scheme_cb serves g_app_root (realpath of the main
// page's folder) there. TINYJS_PAGE_ORIGIN=app turns it on (spawn env; Linux
// has no packaged-attach mode). Off: the scheme isn't registered at all.
static bool g_app_origin = false;
static std::string g_app_root;
#define TINY_APP_ORIGIN "app://localhost"

static bool media_glob(const char* p, const char* s) {
  if (!*p) return !*s;
  if (*p == '*') {
    for (const char* t = s;; t++) {
      if (media_glob(p + 1, t)) return true;
      if (!*t) return false;
    }
  }
  return *s && *p == *s && media_glob(p + 1, s + 1);
}

static bool media_trusted(const std::string& kind, const std::string& origin) {
  if (origin == "file://") return true;
  if (g_app_origin && origin == TINY_APP_ORIGIN) return true;
  static std::vector<std::pair<std::string, std::string>> rules = [] {
    std::vector<std::pair<std::string, std::string>> r;
    const char* env = g_getenv("TINYJS_MEDIA_ORIGINS");
    std::string all = env ? env : "", line;
    for (size_t i = 0; i <= all.size(); i++) {
      if (i < all.size() && all[i] != '\n') { line += all[i]; continue; }
      size_t sp = line.find(' ');
      if (sp != std::string::npos) r.push_back({line.substr(0, sp), line.substr(sp + 1)});
      line.clear();
    }
    return r;
  }();
  for (auto& r : rules)
    if (r.first == kind && media_glob(r.second.c_str(), origin.c_str())) return true;
  return false;
}

static gboolean on_permission_request(WebKitWebView* wv, WebKitPermissionRequest* req, gpointer) {
  const char* env = g_getenv("TINYJS_MEDIA");
  std::string declared = env ? env : "";
  std::string origin = origin_from_uri(webkit_web_view_get_uri(wv));
  auto allowed = [&](const char* kind) {
    return declared.find(kind) != std::string::npos && media_trusted(kind, origin);
  };
  if (WEBKIT_IS_USER_MEDIA_PERMISSION_REQUEST(req)) {
    WebKitUserMediaPermissionRequest* um = WEBKIT_USER_MEDIA_PERMISSION_REQUEST(req);
#if WEBKIT_CHECK_VERSION(2, 34, 0)
    if (webkit_user_media_permission_is_for_display_device(um)) {
      webkit_permission_request_deny(req);  // getDisplayMedia is not this gate
      return TRUE;
    }
#endif
    bool ok = true;
    if (webkit_user_media_permission_is_for_video_device(um) && !allowed("camera")) ok = false;
    if (webkit_user_media_permission_is_for_audio_device(um) && !allowed("microphone")) ok = false;
    if (ok) webkit_permission_request_allow(req);
    else webkit_permission_request_deny(req);
    return TRUE;
  }
  if (WEBKIT_IS_DEVICE_INFO_PERMISSION_REQUEST(req)) {
    if (allowed("camera") || allowed("microphone")) webkit_permission_request_allow(req);
    else webkit_permission_request_deny(req);
    return TRUE;
  }
  return FALSE;  // everything else keeps WebKit's default (deny)
}

// tinyjs.json "debug" via TINYJS_DEBUG spawn env: absent = no inspector at
// all (developer extras stay off, so no built-in shortcut either), "1" = F12
// opens it in its own window, "open" = every window auto-opens it at
// creation. `tinyjs dev` seeds TINYJS_DEBUG=1.
static int debug_mode() {  // 0 off, 1 on, 2 on + auto-open per window
  static int mode = -1;
  if (mode < 0) {
    const char* d = getenv("TINYJS_DEBUG");
    if (!d || !*d || !strcmp(d, "0") || !g_ascii_strcasecmp(d, "false") ||
        !g_ascii_strcasecmp(d, "no") || !g_ascii_strcasecmp(d, "off")) {
      mode = 0;
    } else {
      mode = !strcmp(d, "open") ? 2 : 1;
    }
  }
  return mode;
}

static WebKitSettings* make_settings() {
  WebKitSettings* s = webkit_settings_new();
  webkit_settings_set_enable_developer_extras(s, debug_mode() ? TRUE : FALSE);
  webkit_settings_set_enable_webgl(s, TRUE);
  webkit_settings_set_javascript_can_access_clipboard(s, FALSE);
  // Only grant file:// universal access to local file:// apps (never app://
  // or remote http(s) site wrappers).
  if (!g_app_origin && !g_target_is_url) {
    webkit_settings_set_allow_file_access_from_file_urls(s, TRUE);
    webkit_settings_set_allow_universal_access_from_file_urls(s, TRUE);
  }
  webkit_settings_set_enable_media_stream(s, TRUE);
  webkit_settings_set_enable_mediasource(s, TRUE);
  // macOS parity: WKPreferences defaults javaScriptCanOpenWindowsAutomatically
  // to YES on desktop, WebKitGTK to FALSE — without this, a second
  // gesture-less window.open silently never reaches `create` (measured
  // 2026-08-05: the first sneaks through, later ones vanish). The "popups"
  // config + POPUPQ ask is the actual gate.
  webkit_settings_set_javascript_can_open_windows_automatically(s, TRUE);
  const char* ua = getenv("TINYJS_UA");
  if (ua && *ua) webkit_settings_set_user_agent(s, ua);
  return s;
}

// Enable experimental WebKit features by name (WebGPU parity with the macOS
// launcher, which force-enables the WebKit flag).
static void enable_features(WebKitSettings* s) {
  WebKitFeatureList* list = webkit_settings_get_experimental_features();
  if (!list) return;
  for (gsize i = 0; i < webkit_feature_list_get_length(list); i++) {
    WebKitFeature* f = webkit_feature_list_get(list, i);
    const char* ident = webkit_feature_get_identifier(f);
    if (ident && (!strcmp(ident, "WebGPUEnabled") || !strcmp(ident, "WebGPU"))) {
      webkit_settings_set_feature_enabled(s, f, TRUE);
    }
  }
  webkit_feature_list_unref(list);
}

// tiny-media://proxy/?u=<url> — stream a remote http(s) resource with
// permissive CORS so cross-origin audio is untainted for Web Audio.
//
// Who may use it (#30): the response carries ACAO:*, so whoever can fetch it
// can read any URL the launcher reaches, CORS bypassed. The requester is the
// Origin header WebKit stamps on every request whose response a page could
// read (cors fetch, crossorigin media; pages can't set it), else the
// window's main-frame origin. It must be trusted for "proxy": the app's own
// pages, or an "api.origins" key allowing media.proxy (mediaTrustLines).
// Document loads (Accept: text/html) are refused — a frame navigated to
// tiny-media://proxy/?u=<its own page> would otherwise run as the proxy's
// origin and fetch it same-origin with no Origin to check — and every
// response carries CSP sandbox as a backstop. Request headers need
// WebKitGTK 2.36; older ones fall back to the main-frame origin alone.
static SoupSession* g_media_session = nullptr;

static bool media_proxy_allowed(WebKitURISchemeRequest* req) {
  std::string who, ref, accept;
#if WEBKIT_CHECK_VERSION(2, 36, 0)
  if (SoupMessageHeaders* rh = webkit_uri_scheme_request_get_http_headers(req)) {
    if (const char* o = soup_message_headers_get_one(rh, "Origin")) who = o;
    if (const char* rf = soup_message_headers_get_one(rh, "Referer")) ref = rf;
    if (const char* a = soup_message_headers_get_one(rh, "Accept")) accept = a;
  }
#endif
  if (who.empty() && !ref.empty()) who = origin_from_uri(ref.c_str());
  if (who.empty()) {
    WebKitWebView* wv = webkit_uri_scheme_request_get_web_view(req);
    who = origin_from_uri(wv ? webkit_web_view_get_uri(wv) : nullptr);
  }
  bool doc = contains_ci(accept, "text/html");
  if (doc || !media_trusted("proxy", who)) {
    fprintf(stderr, "tinyjs: tiny-media proxy refused for %s%s\n", who.c_str(),
            doc ? " (document load)"
                : " (not trusted: allow media.proxy in tinyjs.json \"api\".origins)");
    return false;
  }
  return true;
}

static void media_scheme_cb(WebKitURISchemeRequest* req, gpointer) {
  if (!media_proxy_allowed(req)) {
    GError* err = g_error_new_literal(WEBKIT_NETWORK_ERROR, 1,
        "tiny.proxyURL: this origin may not use the media proxy");
    webkit_uri_scheme_request_finish_error(req, err);
    g_error_free(err);
    return;
  }
  const char* uri = webkit_uri_scheme_request_get_uri(req);
  std::string upstream;
  if (GUri* parsed = uri ? g_uri_parse(uri, G_URI_FLAGS_ENCODED_QUERY, nullptr) : nullptr) {
    if (const char* qs = g_uri_get_query(parsed)) {
      if (GHashTable* t = g_uri_parse_params(qs, -1, "&", G_URI_PARAMS_NONE, nullptr)) {
        if (const char* uv = (const char*)g_hash_table_lookup(t, "u")) upstream = uv;
        g_hash_table_unref(t);
      }
    }
    g_uri_unref(parsed);
  }
  if (g_ascii_strncasecmp(upstream.c_str(), "http://", 7) != 0 &&
      g_ascii_strncasecmp(upstream.c_str(), "https://", 8) != 0) {
    GError* err = g_error_new_literal(WEBKIT_NETWORK_ERROR, 1, "bad tiny-media url");
    webkit_uri_scheme_request_finish_error(req, err);
    g_error_free(err);
    return;
  }
  if (!g_media_session) g_media_session = soup_session_new();
  SoupMessage* msg = soup_message_new("GET", upstream.c_str());
  if (!msg) {
    GError* err = g_error_new_literal(WEBKIT_NETWORK_ERROR, 1, "bad tiny-media url");
    webkit_uri_scheme_request_finish_error(req, err);
    g_error_free(err);
    return;
  }
  GCancellable* cancel = g_cancellable_new();
  g_signal_connect_data(msg, "restarted",
      G_CALLBACK(+[](SoupMessage* m, gpointer d) {
        GUri* u = soup_message_get_uri(m);
        const char* sch = u ? g_uri_get_scheme(u) : nullptr;
        if (!sch || (g_ascii_strcasecmp(sch, "http") != 0 &&
                     g_ascii_strcasecmp(sch, "https") != 0)) {
          g_cancellable_cancel(G_CANCELLABLE(d));
        }
      }),
      g_object_ref(cancel), [](gpointer d, GClosure*) { g_object_unref(d); }, (GConnectFlags)0);
  g_object_ref(req);
  soup_session_send_async(g_media_session, msg, G_PRIORITY_DEFAULT, cancel,
    [](GObject* src, GAsyncResult* res, gpointer data) {
      WebKitURISchemeRequest* req = (WebKitURISchemeRequest*)data;
      GError* error = nullptr;
      GInputStream* stream = soup_session_send_finish(SOUP_SESSION(src), res, &error);
      if (!stream) {
        webkit_uri_scheme_request_finish_error(req, error);
        g_clear_error(&error);
        g_object_unref(req);
        return;
      }
      SoupMessage* m = soup_session_get_async_result_message(SOUP_SESSION(src), res);
      SoupMessageHeaders* h = m ? soup_message_get_response_headers(m) : nullptr;
      goffset len = h ? soup_message_headers_get_content_length(h) : -1;
      const char* ctype = h ? soup_message_headers_get_one(h, "Content-Type") : nullptr;
      // Live icecast-style streams answer 200 with no length; give the media
      // stack a huge synthetic length so it plays progressively.
      if (len <= 0) len = (goffset)1 << 40;
      WebKitURISchemeResponse* resp = webkit_uri_scheme_response_new(stream, len);
      webkit_uri_scheme_response_set_status(resp, 200, nullptr);
      webkit_uri_scheme_response_set_content_type(resp,
          ctype && *ctype ? ctype : "application/octet-stream");
      SoupMessageHeaders* rh = soup_message_headers_new(SOUP_MESSAGE_HEADERS_RESPONSE);
      soup_message_headers_append(rh, "Access-Control-Allow-Origin", "*");
      soup_message_headers_append(rh, "X-Content-Type-Options", "nosniff");
      soup_message_headers_append(rh, "Content-Security-Policy", "sandbox");
      webkit_uri_scheme_response_set_http_headers(resp, rh);
      webkit_uri_scheme_request_finish_with_response(req, resp);
      g_object_unref(resp);
      g_object_unref(stream);
      g_object_unref(req);
    }, req);
  g_object_unref(cancel);
  g_object_unref(msg);
}

// ------------------------------------------------- app://localhost/ ------
// pageOrigin "app" (#123). Same rules as the macOS launcher's serveApp:
//  - host "localhost" only; a request with an Origin header must come from
//    app://localhost, one without must belong to a webview whose main frame
//    is app://localhost (a remote page the app navigated to, or a remote
//    window, can't pull these files in). No ACAO: same-origin only;
//  - "/" and "/dir/" are their index.html; realpath'd, must stay under the
//    root; a missing /shared/… falls back to the root's sibling shared/;
//  - SPA fallback: nothing found and no '.' in the last segment → the
//    root's index.html, 200. Anything else missing is a 404;
//  - /__tiny/file/<abs path> is tiny.fileURL under this origin: any local
//    file (as for a file:// page here), never a document (refused for
//    Accept: text/html, CSP sandbox on the response).
// Range: one byte range per request, as media elements send.
static bool path_under(const std::string& f, const std::string& r) {
  if (r.empty()) return false;
  if (r == "/") return !f.empty() && f[0] == '/';
  return f == r || f.compare(0, r.size() + 1, r + "/") == 0;
}

static std::string real_path(const std::string& p) {
  char* r = realpath(p.c_str(), nullptr);
  if (!r) return "";
  std::string out = r;
  free(r);
  return out;
}

// The app://localhost/ URI of a page file under g_app_root, or "" (app mode
// off, or outside the root: it loads as file:// like before). The root's
// index.html is "/" itself, so a history router starts on its "/" route.
static std::string app_uri_for(const std::string& path) {
  if (!g_app_origin || g_app_root.empty()) return "";
  std::string f = real_path(path);
  if (f.empty() || !path_under(f, g_app_root) || f == g_app_root) return "";
  std::string rel = g_app_root == "/" ? f : f.substr(g_app_root.size());
  if (rel == "/index.html") rel = "/";
  char* esc = g_uri_escape_string(rel.c_str(), "/", FALSE);
  std::string out = std::string(TINY_APP_ORIGIN) + (esc ? esc : "/");
  g_free(esc);
  return out;
}

// realpath of root+rel if it is a regular file under root ("" otherwise);
// a directory means its index.html.
static std::string app_resolve(const std::string& root, const std::string& rel,
                               struct stat* st) {
  std::string f = real_path(root + rel);
  if (f.empty() || !path_under(f, root) || stat(f.c_str(), st) != 0) return "";
  if (S_ISDIR(st->st_mode)) {
    f = real_path(f + "/index.html");
    if (f.empty() || !path_under(f, root) || stat(f.c_str(), st) != 0) return "";
  }
  return S_ISREG(st->st_mode) ? f : "";
}

static std::string app_mime(const std::string& path) {
  size_t dot = path.rfind('.'), sl = path.rfind('/');
  std::string ext = dot == std::string::npos || (sl != std::string::npos && dot < sl)
                        ? "" : path.substr(dot + 1);
  for (auto& c : ext) c = (char)g_ascii_tolower(c);
  // Module scripts need a JavaScript type (strict MIME check), streaming
  // wasm compile needs application/wasm, text is UTF-8; media types are
  // pinned where the shared-mime database spells them differently.
  static const std::map<std::string, std::string> pinned = {
    {"html", "text/html; charset=utf-8"}, {"htm", "text/html; charset=utf-8"},
    {"js", "text/javascript; charset=utf-8"}, {"mjs", "text/javascript; charset=utf-8"},
    {"cjs", "text/javascript; charset=utf-8"}, {"css", "text/css; charset=utf-8"},
    {"json", "application/json; charset=utf-8"}, {"map", "application/json; charset=utf-8"},
    {"webmanifest", "application/manifest+json; charset=utf-8"},
    {"txt", "text/plain; charset=utf-8"}, {"md", "text/markdown; charset=utf-8"},
    {"xml", "application/xml; charset=utf-8"}, {"svg", "image/svg+xml"},
    {"wasm", "application/wasm"}, {"png", "image/png"}, {"jpg", "image/jpeg"},
    {"jpeg", "image/jpeg"}, {"gif", "image/gif"}, {"webp", "image/webp"},
    {"avif", "image/avif"}, {"ico", "image/x-icon"}, {"woff", "font/woff"},
    {"woff2", "font/woff2"}, {"ttf", "font/ttf"}, {"otf", "font/otf"},
    {"mp3", "audio/mpeg"}, {"m4a", "audio/mp4"}, {"aac", "audio/aac"},
    {"flac", "audio/flac"}, {"wav", "audio/wav"}, {"ogg", "audio/ogg"},
    {"oga", "audio/ogg"}, {"opus", "audio/ogg"}, {"mp4", "video/mp4"},
    {"m4v", "video/mp4"}, {"webm", "video/webm"}, {"mov", "video/quicktime"},
  };
  auto it = pinned.find(ext);
  if (it != pinned.end()) return it->second;
  std::string out = "application/octet-stream";
  if (char* ct = g_content_type_guess(path.c_str(), nullptr, 0, nullptr)) {
    if (char* m = g_content_type_get_mime_type(ct)) { out = m; g_free(m); }
    g_free(ct);
  }
  return out;
}

// The file behind a decoded app:// path, or "". /__tiny/file/<abs> is any
// local regular file (as a file:// page here could already load: WebKitGTK
// allows file→file reads; "readAccess" only widens macOS). Anything else is
// under g_app_root, then the root's sibling shared/ for /shared/…, then (spa)
// the root's index.html for an extensionless path.
static std::string app_lookup(const std::string& path, struct stat* st, bool spa) {
  if (path.rfind("/__tiny/file/", 0) == 0) {
    std::string f = real_path(path.substr(12));
    if (f.empty() || stat(f.c_str(), st) != 0 || !S_ISREG(st->st_mode)) return "";
    std::string read_root;
    if (const char* ra = getenv("TINYJS_READ_ACCESS"); ra && *ra) {
      std::string r = ra;
      if (r == "~") r = home_dir();
      else if (r.rfind("~/", 0) == 0) r = home_dir() + r.substr(1);
      read_root = real_path(r);
    }
    std::string sib_shared;
    if (!g_app_root.empty() && g_app_root != "/") {
      sib_shared = real_path(g_app_root.substr(0, g_app_root.rfind('/')) + "/shared");
    }
    bool allowed = (!read_root.empty() && path_under(f, read_root)) ||
                   (!g_app_root.empty() && path_under(f, g_app_root)) ||
                   (!sib_shared.empty() && path_under(f, sib_shared));
    if (!allowed) return "";
    return f;
  }
  std::string f = app_resolve(g_app_root, path, st);
  if (f.empty() && path.rfind("/shared/", 0) == 0) {
    std::string sib = real_path(g_app_root.substr(0, g_app_root.rfind('/')) + "/shared");
    if (!sib.empty()) f = app_resolve(sib, path.substr(7), st);
  }
  if (spa && f.empty() && path.substr(path.rfind('/') + 1).find('.') == std::string::npos)
    f = app_resolve(g_app_root, "/index.html", st);
  return f;
}

static void app_finish_status(WebKitURISchemeRequest* req, int code, const char* msg) {
  size_t n = strlen(msg);
  GInputStream* s = g_memory_input_stream_new_from_data(g_strdup(msg), (gssize)n, g_free);
  WebKitURISchemeResponse* r = webkit_uri_scheme_response_new(s, (gint64)n);
  webkit_uri_scheme_response_set_status(r, code, nullptr);
  webkit_uri_scheme_response_set_content_type(r, "text/plain; charset=utf-8");
  webkit_uri_scheme_request_finish_with_response(req, r);
  g_object_unref(r);
  g_object_unref(s);
}

// One "bytes=a-b" / "bytes=a-" / "bytes=-n" range against a file of `size`
// bytes; anything else (several ranges, other units) means the whole file.
struct ByteRange {
  gint64 start = 0, end = -1;   // inclusive
  bool partial = false;
  bool unsatisfiable = false;   // answer 416 "bytes */size"
};

static bool parse_nonneg_i64(const std::string& s, gint64& out) {
  if (s.empty()) return false;
  for (unsigned char c : s) if (c < '0' || c > '9') return false;
  errno = 0;
  char* end = nullptr;
  gint64 v = g_ascii_strtoll(s.c_str(), &end, 10);
  if (errno == ERANGE || !end || *end != '\0' || v < 0) return false;
  out = v;
  return true;
}

static ByteRange parse_range(const std::string& range, gint64 size) {
  ByteRange r;
  r.end = size - 1;
  if (range.rfind("bytes=", 0) != 0 || range.find(',') != std::string::npos) return r;
  std::string spec = range.substr(6);
  size_t dash = spec.find('-');
  if (dash == std::string::npos) return r;
  std::string a = spec.substr(0, dash), b = spec.substr(dash + 1);
  if (a.empty() && b.empty()) return r;
  if (a.empty()) {
    gint64 n = 0;
    if (!parse_nonneg_i64(b, n)) return r;
    if (n == 0 || size <= 0) { r.partial = true; r.unsatisfiable = true; return r; }
    r.start = n >= size ? 0 : size - n;
  } else {
    gint64 s0 = 0;
    if (!parse_nonneg_i64(a, s0)) return r;
    r.start = s0;
    if (!b.empty()) {
      gint64 e0 = 0;
      if (!parse_nonneg_i64(b, e0)) return r;
      r.end = std::min<gint64>(e0, size - 1);
    }
  }
  r.partial = true;
  r.unsatisfiable = r.start > r.end || r.start >= size || r.start < 0;
  return r;
}

static GInputStream* tf_pread_stream_new(tf::FdP fd, long long at, long long len);

static void app_stream(WebKitURISchemeRequest* req, const std::string& file,
                       gint64 size, const std::string& range, bool sandbox) {
  int raw_fd = open(file.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  struct stat st {};
  if (raw_fd < 0 || fstat(raw_fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    if (raw_fd >= 0) close(raw_fd);
    app_finish_status(req, 404, "Not found");
    return;
  }
  size = (gint64)st.st_size;
  tf::FdP fd(new tf::Fd(raw_fd));
  ByteRange br = parse_range(range, size);
  gint64 start = br.start, end = br.end;
  bool partial = br.partial;
  SoupMessageHeaders* h = soup_message_headers_new(SOUP_MESSAGE_HEADERS_RESPONSE);
  soup_message_headers_append(h, "Accept-Ranges", "bytes");
  soup_message_headers_append(h, "Cache-Control", "no-cache");
  if (sandbox) {
    soup_message_headers_append(h, "X-Content-Type-Options", "nosniff");
    soup_message_headers_append(h, "Content-Security-Policy", "sandbox");
  }
  if (br.unsatisfiable) {
    std::string cr = "bytes */" + std::to_string(size);
    soup_message_headers_append(h, "Content-Range", cr.c_str());
    GInputStream* s = g_memory_input_stream_new();
    WebKitURISchemeResponse* r = webkit_uri_scheme_response_new(s, 0);
    webkit_uri_scheme_response_set_status(r, 416, nullptr);
    webkit_uri_scheme_response_set_http_headers(r, h);  // takes ownership
    webkit_uri_scheme_request_finish_with_response(req, r);
    g_object_unref(r);
    g_object_unref(s);
    return;
  }
  gint64 len = size > 0 ? end - start + 1 : 0;
  GInputStream* body = tf_pread_stream_new(fd, start, len);
  if (partial) {
    std::string cr = "bytes " + std::to_string(start) + "-" + std::to_string(start + len - 1) +
                     "/" + std::to_string(size);
    soup_message_headers_append(h, "Content-Range", cr.c_str());
  }
  std::string mime = app_mime(file);
  soup_message_headers_append(h, "Content-Type", mime.c_str());
  WebKitURISchemeResponse* r = webkit_uri_scheme_response_new(body, len);
  webkit_uri_scheme_response_set_status(r, partial ? 206 : 200, nullptr);
  webkit_uri_scheme_response_set_content_type(r, mime.c_str());
  webkit_uri_scheme_response_set_http_headers(r, h);  // takes ownership
  webkit_uri_scheme_request_finish_with_response(req, r);
  g_object_unref(r);
  g_object_unref(body);
}

// --- tiny.files (#128): app://localhost/__tiny/files/<op> ------------------
// The transport of the page's File System API: runtime/tiny-files.js is the
// client, native/tiny_files.h the ops and the grant table (shared with
// macOS), TODO-file-handles.md the spec. app_scheme_cb has already checked
// that the request comes from the app's own pages. Every op carries a grant
// token in X-Tiny-Files (checked in tf::handle against the window it
// belongs to). A request without that header is refused BEFORE its body is
// read: webkit_uri_scheme_request_get_http_body() segfaults on a Blob body
// (WebKitGTK 2.52, TODO-file-handles.md), and our client never sends one.
// url reads (u/<token>/<name>) carry their own read-only token instead,
// since a media element can't send headers (and on Linux they arrive over
// the loopback media server, see media_srv_cb). Responses are never
// documents. Disk work runs on a GThreadPool; WebKit is answered on main.
//
// get_http_body is WebKitGTK 2.40+, but 22.04 GA shipped 2.36: linking it
// directly would make the launcher refuse to LOAD there. So it is looked
// up at run time; without it, ops that carry a body answer ENOTSUP.
typedef GInputStream* (*GetHttpBodyFn)(WebKitURISchemeRequest*);
static GetHttpBodyFn files_get_body_fn() {
  static GetHttpBodyFn fn =
      (GetHttpBodyFn)dlsym(RTLD_DEFAULT, "webkit_uri_scheme_request_get_http_body");
  return fn;
}

// A GInputStream over [pos, pos+left) of a held fd, read with pread: the
// fd's own offset is never touched, so streams on one open file (a sync
// handle the page is also writing through) can't disturb each other.
typedef struct { GInputStream parent; } TfPreadStream;
typedef struct { GInputStreamClass parent; } TfPreadStreamClass;
struct TfPreadState { tf::FdP fd; long long pos = 0, left = 0; };
static GType tf_pread_stream_get_type();
G_DEFINE_TYPE(TfPreadStream, tf_pread_stream, G_TYPE_INPUT_STREAM)
static TfPreadState* tf_pread_state(gpointer s) {
  return (TfPreadState*)g_object_get_data(G_OBJECT(s), "tf-state");
}
static gssize tf_pread_read(GInputStream* s, void* buf, gsize count, GCancellable*, GError** err) {
  TfPreadState* st = tf_pread_state(s);
  if (!st || st->left <= 0 || !count) return 0;
  size_t want = (size_t)std::min<long long>((long long)count, st->left);
  ssize_t n;
  do n = pread(st->fd->fd, buf, want, (off_t)st->pos); while (n < 0 && errno == EINTR);
  if (n < 0) {
    g_set_error(err, G_IO_ERROR, g_io_error_from_errno(errno), "%s", strerror(errno));
    return -1;
  }
  st->pos += n;
  st->left = n == 0 ? 0 : st->left - n; // a file that shrank ends early
  return n;
}
static gboolean tf_pread_close(GInputStream*, GCancellable*, GError**) { return TRUE; }
static void tf_pread_stream_class_init(TfPreadStreamClass* k) {
  G_INPUT_STREAM_CLASS(k)->read_fn = tf_pread_read;
  G_INPUT_STREAM_CLASS(k)->close_fn = tf_pread_close;
}
static void tf_pread_stream_init(TfPreadStream*) {}
static GInputStream* tf_pread_stream_new(tf::FdP fd, long long at, long long len) {
  GInputStream* s = (GInputStream*)g_object_new(tf_pread_stream_get_type(), nullptr);
  TfPreadState* st = new TfPreadState{fd, at, len};
  g_object_set_data_full(G_OBJECT(s), "tf-state", st,
                         [](gpointer p) { delete (TfPreadState*)p; });
  return s;
}

static void files_safe_headers(SoupMessageHeaders* h) {
  soup_message_headers_replace(h, "Cache-Control", "no-store");
  soup_message_headers_replace(h, "X-Content-Type-Options", "nosniff");
  soup_message_headers_replace(h, "Content-Security-Policy", "sandbox");
}

// Answer with [at, at+len) of an open file: status 200 + X-Size/X-Mtime
// (an op read), or (range != nullptr: a url read) the Range rules media
// elements expect.
static void files_send_fd(WebKitURISchemeRequest* req, tf::FdP fd, long long at, long long len,
                          long long size, double mtime, const std::string& mime,
                          const std::string* range) {
  SoupMessageHeaders* h = soup_message_headers_new(SOUP_MESSAGE_HEADERS_RESPONSE);
  files_safe_headers(h);
  int code = 200;
  if (range) {
    ByteRange br = parse_range(*range, size);
    soup_message_headers_append(h, "Accept-Ranges", "bytes");
    if (br.unsatisfiable) {
      std::string cr = "bytes */" + std::to_string(size);
      soup_message_headers_append(h, "Content-Range", cr.c_str());
      GInputStream* s = g_memory_input_stream_new();
      WebKitURISchemeResponse* r = webkit_uri_scheme_response_new(s, 0);
      webkit_uri_scheme_response_set_status(r, 416, nullptr);
      webkit_uri_scheme_response_set_http_headers(r, h);
      webkit_uri_scheme_request_finish_with_response(req, r);
      g_object_unref(r);
      g_object_unref(s);
      return;
    }
    at = br.start;
    len = size > 0 ? br.end - br.start + 1 : 0;
    if (br.partial) {
      code = 206;
      std::string cr = "bytes " + std::to_string(br.start) + "-" + std::to_string(br.end) + "/" +
                       std::to_string(size);
      soup_message_headers_append(h, "Content-Range", cr.c_str());
    }
  } else {
    soup_message_headers_append(h, "X-Size", std::to_string(size).c_str());
    soup_message_headers_append(h, "X-Mtime", std::to_string((long long)mtime).c_str());
  }
  soup_message_headers_append(h, "Content-Type", mime.c_str());
  GInputStream* s = tf_pread_stream_new(fd, at, len);
  WebKitURISchemeResponse* r = webkit_uri_scheme_response_new(s, (gint64)len);
  webkit_uri_scheme_response_set_status(r, code, nullptr);
  webkit_uri_scheme_response_set_content_type(r, mime.c_str());
  webkit_uri_scheme_response_set_http_headers(r, h);  // takes ownership
  webkit_uri_scheme_request_finish_with_response(req, r);
  g_object_unref(r);
  g_object_unref(s);
}

static void files_send_json(WebKitURISchemeRequest* req, const std::string& j) {
  GBytes* b = g_bytes_new(j.data(), j.size());
  GInputStream* s = g_memory_input_stream_new_from_bytes(b);
  g_bytes_unref(b);
  WebKitURISchemeResponse* r = webkit_uri_scheme_response_new(s, (gint64)j.size());
  webkit_uri_scheme_response_set_status(r, 200, nullptr);
  webkit_uri_scheme_response_set_content_type(r, "application/json");
  SoupMessageHeaders* h = soup_message_headers_new(SOUP_MESSAGE_HEADERS_RESPONSE);
  files_safe_headers(h);
  soup_message_headers_append(h, "Content-Type", "application/json");
  webkit_uri_scheme_response_set_http_headers(r, h);
  webkit_uri_scheme_request_finish_with_response(req, r);
  g_object_unref(r);
  g_object_unref(s);
}

static std::string files_winid_strict(WebKitWebView* wv);  // after g_secwins
static std::string files_watch_op(const tf::Req& r);        // the inotify watcher, below

struct FilesJob {
  WebKitURISchemeRequest* req = nullptr;  // ref'd; finished on the main thread
  GInputStream* body_in = nullptr;        // ref'd, drained on the pool
  tf::Req r;
  tf::Resp out;
  std::string utok, name, range;          // a url read
  bool url = false, nobody = false;
  int err = 0;
  struct stat st {};
};
static gboolean files_finish(gpointer a) {
  FilesJob* j = (FilesJob*)a;
  if (j->url) {
    if (j->err) app_finish_status(j->req, j->err == EACCES ? 403 : 404,
                                  "tiny.files: no such file, or the url's access ended");
    else files_send_fd(j->req, j->out.fd, 0, j->st.st_size, j->st.st_size, 0, app_mime(j->name), &j->range);
  } else if (j->out.fd) {
    files_send_fd(j->req, j->out.fd, j->out.at, j->out.len, j->out.size, j->out.mtime,
                  "application/octet-stream", nullptr);
  } else {
    files_send_json(j->req, j->out.json);
  }
  g_object_unref(j->req);
  delete j;
  return G_SOURCE_REMOVE;
}
static void files_pool_fn(gpointer a, gpointer) {
  FilesJob* j = (FilesJob*)a;
  if (j->url) {
    std::string real_name;
    j->err = tf::url_open(j->r.win, j->utok, j->out.fd, &j->st, &real_name);
    if (!j->err && !real_name.empty()) j->name = real_name;
  } else {
    bool too_big = false;
    if (j->body_in) {  // drain the request body (a GInputStream over WebKit's form data)
      constexpr size_t kMaxFilesBody = 64 * 1024 * 1024;
      std::vector<char> buf(256 * 1024);
      for (;;) {
        gssize n = g_input_stream_read(j->body_in, buf.data(), buf.size(), nullptr, nullptr);
        if (n <= 0) break;
        if (j->r.body.size() + (size_t)n > kMaxFilesBody) { too_big = true; break; }
        j->r.body.append(buf.data(), (size_t)n);
      }
      g_input_stream_close(j->body_in, nullptr, nullptr);
      g_object_unref(j->body_in);
      j->body_in = nullptr;
    }
    if (too_big) j->out.json = "{\"err\":\"EFBIG\"}";
    else if (j->nobody) j->out.json = "{\"err\":\"ENOTSUP\"}";
    else if (j->r.op == "watch" || j->r.op == "unwatch") j->out.json = files_watch_op(j->r);
    else tf::handle(j->r, j->out);
  }
  g_idle_add_full(G_PRIORITY_HIGH_IDLE, files_finish, a, nullptr);
}
static void files_push(FilesJob* j) {
  static GThreadPool* pool = g_thread_pool_new(files_pool_fn, nullptr, 4, FALSE, nullptr);
  g_thread_pool_push(pool, j, nullptr);
}

static void files_serve(WebKitURISchemeRequest* req, const std::string& uri,
                        const std::string& path, const std::string& range,
                        const std::string& accept) {
  if (contains_ci(accept, "text/html")) {
    app_finish_status(req, 403, "tiny.files: not loadable as a page");
    return;
  }
  // Worker requests come through the same webview's handler; a request we
  // can't tie to one of our windows gets nothing (never "main" by default).
  std::string win = files_winid_strict(webkit_uri_scheme_request_get_web_view(req));
  if (win.empty()) {
    app_finish_status(req, 403, "tiny.files: no window");
    return;
  }
  std::string rest = path.substr(strlen("/__tiny/files/"));
  FilesJob* j = new FilesJob();
  j->r.win = win;
  if (rest.rfind("u/", 0) == 0) {
    size_t sl = rest.find('/', 2);
    j->url = true;
    j->utok = rest.substr(2, sl == std::string::npos ? std::string::npos : sl - 2);
    j->name = sl == std::string::npos ? "" : rest.substr(rest.rfind('/') + 1);
    j->range = range;
    j->req = (WebKitURISchemeRequest*)g_object_ref(req);
    files_push(j);
    return;
  }
  std::string tok;
#if WEBKIT_CHECK_VERSION(2, 36, 0)
  if (SoupMessageHeaders* rh = webkit_uri_scheme_request_get_http_headers(req))
    if (const char* v = soup_message_headers_get_one(rh, "X-Tiny-Files")) tok = v;
  if (const char* m = webkit_uri_scheme_request_get_http_method(req)) j->r.method = m;
#endif
  if (tok.empty()) {
    delete j;
    app_finish_status(req, 403, "tiny.files: no grant token");
    return;
  }
  if (j->r.method.empty()) j->r.method = "GET";
  j->r.token = tok;
  j->r.op = rest;
  if (GUri* u = g_uri_parse(uri.c_str(), G_URI_FLAGS_ENCODED_QUERY, nullptr)) {
    if (const char* qs = g_uri_get_query(u)) {
      if (GHashTable* t = g_uri_parse_params(qs, -1, "&", G_URI_PARAMS_NONE, nullptr)) {
        GHashTableIter it;
        gpointer k, v;
        g_hash_table_iter_init(&it, t);
        while (g_hash_table_iter_next(&it, &k, &v)) j->r.q[(const char*)k] = (const char*)v;
        g_hash_table_unref(t);
      }
    }
    g_uri_unref(u);
  }
  if (j->r.method != "GET" && j->r.op != "appdir") {  // appdir: no grant yet, no body
    // Only now is the body asked for, and only for a live grant of this
    // window: a Blob body crashes get_http_body, so a guessed or stale
    // token must never get that far.
    if (!tf::grant_for(j->r)) {
      delete j;
      files_send_json(req, "{\"err\":\"EREVOKED\"}");
      return;
    }
    if (GetHttpBodyFn fn = files_get_body_fn()) j->body_in = fn(req);  // transfer full, or NULL
    else if (j->r.op == "write") j->nobody = true;
    j->r.has_body = j->body_in != nullptr;
  }
  j->req = (WebKitURISchemeRequest*)g_object_ref(req);
  files_push(j);
}

// /__tiny/files.js: the client as an ES module, for Workers
//   import { files } from '/__tiny/files.js'
static void files_module(WebKitURISchemeRequest* req) {
  std::string js = std::string(TINY_FILES_JS) +
      "\nconst files = __tinyFilesMake(null);\nexport { files };\nexport default files;\n";
  GBytes* b = g_bytes_new(js.data(), js.size());
  GInputStream* s = g_memory_input_stream_new_from_bytes(b);
  g_bytes_unref(b);
  WebKitURISchemeResponse* r = webkit_uri_scheme_response_new(s, (gint64)js.size());
  webkit_uri_scheme_response_set_status(r, 200, nullptr);
  webkit_uri_scheme_response_set_content_type(r, "text/javascript; charset=utf-8");
  SoupMessageHeaders* h = soup_message_headers_new(SOUP_MESSAGE_HEADERS_RESPONSE);
  soup_message_headers_append(h, "Cache-Control", "no-cache");
  soup_message_headers_append(h, "Content-Type", "text/javascript; charset=utf-8");
  webkit_uri_scheme_response_set_http_headers(r, h);
  webkit_uri_scheme_request_finish_with_response(req, r);
  g_object_unref(r);
  g_object_unref(s);
}

// --- tiny.files watching: FileSystemObserver on inotify -------------------
// observe() → op "watch": the grant is checked (tf::watch_target), then
// inotify watches on the real path push change records into the window's
// page (window.__tinyFilesWatch, set up by tiny-files.js). inotify is not
// recursive: a recursive watch adds one per directory, and more as
// directories appear inside it. A file is watched through its folder.
// One inotify fd for the app, read on the main loop; records are batched
// for 50 ms (renames pair MOVED_FROM/MOVED_TO by cookie inside a batch → one
// `moved`; an unpaired half is `disappeared`/`appeared`; repeated
// `modified`s fold). IN_Q_OVERFLOW → `unknown`; the root going away →
// `errored`. A watch belongs to its window and stops with its grants
// (navigation, close) or on unobserve.
struct TinyWatch {
  std::string id, win, root, file;  // root: watched dir; file: name in it, or ""
  bool recursive = false;
  std::map<int, std::string> wds;   // inotify wd -> dir relative to root ("" = root)
  std::string recs;                 // the batch waiting to go
  std::set<std::string> batchSeen;  // "type\npath" already in the batch
  struct Half { std::string rel; bool dir; };
  std::map<uint32_t, Half> moves;   // MOVED_FROM waiting for its MOVED_TO, by cookie
};
static std::mutex g_watch_mx;
static std::map<std::string, TinyWatch*> g_watches;
static std::multimap<int, TinyWatch*> g_watch_wd_all;
static int g_inotify = -1;
static guint g_watch_flush = 0;

static std::string watch_path_json(const std::string& rel) {
  std::string out = "[";
  size_t i = 0;
  bool first = true;
  while (i < rel.size()) {
    size_t j = rel.find('/', i);
    if (j == std::string::npos) j = rel.size();
    if (j > i) { out += (first ? "" : ",") + tf::jstr(rel.substr(i, j - i)); first = false; }
    i = j + 1;
  }
  return out + "]";
}
static const uint32_t kWatchMask = IN_CREATE | IN_DELETE | IN_MODIFY | IN_CLOSE_WRITE | IN_ATTRIB |
                                   IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF |
                                   IN_ONLYDIR | IN_EXCL_UNLINK;
// with g_watch_mx held; takes ownership of dirfd (opened with O_DIRECTORY|O_NOFOLLOW)
static void watch_add_dir_fd(TinyWatch* w, int dirfd, const std::string& rel, int depth) {
  if (dirfd < 0) return;
  std::string fdpath = "/proc/self/fd/" + std::to_string(dirfd);
  int wd = inotify_add_watch(g_inotify, fdpath.c_str(), kWatchMask);
  if (wd < 0) { close(dirfd); return; }
  // already watched (a folder moved inside the tree: same inode, same wd):
  // its path changes, its entry doesn't
  if (!w->wds.count(wd)) g_watch_wd_all.insert({wd, w});
  w->wds[wd] = rel;
  if (!w->recursive || depth >= 64) { close(dirfd); return; }
  int dupfd = fcntl(dirfd, F_DUPFD_CLOEXEC, 0);
  if (dupfd < 0) { close(dirfd); return; }
  DIR* d = fdopendir(dupfd);
  if (!d) { close(dupfd); close(dirfd); return; }
  std::vector<std::string> subs;
  while (struct dirent* de = readdir(d)) {
    if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
    struct stat st;
    if (fstatat(dirfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode))
      subs.push_back(de->d_name);
  }
  closedir(d);
  for (auto& s : subs) {
    int subfd = openat(dirfd, s.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (subfd >= 0) watch_add_dir_fd(w, subfd, rel.empty() ? s : rel + "/" + s, depth + 1);
  }
  close(dirfd);
}

static void watch_add_dir(TinyWatch* w, const std::string& abs, const std::string& rel, int depth) {
  int fd = -1;
  if (rel.empty()) {
    fd = open(abs.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  } else {
    fd = open(w->root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    size_t i = 0;
    while (fd >= 0 && i < rel.size()) {
      size_t j = rel.find('/', i);
      if (j == std::string::npos) j = rel.size();
      std::string seg = rel.substr(i, j - i);
      i = j + 1;
      if (seg.empty() || seg == "." || seg == "..") { close(fd); fd = -1; break; }
      int next = openat(fd, seg.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      close(fd);
      fd = next;
    }
  }
  if (fd >= 0) watch_add_dir_fd(w, fd, rel, depth);
}
// with g_watch_mx held
static void watch_drop_wds(TinyWatch* w) {
  for (auto& kv : w->wds) {
    bool shared = false;
    auto range = g_watch_wd_all.equal_range(kv.first);
    for (auto it = range.first; it != range.second;) {
      if (it->second == w) it = g_watch_wd_all.erase(it);
      else { shared = true; ++it; }
    }
    // inotify hands the same wd to every watch on one inode: remove it only
    // when no other watch still uses it
    if (!shared) inotify_rm_watch(g_inotify, kv.first);
  }
  w->wds.clear();
}
static void watch_add_rec(TinyWatch* w, const std::string& type, const std::string& rel, bool dir,
                          const std::string* from) {
  std::string key = type + "\n" + rel;
  if (type == "modified" && (w->batchSeen.count(key) || w->batchSeen.count("appeared\n" + rel))) return;
  w->batchSeen.insert(key);
  w->recs += w->recs.empty() ? "" : ",";
  w->recs += "{\"type\":\"" + type + "\",\"path\":" + watch_path_json(rel) + ",\"kind\":\"" +
             (dir ? "directory" : "file") + "\"" +
             (from ? ",\"from\":" + watch_path_json(*from) : std::string()) + "}";
}
static bool watch_is_swap(const std::string& rel) {
  return rel.size() > 7 && rel.compare(rel.size() - 7, 7, ".crswap") == 0;
}
static gboolean watch_flush_cb(gpointer) {
  g_watch_flush = 0;
  std::vector<std::pair<std::string, std::string>> out;  // win, js
  {
    std::lock_guard<std::mutex> lk(g_watch_mx);
    for (auto& kv : g_watches) {
      TinyWatch* w = kv.second;
      for (auto& m : w->moves) {  // renamed out of the watched tree
        if (watch_is_swap(m.second.rel)) continue;
        if (w->file.empty()) watch_add_rec(w, "disappeared", m.second.rel, m.second.dir, nullptr);
        else if (m.second.rel == w->file) watch_add_rec(w, "disappeared", "", m.second.dir, nullptr);
      }
      w->moves.clear();
      w->batchSeen.clear();
      if (w->recs.empty()) continue;
      out.push_back({w->win, "if(location.origin==='app://localhost'&&window.__tinyFilesWatch)window.__tinyFilesWatch(" +
                                 tf::jstr(w->id) + ",[" + w->recs + "])"});
      w->recs.clear();
    }
  }
  for (auto& o : out) eval_in(o.first, o.second);
  return G_SOURCE_REMOVE;
}
static gboolean watch_read_cb(gint fd, GIOCondition, gpointer) {
  alignas(struct inotify_event) char buf[64 * 1024];
  ssize_t n = read(fd, buf, sizeof buf);
  if (n <= 0) return G_SOURCE_CONTINUE;
  std::lock_guard<std::mutex> lk(g_watch_mx);
  for (char* p = buf; p < buf + n;) {
    struct inotify_event* ev = (struct inotify_event*)p;
    p += sizeof(struct inotify_event) + ev->len;
    if (ev->mask & IN_Q_OVERFLOW) {
      for (auto& kv : g_watches) watch_add_rec(kv.second, "unknown", "", true, nullptr);
      continue;
    }
    auto range = g_watch_wd_all.equal_range(ev->wd);
    std::vector<TinyWatch*> ws;
    for (auto it = range.first; it != range.second; ++it) ws.push_back(it->second);
    for (TinyWatch* w : ws) {
      auto wi = w->wds.find(ev->wd);
      if (wi == w->wds.end()) continue;
      const std::string dirRel = wi->second;
      if (ev->mask & (IN_DELETE_SELF | IN_MOVE_SELF)) {
        if (dirRel.empty()) watch_add_rec(w, "errored", "", true, nullptr);
        continue;
      }
      if (ev->mask & IN_IGNORED) { w->wds.erase(wi); continue; }
      if (!ev->len) continue;
      std::string name = ev->name;
      std::string rel = dirRel.empty() ? name : dirRel + "/" + name;
      bool dir = ev->mask & IN_ISDIR;
      const std::string raw = rel;  // relative to the watched folder
      // a file watch: only that name, reported as the root
      bool ours = w->file.empty() || rel == w->file;
      if (!w->file.empty() && ours) rel.clear();
      if (ev->mask & IN_MOVED_FROM) {  // paired with its MOVED_TO, or flushed as gone
        w->moves[ev->cookie] = {raw, dir};
        continue;
      }
      if (ev->mask & IN_MOVED_TO) {
        auto mi = w->moves.find(ev->cookie);
        bool paired = mi != w->moves.end();
        std::string from = paired ? mi->second.rel : "";
        if (paired) w->moves.erase(mi);
        bool fromOurs = paired && (w->file.empty() || from == w->file);
        if (!ours) {  // a file watch: its file renamed away
          if (fromOurs) watch_add_rec(w, "disappeared", "", dir, nullptr);
          continue;
        }
        if (watch_is_swap(raw)) continue;
        // a swap file (ours, or an editor's temp) replacing the file: a rewrite
        if (paired && (watch_is_swap(from) || !w->file.empty())) watch_add_rec(w, "modified", rel, dir, nullptr);
        else if (fromOurs) watch_add_rec(w, "moved", rel, dir, &from);
        else watch_add_rec(w, "appeared", rel, dir, nullptr);
        if (dir && w->recursive)
          watch_add_dir(w, w->root + "/" + rel, rel, (int)std::count(rel.begin(), rel.end(), '/') + 1);
        continue;
      }
      if (!ours || watch_is_swap(rel)) continue;
      if (ev->mask & IN_CREATE) {
        watch_add_rec(w, "appeared", rel, dir, nullptr);
        if (dir && w->recursive) {
          watch_add_dir(w, w->root + "/" + rel, rel, (int)std::count(rel.begin(), rel.end(), '/') + 1);
        }
      } else if (ev->mask & IN_DELETE) {
        watch_add_rec(w, "disappeared", rel, dir, nullptr);
      } else if (ev->mask & (IN_MODIFY | IN_CLOSE_WRITE | IN_ATTRIB)) {
        if (!dir) watch_add_rec(w, "modified", rel, dir, nullptr);
      }
    }
  }
  if (!g_watch_flush) g_watch_flush = g_timeout_add(50, watch_flush_cb, nullptr);
  return G_SOURCE_CONTINUE;
}
static void files_unwatch_win(const std::string& win) {
  std::lock_guard<std::mutex> lk(g_watch_mx);
  for (auto it = g_watches.begin(); it != g_watches.end();) {
    if (it->second->win == win) { watch_drop_wds(it->second); delete it->second; it = g_watches.erase(it); }
    else ++it;
  }
}
// ops "watch" (p, recursive) → {w} and "unwatch" (w) → {}. Runs on the pool;
// inotify_add_watch is synchronous, so a change right after observe()
// resolves is already seen.
static std::string files_watch_op(const tf::Req& r) {
  if (r.op == "unwatch") {
    std::lock_guard<std::mutex> lk(g_watch_mx);
    auto it = g_watches.find(tf::qs(r, "w"));
    if (it != g_watches.end() && it->second->win == r.win) {
      watch_drop_wds(it->second);
      delete it->second;
      g_watches.erase(it);
    }
    return "{}";
  }
  std::string abs;
  bool isdir = false;
  int e = tf::watch_target(r, abs, isdir);
  if (e) return e < 0 ? "{\"err\":\"EREVOKED\"}" : tf::jerr(e);
  std::lock_guard<std::mutex> lk(g_watch_mx);
  if (g_inotify < 0) {
    g_inotify = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (g_inotify < 0) return tf::jerr(errno);
    // the main loop reads it; g_unix_fd_add is thread-safe (default context)
    g_unix_fd_add(g_inotify, G_IO_IN, watch_read_cb, nullptr);
  }
  TinyWatch* w = new TinyWatch;
  w->win = r.win;
  w->recursive = tf::qs(r, "recursive") == "1";
  if (isdir) w->root = abs;
  else {
    w->root = abs.substr(0, abs.rfind('/'));
    w->file = abs.substr(abs.rfind('/') + 1);
    w->recursive = false;
  }
  if (w->root.empty()) w->root = "/";
  watch_add_dir(w, w->root, "", 0);
  if (w->wds.empty()) {
    int err = errno;
    delete w;
    return tf::jerr(err ? err : EINVAL);
  }
  w->id = tf::rand_hex(8);
  g_watches[w->id] = w;
  return "{\"w\":" + tf::jstr(w->id) + "}";
}

static void app_scheme_cb(WebKitURISchemeRequest* req, gpointer) {
  std::string who, ref, accept, range;
#if WEBKIT_CHECK_VERSION(2, 36, 0)
  if (SoupMessageHeaders* rh = webkit_uri_scheme_request_get_http_headers(req)) {
    if (const char* o = soup_message_headers_get_one(rh, "Origin")) who = o;
    if (const char* rf = soup_message_headers_get_one(rh, "Referer")) ref = rf;
    if (const char* a = soup_message_headers_get_one(rh, "Accept")) accept = a;
    if (const char* g = soup_message_headers_get_one(rh, "Range")) range = g;
  }
#endif
  if (who.empty() && !ref.empty()) who = origin_from_uri(ref.c_str());
  if (who.empty()) {
    WebKitWebView* wv = webkit_uri_scheme_request_get_web_view(req);
    who = origin_from_uri(wv ? webkit_web_view_get_uri(wv) : nullptr);
  }
  const char* uri = webkit_uri_scheme_request_get_uri(req);
  std::string host;
  if (GUri* u = uri ? g_uri_parse(uri, G_URI_FLAGS_NONE, nullptr) : nullptr) {
    if (const char* hh = g_uri_get_host(u)) host = hh;
    g_uri_unref(u);
  }
  for (auto& c : host) c = (char)g_ascii_tolower(c);
  if (host != "localhost" || who != TINY_APP_ORIGIN) {
    fprintf(stderr, "tinyjs: app:// refused %s for %s (not the app's own pages)\n",
            uri ? uri : "", who.c_str());
    app_finish_status(req, 403, "app://: not the app's own pages");
    return;
  }
  // The path as sent (percent-encoded); an escaped NUL or '/' inside a
  // segment makes g_uri_unescape_string fail, which is a 400.
  const char* raw = webkit_uri_scheme_request_get_path(req);
  char* dec = g_uri_unescape_string(raw && *raw ? raw : "/", "/");
  if (!dec) {
    app_finish_status(req, 400, "bad path");
    return;
  }
  std::string path = dec;
  g_free(dec);
  if (path.rfind("/__tiny/files/", 0) == 0) {
    files_serve(req, uri ? uri : "", path, range, accept);
    return;
  }
  if (path == "/__tiny/files.js") {
    files_module(req);
    return;
  }
  bool tiny_file = path.rfind("/__tiny/file/", 0) == 0;
  if (tiny_file && contains_ci(accept, "text/html")) {
    app_finish_status(req, 403, "tiny.fileURL: not loadable as a page");
    return;
  }
  struct stat st;
  std::string f = app_lookup(path, &st, true);
  if (f.empty()) {
    app_finish_status(req, 404, tiny_file ? "tiny.fileURL: no such file" : "Not found");
    return;
  }
  app_stream(req, f, st.st_size, range, tiny_file);
}

// ------------------------------------------ app:// media over loopback ---
// WebKitGTK's GStreamer player only loads http(s) and blob: URLs through
// WebKit's loader. Any other scheme fails with MEDIA_ERR_SRC_NOT_SUPPORTED
// before a request is made (WebKitGTK 2.52, measured 2026-11-30), so
// <video>/<audio> can't play from app:// at all. With pageOrigin "app" this
// server serves the same files at http://127.0.0.1:<port>/<secret>/<path>,
// and tiny.js points the app page's media elements there
// (TODO-page-origin.md, "Linux media"). Rules:
//  - the secret (128 random bits) is the gate. Only app://localhost top
//    documents are told it (make_ucm); remote pages and iframes never are;
//  - Host must be our own 127.0.0.1:<port> (DNS rebinding); an Origin
//    header must be app://localhost (crossorigin media, for Web Audio); a
//    document load (Accept: text/html) is refused;
//  - only what a media element plays: audio/*, video/*, application/ogg
//    (not octet-stream). Never anything a browser would render or run;
//  - GET/HEAD, one byte range, streamed from the file in chunks (no copy of
//    the whole file, no mmap a truncated file could SIGBUS);
//    ACAO app://localhost, nosniff, CSP sandbox.
// (g_media_srv / _host / _secret / _base are declared above make_ucm.)

static void media_srv_status(SoupServerMessage* msg, guint code, const char* text) {
  soup_server_message_set_status(msg, code, nullptr);
  soup_server_message_set_response(msg, "text/plain; charset=utf-8", SOUP_MEMORY_COPY,
                                   text, strlen(text));
}

static bool media_playable_mime(const std::string& m) {
  return m.rfind("audio/", 0) == 0 || m.rfind("video/", 0) == 0 ||
         m == "application/ogg";
}

// One response body, fed to libsoup a chunk at a time as each is written.
static int g_media_active_sends = 0;
struct MediaSend {
  int fd = -1;
  gint64 pos = 0, left = 0;
  bool done = false;
};

static void media_send_next(SoupServerMessage* msg, gpointer data) {
  MediaSend* s = (MediaSend*)data;
  if (s->done) return;
  SoupMessageBody* body = soup_server_message_get_response_body(msg);
  if (s->left > 0) {
    gsize want = (gsize)std::min<gint64>(s->left, 256 * 1024);
    char* buf = (char*)g_malloc(want);
    ssize_t got = pread(s->fd, buf, want, (off_t)s->pos);
    if (got > 0) {
      soup_message_body_append_take(body, (guchar*)buf, (gsize)got);
      s->pos += got;
      s->left -= got;
    } else {
      g_free(buf);
      s->left = 0;  // file shrank under us: end early (libsoup drops the connection)
    }
  }
  if (s->left <= 0) {
    s->done = true;
    soup_message_body_complete(body);
  }
}

static void media_srv_cb(SoupServer*, SoupServerMessage* msg, const char*, GHashTable*,
                         gpointer) {
  const char* method = soup_server_message_get_method(msg);
  bool head = !strcmp(method, "HEAD");
  if (!head && strcmp(method, "GET") != 0) {
    media_srv_status(msg, 405, "GET only");
    return;
  }
  SoupMessageHeaders* rq = soup_server_message_get_request_headers(msg);
  const char* host = soup_message_headers_get_one(rq, "Host");
  const char* origin = soup_message_headers_get_one(rq, "Origin");
  const char* accept = soup_message_headers_get_one(rq, "Accept");
  const char* range = soup_message_headers_get_one(rq, "Range");
  GUri* uri = soup_server_message_get_uri(msg);
  std::string raw = uri && g_uri_get_path(uri) ? g_uri_get_path(uri) : "";
  // The secret, compared without an early exit.
  std::string pre = "/" + g_media_secret + "/";
  unsigned diff = raw.size() > pre.size() ? 0u : 1u;
  for (size_t i = 0; i < pre.size(); i++)
    diff |= (unsigned)(unsigned char)(i < raw.size() ? raw[i] : 0) ^ (unsigned char)pre[i];
  const char* why = nullptr;
  if (!host || g_media_host != host) why = "wrong Host";
  else if (diff) why = "wrong secret";
  else if (origin && strcmp(origin, TINY_APP_ORIGIN) != 0) why = "foreign Origin";
  else if (accept && contains_ci(accept, "text/html")) why = "document load";
  if (why) {
    fprintf(stderr, "tinyjs: app:// media server refused a request (%s%s%s)\n", why,
            origin ? ", Origin " : "", origin ? origin : "");
    media_srv_status(msg, 403, "forbidden");
    return;
  }
  // The rest of the path, percent-encoded as sent, then decoded as app://
  // decodes it (a '/' or NUL escaped inside a segment is a 400).
  char* dec = g_uri_unescape_string(raw.c_str() + pre.size() - 1, "/");
  if (!dec) {
    media_srv_status(msg, 400, "bad path");
    return;
  }
  std::string path = dec;
  g_free(dec);
  if (path.rfind("/__tiny/file/", 0) == 0) {
    media_srv_status(msg, 403, "forbidden");
    return;
  }
  struct stat st;
  // tiny.files url() (handle.url() as a media src): /__tiny/files/u/<utok>/<name>.
  // The url token (128 bits, read-only, one file, revoked with its grant)
  // names its window; the secret above already limits this to app pages.
  int held = -1;
  std::string f;
  if (path.rfind("/__tiny/files/u/", 0) == 0) {
    std::string rest = path.substr(16);
    size_t sl = rest.find('/');
    std::string utok = rest.substr(0, sl);
    tf::FdP fd;
    std::string real_name;
    std::string win = tf::url_win(utok);
    if (win.empty() || tf::url_open(win, utok, fd, &st, &real_name) != 0) {
      media_srv_status(msg, 404, "Not found");
      return;
    }
    held = fcntl(fd->fd, F_DUPFD_CLOEXEC, 0);
    if (held < 0) {
      media_srv_status(msg, 503, "too many open files");
      return;
    }
    f = real_name;
  } else {
    f = app_lookup(path, &st, false);
  }
  if (f.empty() && held < 0) {
    media_srv_status(msg, 404, "Not found");
    return;
  }
  std::string mime = app_mime(f);
  if (!media_playable_mime(mime)) {
    fprintf(stderr, "tinyjs: app:// media server refused %s (%s is not a media type)\n",
            path.c_str(), mime.c_str());
    if (held >= 0) close(held);
    media_srv_status(msg, 403, "not a media type");
    return;
  }
  if (g_media_active_sends >= 64) {
    if (held >= 0) close(held);
    media_srv_status(msg, 503, "too many streams");
    return;
  }
  int fd = held >= 0 ? held : open(f.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    if (fd >= 0) close(fd);
    media_srv_status(msg, 404, "Not found");
    return;
  }
  gint64 size = st.st_size;
  ByteRange br = parse_range(range ? range : "", size);
  SoupMessageHeaders* rs = soup_server_message_get_response_headers(msg);
  soup_message_headers_replace(rs, "Access-Control-Allow-Origin", TINY_APP_ORIGIN);
  soup_message_headers_replace(rs, "Vary", "Origin");
  soup_message_headers_replace(rs, "Accept-Ranges", "bytes");
  soup_message_headers_replace(rs, "Cache-Control", "no-cache");
  soup_message_headers_replace(rs, "X-Content-Type-Options", "nosniff");
  soup_message_headers_replace(rs, "Content-Security-Policy", "sandbox");
  if (br.unsatisfiable) {
    close(fd);
    std::string cr = "bytes */" + std::to_string(size);
    soup_message_headers_replace(rs, "Content-Range", cr.c_str());
    media_srv_status(msg, 416, "range not satisfiable");
    return;
  }
  gint64 len = size > 0 ? br.end - br.start + 1 : 0;
  if (br.partial) {
    std::string cr = "bytes " + std::to_string(br.start) + "-" + std::to_string(br.end) +
                     "/" + std::to_string(size);
    soup_message_headers_replace(rs, "Content-Range", cr.c_str());
  }
  soup_message_headers_set_content_type(rs, mime.c_str(), nullptr);
  soup_message_headers_set_encoding(rs, SOUP_ENCODING_CONTENT_LENGTH);
  soup_message_headers_set_content_length(rs, len);
  soup_server_message_set_status(msg, br.partial ? 206 : 200, nullptr);
  SoupMessageBody* body = soup_server_message_get_response_body(msg);
  soup_message_body_set_accumulate(body, FALSE);
  if (head || len == 0) {
    close(fd);
    soup_message_body_complete(body);
    return;
  }
  MediaSend* s = new MediaSend;
  s->fd = fd;
  s->pos = br.start;
  s->left = len;
  g_media_active_sends++;
  g_signal_connect(msg, "wrote-chunk", G_CALLBACK(media_send_next), s);
  g_signal_connect(msg, "finished", G_CALLBACK(+[](SoupServerMessage*, gpointer d) {
    MediaSend* s = (MediaSend*)d;
    close(s->fd);
    delete s;
    if (g_media_active_sends > 0) g_media_active_sends--;
  }), s);
  media_send_next(msg, s);
}

// Starts the server; on any failure media stays broken as before (logged).
static void media_srv_start() {
  unsigned char rnd[16];
  if (getrandom(rnd, sizeof rnd, 0) != (ssize_t)sizeof rnd) {
    fprintf(stderr, "tinyjs: no randomness for the app:// media server; media from app:// won't play\n");
    return;
  }
  char hex[33];
  for (size_t i = 0; i < sizeof rnd; i++) snprintf(hex + 2 * i, 3, "%02x", rnd[i]);
  SoupServer* s = soup_server_new("server-header", nullptr, nullptr);
  soup_server_add_handler(s, nullptr, media_srv_cb, nullptr, nullptr);
  GError* err = nullptr;
  if (!soup_server_listen_local(s, 0, SOUP_SERVER_LISTEN_IPV4_ONLY, &err)) {
    fprintf(stderr, "tinyjs: app:// media server: %s; media from app:// won't play\n",
            err ? err->message : "listen failed");
    g_clear_error(&err);
    g_object_unref(s);
    return;
  }
  GSList* uris = soup_server_get_uris(s);
  int port = uris ? g_uri_get_port((GUri*)uris->data) : -1;
  g_slist_free_full(uris, (GDestroyNotify)g_uri_unref);
  if (port <= 0) {
    g_object_unref(s);
    return;
  }
  g_media_srv = s;
  g_media_secret = hex;
  g_media_host = "127.0.0.1:" + std::to_string(port);
  g_media_base = "http://" + g_media_host + "/" + g_media_secret;
}

// --------------------------------------------------------------- chrome -----

static void apply_rgba_visual(GtkWidget* win) {
  GdkScreen* screen = gtk_widget_get_screen(win);
  GdkVisual* visual = gdk_screen_get_rgba_visual(screen);
  if (visual) gtk_widget_set_visual(win, visual);
}

static void apply_transparent(GtkWindow* win, WebKitWebView* wv, bool on) {
  GdkRGBA clear = {0, 0, 0, 0};
  GdkRGBA white = {1, 1, 1, 1};
  webkit_web_view_set_background_color(wv, on ? &clear : &white);
  gtk_widget_set_app_paintable(GTK_WIDGET(win), on);
}

// _MOTIF_WM_HINTS is the only portable-ish way to ask an X11 WM to drop
// individual titlebar buttons. Mutter and KWin both read it; plenty of WMs
// don't, which is why this is a request rather than a guarantee.
// flags bit 1 = functions, and the function bits are
// ALL=1 RESIZE=2 MOVE=4 MINIMIZE=8 MAXIMIZE=16 CLOSE=32.
static void set_mwm_buttons(GtkWindow* w, bool close_on, bool min_on,
                            bool max_on) {
#ifdef GDK_WINDOWING_X11
  GdkWindow* gw = gtk_widget_get_window(GTK_WIDGET(w));
  if (!gw || !GDK_IS_X11_WINDOW(gw)) return;
  Display* dpy = GDK_DISPLAY_XDISPLAY(gdk_window_get_display(gw));
  Atom prop = XInternAtom(dpy, "_MOTIF_WM_HINTS", False);
  long hints[5] = {0, 0, 0, 0, 0};
  // PropModeReplace clobbers whatever GDK wrote, so BOTH sections must be
  // specified: a property whose flags omit DECORATIONS reads as "WM
  // default", i.e. decorated — which put a title bar back on every
  // frameless window that also asked for windowControls (amp, found
  // 2026-07-29; frame:false and windowControls:false travel together in
  // every frameless app). Carry the window's decorated state through.
  hints[0] = (1L << 0) | (1L << 1); // MWM_HINTS_FUNCTIONS | _DECORATIONS
  hints[1] = (1L << 1) | (1L << 2); // keep resize + move
  if (min_on) hints[1] |= (1L << 3);
  if (max_on) hints[1] |= (1L << 4);
  if (close_on) hints[1] |= (1L << 5);
  if (gtk_window_get_decorated(w)) {
    hints[2] = (1L << 1) | (1L << 2) | (1L << 3) | (1L << 4); // border, resizeh, title, menu
    if (min_on) hints[2] |= (1L << 5);   // MWM_DECOR_MINIMIZE
    if (max_on) hints[2] |= (1L << 6);   // MWM_DECOR_MAXIMIZE
  }                                      // undecorated: explicitly 0
  XChangeProperty(dpy, GDK_WINDOW_XID(gw), prop, prop, 32, PropModeReplace,
                  (unsigned char*)hints, 5);
#else
  (void)w; (void)close_on; (void)min_on; (void)max_on;
#endif
}

// fields: frame, traffic, transparent, vibrancy, square, firstMouse ('' = keep)
static void apply_chrome(const std::string& winid, const std::vector<std::string>& f) {
  GtkWindow* win = win_for(winid);
  WebKitWebView* wv = wv_for(winid);
  if (!win || !wv) return;
  bool main_win = (winid.empty() || winid == "main");
  SecWin* sec = nullptr;
  if (!main_win) sec = g_secwins.count(winid) ? g_secwins[winid] : nullptr;

  std::string frame = tab_field(f, 0), traffic = tab_field(f, 1),
              transp = tab_field(f, 2), vib = tab_field(f, 3),
              square = tab_field(f, 4), first = tab_field(f, 5),
              menu = tab_field(f, 6);

  // chrome.menu — whether THIS window shows a bar. The app menu carries on
  // everywhere else; the widgets stay built either way so the accelerators
  // keep firing (see WinMenu).
  if (!menu.empty()) {
    if (WinMenu* wm = menu_for(winid)) {
      bool on = menu == "1";
      if (wm->visible != on) {
        // The bar's row belongs to the FRAME, not the page: hiding it must
        // shrink the window, not hand the page an extra 26px (and showing it
        // must grow the window, not eat the page). Measure the page box
        // before the flip, restore it after — repay_page_box waits out the
        // freshly shown bar having no allocation yet.
        int pw = 0, ph = 0;
        gtk_window_get_size(win, &pw, &ph);
        ph -= menubar_height(winid);
        wm->visible = on;
        apply_menus(winid);
        repay_page_box(winid, pw, ph, false);
      }
    }
  }

  if (!frame.empty()) {
    bool on = frame == "1";
    gtk_window_set_decorated(win, on);
    if (main_win) g_chrome_frame = on; else if (sec) sec->frame = on;
    apply_fixed(winid);   // decoration decides whether "fixed" is enforceable
  }
  if (!traffic.empty()) {
    // windowControls: '' keep · 'all' · 'none' · comma list of
    // close/minimize/maximize. UNTESTED on Linux (written on macOS).
    // GTK can hide the CLOSE button portably; minimize/maximize are only
    // requestable through _MOTIF_WM_HINTS, which the WM may ignore — so this
    // is best-effort by design, and capabilities() says windowControls is
    // X11-only.
    const bool all = traffic == "all", none = traffic == "none";
    auto want = [&](const char *nm) {
      return all ? true : none ? false : traffic.find(nm) != std::string::npos;
    };
    const bool close_on = want("close"), min_on = want("minimize"),
               max_on = want("maximize");
    gtk_window_set_deletable(win, close_on ? TRUE : FALSE);
    set_mwm_buttons(win, close_on, min_on, max_on);
    if (main_win) g_chrome_traffic = close_on || min_on || max_on;
  }
  if (!transp.empty()) {
    bool on = transp == "1";
    apply_transparent(win, wv, on);
    if (main_win) g_chrome_transparent = on; else if (sec) sec->transparent = on;
  }
  if (!vib.empty()) {
    std::string v = vib == "none" ? "" : vib;
    if (main_win) g_chrome_vibrancy = v; else if (sec) sec->vibrancy = v;
    // no portable blur on Linux — recorded for GET, otherwise a no-op
  }
  if (!square.empty()) {
    bool on = square == "1";
    if (on) gtk_window_set_decorated(win, FALSE);
    else gtk_window_set_decorated(win, main_win ? g_chrome_frame : (sec ? sec->frame : true));
    if (main_win) g_chrome_square = on; else if (sec) sec->square = on;
    apply_fixed(winid);
  }
  if (!first.empty()) {
    bool on = first == "1";
    if (main_win) g_chrome_first_mouse = on; else if (sec) sec->first_mouse = on;
    // GTK already delivers first clicks — stored for GET only
  }
}

// ----------------------------------------------------------- window state ---

// per-window GdkWindowState tracking (minimized/fullscreen for GET win)
static std::map<GtkWindow*, GdkWindowState> g_winstate;

// WINSTATE <id> {"fullscreen":b,"maximized":b,"minimized":b,"focused":b} —
// deduped snapshot per window; GTK hands all four bits in the one
// window-state-event signal, already connected on main and every secondary.
// Wayland caveat: ICONIFIED is never reported there (the compositor keeps
// minimize private), so `minimized` stays false — same honesty rule as
// mousePosition.
static std::map<std::string, std::string> g_last_winstate;

static std::string id_for_gtkwin(GtkWindow* win) {
  if (win == g_win) return "main";
  for (auto& kv : g_secwins)
    if (kv.second && kv.second->win == win) return kv.first;
  return "";
}

static void emit_winstate(GtkWindow* win) {
  std::string id = id_for_gtkwin(win);
  if (!id.empty()) {
    GdkWindowState st = g_winstate.count(win) ? g_winstate[win] : (GdkWindowState)0;
    GdkDisplay* d = gdk_display_get_default();
    GdkWindow* gw = gtk_widget_get_window(GTK_WIDGET(win));
    int screen_id = d ? monitor_index(d, monitor_for(d, gw)) : 0;
    bool fs = (st & GDK_WINDOW_STATE_FULLSCREEN) != 0;
    auto b = [](bool v) { return v ? "true" : "false"; };
    // GTK keeps MAXIMIZED set under fullscreen-from-maximized; report the
    // green-button sense (maximized XOR fullscreen) like the other launchers.
    std::string s = std::string("{\"fullscreen\":") + b(fs) +
        ",\"maximized\":" + b(!fs && (st & GDK_WINDOW_STATE_MAXIMIZED)) +
        ",\"minimized\":" + b((st & GDK_WINDOW_STATE_ICONIFIED) != 0) +
        ",\"focused\":" + b((st & GDK_WINDOW_STATE_FOCUSED) != 0) +
        ",\"screenId\":" + std::to_string(screen_id) + "}";
    auto it = g_last_winstate.find(id);
    if (it == g_last_winstate.end() || it->second != s) {
      g_last_winstate[id] = s;
      pipe_write_line("WINSTATE " + id + " " + s);
    }
  }
}

static gboolean on_window_state(GtkWidget* w, GdkEventWindowState* ev, gpointer) {
  g_winstate[GTK_WINDOW(w)] = ev->new_window_state;
  emit_winstate(GTK_WINDOW(w));
  return FALSE;
}

// WINGEOM <win> on every configure (move/resize) while the bridge asked —
// rememberWindows; it debounces, so a drag's stream collapses to its end.
// The same event carries a move onto another monitor into WINSTATE.
static bool g_geom_events = false;
static gboolean on_configure(GtkWidget* w, GdkEventConfigure*, gpointer) {
  emit_winstate(GTK_WINDOW(w)); // deduped: only a change of monitor gets out
  if (g_geom_events) {
    std::string id = id_for_gtkwin(GTK_WINDOW(w));
    if (!id.empty()) pipe_write_line("WINGEOM " + id);
  }
  return FALSE;
}

// This window's menu state ('main' or a secondary id).
static WinMenu* menu_for(const std::string& winid) {
  if (winid.empty() || winid == "main") return &g_main_menu;
  SecWin* sw = sec_for(winid);
  return sw ? &sw->menu : nullptr;
}

// main + every open secondary
static std::vector<std::string> menu_windows() {
  std::vector<std::string> out{"main"};
  for (auto& kv : g_secwins) out.push_back(kv.first);
  return out;
}

static int menubar_height(const std::string& winid) {
  WinMenu* wm = menu_for(winid);
  if (!wm || !wm->bar || !gtk_widget_get_visible(wm->bar)) return 0;
  GtkAllocation a;
  gtk_widget_get_allocation(wm->bar, &a);
  return a.height > 1 ? a.height : 0;
}

// SIZE sets the CONTENT area (the webview box); a window's menu bar rides
// above it, so add its height back when resizing the outer window.
static void set_content_size(const std::string& winid, int w, int h) {
  GtkWindow* win = win_for(winid);
  if (!win) return;
  if (w <= 0 || h <= 0) return;   // gtk_window_resize asserts on either
  // Before the bar's first appearance this size IS the birth size: the
  // repayment in apply_menus must aim for it, or its born-size guard sees a
  // resized window and skips, and the bar eats the page (rememberWindows
  // restored main 26px shorter on every launch).
  if (WinMenu* wm = menu_for(winid); wm && !wm->room_given) { wm->born_w = w; wm->born_h = h; }
  gtk_window_resize(win, w, h + menubar_height(winid));
}

// Restore a window's page box to (w,h) once its bar's row has settled. The
// bar has no allocation until GTK lays it out, and on X11 that can land
// several main-loop passes after the window is created — a single idle that
// reads menubar_height()==0 there resizes by nothing and the bar then eats
// the page (seen: 3 windows opened the same way, 2 lost their row, 1 kept
// it). So poll until the bar has a height, bounded so a never-mapped window
// can't pin a timer. guard_born: only act while the window still sits at
// exactly (w,h) — the once-per-window birth repayment; after a user resize
// the size is theirs.
struct Repay { std::string id; int w, h; bool guard_born; int tries; };
static void repay_page_box(const std::string& winid, int w, int h, bool guard_born) {
  if (w <= 0 || h <= 0) return;
  g_timeout_add(16, [](gpointer data) -> gboolean {
    Repay* r = (Repay*)data;
    GtkWindow* win = win_for(r->id);
    WinMenu* wm = menu_for(r->id);
    if (!win || !wm) { delete r; return G_SOURCE_REMOVE; }
    const std::vector<MenuSpec>& spec = wm->has_own ? wm->own : g_app_menu;
    if (!spec.empty() && wm->visible && menubar_height(r->id) == 0 && r->tries++ < 120)
      return G_SOURCE_CONTINUE;        // bar not laid out yet — wait for it
    if (r->guard_born) {
      int cw = 0, ch = 0;
      gtk_window_get_size(win, &cw, &ch);
      if (cw != r->w || ch != r->h) { delete r; return G_SOURCE_REMOVE; }
    }
    set_content_size(r->id, r->w, r->h);
    delete r;
    return G_SOURCE_REMOVE;
  }, new Repay{winid, w, h, guard_born, 0});
}

// keep-above/below, re-applied on every map. Set on a mapped window it lives
// only in the WM's _NET_WM_STATE, which the WM drops when the window is
// withdrawn — so after hide()→show() a floating window came back ordinary
// (GNOME 46, X11; one leveled before its first show kept it, as GTK sends
// that as an initial hint).
static void set_stacking(GtkWindow* win, bool above, bool below) {
  int bits = (above ? 1 : 0) | (below ? 2 : 0);
  g_object_set_data(G_OBJECT(win), "tinyjs-stacking", GINT_TO_POINTER(bits));
  if (!g_object_get_data(G_OBJECT(win), "tinyjs-stacking-hooked")) {
    g_object_set_data(G_OBJECT(win), "tinyjs-stacking-hooked", GINT_TO_POINTER(1));
    g_signal_connect(win, "map-event", G_CALLBACK(+[](GtkWidget* w, GdkEvent*, gpointer) -> gboolean {
      int b = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(w), "tinyjs-stacking"));
      gtk_window_set_keep_above(GTK_WINDOW(w), (b & 1) != 0);
      gtk_window_set_keep_below(GTK_WINDOW(w), (b & 2) != 0);
      return FALSE;
    }), nullptr);
  }
  gtk_window_set_keep_above(win, above);
  gtk_window_set_keep_below(win, below);
}

static void set_level(const std::string& winid, const std::string& level) {
  GtkWindow* win = win_for(winid);
  if (!win) return;
  if (level == "desktop") set_stacking(win, false, true);
  else if (level == "overlay" || level == "floating") set_stacking(win, true, false);
  else set_stacking(win, false, false);
  if (winid.empty() || winid == "main") g_level = level;
  else if (g_secwins.count(winid)) g_secwins[winid]->level = level;
}

static void apply_empty_input_shape(GtkWidget* w) {
  GdkWindow* gdkwin = gtk_widget_get_window(w);
  if (!gdkwin) return;
  cairo_region_t* empty = cairo_region_create();
  gdk_window_input_shape_combine_region(gdkwin, empty, 0, 0);
  cairo_region_destroy(empty);
}

static void set_click_through(const std::string& winid, bool on) {
  GtkWindow* win = win_for(winid);
  if (!win) return;
  // A client-decorated window (every Wayland toplevel) gets its input shape
  // rewritten by GTK on each size-allocate — the CSD shadow cut-out — so a
  // one-shot empty region never reached the compositor (WAYLAND_DEBUG showed
  // only the full region going out). Reapply it after GTK's, for as long as
  // click-through is on.
  if (!g_object_get_data(G_OBJECT(win), "tinyjs-ct-hooked")) {
    g_object_set_data(G_OBJECT(win), "tinyjs-ct-hooked", GINT_TO_POINTER(1));
    g_signal_connect_after(win, "size-allocate", G_CALLBACK(+[](GtkWidget* w, GdkRectangle*, gpointer) {
      if (g_object_get_data(G_OBJECT(w), "tinyjs-ct")) apply_empty_input_shape(w);
    }), nullptr);
  }
  g_object_set_data(G_OBJECT(win), "tinyjs-ct", GINT_TO_POINTER(on ? 1 : 0));
  if (on) {
    apply_empty_input_shape(GTK_WIDGET(win));
  } else if (GdkWindow* gdkwin = gtk_widget_get_window(GTK_WIDGET(win))) {
    gdk_window_input_shape_combine_region(gdkwin, nullptr, 0, 0);
  }
  // On Wayland the region is only sent with the next commit, which may never
  // come on an idle window; a relayout forces one (and, turning it off, lets
  // GTK put its own CSD shape back).
  gtk_widget_queue_resize(GTK_WIDGET(win));
  if (winid.empty() || winid == "main") g_click_through = on;
  else if (g_secwins.count(winid)) g_secwins[winid]->click_through = on;
}

// A window nobody can see or grab is a lost window: apps restore saved
// positions blindly, and coordinates from an unplugged external display land
// the window in empty space. Rule: if less than a 24px-square sliver of the
// window overlaps any monitor's work area, pull it onto the nearest monitor,
// titlebar first. Windows deliberately parked half-off-screen keep more than
// a sliver and are never touched.
//
// WHEN it runs is the bridge's call, not ours — some apps (coo3d) fling
// windows off-screen on purpose, so nothing here fires on ordinary pos/show.
// Triggers: the `onscreen` op (sent by the bridge on a boot whose screen
// fingerprint changed, and by win.ensureOnScreen()), and a monitor
// added/removed while running, gated by `rescue 0|1` ("offscreenRescue" in
// tinyjs.json, default on). X11 semantics — under Wayland the compositor
// owns placement and both the read and the move are no-ops, which is fine:
// Wayland never lets a window get lost this way in the first place.
static bool g_rescue_on = true;
static void rescue_offscreen(GtkWindow* win) {
  if (!win) return;
  GdkWindow* gwin = gtk_widget_get_window(GTK_WIDGET(win));
  GdkDisplay* d = gdk_display_get_default();
  if (!gwin || !d) return;   // not realized yet — the show-path runs us again
  // same space the `pos` op moves in (gdk_window_move / the frame's top-left)
  int x = 0, y = 0;
  gdk_window_get_root_origin(gwin, &x, &y);
  int w = gdk_window_get_width(gwin), h = gdk_window_get_height(gwin);
  int n = gdk_display_get_n_monitors(d);
  for (int i = 0; i < n; i++) {
    GdkRectangle wa;
    gdk_monitor_get_workarea(gdk_display_get_monitor(d, i), &wa);
    int iw = (x + w < wa.x + wa.width ? x + w : wa.x + wa.width) - (x > wa.x ? x : wa.x);
    int ih = (y + h < wa.y + wa.height ? y + h : wa.y + wa.height) - (y > wa.y ? y : wa.y);
    if (iw >= 24 && ih >= 24) return;   // reachable — leave it alone
  }
  // nearest monitor by center distance, then clamp inside its work area
  GdkRectangle v = {0, 0, 0, 0};
  long best = -1;
  for (int i = 0; i < n; i++) {
    GdkRectangle wa;
    gdk_monitor_get_workarea(gdk_display_get_monitor(d, i), &wa);
    long dx = (x + w / 2) - (wa.x + wa.width / 2), dy = (y + h / 2) - (wa.y + wa.height / 2);
    long dist = dx * dx + dy * dy;
    if (best < 0 || dist < best) { best = dist; v = wa; }
  }
  if (best < 0) return;   // no monitors (headless): nothing sane to do
  int nx = x > v.x + v.width - w ? v.x + v.width - w : x;
  if (nx < v.x) nx = v.x;               // wider than the monitor pins the LEFT edge
  int ny = y > v.y + v.height - h ? v.y + v.height - h : y;
  if (ny < v.y) ny = v.y;               // taller pins the TOP (titlebar)
  if (nx != x || ny != y) gdk_window_move(gwin, nx, ny);
}

// present() with a server timestamp on X11. A bare gtk_window_present sends
// no usable time, and Mutter's focus-stealing prevention then refuses the
// focus whenever another window has had input since this one last did: the
// window comes up on top marked DEMANDS_ATTENTION, keyboard still elsewhere.
// Measured on GNOME 46 (#89): an accessory palette's FIRST hotkey show over a
// full-screen app took the keyboard, every show after a hide did not. Map
// first: on a hidden window present only maps it, and the WM refuses a fresh
// map focus where it grants a timestamped _NET_ACTIVE_WINDOW request.
static void present_now(GtkWindow* win) {
  gtk_widget_show(GTK_WIDGET(win));
#ifdef GDK_WINDOWING_X11
  GdkWindow* gw = gtk_widget_get_window(GTK_WIDGET(win));
  if (gw && GDK_IS_X11_WINDOW(gw)) {
    gtk_window_present_with_time(win, gdk_x11_get_server_time(gw));
    return;
  }
#endif
  gtk_window_present(win);
}

// Windowless app.hide()/app.show(): there's no main window to hide, so hide
// the app — every visible named window — and bring exactly those back on
// show (macOS hides/unhides NSApp here). Presence has nothing to act on: a
// named window's taskbar entry is its own.
static std::vector<std::string> g_app_hidden;

static void windowless_app_op(const std::string& op) {
  if (op == "hide") {
    for (auto& kv : g_secwins)
      if (kv.second->win && gtk_widget_get_visible(GTK_WIDGET(kv.second->win))) {
        g_app_hidden.push_back(kv.first);
        gtk_widget_hide(GTK_WIDGET(kv.second->win));
      }
  } else if (op == "show" || op == "show 1" || op == "show 0") {
    for (auto& id : g_app_hidden) {
      SecWin* sw = sec_for(id);
      if (!sw || !sw->win) continue;
      if (op == "show 0") gtk_window_set_focus_on_map(sw->win, FALSE);
      gtk_widget_show(GTK_WIDGET(sw->win));
      if (op == "show 0") gtk_window_set_focus_on_map(sw->win, TRUE);
      else present_now(sw->win);
    }
    g_app_hidden.clear();
  }
}

// rememberWindows (TINYJS_DEFER_SHOW=1): main is built hidden and shown by
// the bridge once restored; this flag lets the 3s fallback show it anyway.
static bool g_defer_show = false;

static gboolean awaitmap_done(GtkWidget* w, GdkEvent*, gpointer) {
  g_object_set_data(G_OBJECT(w), "tinyjs-awaitmap", nullptr);
  g_signal_handlers_disconnect_by_func(w, (gpointer)awaitmap_done, nullptr);
  return FALSE;
}

static void do_winop(const std::string& winid, const std::string& op) {
  if (op == "geom 1" || op == "geom 0") {   // app-wide, windowless too
    g_geom_events = op.back() == '1';
    return;
  }
  GtkWindow* win = win_for(winid);
  bool main_win = (winid.empty() || winid == "main");
  if (main_win && (op == "show" || op == "show 1" || op == "show 0"))
    g_defer_show = false;
  if (!win) {
    if (main_win && g_windowless) windowless_app_op(op);
    return;
  }

  // A show of a window that isn't up: flag it until its map-event (see the
  // zoom/fullscreen deferral below).
  if ((op == "show" || op == "show 1" || op == "show 0") &&
      !gtk_widget_get_visible(GTK_WIDGET(win)) &&
      !g_object_get_data(G_OBJECT(win), "tinyjs-awaitmap")) {
    g_object_set_data(G_OBJECT(win), "tinyjs-awaitmap", GINT_TO_POINTER(1));
    g_signal_connect(win, "map-event", G_CALLBACK(awaitmap_done), nullptr);
  }

  // "hidewin" is hide({ app: false }) — window-scoped, which is all a hide has
  // ever been here (only macOS's main-window hide takes the app with it).
  if (op == "hide" || op == "hidewin") gtk_widget_hide(GTK_WIDGET(win));
  else if (op == "show" || op == "show 1") {
    gtk_widget_show(GTK_WIDGET(win));
    present_now(win);
  } else if (op == "show 0") {
    // surface without stealing focus
    gtk_window_set_focus_on_map(win, FALSE);
    gtk_widget_show(GTK_WIDGET(win));
    gtk_window_set_focus_on_map(win, TRUE);
  } else if (op == "onscreen") {
    // the bridge (or the app) decided this window must be reachable — see
    // the note on rescue_offscreen. Realize first: an `onscreen` right after
    // a boot restore may land before the window ever mapped.
    gtk_widget_realize(GTK_WIDGET(win));
    rescue_offscreen(win);
  } else if (op == "rescue 0" || op == "rescue 1") {
    g_rescue_on = op.back() == '1';
  } else if (op == "center") {
    GdkDisplay* d = gdk_display_get_default();
    GdkWindow* gw = gtk_widget_get_window(GTK_WIDGET(win));
    GdkMonitor* m = monitor_for(d, gw);
    if (m) {
      GdkRectangle wa;
      gdk_monitor_get_workarea(m, &wa);
      int w, h;
      gtk_window_get_size(win, &w, &h);
      gtk_window_move(win, wa.x + (wa.width - w) / 2, wa.y + (wa.height - h) / 2);
    }
  }
  else if (op == "minimize") gtk_window_iconify(win);
  else if (op == "restore") {
    // deiconify alone is NOT enough: Mutter's focus-stealing prevention drops
    // a bare deiconify from a client that has no user timestamp, leaving the
    // window _NET_WM_STATE_HIDDEN and merely setting DEMANDS_ATTENTION —
    // measured on GNOME 46, and the call still resolved true, so it looked
    // exactly like a working restore (TODO-verify.md). present() is what the
    // `show` arm above already does, and that path was measured to really
    // un-minimize; present_with_time carries a server timestamp on X11 so the
    // WM has no reason to treat it as a steal.
    gtk_window_deiconify(win);
    present_now(win);
  }
  else if ((op == "zoom" || op.rfind("fullscreen", 0) == 0) &&
           g_object_get_data(G_OBJECT(win), "tinyjs-awaitmap")) {
    // Shown, but its map-event hasn't come back: the WM hasn't taken the
    // window on yet and drops a _NET_WM_STATE request sent now (GNOME 46 X11;
    // GDK already counts it as mapped). A show:false window's remembered
    // maximize arrives right behind its first show (#102). Redo the op once
    // the window is mapped.
    struct Later { std::string winid, op; };
    g_signal_connect_data(win, "map-event", G_CALLBACK(+[](GtkWidget* w, GdkEvent*, gpointer d) -> gboolean {
      Later l = *static_cast<Later*>(d);
      // one-shot: disconnecting frees d (the destroy notify below)
      g_signal_handlers_disconnect_matched(w, G_SIGNAL_MATCH_DATA, 0, 0, nullptr, nullptr, d);
      do_winop(l.winid, l.op);
      return FALSE;
    }), new Later{winid, op}, +[](gpointer d, GClosure*) { delete static_cast<Later*>(d); }, (GConnectFlags)0);
  }
  else if (op == "zoom") {
    GdkWindowState st = g_winstate.count(win) ? g_winstate[win] : (GdkWindowState)0;
    if (st & GDK_WINDOW_STATE_MAXIMIZED) gtk_window_unmaximize(win);
    else gtk_window_maximize(win);
  }
  else if (op == "fullscreen") {
    GdkWindowState st = g_winstate.count(win) ? g_winstate[win] : (GdkWindowState)0;
    if (st & GDK_WINDOW_STATE_FULLSCREEN) gtk_window_unfullscreen(win);
    else gtk_window_fullscreen(win);
  }
  else if (op == "fullscreen 1") gtk_window_fullscreen(win);
  else if (op == "fullscreen 0") gtk_window_unfullscreen(win);
  else if (op == "ontop 1" || op == "ontop 0")   // above only, as before
    set_stacking(win, op.back() == '1',
                 GPOINTER_TO_INT(g_object_get_data(G_OBJECT(win), "tinyjs-stacking")) & 2);
  else if (op.rfind("zoomfactor ", 0) == 0) {
    // Page zoom rendered natively (crisp at any factor) — a "double size" mode
    // for hi-dpi screens costs one call and no page changes. The page keeps
    // laying out in CSS px; the window shows factor× the pixels.
    double f = atof(op.c_str() + 11);
    WebKitWebView* wv = wv_for(winid);
    if (wv && f >= 0.25 && f <= 5.0) webkit_web_view_set_zoom_level(wv, f);
  }
  else if (op.rfind("minsize ", 0) == 0) {
    // Floor for user resizes (and programmatic ones — GTK clamps both). A
    // window whose layout has a natural size can stop content like amp's
    // headphone row being resized out of existence.
    int mw = 0, mh = 0;
    if (sscanf(op.c_str() + 8, "%dx%d", &mw, &mh) == 2 && mw > 0 && mh > 0) {
      GdkGeometry geom;
      geom.min_width = mw;
      geom.min_height = mh + menubar_height(winid);
      gtk_window_set_geometry_hints(win, nullptr, &geom, GDK_HINT_MIN_SIZE);
    }
  }
  else if (op == "resizable 1" || op == "resizable 0") {
    bool fixed = op == "resizable 0";
    if (main_win) g_fixed_main = fixed; else if (SecWin* sw = sec_for(winid)) sw->fixed = fixed;
    apply_fixed(winid);
  }
  else if (op == "clickthrough 1") set_click_through(winid, true);
  else if (op == "clickthrough 0") set_click_through(winid, false);
  else if (op.rfind("level ", 0) == 0) set_level(winid, op.substr(6));
  else if (op.rfind("pos ", 0) == 0) {
    int x = 0, y = 0;
    if (sscanf(op.c_str() + 4, "%d %d", &x, &y) == 2) {
      // Move in the same space getWinState reports (see win_state_json):
      // gdk_window_move places the frame's top-left, which is what
      // gdk_window_get_root_origin reads back, so read -> move -> read is stable.
      GdkWindow* gwin = gtk_widget_get_window(GTK_WIDGET(win));
      if (gwin) gdk_window_move(gwin, x, y);
      else gtk_window_move(win, x, y);   // not realized yet
    }
  }
  else if (op.rfind("spos ", 0) == 0) {
    // spos <monitor> <x> <y> <pt|px>: relative to that monitor's top-left.
    // GDK's global space is logical already, so pt is plain addition and px
    // divides by the monitor's (integer) scale.
    int idx = -1;
    double x = 0, y = 0;
    char units[4] = "pt";
    GdkDisplay* d = gdk_display_get_default();
    if (sscanf(op.c_str() + 5, "%d %lf %lf %3s", &idx, &x, &y, units) >= 3 && d &&
        idx >= 0 && idx < gdk_display_get_n_monitors(d)) {
      GdkMonitor* m = gdk_display_get_monitor(d, idx);
      GdkRectangle geo;
      gdk_monitor_get_geometry(m, &geo);
      if (strcmp(units, "px") == 0) {
        int sc = gdk_monitor_get_scale_factor(m);
        x /= sc;
        y /= sc;
      }
      int gx = geo.x + (int)lround(x), gy = geo.y + (int)lround(y);
      GdkWindow* gwin = gtk_widget_get_window(GTK_WIDGET(win));
      if (gwin) gdk_window_move(gwin, gx, gy);
      else gtk_window_move(win, gx, gy);
    }
  }
  else if (op.rfind("pxsize ", 0) == 0) {
    // setSize(w, h, { units: 'px' }): the page box in the monitor's pixels
    int pw = 0, ph = 0;
    if (sscanf(op.c_str() + 7, "%d %d", &pw, &ph) == 2) {
      GdkDisplay* d = gdk_display_get_default();
      GdkMonitor* m = d ? monitor_for(d, gtk_widget_get_window(GTK_WIDGET(win))) : nullptr;
      int sc = m ? gdk_monitor_get_scale_factor(m) : 1;
      set_content_size(winid, (int)lround((double)pw / sc), (int)lround((double)ph / sc));
    }
  }
  else if (op.rfind("fsscreen ", 0) == 0) {
    // fullscreen on a chosen monitor — xdg_toplevel.set_fullscreen(output)
    // on Wayland, so this one works there too
    int idx = atoi(op.c_str() + 9);
    GdkDisplay* d = gdk_display_get_default();
    if (d && idx >= 0 && idx < gdk_display_get_n_monitors(d))
      gtk_window_fullscreen_on_monitor(win, gdk_display_get_default_screen(d), idx);
  }
  else if (op == "hideonclose 1") { if (main_win) g_hide_on_close = true; }
  else if (op == "hideonclose 0") { if (main_win) g_hide_on_close = false; }
  else if (op == "presence 1") { if (main_win) gtk_window_set_skip_taskbar_hint(win, FALSE); }
  else if (op == "presence 0") { if (main_win) gtk_window_set_skip_taskbar_hint(win, TRUE); }
  else if (op == "allspaces 1") { gtk_window_stick(win); if (main_win) g_all_spaces = true; }
  else if (op == "allspaces 0") { gtk_window_unstick(win); if (main_win) g_all_spaces = false; }
  // unknown verbs: silently ignored
}

// --------------------------------------------------------- menu building ----

// shared block-builder state (menu bar / tray / context menu declarations)
static std::vector<MenuItemSpec> g_build_menus_current;    // items at current level
static std::vector<std::vector<MenuItemSpec>*> g_build_stack;
static std::vector<MenuSpec> g_build_menubar;              // MENU sections
static std::string g_build_menu_win;   // MENUBEGIN@<win>; empty = the app menu
static int g_build_edit_idx = -1;      // g_build_menubar slot of MENUROLE edit
static int g_build_mode = 0;   // 0 none, 1 menubar, 2 tray, 3 ctx
struct TraySpec {
  std::string title, icon, tooltip;
  bool template_icon = true, primary = false;
  std::vector<MenuItemSpec> items;
};
static TraySpec g_build_tray;

static std::vector<MenuItemSpec>* build_top() {
  return g_build_stack.empty() ? nullptr : g_build_stack.back();
}

static void build_item_line(const std::string& op, const std::string& rest) {
  std::vector<MenuItemSpec>* level = build_top();
  if (!level) return;
  if (op == "SEP") {
    MenuItemSpec s;
    s.separator = true;
    level->push_back(s);
  } else if (op == "ITEM") {
    auto f = split_tabs(rest);
    MenuItemSpec it;
    it.id = tab_field(f, 0);
    it.label = tab_field(f, 1);
    it.key = tab_field(f, 2);
    it.flags = tab_field(f, 3);
    it.icon = tab_field(f, 4);
    if (it.id.empty()) it.id = it.label;
    if (it.label.empty()) it.label = it.id;
    level->push_back(it);
  } else if (op == "SUB") {
    auto f = split_tabs(rest);
    MenuItemSpec sub;
    sub.submenu = true;
    sub.id = tab_field(f, 0);
    sub.label = tab_field(f, 1);
    sub.icon = tab_field(f, 2);
    if (sub.label.empty()) sub.label = sub.id;
    level->push_back(sub);
    g_build_stack.push_back(&level->back().children);
  } else if (op == "SUBEND") {
    if (g_build_stack.size() > 1) g_build_stack.pop_back();
  } else if (op == "ROLEITEM") {
    MenuItemSpec it;
    it.role = rest;
    level->push_back(it);
  }
}

static void on_menu_item_activate(GtkMenuItem* item, gpointer data) {
  const char* payload = (const char*)data;   // "menu\0id" packed as "kind:id"
  std::string s = payload;
  size_t colon = s.find(':');
  std::string kind = s.substr(0, colon), id = s.substr(colon + 1);
  // Match on the WIDGET, not the id: several windows can hold an item with
  // this id, and only this one's enabled flag has any say here.
  auto range = g_items.equal_range(id);
  for (auto it = range.first; it != range.second; ++it) {
    if (it->second.widget != GTK_WIDGET(item)) continue;
    // Every item is a GtkCheckMenuItem, whose class handler has already
    // toggled it by now — so a plain item grew a ✓ once clicked. `checked`
    // belongs to the app (menu.update), as on macOS/Windows: put it back.
    if (GTK_IS_CHECK_MENU_ITEM(item) &&
        gtk_check_menu_item_get_active(GTK_CHECK_MENU_ITEM(item)) != it->second.checked) {
      g_signal_handlers_block_matched(item, G_SIGNAL_MATCH_FUNC, 0, 0,
        nullptr, (gpointer)on_menu_item_activate, nullptr);
      gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(item), it->second.checked);
      g_signal_handlers_unblock_matched(item, G_SIGNAL_MATCH_FUNC, 0, 0,
        nullptr, (gpointer)on_menu_item_activate, nullptr);
    }
    if (!it->second.enabled) return;
  }
  if (kind == "tray") pipe_write_line("TRAY " + id);
  else if (kind == "ctx") pipe_write_line("CTX " + id);
  else pipe_write_line("MENU " + id);
}

// A menu key is Ctrl plus the character ("s" is Ctrl+S, "S" is Ctrl+Shift+S,
// the shift coming out of the character itself). Prefixes spell the rest:
// "alt+p" is Ctrl+Alt+P. Ctrl is always in — cmd maps to it here.
static GdkModifierType split_accel(const std::string& spec, std::string& key) {
  int mask = GDK_CONTROL_MASK;
  key = spec;
  for (;;) {
    size_t plus = key.find('+');
    if (plus == std::string::npos || plus == 0) break;
    std::string mod = key.substr(0, plus);
    for (auto& c : mod) c = (char)tolower((unsigned char)c);
    if (mod == "alt" || mod == "opt" || mod == "option") mask |= GDK_MOD1_MASK;
    else if (mod == "shift") mask |= GDK_SHIFT_MASK;
    else if (mod == "ctrl" || mod == "control" || mod == "cmd" || mod == "command"
             || mod == "meta" || mod == "super") { /* already in */ }
    else break;                                   // not a modifier — it's the key
    key = key.substr(plus + 1);
  }
  // The shift really does have to come out of the character: GTK does NOT
  // derive it (unlike AppKit's keyEquivalent). gtk_accel_group_connect
  // lowercases the keyval and keeps the modifiers as given, so "P" without
  // this landed on plain Ctrl+P — colliding with a "p" item elsewhere in the
  // bar, and leaving Ctrl+Shift+P bound to nothing. nib's Print… ("P") ate
  // Open Quickly's Ctrl+P ("p") exactly that way.
  if (key.size() == 1 && key[0] >= 'A' && key[0] <= 'Z') {
    mask |= GDK_SHIFT_MASK;
    key[0] = (char)tolower((unsigned char)key[0]);
  }
  return (GdkModifierType)mask;
}

// Stock editing items (ROLEITEM), run through WebKitGTK's own editing
// commands on the owning window's webview. The shortcut is shown on the item
// but never bound in the accel group: WebKitGTK already handles Ctrl+C in its
// text fields, and an accelerator here would take it away from them. Each
// time the menu opens the items ask the webview whether they apply, so Copy
// greys out with nothing selected, as on macOS.
struct StockItem { const char *role, *label, *command; guint keyval; GdkModifierType mods; };
static const StockItem kStockItems[] = {
  {"undo", "Undo", WEBKIT_EDITING_COMMAND_UNDO, GDK_KEY_z, GDK_CONTROL_MASK},
  {"redo", "Redo", WEBKIT_EDITING_COMMAND_REDO, GDK_KEY_z,
   (GdkModifierType)(GDK_CONTROL_MASK | GDK_SHIFT_MASK)},
  {"cut", "Cut", WEBKIT_EDITING_COMMAND_CUT, GDK_KEY_x, GDK_CONTROL_MASK},
  {"copy", "Copy", WEBKIT_EDITING_COMMAND_COPY, GDK_KEY_c, GDK_CONTROL_MASK},
  {"paste", "Paste", WEBKIT_EDITING_COMMAND_PASTE, GDK_KEY_v, GDK_CONTROL_MASK},
  {"selectAll", "Select All", WEBKIT_EDITING_COMMAND_SELECT_ALL, GDK_KEY_a, GDK_CONTROL_MASK},
};

// What a stock item needs at click (and menu-open) time. Owned by the item.
struct StockData { std::string command; GtkWindow* owner; };

static void stock_items_refresh(GtkWidget* menu, gpointer) {
  GList* kids = gtk_container_get_children(GTK_CONTAINER(menu));
  for (GList* l = kids; l; l = l->next) {
    GtkWidget* mi = GTK_WIDGET(l->data);
    StockData* sd = (StockData*)g_object_get_data(G_OBJECT(mi), "tiny-stock");
    WebKitWebView* wv = sd ? wv_in(sd->owner) : nullptr;
    if (!wv) continue;
    g_object_ref(mi);  // the menu may be rebuilt before the answer comes back
    webkit_web_view_can_execute_editing_command(wv, sd->command.c_str(), nullptr,
      +[](GObject* src, GAsyncResult* res, gpointer data) {
        GtkWidget* item = GTK_WIDGET(data);
        gboolean ok = webkit_web_view_can_execute_editing_command_finish(
            WEBKIT_WEB_VIEW(src), res, nullptr);
        gtk_widget_set_sensitive(item, ok);
        g_object_unref(item);
      }, mi);
  }
  g_list_free(kids);
}

static void add_stock_items(GtkWidget* menu, const std::string& role, GtkWindow* owner) {
  if (role == "standard") {
    for (const char* r : {"undo", "redo", "-", "cut", "copy", "paste", "selectAll"}) {
      if (r[0] == '-') gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
      else add_stock_items(menu, r, owner);
    }
    return;
  }
  for (const StockItem& si : kStockItems) {
    if (role != si.role) continue;
    GtkWidget* mi = gtk_menu_item_new_with_label(si.label);
    GtkWidget* lbl = gtk_bin_get_child(GTK_BIN(mi));
    if (GTK_IS_ACCEL_LABEL(lbl))
      gtk_accel_label_set_accel(GTK_ACCEL_LABEL(lbl), si.keyval, si.mods);
    g_object_set_data_full(G_OBJECT(mi), "tiny-stock", new StockData{si.command, owner},
      [](gpointer d) { delete (StockData*)d; });
    g_signal_connect(mi, "activate", G_CALLBACK(+[](GtkMenuItem* item, gpointer) {
      StockData* sd = (StockData*)g_object_get_data(G_OBJECT(item), "tiny-stock");
      if (WebKitWebView* wv = sd ? wv_in(sd->owner) : nullptr)
        webkit_web_view_execute_editing_command(wv, sd->command.c_str());
    }), nullptr);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), mi);
    // once per menu, however many stock items it holds
    if (!g_object_get_data(G_OBJECT(menu), "tiny-stock-menu")) {
      g_object_set_data(G_OBJECT(menu), "tiny-stock-menu", GINT_TO_POINTER(1));
      g_signal_connect(menu, "show", G_CALLBACK(stock_items_refresh), nullptr);
    }
    return;
  }                                            // unknown role: ignored
}

// A menu item's optional icon. GTK3 dropped GtkImageMenuItem, so the item's
// own label is moved into a box behind a GtkImage — the same GtkAccelLabel,
// so shortcut text still draws, and remembered as "tiny-label" because
// gtk_menu_item_set_label only finds a label that is the item's direct child
// (see menu_item_set_text). The png loads at 16px x the widget's scale.
// 'sf:' (macOS SF Symbols) and unreadable files leave the item label-only.
// Some desktops' themes hide menu images entirely (gtk-menu-images); that's
// theirs to decide. Menu bar and right-click (on_context_menu) only:
// AppIndicator re-exports the tray menu over D-Bus without images from a
// hand-built item.
//
// 'emoji:<glyph>' draws the glyph with Pango at the same size, in colour
// where the system has a colour emoji font (Noto Color Emoji).
static cairo_surface_t* emoji_surface(const std::string& glyph, int scale) {
  int px = 16 * scale;
  cairo_surface_t* surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, px, px);
  cairo_t* cr = cairo_create(surf);
  PangoLayout* layout = pango_cairo_create_layout(cr);
  PangoFontDescription* fd = pango_font_description_from_string("emoji");
  pango_font_description_set_absolute_size(fd, px * 0.8 * PANGO_SCALE);
  pango_layout_set_font_description(layout, fd);
  pango_font_description_free(fd);
  pango_layout_set_text(layout, glyph.c_str(), -1);
  int w = 0, h = 0;
  pango_layout_get_pixel_size(layout, &w, &h);
  cairo_move_to(cr, (px - w) / 2.0, (px - h) / 2.0);
  pango_cairo_show_layout(cr, layout);
  g_object_unref(layout);
  cairo_destroy(cr);
  cairo_surface_set_device_scale(surf, scale, scale);
  return surf;
}

static void menu_item_set_icon(GtkWidget* mi, const std::string& icon) {
  if (icon.empty() || icon.rfind("sf:", 0) == 0) return;
  int scale = gtk_widget_get_scale_factor(mi);
  if (scale < 1) scale = 1;
  cairo_surface_t* surf = nullptr;
  if (icon.rfind("emoji:", 0) == 0) {
    surf = emoji_surface(icon.substr(6), scale);
  } else {
    GdkPixbuf* pix = gdk_pixbuf_new_from_file_at_scale(icon.c_str(), -1, 16 * scale,
                                                       TRUE, nullptr);
    if (!pix) return;
    surf = gdk_cairo_surface_create_from_pixbuf(pix, scale, nullptr);
    g_object_unref(pix);
  }
  GtkWidget* img = gtk_image_new_from_surface(surf);
  cairo_surface_destroy(surf);
  GtkWidget* label = gtk_bin_get_child(GTK_BIN(mi));
  GtkWidget* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_box_pack_start(GTK_BOX(box), img, FALSE, FALSE, 0);
  if (label) {
    g_object_ref(label);
    gtk_container_remove(GTK_CONTAINER(mi), label);
    gtk_box_pack_start(GTK_BOX(box), label, TRUE, TRUE, 0);
    g_object_unref(label);
    g_object_set_data(G_OBJECT(mi), "tiny-label", label);
  }
  gtk_container_add(GTK_CONTAINER(mi), box);
}

static void menu_item_set_text(GtkWidget* mi, const char* text) {
  GtkWidget* label = (GtkWidget*)g_object_get_data(G_OBJECT(mi), "tiny-label");
  if (label && GTK_IS_LABEL(label)) gtk_label_set_text(GTK_LABEL(label), text);
  else gtk_menu_item_set_label(GTK_MENU_ITEM(mi), text);
}

// Build a GtkMenu from item specs; register items under `kind`. `owner` and
// `accel` are the window this copy belongs to (null for tray; a context menu
// has an owner, for its stock items, but no accel group).
static GtkWidget* build_gtk_menu(const std::vector<MenuItemSpec>& items,
                                 const std::string& kind,
                                 GtkWindow* owner = nullptr,
                                 GtkAccelGroup* accel = nullptr) {
  GtkWidget* menu = gtk_menu_new();
  for (const auto& it : items) {
    if (!it.role.empty()) {
      // The tray has no text field to edit.
      if (kind != "tray") add_stock_items(menu, it.role, owner);
      continue;
    }
    if (it.separator) {
      gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
      continue;
    }
    if (it.submenu) {
      GtkWidget* mi = gtk_menu_item_new_with_label(it.label.c_str());
      if (kind != "tray") menu_item_set_icon(mi, it.icon);
      gtk_menu_item_set_submenu(GTK_MENU_ITEM(mi),
                                build_gtk_menu(it.children, kind, owner, accel));
      gtk_menu_shell_append(GTK_MENU_SHELL(menu), mi);
      continue;
    }
    bool checked = it.flags.find('c') != std::string::npos;
    bool disabled = it.flags.find('d') != std::string::npos;
    GtkWidget* mi = gtk_check_menu_item_new_with_label(it.label.c_str());
    gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(mi), checked);
    // hide the check box unless checked (plain items look plain)
    if (!checked) g_object_set(mi, "draw-as-radio", FALSE, NULL);
    if (kind != "tray") menu_item_set_icon(mi, it.icon);
    gtk_widget_set_sensitive(mi, !disabled);
    if (!it.key.empty() && accel && kind == "menu") {
      std::string key;
      GdkModifierType mask = split_accel(it.key, key);
      guint keyval = gdk_keyval_from_name(key.c_str());
      if (keyval != GDK_KEY_VoidSymbol) {
        gtk_widget_add_accelerator(mi, "activate", accel, keyval,
                                   mask, GTK_ACCEL_VISIBLE);
      }
    }
    g_signal_connect_data(mi, "activate", G_CALLBACK(on_menu_item_activate),
      g_strdup((kind + ":" + it.id).c_str()),
      [](gpointer data, GClosure*) { g_free(data); }, (GConnectFlags)0);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), mi);
    RegItem reg;
    reg.widget = mi;
    reg.label = it.label;
    reg.checked = checked;
    reg.enabled = !disabled;
    reg.kind = kind;
    reg.owner = owner;
    g_items.emplace(it.id, reg);
  }
  return menu;
}

// kind = tray|ctx: clears the lot. kind = menu: clears ONE window's items —
// the other windows' copies are still on screen and still theirs.
static void clear_registry_kind(const std::string& kind, GtkWindow* owner = nullptr) {
  for (auto it = g_items.begin(); it != g_items.end();) {
    if (it->second.kind == kind && (!owner || it->second.owner == owner))
      it = g_items.erase(it);
    else ++it;
  }
}

// (Re)build one window's bar from its effective spec: its own declaration if
// it made one, otherwise the app menu.
static void apply_menus(const std::string& winid) {
  GtkWindow* win = win_for(winid);
  WinMenu* wm = menu_for(winid);
  if (!win || !wm || !wm->bar) return;
  clear_registry_kind("menu", win);
  gtk_container_foreach(GTK_CONTAINER(wm->bar),
    [](GtkWidget* w, gpointer) { gtk_widget_destroy(w); }, nullptr);
  const std::vector<MenuSpec>& spec = wm->has_own ? wm->own : g_app_menu;
  for (const auto& m : spec) {
    GtkWidget* top = gtk_menu_item_new_with_label(m.title.c_str());
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(top),
                              build_gtk_menu(m.items, "menu", win, wm->accel));
    gtk_menu_shell_append(GTK_MENU_SHELL(wm->bar), top);
  }
  // chrome.menu:false keeps the widgets (so the accelerators above still
  // fire) and just doesn't show them.
  if (spec.empty() || !wm->visible) gtk_widget_hide(wm->bar);
  else gtk_widget_show_all(wm->bar);

  // The menu bar lives INSIDE the toplevel, and gtk_window_set_default_size
  // took the declared size as the whole window — so the first bar to appear
  // ate itself out of the page, and an app that asked for 1100x720 got a
  // 720-minus-a-bar-tall document on Linux only. `size` means the page's box
  // (same as win.setSize and getState), so hand it back.
  //
  // Once per window, and only while it is still exactly the size it was born
  // at: after the user has dragged an edge the size is theirs, not ours.
  // repay_page_box waits for the bar's allocation — on X11 one idle pass is
  // not enough and a too-early read loses the repayment forever.
  if (!wm->room_given && !spec.empty() && wm->visible) {
    wm->room_given = true;
    int want_w = g_width, want_h = g_height;
    if (SecWin* sw = sec_for(winid)) { want_w = sw->req_w; want_h = sw->req_h; }
    if (wm->born_w > 0) { want_w = wm->born_w; want_h = wm->born_h; }
    repay_page_box(winid, want_w, want_h, true);
  }
}

// The app menu changed: every window that hasn't overridden shows it.
static void apply_app_menu_everywhere() {
  for (const auto& id : menu_windows()) {
    WinMenu* wm = menu_for(id);
    if (wm && !wm->has_own) apply_menus(id);
  }
}

// winid empty = every window's copy of the id (what one shared macOS bar
// already did); otherwise just that window's.
static void menu_update(const std::string& rest, const std::string& winid = "") {
  auto f = split_tabs(rest);
  std::string id = tab_field(f, 0), label = tab_field(f, 1),
              checked = tab_field(f, 2), enabled = tab_field(f, 3);
  GtkWindow* only = winid.empty() ? nullptr : win_for(winid);
  if (!winid.empty() && !only) return;   // named a window that has since closed
  auto range = g_items.equal_range(id);
  for (auto it = range.first; it != range.second; ++it) {
    RegItem& reg = it->second;
    if (only && reg.owner != only) continue;
    if (!label.empty()) {
      reg.label = label;
      if (reg.widget) menu_item_set_text(reg.widget, label.c_str());
    }
    if (!checked.empty()) {
      reg.checked = checked == "1";
      if (reg.widget && GTK_IS_CHECK_MENU_ITEM(reg.widget)) {
        g_signal_handlers_block_matched(reg.widget, G_SIGNAL_MATCH_FUNC, 0, 0,
          nullptr, (gpointer)on_menu_item_activate, nullptr);
        gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(reg.widget), reg.checked);
        g_signal_handlers_unblock_matched(reg.widget, G_SIGNAL_MATCH_FUNC, 0, 0,
          nullptr, (gpointer)on_menu_item_activate, nullptr);
      }
    }
    if (!enabled.empty()) {
      reg.enabled = enabled == "1";
      if (reg.widget) gtk_widget_set_sensitive(reg.widget, reg.enabled);
    }
  }
  // the stored context-menu spec too: the next right-click builds from it
  std::function<void(std::vector<MenuItemSpec>&)> patch =
    [&](std::vector<MenuItemSpec>& items) {
      for (auto& mi : items) {
        if (mi.submenu) { patch(mi.children); continue; }
        if (mi.id != id) continue;
        if (!label.empty()) mi.label = label;
        std::string fl;
        bool c = checked.empty() ? mi.flags.find('c') != std::string::npos : checked == "1";
        bool d = enabled.empty() ? mi.flags.find('d') != std::string::npos : enabled == "0";
        if (c) fl += 'c';
        if (d) fl += 'd';
        mi.flags = fl;
      }
    };
  patch(g_ctx_items);
  // Menu bars are REBUILT from their stored specs (a window opening later,
  // MENURESET, a chrome.menu toggle) — patch those too or the update
  // evaporates on the next apply_menus. App-wide: the app menu and every
  // window's override, mirroring the widget walk above. Per-window: only
  // that window's own spec — an inheriting window has no spec of its own,
  // and writing through to the app menu would move every other window too.
  auto patch_spec = [&](std::vector<MenuSpec>& spec) {
    for (auto& m : spec) patch(m.items);
  };
  if (winid.empty()) {
    patch_spec(g_app_menu);
    for (const auto& wid : menu_windows())
      if (WinMenu* wm = menu_for(wid); wm && wm->has_own) patch_spec(wm->own);
  } else if (WinMenu* wm = menu_for(winid); wm && wm->has_own) {
    patch_spec(wm->own);
  }
}

// ------------------------------------------------------------------ tray ----

#ifdef TINYJS_APPINDICATOR
static AppIndicator* g_indicator = nullptr;
static GtkWidget* g_tray_menu = nullptr;
#endif

static void apply_tray() {
#ifdef TINYJS_APPINDICATOR
  clear_registry_kind("tray");
  if (!g_indicator) {
    g_indicator = app_indicator_new(
        (g_app_id.empty() ? "tinyjs-app" : g_app_id).c_str(),
        "application-default-icon", APP_INDICATOR_CATEGORY_APPLICATION_STATUS);
  }
  // Icon: a png path (theme-path trick), or the default app icon.
  const std::string& icon = g_build_tray.icon;
  if (!icon.empty() && icon[0] == '/' && file_exists(icon)) {
    char* dir = g_path_get_dirname(icon.c_str());
    char* base = g_path_get_basename(icon.c_str());
    std::string name = base;
    size_t dot = name.rfind('.');
    if (dot != std::string::npos) name = name.substr(0, dot);
    app_indicator_set_icon_theme_path(g_indicator, dir);
    app_indicator_set_icon_full(g_indicator, name.c_str(),
        g_build_tray.tooltip.empty() ? g_app_name.c_str() : g_build_tray.tooltip.c_str());
    g_free(dir);
    g_free(base);
  } else {
    // sf:/emoji:/missing → an icon file the app ships, else a generic glyph
    const char* env_icon = getenv("TINYJS_ICON");
    if (env_icon && *env_icon && file_exists(env_icon)) {
      char* dir = g_path_get_dirname(env_icon);
      char* base = g_path_get_basename(env_icon);
      std::string name = base;
      size_t dot = name.rfind('.');
      if (dot != std::string::npos) name = name.substr(0, dot);
      app_indicator_set_icon_theme_path(g_indicator, dir);
      app_indicator_set_icon_full(g_indicator, name.c_str(), g_app_name.c_str());
      g_free(dir);
      g_free(base);
    } else {
      app_indicator_set_icon_full(g_indicator, "application-default-icon",
                                  g_app_name.c_str());
    }
  }
  if (!g_build_tray.title.empty()) {
    app_indicator_set_label(g_indicator, g_build_tray.title.c_str(), nullptr);
  } else {
    app_indicator_set_label(g_indicator, "", nullptr);
  }
  // AppIndicator/SNI can only open a menu on click (no bare-click events), so
  // an empty menu — or primary-action mode — gets a synthetic first item that
  // emits TRAYCLICK.
  std::vector<MenuItemSpec> items = g_build_tray.items;
  if (items.empty() || g_build_tray.primary) {
    MenuItemSpec open;
    open.id = "\ttrayclick";  // internal marker (tabs can't appear in real ids)
    open.label = g_build_tray.title.empty()
        ? (g_build_tray.tooltip.empty() ? "Open" : g_build_tray.tooltip)
        : g_build_tray.title;
    MenuItemSpec sep;
    sep.separator = true;
    if (!items.empty()) items.insert(items.begin(), sep);
    items.insert(items.begin(), open);
  }
  GtkWidget* menu = gtk_menu_new();
  for (const auto& it : items) {
    if (!it.role.empty()) continue;  // stock editing items: no text to edit here
    if (it.separator) {
      gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
      continue;
    }
    if (it.submenu) {
      GtkWidget* mi = gtk_menu_item_new_with_label(it.label.c_str());
      gtk_menu_item_set_submenu(GTK_MENU_ITEM(mi), build_gtk_menu(it.children, "tray"));
      gtk_menu_shell_append(GTK_MENU_SHELL(menu), mi);
      continue;
    }
    if (it.id == "\ttrayclick") {
      GtkWidget* mi = gtk_menu_item_new_with_label(it.label.c_str());
      g_signal_connect(mi, "activate",
        G_CALLBACK(+[](GtkMenuItem*, gpointer) { pipe_write_line("TRAYCLICK"); }),
        nullptr);
      gtk_menu_shell_append(GTK_MENU_SHELL(menu), mi);
      continue;
    }
    bool checked = it.flags.find('c') != std::string::npos;
    bool disabled = it.flags.find('d') != std::string::npos;
    GtkWidget* mi = gtk_check_menu_item_new_with_label(it.label.c_str());
    gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(mi), checked);
    gtk_widget_set_sensitive(mi, !disabled);
    g_signal_connect_data(mi, "activate", G_CALLBACK(on_menu_item_activate),
      g_strdup(("tray:" + it.id).c_str()),
      [](gpointer data, GClosure*) { g_free(data); }, (GConnectFlags)0);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), mi);
    RegItem reg;
    reg.widget = mi;
    reg.label = it.label;
    reg.checked = checked;
    reg.enabled = !disabled;
    reg.kind = "tray";
    g_items.emplace(it.id, reg);
  }
  gtk_widget_show_all(menu);
  // Take our own reference on the new menu (menus are created floating), then
  // release the one we held on the menu it replaces. Destroying the old menu
  // outright is a use-after-free: app_indicator_set_menu() already unrefs the
  // menu it displaces, so by this point the widget can be finalized — which
  // showed up as Gtk-CRITICAL GTK_IS_WIDGET assertions on every tray repaint
  // and killed apps that repaint the tray on a ticker (worldclock, 1s).
  g_object_ref_sink(menu);
  app_indicator_set_menu(g_indicator, GTK_MENU(menu));
  if (g_tray_menu) g_object_unref(g_tray_menu);
  g_tray_menu = menu;
  app_indicator_set_status(g_indicator, APP_INDICATOR_STATUS_ACTIVE);
#endif
}

static void remove_tray() {
#ifdef TINYJS_APPINDICATOR
  clear_registry_kind("tray");
  if (g_indicator) app_indicator_set_status(g_indicator, APP_INDICATOR_STATUS_PASSIVE);
#endif
}

// --------------------------------------------------------------- dialogs ----

// Put back the line breaks the bridge escaped for a dialog's detail text (the
// wire is newline-delimited, so they can't travel raw). "\\n" is a literal
// backslash followed by n, not a break — the bridge doubled those first.
static std::string unescape_lines(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '\\' && i + 1 < s.size()) {
      if (s[i + 1] == 'n') { out += '\n'; i++; continue; }
      if (s[i + 1] == '\\') { out += '\\'; i++; continue; }
    }
    out += s[i];
  }
  return out;
}

static std::string downloads_dir();

// gtk_dialog_run only maps the panel — no timestamp — so on X11 Mutter's
// focus-stealing prevention refuses it whenever another app has had input
// since ours did: a "<app> is ready" notice, the panel placed beside the
// focused window rather than over it. A windowless app (tray menu, hotkey)
// hits that every time — seen on GNOME 46 under XWayland from a tray action.
// present_now's server timestamp is the same cure as #89. Wayland is left
// alone: it already raised these panels, and an untokened present there is
// what earns the notice.
static void present_dialog_x11(GtkWindow* win) {
#ifdef GDK_WINDOWING_X11
  if (GDK_IS_X11_DISPLAY(gtk_widget_get_display(GTK_WIDGET(win))))
    present_now(win);
#endif
}

// GtkFileChooserNative keeps its fallback GtkFileChooserDialog private (and
// with a portal there's no window of ours at all), so present it from an idle
// once gtk_native_dialog_run has shown it.
static gboolean present_file_chooser_x11(gpointer) {
  GList* tops = gtk_window_list_toplevels();
  for (GList* l = tops; l; l = l->next) {
    GtkWindow* w = GTK_WINDOW(l->data);
    if (GTK_IS_FILE_CHOOSER_DIALOG(w) && gtk_widget_get_visible(GTK_WIDGET(w)) &&
        !gtk_window_is_active(w))
      present_dialog_x11(w);
  }
  g_list_free(tops);
  return G_SOURCE_REMOVE;
}

static void test_autodlg_arm();  // the TINYJS_TEST_AUTODLG hook, below
static void do_dialog(const std::string& callid, const std::string& body) {
  auto f = split_tabs(body);
  std::string op = tab_field(f, 0);
  auto label_or = [](const std::string& s, const char* dflt) {
    return s.empty() ? std::string(dflt) : s;
  };

  if (op == "open" || op == "openmulti" || op == "dir" || op == "save") {
    GtkFileChooserAction action =
        op == "dir" ? GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER
      : op == "save" ? GTK_FILE_CHOOSER_ACTION_SAVE
      : GTK_FILE_CHOOSER_ACTION_OPEN;
    GtkFileChooserNative* dlg = gtk_file_chooser_native_new(
        g_app_name.c_str(), g_win, action, nullptr, nullptr);
    if (op == "openmulti") {
      gtk_file_chooser_set_select_multiple(GTK_FILE_CHOOSER(dlg), TRUE);
    }
    if (op == "save") {
      gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dlg), TRUE);
      // Field 2 (save): suggested file name (optional).
      std::string name = tab_field(f, 2);
      // Field 3: the #36 PDF consent panel starts in Downloads. Reply routing
      // (q<digits>) also serves app.dialog and must not choose the folder.
      if (tab_field(f, 3) == "downloads")
        gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dlg), downloads_dir().c_str());
      if (!name.empty())
        gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dlg), name.c_str());
    }
    // Field 1 (open/openmulti/save): comma-separated extensions from the
    // bridge, pre-normalized to lowercase. GTK patterns are case-sensitive,
    // so each extension gets a lowercase and an uppercase pattern. An "All
    // files" filter is always added so the filter never hard-hides the disk.
    std::string types = tab_field(f, 1);
    // Kept for the save arm's default extension: which filter the user has
    // selected, and the first declared extension (the one Windows'
    // SetDefaultExtension would append).
    GtkFileFilter* type_filter = nullptr;
    std::string first_ext;
    if (!types.empty() && op != "dir") {
      GtkFileFilter* filt = gtk_file_filter_new();
      std::string label;
      size_t start = 0;
      while (start <= types.size()) {
        size_t comma = types.find(',', start);
        std::string ext = types.substr(
            start, comma == std::string::npos ? std::string::npos
                                              : comma - start);
        if (!ext.empty()) {
          if (!label.empty()) label += ", ";
          else first_ext = ext;
          label += "*." + ext;
          gtk_file_filter_add_pattern(filt, ("*." + ext).c_str());
          std::string upper = ext;
          for (auto& c : upper) c = g_ascii_toupper(c);
          if (upper != ext)
            gtk_file_filter_add_pattern(filt, ("*." + upper).c_str());
        }
        if (comma == std::string::npos) break;
        start = comma + 1;
      }
      if (!label.empty()) {
        gtk_file_filter_set_name(filt, label.c_str());
        gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dlg), filt);
        type_filter = filt;
        GtkFileFilter* all = gtk_file_filter_new();
        gtk_file_filter_set_name(all, "All files");
        gtk_file_filter_add_pattern(all, "*");
        gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dlg), all);
      } else {
        g_object_ref_sink(filt);
        g_object_unref(filt);
      }
    }
    g_idle_add(present_file_chooser_x11, nullptr);
    // reaches the in-process chooser only (not the portal's, out of process)
    test_autodlg_arm();
    gint res = gtk_native_dialog_run(GTK_NATIVE_DIALOG(dlg));
    if (res != GTK_RESPONSE_ACCEPT) {
      reply_to_call(callid, 0, "null");
    } else if (op == "openmulti") {
      GSList* list = gtk_file_chooser_get_filenames(GTK_FILE_CHOOSER(dlg));
      std::string json = "[";
      bool any = false;
      for (GSList* l = list; l; l = l->next) {
        if (any) json += ",";
        json += json_escape((char*)l->data);
        any = true;
        g_free(l->data);
      }
      json += "]";
      g_slist_free(list);
      reply_to_call(callid, 0, json);
    } else {
      char* path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg));
      // saveFile({ types }) with a name typed without one: append the first
      // declared extension, the way Windows' SetDefaultExtension does. GTK has
      // no equivalent, so a bare "untitled-note" used to come back extensionless
      // off Windows — the same call, two different results (TODO-verify.md).
      // Only when the type filter is the one selected (pick "All files" and you
      // meant it), and only when there is no extension at all: a name that
      // already carries one, matching or not, is the user's business.
      // Caveat GTK forces on us: this lands AFTER the chooser's own overwrite
      // confirmation, which saw the extensionless name.
      std::string out = path ? path : "";
      if (path && op == "save" && type_filter && !first_ext.empty() &&
          gtk_file_chooser_get_filter(GTK_FILE_CHOOSER(dlg)) == type_filter) {
        const char* base = strrchr(path, '/');
        base = base ? base + 1 : path;
        if (!strchr(base, '.')) out += "." + first_ext;
      }
      reply_to_call(callid, 0, path ? json_escape(out.c_str()) : "null");
      g_free(path);
    }
    g_object_unref(dlg);
    return;
  }

  if (op == "alert" || op == "confirm") {
    std::string message = label_or(tab_field(f, 1), g_app_name.c_str());
    std::string detail = unescape_lines(tab_field(f, 2));
    std::string ok = label_or(tab_field(f, 3), "OK");
    std::string cancel = label_or(tab_field(f, 4), "Cancel");
    GtkWidget* dlg = gtk_message_dialog_new(g_win,
        GTK_DIALOG_MODAL,
        op == "alert" ? GTK_MESSAGE_INFO : GTK_MESSAGE_QUESTION,
        GTK_BUTTONS_NONE, "%s", message.c_str());
    if (!detail.empty()) {
      gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dlg), "%s",
                                               detail.c_str());
    }
    if (op == "confirm") {
      gtk_dialog_add_button(GTK_DIALOG(dlg), cancel.c_str(), GTK_RESPONSE_CANCEL);
    }
    gtk_dialog_add_button(GTK_DIALOG(dlg), ok.c_str(), GTK_RESPONSE_OK);
    gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_OK);
    present_dialog_x11(GTK_WINDOW(dlg));
    test_autodlg_arm();
    gint res = gtk_dialog_run(GTK_DIALOG(dlg));
    gtk_widget_destroy(dlg);
    if (op == "alert") reply_to_call(callid, 0, "true");
    else reply_to_call(callid, 0, res == GTK_RESPONSE_OK ? "true" : "false");
    return;
  }

  if (op == "prompt") {
    std::string message = label_or(tab_field(f, 1), g_app_name.c_str());
    std::string dflt = tab_field(f, 2);
    std::string ok = label_or(tab_field(f, 3), "OK");
    std::string cancel = label_or(tab_field(f, 4), "Cancel");
    GtkWidget* dlg = gtk_dialog_new_with_buttons(g_app_name.c_str(), g_win,
        GTK_DIALOG_MODAL, cancel.c_str(), GTK_RESPONSE_CANCEL,
        ok.c_str(), GTK_RESPONSE_OK, NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_OK);
    GtkWidget* content = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    GtkWidget* label = gtk_label_new(message.c_str());
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    GtkWidget* entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(entry), dflt.c_str());
    gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
    gtk_container_set_border_width(GTK_CONTAINER(content), 12);
    gtk_box_set_spacing(GTK_BOX(content), 8);
    gtk_box_pack_start(GTK_BOX(content), label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(content), entry, FALSE, FALSE, 0);
    gtk_widget_show_all(dlg);
    present_dialog_x11(GTK_WINDOW(dlg));
    test_autodlg_arm();
    gint res = gtk_dialog_run(GTK_DIALOG(dlg));
    std::string text = gtk_entry_get_text(GTK_ENTRY(entry));
    gtk_widget_destroy(dlg);
    reply_to_call(callid, 0, res == GTK_RESPONSE_OK ? json_escape(text) : "null");
    return;
  }

  reply_to_call(callid, 1, json_escape("unknown dialog op: " + op));
}

// ------------------------------------------------------------- clipboard ----

static int g_clip_count = 0;          // our own monotonically-increasing counter
static int g_clip_self_count = -1;    // count value produced by our own write
static bool g_clip_watching = false;
static std::string g_clip_image_tmp;  // materialized clipboard png

struct ClipData {
  std::string text, html, color;
  GdkPixbuf* image = nullptr;
  std::vector<std::string> uris;
};
static ClipData* g_clip_data = nullptr;

static void clip_get_func(GtkClipboard*, GtkSelectionData* sel, guint, gpointer data) {
  ClipData* d = (ClipData*)data;
  GdkAtom target = gtk_selection_data_get_target(sel);
  char* name = gdk_atom_name(target);
  std::string t = name ? name : "";
  g_free(name);
  if (t == "text/html" && !d->html.empty()) {
    gtk_selection_data_set(sel, target, 8, (const guchar*)d->html.data(),
                           d->html.size());
  } else if (t == "text/uri-list" && !d->uris.empty()) {
    std::vector<char*> arr;
    for (auto& u : d->uris) arr.push_back((char*)u.c_str());
    arr.push_back(nullptr);
    gtk_selection_data_set_uris(sel, arr.data());
  } else if ((t == "image/png" || t.rfind("image/", 0) == 0) && d->image) {
    gtk_selection_data_set_pixbuf(sel, d->image);
  } else if (!d->text.empty() || !d->color.empty()) {
    const std::string& s = d->text.empty() ? d->color : d->text;
    gtk_selection_data_set_text(sel, s.c_str(), s.size());
  }
}

static void clip_clear_func(GtkClipboard*, gpointer data) {
  ClipData* d = (ClipData*)data;
  if (d == g_clip_data) g_clip_data = nullptr;
  if (d->image) g_object_unref(d->image);
  delete d;
}

static void do_clipwrite(const std::string& rest) {
  auto f = split_tabs(rest);
  ClipData* d = new ClipData();
  d->text = wire_unescape(tab_field(f, 0));
  d->html = wire_unescape(tab_field(f, 1));
  std::string image = wire_unescape(tab_field(f, 2));
  d->color = wire_unescape(tab_field(f, 3));
  for (size_t i = 4; i < f.size(); i++) {
    std::string p = wire_unescape(f[i]);
    if (p.empty()) continue;
    char* uri = g_filename_to_uri(p.c_str(), nullptr, nullptr);
    if (uri) { d->uris.push_back(uri); g_free(uri); }
  }
  if (!image.empty()) {
    if (image.rfind("data:", 0) == 0) {
      size_t comma = image.find(',');
      if (comma != std::string::npos) image = image.substr(comma + 1);
    }
    if (image[0] == '/' || image.rfind("~/", 0) == 0) {
      std::string p = image[0] == '~' ? home_dir() + image.substr(1) : image;
      d->image = gdk_pixbuf_new_from_file(p.c_str(), nullptr);
    } else {
      gsize len = 0;
      guchar* bytes = g_base64_decode(image.c_str(), &len);
      if (bytes) {
        GInputStream* ms = g_memory_input_stream_new_from_data(bytes, len, g_free);
        d->image = gdk_pixbuf_new_from_stream(ms, nullptr, nullptr);
        g_object_unref(ms);
      }
    }
  }

  std::vector<GtkTargetEntry> targets;
  auto addT = [&](const char* name) {
    targets.push_back({(gchar*)name, 0, (guint)targets.size()});
  };
  if (!d->text.empty() || (!d->color.empty() && d->text.empty())) {
    addT("UTF8_STRING"); addT("text/plain;charset=utf-8"); addT("text/plain");
  }
  if (!d->html.empty()) addT("text/html");
  if (d->image) addT("image/png");
  if (!d->uris.empty()) addT("text/uri-list");
  if (targets.empty()) { clip_clear_func(nullptr, d); return; }

  GtkClipboard* cb = gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
  g_clip_data = d;
  gtk_clipboard_set_with_data(cb, targets.data(), targets.size(),
                              clip_get_func, clip_clear_func, d);
  gtk_clipboard_set_can_store(cb, nullptr, 0);
  g_clip_self_count = g_clip_count + 1;  // the owner-change about to fire is ours
}

static void on_clip_owner_change(GtkClipboard*, GdkEvent*, gpointer) {
  g_clip_count++;
  if (g_clip_watching) {
    bool self = g_clip_count == g_clip_self_count;
    pipe_write_line("CLIPCHANGE " + std::to_string(g_clip_count) + (self ? " 1" : " 0"));
  }
}

static std::string clipboard_json(bool count_only) {
  if (count_only) {
    return "{\"changeCount\":" + std::to_string(g_clip_count) + "}";
  }
  GtkClipboard* cb = gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
  std::string kind = "empty";
  std::string text_json = "null", html_json = "null", paths_json = "[]",
              image_json = "null", size_json = "null";

  gchar** uris = gtk_clipboard_wait_for_uris(cb);
  if (uris && uris[0]) {
    kind = "files";
    std::string arr = "[";
    bool any = false;
    for (int i = 0; uris[i]; i++) {
      char* p = g_filename_from_uri(uris[i], nullptr, nullptr);
      if (!p) continue;
      if (any) arr += ",";
      arr += json_escape(p);
      any = true;
      g_free(p);
    }
    arr += "]";
    paths_json = arr;
  }
  if (uris) g_strfreev(uris);

  gchar* text = gtk_clipboard_wait_for_text(cb);
  if (text) {
    text_json = json_escape(text);
    if (kind == "empty") kind = "text";
    g_free(text);
  }

  if (kind == "empty" || kind == "text") {
    GdkPixbuf* pix = gtk_clipboard_wait_for_image(cb);
    if (pix) {
      kind = "image";
      if (g_clip_image_tmp.empty()) {
        std::string td = private_tmp_dir();
        if (!td.empty()) g_clip_image_tmp = td + "/clip.png";
      }
      if (!g_clip_image_tmp.empty() &&
          gdk_pixbuf_save(pix, g_clip_image_tmp.c_str(), "png", nullptr, NULL)) {
        chmod(g_clip_image_tmp.c_str(), 0600);
        image_json = json_escape(g_clip_image_tmp);
        size_json = "{\"width\":" + std::to_string(gdk_pixbuf_get_width(pix)) +
                    ",\"height\":" + std::to_string(gdk_pixbuf_get_height(pix)) + "}";
      }
      g_object_unref(pix);
    }
  }

  GdkAtom html_atom = gdk_atom_intern("text/html", FALSE);
  GtkSelectionData* sel = gtk_clipboard_wait_for_contents(cb, html_atom);
  if (sel) {
    gint len = gtk_selection_data_get_length(sel);
    const guchar* raw = gtk_selection_data_get_data(sel);
    if (len > 0 && raw) {
      std::string html((const char*)raw, (size_t)len);
      // some sources hand over UTF-16LE — crude but effective detection
      if (len > 1 && raw[1] == 0) {
        std::string narrow;
        for (int i = 0; i + 1 < len; i += 2) if (raw[i]) narrow += (char)raw[i];
        html = narrow;
      }
      html_json = json_escape(html);
    }
    gtk_selection_data_free(sel);
  }

  return "{\"kind\":" + json_escape(kind) +
         ",\"changeCount\":" + std::to_string(g_clip_count) +
         ",\"text\":" + text_json + ",\"html\":" + html_json +
         ",\"paths\":" + paths_json + ",\"image\":" + image_json +
         ",\"imageSize\":" + size_json +
         ",\"color\":null,\"concealed\":false,\"sourceApp\":null,\"sourceURL\":null}";
}

// -------------------------------------------------------------- GET / win ---

static std::string win_state_json(const std::string& winid) {
  GtkWindow* win = win_for(winid);
  if (!win) return "null";
  bool main_win = (winid.empty() || winid == "main");
  SecWin* sec = main_win ? nullptr : g_secwins[winid];

  int x = 0, y = 0, w = 0, h = 0;
  gtk_window_get_position(win, &x, &y);
  // gtk_window_get_position() and gtk_window_move() disagree about which
  // origin they mean once a window is undecorated: on X11 the read came back
  // one frame-height above the value a move had just consumed, so an app that
  // read its own position and moved by a delta — which is what dragging is —
  // marched its window up the screen, 37px per grab under mutter. Ask GDK for
  // the WM frame's root-space top-left instead; it pairs exactly with the
  // gdk_window_move() the pos op uses. Not gdk_window_get_origin: with a
  // server-side frame that is the client area, 37px below where the move put
  // the frame, and set(get()) marched a DECORATED window down instead (#70
  // probe; rememberWindows moved it a title bar per launch). Undecorated, the
  // two agree.
  {
    GdkWindow* gwin = gtk_widget_get_window(GTK_WIDGET(win));
    if (gwin) gdk_window_get_root_origin(gwin, &x, &y);
  }
  // width/height are the CONTENT box — the webview, menu bar excluded — which
  // is what win.open's `size` and win.setSize mean, so set -> get round-trips.
  // x/y stay the toplevel's origin, because that is what setPosition takes.
  // `outer` is the footprint on screen: WM decorations (and the menu bar) in.
  // Frame extents come from the WM, so on Wayland — where there is no server-
  // side frame to ask about — expect it to equal the toplevel rect.
  gtk_window_get_size(win, &w, &h);
  int outer_w = w, outer_h = h;
  {
    GdkWindow* gwin = gtk_widget_get_window(GTK_WIDGET(win));
    GdkRectangle ext = {0, 0, 0, 0};
    if (gwin) {
      gdk_window_get_frame_extents(gwin, &ext);
      if (ext.width > 0 && ext.height > 0) { outer_w = ext.width; outer_h = ext.height; }
    }
  }
  h -= menubar_height(winid);
  GdkWindowState st = g_winstate.count(win) ? g_winstate[win] : (GdkWindowState)0;
  bool fullscreen = st & GDK_WINDOW_STATE_FULLSCREEN;
  bool minimized = st & GDK_WINDOW_STATE_ICONIFIED;
  bool ontop = st & GDK_WINDOW_STATE_ABOVE;
  bool visible = gtk_widget_get_visible(GTK_WIDGET(win));
  bool focused = gtk_window_is_active(win);
  bool resizable = !win_fixed(winid);

  GdkDisplay* d = gdk_display_get_default();
  GdkWindow* gw = gtk_widget_get_window(GTK_WIDGET(win));
  GdkMonitor* m = monitor_for(d, gw);
  GdkRectangle geo = {0, 0, 0, 0};
  int scale = 1;
  if (m) { gdk_monitor_get_geometry(m, &geo); scale = gdk_monitor_get_scale_factor(m); }

  bool frame = main_win ? g_chrome_frame : (sec ? sec->frame : true);
  // GTK has no per-window control of the WM's min/max/close buttons, so the
  // windowControls is applied through gtk_window_set_deletable and the MWM
  // hint above; neither can be read back, so getState reports null rather
  // than echoing the request as though the WM had honoured it.
  bool traffic = true;
  (void)traffic;
  bool transparent = main_win ? g_chrome_transparent : (sec ? sec->transparent : false);
  std::string vib = main_win ? g_chrome_vibrancy : (sec ? sec->vibrancy : "");
  bool square = main_win ? g_chrome_square : (sec ? sec->square : false);
  bool first = main_win ? g_chrome_first_mouse : (sec ? sec->first_mouse : false);
  std::string level = main_win ? g_level : (sec ? sec->level : "normal");
  bool clickthrough = main_win ? g_click_through : (sec ? sec->click_through : false);

  auto b = [](bool v) { return v ? "true" : "false"; };
  return std::string("{") +
    "\"x\":" + std::to_string(x) + ",\"y\":" + std::to_string(y) +
    ",\"width\":" + std::to_string(w) + ",\"height\":" + std::to_string(h) +
    ",\"outer\":{\"width\":" + std::to_string(outer_w) +
    ",\"height\":" + std::to_string(outer_h) + "}" +
    ",\"fullscreen\":" + b(fullscreen) + ",\"minimized\":" + b(minimized) +
    ",\"visible\":" + b(visible) + ",\"focused\":" + b(focused) +
    ",\"alwaysOnTop\":" + b(ontop) + ",\"resizable\":" + b(resizable) +
    ",\"clickThrough\":" + b(clickthrough) + ",\"level\":" + json_escape(level) +
    ",\"allSpaces\":" + b(main_win ? g_all_spaces : (st & GDK_WINDOW_STATE_STICKY)) +
    ",\"chrome\":{\"frame\":" + b(frame) + // Unlike macOS we cannot read the buttons back: the WM owns them and may
  // have ignored the MWM hint entirely. Reporting the request would be the
  // same lie this key had before, so report "unknown".
  ",\"windowControls\":null" +
    ",\"transparent\":" + b(transparent) +
    ",\"vibrancy\":" + (vib.empty() ? "null" : json_escape(vib)) +
    ",\"squareCorners\":" + b(square) + ",\"acceptsFirstMouse\":" + b(first) + "}" +
    ",\"canPosition\":" + b(on_x11()) +
    ",\"screen\":{\"width\":" + std::to_string(geo.width) +
    ",\"height\":" + std::to_string(geo.height) +
    ",\"scale\":" + std::to_string(scale) + "}," +
    window_screen_fields(d, m, x, y, w, h) + "}";
}

// --- opt-in outside-the-window cursor tracking: state ------------------------
// Wayland only tells us where the pointer is while it's over our own surface.
// MOUSETRACK (the portal + PipeWire plumbing lives with the other portals
// below) arms the ScreenCast portal's cursor-metadata stream, which feeds
// these atomics with REAL global coords from its own thread; unarmed they
// stay false/zero and mouse_json keeps the plain on-surface behavior.
static std::atomic<bool> g_mt_active{false};
static std::atomic<bool> g_mt_have{false};       // ≥1 cursor fix received
static std::atomic<int> g_mt_px{0}, g_mt_py{0};  // global, logical coords
struct MtCalib { int ox = 0, oy = 0; bool ok = false; };
static std::map<std::string, MtCalib> g_mt_calib;  // winid -> real window origin
static bool mt_on() { return g_mt_active.load() && g_mt_have.load(); }

static std::string mouse_json(const std::string& winid) {
  GdkDisplay* d = gdk_display_get_default();
  GdkSeat* seat = gdk_display_get_default_seat(d);
  GdkDevice* pointer = seat ? gdk_seat_get_pointer(seat) : nullptr;
  int gx = 0, gy = 0;
  if (pointer) gdk_device_get_position(pointer, nullptr, &gx, &gy);

  std::string winpart = "null";
  WebKitWebView* wv = wv_for(winid);
  if (wv) {
    GdkWindow* gw = gtk_widget_get_window(GTK_WIDGET(wv));
    if (gw) {
      int ox = 0, oy = 0;
      gdk_window_get_origin(gw, &ox, &oy);
      int rx = gx - ox, ry = gy - oy;
      int w = gdk_window_get_width(gw), h = gdk_window_get_height(gw);
      bool inside = rx >= 0 && ry >= 0 && rx < w && ry < h;
      // A hidden window can't contain the cursor — and GDK never clears its
      // Wayland pointer focus on unmap, so the probe below misses this case.
      if (inside && !gdk_window_is_viewable(gw)) inside = false;
      // Wayland freezes get_position at the last on-surface coords once the
      // cursor leaves the app, which leaves the bounds check stuck true. The
      // surface-under-pointer probe still knows the truth (NULL = not over
      // any of our windows, another toplevel = not this one), so let it veto.
      GdkWindow* under = (!on_x11() && pointer)
          ? gdk_device_get_window_at_position(pointer, nullptr, nullptr) : nullptr;
      bool over_this = under &&
          gdk_window_get_toplevel(under) == gdk_window_get_toplevel(gw);
      if (inside && !on_x11() && !over_this) inside = false;
      if (!on_x11() && mt_on()) {
        // While the cursor is over this window both coordinate systems are
        // live, which pins down the window's REAL origin (Wayland never says
        // where a window is). Off the window, that calibration turns the
        // portal's global fix into window-relative coords — it only goes
        // stale if the window moves while the cursor is away, and the next
        // hover re-pins it.
        if (over_this) {
          g_mt_calib[winid] = { g_mt_px.load() - rx, g_mt_py.load() - ry, true };
        } else {
          auto c = g_mt_calib.find(winid);
          if (c != g_mt_calib.end() && c->second.ok) {
            rx = g_mt_px.load() - c->second.ox;
            ry = g_mt_py.load() - c->second.oy;
          }
        }
      }
      if (on_x11() && g_getenv("WAYLAND_DISPLAY") && mt_on()) {
        // XWayland: X pointer coords freeze whenever the cursor is over a
        // native Wayland surface (the xeyes problem), but window origins ARE
        // real in X space — with the portal armed, its global fix maps to
        // window-relative directly, no calibration needed.
        rx = g_mt_px.load() - ox;
        ry = g_mt_py.load() - oy;
        inside = rx >= 0 && ry >= 0 && rx < w && ry < h &&
                 gdk_window_is_viewable(gw);
      }
      winpart = "{\"x\":" + std::to_string(rx) + ",\"y\":" + std::to_string(ry) +
                ",\"inside\":" + (inside ? "true" : "false") + "}";
    }
  }

  if (mt_on() && (!on_x11() || g_getenv("WAYLAND_DISPLAY"))) {
    gx = g_mt_px.load();   // portal coords beat frozen ones (Wayland AND XWayland)
    gy = g_mt_py.load();
  }
  GdkMonitor* m = gdk_display_get_monitor_at_point(d, gx, gy);
  if (!m) m = monitor_for(d, nullptr);   // Wayland hides the pointer: 0,0 may match nothing
  GdkRectangle geo = {0, 0, 0, 0};
  int scale = 1;
  if (m) { gdk_monitor_get_geometry(m, &geo); scale = gdk_monitor_get_scale_factor(m); }

  return "{\"x\":" + std::to_string(gx) + ",\"y\":" + std::to_string(gy) +
         ",\"window\":" + winpart +
         ",\"screen\":{\"id\":" + std::to_string(m ? monitor_index(d, m) : 0) +
         ",\"x\":" + std::to_string(geo.x) +
         ",\"y\":" + std::to_string(geo.y) +
         ",\"width\":" + std::to_string(geo.width) +
         ",\"height\":" + std::to_string(geo.height) +
         ",\"scale\":" + std::to_string(scale) + "}}";
}

static std::string screens_json() {
  GdkDisplay* d = gdk_display_get_default();
  int n = gdk_display_get_n_monitors(d);
  std::string out = "[";
  for (int i = 0; i < n; i++) {
    GdkMonitor* m = gdk_display_get_monitor(d, i);
    GdkRectangle geo, wa;
    gdk_monitor_get_geometry(m, &geo);
    gdk_monitor_get_workarea(m, &wa);
    int sc = gdk_monitor_get_scale_factor(m);
    const char* model = gdk_monitor_get_model(m);
    auto num = [](long v) { return std::to_string(v); };
    if (i) out += ",";
    out += "{\"id\":" + num(i) +
           ",\"uid\":" + json_escape(monitor_uid(d, i)) +
           ",\"name\":" + (model ? json_escape(model) : "null") +
           ",\"x\":" + num(geo.x) + ",\"y\":" + num(geo.y) +
           ",\"width\":" + num(geo.width) + ",\"height\":" + num(geo.height) +
           ",\"visible\":{\"x\":" + num(wa.x) + ",\"y\":" + num(wa.y) +
           ",\"width\":" + num(wa.width) + ",\"height\":" + num(wa.height) + "}" +
           ",\"scale\":" + num(sc) +
           ",\"primary\":" + (gdk_monitor_is_primary(m) ? "true" : "false") +
           ",\"internal\":" + (monitor_internal(d, i) ? "true" : "false") +
           ",\"pixels\":{\"width\":" + num((long)geo.width * sc) +
           ",\"height\":" + num((long)geo.height * sc) +
           ",\"visible\":{\"x\":" + num((long)(wa.x - geo.x) * sc) +
           ",\"y\":" + num((long)(wa.y - geo.y) * sc) +
           ",\"width\":" + num((long)wa.width * sc) +
           ",\"height\":" + num((long)wa.height * sc) + "}}}";
  }
  out += "]";
  return out;
}

static std::string battery_json() {
  GDir* dir = g_dir_open("/sys/class/power_supply", 0, nullptr);
  if (!dir) return "null";
  std::string bat;
  const char* name;
  while ((name = g_dir_read_name(dir))) {
    if (g_str_has_prefix(name, "BAT")) { bat = std::string("/sys/class/power_supply/") + name; break; }
  }
  g_dir_close(dir);
  if (bat.empty()) return "null";
  auto readf = [](const std::string& p) -> std::string {
    gchar* data = nullptr;
    if (!g_file_get_contents(p.c_str(), &data, nullptr, nullptr)) return "";
    std::string s = data;
    g_free(data);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    return s;
  };
  std::string cap = readf(bat + "/capacity");
  std::string status = readf(bat + "/status");
  bool charging = status == "Charging";
  bool plugged = charging || status == "Full" || status == "Not charging";
  return "{\"percent\":" + (cap.empty() ? "null" : cap) +
         ",\"charging\":" + (charging ? "true" : "false") +
         ",\"plugged\":" + (plugged ? "true" : "false") +
         ",\"minutesRemaining\":null}";
}

static std::string idle_json();  // fwd (D-Bus)

// "de_AT.UTF-8" -> "de-AT", "sr_RS@latin" -> "sr-Latn-RS", "C" -> "".
static std::string bcp47(std::string s) {
  std::string mod;
  size_t i = s.find('@');
  if (i != std::string::npos) { mod = s.substr(i + 1); s.resize(i); }
  if ((i = s.find('.')) != std::string::npos) s.resize(i);
  if (s.empty() || s == "C" || s == "POSIX") return "";
  for (char& c : s) if (c == '_') c = '-';
  const char* script = mod == "latin" ? "-Latn" : mod == "cyrillic" ? "-Cyrl"
                     : mod == "devanagari" ? "-Deva" : nullptr;
  if (script) s.insert(std::min(s.find('-'), s.size()), script);
  else if (mod == "valencia") s += "-valencia";
  return s;
}

static std::string time_zone() {
  auto name = [](std::string s) -> std::string {
    size_t i = s.find("zoneinfo/");
    if (i != std::string::npos) s = s.substr(i + 9);
    for (const char* p : {"posix/", "right/"}) if (s.rfind(p, 0) == 0) s = s.substr(6);
    for (char c : s) if (!isalnum((unsigned char)c) && !strchr("/_+-", c)) return "";
    return s;
  };
  const char* env = getenv("TZ");
  if (env && *env == ':') env++;
  if (env && *env) {
    std::string n = name(env);
    if (!n.empty() && n[0] != '/') return n;
  }
  char real[PATH_MAX];
  if (realpath("/etc/localtime", real) && strstr(real, "zoneinfo/")) return name(real);
  std::ifstream f("/etc/timezone");   // Debian, where localtime can be a copy
  std::string line;
  if (f && std::getline(f, line) && !(line = name(line)).empty()) return line;
  return "UTC";
}

// GET locale. The settings are these variables here: the desktop turns what the
// user picks into them at login. GLib knows the order they go in.
static std::string locale_json() {
  std::vector<std::string> langs;
  for (const gchar* const* p = g_get_language_names(); *p; p++) {
    std::string l = bcp47(*p);
    if (!l.empty() && std::find(langs.begin(), langs.end(), l) == langs.end()) langs.push_back(l);
  }
  if (langs.empty()) langs.push_back("en");
  std::string list;
  for (auto& l : langs) list += (list.empty() ? "" : ",") + json_escape(l);
  // The region is the formats' one: LANG can say en_US on a German's computer.
  std::string region = "null";
  for (const char* var : {"LC_ALL", "LC_TIME", "LANG"}) {
    const char* v = getenv(var);
    if (!v || !*v) continue;
    const char* u = strchr(v, '_');
    if (u && isalpha((unsigned char)u[1]) && isalpha((unsigned char)u[2]) && !isalnum((unsigned char)u[3]))
      region = json_escape(std::string(u + 1, 2));
    break;
  }
  return "{\"language\":" + json_escape(langs[0]) + ",\"languages\":[" + list + "],\"system\":[" + list +
         "],\"region\":" + region + ",\"timeZone\":" + json_escape(time_zone()) + "}";
}

static void answer_get(const std::string& qid, const std::string& what) {
  if (what == "windows") {
    std::string out = g_win ? "[\"main\"" : "[";
    for (auto& kv : g_secwins) out += (out.size() > 1 ? "," : "") + json_escape(kv.first);
    out += "]";
    send_got(qid, out);
  } else if (what == "win" || what.rfind("win:", 0) == 0) {
    send_got(qid, win_state_json(what == "win" ? "main" : what.substr(4)));
  } else if (what == "mouse" || what.rfind("mouse:", 0) == 0) {
    send_got(qid, mouse_json(what == "mouse" ? "main" : what.substr(6)));
  } else if (what == "fgscreen") {
    // the monitor of the focused window of ANY app: _NET_ACTIVE_WINDOW on
    // X11; Wayland keeps other clients' windows private -> null
    std::string out = "null";
    GdkDisplay* d = gdk_display_get_default();
    if (d && on_x11()) {
G_GNUC_BEGIN_IGNORE_DEPRECATIONS
      GdkWindow* aw = gdk_screen_get_active_window(gdk_display_get_default_screen(d));
G_GNUC_END_IGNORE_DEPRECATIONS
      if (aw) {
        out = std::to_string(monitor_index(d, gdk_display_get_monitor_at_window(d, aw)));
        g_object_unref(aw);
      }
    }
    send_got(qid, out);
  } else if (what == "screens") {
    send_got(qid, screens_json());
  } else if (what == "clipboard") {
    send_got(qid, clipboard_json(false));
  } else if (what == "clipboard:count") {
    send_got(qid, clipboard_json(true));
  } else if (what == "idle") {
    send_got(qid, idle_json());
  } else if (what == "battery") {
    send_got(qid, battery_json());
  } else if (what == "locale") {
    send_got(qid, locale_json());
  } else if (what == "frontmost") {
    send_got(qid, "null");
  } else if (what == "traypos") {
    send_got(qid, "null");  // SNI does not expose icon geometry
  } else if (what.rfind("item:", 0) == 0 || what.rfind("item@", 0) == 0) {
    // item:<id> — any copy (tray/context items live here too). item@<win>:<id>
    // — that window's copy. Window ids don't contain ':' (win.open picks
    // them), so the first colon after '@' ends the window name.
    std::string id = what.substr(5);
    GtkWindow* only = nullptr;
    if (what[4] == '@') {
      size_t colon = id.find(':');
      only = win_for(colon == std::string::npos ? id : id.substr(0, colon));
      id = colon == std::string::npos ? "" : id.substr(colon + 1);
    }
    const RegItem* found = nullptr;
    auto range = g_items.equal_range(id);
    for (auto it = range.first; it != range.second && !found; ++it)
      if (!only || it->second.owner == only) found = &it->second;
    // a context item before its first right-click: only the spec has it
    RegItem spec;
    std::function<const MenuItemSpec*(const std::vector<MenuItemSpec>&)> find =
      [&](const std::vector<MenuItemSpec>& items) -> const MenuItemSpec* {
        for (const auto& mi : items) {
          if (mi.submenu) { if (auto c = find(mi.children)) return c; continue; }
          if (!mi.separator && mi.role.empty() && mi.id == id) return &mi;
        }
        return nullptr;
      };
    if (!found && !only && g_ctx_custom)
      if (const MenuItemSpec* mi = find(g_ctx_items)) {
        spec.label = mi->label;
        spec.checked = mi->flags.find('c') != std::string::npos;
        spec.enabled = mi->flags.find('d') == std::string::npos;
        found = &spec;
      }
    if (!found) { send_got(qid, "{\"exists\":false}"); return; }
    send_got(qid, "{\"exists\":true,\"label\":" + json_escape(found->label) +
                  ",\"checked\":" + (found->checked ? "true" : "false") +
                  ",\"enabled\":" + (found->enabled ? "true" : "false") + "}");
  } else {
    send_got(qid, "null");
  }
}

// ------------------------------------------------------------------ D-Bus ---

static GDBusConnection* session_bus() {
  static GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, nullptr);
  return bus;
}

// ---- Unity LauncherEntry: badge count + progress on the launcher icon ------
// A session-bus SIGNAL (not a method call), so there is nothing to connect to
// and nothing to fail: KDE Plasma, Ubuntu's Dock and Dash-to-Dock listen for
// it, vanilla GNOME Shell doesn't, and where nobody listens the signal is just
// dropped. Both properties ride the same Update, so they're kept as state here
// and re-sent together.
static long g_badge_count = 0;
static bool g_badge_visible = false;
static double g_launch_progress = -1.0;  // <0 = no bar

static void unity_launcher_update() {
  GDBusConnection* bus = session_bus();
  if (!bus || g_app_id.empty()) return;

  GVariantBuilder props;
  g_variant_builder_init(&props, G_VARIANT_TYPE("a{sv}"));
  g_variant_builder_add(&props, "{sv}", "count",
                        g_variant_new_int64(g_badge_count));
  g_variant_builder_add(&props, "{sv}", "count-visible",
                        g_variant_new_boolean(g_badge_visible));
  g_variant_builder_add(&props, "{sv}", "progress",
                        g_variant_new_double(g_launch_progress < 0.0
                                                 ? 0.0
                                                 : g_launch_progress));
  g_variant_builder_add(&props, "{sv}", "progress-visible",
                        g_variant_new_boolean(g_launch_progress >= 0.0));

  // The app is addressed by its .desktop id — the same file the bridge writes
  // into ~/.local/share/applications on first run.
  std::string uri = "application://" + g_app_id + ".desktop";
  // Any stable object path works; deriving it from the id is what Unity did.
  std::string path = "/com/canonical/unity/launcherentry/" +
                     std::to_string((unsigned long)g_str_hash(uri.c_str()));

  g_dbus_connection_emit_signal(
      bus, nullptr, path.c_str(), "com.canonical.Unity.LauncherEntry", "Update",
      g_variant_new("(sa{sv})", uri.c_str(), &props), nullptr);
}

static GDBusConnection* system_bus() {
  static GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, nullptr);
  return bus;
}

// seconds since last user input: GNOME Mutter IdleMonitor (ms); fallback 0
static std::string idle_json() {
  double seconds = 0;
  GDBusConnection* bus = session_bus();
  if (bus) {
    GVariant* r = g_dbus_connection_call_sync(bus,
        "org.gnome.Mutter.IdleMonitor", "/org/gnome/Mutter/IdleMonitor/Core",
        "org.gnome.Mutter.IdleMonitor", "GetIdletime", nullptr,
        G_VARIANT_TYPE("(t)"), G_DBUS_CALL_FLAGS_NONE, 500, nullptr, nullptr);
    if (r) {
      guint64 ms = 0;
      g_variant_get(r, "(t)", &ms);
      seconds = ms / 1000.0;
      g_variant_unref(r);
    }
  }
  char buf[64];
  snprintf(buf, sizeof buf, "{\"seconds\":%.1f}", seconds);
  return buf;
}

// --- notifications: org.freedesktop.Notifications ---------------------------

static std::map<guint32, std::string> g_notif_ids;  // dbus id -> app notify id
static std::map<guint32, std::vector<std::string>> g_notif_actions;
static bool g_notif_signals_wired = false;

static void wire_notification_signals() {
  if (g_notif_signals_wired) return;
  GDBusConnection* bus = session_bus();
  if (!bus) return;
  g_notif_signals_wired = true;
  g_dbus_connection_signal_subscribe(bus, "org.freedesktop.Notifications",
      "org.freedesktop.Notifications", "ActionInvoked",
      "/org/freedesktop/Notifications", nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
      [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*,
         GVariant* params, gpointer) {
        guint32 nid = 0;
        const gchar* action = nullptr;
        g_variant_get(params, "(u&s)", &nid, &action);
        auto it = g_notif_ids.find(nid);
        if (it == g_notif_ids.end() || !action) return;
        if (!strcmp(action, "default")) {
          pipe_write_line("NOTIFYCLICK " + wire_escape(it->second));
        } else {
          pipe_write_line("NOTIFYACTION " + wire_escape(it->second) + "\t" + wire_escape(action) + "\t");
        }
      }, nullptr, nullptr);
  g_dbus_connection_signal_subscribe(bus, "org.freedesktop.Notifications",
      "org.freedesktop.Notifications", "NotificationClosed",
      "/org/freedesktop/Notifications", nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
      [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*,
         GVariant* params, gpointer) {
        guint32 nid = 0, reason = 0;
        g_variant_get(params, "(uu)", &nid, &reason);
        g_notif_ids.erase(nid);
        g_notif_actions.erase(nid);
      }, nullptr, nullptr);
}

// crude extraction of "id" and "title" string fields from the actions JSON
// (avoids a JSON parser dependency; the bridge emits compact well-formed JSON)
static std::vector<std::pair<std::string, std::string>> parse_actions(const std::string& json) {
  std::vector<std::pair<std::string, std::string>> out;
  size_t pos = 0;
  auto find_str = [&](const std::string& key, size_t from, size_t to) -> std::string {
    std::string needle = "\"" + key + "\":";
    size_t k = json.find(needle, from);
    if (k == std::string::npos || k > to) return "";
    size_t q1 = json.find('"', k + needle.size());
    if (q1 == std::string::npos) return "";
    std::string val;
    for (size_t i = q1 + 1; i < json.size(); i++) {
      if (json[i] == '\\' && i + 1 < json.size()) { val += json[++i]; continue; }
      if (json[i] == '"') break;
      val += json[i];
    }
    return val;
  };
  while ((pos = json.find('{', pos)) != std::string::npos) {
    size_t end = json.find('}', pos);
    if (end == std::string::npos) break;
    std::string id = find_str("id", pos, end);
    std::string title = find_str("title", pos, end);
    if (!id.empty()) out.push_back({id, title.empty() ? id : title});
    pos = end + 1;
  }
  return out;
}

static void do_notify(const std::string& rest) {
  wire_notification_signals();
  auto f = split_tabs(rest);
  std::string nid = tab_field(f, 0);
  std::string title = tab_field(f, 1);
  std::string body = tab_field(f, 2);
  std::string subtitle = tab_field(f, 3);
  bool sound = tab_field(f, 4) == "1";
  std::string actions_json = wire_unescape(tab_field(f, 5));
  if (!subtitle.empty()) body = subtitle + "\n" + body;

  GVariantBuilder actions;
  g_variant_builder_init(&actions, G_VARIANT_TYPE("as"));
  g_variant_builder_add(&actions, "s", "default");
  g_variant_builder_add(&actions, "s", "Open");
  for (auto& a : parse_actions(actions_json)) {
    g_variant_builder_add(&actions, "s", a.first.c_str());
    g_variant_builder_add(&actions, "s", a.second.c_str());
  }

  GVariantBuilder hints;
  g_variant_builder_init(&hints, G_VARIANT_TYPE("a{sv}"));
  if (!g_app_id.empty()) {
    g_variant_builder_add(&hints, "{sv}", "desktop-entry",
                          g_variant_new_string(g_app_id.c_str()));
  }
  if (!sound) {
    g_variant_builder_add(&hints, "{sv}", "suppress-sound",
                          g_variant_new_boolean(TRUE));
  }

  const char* env_icon = getenv("TINYJS_ICON");
  GDBusConnection* bus = session_bus();
  if (!bus) return;
  GVariant* r = g_dbus_connection_call_sync(bus,
      "org.freedesktop.Notifications", "/org/freedesktop/Notifications",
      "org.freedesktop.Notifications", "Notify",
      g_variant_new("(susssasa{sv}i)",
                    g_app_name.c_str(), (guint32)0,
                    env_icon && *env_icon ? env_icon : "",
                    title.c_str(), body.c_str(), &actions, &hints, -1),
      G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, nullptr);
  if (r) {
    guint32 dbus_id = 0;
    g_variant_get(r, "(u)", &dbus_id);
    if (!nid.empty()) g_notif_ids[dbus_id] = nid;
    g_variant_unref(r);
  }
}

// --- secrets: org.freedesktop.secrets (Secret Service, plain session) -------

static std::string g_secret_session;

static bool secret_open_session(GDBusConnection* bus) {
  if (!g_secret_session.empty()) return true;
  GVariant* r = g_dbus_connection_call_sync(bus,
      "org.freedesktop.secrets", "/org/freedesktop/secrets",
      "org.freedesktop.Secret.Service", "OpenSession",
      g_variant_new("(sv)", "plain", g_variant_new_string("")),
      G_VARIANT_TYPE("(vo)"), G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, nullptr);
  if (!r) return false;
  GVariant* out = nullptr;
  const gchar* path = nullptr;
  g_variant_get(r, "(v&o)", &out, &path);
  if (path) g_secret_session = path;
  if (out) g_variant_unref(out);
  g_variant_unref(r);
  return !g_secret_session.empty();
}

static GVariant* secret_attrs(const std::string& service, const std::string& account) {
  GVariantBuilder b;
  g_variant_builder_init(&b, G_VARIANT_TYPE("a{ss}"));
  g_variant_builder_add(&b, "{ss}", "service", service.c_str());
  g_variant_builder_add(&b, "{ss}", "account", account.c_str());
  return g_variant_builder_end(&b);
}

static std::vector<std::string> secret_search(GDBusConnection* bus,
    const std::string& service, const std::string& account) {
  std::vector<std::string> out;
  GVariant* r = g_dbus_connection_call_sync(bus,
      "org.freedesktop.secrets", "/org/freedesktop/secrets",
      "org.freedesktop.Secret.Service", "SearchItems",
      g_variant_new("(@a{ss})", secret_attrs(service, account)),
      G_VARIANT_TYPE("(aoao)"), G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, nullptr);
  if (!r) return out;
  GVariantIter *unlocked = nullptr, *locked = nullptr;
  g_variant_get(r, "(aoao)", &unlocked, &locked);
  const gchar* path;
  while (unlocked && g_variant_iter_next(unlocked, "&o", &path)) out.push_back(path);
  if (unlocked) g_variant_iter_free(unlocked);
  if (locked) g_variant_iter_free(locked);
  g_variant_unref(r);
  return out;
}

static void do_secret(const std::string& qid, const std::string& rest) {
  auto f = split_tabs(rest);
  std::string op = tab_field(f, 0);
  std::string service = wire_unescape(tab_field(f, 1));
  std::string account = wire_unescape(tab_field(f, 2));
  GDBusConnection* bus = session_bus();
  if (!bus || !secret_open_session(bus)) {
    send_got(qid, "{\"ok\":false,\"error\":\"no secret service\"}");
    return;
  }

  if (op == "get") {
    auto items = secret_search(bus, service, account);
    if (items.empty()) { send_got(qid, "{\"ok\":true,\"value\":null}"); return; }
    GVariantBuilder paths;
    g_variant_builder_init(&paths, G_VARIANT_TYPE("ao"));
    g_variant_builder_add(&paths, "o", items[0].c_str());
    GError* err = nullptr;
    GVariant* r = g_dbus_connection_call_sync(bus,
        "org.freedesktop.secrets", "/org/freedesktop/secrets",
        "org.freedesktop.Secret.Service", "GetSecrets",
        g_variant_new("(aoo)", &paths, g_secret_session.c_str()),
        G_VARIANT_TYPE("(a{o(oayays)})"), G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, &err);
    if (!r) {
      send_got(qid, "{\"ok\":false,\"error\":" +
               json_escape(err ? err->message : "keychain error") + "}");
      g_clear_error(&err);
      return;
    }
    std::string value;
    GVariantIter* iter = nullptr;
    g_variant_get(r, "(a{o(oayays)})", &iter);
    const gchar* ipath = nullptr;
    GVariant* secret = nullptr;
    while (iter && g_variant_iter_next(iter, "{&o@(oayays)}", &ipath, &secret)) {
      const gchar* spath = nullptr;
      GVariantIter *params = nullptr, *val = nullptr;
      const gchar* ctype = nullptr;
      g_variant_get(secret, "(&oayay&s)", &spath, &params, &val, &ctype);
      guchar byte;
      while (val && g_variant_iter_next(val, "y", &byte)) value += (char)byte;
      if (params) g_variant_iter_free(params);
      if (val) g_variant_iter_free(val);
      g_variant_unref(secret);
    }
    if (iter) g_variant_iter_free(iter);
    g_variant_unref(r);
    send_got(qid, "{\"ok\":true,\"value\":" + json_escape(value) + "}");
    return;
  }

  if (op == "set") {
    std::string value = wire_unescape(tab_field(f, 3));
    GVariantBuilder props;
    g_variant_builder_init(&props, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&props, "{sv}", "org.freedesktop.Secret.Item.Label",
        g_variant_new_string((service + "/" + account).c_str()));
    g_variant_builder_add(&props, "{sv}", "org.freedesktop.Secret.Item.Attributes",
        secret_attrs(service, account));
    GVariantBuilder val;
    g_variant_builder_init(&val, G_VARIANT_TYPE("ay"));
    for (char c : value) g_variant_builder_add(&val, "y", (guchar)c);
    GVariantBuilder params;
    g_variant_builder_init(&params, G_VARIANT_TYPE("ay"));
    GError* err = nullptr;
    GVariant* r = g_dbus_connection_call_sync(bus,
        "org.freedesktop.secrets", "/org/freedesktop/secrets/aliases/default",
        "org.freedesktop.Secret.Collection", "CreateItem",
        g_variant_new("(a{sv}(oayays)b)", &props, g_secret_session.c_str(),
                      &params, &val, "text/plain", TRUE),
        G_VARIANT_TYPE("(oo)"), G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, &err);
    if (!r) {
      send_got(qid, "{\"ok\":false,\"error\":" +
               json_escape(err ? err->message : "keychain error") + "}");
      g_clear_error(&err);
      return;
    }
    g_variant_unref(r);
    send_got(qid, "{\"ok\":true}");
    return;
  }

  if (op == "del") {
    auto items = secret_search(bus, service, account);
    for (auto& item : items) {
      GVariant* r = g_dbus_connection_call_sync(bus,
          "org.freedesktop.secrets", item.c_str(),
          "org.freedesktop.Secret.Item", "Delete", nullptr,
          G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, nullptr);
      if (r) g_variant_unref(r);
    }
    send_got(qid, "{\"ok\":true}");
    return;
  }

  send_got(qid, "{\"ok\":false,\"error\":\"bad secret op\"}");
}

// --- app.cookies (#46): the app's WebKitWebContext's cookie manager ----------
// Every window uses that one context (web_ctx), so this is the whole app's jar,
// HttpOnly included. The bridge filters; get answers what WebKit gives it.
// COOKIES <qid> get\t<url>   ('' = whole jar, WebKitGTK 2.42+)
// COOKIES <qid> set\t<name>\t<value>\t<domain>\t<path>\t<expiresMs>\t<secure01>\t<httpOnly01>\t<samesite>
// COOKIES <qid> delete\t<name>\t<domain>\t<path>     GOT {ok, removed}
static WebKitCookieManager* cookie_manager() {
  return webkit_web_context_get_cookie_manager(web_ctx());
}

static std::string soup_cookie_json(SoupCookie* c) {
  std::string expires = "null";
  if (GDateTime* e = soup_cookie_get_expires(c))
    expires = std::to_string((long long)g_date_time_to_unix(e) * 1000);
  const char* same = "null";
  switch (soup_cookie_get_same_site_policy(c)) {
    case SOUP_SAME_SITE_POLICY_LAX: same = "\"lax\""; break;
    case SOUP_SAME_SITE_POLICY_STRICT: same = "\"strict\""; break;
    case SOUP_SAME_SITE_POLICY_NONE: same = "\"none\""; break;
  }
  auto str = [](const char* s) { return json_escape(s ? s : ""); };
  return std::string("{\"name\":") + str(soup_cookie_get_name(c)) +
         ",\"value\":" + str(soup_cookie_get_value(c)) +
         ",\"domain\":" + str(soup_cookie_get_domain(c)) +
         ",\"path\":" + str(soup_cookie_get_path(c)) +
         ",\"expires\":" + expires +
         ",\"secure\":" + (soup_cookie_get_secure(c) ? "true" : "false") +
         ",\"httpOnly\":" + (soup_cookie_get_http_only(c) ? "true" : "false") +
         ",\"sameSite\":" + same + "}";
}

struct CookieOp {
  std::string qid, name, domain, path;
  int left = 0, removed = 0;
};

static void cookies_got_list(CookieOp* op, GList* list, GError* err) {
  if (err) {
    send_got(op->qid, "{\"ok\":false,\"error\":" + json_escape(err->message) + "}");
    g_error_free(err);
  } else {
    std::string json = "[";
    for (GList* l = list; l; l = l->next) {
      if (json.size() > 1) json += ",";
      json += soup_cookie_json(static_cast<SoupCookie*>(l->data));
    }
    send_got(op->qid, "{\"ok\":true,\"cookies\":" + json + "]}");
  }
  g_list_free_full(list, (GDestroyNotify)soup_cookie_free);
  delete op;
}

static void cookies_deleted(GObject* src, GAsyncResult* res, gpointer data) {
  CookieOp* op = static_cast<CookieOp*>(data);
  webkit_cookie_manager_delete_cookie_finish(WEBKIT_COOKIE_MANAGER(src), res, nullptr);
  // Answer after the last deletion lands, so a get() straight after
  // remove() can't still see it.
  if (--op->left > 0) return;
  send_got(op->qid, "{\"ok\":true,\"removed\":" + std::to_string(op->removed) + "}");
  delete op;
}

static void do_cookies(const std::string& qid, const std::string& rest) {
  auto f = split_tabs(rest);
  std::string op = tab_field(f, 0);
  auto field = [&](size_t i) { return wire_unescape(tab_field(f, i)); };
  WebKitCookieManager* mgr = cookie_manager();

  if (op == "get") {
    std::string url = field(1);
    CookieOp* o = new CookieOp{qid};
    if (!url.empty()) {
      webkit_cookie_manager_get_cookies(mgr, url.c_str(), nullptr,
          [](GObject* src, GAsyncResult* res, gpointer data) {
            GError* err = nullptr;
            GList* l = webkit_cookie_manager_get_cookies_finish(
                WEBKIT_COOKIE_MANAGER(src), res, &err);
            cookies_got_list(static_cast<CookieOp*>(data), l, err);
          }, o);
      return;
    }
#if WEBKIT_CHECK_VERSION(2, 42, 0)
    webkit_cookie_manager_get_all_cookies(mgr, nullptr,
        [](GObject* src, GAsyncResult* res, gpointer data) {
          GError* err = nullptr;
          GList* l = webkit_cookie_manager_get_all_cookies_finish(
              WEBKIT_COOKIE_MANAGER(src), res, &err);
          cookies_got_list(static_cast<CookieOp*>(data), l, err);
        }, o);
#else
    delete o;
    got_unsupported(qid, "listing every cookie needs WebKitGTK 2.42+ (unsupported) — pass a url");
#endif
    return;
  }

  if (op == "set") {
    std::string expires = field(5), same = field(8);
    SoupCookie* c = soup_cookie_new(field(1).c_str(), field(2).c_str(),
                                    field(3).c_str(), field(4).c_str(), -1);
    if (!expires.empty()) {
      GDateTime* dt = g_date_time_new_from_unix_utc(std::atoll(expires.c_str()) / 1000);
      if (dt) {
        soup_cookie_set_expires(c, dt);
        g_date_time_unref(dt);
      }
    }
    soup_cookie_set_secure(c, field(6) == "1");
    soup_cookie_set_http_only(c, field(7) == "1");
    if (same == "lax") soup_cookie_set_same_site_policy(c, SOUP_SAME_SITE_POLICY_LAX);
    else if (same == "strict") soup_cookie_set_same_site_policy(c, SOUP_SAME_SITE_POLICY_STRICT);
    else if (same == "none") soup_cookie_set_same_site_policy(c, SOUP_SAME_SITE_POLICY_NONE);
    webkit_cookie_manager_add_cookie(mgr, c, nullptr,
        [](GObject* src, GAsyncResult* res, gpointer data) {
          std::string* q = static_cast<std::string*>(data);
          GError* err = nullptr;
          if (webkit_cookie_manager_add_cookie_finish(WEBKIT_COOKIE_MANAGER(src), res, &err)) {
            send_got(*q, "{\"ok\":true}");
          } else {
            send_got(*q, "{\"ok\":false,\"error\":" +
                             json_escape(err ? err->message : "add_cookie failed") + "}");
            if (err) g_error_free(err);
          }
          delete q;
        }, new std::string(qid));
    soup_cookie_free(c);  // add_cookie copies it into WebCore's Cookie
    return;
  }

  if (op == "delete") {
    // delete_cookie reports nothing about whether one existed, so look first:
    // get_cookies for a URL inside the cookie's own domain + path returns it
    // (https so secure ones are included), then match exactly.
    CookieOp* o = new CookieOp{qid, field(1), field(2), field(3)};
    std::string host = o->domain[0] == '.' ? o->domain.substr(1) : o->domain;
    std::string url = "https://" + host + (o->path.empty() ? "/" : o->path);
    webkit_cookie_manager_get_cookies(mgr, url.c_str(), nullptr,
        [](GObject* src, GAsyncResult* res, gpointer data) {
          CookieOp* o = static_cast<CookieOp*>(data);
          WebKitCookieManager* mgr = WEBKIT_COOKIE_MANAGER(src);
          GList* list = webkit_cookie_manager_get_cookies_finish(mgr, res, nullptr);
          std::vector<SoupCookie*> hits;
          for (GList* l = list; l; l = l->next) {
            SoupCookie* c = static_cast<SoupCookie*>(l->data);
            if (o->name == (soup_cookie_get_name(c) ?: "") &&
                o->domain == (soup_cookie_get_domain(c) ?: "") &&
                o->path == (soup_cookie_get_path(c) ?: ""))
              hits.push_back(c);
          }
          o->left = o->removed = (int)hits.size();
          if (hits.empty()) {
            send_got(o->qid, "{\"ok\":true,\"removed\":0}");
            delete o;
          }
          for (SoupCookie* c : hits)
            webkit_cookie_manager_delete_cookie(mgr, c, nullptr, cookies_deleted, o);
          g_list_free_full(list, (GDestroyNotify)soup_cookie_free);
        }, o);
    return;
  }

  send_got(qid, "{\"ok\":false,\"error\":\"bad cookies op\"}");
}

// --- power: login1 sleep inhibitor (+ ScreenSaver for display) ---------------

static int g_inhibit_fd = -1;
static guint32 g_screensaver_cookie = 0;

static void do_power(const std::string& qid, const std::string& rest) {
  auto f = split_tabs(rest);
  bool on = tab_field(f, 0).rfind("on", 0) == 0;
  bool display = tab_field(f, 1) == "1";
  std::string reason = wire_unescape(tab_field(f, 2));
  if (reason.empty()) reason = g_app_name;

  // release anything held (each call replaces the previous assertion)
  if (g_inhibit_fd >= 0) { close(g_inhibit_fd); g_inhibit_fd = -1; }
  if (g_screensaver_cookie) {
    GDBusConnection* bus = session_bus();
    if (bus) {
      GVariant* r = g_dbus_connection_call_sync(bus,
          "org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver",
          "org.freedesktop.ScreenSaver", "UnInhibit",
          g_variant_new("(u)", g_screensaver_cookie), nullptr,
          G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr);
      if (r) g_variant_unref(r);
    }
    g_screensaver_cookie = 0;
  }
  if (!on) { send_got(qid, "{\"ok\":true,\"active\":false}"); return; }

  bool ok = false;
  GDBusConnection* sys = system_bus();
  if (sys) {
    GUnixFDList* fds = nullptr;
    GVariant* r = g_dbus_connection_call_with_unix_fd_list_sync(sys,
        "org.freedesktop.login1", "/org/freedesktop/login1",
        "org.freedesktop.login1.Manager", "Inhibit",
        g_variant_new("(ssss)", "sleep:idle", g_app_name.c_str(),
                      reason.c_str(), "block"),
        G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, 2000, nullptr,
        &fds, nullptr, nullptr);
    if (r && fds) {
      gint32 idx = 0;
      g_variant_get(r, "(h)", &idx);
      g_inhibit_fd = g_unix_fd_list_get(fds, idx, nullptr);
      ok = g_inhibit_fd >= 0;
    }
    if (r) g_variant_unref(r);
    if (fds) g_object_unref(fds);
  }
  if (display) {
    GDBusConnection* bus = session_bus();
    if (bus) {
      GVariant* r = g_dbus_connection_call_sync(bus,
          "org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver",
          "org.freedesktop.ScreenSaver", "Inhibit",
          g_variant_new("(ss)", g_app_name.c_str(), reason.c_str()),
          G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr);
      if (r) {
        g_variant_get(r, "(u)", &g_screensaver_cookie);
        g_variant_unref(r);
        ok = true;
      }
    }
  }
  send_got(qid, ok ? "{\"ok\":true,\"active\":true}"
                   : "{\"ok\":false,\"active\":false}");
}

// --- theme + sleep/wake observers --------------------------------------------

static void send_theme() {
  bool dark = false;
  GDBusConnection* bus = session_bus();
  if (bus) {
    GVariant* r = g_dbus_connection_call_sync(bus,
        "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.Settings", "Read",
        g_variant_new("(ss)", "org.freedesktop.appearance", "color-scheme"),
        G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr);
    if (r) {
      GVariant* v = nullptr;
      g_variant_get(r, "(v)", &v);
      GVariant* inner = v && g_variant_is_of_type(v, G_VARIANT_TYPE_VARIANT)
          ? g_variant_get_variant(v) : nullptr;
      GVariant* u = inner ? inner : v;
      if (u && g_variant_is_of_type(u, G_VARIANT_TYPE_UINT32)) {
        dark = g_variant_get_uint32(u) == 1;
      }
      if (inner) g_variant_unref(inner);
      if (v) g_variant_unref(v);
      g_variant_unref(r);
    }
  } else {
    gboolean prefer_dark = FALSE;
    g_object_get(gtk_settings_get_default(), "gtk-application-prefer-dark-theme",
                 &prefer_dark, NULL);
    dark = prefer_dark;
  }
  pipe_write_line(dark ? "SYS theme dark" : "SYS theme light");
}

static void install_system_observers() {
  GDBusConnection* bus = session_bus();
  if (bus) {
    g_dbus_connection_signal_subscribe(bus,
        "org.freedesktop.portal.Desktop", "org.freedesktop.portal.Settings",
        "SettingChanged", "/org/freedesktop/portal/desktop", nullptr,
        G_DBUS_SIGNAL_FLAGS_NONE,
        [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*,
           GVariant* params, gpointer) {
          const gchar *ns = nullptr, *key = nullptr;
          GVariant* val = nullptr;
          g_variant_get(params, "(&s&sv)", &ns, &key, &val);
          if (ns && key && !strcmp(ns, "org.freedesktop.appearance") &&
              !strcmp(key, "color-scheme") &&
              g_variant_is_of_type(val, G_VARIANT_TYPE_UINT32)) {
            bool dark = g_variant_get_uint32(val) == 1;
            pipe_write_line(dark ? "SYS theme dark" : "SYS theme light");
          }
          if (val) g_variant_unref(val);
        }, nullptr, nullptr);
  }
  GDBusConnection* sys = system_bus();
  if (sys) {
    static std::string zone = time_zone();
    g_dbus_connection_signal_subscribe(sys,
        "org.freedesktop.login1", "org.freedesktop.login1.Manager",
        "PrepareForSleep", "/org/freedesktop/login1", nullptr,
        G_DBUS_SIGNAL_FLAGS_NONE,
        [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*,
           GVariant* params, gpointer) {
          gboolean going = FALSE;
          g_variant_get(params, "(b)", &going);
          pipe_write_line(going ? "SYS sleep" : "SYS wake");
        }, nullptr, nullptr);
    // The time zone is all that can change: a new language waits for a new login.
    g_dbus_connection_signal_subscribe(sys,
        "org.freedesktop.timedate1", "org.freedesktop.DBus.Properties",
        "PropertiesChanged", "/org/freedesktop/timedate1", nullptr,
        G_DBUS_SIGNAL_FLAGS_NONE,
        [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*,
           GVariant*, gpointer) {
          std::string now = time_zone();
          if (now == zone) return;
          zone = now;
          pipe_write_line("SYSLOCALE " + locale_json());
        }, nullptr, nullptr);
  }
}

// --- Now Playing: MPRIS (org.mpris.MediaPlayer2) -----------------------------

// crude scalar-field extraction from the compact JSON the bridge sends
static std::string json_find_str(const std::string& j, const std::string& key) {
  std::string needle = "\"" + key + "\":";
  size_t k = j.find(needle);
  if (k == std::string::npos) return "";
  size_t q1 = j.find('"', k + needle.size());
  size_t colon_end = k + needle.size();
  // only accept a string value (skip if the value is a number/bool)
  size_t first_non_ws = j.find_first_not_of(" \t", colon_end);
  if (first_non_ws == std::string::npos || j[first_non_ws] != '"') return "";
  std::string val;
  for (size_t i = q1 + 1; i < j.size(); i++) {
    if (j[i] == '\\' && i + 1 < j.size()) { val += j[++i]; continue; }
    if (j[i] == '"') break;
    val += j[i];
  }
  return val;
}

static double json_find_num(const std::string& j, const std::string& key, double dflt) {
  std::string needle = "\"" + key + "\":";
  size_t k = j.find(needle);
  if (k == std::string::npos) return dflt;
  return atof(j.c_str() + k + needle.size());
}

static bool json_find_bool(const std::string& j, const std::string& key, bool dflt) {
  std::string needle = "\"" + key + "\":";
  size_t k = j.find(needle);
  if (k == std::string::npos) return dflt;
  return j.compare(k + needle.size(), 4, "true") == 0;
}

struct NowPlaying {
  std::string title, artist, album;
  double duration = 0, elapsed = 0;
  bool playing = false;
};
static NowPlaying g_np;
static guint g_mpris_owner = 0;
static guint g_mpris_reg_root = 0, g_mpris_reg_player = 0;

static const char* MPRIS_XML =
  "<node>"
  " <interface name='org.mpris.MediaPlayer2'>"
  "  <method name='Raise'/><method name='Quit'/>"
  "  <property name='CanQuit' type='b' access='read'/>"
  "  <property name='CanRaise' type='b' access='read'/>"
  "  <property name='HasTrackList' type='b' access='read'/>"
  "  <property name='Identity' type='s' access='read'/>"
  "  <property name='SupportedUriSchemes' type='as' access='read'/>"
  "  <property name='SupportedMimeTypes' type='as' access='read'/>"
  " </interface>"
  " <interface name='org.mpris.MediaPlayer2.Player'>"
  "  <method name='Next'/><method name='Previous'/><method name='Pause'/>"
  "  <method name='PlayPause'/><method name='Stop'/><method name='Play'/>"
  "  <method name='Seek'><arg name='Offset' type='x' direction='in'/></method>"
  "  <method name='SetPosition'>"
  "   <arg name='TrackId' type='o' direction='in'/>"
  "   <arg name='Position' type='x' direction='in'/></method>"
  "  <method name='OpenUri'><arg name='Uri' type='s' direction='in'/></method>"
  "  <property name='PlaybackStatus' type='s' access='read'/>"
  "  <property name='Rate' type='d' access='readwrite'/>"
  "  <property name='Metadata' type='a{sv}' access='read'/>"
  "  <property name='Volume' type='d' access='readwrite'/>"
  "  <property name='Position' type='x' access='read'/>"
  "  <property name='MinimumRate' type='d' access='read'/>"
  "  <property name='MaximumRate' type='d' access='read'/>"
  "  <property name='CanGoNext' type='b' access='read'/>"
  "  <property name='CanGoPrevious' type='b' access='read'/>"
  "  <property name='CanPlay' type='b' access='read'/>"
  "  <property name='CanPause' type='b' access='read'/>"
  "  <property name='CanSeek' type='b' access='read'/>"
  "  <property name='CanControl' type='b' access='read'/>"
  " </interface>"
  "</node>";

static GVariant* mpris_metadata() {
  GVariantBuilder b;
  g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
  g_variant_builder_add(&b, "{sv}", "mpris:trackid",
      g_variant_new_object_path("/org/tinyjs/track/0"));
  if (!g_np.title.empty()) {
    g_variant_builder_add(&b, "{sv}", "xesam:title",
        g_variant_new_string(g_np.title.c_str()));
  }
  if (!g_np.artist.empty()) {
    GVariantBuilder artists;
    g_variant_builder_init(&artists, G_VARIANT_TYPE("as"));
    g_variant_builder_add(&artists, "s", g_np.artist.c_str());
    g_variant_builder_add(&b, "{sv}", "xesam:artist", g_variant_builder_end(&artists));
  }
  if (!g_np.album.empty()) {
    g_variant_builder_add(&b, "{sv}", "xesam:album",
        g_variant_new_string(g_np.album.c_str()));
  }
  if (g_np.duration > 0) {
    g_variant_builder_add(&b, "{sv}", "mpris:length",
        g_variant_new_int64((gint64)(g_np.duration * 1e6)));
  }
  return g_variant_builder_end(&b);
}

static void mpris_method_call(GDBusConnection*, const gchar*, const gchar*,
                              const gchar* iface, const gchar* method,
                              GVariant* params, GDBusMethodInvocation* inv, gpointer) {
  if (!strcmp(iface, "org.mpris.MediaPlayer2.Player")) {
    if (!strcmp(method, "Play")) pipe_write_line("MEDIAKEY play");
    else if (!strcmp(method, "Pause")) pipe_write_line("MEDIAKEY pause");
    else if (!strcmp(method, "PlayPause")) pipe_write_line("MEDIAKEY toggle");
    else if (!strcmp(method, "Stop")) pipe_write_line("MEDIAKEY pause");
    else if (!strcmp(method, "Next")) pipe_write_line("MEDIAKEY next");
    else if (!strcmp(method, "Previous")) pipe_write_line("MEDIAKEY previous");
    else if (!strcmp(method, "Seek")) {
      gint64 offset_us = 0;
      g_variant_get(params, "(x)", &offset_us);
      char buf[64];
      snprintf(buf, sizeof buf, "MEDIAKEY seek\t%.3f",
               g_np.elapsed + offset_us / 1e6);
      pipe_write_line(buf);
    } else if (!strcmp(method, "SetPosition")) {
      const gchar* track = nullptr;
      gint64 pos_us = 0;
      g_variant_get(params, "(&ox)", &track, &pos_us);
      char buf[64];
      snprintf(buf, sizeof buf, "MEDIAKEY seek\t%.3f", pos_us / 1e6);
      pipe_write_line(buf);
    }
  } else if (!strcmp(method, "Raise")) {
    if (g_win) present_now(g_win);
    else for (auto& kv : g_secwins)
      if (kv.second->win) { present_now(kv.second->win); break; }
  }
  g_dbus_method_invocation_return_value(inv, nullptr);
}

static GVariant* mpris_get_property(GDBusConnection*, const gchar*, const gchar*,
                                    const gchar* iface, const gchar* prop,
                                    GError**, gpointer) {
  if (!strcmp(iface, "org.mpris.MediaPlayer2")) {
    if (!strcmp(prop, "Identity")) return g_variant_new_string(g_app_name.c_str());
    if (!strcmp(prop, "CanQuit") || !strcmp(prop, "HasTrackList"))
      return g_variant_new_boolean(FALSE);
    if (!strcmp(prop, "CanRaise")) return g_variant_new_boolean(TRUE);
    if (!strcmp(prop, "SupportedUriSchemes") || !strcmp(prop, "SupportedMimeTypes"))
      return g_variant_new_strv(nullptr, 0);
  } else {
    if (!strcmp(prop, "PlaybackStatus"))
      return g_variant_new_string(g_np.playing ? "Playing" : "Paused");
    if (!strcmp(prop, "Metadata")) return mpris_metadata();
    if (!strcmp(prop, "Position")) return g_variant_new_int64((gint64)(g_np.elapsed * 1e6));
    if (!strcmp(prop, "Rate") || !strcmp(prop, "MinimumRate") ||
        !strcmp(prop, "MaximumRate") || !strcmp(prop, "Volume"))
      return g_variant_new_double(1.0);
    if (!strcmp(prop, "CanGoNext") || !strcmp(prop, "CanGoPrevious") ||
        !strcmp(prop, "CanPlay") || !strcmp(prop, "CanPause") ||
        !strcmp(prop, "CanSeek") || !strcmp(prop, "CanControl"))
      return g_variant_new_boolean(TRUE);
  }
  return nullptr;
}

static gboolean mpris_set_property(GDBusConnection*, const gchar*, const gchar*,
                                   const gchar*, const gchar*, GVariant*,
                                   GError**, gpointer) {
  return TRUE;  // Rate/Volume writes accepted and ignored
}

static void mpris_emit_changed() {
  GDBusConnection* bus = session_bus();
  if (!bus || !g_mpris_owner) return;
  GVariantBuilder props;
  g_variant_builder_init(&props, G_VARIANT_TYPE("a{sv}"));
  g_variant_builder_add(&props, "{sv}", "PlaybackStatus",
      g_variant_new_string(g_np.playing ? "Playing" : "Paused"));
  g_variant_builder_add(&props, "{sv}", "Metadata", mpris_metadata());
  g_dbus_connection_emit_signal(bus, nullptr, "/org/mpris/MediaPlayer2",
      "org.freedesktop.DBus.Properties", "PropertiesChanged",
      g_variant_new("(sa{sv}as)", "org.mpris.MediaPlayer2.Player", &props, nullptr),
      nullptr);
}

static void do_nowplaying(const std::string& rest) {
  GDBusConnection* bus = session_bus();
  if (!bus) return;
  if (rest == "clear" || rest.empty()) {
    if (g_mpris_owner) {
      g_bus_unown_name(g_mpris_owner);
      g_mpris_owner = 0;
      if (g_mpris_reg_root) g_dbus_connection_unregister_object(bus, g_mpris_reg_root);
      if (g_mpris_reg_player) g_dbus_connection_unregister_object(bus, g_mpris_reg_player);
      g_mpris_reg_root = g_mpris_reg_player = 0;
    }
    g_np = NowPlaying();
    return;
  }
  std::string json = wire_unescape(rest);
  g_np.title = json_find_str(json, "title");
  g_np.artist = json_find_str(json, "artist");
  g_np.album = json_find_str(json, "album");
  g_np.duration = json_find_num(json, "duration", 0);
  g_np.elapsed = json_find_num(json, "elapsed", 0);
  g_np.playing = json_find_bool(json, "playing", true);

  if (!g_mpris_owner) {
    static GDBusNodeInfo* node = nullptr;
    if (!node) node = g_dbus_node_info_new_for_xml(MPRIS_XML, nullptr);
    if (!node) return;
    static const GDBusInterfaceVTable vtable = {
      mpris_method_call, mpris_get_property, mpris_set_property, {nullptr}
    };
    g_mpris_reg_root = g_dbus_connection_register_object(bus,
        "/org/mpris/MediaPlayer2", node->interfaces[0], &vtable,
        nullptr, nullptr, nullptr);
    g_mpris_reg_player = g_dbus_connection_register_object(bus,
        "/org/mpris/MediaPlayer2", node->interfaces[1], &vtable,
        nullptr, nullptr, nullptr);
    std::string safe;
    for (char c : (g_app_id.empty() ? g_app_name : g_app_id)) {
      safe += (g_ascii_isalnum(c) ? c : '_');
    }
    g_mpris_owner = g_bus_own_name_on_connection(bus,
        ("org.mpris.MediaPlayer2." + safe).c_str(),
        G_BUS_NAME_OWNER_FLAGS_NONE, nullptr, nullptr, nullptr, nullptr);
  }
  mpris_emit_changed();
}

// --- audioTap: system-output PCM via the PipeWire/Pulse monitor --------------

static GPid g_tap_pid = 0;
static guint g_tap_timer = 0;
static guint g_tap_watch = 0;
static int g_tap_fd = -1;
static std::mutex g_tap_mutex;
static std::string g_tap_buf;        // raw s16le interleaved, filled by reader
static int g_tap_rate = 44100, g_tap_channels = 2, g_tap_interval = 80;
// scope:'app' plumbing (PipeWire only). We can't capture one application's
// output directly — PipeWire has no per-app capture primitive — so we build
// one: a private null sink, our own playback streams fanned into it (they keep
// playing to the real sink too), and pw-cat reading that sink's monitor. A
// timer re-links because our streams come and go (new windows, a track that
// stops and starts). Empty name = not an app-scope tap.
static std::string g_tap_sink;       // "tinyjs-tap-<pid>" while an app tap runs
static guint g_tap_link_timer = 0;
// "tinyjs-sampler-<pid>" while the sampler's pw_stream runs (see the sampler
// section below). Declared here because the app-scope tap and the EQ router
// must treat that node as one of ours: it plays this app's audio but can't
// share node.name with the WebKit streams (teardown is by exact-name match).
static std::string g_smp_node;

// Fire-and-forget a pw-* helper; errors (a port not there yet, a link that
// already exists) are the normal case here, so ignore them.
static void pw_run(std::vector<std::string> args) {
  std::vector<const gchar*> argv;
  for (auto& a : args) argv.push_back(a.c_str());
  argv.push_back(nullptr);
  g_spawn_async(nullptr, (gchar**)argv.data(), nullptr,
                (GSpawnFlags)(G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL |
                              G_SPAWN_STDERR_TO_DEV_NULL),
                nullptr, nullptr, nullptr, nullptr);
}

// Link this app's playback ports into our tap sink. Our WebKit streams are
// named after the app id (node.name == g_app_id), so their ports are
// "<app_id>:output_FL/FR". Re-linking an existing link is a harmless no-op, so
// running this on a timer keeps new streams captured without tracking them.
static gboolean tap_link_tick(gpointer) {
  if (g_tap_sink.empty() || g_app_id.empty()) return G_SOURCE_CONTINUE;
  for (const char* ch : {"FL", "FR"}) {
    pw_run({"pw-link", g_app_id + ":output_" + ch, g_tap_sink + ":playback_" + ch});
    // The sampler's stream is this app's audio too, under its own node name.
    if (!g_smp_node.empty())
      pw_run({"pw-link", g_smp_node + ":output_" + ch, g_tap_sink + ":playback_" + ch});
  }
  return G_SOURCE_CONTINUE;
}

// Tear down the tap sink (this also drops every link into it).
//
// `pw-cli ls Node` prints "id <n>," and then that node's properties, so the id
// belonging to a node is the LAST one seen before its node.name line — hence
// the awk carry. Matching on a window of surrounding lines instead (an earlier
// grep -B20) swept up neighbouring nodes' ids and destroyed OTHER
// applications' streams: stopping a tap silenced Firefox until it was
// reloaded. Only ever destroy the id that our own uniquely-named node owns.
// Run `pw-cli ls Node` without a shell and return (node_id, node_name) pairs.
static std::vector<std::pair<std::string, std::string>> pw_list_nodes() {
  std::vector<std::pair<std::string, std::string>> out;
  const gchar* argv[] = {"pw-cli", "ls", "Node", nullptr};
  gchar* stdout_buf = nullptr;
  gint status = 0;
  if (!g_spawn_sync(nullptr, (gchar**)argv, nullptr,
                    (GSpawnFlags)(G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL),
                    nullptr, nullptr, &stdout_buf, nullptr, &status, nullptr) || !stdout_buf) {
    if (stdout_buf) g_free(stdout_buf);
    return out;
  }
  std::string text(stdout_buf);
  g_free(stdout_buf);
  std::string cur_id;
  size_t pos = 0;
  while (pos < text.size()) {
    size_t nl = text.find('\n', pos);
    std::string line = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
    pos = nl == std::string::npos ? text.size() : nl + 1;
    size_t s = line.find_first_not_of(" \t");
    if (s == std::string::npos) continue;
    std::string trimmed = line.substr(s);
    if (trimmed.rfind("id ", 0) == 0) {
      size_t i = 3;
      std::string id;
      while (i < trimmed.size() && trimmed[i] >= '0' && trimmed[i] <= '9') id += trimmed[i++];
      if (!id.empty()) cur_id = id;
    } else if (!cur_id.empty()) {
      size_t k = trimmed.find("node.name = \"");
      if (k != std::string::npos) {
        size_t vs = k + 13;
        size_t ve = trimmed.find('"', vs);
        if (ve != std::string::npos) out.push_back({cur_id, trimmed.substr(vs, ve - vs)});
      }
    }
  }
  return out;
}

static void pw_run_sync(const std::vector<std::string>& args) {
  std::vector<const gchar*> argv;
  for (const auto& a : args) argv.push_back(a.c_str());
  argv.push_back(nullptr);
  g_spawn_sync(nullptr, (gchar**)argv.data(), nullptr,
               (GSpawnFlags)(G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL |
                             G_SPAWN_STDERR_TO_DEV_NULL),
               nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
}

static void tap_destroy_sink() {
  if (g_tap_sink.empty()) return;
  std::string target = g_tap_sink;
  g_tap_sink.clear();
  std::thread([target]() {
    for (const auto& kv : pw_list_nodes()) {
      if (kv.second == target) pw_run_sync({"pw-cli", "destroy", kv.first});
    }
  }).detach();
}

static void tap_sweep_stale() {
  std::thread([]() {
    const std::string prefix = "tinyjs-tap-";
    for (const auto& kv : pw_list_nodes()) {
      if (kv.second.rfind(prefix, 0) != 0) continue;
      std::string pstr = kv.second.substr(prefix.size());
      if (pstr.empty()) continue;
      bool digits = true;
      for (unsigned char c : pstr) if (c < '0' || c > '9') { digits = false; break; }
      if (!digits) continue;
      pid_t pid = (pid_t)strtol(pstr.c_str(), nullptr, 10);
      if (pid > 0 && kill(pid, 0) != 0 && errno == ESRCH) {
        pw_run_sync({"pw-cli", "destroy", kv.first});
      }
    }
  }).detach();
}

// ---------------------------------------------------------- audio filters ---
// A native DSP chain on this app's OWN output. Web Audio would be the obvious
// home for this, but WebKitGTK renders that graph on a normal-priority thread
// while its media threads get real-time priority, so anything reaching
// ctx.destination crackles no matter how it's fed (measured; see
// TODO-linux.md). Filtering below the browser sidesteps that entirely, and
// picks up something Web Audio never had: it applies to audio the page doesn't
// own — raw radio streams, native HLS — and survives a page reload.
//
// Built from libpipewire-module-filter-chain's builtin biquads. The module is
// held open by a pw-cli child: unlike a node created with object.linger, a
// module dies with the process that loaded it, so a killed launcher can't
// strand a sink the way an audioTap could. That's why there's no sweep here.
struct EqFilter {
  std::string label;                      // bq_peaking, gain, …
  double freq = 1000, q = 1.0, gain = 0;  // dB for bq_*, a multiplier for linear
  double gainR = 0;                       // right channel; equals gain unless split
  bool split = false;                     // true when the channels differ
};
// module-filter-chain SEGFAULTS past ~30 DECLARED nodes on PipeWire 1.0.5
// (measured: 15 stereo pairs load, 16 take pw-cli down; 30 mono load). A page
// must not be able to crash the user's audio server, so the chain is truncated
// here rather than trusted. Mono layout (channels identical, module replicates
// the graph per channel) costs one declared node per filter; split L/R (some
// filter carries gainR) costs two.
static const size_t EQ_MAX_MONO = 28;     // 30 declared proven, minus margin
static const size_t EQ_MAX_SPLIT = 15;    // two declared nodes per filter
static bool g_eq_mono = true;             // layout of the RUNNING chain
static double g_eq_balance = 0;           // -1..1, lives on the -out stream
static std::vector<EqFilter> g_eq;        // current chain (empty = none)
static std::string g_eq_sink;             // "tinyjs-eq-<pid>" while it runs
static GPid g_eq_pid = 0;                 // the pw-cli holding the module open
static guint g_eq_route_timer = 0;

static std::string eq_num(double v) {
  char b[32];
  snprintf(b, sizeof b, "%.6g", v);       // never locale-formatted: pw parses C floats
  return b;
}

// Point every stream this app owns at a sink (or back to the default when
// `sink` is empty). Our WebKit streams are named after the app id, the same
// handle audioTap links by. Runs on a timer because a stream that appears
// later — a second window, a page reload — must be routed too.
static void eq_route(const std::string& sink) {
  if (g_app_id.empty() && g_smp_node.empty()) return;
  std::string app_id = g_app_id;
  std::string smp_node = g_smp_node;
  std::string val = sink;
  std::thread([app_id, smp_node, val]() {
    for (const auto& kv : pw_list_nodes()) {
      if ((!app_id.empty() && kv.second == app_id) ||
          (!smp_node.empty() && kv.second == smp_node)) {
        pw_run_sync({"pw-metadata", kv.first, "target.object", val});
      }
    }
  }).detach();
}

static gboolean eq_route_tick(gpointer) {
  if (!g_eq_sink.empty()) eq_route(g_eq_sink);
  return G_SOURCE_CONTINUE;
}

// One control-value expression for a filter (right channel when asked).
static std::string eq_node_ctrl(const EqFilter& f, bool right) {
  double g = (f.split && right) ? f.gainR : f.gain;
  // The `gain` builtin is advertised but takes the whole chain down with it on
  // PipeWire 1.0.5 (every config containing one fails to load, however small)
  // — `linear` does the same job with Mult as a plain multiplier.
  if (f.label == "linear") return "\"Mult\" = " + eq_num(g) + " \"Add\" = 0.0";
  return "\"Freq\" = " + eq_num(f.freq) + " \"Q\" = " + eq_num(f.q) +
         " \"Gain\" = " + eq_num(g);
}

// The filter.graph config. Mono layout whenever both channels are identical:
// a single-input graph is replicated per channel by the module, which halves
// the declared-node count (the crash ceiling counts DECLARED nodes) and lets
// one control name drive both channels. Only per-channel gains (gainR) pay
// for the explicit L/R layout.
static std::string eq_config(const std::string& sink) {
  std::string nodes, links;
  size_t last = g_eq.size() - 1;
  if (g_eq_mono) {
    for (size_t i = 0; i < g_eq.size(); i++) {
      nodes += "{ type = builtin name = f" + std::to_string(i) + " label = " +
               g_eq[i].label + " control = { " + eq_node_ctrl(g_eq[i], false) + " } }\n";
      if (i > 0)
        links += "{ output = \"f" + std::to_string(i - 1) + ":Out\" input = \"f" +
                 std::to_string(i) + ":In\" }\n";
    }
  } else {
    for (size_t i = 0; i < g_eq.size(); i++) {
      for (const char* ch : {"L", "R"}) {
        std::string n = "f" + std::to_string(i) + ch;
        nodes += "{ type = builtin name = " + n + " label = " + g_eq[i].label +
                 " control = { " + eq_node_ctrl(g_eq[i], ch[0] == 'R') + " } }\n";
        if (i > 0)
          links += "{ output = \"f" + std::to_string(i - 1) + ch + ":Out\" input = \"" +
                   n + ":In\" }\n";
      }
    }
  }
  std::string ins = g_eq_mono ? "\"f0:In\"" : "\"f0L:In\" \"f0R:In\"";
  std::string outs = g_eq_mono
      ? "\"f" + std::to_string(last) + ":Out\""
      : "\"f" + std::to_string(last) + "L:Out\" \"f" + std::to_string(last) + "R:Out\"";
  return "{ node.name = \"" + sink + "\" media.class = Audio/Sink\n"
         "  filter.graph = {\n    nodes = [\n" + nodes + "    ]\n"
         "    links = [\n" + links + "    ]\n"
         "    inputs  = [ " + ins + " ]\n"
         "    outputs = [ " + outs + " ]\n  }\n"
         "  capture.props  = { node.name = \"" + sink +
         "\" media.class = Audio/Sink audio.position = [ FL FR ] }\n"
         "  playback.props = { node.name = \"" + sink +
         "-out\" node.passive = true audio.position = [ FL FR ] }\n}";
}

// Balance rides on the chain's OUTPUT STREAM as plain channelVolumes — no
// filter slot, no rebuild, works in both layouts. (channelVolumes is ignored
// on an app's own stream node but honored exactly here — measured: [1, 0.1]
// yields a 0.1 R/L ratio at the sink.)
static void eq_apply_balance() {
  if (g_eq_sink.empty()) return;
  double bal = std::isfinite(g_eq_balance) ? g_eq_balance : 0.0;
  bal = bal < -1 ? -1 : bal > 1 ? 1 : bal;
  double l = bal > 0 ? 1.0 - bal : 1.0;
  double r = bal < 0 ? 1.0 + bal : 1.0;
  std::string out_node = g_eq_sink + "-out";
  std::string props = "{ channelVolumes = [ " + eq_num(l) + ", " + eq_num(r) + " ] }";
  std::thread([out_node, props]() {
    for (const auto& kv : pw_list_nodes()) {
      if (kv.second == out_node) {
        pw_run_sync({"pw-cli", "set-param", kv.first, "Props", props});
        break;
      }
    }
  }).detach();
}

static void eq_push_params(int only);   // defined below; eq_start needs it

// Tear the chain down: streams back to the default sink FIRST, so there is no
// window in which they point at a sink that is about to vanish.
static void eq_stop() {
  if (g_eq_route_timer) { g_source_remove(g_eq_route_timer); g_eq_route_timer = 0; }
  if (!g_eq_sink.empty()) { eq_route(""); g_eq_sink.clear(); }
  if (g_eq_pid) {
    kill(g_eq_pid, SIGTERM);
    g_spawn_close_pid(g_eq_pid);
    g_eq_pid = 0;
  }
  g_eq.clear();
}

// (Re)build the chain from g_eq. Changing a control value does NOT come through
// here — see eq_set_param, which retunes in place without a gap.
static bool eq_start() {
  if (g_eq.empty()) { eq_stop(); return true; }
  char* pwcli = g_find_program_in_path("pw-cli");
  if (!pwcli) return false;
  if (g_eq_pid) {   // rebuilding: drop the old chain first
    if (g_eq_route_timer) { g_source_remove(g_eq_route_timer); g_eq_route_timer = 0; }
    kill(g_eq_pid, SIGTERM);
    g_spawn_close_pid(g_eq_pid);
    g_eq_pid = 0;
  }
  g_eq_mono = true;
  for (const EqFilter& f : g_eq) if (f.split) { g_eq_mono = false; break; }
  g_eq_sink = "tinyjs-eq-" + std::to_string(getpid());
  std::string cfg = eq_config(g_eq_sink);
  // -m keeps pw-cli connected; without it the module unloads the moment it
  // exits and the sink never appears.
  const gchar* argv[] = {pwcli, "-m", "load-module",
                         "libpipewire-module-filter-chain", cfg.c_str(), nullptr};
  GError* err = nullptr;
  if (!g_spawn_async(nullptr, (gchar**)argv, nullptr,
                     (GSpawnFlags)(G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_STDOUT_TO_DEV_NULL |
                                   G_SPAWN_STDERR_TO_DEV_NULL),
                     nullptr, nullptr, &g_eq_pid, &err)) {
    g_free(pwcli);
    if (err) g_error_free(err);
    g_eq_sink.clear();
    return false;
  }
  g_free(pwcli);
  // The sink takes a moment to appear. Route our streams once it has, and
  // re-push the control values: anything that arrived between the spawn and
  // the sink existing (a balance change right after the chain is built) would
  // otherwise have been set-param'd at a node that wasn't there yet.
  g_timeout_add(600, [](gpointer) -> gboolean {
    if (g_eq_sink.empty()) return G_SOURCE_REMOVE;
    eq_route(g_eq_sink);
    eq_push_params(-1);
    eq_apply_balance();   // a balance set before/while the chain built
    return G_SOURCE_REMOVE;
  }, nullptr);
  g_eq_route_timer = g_timeout_add(1500, eq_route_tick, nullptr);
  return true;
}

// Retune in place — this is what a slider drag ends up calling, so it must not
// rebuild anything. `only` < 0 pushes the whole chain in a single set-param;
// a ten-band EQ is one spawn, not ten.
static void eq_push_params(int only) {
  if (g_eq_sink.empty()) return;
  // One pw-cli set-param can only carry ~20 key/value pairs — past that its
  // parser overflows an internal buffer and emits an EMPTY pod with exit 0
  // (measured: 20 pairs -> pod 824, 28 pairs -> pod 8, silently a no-op). A
  // full 15-filter chain is 86 pairs, so every full retune was being thrown
  // away while small manual pushes worked. Chunk it.
  std::vector<std::string> pairs;
  auto push_one = [&](const std::string& n, const EqFilter& f, bool right) {
    double g = (f.split && right) ? f.gainR : f.gain;
    if (f.label == "linear") pairs.push_back("\"" + n + ":Mult\" " + eq_num(g));
    else {
      pairs.push_back("\"" + n + ":Freq\" " + eq_num(f.freq));
      pairs.push_back("\"" + n + ":Q\" " + eq_num(f.q));
      pairs.push_back("\"" + n + ":Gain\" " + eq_num(g));
    }
  };
  for (size_t i = 0; i < g_eq.size(); i++) {
    if (only >= 0 && (size_t)only != i) continue;
    if (g_eq_mono) push_one("f" + std::to_string(i), g_eq[i], false);
    else for (const char* ch : {"L", "R"})
      push_one("f" + std::to_string(i) + ch, g_eq[i], ch[0] == 'R');
  }
  if (pairs.empty()) return;
  const size_t CHUNK = 18;   // comfortably under the ~20-pair ceiling
  std::vector<std::string> props_list;
  for (size_t at = 0; at < pairs.size(); at += CHUNK) {
    std::string chunk;
    for (size_t j = at; j < pairs.size() && j < at + CHUNK; j++) chunk += pairs[j] + " ";
    props_list.push_back("{ params = [ " + chunk + "] }");
  }
  std::string sink = g_eq_sink;
  std::thread([sink, props_list]() {
    std::string id;
    for (const auto& kv : pw_list_nodes()) {
      if (kv.second == sink) { id = kv.first; break; }
    }
    if (id.empty()) return;
    for (const auto& p : props_list) {
      pw_run_sync({"pw-cli", "set-param", id, "Props", p});
    }
  }).detach();
}

// Dragging a slider fires input events far faster than a process can be
// spawned, so coalesce: one push per frame-ish window, always carrying the
// latest values.
static guint g_eq_push_timer = 0;
static void eq_push_soon() {
  if (g_eq_push_timer) return;
  g_eq_push_timer = g_timeout_add(30, [](gpointer) -> gboolean {
    g_eq_push_timer = 0;
    eq_push_params(-1);
    return G_SOURCE_REMOVE;
  }, nullptr);
}

// -------------------------------------------------- tiny.audio.sampler ------
// A native sampled-SFX mixer: decoded banks of short sounds, fired with
// per-voice vol/pan/rate, summed in a pw_stream process callback. It exists
// because Web Audio is unusable on WebKitGTK (the graph renders on a
// normal-priority thread and crackles — measured, TODO-linux.md), while
// PipeWire's client data loop IS RT-scheduled (rtkit promotes it). macOS and
// Windows run the same verbs in a page-side Web Audio host instead; the wire
// ops here are the Linux backend (TODO-audio-sampler.md).
//
// The stream node dies with the process — no object.linger, so unlike the
// tap sink a kill -9 strands nothing and there is no sweep to run.
//
// Threading: LOAD decodes on a detached thread (bank map under its own
// mutex); PLAY/SET/STOP arrive on the GTK thread and the process callback
// runs on PipeWire's RT data thread (PW_STREAM_FLAG_RT_PROCESS), so voice
// state is shared under g_smp_mutex. Control-side critical sections are
// plain field writes — bounded µs, never an allocation or syscall — and the
// RT side holds the lock only while mixing one quantum.

#ifdef TINYJS_PIPEWIRE

static const int SMP_RATE = 48000;
static const int SMP_MAX_VOICES = 32;  // live cap — above it play() steals
static const int SMP_SLOTS = 48;       // + headroom so stolen voices can fade

struct SmpSound {
  std::vector<float> pcm;   // interleaved f32 @48k; 1ch (mono kept mono) or 2
  int channels = 2;
  size_t frames = 0;
};

// Per-voice mixing coefficients follow StereoPannerNode's equal-power law so
// the same {vol, pan} numbers sound the same as the mac/win page backend:
//   mono   x=(pan+1)/2:  L = m·cos(xπ/2)          R = m·sin(xπ/2)
//   pan≤0  x=pan+1:      L = l + r·cos(xπ/2)      R = r·sin(xπ/2)
//   pan>0  x=pan:        L = l·cos(xπ/2)          R = r + l·sin(xπ/2)
// cXY = source channel X into output Y; targets move on set(), the cur*
// values chase them per-sample in the callback (~5ms one-pole) so a live
// set()/stop() never clicks.
struct SmpVoice {
  bool active = false;
  bool fading = false;      // targets forced 0; slot frees at silence
  std::shared_ptr<SmpSound> snd;
  uint32_t vid = 0;
  uint64_t serial = 0;      // steal order (oldest live voice goes first)
  double pos = 0;           // fractional frame; += rate per output frame
  double rate = 1;
  bool loop = false;
  float vol = 1, pan = 0;
  float tLL = 0, tRL = 0, tLR = 0, tRR = 0;  // targets
  float cLL = 0, cRL = 0, cLR = 0, cRR = 0;  // smoothed (start 0: fade-in declick)
};

static std::mutex g_smp_mutex;             // voices + master (GTK ↔ RT thread)
static SmpVoice g_smp_voices[SMP_SLOTS];
static uint64_t g_smp_serial = 1;
static float g_smp_master_target = 1.0f, g_smp_master_cur = 1.0f;
static std::mutex g_smp_bank_mutex;        // bank map (GTK ↔ decode threads)
static std::map<std::string, std::shared_ptr<SmpSound>> g_smp_bank;

static pw_thread_loop* g_smp_loop = nullptr;
static pw_context* g_smp_ctx = nullptr;
static pw_core* g_smp_core = nullptr;
static pw_stream* g_smp_stream = nullptr;
static spa_hook g_smp_listener;

static void smp_voice_targets(SmpVoice& v) {
  float pan = std::isfinite(v.pan) ? (v.pan < -1 ? -1.0f : v.pan > 1 ? 1.0f : v.pan) : 0.0f;
  float vol = std::isfinite(v.vol) ? (v.vol < 0 ? 0.0f : v.vol > 8.0f ? 8.0f : v.vol) : 1.0f;
  const float H = (float)M_PI / 2;
  if (v.snd && v.snd->channels == 1) {
    float x = (pan + 1) * 0.5f;
    v.tLL = vol * cosf(x * H); v.tRR = vol * sinf(x * H);
    v.tRL = v.tLR = 0;
  } else if (pan <= 0) {
    float x = pan + 1;
    v.tLL = vol; v.tRL = vol * cosf(x * H);
    v.tRR = vol * sinf(x * H); v.tLR = 0;
  } else {
    v.tLL = vol * cosf(pan * H); v.tRL = 0;
    v.tRR = vol; v.tLR = vol * sinf(pan * H);
  }
}

static void smp_on_process(void*) {
  pw_buffer* b = pw_stream_dequeue_buffer(g_smp_stream);
  if (!b) return;
  spa_data& d = b->buffer->datas[0];
  float* dst = (float*)d.data;
  uint32_t max_frames = d.maxsize / (2 * sizeof(float));
  uint32_t frames = max_frames;
#if PW_CHECK_VERSION(0, 3, 49)
  if (b->requested && b->requested < max_frames) frames = (uint32_t)b->requested;
#else
  // pw_buffer.requested arrived in 0.3.49; the release floor (Ubuntu 22.04)
  // builds against 0.3.48. Cap the fill instead so gain moves (set(), the
  // stop() fade, master) stay responsive rather than riding a maxsize
  // buffer — short fills are legal for a playback stream.
  if (frames > 1024) frames = 1024;
#endif
  if (!dst || !frames) { pw_stream_queue_buffer(g_smp_stream, b); return; }
  memset(dst, 0, frames * 2 * sizeof(float));

  // ~5ms one-pole for every gain move (start, set(), stop() fade, master).
  const float A = 0.99584f;  // expf(-1 / (0.005 * 48000))
  {
    std::lock_guard<std::mutex> lock(g_smp_mutex);
    for (SmpVoice& v : g_smp_voices) {
      if (!v.active || !v.snd) continue;
      const SmpSound& s = *v.snd;
      if (!s.frames) { v.active = false; continue; }
      const float* pcm = s.pcm.data();
      for (uint32_t f = 0; f < frames; f++) {
        if (!std::isfinite(v.pos) || v.pos < 0.0) { v.active = false; break; }
        if (v.pos >= (double)s.frames) {
          if (!v.loop) { v.active = false; break; }
          v.pos = fmod(v.pos, (double)s.frames);
          if (!std::isfinite(v.pos) || v.pos < 0.0) { v.active = false; break; }
        }
        size_t i0 = (size_t)v.pos;
        if (i0 >= s.frames) { v.active = false; break; }
        float frac = (float)(v.pos - (double)i0);
        size_t i1 = i0 + 1;
        if (i1 >= s.frames) i1 = v.loop ? 0 : i0;
        v.cLL = v.tLL + (v.cLL - v.tLL) * A;
        v.cRL = v.tRL + (v.cRL - v.tRL) * A;
        v.cLR = v.tLR + (v.cLR - v.tLR) * A;
        v.cRR = v.tRR + (v.cRR - v.tRR) * A;
        if (s.channels == 1) {
          float m = pcm[i0] + (pcm[i1] - pcm[i0]) * frac;
          dst[2 * f] += m * v.cLL;
          dst[2 * f + 1] += m * v.cRR;
        } else {
          float l = pcm[2 * i0] + (pcm[2 * i1] - pcm[2 * i0]) * frac;
          float r = pcm[2 * i0 + 1] + (pcm[2 * i1 + 1] - pcm[2 * i0 + 1]) * frac;
          dst[2 * f] += l * v.cLL + r * v.cRL;
          dst[2 * f + 1] += r * v.cRR + l * v.cLR;
        }
        v.pos += v.rate;
      }
      // A fade-out that has reached silence frees its slot. Only the flag
      // flips here — the shared_ptr is control-thread property, so decoded
      // PCM is never freed on the RT thread.
      if (v.fading && v.cLL + v.cRL + v.cLR + v.cRR < 1e-4f) v.active = false;
    }
    for (uint32_t f = 0; f < frames; f++) {
      g_smp_master_cur = g_smp_master_target + (g_smp_master_cur - g_smp_master_target) * A;
      dst[2 * f] *= g_smp_master_cur;
      dst[2 * f + 1] *= g_smp_master_cur;
    }
  }

  d.chunk->offset = 0;
  d.chunk->stride = 2 * sizeof(float);
  d.chunk->size = frames * 2 * sizeof(float);
  pw_stream_queue_buffer(g_smp_stream, b);
}

static const struct pw_stream_events g_smp_stream_events = [] {
  pw_stream_events ev{};
  ev.version = PW_VERSION_STREAM_EVENTS;
  ev.process = smp_on_process;
  return ev;
}();

static void smp_stop() {
  if (g_smp_loop) pw_thread_loop_stop(g_smp_loop);
  if (g_smp_stream) { pw_stream_destroy(g_smp_stream); g_smp_stream = nullptr; }
  if (g_smp_core) { pw_core_disconnect(g_smp_core); g_smp_core = nullptr; }
  if (g_smp_ctx) { pw_context_destroy(g_smp_ctx); g_smp_ctx = nullptr; }
  if (g_smp_loop) { pw_thread_loop_destroy(g_smp_loop); g_smp_loop = nullptr; }
  g_smp_node.clear();
  std::lock_guard<std::mutex> lock(g_smp_bank_mutex);
  g_smp_bank.clear();
}

// Bring the output stream up (first LOAD). One stream for the app's whole
// bank; PW_STREAM_FLAG_RT_PROCESS runs smp_on_process on the RT data loop —
// the entire reason this backend exists.
static bool smp_stream_start() {
  if (g_smp_stream) return true;
  static bool pw_inited = false;
  if (!pw_inited) { pw_init(nullptr, nullptr); pw_inited = true; }
  g_smp_node = "tinyjs-sampler-" + std::to_string(getpid());
  g_smp_loop = pw_thread_loop_new("tinyjs-sampler", nullptr);
  if (!g_smp_loop) { g_smp_node.clear(); return false; }
  g_smp_ctx = pw_context_new(pw_thread_loop_get_loop(g_smp_loop), nullptr, 0);
  if (!g_smp_ctx || pw_thread_loop_start(g_smp_loop) < 0) { smp_stop(); return false; }
  pw_thread_loop_lock(g_smp_loop);
  g_smp_core = pw_context_connect(g_smp_ctx, nullptr, 0);
  if (!g_smp_core) { pw_thread_loop_unlock(g_smp_loop); smp_stop(); return false; }
  pw_properties* props = pw_properties_new(
      PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Playback",
      PW_KEY_MEDIA_ROLE, "Game", PW_KEY_NODE_NAME, g_smp_node.c_str(),
      PW_KEY_APP_NAME, (g_app_id.empty() ? g_app_name : g_app_id).c_str(),
      nullptr);
  // A filter chain already up: route through it from the first buffer, so
  // tiny.audio.filters keeps its "applies to everything the app plays"
  // contract (eq_route's timer would catch it anyway, seconds later).
  if (!g_eq_sink.empty())
    pw_properties_set(props, PW_KEY_TARGET_OBJECT, g_eq_sink.c_str());
  g_smp_stream = pw_stream_new(g_smp_core, "tinyjs sampler", props);
  if (!g_smp_stream) { pw_thread_loop_unlock(g_smp_loop); smp_stop(); return false; }
  pw_stream_add_listener(g_smp_stream, &g_smp_listener, &g_smp_stream_events, nullptr);
  uint8_t pod[1024];
  spa_pod_builder pb = SPA_POD_BUILDER_INIT(pod, sizeof pod);
  spa_audio_info_raw info{};
  info.format = SPA_AUDIO_FORMAT_F32;
  info.rate = SMP_RATE;
  info.channels = 2;
  info.position[0] = SPA_AUDIO_CHANNEL_FL;
  info.position[1] = SPA_AUDIO_CHANNEL_FR;
  const spa_pod* params[1];
  params[0] = spa_format_audio_raw_build(&pb, SPA_PARAM_EnumFormat, &info);
  int rc = pw_stream_connect(g_smp_stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
      (pw_stream_flags)(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS |
                        PW_STREAM_FLAG_RT_PROCESS),
      params, 1);
  pw_thread_loop_unlock(g_smp_loop);
  if (rc < 0) { smp_stop(); return false; }
  return true;
}

// SAMPLER <qid> LOAD\t<name>\t<path> — decode off-thread, answer when done.
// The decoder sniffs content (extension irrelevant); mono stays mono (half
// the memory, and the mono pan law — see smp_voice_targets), >2ch folds to
// stereo. Decoded PCM is the only copy that exists; the compressed source
// stays on disk (the bridge owns the path).
static void smp_err(const std::string& qid, const std::string& why) {
  send_got(qid, "{\"ok\":false,\"error\":" + json_escape(why) + "}");
}

static void do_sampler_load(const std::string& qid, const std::string& body) {
  auto f = split_tabs(body);
  std::string name = wire_unescape(tab_field(f, 1));
  std::string path = wire_unescape(tab_field(f, 2));
  if (name.empty() || path.empty()) { smp_err(qid, "sampler: LOAD needs a name and a path"); return; }
  if (!smp_stream_start()) {
    smp_err(qid, "sampler: PipeWire output unavailable");
    return;
  }
  std::thread([qid, name, path]() {
    auto snd = std::make_shared<SmpSound>();
    ma_decoder_config cfg = ma_decoder_config_init(ma_format_f32, 0, SMP_RATE);
    ma_decoder dec;
    if (ma_decoder_init_file(path.c_str(), &cfg, &dec) != MA_SUCCESS) {
      smp_err(qid, "sampler: can't decode " + path + " (wav/mp3/flac)");
      return;
    }
    if (dec.outputChannels > 2) {          // fold surround down to stereo
      ma_decoder_uninit(&dec);
      cfg = ma_decoder_config_init(ma_format_f32, 2, SMP_RATE);
      if (ma_decoder_init_file(path.c_str(), &cfg, &dec) != MA_SUCCESS) {
        smp_err(qid, "sampler: can't decode " + path);
        return;
      }
    }
    snd->channels = (int)dec.outputChannels;
    if (snd->channels < 1 || snd->channels > 2) {
      ma_decoder_uninit(&dec);
      smp_err(qid, "sampler: unsupported channel count");
      return;
    }
    const ma_uint64 CHUNK = 4096;
    constexpr size_t kMaxSmpSamples = 64 * 1024 * 1024;  // ~256 MiB f32 cap
    std::vector<float> buf(CHUNK * snd->channels);
    bool too_big = false;
    for (;;) {
      ma_uint64 got = 0;
      ma_result r = ma_decoder_read_pcm_frames(&dec, buf.data(), CHUNK, &got);
      if (got > 0) {
        size_t add = (size_t)got * (size_t)snd->channels;
        if (snd->pcm.size() + add > kMaxSmpSamples) { too_big = true; break; }
        snd->pcm.insert(snd->pcm.end(), buf.data(), buf.data() + add);
      }
      if (r != MA_SUCCESS || got < CHUNK) break;
    }
    ma_decoder_uninit(&dec);
    if (too_big) { smp_err(qid, "sampler: decoded audio exceeds limit"); return; }
    snd->frames = snd->pcm.size() / snd->channels;
    if (!snd->frames) { smp_err(qid, "sampler: " + path + " decoded to no audio"); return; }
    {
      std::lock_guard<std::mutex> lock(g_smp_bank_mutex);
      g_smp_bank[name] = snd;              // replacing re-decodes; old PCM freed here
    }
    send_got(qid, "{\"ok\":true,\"frames\":" + std::to_string(snd->frames) +
                  ",\"channels\":" + std::to_string(snd->channels) + "}");
  }).detach();
}

// PLAY <vid>\t<name>\t<vol>\t<pan>\t<rate>\t<loop> — fire-and-forget: the
// bridge assigns voice ids (it owns the manifest and can refuse unknown
// names itself), so a play is one wire line with no round trip.
static void smp_play(const std::string& rest) {
  auto f = split_tabs(rest);
  uint32_t vid = (uint32_t)strtoul(tab_field(f, 0).c_str(), nullptr, 10);
  std::string name = wire_unescape(tab_field(f, 1));
  std::shared_ptr<SmpSound> snd;
  {
    std::lock_guard<std::mutex> lock(g_smp_bank_mutex);
    auto it = g_smp_bank.find(name);
    if (it == g_smp_bank.end()) return;    // bridge-side check makes this rare
    snd = it->second;
  }
  double vol = atof(tab_field(f, 2).c_str());
  double pan = atof(tab_field(f, 3).c_str());
  double rate = atof(tab_field(f, 4).c_str());
  bool loop = tab_field(f, 5) == "1";
  if (!std::isfinite(vol)) vol = 1.0;
  if (!std::isfinite(pan)) pan = 0.0;
  if (!std::isfinite(rate) || rate <= 0.0) rate = 1.0;
  if (rate > 64.0) rate = 64.0;
  std::lock_guard<std::mutex> lock(g_smp_mutex);
  // Voice cap with oldest-first stealing: play() never fails for "too many".
  // The stolen voice fades (~5ms) in its slot; the new one takes a free slot.
  int live = 0;
  for (SmpVoice& v : g_smp_voices) if (v.active && !v.fading) live++;
  if (live >= SMP_MAX_VOICES) {
    SmpVoice* oldest = nullptr;
    for (SmpVoice& v : g_smp_voices)
      if (v.active && !v.fading && (!oldest || v.serial < oldest->serial)) oldest = &v;
    if (oldest) {
      oldest->fading = true;
      oldest->tLL = oldest->tRL = oldest->tLR = oldest->tRR = 0;
    }
  }
  SmpVoice* slot = nullptr;
  for (SmpVoice& v : g_smp_voices) if (!v.active) { slot = &v; break; }
  if (!slot) {                             // every slot fading too — hard steal
    for (SmpVoice& v : g_smp_voices)
      if (!slot || v.serial < slot->serial) slot = &v;
  }
  SmpVoice& v = *slot;
  v.snd = snd;
  v.vid = vid;
  v.serial = g_smp_serial++;
  v.pos = 0;
  v.rate = rate;
  v.loop = loop;
  v.vol = (float)vol;
  v.pan = (float)pan;
  v.fading = false;
  v.cLL = v.cRL = v.cLR = v.cRR = 0;       // ramp in from silence (declick)
  smp_voice_targets(v);
  v.active = true;
}

// SET <vid>\t<vol|_>\t<pan|_>\t<rate|_> — live, no restart; '_' leaves a
// field alone. Gains glide (~5ms); rate steps outright (a step is a pitch
// change, not a click).
static void smp_set(const std::string& rest) {
  auto f = split_tabs(rest);
  uint32_t vid = (uint32_t)strtoul(tab_field(f, 0).c_str(), nullptr, 10);
  std::lock_guard<std::mutex> lock(g_smp_mutex);
  for (SmpVoice& v : g_smp_voices) {
    if (!v.active || v.vid != vid || v.fading) continue;
    if (tab_field(f, 1) != "_") {
      double nv = atof(tab_field(f, 1).c_str());
      if (std::isfinite(nv)) v.vol = (float)nv;
    }
    if (tab_field(f, 2) != "_") {
      double np = atof(tab_field(f, 2).c_str());
      if (std::isfinite(np)) v.pan = (float)np;
    }
    if (tab_field(f, 3) != "_") {
      double r = atof(tab_field(f, 3).c_str());
      if (std::isfinite(r) && r > 0.0) v.rate = r > 64.0 ? 64.0 : r;
    }
    smp_voice_targets(v);
    return;
  }
}

static void smp_stop_voice(uint32_t vid) {
  std::lock_guard<std::mutex> lock(g_smp_mutex);
  for (SmpVoice& v : g_smp_voices) {
    if (!v.active || v.vid != vid) continue;
    v.fading = true;
    v.tLL = v.tRL = v.tLR = v.tRR = 0;     // short fade-out, no click
    return;
  }
}

static void smp_stop_all() {
  std::lock_guard<std::mutex> lock(g_smp_mutex);
  for (SmpVoice& v : g_smp_voices) {
    if (!v.active) continue;
    v.fading = true;
    v.tLL = v.tRL = v.tLR = v.tRR = 0;
  }
}

static void smp_master(double val) {
  if (!std::isfinite(val)) return;
  std::lock_guard<std::mutex> lock(g_smp_mutex);
  g_smp_master_target = val < 0 ? 0.0f : val > 8 ? 8.0f : (float)val;
}

// UNLOAD cuts voices still playing the sound (documented; simpler and
// predictable) — outright, because the fade path would read PCM the erase
// below is about to free. The shared_ptr swap means the actual free happens
// here on the control thread, never on the RT thread.
static void smp_unload(const std::string& name) {
  std::shared_ptr<SmpSound> snd;
  {
    std::lock_guard<std::mutex> lock(g_smp_bank_mutex);
    auto it = g_smp_bank.find(name);
    if (it == g_smp_bank.end()) return;
    snd = it->second;
    g_smp_bank.erase(it);
  }
  std::lock_guard<std::mutex> lock(g_smp_mutex);
  for (SmpVoice& v : g_smp_voices) {
    if (v.snd == snd) { v.active = false; v.fading = false; v.snd.reset(); }
  }
}

#else  // !TINYJS_PIPEWIRE

static void smp_stop() {}

#endif

// Dispatch for both wire shapes: "SAMPLER <qid> LOAD\t…" (qid-answered — the
// caller must learn whether the decode worked) and the fire-and-forget verbs
// "SAMPLER PLAY|SET|STOP|STOPALL|MASTER|UNLOAD …".
static void do_sampler_line(const std::string& rest) {
#ifdef TINYJS_PIPEWIRE
  if (rest.rfind("PLAY ", 0) == 0) { smp_play(rest.substr(5)); return; }
  if (rest.rfind("SET ", 0) == 0) { smp_set(rest.substr(4)); return; }
  if (rest.rfind("STOPALL", 0) == 0) { smp_stop_all(); return; }
  if (rest.rfind("STOP ", 0) == 0) {
    smp_stop_voice((uint32_t)strtoul(rest.c_str() + 5, nullptr, 10));
    return;
  }
  if (rest.rfind("MASTER ", 0) == 0) { smp_master(atof(rest.c_str() + 7)); return; }
  if (rest.rfind("UNLOAD ", 0) == 0) { smp_unload(wire_unescape(rest.substr(7))); return; }
  size_t sp = rest.find(' ');
  if (sp == std::string::npos) return;
  do_sampler_load(rest.substr(0, sp), rest.substr(sp + 1));
#else
  // Fire-and-forget verbs drop silently; LOAD must answer so the app's
  // await doesn't hang.
  const char* verbs[] = {"PLAY ", "SET ", "STOP", "MASTER ", "UNLOAD "};
  for (const char* v : verbs) if (rest.rfind(v, 0) == 0) return;
  size_t sp = rest.find(' ');
  if (sp != std::string::npos)
    got_unsupported(rest.substr(0, sp), "sampler: launcher built without PipeWire");
#endif
}

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static std::string base64(const unsigned char* data, size_t len) {
  std::string out;
  out.reserve((len + 2) / 3 * 4);
  for (size_t i = 0; i < len; i += 3) {
    unsigned v = data[i] << 16;
    if (i + 1 < len) v |= data[i + 1] << 8;
    if (i + 2 < len) v |= data[i + 2];
    out += B64[(v >> 18) & 63];
    out += B64[(v >> 12) & 63];
    out += i + 1 < len ? B64[(v >> 6) & 63] : '=';
    out += i + 2 < len ? B64[v & 63] : '=';
  }
  return out;
}

static gboolean tap_tick(gpointer) {
  // one chunk per interval; silence keeps the cadence when no data arrived
  size_t want = (size_t)g_tap_rate * g_tap_interval / 1000 * g_tap_channels * 2;
  std::string chunk;
  {
    std::lock_guard<std::mutex> lock(g_tap_mutex);
    if (g_tap_buf.size() >= want) {
      // keep only the freshest interval's worth (drop backlog)
      if (g_tap_buf.size() > want * 4) {
        g_tap_buf.erase(0, g_tap_buf.size() - want);
      }
      chunk = g_tap_buf.substr(0, want);
      g_tap_buf.erase(0, want);
    }
  }
  if (chunk.empty()) chunk.assign(want, '\0');
  int frames = (int)(chunk.size() / (g_tap_channels * 2));
  char head[128];
  snprintf(head, sizeof head, "\t%d\t%d\t%d\t%lld", g_tap_rate, g_tap_channels,
           frames, (long long)(g_get_monotonic_time() / 1000));
  pipe_write_line("AUDIOTAP " +
                  base64((const unsigned char*)chunk.data(), chunk.size()) + head);
  return G_SOURCE_CONTINUE;
}

static void tap_stop() {
  if (g_tap_timer) { g_source_remove(g_tap_timer); g_tap_timer = 0; }
  if (g_tap_link_timer) { g_source_remove(g_tap_link_timer); g_tap_link_timer = 0; }
  if (g_tap_watch) { g_source_remove(g_tap_watch); g_tap_watch = 0; }
  if (g_tap_fd >= 0) { close(g_tap_fd); g_tap_fd = -1; }
  if (g_tap_pid) {
    kill(g_tap_pid, SIGTERM);
    g_spawn_close_pid(g_tap_pid);
    g_tap_pid = 0;
  }
  tap_destroy_sink();
  std::lock_guard<std::mutex> lock(g_tap_mutex);
  g_tap_buf.clear();
}

static gboolean tap_readable(gint fd, GIOCondition cond, gpointer) {
  if (cond & (G_IO_HUP | G_IO_ERR)) { g_tap_watch = 0; return G_SOURCE_REMOVE; }
  char buf[16384];
  ssize_t n = read(fd, buf, sizeof buf);
  if (n <= 0) { g_tap_watch = 0; return G_SOURCE_REMOVE; }
  std::lock_guard<std::mutex> lock(g_tap_mutex);
  g_tap_buf.append(buf, (size_t)n);
  if (g_tap_buf.size() > (size_t)g_tap_rate * g_tap_channels * 2 * 4) {
    g_tap_buf.erase(0, g_tap_buf.size() / 2);  // hard cap ~4s
  }
  return G_SOURCE_CONTINUE;
}

static void do_audiotap(const std::string& qid, const std::string& rest) {
  auto f = split_tabs(rest);
  std::string scope = tab_field(f, 0);
  int interval = atoi(tab_field(f, 2).c_str());
  if (interval < 20) interval = 20;
  if (interval > 500) interval = 500;
  tap_stop();

  std::string rate_s = std::to_string(g_tap_rate);
  std::vector<std::string> cmd;

  // scope:'app' — capture only our own output. Needs the PipeWire tools
  // (pw-cli to make the null sink, pw-link to fan our streams in, pw-cat to
  // read the sink's monitor) and a known app id to name our streams by. If any
  // of that is missing, fall through to the system-monitor capture below —
  // honest degradation, the same the docs describe.
  char* pwcli = g_find_program_in_path("pw-cli");
  char* pwcat = g_find_program_in_path("pw-cat");
  char* pwlink = g_find_program_in_path("pw-link");
  bool app_ok = scope == "app" && pwcli && pwcat && pwlink && !g_app_id.empty();
  if (app_ok) {
    tap_sweep_stale();   // collect any orphaned by a previous run that was killed
    g_tap_sink = "tinyjs-tap-" + std::to_string(getpid());
    // Create a private null sink. object.linger keeps it alive after pw-cli
    // exits; tap_stop destroys it by name.
    std::string spec =
        "{ factory.name=support.null-audio-sink node.name=" + g_tap_sink +
        " media.class=Audio/Sink object.linger=true audio.position=[FL FR] }";
    const gchar* mkargv[] = {pwcli, "create-node", "adapter", spec.c_str(), nullptr};
    g_spawn_sync(nullptr, (gchar**)mkargv, nullptr,
                 (GSpawnFlags)(G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL),
                 nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
    // Capture the tap sink's monitor (not the default sink).
    cmd = {pwcat, "--record", "--format", "s16", "--rate", rate_s,
           "--channels", "2", "-P", "{ stream.capture.sink=true }",
           "--target", g_tap_sink, "-"};
    tap_link_tick(nullptr);                                   // link what's already playing
    g_tap_link_timer = g_timeout_add(250, tap_link_tick, nullptr);  // and whatever appears
  }
  g_free(pwcli); g_free(pwlink);

  // System scope (or app-scope fallback): capture the default sink's monitor.
  // parec (PulseAudio compat) if present, else pw-cat.
  char* exe = nullptr;
  if (cmd.empty() && (exe = g_find_program_in_path("parec"))) {
    cmd = {exe, "-d", "@DEFAULT_MONITOR@", "--format=s16le",
           "--rate=" + rate_s, "--channels=2", "--raw"};
    g_free(exe);
  } else if (cmd.empty() && pwcat) {
    // No --raw: pipewire dropped the flag, and writing to "-" is raw PCM
    // anyway. Passing it made pw-cat exit immediately with "unrecognized
    // option", which the tick below then papered over with silence.
    cmd = {pwcat, "--record", "--format", "s16", "--rate", rate_s,
           "--channels", "2", "-P", "{ stream.capture.sink=true }", "-"};
  } else if (cmd.empty()) {
    g_free(pwcat);
    send_got(qid, "{\"ok\":false,\"code\":\"unsupported\","
                  "\"message\":\"no parec or pw-cat on PATH\"}");
    return;
  }
  g_free(pwcat);

  std::vector<const gchar*> argv;
  for (auto& a : cmd) argv.push_back(a.c_str());
  argv.push_back(nullptr);
  gint out_fd = -1;
  GError* err = nullptr;
  if (!g_spawn_async_with_pipes(nullptr, (gchar**)argv.data(), nullptr,
        (GSpawnFlags)(G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_STDERR_TO_DEV_NULL),
        nullptr, nullptr, &g_tap_pid, nullptr, &out_fd, nullptr, &err)) {
    g_clear_error(&err);
    send_got(qid, "{\"ok\":false,\"code\":\"failed\"}");
    return;
  }
  g_tap_fd = out_fd;
  g_tap_interval = interval;
  // A tick with nothing buffered emits silence to keep the cadence steady,
  // which is right for a brief underrun but would otherwise hide a capture
  // tool that died on startup behind an endless silent stream. Stop the
  // stream if the child exits so "no audio" can't masquerade as "silence".
  g_child_watch_add(g_tap_pid, [](GPid pid, gint status, gpointer) {
    if (g_tap_pid != pid) { g_spawn_close_pid(pid); return; }
    fprintf(stderr, "[tinyjs] audio capture exited (status %d) — stopping tap\n", status);
    g_tap_pid = 0;          // tap_stop() must not signal a reaped pid
    tap_stop();
    g_spawn_close_pid(pid);
  }, nullptr);
  g_tap_watch = g_unix_fd_add(out_fd, (GIOCondition)(G_IO_IN | G_IO_HUP | G_IO_ERR),
                              tap_readable, nullptr);
  g_tap_timer = g_timeout_add(interval, tap_tick, nullptr);
  send_got(qid, "{\"ok\":true,\"sampleRate\":" + std::to_string(g_tap_rate) +
                ",\"channels\":" + std::to_string(g_tap_channels) + "}");
}

// --- keystroke / hotkeys (X11) ------------------------------------------------

struct KeyCombo { unsigned mods = 0; unsigned long keysym = 0; bool ok = false; };

#ifdef TINYJS_X11
static KeyCombo parse_combo(const std::string& combo) {
  KeyCombo out;
  // The words come from combo.h, shared with the other launchers: an unknown
  // word used to become the key here and then be overwritten by the real
  // one, so "hyper+k" grabbed a bare K. Now anything but exactly one key plus
  // known modifiers is refused (ok stays false).
  Combo c = read_combo(combo);
  if (!c.ok) return out;
  if (c.primary || c.ctrl) out.mods |= ControlMask;
  if (c.alt) out.mods |= Mod1Mask;
  if (c.shift) out.mods |= ShiftMask;
  if (c.os_key) out.mods |= Mod4Mask;
  std::string key = c.key;
  static const std::map<std::string, unsigned long> named = {
    {"enter", XK_Return}, {"return", XK_Return}, {"tab", XK_Tab},
    {"space", XK_space}, {"esc", XK_Escape}, {"escape", XK_Escape},
    {"delete", XK_BackSpace}, {"backspace", XK_BackSpace},
    {"forwarddelete", XK_Delete}, {"up", XK_Up}, {"down", XK_Down},
    {"left", XK_Left}, {"right", XK_Right}, {"home", XK_Home}, {"end", XK_End},
    {"pageup", XK_Page_Up}, {"pagedown", XK_Page_Down},
    // X's keysym is "apostrophe"; the other punctuation names (minus,
    // slash, bracketleft…) are keysym names already
    {"quote", XK_apostrophe},
  };
  auto it = named.find(key);
  if (it != named.end()) out.keysym = it->second;
  // Function keys: the parts were lowercased above (letters need that), and
  // XStringToKeysym is case-sensitive — "f12" is NoSymbol where "F12" is a
  // key, so without this every F-key silently answered ok:false here while
  // macOS and Windows both accept them.
  else if (key.size() >= 2 && key[0] == 'f' &&
           key.find_first_not_of("0123456789", 1) == std::string::npos) {
    int n = atoi(key.c_str() + 1);
    if (n >= 1 && n <= 35) out.keysym = XK_F1 + (n - 1);
  }
  else out.keysym = XStringToKeysym(key.c_str());
  out.ok = out.keysym != 0 && out.keysym != NoSymbol;
  return out;
}

static Display* xtest_display() {
  static Display* dpy = XOpenDisplay(nullptr);
  return dpy;
}

static bool do_keystroke(const std::string& combo) {
  Display* dpy = xtest_display();
  if (!dpy) return false;
  int ev, err, maj, min;
  if (!XTestQueryExtension(dpy, &ev, &err, &maj, &min)) return false;
  KeyCombo c = parse_combo(combo);
  if (!c.ok) return false;
  KeyCode key = XKeysymToKeycode(dpy, c.keysym);
  if (!key) return false;
  auto mod_key = [&](unsigned mask) -> KeyCode {
    if (mask == ControlMask) return XKeysymToKeycode(dpy, XK_Control_L);
    if (mask == Mod1Mask) return XKeysymToKeycode(dpy, XK_Alt_L);
    if (mask == ShiftMask) return XKeysymToKeycode(dpy, XK_Shift_L);
    if (mask == Mod4Mask) return XKeysymToKeycode(dpy, XK_Super_L);
    return 0;
  };
  unsigned masks[] = {ControlMask, Mod1Mask, ShiftMask, Mod4Mask};
  std::vector<KeyCode> mod_codes;
  for (unsigned m : masks) {
    if (c.mods & m) {
      KeyCode mk = mod_key(m);
      if (!mk) return false;
      mod_codes.push_back(mk);
    }
  }
  for (KeyCode mk : mod_codes) XTestFakeKeyEvent(dpy, mk, True, 0);
  XTestFakeKeyEvent(dpy, key, True, 0);
  XTestFakeKeyEvent(dpy, key, False, 0);
  for (auto it = mod_codes.rbegin(); it != mod_codes.rend(); ++it)
    XTestFakeKeyEvent(dpy, *it, False, 0);
  XFlush(dpy);
  return true;
}

// global hotkeys via XGrabKey on the root window (X11/XWayland sessions)
struct Hotkey { KeyCode code; unsigned mods; };
static std::map<std::string, Hotkey> g_hotkeys;
static std::set<std::string> g_hotkeys_down;

// Every HOTKEY is followed by one HOTKEYUP: when the key is let go, or when the
// hotkey is removed while it's down.
static void x11_hotkey_up(const std::string& id) {
  if (g_hotkeys_down.erase(id)) pipe_write_line("HOTKEYUP " + id);
}

static GdkFilterReturn hotkey_filter(GdkXEvent* xev, GdkEvent*, gpointer) {
  XEvent* e = (XEvent*)xev;
  if (e->type == KeyRelease) {
    // By key alone: the modifiers may already be up.
    for (auto& kv : g_hotkeys) {
      if (kv.second.code == e->xkey.keycode && g_hotkeys_down.count(kv.first)) {
        x11_hotkey_up(kv.first);
        return GDK_FILTER_REMOVE;
      }
    }
    return GDK_FILTER_CONTINUE;
  }
  if (e->type != KeyPress) return GDK_FILTER_CONTINUE;
  unsigned mods = e->xkey.state & (ControlMask | Mod1Mask | ShiftMask | Mod4Mask);
  for (auto& kv : g_hotkeys) {
    if (kv.second.code == e->xkey.keycode && kv.second.mods == mods) {
      // X repeats the press while the key is held (without releases between:
      // GDK asks for detectable auto-repeat). One hold is one press, as on
      // the other systems.
      if (g_hotkeys_down.insert(kv.first).second) pipe_write_line("HOTKEY " + kv.first);
      return GDK_FILTER_REMOVE;
    }
  }
  return GDK_FILTER_CONTINUE;
}

static bool g_hotkey_filter_installed = false;

static void grab_key(Display* dpy, Window root, KeyCode code, unsigned mods, bool grab) {
  unsigned ignorable[] = {0, LockMask, Mod2Mask, LockMask | Mod2Mask};
  for (unsigned extra : ignorable) {
    if (grab) {
      XGrabKey(dpy, code, mods | extra, root, False, GrabModeAsync, GrabModeAsync);
    } else {
      XUngrabKey(dpy, code, mods | extra, root);
    }
  }
}

static bool on_x11() {
  GdkDisplay* gd = gdk_display_get_default();
#ifdef GDK_WINDOWING_X11
  return GDK_IS_X11_DISPLAY(gd);
#else
  (void)gd;
  return false;
#endif
}

// -> "" once the key is grabbed, else why it wasn't (register() reports it).
static std::string x11_hotkey_register(const std::string& id, const std::string& combo) {
  GdkDisplay* gd = gdk_display_get_default();
#ifdef GDK_WINDOWING_X11
  if (!GDK_IS_X11_DISPLAY(gd)) return "not an X11 display";
  Display* dpy = GDK_DISPLAY_XDISPLAY(gd);
  KeyCombo c = parse_combo(combo);
  KeyCode code = c.ok ? XKeysymToKeycode(dpy, c.keysym) : 0;
  if (!code) return "unknown key";
  bool is_fn = c.keysym >= XK_F1 && c.keysym <= XK_F20;
  if (!c.mods && !is_fn) return "global hotkey requires at least one modifier";
  Window root = DefaultRootWindow(dpy);
  auto it = g_hotkeys.find(id);
  if (it != g_hotkeys.end()) {
    grab_key(dpy, root, it->second.code, it->second.mods, false);
    g_hotkeys.erase(it);
    x11_hotkey_up(id);
  }
  // XGrabKey fails asynchronously (BadAccess when another client holds the
  // combo); the trap syncs and hands back the error instead of crashing.
  gdk_x11_display_error_trap_push(gd);
  grab_key(dpy, root, code, c.mods, true);
  XFlush(dpy);
  if (gdk_x11_display_error_trap_pop(gd)) {
    gdk_x11_display_error_trap_push(gd);
    grab_key(dpy, root, code, c.mods, false);  // drop any variant that did land
    gdk_x11_display_error_trap_pop_ignored(gd);
    return "the system refused it (another app may hold it)";
  }
  g_hotkeys[id] = {code, c.mods};
  if (!g_hotkey_filter_installed) {
    g_hotkey_filter_installed = true;
    GdkScreen* screen = gdk_screen_get_default();
    GdkWindow* rootwin = gdk_screen_get_root_window(screen);
    XSelectInput(dpy, root, KeyPressMask);
    gdk_window_add_filter(rootwin, hotkey_filter, nullptr);
  }
  return "";
#else
  (void)gd; (void)id; (void)combo;
  return "not an X11 display";
#endif
}

static void x11_hotkey_unregister(const std::string& id) {
  GdkDisplay* gd = gdk_display_get_default();
#ifdef GDK_WINDOWING_X11
  if (!GDK_IS_X11_DISPLAY(gd)) return;
  auto it = g_hotkeys.find(id);
  if (it == g_hotkeys.end()) return;
  Display* dpy = GDK_DISPLAY_XDISPLAY(gd);
  grab_key(dpy, DefaultRootWindow(dpy), it->second.code, it->second.mods, false);
  XFlush(dpy);
  g_hotkeys.erase(it);
  x11_hotkey_up(id);
#endif
}
#else
static bool do_keystroke(const std::string&) { return false; }
static bool on_x11() { return false; }
static std::string x11_hotkey_register(const std::string&, const std::string&) {
  return "no X11 support in this build";
}
static void x11_hotkey_unregister(const std::string&) {}
#endif

// --- Wayland global hotkeys: org.freedesktop.portal.GlobalShortcuts ----------
// The portal is dialog-driven (the user approves/rebinds shortcuts once, by
// Wayland's design), and binds the whole set at once — so we accumulate the
// app's shortcuts and (re)bind after the session is ready. Presses arrive as
// Activated signals → HOTKEY <id>, releases as Deactivated → HOTKEYUP <id>.

static std::map<std::string, std::string> g_portal_shortcuts;  // id -> combo
static std::string g_gs_session;      // portal session handle (empty until ready)
static bool g_gs_creating = false;
static bool g_gs_activated_wired = false;

// "cmd+shift+f9" -> "CTRL+SHIFT+F9", as the XDG shortcuts spec wants it: the
// key goes by its xkbcommon name ("Page_Up", "Return"), case included.
static std::string portal_trigger(const std::string& combo) {
  Combo c = read_combo(combo);
  std::string out;
  if (c.primary || c.ctrl) out += "CTRL+";
  if (c.alt) out += "ALT+";
  if (c.shift) out += "SHIFT+";
  if (c.os_key) out += "LOGO+";
  const char* name = nullptr;
#ifdef TINYJS_X11
  name = gdk_keyval_name((guint)parse_combo(combo).keysym);
#endif
  return out + (name ? name : c.key.c_str());
}

static void gs_bind_shortcuts();

static std::set<std::string> g_gs_down;

static void gs_hotkey_up(const std::string& id) {
  if (g_gs_down.erase(id)) pipe_write_line("HOTKEYUP " + id);
}

// (session o, shortcut s, timestamp t, options a{sv}), for both signals.
// Reading them as (os a{sv}) failed, so hotkeys never fired on Wayland
// (through 0.84.2).
static void gs_on_signal(GDBusConnection*, const gchar*, const gchar*, const gchar*,
                         const gchar* signal, GVariant* params, gpointer) {
  if (!g_variant_is_of_type(params, G_VARIANT_TYPE("(osta{sv})"))) return;
  const gchar* session = nullptr;
  const gchar* shortcut_id = nullptr;
  g_variant_get_child(params, 0, "&o", &session);
  g_variant_get_child(params, 1, "&s", &shortcut_id);
  if (g_gs_session != session || !g_portal_shortcuts.count(shortcut_id)) return;
  std::string id = shortcut_id;
  if (!strcmp(signal, "Deactivated")) { gs_hotkey_up(id); return; }
  if (g_gs_down.insert(id).second) pipe_write_line("HOTKEY " + id);
}

static void gs_wire_activated(GDBusConnection* bus) {
  if (g_gs_activated_wired) return;
  g_gs_activated_wired = true;
  for (const char* signal : {"Activated", "Deactivated"})
    g_dbus_connection_signal_subscribe(bus, "org.freedesktop.portal.Desktop",
        "org.freedesktop.portal.GlobalShortcuts", signal,
        "/org/freedesktop/portal/desktop", nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
        gs_on_signal, nullptr, nullptr);
}

// subscribe to a portal Request's Response, invoking cb(results) once (then
// unsubscribing itself). cb runs only on a success (code 0) response.
struct PortalWait {
  GDBusConnection* bus;
  guint sub;
  std::function<void(GVariant*)> cb;
};

static void portal_await_response(GDBusConnection* bus, const std::string& request_path,
                                  std::function<void(GVariant*)> cb) {
  auto* w = new PortalWait{bus, 0, std::move(cb)};
  w->sub = g_dbus_connection_signal_subscribe(bus, "org.freedesktop.portal.Desktop",
      "org.freedesktop.portal.Request", "Response", request_path.c_str(), nullptr,
      G_DBUS_SIGNAL_FLAGS_NONE,
      [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*,
         GVariant* params, gpointer data) {
        auto* w = (PortalWait*)data;
        guint32 code = 0;
        GVariant* results = nullptr;
        g_variant_get(params, "(u@a{sv})", &code, &results);
        if (code == 0) w->cb(results);
        if (results) g_variant_unref(results);
        g_dbus_connection_signal_unsubscribe(w->bus, w->sub);  // one-shot
      }, w, [](gpointer data) { delete (PortalWait*)data; });
}

static std::string portal_sender_token(GDBusConnection* bus, const char* prefix,
                                       std::string& out_token) {
  const char* unique = g_dbus_connection_get_unique_name(bus);
  std::string sender = unique ? unique + 1 : "";
  for (auto& c : sender) if (c == '.') c = '_';
  out_token = std::string(prefix) + std::to_string(g_get_monotonic_time() % 1000000);
  return "/org/freedesktop/portal/desktop/request/" + sender + "/" + out_token;
}

static void gs_bind_shortcuts() {
  GDBusConnection* bus = session_bus();
  if (!bus || g_gs_session.empty()) return;
  GVariantBuilder shortcuts;
  g_variant_builder_init(&shortcuts, G_VARIANT_TYPE("a(sa{sv})"));
  for (auto& kv : g_portal_shortcuts) {
    GVariantBuilder meta;
    g_variant_builder_init(&meta, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&meta, "{sv}", "description",
        g_variant_new_string((g_app_name + ": " + kv.first).c_str()));
    std::string trig = portal_trigger(kv.second);
    if (!trig.empty()) {
      g_variant_builder_add(&meta, "{sv}", "preferred_trigger",
          g_variant_new_string(trig.c_str()));
    }
    g_variant_builder_add(&shortcuts, "(sa{sv})", kv.first.c_str(), &meta);
  }
  std::string token;
  std::string req = portal_sender_token(bus, "tjbind", token);
  GVariantBuilder opts;
  g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
  g_variant_builder_add(&opts, "{sv}", "handle_token", g_variant_new_string(token.c_str()));
  g_dbus_connection_call(bus, "org.freedesktop.portal.Desktop",
      "/org/freedesktop/portal/desktop", "org.freedesktop.portal.GlobalShortcuts",
      "BindShortcuts",
      g_variant_new("(oa(sa{sv})sa{sv})", g_gs_session.c_str(), &shortcuts, "", &opts),
      G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 30000, nullptr, nullptr, nullptr);
}

static void gs_create_session() {
  if (g_gs_creating || !g_gs_session.empty()) return;
  GDBusConnection* bus = session_bus();
  if (!bus) return;
  g_gs_creating = true;
  gs_wire_activated(bus);
  std::string session_token = "tjgs" + std::to_string(g_get_monotonic_time() % 1000000);
  std::string handle_token;
  std::string req = portal_sender_token(bus, "tjgscreate", handle_token);
  portal_await_response(bus, req, [](GVariant* results) {
    const gchar* handle = nullptr;
    if (results && g_variant_lookup(results, "session_handle", "&s", &handle) && handle) {
      g_gs_session = handle;
    }
    g_gs_creating = false;
    if (!g_gs_session.empty()) gs_bind_shortcuts();
  });
  GVariantBuilder opts;
  g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
  g_variant_builder_add(&opts, "{sv}", "handle_token", g_variant_new_string(handle_token.c_str()));
  g_variant_builder_add(&opts, "{sv}", "session_handle_token",
      g_variant_new_string(session_token.c_str()));
  g_dbus_connection_call(bus, "org.freedesktop.portal.Desktop",
      "/org/freedesktop/portal/desktop", "org.freedesktop.portal.GlobalShortcuts",
      "CreateSession", g_variant_new("(a{sv})", &opts),
      G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 30000, nullptr, nullptr, nullptr);
}

// -> "" when registered (on Wayland: handed to the GlobalShortcuts portal,
// which then asks the user), else why not. Logged either way it fails.
static std::string hotkey_register(const std::string& id, const std::string& combo) {
  // Same rule as the other launchers (combo.h): never register a combo that
  // isn't exactly one key plus known modifiers — on X11 that used to be a
  // root-window grab of a bare key, swallowing it in every app.
  std::string why;
  if (!read_combo(combo).ok) why = "needs exactly one key plus modifiers";
  else if (on_x11()) why = x11_hotkey_register(id, combo);
  else {
    g_portal_shortcuts[id] = combo;
    if (g_gs_session.empty()) gs_create_session();  // binds once ready
    else gs_bind_shortcuts();
  }
  if (!why.empty())
    std::fprintf(stderr, "tinyjs: hotkey \"%s\" not registered: %s\n", combo.c_str(), why.c_str());
  return why;
}

static void hotkey_unregister(const std::string& id) {
  if (on_x11()) { x11_hotkey_unregister(id); return; }
  gs_hotkey_up(id);
  g_portal_shortcuts.erase(id);
  if (!g_gs_session.empty()) gs_bind_shortcuts();
}

// --- opt-in outside-the-window mouse tracking: ScreenCast portal -------------
// The one sanctioned route to global cursor coords on Wayland: a ScreenCast
// session with cursor_mode METADATA — the compositor asks the user once (a
// restore token round-trips through the backend's store so re-runs skip the
// dialog), shows its sharing indicator while armed, and cursor positions ride
// the PipeWire stream as spa_meta_cursor; the pixels are never mapped. Armed
// ONLY by an explicit MOUSETRACK from mouseTracking.start(). On X11 the plain
// path is already global, so start() is a cheap ok; built without libpipewire
// it answers 'unsupported'.

#ifdef TINYJS_PIPEWIRE

static std::vector<std::string> g_mt_qids;  // starts awaiting the portal dance
static std::string g_mt_session;            // portal session object path
static std::string g_mt_token;              // restore token from the last grant
static bool g_mt_starting = false;
static pw_thread_loop* g_mt_pw_loop = nullptr;
static pw_context* g_mt_pw_ctx = nullptr;
static pw_core* g_mt_pw_core = nullptr;
static pw_stream* g_mt_pw_stream = nullptr;
static spa_hook g_mt_pw_listener;
static std::atomic<int> g_mt_off_x{0}, g_mt_off_y{0};  // stream origin (logical)
static std::atomic<int> g_mt_log_w{0}, g_mt_log_h{0};  // stream size (logical)
static std::atomic<int> g_mt_buf_w{0}, g_mt_buf_h{0};  // negotiated buffer size

static void mt_reply_all(const std::string& json) {
  g_mt_starting = false;
  for (auto& q : g_mt_qids) send_got(q, json);
  g_mt_qids.clear();
}
static void mt_fail_all(const char* code, const std::string& msg) {
  mt_reply_all("{\"ok\":false,\"code\":\"" + std::string(code) +
               "\",\"message\":" + json_escape(msg) + "}");
}
static void mt_ok_all() {
  mt_reply_all("{\"ok\":true,\"restoreToken\":" +
               (g_mt_token.empty() ? "null" : json_escape(g_mt_token)) + "}");
}

// like portal_await_response, but the callback also sees denials (code != 0)
struct MtWait {
  GDBusConnection* bus;
  guint sub;
  std::function<void(guint32, GVariant*)> cb;
};
static void mt_await(GDBusConnection* bus, const std::string& request_path,
                     std::function<void(guint32, GVariant*)> cb) {
  auto* w = new MtWait{bus, 0, std::move(cb)};
  w->sub = g_dbus_connection_signal_subscribe(bus, "org.freedesktop.portal.Desktop",
      "org.freedesktop.portal.Request", "Response", request_path.c_str(), nullptr,
      G_DBUS_SIGNAL_FLAGS_NONE,
      [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*,
         GVariant* params, gpointer data) {
        auto* w = (MtWait*)data;
        guint32 code = 0;
        GVariant* results = nullptr;
        g_variant_get(params, "(u@a{sv})", &code, &results);
        w->cb(code, results);
        if (results) g_variant_unref(results);
        g_dbus_connection_signal_unsubscribe(w->bus, w->sub);  // one-shot
      }, w, [](gpointer data) { delete (MtWait*)data; });
}

static void mt_on_param_changed(void*, uint32_t id, const struct spa_pod* param) {
  if (!param || id != SPA_PARAM_Format) return;
  uint32_t mtype = 0, msub = 0;
  if (spa_format_parse(param, &mtype, &msub) < 0 || mtype != SPA_MEDIA_TYPE_video)
    return;
  struct spa_video_info_raw raw;
  memset(&raw, 0, sizeof raw);
  if (spa_format_video_raw_parse(param, &raw) >= 0) {
    g_mt_buf_w = (int)raw.size.width;
    g_mt_buf_h = (int)raw.size.height;
  }
  // announce that we take cursor metadata on the buffers (bitmap included in
  // the size range because compositors attach one whether or not we care)
  uint8_t buf[1024];
  struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
  int base = (int)(sizeof(struct spa_meta_cursor) + sizeof(struct spa_meta_bitmap));
  const struct spa_pod* params[1];
  params[0] = (const struct spa_pod*)spa_pod_builder_add_object(&b,
      SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
      SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Cursor),
      SPA_PARAM_META_size,
      SPA_POD_CHOICE_RANGE_Int(base + 64 * 64 * 4, base, base + 512 * 512 * 4));
  pw_stream_update_params(g_mt_pw_stream, params, 1);
}

static void mt_on_process(void*) {
  // drain the queue — only the newest cursor fix matters
  struct pw_buffer* b = nullptr;
  struct pw_buffer* last = nullptr;
  while ((b = pw_stream_dequeue_buffer(g_mt_pw_stream))) {
    if (last) pw_stream_queue_buffer(g_mt_pw_stream, last);
    last = b;
  }
  if (!last) return;
  struct spa_meta_cursor* mc = (struct spa_meta_cursor*)spa_buffer_find_meta_data(
      last->buffer, SPA_META_Cursor, sizeof(struct spa_meta_cursor));
  if (mc && spa_meta_cursor_is_valid(mc)) {
    // metadata is in buffer pixels; the stream may be physical-resolution
    // while the desktop talks logical — rescale by the portal-reported size
    double x = mc->position.x, y = mc->position.y;
    int bw = g_mt_buf_w.load(), bh = g_mt_buf_h.load();
    int lw = g_mt_log_w.load(), lh = g_mt_log_h.load();
    if (bw > 0 && lw > 0 && bw != lw) x = x * lw / bw;
    if (bh > 0 && lh > 0 && bh != lh) y = y * lh / bh;
    g_mt_px = g_mt_off_x.load() + (int)(x + 0.5);
    g_mt_py = g_mt_off_y.load() + (int)(y + 0.5);
    g_mt_have = true;
  }
  pw_stream_queue_buffer(g_mt_pw_stream, last);
}

static const struct pw_stream_events g_mt_stream_events = [] {
  pw_stream_events ev{};
  ev.version = PW_VERSION_STREAM_EVENTS;
  ev.param_changed = mt_on_param_changed;
  ev.process = mt_on_process;
  return ev;
}();

static void mt_pw_teardown() {
  if (g_mt_pw_loop) pw_thread_loop_stop(g_mt_pw_loop);
  if (g_mt_pw_stream) { pw_stream_destroy(g_mt_pw_stream); g_mt_pw_stream = nullptr; }
  if (g_mt_pw_core) { pw_core_disconnect(g_mt_pw_core); g_mt_pw_core = nullptr; }
  if (g_mt_pw_ctx) { pw_context_destroy(g_mt_pw_ctx); g_mt_pw_ctx = nullptr; }
  if (g_mt_pw_loop) { pw_thread_loop_destroy(g_mt_pw_loop); g_mt_pw_loop = nullptr; }
}

static bool mt_pw_connect(int fd, guint32 node) {
  static bool pw_inited = false;
  if (!pw_inited) { pw_init(nullptr, nullptr); pw_inited = true; }
  g_mt_pw_loop = pw_thread_loop_new("tinyjs-mousetrack", nullptr);
  if (!g_mt_pw_loop) return false;
  g_mt_pw_ctx = pw_context_new(pw_thread_loop_get_loop(g_mt_pw_loop), nullptr, 0);
  if (!g_mt_pw_ctx || pw_thread_loop_start(g_mt_pw_loop) < 0) { mt_pw_teardown(); return false; }
  pw_thread_loop_lock(g_mt_pw_loop);
  g_mt_pw_core = pw_context_connect_fd(g_mt_pw_ctx, fd, nullptr, 0);
  if (!g_mt_pw_core) { pw_thread_loop_unlock(g_mt_pw_loop); mt_pw_teardown(); return false; }
  g_mt_pw_stream = pw_stream_new(g_mt_pw_core, "tinyjs mouse tracking",
      pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture",
                        PW_KEY_MEDIA_ROLE, "Screen", nullptr));
  if (!g_mt_pw_stream) { pw_thread_loop_unlock(g_mt_pw_loop); mt_pw_teardown(); return false; }
  pw_stream_add_listener(g_mt_pw_stream, &g_mt_pw_listener, &g_mt_stream_events, nullptr);
  uint8_t buf[1024];
  struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
  struct spa_rectangle rdef{1920, 1080}, rmin{1, 1}, rmax{16384, 16384};
  struct spa_fraction fdef{30, 1}, fmin{0, 1}, fmax{1000, 1};
  const struct spa_pod* params[1];
  params[0] = (const struct spa_pod*)spa_pod_builder_add_object(&b,
      SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
      SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
      SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
      SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(5,
          SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_RGBx,
          SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_RGBA),
      SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&rdef, &rmin, &rmax),
      SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&fdef, &fmin, &fmax));
  int rc = pw_stream_connect(g_mt_pw_stream, PW_DIRECTION_INPUT, node,
                             PW_STREAM_FLAG_AUTOCONNECT, params, 1);
  pw_thread_loop_unlock(g_mt_pw_loop);
  if (rc < 0) { mt_pw_teardown(); return false; }
  return true;
}

static void mt_open_remote(guint32 node) {
  GDBusConnection* bus = session_bus();
  GVariantBuilder opts;
  g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
  GError* err = nullptr;
  GUnixFDList* fds = nullptr;
  GVariant* r = g_dbus_connection_call_with_unix_fd_list_sync(bus,
      "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
      "org.freedesktop.portal.ScreenCast", "OpenPipeWireRemote",
      g_variant_new("(oa{sv})", g_mt_session.c_str(), &opts),
      G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, 10000, nullptr, &fds,
      nullptr, &err);
  if (!r || !fds) {
    mt_fail_all("failed", err ? err->message : "OpenPipeWireRemote failed");
    g_clear_error(&err);
    return;
  }
  gint32 hidx = -1;
  g_variant_get(r, "(h)", &hidx);
  g_variant_unref(r);
  int fd = g_unix_fd_list_get(fds, hidx, nullptr);
  g_object_unref(fds);
  if (fd < 0) { mt_fail_all("failed", "no PipeWire fd in portal reply"); return; }
  if (!mt_pw_connect(fd, node)) {  // connect_fd owns fd on success
    mt_fail_all("failed", "PipeWire connect failed");
    return;
  }
  g_mt_active = true;
  mt_ok_all();
}

static void mt_portal_start(const std::string& restore) {
  GDBusConnection* bus = session_bus();
  if (!bus) { mt_fail_all("failed", "no session bus"); return; }
  std::string session_token = "tjmt" + std::to_string(g_get_monotonic_time() % 1000000);
  std::string handle_token;
  std::string req = portal_sender_token(bus, "tjmtc", handle_token);
  std::string restore_copy = restore;
  mt_await(bus, req, [bus, restore_copy](guint32 code, GVariant* results) {
    if (code != 0) { mt_fail_all("denied", "screen-cast session refused"); return; }
    const gchar* handle = nullptr;
    if (!results || !g_variant_lookup(results, "session_handle", "&s", &handle) || !handle) {
      mt_fail_all("failed", "portal returned no session");
      return;
    }
    g_mt_session = handle;
    std::string tok2;
    std::string req2 = portal_sender_token(bus, "tjmts", tok2);
    mt_await(bus, req2, [bus](guint32 code2, GVariant*) {
      if (code2 != 0) { mt_fail_all("denied", "source selection refused"); return; }
      std::string tok3;
      std::string req3 = portal_sender_token(bus, "tjmtg", tok3);
      mt_await(bus, req3, [](guint32 code3, GVariant* res3) {
        if (code3 != 0) { mt_fail_all("denied", "screen share not granted"); return; }
        GVariant* streams = res3
            ? g_variant_lookup_value(res3, "streams", G_VARIANT_TYPE("a(ua{sv})")) : nullptr;
        guint32 node = 0;
        bool got = false;
        if (streams) {
          GVariantIter it;
          g_variant_iter_init(&it, streams);
          GVariant* props = nullptr;
          if (g_variant_iter_next(&it, "(u@a{sv})", &node, &props)) {
            got = true;
            // the source's place in the desktop's logical layout — maps
            // stream coords to the same global space screens() speaks
            gint32 sx = 0, sy = 0, sw = 0, sh = 0;
            if (props && g_variant_lookup(props, "position", "(ii)", &sx, &sy)) {
              g_mt_off_x = sx;
              g_mt_off_y = sy;
            }
            if (props && g_variant_lookup(props, "size", "(ii)", &sw, &sh)) {
              g_mt_log_w = sw;
              g_mt_log_h = sh;
            }
            if (props) g_variant_unref(props);
          }
          g_variant_unref(streams);
        }
        const gchar* rtok = nullptr;
        if (res3 && g_variant_lookup(res3, "restore_token", "&s", &rtok) && rtok)
          g_mt_token = rtok;
        if (!got) { mt_fail_all("failed", "no stream in portal response"); return; }
        mt_open_remote(node);
      });
      GVariantBuilder o3;
      g_variant_builder_init(&o3, G_VARIANT_TYPE("a{sv}"));
      g_variant_builder_add(&o3, "{sv}", "handle_token", g_variant_new_string(tok3.c_str()));
      g_dbus_connection_call(bus, "org.freedesktop.portal.Desktop",
          "/org/freedesktop/portal/desktop", "org.freedesktop.portal.ScreenCast", "Start",
          g_variant_new("(osa{sv})", g_mt_session.c_str(), "", &o3),
          G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 120000, nullptr, nullptr, nullptr);
    });
    GVariantBuilder o2;
    g_variant_builder_init(&o2, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&o2, "{sv}", "handle_token", g_variant_new_string(tok2.c_str()));
    g_variant_builder_add(&o2, "{sv}", "types", g_variant_new_uint32(1));        // MONITOR
    g_variant_builder_add(&o2, "{sv}", "multiple", g_variant_new_boolean(FALSE));
    g_variant_builder_add(&o2, "{sv}", "cursor_mode", g_variant_new_uint32(4));  // METADATA
    g_variant_builder_add(&o2, "{sv}", "persist_mode", g_variant_new_uint32(2)); // until revoked
    if (!restore_copy.empty())
      g_variant_builder_add(&o2, "{sv}", "restore_token",
                            g_variant_new_string(restore_copy.c_str()));
    g_dbus_connection_call(bus, "org.freedesktop.portal.Desktop",
        "/org/freedesktop/portal/desktop", "org.freedesktop.portal.ScreenCast",
        "SelectSources", g_variant_new("(oa{sv})", g_mt_session.c_str(), &o2),
        G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 30000, nullptr, nullptr, nullptr);
  });
  GVariantBuilder opts;
  g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
  g_variant_builder_add(&opts, "{sv}", "handle_token",
                        g_variant_new_string(handle_token.c_str()));
  g_variant_builder_add(&opts, "{sv}", "session_handle_token",
                        g_variant_new_string(session_token.c_str()));
  g_dbus_connection_call(bus, "org.freedesktop.portal.Desktop",
      "/org/freedesktop/portal/desktop", "org.freedesktop.portal.ScreenCast",
      "CreateSession", g_variant_new("(a{sv})", &opts),
      G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 30000, nullptr, nullptr, nullptr);
}

#endif  // TINYJS_PIPEWIRE

static void mt_start(const std::string& qid, const std::string& restore) {
  // A REAL X11 session tracks globally already — nothing to arm. XWayland
  // (GDK on x11 with a Wayland compositor underneath, the windowPlacement
  // case) does NOT count: its pointer query freezes whenever the cursor is
  // over a native Wayland surface, so it takes the portal like everyone else.
  if (on_x11() && !g_getenv("WAYLAND_DISPLAY")) {
    send_got(qid, "{\"ok\":true,\"restoreToken\":null}");
    return;
  }
#ifndef TINYJS_PIPEWIRE
  (void)restore;
  // Compiled out, not missing at runtime — no package the USER installs can
  // add code to this binary, so unlike the EQ's spawned pw-cli tools there is
  // nothing for system.requirements to prompt for. Name both fixes: a source
  // build wants the dev package + rebuild; a download this old wants updating
  // (CI ships PipeWire compiled in now).
  send_got(qid, "{\"ok\":false,\"code\":\"unsupported\",\"message\":"
                "\"this launcher was built without PipeWire — for a source "
                "build, install libpipewire-0.3-dev (or your distro's "
                "equivalent) and re-run setup.sh; for a downloaded tinyjs, "
                "update it (current releases ship with PipeWire)\"}");
#else
  if (g_mt_active) {
    send_got(qid, "{\"ok\":true,\"restoreToken\":" +
                  (g_mt_token.empty() ? "null" : json_escape(g_mt_token)) + "}");
    return;
  }
  g_mt_qids.push_back(qid);
  if (g_mt_starting) return;  // one dance; every waiter gets the answer
  g_mt_starting = true;
  mt_portal_start(restore);
#endif
}

static void mt_stop() {
#ifdef TINYJS_PIPEWIRE
  g_mt_active = false;
  g_mt_have = false;
  g_mt_calib.clear();
  mt_pw_teardown();
  if (!g_mt_session.empty()) {
    // closing the session stops the stream and drops the sharing indicator
    GDBusConnection* bus = session_bus();
    if (bus)
      g_dbus_connection_call(bus, "org.freedesktop.portal.Desktop",
          g_mt_session.c_str(), "org.freedesktop.portal.Session", "Close",
          nullptr, nullptr, G_DBUS_CALL_FLAGS_NONE, 5000, nullptr, nullptr, nullptr);
    g_mt_session.clear();
  }
#endif
}

// --- shell / login / sound / capture / pdf / thumb / say ---------------------

static void do_shell(const std::string& qid, const std::string& rest) {
  auto f = split_tabs(rest);
  std::string op = tab_field(f, 0);
  std::string target = wire_unescape(tab_field(f, 1));
  auto ok = [&]() { send_got(qid, "{\"ok\":true,\"error\":null}"); };
  auto fail = [&](const std::string& e) {
    send_got(qid, "{\"ok\":false,\"error\":" + json_escape(e) + "}");
  };

  if (op == "open") {
    std::string uri = target;
    if (!uri.empty() && uri[0] == '/') {
      if (!file_exists(uri)) { fail("no such file"); return; }
      char* u = g_filename_to_uri(uri.c_str(), nullptr, nullptr);
      if (!u) { fail("bad path"); return; }
      uri = u;
      g_free(u);
    } else {
      size_t col = uri.find(':');
      if (col != std::string::npos) {
        std::string sch = uri.substr(0, col);
        for (auto& c : sch) c = (char)g_ascii_tolower(c);
        if (sch == "javascript" || sch == "vbscript" || sch == "data") {
          fail("blocked URL scheme");
          return;
        }
      }
    }
    GError* err = nullptr;
    if (g_app_info_launch_default_for_uri(uri.c_str(), nullptr, &err)) ok();
    else {
      fail(err ? err->message : "no application registered for URL");
      g_clear_error(&err);
    }
    return;
  }

  if (op == "reveal") {
    if (!file_exists(target)) { fail("no such file"); return; }
    char* uri = g_filename_to_uri(target.c_str(), nullptr, nullptr);
    GDBusConnection* bus = session_bus();
    bool done = false;
    if (bus && uri) {
      GVariantBuilder uris;
      g_variant_builder_init(&uris, G_VARIANT_TYPE("as"));
      g_variant_builder_add(&uris, "s", uri);
      GVariant* r = g_dbus_connection_call_sync(bus,
          "org.freedesktop.FileManager1", "/org/freedesktop/FileManager1",
          "org.freedesktop.FileManager1", "ShowItems",
          g_variant_new("(ass)", &uris, ""), nullptr,
          G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, nullptr);
      if (r) { g_variant_unref(r); done = true; }
    }
    if (uri) g_free(uri);
    if (!done) {
      // fall back to opening the parent directory
      char* dir = g_path_get_dirname(target.c_str());
      char* duri = g_filename_to_uri(dir, nullptr, nullptr);
      done = duri && g_app_info_launch_default_for_uri(duri, nullptr, nullptr);
      g_free(dir);
      if (duri) g_free(duri);
    }
    done ? ok() : fail("could not reveal");
    return;
  }

  if (op == "trash") {
    GFile* file = g_file_new_for_path(target.c_str());
    GError* err = nullptr;
    bool done = g_file_trash(file, nullptr, &err);
    g_object_unref(file);
    if (done) ok();
    else {
      fail(err ? err->message : "could not trash");
      g_clear_error(&err);
    }
    return;
  }

  fail("unknown shell op");
}

// launch-at-login: an autostart .desktop for the app the backend runs as.
// The launcher's parent IS the backend (the built app binary in packaged
// apps; tjs in dev — which we refuse, matching Windows).
static std::string parent_exe() {
  char buf[4096];
  std::string link = "/proc/" + std::to_string(getppid()) + "/exe";
  ssize_t n = readlink(link.c_str(), buf, sizeof buf - 1);
  if (n <= 0) return "";
  buf[n] = 0;
  return buf;
}

static std::string desktop_clean_line(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (unsigned char c : s) {
    if (c == '\r' || c == '\n' || c == 0) continue;
    out += (char)c;
  }
  return out;
}

// Two layers (Desktop Entry spec, "The Exec key"): Exec quoting escapes
// \ " $ ` with a backslash, then the key-file string layer escapes every
// backslash again. Without the second layer GLib refuses the whole value
// (`\"`, `\$` are not key-file escapes) and the entry never launches.
static std::string desktop_exec_quote(const std::string& arg) {
  std::string out = "\"";
  for (unsigned char c : arg) {
    if (c == '\r' || c == '\n' || c == 0) continue;
    if (c == '\\') out += "\\\\\\\\";
    else if (c == '"' || c == '$' || c == '`') { out += "\\\\"; out += (char)c; }
    else if (c == '%') out += "%%";
    else out += (char)c;
  }
  out += "\"";
  return out;
}

static std::string autostart_path() {
  const char* cfg = getenv("XDG_CONFIG_HOME");
  std::string base = cfg && *cfg ? cfg : home_dir() + "/.config";
  std::string safe_id;
  for (unsigned char c : g_app_id) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-') safe_id += (char)c;
  }
  while (!safe_id.empty() && safe_id[0] == '.') safe_id.erase(0, 1);
  if (safe_id.empty() || safe_id.find("..") != std::string::npos) safe_id = "tinyjs-app";
  return base + "/autostart/" + safe_id + ".desktop";
}

static void do_login(const std::string& qid, const std::string& rest) {
  std::string op = rest.substr(0, rest.find('\t'));
  std::string exe = parent_exe();
  const std::string del_sfx = " (deleted)";
  if (exe.size() > del_sfx.size() &&
      exe.compare(exe.size() - del_sfx.size(), del_sfx.size(), del_sfx) == 0) {
    exe.erase(exe.size() - del_sfx.size());
  }
  std::string base = exe.substr(exe.rfind('/') + 1);
  if (exe.empty() || base == "tjs") {
    send_got(qid, "{\"status\":\"unsupported\",\"ok\":false,\"error\":null}");
    return;
  }
  std::string path = autostart_path();
  if (op == "get") {
    send_got(qid, std::string("{\"status\":\"") +
             (file_exists(path) ? "enabled" : "disabled") + "\",\"ok\":true,\"error\":null}");
    return;
  }
  if (op.rfind("set ", 0) == 0) {
    bool enable = op.substr(4, 1) == "1";
    if (!enable) {
      unlink(path.c_str());
      send_got(qid, "{\"status\":\"disabled\",\"ok\":true,\"error\":null}");
      return;
    }
    char* dir = g_path_get_dirname(path.c_str());
    g_mkdir_with_parents(dir, 0755);
    g_free(dir);
    std::string desktop = "[Desktop Entry]\nType=Application\nName=" +
        desktop_clean_line(g_app_name) +
        "\nExec=" + desktop_exec_quote(exe) +
        "\nTerminal=false\nX-GNOME-Autostart-enabled=true\n";
    bool ok = g_file_set_contents(path.c_str(), desktop.c_str(), desktop.size(), nullptr);
    send_got(qid, ok ? "{\"status\":\"enabled\",\"ok\":true,\"error\":null}"
                     : "{\"status\":\"disabled\",\"ok\":false,\"error\":\"write failed\"}");
    return;
  }
  send_got(qid, "{\"status\":\"unsupported\",\"ok\":false,\"error\":null}");
}

static void do_sound(const std::string& qid, const std::string& rest) {
  std::string target = wire_unescape(rest);
  if (target.empty()) {
    gdk_display_beep(gdk_display_get_default());
    send_got(qid, "{\"ok\":true}");
    return;
  }
  std::string path = target;
  if (!file_exists(path)) {
    bool safe_theme = !target.empty() && target[0] != '-' &&
                      target.find('/') == std::string::npos &&
                      target.find("..") == std::string::npos;
    if (safe_theme) {
      // a system sound name — try the freedesktop sound theme
      for (const char* ext : {".oga", ".ogg", ".wav"}) {
        std::string cand = "/usr/share/sounds/freedesktop/stereo/" + target + ext;
        if (file_exists(cand)) { path = cand; break; }
      }
    }
  }
  if (!file_exists(path)) { send_got(qid, "{\"ok\":false}"); return; }
  for (const char* player : {"paplay", "pw-play", "aplay"}) {
    char* exe_path = g_find_program_in_path(player);
    if (!exe_path) continue;
    std::string cmd = std::string(exe_path);
    g_free(exe_path);
    const gchar* argv[] = {cmd.c_str(), "--", path.c_str(), nullptr};
    GError* err = nullptr;
    if (g_spawn_async(nullptr, (gchar**)argv, nullptr,
                      (GSpawnFlags)(G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL),
                      nullptr, nullptr, nullptr, &err)) {
      send_got(qid, "{\"ok\":true}");
      return;
    }
    g_clear_error(&err);
  }
  send_got(qid, "{\"ok\":false}");
}

static void do_capture(const std::string& qid, const std::string&) {
  // X11/XWayland: grab the root window. Pure Wayland: the root pixmap is
  // black/unavailable — report unsupported (the Screenshot portal needs a
  // user dialog; see TODO-linux.md).
  GdkWindow* root = gdk_screen_get_root_window(gdk_screen_get_default());
  int w = gdk_window_get_width(root), h = gdk_window_get_height(root);
  GdkPixbuf* pix = gdk_pixbuf_get_from_window(root, 0, 0, w, h);
  if (!pix) {
    send_got(qid, "{\"ok\":false,\"error\":\"screen capture needs an X11 session (Wayland: unsupported)\"}");
    return;
  }
  std::string td = private_tmp_dir();
  if (td.empty()) { g_object_unref(pix); send_got(qid, "{\"ok\":false,\"error\":\"could not save capture\"}"); return; }
  std::string path = td + "/capture-" + std::to_string(g_get_monotonic_time()) + "-" + tf::rand_hex(4) + ".png";
  bool ok = gdk_pixbuf_save(pix, path.c_str(), "png", nullptr, NULL);
  if (ok) chmod(path.c_str(), 0600);
  int pw = gdk_pixbuf_get_width(pix), ph = gdk_pixbuf_get_height(pix);
  g_object_unref(pix);
  if (!ok) { send_got(qid, "{\"ok\":false,\"error\":\"could not save capture\"}"); return; }
  send_got(qid, "{\"ok\":true,\"path\":" + json_escape(path) +
                ",\"width\":" + std::to_string(pw) +
                ",\"height\":" + std::to_string(ph) + "}");
}

// SNAP: the page as it looks now. WebKit draws it, so this works on Wayland.
static void do_snap(const std::string& qid, const std::string& rest,
                    const std::string& winid) {
  WebKitWebView* target = wv_for(winid);
  if (!target) { send_got(qid, "{\"ok\":false,\"error\":\"no such window\"}"); return; }
  // WebKitGTK has no size to draw at before the window's first show
  if (!gtk_widget_get_realized(GTK_WIDGET(target))) {
    send_got(qid, "{\"ok\":false,\"error\":\"the window hasn't been shown yet\"}");
    return;
  }
  std::string path = wire_unescape(rest);
  bool temp = path.empty();
  if (temp) {
    std::string td = private_tmp_dir();
    if (td.empty()) { send_got(qid, "{\"ok\":false,\"error\":\"no temp folder\"}"); return; }
    path = td + "/snap-" + std::to_string(g_get_monotonic_time()) + "-" + tf::rand_hex(4) + ".png";
  }
  struct Ctx { std::string qid, path; bool temp; };
  webkit_web_view_get_snapshot(target, WEBKIT_SNAPSHOT_REGION_VISIBLE,
    WEBKIT_SNAPSHOT_OPTIONS_NONE, nullptr,
    +[](GObject* src, GAsyncResult* res, gpointer data) {
      Ctx* c = (Ctx*)data;
      GError* err = nullptr;
      cairo_surface_t* s = webkit_web_view_get_snapshot_finish(WEBKIT_WEB_VIEW(src), res, &err);
      std::string why = err ? err->message : "snapshot failed";
      g_clear_error(&err);
      int w = s ? cairo_image_surface_get_width(s) : 0;
      int h = s ? cairo_image_surface_get_height(s) : 0;
      bool ok = false;
      if (w > 0 && h > 0) {
        cairo_status_t st = cairo_surface_write_to_png(s, c->path.c_str());
        ok = st == CAIRO_STATUS_SUCCESS;
        if (!ok) why = "could not write " + c->path;
        else if (c->temp) chmod(c->path.c_str(), 0600);
      }
      if (s) cairo_surface_destroy(s);
      send_got(c->qid, ok ? "{\"ok\":true,\"path\":" + json_escape(c->path) +
                              ",\"width\":" + std::to_string(w) +
                              ",\"height\":" + std::to_string(h) + "}"
                          : "{\"ok\":false,\"error\":" + json_escape(why) + "}");
      delete c;
    }, new Ctx{qid, path, temp});
}

// winid empty = the main window; a secondary window prints ITS page (a
// multi-window app's ⌘P belongs to the document window, not the main one).
static void do_pdf(const std::string& qid, const std::string& rest,
                   const std::string& winid) {
  std::string path = wire_unescape(rest);
  if (path.empty()) { send_got(qid, "{\"ok\":false,\"error\":\"no path\"}"); return; }
  WebKitWebView* target = wv_for(winid);
  if (!target) { send_got(qid, "{\"ok\":false,\"error\":\"no such window\"}"); return; }
  WebKitPrintOperation* op = webkit_print_operation_new(target);
  GtkPrintSettings* settings = gtk_print_settings_new();
  gtk_print_settings_set(settings, GTK_PRINT_SETTINGS_PRINTER, "Print to File");
  gtk_print_settings_set(settings, GTK_PRINT_SETTINGS_OUTPUT_FILE_FORMAT, "pdf");
  char* uri = g_filename_to_uri(path.c_str(), nullptr, nullptr);
  if (uri) {
    gtk_print_settings_set(settings, GTK_PRINT_SETTINGS_OUTPUT_URI, uri);
    g_free(uri);
  }
  webkit_print_operation_set_print_settings(op, settings);
  g_object_unref(settings);
  // "finished" fires even after "failed" — judge success by the output file.
  struct Ctx { std::string qid, path; };
  Ctx* ctx = new Ctx{qid, path};
  g_signal_connect_data(op, "finished",
    G_CALLBACK(+[](WebKitPrintOperation*, gpointer data) {
      Ctx* c = (Ctx*)data;
      if (file_exists(c->path)) {
        send_got(c->qid, "{\"ok\":true,\"path\":" + json_escape(c->path) + ",\"error\":null}");
      } else {
        send_got(c->qid, "{\"ok\":false,\"error\":\"pdf failed\"}");
      }
      delete c;
    }), ctx, nullptr, (GConnectFlags)0);
  webkit_print_operation_print(op);
  g_object_unref(op);
}

static void do_thumb(const std::string& qid, const std::string& rest) {
  auto f = split_tabs(rest);
  std::string path = wire_unescape(tab_field(f, 0));
  int size = atoi(tab_field(f, 1).c_str());
  if (size <= 0) size = 256;
  if (!file_exists(path)) { send_got(qid, "{\"ok\":false,\"error\":\"no such file\"}"); return; }
  GdkPixbuf* pix = gdk_pixbuf_new_from_file(path.c_str(), nullptr);
  if (!pix) { send_got(qid, "{\"ok\":false,\"error\":\"no thumbnail\"}"); return; }
  int w = gdk_pixbuf_get_width(pix), h = gdk_pixbuf_get_height(pix);
  double s = (double)size * 2 / (w > h ? w : h);  // rendered @2x like macOS
  if (s > 1) s = 1;
  int tw = (int)(w * s), th = (int)(h * s);
  GdkPixbuf* scaled = gdk_pixbuf_scale_simple(pix, tw > 0 ? tw : 1,
                                              th > 0 ? th : 1, GDK_INTERP_BILINEAR);
  g_object_unref(pix);
  std::string td = private_tmp_dir();
  if (td.empty()) { if (scaled) g_object_unref(scaled); send_got(qid, "{\"ok\":false,\"error\":\"no thumbnail\"}"); return; }
  std::string out = td + "/thumb-" + std::to_string(g_get_monotonic_time()) + "-" + tf::rand_hex(4) + ".png";
  bool ok = scaled && gdk_pixbuf_save(scaled, out.c_str(), "png", nullptr, NULL);
  if (ok) chmod(out.c_str(), 0600);
  if (scaled) g_object_unref(scaled);
  if (!ok) { send_got(qid, "{\"ok\":false,\"error\":\"no thumbnail\"}"); return; }
  send_got(qid, "{\"ok\":true,\"path\":" + json_escape(out) +
                ",\"width\":" + std::to_string(tw) +
                ",\"height\":" + std::to_string(th) + "}");
}

// say/voices via speech-dispatcher's spd-say when installed
static GPid g_say_pid = 0;

static void do_say(const std::string& qid, const std::string& rest) {
  auto f = split_tabs(rest);
  std::string text = wire_unescape(tab_field(f, 0));
  std::string voice = wire_unescape(tab_field(f, 1));
  double rate = atof(tab_field(f, 2).c_str());
  if (!std::isfinite(rate) || rate <= 0.0) rate = 0.5;
  if (rate > 1.0) rate = 1.0;
  char* exe = g_find_program_in_path("spd-say");
  if (!exe) { send_got(qid, "{\"ok\":false}"); return; }
  // spd-say rate: -100..100; tinyjs rate: 0..1 with ~0.5 normal
  int spd_rate = (int)(rate * 200.0 - 100.0);
  std::string rate_s = std::to_string(spd_rate);
  std::vector<const gchar*> argv = {exe, "-w", "-r", rate_s.c_str()};
  if (!voice.empty() && voice[0] != '-') {
    // `voice` is either an id from voices() (a spd synthesis voice name, -y) or
    // a language tag like 'en-AU' (-l). Anything shaped like a bare ISO code
    // is treated as the latter.
    bool lang_tag = voice.size() <= 6;
    for (size_t i = 0; lang_tag && i < voice.size(); i++) {
      char ch = voice[i];
      if (!isalpha((unsigned char)ch) && ch != '-' && ch != '_') lang_tag = false;
    }
    argv.push_back(lang_tag ? "-l" : "-y");
    argv.push_back(voice.c_str());
  }
  argv.push_back("--");
  argv.push_back(text.c_str());
  argv.push_back(nullptr);
  GPid pid = 0;
  GError* err = nullptr;
  if (!g_spawn_async(nullptr, (gchar**)argv.data(), nullptr,
                     (GSpawnFlags)(G_SPAWN_DO_NOT_REAP_CHILD |
                                   G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL),
                     nullptr, nullptr, &pid, &err)) {
    g_clear_error(&err);
    g_free(exe);
    send_got(qid, "{\"ok\":false}");
    return;
  }
  g_free(exe);
  g_say_pid = pid;
  char* qid_heap = g_strdup(qid.c_str());
  g_child_watch_add(pid, [](GPid pid, gint status, gpointer data) {
    char* q = (char*)data;
    if (g_say_pid == pid) g_say_pid = 0;
    send_got(q, status == 0 ? "{\"ok\":true}" : "{\"ok\":false}");
    g_free(q);
    g_spawn_close_pid(pid);
  }, qid_heap);
}

// Drain a child's stdout pipe into `into`, returning true once it has hit EOF
// (or errored) and the caller should wrap up. GLib can report G_IO_IN and
// G_IO_HUP in the *same* callback when a short-lived child writes and exits
// between polls, so a handler that acts on HUP before reading throws the whole
// result away. Always drain first, then honour HUP. Requires a non-blocking fd
// (the callers set O_NONBLOCK) so the final read can't stall the UI thread.
static bool drain_pipe(int fd, std::string& into) {
  for (;;) {
    char buf[8192];
    ssize_t r = read(fd, buf, sizeof buf);
    if (r > 0) { into.append(buf, (size_t)r); continue; }
    if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return false;
    if (r < 0 && errno == EINTR) continue;
    return true;  // 0 = EOF, or a real error
  }
}

// `spd-say -L` prints a header row then one synthesis voice per line, in three
// right-aligned whitespace-separated columns (NAME LANGUAGE VARIANT). NAME
// itself can contain spaces ("Chinese (Cantonese, latin as Jyutping)+croak"),
// so peel LANGUAGE/VARIANT off the end and keep the rest as the name. The name
// is what `-y` takes, so it doubles as the voice id.
struct VoicesCtx {
  std::string qid;
  GPid pid = 0;
  int fd = -1;
  guint watch = 0, timer = 0;
  std::string buf;
  bool done = false;
};

static void voices_finish(VoicesCtx* c) {
  if (c->done) return;
  c->done = true;
  if (c->watch) { g_source_remove(c->watch); c->watch = 0; }
  if (c->timer) { g_source_remove(c->timer); c->timer = 0; }
  if (c->fd >= 0) { close(c->fd); c->fd = -1; }
  if (c->pid) { kill(c->pid, SIGTERM); g_spawn_close_pid(c->pid); c->pid = 0; }

  std::string json = "[";
  int n = 0;
  size_t start = 0;
  bool header = true;
  while (start < c->buf.size()) {
    size_t nl = c->buf.find('\n', start);
    if (nl == std::string::npos) break;  // ignore a trailing partial line
    std::string line = c->buf.substr(start, nl - start);
    start = nl + 1;
    if (header) { header = false; continue; }  // NAME LANGUAGE VARIANT

    // Split off the last two whitespace-separated fields.
    auto rtrim = [](std::string& s) {
      while (!s.empty() && isspace((unsigned char)s.back())) s.pop_back();
    };
    auto pop_field = [&](std::string& s) {
      rtrim(s);
      size_t sp = s.find_last_of(" \t");
      if (sp == std::string::npos) { std::string f = s; s.clear(); return f; }
      std::string f = s.substr(sp + 1);
      s.erase(sp);
      return f;
    };
    rtrim(line);
    if (line.empty()) continue;
    std::string variant = pop_field(line);
    std::string lang = pop_field(line);
    rtrim(line);
    size_t lead = line.find_first_not_of(" \t");
    std::string name = lead == std::string::npos ? "" : line.substr(lead);
    if (name.empty() || lang.empty()) continue;
    (void)variant;  // encoded in the name already ("Afrikaans+Adam")

    if (n) json += ",";
    json += "{\"id\":" + json_escape(name) +
            ",\"name\":" + json_escape(name) +
            ",\"lang\":" + json_escape(lang) +
            ",\"quality\":\"default\"}";
    n++;
  }
  json += "]";
  send_got(c->qid, "{\"ok\":true,\"voices\":" + json + "}");
  delete c;
}

static gboolean voices_readable(gint fd, GIOCondition cond, gpointer data) {
  VoicesCtx* c = (VoicesCtx*)data;
  bool eof = drain_pipe(fd, c->buf);
  if (eof || (cond & (G_IO_HUP | G_IO_ERR))) {
    c->watch = 0;
    voices_finish(c);
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}

static void do_voices(const std::string& qid) {
  char* exe = g_find_program_in_path("spd-say");
  if (!exe) { send_got(qid, "{\"ok\":true,\"voices\":[]}"); return; }
  const gchar* argv[] = {exe, "-L", nullptr};
  gint out_fd = -1;
  GPid pid = 0;
  gboolean ok = g_spawn_async_with_pipes(nullptr, (gchar**)argv, nullptr,
      (GSpawnFlags)(G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_STDERR_TO_DEV_NULL),
      nullptr, nullptr, &pid, nullptr, &out_fd, nullptr, nullptr);
  g_free(exe);
  if (!ok) { send_got(qid, "{\"ok\":true,\"voices\":[]}"); return; }
  fcntl(out_fd, F_SETFL, fcntl(out_fd, F_GETFL, 0) | O_NONBLOCK);
  VoicesCtx* c = new VoicesCtx();
  c->qid = qid;
  c->pid = pid;
  c->fd = out_fd;
  c->watch = g_unix_fd_add(out_fd, (GIOCondition)(G_IO_IN | G_IO_HUP | G_IO_ERR),
                           voices_readable, c);
  // speech-dispatcher autospawns on first contact; don't let a wedged daemon
  // hang the caller.
  c->timer = g_timeout_add(4000, [](gpointer d) -> gboolean {
    VoicesCtx* c = (VoicesCtx*)d;
    c->timer = 0;
    voices_finish(c);
    return G_SOURCE_REMOVE;
  }, c);
}

static void do_saystop() {
  if (g_say_pid) kill(g_say_pid, SIGTERM);
  char* exe = g_find_program_in_path("spd-say");
  if (exe) {
    const gchar* argv[] = {exe, "-S", nullptr};  // stop all speech-dispatcher output
    g_spawn_async(nullptr, (gchar**)argv, nullptr,
                  (GSpawnFlags)(G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL),
                  nullptr, nullptr, nullptr, nullptr);
    g_free(exe);
  }
}

// pick a color via the Screenshot portal (works on X11 + Wayland)
static void do_pickcolor(const std::string& qid) {
  GDBusConnection* bus = session_bus();
  if (!bus) { got_unsupported(qid); return; }
  std::string token = "tinyjs" + std::to_string(g_get_monotonic_time() % 1000000);
  const char* unique = g_dbus_connection_get_unique_name(bus);
  std::string sender = unique ? unique + 1 : "";  // strip ':'
  for (auto& c : sender) if (c == '.') c = '_';
  std::string request_path = "/org/freedesktop/portal/desktop/request/" + sender + "/" + token;

  char* qid_heap = g_strdup(qid.c_str());
  guint sub = g_dbus_connection_signal_subscribe(bus,
      "org.freedesktop.portal.Desktop", "org.freedesktop.portal.Request",
      "Response", request_path.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
      [](GDBusConnection* bus2, const gchar*, const gchar*, const gchar*, const gchar*,
         GVariant* params, gpointer data) {
        char* q = (char*)data;
        guint32 code = 0;
        GVariant* results = nullptr;
        g_variant_get(params, "(u@a{sv})", &code, &results);
        if (code != 0) {
          send_got(q, "{\"ok\":true,\"color\":null}");  // user cancelled
        } else {
          GVariant* color = results ? g_variant_lookup_value(results, "color",
                                        G_VARIANT_TYPE("(ddd)")) : nullptr;
          if (color) {
            double r = 0, g = 0, b = 0;
            g_variant_get(color, "(ddd)", &r, &g, &b);
            char hex[16];
            snprintf(hex, sizeof hex, "#%02x%02x%02x",
                     (int)(r * 255 + 0.5), (int)(g * 255 + 0.5), (int)(b * 255 + 0.5));
            send_got(q, std::string("{\"ok\":true,\"color\":\"") + hex + "\"}");
            g_variant_unref(color);
          } else {
            send_got(q, "{\"ok\":true,\"color\":null}");
          }
        }
        if (results) g_variant_unref(results);
        g_free(q);
        // one-shot: unsubscribe ourselves
        guint* subp = (guint*)g_object_get_data(G_OBJECT(bus2), "tinyjs-pickcolor-sub");
        if (subp) {
          g_dbus_connection_signal_unsubscribe(bus2, *subp);
          g_free(subp);
          g_object_set_data(G_OBJECT(bus2), "tinyjs-pickcolor-sub", nullptr);
        }
      }, qid_heap, nullptr);
  guint* subp = g_new(guint, 1);
  *subp = sub;
  g_object_set_data(G_OBJECT(bus), "tinyjs-pickcolor-sub", subp);

  GVariantBuilder opts;
  g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
  g_variant_builder_add(&opts, "{sv}", "handle_token",
                        g_variant_new_string(token.c_str()));
  GVariant* r = g_dbus_connection_call_sync(bus,
      "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
      "org.freedesktop.portal.Screenshot", "PickColor",
      g_variant_new("(sa{sv})", "", &opts),
      G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, nullptr);
  if (!r) {
    g_dbus_connection_signal_unsubscribe(bus, sub);
    g_object_set_data(G_OBJECT(bus), "tinyjs-pickcolor-sub", nullptr);
    g_free(subp);
    got_unsupported(qid);
    return;
  }
  g_variant_unref(r);
}

// spotlight: a name search — the indexed `plocate`/`locate` when present,
// else a bounded `find` under $HOME. Capped at 100 paths and a 4s wall-clock
// so a cold `find` can't wedge the caller. (macOS also matches content; a
// name match is the honest Linux degradation.)
struct SpotlightCtx {
  std::string qid;
  GPid pid = 0;
  int fd = -1;
  guint watch = 0, timer = 0;
  std::string buf;
  bool done = false;
};

static void spotlight_finish(SpotlightCtx* c) {
  if (c->done) return;
  c->done = true;
  if (c->watch) { g_source_remove(c->watch); c->watch = 0; }
  if (c->timer) { g_source_remove(c->timer); c->timer = 0; }
  if (c->fd >= 0) { close(c->fd); c->fd = -1; }
  if (c->pid) { kill(c->pid, SIGTERM); g_spawn_close_pid(c->pid); c->pid = 0; }
  std::string json = "[";
  int n = 0;
  size_t start = 0;
  while (n < 100) {
    size_t nl = c->buf.find('\n', start);
    if (nl == std::string::npos) break;
    std::string path = c->buf.substr(start, nl - start);
    start = nl + 1;
    if (path.empty()) continue;
    if (n) json += ",";
    json += json_escape(path);
    n++;
  }
  json += "]";
  send_got(c->qid, "{\"ok\":true,\"paths\":" + json + "}");
  delete c;
}

static gboolean spotlight_readable(gint fd, GIOCondition cond, gpointer data) {
  SpotlightCtx* c = (SpotlightCtx*)data;
  bool eof = drain_pipe(fd, c->buf);
  if (eof || (cond & (G_IO_HUP | G_IO_ERR))) {
    c->watch = 0;
    spotlight_finish(c);
    return G_SOURCE_REMOVE;
  }
  int nls = 0;
  for (char ch : c->buf) if (ch == '\n') nls++;
  if (nls >= 100) { c->watch = 0; spotlight_finish(c); return G_SOURCE_REMOVE; }
  return G_SOURCE_CONTINUE;
}

static void do_spotlight(const std::string& qid, const std::string& rest) {
  std::string query = wire_unescape(rest);
  if (query.empty()) { send_got(qid, "{\"ok\":true,\"paths\":[]}"); return; }

  std::vector<std::string> cmd;
  char* exe = g_find_program_in_path("plocate");
  if (!exe) exe = g_find_program_in_path("locate");
  if (exe) {
    cmd = {exe, "-i", "-l", "100", "--", query};
    g_free(exe);
  } else if ((exe = g_find_program_in_path("find"))) {
    // No index available — a bounded, pruned find under $HOME. Depth-capped
    // and skipping hidden trees / build caches so it surfaces real hits fast
    // (find is depth-first; without pruning it can spend the whole 4s budget
    // inside one big node_modules). Best-effort, name-only.
    cmd = {exe, home_dir(), "-maxdepth", "6",
           "(", "-name", ".*", "-o", "-name", "node_modules",
           "-o", "-name", "__pycache__", ")", "-prune", "-o",
           "-iname", "*" + query + "*", "-print"};
    g_free(exe);
  } else {
    send_got(qid, "{\"ok\":true,\"paths\":[]}");
    return;
  }

  std::vector<const gchar*> argv;
  for (auto& a : cmd) argv.push_back(a.c_str());
  argv.push_back(nullptr);
  gint out_fd = -1;
  GPid pid = 0;
  if (!g_spawn_async_with_pipes(nullptr, (gchar**)argv.data(), nullptr,
        (GSpawnFlags)(G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_STDERR_TO_DEV_NULL),
        nullptr, nullptr, &pid, nullptr, &out_fd, nullptr, nullptr)) {
    send_got(qid, "{\"ok\":true,\"paths\":[]}");
    return;
  }
  fcntl(out_fd, F_SETFL, fcntl(out_fd, F_GETFL, 0) | O_NONBLOCK);
  SpotlightCtx* c = new SpotlightCtx();
  c->qid = qid;
  c->pid = pid;
  c->fd = out_fd;
  c->watch = g_unix_fd_add(out_fd, (GIOCondition)(G_IO_IN | G_IO_HUP | G_IO_ERR),
                           spotlight_readable, c);
  c->timer = g_timeout_add(4000, [](gpointer d) -> gboolean {
    SpotlightCtx* c = (SpotlightCtx*)d;
    c->timer = 0;
    spotlight_finish(c);
    return G_SOURCE_REMOVE;
  }, c);
}

// ------------------------------------------------------- secondary windows --

static void load_target_into(WebKitWebView* wv, const std::string& target) {
  if (target.rfind("http://", 0) == 0 || target.rfind("https://", 0) == 0) {
    webkit_web_view_load_uri(wv, target.c_str());
    return;
  }
  std::string au = app_uri_for(target);
  if (!au.empty()) {
    webkit_web_view_load_uri(wv, au.c_str());
    return;
  }
  char* uri = g_filename_to_uri(target.c_str(), nullptr, nullptr);
  if (uri) {
    webkit_web_view_load_uri(wv, uri);
    g_free(uri);
  }
}

// Show the inspector in its OWN window — small app windows can't fit an
// attached pane.
//
// A detach() in the same turn as show() does NOT do it (measured, WebKitGTK
// 2.44/webkit2gtk-4.1): show() only creates the frontend page, and the
// attach decision is taken later, when that page finishes loading — so the
// detach lands while nothing is attached yet, returns a no-op, and the
// inspector then attaches as a pane inside the app window anyway. The
// "attach" signal is the first moment the decision is observable; returning
// FALSE lets WebKit do the attach it wants, and the idle right after bounces
// it straight back out into its own window.
static gboolean inspector_detach_idle(gpointer data) {
  WebKitWebInspector* insp = WEBKIT_WEB_INSPECTOR(data);
  webkit_web_inspector_detach(insp);
  g_object_unref(insp);
  return G_SOURCE_REMOVE;
}

static gboolean on_inspector_attach(WebKitWebInspector* insp, gpointer) {
  g_idle_add(inspector_detach_idle, g_object_ref(insp));
  return FALSE;  // let the default handler attach; the idle undoes it
}

static void inspector_open(WebKitWebView* wv) {
  WebKitWebInspector* insp = webkit_web_view_get_inspector(wv);
  if (!insp) return;
  if (!g_object_get_data(G_OBJECT(insp), "tinyjs-detach-wired")) {
    g_object_set_data(G_OBJECT(insp), "tinyjs-detach-wired", (gpointer)1);
    g_signal_connect(insp, "attach", G_CALLBACK(on_inspector_attach), nullptr);
  }
  webkit_web_inspector_show(insp);
  webkit_web_inspector_detach(insp);  // covers a re-show of an attached one
}

// Launcher-owned devtools key: F12 on every platform (the engine shortcut
// only exists when developer extras are on, which is the same gate).
static gboolean on_debug_key(GtkWidget* w, GdkEventKey* ev, gpointer) {
  if (ev->keyval != GDK_KEY_F12) return FALSE;
  inspector_open(WEBKIT_WEB_VIEW(w));
  return TRUE;
}

// --- browser affordances (Linux) --------------------------------------------
// Everything a *browser* does that a local-page app never needed, for wrapping
// hosted web apps: JS dialogs (alert/confirm/prompt), downloads, navigation
// events + policy, window.open, find-in-page. Same wire as the macOS/Windows
// twins (see TODO-site-wrapper.md):
//   launcher -> backend:
//     NAV {"window","kind","url","error"?}     kind: start|commit|finish|fail|crash
//     NAVQ <qid> <winid>\t<url>\t<frame>       policy ask, frame main|'' (unknown):
//                                              main-frame http(s), unanswered after
//                                              400ms = allow; other schemes in any
//                                              frame, unanswered = deny (#30)
//     DOWNLOAD {"id","url","filename","path","state","error"?}
//     POPUP {"window","url","action"}          action: window|external|deny
//   backend -> launcher:
//     NAVR <qid> allow|deny|external
//     POPUPR <qid> window|external|deny
//     FIND <id> <term>\t<forward>\t<matchCase> (call-style; resolved via RET path)
//     STOPFIND <id>

static std::string g_downloads_mode;  // TINYJS_DOWNLOADS: "" = auto | ask | deny
static std::string g_popup_mode;      // TINYJS_POPUPS: "" = external | window | deny

static WebKitWebView* make_webview(const std::string& winid,
                                   WebKitWebView* related = nullptr);

// The app's one WebKitWebContext. Normally WebKit's default, whose storage is
// $XDG_DATA_HOME/<prgname> and $XDG_CACHE_HOME/<prgname>. A portable app
// (TINYJS_PORTABLE_DIR, set by the bridge once it has checked the folder) gets
// its own context whose data manager lives in that folder instead: cookies,
// localStorage, IndexedDB, caches. Every window, the cookie jar, the custom
// schemes and downloads go through here, so they all see the same storage.
static WebKitWebContext* web_ctx() {
  static WebKitWebContext* ctx = [] {
    const char* dir = getenv("TINYJS_PORTABLE_DIR");
    if (!dir || dir[0] != '/') return webkit_web_context_get_default();
    std::string d = dir;
    WebKitWebsiteDataManager* dm = webkit_website_data_manager_new(
        "base-data-directory", (d + "/WebKit").c_str(),
        "base-cache-directory", (d + "/Cache/WebKit").c_str(), NULL);
    WebKitWebContext* c = webkit_web_context_new_with_website_data_manager(dm);
    g_object_unref(dm);
    // A data manager of our own keeps cookies in memory unless given a file,
    // so logins would end with the app.
    webkit_cookie_manager_set_persistent_storage(
        webkit_web_context_get_cookie_manager(c), (d + "/WebKit/cookies.sqlite").c_str(),
        WEBKIT_COOKIE_PERSISTENT_STORAGE_SQLITE);
    return c;
  }();
  return ctx;
}
static gboolean on_secwin_delete(GtkWidget*, GdkEvent*, gpointer);
static void on_secwin_destroy(GtkWidget*, gpointer);

static std::string tiny_winid_for_wv(WebKitWebView* wv) {
  if (wv == g_wv) return "main";
  for (auto& kv : g_secwins)
    if (kv.second->wv == wv) return kv.first;
  return "main";
}

// tiny.files: the window a request came from, or "" (never "main" by default)
static std::string files_winid_strict(WebKitWebView* wv) {
  if (!wv) return "";
  if (wv == g_wv) return "main";
  for (auto& kv : g_secwins)
    if (kv.second->wv == wv) return kv.first;
  return "";
}

// scheme://host[:port] with default ports elided, bare "file://", literal
// "null" when unknown — the same shape the macOS/Windows launchers stamp.
static std::string origin_from_uri(const char* uri) {
  if (!uri || !*uri) return "null";
  if (!strncmp(uri, "file://", 7)) return "file://";
  GUri* u = g_uri_parse(uri, G_URI_FLAGS_NONE, nullptr);
  if (!u) return "null";
  std::string out = "null";
  const char* scheme = g_uri_get_scheme(u);
  const char* host = g_uri_get_host(u);
  int port = g_uri_get_port(u);
  if (scheme && host && *host) {
    std::string sch = scheme, h = host;
    for (auto& c : sch) c = (char)g_ascii_tolower(c);
    for (auto& c : h) c = (char)g_ascii_tolower(c);
    if (h.find(':') != std::string::npos && h.front() != '[') h = "[" + h + "]";
    out = sch + "://" + h;
    bool dflt = port == -1 || (sch == "http" && port == 80) ||
                (sch == "https" && port == 443);
    if (!dflt) out += ":" + std::to_string(port);
  }
  g_uri_unref(u);
  return out;
}

// TINYJS_TEST_AUTODLG=ok|cancel — answer the next modal dialog the way a user
// would, so dialog paths run headless (test hook, inert without the env var;
// the macOS/Windows launchers carry the same one). Polls: gtk_dialog_run
// spins a nested main loop, and timeouts keep dispatching inside it, so a
// source armed just before the run fires into the open dialog. Gives up
// after ~6s so a wedged test still ends.
static gboolean test_autodlg_tick(gpointer data) {
  auto* st = static_cast<std::pair<std::string, int>*>(data);
  GList* tops = gtk_window_list_toplevels();
  GtkDialog* dlg = nullptr;
  for (GList* l = tops; l; l = l->next) {
    GtkWidget* w = GTK_WIDGET(l->data);
    if (GTK_IS_DIALOG(w) && gtk_widget_get_visible(w) &&
        gtk_window_get_modal(GTK_WINDOW(w))) {
      dlg = GTK_DIALOG(w);
      break;
    }
  }
  g_list_free(tops);
  if (!dlg) {
    if (--st->second > 0) return G_SOURCE_CONTINUE;
    delete st;
    return G_SOURCE_REMOVE;
  }
  bool cancel = st->first == "cancel";
  // File choosers answer ACCEPT, message/prompt dialogs OK. gtk_dialog_response
  // works whether or not a button carries the id, so a plain alert() (no
  // Cancel button) still closes on the cancel drill — returning CANCEL, which
  // the alert path ignores. That is what a user's Escape does too.
  gint resp = GTK_IS_FILE_CHOOSER(dlg)
                  ? (cancel ? GTK_RESPONSE_CANCEL : GTK_RESPONSE_ACCEPT)
                  : (cancel ? GTK_RESPONSE_CANCEL : GTK_RESPONSE_OK);
  gtk_dialog_response(dlg, resp);
  delete st;
  return G_SOURCE_REMOVE;
}

static void test_autodlg_arm() {
  std::string pexe = parent_exe();
  std::string pbase = pexe.substr(pexe.rfind('/') + 1);
  if (!pexe.empty() && pbase != "tjs") return;  // disabled in built packaged apps
  const char* mode = getenv("TINYJS_TEST_AUTODLG");
  if (!mode || !*mode) return;
  g_timeout_add(200, test_autodlg_tick, new std::pair<std::string, int>(mode, 30));
}

// -- JS dialogs (alert / confirm / prompt) --
// Synchronous page primitives (`confirm()` must return a bool NOW) — nothing
// tiny.dialog's async RPC can shim. WebKitGTK does ship default dialogs, but
// ours match do_dialog's styling, headline the page's origin (honest
// attribution for a wrapped third-party site; the app name for its own
// file:// pages) and are drivable by TINYJS_TEST_AUTODLG.

static std::string js_dialog_title(WebKitWebView* wv) {
  const char* uri = webkit_web_view_get_uri(wv);
  if (uri) {
    GUri* u = g_uri_parse(uri, G_URI_FLAGS_NONE, nullptr);
    if (u) {
      const char* host = g_uri_get_host(u);
      std::string h = host ? host : "";
      g_uri_unref(u);
      if (!h.empty()) return h;
    }
  }
  return g_app_name;
}

static gboolean on_script_dialog(WebKitWebView* wv, WebKitScriptDialog* sd, gpointer) {
  WebKitScriptDialogType t = webkit_script_dialog_get_dialog_type(sd);
  const char* m = webkit_script_dialog_get_message(sd);
  std::string msg = m ? m : "";
  std::string title = js_dialog_title(wv);
  GtkWidget* top = gtk_widget_get_toplevel(GTK_WIDGET(wv));
  GtkWindow* parent = GTK_IS_WINDOW(top) ? GTK_WINDOW(top) : g_win;

  // gtk_dialog_run spins a NESTED main loop, so the socket keeps dispatching
  // inside it — a backend WINCLOSE (or a page's own window.close) can destroy
  // this window, and the view under it, while the dialog is still up. Hold a
  // ref on both so nothing is freed under us, and watch for the destroy: the
  // answer goes to a page that no longer exists, so skip it rather than write
  // into a torn-down web page.
  bool destroyed = false;
  g_object_ref(wv);
  webkit_script_dialog_ref(sd);
  gulong destroy_h = g_signal_connect_swapped(
      wv, "destroy", G_CALLBACK(+[](gpointer d) { *(bool*)d = true; }), &destroyed);
  struct Guard {
    WebKitWebView* wv;
    WebKitScriptDialog* sd;
    gulong h;
    ~Guard() {
      g_signal_handler_disconnect(wv, h);
      webkit_script_dialog_unref(sd);
      g_object_unref(wv);
    }
  } guard{wv, sd, destroy_h};

  if (t == WEBKIT_SCRIPT_DIALOG_PROMPT) {
    const char* d = webkit_script_dialog_prompt_get_default_text(sd);
    GtkWidget* dlg = gtk_dialog_new_with_buttons(title.c_str(), parent,
        GTK_DIALOG_MODAL, "Cancel", GTK_RESPONSE_CANCEL, "OK", GTK_RESPONSE_OK,
        NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_OK);
    GtkWidget* content = gtk_dialog_get_content_area(GTK_DIALOG(dlg));
    GtkWidget* label = gtk_label_new(msg.c_str());
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    GtkWidget* entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(entry), d ? d : "");
    gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
    gtk_container_set_border_width(GTK_CONTAINER(content), 12);
    gtk_box_set_spacing(GTK_BOX(content), 8);
    gtk_box_pack_start(GTK_BOX(content), label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(content), entry, FALSE, FALSE, 0);
    gtk_widget_show_all(dlg);
    test_autodlg_arm();
    gint res = gtk_dialog_run(GTK_DIALOG(dlg));
    // Text set only on OK: an unset prompt result IS the null a cancelled
    // prompt() returns.
    if (res == GTK_RESPONSE_OK && !destroyed)
      webkit_script_dialog_prompt_set_text(sd, gtk_entry_get_text(GTK_ENTRY(entry)));
    gtk_widget_destroy(dlg);
    return TRUE;
  }

  bool is_confirm = t == WEBKIT_SCRIPT_DIALOG_CONFIRM ||
                    t == WEBKIT_SCRIPT_DIALOG_BEFORE_UNLOAD_CONFIRM;
  GtkWidget* dlg = gtk_message_dialog_new(parent, GTK_DIALOG_MODAL,
      is_confirm ? GTK_MESSAGE_QUESTION : GTK_MESSAGE_INFO,
      GTK_BUTTONS_NONE, "%s", title.c_str());
  if (!msg.empty())
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dlg), "%s",
                                             msg.c_str());
  if (is_confirm)
    gtk_dialog_add_button(GTK_DIALOG(dlg), "Cancel", GTK_RESPONSE_CANCEL);
  gtk_dialog_add_button(GTK_DIALOG(dlg), "OK", GTK_RESPONSE_OK);
  gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_OK);
  test_autodlg_arm();
  gint res = gtk_dialog_run(GTK_DIALOG(dlg));
  gtk_widget_destroy(dlg);
  if (is_confirm && !destroyed)
    webkit_script_dialog_confirm_set_confirmed(sd, res == GTK_RESPONSE_OK);
  return TRUE;
}

// -- navigation events --

static void find_forget(WebKitWebView* wv);  // find section, below

static void nav_event(WebKitWebView* wv, const char* kind, const char* url,
                      const char* err) {
  std::string u = url ? url : "";
  // Internal schemes stay off the wire (tiny-media, popup setup noise);
  // file/http(s)/about:blank are the app's actual documents.
  if (!u.empty() && u.rfind("http://", 0) != 0 && u.rfind("https://", 0) != 0 &&
      u.rfind("file://", 0) != 0 && u != "about:blank" &&
      !(g_app_origin && u.rfind("app://", 0) == 0))
    return;
  std::string j = "{\"window\":" + json_escape(tiny_winid_for_wv(wv)) +
                  ",\"kind\":\"" + kind + "\",\"url\":" + json_escape(u);
  if (err && *err) j += ",\"error\":" + json_escape(err);
  pipe_write_line("NAV " + j + "}");
}

static void on_load_changed(WebKitWebView* wv, WebKitLoadEvent ev, gpointer) {
  const char* uri = webkit_web_view_get_uri(wv);
  if (ev == WEBKIT_LOAD_STARTED) {
    nav_event(wv, "start", uri, nullptr);
  } else if (ev == WEBKIT_LOAD_COMMITTED) {
    // The document exists now (document-start scripts have run, so the shim
    // is there to receive it) — hand this page its call token.
    assign_call_token(wv, tiny_winid_for_wv(wv));
    // A new document: the old one's tiny.files grants and watches die with it.
    {
      std::string fw = files_winid_strict(wv);
      if (!fw.empty()) { tf::revoke_win(fw); files_unwatch_win(fw); }
    }
    // The old document's find results describe text that is gone.
    find_forget(wv);
    nav_event(wv, "commit", uri, nullptr);
  } else if (ev == WEBKIT_LOAD_FINISHED) {
    // Popup windows carry the page's own title (like a browser would); other
    // windows' titles belong to the app (setTitle / WINOPEN).
    std::string wid = tiny_winid_for_wv(wv);
    if (wid.rfind("popup", 0) == 0) {
      const char* t = webkit_web_view_get_title(wv);
      GtkWindow* win = win_for(wid);
      if (t && *t && win) gtk_window_set_title(win, t);
    }
    nav_event(wv, "finish", uri, nullptr);
  }
}

// Not failures: our own policy cancels / rapid re-navigation, a navigation
// that became a download (painting an offline screen because the user
// exported a CSV would be exactly wrong), and the preliminary media-load
// error WebKit retries itself.
static bool nav_error_is_noise(GError* e) {
  if (!e) return false;
  if (e->domain == WEBKIT_NETWORK_ERROR && e->code == WEBKIT_NETWORK_ERROR_CANCELLED)
    return true;
  if (e->domain == WEBKIT_POLICY_ERROR &&
      e->code == WEBKIT_POLICY_ERROR_FRAME_LOAD_INTERRUPTED_BY_POLICY_CHANGE)
    return true;
  if (e->domain == WEBKIT_PLUGIN_ERROR && e->code == WEBKIT_PLUGIN_ERROR_WILL_HANDLE_LOAD)
    return true;
  return false;
}

static gboolean on_load_failed(WebKitWebView* wv, WebKitLoadEvent,
                               gchar* failing_uri, GError* error, gpointer) {
  // TRUE for noise = also no built-in error page over a page that is fine.
  if (nav_error_is_noise(error)) return TRUE;
  nav_event(wv, "fail", failing_uri, error ? error->message : "");
  return FALSE;  // keep WebKit's error page
}

static void on_web_process_terminated(WebKitWebView* wv,
                                      WebKitWebProcessTerminationReason, gpointer) {
  nav_event(wv, "crash", webkit_web_view_get_uri(wv), nullptr);
}

// -- navigation policy (NAVQ/NAVR) --
// The ask lives at the RESPONSE stage, not the action stage: WebKitGTK fires
// NAVIGATION_ACTION for subframe navigations too and gives no way to tell
// them apart (measured 2026-08-05 — frame_name is NULL for both), while the
// response decision has is_main_frame_main_resource. The decision is held
// (ref'd) until NAVR or a 400ms timeout default-allows, so a wrapper can't
// deadlock its own first load. CAVEAT this stage creates: by ask time the
// request has already been issued and answered — a deny discards the
// response but the server saw the request (the Windows leg has the same
// family of hole, shaped as asked POSTs re-issuing as GETs; macOS holds the
// original action and has neither). A navigation whose response is an
// un-renderable MIME type becomes a download WITHOUT a policy ask — the
// download events are that path's hook.

struct NavPending {
  WebKitPolicyDecision* decision;
  std::string url;
  bool other = false;  // other URL scheme: never used, only 'external' launches
};
static long g_nav_seq = 0;
static bool g_nav_hook = false;
static std::map<std::string, NavPending> g_nav_pending;

static void nav_resolve(const std::string& qid, int verdict) {  // 0 allow 1 deny 2 external
  auto it = g_nav_pending.find(qid);
  if (it == g_nav_pending.end()) return;  // timeout beat the reply, or vice versa
  NavPending p = it->second;
  g_nav_pending.erase(it);
  if (verdict == 2)
    g_app_info_launch_default_for_uri(p.url.c_str(), nullptr, nullptr);
  if (verdict == 0 && !p.other) webkit_policy_decision_use(p.decision);
  else webkit_policy_decision_ignore(p.decision);
  g_object_unref(p.decision);
}

// -- window.open / target=_blank (POPUPQ/POPUPR) --
// The `create` signal must answer synchronously (return a webview or null),
// but the DECISION doesn't have to be: "popups" config fixes what's
// returned, then a POPUPQ ask lets onWindowOpen refine it — unanswered
// after 400ms = the configured mode. In window mode the popup is built (and
// starts loading) but stays HIDDEN until the verdict; in external/deny
// modes nothing exists to show, so the hook can only choose between those
// two. The window-mode webview is constructed with "related-view" (same web
// process — the only way window.open's return value, window.opener and
// postMessage keep working) but a FRESH user content manager: the parent's
// carries the parent's tiny shim with the parent's window id baked in,
// which would cross-wire the two windows' RPC promise tables.

static long g_popup_seq = 0, g_popup_qseq = 0;
static std::map<std::string, std::function<void(const std::string&)>> g_popup_pending;

static void popup_resolve(const std::string& qid, const std::string& verdict) {
  auto it = g_popup_pending.find(qid);
  if (it == g_popup_pending.end()) return;
  auto fn = it->second;
  g_popup_pending.erase(it);
  fn(verdict);
}

static void popup_ask(const std::string& pid, const std::string& opener,
                      const std::string& u, const std::string& mode,
                      std::function<void(const std::string&)> fn) {
  if (g_sock < 0) {  // backend not attached: the configured mode stands
    fn(mode);
    return;
  }
  std::string qid = "p" + std::to_string(++g_popup_qseq);
  g_popup_pending[qid] = std::move(fn);
  pipe_write_line("POPUPQ " + qid + " " + wire_escape(pid.empty() ? "-" : pid) + "\t" +
                  wire_escape(opener) + "\t" + wire_escape(u) + "\t" + wire_escape(mode));
  struct Arg { std::string qid, mode; };
  g_timeout_add(400, +[](gpointer d) -> gboolean {
    Arg* a = (Arg*)d;
    popup_resolve(a->qid, a->mode);
    delete a;
    return G_SOURCE_REMOVE;
  }, new Arg{qid, mode});
}

static void popup_event(const std::string& pid, const std::string& u,
                        const std::string& action) {
  pipe_write_line("POPUP {\"window\":" + (pid.empty() ? "null" : json_escape(pid)) +
                  ",\"url\":" + json_escape(u) + ",\"action\":\"" + action + "\"}");
}

// window.open's width/height/left/top arrive via the window properties,
// which WebKit fills in by ready-to-show time.
static void on_popup_ready_to_show(WebKitWebView* wv, gpointer) {
  GtkWidget* top = gtk_widget_get_toplevel(GTK_WIDGET(wv));
  if (!GTK_IS_WINDOW(top)) return;
  WebKitWindowProperties* wp = webkit_web_view_get_window_properties(wv);
  if (!wp) return;
  GdkRectangle geo;
  webkit_window_properties_get_geometry(wp, &geo);
  if (geo.width >= 120 && geo.height >= 90)
    gtk_window_set_default_size(GTK_WINDOW(top), geo.width, geo.height);
  // 0,0 is indistinguishable from unset here; treat any nonzero as intent
  // (X11 honors it, Wayland ignores moves anyway).
  if (geo.x || geo.y) gtk_window_move(GTK_WINDOW(top), geo.x, geo.y);
}

// A popup page's own window.close() — WebKitGTK surfaces it, unlike WebView2.
static void on_popup_close(WebKitWebView* wv, gpointer) {
  GtkWidget* top = gtk_widget_get_toplevel(GTK_WIDGET(wv));
  if (GTK_IS_WINDOW(top)) gtk_widget_destroy(top);
}

static GtkWidget* on_create_webview(WebKitWebView* parent,
                                    WebKitNavigationAction* action, gpointer) {
  WebKitURIRequest* req = webkit_navigation_action_get_request(action);
  const char* uri = req ? webkit_uri_request_get_uri(req) : nullptr;
  std::string u = uri ? uri : "";
  bool web = u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0;
  std::string mode = g_popup_mode.empty() ? "external" : g_popup_mode;
  std::string opener = tiny_winid_for_wv(parent);

  if (mode == "window") {
    std::string wid = "popup" + std::to_string(++g_popup_seq);
    while (g_secwins.count(wid)) wid = "popup" + std::to_string(++g_popup_seq);
    SecWin* sec = new SecWin();
    sec->id = wid;
    sec->win = GTK_WINDOW(gtk_window_new(GTK_WINDOW_TOPLEVEL));
    gtk_window_set_title(sec->win, g_app_name.c_str());
    gtk_window_set_default_size(sec->win, 900, 600);
    gtk_window_set_position(sec->win, GTK_WIN_POS_CENTER);
    apply_rgba_visual(GTK_WIDGET(sec->win));
    std::string icon = app_icon_path();
    if (!icon.empty()) set_window_icon(sec->win, icon);
    sec->req_w = 900;
    sec->req_h = 600;
    // Same box shape as every other window so nothing downstream special-
    // cases popups; the bar stays hidden (browsers give popups no menu).
    sec->menu.accel = gtk_accel_group_new();
    gtk_window_add_accel_group(sec->win, sec->menu.accel);
    GtkWidget* vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_container_add(GTK_CONTAINER(sec->win), vbox);
    sec->menu.bar = gtk_menu_bar_new();
    gtk_box_pack_start(GTK_BOX(vbox), sec->menu.bar, FALSE, FALSE, 0);
    // The popup MUST be built as a related view: WebKit takes the new page's
    // configuration from the opener, and a plain view returned from `create`
    // trips an assertion in the web process (measured 2026-08-06 —
    // WindowFeatures unengaged). The cost is the shared content manager the
    // call tokens exist to survive.
    sec->wv = make_webview(wid, parent);
    sec->shared_ucm = webkit_web_view_get_user_content_manager(parent);
    g_shared_ucms[sec->shared_ucm]++;  // counted: one opener, several popups
    gtk_box_pack_start(GTK_BOX(vbox), GTK_WIDGET(sec->wv), TRUE, TRUE, 0);
    g_signal_connect(sec->win, "window-state-event", G_CALLBACK(on_window_state), nullptr);
    g_signal_connect(sec->win, "configure-event", G_CALLBACK(on_configure), nullptr);
    g_signal_connect(sec->win, "delete-event", G_CALLBACK(on_secwin_delete), nullptr);
    g_signal_connect_data(sec->win, "destroy", G_CALLBACK(on_secwin_destroy),
        g_strdup(wid.c_str()), [](gpointer d, GClosure*) { g_free(d); },
        (GConnectFlags)0);
    g_signal_connect(sec->wv, "ready-to-show", G_CALLBACK(on_popup_ready_to_show), nullptr);
    g_signal_connect(sec->wv, "close", G_CALLBACK(on_popup_close), nullptr);
    g_secwins[wid] = sec;

    // Backstop for a document that never commits. On a SHARED manager an
    // untokened call is dropped with no reply, so a page holding a token-less
    // document would hang every promise it made. WebKitGTK does commit the
    // about:blank of a `window.open('')` (measured 2026-08-06 — that popup's
    // calls settle as denials, origin "null"), so this normally does nothing;
    // it fills in when nothing else did. A real navigation committing first
    // wins, and re-mints anyway.
    g_timeout_add(120, +[](gpointer d) -> gboolean {
      std::string* id = (std::string*)d;
      SecWin* sw = sec_for(*id);
      if (sw && !g_win_token.count(*id)) assign_call_token(sw->wv, *id);
      delete id;
      return G_SOURCE_REMOVE;
    }, new std::string(wid));

    // NOT shown yet — the verdict decides (loading proceeds meanwhile, the
    // same tradeoff as the nav-policy hold).
    popup_ask(wid, opener, u, "window", [wid, u, web](const std::string& v) {
      std::string a = (v == "external" || v == "deny") ? v : "window";
      SecWin* sw = sec_for(wid);
      if (a == "window") {
        if (sw) {
          gtk_widget_show_all(GTK_WIDGET(sw->win));
          gtk_widget_hide(sw->menu.bar);
        }
      } else {
        if (a == "external" && web)
          g_app_info_launch_default_for_uri(u.c_str(), nullptr, nullptr);
        if (sw) gtk_widget_destroy(GTK_WIDGET(sw->win));  // WINCLOSED + slot cleanup
      }
      popup_event(wid, u, a);
    });
    return GTK_WIDGET(sec->wv);  // WebKit issues the load itself
  }

  // external / deny: nothing to return either way, so the ask is free.
  popup_ask("", opener, u, mode, [u, web, mode](const std::string& v) {
    // 'window' can't be honored here (null already returned) — coerce to the
    // configured mode.
    std::string a = (v == "external" || v == "deny") ? v : mode;
    if (a == "external" && web)
      g_app_info_launch_default_for_uri(u.c_str(), nullptr, nullptr);
    popup_event("", u, a);
  });
  return nullptr;
}

// -- policy decisions (downloads at RESPONSE, NAVQ ask, popups untouched) --

// Other URL schemes (#30): mailto:, someapp://… — anything that isn't a web
// document, the app's own file:// pages, or an engine-internal scheme. These
// never reach the RESPONSE stage (there's no response), so they're caught at
// the action stage instead, in any frame (WebKitGTK can't say which — frame
// flag left empty). The webview never handles them; onNavigate gets a
// policy ask and only 'external' hands the URL to the OS. No answer in 400ms,
// or no backend, is a deny.
static bool other_scheme(const char* u) {
  const char* c = u ? strchr(u, ':') : nullptr;
  if (!c || c == u) return false;
  std::string sch(u, c - u);
  for (auto& ch : sch) ch = (char)g_ascii_tolower(ch);
  static const char* mine[] = {"http", "https", "file", "about", "data",
                               "blob", "javascript", "tiny-media"};
  for (const char* m : mine)
    if (sch == m) return false;
  // pageOrigin "app": the app's own pages, never handed to the OS.
  if (g_app_origin && sch == "app") return false;
  return true;
}

static gboolean on_decide_policy(WebKitWebView* wv, WebKitPolicyDecision* decision,
                                 WebKitPolicyDecisionType type, gpointer) {
  if (type == WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION) {
    WebKitNavigationAction* a = webkit_navigation_policy_decision_get_navigation_action(
        WEBKIT_NAVIGATION_POLICY_DECISION(decision));
    WebKitURIRequest* r = a ? webkit_navigation_action_get_request(a) : nullptr;
    const char* uri = r ? webkit_uri_request_get_uri(r) : nullptr;
    if (!other_scheme(uri)) return FALSE;
    if (g_sock < 0) {
      webkit_policy_decision_ignore(decision);
      return TRUE;
    }
    std::string qid = "n" + std::to_string(++g_nav_seq);
    g_object_ref(decision);
    g_nav_pending[qid] = {decision, uri, true};
    pipe_write_line("NAVQ " + qid + " " + wire_escape(tiny_winid_for_wv(wv)) + "\t" +
                    wire_escape(uri) + "\t");
    g_timeout_add(400, +[](gpointer d) -> gboolean {
      std::string* q = (std::string*)d;
      nav_resolve(*q, 1);
      delete q;
      return G_SOURCE_REMOVE;
    }, new std::string(qid));
    return TRUE;
  }
  if (type != WEBKIT_POLICY_DECISION_TYPE_RESPONSE)
    return FALSE;  // NEW_WINDOW_ACTION's default use makes `create` fire
  WebKitResponsePolicyDecision* rd = WEBKIT_RESPONSE_POLICY_DECISION(decision);
  // Anything the webview can't render inline (attachments, CSV exports,
  // unknown MIME types) becomes a download instead of a silent nothing.
  if (!webkit_response_policy_decision_is_mime_type_supported(rd)) {
    webkit_policy_decision_download(decision);
    return TRUE;
  }
  if (!webkit_response_policy_decision_is_main_frame_main_resource(rd) || g_sock < 0)
    return FALSE;
  WebKitURIResponse* resp = webkit_response_policy_decision_get_response(rd);
  const char* uri = resp ? webkit_uri_response_get_uri(resp) : nullptr;
  std::string u = uri ? uri : "";
  // file:// pages are the app's own frontend — no ask.
  if (u.rfind("http://", 0) != 0 && u.rfind("https://", 0) != 0) return FALSE;
  std::string qid = "n" + std::to_string(++g_nav_seq);
  g_object_ref(decision);
  g_nav_pending[qid] = {decision, u};
  pipe_write_line("NAVQ " + qid + " " + wire_escape(tiny_winid_for_wv(wv)) + "\t" +
                  wire_escape(u) + "\tmain");
  g_timeout_add(400, +[](gpointer d) -> gboolean {
    std::string* q = (std::string*)d;
    nav_resolve(*q, g_nav_hook ? 1 : 0);
    delete q;
    return G_SOURCE_REMOVE;
  }, new std::string(qid));
  return TRUE;  // decision held; NAVR or the timeout releases it
}

// -- downloads --

struct DlInfo {
  long id;
  std::string url, filename, path;
  gint64 last_emit = 0;  // µs, progress throttle
};
static std::map<WebKitDownload*, DlInfo> g_dl_info;
static long g_download_seq = 0;

static void download_event(long id, const std::string& url,
                           const std::string& filename, const std::string& path,
                           const char* state, const std::string& err,
                           long long bytes = -1, long long total = -1) {
  std::string j = "{\"id\":" + std::to_string(id) + ",\"url\":" + json_escape(url) +
                  ",\"filename\":" + json_escape(filename) +
                  ",\"path\":" + (path.empty() ? "null" : json_escape(path)) +
                  ",\"state\":\"" + state + "\"";
  if (bytes >= 0) {
    j += ",\"bytes\":" + std::to_string(bytes);
    j += ",\"total\":" + std::to_string(total > 0 ? total : -1);
  }
  if (!err.empty()) j += ",\"error\":" + json_escape(err);
  pipe_write_line("DOWNLOAD " + j + "}");
}

static std::string downloads_dir() {
  const char* d = g_get_user_special_dir(G_USER_DIRECTORY_DOWNLOAD);
  if (d && *d) return d;
  return home_dir() + "/Downloads";
}

// MIME → extension for names that arrive without one. GLib knows content
// types but not preferred extensions, so this is a small honest map of what
// actually crosses the wire (macOS asks UTType, Windows lets the engine do
// it); an unknown type just keeps the bare name.
static std::string ext_for_mime(std::string mime) {
  size_t sc = mime.find(';');
  if (sc != std::string::npos) mime = mime.substr(0, sc);
  static const struct { const char *m, *e; } table[] = {
      {"application/pdf", "pdf"}, {"application/zip", "zip"},
      {"application/json", "json"}, {"application/gzip", "gz"},
      {"text/csv", "csv"}, {"text/plain", "txt"}, {"text/html", "html"},
      {"image/png", "png"}, {"image/jpeg", "jpg"}, {"image/gif", "gif"},
      {"image/webp", "webp"}, {"image/svg+xml", "svg"},
      {"audio/mpeg", "mp3"}, {"audio/wav", "wav"}, {"audio/ogg", "ogg"},
      {"video/mp4", "mp4"}, {"video/webm", "webm"},
  };
  for (auto& t : table)
    if (mime == t.m) return t.e;
  return "";
}

static std::string sanitize_download_name(const char* suggested) {
  std::string raw = suggested && *suggested ? suggested : "";
  size_t sl = raw.find_last_of("/\\");
  if (sl != std::string::npos) raw = raw.substr(sl + 1);
  std::string out;
  for (size_t i = 0; i < raw.size(); i++) {
    unsigned char c = (unsigned char)raw[i];
    if (c < 0x20 || c == 0x7f || c == '/' || c == '\\') continue;
    // Strip UTF-8 BiDi overrides (U+202A..U+202E, U+2066..U+2069)
    if (c == 0xE2 && i + 2 < raw.size() && (unsigned char)raw[i + 1] == 0x80 &&
        (unsigned char)raw[i + 2] >= 0xAA && (unsigned char)raw[i + 2] <= 0xAE) { i += 2; continue; }
    if (c == 0xE2 && i + 2 < raw.size() && (unsigned char)raw[i + 1] == 0x81 &&
        (unsigned char)raw[i + 2] >= 0xA6 && (unsigned char)raw[i + 2] <= 0xA9) { i += 2; continue; }
    out += (char)c;
  }
  while (!out.empty() && (out[0] == '.' || out[0] == ' ')) out.erase(0, 1);
  while (!out.empty() && out.back() == ' ') out.pop_back();
  if (out.empty() || out == "." || out == "..") return "download";
  if (out.size() > 200) out.resize(200);
  return out;
}

static gboolean on_decide_destination(WebKitDownload* dl, gchar* suggested, gpointer) {
  WebKitURIResponse* resp = webkit_download_get_response(dl);
  WebKitURIRequest* req = webkit_download_get_request(dl);
  const char* ru = resp ? webkit_uri_response_get_uri(resp) : nullptr;
  if (!ru && req) ru = webkit_uri_request_get_uri(req);
  std::string url = ru ? ru : "";
  std::string mode = g_downloads_mode.empty() ? (g_target_is_url ? "ask" : "auto") : g_downloads_mode;
  std::string name = sanitize_download_name(suggested);

  if (mode == "deny") {
    download_event(++g_download_seq, url, name, "", "denied", "");
    webkit_download_cancel(dl);
    return TRUE;
  }

  std::string dir = downloads_dir();
  std::string full;
  if (mode == "ask") {
    // A plain GtkFileChooserDialog, NOT gtk_file_chooser_native: the native
    // chooser rides the portal (out of process) where TINYJS_TEST_AUTODLG
    // can't reach it — the same lesson macOS's out-of-process save panel
    // taught. The launcher isn't sandboxed, so nothing is lost.
    GtkWidget* dlg = gtk_file_chooser_dialog_new(g_app_name.c_str(), g_win,
        GTK_FILE_CHOOSER_ACTION_SAVE, "Cancel", GTK_RESPONSE_CANCEL,
        "Save", GTK_RESPONSE_ACCEPT, NULL);
    gtk_window_set_modal(GTK_WINDOW(dlg), TRUE);
    gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dlg), TRUE);
    gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dlg), dir.c_str());
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dlg), name.c_str());
    test_autodlg_arm();
    gint res = gtk_dialog_run(GTK_DIALOG(dlg));
    char* path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg));
    gtk_widget_destroy(dlg);
    if (res != GTK_RESPONSE_ACCEPT || !path) {
      g_free(path);
      download_event(++g_download_seq, url, name, "", "cancelled", "");
      webkit_download_cancel(dl);
      return TRUE;
    }
    full = path;
    g_free(path);
    size_t slash = full.rfind('/');
    name = slash == std::string::npos ? full : full.substr(slash + 1);
  } else {
    // auto: ~/Downloads (XDG), extension derived from the MIME type when the
    // name has none, de-duplicated rather than overwritten.
    if (name.find('.') == std::string::npos && resp) {
      const char* mt = webkit_uri_response_get_mime_type(resp);
      std::string ext = ext_for_mime(mt ? mt : "");
      if (!ext.empty()) name += "." + ext;
    }
    size_t dot = name.rfind('.');
    std::string base = dot == std::string::npos ? name : name.substr(0, dot);
    std::string ext = dot == std::string::npos ? "" : name.substr(dot);
    std::string cand = name;
    int n = 2;
    for (; file_exists(dir + "/" + cand) && n < 1000; n++)
      cand = base + " (" + std::to_string(n) + ")" + ext;
    if (file_exists(dir + "/" + cand))
      cand = base + "-" + tf::rand_hex(4) + ext;
    name = cand;
    std::string real_dir = real_path(dir);
    full = (real_dir.empty() ? dir : real_dir) + "/" + name;
  }

  long id = ++g_download_seq;
  g_dl_info[dl] = {id, url, name, full};
  // The dedup / ask already decided the fate of an existing file; without
  // this a name collision fails the whole download instead.
  webkit_download_set_allow_overwrite(dl, TRUE);
  // An absolute PATH, not a file:// URI: 4.1 takes either, but the 6.0 API
  // asserts on anything that isn't an absolute path.
  webkit_download_set_destination(dl, full.c_str());
  download_event(id, url, name, full, "started", "");
  return TRUE;
}

static void on_download_data(WebKitDownload* dl, guint64, gpointer) {
  auto it = g_dl_info.find(dl);
  if (it == g_dl_info.end()) return;
  gint64 now = g_get_monotonic_time();
  if (now - it->second.last_emit < 250000) return;  // ~4 events/s
  it->second.last_emit = now;
  WebKitURIResponse* resp = webkit_download_get_response(dl);
  long long total = resp ? (long long)webkit_uri_response_get_content_length(resp) : 0;
  download_event(it->second.id, it->second.url, it->second.filename,
                 it->second.path, "progress", "",
                 (long long)webkit_download_get_received_data_length(dl),
                 total > 0 ? total : -1);
}

static void on_download_failed(WebKitDownload* dl, GError* error, gpointer) {
  auto it = g_dl_info.find(dl);
  if (it == g_dl_info.end()) return;  // denied/cancelled pre-destination — already reported
  download_event(it->second.id, it->second.url, it->second.filename,
                 it->second.path, "failed",
                 error && error->message ? error->message : "download failed");
  g_dl_info.erase(it);  // "finished" fires after "failed" too; keep it silent
}

static void on_download_finished(WebKitDownload* dl, gpointer) {
  auto it = g_dl_info.find(dl);
  if (it == g_dl_info.end()) return;
  download_event(it->second.id, it->second.url, it->second.filename,
                 it->second.path, "done", "");
  g_dl_info.erase(it);
}

static void on_download_started(WebKitWebContext*, WebKitDownload* dl, gpointer) {
  g_signal_connect(dl, "decide-destination", G_CALLBACK(on_decide_destination), nullptr);
  g_signal_connect(dl, "received-data", G_CALLBACK(on_download_data), nullptr);
  g_signal_connect(dl, "failed", G_CALLBACK(on_download_failed), nullptr);
  g_signal_connect(dl, "finished", G_CALLBACK(on_download_finished), nullptr);
}

// -- find-in-page (FIND/STOPFIND, call-style like DLG) --
// WebKitFindController does the search AND the counting (the one launcher
// where match counts come from the engine instead of the mac/win JS
// text-walk approximation). The active index is tracked here: 1 after a
// fresh search (count on a fresh backwards search — the engine lands on the
// last match), then stepped with wraparound on repeat finds.

struct FindState {
  std::string callid;   // the FIND awaiting found-text / failed-to-find
  std::string term;
  bool matchCase = false;
  bool fresh = false;   // pending op is a new search(), not a step
  bool forward = true;  // direction of the pending op
  int matches = 0, active = 0;
  bool wired = false;
};
static std::map<WebKitWebView*, FindState> g_find_state;

// A navigation invalidates the term and the counts, but not `wired` — those
// signal connections live on the view's find controller, which outlives the
// document. Called from the commit handler.
static void find_forget(WebKitWebView* wv) {
  auto it = g_find_state.find(wv);
  if (it == g_find_state.end()) return;
  it->second.term.clear();
  it->second.matches = 0;
  it->second.active = 0;
  it->second.fresh = false;
}

static void find_reply(FindState& st, bool found) {
  if (st.callid.empty()) return;
  std::string j = found ? "{\"found\":true,\"matches\":" + std::to_string(st.matches) +
                              ",\"activeMatch\":" + std::to_string(st.active) + "}"
                        : "{\"found\":false,\"matches\":0,\"activeMatch\":0}";
  reply_to_call(st.callid, 0, j);
  st.callid.clear();
}

static void on_found_text(WebKitFindController* fc, guint count, gpointer data) {
  auto it = g_find_state.find((WebKitWebView*)data);
  if (it == g_find_state.end()) return;
  FindState& st = it->second;
  if (st.fresh) {
    st.matches = (int)count;
    st.active = st.forward ? 1 : (int)count;
    st.fresh = false;
  } else {
    st.active += st.forward ? 1 : -1;
    if (st.active > st.matches) st.active = 1;
    if (st.active < 1) st.active = st.matches;
  }
  find_reply(st, true);
}

static void on_failed_to_find(WebKitFindController* fc, gpointer data) {
  auto it = g_find_state.find((WebKitWebView*)data);
  if (it == g_find_state.end()) return;
  FindState& st = it->second;
  st.matches = 0;
  st.active = 0;
  st.term.clear();  // a later FIND with this term is a fresh search
  find_reply(st, false);
}

static void do_find(const std::string& callid, const std::string& term,
                    bool forward, bool matchCase) {
  size_t c = callid.find(':');
  std::string winid = c == std::string::npos ? "main" : callid.substr(0, c);
  WebKitWebView* wv = wv_for(winid);
  if (!wv || term.empty()) {
    reply_to_call(callid, 0, "{\"found\":false,\"matches\":0,\"activeMatch\":0}");
    return;
  }
  WebKitFindController* fc = webkit_web_view_get_find_controller(wv);
  FindState& st = g_find_state[wv];
  if (!st.wired) {
    st.wired = true;
    g_signal_connect(fc, "found-text", G_CALLBACK(on_found_text), wv);
    g_signal_connect(fc, "failed-to-find-text", G_CALLBACK(on_failed_to_find), wv);
  }
  find_reply(st, false);  // a stale pending call resolves rather than leaks
  st.callid = callid;
  st.forward = forward;
  if (term == st.term && matchCase == st.matchCase && st.matches > 0) {
    st.fresh = false;
    if (forward) webkit_find_controller_search_next(fc);
    else webkit_find_controller_search_previous(fc);
  } else {
    st.term = term;
    st.matchCase = matchCase;
    st.fresh = true;
    guint32 opts = WEBKIT_FIND_OPTIONS_WRAP_AROUND |
                   (matchCase ? 0 : WEBKIT_FIND_OPTIONS_CASE_INSENSITIVE) |
                   (forward ? 0 : WEBKIT_FIND_OPTIONS_BACKWARDS);
    webkit_find_controller_search(fc, term.c_str(), opts, G_MAXUINT);
  }
}

static void do_stopfind(const std::string& callid) {
  size_t c = callid.find(':');
  std::string winid = c == std::string::npos ? "main" : callid.substr(0, c);
  WebKitWebView* wv = wv_for(winid);
  if (wv) {
    webkit_find_controller_search_finish(webkit_web_view_get_find_controller(wv));
    auto it = g_find_state.find(wv);
    if (it != g_find_state.end()) {
      it->second.term.clear();
      it->second.matches = 0;
    }
  }
  reply_to_call(callid, 0, "true");
}

static WebKitWebView* make_webview(const std::string& winid, WebKitWebView* related) {
  WebKitUserContentManager* ucm = make_ucm(winid);
  WebKitSettings* settings = make_settings();
  enable_features(settings);
  WebKitWebsitePolicies* policies = webkit_website_policies_new_with_policies(
      "autoplay", WEBKIT_AUTOPLAY_ALLOW, NULL);
  // "related-view" keeps a popup in its opener's web process (window.opener /
  // postMessage survive); it and the plain path are the same construction
  // otherwise.
  WebKitWebView* wv = related
      ? WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW,
            "related-view", related,
            "user-content-manager", ucm,
            "settings", settings,
            "website-policies", policies,
            NULL))
      : WEBKIT_WEB_VIEW(g_object_new(WEBKIT_TYPE_WEB_VIEW,
            "web-context", web_ctx(),
            "user-content-manager", ucm,
            "settings", settings,
            "website-policies", policies,
            NULL));
  g_object_unref(ucm);
  g_object_unref(settings);
  g_object_unref(policies);
  g_signal_connect(wv, "context-menu", G_CALLBACK(on_context_menu), nullptr);
  g_signal_connect(wv, "permission-request", G_CALLBACK(on_permission_request), nullptr);
  g_signal_connect(wv, "script-dialog", G_CALLBACK(on_script_dialog), nullptr);
  g_signal_connect(wv, "load-changed", G_CALLBACK(on_load_changed), nullptr);
  g_signal_connect(wv, "load-failed", G_CALLBACK(on_load_failed), nullptr);
  g_signal_connect(wv, "web-process-terminated",
                   G_CALLBACK(on_web_process_terminated), nullptr);
  g_signal_connect(wv, "decide-policy", G_CALLBACK(on_decide_policy), nullptr);
  g_signal_connect(wv, "create", G_CALLBACK(on_create_webview), nullptr);
  g_signal_connect_after(wv, "drag-data-received",
                         G_CALLBACK(on_drag_data_received), nullptr);
  g_signal_connect(wv, "drag-drop", G_CALLBACK(on_drag_drop), nullptr);
  // Track the live left-button press so DRAGWIN can start a real move-drag
  // (needs the press's device + serial, lost by the round-trip otherwise).
  gtk_widget_add_events(GTK_WIDGET(wv), GDK_BUTTON_PRESS_MASK);
  g_signal_connect(wv, "button-press-event", G_CALLBACK(on_button_press), nullptr);
  if (debug_mode()) {
    gtk_widget_add_events(GTK_WIDGET(wv), GDK_KEY_PRESS_MASK);
    g_signal_connect(wv, "key-press-event", G_CALLBACK(on_debug_key), nullptr);
  }
  return wv;
}

static gboolean on_secwin_delete(GtkWidget* w, GdkEvent*, gpointer data) {
  (void)w;
  (void)data;
  return FALSE;  // destroy handler does the cleanup
}

static void on_secwin_destroy(GtkWidget*, gpointer data) {
  char* id = (char*)data;
  auto it = g_secwins.find(id);
  if (it != g_secwins.end()) {
    pipe_write_line(std::string("WINCLOSED ") + id);
    tf::revoke_win(id);
    files_unwatch_win(id);
    g_last_winstate.erase(id);
    g_find_state.erase(it->second->wv);
    // The window's call token and its shared-manager mark go with it —
    // a later manager could otherwise land on the same address and inherit
    // the "ambiguous" verdict.
    auto tok = g_win_token.find(id);
    if (tok != g_win_token.end()) {
      g_call_tokens.erase(tok->second);
      g_win_token.erase(tok);
    }
    // Un-mark the manager we actually marked (the OPENER's), and only when the
    // last popup riding it is gone: erasing the popup's own manager left the
    // opener flagged for the process's life, and erasing on the first close
    // re-opened the misattribution hole while a second popup was still alive.
    if (it->second->shared_ucm) {
      auto sh = g_shared_ucms.find(it->second->shared_ucm);
      if (sh != g_shared_ucms.end() && --sh->second <= 0) g_shared_ucms.erase(sh);
    }
    // This window's menu items go with it — their widgets are already gone,
    // and a later app-wide MENUUPD would otherwise walk into them.
    clear_registry_kind("menu", it->second->win);
    delete it->second;
    g_secwins.erase(it);
  }
}

static void do_winopen(const std::string& rest) {
  auto f = split_tabs(rest);
  std::string id = tab_field(f, 0);
  if (!valid_win_id(id)) return;
  auto existing = g_secwins.find(id);
  if (existing != g_secwins.end()) {
    present_now(existing->second->win);
    return;
  }
  std::string page = tab_field(f, 1);
  std::string title = tab_field(f, 2);
  if (title.empty()) title = id;
  int w = 600, h = 400;
  sscanf(tab_field(f, 3).c_str(), "%dx%d", &w, &h);

  SecWin* sec = new SecWin();
  sec->id = id;
  sec->win = GTK_WINDOW(gtk_window_new(GTK_WINDOW_TOPLEVEL));
  gtk_window_set_title(sec->win, title.c_str());
  gtk_window_set_default_size(sec->win, w, h);
  apply_rgba_visual(GTK_WIDGET(sec->win));
  std::string icon = app_icon_path();
  if (!icon.empty()) set_window_icon(sec->win, icon);
  sec->req_w = w;
  sec->req_h = h;
  // Same shape as main: a vertical box with the (initially empty) menu bar
  // above the webview. Built up front rather than reparented later — a
  // window that never shows a bar just never shows this widget.
  sec->menu.accel = gtk_accel_group_new();
  gtk_window_add_accel_group(sec->win, sec->menu.accel);
  GtkWidget* vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  gtk_container_add(GTK_CONTAINER(sec->win), vbox);
  sec->menu.bar = gtk_menu_bar_new();
  gtk_box_pack_start(GTK_BOX(vbox), sec->menu.bar, FALSE, FALSE, 0);
  sec->wv = make_webview(id);
  gtk_box_pack_start(GTK_BOX(vbox), GTK_WIDGET(sec->wv), TRUE, TRUE, 0);
  g_signal_connect(sec->win, "window-state-event", G_CALLBACK(on_window_state), nullptr);
  g_signal_connect(sec->win, "configure-event", G_CALLBACK(on_configure), nullptr);
  g_signal_connect(sec->win, "delete-event", G_CALLBACK(on_secwin_delete), nullptr);
  g_signal_connect_data(sec->win, "destroy", G_CALLBACK(on_secwin_destroy),
    g_strdup(id.c_str()), [](gpointer d, GClosure*) { g_free(d); }, (GConnectFlags)0);
  g_secwins[id] = sec;

  // chrome + position BEFORE showing (no flash / no jump). Field 12 is
  // chrome.menu — '0' opens the window with no bar at all.
  std::vector<std::string> chrome = {tab_field(f, 4), tab_field(f, 5), tab_field(f, 6),
                                     tab_field(f, 7), tab_field(f, 8), tab_field(f, 9),
                                     tab_field(f, 12)};
  apply_chrome(id, chrome);
  std::string xs = tab_field(f, 10), ys = tab_field(f, 11);
  bool has_pos = !xs.empty() && !ys.empty();
  if (has_pos) gtk_window_move(sec->win, atoi(xs.c_str()), atoi(ys.c_str()));
  else gtk_window_set_position(sec->win, GTK_WIN_POS_CENTER);

  // Field 14: parent (win.open parent:) — the WM keeps a transient above its
  // parent (but not above other apps), skips the taskbar for it, and
  // destroy-with-parent matches Win32 owned-window teardown. Field 13 is
  // windowControlsPos (macOS-only).
  std::string parent = tab_field(f, 14);
  if (!parent.empty()) {
    GtkWindow* pw = nullptr;
    if (parent == "main") pw = g_win;
    else {
      auto pit = g_secwins.find(parent);
      if (pit != g_secwins.end()) pw = pit->second->win;
    }
    if (pw && pw != sec->win) {
      gtk_window_set_transient_for(sec->win, pw);
      gtk_window_set_destroy_with_parent(sec->win, TRUE);
    }
  }

  load_target_into(sec->wv, page);
  // Field 16 "0": show: false (#102). Show the contents but not the window,
  // so the page loads and the later WINOP show (gtk_widget_show + present)
  // maps everything in one go, at the position set above.
  if (tab_field(f, 16) == "0") {
    if (GtkWidget* child = gtk_bin_get_child(GTK_BIN(sec->win)))
      gtk_widget_show_all(child);
  } else {
    gtk_widget_show_all(GTK_WIDGET(sec->win));
    // a fresh map from a hotkey over another app is refused focus too
    present_now(sec->win);
  }
  // show_all just revealed the bar too. Fill it in from the app menu (or
  // hide it again if there is nothing to show / the window opted out).
  apply_menus(id);
  if (debug_mode() == 2) inspector_open(sec->wv);
}

static void do_winclose(const std::string& id) {
  auto it = g_secwins.find(id);
  if (it == g_secwins.end()) return;
  gtk_widget_destroy(GTK_WIDGET(it->second->win));
}

// -------------------------------------------------------------- read loop ---

static void handle_line(const std::string& line);

// `RUNFILE <path>` (runtime/last-run.js): a file the backend made for this run,
// deleted here on every deliberate way out (main, after gtk_main). Still there at
// the next start, the app didn't close properly. The backend going away isn't
// deliberate, and gets a line in the file, except at logout: SIGTERM then reaches
// us both, in any order. So with a run file, wait a moment for ours before going.
// Main thread, like everything handle_line sets.
static std::string g_run_file;
static bool g_backend_lost = false;

static void run_ended() {
  if (g_run_file.empty()) return;
  if (!g_backend_lost) {
    unlink(g_run_file.c_str());
    return;
  }
  static const char note[] = "\n{\"reason\":\"the backend ended unexpectedly\"}";
  int fd = open(g_run_file.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC);  // gone: onError knows already
  if (fd < 0) return;
  if (write(fd, note, sizeof note - 1) < 0) {}
  close(fd);
}

static void backend_gone() {
  if (g_run_file.empty() || g_quitting) {
    g_quitting = true;
    gtk_main_quit();
    return;
  }
  g_quitting = g_backend_lost = true;
  GList* tops = gtk_window_list_toplevels();
  for (GList* l = tops; l; l = l->next) gtk_widget_hide(GTK_WIDGET(l->data));
  g_list_free(tops);
  g_timeout_add(500, [](gpointer) -> gboolean {
    gtk_main_quit();
    return G_SOURCE_REMOVE;
  }, nullptr);
}

static void reader_thread() {
  std::string buf;
  char chunk[4096];
  constexpr size_t kMaxWireBuf = 16 * 1024 * 1024;
  for (;;) {
    ssize_t n = read(g_sock, chunk, sizeof chunk);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;
    if (buf.size() + (size_t)n > kMaxWireBuf) {
      fprintf(stderr, "tinyjs: wire line exceeded %zu bytes; closing\n", kMaxWireBuf);
      break;
    }
    buf.append(chunk, (size_t)n);
    size_t i;
    while ((i = buf.find('\n')) != std::string::npos) {
      std::string line = buf.substr(0, i);
      buf.erase(0, i + 1);
      if (!line.empty()) {
        ui_dispatch([line]() { handle_line(line); });
      }
    }
  }
  ui_dispatch([]() { backend_gone(); });
}

// peel "@<winid>" from an op like "EVAL@side js…"; returns {winid, rest}
static bool peel_target(const std::string& line, const std::string& op,
                        std::string& winid, std::string& rest) {
  if (line.rfind(op + " ", 0) == 0) {
    winid = "main";
    rest = line.substr(op.size() + 1);
    return true;
  }
  if (line.rfind(op + "@", 0) == 0) {
    size_t sp = line.find(' ', op.size() + 1);
    if (sp == std::string::npos) {
      winid = line.substr(op.size() + 1);
      rest = "";
    } else {
      winid = line.substr(op.size() + 1, sp - op.size() - 1);
      rest = line.substr(sp + 1);
    }
    return true;
  }
  if (line == op) {
    winid = "main";
    rest = "";
    return true;
  }
  return false;
}

static void handle_line(const std::string& line) {
  std::string winid, rest;

  // block-builder context (menu / tray / ctx declarations)
  if (g_build_mode != 0) {
    if (line.rfind("ITEM ", 0) == 0) { build_item_line("ITEM", line.substr(5)); return; }
    if (line.rfind("SUB ", 0) == 0) { build_item_line("SUB", line.substr(4)); return; }
    if (line == "SUBEND") { build_item_line("SUBEND", ""); return; }
    if (line == "SEP") { build_item_line("SEP", ""); return; }
    if (line.rfind("ROLEITEM ", 0) == 0) { build_item_line("ROLEITEM", line.substr(9)); return; }
    if (g_build_mode == 1) {
      if (line.rfind("MENU ", 0) == 0) {
        g_build_menubar.push_back({line.substr(5), {}});
        g_build_stack.clear();
        g_build_stack.push_back(&g_build_menubar.back().items);
        return;
      }
      // A standard-menu slot (MENUROLE edit, macOS's Edit menu). GTK has no
      // launcher-owned Edit menu (WebKitGTK handles Ctrl+C/V itself), so a
      // bare slot is skipped — but the items an app puts in it (its own, and
      // stock ROLEITEMs) become an "Edit" menu in that slot. The macOS-only
      // `nostd` flag field is never sent here. First edit block only, as on
      // macOS; other roles (`app`) have nowhere to go and their items drop.
      if (line.rfind("MENUROLE ", 0) == 0) {
        g_build_stack.clear();
        if (line.substr(9) == "edit" && g_build_edit_idx < 0) {
          g_build_edit_idx = (int)g_build_menubar.size();
          g_build_menubar.push_back({"Edit", {}});
          g_build_stack.push_back(&g_build_menubar.back().items);
        }
        return;
      }
      if (line == "MENUEND") {
        g_build_mode = 0;
        g_build_stack.clear();
        // An edit slot nobody filled draws nothing, as before.
        if (g_build_edit_idx >= 0 && g_build_menubar[g_build_edit_idx].items.empty())
          g_build_menubar.erase(g_build_menubar.begin() + g_build_edit_idx);
        g_build_edit_idx = -1;
        if (g_build_menu_win.empty()) {
          g_app_menu = g_build_menubar;
          apply_app_menu_everywhere();
        } else if (WinMenu* wm = menu_for(g_build_menu_win)) {
          wm->own = g_build_menubar;
          wm->has_own = true;
          apply_menus(g_build_menu_win);
        }
        return;
      }
    }
    if (g_build_mode == 2 && line == "TRAYEND") {
      g_build_mode = 0;
      g_build_stack.clear();
      apply_tray();
      return;
    }
    if (g_build_mode == 3 && line == "CTXEND") {
      g_build_mode = 0;
      g_build_stack.clear();
      g_ctx_custom = true;
      return;
    }
    // fall through: a non-block line ends nothing; process it normally
  }

  if (line.rfind("RET ", 0) == 0) {
    size_t sp1 = line.find(' ', 4);
    if (sp1 == std::string::npos) return;
    size_t sp2 = line.find(' ', sp1 + 1);
    if (sp2 == std::string::npos) return;
    std::string callid = line.substr(4, sp1 - 4);
    int status = atoi(line.substr(sp1 + 1, sp2 - sp1 - 1).c_str());
    reply_to_call(callid, status, line.substr(sp2 + 1));
    return;
  }

  if (line.rfind("FGRANT ", 0) == 0 || line.rfind("FUPGRADE ", 0) == 0) {
    // tiny.files grants, minted for the backend (pickers, drops,
    // app.files.grant, a confirmed requestPermission):
    //   FGRANT <qid> <win>\t<file|directory|any>\t<r|rw>\t<create 0|1>\t<path>
    //   FUPGRADE <qid> <win>\t<token>\t<commit 0|1>
    // answered GOT <qid> <json>, off the main thread (a path on a network
    // share can stall). EXACT field counts: a stray tab in a field must
    // never shift another into place (a dry-run upgrade read as a commit).
    bool up = line[1] == 'U';
    size_t at = up ? 9 : 7;
    size_t sp = line.find(' ', at);
    if (sp == std::string::npos) return;
    std::string qid = line.substr(at, sp - at);
    std::vector<std::string> p = split_tabs(line.substr(sp + 1));
    std::thread([up, qid, p]() {
      std::string j;
      if (up)
        j = p.size() == 3 && (p[2] == "0" || p[2] == "1") ? tf::upgrade(p[0], p[1], p[2] == "1")
                                                           : tf::jerr(EINVAL);
      else
        j = p.size() == 5 ? tf::grant(p[0], wire_unescape(p[4]), p[1], p[2] == "rw", p[3] == "1")
                          : tf::jerr(EINVAL);
      send_got(qid, j);
    }).detach();
    return;
  }
  if (line.rfind("FAPPDIR ", 0) == 0) { tf::set_appdir(wire_unescape(line.substr(8))); return; }
  if (line.rfind("EVAL@* ", 0) == 0) { eval_all(wire_unescape(line.substr(7))); return; }
  if (peel_target(line, "EVAL", winid, rest)) { eval_in(winid, wire_unescape(rest)); return; }

  if (peel_target(line, "TITLE", winid, rest)) {
    GtkWindow* win = win_for(winid);
    if (win) gtk_window_set_title(win, rest.c_str());
    return;
  }

  if (peel_target(line, "SIZE", winid, rest)) {
    int w = 0, h = 0;
    if (sscanf(rest.c_str(), "%d %d", &w, &h) == 2) set_content_size(winid, w, h);
    return;
  }

  if (line.rfind("DLG ", 0) == 0) {
    size_t sp = line.find(' ', 4);
    if (sp == std::string::npos) return;
    do_dialog(line.substr(4, sp - 4), line.substr(sp + 1));
    return;
  }

  // browser affordances (TODO-site-wrapper.md)
  if (line == "NAVHOOK 1" || line == "NAVHOOK 0") {
    g_nav_hook = line.back() == '1';
    return;
  }
  if (line.rfind("NAVR ", 0) == 0) {
    // NAVR <qid> allow|deny|external — answer to a held NAVQ policy ask.
    size_t sp = line.find(' ', 5);
    if (sp == std::string::npos) return;
    std::string v = line.substr(sp + 1);
    nav_resolve(line.substr(5, sp - 5), v == "deny" ? 1 : v == "external" ? 2 : 0);
    return;
  }
  if (line.rfind("POPUPR ", 0) == 0) {
    // POPUPR <qid> window|external|deny — answer to a POPUPQ ask.
    size_t sp = line.find(' ', 7);
    if (sp == std::string::npos) return;
    popup_resolve(line.substr(7, sp - 7), line.substr(sp + 1));
    return;
  }
  if (line.rfind("FIND ", 0) == 0) {
    // FIND <id> <term>\t<forward>\t<matchCase> — call-style, RET via id.
    size_t sp = line.find(' ', 5);
    if (sp == std::string::npos) return;
    auto p = split_tabs(line.substr(sp + 1));
    do_find(line.substr(5, sp - 5), tab_field(p, 0),
            tab_field(p, 1) != "0", tab_field(p, 2) == "1");
    return;
  }
  if (line.rfind("STOPFIND ", 0) == 0) {
    do_stopfind(line.substr(9));
    return;
  }

  if (line == "QUIT") { g_quitting = true; gtk_main_quit(); return; }
  if (line.rfind("RUNFILE ", 0) == 0) {
    g_run_file = wire_unescape(line.substr(8));
    return;
  }
  if (line == "QUITHOOK 1" || line == "QUITHOOK 0") {
    g_quit_hook = line.back() == '1';
    return;
  }
  if (line.rfind("QUITR ", 0) == 0) {
    // QUITR <qid> 1|0 — answer to a QUITQ (stale ids ignored).
    size_t sp = line.find(' ', 6);
    if (sp == std::string::npos) return;
    long qid = std::atol(line.substr(6, sp - 6).c_str());
    if (!g_quit_pending || qid != g_quit_qid) return;
    g_quit_pending = false;
    if (line.substr(sp + 1) == "1" && !g_quitting) { g_quitting = true; gtk_main_quit(); }
    return;
  }
  if (line == "RELOAD") {
    // Windowless: app.reload() means the named windows that are open.
    if (g_wv) webkit_web_view_reload_bypass_cache(g_wv);
    else for (auto& kv : g_secwins)
      if (kv.second->wv) webkit_web_view_reload_bypass_cache(kv.second->wv);
    return;
  }
  // PRINT | PRINT@<winid> — the asking window is the one that prints.
  if (line == "PRINT" || line.rfind("PRINT@", 0) == 0) {
    std::string wid = line.size() > 6 ? line.substr(6) : "";
    WebKitWebView* target = wv_for(wid);
    GtkWindow* parent = win_for(wid);
    if (!target) return;
    WebKitPrintOperation* op = webkit_print_operation_new(target);
    webkit_print_operation_run_dialog(op, parent);
    g_object_unref(op);
    return;
  }

  // Bare: the app menu, shown by every window that hasn't overridden.
  // @<win>: that window's own, main included (main has to name itself — a
  // bare MENUBEGIN already means something else).
  if (line == "MENUBEGIN" || line.rfind("MENUBEGIN@", 0) == 0) {
    g_build_mode = 1;
    g_build_menu_win = line.size() > 10 ? line.substr(10) : "";
    g_build_menubar.clear();
    g_build_stack.clear();
    g_build_edit_idx = -1;
    return;
  }
  // MENURESET@<win>: drop the override, back to inheriting the app menu.
  if (line.rfind("MENURESET@", 0) == 0) {
    std::string id = line.substr(10);
    if (WinMenu* wm = menu_for(id)) {
      wm->own.clear();
      wm->has_own = false;
      apply_menus(id);
    }
    return;
  }
  if (line.rfind("MENUUPD ", 0) == 0) { menu_update(line.substr(8)); return; }
  // MENUUPD@<win> <fields> — just that window's copy of the id.
  if (line.rfind("MENUUPD@", 0) == 0) {
    size_t sp = line.find(' ', 8);
    if (sp != std::string::npos)
      menu_update(line.substr(sp + 1), line.substr(8, sp - 8));
    return;
  }

  if (line.rfind("TRAYBEGIN", 0) == 0) {
    g_build_mode = 2;
    g_build_tray = TraySpec();
    auto f = split_tabs(line.size() > 10 ? line.substr(10) : "");
    g_build_tray.title = tab_field(f, 0);
    g_build_tray.icon = tab_field(f, 1);
    g_build_tray.template_icon = tab_field(f, 2) != "0";
    g_build_tray.tooltip = tab_field(f, 3);
    g_build_tray.primary = tab_field(f, 4) == "1";
    g_build_stack.clear();
    g_build_stack.push_back(&g_build_tray.items);
    return;
  }
  if (line == "TRAYREMOVE") { remove_tray(); return; }

  if (line == "CTXBEGIN") {
    g_build_mode = 3;
    g_ctx_items.clear();
    clear_registry_kind("ctx");
    g_build_stack.clear();
    g_build_stack.push_back(&g_ctx_items);
    return;
  }
  if (line == "CTXCLEAR") {
    g_ctx_custom = false;
    g_ctx_items.clear();
    if (g_ctx_menu) gtk_widget_destroy(g_ctx_menu);  // its items leave g_items
    return;
  }
  if (line.rfind("CTXSUPPRESS", 0) == 0) {
    g_ctx_suppress = line.size() > 12 && line.substr(12) == "1";
    return;
  }

  if (peel_target(line, "WINOP", winid, rest)) { do_winop(winid, rest); return; }
  if (peel_target(line, "CHROME", winid, rest)) { apply_chrome(winid, split_tabs(rest)); return; }

  if (peel_target(line, "DRAGWIN", winid, rest)) {
    GtkWindow* win = win_for(winid);
    if (!win) return;
    GdkDisplay* d = gtk_widget_get_display(GTK_WIDGET(win));
    GdkSeat* seat = gdk_display_get_default_seat(d);
    // Prefer the device from the actual press (valid grab serial); fall back
    // to the seat pointer if we somehow never saw one.
    GdkDevice* owned_dev = (GdkDevice*)g_weak_ref_get(&g_last_press_device);
    GdkDevice* dev = owned_dev ? owned_dev : (seat ? gdk_seat_get_pointer(seat) : nullptr);
    if (!dev) return;
    GdkWindow* gw = gtk_widget_get_window(GTK_WIDGET(win));
    if (!gw) { if (owned_dev) g_object_unref(owned_dev); return; }
    int x = 0, y = 0;
    gdk_device_get_position(dev, nullptr, &x, &y);
    guint32 t = g_last_press_time ? g_last_press_time : gtk_get_current_event_time();
    gdk_window_begin_move_drag_for_device(gw, dev, 1, x, y, t);
    if (owned_dev) g_object_unref(owned_dev);
    return;
  }

  // Same dance as DRAGWIN (the live press carries the grab serial Wayland
  // needs), but resizing from a named edge.
  if (peel_target(line, "RESIZEWIN", winid, rest)) {
    GtkWindow* win = win_for(winid);
    if (!win) return;
    static const struct { const char* name; GdkWindowEdge edge; } EDGES[] = {
      {"nw", GDK_WINDOW_EDGE_NORTH_WEST}, {"n", GDK_WINDOW_EDGE_NORTH},
      {"ne", GDK_WINDOW_EDGE_NORTH_EAST}, {"w", GDK_WINDOW_EDGE_WEST},
      {"e", GDK_WINDOW_EDGE_EAST}, {"sw", GDK_WINDOW_EDGE_SOUTH_WEST},
      {"s", GDK_WINDOW_EDGE_SOUTH}, {"se", GDK_WINDOW_EDGE_SOUTH_EAST},
    };
    GdkWindowEdge edge = GDK_WINDOW_EDGE_SOUTH_EAST;
    for (const auto& e : EDGES) if (rest == e.name) { edge = e.edge; break; }
    if (!gtk_window_get_resizable(win)) return;
    GdkDisplay* d = gtk_widget_get_display(GTK_WIDGET(win));
    GdkSeat* seat = gdk_display_get_default_seat(d);
    GdkDevice* owned_dev = (GdkDevice*)g_weak_ref_get(&g_last_press_device);
    GdkDevice* dev = owned_dev ? owned_dev : (seat ? gdk_seat_get_pointer(seat) : nullptr);
    if (!dev) return;
    GdkWindow* gw = gtk_widget_get_window(GTK_WIDGET(win));
    if (!gw) { if (owned_dev) g_object_unref(owned_dev); return; }
    int x = 0, y = 0;
    gdk_device_get_position(dev, nullptr, &x, &y);
    guint32 t = g_last_press_time ? g_last_press_time : gtk_get_current_event_time();
    gdk_window_begin_resize_drag_for_device(gw, edge, dev, 1, x, y, t);
    if (owned_dev) g_object_unref(owned_dev);
    return;
  }

  // AUDIOFILTERS <type,freq,q,gain>\t… — replace the chain (empty = clear)
  if (line.rfind("AUDIOFILTERS", 0) == 0 && line.rfind("AUDIOFILTERSET", 0) != 0) {
    static const std::set<std::string> kEqLabels = {
      "bq_peaking", "bq_lowshelf", "bq_highshelf", "bq_lowpass",
      "bq_highpass", "bq_bandpass", "bq_notch", "bq_allpass", "linear"
    };
    std::string rest = line.size() > 13 ? line.substr(13) : "";
    std::vector<EqFilter> prev = g_eq;
    g_eq.clear();
    for (const std::string& f : split_tabs(rest)) {
      if (f.empty()) continue;
      std::vector<std::string> p;
      size_t start = 0;
      for (;;) {
        size_t c = f.find(',', start);
        p.push_back(f.substr(start, c == std::string::npos ? c : c - start));
        if (c == std::string::npos) break;
        start = c + 1;
      }
      if (p.size() < 4 || !kEqLabels.count(p[0])) continue;
      EqFilter e;
      e.label = p[0];
      e.freq = atof(p[1].c_str());
      e.q = atof(p[2].c_str());
      e.gain = atof(p[3].c_str());
      if (!std::isfinite(e.freq) || !std::isfinite(e.q) || !std::isfinite(e.gain)) continue;
      e.gainR = e.gain;
      if (p.size() >= 5 && !p[4].empty()) {
        double gr = atof(p[4].c_str());
        if (!std::isfinite(gr)) continue;
        e.gainR = gr;
        e.split = true;
      }
      g_eq.push_back(e);
    }
    bool anySplit = false;
    for (const EqFilter& f : g_eq) if (f.split) { anySplit = true; break; }
    size_t cap = anySplit ? EQ_MAX_SPLIT : EQ_MAX_MONO;
    if (g_eq.size() > cap) g_eq.resize(cap);
    if (g_eq.empty()) { eq_stop(); return; }
    // Same shape (same filters in the same order)? Then this is a retune, and
    // rebuilding would drop audio for no reason — push the values instead.
    // Same labels AND same splitness: splitness changes the node naming, so
    // it is a shape change even though the filters look alike.
    bool sameShape = !g_eq_sink.empty() && prev.size() == g_eq.size()
                     && (anySplit == !g_eq_mono);
    for (size_t i = 0; sameShape && i < prev.size(); i++)
      if (prev[i].label != g_eq[i].label || prev[i].split != g_eq[i].split)
        sameShape = false;
    if (sameShape) eq_push_soon(); else eq_start();
    return;
  }
  // AUDIOBALANCE <-1..1> — stereo balance on the chain's output stream
  if (line.rfind("AUDIOBALANCE", 0) == 0) {
    g_eq_balance = line.size() > 13 ? atof(line.substr(13).c_str()) : 0;
    eq_apply_balance();
    return;
  }
  // AUDIOFILTERSET <index>\t<freq>\t<q>\t<gain> — retune one, no rebuild
  if (line.rfind("AUDIOFILTERSET ", 0) == 0) {
    auto f = split_tabs(line.substr(15));
    if (f.size() < 4) return;
    size_t i = (size_t)atoi(f[0].c_str());
    if (i >= g_eq.size()) return;
    double nf = atof(f[1].c_str()), nq = atof(f[2].c_str()), ng = atof(f[3].c_str());
    if (!std::isfinite(nf) || !std::isfinite(nq) || !std::isfinite(ng)) return;
    g_eq[i].freq = nf;
    g_eq[i].q = nq;
    g_eq[i].gain = ng;
    eq_push_params((int)i);
    return;
  }

  if (line.rfind("WINOPEN ", 0) == 0) { do_winopen(line.substr(8)); return; }
  if (line.rfind("WINCLOSE ", 0) == 0) { do_winclose(line.substr(9)); return; }

  if (line.rfind("CLIPWRITE ", 0) == 0) { do_clipwrite(line.substr(10)); return; }
  if (line.rfind("CLIPWATCH ", 0) == 0) {
    g_clip_watching = atoi(line.substr(10).c_str()) > 0;
    return;
  }

  if (line.rfind("GET ", 0) == 0) {
    size_t sp = line.find(' ', 4);
    if (sp == std::string::npos) return;
    answer_get(line.substr(4, sp - 4), line.substr(sp + 1));
    return;
  }

  if (line.rfind("NOTIFY ", 0) == 0) { do_notify(line.substr(7)); return; }

  auto qid_op = [&](const char* op, std::string& qid, std::string& body) -> bool {
    std::string prefix = std::string(op) + " ";
    if (line.rfind(prefix, 0) != 0) return false;
    size_t sp = line.find(' ', prefix.size());
    if (sp == std::string::npos) {
      qid = line.substr(prefix.size());
      body = "";
    } else {
      qid = line.substr(prefix.size(), sp - prefix.size());
      body = line.substr(sp + 1);
    }
    return true;
  };

  std::string qid, body;
  if (qid_op("KEYSTROKE", qid, body)) {
    bool ok = do_keystroke(body);
    send_got(qid, std::string("{\"ok\":") + (ok ? "true" : "false") +
                  ",\"trusted\":" + (ok ? "true" : "false") + "}");
    return;
  }
  if (qid_op("PERMCHK", qid, body) || qid_op("PERMREQ", qid, body)) {
    static const char* known[] = {"accessibility", "screen", "notifications",
                                  "microphone", "camera"};
    bool is_known = false;
    for (const char* k : known) if (body == k) is_known = true;
    send_got(qid, is_known ? "{\"status\":\"granted\"}"
                           : "{\"status\":\"unsupported\"}");
    return;
  }
  if (qid_op("SHELL", qid, body)) { do_shell(qid, body); return; }
  if (qid_op("LOGIN", qid, body)) { do_login(qid, body); return; }
  if (qid_op("POWER", qid, body)) { do_power(qid, body); return; }
  if (qid_op("SOUND", qid, body)) { do_sound(qid, body); return; }
  if (qid_op("SECRET", qid, body)) { do_secret(qid, body); return; }
  if (qid_op("COOKIES", qid, body)) { do_cookies(qid, body); return; }
  if (qid_op("CAPTURE", qid, body)) { do_capture(qid, body); return; }
  if (qid_op("PDF", qid, body)) { do_pdf(qid, body, ""); return; }
  if (line.rfind("PDF@", 0) == 0) {                  // PDF@<winid> <qid> <path>
    size_t sp0 = line.find(' ', 4);
    size_t sp1 = sp0 == std::string::npos ? sp0 : line.find(' ', sp0 + 1);
    if (sp1 != std::string::npos) {
      do_pdf(line.substr(sp0 + 1, sp1 - sp0 - 1), line.substr(sp1 + 1),
             line.substr(4, sp0 - 4));
    }
    return;
  }
  if (qid_op("SNAP", qid, body)) { do_snap(qid, body, ""); return; }
  if (line.rfind("SNAP@", 0) == 0) {                 // SNAP@<winid> <qid> <path>
    size_t sp0 = line.find(' ', 5);
    size_t sp1 = sp0 == std::string::npos ? sp0 : line.find(' ', sp0 + 1);
    if (sp1 != std::string::npos)
      do_snap(line.substr(sp0 + 1, sp1 - sp0 - 1), line.substr(sp1 + 1),
              line.substr(5, sp0 - 5));
    return;
  }
  if (qid_op("THUMB", qid, body)) { do_thumb(qid, body); return; }
  // No portable "prove it's the user" gate on Linux (polkit authorizes
  // specific actions, not identity). Fail closed — an app gating a sensitive
  // action on this sees false and blocks, which is the safe default.
  if (qid_op("AUTH", qid, body)) { send_got(qid, "{\"ok\":false}"); return; }
  if (qid_op("SAY", qid, body)) { do_say(qid, body); return; }
  if (line == "SAYSTOP") { do_saystop(); return; }
  if (qid_op("VOICES", qid, body)) { do_voices(qid); return; }
  if (qid_op("PICKCOLOR", qid, body)) { do_pickcolor(qid); return; }
  if (qid_op("OCR", qid, body)) {
    got_unsupported(qid, "OCR isn't available on Linux");
    return;
  }
  if (qid_op("OSA", qid, body)) {
    got_unsupported(qid, "AppleScript is macOS-only");
    return;
  }
  if (qid_op("SPOTLIGHT", qid, body)) {
    do_spotlight(qid, body);
    return;
  }
  if (qid_op("RECORD", qid, body)) {
    got_unsupported(qid, "screen recording isn't supported on Linux yet "
                         "(would need the ScreenCast portal)");
    return;
  }
  if (qid_op("WINCTRL", qid, body)) {
    got_unsupported(qid, "moving other apps' windows isn't supported on Linux");
    return;
  }
  if (line.rfind("AI available ", 0) == 0) {
    send_got(line.substr(13), "{\"status\":\"unsupported\"}");
    return;
  }
  if (line.rfind("AI generate ", 0) == 0) {
    std::string q = line.substr(12);
    size_t sp = q.find(' ');
    if (sp != std::string::npos) q = q.substr(0, sp);
    size_t tab = q.find('\t');
    if (tab != std::string::npos) q = q.substr(0, tab);
    send_got(q, "{\"ok\":false,\"error\":\"not built in\"}");
    return;
  }
  if (line == "AUDIOTAP STOP") { tap_stop(); return; }
  if (qid_op("AUDIOTAP", qid, body)) { do_audiotap(qid, body); return; }
  if (line.rfind("SAMPLER ", 0) == 0) { do_sampler_line(line.substr(8)); return; }
  if (line == "MOUSETRACK STOP") { mt_stop(); return; }
  if (qid_op("MOUSETRACK", qid, body)) { mt_start(qid, body); return; }
  if (line.rfind("NOWPLAYING", 0) == 0) {
    do_nowplaying(line.size() > 11 ? line.substr(11) : "");
    return;
  }

  if (line.rfind("HKREG ", 0) == 0) {
    // HKREG <qid> <id>\t<combo> — answered, so register() can say whether
    // it worked
    std::string rest = line.substr(6);
    size_t sp = rest.find(' ');
    std::string qid = rest.substr(0, sp);
    auto f = split_tabs(sp == std::string::npos ? "" : rest.substr(sp + 1));
    std::string why = hotkey_register(tab_field(f, 0), tab_field(f, 1));
    send_got(qid, why.empty() ? "{\"ok\":true}"
                              : "{\"ok\":false,\"error\":" + json_escape(why) + "}");
    return;
  }
  if (line.rfind("HKUNREG ", 0) == 0) { hotkey_unregister(line.substr(8)); return; }

  if (line.rfind("ATTENTION", 0) == 0) {
    if (g_win) gtk_window_set_urgency_hint(g_win, TRUE);
    return;
  }
  if (line.rfind("APPICON ", 0) == 0) {
    std::string path = wire_unescape(line.substr(8));
    if (!path.empty() && !file_exists(path)) return;
    g_icon_path = path; // empty = back to the startup icon
    path = app_icon_path();
    if (path.empty()) return;
    // Windowless: no main window to carry it — the named ones do.
    if (g_win) set_window_icon(g_win, path);
    else for (auto& kv : g_secwins)
      if (kv.second->win) set_window_icon(kv.second->win, path);
    return;
  }
  if (line.rfind("BADGE", 0) == 0) {
    std::string t = line.size() > 6 ? wire_unescape(line.substr(6)) : "";
    // Unity's badge is a COUNT, not free text: macOS takes any string, this
    // takes a number. A non-numeric badge can't be represented, so it hides
    // rather than showing something wrong.
    char* end = nullptr;
    long n = std::strtol(t.c_str(), &end, 10);
    g_badge_visible = !t.empty() && end && *end == '\0';
    g_badge_count = g_badge_visible ? n : 0;
    unity_launcher_update();
    return;
  }
  if (line.rfind("PROGRESS", 0) == 0) {
    double v = line.size() > 9 ? std::atof(line.c_str() + 9) : -1.0;
    g_launch_progress = v > 1.0 ? 1.0 : v;
    unity_launcher_update();
    return;
  }
  // SHARE, QUICKLOOK: no Linux equivalent; capabilities() reports them false
  // so apps can check before calling.
}

// ------------------------------------------------------- main window close --

// setHideOnClose is a macOS idea: there an app outlives its last window and
// the Dock icon brings it back. A Linux desktop has nowhere to put that — a
// hidden toplevel takes its taskbar entry with it — so honouring the flag with
// nothing else on screen leaves a process the user can neither see nor quit.
// Hide only when there IS a way back: a tray item, accessory mode, or another
// window still up. Otherwise the close means what it means everywhere else on
// this desktop, and the app exits.
//
// Only for a USER close of this window. A programmatic hide still hides
// whatever it is told to, and the last SECONDARY closing is left alone — an
// app that answers that by showing its main window again (nib brings the
// Welcome screen back) would otherwise be killed in the gap before it could.
static bool can_live_hidden() {
  if (g_accessory || g_indicator) return true;
  for (auto& kv : g_secwins)
    if (kv.second->win && gtk_widget_get_visible(GTK_WIDGET(kv.second->win))) return true;
  return false;
}

// -- quit requests (#121) --
// `QUITHOOK 1` (backend onBeforeQuit, or a page's tiny.app.onBeforeQuit):
// closing the main window (close button, Alt+F4, the WM's Close) becomes
// `QUITQ <qid> window` and waits for `QUITR <qid> 1|0`. Backend QUIT and
// SIGTERM/SIGINT/SIGHUP are never asked. There's no session-end hook here
// (no GtkApplication / SessionManager registration) — logout ends the app
// the way SIGTERM does, and onQuit still runs in the backend.
// Main-thread state: handle_line runs on the GTK thread.
// (g_quit_hook / g_quit_pending / g_quit_qid are declared at the top.)

static gboolean on_main_delete(GtkWidget*, GdkEvent*, gpointer) {
  if (g_hide_on_close && can_live_hidden()) {
    gtk_widget_hide(GTK_WIDGET(g_win));
    return TRUE;
  }
  if (g_quit_hook) {
    if (!g_quit_pending) {
      g_quit_pending = true;
      pipe_write_line("QUITQ " + std::to_string(++g_quit_qid) + " window");
    }
    return TRUE;   // an approval arrives as QUITR and quits like QUIT
  }
  return FALSE;
}

static void on_main_destroy(GtkWidget*, gpointer) {
  if (!g_quitting) {
    g_quitting = true;
    gtk_main_quit();
  }
}

// The urgency hint latches: once ATTENTION sets it, nothing takes it back, so
// the window would keep demanding attention for the rest of the run. macOS's
// bounce and Windows' flash both stop once the user looks at the window, so
// drop the hint when focus arrives.
static gboolean on_main_focus_in(GtkWidget*, GdkEvent*, gpointer) {
  gtk_window_set_urgency_hint(g_win, FALSE);
  return FALSE;
}

// ------------------------------------------------------------ --open mode ---

// launcher --open <socket> <app-exe> [url-or-path]
// Forward a deep link / file open to the running app over its instance socket,
// starting the app first when needed. The registered .desktop Exec handler.
static int open_mode(int argc, char** argv) {
  if (argc < 4) {
    fprintf(stderr, "usage: launcher --open <socket> <app-exe> [arg]\n");
    return 1;
  }
  std::string sock_path = argv[2];
  std::string app_exe = argv[3];
  std::string arg = argc > 4 ? argv[4] : "";

  std::string json;
  if (arg.empty()) {
    json = "{\"activate\":true}";
  } else if (arg.find("://") != std::string::npos && arg.rfind("file://", 0) != 0 &&
             !file_exists(arg)) {
    json = "{\"url\":" + json_escape(arg) + "}";
  } else {
    std::string path = arg;
    if (arg.rfind("file://", 0) == 0) {
      char* p = g_filename_from_uri(arg.c_str(), nullptr, nullptr);
      if (p) { path = p; g_free(p); }
    }
    json = "{\"paths\":[" + json_escape(path) + "]}";
  }

  auto try_send = [&]() -> bool {
    struct sockaddr_un addr;
    if (sock_path.empty() || sock_path.size() >= sizeof(addr.sun_path)) return false;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, sock_path.c_str(), sock_path.size() + 1);
    if (connect(fd, (struct sockaddr*)&addr, sizeof addr) != 0) {
      close(fd);
      return false;
    }
    struct ucred cred {};
    socklen_t clen = sizeof(cred);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) != 0 ||
        cred.uid != geteuid()) {
      close(fd);
      return false;
    }
    std::string line = json + "\n";
    const char* p = line.data();
    size_t left = line.size();
    while (left > 0) {
      ssize_t n = write(fd, p, left);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) {
        close(fd);
        return false;
      }
      p += n;
      left -= (size_t)n;
    }
    close(fd);
    return true;
  };

  if (try_send()) return 0;
  // app not running: start it, then retry for a few seconds
  const gchar* spawn_argv[] = {app_exe.c_str(), nullptr};
  g_spawn_async(nullptr, (gchar**)spawn_argv, nullptr,
                (GSpawnFlags)(G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL),
                nullptr, nullptr, nullptr, nullptr);
  for (int i = 0; i < 100; i++) {
    g_usleep(100000);  // 100ms
    if (try_send()) return 0;
  }
  return 1;
}

// ------------------------------------------------------------------- main ---

int main(int argc, char** argv) {
  if (argc >= 2 && !strcmp(argv[1], "--open")) return open_mode(argc, argv);

  if (argc < 3) {
    fprintf(stderr,
            "usage: launcher <html-file-or-url> <socket> [title] [WxH] [version]\n");
    return 1;
  }
  g_target = argv[1];
  g_target_is_url = g_target.rfind("http://", 0) == 0 || g_target.rfind("https://", 0) == 0;
  std::string sock_path = argv[2];
  if (argc > 3) g_app_name = argv[3];
  if (argc > 4) sscanf(argv[4], "%dx%d", &g_width, &g_height);
  if (argc > 5) g_app_version = argv[5];
  const char* app_id = getenv("TINYJS_APP_ID");
  if (app_id && *app_id) {
    std::string clean;
    for (const char* p = app_id; *p; p++) {
      unsigned char c = (unsigned char)*p;
      if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-') clean += (char)c;
    }
    if (!clean.empty() && clean.find("..") == std::string::npos) g_app_id = clean;
  }
  const char* activation = getenv("TINYJS_ACTIVATION");
  g_accessory = activation && !strcmp(activation, "accessory");
  const char* no_main = getenv("TINYJS_NO_MAIN_WINDOW");
  g_windowless = no_main && !strcmp(no_main, "1");

  // WM_CLASS ↔ .desktop matching (StartupWMClass); must precede gtk_init
  g_set_prgname((g_app_id.empty() ? g_app_name : g_app_id).c_str());

  // No display = no webview, ever. Say so loudly and specifically: bare
  // gtk_init() would exit with an unprefixed "cannot open display" (easily
  // mistaken for an app bug — agents in headless sandboxes have burned real
  // time on that). Checked BEFORE the socket connect so the bridge's
  // "launcher exited before connecting" race reports the death instead of
  // waiting on a peer that already gave up.
  if (!getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY")) {
    fprintf(stderr,
        "tinyjs: cannot create the webview window: no display "
        "(DISPLAY and WAYLAND_DISPLAY are both unset — headless "
        "environment?).\n"
        "tinyjs: the app code is likely fine; run inside a desktop session "
        "or a virtual display (e.g. xvfb-run).\n");
    return 3;
  }
  // NVIDIA's proprietary driver + Wayland: its EGL explicit-sync path makes
  // the compositor reject our surface (GDK "Error 71", then _exit(1)) before
  // the page loads — stock MiniBrowser dies the same way (#78). The driver's
  // own opt-out keeps GPU compositing (unlike WEBKIT_DISABLE_*, which also
  // blacked out fullscreen video). Set before gtk_init so our EGL and the
  // WebKit children (they inherit environ) all see it; a user's explicit
  // value, including 0, wins.
  if (getenv("WAYLAND_DISPLAY") && access("/proc/driver/nvidia/version", F_OK) == 0)
    setenv("__NV_DISABLE_EXPLICIT_SYNC", "1", 0);
  if (!gtk_init_check(&argc, &argv)) {
    const char* d = getenv("DISPLAY");
    if (!d) d = getenv("WAYLAND_DISPLAY");
    fprintf(stderr,
        "tinyjs: cannot create the webview window: GTK could not open "
        "display '%s'.\n"
        "tinyjs: the app code is likely fine; this environment cannot show "
        "windows.\n", d ? d : "");
    return 3;
  }

  // connect to the backend
  struct sockaddr_un addr;
  if (sock_path.empty() || sock_path.size() >= sizeof(addr.sun_path)) {
    fprintf(stderr, "tinyjs: invalid socket path\n");
    return 1;
  }
  g_sock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (g_sock < 0) { perror("socket"); return 1; }
  memset(&addr, 0, sizeof addr);
  addr.sun_family = AF_UNIX;
  memcpy(addr.sun_path, sock_path.c_str(), sock_path.size() + 1);
  if (connect(g_sock, (struct sockaddr*)&addr, sizeof addr) != 0) {
    perror("connect");
    return 1;
  }
  {
    struct ucred cred {};
    socklen_t clen = sizeof(cred);
    if (getsockopt(g_sock, SOL_SOCKET, SO_PEERCRED, &cred, &clen) != 0 ||
        cred.uid != geteuid()) {
      fprintf(stderr, "tinyjs: socket peer uid mismatch\n");
      close(g_sock);
      return 1;
    }
  }

  // (gtk_init_check already ran, before the socket connect above)

  // tiny-media:// proxy scheme must be registered on the default context
  // before any webview exists
  webkit_web_context_register_uri_scheme(web_ctx(),
      "tiny-media", media_scheme_cb, nullptr, nullptr);

  // pageOrigin "app" (#123): serve the main page's folder at
  // app://localhost/. Secure (WebGPU, clipboard, getUserMedia need a secure
  // context) and CORS-enabled (WebKitGTK refuses fetch() on a scheme that
  // isn't); the handler itself only answers app://localhost.
  if (const char* po = getenv("TINYJS_PAGE_ORIGIN"); po && !strcmp(po, "app") &&
      !g_target_is_url && !g_target.empty()) {
    std::string f = real_path(g_target);
    if (!f.empty()) {
      g_app_root = f.substr(0, f.rfind('/'));
      if (g_app_root.empty()) g_app_root = "/";
      g_app_origin = true;
      WebKitWebContext* ctx = web_ctx();
      webkit_web_context_register_uri_scheme(ctx, "app", app_scheme_cb, nullptr, nullptr);
      WebKitSecurityManager* sm = webkit_web_context_get_security_manager(ctx);
      webkit_security_manager_register_uri_scheme_as_secure(sm, "app");
      webkit_security_manager_register_uri_scheme_as_cors_enabled(sm, "app");
      // <video>/<audio> can't load a custom scheme here; serve them over
      // loopback instead (media_srv_cb). Before the first make_ucm.
      media_srv_start();
    }
  }

  // Browser affordances config (TODO-site-wrapper.md). Linux is spawn-mode
  // always, so the env is the whole story — same as Windows.
  if (const char* v = getenv("TINYJS_DOWNLOADS"); v && *v) g_downloads_mode = v;
  if (const char* v = getenv("TINYJS_POPUPS"); v && *v) g_popup_mode = v;
  g_signal_connect(web_ctx(), "download-started",
                   G_CALLBACK(on_download_started), nullptr);

  // A monitor departing mid-session can strand windows in space (X11 moves
  // nothing on its own). One pass over what's VISIBLE when the topology
  // changes; hidden windows get their chance from the bridge when shown.
  {
    auto on_monitors = +[](GdkDisplay*, GdkMonitor*, gpointer) {
      if (!g_rescue_on) return;
      if (g_win && gtk_widget_get_visible(GTK_WIDGET(g_win))) rescue_offscreen(g_win);
      for (auto& kv : g_secwins)
        if (kv.second && kv.second->win &&
            gtk_widget_get_visible(GTK_WIDGET(kv.second->win)))
          rescue_offscreen(kv.second->win);
    };
    GdkDisplay* disp = gdk_display_get_default();
    if (disp) {
      g_signal_connect(disp, "monitor-added", G_CALLBACK(on_monitors), nullptr);
      g_signal_connect(disp, "monitor-removed", G_CALLBACK(on_monitors), nullptr);
      // screens() changed — plugged, removed, moved, rescaled, work area —
      // reported once things settle (one change fires a burst of these)
      static guint screens_timer = 0;
      auto on_screens = +[](GdkScreen*, gpointer) {
        if (screens_timer) g_source_remove(screens_timer);
        screens_timer = g_timeout_add(500, [](gpointer) -> gboolean {
          screens_timer = 0;
          pipe_write_line("SYS screens");
          return G_SOURCE_REMOVE;
        }, nullptr);
      };
      GdkScreen* scr = gdk_display_get_default_screen(disp);
      g_signal_connect(scr, "monitors-changed", G_CALLBACK(on_screens), nullptr);
      g_signal_connect(scr, "size-changed", G_CALLBACK(on_screens), nullptr);
    }
  }

  // Windowless: no main window, no WebView — the bridge opens named windows
  // on demand. Everything below that isn't the main window still runs.
  if (!g_windowless) {
    g_win = GTK_WINDOW(gtk_window_new(GTK_WINDOW_TOPLEVEL));
    gtk_window_set_title(g_win, g_app_name.c_str());
    gtk_window_set_default_size(g_win, g_width, g_height);
    gtk_window_set_position(g_win, GTK_WIN_POS_CENTER);
    apply_rgba_visual(GTK_WIDGET(g_win));
    const char* icon = getenv("TINYJS_ICON");
    if (icon && *icon) set_window_icon(g_win, icon);

    g_accel = gtk_accel_group_new();
    gtk_window_add_accel_group(g_win, g_accel);

    g_vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_container_add(GTK_CONTAINER(g_win), g_vbox);
    g_menubar = gtk_menu_bar_new();
    gtk_box_pack_start(GTK_BOX(g_vbox), g_menubar, FALSE, FALSE, 0);
    // main's WinMenu points at the widgets it already had; from here on every
    // window (main included) resolves its bar the same way.
    g_main_menu.bar = g_menubar;
    g_main_menu.accel = g_accel;

    g_wv = make_webview("main");
    gtk_box_pack_start(GTK_BOX(g_vbox), GTK_WIDGET(g_wv), TRUE, TRUE, 0);

    g_signal_connect(g_win, "window-state-event", G_CALLBACK(on_window_state), nullptr);
    g_signal_connect(g_win, "configure-event", G_CALLBACK(on_configure), nullptr);
    g_signal_connect(g_win, "delete-event", G_CALLBACK(on_main_delete), nullptr);
    g_signal_connect(g_win, "destroy", G_CALLBACK(on_main_destroy), nullptr);
    g_signal_connect(g_win, "focus-in-event", G_CALLBACK(on_main_focus_in), nullptr);

    load_target_into(g_wv, g_target);

    // Chrome from tinyjs.json, via the bridge's spawn env — applied before the
    // show below so a frameless app never flashes a decorated frame (the
    // socket CHROME line lands only after the window is up, and still arrives
    // and re-applies harmlessly). Note set_mwm_buttons is a no-op this early
    // (no GdkWindow yet); the socket pass covers it post-realize.
    if (const char* ch = getenv("TINYJS_CHROME"); ch && *ch)
      apply_chrome("", split_tabs(ch));

    const char* defer = getenv("TINYJS_DEFER_SHOW");
    g_defer_show = !g_accessory && defer && strcmp(defer, "1") == 0;
    if (g_accessory || g_defer_show) {
      if (g_accessory) gtk_window_set_skip_taskbar_hint(g_win, TRUE);
      // window stays hidden; only WINOP show reveals it (rememberWindows:
      // the bridge's, after restoring — or ours after 3s if that never comes)
      gtk_widget_show_all(g_vbox);
      gtk_widget_hide(g_menubar);
      if (g_defer_show)
        g_timeout_add(3000, [](gpointer) -> gboolean {
          if (g_defer_show && g_win) {
            g_defer_show = false;
            gtk_widget_show(GTK_WIDGET(g_win));
            gtk_window_present(g_win);
          }
          return G_SOURCE_REMOVE;
        }, nullptr);
    } else {
      gtk_widget_show_all(GTK_WIDGET(g_win));
      gtk_widget_hide(g_menubar);  // shown only when the app declares menus
    }
  }

  GtkClipboard* cb = gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
  g_signal_connect(cb, "owner-change", G_CALLBACK(on_clip_owner_change), nullptr);

  install_system_observers();
  send_theme();
  if (g_wv && debug_mode() == 2) inspector_open(g_wv);

  std::thread reader(reader_thread);
  reader.detach();

  // A terminated launcher must still run the teardown below — the tap's null
  // sink lingers by design, so exiting without destroying it leaves a stray
  // sink in the user's session for good. g_unix_signal_add dispatches on the
  // main loop, so the handler can do real work instead of being signal-safe.
  for (int sig : {SIGTERM, SIGINT, SIGHUP}) {
    g_unix_signal_add(sig, [](gpointer) -> gboolean {
      g_quitting = true;
      g_backend_lost = false;
      gtk_main_quit();
      return G_SOURCE_REMOVE;
    }, nullptr);
  }

  gtk_main();
  run_ended();

  if (g_inhibit_fd >= 0) close(g_inhibit_fd);
  eq_stop();
  tap_stop();
  smp_stop();
  remove_tray();
  cleanup_private_tmp_dir();
  _exit(0);
}
