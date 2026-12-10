// |jit-test| skip-if: !wasmComponentsEnabled()

function instantiate(text, imports) {
  return new WebAssembly.ComponentInstance(
    new WebAssembly.Component(wasmTextToBinary(text)), imports);
}

function assertExportsObject(exports, keys) {
  assertEq(typeof exports, "object");
  assertEq(Object.getPrototypeOf(exports), null);
  assertEq(Object.isFrozen(exports), true);
  assertDeepEq(Reflect.ownKeys(exports), keys);
  for (const key of keys) {
    const desc = Object.getOwnPropertyDescriptor(exports, key);
    assertEq(desc.enumerable, true);
    assertEq(desc.configurable, false);
    assertEq(desc.writable, false);
  }
}

// Exports of different sorts, interleaved.
const mixed = `(component
  (core module $Inner (func (export "add") (param i32 i32) (result i32)
    (i32.add (local.get 0) (local.get 1))))
  (core module $M (func (export "f") (result i32) (i32.const 42)))
  (core instance $m (instantiate $M))
  (func $f (result u32) (canon lift (core func $m "f")))
  (export "zeta" (func $f))
  (export "inner-module" (core module $Inner))
  (export "test:pkg/iface@1.2.3" (core module $M))
  (export "alpha-beta" (func $f))
)`;
const mixedKeys = ["zeta", "innerModule", "test:pkg/iface@1.2.3", "alphaBeta"];

{
  const instance = instantiate(mixed);
  assertEq(instance.exports, instance.exports);
  const exports = instance.exports;
  assertExportsObject(exports, mixedKeys);
  assertEq(exports.zeta(), 42);
  assertEq(exports.alphaBeta(), 42);
  assertEq(Object.getPrototypeOf(exports.innerModule), WebAssembly.Module.prototype);
  assertEq(Object.getPrototypeOf(exports["test:pkg/iface@1.2.3"]), WebAssembly.Module.prototype);

  assertThrowsInstanceOf(() => { "use strict"; exports.zeta = 1; }, TypeError);
  assertThrowsInstanceOf(() => { "use strict"; exports.extra = 1; }, TypeError);
  assertThrowsInstanceOf(() => { "use strict"; delete exports.zeta; }, TypeError);
  assertThrowsInstanceOf(() => Object.defineProperty(exports, "zeta", { value: 1 }), TypeError);
  assertThrowsInstanceOf(() => Object.setPrototypeOf(exports, {}), TypeError);
  assertDeepEq(Reflect.ownKeys(exports), mixedKeys);
}

// Every instantiation gets fresh export definitions.
{
  const component = new WebAssembly.Component(wasmTextToBinary(mixed));
  const a = new WebAssembly.ComponentInstance(component).exports;
  const b = new WebAssembly.ComponentInstance(component).exports;
  assertEq(a !== b, true);
  for (const key of mixedKeys) {
    assertEq(a[key] !== b[key], true);
  }
}

// No exports, or only exports without a JS definition, give an empty frozen
// object.
assertExportsObject(instantiate(`(component)`).exports, []);
assertExportsObject(instantiate(`(component
  (core module $M (func (export "f")))
  (core instance $m (instantiate $M))
)`).exports, []);
assertExportsObject(instantiate(`(component
  (type $rec (record (field "a" u32)))
  (export "t" (type $rec))
)`).exports, []);

// Function exports are keyed by their camelCase name.
assertExportsObject(instantiate(`(component
  (core module $M
    (func (export "nullary"))
    (func (export "ternary") (param i32 i32 i32) (result i32)
      (i32.add (i32.add (local.get 0) (local.get 1)) (local.get 2))))
  (core instance $m (instantiate $M))
  (func $nullary (canon lift (core func $m "nullary")))
  (func $ternary (param "a" u32) (param "b" u32) (param "c" u32) (result u32)
    (canon lift (core func $m "ternary")))
  (export "nullary" (func $nullary))
  (export "sum-3" (func $ternary))
)`).exports, ["nullary", "sum3"]);

// Core module exports are WebAssembly.Module objects.
{
  const component = new WebAssembly.Component(wasmTextToBinary(`(component
    (core module $Adder
      (memory (export "mem") 1)
      (func (export "add") (param i32 i32) (result i32)
        (i32.add (local.get 0) (local.get 1))))
    (core module $Importer
      (import "env" "cb" (func $cb (result i32)))
      (func (export "run") (result i32) (call $cb)))
    (export "adder" (core module $Adder))
    (export "my-importer" (core module $Importer))
  )`));
  const exports = new WebAssembly.ComponentInstance(component).exports;
  assertExportsObject(exports, ["adder", "myImporter"]);
  assertEq(Object.getPrototypeOf(exports.adder), WebAssembly.Module.prototype);
  assertEq(Object.isExtensible(exports.adder), true);
  assertDeepEq(WebAssembly.Module.exports(exports.adder).map(({ name, kind }) => [name, kind]),
               [["mem", "memory"], ["add", "function"]]);
  assertDeepEq(WebAssembly.Module.imports(exports.myImporter)
                 .map(({ module, name, kind }) => [module, name, kind]),
               [["env", "cb", "function"]]);
  assertEq(exports.adder, exports.adder);
  assertEq(new WebAssembly.ComponentInstance(component).exports.adder !== exports.adder, true);
}

// NEW-SPEC
// Exported imported resource types are a LinkError, checked after reading the
// imports and before instantiating any core instance.
{
  const exportsType = `(component
    (import "r" (type $r (sub resource)))
    (export "r2" (type $r))
  )`;
  assertErrorMessage(() => instantiate(exportsType, { R: class {} }),
                     WebAssembly.LinkError,
                     /exporting imported resource types is not supported yet/);

  const beforeStart = `(component
    (import "f" (func))
    (import "r" (type $r (sub resource)))
    (core module $M (func $start unreachable) (start $start))
    (core instance (instantiate $M))
    (export "r2" (type $r))
  )`;
  assertThrowsInstanceOf(() => instantiate(beforeStart, { f() {}, R: class {} }),
                         WebAssembly.LinkError);

  const importError = new Error("import read");
  assertThrowsValue(() => instantiate(beforeStart, { get f() { throw importError; }, R: class {} }),
                    importError);
}
