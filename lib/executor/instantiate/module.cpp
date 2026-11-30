// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "executor/executor.h"

#include "common/errinfo.h"
#include "common/spdlog.h"
#include "experimental/scope.hpp"

#include <algorithm>
#include <cstdint>
#include <string_view>

namespace WasmEdge {
namespace Executor {

// Instantiate module instance. See "include/executor/Executor.h".
Expect<std::unique_ptr<Runtime::Instance::ModuleInstance>>
Executor::instantiate(Runtime::StoreManager &StoreMgr, const AST::Module &Mod,
                      std::optional<std::string_view> Name) {
  // Check that the module is validated.
  if (unlikely(!Mod.getIsValidated())) {
    spdlog::error(ErrCode::Value::NotValidated);
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
    return Unexpect(ErrCode::Value::NotValidated);
  }

  // Create the stack manager.
  Runtime::StackManager StackMgr;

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

  // Instantiate Function Types in Module Instance. (TypeSec)
  for (auto &SubType : Mod.getTypeSection().getContent()) {
    // Copy defined types to module instance.
    ModInst->addDefinedType(SubType);
  }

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

  auto ReportModuleError = [](auto E) {
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
    return E;
  };

  auto ReportError = [](ASTNodeAttr Attr) {
    return [Attr](auto E) {
      spdlog::error(ErrInfo::InfoAST(Attr));
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
      return E;
    };
  };

  // Instantiate ImportSection and do import matching. (ImportSec)
  const AST::ImportSection &ImportSec = Mod.getImportSection();
  EXPECTED_TRY(instantiate(
                   [&StoreMgr, &ModInst](std::string_view ModName)
                       -> const WasmEdge::Runtime::Instance::ModuleInstance * {
                     using WasmEdge::Runtime::Instance::ModuleInstance;
                     return StoreMgr.withModuleLocked(
                         ModName,
                         [&ModInst](const ModuleInstance *Found)
                             -> const ModuleInstance * {
                           if (Found) {
                             ModInst->addDependency(
                                 *const_cast<ModuleInstance *>(Found));
                           }
                           return Found;
                         });
                   },
                   *ModInst, ImportSec)
                   .map_error(ReportError(ASTNodeAttr::Sec_Import)));

  // Instantiate Functions in module. (FunctionSec, CodeSec)
  const AST::FunctionSection &FuncSec = Mod.getFunctionSection();
  const AST::CodeSection &CodeSec = Mod.getCodeSection();
  // This function will always success.
  instantiate(*ModInst, FuncSec, CodeSec);

  // Instantiate MemorySection (MemorySec)
  const AST::MemorySection &MemSec = Mod.getMemorySection();
  // This function will always success.
  instantiate(*ModInst, MemSec);

  // Instantiate TagSection (TagSec)
  const AST::TagSection &TagSec = Mod.getTagSection();
  // This function will always success.
  instantiate(*ModInst, TagSec);

  // Push a new frame {ModInst, locals:none}
  StackMgr.pushFrame(ModInst.get(), AST::InstrView::iterator(), 0, 0);

  // Instantiate GlobalSection (GlobalSec)
  const AST::GlobalSection &GlobSec = Mod.getGlobalSection();
  EXPECTED_TRY(instantiate(StackMgr, *ModInst, GlobSec)
                   .map_error(ReportError(ASTNodeAttr::Sec_Global)));

  // Instantiate TableSection (TableSec)
  const AST::TableSection &TabSec = Mod.getTableSection();
  EXPECTED_TRY(instantiate(StackMgr, *ModInst, TabSec)
                   .map_error(ReportError(ASTNodeAttr::Sec_Table)));

  // Instantiate ExportSection (ExportSec)
  const AST::ExportSection &ExportSec = Mod.getExportSection();
  // This function will always success.
  instantiate(*ModInst, ExportSec);

  // Instantiate ElementSection (ElemSec)
  const AST::ElementSection &ElemSec = Mod.getElementSection();
  EXPECTED_TRY(instantiate(StackMgr, *ModInst, ElemSec)
                   .map_error(ReportError(ASTNodeAttr::Sec_Element)));

  // Instantiate DataSection (DataSec)
  const AST::DataSection &DataSec = Mod.getDataSection();
  EXPECTED_TRY(instantiate(StackMgr, *ModInst, DataSec)
                   .map_error(ReportError(ASTNodeAttr::Sec_Data)));

  // Build the context before the active segments: they may write functions of
  // this module into imported tables, callable even if instantiation fails.
  ModInst->buildContext();

  // Initialize table instances
  EXPECTED_TRY(initTable(StackMgr, ElemSec, &FailedSlot)
                   .map_error(ReportError(ASTNodeAttr::Sec_Element)));

  // Initialize memory instances
  EXPECTED_TRY(initMemory(StackMgr, DataSec)
                   .map_error(ReportError(ASTNodeAttr::Sec_Data)));

  // Instantiate StartSection (StartSec)
  const AST::StartSection &StartSec = Mod.getStartSection();
  if (StartSec.getContent()) {
    // Get the module instance from ID.
    ModInst->setStartIdx(*StartSec.getContent());

    // The start function can publish references to this module through its
    // imports. Imported memories hold no references.
    if (std::any_of(ImportSec.getContent().begin(),
                    ImportSec.getContent().end(),
                    [](const AST::ImportDesc &ImpDesc) {
                      return ImpDesc.getExternalType() != ExternalType::Memory;
                    })) {
      FailedSlot.prepare();
    }

    // Get function instance.
    const auto *FuncInst = ModInst->getStartFunc();

    // Execute instruction.
    EXPECTED_TRY(
        runFunction(StackMgr, *FuncInst, {}).map_error(ReportModuleError));
  }

  // Pop Frame.
  StackMgr.popFrame();

  // Instantiation done; finalize so the executor reads instances lock-free.
  ModInst->finalizeInstantiation();

  // For a named module, register it in the store.
  if (Name.has_value()) {
    EXPECTED_TRY(StoreMgr.registerModule(ModInst.get()).map_error([&](auto E) {
      spdlog::error(E);
      return ReportModuleError(E);
    }));
  }

  ReleaseFailedModule.release();
  return ModInst;
}

} // namespace Executor
} // namespace WasmEdge
