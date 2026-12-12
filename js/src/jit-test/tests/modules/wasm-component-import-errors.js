// |jit-test| module; skip-if: !wasmIsSupported() || getBuildConfiguration("release_or_beta") || !wasmComponentsEnabled(); --enable-wasm-esm-integration; -P wasm_components

// Errors from linking and evaluating the imports of a wasm component.

load(libdir + "asserts.js");

// Each case loads the component afresh, through a new module that re-exports
// it.
let caseCount = 0;
function registerImports({
  double = "export default x => x * 2;",
  ops = "export function triple(x) { return x * 3; }",
  counter = "export default class Counter { get() { return 0; } }",
} = {}) {
  clearModules();
  registerModule("double", parseModule(double));
  registerModule("test:math/ops", parseModule(ops));
  registerModule("Counter", parseModule(counter));
  const specifier = `case-${caseCount++}`;
  registerModule(specifier,
                 parseModule(`export * from "component-imports.wasm";`));
  return specifier;
}

async function importError(specifier) {
  try {
    await import(specifier);
  } catch (e) {
    return e;
  }
  throw new Error("import should have failed");
}

globalThis.componentEsmOffset = () => 0;

// A missing default export is a link error.
let e = await importError(
  registerImports({ double: "export const notDefault = 1;" }));
assertEq(e instanceof SyntaxError, true);
assertEq(/default/.test(e.message), true);

// A missing export of an instance is a link error.
e = await importError(registerImports({ ops: "export const notTriple = 1;" }));
assertEq(e instanceof SyntaxError, true);
assertEq(/triple/.test(e.message), true);

// A binding that is uninitialized when the component is evaluated, as in a
// cycle, is a reference error.
registerImports({
  double: `import "component-imports.wasm"; export default x => x * 2;`,
});
e = await importError("double");
assertEq(e instanceof ReferenceError, true);

// Values are read like those of an imports object of the JS-API.
e = await importError(registerImports({ counter: "export default 1;" }));
assertEq(e instanceof WebAssembly.LinkError, true);

const { compute } =
  await import(registerImports({ ops: "export const triple = 1;" }));
assertThrowsInstanceOf(() => compute(1), WebAssembly.RuntimeError);
