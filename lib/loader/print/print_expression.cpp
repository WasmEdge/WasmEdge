// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "loader/print.h"

#include "common/spdlog.h"

#include <iterator>

using namespace std::literals;

namespace WasmEdge {
namespace Loader {

// Print expression. See "include/loader/print.h".
void Printer::printExpression(const AST::Expression &Expr, bool IsBody) {
  // Expression: instr*, without the End at its end. A function body has one
  // instruction on each line, and a constant expression is on one line.
  if (IsFolded) {
    printFoldedExpression(Expr, IsBody);
    return;
  }
  const auto Instrs = Expr.getInstrs();
  size_t Count = Instrs.size();
  if (Count > 0 && Instrs[Count - 1].getOpCode() == OpCode::End) {
    Count--;
  }
  const uint32_t BaseIndent = Indent;
  for (size_t I = 0; I < Count; I++) {
    const auto &Instr = Instrs[I];
    const OpCode Code = Instr.getOpCode();
    if (!IsBody) {
      Out += ' ';
      printInstruction(Instr);
      continue;
    }

    // An else and an end are at the indentation of the block they belong to.
    if ((Code == OpCode::Else || Code == OpCode::End) && Indent > BaseIndent) {
      Indent--;
    }
    startLine();
    printInstruction(Instr);
    switch (Code) {
    case OpCode::Block:
    case OpCode::Loop:
    case OpCode::If:
    case OpCode::Try_table:
      openLabel();
      Indent++;
      break;
    case OpCode::Else:
      Indent++;
      break;
    case OpCode::End:
      if (LabelDepth > 0) {
        LabelDepth--;
      }
      break;
    default:
      break;
    }
  }
  Indent = BaseIndent;
}

// Print wrapped expression. See "include/loader/print.h".
void Printer::printWrappedExpr(const AST::Expression &Expr,
                               std::string_view Keyword) {
  // One instruction is the folded form of itself: (instr). Any other count
  // of instructions needs the clause: (keyword instr*).
  const auto Instrs = Expr.getInstrs();
  if (Instrs.size() == 2 && Instrs[1].getOpCode() == OpCode::End) {
    Out += " ("sv;
    printInstruction(Instrs[0]);
    Out += ')';
    return;
  }
  fmt::format_to(std::back_inserter(Out), " ({}"sv, Keyword);
  printExpression(Expr);
  Out += ')';
}

// Print label index. See "include/loader/print.h".
void Printer::printLabel(uint32_t Idx) {
  // The label of the function body itself has no identifier and no depth.
  if (IsInBody && IsNameUnnamed && Idx < LabelDepth) {
    fmt::format_to(std::back_inserter(Out), " $#label{}"sv,
                   LabelDepth - Idx - 1);
    return;
  }
  fmt::format_to(std::back_inserter(Out), " {}"sv, Idx);
  if (IsInBody && Idx < LabelDepth) {
    fmt::format_to(std::back_inserter(Out), " (;@{};)"sv, LabelDepth - Idx);
  }
}

// Open label of block instruction. See "include/loader/print.h".
void Printer::openLabel() {
  // A block out of a function body, in a constant expression, has no label
  // comment, because the expression is on one line.
  if (!IsInBody) {
    return;
  }
  LabelDepth++;
  if (!IsNameUnnamed) {
    fmt::format_to(std::back_inserter(Out), " ;; label = @{}"sv, LabelDepth);
  }
}

} // namespace Loader
} // namespace WasmEdge
