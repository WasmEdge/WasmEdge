// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/system/dispatch.h - Per-thread dispatch of compiled code -===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the record of the compiled code that runs on a thread,
/// which the intrinsics and the fault handlers of every runtime copy that
/// shares one state use.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/errcode.h"

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>

namespace WasmEdge {

namespace Executor {
class Executor;
} // namespace Executor
namespace Runtime {
class StackManager;
} // namespace Runtime
namespace GC {
struct PendingExnRecord;
struct ShadowFrame;
} // namespace GC

class Fault;
struct LayoutDigest;

/// Bytes of the alternate signal stack that the runtime installs on a thread
/// with compiled code that has none.
inline constexpr size_t kMinAltStack = 65536;
/// Bytes of the smallest alternate signal stack of the embedder that a thread
/// with compiled code can keep, or the minimum of the platform if that is
/// larger. A smaller stack makes each compiled entry of the thread fail. It is
/// at least twice the peak use of the handlers, which is about 3.7 KiB, and
/// 6.6 KiB with the address sanitizer, on x86-64 Linux.
inline constexpr size_t kMinEmbedderAltStack = 16384;
/// Distance in bytes from the stack limit, and from the stack pointer, within
/// which a fault of compiled code counts as a stack exhaustion.
inline constexpr size_t kStackMargin = 16384;
/// Number of the shadow records that the trace of one fault keeps.
inline constexpr uint32_t kMaxDiagnosticRecords = 256;
/// Number of the entries of the record-allocation array of a thread.
inline constexpr uint32_t kMaxShadowRecords = 1024;

/// One shadow record of the trace of a fault: one frame of compiled code, which
/// names no module.
struct DiagnosticRecord {
  /// Address of the shadow record.
  uintptr_t Address;
};

/// The trace of the last fault of compiled code on a thread. The fault path
/// writes it before its jump, and allocates nothing for it.
struct DiagnosticBuffer {
  /// The trap code of the fault.
  ErrCode::Value Code;
  /// The program counter of the fault in guest code, or 0 if it is unknown.
  uintptr_t PC;
  /// Number of the valid entries of `Records`, innermost first.
  uint32_t Count;
  /// Whether the trace has only the program counter, because the stack ran out
  /// or a shadow record failed its bounds check.
  bool PCOnly;
  DiagnosticRecord Records[kMaxDiagnosticRecords];
};

/// Memory outside of the native stack of a thread that can hold its shadow
/// records: [Begin, End).
struct RecordAllocation {
  uintptr_t Begin;
  uintptr_t End;
};

/// The compiled code state of one thread. There is one record for each thread
/// and controller, so copies of the runtime that share a state share it. Only
/// its own thread writes it. A fault handler on that thread reads it.
struct ThreadDispatch {
  /// The executor, the stack, and the execution context of the innermost
  /// compiled entry, or null.
  Executor::Executor *This = nullptr;
  Runtime::StackManager *Stack = nullptr;
  void *Context = nullptr;
  /// The unwind record of the innermost compiled entry.
  GC::PendingExnRecord *Unwind = nullptr;
  /// The innermost fault target, or null.
  Fault *Target = nullptr;
  /// Whether a fault of guest code on the thread goes to the target. It is
  /// clear outside of compiled code and in each native transition.
  std::atomic<bool> Active{false};
  /// The native stack of the thread, and its guard below, as the registration
  /// found them. Zero if the platform cannot tell.
  uintptr_t StackLow = 0;
  uintptr_t StackHigh = 0;
  uintptr_t GuardLow = 0;
  uintptr_t GuardHigh = 0;
  /// The lowest stack address that the innermost compiled entry may use.
  uintptr_t StackLimit = 0;
  /// The alternate signal stack that the runtime installed, or null if the
  /// thread has one of the embedder.
  void *AltStack = nullptr;
  size_t AltStackSize = 0;
  /// Whether the thread needs `_resetstkoflw` before compiled code runs again.
  bool NeedsStackReset = false;
  /// Whether the thread could not restore its stack guard after an overflow.
  bool IsStackBroken = false;
  /// The head of the shadow chain of the innermost compiled entry, or null.
  std::atomic<GC::ShadowFrame *> *Shadow = nullptr;
  /// Number of the valid entries of `Allocations`, which are in the order of
  /// the shadow chain.
  std::atomic<uint32_t> AllocationCount{0};
  RecordAllocation Allocations[kMaxShadowRecords] = {};
  /// The trace of the last fault.
  DiagnosticBuffer Diagnostics = {};

  /// Add [Begin, End) as memory that can hold shadow records. Returns the index
  /// for `removeAllocation`, or `kMaxShadowRecords` if the array is full, and
  /// then the records there fail their bounds check.
  uint32_t addAllocation(uintptr_t Begin, uintptr_t End) noexcept {
    const uint32_t Index = AllocationCount.load(std::memory_order_relaxed);
    if (Index >= kMaxShadowRecords) {
      return kMaxShadowRecords;
    }
    Allocations[Index] = RecordAllocation{Begin, End};
    std::atomic_signal_fence(std::memory_order_release);
    AllocationCount.store(Index + 1, std::memory_order_relaxed);
    return Index;
  }
  /// Remove the entry `Index` of `addAllocation`, which is the last one, before
  /// its memory is used for anything else.
  void removeAllocation(uint32_t Index) noexcept {
    if (Index >= kMaxShadowRecords) {
      return;
    }
    assert(Index + 1 == AllocationCount.load(std::memory_order_relaxed));
    AllocationCount.store(Index, std::memory_order_relaxed);
    std::atomic_signal_fence(std::memory_order_release);
  }
};
static_assert(std::atomic<bool>::is_always_lock_free);
static_assert(std::atomic<uint32_t>::is_always_lock_free);
static_assert(alignof(std::atomic<uint32_t>) == sizeof(uint32_t));

/// The dispatch record of the calling thread, or null if the thread made no
/// compiled entry yet. Allocates nothing and takes no lock.
WASMEDGE_EXPORT ThreadDispatch *getDispatch() noexcept;

/// Prepare the calling thread for a compiled entry: install the fault handlers
/// of the process if needed, and register the thread at its first entry. Fails
/// if a handler or the alternate stack cannot be installed, or if the alternate
/// stack of the embedder is smaller than `kMinEmbedderAltStack`. The next entry
/// tries again.
WASMEDGE_EXPORT Expect<ThreadDispatch *> enterCompiled() noexcept;

namespace Dispatch {

/// The record of the calling thread in the state of this runtime copy, read
/// from the thread-local pointer of this copy. Async-signal-safe.
#if !defined(_MSC_VER)
[[gnu::visibility("hidden")]]
#endif
ThreadDispatch *getOwn() noexcept;

/// `enterCompiled` for the state of this runtime copy. Returns null and writes
/// the error code to `Error` on a failure.
#if !defined(_MSC_VER)
[[gnu::visibility("hidden")]]
#endif
ThreadDispatch *enterOwn(uint32_t *Error) noexcept;

} // namespace Dispatch

} // namespace WasmEdge
