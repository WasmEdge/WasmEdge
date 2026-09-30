// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "loader/serialize.h"

#include <cstdint>
#include <gtest/gtest.h>
#include <vector>

namespace {

WasmEdge::Loader::Serializer Ser;

WasmEdge::AST::CodeSection createCodeSec(WasmEdge::AST::Expression Expr) {
  WasmEdge::AST::CodeSection CodeSec;
  WasmEdge::AST::CodeSegment CodeSeg;
  CodeSeg.getExpr() = Expr;
  CodeSec.getContent().push_back(CodeSeg);
  return CodeSec;
}

TEST(SerializeExpressionTest, SerializeExpression) {
  std::vector<uint8_t> Expected;
  std::vector<uint8_t> Output;
  WasmEdge::AST::Expression Expr;

  // 1. Test serialize expression.
  //
  //   1.  Serialize expression with only end operation.
  //   2.  Serialize expression with instructions.

  Expr.getInstrs() = {};
  Expr.getInstrs().append(WasmEdge::OpCode::End);
  Output = {};
  Ser.serializeSection(createCodeSec(Expr), Output);
  Expected = {
      0x0AU, // Code section
      0x04U, // Content size = 4
      0x01U, // Vector length = 1
      0x02U, // Code segment size = 2
      0x00U, // Local vec(0)
      0x0BU  // Expression: OpCode End.
  };
  EXPECT_EQ(Output, Expected);

  Expr.getInstrs() = {};
  Expr.getInstrs().append(WasmEdge::OpCode::I32__eqz);
  Expr.getInstrs().append(WasmEdge::OpCode::I32__eq);
  Expr.getInstrs().append(WasmEdge::OpCode::I32__ne);
  Expr.getInstrs().append(WasmEdge::OpCode::End);
  Output = {};
  Ser.serializeSection(createCodeSec(Expr), Output);
  Expected = {
      0x0AU,               // Code section
      0x07U,               // Content size = 7
      0x01U,               // Vector length = 1
      0x05U,               // Code segment size = 5
      0x00U,               // Local vec(0)
      0x45U, 0x46U, 0x47U, // Valid OpCodes.
      0x0BU                // OpCode End.
  };
  EXPECT_EQ(Output, Expected);
}
} // namespace
