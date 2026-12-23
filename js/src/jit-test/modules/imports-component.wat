;; Assembled with the JS shell:
;;   os.file.writeTypedArrayToFile("imports-component.wasm",
;;     wasmTextToBinary(os.file.readFile("imports-component.wat")))
(module
  (import "component-exports.wasm" "add" (func $add (param i32 i32) (result i32)))
  (func (export "addViaComponent") (param i32 i32) (result i32)
    (call $add (local.get 0) (local.get 1))))
