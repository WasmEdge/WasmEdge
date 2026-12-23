// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/llvm/codegen.h - Code Generator class definition ---------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file defines the CodeGen class.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "ast/component/component.h"
#include "ast/module.h"
#include "common/configure.h"
#include "common/errcode.h"
#include "common/filesystem.h"
#include "common/span.h"
#include "llvm/data.h"

#include <mutex>
#include <vector>

namespace WasmEdge::LLVM {

/// Compiling LLVM Module into loadable executable binary.
class CodeGen {
public:
  CodeGen(const Configure &Conf) noexcept : Conf(Conf) {}
  Expect<void> codegen(Span<const Byte> WasmData, Data D,
                       std::filesystem::path OutputPath) noexcept;
  /// Write the component with the AOT section of every core module. Comp is
  /// parsed from WasmData, and D is the output of Compiler::compile for it.
  Expect<void> codegen(Span<const Byte> WasmData,
                       const AST::Component::Component &Comp,
                       std::vector<Data> D,
                       std::filesystem::path OutputPath) noexcept;

  /// Whether Configure selects the native linker instead of lld. Compiler
  /// records this choice in the Data that codegen links.
  static bool usesNativeLinker(const Configure &Conf) noexcept;

private:
  const Configure Conf;
};

} // namespace WasmEdge::LLVM
