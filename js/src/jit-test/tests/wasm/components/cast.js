// |jit-test| skip-if: !wasmComponentsEnabled()

// The web preview 2 convention of casts, which are functions imported from
// `wasm:js/cast` that take a borrow of a host resource type and return an own
// of another.

const enabled = { builtins: ["js/cast"] };

// Each export takes a borrow and returns what the cast of the same name
// returns. A fallible cast's result is returned as is, so an err throws a
// ComponentError.
function castComponent({ importName = `"wasm:js/cast"`, options = enabled } = {}) {
  return new WebAssembly.Component(wasmTextToBinary(`(component
    (import "base" (type $base (sub resource)))
    (import "derived" (type $derived (sub resource)))
    (import ${importName} (instance $cast
      (export "to-derived" (func (param "x" (borrow $base)) (result (own $derived))))
      (export "try-to-derived" (func (param "x" (borrow $base))
        (result (result (own $derived)))))
      (export "to-base" (func (param "x" (borrow $derived)) (result (own $base))))))
    (alias export $cast "to-derived" (func $to-derived))
    (alias export $cast "try-to-derived" (func $try-to-derived))
    (alias export $cast "to-base" (func $to-base))

    (core module $Mem (memory (export "mem") 1))
    (core instance $mem (instantiate $Mem))
    (core func $to-derived' (canon lower (func $to-derived)))
    (core func $try-to-derived' (canon lower (func $try-to-derived)
      (memory (core memory $mem "mem"))))
    (core func $to-base' (canon lower (func $to-base)))
    (core func $drop-base (canon resource.drop $base))
    (core func $drop-derived (canon resource.drop $derived))
    (core module $M
      (import "" "to-derived" (func $to-derived (param i32) (result i32)))
      (import "" "try-to-derived" (func $try-to-derived (param i32 i32)))
      (import "" "to-base" (func $to-base (param i32) (result i32)))
      (import "" "drop-base" (func $drop-base (param i32)))
      (import "" "drop-derived" (func $drop-derived (param i32)))
      (func (export "to-derived") (param i32) (result i32)
        (call $to-derived (local.get 0))
        (call $drop-base (local.get 0)))
      (func (export "try-to-derived") (param i32) (result i32)
        (call $try-to-derived (local.get 0) (i32.const 8))
        (call $drop-base (local.get 0))
        (i32.const 8))
      (func (export "to-base") (param i32) (result i32)
        (call $to-base (local.get 0))
        (call $drop-derived (local.get 0))))
    (core instance $m (instantiate $M (with "" (instance
      (export "to-derived" (func $to-derived'))
      (export "try-to-derived" (func $try-to-derived'))
      (export "to-base" (func $to-base'))
      (export "drop-base" (func $drop-base))
      (export "drop-derived" (func $drop-derived))))))

    (func (export "to-derived") (param "x" (borrow $base)) (result (own $derived))
      (canon lift (core func $m "to-derived")))
    (func (export "try-to-derived") (param "x" (borrow $base))
      (result (result (own $derived)))
      (canon lift (core func $m "try-to-derived") (memory (core memory $mem "mem"))))
    (func (export "to-base") (param "x" (borrow $derived)) (result (own $base))
      (canon lift (core func $m "to-base")))
  )`), options);
}

class Base {}
class Derived extends Base {}

function instantiate(component = castComponent()) {
  return new WebAssembly.ComponentInstance(component, { Base, Derived }).exports;
}

// Casts return their argument when it passes the brand check of the result
// type.
{
  const { toDerived, tryToDerived, toBase } = instantiate();
  const d = new Derived();
  assertEq(toDerived(d), d);
  assertEq(tryToDerived(d), d);
  assertEq(toBase(d), d);
}

// A bad infallible cast traps.
{
  const { toDerived, toBase } = instantiate();
  assertErrorMessage(() => toDerived(new Base()), WebAssembly.RuntimeError,
                     /exception thrown by a component function import/);
  assertErrorMessage(() => toBase(new Derived()), WebAssembly.RuntimeError, /locked down/);
}

// A bad fallible cast returns an err without a payload, and doesn't trap.
{
  const { tryToDerived, toBase } = instantiate();
  for (let i = 0; i < 2; i++) {
    try {
      tryToDerived(new Base());
      assertEq(true, false);
    } catch (e) {
      assertEq(e instanceof WebAssembly.ComponentError, true);
      assertEq(e.data, undefined);
    }
  }
  const d = new Derived();
  assertEq(toBase(d), d);
}

// The cast checks the brand of the result type, which ignores a later
// Symbol.hasInstance for classes.
{
  const { tryToDerived } = instantiate();
  const fake = Object.create(Derived.prototype);
  assertEq(tryToDerived(fake), fake);
  Object.defineProperty(Derived, Symbol.hasInstance, { value: () => true, configurable: true });
  assertThrowsInstanceOf(() => tryToDerived(new Base()), WebAssembly.ComponentError);
  delete Derived[Symbol.hasInstance];
}

// An external-id naming the builtin resolves to it.
{
  const { toDerived } = instantiate(castComponent({
    importName: `"casts" (external-id "wasm:js/cast")`,
  }));
  const d = new Derived();
  assertEq(toDerived(d), d);
}

// Without the builtin, `wasm:js/cast` is read from the imports object.
assertErrorMessage(() => instantiate(castComponent({ options: {} })),
                   WebAssembly.LinkError, /wasm:js\/cast/);

// `wasm:js/cast` can only export casts from a borrow of a host resource type
// to an own of one, or a result of an own with no error type.
for (const exp of [
  `(export "c" (func (param "x" (own $base)) (result (own $base))))`,
  `(export "c" (func (param "x" (borrow $base))))`,
  `(export "c" (func (param "x" (borrow $base)) (result u32)))`,
  `(export "c" (func (param "x" (borrow $base)) (result (result))))`,
  `(export "c" (func (param "x" (borrow $base)) (result (result (own $base) (error u32)))))`,
  `(export "c" (func (param "x" (borrow $base)) (result (result (error (own $base))))))`,
  `(export "c" (func (param "x" (borrow $base)) (param "y" u32) (result (own $base))))`,
  `(export "c" (func (param "x" u32) (result (own $base))))`,
  `(export "c" (type (sub resource)))`,
]) {
  const component = new WebAssembly.Component(wasmTextToBinary(`(component
    (import "base" (type $base (sub resource)))
    (import "wasm:js/cast" (instance ${exp}))
  )`), enabled);
  assertErrorMessage(() => instantiate(component), TypeError, /'c' is not a cast/);
}

// The resource types must be imported from the host.
{
  const component = new WebAssembly.Component(wasmTextToBinary(`(component
    (import "base" (type $base (sub resource)))
    (import "wasm:js/cast" (instance
      (export "local" (type $local (sub resource)))
      (export "c" (func (param "x" (borrow $base)) (result (own $local))))))
  )`), enabled);
  assertErrorMessage(() => instantiate(component), TypeError, /'local' is not a cast/);
}
