// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/common/irdump.h - LLVM IR of a module ---------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains a function that gives the LLVM IR of a compiled module.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "workdir.h"

#include "common/configure.h"
#include "common/span.h"
#include "common/types.h"
#include "loader/loader.h"
#include "validator/validator.h"
#include "llvm/compiler.h"
#include "llvm/jit.h"

#include <fstream>
#include <iterator>
#include <string>
#include <utility>

namespace WasmEdge {

/// Compile `Wasm` with `Conf` for the JIT. Gives the IR after the optimization,
/// or an empty string after a failure.
inline std::string compileToIR(Configure Conf, Span<const Byte> Wasm) {
  Conf.getCompilerConfigure().setDumpIR(true);
  auto Mod = Loader::Loader(Conf).parseModule(Wasm);
  if (!Mod || !Validator::Validator(Conf).validate(**Mod)) {
    return {};
  }
  auto Data =
      LLVM::Compiler(Conf).compile(**Mod, LLVM::Compiler::Consumer::JIT);
  const ScopedWorkDir Dir("irdump");
  if (!Data || !LLVM::JIT(Conf).load(std::move(*Data))) {
    return {};
  }
  std::ifstream In(Dir.get() / "wasm-jit.ll");
  return {std::istreambuf_iterator<char>(In), std::istreambuf_iterator<char>()};
}

} // namespace WasmEdge
