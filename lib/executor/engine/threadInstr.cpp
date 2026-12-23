// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "executor/executor.h"

namespace WasmEdge {
namespace Executor {

Expect<void>
Executor::runAtomicNotifyOp(Runtime::StackManager &StackMgr,
                            Runtime::Instance::MemoryInstance &MemInst,
                            const AST::Instruction &Instr) noexcept {
  auto [RawCount, RawAddress] = StackMgr.popsPeekTop<ValVariant, ValVariant>();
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
  StackMgr.emplaceTop(static_cast<uint32_t>(Total));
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

  using WaitState = Runtime::Instance::MemoryInstance::WaitState;
  auto &WaiterMapMtx = MemInst.getWaiterMapMutex();
  auto &WaiterMap = MemInst.getWaiterMap();
  std::unique_lock<std::mutex> Locker(WaiterMapMtx);
  uint64_t Total = 0;
  auto Range = WaiterMap.equal_range(Address);
  for (auto Iterator = Range.first; Total < Count && Iterator != Range.second;
       ++Iterator) {
    auto &Waiter = Iterator->second;
    {
      std::unique_lock<std::mutex> WaiterLocker(Waiter.Mutex);
      if (Waiter.State != WaitState::Parked || Waiter.Stop.isStopped()) {
        continue;
      }
      Waiter.State = WaitState::Notified;
    }
    Waiter.Cond.notify_all();
    ++Total;
  }
  return Total;
}

} // namespace Executor
} // namespace WasmEdge
