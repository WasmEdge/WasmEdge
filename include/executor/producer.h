// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/executor/producer.h - Producer of invocations ------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the producer, which stops the invocations of an executor
/// or of a VM, and the record of one active invocation.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/errcode.h"
#include "executor/stopstate.h"
#include "gc/controller.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

namespace WasmEdge {

namespace Runtime::Component {
class Thread;
} // namespace Runtime::Component

namespace Runtime::Instance {
class MemoryInstance;
} // namespace Runtime::Instance

namespace Executor {

class AdmissionToken;
class CleanupGate;

/// Source of invocations that one stop ends together.
class Producer {
public:
  Producer() : State(std::make_shared<SharedState>()) {}
  /// A producer whose stop is also a stop of `StopOwner`, and the reverse.
  explicit Producer(Producer &StopOwner) noexcept : State(StopOwner.State) {}
  Producer &operator=(const Producer &) = delete;

  /// Tie `S` to the stops from now on.
  void initStopState(StopState &S) const noexcept;

  /// Stop each invocation that started before the call, and no later one.
  void raiseStop() noexcept;
  /// Stop the invocation of `S`, which is one of this producer and did not end,
  /// or the async call of `S`, whose token exists. The caller can hold the
  /// mutex of the control block of the call.
  void cancel(StopState &S) noexcept;

  /// Let an async call in: count it, and tie `S` to the stops from now on. The
  /// count goes down at the end of the token. Fails with Interrupted if the
  /// producer is about to end.
  ///
  /// Waits for the end of a cleanup in progress. Fails with WrongVMWorkflow
  /// instead if the cleanup could wait for the calling thread, which is
  /// `isReentrant` or holds a long lock.
  Expect<AdmissionToken> admit(StopState &S) noexcept;

  /// Refuse each later launch with Interrupted, stop each invocation, and wait
  /// for the end of each async call. Safe to call again.
  ///
  /// Aborts the process if the calling thread is `isReentrant`. The thread
  /// holds no long lock if there are async calls.
  void beginTeardown() noexcept;

  /// Wait for the end of each async call and of each earlier cleanup, and hold
  /// the later launches back until the gate ends. If the calling thread is
  /// `isReentrant` or holds a long lock, this fails with WrongVMWorkflow and
  /// changes nothing. A debug build asserts instead.
  Expect<CleanupGate> beginCleanup() noexcept;

  /// Whether the calling thread runs the finalizer of a module, or is in an
  /// invocation or an async call of this producer. So it cannot wait for the
  /// async calls. Other producers can have invocations in between.
  bool isReentrant() const noexcept;

  /// Identity of the producer for a GC::ProducerScope.
  const void *getKey() const noexcept { return State.get(); }

  /// Add a wait of the calling thread on `Mem`, so that a stop looks for
  /// waiters there. The thread calls this before it adds its entry to the
  /// waiter list of `Mem`, and it checks its stop state after that and before
  /// it parks. Fails with AllocationFailed, and then the wait is not added. The
  /// caller holds no lock.
  Expect<void> enterWait(Runtime::Instance::MemoryInstance &Mem) const noexcept;
  /// End a wait that `enterWait` added. The entry of the thread is not in the
  /// waiter list any more. `Mem` can go after the call. The caller holds no
  /// lock.
  void leaveWait(Runtime::Instance::MemoryInstance &Mem) const noexcept;

private:
  friend struct WasmEdge::LayoutDigest;
  friend class AdmissionToken;
  friend class CleanupGate;
  friend struct Invocation;

  struct SharedState {
    /// The launch mutex. It guards the count, the two flags that refuse a
    /// launch, and each raise of the generation. It is a leaf lock. No thread
    /// holds it across a poll, a NativeScope, a wait, or host code.
    std::mutex LaunchMutex;
    /// Tells that `AsyncCalls` is zero, or that a flag changed.
    std::condition_variable LaunchCond;
    /// Number of the async calls from their admission to the end of their
    /// worker.
    uint32_t AsyncCalls = 0;
    /// The producer is about to end.
    bool Closing = false;
    /// A cleanup waits for the async calls.
    bool CleanupPending = false;
    std::atomic<uint64_t> Generation{0};
    /// The cleanup mutex, which the gate of a cleanup holds. It comes before
    /// the mutex of the VM and the launch mutex. No host code runs with only
    /// it.
    std::mutex CleanupMutex;
    /// The wait mutex, which guards `Waits`. It comes after the mutex of the
    /// control block of an async call and before the mutex of a waiter list. A
    /// thread holds no other lock when it takes it.
    std::mutex WaitMutex;
    /// The memories that invocations wait on, with the number of the waits.
    std::unordered_map<Runtime::Instance::MemoryInstance *, uint32_t> Waits;
  };

  /// Wake each waiter with a stop state of this producer that shows a stop. The
  /// caller published the stop and holds at most the mutex of the control block
  /// of an async call.
  void wakeWaiters() noexcept;

  std::shared_ptr<SharedState> State;
};

/// The right of one async call to use its producer, from the admission to the
/// end of its worker. The launch owns it until the worker takes it.
class AdmissionToken {
public:
  AdmissionToken(AdmissionToken &&) noexcept = default;
  AdmissionToken &operator=(AdmissionToken &&) = delete;
  ~AdmissionToken() noexcept;

private:
  friend class Producer;
  explicit AdmissionToken(std::shared_ptr<Producer::SharedState> S) noexcept
      : State(std::move(S)) {}

  /// Null after a move.
  std::shared_ptr<Producer::SharedState> State;
};

/// The right of one cleanup to change what the async calls of a producer use.
/// No async call exists from the start of the gate to its end. The thread that
/// made the gate ends it.
class CleanupGate {
public:
  CleanupGate(CleanupGate &&) noexcept = default;
  CleanupGate &operator=(CleanupGate &&) = delete;
  ~CleanupGate() noexcept;

private:
  friend class Producer;
  CleanupGate(std::shared_ptr<Producer::SharedState> S,
              std::unique_lock<std::mutex> L) noexcept
      : State(std::move(S)), Lock(std::move(L)) {}

  /// Null after a move.
  std::shared_ptr<Producer::SharedState> State;
  /// Lock of the cleanup mutex, which ends before the state.
  std::unique_lock<std::mutex> Lock;
};

/// Record of an active invocation. The records of a thread are a list. They
/// live on the heap and do not refer to the producer itself, so the thread can
/// end them after a jump that skipped the frames of the invocation. Any runtime
/// copy of the process can end a record of another one.
struct Invocation {
  /// Start an invocation of `P` in `Outer`, the innermost one of the thread or
  /// null. `Launched` is the stop state of the call that the invocation belongs
  /// to, which outlives it, or null. `Task` is the component thread that it
  /// runs on, or null. `Slot` is the variable of the calling thread from which
  /// the compiled code of the runtime copy that makes the record reads the
  /// stop state that applies.
  Invocation(const Producer &P, Invocation *Outer, StopState *Launched,
             const Runtime::Component::Thread *Task, StopState **Slot) noexcept;
  /// Also clears the variable.
  ~Invocation() noexcept;
  Invocation(const Invocation &) = delete;
  Invocation &operator=(const Invocation &) = delete;

  /// Stop state that applies now. A component thread that parks can get another
  /// one, so the caller does not keep the result across a host call.
  StopState &getStop() noexcept;
  /// Make the interpreter and the compiled code of this invocation use the
  /// stop state that applies now. Call this each time when it is the innermost
  /// one again.
  void reloadStop() noexcept {
    Current = &getStop();
    *Slot = Current;
  }
  /// The stop state of the last `reloadStop`, which the interpreter reads.
  StopState &getCurrentStop() const noexcept { return *Current; }
  /// Make the compiled code that reads `NewSlot` see the stop state of this
  /// invocation. Returns the variable that it used before.
  StopState **bindSlot(StopState **NewSlot) noexcept {
    auto *const Old = Slot;
    Slot = NewSlot;
    *Slot = Current;
    return Old;
  }
  const GC::ProducerScope &getScope() const noexcept { return Scope; }

  Invocation *const Outer;

private:
  friend struct WasmEdge::LayoutDigest;

  /// Stop state of an invocation that gets none from its caller.
  StopState Own;
  StopState *const Launched;
  const Runtime::Component::Thread *const Task;
  const std::shared_ptr<Producer::SharedState> State;
  const GC::ProducerScope Scope;
  StopState **Slot;
  StopState *Current = nullptr;
};

} // namespace Executor
} // namespace WasmEdge
