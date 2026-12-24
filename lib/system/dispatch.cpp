// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "system/dispatch.h"

#include "common/defines.h"
#include "common/spdlog.h"
#include "system/fault.h"
#include "system/stacktrace.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <new>

#if WASMEDGE_OS_WINDOWS
#include "system/winapi.h"
#else
#include <csignal>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace WasmEdge {

namespace {

// The handlers read the record of a thread through this pointer only. Its read
// runs no initializer and allocates nothing.
#if WASMEDGE_OS_WINDOWS
/// The loader allocates the thread-local storage of a library for each thread,
/// also after `LoadLibrary`.
thread_local ThreadDispatch *OwnDispatch = nullptr;
ThreadDispatch *loadOwn() noexcept { return OwnDispatch; }
void storeOwn(ThreadDispatch *D) noexcept { OwnDispatch = D; }
bool makeKey() noexcept { return true; }
#else
/// A key of the threads library, which a read takes from a slot of the thread.
/// A thread-local variable can allocate at its first access in a library that
/// the program loaded late, and the static model needs room that such a
/// library often does not get.
std::atomic<bool> HasKey{false};
pthread_key_t OwnKey;
ThreadDispatch *loadOwn() noexcept {
  return HasKey.load(std::memory_order_acquire)
             ? static_cast<ThreadDispatch *>(pthread_getspecific(OwnKey))
             : nullptr;
}
void storeOwn(ThreadDispatch *D) noexcept { pthread_setspecific(OwnKey, D); }
bool makeKey() noexcept {
  static const bool IsMade = [] {
    if (pthread_key_create(&OwnKey, nullptr) != 0) {
      return false;
    }
    HasKey.store(true, std::memory_order_release);
    return true;
  }();
  return IsMade;
}
#endif

#if !WASMEDGE_OS_WINDOWS
size_t getPageSize() noexcept {
  return static_cast<size_t>(::sysconf(_SC_PAGESIZE));
}

/// Bytes of the smallest alternate signal stack of the embedder.
size_t getMinEmbedderAltStack() noexcept {
#if defined(_SC_MINSIGSTKSZ)
  const long Platform = ::sysconf(_SC_MINSIGSTKSZ);
  const size_t Minimum = Platform > 0 ? static_cast<size_t>(Platform) : 0;
#else
  const size_t Minimum = MINSIGSTKSZ;
#endif
  return std::max(kMinEmbedderAltStack, Minimum);
}

/// Bytes of the guard below the stack of the calling thread, at least a page.
size_t getGuardSize() noexcept {
  size_t Guard = 0;
#if WASMEDGE_OS_LINUX
  pthread_attr_t Attr;
  if (pthread_getattr_np(pthread_self(), &Attr) == 0) {
    pthread_attr_getguardsize(&Attr, &Guard);
    pthread_attr_destroy(&Attr);
  }
#endif
  return std::max(Guard, getPageSize());
}
#endif

/// Ends the record of the thread at its exit.
class ThreadExit {
public:
  ThreadExit() noexcept = default;
  ~ThreadExit() noexcept {
    auto *const D = loadOwn();
    if (D == nullptr) {
      return;
    }
    storeOwn(nullptr);
#if !WASMEDGE_OS_WINDOWS
    if (D->AltStack != nullptr) {
      stack_t Current{};
      if (sigaltstack(nullptr, &Current) == 0 && Current.ss_sp == D->AltStack) {
        stack_t Off{};
        Off.ss_flags = SS_DISABLE;
        sigaltstack(&Off, nullptr);
      }
      ::munmap(D->AltStack, D->AltStackSize);
    }
#endif
    delete D;
  }
  ThreadExit(const ThreadExit &) = delete;
  ThreadExit &operator=(const ThreadExit &) = delete;
};

/// Register the calling thread. The record has the stack ranges and the
/// alternate stack of the thread.
Expect<ThreadDispatch *> registerThread() noexcept {
  if (!makeKey()) {
    return Unexpect(ErrCode::Value::RuntimeInitFailed);
  }
  auto *const D = new (std::nothrow) ThreadDispatch();
  if (D == nullptr) {
    return Unexpect(ErrCode::Value::AllocationFailed);
  }
  const auto [Low, High] = getThreadStackBounds();
  D->StackLow = Low;
  D->StackHigh = High;
#if WASMEDGE_OS_WINDOWS
  winapi::ULONG_ Guarantee = kMinAltStack;
  if (!winapi::SetThreadStackGuarantee(&Guarantee)) {
    spdlog::error("The stack guarantee of the thread cannot be set."sv);
    delete D;
    return Unexpect(ErrCode::Value::RuntimeInitFailed);
  }
#else
  if (Low != 0) {
    const size_t Guard = getGuardSize();
    D->GuardLow = Low >= Guard ? Low - Guard : 0;
    D->GuardHigh = Low;
  }
  stack_t Current{};
  if (sigaltstack(nullptr, &Current) != 0) {
    delete D;
    return Unexpect(ErrCode::Value::RuntimeInitFailed);
  }
  if ((Current.ss_flags & SS_DISABLE) == 0) {
    if (const size_t Minimum = getMinEmbedderAltStack();
        Current.ss_size < Minimum) {
      spdlog::error("The alternate signal stack of the thread has {} bytes, "
                    "below the {} bytes that compiled code needs."sv,
                    Current.ss_size, Minimum);
      delete D;
      return Unexpect(ErrCode::Value::RuntimeInitFailed);
    }
  } else {
    const size_t Size = std::max<size_t>(kMinAltStack, SIGSTKSZ);
    void *const Stack = ::mmap(nullptr, Size, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (Stack == MAP_FAILED) {
      delete D;
      return Unexpect(ErrCode::Value::AllocationFailed);
    }
    stack_t New{};
    New.ss_sp = Stack;
    New.ss_size = Size;
    if (sigaltstack(&New, nullptr) != 0) {
      spdlog::error("The alternate signal stack cannot be installed."sv);
      ::munmap(Stack, Size);
      delete D;
      return Unexpect(ErrCode::Value::RuntimeInitFailed);
    }
    D->AltStack = Stack;
    D->AltStackSize = Size;
  }
#endif
  static thread_local ThreadExit Exit;
  static_cast<void>(&Exit);
  storeOwn(D);
  return D;
}

} // namespace

ThreadDispatch *Dispatch::getOwn() noexcept { return loadOwn(); }

ThreadDispatch *Dispatch::enterOwn(uint32_t *Error) noexcept {
  if (auto Res = Fault::installHandlers(); unlikely(!Res)) {
    *Error = static_cast<uint32_t>(Res.error().getEnum());
    return nullptr;
  }
  auto *D = loadOwn();
  if (unlikely(D == nullptr)) {
    auto Res = registerThread();
    if (!Res) {
      *Error = static_cast<uint32_t>(Res.error().getEnum());
      return nullptr;
    }
    D = *Res;
  }
#if WASMEDGE_OS_WINDOWS
  if (unlikely(D->IsStackBroken)) {
    spdlog::error("The stack guard of the thread is lost after a stack "
                  "overflow."sv);
    *Error = static_cast<uint32_t>(ErrCode::Value::RuntimeInitFailed);
    return nullptr;
  }
#endif
  return D;
}

} // namespace WasmEdge
