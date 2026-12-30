// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/ast/instruction.h - Instruction class definition ---------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the declaration of the Instruction node class and the
/// instruction buffer, which holds one record for each instruction:
///
///   [OpCode:u16, Size:u16, Offset:u32, Immediates...]
///
/// The records are aligned as ValType, and the jumps are in bytes.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/enum_ast.hpp"
#include "common/errcode.h"
#include "common/span.h"
#include "common/types.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace AST {

class InstrBuf;

/// Instruction node class. A view of one record, and the record iterator.
class Instruction {
public:
  struct JumpDescriptor {
    uint32_t TargetIndex;
    uint32_t StackEraseBegin;
    uint32_t StackEraseEnd;
    int32_t PCOffset;
  };
  struct BrCastDescriptor {
    struct JumpDescriptor Jump;
    ValType RType1, RType2;
  };
  struct CatchDescriptor {
    bool IsAll : 1;
    bool IsRef : 1;
    uint32_t TagIndex;
    struct JumpDescriptor Jump;
  };
  struct TryDescriptor {
    BlockType ResType;
    uint32_t BlockParamNum;
    uint32_t JumpEnd;
    uint32_t CatchNum;
  };

  /// Default constructor.
  Instruction() noexcept = default;

  /// \name Types and functions of the record iterator.
  /// @{
  using iterator_category = std::input_iterator_tag;
  using value_type = Instruction;
  using difference_type = ptrdiff_t;
  using pointer = const Instruction *;
  using reference = const Instruction &;

  const Instruction &operator*() const noexcept { return *this; }
  Instruction &operator++() noexcept {
    Ptr += getSize();
    return *this;
  }
  bool operator==(const Instruction &Instr) const noexcept {
    return Ptr == Instr.Ptr;
  }
  bool operator!=(const Instruction &Instr) const noexcept {
    return Ptr != Instr.Ptr;
  }
  bool operator<(const Instruction &Instr) const noexcept {
    return Ptr < Instr.Ptr;
  }
  bool operator>(const Instruction &Instr) const noexcept {
    return Ptr > Instr.Ptr;
  }
  bool operator<=(const Instruction &Instr) const noexcept {
    return Ptr <= Instr.Ptr;
  }
  explicit operator bool() const noexcept { return Ptr != nullptr; }
  /// @}

  /// Getter for the instruction at the byte offset from this one.
  Instruction getSeekTarget(ptrdiff_t Offset) const noexcept {
    return Instruction(Ptr + Offset);
  }

  /// Getter for the byte offset from this instruction to the target.
  ptrdiff_t getSeekOffset(const Instruction &Target) const noexcept {
    return Target.Ptr - Ptr;
  }

  /// Getter for OpCode.
  OpCode getOpCode() const noexcept {
    return static_cast<OpCode>(getHeader()->Code);
  }

  /// Getter for Offset.
  uint32_t getOffset() const noexcept { return getHeader()->Offset; }

  /// Getter for block type.
  const BlockType &getBlockType() const noexcept {
    return getImm<BlocksImm>()->ResType;
  }

  /// Getter and setter for the byte distance to the End instruction.
  uint32_t getJumpEnd() const noexcept { return getImm<ElseImm>()->JumpEnd; }
  void setJumpEnd(const uint32_t Cnt) noexcept {
    getImm<ElseImm>()->JumpEnd = Cnt;
  }

  /// Getter and setter for the byte distance to the Else instruction.
  uint32_t getJumpElse() const noexcept {
    return getImm<BlocksImm>()->JumpElse;
  }
  void setJumpElse(const uint32_t Cnt) noexcept {
    getImm<BlocksImm>()->JumpElse = Cnt;
  }

  /// Getter for value type.
  const ValType &getValType() const noexcept { return *getImm<ValType>(); }

  /// Getter for label list. The default label is the last entry.
  Span<const JumpDescriptor> getLabelList() const noexcept {
    return getList<JumpDescriptor>();
  }
  Span<JumpDescriptor> getLabelList() noexcept {
    return getList<JumpDescriptor>();
  }

  /// Getter and setter for expression end for End instruction.
  bool isExprLast() const noexcept { return getImm<EndImm>()->IsExprLast; }
  void setExprLast(bool Last = true) noexcept {
    getImm<EndImm>()->IsExprLast = Last;
  }

  /// Getter and setter for the try block end for End instruction.
  bool isTryBlockLast() const noexcept {
    return getImm<EndImm>()->IsTryBlockLast;
  }
  void setTryBlockLast(bool Last = true) noexcept {
    getImm<EndImm>()->IsTryBlockLast = Last;
  }

  /// Getter for Jump for Br* instructions.
  const JumpDescriptor &getJump() const noexcept {
    return *getImm<JumpDescriptor>();
  }
  JumpDescriptor &getJump() noexcept { return *getImm<JumpDescriptor>(); }

  /// Getter for the selected value type list.
  Span<const ValType> getValTypeList() const noexcept {
    return getList<ValType>();
  }
  Span<ValType> getValTypeList() noexcept { return getList<ValType>(); }

  /// Getter for target index.
  uint32_t getTargetIndex() const noexcept {
    return getImm<IndexImm>()->TargetIdx;
  }

  /// Getter for source index.
  uint32_t getSourceIndex() const noexcept {
    return getImm<IndicesImm>()->SourceIdx;
  }

  /// Getter and setter for stack offset.
  uint32_t getStackOffset() const noexcept {
    return getImm<IndicesImm>()->SourceIdx;
  }
  uint32_t &getStackOffset() noexcept {
    return getImm<IndicesImm>()->SourceIdx;
  }

  /// Getter for memory alignment.
  uint32_t getMemoryAlign() const noexcept {
    return getImm<MemoryImm>()->MemAlign;
  }

  /// Getter for memory offset.
  uint64_t getMemoryOffset() const noexcept {
    uint64_t MemOffset;
    std::memcpy(&MemOffset, getImm<MemoryImm>()->MemOffset, sizeof(MemOffset));
    return MemOffset;
  }

  /// Getter for memory lane.
  uint8_t getMemoryLane() const noexcept {
    return static_cast<uint8_t>(getImm<MemoryLaneImm>()->MemLane);
  }

  /// Getter for lane.
  uint8_t getLane() const noexcept {
    return static_cast<uint8_t>(getImm<LaneImm>()->MemLane);
  }

  /// Getter for the constant value.
  ValVariant getNum() const noexcept {
    ValVariant Num = static_cast<uint128_t>(0U);
    std::memcpy(static_cast<void *>(&Num), getImm<uint8_t>(), sizeof(uint64_t));
    return Num;
  }

  /// Getter for the 128-bit constant value.
  ValVariant getNum128() const noexcept {
    ValVariant Num = static_cast<uint128_t>(0U);
    std::memcpy(static_cast<void *>(&Num), getImm<uint8_t>(),
                sizeof(uint128_t));
    return Num;
  }

  /// Getter for BrCast info for Br_cast instructions.
  const BrCastDescriptor &getBrCast() const noexcept {
    return *getImm<BrCastDescriptor>();
  }
  BrCastDescriptor &getBrCast() noexcept { return *getImm<BrCastDescriptor>(); }

  /// Getter for try block info for try_table instruction.
  const TryDescriptor &getTryCatch() const noexcept {
    return *getImm<TryDescriptor>();
  }
  TryDescriptor &getTryCatch() noexcept { return *getImm<TryDescriptor>(); }

  /// Getter for the catch clause list of try_table instruction.
  Span<const CatchDescriptor> getCatchList() const noexcept {
    const auto *Desc = getImm<TryDescriptor>();
    return Span<const CatchDescriptor>(
        reinterpret_cast<const CatchDescriptor *>(Desc + 1), Desc->CatchNum);
  }
  Span<CatchDescriptor> getCatchList() noexcept {
    const auto List = std::as_const(*this).getCatchList();
    return Span<CatchDescriptor>(const_cast<CatchDescriptor *>(List.data()),
                                 List.size());
  }

private:
  friend class InstrBuf;

  /// Constructor from the record address.
  explicit Instruction(const uint8_t *P) noexcept : Ptr(P) {}

  /// \name Layouts of the record header and the immediates.
  /// @{
  struct alignas(ValType) Header {
    uint16_t Code;
    uint16_t Size;
    uint32_t Offset;
  };
  // Blocks. The JumpEnd comes first to share its getter with the Else.
  struct ElseImm {
    uint32_t JumpEnd;
  };
  struct BlocksImm {
    ElseImm Else;
    uint32_t JumpElse;
    BlockType ResType;
  };
  // Size of the list following it.
  struct alignas(Header) ListImm {
    uint32_t Size;
  };
  // End flags.
  struct alignas(Header) EndImm {
    bool IsExprLast : 1;
    bool IsTryBlockLast : 1;
  };
  // Indices. The SourceIdx is also the stack offset of the locals.
  struct IndexImm {
    uint32_t TargetIdx;
  };
  struct IndicesImm {
    IndexImm Index;
    uint32_t SourceIdx;
  };
  // Memories and lanes. The target index is the memory index.
  struct MemoryImm {
    IndexImm Index;
    uint32_t MemAlign;
    uint8_t MemOffset[sizeof(uint64_t)];
  };
  struct MemoryLaneImm {
    MemoryImm Memory;
    uint32_t MemLane;
  };
  struct LaneImm {
    uint32_t MemLane;
  };
  /// @}

  /// Size field of the records sized by their list.
  static inline constexpr const uint16_t OversizeMark = UINT16_MAX;

  /// Getter for the header and the immediate of the record.
  const Header *getHeader() const noexcept {
    return reinterpret_cast<const Header *>(Ptr);
  }
  Header *getHeader() noexcept {
    return const_cast<Header *>(std::as_const(*this).getHeader());
  }
  template <typename T> const T *getImm() const noexcept {
    static_assert(std::is_trivially_copyable_v<T> &&
                  alignof(T) <= alignof(Header));
    return reinterpret_cast<const T *>(Ptr + sizeof(Header));
  }
  template <typename T> T *getImm() noexcept {
    return const_cast<T *>(std::as_const(*this).getImm<T>());
  }

  /// Getter for the immediate list.
  template <typename T> Span<const T> getList() const noexcept {
    static_assert(std::is_trivially_copyable_v<T> &&
                  alignof(T) <= alignof(ListImm));
    const auto *List = getImm<ListImm>();
    return Span<const T>(reinterpret_cast<const T *>(List + 1), List->Size);
  }
  template <typename T> Span<T> getList() noexcept {
    const auto List = std::as_const(*this).getList<T>();
    return Span<T>(const_cast<T *>(List.data()), List.size());
  }

  /// Getter for the record size in bytes.
  uint32_t getSize() const noexcept {
    const uint32_t Size = getHeader()->Size;
    if (likely(Size != OversizeMark)) {
      return Size;
    }
    return getListRecordSize();
  }

  /// Getter for the size of a record sized by its list.
  uint32_t getListRecordSize() const noexcept {
    switch (getOpCode()) {
    case OpCode::Br_table:
      return static_cast<uint32_t>(sizeof(Header) + sizeof(ListImm)) +
             static_cast<uint32_t>(sizeof(JumpDescriptor)) *
                 getImm<ListImm>()->Size;
    case OpCode::Select_t:
      return static_cast<uint32_t>(sizeof(Header) + sizeof(ListImm)) +
             static_cast<uint32_t>(sizeof(ValType)) * getImm<ListImm>()->Size;
    case OpCode::Try_table:
      return static_cast<uint32_t>(sizeof(Header) + sizeof(TryDescriptor)) +
             static_cast<uint32_t>(sizeof(CatchDescriptor)) *
                 getImm<TryDescriptor>()->CatchNum;
    default:
      assumingUnreachable();
    }
  }

  /// \name Data of Instruction.
  /// @{
  const uint8_t *Ptr = nullptr;
  /// @}
};

/// Instruction buffer class. An append returns the record position, or
/// InvalidPos over the size limit.
class InstrBuf {
public:
  /// Size limit in bytes and the position of a failed append.
  static inline constexpr const uint32_t MaxSize = INT32_MAX;
  static inline constexpr const uint32_t InvalidPos = UINT32_MAX;

  InstrBuf() noexcept = default;

  /// Copy constructor.
  explicit InstrBuf(const InstrBuf &Buf) = default;

  /// Move constructor.
  InstrBuf(InstrBuf &&Buf) noexcept = default;

  /// Copy assignment.
  InstrBuf &operator=(const InstrBuf &Buf) = default;

  /// Move assignment.
  InstrBuf &operator=(InstrBuf &&Buf) noexcept = default;

  /// Getter for the begin and the end of the records.
  Instruction begin() const noexcept { return Instruction(Data.data()); }
  Instruction end() const noexcept {
    return Instruction(Data.data() + Data.size());
  }

  /// Check whether the buffer is empty.
  bool empty() const noexcept { return Data.empty(); }

  /// Getter for the first instruction.
  Instruction front() const noexcept {
    assuming(!empty());
    return begin();
  }

  /// Getter for the last instruction, the End of the expression.
  Instruction back() const noexcept {
    assuming(!empty());
    return Instruction(Data.data() + Data.size() - EndSize);
  }

  /// Getter for the instruction record at the byte position.
  Instruction getInstr(uint32_t Pos) noexcept {
    return Instruction(Data.data() + Pos);
  }

  /// Remove all instructions.
  void clear() noexcept { Data.clear(); }

  /// Append an instruction without immediates in the binary format.
  uint32_t append(OpCode Code, uint32_t Offset = 0) {
    switch (Code) {
    case OpCode::End:
      return appendHeader(Code, Offset, sizeof(Instruction::EndImm));
    case OpCode::Else:
      return appendHeader(Code, Offset, sizeof(Instruction::ElseImm));
    default:
      return appendHeader(Code, Offset, 0);
    }
  }

  /// Append a block instruction.
  uint32_t appendBlock(OpCode Code, const BlockType &Type,
                       uint32_t Offset = 0) {
    return appendImm(Code, Offset, Instruction::BlocksImm{{0}, 0, Type});
  }

  /// Append an instruction with a value type immediate.
  uint32_t appendValType(OpCode Code, const ValType &Type,
                         uint32_t Offset = 0) {
    return appendImm(Code, Offset, Type);
  }

  /// Append a br_table instruction. The default label is the last entry.
  uint32_t appendBrTable(Span<const uint32_t> Labels, uint32_t Offset = 0) {
    const uint32_t Pos = appendHeader(
        OpCode::Br_table, Offset,
        sizeof(Instruction::ListImm) +
            static_cast<uint64_t>(sizeof(Instruction::JumpDescriptor)) *
                Labels.size());
    if (likely(Pos != InvalidPos)) {
      auto Instr = getInstr(Pos);
      Instr.getImm<Instruction::ListImm>()->Size =
          static_cast<uint32_t>(Labels.size());
      auto List = Instr.getLabelList();
      for (size_t I = 0; I < Labels.size(); ++I) {
        List[I].TargetIndex = Labels[I];
      }
    }
    return Pos;
  }

  /// Append a branch instruction.
  uint32_t appendJump(OpCode Code, uint32_t LabelIdx, uint32_t Offset = 0) {
    return appendImm(Code, Offset,
                     Instruction::JumpDescriptor{LabelIdx, 0, 0, 0});
  }

  /// Append a select instruction with the value type list.
  uint32_t appendSelectT(Span<const ValType> Types, uint32_t Offset = 0) {
    const uint32_t Pos =
        appendHeader(OpCode::Select_t, Offset,
                     sizeof(Instruction::ListImm) +
                         static_cast<uint64_t>(sizeof(ValType)) * Types.size());
    if (likely(Pos != InvalidPos)) {
      auto Instr = getInstr(Pos);
      Instr.getImm<Instruction::ListImm>()->Size =
          static_cast<uint32_t>(Types.size());
      std::copy(Types.begin(), Types.end(), Instr.getValTypeList().begin());
    }
    return Pos;
  }

  /// Append an instruction with an index immediate.
  uint32_t appendIndex(OpCode Code, uint32_t Target, uint32_t Offset = 0) {
    return appendImm(Code, Offset, Instruction::IndexImm{Target});
  }

  /// Append an instruction with two index immediates.
  uint32_t appendIndices(OpCode Code, uint32_t Target, uint32_t Source,
                         uint32_t Offset = 0) {
    return appendImm(Code, Offset, Instruction::IndicesImm{{Target}, Source});
  }

  /// Append a memory instruction.
  uint32_t appendMemory(OpCode Code, uint32_t MemIdx, uint32_t Align,
                        uint64_t MemOffset, uint32_t Offset = 0) {
    Instruction::MemoryImm Imm{{MemIdx}, Align, {}};
    std::memcpy(Imm.MemOffset, &MemOffset, sizeof(MemOffset));
    return appendImm(Code, Offset, Imm);
  }

  /// Append a memory instruction with a lane index.
  uint32_t appendMemoryLane(OpCode Code, uint32_t MemIdx, uint32_t Align,
                            uint64_t MemOffset, uint8_t Lane,
                            uint32_t Offset = 0) {
    Instruction::MemoryLaneImm Imm{{{MemIdx}, Align, {}}, Lane};
    std::memcpy(Imm.Memory.MemOffset, &MemOffset, sizeof(MemOffset));
    return appendImm(Code, Offset, Imm);
  }

  /// Append an instruction with a lane index immediate.
  uint32_t appendLane(OpCode Code, uint8_t Lane, uint32_t Offset = 0) {
    return appendImm(Code, Offset, Instruction::LaneImm{Lane});
  }

  /// Append a constant instruction.
  uint32_t appendNum(OpCode Code, const ValVariant &Val, uint32_t Offset = 0) {
    size_t ValSize = sizeof(uint128_t), ImmSize = sizeof(uint64_t);
    switch (Code) {
    case OpCode::I32__const:
    case OpCode::F32__const:
      ValSize = sizeof(uint32_t);
      break;
    case OpCode::I64__const:
    case OpCode::F64__const:
      ValSize = sizeof(uint64_t);
      break;
    default:
      ImmSize = sizeof(uint128_t);
      break;
    }
    const uint32_t Pos = appendHeader(Code, Offset, ImmSize);
    if (likely(Pos != InvalidPos)) {
      std::memcpy(getInstr(Pos).getImm<uint8_t>(),
                  static_cast<const void *>(&Val), ValSize);
    }
    return Pos;
  }

  /// Append a br_on_cast instruction.
  uint32_t appendBrCast(OpCode Code, uint32_t LabelIdx, const ValType &RType1,
                        const ValType &RType2, uint32_t Offset = 0) {
    return appendImm(
        Code, Offset,
        Instruction::BrCastDescriptor{{LabelIdx, 0, 0, 0}, RType1, RType2});
  }

  /// Append a try_table instruction with the catch clauses.
  uint32_t appendTryTable(const BlockType &Type,
                          Span<const Instruction::CatchDescriptor> Catch,
                          uint32_t Offset = 0) {
    const uint32_t Pos = appendHeader(
        OpCode::Try_table, Offset,
        sizeof(Instruction::TryDescriptor) +
            static_cast<uint64_t>(sizeof(Instruction::CatchDescriptor)) *
                Catch.size());
    if (likely(Pos != InvalidPos)) {
      auto Instr = getInstr(Pos);
      auto &Desc = Instr.getTryCatch();
      Desc.ResType = Type;
      Desc.CatchNum = static_cast<uint32_t>(Catch.size());
      std::copy(Catch.begin(), Catch.end(), Instr.getCatchList().begin());
    }
    return Pos;
  }

  /// Append the records of another buffer.
  uint32_t appendInstrs(const InstrBuf &Buf) {
    if (unlikely(Buf.Data.size() > MaxSize - Data.size())) {
      return InvalidPos;
    }
    const uint32_t Pos = static_cast<uint32_t>(Data.size());
    Data.insert(Data.end(), Buf.Data.begin(), Buf.Data.end());
    return Pos;
  }

  /// Close the block at BlockPos with the End at the back. Write the jump
  /// distances of the block and of its else, and the flags of the End.
  void closeBlock(uint32_t BlockPos) noexcept {
    auto End = back();
    const uint32_t EndPos = static_cast<uint32_t>(Data.size()) - EndSize;
    auto Block = getInstr(BlockPos);
    if (Block.getOpCode() == OpCode::Try_table) {
      End.setTryBlockLast(true);
      Block.getTryCatch().JumpEnd = EndPos - BlockPos;
      return;
    }
    Block.setJumpEnd(EndPos - BlockPos);
    if (Block.getOpCode() == OpCode::If) {
      if (Block.getJumpElse() == 0) {
        // An if block without an else branch jumps to its end.
        Block.setJumpElse(EndPos - BlockPos);
      } else {
        const uint32_t ElsePos = BlockPos + Block.getJumpElse();
        getInstr(ElsePos).setJumpEnd(EndPos - ElsePos);
      }
    }
  }

private:
  /// Size of an End record in bytes.
  static inline constexpr const uint32_t EndSize = static_cast<uint32_t>(
      sizeof(Instruction::Header) + sizeof(Instruction::EndImm));

  /// Append a zeroed record with the header, padded to the alignment.
  uint32_t appendHeader(OpCode Code, uint32_t Offset, uint64_t ImmSize) {
    const uint64_t Align = alignof(Instruction::Header);
    const uint64_t Size =
        (sizeof(Instruction::Header) + ImmSize + Align - 1) / Align * Align;
    if (unlikely(Size > MaxSize - Data.size())) {
      return InvalidPos;
    }
    const uint32_t Pos = static_cast<uint32_t>(Data.size());
    Data.resize(Data.size() + static_cast<size_t>(Size));
    *getInstr(Pos).getHeader() = {static_cast<uint16_t>(Code),
                                  Size < Instruction::OversizeMark
                                      ? static_cast<uint16_t>(Size)
                                      : Instruction::OversizeMark,
                                  Offset};
    return Pos;
  }

  /// Append a record with the immediate.
  template <typename T>
  uint32_t appendImm(OpCode Code, uint32_t Offset, const T &Imm) {
    const uint32_t Pos = appendHeader(Code, Offset, sizeof(T));
    if (likely(Pos != InvalidPos)) {
      *getInstr(Pos).getImm<T>() = Imm;
    }
    return Pos;
  }

  /// \name Data of InstrBuf.
  /// @{
  std::vector<uint8_t> Data;
  /// @}
};

/// Give the natural alignment, as a power of two, of a memory instruction, or
/// std::nullopt. The text format converter and the printer share this list.
inline std::optional<uint32_t> memOpNaturalAlign(OpCode Code) noexcept {
  switch (Code) {
  case OpCode::I32__load8_s:
  case OpCode::I32__load8_u:
  case OpCode::I64__load8_s:
  case OpCode::I64__load8_u:
  case OpCode::I32__store8:
  case OpCode::I64__store8:
  case OpCode::I32__atomic__load8_u:
  case OpCode::I64__atomic__load8_u:
  case OpCode::I32__atomic__store8:
  case OpCode::I64__atomic__store8:
  case OpCode::I32__atomic__rmw8__add_u:
  case OpCode::I64__atomic__rmw8__add_u:
  case OpCode::I32__atomic__rmw8__sub_u:
  case OpCode::I64__atomic__rmw8__sub_u:
  case OpCode::I32__atomic__rmw8__and_u:
  case OpCode::I64__atomic__rmw8__and_u:
  case OpCode::I32__atomic__rmw8__or_u:
  case OpCode::I64__atomic__rmw8__or_u:
  case OpCode::I32__atomic__rmw8__xor_u:
  case OpCode::I64__atomic__rmw8__xor_u:
  case OpCode::I32__atomic__rmw8__xchg_u:
  case OpCode::I64__atomic__rmw8__xchg_u:
  case OpCode::I32__atomic__rmw8__cmpxchg_u:
  case OpCode::I64__atomic__rmw8__cmpxchg_u:
  case OpCode::V128__load8_splat:
  case OpCode::V128__load8_lane:
  case OpCode::V128__store8_lane:
    return 0;

  case OpCode::I32__load16_s:
  case OpCode::I32__load16_u:
  case OpCode::I64__load16_s:
  case OpCode::I64__load16_u:
  case OpCode::I32__store16:
  case OpCode::I64__store16:
  case OpCode::I32__atomic__load16_u:
  case OpCode::I64__atomic__load16_u:
  case OpCode::I32__atomic__store16:
  case OpCode::I64__atomic__store16:
  case OpCode::I32__atomic__rmw16__add_u:
  case OpCode::I64__atomic__rmw16__add_u:
  case OpCode::I32__atomic__rmw16__sub_u:
  case OpCode::I64__atomic__rmw16__sub_u:
  case OpCode::I32__atomic__rmw16__and_u:
  case OpCode::I64__atomic__rmw16__and_u:
  case OpCode::I32__atomic__rmw16__or_u:
  case OpCode::I64__atomic__rmw16__or_u:
  case OpCode::I32__atomic__rmw16__xor_u:
  case OpCode::I64__atomic__rmw16__xor_u:
  case OpCode::I32__atomic__rmw16__xchg_u:
  case OpCode::I64__atomic__rmw16__xchg_u:
  case OpCode::I32__atomic__rmw16__cmpxchg_u:
  case OpCode::I64__atomic__rmw16__cmpxchg_u:
  case OpCode::V128__load16_splat:
  case OpCode::V128__load16_lane:
  case OpCode::V128__store16_lane:
    return 1;

  case OpCode::I32__load:
  case OpCode::I32__store:
  case OpCode::F32__load:
  case OpCode::F32__store:
  case OpCode::I32__atomic__load:
  case OpCode::I32__atomic__store:
  case OpCode::I32__atomic__rmw__add:
  case OpCode::I32__atomic__rmw__sub:
  case OpCode::I32__atomic__rmw__and:
  case OpCode::I32__atomic__rmw__or:
  case OpCode::I32__atomic__rmw__xor:
  case OpCode::I32__atomic__rmw__xchg:
  case OpCode::I32__atomic__rmw__cmpxchg:
  case OpCode::V128__load32_splat:
  case OpCode::V128__load32_zero:
  case OpCode::Memory__atomic__notify:
  case OpCode::Memory__atomic__wait32:
  case OpCode::I64__load32_s:
  case OpCode::I64__load32_u:
  case OpCode::I64__store32:
  case OpCode::I64__atomic__load32_u:
  case OpCode::I64__atomic__store32:
  case OpCode::I64__atomic__rmw32__add_u:
  case OpCode::I64__atomic__rmw32__sub_u:
  case OpCode::I64__atomic__rmw32__and_u:
  case OpCode::I64__atomic__rmw32__or_u:
  case OpCode::I64__atomic__rmw32__xor_u:
  case OpCode::I64__atomic__rmw32__xchg_u:
  case OpCode::I64__atomic__rmw32__cmpxchg_u:
  case OpCode::V128__load32_lane:
  case OpCode::V128__store32_lane:
    return 2;

  case OpCode::I64__load:
  case OpCode::I64__store:
  case OpCode::F64__load:
  case OpCode::F64__store:
  case OpCode::I64__atomic__load:
  case OpCode::I64__atomic__store:
  case OpCode::I64__atomic__rmw__add:
  case OpCode::I64__atomic__rmw__sub:
  case OpCode::I64__atomic__rmw__and:
  case OpCode::I64__atomic__rmw__or:
  case OpCode::I64__atomic__rmw__xor:
  case OpCode::I64__atomic__rmw__xchg:
  case OpCode::I64__atomic__rmw__cmpxchg:
  case OpCode::V128__load64_splat:
  case OpCode::V128__load64_zero:
  case OpCode::Memory__atomic__wait64:
  case OpCode::V128__load8x8_s:
  case OpCode::V128__load8x8_u:
  case OpCode::V128__load16x4_s:
  case OpCode::V128__load16x4_u:
  case OpCode::V128__load32x2_s:
  case OpCode::V128__load32x2_u:
  case OpCode::V128__load64_lane:
  case OpCode::V128__store64_lane:
    return 3;

  case OpCode::V128__load:
  case OpCode::V128__store:
    return 4;

  default:
    return std::nullopt;
  }
}

} // namespace AST
} // namespace WasmEdge
