// |jit-test| skip-if: !wasmComponentsEnabled()

// ----------------------------------------------------------------------------
// Name well-formedness

function validName(name) {
  return wasmValidateText(`(component
    (type (record (field "${name}" u32)))
  )`);
}
function invalidName(name, err) {
  wasmFailValidateText(`(component
    (type (record (field "${name}" u32)))
  )`, err);
}

// Labels can have many segments.
validName("make-REALLY-cool-cube");

// Labels must start with a letter.
validName("good");
validName("GOOD");
invalidName("0bad", /must start with a letter/);
invalidName("-bad", /invalid character/);
invalidName("@bad", /invalid character/);

// Segments after the first can start with digits.
validName("make-4D-cube");

// In fact, segments after the first can be entirely numeric.
validName("make-9000-cubes");

// Mixed case within a segment is not allowed.
invalidName("Mixed-Case", /mixed case/);
invalidName("mIXED-cASE", /mixed case/);
invalidName("mixed-CAse", /mixed case/);
invalidName("MIXED-caSE", /mixed case/);
invalidName("mixed-11cASE", /mixed case/);
invalidName("MIXED-22Case", /mixed case/);

// Labels cannot contain underscores.
invalidName("no_underscores", /invalid character/);

// Labels cannot contain spaces.
invalidName("no spaces", /invalid character/);

// Labels cannot be empty.
invalidName("", /cannot be empty/);

// Labels cannot have consecutive hyphens.
invalidName("no--double", /invalid character/);

// Labels cannot end with a hyphen.
invalidName("trailing-", /ended unexpectedly/);

// ----------------------------------------------------------------------------
// Plain name annotations
//
// Annotations like [constructor] and [method] are only valid on function names
// per the component model spec, so we use function imports to test this.

function validFuncName(name) {
  const [, attrs, label] = name.match(/^((?:\[[a-z]+\])*)(.*)$/);
  const hasResource = /\[(constructor|method|static)\]/.test(attrs);
  const maybeSelfParam = attrs.includes("[method]") ? `(param "self" (borrow $r))` : "";

  let imports = "";
  if (hasResource) {
    imports += `(import "${label.split(".")[0]}" (type $r (sub resource)))`;
  }
  if (attrs.includes("[constructor]")) {
    imports += `(import "${name}" (func (result (own $r))))`;
  } else if (attrs.includes("[get]")) {
    imports += `(import "${name}" (func ${maybeSelfParam} (result u32)))`;
  } else if (attrs.includes("[set]")) {
    imports += `(import "${name.replace("[set]", "[get]")}" (func ${maybeSelfParam} (result u32)))`;
    imports += `(import "${name}" (func ${maybeSelfParam} (param "v" u32)))`;
  } else {
    imports += `(import "${name}" (func ${maybeSelfParam}))`;
  }

  wasmValidateText(`(component
    ${imports}
  )`);
}
function invalidFuncName(name, err) {
  wasmFailValidateText(`(component
    (import "${name}" (func))
  )`, err);
}

// [constructor] accepts a single label.
validFuncName("[constructor]foo");
validFuncName("[constructor]my-resource");

// [constructor] does not accept a dotted name.
invalidFuncName("[constructor]foo.bar", /invalid character/);

// [constructor] is incompatible with [get] and [set].
invalidFuncName("[constructor][get]foo", /cannot use \[get\] or \[set\]/);
invalidFuncName("[constructor][set]foo", /cannot use \[get\] or \[set\]/);

// [method] requires <label>.<label>.
validFuncName("[method]foo.bar");
validFuncName("[method]foo.BAR");
validFuncName("[method]my-resource.my-method");
validFuncName("[method][get]foo.bar");
validFuncName("[method][set]foo.bar");
invalidFuncName("[method]foo", /ended unexpectedly/);
invalidFuncName("[method]foo.", /ended unexpectedly/);
invalidFuncName("[method].bar", /invalid character/);
invalidFuncName("[method]foo.bar.baz", /invalid character/);

// [static] requires <label>.<label>.
validFuncName("[static]foo.bar");
validFuncName("[static]FOO.bar");
validFuncName("[static]my-resource.my-method");
validFuncName("[static][get]foo.bar");
validFuncName("[static][set]foo.bar");
invalidFuncName("[static]foo", /ended unexpectedly/);
invalidFuncName("[static]foo.", /ended unexpectedly/);
invalidFuncName("[static].bar", /invalid character/);
invalidFuncName("[static]foo.bar.baz", /invalid character/);

// [get] and [set] require just <label>.
validFuncName("[get]foo");
validFuncName("[set]foo");
validFuncName("[get]foo-BAR");
validFuncName("[set]foo-BAR");
invalidFuncName("[get]foo.bar", /invalid character/);
invalidFuncName("[set]foo.bar", /invalid character/);

// Unrecognized annotations are rejected.
invalidFuncName("[unknown]foo", /invalid character/);

// Unclosed annotation bracket is rejected.
invalidFuncName("[methodfoo.bar", /invalid character/);

// Invalid label after a valid annotation.
invalidFuncName("[constructor]0bad", /start with a letter/);

// Annotations must come in the correct order, and some are mutually exclusive.
invalidFuncName("[constructor][constructor]foo", /invalid character/);
invalidFuncName("[constructor][method]foo", /invalid character/);
invalidFuncName("[constructor][static]foo", /invalid character/);
invalidFuncName("[method][constructor]foo", /invalid character/);
invalidFuncName("[static][constructor]foo", /invalid character/);
invalidFuncName("[method][method]foo.foo", /invalid character/);
invalidFuncName("[method][static]foo.foo", /invalid character/);
invalidFuncName("[static][static]foo.foo", /invalid character/);
invalidFuncName("[static][method]foo.foo", /invalid character/);
invalidFuncName("[get][constructor]foo", /invalid character/);
invalidFuncName("[set][constructor]foo", /invalid character/);
invalidFuncName("[get][method]foo", /invalid character/);
invalidFuncName("[set][method]foo", /invalid character/);
invalidFuncName("[get][static]foo", /invalid character/);
invalidFuncName("[get][static]foo", /invalid character/);
invalidFuncName("[get][get]foo", /invalid character/);
invalidFuncName("[get][set]foo", /invalid character/);
invalidFuncName("[set][set]foo", /invalid character/);
invalidFuncName("[set][get]foo", /invalid character/);

// ----------------------------------------------------------------------------
// Interface names

function validInterfaceName(name) {
  wasmValidateText(`(component
    (import "${name}" (func))
  )`);
}
function invalidInterfaceName(name, err) {
  wasmFailValidateText(`(component
    (import "${name}" (func))
  )`, err);
}

validInterfaceName("wasi:http/handler");
validInterfaceName("my-ns:my-pkg/my-IFACE");
validInterfaceName("wasi:clocks/wall-clock@0.2.0");
validInterfaceName("a:b/c@10.20.30");
validInterfaceName("a:b/c@1.0.0-rc.1");
validInterfaceName("a:b/c@1.0.0-0.3.7");
validInterfaceName("a:b/c@1.0.0-x-y-z.--");
validInterfaceName("a:b/c@1.0.0+build.001");
validInterfaceName("a:b/c@1.0.0-alpha+sha.5114f85");

// The namespace and package are lowercase words.
invalidInterfaceName("WASI:http/handler", /unexpected uppercase/);
invalidInterfaceName("wasi:HTTP/handler", /unexpected uppercase/);
invalidInterfaceName("0wasi:http/handler", /start with a letter/);

// The projection is required, and may be nested, but nested namespaces are not
// supported.
invalidInterfaceName("wasi:http", /expected projection/);
invalidInterfaceName("wasi:http/", /ended unexpectedly/);
invalidInterfaceName("wasi:http:types/handler", /nested namespaces/);
validInterfaceName("wasi:http/types/handler");
validInterfaceName("wasi:http/types/handler@1.0.0");
invalidInterfaceName("wasi:http/types/", /ended unexpectedly/);
invalidInterfaceName("wasi:http/types//handler", /invalid character/);

// Annotations are not allowed.
invalidInterfaceName("[method]wasi:http/handler", /invalid character/);
invalidInterfaceName("wasi:http/[get]handler", /invalid character/);

// Versions must be valid semantic versions.
invalidInterfaceName("a:b/c@", /invalid version/);
invalidInterfaceName("a:b/c@1", /invalid version/);
invalidInterfaceName("a:b/c@1.0", /invalid version/);
invalidInterfaceName("a:b/c@01.0.0", /invalid version/);
invalidInterfaceName("a:b/c@1.0.0-", /invalid version/);
invalidInterfaceName("a:b/c@1.0.0-01", /invalid version/);
invalidInterfaceName("a:b/c@1.0.0-a..b", /invalid version/);
invalidInterfaceName("a:b/c@1.0.0+", /invalid version/);
invalidInterfaceName("a:b/c@1.0.0@2", /invalid characters/);

// Only import and export names can be interface names.
invalidName("wasi:http/handler", /invalid character/);

// ----------------------------------------------------------------------------
// JS names

// [label, CamelCase]
const casingTable = [
  ["element", "element"],
  ["query-selector", "querySelector"],
  ["inner-HTML", "innerHTML"],
  ["XML-http-request", "xmlHttpRequest"],
  ["URL", "url"],
  ["a1-2-3", "a123"],
  ["HTTP-request", "httpRequest"],
];
const casingLabels = casingTable.map(([label]) => label);
const casingCamel = casingTable.map(([, camel]) => camel);

function loggingImports(target, log) {
  return new Proxy(target, {
    get(t, key, r) {
      log.push(key);
      return Reflect.get(t, key, r);
    },
  });
}

// Each export calls the import with the same label.
const casingFuncs = new WebAssembly.Component(wasmTextToBinary(`(component
  ${casingLabels.map((l, i) => `(import "${l}" (func $i${i} (result u32)))`).join("\n")}
  ${casingLabels.map((l, i) => `(core func $c${i} (canon lower (func $i${i})))`).join("\n")}
  (core module $m
    ${casingLabels.map((l, i) => `(import "" "${i}" (func $i${i} (result i32)))`).join("\n")}
    ${casingLabels.map((l, i) => `(func (export "${i}") (result i32) (call $i${i}))`).join("\n")})
  (core instance $m (instantiate $m (with "" (instance
    ${casingLabels.map((l, i) => `(export "${i}" (func $c${i}))`).join(" ")}))))
  ${casingLabels.map((l, i) => `
    (func $e${i} (result u32) (canon lift (core func $m "${i}")))
    (export "${l}" (func $e${i}))`).join("")}
)`));

// Function imports and exports are named with CamelCase, and the kebab-case
// labels are never read.
{
  const log = [];
  const imports = {};
  for (const [label, camel] of casingTable) {
    imports[label] = () => { throw new Error(`kebab key ${label} read`); };
    imports[camel] = () => casingCamel.indexOf(camel);
  }
  const { exports } = new WebAssembly.ComponentInstance(casingFuncs,
                                                        loggingImports(imports, log));
  assertDeepEq(log, casingCamel);
  assertDeepEq(Reflect.ownKeys(exports), casingCamel);
  casingCamel.forEach((name, i) => assertEq(exports[name](), i));
}

// Each export passes its argument straight back, lowering and lifting it.
const casingComponent = new WebAssembly.Component(wasmTextToBinary(`(component
  (type $record (record ${casingLabels.map(l => `(field "${l}" u32)`).join(" ")}))
  (type $flags (flags ${casingLabels.map(l => `"${l}"`).join(" ")}))
  (type $variant (variant
    ${casingLabels.slice(0, -1).map(l => `(case "${l}")`).join(" ")}
    (case "${casingLabels.at(-1)}" u32)))
  (type $enum (enum ${casingLabels.map(l => `"${l}"`).join(" ")}))
  (export $record' "record-type" (type $record))
  (export $flags' "flags-type" (type $flags))
  (export $variant' "variant-type" (type $variant))
  (export $enum' "enum-type" (type $enum))
  (core module $m
    (memory (export "mem") 1)
    (func (export "realloc") (param i32 i32 i32 i32) (result i32) (i32.const 16))
    (func (export "record") (param i32 i32 i32 i32 i32 i32 i32) (result i32)
      ${casingLabels.map((l, i) =>
        `(i32.store (i32.const ${64 + i * 4}) (local.get ${i}))`).join(" ")}
      (i32.const 64))
    (func (export "flags") (param i32) (result i32) (local.get 0))
    (func (export "variant") (param i32 i32) (result i32)
      (i32.store (i32.const 64) (local.get 0))
      (i32.store (i32.const 68) (local.get 1))
      (i32.const 64))
    (func (export "enum") (param i32) (result i32) (local.get 0)))
  (core instance $m (instantiate $m))
  (func (export "record") (param "x" $record') (result $record')
    (canon lift (core func $m "record") (memory (core memory $m "mem"))))
  (func (export "flags") (param "x" $flags') (result $flags')
    (canon lift (core func $m "flags")))
  (func (export "variant") (param "x" $variant') (result $variant')
    (canon lift (core func $m "variant") (memory (core memory $m "mem"))))
  (func (export "enum") (param "x" $enum') (result $enum')
    (canon lift (core func $m "enum")))
)`));
const casingValues = new WebAssembly.ComponentInstance(casingComponent).exports;

// Record fields are named with CamelCase. Kebab-case keys are not read, so
// those fields convert from undefined.
{
  const input = {};
  casingCamel.forEach((name, i) => { input[name] = i + 1; });
  const result = casingValues.record(input);
  assertDeepEq(Reflect.ownKeys(result), casingCamel);
  casingCamel.forEach((name, i) => assertEq(result[name], i + 1));

  const kebab = {};
  for (const label of casingLabels) kebab[label] = 1;
  const fromKebab = casingValues.record(kebab);
  for (const [label, camel] of casingTable) {
    assertEq(fromKebab[camel], label === camel ? 1 : 0);
  }
}

// Flags labels are named with CamelCase, and kebab-case keys are not read.
{
  const input = {};
  casingCamel.forEach((name, i) => { input[name] = i % 2 === 0; });
  const result = casingValues.flags(input);
  assertDeepEq(Reflect.ownKeys(result), casingCamel);
  casingCamel.forEach((name, i) => assertEq(result[name], i % 2 === 0));

  const kebab = {};
  for (const label of casingLabels) kebab[label] = true;
  const fromKebab = casingValues.flags(kebab);
  for (const [label, camel] of casingTable) {
    assertEq(fromKebab[camel], label === camel);
  }
}

// Variant and enum labels are used verbatim and are case-sensitive.
{
  for (const label of casingLabels.slice(0, -1)) {
    const result = casingValues.variant({ kind: label });
    assertEq(result.kind, label);
    assertDeepEq(Reflect.ownKeys(result), ["kind"]);
  }
  const result = casingValues.variant({ kind: "HTTP-request", value: 5 });
  assertEq(result.kind, "HTTP-request");
  assertEq(result.value, 5);

  for (const label of casingLabels) {
    assertEq(casingValues.enum(label), label);
  }

  for (const wrong of ["querySelector", "innerHTML", "InnerHTML", "xmlHttpRequest",
                       "XMLHttpRequest", "url", "Url", "a123", "A1-2-3", "httpRequest",
                       "HTTPRequest", "http-request", "Element"]) {
    const fresh = () => new WebAssembly.ComponentInstance(casingComponent).exports;
    assertErrorMessage(() => fresh().variant({ kind: wrong }), WebAssembly.RuntimeError,
                       /invalid variant discriminant/);
    assertErrorMessage(() => fresh().enum(wrong), WebAssembly.RuntimeError,
                       /invalid variant discriminant/);
  }
}

// ----------------------------------------------------------------------------
// External IDs

// An external-id is the JS name of an import or export, used verbatim.
{
  const component = new WebAssembly.Component(wasmTextToBinary(`(component
    (import "f" (external-id "external f") (func $f (result u32)))
    (import "i" (external-id "Some:Instance") (instance $i
      (export "g" (external-id "external g") (func (result u32)))))
    (import "r" (external-id "the-resource") (type $r (sub resource)))
    (import "[constructor]r" (external-id "unused") (func $new-r (result (own $r))))
    (alias export $i "g" (func $g))
    (core func $f' (canon lower (func $f)))
    (core func $g' (canon lower (func $g)))
    (core func $new-r' (canon lower (func $new-r)))
    (core module $m
      (import "" "f" (func $f (result i32)))
      (import "" "g" (func $g (result i32)))
      (import "" "new-r" (func $new-r (result i32)))
      (func (export "f") (result i32) (call $f))
      (func (export "g") (result i32) (call $g))
      (func (export "new-r") (result i32) (call $new-r)))
    (core instance $m (instantiate $m (with "" (instance
      (export "f" (func $f'))
      (export "g" (func $g'))
      (export "new-r" (func $new-r'))))))
    (func $ef (result u32) (canon lift (core func $m "f")))
    (func $eg (result u32) (canon lift (core func $m "g")))
    (func $er (result (own $r)) (canon lift (core func $m "new-r")))
    (export "plain-f" (external-id "Exported F") (func $ef))
    (export "plain-g" (func $eg))
    (export "new-r" (external-id "new r") (func $er))
    (core module $empty)
    (export "my-module" (external-id "My Module") (core module $empty))
  )`));

  class R {}
  const log = [];
  const imports = {
    f: () => 100,
    "external f": () => 1,
    "Some:Instance": { g: () => 200, "external g": () => 2 },
    r: class {},
    "the-resource": R,
  };
  const { exports } = new WebAssembly.ComponentInstance(component,
                                                        loggingImports(imports, log));
  assertDeepEq(log, ["external f", "Some:Instance", "the-resource"]);
  assertDeepEq(Reflect.ownKeys(exports), ["Exported F", "plainG", "new r", "My Module"]);
  assertEq(exports["Exported F"](), 1);
  assertEq(exports.plainG(), 2);
  assertEq(exports["new r"]() instanceof R, true);
  assertEq(exports["My Module"] instanceof WebAssembly.Module, true);
}
