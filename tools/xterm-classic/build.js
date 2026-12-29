// Rebuilds app/terminal/xterm-vendor/xterm-classic.js from the vendored ES
// module files next to it. Each module is wrapped in its own function so the
// minified top-level names cannot collide, and its `export{a as B}` becomes an
// assignment to window.xtermModules. WKWebView loads the result as a classic
// script from file:// (local ES module loading fails there).
//
// Usage: node tools/xterm-classic/build.js [--check]
// --check exits 1 if the bundle on disk differs from a fresh build.

'use strict';

const fs = require('node:fs');
const path = require('node:path');
const crypto = require('node:crypto');

const vendor = path.join(__dirname, '../../app/terminal/xterm-vendor');
// The main bundle loads with the page; the others are loaded only when a
// setting turns them on.
const bundles = {
    'xterm-classic.js': [
        'xterm.mjs',
        'addon-fit.mjs',
        'addon-web-links.mjs',
        'addon-unicode-graphemes.mjs',
        'addon-serialize.mjs',
        'addon-search.mjs',
    ],
    // Loaded right after the terminal is ready, to keep it off first paint.
    'addon-ligatures-classic.js': ['addon-ligatures.mjs'],
    'addon-image-classic.js': ['addon-image.mjs'],
    'addon-webgl-classic.js': ['addon-webgl.mjs'],
};

function classic(name, source) {
    const exportPattern = /export\{([^}]*)\};/g;
    const exports = [...source.matchAll(exportPattern)];
    if (/^\s*import[\s{*]/m.test(source) || /\bimport\(/.test(source))
        throw new Error(`${name}: imports are not supported in a classic bundle`);
    // Some vendored files already assign to window.xtermModules instead of
    // exporting; they go in unchanged.
    if (exports.length === 0 && source.includes('window.xtermModules={'))
        return `// ---- ${name} ----\n(() => {\n${source.replace(/\n$/, '')}\n})();\n`;
    if (exports.length !== 1)
        throw new Error(`${name}: expected one export statement, found ${exports.length}`);
    const assignments = exports[0][1].split(',').map((item) => {
        const match = item.trim().match(/^([\w$]+)(?:\s+as\s+([\w$]+))?$/);
        if (!match)
            throw new Error(`${name}: cannot read export "${item}"`);
        return `${match[2] || match[1]}:${match[1]}`;
    });
    const body = source.replace(exportPattern,
        `window.xtermModules={...(window.xtermModules||{}),${assignments.join(',')}};`);
    return `// ---- ${name} ----\n(() => {\n${body.replace(/\n$/, '')}\n})();\n`;
}

function build(sources) {
    const parts = ['// Generated classic xterm bundle for WKWebView. Source files are listed in VENDORED.txt.\n'];
    for (const name of sources)
        parts.push(classic(name, fs.readFileSync(path.join(vendor, name), 'utf8')));
    return parts.join('\n');
}

const sha = (data) => crypto.createHash('sha256').update(data).digest('hex');
let stale = false;

// The inputs must be the files VENDORED.txt records, so a changed input
// cannot pass with a regenerated bundle.
if (process.argv.includes('--check')) {
    const record = fs.readFileSync(path.join(vendor, 'VENDORED.txt'), 'utf8');
    const listed = new Map([...record.matchAll(/^\s+([0-9a-f]{64})\s+(\S+\.mjs)$/gm)].map((m) => [m[2], m[1]]));
    const inputs = new Set(Object.values(bundles).flat());
    for (const name of inputs) {
        const actual = sha(fs.readFileSync(path.join(vendor, name)));
        if (listed.get(name) !== actual) {
            console.error(`${name}: sha256 ${actual} is not the one VENDORED.txt records (${listed.get(name) || 'none'})`);
            stale = true;
        }
    }
}
for (const [name, sources] of Object.entries(bundles)) {
    const output = path.join(vendor, name);
    const bundle = build(sources);
    if (process.argv.includes('--check')) {
        const current = fs.existsSync(output) ? fs.readFileSync(output, 'utf8') : '';
        if (current !== bundle) {
            console.error(`${name} is out of date (on disk ${sha(current)}, built ${sha(bundle)})`);
            stale = true;
        } else {
            console.log(`${name} matches its sources (${sha(bundle)})`);
        }
    } else {
        fs.writeFileSync(output, bundle);
        console.log(`wrote ${path.relative(process.cwd(), output)} (${sha(bundle)})`);
    }
}
if (stale)
    process.exit(1);
