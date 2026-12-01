declare namespace JSX {
  interface IntrinsicElements {
    div: { id?: string };
  }
}
declare function h(tag: string, props: object | null, ...children: unknown[]): unknown;

export const view = <div id={42}>text</div>;
