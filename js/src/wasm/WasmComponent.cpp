/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "wasm/WasmComponent.h"

#include "wasm/WasmBinary.h"
#include "wasm/WasmFeatures.h"
#include "wasm/WasmGenerator.h"
#include "wasm/WasmValidate.h"

#ifdef ENABLE_WASM_COMPONENTS

#  include <algorithm>

#  include "builtin/FinalizationRegistryObject.h"
#  include "builtin/ModuleObject.h"
#  include "js/CallAndConstruct.h"
#  include "js/friend/ErrorMessages.h"  // js::GetErrorMessage, JSMSG_*
#  include "js/Printf.h"                // JS_smprintf
#  include "js/PropertyAndElement.h"
#  include "threading/ExclusiveData.h"
#  include "util/Text.h"
#  include "vm/BoundFunctionObject.h"
#  include "vm/GlobalObject.h"
#  include "vm/Interpreter.h"
#  include "vm/JSFunction.h"
#  include "vm/MutexIDs.h"
#  include "vm/ObjectOperations.h"
#  include "wasm/WasmComponentAdapter.h"
#  include "wasm/WasmJS.h"

#  include "vm/JSAtomUtils-inl.h"
#  include "vm/JSObject-inl.h"
#  include "vm/Realm-inl.h"
#  include "wasm/WasmInstance-inl.h"

using namespace js;
using namespace js::wasm;

#  ifdef DEBUG
static bool NameIsProbablyValid(mozilla::Span<const char> name) {
  for (char c : name) {
    bool validChar = ('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') ||
                     ('0' <= c && c <= '9') || c == '-' || c == '.' ||
                     c == '[' || c == ']' || c == ':' || c == '/' || c == '@' ||
                     c == '+';
    if (!validChar) {
      return false;
    }
  }
  return true;
}
#  endif

bool wasm::CanonicalizeName(mozilla::Span<const char> name,
                            CacheableName* result) {
  MOZ_ASSERT(NameIsProbablyValid(name));

  // Canonicalizing names only shrinks them, so we can reserve space up front.
  UTF8Bytes buf;
  if (!buf.reserve(name.size())) {
    return false;
  }

  // Step 1: Lowercase + de-hyphenate the name.
  for (char c : name) {
    if ('A' <= c && c <= 'Z') {
      // Lowercase all letters
      buf.infallibleAppend(c + ('a' - 'A'));
    } else if (c == '-') {
      // Omit hyphens
    } else {
      buf.infallibleAppend(c);
    }
  }

  // Step 2: If the name is of the form [...]foo.foo, replace the entire name
  // with `foo`.
  intptr_t lastAttrEndIndex = -1;
  intptr_t dotIndex = -1;
  for (size_t i = 0; i < buf.length(); i++) {
    if (buf[i] == ']') {
      lastAttrEndIndex = i;
    }
    if (buf[i] == '.') {
      dotIndex = i;
    }
  }
  if (dotIndex >= 0) {
    MOZ_ASSERT(lastAttrEndIndex < dotIndex);
    mozilla::Span<char> beforeDot(buf.begin() + lastAttrEndIndex + 1,
                                  buf.begin() + dotIndex);
    mozilla::Span<char> afterDot(buf.begin() + dotIndex + 1, buf.end());
    if (beforeDot == afterDot) {
      memmove(buf.begin(), beforeDot.Elements(), beforeDot.LengthBytes());
      buf.shrinkTo(beforeDot.LengthBytes());
      *result = CacheableName(std::move(buf));
      return true;
    }
  }

  // Step 3: Strip all annotations from the name besides [constructor] and
  // [set]. This is always a trim from the beginning since [constructor] must
  // appear solo and [set] must appear second.
  if (buf[0] == '[') {
    intptr_t newStartIndex = 0;
    if (buf[1] == 'm') {
      newStartIndex = strlen("[method]");
    } else if (buf[1] == 's' && buf[2] == 't') {
      newStartIndex = strlen("[static]");
    }
    if (buf[newStartIndex] == '[' && buf[newStartIndex + 1] == 'g') {
      newStartIndex += strlen("[get]");
    }
    buf.erase(buf.begin(), &buf[newStartIndex]);
  }

  *result = CacheableName(std::move(buf));
  return true;
}

bool ComponentName::getterForSetter(CacheableName* out) const {
  MOZ_RELEASE_ASSERT(annotations.contains(ComponentNameAnnotation::Set));

  UTF8Bytes b;

  // Append other annotations
  if (annotations.contains(ComponentNameAnnotation::Constructor) &&
      !b.append("[constructor]", strlen("[constructor]"))) {
    return false;
  }
  if (annotations.contains(ComponentNameAnnotation::Method) &&
      !b.append("[method]", strlen("[method]"))) {
    return false;
  }
  if (annotations.contains(ComponentNameAnnotation::Static) &&
      !b.append("[static]", strlen("[static]"))) {
    return false;
  }

  // Append [get] instead of [set]
  if (!b.append("[get]", strlen("[get]"))) {
    return false;
  }

  // Append the rest of the name
  if (!b.append(name.utf8Bytes().data() + annotationsLength,
                name.utf8Bytes().size() - annotationsLength)) {
    return false;
  }

  return CacheableName::fromUTF8Bytes(b, out);
}

bool StronglyUniqueNameSet::add(mozilla::Span<const char> name,
                                bool* duplicate) {
  *duplicate = false;

  CacheableName canonicalized;
  if (!CanonicalizeName(name, &canonicalized)) {
    return false;
  }

  auto p = data_.lookupForAdd(canonicalized.utf8Bytes());
  if (p) {
    *duplicate = true;
    return true;
  }
  return data_.add(p, std::move(canonicalized));
}

static bool IsAsciiUpper(char c) { return 'A' <= c && c <= 'Z'; }
static char ToAsciiUpper(char c) { return 'a' <= c && c <= 'z' ? c - 32 : c; }
static char ToAsciiLower(char c) { return IsAsciiUpper(c) ? c + 32 : c; }

// Convert a single component label to a JS string using either the
// JS-API `PascalCase` or `CamelCase` algorithms.
JSAtom* wasm::ComponentLabelToJS(JSContext* cx, mozilla::Span<const char> label,
                                 ComponentJSCase jsCase) {
  MOZ_ASSERT(NameIsProbablyValid(label));

  if (jsCase == ComponentJSCase::Verbatim) {
    return AtomizeChars(cx, reinterpret_cast<const Latin1Char*>(label.data()),
                        label.size());
  }

  Vector<Latin1Char, 32> result(cx);
  if (!result.reserve(label.size())) {
    return nullptr;
  }

  // A label is a series of hyphen-separated fragments. Every fragment is
  // either all lowercase or an all-uppercase acronym. Numbers are allowed,
  // and an all-number fragment is technically ambiguous from the grammar but
  // cases identically no matter which way it's parsed.
  //
  // Lowercase(fragment) takes a fragment and lowercases every character.
  // Capitalize(fragment) takes a fragment and uppercases the first character.
  //
  // CamelCase(fragments) is Lowercase(fragments[0]) +
  // Capitalize(fragments[...]) PascalCase(fragments) is
  // Capitalize(fragments[...])
  bool firstFragment = true;
  bool fragmentStart = true;
  for (char c : label) {
    if (c == '-') {
      firstFragment = false;
      fragmentStart = true;
      continue;
    }
    if (firstFragment && jsCase == ComponentJSCase::Camel) {
      // The first fragment in CamelCase is fully lowercased.
      c = ToAsciiLower(c);
    } else if (fragmentStart) {
      // All other fragments are capitalized by uppercasing the first
      // character in the fragment.
      c = ToAsciiUpper(c);
    }
    fragmentStart = false;
    result.infallibleAppend(Latin1Char(c));
  }

  return AtomizeChars(cx, result.begin(), result.length());
}

// The JS-API's `LabelOf`. Extract the representative label from a name for use
// in import/exports.
//
// |------------------------------------------------------------------|
// | Kind        | Name                             | LabelOf         |
// |------------------------------------------------------------------|
// | Plain       | query-selector                   | query-selector  |
// | Property    | [get]inner-HTML                  | inner-HTML      |
// | Constructor | [constructor]element             | element         |
// | Member      | [method][set]element.inner-HTML  | inner-HTML      |
// |------------------------------------------------------------------|
static mozilla::Span<const char> ComponentLabelOf(const ComponentName& name) {
  mozilla::Span<const char> label = name.name.utf8Bytes();

  // Skip all the '[xyz]' attributes.
  while (label[0] == '[') {
    size_t end = 0;
    while (label[end] != ']') {
      end++;
    }
    label = label.From(end + 1);
  }

  // If this is a method or static, skip the 'resource.' to get to the member
  // name.
  if (name.annotations.contains(ComponentNameAnnotation::Method) ||
      name.annotations.contains(ComponentNameAnnotation::Static)) {
    size_t dot = 0;
    while (label[dot] != '.') {
      dot++;
    }
    label = label.From(dot + 1);
  }

  return label;
}

// The JS-API's `JSName`. Convert a component declaration name into a
// representative JS string depending on the required context.
JSAtom* wasm::ComponentJSName(JSContext* cx, const ComponentName& name,
                              bool isType) {
  // If there is an external-id, it overrides the name.
  if (name.externalID) {
    return name.externalID->toAtom(cx);
  }

  // Interface names are converted verbatim.
  if (name.isInterface) {
    return ComponentLabelToJS(cx, name.name.utf8Bytes(),
                              ComponentJSCase::Verbatim);
  }

  // Otherwise we convert the representative label of the name into either
  // pascal or camel case.
  return ComponentLabelToJS(
      cx, ComponentLabelOf(name),
      isType ? ComponentJSCase::Pascal : ComponentJSCase::Camel);
}

bool ComponentInlineExports::addExport(CacheableName&& name,
                                       ComponentSortIndex exported) {
  auto p = exports_.lookupForAdd(name.utf8Bytes());
  MOZ_RELEASE_ASSERT(!p, "duplicates should have been caught in validation");
  return exports_.add(p, std::move(name), exported);
}

bool ComponentExternDesc::compatible(const ComponentExternDesc& defined,
                                     const ComponentExternDesc& ascribed,
                                     bool isNewSubResource) {
  MOZ_ASSERT(ComponentSortValidForExternDesc(defined.sort()));
  MOZ_ASSERT(ComponentSortValidForExternDesc(ascribed.sort()));
  MOZ_RELEASE_ASSERT(defined.isValid() && ascribed.isValid());

  // Different sorts never match.
  if (defined.sort() != ascribed.sort()) {
    return false;
  }

  switch (defined.sort()) {
    case ComponentSort::Func:
      return defined.asFunc() == ascribed.asFunc();
    case ComponentSort::Type: {
      ComponentType definedType = defined.asType();
      ComponentType ascribedType = ascribed.asType();
      if (ascribedType.kind() == ComponentTypeKind::SubResource &&
          isNewSubResource) {
        return definedType.kind() == ComponentTypeKind::Resource ||
               definedType.kind() == ComponentTypeKind::SubResource;
      }
      return defined.asType() == ascribed.asType();
    }
    case ComponentSort::Component:
    case ComponentSort::Instance:
    case ComponentSort::CoreModule: {
      // TODO(wasm-cm)
      return false;
    } break;
    default:
      MOZ_CRASH("all valid sorts for externdesc should have been handled");
  }
}

bool ComponentType::record(ComponentRecordFieldVector&& fields,
                           ComponentType* type) {
  ComponentTypeDef* def =
      js_new<ComponentTypeDef>(ComponentTypeSchema(std::move(fields)));
  if (!def) {
    return false;
  }
  *type = ComponentType(ComponentTypeKind::Record, def);
  return true;
}

bool ComponentType::variant(ComponentVariantCaseVector&& cases,
                            ComponentType* type) {
  ComponentTypeDef* def =
      js_new<ComponentTypeDef>(ComponentTypeSchema(std::move(cases)));
  if (!def) {
    return false;
  }
  *type = ComponentType(ComponentTypeKind::Variant, def);
  return true;
}

bool ComponentType::union_(ComponentVariantCaseVector&& cases,
                           ComponentType* type) {
  // No cases without payloads allowed.
  MOZ_ASSERT(std::all_of(
      cases.begin(), cases.end(),
      [](const ComponentVariantCase& c) { return c.type.isSome(); }));

  ComponentTypeDef* def =
      js_new<ComponentTypeDef>(ComponentTypeSchema(std::move(cases)));
  if (!def) {
    return false;
  }
  *type = ComponentType(ComponentTypeKind::Union, def);
  return true;
}

bool ComponentType::list(ComponentType&& elemType, ComponentType* type) {
  ComponentTypeDef* def =
      js_new<ComponentTypeDef>(ComponentTypeSchema(std::move(elemType)));
  if (!def) {
    return false;
  }
  *type = ComponentType(ComponentTypeKind::List, def);
  return true;
}

bool ComponentType::tuple(ComponentTypeVector&& items, ComponentType* type) {
  ComponentTypeDef* def =
      js_new<ComponentTypeDef>(ComponentTypeSchema(std::move(items)));
  if (!def) {
    return false;
  }
  *type = ComponentType(ComponentTypeKind::Tuple, def);
  return true;
}

bool ComponentType::flags(CacheableNameVector&& labels, ComponentType* type) {
  ComponentTypeDef* def =
      js_new<ComponentTypeDef>(ComponentTypeSchema(std::move(labels)));
  if (!def) {
    return false;
  }
  *type = ComponentType(ComponentTypeKind::Flags, def);
  return true;
}

bool ComponentType::enum_(CacheableNameVector&& cases, ComponentType* type) {
  ComponentTypeDef* def =
      js_new<ComponentTypeDef>(ComponentTypeSchema(std::move(cases)));
  if (!def) {
    return false;
  }
  *type = ComponentType(ComponentTypeKind::Enum, def);
  return true;
}

bool ComponentType::option(ComponentType&& inner, ComponentType* type) {
  ComponentTypeDef* def =
      js_new<ComponentTypeDef>(ComponentTypeSchema(std::move(inner)));
  if (!def) {
    return false;
  }
  *type = ComponentType(ComponentTypeKind::Option, def);
  return true;
}

bool ComponentType::result(ComponentResultType&& inner, ComponentType* type) {
  ComponentTypeDef* def =
      js_new<ComponentTypeDef>(ComponentTypeSchema(std::move(inner)));
  if (!def) {
    return false;
  }
  *type = ComponentType(ComponentTypeKind::Result, def);
  return true;
}

bool ComponentType::own(ComponentType&& inner, ComponentType* type) {
  ComponentTypeDef* def =
      js_new<ComponentTypeDef>(ComponentTypeSchema(std::move(inner)));
  if (!def) {
    return false;
  }
  *type = ComponentType(ComponentTypeKind::Own, def);
  return true;
}

bool ComponentType::borrow(ComponentType&& inner, ComponentType* type) {
  ComponentTypeDef* def =
      js_new<ComponentTypeDef>(ComponentTypeSchema(std::move(inner)));
  if (!def) {
    return false;
  }
  *type = ComponentType(ComponentTypeKind::Borrow, def);
  return true;
}

bool ComponentType::func(ComponentFuncType&& inner, ComponentType* type) {
  ComponentTypeDef* def =
      js_new<ComponentTypeDef>(ComponentTypeSchema(std::move(inner)));
  if (!def) {
    return false;
  }
  *type = ComponentType(ComponentTypeKind::Func, def);
  return true;
}

bool ComponentType::containsBorrow() const {
  return kind_ == ComponentTypeKind::Borrow ||
         (typeDef_ && typeDef_->flags().containsBorrow);
}

// Whether `predicate` is true for any of the types that `schema` directly
// refers to.
template <typename Pred>
static bool AnyReferencedTypeMatches(const ComponentTypeSchema& schema,
                                     Pred predicate) {
  auto maybePred = [&](const mozilla::Maybe<ComponentType>& type) {
    return type && predicate(*type);
  };
  return schema.match(
      [](const mozilla::Nothing&) { return false; },
      [&](const ComponentType& type) { return predicate(type); },
      [&](const ComponentRecordFieldVector& fields) {
        return std::any_of(fields.begin(), fields.end(),
                           [&](const ComponentRecordField& field) {
                             return predicate(field.type);
                           });
      },
      [&](const ComponentVariantCaseVector& cases) {
        return std::any_of(
            cases.begin(), cases.end(),
            [&](const ComponentVariantCase& c) { return maybePred(c.type); });
      },
      [&](const ComponentTypeVector& types) {
        return std::any_of(types.begin(), types.end(), predicate);
      },
      [](const CacheableNameVector&) { return false; },
      [&](const ComponentResultType& result) {
        return maybePred(result.type) || maybePred(result.errorType);
      },
      [&](const ComponentFuncType& func) {
        return std::any_of(func.paramTypes.begin(), func.paramTypes.end(),
                           predicate) ||
               maybePred(func.resultType);
      },
      [](const ComponentResourceType&) { return false; },
      [&](const ComponentInstanceType& instance) {
        return std::any_of(instance.exports().begin(), instance.exports().end(),
                           [&](const ComponentInstanceTypeExport& exp) {
                             return predicate(exp.desc.componentType());
                           });
      });
}

ComponentTypeDefFlags::ComponentTypeDefFlags(
    const ComponentTypeSchema& schema) {
  containsBorrow = AnyReferencedTypeMatches(
      schema, [](const ComponentType& type) { return type.containsBorrow(); });
}

ComponentTypeDef::ComponentTypeDef(ComponentTypeSchema&& schema)
    : schema_(std::move(schema)), flags_(schema_) {}

bool ComponentType::resource(ComponentResourceType&& inner,
                             ComponentType* type) {
  ComponentTypeDef* def =
      js_new<ComponentTypeDef>(ComponentTypeSchema(std::move(inner)));
  if (!def) {
    return false;
  }
  *type = ComponentType(ComponentTypeKind::Resource, def);
  return true;
}

bool ComponentType::subResource(ComponentType* type) {
  // We still need a unique heap allocation so that two (sub resource) types
  // will not be equal.
  ComponentTypeDef* def =
      js_new<ComponentTypeDef>(ComponentTypeSchema(mozilla::Nothing()));
  if (!def) {
    return false;
  }
  *type = ComponentType(ComponentTypeKind::SubResource, def);
  return true;
}

bool ComponentType::instance(ComponentInstanceType&& inner,
                             ComponentType* type) {
  ComponentTypeDef* def =
      js_new<ComponentTypeDef>(ComponentTypeSchema(std::move(inner)));
  if (!def) {
    return false;
  }
  *type = ComponentType(ComponentTypeKind::Instance, def);
  return true;
}

bool ComponentInstanceType::addExport(ComponentName&& name,
                                      ComponentExternDesc&& desc) {
  return exports_.append(
      ComponentInstanceTypeExport{std::move(name), std::move(desc)});
}

mozilla::Maybe<const ComponentInstanceTypeExport&>
ComponentInstanceType::findExport(mozilla::Span<const char> name) const {
  // TODO(wasm-cm): Get rid of this linear lookup.
  for (const ComponentInstanceTypeExport& exp : exports_) {
    if (exp.name == name) {
      return mozilla::SomeRef(exp);
    }
  }
  return mozilla::Nothing();
}

const ComponentRecordFieldVector& ComponentType::asRecord() const {
  MOZ_RELEASE_ASSERT(kind() == ComponentTypeKind::Record);
  return typeDef_->schema().as<ComponentRecordFieldVector>();
}

bool ComponentType::recordFieldTypes(ComponentTypeVector* types) const {
  // TODO(wasm-cm): This is needed so that GetFieldLocs (which does flattening)
  // can be agnostic to 'tuples' vs 'records'. We should restructure either
  // flattening or our record type representation to avoid this copy.
  for (const ComponentRecordField& field : asRecord()) {
    if (!types->append(field.type)) {
      return false;
    }
  }
  return true;
}

const ComponentVariantCaseVector& ComponentType::asVariant() const {
  MOZ_RELEASE_ASSERT(kind() == ComponentTypeKind::Variant ||
                     kind() == ComponentTypeKind::Union);
  return typeDef_->schema().as<ComponentVariantCaseVector>();
}

ComponentType ComponentType::asList() const {
  MOZ_RELEASE_ASSERT(kind() == ComponentTypeKind::List);
  return typeDef_->schema().as<ComponentType>();
}

const ComponentTypeVector& ComponentType::asTuple() const {
  MOZ_RELEASE_ASSERT(kind() == ComponentTypeKind::Tuple);
  return typeDef_->schema().as<ComponentTypeVector>();
}

const CacheableNameVector& ComponentType::asFlags() const {
  MOZ_RELEASE_ASSERT(kind() == ComponentTypeKind::Flags);
  return typeDef_->schema().as<CacheableNameVector>();
}

const CacheableNameVector& ComponentType::asEnum() const {
  MOZ_RELEASE_ASSERT(kind() == ComponentTypeKind::Enum);
  return typeDef_->schema().as<CacheableNameVector>();
}

ComponentType ComponentType::asOption() const {
  MOZ_RELEASE_ASSERT(kind() == ComponentTypeKind::Option);
  return typeDef_->schema().as<ComponentType>();
}

ComponentResultType ComponentType::asResult() const {
  MOZ_RELEASE_ASSERT(kind() == ComponentTypeKind::Result);
  return typeDef_->schema().as<ComponentResultType>();
}

ComponentType ComponentType::asOwn() const {
  MOZ_RELEASE_ASSERT(kind() == ComponentTypeKind::Own);
  return typeDef_->schema().as<ComponentType>();
}

ComponentType ComponentType::asBorrow() const {
  MOZ_RELEASE_ASSERT(kind() == ComponentTypeKind::Borrow);
  return typeDef_->schema().as<ComponentType>();
}

const ComponentFuncType& ComponentType::asFunc() const {
  MOZ_RELEASE_ASSERT(kind() == ComponentTypeKind::Func);
  return typeDef_->schema().as<ComponentFuncType>();
}

const ComponentResourceType& ComponentType::asResource() const {
  MOZ_RELEASE_ASSERT(kind() == ComponentTypeKind::Resource);
  return typeDef_->schema().as<ComponentResourceType>();
}

const ComponentInstanceType& ComponentType::asInstance() const {
  MOZ_RELEASE_ASSERT(kind() == ComponentTypeKind::Instance);
  return typeDef_->schema().as<ComponentInstanceType>();
}

bool ComponentType::structurallyEqual(const ComponentType& a,
                                      const ComponentType& b) {
  return a.kind() == b.kind() &&
         ComponentTypeDef::structurallyEqual(*a.typeDef_, *b.typeDef_);
}

bool ComponentTypeDef::structurallyEqual(const ComponentTypeDef& a,
                                         const ComponentTypeDef& b) {
  return a.schema().match(
      [&](const mozilla::Nothing&) {
        return b.schema().is<mozilla::Nothing>();
      },
      [&](const ComponentType& aType) {
        if (!b.schema().is<ComponentType>()) {
          return false;
        }
        const ComponentType& bType = b.schema().as<ComponentType>();
        return aType == bType;
      },
      [&](const ComponentRecordFieldVector& aFields) {
        if (!b.schema().is<ComponentRecordFieldVector>()) {
          return false;
        }
        const ComponentRecordFieldVector& bFields =
            b.schema().as<ComponentRecordFieldVector>();

        if (aFields.length() != bFields.length()) {
          return false;
        }
        for (size_t i = 0; i < aFields.length(); i++) {
          if (aFields[i] != bFields[i]) {
            return false;
          }
        }
        return true;
      },
      [&](const ComponentVariantCaseVector& aCases) {
        if (!b.schema().is<ComponentVariantCaseVector>()) {
          return false;
        }
        const ComponentVariantCaseVector& bCases =
            b.schema().as<ComponentVariantCaseVector>();

        if (aCases.length() != bCases.length()) {
          return false;
        }
        for (size_t i = 0; i < aCases.length(); i++) {
          if (aCases[i] != bCases[i]) {
            return false;
          }
        }
        return true;
      },
      [&](const ComponentTypeVector& aTypes) {
        if (!b.schema().is<ComponentTypeVector>()) {
          return false;
        }
        const ComponentTypeVector& bTypes =
            b.schema().as<ComponentTypeVector>();

        if (aTypes.length() != bTypes.length()) {
          return false;
        }
        for (size_t i = 0; i < aTypes.length(); i++) {
          if (aTypes[i] != bTypes[i]) {
            return false;
          }
        }
        return true;
      },
      [&](const CacheableNameVector& aLabels) {
        if (!b.schema().is<CacheableNameVector>()) {
          return false;
        }
        const CacheableNameVector& bLabels =
            b.schema().as<CacheableNameVector>();

        if (aLabels.length() != bLabels.length()) {
          return false;
        }
        for (size_t i = 0; i < aLabels.length(); i++) {
          if (aLabels[i] != bLabels[i]) {
            return false;
          }
        }
        return true;
      },
      [&](const ComponentResultType& aResult) {
        if (!b.schema().is<ComponentResultType>()) {
          return false;
        }
        const ComponentResultType& bResult =
            b.schema().as<ComponentResultType>();
        return ComponentResultType::equals(aResult, bResult);
      },
      [&](const ComponentFuncType& aFunc) {
        if (!b.schema().is<ComponentFuncType>()) {
          return false;
        }
        const ComponentFuncType& bFunc = b.schema().as<ComponentFuncType>();
        return aFunc == bFunc;
      },
      [&](const ComponentResourceType& a) {
        // This method never considers resource types to be equal because this
        // is the wrong place to check for that kind of equality. Two
        // canonicalized ComponentTypes for resource types may be equal, because
        // they point at the same ComponentTypeDef (by pointer equality), but
        // this method has no concept of that.
        return false;
      },
      [&](const ComponentInstanceType& a) {
        // TODO(wasm-cm): Canonicalize instance types if they do not contain
        // resource types, and implement subtyping.
        return false;
      });
}

[[nodiscard]] static HashNumber AddComponentTypeToHash(HashNumber hash,
                                                       ComponentType type) {
  hash = mozilla::AddToHash(hash, type.kind());
  hash = mozilla::AddToHash(hash, type.typeDef().get());
  return hash;
}

[[nodiscard]] static HashNumber AddMaybeComponentTypeToHash(
    HashNumber hash, mozilla::Maybe<ComponentType> type) {
  hash = mozilla::AddToHash(hash, type.isSome());
  if (type.isSome()) {
    hash = AddComponentTypeToHash(hash, *type);
  }
  return hash;
}

static HashNumber HashName(const CacheableName& name) {
  return mozilla::HashString(name.utf8Bytes().data(),
                             name.utf8Bytes().Length());
}

HashNumber ComponentTypeHasher::hash(const ComponentType& t) {
  HashNumber hash = 0;
  hash = mozilla::AddToHash(hash, t.kind());

  // Primitives and resource types should not appear here; this is caught by the
  // default case.
  switch (t.kind()) {
    case ComponentTypeKind::Record: {
      const ComponentRecordFieldVector& fields = t.asRecord();
      for (const ComponentRecordField& f : fields) {
        hash = mozilla::AddToHash(hash, HashName(f.name));
        hash = AddComponentTypeToHash(hash, f.type);
      }
    } break;
    case ComponentTypeKind::Variant:
    case ComponentTypeKind::Union: {
      const ComponentVariantCaseVector& cases = t.asVariant();
      for (const ComponentVariantCase& c : cases) {
        hash = mozilla::AddToHash(hash, HashName(c.name));
        hash = AddMaybeComponentTypeToHash(hash, c.type);
      }
    } break;
    case ComponentTypeKind::List: {
      hash = AddComponentTypeToHash(hash, t.asList());
    } break;
    case ComponentTypeKind::Tuple: {
      const ComponentTypeVector& types = t.asTuple();
      for (const ComponentType& t : types) {
        hash = AddComponentTypeToHash(hash, t);
      }
    } break;
    case ComponentTypeKind::Flags: {
      const CacheableNameVector& labels = t.asFlags();
      for (const CacheableName& label : labels) {
        hash = mozilla::AddToHash(hash, HashName(label));
      }
    } break;
    case ComponentTypeKind::Enum: {
      const CacheableNameVector& cases = t.asEnum();
      for (const CacheableName& c : cases) {
        hash = mozilla::AddToHash(hash, HashName(c));
      }
    } break;
    case ComponentTypeKind::Option: {
      hash = AddComponentTypeToHash(hash, t.asOption());
    } break;
    case ComponentTypeKind::Result: {
      const ComponentResultType& rt = t.asResult();
      hash = AddMaybeComponentTypeToHash(hash, rt.type);
      hash = AddMaybeComponentTypeToHash(hash, rt.errorType);
    } break;
    case ComponentTypeKind::Own: {
      hash = AddComponentTypeToHash(hash, t.asOwn());
    } break;
    case ComponentTypeKind::Borrow: {
      hash = AddComponentTypeToHash(hash, t.asBorrow());
    } break;
    case ComponentTypeKind::Func: {
      const ComponentFuncType& ft = t.asFunc();
      MOZ_ASSERT(ft.paramTypes.length() == ft.paramNames.length());
      for (size_t i = 0; i < ft.paramTypes.length(); i++) {
        hash = mozilla::AddToHash(hash, HashName(ft.paramNames[i]));
        hash = AddComponentTypeToHash(hash, ft.paramTypes[i]);
      }
      hash = AddMaybeComponentTypeToHash(hash, ft.resultType);
    } break;
    case ComponentTypeKind::Instance: {
      // TODO(wasm-cm): Hash instance types when we implement canonicalization.
      // This is tricky because instance type equality allows for export decls
      // to be reordered.
      break;
    }
    case ComponentTypeKind::Component:
      // TODO(wasm-cm): Component types not yet implemented
      MOZ_CRASH();
    default:
      MOZ_CRASH("should have been excluded from hashing");
  }

  return hash;
}
bool ComponentTypeHasher::match(const ComponentType& a,
                                const ComponentType& b) {
  // (eq i) bounds should be resolved to a unique type on type construction.
  MOZ_ASSERT(a.kind() != ComponentTypeKind::Eq);
  MOZ_ASSERT(b.kind() != ComponentTypeKind::Eq);

  // Primitives and resource types should be special-cased during
  // canonicalization and should therefore never end up here.
  MOZ_ASSERT(!ComponentTypeKindIsPrimitive(a.kind()) &&
             a.kind() != ComponentTypeKind::Resource &&
             a.kind() != ComponentTypeKind::SubResource);
  MOZ_ASSERT(!ComponentTypeKindIsPrimitive(b.kind()) &&
             b.kind() != ComponentTypeKind::Resource &&
             b.kind() != ComponentTypeKind::SubResource);

  return ComponentType::structurallyEqual(a, b);
}

bool ComponentCanonicalTypeSet::canonicalize(const ComponentType& type,
                                             ComponentType* canonicalized) {
  MOZ_RELEASE_ASSERT(type.isValid());

  // Primitives compare trivially and require no additional storage, therefore
  // they do not need to be explicitly stored.
  if (ComponentTypeKindIsPrimitive(type.kind())) {
    MOZ_RELEASE_ASSERT(!type.typeDef());
    *canonicalized = type;
    return true;
  }
  MOZ_RELEASE_ASSERT(type.typeDef());

  // Resource types retain their uniqueness by skipping canonicalization.
  if (type.kind() == ComponentTypeKind::Resource ||
      type.kind() == ComponentTypeKind::SubResource) {
    *canonicalized = type;
    return true;
  }

  // TODO(wasm-cm): Canonicalize instance types if they do not contain resource
  // types, and implement subtyping.
  if (type.kind() == ComponentTypeKind::Instance) {
    *canonicalized = type;
    return true;
  }

  // All other types are hashed and deduplicated structurally. As long as all
  // types are canonicalized as they are parsed, this means that pointer
  // equality of a type's ComponentTypeDef is equivalent to structural equality.
  auto addPtr = canonicalTypes_.lookupForAdd(type);
  if (addPtr) {
    *canonicalized = *addPtr;
    return true;
  }
  if (!canonicalTypes_.add(addPtr, type)) {
    return false;
  }
  *canonicalized = type;
  return true;
}

MOZ_RUNINIT static ExclusiveData<ComponentCanonicalTypeSet>
    sComponentCanonicalTypeSet(mutexid::WasmComponentCanonicalTypeSet);

bool wasm::CanonicalizeComponentType(const ComponentType& type,
                                     ComponentType* canonicalized) {
  ExclusiveData<ComponentCanonicalTypeSet>::Guard locked =
      sComponentCanonicalTypeSet.lock();
  return locked->canonicalize(type, canonicalized);
}

void wasm::PurgeComponentCanonicalTypes() {
  ExclusiveData<ComponentCanonicalTypeSet>::Guard locked =
      sComponentCanonicalTypeSet.lock();
  locked->canonicalTypes_.clearAndCompact();
}

mozilla::Maybe<FlattenedFuncType> wasm::FlattenFuncType(
    const ComponentFuncType& funcType, CanonMode mode, bool* tooDeep) {
  FlattenedFuncType flattened;

  ValTypeVector params;
  ValTypeVector results;

  bool paramsHaveStringsOrLists = false;
  bool resultsHaveStringsOrLists = false;
  if (!FlattenTypes(funcType.paramTypes, &params, &flattened.paramsToFlatParams,
                    &paramsHaveStringsOrLists, tooDeep, /*depth=*/0)) {
    return mozilla::Nothing();
  }
  if (funcType.resultType.isSome()) {
    if (!FlattenType(funcType.resultType.ref(), &results,
                     &resultsHaveStringsOrLists, tooDeep, /*depth=*/0)) {
      return mozilla::Nothing();
    }
  }

  // String or list params require realloc on lift and memory on lower.
  // String or list results require memory on lift and realloc on lower.
  if ((mode == CanonMode::Lift && resultsHaveStringsOrLists) ||
      (mode == CanonMode::Lower && paramsHaveStringsOrLists)) {
    flattened.memoryRequired = true;
  }
  if ((mode == CanonMode::Lift && paramsHaveStringsOrLists) ||
      (mode == CanonMode::Lower && resultsHaveStringsOrLists)) {
    flattened.reallocRequired = true;
  }

  // Regardless of lifting or lowering, if there are too many flattened params,
  // values must be passed in memory. Replace the params with a single pointer
  // to memory.
  if (params.length() > MaxFlatParams) {
    flattened.paramsInMemory = true;
    flattened.paramsToFlatParams.clear();

    params.clear();
    if (!params.append(ValType::i32())) {
      return mozilla::Nothing();
    }

    // Spilled params must be alloced by the host on lifted functions, whereas
    // on lowered functions they are allocated by the module and read by the
    // host.
    if (mode == CanonMode::Lift) {
      flattened.reallocRequired = true;
    } else {
      flattened.memoryRequired = true;
    }
  }

  // If there are too many flattened results (e.g. returning a record), the
  // results must also be passed in memory. When lifting a core func, the core
  // module does the obvious thing and allocates space for the results,
  // returning a pointer. When lowering a component func, however, returning a
  // pointer would imply that the component callee has to call `realloc` to get
  // such a pointer, which is dumb when the core caller could just allocate
  // stack space for it, so instead the canonical ABI chooses to make the
  // results an out param.
  if (results.length() > MaxFlatResults) {
    flattened.resultsInMemory = true;

    if (mode == CanonMode::Lift) {
      results.clear();
      if (!results.append(ValType::i32())) {
        return mozilla::Nothing();
      }
    } else {
      if (!params.append(ValType::i32())) {
        return mozilla::Nothing();
      }
      results.clear();
    }

    flattened.memoryRequired = true;
  }

  // If realloc is required, memory is always also required.
  if (flattened.reallocRequired) {
    flattened.memoryRequired = true;
  }

  // Construct the func type and canonicalize it.
  flattened.coreFuncTypeDef = TypeContext::canonicalizeSingleType(
      FuncType(std::move(params), std::move(results)));
  if (!flattened.coreFuncTypeDef) {
    return mozilla::Nothing();
  }

  return mozilla::Some(std::move(flattened));
}

// Calls `f` with the type of each field of a record or tuple.
template <typename F>
static void ForEachFieldType(const ComponentType& type, F f) {
  if (type.kind() == ComponentTypeKind::Record) {
    for (const ComponentRecordField& field : type.asRecord()) {
      f(field.type);
    }
  } else {
    for (const ComponentType& item : type.asTuple()) {
      f(item);
    }
  }
}

// Calls `f` with the payload type, if any, of each case of a variant-like type
// (variant, union, enum, option, or result).
template <typename F>
static void ForEachCaseType(const ComponentType& type, F f) {
  switch (type.kind()) {
    case ComponentTypeKind::Variant:
    case ComponentTypeKind::Union:
      for (const ComponentVariantCase& c : type.asVariant()) {
        f(c.type);
      }
      break;
    case ComponentTypeKind::Enum: {
      const CacheableNameVector& cases = type.asEnum();
      for (uint32_t caseIndex = 0; caseIndex < cases.length(); caseIndex++) {
        f(mozilla::Nothing());
      }
      break;
    }
    case ComponentTypeKind::Option:
      f(mozilla::Some(type.asOption()));
      break;
    case ComponentTypeKind::Result: {
      ComponentResultType result = type.asResult();
      f(result.type);
      f(result.errorType);
      break;
    }
    default:
      MOZ_CRASH("not a variant-like type");
  }
}

static size_t VariantLikeCases(const ComponentType& type) {
  switch (type.kind()) {
    case ComponentTypeKind::Variant:
    case ComponentTypeKind::Union:
      return type.asVariant().length();
    case ComponentTypeKind::Enum:
      return type.asEnum().length();
    case ComponentTypeKind::Option:
      return 2;
    case ComponentTypeKind::Result:
      return 2;
    default:
      MOZ_CRASH("not a variant-like type");
  }
}

uint32_t wasm::CanonVariantDiscriminantSize(const ComponentType& type) {
  size_t numCases = VariantLikeCases(type);
  MOZ_ASSERT(numCases > 0);
  if (numCases <= (1 << 8)) {
    return 1;
  }
  if (numCases <= (1 << 16)) {
    return 2;
  }
  return 4;
}

static uint32_t CanonFlagsSize(size_t numLabels) {
  MOZ_ASSERT(numLabels > 0 && numLabels <= 32);
  return numLabels <= 8 ? 1 : (numLabels <= 16 ? 2 : 4);
}

static uint32_t CanonMaxCaseAlignment(const ComponentType& type) {
  uint32_t alignment = 1;
  ForEachCaseType(type, [&](const mozilla::Maybe<ComponentType>& caseType) {
    if (caseType) {
      alignment = std::max(alignment, CanonAlignment(*caseType));
    }
  });
  return alignment;
}

uint32_t wasm::CanonVariantPayloadOffset(const ComponentType& type) {
  return RoundUp(CanonVariantDiscriminantSize(type),
                 CanonMaxCaseAlignment(type));
}

ComponentDistinguishableKinds wasm::GetDistinguishableKinds(
    const ComponentType& type) {
  using Kind = ComponentDistinguishableKind;
  switch (type.kind()) {
    case ComponentTypeKind::Bool:
    case ComponentTypeKind::S8:
    case ComponentTypeKind::U8:
    case ComponentTypeKind::S16:
    case ComponentTypeKind::U16:
    case ComponentTypeKind::S32:
    case ComponentTypeKind::U32:
    case ComponentTypeKind::S64:
    case ComponentTypeKind::U64:
    case ComponentTypeKind::F32:
    case ComponentTypeKind::F64:
      return {Kind::Numeric};
    case ComponentTypeKind::String:
      return {Kind::String};
    case ComponentTypeKind::Record:
    case ComponentTypeKind::Variant:
      return {Kind::Object};
    case ComponentTypeKind::List:
    case ComponentTypeKind::Tuple:
      return {Kind::List};
    case ComponentTypeKind::Char:
    case ComponentTypeKind::Enum:
      return {Kind::Numeric, Kind::String};
    case ComponentTypeKind::Flags:
      return {Kind::Numeric, Kind::Object};
    case ComponentTypeKind::Own:
    case ComponentTypeKind::Borrow:
      return {};
    default:
      MOZ_CRASH("not a union case type");
  }
}

static ComponentType HandleResourceType(const ComponentType& type) {
  return type.kind() == ComponentTypeKind::Own ? type.asOwn() : type.asBorrow();
}

bool DistinguishableTypeSet::add(const ComponentType& type,
                                 bool* distinguishable) {
  if (type.isHandle()) {
    const ComponentTypeDef* resource = HandleResourceType(type).typeDef().get();
    auto p = resources_.lookupForAdd(resource);
    *distinguishable = !p;
    return p || resources_.add(p, resource);
  }

  ComponentDistinguishableKinds kinds = GetDistinguishableKinds(type);
  // See if this type intersects with a previous type.
  *distinguishable = (kinds_ & kinds).isEmpty();
  // Accumulate the kinds.
  kinds_ += kinds;
  return true;
}

uint32_t wasm::CanonAlignment(const ComponentType& type) {
  switch (type.kind()) {
    case ComponentTypeKind::Bool:
    case ComponentTypeKind::S8:
    case ComponentTypeKind::U8:
      return 1;
    case ComponentTypeKind::S16:
    case ComponentTypeKind::U16:
      return 2;
    case ComponentTypeKind::S32:
    case ComponentTypeKind::U32:
    case ComponentTypeKind::F32:
    case ComponentTypeKind::Char:
    case ComponentTypeKind::String:
    case ComponentTypeKind::List:
    case ComponentTypeKind::Own:
    case ComponentTypeKind::Borrow:
      return 4;
    case ComponentTypeKind::S64:
    case ComponentTypeKind::U64:
    case ComponentTypeKind::F64:
      return 8;
    case ComponentTypeKind::Record:
    case ComponentTypeKind::Tuple: {
      uint32_t alignment = 1;
      ForEachFieldType(type, [&](const ComponentType& fieldType) {
        alignment = std::max(alignment, CanonAlignment(fieldType));
      });
      return alignment;
    }
    case ComponentTypeKind::Variant:
    case ComponentTypeKind::Union:
    case ComponentTypeKind::Enum:
    case ComponentTypeKind::Option:
    case ComponentTypeKind::Result: {
      return std::max(CanonVariantDiscriminantSize(type),
                      CanonMaxCaseAlignment(type));
    }
    case ComponentTypeKind::Flags:
      return CanonFlagsSize(type.asFlags().length());
    default:
      MOZ_CRASH("not a value type");
  }
}

uint32_t wasm::CanonElemSize(const ComponentType& type) {
  switch (type.kind()) {
    case ComponentTypeKind::String:
    case ComponentTypeKind::List:
      return 4 + 4;
    case ComponentTypeKind::Record:
    case ComponentTypeKind::Tuple: {
      uint32_t size = 0;
      ForEachFieldType(type, [&](const ComponentType& fieldType) {
        size =
            RoundUp(size, CanonAlignment(fieldType)) + CanonElemSize(fieldType);
      });
      return RoundUp(size, CanonAlignment(type));
    }
    case ComponentTypeKind::Variant:
    case ComponentTypeKind::Union:
    case ComponentTypeKind::Enum:
    case ComponentTypeKind::Option:
    case ComponentTypeKind::Result: {
      uint32_t maxCaseSize = 0;
      ForEachCaseType(type, [&](const mozilla::Maybe<ComponentType>& t) {
        if (t) {
          maxCaseSize = std::max(maxCaseSize, CanonElemSize(*t));
        }
      });
      uint32_t size = CanonVariantPayloadOffset(type) + maxCaseSize;
      return RoundUp(size, CanonAlignment(type));
    }
    case ComponentTypeKind::Flags:
      return CanonFlagsSize(type.asFlags().length());
    default:
      // Every other value type's size is its alignment.
      return CanonAlignment(type);
  }
}

bool wasm::FlattenTypes(const ComponentTypeVector& types,
                        ValTypeVector* results,
                        ValTypeRangeVector* typesToResults,
                        bool* hasStringsOrLists, bool* tooDeep,
                        uint32_t depth) {
  // Pre-reserve at least enough space for a bunch of primitives. We still may
  // exceed the capacity reserved here but at least we can avoid a little bit of
  // allocation. (Appends after this point are not to be considered infallible.)
  if (!results->reserve(types.length())) {
    return false;
  }

  // We do reserve enough space for typesResultIndices for infallible appends.
  if (typesToResults && !typesToResults->reserve(types.length())) {
    return false;
  }

  for (const ComponentType& t : types) {
    uint32_t resultStart = results->length();

    // Flatten this type into result.
    if (!FlattenType(t, results, hasStringsOrLists, tooDeep, depth)) {
      return false;
    }

    // Record for this type the range of results it was flattened to.
    uint32_t resultEnd = results->length();
    if (typesToResults) {
      typesToResults->infallibleAppend(
          ValTypeRange(resultStart, resultEnd - resultStart));
    }
  }

  return true;
}

bool wasm::FlattenTypes(const ComponentTypeVector& types,
                        ValTypeVector* results,
                        ValTypeRangeVector* typesToResults) {
  bool hasStringsOrLists = false;
  bool tooDeep = false;
  if (!FlattenTypes(types, results, typesToResults, &hasStringsOrLists,
                    &tooDeep, 0)) {
    return false;
  }
  MOZ_RELEASE_ASSERT(!tooDeep);
  return true;
}

bool wasm::FlattenType(const ComponentType& type, ValTypeVector* results) {
  bool hasStringsOrLists = false;
  bool tooDeep = false;
  if (!FlattenType(type, results, &hasStringsOrLists, &tooDeep, 0)) {
    return false;
  }
  MOZ_RELEASE_ASSERT(!tooDeep);
  return true;
}

static ValType JoinVariantValType(ValType a, ValType b) {
  MOZ_ASSERT(a.isNumber() && b.isNumber());
  if (a == b) {
    return a;
  } else if ((a == ValType::i32() && b == ValType::f32()) ||
             (a == ValType::f32() && b == ValType::i32())) {
    return ValType::i32();
  } else {
    return ValType::i64();
  }
}

bool wasm::FlattenType(const ComponentType& type, ValTypeVector* results,
                       bool* hasStringsOrLists, bool* tooDeep, uint32_t depth) {
  if (depth > MaxComponentFlatteningDepth) {
    *tooDeep = true;
    return false;
  }
  depth += 1;

  switch (type.kind()) {
    // Simple primitives
    case ComponentTypeKind::Bool:
    case ComponentTypeKind::U8:
    case ComponentTypeKind::U16:
    case ComponentTypeKind::U32:
    case ComponentTypeKind::S8:
    case ComponentTypeKind::S16:
    case ComponentTypeKind::S32:
    case ComponentTypeKind::Char:
    case ComponentTypeKind::Flags:
    case ComponentTypeKind::Enum:
    case ComponentTypeKind::Own:
    case ComponentTypeKind::Borrow: {
      if (!results->append(ValType::i32())) {
        return false;
      }
    } break;
    case ComponentTypeKind::U64:
    case ComponentTypeKind::S64: {
      if (!results->append(ValType::i64())) {
        return false;
      }
    } break;
    case ComponentTypeKind::F32: {
      if (!results->append(ValType::f32())) {
        return false;
      }
    } break;
    case ComponentTypeKind::F64: {
      if (!results->append(ValType::f64())) {
        return false;
      }
    } break;

    // Strings are always two i32's
    case ComponentTypeKind::String: {
      *hasStringsOrLists = true;
      if (!results->append(ValType::i32())) {
        return false;
      }
      if (!results->append(ValType::i32())) {
        return false;
      }
    } break;

    // Compound types have dedicated logic. Note that our data storage for some
    // types disagrees with the categories in the canonical ABI explainer, e.g.
    // we represent tuples as a vector of value types, not a record.
    case ComponentTypeKind::List: {
      *hasStringsOrLists = true;
      // This will have to change when support is added for fixed-length lists.
      if (!results->append(ValType::i32())) {
        return false;
      }
      if (!results->append(ValType::i32())) {
        return false;
      }
    } break;
    case ComponentTypeKind::Record: {
      if (!FlattenRecord(type.asRecord(), results, hasStringsOrLists, tooDeep,
                         depth)) {
        return false;
      }
    } break;
    case ComponentTypeKind::Tuple: {
      if (!FlattenTypes(type.asTuple(), results, nullptr, hasStringsOrLists,
                        tooDeep, depth)) {
        return false;
      }
    } break;
    case ComponentTypeKind::Variant:
    case ComponentTypeKind::Union: {
      // Flatten the discriminant
      if (!results->append(ValType::i32())) {
        return false;
      }

      // Flatten all the cases (overlapped, with joins)
      const ComponentVariantCaseVector& cases = type.asVariant();
      size_t startIndex = results->length();
      for (const ComponentVariantCase& case_ : cases) {
        if (!case_.type) {
          continue;
        }

        ValTypeVector caseFlattened;
        if (!FlattenType(*case_.type, &caseFlattened, hasStringsOrLists,
                         tooDeep, depth)) {
          return false;
        }
        for (size_t i = 0; i < caseFlattened.length(); i++) {
          size_t existingIndex = startIndex + i;
          if (existingIndex < results->length()) {
            // Join the new type with the existing one.
            (*results)[existingIndex] =
                JoinVariantValType((*results)[existingIndex], caseFlattened[i]);
          } else {
            // Append the new type to the overall list.
            if (!results->append(caseFlattened[i])) {
              return false;
            }
          }
        }
      }
    } break;
    case ComponentTypeKind::Option: {
      ComponentType inner = type.asOption();
      if (!results->append(ValType::i32())) {
        return false;
      }
      if (!FlattenType(inner, results, hasStringsOrLists, tooDeep, depth)) {
        return false;
      }
    } break;
    case ComponentTypeKind::Result: {
      ComponentResultType inner = type.asResult();
      // Result types are encoded just like a variant with two cases, but each
      // case may or may not have a type.

      // Discriminant
      if (!results->append(ValType::i32())) {
        return false;
      }

      // Payload(s)
      size_t startIndex = results->length();
      if (inner.type.isSome()) {
        if (!FlattenType(*inner.type, results, hasStringsOrLists, tooDeep,
                         depth)) {
          return false;
        }
      }
      if (inner.errorType.isSome()) {
        ValTypeVector errorFlattened;
        if (!FlattenType(*inner.errorType, &errorFlattened, hasStringsOrLists,
                         tooDeep, depth)) {
          return false;
        }
        for (size_t i = 0; i < errorFlattened.length(); i++) {
          size_t existingIndex = startIndex + i;
          if (existingIndex < results->length()) {
            (*results)[existingIndex] = JoinVariantValType(
                (*results)[existingIndex], errorFlattened[i]);
          } else {
            if (!results->append(errorFlattened[i])) {
              return false;
            }
          }
        }
      }
    } break;

    default:
      MOZ_CRASH("should have been rejected when the func type was validated");
  }

  return true;
}

bool wasm::FlattenRecord(const ComponentRecordFieldVector& fields,
                         ValTypeVector* results, bool* hasStringsOrLists,
                         bool* tooDeep, uint32_t depth) {
  for (const ComponentRecordField& field : fields) {
    if (!FlattenType(field.type, results, hasStringsOrLists, tooDeep, depth)) {
      return false;
    }
  }

  return true;
}

/* virtual */
JSObject* Component::createObject(JSContext* cx) const {
  if (!GlobalObject::ensureConstructor(cx, cx->global(), JSProto_WebAssembly)) {
    return nullptr;
  }

  JS::RootedVector<JSString*> parameterStrings(cx);
  JS::RootedVector<Value> parameterArgs(cx);
  bool canCompileStrings = false;
  if (!cx->isRuntimeCodeGenEnabled(JS::RuntimeCode::WASM, nullptr,
                                   JS::CompilationType::Undefined,
                                   parameterStrings, nullptr, parameterArgs,
                                   NullHandleValue, &canCompileStrings)) {
    return nullptr;
  }
  if (!canCompileStrings) {
    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                              JSMSG_CSP_BLOCKED_WASM, "WebAssembly.Component");
    return nullptr;
  }

  RootedObject proto(cx, &cx->global()->getPrototype(JSProto_WasmComponent));
  return WasmComponentObject::create(cx, *this, proto);
}

bool Component::hasImportWithName(mozilla::Span<const char> name) const {
  auto p = importsByName_.lookup(name);
  return p.found();
}

const ComponentImport& Component::getImportByName(
    mozilla::Span<const char> name) const {
  auto p = importsByName_.lookup(name);
  MOZ_RELEASE_ASSERT(p.found());
  return imports_[p->value()];
}

bool Component::addImport(ComponentImport&& import) {
  ComponentSort sort = import.externDesc().sort();
  MOZ_ASSERT(ComponentSortValidForExternDesc(sort));

  if (!addImportedRuntimeResourceTypes(import.externDesc())) {
    return false;
  }

  // Add import to imports vector
  uint32_t importIndex = imports_.length();
  if (!imports_.append(std::move(import))) {
    return false;
  }

  // Add import to hash map
  mozilla::Span<const char> savedImportName =
      imports_[importIndex].name().name.utf8Bytes();
  auto p = importsByName_.lookupForAdd(savedImportName);
  MOZ_RELEASE_ASSERT(!p.found());
  if (!importsByName_.add(p, savedImportName, importIndex)) {
    return false;
  }

  // Add import to appropriate index space
  ComponentItem item = ComponentItem::import(sort, importIndex);
  switch (sort) {
    case ComponentSort::Func: {
      if (!funcs_.append(item)) {
        return false;
      }
    } break;
    case ComponentSort::Type: {
      if (!types_.append(item)) {
        return false;
      }
    } break;
    case ComponentSort::Component: {
      if (!components_.append(item)) {
        return false;
      }
    } break;
    case ComponentSort::Instance: {
      if (!instances_.append(item)) {
        return false;
      }
    } break;
    case ComponentSort::CoreModule: {
      if (!coreModules_.append(item)) {
        return false;
      }
    } break;
    default:
      MOZ_CRASH();
  }

  return true;
}

bool Component::hasExportWithName(mozilla::Span<const char> name) const {
  auto p = exportsByName_.lookup(name);
  return p.found();
}

const ComponentExport& Component::getExportByName(
    mozilla::Span<const char> name) const {
  auto p = exportsByName_.lookup(name);
  MOZ_RELEASE_ASSERT(p.found());
  return exports_[p->value()];
}

bool Component::addRuntimeResourceType(const ComponentType& type) {
  MOZ_ASSERT(type.isAnyResource());
  RuntimeResourceTypeIndex rt(runtimeResourceTypes_.length());
  return runtimeResourceTypes_.append(type) &&
         runtimeResourceTypeIndices_.putNew(type.typeDef().get(), rt);
}

bool Component::aliasRuntimeResourceType(const ComponentType& alias,
                                         const ComponentType& type) {
  RuntimeResourceTypeIndex rt = runtimeResourceTypeIndex(type);
  return runtimeResourceTypeIndices_.put(alias.typeDef().get(), rt);
}

RuntimeResourceTypeIndex Component::runtimeResourceTypeIndex(
    const ComponentType& type) const {
  auto p = runtimeResourceTypeIndices_.lookup(type.typeDef().get());
  MOZ_RELEASE_ASSERT(p);
  return p->value();
}

RuntimeResourceTypeIndex Component::runtimeResourceTypeIndexForHandle(
    const ComponentType& type) const {
  // Unwrap the 'own' or 'borrow' and get the runtime type index of the
  // resource type.
  return runtimeResourceTypeIndex(
      type.kind() == ComponentTypeKind::Own ? type.asOwn() : type.asBorrow());
}

bool Component::addImportedRuntimeResourceTypes(
    const ComponentExternDesc& desc) {
  switch (desc.sort()) {
    case ComponentSort::Type: {
      // Check if this import is transitively equal to something we've already
      // seen.
      ComponentType type = desc.asType();
      if (type.kind() != ComponentTypeKind::SubResource ||
          runtimeResourceTypeIndices_.has(type.typeDef().get())) {
        return true;
      }
      return addRuntimeResourceType(type);
    }
    case ComponentSort::Instance:
      for (const ComponentInstanceTypeExport& exp :
           desc.asInstance().asInstance().exports()) {
        if (!addImportedRuntimeResourceTypes(exp.desc)) {
          return false;
        }
      }
      return true;
    default:
      return true;
  }
}

bool Component::addExport(ComponentExport&& exp) {
  ComponentSort sort = exp.externDesc().sort();
  MOZ_ASSERT(ComponentSortValidForExternDesc(sort));

  // A (sub resource) bound ascribed to an exported resource type is a new type,
  // but is still the exported resource type at runtime.
  if (sort == ComponentSort::Type) {
    ComponentType type = exp.externDesc().asType();
    if (type.kind() == ComponentTypeKind::SubResource &&
        !aliasRuntimeResourceType(type, getType(exp.item().index))) {
      return false;
    }
  }

  // Add export to exports vector
  uint32_t exportIndex = exports_.length();
  if (!exports_.append(std::move(exp))) {
    return false;
  }

  // Add export to hash map
  mozilla::Span<const char> savedExportName =
      exports_[exportIndex].name().name.utf8Bytes();
  auto p = exportsByName_.lookupForAdd(savedExportName);
  MOZ_RELEASE_ASSERT(!p.found());
  if (!exportsByName_.add(p, savedExportName, exportIndex)) {
    return false;
  }

  // Add export to appropriate index space
  ComponentItem item = ComponentItem::export_(sort, exportIndex);
  switch (sort) {
    case ComponentSort::Func: {
      if (!funcs_.append(item)) {
        return false;
      }
    } break;
    case ComponentSort::Type: {
      if (!types_.append(item)) {
        return false;
      }
    } break;
    case ComponentSort::Component: {
      if (!components_.append(item)) {
        return false;
      }
    } break;
    case ComponentSort::Instance: {
      if (!instances_.append(item)) {
        return false;
      }
    } break;
    case ComponentSort::CoreModule: {
      if (!coreModules_.append(item)) {
        return false;
      }
    } break;
    default:
      MOZ_CRASH();
  }

  return true;
}

ComponentType Component::getType(uint32_t typeIndex) const {
  ComponentItem item = types_[typeIndex];
  MOZ_ASSERT(item.sort() == ComponentSort::Type);
  switch (item.kind()) {
    case ComponentItem::ItemKind::Defined:
      return definedTypes_[item.itemIndex()];
    case ComponentItem::ItemKind::Import:
      return imports_[item.itemIndex()].externDesc().asType();
    case ComponentItem::ItemKind::Export:
      return exports_[item.itemIndex()].externDesc().asType();
    case ComponentItem::ItemKind::Alias:
      return getExportAliasDesc(item).asType();
    default:
      MOZ_CRASH();
  }
}

ComponentVisibility Component::getTypeVisibility(uint32_t typeIndex) const {
  ComponentItem item = types_[typeIndex];
  switch (item.kind()) {
    case ComponentItem::ItemKind::Defined:
      return definedTypeVisibilities_[item.itemIndex()];
    case ComponentItem::ItemKind::Export:
      return ComponentVisibility::Exported;
    case ComponentItem::ItemKind::Import:
    case ComponentItem::ItemKind::Alias:
      // Only imported instances can be aliased from right now.
      return ComponentVisibility::Imported;
    default:
      MOZ_CRASH();
  }
}

ComponentVisibility Component::getFuncVisibility(uint32_t funcIndex) const {
  ComponentItem item = funcs_[funcIndex];
  switch (item.kind()) {
    case ComponentItem::ItemKind::Defined:
      return definedFuncs_[item.itemIndex()].visibility();
    case ComponentItem::ItemKind::Export:
      return ComponentVisibility::Exported;
    case ComponentItem::ItemKind::Import:
    case ComponentItem::ItemKind::Alias:
      // Only imported instances can be aliased from right now.
      return ComponentVisibility::Imported;
    default:
      MOZ_CRASH();
  }
}

const ComponentLiftedFuncDesc* Component::getLiftedFunc(
    uint32_t funcIndex) const {
  // Iteratively look through 'export' to find the original function
  // definition.
  while (true) {
    ComponentItem item = funcs_[funcIndex];
    MOZ_ASSERT(item.sort() == ComponentSort::Func);
    switch (item.kind()) {
      case ComponentItem::ItemKind::Defined:
        return &definedFuncs_[item.itemIndex()];
      case ComponentItem::ItemKind::Export:
        funcIndex = exports_[item.itemIndex()].item().index;
        break;
      case ComponentItem::ItemKind::Import:
      case ComponentItem::ItemKind::Alias:
        // TODO(wasm-cm): Nested components and re-exported imports.
        return nullptr;
      default:
        MOZ_CRASH();
    }
  }
}

ComponentType Component::getTypeForFunc(uint32_t funcIndex) const {
  ComponentItem item = funcs_[funcIndex];
  MOZ_ASSERT(item.sort() == ComponentSort::Func);
  switch (item.kind()) {
    case ComponentItem::ItemKind::Defined:
      return definedFuncs_[item.itemIndex()].funcTypeDef();
    case ComponentItem::ItemKind::Import:
      return imports_[item.itemIndex()].externDesc().asFunc();
    case ComponentItem::ItemKind::Export:
      return exports_[item.itemIndex()].externDesc().asFunc();
    case ComponentItem::ItemKind::Alias:
      return getExportAliasDesc(item).asFunc();
    default:
      MOZ_CRASH();
  }
}

ComponentType Component::getTypeForInstance(uint32_t instanceIndex) const {
  ComponentItem item = instances_[instanceIndex];
  MOZ_ASSERT(item.sort() == ComponentSort::Instance);
  switch (item.kind()) {
    case ComponentItem::ItemKind::Import:
      return imports_[item.itemIndex()].externDesc().asInstance();
    case ComponentItem::ItemKind::Alias:
      return getExportAliasDesc(item).asInstance();
    default:
      // TODO(wasm-cm): Defined and exported instances
      MOZ_CRASH();
  }
}

const ComponentExternDesc& Component::getExportAliasDesc(
    ComponentItem alias) const {
  MOZ_RELEASE_ASSERT(alias.aliasKind() == ComponentAliasKind::Export);
  ComponentType instanceType = getTypeForInstance(alias.aliasInstanceIndex());
  return instanceType.asInstance()
      .findExport(exportAliasName(alias).utf8Bytes())
      ->desc;
}

bool Component::addExportAlias(ComponentSort sort, uint32_t instanceIndex,
                               CacheableName&& name) {
  ItemVector* indexSpace;
  switch (sort) {
    case ComponentSort::Func:
      indexSpace = &funcs_;
      break;
    case ComponentSort::Type:
      indexSpace = &types_;
      break;
    case ComponentSort::Instance:
      indexSpace = &instances_;
      break;
    default:
      MOZ_CRASH();
  }
  return appendExportAlias(ComponentAliasKind::Export, sort, instanceIndex,
                           std::move(name), *indexSpace);
}

const TypeDef& Component::getTypeForCoreFunc(uint32_t coreFuncIndex) const {
  ComponentItem item = coreFuncs_[coreFuncIndex];
  MOZ_ASSERT(item.sort() == ComponentSort::CoreFunction);
  switch (item.kind()) {
    case ComponentItem::ItemKind::Defined:
      return *definedCoreFuncs_[item.itemIndex()].coreFuncType();
    case ComponentItem::ItemKind::Import:
    case ComponentItem::ItemKind::Export:
      // Core funcs cannot be imported or exported.
      MOZ_CRASH();
    case ComponentItem::ItemKind::Alias: {
      if (item.aliasKind() == ComponentAliasKind::Outer) {
        // TODO(wasm-cm): Right now we should only produce outer aliases with
        // an index of 0. In the future this will need to be expanded to
        // handle all outer aliases.
        //
        // TODO(wasm-cm): Well, but is it ever valid to outer-alias a core
        // thing (other than a module) with a depth other than 0? Probably
        // not.
        MOZ_RELEASE_ASSERT(item.aliasInstanceIndex() == 0);
        return getTypeForCoreFunc(item.itemIndex());
      }
      return getCoreExportAliasType(
                 ComponentSortIndex(ComponentSort::CoreFunction, coreFuncIndex))
          .asFunc();
    } break;
    default:
      MOZ_CRASH();
  }
}

CoreExternType Component::getCoreItemType(ComponentSortIndex sortIndex) const {
  if (sortIndex.sort == ComponentSort::CoreFunction) {
    return CoreExternType::func(getTypeForCoreFunc(sortIndex.index));
  }
  return getCoreExportAliasType(sortIndex);
}

const CoreExternType& Component::getCoreExportAliasType(
    ComponentSortIndex sortIndex) const {
  ComponentItem item = resolveSortIndex(sortIndex);
  MOZ_RELEASE_ASSERT(item.kind() == ComponentItem::ItemKind::Alias);
  MOZ_RELEASE_ASSERT(item.aliasKind() == ComponentAliasKind::CoreExport);
  return *getCoreInstance(item.aliasInstanceIndex())
              .type()
              .getExport(exportAliasName(item));
}

const Component::ItemVector& Component::coreIndexSpace(
    ComponentSort sort) const {
  switch (sort) {
    case ComponentSort::CoreFunction:
      return coreFuncs_;
    case ComponentSort::CoreTable:
      return coreTables_;
    case ComponentSort::CoreMemory:
      return coreMemories_;
    case ComponentSort::CoreGlobal:
      return coreGlobals_;
    case ComponentSort::CoreTag:
      return coreTags_;
    default:
      MOZ_CRASH();
  }
}

bool Component::addCoreModule(SharedModule module) {
  SharedCoreModuleType type;
  if (!module->moduleMeta().buildModuleType(&type) ||
      !definedCoreModuleTypes_.append(std::move(type))) {
    return false;
  }
  return addDefinedItem(ComponentSort::CoreModule, std::move(module),
                        definedCoreModules_, coreModules_);
}

SharedModule Component::getCoreModule(uint32_t modIndex) const {
  return definedCoreModules_[definedCoreModuleIndex(modIndex)];
}

const CoreModuleType& Component::getCoreModuleType(uint32_t modIndex) const {
  return *definedCoreModuleTypes_[definedCoreModuleIndex(modIndex)];
}

uint32_t Component::definedCoreModuleIndex(uint32_t modIndex) const {
  ComponentItem item = coreModules_[modIndex];
  MOZ_ASSERT(item.sort() == ComponentSort::CoreModule);
  switch (item.kind()) {
    case ComponentItem::ItemKind::Defined:
      return item.itemIndex();
    case ComponentItem::ItemKind::Import:
      // TODO(wasm-cm): Fix when core module types are supported
      MOZ_CRASH("should be impossible for now");
    case ComponentItem::ItemKind::Export: {
      const ComponentExport& exp = exports_[item.itemIndex()];
      MOZ_ASSERT(exp.externDesc().sort() == ComponentSort::CoreModule);
      return exp.externDesc().asCoreModule();
    } break;
    case ComponentItem::ItemKind::Alias:
      // TODO(wasm-cm): Fix when nested components are supported
      MOZ_CRASH("should be impossible for now");
    default:
      MOZ_CRASH();
  }
}

const CoreInstanceDesc& Component::getCoreInstance(
    uint32_t instanceIndex) const {
  ComponentItem item = coreInstances_[instanceIndex];
  MOZ_ASSERT(item.sort() == ComponentSort::CoreInstance);
  switch (item.kind()) {
    case ComponentItem::ItemKind::Defined:
      return definedCoreInstances_[item.itemIndex()];
    case ComponentItem::ItemKind::Import:
    case ComponentItem::ItemKind::Export:
    case ComponentItem::ItemKind::Alias:
      // Core instances cannot be imported or exported, and because of this,
      // they cannot be aliased either.
      MOZ_CRASH();
    default:
      MOZ_CRASH();
  }
}

ComponentItem Component::resolveSortIndex(ComponentSortIndex sortIndex) const {
  switch (sortIndex.sort) {
    case ComponentSort::Func:
      return funcs_[sortIndex.index];
    case ComponentSort::Type:
      return types_[sortIndex.index];
    case ComponentSort::Instance:
      return instances_[sortIndex.index];
    case ComponentSort::Component:
      // TODO(wasm-cm): Nested components
      MOZ_CRASH();

    case ComponentSort::CoreFunction:
      return coreFuncs_[sortIndex.index];
    case ComponentSort::CoreTable:
      return coreTables_[sortIndex.index];
    case ComponentSort::CoreMemory:
      return coreMemories_[sortIndex.index];
    case ComponentSort::CoreGlobal:
      return coreGlobals_[sortIndex.index];
    case ComponentSort::CoreTag:
      return coreTags_[sortIndex.index];

    case ComponentSort::CoreType:
      return coreTypes_[sortIndex.index];
    case ComponentSort::CoreModule:
      return coreModules_[sortIndex.index];
    case ComponentSort::CoreInstance:
      return coreInstances_[sortIndex.index];

    default:
      MOZ_CRASH();
  }
}

bool Component::instantiate(
    JSContext* cx, HandleObject instanceProto, HandleObject importObj,
    MutableHandle<WasmComponentInstanceObject*> instance) const {
  instance.set(
      WasmComponentInstanceObject::create(cx, instanceProto, this, importObj));
  if (!instance) {
    return false;
  }

  return true;
}

ComponentInstance::ComponentInstance(
    JSContext* cx, Handle<WasmComponentInstanceObject*> object,
    const SharedComponent component)
    : realm_(cx->realm()), cx_(cx), object_(object), component_(component) {}

ComponentInstance::~ComponentInstance() = default;

ComponentInstance* ComponentInstance::create(
    JSContext* cx, Handle<WasmComponentInstanceObject*> object,
    const SharedComponent component) {
  ComponentInstance* instance =
      js_new<ComponentInstance>(cx, object, component);
  if (!instance) {
    ReportOutOfMemory(cx);
    return nullptr;
  }
  return instance;
}

void ComponentInstance::destroy(ComponentInstance* instance) {
  instance->~ComponentInstance();
  js_free(instance);
}

void ComponentInstance::tracePrivate(JSTracer* trc) {
  // This is only called from WasmComponentInstanceObject, so this edge is only
  // traced to update it after a moving GC.
  TraceEdge(trc, &object_, "wasm component instance object");
  coreInstanceExports_.trace(trc);
  TraceEdge(trc, &liftCallEnteredGuestGlobal_, "entered guest global");
  TraceEdge(trc, &mayLeaveGlobal_, "may leave global");
  handles_.trace(trc);
  hostResourceTypes_.trace(trc);
  guestResourceClasses_.trace(trc);
  for (ComponentCallScope& scope : callScopes_) {
    scope.trace(trc);
  }
}

void ComponentHostResourceType::trace(JSTracer* trc) {
  JS::GCPolicy<HeapPtr<JSObject*>>::trace(trc, &ctor,
                                          "host resource constructor");
  JS::GCPolicy<HeapPtr<JSObject*>>::trace(trc, &proto,
                                          "host resource prototype");
}

void ComponentGuestResourceClass::trace(JSTracer* trc) {
  JS::GCPolicy<HeapPtr<JSObject*>>::trace(trc, &classObj,
                                          "guest resource class");
  JS::GCPolicy<HeapPtr<JSObject*>>::trace(trc, &prototype,
                                          "guest resource prototype");
  JS::GCPolicy<HeapPtr<JSObject*>>::trace(trc, &ctorFunc,
                                          "guest resource constructor");
  JS::GCPolicy<HeapPtr<JSObject*>>::trace(trc, &dtorFunc,
                                          "guest resource destructor");
  JS::GCPolicy<HeapPtr<JSObject*>>::trace(trc, &registry,
                                          "guest resource registry");
}

bool ComponentInstance::liftCallEnteredGuest() const {
  return liftCallEnteredGuestGlobal_->cell().i32_ != 0;
}

void ComponentInstance::setLiftCallEnteredGuest(bool entered) {
  *static_cast<int32_t*>(liftCallEnteredGuestGlobal_->addressOfCell()) =
      entered;
}

void ComponentInstance::popCallScope() {
  // When the scope is done, decrement the numLends for every handle that was
  // lent out.
  for (uint32_t index : callScopes_.back().lentHandles) {
    ComponentResourceHandle* handle = handles_.get(index);
    MOZ_ASSERT(handle && handle->numLends > 0);
    handle->numLends--;
  }
  for (JSObject* obj : callScopes_.back().lentObjects) {
    auto& resource = obj->as<WasmComponentResourceObject>();
    MOZ_ASSERT(resource.lendCount() > 0);
    resource.setLendCount(resource.lendCount() - 1);
  }

  callScopes_.popBack();
}

void ComponentInstance::popCallScopesTo(size_t depth) {
  while (callScopes_.length() > depth) {
    popCallScope();
  }
}

void ComponentResourceHandle::trace(JSTracer* trc) {
  TraceEdge(trc, &hostValue, "component resource handle host value");
}

bool ComponentHandleTable::add(ComponentResourceHandle&& handle,
                               uint32_t* index) {
  if (!free_.empty()) {
    *index = free_.popCopy();
    entries_[*index] = std::move(handle);
    return true;
  }

  if (entries_.length() > MaxLength) {
    *index = 0;
    return true;
  }

  // Always ensure 'free_' has enough capacity for all 'entries_' so that in
  // the worst case they are all freed, the freeing is infallible.
  // TODO(wasm-cm): is this the right trade off?
  if (!free_.reserve(entries_.length())) {
    return false;
  }

  *index = entries_.length();
  return entries_.append(std::move(handle));
}

ComponentResourceHandle* ComponentHandleTable::get(uint32_t index) {
  if (index == 0 || index >= entries_.length() || entries_[index].isFree()) {
    return nullptr;
  }
  return &entries_[index];
}

void ComponentHandleTable::remove(uint32_t index) {
  MOZ_ASSERT(get(index));
  entries_[index] = ComponentResourceHandle();
  // `add` ensures that this is infallible.
  free_.infallibleAppend(index);
}

// The JS-API's "find an accessor".
[[nodiscard]] static bool FindAccessor(JSContext* cx, HandleObject target,
                                       HandleId key, bool getter,
                                       MutableHandleValue result) {
  RootedObject obj(cx, target);
  Rooted<mozilla::Maybe<PropertyDescriptor>> desc(cx);
  while (obj) {
    if (!GetOwnPropertyDescriptor(cx, obj, key, &desc)) {
      return false;
    }
    if (desc.isSome()) {
      if (!desc->isAccessorDescriptor()) {
        result.setUndefined();
        return true;
      }
      if (JSObject* accessor = getter ? desc->getter() : desc->setter()) {
        result.setObject(*accessor);
      } else {
        result.setUndefined();
      }
      return true;
    }
    if (!GetPrototype(cx, obj, &obj)) {
      return false;
    }
  }
  result.setUndefined();
  return true;
}

// The specifier that a builtin is resolved from, which is an import's
// external-id if it has one.
static std::string_view BuiltinSpecifier(const ComponentName& name) {
  mozilla::Span<const char> bytes =
      name.externalID ? name.externalID->utf8Bytes() : name.name.utf8Bytes();
  return std::string_view(bytes.data(), bytes.size());
}

// If `name` is `wasm:js/global/*` and the builtin is enabled, then return the
// substring for the path portion (including the initial '/', if any).
static mozilla::Maybe<std::string_view> JSGlobalBuiltinPath(
    const Component& component, const ComponentName& name) {
  if (!component.builtins().jsGlobal) {
    return mozilla::Nothing();
  }

  static constexpr std::string_view JSGlobal = "wasm:js/global";
  std::string_view specifier = BuiltinSpecifier(name);
  if (!specifier.starts_with(JSGlobal)) {
    return mozilla::Nothing();
  }

  std::string_view path = specifier.substr(JSGlobal.size());
  if (!path.empty() && !path.starts_with('/')) {
    return mozilla::Nothing();
  }
  return mozilla::Some(path);
}

// The JS-API's "resolve a js global builtin", for the projections `path`.
[[nodiscard]] static bool ResolveJSGlobalBuiltin(JSContext* cx,
                                                 JSObject* global,
                                                 std::string_view path,
                                                 MutableHandleValue result) {
  result.setObject(*global);

  // Perform a get for each '/'-prefixed path segment, which may be empty.
  RootedObject obj(cx);
  RootedId id(cx);
  while (!path.empty()) {
    path.remove_prefix(1);
    std::string_view projection = path.substr(0, path.find('/'));
    path.remove_prefix(projection.size());

    // Fail if the current path segment matched not an object.
    if (!result.isObject()) {
      ReportNotObject(cx, result);
      return false;
    }
    obj = &result.toObject();

    // Get the next path segment.
    JSAtom* atom = AtomizeUTF8Chars(cx, projection.data(), projection.length());
    if (!atom) {
      return false;
    }
    id = AtomToId(atom);
    if (!GetProperty(cx, obj, obj, id, result)) {
      return false;
    }
  }
  return true;
}

// Whether an import is `wasm:js/callbacks` and the builtin is enabled.
//
// https://github.com/WebAssembly/component-model/blob/main/design/mvp/Web-Preview-Conventions.md
static bool IsJSCallbacksBuiltin(const Component& component,
                                 const ComponentName& name,
                                 const ComponentExternDesc& desc) {
  return component.builtins().jsCallbacks &&
         desc.sort() == ComponentSort::Instance &&
         BuiltinSpecifier(name) == "wasm:js/callbacks";
}

// Whether an import is `wasm:js/cast` and the builtin is enabled.
static bool IsJSCastBuiltin(const Component& component,
                            const ComponentName& name,
                            const ComponentExternDesc& desc) {
  return component.builtins().jsCast &&
         desc.sort() == ComponentSort::Instance &&
         BuiltinSpecifier(name) == "wasm:js/cast";
}

// Whether reading the imports reads anything from the imports object.
static bool NeedsImportsObject(const Component& component) {
  for (const ComponentImport& imp : component.imports()) {
    const ComponentExternDesc& desc = imp.externDesc();
    if (desc.sort() == ComponentSort::Type) {
      // We don't read anything for non-resource type imports.
      if (desc.asType().isAnyResource()) {
        return true;
      }
      continue;
    }

    // Builtins are provided (if enabled).
    if (JSGlobalBuiltinPath(component, imp.name()).isNothing() &&
        !IsJSCallbacksBuiltin(component, imp.name(), desc) &&
        !IsJSCastBuiltin(component, imp.name(), desc)) {
      return true;
    }
  }
  return false;
}

// Wraps a callable so that the first argument becomes the receiver. This uses
// the Function.prototype.call.bind trick that we have fast paths for.
//
// See "Wasm Function.prototype.call.bind optimization" in WasmInstance.cpp.
static JSObject* WrapHostResourceMethod(JSContext* cx, HandleObject method) {
  // Function.prototype.call could have been replaced by content, so make a
  // fresh version.
  RootedObject call(
      cx, NewNativeFunction(cx, fun_call, 1, cx->names().call.toHandle()));
  if (!call) {
    return nullptr;
  }

  // Bind the 'method' to 'Function.prototype.call'. This creates a function
  // that when called will invoke 'method' with the first param as the receiver
  // and the rest as params.
  RootedValue boundThis(cx, ObjectValue(*method));
  return BoundFunctionObject::functionBindImpl(
      cx, call, boundThis.address(), /*argc=*/1, /*maybeBound=*/nullptr);
}

static constexpr size_t HostResourceConstructorSlot_Ctor = 0;

// The wrapper function for 'WrapHostResourceConstructor'.
static bool HostResourceConstructor(JSContext* cx, unsigned argc, Value* vp) {
  CallArgs args = CallArgsFromVp(argc, vp);
  RootedValue ctor(cx, args.callee().as<JSFunction>().getExtendedSlot(
                           HostResourceConstructorSlot_Ctor));
  ConstructArgs ctorArgs(cx);
  if (!FillArgumentsFromArraylike(cx, ctorArgs, args)) {
    return false;
  }
  RootedObject result(cx);
  if (!Construct(cx, ctor, ctorArgs, ctor, &result)) {
    return false;
  }
  args.rval().setObject(*result);
  return true;
}

// Wraps a constructor function so that calls become constructs and the
// constructed value is returned as a result.
//
// This is needed because otherwise wasm imports call functions by default and
// constructors will fail this way.
//
// TODO(wasm-cm): Make this wrapper faster, like WrapHostResourceMethod.
static JSObject* WrapHostResourceConstructor(JSContext* cx, HandleObject ctor) {
  JSFunction* wrapper =
      NewNativeFunction(cx, HostResourceConstructor, 0, nullptr,
                        gc::AllocKind::FUNCTION_EXTENDED);
  if (!wrapper) {
    return nullptr;
  }
  wrapper->initExtendedSlot(HostResourceConstructorSlot_Ctor,
                            ObjectValue(*ctor));
  return wrapper;
}

static bool ReportBadImportType(JSContext* cx, Handle<JSAtom*> name,
                                const char* expected) {
  UniqueChars nameChars = AtomToPrintableString(cx, name);
  if (nameChars) {
    JS_ReportErrorNumberUTF8(cx, GetErrorMessage, nullptr,
                             JSMSG_WASM_BAD_IMPORT_TYPE, nameChars.get(),
                             expected);
  }
  return false;
}

enum GuestResourceClassSlots {
  GuestResourceClassSlot_Instance,
  GuestResourceClassSlot_ResourceType,
};

static ComponentInstance& GuestResourceClassComponentInstance(
    const JSFunction& resourceClass) {
  return resourceClass.getExtendedSlot(GuestResourceClassSlot_Instance)
      .toObject()
      .as<WasmComponentInstanceObject>()
      .instance();
}

static RuntimeResourceTypeIndex GuestResourceClassType(
    const JSFunction& resourceClass) {
  int32_t rt =
      resourceClass.getExtendedSlot(GuestResourceClassSlot_ResourceType)
          .toInt32();
  return RuntimeResourceTypeIndex(uint32_t(rt));
}

// A guest resource class's [[Construct]] behavior. Calls the exported wasm
// [constructor] function.
static bool GuestResourceClassConstruct(JSContext* cx, unsigned argc,
                                        Value* vp) {
  CallArgs args = CallArgsFromVp(argc, vp);

  // Must be constructed, not called.
  if (!args.isConstructing()) {
    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                              JSMSG_CANT_CALL_CLASS_CONSTRUCTOR);
    return false;
  }

  RootedFunction resourceClass(cx, &args.callee().as<JSFunction>());
  const ComponentGuestResourceClass& guestClass =
      GuestResourceClassComponentInstance(*resourceClass)
          .guestResourceClass(GuestResourceClassType(*resourceClass));

  // Find the wasm [constructor] function, if any.
  RootedValue ctor(cx, ObjectOrNullValue(guestClass.ctorFunc));
  if (ctor.isNull()) {
    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                              JSMSG_WASM_COMPONENT_NO_CONSTRUCTOR);
    return false;
  }

  // Handle being subclassed by setting the prototype to the 'new.target'
  // prototype.
  RootedObject newTarget(cx, &args.newTarget().toObject());
  RootedObject overriddenProto(cx);
  if (newTarget != resourceClass) {
    RootedValue protoValue(cx);
    if (!GetProperty(cx, newTarget, newTarget, cx->names().prototype,
                     &protoValue)) {
      return false;
    }
    if (protoValue.isObject()) {
      overriddenProto = &protoValue.toObject();
    }
  }

  // Call the lifted wasm [constructor] function, and forward the returned
  // guest resource object.
  InvokeArgs ctorArgs(cx);
  if (!ctorArgs.init(cx, args.length())) {
    return false;
  }
  for (size_t i = 0; i < args.length(); i++) {
    ctorArgs[i].set(args[i]);
  }
  if (!Call(cx, ctor, UndefinedHandleValue, ctorArgs, args.rval())) {
    return false;
  }

  // If we have the default prototype, then we're done.
  if (!overriddenProto) {
    return true;
  }

  // Otherwise we must set it.
  RootedObject resource(cx, &args.rval().toObject());
  MOZ_ASSERT(resource->is<WasmComponentResourceObject>());
  return SetPrototype(cx, resource, overriddenProto);
}

static bool IsGuestResourceClass(const JSObject& obj) {
  return obj.is<JSFunction>() &&
         obj.as<JSFunction>().maybeNative() == GuestResourceClassConstruct;
}

// The guest resource finalization callback. Drops the resource and runs the
// destructor.
static bool GuestResourceCleanup(JSContext* cx, unsigned argc, Value* vp) {
  CallArgs args = CallArgsFromVp(argc, vp);
  JSFunction& resourceClass = args.callee()
                                  .as<JSFunction>()
                                  .getExtendedSlot(0)
                                  .toObject()
                                  .as<JSFunction>();
  ComponentInstance& instance =
      GuestResourceClassComponentInstance(resourceClass);
  args.rval().setUndefined();

  // Skip guest resources if the underlying component trapped.
  if (instance.trapped()) {
    return true;
  }
  return instance.dropGuestResource(cx, GuestResourceClassType(resourceClass),
                                    args.get(0).toInt32());
}

WasmComponentResourceObject* ComponentInstance::createGuestResource(
    JSContext* cx, RuntimeResourceTypeIndex rt, int32_t rep) {
  const ComponentGuestResourceClass& guestClass =
      guestResourceClasses_[rt.index];
  RootedObject classObj(cx, guestClass.classObj);
  RootedObject proto(cx, guestClass.prototype);

  // Create a guest resource object wrapping 'rep'.
  Rooted<WasmComponentResourceObject*> resource(
      cx, WasmComponentResourceObject::create(cx, classObj, proto, rep));
  if (!resource) {
    return nullptr;
  }

  // Register in the finalization registry, if needed.
  if (guestClass.registry) {
    Rooted<FinalizationRegistryObject*> registry(
        cx, &guestClass.registry->as<FinalizationRegistryObject>());
    RootedValue target(cx, ObjectValue(*resource));
    RootedValue heldValue(cx, Int32Value(rep));
    if (!FinalizationRegistryObject::registerTarget(cx, registry, target,
                                                    heldValue, target)) {
      return nullptr;
    }
  }
  return resource;
}

void ComponentInstance::detachGuestResource(
    RuntimeResourceTypeIndex rt,
    Handle<WasmComponentResourceObject*> resource) {
  MOZ_ASSERT(resource->hasRep() && resource->lendCount() == 0);

  // Detach the rep from the object.
  resource->clearRep();

  // Unregister from the finalization registry, if needed.
  const ComponentGuestResourceClass& guestClass =
      guestResourceClasses_[rt.index];
  if (guestClass.registry) {
    Rooted<FinalizationRegistryObject*> registry(
        cx_, &guestClass.registry->as<FinalizationRegistryObject>());
    RootedValue token(cx_, ObjectValue(*resource));
    FinalizationRegistryObject::unregisterTarget(registry, token);
  }
}

bool ComponentInstance::dropGuestResource(JSContext* cx,
                                          RuntimeResourceTypeIndex rt,
                                          int32_t rep) {
  // We can't run the dtor if there has already been a trap. Normally this is
  // guarded by lift adapters, but a dtor is a core wasm function.
  if (trapped_) {
    ReportTrapError(cx, JSMSG_WASM_COMPONENT_TRAPPED);
    return false;
  }

  RootedValue dtor(cx,
                   ObjectOrNullValue(guestResourceClasses_[rt.index].dtorFunc));
  // Skip if the type doesn't have a dtor.
  if (dtor.isNull()) {
    return true;
  }

  // Call the core wasm dtor and pass the rep.
  RootedValue arg(cx, Int32Value(rep));
  RootedValue rval(cx);
  if (!Call(cx, dtor, UndefinedHandleValue, arg, &rval)) {
    trapped_ = true;
    return false;
  }
  return true;
}

enum CallbackConstructorSlots {
  // The guest resource class that implements the callback. This is undefined
  // until the exports object is created. See `setCallbackImplClasses` below.
  CallbackConstructorSlot_ImplClass,
  // The prototype for new callbacks.
  CallbackConstructorSlot_Prototype,
};

enum CallbackSlots {
  // The guest resource object that implements the callback.
  CallbackSlot_Impl,
  // The `call` method of the guest resource object.
  CallbackSlot_Func,
  // The callback constructor that created this callback, for brand checks.
  CallbackSlot_Constructor,
};

// The JS native for a callback. Forwards to the `call` method of the guest
// resource object.
static bool CallCallback(JSContext* cx, unsigned argc, Value* vp) {
  CallArgs args = CallArgsFromVp(argc, vp);
  JSFunction& callee = args.callee().as<JSFunction>();
  RootedValue impl(cx, callee.getExtendedSlot(CallbackSlot_Impl));
  RootedValue func(cx, callee.getExtendedSlot(CallbackSlot_Func));
  InvokeArgs funcArgs(cx);
  if (!FillArgumentsFromArraylike(cx, funcArgs, args)) {
    return false;
  }
  return Call(cx, func, impl, funcArgs, args.rval());
}

// A callback constructor's [[Construct]] behavior. Constructs the callback
// impl class, and wraps it in a function.
static bool CallbackConstructorConstruct(JSContext* cx, unsigned argc,
                                         Value* vp) {
  CallArgs args = CallArgsFromVp(argc, vp);

  // Must be constructed, not called.
  if (!args.isConstructing()) {
    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                              JSMSG_CANT_CALL_CLASS_CONSTRUCTOR);
    return false;
  }

  // Check if we have the callback impl class linked.
  RootedFunction callee(cx, &args.callee().as<JSFunction>());
  RootedValue implClass(
      cx, callee->getExtendedSlot(CallbackConstructorSlot_ImplClass));
  if (implClass.isUndefined()) {
    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                              JSMSG_WASM_COMPONENT_CALLBACK_TOO_EARLY);
    return false;
  }

  // Construct the guest resource.
  ConstructArgs implArgs(cx);
  if (!FillArgumentsFromArraylike(cx, implArgs, args)) {
    return false;
  }
  RootedObject impl(cx);
  if (!Construct(cx, implClass, implArgs, implClass, &impl)) {
    return false;
  }

  // Get the `call` method.
  RootedValue func(cx);
  if (!GetProperty(cx, impl, impl, cx->names().call, &func)) {
    return false;
  }

  // Create the callback function.
  RootedObject proto(
      cx,
      &callee->getExtendedSlot(CallbackConstructorSlot_Prototype).toObject());
  JSFunction* callback = NewFunctionWithProto(
      cx, CallCallback, 0, FunctionFlags::NATIVE_FUN, nullptr, nullptr, proto,
      gc::AllocKind::FUNCTION_EXTENDED);
  if (!callback) {
    return false;
  }
  callback->initExtendedSlot(CallbackSlot_Impl, ObjectValue(*impl));
  callback->initExtendedSlot(CallbackSlot_Func, func);
  callback->initExtendedSlot(CallbackSlot_Constructor, ObjectValue(*callee));
  args.rval().setObject(*callback);
  return true;
}

// Create the JS callback constructor for a resource type in
// `wasm:js/callbacks`. The callback impl class needs to be attached
// separately after instantiation finishes.
static JSFunction* CreateCallbackConstructor(JSContext* cx,
                                             Handle<JSAtom*> name) {
  // Create the JS constructor.
  RootedFunction ctor(
      cx, NewNativeConstructor(cx, CallbackConstructorConstruct, 1, name,
                               gc::AllocKind::FUNCTION_EXTENDED));
  if (!ctor) {
    return nullptr;
  }

  // Create the prototype object. Constructors by default inherit just from
  // Object.prototype, but callbacks should be functions, so inherit from
  // Function.prototype.
  RootedObject proto(cx, NewPlainObjectWithProto(
                             cx, cx->global()->getFunctionPrototypeHandle()));
  if (!proto) {
    return nullptr;
  }

  // Link the prototype and constructor to each other.
  RootedValue protoValue(cx, ObjectValue(*proto));
  RootedValue ctorValue(cx, ObjectValue(*ctor));
  if (!DefineDataProperty(cx, ctor, cx->names().prototype, protoValue,
                          JSPROP_PERMANENT | JSPROP_READONLY) ||
      !DefineDataProperty(cx, proto, cx->names().constructor, ctorValue, 0)) {
    return nullptr;
  }
  ctor->initExtendedSlot(CallbackConstructorSlot_Prototype, protoValue);
  return ctor;
}

static bool ReportCallbackError(JSContext* cx, unsigned errorNumber,
                                mozilla::Span<const char> label) {
  UniqueChars chars = DuplicateString(cx, label.data(), label.size());
  if (chars) {
    JS_ReportErrorNumberUTF8(cx, GetErrorMessage, nullptr, errorNumber,
                             chars.get());
  }
  return false;
}

// Find the function export named `prefix` + `label` + `suffix`, or null if
// there is none.
[[nodiscard]] static bool FindFuncExport(JSContext* cx,
                                         const Component& component,
                                         std::string_view prefix,
                                         mozilla::Span<const char> label,
                                         std::string_view suffix,
                                         const ComponentExport** result) {
  mozilla::Vector<char, 64, SystemAllocPolicy> name;
  if (!name.append(prefix.data(), prefix.size()) ||
      !name.append(label.data(), label.size()) ||
      !name.append(suffix.data(), suffix.size())) {
    ReportOutOfMemory(cx);
    return false;
  }
  mozilla::Span<const char> nameSpan(name.begin(), name.length());

  *result = nullptr;
  if (component.hasExportWithName(nameSpan)) {
    const ComponentExport& exp = component.getExportByName(nameSpan);
    if (exp.externDesc().sort() == ComponentSort::Func) {
      *result = &exp;
    }
  }
  return true;
}

static bool TakesSingleU64(const ComponentFuncType& funcType) {
  return funcType.paramTypes.length() == 1 &&
         funcType.paramTypes[0].kind() == ComponentTypeKind::U64;
}

bool ComponentInstance::readCallbacksImport(
    JSContext* cx, const ComponentInstanceType& instanceType,
    MutableHandleObject result) {
  RootedObject exports(cx, NewPlainObjectWithProto(cx, nullptr));
  if (!exports) {
    return false;
  }

  RootedValue value(cx);
  RootedId exportId(cx);
  ImportScope scope(nullptr, /*resolveBuiltins=*/false);
  for (const ComponentInstanceTypeExport& exp : instanceType.exports()) {
    mozilla::Span<const char> label = exp.name.name.utf8Bytes();

    // Importing a resource type generates a callback with that name.
    if (exp.desc.sort() == ComponentSort::Type &&
        exp.desc.asType().kind() == ComponentTypeKind::SubResource) {
      RuntimeResourceTypeIndex rt =
          component_->runtimeResourceTypeIndex(exp.desc.asType());

      // Disallow a resource type that was already imported from elsewhere.
      // TODO: don't understand
      if (hostResourceCtor(rt)) {
        return ReportCallbackError(cx, JSMSG_WASM_COMPONENT_NOT_A_CALLBACK,
                                   label);
      }

      // Track what resource type the export name refers to.
      if (!scope.resourceTypes.putNew(label, rt)) {
        ReportOutOfMemory(cx);
        return false;
      }

      // The component must export a 'callback impl' resource with the same
      // name as our callback here.
      if (!component_->hasExportWithName(label) ||
          component_->getExportByName(label).externDesc().sort() !=
              ComponentSort::Type ||
          !component_->getExportByName(label)
               .externDesc()
               .asType()
               .isAnyResource()) {
        return ReportCallbackError(cx, JSMSG_WASM_COMPONENT_NO_CALLBACK_IMPL,
                                   label);
      }

      // The callback impl must have a [constructor] and `call` [method].
      const ComponentExport* ctor;
      const ComponentExport* call;
      if (!FindFuncExport(cx, *component_, "[constructor]", label, "", &ctor) ||
          !FindFuncExport(cx, *component_, "[method]", label, ".call", &call)) {
        return false;
      }
      if (!ctor || !call) {
        return ReportCallbackError(cx, JSMSG_WASM_COMPONENT_NO_CALLBACK_IMPL,
                                   label);
      }

      // Create the JS constructor for the resource type.
      Rooted<JSAtom*> jsName(cx,
                             ComponentJSName(cx, exp.name, /*isType=*/true));
      if (!jsName) {
        return false;
      }
      JSFunction* callbackCtor = CreateCallbackConstructor(cx, jsName);
      if (!callbackCtor) {
        return false;
      }
      hostResourceTypes_[rt.index].ctor = callbackCtor;
      hostResourceTypes_[rt.index].brand =
          ComponentHostResourceType::Brand::Callback;
      continue;
    }

    // You can import a [constructor] func for a callback resource type.
    if (exp.desc.sort() == ComponentSort::Func &&
        exp.name.annotations.contains(ComponentNameAnnotation::Constructor)) {
      // The resourceLabel can be used to find the callback impl class.
      mozilla::Span<const char> resourceLabel = exp.name.resourceName();

      // Get the callback impl's constructor.
      const ComponentExport* guestCtor;
      if (!FindFuncExport(cx, *component_, "[constructor]", resourceLabel, "",
                          &guestCtor)) {
        return false;
      }
      MOZ_ASSERT(guestCtor, "checked for the callback's resource type");

      // Ensure the callback and callback impl constructors both take a single
      // u64. It will just be passed through.
      if (!TakesSingleU64(exp.desc.asFunc().asFunc()) ||
          !TakesSingleU64(guestCtor->externDesc().asFunc().asFunc())) {
        return ReportCallbackError(
            cx, JSMSG_WASM_COMPONENT_BAD_CALLBACK_CONSTRUCTOR, resourceLabel);
      }

      // Add the callback's constructor to the instance.
      RootedObject callbackCtor(
          cx, hostResourceCtor(scope.resourceType(resourceLabel)));
      JSObject* wrapped = WrapHostResourceConstructor(cx, callbackCtor);
      if (!wrapped) {
        return false;
      }
      value.setObject(*wrapped);

      JSAtom* exportName = exp.name.name.toAtom(cx);
      if (!exportName) {
        return false;
      }
      exportId = AtomToId(exportName);
      if (!DefineDataProperty(cx, exports, exportId, value)) {
        return false;
      }

      continue;
    }

    // Everything else gets a link failure.
    return ReportCallbackError(cx, JSMSG_WASM_COMPONENT_NOT_A_CALLBACK, label);
  }

  result.set(exports);
  return true;
}

void ComponentInstance::setCallbackImplClasses() {
  for (const ComponentImport& imp : component_->imports()) {
    if (!IsJSCallbacksBuiltin(*component_, imp.name(), imp.externDesc())) {
      continue;
    }

    for (const ComponentInstanceTypeExport& exp :
         imp.externDesc().asInstance().asInstance().exports()) {
      if (exp.desc.sort() != ComponentSort::Type) {
        continue;
      }

      // Now that we've instantiated, we can get the callback impl class.
      RuntimeResourceTypeIndex implType = component_->runtimeResourceTypeIndex(
          component_->getExportByName(exp.name.name.utf8Bytes())
              .externDesc()
              .asType());
      JSObject& callbackImplClass = *guestResourceClass(implType).classObj;

      // Link the callback constructor to the callback impl class.
      JSFunction& callbackCtor =
          hostResourceCtor(
              component_->runtimeResourceTypeIndex(exp.desc.asType()))
              ->as<JSFunction>();
      callbackCtor.setExtendedSlot(CallbackConstructorSlot_ImplClass,
                                   ObjectValue(callbackImplClass));
    }
  }
}

mozilla::Maybe<ComponentJSCastFunc> ComponentInstance::isCastFuncType(
    const ComponentFuncType& funcType) const {
  // The function type must take a single borrow param and have a result.
  if (funcType.paramTypes.length() != 1 ||
      funcType.paramTypes[0].kind() != ComponentTypeKind::Borrow ||
      !funcType.resultType) {
    return mozilla::Nothing();
  }

  // The function's result may be a `result<T, E>`, as long as E is empty.
  ComponentType castToType = *funcType.resultType;
  bool fallible = castToType.kind() == ComponentTypeKind::Result;
  if (fallible) {
    ComponentResultType result = castToType.asResult();
    if (!result.type || result.errorType) {
      return mozilla::Nothing();
    }
    castToType = *result.type;
  }

  // The type we're casting to must be an own.
  if (castToType.kind() != ComponentTypeKind::Own) {
    return mozilla::Nothing();
  }

  ComponentJSCastFunc cast{
      component_->runtimeResourceTypeIndexForHandle(funcType.paramTypes[0]),
      component_->runtimeResourceTypeIndexForHandle(castToType), fallible};

  // Both the `from` and `to` types must be host resource types.
  if (!component().isHostResourceType(cast.from) ||
      !component().isHostResourceType(cast.to)) {
    return mozilla::Nothing();
  }

  return mozilla::Some(cast);
}

bool ComponentInstance::readCastImports(
    JSContext* cx, const ComponentInstanceType& instanceType) const {
  for (const ComponentInstanceTypeExport& exp : instanceType.exports()) {
    // Every export must be a func with a cast function type.
    if (exp.desc.sort() != ComponentSort::Func ||
        !isCastFuncType(exp.desc.asFunc().asFunc())) {
      mozilla::Span<const char> label = exp.name.name.utf8Bytes();
      UniqueChars chars = DuplicateString(cx, label.data(), label.size());
      if (chars) {
        JS_ReportErrorNumberUTF8(cx, GetErrorMessage, nullptr,
                                 JSMSG_WASM_COMPONENT_BAD_CAST_IMPORT,
                                 chars.get());
      }
      return false;
    }
  }
  return true;
}

mozilla::Maybe<ComponentJSCastFunc> ComponentInstance::getImportedCast(
    ComponentItem func, const ComponentFuncType& funcType) const {
  // The func must be an export alias of an instance.
  if (func.kind() != ComponentItem::ItemKind::Alias) {
    return mozilla::Nothing();
  }

  // The instance must be imported.
  ComponentItem instance = component_->instances()[func.aliasInstanceIndex()];
  if (instance.kind() != ComponentItem::ItemKind::Import) {
    return mozilla::Nothing();
  }

  // The import must be from `wasm:js/cast`.
  const ComponentImport& imp = component_->imports()[instance.itemIndex()];
  if (!IsJSCastBuiltin(*component_, imp.name(), imp.externDesc())) {
    return mozilla::Nothing();
  }

  // The function type is validated to be a cast by readCastImports.
  mozilla::Maybe<ComponentJSCastFunc> cast = isCastFuncType(funcType);
  MOZ_ASSERT(cast, "checked by readCastImports");
  return cast;
}

// Checks if we can use the BrandCheckPrototype fast path.
static bool HasDefaultInstanceOf(JSContext* cx, HandleObject ctor,
                                 MutableHandleObject proto) {
  proto.set(nullptr);

  // The `ctor` must be a JS function object.
  if (!ctor->is<JSFunction>()) {
    return true;
  }

  // `ctor.prototype` must not be able to change.
  RootedId prototypeId(cx, NameToId(cx->names().prototype));
  Rooted<mozilla::Maybe<PropertyDescriptor>> desc(cx);
  if (!GetOwnPropertyDescriptor(cx, ctor, prototypeId, &desc)) {
    return false;
  }
  if (desc.isNothing() || !desc->isDataDescriptor() || desc->writable() ||
      desc->configurable() || !desc->value().isObject()) {
    return true;
  }

  // We guard against `HasDefaultHasInstance` at runtime. There's no way to
  // ensure it at link time.
  proto.set(&desc->value().toObject());
  return true;
}

// Whether `instanceof ctor` would use the default Symbol.hasInstance
// from Function.prototype. If so, we can just check for a prototype and skip
// the full InstanceOfOperator.
static bool HasDefaultHasInstance(JSContext* cx, JSObject* ctor) {
  NativeObject* holder;
  PropertyResult hasInstance;
  return LookupPropertyPure(
             cx, ctor, PropertyKey::Symbol(cx->wellKnownSymbols().hasInstance),
             &holder, &hasInstance) &&
         hasInstance.isNativeProperty() &&
         holder == &cx->global()->getPrototype(JSProto_Function);
}

// Fast path `instanceof ctor` when `HasDefaultInstanceOf(ctor)` is true.
static bool BrandCheckPrototype(JSContext* cx,
                                ComponentHostResourceType hostType,
                                HandleValue value, bool* result) {
  // Symbol.hasInstance can be redefined at any time, so check it each time.
  if (!HasDefaultHasInstance(cx, hostType.ctor)) {
    RootedObject ctor(cx, hostType.ctor);
    return InstanceofOperator(cx, ctor, value, result);
  }

  *result = false;
  if (!value.isObject()) {
    return true;
  }

  // Walk as much of the prototype chain as we can without side effects.
  JSObject* obj = &value.toObject();
  while (obj->hasStaticPrototype()) {
    obj = obj->staticPrototype();
    if (!obj) {
      return true;
    }
    if (obj == hostType.proto) {
      *result = true;
      return true;
    }
  }

  // We found a proxy, use the generic path for the rest of the chain.
  RootedObject proto(cx, hostType.proto);
  return IsPrototypeOf(cx, proto, obj, result);
}

bool ComponentInstance::setHostResourceCtor(JSContext* cx,
                                            RuntimeResourceTypeIndex rt,
                                            HandleObject ctor) {
  RootedObject proto(cx);
  if (!HasDefaultInstanceOf(cx, ctor, &proto)) {
    return false;
  }
  ComponentHostResourceType& hostType = hostResourceTypes_[rt.index];
  hostType.ctor = ctor;
  hostType.proto = proto;
  hostType.brand = proto ? ComponentHostResourceType::Brand::Prototype
                         : ComponentHostResourceType::Brand::Instanceof;
  return true;
}

bool ComponentInstance::isHostResource(JSContext* cx,
                                       RuntimeResourceTypeIndex rt,
                                       HandleValue value, bool* result) const {
  using Brand = ComponentHostResourceType::Brand;

  const ComponentHostResourceType& hostType = hostResourceTypes_[rt.index];
  MOZ_ASSERT(hostType.ctor);
  switch (hostType.brand) {
    case Brand::Prototype:
      return BrandCheckPrototype(cx, hostType, value, result);
    case Brand::Callback: {
      *result = IsNativeFunction(value, CallCallback) &&
                &value.toObject()
                        .as<JSFunction>()
                        .getExtendedSlot(CallbackSlot_Constructor)
                        .toObject() == hostType.ctor;
      return true;
    }
    case Brand::Instanceof: {
      RootedObject ctor(cx, hostType.ctor);
      return InstanceofOperator(cx, ctor, value, result);
    }
  }
  MOZ_CRASH("unexpected brand");
}

bool ComponentInstance::isGuestResource(RuntimeResourceTypeIndex rt,
                                        HandleValue value) const {
  return value.isObject() &&
         value.toObject().is<WasmComponentResourceObject>() &&
         &value.toObject().as<WasmComponentResourceObject>().resourceClass() ==
             guestResourceClass(rt).classObj;
}

bool ComponentInstance::readImports(JSContext* cx,
                                    ComponentInstantiation& instantiation,
                                    HandleObject importObj) {
  if (!importObj && NeedsImportsObject(*component_)) {
    JS_ReportErrorNumberUTF8(cx, GetErrorMessage, nullptr,
                             JSMSG_WASM_BAD_IMPORT_ARG);
    return false;
  }

  JS::RootedVector<JSObject*>& importValues = instantiation.importValues;
  size_t numResourceTypes = component_->runtimeResourceTypes().length();
  if (!importValues.resize(component_->imports().length()) ||
      !hostResourceTypes_.resize(numResourceTypes) ||
      !guestResourceClasses_.resize(numResourceTypes)) {
    ReportOutOfMemory(cx);
    return false;
  }

  ImportScope scope(importObj, /*resolveBuiltins=*/true);
  for (size_t i = 0; i < component_->imports().length(); i++) {
    const ComponentImport& imp = component_->imports()[i];
    if (!readImport(cx, scope, imp.name(), imp.externDesc(), importValues[i])) {
      return false;
    }
  }
  return true;
}

bool ComponentInstance::readImport(JSContext* cx, ImportScope& scope,
                                   const ComponentName& name,
                                   const ComponentExternDesc& desc,
                                   MutableHandleObject result) {
  using Annot = ComponentNameAnnotation;

  // This can recurse if there are nested instances.
  AutoCheckRecursionLimit recursion(cx);
  if (!recursion.check(cx)) {
    return false;
  }

  result.set(nullptr);

  if (scope.resolveBuiltins && IsJSCallbacksBuiltin(*component_, name, desc)) {
    return readCallbacksImport(cx, desc.asInstance().asInstance(), result);
  }
  if (scope.resolveBuiltins && IsJSCastBuiltin(*component_, name, desc)) {
    return readCastImports(cx, desc.asInstance().asInstance());
  }

  Rooted<JSAtom*> jsName(
      cx, ComponentJSName(cx, name, desc.sort() == ComponentSort::Type));
  if (!jsName) {
    return false;
  }
  RootedId nameId(cx, AtomToId(jsName));
  RootedValue value(cx);
  mozilla::Maybe<std::string_view> jsGlobalPath;
  if (scope.resolveBuiltins) {
    jsGlobalPath = JSGlobalBuiltinPath(*component_, name);
  }

  // Reads the named value from `object`, or from the global for
  // `wasm:js/global`.
  auto readValue = [&](HandleObject object) {
    if (jsGlobalPath) {
      return ResolveJSGlobalBuiltin(cx, realm_->maybeGlobal(), *jsGlobalPath,
                                    &value);
    }
    return GetProperty(cx, object, object, nameId, &value);
  };

  switch (desc.sort()) {
    case js::wasm::ComponentSort::Type: {
      ComponentType type = desc.asType();

      // Only read a type import if it's a resource type.
      if (type.kind() != ComponentTypeKind::SubResource) {
        return true;
      }
      RuntimeResourceTypeIndex rt = component_->runtimeResourceTypeIndex(type);

      // Track what resource type the import name refers to.
      if (!scope.resourceTypes.putNew(name.name.utf8Bytes(), rt)) {
        ReportOutOfMemory(cx);
        return false;
      }

      // Check if we've already read an import. This can happen with multiple
      // type imports that are 'eq' bound.
      if (hostResourceCtor(rt)) {
        return true;
      }

      if (!readValue(scope.object)) {
        return false;
      }

      // This should be a callable constructor.
      if (!IsCallable(value)) {
        return ReportBadImportType(cx, jsName, "constructor");
      }

      RootedObject ctor(cx, &value.toObject());
      if (IsGuestResourceClass(*ctor)) {
        JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                  JSMSG_WASM_COMPONENT_RESOURCE_CLASS_IMPORT);
        return false;
      }
      return setHostResourceCtor(cx, rt, ctor);
    }
    case ComponentSort::Instance: {
      if (!readValue(scope.object)) {
        return false;
      }

      // Instance imports must be an object.
      if (!value.isObject()) {
        return ReportBadImportType(cx, jsName, "Object");
      }

      // Read the instance type's exports from the provided value and write them
      // to a 'validated' instance object that is keyed by their component-level
      // export names (which are strongly-unique and untouched by camelCase or
      // external-id). Export aliases read from these objects.
      RootedObject importedInstanceObj(cx, &value.toObject());
      RootedObject validatedInstanceObj(cx,
                                        NewPlainObjectWithProto(cx, nullptr));
      if (!validatedInstanceObj) {
        return false;
      }

      // The imported instance is read in a fresh scope that doesn't get
      // builtins and tracks its own resource types.
      ImportScope instanceScope(importedInstanceObj,
                                /*resolveBuiltins=*/false);

      RootedObject exportObj(cx);
      RootedValue exportValue(cx);
      RootedId exportId(cx);
      for (const ComponentInstanceTypeExport& exp :
           desc.asInstance().asInstance().exports()) {
        // Get the instance's exported value by doing "read the import" on the
        // imported instance.
        if (!readImport(cx, instanceScope, exp.name, exp.desc, &exportObj)) {
          return false;
        }

        // Type exports have no value: structural types need nothing, and
        // resource types were recorded by "read the import" above.
        if (exp.desc.sort() == ComponentSort::Type) {
          continue;
        }

        // Store the export using the literal component name (e.g.
        // '[method]R.method') which is guaranteed to be unique. Using JSName
        // applies 'external-id' which can lead to collisions.
        JSAtom* exportName = exp.name.name.toAtom(cx);
        if (!exportName) {
          return false;
        }
        exportId = AtomToId(exportName);
        exportValue = ObjectOrNullValue(exportObj);
        if (!DefineDataProperty(cx, validatedInstanceObj, exportId,
                                exportValue)) {
          return false;
        }
      }
      result.set(validatedInstanceObj);
      return true;
    }
    case ComponentSort::Func: {
      ComponentNameAnnotations annots = name.annotations;
      bool isConstructor = annots.contains(Annot::Constructor);
      bool isMethod = annots.contains(Annot::Method);
      bool isStatic = annots.contains(Annot::Static);
      bool isGetter = annots.contains(Annot::Get);
      bool isSetter = annots.contains(Annot::Set);

      // If this is a constructor, static, or method, then we lookup on the
      // constructor or prototype that the resource type was imported with.
      RootedObject lookupTarget(cx, scope.object);
      if (isConstructor || isMethod || isStatic) {
        lookupTarget =
            hostResourceCtor(scope.resourceType(name.resourceName()));
        MOZ_ASSERT(lookupTarget);

        if (isMethod) {
          RootedValue proto(cx);
          if (!GetProperty(cx, lookupTarget, lookupTarget,
                           cx->names().prototype, &proto)) {
            return false;
          }
          if (!proto.isObject()) {
            return ReportBadImportType(cx, jsName, "method of a class");
          }
          lookupTarget = &proto.toObject();
        }
      }

      if (isConstructor) {
        value.setObject(*lookupTarget);
      } else if (isGetter || isSetter) {
        if (!FindAccessor(cx, lookupTarget, nameId, isGetter, &value)) {
          return false;
        }
      } else if (!readValue(lookupTarget)) {
        return false;
      }

      // If the import isn't callable, return null and the import will trap
      // if called.
      bool canCall = isConstructor ? IsConstructor(value) : IsCallable(value);
      if (!canCall) {
        return true;
      }

      RootedObject callable(cx, &value.toObject());
      if (isConstructor) {
        result.set(WrapHostResourceConstructor(cx, callable));
      } else if (isMethod) {
        result.set(WrapHostResourceMethod(cx, callable));
      } else {
        result.set(callable);
      }
      return !!result;
    }
    default: {
      MOZ_CRASH("NYI");
    }
  }
}

// Gets a named property from a plain object. The actual GetProperty call is
// expected to be infallible due to previous validation.
[[nodiscard]] static bool GetValidatedNamedPropertyFromObject(
    JSContext* cx, HandleObject obj, const CacheableName& name,
    MutableHandleValue exportVal) {
  JSAtom* atom = name.toAtom(cx);
  if (!atom) {
    return false;
  }
  RootedId id(cx, AtomToId(atom));
  MOZ_RELEASE_ASSERT(JS_GetPropertyById(cx, obj, id, exportVal));
  return true;
}

bool ComponentInstance::getImportedValue(JSContext* cx,
                                         ComponentInstantiation& instantiation,
                                         ComponentItem item,
                                         MutableHandleObject result) {
  // If the item is a direct import, then we're done.
  if (item.kind() == ComponentItem::ItemKind::Import) {
    result.set(instantiation.importValues[item.itemIndex()]);
    return true;
  }

  // Otherwise, follow an export alias to read from an imported instance.
  MOZ_RELEASE_ASSERT(item.kind() == ComponentItem::ItemKind::Alias &&
                     item.aliasKind() == ComponentAliasKind::Export);
  RootedObject instance(cx);
  if (!getInstanceValue(cx, instantiation, item.aliasInstanceIndex(),
                        &instance)) {
    return false;
  }

  // Get the export name this export alias used.
  const CacheableName& exportName = component_->exportAliasName(item);

  // Imported instances are converted to null-proto objects with keys equal to
  // the literal component export name.
  RootedValue value(cx);
  if (!GetValidatedNamedPropertyFromObject(cx, instance, exportName, &value)) {
    return false;
  }
  result.set(value.toObjectOrNull());
  return true;
}

bool ComponentInstance::getInstanceValue(JSContext* cx,
                                         ComponentInstantiation& instantiation,
                                         uint32_t instanceIndex,
                                         MutableHandleObject result) {
  // This can recurse through getImportedValues below.
  AutoCheckRecursionLimit recursion(cx);
  if (!recursion.check(cx)) {
    return false;
  }

  // If we have found this instance before, return it.
  JS::RootedVector<JSObject*>& instanceValues = instantiation.instanceValues;
  if (instanceValues[instanceIndex]) {
    result.set(instanceValues[instanceIndex]);
    return true;
  }

  // Otherwise, lazily find the imported instance.
  // TODO(wasm-cm): Defined instances.
  if (!getImportedValue(cx, instantiation,
                        component_->instances()[instanceIndex], result)) {
    return false;
  }
  MOZ_ASSERT(result);

  // Memoize this for later.
  instanceValues[instanceIndex].set(result);
  return true;
}

[[nodiscard]] static bool GenerateDummyLoweredFunc(
    JSContext* cx, SharedTypeDef funcTypeDef, MutableHandleValue funcObject) {
  // Compile a new module containing just the single function
  SharedCompileArgs compileArgs = CompileArgs::buildAndReport(
      cx, ScriptedCaller::selfHosted(cx), FeatureOptions());
  if (!compileArgs) {
    return false;
  }

  MutableModuleMetadata moduleMeta = js_new<ModuleMetadata>();
  if (!moduleMeta || !moduleMeta->init(*compileArgs)) {
    ReportOutOfMemory(cx);
    return false;
  }
  MutableCodeMetadata codeMeta = moduleMeta->codeMeta;

  CompilerEnvironment compilerEnv(
      CompileMode::Once,
      BaselineAvailable(cx) ? Tier::Baseline : Tier::Optimized,
      DebugEnabled::False);
  compilerEnv.computeParameters();

  MOZ_RELEASE_ASSERT(funcTypeDef->recGroup().numTypes() == 1);
  if (!codeMeta->types->addRecGroup(&funcTypeDef->recGroup())) {
    ReportOutOfMemory(cx);
    return false;
  }
  if (!moduleMeta->addDefinedFuncWithType(
          /*funcTypeIndex=*/0,
          /*declareForRef=*/true,
          /*optionalExportedName=*/mozilla::Some(CacheableName()))) {
    ReportOutOfMemory(cx);
    return false;
  }

  if (!moduleMeta->prepareForCompile(compilerEnv.mode())) {
    ReportOutOfMemory(cx);
    return false;
  }

  ModuleGenerator mg(*codeMeta, compilerEnv, compilerEnv.initialState(),
                     nullptr, nullptr, nullptr);
  if (!mg.initializeCompleteTier()) {
    ReportOutOfMemory(cx);
    return false;
  }

  Bytes bytecode;
  Encoder encoder(bytecode, *codeMeta->types);
  if (!encoder.writeVarU32(0)) {  // locals
    return false;
  }
  if (!encoder.writeOp(Op::Unreachable) || !encoder.writeOp(Op::End)) {
    ReportOutOfMemory(cx);
    return false;
  }
  if (!mg.compileFuncDef(/*funcIndex=*/0, CallSite::FIRST_VALID_BYTECODE_OFFSET,
                         bytecode.begin(),
                         bytecode.begin() + bytecode.length())) {
    ReportOutOfMemory(cx);
    return false;
  }

  if (!mg.finishFuncDefs()) {
    ReportOutOfMemory(cx);
    return false;
  }

  SharedModule m = mg.finishModule(BytecodeBufferOrSource(), *moduleMeta,
                                   /*maybeCompleteTier2Listener=*/nullptr);
  if (!m) {
    ReportOutOfMemory(cx);
    return false;
  }

  // Instantiate the module and extract the function
  Rooted<WasmInstanceObject*> instanceObj(cx);
  Rooted<ImportValues> imports(cx);
  if (!m->instantiate(cx, imports.get(), nullptr, &instanceObj)) {
    return false;
  }
  RootedFunction exportedFunc(cx);
  if (!instanceObj->instance().getExportedFunction(cx, /*funcIndex=*/0,
                                                   &exportedFunc)) {
    return false;
  }
  funcObject.setObject(*exportedFunc);

  return true;
}

bool ComponentInstance::getCanonOptValues(JSContext* cx,
                                          ComponentInstantiation& instantiation,
                                          const ComponentCanonOpts& opts,
                                          ComponentCanonOptValues* values) {
  values->stringEncoding = opts.stringEncoding;

  RootedValue value(cx);
  if (opts.memoryIndex) {
    if (!getCoreItemJSValue(
            cx, instantiation,
            ComponentSortIndex(ComponentSort::CoreMemory, *opts.memoryIndex),
            &value)) {
      return false;
    }
    values->memory = &value.toObject().as<WasmMemoryObject>();
  }
  if (opts.reallocIndex) {
    if (!getCoreItemJSValue(
            cx, instantiation,
            ComponentSortIndex(ComponentSort::CoreFunction, *opts.reallocIndex),
            &value)) {
      return false;
    }
    values->realloc = &value.toObject().as<JSFunction>();
  }
  if (opts.postReturnIndex) {
    if (!getCoreItemJSValue(cx, instantiation,
                            ComponentSortIndex(ComponentSort::CoreFunction,
                                               *opts.postReturnIndex),
                            &value)) {
      return false;
    }
    values->postReturn = &value.toObject().as<JSFunction>();
  }
  return true;
}

bool ComponentInstance::getLoweredFunc(JSContext* cx,
                                       ComponentInstantiation& instantiation,
                                       uint32_t coreFuncIndex,
                                       const ComponentLoweredFuncDesc& lowered,
                                       MutableHandleValue val) {
  // Only lower a function once.
  JS::RootedVector<JSObject*>& loweredFuncs = instantiation.loweredFuncs;
  if (loweredFuncs[coreFuncIndex]) {
    val.setObject(*loweredFuncs[coreFuncIndex]);
    return true;
  }

  const TypeDef& coreFuncType = component_->getTypeForCoreFunc(coreFuncIndex);
  ComponentItem func = component_->funcs()[lowered.funcIndex];
  if (func.kind() != ComponentItem::ItemKind::Import &&
      func.kind() != ComponentItem::ItemKind::Alias) {
    // TODO(wasm-cm): Lowering a function lifted in this component needs an
    // adapter between two core functions. For now, it just traps.
    return GenerateDummyLoweredFunc(cx, &coreFuncType, val);
  }

  const ComponentFuncType& funcType =
      component_->getTypeForFunc(lowered.funcIndex).asFunc();
  Rooted<WasmComponentInstanceObject*> instanceObj(cx, object());
  ComponentCanonOptValues opts(cx);
  if (!getCanonOptValues(cx, instantiation, lowered.canonOpts, &opts)) {
    return false;
  }

  // If this is a `wasm:js/cast` import, then lower an optimized function that
  // just does the cast.
  mozilla::Maybe<ComponentJSCastFunc> cast = getImportedCast(func, funcType);
  if (cast) {
    RootedFunction result(cx);
    if (!CreateCastFunction(cx, instanceObj, funcType, lowered, *cast, opts,
                            &result)) {
      return false;
    }
    loweredFuncs[coreFuncIndex].set(result);
    val.setObject(*result);
    return true;
  }

  // Get the imported function to call. The JS-API links a function that traps
  // for an import that isn't callable.
  RootedObject hostCallable(cx);
  if (!getImportedValue(cx, instantiation, func, &hostCallable)) {
    return false;
  }
  if (!hostCallable) {
    return GenerateDummyLoweredFunc(cx, &coreFuncType, val);
  }

  RootedFunction result(cx);
  if (!CreateLoweredFunction(cx, instanceObj, funcType, lowered, hostCallable,
                             opts, &result)) {
    return false;
  }
  loweredFuncs[coreFuncIndex].set(result);
  val.setObject(*result);
  return true;
}

bool ComponentInstance::getResourceBuiltinFunc(
    JSContext* cx, ComponentInstantiation& instantiation,
    uint32_t coreFuncIndex, const ComponentResourceBuiltin& builtin,
    MutableHandleValue val) {
  JS::RootedVector<JSObject*>& loweredFuncs = instantiation.loweredFuncs;
  if (loweredFuncs[coreFuncIndex]) {
    val.setObject(*loweredFuncs[coreFuncIndex]);
    return true;
  }

  // Get the optional dtor function if this is a drop for a defined resource
  // type.
  const ComponentType& resourceType = builtin.resourceType();
  RootedFunction dtor(cx);
  if (builtin.kind() == ComponentResourceBuiltin::Kind::ResourceDrop &&
      resourceType.kind() == ComponentTypeKind::Resource) {
    mozilla::Maybe<uint32_t> dtorIndex = resourceType.asResource().dtorIndex();
    if (dtorIndex) {
      RootedValue dtorValue(cx);
      if (!getCoreItemJSValue(
              cx, instantiation,
              ComponentSortIndex(ComponentSort::CoreFunction, *dtorIndex),
              &dtorValue)) {
        return false;
      }
      dtor = &dtorValue.toObject().as<JSFunction>();
    }
  }

  Rooted<WasmComponentInstanceObject*> instanceObj(cx, object());
  RootedFunction result(cx);
  if (!CreateResourceBuiltinFunction(
          cx, instanceObj, builtin.kind(),
          component_->runtimeResourceTypeIndex(resourceType),
          component_->getTypeForCoreFunc(coreFuncIndex), dtor, &result)) {
    return false;
  }
  loweredFuncs[coreFuncIndex].set(result);
  val.setObject(*result);
  return true;
}

bool ComponentInstance::getCoreItemJSValue(
    JSContext* cx, ComponentInstantiation& instantiation,
    ComponentSortIndex sortIndex, MutableHandleValue val) {
  ComponentItem item = component_->resolveSortIndex(sortIndex);
  switch (item.kind()) {
    case ComponentItem::ItemKind::Defined: {
      // The only core things that can be defined directly in a component,
      // rather than aliased from a core module, are core functions.
      MOZ_RELEASE_ASSERT(item.sort() == ComponentSort::CoreFunction);
      const ComponentCoreFuncDesc& desc =
          component_->definedCoreFunc(item.itemIndex());
      if (desc.payload().is<ComponentLoweredFuncDesc>()) {
        return getLoweredFunc(cx, instantiation, sortIndex.index,
                              desc.payload().as<ComponentLoweredFuncDesc>(),
                              val);
      }

      return getResourceBuiltinFunc(
          cx, instantiation, sortIndex.index,
          desc.payload().as<ComponentResourceBuiltin>(), val);
    }
    case ComponentItem::ItemKind::Alias: {
      MOZ_RELEASE_ASSERT(item.aliasKind() == ComponentAliasKind::CoreExport);
      RootedObject exportsObj(cx,
                              coreInstanceExports_[item.aliasInstanceIndex()]);
      return GetValidatedNamedPropertyFromObject(
          cx, exportsObj, component_->exportAliasName(item), val);
    }
    default:
      MOZ_CRASH();
  }
}

bool ComponentInstance::instantiateCoreModule(
    JSContext* cx, const CoreInstanceDescFromModule& desc,
    MutableHandleObject exportsObj) const {
  RootedObject importObj(cx, NewPlainObjectWithProto(cx, nullptr));
  if (!importObj) {
    return false;
  }
  for (auto iter = desc.args.iter(); !iter.done(); iter.next()) {
    JSAtom* atom = iter.get().key().toAtom(cx);
    if (!atom) {
      return false;
    }
    RootedId id(cx, AtomToId(atom));
    RootedValue arg(cx, ObjectValue(*coreInstanceExports_[iter.get().value()]));
    if (!JS_DefinePropertyById(cx, importObj, id, arg, JSPROP_ENUMERATE)) {
      return false;
    }
  }

  SharedModule mod = component_->getCoreModule(desc.moduleIndex);
  Rooted<ImportValues> imports(cx);
  if (!GetImports(cx, *mod, importObj, imports.address())) {
    return false;
  }

  RootedObject instanceProto(
      cx, GlobalObject::getOrCreatePrototype(cx, JSProto_WasmInstance));
  if (!instanceProto) {
    return false;
  }
  Rooted<WasmInstanceObject*> instanceObj(cx);
  if (!mod->instantiate(cx, imports.get(), instanceProto, &instanceObj)) {
    return false;
  }
  exportsObj.set(&instanceObj->exportsObj());
  return true;
}

bool ComponentInstance::instantiateInlineExports(
    JSContext* cx, ComponentInstantiation& instantiation,
    const ComponentInlineExports& inlineExports,
    MutableHandleObject exportsObj) {
  // Matches the shape of a core instance's exports object.
  exportsObj.set(NewPlainObjectWithProto(cx, nullptr));
  if (!exportsObj) {
    return false;
  }
  for (auto iter = inlineExports.exports().iter(); !iter.done(); iter.next()) {
    JSAtom* atom = iter.get().key().toAtom(cx);
    if (!atom) {
      return false;
    }
    RootedId id(cx, AtomToId(atom));
    RootedValue val(cx);
    if (!getCoreItemJSValue(cx, instantiation, iter.get().value(), &val) ||
        !JS_DefinePropertyById(
            cx, exportsObj, id, val,
            JSPROP_ENUMERATE | JSPROP_READONLY | JSPROP_PERMANENT)) {
      return false;
    }
  }
  return PreventExtensions(cx, exportsObj);
}

// Call the `wasm:js/init` function export, if any.
[[nodiscard]] static bool RunInitExport(JSContext* cx,
                                        HandleObject exportsObj) {
  JSAtom* atom = Atomize(cx, "wasm:js/init", strlen("wasm:js/init"));
  if (!atom) {
    return false;
  }
  RootedId id(cx, AtomToId(atom));
  RootedValue init(cx);
  if (!GetProperty(cx, exportsObj, exportsObj, id, &init)) {
    return false;
  }
  if (init.isUndefined()) {
    return true;
  }
  RootedValue rval(cx);
  return Call(cx, init, UndefinedHandleValue, &rval);
}

bool ComponentInstance::init(JSContext* cx, HandleObject importObj,
                             MutableHandleObject exportsObj) {
  ComponentInstantiation instantiation(cx);

  if (!readImports(cx, instantiation, importObj)) {
    return false;
  }

  RootedVal zero(cx, Val(uint32_t(0)));
  liftCallEnteredGuestGlobal_ =
      WasmGlobalObject::create(cx, zero, /*isMutable=*/true, nullptr);
  if (!liftCallEnteredGuestGlobal_) {
    return false;
  }
  RootedVal one(cx, Val(uint32_t(1)));
  mayLeaveGlobal_ =
      WasmGlobalObject::create(cx, one, /*isMutable=*/true, nullptr);
  if (!mayLeaveGlobal_) {
    return false;
  }

  // Disallow exporting any imported resource types.
  for (const ComponentExport& exp : component_->exports()) {
    if (exp.externDesc().sort() != ComponentSort::Type ||
        !exp.externDesc().asType().isAnyResource()) {
      continue;
    }

    RuntimeResourceTypeIndex rt =
        component_->runtimeResourceTypeIndex(exp.externDesc().asType());
    if (!component_->isGuestResourceType(rt)) {
      JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                JSMSG_WASM_COMPONENT_RESOURCE_EXPORT);
      return false;
    }
  }

  if (!instantiation.instanceValues.resize(component_->instances().length()) ||
      !instantiation.loweredFuncs.resize(component_->coreFuncs().length()) ||
      !handles_.init()) {
    ReportOutOfMemory(cx);
    return false;
  }

  // We have to instantiate all core instances regardless of whether they are
  // even reachable by the component's exports, because they can have start
  // functions that can trap. (There are probably other reasons too.) This means
  // that we don't really need to do anything clever; we can just iterate over
  // all the core instances defined by the component, and instantiate them in
  // order, with a guarantee from validation that all imports will be satisfied.
  for (uint32_t i = 0; i < component_->coreInstances().length(); i++) {
    RootedObject exportsObj(cx);
    bool ok = component_->getCoreInstance(i).desc().match(
        [&](const CoreInstanceDescFromModule& desc) {
          return instantiateCoreModule(cx, desc, &exportsObj);
        },
        [&](const ComponentInlineExports& inlineExports) {
          return instantiateInlineExports(cx, instantiation, inlineExports,
                                          &exportsObj);
        });
    if (!ok) {
      return false;
    }
    if (!coreInstanceExports_.append(exportsObj)) {
      ReportOutOfMemory(cx);
      return false;
    }
  }

  if (!createExportsObject(cx, instantiation, exportsObj)) {
    return false;
  }
  setCallbackImplClasses();
  return RunInitExport(cx, exportsObj);
}

bool ComponentInstance::createLiftedFunction(
    JSContext* cx, ComponentInstantiation& instantiation, uint32_t funcIndex,
    Handle<JSAtom*> name, bool isMethod, MutableHandleFunction result) {
  const ComponentLiftedFuncDesc* lifted = component_->getLiftedFunc(funcIndex);
  if (!lifted) {
    JS_ReportErrorASCII(cx,
                        "exporting imported functions is not supported yet");
    return false;
  }

  RootedValue callee(cx);
  if (!getCoreItemJSValue(cx, instantiation,
                          ComponentSortIndex(ComponentSort::CoreFunction,
                                             lifted->coreFuncIndex()),
                          &callee)) {
    return false;
  }
  RootedFunction calleeFunc(cx, &callee.toObject().as<JSFunction>());
  Rooted<WasmComponentInstanceObject*> instanceObj(cx, object());
  ComponentCanonOptValues opts(cx);
  return getCanonOptValues(cx, instantiation, lifted->canonOpts(), &opts) &&
         CreateLiftedFunction(cx, instanceObj, *lifted, calleeFunc, opts, name,
                              isMethod, result);
}

// Create an empty guest resource class for a resource type. The component
// constructor and methods need to be attached separately.
static JSFunction* CreateGuestResourceClassObject(
    JSContext* cx, Handle<WasmComponentInstanceObject*> instanceObj,
    RuntimeResourceTypeIndex rt, Handle<JSAtom*> name, uint32_t arity,
    MutableHandleObject proto) {
  // Create the class object.
  RootedFunction resourceClass(
      cx, NewNativeConstructor(cx, GuestResourceClassConstruct, arity, name,
                               gc::AllocKind::FUNCTION_EXTENDED));
  if (!resourceClass) {
    return nullptr;
  }
  resourceClass->initExtendedSlot(GuestResourceClassSlot_Instance,
                                  ObjectValue(*instanceObj));
  resourceClass->initExtendedSlot(GuestResourceClassSlot_ResourceType,
                                  Int32Value(int32_t(rt.index)));

  // Create the prototype object
  proto.set(NewPlainObject(cx));
  if (!proto) {
    return nullptr;
  }

  // Define `toStringTag` to the resource's name.
  RootedValue nameValue(cx, StringValue(name));
  RootedId toStringTagId(
      cx, PropertyKey::Symbol(cx->wellKnownSymbols().toStringTag));
  if (!DefineDataProperty(cx, proto, toStringTagId, nameValue,
                          JSPROP_READONLY)) {
    return nullptr;
  }

  // Link the prototype and constructor to each other.
  RootedValue protoValue(cx, ObjectValue(*proto));
  RootedValue classValue(cx, ObjectValue(*resourceClass));
  if (!DefineDataProperty(cx, proto, cx->names().constructor, classValue, 0) ||
      !DefineDataProperty(cx, resourceClass, cx->names().prototype, protoValue,
                          JSPROP_PERMANENT | JSPROP_READONLY)) {
    return nullptr;
  }

  return resourceClass;
}

// Whether `name` is in the JS-API's `reserved class members`.
static bool IsReservedClassMember(JSAtom* name) {
  for (const char* reserved : {"__proto__", "constructor", "prototype",
                               "arguments", "caller", "name", "length"}) {
    if (StringEqualsAscii(name, reserved)) {
      return true;
    }
  }
  return false;
}

// Find the number of parameters of the component [constructor] of the resource
// type named `label`, or 0 if there is none.
//
// This is needed because the class is constructed when the type is seen and
// needs to know the arity upfront, and the [constructor] (if any) comes later.
static uint32_t GuestResourceConstructorArity(const Component& component,
                                              mozilla::Span<const char> label) {
  for (const ComponentExport& exp : component.exports()) {
    if (exp.name().annotations.contains(ComponentNameAnnotation::Constructor) &&
        exp.name().resourceName() == label) {
      return exp.externDesc().asFunc().asFunc().paramTypes.length();
    }
  }
  return 0;
}

// Create the FinalizationRegistry that drops the unreachable objects of a guest
// resource class.
static JSObject* CreateGuestResourceRegistry(JSContext* cx,
                                             HandleFunction resourceClass) {
  // Create the cleanup callback the registry will call on targets. This will
  // call the dtor.
  RootedFunction cleanup(cx,
                         NewNativeFunction(cx, GuestResourceCleanup, 1, nullptr,
                                           gc::AllocKind::FUNCTION_EXTENDED));
  if (!cleanup) {
    return nullptr;
  }
  cleanup->initExtendedSlot(0, ObjectValue(*resourceClass));

  // Create the finalization registry.
  RootedValue registryCtor(
      cx, ObjectOrNullValue(GlobalObject::getOrCreateConstructor(
              cx, JSProto_FinalizationRegistry)));
  if (registryCtor.isNull()) {
    return nullptr;
  }
  ConstructArgs registryArgs(cx);
  if (!registryArgs.init(cx, 1)) {
    return nullptr;
  }
  registryArgs[0].setObject(*cleanup);
  RootedObject registry(cx);
  if (!Construct(cx, registryCtor, registryArgs, registryCtor, &registry)) {
    return nullptr;
  }
  return registry;
}

bool ComponentInstance::createGuestResourceClass(
    JSContext* cx, ComponentInstantiation& instantiation,
    const ComponentExport& exp, RuntimeResourceTypeIndex rt) {
  // Create the class object and prototype.
  Rooted<JSAtom*> name(cx, ComponentJSName(cx, exp.name(), /*isType=*/true));
  if (!name) {
    return false;
  }
  Rooted<WasmComponentInstanceObject*> instanceObj(cx, object());
  uint32_t arity =
      GuestResourceConstructorArity(*component_, exp.name().name.utf8Bytes());
  RootedObject proto(cx);
  RootedFunction resourceClass(
      cx,
      CreateGuestResourceClassObject(cx, instanceObj, rt, name, arity, &proto));
  if (!resourceClass) {
    return false;
  }

  // If there is a dtor, we need a FinalizationRegistry to invoke it when
  // objects are no longer live.
  mozilla::Maybe<uint32_t> dtorIndex =
      component_->runtimeResourceTypes()[rt.index].asResource().dtorIndex();
  RootedValue dtor(cx, NullValue());
  RootedObject registry(cx);
  if (dtorIndex) {
    if (!getCoreItemJSValue(
            cx, instantiation,
            ComponentSortIndex(ComponentSort::CoreFunction, *dtorIndex),
            &dtor)) {
      return false;
    }
    registry = CreateGuestResourceRegistry(cx, resourceClass);
    if (!registry) {
      return false;
    }
  }

  ComponentGuestResourceClass& guestClass = guestResourceClasses_[rt.index];
  guestClass.classObj = resourceClass;
  guestClass.prototype = proto;
  guestClass.dtorFunc = dtor.toObjectOrNull();
  guestClass.registry = registry;
  return true;
}

bool ComponentInstance::addGuestResourceMember(
    JSContext* cx, ComponentInstantiation& instantiation,
    const ComponentExport& exp, RuntimeResourceTypeIndex rt) {
  using Annot = ComponentNameAnnotation;
  ComponentNameAnnotations annots = exp.name().annotations;

  bool isMethod = annots.contains(Annot::Method);
  bool isGetter = annots.contains(Annot::Get);
  bool isSetter = annots.contains(Annot::Set);

  Rooted<JSAtom*> name(cx, ComponentJSName(cx, exp.name(), /*isType=*/false));
  if (!name) {
    return false;
  }

  // TODO(wasm-cm): handle reserved class members.
  if (IsReservedClassMember(name)) {
    JS_ReportErrorASCII(
        cx, "resource members with reserved names are not supported yet");
    return false;
  }

  // Create the lifted function. Accessors are named like JS accessors, with a
  // 'get ' or 'set ' prefix.
  RootedId nameId(cx, AtomToId(name));
  FunctionPrefixKind prefix = isGetter   ? FunctionPrefixKind::Get
                              : isSetter ? FunctionPrefixKind::Set
                                         : FunctionPrefixKind::None;
  Rooted<JSAtom*> funcName(cx, IdToFunctionName(cx, nameId, prefix));
  if (!funcName) {
    return false;
  }
  RootedFunction func(cx);
  if (!createLiftedFunction(cx, instantiation, exp.item().index, funcName,
                            isMethod, &func)) {
    return false;
  }

  // If this is a [constructor], then store it so the JS class constructor can
  // call it.
  ComponentGuestResourceClass& guestClass = guestResourceClasses_[rt.index];
  if (annots.contains(Annot::Constructor)) {
    guestClass.ctorFunc = func;
    return true;
  }

  // Otherwise define it on the prototype or class object.
  RootedObject target(cx,
                      isMethod ? guestClass.prototype : guestClass.classObj);

  // Getters and setters become properties.
  if (isGetter || isSetter) {
    // Only define the getter/setter part to not overwrite a preceding
    // getter/setter.
    mozilla::Maybe<JSObject*> accessor = mozilla::Some(func.get());
    Rooted<PropertyDescriptor> desc(
        cx, PropertyDescriptor::Accessor(
                isGetter ? accessor : mozilla::Nothing(),
                isSetter ? accessor : mozilla::Nothing(), 0));
    return DefineProperty(cx, target, nameId, desc);
  }

  RootedValue funcValue(cx, ObjectValue(*func));
  return DefineDataProperty(cx, target, nameId, funcValue, 0);
}

bool ComponentInstance::createGuestResourceClasses(
    JSContext* cx, ComponentInstantiation& instantiation) {
  using Annot = ComponentNameAnnotation;

  // The resource types exported so far, by name.
  ResourceTypeMap resourceTypes;

  for (const ComponentExport& exp : component_->exports()) {
    switch (exp.externDesc().sort()) {
      case ComponentSort::Type: {
        // Ignore non-resource type exports.
        ComponentType type = exp.externDesc().asType();
        if (!type.isAnyResource()) {
          break;
        }

        // Associate this export name with the exported resource type.
        RuntimeResourceTypeIndex rt =
            component_->runtimeResourceTypeIndex(type);
        if (!resourceTypes.put(exp.name().name.utf8Bytes(), rt)) {
          ReportOutOfMemory(cx);
          return false;
        }

        // Skip if this export is eq-bound to a previous export and the class
        // was already created.
        if (guestResourceClass(rt).classObj) {
          break;
        }
        if (!createGuestResourceClass(cx, instantiation, exp, rt)) {
          return false;
        }
        break;
      }
      case ComponentSort::Func: {
        // Skip plain function exports.
        ComponentNameAnnotations annots = exp.name().annotations;
        if (!annots.contains(Annot::Constructor) &&
            !annots.contains(Annot::Method) &&
            !annots.contains(Annot::Static)) {
          break;
        }

        RuntimeResourceTypeIndex rt =
            resourceTypes.lookup(exp.name().resourceName())->value();
        if (!addGuestResourceMember(cx, instantiation, exp, rt)) {
          return false;
        }
        break;
      }
      default:
        break;
    }
  }

  // Freeze the classes now that they have all of their members.
  RootedObject obj(cx);
  for (const ComponentGuestResourceClass& guestClass : guestResourceClasses_) {
    if (!guestClass.classObj) {
      continue;
    }
    obj = guestClass.prototype;
    if (!SetIntegrityLevel(cx, obj, IntegrityLevel::Frozen)) {
      return false;
    }
    obj = guestClass.classObj;
    if (!SetIntegrityLevel(cx, obj, IntegrityLevel::Frozen)) {
      return false;
    }
  }
  return true;
}

// Whether an export is top level and goes on the export object or becomes an
// ESM export binding.
static bool IsPlainTopLevelExport(const ComponentExport& exp) {
  using Annot = ComponentNameAnnotation;
  ComponentNameAnnotations annots = exp.name().annotations;

  // Class members go on prototypes or constructors.
  if (annots.contains(Annot::Constructor) || annots.contains(Annot::Method) ||
      annots.contains(Annot::Static)) {
    return false;
  }

  // Non-resource type exports don't become anything.
  if (exp.externDesc().sort() == ComponentSort::Type) {
    return exp.externDesc().asType().isAnyResource();
  }
  return true;
}

bool ComponentInstance::createExportsObject(
    JSContext* cx, ComponentInstantiation& instantiation,
    MutableHandleObject exportsObj) {
  using Annot = ComponentNameAnnotation;

  if (!createGuestResourceClasses(cx, instantiation)) {
    return false;
  }

  exportsObj.set(NewPlainObjectWithProto(cx, nullptr));
  if (!exportsObj) {
    return false;
  }

  for (const ComponentExport& exp : component_->exports()) {
    if (!IsPlainTopLevelExport(exp)) {
      continue;
    }
    ComponentNameAnnotations annots = exp.name().annotations;

    // TODO(wasm-cm): Support accessor exports.
    if (annots.contains(Annot::Get) || annots.contains(Annot::Set)) {
      JS_ReportErrorASCII(cx, "accessor exports are not supported yet");
      return false;
    }

    ComponentSort sort = exp.externDesc().sort();
    Rooted<JSAtom*> key(
        cx, ComponentJSName(cx, exp.name(), sort == ComponentSort::Type));
    if (!key) {
      return false;
    }

    RootedValue value(cx);
    switch (sort) {
      case ComponentSort::CoreModule: {
        RootedObject proto(
            cx, GlobalObject::getOrCreatePrototype(cx, JSProto_WasmModule));
        if (!proto) {
          return false;
        }
        SharedModule module =
            component_->getCoreModule(exp.externDesc().asCoreModule());
        JSObject* moduleObj = WasmModuleObject::create(cx, *module, proto);
        if (!moduleObj) {
          return false;
        }
        value.setObject(*moduleObj);
      } break;
      case ComponentSort::Type: {
        ComponentType type = exp.externDesc().asType();
        value.setObject(
            *guestResourceClass(component_->runtimeResourceTypeIndex(type))
                 .classObj);
      } break;
      case ComponentSort::Func: {
        RootedFunction func(cx);
        if (!createLiftedFunction(cx, instantiation, exp.item().index, key,
                                  /*isMethod=*/false, &func)) {
          return false;
        }
        value.setObject(*func);
      } break;
      default:
        MOZ_CRASH("unexpected export sort");
    }

    RootedId keyId(cx, AtomToId(key));
    if (!DefineDataProperty(cx, exportsObj, keyId, value, JSPROP_ENUMERATE)) {
      return false;
    }
  }

  return SetIntegrityLevel(cx, exportsObj, IntegrityLevel::Frozen);
}

bool wasm::GetComponentExportNamesForESM(
    JSContext* cx, const Component& component,
    MutableHandle<JS::StackGCVector<JSString*>> exportNames) {
  using Annot = ComponentNameAnnotation;
  MOZ_ASSERT(exportNames.empty());

  Rooted<JSAtom*> name(cx);
  for (const ComponentExport& exp : component.exports()) {
    ComponentNameAnnotations annots = exp.name().annotations;

    // Skip any exports that wouldn't go on the exports object.
    if (!IsPlainTopLevelExport(exp)) {
      continue;
    }

    // TODO(wasm-cm): Support accessor exports. createExportsObject will throw
    // an error for these.
    if (annots.contains(Annot::Get) || annots.contains(Annot::Set)) {
      continue;
    }

    name = ComponentJSName(cx, exp.name(),
                           exp.externDesc().sort() == ComponentSort::Type);
    if (!name) {
      return false;
    }

    // TODO(wasm-cm): quadratic lookup.
    // Multiple exports can have the same name when using external-ids.
    if (std::find(exportNames.begin(), exportNames.end(), name.get()) !=
        exportNames.end()) {
      continue;
    }

    if (!exportNames.append(name)) {
      ReportOutOfMemory(cx);
      return false;
    }
  }
  return true;
}

// Whether ESM-integration has a binding for an import. These are the ones that
// 'readImport' would get from the imports object. Builtins, members of an
// imported resource type and types that aren't resources don't have one.
static bool IsESMImport(const Component& component, const ComponentName& name,
                        const ComponentExternDesc& desc, bool resolveBuiltins) {
  using Annot = ComponentNameAnnotation;
  if (resolveBuiltins && (JSGlobalBuiltinPath(component, name).isSome() ||
                          IsJSCallbacksBuiltin(component, name, desc) ||
                          IsJSCastBuiltin(component, name, desc))) {
    return false;
  }

  if (desc.sort() == ComponentSort::Type) {
    return desc.asType().kind() == ComponentTypeKind::SubResource;
  }

  ComponentNameAnnotations annots = name.annotations;
  return !annots.contains(Annot::Constructor) &&
         !annots.contains(Annot::Method) && !annots.contains(Annot::Static) &&
         !annots.contains(Annot::Get) && !annots.contains(Annot::Set);
}

// Calls `onImport` for each import of `component` that ESM must provide.
//
// `bindingNames` are the names for the module record to import.
// `specifier`: one for each export of an imported instance, and otherwise just
// 'default'.
template <typename F>
static bool ForEachESMImport(JSContext* cx, const Component& component,
                             F&& onImport) {
  Rooted<JSAtom*> specifier(cx);
  JS::RootedVector<JSAtom*> bindingNames(cx);
  for (const ComponentImport& imp : component.imports()) {
    const ComponentExternDesc& desc = imp.externDesc();
    if (!IsESMImport(component, imp.name(), desc, /*resolveBuiltins=*/true)) {
      continue;
    }
    specifier =
        ComponentJSName(cx, imp.name(), desc.sort() == ComponentSort::Type);
    if (!specifier) {
      return false;
    }

    bindingNames.clear();
    bool isInstance = desc.sort() == ComponentSort::Instance;
    if (isInstance) {
      for (const ComponentInstanceTypeExport& exp :
           desc.asInstance().asInstance().exports()) {
        if (!IsESMImport(component, exp.name, exp.desc,
                         /*resolveBuiltins=*/false)) {
          continue;
        }
        JSAtom* name = ComponentJSName(cx, exp.name,
                                       exp.desc.sort() == ComponentSort::Type);
        if (!name || !bindingNames.append(name)) {
          return false;
        }
      }
    } else if (!bindingNames.append(cx->names().default_)) {
      return false;
    }

    if (!onImport(specifier, isInstance, bindingNames)) {
      return false;
    }
  }
  return true;
}

bool wasm::GetComponentImportsForESM(
    JSContext* cx, const Component& component,
    MutableHandle<JS::StackGCVector<std::pair<JSString*, JSString*>>> imports) {
  MOZ_ASSERT(imports.empty());

  return ForEachESMImport(cx, component,
                          [&](Handle<JSAtom*> specifier, bool isInstance,
                              JS::HandleVector<JSAtom*> bindingNames) {
                            for (JSAtom* name : bindingNames) {
                              if (!imports.emplaceBack(specifier.get(), name)) {
                                ReportOutOfMemory(cx);
                                return false;
                              }
                            }
                            return true;
                          });
}

#  ifdef NIGHTLY_BUILD
// https://github.com/WebAssembly/component-model/blob/main/design/mvp/JS-Reference.md#webassembly-esm-integration
bool js::ExecuteWasmComponent(JSContext* cx, Handle<ModuleObject*> record) {
  const Component& component =
      record->moduleSource()->as<WasmComponentObject>().component();

  // Build an imports object from the imported bindings, so that we can share
  // instantiation with the JS-API.
  RootedObject importObj(cx, NewPlainObjectWithProto(cx, nullptr));
  if (!importObj) {
    return false;
  }

  // record.[[ImportEntries]] has an entry for each name of ForEachESMImport, in
  // the same order.
  size_t entryIndex = 0;
  auto readImport = [&](Handle<JSAtom*> specifier, bool isInstance,
                        JS::HandleVector<JSAtom*> bindingNames) {
    RootedObject instanceObj(cx);
    if (isInstance) {
      instanceObj = NewPlainObjectWithProto(cx, nullptr);
      if (!instanceObj) {
        return false;
      }
    }

    RootedId name(cx);
    RootedValue value(cx);
    for (size_t i = 0; i < bindingNames.length(); i++) {
      MOZ_RELEASE_ASSERT(entryIndex < record->importEntries().size());
      const ImportEntry& import = record->importEntries()[entryIndex++];
      MOZ_ASSERT(import.importName() == bindingNames[i]);
      Rooted<ResolvedBindingObject*> binding(
          cx, ResolveWasmModuleRecordImport(cx, record, import));
      if (!binding || !GetResolvedBindingValue(cx, binding, &value)) {
        return false;
      }
      if (isInstance) {
        name = AtomToId(bindingNames[i]);
        if (!DefineDataProperty(cx, instanceObj, name, value)) {
          return false;
        }
      }
    }

    if (isInstance) {
      value.setObject(*instanceObj);
    }
    name = AtomToId(specifier);
    return DefineDataProperty(cx, importObj, name, value);
  };
  if (!ForEachESMImport(cx, component, readImport)) {
    return false;
  }
  MOZ_ASSERT(entryIndex == record->importEntries().size());

  // Instantiate the component.
  RootedObject proto(cx, GlobalObject::getOrCreatePrototype(
                             cx, JSProto_WasmComponentInstance));
  if (!proto) {
    return false;
  }
  Rooted<WasmComponentInstanceObject*> instance(cx);
  if (!component.instantiate(cx, proto, importObj, &instance)) {
    return false;
  }

  // Initialize the export bindings from the exports object.
  RootedObject exportsObj(cx, &instance->exportsObj());
  RootedId name(cx);
  RootedValue value(cx);
  RootedValueVector exportValues(cx);
  if (!exportValues.reserve(record->wasmExportNames().length())) {
    ReportOutOfMemory(cx);
    return false;
  }
  for (size_t i = 0; i < record->wasmExportNames().length(); i++) {
    name = AtomToId(record->wasmExportNames()[i]);
    if (!GetProperty(cx, exportsObj, exportsObj, name, &value)) {
      return false;
    }
    exportValues.infallibleAppend(value);
  }
  ModuleObject::initWasmExportBindings(cx, record, exportValues);
  return true;
}
#  endif  // NIGHTLY_BUILD

static const char* ComponentSortKeyword(ComponentSort sort) {
  switch (sort) {
    case ComponentSort::Func:
      return "func";
    case ComponentSort::Type:
      return "type";
    case ComponentSort::Component:
      return "component";
    case ComponentSort::Instance:
      return "instance";
    case ComponentSort::CoreFunction:
      return "core func";
    case ComponentSort::CoreTable:
      return "core table";
    case ComponentSort::CoreMemory:
      return "core memory";
    case ComponentSort::CoreGlobal:
      return "core global";
    case ComponentSort::CoreTag:
      return "core tag";
    case ComponentSort::CoreType:
      return "core type";
    case ComponentSort::CoreModule:
      return "core module";
    case ComponentSort::CoreInstance:
      return "core instance";
    case ComponentSort::Invalid:
      return "invalid";

    default:
      MOZ_CRASH();
  }
}

static const char* ComponentAliasKindKeyword(ComponentAliasKind kind) {
  switch (kind) {
    case ComponentAliasKind::CoreExport:
      return "core export";
    case ComponentAliasKind::Export:
      return "export";
    case ComponentAliasKind::Outer:
      return "outer";

    default:
      MOZ_CRASH();
  }
}

UniqueChars wasm::ToString(ComponentItem item) {
  const char* sort = ComponentSortKeyword(item.sort());
  switch (item.kind()) {
    case ComponentItem::ItemKind::Invalid:
      return JS_smprintf("(invalid)");
    case ComponentItem::ItemKind::Defined:
      return JS_smprintf("(%s (defined %u))", sort, item.itemIndex());
    case ComponentItem::ItemKind::Import:
      return JS_smprintf("(%s (import %u))", sort, item.itemIndex());
    case ComponentItem::ItemKind::Export:
      return JS_smprintf("(%s (export %u))", sort, item.itemIndex());
    case ComponentItem::ItemKind::Alias:
      return JS_smprintf("(alias %s %u (%s %u))",
                         ComponentAliasKindKeyword(item.aliasKind()),
                         item.aliasInstanceIndex(), sort, item.itemIndex());

    default:
      MOZ_CRASH();
  }
}

UniqueChars wasm::ToString(ComponentSortIndex sortIndex) {
  return JS_smprintf("(%s %u)", ComponentSortKeyword(sortIndex.sort),
                     sortIndex.index);
}

#endif  // ENABLE_WASM_COMPONENTS
