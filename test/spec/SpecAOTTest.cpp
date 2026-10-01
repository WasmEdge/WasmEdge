// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/spec/SpecAOTTest.cpp - Spec tests -------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains tests of Wasm test suites extracted by wast2json.
/// Test Suites: https://github.com/WebAssembly/spec/tree/master/test/core
/// wast2json: https://webassembly.github.io/wabt/doc/wast2json.1.html
///
//===----------------------------------------------------------------------===//

#include "common/defines.h"
#include "common/filesystem.h"
#include "common/spdlog.h"
#include "executor/executor.h"
#include "loader/loader.h"
#include "validator/validator.h"
#include "vm/vm.h"
#include "llvm/codegen.h"
#include "llvm/compiler.h"
#include "llvm/jit.h"

#include "hostfunc.h"
#include "spectest.h"
#include "vmcallback.h"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using namespace std::literals;
using namespace WasmEdge;
static SpecTest T(u8path("testSuites"sv));

// Parameterized testing class.
class NativeCoreTest : public testing::TestWithParam<std::string> {};
class CustomWasmCoreTest : public testing::TestWithParam<std::string> {};

// Compile the module file FileName with the AOT compiler into the file with
// the extension Ext, and load that file. Conf loads the module, and
// CompileConf compiles it. The result is std::nullopt if the loader or the
// validator rejects the module. An error of the compiler, of the code
// generator, or of the load of the output is an error.
Expect<std::optional<SpecTest::WasmUnit>>
compileUnit(const WasmEdge::Configure &Conf,
            const WasmEdge::Configure &CompileConf, const std::string &FileName,
            std::string_view Ext) {
  WasmEdge::Loader::Loader Loader(Conf);
  WasmEdge::Validator::Validator ValidatorEngine(Conf);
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
  auto Path = u8path(FileName);
  Path.replace_extension(u8path(Ext));
  EXPECTED_TRY(auto Compiled, Compiler.compile(*Module));
  EXPECTED_TRY(CodeGen.codegen(Code, std::move(Compiled), Path));
  WasmEdge::Loader::Loader Ld(Conf, &WasmEdge::Executor::Executor::Intrinsics);
  EXPECTED_TRY(auto ASTMod, Ld.parseModule(Path));
  return SpecTest::WasmUnit(std::move(ASTMod));
}

// Parse a module for an AOT runner. A file goes through the AOT compiler of
// the context. If the loader or the validator rejects the module, as for an
// assert_malformed test or an assert_invalid test, parse the original file
// again, so that the harness sees that error in the expected phase. An error
// of the compiler is a test failure.
template <typename ContextT>
Expect<SpecTest::WasmUnit> parseCompiled(ContextT &TC, std::string_view Source,
                                         Wast::ModuleType Type,
                                         const WasmEdge::Configure &Conf) {
  if (Type != Wast::ModuleType::BinaryFile &&
      Type != Wast::ModuleType::TextFile) {
    return SpecTestVM::parse(Source, Type, Conf);
  }
  EXPECTED_TRY(auto Unit, TC.compile(std::string(Source)));
  if (Unit) {
    return std::move(*Unit);
  }
  return SpecTestVM::parse(Source, Type, Conf);
}

TEST_P(NativeCoreTest, TestSuites) {
  auto [Proposal, Config, UnitName] = T.resolve(GetParam());
  // Native AOT spec test: explicitly opt into RunMode::AOT so the runtime
  // load step uses the produced .so as AOT, instead of falling back to
  // interpreter under the new default mode.
  Config.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::AOT);
  const auto &ConfRef = Config;

  // Define context structure
  struct TestContext {
    WasmEdge::SpecTestModule SpecTestMod;
    WasmEdge::VM::VM VM;
    WasmEdge::Configure Conf;
    TestContext(const WasmEdge::Configure &C) : VM(C), Conf(C) {
      VM.registerModule(SpecTestMod);
    }
    Expect<std::optional<SpecTest::WasmUnit>>
    compile(const std::string &FileName) {
      WasmEdge::Configure CopyConf = Conf;
      CopyConf.getCompilerConfigure().setOutputFormat(
          CompilerConfigure::OutputFormat::Native);
      CopyConf.getCompilerConfigure().setOptimizationLevel(
          WasmEdge::CompilerConfigure::OptimizationLevel::O0);
      CopyConf.getCompilerConfigure().setDumpIR(true);
      return compileUnit(Conf, CopyConf, FileName, WASMEDGE_LIB_EXTENSION);
    }
  };

  T.onInit = [&ConfRef](SpecTest::ContextHandle Parent,
                        const std::vector<std::pair<std::string, std::string>>
                            &SharedModules) -> SpecTest::ContextHandle {
    auto *Ctx = new TestContext(ConfRef);
    if (Parent != nullptr) {
      SpecTestVM::shareModules(Ctx->VM, static_cast<TestContext *>(Parent)->VM,
                               SharedModules);
    }
    return Ctx;
  };

  T.onFini = [](SpecTest::ContextHandle Ctx) {
    delete static_cast<TestContext *>(Ctx);
  };

  T.onParse = [](SpecTest::ContextHandle Ctx, std::string_view Source,
                 Wast::ModuleType Type, const WasmEdge::Configure &Conf) {
    return parseCompiled(*static_cast<TestContext *>(Ctx), Source, Type, Conf);
  };

  T.onValidate = [](SpecTest::ContextHandle Ctx,
                    SpecTest::WasmUnit &Unit) -> Expect<void> {
    return SpecTestVM::validate(static_cast<TestContext *>(Ctx)->VM, Unit);
  };

  T.onInstantiate = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                       const SpecTest::WasmUnit &Unit) -> Expect<void> {
    return SpecTestVM::instantiate(
        static_cast<TestContext *>(Ctx)->VM, ModName,
        *std::get<std::unique_ptr<AST::Module>>(Unit));
  };

  T.onInvoke = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                  const std::string &Field,
                  const std::vector<ValVariant> &Params,
                  const std::vector<ValType> &ParamTypes) {
    return SpecTestVM::invoke(static_cast<TestContext *>(Ctx)->VM, ModName,
                              Field, Params, ParamTypes);
  };
  T.onRegister = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                    const std::string &Alias) {
    return SpecTestVM::registerAlias(static_cast<TestContext *>(Ctx)->VM,
                                     ModName, Alias);
  };
  T.onGet = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
               const std::string &Field) {
    return SpecTestVM::get(static_cast<TestContext *>(Ctx)->VM, ModName, Field);
  };

  T.run(Proposal, UnitName);
}

TEST_P(CustomWasmCoreTest, TestSuites) {
  auto [Proposal, Config, UnitName] = T.resolve(GetParam());
  // Universal-WASM AOT spec test: produced files are .aot.wasm (universal
  // WASM with an AOT custom section). Opt into RunMode::AOT so the
  // runtime load step actually loads the AOT section.
  Config.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::AOT);
  const auto &ConfRef = Config;

  // Define context structure
  struct TestContext {
    WasmEdge::SpecTestModule SpecTestMod;
    WasmEdge::VM::VM VM;
    WasmEdge::Configure Conf;
    TestContext(const WasmEdge::Configure &C) : VM(C), Conf(C) {
      VM.registerModule(SpecTestMod);
    }
    Expect<std::optional<SpecTest::WasmUnit>>
    compile(const std::string &FileName) {
      WasmEdge::Configure CopyConf = Conf;
      CopyConf.getCompilerConfigure().setOptimizationLevel(
          WasmEdge::CompilerConfigure::OptimizationLevel::O0);
      CopyConf.getCompilerConfigure().setDumpIR(true);
      return compileUnit(Conf, CopyConf, FileName, ".aot.wasm");
    }
  };

  T.onInit = [&ConfRef](SpecTest::ContextHandle Parent,
                        const std::vector<std::pair<std::string, std::string>>
                            &SharedModules) -> SpecTest::ContextHandle {
    auto *Ctx = new TestContext(ConfRef);
    if (Parent != nullptr) {
      SpecTestVM::shareModules(Ctx->VM, static_cast<TestContext *>(Parent)->VM,
                               SharedModules);
    }
    return Ctx;
  };

  T.onFini = [](SpecTest::ContextHandle Ctx) {
    delete static_cast<TestContext *>(Ctx);
  };

  T.onParse = [](SpecTest::ContextHandle Ctx, std::string_view Source,
                 Wast::ModuleType Type, const WasmEdge::Configure &Conf) {
    return parseCompiled(*static_cast<TestContext *>(Ctx), Source, Type, Conf);
  };

  T.onValidate = [](SpecTest::ContextHandle Ctx,
                    SpecTest::WasmUnit &Unit) -> Expect<void> {
    return SpecTestVM::validate(static_cast<TestContext *>(Ctx)->VM, Unit);
  };

  T.onInstantiate = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                       const SpecTest::WasmUnit &Unit) -> Expect<void> {
    return SpecTestVM::instantiate(
        static_cast<TestContext *>(Ctx)->VM, ModName,
        *std::get<std::unique_ptr<AST::Module>>(Unit));
  };

  T.onInvoke = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                  const std::string &Field,
                  const std::vector<ValVariant> &Params,
                  const std::vector<ValType> &ParamTypes) {
    return SpecTestVM::invoke(static_cast<TestContext *>(Ctx)->VM, ModName,
                              Field, Params, ParamTypes);
  };
  T.onRegister = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                    const std::string &Alias) {
    return SpecTestVM::registerAlias(static_cast<TestContext *>(Ctx)->VM,
                                     ModName, Alias);
  };
  T.onGet = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
               const std::string &Field) {
    return SpecTestVM::get(static_cast<TestContext *>(Ctx)->VM, ModName, Field);
  };

  T.run(Proposal, UnitName);
}

// Initiate test suite.
INSTANTIATE_TEST_SUITE_P(
    TestUnit, NativeCoreTest,
    testing::ValuesIn(T.enumerate(SpecTest::TestMode::AOT)));
INSTANTIATE_TEST_SUITE_P(
    TestUnit, CustomWasmCoreTest,
    testing::ValuesIn(T.enumerate(SpecTest::TestMode::AOT)));

} // namespace

GTEST_API_ int main(int argc, char **argv) {
  WasmEdge::Log::setErrorLoggingLevel();
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
