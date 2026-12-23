// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "executor/executor.h"

namespace WasmEdge {
namespace Executor {

Expect<void>
Executor::runMemorySizeOp(Runtime::StackManager &StackMgr,
                          Runtime::Instance::MemoryInstance &MemInst) {
  // Push SZ = page size to the stack.
  const auto AddrType = MemInst.getMemoryType().getLimit().getAddrType();
  pushAddr(StackMgr, MemInst.getPageSize(), AddrType);
  return {};
}

Expect<void>
Executor::runMemoryGrowOp(Runtime::StackManager &StackMgr,
                          Runtime::Instance::MemoryInstance &MemInst) {
  // Pop N, the number of pages to grow.
  const auto AddrType = MemInst.getMemoryType().getLimit().getAddrType();
  uint64_t N = extractAddr(StackMgr.pop<ValVariant>(), AddrType);

  // Grow the page and push the result.
  const uint64_t CurrPageSize = MemInst.getPageSize();
  if (MemInst.growPage(N)) {
    pushAddr(StackMgr, CurrPageSize, AddrType);
  } else {
    pushAddr(StackMgr, static_cast<uint64_t>(-1), AddrType);
  }
  return {};
}

Expect<void>
Executor::memoryInit(Runtime::Instance::MemoryInstance &MemInst,
                     const Runtime::Instance::DataInstance &DataInst,
                     const uint64_t Dst, const uint64_t Src,
                     const std::optional<uint64_t> Len) noexcept {
  uint64_t Size = 0;
  uint64_t Count = 0;
  bool DstFits = false;
  const bool Done = DataInst.withData([&](Span<const Byte> Seg) noexcept {
    Size = Seg.size();
    Count = Len.value_or(Size);
    DstFits = MemInst.checkAccessBound(Dst, Count);
    if (!DstFits || Src > Size || Count > Size - Src) {
      return false;
    }
    const auto Res = MemInst.setBytes(Seg, Dst, Src, Count);
    assuming(Res);
    return Res.has_value();
  });
  if (likely(Done)) {
    return {};
  }
  spdlog::error(ErrCode::Value::MemoryOutOfBounds);
  spdlog::error(DstFits ? ErrInfo::InfoBoundary(Src, Count, Size)
                        : ErrInfo::InfoBoundary(Dst, Count, MemInst.getSize()));
  return Unexpect(ErrCode::Value::MemoryOutOfBounds);
}

Expect<void> Executor::runMemoryInitOp(
    Runtime::StackManager &StackMgr, Runtime::Instance::MemoryInstance &MemInst,
    Runtime::Instance::DataInstance &DataInst, const AST::Instruction &Instr) {
  // Pop the length, source, and destination from the stack.
  // Currently, the length and source offset from the data instance are
  // 32-bit.
  uint64_t Len = static_cast<uint64_t>(StackMgr.pop<uint32_t>());
  uint64_t Src = static_cast<uint64_t>(StackMgr.pop<uint32_t>());
  const auto AddrType = MemInst.getMemoryType().getLimit().getAddrType();
  uint64_t Dst = extractAddr(StackMgr.pop<ValVariant>(), AddrType);

  // Replace mem[Dst : Dst + Len] with data[Src : Src + Len].
  return memoryInit(MemInst, DataInst, Dst, Src, Len)
      .map_error([&Instr](auto E) {
        spdlog::error(
            ErrInfo::InfoInstruction(Instr.getOpCode(), Instr.getOffset()));
        return E;
      });
}

Expect<void>
Executor::runDataDropOp(Runtime::Instance::DataInstance &DataInst) {
  // Clear data instance.
  DataInst.clear();
  return {};
}

Expect<void>
Executor::runMemoryCopyOp(Runtime::StackManager &StackMgr,
                          Runtime::Instance::MemoryInstance &MemInstDst,
                          Runtime::Instance::MemoryInstance &MemInstSrc,
                          const AST::Instruction &Instr) {
  // Pop the length, source, and destination from the stack.
  const auto AddrType1 = MemInstSrc.getMemoryType().getLimit().getAddrType();
  const auto AddrType2 = MemInstDst.getMemoryType().getLimit().getAddrType();
  uint64_t Len =
      extractAddr(StackMgr.pop<ValVariant>(), std::min(AddrType1, AddrType2));
  uint64_t Src = extractAddr(StackMgr.pop<ValVariant>(), AddrType1);
  uint64_t Dst = extractAddr(StackMgr.pop<ValVariant>(), AddrType2);

  // Replace mem[Dst : Dst + Len] with mem[Src : Src + Len].
  // The overlapping region cases are handled in the setBytes() internal.
  auto LogError = [&Instr](auto E) {
    spdlog::error(
        ErrInfo::InfoInstruction(Instr.getOpCode(), Instr.getOffset()));
    return E;
  };
  EXPECTED_TRY(auto Data, MemInstSrc.getBytes(Src, Len).map_error(LogError));
  return MemInstDst.setBytes(Data, Dst, 0, Len).map_error(LogError);
}

Expect<void>
Executor::runMemoryFillOp(Runtime::StackManager &StackMgr,
                          Runtime::Instance::MemoryInstance &MemInst,
                          const AST::Instruction &Instr) {
  // Pop the length, value, and offset from the stack.
  const auto AddrType = MemInst.getMemoryType().getLimit().getAddrType();
  uint64_t Len = extractAddr(StackMgr.pop<ValVariant>(), AddrType);
  uint8_t Val = static_cast<uint8_t>(StackMgr.pop<uint32_t>());
  uint64_t Off = extractAddr(StackMgr.pop<ValVariant>(), AddrType);

  // Fill data with Val.
  return MemInst.fillBytes(Val, Off, Len).map_error([&Instr](auto E) {
    spdlog::error(
        ErrInfo::InfoInstruction(Instr.getOpCode(), Instr.getOffset()));
    return E;
  });
}

} // namespace Executor
} // namespace WasmEdge
