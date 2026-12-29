'use strict';
// WebAssembly for node --jitless, as far as fetch() needs it. The kernel loads
// this file into every node (kernel/exec.c).
//
// Node's fetch, and the undici package, keep their parser of HTTP answers
// (llhttp) as a WebAssembly module, and there is no WebAssembly without a JIT.
// This has the exports of that module in JavaScript. An answer comes in pieces
// as the network cuts it, and undici takes a text by its place in the piece,
// so names and values are told as they come.
//
// Whatever two readers could take in two ways is refused, also some that
// llhttp lets pass: lines without CR, folded headers, and lengths told twice.
//
// Any other module can be loaded, but its functions throw an error that says why.
if (typeof globalThis.WebAssembly === 'undefined') {
  const OK = 0, CR_EXPECTED = 2, CLOSED = 5, TOO_LARGE = 6, NOT_HTTP = 8, BAD_HEADER = 10, BAD_LENGTH = 11, BAD_CHUNK = 12,
    EARLY_END = 14, BAD_CODING = 15, PAUSED = 21, UPGRADE = 22;
  const LINE = 0, NAME = 1, VALUE = 2, HEAD_END = 3, BODY = 4, UNTIL_END = 5, SIZE = 6, CHUNK = 7, CHUNK_END = 8, DONE = 9;
  // Of a status line with its headers, of a chunk's line, and of all trailers.
  // undici has a smaller limit of its own (maxHeaderSize).
  const HEAD_MAX = 256 * 1024;
  const CR = 13, LF = 10, TAB = 9, SPACE = 32, COLON = 58;
  const TOKEN = /^[!#$%&'*+\-.^_`|~0-9A-Za-z]+$/, CONTROL = /[\0-\x08\x0a-\x1f\x7f]/;

  function llhttp(env) {
    const memory = {buffer: new ArrayBuffer(65536)};
    const parsers = new Map(), blocks = new Map(), spare = [];
    let bytes = new Uint8Array(memory.buffer), top = 4096, next = 1, reason = 'OK';

    const fresh = p => Object.assign(p, {
      state: LINE, line: '', name: '', value: '', cr: false, size: 0, trailing: false, left: 0,
      status: 0, old: false, length: -1, coding: '', chunked: false, close: false, stay: false, upgrade: false, protocol: false, keep: false,
    });
    const fail = (p, code, why, at) => { reason = why; p.at = at; p.dead = code; return code; };
    const text = (from, to) => Buffer.from(memory.buffer, from, to - from).latin1Slice();
    // Where the first of these bytes is, or end.
    const find = (byte, from, end) => { const at = bytes.subarray(from, end).indexOf(byte); return at < 0 ? end : from + at; };

    // What a header says of the message. Returns an error or 0.
    function note(p) {
      const value = p.value.replace(/[ \t]+$/, '').toLowerCase();
      switch (p.name.toLowerCase()) {
        case 'content-length':
          if (!/^\d{1,15}$/.test(value) || p.length >= 0) return BAD_LENGTH;
          p.length = +value;
          break;
        case 'transfer-encoding': {
          p.coding += (p.coding && ',') + value;
          // The chunks are the last coding, and there once: or nobody could
          // tell where the message ends.
          const at = p.coding.split(',').map(word => word.trim()).indexOf('chunked');
          p.chunked = at >= 0;
          if (p.chunked && at !== p.coding.split(',').length - 1) return BAD_CODING;
          break;
        }
        case 'upgrade': p.protocol = true; break;
        case 'connection': case 'proxy-connection':
          for (const word of value.split(',').map(word => word.trim())) {
            if (word === 'close') p.close = true;
            else if (word === 'keep-alive') p.stay = true;
            else if (word === 'upgrade') p.upgrade = true;
          }
      }
      return p.length >= 0 && p.coding ? BAD_CODING : OK;
    }

    function execute(ptr, start, size) {
      const p = parsers.get(ptr), end = start + size;
      let i = start, rc = 0;
      if (p.dead) { p.at = i; return p.dead; }
      const told = name => fail(p, rc, `\`${name}\` callback error`, i);
      while (i < end || p.state === DONE || p.state === HEAD_END) {
        switch (p.state) {
          case LINE: case SIZE: {
            const nl = find(LF, i, end), from = i;
            if ((p.size += nl - i + 1) > HEAD_MAX) return fail(p, TOO_LARGE, 'Header overflow', i);
            p.line += text(i, nl);
            i = nl;
            if (nl === end) break;
            i++;
            const line = p.line.slice(0, -1);
            if (!p.line.endsWith('\r')) return fail(p, CR_EXPECTED, 'Missing expected CR before LF', from);
            if (CONTROL.test(line)) return fail(p, NOT_HTTP, 'Invalid character in a line', from);
            p.line = '';
            if (p.state === SIZE) {
              const m = /^([0-9a-f]{1,13})(;.*)?$/i.exec(line);
              if (!m) return fail(p, BAD_CHUNK, 'Invalid character in chunk size', from);
              p.left = parseInt(m[1], 16);
              p.state = p.left > 0 ? CHUNK : NAME;
              p.trailing = p.left === 0;
              p.size = 0;
            } else if (line !== '') {
              const m = /^HTTP\/(0\.9|1\.0|1\.1|2\.0) ([1-9]\d\d)(?: (.*))?$/.exec(line);
              if (!m) return fail(p, NOT_HTTP, 'Invalid status line', from);
              p.status = +m[2];
              p.old = m[1] < '1.1';
              if ((rc = env.wasm_on_message_begin(ptr))) return told('on_message_begin');
              // As much of it as is in this piece.
              const stop = Math.max(start, nl - 1), at = Math.max(start, stop - (m[3] || '').length);
              if (m[3] && (rc = env.wasm_on_status(ptr, at, stop - at))) return told('on_status');
              p.state = NAME;
            }
            break;
          }
          case NAME: {
            if (p.cr || p.name === '' && bytes[i] === CR) {
              // The empty line.
              if (!p.cr) { p.cr = true; i++; break; }
              if (bytes[i++] !== LF) return fail(p, CR_EXPECTED, 'Expected LF after headers', i - 1);
              p.cr = false;
              p.state = p.trailing ? DONE : HEAD_END;
              break;
            }
            const colon = find(COLON, i, end), part = text(i, colon);
            if ((p.size += colon - i + 1) > HEAD_MAX) return fail(p, TOO_LARGE, 'Header overflow', i);
            if (part ? !TOKEN.test(part) : p.name === '') return fail(p, BAD_HEADER, 'Invalid header token', i);
            p.name += part;
            if (colon > i && (rc = env.wasm_on_header_field(ptr, i, colon - i))) return told('on_header_field');
            i = colon;
            if (colon < end) { i++; p.state = VALUE; }
            break;
          }
          case VALUE: {
            if (p.value === '' && !p.cr && (bytes[i] === SPACE || bytes[i] === TAB)) {
              if (++p.size > HEAD_MAX) return fail(p, TOO_LARGE, 'Header overflow', i);
              i++;
              break;
            }
            if (p.cr) {
              if (bytes[i] !== LF) return fail(p, BAD_HEADER, 'Missing expected LF after header value', i);
              i++;
              p.cr = false;
              if (!p.trailing && (rc = note(p)))
                return fail(p, rc, rc === BAD_LENGTH ? 'Invalid Content-Length' : 'Invalid Transfer-Encoding, or one with a Content-Length', i - 1);
              p.name = p.value = '';
              p.state = NAME;
              break;
            }
            const stop = find(CR, i, end), part = text(i, stop);
            if ((p.size += stop - i + 1) > HEAD_MAX) return fail(p, TOO_LARGE, 'Header overflow', i);
            if (CONTROL.test(part)) return fail(p, BAD_HEADER, 'Invalid header value char', i);
            p.value += part;
            // One without a value is told, too: undici wants pairs.
            if ((stop > i || p.value === '') && (rc = env.wasm_on_header_value(ptr, i, stop - i))) return told('on_header_value');
            i = stop;
            if (stop < end) { i++; p.cr = true; }
            break;
          }
          case HEAD_END: {
            const none = p.status < 200 || p.status === 204 || p.status === 304;
            p.keep = !p.close && (!p.old || p.stay) && (none || p.chunked || p.length >= 0);
            const upgrade = p.status === 101 || p.upgrade && p.protocol;
            rc = env.wasm_on_headers_complete(ptr, p.status, upgrade ? 1 : 0, p.keep ? 1 : 0);
            p.at = i;
            p.left = p.length;
            p.size = 0;
            p.state = rc === 1 || none ? DONE : p.chunked ? SIZE : p.length > 0 ? BODY : p.length === 0 ? DONE : UNTIL_END;
            if (rc === 2 || upgrade && rc === OK) return UPGRADE;
            if (rc === PAUSED) return PAUSED;
            if (rc !== OK && rc !== 1) return told('on_headers_complete');
            break;
          }
          case BODY: case CHUNK: case UNTIL_END: {
            const n = p.state === UNTIL_END ? end - i : Math.min(end - i, p.left);
            rc = env.wasm_on_body(ptr, i, n);
            p.at = i += n;
            p.left -= n;
            if (p.state !== UNTIL_END && p.left === 0) p.state = p.state === BODY ? DONE : CHUNK_END;
            if (rc === PAUSED) return PAUSED;
            if (rc) return told('on_body');
            break;
          }
          case CHUNK_END:
            if (bytes[i] !== (p.cr ? LF : CR)) return fail(p, CR_EXPECTED, 'Expected CRLF after chunk data', i);
            i++;
            if (p.cr) p.state = SIZE;
            p.cr = !p.cr;
            break;
          case DONE: {
            const last = !p.keep && p.status >= 200;
            fresh(p);
            p.at = i;
            rc = env.wasm_on_message_complete(ptr);
            if (rc === PAUSED) return PAUSED;
            if (rc) return told('on_message_complete');
            if (last && i < end) return fail(p, CLOSED, 'Data after `Connection: close`', i);
          }
        }
      }
      p.at = end;
      return OK;
    }

    return {
      memory,
      malloc(size) {
        const at = spare.findIndex(ptr => blocks.get(ptr) >= size);
        if (at >= 0) return spare.splice(at, 1)[0];
        const ptr = top;
        top += size + 7 & ~7;
        if (top > bytes.length) {
          const larger = new Uint8Array(Math.max(top, 2 * bytes.length));
          larger.set(bytes);
          bytes = larger;
          memory.buffer = larger.buffer;
        }
        blocks.set(ptr, size);
        return ptr;
      },
      free(ptr) { if (blocks.has(ptr) && !spare.includes(ptr)) spare.push(ptr); },
      llhttp_alloc() { parsers.set(next, fresh({at: 0, dead: 0})); return next++; },
      llhttp_free(ptr) { parsers.delete(ptr); },
      llhttp_resume() {}, // The state is the one to go on with.
      llhttp_execute: execute,
      // The connection has ended.
      llhttp_finish(ptr) {
        const p = parsers.get(ptr);
        if (p.dead) return p.dead;
        if (p.state === LINE && p.line === '') return OK;
        if (p.state !== UNTIL_END) return fail(p, EARLY_END, 'Invalid EOF state', p.at);
        fresh(p);
        return env.wasm_on_message_complete(ptr);
      },
      llhttp_get_error_pos(ptr) { return parsers.get(ptr).at; },
      llhttp_get_error_reason() {
        const ptr = 1024;
        bytes.fill(0, ptr, ptr + 256);
        bytes.set(Buffer.from(reason).subarray(0, 255), ptr);
        return ptr;
      },
    };
  }

  class CompileError extends Error { get name() { return 'CompileError'; } }
  class LinkError extends Error { get name() { return 'LinkError'; } }
  class RuntimeError extends Error { get name() { return 'RuntimeError'; } }
  const refusal = () => new CompileError('This node runs without a JIT (--jitless), and so without WebAssembly');
  const known = new WeakSet();

  // Node 22 loads the parser with compile(), and node 24 with new Module().
  class Module {
    constructor(data) {
      if (!view(data).includes('llhttp_execute')) throw refusal();
      known.add(this);
    }
  }
  const view = data => ArrayBuffer.isView(data) ? Buffer.from(data.buffer, data.byteOffset, data.byteLength) : Buffer.from(data);

  // Many programs load a module as they start and use it later or never, and
  // would end here if that failed: it fails where the module is used. The one
  // refused at once is node's own parser of CommonJS files, as node then takes
  // the one it has in JavaScript.
  async function compile(data) {
    const bytes = view(data);
    if (bytes.includes('llhttp_execute')) return new Module(data);
    if (bytes.includes('parseCJS')) throw refusal();
    return Object.create(Module.prototype);
  }
  async function instantiate(data, imports) {
    if (data instanceof Module) return new Instance(data, imports);
    const module = await compile(data);
    return {module, instance: new Instance(module, imports)};
  }
  const download = async source => (await source).arrayBuffer();

  class Instance {
    constructor(module, imports) {
      this.exports = known.has(module) ? llhttp(imports.env) : new Proxy({memory: new Memory({initial: 1})}, {
        get: (own, name) => name in own || typeof name === 'symbol' || name === 'then' ? own[name] : () => { throw refusal(); },
      });
    }
  }
  class Memory {
    constructor({initial = 0}) { this.buffer = new ArrayBuffer(initial * 65536); }
    grow(pages) {
      const before = this.buffer.byteLength, larger = new Uint8Array(before + pages * 65536);
      larger.set(new Uint8Array(this.buffer));
      this.buffer = larger.buffer;
      return before / 65536;
    }
  }
  class Table {
    #entries;
    constructor({initial = 0}) { this.#entries = new Array(initial).fill(null); }
    get length() { return this.#entries.length; }
    get(at) { return this.#entries[at]; }
    set(at, value) { this.#entries[at] = value; }
    grow(by) { const before = this.length; for (; by > 0; by--) this.#entries.push(null); return before; }
  }
  class Global {
    constructor(kind, value) { this.value = value; }
    valueOf() { return this.value; }
  }

  Object.defineProperty(globalThis, 'WebAssembly', {configurable: true, writable: true, enumerable: false, value: {
    Module, Instance, Memory, Table, Global, CompileError, LinkError, RuntimeError, compile, instantiate,
    compileStreaming: async source => compile(await download(source)),
    instantiateStreaming: async (source, imports) => instantiate(await download(source), imports),
    validate: () => false,
  }});
}
