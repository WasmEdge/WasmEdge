// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "linker/relocation.h"

#include <llvm/BinaryFormat/ELF.h>
#include <llvm/Support/MathExtras.h>

namespace WasmEdge {
namespace LLVM {
namespace Linker {
namespace Internal {

LinkExpect<RelocationResult> applyARM(const LinkGraph &Graph) {
  constexpr uint8_t InstructionWidth = 4;
  constexpr unsigned HalfwordBits = 16;
  constexpr uint64_t InstructionAlignmentMask = InstructionWidth - 1;
  constexpr uint64_t ThumbAlignmentMask = 1;
  RelocationWriter Writer(Graph);
  for (const auto &Rel : Graph.getRelocations()) {
    if (Rel.Format != ObjectFormat::ELF) {
      return makeRelocationError(Graph, Rel, "unsupported object format",
                                 DiagnosticKind::Unsupported);
    }
    if (Rel.Type == llvm::ELF::R_ARM_NONE) {
      continue;
    }
    auto &Bytes = Writer.getContent(Rel.Section);
    auto Word =
        readUnsigned(Bytes, Rel.Offset, InstructionWidth, Endianness::Little);
    const bool ThumbCall = Rel.Type == llvm::ELF::R_ARM_THM_CALL;
    const bool ThumbJump = Rel.Type == llvm::ELF::R_ARM_THM_JUMP24;
    const bool ThumbBranch = ThumbCall || ThumbJump;
    const bool DataRelocation = Rel.Type == llvm::ELF::R_ARM_ABS32 ||
                                Rel.Type == llvm::ELF::R_ARM_REL32;
    const uint64_t AlignmentMask = DataRelocation ? UINT64_C(0)
                                   : ThumbBranch  ? ThumbAlignmentMask
                                                  : InstructionAlignmentMask;
    if (!Word || (Rel.Offset & AlignmentMask) != 0) {
      return makeRelocationError(Graph, Rel, "invalid relocation field");
    }
    const auto &Symbol = Graph.getSymbols()[Rel.Symbol];
    EXPECTED_TRY(const uint64_t S, getSymbolAddress(Graph, Rel));
    EXPECTED_TRY(const uint64_t P, placeAddress(Graph, Rel));
    const uint64_t T = Symbol.Thumb ? UINT64_C(1) : UINT64_C(0);
    int64_t Addend = Rel.Addend;
    if (Rel.AddendIsImplicit && DataRelocation) {
      auto Value = readSigned(Bytes, Rel.Offset, WordPatch, Endianness::Little);
      if (!Value) {
        return makeRelocationError(Graph, Rel, "cannot decode implicit addend");
      }
      Addend = *Value;
    }
    if (Rel.Type == llvm::ELF::R_ARM_ABS32) {
      uint64_t Value = 0;
      if (!checkedAddSigned(S, Addend, Value)) {
        return makeRelocationError(Graph, Rel, "absolute relocation overflows");
      }
      EXPECTED_TRY(Writer.writeAbsolute(Rel, WordPatch, Endianness::Little,
                                        Value | T, Addend));
    } else if (Rel.Type == llvm::ELF::R_ARM_REL32) {
      uint64_t Target = 0;
      int64_t Value = 0;
      if (!checkedAddSigned(S, Addend, Target)) {
        return makeRelocationError(Graph, Rel, "relative relocation overflows");
      }
      Target |= T;
      if (!getSignedDelta(Target, P, Value) || !llvm::isInt<32>(Value) ||
          !writeSigned(Bytes, Rel.Offset, WordPatch, Endianness::Little,
                       Value)) {
        return makeRelocationError(Graph, Rel, "relative relocation overflows");
      }
    } else if (ThumbBranch) {
      constexpr unsigned BranchDisplacementBits = 25;
      constexpr unsigned BranchImmediateShift = 1;
      constexpr uint16_t FirstOpcodeMask = UINT16_C(0xF800);
      constexpr uint16_t FirstOpcode = UINT16_C(0xF000);
      constexpr uint16_t SecondBranchOpcodeMask = UINT16_C(0xD000);
      constexpr uint16_t SecondCallOpcode = UINT16_C(0xD000);
      constexpr uint16_t SecondJumpOpcode = UINT16_C(0x9000);
      constexpr uint16_t SecondExchangeOpcodeMask = UINT16_C(0xD001);
      constexpr uint16_t SecondExchangeOpcode = UINT16_C(0xC000);
      constexpr uint16_t SignMask = UINT16_C(0x0400);
      constexpr uint16_t Imm10Mask = UINT16_C(0x03FF);
      constexpr uint16_t J1Mask = UINT16_C(0x2000);
      constexpr uint16_t J2Mask = UINT16_C(0x0800);
      constexpr uint16_t Imm11Mask = UINT16_C(0x07FF);
      constexpr uint16_t ExchangeImm10LMask = UINT16_C(0x07FE);
      constexpr uint64_t ExchangeAlignmentMask = 3;
      constexpr unsigned SignShift = 24;
      constexpr unsigned I1Shift = 23;
      constexpr unsigned I2Shift = 22;
      constexpr unsigned Imm10Shift = 12;
      constexpr unsigned J1Shift = 13;
      constexpr unsigned J2Shift = 11;
      const uint16_t First = static_cast<uint16_t>(*Word);
      const uint16_t Second = static_cast<uint16_t>(*Word >> HalfwordBits);
      const bool BL = (Second & SecondBranchOpcodeMask) == SecondCallOpcode;
      const bool BLX =
          (Second & SecondExchangeOpcodeMask) == SecondExchangeOpcode;
      const bool BW = (Second & SecondBranchOpcodeMask) == SecondJumpOpcode;
      if ((First & FirstOpcodeMask) != FirstOpcode ||
          (ThumbCall ? !BL && !BLX : !BW)) {
        return makeRelocationError(Graph, Rel,
                                   "invalid Thumb branch instruction");
      }
      if (Rel.AddendIsImplicit) {
        const uint32_t SBit = (First & SignMask) != 0;
        const uint32_t J1 = (Second & J1Mask) != 0;
        const uint32_t J2 = (Second & J2Mask) != 0;
        const uint32_t I1 = !(J1 ^ SBit);
        const uint32_t I2 = !(J2 ^ SBit);
        const uint32_t Encoded =
            (SBit << SignShift) | (I1 << I1Shift) | (I2 << I2Shift) |
            (static_cast<uint32_t>(First & Imm10Mask) << Imm10Shift) |
            (static_cast<uint32_t>(Second & Imm11Mask) << BranchImmediateShift);
        Addend = llvm::SignExtend64<BranchDisplacementBits>(Encoded);
      }
      const bool CrossState =
          Symbol.Function ? !Symbol.Thumb : ThumbCall && BLX;
      if (ThumbJump && CrossState) {
        return makeRelocationError(Graph, Rel, "unsupported Thumb-to-ARM jump",
                                   DiagnosticKind::Unsupported);
      }
      const uint64_t BranchP = CrossState ? (P & ~ExchangeAlignmentMask) : P;
      int64_t Value = 0;
      if (!getSignedDelta(S, BranchP, Value) ||
          !checkedAddSigned(Value, Addend, Value)) {
        return makeRelocationError(Graph, Rel,
                                   "Thumb branch displacement overflows");
      }
      const uint64_t ValueAlignmentMask =
          CrossState ? ExchangeAlignmentMask : ThumbAlignmentMask;
      if ((static_cast<uint64_t>(Value) & ValueAlignmentMask) != 0 ||
          !llvm::isInt<BranchDisplacementBits>(Value)) {
        return makeRelocationError(Graph, Rel,
                                   "Thumb branch displacement overflows");
      }
      const uint32_t Encoded = static_cast<uint32_t>(Value);
      const uint32_t SBit = (Encoded >> SignShift) & 1;
      const uint32_t I1 = (Encoded >> I1Shift) & 1;
      const uint32_t I2 = (Encoded >> I2Shift) & 1;
      const uint32_t J1 = !(I1 ^ SBit);
      const uint32_t J2 = !(I2 ^ SBit);
      const uint16_t EncodedFirst = static_cast<uint16_t>(
          (First & FirstOpcodeMask) | (SBit ? SignMask : 0) |
          ((Encoded >> Imm10Shift) & Imm10Mask));
      const uint16_t EncodedSecond =
          CrossState
              ? static_cast<uint16_t>(
                    SecondExchangeOpcode | (J1 << J1Shift) | (J2 << J2Shift) |
                    ((Encoded >> BranchImmediateShift) & ExchangeImm10LMask))
              : static_cast<uint16_t>(
                    (ThumbCall ? SecondCallOpcode : SecondJumpOpcode) |
                    (J1 << J1Shift) | (J2 << J2Shift) |
                    ((Encoded >> BranchImmediateShift) & Imm11Mask));
      if (!writeUnsigned(
              Bytes, Rel.Offset, InstructionWidth, Endianness::Little,
              static_cast<uint32_t>(EncodedFirst) |
                  (static_cast<uint32_t>(EncodedSecond) << HalfwordBits))) {
        return makeRelocationError(Graph, Rel, "cannot encode Thumb branch");
      }
    } else if (Rel.Type == llvm::ELF::R_ARM_CALL ||
               Rel.Type == llvm::ELF::R_ARM_JUMP24) {
      constexpr unsigned BranchImmediateBits = 24;
      constexpr unsigned BranchDisplacementBits = 26;
      constexpr unsigned BranchImmediateShift = 2;
      constexpr uint32_t BranchOpcodeMask = UINT32_C(0x0E000000);
      constexpr uint32_t BranchOpcode = UINT32_C(0x0A000000);
      constexpr uint32_t BranchImmediateMask = UINT32_C(0x00FFFFFF);
      constexpr uint32_t BranchConditionMask = UINT32_C(0xF0000000);
      constexpr uint32_t ConditionAlways = UINT32_C(0xE0000000);
      constexpr uint32_t CallOpcode = UINT32_C(0x0B000000);
      constexpr uint32_t JumpOpcode = UINT32_C(0x0A000000);
      constexpr uint32_t ExchangeOpcodeMask = UINT32_C(0xFE000000);
      constexpr uint32_t ExchangeOpcode = UINT32_C(0xFA000000);
      constexpr uint32_t BranchLinkBit = UINT32_C(0x01000000);
      constexpr uint32_t HalfwordOffsetBit = 2;
      constexpr unsigned HalfwordOffsetToHBitShift = 23;
      const uint32_t Original = static_cast<uint32_t>(*Word);
      if ((Original & BranchOpcodeMask) != BranchOpcode) {
        return makeRelocationError(Graph, Rel,
                                   "invalid ARM branch instruction");
      }
      const bool InputExchange =
          (Original & ExchangeOpcodeMask) == ExchangeOpcode;
      if (Rel.AddendIsImplicit) {
        Addend = llvm::SignExtend64<BranchImmediateBits>(Original &
                                                         BranchImmediateMask) *
                 InstructionWidth;
      }
      if (Symbol.Function && Symbol.Thumb &&
          Rel.Type == llvm::ELF::R_ARM_JUMP24) {
        return makeRelocationError(Graph, Rel, "unsupported ARM-to-Thumb jump",
                                   DiagnosticKind::Unsupported);
      }
      int64_t Value = 0;
      if (!getSignedDelta(S, P, Value) ||
          !checkedAddSigned(Value, Addend, Value)) {
        return makeRelocationError(Graph, Rel,
                                   "ARM branch displacement overflows");
      }
      const bool CrossState = Symbol.Function ? Symbol.Thumb : InputExchange;
      const uint64_t ValueAlignmentMask =
          CrossState ? ThumbAlignmentMask : InstructionAlignmentMask;
      if ((static_cast<uint64_t>(Value) & ValueAlignmentMask) != 0 ||
          !llvm::isInt<BranchDisplacementBits>(Value)) {
        return makeRelocationError(Graph, Rel,
                                   "ARM branch displacement overflows");
      }
      const uint32_t Encoded = static_cast<uint32_t>(floorDivide(
                                   Value, INT64_C(1) << BranchImmediateShift)) &
                               BranchImmediateMask;
      const uint32_t Condition =
          InputExchange ? ConditionAlways : Original & BranchConditionMask;
      const bool Link = Rel.Type == llvm::ELF::R_ARM_CALL || InputExchange ||
                        (Original & BranchLinkBit) != 0;
      const uint32_t Instruction =
          CrossState ? ExchangeOpcode |
                           ((static_cast<uint32_t>(Value) & HalfwordOffsetBit)
                            << HalfwordOffsetToHBitShift) |
                           Encoded
                     : Condition | (Link ? CallOpcode : JumpOpcode) | Encoded;
      if (!writeUnsigned(Bytes, Rel.Offset, InstructionWidth,
                         Endianness::Little, Instruction)) {
        return makeRelocationError(Graph, Rel, "cannot encode ARM branch");
      }
    } else if (Rel.Type == llvm::ELF::R_ARM_PREL31) {
      constexpr unsigned Prel31Bits = 31;
      constexpr uint32_t Prel31ValueMask = UINT32_C(0x7FFFFFFF);
      constexpr uint32_t Prel31InstructionBit = UINT32_C(0x80000000);
      int64_t Prel31Addend = Rel.Addend;
      if (Rel.AddendIsImplicit) {
        Prel31Addend = llvm::SignExtend64<Prel31Bits>(
            static_cast<uint32_t>(*Word) & Prel31ValueMask);
      }
      uint64_t Target = 0;
      int64_t Value = 0;
      if (!checkedAddSigned(S, Prel31Addend, Target) ||
          !getSignedDelta(Target | T, P, Value)) {
        return makeRelocationError(Graph, Rel, "PREL31 relocation overflows");
      }
      if (!llvm::isInt<Prel31Bits>(Value) ||
          !writeUnsigned(
              Bytes, Rel.Offset, WordPatch, Endianness::Little,
              (*Word & Prel31InstructionBit) |
                  (static_cast<uint32_t>(Value) & Prel31ValueMask))) {
        return makeRelocationError(Graph, Rel, "PREL31 relocation overflows");
      }
    } else {
      return makeRelocationError(Graph, Rel, "unsupported ARM relocation type",
                                 DiagnosticKind::Unsupported);
    }
  }
  return std::move(Writer).finish();
}

} // namespace Internal
} // namespace Linker
} // namespace LLVM
} // namespace WasmEdge
