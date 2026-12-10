// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "loader/print.h"

#include "common/errinfo.h"

#include <algorithm>

using namespace std::literals;

namespace WasmEdge {
namespace Loader {

// Print table segment. See "include/loader/print.h".
void Printer::printSegment(const AST::TableSegment &Seg, uint32_t Idx) {
  // Table segment: (table id tabletype expr?).
  startLine();
  Out += "(table"sv;
  printId(IndexSpace::Table, Idx);
  Out += ' ';
  printType(Seg.getTableType());
  printExpression(Seg.getExpr());
  Out += ')';
}

// Print global segment. See "include/loader/print.h".
void Printer::printSegment(const AST::GlobalSegment &Seg, uint32_t Idx) {
  // Global segment: (global id globaltype expr).
  startLine();
  Out += "(global"sv;
  printId(IndexSpace::Global, Idx);
  Out += ' ';
  printType(Seg.getGlobalType());
  printExpression(Seg.getExpr());
  Out += ')';
}

// Print element segment. See "include/loader/print.h".
void Printer::printSegment(const AST::ElementSegment &Seg, uint32_t Idx) {
  // Element segment: (elem id elemlist) | (elem id declare elemlist)
  //                 |(elem id (table tableidx)? offset elemlist)
  startLine();
  Out += "(elem"sv;
  printId(IndexSpace::Elem, Idx);
  switch (Seg.getMode()) {
  case AST::ElementSegment::ElemMode::Active:
    if (Seg.getIdx() != 0) {
      Out += " (table "sv;
      printIndex(IndexSpace::Table, Seg.getIdx());
      Out += ')';
    }
    printWrappedExpr(Seg.getExpr(), "offset"sv);
    break;
  case AST::ElementSegment::ElemMode::Declarative:
    Out += " declare"sv;
    break;
  default:
    break;
  }

  // Element list: func funcidx* | reftype elemexpr*. The func form holds
  // only ref.func items of the type (ref func), as the serializer encodes it.
  const auto InitExprs = Seg.getInitExprs();
  const bool IsFuncList =
      Seg.getRefType() == ValType(TypeCode::Ref, TypeCode::FuncRef) &&
      std::all_of(InitExprs.begin(), InitExprs.end(), [](const auto &Expr) {
        const auto Instrs = Expr.getInstrs();
        return Instrs.size() == 2 &&
               Instrs[0].getOpCode() == OpCode::Ref__func &&
               Instrs[1].getOpCode() == OpCode::End;
      });
  if (IsFuncList) {
    Out += " func"sv;
    for (const auto &Expr : InitExprs) {
      Out += ' ';
      printIndex(IndexSpace::Func, Expr.getInstrs()[0].getTargetIndex());
    }
  } else {
    Out += ' ';
    printRefType(Seg.getRefType());
    for (const auto &Expr : InitExprs) {
      printWrappedExpr(Expr, "item"sv);
    }
  }
  Out += ')';
}

// Print code segment. See "include/loader/print.h".
Expect<void> Printer::printSegment(const AST::CodeSegment &Seg, uint32_t Idx) {
  // Code segment: (func id typeuse local* instr*).
  const auto Funcs = CurMod->getFunctionSection().getContent();
  const uint32_t DefIdx =
      Idx - ImportCounts[static_cast<size_t>(ExternalType::Function)];
  startLine();
  Out += "(func"sv;
  printId(IndexSpace::Func, Idx);
  if (auto It = LocalNames.find(Idx); It != LocalNames.end()) {
    CurLocalNames = &It->second;
  }

  // Type use, with the names of the parameters.
  uint32_t LocalIdx = 0;
  if (DefIdx < Funcs.size()) {
    printTypeUse(Funcs[DefIdx], true, CurLocalNames);
    if (const auto *FuncType = getFuncType(Funcs[DefIdx])) {
      LocalIdx = static_cast<uint32_t>(FuncType->getParamTypes().size());
    }
  }

  // Locals: the text has one token for each local.
  uint64_t LocalCnt = 0;
  for (const auto &Locals : Seg.getLocals()) {
    LocalCnt += Locals.first;
  }
  if (LocalCnt > MaxLocals) {
    spdlog::error(ErrCode::Value::TooManyLocals);
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Seg_Code));
    CurLocalNames = nullptr;
    return Unexpect(ErrCode::Value::TooManyLocals);
  }
  Indent++;
  if (LocalCnt > 0) {
    // Each clause starts with a space, so the line starts one space short.
    startLine();
    Out.pop_back();
    bool IsOpen = false;
    for (const auto &Locals : Seg.getLocals()) {
      for (uint32_t I = 0; I < Locals.first; I++) {
        printParam("local"sv, Locals.second, getName(CurLocalNames, LocalIdx++),
                   IsOpen);
      }
    }
    if (IsOpen) {
      Out += ')';
    }
  }

  // Body: one instruction on each line.
  const size_t BodySize = Out.size();
  IsInBody = true;
  LabelDepth = 0;
  printExpression(Seg.getExpr(), true);
  IsInBody = false;
  Indent--;
  if (LocalCnt > 0 || Out.size() != BodySize) {
    startLine();
  }
  Out += ')';
  CurLocalNames = nullptr;
  return {};
}

// Print data segment. See "include/loader/print.h".
void Printer::printSegment(const AST::DataSegment &Seg, uint32_t Idx) {
  // Data segment: (data id datastring)
  //              |(data id (memory memidx)? offset datastring)
  startLine();
  Out += "(data"sv;
  printId(IndexSpace::Data, Idx);
  if (Seg.getMode() == AST::DataSegment::DataMode::Active) {
    if (Seg.getIdx() != 0) {
      Out += " (memory "sv;
      printIndex(IndexSpace::Memory, Seg.getIdx());
      Out += ')';
    }
    printWrappedExpr(Seg.getExpr(), "offset"sv);
  }
  Out += ' ';
  printString(Seg.getData());
  Out += ')';
}

} // namespace Loader
} // namespace WasmEdge
