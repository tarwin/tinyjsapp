// Stands in for a built app's generated entry; check.js runs it. Args: dir, hook|auto, case.
import { startLog } from '../../../runtime/log.js';
const [dir, mode, what] = tjs.args.slice(-3);
await startLog({ file: 'app.log', id: 'x', title: 'Log Test', version: '1.2.3',
  tinyjsVersion: 'dev', portable: false, dir, ...(mode === 'hook' ? { hook: true } : {}) });
if (what === 'load') {
  await import('./broken.js');
}
console.log('out é', { a: 1 });
console.error('err line');
if (what === 'timer') setTimeout(() => { throw new Error('timer boom'); }, 20);
if (what === 'reject') Promise.reject(new Error('reject boom'));
if (what === 'child') await tjs.spawn([tjs.exePath, 'eval', 'console.log("from child")']).wait();
if (what === 'plain' || what === 'child') tjs.exit(0);
