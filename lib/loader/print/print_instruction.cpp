// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "loader/print.h"

#include "common/spdlog.h"

#include <cmath>
#include <iterator>

using namespace std::literals;

namespace WasmEdge {
namespace Loader {

namespace {

// Append the float of the bit pattern Bits to Out. The hexadecimal form keeps
// every bit of a number, and a NaN keeps its payload.
template <typename BitsT> void printFloatBits(std::string &Out, BitsT Bits) {
  constexpr uint32_t Width = sizeof(BitsT) * 8;
  constexpr uint32_t MantBits = Width == 32 ? 23 : 52;
  constexpr uint32_t Digits = (MantBits + 3) / 4;
  constexpr BitsT One = 1;
  constexpr BitsT MantMask = (One << MantBits) - 1;
  constexpr int32_t ExpMax = (1 << (Width - 1 - MantBits)) - 1;

  if ((Bits >> (Width - 1)) != 0) {
    Out += '-';
  }
  BitsT Mant = Bits & MantMask;
  int32_t Exp = static_cast<int32_t>((Bits >> MantBits) & ExpMax);
  if (Exp == ExpMax) {
    // An infinity, a canonical NaN, or a NaN with its payload.
    if (Mant == 0) {
      Out += "inf"sv;
    } else if (Mant == One << (MantBits - 1)) {
      Out += "nan"sv;
    } else {
      fmt::format_to(std::back_inserter(Out), "nan:0x{:x}"sv, Mant);
    }
    return;
  }
  if (Exp == 0 && Mant == 0) {
    Out += "0x0p+0"sv;
    return;
  }
  if (Exp == 0) {
    // A subnormal number has no hidden bit, so shift its first bit there.
    Exp = 1;
    while ((Mant >> MantBits) == 0) {
      Mant <<= 1;
      Exp--;
    }
    Mant &= MantMask;
  }
  Out += "0x1"sv;
  if (Mant != 0) {
    // The digits of the fraction, without the zeros at the end.
    Out += '.';
    Mant <<= Digits * 4 - MantBits;
    for (uint32_t I = Digits; I > 0 && Mant != 0; I--) {
      const uint32_t Shift = (I - 1) * 4;
      Out += "0123456789abcdef"sv[static_cast<size_t>(Mant >> Shift)];
      Mant &= (One << Shift) - 1;
    }
  }
  fmt::format_to(std::back_inserter(Out), "p{:+}"sv, Exp - (ExpMax >> 1));
}

// Append the float constant Value of the bit pattern Bits to Out. A finite
// number also gets its decimal form in a comment.
template <typename FloatT, typename BitsT>
void printFloat(std::string &Out, FloatT Value, BitsT Bits) {
  printFloatBits(Out, Bits);
  if (std::isfinite(Value)) {
    fmt::format_to(std::back_inserter(Out), " (;={};)"sv, Value);
  }
}

} // namespace

// Print instruction. See "include/loader/print.h".
void Printer::printInstruction(const AST::Instruction &Instr) {
  const OpCode Code = Instr.getOpCode();
  auto PrintNum = [this](auto Num) {
    fmt::format_to(std::back_inserter(Out), " {}"sv, Num);
  };
  auto PrintIdx = [this](IndexSpace Space, uint32_t Idx) {
    Out += ' ';
    printIndex(Space, Idx);
  };

  // Print OpCode. The type of a reference test or cast gives its nullability,
  // and a block of a function body can have the identifier of its label.
  switch (Code) {
  case OpCode::Ref__test:
  case OpCode::Ref__test_null:
    Out += "ref.test"sv;
    break;
  case OpCode::Ref__cast:
  case OpCode::Ref__cast_null:
    Out += "ref.cast"sv;
    break;
  case OpCode::Block:
  case OpCode::Loop:
  case OpCode::If:
  case OpCode::Try_table:
    Out += OpCodeStr[Code];
    if (IsInBody && IsNameUnnamed) {
      fmt::format_to(std::back_inserter(Out), " $#label{}"sv, LabelDepth);
    }
    break;
  default:
    Out += OpCodeStr[Code];
    break;
  }

  // Print memarg: memidx? offset=u64? align=u32?, without the defaults. A
  // load, a store, or an atomic memory instruction takes it.
  if (const auto Align = AST::memOpNaturalAlign(Code)) {
    if (Instr.getTargetIndex() != 0) {
      PrintIdx(IndexSpace::Memory, Instr.getTargetIndex());
    }
    if (Instr.getMemoryOffset() != 0) {
      fmt::format_to(std::back_inserter(Out), " offset={}"sv,
                     Instr.getMemoryOffset());
    }
    if (Instr.getMemoryAlign() != *Align) {
      fmt::format_to(std::back_inserter(Out), " align={}"sv,
                     UINT64_C(1) << (Instr.getMemoryAlign() & 63U));
    }
    switch (Code) {
    case OpCode::V128__load8_lane:
    case OpCode::V128__load16_lane:
    case OpCode::V128__load32_lane:
    case OpCode::V128__load64_lane:
    case OpCode::V128__store8_lane:
    case OpCode::V128__store16_lane:
    case OpCode::V128__store32_lane:
    case OpCode::V128__store64_lane:
      PrintNum(static_cast<uint32_t>(Instr.getMemoryLane()));
      return;
    default:
      return;
    }
  }

  // Print immediate.
  switch (Code) {
  // Control instructions.
  case OpCode::Block:
  case OpCode::Loop:
  case OpCode::If:
    printBlockType(Instr.getBlockType());
    return;

  case OpCode::Try_table:
    printBlockType(Instr.getTryCatch().ResType);
    for (const auto &Catch : Instr.getCatchList()) {
      // Catch clause: (catch tagidx labelidx) | (catch_ref tagidx labelidx)
      //              |(catch_all labelidx) | (catch_all_ref labelidx)
      Out += Catch.IsAll ? " (catch_all"sv : " (catch"sv;
      if (Catch.IsRef) {
        Out += "_ref"sv;
      }
      if (!Catch.IsAll) {
        PrintIdx(IndexSpace::Tag, Catch.TagIndex);
      }
      printLabel(Catch.Jump.TargetIndex);
      Out += ')';
    }
    return;

  case OpCode::Throw:
    PrintIdx(IndexSpace::Tag, Instr.getTargetIndex());
    return;

  case OpCode::Br:
  case OpCode::Br_if:
  case OpCode::Br_on_null:
  case OpCode::Br_on_non_null:
    printLabel(Instr.getJump().TargetIndex);
    return;

  case OpCode::Br_table:
    for (const auto &Label : Instr.getLabelList()) {
      printLabel(Label.TargetIndex);
    }
    return;

  case OpCode::Call:
  case OpCode::Return_call:
    PrintIdx(IndexSpace::Func, Instr.getTargetIndex());
    return;

  case OpCode::Call_indirect:
  case OpCode::Return_call_indirect:
    // The text has no table index for table 0.
    if (Instr.getSourceIndex() != 0) {
      PrintIdx(IndexSpace::Table, Instr.getSourceIndex());
    }
    printTypeUse(Instr.getTargetIndex(), false);
    return;

  case OpCode::Call_ref:
  case OpCode::Return_call_ref:
    PrintIdx(IndexSpace::Type, Instr.getTargetIndex());
    return;

  // Reference Instructions.
  case OpCode::Ref__null:
    Out += ' ';
    printHeapType(Instr.getValType());
    return;
  case OpCode::Ref__test:
  case OpCode::Ref__test_null:
  case OpCode::Ref__cast:
  case OpCode::Ref__cast_null:
    Out += ' ';
    printRefType(Instr.getValType());
    return;
  case OpCode::Ref__func:
    PrintIdx(IndexSpace::Func, Instr.getTargetIndex());
    return;
  case OpCode::Struct__new:
  case OpCode::Struct__new_default:
  case OpCode::Array__new:
  case OpCode::Array__new_default:
  case OpCode::Array__get:
  case OpCode::Array__get_s:
  case OpCode::Array__get_u:
  case OpCode::Array__set:
  case OpCode::Array__fill:
    PrintIdx(IndexSpace::Type, Instr.getTargetIndex());
    return;
  case OpCode::Struct__get:
  case OpCode::Struct__get_s:
  case OpCode::Struct__get_u:
  case OpCode::Struct__set: {
    // The field index is in the names of the struct type.
    const NameMap *FieldMap = nullptr;
    if (auto It = FieldNames.find(Instr.getTargetIndex());
        It != FieldNames.end()) {
      FieldMap = &It->second;
    }
    PrintIdx(IndexSpace::Type, Instr.getTargetIndex());
    Out += ' ';
    printIndex(FieldMap, "field"sv, getFieldCount(Instr.getTargetIndex()),
               Instr.getSourceIndex());
    return;
  }
  case OpCode::Array__new_fixed:
    PrintIdx(IndexSpace::Type, Instr.getTargetIndex());
    PrintNum(Instr.getSourceIndex());
    return;
  case OpCode::Array__new_data:
  case OpCode::Array__init_data:
    PrintIdx(IndexSpace::Type, Instr.getTargetIndex());
    PrintIdx(IndexSpace::Data, Instr.getSourceIndex());
    return;
  case OpCode::Array__new_elem:
  case OpCode::Array__init_elem:
    PrintIdx(IndexSpace::Type, Instr.getTargetIndex());
    PrintIdx(IndexSpace::Elem, Instr.getSourceIndex());
    return;
  case OpCode::Array__copy:
    PrintIdx(IndexSpace::Type, Instr.getTargetIndex());
    PrintIdx(IndexSpace::Type, Instr.getSourceIndex());
    return;
  case OpCode::Br_on_cast:
  case OpCode::Br_on_cast_fail:
    printLabel(Instr.getBrCast().Jump.TargetIndex);
    Out += ' ';
    printRefType(Instr.getBrCast().RType1);
    Out += ' ';
    printRefType(Instr.getBrCast().RType2);
    return;

  // Parametric Instructions.
  case OpCode::Select_t:
    Out += " (result"sv;
    for (const auto &VType : Instr.getValTypeList()) {
      Out += ' ';
      printValType(VType);
    }
    Out += ')';
    return;

  // Variable Instructions.
  case OpCode::Local__get:
  case OpCode::Local__set:
  case OpCode::Local__tee:
    Out += ' ';
    printIndex(CurLocalNames, "local"sv, CurLocalCount, Instr.getTargetIndex());
    return;
  case OpCode::Global__get:
  case OpCode::Global__set:
    PrintIdx(IndexSpace::Global, Instr.getTargetIndex());
    return;

  // Table Instructions.
  case OpCode::Table__get:
  case OpCode::Table__set:
  case OpCode::Table__grow:
  case OpCode::Table__size:
  case OpCode::Table__fill:
    PrintIdx(IndexSpace::Table, Instr.getTargetIndex());
    return;
  case OpCode::Table__copy:
    // The text has no table index for a copy in table 0.
    if (Instr.getTargetIndex() != 0 || Instr.getSourceIndex() != 0) {
      PrintIdx(IndexSpace::Table, Instr.getTargetIndex());
      PrintIdx(IndexSpace::Table, Instr.getSourceIndex());
    }
    return;
  case OpCode::Table__init:
    if (Instr.getTargetIndex() != 0) {
      PrintIdx(IndexSpace::Table, Instr.getTargetIndex());
    }
    PrintIdx(IndexSpace::Elem, Instr.getSourceIndex());
    return;
  case OpCode::Elem__drop:
    PrintIdx(IndexSpace::Elem, Instr.getTargetIndex());
    return;

  // Memory Instructions. The text has no memory index for memory 0.
  case OpCode::Memory__grow:
  case OpCode::Memory__size:
  case OpCode::Memory__fill:
    if (Instr.getTargetIndex() != 0) {
      PrintIdx(IndexSpace::Memory, Instr.getTargetIndex());
    }
    return;
  case OpCode::Memory__copy:
    if (Instr.getTargetIndex() != 0 || Instr.getSourceIndex() != 0) {
      PrintIdx(IndexSpace::Memory, Instr.getTargetIndex());
      PrintIdx(IndexSpace::Memory, Instr.getSourceIndex());
    }
    return;
  case OpCode::Memory__init:
    if (Instr.getTargetIndex() != 0) {
      PrintIdx(IndexSpace::Memory, Instr.getTargetIndex());
    }
    PrintIdx(IndexSpace::Data, Instr.getSourceIndex());
    return;
  case OpCode::Data__drop:
    PrintIdx(IndexSpace::Data, Instr.getTargetIndex());
    return;

  // Const Instructions.
  case OpCode::I32__const:
    PrintNum(Instr.getNum().get<int32_t>());
    return;
  case OpCode::I64__const:
    PrintNum(Instr.getNum().get<int64_t>());
    return;
  case OpCode::F32__const:
    Out += ' ';
    printFloat(Out, Instr.getNum().get<float>(),
               Instr.getNum().get<uint32_t>());
    return;
  case OpCode::F64__const:
    Out += ' ';
    printFloat(Out, Instr.getNum().get<double>(),
               Instr.getNum().get<uint64_t>());
    return;

  // SIMD Const Instruction: the four i32 lanes, from the lowest.
  case OpCode::V128__const: {
    const uint128_t Value = Instr.getNum128().get<uint128_t>();
    Out += " i32x4"sv;
    for (uint32_t I = 0; I < 4; ++I) {
      fmt::format_to(std::back_inserter(Out), " 0x{:08x}"sv,
                     static_cast<uint32_t>(Value >> (I * 32)));
    }
    return;
  }

  // SIMD Shuffle Instruction: the sixteen lane indices.
  case OpCode::I8x16__shuffle: {
    const uint128_t Value = Instr.getNum128().get<uint128_t>();
    for (uint32_t I = 0; I < 16; ++I) {
      PrintNum(static_cast<uint32_t>(static_cast<uint8_t>(Value >> (I * 8))));
    }
    return;
  }

  // SIMD Lane Instructions.
  case OpCode::I8x16__extract_lane_s:
  case OpCode::I8x16__extract_lane_u:
  case OpCode::I8x16__replace_lane:
  case OpCode::I16x8__extract_lane_s:
  case OpCode::I16x8__extract_lane_u:
  case OpCode::I16x8__replace_lane:
  case OpCode::I32x4__extract_lane:
  case OpCode::I32x4__replace_lane:
  case OpCode::I64x2__extract_lane:
  case OpCode::I64x2__replace_lane:
  case OpCode::F32x4__extract_lane:
  case OpCode::F32x4__replace_lane:
  case OpCode::F64x2__extract_lane:
  case OpCode::F64x2__replace_lane:
    PrintNum(static_cast<uint32_t>(Instr.getLane()));
    return;

  // The other instructions have no immediate.
  default:
    return;
  }
}

} // namespace Loader
} // namespace WasmEdge
