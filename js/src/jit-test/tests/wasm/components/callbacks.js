// |jit-test| skip-if: !wasmComponentsEnabled()

// The web preview 2 convention of callbacks, which are resource types imported
// from `wasm:js/callbacks` and implemented by resource types the component
// exports with the same name.

const enabled = { builtins: ["js/callbacks"] };

// The component imports an `event-listener` callback, and passes one to
// `add-listener` when `register` is called with its closure pointer. The call
// method returns the closure pointer times 100 plus its argument, and the
// impl's destructor calls `dropped` with the closure pointer. With `cast`,
// `to-listener` casts a borrow of the imported `thing` to an event-listener.
function callbacksComponent({
  hostCtorParam = "u64",
  guestCtorParam = "u64",
  exportCall = true,
  extraCallbackExport = "",
  start = false,
  init = false,
  cast = false,
  options = enabled,
} = {}) {
  return new WebAssembly.Component(wasmTextToBinary(`(component
    (import "wasm:js/callbacks" (instance $callbacks
      (export "event-listener" (type $a (sub resource)))
      (export "[constructor]event-listener" (func
        (param "closure-ptr" ${hostCtorParam})
        (result (own $a))))
      ${extraCallbackExport}
    ))
    (alias export $callbacks "event-listener" (type $event-listener))
    (alias export $callbacks "[constructor]event-listener" (func $new-listener))
    (import "host" (instance $host
      (export "add-listener" (func (param "listener" (borrow $event-listener))))
      (export "dropped" (func (param "closure-ptr" u32)))))
    (alias export $host "add-listener" (func $add-listener))
    (alias export $host "dropped" (func $dropped))
    ${cast ? `(import "thing" (type $thing (sub resource)))
              (import "wasm:js/cast" (instance $cast
                (export "to-listener" (func (param "x" (borrow $thing))
                  (result (own $event-listener))))))
              (alias export $cast "to-listener" (func $to-listener))
              (core func $to-listener' (canon lower (func $to-listener)))
              (core func $drop-thing (canon resource.drop $thing))` : ""}

    (core func $new-listener' (canon lower (func $new-listener)))
    (core func $add-listener' (canon lower (func $add-listener)))
    (core func $dropped' (canon lower (func $dropped)))
    (core func $drop-listener (canon resource.drop $event-listener))
    (core module $Dtor
      (import "" "dropped" (func $dropped (param i32)))
      (func (export "dtor") (param i32) (call $dropped (local.get 0))))
    (core instance $dtor (instantiate $Dtor
      (with "" (instance (export "dropped" (func $dropped'))))))
    (type $impl (resource (rep i32) (dtor (core func $dtor "dtor"))))
    (core func $impl.new (canon resource.new $impl))

    (core module $M
      (import "" "new-listener" (func $new-listener (param ${hostCtorParam === "u64" ? "i64" : "i32"}) (result i32)))
      (import "" "add-listener" (func $add-listener (param i32)))
      (import "" "drop-listener" (func $drop-listener (param i32)))
      (import "" "impl.new" (func $impl.new (param i32) (result i32)))
      ${cast ? `(import "" "to-listener" (func $to-listener (param i32) (result i32)))
                (import "" "drop-thing" (func $drop-thing (param i32)))
                (func (export "to-listener") (param i32) (result i32)
                  (call $to-listener (local.get 0))
                  (call $drop-thing (local.get 0)))` : ""}
      (func $register (export "register") (param i64)
        (local $h i32)
        (local.set $h (call $new-listener
          (local.get 0) ${hostCtorParam === "u64" ? "" : "i32.wrap_i64"}))
        (call $add-listener (local.get $h))
        (call $drop-listener (local.get $h)))
      (func (export "impl-new") (param ${guestCtorParam === "u64" ? "i64" : "i32"}) (result i32)
        (call $impl.new (local.get 0) ${guestCtorParam === "u64" ? "i32.wrap_i64" : ""}))
      (func (export "impl-call") (param i32 i32) (result i32)
        (i32.add (i32.mul (local.get 0) (i32.const 100)) (local.get 1)))
      (func (export "init") (call $register (i64.const 9)))
      (func (export "use-listener") (param i32) (call $drop-listener (local.get 0)))
      ${start ? `(func $start (call $register (i64.const 1))) (start $start)` : ""})
    (core instance $m (instantiate $M (with "" (instance
      (export "new-listener" (func $new-listener'))
      (export "add-listener" (func $add-listener'))
      (export "drop-listener" (func $drop-listener))
      (export "impl.new" (func $impl.new))
      ${cast ? `(export "to-listener" (func $to-listener'))
                (export "drop-thing" (func $drop-thing))` : ""}))))

    (export $impl' "event-listener" (type $impl))
    (func (export "[constructor]event-listener") (param "closure-ptr" ${guestCtorParam})
      (result (own $impl'))
      (canon lift (core func $m "impl-new")))
    ${exportCall ? `(func (export "[method]event-listener.call")
      (param "self" (borrow $impl')) (param "x" u32) (result u32)
      (canon lift (core func $m "impl-call")))` : ""}
    (func (export "register") (param "closure-ptr" u64)
      (canon lift (core func $m "register")))
    (func (export "use-listener") (param "listener" (borrow $event-listener))
      (canon lift (core func $m "use-listener")))
    ${cast ? `(func (export "to-listener") (param "x" (borrow $thing))
                (result (own $event-listener))
                (canon lift (core func $m "to-listener")))` : ""}
    ${init ? `(func $init (canon lift (core func $m "init")))
              (export "init" (external-id "wasm:js/init") (func $init))` : ""}
  )`), options);
}

function instantiate(component) {
  const listeners = [];
  const dropped = [];
  const { exports } = new WebAssembly.ComponentInstance(component, {
    Thing: Function,
    host: {
      addListener: listener => listeners.push(listener),
      dropped: ptr => dropped.push(ptr),
    },
  });
  return { exports, listeners, dropped };
}

// A callback is a function that calls the call method of the impl that the
// guest constructed for it.
{
  const { exports, listeners, dropped } = instantiate(callbacksComponent());
  assertDeepEq(Reflect.ownKeys(exports).sort(), ["EventListener", "register", "useListener"]);
  exports.register(7n);
  exports.register(8n);
  assertEq(listeners.length, 2);
  assertEq(typeof listeners[0], "function");
  assertEq(listeners[0](5), 705);
  assertEq(listeners[0].call({}, 6), 706);
  assertEq(listeners[1](5), 805);

  // Dropping the guest's handle to a callback doesn't drop the impl, which is
  // dropped once the callback is unreachable.
  assertDeepEq(dropped, []);
  listeners.length = 0;
  gc();
  drainJobQueue();
  assertDeepEq(dropped.sort(), [7, 8]);
}

// The callback constructor's prototype is the prototype of its callbacks.
{
  const { exports, listeners } = instantiate(callbacksComponent());
  exports.register(1n);
  const [listener] = listeners;
  const ctor = Object.getPrototypeOf(listener).constructor;
  assertEq(typeof ctor, "function");
  assertEq(ctor.name, "EventListener");
  assertEq(listener instanceof ctor, true);
  assertEq(listener instanceof Function, true);
  assertEq(Object.getPrototypeOf(ctor.prototype), Function.prototype);
  assertErrorMessage(() => ctor(1n), TypeError, /must be invoked with 'new'/);
  const constructed = new ctor(3n);
  assertEq(constructed(4), 304);
}

// Callbacks are brand checked by the callback constructor that constructed
// them, rather than with `instanceof`.
{
  const { exports, listeners } = instantiate(callbacksComponent());
  exports.register(1n);
  const [listener] = listeners;
  exports.useListener(listener);
  const ctor = Object.getPrototypeOf(listener).constructor;
  exports.useListener(new ctor(2n));
  for (const fake of [Object.setPrototypeOf(() => {}, ctor.prototype),
                      Object.create(ctor.prototype)]) {
    assertEq(fake instanceof ctor, true);
    assertErrorMessage(() => exports.useListener(fake), TypeError,
                       /not a resource of the expected type/);
  }
  const other = instantiate(callbacksComponent());
  other.exports.register(1n);
  assertErrorMessage(() => exports.useListener(other.listeners[0]), TypeError,
                     /not a resource of the expected type/);
}

// Casts can return callbacks, which are brand checked by their callback
// constructor.
{
  const { exports, listeners } = instantiate(callbacksComponent({
    cast: true,
    options: { builtins: ["js/callbacks", "js/cast"] },
  }));
  exports.register(1n);
  const [listener] = listeners;
  assertEq(exports.toListener(listener), listener);
  const fake = Object.setPrototypeOf(() => {}, Object.getPrototypeOf(listener));
  assertErrorMessage(() => exports.toListener(fake), WebAssembly.RuntimeError,
                     /exception thrown by a component function import/);
}

// Callbacks can't be constructed before the component is instantiated, such
// as in a core start function, but can be in `wasm:js/init`.
{
  assertErrorMessage(() => instantiate(callbacksComponent({ start: true })),
                     WebAssembly.RuntimeError,
                     /exception thrown by a component function import/);
  const { listeners } = instantiate(callbacksComponent({ init: true }));
  assertEq(listeners.length, 1);
  assertEq(listeners[0](1), 901);
}

// The guest must implement each callback.
assertErrorMessage(() => instantiate(callbacksComponent({ exportCall: false })),
                   TypeError, /callback 'event-listener' needs an exported resource type/);

// Constructors of callbacks and impls must take a single u64.
for (const params of [{ hostCtorParam: "u32" }, { guestCtorParam: "u32" }]) {
  assertErrorMessage(() => instantiate(callbacksComponent(params)), TypeError,
                     /constructors of callback 'event-listener' must take a single u64/);
}

// `wasm:js/callbacks` can only export callbacks and their constructors.
for (const extraCallbackExport of [
  `(export "f" (func))`,
  `(export "[method]event-listener.call" (func (param "self" (borrow $a))))`,
]) {
  assertErrorMessage(() => instantiate(callbacksComponent({ extraCallbackExport })),
                     TypeError, /is not a callback or the constructor of one/);
}

// Without the builtin, `wasm:js/callbacks` is read from the imports object.
{
  const component = callbacksComponent({ options: {} });
  assertErrorMessage(() => instantiate(component), WebAssembly.LinkError,
                     /wasm:js\/callbacks/);
}
