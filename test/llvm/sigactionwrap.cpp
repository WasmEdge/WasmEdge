// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/llvm/sigactionwrap.cpp - Wrap of sigaction ----------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file replaces `sigaction` and the allocation functions of the C library
/// in a test binary, for the code that the binary links and the libraries that
/// it loads. Each call goes on to the function of the C library. A test can
/// make the next install of a signal action fail, install another action right
/// before it, count the allocations in a signal handler, and read the actions
/// that the installs set.
///
//===----------------------------------------------------------------------===//

#include "common/defines.h"

#include <csignal>

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define SIGACTION_WRAP_SANITIZER
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define SIGACTION_WRAP_SANITIZER
#endif
#endif

// A sanitizer replaces these functions itself.
#if WASMEDGE_OS_LINUX && defined(__GLIBC__) &&                                 \
    !defined(SIGACTION_WRAP_SANITIZER)

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <dlfcn.h>

extern "C" {
void *__libc_malloc(size_t Size);
void *__libc_calloc(size_t Count, size_t Size);
void *__libc_realloc(void *Ptr, size_t Size);
void *__libc_memalign(size_t Align, size_t Size);
}

namespace WasmEdge::SigactionWrap {

namespace {

constexpr int kMaxSignal = 65;
constexpr size_t kMaxRecords = 64;

using SigactionFn = int (*)(int, const struct sigaction *, struct sigaction *);

std::atomic<SigactionFn> Real{nullptr};
std::atomic<uint32_t> Calls{0};
std::atomic<bool> FailNext[kMaxSignal] = {};
std::atomic<bool> HasInterpose[kMaxSignal] = {};
struct sigaction Interpose[kMaxSignal] = {};
/// The handlers of the new actions of each signal, in the order of the calls.
std::atomic<void *> Installed[kMaxSignal][kMaxRecords] = {};
std::atomic<size_t> InstalledCount[kMaxSignal] = {};

std::atomic<bool> IsCounting{false};
std::atomic<uint32_t> HandlerAllocations{0};

SigactionFn getReal() noexcept {
  auto *F = Real.load(std::memory_order_acquire);
  if (F == nullptr) {
    F = reinterpret_cast<SigactionFn>(dlsym(RTLD_NEXT, "sigaction"));
    Real.store(F, std::memory_order_release);
  }
  return F;
}

void *getHandler(const struct sigaction &Action) noexcept {
  return (Action.sa_flags & SA_SIGINFO) != 0
             ? reinterpret_cast<void *>(Action.sa_sigaction)
             : reinterpret_cast<void *>(Action.sa_handler);
}

/// Count an allocation if the calling thread runs on its alternate stack,
/// which only a signal handler uses.
void countAllocation() noexcept {
  if (!IsCounting.load(std::memory_order_relaxed)) {
    return;
  }
  stack_t Current{};
  if (sigaltstack(nullptr, &Current) == 0 &&
      (Current.ss_flags & SS_ONSTACK) != 0) {
    HandlerAllocations.fetch_add(1, std::memory_order_relaxed);
  }
}

} // namespace

/// Whether the calls of the runtime go through this file.
bool isActive() noexcept { return Calls.load() != 0; }

/// Make the next install of a new action for `Signal` fail once.
void failNextInstall(int Signal) noexcept { FailNext[Signal] = true; }

/// Install `Other` for `Signal` right before the next install of a new action
/// for `Signal`.
void interposeNextInstall(int Signal, const struct sigaction &Other) noexcept {
  Interpose[Signal] = Other;
  HasInterpose[Signal] = true;
}

/// The handler of the `Index`th new action that a call installed for `Signal`,
/// or null.
void *getInstalled(int Signal, size_t Index) noexcept {
  return Index < InstalledCount[Signal].load() ? Installed[Signal][Index].load()
                                               : nullptr;
}
size_t getInstalledCount(int Signal) noexcept {
  return InstalledCount[Signal].load();
}

/// Count from now on the allocations in signal handlers.
void startCounting() noexcept { IsCounting = true; }
uint32_t getHandlerAllocations() noexcept { return HandlerAllocations.load(); }

} // namespace WasmEdge::SigactionWrap

using namespace WasmEdge::SigactionWrap;

// The program exports the wraps, so that the libraries it loads call them.
#define WASMEDGE_TEST_WRAP [[gnu::visibility("default")]]

extern "C" WASMEDGE_TEST_WRAP int
sigaction(int Signal, const struct sigaction *__restrict New,
          struct sigaction *__restrict Old) noexcept {
  Calls.fetch_add(1, std::memory_order_relaxed);
  const auto Call = getReal();
  if (New != nullptr && Signal > 0 && Signal < kMaxSignal) {
    if (FailNext[Signal].exchange(false)) {
      errno = EINVAL;
      return -1;
    }
    if (HasInterpose[Signal].exchange(false)) {
      Call(Signal, &Interpose[Signal], nullptr);
    }
    const size_t Index = InstalledCount[Signal].load();
    if (Index < kMaxRecords) {
      Installed[Signal][Index] = getHandler(*New);
      InstalledCount[Signal] = Index + 1;
    }
  }
  return Call(Signal, New, Old);
}

extern "C" WASMEDGE_TEST_WRAP void *malloc(size_t Size) noexcept {
  countAllocation();
  return __libc_malloc(Size);
}
extern "C" WASMEDGE_TEST_WRAP void *calloc(size_t Count, size_t Size) noexcept {
  countAllocation();
  return __libc_calloc(Count, Size);
}
extern "C" WASMEDGE_TEST_WRAP void *realloc(void *Ptr, size_t Size) noexcept {
  countAllocation();
  return __libc_realloc(Ptr, Size);
}
extern "C" WASMEDGE_TEST_WRAP void *memalign(size_t Align,
                                             size_t Size) noexcept {
  countAllocation();
  return __libc_memalign(Align, Size);
}
extern "C" WASMEDGE_TEST_WRAP void *aligned_alloc(size_t Align,
                                                  size_t Size) noexcept {
  countAllocation();
  return __libc_memalign(Align, Size);
}
extern "C" WASMEDGE_TEST_WRAP int posix_memalign(void **Ptr, size_t Align,
                                                 size_t Size) noexcept {
  countAllocation();
  if (Align % sizeof(void *) != 0 || (Align & (Align - 1)) != 0) {
    return EINVAL;
  }
  void *const P = __libc_memalign(Align, Size);
  if (P == nullptr) {
    return ENOMEM;
  }
  *Ptr = P;
  return 0;
}

#elif !WASMEDGE_OS_WINDOWS

#include <cstddef>
#include <cstdint>

namespace WasmEdge::SigactionWrap {
bool isActive() noexcept { return false; }
void failNextInstall(int) noexcept {}
void interposeNextInstall(int, const struct sigaction &) noexcept {}
void *getInstalled(int, size_t) noexcept { return nullptr; }
size_t getInstalledCount(int) noexcept { return 0; }
void startCounting() noexcept {}
uint32_t getHandlerAllocations() noexcept { return 0; }
} // namespace WasmEdge::SigactionWrap

#endif
