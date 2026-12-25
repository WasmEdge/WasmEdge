// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "executor/executor.h"

#include "common/spdlog.h"
#include "executor/coredump.h"
#include "runtime/storemgr.h"
#include "system/fault.h"
#include "system/stacktrace.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <new>
#include <shared_mutex>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif

#ifndef __has_builtin
#define __has_builtin(x) 0
#endif

namespace WasmEdge {
namespace Executor {

Executor::SavedThreadLocal::SavedThreadLocal(
    Executor &Ex, Runtime::StackManager &StackMgr,
    [[maybe_unused]] const Runtime::Instance::FunctionInstance &Func) noexcept {
  // Prepare the execution context.
  SavedThis = This;
  This = &Ex;

  SavedExecutionContext = ExecutionContext;
  ExecutionContext.StopToken = &Ex.StopToken;
  if (auto *Heap = Runtime::RefHeap::getGlobal()) {
    ExecutionContext.Heap = &Heap->getDescriptor();
  }
  ExecutionContext.PendingExnTagAddr =
      reinterpret_cast<void *const *>(&PendingExn.TagInst);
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
    const auto [Low, High] = getThreadStackBounds();
    const bool OnThreadStack = Low < SP && SP <= High;
    if (OnThreadStack) {
      Limit = std::max(Limit, Low + StackMargin);
    }
    const auto Outer = reinterpret_cast<uintptr_t>(ExecutionContext.StackLimit);
    if (OnThreadStack ? Low < Outer && Outer <= High
                      : Outer <= SP + StackMargin) {
      Limit = std::max(Limit, Outer);
    }
    ExecutionContext.StackLimit = reinterpret_cast<uint8_t *>(Limit);
  }

  SavedCurrentStack = CurrentStack;
  CurrentStack = &StackMgr;
}

Executor::SavedThreadLocal::~SavedThreadLocal() noexcept {
  CurrentStack = SavedCurrentStack;
  ExecutionContext = SavedExecutionContext;
  This = SavedThis;
}

Expect<AST::Instruction> Executor::enterFunction(
    Runtime::StackManager &StackMgr,
    const Runtime::Instance::FunctionInstance &Func,
    const AST::Instruction RetIt, bool IsTailCall, bool IsNativeEntry,
    const Runtime::Instance::ModuleInstance *CallerModInst) {
  // RetIt: the return position when the entered function returns.

  // Check whether interruption occurred.
  if (unlikely(StopToken.exchange(0, std::memory_order_relaxed))) {
    spdlog::error(ErrCode::Value::Interrupted);
    return Unexpect(ErrCode::Value::Interrupted);
  }

  // Bound the interpreter's heap stack, counting the frame and locals about to
  // be pushed; a tail call reuses the frame.
  if (!IsTailCall) {
    uint64_t StackSizeLimit = Conf.getRuntimeConfigure().getMaxStackSize();
    if (StackSizeLimit == 0) {
      StackSizeLimit = RuntimeConfigure::DefaultInterpreterStackSize;
    }
    const uint64_t LocalBytes =
        Func.isWasmFunction()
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
    auto &HostFunc = Func.getHostFunc();

    // Finalize the host module on its first host-function invocation, after
    // which adding host instances to it is rejected.
    if (const auto *HostModInst = Func.getModule()) {
      HostModInst->finalizeInstantiation();
    }

    // Generate CallingFrame from current frame.
    // The module instance will be nullptr if current frame is a dummy frame.
    // For this case, use the module instance of this host function.
    const auto *ModInst = CallerModInst;
    if (ModInst == nullptr) {
      ModInst = StackMgr.getModule();
    }
    if (ModInst == nullptr) {
      ModInst = Func.getModule();
    }
    Runtime::CallingFrame CallFrame(this, ModInst);

    // Push frame.
    StackMgr.pushNativeFrame(Func,         // Function instance
                             RetIt,        // Return PC
                             ArgsN,        // Only args, no locals in stack
                             RetsN,        // Returns num
                             IsTailCall,   // For tail-call
                             IsNativeEntry // For native entry
    );

    // Do the statistics if the statistics turned on.
    if (Stat) {
      // Check host function cost.
      if (unlikely(!Stat->addCost(HostFunc.getCost()))) {
        spdlog::error(ErrCode::Value::CostLimitExceeded);
        return Unexpect(ErrCode::Value::CostLimitExceeded);
      }
      // Start recording time of running host function.
      Stat->stopRecordWasm();
      Stat->startRecordHost();
    }

    // Call pre-host-function
    HostFuncHelper.invokePreHostFunc();

    // Run host function.
    Span<ValVariant> Args = StackMgr.getTopSpan(ArgsN);
    for (uint32_t I = 0; I < ArgsN; I++) {
      // For the number type cases of the arguments, the unused bits should be
      // erased due to the security issue.
      cleanNumericVal(Args[I], FuncType.getParamTypes()[I]);
    }
    std::vector<ValVariant> Rets(RetsN);
    auto Ret = HostFunc.run(CallFrame, std::move(Args), Rets);

    // Call post-host-function
    HostFuncHelper.invokePostHostFunc();

    // A trace that an invocation inside the host function or its callbacks
    // recorded ends with them: the modules of its entries may be gone.
    StackTraceSize = 0;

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

    // Push returns back to the stack.
    for (auto &R : Rets) {
      StackMgr.push(std::move(R));
    }

    // Pop the frame and return its resume point.
    return StackMgr.popFrame();
  } else if (Func.isCompiledFunction()) {
    // Compiled function case: Execute the function and jump to the
    // continuation.

    // Push frame.
    StackMgr.pushNativeFrame(Func,         // Function instance
                             RetIt,        // Return PC
                             ArgsN,        // Only args, no locals in stack
                             RetsN,        // Returns num
                             IsTailCall,   // For tail-call
                             IsNativeEntry // For native entry
    );

    // Prepare arguments.
    Span<ValVariant> Args = StackMgr.getTopSpan(ArgsN);
    std::vector<ValVariant> Rets(RetsN);
    SavedThreadLocal Saved(*this, StackMgr, Func);

    ErrCode Err;
    try {
      // Get symbol and execute the function.
      Fault FaultHandler;
      uint32_t Code = PREPARE_FAULT(FaultHandler);
      if (Code != 0) {
        auto InnerStackTrace = FaultHandler.stacktrace();
        {
          std::array<void *, 256> Buffer;
          auto OuterStackTrace = stackTrace(Buffer);
          while (!OuterStackTrace.empty() && !InnerStackTrace.empty() &&
                 InnerStackTrace[InnerStackTrace.size() - 1] ==
                     OuterStackTrace[OuterStackTrace.size() - 1]) {
            InnerStackTrace = InnerStackTrace.first(InnerStackTrace.size() - 1);
            OuterStackTrace = OuterStackTrace.first(OuterStackTrace.size() - 1);
          }
        }
        auto LiveModules = collectLiveModules(StackMgr);
        StackTraceSize =
            compiledStackTrace(LiveModules, InnerStackTrace, StackTrace).size();
        Err = ErrCode(static_cast<ErrCategory>(Code >> 24), Code);
      } else {
        auto &Wrapper = FuncType.getSymbol();
        Wrapper(
            &const_cast<Runtime::Instance::ModuleInstance *>(Func.getModule())
                 ->ModCtx,
            &ExecutionContext, Func.getSymbol().get(), Args.data(),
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
      // The trace still names the functions that this one called without a
      // frame; a compiled caller replaces it with its own.
      generateCoredump(StackMgr, {}, Err);
      return Unexpect(Err);
    }

    if (unlikely(PendingExn.TagInst != nullptr)) {
      // The exception escapes this frame: discard it, then hand off to the
      // native caller or continue the handler walk in the interpreter caller.
      const bool FromNative = StackMgr.isTopFrameNativeEntry();
      addExceptionModule(Func.getModule());
      // Push the dummy results for popping the frame, then drop them because
      // the escaping exception produces no results.
      for (uint32_t I = 0; I < RetsN; ++I) {
        StackMgr.push(Rets[I]);
      }
      AST::Instruction ResumePC = StackMgr.popFrame();
      StackMgr.eraseValueStack(RetsN, 0);
      if (FromNative) {
        return Unexpect(ErrCode::Value::PendingException);
      }
      auto &TagInst = *PendingExn.TagInst;
      const auto *ExnInst = PendingExn.Inst;
      StackMgr.pushValVec(PendingExn.getPayload());
      PendingExn = {};
      return throwException(StackMgr, TagInst, ResumePC, ExnInst);
    }

    // Push returns back to the stack.
    for (uint32_t I = 0; I < Rets.size(); ++I) {
      StackMgr.push(Rets[I]);
    }

    // As in the host case, pop the frame and return its resume point.
    return StackMgr.popFrame();
  } else {
    // WASM interpreter case: Jump to the start of the function body.

    // Push local variables into the stack.
    for (auto &Def : Func.getLocals()) {
      if (Def.second.isRefType()) {
        for (uint32_t I = 0; I < Def.first; I++) {
          StackMgr.push(RefVariant());
        }
      } else {
        for (uint32_t I = 0; I < Def.first; I++) {
          StackMgr.push(ValueFromType(Def.second));
        }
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

    // For the WASM interpreter case, the continuation will be the start of the
    // function body.
    return Instrs.begin();
  }
}

void Executor::addExceptionModule(
    const Runtime::Instance::ModuleInstance *Module) const noexcept {
  if (Conf.getRuntimeConfigure().isEnableCoredump() && Module != nullptr &&
      std::find(ExceptionModules.begin(), ExceptionModules.end(), Module) ==
          ExceptionModules.end()) {
    ExceptionModules.push_back(Module);
  }
}

void Executor::generateCoredump(
    const Runtime::StackManager &StackMgr, AST::Instruction PC, ErrCode Code,
    const Runtime::Instance::ModuleInstance *Entry) noexcept {
  // An exception may still be caught; it is dumped once it is uncaught.
  if (CoredumpGenerated || !Conf.getRuntimeConfigure().isEnableCoredump() ||
      Code.getErrCodePhase() != WasmPhase::Execution ||
      Code == ErrCode::Value::PendingException) {
    return;
  }
  std::vector<const Runtime::Instance::ModuleInstance *> Modules;
  // The wasmgdb layout does not restore, and wasmgdb reads the first memory
  // only, so the modules of the execution come first there.
  if (CoredumpModulesHandler &&
      !Conf.getRuntimeConfigure().isCoredumpWasmgdb()) {
    Modules = CoredumpModulesHandler();
  }
  for (const auto &Frame : StackMgr.getFramesSpan()) {
    Modules.push_back(Frame.Module);
  }
  Modules.push_back(Entry);
  // A compiled function calls through a table without a frame, so its module
  // is known from the stack trace only. A trace left by another invocation
  // may name modules that are gone, so only the live ones are taken.
  const auto Live = collectLiveModules(StackMgr, Entry);
  for (const auto &Trace : getRecordedStackTrace()) {
    if (std::find(Live.begin(), Live.end(), Trace.Module) != Live.end()) {
      Modules.push_back(Trace.Module);
    }
  }
  // An exception is known to be uncaught after its unwinding has popped the
  // frames. Their modules are dumped; the frames themselves are not kept yet,
  // so the corestack section of an uncaught exception lists none.
  if (Code == ErrCode::Value::UncaughtException) {
    for (const auto *Mod : ExceptionModules) {
      if (std::find(Live.begin(), Live.end(), Mod) != Live.end()) {
        Modules.push_back(Mod);
      }
    }
  }
  Coredump::Request Req;
  Req.Modules = Modules;
  Req.Stack = &StackMgr;
  Req.PC = PC;
  Req.ForWasmgdb = Conf.getRuntimeConfigure().isCoredumpWasmgdb();
  // A failure is not retried by the callers that the error passes.
  CoredumpGenerated = true;
  static_cast<void>(Coredump::generate(Req));
}

std::vector<const Runtime::Instance::ModuleInstance *>
Executor::collectLiveModules(
    const Runtime::StackManager &StackMgr,
    const Runtime::Instance::ModuleInstance *Seed) const noexcept {
  std::vector<const Runtime::Instance::ModuleInstance *> Modules;
  std::unordered_set<const Runtime::Instance::ModuleInstance *> Seen;
  auto AddModule = [&](const Runtime::Instance::ModuleInstance *M) {
    if (M != nullptr && Seen.insert(M).second) {
      Modules.push_back(M);
    }
  };

  for (const auto &Frame : StackMgr.getFramesSpan()) {
    AddModule(Frame.Module);
  }
  AddModule(Seed);

  std::unordered_set<Runtime::StoreManager *> Stores;
  auto GatherStores = [&](const Runtime::Instance::ModuleInstance *M) {
    if (M == nullptr) {
      return;
    }
    std::shared_lock Lock(M->Mutex);
    for (const auto &Entry : M->LinkedStore) {
      Stores.insert(Entry.first.first);
    }
  };

  const size_t SeedCount = Modules.size();
  for (size_t I = 0; I < SeedCount; ++I) {
    GatherStores(Modules[I]);
    for (const auto *Func : Modules[I]->getFunctionInstances()) {
      if (Func != nullptr) {
        GatherStores(Func->getModule());
      }
    }
    // A call through an imported table reaches a module that exports no
    // function to this one.
    for (const auto *Table : Modules[I]->getTableInstances()) {
      if (Table != nullptr) {
        GatherStores(Table->getModule());
      }
    }
  }

  for (auto *Store : Stores) {
    Store->getModuleList([&AddModule](const auto &NamedMod) {
      for (const auto &Entry : NamedMod) {
        AddModule(Entry.second);
      }
    });
  }

  // The providers of the imports stay alive after they are unregistered. They
  // come last, to keep the order of the registered modules.
  for (size_t I = 0; I < SeedCount; ++I) {
    for (const auto *Func : Modules[I]->getFunctionInstances()) {
      if (Func != nullptr) {
        AddModule(Func->getModule());
      }
    }
    for (const auto *Table : Modules[I]->getTableInstances()) {
      if (Table != nullptr) {
        AddModule(Table->getModule());
      }
    }
  }
  return Modules;
}

Expect<AST::Instruction>
Executor::branchToLabel(Runtime::StackManager &StackMgr,
                        const AST::Instruction::JumpDescriptor &JumpDesc,
                        AST::Instruction From) noexcept {
  // Check the stop token.
  if (unlikely(StopToken.exchange(0, std::memory_order_relaxed))) {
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
  return PC;
}

Expect<AST::Instruction> Executor::throwException(
    Runtime::StackManager &StackMgr, Runtime::Instance::TagInstance &TagInst,
    AST::Instruction PC,
    const Runtime::Instance::ExceptionInstance *ExnInst) noexcept {
  StackMgr.removeInactiveHandler(PC);
  auto AssocValSize = TagInst.getTagType().getAssocValSize();
  while (true) {
    if (Conf.getRuntimeConfigure().isEnableCoredump()) {
      // Remember the modules of the frames that the walk below pops.
      const auto Frames = StackMgr.getFramesSpan();
      for (auto It = Frames.rbegin(); It != Frames.rend(); ++It) {
        addExceptionModule(It->Module);
        if (!It->HandlerStack.empty() || It->NativeEntry) {
          break;
        }
      }
    }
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
        const Runtime::Instance::ExceptionInstance *Inst = ExnInst;
        if (Inst == nullptr) {
          auto *ModInst = const_cast<Runtime::Instance::ModuleInstance *>(
              StackMgr.getModule());
          EXPECTED_TRY(Inst, ModInst->newException(
                                 &TagInst, StackMgr.getTopSpan(AssocValSize)));
        }
        if (C.IsAll) {
          StackMgr.eraseValueStack(AssocValSize, 0);
        }
        StackMgr.push(RefVariant::makeException(Inst));
      } else if (C.IsAll) {
        StackMgr.eraseValueStack(AssocValSize, 0);
      }
      ExceptionModules.clear();
      // When an exception is caught, branch from the try_table instruction.
      return branchToLabel(StackMgr, C.Jump, Handler->Try);
    }
  }
  if (StackMgr.isTopFrameNativeEntry()) {
    // Stopped at a frame entered from the native code: record the exception
    // as pending and restore the stack; the native caller continues it.
    PendingExn.TagInst = &TagInst;
    PendingExn.Inst = ExnInst;
    PendingExn.setPayload(StackMgr.getTopSpan(AssocValSize));
    // Push the dummy results for popping the frame, then drop them because
    // the escaping exception produces no results.
    const uint32_t Arity = StackMgr.getFramesSpan().back().Arity;
    for (uint32_t I = 0; I < Arity; ++I) {
      StackMgr.push(ValVariant());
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

void Executor::cleanNumericVal(ValVariant &Val,
                               const ValType &Type) const noexcept {
  if (Type.isNumType()) {
    switch (Type.getCode()) {
    case TypeCode::I32: {
      uint32_t V = Val.get<uint32_t>();
      Val.emplace<uint128_t>(static_cast<uint128_t>(0U));
      Val.emplace<uint32_t>(V);
      break;
    }
    case TypeCode::F32: {
      float V = Val.get<float>();
      Val.emplace<uint128_t>(static_cast<uint128_t>(0U));
      Val.emplace<float>(V);
      break;
    }
    case TypeCode::I64: {
      uint64_t V = Val.get<uint64_t>();
      Val.emplace<uint128_t>(static_cast<uint128_t>(0U));
      Val.emplace<uint64_t>(V);
      break;
    }
    case TypeCode::F64: {
      double V = Val.get<double>();
      Val.emplace<uint128_t>(static_cast<uint128_t>(0U));
      Val.emplace<double>(V);
      break;
    }
    default:
      break;
    }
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

Expect<RefHeap::DataView> ModuleInstance::newData(HeapKind Kind,
                                                  uint32_t TypeIdx,
                                                  uint32_t Length,
                                                  uint64_t FieldBytes) {
  EXPECTED_TRY(auto *Heap, RefHeap::tryGetGlobal());
  EXPECTED_TRY(auto Data, Heap->makeData(Kind, getCanonicalTypeId(TypeIdx),
                                         Length, FieldBytes));
  std::unique_lock Lock(Mutex);
  try {
    OwnedDataSlots.push_back(std::move(Data.Slot));
  } catch (const std::bad_alloc &) {
    return Unexpect(ErrCode::Value::RefHeapFull);
  }
  return Data.View;
}

Expect<ExceptionInstance *>
ModuleInstance::newException(TagInstance *Tag, Span<const ValVariant> Payload) {
  std::vector<ValVariant> Values;
  try {
    Values.assign(Payload.begin(), Payload.end());
  } catch (const std::bad_alloc &) {
    return Unexpect(ErrCode::Value::RefHeapFull);
  }
  std::unique_lock Lock(Mutex);
  if (!reserveMore(OwnedExceptionInsts, 1)) {
    return Unexpect(ErrCode::Value::RefHeapFull);
  }
  EXPECTED_TRY(auto Inst, ExceptionInstance::create(Tag, std::move(Values)));
  OwnedExceptionInsts.push_back(std::move(Inst));
  return OwnedExceptionInsts.back().get();
}

} // namespace Runtime::Instance
} // namespace WasmEdge
