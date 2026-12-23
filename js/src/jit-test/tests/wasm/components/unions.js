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
