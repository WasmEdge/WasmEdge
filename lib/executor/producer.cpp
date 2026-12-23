// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "executor/producer.h"

#include "common/spdlog.h"
#include "runtime/component/thread.h"
#include "runtime/instance/memory.h"

#include <cassert>
#include <cstdlib>
#include <new>
#include <optional>

using namespace std::literals;

namespace WasmEdge {
namespace Executor {

void Producer::initStopState(StopState &S) const noexcept {
  S.Owner = this;
  S.Generation = &State->Generation;
  S.StartGeneration = State->Generation.load(std::memory_order_acquire);
}

void Producer::raiseStop() noexcept {
  {
    std::unique_lock Lock(State->LaunchMutex);
    State->Generation.fetch_add(1, std::memory_order_seq_cst);
    State->StopToken.store(1, std::memory_order_relaxed);
  }
  wakeWaiters();
}

void Producer::cancel(StopState &S) noexcept {
  S.Flag.store(1, std::memory_order_seq_cst);
  {
    std::unique_lock Lock(State->LaunchMutex);
    State->StopToken.store(1, std::memory_order_relaxed);
  }
  wakeWaiters();
}

Expect<AdmissionToken> Producer::admit(StopState &S) noexcept {
  std::optional<GC::NativeScope> Native;
  std::unique_lock Lock(State->LaunchMutex);
  if (unlikely(State->CleanupPending && !State->Closing)) {
    if (isReentrant() || GC::Controller::getLockDepth() != 0) {
      return Unexpect(ErrCode::Value::WrongVMWorkflow);
    }
    Lock.unlock();
    GC::enterNative(Native);
    Lock.lock();
    State->LaunchCond.wait(
        Lock, [this] { return !State->CleanupPending || State->Closing; });
  }
  if (unlikely(State->Closing)) {
    return Unexpect(ErrCode::Value::Interrupted);
  }
  ++State->AsyncCalls;
  initStopState(S);
  return AdmissionToken(State);
}

bool Producer::isReentrant() const noexcept {
  return GC::Controller::isFinalizing() ||
         GC::Controller::isInInvocationOf(getKey());
}

void Producer::beginTeardown() noexcept {
  if (unlikely(isReentrant())) {
    spdlog::critical("A VM or an executor ends in one of its own calls or in "
                     "the finalizer of a module."sv);
    std::abort();
  }
  {
    std::unique_lock Lock(State->LaunchMutex);
    assert((State->AsyncCalls == 0 || GC::Controller::getLockDepth() == 0) &&
           "end of a producer with async calls under a lock");
    State->Closing = true;
    State->Generation.fetch_add(1, std::memory_order_seq_cst);
    State->StopToken.store(1, std::memory_order_relaxed);
    State->LaunchCond.notify_all();
  }
  wakeWaiters();
  std::optional<GC::NativeScope> Native;
  GC::enterNative(Native);
  std::unique_lock Lock(State->LaunchMutex);
  State->LaunchCond.wait(Lock, [this] { return State->AsyncCalls == 0; });
}

Expect<CleanupGate> Producer::beginCleanup() noexcept {
  if (unlikely(isReentrant() || GC::Controller::getLockDepth() != 0)) {
    spdlog::error(ErrCode::Value::WrongVMWorkflow);
    spdlog::error("    The cleanup of a VM in a call or in the finalizer of a "
                  "module does nothing."sv);
    assert(false && "cleanup on a thread that cannot wait for the async calls");
    return Unexpect(ErrCode::Value::WrongVMWorkflow);
  }
  std::optional<GC::NativeScope> Native;
  GC::enterNative(Native);
  std::unique_lock Cleanup(State->CleanupMutex);
  {
    std::unique_lock Lock(State->LaunchMutex);
    State->CleanupPending = true;
    State->LaunchCond.wait(Lock, [this] { return State->AsyncCalls == 0; });
  }
  return CleanupGate(State, std::move(Cleanup));
}

CleanupGate::~CleanupGate() noexcept {
  if (State) {
    std::unique_lock Launch(State->LaunchMutex);
    State->CleanupPending = false;
    State->LaunchCond.notify_all();
  }
}

AdmissionToken::~AdmissionToken() noexcept {
  if (State) {
    std::unique_lock Lock(State->LaunchMutex);
    if (--State->AsyncCalls == 0) {
      State->LaunchCond.notify_all();
    }
  }
}

Expect<void>
Producer::enterWait(Runtime::Instance::MemoryInstance &Mem) const noexcept {
  std::unique_lock Lock(State->WaitMutex);
  try {
    ++State->Waits[&Mem];
  } catch (const std::bad_alloc &) {
    return Unexpect(ErrCode::Value::AllocationFailed);
  }
  return {};
}

void Producer::leaveWait(
    Runtime::Instance::MemoryInstance &Mem) const noexcept {
  std::unique_lock Lock(State->WaitMutex);
  const auto It = State->Waits.find(&Mem);
  if (--It->second == 0) {
    State->Waits.erase(It);
  }
}

void Producer::wakeWaiters() noexcept {
  std::unique_lock Lock(State->WaitMutex);
  for (const auto &Wait : State->Waits) {
    auto &Mem = *Wait.first;
    std::unique_lock ListLock(Mem.getWaiterMapMutex());
    for (auto &[Address, Waiter] : Mem.getWaiterMap()) {
      if (Waiter.Stop.Generation == &State->Generation &&
          Waiter.Stop.isStopped()) {
        std::unique_lock WaiterLock(Waiter.Mutex);
        Waiter.Cond.notify_all();
      }
    }
  }
}

Invocation::Invocation(const Producer &P, Invocation *Outer,
                       StopState *Launched,
                       const Runtime::Component::Thread *Task,
                       StopState *&Current) noexcept
    : Outer(Outer), Launched(Launched), Task(Task), State(P.State),
      Scope(P.getKey()), Current(Current) {
  P.initStopState(Own);
  std::unique_lock Lock(State->LaunchMutex);
  if (State->ActiveInvocations++ == 0) {
    State->StopToken.store(0, std::memory_order_relaxed);
  }
}

Invocation::~Invocation() noexcept {
  Current = nullptr;
  std::unique_lock Lock(State->LaunchMutex);
  --State->ActiveInvocations;
}

StopState &Invocation::getStop() noexcept {
  if (Task != nullptr) {
    if (auto *const Installed = Task->getStopState()) {
      return *Installed;
    }
  }
  return Launched != nullptr ? *Launched : Own;
}

} // namespace Executor
} // namespace WasmEdge
