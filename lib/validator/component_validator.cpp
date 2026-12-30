// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- component_validator.cpp - Component definition validation ---------===//
//
// The component-model validation entry point and the per-section rules.
//
//===----------------------------------------------------------------------===//

#include "common/errinfo.h"
#include "common/spdlog.h"
#include "validator/component_value_decode.h"
#include "validator/validator.h"

#include <optional>
#include <string>
#include <unordered_set>
#include <variant>

namespace WasmEdge {
namespace Validator {

using namespace std::literals;

Expect<void>
Validator::validate(const AST::Component::Component &Comp) noexcept {
  CompCtx.reset();
  DeferredModules.clear();
  EXPECTED_TRY(validate(Comp, *CompCtx.addShape()));
  // Deferred function-body validation on the checker state saved per module.
  for (auto &[Mod, Saved] : DeferredModules) {
    Checker = std::move(Saved);
    EXPECTED_TRY(validate(Mod->getCodeSection()).map_error([](auto E) {
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Sec_Code));
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_CoreMod));
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Component));
      return E;
    }));
    const_cast<AST::Module &>(*Mod).setIsValidated();
  }
  const_cast<AST::Component::Component &>(Comp).setIsValidated();
  return {};
}

Expect<void> Validator::validate(const AST::Component::Component &Comp,
                                 Component::Shape &Out) noexcept {
  // Walk the sections in binary order; a reference sees only earlier entries.
  auto &S = CompCtx.pushScope(Component::ScopeKind::Component);
  Out.DeclScope = &S;

  auto ReportError = [](auto E) {
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Component));
    return E;
  };
  for (const auto &Sec : Comp.getSections()) {
    auto Visitor = [&](auto &&Section) -> Expect<void> {
      using T = std::decay_t<decltype(Section)>;
      if constexpr (std::is_same_v<T, AST::CustomSection>) {
        return {};
      } else if constexpr (std::is_same_v<T, AST::Component::ImportSection> ||
                           std::is_same_v<T, AST::Component::ExportSection>) {
        // These two accumulate into the component's own external type.
        return validate(Section, Out).map_error(ReportError);
      } else {
        return validate(Section).map_error(ReportError);
      }
    };
    EXPECTED_TRY(std::visit(Visitor, Sec));
  }
  // Value linearity. Every value must have exactly one consumer.
  const auto &Values = S.Values;
  for (uint32_t I = 0; I < Values.size(); ++I) {
    if (!Values[I].Consumed) {
      spdlog::error(ErrCode::Value::ComponentValueNotConsumed);
      spdlog::error("    Value index {} was not consumed before the end of the "
                    "component."sv,
                    I);
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Component));
      return Unexpect(ErrCode::Value::ComponentValueNotConsumed);
    }
  }
  CompCtx.popScope();
  return {};
}

Expect<void>
Validator::validate(const AST::Component::CoreModuleSection &ModSec) noexcept {
  // Validate every section but the function bodies, which defer to the end.
  const auto &Mod = ModSec.getContent();
  Checker.reset(true);
  auto ReportError = [](ASTNodeAttr Attr) {
    return [Attr](auto E) {
      spdlog::error(ErrInfo::InfoAST(Attr));
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_CoreMod));
      return E;
    };
  };
  EXPECTED_TRY(validate(Mod.getTypeSection())
                   .map_error(ReportError(ASTNodeAttr::Sec_Type)));
  EXPECTED_TRY(validate(Mod.getImportSection())
                   .map_error(ReportError(ASTNodeAttr::Sec_Import)));
  EXPECTED_TRY(validate(Mod.getFunctionSection())
                   .map_error(ReportError(ASTNodeAttr::Sec_Function)));
  EXPECTED_TRY(validate(Mod.getTableSection())
                   .map_error(ReportError(ASTNodeAttr::Sec_Table)));
  EXPECTED_TRY(validate(Mod.getMemorySection())
                   .map_error(ReportError(ASTNodeAttr::Sec_Memory)));
  EXPECTED_TRY(validate(Mod.getGlobalSection())
                   .map_error(ReportError(ASTNodeAttr::Sec_Global)));
  EXPECTED_TRY(validate(Mod.getTagSection())
                   .map_error(ReportError(ASTNodeAttr::Sec_Tag)));
  EXPECTED_TRY(validate(Mod.getExportSection())
                   .map_error(ReportError(ASTNodeAttr::Sec_Export)));
  EXPECTED_TRY(validate(Mod.getStartSection())
                   .map_error(ReportError(ASTNodeAttr::Sec_Start)));
  EXPECTED_TRY(validate(Mod.getElementSection())
                   .map_error(ReportError(ASTNodeAttr::Sec_Element)));
  EXPECTED_TRY(validate(Mod.getDataSection())
                   .map_error(ReportError(ASTNodeAttr::Sec_Data)));
  if (Checker.getTables().size() > 1 &&
      !Conf.hasProposal(Proposal::ReferenceTypes)) {
    spdlog::error(ErrCode::Value::MultiTables);
    spdlog::error(ErrInfo::InfoProposal(Proposal::ReferenceTypes));
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_CoreMod));
    return Unexpect(ErrCode::Value::MultiTables);
  }
  if (Checker.getTables().size() >
      Conf.getRuntimeConfigure().getMaxTableCount()) {
    spdlog::error(ErrCode::Value::TooManyTables);
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_CoreMod));
    return Unexpect(ErrCode::Value::TooManyTables);
  }
  if (Checker.getMemories().size() > 1 &&
      !Conf.hasProposal(Proposal::MultiMemories)) {
    spdlog::error(ErrCode::Value::MultiMemories);
    spdlog::error(ErrInfo::InfoProposal(Proposal::MultiMemories));
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_CoreMod));
    return Unexpect(ErrCode::Value::MultiMemories);
  }
  if (Checker.getMemories().size() >
      Conf.getRuntimeConfigure().getMaxMemoryCount()) {
    spdlog::error(ErrCode::Value::TooManyMemories);
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_CoreMod));
    return Unexpect(ErrCode::Value::TooManyMemories);
  }
  DeferredModules.emplace_back(&Mod, Checker);
  auto *Shape = CompCtx.addCoreShape();
  EXPECTED_TRY(validate(Mod, *Shape));
  CompCtx.getTop().addCoreModule(Shape);
  return {};
}

// External view of an inline core module: its imports and export types.
Expect<void> Validator::validate(const AST::Module &Mod,
                                 Component::CoreShape &Out) noexcept {
  const auto &ModTypes = Mod.getTypeSection().getContent();

  auto GetSubType = [&ModTypes](uint32_t Idx) noexcept -> const AST::SubType * {
    return Idx < ModTypes.size() ? &ModTypes[Idx] : nullptr;
  };

  // Core index spaces: imports first, then definitions.
  std::vector<Component::CoreExternInfo> Funcs, Tables, Memories, Globals, Tags;
  for (const auto &Imp : Mod.getImportSection().getContent()) {
    Component::CoreExternInfo Ext;
    switch (Imp.getExternalType()) {
    case ExternalType::Function:
      Ext = Component::CoreExternInfo(ExternalType::Function,
                                      GetSubType(Imp.getExternalFuncTypeIdx()));
      Funcs.push_back(Ext);
      break;
    case ExternalType::Table:
      Ext = Component::CoreExternInfo(&Imp.getExternalTableType());
      Tables.push_back(Ext);
      break;
    case ExternalType::Memory:
      Ext = Component::CoreExternInfo(&Imp.getExternalMemoryType());
      Memories.push_back(Ext);
      break;
    case ExternalType::Global:
      Ext = Component::CoreExternInfo(&Imp.getExternalGlobalType());
      Globals.push_back(Ext);
      break;
    case ExternalType::Tag:
      Ext = Component::CoreExternInfo(
          ExternalType::Tag, GetSubType(Imp.getExternalTagType().getTypeIdx()));
      Tags.push_back(Ext);
      break;
    default:
      break;
    }
    for (const auto &[ModName, Name, Prev] : Out.Imports) {
      if (ModName == Imp.getModuleName() && Name == Imp.getExternalName()) {
        spdlog::error(ErrCode::Value::ComponentDuplicateImportName);
        spdlog::error("    Module import '{}'.'{}' name conflict."sv, ModName,
                      Name);
        return Unexpect(ErrCode::Value::ComponentDuplicateImportName);
      }
    }
    Out.Imports.emplace_back(std::string(Imp.getModuleName()),
                             std::string(Imp.getExternalName()), Ext);
  }
  for (const auto TIdx : Mod.getFunctionSection().getContent()) {
    Funcs.emplace_back(ExternalType::Function, GetSubType(TIdx));
  }
  for (const auto &Seg : Mod.getTableSection().getContent()) {
    Tables.emplace_back(&Seg.getTableType());
  }
  for (const auto &MT : Mod.getMemorySection().getContent()) {
    Memories.emplace_back(&MT);
  }
  for (const auto &Seg : Mod.getGlobalSection().getContent()) {
    Globals.emplace_back(&Seg.getGlobalType());
  }
  for (const auto &TT : Mod.getTagSection().getContent()) {
    Tags.emplace_back(ExternalType::Tag, GetSubType(TT.getTypeIdx()));
  }

  for (const auto &Exp : Mod.getExportSection().getContent()) {
    const uint32_t Idx = Exp.getExternalIndex();
    Component::CoreExternInfo Ext;
    switch (Exp.getExternalType()) {
    case ExternalType::Function:
      if (Idx >= Funcs.size()) {
        continue;
      }
      Ext = Funcs[Idx];
      break;
    case ExternalType::Table:
      if (Idx >= Tables.size()) {
        continue;
      }
      Ext = Tables[Idx];
      break;
    case ExternalType::Memory:
      if (Idx >= Memories.size()) {
        continue;
      }
      Ext = Memories[Idx];
      break;
    case ExternalType::Global:
      if (Idx >= Globals.size()) {
        continue;
      }
      Ext = Globals[Idx];
      break;
    case ExternalType::Tag:
      if (Idx >= Tags.size()) {
        continue;
      }
      Ext = Tags[Idx];
      break;
    default:
      continue;
    }
    Out.Exports.emplace(std::string(Exp.getExternalName()), Ext);
  }
  return {};
}

Expect<void> Validator::validate(
    const AST::Component::CoreInstanceSection &InstSec) noexcept {
  for (const auto &Inst : InstSec.getContent()) {
    EXPECTED_TRY(validate(Inst).map_error([](auto E) {
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_CoreInstance));
      return E;
    }));
  }
  return {};
}

Expect<void>
Validator::validate(const AST::Component::CoreInstance &Inst) noexcept {
  auto &S = CompCtx.getTop();
  if (Inst.isInstantiateModule()) {
    const auto *Mod = S.getCoreModule(Inst.getModuleIndex());
    if (Mod == nullptr) {
      spdlog::error(ErrCode::Value::ComponentUnknownModule);
      spdlog::error("    Core module index {} out of bounds (size {})."sv,
                    Inst.getModuleIndex(), S.CoreModules.size());
      return Unexpect(ErrCode::Value::ComponentUnknownModule);
    }
    // Collect the named argument instances.
    std::unordered_map<std::string_view, const Component::CoreShape *> Args;
    for (const auto &Arg : Inst.getInstantiateArgs()) {
      const auto *AI = S.getCoreInstance(Arg.getIndex());
      if (AI == nullptr) {
        spdlog::error(ErrCode::Value::ComponentIndexOutOfBounds);
        spdlog::error("    Core instance index {} out of bounds (size {})."sv,
                      Arg.getIndex(), S.CoreInstances.size());
        return Unexpect(ErrCode::Value::ComponentIndexOutOfBounds);
      }
      if (!Args.emplace(Arg.getName(), AI).second) {
        spdlog::error(ErrCode::Value::ComponentDuplicateModuleArg);
        spdlog::error("    Duplicate instantiation argument '{}'."sv,
                      Arg.getName());
        return Unexpect(ErrCode::Value::ComponentDuplicateModuleArg);
      }
    }
    // Every module import must be satisfied by the matching argument.
    for (const auto &[ModName, Name, Required] : Mod->Imports) {
      auto It = Args.find(ModName);
      if (It == Args.end()) {
        spdlog::error(ErrCode::Value::ComponentMissingModuleArg);
        spdlog::error("    Missing instantiation argument '{}'."sv, ModName);
        return Unexpect(ErrCode::Value::ComponentMissingModuleArg);
      }
      auto ExpIt = It->second->Exports.find(Name);
      if (ExpIt == It->second->Exports.end()) {
        spdlog::error(ErrCode::Value::ComponentUnknownExport);
        spdlog::error(
            "    Instance argument '{}' does not export '{}' required by "
            "the module."sv,
            ModName, Name);
        return Unexpect(ErrCode::Value::ComponentUnknownExport);
      }
      const auto &Provided = ExpIt->second;
      if (Provided.Kind != Required.Kind) {
        ErrCode::Value Code = ErrCode::Value::ComponentTypeMismatch;
        if (Required.Kind == ExternalType::Global) {
          Code = ErrCode::Value::ComponentExpectedGlobal;
        } else if (Required.Kind == ExternalType::Function) {
          Code = ErrCode::Value::ComponentExpectedFunc;
        }
        spdlog::error(Code);
        spdlog::error("    Import '{}'.'{}' kind mismatch."sv, ModName, Name);
        return Unexpect(Code);
      }
      if (!Component::Matcher::matchCoreExtern(Provided, Required)) {
        // Distinguish the mismatch class for diagnostics.
        ErrCode::Value Code = ErrCode::Value::ComponentTypeMismatch;
        switch (Required.Kind) {
        case ExternalType::Function:
          // A trivial expected signature is reported as `expected: (func)`.
          if (Required.Func != nullptr &&
              Required.Func->getCompositeType().isFunc() &&
              Required.Func->getCompositeType()
                  .getFuncType()
                  .getParamTypes()
                  .empty() &&
              Required.Func->getCompositeType()
                  .getFuncType()
                  .getReturnTypes()
                  .empty()) {
            Code = ErrCode::Value::ComponentExpectedFuncParen;
          }
          break;
        case ExternalType::Memory:
          if (Provided.Memory != nullptr && Required.Memory != nullptr) {
            const auto &LP = Provided.Memory->getLimit();
            const auto &LR = Required.Memory->getLimit();
            if (LP.isShared() != LR.isShared()) {
              Code = ErrCode::Value::ComponentMemorySharedMismatch;
            } else if (LP.is64() != LR.is64()) {
              Code = ErrCode::Value::ComponentMemoryIndexTypeMismatch;
            } else {
              Code = ErrCode::Value::ComponentMemoryLimitsMismatch;
            }
          }
          break;
        case ExternalType::Global:
          Code = ErrCode::Value::ComponentTypeMismatch;
          break;
        case ExternalType::Table:
          if (Provided.Table != nullptr && Required.Table != nullptr &&
              !(Provided.Table->getRefType() == Required.Table->getRefType())) {
            Code = ErrCode::Value::ComponentTypeMismatch;
          } else {
            Code = ErrCode::Value::ComponentTableLimitsMismatch;
          }
          break;
        default:
          break;
        }
        spdlog::error(Code);
        spdlog::error("    Import '{}'.'{}' type mismatch."sv, ModName, Name);
        return Unexpect(Code);
      }
    }
    // The new core instance exposes the module's exports.
    auto *Result = CompCtx.addCoreShape();
    Result->Exports = Mod->Exports;
    S.addCoreInstance(Result);
    return {};
  }

  // Inline exports project index-space entries into a fresh core instance.
  auto *Result = CompCtx.addCoreShape();
  for (const auto &Exp : Inst.getInlineExports()) {
    const auto &SI = Exp.getSortIdx();
    const uint32_t Idx = SI.getIdx();
    if (!SI.getSort().isCore()) {
      spdlog::error(ErrCode::Value::ComponentInvalidTypeReference);
      return Unexpect(ErrCode::Value::ComponentInvalidTypeReference);
    }
    Component::CoreExternInfo Ext;
    switch (SI.getSort().getCoreSortType()) {
    case AST::Component::Sort::CoreSortType::Func: {
      const auto *F = S.getCoreFunc(Idx);
      if (F == nullptr) {
        spdlog::error(ErrCode::Value::ComponentIndexOutOfBounds);
        spdlog::error("    Core function index {} out of bounds."sv, Idx);
        return Unexpect(ErrCode::Value::ComponentIndexOutOfBounds);
      }
      Ext = Component::CoreExternInfo(ExternalType::Function, F);
      break;
    }
    case AST::Component::Sort::CoreSortType::Table: {
      if (Idx >= S.CoreTables.size()) {
        spdlog::error(ErrCode::Value::ComponentIndexOutOfBounds);
        spdlog::error("    Core table index {} out of bounds."sv, Idx);
        return Unexpect(ErrCode::Value::ComponentIndexOutOfBounds);
      }
      Ext = Component::CoreExternInfo(S.CoreTables[Idx]);
      break;
    }
    case AST::Component::Sort::CoreSortType::Memory: {
      if (Idx >= S.CoreMemories.size()) {
        spdlog::error(ErrCode::Value::ComponentIndexOutOfBounds);
        spdlog::error("    Core memory index {} out of bounds."sv, Idx);
        return Unexpect(ErrCode::Value::ComponentIndexOutOfBounds);
      }
      Ext = Component::CoreExternInfo(S.CoreMemories[Idx]);
      break;
    }
    case AST::Component::Sort::CoreSortType::Global: {
      if (Idx >= S.CoreGlobals.size()) {
        spdlog::error(ErrCode::Value::ComponentIndexOutOfBounds);
        spdlog::error("    Core global index {} out of bounds."sv, Idx);
        return Unexpect(ErrCode::Value::ComponentIndexOutOfBounds);
      }
      Ext = Component::CoreExternInfo(S.CoreGlobals[Idx]);
      break;
    }
    case AST::Component::Sort::CoreSortType::Tag: {
      if (Idx >= S.CoreTags.size()) {
        spdlog::error(ErrCode::Value::ComponentUnknownCoreTag);
        spdlog::error("    Core tag index {} out of bounds."sv, Idx);
        return Unexpect(ErrCode::Value::ComponentUnknownCoreTag);
      }
      Ext = Component::CoreExternInfo(ExternalType::Tag, S.CoreTags[Idx]);
      break;
    }
    default:
      spdlog::error(ErrCode::Value::ComponentInvalidTypeReference);
      spdlog::error(
          "    Core instances can only export functions, tables, memories, "
          "globals, and tags."sv);
      return Unexpect(ErrCode::Value::ComponentInvalidTypeReference);
    }
    if (!Result->Exports.emplace(std::string(Exp.getName()), Ext).second) {
      spdlog::error(ErrCode::Value::DuplicateExportName);
      spdlog::error("    Duplicate inline export name '{}'."sv, Exp.getName());
      return Unexpect(ErrCode::Value::DuplicateExportName);
    }
  }
  S.addCoreInstance(Result);
  return {};
}

Expect<void>
Validator::validate(const AST::Component::CoreTypeSection &TypeSec) noexcept {
  for (const auto &Type : TypeSec.getContent()) {
    EXPECTED_TRY(validate(Type).map_error([](auto E) {
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_CoreType));
      return E;
    }));
  }
  return {};
}

Expect<void>
Validator::validate(const AST::Component::ComponentSection &CompSec) noexcept {
  auto *Shape = CompCtx.addShape();
  EXPECTED_TRY(validate(CompSec.getContent(), *Shape).map_error([](auto E) {
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_Component));
    return E;
  }));
  CompCtx.getTop().addComponent(Shape);
  return {};
}

Expect<void>
Validator::validate(const AST::Component::InstanceSection &InstSec) noexcept {
  for (const auto &Inst : InstSec.getContent()) {
    EXPECTED_TRY(validate(Inst).map_error([](auto E) {
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_Instance));
      return E;
    }));
  }
  return {};
}

Expect<void>
Validator::validate(const AST::Component::Instance &Inst) noexcept {
  auto &S = CompCtx.getTop();
  if (Inst.isInstantiateModule()) {
    const auto *CI = S.getComponent(Inst.getComponentIndex());
    if (CI == nullptr) {
      spdlog::error(ErrCode::Value::ComponentUnknownComponent);
      spdlog::error("    Component index {} out of bounds (size {})."sv,
                    Inst.getComponentIndex(), S.Components.size());
      return Unexpect(ErrCode::Value::ComponentUnknownComponent);
    }
    EXPECTED_TRY(const auto *Result, CompCtx.instantiateComponentShape(
                                         *CI, Inst.getInstantiateArgs()));
    CompCtx.getTop().addInstance(Result);
    return {};
  }

  // Inline exports. Index validity is checked before the export name.
  auto *Result = CompCtx.addShape();
  Result->DeclScope = &S;
  std::vector<Component::NameRecord> Names;
  for (const auto &Exp : Inst.getInlineExports()) {
    // Function indices get their own diagnostic here.
    if (!Exp.getSortIdx().getSort().isCore() &&
        Exp.getSortIdx().getSort().getSortType() ==
            AST::Component::Sort::SortType::Func &&
        S.getFunc(Exp.getSortIdx().getIdx()) == nullptr) {
      spdlog::error(ErrCode::Value::ComponentFunctionIndexOutOfBounds);
      spdlog::error("    Function index {} out of bounds (size {})."sv,
                    Exp.getSortIdx().getIdx(), S.Funcs.size());
      return Unexpect(ErrCode::Value::ComponentFunctionIndexOutOfBounds);
    }
    EXPECTED_TRY(auto Info, CompCtx.getExtern(Exp.getSortIdx()));
    EXPECTED_TRY(Component::ExternName CN,
                 CompCtx.parseExternName(Exp.getName(), false));
    EXPECTED_TRY(
        CompCtx.addUniqueName(Names, Component::NameRecord(CN), false));
    EXPECTED_TRY(CompCtx.checkAnnotatedName(CN, Info, false));
    EXPECTED_TRY(CompCtx.checkNameAttributes(
        CN, Exp.getImplements(), Exp.getVersionSuffixes(),
        Info.Kind == Component::ExternKind::InstanceType));
    if (!Exp.getSortIdx().getSort().isCore() &&
        Exp.getSortIdx().getSort().getSortType() ==
            AST::Component::Sort::SortType::Value) {
      EXPECTED_TRY(CompCtx.getTop().consumeValue(Exp.getSortIdx().getIdx()));
    }
    Result->Exports.emplace(std::string(Exp.getName()), Info);
    Result->ExportOrder.emplace_back(Exp.getName());
  }
  // An inline instance nests re-exported shapes, so it is bounded like a type.
  Component::ExternInfo Probe;
  Probe.Kind = Component::ExternKind::InstanceType;
  Probe.Shape = Result;
  EXPECTED_TRY(CompCtx.checkTypeLimits(Probe));
  CompCtx.getTop().addInstance(Result);
  return {};
}

Expect<void>
Validator::validate(const AST::Component::AliasSection &AliasSec) noexcept {
  for (const auto &Alias : AliasSec.getContent()) {
    EXPECTED_TRY(validate(Alias).map_error([](auto E) {
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_Alias));
      return E;
    }));
  }
  return {};
}

Expect<void> Validator::validate(const AST::Component::Alias &Alias) noexcept {
  auto &S = CompCtx.getTop();
  const auto &Sort = Alias.getSort();
  const bool InTypeDecl = S.Kind == Component::ScopeKind::ComponentType ||
                          S.Kind == Component::ScopeKind::InstanceType;

  switch (Alias.getTargetType()) {
  case AST::Component::Alias::TargetType::Export: {
    if (Sort.isCore() &&
        Sort.getCoreSortType() != AST::Component::Sort::CoreSortType::Module) {
      spdlog::error(ErrCode::Value::ComponentUnknownExport);
      spdlog::error("    An instance exports no core sort but a module."sv);
      return Unexpect(ErrCode::Value::ComponentUnknownExport);
    }
    const bool WantCoreModule = Sort.isCore();
    if (InTypeDecl &&
        (WantCoreModule ||
         (Sort.getSortType() != AST::Component::Sort::SortType::Type &&
          Sort.getSortType() != AST::Component::Sort::SortType::Instance))) {
      spdlog::error(ErrCode::Value::ComponentInvalidTypeReference);
      spdlog::error("    Aliases in a component or instance type may only "
                    "refer to types or instances."sv);
      return Unexpect(ErrCode::Value::ComponentInvalidTypeReference);
    }
    const auto &[InstIdx, Name] = Alias.getExport();
    const auto *Inst = S.getInstance(InstIdx);
    if (Inst == nullptr) {
      spdlog::error(ErrCode::Value::ComponentIndexOutOfBounds);
      spdlog::error("    Instance index {} out of bounds (size {})."sv, InstIdx,
                    S.Instances.size());
      return Unexpect(ErrCode::Value::ComponentIndexOutOfBounds);
    }
    auto It = Inst->Exports.find(Name);
    if (WantCoreModule) {
      // Core-module exports of component instances.
      if (It == Inst->Exports.end() ||
          It->second.Kind != Component::ExternKind::CoreType) {
        spdlog::error(ErrCode::Value::ComponentExportNotModule);
        spdlog::error("    Export '{}' of instance {} is not a core module."sv,
                      Name, InstIdx);
        return Unexpect(ErrCode::Value::ComponentExportNotModule);
      }
      CompCtx.addExtern(It->second);
      return {};
    }
    if (It == Inst->Exports.end()) {
      spdlog::error(ErrCode::Value::ComponentUnknownExport);
      spdlog::error("    Instance {} has no export named '{}'."sv, InstIdx,
                    Name);
      return Unexpect(ErrCode::Value::ComponentUnknownExport);
    }
    const auto ST = Sort.getSortType();
    const auto &Info = It->second;
    const bool KindOk = (ST == AST::Component::Sort::SortType::Func &&
                         Info.Kind == Component::ExternKind::FuncType) ||
                        (ST == AST::Component::Sort::SortType::Value &&
                         Info.Kind == Component::ExternKind::ValueBound) ||
                        (ST == AST::Component::Sort::SortType::Type &&
                         Info.Kind == Component::ExternKind::TypeBound) ||
                        (ST == AST::Component::Sort::SortType::Component &&
                         Info.Kind == Component::ExternKind::ComponentType) ||
                        (ST == AST::Component::Sort::SortType::Instance &&
                         Info.Kind == Component::ExternKind::InstanceType);
    if (!KindOk) {
      spdlog::error(ErrCode::Value::ComponentUnknownExport);
      spdlog::error("    Export '{}' of instance {} does not match the "
                    "alias sort."sv,
                    Name, InstIdx);
      return Unexpect(ErrCode::Value::ComponentUnknownExport);
    }
    CompCtx.addExtern(Info);
    return {};
  }
  case AST::Component::Alias::TargetType::CoreExport: {
    if (!Sort.isCore()) {
      spdlog::error(ErrCode::Value::ComponentInvalidTypeReference);
      spdlog::error("    A core instance exports core sorts only."sv);
      return Unexpect(ErrCode::Value::ComponentInvalidTypeReference);
    }
    if (InTypeDecl) {
      spdlog::error(ErrCode::Value::ComponentInvalidTypeReference);
      spdlog::error("    Aliases in a component or instance type may only "
                    "refer to types or instances."sv);
      return Unexpect(ErrCode::Value::ComponentInvalidTypeReference);
    }
    const auto &[InstIdx, Name] = Alias.getExport();
    const auto *Inst = S.getCoreInstance(InstIdx);
    if (Inst == nullptr) {
      spdlog::error(ErrCode::Value::ComponentIndexOutOfBounds);
      spdlog::error("    Core instance index {} out of bounds (size {})."sv,
                    InstIdx, S.CoreInstances.size());
      return Unexpect(ErrCode::Value::ComponentIndexOutOfBounds);
    }
    auto It = Inst->Exports.find(Name);
    const auto CS = Sort.getCoreSortType();
    if (It == Inst->Exports.end()) {
      const auto Code = CS == AST::Component::Sort::CoreSortType::Tag
                            ? ErrCode::Value::ComponentUnknownCoreTag
                            : ErrCode::Value::ComponentUnknownExport;
      spdlog::error(Code);
      spdlog::error("    Core instance {} has no export named '{}'."sv, InstIdx,
                    Name);
      return Unexpect(Code);
    }
    const auto &Ext = It->second;
    const bool KindOk = (CS == AST::Component::Sort::CoreSortType::Func &&
                         Ext.Kind == ExternalType::Function) ||
                        (CS == AST::Component::Sort::CoreSortType::Table &&
                         Ext.Kind == ExternalType::Table) ||
                        (CS == AST::Component::Sort::CoreSortType::Memory &&
                         Ext.Kind == ExternalType::Memory) ||
                        (CS == AST::Component::Sort::CoreSortType::Global &&
                         Ext.Kind == ExternalType::Global) ||
                        (CS == AST::Component::Sort::CoreSortType::Tag &&
                         Ext.Kind == ExternalType::Tag);
    if (!KindOk) {
      const auto Code = CS == AST::Component::Sort::CoreSortType::Tag
                            ? ErrCode::Value::ComponentUnknownCoreTag
                            : ErrCode::Value::ComponentInvalidTypeReference;
      spdlog::error(Code);
      spdlog::error("    Core export '{}' does not match the alias sort."sv,
                    Name);
      return Unexpect(Code);
    }
    S.addCoreExtern(Ext);
    return {};
  }
  case AST::Component::Alias::TargetType::Outer: {
    const auto &[Ct, Idx] = Alias.getOuter();
    auto *Target = CompCtx.getScope(Ct);
    if (Target == nullptr) {
      spdlog::error(ErrCode::Value::ComponentInvalidOuterAliasCount);
      spdlog::error("    Outer alias count {} exceeds enclosing scopes."sv, Ct);
      return Unexpect(ErrCode::Value::ComponentInvalidOuterAliasCount);
    }
    if (Sort.isCore()) {
      switch (Sort.getCoreSortType()) {
      case AST::Component::Sort::CoreSortType::Module: {
        if (InTypeDecl) {
          spdlog::error(ErrCode::Value::ComponentInvalidTypeReference);
          spdlog::error("    Aliases in a component or instance type may "
                        "only refer to types or instances."sv);
          return Unexpect(ErrCode::Value::ComponentInvalidTypeReference);
        }
        const auto *Mod = Target->getCoreModule(Idx);
        if (Mod == nullptr) {
          spdlog::error(ErrCode::Value::ComponentIndexOutOfBounds);
          spdlog::error("    Aliased core module index {} out of bounds."sv,
                        Idx);
          return Unexpect(ErrCode::Value::ComponentIndexOutOfBounds);
        }
        S.addCoreModule(Mod);
        return {};
      }
      case AST::Component::Sort::CoreSortType::Type: {
        const auto *Entry = Target->getCoreType(Idx);
        if (Entry == nullptr) {
          spdlog::error(ErrCode::Value::ComponentTypeIndexOutOfBounds);
          spdlog::error("    Aliased core type index {} out of bounds."sv, Idx);
          return Unexpect(ErrCode::Value::ComponentTypeIndexOutOfBounds);
        }
        S.addCoreType(*Entry);
        return {};
      }
      default:
        assumingUnreachable();
      }
    }
    switch (Sort.getSortType()) {
    case AST::Component::Sort::SortType::Type: {
      const auto *Entry = Target->getType(Idx);
      if (Entry == nullptr) {
        spdlog::error(ErrCode::Value::ComponentTypeIndexOutOfBounds);
        spdlog::error("    Aliased type index {} out of bounds."sv, Idx);
        return Unexpect(ErrCode::Value::ComponentTypeIndexOutOfBounds);
      }
      // A type crossing the boundary of a component or of a component type
      // must carry no free resource id. An instance type is transparent.
      bool IsCrossing = false;
      for (uint32_t Level = 0; Level < Ct && !IsCrossing; ++Level) {
        const auto Kind = CompCtx.getScope(Level)->Kind;
        IsCrossing = Kind == Component::ScopeKind::Component ||
                     Kind == Component::ScopeKind::ComponentType;
      }
      if (IsCrossing) {
        std::unordered_set<uint32_t> Ids;
        Component::ExternInfo Probe;
        Probe.Kind = Component::ExternKind::TypeBound;
        Probe.Type = *Entry;
        CompCtx.collectResources(Probe, Ids);
        // Ids bound by the aliased type itself are not free.
        const Component::Scope *Binder = nullptr;
        if (Entry->Inst != nullptr) {
          Binder = Entry->Inst->DeclScope;
        } else if (Entry->Comp != nullptr) {
          Binder = Entry->Comp->DeclScope;
        }
        bool HasFree = false;
        for (const uint32_t Id : Ids) {
          if (Binder == nullptr || !CompCtx.isDeclaredIn(Id, *Binder)) {
            HasFree = true;
            break;
          }
        }
        if (HasFree) {
          spdlog::error(ErrCode::Value::ComponentAliasResourceLeak);
          spdlog::error(
              "    Cannot alias an outer type which transitively refers to "
              "resources not defined in the current component."sv);
          return Unexpect(ErrCode::Value::ComponentAliasResourceLeak);
        }
      }
      S.addType(*Entry);
      return {};
    }
    case AST::Component::Sort::SortType::Component: {
      if (InTypeDecl) {
        spdlog::error(ErrCode::Value::ComponentInvalidTypeReference);
        spdlog::error("    Aliases in a component or instance type may only "
                      "refer to types or instances."sv);
        return Unexpect(ErrCode::Value::ComponentInvalidTypeReference);
      }
      const auto *Comp = Target->getComponent(Idx);
      if (Comp == nullptr) {
        spdlog::error(ErrCode::Value::ComponentIndexOutOfBounds);
        spdlog::error("    Aliased component index {} out of bounds."sv, Idx);
        return Unexpect(ErrCode::Value::ComponentIndexOutOfBounds);
      }
      S.addComponent(Comp);
      return {};
    }
    default:
      assumingUnreachable();
    }
  }
  default:
    assumingUnreachable();
  }
}

Expect<void>
Validator::validate(const AST::Component::TypeSection &TypeSec) noexcept {
  for (const auto &Type : TypeSec.getContent()) {
    EXPECTED_TRY(validate(Type).map_error([](auto E) {
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_Type));
      return E;
    }));
  }
  return {};
}

Expect<void>
Validator::validate(const AST::Component::CanonSection &CanonSec) noexcept {
  for (const auto &Canon : CanonSec.getContent()) {
    EXPECTED_TRY(validate(Canon).map_error([](auto E) {
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_Canon));
      return E;
    }));
  }
  return {};
}

Expect<void>
Validator::validate(const AST::Component::StartSection &StartSec) noexcept {
  const auto &Start = StartSec.getContent();
  auto &S = CompCtx.getTop();
  const auto *FI = S.getFunc(Start.getFunctionIndex());
  if (FI == nullptr || FI->FT == nullptr) {
    spdlog::error(ErrCode::Value::ComponentFunctionIndexOutOfBounds);
    spdlog::error("    Start function index {} out of bounds (size {})."sv,
                  Start.getFunctionIndex(), S.Funcs.size());
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_Start));
    return Unexpect(ErrCode::Value::ComponentFunctionIndexOutOfBounds);
  }
  const auto Params = FI->FT->getParamList();
  const auto Args = Start.getArguments();
  if (Params.size() != Args.size()) {
    spdlog::error(ErrCode::Value::ComponentTypeMismatch);
    spdlog::error("    Start takes {} arguments but the function has {} "
                  "parameters."sv,
                  Args.size(), Params.size());
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_Start));
    return Unexpect(ErrCode::Value::ComponentTypeMismatch);
  }
  for (size_t I = 0; I < Args.size(); ++I) {
    const uint32_t ValIdx = Args[I];
    if (ValIdx >= S.Values.size()) {
      spdlog::error(ErrCode::Value::ComponentInvalidIndex);
      spdlog::error("    Start argument value index {} out of bounds."sv,
                    ValIdx);
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_Start));
      return Unexpect(ErrCode::Value::ComponentInvalidIndex);
    }
    EXPECTED_TRY(S.consumeValue(ValIdx).map_error([ValIdx](auto E) {
      spdlog::error("    Start argument value {} was already consumed."sv,
                    ValIdx);
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_Start));
      return E;
    }));
    Component::ResourceMap Subst;
    if (!Component::Matcher::matchValType(
            CompCtx, S.Values[ValIdx].Type,
            {Params[I].getValType(), FI->Home, FI->Remap}, Subst)) {
      spdlog::error(ErrCode::Value::ComponentTypeMismatch);
      spdlog::error("    Start argument {} type mismatch."sv, I);
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_Start));
      return Unexpect(ErrCode::Value::ComponentTypeMismatch);
    }
  }
  const auto &Result = FI->FT->getResult();
  if (Start.getResult() != FI->FT->getResultArity()) {
    spdlog::error(ErrCode::Value::ComponentTypeMismatch);
    spdlog::error("    Start declares {} results but the function has {}."sv,
                  Start.getResult(), FI->FT->getResultArity());
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_Start));
    return Unexpect(ErrCode::Value::ComponentTypeMismatch);
  }
  if (Result.has_value()) {
    S.addValue({*Result, FI->Home, FI->Remap});
  }
  return {};
}

Expect<void> Validator::validate(const AST::Component::ImportSection &ImpSec,
                                 Component::Shape &Out) noexcept {
  for (const auto &Import : ImpSec.getContent()) {
    EXPECTED_TRY(validate(Import, Out).map_error([](auto E) {
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_Import));
      return E;
    }));
  }
  return {};
}

Expect<void> Validator::validate(const AST::Component::Import &Im,
                                 Component::Shape &Out) noexcept {
  // The descriptor is checked before the import name.
  Component::ExternInfo Resolved;
  EXPECTED_TRY(validate(Im.getDesc(), true, Resolved));
  EXPECTED_TRY(auto Info,
               CompCtx.addImport(Im.getName(), Resolved, Im.getImplements(),
                                 Im.getVersionSuffixes()));
  Out.Imports.emplace_back(std::string(Im.getName()), Info);
  return {};
}

Expect<void> Validator::validate(const AST::Component::ExportSection &ExpSec,
                                 Component::Shape &Out) noexcept {
  for (const auto &Export : ExpSec.getContent()) {
    EXPECTED_TRY(validate(Export, Out).map_error([](auto E) {
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_Export));
      return E;
    }));
  }
  return {};
}

Expect<void> Validator::validate(const AST::Component::Export &Ex,
                                 Component::Shape &Out) noexcept {
  auto &S = CompCtx.getTop();
  // Index bounds are diagnosed before the name; a valid name refines the code.
  {
    const auto &SI = Ex.getSortIndex();
    Component::ExternName CN;
    const bool NameOk = CN.parse(Ex.getName()).has_value();
    const uint32_t Idx = SI.getIdx();
    bool OOB = false;
    ErrCode::Value Code = ErrCode::Value::ComponentIndexOutOfBounds;
    if (SI.getSort().isCore()) {
      if (SI.getSort().getCoreSortType() ==
              AST::Component::Sort::CoreSortType::Module &&
          S.getCoreModule(Idx) == nullptr) {
        OOB = true;
        if (NameOk) {
          Code = ErrCode::Value::ComponentModuleIndexOutOfBounds;
        }
      }
    } else {
      switch (SI.getSort().getSortType()) {
      case AST::Component::Sort::SortType::Func:
        if (S.getFunc(Idx) == nullptr) {
          OOB = true;
          if (NameOk) {
            Code = ErrCode::Value::ComponentFunctionIndexOutOfBounds;
          }
        }
        break;
      case AST::Component::Sort::SortType::Instance:
        if (S.getInstance(Idx) == nullptr) {
          OOB = true;
          if (NameOk) {
            Code = ErrCode::Value::ComponentInstanceIndexOutOfBounds;
          }
        }
        break;
      default:
        break;
      }
    }
    if (OOB) {
      spdlog::error(Code);
      spdlog::error("    Export index {} out of bounds."sv, Idx);
      return Unexpect(Code);
    }
  }
  EXPECTED_TRY(auto Inferred, CompCtx.getExtern(Ex.getSortIndex()));
  // Exporting a value consumes it.
  if (!Ex.getSortIndex().getSort().isCore() &&
      Ex.getSortIndex().getSort().getSortType() ==
          AST::Component::Sort::SortType::Value) {
    const uint32_t ValIdx = Ex.getSortIndex().getIdx();
    EXPECTED_TRY(S.consumeValue(ValIdx).map_error([ValIdx](auto E) {
      spdlog::error("    Exported value {} was already consumed."sv, ValIdx);
      return E;
    }));
    // Exported values must not transitively contain borrow handles.
    if (CompCtx.hasBorrow(S.Values[ValIdx].Type)) {
      spdlog::error(ErrCode::Value::ComponentInvalidTypeReference);
      spdlog::error("    Exported value types cannot contain borrows."sv);
      return Unexpect(ErrCode::Value::ComponentInvalidTypeReference);
    }
  }
  EXPECTED_TRY(Component::ExternName CN,
               CompCtx.registerExportName(
                   Ex.getName(),
                   Inferred.Kind == Component::ExternKind::InstanceType,
                   Ex.getImplements(), Ex.getVersionSuffixes()));
  std::optional<Component::ExternInfo> Ascribed;
  if (Ex.getDesc().has_value()) {
    EXPECTED_TRY(validate(*Ex.getDesc(), false, Ascribed.emplace()));
  }
  EXPECTED_TRY(auto Result, CompCtx.addExport(CN, Inferred, Ascribed));
  // The re-exported value index is born consumed.
  if (Result.Kind == Component::ExternKind::ValueBound) {
    CompCtx.getTop().Values.back().Consumed = true;
  }
  Out.Exports.emplace(std::string(Ex.getName()), Result);
  return {};
}

Expect<void>
Validator::validate(const AST::Component::ValueSection &ValSec) noexcept {
  for (const auto &Value : ValSec.getContent()) {
    EXPECTED_TRY(CompCtx.validate(Value.getType()).map_error([](auto E) {
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_Value));
      return E;
    }));
    if (CompCtx.hasHandle({Value.getType(), &CompCtx.getTop(), nullptr})) {
      spdlog::error(ErrCode::Value::ComponentValueContainsHandle);
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_Value));
      return Unexpect(ErrCode::Value::ComponentValueContainsHandle);
    }
    Component::ValueDecoder Decoder(Value.getData(), CompCtx.getTop());
    auto Decoded = Decoder.decode(Value.getType());
    if (!Decoded) {
      spdlog::error(ErrCode::Value::ComponentMalformedValue);
      spdlog::error("    Value definition payload does not match its type."sv);
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_Value));
      return Unexpect(ErrCode::Value::ComponentMalformedValue);
    }
    Value.setDecoded(std::move(*Decoded));
    CompCtx.getTop().addValue({Value.getType(), &CompCtx.getTop(), nullptr});
  }
  return {};
}

} // namespace Validator
} // namespace WasmEdge
