export class Stack<T> implements Iterable<T> {
  private items: T[] = [];

  push(...values: T[]): this {
    this.items.push(...values);
    return this;
  }

  pop(): T | undefined {
    return this.items.pop();
  }

  get size(): number {
    return this.items.length;
  }

  *[Symbol.iterator](): Iterator<T> {
    for (let i = this.items.length - 1; i >= 0; i--) yield this.items[i]!;
  }
}
