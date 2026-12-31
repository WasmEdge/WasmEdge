// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "executor/executor.h"

#include "common/errinfo.h"
#include "common/spdlog.h"
#include "gc/controller.h"
#include "runtime/refheap.h"

#include <cstdint>
#include <string_view>
#include <utility>

namespace WasmEdge {
namespace Executor {

// Instantiate core module sections. See "include/executor/executor.h".
Expect<void>
Executor::instantiateModule(const CoreModuleFinder &ModuleFinder,
                            Runtime::Instance::ModuleInstance &ModInst,
                            const AST::Module &Mod, StopState *Stop) {
  GC::Controller::startWorkersAtEntry();
  auto ReportError = [](ASTNodeAttr Attr) {
    return [Attr](auto E) {
      spdlog::error(ErrInfo::InfoAST(Attr));
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
      return E;
    };
  };
  auto ReportUnloggedError = [&ReportError](ASTNodeAttr Attr) {
    return [Report = ReportError(Attr)](auto E) {
      spdlog::error(E);
      return Report(E);
    };
  };

  // Create the stack manager.
  EXPECTED_TRY(auto *Heap, Runtime::RefHeap::tryGetGlobal().map_error(
                               ReportUnloggedError(ASTNodeAttr::Module)));
  Runtime::StackManager StackMgr(*Heap->getController(),
                                 &GC::getThreadRecord().PendingExn);
  InvocationScope Scope;
  EXPECTED_TRY(Scope.start(StackMgr, Prod, Stop)
                   .map_error(ReportUnloggedError(ASTNodeAttr::Module)));

  // Instantiate Function Types in Module Instance. (TypeSec)
  for (auto &SubType : Mod.getTypeSection().getContent()) {
    // Copy defined types to module instance.
    EXPECTED_TRY(ModInst.addDefinedType(SubType).map_error(
        ReportUnloggedError(ASTNodeAttr::Sec_Type)));
  }

  // Instantiate ImportSection and do import matching. (ImportSec)
  const AST::ImportSection &ImportSec = Mod.getImportSection();
  EXPECTED_TRY(instantiate(ModuleFinder, ModInst, ImportSec)
                   .map_error(ReportError(ASTNodeAttr::Sec_Import)));

  // Instantiate Functions in module. (FunctionSec, CodeSec)
  const AST::FunctionSection &FuncSec = Mod.getFunctionSection();
  const AST::CodeSection &CodeSec = Mod.getCodeSection();
  EXPECTED_TRY(instantiate(ModInst, FuncSec, CodeSec)
                   .map_error(ReportUnloggedError(ASTNodeAttr::Sec_Function)));

  // Instantiate MemorySection (MemorySec)
  const AST::MemorySection &MemSec = Mod.getMemorySection();
  EXPECTED_TRY(instantiate(ModInst, MemSec)
                   .map_error(ReportError(ASTNodeAttr::Sec_Memory)));

  // Instantiate TagSection (TagSec)
  const AST::TagSection &TagSec = Mod.getTagSection();
  // This function will always success.
  instantiate(ModInst, TagSec);

  // Push a new frame {ModInst, locals:none}
  StackMgr.pushFrame(&ModInst, AST::Instruction(), 0, 0);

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
  EXPECTED_TRY(initTable(StackMgr, ElemSec)
                   .map_error(ReportError(ASTNodeAttr::Sec_Element)));

  // Initialize memory instances
  EXPECTED_TRY(initMemory(StackMgr, DataSec)
                   .map_error(ReportError(ASTNodeAttr::Sec_Data)));

  // Instantiate StartSection (StartSec)
  const AST::StartSection &StartSec = Mod.getStartSection();
  if (StartSec.getContent()) {
    // Get the module instance from ID.
    ModInst.setStartIdx(*StartSec.getContent());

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
                      std::optional<std::string_view> Name, StopState *Stop,
                      Runtime::RegistrationId *Id) {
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

  // The containers of the module register with the collector of the heap.
  if (const auto Heap = Runtime::RefHeap::tryGetGlobal(); unlikely(!Heap)) {
    spdlog::error(Heap.error());
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
    return Unexpect(Heap);
  }

  // Insert the module instance into the store manager and retrieve it.
  std::unique_ptr<Runtime::Instance::ModuleInstance> ModInst;
  if (Name.has_value()) {
    ModInst = std::make_unique<Runtime::Instance::ModuleInstance>(Name.value());
  } else {
    ModInst = std::make_unique<Runtime::Instance::ModuleInstance>("");
  }
  if (unlikely(ModInst->getNode() == nullptr)) {
    spdlog::error(ErrCode::Value::AllocationFailed);
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
    return Unexpect(ErrCode::Value::AllocationFailed);
  }

  // Each import adds at most one dependency. Reserve the room now, because the
  // finder adds them under the lock of the store.
  EXPECTED_TRY(ModInst
                   ->reserveDependencies(static_cast<uint32_t>(
                       Mod.getImportSection().getContent().size()))
                   .map_error([](auto E) {
                     spdlog::error(E);
                     spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
                     return E;
                   }));

  // A provider found in the store becomes a dependency of this instance.
  using Runtime::Instance::ModuleInstance;
  CoreModuleFinder ModuleFinder =
      [&StoreMgr,
       &ModInst](std::string_view ModName) -> Expect<const ModuleInstance *> {
    return StoreMgr.withModuleLocked(
        ModName,
        [&ModInst](
            const ModuleInstance *Found) -> Expect<const ModuleInstance *> {
          if (Found) {
            EXPECTED_TRY(
                ModInst->addDependency(*const_cast<ModuleInstance *>(Found)));
          }
          return Found;
        });
  };

  // The instances of a failed instantiation remain referenceable once it can
  // publish references to them.
  EXPECTED_TRY(instantiateModule(ModuleFinder, *ModInst, Mod, Stop)
                   .map_error([&StoreMgr, &ModInst](auto E) {
                     if (ModInst->isContextBuilt()) {
                       StoreMgr.recycleModule(std::move(ModInst));
                     }
                     return E;
                   }));

  // For a named module, register it in the store.
  if (Name.has_value()) {
    EXPECTED_TRY(const auto NewId,
                 StoreMgr.addRegistration(ModInst.get(), Name.value())
                     .map_error([&StoreMgr, &ModInst](auto E) {
                       spdlog::error(E);
                       spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
                       StoreMgr.recycleModule(std::move(ModInst));
                       return E;
                     }));
    if (Id != nullptr) {
      *Id = NewId;
    }
  }

  return ModInst;
}

} // namespace Executor
} // namespace WasmEdge
