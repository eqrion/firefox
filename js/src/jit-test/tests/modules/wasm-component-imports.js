// |jit-test| module; skip-if: !wasmIsSupported() || getBuildConfiguration("release_or_beta") || !wasmComponentsEnabled(); --enable-wasm-esm-integration; -P wasm_components

// A wasm component imports the default export of a module for a function or
// resource type import, and a named import for each export of an instance
// import. Builtin imports and the functions of an imported resource type are
// not imported from a module.

registerModule("double", parseModule("export default x => x * 2;"));
registerModule("test:math/ops",
               parseModule("export function triple(x) { return x * 3; }"));
registerModule("Counter", parseModule(`
  export default class Counter {
    constructor(value) { this.value = value; }
    get() { return this.value; }
  }`));
globalThis.componentEsmOffset = () => 1000;

const { compute, make, read } = await import("component-imports.wasm");

// double(2) + triple(2) + fun(2, 2) + componentEsmOffset()
assertEq(compute(2), 1014);

const { default: Counter } = await import("Counter");
const counter = make(7);
assertEq(counter instanceof Counter, true);
assertEq(read(counter), 7);
assertEq(read(new Counter(8)), 8);
