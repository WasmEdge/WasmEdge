// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/system/fault.h - Memory and arithmetic exception ---------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the software exception handler for various operating
/// systems.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/defines.h"
#include "common/errcode.h"
#include "system/dispatch.h"

#include <atomic>
#include <csetjmp>
#include <cstdint>

#if defined(__APPLE__)
#include <csignal>
#endif

namespace WasmEdge {

/// A fault target: the point to which a trap of compiled code and a guest
/// fault on its thread jump. A target is the innermost one of its dispatch
/// record from its creation to its end. At its creation it records the state
/// of the record, which `recover` restores after a jump.
///
/// The handlers of the process jump only for a guest fault: a kernel fault
/// whose program counter is in a range of guest code, on a thread with an
/// active record and a target. Every other fault goes to the action that the
/// handler replaced. After the jump of a guest fault, the thread has the
/// signal mask of the code that faulted.
class Fault {
public:
  explicit Fault(ThreadDispatch &D) noexcept;
  ~Fault() noexcept;
  Fault(const Fault &) = delete;
  Fault &operator=(const Fault &) = delete;

  /// Jump to the innermost target of the calling thread with `Error`. Before
  /// the jump, the trace of the fault goes to the diagnostic buffer of the
  /// thread. A thread in a native transition then leaves it with the function
  /// that `setLeaveNative` gave.
  [[noreturn]] static void emitFault(ErrCode Error);

  /// Set the function that makes the thread run again before a jump out of a
  /// native transition, and that drops the shadow frames that the jump skips.
  void setLeaveNative(void (*F)(void *) noexcept, void *Data) noexcept {
    LeaveNative = F;
    LeaveNativeData = Data;
  }

  /// Restore the state of the dispatch record that this target recorded, and
  /// make this target the innermost one again. Call this first after a jump.
  void recover() noexcept;

  std::jmp_buf &buffer() noexcept { return Buffer; }

  /// The code of the error that jumped to this target.
  uint32_t getCode() const noexcept { return Code; }

  /// Install the fault handlers of this runtime copy, once for the process.
  /// Retries the signals whose install failed before. If `keepHandlers` ran
  /// before the install, each call also installs the handlers again that the
  /// library removed. Takes the install lock.
  static Expect<void> installHandlers() noexcept;

  /// Run `F` with `Data`, and then put back each action of a fault signal that
  /// it changed. Holds the install lock, so `F` must not enter compiled code.
  /// For a function of a library that installs signal handlers. Such a library
  /// can put back the actions that it saved later, as LLVM does at SIGINT.
  static void keepHandlers(void (*F)(const void *), const void *Data);

private:
  friend struct FaultAccess;

  ThreadDispatch &Dispatch;
  Fault *Prev;
  /// The state of the record at the creation.
  Executor::Executor *const SavedThis;
  Runtime::StackManager *const SavedStack;
  void *const SavedContext;
  GC::PendingExnRecord *const SavedUnwind;
  std::atomic<GC::ShadowFrame *> *const SavedShadow;
  const uintptr_t SavedStackLimit;
  const uint32_t SavedAllocations;
  const bool SavedActive;
  void (*LeaveNative)(void *) noexcept = nullptr;
  void *LeaveNativeData = nullptr;
#if defined(__APPLE__)
  /// The signal mask of the code of a guest fault, which `recover` restores
  /// if `HasResumeMask` is set.
  sigset_t ResumeMask;
  bool HasResumeMask = false;
#endif
  /// Written between the `setjmp` and the jump, so volatile.
  volatile uint32_t Code = 0;
  std::jmp_buf Buffer;
};

} // namespace WasmEdge

#if WASMEDGE_OS_WINDOWS
#define PREPARE_FAULT(f) (setjmp((f).buffer()) == 0 ? 0U : (f).getCode())
#else
#define PREPARE_FAULT(f) (_setjmp((f).buffer()) == 0 ? 0U : (f).getCode())
#endif
