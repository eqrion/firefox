// |jit-test| skip-if: !wasmComponentsEnabled()

// Constructor, method and static function imports of imported resource types.

// `[constructor]r`, `[method]r.m` and `[static]r.s` imports, which are read
// from the constructor satisfying `r`. The exports forward to them, and
// `callM` drops the borrow it was lent.
const membersComponent = new WebAssembly.Component(wasmTextToBinary(`(component
  (import "r" (type $r (sub resource)))
  (import "[constructor]r" (func $make (param "x" u32) (result (own $r))))
  (import "[method]r.m" (func $m (param "self" (borrow $r)) (param "y" u32) (result u32)))
  (import "[static]r.s" (func $s (param "z" u32) (result u32)))
  (core func $make' (canon lower (func $make)))
  (core func $m' (canon lower (func $m)))
  (core func $s' (canon lower (func $s)))
  (core func $drop (canon resource.drop $r))
  (core module $M
    (import "" "make" (func $make (param i32) (result i32)))
    (import "" "m" (func $m (param i32 i32) (result i32)))
    (import "" "s" (func $s (param i32) (result i32)))
    (import "" "drop" (func $drop (param i32)))
    (func (export "make") (param i32) (result i32) (call $make (local.get 0)))
    (func (export "call-m") (param i32 i32) (result i32) (local $result i32)
      (local.set $result (call $m (local.get 0) (local.get 1)))
      (call $drop (local.get 0))
      (local.get $result))
    (func (export "call-s") (param i32) (result i32) (call $s (local.get 0))))
  (core instance $m (instantiate $M (with "" (instance
    (export "make" (func $make'))
    (export "m" (func $m'))
    (export "s" (func $s'))
    (export "drop" (func $drop))))))
  (func (export "make") (param "x" u32) (result (own $r))
    (canon lift (core func $m "make")))
  (func (export "call-m") (param "self" (borrow $r)) (param "y" u32) (result u32)
    (canon lift (core func $m "call-m")))
  (func (export "call-s") (param "z" u32) (result u32)
    (canon lift (core func $m "call-s")))
)`));
function members(R, imports = { R }) {
  return new WebAssembly.ComponentInstance(membersComponent, imports).exports;
}

// The constructor is called with new.target R and the converted arguments, the
// method with the self value as `this` and only the params after self.
{
  const log = [];
  class R {
    constructor(x) { log.push(["ctor", new.target, arguments.length]); this.x = x; }
    m(y) { log.push(["m", this, arguments.length]); return this.x + y; }
    static s(z) { return z * 2; }
  }
  const { make, callM, callS } = members(R);
  const r = make("3");
  assertEq(Object.getPrototypeOf(r), R.prototype);
  assertEq(r.x, 3);
  assertEq(make(3) !== r, true);
  assertEq(callM(r, 4), 7);
  assertEq(callS(5), 10);
  assertDeepEq(log, [["ctor", R, 1], ["ctor", R, 1], ["m", r, 1]]);
  assertErrorMessage(() => make(1n), TypeError, /BigInt/);
  assertEq(log.length, 3);
}

// Members are read with Get at instantiation, from R.prototype and R in
// declaration order, and never from the imports object.
// Later replacements are ignored.
{
  const log = [];
  function logging(target, label) {
    return new Proxy(target, {
      get(t, key, receiver) {
        log.push(`${label}get ${String(key)}`);
        return Reflect.get(t, key, receiver);
      },
    });
  }
  // A proxy must report a class's non-writable prototype as is, so proxy a
  // plain function instead.
  function F(x) { this.x = x; }
  F.prototype.m = function (y) { return this.x + y; };
  F.s = z => z * 2;
  const proto = logging(F.prototype, "proto ");
  const R = new Proxy(F, {
    get(t, key, receiver) {
      log.push(`R get ${String(key)}`);
      return key === "prototype" ? proto : Reflect.get(t, key, receiver);
    },
  });
  const imports = logging({ R, m() {}, s() {}, make() {}, "[constructor]r"() {},
                            "[method]r.m"() {}, "[static]r.s"() {} }, "");
  const { callM, callS } = members(R, imports);
  assertDeepEq(log, ["get R", "R get prototype", "proto get m", "R get s"]);
  F.prototype.m = () => -1;
  F.s = () => -1;
  const value = Object.create(proto);
  value.x = 1;
  assertEq(callM(value, 1), 2);
  assertEq(callS(1), 2);
}

// Inherited members are found.
{
  class Base { m(y) { return y + 100; } static s(z) { return z + 200; } }
  class R extends Base {}
  const { make, callM, callS } = members(R);
  assertEq(callM(make(0), 1), 101);
  assertEq(callS(1), 201);
}

// R.prototype must be an object.
for (const prototype of [null, 1]) {
  function F() {}
  F.prototype = prototype;
  F.s = () => 0;
  assertErrorMessage(() => members(F), WebAssembly.LinkError, /not a method of a class/);
}

// A constructor returning an object that fails the brand check traps.
{
  class R {
    constructor() { return {}; }
    m() { return 0; }
    static s() { return 0; }
  }
  assertErrorMessage(() => members(R).make(1), WebAssembly.RuntimeError,
                     /exception thrown by a component function import/);
}

// The self argument is brand checked before the call.
{
  let called = false;
  class R { m() { called = true; return 0; } static s() { return 0; } }
  const { callM } = members(R);
  for (const self of [{}, undefined]) {
    assertErrorMessage(() => callM(self, 1), TypeError,
                       /not a resource of the expected type/);
  }
  assertEq(called, false);
}

// Statics are called with an undefined receiver.
{
  let receiver = null;
  class R { m() { return 0; } static s(z) { receiver = this; return z; } }
  assertEq(members(R).callS(1), 1);
  assertEq(receiver, undefined);
}

// Missing or non-callable methods and statics, and a `[constructor]` that is
// not a constructor, link a function that traps when called.
for (const [R, call] of [
  [class { static s() {} }, (e, R) => e.callM(new R(), 1)],
  [class { m() { return 0; } }, e => e.callS(1)],
  [class { m() { return 0; } static s = 42; }, e => e.callS(1)],
  [(() => { function F() {} F.prototype.m = 42; F.s = () => 0; return F; })(),
   (e, R) => e.callM(new R(), 1)],
  [Object.assign(function* () {}, { s() { return 0; } }), e => e.make(1)],
]) {
  const e = members(R);
  assertErrorMessage(() => call(e, R), WebAssembly.RuntimeError, /./);
  assertErrorMessage(() => e.callS(1), WebAssembly.RuntimeError, /locked down/);
}

// Methods are called without going through a replaced Function.prototype.call
// or Function.prototype.bind.
{
  const { call, bind } = Function.prototype;
  Function.prototype.call = Function.prototype.bind = () => { throw new Error("replaced"); };
  try {
    class R { constructor(x) { this.x = x; } m(y) { return this.x + y; } static s() {} }
    assertEq(members(R).callM(new R(1), 2), 3);
  } finally {
    Function.prototype.call = call;
    Function.prototype.bind = bind;
  }
}

// Wasm functions and callable proxies can be methods.
{
  const { double } = new WebAssembly.Instance(new WebAssembly.Module(wasmTextToBinary(`(module
    (func (export "double") (param i32) (result i32)
      (i32.mul (local.get 0) (i32.const 2))))`))).exports;
  class R { static s() {} }
  R.prototype.m = double;
  assertEq(members(R).callM(new R(), 4), 8);

  const r = new R();
  let receiver;
  R.prototype.m = new Proxy(function (y) { receiver = this; return y + 1; }, {});
  assertEq(members(R).callM(r, 4), 5);
  assertEq(receiver, r);
}

// The constructor can be a proxy or from another realm.
for (const R of [
  new Proxy(class { m() { return 1; } }, {}),
  newGlobal({ sameCompartmentAs: this }).eval("(class { m() { return 1; } })"),
  newGlobal({ newCompartment: true }).eval("(class { m() { return 1; } })"),
]) {
  const { make, callM } = members(R);
  assertEq(callM(make(0), 0), 1);
}
