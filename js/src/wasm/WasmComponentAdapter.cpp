/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "wasm/WasmComponentAdapter.h"

#ifdef ENABLE_WASM_COMPONENTS

#  include "ds/OffsetsRange.h"
#  include "ds/TypedIndex.h"
#  include "js/CallAndConstruct.h"
#  include "js/friend/ErrorMessages.h"  // js::GetErrorMessage, JSMSG_*
#  include "vm/JSFunction.h"
#  include "wasm/WasmBinary.h"
#  include "wasm/WasmBuiltinModule.h"
#  include "wasm/WasmComponentBuiltins.h"
#  include "wasm/WasmFeatures.h"
#  include "wasm/WasmGenerator.h"
#  include "wasm/WasmInstance.h"
#  include "wasm/WasmJS.h"
#  include "wasm/WasmValidate.h"

#  include "vm/JSObject-inl.h"
#  include "wasm/WasmInstance-inl.h"

using namespace js;
using namespace js::wasm;

// Every adapter module imports its WasmComponentInstanceObject as this
// immutable externref global, for builtins that need the instance.
static constexpr uint32_t SelfInstanceGlobalIndex = 0;

namespace {

// The index of a local of an adapter function.
class LocalTag;
using Local = TypedIndex<LocalTag>;

// The locals that a component value's flattened core wasm values are stored
// in, which are always consecutive.
using LocalRange = OffsetsRange<uint32_t>;
using LocalRangeVector = Vector<LocalRange, 8, SystemAllocPolicy>;

// Where the core representation of a component value is: either flattened
// into locals, or stored in memory at a pointer (held in a local) plus an
// offset.
class ValueLoc {
  LocalRange flat_;
  mozilla::Maybe<Local> pointerLocal_;
  uint32_t pointerOffset_ = 0;

 public:
  static ValueLoc flat(const LocalRange& locals) {
    ValueLoc loc;
    loc.flat_ = locals;
    return loc;
  }
  static ValueLoc memory(Local pointerLocal, uint32_t pointerOffset) {
    ValueLoc loc;
    loc.pointerLocal_.emplace(pointerLocal);
    loc.pointerOffset_ = pointerOffset;
    return loc;
  }

  bool inMemory() const { return pointerLocal_.isSome(); }
  const LocalRange& flatLocals() const {
    MOZ_ASSERT(!inMemory());
    return flat_;
  }
  Local pointerLocal() const {
    MOZ_ASSERT(inMemory());
    return *pointerLocal_;
  }
  uint32_t pointerOffset() const {
    MOZ_ASSERT(inMemory());
    return pointerOffset_;
  }

  // The location of the i32 at `index` of a value made of i32s, like a string.
  ValueLoc i32At(uint32_t index) const {
    return inMemory() ? memory(*pointerLocal_, pointerOffset_ + 4 * index)
                      : flat(LocalRange(flat_.start + index, 1));
  }
};

using ValueLocVector = Vector<ValueLoc, 8, SystemAllocPolicy>;

}  // namespace

//////////////////////////////////////////////////////////////////////////////
//
// Canonical ABI types.

static bool ParamsContainBorrow(const ComponentFuncType& funcType) {
  return std::any_of(funcType.paramTypes.begin(), funcType.paramTypes.end(),
                     [](const ComponentType& t) { return t.containsBorrow(); });
}

// Gets the tuple of a function's params if the canonical ABI passes them in
// memory.
[[nodiscard]] static bool GetParamsTupleIfInMemory(
    const ComponentFuncType& funcType,
    const FlattenedFuncType& flattenedFuncType,
    mozilla::Maybe<ComponentType>* tuple) {
  if (!flattenedFuncType.paramsInMemory) {
    return true;
  }
  // TODO(wasm-cm): Restructuring func and tuple types could get rid of a copy
  // here.
  ComponentTypeVector types;
  ComponentType tupleType;
  if (!types.appendAll(funcType.paramTypes) ||
      !ComponentType::tuple(std::move(types), &tupleType)) {
    return false;
  }
  tuple->emplace(std::move(tupleType));
  return true;
}

// Computes the location of each field of a tuple or record at `loc`.
[[nodiscard]] static bool GetFieldLocs(const ComponentTypeVector& fieldTypes,
                                       const ValueLoc& loc,
                                       ValueLocVector* fieldLocs) {
  if (!loc.inMemory()) {
    ValTypeVector flatTypes;
    ValTypeRangeVector flatRanges;
    if (!FlattenTypes(fieldTypes, &flatTypes, &flatRanges)) {
      return false;
    }
    for (const ValTypeRange& range : flatRanges) {
      if (!fieldLocs->append(ValueLoc::flat(LocalRange(
              loc.flatLocals().start + range.start, range.size())))) {
        return false;
      }
    }
    return true;
  }

  uint32_t offset = 0;
  for (const ComponentType& fieldType : fieldTypes) {
    offset = RoundUp(offset, CanonAlignment(fieldType));
    if (!fieldLocs->append(ValueLoc::memory(loc.pointerLocal(),
                                            loc.pointerOffset() + offset))) {
      return false;
    }
    offset += CanonElemSize(fieldType);
  }
  return true;
}

// How a scalar is loaded from and stored to memory, and its flat type.
struct ScalarMemoryOps {
  Op load;
  Op store;
  uint32_t alignLog2;
  ValType flatType;
};

static ScalarMemoryOps GetScalarMemoryOps(ComponentTypeKind kind) {
  switch (kind) {
    case ComponentTypeKind::Bool:
    case ComponentTypeKind::U8:
      return {Op::I32Load8U, Op::I32Store8, 0, ValType::I32};
    case ComponentTypeKind::S8:
      return {Op::I32Load8S, Op::I32Store8, 0, ValType::I32};
    case ComponentTypeKind::U16:
      return {Op::I32Load16U, Op::I32Store16, 1, ValType::I32};
    case ComponentTypeKind::S16:
      return {Op::I32Load16S, Op::I32Store16, 1, ValType::I32};
    case ComponentTypeKind::S32:
    case ComponentTypeKind::U32:
    case ComponentTypeKind::Char:
      return {Op::I32Load, Op::I32Store, 2, ValType::I32};
    case ComponentTypeKind::S64:
    case ComponentTypeKind::U64:
      return {Op::I64Load, Op::I64Store, 3, ValType::I64};
    case ComponentTypeKind::F32:
      return {Op::F32Load, Op::F32Store, 2, ValType::F32};
    case ComponentTypeKind::F64:
      return {Op::F64Load, Op::F64Store, 3, ValType::F64};
    default:
      MOZ_CRASH("not a scalar type");
  }
}

// The memory ops of an unsigned integer of `size` bytes, which is how
// discriminants and flags are stored.
static ScalarMemoryOps GetUintMemoryOps(uint32_t size) {
  switch (size) {
    case 1:
      return GetScalarMemoryOps(ComponentTypeKind::U8);
    case 2:
      return GetScalarMemoryOps(ComponentTypeKind::U16);
    default:
      MOZ_ASSERT(size == 4);
      return GetScalarMemoryOps(ComponentTypeKind::U32);
  }
}

static ScalarMemoryOps GetDiscriminantMemoryOps(const ComponentType& type) {
  return GetUintMemoryOps(CanonVariantDiscriminantSize(type));
}

// How a variant-like type (variant, union, enum, option, or result) is
// represented in JS.
enum class VariantRepr {
  // An object with a `kind`, and a `value` if the case has a payload. This is
  // for variants, results outside of return position, and options that are the
  // payload of an option.
  Object,
  // undefined, or the payload. This is for other options.
  Optional,
  // The case's label. This is for enums.
  Label,
  // The payload. This is for unions.
  Payload,
};

// The representation of a variant-like type, which is `parentIsOption` if it is
// the payload of an option.
static VariantRepr GetVariantRepr(const ComponentType& type,
                                  bool parentIsOption) {
  switch (type.kind()) {
    case ComponentTypeKind::Enum:
      return VariantRepr::Label;
    case ComponentTypeKind::Union:
      return VariantRepr::Payload;
    case ComponentTypeKind::Option:
      return parentIsOption ? VariantRepr::Object : VariantRepr::Optional;
    default:
      return VariantRepr::Object;
  }
}

namespace {

struct VariantCase {
  mozilla::Span<const char> label;
  mozilla::Maybe<ComponentType> type;
};
using VariantCaseVector = Vector<VariantCase, 4, SystemAllocPolicy>;

}  // namespace

[[nodiscard]] static bool GetVariantCases(const ComponentType& type,
                                          VariantCaseVector* cases) {
  switch (type.kind()) {
    case ComponentTypeKind::Variant:
    case ComponentTypeKind::Union:
      for (const ComponentVariantCase& c : type.asVariant()) {
        if (!cases->append(VariantCase{c.name.utf8Bytes(), c.type})) {
          return false;
        }
      }
      return true;
    case ComponentTypeKind::Enum:
      for (const CacheableName& label : type.asEnum()) {
        if (!cases->append(
                VariantCase{label.utf8Bytes(), mozilla::Nothing()})) {
          return false;
        }
      }
      return true;
    case ComponentTypeKind::Option:
      return cases->append(VariantCase{mozilla::MakeStringSpan("none"),
                                       mozilla::Nothing()}) &&
             cases->append(VariantCase{mozilla::MakeStringSpan("some"),
                                       mozilla::Some(type.asOption())});
    case ComponentTypeKind::Result: {
      ComponentResultType result = type.asResult();
      return cases->append(
                 VariantCase{mozilla::MakeStringSpan("ok"), result.type}) &&
             cases->append(VariantCase{mozilla::MakeStringSpan("error"),
                                       result.errorType});
    }
    default:
      MOZ_CRASH("not a variant-like type");
  }
}

// The location of the payload of the variant at `loc`.
static ValueLoc GetPayloadLoc(const ComponentType& type, const ValueLoc& loc) {
  if (loc.inMemory()) {
    return ValueLoc::memory(
        loc.pointerLocal(),
        loc.pointerOffset() + CanonVariantPayloadOffset(type));
  }
  return ValueLoc::flat(
      LocalRange(loc.flatLocals().start + 1, loc.flatLocals().size() - 1));
}

// Gets the flat types of the payloads of all the cases of a variant.
[[nodiscard]] static bool GetJoinedTypes(const ComponentType& type,
                                         ValTypeVector* joinedTypes) {
  ValTypeVector flatTypes;
  return FlattenType(type, &flatTypes) &&
         joinedTypes->append(flatTypes.begin() + 1, flatTypes.end());
}

//////////////////////////////////////////////////////////////////////////////
//
// AdapterBuilder.

namespace {

// Builds and instantiates a module whose only defined function is an adapter,
// along with the imports it needs, and emits the adapter's code.
//
// The adapters for lift/lower and the resource builtins subclass this to add
// their own logic.
//
// Any OOM from emitting an instruction or local is deferred until 'finish()'
// so that most codegen can ignore failure.
class MOZ_STACK_CLASS AdapterBuilder {
  JSContext* cx_;
  MutableModuleMetadata moduleMeta_;
  MutableCodeMetadata codeMeta_;
  Rooted<ImportValues> imports_;
  uint32_t adapterFuncIndex_ = UINT32_MAX;
  uint32_t liftCallEnteredGuestGlobal_ = UINT32_MAX;
  uint32_t mayLeaveGlobal_ = UINT32_MAX;
  uint32_t numParams_ = 0;
  ValTypeVector locals_;
  Bytes code_;
  mozilla::Maybe<Encoder> encoder_;
  bool oom_ = false;
  bool tooManyLocals_ = false;

  // Whether we've started to emit the adapter function yet.
  bool startedAdapterFunc() const { return adapterFuncIndex_ != UINT32_MAX; }

  // Whether we must record when a call into the guest happens.
  bool shouldRecordEnteredGuest() const {
    return liftCallEnteredGuestGlobal_ != UINT32_MAX;
  }

  Encoder& encoder() { return *encoder_; }
  void check(bool ok) {
    if (!ok) {
      oom_ = true;
    }
  }
  void varU32(uint32_t value) { check(encoder().writeVarU32(value)); }
  void fixedU8(uint8_t value) { check(encoder().writeFixedU8(value)); }

 public:
  explicit AdapterBuilder(JSContext* cx) : cx_(cx), imports_(cx) {}

  [[nodiscard]] bool init(Handle<WasmComponentInstanceObject*> instanceObj);
  [[nodiscard]] bool addSelfInstanceGlobal(
      Handle<WasmComponentInstanceObject*> instanceObj);
  [[nodiscard]] bool addLiftCallEnteredGuestGlobal(
      Handle<WasmComponentInstanceObject*> instanceObj);

  // Imports a global object of the component instance.
  [[nodiscard]] bool importGlobal(WasmGlobalObject* global,
                                  uint32_t* globalIndex);

  JSContext* cx() const { return cx_; }

  // Imports a wasm function with its own type. Function imports must all be
  // added before the adapter function.
  [[nodiscard]] bool importWasmFunc(HandleFunction func, uint32_t* funcIndex);

  // Imports a function that is called like a JS function with this signature,
  // even if it is a wasm function.
  [[nodiscard]] bool importJSFunc(HandleObject func, ValTypeVector&& params,
                                  ValTypeVector&& results, uint32_t* funcIndex);

  // Imports the memory for the canonical ABI as memory 0.
  [[nodiscard]] bool importMemory(Handle<WasmMemoryObject*> memory);

  // Defines the adapter function, whose code is then emitted.
  [[nodiscard]] bool defineAdapterFunc(ValTypeVector&& params,
                                       ValTypeVector&& results);
  [[nodiscard]] bool defineAdapterFuncWithType(const TypeDef& funcType);

  // Compiles and instantiates the module, and gets its adapter function.
  [[nodiscard]] bool finish(MutableHandleFunction result);

 protected:
  using Id = BuiltinModuleFuncId;

  Local addLocal(ValType type);
  Local addExternRefLocal() { return addLocal(ValType(RefType::extern_())); }
  // Adds a local for each of `flatTypes`.
  LocalRange addLocalSpan(mozilla::Span<const ValType> flatTypes);

  void op(Op op) { check(encoder().writeOp(op)); }
  void end() { op(Op::End); }
  void localGet(Local local) {
    op(Op::LocalGet);
    varU32(local.index);
  }
  void localSet(Local local) {
    op(Op::LocalSet);
    varU32(local.index);
  }
  void localGetRange(const LocalRange& locals) {
    for (uint32_t i = locals.start; i < locals.end; i++) {
      localGet(Local(i));
    }
  }
  void globalGet(uint32_t index) {
    op(Op::GlobalGet);
    varU32(index);
  }
  void globalSet(uint32_t index) {
    op(Op::GlobalSet);
    varU32(index);
  }
  // Pushes the WasmComponentInstanceObject.
  void selfGet() { globalGet(SelfInstanceGlobalIndex); }
  // Records that the current call has entered the guest.
  void enterGuest() {
    if (!shouldRecordEnteredGuest()) {
      return;
    }
    i32Const(1);
    globalSet(liftCallEnteredGuestGlobal_);
  }
  // Records that the current call has left the guest for good.
  void exitGuest() {
    MOZ_ASSERT(shouldRecordEnteredGuest());
    i32Const(0);
    globalSet(liftCallEnteredGuestGlobal_);
  }
  void i32Const(int32_t value) {
    op(Op::I32Const);
    check(encoder().writeVarS32(value));
  }
  void refNullExtern() {
    op(Op::RefNull);
    fixedU8(uint8_t(TypeCode::ExternRef));
  }
  void zero(ValType type);
  void call(uint32_t funcIndex) {
    op(Op::Call);
    varU32(funcIndex);
  }
  void callBuiltin(BuiltinModuleFuncId id) {
    check(encoder().writeOp(MozOp::CallBuiltinModuleFunc));
    varU32(uint32_t(id));
  }

  // Loads and stores from memory 0.
  void memoryAccess(Op opcode, uint32_t alignLog2, uint32_t offset) {
    this->op(opcode);
    varU32(alignLog2);
    varU32(offset);
  }

  // Begins a block with no params and zero or one result.
  void block(Op op, mozilla::Maybe<ValType> result = mozilla::Nothing());
  // Begins a try_table that branches to `depth` on any exception.
  void tryTableCatchAll(uint32_t depth,
                        mozilla::Maybe<ValType> result = mozilla::Nothing());
  // Begins a try_table with no result that branches to `depth` with the
  // exnref on any exception.
  void tryTableCatchAllRef(uint32_t depth);
  void br(uint32_t depth) {
    op(Op::Br);
    varU32(depth);
  }
  void brIf(uint32_t depth) {
    op(Op::BrIf);
    varU32(depth);
  }
  // Branches to depth `i` for `i` in [0, count), and to depth `count`
  // otherwise.
  void brTableCases(uint32_t count);

  // Traps for `reason`:
  //
  //   (call $ComponentTrap (i32.const reason))
  //   unreachable
  void trap(AdapterTrap reason);
  // Throws a TypeError for `reason`, like trap().
  void throwTypeError(AdapterTypeError reason);
  // Throws a TypeError unless the JS value in `jsValue` is an object:
  //
  //   (if (i32.eqz (call $ComponentIsJSObject $jsValue))
  //     (call $ComponentThrowTypeError (i32.const ObjectRequired))
  //     unreachable)
  void emitCheckObject(Local jsValue);

  // Emits `emitBody`, trapping for `reason` if it throws.
  template <typename F>
  [[nodiscard]] bool trapIfThrow(AdapterTrap reason, F emitBody);

  // Calls a function of the guest, trapping if it throws. `emitArgs` emits
  // the arguments:
  //
  //   block (result T)?
  //     block
  //       try_table (result T)? (catch_all 0)
  //         ;; emitArgs()
  //         call $func
  //       end
  //       br 1
  //     end
  //     (call $ComponentTrap (i32.const UncaughtException))
  //     unreachable
  //   end
  template <typename F>
  void callGuest(uint32_t funcIndex, mozilla::Maybe<ValType> result,
                 F emitArgs);

  // Pushes a JS value, which is imported as an immutable externref global.
  [[nodiscard]] bool pushValue(HandleValue value);

  // Gets and sets a scalar with `ops` at `loc`.
  void emitGetScalar(const ScalarMemoryOps& ops, const ValueLoc& loc);
  void emitSetScalar(const ScalarMemoryOps& ops, const ValueLoc& loc);
  // Gets and sets the i32 at `index` of a value made of i32s, like a string.
  void emitGetI32(const ValueLoc& loc, uint32_t index);
  void emitSetI32(const ValueLoc& loc, uint32_t index);
  // Gets the pointer and length of the string or list at `loc` into
  // `ptrLocal` and `lengthLocal`, and sets them from those locals.
  void emitGetPtrLength(const ValueLoc& loc, Local ptrLocal, Local lengthLocal);
  void emitSetPtrLength(const ValueLoc& loc, Local ptrLocal, Local lengthLocal);

  // Reinterprets the bits of a numeric value from `from` to `to`, wrapping or
  // zero-extending between i32 and i64.
  void emitReinterpretNumeric(ValType from, ValType to);

  // Emits a branch on the case index pushed by `emitIndex` to the code of each
  // case of a variant, with `emitCase(i, depth)` emitting the code for case
  // `i`, which branches to `depth` to finish. `emitDefault` emits the code for
  // an index that is not a case:
  //
  //   block $done
  //     block $default
  //       (block $case)*
  //         ;; emitIndex()
  //         br_table $case* $default
  //       end
  //       ;; emitCase(0, $done)
  //       ...
  //     end
  //     ;; emitDefault()
  //   end
  template <typename E, typename F, typename G>
  [[nodiscard]] bool emitCaseSwitch(size_t numCases, E emitIndex, F emitCase,
                                    G emitDefault);

  // Emits a loop over `i` from 0 to `count`, where `elemPtr` is `ptr` plus
  // `i * elemSize`, with `emitBody` emitting the body:
  //
  //   (local.set $i (i32.const 0))
  //   (local.set $elemPtr $ptr)
  //   block $done
  //     loop $loop
  //       (br_if $done (i32.ge_u $i $count))
  //       ;; emitBody()
  //       (local.set $elemPtr (i32.add $elemPtr (i32.const elemSize)))
  //       (local.set $i (i32.add $i (i32.const 1)))
  //       br $loop
  //     end
  //   end
  template <typename F>
  [[nodiscard]] bool emitListLoop(Local ptr, Local count, uint32_t elemSize,
                                  Local i, Local elemPtr, F emitBody);

  // Traps unless `ptr` is aligned for `type` and all of `type` fits in memory.
  void emitCheckPointer(const ComponentType& type, Local ptr);
  // Traps unless `ptr` is aligned, and the `count` elements of `elemSize`
  // bytes at `ptr` are in memory.
  void emitCheckRange(Local ptr, Local count, uint32_t elemSize,
                      uint32_t alignment);

  // Sets the canonical ABI's may_leave, which is cleared while calling realloc
  // and post-return.
  void emitSetMayLeave(bool mayLeave);
  // Traps unless may_leave is set:
  //
  //   (if (i32.eqz (global.get $mayLeave))
  //     (call $ComponentTrap (i32.const MayNotLeave))
  //     unreachable)
  void emitCheckMayLeave();
};

}  // namespace

bool AdapterBuilder::init(Handle<WasmComponentInstanceObject*> instanceObj) {
  FeatureOptions options;
  options.isBuiltinModule = true;
  SharedCompileArgs compileArgs = CompileArgs::buildAndReport(
      cx_, ScriptedCaller::selfHosted(cx_), options);
  if (!compileArgs) {
    return false;
  }

  moduleMeta_ = js_new<ModuleMetadata>();
  if (!moduleMeta_ || !moduleMeta_->init(*compileArgs)) {
    ReportOutOfMemory(cx_);
    return false;
  }
  codeMeta_ = moduleMeta_->codeMeta;

  if (!addSelfInstanceGlobal(instanceObj)) {
    return false;
  }

  if (!importGlobal(instanceObj->instance().mayLeaveGlobal(),
                    &mayLeaveGlobal_)) {
    return false;
  }
  return true;
}

bool AdapterBuilder::addSelfInstanceGlobal(
    Handle<WasmComponentInstanceObject*> instanceObj) {
  MOZ_RELEASE_ASSERT(codeMeta_->globals.length() == SelfInstanceGlobalIndex);
  GlobalType selfType(ValType(RefType::extern_()), /*isMutable=*/false);
  Rooted<Val> self(cx_, Val(ValType(RefType::extern_()),
                            AnyRef::fromJSObject(*instanceObj)));
  if (!moduleMeta_->addImportedGlobal(selfType, CacheableName(),
                                      CacheableName()) ||
      !imports_.get().appendGlobal(self)) {
    ReportOutOfMemory(cx_);
    return false;
  }

  return true;
}

bool AdapterBuilder::addLiftCallEnteredGuestGlobal(
    Handle<WasmComponentInstanceObject*> instanceObj) {
  return importGlobal(instanceObj->instance().liftCallEnteredGuestGlobal(),
                      &liftCallEnteredGuestGlobal_);
}

bool AdapterBuilder::importGlobal(WasmGlobalObject* global,
                                  uint32_t* globalIndex) {
  Rooted<WasmGlobalObject*> globalObj(cx_, global);
  *globalIndex = codeMeta_->globals.length();
  if (!moduleMeta_->addImportedGlobal(
          GlobalType(global->type(), global->isMutable()), CacheableName(),
          CacheableName()) ||
      !imports_.get().appendGlobal(globalObj)) {
    ReportOutOfMemory(cx_);
    return false;
  }
  return true;
}

bool AdapterBuilder::importWasmFunc(HandleFunction func, uint32_t* funcIndex) {
  MOZ_ASSERT(func->isWasm());
  MOZ_ASSERT(!startedAdapterFunc());

  // Import the function with its own type definition, so that linking it is
  // an exact type match.
  const TypeDef* typeDef = func->wasmTypeDef();
  uint32_t typeIndex =
      codeMeta_->types->length() + typeDef->recGroup().indexOf(typeDef);
  *funcIndex = codeMeta_->funcs.length();
  if (!codeMeta_->types->addRecGroup(&typeDef->recGroup()) ||
      !moduleMeta_->addImportedFuncWithType(typeIndex, CacheableName(),
                                            CacheableName()) ||
      !imports_.get().funcs.append(func)) {
    ReportOutOfMemory(cx_);
    return false;
  }
  return true;
}

bool AdapterBuilder::importJSFunc(HandleObject func, ValTypeVector&& params,
                                  ValTypeVector&& results,
                                  uint32_t* funcIndex) {
  MOZ_ASSERT(!startedAdapterFunc());

  // A wasm function would otherwise be linked directly, which checks its type.
  if (func->is<JSFunction>() && func->as<JSFunction>().isWasm()) {
    codeMeta_->funcImportsAreJS = true;
  }

  *funcIndex = codeMeta_->funcs.length();
  if (!moduleMeta_->addImportedFunc(std::move(params), std::move(results),
                                    CacheableName(), CacheableName()) ||
      !imports_.get().funcs.append(func)) {
    ReportOutOfMemory(cx_);
    return false;
  }
  return true;
}

bool AdapterBuilder::importMemory(Handle<WasmMemoryObject*> memory) {
  MOZ_ASSERT(codeMeta_->memories.empty());
  MOZ_ASSERT(memory->addressType() == AddressType::I32 && !memory->isShared());
  Limits limits(/*initial=*/0, mozilla::Nothing(), Shareable::False,
                memory->pageSize());
  if (!moduleMeta_->addImportedMemory(limits, CacheableName(),
                                      CacheableName()) ||
      !imports_.get().memories.append(memory)) {
    ReportOutOfMemory(cx_);
    return false;
  }
  return true;
}

bool AdapterBuilder::defineAdapterFuncWithType(const TypeDef& funcType) {
  MOZ_ASSERT(!startedAdapterFunc());
  MOZ_ASSERT(funcType.recGroup().numTypes() == 1);
  adapterFuncIndex_ = codeMeta_->funcs.length();
  numParams_ = funcType.funcType().args().length();
  encoder_.emplace(code_, *codeMeta_->types);
  uint32_t typeIndex = codeMeta_->types->length();
  if (!codeMeta_->types->addRecGroup(&funcType.recGroup()) ||
      !moduleMeta_->addDefinedFuncWithType(typeIndex, /*declareForRef=*/true,
                                           mozilla::Some(CacheableName()))) {
    ReportOutOfMemory(cx_);
    return false;
  }
  return true;
}

bool AdapterBuilder::defineAdapterFunc(ValTypeVector&& params,
                                       ValTypeVector&& results) {
  MOZ_ASSERT(!startedAdapterFunc());
  adapterFuncIndex_ = codeMeta_->funcs.length();
  numParams_ = params.length();
  encoder_.emplace(code_, *codeMeta_->types);
  if (!moduleMeta_->addDefinedFunc(std::move(params), std::move(results),
                                   /*declareForRef=*/true,
                                   mozilla::Some(CacheableName()))) {
    ReportOutOfMemory(cx_);
    return false;
  }
  return true;
}

bool AdapterBuilder::finish(MutableHandleFunction result) {
  MOZ_ASSERT(startedAdapterFunc());

  // TODO(wasm-cm): this should be an implementation limit enforced by
  // validation.
  if (tooManyLocals_) {
    JS_ReportErrorASCII(cx_, "too many component function params");
    return false;
  }
  Bytes body;
  Encoder bodyEncoder(body, *codeMeta_->types);
  if (oom_ || !EncodeLocalEntries(bodyEncoder, locals_) ||
      !body.appendAll(code_) || !bodyEncoder.writeOp(Op::End)) {
    ReportOutOfMemory(cx_);
    return false;
  }

  CompilerEnvironment compilerEnv(
      CompileMode::Once,
      BaselineAvailable(cx_) ? Tier::Baseline : Tier::Optimized,
      DebugEnabled::False);
  compilerEnv.computeParameters();

  if (!moduleMeta_->prepareForCompile(compilerEnv.mode())) {
    ReportOutOfMemory(cx_);
    return false;
  }

  UniqueChars error;
  ModuleGenerator mg(*codeMeta_, compilerEnv, compilerEnv.initialState(),
                     nullptr, &error, nullptr);
  SharedModule module;
  if (mg.initializeCompleteTier() &&
      mg.compileFuncDef(adapterFuncIndex_,
                        CallSite::FIRST_VALID_BYTECODE_OFFSET, body.begin(),
                        body.end()) &&
      mg.finishFuncDefs()) {
    module = mg.finishModule(BytecodeBufferOrSource(), *moduleMeta_,
                             /*maybeCompleteTier2Listener=*/nullptr);
  }
  if (!module) {
    if (error) {
      // Adapter code is always valid, so this is a bug.
      MOZ_ASSERT_UNREACHABLE("invalid adapter code");
      JS_ReportErrorASCII(cx_, "invalid component adapter: %s", error.get());
      return false;
    }
    ReportOutOfMemory(cx_);
    return false;
  }

  Rooted<WasmInstanceObject*> instanceObj(cx_);
  if (!module->instantiate(cx_, imports_.get(), nullptr, &instanceObj)) {
    return false;
  }
  return WasmInstanceObject::getExportedFunction(cx_, instanceObj,
                                                 adapterFuncIndex_, result);
}

Local AdapterBuilder::addLocal(ValType type) {
  uint32_t index = numParams_ + locals_.length();
  if (index >= MaxLocals) {
    tooManyLocals_ = true;
    return Local(0);
  }
  check(locals_.append(type));
  return Local(index);
}

LocalRange AdapterBuilder::addLocalSpan(
    mozilla::Span<const ValType> flatTypes) {
  uint32_t base = numParams_ + locals_.length();
  if (base > MaxLocals || flatTypes.size() > MaxLocals - base) {
    tooManyLocals_ = true;
    return LocalRange(0, flatTypes.size());
  }
  check(locals_.append(flatTypes.data(), flatTypes.size()));
  return LocalRange(base, flatTypes.size());
}

void AdapterBuilder::zero(ValType type) {
  switch (type.kind()) {
    case ValType::I32:
      i32Const(0);
      return;
    case ValType::I64:
      op(Op::I64Const);
      check(encoder().writeVarS64(0));
      return;
    case ValType::F32:
      op(Op::F32Const);
      check(encoder().writeFixedF32(0));
      return;
    case ValType::F64:
      op(Op::F64Const);
      check(encoder().writeFixedF64(0));
      return;
    default:
      MOZ_CRASH("not a flat type");
  }
}

void AdapterBuilder::block(Op op, mozilla::Maybe<ValType> result) {
  this->op(op);
  if (result) {
    check(encoder().writeValType(*result));
  } else {
    fixedU8(uint8_t(TypeCode::BlockVoid));
  }
}

void AdapterBuilder::tryTableCatchAll(uint32_t depth,
                                      mozilla::Maybe<ValType> result) {
  block(Op::TryTable, result);
  varU32(1);
  fixedU8(0x2);
  varU32(depth);
}

void AdapterBuilder::tryTableCatchAllRef(uint32_t depth) {
  block(Op::TryTable);
  varU32(1);
  fixedU8(0x3);
  varU32(depth);
}

void AdapterBuilder::brTableCases(uint32_t count) {
  op(Op::BrTable);
  varU32(count);
  for (uint32_t i = 0; i < count; i++) {
    varU32(i);
  }
  varU32(count);
}

void AdapterBuilder::trap(AdapterTrap reason) {
  i32Const(int32_t(reason));
  callBuiltin(Id::ComponentTrap);
  op(Op::Unreachable);
}

void AdapterBuilder::throwTypeError(AdapterTypeError reason) {
  i32Const(int32_t(reason));
  callBuiltin(Id::ComponentThrowTypeError);
  op(Op::Unreachable);
}

void AdapterBuilder::emitCheckObject(Local jsValue) {
  localGet(jsValue);
  callBuiltin(Id::ComponentIsJSObject);
  op(Op::I32Eqz);
  block(Op::If);
  throwTypeError(AdapterTypeError::ObjectRequired);
  end();
}

template <typename F>
bool AdapterBuilder::trapIfThrow(AdapterTrap reason, F emitBody) {
  block(Op::Block);
  {
    block(Op::Block);
    {
      tryTableCatchAll(0);
      {
        if (!emitBody()) {
          return false;
        }
      }
      end();
      br(1);
    }
    end();
    trap(reason);
  }
  end();
  return true;
}

template <typename F>
void AdapterBuilder::callGuest(uint32_t funcIndex,
                               mozilla::Maybe<ValType> result, F emitArgs) {
  enterGuest();
  block(Op::Block, result);
  {
    block(Op::Block);
    {
      tryTableCatchAll(0, result);
      {
        emitArgs();
        call(funcIndex);
      }
      end();
      br(1);
    }
    end();
    trap(AdapterTrap::UncaughtException);
  }
  end();
}

bool AdapterBuilder::pushValue(HandleValue value) {
  Rooted<AnyRef> ref(cx_);
  if (!AnyRef::fromJSValue(cx_, value, &ref)) {
    return false;
  }

  // Append the value as an imported immutable global.
  //
  // TODO(wasm-cm): We should build a component wide index space of names and
  // import just a single name table to each adapter.
  uint32_t globalIndex = codeMeta_->globals.length();
  if (globalIndex >= MaxGlobals) {
    // Importing a single table would solve this.
    JS_ReportErrorASCII(cx_, "too many component names in canon builtin");
    return false;
  }

  Rooted<Val> val(cx_, Val(ValType(RefType::extern_()), ref));
  GlobalType type(ValType(RefType::extern_()), /*isMutable=*/false);
  if (!moduleMeta_->addImportedGlobal(type, CacheableName(), CacheableName()) ||
      !imports_.get().appendGlobal(val)) {
    ReportOutOfMemory(cx_);
    return false;
  }

  globalGet(globalIndex);
  return true;
}

void AdapterBuilder::emitGetScalar(const ScalarMemoryOps& ops,
                                   const ValueLoc& loc) {
  if (!loc.inMemory()) {
    localGet(Local(loc.flatLocals().start));
    return;
  }
  localGet(loc.pointerLocal());
  memoryAccess(ops.load, ops.alignLog2, loc.pointerOffset());
}

void AdapterBuilder::emitSetScalar(const ScalarMemoryOps& ops,
                                   const ValueLoc& loc) {
  if (!loc.inMemory()) {
    localSet(Local(loc.flatLocals().start));
    return;
  }
  Local value = addLocal(ops.flatType);
  localSet(value);
  localGet(loc.pointerLocal());
  localGet(value);
  memoryAccess(ops.store, ops.alignLog2, loc.pointerOffset());
}

void AdapterBuilder::emitGetI32(const ValueLoc& loc, uint32_t index) {
  emitGetScalar(GetScalarMemoryOps(ComponentTypeKind::U32), loc.i32At(index));
}

void AdapterBuilder::emitSetI32(const ValueLoc& loc, uint32_t index) {
  emitSetScalar(GetScalarMemoryOps(ComponentTypeKind::U32), loc.i32At(index));
}

void AdapterBuilder::emitGetPtrLength(const ValueLoc& loc, Local ptrLocal,
                                      Local lengthLocal) {
  emitGetI32(loc, 0);
  localSet(ptrLocal);
  emitGetI32(loc, 1);
  localSet(lengthLocal);
}

void AdapterBuilder::emitSetPtrLength(const ValueLoc& loc, Local ptrLocal,
                                      Local lengthLocal) {
  localGet(ptrLocal);
  emitSetI32(loc, 0);
  localGet(lengthLocal);
  emitSetI32(loc, 1);
}

void AdapterBuilder::emitReinterpretNumeric(ValType from, ValType to) {
  MOZ_ASSERT(from == to || from == ValType::I64 || to == ValType::I64 ||
             from.size() == to.size());

  if (from == ValType::F32) {
    op(Op::I32ReinterpretF32);
    from = ValType::I32;
  } else if (from == ValType::F64) {
    op(Op::I64ReinterpretF64);
    from = ValType::I64;
  }

  ValType toInt = to == ValType::F32   ? ValType::I32
                  : to == ValType::F64 ? ValType::I64
                                       : to;
  if (from == ValType::I32 && toInt == ValType::I64) {
    op(Op::I64ExtendI32U);
  } else if (from == ValType::I64 && toInt == ValType::I32) {
    op(Op::I32WrapI64);
  }

  if (to == ValType::F32) {
    op(Op::F32ReinterpretI32);
  } else if (to == ValType::F64) {
    op(Op::F64ReinterpretI64);
  }
}

template <typename E, typename F, typename G>
bool AdapterBuilder::emitCaseSwitch(size_t numCases, E emitIndex, F emitCase,
                                    G emitDefault) {
  block(Op::Block);
  block(Op::Block);
  for (size_t i = 0; i < numCases; i++) {
    block(Op::Block);
  }
  emitIndex();
  brTableCases(numCases);
  for (size_t i = 0; i < numCases; i++) {
    end();
    if (!emitCase(i, uint32_t(numCases - i))) {
      return false;
    }
  }
  end();
  emitDefault();
  end();
  return true;
}

template <typename F>
bool AdapterBuilder::emitListLoop(Local ptr, Local count, uint32_t elemSize,
                                  Local i, Local elemPtr, F emitBody) {
  // `i := 0`
  i32Const(0);
  localSet(i);

  // `elemPtr := ptr`.
  localGet(ptr);
  localSet(elemPtr);

  block(Op::Block);
  {
    block(Op::Loop);
    {
      // Branch out when `i >= count`.
      localGet(i);
      localGet(count);
      op(Op::I32GeU);
      brIf(1);

      // Emit the loop body.
      if (!emitBody()) {
        return false;
      }

      // `elemPtr += elemSize`
      localGet(elemPtr);
      i32Const(int32_t(elemSize));
      op(Op::I32Add);
      localSet(elemPtr);

      // `i += 1`
      localGet(i);
      i32Const(1);
      op(Op::I32Add);
      localSet(i);

      // Go back to the loop header.
      br(0);
    }
    end();
  }
  end();
  return true;
}

void AdapterBuilder::emitCheckPointer(const ComponentType& type, Local ptr) {
  localGet(ptr);
  i32Const(1);
  i32Const(int32_t(CanonElemSize(type)));
  i32Const(int32_t(CanonAlignment(type)));
  callBuiltin(Id::ComponentCheckRange);
}

void AdapterBuilder::emitCheckRange(Local ptr, Local count, uint32_t elemSize,
                                    uint32_t alignment) {
  localGet(ptr);
  localGet(count);
  i32Const(int32_t(elemSize));
  i32Const(int32_t(alignment));
  callBuiltin(Id::ComponentCheckRange);
}

void AdapterBuilder::emitSetMayLeave(bool mayLeave) {
  i32Const(mayLeave);
  globalSet(mayLeaveGlobal_);
}

void AdapterBuilder::emitCheckMayLeave() {
  globalGet(mayLeaveGlobal_);
  op(Op::I32Eqz);
  block(Op::If);
  trap(AdapterTrap::MayNotLeave);
  end();
}

//////////////////////////////////////////////////////////////////////////////
//
// LiftLowerBuilder.

namespace {

// Builds the adapter of a lifted or lowered function, which converts values
// between JS and the canonical ABI with the function's canonical options.
class MOZ_STACK_CLASS LiftLowerBuilder : public AdapterBuilder {
  const Component& component_;
  ComponentStringEncoding stringEncoding_ = ComponentStringEncoding::UTF8;
  // The realloc function, or UINT32_MAX if there is none.
  uint32_t realloc_ = UINT32_MAX;

 public:
  LiftLowerBuilder(JSContext* cx, const Component& component)
      : AdapterBuilder(cx), component_(component) {}

  // Imports the memory and functions of the canonical options, and sets up
  // `postReturnFuncIndex` with its function index if it is present.
  [[nodiscard]] bool importCanonOpts(
      const ComponentCanonOptValues& opts,
      mozilla::Maybe<uint32_t>* postReturnFuncIndex);

  // Emits the body of the adapter for a lifted function, which calls
  // `calleeIndex`.
  [[nodiscard]] bool emitLiftAdapter(
      const ComponentLiftedFuncDesc& liftedFunc, uint32_t calleeIndex,
      mozilla::Maybe<uint32_t> postReturnFuncIndex);

  // Emits the body of the adapter for a lowered function, which calls
  // `hostIndex`.
  [[nodiscard]] bool emitLowerAdapter(
      const ComponentFuncType& funcType,
      const ComponentLoweredFuncDesc& loweredFunc, uint32_t hostIndex);

 private:
  // Emits ToComponentValue for the JS value in `jsValue`, storing the
  // component value to `loc`.
  [[nodiscard]] bool emitToComponentValue(const ComponentType& type,
                                          Local jsValue, const ValueLoc& loc,
                                          bool parentIsOption);
  // Emits ToJSValue for the component value at `loc`, leaving the JS value on
  // the stack.
  [[nodiscard]] bool emitToJSValue(const ComponentType& type,
                                   const ValueLoc& loc, bool parentIsOption);

  // Emits ToJSValue for a result, but always stores the payload into
  // `jsResult` and the case into `isError`.
  //
  // This is an optimization to skip allocating a JS object variant when a
  // result is used in the return position.
  [[nodiscard]] bool emitToJSValueResultUnwrapped(const ComponentType& type,
                                                  const ValueLoc& loc,
                                                  Local jsResult,
                                                  Local isError);

  // Stores either an `ok` or `err` result with a given `jsPayload` to convert.
  [[nodiscard]] bool emitResultCaseToComponentValue(const ComponentType& type,
                                                    uint32_t caseIndex,
                                                    Local jsPayload,
                                                    const ValueLoc& loc);

  // Emits the canonical ABI's lift_flat_signed or lift_flat_unsigned for an
  // integer narrower than 32 bits, which keeps only the bits of its width.
  void emitWrapInteger(ComponentTypeKind kind);

  // Calls realloc, with `emitOld` emitting its first two arguments, and stores
  // the result in `ptr`. This is written `(realloc ...)` in comments:
  //
  //   (global.set $mayLeave (i32.const 0))
  //   (local.set $ptr (call $realloc old-ptr old-size (i32.const alignment)
  //                                  (local.get $newSize)))
  //   (global.set $mayLeave (i32.const 1))
  template <typename F>
  void emitRealloc(F emitOld, int32_t alignment, Local newSize, Local ptr);
  // Allocate new memory in the guest (calls `realloc` with null old pointer).
  void emitAllocate(int32_t alignment, Local size, Local ptr);
  // Allocates `length` elements of `elemSize` bytes, and stores the pointer in
  // `ptr`. This doesn't check the pointer.
  void emitAllocateList(Local length, uint32_t elemSize, uint32_t alignment,
                        Local ptr);

  // Sets `dest` to the element at `index` of the array in `array`, where
  // `index` is a local for emitArrayGet and a constant for emitArrayGetAt.
  // emitArrayGetAt yields undefined past the end of the array.
  void emitArrayGet(Local array, Local index, Local dest);
  void emitArrayGetAt(Local array, uint32_t index, Local dest);

  // Pushes the JS name of a label.
  [[nodiscard]] bool emitName(mozilla::Span<const char> label,
                              ComponentJSCase jsCase);
  // Sets `disc` to the index of the case with the JS name in `label`, or
  // throws a TypeError.
  [[nodiscard]] bool emitFindCase(const VariantCaseVector& cases, Local label,
                                  Local disc);

  void emitToComponentValueString(Local jsValue, const ValueLoc& loc);
  void emitToJSValueString(const ValueLoc& loc);
  [[nodiscard]] bool emitToComponentValueList(const ComponentType& type,
                                              Local jsValue,
                                              const ValueLoc& loc);
  [[nodiscard]] bool emitToJSValueList(const ComponentType& type,
                                       const ValueLoc& loc);
  [[nodiscard]] bool emitToComponentValueTuple(const ComponentType& type,
                                               Local jsValue,
                                               const ValueLoc& loc);
  [[nodiscard]] bool emitToJSValueTuple(const ComponentType& type,
                                        const ValueLoc& loc);
  [[nodiscard]] bool emitToComponentValueRecord(const ComponentType& type,
                                                Local jsValue,
                                                const ValueLoc& loc);
  [[nodiscard]] bool emitToJSValueRecord(const ComponentType& type,
                                         const ValueLoc& loc);
  [[nodiscard]] bool emitToComponentValueFlags(const ComponentType& type,
                                               Local jsValue,
                                               const ValueLoc& loc);
  [[nodiscard]] bool emitToJSValueFlags(const ComponentType& type,
                                        const ValueLoc& loc);

  // ToComponentValue and ToJSValue for a variant-like type, which is
  // `parentIsOption` if it is the payload of an option.
  [[nodiscard]] bool emitToComponentValueVariant(const ComponentType& type,
                                                 Local jsValue,
                                                 const ValueLoc& loc,
                                                 bool parentIsOption);
  [[nodiscard]] bool emitToJSValueVariant(const ComponentType& type,
                                          const ValueLoc& loc,
                                          bool parentIsOption);
  // ToComponentValue for a union. The discriminant check and payload
  // conversion are different enough from other variant-likes and get its own
  // method.
  [[nodiscard]] bool emitToComponentValueUnion(const ComponentType& type,
                                               Local jsValue,
                                               const ValueLoc& loc);
  // ToComponentValue for the payload of a case, if any, to `payloadLoc`, where
  // `toComponentValue(loc)` emits the conversion of the payload to `loc`.
  template <typename F>
  [[nodiscard]] bool emitPayloadToComponentValue(
      const mozilla::Maybe<ComponentType>& caseType, const ValueLoc& payloadLoc,
      const ValTypeVector& joinedTypes, F toComponentValue);
  // ToJSValue for the payload of a case at `payloadLoc`, where `joinedTypes`
  // are the flat types of the payloads of all the cases, and `parentIsOption`
  // is whether the variant is an option.
  [[nodiscard]] bool emitPayloadToJSValue(const ComponentType& caseType,
                                          const ValueLoc& payloadLoc,
                                          const ValTypeVector& joinedTypes,
                                          bool parentIsOption);
};

}  // namespace

bool LiftLowerBuilder::importCanonOpts(
    const ComponentCanonOptValues& opts,
    mozilla::Maybe<uint32_t>* postReturnFuncIndex) {
  stringEncoding_ = opts.stringEncoding;
  postReturnFuncIndex->reset();
  if ((opts.memory && !importMemory(opts.memory)) ||
      (opts.realloc && !importWasmFunc(opts.realloc, &realloc_))) {
    return false;
  }
  if (opts.postReturn) {
    uint32_t index;
    if (!importWasmFunc(opts.postReturn, &index)) {
      return false;
    }
    *postReturnFuncIndex = mozilla::Some(index);
  }
  return true;
}

// The adapter for a lifted function takes one externref for each parameter
// and returns an externref if the function has a result:
//
//   (func (param externref)* (result externref)?
//     ;; ToComponentValue for each parameter, into flat locals, or with more
//     ;; than MaxFlatParams flat values, into memory:
//     (local.set $ptr (realloc 0 0 align (i32.const size)))
//     (call $ComponentCheckRange $ptr (i32.const 1) (i32.const size)
//                                (i32.const align))
//     ;; ToComponentValue for each parameter, to its field of $ptr
//
//     (global.set $enteredGuest (i32.const 1))
//     ;; callGuest
//     (local.set $result (call $callee (local.get flat-param)*))  ;; or $ptr
//     ;; if the params contain a borrow
//     (call $ComponentCheckBorrowsDropped (global.get $self))
//     ;; with a result pointer
//     (call $ComponentCheckRange $result (i32.const 1) (i32.const size)
//                                (i32.const align))
//     ;; ToJSValue for the result, from $result or the memory it points to
//     (local.set $jsResult ...)
//     ;; if there is a post-return
//     (global.set $mayLeave (i32.const 0))
//     ;; callGuest
//     (call $post-return $result)
//     (global.set $mayLeave (i32.const 1))
//     ;; for a `result`, where emitToJSValueResultUnwrapped set $isError
//     (if $isError
//       (global.set $enteredGuest (i32.const 0))
//       (call $ComponentThrowError $jsResult)
//       unreachable)
//     (local.get $jsResult)
//   )
bool LiftLowerBuilder::emitLiftAdapter(
    const ComponentLiftedFuncDesc& liftedFunc, uint32_t calleeIndex,
    mozilla::Maybe<uint32_t> postReturnFuncIndex) {
  // Get the component function type we're lifting to JS.
  const ComponentFuncType& funcType = liftedFunc.funcTypeDef().asFunc();
  mozilla::Span<const ComponentType> componentParams = funcType.paramTypes;

  // The lifted function has a core flattened type.
  const FlattenedFuncType& flattenedFuncType =
      liftedFunc.coreFlattenedFuncType();
  const FuncType& coreFuncType = flattenedFuncType.coreFuncTypeDef->funcType();
  mozilla::Span<const ValType> coreParams = coreFuncType.args();

  // If there are too many params, they get passed as a tuple stored in memory.
  mozilla::Maybe<ComponentType> paramTuple;
  if (!GetParamsTupleIfInMemory(funcType, flattenedFuncType, &paramTuple)) {
    return false;
  }

  LocalRange coreArgs;
  if (paramTuple) {
    // The params are stored to memory allocated with realloc, whose pointer
    // is the only argument.
    Local size = addLocal(ValType::I32);
    Local ptr = addLocal(ValType::I32);
    ValueLocVector paramLocs;
    if (!GetFieldLocs(paramTuple->asTuple(), ValueLoc::memory(ptr, 0),
                      &paramLocs)) {
      return false;
    }
    coreArgs = LocalRange(ptr.index, 1);
    i32Const(int32_t(CanonElemSize(*paramTuple)));
    localSet(size);
    emitAllocate(int32_t(CanonAlignment(*paramTuple)), size, ptr);
    emitCheckPointer(*paramTuple, ptr);
    for (uint32_t componentParamIndex = 0;
         componentParamIndex < componentParams.Length();
         componentParamIndex++) {
      if (!emitToComponentValue(
              componentParams[componentParamIndex], Local(componentParamIndex),
              paramLocs[componentParamIndex], /*parentIsOption=*/false)) {
        return false;
      }
    }
  } else {
    // Add locals for all the flattened core params, and convert each JS param
    // into the range of core params it is represented by.
    coreArgs = addLocalSpan(coreParams);
    for (uint32_t componentParamIndex = 0;
         componentParamIndex < componentParams.Length();
         componentParamIndex++) {
      ValTypeRange coreParamRange =
          flattenedFuncType.paramsToFlatParams[componentParamIndex];
      if (!emitToComponentValue(
              componentParams[componentParamIndex], Local(componentParamIndex),
              ValueLoc::flat(LocalRange(coreArgs.start + coreParamRange.start,
                                        coreParamRange.size())),
              /*parentIsOption=*/false)) {
        return false;
      }
    }
  }

  // Results with more than one flat value are returned through a pointer.
  bool useRetPtr = flattenedFuncType.resultsInMemory;
  mozilla::Maybe<ValType> calleeResultType;
  Local calleeResult;
  if (!coreFuncType.results().empty()) {
    calleeResultType.emplace(coreFuncType.result(0));
    calleeResult = addLocal(*calleeResultType);
  }

  // Call the core wasm function we are lifting.
  callGuest(calleeIndex, calleeResultType, [&]() { localGetRange(coreArgs); });
  if (calleeResultType) {
    localSet(calleeResult);
  }
  if (ParamsContainBorrow(funcType)) {
    selfGet();
    callBuiltin(Id::ComponentCheckBorrowsDropped);
  }

  // Convert the core wasm result to a JS return value.
  Local jsResult;
  mozilla::Maybe<Local> returnedResultError;
  if (funcType.resultType) {
    const ComponentType& resultType = *funcType.resultType;
    ValueLoc loc = useRetPtr
                       ? ValueLoc::memory(calleeResult, 0)
                       : ValueLoc::flat(LocalRange(calleeResult.index, 1));
    jsResult = addExternRefLocal();

    // Check the returned pointer if it's in memory.
    if (useRetPtr) {
      emitCheckPointer(resultType, calleeResult);
    }

    if (resultType.kind() == ComponentTypeKind::Result) {
      // We'll convert the result payload to a JS value, and store whether it's
      // an error into a local.
      returnedResultError.emplace(addLocal(ValType::I32));
      if (!emitToJSValueResultUnwrapped(resultType, loc, jsResult,
                                        *returnedResultError)) {
        return false;
      }
    } else {
      // Otherwise, do the normal ToJSValue conversion.
      if (!emitToJSValue(resultType, loc, /*parentIsOption=*/false)) {
        return false;
      }
      localSet(jsResult);
    }
  }

  // Call the post return function, if any.
  if (postReturnFuncIndex) {
    emitSetMayLeave(false);
    callGuest(*postReturnFuncIndex, mozilla::Nothing(), [&]() {
      if (calleeResultType) {
        localGet(calleeResult);
      }
    });
    emitSetMayLeave(true);
  }

  // If the lifted function returns result, we need to see if the result was an
  // error and throw the JS error value we converted earlier (before
  // post-return).
  if (returnedResultError) {
    localGet(*returnedResultError);
    block(Op::If);
    {
      exitGuest();
      localGet(jsResult);
      callBuiltin(Id::ComponentThrowError);
      op(Op::Unreachable);
    }
    end();
  }

  // Push the JS result to return it.
  if (funcType.resultType) {
    localGet(jsResult);
  }
  return true;
}

bool LiftLowerBuilder::emitToJSValueResultUnwrapped(const ComponentType& type,
                                                    const ValueLoc& loc,
                                                    Local jsResult,
                                                    Local isError) {
  // TODO(wasm-cm): This code is very close to emitToJSValueVariant, maybe we
  // could combine them?

  // Get the despecialized cases and joined flat types, if any.
  ComponentResultType resultType = type.asResult();
  ValTypeVector joinedTypes;
  if (!loc.inMemory() && !GetJoinedTypes(type, &joinedTypes)) {
    return false;
  }

  ValueLoc payloadLoc = GetPayloadLoc(type, loc);
  auto emitIndex = [&]() {
    // Load the discriminant.
    emitGetScalar(GetDiscriminantMemoryOps(type), loc);
  };
  auto emitCase = [&](size_t i, uint32_t depth) {
    // Convert the `ok` or `err` payload and store in `jsResult`.
    const mozilla::Maybe<ComponentType>& caseType =
        i == 0 ? resultType.type : resultType.errorType;
    bool ok = caseType ? emitPayloadToJSValue(*caseType, payloadLoc,
                                              joinedTypes, /*inOption=*/false)
                       : pushValue(UndefinedHandleValue);
    if (!ok) {
      return false;
    }
    localSet(jsResult);

    // Store whether the case was `ok` or `err`.
    i32Const(int32_t(i));
    localSet(isError);

    // Branch out.
    br(depth);
    return true;
  };
  auto emitDefault = [&]() { trap(AdapterTrap::BadDiscriminant); };
  return emitCaseSwitch(2, emitIndex, emitCase, emitDefault);
}

// The adapter for a lowered function has the flattened core function type and
// calls the host function with one externref for each parameter:
//
//   (func (param flat-param)* (param $retptr i32)? (result flat-result)?
//     ;; emitCheckMayLeave()
//     ;; if the params contain a borrow, which are lent to the call
//     (call $ComponentPushCallScope (global.get $self))
//     ;; with more than MaxFlatParams flat params, the only flat param
//     ;; points to the params
//     (call $ComponentCheckRange $ptr (i32.const 1) (i32.const size)
//                                (i32.const align))
//     ;; ToJSValue for each parameter, into externref locals
//     block $caught (result exnref)
//       try_table (catch_all_ref $caught)
//         (local.set $jsResult (call $host (local.get js-param)*))
//       end
//       ;; trapIfThrow(ImportException), if there is a result
//         ;; for a `result`, the `ok` case with $jsResult as its payload
//         ;; otherwise, ToComponentValue for $jsResult
//         ;; into a flat local or to $retptr
//       ;; if the params contain a borrow
//       (call $ComponentPopCallScope (global.get $self))
//       (return (local.get $flatResult)?)
//     end
//     ;; the host function threw
//     ;; for a `result`
//     (local.set $exn)
//     ;; trapIfThrow(ImportException)
//       (local.set $jsError (call $ComponentExceptionJSValue $exn))
//       ;; the `error` case with $jsError as its payload
//     ;; if the params contain a borrow
//     (call $ComponentPopCallScope (global.get $self))
//     (return (local.get $flatResult)?)
//     ;; otherwise
//     drop
//     (call $ComponentTrap (i32.const ImportException))
//     unreachable
//   )
bool LiftLowerBuilder::emitLowerAdapter(
    const ComponentFuncType& funcType,
    const ComponentLoweredFuncDesc& loweredFunc, uint32_t hostIndex) {
  // Get the core flattened function type this lowered component func has.
  const FlattenedFuncType& flattenedFuncType =
      loweredFunc.coreFlattenedFuncType;
  const FuncType& coreFuncType = flattenedFuncType.coreFuncTypeDef->funcType();

  bool lendsBorrows = ParamsContainBorrow(funcType);
  emitCheckMayLeave();
  if (lendsBorrows) {
    selfGet();
    callBuiltin(Id::ComponentPushCallScope);
  }

  // If there are too many params, they get passed as a tuple stored in memory.
  mozilla::Maybe<ComponentType> paramTuple;
  if (!GetParamsTupleIfInMemory(funcType, flattenedFuncType, &paramTuple)) {
    return false;
  }

  // The core params are the adapter's own parameters, or else the component
  // params are in memory at the adapter's first parameter.
  uint32_t nextCoreParam = 0;
  ValueLocVector paramLocs;
  if (paramTuple) {
    Local ptr(nextCoreParam++);
    if (!GetFieldLocs(paramTuple->asTuple(), ValueLoc::memory(ptr, 0),
                      &paramLocs)) {
      return false;
    }
    emitCheckPointer(*paramTuple, ptr);
  }

  // We need to convert the core params into JS params to call the lowered
  // function. There is one JS param per original component function param.
  Vector<Local, 8, SystemAllocPolicy> jsParams;
  if (!jsParams.reserve(funcType.paramTypes.length())) {
    return false;
  }

  // For each component param, lift the core params that it is represented by
  // into JS values to call the lowered JS func with.
  for (uint32_t componentParamIndex = 0;
       componentParamIndex < funcType.paramTypes.length();
       componentParamIndex++) {
    const ComponentType& componentParamType =
        funcType.paramTypes[componentParamIndex];

    // This component param is physically stored in a range of flat core params.
    LocalRange flat;
    if (!paramTuple) {
      ValTypeRange coreParamRange =
          flattenedFuncType.paramsToFlatParams[componentParamIndex];
      flat = LocalRange(nextCoreParam, coreParamRange.size());
      nextCoreParam += coreParamRange.size();
    }

    // Convert the core params into a JS value and store in a local.
    Local jsParam = addExternRefLocal();
    jsParams.infallibleAppend(jsParam);
    if (!emitToJSValue(
            componentParamType,
            paramTuple ? paramLocs[componentParamIndex] : ValueLoc::flat(flat),
            /*parentIsOption=*/false)) {
      return false;
    }
    localSet(jsParam);
  }

  // Results with more than one flat value are stored to a pointer that is
  // passed as the last parameter.
  bool useRetPtr = flattenedFuncType.resultsInMemory;
  MOZ_ASSERT_IF(useRetPtr, coreFuncType.args().length() == nextCoreParam + 1);
  Local retPtr(nextCoreParam);

  // Eagerly allocate an externref to hold the result of the lowered JS func.
  mozilla::Maybe<ValType> flatResultType;
  if (!coreFuncType.results().empty()) {
    flatResultType.emplace(coreFuncType.result(0));
  }
  Local jsResult;
  Local flatResult;
  if (funcType.resultType) {
    jsResult = addExternRefLocal();
  }
  if (flatResultType) {
    flatResult = addLocal(*flatResultType);
  }
  ValueLoc loc = useRetPtr ? ValueLoc::memory(retPtr, 0)
                           : ValueLoc::flat(LocalRange(flatResult.index, 1));
  bool isResult = funcType.resultType &&
                  funcType.resultType->kind() == ComponentTypeKind::Result;

  // The call is over once its result is lowered, which ends the lending of its
  // borrows.
  auto emitReturn = [&]() {
    if (lendsBorrows) {
      selfGet();
      callBuiltin(Id::ComponentPopCallScope);
    }
    if (flatResultType) {
      localGet(flatResult);
    }
    op(Op::Return);
  };

  block(Op::Block, mozilla::Some(ValType(RefType::exn())));
  {
    tryTableCatchAllRef(0);
    {
      // Call the host function we're lowering.
      for (Local jsParam : jsParams) {
        localGet(jsParam);
      }
      call(hostIndex);
      if (funcType.resultType) {
        localSet(jsResult);
      }
    }
    end();

    // The host call succeeded, handle the result conversions and trap if
    // anything throws.
    if (funcType.resultType) {
      if (!trapIfThrow(AdapterTrap::ImportException, [&]() {
            // If we are using a return pointer, check it before using it.
            if (useRetPtr) {
              emitCheckPointer(*funcType.resultType, retPtr);
            }

            // If we were lowered with a result type, then write an `ok` result.
            if (isResult) {
              return emitResultCaseToComponentValue(*funcType.resultType, 0,
                                                    jsResult, loc);
            }

            // Otherwise, just do the normal conversion.
            return emitToComponentValue(*funcType.resultType, jsResult, loc,
                                        /*parentIsOption=*/false);
          })) {
        return false;
      }
    }
    emitReturn();
  }
  end();

  // The host call threw an exception. If we are not lowered with a result
  // type, then we should trap.
  if (!isResult) {
    op(Op::Drop);
    trap(AdapterTrap::ImportException);
    return true;
  }

  Local exn = addLocal(ValType(RefType::exn()));
  Local jsError = addExternRefLocal();
  localSet(exn);
  if (!trapIfThrow(AdapterTrap::ImportException, [&]() {
        // If the result `err` case takes a payload, we need to convert the
        // exnref to an externref to convert it below.
        if (funcType.resultType->asResult().errorType) {
          localGet(exn);
          callBuiltin(Id::ComponentExceptionJSValue);
          localSet(jsError);
        }

        // If we are using a return pointer, check it before using it.
        if (useRetPtr) {
          emitCheckPointer(*funcType.resultType, retPtr);
        }

        // Write the `ok` result.
        return emitResultCaseToComponentValue(*funcType.resultType, 1, jsError,
                                              loc);
      })) {
    return false;
  }

  emitReturn();
  return true;
}

bool LiftLowerBuilder::emitResultCaseToComponentValue(const ComponentType& type,
                                                      uint32_t caseIndex,
                                                      Local jsPayload,
                                                      const ValueLoc& loc) {
  // Get the despecialized cases and joined flat types, if any.
  ComponentResultType resultType = type.asResult();
  ValTypeVector joinedTypes;
  if (!loc.inMemory() && !GetJoinedTypes(type, &joinedTypes)) {
    return false;
  }

  // Write the discriminant.
  i32Const(int32_t(caseIndex));
  emitSetScalar(GetDiscriminantMemoryOps(type), loc);

  // Write the payload.
  const mozilla::Maybe<ComponentType>& caseType =
      caseIndex == 0 ? resultType.type : resultType.errorType;
  auto toComponentValue = [&](const ValueLoc& dest) {
    return emitToComponentValue(*caseType, jsPayload, dest,
                                /*inOption=*/false);
  };
  return emitPayloadToComponentValue(caseType, GetPayloadLoc(type, loc),
                                     joinedTypes, toComponentValue);
}

void LiftLowerBuilder::emitWrapInteger(ComponentTypeKind kind) {
  switch (kind) {
    case ComponentTypeKind::S8:
      op(Op::I32Extend8S);
      break;
    case ComponentTypeKind::U8:
      i32Const(0xff);
      op(Op::I32And);
      break;
    case ComponentTypeKind::S16:
      op(Op::I32Extend16S);
      break;
    case ComponentTypeKind::U16:
      i32Const(0xffff);
      op(Op::I32And);
      break;
    default:
      MOZ_ASSERT(kind == ComponentTypeKind::S32 ||
                 kind == ComponentTypeKind::U32);
      break;
  }
}

bool LiftLowerBuilder::emitToComponentValue(const ComponentType& type,
                                            Local jsValue, const ValueLoc& loc,
                                            bool parentIsOption) {
  ComponentTypeKind kind = type.kind();
  switch (kind) {
    case ComponentTypeKind::Bool:
      localGet(jsValue);
      callBuiltin(Id::ComponentJSValueToBool);
      emitSetScalar(GetScalarMemoryOps(kind), loc);
      return true;
    case ComponentTypeKind::S64:
    case ComponentTypeKind::U64:
      localGet(jsValue);
      callBuiltin(Id::ComponentJSValueToInt64);
      emitSetScalar(GetScalarMemoryOps(kind), loc);
      return true;
    case ComponentTypeKind::F32:
    case ComponentTypeKind::F64:
      localGet(jsValue);
      callBuiltin(Id::ComponentJSValueToFloat);
      if (kind == ComponentTypeKind::F32) {
        op(Op::F32DemoteF64);
      }
      emitSetScalar(GetScalarMemoryOps(kind), loc);
      return true;
    case ComponentTypeKind::Char:
      localGet(jsValue);
      callBuiltin(Id::ComponentJSValueToChar);
      emitSetScalar(GetScalarMemoryOps(kind), loc);
      return true;
    case ComponentTypeKind::String:
      emitToComponentValueString(jsValue, loc);
      return true;
    case ComponentTypeKind::List:
      return emitToComponentValueList(type, jsValue, loc);
    case ComponentTypeKind::Tuple:
      return emitToComponentValueTuple(type, jsValue, loc);
    case ComponentTypeKind::Record:
      return emitToComponentValueRecord(type, jsValue, loc);
    case ComponentTypeKind::Flags:
      return emitToComponentValueFlags(type, jsValue, loc);
    case ComponentTypeKind::Variant:
    case ComponentTypeKind::Enum:
    case ComponentTypeKind::Option:
    case ComponentTypeKind::Result:
      return emitToComponentValueVariant(type, jsValue, loc,
                                         /*parentIsOption=*/parentIsOption);
    case ComponentTypeKind::Union:
      return emitToComponentValueUnion(type, jsValue, loc);
    case ComponentTypeKind::Own:
    case ComponentTypeKind::Borrow: {
      RuntimeResourceTypeIndex rt =
          component_.runtimeResourceTypeIndexForHandle(type);
      selfGet();
      localGet(jsValue);
      i32Const(int32_t(rt.index));
      i32Const(kind == ComponentTypeKind::Borrow);
      callBuiltin(component_.isGuestResourceType(rt)
                      ? Id::ComponentJSValueToGuestResource
                      : Id::ComponentJSValueToHostResource);
      emitSetScalar(GetScalarMemoryOps(ComponentTypeKind::U32), loc);
      return true;
    }
    case ComponentTypeKind::S8:
    case ComponentTypeKind::U8:
    case ComponentTypeKind::S16:
    case ComponentTypeKind::U16:
    case ComponentTypeKind::S32:
    case ComponentTypeKind::U32:
      localGet(jsValue);
      callBuiltin(Id::ComponentJSValueToInt32);
      emitWrapInteger(kind);
      emitSetScalar(GetScalarMemoryOps(kind), loc);
      return true;
    default:
      MOZ_CRASH("unexpected component type");
  }
}

bool LiftLowerBuilder::emitToJSValue(const ComponentType& type,
                                     const ValueLoc& loc, bool parentIsOption) {
  ComponentTypeKind kind = type.kind();
  switch (kind) {
    case ComponentTypeKind::Bool:
      emitGetScalar(GetScalarMemoryOps(kind), loc);
      callBuiltin(Id::ComponentBoolToJSValue);
      return true;
    case ComponentTypeKind::S64:
      emitGetScalar(GetScalarMemoryOps(kind), loc);
      callBuiltin(Id::ComponentS64ToJSValue);
      return true;
    case ComponentTypeKind::U64:
      emitGetScalar(GetScalarMemoryOps(kind), loc);
      callBuiltin(Id::ComponentU64ToJSValue);
      return true;
    case ComponentTypeKind::U32:
      emitGetScalar(GetScalarMemoryOps(kind), loc);
      callBuiltin(Id::ComponentU32ToJSValue);
      return true;
    case ComponentTypeKind::F32:
      emitGetScalar(GetScalarMemoryOps(kind), loc);
      op(Op::F64PromoteF32);
      callBuiltin(Id::ComponentFloatToJSValue);
      return true;
    case ComponentTypeKind::F64:
      emitGetScalar(GetScalarMemoryOps(kind), loc);
      callBuiltin(Id::ComponentFloatToJSValue);
      return true;
    case ComponentTypeKind::Char:
      emitGetScalar(GetScalarMemoryOps(kind), loc);
      callBuiltin(Id::ComponentCharToJSValue);
      return true;
    case ComponentTypeKind::String:
      emitToJSValueString(loc);
      return true;
    case ComponentTypeKind::List:
      return emitToJSValueList(type, loc);
    case ComponentTypeKind::Tuple:
      return emitToJSValueTuple(type, loc);
    case ComponentTypeKind::Record:
      return emitToJSValueRecord(type, loc);
    case ComponentTypeKind::Flags:
      return emitToJSValueFlags(type, loc);
    case ComponentTypeKind::Variant:
    case ComponentTypeKind::Union:
    case ComponentTypeKind::Enum:
    case ComponentTypeKind::Option:
    case ComponentTypeKind::Result:
      return emitToJSValueVariant(type, loc, /*parentIsOption=*/parentIsOption);
    case ComponentTypeKind::Own:
    case ComponentTypeKind::Borrow: {
      RuntimeResourceTypeIndex rt =
          component_.runtimeResourceTypeIndexForHandle(type);
      selfGet();
      emitGetScalar(GetScalarMemoryOps(ComponentTypeKind::U32), loc);
      i32Const(int32_t(rt.index));
      if (component_.isGuestResourceType(rt)) {
        // Imports can't refer to resource types defined by the component, and
        // results can't contain borrows, so only an own can be of one.
        MOZ_RELEASE_ASSERT(kind == ComponentTypeKind::Own);
        callBuiltin(Id::ComponentGuestResourceToJSValue);
      } else {
        i32Const(kind == ComponentTypeKind::Borrow);
        callBuiltin(Id::ComponentHostResourceToJSValue);
      }
      return true;
    }
    case ComponentTypeKind::S8:
    case ComponentTypeKind::U8:
    case ComponentTypeKind::S16:
    case ComponentTypeKind::U16:
    case ComponentTypeKind::S32:
      emitGetScalar(GetScalarMemoryOps(kind), loc);
      emitWrapInteger(kind);
      callBuiltin(Id::ComponentS32ToJSValue);
      return true;
    default:
      MOZ_CRASH("unexpected component type");
  }
}

template <typename F>
void LiftLowerBuilder::emitRealloc(F emitOld, int32_t alignment, Local newSize,
                                   Local ptr) {
  MOZ_ASSERT(realloc_ != UINT32_MAX);
  emitSetMayLeave(false);
  callGuest(realloc_, mozilla::Some(ValType::I32), [&]() {
    emitOld();
    i32Const(alignment);
    localGet(newSize);
  });
  localSet(ptr);
  emitSetMayLeave(true);
}

void LiftLowerBuilder::emitAllocate(int32_t alignment, Local size, Local ptr) {
  emitRealloc(
      [&]() {
        i32Const(0);
        i32Const(0);
      },
      alignment, size, ptr);
}

void LiftLowerBuilder::emitAllocateList(Local length, uint32_t elemSize,
                                        uint32_t alignment, Local ptr) {
  Local byteLength = addLocal(ValType::I32);
  localGet(length);
  i32Const(int32_t(elemSize));
  op(Op::I32Mul);
  localSet(byteLength);
  emitAllocate(int32_t(alignment), byteLength, ptr);
}

void LiftLowerBuilder::emitArrayGet(Local array, Local index, Local dest) {
  localGet(array);
  localGet(index);
  callBuiltin(Id::ComponentJSArrayGet);
  localSet(dest);
}

void LiftLowerBuilder::emitArrayGetAt(Local array, uint32_t index, Local dest) {
  localGet(array);
  i32Const(int32_t(index));
  callBuiltin(Id::ComponentJSArrayGet);
  localSet(dest);
}

bool LiftLowerBuilder::emitName(mozilla::Span<const char> label,
                                ComponentJSCase jsCase) {
  // TODO(wasm-cm): We should build a component wide index space of names and
  // import just a single name table to each adapter.
  JSAtom* atom = ComponentLabelToJS(cx(), label, jsCase);
  if (!atom) {
    return false;
  }
  RootedValue name(cx(), StringValue(atom));
  return pushValue(name);
}

// Sets `disc` to the index of the case with the JS name in `label`, a JS
// string, where `$name` is the global that holds a case's JS name:
//
//   block $found
//     ;; for each case i
//     (local.set $disc (i32.const i))
//     (br_if $found (call $StringEquals $label (global.get $name)))
//     (call $ComponentTrap (i32.const BadDiscriminant))
//     unreachable
//   end
bool LiftLowerBuilder::emitFindCase(const VariantCaseVector& cases, Local label,
                                    Local disc) {
  block(Op::Block);
  for (size_t i = 0; i < cases.length(); i++) {
    i32Const(int32_t(i));
    localSet(disc);
    localGet(label);
    if (!emitName(cases[i].label, ComponentJSCase::Verbatim)) {
      return false;
    }
    callBuiltin(Id::StringEquals);
    brIf(0);
  }
  localGet(label);
  trap(AdapterTrap::BadDiscriminant);
  op(Op::Unreachable);
  end();
  return true;
}

//////////////////////////////////////////////////////////////////////////////
//
// Strings.

// ToComponentValue for a string, with the canonical ABI's store_string. JS
// strings are stored as if their encoding is UTF-16:
//
//   (local.set $str (call $ComponentJSValueToJSString (local.get $jsValue)))
//   (local.set $length (call $ComponentJSStringLength $str))
//
//   ;; utf8
//   (local.set $ptr (realloc 0 0 1 $length))
//   (if (i32.ne (call $ComponentStoreStringWhileASCII $str $ptr $length)
//   $length)
//     (local.set $worstCase (i32.mul $length (i32.const 3)))
//     (local.set $ptr (realloc $ptr $length 1 $worstCase))
//     (local.set $byteLength (call $ComponentStoreStringUTF8 $str $ptr
//     $worstCase)) (if (i32.gt_u $worstCase $byteLength)
//       (local.set $ptr (realloc $ptr $worstCase 1 $byteLength))
//       (call $ComponentCheckRange $ptr $byteLength (i32.const 1)
//                                  (i32.const 1)))
//     (local.set $length $byteLength))
//
//   ;; utf16
//   (local.set $byteLength (i32.shl $length (i32.const 1)))
//   (local.set $ptr (realloc 0 0 2 $byteLength))
//   (call $ComponentStoreStringUTF16 $str $ptr $length)
//
//   ;; latin1+utf16
//   (local.set $ptr (realloc 0 0 2 $length))
//   (local.set $latin1Length (call $ComponentStoreStringWhileLatin1 $str $ptr
//   $length)) (if (i32.ne $latin1Length $length)
//     (local.set $byteLength (i32.shl $length (i32.const 1)))
//     (local.set $ptr (realloc $ptr $length 2 $byteLength))
//     (call $ComponentStoreStringInflateLatin1ToUTF16 $str $ptr $latin1Length)
//     (local.set $length (i32.or $length (i32.const UTF16Tag))))
//
//   ;; store $ptr and $length to `loc`
void LiftLowerBuilder::emitToComponentValueString(Local jsValue,
                                                  const ValueLoc& loc) {
  Local str = addExternRefLocal();
  Local length = addLocal(ValType::I32);
  Local ptr = addLocal(ValType::I32);
  Local byteLength = addLocal(ValType::I32);

  // str = ToString(jsValue);
  localGet(jsValue);
  callBuiltin(Id::ComponentJSValueToJSString);
  localSet(str);

  // length = str.length;
  localGet(str);
  callBuiltin(Id::ComponentJSStringLength);
  localSet(length);

  // Transcode from (str, length) to linear memory in the requested encoding.
  //
  // This roughly follows the canonical ABI `store_string` algorithm and leaves
  // the (`begin, `tagged_code_units`) values in the (`ptr`, `length`) locals.
  switch (stringEncoding_) {
    case ComponentStringEncoding::UTF8: {
      // Optimistically allocate one byte per code unit, and if the string
      // turns out not to be ASCII, grow to the worst case and then shrink.
      Local asciiLength = addLocal(ValType::I32);
      emitRealloc(
          [&]() {
            i32Const(0);
            i32Const(0);
          },
          1, length, ptr);
      localGet(str);
      localGet(ptr);
      localGet(length);
      callBuiltin(Id::ComponentStoreStringWhileASCII);
      localSet(asciiLength);
      localGet(asciiLength);
      localGet(length);
      op(Op::I32Ne);
      block(Op::If);
      {
        Local worstCase = addLocal(ValType::I32);
        localGet(length);
        i32Const(3);
        op(Op::I32Mul);
        localSet(worstCase);
        ;
        emitRealloc(
            [&]() {
              localGet(ptr);
              localGet(length);
            },
            1, worstCase, ptr);
        localGet(str);
        localGet(ptr);
        localGet(worstCase);
        callBuiltin(Id::ComponentStoreStringUTF8);
        localSet(byteLength);
        localGet(worstCase);
        localGet(byteLength);
        op(Op::I32GtU);
        block(Op::If);
        {
          emitRealloc(
              [&]() {
                localGet(ptr);
                localGet(worstCase);
              },
              1, byteLength, ptr);
          emitCheckRange(ptr, byteLength, 1, 1);
        }
        end();
        localGet(byteLength);
        localSet(length);
      }
      end();
      break;
    }
    case ComponentStringEncoding::UTF16:
      localGet(length);
      i32Const(1);
      op(Op::I32Shl);
      localSet(byteLength);
      emitRealloc(
          [&]() {
            i32Const(0);
            i32Const(0);
          },
          2, byteLength, ptr);
      localGet(str);
      localGet(ptr);
      localGet(length);
      callBuiltin(Id::ComponentStoreStringUTF16);
      break;
    case ComponentStringEncoding::Latin1PlusUTF16: {
      // This is store_string_to_latin1_or_utf16. Because the source is UTF-16,
      // storing it as UTF-16 takes exactly two bytes per code unit, and so
      // neither of the reallocs that shrink the allocation happen.
      Local latin1Length = addLocal(ValType::I32);
      emitRealloc(
          [&]() {
            i32Const(0);
            i32Const(0);
          },
          2, length, ptr);
      localGet(str);
      localGet(ptr);
      localGet(length);
      callBuiltin(Id::ComponentStoreStringWhileLatin1);
      localSet(latin1Length);
      localGet(latin1Length);
      localGet(length);
      op(Op::I32Ne);
      block(Op::If);
      {
        localGet(length);
        i32Const(1);
        op(Op::I32Shl);
        localSet(byteLength);
        emitRealloc(
            [&]() {
              localGet(ptr);
              localGet(length);
            },
            2, byteLength, ptr);
        localGet(str);
        localGet(ptr);
        localGet(latin1Length);
        callBuiltin(Id::ComponentStoreStringInflateLatin1ToUTF16);
        localGet(length);
        i32Const(int32_t(UTF16Tag));
        op(Op::I32Or);
        localSet(length);
      }
      end();
      break;
    }
  }

  // Finish by writing the `(ptr, length)` to `loc`.
  emitSetPtrLength(loc, ptr, length);
}

// ToJSValue for a string, with the canonical ABI's load_string:
//
//   (call $ComponentStringToJSString ptr tagged-length (i32.const encoding))
void LiftLowerBuilder::emitToJSValueString(const ValueLoc& loc) {
  emitGetI32(loc, 0);
  emitGetI32(loc, 1);
  i32Const(int32_t(stringEncoding_));
  callBuiltin(Id::ComponentStringToJSString);
}

//////////////////////////////////////////////////////////////////////////////
//
// Lists.

// The type of the typed array that a type represents, if any.
static mozilla::Maybe<Scalar::Type> ScalarListType(ComponentTypeKind kind) {
  switch (kind) {
    case ComponentTypeKind::S8:
      return mozilla::Some(Scalar::Int8);
    case ComponentTypeKind::U8:
      return mozilla::Some(Scalar::Uint8);
    case ComponentTypeKind::S16:
      return mozilla::Some(Scalar::Int16);
    case ComponentTypeKind::U16:
      return mozilla::Some(Scalar::Uint16);
    case ComponentTypeKind::S32:
      return mozilla::Some(Scalar::Int32);
    case ComponentTypeKind::U32:
      return mozilla::Some(Scalar::Uint32);
    case ComponentTypeKind::S64:
      return mozilla::Some(Scalar::BigInt64);
    case ComponentTypeKind::U64:
      return mozilla::Some(Scalar::BigUint64);
    case ComponentTypeKind::F32:
      return mozilla::Some(Scalar::Float32);
    case ComponentTypeKind::F64:
      return mozilla::Some(Scalar::Float64);
    default:
      return mozilla::Nothing();
  }
}

// ToComponentValue for a list, with the canonical ABI's store_list:
//
//   block $done
//     ;; for a list of scalars with a typed array class
//     (if (call $ComponentIsJSTypedArray $jsValue (i32.const kind))
//       (local.set $length
//         (call $ComponentJSTypedArrayLength $jsValue (i32.const kind)))
//       (local.set $ptr (realloc 0 0 align (i32.mul $length (i32.const size))))
//       (call $ComponentCopyJSTypedArrayToMemory $jsValue $ptr $length)
//       (br $done))
//
//     (local.set $array
//       (call $ComponentJSArrayFromIterable $jsValue (i32.const size)))
//     (local.set $length (call $ComponentJSArrayLength $array))
//     (local.set $ptr (realloc 0 0 align (i32.mul $length (i32.const size))))
//     (call $ComponentCheckRange $ptr $length (i32.const size)
//                                (i32.const align))
//     ;; emitListLoop over $i and $elemPtr
//       (local.set $elem (call $ComponentJSArrayGet $array $i))
//       ;; ToComponentValue(T, $elem) to $elemPtr
//   end
//   ;; store $ptr and $length to `loc`
bool LiftLowerBuilder::emitToComponentValueList(const ComponentType& type,
                                                Local jsValue,
                                                const ValueLoc& loc) {
  ComponentType elemType = type.asList();
  uint32_t elemSize = CanonElemSize(elemType);
  uint32_t alignment = CanonAlignment(elemType);
  Local ptr = addLocal(ValType::I32);
  Local length = addLocal(ValType::I32);
  block(Op::Block);

  // A typed array of the list's scalar type is copied directly.
  mozilla::Maybe<Scalar::Type> elemScalarKind = ScalarListType(elemType.kind());
  if (elemScalarKind) {
    localGet(jsValue);
    i32Const((int32_t)elemScalarKind.value());
    callBuiltin(Id::ComponentIsJSTypedArray);
    block(Op::If);
    {
      localGet(jsValue);
      i32Const((int32_t)elemScalarKind.value());
      callBuiltin(Id::ComponentJSTypedArrayLength);
      localSet(length);
      emitAllocateList(length, elemSize, alignment, ptr);
      localGet(jsValue);
      localGet(ptr);
      localGet(length);
      callBuiltin(Id::ComponentCopyJSTypedArrayToMemory);
      br(1);
    }
    end();
  }

  Local array = addExternRefLocal();
  Local i = addLocal(ValType::I32);
  Local elemPtr = addLocal(ValType::I32);
  Local elem = addExternRefLocal();
  localGet(jsValue);
  i32Const(int32_t(elemSize));
  callBuiltin(Id::ComponentJSArrayFromIterable);
  localSet(array);
  localGet(array);
  callBuiltin(Id::ComponentJSArrayLength);
  localSet(length);
  emitAllocateList(length, elemSize, alignment, ptr);
  emitCheckRange(ptr, length, elemSize, alignment);
  if (!emitListLoop(ptr, length, elemSize, i, elemPtr, [&]() {
        emitArrayGet(array, i, elem);
        return emitToComponentValue(elemType, elem,
                                    ValueLoc::memory(elemPtr, 0),
                                    /*parentIsOption=*/false);
      })) {
    return false;
  }
  end();

  emitSetPtrLength(loc, ptr, length);
  return true;
}

// ToJSValue for a list, with the canonical ABI's load_list:
//
//   ;; for a list of scalars with a typed array class
//   (call $ComponentScalarListToJSTypedArray ptr length (i32.const kind))
//
//   ;; otherwise, load $ptr and $length from `loc`
//   (call $ComponentCheckListRange $ptr $length (i32.const size)
//                                  (i32.const align))
//   (local.set $array (call $ComponentNewJSArray $length))
//   ;; emitListLoop over $i and $elemPtr
//     (call $ComponentJSArraySet $array $i ToJSValue(T, $elemPtr))
//   (local.get $array)
bool LiftLowerBuilder::emitToJSValueList(const ComponentType& type,
                                         const ValueLoc& loc) {
  ComponentType elemType = type.asList();

  // A list of scalars becomes a typed array.
  mozilla::Maybe<Scalar::Type> elemScalarKind = ScalarListType(elemType.kind());
  if (elemScalarKind) {
    emitGetI32(loc, 0);
    emitGetI32(loc, 1);
    i32Const(int32_t(elemScalarKind.value()));
    callBuiltin(Id::ComponentScalarListToJSTypedArray);
    return true;
  }

  uint32_t elemSize = CanonElemSize(elemType);
  Local ptr = addLocal(ValType::I32);
  Local length = addLocal(ValType::I32);
  Local array = addExternRefLocal();
  Local i = addLocal(ValType::I32);
  Local elemPtr = addLocal(ValType::I32);
  emitGetPtrLength(loc, ptr, length);
  localGet(ptr);
  localGet(length);
  i32Const(int32_t(elemSize));
  i32Const(int32_t(CanonAlignment(elemType)));
  callBuiltin(Id::ComponentCheckListRange);
  localGet(length);
  callBuiltin(Id::ComponentNewJSArray);
  localSet(array);
  if (!emitListLoop(ptr, length, elemSize, i, elemPtr, [&]() {
        localGet(array);
        localGet(i);
        if (!emitToJSValue(elemType, ValueLoc::memory(elemPtr, 0),
                           /*parentIsOption=*/false)) {
          return false;
        }
        callBuiltin(Id::ComponentJSArraySet);
        return true;
      })) {
    return false;
  }
  localGet(array);
  return true;
}

//////////////////////////////////////////////////////////////////////////////
//
// Tuples and records.

// ToComponentValue for a tuple: as for a list, where missing items are
// undefined and extra items are ignored:
//
//   (local.set $array
//     (call $ComponentJSArrayFromIterable $jsValue (i32.const 0)))
//   ;; for each item
//   (local.set $item (call $ComponentJSArrayGet $array (i32.const i)))
//   ;; ToComponentValue(T, $item) to the item's location
bool LiftLowerBuilder::emitToComponentValueTuple(const ComponentType& type,
                                                 Local jsValue,
                                                 const ValueLoc& loc) {
  const ComponentTypeVector& itemTypes = type.asTuple();
  ValueLocVector itemLocs;
  if (!GetFieldLocs(itemTypes, loc, &itemLocs)) {
    return false;
  }
  Local array = addExternRefLocal();
  localGet(jsValue);
  i32Const(0);
  callBuiltin(Id::ComponentJSArrayFromIterable);
  localSet(array);
  for (size_t i = 0; i < itemTypes.length(); i++) {
    Local item = addExternRefLocal();
    emitArrayGetAt(array, i, item);
    if (!emitToComponentValue(itemTypes[i], item, itemLocs[i],
                              /*parentIsOption=*/false)) {
      return false;
    }
  }
  return true;
}

// ToJSValue for a tuple:
//
//   (local.set $array (call $ComponentNewJSArray (i32.const n)))
//   ;; for each item
//   (call $ComponentJSArraySet $array (i32.const i) ToJSValue(T, ...))
//   (local.get $array)
bool LiftLowerBuilder::emitToJSValueTuple(const ComponentType& type,
                                          const ValueLoc& loc) {
  const ComponentTypeVector& itemTypes = type.asTuple();
  ValueLocVector itemLocs;
  if (!GetFieldLocs(itemTypes, loc, &itemLocs)) {
    return false;
  }
  Local array = addExternRefLocal();
  i32Const(int32_t(itemTypes.length()));
  callBuiltin(Id::ComponentNewJSArray);
  localSet(array);
  for (size_t i = 0; i < itemTypes.length(); i++) {
    localGet(array);
    i32Const(int32_t(i));
    if (!emitToJSValue(itemTypes[i], itemLocs[i], /*parentIsOption=*/false)) {
      return false;
    }
    callBuiltin(Id::ComponentJSArraySet);
  }
  localGet(array);
  return true;
}

// The JS-API's ToComponentValueRecord, where `$name` is the global that holds
// a field's JS name:
//
//   ;; emitCheckObject($jsValue)
//   ;; for each field
//   (local.set $field (call $ComponentJSObjectGet $jsValue (global.get $name)))
//   ;; ToComponentValue(T, $field) to the field's location
bool LiftLowerBuilder::emitToComponentValueRecord(const ComponentType& type,
                                                  Local jsValue,
                                                  const ValueLoc& loc) {
  const ComponentRecordFieldVector& fields = type.asRecord();
  ComponentTypeVector fieldTypes;
  ValueLocVector fieldLocs;
  // TODO(wasm-cm): Refactor record representation or flattening to avoid this
  // copy.
  if (!type.recordFieldTypes(&fieldTypes) ||
      !GetFieldLocs(fieldTypes, loc, &fieldLocs)) {
    return false;
  }
  emitCheckObject(jsValue);
  for (size_t i = 0; i < fields.length(); i++) {
    Local field = addExternRefLocal();
    localGet(jsValue);
    if (!emitName(fields[i].name.utf8Bytes(), ComponentJSCase::Camel)) {
      return false;
    }
    callBuiltin(Id::ComponentJSObjectGet);
    localSet(field);
    if (!emitToComponentValue(fields[i].type, field, fieldLocs[i],
                              /*parentIsOption=*/false)) {
      return false;
    }
  }
  return true;
}

// The JS-API's ToJSValueRecord:
//
//   (local.set $record (call $ComponentNewNullProtoJSObject))
//   ;; for each field
//   (call $ComponentJSObjectSet $record (global.get $name) ToJSValue(T, ...))
//   (local.get $record)
bool LiftLowerBuilder::emitToJSValueRecord(const ComponentType& type,
                                           const ValueLoc& loc) {
  const ComponentRecordFieldVector& fields = type.asRecord();
  ComponentTypeVector fieldTypes;
  ValueLocVector fieldLocs;
  // TODO(wasm-cm): Refactor record representation or flattening to avoid this
  // copy.
  if (!type.recordFieldTypes(&fieldTypes) ||
      !GetFieldLocs(fieldTypes, loc, &fieldLocs)) {
    return false;
  }
  Local record = addExternRefLocal();
  callBuiltin(Id::ComponentNewNullProtoJSObject);
  localSet(record);
  for (size_t i = 0; i < fields.length(); i++) {
    localGet(record);
    if (!emitName(fields[i].name.utf8Bytes(), ComponentJSCase::Camel) ||
        !emitToJSValue(fields[i].type, fieldLocs[i],
                       /*parentIsOption=*/false)) {
      return false;
    }
    callBuiltin(Id::ComponentJSObjectSet);
  }
  localGet(record);
  return true;
}

//////////////////////////////////////////////////////////////////////////////
//
// Flags.

// The JS-API's ToComponentValueFlags:
//
//   ;; emitCheckObject($jsValue)
//   ;; for each label i, where a missing label is false
//   (local.set $bits
//     (i32.or $bits
//       (i32.shl (call $ComponentJSValueToBool
//                  (call $ComponentJSObjectGet $jsValue (global.get $name)))
//                (i32.const i))))
//   ;; store $bits to `loc`
bool LiftLowerBuilder::emitToComponentValueFlags(const ComponentType& type,
                                                 Local jsValue,
                                                 const ValueLoc& loc) {
  const CacheableNameVector& labels = type.asFlags();
  Local bits = addLocal(ValType::I32);

  // Ensure the input value is a JS object.
  emitCheckObject(jsValue);

  // For each label, read the boolean and accumulate into bit flags.
  for (size_t i = 0; i < labels.length(); i++) {
    // Get the label property and coerce to a boolean.
    localGet(jsValue);
    if (!emitName(labels[i].utf8Bytes(), ComponentJSCase::Camel)) {
      return false;
    }
    callBuiltin(Id::ComponentJSObjectGet);
    callBuiltin(Id::ComponentJSValueToBool);

    // Shift to the bitfield location.
    i32Const(int32_t(i));
    op(Op::I32Shl);

    // Accumulate into bitfield.
    localGet(bits);
    op(Op::I32Or);
    localSet(bits);
  }

  // Store the accumulated bits to the result location.
  localGet(bits);
  emitSetScalar(GetUintMemoryOps(CanonElemSize(type)), loc);

  // The bits accumulator is a function local, which can be reused if we're
  // being emitted in a loop context. Zero it out.
  i32Const(int32_t(0));
  localSet(bits);
  return true;
}

// The JS-API's ToJSValueFlags:
//
//   ;; load $bits from `loc`
//   (local.set $flags (call $ComponentNewNullProtoJSObject))
//   ;; for each label i
//   (call $ComponentJSObjectSet $flags (global.get $name)
//     (call $ComponentBoolToJSValue
//       (i32.and (i32.shr_u $bits (i32.const i)) (i32.const 1))))
//   (local.get $flags)
bool LiftLowerBuilder::emitToJSValueFlags(const ComponentType& type,
                                          const ValueLoc& loc) {
  const CacheableNameVector& labels = type.asFlags();
  Local bits = addLocal(ValType::I32);
  Local flagsObject = addExternRefLocal();

  // Load the input bits.
  emitGetScalar(GetUintMemoryOps(CanonElemSize(type)), loc);
  localSet(bits);

  // Initialize the output JS object.
  callBuiltin(Id::ComponentNewNullProtoJSObject);
  localSet(flagsObject);

  // For each labeled bit in the flag, set a property with a boolean value.
  for (size_t i = 0; i < labels.length(); i++) {
    // Push flagsObject for later use when setting the label property.
    localGet(flagsObject);

    // Push the label for later use as a property name.
    if (!emitName(labels[i].utf8Bytes(), ComponentJSCase::Camel)) {
      return false;
    }

    // Get the bit for this label and convert to a boolean value.
    localGet(bits);
    i32Const(int32_t(i));
    op(Op::I32ShrU);
    i32Const(1);
    op(Op::I32And);
    callBuiltin(Id::ComponentBoolToJSValue);

    // Set the label property to the bit boolean value.
    callBuiltin(Id::ComponentJSObjectSet);
  }

  localGet(flagsObject);
  return true;
}

//////////////////////////////////////////////////////////////////////////////
//
// Variants, enums, options, and results.

// ToComponentValue for a variant-like type, where `$kind` is the global that
// holds the JS name `kind`:
//
//   ;; VariantRepr::Object
//   ;; emitCheckObject($jsValue)
//   (local.set $label (call $ComponentJSValueToJSString
//     (call $ComponentJSObjectGet $jsValue (global.get $kind))))
//   ;; emitFindCase($label)
//   ;; VariantRepr::Optional
//   (local.set $disc
//     (i32.eqz (call $ComponentIsJSValueNullOrUndefined $jsValue)))
//   ;; VariantRepr::Label
//   (local.set $label (call $ComponentJSValueToJSString $jsValue))
//   ;; emitFindCase($label)
//
//   ;; store $disc to `loc`
//   ;; emitCaseSwitch on $disc
//   ;; case i, with a payload of type T
//   (local.set $payload  ;; VariantRepr::Object, otherwise $jsValue
//     (call $ComponentJSObjectGet $jsValue (global.get $value)))
//   ;; ToComponentValue(T, $payload) to the payload's location, coerced to
//   ;; the joined flat types and zeroing the rest when flattened
//   ;; default: the discriminant is always a case
//   unreachable
bool LiftLowerBuilder::emitToComponentValueVariant(const ComponentType& type,
                                                   Local jsValue,
                                                   const ValueLoc& loc,
                                                   bool parentIsOption) {
  // Get the despecialized cases and joined flat types, if any.
  VariantCaseVector cases;
  ValTypeVector joinedTypes;
  VariantRepr repr = GetVariantRepr(type, parentIsOption);
  if (!GetVariantCases(type, &cases) ||
      (!loc.inMemory() && !GetJoinedTypes(type, &joinedTypes))) {
    return false;
  }

  Local disc = addLocal(ValType::I32);

  // Get the core discriminant for this variant.
  if (repr == VariantRepr::Optional) {
    localGet(jsValue);
    callBuiltin(Id::ComponentIsJSValueNullOrUndefined);
    op(Op::I32Eqz);
    localSet(disc);
  } else {
    Local label = addExternRefLocal();
    if (repr == VariantRepr::Object) {
      emitCheckObject(jsValue);
      localGet(jsValue);
      if (!emitName(mozilla::MakeStringSpan("kind"),
                    ComponentJSCase::Verbatim)) {
        return false;
      }
      callBuiltin(Id::ComponentJSObjectGet);
    } else {
      localGet(jsValue);
    }
    callBuiltin(Id::ComponentJSValueToJSString);
    localSet(label);
    if (!emitFindCase(cases, label, disc)) {
      return false;
    }
  }
  localGet(disc);
  emitSetScalar(GetDiscriminantMemoryOps(type), loc);

  // Switch on the core discriminant to figure out how to convert the payload.
  ValueLoc payloadLoc = GetPayloadLoc(type, loc);
  auto emitCase = [&](size_t i, uint32_t depth) {
    const VariantCase& c = cases[i];
    Local payload = jsValue;
    if (c.type && repr == VariantRepr::Object) {
      payload = addExternRefLocal();
      localGet(jsValue);
      if (!emitName(mozilla::MakeStringSpan("value"),
                    ComponentJSCase::Verbatim)) {
        return false;
      }
      callBuiltin(Id::ComponentJSObjectGet);
      localSet(payload);
    }

    bool parentIsOption = type.kind() == ComponentTypeKind::Option;
    auto toComponentValue = [&](const ValueLoc& dest) {
      return emitToComponentValue(*c.type, payload, dest, parentIsOption);
    };
    if (!emitPayloadToComponentValue(c.type, payloadLoc, joinedTypes,
                                     toComponentValue)) {
      return false;
    }
    br(depth);
    return true;
  };
  auto emitIndex = [&]() { localGet(disc); };
  auto emitDefault = [&]() { op(Op::Unreachable); };
  return emitCaseSwitch(cases.length(), emitIndex, emitCase, emitDefault);
}

// ToJSValue for a variant-like type, where `$label` is the global that holds a
// case's JS name:
//
//   ;; emitCaseSwitch on the discriminant at `loc`
//   ;; case i, with a payload of type T, coerced from the joined flat types
//   ;; when flattened
//   ;; VariantRepr::Object
//   (local.set $result
//     (call $ComponentNewVariantJSObject (global.get $label)
//                                ToJSValue(T, payload)  ;; or null
//                                (i32.const has-payload)))
//   ;; VariantRepr::Optional
//   (local.set $result ToJSValue(T, payload))  ;; or undefined
//   ;; VariantRepr::Label
//   (local.set $result (global.get $label))
//   ;; VariantRepr::Payload
//   (local.set $result ToJSValue(T, payload))
//   ;; default
//   (call $ComponentTrap (i32.const BadDiscriminant))
//   unreachable
//
//   (local.get $result)
bool LiftLowerBuilder::emitToJSValueVariant(const ComponentType& type,
                                            const ValueLoc& loc,
                                            bool parentIsOption) {
  // Get the despecialized cases and joined flat types, if any.
  VariantCaseVector cases;
  ValTypeVector joinedTypes;
  VariantRepr repr = GetVariantRepr(type, parentIsOption);
  if (!GetVariantCases(type, &cases) ||
      (!loc.inMemory() && !GetJoinedTypes(type, &joinedTypes))) {
    return false;
  }

  Local result = addExternRefLocal();
  bool isOption = type.kind() == ComponentTypeKind::Option;
  ValueLoc payloadLoc = GetPayloadLoc(type, loc);
  auto emitCase = [&](size_t i, uint32_t depth) {
    const VariantCase& c = cases[i];
    switch (repr) {
      case VariantRepr::Object:
        // Push the verbatim case label.
        if (!emitName(c.label, ComponentJSCase::Verbatim)) {
          return false;
        }
        if (c.type) {
          if (!emitPayloadToJSValue(*c.type, payloadLoc, joinedTypes,
                                    isOption)) {
            return false;
          }
          i32Const(1);
        } else {
          refNullExtern();
          i32Const(0);
        }
        callBuiltin(Id::ComponentNewVariantJSObject);
        break;
      case VariantRepr::Optional: {
        bool ok = c.type ? emitPayloadToJSValue(*c.type, payloadLoc,
                                                joinedTypes, isOption)
                         : pushValue(UndefinedHandleValue);
        if (!ok) {
          return false;
        }
        break;
      }
      case VariantRepr::Label:
        if (!emitName(c.label, ComponentJSCase::Verbatim)) {
          return false;
        }
        break;
      case VariantRepr::Payload:
        if (!emitPayloadToJSValue(*c.type, payloadLoc, joinedTypes, isOption)) {
          return false;
        }
        break;
      default:
        MOZ_CRASH("invalid variant repr");
    }
    localSet(result);

    // Branch out of the switch.
    br(depth);
    return true;
  };
  auto emitIndex = [&]() {
    // Load the discriminant.
    emitGetScalar(GetDiscriminantMemoryOps(type), loc);
  };
  auto emitDefault = [&]() {
    // If nothing matches, then trap.
    trap(AdapterTrap::BadDiscriminant);
  };

  // Switch on the discriminant.
  if (!emitCaseSwitch(cases.length(), emitIndex, emitCase, emitDefault)) {
    return false;
  }
  localGet(result);
  return true;
}

// ToComponentValue for a union. First does a linear series of resource type
// checks and if none match then switches on the distinguishable kind. Then
// convert the payload while being careful not to re-run an observable type
// check.
//
//   block $found
//     ;; for each case i with an own or borrow of resource type R
//     (local.set $disc (i32.const i))
//     (br_if $found (call $ComponentJSValueIsResource (global.get $self)
//                                                     $jsValue
//                                                     (i32.const R)))
//
//     ;; emitCaseSwitch on (call $ComponentJSValueDistinguishableKind $jsValue)

//     ;; for each kind, with the case i that has it
//     (local.set $disc (i32.const i))
//     (br $found)

//     ;; for each kind that no case has
//     (call $ComponentThrowNoUnionCase)
//     unreachable
//     ;; default: the kind is always a ComponentDistinguishableKind
//     unreachable
//   end
//
//   ;; store $disc to `loc`
//   ;; emitCaseSwitch on $disc
//   ;; case i, with a payload of type T
//   ;; ToComponentValue(T, $jsValue) to the payload's location (skipping host
//   ;;   resource brand checks that were already performed)
//   ;;
//   ;; coerced to the joined flat types and zeroing the rest when flattened
//   ;; default: the discriminant is always a case
//   unreachable
bool LiftLowerBuilder::emitToComponentValueUnion(const ComponentType& type,
                                                 Local jsValue,
                                                 const ValueLoc& loc) {
  const ComponentVariantCaseVector& cases = type.asVariant();
  ValTypeVector joinedTypes;
  if (!loc.inMemory() && !GetJoinedTypes(type, &joinedTypes)) {
    return false;
  }

  // Check resource types first.
  Local disc = addLocal(ValType::I32);
  block(Op::Block);
  for (size_t i = 0; i < cases.length(); i++) {
    if (!cases[i].type->isHandle()) {
      continue;
    }

    i32Const(int32_t(i));
    localSet(disc);

    selfGet();
    localGet(jsValue);
    i32Const(int32_t(
        component_.runtimeResourceTypeIndexForHandle(*cases[i].type).index));
    callBuiltin(Id::ComponentJSValueIsResource);
    brIf(0);
  }

  // Otherwise switch on the distinguishable kind.
  auto emitKind = [&]() {
    localGet(jsValue);
    callBuiltin(Id::ComponentJSValueDistinguishableKind);
  };
  auto emitKindCase = [&](size_t kind, uint32_t depth) {
    // For this distinguishable kind, branch to the first case that has this
    // kind. Validation should ensure there is only one.
    for (size_t i = 0; i < cases.length(); i++) {
      if (GetDistinguishableKinds(*cases[i].type)
              .contains(ComponentDistinguishableKind(kind))) {
        i32Const(int32_t(i));
        localSet(disc);
        br(depth + 1);
        return true;
      }
    }
    callBuiltin(Id::ComponentThrowNoUnionCase);
    op(Op::Unreachable);
    return true;
  };
  auto emitUnreachable = [&]() { op(Op::Unreachable); };
  if (!emitCaseSwitch(size_t(ComponentDistinguishableKind::Limit), emitKind,
                      emitKindCase, emitUnreachable)) {
    return false;
  }
  end();

  // Write the discriminant.
  localGet(disc);
  emitSetScalar(GetDiscriminantMemoryOps(type), loc);

  // Write the payload.
  ValueLoc payloadLoc = GetPayloadLoc(type, loc);
  auto emitCase = [&](size_t i, uint32_t depth) {
    const ComponentType& caseType = *cases[i].type;
    auto toComponentValue = [&](const ValueLoc& dest) {
      // Override the normal ToComponentValue for a host resource type to
      // convert while skipping the brand check.
      if (caseType.isHandle() &&
          component_.isHostResourceType(
              component_.runtimeResourceTypeIndexForHandle(caseType))) {
        selfGet();
        localGet(jsValue);
        i32Const(int32_t(
            component_.runtimeResourceTypeIndexForHandle(caseType).index));
        i32Const(caseType.kind() == ComponentTypeKind::Borrow);
        callBuiltin(Id::ComponentCheckedJSValueToHostResource);
        emitSetScalar(GetScalarMemoryOps(ComponentTypeKind::U32), dest);
        return true;
      }

      return emitToComponentValue(caseType, jsValue, dest,
                                  /*inOption=*/false);
    };

    if (!emitPayloadToComponentValue(cases[i].type, payloadLoc, joinedTypes,
                                     toComponentValue)) {
      return false;
    }
    br(depth);
    return true;
  };
  auto emitIndex = [&]() { localGet(disc); };
  return emitCaseSwitch(cases.length(), emitIndex, emitCase, emitUnreachable);
}

template <typename F>
bool LiftLowerBuilder::emitPayloadToComponentValue(
    const mozilla::Maybe<ComponentType>& caseType, const ValueLoc& payloadLoc,
    const ValTypeVector& joinedTypes, F toComponentValue) {
  // If the payload goes in memory, just convert it there.
  if (payloadLoc.inMemory()) {
    return !caseType || toComponentValue(payloadLoc);
  }

  // Otherwise we're converting into locals. The dest locals for the payload
  // are the 'joined' representation across all variants cases. e.g. if there
  // is a `i32` case and an `i64` case, they get joined to a single `i64` flat
  // local.
  ValTypeVector caseTypes;
  if (caseType) {
    // Flatten this case as if it wasn't joined.
    if (!FlattenType(*caseType, &caseTypes)) {
      return false;
    }

    // Convert from JS value into flat locals for this specific case.
    LocalRange caseLocals = addLocalSpan(caseTypes);
    if (!toComponentValue(ValueLoc::flat(caseLocals))) {
      return false;
    }

    // Reinterpret this case's flat locals into the joined payloads flat locals.
    //
    // TODO(wasm-cm): Find a way to make `emitToComponentValue` do this so that
    // we can reduce the numbers of locals we emit.
    for (size_t i = 0; i < caseTypes.length(); i++) {
      localGet(Local(caseLocals.start + i));
      emitReinterpretNumeric(caseTypes[i], joinedTypes[i]);
      localSet(Local(payloadLoc.flatLocals().start + i));
    }
  }

  // Zero out all other payload flat locals that our case's flat types didn't
  // touch.
  for (size_t i = caseTypes.length(); i < joinedTypes.length(); i++) {
    zero(joinedTypes[i]);
    localSet(Local(payloadLoc.flatLocals().start + i));
  }
  return true;
}

bool LiftLowerBuilder::emitPayloadToJSValue(const ComponentType& caseType,
                                            const ValueLoc& payloadLoc,
                                            const ValTypeVector& joinedTypes,
                                            bool parentIsOption) {
  // If the payload is in memory, just use the normal emitToJSValue.
  if (payloadLoc.inMemory()) {
    return emitToJSValue(caseType, payloadLoc, parentIsOption);
  }

  // Get this case's flattened representation independent from being joined in
  // a variant payload.
  ValTypeVector caseTypes;
  if (!FlattenType(caseType, &caseTypes)) {
    return false;
  }

  // Coerce from the joined flattened representation to the independent one.
  LocalRange caseLocals = addLocalSpan(caseTypes);
  for (size_t i = 0; i < caseTypes.length(); i++) {
    localGet(Local(payloadLoc.flatLocals().start + i));
    emitReinterpretNumeric(joinedTypes[i], caseTypes[i]);
    localSet(Local(caseLocals.start + i));
  }

  // Convert the indepenedent flat locals to a JS value.
  return emitToJSValue(caseType, ValueLoc::flat(caseLocals), parentIsOption);
}

//////////////////////////////////////////////////////////////////////////////
//
// Lifted and lowered functions.

enum LiftedFunctionSlots {
  LiftedFunctionSlot_Adapter,
  LiftedFunctionSlot_Instance,
  // Whether the function takes its first parameter as its receiver.
  LiftedFunctionSlot_IsMethod,
};

// The JS-API's "invoke a component function".
//
// TODO(wasm-cm): The logic here could be folded into the generated lift
// adapter function. This would speed up calls from JS into a component by
// avoiding having to bounce through the interpreter.
//
// There are two blockers:
//   1. Lifted functions must be treated as JS functions (not core wasm
//      functions) in JS. They should not be subclasses of WebAssembly.Function
//      or generate type mismatches when imported into core wasm with the wrong
//      type. We need some way of getting an exported wasm function while
//      avoiding those things.
//   2. We need to catch all exceptions and traps that happen in the function
//      and convert them into a lockdown state. `try_table` is not sufficient
//      for this because it doesn't handle OOMs, uncatchable exceptions, or
//      wasm traps. We either need to teach the unwinder to lockdown component
//      instances when an exception escapes it, or to add a new exception
//      mechanism that can catch anything.
static bool LiftedFunction(JSContext* cx, unsigned argc, Value* vp) {
  CallArgs args = CallArgsFromVp(argc, vp);
  JSFunction& callee = args.callee().as<JSFunction>();

  bool isMethod =
      callee.getExtendedSlot(LiftedFunctionSlot_IsMethod).toBoolean();

  ComponentInstance& instance =
      callee.getExtendedSlot(LiftedFunctionSlot_Instance)
          .toObject()
          .as<WasmComponentInstanceObject>()
          .instance();
  if (instance.trapped()) {
    ReportTrapError(cx, JSMSG_WASM_COMPONENT_TRAPPED);
    return false;
  }

  RootedValue adapter(cx, callee.getExtendedSlot(LiftedFunctionSlot_Adapter));
  uint32_t numParams = adapter.toObject().as<JSFunction>().nargs();
  InvokeArgs adapterArgs(cx);
  if (!adapterArgs.init(cx, numParams)) {
    return false;
  }
  if (isMethod) {
    adapterArgs[0].set(args.thisv());
  }
  for (uint32_t i = isMethod; i < numParams; i++) {
    adapterArgs[i].set(args.get(i - isMethod));
  }

  // If the call fails after control flow enters the component, the instance
  // must be locked down, regardless of whether or not a trap occurred. (e.g.
  // JS -> component value conversion could fail after `realloc` has been
  // called, leaving the component in an inconsistent state.)
  //
  // It is possible for lifted function calls to be nested, so the previous
  // state must be saved and restored.
  bool outerEnteredGuest = instance.liftCallEnteredGuest();
  instance.setLiftCallEnteredGuest(false);

  // Track the borrowed handles given to this call.
  size_t callScopeDepth = instance.callScopeDepth();
  if (!instance.pushCallScope()) {
    ReportOutOfMemory(cx);
    return false;
  }

  auto restoreAfterCall = mozilla::MakeScopeExit([&] {
    instance.setLiftCallEnteredGuest(outerEnteredGuest);

    // Multiple call scopes could have been left behind if there was a trap,
    // clean them all up.
    instance.popCallScopesTo(callScopeDepth);
  });

  // Call the real lifted function adapter, catching all errors including traps
  // here.
  if (Call(cx, adapter, UndefinedHandleValue, adapterArgs, args.rval())) {
    return true;
  }

  // Traps or any exception after the lift entered the guest result in lockdown
  // state.
  if (IsPendingTrap(cx) || instance.liftCallEnteredGuest()) {
    instance.setTrapped();
  }
  return false;
}

bool wasm::CreateLiftedFunction(
    JSContext* cx, Handle<WasmComponentInstanceObject*> instanceObj,
    const ComponentLiftedFuncDesc& liftedFunc, HandleFunction callee,
    const ComponentCanonOptValues& opts, Handle<JSAtom*> name, bool isMethod,
    MutableHandleFunction result) {
  const ComponentFuncType& funcType = liftedFunc.funcTypeDef().asFunc();
  ValTypeVector params, results;
  if (!params.appendN(ValType(RefType::extern_()),
                      funcType.paramTypes.length()) ||
      (funcType.resultType && !results.append(ValType(RefType::extern_())))) {
    ReportOutOfMemory(cx);
    return false;
  }

  RootedFunction adapter(cx);
  LiftLowerBuilder b(cx, instanceObj->instance().component());
  uint32_t calleeIndex;
  mozilla::Maybe<uint32_t> postReturnFuncIndex;
  if (!b.init(instanceObj) || !b.addLiftCallEnteredGuestGlobal(instanceObj) ||
      !b.importWasmFunc(callee, &calleeIndex) ||
      !b.importCanonOpts(opts, &postReturnFuncIndex) ||
      !b.defineAdapterFunc(std::move(params), std::move(results)) ||
      !b.emitLiftAdapter(liftedFunc, calleeIndex, postReturnFuncIndex) ||
      !b.finish(&adapter)) {
    ReportOutOfMemory(cx);
    return false;
  }

  // Wrap the adapter function in a JSNative `LiftedFunction`. See the function
  // for details on why we can't just use the adapter function yet.
  uint32_t numParams = funcType.paramTypes.length();
  MOZ_ASSERT_IF(isMethod, numParams > 0);
  result.set(NewNativeFunction(cx, LiftedFunction, numParams - isMethod, name,
                               gc::AllocKind::FUNCTION_EXTENDED));
  if (!result) {
    return false;
  }
  result->initExtendedSlot(LiftedFunctionSlot_Adapter, ObjectValue(*adapter));
  result->initExtendedSlot(LiftedFunctionSlot_Instance,
                           ObjectValue(*instanceObj));
  result->initExtendedSlot(LiftedFunctionSlot_IsMethod, BooleanValue(isMethod));
  return true;
}

bool wasm::CreateLoweredFunction(
    JSContext* cx, Handle<WasmComponentInstanceObject*> instanceObj,
    const ComponentFuncType& funcType,
    const ComponentLoweredFuncDesc& loweredFunc, HandleObject hostCallable,
    const ComponentCanonOptValues& opts, MutableHandleFunction result) {
  ValTypeVector hostParams, hostResults;
  if (!hostParams.appendN(ValType(RefType::extern_()),
                          funcType.paramTypes.length()) ||
      (funcType.resultType &&
       !hostResults.append(ValType(RefType::extern_())))) {
    ReportOutOfMemory(cx);
    return false;
  }

  LiftLowerBuilder b(cx, instanceObj->instance().component());
  uint32_t hostIndex;
  mozilla::Maybe<uint32_t> postReturnFuncIndex;
  if (!b.init(instanceObj) ||
      !b.importJSFunc(hostCallable, std::move(hostParams),
                      std::move(hostResults), &hostIndex) ||
      !b.importCanonOpts(opts, &postReturnFuncIndex) ||
      !b.defineAdapterFuncWithType(
          *loweredFunc.coreFlattenedFuncType.coreFuncTypeDef) ||
      !b.emitLowerAdapter(funcType, loweredFunc, hostIndex) ||
      !b.finish(result)) {
    ReportOutOfMemory(cx);
    return false;
  }
  MOZ_ASSERT(!postReturnFuncIndex);
  return true;
}

//////////////////////////////////////////////////////////////////////////////
//
// ResourceBuiltinBuilder.

namespace {

// Builds the adapter for a resource builtin, which calls the builtin module
// function for it with the component instance and runtime resource type.
class MOZ_STACK_CLASS ResourceBuiltinBuilder : public AdapterBuilder {
 public:
  explicit ResourceBuiltinBuilder(JSContext* cx) : AdapterBuilder(cx) {}

  // `dtorIndex` is the function index of the destructor, if resource.drop
  // should call one.
  void emitBuiltin(ComponentResourceBuiltin::Kind kind,
                   RuntimeResourceTypeIndex rt,
                   mozilla::Maybe<uint32_t> dtorIndex);
};

}  // namespace

// The code for each of the builtins is:
//
//   (func (param $rep i32) (result i32)
//     ;; emitCheckMayLeave()
//     (call $ComponentResourceNew (global.get $self) $rep (i32.const rt)))
//
//   (func (param $handle i32) (result i32)
//     (call $ComponentResourceRep (global.get $self) $handle (i32.const rt)))
//
//   (func (param $handle i32)
//     ;; emitCheckMayLeave()
//     (call $ComponentResourceDrop (global.get $self) $handle (i32.const rt))
//     ;; without a destructor
//     drop
//     ;; with a destructor
//     (local.set $rep)
//     (if (i64.ge_s (local.get $rep) (i64.const 0))
//       (call $dtor (i32.wrap_i64 (local.get $rep)))))
void ResourceBuiltinBuilder::emitBuiltin(ComponentResourceBuiltin::Kind kind,
                                         RuntimeResourceTypeIndex rt,
                                         mozilla::Maybe<uint32_t> dtorIndex) {
  MOZ_ASSERT_IF(dtorIndex,
                kind == ComponentResourceBuiltin::Kind::ResourceDrop);

  // resource.rep is allowed when the instance may not leave.
  if (kind != ComponentResourceBuiltin::Kind::ResourceRep) {
    emitCheckMayLeave();
  }

  selfGet();
  localGet(Local(0));
  i32Const(int32_t(rt.index));
  switch (kind) {
    case ComponentResourceBuiltin::Kind::ResourceNew:
      callBuiltin(Id::ComponentResourceNew);
      break;
    case ComponentResourceBuiltin::Kind::ResourceRep:
      callBuiltin(Id::ComponentResourceRep);
      break;
    case ComponentResourceBuiltin::Kind::ResourceDrop:
      callBuiltin(Id::ComponentResourceDrop);

      if (!dtorIndex) {
        // If we don't need to run a dtor, we're done.
        op(Op::Drop);
        break;
      }

      // Otherwise call the dtor for a non-negative rep.
      Local rep = addLocal(ValType::I64);
      localSet(rep);

      // Skip negative reps which are borrows.
      localGet(rep);
      zero(ValType::I64);
      op(Op::I64GeS);
      block(Op::If);
      {
        callGuest(*dtorIndex, mozilla::Nothing(), [&]() {
          localGet(rep);
          op(Op::I32WrapI64);
        });
      }
      end();
      break;
  }
}

bool wasm::CreateResourceBuiltinFunction(
    JSContext* cx, Handle<WasmComponentInstanceObject*> instanceObj,
    ComponentResourceBuiltin::Kind kind, RuntimeResourceTypeIndex rt,
    const TypeDef& coreFuncType, HandleFunction dtor,
    MutableHandleFunction result) {
  ResourceBuiltinBuilder b(cx);
  if (!b.init(instanceObj)) {
    return false;
  }
  mozilla::Maybe<uint32_t> dtorIndex;
  if (dtor) {
    dtorIndex.emplace();
    if (!b.importWasmFunc(dtor, dtorIndex.ptr())) {
      return false;
    }
  }
  if (!b.defineAdapterFuncWithType(coreFuncType)) {
    return false;
  }
  b.emitBuiltin(kind, rt, dtorIndex);
  return b.finish(result);
}

//////////////////////////////////////////////////////////////////////////////
//
// CastBuilder.

namespace {

// Builds the adapter for a lowered `wasm:js/cast` function.
class MOZ_STACK_CLASS CastBuilder : public AdapterBuilder {
 public:
  explicit CastBuilder(JSContext* cx) : AdapterBuilder(cx) {}

  void emitCast(const ComponentFuncType& funcType,
                const ComponentJSCastFunc& cast);
};

}  // namespace

// The code for an infallible cast is:
//
//   (func (param $handle i32) (result i32)
//     ;; emitCheckMayLeave()
//     (local.set $cast
//       (call $ComponentResourceCast (global.get $self) $handle
//                                    (i32.const from) (i32.const to)))
//     (if (i32.eqz $cast)
//       (call $ComponentTrap (i32.const BadCast)))
//     $cast)
//
// The code for a fallible cast is:
//
//   (func (param $handle i32) (param $retptr i32)
//     ;; emitCheckMayLeave()
//     (local.set $cast
//       (call $ComponentResourceCast (global.get $self) $handle
//                                    (i32.const from) (i32.const to)))
//     ;; emitCheckPointer($retptr)
//     ;; store the discriminant (i32.eqz $cast) to $retptr
//     (if $cast
//       ;; store $cast to the payload of $retptr
//     ))
void CastBuilder::emitCast(const ComponentFuncType& funcType,
                           const ComponentJSCastFunc& cast) {
  Local castFromHandle(0);
  Local castToHandle = addLocal(ValType::I32);

  emitCheckMayLeave();

  // Call the cast builtin.
  selfGet();
  localGet(castFromHandle);
  i32Const(int32_t(cast.from.index));
  i32Const(int32_t(cast.to.index));
  callBuiltin(Id::ComponentResourceCast);
  localSet(castToHandle);

  // If we're infallible, then trap on a null handle, or else return it.
  if (!cast.fallible_) {
    localGet(castToHandle);
    op(Op::I32Eqz);
    block(Op::If);
    trap(AdapterTrap::BadCast);
    end();
    localGet(castToHandle);
    return;
  }

  // If we're fallible, then we have to write a `result<T>` to the result
  // pointer parameter.
  const ComponentType& resultType = *funcType.resultType;
  Local retPtr(1);
  ValueLoc loc = ValueLoc::memory(retPtr, 0);
  emitCheckPointer(resultType, retPtr);

  // Write the discriminant, which is 1 (error) if we got a null handle.
  localGet(castToHandle);
  op(Op::I32Eqz);
  emitSetScalar(GetDiscriminantMemoryOps(resultType), loc);

  // Write the payload, if any.
  localGet(castToHandle);
  block(Op::If);
  {
    localGet(castToHandle);
    emitSetI32(GetPayloadLoc(resultType, loc), 0);
  }
  end();
}

bool wasm::CreateCastFunction(JSContext* cx,
                              Handle<WasmComponentInstanceObject*> instanceObj,
                              const ComponentFuncType& funcType,
                              const ComponentLoweredFuncDesc& loweredFunc,
                              const ComponentJSCastFunc& cast,
                              const ComponentCanonOptValues& opts,
                              MutableHandleFunction result) {
  CastBuilder b(cx);
  if (!b.init(instanceObj) || (opts.memory && !b.importMemory(opts.memory)) ||
      !b.defineAdapterFuncWithType(
          *loweredFunc.coreFlattenedFuncType.coreFuncTypeDef)) {
    return false;
  }
  b.emitCast(funcType, cast);
  return b.finish(result);
}

#endif  // ENABLE_WASM_COMPONENTS
