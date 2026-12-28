// ci: any
// The setup.exe script that `tinyjs build --installer` writes: text from
// tinyjs.json can't break out of it, and it never deletes through a link.
//   bin/tjs run test/win-installer/check.js
// The setup itself is checked on Windows by run.ps1, next to this file.
import { dataIsOurs, fourPartVersion, nsisScript, nsisText, shortcutName } from '../../runtime/win-installer.js';

let failed = 0;
const is = (what, got, want) => {
  const ok = JSON.stringify(got) === JSON.stringify(want);
  if (!ok) failed++;
  console.log(`${ok ? 'PASS' : 'FAIL'} ${what}${ok ? '' : `\n  got  ${JSON.stringify(got)}\n  want ${JSON.stringify(want)}`}`);
};

is('text: dollars, quotes, newlines', nsisText('a $INSTDIR "b"\nc'), 'a $$INSTDIR $\\"b$\\"$\\r$\\nc');
is('text: other control characters', nsisText('a\tb\x07'), 'a b ');
is('shortcut name as the launcher makes it', ['My App', 'Tést & Co', '日本'].map(shortcutName), ['MyApp', 'TstCo', 'app']);
is('version numbers', ['1.2.3', '1.2.0-beta.1', '2', '1.x.3', '1.99999.0', undefined].map(fourPartVersion),
  ['1.2.3.0', '1.2.0.0', '2.0.0.0', '1.0.3.0', '1.0.0.0', '0.0.0.0']);
is('ids whose data folder is ours', ['com.example.app', 'app.tinyjs.my-app', 'Microsoft', 'a..b', '.a', 'a.', '..', null].map(dataIsOurs),
  [true, true, false, false, false, false, false, false]);

const base = {
  name: 'myapp', title: 'My "$TEMP" & App', id: 'com.example.myapp', version: '1.0.0', arch: 'x86_64',
  dist: '../../dist', out: 'myapp-1.0.0-setup.exe', webview2: 'webview2-setup.exe',
};
const s = nsisScript(base);
is('title is escaped everywhere', /[^$]\$TEMP/.test(s.replace(/SetOutPath "\$TEMP"/, '')), false);
is('no title quote ends a string', s.includes('My "$$'), false);
is('no template holes', /undefined|\[object|\$\{(?!EXE|UNINSTALL_KEY|UN\}|NSD_|WM_|If|Else|EndIf|AndIf|OrIf|Do|Loop|Exit|FileExists|Errors|AtLeast|Is|Running|Get|Dir|DirState)/.test(s), false);
is('RMDir /r is never used', /RMDir \/r/.test(s.replace(/^\s*;.*$/gm, '')), false);
is('installs per user', /RequestExecutionLevel user/.test(s) && !/HKLM|PROGRAMFILES/i.test(s), true);
is('data box only for an id of our own', [s, nsisScript({ ...base, id: 'Microsoft' })].map((x) => x.includes('RemoveTree') && x.includes('$APPDATA\\')), [true, false]);
is('a portable data folder survives', nsisScript({ ...base, portable: 'my data/x' }).includes('$R1 != "my data"'), true);
is('arm64 checks for an Arm PC', [s, nsisScript({ ...base, arch: 'arm64' })].map((x) => x.includes('IsNativeARM64')), [false, true]);
// NSIS pairs these by line; a missing one only shows up on Windows.
const n = (re) => (s.match(re) ?? []).length;
is('every If has its EndIf', n(/^\s*\$\{If(Not)?\}/gm), n(/^\s*\$\{EndIf\}/gm));
is('every Function and Section ends', [n(/^Function /gm), n(/^Section/gm) - n(/^SectionEnd/gm)], [n(/^FunctionEnd/gm), n(/^SectionEnd/gm)]);

console.log(failed ? `${failed} failed` : 'all passed');
tjs.exit(failed ? 1 : 0);
