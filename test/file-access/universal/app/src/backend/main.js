// See test/file-access/README.md ("Universal access").
// Prints `file-universal: <who> <check> ok|err …` lines to the dev console.
const out = (msg) => console.log(`file-universal: ${msg}`);
const seen = {};

export const api = {
  report({ who, res }) {
    seen[who] = res;
    for (const [k, v] of Object.entries(res)) out(`${who} ${k} ${v}`);
    if (seen.main && seen.kid) out('done');
    return true;
  },
};

export function init(app) {
  setTimeout(() => app.win.open('kid', { page: 'kid.html', title: 'kid', size: '300x200' }), 800);
}
