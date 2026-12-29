// Tool worker. The runner page starts one per tool and keeps it between jobs,
// so the tool's code stays loaded and compiled. Terminating the worker is how
// a job is cancelled or stopped at its time limit.
//
// Page -> worker:  {t: 'init', base, tool, files}
//                  {t: 'run', id, job, entries, roots}
// Worker -> page:  {t: 'inited', info} | {t: 'progress', id, phase, n}
//                  {t: 'result', id, result, outputs, report, timing}
//                  {t: 'failed', id, message}
'use strict';

let adapter = null;
self.LaneTools = { register(def) { adapter = def; } };

function now() { return performance.now(); }

// The tool's own files come from the job (message.files: relative path ->
// bytes). Scripts among them run through blob: URLs, which the page's
// policy allows for scripts; nothing is fetched from anywhere else.
async function init(message) {
  importScripts(message.base + 'lane/vfs.js', message.base + 'lane/sha256.js',
    message.base + 'adapters/' + message.tool + '.js');
  if (!adapter || adapter.name !== message.tool) throw new Error('adapter did not register: ' + message.tool);
  const files = message.files || {};
  const file = (path) => {
    if (!files[path]) throw new Error('tool file missing: ' + path);
    return files[path];
  };
  const script = (path) => {
    const url = URL.createObjectURL(new Blob([file(path)], { type: 'text/javascript' }));
    try { importScripts(url); } finally { URL.revokeObjectURL(url); }
  };
  return adapter.init({ file, script });
}

async function run(message) {
  const t0 = now();
  const vfs = new LaneVFS({ cwd: message.job.cwd });
  for (const r of message.roots) vfs.addRoot(r);
  for (const e of message.entries) {
    if (e.d) vfs.mkdirp(e.p);
    else if (e.l !== undefined) vfs.addLink(e.p, e.l);
    else vfs.addFile(e.p, e.bytes || null, e.s, e.m);
  }
  const t1 = now();
  const io = { progress(phase, n) { self.postMessage({ t: 'progress', id: message.id, phase, n }); } };
  const result = await adapter.run(message.job, vfs, io);
  const t2 = now();
  const outputs = [];
  const transfer = new Set();
  for (const [p, bytes] of vfs.written) {
    outputs.push({ p, bytes });
    transfer.add(bytes.buffer);
  }
  self.postMessage({
    t: 'result', id: message.id, result, outputs, removed: Array.from(vfs.removed),
    report: vfs.report(), timing: { vfs_ms: t1 - t0, run_ms: t2 - t1 },
  }, Array.from(transfer));
}

self.onmessage = async (event) => {
  const message = event.data;
  try {
    if (message.t === 'init') self.postMessage({ t: 'inited', info: await init(message) });
    else if (message.t === 'run') await run(message);
  } catch (e) {
    self.postMessage({ t: 'failed', id: message.id, message: String(e && e.stack || e) });
  }
};
