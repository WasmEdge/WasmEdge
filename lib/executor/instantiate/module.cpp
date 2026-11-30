// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "executor/executor.h"

#include "common/errinfo.h"
#include "common/spdlog.h"
#include "experimental/scope.hpp"

#include <algorithm>
#include <cstdint>
#include <string_view>
#include <utility>

namespace WasmEdge {
namespace Executor {

// Instantiate core module sections. See "include/executor/executor.h".
Expect<void> Executor::instantiateModule(
    const CoreModuleFinder &ModuleFinder,
    Runtime::Instance::ModuleInstance &ModInst, const AST::Module &Mod,
    Runtime::StoreManager::FailedModuleSlot *FailedSlot) {
  // Create the stack manager.
  Runtime::StackManager StackMgr;

  // Instantiate Function Types in Module Instance. (TypeSec)
  for (auto &SubType : Mod.getTypeSection().getContent()) {
    // Copy defined types to module instance.
    ModInst.addDefinedType(SubType);
  }

  auto ReportError = [](ASTNodeAttr Attr) {
    return [Attr](auto E) {
      spdlog::error(ErrInfo::InfoAST(Attr));
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
      return E;
    };
  };

  // Instantiate ImportSection and do import matching. (ImportSec)
  const AST::ImportSection &ImportSec = Mod.getImportSection();
  EXPECTED_TRY(instantiate(ModuleFinder, ModInst, ImportSec)
                   .map_error(ReportError(ASTNodeAttr::Sec_Import)));

  // Instantiate Functions in module. (FunctionSec, CodeSec)
  const AST::FunctionSection &FuncSec = Mod.getFunctionSection();
  const AST::CodeSection &CodeSec = Mod.getCodeSection();
  // This function will always success.
  instantiate(ModInst, FuncSec, CodeSec);

  // Instantiate MemorySection (MemorySec)
  const AST::MemorySection &MemSec = Mod.getMemorySection();
  EXPECTED_TRY(instantiate(ModInst, MemSec)
                   .map_error(ReportError(ASTNodeAttr::Sec_Memory)));

  // Instantiate TagSection (TagSec)
  const AST::TagSection &TagSec = Mod.getTagSection();
  // This function will always success.
  instantiate(ModInst, TagSec);

  // Push a new frame {ModInst, locals:none}
  StackMgr.pushFrame(&ModInst, AST::InstrView::iterator(), 0, 0);

  // Instantiate GlobalSection (GlobalSec)
  const AST::GlobalSection &GlobSec = Mod.getGlobalSection();
  EXPECTED_TRY(instantiate(StackMgr, ModInst, GlobSec)
                   .map_error(ReportError(ASTNodeAttr::Sec_Global)));

  // Instantiate TableSection (TableSec)
  const AST::TableSection &TabSec = Mod.getTableSection();
  EXPECTED_TRY(instantiate(StackMgr, ModInst, TabSec)
                   .map_error(ReportError(ASTNodeAttr::Sec_Table)));

  // Instantiate ExportSection (ExportSec)
  const AST::ExportSection &ExportSec = Mod.getExportSection();
  // This function will always success.
  instantiate(ModInst, ExportSec);

  // Instantiate ElementSection (ElemSec)
  const AST::ElementSection &ElemSec = Mod.getElementSection();
  EXPECTED_TRY(instantiate(StackMgr, ModInst, ElemSec)
                   .map_error(ReportError(ASTNodeAttr::Sec_Element)));

  // Instantiate DataSection (DataSec)
  const AST::DataSection &DataSec = Mod.getDataSection();
  EXPECTED_TRY(instantiate(StackMgr, ModInst, DataSec)
                   .map_error(ReportError(ASTNodeAttr::Sec_Data)));

  // Build the context before the active segments: they may write functions of
  // this module into imported tables, callable even if instantiation fails.
  ModInst.buildContext();

  // Initialize table instances
  EXPECTED_TRY(initTable(StackMgr, ElemSec, FailedSlot)
                   .map_error(ReportError(ASTNodeAttr::Sec_Element)));

  // Initialize memory instances
  EXPECTED_TRY(initMemory(StackMgr, DataSec)
                   .map_error(ReportError(ASTNodeAttr::Sec_Data)));

  // Instantiate StartSection (StartSec)
  const AST::StartSection &StartSec = Mod.getStartSection();
  if (StartSec.getContent()) {
    // Get the module instance from ID.
    ModInst.setStartIdx(*StartSec.getContent());

    // The start function can publish references to this module through its
    // imports. Imported memories and numeric globals hold no references.
    if (FailedSlot &&
        std::any_of(
            ImportSec.getContent().begin(), ImportSec.getContent().end(),
            [](const AST::ImportDesc &ImpDesc) {
              switch (ImpDesc.getExternalType()) {
              case ExternalType::Memory:
                return false;
              case ExternalType::Global:
                return ImpDesc.getExternalGlobalType().getValType().isRefType();
              default:
                return true;
              }
            })) {
      FailedSlot->prepare();
    }

    // Get function instance.
    const auto *FuncInst = ModInst.getStartFunc();

    // Execute instruction.
    EXPECTED_TRY(runFunction(StackMgr, *FuncInst, {}).map_error([](auto E) {
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
      return E;
    }));
  }

  // Pop Frame.
  StackMgr.popFrame();

  // Instantiation done; finalize so the executor reads instances lock-free.
  ModInst.finalizeInstantiation();

  return {};
}

// Instantiate module instance. See "include/executor/executor.h".
Expect<std::unique_ptr<Runtime::Instance::ModuleInstance>>
Executor::instantiate(Runtime::StoreManager &StoreMgr, const AST::Module &Mod,
                      std::optional<std::string_view> Name) {
  // Check that the module is validated.
  if (unlikely(!Mod.getIsValidated())) {
    spdlog::error(ErrCode::Value::NotValidated);
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
    return Unexpect(ErrCode::Value::NotValidated);
  }

  // Check whether the module name is duplicated during registration.
  if (Name.has_value()) {
    const auto *FindModInst = StoreMgr.findModule(Name.value());
    if (FindModInst != nullptr) {
      spdlog::error(ErrCode::Value::ModuleNameConflict);
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
      return Unexpect(ErrCode::Value::ModuleNameConflict);
    }
  }

  // Insert the module instance into the store manager and retrieve it.
  std::unique_ptr<Runtime::Instance::ModuleInstance> ModInst;
  if (Name.has_value()) {
    ModInst = std::make_unique<Runtime::Instance::ModuleInstance>(Name.value());
  } else {
    ModInst = std::make_unique<Runtime::Instance::ModuleInstance>("");
  }

  // A provider found in the store becomes a dependency of this instance.
  CoreModuleFinder ModuleFinder = [&StoreMgr,
                                   &ModInst](std::string_view ModName)
      -> const WasmEdge::Runtime::Instance::ModuleInstance * {
    using WasmEdge::Runtime::Instance::ModuleInstance;
    return StoreMgr.withModuleLocked(
        ModName,
        [&ModInst](const ModuleInstance *Found) -> const ModuleInstance * {
          if (Found) {
            ModInst->addDependency(*const_cast<ModuleInstance *>(Found));
          }
          return Found;
        });
  };

  // A failed module stays alive in the store when it published references to
  // itself, and is freed otherwise. Its store entry is prepared before each
  // publication, so that keeping it does not allocate.
  Runtime::StoreManager::FailedModuleSlot FailedSlot;
  cxx20::scope_exit ReleaseFailedModule(
      [&StoreMgr, &ModInst, &FailedSlot]() noexcept {
        if (FailedSlot.isPrepared()) {
          StoreMgr.retainFailedModule(FailedSlot, std::move(ModInst));
        } else {
          ModInst.release()->terminate();
        }
      });

  EXPECTED_TRY(instantiateModule(ModuleFinder, *ModInst, Mod, &FailedSlot));

  // For a named module, register it in the store.
  if (Name.has_value()) {
    EXPECTED_TRY(StoreMgr.registerModule(ModInst.get()).map_error([](auto E) {
      spdlog::error(E);
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
      return E;
    }));
  }

  ReleaseFailedModule.release();
  return ModInst;
}

} // namespace Executor
} // namespace WasmEdge
