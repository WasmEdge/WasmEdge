// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/vm/component_vm.h - Component VM class definition --------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the component VM definition.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "ast/component/component.h"
#include "common/async.h"
#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "common/configure.h"
#include "common/errcode.h"
#include "common/filesystem.h"
#include "common/span.h"
#include "common/statistics.h"
#include "common/types.h"
#include "executor/component/executor.h"
#include "executor/executor.h"
#include "loader/loader.h"
#include "runtime/component/storemgr.h"
#include "runtime/instance/component/component.h"
#include "validator/validator.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace VM {

/// The component VM.
class ComponentVM {
public:
  ComponentVM() = delete;
  ComponentVM(const Configure &Conf);
  ComponentVM(const Configure &Conf, Runtime::Component::StoreManager &S);
  ~ComponentVM();

  /// ======= Functions can be called before the instantiated stage. =======
  /// Register components and host components.
  Expect<void> registerComponent(std::string_view Name,
                                 const std::filesystem::path &Path) {
    RunLock<std::unique_lock> Lock(*this);
    return unsafeRegisterComponent(Name, Path);
  }

  Expect<void> registerComponent(std::string_view Name, Span<const Byte> Code) {
    RunLock<std::unique_lock> Lock(*this);
    return unsafeRegisterComponent(Name, Code);
  }

  /// Register a loaded component.
  Expect<void> registerComponent(std::string_view Name,
                                 const AST::Component::Component &CompAST) {
    RunLock<std::unique_lock> Lock(*this);
    return unsafeRegisterComponent(Name, CompAST);
  }

  /// Register an instantiated component under its own name.
  Expect<void>
  registerComponent(const Runtime::Instance::ComponentInstance &CompInst) {
    std::unique_lock Lock(Mutex);
    return unsafeRegisterComponent(CompInst);
  }

  /// Unregister a named component instance.
  Expect<void> unregisterComponent(std::string_view Name) {
    std::unique_lock Lock(Mutex);
    return unsafeUnregisterComponent(Name);
  }

  /// Load given component file, bytecode, or component.
  Expect<void> loadWasm(const std::filesystem::path &Path) {
    std::unique_lock Lock(Mutex);
    return unsafeLoadWasm(Path);
  }
  Expect<void> loadWasm(Span<const Byte> Code) {
    std::unique_lock Lock(Mutex);
    return unsafeLoadWasm(Code);
  }
  Expect<void> loadWasm(std::unique_ptr<AST::Component::Component> CompAST) {
    std::unique_lock Lock(Mutex);
    return unsafeLoadWasm(std::move(CompAST));
  }

  /// ======= Functions can be called after the loaded stage. =======
  /// Validate loaded component.
  Expect<void> validate() {
    std::unique_lock Lock(Mutex);
    return unsafeValidate();
  }

  /// ======= Functions can be called after the validated stage. =======
  /// Instantiate validated component. The active instance stays callable
  /// until the new one replaces it, so it survives a failed instantiation.
  Expect<void> instantiate() {
    RunLock<std::unique_lock> Lock(*this);
    return unsafeInstantiate();
  }

  /// ======= Functions can be called after the instantiated stage. =======
  /// Execute an exported function of the active component.
  Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>
  execute(std::string_view Func, Span<const ComponentValVariant> Params = {},
          Span<const ComponentValType> ParamTypes = {}) {
    RunLock<std::shared_lock> Lock(*this);
    return unsafeExecute(Func, Params, ParamTypes);
  }

  /// Execute an exported function of a registered component.
  Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>
  execute(std::string_view CompName, std::string_view Func,
          Span<const ComponentValVariant> Params = {},
          Span<const ComponentValType> ParamTypes = {}) {
    RunLock<std::shared_lock> Lock(*this);
    return unsafeExecute(CompName, Func, Params, ParamTypes);
  }

  /// Asynchronously execute an exported function of the active component.
  Async<Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>>
  asyncExecute(std::string_view Func,
               Span<const ComponentValVariant> Params = {},
               Span<const ComponentValType> ParamTypes = {});

  /// Asynchronously execute an exported function of a registered component.
  Async<Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>>
  asyncExecute(std::string_view CompName, std::string_view Func,
               Span<const ComponentValVariant> Params = {},
               Span<const ComponentValType> ParamTypes = {});

  /// Stop every run that is active on the VM. See VM::VM::stop(). A stop also
  /// reaches a synchronous call that waits for the VM lock.
  void stop() noexcept { CoreExecutorEngine.stop(); }

  /// ======= Functions which are stageless. =======
  /// Clean up VM status.
  void cleanup() {
    std::unique_lock Lock(Mutex);
    unsafeCleanup();
  }

  /// Get list of exported functions of the active component and their types.
  std::vector<std::pair<std::string, const AST::Component::FuncType &>>
  getFunctionList() const {
    std::shared_lock Lock(Mutex);
    return unsafeGetFunctionList();
  }

  /// Get current instantiated component instance.
  const Runtime::Instance::ComponentInstance *getActiveComponent() const {
    std::shared_lock Lock(Mutex);
    return unsafeGetActiveComponent();
  }

  /// Getter for the store set in the VM.
  Runtime::Component::StoreManager &getStoreManager() noexcept {
    return StoreRef;
  }

  const Runtime::Component::StoreManager &getStoreManager() const noexcept {
    return StoreRef;
  }

  /// Getter for the loader in the VM.
  Loader::Loader &getLoader() noexcept { return LoaderEngine; }

  /// Getter for the validator in the VM.
  Validator::Validator &getValidator() noexcept { return ValidatorEngine; }

  /// Getter for the component executor in the VM.
  Executor::ComponentExecutor &getExecutor() noexcept { return ExecutorEngine; }

  /// Getter for statistics.
  Statistics::Statistics &getStatistics() noexcept { return Stat; }

private:
  template <typename> friend class WasmEdge::Async;

  /// Create a run that stop() can stop before it starts. See
  /// Executor::startRun().
  std::shared_ptr<Executor::Executor::StopState> startRun() {
    return CoreExecutorEngine.startRun();
  }

  /// Start a run, and then lock the VM. The run ends after the lock is
  /// released, so a stop request reaches a call that waits for the lock.
  template <template <typename> class LockT> class RunLock {
  public:
    explicit RunLock(ComponentVM &V)
        : Run(V.CoreExecutorEngine), Lock(V.Mutex) {}

  private:
    Executor::Executor::RunScope Run;
    LockT<std::shared_mutex> Lock;
  };

  /// Release and terminate the component instances of a container, then clear
  /// it.
  void cleanupCompInstContainer(
      std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
          &Container) {
    for (auto &Item : Container) {
      if (auto *CompInst = Item.release()) {
        CompInst->terminate();
      }
    }
    Container.clear();
  }
  Expect<void> unsafeUnregisterComponent(std::string_view Name);
  Expect<void> unsafeRegisterComponent(std::string_view Name,
                                       const std::filesystem::path &Path);
  Expect<void> unsafeRegisterComponent(std::string_view Name,
                                       Span<const Byte> Code);
  Expect<void>
  unsafeRegisterComponent(std::string_view Name,
                          const AST::Component::Component &CompAST);
  Expect<void>
  unsafeRegisterComponent(const Runtime::Instance::ComponentInstance &CompInst);

  Expect<void> unsafeLoadWasm(const std::filesystem::path &Path);
  Expect<void> unsafeLoadWasm(Span<const Byte> Code);
  Expect<void>
  unsafeLoadWasm(std::unique_ptr<AST::Component::Component> CompAST);

  Expect<void> unsafeValidate();
  Expect<void> unsafeInstantiate();

  Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>
  unsafeExecute(std::string_view Func,
                Span<const ComponentValVariant> Params = {},
                Span<const ComponentValType> ParamTypes = {});
  Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>
  unsafeExecute(std::string_view CompName, std::string_view Func,
                Span<const ComponentValVariant> Params = {},
                Span<const ComponentValType> ParamTypes = {});

  void unsafeCleanup();

  std::vector<std::pair<std::string, const AST::Component::FuncType &>>
  unsafeGetFunctionList() const;

  const Runtime::Instance::ComponentInstance *unsafeGetActiveComponent() const;

  void unsafeInitVM();
  void unsafeLoadPlugInHosts();
  void unsafeRegisterPlugInHosts();

  /// Helper function for execution.
  Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>
  unsafeExecute(const Runtime::Instance::ComponentInstance *CompInst,
                std::string_view Func,
                Span<const ComponentValVariant> Params = {},
                Span<const ComponentValType> ParamTypes = {});

  enum class VMStage : uint8_t { Inited, Loaded, Validated, Instantiated };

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
  Executor::Executor CoreExecutorEngine;
  /// @}

  /// \name VM Storage.
  /// @{
  /// Self-owned component store; null if an outside store is assigned.
  std::unique_ptr<Runtime::Component::StoreManager> Store;
  /// Reference to the component store.
  Runtime::Component::StoreManager &StoreRef;
  /// Loaded AST component.
  std::unique_ptr<AST::Component::Component> Comp;
  /// Active component instance.
  std::unique_ptr<Runtime::Instance::ComponentInstance> ActiveCompInst;
  /// Registered component instances by user.
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
      RegCompInsts;
  /// Loaded component instances from plug-ins.
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
      PlugInCompInsts;
  /// Component executor; declared last so it is destroyed first.
  Executor::ComponentExecutor ExecutorEngine;
  /// @}
};

} // namespace VM
} // namespace WasmEdge
