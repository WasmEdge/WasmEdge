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
#include "executor/producer.h"
#include "executor/stopstate.h"
#include "gc/controller.h"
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
  /// Stops the calls of the VM and waits for the end of each async call. So it
  /// also waits for a host function of such a call, which a stop does not
  /// reach, and for a call that the host function made in another VM or
  /// executor. Each later launch fails with Interrupted. Then it ends the
  /// components of the VM.
  ///
  /// The process aborts if the calling thread runs the finalizer of a module,
  /// or is in a core call of this VM. The end of a VM in another host function
  /// of a component, or with async calls in a host function that another VM
  /// runs, is not supported.
  ~ComponentVM();

  /// ======= Functions can be called before the instantiated stage. =======
  /// Register components and host components.
  Expect<void> registerComponent(std::string_view Name,
                                 const std::filesystem::path &Path) {
    GC::Controller::startWorkersAtEntry();
    const WriteLock Lock(Mutex);
    return unsafeRegisterComponent(Name, Path);
  }

  Expect<void> registerComponent(std::string_view Name, Span<const Byte> Code) {
    GC::Controller::startWorkersAtEntry();
    const WriteLock Lock(Mutex);
    return unsafeRegisterComponent(Name, Code);
  }

  /// Register a loaded component.
  Expect<void> registerComponent(std::string_view Name,
                                 const AST::Component::Component &CompAST) {
    GC::Controller::startWorkersAtEntry();
    const WriteLock Lock(Mutex);
    return unsafeRegisterComponent(Name, CompAST);
  }

  /// Register an instantiated component under its own name.
  Expect<void>
  registerComponent(const Runtime::Instance::ComponentInstance &CompInst) {
    const WriteLock Lock(Mutex);
    return unsafeRegisterComponent(CompInst);
  }

  /// Unregister a named component instance.
  Expect<void> unregisterComponent(std::string_view Name) {
    const WriteLock Lock(Mutex);
    return unsafeUnregisterComponent(Name);
  }

  /// Load given component file, bytecode, or component.
  Expect<void> loadWasm(const std::filesystem::path &Path) {
    const WriteLock Lock(Mutex);
    return unsafeLoadWasm(Path);
  }
  Expect<void> loadWasm(Span<const Byte> Code) {
    const WriteLock Lock(Mutex);
    return unsafeLoadWasm(Code);
  }
  Expect<void> loadWasm(std::unique_ptr<AST::Component::Component> CompAST) {
    const WriteLock Lock(Mutex);
    return unsafeLoadWasm(std::move(CompAST));
  }

  /// ======= Functions can be called after the loaded stage. =======
  /// Validate loaded component.
  Expect<void> validate() {
    const WriteLock Lock(Mutex);
    return unsafeValidate();
  }

  /// ======= Functions can be called after the validated stage. =======
  /// Instantiate validated component. The active instance stays callable
  /// until the new one replaces it, so it survives a failed instantiation.
  Expect<void> instantiate() {
    GC::Controller::startWorkersAtEntry();
    const WriteLock Lock(Mutex);
    return unsafeInstantiate();
  }

  /// ======= Functions can be called after the instantiated stage. =======
  /// Execute an exported function of the active component.
  Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>
  execute(std::string_view Func, Span<const ComponentValVariant> Params = {},
          Span<const ComponentValType> ParamTypes = {}) {
    GC::Controller::startWorkersAtEntry();
    const ReadLock Lock(Mutex);
    return unsafeExecute(Func, Params, ParamTypes);
  }

  /// Execute an exported function of a registered component.
  Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>
  execute(std::string_view CompName, std::string_view Func,
          Span<const ComponentValVariant> Params = {},
          Span<const ComponentValType> ParamTypes = {}) {
    GC::Controller::startWorkersAtEntry();
    const ReadLock Lock(Mutex);
    return unsafeExecute(CompName, Func, Params, ParamTypes);
  }

  /// Asynchronously execute an exported function of the active component. The
  /// launch waits for the end of a cleanup in progress. The handle has the
  /// error WrongVMWorkflow instead if the calling thread runs the finalizer of
  /// a module, holds the lock of a VM, or runs a host function of a component.
  ///
  /// A cancel of the handle stops only this call, and not a call that a host
  /// function in it makes, also on this VM. The call then fails with
  /// Terminated, or with Interrupted if it did not start. A task that outlives
  /// its call continues in a later one, and then it stops only with that one.
  /// A host function runs until it returns or waits.
  Async<Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>>
  asyncExecute(std::string_view Func,
               Span<const ComponentValVariant> Params = {},
               Span<const ComponentValType> ParamTypes = {});

  /// Asynchronously execute an exported function of a registered component.
  Async<Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>>
  asyncExecute(std::string_view CompName, std::string_view Func,
               Span<const ComponentValVariant> Params = {},
               Span<const ComponentValType> ParamTypes = {});

  /// Stop each call that started before this one, and no later one. It ends
  /// with Terminated. A host function runs until it returns or waits. A call
  /// that a host function made in another VM runs until it returns, and then
  /// the outer one stops.
  void stop() noexcept { Prod.raiseStop(); }

  /// ======= Functions which are stageless. =======
  /// Clean up VM status. Waits for the end of each async call and does not stop
  /// them. A launch on another thread waits meanwhile. Then it ends the
  /// components of the VM, whose destructors can use the VM. If the VM uses a
  /// store of the embedder, the caller makes sure that no other thread runs a
  /// component that one of these components imports from.
  ///
  /// Not supported in the finalizer of a module and in a host function that
  /// this VM or another one runs. There it logs an error and changes nothing. A
  /// debug build asserts.
  void cleanup();

  /// Get list of exported functions of the active component and their types.
  std::vector<std::pair<std::string, const AST::Component::FuncType &>>
  getFunctionList() const {
    const ReadLock Lock(Mutex);
    return unsafeGetFunctionList();
  }

  /// Get current instantiated component instance.
  const Runtime::Instance::ComponentInstance *getActiveComponent() const {
    const ReadLock Lock(Mutex);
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

  /// Getter for the component executor in the VM. `stop` ends the core calls of
  /// an entry that the embedder makes there without a stop state, but not a
  /// wait of its scheduler for a handle or a deadline.
  Executor::ComponentExecutor &getExecutor() noexcept { return ExecutorEngine; }

  /// Getter for statistics.
  Statistics::Statistics &getStatistics() noexcept { return Stat; }

private:
  /// Locks of `Mutex`, which a thread can hold while host code runs.
  using WriteLock = GC::LongLock<std::unique_lock<std::shared_mutex>>;
  using ReadLock = GC::LongLock<std::shared_lock<std::shared_mutex>>;

  using ComponentList =
      std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>;

  /// Components that a cleanup took out of the VM, or did not put into it. The
  /// end of the object terminates them, so the caller holds no lock of the VM
  /// then.
  struct RetiredComponents {
    RetiredComponents() = default;
    RetiredComponents(const RetiredComponents &) = delete;
    RetiredComponents &operator=(const RetiredComponents &) = delete;
    ~RetiredComponents() noexcept {
      // The importers go before the hosts they import from.
      if (Active) {
        Active.release()->terminate();
      }
      cleanupCompInstContainer(Registered);
      cleanupCompInstContainer(PlugIn);
    }

    std::unique_ptr<Runtime::Instance::ComponentInstance> Active;
    ComponentList Registered;
    ComponentList PlugIn;
  };

  /// Release and terminate the component instances of a container, then clear
  /// it.
  static void cleanupCompInstContainer(ComponentList &Container) noexcept {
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
                Span<const ComponentValType> ParamTypes = {},
                Executor::StopState *Stop = nullptr);
  Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>
  unsafeExecute(std::string_view CompName, std::string_view Func,
                Span<const ComponentValVariant> Params = {},
                Span<const ComponentValType> ParamTypes = {},
                Executor::StopState *Stop = nullptr);

  /// Reset the VM, and give its old components to `Retired`, which is empty. An
  /// exception before the end of the old components leaves the VM as it was. A
  /// later one leaves a clean VM that lacks registrations of its plug-ins.
  void unsafeCleanup(RetiredComponents &Retired);

  std::vector<std::pair<std::string, const AST::Component::FuncType &>>
  unsafeGetFunctionList() const;

  const Runtime::Instance::ComponentInstance *unsafeGetActiveComponent() const;

  void unsafeInitVM();
  /// Append an instance of each component of the plug-ins to `PlugIn`.
  void unsafeLoadPlugInHosts(ComponentList &PlugIn) const;
  void unsafeRegisterPlugInHosts();

  /// Helper function for execution. `Stop` is the stop state of the async call,
  /// or null.
  Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>
  unsafeExecute(const Runtime::Instance::ComponentInstance *CompInst,
                std::string_view Func, Span<const ComponentValVariant> Params,
                Span<const ComponentValType> ParamTypes,
                Executor::StopState *Stop);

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
  /// Producer of the calls of this VM, whose core calls run on its executor.
  Executor::Producer Prod{CoreExecutorEngine.getProducer()};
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
  ComponentList RegCompInsts;
  /// Loaded component instances from plug-ins.
  ComponentList PlugInCompInsts;
  /// Component executor; declared last so it is destroyed first.
  Executor::ComponentExecutor ExecutorEngine;
  /// @}
};

} // namespace VM
} // namespace WasmEdge
