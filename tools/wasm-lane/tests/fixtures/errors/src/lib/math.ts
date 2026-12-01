export function clamp(value: number, low: number, high: number): number {
  if (value < low) return low;
  if (value > high) return high;
}

export function mean(values: number[]) {
  const unused = values.length;
  return values.reduce((a, b) => a + b) / values.length;
}
