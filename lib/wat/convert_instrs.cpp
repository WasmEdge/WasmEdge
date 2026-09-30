// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/errcode.h"
#include "converter.h"
#include "wat/wat_util.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <iterator>
#include <limits>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <vector>

using namespace std::string_view_literals;

namespace WasmEdge {
namespace WAT {

namespace {

// Parse a lane index. The text format holds the index as a u8. The validator
// examines the index against the lane count, as it does for a binary module.
Expect<uint8_t> parseLaneIdx(std::string_view Text) {
  EXPECTED_TRY(auto Val, parseUint(Text));
  if (Val > std::numeric_limits<uint8_t>::max()) {
    return Unexpect(ErrCode::Value::WatI8ConstOutOfRange);
  }
  return static_cast<uint8_t>(Val);
}

/// Map the text of an instruction keyword to an OpCode. The map comes from the
/// enum.inc macros.
Expect<OpCode> keywordToOpCode(std::string_view Keyword) {
  using MapType = std::unordered_map<std::string_view, OpCode, Hash::Hash>;
  static const MapType Map = [] {
    MapType M = {
#define UseOpCode
#define Line(NAME, STRING, HEX) {STRING##sv, OpCode::NAME},
#define Line_FB(NAME, STRING, B1, B2) {STRING##sv, OpCode::NAME},
#define Line_FC(NAME, STRING, B1, B2) {STRING##sv, OpCode::NAME},
#define Line_FD(NAME, STRING, B1, B2) {STRING##sv, OpCode::NAME},
#define Line_FE(NAME, STRING, B1, B2) {STRING##sv, OpCode::NAME},
#include "common/enum.inc"
#undef Line
#undef Line_FB
#undef Line_FC
#undef Line_FD
#undef Line_FE
#undef UseOpCode
        // These entries are manual. The enum.inc strings contain spaces, so
        // they do not match the keywords.
        {"ref.test"sv, OpCode::Ref__test},
        {"ref.cast"sv, OpCode::Ref__cast},
    };
    // Select and Select_t share the "select" keyword, and the constructor
    // keeps an unspecified one of the equal keys. The keyword maps to Select,
    // and convertSelectOp picks Select_t when a (result ...) clause follows.
    M.insert_or_assign("select"sv, OpCode::Select);
    return M;
  }();
  auto It = Map.find(Keyword);
  if (unlikely(It == Map.end())) {
    return Unexpect(ErrCode::Value::WatUnknownOperator);
  }
  return It->second;
}

// Give the natural alignment, as a power of two, of a load, a store, or an
// atomic memory instruction. The result is std::nullopt for an instruction
// with no memory operand. This list is the one source of the memory
// instructions, so the dispatcher and the alignment cannot disagree.
std::optional<uint32_t> memOpNaturalAlign(OpCode Code) {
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

// This is a SIMD lane load or store. It also needs a lane byte immediate.
constexpr bool isSimdLaneMemOp(OpCode Code) {
  switch (Code) {
  case OpCode::V128__load8_lane:
  case OpCode::V128__store8_lane:
  case OpCode::V128__load16_lane:
  case OpCode::V128__store16_lane:
  case OpCode::V128__load32_lane:
  case OpCode::V128__store32_lane:
  case OpCode::V128__load64_lane:
  case OpCode::V128__store64_lane:
    return true;
  default:
    return false;
  }
}

// Return true if Text starts with Prefix.
bool startsWith(std::string_view Text, std::string_view Prefix) {
  return Text.substr(0, Prefix.size()) == Prefix;
}

// The numeral after offset= and align= comes in one keyword token, so the
// lexer does not examine it. The numeral must follow the lexical grammar of
// an unsigned integer, as a number token does.
Expect<uint64_t> parseMemArgNum(std::string_view Text) {
  if (!isUnsignedLiteral(Text)) {
    return Unexpect(ErrCode::Value::WatUnknownOperator);
  }
  return parseUint(Text).map_error(
      [](auto) -> ErrCode { return ErrCode::Value::WatUnknownOperator; });
}

Expect<uint32_t> parseAlign(std::string_view Text) {
  EXPECTED_TRY(auto Val, parseMemArgNum(Text));
  if (Val == 0 || (Val & (Val - 1)) != 0) {
    return Unexpect(ErrCode::Value::WatAlignmentPow2);
  }
  uint32_t Log2 = 0;
  while (Val > 1) {
    Val >>= 1;
    ++Log2;
  }
  return Log2;
}

// Give the position Pos of an appended record. An expression over the size
// limit of the instruction buffer is an error, as in the binary loader.
Expect<uint32_t> checkAppended(uint32_t Pos) {
  if (unlikely(Pos == AST::InstrVec::InvalidPos)) {
    return Unexpect(ErrCode::Value::LengthOutOfBounds);
  }
  return Pos;
}

} // namespace

Expect<void> appendExprEnd(AST::InstrVec &Instrs, uint32_t Offset) {
  EXPECTED_TRY(const auto Pos,
               checkAppended(Instrs.append(OpCode::End, Offset)));
  Instrs.getInstr(Pos).setExprLast(true);
  return {};
}

// expr ::= instr*
// The function takes the cursor, and it appends the implicit end.
Expect<void> Converter::convertExpression(Cursor C, AST::Expression &Expr,
                                          uint32_t EndOffset) {
  auto &Instrs = Expr.getInstrs();
  EXPECTED_TRY(convertMixedInstrSeq(std::move(C), Instrs));
  return appendExprEnd(Instrs, EndOffset);
}

// Parse the catch clauses of a try_table. The cursor C points at the first
// clause, and the function consumes the clauses. The clauses come before the
// body and resolve their label targets in the outer scope. As a result, the
// caller pushes the label of the block after this call.
Expect<void> Converter::parseCatchClauses(
    Cursor &C, std::vector<AST::Instruction::CatchDescriptor> &CatchList) {
  while (C.valid()) {
    Node CatchChild = C.node();
    if (nodeType(CatchChild) != NodeType::Sexpr) {
      break;
    }
    Cursor FC(CatchChild);
    Node KW = FC.node();
    if (nodeType(KW) != NodeType::Keyword) {
      break;
    }
    auto CKW = nodeText(KW);
    AST::Instruction::CatchDescriptor Catch{};
    if (CKW == "catch"sv) {
      Catch.IsAll = false;
      Catch.IsRef = false;
    } else if (CKW == "catch_ref"sv) {
      Catch.IsAll = false;
      Catch.IsRef = true;
    } else if (CKW == "catch_all"sv) {
      Catch.IsAll = true;
      Catch.IsRef = false;
    } else if (CKW == "catch_all_ref"sv) {
      Catch.IsAll = true;
      Catch.IsRef = true;
    } else {
      break;
    }
    C.next();
    FC.next();
    if (!Catch.IsAll) {
      EXPECTED_TRY(Catch.TagIndex, takeIdx(FC, SymbolTable::IndexSpace::Tag));
    }
    EXPECTED_TRY(Catch.LabelIndex, takeLabelIdx(FC));
    EXPECTED_TRY(expectEnd(FC));
    CatchList.push_back(Catch);
  }
  return {};
}

// The frame of the explicit stack of the instruction converter. The stack
// replaces the native recursion, so the depth of the folded instructions has
// no bound, as in the binary loader.
struct Converter::InstrFrame {
  enum class Kind {
    // A flat instruction sequence. The folded instructions in it get a frame
    // of their own.
    Seq,
    // A folded plain instruction. The operands come first, then the
    // instruction.
    Folded,
    // A folded block instruction.
    Block,
  };
  enum class Stage {
    Start,
    Operands,  // Folded: the folded operands.
    Cond,      // Block: the folded condition of an if.
    Body,      // Block: the body of a block, loop, or try_table.
    AfterThen, // Block: the position after the (then ...) clause.
    AfterElse, // Block: the position after the (else ...) clause.
  };

  Kind K;
  Stage S = Stage::Start;
  // The remaining children. For Seq, the sequence. For Folded and Block, the
  // children after the keyword.
  Cursor C;
  Node N;                            // Folded and Block: the sexpr.
  std::vector<uint32_t> FlatBlocks;  // Seq: the open flat blocks.
  AST::InstrVec Pending;             // Folded: the instruction.
  OpCode Code = OpCode::Unreachable; // Block: the opcode.
  BlockType Type = BlockType();      // Block: the block type of an if.
  uint32_t Offset = 0;               // Block: the byte offset of the keyword.
  uint32_t BlockPos = 0;             // Block: the position of the instruction.
  std::string_view Label;            // Block: the label.

  InstrFrame(Kind Kind, Cursor &&Cur) : K(Kind), C(std::move(Cur)) {}
  InstrFrame(Kind Kind, Node Sexpr) : K(Kind), C(Sexpr), N(Sexpr) {}
};

// instr ::= plaininstr | blockinstr | foldedplaininstr | foldedblockinstr
// This function converts the two forms. The flat form is a keyword with
// operand tokens. The folded form is a sexpr. The function takes the cursor
// and consumes the whole sequence, so no token is left over.
Expect<void> Converter::convertMixedInstrSeq(Cursor C, AST::InstrVec &Instrs) {
  std::vector<InstrFrame> Stack;
  Stack.emplace_back(InstrFrame::Kind::Seq, std::move(C));
  return runInstrFrames(Stack, Instrs);
}

// foldedinstr ::= ( plaininstr foldedinstr* )
//               | ( blockinstr )
// This function converts one folded instruction. The nested sub-instructions
// come first. Then it writes this instruction.
Expect<void> Converter::convertFoldedInstr(Node N, AST::InstrVec &Instrs) {
  std::vector<InstrFrame> Stack;
  Stack.emplace_back(InstrFrame::Kind::Folded, N);
  return runInstrFrames(Stack, Instrs);
}

// Run the frames of the instruction converter until the stack is empty.
Expect<void> Converter::runInstrFrames(std::vector<InstrFrame> &Stack,
                                       AST::InstrVec &Instrs) {
  using Kind = InstrFrame::Kind;
  using Stage = InstrFrame::Stage;
  // These structural keywords are at a position that needs an instruction.
  static constexpr std::string_view StructuralKeywords[] = {
      "local"sv, "param"sv,     "result"sv,    "type"sv,
      "catch"sv, "catch_ref"sv, "catch_all"sv, "catch_all_ref"sv,
      "then"sv,  "else"sv,      "end"sv,
  };

  while (!Stack.empty()) {
    auto &F = Stack.back();
    switch (F.K) {
    case Kind::Seq: {
      if (!F.C.valid()) {
        // An open block that stays shows that a block, loop, if, or try_table
        // has no 'end'.
        if (!F.FlatBlocks.empty()) {
          return Unexpect(ErrCode::Value::WatUnexpectedEnd);
        }
        Stack.pop_back();
        break;
      }
      Node Child = F.C.node();
      const auto Type = nodeType(Child);
      if (Type == NodeType::Sexpr) {
        F.C.next();
        // The push can move the frames, so the code does not touch F after
        // it.
        Stack.emplace_back(Kind::Folded, Child);
        break;
      }
      if (Type != NodeType::Keyword) {
        // A token that is not an instruction is malformed here.
        return Unexpect(ErrCode::Value::WatUnexpectedToken);
      }
      EXPECTED_TRY(convertFlatInstr(F, Child, Instrs));
      break;
    }
    case Kind::Folded: {
      if (F.S == Stage::Start) {
        auto KWNode = F.C.node();
        if (nodeType(KWNode) != NodeType::Keyword) {
          return Unexpect(ErrCode::Value::WatUnexpectedToken);
        }
        auto KW = nodeText(KWNode);
        if (std::find(std::begin(StructuralKeywords),
                      std::end(StructuralKeywords),
                      KW) != std::end(StructuralKeywords)) {
          return Unexpect(ErrCode::Value::WatUnexpectedToken);
        }
        EXPECTED_TRY(const auto Code, keywordToOpCode(KW));
        F.C.next();
        if (Code == OpCode::Block || Code == OpCode::Loop ||
            Code == OpCode::If || Code == OpCode::Try_table) {
          // This folded instruction is a block. The frame changes its kind.
          EXPECTED_TRY(checkInstrProposal(Code));
          F.K = Kind::Block;
          F.Code = Code;
          F.Offset = KWNode.startByte();
          break;
        }
        // The instruction comes after its folded operands, so it takes the
        // offset of the closing parenthesis. The offsets of a body then rise
        // in the order of the instructions, as in the binary form.
        EXPECTED_TRY(
            convertPlainInstr(F.C, Code, F.N.endByte() - 1, F.Pending));
        F.S = Stage::Operands;
        break;
      }
      // This is a plain folded instruction: (op immediates... operands...).
      // The operands are folded instructions, and they come before the
      // instruction.
      if (F.C.valid()) {
        Node Child = F.C.node();
        if (nodeType(Child) != NodeType::Sexpr) {
          return Unexpect(ErrCode::Value::WatUnexpectedToken);
        }
        F.C.next();
        Stack.emplace_back(Kind::Folded, Child);
        break;
      }
      EXPECTED_TRY(checkAppended(Instrs.appendInstrs(F.Pending)));
      Stack.pop_back();
      break;
    }
    case Kind::Block:
      EXPECTED_TRY(convertFoldedBlock(Stack, Instrs));
      break;
    }
  }
  return {};
}

// blockinstr ::= block label blocktype instr* end id?
//              | loop  label blocktype instr* end id?
//              | if    label blocktype instr* (else id? instr*)? end id?
//              | try_table label blocktype catch* instr* end id?
// Convert one flat instruction of the sequence frame F. The keyword is
// Child, and F.C points after it. A block instruction opens a flat block,
// and 'end' closes it.
Expect<void> Converter::convertFlatInstr(InstrFrame &F, Node Child,
                                         AST::InstrVec &Instrs) {
  auto &C = F.C;
  auto &BlockStack = F.FlatBlocks;
  EXPECTED_TRY(const auto Code, keywordToOpCode(nodeText(Child)));
  C.next();
  switch (Code) {
  case OpCode::Block:
  case OpCode::Loop:
  case OpCode::If: {
    EXPECTED_TRY(Syms.pushLabel(takeOptionalId(C)));
    EXPECTED_TRY(auto BType, parseBlockType(C));
    EXPECTED_TRY(const auto BlockPos, checkAppended(Instrs.appendBlock(
                                          Code, BType, Child.startByte())));
    BlockStack.push_back(BlockPos);
    return {};
  }
  case OpCode::Else: {
    // An 'else' is valid only if the innermost open block is an 'if', and
    // only if that 'if' has no 'else' yet.
    if (BlockStack.empty() ||
        Instrs.getInstr(BlockStack.back()).getOpCode() != OpCode::If ||
        Instrs.getInstr(BlockStack.back()).getJumpElse() != 0) {
      return Unexpect(ErrCode::Value::WatUnexpectedToken);
    }
    // The grammar is else id?, so a numeric label is not an option.
    EXPECTED_TRY(checkClosingLabel(C));
    EXPECTED_TRY(const auto ElsePos,
                 checkAppended(Instrs.append(OpCode::Else, Child.startByte())));
    const auto BlockPos = BlockStack.back();
    Instrs.getInstr(BlockPos).setJumpElse(ElsePos - BlockPos);
    return {};
  }
  case OpCode::End: {
    // An 'end' closes the innermost open block. The end of the function body
    // is implicit in the text format, so an 'end' with no open block is
    // malformed. If the converter accepts it, the expression gets a second
    // final End, and the validator pops an empty control stack.
    if (BlockStack.empty()) {
      return Unexpect(ErrCode::Value::WatUnexpectedToken);
    }
    // The grammar is end id?, so a numeric label is not an option.
    EXPECTED_TRY(checkClosingLabel(C));
    EXPECTED_TRY(checkAppended(Instrs.append(OpCode::End, Child.startByte())));
    AST::closeBlock(Instrs, BlockStack.back());
    BlockStack.pop_back();
    Syms.popLabel();
    return {};
  }
  case OpCode::Try_table: {
    // A flat try_table has the form label? blocktype catch* ... end. The
    // code for End completes it.
    EXPECTED_TRY(checkInstrProposal(Code));
    const auto Label = takeOptionalId(C);
    EXPECTED_TRY(auto BType, parseBlockType(C));
    std::vector<AST::Instruction::CatchDescriptor> CatchList;
    EXPECTED_TRY(parseCatchClauses(C, CatchList));
    EXPECTED_TRY(const auto BlockPos,
                 checkAppended(Instrs.appendTryTable(BType, CatchList,
                                                     Child.startByte())));
    EXPECTED_TRY(Syms.pushLabel(Label));
    BlockStack.push_back(BlockPos);
    return {};
  }
  default:
    return convertPlainInstr(C, Code, Child.startByte(), Instrs);
  }
}

// The optional label after else or end. The label must name the innermost
// open block.
Expect<void> Converter::checkClosingLabel(Cursor &C) {
  if (peekType(C) == NodeType::Id) {
    if (auto Idx = Syms.resolveLabel(nodeText(C.node())); !Idx || *Idx != 0) {
      return Unexpect(ErrCode::Value::WatMismatchingLabel);
    }
    C.next();
  }
  return {};
}

// Folded form: ( blockinstr ... )
// Advance the folded block frame at the back of Stack by one step. For an
// if, the folded condition comes first, then the (then ...) clause, then the
// optional (else ...) clause. Nothing can come after the clauses. For the
// other blocks, the body is the rest of the sexpr.
Expect<void> Converter::convertFoldedBlock(std::vector<InstrFrame> &Stack,
                                           AST::InstrVec &Instrs) {
  using Kind = InstrFrame::Kind;
  using Stage = InstrFrame::Stage;
  auto &F = Stack.back();
  switch (F.S) {
  case Stage::Start: {
    F.Label = takeOptionalId(F.C);
    EXPECTED_TRY(auto BType, parseBlockType(F.C));
    if (F.Code == OpCode::If) {
      // The if instruction comes after its folded condition. Keep the block
      // type until the (then ...) clause.
      F.Type = BType;
      F.S = Stage::Cond;
      return {};
    }
    if (F.Code == OpCode::Try_table) {
      std::vector<AST::Instruction::CatchDescriptor> CatchList;
      EXPECTED_TRY(parseCatchClauses(F.C, CatchList));
      EXPECTED_TRY(F.BlockPos, checkAppended(Instrs.appendTryTable(
                                   BType, CatchList, F.Offset)));
    } else {
      EXPECTED_TRY(F.BlockPos,
                   checkAppended(Instrs.appendBlock(F.Code, BType, F.Offset)));
    }
    EXPECTED_TRY(Syms.pushLabel(F.Label));
    F.S = Stage::Body;
    // The body takes the rest of the children.
    Cursor Body = std::move(F.C);
    Stack.emplace_back(Kind::Seq, std::move(Body));
    return {};
  }
  case Stage::Cond: {
    if (!F.C.valid()) {
      return Unexpect(ErrCode::Value::WatUnexpectedToken);
    }
    Node Child = F.C.node();
    if (nodeType(Child) != NodeType::Sexpr) {
      return Unexpect(ErrCode::Value::WatUnexpectedToken);
    }
    F.C.next();
    if (!sexprMatch(Child, "then"sv)) {
      // This is a folded operand of the condition.
      Stack.emplace_back(Kind::Folded, Child);
      return {};
    }
    // This is the (then ...) clause. Write the if instruction first. It comes
    // after the condition, so it takes the offset of the clause.
    EXPECTED_TRY(F.BlockPos, checkAppended(Instrs.appendBlock(
                                 OpCode::If, F.Type, Child.startByte())));
    EXPECTED_TRY(Syms.pushLabel(F.Label));
    F.S = Stage::AfterThen;
    Cursor Then(Child);
    Then.next(); // Skip the "then" keyword.
    Stack.emplace_back(Kind::Seq, std::move(Then));
    return {};
  }
  case Stage::AfterThen: {
    // This is the optional (else ...) clause. The grammar permits at most
    // one, and nothing can come after it. An instruction at this position is
    // malformed, and the converter must not splice it into a branch.
    if (F.C.valid() && sexprMatch(F.C.node(), "else"sv)) {
      Node Child = F.C.node();
      F.C.next();
      EXPECTED_TRY(const auto ElsePos, checkAppended(Instrs.append(
                                           OpCode::Else, Child.startByte())));
      Instrs.getInstr(F.BlockPos).setJumpElse(ElsePos - F.BlockPos);
      F.S = Stage::AfterElse;
      Cursor Else(Child);
      Else.next(); // Skip the "else" keyword.
      Stack.emplace_back(Kind::Seq, std::move(Else));
      return {};
    }
    [[fallthrough]];
  }
  case Stage::AfterElse:
    if (F.C.valid()) {
      return Unexpect(ErrCode::Value::WatUnexpectedToken);
    }
    [[fallthrough]];
  case Stage::Body:
    // The closing parenthesis of the block sexpr is the implicit end.
    EXPECTED_TRY(checkAppended(Instrs.append(OpCode::End, F.N.endByte() - 1)));
    Syms.popLabel();
    AST::closeBlock(Instrs, F.BlockPos);
    Stack.pop_back();
    return {};
  case Stage::Operands:
    break;
  }
  assumingUnreachable();
}

// plaininstr ::= keyword immediate*
// The flat path and the folded path both use this function. C points to the
// first immediate.
Expect<void> Converter::convertPlainInstr(Cursor &C, OpCode Code,
                                          uint32_t Offset,
                                          AST::InstrVec &Instrs) {
  // The binary loader tests the opcode before the immediates. Test the final
  // opcode again only if the immediates changed it, as select and ref.test
  // can.
  EXPECTED_TRY(checkInstrProposal(Code));
  EXPECTED_TRY(
      const auto Pos,
      dispatchPlainInstr(C, Code, Offset, Instrs).and_then(checkAppended));
  if (const auto Final = Instrs.getInstr(Pos).getOpCode(); Final != Code) {
    EXPECTED_TRY(checkInstrProposal(Final));
  }
  return {};
}

// Convert the immediates of the plain instruction Code with its category
// function, and append the instruction to Instrs. The result is the position
// of the appended record, as the append functions of Instrs give it.
Expect<uint32_t> Converter::dispatchPlainInstr(Cursor &C, OpCode Code,
                                               uint32_t Offset,
                                               AST::InstrVec &Instrs) {
  // A load, a store, or an atomic memory instruction takes a memarg.
  if (const auto Align = memOpNaturalAlign(Code)) {
    return convertMemLoadStoreOp(C, Code, *Align, Offset, Instrs);
  }
  switch (Code) {
  // --- select ---
  case OpCode::Select:
  case OpCode::Select_t:
    return convertSelectOp(C, Offset, Instrs);

  // --- Const ops ---
  case OpCode::I32__const:
  case OpCode::I64__const:
  case OpCode::F32__const:
  case OpCode::F64__const:
    return convertConstOp(C, Code, Offset, Instrs);

  // --- Variable ops ---
  case OpCode::Local__get:
  case OpCode::Local__set:
  case OpCode::Local__tee:
  case OpCode::Global__get:
  case OpCode::Global__set:
    return convertVarOp(C, Code, Offset, Instrs);

  // --- Branch ops ---
  case OpCode::Br:
  case OpCode::Br_if:
  case OpCode::Br_on_null:
  case OpCode::Br_on_non_null:
  case OpCode::Br_table:
    return convertBranchOp(C, Code, Offset, Instrs);

  // --- Call ops ---
  case OpCode::Call:
  case OpCode::Return_call:
  case OpCode::Call_indirect:
  case OpCode::Return_call_indirect:
  case OpCode::Call_ref:
  case OpCode::Return_call_ref:
    return convertCallOp(C, Code, Offset, Instrs);

  // --- Ref ops ---
  case OpCode::Ref__test:
  case OpCode::Ref__cast:
  case OpCode::Ref__null:
  case OpCode::Ref__func:
  case OpCode::Br_on_cast:
  case OpCode::Br_on_cast_fail:
    return convertRefOp(C, Code, Offset, Instrs);

  // --- Table ops ---
  case OpCode::Table__get:
  case OpCode::Table__set:
  case OpCode::Table__size:
  case OpCode::Table__grow:
  case OpCode::Table__fill:
  case OpCode::Table__copy:
  case OpCode::Table__init:
  case OpCode::Elem__drop:
    return convertTableOp(C, Code, Offset, Instrs);

  // --- Memory control ---
  case OpCode::Memory__size:
  case OpCode::Memory__grow:
  case OpCode::Memory__fill:
  case OpCode::Memory__copy:
  case OpCode::Memory__init:
  case OpCode::Data__drop:
    return convertMemControlOp(C, Code, Offset, Instrs);

  // --- GC ops ---
  case OpCode::Struct__new:
  case OpCode::Struct__new_default:
  case OpCode::Array__new:
  case OpCode::Array__new_default:
  case OpCode::Array__get:
  case OpCode::Array__get_s:
  case OpCode::Array__get_u:
  case OpCode::Array__set:
  case OpCode::Array__fill:
  case OpCode::Struct__get:
  case OpCode::Struct__get_s:
  case OpCode::Struct__get_u:
  case OpCode::Struct__set:
  case OpCode::Array__new_fixed:
  case OpCode::Array__new_elem:
  case OpCode::Array__new_data:
  case OpCode::Array__init_data:
  case OpCode::Array__init_elem:
  case OpCode::Array__copy:
    return convertGCOp(C, Code, Offset, Instrs);

  // --- throw tagidx ---
  case OpCode::Throw: {
    EXPECTED_TRY(auto Idx, takeIdx(C, SymbolTable::IndexSpace::Tag));
    return Instrs.appendIndex(Code, Idx, Offset);
  }

  // --- SIMD const ops ---
  case OpCode::V128__const:
  case OpCode::I8x16__shuffle:
    return convertSimdConstOp(C, Code, Offset, Instrs);

  // --- SIMD lane ops (extract/replace) ---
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
    return convertSimdLaneOp(C, Code, Offset, Instrs);

  // --- Default: no immediates ---
  default:
    return Instrs.append(Code, Offset);
  }
}

// select | select (result valtype+)
Expect<uint32_t> Converter::convertSelectOp(Cursor &C, uint32_t Offset,
                                            AST::InstrVec &Instrs) {
  std::vector<ValType> ResultTypes;
  // Consume consecutive (result ...) sexprs. A (result) with no type is
  // still a typed select. The validator then rejects the arity, as it does
  // for the binary form.
  bool HasResult = false;
  for (; sexprMatch(C, "result"sv); C.next()) {
    if (!HasResult) {
      // The (result ...) makes a typed select. Test its opcode before the
      // types, as the binary loader does.
      EXPECTED_TRY(checkInstrProposal(OpCode::Select_t));
    }
    HasResult = true;
    Cursor RC(C.node());
    RC.next(); // Skip the "result" keyword.
    EXPECTED_TRY(parseResultList(RC, ResultTypes));
  }
  if (!HasResult) {
    return Instrs.append(OpCode::Select, Offset);
  }
  return Instrs.appendSelectT(ResultTypes, Offset);
}

// i32.const i32 | i64.const i64 | f32.const f32 | f64.const f64
Expect<uint32_t> Converter::convertConstOp(Cursor &C, OpCode Code,
                                           uint32_t Offset,
                                           AST::InstrVec &Instrs) {
  if (!C.valid()) {
    return Unexpect(ErrCode::Value::WatUnexpectedToken);
  }
  auto Child = C.node();
  C.next();
  auto Type = nodeType(Child);
  if (Type == NodeType::Keyword) {
    if (nodeText(Child) == "nan:canonical"sv ||
        nodeText(Child) == "nan:arithmetic"sv) {
      return Unexpect(ErrCode::Value::WatUnexpectedToken);
    }
    return Unexpect(ErrCode::Value::WatUnknownOperator);
  }
  const bool IsFloat = Code == OpCode::F32__const || Code == OpCode::F64__const;
  if (Type != NodeType::U && Type != NodeType::S &&
      !(IsFloat && Type == NodeType::F)) {
    return Unexpect(ErrCode::Value::WatUnknownOperator);
  }

  const auto Text = nodeText(Child);
  switch (Code) {
  case OpCode::I32__const: {
    EXPECTED_TRY(auto Val, parseInt<uint32_t>(Text));
    return Instrs.appendNum(Code, ValVariant(Val), Offset);
  }
  case OpCode::I64__const: {
    EXPECTED_TRY(auto Val, parseInt<uint64_t>(Text));
    return Instrs.appendNum(Code, ValVariant(Val), Offset);
  }
  case OpCode::F32__const: {
    EXPECTED_TRY(auto Val, parseF32(Text));
    return Instrs.appendNum(Code, ValVariant(Val), Offset);
  }
  case OpCode::F64__const: {
    EXPECTED_TRY(auto Val, parseF64(Text));
    return Instrs.appendNum(Code, ValVariant(Val), Offset);
  }
  default:
    assumingUnreachable();
  }
}

// local.get localidx | local.set localidx | local.tee localidx
// global.get globalidx | global.set globalidx
Expect<uint32_t> Converter::convertVarOp(Cursor &C, OpCode Code,
                                         uint32_t Offset,
                                         AST::InstrVec &Instrs) {
  const auto Space =
      (Code == OpCode::Global__get || Code == OpCode::Global__set)
          ? SymbolTable::IndexSpace::Global
          : SymbolTable::IndexSpace::Local;
  EXPECTED_TRY(auto Idx, takeIdx(C, Space));
  if (Space == SymbolTable::IndexSpace::Local) {
    // The second index is the stack offset, which the validator writes.
    return Instrs.appendIndices(Code, Idx, 0, Offset);
  }
  return Instrs.appendIndex(Code, Idx, Offset);
}

// br labelidx | br_if labelidx | br_on_null labelidx | br_on_non_null labelidx
// br_table labelidx+ labelidx
Expect<uint32_t> Converter::convertBranchOp(Cursor &C, OpCode Code,
                                            uint32_t Offset,
                                            AST::InstrVec &Instrs) {
  switch (Code) {
  // br labelidx | br_if labelidx | br_on_null labelidx
  case OpCode::Br:
  case OpCode::Br_if:
  case OpCode::Br_on_null:
  case OpCode::Br_on_non_null: {
    EXPECTED_TRY(auto Idx, takeLabelIdx(C));
    return Instrs.appendJump(Code, Idx, Offset);
  }
  // br_table labelidx+
  case OpCode::Br_table: {
    std::vector<uint32_t> Labels;
    while (isIndexOrId(C.node())) {
      EXPECTED_TRY(auto Idx, takeLabelIdx(C));
      Labels.push_back(Idx);
    }
    // The grammar needs one label or more. The last label is the default
    // target, and the validator reads it from the end of the list.
    if (Labels.empty()) {
      return Unexpect(ErrCode::Value::WatUnexpectedToken);
    }
    return Instrs.appendBrTable(Labels, Offset);
  }
  default:
    assumingUnreachable();
  }
}

// call funcidx | return_call funcidx
// call_indirect tableidx? typeuse | return_call_indirect tableidx? typeuse
// call_ref typeidx | return_call_ref typeidx
Expect<uint32_t> Converter::convertCallOp(Cursor &C, OpCode Code,
                                          uint32_t Offset,
                                          AST::InstrVec &Instrs) {
  switch (Code) {
  case OpCode::Call:
  case OpCode::Return_call: {
    EXPECTED_TRY(auto Idx, takeIdx(C, SymbolTable::IndexSpace::Func));
    return Instrs.appendIndex(Code, Idx, Offset);
  }
  case OpCode::Call_indirect:
  case OpCode::Return_call_indirect: {
    // The binary format holds a zero byte for the table before the Reference
    // Types proposal. The text grammar then has no table index, so an
    // explicit 0 also needs the proposal.
    uint32_t TableIdx = 0;
    if (isIndexOrId(C.node())) {
      EXPECTED_TRY(needProposal(Proposal::ReferenceTypes,
                                ErrCode::Value::ZeroByteExpected));
      EXPECTED_TRY(TableIdx, takeIdx(C, SymbolTable::IndexSpace::Table));
    }
    EXPECTED_TRY(auto TypeIdx, resolveTypeUse(C, *CurMod, ParamIds::None));
    return Instrs.appendIndices(Code, TypeIdx, TableIdx, Offset);
  }
  case OpCode::Call_ref:
  case OpCode::Return_call_ref: {
    EXPECTED_TRY(auto Idx, takeTypeIdx(C));
    return Instrs.appendIndex(Code, Idx, Offset);
  }
  default:
    assumingUnreachable();
  }
}

// ref.test heaptype | ref.cast heaptype
// ref.null heaptype | ref.func funcidx | ref.i31
// br_on_cast labelidx reftype reftype
// br_on_cast_fail labelidx reftype reftype
Expect<uint32_t> Converter::convertRefOp(Cursor &C, OpCode Code,
                                         uint32_t Offset,
                                         AST::InstrVec &Instrs) {
  switch (Code) {
  // ref.test reftype | ref.cast reftype
  case OpCode::Ref__test:
  case OpCode::Ref__cast: {
    if (!C.valid()) {
      return Unexpect(ErrCode::Value::WatUnexpectedToken);
    }
    Node Imm = C.node();
    C.next();
    EXPECTED_TRY(auto VT, convertRefType(Imm));
    if (VT.getCode() != TypeCode::Ref) {
      Code = Code == OpCode::Ref__test ? OpCode::Ref__test_null
                                       : OpCode::Ref__cast_null;
    }
    return Instrs.appendValType(Code, VT, Offset);
  }
  // ref.null heaptype
  case OpCode::Ref__null: {
    if (!C.valid()) {
      return Unexpect(ErrCode::Value::WatUnexpectedToken);
    }
    Node Imm = C.node();
    C.next();
    EXPECTED_TRY(auto VT, convertHeapType(Imm));
    return Instrs.appendValType(Code, VT, Offset);
  }
  // ref.func funcidx
  case OpCode::Ref__func: {
    EXPECTED_TRY(auto FuncIdx, takeIdx(C, SymbolTable::IndexSpace::Func));
    return Instrs.appendIndex(Code, FuncIdx, Offset);
  }
  // br_on_cast labelidx reftype reftype
  // br_on_cast_fail labelidx reftype reftype
  case OpCode::Br_on_cast:
  case OpCode::Br_on_cast_fail: {
    EXPECTED_TRY(uint32_t LabelIdx, takeLabelIdx(C));

    if (!C.valid()) {
      return Unexpect(ErrCode::Value::WatUnexpectedToken);
    }
    EXPECTED_TRY(ValType RT1, convertRefType(C.node()));
    C.next();

    if (!C.valid()) {
      return Unexpect(ErrCode::Value::WatUnexpectedToken);
    }
    EXPECTED_TRY(ValType RT2, convertRefType(C.node()));
    C.next();

    return Instrs.appendBrCast(Code, LabelIdx, RT1, RT2, Offset);
  }
  default:
    assumingUnreachable();
  }
}

// table.get tableidx? | table.set tableidx? | table.size tableidx?
// table.grow tableidx? | table.fill tableidx?
// table.copy tableidx? tableidx? | table.init tableidx? elemidx
// elem.drop elemidx
Expect<uint32_t> Converter::convertTableOp(Cursor &C, OpCode Code,
                                           uint32_t Offset,
                                           AST::InstrVec &Instrs) {
  switch (Code) {
  // table.{get,set,size,grow,fill} tableidx?
  case OpCode::Table__get:
  case OpCode::Table__set:
  case OpCode::Table__size:
  case OpCode::Table__grow:
  case OpCode::Table__fill: {
    uint32_t TableIdx = 0;
    EXPECTED_TRY(takeOptIdx(C, SymbolTable::IndexSpace::Table, TableIdx));
    return Instrs.appendIndex(Code, TableIdx, Offset);
  }
  // table.copy (tableidx tableidx)?
  case OpCode::Table__copy: {
    EXPECTED_TRY(auto Idx, takeOptIdxPair(C, SymbolTable::IndexSpace::Table));
    const auto [DstIdx, SrcIdx] = Idx;
    return Instrs.appendIndices(Code, DstIdx, SrcIdx, Offset);
  }
  // table.init tableidx? elemidx
  case OpCode::Table__init: {
    EXPECTED_TRY(auto Idx, takeOptIdxThenIdx(C, SymbolTable::IndexSpace::Table,
                                             SymbolTable::IndexSpace::Elem));
    const auto [TableIdx, ElemIdx] = Idx;
    return Instrs.appendIndices(Code, TableIdx.value_or(0), ElemIdx, Offset);
  }
  // elem.drop elemidx
  case OpCode::Elem__drop: {
    EXPECTED_TRY(auto ElemIdx, takeIdx(C, SymbolTable::IndexSpace::Elem));
    return Instrs.appendIndex(Code, ElemIdx, Offset);
  }
  default:
    assumingUnreachable();
  }
}

// memory.size memidx? | memory.grow memidx? | memory.fill memidx?
// memory.copy memidx? memidx? | memory.init memidx? dataidx
// data.drop dataidx
Expect<uint32_t> Converter::convertMemControlOp(Cursor &C, OpCode Code,
                                                uint32_t Offset,
                                                AST::InstrVec &Instrs) {
  switch (Code) {
  // memory.{size,grow,fill} memidx?
  case OpCode::Memory__size:
  case OpCode::Memory__grow:
  case OpCode::Memory__fill: {
    uint32_t MemIdx = 0;
    if (isIndexOrId(C.node())) {
      EXPECTED_TRY(checkMemIdxProposal());
      EXPECTED_TRY(MemIdx, takeIdx(C, SymbolTable::IndexSpace::Memory));
    }
    return Instrs.appendIndex(Code, MemIdx, Offset);
  }
  // memory.copy (memidx memidx)?
  case OpCode::Memory__copy: {
    if (isIndexOrId(C.node())) {
      EXPECTED_TRY(checkMemIdxProposal());
    }
    EXPECTED_TRY(auto Idx, takeOptIdxPair(C, SymbolTable::IndexSpace::Memory));
    const auto [MemIdx0, MemIdx1] = Idx;
    return Instrs.appendIndices(Code, MemIdx0, MemIdx1, Offset);
  }
  // memory.init memidx? dataidx
  case OpCode::Memory__init: {
    EXPECTED_TRY(auto Idx, takeOptIdxThenIdx(C, SymbolTable::IndexSpace::Memory,
                                             SymbolTable::IndexSpace::Data));
    const auto [MemIdx, DataIdx] = Idx;
    if (MemIdx) {
      EXPECTED_TRY(checkMemIdxProposal());
    }
    return Instrs.appendIndices(Code, MemIdx.value_or(0), DataIdx, Offset);
  }
  // data.drop dataidx
  case OpCode::Data__drop: {
    EXPECTED_TRY(auto DataIdx, takeIdx(C, SymbolTable::IndexSpace::Data));
    return Instrs.appendIndex(Code, DataIdx, Offset);
  }
  default:
    assumingUnreachable();
  }
}

// struct.new typeidx | struct.new_default typeidx
// struct.get typeidx fieldidx | struct.set typeidx fieldidx
// array.new typeidx | array.new_default typeidx | array.new_fixed typeidx u32
// array.new_elem typeidx elemidx | array.new_data typeidx dataidx
// array.init_elem typeidx elemidx | array.init_data typeidx dataidx
// array.get typeidx | array.set typeidx | array.fill typeidx
// array.copy typeidx typeidx
Expect<uint32_t> Converter::convertGCOp(Cursor &C, OpCode Code, uint32_t Offset,
                                        AST::InstrVec &Instrs) {
  switch (Code) {
  // {struct,array}.{new,new_default,get,get_s,get_u,set,fill} typeidx
  case OpCode::Struct__new:
  case OpCode::Struct__new_default:
  case OpCode::Array__new:
  case OpCode::Array__new_default:
  case OpCode::Array__get:
  case OpCode::Array__get_s:
  case OpCode::Array__get_u:
  case OpCode::Array__set:
  case OpCode::Array__fill: {
    EXPECTED_TRY(auto Idx, takeTypeIdx(C));
    return Instrs.appendIndex(Code, Idx, Offset);
  }
  // struct.get{_s,_u} typeidx fieldidx | struct.set typeidx fieldidx
  case OpCode::Struct__get:
  case OpCode::Struct__get_s:
  case OpCode::Struct__get_u:
  case OpCode::Struct__set: {
    EXPECTED_TRY(auto TypeIdx, takeTypeIdx(C));
    Node Imm1 = C.node();
    C.next();
    EXPECTED_TRY(expectIndexOrId(Imm1));
    EXPECTED_TRY(auto FieldIdx, Syms.resolveField(TypeIdx, nodeText(Imm1)));
    return Instrs.appendIndices(Code, TypeIdx, FieldIdx, Offset);
  }
  // array.new_fixed typeidx u32
  case OpCode::Array__new_fixed: {
    EXPECTED_TRY(auto TypeIdx, takeTypeIdx(C));
    Node Imm1 = C.node();
    C.next();
    if (auto Type = nodeType(Imm1); Type != NodeType::U) {
      return Unexpect(ErrCode::Value::WatUnexpectedToken);
    }
    EXPECTED_TRY(auto Count, parseUint32(nodeText(Imm1)));
    return Instrs.appendIndices(Code, TypeIdx, Count, Offset);
  }
  // array.new_elem typeidx elemidx | array.init_elem typeidx elemidx
  case OpCode::Array__new_elem:
  case OpCode::Array__init_elem: {
    EXPECTED_TRY(auto TypeIdx, takeTypeIdx(C));
    EXPECTED_TRY(auto ElemIdx, takeIdx(C, SymbolTable::IndexSpace::Elem));
    return Instrs.appendIndices(Code, TypeIdx, ElemIdx, Offset);
  }
  // array.new_data typeidx dataidx | array.init_data typeidx dataidx
  case OpCode::Array__new_data:
  case OpCode::Array__init_data: {
    EXPECTED_TRY(auto TypeIdx, takeTypeIdx(C));
    EXPECTED_TRY(auto DataIdx, takeIdx(C, SymbolTable::IndexSpace::Data));
    return Instrs.appendIndices(Code, TypeIdx, DataIdx, Offset);
  }
  // array.copy typeidx typeidx
  case OpCode::Array__copy: {
    EXPECTED_TRY(auto DstTypeIdx, takeTypeIdx(C));
    EXPECTED_TRY(auto SrcTypeIdx, takeTypeIdx(C));
    return Instrs.appendIndices(Code, DstTypeIdx, SrcTypeIdx, Offset);
  }
  default:
    assumingUnreachable();
  }
}

// v128.const shape lane+ | i8x16.shuffle laneidx{16}
Expect<uint32_t> Converter::convertSimdConstOp(Cursor &C, OpCode Code,
                                               uint32_t Offset,
                                               AST::InstrVec &Instrs) {
  switch (Code) {
  // v128.const shape lane+
  case OpCode::V128__const: {
    // The first immediate is the shape keyword, such as i8x16 or i16x8.
    Node ShapeNode = C.node();
    C.next();
    if (auto Type = nodeType(ShapeNode); Type != NodeType::Keyword) {
      return Unexpect(ErrCode::Value::WatUnexpectedToken);
    }
    const auto FoundShape = simdShapeOf(nodeText(ShapeNode));
    if (!FoundShape) {
      return Unexpect(ErrCode::Value::WatUnexpectedToken);
    }
    const auto Shape = *FoundShape;
    const auto Lanes = simdShapeLanes(Shape);

    // The immediates that come after are the lane values. A shape has 16
    // lanes or fewer.
    std::array<std::string_view, 16> Lexemes;
    for (uint32_t I = 0; I < Lanes; ++I) {
      if (!C.valid()) {
        return Unexpect(ErrCode::Value::WatWrongLaneCount);
      }
      Node Imm = C.node();
      C.next();
      auto CType = nodeType(Imm);
      if (CType != NodeType::U && CType != NodeType::S &&
          CType != NodeType::F) {
        return Unexpect(ErrCode::Value::WatUnknownOperator);
      }
      Lexemes[I] = nodeText(Imm);
    }
    if (C.valid()) {
      if (auto Type = nodeType(C.node());
          Type == NodeType::U || Type == NodeType::S || Type == NodeType::F) {
        return Unexpect(ErrCode::Value::WatWrongLaneCount);
      } else if (Type != NodeType::Sexpr && Type != NodeType::Keyword) {
        return Unexpect(ErrCode::Value::WatUnexpectedToken);
      }
    }

    uint128_t Val{};
    for (uint32_t I = 0; I < Lanes; ++I) {
      EXPECTED_TRY(setSimdLane(Val, Shape, I, Lexemes[I]));
    }

    return Instrs.appendNum(Code, ValVariant(Val), Offset);
  }

  // i8x16.shuffle laneidx{16}
  case OpCode::I8x16__shuffle: {
    uint128_t Val{};
    // A lane index is an unsigned integer. A signed or a float token is not a
    // lane index. A sexpr or a keyword ends the lane indices too early.
    constexpr uint32_t Lanes = simdShapeLanes(SimdShape::I8x16);
    for (uint32_t Idx = 0; Idx < Lanes; ++Idx) {
      if (!C.valid()) {
        return Unexpect(ErrCode::Value::WatWrongLaneIndexCount);
      }
      Node Imm = C.node();
      if (auto ImmType = nodeType(Imm);
          ImmType == NodeType::F || ImmType == NodeType::S) {
        return Unexpect(ErrCode::Value::WatUnexpectedToken);
      } else if (ImmType == NodeType::Sexpr || ImmType == NodeType::Keyword) {
        return Unexpect(ErrCode::Value::WatWrongLaneIndexCount);
      } else if (ImmType != NodeType::U) {
        return Unexpect(ErrCode::Value::WatUnexpectedToken);
      }
      C.next();
      // A lane index selects a lane of the two operand vectors.
      EXPECTED_TRY(auto LaneIdx, parseLaneIdx(nodeText(Imm)));
      setV128Lane(Val, Idx, LaneIdx);
    }
    if (C.valid()) {
      // Examine the input for extra lane indices after the first 16.
      if (auto Type = nodeType(C.node()); Type == NodeType::U) {
        return Unexpect(ErrCode::Value::WatWrongLaneIndexCount);
      } else if (Type != NodeType::Sexpr && Type != NodeType::Keyword) {
        return Unexpect(ErrCode::Value::WatUnexpectedToken);
      }
    }
    return Instrs.appendNum(Code, ValVariant(Val), Offset);
  }

  default:
    assumingUnreachable();
  }
}

// {i32,i64,f32,f64}.{load,store}* memidx? align=u? offset=u?
// v128.{load,store}*_lane memidx? align=u? offset=u? laneidx
// Align is the natural alignment of the instruction, which applies when the
// text has no align=u.
Expect<uint32_t> Converter::convertMemLoadStoreOp(Cursor &C, OpCode Code,
                                                  uint32_t Align,
                                                  uint32_t Offset,
                                                  AST::InstrVec &Instrs) {
  uint32_t MemIdx = 0;
  uint64_t MemOffset = 0;
  uint8_t Lane = 0;

  constexpr auto OffsetPrefix = "offset="sv;
  constexpr auto AlignPrefix = "align="sv;

  // Collect the immediates: memidx?, offset=N?, align=N?, and laneidx?
  // For a lane load or store, a first U token is the memory index only if a
  // lane index comes after the memarg. Otherwise, it is the lane index.
  std::string_view MemIdxOrLane;
  bool HasMemIdx = false;
  Node Imm = C.node();
  if (isIndexOrId(Imm)) {
    C.next();
    if (isSimdLaneMemOp(Code) && nodeType(Imm) == NodeType::U) {
      MemIdxOrLane = nodeText(Imm);
    } else {
      HasMemIdx = true;
      EXPECTED_TRY(
          MemIdx, Syms.resolve(SymbolTable::IndexSpace::Memory, nodeText(Imm)));
    }
    Imm = C.node();
  }
  // If Imm is the memarg keyword with the prefix Prefix, take it and give the
  // text of its value.
  const auto TakeMemArg =
      [&](std::string_view Prefix) -> std::optional<std::string_view> {
    if (nodeType(Imm) != NodeType::Keyword) {
      return std::nullopt;
    }
    auto Text = nodeText(Imm);
    if (!startsWith(Text, Prefix)) {
      return std::nullopt;
    }
    C.next();
    Imm = C.node();
    return Text.substr(Prefix.size());
  };
  bool HasMemArg = false;
  if (const auto Value = TakeMemArg(OffsetPrefix)) {
    HasMemArg = true;
    EXPECTED_TRY(MemOffset, parseMemArgNum(*Value));
    if (!Conf.hasProposal(Proposal::Memory64) &&
        MemOffset > std::numeric_limits<uint32_t>::max()) {
      return Unexpect(ErrCode::Value::WatI32Constant);
    }
  }
  if (const auto Value = TakeMemArg(AlignPrefix)) {
    HasMemArg = true;
    EXPECTED_TRY(Align, parseAlign(*Value));
  }
  if (isSimdLaneMemOp(Code)) {
    if (isIndexOrId(Imm)) {
      // The lane index comes after the memarg, so the first number is the
      // memory index.
      C.next();
      if (!MemIdxOrLane.empty()) {
        HasMemIdx = true;
        EXPECTED_TRY(MemIdx, Syms.resolve(SymbolTable::IndexSpace::Memory,
                                          MemIdxOrLane));
      }
      EXPECTED_TRY(Lane, parseLaneIdx(nodeText(Imm)));
    } else if (MemIdxOrLane.empty() || HasMemArg) {
      // The lane index is missing. A number before the memarg is the memory
      // index, and it cannot be the lane index.
      return Unexpect(ErrCode::Value::WatUnexpectedToken);
    } else {
      EXPECTED_TRY(Lane, parseLaneIdx(MemIdxOrLane));
    }
  }

  // The binary format holds the memory index in the memarg flags only with
  // the Multiple Memories proposal. Before the proposal, the text grammar has
  // no memory index, so an explicit 0 also needs the proposal.
  if (HasMemIdx) {
    EXPECTED_TRY(needProposal(Proposal::MultiMemories,
                              ErrCode::Value::MalformedMemoryOpFlags));
  }
  if (isSimdLaneMemOp(Code)) {
    return Instrs.appendMemoryLane(Code, MemIdx, Align, MemOffset, Lane,
                                   Offset);
  }
  return Instrs.appendMemory(Code, MemIdx, Align, MemOffset, Offset);
}

// {i8x16,i16x8,...}.{extract_lane,replace_lane} laneidx
Expect<uint32_t> Converter::convertSimdLaneOp(Cursor &C, OpCode Code,
                                              uint32_t Offset,
                                              AST::InstrVec &Instrs) {
  Node Imm = C.node();
  C.next();
  if (nodeType(Imm) != NodeType::U) {
    return Unexpect(ErrCode::Value::WatUnexpectedToken);
  }
  EXPECTED_TRY(auto Lane, parseLaneIdx(nodeText(Imm)));
  return Instrs.appendLane(Code, Lane, Offset);
}

// blocktype ::= (type typeidx)? (param valtype*)* (result valtype*)*
// For a flat instruction, this function consumes the type annotation sexprs
// from the position of the cursor.
Expect<BlockType> Converter::parseBlockType(Cursor &C) {
  BlockType BType;
  if (auto Idx = takeImplicitTypeUse(C)) {
    // collectImplicitTypes made the function type of the block type.
    BType.setData(*Idx);
    EXPECTED_TRY(
        needProposal(Proposal::MultiValue, ErrCode::Value::MalformedValType));
    return BType;
  }
  // A block parameter has no id.
  EXPECTED_TRY(auto Use, parseTypeUseClauses(C, ParamIds::None));
  auto &BlockFT = Use.Inline;

  if (Use.TypeIdx) {
    // The type must be a function type, and an inline type must be equal to
    // it. A new type is never necessary here.
    EXPECTED_TRY(
        checkTypeUseIdx(*CurMod, *Use.TypeIdx, Use.hasInlineTypes(), BlockFT));
    BType.setData(*Use.TypeIdx);
  } else if (BlockFT.getParamTypes().empty() &&
             BlockFT.getReturnTypes().size() <= 1) {
    if (BlockFT.getReturnTypes().size() == 1) {
      BType.setData(BlockFT.getReturnTypes()[0]);
    } else {
      BType.setEmpty();
    }
    return BType;
  } else {
    // The block has parameters, or it has more than one result. Make a
    // function type.
    BType.setData(findOrCreateFuncType(std::move(BlockFT), *CurMod));
  }
  // The binary format holds a type index in a block type only with the
  // Multi-value proposal.
  EXPECTED_TRY(
      needProposal(Proposal::MultiValue, ErrCode::Value::MalformedValType));
  return BType;
}

} // namespace WAT
} // namespace WasmEdge
