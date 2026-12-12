// |jit-test| module; skip-if: !getBuildConfiguration("source-phase-imports") || !wasmIsSupported() || getBuildConfiguration("release_or_beta") || !wasmComponentsEnabled(); --enable-source-phase-imports; --enable-wasm-esm-integration; -P wasm_components

// The module source of a wasm component is a WebAssembly.Component.

import source component from "component-exports.wasm";

const AbstractModuleSource = getAbstractModuleSource();
assertEq(component instanceof WebAssembly.Component, true);
assertEq(component instanceof AbstractModuleSource, true);
assertEq(Object.getPrototypeOf(WebAssembly.Component), AbstractModuleSource);

const getSourceKind = Object.getOwnPropertyDescriptor(
  AbstractModuleSource.prototype, Symbol.toStringTag).get;
assertEq(getSourceKind.call(component), "WebAssembly.Component");

const { exports } = new WebAssembly.ComponentInstance(component);
assertEq(exports.add(1, 2), 3);

assertEq(await import.source("component-exports.wasm"), component);
