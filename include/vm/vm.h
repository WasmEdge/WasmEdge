// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/vm/vm.h - VM execution flow class definition -------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file defines the VM class.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/async.h"
#include "common/configure.h"
#include "common/errcode.h"
#include "common/filesystem.h"
#include "common/types.h"

#include "executor/executor.h"
#include "gc/controller.h"
#include "loader/loader.h"
#include "validator/validator.h"

#include "runtime/instance/module.h"
#include "runtime/storemgr.h"

#ifdef WASMEDGE_USE_LLVM
#include "llvm/lazyjit.h"
#endif

#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace WasmEdge {
namespace VM {

/// VM execution flow class
class VM {
public:
  VM() = delete;
  VM(const Configure &Conf);
  VM(const Configure &Conf, Runtime::StoreManager &S);
  /// Stops the calls of the VM and waits for the end of each async call. So it
  /// also waits for a host function of such a call, and for a call that the
  /// host function made in another VM or executor, until a stop of that one.
  /// Each later launch fails with Interrupted. Then it ends the modules of the
  /// VM.
  ///
  /// The process aborts if the calling thread runs the finalizer of a module,
  /// or a host function that this VM runs, also through another VM. The end of
  /// a VM with async calls in a host function that another VM runs is not
  /// supported, and a debug build asserts.
  ///
  /// So a host function that this VM runs must not call `exit` if the exit
  /// destroys the VM, for example a VM with static storage duration. It can
  /// return an error instead, or call `_exit`.
  ~VM() {
    Prod.beginTeardown();
    if (ActiveModInst) {
      auto *RawMod = ActiveModInst.release();
      if (RawMod) {
        RawMod->terminate();
      }
    }
    cleanupModInstContainer(Registrations);
    cleanupModInstContainer(BuiltInModInsts);
    cleanupModInstContainer(PlugInModInsts);
  }

  /// ======= Functions can be called before the instantiated stage. =======
  /// Register wasm modules and host modules.

  Expect<void> registerModule(std::string_view Name,
                              const std::filesystem::path &Path) {
    GC::Controller::startWorkersAtEntry();
    const WriteLock Lock(Mutex);
    return unsafeRegisterModule(Name, Path);
  }

  Expect<void> registerModule(std::string_view Name, Span<const Byte> Code) {
    GC::Controller::startWorkersAtEntry();
    const WriteLock Lock(Mutex);
    return unsafeRegisterModule(Name, Code);
  }

  Expect<void> registerModule(std::string_view Name,
                              const AST::Module &Module) {
    GC::Controller::startWorkersAtEntry();
    const WriteLock Lock(Mutex);
    return unsafeRegisterModule(Name, Module);
  }
  Expect<void>
  registerModule(const Runtime::Instance::ModuleInstance &ModInst) {
    return registerModule(ModInst.getModuleName(), ModInst);
  }
  Expect<void>
  registerModule(std::string_view Name,
                 const Runtime::Instance::ModuleInstance &ModInst) {
    const WriteLock Lock(Mutex);
    return unsafeRegisterModule(Name, ModInst);
  }

  /// Remove the newest registration that this VM made under `Name`, and end the
  /// module if a `registerModule` of this VM instantiated it. An entry of the
  /// store that another party made under the name stays. Fails with
  /// WrongVMWorkflow if the VM has no registration of the name.
  ///
  /// If another party removed the entry of a module that this VM instantiated,
  /// and the VM registered the name again, then a later call for the name can
  /// succeed again.
  ///
  /// The module stays in memory while another module imports from it or a call
  /// by name runs it. A built-in or plug-in module loses only its name. It
  /// lives until the cleanup or the end of the VM. A module of the embedder is
  /// not read, so it can be gone already.
  Expect<void> unregisterModule(std::string_view Name) {
    const WriteLock Lock(Mutex);
    return unsafeUnregisterModule(Name);
  }

  /// Rapidly load, validate, instantiate, and run wasm function.
  /// A path or bytecode is stored in the VM, so the stage follows the stored
  /// unit: loaded once stored, validated once it passes validation, and
  /// instantiated once the new instance is active, even if the function call
  /// then fails. A caller-owned AST module is not stored, so the stage keeps
  /// describing the previously loaded unit and never advances.
  /// An active module instance stays callable until a new instance replaces
  /// it, so it survives a failed load, validation, or instantiation.
  /// For `MaxResults` and the references in the results, see
  /// `Executor::invoke`.
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  runWasmFile(const std::filesystem::path &Path, std::string_view Func,
              Span<const ValVariant> Params = {},
              Span<const ValType> ParamTypes = {},
              uint32_t MaxResults = UINT32_MAX) {
    GC::Controller::startWorkersAtEntry();
    const WriteLock Lock(Mutex);
    return unsafeRunWasmFile(Path, Func, Params, ParamTypes, nullptr,
                             MaxResults);
  }
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  runWasmFile(Span<const Byte> Code, std::string_view Func,
              Span<const ValVariant> Params = {},
              Span<const ValType> ParamTypes = {},
              uint32_t MaxResults = UINT32_MAX) {
    GC::Controller::startWorkersAtEntry();
    const WriteLock Lock(Mutex);
    return unsafeRunWasmFile(Code, Func, Params, ParamTypes, nullptr,
                             MaxResults);
  }
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  runWasmFile(const AST::Module &Module, std::string_view Func,
              Span<const ValVariant> Params = {},
              Span<const ValType> ParamTypes = {},
              uint32_t MaxResults = UINT32_MAX) {
    GC::Controller::startWorkersAtEntry();
    const WriteLock Lock(Mutex);
    return unsafeRunWasmFile(Module, Func, Params, ParamTypes, nullptr,
                             MaxResults);
  }

  /// Same on a thread of its own. The launch copies the path, the bytecode, the
  /// module, and the arguments, so the caller can free them when it returns. A
  /// launch that fails gives a ready handle with the error. A cancel of the
  /// handle stops only this run. A stop comes into effect also between the
  /// phases of the run.
  ///
  /// A launch waits for the end of a cleanup in progress. The handle has the
  /// error WrongVMWorkflow instead if the calling thread runs the finalizer of
  /// a module, or a host function that a VM runs. See `Async` for the waits
  /// that are not supported.
  Async<Expect<std::vector<std::pair<ValVariant, ValType>>>>
  asyncRunWasmFile(const std::filesystem::path &Path, std::string_view Func,
                   Span<const ValVariant> Params = {},
                   Span<const ValType> ParamTypes = {});
  Async<Expect<std::vector<std::pair<ValVariant, ValType>>>>
  asyncRunWasmFile(Span<const Byte> Code, std::string_view Func,
                   Span<const ValVariant> Params = {},
                   Span<const ValType> ParamTypes = {});
  Async<Expect<std::vector<std::pair<ValVariant, ValType>>>>
  asyncRunWasmFile(const AST::Module &Module, std::string_view Func,
                   Span<const ValVariant> Params = {},
                   Span<const ValType> ParamTypes = {});

  /// Let runtimeTool check which arguments should be prepared.
  bool holdsModule() const {
    const ReadLock Lock(Mutex);
    return static_cast<bool>(ActiveModInst);
  }

  /// Load given wasm file, wasm bytecode, or wasm module.
  Expect<void> loadWasm(const std::filesystem::path &Path) {
    const WriteLock Lock(Mutex);
    return unsafeLoadWasm(Path);
  }
  Expect<void> loadWasm(Span<const Byte> Code) {
    const WriteLock Lock(Mutex);
    return unsafeLoadWasm(Code);
  }
  Expect<void> loadWasm(const AST::Module &Module) {
    const WriteLock Lock(Mutex);
    return unsafeLoadWasm(Module);
  }
  Expect<void> loadWasm(std::unique_ptr<AST::Module> Module) {
    std::unique_lock Lock(Mutex);
    return unsafeLoadWasm(std::move(Module));
  }

  /// ======= Functions can be called after the loaded stage. =======
  /// Validate loaded wasm module.
  Expect<void> validate() {
    const WriteLock Lock(Mutex);
    return unsafeValidate();
  }

  /// ======= Functions can be called after the validated stage. =======
  /// Instantiate validated wasm module.
  Expect<void> instantiate() {
    GC::Controller::startWorkersAtEntry();
    const WriteLock Lock(Mutex);
    return unsafeInstantiate();
  }

  /// ======= Functions can be called after the instantiated stage. =======
  /// Execute wasm with given input. For `MaxResults` and the references in the
  /// results, see `Executor::invoke`.
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  execute(std::string_view Func, Span<const ValVariant> Params = {},
          Span<const ValType> ParamTypes = {},
          uint32_t MaxResults = UINT32_MAX) {
    GC::Controller::startWorkersAtEntry();
    const ReadLock Lock(Mutex);
    return unsafeExecute(Func, Params, ParamTypes, nullptr, MaxResults);
  }

  /// Execute a function of a registered module with the given input.
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  execute(std::string_view ModName, std::string_view Func,
          Span<const ValVariant> Params = {},
          Span<const ValType> ParamTypes = {},
          uint32_t MaxResults = UINT32_MAX) {
    GC::Controller::startWorkersAtEntry();
    const ReadLock Lock(Mutex);
    return unsafeExecute(ModName, Func, Params, ParamTypes, nullptr,
                         MaxResults);
  }

  /// Asynchronously execute Wasm with the given input. The worker finds the
  /// function, so it uses the module that is active when it starts the call. A
  /// launch that fails gives a ready handle with the error. A cancel of the
  /// handle stops only this call, and not a call that a host function in it
  /// makes, also on this VM. `stop` reaches a nested call on this VM. For a
  /// launch during a cleanup, see `asyncRunWasmFile`.
  Async<Expect<std::vector<std::pair<ValVariant, ValType>>>>
  asyncExecute(std::string_view Func, Span<const ValVariant> Params = {},
               Span<const ValType> ParamTypes = {});

  /// Asynchronously execute a function of a registered module with the given
  /// input.
  Async<Expect<std::vector<std::pair<ValVariant, ValType>>>>
  asyncExecute(std::string_view ModName, std::string_view Func,
               Span<const ValVariant> Params = {},
               Span<const ValType> ParamTypes = {});

  /// Stop each call that started before this one, and no later one. For nested
  /// calls and for compiled code, see `Executor::stop`.
  void stop() noexcept { Prod.raiseStop(); }

  /// Snapshot VM-owned core modules at an invocation boundary. An empty path
  /// selects the default coredump filename. Externally registered modules are
  /// included only through state imported by a VM-owned module. Before the
  /// call, the caller stops each thread that runs or changes these modules or
  /// something that they import. Another thread can still grow a table that
  /// they share, or write its entries, and the snapshot then has the old or the
  /// new ones. No such thread waits for the file write.
  Expect<std::filesystem::path>
  snapshot(const std::filesystem::path &Path = {});
  /// Restore the same ordered VM-owned module set. Restoring dropped segments
  /// to live segments is unsupported. Before the call, the caller stops each
  /// thread that runs or changes these modules or something that they import.
  /// After it, an earlier pointer into a memory or a table is not valid.
  Expect<void> restore(const std::filesystem::path &Path);

  /// ======= Functions which are stageless. =======
  /// Clean up VM status. Waits for the end of each async call and does not stop
  /// them. A launch on another thread waits meanwhile. Then it ends the modules
  /// of the VM, whose finalizers can use the VM. In a store that the VM does
  /// not own, it removes only the registrations that this VM made.
  ///
  /// Not supported in the finalizer of a module, in a host function that this
  /// VM runs, also through another VM, and in a host function that another VM
  /// runs. There it logs an error and changes nothing. A debug build asserts.
  void cleanup();

  /// Get list of callable functions and corresponding function types.
  std::vector<std::pair<std::string, const AST::FunctionType &>>
  getFunctionList() const {
    const ReadLock Lock(Mutex);
    return unsafeGetFunctionList();
  }

  /// Get pre-registered module instance by configuration.
  Runtime::Instance::ModuleInstance *
  getImportModule(const HostRegistration Type) const {
    const ReadLock Lock(Mutex);
    return unsafeGetImportModule(Type);
  }

  /// Get current instantiated module instance.
  const Runtime::Instance::ModuleInstance *getActiveModule() const {
    const ReadLock Lock(Mutex);
    return unsafeGetActiveModule();
  }

  /// Getter for the store set in the VM.
  Runtime::StoreManager &getStoreManager() noexcept { return StoreRef; }

  const Runtime::StoreManager &getStoreManager() const noexcept {
    return StoreRef;
  }

  /// Getter for the loader in the VM.
  Loader::Loader &getLoader() noexcept { return LoaderEngine; }

  /// Getter for the validator in the VM.
  Validator::Validator &getValidator() noexcept { return ValidatorEngine; }

  /// Getter for the executor in the VM.
  Executor::Executor &getExecutor() noexcept { return ExecutorEngine; }

  // The VM and its executor have the same retained references. The calls below
  // take no lock of the VM, and the reset by `cleanup` releases nothing. See
  // the functions of `Executor` for the rules.

  /// Release one retention of the reference `Ref`. Returns whether there was
  /// one.
  bool releaseRef(const RefVariant &Ref) noexcept {
    return ExecutorEngine.releaseRef(Ref);
  }
  /// Release each reference, and return the number of the released retentions.
  uint32_t releaseRefs(Span<const RefVariant> Refs) noexcept {
    return ExecutorEngine.releaseRefs(Refs);
  }
  /// Release all retained references.
  void releaseAllRefs() noexcept { ExecutorEngine.releaseAllRefs(); }

  /// Getter for statistics.
  Statistics::Statistics &getStatistics() noexcept { return Stat; }

#ifdef WASMEDGE_USE_LLVM
  /// Getter for the number of lazily compiled functions.
  uint32_t getLazyCompiledFuncCount() const noexcept {
    return LazyEngine ? LazyEngine->compiledFunctionCount() : 0;
  }
#endif

private:
  /// Locks of `Mutex`, which a thread can hold while host code runs.
  using WriteLock = GC::LongLock<std::unique_lock<std::shared_mutex>>;
  using ReadLock = GC::LongLock<std::shared_lock<std::shared_mutex>>;

  using BuiltInModules =
      std::unordered_map<HostRegistration,
                         std::unique_ptr<Runtime::Instance::ModuleInstance>>;
  using ModuleList =
      std::vector<std::unique_ptr<Runtime::Instance::ModuleInstance>>;

  /// Record of a registration that the VM made. The store can have lost the
  /// entry since then, or have another one under the name.
  struct Registration {
    std::string Name;
    Runtime::RegistrationId Id = 0;
    /// Null for a module of the embedder and for a host module of the VM.
    std::unique_ptr<Runtime::Instance::ModuleInstance> Owned;
  };

  /// Modules that a cleanup took out of the VM, or did not put into it. The end
  /// of the object terminates them, so the caller holds no lock of the VM then.
  struct RetiredModules {
    RetiredModules() = default;
    RetiredModules(const RetiredModules &) = delete;
    RetiredModules &operator=(const RetiredModules &) = delete;
    ~RetiredModules() noexcept {
      if (Active) {
        Active.release()->terminate();
      }
      cleanupModInstContainer(Registered);
      cleanupModInstContainer(BuiltIn);
      cleanupModInstContainer(PlugIn);
    }

    std::unique_ptr<Runtime::Instance::ModuleInstance> Active;
    std::vector<Registration> Registered;
    BuiltInModules BuiltIn;
    ModuleList PlugIn;
  };

  std::vector<Runtime::Instance::ModuleInstance *> collectModuleInstances();

  /// Release and terminate all module instances in a sequence or map
  /// container, then clear the container.
  template <typename ContainerT>
  static void cleanupModInstContainer(ContainerT &Container) {
    for (auto &Item : Container) {
      Runtime::Instance::ModuleInstance *ModInst;
      if constexpr (std::is_same_v<
                        typename ContainerT::value_type,
                        std::unique_ptr<Runtime::Instance::ModuleInstance>>) {
        ModInst = Item.release();
      } else if constexpr (std::is_same_v<typename ContainerT::value_type,
                                          Registration>) {
        ModInst = Item.Owned.release();
      } else {
        ModInst = Item.second.release();
      }
      if (ModInst) {
        ModInst->terminate();
      }
    }
    Container.clear();
  }

  Expect<void> unsafeRegisterModule(std::string_view Name,
                                    const std::filesystem::path &Path);
  Expect<void> unsafeRegisterModule(std::string_view Name,
                                    Span<const Byte> Code);
  Expect<void> unsafeRegisterModule(std::string_view Name,
                                    const AST::Module &Module);
  Expect<void> unsafeRegisterModule(std::string_view Name,
                                    std::shared_ptr<AST::Module> Module);
  Expect<void>
  unsafeRegisterModule(std::string_view Name,
                       const Runtime::Instance::ModuleInstance &ModInst);

  /// Register a module instance that the VM does not own in the store.
  Expect<void>
  unsafeRegisterInstance(std::string_view Name,
                         const Runtime::Instance::ModuleInstance &ModInst);

  /// Add a record for `Name`, and call `Func` with it to make the
  /// registration. A failure of `Func`, also an exception, leaves no new
  /// record.
  template <typename FuncT>
  Expect<void> unsafeAddRegistration(std::string_view Name, FuncT &&Func);

  Expect<void> unsafeUnregisterModule(std::string_view Name);

  /// `Call` is the async call that runs the function, or null. For
  /// `MaxResults`, see `Executor::invoke`.
  Expect<std::vector<std::pair<ValVariant, ValType>>> unsafeRunWasmFile(
      const std::filesystem::path &Path, std::string_view Func,
      Span<const ValVariant> Params = {}, Span<const ValType> ParamTypes = {},
      Executor::AsyncCall *Call = nullptr, uint32_t MaxResults = UINT32_MAX);
  Expect<std::vector<std::pair<ValVariant, ValType>>> unsafeRunWasmFile(
      Span<const Byte> Code, std::string_view Func,
      Span<const ValVariant> Params = {}, Span<const ValType> ParamTypes = {},
      Executor::AsyncCall *Call = nullptr, uint32_t MaxResults = UINT32_MAX);
  Expect<std::vector<std::pair<ValVariant, ValType>>> unsafeRunWasmFile(
      const AST::Module &Module, std::string_view Func,
      Span<const ValVariant> Params = {}, Span<const ValType> ParamTypes = {},
      Executor::AsyncCall *Call = nullptr, uint32_t MaxResults = UINT32_MAX);
  Expect<std::vector<std::pair<ValVariant, ValType>>> unsafeRunWasmFile(
      std::shared_ptr<AST::Module> Module, std::string_view Func,
      Span<const ValVariant> Params = {}, Span<const ValType> ParamTypes = {},
      Executor::AsyncCall *Call = nullptr, uint32_t MaxResults = UINT32_MAX);

  /// Instantiate the validated module as the active one and execute.
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  unsafeInstantiateAndExecute(const AST::Module &Module, std::string_view Func,
                              Span<const ValVariant> Params,
                              Span<const ValType> ParamTypes,
                              Executor::AsyncCall *Call, uint32_t MaxResults);

  Expect<void> unsafeLoadWasm(const std::filesystem::path &Path);
  Expect<void> unsafeLoadWasm(Span<const Byte> Code);
  Expect<void> unsafeLoadWasm(const AST::Module &Module);
  Expect<void> unsafeLoadWasm(std::unique_ptr<AST::Module> Module);

  Expect<void> unsafeValidate();

  Expect<void> unsafeInstantiate();

  /// Make `NewModInst` the active module. The old one goes when no importer and
  /// no async call holds it.
  void unsafeReplaceActiveModule(
      std::unique_ptr<Runtime::Instance::ModuleInstance> NewModInst) noexcept;

  /// In JIT or lazy JIT mode, compile and attach an executable to the module
  /// if it does not carry one yet. Eager JIT compilation failures fall back
  /// to the interpreter; without LLVM support this only logs a warning.
  Expect<void>
  unsafeLoadJITExecutable(const std::shared_ptr<AST::Module> &Module);

  Expect<std::vector<std::pair<ValVariant, ValType>>>
  unsafeExecute(std::string_view Func, Span<const ValVariant> Params = {},
                Span<const ValType> ParamTypes = {},
                Executor::AsyncCall *Call = nullptr,
                uint32_t MaxResults = UINT32_MAX);
  Expect<std::vector<std::pair<ValVariant, ValType>>> unsafeExecute(
      std::string_view Mod, std::string_view Func,
      Span<const ValVariant> Params = {}, Span<const ValType> ParamTypes = {},
      Executor::AsyncCall *Call = nullptr, uint32_t MaxResults = UINT32_MAX);

  /// Reset the VM, and give its old modules to `Retired`, which is empty. An
  /// exception before the end of the old modules leaves the VM as it was. A
  /// later one leaves a clean VM that lacks registrations of its host modules.
  void unsafeCleanup(RetiredModules &Retired);

  std::vector<std::pair<std::string, const AST::FunctionType &>>
  unsafeGetFunctionList() const;

  Runtime::Instance::ModuleInstance *
  unsafeGetImportModule(const HostRegistration Type) const;

  const Runtime::Instance::ModuleInstance *unsafeGetActiveModule() const;

  enum class VMStage : uint8_t { Inited, Loaded, Validated, Instantiated };

  /// Store a module as the wasm unit held by the VM, and set the stage to
  /// Loaded.
  void unsafeStoreModule(std::shared_ptr<AST::Module> Module) {
    Mod = std::move(Module);
    Stage = VMStage::Loaded;
  }

  /// Registering a module or running another wasm unit resets the active
  /// instantiation in the store, so the stage falls back to Validated and
  /// the instantiation must restart.
  void unsafeRevertStageToValidated() {
    if (Stage == VMStage::Instantiated) {
      Stage = VMStage::Validated;
    }
  }

  void unsafeInitVM();

  /// Make the host modules in the empty containers `BuiltIn` and `PlugIn`.
  void unsafeLoadBuiltInHosts(BuiltInModules &BuiltIn) const;
  void unsafeLoadPlugInHosts(ModuleList &PlugIn) const;
  void unsafeRegisterBuiltInHosts();
  void unsafeRegisterPlugInHosts();

  /// Helper function for execution.
  Expect<std::vector<std::pair<ValVariant, ValType>>> unsafeExecute(
      const Runtime::Instance::ModuleInstance *ModInst, std::string_view Func,
      Span<const ValVariant> Params = {}, Span<const ValType> ParamTypes = {},
      Executor::AsyncCall *Call = nullptr, uint32_t MaxResults = UINT32_MAX);

  /// \name VM environment.
  /// @{
  const Configure Conf;
  Statistics::Statistics Stat;
  VMStage Stage;
  mutable std::shared_mutex Mutex;
  /// @}

  /// \name VM components.
  /// @{
  Loader::Loader LoaderEngine;
  Validator::Validator ValidatorEngine;
#ifdef WASMEDGE_USE_LLVM
  /// Lazy JIT engine. Created only when the run mode is LazyJIT. Declared
  /// before the executor so it outlives the executor-registered lazy
  /// compilation callback that references it.
  std::unique_ptr<LLVM::LazyJITEngine> LazyEngine;
#endif
  Executor::Executor ExecutorEngine;
  /// Producer of the calls of this VM, which run on its executor.
  Executor::Producer Prod{ExecutorEngine.getProducer()};
  /// @}

  /// \name VM Storage.
  /// @{
  /// Loaded AST module.
  std::shared_ptr<AST::Module> Mod;
  /// Active module instance.
  std::unique_ptr<Runtime::Instance::ModuleInstance> ActiveModInst;
  /// Registrations of this VM, the newest one last.
  std::vector<Registration> Registrations;
  /// Built-in module instances mapped to the configurations. For WASI.
  BuiltInModules BuiltInModInsts;
  /// Loaded module instances from plug-ins.
  ModuleList PlugInModInsts;
  /// Self-owned store (nullptr if an outside store is assigned in constructor).
  std::unique_ptr<Runtime::StoreManager> Store;
  /// Reference to the store.
  Runtime::StoreManager &StoreRef;
  /// @}
};

} // namespace VM
} // namespace WasmEdge
