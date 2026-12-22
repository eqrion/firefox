// |jit-test| skip-if: !wasmComponentsEnabled()

// The instance may not leave during realloc and post-return, so lowered imports
// trap there, which locks down the instance.
for (const during of ["realloc", "post-return"]) {
  const call = "(call $log (i32.const 1))";
  const { f, g } = new WebAssembly.ComponentInstance(
    new WebAssembly.Component(wasmTextToBinary(`(component
      (import "log" (func $log (param "rep" s32)))
      (core func $log' (canon lower (func $log)))
      (core module $M
        (import "" "log" (func $log (param i32)))
        (memory (export "mem") 1)
        (func (export "realloc") (param i32 i32 i32 i32) (result i32)
          ${during === "realloc" ? call : ""}
          (i32.const 16))
        (func (export "post-return") (param i32)
          ${during === "post-return" ? call : ""})
        (func (export "f") (param i32 i32) (result i32) (i32.const 0))
        (func (export "g") (result i32) (i32.const 0)))
      (core instance $m (instantiate $M (with "" (instance
        (export "log" (func $log'))))))
      (func (export "f") (param "s" string) (result u32)
        (canon lift (core func $m "f")
          (memory (core memory $m "mem")) (realloc (core func $m "realloc"))
          (post-return (core func $m "post-return"))))
      (func (export "g") (result u32)
        (canon lift (core func $m "g")))
    )`)), { log: () => {} }).exports;
  assertErrorMessage(() => f(during === "realloc" ? "x" : ""),
                     WebAssembly.RuntimeError,
                     /cannot be left during realloc or post-return/);
  assertErrorMessage(() => g(), WebAssembly.RuntimeError, /locked down/);
}
