// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "executor/executor.h"

#include "common/spdlog.h"
#include "runtime/escape.h"
#include "system/fault.h"
#include "system/stacktrace.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <shared_mutex>
#include <utility>
#include <vector>

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif

#ifndef __has_builtin
#define __has_builtin(x) 0
#endif

namespace WasmEdge {
namespace Runtime {

/// Operation roots of the reference results of one host call. Uses no memory
/// and no lock for a call without reference results.
class HostResultRoots {
public:
  explicit HostResultRoots(Span<const ValType> T) noexcept : Types(T) {}

  /// Reserve the roots. Call this once, before the host function runs.
  Expect<void> reserve(GC::Allocator &Alloc, const void *Producer) noexcept {
    if (std::none_of(Types.begin(), Types.end(),
                     [](const ValType &Type) { return Type.isRefType(); })) {
      return {};
    }
    try {
      Written.resize(Types.size());
    } catch (const std::bad_alloc &) {
      return Unexpect(ErrCode::Value::AllocationFailed);
    }
    EXPECTED_TRY(auto Reserved, GC::RootReservation::make(
                                    Alloc, GC::RootKind::Operation, Producer,
                                    static_cast<uint32_t>(Types.size())));
    Roots.emplace(std::move(Reserved)).commit();
    return {};
  }

  Expect<void> write(uint32_t Index, RefVariant Ref) noexcept {
    if (Index >= Types.size() || !Types[Index].isRefType()) {
      return Unexpect(ErrCode::Value::FuncSigMismatch);
    }
    markEscaped(Ref, nullptr);
    Roots->set(Index, Ref);
    Written[Index] = true;
    return {};
  }

  /// Take the references that the host function left in `Rets` for the results
  /// that it did not write early.
  void publish(Span<const ValVariant> Rets) noexcept {
    for (uint32_t I = 0; I < Written.size(); ++I) {
      if (Types[I].isRefType() && !Written[I]) {
        const auto Ref = Rets[I].get<RefVariant>();
        markEscaped(Ref, nullptr);
        Roots->set(I, Ref);
      }
    }
  }

  /// Replace each reference in `Rets` with the one of its root.
  void read(Span<ValVariant> Rets) const noexcept {
    for (uint32_t I = 0; I < Written.size(); ++I) {
      if (Types[I].isRefType()) {
        Rets[I] = Roots->get(I);
      }
    }
  }

private:
  Span<const ValType> Types;
  /// Both are empty if no result is a reference. Otherwise `Written` tells
  /// whether the host function wrote each result early.
  std::optional<GC::RootReservation> Roots;
  std::vector<uint8_t> Written;
};

Expect<void> CallingFrame::writeResultRoot(uint32_t Index,
                                           RefVariant Ref) const noexcept {
  if (Results == nullptr) {
    return Unexpect(ErrCode::Value::FuncSigMismatch);
  }
  return Results->write(Index, Ref);
}

} // namespace Runtime

namespace Executor {

void Executor::reloadStop() noexcept {
  if (auto *const Running = GC::getThreadRecord().Invocations) {
    Running->reloadStop();
  }
}

void Executor::endInvocations(GC::ThreadRecord &Thread,
                              Invocation *Outer) noexcept {
  while (Thread.Invocations != Outer) {
    const std::unique_ptr<Invocation> Ended(Thread.Invocations);
    Thread.Invocations = Ended->Outer;
  }
  if (Outer != nullptr) {
    Outer->reloadStop();
  }
}

Expect<void> Executor::InvocationScope::start(
    Runtime::StackManager &StackMgr, const Producer &P, StopState *Launched,
    const Runtime::Component::Thread *Task) noexcept {
  auto *const Started = new (std::nothrow)
      Invocation(P, Outer, Launched, Task, &ExecutionContext.Stop);
  if (unlikely(Started == nullptr)) {
    return Unexpect(ErrCode::Value::AllocationFailed);
  }
  Thread.Invocations = Started;
  Started->reloadStop();
  StackMgr.setInvocation(*Started);
  return {};
}

Executor::SavedThreadLocal::SavedThreadLocal(Executor &Ex,
                                             Runtime::StackManager &StackMgr,
                                             ThreadDispatch &D,
                                             GC::ThreadRecord &Thread) noexcept
    : Dispatch(D), SavedThis(D.This), SavedStack(D.Stack),
      SavedContext(D.Context), SavedUnwind(D.Unwind), SavedShadow(D.Shadow),
      SavedStackLimit(D.StackLimit),
      SavedActive(D.Active.load(std::memory_order_relaxed)),
      SavedExecutionContext(ExecutionContext),
      ShadowHead(StackMgr.getRegistration().getShadowHead()),
      SavedShadowHead(ShadowHead.load(std::memory_order_relaxed)),
      Running(StackMgr.getInvocation()),
      SavedSlot(Running.bindSlot(&ExecutionContext.Stop)) {
  if (auto *Heap = Runtime::RefHeap::getGlobal()) {
    ExecutionContext.Heap = &Heap->getDescriptor();
  }
  ExecutionContext.PendingExnTagAddr =
      reinterpret_cast<void *const *>(&getPendingExn().Tag);
  ExecutionContext.ShadowHead = &ShadowHead;
  ExecutionContext.Dispatch = &D;
  ExecutionContext.GCStopFlag =
      &StackMgr.getRegistration().getController().getPollWord();
  if (Ex.Stat) {
    ExecutionContext.InstrCount = &Ex.Stat->getInstrCountRef();
    ExecutionContext.CostTable = Ex.Stat->getCostTable().data();
    ExecutionContext.Gas = &Ex.Stat->getTotalCostRef();
    ExecutionContext.GasLimit = Ex.Stat->getCostLimit();
  } else {
    // Code compiled with instruction counting or gas measuring uses these
    // fields even when the statistics are off.
    static thread_local std::atomic_uint64_t UnusedInstrCount{0};
    static thread_local std::atomic_uint64_t UnusedGas{0};
    static std::array<uint64_t, UINT16_MAX + 1> ZeroCostTable{};
    ExecutionContext.InstrCount = &UnusedInstrCount;
    ExecutionContext.CostTable = ZeroCostTable.data();
    ExecutionContext.Gas = &UnusedGas;
    ExecutionContext.GasLimit = UINT64_MAX;
  }
  // Native stack limit: this entry's budget, raised to the thread's stack
  // bottom plus a margin and to an outer limit on the same stack.
  {
    static constexpr const uintptr_t StackMargin = UINT64_C(64) << 10;
    uint64_t StackBudget = Ex.Conf.getRuntimeConfigure().getMaxStackSize();
    if (StackBudget == 0) {
      StackBudget = RuntimeConfigure::DefaultCompiledStackSize;
    }
    // Stack pointer of this entry: from the compiler where it can tell, else
    // the address of a local.
#if __has_builtin(__builtin_stack_address)
    const auto SP = reinterpret_cast<uintptr_t>(__builtin_stack_address());
#elif defined(__GNUC__) || defined(__clang__)
    const auto SP = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
#elif defined(_MSC_VER)
    const auto SP = reinterpret_cast<uintptr_t>(_AddressOfReturnAddress());
#else
    volatile char StackProbe;
    const auto SP = reinterpret_cast<uintptr_t>(&StackProbe);
#endif
    uintptr_t Limit = StackBudget < SP
                          ? SP - static_cast<uintptr_t>(StackBudget)
                          : static_cast<uintptr_t>(0);
    const uintptr_t Low = D.StackLow;
    const uintptr_t High = D.StackHigh;
    const bool OnThreadStack = Low < SP && SP <= High;
    if (OnThreadStack) {
      Limit = std::max(Limit, Low + StackMargin);
    }
    const uintptr_t Outer = D.StackLimit;
    if (OnThreadStack ? Low < Outer && Outer <= High
                      : Outer <= SP + StackMargin) {
      Limit = std::max(Limit, Outer);
    }
    ExecutionContext.StackLimit = reinterpret_cast<uint8_t *>(Limit);
    D.StackLimit = Limit;
    if (!OnThreadStack) {
      Allocation = D.addAllocation(Limit, reinterpret_cast<uintptr_t>(this));
    }
  }

  D.This = &Ex;
  D.Stack = &StackMgr;
  D.Context = &ExecutionContext;
  D.Unwind = Thread.PendingExn;
  D.Shadow = &ShadowHead;
  D.Active.store(true, std::memory_order_relaxed);
}

Executor::SavedThreadLocal::~SavedThreadLocal() noexcept {
  ExecutionContext = SavedExecutionContext;
  Running.bindSlot(SavedSlot);
  restoreShadowHead();
  Dispatch.Active.store(SavedActive, std::memory_order_relaxed);
  Dispatch.removeAllocation(Allocation);
  Dispatch.This = SavedThis;
  Dispatch.Stack = SavedStack;
  Dispatch.Context = SavedContext;
  Dispatch.Unwind = SavedUnwind;
  Dispatch.Shadow = SavedShadow;
  Dispatch.StackLimit = SavedStackLimit;
}

Expect<void>
Executor::runHostFunctionNative(Runtime::StackManager &StackMgr,
                                const Runtime::Instance::FunctionInstance &Func,
                                const Runtime::Instance::ModuleInstance *Caller,
                                Span<ValVariant> Args, Span<ValVariant> Rets) {
  auto &Reg = StackMgr.getRegistration();
  auto &Ctrl = Reg.getController();
  const auto &Types = Func.getFuncType().getReturnTypes();
  Runtime::HostResultRoots Results(Types);
  EXPECTED_TRY(Results.reserve(Ctrl.getAllocator(), this).map_error([](auto E) {
    spdlog::error(E);
    return E;
  }));
  const Runtime::CallingFrame CallFrame(this, Caller, &Results);

  // The roots that the host function released end after the push.
  const GC::CallbackScope Callback(Reg);
  Expect<void> Ret;
  {
    const GC::NativeScope Native(Ctrl);
    HostFuncHelper.invokePreHostFunc();
    Ret = Func.getHostFunc().run(CallFrame, Args, Rets);
    if (Ret) {
      Results.publish(Rets);
    }
    HostFuncHelper.invokePostHostFunc();
  }
  // A trace that an invocation inside the host function recorded ends with
  // it: the modules of its entries may be gone.
  StackTraceSize = 0;
  if (Ret) {
    Results.read(Rets);
    pushValues(StackMgr, Rets, Types);
  }
  return Ret;
}

Expect<AST::Instruction> Executor::enterFunction(
    Runtime::StackManager &StackMgr,
    const Runtime::Instance::FunctionInstance &Func,
    const AST::Instruction RetIt, bool IsTailCall, bool IsNativeEntry,
    const Runtime::Instance::ModuleInstance *CallerModInst) {
  // RetIt: the return position when the entered function returns.

  // Check whether interruption occurred.
  if (unlikely(StackMgr.getInvocation().getCurrentStop().isStopped())) {
    spdlog::error(ErrCode::Value::Interrupted);
    return Unexpect(ErrCode::Value::Interrupted);
  }

  // One load of the code decides between the compiled and the interpreted path.
  const auto *Compiled = Func.loadCompiled();

  // Bound the interpreter's heap stack, counting the frame and locals about to
  // be pushed; a tail call reuses the frame.
  if (!IsTailCall) {
    uint64_t StackSizeLimit = Conf.getRuntimeConfigure().getMaxStackSize();
    if (StackSizeLimit == 0) {
      StackSizeLimit = RuntimeConfigure::DefaultInterpreterStackSize;
    }
    const uint64_t LocalBytes =
        Compiled == nullptr && Func.isWasmFunction()
            ? static_cast<uint64_t>(Func.getLocalNum()) * sizeof(ValVariant)
            : UINT64_C(0);
    const uint64_t StackSizeNeeded =
        static_cast<uint64_t>(StackMgr.size()) * sizeof(ValVariant) +
        static_cast<uint64_t>(StackMgr.getFramesSpan().size() + 1) *
            sizeof(Runtime::StackManager::Frame) +
        LocalBytes;
    if (unlikely(StackSizeNeeded > StackSizeLimit)) {
      spdlog::error(ErrCode::Value::CallStackExhausted);
      return Unexpect(ErrCode::Value::CallStackExhausted);
    }
  }

  // A native entry into the interpreter adds frames to the native stack: the
  // last quarter of it, and at least StackMargin, stays free.
  if (IsNativeEntry && Func.isWasmFunction()) {
    static constexpr const uintptr_t StackMargin = UINT64_C(64) << 10;
#if __has_builtin(__builtin_stack_address)
    const auto SP = reinterpret_cast<uintptr_t>(__builtin_stack_address());
#elif defined(__GNUC__) || defined(__clang__)
    const auto SP = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
#elif defined(_MSC_VER)
    const auto SP = reinterpret_cast<uintptr_t>(_AddressOfReturnAddress());
#else
    volatile char StackProbe;
    const auto SP = reinterpret_cast<uintptr_t>(&StackProbe);
#endif
    const auto [Low, High] = getThreadStackBounds();
    const bool OnThreadStack = Low < SP && SP <= High;
    if (unlikely(OnThreadStack &&
                 SP - Low < std::max(StackMargin, (High - Low) / 4))) {
      spdlog::error(ErrCode::Value::CallStackExhausted);
      return Unexpect(ErrCode::Value::CallStackExhausted);
    }
  }

  // Get the function type for the parameter and return counts.
  const auto &FuncType = Func.getFuncType();
  const uint32_t ArgsN = static_cast<uint32_t>(FuncType.getParamTypes().size());
  const uint32_t RetsN =
      static_cast<uint32_t>(FuncType.getReturnTypes().size());

  // For the exception handler, remove the inactive handlers caused by the
  // branches.
  const auto &Instrs = Func.getInstrs();
  if (likely(RetIt != AST::Instruction())) {
    StackMgr.removeInactiveHandler(RetIt);
  }

  if (Func.isHostFunction()) {
    // Host function case: Push args and call function.

    // Finalize the host module on its first host-function invocation, after
    // which adding host instances to it is rejected.
    if (const auto *HostModInst = Func.getModule()) {
      HostModInst->finalizeInstantiation();
    }

    // Get the module of the calling frame.
    // The module instance will be nullptr if current frame is a dummy frame.
    // For this case, use the module instance of this host function.
    const auto *ModInst = CallerModInst;
    if (ModInst == nullptr) {
      ModInst = StackMgr.getModule();
    }
    if (ModInst == nullptr) {
      ModInst = Func.getModule();
    }

    // Push frame.
    StackMgr.pushFrame(Func.getModule(), // Module instance
                       RetIt,            // Return PC
                       ArgsN,            // Only args, no locals in stack
                       RetsN,            // Returns num
                       IsTailCall,       // For tail-call
                       IsNativeEntry     // For native entry
    );

    StackMgr.pollSafepoint();

    // Do the statistics if the statistics turned on.
    if (Stat) {
      // Check host function cost.
      if (unlikely(!Stat->addCost(Func.getHostFunc().getCost()))) {
        spdlog::error(ErrCode::Value::CostLimitExceeded);
        return Unexpect(ErrCode::Value::CostLimitExceeded);
      }
      // Start recording time of running host function.
      Stat->stopRecordWasm();
      Stat->startRecordHost();
    }

    // Run host function, and push returns back to the stack.
    std::vector<ValVariant> Rets(RetsN);
    auto Ret = runHostFunctionNative(StackMgr, Func, ModInst,
                                     StackMgr.getTopSpan(ArgsN), Rets);

    // Do the statistics if the statistics turned on.
    if (Stat) {
      // Stop recording time of running host function.
      Stat->stopRecordHost();
      Stat->startRecordWasm();
    }

    // Check the host function execution status.
    if (!Ret) {
      if (Ret.error() == ErrCode::Value::HostFuncError ||
          Ret.error().getCategory() != ErrCategory::WASM) {
        spdlog::error(Ret.error());
      }
      return Unexpect(Ret);
    }

    // Pop the frame and return its resume point.
    return StackMgr.popFrame();
  } else if (Compiled != nullptr) {
    // Compiled function case: Execute the function and jump to the
    // continuation.

    // Push frame.
    StackMgr.pushFrame(Func.getModule(), // Module instance
                       RetIt,            // Return PC
                       ArgsN,            // Only args, no locals in stack
                       RetsN,            // Returns num
                       IsTailCall,       // For tail-call
                       IsNativeEntry     // For native entry
    );

    // Prepare arguments.
    Span<ValVariant> Args = StackMgr.getTopSpan(ArgsN);
    std::vector<ValVariant> Rets(RetsN);
    auto Dispatch = enterCompiled();
    if (unlikely(!Dispatch)) {
      spdlog::error(Dispatch.error());
      return Unexpect(Dispatch);
    }
    auto &Thread = GC::getThreadRecord();
    SavedThreadLocal Saved(*this, StackMgr, **Dispatch, Thread);
    auto *const Running = Thread.Invocations;

    ErrCode Err;
    try {
      // Get symbol and execute the function.
      Fault FaultHandler(**Dispatch);
      struct Leave {
        SavedThreadLocal &Saved;
        Runtime::StackManager &StackMgr;
      } LeaveData{Saved, StackMgr};
      FaultHandler.setLeaveNative(
          [](void *Data) noexcept {
            auto &L = *static_cast<Leave *>(Data);
            L.StackMgr.getRegistration().recover();
            L.Saved.restoreShadowHead();
          },
          &LeaveData);
      uint32_t Code = PREPARE_FAULT(FaultHandler);
      if (Code != 0) {
        FaultHandler.recover();
        Saved.restoreShadowHead();
        endInvocations(Thread, Running);
        Running->getScope().recover();
        if (auto *Unwind = (*Dispatch)->Unwind) {
          Unwind->clear();
        }
        StackTraceSize =
            compiledStackTrace(StackMgr, (*Dispatch)->Diagnostics, StackTrace)
                .size();
        Err = ErrCode(static_cast<ErrCategory>(Code >> 24), Code);
      } else {
        auto &Wrapper = FuncType.getSymbol();
        Wrapper(
            &const_cast<Runtime::Instance::ModuleInstance *>(Func.getModule())
                 ->ModCtx,
            &ExecutionContext, const_cast<void *>(Compiled), Args.data(),
            Rets.data());
      }
    } catch (const ErrCode &E) {
      Err = E;
    }
    if (unlikely(Err)) {
      if (Err != ErrCode::Value::Terminated) {
        spdlog::error(Err);
      }
      StackTraceSize +=
          interpreterStackTrace(
              StackMgr,
              Span<StackTraceEntry>{StackTrace}.subspan(StackTraceSize))
              .size();
      return Unexpect(Err);
    }

    auto &Pending = getPendingExn();
    if (unlikely(Pending.Tag != nullptr)) {
      // The exception escapes this frame: discard it, then hand off to the
      // native caller or continue the handler walk in the interpreter caller.
      const bool FromNative = StackMgr.isTopFrameNativeEntry();
      // Push the dummy results for popping the frame, then drop them because
      // the escaping exception produces no results.
      for (uint32_t I = 0; I < RetsN; ++I) {
        StackMgr.push(RefVariant());
      }
      AST::Instruction ResumePC = StackMgr.popFrame();
      StackMgr.eraseValueStack(RetsN, 0);
      if (FromNative) {
        return Unexpect(ErrCode::Value::PendingException);
      }
      auto &TagInst = *Pending.Tag;
      const uint64_t ExnOffset = Pending.ExnOffset;
      pushValues(StackMgr, Pending.Payload,
                 TagInst.getTagType().getAssocValTypes());
      Pending.clear();
      return throwException(StackMgr, TagInst, ResumePC, ExnOffset);
    }

    // Push returns back to the stack.
    pushValues(StackMgr, Rets, FuncType.getReturnTypes());

    // As in the host case, pop the frame and return its resume point.
    return StackMgr.popFrame();
  } else {
    // WASM interpreter case: Jump to the start of the function body.

    // Push local variables into the stack.
    for (auto &Def : Func.getLocals()) {
      for (uint32_t I = 0; I < Def.first; I++) {
        StackMgr.pushTyped(static_cast<uint128_t>(0U), Def.second);
      }
    }

    // Push frame.
    StackMgr.pushFrame(Func.getModule(),           // Module instance
                       RetIt,                      // Return PC
                       ArgsN + Func.getLocalNum(), // Arguments num + local num
                       RetsN,                      // Returns num
                       IsTailCall,                 // For tail-call
                       IsNativeEntry               // For native entry
    );

    StackMgr.pollSafepoint();

    // For the WASM interpreter case, the continuation will be the start of the
    // function body.
    return Instrs.begin();
  }
}

Expect<AST::Instruction>
Executor::branchToLabel(Runtime::StackManager &StackMgr,
                        const AST::Instruction::JumpDescriptor &JumpDesc,
                        AST::Instruction From) noexcept {
  // Check whether interruption occurred.
  if (unlikely(StackMgr.getInvocation().getCurrentStop().isStopped())) {
    spdlog::error(ErrCode::Value::Interrupted);
    return Unexpect(ErrCode::Value::Interrupted);
  }

  StackMgr.eraseValueStack(JumpDesc.StackEraseBegin, JumpDesc.StackEraseEnd);
  // The jump distance is relative to the branching record.
  const AST::Instruction PC = From.getSeekTarget(JumpDesc.PCOffset);
  // A branch leaves the innermost blocks without running their `end`, so the
  // handlers it strands are the top of the handler stack right now. Drop them
  // here: once a later try_table is pushed on top they are indistinguishable
  // from active handlers, and their stale VPos would invert the erase range in
  // popTopHandler.
  StackMgr.removeInactiveHandler(PC);
  StackMgr.pollSafepoint();
  return PC;
}

Expect<AST::Instruction> Executor::throwException(
    Runtime::StackManager &StackMgr, Runtime::Instance::TagInstance &TagInst,
    AST::Instruction PC, const uint64_t ExnOffset) noexcept {
  StackMgr.removeInactiveHandler(PC);
  auto AssocValSize = TagInst.getTagType().getAssocValSize();
  while (true) {
    // Pop the top handler.
    auto Handler = StackMgr.popTopHandler(AssocValSize);
    if (!Handler.has_value()) {
      break;
    }
    // Checking through the catch clause.
    for (const auto &C : Handler->CatchClause) {
      if (!C.IsAll &&
          getTagInstByIdx(StackMgr.getModule(), C.TagIndex) != &TagInst) {
        // Specific-tag clauses require tag-address equivalence; skip the
        // ones that do not match.
        continue;
      }
      if (C.IsRef) {
        // Allocate the exception instance lazily on the first catch_ref;
        // reuse the one passed in by throw_ref to preserve exnref identity.
        auto Exn = RefVariant::makeException(ExnOffset);
        if (Exn.isNull()) {
          auto *ModInst = const_cast<Runtime::Instance::ModuleInstance *>(
              StackMgr.getModule());
          EXPECTED_TRY(auto *Inst,
                       ModInst->newException(
                           &TagInst, StackMgr.getTopSpan(AssocValSize)));
          Exn = RefVariant::makeException(Inst);
        }
        if (C.IsAll) {
          StackMgr.eraseValueStack(AssocValSize, 0);
        }
        StackMgr.push(Exn);
      } else if (C.IsAll) {
        StackMgr.eraseValueStack(AssocValSize, 0);
      }
      // When an exception is caught, branch from the try_table instruction.
      return branchToLabel(StackMgr, C.Jump, Handler->Try);
    }
  }
  if (StackMgr.isTopFrameNativeEntry()) {
    // Stopped at a frame entered from the native code: record the exception
    // as pending and restore the stack; the native caller continues it.
    getPendingExn().set(TagInst, ExnOffset, StackMgr.getTopSpan(AssocValSize));
    // Push the dummy results for popping the frame, then drop them because
    // the escaping exception produces no results.
    const uint32_t Arity = StackMgr.getFramesSpan().back().Arity;
    for (uint32_t I = 0; I < Arity; ++I) {
      StackMgr.push(RefVariant());
    }
    StackMgr.popFrame();
    StackMgr.eraseValueStack(Arity, 0);
    return Unexpect(ErrCode::Value::PendingException);
  }
  spdlog::error(ErrCode::Value::UncaughtException);
  return Unexpect(ErrCode::Value::UncaughtException);
}

Expect<void>
Executor::checkOffsetOverflow(const Runtime::Instance::MemoryInstance &MemInst,
                              const AST::Instruction Instr, const uint64_t Val,
                              const uint64_t Size) const noexcept {
  // This function simply checks that the calculated offset fits in 64 bits.
  uint64_t StartOffset;
#if defined(_MSC_VER) && !defined(__clang__) // MSVC
  if (std::numeric_limits<uint64_t>::max() - Instr.getMemoryOffset() < Val) {
    StartOffset = Instr.getMemoryOffset() + Val;
#else
  if (unlikely(
          __builtin_add_overflow(Instr.getMemoryOffset(), Val, &StartOffset))) {
#endif
    spdlog::error(ErrCode::Value::MemoryOutOfBounds);
    spdlog::error(
        ErrInfo::InfoBoundary(StartOffset, Size, MemInst.getSize(), true));
    spdlog::error(
        ErrInfo::InfoInstruction(Instr.getOpCode(), Instr.getOffset()));
    return Unexpect(ErrCode::Value::MemoryOutOfBounds);
  }
  return {};
}

const AST::SubType *
Executor::getDefTypeByIdx(const Runtime::Instance::ModuleInstance *ModInst,
                          const uint32_t Idx) const {
  // When the top frame is a dummy frame, the instance cannot be found.
  if (unlikely(ModInst == nullptr)) {
    return nullptr;
  }
  return ModInst->unsafeGetType(Idx);
}

const WasmEdge::AST::CompositeType &Executor::getCompositeTypeByIdx(
    const Runtime::Instance::ModuleInstance *ModInst,
    const uint32_t Idx) const noexcept {
  auto *DefType = getDefTypeByIdx(ModInst, Idx);
  assuming(DefType);
  const auto &CompType = DefType->getCompositeType();
  assuming(!CompType.isFunc());
  return CompType;
}

const ValType &Executor::getStructStorageTypeByIdx(
    const Runtime::Instance::ModuleInstance *ModInst, const uint32_t Idx,
    const uint32_t Off) const noexcept {
  const auto &CompType = getCompositeTypeByIdx(ModInst, Idx);
  assuming(static_cast<uint32_t>(CompType.getFieldTypes().size()) > Off);
  return CompType.getFieldTypes()[Off].getStorageType();
}

const ValType &Executor::getArrayStorageTypeByIdx(
    const Runtime::Instance::ModuleInstance *ModInst,
    const uint32_t Idx) const noexcept {
  const auto &CompType = getCompositeTypeByIdx(ModInst, Idx);
  assuming(static_cast<uint32_t>(CompType.getFieldTypes().size()) == 1);
  return CompType.getFieldTypes()[0].getStorageType();
}

Runtime::Instance::FunctionInstance *
Executor::getFuncInstByIdx(const Runtime::Instance::ModuleInstance *ModInst,
                           const uint32_t Idx) const {
  // When the top frame is a dummy frame, the instance cannot be found.
  if (unlikely(ModInst == nullptr)) {
    return nullptr;
  }
  return ModInst->unsafeGetFunction(Idx);
}

Runtime::Instance::TableInstance *
Executor::getTabInstByIdx(const Runtime::Instance::ModuleInstance *ModInst,
                          const uint32_t Idx) const {
  // When the top frame is a dummy frame, the instance cannot be found.
  if (unlikely(ModInst == nullptr)) {
    return nullptr;
  }
  return ModInst->unsafeGetTable(Idx);
}

Runtime::Instance::MemoryInstance *
Executor::getMemInstByIdx(const Runtime::Instance::ModuleInstance *ModInst,
                          const uint32_t Idx) const {
  // When the top frame is a dummy frame, the instance cannot be found.
  if (unlikely(ModInst == nullptr)) {
    return nullptr;
  }
  return ModInst->unsafeGetMemory(Idx);
}

Runtime::Instance::TagInstance *
Executor::getTagInstByIdx(const Runtime::Instance::ModuleInstance *ModInst,
                          const uint32_t Idx) const {
  // When the top frame is a dummy frame, the instance cannot be found.
  if (unlikely(ModInst == nullptr)) {
    return nullptr;
  }
  return ModInst->unsafeGetTag(Idx);
}

Runtime::Instance::GlobalInstance *
Executor::getGlobInstByIdx(const Runtime::Instance::ModuleInstance *ModInst,
                           const uint32_t Idx) const {
  // When the top frame is a dummy frame, the instance cannot be found.
  if (unlikely(ModInst == nullptr)) {
    return nullptr;
  }
  return ModInst->unsafeGetGlobal(Idx);
}

Runtime::Instance::ElementInstance *
Executor::getElemInstByIdx(const Runtime::Instance::ModuleInstance *ModInst,
                           const uint32_t Idx) const {
  // When the top frame is a dummy frame, the instance cannot be found.
  if (unlikely(ModInst == nullptr)) {
    return nullptr;
  }
  return ModInst->unsafeGetElem(Idx);
}

Runtime::Instance::DataInstance *
Executor::getDataInstByIdx(const Runtime::Instance::ModuleInstance *ModInst,
                           const uint32_t Idx) const {
  // When the top frame is a dummy frame, the instance cannot be found.
  if (unlikely(ModInst == nullptr)) {
    return nullptr;
  }
  return ModInst->unsafeGetData(Idx);
}

TypeCode
Executor::toBottomType(const Runtime::Instance::ModuleInstance *ModInst,
                       const ValType &Type) const {
  if (!Type.isRefType()) {
    return Type.getCode();
  }
  // An abstract heap type needs no type list.
  Span<const AST::SubType *const> TypeList;
  if (ModInst) {
    TypeList = ModInst->getTypeList();
  }
  return AST::TypeMatcher::getBottomHeapType(TypeList, Type);
}

void Executor::pushValues(Runtime::StackManager &StackMgr,
                          Span<const ValVariant> Vals,
                          Span<const ValType> Types) noexcept {
  assuming(Vals.size() == Types.size());
  for (size_t I = 0; I < Vals.size(); ++I) {
    StackMgr.pushTyped(makeCleanVal(Vals[I], Types[I]), Types[I]);
  }
}

void Executor::pushAddr(Runtime::StackManager &StackMgr, const uint64_t Addr,
                        const AddressType AddrType) noexcept {
  if (AddrType == AddressType::I32) {
    StackMgr.push(static_cast<uint32_t>(Addr));
  } else {
    StackMgr.push(Addr);
  }
}

Expect<Runtime::RefHeap::DataView>
Executor::getDataView(const RefVariant &Ref,
                      const Runtime::HeapKind Kind) const noexcept {
  const uint64_t Off = Ref.getOffset();
  if (Off == 0) {
    return Unexpect(Kind == Runtime::HeapKind::Struct
                        ? ErrCode::Value::AccessNullStruct
                        : ErrCode::Value::AccessNullArray);
  }
  auto *Heap = Runtime::RefHeap::getGlobal();
  if (Heap == nullptr) {
    return Unexpect(ErrCode::Value::MemoryOutOfBounds);
  }
  return Heap->getDataView(Off, Kind);
}

Expect<Runtime::RefHeap::DataView>
Executor::getDataView(const Runtime::Instance::ModuleInstance *ModInst,
                      const RefVariant &Ref, const Runtime::HeapKind Kind,
                      const uint32_t TypeIdx) const noexcept {
  EXPECTED_TRY(const auto View, getDataView(Ref, Kind));
  if (!Runtime::CanonicalTypeTable::getGlobal().isSubType(
          ModInst->getCanonicalTypeId(TypeIdx), View.getHeader().TypeId)) {
    return Unexpect(ErrCode::Value::MemoryOutOfBounds);
  }
  return View;
}

} // namespace Executor

namespace Runtime::Instance {

Expect<ExceptionInstance *>
ModuleInstance::newException(TagInstance *Tag, Span<const ValVariant> Payload) {
  std::vector<ValVariant> Values;
  try {
    Values.assign(Payload.begin(), Payload.end());
  } catch (const std::bad_alloc &) {
    return Unexpect(ErrCode::Value::RefHeapFull);
  }
  if (!Values.empty()) {
    const auto ParamTypes = Tag->getTagType().getAssocValTypes();
    assuming(ParamTypes.size() == Values.size());
    for (size_t I = 0; I < Values.size(); ++I) {
      if (ParamTypes[I].isRefType()) {
        markEscaped(Values[I].get<RefVariant>(), nullptr);
      }
    }
  }
  std::unique_lock Lock(Mutex);
  if (!reserveMore(OwnedExceptionInsts, 1)) {
    return Unexpect(ErrCode::Value::RefHeapFull);
  }
  GC::ModuleId TagModule;
  if (const auto *Mod = Tag->getModule();
      Mod != nullptr && Mod->getNode() != nullptr) {
    const auto *Node = Mod->getNode();
    TagModule = {Node->Index, Node->Generation.load(std::memory_order_acquire)};
  }
  EXPECTED_TRY(auto Inst,
               ExceptionInstance::create(Tag, std::move(Values), TagModule));
  OwnedExceptionInsts.push_back(std::move(Inst));
  return OwnedExceptionInsts.back().get();
}

} // namespace Runtime::Instance
} // namespace WasmEdge
