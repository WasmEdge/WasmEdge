// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "gc/controller.h"

#include "runtime/instance/tag.h"

#include <algorithm>
#include <exception>

namespace WasmEdge {
namespace GC {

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
                           PendingExnRecord **Current) noexcept
    : Ctrl(C), Stack(S), CurrentExn(Current) {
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

NativeScope::NativeScope(Controller &C) noexcept : Ctrl(C) {
  std::unique_lock Lock(Ctrl.RegistryMtx);
  Record = Ctrl.findRecordLocked(std::this_thread::get_id());
  if (Record != nullptr) {
    Saved = Record->State;
    Ctrl.setStateLocked(*Record, MutatorState::NativeRunning);
  }
}

NativeScope::~NativeScope() noexcept {
  if (Record != nullptr && Saved == MutatorState::Running) {
    std::unique_lock Lock(Ctrl.RegistryMtx);
    Ctrl.admitLocked(Lock, *Record);
  }
}

Expect<ExclusiveWindow> ExclusiveWindow::enter(Controller &C,
                                               ExclusiveState S) noexcept {
  EXPECTED_TRY(C.takeToken(S));
  if (Controller::stopsMutators(S)) {
    C.stopMutators();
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
                                       PendingExnRecord **Current) noexcept {
  return Registration(*this, Stack, Current);
}

std::optional<MutatorState> Controller::currentMutatorState() noexcept {
  std::unique_lock Lock(RegistryMtx);
  if (const auto *R = findRecordLocked(std::this_thread::get_id())) {
    return R->State;
  }
  return std::nullopt;
}

Controller::MutatorRecord *
Controller::findRecordLocked(std::thread::id Tid) noexcept {
  auto *R = Records;
  while (R != nullptr && R->Tid != Tid) {
    R = R->Next;
  }
  return R;
}

void Controller::setStateLocked(MutatorRecord &R, MutatorState S) noexcept {
  if (R.State == S) {
    return;
  }
  if (S == MutatorState::Running) {
    ++RunningCount;
  } else if (R.State == MutatorState::Running) {
    --RunningCount;
    if (StopFlag.load(std::memory_order_relaxed)) {
      StoppedCV.notify_one();
    }
  }
  R.State = S;
}

void Controller::admitLocked(std::unique_lock<std::mutex> &Lock,
                             MutatorRecord &R) noexcept {
  while (StopFlag.load(std::memory_order_relaxed) && Stopper != R.Tid) {
    if (R.State == MutatorState::Running) {
      setStateLocked(R, MutatorState::Blocked);
    }
    ResumeCV.wait(Lock);
  }
  setStateLocked(R, MutatorState::Running);
}

void Controller::park() noexcept {
  std::unique_lock Lock(RegistryMtx);
  auto *R = findRecordLocked(std::this_thread::get_id());
  if (R != nullptr && R->State == MutatorState::Running) {
    admitLocked(Lock, *R);
  }
}

void Controller::stopMutators() noexcept {
  const auto Self = std::this_thread::get_id();
  std::unique_lock Lock(RegistryMtx);
  assuming(!StopFlag.load(std::memory_order_relaxed));
  Stopper = Self;
  StopFlag.store(true, std::memory_order_relaxed);
  const auto *R = findRecordLocked(Self);
  const uint32_t Own =
      R != nullptr && R->State == MutatorState::Running ? 1 : 0;
  StoppedCV.wait(Lock, [&] { return RunningCount == Own; });
}

void Controller::resumeMutators() noexcept {
  std::unique_lock Lock(RegistryMtx);
  assuming(Stopper == std::this_thread::get_id());
  Stopper = {};
  StopFlag.store(false, std::memory_order_relaxed);
  ResumeCV.notify_all();
}

Expect<void> Controller::takeToken(ExclusiveState S) noexcept {
  const auto Self = std::this_thread::get_id();
  const auto TryTake = [&]() noexcept {
    if (ShutDown || Token) {
      return false;
    }
    Token = S;
    TokenOwner = Self;
    return true;
  };
  {
    std::unique_lock Lock(ControllerMtx);
    if (TryTake()) {
      return {};
    }
    assuming(TokenOwner != Self);
    if (ShutDown) {
      return Unexpect(ErrCode::Value::RuntimeInitFailed);
    }
  }
  // The lock ends before the scope does.
  const NativeScope Native(*this);
  std::unique_lock Lock(ControllerMtx);
  TokenCV.wait(Lock, [&]() noexcept { return ShutDown || !Token; });
  if (!TryTake()) {
    return Unexpect(ErrCode::Value::RuntimeInitFailed);
  }
  return {};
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
  TokenCV.notify_all();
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
  if (CycleRequested.exchange(false, std::memory_order_relaxed)) {
    Alloc.runCycle();
  }
  return true;
}

void Controller::handleRequest(bool Here) noexcept {
  if (!isCycleRequested()) {
    return;
  }
  {
    std::unique_lock Lock(ControllerMtx);
    if (isInDriverScopeLocked()) {
      return;
    }
  }
  if (Here) {
    runRequestedCycles();
  }
  if (isCycleRequested() && getWorkerState() == WorkerState::Running) {
    Alloc.wakeDriver();
  }
}

bool Controller::collect() noexcept {
  if (Gate == CycleAdmission::Closed || ownsToken()) {
    return false;
  }
  const auto Window = ExclusiveWindow::enter(*this, ExclusiveState::Collect);
  if (!Window) {
    return false;
  }
  Alloc.runCycle();
  return true;
}

bool Controller::makeRoom() noexcept {
  if (Gate == CycleAdmission::Closed) {
    Heap.finishSweep();
    return true;
  }
  return collect();
}

Expect<void> Controller::tryStartWorkers(bool WaitForAttempt) noexcept {
  if (getWorkerState() == WorkerState::Running) {
    return {};
  }
  const NativeScope Native(*this);
  std::unique_lock Lock(WorkerStartMtx, std::defer_lock);
  if (WaitForAttempt) {
    Lock.lock();
  } else if (!Lock.try_lock()) {
    return {};
  }
  switch (getWorkerState()) {
  case WorkerState::Running:
    return {};
  case WorkerState::ShutDown:
    return Unexpect(ErrCode::Value::RuntimeInitFailed);
  default:
    break;
  }
  Workers.store(WorkerState::Starting, std::memory_order_release);
  try {
    auto Started = std::make_unique<WorkerPool>(Alloc);
    const uint32_t Count = std::max(1U, std::thread::hardware_concurrency());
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

bool Controller::isShutDown() noexcept {
  std::unique_lock Lock(ControllerMtx);
  return ShutDown;
}

void Controller::shutdown() noexcept {
  const NativeScope Native(*this);
  std::unique_ptr<WorkerPool> Last;
  {
    std::unique_lock Lock(WorkerStartMtx);
    Workers.store(WorkerState::ShutDown, std::memory_order_release);
    Last = std::move(Pool);
  }
  {
    std::unique_lock Lock(ControllerMtx);
    ShutDown = true;
    TokenCV.notify_all();
  }
}

Controller::WorkerPool::~WorkerPool() noexcept {
  Alloc.stopWorkers(Signals);
  for (auto &Thread : Threads) {
    Thread.join();
  }
}

} // namespace GC
} // namespace WasmEdge
