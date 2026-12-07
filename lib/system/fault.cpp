// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "system/fault.h"

#include "common/config.h"
#include "common/defines.h"
#include "common/spdlog.h"
#include "system/stacktrace.h"

#include <atomic>
#include <csetjmp>
#include <csignal>
#include <cstdint>
#include <mutex>
#include <utility>

#if WASMEDGE_OS_WINDOWS
#include "system/winapi.h"
#endif

namespace WasmEdge {

namespace {

thread_local Fault *localHandler = nullptr;

#if defined(SA_SIGINFO)
struct sigaction PrevFPE {};
struct sigaction PrevBUS {};
struct sigaction PrevSEGV {};

struct sigaction &previousAction(int Signal) noexcept {
  switch (Signal) {
  case SIGFPE:
    return PrevFPE;
  case SIGBUS:
    return PrevBUS;
  case SIGSEGV:
    return PrevSEGV;
  default:
    assumingUnreachable();
  }
}

void forwardSignal(int Signal, siginfo_t *Siginfo, void *Context) noexcept {
  const struct sigaction &Prev = previousAction(Signal);
  if ((Prev.sa_flags & SA_SIGINFO) != 0 && Prev.sa_sigaction != nullptr) {
    Prev.sa_sigaction(Signal, Siginfo, Context);
    return;
  }
  if (Prev.sa_handler == SIG_IGN) {
    return;
  }
  if (Prev.sa_handler == SIG_DFL) {
    sigaction(Signal, &Prev, nullptr);
    std::raise(Signal);
    return;
  }
  if (Prev.sa_handler != nullptr) {
    Prev.sa_handler(Signal);
  }
}

void signalHandler(int Signal, siginfo_t *Siginfo, void *Context) {
  if (localHandler == nullptr) {
    forwardSignal(Signal, Siginfo, Context);
    return;
  }
  {
    // Unblock current signal
    sigset_t Set;
    sigemptyset(&Set);
    sigaddset(&Set, Signal);
    pthread_sigmask(SIG_UNBLOCK, &Set, nullptr);
  }
  switch (Signal) {
  case SIGBUS:
  case SIGSEGV:
    Fault::emitFault(ErrCode::Value::MemoryOutOfBounds);
  case SIGFPE:
    assuming(Siginfo->si_code == FPE_INTDIV);
    Fault::emitFault(ErrCode::Value::DivideByZero);
  default:
    assumingUnreachable();
  }
}

void enableHandler() noexcept {
  struct sigaction Action{};
  Action.sa_sigaction = &signalHandler;
  Action.sa_flags = SA_SIGINFO;
  sigaction(SIGFPE, &Action, &PrevFPE);
  sigaction(SIGBUS, &Action, &PrevBUS);
  sigaction(SIGSEGV, &Action, &PrevSEGV);
}

void disableHandler() noexcept {
  for (int Signal : {SIGFPE, SIGBUS, SIGSEGV}) {
    struct sigaction Current {};
    if (sigaction(Signal, nullptr, &Current) == 0 &&
        (Current.sa_flags & SA_SIGINFO) != 0 &&
        Current.sa_sigaction == &signalHandler) {
      sigaction(Signal, &previousAction(Signal), nullptr);
    }
  }
}

#elif WASMEDGE_OS_WINDOWS

winapi::LONG_ WASMEDGE_WINAPI_WINAPI_CC
vectoredExceptionHandler(winapi::PEXCEPTION_POINTERS_ ExceptionInfo) {
  const winapi::DWORD_ Code = ExceptionInfo->ExceptionRecord->ExceptionCode;
  switch (Code) {
  case winapi::EXCEPTION_INT_DIVIDE_BY_ZERO_:
    Fault::emitFault(ErrCode::Value::DivideByZero);
  case winapi::EXCEPTION_INT_OVERFLOW_:
    Fault::emitFault(ErrCode::Value::IntegerOverflow);
  case winapi::EXCEPTION_ACCESS_VIOLATION_:
    Fault::emitFault(ErrCode::Value::MemoryOutOfBounds);
  }
  return winapi::EXCEPTION_CONTINUE_EXECUTION_;
}

void *HandlerHandle = nullptr;

void enableHandler() noexcept {
  HandlerHandle =
      winapi::AddVectoredExceptionHandler(1, &vectoredExceptionHandler);
}

void disableHandler() noexcept {
  winapi::RemoveVectoredExceptionHandler(HandlerHandle);
}

#endif

#if defined(SA_SIGINFO)
std::once_flag HandlerOnce;
std::atomic_bool HandlerInstalled{false};

void increaseHandler() noexcept {
  std::call_once(HandlerOnce, []() noexcept {
    enableHandler();
    HandlerInstalled.store(true, std::memory_order_release);
  });
}

void decreaseHandler() noexcept {}

struct HandlerRestorer {
  ~HandlerRestorer() noexcept {
    if (HandlerInstalled.load(std::memory_order_acquire)) {
      disableHandler();
    }
  }
} Restorer;
#else
std::atomic_uint handlerCount = 0;

void increaseHandler() noexcept {
  if (handlerCount++ == 0) {
    enableHandler();
  }
}

void decreaseHandler() noexcept {
  if (--handlerCount == 0) {
    disableHandler();
  }
}
#endif

} // namespace

Fault::Fault() {
  Prev = std::exchange(localHandler, this);
  increaseHandler();
}

Fault::~Fault() noexcept {
  decreaseHandler();
  localHandler = std::exchange(Prev, nullptr);
}

[[noreturn]] void Fault::emitFault(ErrCode Error) {
  assuming(localHandler != nullptr);
  auto Buffer = stackTrace(localHandler->StackTraceBuffer);
  localHandler->StackTraceSize = Buffer.size();
  longjmp(localHandler->Buffer, static_cast<int>(Error.operator uint32_t()));
}

} // namespace WasmEdge
