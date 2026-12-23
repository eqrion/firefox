/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "wasm/WasmComponentBuiltins.h"

#ifdef ENABLE_WASM_COMPONENTS

#  include "mozilla/Utf16.h"

#  include "builtin/Array.h"
#  include "builtin/String.h"
#  include "jit/AtomicOperations.h"
#  include "js/Conversions.h"
#  include "js/experimental/TypedData.h"
#  include "js/friend/ErrorMessages.h"  // js::GetErrorMessage, JSMSG_*
#  include "util/Unicode.h"
#  include "vm/BigIntType.h"
#  include "vm/ErrorObject.h"
#  include "vm/Interpreter.h"
#  include "vm/Iteration.h"
#  include "vm/SharedMem.h"
#  include "vm/TypedArrayObject.h"
#  include "wasm/WasmBuiltins.h"
#  include "wasm/WasmInstance.h"
#  include "wasm/WasmJS.h"

#  include "vm/JSObject-inl.h"
#  include "vm/NativeObject-inl.h"
#  include "wasm/WasmInstance-inl.h"

using namespace js;
using namespace js::wasm;

//////////////////////////////////////////////////////////////////////////////
//
// Scalars.

int32_t wasm::ComponentJSValueToBool(Instance* instance, void* valueRef) {
  MOZ_ASSERT(SASigComponentJSValueToBool.failureMode ==
             FailureMode::Infallible);
  JSContext* cx = instance->cx();
  RootedValue value(cx, AnyRef::fromCompiledCode(valueRef).toJSValue());
  return ToBoolean(value);
}

int32_t wasm::ComponentJSValueToInt32(Instance* instance, void* valueRef) {
  MOZ_ASSERT(SASigComponentJSValueToInt32.failureMode ==
             FailureMode::FailOnInstanceFlag);
  JSContext* cx = instance->cx();
  RootedValue value(cx, AnyRef::fromCompiledCode(valueRef).toJSValue());
  int32_t result;
  if (!ToInt32(cx, value, &result)) {
    return instance->failBuiltin<int32_t>();
  }
  return result;
}

int64_t wasm::ComponentJSValueToInt64(Instance* instance, void* valueRef) {
  MOZ_ASSERT(SASigComponentJSValueToInt64.failureMode ==
             FailureMode::FailOnInstanceFlag);
  JSContext* cx = instance->cx();
  RootedValue value(cx, AnyRef::fromCompiledCode(valueRef).toJSValue());
  BigInt* bigInt = ToBigInt(cx, value);
  if (!bigInt) {
    return instance->failBuiltin<int64_t>();
  }
  return BigInt::toInt64(bigInt);
}

double wasm::ComponentJSValueToFloat(Instance* instance, void* valueRef) {
  MOZ_ASSERT(SASigComponentJSValueToFloat.failureMode ==
             FailureMode::FailOnInstanceFlag);
  JSContext* cx = instance->cx();
  RootedValue value(cx, AnyRef::fromCompiledCode(valueRef).toJSValue());
  double number;
  if (!ToNumber(cx, value, &number)) {
    return instance->failBuiltin<double>();
  }
  return number;
}

// Convert a JSString to exactly a single Unicode scalar value.
static bool JSStringToChar(JSLinearString* str, char32_t* result) {
  size_t length = str->length();
  if (length == 1 && !unicode::IsSurrogate(str->latin1OrTwoByteChar(0))) {
    *result = str->latin1OrTwoByteChar(0);
    return true;
  }

  if (length == 2 && unicode::IsLeadSurrogate(str->latin1OrTwoByteChar(0)) &&
      unicode::IsTrailSurrogate(str->latin1OrTwoByteChar(1))) {
    *result = unicode::UTF16Decode(str->latin1OrTwoByteChar(0),
                                   str->latin1OrTwoByteChar(1));
    return true;
  }

  return false;
}

int32_t wasm::ComponentJSValueToChar(Instance* instance, void* valueRef) {
  MOZ_ASSERT(SASigComponentJSValueToChar.failureMode ==
             FailureMode::FailOnNegI32);
  JSContext* cx = instance->cx();
  RootedValue value(cx, AnyRef::fromCompiledCode(valueRef).toJSValue());
  JSString* string = ToString(cx, value);
  JSLinearString* str = string ? string->ensureLinear(cx) : nullptr;
  if (!str) {
    return -1;
  }

  char32_t codePoint;
  if (JSStringToChar(str, &codePoint)) {
    return int32_t(codePoint);
  }

  JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                            JSMSG_WASM_COMPONENT_BAD_CHAR);
  return -1;
}

void* wasm::ComponentBoolToJSValue(Instance* instance, int32_t value) {
  MOZ_ASSERT(SASigComponentBoolToJSValue.failureMode ==
             FailureMode::FailOnInvalidRef);
  JSContext* cx = instance->cx();
  // Any non-zero value is true.
  bool boolValue = value != 0;
  RootedValue jsValue(cx, BooleanValue(boolValue));
  return AnyRef::fromJSValueOrInvalid(cx, jsValue).forCompiledCode();
}

void* wasm::ComponentS32ToJSValue(Instance* instance, int32_t value) {
  MOZ_ASSERT(SASigComponentS32ToJSValue.failureMode ==
             FailureMode::FailOnInvalidRef);
  JSContext* cx = instance->cx();
  RootedValue jsValue(cx, Int32Value(value));
  return AnyRef::fromJSValueOrInvalid(cx, jsValue).forCompiledCode();
}

void* wasm::ComponentU32ToJSValue(Instance* instance, int32_t value) {
  MOZ_ASSERT(SASigComponentU32ToJSValue.failureMode ==
             FailureMode::FailOnInvalidRef);
  JSContext* cx = instance->cx();
  RootedValue jsValue(cx, NumberValue(uint32_t(value)));
  return AnyRef::fromJSValueOrInvalid(cx, jsValue).forCompiledCode();
}

void* wasm::ComponentS64ToJSValue(Instance* instance, int64_t value) {
  MOZ_ASSERT(SASigComponentS64ToJSValue.failureMode ==
             FailureMode::FailOnInvalidRef);
  JSContext* cx = instance->cx();
  BigInt* bigInt = BigInt::createFromInt64(cx, value);
  if (!bigInt) {
    return AnyRef::invalid().forCompiledCode();
  }
  RootedValue jsValue(cx, BigIntValue(bigInt));
  return AnyRef::fromJSValueOrInvalid(cx, jsValue).forCompiledCode();
}

void* wasm::ComponentU64ToJSValue(Instance* instance, int64_t value) {
  MOZ_ASSERT(SASigComponentU64ToJSValue.failureMode ==
             FailureMode::FailOnInvalidRef);
  JSContext* cx = instance->cx();
  BigInt* bigInt = BigInt::createFromUint64(cx, uint64_t(value));
  if (!bigInt) {
    return AnyRef::invalid().forCompiledCode();
  }
  RootedValue jsValue(cx, BigIntValue(bigInt));
  return AnyRef::fromJSValueOrInvalid(cx, jsValue).forCompiledCode();
}

void* wasm::ComponentFloatToJSValue(Instance* instance, double value) {
  MOZ_ASSERT(SASigComponentFloatToJSValue.failureMode ==
             FailureMode::FailOnInvalidRef);
  JSContext* cx = instance->cx();
  RootedValue jsValue(cx, NumberValue(value));
  return AnyRef::fromJSValueOrInvalid(cx, jsValue).forCompiledCode();
}

void* wasm::ComponentCharToJSValue(Instance* instance, int32_t value) {
  MOZ_ASSERT(SASigComponentCharToJSValue.failureMode ==
             FailureMode::FailOnInvalidRef);
  JSContext* cx = instance->cx();
  // A char is a Unicode scalar value, which is any code point that isn't a
  // surrogate.
  char32_t codePoint = char32_t(uint32_t(value));
  if (!mozilla::IsValidCodePoint(codePoint)) {
    ReportTrapError(cx, JSMSG_WASM_BAD_CODEPOINT);
    return AnyRef::invalid().forCompiledCode();
  }
  JSLinearString* str = StringFromCodePoint(cx, codePoint);
  if (!str) {
    return AnyRef::invalid().forCompiledCode();
  }
  RootedValue jsValue(cx, StringValue(str));
  return AnyRef::fromJSValueOrInvalid(cx, jsValue).forCompiledCode();
}

//////////////////////////////////////////////////////////////////////////////
//
// Memory.

// Gets [ptr, ptr + length) in memory 0, or traps if it is out of bounds.
static uint8_t* GetMemoryRange(Instance* instance, uint32_t ptr,
                               uint64_t length) {
  uint64_t memoryLength = instance->memory(0)->volatileMemoryLength();
  if (uint64_t(ptr) + length > memoryLength) {
    ReportTrapError(instance->cx(), JSMSG_WASM_OUT_OF_BOUNDS);
    return nullptr;
  }
  return instance->memoryBase(0).unwrap() + ptr;
}

static bool CheckAlignment(Instance* instance, uint32_t ptr,
                           uint32_t alignment) {
  if (ptr % alignment != 0) {
    ReportTrapError(instance->cx(), JSMSG_WASM_UNALIGNED_ACCESS);
    return false;
  }
  return true;
}

int32_t wasm::ComponentCheckRange(Instance* instance, int32_t ptr,
                                  int32_t count, int32_t elemSize,
                                  int32_t alignment) {
  MOZ_ASSERT(SASigComponentCheckRange.failureMode == FailureMode::FailOnNegI32);
  if (!CheckAlignment(instance, uint32_t(ptr), uint32_t(alignment)) ||
      !GetMemoryRange(instance, uint32_t(ptr),
                      uint64_t(uint32_t(count)) * uint32_t(elemSize))) {
    return -1;
  }
  return 0;
}

// The canonical ABI's checks in load_list_from_range. Returns the list's
// memory, or traps.
static uint8_t* GetListRange(Instance* instance, uint32_t ptr, uint32_t length,
                             uint32_t elemSize, uint32_t alignment) {
  constexpr uint64_t MaxListByteLength = (1 << 28) - 1;
  uint64_t byteLength = uint64_t(length) * elemSize;
  if (byteLength > MaxListByteLength) {
    ReportTrapError(instance->cx(), JSMSG_WASM_COMPONENT_LIST_TOO_LARGE);
    return nullptr;
  }
  if (!CheckAlignment(instance, ptr, alignment)) {
    return nullptr;
  }
  return GetMemoryRange(instance, ptr, byteLength);
}

int32_t wasm::ComponentCheckListRange(Instance* instance, int32_t ptr,
                                      int32_t length, int32_t elemSize,
                                      int32_t alignment) {
  MOZ_ASSERT(SASigComponentCheckListRange.failureMode ==
             FailureMode::FailOnNegI32);
  if (!GetListRange(instance, uint32_t(ptr), uint32_t(length),
                    uint32_t(elemSize), uint32_t(alignment))) {
    return -1;
  }
  return 0;
}

//////////////////////////////////////////////////////////////////////////////
//
// Lists and tuples.

void* wasm::ComponentJSArrayFromIterable(Instance* instance, void* valueRef,
                                         int32_t elemSize) {
  MOZ_ASSERT(SASigComponentJSArrayFromIterable.failureMode ==
             FailureMode::FailOnInvalidRef);
  JSContext* cx = instance->cx();

  RootedValue value(cx, AnyRef::fromCompiledCode(valueRef).toJSValue());
  if (!value.isObject()) {
    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr, JSMSG_NOT_ITERABLE,
                              "value");
    return AnyRef::invalid().forCompiledCode();
  }

  Rooted<ArrayObject*> array(cx);
  if (IsArrayWithDefaultIterator<MustBePacked::Yes>(&value.toObject(), cx)) {
    // Iterating a packed array with the default iterator is unobservable, so
    // its elements are copied directly.
    // TODO(wasm-cm): could we just pass the array through unchanged?
    Rooted<ArrayObject*> source(cx, &value.toObject().as<ArrayObject>());
    uint32_t length = source->getDenseInitializedLength();
    array = NewDenseFullyAllocatedArray(cx, length);
    // The allocation can GC and move the source's elements, so they must be
    // read after it.
    if (array) {
      array->initDenseElements(source->getDenseElements(), length);
    }
  } else {
    // Otherwise, we need to iterate to build the array.
    array = IterableToArray(cx, value);
  }
  if (!array) {
    return AnyRef::invalid().forCompiledCode();
  }

  // The list's size in bytes must fit in a 32-bit memory.
  // TODO(wasm-cm): Move this elsewhere.
  if (uint64_t(array->length()) * uint32_t(elemSize) > UINT32_MAX) {
    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                              JSMSG_WASM_COMPONENT_LIST_TOO_LONG);
    return AnyRef::invalid().forCompiledCode();
  }

  RootedValue arrayValue(cx, ObjectValue(*array));
  return AnyRef::fromJSValueOrInvalid(cx, arrayValue).forCompiledCode();
}

int32_t wasm::ComponentJSArrayLength(Instance* instance, void* arrayRef) {
  MOZ_ASSERT(SASigComponentJSArrayLength.failureMode ==
             FailureMode::Infallible);
  return int32_t(AnyRef::fromCompiledCode(arrayRef)
                     .toJSObject()
                     .as<ArrayObject>()
                     .length());
}

void* wasm::ComponentJSArrayGet(Instance* instance, void* arrayRef,
                                int32_t index) {
  MOZ_ASSERT(SASigComponentJSArrayGet.failureMode ==
             FailureMode::FailOnInvalidRef);
  JSContext* cx = instance->cx();

  // The array is from ComponentJSArrayFromIterable, so its elements are
  // dense.
  ArrayObject& array =
      AnyRef::fromCompiledCode(arrayRef).toJSObject().as<ArrayObject>();
  RootedValue value(cx, uint32_t(index) < array.length()
                            ? array.getDenseElement(uint32_t(index))
                            : UndefinedValue());
  return AnyRef::fromJSValueOrInvalid(cx, value).forCompiledCode();
}

void* wasm::ComponentNewJSArray(Instance* instance, int32_t length) {
  MOZ_ASSERT(SASigComponentNewJSArray.failureMode ==
             FailureMode::FailOnInvalidRef);
  JSContext* cx = instance->cx();

  ArrayObject* array = NewDenseFullyAllocatedArray(cx, uint32_t(length));
  if (!array) {
    return AnyRef::invalid().forCompiledCode();
  }

  RootedValue value(cx, ObjectValue(*array));
  return AnyRef::fromJSValueOrInvalid(cx, value).forCompiledCode();
}

int32_t wasm::ComponentJSArraySet(Instance* instance, void* arrayRef,
                                  int32_t index, void* valueRef) {
  MOZ_ASSERT(SASigComponentJSArraySet.failureMode == FailureMode::FailOnNegI32);
  JSContext* cx = instance->cx();

  Rooted<ArrayObject*> array(
      cx, &AnyRef::fromCompiledCode(arrayRef).toJSObject().as<ArrayObject>());
  RootedValue value(cx, AnyRef::fromCompiledCode(valueRef).toJSValue());
  if (!DefineDataElement(cx, array, uint32_t(index), value)) {
    return -1;
  }

  return 0;
}

//////////////////////////////////////////////////////////////////////////////
//
// Records and flags.

int32_t wasm::ComponentIsJSObject(Instance* instance, void* valueRef) {
  MOZ_ASSERT(SASigComponentIsJSObject.failureMode == FailureMode::Infallible);
  return AnyRef::fromCompiledCode(valueRef).toJSValue().isObject();
}

void* wasm::ComponentJSObjectGet(Instance* instance, void* objectRef,
                                 void* nameRef) {
  MOZ_ASSERT(SASigComponentJSObjectGet.failureMode ==
             FailureMode::FailOnInvalidRef);
  JSContext* cx = instance->cx();

  RootedObject obj(cx, &AnyRef::fromCompiledCode(objectRef).toJSObject());
  RootedId name(
      cx,
      AtomToId(
          &AnyRef::fromCompiledCode(nameRef).toJSValue().toString()->asAtom()));
  RootedValue value(cx);
  if (!GetProperty(cx, obj, obj, name, &value)) {
    return AnyRef::invalid().forCompiledCode();
  }

  return AnyRef::fromJSValueOrInvalid(cx, value).forCompiledCode();
}

void* wasm::ComponentNewNullProtoJSObject(Instance* instance) {
  MOZ_ASSERT(SASigComponentNewNullProtoJSObject.failureMode ==
             FailureMode::FailOnInvalidRef);
  JSContext* cx = instance->cx();

  JSObject* obj = NewPlainObjectWithProto(cx, nullptr);
  if (!obj) {
    return AnyRef::invalid().forCompiledCode();
  }

  RootedValue value(cx, ObjectValue(*obj));
  return AnyRef::fromJSValueOrInvalid(cx, value).forCompiledCode();
}

int32_t wasm::ComponentJSObjectSet(Instance* instance, void* objectRef,
                                   void* nameRef, void* valueRef) {
  MOZ_ASSERT(SASigComponentJSObjectSet.failureMode ==
             FailureMode::FailOnNegI32);
  JSContext* cx = instance->cx();

  RootedObject obj(cx, &AnyRef::fromCompiledCode(objectRef).toJSObject());
  RootedId name(
      cx,
      AtomToId(
          &AnyRef::fromCompiledCode(nameRef).toJSValue().toString()->asAtom()));
  RootedValue value(cx, AnyRef::fromCompiledCode(valueRef).toJSValue());
  if (!DefineDataProperty(cx, obj, name, value, JSPROP_ENUMERATE)) {
    return -1;
  }

  return 0;
}

//////////////////////////////////////////////////////////////////////////////
//
// Variants.

void* wasm::ComponentNewVariantJSObject(Instance* instance, void* kindRef,
                                        void* valueRef, int32_t hasValue) {
  MOZ_ASSERT(SASigComponentNewVariantJSObject.failureMode ==
             FailureMode::FailOnInvalidRef);
  JSContext* cx = instance->cx();
  RootedValue kind(cx, AnyRef::fromCompiledCode(kindRef).toJSValue());
  RootedValue value(cx, AnyRef::fromCompiledCode(valueRef).toJSValue());

  // Allocate an object, and set the `kind` and `value` properties.
  RootedObject obj(cx, NewPlainObjectWithProto(cx, nullptr));
  if (!obj ||
      !DefineDataProperty(cx, obj, cx->names().kind, kind, JSPROP_ENUMERATE) ||
      (hasValue && !DefineDataProperty(cx, obj, cx->names().value, value,
                                       JSPROP_ENUMERATE))) {
    return AnyRef::invalid().forCompiledCode();
  }

  return AnyRef::fromJSObject(*obj).forCompiledCode();
}

int32_t wasm::ComponentIsJSValueNullOrUndefined(Instance* instance,
                                                void* valueRef) {
  MOZ_ASSERT(SASigComponentIsJSValueNullOrUndefined.failureMode ==
             FailureMode::Infallible);
  return AnyRef::fromCompiledCode(valueRef).toJSValue().isNullOrUndefined();
}

//////////////////////////////////////////////////////////////////////////////
//
// Unions.

int32_t wasm::ComponentJSValueDistinguishableKind(Instance* instance,
                                                  void* valueRef) {
  MOZ_ASSERT(SASigComponentJSValueDistinguishableKind.failureMode ==
             FailureMode::FailOnNegI32);
  JSContext* cx = instance->cx();
  RootedValue value(cx, AnyRef::fromCompiledCode(valueRef).toJSValue());

  if (value.isString()) {
    return int32_t(ComponentDistinguishableKind::String);
  }
  if (value.isBoolean() || value.isNumber() || value.isBigInt()) {
    return int32_t(ComponentDistinguishableKind::Numeric);
  }
  if (!value.isObject()) {
    JS_ReportErrorNumberUTF8(cx, GetErrorMessage, nullptr,
                             JSMSG_WASM_COMPONENT_NO_UNION_CASE);
    return -1;
  }

  RootedObject obj(cx, &value.toObject());
  bool isArray;
  if (!IsArray(cx, obj, &isArray)) {
    return -1;
  }
  if (isArray || obj->canUnwrapAs<TypedArrayObject>()) {
    return int32_t(ComponentDistinguishableKind::List);
  }
  return int32_t(ComponentDistinguishableKind::Object);
}

int32_t wasm::ComponentThrowNoUnionCase(Instance* instance) {
  MOZ_ASSERT(SASigComponentThrowNoUnionCase.failureMode ==
             FailureMode::FailOnNegI32);
  JS_ReportErrorNumberUTF8(instance->cx(), GetErrorMessage, nullptr,
                           JSMSG_WASM_COMPONENT_NO_UNION_CASE);
  return -1;
}

//////////////////////////////////////////////////////////////////////////////
//
// Scalar lists.

static JSObject* NewTypedArray(JSContext* cx, Scalar::Type type,
                               size_t length) {
  switch (type) {
#  define NEW_ARRAY(ExternalType, NativeType, Name) \
    case Scalar::Name:                              \
      return JS_New##Name##Array(cx, length);
    JS_FOR_EACH_TYPED_ARRAY(NEW_ARRAY)
#  undef NEW_ARRAY
    default:
      MOZ_CRASH("not a typed array type");
  }
}

void* wasm::ComponentScalarListToJSTypedArray(Instance* instance, int32_t ptr,
                                              int32_t length,
                                              int32_t scalarType) {
  MOZ_ASSERT(SASigComponentScalarListToJSTypedArray.failureMode ==
             FailureMode::FailOnInvalidRef);
  JSContext* cx = instance->cx();

  Scalar::Type type = (Scalar::Type)scalarType;
  uint32_t elemSize = Scalar::byteSize(type);

  // Wasm memory is not moved by GC, so `src` can stay live across allocation
  // below.
  const uint8_t* src = GetListRange(instance, uint32_t(ptr), uint32_t(length),
                                    elemSize, elemSize);
  if (!src) {
    return AnyRef::invalid().forCompiledCode();
  }

  JSObject* obj = NewTypedArray(cx, type, uint32_t(length));
  if (!obj) {
    return AnyRef::invalid().forCompiledCode();
  }

  // Copy into the new typed array.
  TypedArrayObject& array = obj->as<TypedArrayObject>();
  void* dst = array.dataPointerUnshared();
  memcpy(dst, src, size_t(uint32_t(length)) * elemSize);

  RootedValue value(cx, ObjectValue(array));
  return AnyRef::fromJSValueOrInvalid(cx, value).forCompiledCode();
}

// Gets a value as a typed array of the given type, or null.
static TypedArrayObject* AsTypedArray(const Value& value,
                                      Scalar::Type scalarType) {
  if (!value.isObject() || !value.toObject().is<TypedArrayObject>()) {
    return nullptr;
  }
  TypedArrayObject& array = value.toObject().as<TypedArrayObject>();
  return array.type() == scalarType ? &array : nullptr;
}

int32_t wasm::ComponentIsJSTypedArray(Instance* instance, void* valueRef,
                                      int32_t scalarType) {
  MOZ_ASSERT(SASigComponentIsJSTypedArray.failureMode ==
             FailureMode::Infallible);
  return !!AsTypedArray(AnyRef::fromCompiledCode(valueRef).toJSValue(),
                        (Scalar::Type)scalarType);
}

// Gets the length of a typed array, or throws if its buffer is detached, it is
// out of bounds, or its elements wouldn't fit in a 32-bit memory.
static bool GetScalarArrayLength(JSContext* cx, TypedArrayObject* array,
                                 uint32_t* length) {
  mozilla::Maybe<size_t> maybeLength = array->length();
  if (!maybeLength) {
    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                              JSMSG_TYPED_ARRAY_DETACHED);
    return false;
  }
  if (*maybeLength > INT32_MAX ||
      uint64_t(*maybeLength) * array->bytesPerElement() > UINT32_MAX) {
    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                              JSMSG_WASM_COMPONENT_LIST_TOO_LONG);
    return false;
  }
  *length = *maybeLength;
  return true;
}

int32_t wasm::ComponentJSTypedArrayLength(Instance* instance, void* valueRef,
                                          int32_t scalarType) {
  MOZ_ASSERT(SASigComponentJSTypedArrayLength.failureMode ==
             FailureMode::FailOnNegI32);
  uint32_t length;
  if (!GetScalarArrayLength(
          instance->cx(),
          AsTypedArray(AnyRef::fromCompiledCode(valueRef).toJSValue(),
                       (Scalar::Type)scalarType),
          &length)) {
    return -1;
  }
  return int32_t(length);
}

int32_t wasm::ComponentCopyJSTypedArrayToMemory(Instance* instance,
                                                void* valueRef, int32_t ptr,
                                                int32_t length) {
  MOZ_ASSERT(SASigComponentCopyJSTypedArrayToMemory.failureMode ==
             FailureMode::FailOnNegI32);
  JSContext* cx = instance->cx();
  Rooted<TypedArrayObject*> array(
      cx,
      &AnyRef::fromCompiledCode(valueRef).toJSObject().as<TypedArrayObject>());

  // realloc can run JS that changes the array after its length was read.
  uint32_t currentLength;
  if (!GetScalarArrayLength(cx, array, &currentLength)) {
    return -1;
  }
  if (currentLength != uint32_t(length)) {
    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                              JSMSG_WASM_COMPONENT_BAD_LENGTH);
    return -1;
  }
  size_t elemSize = array->bytesPerElement();
  uint64_t byteLength = uint64_t(uint32_t(length)) * elemSize;
  if (!CheckAlignment(instance, uint32_t(ptr), elemSize)) {
    return -1;
  }
  uint8_t* dst = GetMemoryRange(instance, uint32_t(ptr), byteLength);
  if (!dst) {
    return -1;
  }
  // The array could be a view of the memory itself, or of a shared buffer.
  jit::AtomicOperations::memmoveSafeWhenRacy(
      SharedMem<void*>::unshared(dst), array->dataPointerEither(), byteLength);
  return 0;
}

//////////////////////////////////////////////////////////////////////////////
//
// Strings.

void* wasm::ComponentJSValueToJSString(Instance* instance, void* valueRef) {
  MOZ_ASSERT(SASigComponentJSValueToJSString.failureMode ==
             FailureMode::FailOnInvalidRef);
  JSContext* cx = instance->cx();
  RootedValue value(cx, AnyRef::fromCompiledCode(valueRef).toJSValue());
  JSString* str = ToString(cx, value);
  if (!str) {
    return AnyRef::invalid().forCompiledCode();
  }
  RootedValue strValue(cx, StringValue(str));
  return AnyRef::fromJSValueOrInvalid(cx, strValue).forCompiledCode();
}

int32_t wasm::ComponentJSStringLength(Instance* instance, void* strRef) {
  MOZ_ASSERT(SASigComponentJSStringLength.failureMode ==
             FailureMode::Infallible);
  return int32_t(
      AnyRef::fromCompiledCode(strRef).toJSValue().toString()->length());
}

static JSLinearString* LinearStringFromRef(JSContext* cx, void* strRef) {
  return AnyRef::fromCompiledCode(strRef).toJSValue().toString()->ensureLinear(
      cx);
}

// Stores the code units of `str` as bytes at `dst` until the first that is
// greater than `maxChar`, and returns how many were stored.
static int32_t StoreWhileWithinMaxChar(JSLinearString* str, uint8_t* dst,
                                       char16_t maxChar) {
  JS::AutoCheckCannotGC nogc;
  size_t i = 0;
  for (; i < str->length(); i++) {
    char16_t c = str->latin1OrTwoByteChar(i);
    if (c > maxChar) {
      break;
    }
    dst[i] = uint8_t(c);
  }
  return int32_t(i);
}

// Stores the code units of `str` from `start` on as UTF-16 at `dst`, which
// holds the whole string, replacing lone surrogates with U+FFFD as for a
// USVString.
static void StoreUTF16Chars(JSLinearString* str, uint8_t* dst, size_t start) {
  JS::AutoCheckCannotGC nogc;
  size_t length = str->length();
  for (size_t i = start; i < length; i++) {
    char16_t c = str->latin1OrTwoByteChar(i);
    if (unicode::IsLeadSurrogate(c) && i + 1 < length &&
        unicode::IsTrailSurrogate(str->latin1OrTwoByteChar(i + 1))) {
      mozilla::LittleEndian::writeUint16(dst + 2 * i, c);
      i++;
      c = str->latin1OrTwoByteChar(i);
    } else if (unicode::IsSurrogate(c)) {
      c = unicode::REPLACEMENT_CHARACTER;
    }
    mozilla::LittleEndian::writeUint16(dst + 2 * i, c);
  }
}

int32_t wasm::ComponentStoreStringWhileASCII(Instance* instance, void* strRef,
                                             int32_t ptr, int32_t length) {
  MOZ_ASSERT(SASigComponentStoreStringWhileASCII.failureMode ==
             FailureMode::FailOnNegI32);
  JSContext* cx = instance->cx();
  Rooted<JSLinearString*> str(cx, LinearStringFromRef(cx, strRef));
  if (!str) {
    return -1;
  }
  uint8_t* dst = GetMemoryRange(instance, uint32_t(ptr), uint32_t(length));
  if (!dst) {
    return -1;
  }
  return StoreWhileWithinMaxChar(str, dst, 0x7f);
}

int32_t wasm::ComponentStoreStringUTF8(Instance* instance, void* strRef,
                                       int32_t ptr, int32_t length) {
  MOZ_ASSERT(SASigComponentStoreStringUTF8.failureMode ==
             FailureMode::FailOnInstanceFlag);
  JSContext* cx = instance->cx();
  Rooted<JSLinearString*> str(cx, LinearStringFromRef(cx, strRef));
  if (!str) {
    return instance->failBuiltin<int32_t>();
  }
  uint8_t* dst = GetMemoryRange(instance, uint32_t(ptr), uint32_t(length));
  if (!dst) {
    return instance->failBuiltin<int32_t>();
  }

  // This replaces lone surrogates with U+FFFD, as for a WebIDL USVString.
  size_t written = JS::DeflateStringToUTF8Buffer(
      str, mozilla::Span(reinterpret_cast<char*>(dst), uint32_t(length)));
  MOZ_ASSERT(written == JS::GetDeflatedUTF8StringLength(str));
  return int32_t(written);
}

int32_t wasm::ComponentStoreStringUTF16(Instance* instance, void* strRef,
                                        int32_t ptr, int32_t length) {
  MOZ_ASSERT(SASigComponentStoreStringUTF16.failureMode ==
             FailureMode::FailOnNegI32);
  JSContext* cx = instance->cx();
  Rooted<JSLinearString*> str(cx, LinearStringFromRef(cx, strRef));
  if (!str || !CheckAlignment(instance, uint32_t(ptr), 2)) {
    return -1;
  }
  uint8_t* dst =
      GetMemoryRange(instance, uint32_t(ptr), 2 * uint64_t(uint32_t(length)));
  if (!dst) {
    return -1;
  }
  StoreUTF16Chars(str, dst, 0);
  return 0;
}

int32_t wasm::ComponentStoreStringWhileLatin1(Instance* instance, void* strRef,
                                              int32_t ptr, int32_t length) {
  MOZ_ASSERT(SASigComponentStoreStringWhileLatin1.failureMode ==
             FailureMode::FailOnNegI32);
  // The allocation is for latin1+utf16, which is aligned for UTF-16 even if
  // the string turns out to be Latin-1.
  JSContext* cx = instance->cx();
  Rooted<JSLinearString*> str(cx, LinearStringFromRef(cx, strRef));
  if (!str || !CheckAlignment(instance, uint32_t(ptr), 2)) {
    return -1;
  }
  uint8_t* dst = GetMemoryRange(instance, uint32_t(ptr), uint32_t(length));
  if (!dst) {
    return -1;
  }
  return StoreWhileWithinMaxChar(str, dst, JSString::MAX_LATIN1_CHAR);
}

int32_t wasm::ComponentStoreStringInflateLatin1ToUTF16(Instance* instance,
                                                       void* strRef,
                                                       int32_t ptr,
                                                       int32_t latin1Length) {
  MOZ_ASSERT(SASigComponentStoreStringInflateLatin1ToUTF16.failureMode ==
             FailureMode::FailOnNegI32);
  JSContext* cx = instance->cx();
  Rooted<JSLinearString*> str(cx, LinearStringFromRef(cx, strRef));
  if (!str || !CheckAlignment(instance, uint32_t(ptr), 2)) {
    return -1;
  }
  size_t length = str->length();
  uint8_t* dst = GetMemoryRange(instance, uint32_t(ptr), 2 * uint64_t(length));
  if (!dst) {
    return -1;
  }

  // Inflate the Latin-1 prefix, which realloc moved to `ptr`, in place.
  for (int32_t i = latin1Length - 1; i >= 0; i--) {
    dst[2 * i] = dst[i];
    dst[2 * i + 1] = 0;
  }

  // Then store the rest as UTF-16.
  StoreUTF16Chars(str, dst, latin1Length);
  return 0;
}

// The canonical ABI's load_string_from_range, converted to a JS string.
void* wasm::ComponentStringToJSString(Instance* instance, int32_t ptr,
                                      int32_t taggedLength, int32_t encoding) {
  MOZ_ASSERT(SASigComponentStringToJSString.failureMode ==
             FailureMode::FailOnInvalidRef);
  JSContext* cx = instance->cx();

  uint32_t length = uint32_t(taggedLength);
  bool isLatin1 = false;
  uint32_t alignment = 2;
  switch (ComponentStringEncoding(encoding)) {
    case ComponentStringEncoding::UTF8:
      alignment = 1;
      break;
    case ComponentStringEncoding::UTF16:
      break;
    case ComponentStringEncoding::Latin1PlusUTF16: {
      isLatin1 = !(length & UTF16Tag);
      length &= ~UTF16Tag;
      break;
    }
  }
  bool isUTF8 =
      ComponentStringEncoding(encoding) == ComponentStringEncoding::UTF8;
  uint64_t byteLength = isUTF8 || isLatin1 ? length : 2 * uint64_t(length);

  constexpr uint64_t MaxStringByteLength = (1 << 28) - 1;
  if (byteLength > MaxStringByteLength) {
    ReportTrapError(cx, JSMSG_WASM_COMPONENT_STRING_TOO_LONG);
    return AnyRef::invalid().forCompiledCode();
  }
  if (!CheckAlignment(instance, uint32_t(ptr), alignment)) {
    return AnyRef::invalid().forCompiledCode();
  }
  const uint8_t* src = GetMemoryRange(instance, uint32_t(ptr), byteLength);
  if (!src) {
    return AnyRef::invalid().forCompiledCode();
  }

  // Memory is not moved by GC, so it's safe to read while allocating.
  Rooted<JSLinearString*> str(cx, nullptr);
  if (isUTF8) {
    auto chars = mozilla::Span(reinterpret_cast<const char*>(src), length);
    if (!mozilla::IsUtf8(chars)) {
      ReportTrapError(cx, JSMSG_WASM_COMPONENT_BAD_STRING);
      return AnyRef::invalid().forCompiledCode();
    }
    str = NewStringCopyUTF8N(cx, JS::UTF8Chars(chars.data(), length));
  } else if (isLatin1) {
    str = NewStringCopyN<CanGC>(cx, reinterpret_cast<const Latin1Char*>(src),
                                length);
  } else {
    Vector<char16_t, 32> chars(cx);
    if (!chars.resize(length)) {
      return AnyRef::invalid().forCompiledCode();
    }
    for (uint32_t i = 0; i < length; i++) {
      chars[i] = mozilla::LittleEndian::readUint16(src + 2 * i);
    }
    for (uint32_t i = 0; i < length; i++) {
      if (unicode::IsLeadSurrogate(chars[i]) && i + 1 < length &&
          unicode::IsTrailSurrogate(chars[i + 1])) {
        i++;
      } else if (unicode::IsSurrogate(chars[i])) {
        ReportTrapError(cx, JSMSG_WASM_COMPONENT_BAD_STRING);
        return AnyRef::invalid().forCompiledCode();
      }
    }
    str = NewStringCopyN<CanGC>(cx, chars.begin(), length);
  }
  if (!str) {
    return AnyRef::invalid().forCompiledCode();
  }
  RootedValue value(cx, StringValue(str));
  return AnyRef::fromJSValueOrInvalid(cx, value).forCompiledCode();
}

//////////////////////////////////////////////////////////////////////////////
//
// Resources.

static ComponentInstance& InstanceFromSelfRef(void* selfRef) {
  return AnyRef::fromCompiledCode(selfRef)
      .toJSObject()
      .as<WasmComponentInstanceObject>()
      .instance();
}

// Gets the handle at `index`, trapping unless it has the resource type `rt`.
static ComponentResourceHandle* GetResourceHandle(JSContext* cx,
                                                  ComponentInstance& instance,
                                                  int32_t index,
                                                  RuntimeResourceTypeIndex rt) {
  ComponentResourceHandle* handle = instance.handles().get(uint32_t(index));
  if (!handle) {
    ReportTrapError(cx, JSMSG_WASM_COMPONENT_BAD_HANDLE);
    return nullptr;
  }
  if (*handle->rt != rt) {
    ReportTrapError(cx, JSMSG_WASM_COMPONENT_WRONG_RESOURCE_TYPE);
    return nullptr;
  }
  return handle;
}

// Adds a handle to the instance's table, returning its index, or NullHandle
// after reporting an error.
static uint32_t AddResourceHandle(JSContext* cx, ComponentInstance& instance,
                                  ComponentResourceHandle&& values) {
  uint32_t index;
  if (!instance.handles().add(std::move(values), &index)) {
    ReportOutOfMemory(cx);
    return ComponentHandleTable::NullHandle;
  }

  if (index == ComponentHandleTable::NullHandle) {
    ReportTrapError(cx, JSMSG_WASM_COMPONENT_TABLE_FULL);
  }
  return index;
}

int32_t wasm::ComponentResourceNew(Instance* instance, void* selfRef,
                                   int32_t rep, int32_t rtIndex) {
  MOZ_ASSERT(SASigComponentResourceNew.failureMode ==
             FailureMode::FailOnNegI32);
  ComponentResourceHandle value;
  value.rt.emplace(uint32_t(rtIndex));
  value.own = true;
  value.rep = rep;
  uint32_t index = AddResourceHandle(
      instance->cx(), InstanceFromSelfRef(selfRef), std::move(value));
  return index ? int32_t(index) : -1;
}

int32_t wasm::ComponentResourceRep(Instance* instance, void* selfRef,
                                   int32_t handle, int32_t rtIndex) {
  MOZ_ASSERT(SASigComponentResourceRep.failureMode ==
             FailureMode::FailOnInstanceFlag);
  ComponentResourceHandle* value =
      GetResourceHandle(instance->cx(), InstanceFromSelfRef(selfRef), handle,
                        RuntimeResourceTypeIndex(uint32_t(rtIndex)));
  if (!value) {
    return instance->failBuiltin<int32_t>();
  }
  return value->rep;
}

int32_t wasm::ComponentResourceCast(Instance* instance, void* selfRef,
                                    int32_t handleIndex, int32_t fromRtIndex,
                                    int32_t toRtIndex) {
  MOZ_ASSERT(SASigComponentResourceCast.failureMode ==
             FailureMode::FailOnNegI32);
  JSContext* cx = instance->cx();
  ComponentInstance& componentInstance = InstanceFromSelfRef(selfRef);
  RuntimeResourceTypeIndex from{uint32_t(fromRtIndex)};
  RuntimeResourceTypeIndex to{uint32_t(toRtIndex)};

  // Borrow the `from` handle.
  ComponentResourceHandle* handle =
      GetResourceHandle(cx, componentInstance, handleIndex, from);
  if (!handle) {
    return -1;
  }
  RootedValue value(cx, handle->hostValue);

  // Check if `from` is a `to`.
  bool isResource;
  if (!componentInstance.isHostResource(cx, to, value, &isResource)) {
    // If this is an uncatchable termination or a trap, then propagate it.
    if (!cx->isExceptionPending() || IsPendingTrap(cx)) {
      return -1;
    }

    // Otherwise convert the normal exception to a failure. This matches what
    // a normal lowered function would do:
    //  1. For infallible casts this will turn into a trap.
    //  2. For fallible casts, this will turn into an `error`.
    cx->clearPendingException();
    return 0;
  }

  // If it is not, then fail.
  if (!isResource) {
    return 0;
  }

  // Otherwise, add an own handle for the same JS value.
  ComponentResourceHandle cast;
  cast.rt.emplace(to);
  cast.own = true;
  cast.hostValue = value;
  uint32_t index = AddResourceHandle(cx, componentInstance, std::move(cast));
  if (index == ComponentHandleTable::NullHandle) {
    return -1;
  }
  return int32_t(index);
}

int64_t wasm::ComponentResourceDrop(Instance* instance, void* selfRef,
                                    int32_t index, int32_t rtIndex) {
  MOZ_ASSERT(SASigComponentResourceDrop.failureMode ==
             FailureMode::FailOnInstanceFlag);
  ComponentInstance& componentInstance = InstanceFromSelfRef(selfRef);
  RuntimeResourceTypeIndex rt{uint32_t(rtIndex)};
  ComponentResourceHandle* handle =
      GetResourceHandle(instance->cx(), componentInstance, index, rt);
  if (!handle) {
    return instance->failBuiltin<int64_t>();
  }

  // If this handle was lent out, it must not be dropped.
  if (handle->numLends != 0) {
    ReportTrapError(instance->cx(), JSMSG_WASM_COMPONENT_HANDLE_LENT);
    return instance->failBuiltin<int64_t>();
  }

  // Only the resource types defined by the component have destructors. We
  // return a 64-bit integer so that -1 can signify that no dtor must run.
  bool isGuestResource = !componentInstance.hostResourceCtor(rt);
  int64_t result = isGuestResource ? int64_t(uint32_t(handle->rep)) : -1;

  // If this was a borrow, decrease the numBorrows on the call scope.
  if (!handle->own) {
    MOZ_ASSERT(handle->borrowScope < componentInstance.callScopeDepth());
    componentInstance.callScope(handle->borrowScope).numBorrows--;
  }

  // Remove the handle entry.
  componentInstance.handles().remove(uint32_t(index));
  return result;
}

// Adds a handle for a JS value that is a host resource type. Returns its
// index, or -1 on failure.
static int32_t AddHostResourceHandle(JSContext* cx, ComponentInstance& instance,
                                     RuntimeResourceTypeIndex rt,
                                     HandleValue value, bool borrow) {
  ComponentResourceHandle handle;
  handle.rt.emplace(rt);
  handle.own = !borrow;
  handle.hostValue = value;
  if (borrow) {
    // Increment the number of borrows this call received.
    instance.currentCallScope().numBorrows++;
    // Track the call scope this handle belongs to. When dropped, it will
    // decrease numBorrows.
    MOZ_ASSERT(instance.callScopeDepth() > 0);
    handle.borrowScope = instance.callScopeDepth() - 1;
  }

  // Add the handle to the table, return if that fails.
  uint32_t index = AddResourceHandle(cx, instance, std::move(handle));
  if (!index) {
    return -1;
  }

  // TODO(wasm-cm): re-evaluate whether lift call entered guest is worthwhile.
  instance.setLiftCallEnteredGuest(true);
  return int32_t(index);
}

int32_t wasm::ComponentJSValueToHostResource(Instance* instance, void* selfRef,
                                             void* valueRef, int32_t rtIndex,
                                             int32_t borrow) {
  MOZ_ASSERT(SASigComponentJSValueToHostResource.failureMode ==
             FailureMode::FailOnNegI32);
  JSContext* cx = instance->cx();
  RootedValue value(cx, AnyRef::fromCompiledCode(valueRef).toJSValue());
  ComponentInstance& componentInstance = InstanceFromSelfRef(selfRef);
  RuntimeResourceTypeIndex rt{uint32_t(rtIndex)};

  // Check that this is an instance of the host resource type.
  bool isResource;
  if (!componentInstance.isHostResource(cx, rt, value, &isResource)) {
    return -1;
  }
  if (!isResource) {
    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                              JSMSG_WASM_COMPONENT_BAD_RESOURCE);
    return -1;
  }
  return AddHostResourceHandle(cx, componentInstance, rt, value, borrow);
}

int32_t wasm::ComponentCheckedJSValueToHostResource(Instance* instance,
                                                    void* selfRef,
                                                    void* valueRef,
                                                    int32_t rtIndex,
                                                    int32_t borrow) {
  MOZ_ASSERT(SASigComponentCheckedJSValueToHostResource.failureMode ==
             FailureMode::FailOnNegI32);
  JSContext* cx = instance->cx();
  RootedValue value(cx, AnyRef::fromCompiledCode(valueRef).toJSValue());
  return AddHostResourceHandle(cx, InstanceFromSelfRef(selfRef),
                               RuntimeResourceTypeIndex{uint32_t(rtIndex)},
                               value, borrow);
}

int32_t wasm::ComponentJSValueIsResource(Instance* instance, void* selfRef,
                                         void* valueRef, int32_t rtIndex) {
  MOZ_ASSERT(SASigComponentJSValueIsResource.failureMode ==
             FailureMode::FailOnNegI32);
  JSContext* cx = instance->cx();
  RootedValue value(cx, AnyRef::fromCompiledCode(valueRef).toJSValue());
  ComponentInstance& componentInstance = InstanceFromSelfRef(selfRef);
  RuntimeResourceTypeIndex rt{uint32_t(rtIndex)};

  // Check a guest resource class.
  if (!componentInstance.hostResourceCtor(rt)) {
    return componentInstance.isGuestResource(rt, value);
  }

  // Check a host resource type.
  bool isResource;
  if (!componentInstance.isHostResource(cx, rt, value, &isResource)) {
    return -1;
  }
  return isResource;
}

int32_t wasm::ComponentJSValueToGuestResource(Instance* instance, void* selfRef,
                                              void* valueRef, int32_t rtIndex,
                                              int32_t borrow) {
  MOZ_ASSERT(SASigComponentJSValueToGuestResource.failureMode ==
             FailureMode::FailOnInstanceFlag);
  JSContext* cx = instance->cx();
  RootedValue value(cx, AnyRef::fromCompiledCode(valueRef).toJSValue());
  ComponentInstance& componentInstance = InstanceFromSelfRef(selfRef);
  RuntimeResourceTypeIndex rt{uint32_t(rtIndex)};

  // Check that this is an instance of the guest resource class.
  if (!componentInstance.isGuestResource(rt, value)) {
    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                              JSMSG_WASM_COMPONENT_BAD_RESOURCE);
    return instance->failBuiltin<int32_t>();
  }
  Rooted<WasmComponentResourceObject*> resource(
      cx, &value.toObject().as<WasmComponentResourceObject>());

  // Check if the object has been detached.
  if (!resource->hasRep()) {
    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                              JSMSG_WASM_COMPONENT_RESOURCE_DETACHED);
    return instance->failBuiltin<int32_t>();
  }

  // Borrows return the rep, and mark the object as lent out for the duration
  // of the call.
  if (borrow) {
    MOZ_ASSERT(componentInstance.callScopeDepth() > 0);
    if (!componentInstance.currentCallScope().lentObjects.append(resource)) {
      ReportOutOfMemory(cx);
      return instance->failBuiltin<int32_t>();
    }
    resource->setLendCount(resource->lendCount() + 1);
    return resource->rep();
  }
  // Otherwise this is an own and we're transferring the rep into the handle
  // table.

  // Check if the resource has been lent out and can't be transferred.
  if (resource->lendCount() != 0) {
    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                              JSMSG_WASM_COMPONENT_RESOURCE_LENT);
    return instance->failBuiltin<int32_t>();
  }

  // Transfer the rep from the object to a new handle.
  ComponentResourceHandle handle;
  handle.rt.emplace(rt);
  handle.own = true;
  handle.rep = resource->rep();
  uint32_t index = AddResourceHandle(cx, componentInstance, std::move(handle));
  if (!index) {
    return instance->failBuiltin<int32_t>();
  }
  componentInstance.detachGuestResource(rt, resource);

  // TODO(wasm-cm): re-evaluate whether lift call entered guest is worthwhile.
  componentInstance.setLiftCallEnteredGuest(true);
  return int32_t(index);
}

// Gets the handle at `index` for transferring its ownership to JS, trapping if
// it's lent out or a borrow.
static ComponentResourceHandle* GetTransferableResourceHandle(
    JSContext* cx, ComponentInstance& instance, int32_t index,
    RuntimeResourceTypeIndex rt) {
  ComponentResourceHandle* handle = GetResourceHandle(cx, instance, index, rt);
  if (!handle) {
    return nullptr;
  }
  if (handle->numLends != 0) {
    ReportTrapError(cx, JSMSG_WASM_COMPONENT_HANDLE_LENT);
    return nullptr;
  }
  if (!handle->own) {
    ReportTrapError(cx, JSMSG_WASM_COMPONENT_NOT_OWNED);
    return nullptr;
  }
  return handle;
}

void* wasm::ComponentHostResourceToJSValue(Instance* instance, void* selfRef,
                                           int32_t handleIndex, int32_t rtIndex,
                                           int32_t borrow) {
  MOZ_ASSERT(SASigComponentHostResourceToJSValue.failureMode ==
             FailureMode::FailOnInvalidRef);
  JSContext* cx = instance->cx();
  ComponentInstance& componentInstance = InstanceFromSelfRef(selfRef);
  RuntimeResourceTypeIndex rt{uint32_t(rtIndex)};

  // Handle lending a handle to JS.
  if (borrow) {
    ComponentResourceHandle* handle =
        GetResourceHandle(cx, componentInstance, handleIndex, rt);
    if (!handle) {
      return AnyRef::invalid().forCompiledCode();
    }

    MOZ_ASSERT(componentInstance.callScopeDepth() > 0);
    ComponentCallScope& scope = componentInstance.currentCallScope();

    // We are lending this handle to JS. We keep our handle table entry and
    // mark it as lent so that it may not be dropped. We add this handle to a
    // list of lent handles so that when the call is over we can decrement
    // numLends. See ComponentInstance::popCallScope.
    if (!scope.lentHandles.append(uint32_t(handleIndex))) {
      ReportOutOfMemory(cx);
      return AnyRef::invalid().forCompiledCode();
    }
    handle->numLends++;

    RootedValue value(cx, handle->hostValue);
    return AnyRef::fromJSValueOrInvalid(cx, value).forCompiledCode();
  }

  // Otherwise we're transferring ownership to JS. Remove our handle and return
  // the handle's JS value.
  ComponentResourceHandle* handle =
      GetTransferableResourceHandle(cx, componentInstance, handleIndex, rt);
  if (!handle) {
    return AnyRef::invalid().forCompiledCode();
  }
  RootedValue value(cx, handle->hostValue);
  componentInstance.handles().remove(uint32_t(handleIndex));
  return AnyRef::fromJSValueOrInvalid(cx, value).forCompiledCode();
}

void* wasm::ComponentGuestResourceToJSValue(Instance* instance, void* selfRef,
                                            int32_t handleIndex,
                                            int32_t rtIndex) {
  MOZ_ASSERT(SASigComponentGuestResourceToJSValue.failureMode ==
             FailureMode::FailOnInvalidRef);
  JSContext* cx = instance->cx();
  ComponentInstance& componentInstance = InstanceFromSelfRef(selfRef);
  RuntimeResourceTypeIndex rt{uint32_t(rtIndex)};

  ComponentResourceHandle* handle =
      GetTransferableResourceHandle(cx, componentInstance, handleIndex, rt);
  if (!handle) {
    return AnyRef::invalid().forCompiledCode();
  }

  // Transfer the rep from the handle to a guest resource object.
  int32_t rep = handle->rep;
  componentInstance.handles().remove(uint32_t(handleIndex));
  JSObject* resource = componentInstance.createGuestResource(cx, rt, rep);
  if (!resource) {
    return AnyRef::invalid().forCompiledCode();
  }
  return AnyRef::fromJSObject(*resource).forCompiledCode();
}

int32_t wasm::ComponentPushCallScope(Instance* instance, void* selfRef) {
  MOZ_ASSERT(SASigComponentPushCallScope.failureMode ==
             FailureMode::FailOnNegI32);
  if (!InstanceFromSelfRef(selfRef).pushCallScope()) {
    ReportOutOfMemory(instance->cx());
    return -1;
  }
  return 0;
}

void wasm::ComponentPopCallScope(Instance* instance, void* selfRef) {
  MOZ_ASSERT(SASigComponentPopCallScope.failureMode == FailureMode::Infallible);
  InstanceFromSelfRef(selfRef).popCallScope();
}

int32_t wasm::ComponentCheckBorrowsDropped(Instance* instance, void* selfRef) {
  MOZ_ASSERT(SASigComponentCheckBorrowsDropped.failureMode ==
             FailureMode::FailOnNegI32);
  ComponentInstance& componentInstance = InstanceFromSelfRef(selfRef);
  MOZ_ASSERT(componentInstance.callScopeDepth() > 0);

  if (componentInstance.currentCallScope().numBorrows != 0) {
    ReportTrapError(instance->cx(), JSMSG_WASM_COMPONENT_BORROWS_NOT_DROPPED);
    return -1;
  }
  return 0;
}

//////////////////////////////////////////////////////////////////////////////
//
// Traps and exceptions.

bool wasm::IsPendingTrap(JSContext* cx) {
  RootedValue exn(cx);
  if (!cx->isExceptionPending() || !cx->getPendingException(&exn)) {
    return false;
  }
  return exn.isObject() && exn.toObject().is<ErrorObject>() &&
         exn.toObject().as<ErrorObject>().fromWasmTrap();
}

int32_t wasm::ComponentTrap(Instance* instance, int32_t reason) {
  MOZ_ASSERT(SASigComponentTrap.failureMode == FailureMode::FailOnNegI32);
  switch (AdapterTrap(reason)) {
    case AdapterTrap::UncaughtException:
      ReportTrapError(instance->cx(), JSMSG_WASM_COMPONENT_UNCAUGHT_EXCEPTION);
      break;
    case AdapterTrap::ImportException:
      ReportTrapError(instance->cx(), JSMSG_WASM_COMPONENT_IMPORT_EXCEPTION);
      break;
    case AdapterTrap::BadDiscriminant:
      ReportTrapError(instance->cx(), JSMSG_WASM_COMPONENT_BAD_DISCRIMINANT);
      break;
    case AdapterTrap::MayNotLeave:
      ReportTrapError(instance->cx(), JSMSG_WASM_COMPONENT_MAY_NOT_LEAVE);
      break;
    case AdapterTrap::BadCast:
      ReportTrapError(instance->cx(), JSMSG_WASM_COMPONENT_BAD_CAST);
      break;
  }
  return -1;
}

int32_t wasm::ComponentThrowTypeError(Instance* instance, int32_t reason) {
  MOZ_ASSERT(SASigComponentThrowTypeError.failureMode ==
             FailureMode::FailOnNegI32);
  switch (AdapterTypeError(reason)) {
    case AdapterTypeError::ObjectRequired:
      JS_ReportErrorNumberASCII(instance->cx(), GetErrorMessage, nullptr,
                                JSMSG_OBJECT_REQUIRED, "value");
      break;
  }
  return -1;
}

int32_t wasm::ComponentThrowError(Instance* instance, void* dataRef) {
  MOZ_ASSERT(SASigComponentThrowError.failureMode == FailureMode::FailOnNegI32);
  JSContext* cx = instance->cx();
  RootedValue data(cx, AnyRef::fromCompiledCode(dataRef).toJSValue());

  // Manually call the constructor for ComponentError.
  // TODO(wasm-cm): There should be a better way to do this.
  JSObject* ctor =
      GlobalObject::getOrCreateConstructor(cx, JSProto_ComponentError);
  if (!ctor) {
    return -1;
  }
  RootedValue ctorValue(cx, ObjectValue(*ctor));
  ConstructArgs ctorArgs(cx);
  if (!ctorArgs.init(cx, 2)) {
    return -1;
  }
  ctorArgs[0].setString(cx->names().empty_);
  ctorArgs[1].set(data);
  RootedObject error(cx);
  if (!Construct(cx, ctorValue, ctorArgs, ctorValue, &error)) {
    return -1;
  }

  // Set the pending exception to the ComponentError.
  RootedValue errorValue(cx, ObjectValue(*error));
  JS_SetPendingException(cx, errorValue);
  return -1;
}

void* wasm::ComponentExceptionJSValue(Instance* instance, void* exnRef) {
  MOZ_ASSERT(SASigComponentExceptionJSValue.failureMode ==
             FailureMode::FailOnInvalidRef);
  JSContext* cx = instance->cx();
  RootedValue value(cx, AnyRef::fromCompiledCode(exnRef)
                            .toJSObject()
                            .as<WasmExceptionObject>()
                            .toJSValue());
  return AnyRef::fromJSValueOrInvalid(cx, value).forCompiledCode();
}

#endif  // ENABLE_WASM_COMPONENTS
