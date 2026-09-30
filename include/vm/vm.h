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
#include "loader/loader.h"
#include "validator/validator.h"

#include "runtime/instance/module.h"
#include "runtime/storemgr.h"

#ifdef WASMEDGE_USE_LLVM
#include "llvm/lazyjit.h"
#endif

#include <cstdint>
#include <memory>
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
  /// The destructor blocks until every asyncExecute() worker has finished and
  /// every WasmEdge::Async handle from this VM is destroyed, because a result
  /// can hold GC references into this VM's heap. Destroy all handles before
  /// the VM, or the destructor deadlocks (the controller logs the count). The
  /// C API rejects WasmEdge_VMDelete in that state instead.
  ~VM() {
    // Wait for all leases while the VM state is still alive. The drain in
    // ~Controller runs too late: ExecutorEngine is declared before the module
    // and store members, so it is destroyed after them. beginClosing() is
    // idempotent.
    //
    // This waits for running invocations to complete and does not call
    // Executor::stop(): a stop during a GC collection deadlocks the teardown.
    // To end an unbounded async guest quickly, cancel() it before the VM is
    // destroyed.
    ExecutorEngine.getController().beginClosing();
    if (ActiveModInst) {
      auto *RawMod = ActiveModInst.release();
      if (RawMod) {
        RawMod->terminate();
      }
    }
    cleanupModInstContainer(RegModInsts);
    cleanupModInstContainer(BuiltInModInsts);
    cleanupModInstContainer(PlugInModInsts);
  }

  /// ======= Functions can be called before the instantiated stage. =======
  /// Register wasm modules and host modules.
  Expect<void> registerModule(std::string_view Name,
                              const std::filesystem::path &Path) {
    std::unique_lock Lock(Mutex);
    return unsafeRegisterModule(Name, Path);
  }
  Expect<void> registerModule(std::string_view Name, Span<const Byte> Code) {
    std::unique_lock Lock(Mutex);
    return unsafeRegisterModule(Name, Code);
  }
  Expect<void> registerModule(std::string_view Name,
                              const AST::Module &Module) {
    std::unique_lock Lock(Mutex);
    return unsafeRegisterModule(Name, Module);
  }
  Expect<void>
  registerModule(const Runtime::Instance::ModuleInstance &ModInst) {
    return registerModule(ModInst.getModuleName(), ModInst);
  }
  Expect<void>
  registerModule(std::string_view Name,
                 const Runtime::Instance::ModuleInstance &ModInst) {
    std::unique_lock Lock(Mutex);
    return unsafeRegisterModule(Name, ModInst);
  }

  /// Unregister a named module instance.
  Expect<void> unregisterModule(std::string_view Name) {
    std::unique_lock Lock(Mutex);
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
  /// Storing a path or bytecode unit releases an active component instance
  /// right away, because that instance refers to the replaced component. A
  /// caller-owned AST module releases it only when the module instantiates.
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  runWasmFile(const std::filesystem::path &Path, std::string_view Func,
              Span<const ValVariant> Params = {},
              Span<const ValType> ParamTypes = {}) {
    std::unique_lock Lock(Mutex);
    return unsafeRunWasmFile(Path, Func, Params, ParamTypes);
  }
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  runWasmFile(Span<const Byte> Code, std::string_view Func,
              Span<const ValVariant> Params = {},
              Span<const ValType> ParamTypes = {}) {
    std::unique_lock Lock(Mutex);
    return unsafeRunWasmFile(Code, Func, Params, ParamTypes);
  }
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  runWasmFile(const AST::Module &Module, std::string_view Func,
              Span<const ValVariant> Params = {},
              Span<const ValType> ParamTypes = {}) {
    std::unique_lock Lock(Mutex);
    return unsafeRunWasmFile(Module, Func, Params, ParamTypes);
  }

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
    std::shared_lock Lock(Mutex);
    return static_cast<bool>(ActiveModInst);
  }
  bool holdsComponent() const {
    std::shared_lock Lock(Mutex);
    return static_cast<bool>(ActiveCompInst);
  }

  /// Load given wasm file, wasm bytecode, or wasm module.
  Expect<void> loadWasm(const std::filesystem::path &Path) {
    std::unique_lock Lock(Mutex);
    return unsafeLoadWasm(Path);
  }
  Expect<void> loadWasm(Span<const Byte> Code) {
    std::unique_lock Lock(Mutex);
    return unsafeLoadWasm(Code);
  }
  Expect<void> loadWasm(const AST::Module &Module) {
    std::unique_lock Lock(Mutex);
    return unsafeLoadWasm(Module);
  }

  /// ======= Functions can be called after the loaded stage. =======
  /// Validate loaded wasm module.
  Expect<void> validate() {
    std::unique_lock Lock(Mutex);
    return unsafeValidate();
  }

  /// Force-set the VM stage to Validated for a loaded component without
  /// actually running validation. Only used in spec tests and will be removed
  /// when component-model is fully supported.
  /// Returns failure if no component is loaded.
  Expect<void> forceValidateForComponent() {
    std::unique_lock Lock(Mutex);
    if (Stage < VMStage::Loaded || !Comp) {
      return Unexpect(ErrCode::Value::WrongVMWorkflow);
    }
    Comp->setIsValidated();
    Stage = VMStage::Validated;
    return {};
  }

  /// ======= Functions can be called after the validated stage. =======
  /// Instantiate validated wasm module.
  Expect<void> instantiate() {
    std::unique_lock Lock(Mutex);
    return unsafeInstantiate();
  }

  /// ======= Functions can be called after the instantiated stage. =======
  /// Execute wasm with given input.
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  execute(std::string_view Func, Span<const ValVariant> Params = {},
          Span<const ValType> ParamTypes = {}) {
    EXPECTED_TRY(auto OpLease, acquireOperationLease());
    std::shared_lock Lock(Mutex);
    return unsafeExecute(Func, Params, ParamTypes);
  }

  /// Execute a function of a registered module with the given input.
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  execute(std::string_view ModName, std::string_view Func,
          Span<const ValVariant> Params = {},
          Span<const ValType> ParamTypes = {}) {
    EXPECTED_TRY(auto OpLease, acquireOperationLease());
    std::shared_lock Lock(Mutex);
    return unsafeExecute(ModName, Func, Params, ParamTypes);
  }

  /// Execute a component function with the given input.
  Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>
  executeComponent(std::string_view Func,
                   Span<const ComponentValVariant> Params = {},
                   Span<const ComponentValType> ParamTypes = {}) {
    EXPECTED_TRY(auto OpLease, acquireOperationLease());
    std::shared_lock Lock(Mutex);
    return unsafeExecuteComponent(Func, Params, ParamTypes);
  }

  /// Execute a function of a registered component with the given input.
  Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>
  executeComponent(std::string_view CompName, std::string_view Func,
                   Span<const ComponentValVariant> Params = {},
                   Span<const ComponentValType> ParamTypes = {}) {
    EXPECTED_TRY(auto OpLease, acquireOperationLease());
    std::shared_lock Lock(Mutex);
    return unsafeExecuteComponent(CompName, Func, Params, ParamTypes);
  }

  /// Asynchronously execute Wasm with the given input.
  Async<Expect<std::vector<std::pair<ValVariant, ValType>>>>
  asyncExecute(std::string_view Func, Span<const ValVariant> Params = {},
               Span<const ValType> ParamTypes = {});

  /// Asynchronously execute a function of a registered module with the given
  /// input.
  Async<Expect<std::vector<std::pair<ValVariant, ValType>>>>
  asyncExecute(std::string_view ModName, std::string_view Func,
               Span<const ValVariant> Params = {},
               Span<const ValType> ParamTypes = {});

  /// Asynchronously execute a component function with the given input.
  Async<Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>>
  asyncExecuteComponent(std::string_view Func,
                        Span<const ComponentValVariant> Params = {},
                        Span<const ComponentValType> ParamTypes = {});

  /// Asynchronously execute a function of a registered component with the given
  /// input.
  Async<Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>>
  asyncExecuteComponent(std::string_view ModName, std::string_view Func,
                        Span<const ComponentValVariant> Params = {},
                        Span<const ComponentValType> ParamTypes = {});

  /// Stop execution
  void stop() noexcept { ExecutorEngine.stop(); }

  /// Snapshot VM-owned core modules at an invocation boundary. An empty path
  /// selects the default coredump filename. Externally registered modules are
  /// included only through state imported by a VM-owned module.
  Expect<std::filesystem::path>
  snapshot(const std::filesystem::path &Path = {});
  /// Restore the same ordered VM-owned module set. Component instances and
  /// restoring dropped segments to live segments are unsupported.
  Expect<void> restore(const std::filesystem::path &Path);

  /// ======= Functions which are stageless. =======
  /// Clean up VM status
  void cleanup() {
    std::unique_lock Lock(Mutex);
    return unsafeCleanup();
  }

  /// Get list of callable functions and corresponding function types.
  std::vector<std::pair<std::string, const AST::FunctionType &>>
  getFunctionList() const {
    std::shared_lock Lock(Mutex);
    return unsafeGetFunctionList();
  }

  /// Get list of callable component functions and corresponding function types.
  std::vector<std::pair<std::string, const AST::Component::FuncType &>>
  getComponentFunctionList() const {
    std::shared_lock Lock(Mutex);
    return unsafeGetComponentFunctionList();
  }

  /// Get pre-registered module instance by configuration.
  Runtime::Instance::ModuleInstance *
  getImportModule(const HostRegistration Type) const {
    std::shared_lock Lock(Mutex);
    return unsafeGetImportModule(Type);
  }

  /// Get current instantiated module instance. Returns nullptr when the active
  /// instance is a component instance, because the VM keeps one active
  /// instance kind and releases the module instance in that case.
  const Runtime::Instance::ModuleInstance *getActiveModule() const {
    std::shared_lock Lock(Mutex);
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

  /// Getter for the GC controller of the executor.
  ///
  /// asyncExecute() uses the VM as the Async target, so Async takes its launch
  /// lease through this getter. Without it, the teardown could not wait for a
  /// running async execution.
  GC::Controller &getController() noexcept {
    return ExecutorEngine.getController();
  }

  /// Release a host-retained GC reference returned to the host.
  ///
  /// The release methods below intentionally skip the VM Mutex: the allocator
  /// locks the GC host-root registry internally.
  void releaseRef(const RefVariant &Ref) noexcept {
    ExecutorEngine.releaseRef(Ref);
  }

  /// Release several host-retained GC references.
  void releaseRefs(Span<const RefVariant> Refs) noexcept {
    ExecutorEngine.releaseRefs(Refs);
  }

  /// Release all host-retained GC references.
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
  std::vector<Runtime::Instance::ModuleInstance *> collectModuleInstances();
  /// Take an operation lease for a public execute call. Declare it before the
  /// VM lock, so it is released after the unlock and the destructor cannot
  /// finish while the call uses VM state. Fails with Interrupted when the VM
  /// is being destroyed.
  Expect<GC::Controller::Lease> acquireOperationLease() noexcept {
    Expect<GC::Controller::Lease> OpLease =
        ExecutorEngine.getController().acquireLease();
    if (!OpLease->valid()) {
      return Unexpect(ErrCode::Value::Interrupted);
    }
    return OpLease;
  }

  /// Release and terminate all module instances in a sequence or map
  /// container, then clear the container.
  template <typename ContainerT>
  void cleanupModInstContainer(ContainerT &Container) {
    for (auto &Item : Container) {
      Runtime::Instance::ModuleInstance *ModInst;
      if constexpr (std::is_same_v<
                        typename ContainerT::value_type,
                        std::unique_ptr<Runtime::Instance::ModuleInstance>>) {
        ModInst = Item.release();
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

  Expect<void> unsafeUnregisterModule(std::string_view Name);

  Expect<std::vector<std::pair<ValVariant, ValType>>>
  unsafeRunWasmFile(const std::filesystem::path &Path, std::string_view Func,
                    Span<const ValVariant> Params = {},
                    Span<const ValType> ParamTypes = {});
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  unsafeRunWasmFile(Span<const Byte> Code, std::string_view Func,
                    Span<const ValVariant> Params = {},
                    Span<const ValType> ParamTypes = {});
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  unsafeRunWasmFile(const AST::Module &Module, std::string_view Func,
                    Span<const ValVariant> Params = {},
                    Span<const ValType> ParamTypes = {});
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  unsafeRunWasmFile(std::shared_ptr<AST::Module> Module, std::string_view Func,
                    Span<const ValVariant> Params = {},
                    Span<const ValType> ParamTypes = {});
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  unsafeRunWasmFile(const AST::Component::Component &Component,
                    std::string_view Func, Span<const ValVariant> Params = {},
                    Span<const ValType> ParamTypes = {});

  /// Instantiate the validated module as the active one and execute.
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  unsafeInstantiateAndExecute(const AST::Module &Module, std::string_view Func,
                              Span<const ValVariant> Params,
                              Span<const ValType> ParamTypes);

  Expect<void> unsafeLoadWasm(const std::filesystem::path &Path);
  Expect<void> unsafeLoadWasm(Span<const Byte> Code);
  Expect<void> unsafeLoadWasm(const AST::Module &Module);

  Expect<void> unsafeValidate();

  Expect<void> unsafeInstantiate();

  /// The VM keeps one active instance kind at a time. Release the active
  /// module instance, with its lazy JIT binding, when a component instance
  /// becomes active.
  void unsafeReleaseActiveModule();

  /// In JIT or lazy JIT mode, compile and attach an executable to the module
  /// if it does not carry one yet. Eager JIT compilation failures fall back
  /// to the interpreter; without LLVM support this only logs a warning.
  Expect<void>
  unsafeLoadJITExecutable(const std::shared_ptr<AST::Module> &Module);

  /// Record the GC capability of JIT or LazyJIT code that this VM just compiled
  /// for \p Module. No-op if \p Module has no compiled symbols.
  void setGCCompiledIfCompiled(AST::Module &Module) const noexcept;

  Expect<std::vector<std::pair<ValVariant, ValType>>>
  unsafeExecute(std::string_view Func, Span<const ValVariant> Params = {},
                Span<const ValType> ParamTypes = {});
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  unsafeExecute(std::string_view Mod, std::string_view Func,
                Span<const ValVariant> Params = {},
                Span<const ValType> ParamTypes = {});

  Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>
  unsafeExecuteComponent(std::string_view Func,
                         Span<const ComponentValVariant> Params = {},
                         Span<const ComponentValType> ParamTypes = {});

  Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>
  unsafeExecuteComponent(std::string_view Comp, std::string_view Func,
                         Span<const ComponentValVariant> Params = {},
                         Span<const ComponentValType> ParamTypes = {});

  void unsafeCleanup();

  std::vector<std::pair<std::string, const AST::FunctionType &>>
  unsafeGetFunctionList() const;

  std::vector<std::pair<std::string, const AST::Component::FuncType &>>
  unsafeGetComponentFunctionList() const;

  Runtime::Instance::ModuleInstance *
  unsafeGetImportModule(const HostRegistration Type) const;

  const Runtime::Instance::ModuleInstance *unsafeGetActiveModule() const;

  enum class VMStage : uint8_t { Inited, Loaded, Validated, Instantiated };
  enum class WasmUnitKind : uint8_t { Module, Component };

  /// Store a parsed wasm unit into the matching slot and report its kind.
  /// The slot for the other kind is emptied, so the VM holds one unit.
  WasmUnitKind
  unsafeStoreWasmUnit(std::variant<std::unique_ptr<AST::Component::Component>,
                                   std::unique_ptr<AST::Module>> &&Unit);

  /// Store a module as the only wasm unit held by the VM, and set the stage
  /// to Loaded. The active component instance points into the component AST,
  /// so it is released before the component.
  void unsafeStoreModule(std::shared_ptr<AST::Module> Module) {
    Mod = std::move(Module);
    ActiveCompInst.reset();
    Comp.reset();
    Stage = VMStage::Loaded;
  }

  /// Store a component as the only wasm unit held by the VM, and set the
  /// stage to Loaded. The active component instance points into the replaced
  /// component AST, so it is released before the component.
  void
  unsafeStoreComponent(std::unique_ptr<AST::Component::Component> Component) {
    ActiveCompInst.reset();
    Comp = std::move(Component);
    Mod.reset();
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
  void unsafeLoadBuiltInHosts();
  void unsafeLoadPlugInHosts();
  void unsafeRegisterBuiltInHosts();
  void unsafeRegisterPlugInHosts();

  /// Helper function for execution.
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  unsafeExecute(const Runtime::Instance::ModuleInstance *ModInst,
                std::string_view Func, Span<const ValVariant> Params = {},
                Span<const ValType> ParamTypes = {});

  Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>
  unsafeExecuteComponent(const Runtime::Instance::ComponentInstance *CompInst,
                         std::string_view Func,
                         Span<const ComponentValVariant> Params = {},
                         Span<const ComponentValType> ParamTypes = {});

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
  /// @}

  /// \name VM Storage.
  /// @{
  /// Loaded AST module.
  std::shared_ptr<AST::Module> Mod;
  std::unique_ptr<AST::Component::Component> Comp;
  /// Active module instance.
  std::unique_ptr<Runtime::Instance::ModuleInstance> ActiveModInst;
  std::unique_ptr<Runtime::Instance::ComponentInstance> ActiveCompInst;
  /// Registered module instances by user.
  std::vector<std::unique_ptr<Runtime::Instance::ModuleInstance>> RegModInsts;
  /// Built-in module instances mapped to the configurations. For WASI.
  std::unordered_map<HostRegistration,
                     std::unique_ptr<Runtime::Instance::ModuleInstance>>
      BuiltInModInsts;
  /// Loaded module instances from plug-ins.
  std::vector<std::unique_ptr<Runtime::Instance::ModuleInstance>>
      PlugInModInsts;
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
      PlugInCompInsts;
  /// Self-owned store (nullptr if an outside store is assigned in constructor).
  std::unique_ptr<Runtime::StoreManager> Store;
  /// Reference to the store.
  Runtime::StoreManager &StoreRef;
  /// @}
};

} // namespace VM
} // namespace WasmEdge
