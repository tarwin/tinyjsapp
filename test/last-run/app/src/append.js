export async function appendFile(path, text) {
  const f = await tjs.open(path, 'a');
  try { await f.write(new TextEncoder().encode(text)); } finally { await f.close(); }
}
