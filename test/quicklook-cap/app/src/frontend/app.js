// Quick Look size cap (#127): open the panel with maxWidth/maxHeight, then
// check by hand that arrow keys and full screen behave. See ../../../README.md.
const $ = (id) => document.getElementById(id);
const log = (s) => { $('log').textContent = s + '\n' + $('log').textContent; };

// Files of different shapes that every Mac has: wide wallpapers plus a tall
// and a small one, so moving between them makes Quick Look ask for new sizes.
let files = [
  '/System/Library/Desktop Pictures/iMac Blue.heic',
  '/System/Library/Desktop Pictures/iMac Green.heic',
  '/System/Library/CoreServices/CoreTypes.bundle/Contents/Resources/GenericDocumentIcon.icns',
  '/etc/hosts',
];
const showFiles = () => { $('files').textContent = files.join('\n'); };
showFiles();

const num = (el) => (el.value.trim() === '' ? undefined : Number(el.value));
const opts = () => {
  const o = {};
  const w = num($('mw')), h = num($('mh'));
  if (w !== undefined) o.maxWidth = w;
  if (h !== undefined) o.maxHeight = h;
  return o;
};

for (const b of document.querySelectorAll('[data-cap]')) {
  b.onclick = () => {
    const [w, h] = b.dataset.cap.split(',');
    $('mw').value = w; $('mh').value = h;
    open();
  };
}

async function open() {
  const o = opts();
  try {
    await tiny.macos.quickLook(files, o);
    log(`opened ${files.length} file(s) with ${JSON.stringify(o)}`);
  } catch (e) {
    log('rejected: ' + e);
  }
}

$('open').onclick = open;
$('close').onclick = async () => { await tiny.macos.quickLook(); log('closed'); };
$('pick').onclick = async () => {
  const picked = await tiny.dialog.openFiles();
  if (picked?.length) { files = picked; showFiles(); }
};

if (!tiny.system.isMacOS()) log('Quick Look is macOS-only — this page does nothing here.');
