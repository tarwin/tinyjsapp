// Shared by index.html (main) and two.html (named window 'two').
// Reports visibilitychange to the backend; keeps a busy rAF loop (CPU check);
// window.rig exposes counters and audio for a CDP driver.
const WIN = document.documentElement.dataset.win;
const rig = (window.rig = { win: WIN, frames: 0, vis: [], audio: null, sampler: null });

function report(state) {
  rig.vis.push([Date.now(), state]);
  const el = document.getElementById('vis');
  if (el) el.textContent = state + ' (' + rig.vis.length + ' changes)';
  const tryCall = () => (window.tiny ? tiny.api.call('vis', { win: WIN, state }) : setTimeout(tryCall, 100));
  tryCall();
}
document.addEventListener('visibilitychange', () => report(document.visibilityState));
report('load:' + document.visibilityState);

// busy rAF: a few ms of math per frame so the renderer shows real CPU
const cv = document.getElementById('cv');
const ctx = cv.getContext('2d');
function frame(t) {
  rig.frames++;
  let x = 0;
  for (let i = 0; i < 200000; i++) x += Math.sin(i + t);
  ctx.fillStyle = `hsl(${(t / 10) % 360} 70% 50%)`;
  ctx.fillRect(0, 0, cv.width, cv.height);
  ctx.fillStyle = '#fff';
  ctx.fillText(rig.frames + ' ' + x.toFixed(2), 10, 20);
  requestAnimationFrame(frame);
}
requestAnimationFrame(frame);

// a 1s 440 Hz sine as a WAV, for <audio loop> and the sampler
function sineWav(sec = 1, hz = 440, rate = 44100) {
  const n = sec * rate, buf = new ArrayBuffer(44 + n * 2), v = new DataView(buf);
  const w = (o, s) => [...s].forEach((c, i) => v.setUint8(o + i, c.charCodeAt(0)));
  w(0, 'RIFF'); v.setUint32(4, 36 + n * 2, true); w(8, 'WAVEfmt ');
  v.setUint32(16, 16, true); v.setUint16(20, 1, true); v.setUint16(22, 1, true);
  v.setUint32(24, rate, true); v.setUint32(28, rate * 2, true);
  v.setUint16(32, 2, true); v.setUint16(34, 16, true); w(36, 'data'); v.setUint32(40, n * 2, true);
  for (let i = 0; i < n; i++) v.setInt16(44 + i * 2, Math.sin(2 * Math.PI * hz * i / rate) * 3000, true);
  return buf;
}
rig.startAudio = async () => {
  const a = new Audio(URL.createObjectURL(new Blob([sineWav()], { type: 'audio/wav' })));
  a.loop = true; a.volume = 0.15;
  await a.play();
  rig.audio = a;
  await tiny.audio.sampler.load('sine', sineWav(1, 660));
  rig.sampler = await tiny.audio.sampler.play('sine', { loop: true, vol: 0.15 });
  return true;
};
rig.stopAudio = () => {
  rig.audio && rig.audio.pause();
  rig.sampler && rig.sampler.stop();
  return true;
};
// what the driver reads to see audio still moving
rig.audioState = () => ({
  el: rig.audio && { paused: rig.audio.paused, t: rig.audio.currentTime },
  sampler: !!rig.sampler,
});
