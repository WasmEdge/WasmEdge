// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/spec/vmcontext.cpp - VM contexts for spec tests -----===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the SpecTest contexts that the runners on a VM share.
///
//===----------------------------------------------------------------------===//

#include "vmcontext.h"

#ifdef WASMEDGE_USE_LLVM
#include "common/defines.h"
#include "common/filesystem.h"
#include "executor/executor.h"
#include "loader/loader.h"
#include "validator/validator.h"
#include "llvm/codegen.h"
#include "llvm/compiler.h"

#include <gtest/gtest.h>

#include <utility>
#endif

namespace WasmEdge {

#ifdef WASMEDGE_USE_LLVM
SpecTestAOTContext::SpecTestAOTContext(const Configure &Conf)
    : WAST::VMContext(Conf), CompileConf(Conf) {}

Expect<SpecTest::WasmUnit>
SpecTestAOTContext::parse(std::string_view Source, WAST::ModuleType Type,
                          const Configure &Conf,
                          Span<const WAT::TextPlace> Places) {
  // A buffer or an inline text has no compilation step.
  if (Type != WAST::ModuleType::BinaryFile &&
      Type != WAST::ModuleType::TextFile) {
    return WAST::VMContext::parse(Source, Type, Conf, Places);
  }
  EXPECTED_TRY(auto Unit, compile(std::string(Source), Type));
  if (Unit) {
    return std::move(*Unit);
  }
  // Parse a file that the loader or the validator rejects again, so that the
  // error comes in its phase.
  return WAST::VMContext::parse(Source, Type, Conf, Places);
}

Expect<std::optional<SpecTest::WasmUnit>>
SpecTestAOTContext::compile(const std::string &FileName,
                            WAST::ModuleType Type) {
  using namespace std::literals;
  // The script gives the format, so the loader finds a text only in a text
  // file. A text that it does not find fails here, and the caller parses it.
  Configure LoadConf(CompileConf);
  LoadConf.setEnableWAT(Type == WAST::ModuleType::TextFile);
  WasmEdge::Loader::Loader Loader(LoadConf);
  WasmEdge::Validator::Validator ValidatorEngine(CompileConf);
  auto Data = Loader.loadFile(u8path(FileName));
  if (!Data) {
    return std::nullopt;
  }
  auto Input = Loader.parseCompileInput(*Data);
  if (!Input) {
    return std::nullopt;
  }
  auto &Module = Input->Module;
  if (!ValidatorEngine.validate(*Module)) {
    return std::nullopt;
  }
  // The code generator embeds the binary format of the module.
  EXPECTED_TRY(auto Code, Loader.compileBinary(*Input));
  WasmEdge::LLVM::Compiler Compiler(CompileConf);
  WasmEdge::LLVM::CodeGen CodeGen(CompileConf);
  const bool IsNative = CompileConf.getCompilerConfigure().getOutputFormat() ==
                        CompilerConfigure::OutputFormat::Native;
  auto Path = u8path(FileName);
  Path.replace_extension(u8path(
      IsNative ? std::string_view(WASMEDGE_LIB_EXTENSION) : ".aot.wasm"sv));
  EXPECTED_TRY(
      auto Compiled,
      Compiler.compile(*Module, WasmEdge::LLVM::Compiler::Consumer::CodeGen));
  EXPECTED_TRY(CodeGen.codegen(Code, std::move(Compiled), Path));
  WasmEdge::Loader::Loader Ld(CompileConf,
                              &WasmEdge::Executor::Executor::Intrinsics);
  EXPECTED_TRY(auto ASTMod, Ld.parseModule(Path));
  const auto &Codes = ASTMod->getCodeSection().getContent();
  EXPECT_TRUE(Codes.empty() || Codes.front().getSymbol() != false)
      << FileName << " did not load as compiled code";
  return SpecTest::WasmUnit(std::move(ASTMod));
}
#endif

void setVMCallbacks(SpecTest &S, const Configure &Conf) {
  WAST::setCallbacks<WAST::VMContext>(S, Conf);
}

#ifdef WASMEDGE_USE_LLVM
void setAOTCallbacks(SpecTest &S, const Configure &Conf) {
  WAST::setCallbacks<SpecTestAOTContext>(S, Conf);
}
#endif

} // namespace WasmEdge
