// |jit-test| skip-if: !wasmComponentsEnabled()

// Resources of resource types defined and exported by a component, whose JS
// values are guest resource objects of guest resource classes.

// $R's rep is the argument to its constructor, and its destructor calls
// `dropped` with the rep. `[method]r.lend` calls
// `lend` while the resource is borrowed.
function instantiate({ dropped = () => {}, lend = () => {} } = {}) {
  return new WebAssembly.ComponentInstance(
    new WebAssembly.Component(wasmTextToBinary(`(component
      (import "dropped" (func $dropped (param "rep" s32)))
      (import "lend" (func $lend))
      (core func $dropped' (canon lower (func $dropped)))
      (core func $lend' (canon lower (func $lend)))
      (core module $Dtor
        (import "" "dropped" (func $dropped (param i32)))
        (func (export "dtor") (param i32) (call $dropped (local.get 0))))
      (core instance $dtor (instantiate $Dtor
        (with "" (instance (export "dropped" (func $dropped'))))))
      (type $R (resource (rep i32) (dtor (core func $dtor "dtor"))))
      (type $NoCtor (resource (rep i32)))
      (core func $R.new (canon resource.new $R))
      (core func $R.rep (canon resource.rep $R))
      (core func $NoCtor.new (canon resource.new $NoCtor))
      (core func $NoCtor.rep (canon resource.rep $NoCtor))
      (core module $M
        (import "" "R.new" (func $R.new (param i32) (result i32)))
        (import "" "R.rep" (func $R.rep (param i32) (result i32)))
        (import "" "NoCtor.new" (func $NoCtor.new (param i32) (result i32)))
        (import "" "NoCtor.rep" (func $NoCtor.rep (param i32) (result i32)))
        (import "" "lend" (func $lend))
        (func (export "new") (param i32) (result i32) (call $R.new (local.get 0)))
        (func (export "rep") (param i32) (result i32) (local.get 0))
        (func (export "add") (param i32 i32) (result i32)
          (i32.add (local.get 0) (local.get 1)))
        (func (export "lend") (param i32) (result i32) (call $lend) (local.get 0))
        (func (export "take") (param i32) (result i32) (call $R.rep (local.get 0)))
        (func (export "no-ctor") (result i32) (call $NoCtor.new (i32.const 7)))
        (func (export "take-no-ctor") (param i32) (result i32)
          (call $NoCtor.rep (local.get 0))))
      (core instance $m (instantiate $M (with "" (instance
        (export "R.new" (func $R.new))
        (export "R.rep" (func $R.rep))
        (export "NoCtor.new" (func $NoCtor.new))
        (export "NoCtor.rep" (func $NoCtor.rep))
        (export "lend" (func $lend'))))))
      (export $R' "r" (type $R))
      (func (export "[constructor]r") (param "rep" s32) (result (own $R'))
        (canon lift (core func $m "new")))
      (func (export "[method]r.rep") (param "self" (borrow $R')) (result s32)
        (canon lift (core func $m "rep")))
      (func (export "[method]r.add") (param "self" (borrow $R')) (param "x" s32)
        (result s32)
        (canon lift (core func $m "add")))
      (func (export "[method]r.lend") (param "self" (borrow $R')) (result s32)
        (canon lift (core func $m "lend")))
      (func (export "[static]r.make") (param "rep" s32) (result (own $R'))
        (canon lift (core func $m "new")))
      (func (export "take") (param "r" (own $R')) (result s32)
        (canon lift (core func $m "take")))
      (export $NoCtor' "no-ctor" (type $NoCtor))
      (func (export "make-no-ctor") (result (own $NoCtor'))
        (canon lift (core func $m "no-ctor")))
      (func (export "take-no-ctor") (param "r" (own $NoCtor')) (result s32)
        (canon lift (core func $m "take-no-ctor")))
    )`)), { dropped, lend }).exports;
}

// The shape of a guest resource class.
{
  const exports = instantiate();
  const { R, NoCtor } = exports;
  assertDeepEq(Reflect.ownKeys(exports).sort(),
               ["NoCtor", "R", "makeNoCtor", "take", "takeNoCtor"]);
  assertEq(typeof R, "function");
  assertEq(R.name, "R");
  assertEq(R.length, 1);
  assertEq(NoCtor.length, 0);
  assertDeepEq(Object.getOwnPropertyDescriptor(R, "prototype"),
               { value: R.prototype, writable: false, enumerable: false, configurable: false });
  assertEq(Object.getPrototypeOf(R.prototype), Object.prototype);
  assertDeepEq(Reflect.ownKeys(R.prototype),
               ["constructor", "rep", "add", "lend", Symbol.toStringTag]);
  assertDeepEq(Reflect.ownKeys(R).sort(), ["length", "make", "name", "prototype"]);
  for (const cls of [R, NoCtor]) {
    assertEq(Object.isFrozen(cls), true);
    assertEq(Object.isFrozen(cls.prototype), true);
  }
  for (const key of ["constructor", "rep", "add", "lend"]) {
    assertEq(Object.getOwnPropertyDescriptor(R.prototype, key).enumerable, false);
  }
  assertEq(R.prototype.constructor, R);
  assertDeepEq(Object.getOwnPropertyDescriptor(R.prototype, Symbol.toStringTag),
               { value: "R", writable: false, enumerable: false, configurable: false });
  assertEq(R.prototype.rep.name, "rep");
  assertEq(R.prototype.rep.length, 0);
  assertEq(R.prototype.add.length, 1);
  assertEq(R.make.name, "make");
  assertEq(R.make.length, 1);
  assertEq(Object.getOwnPropertyDescriptor(R, "make").enumerable, false);
  assertEq(String(new R(1)), "[object R]");

  assertErrorMessage(() => R(1), TypeError, /must be invoked with 'new'/);
  assertErrorMessage(() => new NoCtor(), TypeError, /resource class has no constructor/);
  const n = exports.makeNoCtor();
  assertEq(n instanceof NoCtor, true);
  assertEq(Object.getPrototypeOf(n), NoCtor.prototype);
}

// A borrow passes the rep, and an own passes a handle to the component and
// detaches the object from its rep.
{
  const { R, take } = instantiate();
  for (const rep of [0, -1, 0x7fffffff, -0x80000000]) {
    const r = new R(rep);
    assertEq(r instanceof R, true);
    assertEq(r.rep(), rep);
    assertEq(r.add(1), (rep + 1) | 0);
    assertEq(take(r), rep);
    assertErrorMessage(() => r.rep(), TypeError, /dropped or passed/);
    assertErrorMessage(() => take(r), TypeError, /dropped or passed/);
  }
  const s = R.make(5);
  assertEq(Object.getPrototypeOf(s), R.prototype);
  assertEq(s.rep(), 5);
}

// An own of a resource type without a destructor is detached too.
{
  const { makeNoCtor, takeNoCtor } = instantiate();
  const n = makeNoCtor();
  assertEq(takeNoCtor(n), 7);
  assertErrorMessage(() => takeNoCtor(n), TypeError, /dropped or passed/);
}

// A method's receiver is converted like its first parameter.
{
  const { R } = instantiate();
  const r = new R(1);
  assertEq(R.prototype.rep.call(r), 1);
  for (const receiver of [undefined, {}, Object.create(R.prototype)]) {
    assertErrorMessage(() => R.prototype.rep.call(receiver), TypeError,
                       /not a resource of the expected type/);
  }
}

// [get] and [set] members become accessor properties of the prototype or class.
{
  const { R, take } = new WebAssembly.ComponentInstance(
    new WebAssembly.Component(wasmTextToBinary(`(component
      (type $R (resource (rep i32)))
      (core func $R.new (canon resource.new $R))
      (core module $M
        (import "" "R.new" (func $R.new (param i32) (result i32)))
        (global $x (mut i32) (i32.const 0))
        (global $count (mut i32) (i32.const 0))
        (func (export "new") (param i32) (result i32) (call $R.new (local.get 0)))
        (func (export "take") (param i32))
        (func (export "rep") (param i32) (result i32) (local.get 0))
        (func (export "get-x") (param i32) (result i32)
          (i32.add (local.get 0) (global.get $x)))
        (func (export "set-x") (param i32 i32)
          (global.set $x (i32.sub (local.get 1) (local.get 0))))
        (func (export "get-count") (result i32) (global.get $count))
        (func (export "set-count") (param i32) (global.set $count (local.get 0))))
      (core instance $m (instantiate $M (with "" (instance
        (export "R.new" (func $R.new))))))
      (export $R' "r" (type $R))
      (func (export "[constructor]r") (param "rep" s32) (result (own $R'))
        (canon lift (core func $m "new")))
      (func (export "[method][get]r.read-only") (param "self" (borrow $R')) (result s32)
        (canon lift (core func $m "rep")))
      (func (export "[method][get]r.my-x") (param "self" (borrow $R')) (result s32)
        (canon lift (core func $m "get-x")))
      (func (export "[method][set]r.my-x") (param "self" (borrow $R')) (param "value" s32)
        (canon lift (core func $m "set-x")))
      (func (export "[static][get]r.count") (result s32)
        (canon lift (core func $m "get-count")))
      (func (export "[static][set]r.count") (param "value" s32)
        (canon lift (core func $m "set-count")))
      (func (export "take") (param "r" (own $R'))
        (canon lift (core func $m "take")))
    )`))).exports;

  assertDeepEq(Reflect.ownKeys(R.prototype),
               ["constructor", "readOnly", "myX", Symbol.toStringTag]);
  assertDeepEq(Reflect.ownKeys(R).sort(), ["count", "length", "name", "prototype"]);
  for (const [target, key] of [[R.prototype, "myX"], [R, "count"]]) {
    const desc = Object.getOwnPropertyDescriptor(target, key);
    assertEq(desc.get.name, `get ${key}`);
    assertEq(desc.get.length, 0);
    assertEq(desc.set.name, `set ${key}`);
    assertEq(desc.set.length, 1);
    assertEq(desc.enumerable, false);
    assertEq(desc.configurable, false);
  }
  assertEq(Object.getOwnPropertyDescriptor(R.prototype, "readOnly").set, undefined);
  assertEq(Object.isFrozen(R), true);
  assertEq(Object.isFrozen(R.prototype), true);

  const r = new R(5);
  assertEq(r.readOnly, 5);
  assertThrowsInstanceOf(() => { "use strict"; r.readOnly = 1; }, TypeError);
  assertEq(r.myX, 5);
  r.myX = 12;
  assertEq(r.myX, 12);
  assertEq(new R(6).myX, 13);
  assertEq(R.count, 0);
  R.count = 3;
  assertEq(R.count, 3);

  assertErrorMessage(() => R.prototype.myX, TypeError,
                     /not a resource of the expected type/);
  take(r);
  assertErrorMessage(() => r.myX, TypeError, /dropped or passed/);
  assertErrorMessage(() => { r.myX = 1; }, TypeError, /dropped or passed/);
}

// A borrowed resource can't be passed as an own until the call returns.
{
  const log = [];
  let current;
  let R, take;
  ({ R, take } = instantiate({
    lend() {
      try {
        take(current);
      } catch (e) {
        log.push(e.message);
      }
    },
  }));
  current = new R(3);
  assertEq(current.lend(), 3);
  assertEq(take(current), 3);
  assertDeepEq(log, ["resource is lent to a call"]);
}

// Objects of subclasses get their prototype.
{
  const { R, take } = instantiate();
  class S extends R {
    twice() { return this.rep() * 2; }
    add(x) { return super.add(x) + 100; }
  }
  const s = new S(21);
  assertEq(Object.getPrototypeOf(s), S.prototype);
  assertEq(s.twice(), 42);
  assertEq(s.add(1), 122);
  assertEq(take(s), 21);
}

// Objects of other classes and other values are rejected.
{
  const a = instantiate();
  const b = instantiate();
  for (const value of [new b.R(1), {}, Object.create(a.R.prototype), 1, undefined]) {
    assertErrorMessage(() => a.take(value), TypeError,
                       /not a resource of the expected type/);
  }
}

// Unreachable objects that own their rep are dropped, and ones that were
// detached are not dropped again.
{
  const dropped = [];
  const { R, take } = instantiate({ dropped: rep => dropped.push(rep) });
  (() => {
    new R(1);
    take(new R(2));
  })();
  assertDeepEq(dropped, []);
  gc();
  drainJobQueue();
  assertDeepEq(dropped, [1]);
}

// Guest resource classes can't be imported by another instance.
{
  const { R } = instantiate();
  const importer = new WebAssembly.Component(wasmTextToBinary(`(component
    (import "r" (type (sub resource)))
  )`));
  assertErrorMessage(() => new WebAssembly.ComponentInstance(importer, { R }),
                     WebAssembly.LinkError, /cannot be imported/);
}
