// |jit-test| skip-if: !wasmComponentsEnabled()

// Resources of imported resource types, whose values are JS objects.

// The component keeps one owned handle of $r, and forwards borrows to the
// `[method]r.get` import. `lend(r)` drops the handle it was lent unless
// `keep` is set.
function instantiate(R, { keep = false } = {}) {
  return new WebAssembly.ComponentInstance(
    new WebAssembly.Component(wasmTextToBinary(`(component
      (import "r" (type $r (sub resource)))
      (import "[method]r.get" (func $get (param "self" (borrow $r)) (result u32)))
      (core func $get' (canon lower (func $get)))
      (core func $drop (canon resource.drop $r))
      (core module $M
        (import "" "get" (func $get (param i32) (result i32)))
        (import "" "drop" (func $drop (param i32)))
        (global $kept (mut i32) (i32.const 0))
        (func (export "keep") (param i32) (result i32)
          (global.set $kept (local.get 0))
          (local.get 0))
        (func (export "give-back") (result i32) (global.get $kept))
        (func (export "drop-kept") (call $drop (global.get $kept)))
        (func (export "get-kept") (result i32) (call $get (global.get $kept)))
        (func (export "lend") (param i32) (result i32)
          (local $result i32)
          (local.set $result (call $get (local.get 0)))
          ${keep ? "" : "(call $drop (local.get 0))"}
          (local.get $result)))
      (core instance $m (instantiate $M (with "" (instance
        (export "get" (func $get'))
        (export "drop" (func $drop))))))
      (func (export "keep") (param "r" (own $r)) (result u32)
        (canon lift (core func $m "keep")))
      (func (export "give-back") (result (own $r))
        (canon lift (core func $m "give-back")))
      (func (export "drop-kept") (canon lift (core func $m "drop-kept")))
      (func (export "get-kept") (result u32) (canon lift (core func $m "get-kept")))
      (func (export "lend") (param "r" (borrow $r)) (result u32)
        (canon lift (core func $m "lend")))
    )`)), { R }).exports;
}

class R {
  constructor(value) { this.value = value; }
  get() { return this.value; }
}

// An owned handle holds the JS object, which is lifted back as itself.
{
  const { keep, giveBack, getKept } = instantiate(R);
  const r = new R(5);
  assertEq(keep(r), 1);
  assertEq(getKept(), 5);
  assertEq(giveBack(), r);
  assertErrorMessage(() => giveBack(), WebAssembly.RuntimeError,
                     /invalid resource handle/);
}

// A borrowed handle can be lent on to an import, and is dropped by the guest.
{
  const { lend } = instantiate(R);
  const r = new R(7);
  assertEq(lend(r), 7);
  assertEq(lend(r), 7);
}

// A borrowed handle that isn't dropped traps when the call returns.
{
  const { lend } = instantiate(R, { keep: true });
  assertErrorMessage(() => lend(new R(1)), WebAssembly.RuntimeError,
                     /borrowed resource handles were not dropped/);
  assertErrorMessage(() => lend(new R(1)), WebAssembly.RuntimeError,
                     /locked down/);
}

// Dropping an owned handle of an imported type releases the JS object.
{
  const { keep, dropKept, giveBack } = instantiate(R);
  keep(new R(1));
  dropKept();
  assertErrorMessage(() => giveBack(), WebAssembly.RuntimeError,
                     /invalid resource handle/);
}

// Values are brand checked with instanceof, before entering the guest.
{
  const { keep, lend } = instantiate(R);
  for (const value of [{}, null, 1, new (class Other {})()]) {
    assertErrorMessage(() => keep(value), TypeError,
                       /not a resource of the expected type/);
    assertErrorMessage(() => lend(value), TypeError,
                       /not a resource of the expected type/);
  }
  assertEq(keep(Object.create(R.prototype)), 1);
}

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
// declaration order after Symbol.dispose, and never from the imports object.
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
  assertDeepEq(log, ["get R", "R get prototype", "proto get Symbol(Symbol.dispose)",
                     "R get prototype", "proto get m", "R get s"]);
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

// Each abstract resource type import is a distinct type, even when satisfied
// by the same constructor. An `(eq)` import shares its type and is not read.
const distinctComponent = new WebAssembly.Component(wasmTextToBinary(`(component
  (import "r1" (type $r1 (sub resource)))
  (import "r2" (type $r2 (sub resource)))
  (import "r3" (type $r3 (eq $r1)))
  (import "use-r2" (func $use-r2 (param "x" (own $r2))))
  (core func $use-r2' (canon lower (func $use-r2)))
  (core module $M
    (import "" "use-r2" (func $use-r2 (param i32)))
    (func (export "forward") (param i32) (call $use-r2 (local.get 0)))
    (func (export "identity") (param i32) (result i32) (local.get 0)))
  (core instance $m (instantiate $M (with "" (instance (export "use-r2" (func $use-r2'))))))
  (func (export "forward") (param "x" (own $r1)) (canon lift (core func $m "forward")))
  (func (export "r3-to-r1") (param "x" (own $r3)) (result (own $r1))
    (canon lift (core func $m "identity")))
  (func (export "r1-to-r3") (param "x" (own $r1)) (result (own $r3))
    (canon lift (core func $m "identity")))
  (func (export "r2-identity") (param "x" (own $r2)) (result (own $r2))
    (canon lift (core func $m "identity")))
)`));
{
  class C {}
  let called = false;
  const imports = { R1: C, R2: C, useR2() { called = true; } };
  const { forward } = new WebAssembly.ComponentInstance(distinctComponent, imports).exports;
  assertErrorMessage(() => forward(new C()), WebAssembly.RuntimeError,
                     /resource handle has the wrong type/);
  assertEq(called, false);
  const { r2Identity } = new WebAssembly.ComponentInstance(distinctComponent, imports).exports;
  const c = new C();
  assertEq(r2Identity(c), c);
}
{
  class C {}
  class D {}
  const { forward, r2Identity, r3ToR1 } = new WebAssembly.ComponentInstance(
    distinctComponent, { R1: C, R2: D, useR2() {} }).exports;
  assertErrorMessage(() => forward(new D()), TypeError, /not a resource of the expected type/);
  assertErrorMessage(() => r2Identity(new C()), TypeError, /not a resource of the expected type/);
  assertErrorMessage(() => r3ToR1(new D()), TypeError, /not a resource of the expected type/);
}
for (const R3 of [undefined, null, 42, {}, class Unrelated {}]) {
  class C {}
  const log = [];
  const imports = new Proxy({ R1: C, R2: C, R3, useR2() {} }, {
    get(t, key, receiver) {
      log.push(key);
      return Reflect.get(t, key, receiver);
    },
  });
  const { r3ToR1, r1ToR3 } =
    new WebAssembly.ComponentInstance(distinctComponent, imports).exports;
  assertDeepEq(log, ["R1", "R2", "useR2"]);
  const c = new C();
  assertEq(r3ToR1(c), c);
  assertEq(r1ToR3(c), c);
}

// Own handles dropped by the guest call the Symbol.dispose read from the
// constructor's prototype at instantiation, with the value as `this`.
const disposeComponent = new WebAssembly.Component(wasmTextToBinary(`(component
  (import "r" (type $r (sub resource)))
  (core func $drop (canon resource.drop $r))
  (core module $M
    (import "" "drop" (func $drop (param i32)))
    (global $kept (mut i32) (i32.const 0))
    (func (export "drop") (param i32) (call $drop (local.get 0)))
    (func (export "give-back") (param i32) (result i32) (local.get 0))
    (func (export "keep") (param i32) (global.set $kept (local.get 0)))
    (func (export "drop-kept") (call $drop (global.get $kept)))
    (func (export "ok") (result i32) (i32.const 1)))
  (core instance $m (instantiate $M (with "" (instance (export "drop" (func $drop))))))
  (func (export "drop-own") (param "x" (own $r)) (canon lift (core func $m "drop")))
  (func (export "drop-borrow") (param "x" (borrow $r)) (canon lift (core func $m "drop")))
  (func (export "give-back") (param "x" (own $r)) (result (own $r))
    (canon lift (core func $m "give-back")))
  (func (export "keep") (param "x" (own $r)) (canon lift (core func $m "keep")))
  (func (export "drop-kept") (canon lift (core func $m "drop-kept")))
  (func (export "ok") (result u32) (canon lift (core func $m "ok")))
)`));
function disposing(R) {
  return new WebAssembly.ComponentInstance(disposeComponent, { R }).exports;
}
{
  const disposed = [];
  class C {
    [Symbol.dispose]() { disposed.push(this); }
  }
  const { dropOwn, dropBorrow, giveBack, keep, dropKept } = disposing(C);
  const original = C.prototype[Symbol.dispose];
  C.prototype[Symbol.dispose] = () => { throw new Error("replaced"); };

  const a = new C();
  a[Symbol.dispose] = () => { throw new Error("own property"); };
  dropOwn(a);
  assertDeepEq(disposed, [a]);

  const b = new C();
  keep(b);
  assertEq(disposed.length, 1);
  dropKept();
  assertEq(disposed[1], b);

  const c = new C();
  dropBorrow(c);
  assertEq(giveBack(c), c);
  assertEq(disposed.length, 2);
  C.prototype[Symbol.dispose] = original;
}

// Without a callable Symbol.dispose on the prototype, dropping does nothing.
for (const C of [
  class {},
  class { static { this.prototype[Symbol.dispose] = 1; } },
  Object.defineProperty(() => {}, Symbol.hasInstance, { value: () => true }),
]) {
  const { dropOwn, ok } = disposing(C);
  dropOwn(C.prototype ? new C() : {});
  assertEq(ok(), 1);
}

// A throwing Symbol.dispose traps and locks down the instance.
{
  class C {
    [Symbol.dispose]() { throw new Error("dispose"); }
  }
  const { dropOwn, ok } = disposing(C);
  assertErrorMessage(() => dropOwn(new C()), WebAssembly.RuntimeError,
                     /exception thrown by a resource's Symbol.dispose/);
  assertErrorMessage(() => ok(), WebAssembly.RuntimeError, /locked down/);
}

// Brand checks of host resources, by conversions to own and borrow handles in
// arguments, and of an import's return value.
const brandComponent = new WebAssembly.Component(wasmTextToBinary(`(component
  (import "r" (type $r (sub resource)))
  (import "make" (func $make (result (own $r))))
  (core func $make' (canon lower (func $make)))
  (core func $drop (canon resource.drop $r))
  (core module $M
    (import "" "make" (func $make (result i32)))
    (import "" "drop" (func $drop (param i32)))
    (func (export "identity") (param i32) (result i32) (local.get 0))
    (func (export "check-borrow") (param i32) (result i32)
      (call $drop (local.get 0))
      (i32.const 1))
    (func (export "make-via-import") (result i32) (call $make)))
  (core instance $m (instantiate $M (with "" (instance
    (export "make" (func $make'))
    (export "drop" (func $drop))))))
  (func (export "identity") (param "x" (own $r)) (result (own $r))
    (canon lift (core func $m "identity")))
  (func (export "check-borrow") (param "x" (borrow $r)) (result u32)
    (canon lift (core func $m "check-borrow")))
  (func (export "make-via-import") (result (own $r))
    (canon lift (core func $m "make-via-import")))
)`));
function branded(R, make = () => { throw new Error("unused"); }) {
  return new WebAssembly.ComponentInstance(brandComponent, { R, make }).exports;
}

// Resource type imports must be constructors.
for (const R of [undefined, null, true, 1, "Map", 1n, Symbol(), {}, [], Map.prototype]) {
  assertErrorMessage(() => branded(R), WebAssembly.LinkError, /constructor/);
}

// The check is `instanceof`, so subclasses pass, everything else fails.
{
  class C {}
  class Sub extends C {}
  const { identity, checkBorrow } = branded(C);
  const sub = new Sub();
  assertEq(identity(sub), sub);
  assertEq(checkBorrow(sub), 1);
  for (const value of [undefined, true, "s", 1n, Symbol(), [], Object.create(null),
                       () => {}, C, C.prototype]) {
    assertErrorMessage(() => identity(value), TypeError, /not a resource of the expected type/);
    assertErrorMessage(() => checkBorrow(value), TypeError, /not a resource of the expected type/);
  }
}

// Builtin constructors are checked the same way.
{
  const { identity } = branded(Map);
  const map = new Map();
  assertEq(identity(map), map);
  const fake = Object.create(Map.prototype);
  assertEq(identity(fake), fake);
}

// Symbol.hasInstance is honoured, and read again at each conversion.
{
  const marker = {};
  class H {
    static [Symbol.hasInstance](value) { return value === marker; }
  }
  const { identity } = branded(H);
  assertEq(identity(marker), marker);
  assertErrorMessage(() => identity(new H()), TypeError, /not a resource of the expected type/);

  class C {}
  const { identity: identityC } = branded(C);
  const value = {};
  assertErrorMessage(() => identityC(value), TypeError, /not a resource of the expected type/);
  Object.defineProperty(C, Symbol.hasInstance, { value: () => true });
  assertEq(identityC(value), value);
}

// An arrow function links, but has no prototype so nothing passes.
{
  const { identity, checkBorrow } = branded(() => {});
  assertErrorMessage(() => identity({}), TypeError, /'prototype' property .* is not an object/);
  assertErrorMessage(() => checkBorrow({}), TypeError, /'prototype' property .* is not an object/);
  assertErrorMessage(() => identity(1), TypeError, /not a resource of the expected type/);
}

// Exceptions from the check propagate from argument conversions, and trap
// when converting an import's return value.
{
  class T {
    static [Symbol.hasInstance]() { throw new RangeError("hasInstance"); }
  }
  const { identity, checkBorrow, makeViaImport } = branded(T, () => ({}));
  assertErrorMessage(() => identity({}), RangeError, /hasInstance/);
  assertErrorMessage(() => checkBorrow({}), RangeError, /hasInstance/);
  assertErrorMessage(() => makeViaImport(), WebAssembly.RuntimeError,
                     /exception thrown by a component function import/);
}
{
  class C {}
  const { identity } = branded(C);
  const value = new Proxy({}, { getPrototypeOf() { throw new RangeError("getPrototypeOf"); } });
  assertErrorMessage(() => identity(value), RangeError, /getPrototypeOf/);
}
{
  class C {}
  assertErrorMessage(() => branded(C, () => ({})).makeViaImport(), WebAssembly.RuntimeError,
                     /exception thrown by a component function import/);
  const c = new C();
  assertEq(branded(C, () => c).makeViaImport(), c);
}

// Host resources keep their identity through containers, results and
// imports. Handles are not canonicalized, so the same object can be converted
// repeatedly.
const identityComponent = new WebAssembly.Component(wasmTextToBinary(`(component
  (import "r" (type $r (sub resource)))
  (import "recv" (func $recv (param "x" (borrow $r))))
  (core func $recv' (canon lower (func $recv)))
  (core func $drop (canon resource.drop $r))
  (core module $M
    (import "" "recv" (func $recv (param i32)))
    (import "" "drop" (func $drop (param i32)))
    (memory (export "mem") 1)
    (global $next (mut i32) (i32.const 64))
    (func (export "realloc") (param i32 i32) (param $align i32) (param $size i32) (result i32)
      (local $ptr i32)
      (local.set $ptr (i32.and (i32.add (global.get $next) (i32.sub (local.get $align) (i32.const 1)))
                               (i32.sub (i32.const 0) (local.get $align))))
      (global.set $next (i32.add (local.get $ptr) (local.get $size)))
      (local.get $ptr))
    (func $ret2 (export "ret2") (param i32 i32) (result i32)
      (i32.store (i32.const 0) (local.get 0))
      (i32.store (i32.const 4) (local.get 1))
      (i32.const 0))
    (func (export "send") (param i32) (call $recv (local.get 0)) (call $drop (local.get 0)))
    (func (export "fail") (param i32) (result i32) (call $ret2 (i32.const 1) (local.get 0))))
  (core instance $m (instantiate $M (with "" (instance
    (export "recv" (func $recv'))
    (export "drop" (func $drop))))))
  (type $rec' (record (field "a" (own $r)) (field "b" u32)))
  (type $var' (variant (case "none") (case "some" (own $r))))
  (export $rec "rec" (type $rec'))
  (export $var "var" (type $var'))
  (func (export "send") (param "x" (borrow $r)) (canon lift (core func $m "send")))
  (func (export "roundtrip-list") (param "x" (list (own $r))) (result (list (own $r)))
    (canon lift (core func $m "ret2") (memory (core memory $m "mem")) (realloc (core func $m "realloc"))))
  (func (export "roundtrip-option") (param "x" (option (own $r))) (result (option (own $r)))
    (canon lift (core func $m "ret2") (memory (core memory $m "mem"))))
  (func (export "roundtrip-record") (param "x" $rec) (result $rec)
    (canon lift (core func $m "ret2") (memory (core memory $m "mem"))))
  (func (export "roundtrip-variant") (param "x" $var) (result $var)
    (canon lift (core func $m "ret2") (memory (core memory $m "mem"))))
  (func (export "fail") (param "x" (own $r)) (result (result u32 (error (own $r))))
    (canon lift (core func $m "fail") (memory (core memory $m "mem"))))
)`));
function identities(R, recv = () => {}) {
  return new WebAssembly.ComponentInstance(identityComponent, { R, recv }).exports;
}
for (const R of [class C {}, Map]) {
  let received;
  const e = identities(R, x => { received = x; });
  const a = new R();
  const b = new R();

  const list = e.roundtripList([a, b, a]);
  assertEq(Array.isArray(list), true);
  assertEq(list.length, 3);
  assertEq(list[0], a);
  assertEq(list[1], b);
  assertEq(list[2], a);
  assertEq(e.roundtripList([]).length, 0);

  assertEq(e.roundtripOption(a), a);
  assertEq(e.roundtripOption(a), a);
  assertEq(e.roundtripOption(null), undefined);
  assertEq(e.roundtripOption(undefined), undefined);

  const record = e.roundtripRecord({ a, b: 7 });
  assertEq(record.a, a);
  assertEq(record.b, 7);

  const some = e.roundtripVariant({ kind: "some", value: a });
  assertEq(some.kind, "some");
  assertEq(some.value, a);
  assertDeepEq(Reflect.ownKeys(e.roundtripVariant({ kind: "none" })), ["kind"]);

  try {
    e.fail(a);
    assertEq(true, false);
  } catch (error) {
    assertEq(error instanceof WebAssembly.ComponentError, true);
    assertEq(error.data, a);
  }

  e.send(a);
  assertEq(received, a);
}

// A list element failing the brand check is a TypeError. Elements are
// converted after the list is allocated in the guest, so this locks down the
// instance.
for (const list of [[new (class Other {})()], [1]]) {
  class C {}
  const { roundtripList, roundtripOption } = identities(C);
  assertErrorMessage(() => roundtripList([new C(), ...list]), TypeError,
                     /not a resource of the expected type/);
  assertErrorMessage(() => roundtripOption(null), WebAssembly.RuntimeError, /locked down/);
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

// Re-exporting an imported resource type is a LinkError, before any export
// can be called.
{
  const bytes = wasmTextToBinary(`(component
    (import "r" (type $r (sub resource)))
    (import "make" (func $make (result (own $r))))
    (core func $make' (canon lower (func $make)))
    (core module $M
      (import "" "make" (func $make (result i32)))
      (func (export "run") (result i32) (call $make)))
    (core instance $m (instantiate $M (with "" (instance (export "make" (func $make'))))))
    (func (export "run") (result (own $r)) (canon lift (core func $m "run")))
    (export "x" (type $r))
  )`);
  class C {}
  let called = false;
  const imports = { R: C, make() { called = true; return new C(); } };
  assertErrorMessage(() => new WebAssembly.ComponentInstance(
    new WebAssembly.Component(bytes), imports), WebAssembly.LinkError, /./);
  let rejected;
  WebAssembly.instantiate(bytes, imports).then(() => {}, e => { rejected = e; });
  drainJobQueue();
  assertEq(rejected instanceof WebAssembly.LinkError, true);
  assertEq(called, false);
}
