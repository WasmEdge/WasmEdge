// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "gc/controller.h"

#include "common/spdlog.h"
#include "runtime/containerrecord.h"
#include "runtime/instance/tag.h"
#include "runtime/refheap.h"
#include "runtime/sharedstate.h"

#include <algorithm>
#include <cassert>
#include <exception>

using namespace std::literals;

namespace WasmEdge {
namespace GC {

namespace {
/// Most workers of one controller. They all take the objects from one list
/// under one mutex, so more threads add little. Each one also takes address
/// space for its stack, which a 32-bit host lacks.
constexpr uint32_t kMaxWorkers = 4;

/// Raise or lower the lock depth of a thread for a long lock.
void raiseLongLock(ThreadRecord &Thread) noexcept {
  ++Thread.LockDepth;
  ++Thread.LongLocks;
}
void lowerLongLock(ThreadRecord &Thread) noexcept {
  --Thread.LockDepth;
  --Thread.LongLocks;
}
} // namespace

void PendingExnRecord::set(Runtime::Instance::TagInstance &T, uint64_t Off,
                           Span<const ValVariant> Vals) noexcept {
  const auto Types = T.getTagType().getAssocValTypes();
  assuming(Vals.size() == Types.size());
  Tag = &T;
  ExnOffset = Off;
  Payload.assign(Vals.begin(), Vals.end());
  RefMap.clear();
  for (const auto &Type : Types) {
    RefMap.push_back(Type.isRefType());
  }
}

void PendingExnRecord::clear() noexcept {
  Tag = nullptr;
  ExnOffset = 0;
  Payload.clear();
  RefMap.clear();
}

Registration::Registration(Controller &C, std::vector<ValVariant> &S,
                           PendingExnRecord **Current, FrameSource F) noexcept
    : Ctrl(C), Stack(S), Frames(F), CurrentExn(Current) {
  if (CurrentExn != nullptr) {
    SavedExn = std::exchange(*CurrentExn, &PendingExn);
  }
  const auto Self = std::this_thread::get_id();
  std::unique_lock Lock(Ctrl.RegistryMtx);
  Record = Ctrl.findRecordLocked(Self);
  if (Record == nullptr) {
    Record = &Own;
    Own.Tid = Self;
    Ctrl.admitLocked(Lock, Own);
    Own.Next = Ctrl.Records;
    if (Own.Next != nullptr) {
      Own.Next->Prev = &Own;
    }
    Ctrl.Records = &Own;
  } else {
    Saved = Record->State;
    Ctrl.admitLocked(Lock, *Record);
  }
  Outer = std::exchange(Record->Top, this);
  Callbacks = Record->Callbacks;
}

Registration::~Registration() noexcept {
  if (CurrentExn != nullptr) {
    *CurrentExn = SavedExn;
  }
  std::unique_lock Lock(Ctrl.RegistryMtx);
  assuming(Record->Top == this);
  assuming(Record->State == MutatorState::Running);
  Record->Top = Outer;
  Ctrl.setStateLocked(*Record, Saved);
  if (Outer == nullptr) {
    (Own.Prev != nullptr ? Own.Prev->Next : Ctrl.Records) = Own.Next;
    if (Own.Next != nullptr) {
      Own.Next->Prev = Own.Prev;
    }
  }
}

void Registration::recover() noexcept {
  if (CurrentExn != nullptr) {
    *CurrentExn = &PendingExn;
  }
  {
    std::unique_lock Lock(Ctrl.RegistryMtx);
    Record->Top = this;
    Ctrl.admitLocked(Lock, *Record);
  }
  Ctrl.endCallbacks(*Record, Callbacks);
}

NativeScope::NativeScope(Controller &C) noexcept
    : Ctrl(C), Dispatch(getDispatch()),
      SavedActive(Dispatch != nullptr &&
                  Dispatch->Active.load(std::memory_order_relaxed)),
      SavedTarget(Dispatch != nullptr ? Dispatch->Target : nullptr) {
  if (Dispatch != nullptr) {
    Dispatch->Active.store(false, std::memory_order_relaxed);
  }
  assert(Runtime::ContainerRecord::ReadLock::getDepth() == 0);
  std::unique_lock Lock(Ctrl.RegistryMtx);
  Record = Ctrl.findRecordLocked(std::this_thread::get_id());
  if (Record != nullptr) {
    Saved = Record->State;
    Ctrl.setStateLocked(*Record, MutatorState::NativeRunning);
  }
}

NativeScope::~NativeScope() noexcept {
  assert(Runtime::ContainerRecord::ReadLock::getDepth() == 0);
  if (Record != nullptr && Saved == MutatorState::Running) {
    std::unique_lock Lock(Ctrl.RegistryMtx);
    Ctrl.admitLocked(Lock, *Record);
  }
  if (Dispatch != nullptr) {
    Dispatch->Target = SavedTarget;
    Dispatch->Active.store(SavedActive, std::memory_order_relaxed);
  }
}

MutatorScope::MutatorScope(Span<const RefVariant> Roots)
    : Stack(Roots.begin(), Roots.end()) {
  if (auto *Heap = Runtime::getSharedState().Heap.load()) {
    Reg.emplace(*Heap->getController(), Stack, nullptr);
  }
}

void enterNative(std::optional<NativeScope> &Scope) noexcept {
  if (auto *Heap = Runtime::getSharedState().Heap.load()) {
    Scope.emplace(*Heap->getController());
  }
}

LockDepthScope::LockDepthScope(const void *Lock) noexcept
    : Lock(Lock), Outer(std::exchange(getThreadRecord().Locks, this)) {
  raiseLongLock(getThreadRecord());
}

LockDepthScope::~LockDepthScope() noexcept {
  auto &Thread = getThreadRecord();
  Thread.Locks = Outer;
  lowerLongLock(Thread);
}

ProducerScope::ProducerScope(const void *Producer) noexcept
    : Producer(Producer),
      Outer(std::exchange(getThreadRecord().Producers, this)),
      Locks(getThreadRecord().Locks), LockDepth(getThreadRecord().LockDepth),
      LongLocks(getThreadRecord().LongLocks),
      Finalizers(getThreadRecord().Finalizers) {}

ProducerScope::~ProducerScope() noexcept {
  getThreadRecord().Producers = Outer;
}

void ProducerScope::recover() const noexcept {
  auto &Thread = getThreadRecord();
  Thread.Producers = this;
  Thread.Locks = Locks;
  Thread.LockDepth = LockDepth;
  Thread.LongLocks = LongLocks;
  Thread.Finalizers = Finalizers;
}

uint32_t &FinalizerScope::getDepth() noexcept {
  return getThreadRecord().Finalizers;
}

Expect<ExclusiveWindow> ExclusiveWindow::enter(Controller &C,
                                               ExclusiveState S) noexcept {
  EXPECTED_TRY(C.takeToken(S));
  if (Controller::stopsMutators(S)) {
    C.stopMutators(S);
  }
  return ExclusiveWindow(C, S);
}

DriverScope::DriverScope(Controller &C) noexcept
    : Ctrl(C), Tid(std::this_thread::get_id()) {
  std::unique_lock Lock(Ctrl.ControllerMtx);
  Next = std::exchange(Ctrl.Drivers, this);
  if (Next != nullptr) {
    Next->Prev = this;
  }
}

DriverScope::~DriverScope() noexcept {
  assuming(Tid == std::this_thread::get_id());
  {
    std::unique_lock Lock(Ctrl.ControllerMtx);
    (Prev != nullptr ? Prev->Next : Ctrl.Drivers) = Next;
    if (Next != nullptr) {
      Next->Prev = Prev;
    }
  }
  Ctrl.handleRequest(true);
}

Controller::~Controller() noexcept {
  assuming(Records == nullptr);
  assuming(Drivers == nullptr);
  shutdown();
}

Registration Controller::registerStack(std::vector<ValVariant> &Stack,
                                       PendingExnRecord **Current,
                                       FrameSource Frames) noexcept {
  return Registration(*this, Stack, Current, Frames);
}

std::optional<MutatorState> Controller::currentMutatorState() noexcept {
  std::unique_lock Lock(RegistryMtx);
  if (const auto *R = findRecordLocked(std::this_thread::get_id())) {
    return R->State;
  }
  return std::nullopt;
}

bool Controller::holdsLongLock(const void *Lock) noexcept {
  const auto *Scope = getThreadRecord().Locks;
  while (Scope != nullptr && Scope->Lock != Lock) {
    Scope = Scope->Outer;
  }
  return Scope != nullptr;
}

bool Controller::isInInvocationOf(const void *Producer) noexcept {
  const auto *Scope = getThreadRecord().Producers;
  while (Scope != nullptr && Scope->Producer != Producer) {
    Scope = Scope->Outer;
  }
  return Scope != nullptr;
}

Controller::MutatorRecord *
Controller::findRecordLocked(std::thread::id Tid) noexcept {
  auto *R = Records;
  while (R != nullptr && R->Tid != Tid) {
    R = R->Next;
  }
  return R;
}

Controller::MutatorRecord *Controller::findCallbackRecord() noexcept {
  std::unique_lock Lock(RegistryMtx);
  auto *const R = findRecordLocked(std::this_thread::get_id());
  return R != nullptr && R->Callbacks != 0 ? R : nullptr;
}

void Controller::endCallbacks(MutatorRecord &R, uint32_t Depth) noexcept {
  R.Callbacks = Depth;
  if (unlikely(R.LastRelease != nullptr && R.LastRelease->Depth > Depth)) {
    R.LastRelease = Alloc.endDeferredRoots(R.LastRelease, Depth);
  }
}

void Controller::setStateLocked(MutatorRecord &R, MutatorState S) noexcept {
  if (R.State == S) {
    return;
  }
  if (S == MutatorState::Running) {
    ++RunningCount;
  } else if (R.State == MutatorState::Running) {
    --RunningCount;
    if (isStopping()) {
      StoppedCV.notify_one();
    }
  }
  R.State = S;
}

void Controller::admitLocked(std::unique_lock<std::mutex> &Lock,
                             MutatorRecord &R) noexcept {
  while (isStopping() && Stopper != R.Tid) {
    if (R.State == MutatorState::Running) {
      setStateLocked(R, MutatorState::Blocked);
    }
    ResumeCV.wait(Lock);
  }
  setStateLocked(R, MutatorState::Running);
}

void Controller::handlePoll() noexcept {
  if (isStopping()) {
    park();
  }
  if (isShutDown()) {
    PollWord.fetch_and(~kRequestBit, std::memory_order_relaxed);
    return;
  }
  runRequestedCycles();
}

void Controller::park() noexcept {
  std::unique_lock Lock(RegistryMtx);
  auto *R = findRecordLocked(std::this_thread::get_id());
  if (R != nullptr && R->State == MutatorState::Running) {
    admitLocked(Lock, *R);
  }
}

bool Controller::stopMutators(ExclusiveState S) noexcept {
  const auto Self = std::this_thread::get_id();
  std::unique_lock Lock(RegistryMtx);
  assuming(!isStopping());
  Stopper = Self;
  PollWord.fetch_or(kStopBit, std::memory_order_relaxed);
  const auto *R = findRecordLocked(Self);
  const uint32_t Own =
      R != nullptr && R->State == MutatorState::Running ? 1 : 0;
  StoppedCV.wait(Lock, [&] {
    return RunningCount == Own ||
           (S == ExclusiveState::Collect && isShutDown());
  });
  return RunningCount == Own;
}

void Controller::resumeMutators() noexcept {
  std::unique_lock Lock(RegistryMtx);
  assuming(Stopper == std::this_thread::get_id());
  Stopper = {};
  PollWord.fetch_and(~kStopBit, std::memory_order_relaxed);
  ResumeCV.notify_all();
}

void Controller::takeTokenLocked(ExclusiveState S) noexcept {
  Token = S;
  TokenOwner = std::this_thread::get_id();
  ++ServedTicket;
  if (S == ExclusiveState::Collect) {
    ++ActiveCoordinators;
  }
  raiseLongLock(getThreadRecord());
}

Expect<void> Controller::takeToken(ExclusiveState S) noexcept {
  uint64_t Ticket;
  const auto TryTake = [&]() noexcept {
    if (ShutDown || Token || ServedTicket != Ticket) {
      return false;
    }
    takeTokenLocked(S);
    return true;
  };
  {
    std::unique_lock Lock(ControllerMtx);
    Ticket = NextTicket++;
    if (TryTake()) {
      return {};
    }
    if (ShutDown) {
      return Unexpect(ErrCode::Value::RuntimeInitFailed);
    }
    assuming(TokenOwner != std::this_thread::get_id());
  }
  // The lock ends before the scope does.
  const NativeScope Native(*this);
  std::unique_lock Lock(ControllerMtx);
  TokenCV.wait(Lock, [&]() noexcept {
    return ShutDown || (!Token && ServedTicket == Ticket);
  });
  if (!TryTake()) {
    return Unexpect(ErrCode::Value::RuntimeInitFailed);
  }
  return {};
}

bool Controller::tryTakeToken(ExclusiveState S) noexcept {
  std::unique_lock Lock(ControllerMtx);
  if (ShutDown || Token || ServedTicket != NextTicket) {
    return false;
  }
  ++NextTicket;
  takeTokenLocked(S);
  return true;
}

void Controller::releaseToken(ExclusiveState S) noexcept {
  if (stopsMutators(S)) {
    resumeMutators();
  }
  std::unique_lock Lock(ControllerMtx);
  assuming(Token == S);
  assuming(TokenOwner == std::this_thread::get_id());
  Token.reset();
  TokenOwner = {};
  if (S == ExclusiveState::Collect) {
    --ActiveCoordinators;
  }
  lowerLongLock(getThreadRecord());
  TokenCV.notify_all();
  ShutdownCV.notify_all();
}

bool Controller::ownsToken() noexcept {
  std::unique_lock Lock(ControllerMtx);
  return TokenOwner == std::this_thread::get_id();
}

void Controller::runRequestedCycles() noexcept {
  while (isCycleRequested() && canDriveCycle()) {
    if (!driveCycle()) {
      return;
    }
  }
}

bool Controller::canDriveCycle() noexcept {
  {
    std::unique_lock Lock(ControllerMtx);
    if (ShutDown || TokenOwner == std::this_thread::get_id() ||
        isInDriverScopeLocked()) {
      return false;
    }
  }
  return currentMutatorState() == MutatorState::Running;
}

bool Controller::isInDriverScopeLocked() const noexcept {
  const auto Self = std::this_thread::get_id();
  const auto *Scope = Drivers;
  while (Scope != nullptr && Scope->Tid != Self) {
    Scope = Scope->Next;
  }
  return Scope != nullptr;
}

bool Controller::driveCycle() noexcept {
  const auto Window = ExclusiveWindow::enter(*this, ExclusiveState::Collect);
  if (!Window) {
    return false;
  }
  const uint32_t Before =
      PollWord.fetch_and(~kRequestBit, std::memory_order_relaxed);
  return (Before & kRequestBit) == 0 || runCycle(CycleKind::Object);
}

bool Controller::runCycle(CycleKind Kind) noexcept {
  NextAutoCycle.store(getNextAutoCycle(), std::memory_order_relaxed);
  return Alloc.runCycle(Kind);
}

bool Controller::commitCycle() noexcept {
  std::unique_lock Lock(ControllerMtx);
  return !ShutDown;
}

void Controller::runAutoCycle() noexcept {
  if (!canDriveCycle() || !tryTakeToken(ExclusiveState::Collect)) {
    return;
  }
  const ExclusiveWindow Window(*this, ExclusiveState::Collect);
  // Another thread can run a cycle before this one has the token.
  if (isAutoCycleDue()) {
    PollWord.fetch_and(~kRequestBit, std::memory_order_relaxed);
    runCycle(CycleKind::Object);
  }
}

void Controller::handleRequest(bool Here) noexcept {
  if (!isCycleRequested()) {
    return;
  }
  {
    std::unique_lock Lock(ControllerMtx);
    if (ShutDown || isInDriverScopeLocked()) {
      return;
    }
  }
  if (Here && getLockDepth() == 0) {
    runRequestedCycles();
  }
  if (isCycleRequested() && getWorkerState() == WorkerState::Running) {
    Alloc.wakeDriver();
  }
}

bool Controller::collect(CycleKind Kind) noexcept {
  if (ownsToken()) {
    return false;
  }
  const auto Window = ExclusiveWindow::enter(*this, ExclusiveState::Collect);
  if (!Window) {
    return false;
  }
  return runCycle(Kind);
}

bool Controller::makeRoom() noexcept { return collect(); }

Expect<void> Controller::tryStartWorkers(bool IsExplicit) noexcept {
  if (getWorkerState() == WorkerState::Running) {
    return {};
  }
  const NativeScope Native(*this);
  std::unique_lock Lock(WorkerStartMtx, std::defer_lock);
  if (IsExplicit) {
    Lock.lock();
  } else if (!Lock.try_lock()) {
    return {};
  }
  switch (getWorkerState()) {
  case WorkerState::Running:
    return {};
  case WorkerState::ShutDown:
    return Unexpect(ErrCode::Value::RuntimeInitFailed);
  case WorkerState::Failed:
    if (!IsExplicit) {
      return {};
    }
    break;
  default:
    break;
  }
  Workers.store(WorkerState::Starting, std::memory_order_release);
  try {
    auto Started = std::make_unique<WorkerPool>(Alloc);
    const uint32_t Count =
        std::clamp(std::thread::hardware_concurrency(), 1U, kMaxWorkers);
    Started->Threads.reserve(Count);
    for (uint32_t I = 0; I < Count; ++I) {
      Started->Threads.emplace_back([this, &S = Started->Signals] {
        while (Alloc.serveCycles(S)) {
          driveCycle();
        }
      });
    }
    Pool = std::move(Started);
    Alloc.releaseWorkers(Pool->Signals);
  } catch (const std::exception &) {
    Workers.store(WorkerState::Failed, std::memory_order_release);
    return Unexpect(ErrCode::Value::RuntimeInitFailed);
  }
  Workers.store(WorkerState::Running, std::memory_order_release);
  return {};
}

void Controller::startWorkersAtEntry() noexcept {
  auto *const Heap = Runtime::RefHeap::getGlobal();
  if (unlikely(Heap == nullptr)) {
    return;
  }
  auto &Ctrl = *Heap->getController();
  if (likely(Ctrl.getWorkerState() != WorkerState::NotStarted) ||
      isNestedCall()) {
    return;
  }
  // A shutdown also gives an error.
  if (!Ctrl.tryStartWorkers(false) &&
      Ctrl.getWorkerState() == WorkerState::Failed) {
    spdlog::warn("The threads of the garbage collector cannot start. The "
                 "threads that run Wasm collect without them. Call "
                 "WasmEdge_RuntimeStartCollector to try again."sv);
  }
}

void Controller::shutdown() noexcept {
  const NativeScope Native(*this);
  {
    // An attempt in progress holds the mutex until its end.
    std::unique_lock Lock(WorkerStartMtx);
    Workers.store(WorkerState::ShutDown, std::memory_order_release);
  }
  {
    std::unique_lock Lock(ControllerMtx);
    ShutDown = true;
    TokenCV.notify_all();
  }
  {
    std::unique_lock Lock(RegistryMtx);
    StoppedCV.notify_all();
  }
  Alloc.wakeCoordinator();
  {
    const auto Self = std::this_thread::get_id();
    std::unique_lock Lock(ControllerMtx);
    ShutdownCV.wait(Lock, [&]() noexcept {
      return ActiveCoordinators == 0 || TokenOwner == Self;
    });
    ShutdownCV.wait(Lock,
                    [&]() noexcept { return !Token || TokenOwner == Self; });
  }
  std::unique_lock Lock(WorkerStartMtx);
  if (Pool) {
    Pool->stop();
  }
}

void Controller::WorkerPool::stop() noexcept {
  Alloc.stopWorkers(Signals);
  for (auto &Thread : Threads) {
    if (Thread.joinable() && Thread.get_id() != std::this_thread::get_id()) {
      Thread.join();
    }
  }
}

} // namespace GC

uint32_t &Runtime::ContainerRecord::ReadLock::getDepth() noexcept {
  return GC::getThreadRecord().ReadLocks;
}

} // namespace WasmEdge
