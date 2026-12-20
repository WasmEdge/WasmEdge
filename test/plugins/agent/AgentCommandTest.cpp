// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "plugin/agent/command.h"

#include <algorithm>
#include <array>
#include <gtest/gtest.h>
#include <string>

namespace {

using namespace std::literals;

// Test the agent command entry point.
// 1. --help succeeds and names the limits of its options.
// 2. An unknown option is a usage error.
TEST(AgentCommandTest, Command) {
  // 1. --help succeeds and names the limits of its options.
  {
    std::array<const char *, 2> Argv = {"agent", "--help"};
    testing::internal::CaptureStdout();
    EXPECT_EQ(WasmEdge::Agent::command(2, Argv.data()), 0);
    std::string Help = testing::internal::GetCapturedStdout();
    std::replace(Help.begin(), Help.end(), '\n', ' ');
    Help.erase(std::remove(Help.begin(), Help.end(), '\t'), Help.end());
    for (const auto Part :
         {"receives the API key of PROVIDER"sv, "allow-host takes no port"sv,
          "including private ones"sv, "api=auto, responses or chat"sv,
          "default: 1800"sv}) {
      EXPECT_NE(Help.find(Part), std::string::npos) << Help;
    }
  }
  // 2. An unknown option is a usage error.
  {
    std::array<const char *, 3> Argv = {"agent", "--no-such-option", "a.wasm"};
    EXPECT_EQ(WasmEdge::Agent::command(3, Argv.data()), 2);
  }
}

} // namespace
