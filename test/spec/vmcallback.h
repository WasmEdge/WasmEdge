// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/spec/vmcallback.h - VM callbacks for spec tests -----===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the SpecTest callbacks that every runner on a VM shares.
///
//===----------------------------------------------------------------------===//

#pragma once

#include "common/errcode.h"
#include "common/filesystem.h"
#include "hostfunc.h"
#include "loader/loader.h"
#include "spectest.h"
#include "validator/validator.h"
#include "vm/component_vm.h"
#include "vm/vm.h"

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace WasmEdge {
namespace SpecTestVM {

/// Register each shared module of the VM Src in the VM Dst under its alias
/// name. A thread then imports the module by the name that it expects.
inline void
shareModules(VM::VM &Dst, VM::VM &Src,
             const std::vector<std::pair<std::string, std::string>> &Shared) {
  for (const auto &[ParentName, AliasName] : Shared) {
    if (const auto *ModInst = Src.getStoreManager().findModule(ParentName)) {
      Dst.registerModule(AliasName, *ModInst);
    }
  }
}

/// Parse a wasm unit with the loader. For a binary file or a text file, Source
/// is the UTF-8 path of the file. Otherwise, Source holds the raw bytes of a
/// binary module or of a text module.
inline Expect<SpecTest::WasmUnit>
parse(std::string_view Source, Wast::ModuleType Type, const Configure &Conf) {
  Loader::Loader Ld(Conf);
  if (Type == Wast::ModuleType::BinaryFile ||
      Type == Wast::ModuleType::TextFile) {
    return Ld.parseWasmUnit(u8path(Source));
  }
  EXPECTED_TRY(
      auto ModPtr,
      Ld.parseModule(Span<const uint8_t>(
          reinterpret_cast<const uint8_t *>(Source.data()), Source.size())));
  return SpecTest::WasmUnit(std::move(ModPtr));
}

/// Instantiate a module. A named module is registered in the store manager,
/// and an anonymous module becomes the active module of the VM.
inline Expect<void> instantiate(VM::VM &VM, const std::string &ModName,
                                const AST::Module &Mod) {
  if (!ModName.empty()) {
    return VM.registerModule(ModName, Mod);
  }
  return VM.loadWasm(Mod)
      .and_then([&VM]() { return VM.validate(); })
      .and_then([&VM]() { return VM.instantiate(); });
}

/// Validate a module or a component with the configuration of the VM.
inline Expect<void> validate(VM::VM &VM, SpecTest::WasmUnit &Unit) {
  Validator::Validator Valid(VM.getExecutor().getConfigure());
  if (std::holds_alternative<std::unique_ptr<AST::Module>>(Unit)) {
    return Valid.validate(*std::get<std::unique_ptr<AST::Module>>(Unit));
  }
  return Valid.validate(
      *std::get<std::unique_ptr<AST::Component::Component>>(Unit));
}

/// Give the module instance ModName the extra name Alias in the store of the
/// VM. The VM keeps the ownership of the instance. The executor adds the name
/// directly, because VM::registerModule resets the stage of the VM, and the
/// active module must stay usable.
///
/// A register command of a script replaces an earlier registration of the same
/// name, as in the reference interpreter. The function removes only the old
/// name from the store, so the old instance stays alive, and an instance that
/// already imports from it keeps its imports.
inline Expect<void> registerAlias(VM::VM &VM, const std::string &ModName,
                                  const std::string &Alias) {
  auto &StoreMgr = VM.getStoreManager();
  const Runtime::Instance::ModuleInstance *ModInst =
      StoreMgr.findModule(ModName);
  if (ModInst == nullptr) {
    return Unexpect(ErrCode::Value::WrongInstanceAddress);
  }
  if (StoreMgr.findModule(Alias) != nullptr) {
    EXPECTED_TRY(StoreMgr.unregisterModule(Alias));
  }
  return VM.getExecutor().registerModule(StoreMgr, *ModInst, Alias);
}

/// Invoke a function. A named module is registered in the store manager, and
/// an anonymous module is the active module of the VM.
inline Expect<std::vector<std::pair<ValVariant, ValType>>>
invoke(VM::VM &VM, const std::string &ModName, const std::string &Field,
       const std::vector<ValVariant> &Params,
       const std::vector<ValType> &ParamTypes) {
  if (!ModName.empty()) {
    return VM.execute(ModName, Field, Params, ParamTypes);
  }
  return VM.execute(Field, Params, ParamTypes);
}

/// Get the value of an exported global.
inline Expect<std::pair<ValVariant, ValType>>
get(VM::VM &VM, const std::string &ModName, const std::string &Field) {
  const Runtime::Instance::ModuleInstance *ModInst =
      ModName.empty() ? VM.getActiveModule()
                      : VM.getStoreManager().findModule(ModName);
  if (ModInst == nullptr) {
    return Unexpect(ErrCode::Value::WrongInstanceAddress);
  }
  Runtime::Instance::GlobalInstance *GlobInst =
      ModInst->findGlobalExports(Field);
  if (unlikely(GlobInst == nullptr)) {
    return Unexpect(ErrCode::Value::WrongInstanceAddress);
  }
  return std::make_pair(GlobInst->getValue(),
                        GlobInst->getGlobalType().getValType());
}

/// Set the callbacks of the spec test S for a VM with the configuration
/// ConfRef. The JSON suite and the WAST suite share these callbacks. The
/// configuration must live until the run ends.
inline void setVMCallbacks(SpecTest &S, const Configure &ConfRef) {
  using namespace std::literals;
  // Define context structure
  struct TestContext {
    WasmEdge::SpecTestModule SpecTestMod;
    WasmEdge::VM::VM VM;
    // A component-model unit runs on the component VM, over a core executor
    // of its own.
    WasmEdge::VM::ComponentVM CompVM;
    // An anonymous component takes a name of the context in the store. These
    // are the name of the latest one and the count of the names.
    std::string ActiveCompName;
    uint32_t ActiveCompCount = 0;
    // The name in the store of the component instance that an action calls.
    const std::string &getCompName(const std::string &ModName) const {
      return ModName.empty() ? ActiveCompName : ModName;
    }
    TestContext(const WasmEdge::Configure &C) : VM(C), CompVM(C) {
      VM.registerModule(SpecTestMod);
    }
  };

  S.onInit = [&ConfRef](SpecTest::ContextHandle Parent,
                        const std::vector<std::pair<std::string, std::string>>
                            &SharedModules) -> SpecTest::ContextHandle {
    // Always create VM with own Store to avoid module name conflicts
    // from built-in host modules being re-registered in a shared Store.
    auto *Ctx = new TestContext(ConfRef);
    if (Parent != nullptr) {
      SpecTestVM::shareModules(Ctx->VM, static_cast<TestContext *>(Parent)->VM,
                               SharedModules);
    }
    return Ctx;
  };

  S.onFini = [](SpecTest::ContextHandle Ctx) {
    delete static_cast<TestContext *>(Ctx);
  };

  S.onParse = [](SpecTest::ContextHandle, std::string_view Source,
                 Wast::ModuleType Type, const WasmEdge::Configure &Conf) {
    return SpecTestVM::parse(Source, Type, Conf);
  };

  S.onValidate = [](SpecTest::ContextHandle Ctx,
                    SpecTest::WasmUnit &Unit) -> Expect<void> {
    return SpecTestVM::validate(static_cast<TestContext *>(Ctx)->VM, Unit);
  };

  S.onInstantiate = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                       SpecTest::WasmUnit &Unit) -> Expect<void> {
    auto *TC = static_cast<TestContext *>(Ctx);
    if (std::holds_alternative<std::unique_ptr<AST::Module>>(Unit)) {
      return SpecTestVM::instantiate(
          TC->VM, ModName, *std::get<std::unique_ptr<AST::Module>>(Unit));
    }
    // The component VM instantiates a parsed component only under a name. An
    // anonymous one replaces the latest one only after it instantiates.
    auto &CompVM = TC->CompVM;
    const auto &Comp =
        *std::get<std::unique_ptr<AST::Component::Component>>(Unit);
    if (!ModName.empty()) {
      return CompVM.registerComponent(ModName, Comp);
    }
    std::string CompName = "\xFF*"s + std::to_string(TC->ActiveCompCount++);
    EXPECTED_TRY(CompVM.registerComponent(CompName, Comp));
    if (!TC->ActiveCompName.empty()) {
      EXPECTED_TRY(CompVM.unregisterComponent(TC->ActiveCompName));
    }
    TC->ActiveCompName = std::move(CompName);
    return {};
  };
  S.onInvoke = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                  const std::string &Field,
                  const std::vector<ValVariant> &Params,
                  const std::vector<ValType> &ParamTypes) {
    return SpecTestVM::invoke(static_cast<TestContext *>(Ctx)->VM, ModName,
                              Field, Params, ParamTypes);
  };
  S.onCompInvoke = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                      const std::string &Field,
                      const std::vector<ComponentValVariant> &Params) {
    auto *TC = static_cast<TestContext *>(Ctx);
    return TC->CompVM.execute(TC->getCompName(ModName), Field, Params);
  };
  S.onCompFunction = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                        const std::string &Field)
      -> const Runtime::Instance::ComponentFunctionInstance * {
    auto *TC = static_cast<TestContext *>(Ctx);
    const auto *CompInst =
        TC->CompVM.getStoreManager().findInstance(TC->getCompName(ModName));
    return CompInst != nullptr ? CompInst->findExportedFunction(Field)
                               : nullptr;
  };
  S.onRegister = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                    const std::string &Alias) {
    return SpecTestVM::registerAlias(static_cast<TestContext *>(Ctx)->VM,
                                     ModName, Alias);
  };
  S.onGet = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
               const std::string &Field) {
    return SpecTestVM::get(static_cast<TestContext *>(Ctx)->VM, ModName, Field);
  };
}

} // namespace SpecTestVM
} // namespace WasmEdge
