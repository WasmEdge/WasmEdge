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
class SpecAOTTest : public testing::TestWithParam<std::string> {};

TEST_P(SpecAOTTest, Native) {
  auto [Proposal, Config, UnitName] = T.resolve(GetParam());
  if (Config.hasProposal(WasmEdge::Proposal::Component)) {
    GTEST_SKIP() << "a component does not compile into a shared library";
  }
  // Opt into RunMode::AOT so the produced shared library is loaded as AOT
  // instead of falling back to the interpreter.
  Config.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::AOT);
  Config.getCompilerConfigure().setOutputFormat(
      CompilerConfigure::OutputFormat::Native);
  Config.getCompilerConfigure().setOptimizationLevel(
      WasmEdge::CompilerConfigure::OptimizationLevel::O0);
  Config.getCompilerConfigure().setDumpIR(true);
  setAOTCallbacks(T, Config);
  T.run(Proposal, UnitName);
}

TEST_P(SpecAOTTest, CustomWasm) {
  auto [Proposal, Config, UnitName] = T.resolve(GetParam());
  // Opt into RunMode::AOT so the AOT section of the produced universal wasm
  // (.aot.wasm) is loaded.
  Config.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::AOT);
  Config.getCompilerConfigure().setOptimizationLevel(
      WasmEdge::CompilerConfigure::OptimizationLevel::O0);
  Config.getCompilerConfigure().setDumpIR(true);
  setAOTCallbacks(T, Config);
  T.run(Proposal, UnitName);
}

// Initiate test suite.
INSTANTIATE_TEST_SUITE_P(
    TestUnit, SpecAOTTest,
    testing::ValuesIn(T.enumerate(SpecTest::TestMode::AOT)));

} // namespace

GTEST_API_ int main(int argc, char **argv) {
  WasmEdge::Log::setErrorLoggingLevel();
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
