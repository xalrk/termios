#!/usr/bin/env python3
"""Write a synthetic ES module of about MIB MiB for parse-heavy profiling.

The module mixes the constructs a bundled command-line program contains:
plain and arrow functions, classes, object and array literals, template
strings, regular expressions, switch statements and closures. Only a small
part runs at import time, so loading it is dominated by scanning, parsing and
(depending on the engine flags) bytecode generation.

Usage: gen-bundle.py OUT MIB
"""
import sys


def chunk(n):
    a, b, c = n % 97 + 1, n % 13 + 3, n % 7
    return f"""
export function f{n}(a, b, opts = {{}}) {{
  const x = a * {a} + (b | 0);
  let s = 0;
  for (let k = 0; k < (x & 7); k++) s = (s + k * {b}) ^ x;
  if (opts.verbose) console.log(`f{n}: ${{a}} ${{b}} -> ${{s}}`);
  const o = {{ id: {n}, name: 'fn{n}', tags: ['t{n % 5}', 't{n % 11}'], v: s, nested: {{ deep: [{a}, {b}, {c}] }} }};
  switch (o.tags[0]) {{
    case 't0': return o.v + 1;
    case 't1': return o.v * 2;
    case 't2': return (o.v >>> 1) | 0;
    default: return (o.v + o.tags.length + o.name.length) | 0;
  }}
}}
export class C{n} extends Base {{
  #priv = {n};
  static kind = 'C{n}';
  constructor(x, y) {{ super(x); this.y = y ?? {c}; this.cache = new Map(); }}
  get value() {{ return this.#priv + this.y; }}
  method{c}(list) {{ return list.filter((v) => v % {b} === 0).map((v, i) => ({{ v, i, k: `k${{v}}` }})); }}
  async load(path) {{ try {{ return await fetchLike(path, {{ retries: {c} }}); }} catch (e) {{ return null; }} }}
  *iter() {{ for (const [k, v] of this.cache) yield [k, v * {a}]; }}
}}
const re{n} = /^(?:[a-z]{{{c + 1}}}|\\d+)-(?<tag>t{n % 11})$/u;
export const table{n} = Object.freeze({{
  key: 'entry-{n}', weight: {a}.{b}, enabled: {str(n % 2 == 0).lower()},
  list: [{', '.join(str((n * 31 + i) % 1009) for i in range(12))}],
  match: (s) => re{n}.test(s),
  render: ({{ title = 'T{n}', items = [] }} = {{}}) => `<ul title="${{title}}">${{items.map((i) => `<li>${{i}}</li>`).join('')}}</ul>`,
}});
registry.push(['f{n}', f{n}, C{n}, table{n}]);
"""


def main():
    if len(sys.argv) != 3:
        sys.exit("usage: gen-bundle.py OUT MIB")
    out, mib = sys.argv[1], float(sys.argv[2])
    target = int(mib * 1024 * 1024)
    head = (
        "// Synthetic bundle for parse-heavy profiling.\n"
        "class Base { constructor(x) { this.x = x; } }\n"
        "const fetchLike = async (p, o) => ({ p, o });\n"
        "export const registry = [];\n"
    )
    size = 0
    n = 0
    with open(out, "w") as f:
        f.write(head)
        size += len(head)
        while size < target:
            text = chunk(n)
            f.write(text)
            size += len(text)
            n += 1
        tail = f"export const count = registry.length; // {n} chunks\n"
        f.write(tail)
    print(f"{out}: {size + len(tail)} bytes, {n} chunks")


if __name__ == "__main__":
    main()
