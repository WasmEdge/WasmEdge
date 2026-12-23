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
///
//===----------------------------------------------------------------------===//

#include "common/configure.h"
#include "common/filesystem.h"
#include "common/spdlog.h"

#include "spectest.h"
#include "vmcontext.h"

#include <gtest/gtest.h>

#include <string>
#include <string_view>

namespace {

using namespace std::literals;
using namespace WasmEdge;
static SpecTest T(u8path("testSuites"sv));

// Parameterized testing class.
class SpecJITTest : public testing::TestWithParam<std::string> {};

TEST_P(SpecJITTest, JIT) {
  auto [Proposal, Config, UnitName] = T.resolve(GetParam());
  Config.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::JIT);
  Config.getCompilerConfigure().setOptimizationLevel(
      WasmEdge::CompilerConfigure::OptimizationLevel::O0);
  Config.getCompilerConfigure().setDumpIR(true);
  setVMCallbacks(T, Config);
  T.run(Proposal, UnitName);
}

TEST_P(SpecJITTest, LazyJIT) {
  auto [Proposal, Config, UnitName] = T.resolve(GetParam());
  if (Config.hasProposal(WasmEdge::Proposal::Component)) {
    GTEST_SKIP() << "the lazy JIT does not compile the core modules of a "
                    "component";
  }
  Config.getRuntimeConfigure().setRunMode(RunMode::LazyJIT);
  Config.getCompilerConfigure().setOptimizationLevel(
      WasmEdge::CompilerConfigure::OptimizationLevel::O0);
  setVMCallbacks(T, Config);
  T.run(Proposal, UnitName);
}

// Initiate test suite.
INSTANTIATE_TEST_SUITE_P(
    TestUnit, SpecJITTest,
    testing::ValuesIn(T.enumerate(SpecTest::TestMode::JIT)));

} // namespace

GTEST_API_ int main(int argc, char **argv) {
  WasmEdge::Log::setErrorLoggingLevel();
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
