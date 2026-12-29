import { area, type Shape } from "./shapes";
import { Stack } from "./stack";

const shapes = new Stack<Shape>().push(
  { kind: "circle", radius: 2 },
  { kind: "rect", width: 3, height: 4 },
);

export async function total(): Promise<number> {
  let sum = 0;
  for (const shape of shapes) sum += area(shape);
  return sum;
}

export const byKind = Object.groupBy([...shapes], (s) => s.kind);
