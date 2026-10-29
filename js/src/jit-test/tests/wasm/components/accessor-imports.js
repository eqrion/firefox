// |jit-test| skip-if: !wasmComponentsEnabled()

// `[get]`/`[set]` imports resolve to the getter or setter of an accessor
// property, found with [[GetOwnProperty]] along the prototype chain.

const propertyComponent = new WebAssembly.Component(wasmTextToBinary(`(component
  (import "[get]x" (func $get-x (result u32)))
  (import "[set]x" (func $set-x (param "value" u32)))
  (core func $get-x' (canon lower (func $get-x)))
  (core func $set-x' (canon lower (func $set-x)))
  (core module $m
    (import "" "get-x" (func $get-x (result i32)))
    (import "" "set-x" (func $set-x (param i32)))
    (func (export "get-x") (result i32) (call $get-x))
    (func (export "set-x") (param i32) (call $set-x (local.get 0))))
  (core instance $i (instantiate $m (with "" (instance
    (export "get-x" (func $get-x'))
    (export "set-x" (func $set-x'))))))
  (func (export "get-x") (result u32) (canon lift (core func $i "get-x")))
  (func (export "set-x") (param "value" u32) (canon lift (core func $i "set-x")))
)`));

function instantiateProperty(imports) {
  return new WebAssembly.ComponentInstance(propertyComponent, imports).exports;
}

function loggingProxy(target, log, label = "") {
  return new Proxy(target, {
    get(t, key, receiver) {
      log.push(`${label}get ${String(key)}`);
      return Reflect.get(t, key, receiver);
    },
    getOwnPropertyDescriptor(t, key) {
      log.push(`${label}getOwnPropertyDescriptor ${String(key)}`);
      return Reflect.getOwnPropertyDescriptor(t, key);
    },
  });
}

// The accessor is looked up with [[GetOwnProperty]] once per import, and not
// invoked until called.
{
  const log = [];
  let x = 3;
  const target = {
    get x() { log.push("get"); return x; },
    set x(v) { log.push(`set ${v}`); x = v; },
  };
  const { getX, setX } = instantiateProperty(loggingProxy(target, log));
  assertDeepEq(log, ["getOwnPropertyDescriptor x", "getOwnPropertyDescriptor x"]);
  log.length = 0;
  assertEq(getX(), 3);
  setX(30);
  assertEq(getX(), 30);
  assertDeepEq(log, ["get", "set 30", "get"]);
}

// An accessor on the prototype chain is found.
{
  const base = { get x() { return 7; }, set x(v) { base._x = v; } };
  const { getX, setX } = instantiateProperty(Object.create(base));
  assertEq(getX(), 7);
  setX(8);
  assertEq(base._x, 8);
}

// An exception from the getter traps, since the result type is not a result.
{
  let boom = false;
  const { getX } = instantiateProperty({
    get x() { if (boom) throw new Error("boom"); return 1; },
    set x(v) {},
  });
  assertEq(getX(), 1);
  boom = true;
  assertErrorMessage(getX, WebAssembly.RuntimeError,
                     /exception thrown by a component function import/);
  assertErrorMessage(getX, WebAssembly.RuntimeError, /locked down/);
}

// Accessors are called with an undefined receiver.
{
  const receivers = [];
  const { getX, setX } = instantiateProperty({
    get x() { "use strict"; receivers.push(this); return 1; },
    set x(v) { "use strict"; receivers.push(this); },
  });
  getX();
  setX(1);
  assertDeepEq(receivers, [undefined, undefined]);
}

// An import that doesn't find an accessor of the right kind links a function
// that traps when called.
{
  const accessorX = { get x() { return 3; }, set x(v) {} };
  const shadowed = Object.create(accessorX);
  Object.defineProperty(shadowed, "x", { value: 1 });
  for (const [imports, traps] of [
    [{}, ["getX", "setX"]],
    [{ x: 5 }, ["getX", "setX"]],
    [shadowed, ["getX", "setX"]],
    [{ get x() { return 1; } }, ["setX"]],
    [{ set x(v) {} }, ["getX"]],
  ]) {
    for (const name of ["getX", "setX"]) {
      const f = instantiateProperty(imports)[name];
      if (traps.includes(name)) {
        assertThrowsInstanceOf(() => f(1), WebAssembly.RuntimeError);
      } else {
        f(1);
      }
    }
  }
}

// Resource members.

const memberComponent = new WebAssembly.Component(wasmTextToBinary(`(component
  (import "r" (type $r (sub resource)))
  (import "[method][get]r.p" (func $get-p (param "self" (borrow $r)) (result u32)))
  (import "[method][set]r.p" (func $set-p (param "self" (borrow $r)) (param "value" u32)))
  (import "[static][get]r.q" (func $get-q (result u32)))
  (import "[static][set]r.q" (func $set-q (param "value" u32)))
  (core func $get-p' (canon lower (func $get-p)))
  (core func $set-p' (canon lower (func $set-p)))
  (core func $get-q' (canon lower (func $get-q)))
  (core func $set-q' (canon lower (func $set-q)))
  (core func $drop-r (canon resource.drop $r))
  (core module $m
    (import "" "get-p" (func $get-p (param i32) (result i32)))
    (import "" "set-p" (func $set-p (param i32 i32)))
    (import "" "get-q" (func $get-q (result i32)))
    (import "" "set-q" (func $set-q (param i32)))
    (import "" "drop-r" (func $drop-r (param i32)))
    (func (export "get-p") (param i32) (result i32) (local $result i32)
      (local.set $result (call $get-p (local.get 0)))
      (call $drop-r (local.get 0))
      (local.get $result))
    (func (export "set-p") (param i32 i32)
      (call $set-p (local.get 0) (local.get 1))
      (call $drop-r (local.get 0)))
    (func (export "get-q") (result i32) (call $get-q))
    (func (export "set-q") (param i32) (call $set-q (local.get 0))))
  (core instance $i (instantiate $m (with "" (instance
    (export "get-p" (func $get-p'))
    (export "set-p" (func $set-p'))
    (export "get-q" (func $get-q'))
    (export "set-q" (func $set-q'))
    (export "drop-r" (func $drop-r))))))
  (func (export "get-p") (param "self" (borrow $r)) (result u32)
    (canon lift (core func $i "get-p")))
  (func (export "set-p") (param "self" (borrow $r)) (param "value" u32)
    (canon lift (core func $i "set-p")))
  (func (export "get-q") (result u32) (canon lift (core func $i "get-q")))
  (func (export "set-q") (param "value" u32) (canon lift (core func $i "set-q")))
)`));

function instantiateMembers(R) {
  return new WebAssembly.ComponentInstance(memberComponent, { R }).exports;
}

function makeR(log) {
  return class R {
    get p() { log.push(["get p", this]); return this._p ?? 1; }
    set p(v) { log.push(["set p", this, v]); this._p = v; }
    static get q() { log.push(["get q"]); return R._q ?? 2; }
    static set q(v) { log.push(["set q", v]); R._q = v; }
  };
}

// Method accessors get self as their receiver; static accessors are found on
// the constructor. Nothing is invoked at instantiation.
{
  const log = [];
  const R = makeR(log);
  const { getP, setP, getQ, setQ } = instantiateMembers(R);
  assertEq(log.length, 0);

  const r = new R();
  assertEq(getP(r), 1);
  assertEq(log.at(-1)[1], r);
  setP(r, 10);
  assertEq(log.at(-1)[1], r);
  assertEq(log.at(-1)[2], 10);
  assertEq(getP(r), 10);

  assertEq(getQ(), 2);
  setQ(20);
  assertEq(R._q, 20);
  assertEq(getQ(), 20);
}

// Inherited class accessors are found.
{
  class Base {
    get p() { return 11; }
    set p(v) {}
    static get q() { return 12; }
    static set q(v) {}
  }
  class R extends Base {}
  const { getP, getQ } = instantiateMembers(R);
  assertEq(getP(new R()), 11);
  assertEq(getQ(), 12);
}

// Method accessors are found with [[GetOwnProperty]] on R.prototype, and
// static accessors on R.
{
  const R = makeR([]);
  const log = [];
  const proto = loggingProxy(R.prototype, log, "proto ");
  // A proxy must report a class's non-writable prototype as is, so proxy a
  // function with the same members instead.
  function Target() {}
  Target.prototype = R.prototype;
  Object.defineProperty(Target, "q", Object.getOwnPropertyDescriptor(R, "q"));
  const ctor = new Proxy(Target, {
    get(t, key, receiver) {
      log.push(`ctor get ${String(key)}`);
      return key === "prototype" ? proto : Reflect.get(t, key, receiver);
    },
    getOwnPropertyDescriptor(t, key) {
      log.push(`ctor getOwnPropertyDescriptor ${String(key)}`);
      return Reflect.getOwnPropertyDescriptor(t, key);
    },
  });
  instantiateMembers(ctor);
  assertDeepEq(log, [
    "ctor get prototype", "proto get Symbol(Symbol.dispose)",
    "ctor get prototype", "proto getOwnPropertyDescriptor p",
    "ctor get prototype", "proto getOwnPropertyDescriptor p",
    "ctor getOwnPropertyDescriptor q",
    "ctor getOwnPropertyDescriptor q",
  ]);
}

// Self is brand checked before the accessor is called.
{
  const log = [];
  const { getP, setP } = instantiateMembers(makeR(log));
  assertErrorMessage(() => getP({}), TypeError, /not a resource of the expected type/);
  assertErrorMessage(() => setP(null, 1), TypeError, /not a resource of the expected type/);
  assertEq(log.length, 0);
}

// Static accessors are called with an undefined receiver.
{
  const receivers = [];
  class R {
    get p() { return 1; }
    set p(v) {}
    static get q() { "use strict"; receivers.push(this); return 2; }
    static set q(v) { "use strict"; receivers.push(this); }
  }
  const { getQ, setQ } = instantiateMembers(R);
  getQ();
  setQ(1);
  assertDeepEq(receivers, [undefined, undefined]);
}

// A member import that doesn't find an accessor of the right kind links a
// function that traps when called.
for (const [R, traps] of [
  [class { p = 1; static q = 2; }, ["getP", "setP", "getQ", "setQ"]],
  [class { get p() { return 1; } set p(v) {} static get q() { return 2; } }, ["setQ"]],
]) {
  for (const name of traps) {
    const exports = instantiateMembers(R);
    assertThrowsInstanceOf(() => exports[name](new R(), 1), WebAssembly.RuntimeError);
  }
}
