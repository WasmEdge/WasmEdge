// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "system/fault.h"

#include "common/config.h"
#include "common/defines.h"
#include "common/spdlog.h"
#include "gc/controller.h"
#include "runtime/sharedstate.h"
#include "system/coderange.h"
#include "system/stacktrace.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <csetjmp>
#include <csignal>
#include <cstdint>
#include <mutex>
#include <new>

#if WASMEDGE_OS_WINDOWS
#include "system/winapi.h"
#include <malloc.h>
#elif WASMEDGE_OS_MACOS
#include <pthread.h>
#include <sys/ucontext.h>
#else
#include <pthread.h>
#include <ucontext.h>
#endif

namespace WasmEdge {

/// Access of the handlers to the private members of a target.
struct FaultAccess {
  [[noreturn]] static void jump(Fault &Target, ErrCode Error) noexcept {
    // The checked longjmp of glibc on ARM loses its value when it leaves an
    // alternate stack, so the target keeps the code.
    Target.Code = Error.operator uint32_t();
#if WASMEDGE_OS_WINDOWS
    // With a frame, longjmp unwinds each frame that it skips, and the unwind
    // ends the process at a noexcept function. Without one it only jumps, as
    // _longjmp does.
    reinterpret_cast<_JUMP_BUFFER *>(&Target.Buffer)->Frame = 0;
    longjmp(Target.Buffer, 1);
#else
    _longjmp(Target.Buffer, 1);
#endif
  }

#if WASMEDGE_OS_MACOS
  static void setResumeMask(Fault &Target, const sigset_t &Mask) noexcept {
    Target.ResumeMask = Mask;
    Target.HasResumeMask = true;
  }
#endif
};

namespace {

/// Whether the whole header of a shadow record at `Address` is in memory where
/// the thread of `D` keeps shadow records: its native stack, or one entry of
/// its record-allocation array. Async-signal-safe.
bool isRecordInBounds(const ThreadDispatch &D, uintptr_t Address) noexcept {
  if (Address % alignof(GC::ShadowFrame) != 0) {
    return false;
  }
  const uintptr_t End = Address + sizeof(GC::ShadowFrame);
  if (End < Address) {
    return false;
  }
  if (D.StackLow < D.StackHigh && D.StackLow <= Address && End <= D.StackHigh) {
    return true;
  }
  const uint32_t Count = std::min(
      D.AllocationCount.load(std::memory_order_relaxed), kMaxShadowRecords);
  std::atomic_signal_fence(std::memory_order_acquire);
  for (uint32_t Index = 0; Index < Count; ++Index) {
    const auto &Allocation = D.Allocations[Index];
    if (Allocation.Begin <= Address && End <= Allocation.End) {
      return true;
    }
  }
  return false;
}

/// Write the trace of a fault to the diagnostic buffer of `D`: the trap code,
/// the program counter, and a copy of the shadow chain unless `PCOnly`. A
/// record that fails its bounds check leaves the program counter only.
/// Async-signal-safe.
void capture(ThreadDispatch &D, ErrCode::Value Error, uintptr_t PC,
             bool PCOnly) noexcept {
  auto &Buffer = D.Diagnostics;
  Buffer.Code = Error;
  Buffer.PC = PC;
  Buffer.Count = 0;
  Buffer.PCOnly = PCOnly;
  if (PCOnly || D.Shadow == nullptr) {
    return;
  }
  const auto *Record = D.Shadow->load(std::memory_order_acquire);
  while (Record != nullptr && Buffer.Count < kMaxDiagnosticRecords) {
    const auto Address = reinterpret_cast<uintptr_t>(Record);
    if (!isRecordInBounds(D, Address)) {
      Buffer.Count = 0;
      Buffer.PCOnly = true;
      return;
    }
    Buffer.Records[Buffer.Count++] = DiagnosticRecord{Address};
    Record = Record->Prev;
  }
}

#if !WASMEDGE_OS_WINDOWS
/// Whether a fault that touched `Address` at the stack pointer `SP` leaves the
/// program counter only in its trace: the address is in the stack guard, or
/// the stack pointer is near the stack limit.
bool isNearStackEnd(const ThreadDispatch &D, uintptr_t Address,
                    uintptr_t SP) noexcept {
  if (D.GuardLow < D.GuardHigh && Address >= D.GuardLow &&
      Address < D.GuardHigh) {
    return true;
  }
  return D.StackLimit != 0 && SP < D.StackLimit + kStackMargin;
}

/// Whether a guest fault that happened at the stack pointer `SP` and touched
/// `Address` is a stack exhaustion.
bool isStackExhaustion(const ThreadDispatch &D, uintptr_t Address,
                       uintptr_t SP) noexcept {
  if (D.GuardLow < D.GuardHigh && Address >= D.GuardLow &&
      Address < D.GuardHigh) {
    return true;
  }
  const bool NearLimit = D.StackLimit != 0 && SP < D.StackLimit + kStackMargin;
  const bool NearSP =
      Address + kStackMargin >= SP && Address <= SP + kStackMargin;
  return NearLimit && NearSP;
}
#endif

/// The code ranges that the handlers of this copy test. Set at the first
/// install, before any handler of this copy is installed.
std::atomic<const CodeRangeTable *> OwnRanges{nullptr};

bool isGuestCode(uintptr_t PC) noexcept {
  const auto *Ranges = OwnRanges.load(std::memory_order_acquire);
  return Ranges != nullptr && Ranges->contains(PC);
}

/// Whether every handler of this copy is installed, and no library can remove
/// one of them as `HandlerState::CanReturn` tells. It never clears.
std::atomic<bool> AllInstalled{false};

#if WASMEDGE_OS_WINDOWS

/// The handle of the vectored handler of this copy, or null.
void *HandlerHandle = nullptr;
std::mutex InstallMutex;

winapi::LONG_ WASMEDGE_WINAPI_WINAPI_CC
vectoredExceptionHandler(winapi::PEXCEPTION_POINTERS_ ExceptionInfo) {
  auto *const D = Dispatch::getOwn();
  if (D == nullptr || !D->Active.load(std::memory_order_relaxed) ||
      D->Target == nullptr) {
    return winapi::EXCEPTION_CONTINUE_SEARCH_;
  }
  const auto *Record = ExceptionInfo->ExceptionRecord;
  ErrCode Error;
  switch (Record->ExceptionCode) {
  case winapi::EXCEPTION_ACCESS_VIOLATION_:
    Error = ErrCode::Value::MemoryOutOfBounds;
    break;
  case winapi::EXCEPTION_INT_DIVIDE_BY_ZERO_:
    Error = ErrCode::Value::DivideByZero;
    break;
  case winapi::EXCEPTION_INT_OVERFLOW_:
    Error = ErrCode::Value::IntegerOverflow;
    break;
  case winapi::EXCEPTION_STACK_OVERFLOW_:
    Error = ErrCode::Value::CallStackExhausted;
    break;
  default:
    return winapi::EXCEPTION_CONTINUE_SEARCH_;
  }
  const auto PC = reinterpret_cast<uintptr_t>(Record->ExceptionAddress);
  if (!isGuestCode(PC)) {
    return winapi::EXCEPTION_CONTINUE_SEARCH_;
  }
  const bool IsExhausted = Error == ErrCode::Value::CallStackExhausted;
  if (IsExhausted) {
    D->NeedsStackReset = true;
  }
  capture(*D, Error.getEnum(), PC, IsExhausted);
  FaultAccess::jump(*D->Target, Error);
}

#else

constexpr int kSignals[] = {SIGSEGV, SIGBUS, SIGFPE};
constexpr size_t kSignalCount = std::size(kSignals);

/// The install state of the handlers of this copy. Never destroyed, because a
/// handler can run during the exit of the process.
struct HandlerState {
  std::mutex Mutex;
  /// Whether the handler of each signal is installed.
  std::atomic<bool> Installed[kSignalCount] = {};
  /// The action that the handler of each signal replaced. It does not change
  /// after the install of the handler.
  struct sigaction Saved[kSignalCount] = {};
  /// Whether `keepHandlers` ran a function that replaced the action of each
  /// signal before the install of the handler. The library of that function can
  /// put back the action in `Returned` later, which removes the handler.
  /// Neither changes after the install of the handler.
  std::atomic<bool> CanReturn[kSignalCount] = {};
  struct sigaction Returned[kSignalCount] = {};
};
std::atomic<HandlerState *> Handlers{nullptr};

HandlerState &getHandlerState() noexcept {
  static HandlerState *const State = [] {
    auto *S = new HandlerState();
    Handlers.store(S, std::memory_order_release);
    return S;
  }();
  return *State;
}

/// Whether the kernel sent `Signal` for a fault. macOS gives a signal that a
/// process sent the same code, but the address is null unless the thread had a
/// page fault after its last system call.
bool isKernelFault(int Signal, const siginfo_t &Info) noexcept {
  const int Code = Info.si_code;
#if WASMEDGE_OS_MACOS
  if (Signal != SIGFPE && Info.si_addr == nullptr) {
    return false;
  }
#endif
  switch (Signal) {
  case SIGSEGV:
    return Code == SEGV_MAPERR || Code == SEGV_ACCERR;
  case SIGBUS:
    return Code == BUS_ADRALN || Code == BUS_ADRERR || Code == BUS_OBJERR;
  case SIGFPE:
    return Code == FPE_INTDIV || Code == FPE_INTOVF;
  default:
    return false;
  }
}

struct Registers {
  uintptr_t PC = 0;
  uintptr_t SP = 0;
};

/// The program counter and the stack pointer of the interrupted code.
Registers getRegisters([[maybe_unused]] const void *Context) noexcept {
  const auto *UC = static_cast<const ucontext_t *>(Context);
  Registers R;
#if WASMEDGE_OS_LINUX
#if defined(__x86_64__)
  R.PC = static_cast<uintptr_t>(UC->uc_mcontext.gregs[REG_RIP]);
  R.SP = static_cast<uintptr_t>(UC->uc_mcontext.gregs[REG_RSP]);
#elif defined(__i386__)
  R.PC = static_cast<uintptr_t>(UC->uc_mcontext.gregs[REG_EIP]);
  R.SP = static_cast<uintptr_t>(UC->uc_mcontext.gregs[REG_ESP]);
#elif defined(__aarch64__)
  R.PC = static_cast<uintptr_t>(UC->uc_mcontext.pc);
  R.SP = static_cast<uintptr_t>(UC->uc_mcontext.sp);
#elif defined(__arm__)
  R.PC = static_cast<uintptr_t>(UC->uc_mcontext.arm_pc);
  R.SP = static_cast<uintptr_t>(UC->uc_mcontext.arm_sp);
#elif defined(__riscv)
  R.PC = static_cast<uintptr_t>(UC->uc_mcontext.__gregs[0]);
  R.SP = static_cast<uintptr_t>(UC->uc_mcontext.__gregs[2]);
#elif defined(__s390x__)
  R.PC = static_cast<uintptr_t>(UC->uc_mcontext.psw.addr);
  R.SP = static_cast<uintptr_t>(UC->uc_mcontext.gregs[15]);
#elif defined(__powerpc64__)
  R.PC = static_cast<uintptr_t>(UC->uc_mcontext.gp_regs[32]);
  R.SP = static_cast<uintptr_t>(UC->uc_mcontext.gp_regs[1]);
#elif defined(__loongarch64)
  R.PC = static_cast<uintptr_t>(UC->uc_mcontext.__pc);
  R.SP = static_cast<uintptr_t>(UC->uc_mcontext.__gregs[3]);
#else
#error "The program counter of a fault is unknown on this target."
#endif
#elif WASMEDGE_OS_MACOS
#if defined(__x86_64__)
  R.PC = static_cast<uintptr_t>(UC->uc_mcontext->__ss.__rip);
  R.SP = static_cast<uintptr_t>(UC->uc_mcontext->__ss.__rsp);
#elif defined(__aarch64__)
  R.PC = static_cast<uintptr_t>(
      __darwin_arm_thread_state64_get_pc(UC->uc_mcontext->__ss));
  R.SP = static_cast<uintptr_t>(
      __darwin_arm_thread_state64_get_sp(UC->uc_mcontext->__ss));
#else
#error "The program counter of a fault is unknown on this target."
#endif
#endif
  return R;
}

#if WASMEDGE_OS_MACOS

/// The code place of the last ignored signal, and how many came from there.
std::atomic<uintptr_t> IgnoredPlace{0};
std::atomic<uint32_t> IgnoredCount{0};
constexpr uint32_t kMaxIgnored = 16;

/// Whether an ignored signal is a fault at a null address. One signal does not
/// show it, but a fault comes again from the same place at once. A signal that
/// a thread sends to itself has the exception record of a system call.
bool isRepeatedFault(const void *Context) noexcept {
  const auto &State =
      static_cast<const ucontext_t *>(Context)->uc_mcontext->__es;
#if defined(__x86_64__)
  const bool IsAbort = State.__trapno == 14;
#elif defined(__aarch64__)
  // An instruction abort or a data abort of the user mode.
  const auto Class = State.__esr >> 26;
  const bool IsAbort = Class == 0x20 || Class == 0x24;
#endif
  if (!IsAbort) {
    return false;
  }
  const auto R = getRegisters(Context);
  const uintptr_t Place = R.PC ^ (R.SP << 1);
  if (IgnoredPlace.exchange(Place, std::memory_order_relaxed) != Place) {
    IgnoredCount.store(0, std::memory_order_relaxed);
    return false;
  }
  return IgnoredCount.fetch_add(1, std::memory_order_relaxed) >= kMaxIgnored;
}

#endif

/// Give the signal to the action that the handler replaced.
void forward(const HandlerState &State, size_t Index, int Signal,
             siginfo_t *Info, void *Context) noexcept {
  const struct sigaction &Prev = State.Saved[Index];
  bool IsKernelFault = isKernelFault(Signal, *Info);
#if WASMEDGE_OS_MACOS
  if (Prev.sa_handler == SIG_IGN && !IsKernelFault) {
    IsKernelFault = isRepeatedFault(Context);
  }
#endif
  if (Prev.sa_handler != SIG_IGN && Prev.sa_handler != SIG_DFL) {
    if ((Prev.sa_flags & SA_SIGINFO) != 0) {
      Prev.sa_sigaction(Signal, Info, Context);
    } else {
      Prev.sa_handler(Signal);
    }
    return;
  }
  if (Prev.sa_handler == SIG_IGN && !IsKernelFault) {
    return;
  }
  // The default action ends the process. A kernel fault repeats after the
  // return, and the signal stays blocked here until the return.
  struct sigaction Default{};
  Default.sa_handler = SIG_DFL;
  sigemptyset(&Default.sa_mask);
  sigaction(Signal, &Default, nullptr);
  if (!IsKernelFault) {
    raise(Signal);
  }
}

#if WASMEDGE_OS_MACOS

/// The distance between the frame of `resumeFrom` and the stack pointer of
/// `resumeAtTarget`.
constexpr uintptr_t kResumeGap = 4096;

/// Jump to `Target` with `Error`. A guest fault returns from the handler to
/// here, so that the return of the kernel restores the alternate stack state
/// of the thread.
[[noreturn]] void resumeAtTarget(Fault *Target, uintptr_t Error) noexcept {
  FaultAccess::jump(*Target, static_cast<ErrCode::Value>(Error));
}

/// Make the return of the handler run `resumeAtTarget` with `Target` and
/// `Error`, on the stack of the handler below this frame. That stack is free
/// after the return. Every signal stays blocked until `Fault::recover` sets
/// the mask of the interrupted code, so no signal frame lands on that stack.
void resumeFrom(void *Context, Fault &Target, ErrCode::Value Error) noexcept {
  auto *const UC = static_cast<ucontext_t *>(Context);
  FaultAccess::setResumeMask(Target, UC->uc_sigmask);
  sigfillset(&UC->uc_sigmask);
  uintptr_t SP =
      (reinterpret_cast<uintptr_t>(__builtin_frame_address(0)) - kResumeGap) &
      ~uintptr_t(15);
  const auto Arg0 = reinterpret_cast<uintptr_t>(&Target);
  const auto Arg1 = static_cast<uintptr_t>(Error);
#if defined(__x86_64__)
  SP -= sizeof(uintptr_t);
  *reinterpret_cast<uintptr_t *>(SP) = 0;
  UC->uc_mcontext->__ss.__rip = reinterpret_cast<uintptr_t>(&resumeAtTarget);
  UC->uc_mcontext->__ss.__rsp = SP;
  UC->uc_mcontext->__ss.__rdi = Arg0;
  UC->uc_mcontext->__ss.__rsi = Arg1;
#elif defined(__aarch64__)
  __darwin_arm_thread_state64_set_pc_fptr(UC->uc_mcontext->__ss,
                                          &resumeAtTarget);
  __darwin_arm_thread_state64_set_sp(UC->uc_mcontext->__ss, SP);
  UC->uc_mcontext->__ss.__x[0] = Arg0;
  UC->uc_mcontext->__ss.__x[1] = Arg1;
#else
#error "The resume of a fault is unknown on this target."
#endif
}

#endif

void signalHandler(int Signal, siginfo_t *Info, void *Context) {
  const int SavedErrno = errno;
  auto *const D = Dispatch::getOwn();
  if (D != nullptr && D->Active.load(std::memory_order_relaxed) &&
      D->Target != nullptr && isKernelFault(Signal, *Info)) {
    const auto R = getRegisters(Context);
    if (isGuestCode(R.PC)) {
      const auto Address = reinterpret_cast<uintptr_t>(Info->si_addr);
      ErrCode::Value Error;
      if (Signal == SIGFPE) {
        Error = Info->si_code == FPE_INTDIV ? ErrCode::Value::DivideByZero
                                            : ErrCode::Value::IntegerOverflow;
      } else if (isStackExhaustion(*D, Address, R.SP)) {
        Error = ErrCode::Value::CallStackExhausted;
      } else {
        Error = ErrCode::Value::MemoryOutOfBounds;
      }
      capture(*D, Error, R.PC, isNearStackEnd(*D, Address, R.SP));
#if WASMEDGE_OS_MACOS
      resumeFrom(Context, *D->Target, Error);
      errno = SavedErrno;
      return;
#else
      pthread_sigmask(SIG_SETMASK,
                      &static_cast<const ucontext_t *>(Context)->uc_sigmask,
                      nullptr);
      FaultAccess::jump(*D->Target, Error);
#endif
    }
  }
  const auto *State = Handlers.load(std::memory_order_acquire);
  for (size_t I = 0; I < kSignalCount; ++I) {
    if (kSignals[I] == Signal) {
      forward(*State, I, Signal, Info, Context);
      break;
    }
  }
  errno = SavedErrno;
}

bool isSameAction(const struct sigaction &L,
                  const struct sigaction &R) noexcept {
  if ((L.sa_flags & SA_SIGINFO) != (R.sa_flags & SA_SIGINFO)) {
    return false;
  }
  return (L.sa_flags & SA_SIGINFO) != 0 ? L.sa_sigaction == R.sa_sigaction
                                        : L.sa_handler == R.sa_handler;
}

/// Whether a library put back the action that it saved before the install of
/// the handler of the signal at `Index`. The handler must be installed.
bool isHandlerLost(const HandlerState &State, size_t Index) noexcept {
  struct sigaction Current{};
  return State.CanReturn[Index].load(std::memory_order_relaxed) &&
         sigaction(kSignals[Index], nullptr, &Current) == 0 &&
         isSameAction(Current, State.Returned[Index]);
}

#endif

} // namespace

Fault::Fault(ThreadDispatch &D) noexcept
    : Dispatch(D), Prev(D.Target), SavedThis(D.This), SavedStack(D.Stack),
      SavedContext(D.Context), SavedUnwind(D.Unwind), SavedShadow(D.Shadow),
      SavedStackLimit(D.StackLimit),
      SavedAllocations(D.AllocationCount.load(std::memory_order_relaxed)),
      SavedActive(D.Active.load(std::memory_order_relaxed)) {
  D.Target = this;
}

Fault::~Fault() noexcept { Dispatch.Target = Prev; }

void Fault::recover() noexcept {
  Dispatch.This = SavedThis;
  Dispatch.Stack = SavedStack;
  Dispatch.Context = SavedContext;
  Dispatch.Unwind = SavedUnwind;
  Dispatch.Shadow = SavedShadow;
  Dispatch.StackLimit = SavedStackLimit;
  Dispatch.AllocationCount.store(SavedAllocations, std::memory_order_relaxed);
  std::atomic_signal_fence(std::memory_order_release);
  Dispatch.Target = this;
  Dispatch.Active.store(SavedActive, std::memory_order_relaxed);
#if WASMEDGE_OS_MACOS
  if (HasResumeMask) {
    HasResumeMask = false;
    pthread_sigmask(SIG_SETMASK, &ResumeMask, nullptr);
  }
#endif
#if WASMEDGE_OS_WINDOWS
  if (Dispatch.NeedsStackReset) {
    Dispatch.NeedsStackReset = false;
    if (::_resetstkoflw() == 0) {
      Dispatch.IsStackBroken = true;
    }
  }
#endif
}

[[noreturn]] void Fault::emitFault(ErrCode Error) {
  auto *const D = getDispatch();
  assuming(D != nullptr && D->Target != nullptr);
  auto &Target = *D->Target;
  std::array<void *, 64> Frames;
  uintptr_t PC = 0;
  const auto &Ranges = Runtime::getSharedState().CodeRanges;
  for (void *Frame : stackTrace(Frames)) {
    const auto Address = reinterpret_cast<uintptr_t>(Frame) - 1;
    if (Ranges.contains(Address)) {
      PC = Address;
      break;
    }
  }
  capture(*D, Error.getEnum(), PC, false);
  if (!D->Active.load(std::memory_order_relaxed) &&
      Target.LeaveNative != nullptr) {
    Target.LeaveNative(Target.LeaveNativeData);
  }
  FaultAccess::jump(Target, Error);
}

Expect<void> Fault::installHandlers() noexcept {
  if (likely(AllInstalled.load(std::memory_order_acquire))) {
    return {};
  }
#if WASMEDGE_OS_WINDOWS
  const std::lock_guard Lock(InstallMutex);
  if (HandlerHandle != nullptr) {
    return {};
  }
  if (!Runtime::keepOwnImage()) {
    return Unexpect(ErrCode::Value::RuntimeInitFailed);
  }
  OwnRanges.store(&Runtime::getSharedState().CodeRanges,
                  std::memory_order_release);
  HandlerHandle =
      winapi::AddVectoredExceptionHandler(1, &vectoredExceptionHandler);
  if (HandlerHandle == nullptr) {
    spdlog::error("The handler of compiled code faults cannot be added."sv);
    return Unexpect(ErrCode::Value::RuntimeInitFailed);
  }
  AllInstalled.store(true, std::memory_order_release);
  return {};
#else
  auto &State = getHandlerState();
  const auto IsDone = [&State]() noexcept {
    for (size_t I = 0; I < kSignalCount; ++I) {
      if (!State.Installed[I].load(std::memory_order_acquire) ||
          isHandlerLost(State, I)) {
        return false;
      }
    }
    return true;
  };
  if (IsDone()) {
    return {};
  }
  const std::lock_guard Lock(State.Mutex);
  if (OwnRanges.load(std::memory_order_relaxed) == nullptr) {
    if (!Runtime::keepOwnImage()) {
      spdlog::error("The runtime cannot stay loaded for its fault "
                    "handlers."sv);
      return Unexpect(ErrCode::Value::RuntimeInitFailed);
    }
    OwnRanges.store(&Runtime::getSharedState().CodeRanges,
                    std::memory_order_release);
  }
  struct sigaction New{};
  New.sa_sigaction = &signalHandler;
  New.sa_flags = SA_SIGINFO | SA_ONSTACK;
  sigemptyset(&New.sa_mask);
  bool CanLose = false;
  for (size_t I = 0; I < kSignalCount; ++I) {
    CanLose |= State.CanReturn[I].load(std::memory_order_relaxed);
    const bool IsInstalled = State.Installed[I].load(std::memory_order_relaxed);
    if (IsInstalled && !isHandlerLost(State, I)) {
      continue;
    }
    const int Signal = kSignals[I];
    if (!IsInstalled && sigaction(Signal, nullptr, &State.Saved[I]) != 0) {
      spdlog::error("The action of signal {} cannot be read."sv, Signal);
      return Unexpect(ErrCode::Value::RuntimeInitFailed);
    }
    struct sigaction Replaced{};
    if (sigaction(Signal, &New, &Replaced) != 0) {
      spdlog::error("The handler of signal {} cannot be installed."sv, Signal);
      return Unexpect(ErrCode::Value::RuntimeInitFailed);
    }
    if (!isSameAction(Replaced,
                      IsInstalled ? State.Returned[I] : State.Saved[I])) {
      spdlog::error("The action of signal {} changed during the install of "
                    "the handler. The new action gets no fault."sv,
                    Signal);
    }
    State.Installed[I].store(true, std::memory_order_release);
  }
  if (!CanLose) {
    AllInstalled.store(true, std::memory_order_release);
  }
  return {};
#endif
}

void Fault::keepHandlers(void (*F)(const void *), const void *Data) {
#if WASMEDGE_OS_WINDOWS
  F(Data);
#else
  struct ActionKeeper {
    explicit ActionKeeper(HandlerState &S) noexcept : State(S) {
      for (size_t I = 0; I < kSignalCount; ++I) {
        IsRead[I] = sigaction(kSignals[I], nullptr, &Before[I]) == 0;
      }
    }
    ~ActionKeeper() noexcept {
      for (size_t I = 0; I < kSignalCount; ++I) {
        struct sigaction After{};
        if (IsRead[I] && sigaction(kSignals[I], nullptr, &After) == 0 &&
            !isSameAction(After, Before[I])) {
          sigaction(kSignals[I], &Before[I], nullptr);
          if (!State.Installed[I].load(std::memory_order_relaxed)) {
            State.Returned[I] = Before[I];
            State.CanReturn[I].store(true, std::memory_order_relaxed);
          }
        }
      }
    }
    HandlerState &State;
    struct sigaction Before[kSignalCount] = {};
    bool IsRead[kSignalCount] = {};
  };
  auto &State = getHandlerState();
  const std::lock_guard Lock(State.Mutex);
  const ActionKeeper Keeper(State);
  F(Data);
#endif
}

} // namespace WasmEdge
