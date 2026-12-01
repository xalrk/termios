// esbuild adapter: runs the official esbuild WebAssembly build as the esbuild
// command-line program. Go's js/wasm runtime does its file and process calls
// through globalThis.fs and globalThis.process with Node's callback API; this
// adapter supplies both over the job's in-memory filesystem, so every
// esbuild option, its resolver and its output text are the program's own.
// The same approach fits other Go programs compiled for js/wasm.
(function (root) {
  'use strict';

  let wasmModule = null;
  let current = null;   // the job being run: {vfs, cwd, stdout, stderr, fds}
  let version = null;

  const C = { O_RDONLY: 0, O_WRONLY: 1, O_RDWR: 2, O_CREAT: 64, O_EXCL: 128, O_TRUNC: 512,
    O_APPEND: 1024, O_DIRECTORY: 65536 };
  const S_IFIFO = 0o010000;

  function error(code, path) {
    const e = new Error(code + (path ? ': ' + path : ''));
    e.code = code;
    return e;
  }

  // Callbacks run as microtasks, the way Node delivers them asynchronously.
  function later(callback, ...args) {
    queueMicrotask(() => callback(...args));
  }

  const S_IFMT = 0o170000;
  class Stat {
    constructor(mode, size, time) {
      Object.assign(this, { dev: 1, ino: 1, mode, nlink: 1, uid: 0, gid: 0, rdev: 0, size,
        blksize: 4096, blocks: Math.ceil(size / 512), atimeMs: time, mtimeMs: time, ctimeMs: time });
    }
    isDirectory() { return (this.mode & S_IFMT) === LaneVFS.S_IFDIR; }
    isFile() { return (this.mode & S_IFMT) === LaneVFS.S_IFREG; }
    isSymbolicLink() { return (this.mode & S_IFMT) === LaneVFS.S_IFLNK; }
  }

  function statObject(s) {
    return new Stat(s.mode, s.size, current.vfs.mtimeMs);
  }

  function grow(file, need) {
    if (need <= file.data.length) return;
    const next = new Uint8Array(Math.max(need, file.data.length * 2, 4096));
    next.set(file.data.subarray(0, file.size));
    file.data = next;
  }

  const fsShim = {
    constants: C,
    writeSync(fd, buf) {
      if (!current) return buf.length;
      (fd === 1 ? current.stdout : current.stderr).push(buf.slice());
      return buf.length;
    },
    write(fd, buf, offset, length, position, callback) {
      if (fd === 1 || fd === 2) {
        (fd === 1 ? current.stdout : current.stderr).push(buf.slice(offset, offset + length));
        return later(callback, null, length);
      }
      const file = current.fds.get(fd);
      if (!file || !file.writable) return later(callback, error('EBADF'));
      const at = position === null || position === undefined ? (file.append ? file.size : file.pos) : position;
      grow(file, at + length);
      file.data.set(buf.subarray(offset, offset + length), at);
      file.size = Math.max(file.size, at + length);
      if (position === null || position === undefined) file.pos = at + length;
      file.dirty = true;
      later(callback, null, length);
    },
    read(fd, buf, offset, length, position, callback) {
      if (fd === 0) return later(callback, null, 0);
      const file = current.fds.get(fd);
      if (!file || file.dir) return later(callback, error('EBADF'));
      const at = position === null || position === undefined ? file.pos : position;
      const n = Math.max(0, Math.min(length, file.size - at));
      buf.set(file.data.subarray(at, at + n), offset);
      if (position === null || position === undefined) file.pos = at + n;
      later(callback, null, n);
    },
    open(path, flags, mode, callback) {
      const vfs = current.vfs;
      const s = vfs.stat(path);
      if (flags & C.O_DIRECTORY && (!s || s.type !== 'dir')) return later(callback, error(s ? 'ENOTDIR' : 'ENOENT', path));
      if (s && s.type === 'dir') {
        if ((flags & 3) !== C.O_RDONLY) return later(callback, error('EISDIR', path));
        const fd = current.nextFd++;
        current.fds.set(fd, { path: s.path, dir: true, size: 0, pos: 0 });
        return later(callback, null, fd);
      }
      const writable = (flags & 3) !== C.O_RDONLY;
      if (!s && !(flags & C.O_CREAT)) return later(callback, error('ENOENT', path));
      if (s && flags & C.O_CREAT && flags & C.O_EXCL) return later(callback, error('EEXIST', path));
      let data = new Uint8Array(0);
      if (s && !(flags & C.O_TRUNC)) {
        const bytes = vfs.readBytes(path);
        if (bytes === undefined) return later(callback, error('EIO', path));
        data = bytes.slice();
      }
      const real = s ? s.path : vfs.abs(path);
      if (!s) {
        const parent = vfs.stat(LaneVFS.parent(real));
        if (!parent || parent.type !== 'dir') return later(callback, error('ENOENT', path));
      }
      const fd = current.nextFd++;
      current.fds.set(fd, { path: real, data, size: data.length, pos: 0, writable,
        append: !!(flags & C.O_APPEND), dirty: writable && (!s || !!(flags & C.O_TRUNC)), mode: mode & 0o777 });
      later(callback, null, fd);
    },
    close(fd, callback) {
      const file = current.fds.get(fd);
      if (!file) return later(callback, error('EBADF'));
      current.fds.delete(fd);
      if (file.dirty) current.vfs.writeFile(file.path, file.data.slice(0, file.size), file.mode);
      later(callback, null);
    },
    fsync(fd, callback) {
      const file = current.fds.get(fd);
      if (file && file.dirty) { current.vfs.writeFile(file.path, file.data.slice(0, file.size), file.mode); file.dirty = false; }
      later(callback, null);
    },
    fstat(fd, callback) {
      if (fd <= 2) return later(callback, null, new Stat(S_IFIFO | 0o600, 0, 0));
      const file = current.fds.get(fd);
      if (!file) return later(callback, error('EBADF'));
      if (file.dir) return later(callback, null, statObject(current.vfs.stat(file.path)));
      later(callback, null, statObject({ mode: LaneVFS.S_IFREG | 0o644, size: file.size }));
    },
    stat(path, callback) {
      const s = current.vfs.stat(path);
      later(callback, s ? null : error('ENOENT', path), s ? statObject(s) : undefined);
    },
    lstat(path, callback) {
      const s = current.vfs.stat(path, false);
      later(callback, s ? null : error('ENOENT', path), s ? statObject(s) : undefined);
    },
    readdir(path, callback) {
      const names = current.vfs.readdir(path);
      later(callback, names ? null : error('ENOENT', path), names || undefined);
    },
    readlink(path, callback) {
      const found = current.vfs.lookup(path, false);
      if (!found || found.node.type !== 'link') return later(callback, error(found ? 'EINVAL' : 'ENOENT', path));
      later(callback, null, found.node.target);
    },
    mkdir(path, perm, callback) {
      if (current.vfs.stat(path)) return later(callback, error('EEXIST', path));
      current.vfs.mkdirp(path);
      later(callback, null);
    },
    unlink(path, callback) { later(callback, current.vfs.remove(path) ? null : error('ENOENT', path)); },
    rmdir(path, callback) { later(callback, current.vfs.remove(path) ? null : error('ENOTEMPTY', path)); },
    rename(from, to, callback) {
      const bytes = current.vfs.readBytes(from);
      if (bytes === undefined) return later(callback, error('ENOENT', from));
      current.vfs.writeFile(to, bytes);
      current.vfs.remove(from);
      later(callback, null);
    },
    chmod(path, mode, callback) { later(callback, null); },
    fchmod(fd, mode, callback) { later(callback, null); },
    chown(path, uid, gid, callback) { later(callback, null); },
    fchown(fd, uid, gid, callback) { later(callback, null); },
    lchown(path, uid, gid, callback) { later(callback, null); },
    utimes(path, atime, mtime, callback) { later(callback, null); },
    truncate(path, length, callback) { later(callback, error('ENOSYS')); },
    ftruncate(fd, length, callback) {
      const file = current.fds.get(fd);
      if (!file || !file.writable) return later(callback, error('EBADF'));
      grow(file, length);
      file.data.fill(0, Math.min(file.size, length), length);
      file.size = length;
      file.dirty = true;
      later(callback, null);
    },
    symlink(target, path, callback) { current.vfs.addLink(path, target); later(callback, null); },
    link(from, to, callback) { later(callback, error('ENOSYS')); },
  };

  const processShim = {
    getuid() { return -1; }, getgid() { return -1; }, geteuid() { return -1; }, getegid() { return -1; },
    getgroups() { return []; }, pid: 1, ppid: 0, umask() { return 0o22; },
    cwd() { return current ? current.cwd : '/'; },
    chdir(path) { current.cwd = current.vfs.abs(path); },
  };

  function concat(chunks) {
    let n = 0;
    for (const c of chunks) n += c.length;
    const out = new Uint8Array(n);
    let at = 0;
    for (const c of chunks) { out.set(c, at); at += c.length; }
    return new TextDecoder().decode(out);
  }

  const adapter = {
    name: 'esbuild',

    async init(ctx) {
      root.fs = fsShim;
      root.process = processShim;
      root.importScripts(ctx.base + 'vendor/esbuild-wasm/wasm_exec.js');
      const response = await fetch(ctx.base + 'vendor/esbuild-wasm/esbuild.wasm');
      if (!response.ok) throw new Error('cannot load esbuild.wasm');
      wasmModule = await WebAssembly.compile(await response.arrayBuffer());
      version = ctx.vendor.packages['esbuild-wasm'].version;
      return { version, package: 'esbuild-wasm@' + version };
    },

    version() { return version; },

    async run(job, vfs) {
      current = { vfs, cwd: job.cwd, stdout: [], stderr: [], fds: new Map(), nextFd: 10 };
      vfs.cwd = job.cwd;
      const go = new root.Go();
      go.argv = ['esbuild'].concat(job.args);
      go.env = Object.assign({}, job.env || {});
      let exitCode = 0;
      go.exit = (code) => { exitCode = code; };
      try {
        const instance = await WebAssembly.instantiate(wasmModule, go.importObject);
        await go.run(instance);
        // Flush files the program left open.
        for (const fd of Array.from(current.fds.keys())) await new Promise((r) => fsShim.close(fd, r));
        return { exit_code: exitCode, stdout: concat(current.stdout), stderr: concat(current.stderr) };
      } finally {
        current = null;
      }
    },
  };

  if (root.LaneTools) root.LaneTools.register(adapter);
})(typeof self !== 'undefined' ? self : globalThis);
