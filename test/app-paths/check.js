// app.paths() on Windows hands out backslashes only (#132). Headless, any OS:
//   bin/tjs run test/app-paths/check.js
// ci: any
const { backslashPaths } = await import('../../runtime/bridge.js');
let fail = 0;
const check = (name, got, want) => {
  const ok = JSON.stringify(got) === JSON.stringify(want);
  if (!ok) fail++;
  console.log(ok ? 'ok  ' : 'FAIL', name, ok ? '' : JSON.stringify(got));
};
check('mixed', backslashPaths({ data: 'C:\\Users\\User\\AppData\\Local/com.myapp/Cache' }),
      { data: 'C:\\Users\\User\\AppData\\Local\\com.myapp\\Cache' });
check('all forward (portable)', backslashPaths({ data: 'E:/My App/data' }), { data: 'E:\\My App\\data' });
check('already right, and a share', backslashPaths({ home: 'C:\\Users\\User', data: '\\\\srv\\share/app' }),
      { home: 'C:\\Users\\User', data: '\\\\srv\\share\\app' });
check('null stays null', backslashPaths({ resources: null }), { resources: null });
console.log(fail ? `${fail} FAILED` : 'all passed');
tjs.exit(fail ? 1 : 0);
