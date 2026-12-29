// node's fetch() against servers on 127.0.0.1: answers of every kind, and
// answers that two readers could take in two ways, which it must refuse. The
// second kind is sent whole and byte by byte.
import {writeFileSync, mkdtempSync, rmSync} from 'node:fs';
import http from 'node:http';
import net from 'node:net';
import {tmpdir} from 'node:os';
import {join} from 'node:path';
import {pathToFileURL} from 'node:url';
import zlib from 'node:zlib';

// The phone's own parser refuses more than node's, see /lib/wasm-polyfill.js.
const ours = typeof WebAssembly === 'object' && !String(WebAssembly.compile).includes('[native code]');
let passed = 0, failed = 0;
async function check(name, want, work) {
  let got, timer;
  try {
    got = await Promise.race([work(), new Promise((_, no) => { timer = setTimeout(no, 60000, new Error('no answer in 60 s')); })]);
  } catch (error) {
    got = 'refused';
    if (want !== got) console.log(error, error.cause);
    if (error.message.startsWith('no answer')) got = error.message;
  }
  clearTimeout(timer);
  if (got === want) passed++;
  else { failed++; console.log(`FAIL ${name}: ${JSON.stringify(got)} instead of ${JSON.stringify(want)}`); }
}
const listen = server => new Promise(done => server.listen(0, '127.0.0.1', () => done(`http://127.0.0.1:${server.address().port}`)));
process.on('uncaughtException', error => { failed++; console.log('FAIL uncaught', error); });

const server = http.createServer((q, r) => {
  switch (q.url) {
    case '/json': return r.end('{"a":1}');
    case '/chunked': for (let i = 0; i < 50; i++) r.write(Buffer.alloc(100000, i)); return r.end();
    case '/length': r.writeHead(200, {'content-length': 3000000}); return r.end(Buffer.alloc(3000000, 7));
    case '/gzip': r.writeHead(200, {'content-encoding': 'gzip'}); return r.end(zlib.gzipSync('zipped'));
    case '/redirect': r.writeHead(302, {location: '/json'}); return r.end();
    case '/cookies': r.setHeader('set-cookie', ['a=1', 'b=2']); return r.end();
    case '/slow': return void setTimeout(() => r.end(), 20000).unref();
    case '/204': r.writeHead(204); return r.end();
    case '/304': r.writeHead(304); return r.end();
    case '/events': {
      let n = 0;
      const timer = setInterval(() => { r.write(`data: ${n}\n\n`); if (++n === 3) { clearInterval(timer); r.end(); } }, 100);
      return;
    }
    case '/echo': {
      const body = [];
      q.on('data', piece => body.push(piece));
      q.on('end', () => r.end(`${q.method} ${(q.headers['content-type'] || '-').split(';')[0]} ${q.headers['x-a'] || '-'} ${Buffer.concat(body).length}`));
      return;
    }
    default: r.end(q.url);
  }
});
const base = await listen(server);
const get = (path, options) => fetch(base + path, options);
const text = async (path, options) => (await get(path, options)).text();
const post = (body, more) => text('/echo', {method: 'POST', body, ...more});

await check('json', 1, async () => (await (await get('/json')).json()).a);
await check('chunked, 5 MB', 5000000, async () => (await (await get('/chunked')).arrayBuffer()).byteLength);
await check('with a length, 3 MB', 3000000, async () => (await (await get('/length')).arrayBuffer()).byteLength);
await check('gzip', 'zipped', () => text('/gzip'));
await check('redirect', 'true {"a":1}', async () => { const r = await get('/redirect'); return `${r.redirected} ${await r.text()}`; });
await check('redirect not followed', 302, async () => (await get('/redirect', {redirect: 'manual'})).status);
await check('a Response', true, async () => await get('/json') instanceof Response);
await check('cookies', 'a=1,b=2', async () => (await get('/cookies')).headers.getSetCookie().join());
await check('headers in a loop', true, async () => [...(await get('/json')).headers].length > 0);
await check('Headers', 'GET - v 0', () => text('/echo', {headers: new Headers({'x-a': 'v'})}));
await check('Request', 'POST text/plain - 3', async () => (await fetch(new Request(`${base}/echo`, {method: 'POST', body: 'abc'}))).text());
await check('POST json', 'POST application/json 1 7', () => post('{"q":1}', {headers: {'content-type': 'application/json', 'x-a': '1'}}));
await check('POST parameters', 'POST application/x-www-form-urlencoded - 3', () => post(new URLSearchParams({a: '1'})));
await check('POST form', 'POST multipart/form-data', async () => {
  const form = new FormData();
  form.append('a', '1');
  return (await post(form)).split(' ').slice(0, 2).join(' ');
});
await check('POST bytes', 'POST - - 1000', () => post(new Uint8Array(1000)));
await check('POST stream', 'POST - - 2000', () => post(new Blob(['x'.repeat(2000)]).stream(), {duplex: 'half'}));
await check('body as a stream', 27, async () => { let n = 0; for await (const piece of (await get('/events')).body) n += piece.length; return n; });
await check('abort', 'refused', async () => (await get('/slow', {signal: AbortSignal.timeout(200)})).status);
await check('blob', 7, async () => (await (await get('/json')).blob()).size);
await check('204', 204, async () => (await get('/204')).status);
await check('304', 304, async () => (await get('/304')).status);
await check('HEAD', '3000000', async () => (await get('/length', {method: 'HEAD'})).headers.get('content-length'));
await check('nobody listens', 'refused', () => fetch('http://127.0.0.1:1'));
await check('data: address', 'hello', async () => (await fetch('data:text/plain,hello')).text());
await check('40 at once', 40, async () => (await Promise.all(Array.from({length: 40}, (_, i) => text(`/p${i}`)))).filter((t, i) => t === `/p${i}`).length);
await check('100 one after another', 100, async () => { let n = 0; for (let i = 0; i < 100; i++) n += await text(`/s${i}`) === `/s${i}`; return n; });

// Answers as bytes: name, answer, what fetch() makes of it, and whether only
// the phone's parser does.
const H = 'HTTP/1.1 200 OK\r\n', C = `${H}Transfer-Encoding: chunked\r\n\r\n`, no = 'refused';
const answers = [
  ['a length', `${H}Content-Length: 5\r\n\r\nhello`, 'hello'],
  ['until the end', `${H}Connection: close\r\n\r\nhello`, 'hello'],
  ['chunks', `${C}5\r\nhello\r\nA;x="y"\r\n0123456789\r\n0\r\n\r\n`, 'hello0123456789'],
  ['a trailer', `${C}5\r\nhello\r\n0\r\nX-Sum: 1\r\n\r\n`, 'hello'],
  ['no reason', 'HTTP/1.1 200\r\nContent-Length: 1\r\n\r\na', 'a'],
  ['no value', `${H}X-A:\r\nContent-Length:  1 \r\n\r\na`, 'a'],
  ['early hints first', `HTTP/1.1 103 Early Hints\r\nLink: x\r\n\r\n${H}Content-Length: 1\r\n\r\na`, 'a'],
  ['HTTP/1.0', 'HTTP/1.0 200 OK\r\n\r\nold', 'old'],
  ['two lengths', `${H}Content-Length: 5\r\nContent-Length: 2\r\n\r\nhello`, no],
  ['one length twice', `${H}Content-Length: 5\r\nContent-Length: 5\r\n\r\nhello`, no],
  ['two lengths in one line', `${H}Content-Length: 5, 5\r\n\r\nhello`, no],
  ['a length with a sign', `${H}Content-Length: +5\r\n\r\nhello`, no],
  ['a huge length', `${H}Content-Length: 99999999999999999999999\r\n\r\nhello`, no],
  ['length, then chunks', `${H}Content-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n`, no],
  ['chunks, then length', `${H}Transfer-Encoding: chunked\r\nContent-Length: 5\r\n\r\n0\r\n\r\n`, no],
  ['chunks twice', `${H}Transfer-Encoding: chunked, chunked\r\n\r\n0\r\n\r\n`, no, true],
  ['chunks not last', `${H}Transfer-Encoding: chunked, gzip\r\n\r\n0\r\n\r\n`, no, true],
  ['chunk size x', `${C}x\r\nhello\r\n0\r\n\r\n`, no],
  ['chunk size 0x5', `${C}0x5\r\nhello\r\n0\r\n\r\n`, no],
  ['chunk size -5', `${C}-5\r\nhello\r\n0\r\n\r\n`, no],
  ['chunk size with a space', `${C}5 \r\nhello\r\n0\r\n\r\n`, no, true],
  ['no chunk size', `${C}\r\nhello\r\n0\r\n\r\n`, no],
  ['a huge chunk size', `${C}fffffffffffffffff\r\nhello\r\n0\r\n\r\n`, no],
  ['a chunk that is longer', `${C}4\r\nhello\r\n0\r\n\r\n`, no],
  ['a line without CR', `${H}Content-Length: 5\n\r\nhello`, no],
  ['a status line without CR', 'HTTP/1.1 200 OK\nContent-Length: 5\r\n\r\nhello', no, true],
  ['an empty line without CR', `${H}Content-Length: 5\r\n\nhello`, no, true],
  ['a chunk size without CR', `${C}5\nhello\r\n0\r\n\r\n`, no],
  ['a chunk without CR', `${C}5\r\nhello\n0\r\n\r\n`, no],
  ['CR in a value', `${H}X-A: a\rb\r\nContent-Length: 5\r\n\r\nhello`, no],
  ['NUL in a value', `${H}X-A: a\0b\r\nContent-Length: 5\r\n\r\nhello`, no],
  ['a control character in a value', `${H}X-A: a\x01b\r\nContent-Length: 5\r\n\r\nhello`, no],
  ['a control character in a name', `${H}X\x01A: b\r\nContent-Length: 5\r\n\r\nhello`, no],
  ['a space in a name', `${H}X A: b\r\nContent-Length: 5\r\n\r\nhello`, no, true],
  ['a space before the colon', `${H}Content-Length : 5\r\n\r\nhello`, no, true],
  ['a header without a name', `${H}: b\r\nContent-Length: 5\r\n\r\nhello`, no, true],
  ['a line without a colon', `${H}hello\r\nContent-Length: 5\r\n\r\nhello`, no],
  ['a folded header', `${H}X-A: a\r\n b\r\nContent-Length: 5\r\n\r\nhello`, no, true],
  ['headers of 50 KB', `${H}${'X-A: 0123456789\r\n'.repeat(3000)}Content-Length: 5\r\n\r\nhello`, no],
  ['a name of 300 KB', `${H}${'A'.repeat(300000)}`, no],
  ['a status line of 300 KB', `HTTP/1.1 200 ${'A'.repeat(300000)}`, no, true],
  ['not HTTP', 'hello\r\n\r\n', no],
  ['cut off in the body', `${H}Content-Length: 5\r\n\r\nhel`, no],
  ['cut off in a chunk', `${C}5\r\nhel`, no],
  ['cut off before the last chunk', `${C}5\r\nhello\r\n`, no],
  ['cut off in the headers', `${H}Content-Le`, no],
];
let answer, bytewise;
const raw = net.createServer(socket => {
  socket.on('error', () => {});
  socket.setNoDelay(true);
  socket.once('data', async () => {
    const bytes = Buffer.from(answer, 'latin1');
    if (!bytewise) return socket.end(bytes);
    for (let i = 0; i < bytes.length && !socket.destroyed; i++) {
      socket.write(bytes.subarray(i, i + 1));
      await new Promise(setImmediate);
    }
    socket.end();
  });
});
const rawBase = await listen(raw);
for (const [name, bytes, want, oursOnly] of answers) {
  if (oursOnly && !ours) continue;
  answer = bytes;
  for (bytewise of bytes.length < 1000 ? [false, true] : [false])
    await check(name + (bytewise ? ', byte by byte' : ''), want, async () => (await fetch(rawBase)).text());
}

// What else a WebAssembly that is not one must leave working.
const dir = mkdtempSync(join(tmpdir(), 'fetch-'));
writeFileSync(join(dir, 'a.cjs'), 'exports.named = 1;');
await check('a CommonJS file by its names', 1, async () => (await import(pathToFileURL(join(dir, 'a.cjs')))).named);
rmSync(dir, {recursive: true});
if (ours) {
  const empty = Uint8Array.of(0, 97, 115, 109, 1, 0, 0, 0);
  await check('another module loads', 'object', async () => typeof (await WebAssembly.instantiate(empty)).instance.exports);
  await check('and refuses to work', no, async () => (await WebAssembly.instantiate(empty)).instance.exports.run());
  await check('or to load at once', no, async () => new WebAssembly.Module(empty));
}

console.log(`node ${process.version}, ${ours ? "the phone's parser" : "node's parser"}: ${passed} passed, ${failed} failed`);
process.exit(failed ? 1 : 0);
