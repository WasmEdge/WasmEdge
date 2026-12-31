// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "executor/executor.h"

namespace WasmEdge {
namespace Executor {

Expect<void> Executor::runTableGetOp(Runtime::StackManager &StackMgr,
                                     Runtime::Instance::TableInstance &TabInst,
                                     const AST::Instruction Instr) {
  // Pop Idx from the stack.
  const auto AddrType = TabInst.getTableType().getLimit().getAddrType();
  uint64_t Idx = extractAddr(StackMgr.pop<ValVariant>(), AddrType);

  // Get table[Idx] and push it to the stack.
  return TabInst.getRefAddr(Idx)
      .map_error([&Instr, &Idx, &AddrType](auto E) {
        spdlog::error(ErrInfo::InfoInstruction(
            Instr.getOpCode(), Instr.getOffset(), {Idx},
            {ValTypeFromAddressType(AddrType)}));
        return E;
      })
      .and_then([&](auto Ref) -> Expect<void> {
        StackMgr.push(Ref);
        return {};
      });
}

Expect<void> Executor::runTableSetOp(Runtime::StackManager &StackMgr,
                                     Runtime::Instance::TableInstance &TabInst,
                                     const AST::Instruction Instr) {
  // Pop Ref from the stack.
  RefVariant Ref = StackMgr.pop<RefVariant>();

  // Pop Idx from the stack.
  const auto AddrType = TabInst.getTableType().getLimit().getAddrType();
  uint64_t Idx = extractAddr(StackMgr.pop<ValVariant>(), AddrType);

  // Set table[Idx] with Ref.
  return TabInst.setRefAddr(Idx, Ref).map_error([&Instr, &Idx,
                                                 &AddrType](auto E) {
    spdlog::error(ErrInfo::InfoInstruction(Instr.getOpCode(), Instr.getOffset(),
                                           {Idx},
                                           {ValTypeFromAddressType(AddrType)}));
    return E;
  });
}

Expect<void>
Executor::tableInit(Runtime::Instance::TableInstance &TabInst,
                    const Runtime::Instance::ElementInstance &ElemInst,
                    const uint64_t Dst, const uint64_t Src,
                    const std::optional<uint64_t> Len) noexcept {
  uint64_t Size = 0;
  uint64_t Count = 0;
  bool DstFits = false;
  TabInst.getContainerRecord().prepareImport();
  const bool Done = ElemInst.withRefs([&](Span<const RefVariant> Seg) noexcept {
    Size = Seg.size();
    Count = Len.value_or(Size);
    DstFits = TabInst.checkAccessBound(Dst, Count);
    if (!DstFits || Src > Size || Count > Size - Src) {
      return false;
    }
    const auto Res = TabInst.setRefs(Seg, Dst, Src, Count,
                                     ElemInst.getContainerRecord().getOwner());
    assuming(Res);
    return Res.has_value();
  });
  if (likely(Done)) {
    return {};
  }
  spdlog::error(ErrCode::Value::TableOutOfBounds);
  spdlog::error(DstFits ? ErrInfo::InfoBoundary(Src, Count, Size)
                        : ErrInfo::InfoBoundary(Dst, Count, TabInst.getSize()));
  return Unexpect(ErrCode::Value::TableOutOfBounds);
}

Expect<void>
Executor::runTableInitOp(Runtime::StackManager &StackMgr,
                         Runtime::Instance::TableInstance &TabInst,
                         Runtime::Instance::ElementInstance &ElemInst,
                         const AST::Instruction Instr) {
  // Pop the length, source, and destination from the stack.
  // Currently, the length and source offset from the element instance are
  // 32-bit.
  uint64_t Len = static_cast<uint64_t>(StackMgr.pop<uint32_t>());
  uint64_t Src = static_cast<uint64_t>(StackMgr.pop<uint32_t>());
  const auto AddrType = TabInst.getTableType().getLimit().getAddrType();
  uint64_t Dst = extractAddr(StackMgr.pop<ValVariant>(), AddrType);

  // Replace tab[Dst : Dst + Len] with elem[Src : Src + Len].
  return tableInit(TabInst, ElemInst, Dst, Src, Len)
      .map_error([&Instr](auto E) {
        spdlog::error(
            ErrInfo::InfoInstruction(Instr.getOpCode(), Instr.getOffset()));
        return E;
      });
}

Expect<void>
Executor::runElemDropOp(Runtime::Instance::ElementInstance &ElemInst) {
  // Clear element instance.
  ElemInst.clear();
  return {};
}

Expect<void>
Executor::runTableCopyOp(Runtime::StackManager &StackMgr,
                         Runtime::Instance::TableInstance &TabInstDst,
                         Runtime::Instance::TableInstance &TabInstSrc,
                         const AST::Instruction Instr) {
  // Pop the length, source, and destination from the stack.
  const auto AddrType1 = TabInstSrc.getTableType().getLimit().getAddrType();
  const auto AddrType2 = TabInstDst.getTableType().getLimit().getAddrType();
  uint64_t Len =
      extractAddr(StackMgr.pop<ValVariant>(), std::min(AddrType1, AddrType2));
  uint64_t Src = extractAddr(StackMgr.pop<ValVariant>(), AddrType1);
  uint64_t Dst = extractAddr(StackMgr.pop<ValVariant>(), AddrType2);

  // Replace tab_dst[Dst : Dst + Len] with tab_src[Src : Src + Len].
  // The overlapping region cases are handled in the setRefs() internal.
  auto LogError = [&Instr](auto E) {
    spdlog::error(
        ErrInfo::InfoInstruction(Instr.getOpCode(), Instr.getOffset()));
    return E;
  };
  EXPECTED_TRY(auto Refs, TabInstSrc.getRefs(Src, Len).map_error(LogError));
  return TabInstDst.setRefs(Refs, Dst, 0, Len, TabInstSrc.getModule())
      .map_error(LogError);
}

Expect<void>
Executor::runTableGrowOp(Runtime::StackManager &StackMgr,
                         Runtime::Instance::TableInstance &TabInst) {
  // Pop N for the growing size. The initial reference value stays on the
  // stack until the grow returns, because the grow can wait for a cycle.
  const auto AddrType = TabInst.getTableType().getLimit().getAddrType();
  uint64_t N = extractAddr(StackMgr.pop<ValVariant>(), AddrType);
  const auto Res = TabInst.growTable(N, StackMgr.peekTop<RefVariant>());
  StackMgr.dropTop(1);

  // Push the old size, or -1.
  pushAddr(StackMgr, Res ? *Res : static_cast<uint64_t>(-1), AddrType);
  return {};
}

Expect<void>
Executor::runTableSizeOp(Runtime::StackManager &StackMgr,
                         Runtime::Instance::TableInstance &TabInst) {
  // Push SZ = size to the stack.
  const auto AddrType = TabInst.getTableType().getLimit().getAddrType();
  pushAddr(StackMgr, TabInst.getSize(), AddrType);
  return {};
}

Expect<void> Executor::runTableFillOp(Runtime::StackManager &StackMgr,
                                      Runtime::Instance::TableInstance &TabInst,
                                      const AST::Instruction Instr) {
  // Pop the length, ref_value, and offset from the stack.
  const auto AddrType = TabInst.getTableType().getLimit().getAddrType();
  uint64_t Len = extractAddr(StackMgr.pop<ValVariant>(), AddrType);
  RefVariant Val = StackMgr.pop<RefVariant>();
  uint64_t Off = extractAddr(StackMgr.pop<ValVariant>(), AddrType);

  // Fill refs with ref_value.
  return TabInst.fillRefs(Val, Off, Len).map_error([&Instr](auto E) {
    spdlog::error(
        ErrInfo::InfoInstruction(Instr.getOpCode(), Instr.getOffset()));
    return E;
  });
}

} // namespace Executor
} // namespace WasmEdge
