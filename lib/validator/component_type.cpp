// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- component_type.cpp - Type / descriptor / declarator validation ----===//
//
// Validation of type definitions, extern descriptors, and declaration bodies.
//
//===----------------------------------------------------------------------===//

#include "common/component_valtype.h"
#include "common/errinfo.h"
#include "common/spdlog.h"
#include "validator/validator.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <unordered_set>
#include <vector>

namespace WasmEdge {
namespace Validator {

using namespace std::literals;

namespace {

// Label validity + case-insensitive uniqueness within one type definition.
Expect<void> checkLabel(std::string_view Label,
                        std::unordered_set<std::string> &Seen,
                        std::string_view Where, ErrCode::Value EmptyCode,
                        ErrCode::Value DupCode) noexcept {
  if (Label.empty()) {
    spdlog::error(EmptyCode);
    spdlog::error("    {} label cannot be empty."sv, Where);
    return Unexpect(EmptyCode);
  }
  if (!Component::ExternName::isKebabString(Label)) {
    spdlog::error(ErrCode::Value::ComponentNameNotKebab);
    spdlog::error("    {} label '{}' is not in kebab case."sv, Where, Label);
    return Unexpect(ErrCode::Value::ComponentNameNotKebab);
  }
  std::string Lower(Label);
  std::transform(
      Lower.begin(), Lower.end(), Lower.begin(),
      [](unsigned char C) { return static_cast<char>(std::tolower(C)); });
  if (!Seen.insert(std::move(Lower)).second) {
    spdlog::error(DupCode);
    spdlog::error("    {} label '{}' conflicts with a previous label."sv, Where,
                  Label);
    return Unexpect(DupCode);
  }
  return {};
}

} // namespace

Expect<void>
Validator::validate(const AST::Component::DefValType &DVT) noexcept {
  std::unordered_set<std::string> Seen;
  if (DVT.isPrimValType()) {
    return CompCtx.validate(ComponentValType(DVT.getPrimValType()));
  }
  if (DVT.isRecordTy()) {
    const auto &Rec = DVT.getRecord();
    if (Rec.LabelTypes.empty()) {
      spdlog::error(ErrCode::Value::ComponentRecordMustHaveField);
      spdlog::error("    Record type must have at least one field."sv);
      return Unexpect(ErrCode::Value::ComponentRecordMustHaveField);
    }
    for (const auto &LT : Rec.LabelTypes) {
      EXPECTED_TRY(
          checkLabel(LT.getLabel(), Seen, "Record field"sv,
                     ErrCode::Value::ComponentRecordFieldNameEmpty,
                     ErrCode::Value::ComponentRecordFieldNameConflict));
      EXPECTED_TRY(CompCtx.validate(LT.getValType()));
    }
    return {};
  }
  if (DVT.isVariantTy()) {
    const auto &Var = DVT.getVariant();
    if (Var.Cases.empty()) {
      spdlog::error(ErrCode::Value::ComponentVariantMustHaveCase);
      spdlog::error("    Variant type must have at least one case."sv);
      return Unexpect(ErrCode::Value::ComponentVariantMustHaveCase);
    }
    for (const auto &[Label, Ty] : Var.Cases) {
      EXPECTED_TRY(
          checkLabel(Label, Seen, "Variant case"sv,
                     ErrCode::Value::ComponentVariantCaseNameEmpty,
                     ErrCode::Value::ComponentVariantCaseNameConflict));
      if (Ty.has_value()) {
        EXPECTED_TRY(CompCtx.validate(*Ty));
      }
    }
    return {};
  }
  if (DVT.isListTy()) {
    const auto &List = DVT.getList();
    if (List.Len.has_value() && *List.Len == 0) {
      spdlog::error(ErrCode::Value::ComponentInvalidTypeReference);
      spdlog::error("    Fixed-length list must have a non-zero length."sv);
      return Unexpect(ErrCode::Value::ComponentInvalidTypeReference);
    }
    if (List.Len.has_value() &&
        *List.Len > Component::Context::MaxFixedListElems) {
      spdlog::error(ErrCode::Value::ComponentFixedListTooLarge);
      spdlog::error("    Fixed-length list of {} elements exceeds the limit "
                    "of {}."sv,
                    *List.Len, Component::Context::MaxFixedListElems);
      return Unexpect(ErrCode::Value::ComponentFixedListTooLarge);
    }
    return CompCtx.validate(List.ValTy);
  }
  if (DVT.isTupleTy()) {
    const auto &Tup = DVT.getTuple();
    if (Tup.Types.empty()) {
      spdlog::error(ErrCode::Value::ComponentTupleMustHaveType);
      spdlog::error("    Tuple type must have at least one element."sv);
      return Unexpect(ErrCode::Value::ComponentTupleMustHaveType);
    }
    for (const auto &Ty : Tup.Types) {
      EXPECTED_TRY(CompCtx.validate(Ty));
    }
    return {};
  }
  if (DVT.isFlagsTy()) {
    const auto &Flags = DVT.getFlags();
    if (Flags.Labels.empty()) {
      spdlog::error(ErrCode::Value::ComponentFlagsMustHaveEntry);
      spdlog::error("    Flags type must have at least one label."sv);
      return Unexpect(ErrCode::Value::ComponentFlagsMustHaveEntry);
    }
    if (Flags.Labels.size() > 32) {
      spdlog::error(ErrCode::Value::ComponentCannotHaveMoreThan32Flags);
      spdlog::error("    Flags type has {} labels."sv, Flags.Labels.size());
      return Unexpect(ErrCode::Value::ComponentCannotHaveMoreThan32Flags);
    }
    for (const auto &Label : Flags.Labels) {
      EXPECTED_TRY(checkLabel(Label, Seen, "Flags"sv,
                              ErrCode::Value::ComponentFlagNameEmpty,
                              ErrCode::Value::ComponentFlagNameConflict));
    }
    return {};
  }
  if (DVT.isEnumTy()) {
    const auto &Enum = DVT.getEnum();
    if (Enum.Labels.empty()) {
      spdlog::error(ErrCode::Value::ComponentEnumMustHaveVariant);
      spdlog::error("    Enum type must have at least one label."sv);
      return Unexpect(ErrCode::Value::ComponentEnumMustHaveVariant);
    }
    for (const auto &Label : Enum.Labels) {
      EXPECTED_TRY(checkLabel(Label, Seen, "Enum"sv,
                              ErrCode::Value::ComponentEnumTagNameEmpty,
                              ErrCode::Value::ComponentEnumTagNameConflict));
    }
    return {};
  }
  if (DVT.isOptionTy()) {
    return CompCtx.validate(DVT.getOption().ValTy);
  }
  if (DVT.isResultTy()) {
    const auto &Res = DVT.getResult();
    if (Res.ValTy.has_value()) {
      EXPECTED_TRY(CompCtx.validate(*Res.ValTy));
    }
    if (Res.ErrTy.has_value()) {
      EXPECTED_TRY(CompCtx.validate(*Res.ErrTy));
    }
    return {};
  }
  if (DVT.isOwnTy() || DVT.isBorrowTy()) {
    const uint32_t Idx = DVT.isOwnTy() ? DVT.getOwn().Idx : DVT.getBorrow().Idx;
    const auto *Entry = CompCtx.getTop().getType(Idx);
    if (Entry == nullptr) {
      spdlog::error(ErrCode::Value::ComponentTypeIndexOutOfBounds);
      spdlog::error("    own/borrow type index {} out of bounds (size {})."sv,
                    Idx, CompCtx.getTop().Types.size());
      return Unexpect(ErrCode::Value::ComponentTypeIndexOutOfBounds);
    }
    if (!Entry->isResource()) {
      spdlog::error(ErrCode::Value::ComponentNotResourceType);
      spdlog::error(
          "    own/borrow type index {} does not refer to a resource type."sv,
          Idx);
      return Unexpect(ErrCode::Value::ComponentNotResourceType);
    }
    return {};
  }
  if (DVT.isStreamTy()) {
    const auto &S = DVT.getStream();
    if (S.ValTy.has_value()) {
      if (S.ValTy->isPrimValType() &&
          S.ValTy->getPrimValType() == PrimValType::Char) {
        // Temporary spec limitation (component-model PR #607).
        spdlog::error(ErrCode::Value::ComponentStreamCharInvalid);
        spdlog::error("    The stream element type cannot be `char`."sv);
        return Unexpect(ErrCode::Value::ComponentStreamCharInvalid);
      }
      EXPECTED_TRY(CompCtx.validate(*S.ValTy));
      // A borrow outlives no call once it is carried by a stream.
      if (CompCtx.hasBorrow({*S.ValTy, &CompCtx.getTop(), nullptr})) {
        spdlog::error(ErrCode::Value::ComponentStreamFutureContainsBorrow);
        spdlog::error(
            "    The stream element type cannot contain a `borrow`."sv);
        return Unexpect(ErrCode::Value::ComponentStreamFutureContainsBorrow);
      }
    }
    return {};
  }
  if (DVT.isFutureTy()) {
    const auto &F = DVT.getFuture();
    if (F.ValTy.has_value()) {
      EXPECTED_TRY(CompCtx.validate(*F.ValTy));
      if (CompCtx.hasBorrow({*F.ValTy, &CompCtx.getTop(), nullptr})) {
        spdlog::error(ErrCode::Value::ComponentStreamFutureContainsBorrow);
        spdlog::error(
            "    The future element type cannot contain a `borrow`."sv);
        return Unexpect(ErrCode::Value::ComponentStreamFutureContainsBorrow);
      }
    }
    return {};
  }
  if (DVT.isMapTy()) {
    // keytype ::= bool | s8 .. u64 | char | string.
    const auto &Map = DVT.getMap();
    switch (Map.KeyTy.getCode()) {
    case ComponentTypeCode::Bool:
    case ComponentTypeCode::S8:
    case ComponentTypeCode::U8:
    case ComponentTypeCode::S16:
    case ComponentTypeCode::U16:
    case ComponentTypeCode::S32:
    case ComponentTypeCode::U32:
    case ComponentTypeCode::S64:
    case ComponentTypeCode::U64:
    case ComponentTypeCode::Char:
    case ComponentTypeCode::String:
      break;
    default:
      spdlog::error(ErrCode::Value::ComponentInvalidMapKeyType);
      spdlog::error("    Map key type is not one of the key types."sv);
      return Unexpect(ErrCode::Value::ComponentInvalidMapKeyType);
    }
    EXPECTED_TRY(CompCtx.validate(Map.KeyTy));
    EXPECTED_TRY(CompCtx.validate(Map.ValTy));
    // The value of a duplicate key is dropped, so it must own nothing.
    if (CompCtx.hasHandle({Map.ValTy, &CompCtx.getTop(), nullptr})) {
      spdlog::error(ErrCode::Value::ComponentMapValueContainsHandle);
      spdlog::error("    The map value type cannot contain a handle."sv);
      return Unexpect(ErrCode::Value::ComponentMapValueContainsHandle);
    }
    return {};
  }
  spdlog::error(ErrCode::Value::ComponentNotImplValidator);
  spdlog::error("    This defined value type is not supported yet."sv);
  return Unexpect(ErrCode::Value::ComponentNotImplValidator);
}

Expect<void> Validator::validate(const AST::Component::FuncType &FT) noexcept {
  std::unordered_set<std::string> Seen;
  for (const auto &Param : FT.getParamList()) {
    if (Param.getLabel().empty()) {
      spdlog::error(ErrCode::Value::ComponentFuncParamNameEmpty);
      spdlog::error("    Function parameter name cannot be empty."sv);
      return Unexpect(ErrCode::Value::ComponentFuncParamNameEmpty);
    }
    EXPECTED_TRY(checkLabel(Param.getLabel(), Seen, "Function parameter"sv,
                            ErrCode::Value::ComponentFuncParamNameEmpty,
                            ErrCode::Value::ComponentFuncParamNameConflict));
    EXPECTED_TRY(CompCtx.validate(Param.getValType()));
  }
  if (const auto &Result = FT.getResult(); Result.has_value()) {
    EXPECTED_TRY(CompCtx.validate(*Result));
    if (CompCtx.hasBorrow({*Result, &CompCtx.getTop(), nullptr})) {
      spdlog::error(ErrCode::Value::ComponentFuncResultContainsBorrow);
      spdlog::error("    Function results cannot contain borrow handles."sv);
      return Unexpect(ErrCode::Value::ComponentFuncResultContainsBorrow);
    }
  }
  return {};
}

Expect<void>
Validator::validate(const AST::Component::ResourceType &RT) noexcept {
  if (CompCtx.getTop().Kind != Component::ScopeKind::Component) {
    spdlog::error(ErrCode::Value::ComponentResourceOutsideComponent);
    spdlog::error(
        "    Resource types cannot be defined in component or instance types."sv);
    return Unexpect(ErrCode::Value::ComponentResourceOutsideComponent);
  }
  if (RT.getDestructor().has_value()) {
    const uint32_t Idx = *RT.getDestructor();
    const auto *Dtor = CompCtx.getTop().getCoreFunc(Idx);
    if (Dtor == nullptr) {
      spdlog::error(ErrCode::Value::ComponentFunctionIndexOutOfBounds);
      spdlog::error("    Destructor core function index {} out of bounds."sv,
                    Idx);
      return Unexpect(ErrCode::Value::ComponentFunctionIndexOutOfBounds);
    }
    // The destructor must have type [rep] -> [].
    const ValType Rep =
        RT.isAddrI64() ? ValType(TypeCode::I64) : ValType(TypeCode::I32);
    const auto &CT = Dtor->getCompositeType();
    if (!CT.isFunc() || CT.getFuncType().getParamTypes().size() != 1 ||
        CT.getFuncType().getParamTypes()[0] != Rep ||
        !CT.getFuncType().getReturnTypes().empty()) {
      spdlog::error(ErrCode::Value::ComponentDtorSignature);
      spdlog::error("    Resource destructor must have type [{}] -> []."sv,
                    RT.isAddrI64() ? "i64"sv : "i32"sv);
      return Unexpect(ErrCode::Value::ComponentDtorSignature);
    }
  }
  return {};
}

// core:deftype ::= rectype | moduletype; rectypes push one entry per subtype.
Expect<void>
Validator::validate(const AST::Component::CoreDefType &DType) noexcept {
  if (DType.isRecType()) {
    auto &S = CompCtx.getTop();
    const auto STypes = DType.getSubTypes();
    const uint32_t BaseId =
        static_cast<uint32_t>(CompCtx.getCoreSubTypes().size());
    // The whole group is added first so its members may reference each other.
    for (uint32_t I = 0; I < STypes.size(); ++I) {
      S.addCoreType({&STypes[I], nullptr, BaseId + I});
    }
    // Concrete indices resolve against the component core:type space.
    auto CheckIdx = [&S](uint32_t Idx) -> Expect<void> {
      const auto *Entry = S.getCoreType(Idx);
      if (Entry == nullptr) {
        spdlog::error(ErrCode::Value::ComponentTypeIndexOutOfBounds);
        spdlog::error("    Core type index {} out of bounds."sv, Idx);
        return Unexpect(ErrCode::Value::ComponentTypeIndexOutOfBounds);
      }
      if (Entry->Mod != nullptr) {
        spdlog::error(ErrCode::Value::ComponentUnknownModule);
        spdlog::error("    Core type index {} refers to a module type."sv, Idx);
        return Unexpect(ErrCode::Value::ComponentUnknownModule);
      }
      return {};
    };
    auto CheckValType = [&CheckIdx](const ValType &VT) -> Expect<void> {
      if (VT.isRefType() && !VT.isAbsHeapType()) {
        return CheckIdx(VT.getTypeIndex());
      }
      return {};
    };
    for (uint32_t I = 0; I < STypes.size(); ++I) {
      const auto &CT = STypes[I].getCompositeType();
      if (CT.isFunc()) {
        for (const auto &VT : CT.getFuncType().getParamTypes()) {
          EXPECTED_TRY(CheckValType(VT));
        }
        for (const auto &VT : CT.getFuncType().getReturnTypes()) {
          EXPECTED_TRY(CheckValType(VT));
        }
      } else {
        for (const auto &FT : CT.getFieldTypes()) {
          EXPECTED_TRY(CheckValType(FT.getStorageType()));
        }
      }
      for (const uint32_t Idx : STypes[I].getSuperTypeIndices()) {
        EXPECTED_TRY(CheckIdx(Idx));
      }
    }
    // The core validation reads the sub types by their registry ids.
    const auto RecType = CompCtx.addCoreRecType(STypes);
    return validate(RecType, BaseId, CompCtx.getCoreSubTypeDepths(),
                    CompCtx.getCoreSubTypes());
  }
  auto *Shape = CompCtx.addCoreShape();
  EXPECTED_TRY(validate(DType.getModuleType(), *Shape));
  CompCtx.getTop().addCoreType({nullptr, Shape});
  return {};
}

Expect<void>
Validator::validate(const AST::Component::DefType &DType) noexcept {
  if (DType.isDefValType()) {
    EXPECTED_TRY(validate(DType.getDefValType()));
    auto &S = CompCtx.getTop();
    // The Canonical ABI bounds the element size of every defvaltype.
    const uint64_t Size =
        CompCtx.getElemLayout(DType.getDefValType(), &S, nullptr).first;
    if (Size >= Component::Context::MaxElemSize) {
      spdlog::error(ErrCode::Value::ComponentValueSizeTooLarge);
      spdlog::error("    Value type of {} bytes reaches the limit of {}."sv,
                    Size, Component::Context::MaxElemSize);
      return Unexpect(ErrCode::Value::ComponentValueSizeTooLarge);
    }
    Component::TypeEntry Entry{&DType, &S};
    Entry.NameId = CompCtx.nextNameId();
    S.addType(Entry);
  } else if (DType.isFuncType()) {
    EXPECTED_TRY(validate(DType.getFuncType()));
    auto &S = CompCtx.getTop();
    S.addType({&DType, &S});
  } else if (DType.isResourceType()) {
    EXPECTED_TRY(validate(DType.getResourceType()));
    auto &S = CompCtx.getTop();
    const uint32_t Id =
        CompCtx.addResource(&DType.getResourceType(), &S, false);
    Component::TypeEntry Entry{&DType, &S};
    Entry.ResourceId = Id;
    Entry.NameId = CompCtx.getResource(Id).NameId;
    S.addType(Entry);
  } else if (DType.isInstanceType()) {
    auto *Shape = CompCtx.addShape();
    EXPECTED_TRY(validate(DType.getInstanceType(), *Shape));
    auto &S = CompCtx.getTop();
    Component::TypeEntry Entry{&DType, &S};
    Entry.Inst = Shape;
    S.addType(Entry);
  } else if (DType.isComponentType()) {
    auto *Shape = CompCtx.addShape();
    EXPECTED_TRY(validate(DType.getComponentType(), *Shape));
    auto &S = CompCtx.getTop();
    Component::TypeEntry Entry{&DType, &S};
    Entry.Comp = Shape;
    S.addType(Entry);
  }
  // Effective type-size limit on the freshly defined entry.
  {
    auto &S = CompCtx.getTop();
    Component::ExternInfo Probe;
    Probe.Kind = Component::ExternKind::TypeBound;
    Probe.Type = S.Types.back();
    EXPECTED_TRY(CompCtx.checkTypeLimits(Probe));
  }
  return {};
}

// core:importdesc in a moduletype; type indices resolve in its own core space.
Expect<void> Validator::validate(const AST::Component::CoreImportDesc &Desc,
                                 Component::CoreExternInfo &Out) noexcept {
  Out.Kind = Desc.getExternalType();
  switch (Out.Kind) {
  case ExternalType::Function: {
    const auto *Entry = CompCtx.getTop().getCoreType(Desc.getTypeIndex());
    if (Entry == nullptr) {
      spdlog::error(ErrCode::Value::ComponentTypeIndexOutOfBounds);
      spdlog::error("    Core type index {} out of bounds (size {})."sv,
                    Desc.getTypeIndex(), CompCtx.getTop().CoreTypes.size());
      return Unexpect(ErrCode::Value::ComponentTypeIndexOutOfBounds);
    }
    if (Entry->Func == nullptr || !Entry->Func->getCompositeType().isFunc()) {
      spdlog::error(ErrCode::Value::ComponentInvalidTypeReference);
      spdlog::error("    Core type index {} is not a function type."sv,
                    Desc.getTypeIndex());
      return Unexpect(ErrCode::Value::ComponentInvalidTypeReference);
    }
    Out.Func = Entry->Func;
    break;
  }
  case ExternalType::Table: {
    EXPECTED_TRY(validate(Desc.getTableType()));
    Out.Table = &Desc.getTableType();
    break;
  }
  case ExternalType::Memory: {
    EXPECTED_TRY(validate(Desc.getMemoryType()));
    Out.Memory = &Desc.getMemoryType();
    break;
  }
  case ExternalType::Global: {
    EXPECTED_TRY(validate(Desc.getGlobalType()));
    Out.Global = &Desc.getGlobalType();
    break;
  }
  case ExternalType::Tag: {
    const uint32_t Idx = Desc.getTagType().getTypeIdx();
    const auto *Entry = CompCtx.getTop().getCoreType(Idx);
    if (Entry == nullptr) {
      spdlog::error(ErrCode::Value::ComponentIndexOutOfBounds);
      spdlog::error("    Tag type index {} out of bounds."sv, Idx);
      return Unexpect(ErrCode::Value::ComponentIndexOutOfBounds);
    }
    if (Entry->Func == nullptr || !Entry->Func->getCompositeType().isFunc() ||
        !Entry->Func->getCompositeType()
             .getFuncType()
             .getReturnTypes()
             .empty()) {
      spdlog::error(ErrCode::Value::InvalidTagResultType);
      spdlog::error("    Tag types must be function types without results."sv);
      return Unexpect(ErrCode::Value::InvalidTagResultType);
    }
    Out.Func = Entry->Func;
    break;
  }
  }
  return {};
}

// moduletype ::= 0x50 md*:vec(<core:moduledecl>), in its own ModuleType scope.
Expect<void>
Validator::validate(Span<const AST::Component::CoreModuleDecl> Decls,
                    Component::CoreShape &Out) noexcept {
  CompCtx.pushScope(Component::ScopeKind::ModuleType);
  for (const auto &Decl : Decls) {
    if (Decl.isImport()) {
      const auto &Imp = Decl.getImport();
      Component::CoreExternInfo Ext;
      EXPECTED_TRY(validate(Imp.getImportDesc(), Ext));
      for (const auto &[ModName, Name, Prev] : Out.Imports) {
        if (ModName == Imp.getModuleName() && Name == Imp.getName()) {
          spdlog::error(ErrCode::Value::ComponentDuplicateImportName);
          spdlog::error("    Module type import '{}'.'{}' name conflict."sv,
                        ModName, Name);
          return Unexpect(ErrCode::Value::ComponentDuplicateImportName);
        }
      }
      Out.Imports.emplace_back(std::string(Imp.getModuleName()),
                               std::string(Imp.getName()), Ext);
    } else if (Decl.isType()) {
      const auto *T = Decl.getType();
      if (T == nullptr) {
        spdlog::error(ErrCode::Value::ComponentInvalidTypeReference);
        return Unexpect(ErrCode::Value::ComponentInvalidTypeReference);
      }
      EXPECTED_TRY(validate(*T));
    } else if (Decl.isAlias()) {
      EXPECTED_TRY(validate(Decl.getAlias()));
    } else if (Decl.isExport()) {
      const auto &Exp = Decl.getExport();
      Component::CoreExternInfo Ext;
      EXPECTED_TRY(validate(Exp.getImportDesc(), Ext));
      if (!Out.Exports.emplace(std::string(Exp.getName()), Ext).second) {
        spdlog::error(ErrCode::Value::DuplicateExportName);
        spdlog::error("    Module type export '{}' name conflict."sv,
                      Exp.getName());
        return Unexpect(ErrCode::Value::DuplicateExportName);
      }
    }
  }
  CompCtx.popScope();
  return {};
}

// core:alias in a moduletype: an outer alias of a non-module core type.
Expect<void>
Validator::validate(const AST::Component::CoreAlias &Alias) noexcept {
  const auto *Target = CompCtx.getScope(Alias.getComponentJump());
  if (Target == nullptr) {
    spdlog::error(ErrCode::Value::ComponentInvalidIndex);
    spdlog::error("    Outer alias count {} exceeds enclosing scopes."sv,
                  Alias.getComponentJump());
    return Unexpect(ErrCode::Value::ComponentInvalidIndex);
  }
  const auto *Entry = Target->getCoreType(Alias.getIndex());
  if (Entry == nullptr) {
    spdlog::error(ErrCode::Value::ComponentTypeIndexOutOfBounds);
    spdlog::error("    Aliased core type index {} out of bounds."sv,
                  Alias.getIndex());
    return Unexpect(ErrCode::Value::ComponentTypeIndexOutOfBounds);
  }
  if (Entry->Mod != nullptr) {
    spdlog::error(ErrCode::Value::ComponentInvalidTypeReference);
    spdlog::error("    Module types cannot be aliased into module types."sv);
    return Unexpect(ErrCode::Value::ComponentInvalidTypeReference);
  }
  CompCtx.getTop().addCoreType(*Entry);
  return {};
}

Expect<void> Validator::validate(const AST::Component::InstanceType &IT,
                                 Component::Shape &Out) noexcept {
  auto &S = CompCtx.pushScope(Component::ScopeKind::InstanceType);
  Out.DeclScope = &S;
  for (const auto &Decl : IT.getDecl()) {
    const auto Before = Out.Exports.size();
    EXPECTED_TRY(validate(Decl, Out.Exports));
    if (Out.Exports.size() != Before && Decl.isExportDecl()) {
      Out.ExportOrder.emplace_back(Decl.getExport().getName());
    }
  }
  CompCtx.popScope();
  return {};
}

Expect<void> Validator::validate(const AST::Component::ComponentType &CT,
                                 Component::Shape &Out) noexcept {
  auto &S = CompCtx.pushScope(Component::ScopeKind::ComponentType);
  Out.DeclScope = &S;
  for (const auto &Decl : CT.getDecl()) {
    EXPECTED_TRY(validate(Decl, Out));
  }
  CompCtx.popScope();
  return {};
}

Expect<void> Validator::validate(const AST::Component::InstanceDecl &Decl,
                                 std::map<std::string, Component::ExternInfo,
                                          std::less<>> &Exports) noexcept {
  if (Decl.isCoreType()) {
    const auto *T = Decl.getCoreType();
    if (T == nullptr) {
      spdlog::error(ErrCode::Value::ComponentInvalidTypeReference);
      return Unexpect(ErrCode::Value::ComponentInvalidTypeReference);
    }
    return validate(*T);
  }
  if (Decl.isType()) {
    const auto *T = Decl.getType();
    if (T == nullptr) {
      spdlog::error(ErrCode::Value::ComponentInvalidTypeReference);
      return Unexpect(ErrCode::Value::ComponentInvalidTypeReference);
    }
    return validate(*T);
  }
  if (Decl.isAlias()) {
    return validate(Decl.getAlias());
  }
  if (Decl.isExportDecl()) {
    const auto &ED = Decl.getExport();
    // The descriptor is checked before the export name.
    Component::ExternInfo Info;
    EXPECTED_TRY(validate(ED.getExternDesc(), false, Info));
    if (Info.Kind == Component::ExternKind::InstanceType) {
      Info.Shape = CompCtx.copyDeclaredResources(Info.Shape, false);
    }
    EXPECTED_TRY(Component::ExternName CN,
                 CompCtx.parseExternName(ED.getName(), false));
    EXPECTED_TRY(CompCtx.addUniqueName(CompCtx.getTop().ExportSide.Names,
                                       Component::NameRecord(CN), false));
    CompCtx.addExtern(Info);
    EXPECTED_TRY(CompCtx.checkNamedTypesRule(Info, false));
    EXPECTED_TRY(CompCtx.checkAnnotatedName(CN, Info, false));
    EXPECTED_TRY(CompCtx.checkNameAttributes(
        CN, ED.getImplements(), ED.getVersionSuffixes(),
        Info.Kind == Component::ExternKind::InstanceType));
    CompCtx.addResourceLabel(CN, Info, false);
    Exports.emplace(std::string(ED.getName()), Info);
    return {};
  }
  spdlog::error(ErrCode::Value::ComponentInvalidTypeReference);
  return Unexpect(ErrCode::Value::ComponentInvalidTypeReference);
}

Expect<void> Validator::validate(const AST::Component::ComponentDecl &Decl,
                                 Component::Shape &Out) noexcept {
  if (Decl.isImportDecl()) {
    const auto &ID = Decl.getImport();
    Component::ExternInfo Resolved;
    EXPECTED_TRY(validate(ID.getExternDesc(), true, Resolved));
    EXPECTED_TRY(auto Ext,
                 CompCtx.addImport(ID.getName(), Resolved, ID.getImplements(),
                                   ID.getVersionSuffixes()));
    Out.Imports.emplace_back(std::string(ID.getName()), Ext);
    return {};
  }
  const auto Before = Out.Exports.size();
  EXPECTED_TRY(validate(Decl.getInstance(), Out.Exports));
  if (Out.Exports.size() != Before && Decl.getInstance().isExportDecl()) {
    Out.ExportOrder.emplace_back(Decl.getInstance().getExport().getName());
  }
  return {};
}

// externdesc resolution; a (sub resource) bound allocates a fresh resource id.
Expect<void> Validator::validate(const AST::Component::ExternDesc &Desc,
                                 bool IsImport,
                                 Component::ExternInfo &Out) noexcept {
  Out.Kind = Desc.getDescType();
  auto &S = CompCtx.getTop();
  switch (Out.Kind) {
  case AST::Component::ExternDesc::DescType::CoreType: {
    const auto *Entry = S.getCoreType(Desc.getTypeIndex());
    if (Entry == nullptr) {
      spdlog::error(ErrCode::Value::ComponentTypeIndexOutOfBounds);
      spdlog::error("    Core type index {} out of bounds."sv,
                    Desc.getTypeIndex());
      return Unexpect(ErrCode::Value::ComponentTypeIndexOutOfBounds);
    }
    if (Entry->Mod == nullptr) {
      const auto Code = IsImport ? ErrCode::Value::ComponentUnknownModule
                                 : ErrCode::Value::ComponentNotModuleType;
      spdlog::error(Code);
      spdlog::error("    Core type index {} is not a module type."sv,
                    Desc.getTypeIndex());
      return Unexpect(Code);
    }
    Out.CoreMod = Entry->Mod;
    return {};
  }
  case AST::Component::ExternDesc::DescType::FuncType: {
    const auto *Entry = S.getType(Desc.getTypeIndex());
    if (Entry == nullptr) {
      spdlog::error(ErrCode::Value::ComponentTypeIndexOutOfBounds);
      spdlog::error("    Type index {} out of bounds (size {})."sv,
                    Desc.getTypeIndex(), S.Types.size());
      return Unexpect(ErrCode::Value::ComponentTypeIndexOutOfBounds);
    }
    if (Entry->getFuncType() == nullptr) {
      const auto Code = IsImport ? ErrCode::Value::ComponentUnknownFunctionType
                                 : ErrCode::Value::ComponentNotFunctionType;
      spdlog::error(Code);
      spdlog::error("    Type index {} is not a function type."sv,
                    Desc.getTypeIndex());
      return Unexpect(Code);
    }
    Out.Func = {Entry->getFuncType(), Entry->Home, Entry->Remap};
    return {};
  }
  case AST::Component::ExternDesc::DescType::ValueBound: {
    if (Desc.isEqType()) {
      const uint32_t Idx = Desc.getTypeIndex();
      if (Idx >= S.Values.size()) {
        spdlog::error(ErrCode::Value::ComponentInvalidIndex);
        spdlog::error("    Value index {} out of bounds (size {})."sv, Idx,
                      S.Values.size());
        return Unexpect(ErrCode::Value::ComponentInvalidIndex);
      }
      Out.Value = S.Values[Idx].Type;
      return {};
    }
    EXPECTED_TRY(CompCtx.validate(Desc.getValType()));
    Out.Value = {Desc.getValType(), &S, nullptr};
    return {};
  }
  case AST::Component::ExternDesc::DescType::TypeBound: {
    if (Desc.isEqType()) {
      const auto *Entry = S.getType(Desc.getTypeIndex());
      if (Entry == nullptr) {
        spdlog::error(ErrCode::Value::ComponentTypeIndexOutOfBounds);
        spdlog::error("    Type index {} out of bounds (size {})."sv,
                      Desc.getTypeIndex(), S.Types.size());
        return Unexpect(ErrCode::Value::ComponentTypeIndexOutOfBounds);
      }
      Out.Type = *Entry;
      // The created index carries a fresh naming identity.
      Out.Type.NameId = CompCtx.nextNameId();
      return {};
    }
    // (sub resource): fresh abstract resource type.
    const uint32_t Id = CompCtx.addResource(nullptr, &S, IsImport);
    Component::TypeEntry Bound;
    Bound.Home = &S;
    Bound.ResourceId = Id;
    Bound.NameId = CompCtx.getResource(Id).NameId;
    Out.Type = Bound;
    return {};
  }
  case AST::Component::ExternDesc::DescType::ComponentType: {
    const auto *Entry = S.getType(Desc.getTypeIndex());
    if (Entry == nullptr) {
      spdlog::error(ErrCode::Value::ComponentTypeIndexOutOfBounds);
      spdlog::error("    Type index {} out of bounds (size {})."sv,
                    Desc.getTypeIndex(), S.Types.size());
      return Unexpect(ErrCode::Value::ComponentTypeIndexOutOfBounds);
    }
    if (Entry->Comp == nullptr) {
      spdlog::error(ErrCode::Value::ComponentInvalidTypeReference);
      spdlog::error("    Type index {} is not a component type."sv,
                    Desc.getTypeIndex());
      return Unexpect(ErrCode::Value::ComponentInvalidTypeReference);
    }
    Out.Shape = Entry->Comp;
    return {};
  }
  case AST::Component::ExternDesc::DescType::InstanceType: {
    const auto *Entry = S.getType(Desc.getTypeIndex());
    if (Entry == nullptr) {
      spdlog::error(ErrCode::Value::ComponentTypeIndexOutOfBounds);
      spdlog::error("    Type index {} out of bounds (size {})."sv,
                    Desc.getTypeIndex(), S.Types.size());
      return Unexpect(ErrCode::Value::ComponentTypeIndexOutOfBounds);
    }
    if (Entry->Inst == nullptr) {
      const auto Code = IsImport ? ErrCode::Value::ComponentUnknownInstanceType
                                 : ErrCode::Value::ComponentNotInstanceType;
      spdlog::error(Code);
      spdlog::error("    Type index {} is not an instance type."sv,
                    Desc.getTypeIndex());
      return Unexpect(Code);
    }
    Out.Shape = Entry->Inst;
    return {};
  }
  default:
    spdlog::error(ErrCode::Value::ComponentInvalidTypeReference);
    return Unexpect(ErrCode::Value::ComponentInvalidTypeReference);
  }
}

} // namespace Validator
} // namespace WasmEdge
