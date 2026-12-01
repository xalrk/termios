// Module loading: import a large generated bundle (see bench.py bundle) so
// that reading and parsing the source dominates, then call a few exports.
// Usage: load.mjs [BUNDLE_PATH]
import { pathToFileURL } from 'node:url';

const path = process.argv[2] || new URL('./bundle.mjs', import.meta.url).pathname;
const mod = await import(pathToFileURL(path).href);
let acc = 0;
for (let i = 0; i < mod.count; i += 1000) acc = (acc + mod['f' + i](i, 1)) | 0;
console.log(mod.count, acc);
