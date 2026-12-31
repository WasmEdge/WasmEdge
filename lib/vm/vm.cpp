// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "vm/vm.h"

#include "ast/module.h"
#include "common/errcode.h"
#include "common/spdlog.h"
#include "common/types.h"
#include "executor/coredump.h"
#include "executor/launch.h"
#include "experimental/scope.hpp"
#include "host/wasi/wasimodule.h"
#include "plugin/plugin.h"
#include "llvm/compiler.h"
#include "llvm/jit.h"

#include "validator/validator.h"
#include <algorithm>
#include <iterator>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace VM {

namespace {

using CallResult = Expect<std::vector<std::pair<ValVariant, ValType>>>;

/// Payload of an async call. `Run` has the other inputs and makes the call.
template <typename RunT> struct CallPayload : Executor::LaunchPayload {
  CallPayload(RunT &&R, Executor::LaunchArgs &&A) noexcept
      : Run(std::move(R)), Args(std::move(A)) {}
  CallResult run(Executor::AsyncCall &Call) { return Run(Args, Call); }

  RunT Run;
  Executor::LaunchArgs Args;
};

/// Launch an async call of `Prod` in the executor `Ex`. `MakeRun` copies the
/// inputs into the function that the worker runs, which takes `Mutex`.
template <typename MakeRunT>
Async<CallResult>
launchCall(Executor::Producer &Prod, const Executor::Executor &Ex,
           const std::shared_mutex &Mutex, Span<const ValVariant> Params,
           Span<const ValType> ParamTypes, MakeRunT &&MakeRun) noexcept {
  using PayloadT = CallPayload<std::invoke_result_t<MakeRunT &>>;
  return Executor::launch<CallResult>(
      Prod,
      [&]() -> Expect<PayloadT> {
        auto Run = MakeRun();
        EXPECTED_TRY(auto Args,
                     Executor::LaunchArgs::make(&Ex, Params, ParamTypes));
        return PayloadT(std::move(Run), std::move(Args));
      },
      &Mutex);
}

/// Fail if the one-shot run `Call` was stopped. It is null for a synchronous
/// run.
Expect<void> checkStop(const Executor::AsyncCall *Call) noexcept {
  if (unlikely(Call != nullptr && Call->Stop.isStopped())) {
    spdlog::error(ErrCode::Value::Interrupted);
    return Unexpect(ErrCode::Value::Interrupted);
  }
  return {};
}

} // namespace

std::vector<Runtime::Instance::ModuleInstance *> VM::collectModuleInstances() {
  std::vector<Runtime::Instance::ModuleInstance *> Modules;
  auto Add = [&Modules](auto *Module) {
    if (Module != nullptr &&
        std::find(Modules.begin(), Modules.end(), Module) == Modules.end()) {
      Modules.push_back(Module);
    }
  };
  Add(ActiveModInst.get());
  for (auto &Record : Registrations) {
    Add(Record.Owned.get());
  }
  std::vector<HostRegistration> Hosts;
  for (const auto &Entry : BuiltInModInsts) {
    Hosts.push_back(Entry.first);
  }
  std::sort(Hosts.begin(), Hosts.end());
  for (auto Host : Hosts) {
    Add(BuiltInModInsts.at(Host).get());
  }
  for (auto &Module : PlugInModInsts) {
    Add(Module.get());
  }
  return Modules;
}

Expect<std::filesystem::path> VM::snapshot(const std::filesystem::path &Path) {
  const WriteLock Lock(Mutex);
  const auto Modules = collectModuleInstances();
  const std::vector<const Runtime::Instance::ModuleInstance *> Sources(
      Modules.begin(), Modules.end());
  Coredump::Request Req;
  Req.Modules = Sources;
  Req.Path = Path;
  return Coredump::generate(Req);
}

Expect<void> VM::restore(const std::filesystem::path &Path) {
  const WriteLock Lock(Mutex);
  const auto Modules = collectModuleInstances();
  return Coredump::restore({Modules, Path});
}

VM::VM(const Configure &Conf)
    : Conf(Conf), Stage(VMStage::Inited),
      LoaderEngine(Conf, &Executor::Executor::Intrinsics),
      ValidatorEngine(Conf), ExecutorEngine(Conf, &Stat),
      Store(std::make_unique<Runtime::StoreManager>()), StoreRef(*Store.get()) {
  unsafeInitVM();
}

VM::VM(const Configure &Conf, Runtime::StoreManager &S)
    : Conf(Conf), Stage(VMStage::Inited),
      LoaderEngine(Conf, &Executor::Executor::Intrinsics),
      ValidatorEngine(Conf), ExecutorEngine(Conf, &Stat), StoreRef(S) {
  unsafeInitVM();
}

void VM::unsafeInitVM() {
  // Load the built-in modules and the plug-ins.
  unsafeLoadBuiltInHosts(BuiltInModInsts);
  unsafeLoadPlugInHosts(PlugInModInsts);

  // Set up the lazy JIT engine if lazy JIT mode is enabled.
#ifdef WASMEDGE_USE_LLVM
  if (Conf.getRuntimeConfigure().getRunMode() == RunMode::LazyJIT) {
    spdlog::warn(
        "Lazy JIT is an alpha and experimental feature, which is not ready for production use."sv);
    LazyEngine = std::make_unique<LLVM::LazyJITEngine>(Conf);
    ExecutorEngine.registerLazyCompilationCallback(
        [this](const Runtime::Instance::FunctionInstance *FuncInst)
            -> Expect<void> { return LazyEngine->compileOnDemand(FuncInst); });
  }
#endif

  // Register all module instances.
  unsafeRegisterBuiltInHosts();
  unsafeRegisterPlugInHosts();
}

void VM::unsafeLoadBuiltInHosts(BuiltInModules &BuiltIn) const {
  // Load the built-in host modules from configuration.
  // TODO: This will be extended for versioned WASI in the future.
  if (Conf.hasHostRegistration(HostRegistration::Wasi)) {
    // The map has the room first, so it always takes the module.
    const auto Slot = BuiltIn.try_emplace(HostRegistration::Wasi).first;
    auto WasiMod = std::make_unique<Host::WasiModule>();
    if (const auto Err = WasiMod->getHostAddError()) {
      spdlog::error(*Err);
      spdlog::error("Host module {} lacks a host function."sv,
                    WasiMod->getModuleName());
      BuiltIn.erase(Slot);
    } else {
      Slot->second = std::move(WasiMod);
    }
  }
}

void VM::unsafeLoadPlugInHosts(ModuleList &PlugIn) const {
  // Load the modules of the installed plugins. The executor stands in for the
  // imports of uninstalled official plugins.
  const Plugin::LoadScope Load;
  for (const auto *Plugin : Plugin::Plugin::getPlugins()) {
    if (Conf.isForbiddenPlugins(Plugin->name())) {
      continue;
    }
    for (const auto &Module : Plugin->modules()) {
      // The list has the room first, so it always takes the module.
      PlugIn.emplace_back();
      PlugIn.back() = Module.create();
      if (!PlugIn.back()) {
        PlugIn.pop_back();
      }
    }
  }
}

template <typename FuncT>
Expect<void> VM::unsafeAddRegistration(std::string_view Name, FuncT &&Func) {
  // The record comes first, so nothing can fail after the store has the entry.
  Registrations.push_back({std::string(Name), 0, nullptr});
  cxx20::scope_exit Drop([this]() noexcept { Registrations.pop_back(); });
  EXPECTED_TRY(Func(Registrations.back()));
  Drop.release();
  // The name was free, so the entry of each older record of it is gone. Such a
  // record is only of use if it owns a module.
  const auto Newest = std::prev(Registrations.end());
  Registrations.erase(std::remove_if(Registrations.begin(), Newest,
                                     [&Newest](const Registration &Old) {
                                       return !Old.Owned &&
                                              Old.Name == Newest->Name;
                                     }),
                      Newest);
  return {};
}

void VM::unsafeRegisterBuiltInHosts() {
  // Register all created WASI host modules.
  for (auto &It : BuiltInModInsts) {
    unsafeRegisterInstance(It.second->getModuleName(), *It.second);
  }
}

void VM::unsafeRegisterPlugInHosts() {
  // Register all created module instances from plugins.
  for (auto &It : PlugInModInsts) {
    unsafeRegisterInstance(It->getModuleName(), *It);
  }
}

Expect<void> VM::unsafeRegisterModule(std::string_view Name,
                                      const std::filesystem::path &Path) {
  // Load module.
  EXPECTED_TRY(std::shared_ptr<AST::Module> Module,
               LoaderEngine.parseModule(Path));
  return unsafeRegisterModule(Name, std::move(Module));
}

Expect<void> VM::unsafeRegisterModule(std::string_view Name,
                                      Span<const Byte> Code) {
  // Load module.
  EXPECTED_TRY(std::shared_ptr<AST::Module> Module,
               LoaderEngine.parseModule(Code));
  return unsafeRegisterModule(Name, std::move(Module));
}

Expect<void> VM::unsafeRegisterModule(std::string_view Name,
                                      const AST::Module &Module) {
#ifdef WASMEDGE_USE_LLVM
  if (LazyEngine || Conf.getRuntimeConfigure().getRunMode() == RunMode::JIT) {
    // JIT hooks the compiled executable into the AST module, and lazy JIT
    // also shares its ownership, so register an owned copy instead of
    // mutating the caller's module.
    return unsafeRegisterModule(Name, std::make_shared<AST::Module>(Module));
  }
#endif
  unsafeRevertStageToValidated();
  // Validate module.
  EXPECTED_TRY(ValidatorEngine.validate(Module));
  // Instantiate and register module.
  return unsafeAddRegistration(Name, [&](Registration &Record) -> Expect<void> {
    EXPECTED_TRY(Record.Owned, ExecutorEngine.registerModule(StoreRef, Module,
                                                             Name, &Record.Id));
    return {};
  });
}

Expect<void> VM::unsafeRegisterModule(std::string_view Name,
                                      std::shared_ptr<AST::Module> Module) {
  unsafeRevertStageToValidated();
  // Validate module.
  EXPECTED_TRY(ValidatorEngine.validate(*Module));
  EXPECTED_TRY(unsafeLoadJITExecutable(Module));

  // Instantiate and register module.
  return unsafeAddRegistration(Name, [&](Registration &Record) -> Expect<void> {
    EXPECTED_TRY(Record.Owned, ExecutorEngine.registerModule(StoreRef, *Module,
                                                             Name, &Record.Id));
#ifdef WASMEDGE_USE_LLVM
    if (LazyEngine) {
      LazyEngine->registerInstance(*Record.Owned, std::move(Module));
    }
#endif
    return {};
  });
}

Expect<void>
VM::unsafeRegisterModule(std::string_view Name,
                         const Runtime::Instance::ModuleInstance &ModInst) {
  unsafeRevertStageToValidated();
  return unsafeRegisterInstance(Name, ModInst);
}

Expect<void>
VM::unsafeRegisterInstance(std::string_view Name,
                           const Runtime::Instance::ModuleInstance &ModInst) {
  return unsafeAddRegistration(Name, [&](Registration &Record) {
    return ExecutorEngine.registerModule(StoreRef, ModInst, Name, &Record.Id);
  });
}

Expect<void> VM::unsafeUnregisterModule(std::string_view Name) {
  const auto Newest =
      std::find_if(Registrations.rbegin(), Registrations.rend(),
                   [Name](const Registration &R) { return R.Name == Name; });
  if (Newest == Registrations.rend()) {
    return Unexpect(ErrCode::Value::WrongVMWorkflow);
  }
  Registration Record = std::move(*Newest);
  Registrations.erase(std::prev(Newest.base()));
  StoreRef.removeRegistration(Record.Name, Record.Id);
  if (auto *const ModInst = Record.Owned.release()) {
#ifdef WASMEDGE_USE_LLVM
    if (LazyEngine) {
      LazyEngine->unregisterInstance(*ModInst);
    }
#endif
    ModInst->terminate();
  }
  return {};
}

Expect<std::vector<std::pair<ValVariant, ValType>>>
VM::unsafeRunWasmFile(const std::filesystem::path &Path, std::string_view Func,
                      Span<const ValVariant> Params,
                      Span<const ValType> ParamTypes, Executor::AsyncCall *Call,
                      uint32_t MaxResults) {
  EXPECTED_TRY(checkStop(Call));
  // Load wasm unit.
  EXPECTED_TRY(auto Module, LoaderEngine.parseModule(Path));
  unsafeStoreModule(std::move(Module));
  return unsafeRunWasmFile(Mod, Func, Params, ParamTypes, Call, MaxResults);
}

Expect<std::vector<std::pair<ValVariant, ValType>>>
VM::unsafeRunWasmFile(Span<const Byte> Code, std::string_view Func,
                      Span<const ValVariant> Params,
                      Span<const ValType> ParamTypes, Executor::AsyncCall *Call,
                      uint32_t MaxResults) {
  EXPECTED_TRY(checkStop(Call));
  // Load wasm unit.
  EXPECTED_TRY(auto Module, LoaderEngine.parseModule(Code));
  unsafeStoreModule(std::move(Module));
  return unsafeRunWasmFile(Mod, Func, Params, ParamTypes, Call, MaxResults);
}

Expect<std::vector<std::pair<ValVariant, ValType>>>
VM::unsafeRunWasmFile(const AST::Module &Module, std::string_view Func,
                      Span<const ValVariant> Params,
                      Span<const ValType> ParamTypes, Executor::AsyncCall *Call,
                      uint32_t MaxResults) {
#ifdef WASMEDGE_USE_LLVM
  if (Conf.getRuntimeConfigure().getRunMode() == RunMode::JIT) {
    // JIT hooks the compiled executable into the AST module, so run an owned
    // copy instead of mutating the caller's module.
    return unsafeRunWasmFile(std::make_shared<AST::Module>(Module), Func,
                             Params, ParamTypes, Call, MaxResults);
  }
#endif
  EXPECTED_TRY(checkStop(Call));
  unsafeRevertStageToValidated();
  EXPECTED_TRY(ValidatorEngine.validate(Module));
  return unsafeInstantiateAndExecute(Module, Func, Params, ParamTypes, Call,
                                     MaxResults);
}

Expect<std::vector<std::pair<ValVariant, ValType>>>
VM::unsafeRunWasmFile(std::shared_ptr<AST::Module> Module,
                      std::string_view Func, Span<const ValVariant> Params,
                      Span<const ValType> ParamTypes, Executor::AsyncCall *Call,
                      uint32_t MaxResults) {
  EXPECTED_TRY(checkStop(Call));
  unsafeRevertStageToValidated();
  EXPECTED_TRY(ValidatorEngine.validate(*Module));
  if (Module == Mod) {
    Stage = VMStage::Validated;
  }
  if (Conf.getRuntimeConfigure().getRunMode() == RunMode::JIT) {
    EXPECTED_TRY(unsafeLoadJITExecutable(Module));
  }
  return unsafeInstantiateAndExecute(*Module, Func, Params, ParamTypes, Call,
                                     MaxResults);
}

Expect<std::vector<std::pair<ValVariant, ValType>>>
VM::unsafeInstantiateAndExecute(const AST::Module &Module,
                                std::string_view Func,
                                Span<const ValVariant> Params,
                                Span<const ValType> ParamTypes,
                                Executor::AsyncCall *Call,
                                uint32_t MaxResults) {
#ifdef WASMEDGE_USE_LLVM
  if (LazyEngine) {
    // This one-shot path takes no shared ownership of the module, so it is
    // not bound to the lazy JIT engine and executes in the interpreter.
    spdlog::debug("[lazy-jit]: runWasmFile executes in interpreter mode"sv);
  }
#endif
  EXPECTED_TRY(checkStop(Call));
  EXPECTED_TRY(auto NewModInst,
               ExecutorEngine.instantiateModule(
                   StoreRef, Module, Call != nullptr ? &Call->Stop : nullptr));
#ifdef WASMEDGE_USE_LLVM
  // Drop the lazy binding of the replaced instance only after the new
  // instantiation succeeds, so a failed run keeps the current instance bound.
  if (LazyEngine && ActiveModInst) {
    LazyEngine->unregisterInstance(*ActiveModInst);
  }
#endif
  unsafeReplaceActiveModule(std::move(NewModInst));
  if (&Module == Mod.get()) {
    Stage = VMStage::Instantiated;
  }

  // Get module instance.
  if (ActiveModInst) {
    // Execute function and return values using the module instance.
    return unsafeExecute(ActiveModInst.get(), Func, Params, ParamTypes, Call,
                         MaxResults);
  }
  spdlog::error(ErrCode::Value::WrongInstanceAddress);
  spdlog::error(ErrInfo::InfoExecuting(""sv, Func));
  return Unexpect(ErrCode::Value::WrongInstanceAddress);
}

Async<CallResult> VM::asyncRunWasmFile(const std::filesystem::path &Path,
                                       std::string_view Func,
                                       Span<const ValVariant> Params,
                                       Span<const ValType> ParamTypes) {
  return launchCall(Prod, ExecutorEngine, Mutex, Params, ParamTypes, [&]() {
    return [this, OwnPath = Path, OwnFunc = std::string(Func)](
               const Executor::LaunchArgs &Args, Executor::AsyncCall &Call) {
      const WriteLock Lock(Mutex);
      return unsafeRunWasmFile(OwnPath, OwnFunc, Args.Params, Args.ParamTypes,
                               &Call);
    };
  });
}

Async<CallResult> VM::asyncRunWasmFile(Span<const Byte> Code,
                                       std::string_view Func,
                                       Span<const ValVariant> Params,
                                       Span<const ValType> ParamTypes) {
  return launchCall(Prod, ExecutorEngine, Mutex, Params, ParamTypes, [&]() {
    return [this, OwnCode = std::vector<Byte>(Code.begin(), Code.end()),
            OwnFunc = std::string(Func)](const Executor::LaunchArgs &Args,
                                         Executor::AsyncCall &Call) {
      const WriteLock Lock(Mutex);
      return unsafeRunWasmFile(Span<const Byte>(OwnCode), OwnFunc, Args.Params,
                               Args.ParamTypes, &Call);
    };
  });
}

Async<CallResult> VM::asyncRunWasmFile(const AST::Module &Module,
                                       std::string_view Func,
                                       Span<const ValVariant> Params,
                                       Span<const ValType> ParamTypes) {
  return launchCall(Prod, ExecutorEngine, Mutex, Params, ParamTypes, [&]() {
    return [this, OwnModule = std::make_unique<AST::Module>(Module),
            OwnFunc = std::string(Func)](const Executor::LaunchArgs &Args,
                                         Executor::AsyncCall &Call) {
      const WriteLock Lock(Mutex);
      return unsafeRunWasmFile(*OwnModule, OwnFunc, Args.Params,
                               Args.ParamTypes, &Call);
    };
  });
}

Expect<void> VM::unsafeLoadWasm(const std::filesystem::path &Path) {
  // If loading does not succeed, the previous status will be preserved.
  EXPECTED_TRY(auto Module, LoaderEngine.parseModule(Path));
  unsafeStoreModule(std::move(Module));
  return {};
}

Expect<void> VM::unsafeLoadWasm(Span<const Byte> Code) {
  // If loading does not succeed, the previous status will be preserved.
  EXPECTED_TRY(auto Module, LoaderEngine.parseModule(Code));
  unsafeStoreModule(std::move(Module));
  return {};
}

Expect<void> VM::unsafeLoadWasm(const AST::Module &Module) {
  unsafeStoreModule(std::make_shared<AST::Module>(Module));
  return {};
}

Expect<void> VM::unsafeLoadWasm(std::unique_ptr<AST::Module> Module) {
  if (!Module) {
    spdlog::error(ErrCode::Value::WrongVMWorkflow);
    return Unexpect(ErrCode::Value::WrongVMWorkflow);
  }
  unsafeStoreModule(std::move(Module));
  return {};
}

Expect<void> VM::unsafeValidate() {
  if (Stage < VMStage::Loaded) {
    // Do not validate when the module is not loaded.
    spdlog::error(ErrCode::Value::WrongVMWorkflow);
    return Unexpect(ErrCode::Value::WrongVMWorkflow);
  }

  if (!Mod) {
    spdlog::error(ErrCode::Value::WrongVMWorkflow);
    return Unexpect(ErrCode::Value::WrongVMWorkflow);
  }
  EXPECTED_TRY(ValidatorEngine.validate(*Mod.get()));
  Stage = VMStage::Validated;
  return {};
}

Expect<void>
VM::unsafeLoadJITExecutable(const std::shared_ptr<AST::Module> &Module) {
  if ((Conf.getRuntimeConfigure().getRunMode() != RunMode::JIT &&
       Conf.getRuntimeConfigure().getRunMode() != RunMode::LazyJIT) ||
      Module->getSymbol()) {
    return {};
  }
#ifdef WASMEDGE_USE_LLVM
  if (LazyEngine) {
    EXPECTED_TRY(auto Exec, LazyEngine->prepare(Module));
    EXPECTED_TRY(LoaderEngine.loadExecutable(*Module, std::move(Exec)));
    return {};
  }
  LLVM::Compiler Compiler(Conf);
  Compiler.checkConfigure()
      .map_error([](uint32_t Err) {
        if (Err != ErrCode::Value::Success) {
          spdlog::error("Compiler Configure failed. Error code: {}, use "
                        "interpreter mode instead."sv,
                        Err);
        }
        return ErrCode::Value::Success;
      })
      .and_then([&]() {
        return Compiler.compile(*Module, LLVM::Compiler::Consumer::JIT);
      })
      .map_error([](uint32_t Err) {
        if (Err != ErrCode::Value::Success) {
          spdlog::error("Compilation failed. Error code: {}, use "
                        "interpreter mode instead."sv,
                        Err);
        }
        return ErrCode::Value::Success;
      })
      .and_then([&](auto LLModule) {
        LLVM::JIT JIT(Conf);
        return JIT.load(std::move(LLModule));
      })
      .map_error([](uint32_t Err) {
        if (Err != ErrCode::Value::Success) {
          spdlog::warn(
              "JIT failed. Error code: {}, use interpreter mode instead."sv,
              Err);
        }
        return ErrCode::Value::Success;
      })
      .and_then([&](auto Exec) {
        return LoaderEngine.loadExecutable(*Module, std::move(Exec));
      })
      .map_error([](uint32_t Err) {
        if (Err != ErrCode::Value::Success) {
          spdlog::warn("Loader failed. Error code: {}, use interpreter "
                       "mode instead."sv,
                       Err);
        }
        return ErrCode::Value::Success;
      });
  return {};
#else
  spdlog::warn("JIT was requested but WasmEdge was built without LLVM, "
               "falling back to interpreter."sv);
  return {};
#endif
}

void VM::unsafeReplaceActiveModule(
    std::unique_ptr<Runtime::Instance::ModuleInstance> NewModInst) noexcept {
  auto *const OldModInst = ActiveModInst.release();
  ActiveModInst = std::move(NewModInst);
  if (OldModInst) {
    OldModInst->terminate();
  }
}

Expect<void> VM::unsafeInstantiate() {
  if (Stage < VMStage::Validated) {
    // Do not instantiate when the module is not validated.
    spdlog::error(ErrCode::Value::WrongVMWorkflow);
    return Unexpect(ErrCode::Value::WrongVMWorkflow);
  }
  if (Mod) {
    EXPECTED_TRY(unsafeLoadJITExecutable(Mod));
    EXPECTED_TRY(auto NewModInst,
                 ExecutorEngine.instantiateModule(StoreRef, *Mod));

#ifdef WASMEDGE_USE_LLVM
    if (LazyEngine) {
      // Rebind the lazy JIT state only after instantiation succeeds, so a
      // failed re-instantiation keeps the current instance bound.
      if (ActiveModInst) {
        LazyEngine->unregisterInstance(*ActiveModInst);
      }
      LazyEngine->registerInstance(*NewModInst, Mod);
    }
#endif
    unsafeReplaceActiveModule(std::move(NewModInst));

    Stage = VMStage::Instantiated;
    return {};
  }
  spdlog::error(ErrCode::Value::WrongVMWorkflow);
  return Unexpect(ErrCode::Value::WrongVMWorkflow);
}

Expect<std::vector<std::pair<ValVariant, ValType>>>
VM::unsafeExecute(std::string_view Func, Span<const ValVariant> Params,
                  Span<const ValType> ParamTypes, Executor::AsyncCall *Call,
                  uint32_t MaxResults) {
  if (unlikely(!ActiveModInst)) {
    spdlog::error(ErrCode::Value::WrongInstanceAddress);
    spdlog::error(ErrInfo::InfoExecuting("When invoking"sv, Func));
    return Unexpect(ErrCode::Value::WrongInstanceAddress);
  }
  // Execute function and return values using the module instance.
  return unsafeExecute(ActiveModInst.get(), Func, Params, ParamTypes, Call,
                       MaxResults);
}

Expect<std::vector<std::pair<ValVariant, ValType>>>
VM::unsafeExecute(std::string_view ModName, std::string_view Func,
                  Span<const ValVariant> Params, Span<const ValType> ParamTypes,
                  Executor::AsyncCall *Call, uint32_t MaxResults) {
  // Find the module instance by name. The pin keeps it until the end of the
  // call, also if another VM releases it.
  using Runtime::Instance::ModuleInstance;
  const auto Found = StoreRef.withModuleLocked(
      ModName,
      [](const ModuleInstance *ModInst) -> Expect<const ModuleInstance *> {
        if (likely(ModInst != nullptr)) {
          EXPECTED_TRY(ModInst->addAsyncPin());
        }
        return ModInst;
      });
  if (unlikely(!Found)) {
    spdlog::error(Found.error());
    spdlog::error(ErrInfo::InfoExecuting(ModName, Func));
    return Unexpect(Found);
  }
  const auto *const FindModInst = *Found;
  if (unlikely(!FindModInst)) {
    spdlog::error(ErrCode::Value::WrongInstanceAddress);
    spdlog::error(ErrInfo::InfoExecuting(ModName, Func));
    return Unexpect(ErrCode::Value::WrongInstanceAddress);
  }
  const cxx20::scope_exit Unpin(
      [FindModInst]() noexcept { FindModInst->releaseAsyncPin(); });
  // Execute function and return values using the module instance.
  return unsafeExecute(FindModInst, Func, Params, ParamTypes, Call, MaxResults);
}

Expect<std::vector<std::pair<ValVariant, ValType>>>
VM::unsafeExecute(const Runtime::Instance::ModuleInstance *ModInst,
                  std::string_view Func, Span<const ValVariant> Params,
                  Span<const ValType> ParamTypes, Executor::AsyncCall *Call,
                  uint32_t MaxResults) {
  // Find exported function by name.
  Runtime::Instance::FunctionInstance *FuncInst =
      ModInst->findFuncExports(Func);

#ifdef WASMEDGE_USE_LLVM
  // Lazy JIT: compile the function on-demand if needed.
  if (LazyEngine) {
    std::optional<GC::NativeScope> Native;
    GC::enterNative(Native);
    EXPECTED_TRY(LazyEngine->compileOnDemand(FuncInst));
  }
#endif

  if (Call != nullptr && FuncInst != nullptr) {
    EXPECTED_TRY(Call->reserveResults(&ExecutorEngine,
                                      FuncInst->getFuncType().getReturnTypes())
                     .map_error([](auto E) {
                       spdlog::error(E);
                       return E;
                     }));
  }

  // Execute function.
  return ExecutorEngine
      .invoke(FuncInst, Params, ParamTypes, Call, nullptr, MaxResults)
      .map_error([&ModInst, &Func](auto E) {
        if (E != ErrCode::Value::Terminated) {
          spdlog::error(ErrInfo::InfoExecuting(ModInst->getModuleName(), Func));
        }
        return E;
      });
}

Async<CallResult> VM::asyncExecute(std::string_view Func,
                                   Span<const ValVariant> Params,
                                   Span<const ValType> ParamTypes) {
  return launchCall(Prod, ExecutorEngine, Mutex, Params, ParamTypes, [&]() {
    return [this, OwnFunc = std::string(Func)](const Executor::LaunchArgs &Args,
                                               Executor::AsyncCall &Call) {
      const ReadLock Lock(Mutex);
      return unsafeExecute(OwnFunc, Args.Params, Args.ParamTypes, &Call);
    };
  });
}

Async<CallResult> VM::asyncExecute(std::string_view ModName,
                                   std::string_view Func,
                                   Span<const ValVariant> Params,
                                   Span<const ValType> ParamTypes) {
  return launchCall(Prod, ExecutorEngine, Mutex, Params, ParamTypes, [&]() {
    return [this, OwnName = std::string(ModName), OwnFunc = std::string(Func)](
               const Executor::LaunchArgs &Args, Executor::AsyncCall &Call) {
      const ReadLock Lock(Mutex);
      return unsafeExecute(OwnName, OwnFunc, Args.Params, Args.ParamTypes,
                           &Call);
    };
  });
}

void VM::cleanup() {
  // Its end is the last step, also after an exception. The finalizers of the
  // modules can use the VM.
  RetiredModules Retired;
  const auto Gate = Prod.beginCleanup();
  if (unlikely(!Gate)) {
    return;
  }
  const WriteLock Lock(Mutex);
  unsafeCleanup(Retired);
}

void VM::unsafeCleanup(RetiredModules &Retired) {
  unsafeLoadBuiltInHosts(Retired.BuiltIn);
  unsafeLoadPlugInHosts(Retired.PlugIn);

  // No step up to the registrations can fail.
  std::swap(ActiveModInst, Retired.Active);
  std::swap(Registrations, Retired.Registered);
  std::swap(BuiltInModInsts, Retired.BuiltIn);
  std::swap(PlugInModInsts, Retired.PlugIn);
  Mod.reset();
  Stage = VMStage::Inited;
  if (Store) {
    StoreRef.reset();
  } else {
    for (const auto &Record : Retired.Registered) {
      StoreRef.removeRegistration(Record.Name, Record.Id);
    }
  }
  Stat.clear();
  LoaderEngine.reset();
#ifdef WASMEDGE_USE_LLVM
  if (LazyEngine) {
    LazyEngine->clear();
  }
#endif

  unsafeRegisterBuiltInHosts();
  unsafeRegisterPlugInHosts();
}

std::vector<std::pair<std::string, const AST::FunctionType &>>
VM::unsafeGetFunctionList() const {
  std::vector<std::pair<std::string, const AST::FunctionType &>> Map;
  if (ActiveModInst) {
    ActiveModInst->getFuncExports([&](const auto &FuncExports) {
      Map.reserve(FuncExports.size());
      for (auto &&Func : FuncExports) {
        const auto &FuncType = (Func.second)->getFuncType();
        Map.emplace_back(Func.first, FuncType);
      }
    });
  }
  return Map;
}

Runtime::Instance::ModuleInstance *
VM::unsafeGetImportModule(const HostRegistration Type) const {
  if (auto Iter = BuiltInModInsts.find(Type); Iter != BuiltInModInsts.cend()) {
    return Iter->second.get();
  }
  return nullptr;
}

const Runtime::Instance::ModuleInstance *VM::unsafeGetActiveModule() const {
  if (ActiveModInst) {
    return ActiveModInst.get();
  }
  return nullptr;
};

} // namespace VM
} // namespace WasmEdge
