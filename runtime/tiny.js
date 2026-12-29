// tinyjs client shim. Everything the runtime injects lives under `tiny`.
// window.__invoke is the native bound function (already promise-returning);
// window.__emit is how the backend pushes events into the page.
(() => {
  const call = (method, params) => window.__invoke(JSON.stringify({ method, params }));
  // a screen option can be an id or a screens() entry; the wire wants the id
  const scrId = (s) => (s && typeof s === 'object' ? s.id : s);
  // tiny.dialog's second argument: an options object, or (when the dialog has
  // a natural one) a bare string meaning that field. Anything else is a
  // mistake worth hearing about, not something to drop silently.
  const dialogOpts = (fn, opts, strField) => {
    if (opts == null) return {};
    if (typeof opts === 'string' && strField) return { [strField]: opts };
    if (typeof opts === 'object' && !Array.isArray(opts)) return opts;
    throw new TypeError(`tiny.dialog.${fn}(message, opts): opts must be an object`
      + (strField ? ` or a ${strField} string` : '') + `, got ${Array.isArray(opts) ? 'an array' : typeof opts}`);
  };
  // tiny.clipboard.onChange starts a watch only if this page hasn't one.
  let clipWatching = false;
  const handlers = Object.create(null);
  // tiny.app.onBeforeQuit handlers, and the answer to the bridge's ask:
  // ack at once (the bridge counts an unacked ask as "page gone" after 2s),
  // then run them in order; the first false cancels the quit. A handler
  // that throws counts as yes — it mustn't trap the user in the app.
  const quitHandlers = [];
  const answerBeforeQuit = async ({ qid, reason }) => {
    call('app.beforeQuitAnswer', { qid, ack: true }).catch(() => {});
    let ok = true;
    for (const fn of quitHandlers.slice()) {
      try { if (await fn({ reason }) === false) { ok = false; break; } }
      catch (e) { if (typeof reportError === 'function') reportError(e); }
    }
    // A reloaded page lost its handlers; let the bridge forget this window.
    if (!quitHandlers.length) call('app.beforeQuit', { on: false }).catch(() => {});
    call('app.beforeQuitAnswer', { qid, ok }).catch(() => {});
  };

  // tiny.fetch: like window.fetch, but the request runs in the backend (a
  // native process) — no CORS, CSP, or mixed-content limits, so the page can
  // reach any origin. Resolves to a real Response. Small responses arrive
  // whole; pass { stream: true } for a live streaming body — the Response's
  // body pulls chunks from the backend on demand (backpressured), which is
  // what an endless source like internet radio needs (a buffered fetch of a
  // never-ending stream would never resolve).
  const fetchSeq = new Uint32Array(1);
  const u8ToB64 = (u8) => {
    let s = '';
    for (let i = 0; i < u8.length; i += 0x8000)
      s += String.fromCharCode.apply(null, u8.subarray(i, i + 0x8000));
    return btoa(s);
  };
  const b64ToU8 = (str) => {
    const bin = atob(str);
    const u8 = new Uint8Array(bin.length);
    for (let i = 0; i < bin.length; i++) u8[i] = bin.charCodeAt(i);
    return u8;
  };
  const headersToObject = (h) => {
    if (!h) return undefined;
    if (typeof Headers !== 'undefined' && h instanceof Headers) {
      const o = {}; h.forEach((v, k) => { o[k] = v; }); return o;
    }
    if (Array.isArray(h)) { const o = {}; for (const [k, v] of h) o[k] = v; return o; }
    return h;
  };
  const normalizeBody = async (body) => {
    if (body == null) return {};
    if (typeof body === 'string') return { bodyText: body };
    if (body instanceof URLSearchParams) return { bodyText: body.toString() };
    if (body instanceof ArrayBuffer) return { bodyB64: u8ToB64(new Uint8Array(body)) };
    if (ArrayBuffer.isView(body)) return { bodyB64: u8ToB64(new Uint8Array(body.buffer, body.byteOffset, body.byteLength)) };
    if (typeof Blob !== 'undefined' && body instanceof Blob) return { bodyB64: u8ToB64(new Uint8Array(await body.arrayBuffer())) };
    return { bodyText: String(body) };
  };
  // Settles like promise, or rejects with the signal's reason once it aborts,
  // calling stop() to end the work behind it.
  const abortable = (promise, signal, stop) => {
    if (!signal) return promise;
    return new Promise((resolve, reject) => {
      const onAbort = () => { stop(); reject(signal.reason); };
      signal.addEventListener('abort', onAbort, { once: true });
      const off = () => signal.removeEventListener('abort', onAbort);
      promise.then((v) => { off(); resolve(v); }, (e) => { off(); reject(e); });
    });
  };
  const tinyFetch = async (url, init = {}) => {
    const id = 'f' + (++fetchSeq[0]);
    const streaming = !!init.stream;
    const signal = init.signal;
    const { bodyText, bodyB64 } = await normalizeBody(init.body);
    signal?.throwIfAborted();
    const cancel = () => call('fetch.cancel', { id }).catch(() => {});
    const head = await abortable(call('fetch', {
      url: String(url), id, stream: streaming,
      method: init.method, headers: headersToObject(init.headers),
      redirect: init.redirect, bodyText, bodyB64,
    }), signal, cancel);
    const respInit = { status: head.status, statusText: head.statusText, headers: head.headers };
    let resp;
    if (streaming) {
      let off = () => {};
      const stream = new ReadableStream({
        start(controller) {
          if (!signal) return;
          const onAbort = () => { off(); cancel(); controller.error(signal.reason); };
          signal.addEventListener('abort', onAbort, { once: true });
          off = () => signal.removeEventListener('abort', onAbort);
        },
        async pull(controller) {
          let r;
          try { r = await call('fetch.pull', { id }); } catch (e) { off(); throw e; }
          if (signal?.aborted) return;
          if (r.done) { off(); controller.close(); return; }
          controller.enqueue(b64ToU8(r.bodyB64));
        },
        cancel() { off(); return call('fetch.cancel', { id }); },
      });
      // 204/205/304 are null-body per spec — a Response body would throw.
      const nullBody = head.status === 204 || head.status === 205 || head.status === 304;
      resp = new Response(nullBody ? null : stream, respInit);
    } else {
      resp = new Response(head.bodyB64 ? b64ToU8(head.bodyB64) : null, respInit);
    }
    // Response.url / .redirected are read-only getters; shadow them so callers
    // that inspect the post-redirect URL see the real value.
    try {
      Object.defineProperty(resp, 'url', { value: head.url, configurable: true });
      Object.defineProperty(resp, 'redirected', { value: head.redirected, configurable: true });
    } catch {}
    return resp;
  };

  // Uncaught errors go to the backend, for onError and the log. Not the same one
  // twice in a row, and 20 in 10 s at most: an animation loop that throws would
  // otherwise report 60 a second.
  let errLast = '', errCount = 0;
  const sendError = (e, at) => {
    const isErr = e !== null && typeof e === 'object';
    const message = String((isErr ? e.message ?? e : e) ?? at.message ?? '');
    // Browsers report this harmless one as an error too.
    if (message.startsWith('ResizeObserver loop')) return;
    const stack = isErr && e.stack ? String(e.stack) : '';
    if (message + stack === errLast || errCount >= 20) return;
    errLast = message + stack;
    if (!errCount++) setTimeout(() => { errCount = 0; errLast = ''; }, 10000);
    call('app.error', { name: isErr && e.name ? String(e.name) : '', message, stack,
      url: at.filename || location.href, line: at.lineno, column: at.colno }).catch(() => {});
  };
  window.addEventListener('error', (e) => sendError(e.error, e));
  window.addEventListener('unhandledrejection', (e) => sendError(e.reason, {}));

  window.tiny = {
    api: {
      call,
      // Additive, like addEventListener: every fn registered for an event is
      // called on each push. Returns an unsubscribe — keep it if the handler
      // doesn't live as long as the page (all the tiny.*.on sugar returns it
      // too, and there the returned fn is the ONLY way to unhook, because the
      // sugar wraps your callback so off() can't match it by reference).
      on(event, fn) {
        (handlers[event] ||= []).push(fn);
        return () => window.tiny.api.off(event, fn);
      },
      off(event, fn) {
        const a = handlers[event];
        const i = a ? a.indexOf(fn) : -1;
        if (i !== -1) a.splice(i, 1);
      },
    },

    // Backend-proxied fetch (no CORS/CSP). Same shape as window.fetch, returns
    // a Response. Add { stream: true } for a live body (res.body.getReader())
    // — required for endless sources like internet radio.
    fetch: (url, init) => tinyFetch(url, init),

    // Same-app URL that streams a remote http(s) resource through the native
    // layer with permissive CORS. Drop it into a media element to get a
    // cross-origin stream (internet radio) into Web Audio — a MediaElementSource
    // on a cross-origin <audio> outputs silence by spec, but this URL is
    // CORS-approved so the EQ/analyser graph gets real samples:
    //   audio.crossOrigin = 'anonymous';
    //   audio.src = tiny.proxyURL('https://example.com/stream.mp3');
    // The native layer does the HTTP (redirects, byte-range/seek), so playback
    // keeps CoreMedia's buffering/reconnect. http/https upstreams only. The
    // launcher serves it only to the app's own origins and to "api".origins
    // keys that allow media.proxy (#30).
    proxyURL: (url) => 'tiny-media://proxy/?u=' + encodeURIComponent(String(url)),

    // A URL to use as an iframe's src for a player that refuses to run without
    // a Referer (YouTube's Error 153): file:// pages send none, so the backend
    // serves a small page on loopback that frames the target. Allowed hosts:
    // YouTube, Vimeo, and tinyjs.json's "embedHosts". Good for this run only.
    embedURL: (url) => call('embed.url', { url }),

    // A correct file:// URL for a disk path on every platform — hand-rolled
    // versions break on Windows (file://C:/… makes the drive the URL host).
    // Use for <audio>/<img>/<video> src of backend-provided paths.
    //
    // The URL is only half of it: the page can load a file:// path only if it
    // sits under the page's read root, which is the directory the page itself
    // was loaded from. Anything outside that — and a backend-provided path
    // usually is — needs "readAccess" in tinyjs.json (true for the home dir,
    // or a specific directory). Without it the element just fires `error`,
    // with nothing saying why.
    //
    // macOS: WebKit's file:// read grant also stops at the page's VOLUME —
    // even readAccess "/" can't reach /Volumes/<other disk> or a network
    // share, nor (for an app run off a mounted dmg) the boot disk. A path on
    // another volume than the page gets tiny-media://file/<path> instead,
    // which the launcher serves itself (same readAccess root, seekable).
    // A MediaElementSource taps it like a file:// track, with or without
    // crossOrigin (measured); responses carry ACAO:*, so crossorigin images
    // and cors fetches read it too.
    //
    // pageOrigin "app" (#123): an app://localhost page can't load file://
    // at all, so the launcher serves the file under its own origin at
    // app://localhost/__tiny/file/<path>: same readAccess root, any volume,
    // seekable, same-origin (no CORS involved).
    fileURL: (p) => {
      p = String(p);
      let appPage = false;
      try { appPage = location.protocol === 'app:'; } catch {}
      if (!appPage && p.startsWith('/') && !p.startsWith('//') && /Macintosh/.test(navigator.userAgent)) {
        // Every mounted volume but the boot disk lives under /Volumes;
        // autofs network mounts under /Network or /net.
        const vol = (q) => (/^\/(?:Volumes|Network|net)\/[^/]+/.exec(q) || ['/'])[0];
        let page = null; // a dev-server page has no file:// grant at all
        try {
          if (location.protocol === 'file:') page = vol(decodeURIComponent(location.pathname));
        } catch {}
        if (page !== vol(p))
          return 'tiny-media://file' + p.split('/').map(encodeURIComponent).join('/');
      }
      // Backslashes are separators ONLY in Windows-shaped paths (drive
      // letter or \\server UNC) — Unix filenames may legally contain them.
      if (/^[A-Za-z]:[\\/]/.test(p) || p.startsWith('\\\\')) p = p.replace(/\\/g, '/');
      const unc = p.startsWith('//'); // \\server\share — network/Parallels mounts
      if (!unc && !p.startsWith('/')) p = '/' + p; // C:/… needs the third slash
      const enc = p.split('/').map(encodeURIComponent).join('/')
        .replace(/%3A/gi, ':'); // keep the drive colon
      if (appPage) return 'app://localhost/__tiny/file' + enc;
      // UNC: the server becomes the URL host (file://server/share/…)
      return (unc ? 'file:' : 'file://') + enc;
    },

    log: (msg) => call('log', { msg }),
    // { ask: true }: run onBeforeQuit (backend, then pages) first, like a
    // user quit; resolves false if something cancelled.
    quit: (opts) => call('quit', opts?.ask ? { ask: true } : {}),

    // Which machine is this? os()/isMacOS()/isWindows()/isLinux() answer
    // synchronously (the webview's own UA is decisive: WKWebView says
    // Macintosh, WebView2 says Windows NT, WebKitGTK says Linux), so they're
    // safe to branch on during page setup. architecture() and capabilities()
    // ask the backend, which sees the real machine — a Mac webview reports
    // "MacIntel" even on Apple silicon, so arch cannot be read from the page.
    system: {
      os: () => (/Windows/i.test(navigator.userAgent) ? 'windows'
        : /Linux|X11/i.test(navigator.userAgent) ? 'linux' : 'macos'),
      isMacOS: () => window.tiny.system.os() === 'macos',
      isWindows: () => window.tiny.system.os() === 'windows',
      isLinux: () => window.tiny.system.os() === 'linux',
      // -> { os, arch: 'arm64'|'x86_64', session, desktop }. session/desktop
      // are the Linux display server ('x11' | 'wayland') and desktop name;
      // null elsewhere.
      info: () => call('system.info'),
      architecture: async () => (await call('system.info')).arch,
      // -> { os, <feature>: boolean, … }. What this machine can actually do,
      // so an app can degrade deliberately instead of calling something that
      // quietly does nothing (Wayland, for instance, ignores setPosition).
      capabilities: () => call('system.capabilities'),
      // The user's language preferences + time zone, from the OS:
      // { language, languages, system, region, timeZone }.
      //
      // A page usually doesn't need this — navigator.language, navigator.
      // languages and the whole of Intl already work here, and the
      // 'languagechange' event fires on window. Reach for it when you want
      // what the SYSTEM prefers rather than what this app declares it speaks:
      // on macOS navigator.language is filtered to the app's bundle
      // localizations, so an English-only app reports 'en' on a French Mac
      // while locale().system still says fr-FR.
      locale: () => call('system.locale'),

      // --- machine state -------------------------------------------------
      // Facts about the machine rather than things this app does, which is
      // why these live here and not on tiny.app.
      // { percent, charging, plugged, minutesRemaining } | null (desktops).
      battery: () => call('system.battery'),
      // { ssid, bssid, rssi, noise, txRate } | null (ssid needs Location).
      wifi: () => call('system.wifi'),
      // Seconds since the user's last input — pause polling when idle.
      idleTime: () => call('system.idleTime'),

      // What this machine is MISSING for a feature, and how to fix it. Linux
      // ships its media stack in pieces (AAC and H.264 live in optional
      // GStreamer plugin sets), so a feature can be absent on one box and
      // present on the next — ask instead of assuming, and tell the user
      // something actionable rather than letting audio go quiet.
      //
      //   const [aac] = await tiny.system.requirements(['media.aac']);
      //   if (!aac.ok) alert(`${aac.feature} needs:\n${aac.install.command}`);
      //
      // -> [{ id, ok, feature, detail, install: { manager, packages, command } }]
      // install is null when it's already there, or when nothing installable
      // would fix it (windowPosition on Wayland is the session, not a package).
      // Ids: media.aac, media.h264, media.mp3, speech, spotlight.index,
      // audioTap, mouseTracking, tray, windowPosition. Everything reports ok
      // on macOS/Windows.
      // Probes are cached for the life of the app, so a missing package stays
      // "missing" even after the user installs it — pass { refresh: true } to
      // re-probe, e.g. when they come back from a terminal and retry.
      requirements: (ids, opts = {}) =>
        call('system.requirements', { ids: ids ?? null, refresh: !!opts.refresh }),
      // Just the ones that aren't satisfied — the common case.
      missing: async (ids) => (await call('system.requirements', { ids: ids ?? null }))
        .filter((r) => !r.ok),

      // The presentable version: check, and if anything is missing put a native
      // dialog in front of the user that names the feature, explains why it's
      // absent, and offers to COPY the install command — nobody retypes
      // "gstreamer1.0-plugins-bad" correctly from a toast. Returns without
      // showing anything when everything is present, so it's safe to call
      // straight from a failure path:
      //
      //   audio.addEventListener('error', () => tiny.system.promptMissing(['media.aac']));
      //
      // -> { missing: [...], copied: boolean }. Packages for several missing
      // features merge into ONE command, so the user runs a single line.
      // opts: { title?, ok?, cancel? }.
      async promptMissing(ids, opts = {}) {
        const missing = (await call('system.requirements', { ids: ids ?? null }))
          .filter((r) => !r.ok);
        if (!missing.length) return { missing: [], copied: false };
        // One command for everything missing: same manager, packages merged,
        // deduped, order preserved.
        const mgr = missing.find((r) => r.install)?.install ?? null;
        const pkgs = [...new Set(missing.flatMap((r) => r.install?.packages ?? []))];
        const at = mgr ? mgr.command.indexOf(mgr.packages[0]) : -1;
        const cmd = !mgr || !pkgs.length ? null
          : at < 0 ? mgr.command                      // unexpected shape — use it as given
          : mgr.command.slice(0, at) + pkgs.join(' ');
        const detail = missing.map((r) => '• ' + r.feature + ' — ' + r.detail).join('\n\n')
          + (cmd ? '\n\n' + cmd : '');
        const title = opts.title
          ?? (missing.length === 1
            ? missing[0].feature + ' needs a system package'
            : 'Some features need system packages');
        // Nothing installable would fix it (Wayland's setPosition, say) — then
        // there is no command to copy, so just say what's up.
        if (!cmd) {
          await call('dialog.alert', { message: title, detail });
          return { missing, copied: false };
        }
        const yes = await call('dialog.confirm', {
          message: title, detail,
          ok: opts.ok ?? 'Copy install command',
          cancel: opts.cancel ?? 'Not now',
        });
        if (!yes) return { missing, copied: false };
        try { await call('clip.write', { text: cmd }); } catch (e) { return { missing, copied: false }; }
        return { missing, copied: true };
      },
    },
    // opts: { id?, subtitle?, sound? }. Packaged apps get real Notification
    // Center banners (app icon, permission prompt); clicks arrive via
    // tiny.app.onNotificationClick. Dev falls back to osascript.
    notify: (title, body, opts = {}) => call('notify', { title, body, ...opts }),

    win: {
      // Which window this page lives in. A GETTER on purpose: in a Linux
      // window-mode popup the page runs its OPENER's document-start shim, so
      // the baked-in id is the opener's until the launcher corrects
      // window.__TINY_WIN — which it does from the UI process, after this
      // client has already been built. Read late and it's the popup's own id;
      // read once at construction and `app.window(tiny.win.id)` from a popup
      // targets MAIN.
      get id() { return window.__TINY_WIN || 'main'; },
      // Open (or focus) another window; page = html file in your frontend dir.
      // size: 'WxH' is the page's box — a frameless window gets exactly that,
      // a titled one gets it plus a title bar (and, on Windows/Linux, plus a
      // menu bar when it has one: `size` stays the page's box either way).
      // The new window shows the app menu unless opened with
      // chrome: { menu: false }.
      open: (id, opts = {}) => call('win.open', { id, ...opts }),
      close: (id) => call('win.close', id ? { id } : {}),  // no id = this window
      windows: () => call('win.windows'),                  // ['main', ...]
      setTitle: (title) => call('win.setTitle', { title }),
      // The PAGE's box, decorations excluded — the same units win.open's
      // `size`, setMinSize and getState().width/height speak, so reading the
      // size and handing it straight back is a no-op. Top-left stays put.
      // { units: 'px' }: the pixels of the screen the window is on.
      setSize: (width, height, opts) => call('win.setSize', { width, height, units: opts?.units }),
      // hide(): hides the APP — focus returns to the previous app (palettes
      // can hide-then-paste with no frontmost tracking). hide({ app: false }):
      // put away just this window, the app stays put. show({ activate:
      // false }): surface the window without stealing focus (overlays/HUDs).
      hide: (opts) => call('win.hide', opts ?? {}),
      show: (opts) => call('win.show', opts ?? {}),
      center: () => call('win.center'),
      minimize: () => call('win.minimize'),
      fullscreen: () => call('win.fullscreen'),                    // toggles
      setAlwaysOnTop: (enabled) => call('win.setAlwaysOnTop', { enabled }),
      setResizable: (enabled) => call('win.setResizable', { enabled }),
      // Floor for user resizes (and win.open takes minSize: 'WxH'). Use it
      // when shrinking the window would push content out of view.
      setMinSize: (width, height) => call('win.setMinSize', { width, height }),
      // Native page zoom (0.25–5). The page keeps laying out in CSS px; the
      // window renders factor× — pair with setSize(w*f, h*f) for a crisp
      // "double size" mode on hi-dpi screens.
      setZoom: (factor) => call('win.setZoom', { factor }),
      // Mouse events pass through to what's behind (overlays/HUDs).
      setClickThrough: (enabled) => call('win.setClickThrough', { enabled }),
      // 'normal' | 'floating' | 'overlay' (above fullscreen) | 'desktop'.
      setLevel: (level) => call('win.setLevel', { level }),
      // Follow the user across every Space + float over fullscreen apps.
      setAllSpaces: (enabled) => call('win.setAllSpaces', { enabled }),
      // Top-left origin. Wayland forbids a client from placing its own
      // toplevels, so this (and center()) do nothing there — check
      // getState().canPosition and fall back to startDrag() for dragging.
      // { screen } (an id or a screens() entry): x/y relative to that
      // screen's top-left, in its points — or its pixels with units: 'px'.
      setPosition: (x, y, opts) => call('win.setPosition', { x, y, screen: scrId(opts?.screen), units: opts?.units }),
      // Clamp this window onto the nearest screen if nobody could see or
      // grab it (less than a sliver visible on any display). One-shot manual
      // form of the automatic stale-position rescue — mainly for apps that
      // set "offscreenRescue": false and place windows off-screen on purpose,
      // at the one moment they DO want a window back (e.g. after a restore).
      ensureOnScreen: () => call('win.ensureOnScreen'),
      restore: () => call('win.restore'),
      // { screen }: fullscreen on that screen (works on Wayland too).
      setFullscreen: (enabled, opts) => call('win.setFullscreen', { enabled, screen: scrId(opts?.screen) }),
      // { x, y, width, height, outer: { width, height }, fullscreen,
      //   minimized, visible, focused, alwaysOnTop, resizable,
      //   screen: { width, height, scale } }
      // width/height are the page's box (what setSize takes); `outer` is the
      // footprint on screen, decorations in — window.outerWidth/outerHeight
      // are 0 in a WKWebView, so this is the only way to ask. x/y are the
      // window's top-left, which is what setPosition takes.
      getState: () => call('win.getState'),
      // Window-state transitions as an event, no polling: fn gets { win,
      // fullscreen, maximized, minimized, focused } whenever one of those
      // flips, whatever the cause (green button, View menu, F11, a
      // programmatic setFullscreen). Broadcast to every window — check
      // data.win ('main' or a win.open id) if you only care about your own.
      // Same vocabulary as getState(). Returns an unsubscribe function.
      // Wayland never reports minimized (the compositor keeps it private).
      onState: (fn) => window.tiny.api.on('window-state', fn),
      // true: the close button hides the window instead of quitting the app.
      // A macOS idea — there the app outlives its last window and the Dock
      // icon brings it back. Windows and Linux have nowhere to put that (a
      // hidden window takes its taskbar button with it), so there the flag
      // holds only while there IS a way back: a tray icon, accessory mode, or
      // another window still up. Closing the last window of an ordinary app
      // quits it, as it does in every other app on those platforms.
      setHideOnClose: (enabled) => call('win.setHideOnClose', { enabled }),
      // { frame?, windowControls?, windowControlsPos?, transparent?, vibrancy?,
      // menu? } — frameless windows keep native resize/focus; mark your own
      // titlebar with data-tiny-drag. windowControls is the close/minimize/
      // maximize group (macOS's "traffic lights"): true | false | a subset
      // array such as ['close'] | [] for none. What each OS can honour
      // differs — ask tiny.system.capabilities().windowControls.
      // windowControlsPos: { x, y } from the window's top-left recenters the
      // traffic lights in a custom titlebar (frameless apps); null restores
      // the OS layout. macOS only, ignored elsewhere; survives resizes and
      // fullscreen round-trips — the launcher re-applies it.
      // menu:false shows no menu bar on THIS window (the app menu carries on
      // everywhere else) — a Windows/Linux question, ignored on macOS, where
      // the bar belongs to the app. Frameless and transparent windows never
      // draw one on Windows anyway.
      setChrome: (opts) => call('win.setChrome', opts),
      // No args: drag the window (frameless chrome). With { files: [path…],
      // image? }: drag real files OUT of the app (into Finder, Slack, …) —
      // call from a mousedown handler while the button is held.
      startDrag: (opts) => opts?.files ? call('win.dragOut', opts) : call('win.startDrag'),
      // Begin a resize from an edge: 'n','ne','e','se','s','sw','w','nw'.
      // Frameless windows get invisible grips automatically (see below); this
      // is for putting a resize handle somewhere of your own.
      startResize: (edge) => call('win.startResize', { edge }),
      dragOut: (opts) => call('win.dragOut', opts),
      zoom: () => call('win.zoom'),
      print: () => call('win.print'),
      // Render the page to a PDF file (vector) -> { path }.
      printToPDF: (path) => call('win.printToPDF', { path }),
      // Find-in-page (⌘F UI is the app's; this is the engine underneath).
      // -> { found, matches, activeMatch }: the next match is selected and
      // scrolled into view; call again to step. Counts are a JS text-walk on
      // top of the native find (approximate on exotic pages — hidden text
      // counts, shadow DOM doesn't). All three platforms — ask
      // tiny.system.capabilities().findInPage.
      find: (term, opts = {}) => call('win.find', { term, forward: opts.forward !== false, matchCase: !!opts.matchCase }),
      stopFind: () => call('win.stopFind'),
      // This window's OWN menu bar — same spec and same click event as
      // tiny.menu, but for this window alone. Windows without an override
      // keep showing the app menu, and a window opened later inherits it too.
      //
      // Hiding a bar is chrome, not menu: tiny.win.setChrome({ menu: false }),
      // or chrome.menu:false in tinyjs.json / win.open. The app menu is
      // untouched, so the other windows keep theirs.
      //
      // macOS has one bar for the whole app: it swaps to this window's menu
      // while the window is key, and back to the app menu when it isn't.
      menu: {
        set: (menus) => call('win.menu.set', { menus }),
        // Back to showing the app menu.
        reset: () => call('win.menu.reset'),
        // Patch one item in THIS window's bar; tiny.menu.update patches every
        // window's copy.
        update: (id, patch = {}) => call('win.menu.update', { id, ...patch }),
        get: (id) => call('win.menu.get', { id }),
      },
      // fn(paths): files dragged onto the window, as real filesystem paths.
      onDrop(fn) { return window.tiny.api.on('drop', ({ paths }) => fn(paths)); },
      // Native share sheet ({ text?, url?, paths?, x?, y? }) — anchor it at
      // the click: tiny.win.share({ url, x: e.clientX, y: e.clientY }).
      share: (opts) => call('win.share', opts ?? {}),
    },

    menu: {
      // menus: [{ title, items: [...] }]; items support { id, label, key?,
      // checked?, enabled?, icon?, submenu?: [...] } | { separator: true } — same
      // item shape works for tray and context menus.
      //
      // The APP menu: it shows on every window, including windows opened
      // later. (macOS has one bar for the whole app; Windows and Linux draw a
      // copy of it in each window.) For one window to differ, see
      // tiny.win.menu; for one window to show no bar, chrome.menu:false.
      set: (menus) => call('menu.set', { menus }),
      on(fn) { return window.tiny.api.on('menu', ({ id }) => fn(id)); },
      // Patch one item in place: update('mute', { checked: true, label: 'Muted' })
      update: (id, patch = {}) => call('menu.update', { id, ...patch }),
      get: (id) => call('menu.get', { id }),   // { exists, label, checked, enabled }
      // Right-click menu: [{ id, label } | { separator: true }]; null restores default.
      setContext: (items) => call('menu.setContext', { items }),
      onContext(fn) { return window.tiny.api.on('contextmenu', ({ id }) => fn(id)); },
    },

    // Persistent settings (JSON, in ~/Library/Application Support/<app id>/).
    store: {
      get: (key) => call('store.get', { key }),          // value | null
      set: (key, value) => call('store.set', { key, value }),
      delete: (key) => call('store.delete', { key }),
      all: () => call('store.all'),
    },

    // System-wide hotkeys, e.g. register('boss', 'cmd+shift+k').
    hotkey: {
      register: (id, combo) => call('hotkey.register', { id, combo }),
      unregister: (id) => call('hotkey.unregister', { id }),
      on(fn) { return window.tiny.api.on('hotkey', ({ id }) => fn(id)); },
      onRelease(fn) { return window.tiny.api.on('hotkey-release', ({ id }) => fn(id)); },
    },

    // Read the app's (or system's) rendered audio output as PCM — for VU
    // meters / visualizers, including audio that bypasses Web Audio (native
    // HLS, CORS-tainted streams). Read-only: it observes, it can't process.
    // Requires an "audioTap" key in tinyjs.json. macOS 14.2+.
    //   await tiny.audioTap.start({ scope: 'app', interval: 80 });
    //   tiny.audioTap.on(({ pcm, sampleRate, channels, frames, t }) => {
    //     const bin = atob(pcm), n = bin.length / 2, s = new Int16Array(n);
    //     for (let i = 0; i < n; i++) s[i] = (bin.charCodeAt(2*i) | (bin.charCodeAt(2*i+1) << 8)) << 16 >> 16;
    //     // …float = s[i] / 32768, interleaved by `channels`
    //   });
    // Native DSP on this app's OWN output — a graphic EQ, headphone
    // correction, a crossover — applied below the browser.
    //
    // Web Audio's BiquadFilterNode is the obvious tool, and on macOS and Windows
    // it works — reach for it when the page owns the samples anyway. These
    // filters exist for what it can't do: they apply to audio the page never
    // sees (raw radio, native HLS, a CORS-tainted <audio>), survive a reload,
    // and are one call instead of a graph. On Linux they're the ONLY option:
    // WebKitGTK renders the Web Audio graph on a normal-priority thread while
    // its media threads get real-time priority, so anything reaching
    // ctx.destination crackles however it's fed.
    //
    // Linux runs them in PipeWire; macOS (14.2+) in a muted Core Audio process
    // tap fed back through an aggregate device, with the same biquad maths, so
    // the same numbers give the same curve on both. Windows has no equivalent
    // yet and reports false. Check before using:
    //
    //   const can = await tiny.system.capabilities();
    //   if (can.audioFilters) await tiny.audio.filters(bands);
    //   else buildWebAudioChain();          // fine on macOS/Windows
    //
    // Types: peaking, lowshelf, highshelf, lowpass, highpass, bandpass, notch,
    // allpass (freq/q/gain, gain in dB) and gain (a linear multiplier, for a
    // preamp). Filters run in the order given.
    //
    // Every filter takes an optional `gainR` — the right channel's gain, when
    // it differs from the left. That's how you get balance without spending a
    // filter slot: fold it into a gain you already have.
    //   { type: 'gain', gain: 1.0, gainR: 0.4 }   // panned left
    //
    // At most 28 filters (15 if any filter uses gainR — per-channel gains
    // double the node count): PipeWire's filter-chain crashes above its node
    // ceiling, so the list is truncated rather than allowed to take the audio
    // server down. macOS caps at 32 for the same "a page shouldn't be able to
    // ask for unbounded work on the audio thread" reason.
    //
    // macOS only: taking audio off the speakers to filter it needs the
    // system-audio-capture permission, which is granted to a PACKAGED app on
    // first use (`tinyjs dev` has no bundle identity to grant it to). Until
    // that lands the chain is armed but idle — audio keeps playing unfiltered
    // rather than going silent, which is the one outcome worth designing
    // against here.
    // Replacing the chain rebuilds it (a brief gap) while changing only VALUES
    // retunes in place — so if a slider drives it, keep the shape stable and
    // vary the numbers.
    audio: {
      // Replace the whole chain. Idempotent; [] (or nothing) removes it and
      // restores unprocessed output.
      //   await tiny.audio.filters([{ type: 'peaking', freq: 60, q: 1.1, gain: 4 }]);
      filters: (list) => call('audio.filters', { filters: list ?? [] }),
      // Retune ONE filter in place — no rebuild, no gap. This is what a slider
      // drag should call.
      //   tiny.audio.filter(0, { gain: -3 });
      filter: (index, patch) => call('audio.filterSet', { index, filter: patch ?? {} }),
      // Stereo balance, -1 (left) .. 0 .. 1 (right) — applied to the chain's
      // output, so it costs no filter slot and never rebuilds. Needs an active
      // chain (filters() with at least one entry); amp keeps a flat chain up
      // for exactly this.
      balance: (v) => call('audio.balance', { value: v }),
      // No filters and a centred balance — same as pageChain's clear().
      clear: async () => { await call('audio.balance', { value: 0 }); return call('audio.filters', { filters: [] }); },
      // The same chain, built from Web Audio nodes IN THE PAGE — for where the
      // native chain doesn't exist. On Windows it can't (silencing the direct
      // path means session volume, which Windows persists on a key every
      // WebView2 app shares — TODO-audio-filters.md has the measurements), so
      // capabilities().audioFilters is false there and this is the fallback.
      // Web Audio's BiquadFilterNode is the same RBJ cookbook as PipeWire's
      // bq_* and the macOS tap, so the same numbers give the same curve.
      //
      // Same verbs as tiny.audio itself, so an app picks a backend once:
      //
      //   const can = await tiny.system.capabilities();
      //   const eq = can.audioFilters ? tiny.audio : tiny.audio.pageChain(ctx);
      //   if (eq.input) src.connect(eq.input), eq.output.connect(ctx.destination);
      //   await eq.filters(bands);      // identical from here on
      //
      // Page-SCOPED, and that's the honest difference: it filters only what
      // you route through input→output, not native HLS or a CORS-tainted
      // <audio> the page never gets samples for. Two more edges, both real:
      // shelf `q` is ignored (Web Audio shelves fix S=1; native honors it),
      // and per-filter `gainR` is ignored — use balance(). Do NOT reach for
      // this on Linux: anything hitting ctx.destination crackles there
      // (measured — it's why the native chain exists).
      pageChain(ctx) {
        const input = ctx.createGain();
        // Balance stage: force stereo up-front (a mono source into a bare
        // splitter puts silence on the right), then split, per-side gains,
        // merge. Always in-line, unity until balance() is called.
        const balIn = ctx.createGain();
        balIn.channelCount = 2;
        balIn.channelCountMode = 'explicit';
        const split = ctx.createChannelSplitter(2);
        const gL = ctx.createGain(), gR = ctx.createGain();
        const merge = ctx.createChannelMerger(2);
        const output = ctx.createGain();
        balIn.connect(split);
        split.connect(gL, 0);
        split.connect(gR, 1);
        gL.connect(merge, 0, 0);
        gR.connect(merge, 0, 1);
        merge.connect(output);
        let nodes = [], specs = [];
        // Retunes ramp over ~15ms (a bare .value write zippers audibly on a
        // slider drag); a NEW node gets its values outright — ramping there
        // would sweep in from Web Audio's defaults instead.
        const tune = (p, v, now) =>
          now ? (p.value = v) : p.setTargetAtTime(v, ctx.currentTime, 0.015);
        const apply = (node, f, now) => {
          if (node.frequency) {
            tune(node.frequency, Number(f.freq ?? 1000), now);
            tune(node.Q, Number(f.q ?? 1), now);
            tune(node.gain, Number(f.gain ?? 0), now);  // dB, like the native chain
          } else {
            tune(node.gain, Number(f.gain ?? 1), now);  // 'gain' is a linear multiplier
          }
        };
        const chain = {
          input, output,
          filters(list) {
            input.disconnect();
            for (const n of nodes) n.disconnect();
            specs = (list ?? []).map((f) => ({ ...f }));
            nodes = specs.map((f) => {
              let n;
              if (f.type === 'gain') n = ctx.createGain();
              else { n = ctx.createBiquadFilter(); n.type = f.type ?? 'peaking'; }
              apply(n, f, true);
              return n;
            });
            let prev = input;
            for (const n of nodes) { prev.connect(n); prev = n; }
            prev.connect(balIn);
            return true;
          },
          // A real patch: merged onto what filters() set for that slot, so
          // filter(0, { gain: -3 }) leaves freq and q where they were.
          // A new `type` needs a different node, so that one rebuilds.
          filter(i, patch) {
            if (!nodes[i]) return true;
            const prevType = specs[i].type;
            specs[i] = { ...specs[i], ...patch };
            if (patch?.type != null && patch.type !== prevType) return chain.filters(specs);
            apply(nodes[i], specs[i]);
            return true;
          },
          balance(v) {
            const b = Math.max(-1, Math.min(1, Number(v) || 0));
            tune(gL.gain, b > 0 ? 1 - b : 1);
            tune(gR.gain, b < 0 ? 1 + b : 1);
            return true;
          },
          clear() { chain.filters([]); chain.balance(0); return true; },
        };
        chain.filters([]);
        return chain;
      },

      // One sampled-SFX mixer per app: short decoded sounds (wav/mp3/flac
      // guaranteed) fired with per-voice volume, pan and pitch, mixed into
      // one output. Game/UI sound effects — not streaming, not music (that's
      // <audio>), not a sequencer.
      //
      //   const s = tiny.audio.sampler;
      //   await s.load('coo', '/abs/path/coo.mp3');   // or an ArrayBuffer
      //   const v = await s.play('coo', { vol: 0.8, pan: -0.3, rate: 1.06 });
      //   v.set({ pan: 0.1 });      // live, no restart
      //   v.stop();                 // short fade-out, no click
      //   s.master(0.5);
      //   s.unload('coo');          // frees the decoded PCM; cuts its voices
      //
      // vol is linear 0..1, pan −1..1 equal-power (StereoPanner's law), rate
      // a playbackRate-style ratio (pitch and speed together). Up to 32
      // voices; past that play() steals the oldest rather than failing.
      // App-scoped: every window and the backend (app.audio.sampler) drive
      // the SAME mixer. On macOS/Windows it mixes in the main window's page
      // via Web Audio (a reload re-arms the bank by itself; playing voices
      // die); on Linux the launcher mixes natively, because Web Audio
      // crackles under WebKitGTK — capabilities().sampler says which, but
      // the API is identical. Load by path when you can: bytes are written
      // to the app cache once and loaded from disk, never streamed around.
      // Out of scope: sample-accurate scheduling (`start(when)`), per-voice
      // filters, MediaStreams.
      sampler: {
        async load(name, source) {
          const params = { name: String(name) };
          if (typeof source === 'string') params.path = source;
          else if (source instanceof ArrayBuffer) params.bytesB64 = u8ToB64(new Uint8Array(source));
          else if (ArrayBuffer.isView(source)) params.bytesB64 = u8ToB64(new Uint8Array(source.buffer, source.byteOffset, source.byteLength));
          else if (typeof Blob !== 'undefined' && source instanceof Blob) params.bytesB64 = u8ToB64(new Uint8Array(await source.arrayBuffer()));
          else throw new Error('sampler.load: pass a path or an ArrayBuffer');
          return call('sampler.load', params);
        },
        // opts: { vol?, pan?, rate?, loop? } -> a voice handle
        // { id, set({ vol?, pan?, rate? }), stop() }.
        async play(name, opts = {}) {
          const { id } = await call('sampler.play', { name: String(name), ...opts });
          return {
            id,
            set: (patch) => call('sampler.set', { id, ...(patch ?? {}) }),
            stop: () => call('sampler.stop', { id }),
          };
        },
        stopAll: () => call('sampler.stopAll'),
        master: (v) => call('sampler.master', { value: v }),
        unload: (name) => call('sampler.unload', { name: String(name) }),
      },
    },

    audioTap: {
      // opts: { scope?: 'app'|'system', excludeSelf?: boolean, interval?: ms }.
      // Resolves true, or throws an Error with a .code: 'unsupported' |
      // 'not-declared' | 'denied' | 'failed'.
      async start(opts = {}) {
        const r = await call('audioTap.start', opts);
        if (!r || !r.ok) {
          const e = new Error(r?.message || ('audioTap: ' + (r?.code || 'failed')));
          e.code = r?.code || 'failed';
          throw e;
        }
        return true;
      },
      stop: () => call('audioTap.stop'),
      // fn({ pcm, sampleRate, channels, frames, t }); pcm is base64 of
      // interleaved little-endian Int16.
      on(fn) { return window.tiny.api.on('audio-tap', fn); },
    },

    // Native clipboard (NSPasteboard in the launcher — no polling spawns).
    clipboard: {
      // -> { kind: 'files'|'image'|'color'|'text'|'empty', changeCount,
      //      text, html, paths, image (png temp path), imageSize, color,
      //      concealed (password-manager marker — history apps must skip),
      //      sourceApp ({ name, bundleId }), sourceURL (Chromium copies) }
      read: () => call('clip.read'),
      // { text?, html?, paths?, image? (png path/data-url/base64), color? }
      write: (data) => call('clip.write', data),
      changeCount: () => call('clip.changeCount'),
      watch(intervalMs) { clipWatching = true; return call('clip.watch', { intervalMs }); },
      unwatch() { clipWatching = false; return call('clip.unwatch'); },
      // fn({ changeCount, self }); self = our own write(). Starts watching
      // (500ms) if this page isn't already, like the backend's
      // onClipboardChange export does — a handler alone used to hear nothing.
      onChange(fn) {
        if (!clipWatching) window.tiny.clipboard.watch();
        return window.tiny.api.on('clipboard-change', fn);
      },
    },

    // Calls with no equivalent anywhere else — not "not ported yet", but
    // concepts the other OSes simply don't have. Anything that COULD exist
    // elsewhere stays on tiny.app and answers 'unsupported' until it does,
    // so implementing it later isn't another breaking rename.
    //
    // These reject on Windows and Linux. Guard with tiny.system.isMacOS().
    macos: {
      // AppleScript in-process (no osascript) -> result string | null;
      // rejects with the script error. Uses the 'automation' permission.
      applescript: (source) => call('macos.applescript', { source }),
      // Quick Look panel for path(s); quickLook() closes it.
      // opts: { maxWidth, maxHeight } caps the panel, in points.
      quickLook: (paths, opts) => call('macos.quickLook', { paths, opts }),
      // On-device OCR -> { text, blocks: [{ text, confidence, box }] }
      // (box normalized 0..1, top-left origin).
      ocr: (path) => call('macos.ocr', { path }),
      // Record a display to an .mp4. start({ screenId?, path }) resolves
      // once capturing; stop() -> { path, duration }. Needs the 'screen'
      // permission + macOS 14; rejects otherwise. Video only, one at a time.
      recorder: {
        start: (opts) => call('macos.recorder.start', opts ?? {}),
        stop: () => call('macos.recorder.stop'),
      },
      // On-device LLM (FoundationModels; offline, no key). Needs macOS 26 and
      // Apple Intelligence switched on — check ai.availability() first,
      // always; 'unsupported' also covers a launcher built without it.
      ai: {
        // 'available' | 'unavailable' | 'unsupported'
        availability: () => call('macos.ai.availability'),
        // generate(prompt, { instructions }) -> completion text; throws.
        // `tools` is backend-only (each one's run() has to stay in scope;
        // functions can't cross the bridge) — say so rather than drop it.
        generate: (prompt, opts) => {
          if (opts?.tools) console.warn('tiny.macos.ai.generate: `tools` only works from the backend (app.macos.ai.generate) — ignored here');
          return call('macos.ai.generate', { prompt, instructions: opts?.instructions });
        },
      },
      // Text selected in the frontmost app (Accessibility) — null if none.
      selectedText: () => call('macos.selectedText'),
      // Other apps' on-screen windows (Accessibility): [{ app, bundleId,
      // pid, title, index, x, y, width, height }] | null if not granted.
      otherWindows: () => call('macos.otherWindows'),
      // Move/resize another app's frontmost window (pid from otherWindows()).
      moveWindow: (pid, rect) => call('macos.moveWindow', { pid, ...(rect ?? {}) }),
    },

    // Native dialogs, run by the launcher — NSOpenPanel / NSAlert on macOS,
    // the common item dialog + MessageBox on Windows, GTK's chooser and
    // message dialogs on Linux. They're application-modal rather than
    // attached to a window, which is why they aren't on tiny.win.
    dialog: {
      // File pickers take { types: ['md', 'txt', ...] } — extensions, no dots —
      // to filter what's choosable (allowedContentTypes / COMDLG_FILTERSPEC /
      // GtkFileFilter). Omit types and everything is selectable. saveFile also
      // takes { name } to pre-fill the file name field (without one, macOS shows
      // 'Untitled' and Windows an empty field).
      openFile: (opts = {}) => call('dialog.openFile', { types: opts.types }),    // path | null
      openFiles: (opts = {}) => call('dialog.openFiles', { types: opts.types }),  // paths[] | null
      pickFolder: () => call('dialog.pickFolder'),                                // path | null
      saveFile: (opts = {}) => call('dialog.saveFile', { types: opts.types, name: opts.name }), // path | null
      // alert/confirm take { detail, ok, cancel } or just the detail string. A
      // string used to be spread into confirm's opts as { 0: 'D', ... } and
      // vanish (#81). ok/cancel relabel the buttons on every platform.
      // The bare window.alert/confirm/prompt are the page's own synchronous
      // primitives (tiny_js_confirm etc. in the launchers) — not these.
      alert: async (message, opts) => call('dialog.alert', { message, ...dialogOpts('alert', opts, 'detail') }), // true
      confirm: async (message, opts) => call('dialog.confirm', { message, ...dialogOpts('confirm', opts, 'detail') }), // true | false
      prompt: async (message, opts) => call('dialog.prompt', { message, ...dialogOpts('prompt', opts) }),   // string | null
    },

    // The browser's File System API on real files (#128): the app's own
    // folder, pickers, drops, backend grants; sync handles in Workers. The
    // code is runtime/tiny-files.js, which gen-client puts in front of this
    // file (the launcher also serves it to Workers as /__tiny/files.js).
    files: typeof __tinyFilesMake === 'function' ? __tinyFilesMake(call) : undefined,

    // System theme; also 'sleep'/'wake' events via tiny.api.on.
    theme: {
      get: () => call('theme.get'),                      // { dark } | null
      on(fn) { return window.tiny.api.on('theme', ({ dark }) => fn(dark)); },
    },

    app: {
      // { version: <app>, tinyjs: <framework that built it>, runtime: <txiki> }
      info: () => call('app.info'),
      // fn({ reason }) before a quit the USER asked for ('window' = main
      // window's close button, 'quit' = Cmd+Q / app-menu or Dock Quit,
      // 'session' = logout/shutdown, macOS only). Return false (or a promise
      // of it) to cancel. Plain tiny.quit() isn't asked; tiny.quit({ ask:
      // true }) is, with reason 'quit'. Returns an unsubscribe.
      onBeforeQuit(fn) {
        if (typeof fn !== 'function') throw new TypeError('tiny.app.onBeforeQuit(fn): fn must be a function');
        quitHandlers.push(fn);
        if (quitHandlers.length === 1) call('app.beforeQuit', { on: true }).catch(() => {});
        return () => {
          const i = quitHandlers.indexOf(fn);
          if (i === -1) return;
          quitHandlers.splice(i, 1);
          if (!quitHandlers.length) call('app.beforeQuit', { on: false }).catch(() => {});
        };
      },
      // Deep links + file associations (packaged .app; see tinyjs.json
      // "urlScheme" and "fileExtensions"). Cold-start events are buffered.
      onOpenUrl(fn) { return window.tiny.api.on('open-url', ({ url }) => fn(url)); },
      onOpenFiles(fn) { return window.tiny.api.on('open-files', ({ paths }) => fn(paths)); },
      onSecondLaunch(fn) { return window.tiny.api.on('second-launch', (info) => fn(info)); },
      // fn(id): a notification banner was clicked (packaged apps).
      onNotificationClick(fn) { return window.tiny.api.on('notification-click', ({ id }) => fn(id)); },
      // fn({ id, action, reply }): a notification action button / reply field
      // was used (tiny.notify(t, b, { actions: [{ id, title, reply? }] })).
      onNotificationAction(fn) { return window.tiny.api.on('notification-action', fn); },
      // Self-update for built apps ("update" in tinyjs.json) — app.update on
      // the backend. check() -> { available, current, latest, notes };
      // install() downloads, swaps the bundle and relaunches.
      update: {
        check: () => call('update.check'),
        install: () => call('update.install'),
      },
      // Post a native keystroke (e.g. 'cmd+v') -> { ok, trusted }; needs the
      // Accessibility permission (which names your app, not osascript).
      keystroke: (combo) => call('app.keystroke', { combo }),
      // keystroke('cmd+v'): paste into the frontmost app (hide first).
      paste: () => call('app.paste'),
      // 'accessibility' | 'screen' | 'notifications' | 'automation[:<id>]'
      // -> 'granted' | 'denied' | 'undetermined' | 'unsupported'
      permissions: {
        check: (name) => call('perm.check', { name }),
        request: (name) => call('perm.request', { name }),
      },
      // Global cursor position (same top-left coords as win.setPosition):
      // { x, y, window: { x, y, inside }, screen: { x, y, width, height,
      //   scale } } — window is relative to THIS window's content area
      // (clientX/clientY units, works even while the cursor is outside it)
      mousePosition: () => call('app.mouse'),
      // Opt-in outside-the-window tracking. mousePosition() is global on
      // macOS, Windows and X11 out of the box; on Linux-Wayland it only
      // tracks while the cursor is over the app (window.inside goes false
      // when it leaves). start() arms live global coords there via the
      // ScreenCast portal: one system consent dialog (remembered across
      // runs), and the screen-sharing indicator shows while armed. Resolves
      // { ok: true }, or throws an Error with .code: 'unsupported'|'denied'|'failed'.
      mouseTracking: {
        async start() {
          const r = await call('app.mouseTracking.start');
          if (!r || !r.ok) {
            const e = new Error(r?.message || ('mouseTracking: ' + (r?.code || 'failed')));
            e.code = r?.code || 'failed';
            throw e;
          }
          return { ok: true };
        },
        stop: () => call('app.mouseTracking.stop'),
      },
      // Every display (same top-left coords as win.setPosition): [{ id,
      // name, x, y, width, height, visible: {x,y,width,height}, scale,
      // primary }] — visible excludes the menu bar and Dock.
      // Also: uid (stable across reboots where the OS allows), internal
      // (built-in panel), pixels: { width, height, visible } (screen-local).
      screens: () => call('app.screens'),
      // Screen containing a global point / holding most of a global rect.
      screenAt: (x, y) => call('app.screenAt', { x, y }),
      screenFor: (rect) => call('app.screenFor', { rect }),
      // Screen of the focused window of ANY app (cursor's screen when it
      // shows none); null where the OS won't say (Wayland).
      foregroundScreen: () => call('app.foregroundScreen'),
      // A saved screen snapshot -> the connected screen it most likely is.
      matchScreen: (saved) => call('app.matchScreen', { saved }),
      // Screens plugged/unplugged/rearranged/rescaled: fn(screens).
      onScreensChanged: (fn) => window.tiny.api.on('screens-changed', fn),
      // Standard per-app directories: { home, data, cache, logs, temp,
      // downloads, desktop, documents } (data/cache/logs are per app id).
      paths: () => call('app.paths'),
      // Become the default opener for a file extension (or 'folder').
      // -> 'ok' | 'unsupported' | 'failed'. Linux only today; macOS and
      // Windows answer 'unsupported' rather than pretending, since one wants
      // a LaunchServices call and the other deliberately guards the setting.
      // Ask because the user asked — claiming .md on first run is the kind of
      // thing that makes people uninstall an app.
      setAsDefaultHandler: (ext) => call('app.setAsDefaultHandler', { ext }),
      // NSWorkspace verbs. open(): URL (any scheme) or file path in the
      // default app; reveal(): show in Finder; trash(): move to Trash
      // (recoverable). Resolve true; reject with the reason on failure.
      shell: {
        open: (target) => call('shell.open', { target }),
        reveal: (path) => call('shell.reveal', { path }),
        trash: (path) => call('shell.trash', { path }),
      },
      // Launch at login (built apps on all three OSes; dev mode → 'unsupported').
      // get()/set(v) -> 'enabled' | 'disabled' | 'requires-approval' |
      // 'unsupported'; 'requires-approval' = user must allow it in System
      // Settings > General > Login Items.
      launchAtLogin: {
        get: () => call('login.get'),
        set: (enabled) => call('login.set', { enabled }),
      },
      // --- decorating the OS's app surface ---------------------------------
      // The Dock (macOS), taskbar (Windows) and launcher (Linux) are surfaces
      // the OS owns and you decorate — so these are verbs named for intent,
      // not a namespace named after furniture. Each degrades honestly; ask
      // tiny.system.capabilities() what this machine can actually show.
      //
      // badge('3') shows a count; badge('') clears it.
      badge: (text) => call('app.badge', { text }),
      // Ask for the user's attention — bounce (macOS), flash the taskbar
      // button (Windows), set the urgency hint (Linux). Stops when the app is
      // activated; { critical: true } keeps going until the user acts.
      attention: (opts) => call('app.attention', opts ?? {}),
      // Replace the app icon from a png; '' resets to the bundle icon.
      // Render a canvas for live tiles. Composes with badge() and progress().
      icon: (path) => call('app.icon', { path }),
      // A determinate progress bar on the app icon: 0..1, null clears.
      // macOS draws it into the Dock tile (over icon(), if you set one);
      // Windows uses the taskbar button; Linux needs a dock that speaks the
      // Unity protocol (KDE Plasma, Ubuntu Dock) — capabilities() knows.
      progress: (value) => call('app.progress', { value }),
      // 'normal' — a normal app. 'menubar' — tray / menu-bar only: no Dock
      // icon or taskbar button, and out of the app switcher.
      presence: (mode) => call('app.presence', { mode }),
      // Keep the system awake (replaces `caffeinate`; released on quit or
      // crash automatically). { display: true } also keeps the screen on.
      power: {
        preventSleep: (reason, opts) => call('power.prevent', { reason, ...opts }),
        allowSleep: () => call('power.allow'),
      },
      // The active app right now: { name, bundleId, pid } | null.
      frontmostApp: () => call('app.frontmost'),
      // Find files by name/content (Spotlight) -> up to 100 paths.
      spotlight: (query) => call('app.spotlight', { query }),
      // The system alert beep — the one portable sound, everywhere.
      beep: () => call('sound.play', {}),
      // playSound(target) -> false if the name/file didn't load. `target` is:
      //   'info' | 'success' | 'alert' | 'error' — portable, mapped to each
      //     OS's nearest sound (Ping/Glass/Funk/Basso on macOS, the
      //     SystemAsterisk-family aliases on Windows, the freedesktop sound
      //     theme on Linux). Use these unless you need a specific sound.
      //   a platform sound name — 'Glass' (macOS), 'SystemHand' (Windows),
      //     'complete' (Linux). Names do NOT port: asking for 'Glass' on
      //     Windows resolves false rather than throwing or silently beeping.
      //   an absolute audio file path — the portable way to ship your own.
      playSound: (target) => call('sound.play', { target }),
      // Screenshot a display (id from screens(); default primary) ->
      // { path (png temp file — copy to keep), width, height }. Needs the
      // 'screen' permission + macOS 14; rejects with the reason otherwise.
      captureScreen: (screenId) => call('app.captureScreen', { screenId }),
      // System eyedropper (no screen-recording permission!) -> '#rrggbb'
      // or null on cancel.
      pickColor: () => call('app.pickColor'),
      // Thumbnail png for ANY file type -> { path, width, height };
      // size = bounding box in points (rendered @2x).
      thumbnail: (path, size) => call('app.thumbnail', { path, size }),
      // Keychain secrets under the app id (keytar role) — use for tokens,
      // never tiny.store.
      secrets: {
        get: (key) => call('secrets.get', { key }),          // string | null
        set: (key, value) => call('secrets.set', { key, value }),
        delete: (key) => call('secrets.delete', { key }),
      },
      // Sign in with OAuth 2.0 in the user's browser -> { accessToken,
      // refreshToken, expiresAt, … }. Keep the refresh token in secrets.
      oauth: {
        signIn: (options) => call('oauth.signIn', options),
        refresh: (options, refreshToken) => call('oauth.refresh', { options, refreshToken }),
        cancel: () => call('oauth.cancel'),
      },
      // Touch ID / account-password sheet -> true | false (false = cancel).
      authenticate: (reason) => call('app.authenticate', { reason }),
      // Now Playing (Control Center / lock screen) + media keys. set() arms
      // the keys; presses arrive via onMediaKey.
      nowPlaying: {
        set: (info) => call('nowplaying.set', info ?? {}),   // { title, artist,
        clear: () => call('nowplaying.clear'),               //  album, duration,
      },                                                     //  elapsed, playing }
      // fn({ command, time }): a media key / Control Center transport fired
      // (command: play|pause|toggle|next|previous|seek; time = seek target).
      onMediaKey(fn) { return window.tiny.api.on('media-key', fn); },
      // Speak text with a system voice -> resolves when playback finishes.
      // opts: { voice (id from voices() or a lang like 'en-AU'), rate 0..1 }.
      say: (text, opts) => call('app.say', { text, ...(opts ?? {}) }),
      stopSpeaking: () => call('app.stopSpeaking'),
      // [{ id, name, lang, quality }] — installed speech voices.
      voices: () => call('app.voices'),
    },

    tray: {
      // spec: { title?, icon?, template?, tooltip?, primaryAction?,
      //         menu?: [{ id, label, key? } | { separator: true }] }
      // icon: png path or 'sf:<name>' (SF Symbol); primaryAction: true makes a
      // left click fire onClick and moves the menu to right-click.
      // titleColor ('#rrggbb' | { light, dark }) / titleFont
      // ('monospacedDigit' | 'monospaced'): macOS only.
      set: (spec) => call('tray.set', spec),
      remove: () => call('tray.remove'),
      // The tray icon's on-screen rect { x, y, width, height } | null.
      position: () => call('tray.position'),
      on(fn) { return window.tiny.api.on('tray', ({ id }) => fn(id)); },          // menu item clicks
      onClick(fn) { return window.tiny.api.on('trayclick', () => fn()); },        // icon clicks
    },

    // What THIS page can actually do, by the tiny.* path you'd call: the OS,
    // the Linux session and tinyjs.json's "api" gate for this origin, in one
    // answer. Every tiny function exists on every page whether or not it
    // works, so `typeof` tells a wrapped site nothing — this does.
    //   await tiny.capabilities.ready;          // once (≤3s), then all sync
    //   tiny.capabilities.can('clipboard.write')   // true | false
    //   tiny.capabilities.can('tray.*')            // any tray call works
    //   tiny.capabilities.get('app.badge')  // { ok: false, why: 'platform', feature: 'badge' }
    //   tiny.capabilities.list()            // every path that works
    // why: 'gate' (needs: the names to enable in "api"), 'platform', 'session'
    // (Wayland), 'unknown' (no such path), 'pending' (before ready).
    // Informational only: the backend gate decides every call regardless.
    capabilities: {
      get ready() { return capReady; },
      can: (path) => capCan(path),
      get: (path) => capGet(path),
      list: () => capList(),
      // fn({ added, removed }) when the answer changes — including when the
      // first snapshot lands, so a page can render from this alone.
      onChange(fn) { return window.tiny.api.on('capabilities-change', fn); },
      // Ask again (the answer is fixed for a page's life today; this is for
      // the day something isn't).
      refresh: () => capFetch(),
    },
  };

  window.__emit = (msg) => {
    if (msg.event === 'beforequit') return answerBeforeQuit(msg.data);
    // Snapshot: a handler that unsubscribes (itself or a sibling) mid-dispatch
    // must not make forEach skip the next one. And one handler's mistake must
    // not silence the rest (the backend's fire() works the same way): report
    // it as an uncaught error — it still shows in the console — and go on.
    (Object.hasOwn(handlers, msg.event) ? handlers[msg.event] : []).slice().forEach((fn) => {
      try { fn(msg.data); }
      catch (e) {
        if (typeof reportError === 'function') reportError(e);
        else setTimeout(() => { throw e; });
      }
    });
  };

  // The tiny.audio.sampler HOST — the Web Audio mixer the bridge drives by
  // eval into the MAIN window on macOS/Windows (Linux mixes in the launcher
  // instead; there this object is simply never called). Defined on every
  // page for uniformity, used only where the bridge points at it. Not API:
  // pages call tiny.audio.sampler, which routes through the bridge so every
  // window and the backend share one mixer and one state owner.
  {
    let sctx = null, smaster = null, smval = 1, sseq = 1;
    const sbufs = {};    // name -> AudioBuffer
    const svoices = {};  // id -> { src, g, p, name, t }
    const ensure = () => {
      if (!sctx) {
        sctx = new AudioContext();
        smaster = sctx.createGain();
        smaster.gain.value = smval;
        smaster.connect(sctx.destination);
      }
      // Injected evals are never a user gesture; resume() covers a context
      // that came up suspended (autoplay policy) — it's ~ms when allowed.
      if (sctx.state === 'suspended') sctx.resume().catch(() => {});
      return sctx;
    };
    const glide = (param, v) => param.setTargetAtTime(v, sctx.currentTime, 0.005);
    const kill = (id, fade) => {
      const v = svoices[id];
      if (!v) return;
      delete svoices[id];
      try {
        if (fade) { glide(v.g.gain, 0); v.src.stop(sctx.currentTime + 0.05); }
        else v.src.stop();
      } catch {}
    };
    window.__tinySampler = {
      async load(name, path) {
        try {
          const ctx = ensure();
          let bytes;
          // Fast path: read the bank file directly (zero bytes over any
          // wire). Files outside the page's read root can't be — fall back
          // to asking the bridge for the bytes once.
          try {
            const r = await fetch(window.tiny.fileURL(path));
            if (!r.ok) throw new Error('http ' + r.status);
            bytes = await r.arrayBuffer();
          } catch {
            const { b64 } = await call('sampler.bytes', { name });
            bytes = b64ToU8(b64).buffer;
          }
          sbufs[name] = await ctx.decodeAudioData(bytes);
          call('sampler.hostResult', { name, ok: true });
        } catch (e) {
          call('sampler.hostResult', { name, ok: false, error: String((e && e.message) || e) });
        }
      },
      play(id, name, vol, pan, rate, loop) {
        const buf = sbufs[name];
        if (!buf) return;
        const ctx = ensure();
        // Voice cap with oldest-first stealing — the same 32 as the Linux
        // native mixer, so an app hears the same behavior everywhere.
        const ids = Object.keys(svoices);
        if (ids.length >= 32) {
          let oldest = null;
          for (const k of ids) if (!oldest || svoices[k].t < svoices[oldest].t) oldest = k;
          kill(+oldest, true);
        }
        const src = ctx.createBufferSource();
        src.buffer = buf;
        src.playbackRate.value = rate;
        src.loop = !!loop;
        const g = ctx.createGain();
        g.gain.value = vol;
        const p = ctx.createStereoPanner();
        p.pan.value = pan;
        src.connect(g); g.connect(p); p.connect(smaster);
        src.onended = () => {
          delete svoices[id];
          try { src.disconnect(); g.disconnect(); p.disconnect(); } catch {}
        };
        svoices[id] = { src, g, p, name, t: sseq++ };
        src.start();
      },
      set(id, vol, pan, rate) {
        const v = svoices[id];
        if (!v) return;
        if (vol != null) glide(v.g.gain, vol);
        if (pan != null) glide(v.p.pan, pan);
        if (rate != null) v.src.playbackRate.value = rate;
      },
      stop(id) { kill(id, true); },
      stopAll() { for (const k of Object.keys(svoices)) kill(+k, true); },
      master(v) {
        smval = v;
        if (smaster) glide(smaster.gain, v);
      },
      unload(name) {
        delete sbufs[name];
        // Cut, not fade: matches the native backend's documented unload.
        for (const k of Object.keys(svoices)) if (svoices[k].name === name) kill(+k, false);
      },
    };
  }

  // tiny.capabilities: which wire calls and events each tiny.* path makes,
  // read from the functions' own source, so the table can't drift from the
  // code: call('x'), api.on('e'), and other tiny functions they call. The
  // two closures that call through a helper are named by hand.
  const capUses = {};   // 'clipboard.onChange' -> { calls: [...], events: [...] }
  {
    const fns = {};
    const walk = (o, pre) => {
      for (const k of Object.keys(o)) {
        const path = pre + k;
        if (path === 'capabilities') continue;   // (its getter isn't ready yet)
        const v = o[k];
        if (typeof v === 'function') fns[path] = String(v);
        else if (v && typeof v === 'object') walk(v, path + '.');
      }
    };
    walk(window.tiny, '');
    const MANUAL = { fetch: { calls: ['fetch'], events: [] },
                     proxyURL: { calls: ['media.proxy'], events: [] } };
    const resolve = (path, seen) => {
      if (capUses[path]) return capUses[path];
      if (MANUAL[path]) return (capUses[path] = MANUAL[path]);
      const src = fns[path] || '';
      const calls = new Set([...src.matchAll(/\bcall\('([^']+)'/g)].map((m) => m[1]));
      const events = new Set([...src.matchAll(/api\.on\('([^']+)'/g)].map((m) => m[1]));
      seen.add(path);
      for (const [, ref] of src.matchAll(/window\.tiny\.([\w.]+)\(/g)) {
        if (seen.has(ref) || !(ref in fns) || ref.startsWith('api.')) continue;
        const u = resolve(ref, seen);
        u.calls.forEach((c) => calls.add(c)); u.events.forEach((e) => events.add(e));
      }
      return (capUses[path] = { calls: [...calls], events: [...events] });
    };
    for (const path of Object.keys(fns)) resolve(path, new Set());
  }
  let capVerdicts = null;
  const capOk = (path) => {
    const u = capUses[path];
    return !!(u && capVerdicts) && u.calls.every((c) => capVerdicts.calls[c] === true)
      && u.events.every((e) => capVerdicts.events[e] === true);
  };
  const capPath = (path) => String(path).replace(/^tiny\./, '');
  const capList = () => (capVerdicts ? Object.keys(capUses).filter(capOk).sort() : []);
  // 'ns.*' is every path under ns — can() is true when ANY of them works
  const capUnder = (p) => Object.keys(capUses).filter((k) => k.startsWith(p.slice(0, -1)));
  const capCan = (path) => {
    const p = capPath(path);
    return p.endsWith('.*') ? capUnder(p).some(capOk) : capOk(p);
  };
  const capGet = (path) => {
    const p = capPath(path);
    if (p.endsWith('.*')) {   // the first working path's answer, else the first's
      const under = capUnder(p);
      return capGet(under.find(capOk) ?? under[0] ?? p.slice(0, -2));
    }
    const u = capUses[p];
    if (!u) return { ok: false, why: 'unknown' };
    if (!capVerdicts) return { ok: false, why: 'pending' };
    const bad = [...u.calls.map((c) => capVerdicts.calls[c]),
                 ...u.events.map((e) => capVerdicts.events[e])].filter((v) => v !== true);
    if (!bad.length) return { ok: true };
    // the gate first: it's the one the manifest author can do something about
    const gated = bad.filter((v) => !v || v.why === 'gate');
    if (gated.length) return { ok: false, why: 'gate', needs: [...new Set(gated.map((v) => v?.needs).filter(Boolean))] };
    return { ok: false, why: bad[0].why, feature: bad[0].feature };
  };
  const capFetch = async () => {
    const all = Object.values(capUses);
    const before = capList();
    try {
      capVerdicts = await call('client.capabilities', {
        calls: [...new Set(all.flatMap((u) => u.calls))],
        events: [...new Set(all.flatMap((u) => u.events))],
      });
    } catch { return; }   // nothing claimed, which is the safe answer
    const after = capList();
    const added = after.filter((p) => !before.includes(p));
    const removed = before.filter((p) => !after.includes(p));
    if (added.length || removed.length)
      window.__emit({ event: 'capabilities-change', data: { added, removed } });
  };
  // ready never hangs: a page that awaits it first thing would hang with it,
  // and there IS a path whose calls never return (Windows window-mode popups,
  // TODO-site-wrapper.md), plus Linux D-Bus probes that can take a while.
  // Past the cap it resolves with nothing claimed; a late answer still lands
  // and fires onChange.
  const CAP_READY_MS = 3000;
  const capReady = Promise.race([capFetch(),
    new Promise((r) => setTimeout(r, CAP_READY_MS))]).then(() => {});

  // Announce this page to the backend once tiny is up. First boot and every
  // reload land here; the bridge uses the MAIN window's hello to re-arm the
  // sampler host on macOS/Windows (a reload wiped its decoded bank).
  call('client.hello').catch(() => {});

  // Drag regions for frameless windows: any element with data-tiny-drag acts
  // as a titlebar — drag moves the window, double-click zooms. Interactive
  // children (or anything inside data-tiny-nodrag) are left alone.
  window.addEventListener('mousedown', (e) => {
    if (e.button !== 0) return;
    if (!e.target.closest('[data-tiny-drag]')) return;
    if (e.target.closest('button, a, input, textarea, select, [contenteditable], [data-tiny-nodrag]')) return;
    // A titlebar click selects nothing: without this the webview's own
    // double/triple click still runs, and from a user-select:none bar it
    // selects the page's text next to it.
    if (e.detail >= 2) e.preventDefault();
    if (e.detail === 2) call('win.zoom');
    else call('win.startDrag');
  });

  // A file dropped where the page doesn't handle it is opened by the webview
  // in place of the app, or has its path typed into the editor under it
  // (#133). Cancel that default; tiny.win.onDrop still gets the paths. Bubble
  // phase on window, so the page's own handlers run first and see an
  // uncancelled event (editors such as ProseMirror skip a cancelled one).
  // Left alone: <input type=file>, text drags, and drags that began in this
  // page. A link or picture dragged in from a browser would navigate too, but
  // still drops into text fields. Windows: DROP_FORWARD_JS in launcher-win.cc
  // only forwards the paths and relies on this.
  // WebKitGTK hands the page a file-manager drag as text/uri-list with no
  // "Files", so it looks like a browser link. Only the drop can read the list,
  // and WebKit hides file: URLs from it: the type is listed but getData gives
  // "" (a browser link gives its URL). So an empty or all-file: list is a file
  // drop. Measured 2026-12-23, XDND from a uri-list source under XWayland.
  let ownDrag = false;
  const ownDragEnd = () => { ownDrag = false; };
  window.addEventListener('dragstart', () => {
    ownDrag = true;
    // dragend never comes if the dragged element was removed; the mouse only
    // moves again once the drag is over
    window.addEventListener('mousemove', ownDragEnd, { capture: true, once: true });
  }, true);
  window.addEventListener('dragend', ownDragEnd, true);
  const onlyFileUris = (dt) => {
    let lines;
    try { lines = dt.getData('text/uri-list').split(/\r?\n/); } catch { return false; }
    lines = lines.map((l) => l.trim()).filter((l) => l && !l.startsWith('#'));
    return lines.every((l) => /^file:/i.test(l));
  };
  const guardDrop = (e) => {
    if (e.defaultPrevented || ownDrag || !e.dataTransfer) return;
    const types = Array.from(e.dataTransfer.types);
    const el = e.composedPath()[0];
    const field = el instanceof Element ? el : el && el.parentElement;
    if (types.includes('Files')) {
      if (field && field.matches('input[type=file]:enabled')) return;
    } else if (types.includes('text/uri-list')) {
      if (field && (field.isContentEditable || field.matches('input, textarea'))
          && !(e.type === 'drop' && onlyFileUris(e.dataTransfer))) return;
    } else return;
    e.preventDefault();
  };
  window.addEventListener('dragover', guardDrop);
  window.addEventListener('drop', guardDrop);

  // Resize grips for frameless windows. An undecorated window has no WM resize
  // border and the WebView covers the whole surface, so without these a
  // frameless app simply cannot be resized. Eight thin strips around the edge,
  // invisible, above the page, each starting a native resize drag — so every
  // app gets working edges without doing anything, and pages that already have
  // their own handle are unaffected (theirs sits inside these 5px).
  // Only where the platform doesn't provide them. __TINY_FRAMELESS is injected
  // (as a boolean) by the Linux launcher, so its presence marks the host; its
  // value can't be trusted on its own, because the page is injected before the
  // CHROME op removes the decorations — ask the window itself instead.
  if (typeof window.__TINY_FRAMELESS === 'boolean') {
    const T = 5;                     // grip thickness, px
    const EDGES = [
      ['nw', 'nwse-resize', { left: 0, top: 0, width: T, height: T }],
      ['ne', 'nesw-resize', { right: 0, top: 0, width: T, height: T }],
      ['sw', 'nesw-resize', { left: 0, bottom: 0, width: T, height: T }],
      ['se', 'nwse-resize', { right: 0, bottom: 0, width: T, height: T }],
      ['n', 'ns-resize', { left: T, right: T, top: 0, height: T }],
      ['s', 'ns-resize', { left: T, right: T, bottom: 0, height: T }],
      ['w', 'ew-resize', { top: T, bottom: T, left: 0, width: T }],
      ['e', 'ew-resize', { top: T, bottom: T, right: 0, width: T }],
    ];
    const mount = () => {
      if (document.getElementById('__tinyGrips')) return;
      const host = document.createElement('div');
      host.id = '__tinyGrips';
      // pointer-events only on the strips, so the page keeps every other pixel
      host.style.cssText = 'position:fixed;inset:0;z-index:2147483647;pointer-events:none';
      for (const [edge, cursor, box] of EDGES) {
        const g = document.createElement('div');
        let css = 'position:absolute;pointer-events:auto;cursor:' + cursor + ';';
        for (const k in box) css += k + ':' + box[k] + 'px;';
        g.style.cssText = css;
        g.addEventListener('mousedown', (e) => {
          if (e.button !== 0) return;
          e.preventDefault(); e.stopPropagation();
          call('win.startResize', { edge });
        });
        host.appendChild(g);
      }
      document.body.appendChild(host);
    };
    // Not every frameless window wants edges: a fixed-size skin (a Winamp-style
    // deck) is meant to stay put, and it still resizes ITSELF for a shade view.
    // Opt out per page with <html data-tiny-noresize>, or globally by making the
    // window non-resizable — either way the grips stay off.
    const optedOut = () => document.documentElement.hasAttribute('data-tiny-noresize')
      || !!(document.body && document.body.hasAttribute('data-tiny-noresize'));
    call('win.getState')
      .then((s) => {
        if (!s || !s.chrome || s.chrome.frame !== false) return;
        if (s.resizable === false) return;
        const go = () => { if (!optedOut()) mount(); };
        if (document.body) go();
        else document.addEventListener('DOMContentLoaded', go);
      })
      .catch(() => {});
  }

  // pageOrigin "app" on Linux (#123). WebKitGTK's media stack can't load a
  // custom scheme at all (MEDIA_ERR_SRC_NOT_SUPPORTED before any request), so
  // the launcher serves the same files on a loopback port behind a per-run
  // secret and tells only app://localhost top documents where
  // (__TINY_MEDIA_BASE; absent everywhere else, so this is a no-op on macOS,
  // Windows, file:// pages and remote pages). Media src values that resolve
  // to app://localhost are pointed there: property and setAttribute writes,
  // new Audio(url), and elements the parser or innerHTML makes (a
  // MutationObserver). `src` reads back the app:// URL that was set;
  // currentSrc shows the loopback one. crossorigin defaults to "anonymous"
  // so Web Audio can tap them (the server answers ACAO app://localhost).
  (() => {
    let base = null;
    try {
      if (location.protocol === 'app:') {
        base = window.__TINY_MEDIA_BASE || null;
        try { delete window.__TINY_MEDIA_BASE; } catch {}
      }
    } catch {}
    if (!base) return;
    const isMedia = (el) => el instanceof HTMLMediaElement || el instanceof HTMLSourceElement;
    const toLoopback = (v) => {
      if (v == null || v === '') return null;
      let u;
      try { u = new URL(String(v), document.baseURI); } catch { return null; }
      if (u.protocol !== 'app:' || u.host !== 'localhost') return null;
      return { url: u.href, mapped: base + u.pathname + u.search + u.hash };
    };
    const asSet = new WeakMap(); // element -> { url, mapped }
    const setAttr = Element.prototype.setAttribute;
    const prep = (el, m) => {
      asSet.set(el, m);
      const media = el instanceof HTMLMediaElement ? el
        : el.parentElement instanceof HTMLMediaElement ? el.parentElement : null;
      if (media && !media.hasAttribute('crossorigin')) setAttr.call(media, 'crossorigin', 'anonymous');
    };
    for (const proto of [HTMLMediaElement.prototype, HTMLSourceElement.prototype]) {
      const d = Object.getOwnPropertyDescriptor(proto, 'src');
      if (!d || !d.get || !d.set) continue;
      Object.defineProperty(proto, 'src', {
        configurable: true, enumerable: d.enumerable,
        get() {
          const m = asSet.get(this);
          return m && this.getAttribute('src') === m.mapped ? m.url : d.get.call(this);
        },
        set(v) {
          const m = toLoopback(v);
          if (m) { prep(this, m); d.set.call(this, m.mapped); } else d.set.call(this, v);
        },
      });
    }
    Element.prototype.setAttribute = function setAttribute(name, value) {
      if (isMedia(this) && String(name).toLowerCase() === 'src') {
        const m = toLoopback(value);
        if (m) { prep(this, m); return setAttr.call(this, name, m.mapped); }
      }
      return setAttr.call(this, name, value);
    };
    // new Audio(url) sets its src natively, past both hooks above.
    const NativeAudio = window.Audio;
    const Audio = function Audio(src) {
      if (!new.target) throw new TypeError("Failed to construct 'Audio': Please use the 'new' operator");
      const a = new NativeAudio();
      if (src !== undefined) a.src = src;
      return a;
    };
    Audio.prototype = NativeAudio.prototype;
    window.Audio = Audio;
    // Markup: the parser and innerHTML set attributes directly. Media loading
    // starts from a task, after this microtask, so the rewrite lands first; a
    // <video> whose <source> children changed reloads only if it has nothing
    // loaded yet (never interrupting playback).
    const fix = (el, reload) => {
      if (!isMedia(el)) return;
      const m = toLoopback(el.getAttribute('src'));
      if (!m) return;
      prep(el, m);
      setAttr.call(el, 'src', m.mapped);
      const p = el instanceof HTMLSourceElement ? el.parentElement : null;
      if (p instanceof HTMLMediaElement && !p.hasAttribute('src') && p.readyState === 0) reload.add(p);
    };
    new MutationObserver((recs) => {
      const reload = new Set();
      for (const r of recs) {
        if (r.type === 'attributes') { fix(r.target, reload); continue; }
        for (const n of r.addedNodes) {
          if (n.nodeType !== 1) continue;
          fix(n, reload);
          if (n.querySelectorAll) for (const c of n.querySelectorAll('video,audio,source')) fix(c, reload);
        }
      }
      for (const p of reload) p.load();
    }).observe(document, { subtree: true, childList: true, attributes: true, attributeFilter: ['src'] });
  })();
})();
