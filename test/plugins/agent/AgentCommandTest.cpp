// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "plugin/agent/command.h"

#include <array>
#include <gtest/gtest.h>

namespace {

// Test the agent command entry point.
// 1. --help succeeds.
// 2. An unknown option is a usage error.
TEST(AgentCommandTest, Command) {
  // 1. --help succeeds.
  {
    std::array<const char *, 2> Argv = {"agent", "--help"};
    EXPECT_EQ(WasmEdge::Agent::command(2, Argv.data()), 0);
  }
  // 2. An unknown option is a usage error.
  {
    std::array<const char *, 3> Argv = {"agent", "--no-such-option", "a.wasm"};
    EXPECT_EQ(WasmEdge::Agent::command(3, Argv.data()), 2);
  }
}

} // namespace
