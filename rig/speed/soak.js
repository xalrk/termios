// Much that V8 compiles late, in nested scopes, with its memory reused: the
// same answer is due each time and on every machine.
'use strict';
const crypto = require('crypto'), vm = require('vm'), m = require('module'), fs = require('fs'), path = require('path');
const sum = crypto.createHash('sha256');
let seed = 12345;
const rnd = n => (seed = (seed * 1103515245 + 12345) & 0x7fffffff) % n;
function source(depth, id) {
  const names = Array.from({length: 2 + rnd(5)}, (_, i) => `v${id}_${depth}_${i}`);
  let s = names.map((n, i) => `${['let', 'const', 'var'][i % 3]} ${n} = ${rnd(1000)};`).join('\n');
  if (depth < 4) s += `\nconst f${depth} = (a, {b = a * 2, ...rest} = {}, ...more) => { ${source(depth + 1, id)} };
    class C${depth} extends Array { #p = f${depth}(${rnd(9)}); get p() { return this.#p; } static { this.q = ${rnd(99)}; } }
    for (let i = 0, j = ${rnd(5)}; i < 3; i++) { const g = () => i + j; try { if (i === 1) throw g; } catch (e) { var t${depth} = e(); } }`;
  return s + `\nreturn [${names.join('+')}${depth < 4 ? `, new C${depth}().p, C${depth}.q, t${depth}` : ''}].join();`;
}
for (let i = 0; i < 60; i++) {
  sum.update(String(new Function(source(0, i))()));
  if (i % 10 === 0) sum.update(JSON.stringify(vm.runInNewContext(`(() => { ${source(3, i)} })()`)));
}
for (const name of m.builtinModules) { if (!/^(node:|_|sys$|punycode|wasi|trace|inspector|repl)/.test(name)) sum.update(name + Object.keys(require(name)).length); }
let kept = [];
for (let i = 0; i < 12000; i++) { kept.push({i, s: 'x' + i, a: [i, i + 1]}); if (kept.length > 4000) kept = kept.filter(o => o.i % 3); }
sum.update(String(kept.reduce((a, o) => (a * 31 + o.a[1] + o.s.length) | 0, 7)));
const text = Array.from({length: 1500}, (_, i) => `key${i % 97}=${i};`).join('');
sum.update(text.replace(/key(\d+)=(\d+);/g, (_, a, b) => `${b}:${a},`));
sum.update(JSON.stringify(JSON.parse(JSON.stringify(kept.slice(0, 1000)))));
(async () => {
  async function* gen(n) { for (let i = 0; i < n; i++) { await null; yield i; } }
  let t = 0; for await (const x of gen(1000)) t += x;
  sum.update(String(t));
  const {Worker} = require('worker_threads');
  const w = await Promise.all([1, 2, 3].map(k => new Promise((ok, no) => {
    const w = new Worker(`const {parentPort, workerData} = require('worker_threads'); let a = 0; for (let i = 0; i < 8000; i++) a = (a * 33 + i * workerData) | 0; parentPort.postMessage(a);`, {eval: true, workerData: k});
    w.on('message', ok); w.on('error', no); })));
  sum.update(w.join());
  console.log(sum.digest('hex'));
})();
