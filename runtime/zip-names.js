// Plain file names for a Windows update zip. tar.exe packs it, and unpacks it in
// every app already installed, but it only knows the PC's own code page: a name
// outside that (日本.html on an English PC) crashes it (bsdtar 3.8.9, packing) or
// fails the update (unpacking). So `tinyjs publish` gives those files other names
// in the zip, with a list of the real ones, and the app puts them back when it
// first starts, before any of its code runs (loaderSource in cli.js).
export const NAMES_FILE = 'app-files/.names.json';

const entries = async (dir) => {
  const out = [];
  try { for await (const e of await tjs.readDir(dir)) out.push(e); } catch {}
  return out;
};

/** Renames what isn't plain ASCII in root's `dirs`. Returns how many. */
export async function plainNames(root, dirs) {
  const list = [];
  async function walk(dir) {
    for (const e of await entries(root + '/' + dir)) {
      let at = dir + '/' + e.name;
      if (/[^\x20-\x7e]/.test(e.name)) {
        at = dir + '/~' + (list.length + 1);
        await tjs.rename(root + '/' + dir + '/' + e.name, root + '/' + at);
        list.push([at, e.name]);
      }
      if (e.isDirectory) await walk(at);
    }
  }
  for (const d of dirs) await walk(d);
  if (list.length) await tjs.writeFile(root + '/' + NAMES_FILE, new TextEncoder().encode(JSON.stringify(list)));
  return list.length;
}

/** Puts them back. Stopped halfway, it carries on the next time. */
export async function realNames(root) {
  const there = (p) => tjs.lstat(p).then(() => true, () => false);
  const list = JSON.parse(new TextDecoder().decode(await tjs.readFile(root + '/' + NAMES_FILE)));
  for (const [at, name] of list.reverse()) {   // a folder's files before the folder
    const from = root + '/' + at, to = from.replace(/[^/]*$/, '') + name;
    if (!(await there(from))) continue;
    if (await there(to)) await tjs.remove(to, { recursive: true });
    await tjs.rename(from, to);
  }
  await tjs.remove(root + '/' + NAMES_FILE);
}
