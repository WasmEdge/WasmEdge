// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/spec/SpecJITTest.cpp - Spec tests -------------------===//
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
class JITCoreTest : public testing::TestWithParam<std::string> {};
class LazyJITCoreTest : public testing::TestWithParam<std::string> {};

TEST_P(JITCoreTest, TestSuites) {
  auto [Proposal, Config, UnitName] = T.resolve(GetParam());
  Config.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::JIT);
  Config.getCompilerConfigure().setOptimizationLevel(
      WasmEdge::CompilerConfigure::OptimizationLevel::O0);
  Config.getCompilerConfigure().setDumpIR(true);
  const auto &ConfRef = Config;

  // Define context structure
  struct TestContext {
    WasmEdge::SpecTestModule SpecTestMod;
    WasmEdge::VM::VM VM;
    TestContext(const WasmEdge::Configure &C) : VM(C) {
      VM.registerModule(SpecTestMod);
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

  T.onParse = [](SpecTest::ContextHandle, std::string_view Source,
                 Wast::ModuleType Type, const WasmEdge::Configure &Conf) {
    return SpecTestVM::parse(Source, Type, Conf);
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

TEST_P(LazyJITCoreTest, TestSuites) {
  const auto [Proposal, Config, UnitName] = T.resolve(GetParam());
  const auto &ConfRef = Config;

  // Define context structure
  struct TestContext {
    WasmEdge::SpecTestModule SpecTestMod;
    WasmEdge::VM::VM VM;
    TestContext(const WasmEdge::Configure &C) : VM(C) {
      VM.registerModule(SpecTestMod);
    }
  };

  T.onInit = [&ConfRef](SpecTest::ContextHandle Parent,
                        const std::vector<std::pair<std::string, std::string>>
                            &SharedModules) -> SpecTest::ContextHandle {
    WasmEdge::Configure CopyConf = ConfRef;
    CopyConf.getRuntimeConfigure().setRunMode(RunMode::LazyJIT);
    CopyConf.getCompilerConfigure().setOptimizationLevel(
        WasmEdge::CompilerConfigure::OptimizationLevel::O0);
    auto *Ctx = new TestContext(CopyConf);
    if (Parent != nullptr) {
      SpecTestVM::shareModules(Ctx->VM, static_cast<TestContext *>(Parent)->VM,
                               SharedModules);
    }
    return Ctx;
  };

  T.onFini = [](SpecTest::ContextHandle Ctx) {
    delete static_cast<TestContext *>(Ctx);
  };

  T.onParse = [](SpecTest::ContextHandle, std::string_view Source,
                 Wast::ModuleType Type, const WasmEdge::Configure &Conf) {
    return SpecTestVM::parse(Source, Type, Conf);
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

  // Helper function to call functions.
  T.onInvoke = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                  const std::string &Field,
                  const std::vector<ValVariant> &Params,
                  const std::vector<ValType> &ParamTypes)
      -> Expect<std::vector<std::pair<ValVariant, ValType>>> {
    auto &VM = static_cast<TestContext *>(Ctx)->VM;
    if (!ModName.empty()) {
      // Invoke function of named module. Named modules are registered in Store
      // Manager.
      return VM.execute(ModName, Field, Params, ParamTypes);
    } else {
      // Invoke function of anonymous module. Anonymous modules are instantiated
      // in VM.
      return VM.execute(Field, Params, ParamTypes);
    }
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
    TestUnit, JITCoreTest,
    testing::ValuesIn(T.enumerate(SpecTest::TestMode::JIT)));
INSTANTIATE_TEST_SUITE_P(
    TestUnit, LazyJITCoreTest,
    testing::ValuesIn(T.enumerate(SpecTest::TestMode::JIT)));

} // namespace

GTEST_API_ int main(int argc, char **argv) {
  WasmEdge::Log::setErrorLoggingLevel();
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
