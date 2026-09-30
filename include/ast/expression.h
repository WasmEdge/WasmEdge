// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/ast/expression.h - Expression class definition -----------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the declaration of the Expression node class, which is
/// the expression node in the AST.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "ast/instruction.h"

namespace WasmEdge {
namespace AST {

/// AST Expression node.
class Expression {
public:
  /// Getter for instructions vector.
  const InstrBuf &getInstrs() const noexcept { return Instrs; }
  InstrBuf &getInstrs() noexcept { return Instrs; }

private:
  /// \name Data of Expression.
  /// @{
  InstrBuf Instrs;
  /// @}
};

} // namespace AST
} // namespace WasmEdge
