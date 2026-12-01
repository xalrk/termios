#!/usr/bin/env node
// Runs a lane adapter under Node against a directory on disk, through the same
// in-memory filesystem the browser lane uses. A fast check of adapter logic
// without a browser; the browser tests are the real ones.
//   node node_lane.js tsc PROJECT_DIR [LIB_DIR] -- ARGS...
'use strict';
const fs = require('fs');
const path = require('path');
const lane = path.resolve(__dirname, '..');
globalThis.LaneVFS = require(path.join(lane, 'lane/vfs.js'));
globalThis.laneSha256 = require(path.join(lane, 'lane/sha256.js'));

function load(vfs, dir) {
  for (const entry of fs.readdirSync(dir, { withFileTypes: true })) {
    const full = path.join(dir, entry.name);
    if (entry.isSymbolicLink()) vfs.addLink(full, fs.readlinkSync(full));
    else if (entry.isDirectory()) { vfs.mkdirp(full); load(vfs, full); }
    else if (entry.isFile()) vfs.addFile(full, new Uint8Array(fs.readFileSync(full)));
  }
}

const [tool, project, maybeLib] = process.argv.slice(2);
const args = process.argv.slice(process.argv.indexOf('--') + 1);
const ts = require(path.join(lane, 'vendor/typescript/lib/typescript.js'));
const adapter = require(path.join(lane, 'adapters', tool + '.js'));
const libDir = path.join(lane, 'vendor/typescript/lib');
const libs = new Map(fs.readdirSync(libDir).filter((n) => /^lib(\..*)?\.d\.ts$/.test(n))
  .map((n) => [n, fs.readFileSync(path.join(libDir, n), 'utf8')]));
adapter.setup(ts, libs);
const vfs = new LaneVFS();
const root = path.resolve(project);
vfs.addRoot(root);
load(vfs, root);
const t0 = Date.now();
const result = adapter.run({ args, cwd: root, env: {}, options: { lib_dir: maybeLib && maybeLib !== '--' ? maybeLib : undefined } }, vfs);
process.stdout.write(result.stdout);
process.stderr.write(JSON.stringify({ exit: result.exit_code, ms: Date.now() - t0, match: result.diagnostics_match_text,
  n: result.diagnostics && result.diagnostics.length, files: result.files, ...vfs.report(20) }) + '\n');
process.exit(result.exit_code);
