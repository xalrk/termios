export type Pair = readonly [number, number];
export const sum = ([a, b]: Pair): number => a + b;
export enum Mode {
  Fast = "fast",
  Exact = "exact",
}
export const unused = (): Mode => Mode.Exact;
