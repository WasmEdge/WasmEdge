// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/session.h"
#include "plugin/agent/command.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <gtest/gtest.h>
#include <random>
#include <string>
#include <sys/stat.h>

namespace {

using namespace std::literals;

class TempDir {
public:
  TempDir() {
    std::random_device Device;
    std::uniform_int_distribution<uint64_t> Dist;
    Path = std::filesystem::temp_directory_path() /
           ("wasmedge-agent-command-" + std::to_string(Dist(Device)));
  }
  ~TempDir() {
    std::error_code Error;
    std::filesystem::remove_all(Path, Error);
  }
  std::filesystem::path Path;
};

// Test the agent command entry point.
// 1. --help succeeds and names the limits of its options.
// 2. An unknown option is a usage error.
// 3. A session opens, then the command reports that running is unavailable.
// 4. A session held by a store is refused with the lock message.
// 5. --new-session moves an existing session aside.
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
  // 3. A session opens, then the command reports that running is unavailable.
  {
    TempDir Dir;
    const std::string Path = Dir.Path.string();
    std::array<const char *, 6> Argv = {
        "agent", "--session-dir", Path.c_str(), "--session", "s", "a.wasm"};
    testing::internal::CaptureStderr();
    EXPECT_EQ(WasmEdge::Agent::command(6, Argv.data()), 1);
    EXPECT_EQ(testing::internal::GetCapturedStderr(),
              "wasmedge agent: running agents is not available in this build "
              "yet\n");
    struct stat Stat;
    ASSERT_EQ(::stat((Dir.Path / "s" / "log").c_str(), &Stat), 0);
    EXPECT_EQ(Stat.st_mode & 0777, 0600U);
  }
  // 4. A session held by a store is refused with the lock message.
  {
    TempDir Dir;
    auto Store =
        WasmEdge::Agent::SessionStore::open(Dir.Path, "s"sv, "a", false);
    ASSERT_TRUE(Store);
    const std::string Path = Dir.Path.string();
    std::array<const char *, 6> Argv = {
        "agent", "--session-dir", Path.c_str(), "--session", "s", "a.wasm"};
    testing::internal::CaptureStderr();
    EXPECT_EQ(WasmEdge::Agent::command(6, Argv.data()), 1);
    EXPECT_EQ(testing::internal::GetCapturedStderr(),
              "wasmedge agent: session \"s\" is in use by another command\n");
  }
  // 5. --new-session moves an existing session aside.
  {
    TempDir Dir;
    const std::string Path = Dir.Path.string();
    std::array<const char *, 6> First = {
        "agent", "--session-dir", Path.c_str(), "--session", "s", "a.wasm"};
    testing::internal::CaptureStderr();
    EXPECT_EQ(WasmEdge::Agent::command(6, First.data()), 1);
    testing::internal::GetCapturedStderr();
    std::array<const char *, 7> Second = {
        "agent", "--session-dir", Path.c_str(), "--session",
        "s",     "--new-session", "a.wasm"};
    testing::internal::CaptureStderr();
    EXPECT_EQ(WasmEdge::Agent::command(7, Second.data()), 1);
    testing::internal::GetCapturedStderr();
    size_t Old = 0;
    for (const auto &Entry : std::filesystem::directory_iterator(Dir.Path)) {
      if (Entry.path().filename().string().rfind("s.old-", 0) == 0) {
        ++Old;
      }
    }
    EXPECT_EQ(Old, 1U);
    EXPECT_TRUE(std::filesystem::exists(Dir.Path / "s" / "log"));
  }
}

} // namespace
