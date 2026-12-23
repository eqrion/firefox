// |jit-test| skip-if: !wasmComponentsEnabled()

// Union types, whose cases are selected by the distinguishable kind of a JS
// value, and which lift to just their payload.

// TODO(wasm-cm): Use wasmTextToBinary directly once wast supports unions.
//
// Unions are written as `(union (case "label" type)+)`, and encoded as records,
// whose encoding differs only in the opcode, 0x72 instead of 0x62. The record
// is found by its number of fields and first label, so these must not match
// another record in the component.
function unionTextToBinary(text) {
  const patterns = [];
  let out = "";
  let pos = 0;
  for (let start; (start = text.indexOf("(union", pos)) >= 0;) {
    out += text.slice(pos, start) + "(record";
    let depth = 0;
    let numCases = 0;
    let i = start;
    for (; i === start || depth > 0; i++) {
      if (depth === 1 && text.startsWith("(case", i)) {
        numCases++;
        out += "(field";
        i += "(case".length - 1;
        depth++;
        continue;
      }
      if (text[i] === "(") {
        depth++;
      } else if (text[i] === ")") {
        depth--;
      }
      if (i >= start + "(union".length) {
        out += text[i];
      }
    }
    const label = /\(case "([^"]*)"/.exec(text.slice(start, i))[1];
    patterns.push([0x72, numCases, label.length, ...[...label].map(c => c.charCodeAt(0))]);
    pos = i;
  }
  out += text.slice(pos);

  const binary = wasmTextToBinary(out);
  for (const pattern of patterns) {
    let found = false;
    for (let i = 0; i + pattern.length <= binary.length; i++) {
      if (pattern.every((byte, j) => binary[i + j] === byte)) {
        binary[i] = 0x62;
        found = true;
      }
    }
    assertEq(found, true);
  }
  return binary;
}

function compile(text) {
  return new WebAssembly.Component(unionTextToBinary(text));
}

// Validation.
{
  const valid = [
    `(union (case "a" u32))`,
    `(union (case "a" u32) (case "b" string))`,
    `(union (case "a" bool) (case "b" string) (case "c" (list u8)) (case "d" $rec))`,
    `(union (case "a" s64) (case "b" (tuple u32 u32)) (case "c" $var))`,
    `(union (case "a" char) (case "b" (list string)) (case "c" $rec))`,
    `(union (case "a" $enum) (case "b" (list u8)) (case "c" $rec))`,
    `(union (case "a" $flags) (case "b" string) (case "c" (list u32)))`,
    `(union (case "a" (own $r)) (case "b" (own $s)) (case "c" u32))`,
    `(union (case "a" (own $r)) (case "b" (borrow $s)) (case "c" $rec))`,
  ];
  const invalid = [
    [`(union (case "a" u32) (case "b" bool))`, /union case "b" is not distinguishable from an earlier case/],
    [`(union (case "a" f64) (case "b" s8))`, /union case "b" is not distinguishable from an earlier case/],
    [`(union (case "a" string) (case "b" char))`, /union case "b" is not distinguishable from an earlier case/],
    [`(union (case "a" u32) (case "b" char))`, /union case "b" is not distinguishable from an earlier case/],
    [`(union (case "a" char) (case "b" $enum))`, /union case "b" is not distinguishable from an earlier case/],
    [`(union (case "a" string) (case "b" $enum))`, /union case "b" is not distinguishable from an earlier case/],
    [`(union (case "a" u8) (case "b" $flags))`, /union case "b" is not distinguishable from an earlier case/],
    [`(union (case "a" $enum) (case "b" $flags))`, /union case "b" is not distinguishable from an earlier case/],
    [`(union (case "a" $rec) (case "b" $flags))`, /union case "b" is not distinguishable from an earlier case/],
    [`(union (case "a" $rec) (case "b" $var))`, /union case "b" is not distinguishable from an earlier case/],
    [`(union (case "a" (list u8)) (case "b" (tuple u8)))`, /union case "b" is not distinguishable from an earlier case/],
    [`(union (case "a" (list u8)) (case "b" (list string)))`, /union case "b" is not distinguishable from an earlier case/],
    [`(union (case "a" u32) (case "b" string) (case "c" s64))`, /union case "c" is not distinguishable from an earlier case/],
    [`(union (case "a" (own $r)) (case "b" (own $r)))`, /union case "b" is not distinguishable from an earlier case/],
    [`(union (case "a" (own $r)) (case "b" (borrow $r)))`, /union case "b" is not distinguishable from an earlier case/],
    [`(union (case "a" (own $r)) (case "b" (borrow $r-eq)))`, /union case "b" is not distinguishable from an earlier case/],
    [`(union (case "a" u32) (case "b" (own $r)) (case "c" bool))`, /union case "c" is not distinguishable from an earlier case/],
    [`(union (case "a" (own $r)) (case "b" (own $s)) (case "c" (borrow $r)))`, /union case "c" is not distinguishable from an earlier case/],
    [`(union (case "a" (option u32)))`, /union case "a" cannot be a union, option or result/],
    [`(union (case "a" (result u32)))`, /union case "a" cannot be a union, option or result/],
    [`(union (case "a" $union))`, /union case "a" cannot be a union, option or result/],
    [`(union (case "a" u32) (case "A" string))`, /union case name "A" is not strongly-unique/],
  ];
  const wrap = def => `(component
    (import "r" (type $r (sub resource)))
    (import "s" (type $s (sub resource)))
    (import "r-eq" (type $r-eq (eq $r)))
    (type $rec (record (field "x" u32)))
    (type $var (variant (case "x" u32)))
    (type $enum (enum "x"))
    (type $flags (flags "x"))
    (type $union (union (case "nested" u32)))
    (type ${def})
  )`;
  for (const def of valid) {
    compile(wrap(def));
  }
  for (const [def, message] of invalid) {
    assertErrorMessage(() => compile(wrap(def)), WebAssembly.CompileError, message);
  }

  assertErrorMessage(() => new WebAssembly.Component(new Uint8Array([
    0x00, 0x61, 0x73, 0x6d,
    0x0d, 0x00, 0x01, 0x00,
    0x07, 0x03,  // type section
      0x01,
      0x62, 0x00,  // union with no cases
  ])), WebAssembly.CompileError, /unions must have at least one case/);
}

// `valueEcho(type, flat, echo, types)` returns a function passing a `type`
// through the import `echo`. `flat` is the flattening of `type` (at most 16
// core types), and `types` are [name, definition] pairs of the named types
// that `type` refers to, each imported as `$name`.
function valueEcho(type, flat, echo, types = []) {
  const flats = flat.split(" ");
  const args = flats.map((_, i) => `(local.get ${i})`).join(" ");
  const core = flats.length === 1
    ? `(import "" "echo" (func $echo (param ${flat}) (result ${flat})))
       (func (export "roundtrip") (param ${flat}) (result ${flat}) (call $echo ${args}))`
    : `(import "" "echo" (func $echo (param ${flat} i32)))
       (func (export "roundtrip") (param ${flat}) (result i32)
         (local $ret i32)
         (local.set $ret (call $realloc (i32.const 0) (i32.const 0) (i32.const 8) (i32.const 256)))
         (call $echo ${args} (local.get $ret))
         (local.get $ret))`;
  return new WebAssembly.ComponentInstance(compile(`(component
    ${types.map(([name, def]) => `(type $${name}-def ${def})
                                  (import "${name}" (type $${name} (eq $${name}-def)))`).join("\n")}
    (import "echo" (func $echo (param "x" ${type}) (result ${type})))
    (core module $mem
      (memory (export "mem") 1)
      (global $next (mut i32) (i32.const 16))
      (func (export "realloc") (param $old i32) (param $oldSize i32) (param $align i32) (param $size i32)
                               (result i32)
        (local $ptr i32)
        (local.set $ptr
          (i32.and (i32.add (global.get $next) (i32.sub (local.get $align) (i32.const 1)))
                   (i32.sub (i32.const 0) (local.get $align))))
        (global.set $next (i32.add (local.get $ptr) (local.get $size)))
        (memory.copy (local.get $ptr) (local.get $old)
                     (select (local.get $oldSize) (local.get $size)
                             (i32.lt_u (local.get $oldSize) (local.get $size))))
        (local.get $ptr)))
    (core instance $mem (instantiate $mem))
    (core func $echo' (canon lower (func $echo) (memory (core memory $mem "mem"))
                      (realloc (core func $mem "realloc"))))
    (core module $m
      (import "" "realloc" (func $realloc (param i32 i32 i32 i32) (result i32)))
      ${core})
    (core instance $i (instantiate $m (with "" (instance
      (export "realloc" (func $mem "realloc"))
      (export "echo" (func $echo'))))))
    (func $roundtrip (param "x" ${type}) (result ${type})
      (canon lift (core func $i "roundtrip") (memory (core memory $mem "mem"))
                  (realloc (core func $mem "realloc"))))
    (export "roundtrip" (func $roundtrip))
  )`), { echo }).exports.roundtrip;
}

// A case is selected by the value's kind, and its payload is converted with
// the case's type. Lifted unions are just their payload.
{
  const types = [
    ["point", `(record (field "x" u32) (field "y" u32))`],
    ["any", `(union (case "num" f64) (case "text" string) (case "bytes" (list u8))
                    (case "point" $point))`],
  ];
  const obj = fields => Object.assign(Object.create(null), fields);
  let seen;
  const roundtrip = valueEcho("$any", "i32 i64 i32", x => (seen = x), types);
  for (const [input, expected] of [
    [1.5, 1.5],
    [-0, -0],
    [NaN, NaN],
    [true, 1],
    [false, 0],
    ["", ""],
    ["\u{1f600}", "\u{1f600}"],
    [[1, 2, 257], new Uint8Array([1, 2, 1])],
    [new Uint8Array([3]), new Uint8Array([3])],
    [new Int32Array([-1]), new Uint8Array([255])],
    [{ x: 1, y: 2 }, obj({ x: 1, y: 2 })],
    [new String("s"), obj({ x: 0, y: 0 })],
    [new Set([1]), obj({ x: 0, y: 0 })],
    [() => {}, obj({ x: 0, y: 0 })],
  ]) {
    assertDeepEq(roundtrip(input), expected);
    assertDeepEq(seen, expected);
  }

  // A BigInt is numeric, but can't convert to f64.
  assertThrowsInstanceOf(() => roundtrip(1n), TypeError);
  for (const value of [undefined, null, Symbol()]) {
    seen = "unchanged";
    assertErrorMessage(() => roundtrip(value), TypeError,
                       /value does not match a case of the union/);
    assertEq(seen, "unchanged");
  }

  assertEq(valueEcho("$any", "i32 i64 i32", () => "lowered", types)(1), "lowered");
  assertErrorMessage(() => valueEcho("$any", "i32 i64 i32", () => null, types)(1),
                     WebAssembly.RuntimeError, /exception thrown by a component function import/);
}

// A value whose kind no case has throws, without converting the value.
{
  const types = [["num-or-text", `(union (case "n" u32) (case "t" string))`]];
  const roundtrip = valueEcho("$num-or-text", "i32 i32 i32", x => x, types);
  assertEq(roundtrip(7), 7);
  assertEq(roundtrip("7"), "7");
  const log = [];
  const logging = new Proxy([], { get(t, key) { log.push(key); return t[key]; } });
  for (const value of [{}, [], logging, new Uint8Array(1), () => {}]) {
    assertErrorMessage(() => roundtrip(value), TypeError,
                       /value does not match a case of the union/);
  }
  assertDeepEq(log, []);
}

// Characters and enums are numeric or strings, and flags are numeric or
// objects.
{
  const types = [
    ["color", `(enum "red" "green")`],
    ["perms", `(flags "read" "write")`],
    ["char-or-list", `(union (case "c" char) (case "l" (list u32)))`],
    ["enum-or-list", `(union (case "e" $color) (case "l" (list u32)))`],
    ["flags-or-text", `(union (case "f" $perms) (case "t" string))`],
  ];
  const obj = fields => Object.assign(Object.create(null), fields);
  const chars = valueEcho("$char-or-list", "i32 i32 i32", x => x, types);
  assertEq(chars("\u{1f600}"), "\u{1f600}");
  assertEq(chars(5), "5");
  assertThrowsInstanceOf(() => chars(10), TypeError);
  assertDeepEq(chars([1]), new Uint32Array([1]));

  const enums = valueEcho("$enum-or-list", "i32 i32 i32", x => x, types);
  assertEq(enums("green"), "green");
  assertDeepEq(enums([2]), new Uint32Array([2]));
  for (const value of ["blue", 0]) {
    assertErrorMessage(() => valueEcho("$enum-or-list", "i32 i32 i32", x => x, types)(value),
                       WebAssembly.RuntimeError, /invalid variant discriminant/);
  }

  const flags = valueEcho("$flags-or-text", "i32 i32 i32", x => x, types);
  assertDeepEq(flags({ write: true }), obj({ read: false, write: true }));
  assertEq(flags("read"), "read");
  assertThrowsInstanceOf(() => flags([]), TypeError);
}

// Unions nested in other types, and in memory.
{
  const types = [
    ["num-or-text", `(union (case "n" u32) (case "t" string))`],
    ["pair", `(record (field "first" $num-or-text) (field "second" $num-or-text))`],
  ];
  const obj = fields => Object.assign(Object.create(null), fields);
  for (const [type, flat, input, expected] of [
    ["(list $num-or-text)", "i32 i32", [1, "two", 3], [1, "two", 3]],
    ["(list $num-or-text)", "i32 i32", [], []],
    ["(option $num-or-text)", "i32 i32 i32 i32", null, undefined],
    ["(option $num-or-text)", "i32 i32 i32 i32", 0, 0],
    ["(option $num-or-text)", "i32 i32 i32 i32", "", ""],
    ["$pair", "i32 i32 i32 i32 i32 i32", { first: "a", second: 2 }, obj({ first: "a", second: 2 })],
  ]) {
    let seen;
    assertDeepEq(valueEcho(type, flat, x => (seen = x), types)(input), expected);
    assertDeepEq(seen, expected);
  }
}

// Lifting a discriminant that is not a case traps.
{
  const f = new WebAssembly.ComponentInstance(compile(`(component
    (core module $m
      (memory (export "mem") 1)
      (func (export "f") (result i32)
        (i32.store8 (i32.const 0) (i32.const 2))
        (i32.const 0)))
    (core instance $i (instantiate $m))
    (type $u (union (case "a" u32) (case "b" string)))
    (export $u' "u" (type $u))
    (func $f (result $u') (canon lift (core func $i "f") (memory (core memory $i "mem"))))
    (export "f" (func $f))
  )`)).exports.f;
  assertErrorMessage(f, WebAssembly.RuntimeError, /invalid variant discriminant/);
}

// Resources are matched first, by their imported resource type, in case order.
// `disc(x)` returns the discriminant selected for `x`, and `keep(x)` returns
// the lifted payload of a kept own.
{
  const component = compile(`(component
    (import "a" (type $a (sub resource)))
    (import "b" (type $b (sub resource)))
    (type $rec (record (field "value" u32)))
    (type $u-def (union (case "a" (own $a)) (case "b" (borrow $b)) (case "rec" $rec)))
    (import "u" (type $u (eq $u-def)))
    (core func $drop-a (canon resource.drop $a))
    (core func $drop-b (canon resource.drop $b))
    (core module $m
      (import "" "drop-a" (func $drop-a (param i32)))
      (import "" "drop-b" (func $drop-b (param i32)))
      (func (export "disc") (param i32 i32) (result i32)
        (if (i32.eq (local.get 0) (i32.const 0)) (then (call $drop-a (local.get 1))))
        (if (i32.eq (local.get 0) (i32.const 1)) (then (call $drop-b (local.get 1))))
        (local.get 0))
      (func (export "keep") (param i32 i32) (result i32)
        (local.get 1)))
    (core instance $i (instantiate $m (with "" (instance
      (export "drop-a" (func $drop-a))
      (export "drop-b" (func $drop-b))))))
    (func (export "disc") (param "x" $u) (result u32) (canon lift (core func $i "disc")))
    (func (export "keep") (param "x" $u) (result (own $a)) (canon lift (core func $i "keep")))
  )`);
  class A {}
  class B {}
  const { disc, keep } = new WebAssembly.ComponentInstance(component, { A, B }).exports;
  assertEq(disc(new A()), 0);
  assertEq(disc(new B()), 1);
  assertEq(disc({ value: 1 }), 2);
  assertEq(disc(Object.create(A.prototype)), 0);
  assertErrorMessage(() => disc(1), TypeError, /value does not match a case of the union/);
  const a = new A();
  assertEq(keep(a), a);

  // The same constructor for both types selects the first case.
  assertEq(new WebAssembly.ComponentInstance(component, { A, B: A }).exports.disc(new A()), 0);

  // instanceof is called once for each resource type, in case order.
  const log = [];
  const logging = name => class {
    static [Symbol.hasInstance](v) {
      log.push(name);
      return Function.prototype[Symbol.hasInstance].call(this, v);
    }
  };
  const L = logging("a");
  const M = logging("b");
  const logged = new WebAssembly.ComponentInstance(component, { A: L, B: M }).exports;
  assertEq(logged.disc(new L()), 0);
  assertDeepEq(log, ["a"]);
  log.length = 0;
  assertEq(logged.disc(new M()), 1);
  assertDeepEq(log, ["a", "b"]);
  log.length = 0;
  assertEq(logged.disc({ value: 0 }), 2);
  assertDeepEq(log, ["a", "b"]);
  log.length = 0;
  assertErrorMessage(() => logged.disc("x"), TypeError, /value does not match a case/);
  assertDeepEq(log, ["a", "b"]);

  class MyError extends Error {}
  const throwing = class { static [Symbol.hasInstance]() { throw new MyError(); } };
  assertThrowsInstanceOf(
    () => new WebAssembly.ComponentInstance(component, { A: throwing, B }).exports.disc(new B()),
    MyError);
}

// Resources of a resource type defined by the component are matched by being
// guest resource objects of its class.
{
  const component = compile(`(component
    (type $r (resource (rep i32)))
    (core func $r.new (canon resource.new $r))
    (core module $m
      (import "" "r.new" (func $r.new (param i32) (result i32)))
      (func (export "new") (param i32) (result i32) (call $r.new (local.get 0)))
      (func (export "disc") (param i32 i32) (result i32) (local.get 0)))
    (core instance $i (instantiate $m (with "" (instance
      (export "r.new" (func $r.new))))))
    (export $r' "r" (type $r))
    (func (export "[constructor]r") (param "rep" s32) (result (own $r'))
      (canon lift (core func $i "new")))
    (type $u-def (union (case "r" (own $r')) (case "n" u32)))
    (export $u "u" (type $u-def))
    (func (export "disc") (param "x" $u) (result u32) (canon lift (core func $i "disc")))
  )`);
  const { R, disc } = new WebAssembly.ComponentInstance(component, {}).exports;
  const r = new R(1);
  assertEq(disc(r), 0);
  assertEq(disc(1), 1);
  assertErrorMessage(() => disc(r), TypeError, /dropped or passed/);
  assertErrorMessage(() => disc(Object.create(R.prototype)), TypeError,
                     /value does not match a case of the union/);
}
