// |jit-test| skip-if: !wasmComponentsEnabled()

// The wasm:js/global builtin.

const enabled = { builtins: ["js/global"] };

function loggingImports(target, log) {
  return new Proxy(target, {
    get(t, key, r) {
      log.push(key);
      return Reflect.get(t, key, r);
    },
  });
}

function echoBytes() {
  return wasmTextToBinary(`(component
    (import "wasm:js/global" (instance $g
      (export "component-test-echo" (func (param "x" u32) (result u32)))))
    (alias export $g "component-test-echo" (func $echo))
    (core func $echo' (canon lower (func $echo)))
    (core module $m
      (import "" "echo" (func $echo (param i32) (result i32)))
      (func (export "roundtrip") (param i32) (result i32) (call $echo (local.get 0))))
    (core instance $m (instantiate $m (with "" (instance (export "echo" (func $echo'))))))
    (func (export "roundtrip") (param "x" u32) (result u32)
      (canon lift (core func $m "roundtrip")))
  )`);
}
const bytes = echoBytes();

function roundtrip(imports, options) {
  const component = new WebAssembly.Component(bytes, options);
  return new WebAssembly.ComponentInstance(component, imports).exports.roundtrip;
}

globalThis.componentTestEcho = x => x + 100;

// When enabled, wasm:js/global resolves to globalThis without an imports object,
// and the imports object is never read.
{
  assertEq(roundtrip(undefined, enabled)(1), 101);
  const log = [];
  assertEq(roundtrip(loggingImports({}, log), enabled)(2), 102);
  assertDeepEq(log, []);
}

// When disabled, wasm:js/global is an ordinary import read with one Get.
{
  assertEq(roundtrip({ "wasm:js/global": globalThis })(3), 103);
  const log = [];
  const imports = { "wasm:js/global": { componentTestEcho: x => x + 200 } };
  assertEq(roundtrip(loggingImports(imports, log))(4), 204);
  assertDeepEq(log, ["wasm:js/global"]);
  assertErrorMessage(() => roundtrip(), TypeError, /must be an object/);
  assertErrorMessage(() => roundtrip({}), WebAssembly.LinkError, /is not a Object/);
}

// Builtin names are exact and unknown names are ignored.
for (const builtins of [["bogus"], ["wasm:js/global"], ["js/Global"], ["js"], ["js/"],
                        ["js/global/"], ["js-global", "global"], []]) {
  assertErrorMessage(() => roundtrip({}, { builtins }), WebAssembly.LinkError,
                     /is not a Object/);
}
for (const builtins of [["bogus", "js/global"],
                        new Set(["js/global"]), (function*() { yield "js/global"; })()]) {
  assertEq(roundtrip(undefined, { builtins })(5), 105);
}

// Builtin names are converted to a primitive once.
{
  let conversions = 0;
  const name = { toString() { conversions++; return "js/global"; } };
  assertEq(roundtrip(undefined, { builtins: [name] })(6), 106);
  assertEq(conversions, 1);
}

// Globals are read when instantiating.
{
  const saved = globalThis.componentTestEcho;
  globalThis.componentTestEcho = x => x + 300;
  const f = roundtrip(undefined, enabled);
  globalThis.componentTestEcho = saved;
  assertEq(f(1), 301);
}

// Enabled builtins are a property of the Component, and carry over from every
// way of compiling one. The imports object cannot override them.
{
  const override = { "wasm:js/global": { componentTestEcho: x => x + 900 } };
  const component = new WebAssembly.Component(bytes, enabled);
  assertEq(new WebAssembly.ComponentInstance(component).exports.roundtrip(1), 101);
  assertEq(new WebAssembly.ComponentInstance(component, override).exports.roundtrip(1), 101);

  let instances = [];
  WebAssembly.instantiate(component).then(i => instances.push(i));
  WebAssembly.compile(bytes, enabled)
    .then(c => instances.push(new WebAssembly.ComponentInstance(c)));
  WebAssembly.instantiate(bytes, undefined, enabled)
    .then(({ instance }) => instances.push(instance));
  drainJobQueue();
  assertEq(instances.length, 3);
  for (const instance of instances) {
    assertEq(instance.exports.roundtrip(2), 102);
  }
}
{
  const component = new WebAssembly.Component(bytes);
  assertThrowsInstanceOf(() => new WebAssembly.ComponentInstance(component), TypeError);
  assertThrowsInstanceOf(() => new WebAssembly.ComponentInstance(component, {}),
                         WebAssembly.LinkError);
  let errors = [];
  WebAssembly.instantiate(component).catch(e => errors.push(e));
  WebAssembly.instantiate(component, {}).catch(e => errors.push(e));
  drainJobQueue();
  assertEq(Object.getPrototypeOf(errors[0]), TypeError.prototype);
  assertEq(Object.getPrototypeOf(errors[1]), WebAssembly.LinkError.prototype);
}

// A missing or non-callable global links a function that traps when called.
for (const value of [undefined, 42]) {
  const saved = globalThis.componentTestEcho;
  globalThis.componentTestEcho = value;
  const f = roundtrip(undefined, enabled);
  globalThis.componentTestEcho = saved;
  assertThrowsInstanceOf(() => f(1), WebAssembly.RuntimeError);
}
