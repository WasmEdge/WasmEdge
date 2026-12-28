// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "executor/executor.h"

namespace WasmEdge {
namespace Executor {

Expect<void>
Executor::runAtomicNotifyOp(Runtime::StackManager &StackMgr,
                            Runtime::Instance::MemoryInstance &MemInst,
                            const AST::Instruction &Instr) {
  ValVariant RawCount = StackMgr.pop();
  ValVariant &RawAddress = StackMgr.getTop();
  const auto AddrType = MemInst.getMemoryType().getLimit().getAddrType();
  uint64_t Address = extractAddr(RawAddress, AddrType);
  EXPECTED_TRY(checkOffsetOverflow(MemInst, Instr, Address, sizeof(uint32_t)));
  Address += Instr.getMemoryOffset();

  if (Address % sizeof(uint32_t) != 0) {
    spdlog::error(ErrCode::Value::UnalignedAtomicAccess);
    spdlog::error(
        ErrInfo::InfoInstruction(Instr.getOpCode(), Instr.getOffset()));
    return Unexpect(ErrCode::Value::UnalignedAtomicAccess);
  }

  uint64_t Count = extractAddr(RawCount, AddressType::I32);
  EXPECTED_TRY(
      auto Total,
      atomicNotify(MemInst, Address, Count).map_error([&Instr](auto E) {
        spdlog::error(E);
        spdlog::error(
            ErrInfo::InfoInstruction(Instr.getOpCode(), Instr.getOffset()));
        return E;
      }));
  RawAddress = emplaceAddr(Total, AddressType::I32);
  return {};
}

Expect<void> Executor::runMemoryFenceOp() {
  std::atomic_thread_fence(std::memory_order_seq_cst);
  return {};
}

Expect<uint64_t>
Executor::atomicNotify(Runtime::Instance::MemoryInstance &MemInst,
                       uint64_t Address, uint64_t Count) noexcept {
  // The error message should be handled by the caller, or the AOT mode will
  // produce the duplicated messages.
  if (!MemInst.checkAccessBound(Address, sizeof(uint32_t))) {
    return Unexpect(ErrCode::Value::MemoryOutOfBounds);
  }

  auto &WaiterMapMtx = MemInst.getWaiterMapMutex();
  auto &WaiterMap = MemInst.getWaiterMap();
  std::unique_lock<std::mutex> Locker(WaiterMapMtx);
  uint64_t Total = 0;
  auto Range = WaiterMap.equal_range(Address);
  for (auto Iterator = Range.first; Total < Count && Iterator != Range.second;
       ++Iterator) {
    {
      std::unique_lock<std::mutex> WaiterLocker(Iterator->second.Mutex);
      if (Iterator->second.Notified) {
        // Woken before, but still in the map.
        continue;
      }
      Iterator->second.Notified = true;
    }
    Iterator->second.Cond.notify_all();
    ++Total;
  }
  return Total;
}

void Executor::stop() noexcept {
  // A listed waiter stays alive while the lock is held, because its thread
  // takes the lock to leave.
  std::unique_lock<std::mutex> Locker(WaitersMutex);
  // The marked waiters do not take the token. Without a running execution it
  // would stay set and interrupt the next one.
  if (Waiters.empty() || RunningNum != 0) {
    StopToken.store(1, std::memory_order_relaxed);
  }
  for (auto *Waiter : Waiters) {
    std::unique_lock<std::mutex> WaiterLocker(Waiter->Mutex);
    Waiter->Cancelled = true;
    Waiter->Notified = true;
    Waiter->Cond.notify_all();
  }
}

thread_local const Executor::RunningScope *Executor::RunningScope::Innermost =
    nullptr;

Executor::RunningCount::RunningCount(Executor &Ex) noexcept : Exec(&Ex) {
  std::unique_lock<std::mutex> Locker(Exec->WaitersMutex);
  ++Exec->RunningNum;
}

Executor::RunningCount::~RunningCount() noexcept {
  if (Exec) {
    std::unique_lock<std::mutex> Locker(Exec->WaitersMutex);
    --Exec->RunningNum;
  }
}

Executor::RunningScope Executor::RunningCount::enter() && noexcept {
  return RunningScope(std::move(*this));
}

Executor::RunningScope::RunningScope(Executor &Ex) noexcept
    : Exec(&Ex), Outer(Innermost) {
  const auto *Scope = Outer;
  while (Scope && Scope->Exec != Exec) {
    Scope = Scope->Outer;
  }
  if (!Scope) {
    Count.emplace(Ex);
  }
  Innermost = this;
}

Executor::RunningScope::RunningScope(RunningCount &&C) noexcept
    : Exec(C.Exec), Count(std::move(C)), Outer(Innermost) {
  Innermost = this;
}

Executor::RunningScope::~RunningScope() noexcept { Innermost = Outer; }

} // namespace Executor
} // namespace WasmEdge
