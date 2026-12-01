// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/executor/executor.h - Executor class definition ----------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the declaration of the Executor class, which instantiates
/// and runs Wasm modules.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "ast/component/component.h"
#include "ast/module.h"
#include "common/async.h"
#include "common/configure.h"
#include "common/defines.h"
#include "common/errcode.h"
#include "common/statistics.h"
#include "common/types.h"
#include "executor/registered_roots_claim.h"
#include "gc/allocator.h"
#include "gc/controller.h"
#include "runtime/callingframe.h"
#include "runtime/instance/component/component.h"
#include "runtime/instance/module.h"
#include "runtime/matcher.h"
#include "runtime/stackmgr.h"
#include "runtime/storemgr.h"
#include "system/stacktrace.h"

#include <atomic>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace WasmEdge {
namespace Executor {

namespace {

// Template return type aliasing
/// Accept unsigned integer types. (uint32_t, uint64_t)
template <typename T>
using TypeU = typename std::enable_if_t<IsWasmUnsignV<T>, Expect<void>>;
/// Accept integer types. (uint32_t, int32_t, uint64_t, int64_t)
template <typename T>
using TypeI = typename std::enable_if_t<IsWasmIntV<T>, Expect<void>>;
/// Accept floating types. (float, double)
template <typename T>
using TypeF = typename std::enable_if_t<IsWasmFloatV<T>, Expect<void>>;
/// Accept all num types. (uint32_t, int32_t, uint64_t, int64_t, float, double)
template <typename T>
using TypeT = typename std::enable_if_t<IsWasmNumV<T>, Expect<void>>;
/// Accept Wasm built-in num types. (uint32_t, uint64_t, float, double)
template <typename T>
using TypeN = typename std::enable_if_t<IsWasmNativeNumV<T>, Expect<void>>;

/// Accept (unsigned integer types, unsigned integer types).
template <typename T1, typename T2>
using TypeUU = typename std::enable_if_t<IsWasmUnsignV<T1> && IsWasmUnsignV<T2>,
                                         Expect<void>>;
/// Accept (integer types, unsigned integer types).
template <typename T1, typename T2>
using TypeIU = typename std::enable_if_t<IsWasmIntV<T1> && IsWasmUnsignV<T2>,
                                         Expect<void>>;
/// Accept (floating types, floating types).
template <typename T1, typename T2>
using TypeFF = typename std::enable_if_t<IsWasmFloatV<T1> && IsWasmFloatV<T2>,
                                         Expect<void>>;
/// Accept (integer types, floating types).
template <typename T1, typename T2>
using TypeIF =
    typename std::enable_if_t<IsWasmIntV<T1> && IsWasmFloatV<T2>, Expect<void>>;
/// Accept (floating types, integer types).
template <typename T1, typename T2>
using TypeFI =
    typename std::enable_if_t<IsWasmFloatV<T1> && IsWasmIntV<T2>, Expect<void>>;
/// Accept (Wasm built-in num types, Wasm built-in num types).
template <typename T1, typename T2>
using TypeNN =
    typename std::enable_if_t<IsWasmNativeNumV<T1> && IsWasmNativeNumV<T2> &&
                                  sizeof(T1) == sizeof(T2),
                              Expect<void>>;

} // namespace

/// Helper class for handling the pre- and post-host functions.
class HostFuncHandler {
public:
  void setPreHost(void *HostData, std::function<void(void *)> HostFunc) {
    std::unique_lock Lock(Mutex);
    PreHostData = HostData;
    PreHostFunc = HostFunc;
  }
  void setPostHost(void *HostData, std::function<void(void *)> HostFunc) {
    std::unique_lock Lock(Mutex);
    PostHostData = HostData;
    PostHostFunc = HostFunc;
  }
  void invokePreHostFunc() {
    std::function<void(void *)> FuncSnapshot;
    void *DataSnapshot = nullptr;
    {
      std::shared_lock Lock(Mutex);
      FuncSnapshot = PreHostFunc;
      DataSnapshot = PreHostData;
    }
    if (FuncSnapshot.operator bool()) {
      FuncSnapshot(DataSnapshot);
    }
  }
  void invokePostHostFunc() {
    std::function<void(void *)> FuncSnapshot;
    void *DataSnapshot = nullptr;
    {
      std::shared_lock Lock(Mutex);
      FuncSnapshot = PostHostFunc;
      DataSnapshot = PostHostData;
    }
    if (FuncSnapshot.operator bool()) {
      FuncSnapshot(DataSnapshot);
    }
  }

private:
  void *PreHostData = nullptr;
  void *PostHostData = nullptr;
  std::function<void(void *)> PreHostFunc = {};
  std::function<void(void *)> PostHostFunc = {};
  mutable std::shared_mutex Mutex;
};

/// Executor flow control class.
class Executor {
public:
  // Not noexcept: constructing the GC::Allocator member starts collector
  // threads and allocates, which can throw; the C API create wrappers catch it,
  // so let it propagate rather than terminate.
  Executor(const Configure &Conf, Statistics::Statistics *S = nullptr)
      : Conf(Conf), GCEnabled(Conf.hasProposal(Proposal::GC)) {
    if (Conf.getStatisticsConfigure().isInstructionCounting() ||
        Conf.getStatisticsConfigure().isCostMeasuring() ||
        Conf.getStatisticsConfigure().isTimeMeasuring()) {
      Stat = S;
    } else {
      Stat = nullptr;
    }
    if (Stat) {
      Stat->setCostLimit(Conf.getStatisticsConfigure().getCostLimit());
    }
    // Root this thread's pending-exception payload for every mutator that
    // registers a stack on this controller. Installed here -- before any
    // mutator can exist -- so the provider is a plain, race-free read in
    // registerStack.
    Controller.setAuxRootProvider(&Executor::pendingExnRoots);
  }

  /// Getter for configuration.
  const Configure &getConfigure() const { return Conf; }

  /// Getter for the GC allocator.
  GC::Allocator &getAllocator() noexcept { return Controller.getAllocator(); }
  const GC::Allocator &getAllocator() const noexcept {
    return Controller.getAllocator();
  }
  /// Getter for the GC controller.
  GC::Controller &getController() noexcept { return Controller; }
  const GC::Controller &getController() const noexcept { return Controller; }

  /// GC aux-root provider (GC::Controller::setAuxRootProvider): the calling
  /// thread's pending-exception payload. While an exception propagates out
  /// through the native frames, its payload has already been erased from the
  /// value stack and the raising frame's shadow frame has been popped, so the
  /// managed refs it carries are rooted nowhere else. PendingExn is a
  /// thread_local, so this address is fixed for the thread's lifetime and the
  /// controller can cache it once per stack registration instead of publishing
  /// on every throw. Public so a test can assert the registry cached exactly
  /// this vector.
  static GC::AuxRoots *pendingExnRoots() noexcept {
    return &PendingExn.payloadRoots();
  }

  /// Resolve a GC reference's abstract heap ValType, expanding an opaque
  /// concrete type index (as produced by struct.new / array.new) to its
  /// composite kind via the reference's defining module's type list -- the same
  /// normalization invoke() applies to a returned reference. A null reference
  /// or an already-abstract heap type is returned unchanged. Exposed so the
  /// C-API retained getters can decide GC retainability and hand back a
  /// by-value-releasable value: Executor is a friend of ModuleInstance, whose
  /// type list the C-API cannot otherwise reach.
  ValType expandGCRefType(const RefVariant &Ref) const noexcept {
    ValType RefType = Ref.getType();
    if (Ref.isNull() || RefType.isAbsHeapType()) {
      return RefType;
    }
    const auto *ModInst = definingModule(Ref);
    if (ModInst == nullptr) {
      return RefType;
    }
    auto DefType = ModInst->getType(RefType.getTypeIndex());
    if (!DefType) {
      return RefType;
    }
    return ValType(RefType.getCode(), (*DefType)->getCompositeType().expand());
  }

  /// Instantiate a WASM Module as an anonymous module instance.
  Expect<std::unique_ptr<Runtime::Instance::ModuleInstance>>
  instantiateModule(Runtime::StoreManager &StoreMgr, const AST::Module &Mod);

  /// Instantiate and register a WASM module as a named module instance.
  Expect<std::unique_ptr<Runtime::Instance::ModuleInstance>>
  registerModule(Runtime::StoreManager &StoreMgr, const AST::Module &Mod,
                 std::string_view Name);

  /// Register an instantiated module as a named module instance.
  Expect<void> registerModule(Runtime::StoreManager &StoreMgr,
                              const Runtime::Instance::ModuleInstance &ModInst);

  /// Register an instantiated module under the given alias name.
  Expect<void> registerModule(Runtime::StoreManager &StoreMgr,
                              const Runtime::Instance::ModuleInstance &ModInst,
                              std::string_view Name);

  /// Instantiate a Component as an anonymous component instance.
  Expect<std::unique_ptr<Runtime::Instance::ComponentInstance>>
  instantiateComponent(Runtime::StoreManager &StoreMgr,
                       const AST::Component::Component &Comp);

  /// Instantiate and register a Component as a named component instance.
  Expect<std::unique_ptr<Runtime::Instance::ComponentInstance>>
  registerComponent(Runtime::StoreManager &StoreMgr,
                    const AST::Component::Component &Comp,
                    std::string_view Name);

  /// Register an instantiated component into a named component instance.
  Expect<void>
  registerComponent(Runtime::StoreManager &StoreMgr,
                    const Runtime::Instance::ComponentInstance &CompInst);

  /// Register a host function which will be invoked before calling a
  /// host function.
  Expect<void> registerPreHostFunction(void *HostData,
                                       std::function<void(void *)> HostFunc);

  /// Register a host function which will be invoked after calling a
  /// host function.
  Expect<void> registerPostHostFunction(void *HostData,
                                        std::function<void(void *)> HostFunc);

  /// Test-only pause hook, run by enterFunction on a call to a host function
  /// after the callee's root-ownership check and before it reads whether the
  /// module is finalized. Lets a test drive that window deterministically: a
  /// root added to the still-open module, or another executor making the
  /// whole first call. Empty in production, where it costs one predictable
  /// branch on a GC executor's host-call path.
  ///
  /// Like every other GC test hook (GC::Allocator::setPreCycleHook and its
  /// siblings), it may only be set or cleared while this executor is idle:
  /// changing it while a call is in flight races the read here. A test sets
  /// it before it starts the calling threads and clears it after it joins
  /// them.
  void setPreHostCallHook(std::function<void()> Fn) noexcept {
    PreHostCallHook = std::move(Fn);
  }

  /// Register a callback for lazy function compilation
  void registerLazyCompilationCallback(
      std::function<Expect<void>(const Runtime::Instance::FunctionInstance *)>
          Callback) {
    LazyCompilationHandler = std::move(Callback);
  }

  /// Invoke a WASM function by function instance.
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  invoke(const Runtime::Instance::FunctionInstance *FuncInst,
         Span<const ValVariant> Params, Span<const ValType> ParamTypes);

  /// Invoke a Component function by function instance.
  Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>
  invoke(const Runtime::Instance::Component::FunctionInstance *FuncInst,
         Span<const ComponentValVariant> Params,
         Span<const ComponentValType> ParamTypes);

  /// Module-qualified stack trace of the most recent failed invocation on this
  /// thread. Valid right after an invocation returns an error, else stale.
  static Span<const StackTraceEntry> getRecordedStackTrace() noexcept {
    return Span<const StackTraceEntry>{StackTrace}.first(StackTraceSize);
  }

  /// Release a host-retained GC reference returned to the host.
  void releaseRef(const RefVariant &Ref) noexcept {
    getAllocator().releaseRef(Ref);
  }

  /// Release several host-retained GC references.
  void releaseRefs(Span<const RefVariant> Refs) noexcept {
    getAllocator().releaseRefs(Refs);
  }

  /// Release all host-retained GC references.
  void releaseAllRefs() noexcept { getAllocator().releaseAllRefs(); }

  /// Asynchronous invoke a WASM function by function instance.
  ///
  /// Lifetime contract: `FuncInst` and its owning `StoreManager` are
  /// externally owned. Unlike `VM::asyncExecute` (whose `~VM` drains the
  /// invocation before the VM-owned store is destroyed), the GC launch lease
  /// here only blocks Executor/Controller teardown. The caller must wait on
  /// the returned `Async` before destroying the store/module; destroying it
  /// while the invocation is still running is undefined behavior, exactly as
  /// for the synchronous `invoke(FunctionInstance *)` overload above.
  Async<Expect<std::vector<std::pair<ValVariant, ValType>>>>
  asyncInvoke(const Runtime::Instance::FunctionInstance *FuncInst,
              Span<const ValVariant> Params, Span<const ValType> ParamTypes);

  /// Stop execution
  void stop() noexcept {
    StopToken.store(1, std::memory_order_relaxed);
    atomicNotifyAll();
  }

  // Test-only access to the private interpreter table.grow handler, used by the
  // grow-initializer rooting regression. Declared as a friend free function so
  // the test can drive runTableGrowOp without promoting it onto the public API;
  // defined only in the test translation unit.
  friend Expect<void>
  gcTestRunTableGrowOp(Executor &Exe, Runtime::StackManager &StackMgr,
                       Runtime::Instance::TableInstance &TabInst) noexcept;

private:
  /// Run Wasm bytecode expression for initialization.
  Expect<void> runExpression(Runtime::StackManager &StackMgr,
                             AST::InstrView Instrs);

  /// Run Wasm function.
  Expect<void> runFunction(Runtime::StackManager &StackMgr,
                           const Runtime::Instance::FunctionInstance &Func,
                           Span<const ValVariant> Params);

  /// Execute instructions.
  Expect<void> execute(Runtime::StackManager &StackMgr,
                       const AST::InstrView::iterator Start,
                       const AST::InstrView::iterator End);

  /// The defining module of a concrete-typed GC reference. The payload of such
  /// a reference begins with a `const ModuleInstance *` (see getInnerPtr).
  static const Runtime::Instance::ModuleInstance *
  definingModule(const RefVariant &Ref) noexcept {
    return Ref.getInnerPtr<const Runtime::Instance::ModuleInstance>();
  }

  /// The interpreter's cooperative GC safepoint: park here while a collection
  /// has requested a stop-the-world.
  void pollGCSafepoint() noexcept {
    if (unlikely(getController().stopRequested())) {
      getController().gcSafepoint();
    }
  }

  /// Give the collector a chance to run before an allocation requested by
  /// compiled code. An automatic cycle (Manual == false), so the manual-GC
  /// toggle still gates it, with a native-stack scan (ScanNative == true):
  /// compiled code keeps operand-stack roots in registers and native stack
  /// slots, so the coordinator's self-scan must cover the native stack or a
  /// live reference could be swept.
  void collectBeforeAOTAlloc() noexcept {
    getController().collect(/*Manual=*/false, /*ScanNative=*/true);
  }

  /// Attach and validate the ownership of a prebuilt module's GC roots (tables
  /// and globals) against this executor's allocator before the module is
  /// published into a store (registerModule) or run (invoke).
  /// Preflight-all-then-commit with rollback: on the first rejected
  /// foreign-hazard attach, reverse only the attaches this call newly made and
  /// return the error. A non-GC executor skips the walk entirely.
  ///
  /// \p IncludeImports selects the index space walked. registerModule walks
  /// only the module's own instances (imported ones belong to another module
  /// whose registration already attached them); invoke walks the full
  /// table/global index space, because the callee can read and write an
  /// imported foreign root exactly as it can an owned one.
  ///
  /// The index space is walked under the module mutex held shared, the lock
  /// every mutator that extends it holds exclusively, so the walk never races
  /// a push into the module's instance vectors. Everything the stamp decision
  /// needs (generation, whether the walk covered the whole index space,
  /// whether any root is allocator-specific) is read under that same lock and
  /// carried on the claim; see stampIdFor().
  ///
  /// On success returns the armed claim covering the roots newly attached; the
  /// caller must call commit() on it once publication has actually succeeded,
  /// or let it destruct to reverse the attach (see RegisteredRootsClaim for
  /// why the claim spans the whole registration).
  Expect<RegisteredRootsClaim>
  attachRegisteredModuleRoots(const Runtime::Instance::ModuleInstance &ModInst,
                              bool IncludeImports = false) noexcept;

  /// Claim, publish through \p Publish, then commit and stamp: the shared body
  /// of the registerModule overloads for an instantiated module.
  template <typename PublishT>
  Expect<void>
  registerModuleWithRoots(const Runtime::Instance::ModuleInstance &ModInst,
                          PublishT &&Publish);

  /// Per-call GC root-ownership check for the module whose code is about to
  /// run on this executor. The stamp fast path (one acquire load) admits a
  /// module this allocator already owns; otherwise walk the module's full
  /// table/global index space exactly as invoke does (unattached roots become
  /// ours, foreign managed-capable ones refuse the call with
  /// IncompatibleImportType) and stamp it. Runs at every module switch --
  /// Executor::invoke and enterFunction, which the compiled call_ref /
  /// call_indirect symbol hand-offs fall back to for a module not yet admitted
  /// (see admitsDirectCompiledCall) -- because the invoked module's walk says
  /// nothing about the modules its imported functions, funcrefs, or shared
  /// funcref tables lead to. No-op on a non-GC executor.
  Expect<void> claimCalleeModuleRoots(
      const Runtime::Instance::ModuleInstance &ModInst) noexcept;
  /// claimCalleeModuleRoots, logging \p Detail after the error on a refusal.
  Expect<void>
  claimCalleeModuleRootsOrLog(const Runtime::Instance::ModuleInstance &ModInst,
                              std::string_view Detail) noexcept;

  /// The stamp a successful walk earns: this allocator's id, or the shared
  /// stamp when the walk found no allocator-specific root.
  uint64_t stampIdFor(const RegisteredRootsClaim &Claim) const noexcept {
    return Claim.allocatorSpecific()
               ? getAllocator().getId()
               : Runtime::Instance::ModuleInstance::kSharedGCRootsOwner;
  }

  /// Whether compiled code of this executor may call straight into compiled
  /// code of \p Callee, a different module, without passing enterFunction.
  /// The call_ref / call_indirect symbol hand-offs (proxyRefGetFuncSymbol,
  /// proxyTableGetFuncSymbol) ask this before returning a foreign module's
  /// symbol; on false they return no symbol, and the generated code takes the
  /// proxied call instead, where enterFunction applies the GC capability
  /// backstop and claimCalleeModuleRoots (and stamps the module, so later calls
  /// take the direct path again). Both checks are plain loads on a module this
  /// executor already admitted. Always true on a non-GC executor.
  bool admitsDirectCompiledCall(
      const Runtime::Instance::ModuleInstance &Callee) const noexcept {
    if (likely(!GCEnabled)) {
      return true;
    }
    return Callee.isGCCompiled() &&
           Callee.gcRootsOwnedBy(getAllocator().getId());
  }

  /// \name Functions for instantiation.
  /// @{
  /// Instantiation of Module Instance.
  Expect<std::unique_ptr<Runtime::Instance::ModuleInstance>>
  instantiate(Runtime::StoreManager &StoreMgr, const AST::Module &Mod,
              std::optional<std::string_view> Name = std::nullopt);

  /// Instantiation of Imports.
  Expect<void> instantiate(
      std::function<const Runtime::Instance::ModuleInstance *(std::string_view)>
          ModuleFinder,
      Runtime::Instance::ModuleInstance &ModInst,
      const AST::ImportSection &ImportSec);

  /// Instantiation of Function Instances.
  /// \param GCCompiled whether the module's compiled code is GC-capable. A
  /// GC-enabled executor refuses to bind a non-capable module's compiled
  /// symbols and builds interpreter-mode functions instead.
  Expect<void> instantiate(Runtime::Instance::ModuleInstance &ModInst,
                           const AST::FunctionSection &FuncSec,
                           const AST::CodeSection &CodeSec,
                           bool GCCompiled = true);

  /// Instantiation of Table Instances.
  Expect<void> instantiate(Runtime::StackManager &StackMgr,
                           Runtime::Instance::ModuleInstance &ModInst,
                           const AST::TableSection &TabSec);

  /// Instantiation of Memory Instances.
  Expect<void> instantiate(Runtime::Instance::ModuleInstance &ModInst,
                           const AST::MemorySection &MemSec);

  /// Instantiateion of Tag Instances.
  Expect<void> instantiate(Runtime::Instance::ModuleInstance &ModInst,
                           const AST::TagSection &TagSec);

  /// Instantiation of Global Instances.
  Expect<void> instantiate(Runtime::StackManager &StackMgr,
                           Runtime::Instance::ModuleInstance &ModInst,
                           const AST::GlobalSection &GlobSec);

  /// Instantiation of Element Instances.
  Expect<void> instantiate(Runtime::StackManager &StackMgr,
                           Runtime::Instance::ModuleInstance &ModInst,
                           const AST::ElementSection &ElemSec);

  /// Initialize table with Element Instances.
  Expect<void> initTable(Runtime::StackManager &StackMgr,
                         const AST::ElementSection &ElemSec);

  /// Instantiation of Data Instances.
  Expect<void> instantiate(Runtime::StackManager &StackMgr,
                           Runtime::Instance::ModuleInstance &ModInst,
                           const AST::DataSection &DataSec);

  /// Initialize memory with Data Instances.
  Expect<void> initMemory(Runtime::StackManager &StackMgr,
                          const AST::DataSection &DataSec);

  /// Instantiation of Exports.
  Expect<void> instantiate(Runtime::Instance::ModuleInstance &ModInst,
                           const AST::ExportSection &ExportSec);
  /// @}

  /// \name Functions for instantiation of component model.
  /// @{
  /// Instantiation of Component Instance.
  Expect<std::unique_ptr<Runtime::Instance::ComponentInstance>>
  instantiate(Runtime::StoreManager &StoreMgr,
              const AST::Component::Component &Comp,
              std::optional<std::string_view> Name = std::nullopt);

  /// Instantiation of Child Component Instance.
  Expect<std::unique_ptr<Runtime::Instance::ComponentInstance>>
  instantiate(Runtime::Instance::ComponentImportManager &ImportMgr,
              const AST::Component::Component &Comp);

  /// Instantiation of Child Core Module Instance.
  Expect<std::unique_ptr<Runtime::Instance::ModuleInstance>>
  instantiate(Runtime::Instance::ComponentImportManager &ImportMgr,
              const AST::Module &Mod);

  /// Instantiation of Core Module Section.
  Expect<void> instantiate(Runtime::Instance::ComponentInstance &CompInst,
                           const AST::Component::CoreModuleSection &CoreModSec);

  /// Instantiation of Core Instance Section.
  Expect<void>
  instantiate(Runtime::Instance::ComponentInstance &CompInst,
              const AST::Component::CoreInstanceSection &CoreInstSec);

  /// Instantiation of Core Type Section.
  Expect<void> instantiate(Runtime::Instance::ComponentInstance &CompInst,
                           const AST::Component::CoreTypeSection &CoreTypeSec);

  /// Instantiation of Component Section.
  Expect<void> instantiate(Runtime::Instance::ComponentInstance &CompInst,
                           const AST::Component::ComponentSection &CompSec);

  /// Instantiation of Instance Section.
  Expect<void> instantiate(Runtime::Instance::ComponentInstance &CompInst,
                           const AST::Component::InstanceSection &InstSec);

  /// Instantiation of Alias Section.
  Expect<void> instantiate(Runtime::Instance::ComponentInstance &CompInst,
                           const AST::Component::AliasSection &AliasSec);

  /// Instantiation of Type Section.
  Expect<void> instantiate(Runtime::Instance::ComponentInstance &CompInst,
                           const AST::Component::TypeSection &TypeSec);

  /// Instantiation of Canonical Section.
  Expect<void> instantiate(Runtime::Instance::ComponentInstance &CompInst,
                           const AST::Component::CanonSection &CanonSec);

  /// Instantiation of Start Section.
  Expect<void> instantiate(Runtime::Instance::ComponentInstance &CompInst,
                           const AST::Component::StartSection &StartSec);

  /// Instantiation of Import Section.
  Expect<void> instantiate(Runtime::StoreManager &StoreMgr,
                           Runtime::Instance::ComponentInstance &CompInst,
                           const AST::Component::ImportSection &ImportSec);

  /// Instantiation of Import Section in the child component instance.
  Expect<void> instantiate(Runtime::Instance::ComponentImportManager &ImportMgr,
                           Runtime::Instance::ComponentInstance &CompInst,
                           const AST::Component::ImportSection &ImportSec);

  /// Instantiation of Export Section.
  Expect<void> instantiate(Runtime::Instance::ComponentInstance &CompInst,
                           const AST::Component::ExportSection &ExportSec);
  /// @}

  /// \name Helper Functions for canonical ABI
  /// @{
  Expect<std::vector<ValVariant>>
  convValsToCoreWASM(Span<const ComponentValVariant> Vals,
                     Span<const ComponentValType> ValTypes,
                     Runtime::Instance::FunctionInstance *RFuncInst,
                     Runtime::Instance::MemoryInstance *MemInst,
                     const Runtime::Instance::ComponentInstance *CompInst,
                     StringEncoding Enc = StringEncoding::UTF8);

  Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>
  convValsToComponent(Span<const std::pair<ValVariant, ValType>> CoreVals,
                      Span<const ComponentValType> ValTypes,
                      Runtime::Instance::MemoryInstance *MemInst,
                      const Runtime::Instance::ComponentInstance *CompInst,
                      StringEncoding Enc = StringEncoding::UTF8);
  /// @}

  /// \name Helper Functions for block controls.
  /// @{
  /// Helper function for calling functions. Return the continuation iterator.
  /// Set `IsNativeEntry` when entering from the native code.
  Expect<AST::InstrView::iterator> enterFunction(
      Runtime::StackManager &StackMgr,
      const Runtime::Instance::FunctionInstance &Func,
      const AST::InstrView::iterator RetIt, bool IsTailCall = false,
      bool IsNativeEntry = false,
      const Runtime::Instance::ModuleInstance *CallerModInst = nullptr);

  /// \name Helpers of enterFunction.
  /// @{
  /// Finalize a host function's module on its first call, then repeat the GC
  /// root-ownership check on its final index space.
  Expect<void>
  admitHostModule(const Runtime::Instance::ModuleInstance &HostModInst);
  /// GC backstop: refuse a compiled callee whose module was not compiled with
  /// GC support while this executor runs a collector.
  Expect<void> rejectNonGCCompiledCallee(
      const Runtime::Instance::FunctionInstance &Func) const noexcept;
  /// Run a host function and its pre/post hooks with this thread marked
  /// NativeRunning, pinning its managed return references into \p RetRoots.
  Expect<void> runHostFunctionNative(Runtime::HostFunctionBase &HostFunc,
                                     const Runtime::CallingFrame &CallFrame,
                                     const AST::FunctionType &FuncType,
                                     Span<const ValVariant> Args,
                                     Span<ValVariant> Rets,
                                     GC::BoundaryRoots &RetRoots);
  /// @}

  /// Live module instances whose compiled code may be on the native stack at
  /// fault time: the current frame-stack modules plus every instance in a store
  /// reachable through their linked-module back-links. Rebuilt on each fault.
  std::vector<const Runtime::Instance::ModuleInstance *>
  collectLiveModules(const Runtime::StackManager &StackMgr) const noexcept;

  /// Helper function for branching to label.
  Expect<void> branchToLabel(Runtime::StackManager &StackMgr,
                             const AST::Instruction::JumpDescriptor &JumpDesc,
                             AST::InstrView::iterator &PC) noexcept;

  /// Helper function for throwing an exception. Pass `ExnInst` on `throw_ref`
  /// to reuse the exception instance and preserve exnref identity.
  Expect<void> throwException(
      Runtime::StackManager &StackMgr, Runtime::Instance::TagInstance &TagInst,
      AST::InstrView::iterator &PC,
      const Runtime::Instance::ExceptionInstance *ExnInst = nullptr) noexcept;
  /// @}

  /// \name Helper Function for checking memory offset boundary.
  /// @{
  Expect<void>
  checkOffsetOverflow(const Runtime::Instance::MemoryInstance &MemInst,
                      const AST::Instruction &Instr, const uint64_t Val,
                      const uint64_t Size) const noexcept;
  /// @}

  /// \name Helper Functions for GC instructions.
  /// @{
  Expect<RefVariant> structNew(const Runtime::Instance::ModuleInstance *ModInst,
                               const uint32_t TypeIdx,
                               Span<const ValVariant> Args = {}) noexcept;
  Expect<ValVariant> structGet(const Runtime::Instance::ModuleInstance *ModInst,
                               const RefVariant Ref, const uint32_t TypeIdx,
                               const uint32_t Off,
                               const bool IsSigned = false) const noexcept;
  Expect<void> structSet(const Runtime::Instance::ModuleInstance *ModInst,
                         const RefVariant Ref, const ValVariant Val,
                         const uint32_t TypeIdx,
                         const uint32_t Off) const noexcept;
  Expect<RefVariant> arrayNew(const Runtime::Instance::ModuleInstance *ModInst,
                              const uint32_t TypeIdx, const uint32_t Length,
                              Span<const ValVariant> Args = {}) noexcept;
  Expect<RefVariant>
  arrayNewData(const Runtime::Instance::ModuleInstance *ModInst,
               const uint32_t TypeIdx, const uint32_t DataIdx,
               const uint32_t Start, const uint32_t Length) noexcept;
  Expect<RefVariant>
  arrayNewElem(const Runtime::Instance::ModuleInstance *ModInst,
               const uint32_t TypeIdx, const uint32_t ElemIdx,
               const uint32_t Start, const uint32_t Length) noexcept;
  Expect<ValVariant> arrayGet(const Runtime::Instance::ModuleInstance *ModInst,
                              const RefVariant &Ref, const uint32_t TypeIdx,
                              const uint32_t Idx,
                              const bool IsSigned = false) const noexcept;
  Expect<void> arraySet(const Runtime::Instance::ModuleInstance *ModInst,
                        const RefVariant &Ref, const ValVariant &Val,
                        const uint32_t TypeIdx,
                        const uint32_t Idx) const noexcept;
  Expect<void> arrayFill(const Runtime::Instance::ModuleInstance *ModInst,
                         const RefVariant &Ref, const ValVariant &Val,
                         const uint32_t TypeIdx, const uint32_t Idx,
                         const uint32_t Cnt) const noexcept;
  Expect<void> arrayInitData(const Runtime::Instance::ModuleInstance *ModInst,
                             const RefVariant &Ref, const uint32_t TypeIdx,
                             const uint32_t DataIdx, const uint32_t DstIdx,
                             const uint32_t SrcIdx,
                             const uint32_t Cnt) const noexcept;
  Expect<void> arrayInitElem(const Runtime::Instance::ModuleInstance *ModInst,
                             const RefVariant &Ref, const uint32_t TypeIdx,
                             const uint32_t ElemIdx, const uint32_t DstIdx,
                             const uint32_t SrcIdx,
                             const uint32_t Cnt) const noexcept;
  Expect<void> arrayCopy(const Runtime::Instance::ModuleInstance *ModInst,
                         const RefVariant &DstRef, const uint32_t DstTypeIdx,
                         const uint32_t DstIdx, const RefVariant &SrcRef,
                         const uint32_t SrcTypeIdx, const uint32_t SrcIdx,
                         const uint32_t Cnt) const noexcept;
  /// @}

  /// \name Helper Functions for atomic operations.
  /// @{
  template <typename T>
  Expect<uint64_t> atomicWait(Runtime::Instance::MemoryInstance &MemInst,
                              uint64_t Address, EndianValue<T> Expected,
                              int64_t Timeout) noexcept;
  Expect<uint64_t> atomicNotify(Runtime::Instance::MemoryInstance &MemInst,
                                uint64_t Address, uint64_t Count) noexcept;
  void atomicNotifyAll() noexcept;
  /// @}

  /// \name Helper Functions for getting instances or types.
  /// @{
  /// Helper function for getting defined type by index.
  const AST::SubType *
  getDefTypeByIdx(const Runtime::Instance::ModuleInstance *ModInst,
                  const uint32_t Idx) const;

  /// Helper function for getting composite type by index. Assuming validated.
  const WasmEdge::AST::CompositeType &
  getCompositeTypeByIdx(const Runtime::Instance::ModuleInstance *ModInst,
                        const uint32_t Idx) const noexcept;

  /// Helper function for getting struct storage type by index.
  const ValType &
  getStructStorageTypeByIdx(const Runtime::Instance::ModuleInstance *ModInst,
                            const uint32_t Idx,
                            const uint32_t Off) const noexcept;

  /// Helper function for getting array storage type by index.
  const ValType &
  getArrayStorageTypeByIdx(const Runtime::Instance::ModuleInstance *ModInst,
                           const uint32_t Idx) const noexcept;

  /// Helper function for getting function instance by index.
  Runtime::Instance::FunctionInstance *
  getFuncInstByIdx(const Runtime::Instance::ModuleInstance *ModInst,
                   const uint32_t Idx) const;

  /// Helper function for getting table instance by index.
  Runtime::Instance::TableInstance *
  getTabInstByIdx(const Runtime::Instance::ModuleInstance *ModInst,
                  const uint32_t Idx) const;

  /// Helper function for getting memory instance by index.
  Runtime::Instance::MemoryInstance *
  getMemInstByIdx(const Runtime::Instance::ModuleInstance *ModInst,
                  const uint32_t Idx) const;

  /// Helper function for getting tag instance by index.
  Runtime::Instance::TagInstance *
  getTagInstByIdx(const Runtime::Instance::ModuleInstance *ModInst,
                  const uint32_t Idx) const;

  /// Helper function for getting global instance by index.
  Runtime::Instance::GlobalInstance *
  getGlobInstByIdx(const Runtime::Instance::ModuleInstance *ModInst,
                   const uint32_t Idx) const;

  /// Helper function for getting element instance by index.
  Runtime::Instance::ElementInstance *
  getElemInstByIdx(const Runtime::Instance::ModuleInstance *ModInst,
                   const uint32_t Idx) const;

  /// Helper function for getting data instance by index.
  Runtime::Instance::DataInstance *
  getDataInstByIdx(const Runtime::Instance::ModuleInstance *ModInst,
                   const uint32_t Idx) const;

  /// Helper function for converting into bottom abstract heap type.
  TypeCode toBottomType(const Runtime::Instance::ModuleInstance *ModInst,
                        const ValType &Type) const;

  /// Helper function for cleaning unused bits of numeric values in ValVariant.
  void cleanNumericVal(ValVariant &Val, const ValType &Type) const noexcept;

  /// Helper function for packing ValVariant for packed type.
  ValVariant packVal(const ValType &Type, const ValVariant &Val) const noexcept;

  /// Helper function for packing ValVariant vector for packed type.
  std::vector<ValVariant>
  packVals(const ValType &Type, std::vector<ValVariant> &&Vals) const noexcept;

  /// Helper function for unpacking ValVariant for packed type.
  ValVariant unpackVal(const ValType &Type, const ValVariant &Val,
                       bool IsSigned = false) const noexcept;
  /// @}

  /// \name Interpreter - Run instructions functions
  /// @{
  /// ======= Control instructions =======
  Expect<void> runIfElseOp(Runtime::StackManager &StackMgr,
                           const AST::Instruction &Instr,
                           AST::InstrView::iterator &PC) noexcept;
  Expect<void> runThrowOp(Runtime::StackManager &StackMgr,
                          const AST::Instruction &Instr,
                          AST::InstrView::iterator &PC) noexcept;
  Expect<void> runThrowRefOp(Runtime::StackManager &StackMgr,
                             const AST::Instruction &Instr,
                             AST::InstrView::iterator &PC) noexcept;
  Expect<void> runBrOp(Runtime::StackManager &StackMgr,
                       const AST::Instruction &Instr,
                       AST::InstrView::iterator &PC) noexcept;
  Expect<void> runBrIfOp(Runtime::StackManager &StackMgr,
                         const AST::Instruction &Instr,
                         AST::InstrView::iterator &PC) noexcept;
  Expect<void> runBrOnNullOp(Runtime::StackManager &StackMgr,
                             const AST::Instruction &Instr,
                             AST::InstrView::iterator &PC) noexcept;
  Expect<void> runBrOnNonNullOp(Runtime::StackManager &StackMgr,
                                const AST::Instruction &Instr,
                                AST::InstrView::iterator &PC) noexcept;
  Expect<void> runBrTableOp(Runtime::StackManager &StackMgr,
                            const AST::Instruction &Instr,
                            AST::InstrView::iterator &PC) noexcept;
  Expect<void> runBrOnCastOp(Runtime::StackManager &StackMgr,
                             const AST::Instruction &Instr,
                             AST::InstrView::iterator &PC,
                             bool IsReverse = false) noexcept;
  Expect<void> runReturnOp(Runtime::StackManager &StackMgr,
                           AST::InstrView::iterator &PC) noexcept;
  Expect<void> runCallOp(Runtime::StackManager &StackMgr,
                         const AST::Instruction &Instr,
                         AST::InstrView::iterator &PC,
                         bool IsTailCall = false) noexcept;
  Expect<void> runCallRefOp(Runtime::StackManager &StackMgr,
                            const AST::Instruction &Instr,
                            AST::InstrView::iterator &PC,
                            bool IsTailCall = false) noexcept;
  Expect<void> runCallIndirectOp(Runtime::StackManager &StackMgr,
                                 const AST::Instruction &Instr,
                                 AST::InstrView::iterator &PC,
                                 bool IsTailCall = false) noexcept;
  Expect<void> runTryTableOp(Runtime::StackManager &StackMgr,
                             const AST::Instruction &Instr,
                             AST::InstrView::iterator &PC) noexcept;
  /// ======= Variable instructions =======
  Expect<void> runLocalGetOp(Runtime::StackManager &StackMgr,
                             uint32_t StackOffset) const noexcept;
  Expect<void> runLocalSetOp(Runtime::StackManager &StackMgr,
                             uint32_t StackOffset) const noexcept;
  Expect<void> runLocalTeeOp(Runtime::StackManager &StackMgr,
                             uint32_t StackOffset) const noexcept;
  Expect<void> runGlobalGetOp(Runtime::StackManager &StackMgr,
                              uint32_t Idx) const noexcept;
  Expect<void> runGlobalSetOp(Runtime::StackManager &StackMgr,
                              uint32_t Idx) const noexcept;
  /// ======= Reference instructions =======
  Expect<void> runRefNullOp(Runtime::StackManager &StackMgr,
                            const ValType &Type) const noexcept;
  Expect<void> runRefIsNullOp(Runtime::StackManager &StackMgr) const noexcept;
  Expect<void> runRefFuncOp(Runtime::StackManager &StackMgr,
                            uint32_t Idx) const noexcept;
  Expect<void> runRefEqOp(Runtime::StackManager &StackMgr) const noexcept;
  Expect<void> runRefAsNonNullOp(Runtime::StackManager &StackMgr,
                                 const AST::Instruction &Instr) const noexcept;
  Expect<void> runStructNewOp(Runtime::StackManager &StackMgr,
                              const uint32_t TypeIdx,
                              const bool IsDefault = false) noexcept;
  Expect<void> runStructGetOp(Runtime::StackManager &StackMgr,
                              const uint32_t TypeIdx, const uint32_t Off,
                              const AST::Instruction &Instr,
                              const bool IsSigned = false) const noexcept;
  Expect<void> runStructSetOp(Runtime::StackManager &StackMgr,
                              const uint32_t TypeIdx, const uint32_t Off,
                              const AST::Instruction &Instr) const noexcept;
  Expect<void> runArrayNewOp(Runtime::StackManager &StackMgr,
                             const uint32_t TypeIdx, const uint32_t InitCnt,
                             uint32_t Length,
                             const AST::Instruction &Instr) noexcept;
  Expect<void> runArrayNewDataOp(Runtime::StackManager &StackMgr,
                                 const uint32_t TypeIdx, const uint32_t DataIdx,
                                 const AST::Instruction &Instr) noexcept;
  Expect<void> runArrayNewElemOp(Runtime::StackManager &StackMgr,
                                 const uint32_t TypeIdx, const uint32_t ElemIdx,
                                 const AST::Instruction &Instr) noexcept;
  Expect<void> runArrayGetOp(Runtime::StackManager &StackMgr,
                             const uint32_t TypeIdx,
                             const AST::Instruction &Instr,
                             const bool IsSigned = false) const noexcept;
  Expect<void> runArraySetOp(Runtime::StackManager &StackMgr,
                             const uint32_t TypeIdx,
                             const AST::Instruction &Instr) const noexcept;
  Expect<void> runArrayLenOp(Runtime::StackManager &StackMgr,
                             const AST::Instruction &Instr) const noexcept;
  Expect<void> runArrayFillOp(Runtime::StackManager &StackMgr,
                              const uint32_t TypeIdx,
                              const AST::Instruction &Instr) const noexcept;
  Expect<void> runArrayCopyOp(Runtime::StackManager &StackMgr,
                              const uint32_t DstTypeIdx,
                              const uint32_t SrcTypeIdx,
                              const AST::Instruction &Instr) const noexcept;
  Expect<void> runArrayInitDataOp(Runtime::StackManager &StackMgr,
                                  const uint32_t TypeIdx,
                                  const uint32_t DataIdx,
                                  const AST::Instruction &Instr) const noexcept;
  Expect<void> runArrayInitElemOp(Runtime::StackManager &StackMgr,
                                  const uint32_t TypeIdx,
                                  const uint32_t ElemIdx,
                                  const AST::Instruction &Instr) const noexcept;
  Expect<void> runRefTestOp(Runtime::StackManager &StackMgr,
                            const AST::Instruction &Instr,
                            const bool IsCast = false) const noexcept;
  Expect<void> runRefConvOp(Runtime::StackManager &StackMgr,
                            TypeCode TCode) const noexcept;
  Expect<void> runRefI31Op(Runtime::StackManager &StackMgr) const noexcept;
  Expect<void> runI31GetOp(Runtime::StackManager &StackMgr,
                           const AST::Instruction &Instr,
                           const bool IsSigned = false) const noexcept;
  /// ======= Table instructions =======
  Expect<void> runTableGetOp(Runtime::StackManager &StackMgr,
                             Runtime::Instance::TableInstance &TabInst,
                             const AST::Instruction &Instr);
  Expect<void> runTableSetOp(Runtime::StackManager &StackMgr,
                             Runtime::Instance::TableInstance &TabInst,
                             const AST::Instruction &Instr);
  Expect<void> runTableInitOp(Runtime::StackManager &StackMgr,
                              Runtime::Instance::TableInstance &TabInst,
                              Runtime::Instance::ElementInstance &ElemInst,
                              const AST::Instruction &Instr);
  Expect<void> runElemDropOp(Runtime::Instance::ElementInstance &ElemInst);
  Expect<void> runTableCopyOp(Runtime::StackManager &StackMgr,
                              Runtime::Instance::TableInstance &TabInstDst,
                              Runtime::Instance::TableInstance &TabInstSrc,
                              const AST::Instruction &Instr);
  Expect<void> runTableGrowOp(Runtime::StackManager &StackMgr,
                              Runtime::Instance::TableInstance &TabInst);
  Expect<void> runTableSizeOp(Runtime::StackManager &StackMgr,
                              Runtime::Instance::TableInstance &TabInst);
  Expect<void> runTableFillOp(Runtime::StackManager &StackMgr,
                              Runtime::Instance::TableInstance &TabInst,
                              const AST::Instruction &Instr);
  /// ======= Memory instructions =======
  template <typename T, uint32_t BitWidth = sizeof(T) * 8>
  TypeT<T> runLoadOp(Runtime::StackManager &StackMgr,
                     Runtime::Instance::MemoryInstance &MemInst,
                     const AST::Instruction &Instr);
  template <typename T, uint32_t BitWidth = sizeof(T) * 8>
  TypeN<T> runStoreOp(Runtime::StackManager &StackMgr,
                      Runtime::Instance::MemoryInstance &MemInst,
                      const AST::Instruction &Instr);
  Expect<void> runMemorySizeOp(Runtime::StackManager &StackMgr,
                               Runtime::Instance::MemoryInstance &MemInst);
  Expect<void> runMemoryGrowOp(Runtime::StackManager &StackMgr,
                               Runtime::Instance::MemoryInstance &MemInst);
  Expect<void> runMemoryInitOp(Runtime::StackManager &StackMgr,
                               Runtime::Instance::MemoryInstance &MemInst,
                               Runtime::Instance::DataInstance &DataInst,
                               const AST::Instruction &Instr);
  Expect<void> runDataDropOp(Runtime::Instance::DataInstance &DataInst);
  Expect<void> runMemoryCopyOp(Runtime::StackManager &StackMgr,
                               Runtime::Instance::MemoryInstance &MemInstDst,
                               Runtime::Instance::MemoryInstance &MemInstSrc,
                               const AST::Instruction &Instr);
  Expect<void> runMemoryFillOp(Runtime::StackManager &StackMgr,
                               Runtime::Instance::MemoryInstance &MemInst,
                               const AST::Instruction &Instr);
  /// ======= Test and Relation Numeric instructions =======
  template <typename T>
  TypeU<T> runEqzOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeT<T> runEqOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeT<T> runNeOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeT<T> runLtOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeT<T> runGtOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeT<T> runLeOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeT<T> runGeOp(Runtime::StackManager &StackMgr) const noexcept;
  /// ======= Unary Numeric instructions =======
  template <typename T>
  TypeU<T> runClzOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeU<T> runCtzOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeU<T> runPopcntOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeF<T> runAbsOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeF<T> runNegOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeF<T> runCeilOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeF<T> runFloorOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeF<T> runTruncOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeF<T> runNearestOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeF<T> runSqrtOp(Runtime::StackManager &StackMgr) const noexcept;
  /// ======= Binary Numeric instructions =======
  template <typename T>
  TypeN<T> runAddOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeN<T> runSubOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeN<T> runMulOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeT<T> runDivOp(Runtime::StackManager &StackMgr,
                    const AST::Instruction &Instr) const noexcept;
  template <typename T>
  TypeI<T> runRemOp(Runtime::StackManager &StackMgr,
                    const AST::Instruction &Instr) const noexcept;
  template <typename T>
  TypeU<T> runAndOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeU<T> runOrOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeU<T> runXorOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeU<T> runShlOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeI<T> runShrOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeU<T> runRotlOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeU<T> runRotrOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeF<T> runMinOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeF<T> runMaxOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeF<T> runCopysignOp(Runtime::StackManager &StackMgr) const noexcept;
  inline Expect<void>
  runAdd128Op(Runtime::StackManager &StackMgr) const noexcept;
  inline Expect<void>
  runSub128Op(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  TypeI<T> runMulWideOp(Runtime::StackManager &StackMgr) const noexcept;
  /// ======= Cast Numeric instructions =======
  template <typename TIn, typename TOut>
  TypeUU<TIn, TOut> runWrapOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename TIn, typename TOut>
  TypeFI<TIn, TOut> runTruncateOp(Runtime::StackManager &StackMgr,
                                  const AST::Instruction &Instr) const noexcept;
  template <typename TIn, typename TOut>
  TypeFI<TIn, TOut>
  runTruncateSatOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename TIn, typename TOut, size_t B = sizeof(TIn) * 8>
  TypeIU<TIn, TOut> runExtendOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename TIn, typename TOut>
  TypeIF<TIn, TOut>
  runConvertOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename TIn, typename TOut>
  TypeFF<TIn, TOut> runDemoteOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename TIn, typename TOut>
  TypeFF<TIn, TOut>
  runPromoteOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename TIn, typename TOut>
  TypeNN<TIn, TOut>
  runReinterpretOp(Runtime::StackManager &StackMgr) const noexcept;
  /// ======= SIMD Memory instructions =======
  template <typename TIn, typename TOut>
  Expect<void> runLoadExpandOp(Runtime::StackManager &StackMgr,
                               Runtime::Instance::MemoryInstance &MemInst,
                               const AST::Instruction &Instr);
  template <typename T>
  Expect<void> runLoadSplatOp(Runtime::StackManager &StackMgr,
                              Runtime::Instance::MemoryInstance &MemInst,
                              const AST::Instruction &Instr);
  template <typename T>
  Expect<void> runLoadLaneOp(Runtime::StackManager &StackMgr,
                             Runtime::Instance::MemoryInstance &MemInst,
                             const AST::Instruction &Instr);
  template <typename T>
  Expect<void> runStoreLaneOp(Runtime::StackManager &StackMgr,
                              Runtime::Instance::MemoryInstance &MemInst,
                              const AST::Instruction &Instr);
  /// ======= SIMD Lane instructions =======
  template <typename TIn, typename TOut = TIn>
  Expect<void> runExtractLaneOp(Runtime::StackManager &StackMgr,
                                const uint8_t Index) const noexcept;
  template <typename TIn, typename TOut = TIn>
  Expect<void> runReplaceLaneOp(Runtime::StackManager &StackMgr,
                                const uint8_t Index) const noexcept;
  /// ======= SIMD Numeric instructions =======
  template <typename TIn, typename TOut = TIn>
  Expect<void> runSplatOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void> runVectorEqOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void> runVectorNeOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void> runVectorLtOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void> runVectorGtOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void> runVectorLeOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void> runVectorGeOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void> runVectorAbsOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void> runVectorNegOp(Runtime::StackManager &StackMgr) const noexcept;
  inline Expect<void>
  runVectorPopcntOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void> runVectorSqrtOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename TIn, typename TOut>
  Expect<void>
  runVectorTruncSatOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename TIn, typename TOut>
  Expect<void>
  runVectorConvertOp(Runtime::StackManager &StackMgr) const noexcept;
  inline Expect<void>
  runVectorDemoteOp(Runtime::StackManager &StackMgr) const noexcept;
  inline Expect<void>
  runVectorPromoteOp(Runtime::StackManager &StackMgr) const noexcept;
  inline Expect<void>
  runVectorAnyTrueOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void>
  runVectorAllTrueOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void>
  runVectorBitMaskOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename TIn, typename TOut>
  Expect<void>
  runVectorNarrowOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename TIn, typename TOut>
  Expect<void>
  runVectorExtendLowOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename TIn, typename TOut>
  Expect<void>
  runVectorExtendHighOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename TIn, typename TOut>
  Expect<void>
  runVectorExtAddPairwiseOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename TIn, typename TOut>
  Expect<void>
  runVectorExtMulLowOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename TIn, typename TOut>
  Expect<void>
  runVectorExtMulHighOp(Runtime::StackManager &StackMgr) const noexcept;
  inline Expect<void>
  runVectorQ15MulSatOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void> runVectorShlOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void> runVectorShrOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void> runVectorAddOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void>
  runVectorAddSatOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void> runVectorSubOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void>
  runVectorSubSatOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void> runVectorMulOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void> runVectorDivOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void> runVectorMinOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void> runVectorMaxOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void> runVectorFMinOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void> runVectorFMaxOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void> runVectorAvgrOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void> runVectorCeilOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void> runVectorFloorOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void> runVectorTruncOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void>
  runVectorNearestOp(Runtime::StackManager &StackMgr) const noexcept;
  /// ======= Relaxed SIMD instructions =======
  template <typename T>
  Expect<void> runVectorMAddOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void> runVectorNMAddOp(Runtime::StackManager &StackMgr) const noexcept;
  template <typename T>
  Expect<void>
  runVectorRelaxedLaneselectOp(Runtime::StackManager &StackMgr) const noexcept;
  inline Expect<void> runVectorRelaxedIntegerDotProductOp(
      Runtime::StackManager &StackMgr) const noexcept;
  inline Expect<void> runVectorRelaxedIntegerDotProductOpAdd(
      Runtime::StackManager &StackMgr) const noexcept;
  /// ======= Atomic instructions =======
  Expect<void> runAtomicNotifyOp(Runtime::StackManager &StackMgr,
                                 Runtime::Instance::MemoryInstance &MemInst,
                                 const AST::Instruction &Instr) noexcept;
  Expect<void> runMemoryFenceOp();
  template <typename T>
  TypeT<T> runAtomicWaitOp(Runtime::StackManager &StackMgr,
                           Runtime::Instance::MemoryInstance &MemInst,
                           const AST::Instruction &Instr) noexcept;
  template <typename T, typename I>
  TypeT<T> runAtomicLoadOp(Runtime::StackManager &StackMgr,
                           Runtime::Instance::MemoryInstance &MemInst,
                           const AST::Instruction &Instr) noexcept;
  template <typename T, typename I>
  TypeT<T> runAtomicStoreOp(Runtime::StackManager &StackMgr,
                            Runtime::Instance::MemoryInstance &MemInst,
                            const AST::Instruction &Instr) noexcept;
  template <typename T, typename I>
  TypeT<T> runAtomicAddOp(Runtime::StackManager &StackMgr,
                          Runtime::Instance::MemoryInstance &MemInst,
                          const AST::Instruction &Instr) noexcept;
  template <typename T, typename I>
  TypeT<T> runAtomicSubOp(Runtime::StackManager &StackMgr,
                          Runtime::Instance::MemoryInstance &MemInst,
                          const AST::Instruction &Instr) noexcept;
  template <typename T, typename I>
  TypeT<T> runAtomicOrOp(Runtime::StackManager &StackMgr,
                         Runtime::Instance::MemoryInstance &MemInst,
                         const AST::Instruction &Instr) noexcept;
  template <typename T, typename I>
  TypeT<T> runAtomicAndOp(Runtime::StackManager &StackMgr,
                          Runtime::Instance::MemoryInstance &MemInst,
                          const AST::Instruction &Instr) noexcept;
  template <typename T, typename I>
  TypeT<T> runAtomicXorOp(Runtime::StackManager &StackMgr,
                          Runtime::Instance::MemoryInstance &MemInst,
                          const AST::Instruction &Instr) noexcept;
  template <typename T, typename I>
  TypeT<T> runAtomicExchangeOp(Runtime::StackManager &StackMgr,
                               Runtime::Instance::MemoryInstance &MemInst,
                               const AST::Instruction &Instr) noexcept;
  template <typename T, typename I>
  TypeT<T>
  runAtomicCompareExchangeOp(Runtime::StackManager &StackMgr,
                             Runtime::Instance::MemoryInstance &MemInst,
                             const AST::Instruction &Instr) noexcept;
  /// @}

public:
  /// \name AOT/JIT - Run compiled functions
  /// @{
  Expect<void> proxyTrap(Runtime::StackManager &StackMgr,
                         const uint32_t Code) noexcept;
  // GC cooperative safepoint: park this mutator at a safepoint when a
  // collection has requested a stop-the-world. Called from generated code's
  // loop-back-edge poll (kGCSafepoint intrinsic) so a compute-only compiled
  // loop yields to a concurrent collection instead of hanging its handshake.
  Expect<void> proxyGCSafepoint(Runtime::StackManager &StackMgr) noexcept;
  // Coherent (type, pointer) ref-slot access for compiled code: read/publish a
  // 128-bit managed-ref slot (global.get/set, table.get/set of a reference
  // type) as one atomic transaction, so the marker's relaxed pointer-word load
  // and a concurrent coherent reader never observe a torn pair. Load writes the
  // result to a caller-private buffer; Store shades the overwritten and new
  // references (SATB) before the atomic publish.
  Expect<void> proxyCoherentRefLoad(Runtime::StackManager &StackMgr,
                                    const ValVariant *Slot,
                                    ValVariant *Out) noexcept;
  Expect<void> proxyCoherentRefStore(Runtime::StackManager &StackMgr,
                                     ValVariant *Slot,
                                     const ValVariant *Val) noexcept;
  Expect<void> proxyCall(Runtime::StackManager &StackMgr,
                         const Runtime::Instance::ModuleInstance *ModInst,
                         const uint32_t FuncIdx, const ValVariant *Args,
                         ValVariant *Rets) noexcept;
  Expect<void>
  proxyCallIndirect(Runtime::StackManager &StackMgr,
                    const Runtime::Instance::ModuleInstance *ModInst,
                    const uint32_t TableIdx, const uint32_t FuncTypeIdx,
                    const uint64_t FuncIdx, const ValVariant *Args,
                    ValVariant *Rets) noexcept;
  Expect<void> proxyCallRef(Runtime::StackManager &StackMgr,
                            const Runtime::Instance::ModuleInstance *ModInst,
                            const RefVariant Ref, const ValVariant *Args,
                            ValVariant *Rets) noexcept;
  Expect<RefVariant>
  proxyRefFunc(Runtime::StackManager &StackMgr,
               const Runtime::Instance::ModuleInstance *ModInst,
               const uint32_t FuncIdx) noexcept;
  Expect<RefVariant>
  proxyStructNew(Runtime::StackManager &StackMgr,
                 const Runtime::Instance::ModuleInstance *ModInst,
                 const uint32_t TypeIdx, const ValVariant *Args,
                 const uint32_t ArgSize) noexcept;
  Expect<void> proxyStructGet(Runtime::StackManager &StackMgr,
                              const Runtime::Instance::ModuleInstance *ModInst,
                              const RefVariant Ref, const uint32_t TypeIdx,
                              const uint32_t Off, const bool IsSigned,
                              ValVariant *Ret) noexcept;
  Expect<void> proxyStructSet(Runtime::StackManager &StackMgr,
                              const Runtime::Instance::ModuleInstance *ModInst,
                              const RefVariant Ref, const uint32_t TypeIdx,
                              const uint32_t Off,
                              const ValVariant *Val) noexcept;
  Expect<RefVariant>
  proxyArrayNew(Runtime::StackManager &StackMgr,
                const Runtime::Instance::ModuleInstance *ModInst,
                const uint32_t TypeIdx, const uint32_t Length,
                const ValVariant *Args, const uint32_t ArgSize) noexcept;
  Expect<RefVariant>
  proxyArrayNewData(Runtime::StackManager &StackMgr,
                    const Runtime::Instance::ModuleInstance *ModInst,
                    const uint32_t TypeIdx, const uint32_t DataIdx,
                    const uint32_t Start, const uint32_t Length) noexcept;
  Expect<RefVariant>
  proxyArrayNewElem(Runtime::StackManager &StackMgr,
                    const Runtime::Instance::ModuleInstance *ModInst,
                    const uint32_t TypeIdx, const uint32_t ElemIdx,
                    const uint32_t Start, const uint32_t Length) noexcept;
  Expect<void> proxyArrayGet(Runtime::StackManager &StackMgr,
                             const Runtime::Instance::ModuleInstance *ModInst,
                             const RefVariant Ref, const uint32_t TypeIdx,
                             const uint32_t Idx, const bool IsSigned,
                             ValVariant *Ret) noexcept;
  Expect<void> proxyArraySet(Runtime::StackManager &StackMgr,
                             const Runtime::Instance::ModuleInstance *ModInst,
                             const RefVariant Ref, const uint32_t TypeIdx,
                             const uint32_t Idx,
                             const ValVariant *Val) noexcept;
  Expect<uint32_t> proxyArrayLen(Runtime::StackManager &StackMgr,
                                 const RefVariant Ref) noexcept;
  Expect<void> proxyArrayFill(Runtime::StackManager &StackMgr,
                              const Runtime::Instance::ModuleInstance *ModInst,
                              const RefVariant Ref, const uint32_t TypeIdx,
                              const uint32_t Idx, const uint32_t Cnt,
                              const ValVariant *Val) noexcept;
  Expect<void> proxyArrayCopy(Runtime::StackManager &StackMgr,
                              const Runtime::Instance::ModuleInstance *ModInst,
                              const RefVariant DstRef,
                              const uint32_t DstTypeIdx, const uint32_t DstIdx,
                              const RefVariant SrcRef,
                              const uint32_t SrcTypeIdx, const uint32_t SrcIdx,
                              const uint32_t Cnt) noexcept;
  Expect<void>
  proxyArrayInitData(Runtime::StackManager &StackMgr,
                     const Runtime::Instance::ModuleInstance *ModInst,
                     const RefVariant Ref, const uint32_t TypeIdx,
                     const uint32_t DataIdx, const uint32_t DstIdx,
                     const uint32_t SrcIdx, const uint32_t Cnt) noexcept;
  Expect<void>
  proxyArrayInitElem(Runtime::StackManager &StackMgr,
                     const Runtime::Instance::ModuleInstance *ModInst,
                     const RefVariant Ref, const uint32_t TypeIdx,
                     const uint32_t ElemIdx, const uint32_t DstIdx,
                     const uint32_t SrcIdx, const uint32_t Cnt) noexcept;
  Expect<uint32_t>
  proxyRefTest(Runtime::StackManager &StackMgr,
               const Runtime::Instance::ModuleInstance *ModInst,
               const RefVariant Ref, ValType VTTest) noexcept;
  Expect<RefVariant>
  proxyRefCast(Runtime::StackManager &StackMgr,
               const Runtime::Instance::ModuleInstance *ModInst,
               const RefVariant Ref, ValType VTCast) noexcept;
  Expect<void> proxyTableInit(Runtime::StackManager &StackMgr,
                              const Runtime::Instance::ModuleInstance *ModInst,
                              const uint32_t TableIdx, const uint32_t ElemIdx,
                              const uint64_t DstOff, const uint32_t SrcOff,
                              const uint32_t Len) noexcept;
  Expect<void> proxyElemDrop(Runtime::StackManager &StackMgr,
                             const Runtime::Instance::ModuleInstance *ModInst,
                             const uint32_t ElemIdx) noexcept;
  Expect<void> proxyTableCopy(Runtime::StackManager &StackMgr,
                              const Runtime::Instance::ModuleInstance *ModInst,
                              const uint32_t TableIdxDst,
                              const uint32_t TableIdxSrc, const uint64_t DstOff,
                              const uint64_t SrcOff,
                              const uint64_t Len) noexcept;
  Expect<uint64_t>
  proxyTableGrow(Runtime::StackManager &StackMgr,
                 const Runtime::Instance::ModuleInstance *ModInst,
                 const uint32_t TableIdx, const RefVariant Val,
                 const uint64_t NewSize) noexcept;
  Expect<void> proxyTableFill(Runtime::StackManager &StackMgr,
                              const Runtime::Instance::ModuleInstance *ModInst,
                              const uint32_t TableIdx, const uint64_t Off,
                              const RefVariant Ref,
                              const uint64_t Len) noexcept;
  Expect<uint64_t>
  proxyMemGrow(Runtime::StackManager &StackMgr,
               const Runtime::Instance::ModuleInstance *ModInst,
               const uint32_t MemIdx, const uint64_t NewSize) noexcept;
  Expect<void> proxyMemInit(Runtime::StackManager &StackMgr,
                            const Runtime::Instance::ModuleInstance *ModInst,
                            const uint32_t MemIdx, const uint32_t DataIdx,
                            const uint64_t DstOff, const uint32_t SrcOff,
                            const uint32_t Len) noexcept;
  Expect<void> proxyDataDrop(Runtime::StackManager &StackMgr,
                             const Runtime::Instance::ModuleInstance *ModInst,
                             const uint32_t DataIdx) noexcept;
  Expect<void> proxyMemCopy(Runtime::StackManager &StackMgr,
                            const Runtime::Instance::ModuleInstance *ModInst,
                            const uint32_t DstMemIdx, const uint32_t SrcMemIdx,
                            const uint64_t DstOff, const uint64_t SrcOff,
                            const uint64_t Len) noexcept;
  Expect<void> proxyMemFill(Runtime::StackManager &StackMgr,
                            const Runtime::Instance::ModuleInstance *ModInst,
                            const uint32_t MemIdx, const uint64_t Off,
                            const uint8_t Val, const uint64_t Len) noexcept;
  Expect<uint64_t>
  proxyMemAtomicNotify(Runtime::StackManager &StackMgr,
                       const Runtime::Instance::ModuleInstance *ModInst,
                       const uint32_t MemIdx, const uint64_t Offset,
                       const uint64_t Count) noexcept;
  Expect<uint64_t>
  proxyMemAtomicWait(Runtime::StackManager &StackMgr,
                     const Runtime::Instance::ModuleInstance *ModInst,
                     const uint32_t MemIdx, const uint64_t Offset,
                     const uint64_t Expected, const int64_t Timeout,
                     const uint32_t BitWidth) noexcept;
  Expect<void *> proxyTableGetFuncSymbol(
      Runtime::StackManager &StackMgr,
      const Runtime::Instance::ModuleInstance *ModInst, const uint32_t TableIdx,
      const uint32_t FuncTypeIdx, const uint64_t FuncIdx,
      Runtime::Instance::ModuleInstance::ModuleContext **CalleeCtxOut) noexcept;
  Expect<void *> proxyRefGetFuncSymbol(
      Runtime::StackManager &StackMgr,
      const Runtime::Instance::ModuleInstance *ModInst, const RefVariant Ref,
      Runtime::Instance::ModuleInstance::ModuleContext **CalleeCtxOut) noexcept;
  Expect<void *>
  proxyFuncGetFuncSymbol(Runtime::StackManager &StackMgr,
                         const Runtime::Instance::ModuleInstance *ModInst,
                         const uint32_t FuncIdx) noexcept;
  Expect<void> proxyThrow(Runtime::StackManager &StackMgr,
                          const Runtime::Instance::ModuleInstance *ModInst,
                          const uint32_t TagIdx, const ValVariant *Vals,
                          const uint32_t Num) noexcept;
  Expect<void> proxyThrowRef(Runtime::StackManager &StackMgr,
                             const RefVariant Ref) noexcept;
  Expect<void> proxyCatchPop(Runtime::StackManager &StackMgr,
                             const Runtime::Instance::ModuleInstance *ModInst,
                             ValVariant *Out, const uint32_t PopPayload,
                             const uint32_t NeedRef) noexcept;
  Expect<void> proxyWriteBarrier(Runtime::StackManager &StackMgr,
                                 const ValVariant *Val) noexcept;
  /// @}

  /// Callbacks for compiled modules
  static const Executable::IntrinsicsTable Intrinsics;
  /// Proxy helper template struct
  template <typename FuncPtr> struct ProxyHelper;

private:
  /// Execution context for compiled functions.
  struct ExecutorContext {
    std::atomic_uint64_t *InstrCount;
    uint64_t *CostTable;
    std::atomic_uint64_t *Gas;
    uint64_t GasLimit;
    std::atomic_uint32_t *StopToken;
    void *const *PendingExnTagAddr;
    uint8_t *StackLimit;
    // GC::Controller::ShadowHead* for the calling thread: the stable anchor of
    // its shadow-root chain, into which compiled code spills managed refs held
    // across calls so the collector can scan them.
    void *ShadowHead;
    // Pointer to the GC controller's stop flag (std::atomic<bool>). Generated
    // code polls it at loop back-edges and function entry; when set, it calls
    // the kGCSafepoint intrinsic to park at a cooperative safepoint until the
    // collection releases.
    void *GCStopFlag;
  };

  /// Compiled code reads this struct by field index
  /// (Executable::ExecCtxField) through the mirrored ExecCtx type built in
  /// lib/llvm/compiler/context.cpp. Each check makes sure that a member
  /// directly follows the previous one (after alignment padding), so a member
  /// inserted anywhere fails to compile instead of silently shifting the
  /// indices.
#define WASMEDGE_EXECCTX_ALIGN_UP(Offset, Align)                               \
  (((Offset) + (Align) - 1) / (Align) * (Align))
#define WASMEDGE_EXECCTX_FOLLOWS(Prev, Next)                                   \
  static_assert(                                                               \
      offsetof(ExecutorContext, Next) ==                                       \
      WASMEDGE_EXECCTX_ALIGN_UP(offsetof(ExecutorContext, Prev) +              \
                                    sizeof(ExecutorContext::Prev),             \
                                alignof(decltype(ExecutorContext::Next))))
  static_assert(offsetof(ExecutorContext, InstrCount) == 0);
  WASMEDGE_EXECCTX_FOLLOWS(InstrCount, CostTable);
  WASMEDGE_EXECCTX_FOLLOWS(CostTable, Gas);
  WASMEDGE_EXECCTX_FOLLOWS(Gas, GasLimit);
  WASMEDGE_EXECCTX_FOLLOWS(GasLimit, StopToken);
  WASMEDGE_EXECCTX_FOLLOWS(StopToken, PendingExnTagAddr);
  WASMEDGE_EXECCTX_FOLLOWS(PendingExnTagAddr, StackLimit);
  WASMEDGE_EXECCTX_FOLLOWS(StackLimit, ShadowHead);
  WASMEDGE_EXECCTX_FOLLOWS(ShadowHead, GCStopFlag);
  static_assert(
      sizeof(ExecutorContext) ==
          WASMEDGE_EXECCTX_ALIGN_UP(offsetof(ExecutorContext, GCStopFlag) +
                                        sizeof(ExecutorContext::GCStopFlag),
                                    alignof(ExecutorContext)),
      "GCStopFlag must be the last member");
#undef WASMEDGE_EXECCTX_FOLLOWS
#undef WASMEDGE_EXECCTX_ALIGN_UP

  /// Restores thread local VM reference after overwriting it.
  struct SavedThreadLocal {
    SavedThreadLocal(Executor &Ex, Runtime::StackManager &StackMgr,
                     [[maybe_unused]] const Runtime::Instance::FunctionInstance
                         &Func) noexcept;

    SavedThreadLocal(const SavedThreadLocal &) = delete;
    SavedThreadLocal(SavedThreadLocal &&) = delete;

    ~SavedThreadLocal() noexcept;

    Executor *SavedThis;
    Runtime::StackManager *SavedCurrentStack;
    ExecutorContext SavedExecutionContext;
  };

  /// Pending exception passing across the compiled and the native-entered
  /// frames. A non-null tag means pending; the exception instance keeps the
  /// throw_ref identity.
  struct PendingExnStruct {
    /// Tag instance of the pending exception. Null when no exception is
    /// pending.
    Runtime::Instance::TagInstance *TagInst = nullptr;
    /// Exception instance identity. Null for a fresh throw; set on rethrowing
    /// to keep the exnref identity.
    const Runtime::Instance::ExceptionInstance *Inst = nullptr;

    /// Getter of the payload values. Read only by the owning thread.
    const std::vector<ValVariant> &getPayload() const noexcept {
      return Payload.Vals;
    }

    /// The payload as this thread's GC aux-root set (see pendingExnRoots).
    GC::AuxRoots &payloadRoots() noexcept { return Payload; }

    /// Set the payload values. The payload is this thread's GC aux root while
    /// the exception propagates (see pendingExnRoots), and every scan of it --
    /// by any controller this thread is registered with -- runs under the
    /// payload's own mutex, so an assignment that may reallocate the buffer
    /// takes that same mutex, or a concurrent root scan could iterate freed
    /// storage.
    void setPayload(Span<const ValVariant> Vals) noexcept {
      std::lock_guard<std::mutex> Lock(Payload.Mtx);
      Payload.Vals.assign(Vals.begin(), Vals.end());
    }

    /// Consume the pending record: no exception is pending afterwards. Empties
    /// the payload under its mutex, but keeps the storage itself -- it stays
    /// published as this thread's aux root for the whole thread lifetime, so it
    /// must never be destroyed or swapped out (which assigning a fresh
    /// PendingExnStruct would do).
    void clear() noexcept {
      TagInst = nullptr;
      Inst = nullptr;
      std::lock_guard<std::mutex> Lock(Payload.Mtx);
      Payload.Vals.clear();
    }

  private:
    GC::AuxRoots Payload;
  };

  /// Pointer to current object.
  static thread_local Executor *This;
  /// Stack passed into compiled functions
  static thread_local Runtime::StackManager *CurrentStack;
  /// Execution context for compiled functions
  static thread_local ExecutorContext ExecutionContext;
  /// Pending exception for compiled functions
  static thread_local PendingExnStruct PendingExn;
  /// Record stack trace on error
  static thread_local std::array<StackTraceEntry, 256> StackTrace;
  static thread_local size_t StackTraceSize;

  /// WasmEdge configuration
  const Configure Conf;
  /// Cached Conf.hasProposal(Proposal::GC). enterFunction consults this on
  /// every compiled call, so keep it a plain load rather than a proposal-set
  /// lookup.
  const bool GCEnabled;
  /// Executor statistics
  Statistics::Statistics *Stat;
  /// Stop execution
  std::atomic_uint32_t StopToken = 0;
  /// Memory instance this Executor is currently waiting on (for stop()).
  std::atomic<Runtime::Instance::MemoryInstance *> WaitingMemory = nullptr;
  /// Executor Host Function Handler
  HostFuncHandler HostFuncHelper = {};
  /// Test-only pause hook; see setPreHostCallHook. Empty in production.
  std::function<void()> PreHostCallHook;
  /// Callback for lazy function compilation
  std::function<Expect<void>(const Runtime::Instance::FunctionInstance *)>
      LazyCompilationHandler;

  /// Helper function for triggering lazy compilation.
  /// XXX: Calling checkLazyCompilation in one thread while another thread calls
  /// unsafeUpgradeToCompiled on the same FuncInst could result in a race
  /// condition if checking FuncInst->isCompiledFunction() directly here. As a
  /// temporary workaround, checks for compilation state are deferred to the
  /// LazyCompilationHandler, which must serialize them against compiled-state
  /// upgrades (the lazy JIT engine does so under its internal lock).
  Expect<void> checkLazyCompilation(
      const Runtime::Instance::FunctionInstance *FuncInst) const noexcept {
    if (unlikely(LazyCompilationHandler != nullptr)) {
      return LazyCompilationHandler(FuncInst);
    }
    return {};
  }

  /// GC protocol controller (owns the GC allocator).
  GC::Controller Controller;
};

} // namespace Executor
} // namespace WasmEdge

#include "engine/atomic.ipp"
#include "engine/binary_numeric.ipp"
#include "engine/cast_numeric.ipp"
#include "engine/memory.ipp"
#include "engine/relation_numeric.ipp"
#include "engine/unary_numeric.ipp"
