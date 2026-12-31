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
#include "runtime/containerrecord.h"
#include "system/dispatch.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace WasmEdge {

namespace Runtime::Instance {
class ModuleInstance;
class TagInstance;
} // namespace Runtime::Instance

namespace Executor {
struct Invocation;
} // namespace Executor

namespace GC {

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
  /// The last attempt failed. Only an explicit attempt tries again.
  Failed,
  /// Final.
  ShutDown,
};

class DriverScope;
class LockDepthScope;
class ProducerScope;
class Registration;
struct PendingExnRecord;

/// References of one compiled frame that are roots while the frame is on the
/// list of its thread. Compiled code writes this layout. It puts the frame on
/// the list after it filled the frame, and takes it off before it goes on.
struct ShadowFrame {
  /// The frame below it on the same thread, or null.
  ShadowFrame *Prev;
  uint32_t Count;
  /// `Count` words, which can be null.
  uint64_t *Slots;
};
static_assert(std::is_standard_layout_v<ShadowFrame>);
static_assert(offsetof(ShadowFrame, Prev) == 0);
static_assert(offsetof(ShadowFrame, Count) == sizeof(void *));
static_assert(offsetof(ShadowFrame, Slots) == 2 * sizeof(void *));
static_assert(sizeof(ShadowFrame) == 3 * sizeof(void *));
static_assert(alignof(ShadowFrame) == alignof(void *));
static_assert(sizeof(std::atomic<ShadowFrame *>) == sizeof(void *));
static_assert(std::atomic<ShadowFrame *>::is_always_lock_free);

/// What the runtime knows about a thread, whether the thread has a registered
/// stack or not. Only the thread uses its record, which needs no allocation and
/// starts with these values. The controller has the registrations of the
/// thread.
struct ThreadRecord {
  /// Innermost scopes, or null.
  const LockDepthScope *Locks = nullptr;
  const ProducerScope *Producers = nullptr;
  /// Innermost invocation, or null. All copies of the runtime use one list.
  Executor::Invocation *Invocations = nullptr;
  /// Record of the pending exception of the innermost registration that an
  /// executor made, or null if there is none.
  PendingExnRecord *PendingExn = nullptr;
  /// Id of the innermost load of plug-in modules, or 0.
  uint64_t LoadId = 0;
  uint32_t LockDepth = 0;
  /// Number of the long locks: each LockDepthScope and the exclusive token.
  uint32_t LongLocks = 0;
  /// Number of the container read locks. Only a debug build counts.
  uint32_t ReadLocks = 0;
  /// Number of the FinalizerScopes.
  uint32_t Finalizers = 0;
};

/// Get the record of the calling thread. Attached runtime copies get the record
/// of their host. The first use makes this copy use its own shared state, if it
/// did not attach before.
WASMEDGE_EXPORT ThreadRecord &getThreadRecord() noexcept;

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

/// The frames that belong to a registered value stack. The thread of the stack
/// changes them only in the running state.
struct FrameSource {
  using VisitFn = void (*)(void *Data,
                           const Runtime::Instance::ModuleInstance &Mod);

  /// The container of the frames, or null for a stack that has none.
  const void *List = nullptr;
  /// Call `F` with `Data` and the module of each frame of `List` that has one.
  void (*ForEachModule)(const void *List, VisitFn F, void *Data) = nullptr;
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
  explicit Controller(Runtime::RefHeap &Heap) noexcept
      : Heap(Heap), Alloc(*this, Heap) {}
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
  /// and then the same record as before. `Frames` stay in place until the
  /// registration ends.
  [[nodiscard]] Registration registerStack(std::vector<ValVariant> &Stack,
                                           PendingExnRecord **Current = nullptr,
                                           FrameSource Frames = {}) noexcept;

  /// State of the calling thread, or nothing if it has no registered stack.
  std::optional<MutatorState> currentMutatorState() noexcept;

  // The state below tells which waits of the calling thread could wait for the
  // thread itself. It does not need a registered stack.

  /// Number of the long locks that the calling thread holds. A long lock is one
  /// that a thread holds while host code runs, or the exclusive token.
  static uint32_t getLockDepth() noexcept {
    return getThreadRecord().LockDepth;
  }
  /// Number of the long locks alone. A raise of the lock depth for another
  /// reason does not count.
  static uint32_t getLongLockCount() noexcept {
    return getThreadRecord().LongLocks;
  }
  /// Whether the calling thread holds the long lock `Lock`, which a
  /// LockDepthScope named.
  static bool holdsLongLock(const void *Lock) noexcept;
  /// Whether the calling thread is in a ProducerScope of `Producer`, also
  /// outside of the innermost one.
  static bool isInInvocationOf(const void *Producer) noexcept;
  /// Whether the calling thread is in a FinalizerScope.
  static bool isFinalizing() noexcept {
    return getThreadRecord().Finalizers != 0;
  }
  /// Whether the calling thread holds a long lock, or runs host code that the
  /// runtime called.
  static bool isNestedCall() noexcept {
    const auto &Thread = getThreadRecord();
    return Thread.LockDepth != 0 || Thread.Producers != nullptr ||
           Thread.Finalizers != 0;
  }

  /// Poll of a running thread. Parks while a handshake is in progress, and then
  /// runs the requested cycles. The thread holds no short lock, which is a
  /// lock that a running thread can wait for. The owner of the exclusive token
  /// never parks here and runs no cycle. Does nothing for a thread that has no
  /// registered stack or is in a NativeScope.
  void gcSafepoint() noexcept {
    assert(Runtime::ContainerRecord::ReadLock::getDepth() == 0);
    if (unlikely(PollWord.load(std::memory_order_relaxed) != 0)) {
      handlePoll();
    }
  }
  /// The word that a poll reads. It is not zero while `gcSafepoint` has work to
  /// do. Compiled code reads it with a relaxed load, and calls `gcSafepoint`
  /// only then.
  const std::atomic<uint32_t> &getPollWord() const noexcept { return PollWord; }

  /// Call `F` with each value of each registered stack. Only for the thread
  /// that stopped the mutators, until it lets them run again.
  template <typename Fn> void forEachStackRoot(Fn &&F) const;
  /// Same for each auxiliary root and each reference of a pending exception.
  template <typename Fn> void forEachAuxRoot(Fn &&F) const;
  /// Same for the word in each slot of each shadow frame.
  template <typename Fn> void forEachShadowRoot(Fn &&F) const;
  /// Same for the module of each frame of each registered stack. A frame with
  /// no module is skipped.
  template <typename Fn> void forEachFrameModule(Fn &&F) const;

  /// Ask for a cycle. A thread runs it at its next safepoint or after its next
  /// release of the exclusive token, but not in a DriverScope. Takes no lock.
  void requestCycle() noexcept {
    PollWord.fetch_or(kRequestBit, std::memory_order_relaxed);
  }
  /// Whether a requested cycle did not start yet.
  bool isCycleRequested() const noexcept {
    return (PollWord.load(std::memory_order_relaxed) & kRequestBit) != 0;
  }

  /// Run one cycle on this thread. An object that no root reaches when the call
  /// starts is free when it returns. A module cycle also marks the modules that
  /// are in use, and frees no module yet. Each other cycle of the controller is
  /// an object cycle. The caller holds no lock that a running thread can wait
  /// for. Returns false with no cycle after the shutdown, or if the caller owns
  /// the exclusive token. Also returns false if a shutdown aborts the cycle,
  /// which then frees nothing. A request stays pending, also one from before
  /// the call.
  bool collect(CycleKind Kind = CycleKind::Object) noexcept;

  /// Time from the start of a cycle, or from the construction, to the next
  /// cycle of `autoCollect`.
  static constexpr std::chrono::seconds AutoGCInterval{1};
  /// Run one cycle on this thread if the interval ended. Never waits for the
  /// exclusive token: if a thread owns it or waits for it, a later call tries
  /// again. Runs no cycle where `gcSafepoint` runs none, and also needs a
  /// registered running thread and no short lock.
  void autoCollect() noexcept {
    if (isAutoCycleDue()) {
      runAutoCycle();
    }
  }

  /// Start the workers if they do not run. Fails with RuntimeInitFailed if a
  /// thread cannot start, and after the shutdown. A failed attempt leaves no
  /// worker. The caller holds no lock.
  ///
  /// An explicit call waits for another attempt in progress, and tries again
  /// after a failed one. Any other call starts nothing and succeeds in both
  /// cases. So its success does not mean that the workers run:
  /// `getWorkerState` tells that.
  Expect<void> tryStartWorkers(bool IsExplicit) noexcept;
  /// Start the workers of the process for a public call that can run guest
  /// code. The call has no lock yet. Does nothing in a nested call. A failure
  /// only gives a log line, because the workers are optional. Later calls then
  /// do nothing, and `tryStartWorkers(true)` is the way to try again.
  static void startWorkersAtEntry() noexcept;
  WorkerState getWorkerState() const noexcept {
    return Workers.load(std::memory_order_acquire);
  }

  /// Whether each later ExclusiveWindow fails.
  bool isShutDown() const noexcept {
    return ShutDown.load(std::memory_order_acquire);
  }

  /// Stop the collector for good. Each later ExclusiveWindow and worker start
  /// fails, and a thread that waits for the exclusive token gets the error.
  ///
  /// A cycle in progress aborts if it did not start to free objects. The call
  /// waits for the end of the cycle and of any other operation that owns the
  /// exclusive token, and then for the workers. It does not wait for what the
  /// calling thread does itself: a token that it owns, or a worker that it is.
  /// The mutators run on. Safe to call again.
  void shutdown() noexcept;

private:
  friend struct WasmEdge::LayoutDigest;
  friend class Allocator;
  friend class CallbackScope;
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
    /// Number of the host callbacks that run on the thread, and the last host
    /// root that the thread released in one of them. Only the thread uses them.
    uint32_t Callbacks = 0;
    Allocator::HostRoot *LastRelease = nullptr;
    /// Innermost shadow frame of the compiled code on the thread, or null.
    std::atomic<ShadowFrame *> ShadowHead{nullptr};
    MutatorRecord *Prev = nullptr;
    MutatorRecord *Next = nullptr;
  };

  /// The threads of one successful worker start. The destructor stops and joins
  /// them.
  struct WorkerPool {
    explicit WorkerPool(Allocator &A) noexcept : Alloc(A) {}
    ~WorkerPool() noexcept { stop(); }
    /// Stop and join the threads, except the calling one.
    void stop() noexcept;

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

  /// Whether a handshake is in progress. A change of the answer needs the
  /// registry mutex held. A poll asks without the mutex, and then again with
  /// it.
  bool isStopping() const noexcept {
    return (PollWord.load(std::memory_order_relaxed) & kStopBit) != 0;
  }
  /// The slow path of a poll.
  void handlePoll() noexcept;
  void park() noexcept;

  /// Stop every running mutator except the calling thread, which owns the
  /// exclusive token. Returns false if a shutdown ended the wait of a cycle.
  /// The caller lets the mutators run again in both cases.
  bool stopMutators(ExclusiveState S) noexcept;
  void resumeMutators() noexcept;

  /// Give the free token to this thread. Needs the controller mutex held.
  void takeTokenLocked(ExclusiveState S) noexcept;
  /// Wait for the exclusive token and take it. The threads get it in the order
  /// of their calls.
  Expect<void> takeToken(ExclusiveState S) noexcept;
  /// Take the exclusive token if it is free and no thread waits for it.
  bool tryTakeToken(ExclusiveState S) noexcept;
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
  /// Entry of this thread if a host callback runs on it, or null.
  MutatorRecord *findCallbackRecord() noexcept;
  /// End the innermost callbacks of the thread of `R`, this one, until `Depth`
  /// callbacks are left, and the roots that the thread released in them.
  void endCallbacks(MutatorRecord &R, uint32_t Depth) noexcept;
  /// Whether this thread is in a DriverScope. Needs the controller mutex held.
  bool isInDriverScopeLocked() const noexcept;
  /// Take the exclusive token, and then clear the request and run one cycle if
  /// no other thread did it meanwhile. Returns false if no cycle can run.
  bool driveCycle() noexcept;
  /// Run one cycle for the owner of the exclusive token. Returns false if a
  /// shutdown aborted it.
  bool runCycle(CycleKind Kind) noexcept;
  /// Let the present cycle free objects, unless the controller is shut down. A
  /// later shutdown waits for the end of the cycle. The caller holds the phase
  /// gate.
  bool commitCycle() noexcept;
  static std::chrono::steady_clock::rep getNextAutoCycle() noexcept {
    using Clock = std::chrono::steady_clock;
    return Clock::time_point(Clock::now() + AutoGCInterval)
        .time_since_epoch()
        .count();
  }
  bool isAutoCycleDue() const noexcept {
    return std::chrono::steady_clock::now().time_since_epoch().count() >=
           NextAutoCycle.load(std::memory_order_relaxed);
  }
  void runAutoCycle() noexcept;
  /// Take care of a pending request after a release of the exclusive token: run
  /// the cycle here with `Here` if this thread can and holds no long lock, and
  /// else wake a worker. Does nothing in a DriverScope and after the shutdown.
  void handleRequest(bool Here) noexcept;
  /// Make room for a failed allocation of this thread with a cycle. Returns
  /// false if that is not possible.
  bool makeRoom() noexcept;

  Runtime::RefHeap &Heap;
  Allocator Alloc;

  std::mutex RegistryMtx;
  /// Parked threads and late joiners wait here for the end of a handshake.
  std::condition_variable ResumeCV;
  /// The thread of a handshake waits here for the running threads.
  std::condition_variable StoppedCV;
  /// Bits of `PollWord`: a handshake is in progress, and a cycle is requested.
  static constexpr uint32_t kStopBit = 1;
  static constexpr uint32_t kRequestBit = 2;
  std::atomic<uint32_t> PollWord{0};
  /// Thread of the handshake in progress.
  std::thread::id Stopper;
  uint32_t RunningCount = 0;
  MutatorRecord *Records = nullptr;

  std::mutex ControllerMtx;
  std::condition_variable TokenCV;
  /// The shutdown waits here for the active coordinators and the free token.
  std::condition_variable ShutdownCV;
  std::optional<ExclusiveState> Token;
  std::thread::id TokenOwner;
  /// Number of the threads that were admitted to drive a cycle and did not end
  /// it. The controller mutex guards it.
  uint32_t ActiveCoordinators = 0;
  /// Number of the next thread that asks for the exclusive token, and of the
  /// one that gets it next. The controller mutex guards both.
  uint64_t NextTicket = 0;
  uint64_t ServedTicket = 0;
  /// Innermost scope of the last thread that entered one. The controller mutex
  /// guards the list.
  DriverScope *Drivers = nullptr;
  /// Written with the controller mutex held. A wait under another mutex can
  /// read it, because the shutdown then takes that mutex to wake the waiter.
  std::atomic<bool> ShutDown{false};

  /// Time of the steady clock from which `autoCollect` runs a cycle.
  std::atomic<std::chrono::steady_clock::rep> NextAutoCycle{getNextAutoCycle()};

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
  /// See `Controller::registerStack`.
  Registration(Controller &C, std::vector<ValVariant> &S,
               PendingExnRecord **Current, FrameSource F = {}) noexcept;
  ~Registration() noexcept;
  Registration(const Registration &) = delete;
  Registration &operator=(const Registration &) = delete;

  Controller &getController() const noexcept { return Ctrl; }

  /// Make the thread run guest code of this registration again after a jump
  /// that skipped the ends of later registrations and of NativeScopes and
  /// CallbackScopes in them or in this one. Waits for a handshake in progress.
  void recover() noexcept;

  PendingExnRecord &getPendingExn() noexcept { return PendingExn; }
  /// References that the thread holds outside of its stack and that are roots
  /// until the registration ends. The thread changes them only in the running
  /// state.
  std::vector<RefVariant> &getAuxRoots() noexcept { return AuxRoots; }
  /// Head of the list of the shadow frames of the thread. All registrations of
  /// the thread share it, and it stays in place until the outermost one ends.
  std::atomic<ShadowFrame *> &getShadowHead() const noexcept {
    return Record->ShadowHead;
  }

private:
  friend struct WasmEdge::LayoutDigest;
  friend class CallbackScope;
  friend class Controller;

  Controller &Ctrl;
  const std::vector<ValVariant> &Stack;
  const FrameSource Frames;
  PendingExnRecord PendingExn;
  std::vector<RefVariant> AuxRoots;
  PendingExnRecord **const CurrentExn;
  PendingExnRecord *SavedExn = nullptr;
  Controller::MutatorRecord Own;
  /// Entry of the thread: the one of the outermost registration.
  Controller::MutatorRecord *Record;
  const Registration *Outer;
  /// State and number of the callbacks of the thread before the registration.
  MutatorState Saved = MutatorState::Blocked;
  uint32_t Callbacks;
};

/// RAII registration of the calling thread for a public call that stores a
/// reference in a container, grows a table, or adopts a container. The stack of
/// the registration holds the references `Roots`. Does nothing if the process
/// has no reference heap. The thread holds no short lock and does not own the
/// exclusive token. Throws only `std::bad_alloc`.
class MutatorScope {
public:
  explicit MutatorScope(Span<const RefVariant> Roots = {});
  ~MutatorScope() noexcept = default;
  MutatorScope(const MutatorScope &) = delete;
  MutatorScope &operator=(const MutatorScope &) = delete;

private:
  std::vector<ValVariant> Stack;
  std::optional<Registration> Reg;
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
  /// The dispatch record of the thread, with its fault eligibility and its
  /// fault target before the scope, or null.
  ThreadDispatch *const Dispatch;
  const bool SavedActive;
  Fault *const SavedTarget;
};

/// Put the calling thread in a NativeScope of the process, for a wait or a call
/// into other code. Does nothing if there is no reference heap. Creates none.
void enterNative(std::optional<NativeScope> &Scope) noexcept;

/// RAII span of a host callback and its hooks on a registered thread. The scope
/// starts and ends in the running state.
///
/// A host root that the thread releases leaves its producer at once, but it
/// stays a root until the innermost callback of the release ends. So the
/// callback can return a reference and release its root.
class CallbackScope {
public:
  explicit CallbackScope(Registration &R) noexcept
      : Ctrl(R.Ctrl), Record(*R.Record), Outer(Record.Callbacks++) {}
  ~CallbackScope() noexcept { Ctrl.endCallbacks(Record, Outer); }
  CallbackScope(const CallbackScope &) = delete;
  CallbackScope &operator=(const CallbackScope &) = delete;

private:
  Controller &Ctrl;
  Controller::MutatorRecord &Record;
  const uint32_t Outer;
};

/// RAII span in which the calling thread holds a long lock. The thread that
/// made the scope destroys it, after each later one.
class LockDepthScope {
public:
  /// `Lock` is the lock that `Controller::holdsLongLock` finds, or null.
  explicit LockDepthScope(const void *Lock = nullptr) noexcept;
  ~LockDepthScope() noexcept;
  LockDepthScope(const LockDepthScope &) = delete;
  LockDepthScope &operator=(const LockDepthScope &) = delete;

private:
  friend struct WasmEdge::LayoutDigest;
  friend class Controller;

  const void *const Lock;
  const LockDepthScope *const Outer;
};

/// Owner of a mutex that is a long lock. `LockT` is a standard lock type.
template <typename LockT> class LongLock {
public:
  explicit LongLock(typename LockT::mutex_type &Mutex)
      : Lock(Mutex), Depth(&Mutex) {}

private:
  const LockT Lock;
  const LockDepthScope Depth;
};

/// RAII span in which the calling thread runs an invocation or an async call of
/// a producer. The thread that made the scope destroys it, after each later
/// one.
class ProducerScope {
public:
  explicit ProducerScope(const void *Producer) noexcept;
  ~ProducerScope() noexcept;
  ProducerScope(const ProducerScope &) = delete;
  ProducerScope &operator=(const ProducerScope &) = delete;

  /// Make this the innermost scope of the thread after a jump that skipped the
  /// ends of later scopes. Also skips the later scopes of the long locks and of
  /// the finalizers.
  void recover() const noexcept;

private:
  friend struct WasmEdge::LayoutDigest;
  friend class Controller;

  const void *const Producer;
  const ProducerScope *const Outer;
  /// State of the thread at the start of the scope.
  const LockDepthScope *const Locks;
  const uint32_t LockDepth;
  const uint32_t LongLocks;
  const uint32_t Finalizers;
};

/// RAII span in which the calling thread runs the destructor of a module, which
/// calls the finalizer of the host data.
class FinalizerScope {
public:
  FinalizerScope() noexcept { ++getDepth(); }
  ~FinalizerScope() noexcept { --getDepth(); }
  FinalizerScope(const FinalizerScope &) = delete;
  FinalizerScope &operator=(const FinalizerScope &) = delete;

private:
  friend class Controller;
  friend class ProducerScope;

  /// Number of the scopes of the calling thread. Each access uses this
  /// function, because a program can have a second copy of the runtime that
  /// replaces it.
  WASMEDGE_EXPORT static uint32_t &getDepth() noexcept;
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
  friend class Controller;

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
  friend struct WasmEdge::LayoutDigest;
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

template <typename Fn> void Controller::forEachShadowRoot(Fn &&F) const {
  assuming(Stopper == std::this_thread::get_id());
  for (const auto *R = Records; R != nullptr; R = R->Next) {
    for (const auto *Frame = R->ShadowHead.load(std::memory_order_acquire);
         Frame != nullptr; Frame = Frame->Prev) {
      for (uint32_t I = 0; I < Frame->Count; ++I) {
        F(Frame->Slots[I]);
      }
    }
  }
}

template <typename Fn> void Controller::forEachFrameModule(Fn &&F) const {
  assuming(Stopper == std::this_thread::get_id());
  auto Call = [&F](const Runtime::Instance::ModuleInstance &Mod) { F(Mod); };
  const auto Visit = [](void *Data,
                        const Runtime::Instance::ModuleInstance &Mod) {
    (*static_cast<decltype(Call) *>(Data))(Mod);
  };
  for (const auto *R = Records; R != nullptr; R = R->Next) {
    for (const auto *Reg = R->Top; Reg != nullptr; Reg = Reg->Outer) {
      if (Reg->Frames.List != nullptr) {
        Reg->Frames.ForEachModule(Reg->Frames.List, Visit, &Call);
      }
    }
  }
}

} // namespace GC
} // namespace WasmEdge
