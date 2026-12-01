// CPU-bound JavaScript: recursion, property access, sorting, Map, strings,
// closures and typed arrays. Usage: cpu.js ROUNDS. Prints a checksum.
const rounds = Number(process.argv[2] || 50);

function fib(k) {
    return k < 2 ? k : fib(k - 1) + fib(k - 2);
}

class Vec {
    constructor(x, y) { this.x = x; this.y = y; }
    add(o) { return new Vec(this.x + o.x, this.y + o.y); }
    dot(o) { return this.x * o.x + this.y * o.y; }
}

let acc = 0;
for (let r = 0; r < rounds; r++) {
    acc = (acc + fib(16)) | 0;

    const arr = new Array(1500);
    for (let i = 0; i < arr.length; i++) arr[i] = (i * 7919 + r) % 2003;
    arr.sort((a, b) => a - b);
    acc = (acc + arr[750]) | 0;

    const map = new Map();
    for (let i = 0; i < 400; i++) map.set('k' + i, i * r);
    acc = (acc + map.get('k200')) | 0;

    let s = '';
    for (let i = 0; i < 300; i++) s += String.fromCharCode(97 + ((i + r) % 26));
    acc = (acc + s.charCodeAt(r % 300)) | 0;

    let v = new Vec(1, 2);
    for (let i = 0; i < 500; i++) v = v.add(new Vec(i & 3, r & 1));
    acc = (acc + v.dot(new Vec(1, 1))) | 0;

    const f64 = new Float64Array(800);
    for (let i = 0; i < f64.length; i++) f64[i] = Math.sqrt(i + r);
    acc = (acc + (f64[799] | 0)) | 0;

    const words = s.match(/[a-m]+/g) || [];
    acc = (acc + words.length + JSON.stringify({ r, n: words.length }).length) | 0;
}
console.log(rounds, acc);
