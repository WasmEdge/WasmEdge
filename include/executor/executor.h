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

#include "ast/module.h"
#include "common/async.h"
#include "common/configure.h"
#include "common/defines.h"
#include "common/errcode.h"
#include "common/statistics.h"
#include "common/types.h"
#include "executor/producer.h"
#include "executor/stopstate.h"
#include "gc/controller.h"
#include "runtime/callingframe.h"
#include "runtime/instance/module.h"
#include "runtime/matcher.h"
#include "runtime/stackmgr.h"
#include "runtime/storemgr.h"
#include "system/dispatch.h"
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
#include <vector>

namespace WasmEdge {
namespace Executor {

namespace Component {
class CanonFunction;
} // namespace Component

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
  using Hook = std::shared_ptr<const std::function<void(void *)>>;

  void setPreHost(void *HostData, std::function<void(void *)> HostFunc) {
    set(PreHost, HostData, std::move(HostFunc));
  }
  void setPostHost(void *HostData, std::function<void(void *)> HostFunc) {
    set(PostHost, HostData, std::move(HostFunc));
  }
  void invokePreHostFunc() const { invoke(PreHost); }
  void invokePostHostFunc() const { invoke(PostHost); }

private:
  struct Entry {
    Hook Func;
    void *Data = nullptr;
  };
  struct Slot {
    Entry Current;
    /// Whether `Current` has a hook, so that a call without one takes no lock.
    std::atomic<bool> IsSet = false;
  };

  // No code of a hook runs with the mutex held, its copy constructor and its
  // destructor included.
  void set(Slot &S, void *HostData, std::function<void(void *)> HostFunc) {
    Entry Other;
    if (HostFunc) {
      Other.Func =
          std::make_shared<std::function<void(void *)>>(std::move(HostFunc));
    }
    Other.Data = HostData;
    std::unique_lock Lock(Mutex);
    S.IsSet.store(Other.Func != nullptr, std::memory_order_relaxed);
    std::swap(S.Current, Other);
    Lock.unlock();
  }
  void invoke(const Slot &S) const {
    if (!S.IsSet.load(std::memory_order_relaxed)) {
      return;
    }
    Entry Snapshot;
    {
      std::shared_lock Lock(Mutex);
      Snapshot = S.Current;
    }
    if (Snapshot.Func) {
      auto Func = *Snapshot.Func;
      Func(Snapshot.Data);
    }
  }

  Slot PreHost;
  Slot PostHost;
  mutable std::shared_mutex Mutex;
};

struct AsyncCall;

/// Executor flow control class.
class Executor {
public:
  Executor(const Configure &Conf, Statistics::Statistics *S = nullptr) noexcept
      : Conf(Conf) {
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
  }
  /// Stops the calls of the executor and waits for the end of each async call.
  /// So it also waits for a host function of such a call, and for a call that
  /// the host function made in another executor, until a stop of that one. Each
  /// later launch fails with Interrupted.
  ///
  /// The process aborts if the calling thread runs the finalizer of a module,
  /// or a host function that this executor runs, also through another executor.
  /// The end of an executor with async calls in a host function that a VM runs
  /// is not supported, and a debug build asserts.
  ///
  /// Then it releases the references that the host retained.
  ~Executor() noexcept {
    Prod.beginTeardown();
    releaseAllRefs();
  }

  /// Getter for configuration.
  const Configure &getConfigure() const { return Conf; }

  /// Resolve the imports of a core module by module name. A null value means
  /// that no module has the name. An error means that the module exists but
  /// cannot be imported.
  using CoreModuleFinder =
      std::function<Expect<const Runtime::Instance::ModuleInstance *>(
          std::string_view)>;

  /// Instantiate a WASM Module as an anonymous module instance. `Stop` is the
  /// stop state of the async call that instantiates the module, or null.
  Expect<std::unique_ptr<Runtime::Instance::ModuleInstance>>
  instantiateModule(Runtime::StoreManager &StoreMgr, const AST::Module &Mod,
                    StopState *Stop = nullptr);

  /// Instantiate the sections of a core module into a caller-owned instance.
  /// `Stop` is the stop state of the call that instantiates the module, or
  /// null.
  Expect<void> instantiateModule(const CoreModuleFinder &ModuleFinder,
                                 Runtime::Instance::ModuleInstance &ModInst,
                                 const AST::Module &Mod,
                                 StopState *Stop = nullptr);

  /// Instantiate and register a WASM module as a named module instance. A
  /// success writes the id of the registration to `Id` if it is not null, also
  /// in the two functions below.
  Expect<std::unique_ptr<Runtime::Instance::ModuleInstance>>
  registerModule(Runtime::StoreManager &StoreMgr, const AST::Module &Mod,
                 std::string_view Name, Runtime::RegistrationId *Id = nullptr);

  /// Register an instantiated module as a named module instance.
  Expect<void> registerModule(Runtime::StoreManager &StoreMgr,
                              const Runtime::Instance::ModuleInstance &ModInst,
                              Runtime::RegistrationId *Id = nullptr);

  /// Register an instantiated module under the given alias name.
  Expect<void> registerModule(Runtime::StoreManager &StoreMgr,
                              const Runtime::Instance::ModuleInstance &ModInst,
                              std::string_view Name,
                              Runtime::RegistrationId *Id = nullptr);

  /// Register a host function which will be invoked before calling a
  /// host function. Each call runs its own copy of `HostFunc`. The last copy
  /// can end on any thread that runs Wasm, so each such thread can destroy the
  /// captured state. That destructor can set a hook again.
  Expect<void> registerPreHostFunction(void *HostData,
                                       std::function<void(void *)> HostFunc);

  /// Register a host function which will be invoked after calling a
  /// host function, also after one that failed. The rules of `HostFunc` are
  /// those of registerPreHostFunction.
  Expect<void> registerPostHostFunction(void *HostData,
                                        std::function<void(void *)> HostFunc);

  /// Register a callback for lazy function compilation
  void registerLazyCompilationCallback(
      std::function<Expect<void>(const Runtime::Instance::FunctionInstance *)>
          Callback) {
    LazyCompilationHandler = std::move(Callback);
  }

  /// Invoke a WASM function by function instance. `Call` is the async call that
  /// invokes the function, or null. It reserved the roots of the results. With
  /// no async call, the executor retains each struct, array, exception, and
  /// function in the returned vector, also one of the type externref, until the
  /// caller releases it. The vector has only the first `MaxResults` results.
  /// The call discards the others and never retains them, so the caller gets no
  /// such reference without a root. If `Task` is not null, the call runs on
  /// this component thread and stops with the stop state that the thread has at
  /// the time.
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  invoke(const Runtime::Instance::FunctionInstance *FuncInst,
         Span<const ValVariant> Params, Span<const ValType> ParamTypes,
         AsyncCall *Call = nullptr,
         const Runtime::Component::Thread *Task = nullptr,
         uint32_t MaxResults = UINT32_MAX);

  // The executor retains a struct, an array, an exception, or a function with a
  // host root, which it owns until a release. Each retention makes one root. A
  // null reference, an i31, and the box of a host pointer get no root. The
  // callers of the functions below hold no leaf lock and no lock of the
  // collector. In this version, an exception reference is valid only while the
  // module instance that first caught the exception exists. If that instance is
  // not the one of the tag, a retention does not keep it.

  /// End one root of this executor on the object of `Ref`. Returns false and
  /// does nothing if there is none, so a second release or a value that this
  /// executor did not retain is no error. Compares only the reference word and
  /// reads no object. So `Ref` can be stale. It has the word of a live object
  /// only after the generations of its block wrap, and then it can end the root
  /// of that object. To release a value that this executor did not retain is an
  /// error of the caller.
  ///
  /// In a host function, the object stays alive until the function returns.
  bool releaseRef(const RefVariant &Ref) noexcept;
  /// Release each reference, and return the number of the roots that ended.
  uint32_t releaseRefs(Span<const RefVariant> Refs) noexcept;
  /// End all roots of this executor, like a release of each.
  void releaseAllRefs() noexcept;

  /// Read a global or a table entry and retain the reference. No other thread
  /// can free the object between the two. A failure retains nothing.
  Expect<ValVariant>
  getValueRetained(const Runtime::Instance::GlobalInstance &Glob) noexcept;
  Expect<RefVariant> getRefRetained(const Runtime::Instance::TableInstance &Tab,
                                    uint64_t Idx) noexcept;
  /// Retain each reference. The caller keeps the objects alive until the call
  /// returns. A failure retains nothing.
  Expect<void> retainRefs(Span<const RefVariant> Refs) noexcept;

  /// Module-qualified stack trace of the most recent failed invocation on this
  /// thread. Valid right after an invocation returns an error, else stale.
  static Span<const StackTraceEntry> getRecordedStackTrace() noexcept {
    return Span<const StackTraceEntry>{StackTrace}.first(StackTraceSize);
  }

  /// Asynchronous invoke a WASM function by function instance. A launch that
  /// fails gives a ready handle with the error. A cancel of the handle stops
  /// only this call, and not a nested invocation that a host function in it
  /// makes, also on this executor. `stop` reaches a nested one on this
  /// executor.
  ///
  /// The worker holds the module of the function until it ended, so `terminate`
  /// can release the module at any time after the launch. A module that is
  /// destroyed in another way must outlive the worker, which can end later than
  /// the handle gets ready. The destructor of the executor waits for the
  /// worker.
  ///
  /// The launch waits for the end of a cleanup in progress of the VM that has
  /// this executor. The handle has the error WrongVMWorkflow instead if the
  /// calling thread runs the finalizer of a module, holds the lock of a VM, or
  /// is in a call of the same executor.
  Async<Expect<std::vector<std::pair<ValVariant, ValType>>>>
  asyncInvoke(const Runtime::Instance::FunctionInstance *FuncInst,
              Span<const ValVariant> Params, Span<const ValType> ParamTypes);

  /// Stop each invocation that started before the call, and no later one. A
  /// nested invocation of another executor in one of them runs until it
  /// returns, and then the outer one stops.
  ///
  /// Compiled code sees a stop only if it was compiled with the interruptible
  /// option.
  void stop() noexcept { Prod.raiseStop(); }

  Producer &getProducer() noexcept { return Prod; }

private:
  friend struct WasmEdge::LayoutDigest;
  friend class Component::CanonFunction;

  /// Run Wasm bytecode expression for initialization.
  Expect<void> runExpression(Runtime::StackManager &StackMgr,
                             const AST::InstrBuf &Instrs);

  /// Run Wasm function.
  Expect<void> runFunction(Runtime::StackManager &StackMgr,
                           const Runtime::Instance::FunctionInstance &Func,
                           Span<const ValVariant> Params);

  /// Execute instructions.
  Expect<void> execute(Runtime::StackManager &StackMgr,
                       const AST::Instruction Start,
                       const AST::Instruction End);

  /// \name Functions for instantiation.
  /// @{
  /// Instantiation of Module Instance. With a name, it also registers the
  /// module, and writes the id of the registration to `Id` if it is not null.
  Expect<std::unique_ptr<Runtime::Instance::ModuleInstance>>
  instantiate(Runtime::StoreManager &StoreMgr, const AST::Module &Mod,
              std::optional<std::string_view> Name = std::nullopt,
              StopState *Stop = nullptr, Runtime::RegistrationId *Id = nullptr);

  /// Instantiation of Imports.
  Expect<void> instantiate(const CoreModuleFinder &ModuleFinder,
                           Runtime::Instance::ModuleInstance &ModInst,
                           const AST::ImportSection &ImportSec);

  /// Instantiation of Function Instances.
  Expect<void> instantiate(Runtime::Instance::ModuleInstance &ModInst,
                           const AST::FunctionSection &FuncSec,
                           const AST::CodeSection &CodeSec);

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

  /// \name Helper Functions for block controls.
  /// @{
  /// Helper function for calling functions. Return the continuation iterator.
  /// Set `IsNativeEntry` when entering from the native code.
  Expect<AST::Instruction> enterFunction(
      Runtime::StackManager &StackMgr,
      const Runtime::Instance::FunctionInstance &Func,
      const AST::Instruction RetIt, bool IsTailCall = false,
      bool IsNativeEntry = false,
      const Runtime::Instance::ModuleInstance *CallerModInst = nullptr);

  /// Run the host function of the top frame with its hooks in a NativeScope,
  /// and push its results. `Caller` is the module of the calling frame, and
  /// `Rets` is the buffer for the results. Pushes nothing on an error.
  Expect<void>
  runHostFunctionNative(Runtime::StackManager &StackMgr,
                        const Runtime::Instance::FunctionInstance &Func,
                        const Runtime::Instance::ModuleInstance *Caller,
                        Span<ValVariant> Args, Span<ValVariant> Rets);

  /// Helper function for branching to label from the `From` instruction.
  Expect<AST::Instruction>
  branchToLabel(Runtime::StackManager &StackMgr,
                const AST::Instruction::JumpDescriptor &JumpDesc,
                AST::Instruction From) noexcept;

  /// Helper function for throwing an exception. Pass the heap offset of the
  /// exception instance on `throw_ref` to reuse it and preserve exnref
  /// identity.
  Expect<AST::Instruction>
  throwException(Runtime::StackManager &StackMgr,
                 Runtime::Instance::TagInstance &TagInst, AST::Instruction PC,
                 uint64_t ExnOffset = 0) noexcept;
  /// @}

  /// \name Helper Function for checking memory offset boundary.
  /// @{
  Expect<void>
  checkOffsetOverflow(const Runtime::Instance::MemoryInstance &MemInst,
                      const AST::Instruction Instr, const uint64_t Val,
                      const uint64_t Size) const noexcept;
  /// @}

  /// \name Helper Functions for GC instructions.
  /// @{
  Expect<RefVariant> structNew(const Runtime::Instance::ModuleInstance *ModInst,
                               const uint32_t TypeIdx,
                               Span<const ValVariant> Args = {}) const noexcept;
  Expect<ValVariant> structGet(const Runtime::Instance::ModuleInstance *ModInst,
                               const RefVariant Ref, const uint32_t TypeIdx,
                               const uint32_t Off,
                               const bool IsSigned = false) const noexcept;
  Expect<void> structSet(const Runtime::Instance::ModuleInstance *ModInst,
                         const RefVariant Ref, const ValVariant Val,
                         const uint32_t TypeIdx,
                         const uint32_t Off) const noexcept;
  /// Initialization of the elements of a new array. `Default` takes no
  /// operand, `Repeat` takes one operand for all the elements, and `Fixed`
  /// takes one operand for each element.
  enum class ArrayInit : uint8_t { Default, Repeat, Fixed };
  Expect<RefVariant> arrayNew(const Runtime::Instance::ModuleInstance *ModInst,
                              const uint32_t TypeIdx, const uint32_t Length,
                              const ArrayInit Init,
                              Span<const ValVariant> Args) const noexcept;
  Expect<uint32_t> arrayLen(const RefVariant &Ref) const noexcept;
  Expect<RefVariant>
  arrayNewData(const Runtime::Instance::ModuleInstance *ModInst,
               const uint32_t TypeIdx, const uint32_t DataIdx,
               const uint32_t Start, const uint32_t Length) const noexcept;
  Expect<RefVariant>
  arrayNewElem(const Runtime::Instance::ModuleInstance *ModInst,
               const uint32_t TypeIdx, const uint32_t ElemIdx,
               const uint32_t Start, const uint32_t Length) const noexcept;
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
  /// `Stop` is the stop state of the invocation that waits.
  template <typename T>
  Expect<uint64_t> atomicWait(Runtime::Instance::MemoryInstance &MemInst,
                              uint64_t Address, EndianValue<T> Expected,
                              int64_t Timeout, StopState &Stop) noexcept;
  Expect<uint64_t> atomicNotify(Runtime::Instance::MemoryInstance &MemInst,
                                uint64_t Address, uint64_t Count) noexcept;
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

  /// Copy `Len` entries of a segment, or all if it has no value, to a table or
  /// a memory. Checks the destination first. Writes nothing on failure.
  static Expect<void>
  tableInit(Runtime::Instance::TableInstance &TabInst,
            const Runtime::Instance::ElementInstance &ElemInst,
            const uint64_t Dst, const uint64_t Src,
            const std::optional<uint64_t> Len) noexcept;
  static Expect<void>
  memoryInit(Runtime::Instance::MemoryInstance &MemInst,
             const Runtime::Instance::DataInstance &DataInst,
             const uint64_t Dst, const uint64_t Src,
             const std::optional<uint64_t> Len) noexcept;

  /// Helper function for converting into bottom abstract heap type.
  TypeCode toBottomType(const Runtime::Instance::ModuleInstance *ModInst,
                        const ValType &Type) const;

  /// Helper function for pushing the values of a buffer to the stack. The
  /// writer of the buffer can leave the bytes after a value dirty.
  static void pushValues(Runtime::StackManager &StackMgr,
                         Span<const ValVariant> Vals,
                         Span<const ValType> Types) noexcept;

  /// Helper function for pushing an address or a size of the type `AddrType`.
  static void pushAddr(Runtime::StackManager &StackMgr, const uint64_t Addr,
                       const AddressType AddrType) noexcept;

  /// Helper function for getting the checked data slot of a struct or array
  /// reference of the kind `Kind`.
  Expect<Runtime::RefHeap::DataView>
  getDataView(const RefVariant &Ref,
              const Runtime::HeapKind Kind) const noexcept;

  /// Same as above, but the type of the object must also be the defined type
  /// `TypeIdx` or a subtype of it.
  Expect<Runtime::RefHeap::DataView>
  getDataView(const Runtime::Instance::ModuleInstance *ModInst,
              const RefVariant &Ref, const Runtime::HeapKind Kind,
              const uint32_t TypeIdx) const noexcept;

  /// A field of a struct: its storage type and its checked address.
  struct StructField {
    const ValType &Type;
    uint8_t *Addr;
  };
  /// Helper function for getting the field `Off` of the struct reference
  /// `Ref` of the defined type `TypeIdx`.
  Expect<StructField>
  getStructField(const Runtime::Instance::ModuleInstance *ModInst,
                 const RefVariant &Ref, const uint32_t TypeIdx,
                 const uint32_t Off) const noexcept;
  /// @}

  /// \name Interpreter - Run instructions functions
  /// @{
  /// ======= Control instructions =======
  /// The control instruction handlers return the continuation.
  Expect<AST::Instruction> runIfElseOp(Runtime::StackManager &StackMgr,
                                       const AST::Instruction Instr,
                                       AST::Instruction PC) noexcept;
  Expect<AST::Instruction> runThrowOp(Runtime::StackManager &StackMgr,
                                      const AST::Instruction Instr,
                                      AST::Instruction PC) noexcept;
  Expect<AST::Instruction> runThrowRefOp(Runtime::StackManager &StackMgr,
                                         const AST::Instruction Instr,
                                         AST::Instruction PC) noexcept;
  Expect<AST::Instruction> runBrOp(Runtime::StackManager &StackMgr,
                                   const AST::Instruction Instr) noexcept;
  Expect<AST::Instruction> runBrIfOp(Runtime::StackManager &StackMgr,
                                     const AST::Instruction Instr,
                                     AST::Instruction PC) noexcept;
  Expect<AST::Instruction> runBrOnNullOp(Runtime::StackManager &StackMgr,
                                         const AST::Instruction Instr,
                                         AST::Instruction PC) noexcept;
  Expect<AST::Instruction> runBrOnNonNullOp(Runtime::StackManager &StackMgr,
                                            const AST::Instruction Instr,
                                            AST::Instruction PC) noexcept;
  Expect<AST::Instruction> runBrTableOp(Runtime::StackManager &StackMgr,
                                        const AST::Instruction Instr) noexcept;
  Expect<AST::Instruction> runBrOnCastOp(Runtime::StackManager &StackMgr,
                                         const AST::Instruction Instr,
                                         AST::Instruction PC,
                                         bool IsReverse = false) noexcept;
  Expect<AST::Instruction>
  runReturnOp(Runtime::StackManager &StackMgr) noexcept;
  Expect<AST::Instruction> runCallOp(Runtime::StackManager &StackMgr,
                                     const AST::Instruction Instr,
                                     AST::Instruction PC,
                                     bool IsTailCall = false) noexcept;
  Expect<AST::Instruction> runCallRefOp(Runtime::StackManager &StackMgr,
                                        const AST::Instruction Instr,
                                        AST::Instruction PC,
                                        bool IsTailCall = false) noexcept;
  Expect<AST::Instruction> runCallIndirectOp(Runtime::StackManager &StackMgr,
                                             const AST::Instruction Instr,
                                             AST::Instruction PC,
                                             bool IsTailCall = false) noexcept;
  Expect<void> runTryTableOp(Runtime::StackManager &StackMgr,
                             const AST::Instruction Instr) noexcept;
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
  Expect<void> runRefNullOp(Runtime::StackManager &StackMgr) const noexcept;
  Expect<void> runRefIsNullOp(Runtime::StackManager &StackMgr) const noexcept;
  Expect<void> runRefFuncOp(Runtime::StackManager &StackMgr,
                            uint32_t Idx) const noexcept;
  Expect<void> runRefEqOp(Runtime::StackManager &StackMgr) const noexcept;
  Expect<void> runRefAsNonNullOp(Runtime::StackManager &StackMgr,
                                 const AST::Instruction Instr) const noexcept;
  Expect<void> runStructNewOp(Runtime::StackManager &StackMgr,
                              const uint32_t TypeIdx,
                              const AST::Instruction Instr,
                              const bool IsDefault = false) const noexcept;
  Expect<void> runStructGetOp(Runtime::StackManager &StackMgr,
                              const uint32_t TypeIdx, const uint32_t Off,
                              const AST::Instruction Instr,
                              const bool IsSigned = false) const noexcept;
  Expect<void> runStructSetOp(Runtime::StackManager &StackMgr,
                              const uint32_t TypeIdx, const uint32_t Off,
                              const AST::Instruction Instr) const noexcept;
  Expect<void> runArrayNewOp(Runtime::StackManager &StackMgr,
                             const uint32_t TypeIdx, const ArrayInit Init,
                             uint32_t Length,
                             const AST::Instruction Instr) const noexcept;
  Expect<void> runArrayNewDataOp(Runtime::StackManager &StackMgr,
                                 const uint32_t TypeIdx, const uint32_t DataIdx,
                                 const AST::Instruction Instr) const noexcept;
  Expect<void> runArrayNewElemOp(Runtime::StackManager &StackMgr,
                                 const uint32_t TypeIdx, const uint32_t ElemIdx,
                                 const AST::Instruction Instr) const noexcept;
  Expect<void> runArrayGetOp(Runtime::StackManager &StackMgr,
                             const uint32_t TypeIdx,
                             const AST::Instruction Instr,
                             const bool IsSigned = false) const noexcept;
  Expect<void> runArraySetOp(Runtime::StackManager &StackMgr,
                             const uint32_t TypeIdx,
                             const AST::Instruction Instr) const noexcept;
  Expect<void> runArrayLenOp(Runtime::StackManager &StackMgr,
                             const AST::Instruction Instr) const noexcept;
  Expect<void> runArrayFillOp(Runtime::StackManager &StackMgr,
                              const uint32_t TypeIdx,
                              const AST::Instruction Instr) const noexcept;
  Expect<void> runArrayCopyOp(Runtime::StackManager &StackMgr,
                              const uint32_t DstTypeIdx,
                              const uint32_t SrcTypeIdx,
                              const AST::Instruction Instr) const noexcept;
  Expect<void> runArrayInitDataOp(Runtime::StackManager &StackMgr,
                                  const uint32_t TypeIdx,
                                  const uint32_t DataIdx,
                                  const AST::Instruction Instr) const noexcept;
  Expect<void> runArrayInitElemOp(Runtime::StackManager &StackMgr,
                                  const uint32_t TypeIdx,
                                  const uint32_t ElemIdx,
                                  const AST::Instruction Instr) const noexcept;
  Expect<void> runRefTestOp(Runtime::StackManager &StackMgr,
                            const AST::Instruction Instr,
                            const bool IsCast = false) const noexcept;
  Expect<void> runRefI31Op(Runtime::StackManager &StackMgr) const noexcept;
  Expect<void> runI31GetOp(Runtime::StackManager &StackMgr,
                           const AST::Instruction Instr,
                           const bool IsSigned = false) const noexcept;
  /// ======= Table instructions =======
  Expect<void> runTableGetOp(Runtime::StackManager &StackMgr,
                             Runtime::Instance::TableInstance &TabInst,
                             const AST::Instruction Instr);
  Expect<void> runTableSetOp(Runtime::StackManager &StackMgr,
                             Runtime::Instance::TableInstance &TabInst,
                             const AST::Instruction Instr);
  Expect<void> runTableInitOp(Runtime::StackManager &StackMgr,
                              Runtime::Instance::TableInstance &TabInst,
                              Runtime::Instance::ElementInstance &ElemInst,
                              const AST::Instruction Instr);
  Expect<void> runElemDropOp(Runtime::Instance::ElementInstance &ElemInst);
  Expect<void> runTableCopyOp(Runtime::StackManager &StackMgr,
                              Runtime::Instance::TableInstance &TabInstDst,
                              Runtime::Instance::TableInstance &TabInstSrc,
                              const AST::Instruction Instr);
  Expect<void> runTableGrowOp(Runtime::StackManager &StackMgr,
                              Runtime::Instance::TableInstance &TabInst);
  Expect<void> runTableSizeOp(Runtime::StackManager &StackMgr,
                              Runtime::Instance::TableInstance &TabInst);
  Expect<void> runTableFillOp(Runtime::StackManager &StackMgr,
                              Runtime::Instance::TableInstance &TabInst,
                              const AST::Instruction Instr);
  /// ======= Memory instructions =======
  template <typename T, uint32_t BitWidth = sizeof(T) * 8>
  TypeT<T> runLoadOp(Runtime::StackManager &StackMgr,
                     Runtime::Instance::MemoryInstance &MemInst,
                     const AST::Instruction Instr);
  template <typename T, uint32_t BitWidth = sizeof(T) * 8>
  TypeN<T> runStoreOp(Runtime::StackManager &StackMgr,
                      Runtime::Instance::MemoryInstance &MemInst,
                      const AST::Instruction Instr);
  Expect<void> runMemorySizeOp(Runtime::StackManager &StackMgr,
                               Runtime::Instance::MemoryInstance &MemInst);
  Expect<void> runMemoryGrowOp(Runtime::StackManager &StackMgr,
                               Runtime::Instance::MemoryInstance &MemInst);
  Expect<void> runMemoryInitOp(Runtime::StackManager &StackMgr,
                               Runtime::Instance::MemoryInstance &MemInst,
                               Runtime::Instance::DataInstance &DataInst,
                               const AST::Instruction Instr);
  Expect<void> runDataDropOp(Runtime::Instance::DataInstance &DataInst);
  Expect<void> runMemoryCopyOp(Runtime::StackManager &StackMgr,
                               Runtime::Instance::MemoryInstance &MemInstDst,
                               Runtime::Instance::MemoryInstance &MemInstSrc,
                               const AST::Instruction Instr);
  Expect<void> runMemoryFillOp(Runtime::StackManager &StackMgr,
                               Runtime::Instance::MemoryInstance &MemInst,
                               const AST::Instruction Instr);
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
                    const AST::Instruction Instr) const noexcept;
  template <typename T>
  TypeI<T> runRemOp(Runtime::StackManager &StackMgr,
                    const AST::Instruction Instr) const noexcept;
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
                                  const AST::Instruction Instr) const noexcept;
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
                               const AST::Instruction Instr);
  template <typename T>
  Expect<void> runLoadSplatOp(Runtime::StackManager &StackMgr,
                              Runtime::Instance::MemoryInstance &MemInst,
                              const AST::Instruction Instr);
  template <typename T>
  Expect<void> runLoadLaneOp(Runtime::StackManager &StackMgr,
                             Runtime::Instance::MemoryInstance &MemInst,
                             const AST::Instruction Instr);
  template <typename T>
  Expect<void> runStoreLaneOp(Runtime::StackManager &StackMgr,
                              Runtime::Instance::MemoryInstance &MemInst,
                              const AST::Instruction Instr);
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
                                 const AST::Instruction Instr) noexcept;
  Expect<void> runMemoryFenceOp();
  template <typename T>
  TypeT<T> runAtomicWaitOp(Runtime::StackManager &StackMgr,
                           Runtime::Instance::MemoryInstance &MemInst,
                           const AST::Instruction Instr) noexcept;
  template <typename T, typename I>
  TypeT<T> runAtomicLoadOp(Runtime::StackManager &StackMgr,
                           Runtime::Instance::MemoryInstance &MemInst,
                           const AST::Instruction Instr) noexcept;
  template <typename T, typename I>
  TypeT<T> runAtomicStoreOp(Runtime::StackManager &StackMgr,
                            Runtime::Instance::MemoryInstance &MemInst,
                            const AST::Instruction Instr) noexcept;
  template <typename T, typename I>
  TypeT<T> runAtomicAddOp(Runtime::StackManager &StackMgr,
                          Runtime::Instance::MemoryInstance &MemInst,
                          const AST::Instruction Instr) noexcept;
  template <typename T, typename I>
  TypeT<T> runAtomicSubOp(Runtime::StackManager &StackMgr,
                          Runtime::Instance::MemoryInstance &MemInst,
                          const AST::Instruction Instr) noexcept;
  template <typename T, typename I>
  TypeT<T> runAtomicOrOp(Runtime::StackManager &StackMgr,
                         Runtime::Instance::MemoryInstance &MemInst,
                         const AST::Instruction Instr) noexcept;
  template <typename T, typename I>
  TypeT<T> runAtomicAndOp(Runtime::StackManager &StackMgr,
                          Runtime::Instance::MemoryInstance &MemInst,
                          const AST::Instruction Instr) noexcept;
  template <typename T, typename I>
  TypeT<T> runAtomicXorOp(Runtime::StackManager &StackMgr,
                          Runtime::Instance::MemoryInstance &MemInst,
                          const AST::Instruction Instr) noexcept;
  template <typename T, typename I>
  TypeT<T> runAtomicExchangeOp(Runtime::StackManager &StackMgr,
                               Runtime::Instance::MemoryInstance &MemInst,
                               const AST::Instruction Instr) noexcept;
  template <typename T, typename I>
  TypeT<T>
  runAtomicCompareExchangeOp(Runtime::StackManager &StackMgr,
                             Runtime::Instance::MemoryInstance &MemInst,
                             const AST::Instruction Instr) noexcept;
  /// @}

public:
  /// \name AOT/JIT - Run compiled functions
  /// @{
  Expect<void> proxyTrap(Runtime::StackManager &StackMgr,
                         const uint32_t Code) noexcept;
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
                            const uint32_t TypeIdx, const RefVariant Ref,
                            const ValVariant *Args, ValVariant *Rets) noexcept;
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
      const Runtime::Instance::ModuleInstance *ModInst, const uint32_t TypeIdx,
      const RefVariant Ref,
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
  /// Take the pending exception for a catch clause. With `PopPayload`, each
  /// numeric value of the payload goes to its cell of `Out`, and each
  /// reference to the next slot of `RefBuffer`. With `NeedRef`, the exception
  /// goes to the slot after them. The caller roots `RefBuffer`, whose slots
  /// are null, until it took the references. The exception stays pending
  /// until all are written. A failed allocation of the exception ends it and
  /// returns the error.
  Expect<void> proxyCatchPop(Runtime::StackManager &StackMgr,
                             const Runtime::Instance::ModuleInstance *ModInst,
                             ValVariant *Out, const uint32_t PopPayload,
                             const uint32_t NeedRef,
                             uint64_t *RefBuffer) noexcept;
  Expect<void> proxyGCSafepoint(Runtime::StackManager &StackMgr) noexcept;
  Expect<void>
  proxyCoherentRefStore(Runtime::StackManager &StackMgr,
                        const Runtime::Instance::ModuleInstance *ModInst,
                        const uint32_t Kind, const uint32_t Index,
                        const uint64_t Offset, const RefVariant Ref) noexcept;
  /// @}

  /// Callbacks for compiled modules
  static const Executable::IntrinsicsTable Intrinsics;
  /// Proxy helper template struct
  template <typename FuncPtr> struct ProxyHelper;

private:
  /// Execution context for compiled functions. An entry of compiled code gives
  /// each field back at its end, and an invocation gives `Stop` back. So only a
  /// call can change a field for the compiled code that makes it, and only
  /// `Stop`.
  struct ExecutorContext {
    std::atomic_uint64_t *InstrCount;
    uint64_t *CostTable;
    std::atomic_uint64_t *Gas;
    uint64_t GasLimit;
    /// Stop state for the guest code that this runtime copy runs on the thread.
    /// `Invocation` sets and clears it, so it is not null while that code runs.
    StopState *Stop;
    void *const *PendingExnTagAddr;
    uint8_t *StackLimit;
    const Runtime::RefHeapDescriptor *Heap;
    /// See `Registration::getShadowHead`.
    std::atomic<GC::ShadowFrame *> *ShadowHead;
    /// See `Controller::getPollWord`.
    const std::atomic<uint32_t> *GCStopFlag;
    /// The dispatch record of the thread while a compiled entry of this runtime
    /// copy runs on it, or null. The proxies read it. Compiled code does not.
    ThreadDispatch *Dispatch;
  };

  /// Compiled code reads this struct by field index through the mirrored
  /// ExecCtx type built in lib/llvm/compiler/context.cpp. Keep both in the same
  /// order.
  static_assert(offsetof(ExecutorContext, InstrCount) == 0);
  static_assert(offsetof(ExecutorContext, InstrCount) <
                offsetof(ExecutorContext, CostTable));
  static_assert(offsetof(ExecutorContext, CostTable) <
                offsetof(ExecutorContext, Gas));
  static_assert(offsetof(ExecutorContext, Gas) <
                offsetof(ExecutorContext, GasLimit));
  static_assert(offsetof(ExecutorContext, GasLimit) <
                offsetof(ExecutorContext, Stop));
  static_assert(offsetof(ExecutorContext, Stop) <
                offsetof(ExecutorContext, PendingExnTagAddr));
  static_assert(offsetof(ExecutorContext, PendingExnTagAddr) <
                offsetof(ExecutorContext, StackLimit));
  static_assert(offsetof(ExecutorContext, StackLimit) <
                offsetof(ExecutorContext, Heap));
  static_assert(offsetof(ExecutorContext, Heap) <
                offsetof(ExecutorContext, ShadowHead));
  static_assert(offsetof(ExecutorContext, ShadowHead) <
                offsetof(ExecutorContext, GCStopFlag));

  /// Sets the dispatch record and the execution context of a compiled entry,
  /// and restores both at its end. For the entry, the invocation of the stack
  /// writes its stop state to the context of this runtime copy. `D` and
  /// `Thread` are the records of the calling thread.
  struct SavedThreadLocal {
    SavedThreadLocal(Executor &Ex, Runtime::StackManager &StackMgr,
                     ThreadDispatch &D, GC::ThreadRecord &Thread) noexcept;

    SavedThreadLocal(const SavedThreadLocal &) = delete;
    SavedThreadLocal(SavedThreadLocal &&) = delete;

    ~SavedThreadLocal() noexcept;

    /// Drop the shadow frames of this entry. Call this first after a jump that
    /// skipped the frames.
    void restoreShadowHead() noexcept {
      ShadowHead.store(SavedShadowHead, std::memory_order_release);
    }

    ThreadDispatch &Dispatch;
    Executor *const SavedThis;
    Runtime::StackManager *const SavedStack;
    void *const SavedContext;
    GC::PendingExnRecord *const SavedUnwind;
    std::atomic<GC::ShadowFrame *> *const SavedShadow;
    const uintptr_t SavedStackLimit;
    const bool SavedActive;
    ExecutorContext SavedExecutionContext;
    std::atomic<GC::ShadowFrame *> &ShadowHead;
    GC::ShadowFrame *const SavedShadowHead;
    /// The entry of the stack of this entry in the record-allocation array, if
    /// the stack is not the one of the thread.
    uint32_t Allocation = kMaxShadowRecords;
    Invocation &Running;
    StopState **const SavedSlot;
  };

  /// RAII span of an invocation or an instantiation on the thread.
  class InvocationScope {
  public:
    InvocationScope() noexcept
        : Thread(GC::getThreadRecord()), Outer(Thread.Invocations) {}
    ~InvocationScope() noexcept { endInvocations(Thread, Outer); }
    InvocationScope(const InvocationScope &) = delete;
    InvocationScope &operator=(const InvocationScope &) = delete;

    /// Make an invocation of `P` the innermost one of the thread, and the one
    /// of `StackMgr`. Call this once, before guest code runs. See `Invocation`
    /// for the others.
    Expect<void>
    start(Runtime::StackManager &StackMgr, const Producer &P,
          StopState *Launched,
          const Runtime::Component::Thread *Task = nullptr) noexcept;

  private:
    GC::ThreadRecord &Thread;
    Invocation *const Outer;
  };

  /// End the invocations of the calling thread inside of `Outer`, which is then
  /// the innermost one, or all of them for null. `Thread` is its record. Also
  /// ends those of other runtime copies, and makes the copy of `Outer` use its
  /// stop state again.
  static void endInvocations(GC::ThreadRecord &Thread,
                             Invocation *Outer) noexcept;

  /// Use the stop state that the innermost invocation has now. A component
  /// thread calls this before guest code continues after a park.
  static void reloadStop() noexcept;

  /// Execution context of this runtime copy for compiled functions.
  static thread_local ExecutorContext ExecutionContext;
  /// Pending exception passing across the compiled and the native-entered
  /// frames: the record of the innermost stack registration of the thread. Only
  /// for a thread in an invocation or an instantiation.
  static GC::PendingExnRecord &getPendingExn() noexcept {
    return *GC::getThreadRecord().PendingExn;
  }
  /// Record stack trace on error
  static thread_local std::array<StackTraceEntry, 256> StackTrace;
  static thread_local size_t StackTraceSize;

  /// WasmEdge configuration
  const Configure Conf;
  /// Executor statistics
  Statistics::Statistics *Stat;
  /// Producer of the invocations of this executor
  Producer Prod;
  /// Executor Host Function Handler
  HostFuncHandler HostFuncHelper = {};
  /// Callback for lazy function compilation
  std::function<Expect<void>(const Runtime::Instance::FunctionInstance *)>
      LazyCompilationHandler;

  /// Helper function for triggering lazy compilation. The
  /// LazyCompilationHandler serializes its check of the compiled state against
  /// `publishCompiled` (the lazy JIT engine does so under its internal lock).
  /// The handler runs in a NativeScope, whose end is a safepoint. So the caller
  /// has its references in roots and holds no short lock.
  Expect<void> checkLazyCompilation(
      const Runtime::Instance::FunctionInstance *FuncInst) const noexcept {
    if (unlikely(LazyCompilationHandler != nullptr)) {
      std::optional<GC::NativeScope> Native;
      GC::enterNative(Native);
      return LazyCompilationHandler(FuncInst);
    }
    return {};
  }
};

} // namespace Executor
} // namespace WasmEdge

#include "engine/atomic.ipp"
#include "engine/binary_numeric.ipp"
#include "engine/cast_numeric.ipp"
#include "engine/memory.ipp"
#include "engine/relation_numeric.ipp"
#include "engine/unary_numeric.ipp"
