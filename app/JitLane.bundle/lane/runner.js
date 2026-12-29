// Runner page logic: receives jobs from the host, keeps a content-addressed
// file cache, runs tools in workers and returns results. The message protocol
// is described in docs/JIT_LANE.md; in short:
//
// host -> page                         page -> host
//   {t:'hello'}                          {t:'ready', protocol, tools, cache, engine}
//   {t:'begin', id, tool, args, cwd,     {t:'need', id, h:[sha256...]}
//     env, options, files, roots}
//   {t:'data', id, blobs:[{h, b64|buf}]} {t:'progress', id, phase, n}
//   {t:'pack', id, url}                  {t:'out', id, files:[{p, h, n, b64|buf}]}
//   {t:'run', id}                        {t:'result', id, status, exit_code, ...}
//   {t:'cancel', id}                     {t:'error', id, code, message}
//   {t:'stats'} {t:'drop-cache'}
//
// Host adapters: window.termiosLane.post(message) delivers a message (an
// object or its JSON text). Replies go to the WKScriptMessageHandler named
// "termiosLane" when the page runs in WKWebView, to the parent window when it
// is framed, and otherwise wait in a queue that termiosLane.drain(ms) returns.
(function () {
  'use strict';

  const PROTOCOL = 1;
  const BASE = new URL('.', document.baseURI).href;
  const LIMITS = {
    files: 200000,             // entries in one job
    listed_bytes: 2 * 1024 * 1024 * 1024,    // sum of sizes of all entries, supplied or listed
    supplied_bytes: 512 << 20, // contents held for one job
    cache_bytes: 384 << 20,    // content cache kept between jobs
    output_bytes: 64 << 20,    // output files of one job
    stdout_bytes: 16 << 20,
    chunk_bytes: 4 << 20,      // largest out message
    timeout_ms: 600000,
  };
  // Tools the page has adapters for. Their own files (compiler, WebAssembly
  // module) arrive with each job, under options.tool_dir, like project files;
  // the page bundle holds only this runner code.
  const TOOLS = { tsc: true, esbuild: true };

  // --- Outbound ---

  const outbox = [];
  let wake = null;
  let parentPort = null;
  const webkit = window.webkit && window.webkit.messageHandlers && window.webkit.messageHandlers.termiosLane;

  function emit(message) {
    if (webkit) webkit.postMessage(message);
    else if (parentPort) parentPort.postMessage(message, '*');
    else {
      outbox.push(message);
      if (wake) { wake(); wake = null; }
    }
  }

  function drain(waitMs) {
    if (outbox.length || !(waitMs > 0)) return Promise.resolve(outbox.splice(0));
    return new Promise((resolve) => {
      const timer = setTimeout(() => { wake = null; resolve(outbox.splice(0)); }, waitMs);
      wake = () => { clearTimeout(timer); resolve(outbox.splice(0)); };
    });
  }

  // --- Content cache (sha256 -> bytes), least recently used dropped first ---

  const cache = new Map();
  let cacheBytes = 0;

  function cacheGet(h) {
    const bytes = cache.get(h);
    if (bytes) { cache.delete(h); cache.set(h, bytes); }
    return bytes;
  }

  function cachePut(h, bytes, pinned) {
    if (cache.has(h)) return;
    cache.set(h, bytes);
    cacheBytes += bytes.length;
    for (const [key, value] of cache) {
      if (cacheBytes <= LIMITS.cache_bytes) break;
      if (pinned && pinned.has(key)) continue;
      cache.delete(key);
      cacheBytes -= value.length;
    }
  }

  function fromBase64(text) {
    if (Uint8Array.fromBase64) return Uint8Array.fromBase64(text);
    const binary = atob(text);
    const bytes = new Uint8Array(binary.length);
    for (let i = 0; i < binary.length; i++) bytes[i] = binary.charCodeAt(i);
    return bytes;
  }

  function toBase64(bytes) {
    if (bytes.toBase64) return bytes.toBase64();
    let binary = '';
    for (let i = 0; i < bytes.length; i += 0x8000)
      binary += String.fromCharCode.apply(null, bytes.subarray(i, i + 0x8000));
    return btoa(binary);
  }

  // --- Workers ---

  const workers = new Map(); // tool -> {worker, ready, info, initMs, key}

  // files: relative path within the tool's directory -> bytes; key identifies
  // that set, so changed tool files start a new worker.
  function startWorker(tool, key, files) {
    // A worker made from a blob: URL inherits this document's
    // Content-Security-Policy, so the no-network rules hold for tool code
    // whatever headers the host sends with the scripts.
    const source = 'importScripts(' + JSON.stringify(BASE + 'lane/worker.js') + ');';
    const url = URL.createObjectURL(new Blob([source], { type: 'text/javascript' }));
    const worker = new Worker(url);
    URL.revokeObjectURL(url);
    const entry = { worker, info: null, initMs: 0, listeners: new Map(), key };
    const t0 = performance.now();
    entry.ready = new Promise((resolve, reject) => {
      worker.onmessage = (event) => {
        const m = event.data;
        if (m.t === 'inited') { entry.info = m.info; entry.initMs = performance.now() - t0; resolve(entry); return; }
        if (m.t === 'failed' && m.id === undefined) { reject(new Error(m.message)); return; }
        const listener = entry.listeners.get(m.id);
        if (listener) listener(m);
      };
      worker.onerror = (event) => reject(new Error(event.message || 'worker error'));
    });
    worker.postMessage({ t: 'init', base: BASE, tool, files });
    workers.set(tool, entry);
    return entry;
  }

  function stopWorker(tool) {
    const entry = workers.get(tool);
    if (entry) { entry.worker.terminate(); workers.delete(tool); }
  }

  // --- Jobs ---

  const jobs = new Map();

  function fail(id, code, message) {
    emit({ t: 'error', id, code, message: String(message) });
    const job = jobs.get(id);
    if (job && job.timer) clearTimeout(job.timer);
    jobs.delete(id);
  }

  function validPath(p) {
    return typeof p === 'string' && p[0] === '/' && p.length < 4096 && !p.includes('\0') &&
      !p.split('/').some((c) => c === '..' || c === '.') && !/\/\/|.\/$/.test(p);
  }

  function begin(m) {
    if (jobs.has(m.id)) return fail(m.id, 'duplicate-id', 'job id in use');
    if (!TOOLS[m.tool]) return fail(m.id, 'unknown-tool', 'no adapter for ' + m.tool);
    if (!Array.isArray(m.args) || !validPath(m.cwd) || !Array.isArray(m.files))
      return fail(m.id, 'bad-request', 'args, cwd and files are required');
    if (m.files.length > LIMITS.files) return fail(m.id, 'too-large', 'too many files');
    let listed = 0, supplied = 0;
    const need = new Set();
    const seen = new Set();
    for (const f of m.files) {
      if (!validPath(f.p) || seen.has(f.p)) return fail(m.id, 'bad-path', 'invalid or repeated path: ' + f.p);
      seen.add(f.p);
      listed += f.s || 0;
      if (f.h) {
        if (!/^[0-9a-f]{64}$/.test(f.h)) return fail(m.id, 'bad-hash', f.p);
        supplied += f.s || 0;
        if (!cache.has(f.h)) need.add(f.h);
      }
    }
    if (listed > LIMITS.listed_bytes || supplied > LIMITS.supplied_bytes)
      return fail(m.id, 'too-large', 'file set larger than the lane accepts');
    if (!validPath((m.options || {}).tool_dir || ''))
      return fail(m.id, 'bad-request', 'options.tool_dir must name the tool\'s directory');
    const options = m.options || {};
    const job = {
      m, need, pinned: new Set(m.files.filter((f) => f.h).map((f) => f.h)),
      runRequested: false, started: false, t0: performance.now(), dataMs: 0, received: 0,
    };
    jobs.set(m.id, job);
    emit({ t: 'need', id: m.id, h: Array.from(need) });
    if (options.run_when_complete) job.runRequested = true;
    maybeRun(job);
  }

  function accept(job, h, bytes) {
    if (!job.need.has(h)) return;
    if (job.m.options && job.m.options.verify === false ? false : laneSha256(bytes) !== h)
      throw Object.assign(new Error('content does not match its hash ' + h), { code: 'hash-mismatch' });
    job.need.delete(h);
    job.received += bytes.length;
    cachePut(h, bytes, job.pinned);
  }

  function data(m) {
    const job = jobs.get(m.id);
    if (!job) return fail(m.id, 'unknown-job', 'no such job');
    const t0 = performance.now();
    try {
      for (const b of m.blobs || []) {
        const bytes = b.buf ? new Uint8Array(b.buf) : fromBase64(b.b64);
        accept(job, b.h, bytes);
      }
    } catch (e) {
      return fail(m.id, e.code || 'bad-data', e.message);
    }
    job.dataMs += performance.now() - t0;
    maybeRun(job);
  }

  async function pack(m) {
    const job = jobs.get(m.id);
    if (!job) return fail(m.id, 'unknown-job', 'no such job');
    const t0 = performance.now();
    job.packs = (job.packs || 0) + 1;
    try {
      const url = new URL(m.url, BASE);
      if (url.origin !== location.origin) throw Object.assign(new Error('pack URL must be same-origin'), { code: 'bad-request' });
      const response = await fetch(url, { cache: 'no-store' });
      if (!response.ok) throw new Error('pack fetch: ' + response.status);
      const { blobs } = LanePack.decodePack(await response.arrayBuffer());
      for (const [h, bytes] of blobs) accept(job, h, bytes.slice());
    } catch (e) {
      return fail(m.id, e.code || 'bad-pack', e.message);
    } finally {
      job.packs--;
    }
    job.dataMs += performance.now() - t0;
    if (job.runRequested && !job.packs && job.need.size) emit({ t: 'need', id: m.id, h: Array.from(job.need) });
    maybeRun(job);
  }

  function maybeRun(job) {
    if (!job.runRequested || job.started) return;
    if (job.need.size) return;
    job.started = true;
    execute(job);
  }

  async function execute(job) {
    const m = job.m;
    const options = m.options || {};
    const timeout = Math.min(options.timeout_ms || LIMITS.timeout_ms, LIMITS.timeout_ms);
    const tStart = performance.now();
    job.timer = setTimeout(() => finish(job, { status: 'timeout' }), timeout);
    const prefix = options.tool_dir + '/';
    const toolFiles = {};
    const keyParts = [];
    for (const f of m.files) {
      if (f.h && f.p.startsWith(prefix)) {
        toolFiles[f.p.slice(prefix.length)] = cacheGet(f.h);
        keyParts.push(f.p.slice(prefix.length) + ':' + f.h);
      }
    }
    let version = null;
    try {
      version = JSON.parse(new TextDecoder().decode(toolFiles['package.json'])).version;
    } catch (e) {
      return fail(m.id, 'tool-missing', 'no package.json for ' + m.tool + ' under ' + options.tool_dir);
    }
    if (options.require_version) {
      const want = String(options.require_version);
      if (!(version === want || String(version).startsWith(want + '.')))
        return fail(m.id, 'version-mismatch', m.tool + ' in the lane is ' + version + ', the project wants ' + want);
    }
    job.version = version;
    const key = laneSha256(keyParts.sort().join('\n'));
    let entry = workers.get(m.tool);
    if (entry && entry.key !== key) { stopWorker(m.tool); entry = null; }
    const cold = !entry;
    if (!entry) entry = startWorker(m.tool, key, toolFiles);
    try {
      await entry.ready;
    } catch (e) {
      stopWorker(m.tool);
      return fail(m.id, 'tool-load-failed', e.message);
    }
    if (!jobs.has(m.id)) return;
    job.entry = entry;
    const tReady = performance.now();
    const entries = [];
    for (const f of m.files) {
      if (f.d) entries.push({ p: f.p, d: true });
      else if (f.l !== undefined) entries.push({ p: f.p, l: f.l });
      else entries.push({ p: f.p, s: f.s, m: f.m, bytes: f.h ? cacheGet(f.h) : null });
    }
    entry.listeners.set(m.id, (w) => {
      if (w.t === 'progress') emit({ t: 'progress', id: m.id, phase: w.phase, n: w.n });
      else if (w.t === 'failed') { entry.listeners.delete(m.id); stopWorker(m.tool); fail(m.id, 'tool-crashed', w.message); }
      else if (w.t === 'result') {
        entry.listeners.delete(m.id);
        finish(job, {
          status: 'ok', worker: w, timing: {
            data_ms: job.dataMs, tool_load_ms: cold ? entry.initMs : 0, wait_ms: tReady - tStart,
            vfs_ms: w.timing.vfs_ms, run_ms: w.timing.run_ms,
          },
        });
      }
    });
    entry.worker.postMessage({
      t: 'run', id: m.id, roots: m.roots || [m.cwd],
      job: { args: m.args, cwd: m.cwd, env: m.env || {}, options },
      entries,
    });
  }

  function finish(job, outcome) {
    const m = job.m;
    if (!jobs.has(m.id)) return;
    jobs.delete(m.id);
    clearTimeout(job.timer);
    const options = m.options || {};
    if (outcome.status !== 'ok') {
      // Timed out or cancelled: the worker may still be running; replace it.
      if (job.entry) stopWorker(m.tool);
      emit({ t: 'result', id: m.id, status: outcome.status, exit_code: null, tool: m.tool,
        timing: { total_ms: performance.now() - job.t0 } });
      return;
    }
    const w = outcome.worker;
    const r = w.result;
    let stdout = r.stdout || '', stderr = r.stderr || '';
    let truncated = false;
    if (stdout.length > LIMITS.stdout_bytes) { stdout = stdout.slice(0, LIMITS.stdout_bytes); truncated = true; }
    if (stderr.length > LIMITS.stdout_bytes) { stderr = stderr.slice(0, LIMITS.stdout_bytes); truncated = true; }
    const outputs = [];
    let total = 0;
    const useBuffers = options.binary === 'buffer' && parentPort;
    let batch = [], batchBytes = 0;
    for (const o of w.outputs) {
      total += o.bytes.length;
      if (total > LIMITS.output_bytes) return emit({ t: 'error', id: m.id, code: 'output-too-large', message: 'outputs exceed the limit' });
      const h = laneSha256(o.bytes);
      outputs.push({ p: o.p, h, n: o.bytes.length });
      batch.push(useBuffers ? { p: o.p, h, n: o.bytes.length, buf: o.bytes.buffer } : { p: o.p, h, n: o.bytes.length, b64: toBase64(o.bytes) });
      batchBytes += o.bytes.length;
      if (batchBytes >= LIMITS.chunk_bytes) { emit({ t: 'out', id: m.id, files: batch }); batch = []; batchBytes = 0; }
    }
    if (batch.length) emit({ t: 'out', id: m.id, files: batch });
    emit({
      t: 'result', id: m.id, status: 'ok', exit_code: r.exit_code, stdout, stderr, truncated,
      diagnostics: r.diagnostics || null, diagnostics_match_text: r.diagnostics_match_text,
      outputs, removed: w.removed, misses: w.report.misses, outside: w.report.outside,
      tool: m.tool, tool_version: job.version,
      timing: Object.assign(outcome.timing, { total_ms: performance.now() - job.t0 }),
      memory: performance.memory ? { js_heap_used: performance.memory.usedJSHeapSize } : null,
    });
  }

  function cancel(m) {
    const job = jobs.get(m.id);
    if (!job) return emit({ t: 'error', id: m.id, code: 'unknown-job', message: 'no such job' });
    if (!job.started) { jobs.delete(m.id); emit({ t: 'result', id: m.id, status: 'cancelled', exit_code: null }); return; }
    finish(job, { status: 'cancelled' });
  }

  function receive(m) {
    if (typeof m === 'string') m = JSON.parse(m);
    switch (m.t) {
      case 'hello':
        return emit({
          t: 'ready', protocol: PROTOCOL, limits: LIMITS, tools: Object.keys(TOOLS),
          cache: { entries: cache.size, bytes: cacheBytes },
          engine: navigator.userAgent, isolated: !!self.crossOriginIsolated,
          wasm: typeof WebAssembly === 'object',
        });
      case 'begin': return begin(m);
      case 'data': return data(m);
      case 'pack': return pack(m);
      case 'run': {
        const job = jobs.get(m.id);
        if (!job) return fail(m.id, 'unknown-job', 'no such job');
        job.runRequested = true;
        if (job.need.size && !job.packs) emit({ t: 'need', id: m.id, h: Array.from(job.need) });
        return maybeRun(job);
      }
      case 'cancel': return cancel(m);
      case 'stats': return emit({ t: 'stats', cache: { entries: cache.size, bytes: cacheBytes }, workers: Array.from(workers.keys()), jobs: jobs.size });
      case 'drop-cache': cache.clear(); cacheBytes = 0; return emit({ t: 'stats', cache: { entries: 0, bytes: 0 } });
      case 'stop-workers': for (const tool of Array.from(workers.keys())) stopWorker(tool); return emit({ t: 'stats', workers: [] });
      default: return emit({ t: 'error', id: m.id, code: 'bad-request', message: 'unknown message type ' + m.t });
    }
  }

  window.addEventListener('message', (event) => {
    if (event.source !== window.parent || window.parent === window) return;
    parentPort = window.parent;
    receive(event.data);
  });

  window.termiosLane = {
    protocol: PROTOCOL,
    post(message) { receive(message); return true; },
    drain,
  };
  document.documentElement.dataset.laneReady = '1';
})();
