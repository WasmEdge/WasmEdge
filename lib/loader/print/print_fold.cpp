// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "loader/print.h"

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace Loader {

namespace {

// Give the counts of the operands and of the results of an instruction that
// has them fixed. An instruction with no case here takes two and gives one.
std::pair<uint32_t, uint32_t> getFixedArity(OpCode Code) noexcept {
  switch (Code) {
  case OpCode::Unreachable:
  case OpCode::Nop:
  case OpCode::Data__drop:
  case OpCode::Elem__drop:
  case OpCode::Atomic__fence:
    return {0, 0};
  case OpCode::Local__get:
  case OpCode::Global__get:
  case OpCode::Memory__size:
  case OpCode::I32__const:
  case OpCode::I64__const:
  case OpCode::F32__const:
  case OpCode::F64__const:
  case OpCode::Ref__null:
  case OpCode::Ref__func:
  case OpCode::Struct__new_default:
  case OpCode::Table__size:
  case OpCode::V128__const:
    return {0, 1};
  case OpCode::Throw_ref:
  case OpCode::Drop:
  case OpCode::Local__set:
  case OpCode::Global__set:
    return {1, 0};
  case OpCode::Local__tee:
  case OpCode::Table__get:
  case OpCode::I32__load:
  case OpCode::I64__load:
  case OpCode::F32__load:
  case OpCode::F64__load:
  case OpCode::I32__load8_s:
  case OpCode::I32__load8_u:
  case OpCode::I32__load16_s:
  case OpCode::I32__load16_u:
  case OpCode::I64__load8_s:
  case OpCode::I64__load8_u:
  case OpCode::I64__load16_s:
  case OpCode::I64__load16_u:
  case OpCode::I64__load32_s:
  case OpCode::I64__load32_u:
  case OpCode::Memory__grow:
  case OpCode::I32__eqz:
  case OpCode::I64__eqz:
  case OpCode::I32__clz:
  case OpCode::I32__ctz:
  case OpCode::I32__popcnt:
  case OpCode::I64__clz:
  case OpCode::I64__ctz:
  case OpCode::I64__popcnt:
  case OpCode::F32__abs:
  case OpCode::F32__neg:
  case OpCode::F32__ceil:
  case OpCode::F32__floor:
  case OpCode::F32__trunc:
  case OpCode::F32__nearest:
  case OpCode::F32__sqrt:
  case OpCode::F64__abs:
  case OpCode::F64__neg:
  case OpCode::F64__ceil:
  case OpCode::F64__floor:
  case OpCode::F64__trunc:
  case OpCode::F64__nearest:
  case OpCode::F64__sqrt:
  case OpCode::I32__wrap_i64:
  case OpCode::I32__trunc_f32_s:
  case OpCode::I32__trunc_f32_u:
  case OpCode::I32__trunc_f64_s:
  case OpCode::I32__trunc_f64_u:
  case OpCode::I64__extend_i32_s:
  case OpCode::I64__extend_i32_u:
  case OpCode::I64__trunc_f32_s:
  case OpCode::I64__trunc_f32_u:
  case OpCode::I64__trunc_f64_s:
  case OpCode::I64__trunc_f64_u:
  case OpCode::F32__convert_i32_s:
  case OpCode::F32__convert_i32_u:
  case OpCode::F32__convert_i64_s:
  case OpCode::F32__convert_i64_u:
  case OpCode::F32__demote_f64:
  case OpCode::F64__convert_i32_s:
  case OpCode::F64__convert_i32_u:
  case OpCode::F64__convert_i64_s:
  case OpCode::F64__convert_i64_u:
  case OpCode::F64__promote_f32:
  case OpCode::I32__reinterpret_f32:
  case OpCode::I64__reinterpret_f64:
  case OpCode::F32__reinterpret_i32:
  case OpCode::F64__reinterpret_i64:
  case OpCode::I32__extend8_s:
  case OpCode::I32__extend16_s:
  case OpCode::I64__extend8_s:
  case OpCode::I64__extend16_s:
  case OpCode::I64__extend32_s:
  case OpCode::Ref__is_null:
  case OpCode::Ref__as_non_null:
  case OpCode::Struct__get:
  case OpCode::Struct__get_s:
  case OpCode::Struct__get_u:
  case OpCode::Array__new_default:
  case OpCode::Array__len:
  case OpCode::Ref__test:
  case OpCode::Ref__test_null:
  case OpCode::Ref__cast:
  case OpCode::Ref__cast_null:
  case OpCode::Any__convert_extern:
  case OpCode::Extern__convert_any:
  case OpCode::Ref__i31:
  case OpCode::I31__get_s:
  case OpCode::I31__get_u:
  case OpCode::I32__trunc_sat_f32_s:
  case OpCode::I32__trunc_sat_f32_u:
  case OpCode::I32__trunc_sat_f64_s:
  case OpCode::I32__trunc_sat_f64_u:
  case OpCode::I64__trunc_sat_f32_s:
  case OpCode::I64__trunc_sat_f32_u:
  case OpCode::I64__trunc_sat_f64_s:
  case OpCode::I64__trunc_sat_f64_u:
  case OpCode::V128__load:
  case OpCode::V128__load8x8_s:
  case OpCode::V128__load8x8_u:
  case OpCode::V128__load16x4_s:
  case OpCode::V128__load16x4_u:
  case OpCode::V128__load32x2_s:
  case OpCode::V128__load32x2_u:
  case OpCode::V128__load8_splat:
  case OpCode::V128__load16_splat:
  case OpCode::V128__load32_splat:
  case OpCode::V128__load64_splat:
  case OpCode::I8x16__splat:
  case OpCode::I16x8__splat:
  case OpCode::I32x4__splat:
  case OpCode::I64x2__splat:
  case OpCode::F32x4__splat:
  case OpCode::F64x2__splat:
  case OpCode::I8x16__extract_lane_s:
  case OpCode::I8x16__extract_lane_u:
  case OpCode::I16x8__extract_lane_s:
  case OpCode::I16x8__extract_lane_u:
  case OpCode::I32x4__extract_lane:
  case OpCode::I64x2__extract_lane:
  case OpCode::F32x4__extract_lane:
  case OpCode::F64x2__extract_lane:
  case OpCode::V128__not:
  case OpCode::V128__any_true:
  case OpCode::V128__load32_zero:
  case OpCode::V128__load64_zero:
  case OpCode::F32x4__demote_f64x2_zero:
  case OpCode::F64x2__promote_low_f32x4:
  case OpCode::I8x16__abs:
  case OpCode::I8x16__neg:
  case OpCode::I8x16__popcnt:
  case OpCode::I8x16__all_true:
  case OpCode::I8x16__bitmask:
  case OpCode::F32x4__ceil:
  case OpCode::F32x4__floor:
  case OpCode::F32x4__trunc:
  case OpCode::F32x4__nearest:
  case OpCode::F64x2__ceil:
  case OpCode::F64x2__floor:
  case OpCode::F64x2__trunc:
  case OpCode::I16x8__extadd_pairwise_i8x16_s:
  case OpCode::I16x8__extadd_pairwise_i8x16_u:
  case OpCode::I32x4__extadd_pairwise_i16x8_s:
  case OpCode::I32x4__extadd_pairwise_i16x8_u:
  case OpCode::I16x8__abs:
  case OpCode::I16x8__neg:
  case OpCode::I16x8__all_true:
  case OpCode::I16x8__bitmask:
  case OpCode::I16x8__extend_low_i8x16_s:
  case OpCode::I16x8__extend_high_i8x16_s:
  case OpCode::I16x8__extend_low_i8x16_u:
  case OpCode::I16x8__extend_high_i8x16_u:
  case OpCode::F64x2__nearest:
  case OpCode::I32x4__abs:
  case OpCode::I32x4__neg:
  case OpCode::I32x4__all_true:
  case OpCode::I32x4__bitmask:
  case OpCode::I32x4__extend_low_i16x8_s:
  case OpCode::I32x4__extend_high_i16x8_s:
  case OpCode::I32x4__extend_low_i16x8_u:
  case OpCode::I32x4__extend_high_i16x8_u:
  case OpCode::I64x2__abs:
  case OpCode::I64x2__neg:
  case OpCode::I64x2__all_true:
  case OpCode::I64x2__bitmask:
  case OpCode::I64x2__extend_low_i32x4_s:
  case OpCode::I64x2__extend_high_i32x4_s:
  case OpCode::I64x2__extend_low_i32x4_u:
  case OpCode::I64x2__extend_high_i32x4_u:
  case OpCode::F32x4__abs:
  case OpCode::F32x4__neg:
  case OpCode::F32x4__sqrt:
  case OpCode::F64x2__abs:
  case OpCode::F64x2__neg:
  case OpCode::F64x2__sqrt:
  case OpCode::I32x4__trunc_sat_f32x4_s:
  case OpCode::I32x4__trunc_sat_f32x4_u:
  case OpCode::F32x4__convert_i32x4_s:
  case OpCode::F32x4__convert_i32x4_u:
  case OpCode::I32x4__trunc_sat_f64x2_s_zero:
  case OpCode::I32x4__trunc_sat_f64x2_u_zero:
  case OpCode::F64x2__convert_low_i32x4_s:
  case OpCode::F64x2__convert_low_i32x4_u:
  case OpCode::I32x4__relaxed_trunc_f32x4_s:
  case OpCode::I32x4__relaxed_trunc_f32x4_u:
  case OpCode::I32x4__relaxed_trunc_f64x2_s_zero:
  case OpCode::I32x4__relaxed_trunc_f64x2_u_zero:
  case OpCode::I32__atomic__load:
  case OpCode::I64__atomic__load:
  case OpCode::I32__atomic__load8_u:
  case OpCode::I32__atomic__load16_u:
  case OpCode::I64__atomic__load8_u:
  case OpCode::I64__atomic__load16_u:
  case OpCode::I64__atomic__load32_u:
    return {1, 1};
  case OpCode::Table__set:
  case OpCode::I32__store:
  case OpCode::I64__store:
  case OpCode::F32__store:
  case OpCode::F64__store:
  case OpCode::I32__store8:
  case OpCode::I32__store16:
  case OpCode::I64__store8:
  case OpCode::I64__store16:
  case OpCode::I64__store32:
  case OpCode::Struct__set:
  case OpCode::V128__store:
  case OpCode::V128__store8_lane:
  case OpCode::V128__store16_lane:
  case OpCode::V128__store32_lane:
  case OpCode::V128__store64_lane:
  case OpCode::I32__atomic__store:
  case OpCode::I64__atomic__store:
  case OpCode::I32__atomic__store8:
  case OpCode::I32__atomic__store16:
  case OpCode::I64__atomic__store8:
  case OpCode::I64__atomic__store16:
  case OpCode::I64__atomic__store32:
    return {2, 0};
  case OpCode::Array__set:
  case OpCode::Memory__init:
  case OpCode::Memory__copy:
  case OpCode::Memory__fill:
  case OpCode::Table__init:
  case OpCode::Table__copy:
  case OpCode::Table__fill:
    return {3, 0};
  case OpCode::Array__fill:
  case OpCode::Array__init_data:
  case OpCode::Array__init_elem:
    return {4, 0};
  case OpCode::Array__copy:
    return {5, 0};
  case OpCode::Select:
  case OpCode::V128__bitselect:
  case OpCode::F32x4__relaxed_madd:
  case OpCode::F32x4__relaxed_nmadd:
  case OpCode::F64x2__relaxed_madd:
  case OpCode::F64x2__relaxed_nmadd:
  case OpCode::I8x16__relaxed_laneselect:
  case OpCode::I16x8__relaxed_laneselect:
  case OpCode::I32x4__relaxed_laneselect:
  case OpCode::I64x2__relaxed_laneselect:
  case OpCode::I32x4__relaxed_dot_i8x16_i7x16_add_s:
  case OpCode::Memory__atomic__wait32:
  case OpCode::Memory__atomic__wait64:
  case OpCode::I32__atomic__rmw__cmpxchg:
  case OpCode::I64__atomic__rmw__cmpxchg:
  case OpCode::I32__atomic__rmw8__cmpxchg_u:
  case OpCode::I32__atomic__rmw16__cmpxchg_u:
  case OpCode::I64__atomic__rmw8__cmpxchg_u:
  case OpCode::I64__atomic__rmw16__cmpxchg_u:
  case OpCode::I64__atomic__rmw32__cmpxchg_u:
    return {3, 1};
  case OpCode::I64__add128:
  case OpCode::I64__sub128:
    return {4, 2};
  case OpCode::I64__mul_wide_s:
  case OpCode::I64__mul_wide_u:
    return {2, 2};
  default:
    return {2, 1};
  }
}

} // namespace

// Print folded expression. See "include/loader/print.h".
void Printer::printFoldedExpression(const AST::Expression &Expr, bool IsBody) {
  // Expression: foldedinstr*, with (instr foldedinstr*) for an instruction
  // and its operands, and (block foldedinstr*) for a block and its body.
  const auto Instrs = Expr.getInstrs();
  size_t Count = Instrs.size();
  if (Count > 0 && Instrs[Count - 1].getOpCode() == OpCode::End) {
    Count--;
  }

  // The outermost block is the function body or the constant expression.
  FoldedInstrs.clear();
  std::vector<FoldedBlock> Blocks(1);
  if (IsBody && CurFuncType != nullptr) {
    Blocks[0].ResultCnt =
        static_cast<uint32_t>(CurFuncType->getReturnTypes().size());
  }

  // Add the instruction of the text Text with the operands Operands to
  // FoldedInstrs, and give its index.
  auto AddInstr = [this](std::string Text, std::vector<uint32_t> Operands,
                         uint32_t ResultCnt) {
    FoldedInstrs.push_back({std::move(Text), std::move(Operands), ResultCnt});
    return static_cast<uint32_t>(FoldedInstrs.size() - 1);
  };

  // Close the innermost block, and fold it into the block around it.
  auto CloseBlock = [this, &Blocks, &AddInstr]() {
    FoldedBlock Block = std::move(Blocks.back());
    Blocks.pop_back();
    std::vector<uint32_t> Operands;
    if (Block.Code == OpCode::If) {
      Operands = std::move(Block.Condition);
      if (Block.HasElse) {
        Operands.push_back(
            AddInstr("then"s, std::move(Block.Then), Block.ResultCnt));
        Operands.push_back(
            AddInstr("else"s, std::move(Block.Instrs), Block.ResultCnt));
      } else {
        Operands.push_back(
            AddInstr("then"s, std::move(Block.Instrs), Block.ResultCnt));
      }
    } else {
      Operands = std::move(Block.Instrs);
    }
    Blocks.back().Instrs.push_back(
        AddInstr(std::move(Block.Text), std::move(Operands), Block.ResultCnt));
    if (LabelDepth > 0) {
      LabelDepth--;
    }
  };

  for (size_t I = 0; I < Count; I++) {
    const auto &Instr = Instrs[I];
    const OpCode Code = Instr.getOpCode();
    switch (Code) {
    case OpCode::Block:
    case OpCode::Loop:
    case OpCode::If:
    case OpCode::Try_table: {
      FoldedBlock Block;
      Block.Code = Code;
      std::tie(Block.ParamCnt, Block.ResultCnt) =
          getBlockArity(Code == OpCode::Try_table ? Instr.getTryCatch().ResType
                                                  : Instr.getBlockType());
      // The instruction before an if gives its condition.
      if (Code == OpCode::If && !Blocks.back().Instrs.empty()) {
        Block.Condition.push_back(Blocks.back().Instrs.back());
        Blocks.back().Instrs.pop_back();
      }
      std::swap(Out, Block.Text);
      printInstruction(Instr);
      openLabel();
      std::swap(Out, Block.Text);
      Blocks.push_back(std::move(Block));
      continue;
    }
    case OpCode::Else:
      if (Blocks.back().Code == OpCode::If && !Blocks.back().HasElse) {
        Blocks.back().HasElse = true;
        Blocks.back().Then = std::move(Blocks.back().Instrs);
        Blocks.back().Instrs.clear();
        continue;
      }
      break;
    case OpCode::End:
      if (Blocks.size() > 1) {
        CloseBlock();
        continue;
      }
      break;
    default:
      break;
    }

    // An instruction takes the instructions that give exactly its operands.
    // If their results pass the count, it takes none and is no operand.
    auto [ParamCnt, ResultCnt] = getArity(Instr, Blocks);
    auto &List = Blocks.back().Instrs;
    size_t First = List.size();
    uint64_t Cnt = 0;
    for (size_t Pos = List.size();
         ParamCnt > 0 && Pos > 0 && List.size() - Pos < MaxFoldedOperands;
         Pos--) {
      Cnt += FoldedInstrs[List[Pos - 1]].ResultCnt;
      if (Cnt == ParamCnt) {
        First = Pos - 1;
        break;
      }
      if (Cnt > ParamCnt) {
        ResultCnt = UINT32_MAX;
        break;
      }
    }
    std::string Text;
    std::swap(Out, Text);
    printInstruction(Instr);
    std::swap(Out, Text);
    std::vector<uint32_t> Operands(
        std::next(List.begin(), static_cast<ptrdiff_t>(First)), List.end());
    List.resize(First);
    List.push_back(AddInstr(std::move(Text), std::move(Operands), ResultCnt));
  }
  // A body that ends in an open block still prints its instructions.
  while (Blocks.size() > 1) {
    CloseBlock();
  }

  // Print each tree without recursion: a frame is an instruction and the
  // position of its next operand.
  std::vector<std::pair<uint32_t, size_t>> Frames;
  auto OpenInstr = [this, IsBody, &Frames](uint32_t Idx) {
    const auto &Folded = FoldedInstrs[Idx];
    if (IsBody) {
      startLine();
    } else {
      Out += ' ';
    }
    Out += '(';
    Out += Folded.Text;
    // The line comment of a label must not take the closing parenthesis.
    if (Folded.Operands.empty() &&
        Folded.Text.find(";;"sv) != std::string::npos) {
      startLine();
    }
    Indent++;
    Frames.emplace_back(Idx, 0);
  };
  for (const uint32_t Root : Blocks[0].Instrs) {
    OpenInstr(Root);
    while (!Frames.empty()) {
      const auto &Operands = FoldedInstrs[Frames.back().first].Operands;
      if (Frames.back().second < Operands.size()) {
        OpenInstr(Operands[Frames.back().second++]);
      } else {
        Indent--;
        Out += ')';
        Frames.pop_back();
      }
    }
  }
  FoldedInstrs.clear();
}

// Get block arity. See "include/loader/print.h".
std::pair<uint32_t, uint32_t>
Printer::getBlockArity(const BlockType &Type) const noexcept {
  if (Type.isEmpty()) {
    return {0, 0};
  }
  if (Type.isValType()) {
    return {0, 1};
  }
  if (const auto *FuncType = getFuncType(Type.getTypeIndex())) {
    return {static_cast<uint32_t>(FuncType->getParamTypes().size()),
            static_cast<uint32_t>(FuncType->getReturnTypes().size())};
  }
  return {0, 0};
}

// Get instruction arity. See "include/loader/print.h".
std::pair<uint32_t, uint32_t>
Printer::getArity(const AST::Instruction &Instr,
                  Span<const FoldedBlock> Blocks) const noexcept {
  // The count of the values that a branch to the label Idx takes: the
  // parameters of a loop, and the results of any other block.
  auto LabelArity = [Blocks](uint32_t Idx) -> std::optional<uint32_t> {
    if (Idx >= Blocks.size()) {
      return std::nullopt;
    }
    const auto &Block = Blocks[Blocks.size() - 1 - Idx];
    return Block.Code == OpCode::Loop ? Block.ParamCnt : Block.ResultCnt;
  };
  // The arity of the function type TypeIdx, or of the type of the function
  // or of the tag Idx in Types.
  auto TypeArity =
      [this](uint32_t TypeIdx) -> std::optional<std::pair<uint32_t, uint32_t>> {
    if (const auto *FuncType = getFuncType(TypeIdx)) {
      return std::pair<uint32_t, uint32_t>{
          static_cast<uint32_t>(FuncType->getParamTypes().size()),
          static_cast<uint32_t>(FuncType->getReturnTypes().size())};
    }
    return std::nullopt;
  };
  auto IndexArity = [&TypeArity](const std::vector<uint32_t> &Types,
                                 uint32_t Idx) {
    return Idx < Types.size() ? TypeArity(Types[Idx]) : std::nullopt;
  };

  // An instruction with an arity that the module does not give counts as one
  // without operands and results, as a block instruction does.
  switch (Instr.getOpCode()) {
  case OpCode::Block:
  case OpCode::Loop:
  case OpCode::If:
  case OpCode::Else:
  case OpCode::End:
  case OpCode::Try_table:
    return {0, 0};
  case OpCode::Br:
    if (const auto Cnt = LabelArity(Instr.getJump().TargetIndex)) {
      return {*Cnt, 0};
    }
    return {0, 0};
  case OpCode::Br_if:
    if (const auto Cnt = LabelArity(Instr.getJump().TargetIndex)) {
      return {*Cnt + 1, *Cnt};
    }
    return {0, 0};
  case OpCode::Br_table:
    // The last label of the list is the default one.
    if (const auto Labels = Instr.getLabelList(); !Labels.empty()) {
      if (const auto Cnt = LabelArity(Labels[Labels.size() - 1].TargetIndex)) {
        return {*Cnt + 1, 0};
      }
    }
    return {0, 0};
  case OpCode::Br_on_null:
    if (const auto Cnt = LabelArity(Instr.getJump().TargetIndex)) {
      return {*Cnt + 1, *Cnt + 1};
    }
    return {0, 0};
  case OpCode::Br_on_non_null:
    if (const auto Cnt = LabelArity(Instr.getJump().TargetIndex);
        Cnt && *Cnt > 0) {
      return {*Cnt, *Cnt - 1};
    }
    return {0, 0};
  case OpCode::Br_on_cast:
  case OpCode::Br_on_cast_fail:
    if (const auto Cnt = LabelArity(Instr.getBrCast().Jump.TargetIndex)) {
      return {*Cnt, *Cnt};
    }
    return {0, 0};
  case OpCode::Return:
    return {Blocks[0].ResultCnt, 0};

  case OpCode::Call:
    if (const auto Arity = IndexArity(FuncTypes, Instr.getTargetIndex())) {
      return *Arity;
    }
    return {0, 0};
  case OpCode::Return_call:
    if (const auto Arity = IndexArity(FuncTypes, Instr.getTargetIndex())) {
      return {Arity->first, 0};
    }
    return {0, 0};
  case OpCode::Call_indirect:
  case OpCode::Call_ref:
    if (const auto Arity = TypeArity(Instr.getTargetIndex())) {
      return {Arity->first + 1, Arity->second};
    }
    return {0, 0};
  case OpCode::Return_call_indirect:
  case OpCode::Return_call_ref:
    if (const auto Arity = TypeArity(Instr.getTargetIndex())) {
      return {Arity->first + 1, 0};
    }
    return {0, 0};
  case OpCode::Throw:
    if (const auto Arity = IndexArity(TagTypes, Instr.getTargetIndex())) {
      return {Arity->first, 0};
    }
    return {0, 0};

  case OpCode::Struct__new:
    return {static_cast<uint32_t>(getFieldCount(Instr.getTargetIndex())), 1};
  case OpCode::Array__new_fixed:
    return {Instr.getSourceIndex(), 1};
  case OpCode::Select_t: {
    const auto Cnt = static_cast<uint32_t>(Instr.getValTypeList().size());
    return {1 + 2 * Cnt, Cnt};
  }
  default:
    return getFixedArity(Instr.getOpCode());
  }
}

} // namespace Loader
} // namespace WasmEdge
