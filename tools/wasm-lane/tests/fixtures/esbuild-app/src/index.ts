import { pad } from "tiny-fmt";
import { sum, type Pair } from "./math";
import data from "./data.json";

export interface Row {
  label: string;
  values: Pair;
}

const rows: Row[] = data.rows.map((r) => ({ label: r.label, values: [r.a, r.b] }));

export function render(): string {
  return rows.map((r) => pad(r.label, 8) + String(sum(r.values))).join("\n");
}

console.log(render());
