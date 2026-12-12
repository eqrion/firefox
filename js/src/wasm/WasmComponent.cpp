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
#  include "vm/GlobalObject.h"
#  include "vm/Interpreter.h"
#  include "vm/MutexIDs.h"
#  include "vm/ObjectOperations.h"
#  include "wasm/WasmComponentAdapter.h"
#  include "wasm/WasmJS.h"

#  include "vm/JSAtomUtils-inl.h"
#  include "vm/JSObject-inl.h"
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
  if (name.externalID) {
    return name.externalID->toAtom(cx);
  }
  if (name.isInterface) {
    return ComponentLabelToJS(cx, name.name.utf8Bytes(),
                              ComponentJSCase::Verbatim);
  }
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
  MOZ_ASSERT(std::all_of(cases.begin(), cases.end(),
                         [](const ComponentVariantCase& c) { return c.type; }));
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

bool ComponentType::refersToDefinedResource() const {
  return typeDef_ && typeDef_->refersToDefinedResource();
}

bool ComponentType::containsBorrow() const {
  auto containsBorrow = [](const mozilla::Maybe<ComponentType>& t) {
    return t && t->containsBorrow();
  };
  switch (kind_) {
    case ComponentTypeKind::Borrow:
      return true;
    case ComponentTypeKind::List:
      return asList().containsBorrow();
    case ComponentTypeKind::Tuple:
      return std::any_of(
          asTuple().begin(), asTuple().end(),
          [](const ComponentType& t) { return t.containsBorrow(); });
    case ComponentTypeKind::Record:
      return std::any_of(asRecord().begin(), asRecord().end(),
                         [](const ComponentRecordField& f) {
                           return f.type.containsBorrow();
                         });
    case ComponentTypeKind::Variant:
    case ComponentTypeKind::Union:
      return std::any_of(asVariant().begin(), asVariant().end(),
                         [&](const ComponentVariantCase& c) {
                           return containsBorrow(c.type);
                         });
    case ComponentTypeKind::Option:
      return asOption().containsBorrow();
    case ComponentTypeKind::Result:
      return containsBorrow(asResult().type) ||
             containsBorrow(asResult().errorType);
    default:
      return false;
  }
}

static bool RefersToDefinedResource(const mozilla::Maybe<ComponentType>& type) {
  return type && type->refersToDefinedResource();
}

ComponentTypeDef::ComponentTypeDef(ComponentTypeSchema&& schema)
    : schema_(std::move(schema)) {
  auto any = [](const auto& items, auto refers) {
    return std::any_of(items.begin(), items.end(), refers);
  };
  refersToDefinedResource_ = schema_.match(
      [](const mozilla::Nothing&) { return false; },
      [](const ComponentType& t) { return t.refersToDefinedResource(); },
      [&](const ComponentRecordFieldVector& fields) {
        return any(fields, [](const ComponentRecordField& f) {
          return f.type.refersToDefinedResource();
        });
      },
      [&](const ComponentVariantCaseVector& cases) {
        return any(cases, [](const ComponentVariantCase& c) {
          return RefersToDefinedResource(c.type);
        });
      },
      [&](const ComponentTypeVector& types) {
        return any(types, [](const ComponentType& t) {
          return t.refersToDefinedResource();
        });
      },
      [](const CacheableNameVector&) { return false; },
      [](const ComponentResultType& r) {
        return RefersToDefinedResource(r.type) ||
               RefersToDefinedResource(r.errorType);
      },
      [&](const ComponentFuncType& f) {
        return RefersToDefinedResource(f.resultType) ||
               any(f.paramTypes, [](const ComponentType& t) {
                 return t.refersToDefinedResource();
               });
      },
      [](const ComponentResourceType&) { return true; },
      [&](const ComponentInstanceType& i) {
        return any(i.exports(), [](const ComponentInstanceTypeExport& e) {
          return e.desc.refersToDefinedResource();
        });
      });
}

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
                                      ComponentExternDesc desc) {
  return exports_.append(
      ComponentInstanceTypeExport{std::move(name), std::move(desc)});
}

mozilla::Maybe<uint32_t> ComponentInstanceType::findExport(
    mozilla::Span<const char> name) const {
  for (uint32_t i = 0; i < exports_.length(); i++) {
    if (exports_[i].name == name) {
      return mozilla::Some(i);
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
        // Instance types are never canonicalized, like resource types.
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
  // Instance types also skip it, since they may declare resource types.
  if (type.kind() == ComponentTypeKind::Resource ||
      type.kind() == ComponentTypeKind::SubResource ||
      type.kind() == ComponentTypeKind::Instance) {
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

bool wasm::AreDistinguishable(const ComponentType& a, const ComponentType& b) {
  if (a.isHandle() && b.isHandle()) {
    return HandleResourceType(a) != HandleResourceType(b);
  }
  return (GetDistinguishableKinds(a) & GetDistinguishableKinds(b)).isEmpty();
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

  if (!addImportedResourceTypes(import.externDesc())) {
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

bool Component::addResourceType(const ComponentType& type) {
  MOZ_ASSERT(type.kind() == ComponentTypeKind::Resource ||
             type.kind() == ComponentTypeKind::SubResource);
  auto p = resourceTypeIds_.lookupForAdd(type.typeDef().get());
  MOZ_ASSERT(!p);
  return resourceTypeIds_.add(p, type.typeDef().get(),
                              ResourceTypeId(resourceTypes_.length())) &&
         resourceTypes_.append(type);
}

bool Component::aliasResourceType(const ComponentType& alias,
                                  const ComponentType& type) {
  ResourceTypeId id = resourceTypeId(type);
  auto p = resourceTypeIds_.lookupForAdd(alias.typeDef().get());
  return p || resourceTypeIds_.add(p, alias.typeDef().get(), id);
}

ResourceTypeId Component::resourceTypeId(const ComponentType& type) const {
  auto p = resourceTypeIds_.lookup(type.typeDef().get());
  MOZ_RELEASE_ASSERT(p);
  return p->value();
}

bool Component::addImportedResourceTypes(const ComponentExternDesc& desc) {
  switch (desc.sort()) {
    case ComponentSort::Type: {
      ComponentType type = desc.asType();
      if (type.kind() == ComponentTypeKind::SubResource &&
          !resourceTypeIds_.has(type.typeDef().get())) {
        return addResourceType(type);
      }
      return true;
    }
    case ComponentSort::Instance:
      for (const ComponentInstanceTypeExport& exp :
           desc.asInstance().asInstance().exports()) {
        if (!addImportedResourceTypes(exp.desc)) {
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

  // An exported resource type may be ascribed a new (sub resource) bound, which
  // is still the exported resource type.
  if (sort == ComponentSort::Type) {
    ComponentType type = exp.externDesc().asType();
    if (type.kind() == ComponentTypeKind::SubResource &&
        !aliasResourceType(type, getType(exp.item().index))) {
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
      return aliasedExport(item).desc.asType();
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
      return aliasedExport(item).desc.asFunc();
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
      return aliasedExport(item).desc.asInstance();
    default:
      // TODO(wasm-cm): Defined and exported instances
      MOZ_CRASH();
  }
}

const ComponentInstanceTypeExport& Component::aliasedExport(
    ComponentItem alias) const {
  MOZ_RELEASE_ASSERT(alias.aliasKind() == ComponentAliasKind::Export);
  ComponentType instanceType = getTypeForInstance(alias.aliasInstanceIndex());
  return instanceType.asInstance().exports()[alias.itemIndex()];
}

bool Component::addExportAlias(uint32_t instanceIndex, uint32_t exportIndex) {
  ComponentType instanceType = getTypeForInstance(instanceIndex);
  ComponentSort sort =
      instanceType.asInstance().exports()[exportIndex].desc.sort();
  ComponentItem item = ComponentItem::alias(ComponentAliasKind::Export, sort,
                                            instanceIndex, exportIndex);
  switch (sort) {
    case ComponentSort::Func:
      return funcs_.append(item);
    case ComponentSort::Type:
      return types_.append(item);
    case ComponentSort::Instance:
      return instances_.append(item);
    default:
      MOZ_CRASH();
  }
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
              .getExport(coreExportAliasName(item));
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
  JS::GCPolicy<HeapPtr<JSObject*>>::trace(trc, &constructorFunc,
                                          "guest resource constructor");
  JS::GCPolicy<HeapPtr<JSObject*>>::trace(trc, &dtor,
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

bool ComponentInstance::mayLeave() const {
  return mayLeaveGlobal_->cell().i32_ != 0;
}

void ComponentInstance::popCallScope() {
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
    handles_[*index] = std::move(handle);
    return true;
  }
  if (handles_.length() > MaxLength) {
    *index = 0;
    return true;
  }
  // Every index can be freed, so reserve room for it in the free list.
  *index = handles_.length();
  return free_.reserve(handles_.length()) && handles_.append(std::move(handle));
}

ComponentResourceHandle* ComponentHandleTable::get(uint32_t index) {
  if (index == 0 || index >= handles_.length() || handles_[index].isFree()) {
    return nullptr;
  }
  return &handles_[index];
}

void ComponentHandleTable::remove(uint32_t index,
                                  ComponentResourceHandle* removed) {
  MOZ_ASSERT(get(index));
  *removed = std::move(handles_[index]);
  handles_[index] = ComponentResourceHandle();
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

// If `name` is the JS-API's `wasm:js/global` builtin or a projection of it,
// and it is enabled, returns the projections: empty for `wasm:js/global`, and
// `a/b` for `wasm:js/global/a/b`.
static mozilla::Maybe<std::string_view> JSGlobalBuiltinPath(
    const Component& component, const ComponentName& name) {
  static constexpr std::string_view JSGlobal = "wasm:js/global";
  std::string_view specifier = BuiltinSpecifier(name);
  if (!component.builtins().jsGlobal || !specifier.starts_with(JSGlobal)) {
    return mozilla::Nothing();
  }
  std::string_view path = specifier.substr(JSGlobal.size());
  if (path.empty()) {
    return mozilla::Some(path);
  }
  if (!path.starts_with('/')) {
    return mozilla::Nothing();
  }
  return mozilla::Some(path.substr(1));
}

// The JS-API's "resolve a js global builtin", for the projections `path`.
[[nodiscard]] static bool ResolveJSGlobalBuiltin(JSContext* cx,
                                                 JSObject* global,
                                                 std::string_view path,
                                                 MutableHandleValue result) {
  result.setObject(*global);
  if (path.empty()) {
    return true;
  }
  RootedObject obj(cx);
  RootedId id(cx);
  while (true) {
    size_t end = path.find('/');
    std::string_view projection = path.substr(0, end);
    if (!result.isObject()) {
      ReportNotObject(cx, result);
      return false;
    }
    obj = &result.toObject();
    JSAtom* atom = AtomizeUTF8Chars(cx, projection.data(), projection.length());
    if (!atom) {
      return false;
    }
    id = AtomToId(atom);
    if (!GetProperty(cx, obj, obj, id, result)) {
      return false;
    }
    if (end == std::string_view::npos) {
      return true;
    }
    path.remove_prefix(end + 1);
  }
}

// Whether an import is the instance of the web preview 2 convention's
// `wasm:js/callbacks`, and it is enabled.
static bool IsJSCallbacksBuiltin(const Component& component,
                                 const ComponentName& name,
                                 const ComponentExternDesc& desc) {
  return component.builtins().jsCallbacks &&
         desc.sort() == ComponentSort::Instance &&
         BuiltinSpecifier(name) == "wasm:js/callbacks";
}

// Whether an import is the instance of the web preview 2 convention's
// `wasm:js/cast`, and it is enabled.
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
      if (desc.asType().isAnyResource()) {
        return true;
      }
      continue;
    }
    if (JSGlobalBuiltinPath(component, imp.name()).isNothing() &&
        !IsJSCallbacksBuiltin(component, imp.name(), desc) &&
        !IsJSCastBuiltin(component, imp.name(), desc)) {
      return true;
    }
  }
  return false;
}

// Whether ESM-integration imports a binding for an import of `component`, or
// for an export of the type of an instance it imports. These are the imports
// that the JS-API's "read a scope of imports" reads with a `Get` from the
// object of the scope, rather than resolving to a builtin, reading from the
// constructor of a host resource, finding as an accessor or not reading at
// all.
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

// Calls extended slot 0 with the first argument as the receiver, for a method
// of a host resource.
static bool CallWithFirstArgAsReceiver(JSContext* cx, unsigned argc,
                                       Value* vp) {
  CallArgs args = CallArgsFromVp(argc, vp);
  JSFunction& callee = args.callee().as<JSFunction>();
  MOZ_ASSERT(args.length() >= 1);
  RootedValue target(cx, callee.getExtendedSlot(0));
  InvokeArgs targetArgs(cx);
  if (!targetArgs.init(cx, args.length() - 1)) {
    return false;
  }
  for (size_t i = 1; i < args.length(); i++) {
    targetArgs[i - 1].set(args[i]);
  }
  return Call(cx, target, args[0], targetArgs, args.rval());
}

// Constructs extended slot 0, for the constructor of a host resource.
static bool ConstructWithArgs(JSContext* cx, unsigned argc, Value* vp) {
  CallArgs args = CallArgsFromVp(argc, vp);
  JSFunction& callee = args.callee().as<JSFunction>();
  RootedValue target(cx, callee.getExtendedSlot(0));
  ConstructArgs targetArgs(cx);
  if (!targetArgs.init(cx, args.length())) {
    return false;
  }
  for (size_t i = 0; i < args.length(); i++) {
    targetArgs[i].set(args[i]);
  }
  RootedObject result(cx);
  if (!Construct(cx, target, targetArgs, target, &result)) {
    return false;
  }
  args.rval().setObject(*result);
  return true;
}

// The state of reading a scope of imports: the component's imports, or an
// imported instance's exports.
struct js::wasm::ComponentImportScope {
  // The object that imports are read from, which is only null for the
  // component's imports when NeedsImportsObject is false.
  HandleObject object;
  // Whether builtins are resolved, which they are for the component's imports.
  bool resolveBuiltins;
  // The resource types imported so far in the scope, by name.
  mozilla::Vector<std::pair<mozilla::Span<const char>, ResourceTypeId>, 4,
                  SystemAllocPolicy>
      resourceTypes;

  ComponentImportScope(HandleObject object, bool resolveBuiltins)
      : object(object), resolveBuiltins(resolveBuiltins) {}

  ResourceTypeId resourceType(mozilla::Span<const char> label) const {
    for (const auto& [name, resourceType] : resourceTypes) {
      if (name == label) {
        return resourceType;
      }
    }
    MOZ_CRASH("validation requires a preceding resource type import");
  }
};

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

// Wraps `target` in a native function with `native`, which calls it from
// extended slot 0.
static JSObject* WrapCallable(JSContext* cx, JSNative native,
                              HandleObject target) {
  JSFunction* wrapper = NewNativeFunction(cx, native, 0, nullptr,
                                          gc::AllocKind::FUNCTION_EXTENDED);
  if (!wrapper) {
    return nullptr;
  }
  wrapper->initExtendedSlot(0, ObjectValue(*target));
  return wrapper;
}

enum GuestResourceClassSlots {
  GuestResourceClassSlot_Instance,
  GuestResourceClassSlot_ResourceType,
};

static ComponentInstance& GuestResourceClassInstance(
    const JSFunction& resourceClass) {
  return resourceClass.getExtendedSlot(GuestResourceClassSlot_Instance)
      .toObject()
      .as<WasmComponentInstanceObject>()
      .instance();
}

static ResourceTypeId GuestResourceClassType(const JSFunction& resourceClass) {
  return ResourceTypeId(uint32_t(
      resourceClass.getExtendedSlot(GuestResourceClassSlot_ResourceType)
          .toInt32()));
}

// The [[Construct]] of a guest resource class, which calls its [constructor]
// export. Its [[Call]] throws.
static bool GuestResourceClassConstruct(JSContext* cx, unsigned argc,
                                        Value* vp) {
  CallArgs args = CallArgsFromVp(argc, vp);
  if (!args.isConstructing()) {
    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                              JSMSG_CANT_CALL_CLASS_CONSTRUCTOR);
    return false;
  }
  RootedFunction resourceClass(cx, &args.callee().as<JSFunction>());
  const ComponentGuestResourceClass& guestClass =
      GuestResourceClassInstance(*resourceClass)
          .guestResourceClass(GuestResourceClassType(*resourceClass));
  RootedValue ctor(cx, ObjectOrNullValue(guestClass.constructorFunc));
  if (ctor.isNull()) {
    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                              JSMSG_WASM_COMPONENT_NO_CONSTRUCTOR);
    return false;
  }

  // A subclass's objects get its prototype.
  RootedObject newTarget(cx, &args.newTarget().toObject());
  RootedObject proto(cx);
  if (newTarget != resourceClass) {
    RootedValue protoValue(cx);
    if (!GetProperty(cx, newTarget, newTarget, cx->names().prototype,
                     &protoValue)) {
      return false;
    }
    if (protoValue.isObject()) {
      proto = &protoValue.toObject();
    }
  }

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
  RootedObject resource(cx, &args.rval().toObject());
  MOZ_ASSERT(resource->is<WasmComponentResourceObject>());
  return !proto || SetPrototype(cx, resource, proto);
}

static bool IsGuestResourceClass(const JSObject& obj) {
  return obj.is<JSFunction>() &&
         obj.as<JSFunction>().maybeNative() == GuestResourceClassConstruct;
}

// The cleanup callback of a guest resource class's FinalizationRegistry, the
// JS-API's "finalize a guest resource object", given the rep.
static bool GuestResourceCleanup(JSContext* cx, unsigned argc, Value* vp) {
  CallArgs args = CallArgsFromVp(argc, vp);
  JSFunction& resourceClass = args.callee()
                                  .as<JSFunction>()
                                  .getExtendedSlot(0)
                                  .toObject()
                                  .as<JSFunction>();
  ComponentInstance& instance = GuestResourceClassInstance(resourceClass);
  args.rval().setUndefined();
  if (instance.trapped()) {
    return true;
  }
  return instance.dropGuestResource(cx, GuestResourceClassType(resourceClass),
                                    args.get(0).toInt32());
}

WasmComponentResourceObject* ComponentInstance::createGuestResource(
    JSContext* cx, ResourceTypeId resourceType, int32_t rep,
    HandleObject proto) {
  const ComponentGuestResourceClass& guestClass =
      guestResourceClasses_[resourceType.index()];
  RootedObject classObj(cx, guestClass.classObj);
  RootedObject resourceProto(cx, proto ? proto.get() : guestClass.prototype);
  Rooted<FinalizationRegistryObject*> registry(
      cx, &guestClass.registry->as<FinalizationRegistryObject>());
  Rooted<WasmComponentResourceObject*> resource(
      cx,
      WasmComponentResourceObject::create(cx, classObj, resourceProto, rep));
  if (!resource) {
    return nullptr;
  }
  RootedValue target(cx, ObjectValue(*resource));
  RootedValue heldValue(cx, Int32Value(rep));
  if (!FinalizationRegistryObject::registerTarget(cx, registry, target,
                                                  heldValue, target)) {
    return nullptr;
  }
  return resource;
}

void ComponentInstance::detachGuestResource(
    ResourceTypeId resourceType,
    Handle<WasmComponentResourceObject*> resource) {
  MOZ_ASSERT(resource->hasRep() && resource->lendCount() == 0);
  resource->clearRep();
  Rooted<FinalizationRegistryObject*> registry(
      cx_, &guestResourceClasses_[resourceType.index()]
                .registry->as<FinalizationRegistryObject>());
  RootedValue token(cx_, ObjectValue(*resource));
  FinalizationRegistryObject::unregisterTarget(registry, token);
}

bool ComponentInstance::dropGuestResource(JSContext* cx,
                                          ResourceTypeId resourceType,
                                          int32_t rep) {
  if (trapped_) {
    ReportTrapError(cx, JSMSG_WASM_COMPONENT_TRAPPED);
    return false;
  }
  RootedValue dtor(
      cx, ObjectOrNullValue(guestResourceClasses_[resourceType.index()].dtor));
  if (dtor.isNull()) {
    return true;
  }
  RootedValue arg(cx, Int32Value(rep));
  RootedValue rval(cx);
  if (!Call(cx, dtor, UndefinedHandleValue, arg, &rval)) {
    trapped_ = true;
    return false;
  }
  return true;
}

enum CallbackConstructorSlots {
  // The JS-API's [[CallbackImplClass]], undefined until it is set after the
  // exports object is created.
  CallbackConstructorSlot_ImplClass,
  // The prototype of the callbacks it constructs.
  CallbackConstructorSlot_Prototype,
};

enum CallbackSlots {
  CallbackSlot_Impl,
  CallbackSlot_Func,
  // The callback constructor that constructed it, for the brand check.
  CallbackSlot_Constructor,
};

// A callback, which calls the call method of its impl.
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

// The [[Construct]] of a callback constructor, which constructs the guest's
// impl and wraps its call method in a callback. Its [[Call]] throws.
static bool CallbackConstructorConstruct(JSContext* cx, unsigned argc,
                                         Value* vp) {
  CallArgs args = CallArgsFromVp(argc, vp);
  if (!args.isConstructing()) {
    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                              JSMSG_CANT_CALL_CLASS_CONSTRUCTOR);
    return false;
  }
  JSFunction& callee = args.callee().as<JSFunction>();
  RootedValue implClass(
      cx, callee.getExtendedSlot(CallbackConstructorSlot_ImplClass));
  if (implClass.isUndefined()) {
    JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                              JSMSG_WASM_COMPONENT_CALLBACK_TOO_EARLY);
    return false;
  }
  RootedObject proto(
      cx,
      &callee.getExtendedSlot(CallbackConstructorSlot_Prototype).toObject());

  ConstructArgs implArgs(cx);
  if (!FillArgumentsFromArraylike(cx, implArgs, args)) {
    return false;
  }
  RootedObject impl(cx);
  if (!Construct(cx, implClass, implArgs, implClass, &impl)) {
    return false;
  }
  RootedValue func(cx);
  if (!GetProperty(cx, impl, impl, cx->names().call, &func)) {
    return false;
  }

  JSFunction* callback = NewFunctionWithProto(
      cx, CallCallback, 0, FunctionFlags::NATIVE_FUN, nullptr, nullptr, proto,
      gc::AllocKind::FUNCTION_EXTENDED);
  if (!callback) {
    return false;
  }
  callback->initExtendedSlot(CallbackSlot_Impl, ObjectValue(*impl));
  callback->initExtendedSlot(CallbackSlot_Func, func);
  callback->initExtendedSlot(CallbackSlot_Constructor, ObjectValue(callee));
  args.rval().setObject(*callback);
  return true;
}

// Creates a callback constructor, whose callbacks are functions that pass the
// brand check of the callback's resource type.
static JSFunction* CreateCallbackConstructor(JSContext* cx,
                                             Handle<JSAtom*> name) {
  RootedFunction ctor(
      cx, NewNativeConstructor(cx, CallbackConstructorConstruct, 1, name,
                               gc::AllocKind::FUNCTION_EXTENDED));
  if (!ctor) {
    return nullptr;
  }
  RootedObject proto(cx, NewPlainObjectWithProto(
                             cx, cx->global()->getFunctionPrototypeHandle()));
  if (!proto) {
    return nullptr;
  }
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

// Finds the func export named `prefix`, `label` and `suffix` concatenated, if
// there is one.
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
  ComponentImportScope scope(nullptr, /*resolveBuiltins=*/false);
  Rooted<ArrayObject*> exports(cx, NewDenseEmptyArray(cx));
  if (!exports) {
    return false;
  }
  RootedObject value(cx);
  for (const ComponentInstanceTypeExport& exp : instanceType.exports()) {
    mozilla::Span<const char> label = exp.name.name.utf8Bytes();
    value = nullptr;
    if (exp.desc.sort() == ComponentSort::Type &&
        exp.desc.asType().kind() == ComponentTypeKind::SubResource) {
      ResourceTypeId resourceType =
          component_->resourceTypeId(exp.desc.asType());
      if (hostResourceCtor(resourceType)) {
        return ReportCallbackError(cx, JSMSG_WASM_COMPONENT_NOT_A_CALLBACK,
                                   label);
      }
      if (!scope.resourceTypes.emplaceBack(label, resourceType)) {
        ReportOutOfMemory(cx);
        return false;
      }

      // The guest must implement the callback.
      const ComponentExport* ctor;
      const ComponentExport* call;
      if (!FindFuncExport(cx, *component_, "[constructor]", label, "", &ctor) ||
          !FindFuncExport(cx, *component_, "[method]", label, ".call", &call)) {
        return false;
      }
      if (!component_->hasExportWithName(label) ||
          component_->getExportByName(label).externDesc().sort() !=
              ComponentSort::Type ||
          !component_->getExportByName(label)
               .externDesc()
               .asType()
               .isAnyResource() ||
          !ctor || !call) {
        return ReportCallbackError(cx, JSMSG_WASM_COMPONENT_NO_CALLBACK_IMPL,
                                   label);
      }

      Rooted<JSAtom*> jsName(cx,
                             ComponentJSName(cx, exp.name, /*isType=*/true));
      if (!jsName) {
        return false;
      }
      JSFunction* callbackCtor = CreateCallbackConstructor(cx, jsName);
      if (!callbackCtor) {
        return false;
      }
      hostResourceTypes_[resourceType.index()].ctor = callbackCtor;
      hostResourceTypes_[resourceType.index()].brand =
          ComponentHostResourceType::Brand::Callback;
    } else if (exp.desc.sort() == ComponentSort::Func &&
               exp.name.annotations.contains(
                   ComponentNameAnnotation::Constructor)) {
      mozilla::Span<const char> resourceLabel = exp.name.resourceName();
      ResourceTypeId resourceType = scope.resourceType(resourceLabel);
      const ComponentExport* guestCtor;
      if (!FindFuncExport(cx, *component_, "[constructor]", resourceLabel, "",
                          &guestCtor)) {
        return false;
      }
      MOZ_ASSERT(guestCtor, "checked for the callback's resource type");
      if (!TakesSingleU64(exp.desc.asFunc().asFunc()) ||
          !TakesSingleU64(guestCtor->externDesc().asFunc().asFunc())) {
        return ReportCallbackError(
            cx, JSMSG_WASM_COMPONENT_BAD_CALLBACK_CONSTRUCTOR, resourceLabel);
      }
      RootedObject callbackCtor(cx, hostResourceCtor(resourceType));
      value = WrapCallable(cx, ConstructWithArgs, callbackCtor);
      if (!value) {
        return false;
      }
    } else {
      return ReportCallbackError(cx, JSMSG_WASM_COMPONENT_NOT_A_CALLBACK,
                                 label);
    }
    if (!NewbornArrayPush(cx, exports, ObjectOrNullValue(value))) {
      return false;
    }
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
      JSFunction& callbackCtor =
          hostResourceCtor(component_->resourceTypeId(exp.desc.asType()))
              ->as<JSFunction>();
      ResourceTypeId implType = component_->resourceTypeId(
          component_->getExportByName(exp.name.name.utf8Bytes())
              .externDesc()
              .asType());
      callbackCtor.setExtendedSlot(
          CallbackConstructorSlot_ImplClass,
          ObjectValue(*guestResourceClass(implType).classObj));
    }
  }
}

mozilla::Maybe<ComponentCast> ComponentInstance::castOf(
    const ComponentFuncType& funcType) const {
  if (funcType.paramTypes.length() != 1 ||
      funcType.paramTypes[0].kind() != ComponentTypeKind::Borrow ||
      !funcType.resultType) {
    return mozilla::Nothing();
  }
  ComponentType resultType = *funcType.resultType;
  if (resultType.kind() == ComponentTypeKind::Result) {
    ComponentResultType result = resultType.asResult();
    if (!result.type || result.errorType) {
      return mozilla::Nothing();
    }
    resultType = *result.type;
  }
  if (resultType.kind() != ComponentTypeKind::Own) {
    return mozilla::Nothing();
  }
  ComponentCast cast{
      component_->resourceTypeId(funcType.paramTypes[0].asBorrow()),
      component_->resourceTypeId(resultType.asOwn())};
  if (!hostResourceCtor(cast.from) || !hostResourceCtor(cast.to)) {
    return mozilla::Nothing();
  }
  return mozilla::Some(cast);
}

bool ComponentInstance::checkCastImport(
    JSContext* cx, const ComponentInstanceType& instanceType) const {
  for (const ComponentInstanceTypeExport& exp : instanceType.exports()) {
    if (exp.desc.sort() != ComponentSort::Func ||
        !castOf(exp.desc.asFunc().asFunc())) {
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

mozilla::Maybe<ComponentCast> ComponentInstance::importedCast(
    ComponentItem func, const ComponentFuncType& funcType) const {
  if (func.kind() != ComponentItem::ItemKind::Alias) {
    return mozilla::Nothing();
  }
  ComponentItem instance = component_->instances()[func.aliasInstanceIndex()];
  if (instance.kind() != ComponentItem::ItemKind::Import) {
    return mozilla::Nothing();
  }
  const ComponentImport& imp = component_->imports()[instance.itemIndex()];
  if (!IsJSCastBuiltin(*component_, imp.name(), imp.externDesc())) {
    return mozilla::Nothing();
  }
  mozilla::Maybe<ComponentCast> cast = castOf(funcType);
  MOZ_ASSERT(cast, "checked by checkCastImport");
  return cast;
}

// Whether InstanceofOperator with `ctor` is equivalent to checking for its
// prototype on the value's prototype chain, as long as nothing shadows
// %Function.prototype%[%Symbol.hasInstance%]. Returns the prototype if so.
static bool PrototypeBrand(JSContext* cx, HandleObject ctor,
                           MutableHandleObject proto) {
  proto.set(nullptr);
  if (!ctor->is<JSFunction>()) {
    return true;
  }
  RootedId prototypeId(cx, NameToId(cx->names().prototype));
  Rooted<mozilla::Maybe<PropertyDescriptor>> desc(cx);
  if (!GetOwnPropertyDescriptor(cx, ctor, prototypeId, &desc)) {
    return false;
  }
  if (desc.isNothing() || !desc->isDataDescriptor() || desc->writable() ||
      desc->configurable() || !desc->value().isObject()) {
    return true;
  }

  NativeObject* holder;
  PropertyResult hasInstance;
  if (!LookupPropertyPure(
          cx, ctor, PropertyKey::Symbol(cx->wellKnownSymbols().hasInstance),
          &holder, &hasInstance) ||
      !hasInstance.isNativeProperty() ||
      holder != &cx->global()->getPrototype(JSProto_Function)) {
    return true;
  }
  proto.set(&desc->value().toObject());
  return true;
}

bool ComponentInstance::setHostResourceCtor(JSContext* cx,
                                            ResourceTypeId resourceType,
                                            HandleObject ctor) {
  RootedObject proto(cx);
  if (!PrototypeBrand(cx, ctor, &proto)) {
    return false;
  }
  ComponentHostResourceType& hostType =
      hostResourceTypes_[resourceType.index()];
  hostType.ctor = ctor;
  hostType.proto = proto;
  hostType.brand = proto ? ComponentHostResourceType::Brand::Prototype
                         : ComponentHostResourceType::Brand::Instanceof;
  return true;
}

bool ComponentInstance::isHostResource(JSContext* cx,
                                       ResourceTypeId resourceType,
                                       HandleValue value, bool* result) const {
  using Brand = ComponentHostResourceType::Brand;
  const ComponentHostResourceType& hostType =
      hostResourceTypes_[resourceType.index()];
  MOZ_ASSERT(hostType.ctor);
  switch (hostType.brand) {
    case Brand::Instanceof: {
      RootedObject ctor(cx, hostType.ctor);
      return InstanceofOperator(cx, ctor, value, result);
    }
    case Brand::Prototype: {
      *result = false;
      if (!value.isObject()) {
        return true;
      }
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
      RootedObject proto(cx, hostType.proto);
      return IsPrototypeOf(cx, proto, obj, result);
    }
    case Brand::Callback: {
      *result = IsNativeFunction(value, CallCallback) &&
                &value.toObject()
                        .as<JSFunction>()
                        .getExtendedSlot(CallbackSlot_Constructor)
                        .toObject() == hostType.ctor;
      return true;
    }
  }
  MOZ_CRASH("unexpected brand");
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
  size_t numResourceTypes = component_->resourceTypes().length();
  if (!importValues.resize(component_->imports().length()) ||
      !hostResourceTypes_.resize(numResourceTypes) ||
      !guestResourceClasses_.resize(numResourceTypes)) {
    ReportOutOfMemory(cx);
    return false;
  }

  ComponentImportScope scope(importObj, /*resolveBuiltins=*/true);
  for (size_t i = 0; i < component_->imports().length(); i++) {
    const ComponentImport& imp = component_->imports()[i];
    if (!readImport(cx, scope, imp.name(), imp.externDesc(), importValues[i])) {
      return false;
    }
  }
  return true;
}

bool ComponentInstance::readImport(JSContext* cx, ComponentImportScope& scope,
                                   const ComponentName& name,
                                   const ComponentExternDesc& desc,
                                   MutableHandleObject result) {
  using Annot = ComponentNameAnnotation;
  AutoCheckRecursionLimit recursion(cx);
  if (!recursion.check(cx)) {
    return false;
  }

  ComponentNameAnnotations annots = name.annotations;
  result.set(nullptr);

  if (scope.resolveBuiltins && IsJSCallbacksBuiltin(*component_, name, desc)) {
    return readCallbacksImport(cx, desc.asInstance().asInstance(), result);
  }
  if (scope.resolveBuiltins && IsJSCastBuiltin(*component_, name, desc)) {
    return checkCastImport(cx, desc.asInstance().asInstance());
  }

  // Type imports are only read if they declare a new resource type, which is
  // read from a constructor.
  mozilla::Maybe<ResourceTypeId> resourceType;
  if (desc.sort() == ComponentSort::Type) {
    ComponentType type = desc.asType();
    if (type.kind() != ComponentTypeKind::SubResource) {
      return true;
    }
    resourceType.emplace(component_->resourceTypeId(type));
    if (!scope.resourceTypes.emplaceBack(name.name.utf8Bytes(),
                                         *resourceType)) {
      ReportOutOfMemory(cx);
      return false;
    }
    if (hostResourceCtor(*resourceType)) {
      return true;
    }
  }

  Rooted<JSAtom*> jsName(
      cx, ComponentJSName(cx, name, desc.sort() == ComponentSort::Type));
  if (!jsName) {
    return false;
  }
  RootedId nameId(cx, AtomToId(jsName));

  // Functions of a host resource are read from its constructor, rather than
  // the object of the scope. A method is called with its first argument as
  // the receiver, and a constructor is constructed.
  bool isConstructor = annots.contains(Annot::Constructor);
  bool isMethod = annots.contains(Annot::Method);
  RootedValue value(cx);
  RootedObject lookupTarget(cx, scope.object);
  mozilla::Maybe<std::string_view> builtinPath;
  if (scope.resolveBuiltins) {
    builtinPath = JSGlobalBuiltinPath(*component_, name);
  }
  if (builtinPath) {
    if (!ResolveJSGlobalBuiltin(cx, realm_->maybeGlobal(), *builtinPath,
                                &value)) {
      return false;
    }
    lookupTarget = nullptr;
  } else if (isConstructor || isMethod || annots.contains(Annot::Static)) {
    RootedObject ctor(
        cx, hostResourceCtor(scope.resourceType(name.resourceName())));
    MOZ_ASSERT(ctor);
    if (isConstructor) {
      value.setObject(*ctor);
      lookupTarget = nullptr;
    } else if (isMethod) {
      RootedValue proto(cx);
      if (!GetProperty(cx, ctor, ctor, cx->names().prototype, &proto)) {
        return false;
      }
      if (!proto.isObject()) {
        return ReportBadImportType(cx, jsName, "method of a class");
      }
      lookupTarget = &proto.toObject();
    } else {
      lookupTarget = ctor;
    }
  }

  if (lookupTarget) {
    bool isGetter = annots.contains(Annot::Get);
    if (isGetter || annots.contains(Annot::Set)) {
      if (!FindAccessor(cx, lookupTarget, nameId, isGetter, &value)) {
        return false;
      }
    } else if (!GetProperty(cx, lookupTarget, lookupTarget, nameId, &value)) {
      return false;
    }
  }

  if (resourceType) {
    if (!IsCallable(value)) {
      return ReportBadImportType(cx, jsName, "constructor");
    }
    RootedObject ctor(cx, &value.toObject());
    if (IsGuestResourceClass(*ctor)) {
      JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                JSMSG_WASM_COMPONENT_RESOURCE_CLASS_IMPORT);
      return false;
    }
    return setHostResourceCtor(cx, *resourceType, ctor);
  }

  if (desc.sort() == ComponentSort::Instance) {
    if (!value.isObject()) {
      return ReportBadImportType(cx, jsName, "object");
    }
    RootedObject instanceObj(cx, &value.toObject());
    ComponentImportScope instanceScope(instanceObj,
                                       /*resolveBuiltins=*/false);
    Rooted<ArrayObject*> exports(cx, NewDenseEmptyArray(cx));
    if (!exports) {
      return false;
    }
    RootedObject exportValue(cx);
    for (const ComponentInstanceTypeExport& exp :
         desc.asInstance().asInstance().exports()) {
      if (!readImport(cx, instanceScope, exp.name, exp.desc, &exportValue) ||
          !NewbornArrayPush(cx, exports, ObjectOrNullValue(exportValue))) {
        return false;
      }
    }
    result.set(exports);
    return true;
  }

  // Validation only allows importing types, functions and instances.
  MOZ_RELEASE_ASSERT(desc.sort() == ComponentSort::Func);
  if (!IsCallable(value) || (isConstructor && !IsConstructor(value))) {
    return true;
  }
  RootedObject callable(cx, &value.toObject());
  if (isConstructor) {
    result.set(WrapCallable(cx, ConstructWithArgs, callable));
  } else if (isMethod) {
    result.set(WrapCallable(cx, CallWithFirstArgAsReceiver, callable));
  } else {
    result.set(callable);
  }
  return !!result;
}

bool ComponentInstance::getImportedFunc(JSContext* cx,
                                        ComponentInstantiation& instantiation,
                                        ComponentItem func,
                                        MutableHandleObject result) const {
  // Walk up the export aliases to the import they come from, and then back
  // down through the arrays that readImport read for each instance.
  Vector<uint32_t, 4, SystemAllocPolicy> exportIndices;
  ComponentItem item = func;
  while (item.kind() == ComponentItem::ItemKind::Alias) {
    MOZ_RELEASE_ASSERT(item.aliasKind() == ComponentAliasKind::Export);
    if (!exportIndices.append(item.itemIndex())) {
      ReportOutOfMemory(cx);
      return false;
    }
    item = component_->instances()[item.aliasInstanceIndex()];
  }
  MOZ_RELEASE_ASSERT(item.kind() == ComponentItem::ItemKind::Import);

  JSObject* value = instantiation.importValues[item.itemIndex()];
  for (size_t i = exportIndices.length(); i > 0; i--) {
    value = value->as<ArrayObject>()
                .getDenseElement(exportIndices[i - 1])
                .toObjectOrNull();
  }
  result.set(value);
  return true;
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

  // A cast is lowered without its import, and the JS-API links a function
  // that traps for an import that isn't callable.
  const ComponentFuncType& funcType =
      component_->getTypeForFunc(lowered.funcIndex).asFunc();
  mozilla::Maybe<ComponentCast> cast = importedCast(func, funcType);
  RootedObject hostCallable(cx);
  if (!cast) {
    if (!getImportedFunc(cx, instantiation, func, &hostCallable)) {
      return false;
    }
    if (!hostCallable) {
      return GenerateDummyLoweredFunc(cx, &coreFuncType, val);
    }
  }

  Rooted<WasmComponentInstanceObject*> instanceObj(cx, object());
  ComponentCanonOptValues opts(cx);
  RootedFunction result(cx);
  if (!getCanonOptValues(cx, instantiation, lowered.canonOpts, &opts) ||
      !(cast ? CreateCastFunction(cx, instanceObj, funcType, lowered, *cast,
                                  opts, &result)
             : CreateLoweredFunction(cx, instanceObj, funcType, lowered,
                                     hostCallable, opts, &result))) {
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

  // Dropping an owned resource of a resource type defined by the component
  // calls its destructor.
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
          component_->resourceTypeId(resourceType),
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
          cx, exportsObj, component_->coreExportAliasName(item), val);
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

  for (const ComponentExport& exp : component_->exports()) {
    if (exp.externDesc().sort() != ComponentSort::Type ||
        !exp.externDesc().asType().isAnyResource()) {
      continue;
    }
    ResourceTypeId id = component_->resourceTypeId(exp.externDesc().asType());
    if (component_->resourceTypes()[id.index()].kind() !=
        ComponentTypeKind::Resource) {
      JS_ReportErrorNumberASCII(cx, GetErrorMessage, nullptr,
                                JSMSG_WASM_COMPONENT_RESOURCE_EXPORT);
      return false;
    }
  }

  if (!instantiation.loweredFuncs.resize(component_->coreFuncs().length()) ||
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
    Handle<JSAtom*> name, bool takesSelf, MutableHandleFunction result) {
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
                              takesSelf, result);
}

// The JS-API's "create a guest resource class", without its members, for the
// resource type `resourceType`.
static JSFunction* CreateGuestResourceClass(
    JSContext* cx, Handle<WasmComponentInstanceObject*> instanceObj,
    ResourceTypeId resourceType, Handle<JSAtom*> name, uint32_t arity,
    MutableHandleObject proto) {
  RootedFunction resourceClass(
      cx, NewNativeConstructor(cx, GuestResourceClassConstruct, arity, name,
                               gc::AllocKind::FUNCTION_EXTENDED));
  if (!resourceClass) {
    return nullptr;
  }
  resourceClass->initExtendedSlot(GuestResourceClassSlot_Instance,
                                  ObjectValue(*instanceObj));
  resourceClass->initExtendedSlot(GuestResourceClassSlot_ResourceType,
                                  Int32Value(int32_t(resourceType.index())));

  proto.set(NewPlainObject(cx));
  if (!proto) {
    return nullptr;
  }
  RootedValue protoValue(cx, ObjectValue(*proto));
  RootedValue classValue(cx, ObjectValue(*resourceClass));
  RootedValue nameValue(cx, StringValue(name));
  RootedId toStringTagId(
      cx, PropertyKey::Symbol(cx->wellKnownSymbols().toStringTag));
  if (!DefineDataProperty(cx, proto, toStringTagId, nameValue,
                          JSPROP_READONLY) ||
      !DefineDataProperty(cx, proto, cx->names().constructor, classValue, 0) ||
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

// The number of parameters of the [constructor] export of the resource type
// named `label`, or 0 if there is none.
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

bool ComponentInstance::createGuestResourceClasses(
    JSContext* cx, ComponentInstantiation& instantiation) {
  using Annot = ComponentNameAnnotation;
  Rooted<WasmComponentInstanceObject*> instanceObj(cx, object());

  // The resource types exported so far, by name.
  mozilla::Vector<std::pair<mozilla::Span<const char>, ResourceTypeId>, 4,
                  SystemAllocPolicy>
      resourceTypes;
  auto resourceTypeNamed = [&](mozilla::Span<const char> label) {
    for (const auto& [name, resourceType] : resourceTypes) {
      if (name == label) {
        return resourceType;
      }
    }
    MOZ_CRASH("validation requires a preceding resource type export");
  };

  for (const ComponentExport& exp : component_->exports()) {
    ComponentNameAnnotations annots = exp.name().annotations;
    if (exp.externDesc().sort() == ComponentSort::Type) {
      ComponentType type = exp.externDesc().asType();
      if (!type.isAnyResource()) {
        continue;
      }
      ResourceTypeId resourceType = component_->resourceTypeId(type);
      if (!resourceTypes.emplaceBack(exp.name().name.utf8Bytes(),
                                     resourceType)) {
        ReportOutOfMemory(cx);
        return false;
      }
      ComponentGuestResourceClass& guestClass =
          guestResourceClasses_[resourceType.index()];
      if (guestClass.classObj) {
        continue;
      }

      Rooted<JSAtom*> name(cx,
                           ComponentJSName(cx, exp.name(), /*isType=*/true));
      if (!name) {
        return false;
      }
      RootedObject proto(cx);
      RootedFunction resourceClass(
          cx, CreateGuestResourceClass(
                  cx, instanceObj, resourceType, name,
                  GuestResourceConstructorArity(*component_,
                                                exp.name().name.utf8Bytes()),
                  &proto));
      if (!resourceClass) {
        return false;
      }

      mozilla::Maybe<uint32_t> dtorIndex =
          component_->resourceTypes()[resourceType.index()]
              .asResource()
              .dtorIndex();
      RootedValue dtor(cx);
      if (dtorIndex &&
          !getCoreItemJSValue(
              cx, instantiation,
              ComponentSortIndex(ComponentSort::CoreFunction, *dtorIndex),
              &dtor)) {
        return false;
      }

      RootedFunction cleanup(
          cx, NewNativeFunction(cx, GuestResourceCleanup, 1, nullptr,
                                gc::AllocKind::FUNCTION_EXTENDED));
      if (!cleanup) {
        return false;
      }
      cleanup->initExtendedSlot(0, ObjectValue(*resourceClass));
      RootedValue registryCtor(
          cx, ObjectOrNullValue(GlobalObject::getOrCreateConstructor(
                  cx, JSProto_FinalizationRegistry)));
      if (registryCtor.isNull()) {
        return false;
      }
      ConstructArgs registryArgs(cx);
      if (!registryArgs.init(cx, 1)) {
        return false;
      }
      registryArgs[0].setObject(*cleanup);
      RootedObject registry(cx);
      if (!Construct(cx, registryCtor, registryArgs, registryCtor, &registry)) {
        return false;
      }

      guestClass.classObj = resourceClass;
      guestClass.prototype = proto;
      guestClass.dtor = dtor.isObject() ? &dtor.toObject() : nullptr;
      guestClass.registry = registry;
      continue;
    }

    bool isMethod = annots.contains(Annot::Method);
    if (!annots.contains(Annot::Constructor) && !isMethod &&
        !annots.contains(Annot::Static)) {
      continue;
    }
    if (annots.contains(Annot::Get) || annots.contains(Annot::Set)) {
      JS_ReportErrorASCII(cx,
                          "resource accessor exports are not supported yet");
      return false;
    }

    ResourceTypeId resourceType = resourceTypeNamed(exp.name().resourceName());
    ComponentGuestResourceClass& guestClass =
        guestResourceClasses_[resourceType.index()];
    Rooted<JSAtom*> name(cx, ComponentJSName(cx, exp.name(), /*isType=*/false));
    if (!name) {
      return false;
    }
    if (!annots.contains(Annot::Constructor) && IsReservedClassMember(name)) {
      // TODO(wasm-cm): The JS-API exports these on the exports object, once it
      // gives them a JS name there.
      JS_ReportErrorASCII(
          cx, "resource members with reserved names are not supported yet");
      return false;
    }
    RootedFunction func(cx);
    if (!createLiftedFunction(cx, instantiation, exp.item().index, name,
                              isMethod, &func)) {
      return false;
    }
    if (annots.contains(Annot::Constructor)) {
      guestClass.constructorFunc = func;
      continue;
    }
    RootedObject target(
        cx, isMethod ? guestClass.prototype.get() : guestClass.classObj.get());
    RootedValue funcValue(cx, ObjectValue(*func));
    RootedId nameId(cx, AtomToId(name));
    if (!DefineDataProperty(cx, target, nameId, funcValue, 0)) {
      return false;
    }
  }
  return true;
}

// Whether the JS-API's "create the exports object" defines `exp` as a property
// of the exports object, rather than as a member of a guest resource class or
// not at all.
static bool IsExportsObjectProperty(const ComponentExport& exp) {
  using Annot = ComponentNameAnnotation;
  ComponentNameAnnotations annots = exp.name().annotations;
  if (annots.contains(Annot::Constructor) || annots.contains(Annot::Method) ||
      annots.contains(Annot::Static)) {
    return false;
  }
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
    if (!IsExportsObjectProperty(exp)) {
      continue;
    }
    ComponentNameAnnotations annots = exp.name().annotations;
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
            *guestResourceClass(component_->resourceTypeId(type)).classObj);
      } break;
      case ComponentSort::Func: {
        RootedFunction func(cx);
        if (!createLiftedFunction(cx, instantiation, exp.item().index, key,
                                  /*takesSelf=*/false, &func)) {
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
    // A binding cannot be an accessor, so property exports have none.
    ComponentNameAnnotations annots = exp.name().annotations;
    if (!IsExportsObjectProperty(exp) || annots.contains(Annot::Get) ||
        annots.contains(Annot::Set)) {
      continue;
    }
    name = ComponentJSName(cx, exp.name(),
                           exp.externDesc().sort() == ComponentSort::Type);
    if (!name) {
      return false;
    }
    // External ids can give several exports the same name.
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

bool wasm::GetComponentImportsForESM(
    JSContext* cx, const Component& component,
    MutableHandle<JS::StackGCVector<std::pair<JSString*, JSString*>>> imports) {
  MOZ_ASSERT(imports.empty());

  Rooted<JSAtom*> specifier(cx);
  Rooted<JSAtom*> name(cx);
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

    // An instance is imported as a named import for each of its exports, and
    // anything else as the default export.
    if (desc.sort() != ComponentSort::Instance) {
      if (!imports.emplaceBack(specifier.get(), cx->names().default_)) {
        ReportOutOfMemory(cx);
        return false;
      }
      continue;
    }
    for (const ComponentInstanceTypeExport& exp :
         desc.asInstance().asInstance().exports()) {
      if (!IsESMImport(component, exp.name, exp.desc,
                       /*resolveBuiltins=*/false)) {
        continue;
      }
      name =
          ComponentJSName(cx, exp.name, exp.desc.sort() == ComponentSort::Type);
      if (!name) {
        return false;
      }
      if (!imports.emplaceBack(specifier.get(), name.get())) {
        ReportOutOfMemory(cx);
        return false;
      }
    }
  }
  return true;
}

#  ifdef NIGHTLY_BUILD
// https://github.com/WebAssembly/component-model/blob/main/design/mvp/JS-Reference.md#webassembly-esm-integration
bool js::WasmComponentExecute(JSContext* cx, Handle<ModuleObject*> record) {
  const Component& component =
      record->moduleSource()->as<WasmComponentObject>().component();

  // The values of the imported bindings are put in an imports object, from
  // which instantiation reads them as it does with the JS-API.
  // record.[[ImportEntries]] is built from the same imports, so it is walked in
  // lockstep here.
  size_t entryIndex = 0;
  auto readImportEntry = [&](MutableHandleValue value) {
    MOZ_RELEASE_ASSERT(entryIndex < record->importEntries().size());
    const ImportEntry& import = record->importEntries()[entryIndex++];
    Rooted<ResolvedBindingObject*> binding(
        cx, ResolveWasmModuleImport(cx, record, import));
    return binding && GetResolvedBindingValue(cx, binding, value);
  };

  RootedObject importObj(cx, NewPlainObjectWithProto(cx, nullptr));
  if (!importObj) {
    return false;
  }
  RootedId name(cx);
  RootedValue value(cx);
  for (const ComponentImport& imp : component.imports()) {
    const ComponentExternDesc& desc = imp.externDesc();
    if (!IsESMImport(component, imp.name(), desc, /*resolveBuiltins=*/true)) {
      continue;
    }

    if (desc.sort() == ComponentSort::Instance) {
      RootedObject instanceObj(cx, NewPlainObjectWithProto(cx, nullptr));
      if (!instanceObj) {
        return false;
      }
      for (const ComponentInstanceTypeExport& exp :
           desc.asInstance().asInstance().exports()) {
        if (!IsESMImport(component, exp.name, exp.desc,
                         /*resolveBuiltins=*/false)) {
          continue;
        }
        JSAtom* exportName = ComponentJSName(
            cx, exp.name, exp.desc.sort() == ComponentSort::Type);
        if (!exportName) {
          return false;
        }
        name = AtomToId(exportName);
        if (!readImportEntry(&value) ||
            !DefineDataProperty(cx, instanceObj, name, value)) {
          return false;
        }
      }
      value.setObject(*instanceObj);
    } else if (!readImportEntry(&value)) {
      return false;
    }

    JSAtom* importName =
        ComponentJSName(cx, imp.name(), desc.sort() == ComponentSort::Type);
    if (!importName) {
      return false;
    }
    name = AtomToId(importName);
    if (!DefineDataProperty(cx, importObj, name, value)) {
      return false;
    }
  }
  MOZ_ASSERT(entryIndex == record->importEntries().size());

  RootedObject proto(cx, GlobalObject::getOrCreatePrototype(
                             cx, JSProto_WasmComponentInstance));
  if (!proto) {
    return false;
  }
  Rooted<WasmComponentInstanceObject*> instance(cx);
  if (!component.instantiate(cx, proto, importObj, &instance)) {
    return false;
  }

  // Each binding holds the property of the exports object of the same name.
  RootedObject exportsObj(cx, &instance->exportsObj());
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
