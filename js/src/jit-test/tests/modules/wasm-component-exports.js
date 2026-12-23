// |jit-test| module; skip-if: !wasmIsSupported() || getBuildConfiguration("release_or_beta") || !wasmComponentsEnabled(); --enable-wasm-esm-integration; -P wasm_components

// The bindings of a wasm component's module namespace are the properties of
// its exports object, except for accessors. There is no default export.

import { add, getAnswer, Counter } from "component-exports.wasm";
import * as ns from "component-exports.wasm";
import { addViaComponent } from "imports-component.wasm";

load(libdir + "asserts.js");

assertEq(add(3, 4), 7);
assertEq(getAnswer(), 42);
assertEq(ns["Renamed Export"](), 42);
assertDeepEq(Reflect.ownKeys(ns),
             ["Counter", "Renamed Export", "add", "getAnswer",
              Symbol.toStringTag]);

const counter = new Counter(5);
assertEq(counter instanceof Counter, true);
assertEq(counter.value(), 5);

// Every import of the component shares one instance.
const dynamicNs = await import("component-exports.wasm");
assertEq(dynamicNs, ns);
assertEq(dynamicNs.Counter, Counter);

// A core module imports a function export of a component as a JS function.
assertEq(addViaComponent(5, 6), 11);
