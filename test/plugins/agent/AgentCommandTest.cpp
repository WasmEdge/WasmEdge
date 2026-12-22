// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/span.h"
#include "common/types.h"
#include "core/jsonread.h"
#include "core/session.h"
#include "fixtures.h"
#include "plugin/agent/command.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <memory>
#include <random>
#include <spawn.h>
#include <spdlog/sinks/ostream_sink.h>
#include <spdlog/spdlog.h>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#ifdef WASMEDGE_AGENT_TOOL
extern char **environ;
#endif

namespace {

using namespace std::literals;
using WasmEdge::Agent::AgentTest::agentFixture04;
using WasmEdge::Agent::AgentTest::toolsKit;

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

std::string writeFile(const std::filesystem::path &Path,
                      WasmEdge::Span<const WasmEdge::Byte> Bytes) {
  std::filesystem::create_directories(Path.parent_path());
  std::ofstream File(Path, std::ios::binary);
  File.write(reinterpret_cast<const char *>(Bytes.data()),
             static_cast<std::streamsize>(Bytes.size()));
  return Path.string();
}

// Runs command with Args after "agent", and returns the status and stderr.
std::pair<int, std::string> runCommand(std::vector<std::string> Args) {
  std::vector<const char *> Argv{"agent"};
  for (const auto &Arg : Args) {
    Argv.push_back(Arg.c_str());
  }
  testing::internal::CaptureStderr();
  const int Status =
      WasmEdge::Agent::command(static_cast<int>(Argv.size()), Argv.data());
  return {Status, testing::internal::GetCapturedStderr()};
}

#ifdef WASMEDGE_AGENT_TOOL
std::string readAll(const std::filesystem::path &Path) {
  std::ifstream File(Path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(File), {});
}

size_t countOf(std::string_view Text, std::string_view Part) {
  size_t Count = 0;
  for (size_t At = Text.find(Part); At != std::string_view::npos;
       At = Text.find(Part, At + Part.size())) {
    ++Count;
  }
  return Count;
}

struct Finished {
  // The exit status, or -1 when the command did not exit.
  int Status = -1;
  std::chrono::steady_clock::duration Took{};
  std::string Out;
  std::string Err;
};

// Runs wasmedge agent with Args and its output in files of Dir. With a Gate,
// sends SIGINT After standard error holds Count copies of it. Waits up to 10 s
// for the exit.
Finished runTool(const std::vector<std::string> &Args,
                 const std::filesystem::path &Dir, std::string_view Gate = {},
                 size_t Count = 0, std::chrono::milliseconds After = {}) {
  Finished Res;
  std::vector<char *> Argv;
  const std::string Tool = WASMEDGE_AGENT_TOOL;
  const std::string Agent = "agent";
  const std::string OutPath = (Dir / "out.log").string();
  const std::string ErrPath = (Dir / "err.log").string();
  Argv.push_back(const_cast<char *>(Tool.c_str()));
  Argv.push_back(const_cast<char *>(Agent.c_str()));
  for (const auto &Arg : Args) {
    Argv.push_back(const_cast<char *>(Arg.c_str()));
  }
  Argv.push_back(nullptr);
  posix_spawn_file_actions_t Actions;
  posix_spawn_file_actions_init(&Actions);
  posix_spawn_file_actions_addopen(&Actions, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_addopen(&Actions, 1, OutPath.c_str(),
                                   O_WRONLY | O_CREAT | O_TRUNC, 0600);
  posix_spawn_file_actions_addopen(&Actions, 2, ErrPath.c_str(),
                                   O_WRONLY | O_CREAT | O_TRUNC, 0600);
  pid_t Pid = -1;
  const int Spawned =
      posix_spawn(&Pid, Tool.c_str(), &Actions, nullptr, Argv.data(), environ);
  posix_spawn_file_actions_destroy(&Actions);
  if (Spawned != 0) {
    ADD_FAILURE() << "cannot start " << Tool;
    return Res;
  }
  if (!Gate.empty()) {
    const auto GateUntil = std::chrono::steady_clock::now() + 10s;
    while (countOf(readAll(ErrPath), Gate) < Count &&
           std::chrono::steady_clock::now() < GateUntil) {
      std::this_thread::sleep_for(10ms);
    }
    std::this_thread::sleep_for(After);
  }
  const auto Start = std::chrono::steady_clock::now();
  if (!Gate.empty()) {
    ::kill(Pid, SIGINT);
  }
  int Status = 0;
  while (::waitpid(Pid, &Status, WNOHANG) == 0) {
    if (std::chrono::steady_clock::now() - Start > 10s) {
      ::kill(Pid, SIGKILL);
      ::waitpid(Pid, &Status, 0);
      break;
    }
    std::this_thread::sleep_for(10ms);
  }
  Res.Took = std::chrono::steady_clock::now() - Start;
  if (WIFEXITED(Status)) {
    Res.Status = WEXITSTATUS(Status);
  }
  Res.Out = readAll(OutPath);
  Res.Err = readAll(ErrPath);
  return Res;
}
#endif

// Test the agent command entry point.
// 1. --help succeeds and names the limits of its options.
// 2. An unknown option is a usage error.
// 3. A session opens, and the agent file does not exist.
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
  // 3. A session opens, and the agent file does not exist.
  {
    TempDir Dir;
    const std::string Path = Dir.Path.string();
    std::array<const char *, 6> Argv = {
        "agent", "--session-dir", Path.c_str(), "--session", "s", "a.wasm"};
    testing::internal::CaptureStderr();
    EXPECT_EQ(WasmEdge::Agent::command(6, Argv.data()), 1);
    EXPECT_NE(testing::internal::GetCapturedStderr().find("a.wasm"),
              std::string::npos);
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

// Test the errors of --tool.
// 1. A path that does not exist exits 1 and names the path.
// 2. A dir= grant of a missing directory exits 1 and names the directory.
// 3. Two copies of one tool exit 1 and name the collision.
TEST(AgentCommandTest, ToolErrors) {
  TempDir Dir;
  const std::string Sessions = (Dir.Path / "sessions").string();
  const std::string Agent = writeFile(Dir.Path / "a.wasm", agentFixture04());
  const std::string Kit = writeFile(Dir.Path / "kit.wasm", toolsKit());
  auto Run = [&](std::vector<std::string> Tools) {
    std::vector<std::string> Args{"--session-dir", Sessions};
    for (auto &Tool : Tools) {
      Args.push_back("--tool");
      Args.push_back(std::move(Tool));
    }
    Args.push_back(Agent);
    Args.push_back("tool:convert:{}");
    return runCommand(std::move(Args));
  };

  // 1. A path that does not exist.
  {
    const std::string Missing = (Dir.Path / "missing.wasm").string();
    auto [Status, Err] = Run({Missing});
    EXPECT_EQ(Status, 1);
    EXPECT_NE(Err.find(Missing), std::string::npos) << Err;
  }

  // 2. A dir= grant of a missing directory.
  {
    const std::string Missing = (Dir.Path / "nowhere").string();
    auto [Status, Err] = Run({Kit + ",dir=" + Missing});
    EXPECT_EQ(Status, 1);
    EXPECT_NE(Err.find(Missing), std::string::npos) << Err;
  }

  // 3. Two copies of one tool.
  {
    auto [Status, Err] = Run({Kit, Kit});
    EXPECT_EQ(Status, 1);
    EXPECT_NE(Err.find("two tools are named"), std::string::npos) << Err;
  }
}

// Test where the log lines go.
// 1. With --json-events and a tool, every line on standard output is JSON,
//    and the warnings of the loader are on standard error.
// 2. Without --json-events, standard output holds the text of the agent only.
TEST(AgentCommandTest, OutputHasNoLog) {
#ifndef WASMEDGE_AGENT_TOOL
  GTEST_SKIP() << "the wasmedge tool is not built";
#else
  TempDir Dir;
  const std::string Sessions = (Dir.Path / "sessions").string();
  const std::string Agent = writeFile(Dir.Path / "a.wasm", agentFixture04());
  const std::string Kit = writeFile(Dir.Path / "kit.wasm", toolsKit());
  const std::string Convert =
      R"(tool:convert:{"value":212,"from":"fahrenheit","to":"celsius"})";
  constexpr auto Warning = "component model is an experimental proposal"sv;

  // 1. With --json-events and a tool.
  {
    auto Res = runTool({"--session-dir", Sessions, "--json-events", "--tool",
                        Kit, Agent, Convert},
                       Dir.Path);
    EXPECT_EQ(Res.Status, 0) << Res.Err;
    EXPECT_NE(Res.Err.find(Warning), std::string::npos) << Res.Err;
    std::istringstream Lines(Res.Out);
    size_t Count = 0;
    for (std::string Line; std::getline(Lines, Line); ++Count) {
      EXPECT_TRUE(WasmEdge::Agent::JsonDoc::parse(Line)) << Line;
    }
    EXPECT_GE(Count, 2U) << Res.Out;
  }

  // 2. Without --json-events.
  {
    auto Res = runTool(
        {"--session-dir", Sessions, "--tool", Kit, Agent, Convert}, Dir.Path);
    EXPECT_EQ(Res.Status, 0) << Res.Err;
    EXPECT_NE(Res.Err.find(Warning), std::string::npos) << Res.Err;
    EXPECT_EQ(Res.Out, "{\"value\":100}\n");
  }
#endif
}

// Test the logger that the command uses.
// 1. The pattern that was set stays, and the sinks come back at the end.
// 2. The level that was set stays.
TEST(AgentCommandTest, Logger) {
  TempDir Dir;
  const std::string Sessions = (Dir.Path / "sessions").string();
  const std::string Agent = writeFile(Dir.Path / "a.wasm", agentFixture04());
  std::ostringstream Log;
  auto Logger = std::make_shared<spdlog::logger>(
      "agent-command", std::make_shared<spdlog::sinks::ostream_sink_mt>(Log));
  const auto Previous = spdlog::default_logger();
  spdlog::set_default_logger(Logger);
  const auto Sinks = Logger->sinks();
  const auto Run = [&]() {
    testing::internal::CaptureStdout();
    auto Res =
        runCommand({"--session-dir", Sessions, Agent, "tool:no-such-tool:{}"});
    testing::internal::GetCapturedStdout();
    return Res.second;
  };

  // 1. The pattern that was set stays, and the sinks come back at the end.
  spdlog::set_pattern("<%l> %v");
  EXPECT_NE(Run().find("<warning> component model is an experimental"),
            std::string::npos);
  EXPECT_EQ(Log.str(), "");
  EXPECT_EQ(spdlog::default_logger(), Logger);
  EXPECT_EQ(Logger->sinks(), Sinks);

  // 2. The level that was set stays.
  Logger->set_level(spdlog::level::err);
  EXPECT_EQ(Run().find("experimental"), std::string::npos);
  EXPECT_EQ(Logger->level(), spdlog::level::err);

  spdlog::set_pattern("%+");
  spdlog::set_default_logger(Previous);
  spdlog::drop("agent-command");
}

// Test Ctrl-C while a tool runs or starts, with the wasmedge tool.
// 1. spin, which loops, exits 1 within 3 s, and the run is cancelled.
// 2. nap, which sleeps in a host call, exits 1 within 3 s after its worker
//    is detached, and the run is cancelled.
// 3. A tool whose start code loops exits 1 within 3 s, interrupted at start.
TEST(AgentCommandTest, CtrlCDuringTool) {
#ifndef WASMEDGE_AGENT_TOOL
  GTEST_SKIP() << "the wasmedge tool is not built";
#else
  TempDir Dir;
  const std::string Sessions = (Dir.Path / "sessions").string();
  const std::string Agent = writeFile(Dir.Path / "a.wasm", agentFixture04());
  const std::string Kit = writeFile(Dir.Path / "kit.wasm", toolsKit());

  // 1 and 2. spin and nap, interrupted after the call loaded the tool, which
  // follows the loads of the agent and of the tool list.
  for (const char *Message : {"tool:spin:{}", R"(tool:nap:{"ms":10000})"}) {
    auto Res = runTool(
        {"--session-dir", Sessions, "--tool", Kit, Agent, Message}, Dir.Path,
        "component model is an experimental proposal"sv, 3, 1s);
    EXPECT_EQ(Res.Status, 1) << Res.Err;
    EXPECT_LT(Res.Took, 3s) << Message;
    EXPECT_NE(Res.Err.find("cancelled"), std::string::npos) << Res.Err;
    EXPECT_EQ(Res.Err.find("interrupted while"), std::string::npos) << Res.Err;
    if (std::string_view(Message).rfind("tool:nap:", 0) == 0) {
      EXPECT_NE(Res.Err.find("still in a host call"), std::string::npos)
          << Res.Err;
    }
  }

  // 3. A tool whose start code loops, interrupted once the loader read it.
  {
    // (component
    //   (core module $m
    //     (func $start (loop $forever (br $forever)))
    //     (start $start))
    //   (core instance (instantiate $m)))
    const std::array<uint8_t, 48> LoopStart = {
        0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x20, 0x00, 0x61,
        0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60, 0x00, 0x00,
        0x03, 0x02, 0x01, 0x00, 0x08, 0x01, 0x00, 0x0a, 0x09, 0x01, 0x07, 0x00,
        0x03, 0x40, 0x0c, 0x00, 0x0b, 0x0b, 0x02, 0x04, 0x01, 0x00, 0x00, 0x00};
    const std::string Loop = writeFile(Dir.Path / "loop.wasm", LoopStart);
    auto Res = runTool(
        {"--session-dir", Sessions, "--tool", Loop, Agent, "tool:spin:{}"},
        Dir.Path, "component model is an experimental proposal"sv, 2, 300ms);
    EXPECT_EQ(Res.Status, 1) << Res.Err;
    EXPECT_LT(Res.Took, 3s);
    EXPECT_NE(Res.Err.find("interrupted while " + Loop), std::string::npos)
        << Res.Err;
  }
#endif
}

} // namespace
