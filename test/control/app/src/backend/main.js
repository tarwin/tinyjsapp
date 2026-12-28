let app;
export const api = {
  notes: async () => (await app.store.get('notes')) ?? [],
  add: async ({ text }) => {
    if (!text) throw new Error('a note needs text');
    const list = [...await api.notes(), { text, at: new Date(0) }];
    await app.store.set('notes', list);
    return list.length;
  },
  ask: async ({ what }) => (what === 'file' ? app.dialog.openFile() : app.dialog.confirm('Sure?')),
  boom: () => { throw new Error('boom'); },
};
export function init(a) {
  app = a;
  console.log('hello from init', { n: 1 });
  app.menu.set([{ title: 'File', items: [{ id: 'save', label: 'Save' }] }]);
}
export const onMenu = (id, a) => a.push('happened', 'menu ' + id);
export const onTray = (id, a) => a.push('happened', 'tray ' + id);
export const onHotkey = (id, a) => a.push('happened', 'hotkey ' + id);
export const onOpenUrl = (url, a) => a.push('happened', 'url ' + url);
export const onOpenFiles = (paths, a) => a.push('happened', 'files ' + paths.join('|'));
