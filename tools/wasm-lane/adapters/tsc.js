// tsc adapter: runs TypeScript's own command-line driver
// (ts.executeCommandLine) against the job's in-memory filesystem through a
// ts.System implementation, so option parsing, tsconfig resolution
// ("extends", "include"/"exclude", "paths", type roots, project references,
// --build) and the diagnostic text are the compiler's own. It also returns the
// diagnostics as structured JSON.
//
// The compiler's library files (lib.*.d.ts) are mounted read-only at
// options.lib_dir, by default /__termios_lane__/typescript/lib. A front end
// that knows where the project's own typescript package lives can mount them
// there so that paths in diagnostics match.
(function (root) {
  'use strict';

  const DEFAULT_LIB_DIR = '/__termios_lane__/typescript/lib';
  let tsModule = null;
  let libFiles = null;   // Map of file name -> text

  class Exit {
    constructor(code) { this.code = code; }
  }

  function categoryName(ts, category) {
    return ({ [ts.DiagnosticCategory.Error]: 'error', [ts.DiagnosticCategory.Warning]: 'warning',
      [ts.DiagnosticCategory.Suggestion]: 'suggestion', [ts.DiagnosticCategory.Message]: 'message' })[category] || 'error';
  }

  // The same collection order as ts.emitFilesAndReportErrors.
  function collectDiagnostics(ts, program) {
    const options = program.getCompilerOptions();
    const all = program.getConfigFileParsingDiagnostics().slice();
    const base = all.length;
    all.push(...program.getSyntacticDiagnostics());
    if (all.length === base) {
      all.push(...program.getOptionsDiagnostics());
      if (!options.listFilesOnly) {
        all.push(...program.getGlobalDiagnostics());
        if (all.length === base) all.push(...program.getSemanticDiagnostics());
        if (options.noEmit && ts.getEmitDeclarations(options) && all.length === base)
          all.push(...program.getDeclarationDiagnostics());
      }
    }
    return all;
  }

  function structured(ts, diagnostics, cwd) {
    return diagnostics.map((d) => {
      const entry = {
        code: d.code,
        category: categoryName(ts, d.category),
        message: ts.flattenDiagnosticMessageText(d.messageText, '\n'),
        file: null, line: null, column: null, start: null, length: null,
      };
      if (d.file && d.start !== undefined) {
        const position = d.file.getLineAndCharacterOfPosition(d.start);
        entry.file = ts.convertToRelativePath(d.file.fileName, cwd, (f) => f);
        entry.line = position.line + 1;
        entry.column = position.character + 1;
        entry.start = d.start;
        entry.length = d.length;
      } else if (d.file) {
        entry.file = ts.convertToRelativePath(d.file.fileName, cwd, (f) => f);
      }
      return entry;
    });
  }

  function makeSystem(ts, vfs, job, out) {
    const cwd = job.cwd;
    const env = job.env || {};
    const sha = root.laneSha256;
    const system = {
      args: job.args.slice(),
      newLine: '\n',
      useCaseSensitiveFileNames: true,
      write(s) { out.push(s); },
      writeOutputIsTTY() { return false; },
      getWidthOfTerminal() { return 80; },
      readFile(path) { return vfs.readText(path); },
      writeFile(path, data, writeByteOrderMark) {
        vfs.writeFile(path, (writeByteOrderMark ? '﻿' : '') + data);
      },
      resolvePath(path) { return path[0] === '/' ? root.LaneVFS.normalize(path) : root.LaneVFS.normalize(cwd + '/' + path); },
      fileExists(path) { return vfs.fileExists(path); },
      directoryExists(path) { return vfs.directoryExists(path); },
      getAccessibleFileSystemEntries(path) { return vfs.entries(path); },
      createDirectory(path) { vfs.mkdirp(path); },
      getExecutingFilePath() { return (job.options.lib_dir || DEFAULT_LIB_DIR) + '/tsc.js'; },
      getCurrentDirectory() { return cwd; },
      getDirectories(path) { return vfs.entries(path).directories.slice(); },
      getEnvironmentVariable(name) { return env[name] || ''; },
      readDirectory(path, extensions, excludes, includes, depth) {
        return ts.matchFiles(path, extensions, excludes, includes, true, cwd, depth,
          (p) => vfs.entries(p), (p) => vfs.realpath(p));
      },
      getModifiedTime(path) { return vfs.stat(path) ? new Date(vfs.mtimeMs) : undefined; },
      setModifiedTime() {},
      deleteFile(path) { vfs.remove(path); },
      createHash: sha,
      createSHA256Hash: sha,
      getFileSize(path) { const s = vfs.stat(path); return s && s.type === 'file' ? s.size : 0; },
      exit(code) { throw new Exit(code); },
      realpath(path) { return vfs.realpath(path); },
      setTimeout: undefined,
      clearTimeout: undefined,
      base64decode: (input) => new TextDecoder().decode(Uint8Array.from(atob(input), (c) => c.charCodeAt(0))),
      base64encode: (input) => btoa(String.fromCharCode(...new TextEncoder().encode(input))),
    };
    if (typeof performance !== 'undefined' && performance.memory)
      system.getMemoryUsage = () => performance.memory.usedJSHeapSize;
    return system;
  }

  const adapter = {
    name: 'tsc',

    // ts: the loaded typescript module; libs: Map of lib file name -> text.
    setup(ts, libs) {
      tsModule = ts;
      libFiles = libs;
    },

    async init(ctx) {
      const pkg = ctx.vendor.packages.typescript;
      root.importScripts(ctx.base + 'vendor/typescript/lib/typescript.js');
      const names = pkg.files.map((f) => f.path).filter((p) => /^lib\/lib(\.[^/]*)?\.d\.ts$/.test(p));
      const texts = await Promise.all(names.map(async (p) => {
        const response = await fetch(ctx.base + 'vendor/typescript/' + p);
        if (!response.ok) throw new Error('cannot load ' + p);
        return [p.slice(4), await response.text()];
      }));
      adapter.setup(root.ts, new Map(texts));
      return { version: root.ts.version, package: 'typescript@' + pkg.version };
    },

    version() { return tsModule ? tsModule.version : null; },

    run(job, vfs, io) {
      const ts = tsModule;
      const libDir = job.options.lib_dir || DEFAULT_LIB_DIR;
      for (const [name, text] of libFiles)
        if (!vfs.fileExists(libDir + '/' + name)) vfs.addFile(libDir + '/' + name, null, 0, 0o644, text);
      vfs.addRoot(libDir);
      vfs.cwd = job.cwd;
      const out = [];
      let captured = null;
      let exitCode = 0;
      const system = makeSystem(ts, vfs, job, out);
      if (io && io.progress) {
        let reads = 0;
        vfs.onRead = () => { if (++reads % 250 === 0) io.progress('read', reads); };
      }
      try {
        ts.executeCommandLine(system, (p) => { captured = p; }, job.args);
      } catch (e) {
        if (!(e instanceof Exit)) throw e;
        exitCode = e.code;
      }
      const stdout = out.join('');
      const result = { exit_code: exitCode, stdout, stderr: '', diagnostics: null };
      const program = captured && (typeof captured.getProgram === 'function' ? captured.getProgram() :
        typeof captured.getSemanticDiagnostics === 'function' && typeof captured.getRootFileNames === 'function' ? captured : null);
      if (program) {
        const diagnostics = ts.sortAndDeduplicateDiagnostics(collectDiagnostics(ts, program));
        result.diagnostics = structured(ts, diagnostics, job.cwd);
        // The text tsc printed contains exactly these diagnostics, formatted
        // (other output such as --listFiles comes after them).
        const host = { getCurrentDirectory: () => job.cwd, getCanonicalFileName: (f) => f, getNewLine: () => '\n' };
        result.diagnostics_match_text = stdout.includes('\x1b[') ? null :
          stdout.startsWith(ts.formatDiagnostics(diagnostics, host));
        result.files = program.getSourceFiles().length;
      }
      return result;
    },
  };

  if (root.LaneTools) root.LaneTools.register(adapter);
  if (typeof module !== 'undefined' && module.exports) module.exports = adapter;
})(typeof self !== 'undefined' ? self : globalThis);
