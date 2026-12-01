// Worker threads doing CPU work and exchanging messages, with an Atomics
// counter in shared memory. Works in Node and Bun. Usage: workers.js N ROUNDS
const { Worker, isMainThread, parentPort, workerData } = require('node:worker_threads');

function work(rounds, shared) {
    let acc = 0;
    for (let r = 0; r < rounds; r++) {
        const m = new Map();
        for (let i = 0; i < 300; i++) m.set(i, (i * 2654435761 + r) >>> 0);
        let s = 0;
        for (const v of m.values()) s = (s + (v % 1009)) | 0;
        const a = Array.from({ length: 400 }, (_, i) => (i * 31 + r) % 397).sort((x, y) => x - y);
        acc = (acc + s + a[200]) | 0;
        Atomics.add(shared, 0, 1);
    }
    return acc;
}

if (isMainThread) {
    const n = Number(process.argv[2] || 4);
    const rounds = Number(process.argv[3] || 200);
    const shared = new Int32Array(new SharedArrayBuffer(4));
    let done = 0;
    let total = 0;
    for (let i = 0; i < n; i++) {
        const w = new Worker(__filename, { workerData: { rounds, shared } });
        w.on('message', (v) => {
            total = (total + v) | 0;
            if (++done === n) console.log(n, rounds, Atomics.load(shared, 0), total);
        });
        w.on('error', (e) => { console.error(e); process.exit(2); });
    }
} else {
    parentPort.postMessage(work(workerData.rounds, workerData.shared));
}
