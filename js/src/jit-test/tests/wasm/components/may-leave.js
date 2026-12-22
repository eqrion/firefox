// |jit-test| skip-if: !wasmComponentsEnabled()

// The instance may not leave during realloc and post-return, so resource.new,
// resource.drop, and lowered imports trap there, which locks down the
// instance. resource.rep is allowed.
for (const [during, call, allowed] of [
  ["realloc", "(drop (call $R.new (i32.const 1)))", false],
  ["realloc",
   "(if (global.get $r) (then (drop (call $R.rep (global.get $r)))))", true],
  ["post-return", "(call $R.drop (global.get $r))", false],
  ["post-return", "(call $log (i32.const 1))", false],
]) {
  const { f, g } = new WebAssembly.ComponentInstance(
    new WebAssembly.Component(wasmTextToBinary(`(component
      (import "log" (func $log (param "rep" s32)))
      (type $R (resource (rep i32)))
      (core func $R.new (canon resource.new $R))
      (core func $R.rep (canon resource.rep $R))
      (core func $R.drop (canon resource.drop $R))
      (core func $log' (canon lower (func $log)))
      (core module $M
        (import "" "R.new" (func $R.new (param i32) (result i32)))
        (import "" "R.rep" (func $R.rep (param i32) (result i32)))
        (import "" "R.drop" (func $R.drop (param i32)))
        (import "" "log" (func $log (param i32)))
        (memory (export "mem") 1)
        (global $r (mut i32) (i32.const 0))
        (func (export "realloc") (param i32 i32 i32 i32) (result i32)
          ${during === "realloc" ? call : ""}
          (i32.const 16))
        (func (export "post-return") (param i32)
          ${during === "post-return" ? call : ""})
        (func (export "f") (param i32 i32) (result i32)
          (global.set $r (call $R.new (i32.const 1)))
          (i32.const 0))
        (func (export "g") (result i32) (i32.const 0)))
      (core instance $m (instantiate $M (with "" (instance
        (export "R.new" (func $R.new))
        (export "R.rep" (func $R.rep))
        (export "R.drop" (func $R.drop))
        (export "log" (func $log'))))))
      (func (export "f") (param "s" string) (result u32)
        (canon lift (core func $m "f")
          (memory (core memory $m "mem")) (realloc (core func $m "realloc"))
          (post-return (core func $m "post-return"))))
      (func (export "g") (result u32)
        (canon lift (core func $m "g")))
    )`)), { log: () => {} }).exports;
  if (allowed) {
    assertEq(f(""), 0);
    assertEq(f("x"), 0);
  } else {
    assertErrorMessage(() => f(during === "realloc" ? "x" : ""),
                       WebAssembly.RuntimeError,
                       /cannot be left during realloc or post-return/);
    assertErrorMessage(() => g(), WebAssembly.RuntimeError, /locked down/);
  }
}
