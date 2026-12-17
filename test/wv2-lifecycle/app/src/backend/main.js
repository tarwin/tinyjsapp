// WebView2 lifecycle rig (#129). See ../../../README.md.
// Every line it prints starts `RIG <ms since start>`; a driver greps them.
const t0 = Date.now();
const log = (...a) => console.log('RIG', Date.now() - t0, ...a);
let app_ = null;

export const api = {
  vis({ win, state }) { log('VIS', win, state); return true; },
  note(msg) { log('NOTE', msg); return true; },
  doQuit() { log('QUIT app.quit()'); setTimeout(() => app_.quit(), 50); return true; },
  openTwo(show) {
    if (typeof show !== 'boolean') show = true;
    app_.win.open('two', { page: 'two.html', title: 'rig two', size: '420x320', show });
    return true;
  },
  hide(id) { (id === 'main' ? app_.win : app_.window(id)).hide({ app: false }); return true; },
  show(id) { (id === 'main' ? app_.win : app_.window(id)).show(); return true; },
  minimize(id) { (id === 'main' ? app_.win : app_.window(id)).minimize(); return true; },
  restore(id) { (id === 'main' ? app_.win : app_.window(id)).restore(); return true; },
  hideOnClose(on) { app_.win.setHideOnClose(on); return true; },
  presence(mode) { app_.presence(mode); return true; },
  tray() {
    app_.tray.set({ icon: 'emoji:🧪', tooltip: 'rig', menu: [
      { id: 'show', label: 'Show main' }, { id: 'quit', label: 'Quit' }] });
    return true;
  },
  reload() { log('RELOAD'); app_.reload(); return true; },
  windows() { return app_.windows(); },
};

// docs/docs/backend.md#crash, as written there
let reloads = 0;
export function onNavigate(info, app) {
  log('NAV', info.window, info.kind, info.url || '');
  if (info.kind === 'finish') reloads = 0;
  if (info.kind === 'crash' && info.window === 'main' && reloads++ < 3) {
    log('RELOAD after crash');
    app.reload();
  }
}

export function onWindowState(info) { log('WSTATE', JSON.stringify(info)); }
export function onWindowClosed(id) { log('CLOSED', id); }
export function onQuit() { log('ONQUIT'); }

export function onTray(id) {
  log('TRAY', id);
  if (id === 'show') app_.win.show();
  if (id === 'quit') app_.quit();
}

export function init(app) {
  app_ = app;
  log('INIT');
  if (tjs.env.RIG_AGENT) {
    // "mainWindow": false build: a tray and one named window
    api.tray();
    setTimeout(() => api.openTwo(), 300);
  }
}
