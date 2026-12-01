// In-memory filesystem for one lane job. It holds the file set the host
// supplied: files with contents, files that are only listed (the host knows
// they exist but did not send them), directories and symbolic links. Paths
// are absolute POSIX paths; the tree mirrors the guest's own paths so tools
// print the same file names as they would in the guest.
//
// Reading a listed file without contents records a miss, and probing a path
// outside every listed root records an outside probe. The host uses both to
// send what was missing and run the job again.
(function (root) {
  'use strict';

  const S_IFDIR = 0o040000, S_IFREG = 0o100000, S_IFLNK = 0o120000;

  function normalize(path) {
    if (typeof path !== 'string' || path[0] !== '/')
      throw new Error('lane paths are absolute: ' + path);
    const out = [];
    for (const part of path.split('/')) {
      if (part === '' || part === '.') continue;
      if (part === '..') out.pop();
      else out.push(part);
    }
    return '/' + out.join('/');
  }

  function parent(path) {
    const i = path.lastIndexOf('/');
    return i <= 0 ? '/' : path.slice(0, i);
  }

  function basename(path) {
    return path.slice(path.lastIndexOf('/') + 1);
  }

  const decoder = new TextDecoder('utf-8', { ignoreBOM: true });
  const encoder = new TextEncoder();

  // The same byte-order-mark handling as TypeScript's Node system.
  function decodeText(bytes) {
    if (bytes.length >= 2 && bytes[0] === 0xfe && bytes[1] === 0xff) {
      const swapped = new Uint8Array(bytes.length & ~1);
      for (let i = 0; i < swapped.length; i += 2) {
        swapped[i] = bytes[i + 1];
        swapped[i + 1] = bytes[i];
      }
      return new TextDecoder('utf-16le', { ignoreBOM: true }).decode(swapped.subarray(2));
    }
    if (bytes.length >= 2 && bytes[0] === 0xff && bytes[1] === 0xfe)
      return new TextDecoder('utf-16le', { ignoreBOM: true }).decode(bytes.subarray(2));
    if (bytes.length >= 3 && bytes[0] === 0xef && bytes[1] === 0xbb && bytes[2] === 0xbf)
      return decoder.decode(bytes.subarray(3));
    return decoder.decode(bytes);
  }

  class LaneVFS {
    constructor(options) {
      options = options || {};
      this.nodes = new Map();      // path -> node
      this.children = new Map();   // directory path -> Set of names
      this.roots = [];             // directories whose complete listing was supplied
      this.misses = new Set();
      this.outside = new Set();
      this.written = new Map();    // path -> Uint8Array
      this.removed = new Set();
      this.readCount = 0;
      this.onRead = options.onRead || null;
      this.mtimeMs = options.mtimeMs || 0;
      this.cwd = options.cwd || '/';
      this.nodes.set('/', { type: 'dir', mode: 0o755 });
      this.children.set('/', new Set());
    }

    // Relative paths are taken from the job's working directory, as a
    // process's own relative paths would be.
    abs(path) {
      return normalize(typeof path === 'string' && path[0] !== '/' ? this.cwd + '/' + path : path);
    }

    _link(path) {
      const dir = parent(path);
      if (path !== '/') {
        this.mkdirp(dir);
        this.children.get(dir).add(basename(path));
      }
    }

    mkdirp(path) {
      path = this.abs(path);
      const existing = this.nodes.get(path);
      if (existing) return existing.type === 'dir';
      this._link(path);
      this.nodes.set(path, { type: 'dir', mode: 0o755 });
      this.children.set(path, new Set());
      return true;
    }

    addRoot(path) {
      path = this.abs(path);
      this.mkdirp(path);
      this.roots.push(path === '/' ? '/' : path + '/');
    }

    // bytes: Uint8Array, or null for a file that is listed but not supplied.
    // text: a string for files the lane itself provides (library files).
    addFile(path, bytes, size, mode, text) {
      path = this.abs(path);
      this._link(path);
      this.nodes.set(path, {
        type: 'file', bytes: bytes || null, text: text,
        size: bytes ? bytes.length : text !== undefined ? encoder.encode(text).length : (size || 0),
        stub: !bytes && text === undefined, mode: mode || 0o644,
      });
    }

    addLink(path, target) {
      path = this.abs(path);
      this._link(path);
      this.nodes.set(path, { type: 'link', target: target });
    }

    _inRoot(path) {
      for (const r of this.roots)
        if (path === r.slice(0, -1) || path.startsWith(r) || r === '/') return true;
      return false;
    }

    // Resolves symbolic links in every component. Returns {path, node} or
    // null; follow=false leaves a final link unresolved (lstat).
    lookup(path, follow) {
      path = this.abs(path);
      let resolved = '/';
      const parts = path.split('/').filter(Boolean);
      for (let i = 0, hops = 0; i < parts.length; i++) {
        const next = resolved === '/' ? '/' + parts[i] : resolved + '/' + parts[i];
        const node = this.nodes.get(next);
        if (!node) {
          if (!this._inRoot(next)) this.outside.add(next);
          return null;
        }
        if (node.type === 'link' && (follow !== false || i < parts.length - 1)) {
          if (++hops > 40) return null;
          const target = node.target[0] === '/' ? node.target : resolved + '/' + node.target;
          const rest = parts.slice(i + 1);
          parts.splice(0, parts.length, ...normalize(target).split('/').filter(Boolean), ...rest);
          resolved = '/';
          i = -1;
          continue;
        }
        resolved = next;
      }
      return { path: resolved, node: this.nodes.get(resolved) };
    }

    stat(path, follow) {
      const found = this.lookup(path, follow);
      if (!found) return null;
      const node = found.node;
      if (node.type === 'dir') return { type: 'dir', size: 0, mode: S_IFDIR | node.mode, path: found.path };
      if (node.type === 'link') return { type: 'link', size: node.target.length, mode: S_IFLNK | 0o777, path: found.path };
      return { type: 'file', size: node.size, mode: S_IFREG | node.mode, path: found.path };
    }

    fileExists(path) {
      const s = this.stat(path);
      return !!s && s.type === 'file';
    }

    directoryExists(path) {
      const s = this.stat(path);
      return !!s && s.type === 'dir';
    }

    readBytes(path) {
      const found = this.lookup(path);
      if (!found || found.node.type !== 'file') return undefined;
      const node = found.node;
      if (node.stub) {
        this.misses.add(found.path);
        return undefined;
      }
      this.readCount++;
      if (this.onRead) this.onRead(found.path);
      if (!node.bytes) node.bytes = encoder.encode(node.text);
      return node.bytes;
    }

    readText(path) {
      const found = this.lookup(path);
      if (found && found.node.type === 'file' && found.node.text !== undefined && !found.node.stub) {
        this.readCount++;
        if (this.onRead) this.onRead(found.path);
        return found.node.text;
      }
      const bytes = this.readBytes(path);
      return bytes === undefined ? undefined : decodeText(bytes);
    }

    writeFile(path, data, mode) {
      path = this.abs(path);
      const bytes = typeof data === 'string' ? encoder.encode(data) : data;
      const existing = this.lookup(path);
      if (existing && existing.node.type === 'dir') throw new Error('EISDIR: ' + path);
      const target = existing ? existing.path : path;
      this.addFile(target, bytes, bytes.length, mode);
      this.written.set(target, bytes);
      this.removed.delete(target);
    }

    remove(path) {
      const found = this.lookup(path, false);
      if (!found) return false;
      if (found.node.type === 'dir' && this.children.get(found.path).size) return false;
      this.nodes.delete(found.path);
      this.children.delete(found.path);
      const siblings = this.children.get(parent(found.path));
      if (siblings) siblings.delete(basename(found.path));
      this.written.delete(found.path);
      this.removed.add(found.path);
      return true;
    }

    // Sorted names of files and directories (links resolved), like
    // TypeScript's getAccessibleFileSystemEntries.
    entries(path) {
      const found = this.lookup(path);
      const files = [], directories = [];
      if (!found || found.node.type !== 'dir') return { files, directories };
      for (const name of this.children.get(found.path)) {
        const s = this.stat(found.path + (found.path === '/' ? '' : '/') + name);
        if (!s) continue;
        if (s.type === 'file') files.push(name);
        else if (s.type === 'dir') directories.push(name);
      }
      files.sort();
      directories.sort();
      return { files, directories };
    }

    readdir(path) {
      const found = this.lookup(path);
      if (!found || found.node.type !== 'dir') return null;
      return Array.from(this.children.get(found.path)).sort();
    }

    realpath(path) {
      const found = this.lookup(path);
      return found ? found.path : normalize(path);
    }

    report(limit) {
      limit = limit || 2000;
      return {
        misses: Array.from(this.misses).sort().slice(0, limit),
        outside: Array.from(this.outside).sort().slice(0, limit),
      };
    }
  }

  LaneVFS.normalize = normalize;
  LaneVFS.parent = parent;
  LaneVFS.decodeText = decodeText;
  LaneVFS.S_IFDIR = S_IFDIR;
  LaneVFS.S_IFREG = S_IFREG;
  LaneVFS.S_IFLNK = S_IFLNK;
  root.LaneVFS = LaneVFS;
  if (typeof module !== 'undefined' && module.exports) module.exports = LaneVFS;
})(typeof self !== 'undefined' ? self : globalThis);
