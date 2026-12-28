const pic = document.getElementById('pic');
await pic.decode().catch(() => {});
const lazy = await import('./lazy-page.js').then((m) => m.default, String);
await tiny.api.call('first', {
  href: location.href, pic: pic.naturalWidth > 0, lazy,
  css: getComputedStyle(document.querySelector('h1')).color === 'rgb(1, 2, 3)',
});
