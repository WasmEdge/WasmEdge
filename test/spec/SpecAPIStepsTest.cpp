// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/spec/SpecAPIStepsTest.cpp - Spec tests --------------===//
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

#include "apicontext.h"
#include "common/configure.h"
#include "common/filesystem.h"
#include "wasmedge/wasmedge.h"

#include "spectest.h"

#include <gtest/gtest.h>

#include <string>
#include <string_view>

namespace {

using namespace std::literals;
using namespace WasmEdge;
static SpecTest T(u8path("testSuites"sv));

// Parameterized testing class.
class SpecAPIStepsTest : public testing::TestWithParam<std::string> {};

TEST_P(SpecAPIStepsTest, TestSuites) {
  const auto [Proposal, Conf, UnitName] = T.resolve(GetParam());
  setAPIStepsCallbacks(T, Conf);
  T.run(Proposal, UnitName);
}

// Initiate test suite.
INSTANTIATE_TEST_SUITE_P(
    TestUnit, SpecAPIStepsTest,
    testing::ValuesIn(T.enumerate(SpecTest::TestMode::Interpreter,
                                  /* IncludeComponent */ false)));

} // namespace

GTEST_API_ int main(int argc, char **argv) {
  WasmEdge_LogSetErrorLevel();
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
