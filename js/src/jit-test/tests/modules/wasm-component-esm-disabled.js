// |jit-test| module; skip-if: !wasmIsSupported() || getBuildConfiguration("release_or_beta"); --enable-wasm-esm-integration

// Without components, the bytes of a component are compiled as a module, which
// fails.

let error = null;
try {
  await import("component-exports.wasm");
} catch (e) {
  error = e;
}
assertEq(error instanceof WebAssembly.CompileError, true);
