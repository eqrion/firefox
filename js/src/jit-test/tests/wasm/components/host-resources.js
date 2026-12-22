// |jit-test| skip-if: !wasmComponentsEnabled()

// Resources of imported resource types, whose values are JS objects.

// Resource type imports are read from constructors.
{
  const component = new WebAssembly.Component(wasmTextToBinary(`(component
    (import "r" (type (sub resource)))
  )`));
  for (const R of [undefined, null, true, 1, "Map", 1n, Symbol(), {}, [], Map.prototype]) {
    assertErrorMessage(() => new WebAssembly.ComponentInstance(component, { R }),
                       WebAssembly.LinkError, /not a constructor/);
  }
  for (const R of [class {}, Map, () => {}]) {
    new WebAssembly.ComponentInstance(component, { R });
  }
}
