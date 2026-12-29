// tsc adapter: runs TypeScript's own command-line driver
// (ts.executeCommandLine) against the job's in-memory filesystem through a
// ts.System implementation, so option parsing, tsconfig resolution
// ("extends", "include"/"exclude", "paths", type roots, project references,
// --build) and the diagnostic text are the compiler's own. It also returns the
// diagnostics as structured JSON.
//
// The compiler and its library files (lib.*.d.ts) are part of the job's file
// set, under options.tool_dir. The compiler looks for its library files next
// to itself: options.lib_dir when given (the project's own
// node_modules/typescript/lib, so printed paths match), else
// options.tool_dir/lib.
(function (root) {
  'use strict';

  let tsModule = null;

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
      getExecutingFilePath() { return (job.options.lib_dir || job.options.tool_dir + '/lib') + '/tsc.js'; },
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

    // ts: the loaded typescript module (the Node harness passes its own).
    setup(ts) {
      tsModule = ts;
    },

    async init(ctx) {
      ctx.script('lib/typescript.js');
      adapter.setup(root.ts);
      return { version: root.ts.version };
    },

    version() { return tsModule ? tsModule.version : null; },

    run(job, vfs, io) {
      const ts = tsModule;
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
