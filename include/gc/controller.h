// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/gc/controller.h - Controller of the collector ------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the controller of the garbage collector: the registry of
/// the threads that run guest code, the safepoints and the handshakes that stop
/// them, the exclusive token, the requests for cycles, and the start of the
/// collector workers.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/errcode.h"
#include "common/span.h"
#include "common/types.h"
#include "gc/allocator.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace WasmEdge {

namespace Runtime::Instance {
class TagInstance;
} // namespace Runtime::Instance

namespace GC {

/// Whether a controller can run collection cycles.
enum class CycleAdmission : uint8_t { Closed, Open };

/// State of a registered thread. A handshake waits for each running thread.
/// The stacks of a thread in another state do not change until it runs again,
/// and it runs again only when no handshake stops it.
enum class MutatorState : uint8_t {
  /// The thread runs guest code or changes references.
  Running,
  /// The thread is in a NativeScope.
  NativeRunning,
  /// The thread is parked at a safepoint.
  Blocked,
};

/// Reason to hold the exclusive token.
enum class ExclusiveState : uint8_t {
  /// A collection cycle. It stops the mutators with its own handshakes.
  Collect,
  /// A table grow. The mutators are stopped.
  Grow,
  /// A host thread that reads or restores the runtime state. The mutators run,
  /// but no table grows and no cycle starts.
  HostReader,
  /// An automatic dump. The mutators are stopped.
  Stopping,
};

/// State of the collector workers.
enum class WorkerState : uint8_t {
  /// No attempt ran yet.
  NotStarted,
  /// An attempt is in progress.
  Starting,
  Running,
  /// The last attempt failed. A later one tries again.
  Failed,
  /// Final.
  ShutDown,
};

class DriverScope;
class Registration;

/// The exception that a thread passes between guest code and native code. Each
/// stack registration has its own record, so an entry from host code does not
/// change the exception of the outer code. The references of the payload are
/// roots while the registration exists. The thread changes the record only in
/// the running state.
struct PendingExnRecord {
  /// Tag of the pending exception, or null if none is pending. Compiled code
  /// reads this field.
  Runtime::Instance::TagInstance *Tag = nullptr;
  /// Word of the exception reference that a `throw_ref` throws again, or 0 for
  /// a new exception.
  uint64_t ExnOffset = 0;
  std::vector<ValVariant> Payload;
  /// Whether each payload value is a reference, by the type of the tag.
  std::vector<bool> RefMap;

  /// Make an exception pending, with a copy of `Vals`, which are of the types
  /// of the tag.
  void set(Runtime::Instance::TagInstance &T, uint64_t Off,
           Span<const ValVariant> Vals) noexcept;
  void clear() noexcept;
  /// Call `F` with each reference of the payload.
  template <typename Fn> void forEachReference(Fn &&F) const {
    for (size_t I = 0; I < Payload.size(); ++I) {
      if (RefMap[I]) {
        F(Payload[I].template get<RefVariant>());
      }
    }
  }
};

/// Owner of the concurrency protocol of the collector. One controller serves
/// each heap.
///
/// A thread that runs guest code registers its value stack and then polls
/// `gcSafepoint`. An operation that needs the world stopped takes the exclusive
/// token with an ExclusiveWindow, so at most one is in progress.
///
/// The registry mutex and the controller mutex are leaf locks: a thread takes
/// no other lock under them. A thread takes the worker-start mutex with no
/// other lock held, and only in a NativeScope.
///
/// A cycle runs on the thread that asks for it, which holds the exclusive token
/// meanwhile. It stops the mutators twice, to take the roots and to end the
/// marking, and they run while it marks and sweeps. The workers only help to
/// mark, and drive a requested cycle when no mutator can.
class Controller {
public:
  Controller(Runtime::RefHeap &Heap, CycleAdmission Gate) noexcept
      : Heap(Heap), Gate(Gate), Alloc(*this, Heap) {}
  /// No thread can be registered or use the controller any more.
  ~Controller() noexcept;
  Controller(const Controller &) = delete;
  Controller &operator=(const Controller &) = delete;

  Runtime::RefHeap &getHeap() const noexcept { return Heap; }
  Allocator &getAllocator() noexcept { return Alloc; }

  /// Register a value stack of the calling thread, which is then running. Waits
  /// for the end of a handshake in progress. Cannot fail and allocates nothing.
  ///
  /// A `Current` that is not null points to a variable of the calling thread.
  /// The variable names the exception record of the registration until it ends,
  /// and then the same record as before.
  [[nodiscard]] Registration
  registerStack(std::vector<ValVariant> &Stack,
                PendingExnRecord **Current = nullptr) noexcept;

  /// State of the calling thread, or nothing if it has no registered stack.
  std::optional<MutatorState> currentMutatorState() noexcept;

  /// Poll of a running thread. Parks while a handshake is in progress, and then
  /// runs the requested cycles. The thread holds no short lock, which is a
  /// lock that a running thread can wait for. The owner of the exclusive token
  /// never parks here and runs no cycle. Does nothing for a thread that has no
  /// registered stack or is in a NativeScope.
  void gcSafepoint() noexcept {
    if (unlikely(StopFlag.load(std::memory_order_relaxed))) {
      park();
    }
    if (unlikely(CycleRequested.load(std::memory_order_relaxed))) {
      runRequestedCycles();
    }
  }

  /// Call `F` with each value of each registered stack. Only for the thread
  /// that stopped the mutators, until it lets them run again.
  template <typename Fn> void forEachStackRoot(Fn &&F) const;
  /// Same for each auxiliary root and each reference of a pending exception.
  template <typename Fn> void forEachAuxRoot(Fn &&F) const;

  /// Ask for a cycle. A thread runs it at its next safepoint or after its next
  /// release of the exclusive token, but not in a DriverScope. Takes no lock.
  /// Does nothing if the gate is closed.
  void requestCycle() noexcept {
    if (Gate == CycleAdmission::Open) {
      CycleRequested.store(true, std::memory_order_relaxed);
    }
  }
  /// Whether a requested cycle did not start yet.
  bool isCycleRequested() const noexcept {
    return CycleRequested.load(std::memory_order_relaxed);
  }

  /// Run one cycle on this thread. An object that no root reaches when the call
  /// starts is free when it returns. The caller holds no lock that a running
  /// thread can wait for. Returns false with no cycle if the gate is closed,
  /// after the shutdown, or if the caller owns the exclusive token. A request
  /// stays pending, also one from before the call.
  bool collect() noexcept;

  /// Start the workers if they do not run. Fails with RuntimeInitFailed if a
  /// thread cannot start, and after the shutdown. A failed attempt leaves no
  /// worker, and a later call tries again. The caller holds no lock. If another
  /// attempt is in progress, the call waits for it with `WaitForAttempt`, and
  /// else starts nothing and succeeds. So a success does not mean that the
  /// workers run: `getWorkerState` tells that.
  Expect<void> tryStartWorkers(bool WaitForAttempt) noexcept;
  WorkerState getWorkerState() const noexcept {
    return Workers.load(std::memory_order_acquire);
  }

  /// Whether each later ExclusiveWindow fails.
  bool isShutDown() noexcept;

  /// Stop the workers for good, and refuse each later ExclusiveWindow and
  /// worker start. A thread that waits for the exclusive token gets the error.
  /// Does not wait for the present owner of the token, unless a worker drives a
  /// cycle. Safe to call again.
  void shutdown() noexcept;

private:
  friend class Allocator;
  friend class DriverScope;
  friend class ExclusiveWindow;
  friend class NativeScope;
  friend class Registration;

  /// Registry entry of a thread. It lives in the outermost registration of the
  /// thread, so a registration allocates nothing.
  struct MutatorRecord {
    std::thread::id Tid;
    MutatorState State = MutatorState::Blocked;
    /// Innermost registration of the thread.
    const Registration *Top = nullptr;
    MutatorRecord *Prev = nullptr;
    MutatorRecord *Next = nullptr;
  };

  /// The threads of one successful worker start. The destructor stops and joins
  /// them.
  struct WorkerPool {
    explicit WorkerPool(Allocator &A) noexcept : Alloc(A) {}
    ~WorkerPool() noexcept;

    Allocator &Alloc;
    Allocator::WorkerSignals Signals;
    std::vector<std::thread> Threads;
  };

  /// Whether the owner of a token in this state stops the mutators.
  static constexpr bool stopsMutators(ExclusiveState S) noexcept {
    return S == ExclusiveState::Grow || S == ExclusiveState::Stopping;
  }

  // The functions with a `Locked` suffix need the registry mutex held.

  MutatorRecord *findRecordLocked(std::thread::id Tid) noexcept;
  /// Every change of a state goes through this function, which wakes the thread
  /// that waits for the last running one.
  void setStateLocked(MutatorRecord &R, MutatorState S) noexcept;
  /// Make the calling thread running, after the end of a handshake of another
  /// thread. The thread counts as stopped while it waits.
  void admitLocked(std::unique_lock<std::mutex> &Lock,
                   MutatorRecord &R) noexcept;

  void park() noexcept;

  /// Stop every running mutator except the calling thread, which owns the
  /// exclusive token.
  void stopMutators() noexcept;
  void resumeMutators() noexcept;

  /// Wait for the exclusive token and take it.
  Expect<void> takeToken(ExclusiveState S) noexcept;
  /// The only release of the exclusive token. Lets the mutators run again if
  /// the owner stopped them.
  void releaseToken(ExclusiveState S) noexcept;
  bool ownsToken() noexcept;

  /// Run cycles on this thread while one is requested and this thread can drive
  /// it.
  void runRequestedCycles() noexcept;
  /// Whether this thread is a running mutator that does not own the exclusive
  /// token and is in no DriverScope, and the controller is not shut down.
  bool canDriveCycle() noexcept;
  /// Whether this thread is in a DriverScope. Needs the controller mutex held.
  bool isInDriverScopeLocked() const noexcept;
  /// Take the exclusive token, and then clear the request and run one cycle if
  /// no other thread did it meanwhile. Returns false if no cycle can run.
  bool driveCycle() noexcept;
  /// Take care of a pending request after a release of the exclusive token: run
  /// the cycle here with `Here` if this thread can, and else wake a worker.
  /// Does nothing in a DriverScope.
  void handleRequest(bool Here) noexcept;
  /// Make room for a failed allocation of this thread. Returns false if that is
  /// not possible. With a closed gate it runs no cycle and only gives back what
  /// the rollbacks of reservations left behind.
  bool makeRoom() noexcept;

  Runtime::RefHeap &Heap;
  const CycleAdmission Gate;
  Allocator Alloc;

  std::mutex RegistryMtx;
  /// Parked threads and late joiners wait here for the end of a handshake.
  std::condition_variable ResumeCV;
  /// The thread of a handshake waits here for the running threads.
  std::condition_variable StoppedCV;
  /// Set during a handshake. Written with the registry mutex held. A poll reads
  /// it without the mutex, and then reads it again with the mutex.
  std::atomic<bool> StopFlag{false};
  /// Thread of the handshake in progress.
  std::thread::id Stopper;
  uint32_t RunningCount = 0;
  MutatorRecord *Records = nullptr;

  std::mutex ControllerMtx;
  std::condition_variable TokenCV;
  std::optional<ExclusiveState> Token;
  std::thread::id TokenOwner;
  /// Innermost scope of the last thread that entered one. The controller mutex
  /// guards the list.
  DriverScope *Drivers = nullptr;
  bool ShutDown = false;

  std::atomic<bool> CycleRequested{false};

  /// Serializes the attempts to start the workers, and guards the pool.
  std::mutex WorkerStartMtx;
  std::atomic<WorkerState> Workers{WorkerState::NotStarted};
  std::unique_ptr<WorkerPool> Pool;
};

/// RAII registration of one value stack. The thread that made it destroys it,
/// in the running state and after every later registration and NativeScope of
/// the thread. A nested registration gives the thread its earlier state back.
class Registration {
public:
  ~Registration() noexcept;
  Registration(const Registration &) = delete;
  Registration &operator=(const Registration &) = delete;

  PendingExnRecord &getPendingExn() noexcept { return PendingExn; }
  /// References that the thread holds outside of its stack and that are roots
  /// until the registration ends. The thread changes them only in the running
  /// state.
  std::vector<RefVariant> &getAuxRoots() noexcept { return AuxRoots; }

private:
  friend class Controller;
  Registration(Controller &C, std::vector<ValVariant> &S,
               PendingExnRecord **Current) noexcept;

  Controller &Ctrl;
  const std::vector<ValVariant> &Stack;
  PendingExnRecord PendingExn;
  std::vector<RefVariant> AuxRoots;
  PendingExnRecord **const CurrentExn;
  PendingExnRecord *SavedExn = nullptr;
  Controller::MutatorRecord Own;
  /// Entry of the thread: the one of the outermost registration.
  Controller::MutatorRecord *Record;
  const Registration *Outer;
  MutatorState Saved = MutatorState::Blocked;
};

/// RAII span of a registered thread in native code that does not touch the
/// registered stacks. No handshake waits for the thread in it. The thread holds
/// no short lock when the scope starts or ends. Leaving the outermost scope
/// waits for a handshake in progress. Does nothing for a thread that has no
/// registered stack.
class NativeScope {
public:
  explicit NativeScope(Controller &C) noexcept;
  ~NativeScope() noexcept;
  NativeScope(const NativeScope &) = delete;
  NativeScope &operator=(const NativeScope &) = delete;

private:
  Controller &Ctrl;
  Controller::MutatorRecord *Record;
  MutatorState Saved = MutatorState::Running;
};

/// RAII owner of the exclusive token. A thread holds at most one, releases it
/// itself, and calls neither `operator new` nor host code while it holds it.
///
/// The end of a window is a safepoint: the thread can run a requested cycle
/// after it released the token. The end of a `Collect` window and of a window
/// in a DriverScope is not.
class ExclusiveWindow {
public:
  /// Wait for the token, and stop the mutators if `S` needs it. Fails with
  /// RuntimeInitFailed after the shutdown. A registered thread waits as in a
  /// NativeScope.
  static Expect<ExclusiveWindow> enter(Controller &C,
                                       ExclusiveState S) noexcept;
  ExclusiveWindow(ExclusiveWindow &&Other) noexcept
      : Ctrl(std::exchange(Other.Ctrl, nullptr)), State(Other.State) {}
  ExclusiveWindow &operator=(ExclusiveWindow &&) = delete;
  ~ExclusiveWindow() noexcept {
    if (Ctrl != nullptr) {
      Ctrl->releaseToken(State);
      Ctrl->handleRequest(State != ExclusiveState::Collect);
    }
  }

private:
  ExclusiveWindow(Controller &C, ExclusiveState S) noexcept
      : Ctrl(&C), State(S) {}

  Controller *Ctrl;
  ExclusiveState State;
};

/// RAII span of an operation that owns the exclusive token more than one time.
/// No window that ends in it and no safepoint of the thread starts a requested
/// cycle or wakes a worker for it. The end of the outermost span of the thread
/// is a safepoint: the thread can run the requested cycle there, so it owns no
/// window and holds no short lock then.
///
/// The span does not stop the cycles of the other threads or a call of
/// `Controller::collect`, so the thread keeps its references in roots. The
/// thread that made the span destroys it, after each later one.
class DriverScope {
public:
  explicit DriverScope(Controller &C) noexcept;
  ~DriverScope() noexcept;
  DriverScope(const DriverScope &) = delete;
  DriverScope &operator=(const DriverScope &) = delete;

private:
  friend class Controller;

  Controller &Ctrl;
  const std::thread::id Tid;
  DriverScope *Prev = nullptr;
  DriverScope *Next = nullptr;
};

template <typename Fn> void Controller::forEachStackRoot(Fn &&F) const {
  assuming(Stopper == std::this_thread::get_id());
  for (const auto *R = Records; R != nullptr; R = R->Next) {
    for (const auto *Reg = R->Top; Reg != nullptr; Reg = Reg->Outer) {
      for (const ValVariant &Val : Reg->Stack) {
        F(Val);
      }
    }
  }
}

template <typename Fn> void Controller::forEachAuxRoot(Fn &&F) const {
  assuming(Stopper == std::this_thread::get_id());
  for (const auto *R = Records; R != nullptr; R = R->Next) {
    for (const auto *Reg = R->Top; Reg != nullptr; Reg = Reg->Outer) {
      for (const RefVariant &Ref : Reg->AuxRoots) {
        F(Ref);
      }
      Reg->PendingExn.forEachReference(F);
    }
  }
}

} // namespace GC
} // namespace WasmEdge
