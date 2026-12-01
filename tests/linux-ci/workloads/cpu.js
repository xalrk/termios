// CPU-bound micro-benchmark: recursion, sorting, Map, string building and
// typed arrays. Usage: cpu.js ROUNDS. Prints a checksum that must match
// between runs of the same runtime.
const rounds = Number(process.argv[2] || 100);

function fib(k) {
    return k < 2 ? k : fib(k - 1) + fib(k - 2);
}

let acc = 0;
for (let r = 0; r < rounds; r++) {
    acc = (acc + fib(18)) | 0;

    const arr = new Array(2000);
    for (let i = 0; i < arr.length; i++) arr[i] = (i * 7919 + r) % 2003;
    arr.sort((a, b) => a - b);
    acc = (acc + arr[1000]) | 0;

    const map = new Map();
    for (let i = 0; i < 500; i++) map.set('k' + i, i * r);
    acc = (acc + map.get('k250')) | 0;

    let s = '';
    for (let i = 0; i < 300; i++) s += String.fromCharCode(97 + ((i + r) % 26));
    acc = (acc + s.charCodeAt(r % 300)) | 0;

    const f64 = new Float64Array(1000);
    for (let i = 0; i < f64.length; i++) f64[i] = Math.sqrt(i + r);
    acc = (acc + (f64[999] | 0)) | 0;
}
console.log(rounds, acc);
