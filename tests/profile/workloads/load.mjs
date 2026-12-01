// Import a large generated module and report how long the import took.
// Usage: load.mjs PATH
const path = process.argv[2] || '/bench/bundle.mjs';
const start = performance.now();
const mod = await import(path);
const ms = performance.now() - start;
console.log(`exports=${Object.keys(mod).length} registry=${mod.count} import_ms=${ms.toFixed(0)}`);
