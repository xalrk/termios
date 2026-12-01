// JSON parse/stringify of a generated document of a few MB.
// Usage: json.js ITEMS (40000 items is about 4.6 MB of JSON).
const n = Number(process.argv[2] || 40000);

const items = [];
for (let i = 0; i < n; i++) {
    items.push({
        id: i,
        name: 'item-' + i,
        tags: ['a' + (i % 7), 'b' + (i % 13)],
        value: ((i * 7919) % 10007) / 7,
        nested: { ok: i % 2 === 0, depth: [i, i + 1, i + 2] },
    });
}

const text = JSON.stringify(items);
let total = 0;
for (let r = 0; r < 3; r++) {
    const back = JSON.parse(text);
    total += back.length + back[n - 1].nested.depth[2];
    total += JSON.stringify(back).length;
}
console.log(text.length, total);
