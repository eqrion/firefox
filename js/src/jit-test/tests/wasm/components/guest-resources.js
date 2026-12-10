// |jit-test| skip-if: !wasmComponentsEnabled()

// Resources of resource types defined and exported by a component, whose JS
// values are guest resource objects of guest resource classes.

// $R's rep is the argument to its constructor, and its destructor calls
// `dropped` with the rep, or traps if `dtorTraps`. `[method]r.lend` calls
// `lend` while the resource is borrowed.
function instantiate({ dtorTraps = false, dropped = () => {}, lend = () => {} } = {}) {
  return new WebAssembly.ComponentInstance(
    new WebAssembly.Component(wasmTextToBinary(`(component
      (import "dropped" (func $dropped (param "rep" s32)))
      (import "lend" (func $lend))
      (core func $dropped' (canon lower (func $dropped)))
      (core func $lend' (canon lower (func $lend)))
      (core module $Dtor
        (import "" "dropped" (func $dropped (param i32)))
        (func (export "dtor") (param i32)
          ${dtorTraps ? "unreachable" : "(call $dropped (local.get 0))"}))
      (core instance $dtor (instantiate $Dtor
        (with "" (instance (export "dropped" (func $dropped'))))))
      (type $R (resource (rep i32) (dtor (core func $dtor "dtor"))))
      (type $NoCtor (resource (rep i32)))
      (type $Hidden (resource (rep i32)))
      (core func $R.new (canon resource.new $R))
      (core func $R.rep (canon resource.rep $R))
      (core func $NoCtor.new (canon resource.new $NoCtor))
      (core func $Hidden.new (canon resource.new $Hidden))
      (core module $M
        (import "" "R.new" (func $R.new (param i32) (result i32)))
        (import "" "R.rep" (func $R.rep (param i32) (result i32)))
        (import "" "NoCtor.new" (func $NoCtor.new (param i32) (result i32)))
        (import "" "Hidden.new" (func $Hidden.new (param i32) (result i32)))
        (import "" "lend" (func $lend))
        (func (export "new") (param i32) (result i32) (call $R.new (local.get 0)))
        (func (export "rep") (param i32) (result i32) (local.get 0))
        (func (export "add") (param i32 i32) (result i32)
          (i32.add (local.get 0) (local.get 1)))
        (func (export "lend") (param i32) (result i32) (call $lend) (local.get 0))
        (func (export "take") (param i32) (result i32) (call $R.rep (local.get 0)))
        (func (export "no-ctor") (result i32) (call $NoCtor.new (i32.const 7)))
        (func (export "hidden") (result i32) (call $Hidden.new (i32.const 0))))
      (core instance $m (instantiate $M (with "" (instance
        (export "R.new" (func $R.new))
        (export "R.rep" (func $R.rep))
        (export "NoCtor.new" (func $NoCtor.new))
        (export "Hidden.new" (func $Hidden.new))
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
      (func (export "hidden") (result (own $Hidden))
        (canon lift (core func $m "hidden")))
    )`)), { dropped, lend }).exports;
}

// The shape of a guest resource class.
{
  const exports = instantiate();
  const { R, NoCtor } = exports;
  assertDeepEq(Reflect.ownKeys(exports).sort(),
               ["NoCtor", "R", "hidden", "makeNoCtor", "take"]);
  assertEq(typeof R, "function");
  assertEq(R.name, "R");
  assertEq(R.length, 1);
  assertEq(NoCtor.length, 0);
  assertDeepEq(Object.getOwnPropertyDescriptor(R, "prototype"),
               { value: R.prototype, writable: false, enumerable: false, configurable: false });
  assertEq(Object.getPrototypeOf(R.prototype), Object.prototype);
  assertDeepEq(Reflect.ownKeys(R.prototype),
               ["constructor", "rep", "add", "lend", Symbol.dispose, Symbol.toStringTag]);
  assertDeepEq(Reflect.ownKeys(R).sort(), ["length", "make", "name", "prototype"]);
  for (const key of ["constructor", "rep", "add", "lend", Symbol.dispose]) {
    const desc = Object.getOwnPropertyDescriptor(R.prototype, key);
    assertEq(desc.writable, true);
    assertEq(desc.enumerable, false);
    assertEq(desc.configurable, true);
  }
  assertEq(R.prototype.constructor, R);
  assertDeepEq(Object.getOwnPropertyDescriptor(R.prototype, Symbol.toStringTag),
               { value: "R", writable: false, enumerable: false, configurable: true });
  assertEq(R.prototype[Symbol.dispose].name, "[Symbol.dispose]");
  assertEq(R.prototype[Symbol.dispose].length, 0);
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

// Disposing calls the destructor once, with the rep.
{
  const dropped = [];
  const { R } = instantiate({ dropped: rep => dropped.push(rep) });
  const r = new R(-5);
  assertEq(r[Symbol.dispose](), undefined);
  assertEq(r[Symbol.dispose](), undefined);
  assertDeepEq(dropped, [-5]);
  assertErrorMessage(() => r.rep(), TypeError, /dropped or passed/);
  assertErrorMessage(() => R.prototype[Symbol.dispose].call({}), TypeError,
                     /not a resource of the expected type/);
}

// A borrowed resource can't be disposed until the call returns.
{
  const log = [];
  let current;
  const { R } = instantiate({
    dropped: rep => log.push(`dropped ${rep}`),
    lend() {
      try {
        current[Symbol.dispose]();
      } catch (e) {
        log.push(e.message);
      }
    },
  });
  current = new R(3);
  assertEq(current.lend(), 3);
  current[Symbol.dispose]();
  assertDeepEq(log, ["resource is lent to a call", "dropped 3"]);
}

// A trapping destructor locks down the instance.
{
  const { R } = instantiate({ dtorTraps: true });
  const a = new R(1);
  const b = new R(2);
  assertErrorMessage(() => a[Symbol.dispose](), WebAssembly.RuntimeError,
                     /unreachable/);
  assertErrorMessage(() => b.rep(), WebAssembly.RuntimeError, /locked down/);
  assertErrorMessage(() => b[Symbol.dispose](), WebAssembly.RuntimeError,
                     /locked down/);
}

// Objects of subclasses get their prototype.
{
  const { R, take } = instantiate();
  class S extends R {
    twice() { return this.rep() * 2; }
  }
  const s = new S(21);
  assertEq(Object.getPrototypeOf(s), S.prototype);
  assertEq(s.twice(), 42);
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

// Resource types that aren't exported have no class.
{
  const { hidden } = instantiate();
  assertErrorMessage(() => hidden(), Error, /aren't exported/);
}

// Unreachable objects that own their rep are dropped, and ones that were
// detached are not dropped again.
{
  const dropped = [];
  const { R, take } = instantiate({ dropped: rep => dropped.push(rep) });
  (() => {
    new R(1);
    take(new R(2));
    new R(3)[Symbol.dispose]();
  })();
  assertDeepEq(dropped, [3]);
  gc();
  drainJobQueue();
  assertDeepEq(dropped.sort(), [1, 3]);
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
