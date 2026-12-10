// |jit-test| skip-if: !wasmComponentsEnabled()

// The `wasm:js/init` export is called once, after the exports object is
// complete and before the instance is returned.
function initComponent(initBody) {
  return new WebAssembly.Component(wasmTextToBinary(`(component
    (import "log" (func $log (param "msg" u32)))
    (core func $log' (canon lower (func $log)))
    (core module $m
      (import "" "log" (func $log (param i32)))
      (func (export "init") ${initBody})
      (func (export "f") (call $log (i32.const 2))))
    (core instance $m (instantiate $m (with "" (instance
      (export "log" (func $log'))))))
    (func $init (canon lift (core func $m "init")))
    (func $f (canon lift (core func $m "f")))
    (export "init" (external-id "wasm:js/init") (func $init))
    (export "f" (func $f))
  )`));
}

{
  const log = [];
  const { exports } = new WebAssembly.ComponentInstance(
    initComponent(`(call $log (i32.const 1))`), { log: (x) => log.push(x) });
  assertDeepEq(log, [1]);
  assertEq(typeof exports["wasm:js/init"], "function");
  exports.f();
  assertDeepEq(log, [1, 2]);
}

// A trap or exception during init fails instantiation.
assertErrorMessage(
  () => new WebAssembly.ComponentInstance(initComponent(`unreachable`),
                                          { log() {} }),
  WebAssembly.RuntimeError, /unreachable/);
assertErrorMessage(
  () => new WebAssembly.ComponentInstance(
    initComponent(`(call $log (i32.const 1))`),
    { log() { throw new Error("from init"); } }),
  WebAssembly.RuntimeError, /exception thrown by a component function import/);

// Only the exact `wasm:js/init` name is called.
for (const [name, externalId] of [["init", ""],
                                  ["init", `(external-id "wasm:js/init2")`],
                                  ["init", `(external-id "init")`]]) {
  const component = new WebAssembly.Component(wasmTextToBinary(`(component
    (core module $m (func (export "init") unreachable))
    (core instance $m (instantiate $m))
    (func $init (canon lift (core func $m "init")))
    (export "${name}" ${externalId} (func $init))
  )`));
  new WebAssembly.ComponentInstance(component, {});
}

// A `wasm:js/init` export that isn't callable fails instantiation.
{
  const component = new WebAssembly.Component(wasmTextToBinary(`(component
    (core module $m)
    (export "m" (external-id "wasm:js/init") (core module $m))
  )`));
  assertErrorMessage(() => new WebAssembly.ComponentInstance(component, {}),
                     TypeError, /not a function/);
}
