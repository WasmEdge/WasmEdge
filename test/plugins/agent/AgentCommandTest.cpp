// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/span.h"
#include "common/types.h"
#include "core/jsonread.h"
#include "core/session.h"
#include "fixtures.h"
#include "plugin/agent/command.h"
#include "testserver.h"

#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <memory>
#include <netinet/in.h>
#include <optional>
#include <poll.h>
#include <random>
#include <spawn.h>
#include <spdlog/sinks/ostream_sink.h>
#include <spdlog/spdlog.h>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <utility>
#include <vector>

#ifdef WASMEDGE_AGENT_TOOL
extern char **environ;
#endif

namespace {

using namespace std::literals;
using WasmEdge::Agent::AgentTest::agentFixture04;
using WasmEdge::Agent::AgentTest::loopingAgent;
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

// The environment of the tool: what the loader and the sanitizers need, a HOME
// in Dir and Extra.
std::vector<std::string> toolEnv(const std::filesystem::path &Dir,
                                 std::vector<std::string> Extra) {
  Extra.push_back("HOME=" + Dir.string());
  for (char **Var = environ; *Var != nullptr; ++Var) {
    const std::string_view Text = *Var;
    for (const auto Prefix : {"LD_"sv, "DYLD_"sv, "PATH="sv, "ASAN_"sv,
                              "LSAN_"sv, "TSAN_"sv, "UBSAN_"sv}) {
      if (Text.substr(0, Prefix.size()) == Prefix) {
        Extra.emplace_back(Text);
      }
    }
  }
  return Extra;
}

// A wasmedge agent with Args and its output in files of Dir that start with
// Name. The end of this object ends the process.
class ToolProcess {
public:
  ToolProcess(const std::vector<std::string> &Args,
              const std::filesystem::path &Dir,
              std::vector<std::string> Env = {}, const std::string &Name = "")
      : OutPath((Dir / (Name + "out.log")).string()),
        ErrPath((Dir / (Name + "err.log")).string()) {
    std::vector<std::string> Texts{WASMEDGE_AGENT_TOOL, "agent"};
    Texts.insert(Texts.end(), Args.begin(), Args.end());
    Env = toolEnv(Dir, std::move(Env));
    const auto Pointers = [](std::vector<std::string> &List) {
      std::vector<char *> Out;
      for (auto &Text : List) {
        Out.push_back(Text.data());
      }
      Out.push_back(nullptr);
      return Out;
    };
    const auto Argv = Pointers(Texts);
    const auto Envp = Pointers(Env);
    posix_spawn_file_actions_t Actions;
    posix_spawn_file_actions_init(&Actions);
    posix_spawn_file_actions_addopen(&Actions, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&Actions, 1, OutPath.c_str(),
                                     O_WRONLY | O_CREAT | O_TRUNC, 0600);
    posix_spawn_file_actions_addopen(&Actions, 2, ErrPath.c_str(),
                                     O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (posix_spawn(&Pid, Argv[0], &Actions, nullptr, Argv.data(),
                    Envp.data()) != 0) {
      ADD_FAILURE() << "cannot start " << Argv[0];
      Pid = -1;
    }
    posix_spawn_file_actions_destroy(&Actions);
  }
  ~ToolProcess() { wait(0s); }
  ToolProcess(const ToolProcess &) = delete;
  ToolProcess &operator=(const ToolProcess &) = delete;

  std::string out() const { return readAll(OutPath); }
  std::string err() const { return readAll(ErrPath); }
  void signal(int Signal) const {
    if (Pid > 0) {
      ::kill(Pid, Signal);
    }
  }
  // The exit status, or -1 when the process did not exit in Limit; it is then
  // killed.
  int wait(std::chrono::milliseconds Limit) {
    const auto Until = std::chrono::steady_clock::now() + Limit;
    while (Pid > 0) {
      int Status = 0;
      const pid_t Got = ::waitpid(Pid, &Status, WNOHANG);
      if (Got == Pid) {
        Code = WIFEXITED(Status) ? WEXITSTATUS(Status) : -1;
        Pid = -1;
      } else if (Got < 0) {
        ADD_FAILURE() << "cannot wait for the process";
        Pid = -1;
      } else if (std::chrono::steady_clock::now() >= Until) {
        ::kill(Pid, SIGKILL);
        ::waitpid(Pid, &Status, 0);
        Pid = -1;
      } else {
        std::this_thread::sleep_for(10ms);
      }
    }
    return Code;
  }

  // The host and the port of the line that --serve writes; the port is 0 when
  // there is none in 20 s.
  std::pair<std::string, uint16_t> serveAddress() const {
    const std::string Line = "Serving on http://";
    const auto Until = std::chrono::steady_clock::now() + 20s;
    while (std::chrono::steady_clock::now() < Until) {
      const std::string Text = err();
      const auto At = Text.find(Line);
      const auto End = Text.find('\n', At);
      if (At != std::string::npos && End != std::string::npos) {
        const auto Begin = At + Line.size();
        const auto Colon = Text.rfind(':', End);
        return {Text.substr(Begin, Colon - Begin),
                static_cast<uint16_t>(std::atoi(Text.c_str() + Colon + 1))};
      }
      std::this_thread::sleep_for(10ms);
    }
    ADD_FAILURE() << "the server did not start: " << err();
    return {};
  }
  // The port of a server on 127.0.0.1.
  uint16_t servePort() const {
    const auto [Host, Port] = serveAddress();
    EXPECT_EQ(Host, "127.0.0.1");
    return Port;
  }

private:
  std::string OutPath, ErrPath;
  pid_t Pid = -1;
  int Code = -1;
};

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
  ToolProcess Tool(Args, Dir);
  if (!Gate.empty()) {
    const auto GateUntil = std::chrono::steady_clock::now() + 10s;
    while (countOf(Tool.err(), Gate) < Count &&
           std::chrono::steady_clock::now() < GateUntil) {
      std::this_thread::sleep_for(10ms);
    }
    std::this_thread::sleep_for(After);
  }
  const auto Start = std::chrono::steady_clock::now();
  if (!Gate.empty()) {
    Tool.signal(SIGINT);
  }
  Res.Status = Tool.wait(10s);
  Res.Took = std::chrono::steady_clock::now() - Start;
  Res.Out = Tool.out();
  Res.Err = Tool.err();
  return Res;
}

// A connection to 127.0.0.1, or -1.
int connectTo(uint16_t Port) {
  const int Fd = ::socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in Address{};
  Address.sin_family = AF_INET;
  Address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  Address.sin_port = htons(Port);
  if (::connect(Fd, reinterpret_cast<sockaddr *>(&Address), sizeof(Address)) !=
      0) {
    ::close(Fd);
    return -1;
  }
  return Fd;
}

// Sends Bytes and returns the connection.
int sendTo(uint16_t Port, std::string_view Bytes) {
  const int Fd = connectTo(Port);
  EXPECT_GE(Fd, 0);
  EXPECT_EQ(::write(Fd, Bytes.data(), Bytes.size()),
            static_cast<ssize_t>(Bytes.size()));
  return Fd;
}

// The whole answer to Bytes.
std::string ask(uint16_t Port, std::string_view Bytes) {
  const int Fd = sendTo(Port, Bytes);
  std::string Answer;
  std::array<char, 4096> Buffer;
  pollfd Entry{Fd, POLLIN, 0};
  while (::poll(&Entry, 1, 20000) > 0) {
    const auto Got = ::read(Fd, Buffer.data(), Buffer.size());
    if (Got <= 0) {
      break;
    }
    Answer.append(Buffer.data(), static_cast<size_t>(Got));
  }
  ::close(Fd);
  return Answer;
}

// The request of a run. Headers are whole lines.
std::string runRequest(std::string_view Input, std::string_view Headers = {}) {
  const std::string Body = R"({"input":")" + std::string(Input) + "\"}";
  return "POST /v1/responses HTTP/1.1\r\nHost: 127.0.0.1\r\n"
         "Content-Type: application/json\r\n" +
         std::string(Headers) +
         "Content-Length: " + std::to_string(Body.size()) + "\r\n\r\n" + Body;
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
          "default: 1800"sv, "can use the tools and their grants"sv, "no TLS"sv,
          "WASMEDGE_AGENT_SERVE_TOKEN"sv, "checked for JSON only"sv,
          "An IPv6 host needs brackets"sv, "are ceilings for each caller"sv,
          "Set it also behind a reverse proxy"sv}) {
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

// Test the usage errors of --serve. Each one names what is wrong.
// 1. A bad address, a message, and options of the command line mode.
// 2. A token that is empty, too short or not visible ASCII; the error does not
//    show it.
// 3. An address that is not loopback needs a token.
// 4. With a token it does not, and the signal handlers come back.
TEST(AgentCommandTest, ServeUsage) {
  constexpr const char *Variable = "WASMEDGE_AGENT_SERVE_TOKEN";
  struct TokenScope {
    std::optional<std::string> Saved;
    TokenScope() {
      if (const char *Value = std::getenv(Variable)) {
        Saved = Value;
      }
      ::unsetenv(Variable);
    }
    ~TokenScope() {
      if (Saved) {
        ::setenv(Variable, Saved->c_str(), 1);
      } else {
        ::unsetenv(Variable);
      }
    }
  } const Token;
  TempDir Dir;
  const auto Run = [&](std::vector<std::string> Args) {
    Args.insert(Args.end(), {"--session-dir", Dir.Path.string(), "a.wasm"});
    return runCommand(std::move(Args));
  };

  // 1. A bad address, a message, and options of the command line mode.
  for (const auto &[More, Name] :
       std::vector<std::pair<std::vector<std::string>, std::string>>{
           {{"--serve", "8080"}, "--serve"},
           {{"--serve", "127.0.0.1:0", "--run-id", "r"}, "--run-id"},
           {{"--serve", "127.0.0.1:0", "--compact"}, "--compact"},
           {{"--serve", "127.0.0.1:0", "--json-events"}, "--json-events"},
           {{"--serve", "127.0.0.1:0", "--show-reasoning"},
            "--show-reasoning"}}) {
    const auto [Status, Err] = Run(More);
    EXPECT_EQ(Status, 2) << Name;
    EXPECT_NE(Err.find("--serve"), std::string::npos) << Err;
    EXPECT_NE(Err.find(Name), std::string::npos) << Err;
  }
  {
    const auto [Status, Err] =
        runCommand({"--serve", "127.0.0.1:0", "a.wasm", "hello"});
    EXPECT_EQ(Status, 2);
    EXPECT_NE(Err.find("--serve does not take a message"), std::string::npos)
        << Err;
  }

  // 2. A token that is empty, too short or not visible ASCII.
  for (const char *Value :
       {"", "0123456789abcde", " 0123456789abcdef", "0123456789abcdef\n",
        "0123456789 abcdef", "0123456789abcdef\x7f",
        "0123456789abcdef\xc3\xa9"}) {
    ::setenv(Variable, Value, 1);
    const auto [Status, Err] = Run({"--serve", "127.0.0.1:0"});
    EXPECT_EQ(Status, 2);
    EXPECT_NE(Err.find(Variable), std::string::npos) << Err;
    EXPECT_EQ(Err.find("0123456789"), std::string::npos) << Err;
  }
  ::unsetenv(Variable);

  // 3. An address that is not loopback needs a token.
  for (const char *Address : {"0.0.0.0:0", "[::]:0", "[::ffff:0.0.0.0]:0"}) {
    const auto [Status, Err] = Run({"--serve", Address});
    EXPECT_EQ(Status, 2) << Address;
    EXPECT_NE(Err.find(Variable), std::string::npos) << Err;
    EXPECT_NE(Err.find("--serve"), std::string::npos) << Err;
  }
  EXPECT_FALSE(std::filesystem::exists(Dir.Path));

  // 4. With a token it does not, and the signal handlers come back.
  {
    const auto HandlerOf = [](int Signal) {
      struct sigaction Action = {};
      ::sigaction(Signal, nullptr, &Action);
      return Action.sa_handler;
    };
    const auto Int = HandlerOf(SIGINT);
    const auto Term = HandlerOf(SIGTERM);
    ::setenv(Variable, "0123456789abcdef", 1);
    const auto [Status, Err] = Run({"--serve", "0.0.0.0:0"});
    EXPECT_EQ(Status, 1);
    EXPECT_NE(Err.find("a.wasm"), std::string::npos) << Err;
    EXPECT_EQ(HandlerOf(SIGINT), Int);
    EXPECT_EQ(HandlerOf(SIGTERM), Term);
  }
}

// Test --serve with the wasmedge tool.
// 1. The server says its port, and a post to it works.
// 2. SIGTERM and SIGINT exit 0, and within 3 s when no run came before.
// 3. A missing key, a bad agent and a bad effort end before the server starts.
// 4. A second server on the same session gets the lock message.
// 5. A log without the token, the key and the message, also after a run.
// 6. A second signal exits 130 while an agent does not stop.
// 7. A signal before the server is ready exits 0 at once.
// 8. The line has the address that is bound, with brackets for IPv6.
TEST(AgentCommandTest, Serve) {
#ifndef WASMEDGE_AGENT_TOOL
  GTEST_SKIP() << "the wasmedge tool is not built";
#else
  using WasmEdge::Agent::AgentTest::ServerScript;
  using WasmEdge::Agent::AgentTest::ServerStep;
  using WasmEdge::Agent::AgentTest::TestServer;
  TestServer Model;
  {
    ServerScript Script;
    Script.Connections = 100;
    Script.Steps = {ServerStep::send(
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n\r\n"
        R"(data: {"model":"m","choices":[{"index":0,"delta":)"
        R"({"content":"SECRET-REPLY"},"finish_reason":"stop"}]})"
        "\n\ndata: [DONE]\n\n")};
    Model.expect(std::move(Script));
  }
  TempDir Dir;
  const std::string Sessions = (Dir.Path / "sessions").string();
  const std::string Agent = writeFile(Dir.Path / "a.wasm", agentFixture04());
  const std::string Bound =
      "default=openai:m@http://127.0.0.1:" + std::to_string(Model.port()) +
      "/v1";
  const auto ArgsFor = [&](std::string Session) {
    return std::vector<std::string>{
        "--serve",          "127.0.0.1:0", "--session-dir",
        Sessions,           "--session",   Session,
        "--model",          Bound,         "--model-info",
        "default:api=chat", Agent};
  };

  // 1 and 2. A post works, and a signal exits 0; within 3 s without a run.
  for (const int Signal : {SIGTERM, SIGINT}) {
    ToolProcess Tool(ArgsFor("signal"), Dir.Path);
    const uint16_t Port = Tool.servePort();
    ASSERT_NE(Port, 0);
    const std::string Answer = ask(Port, runRequest("hello"));
    EXPECT_EQ(Answer.rfind("HTTP/1.1 200 ", 0), 0U) << Answer;
    EXPECT_NE(Answer.find(R"("status":"completed")"), std::string::npos)
        << Answer;
    // The agent can still settle, for as long as the stop grace of 10 s.
    Tool.signal(Signal);
    EXPECT_EQ(Tool.wait(20s), 0) << Tool.err();
    EXPECT_EQ(Tool.out(), "");

    ToolProcess Idle(ArgsFor("signal"), Dir.Path);
    ASSERT_NE(Idle.servePort(), 0);
    Idle.signal(Signal);
    EXPECT_EQ(Idle.wait(3s), 0) << Idle.err();
  }

  // 3. A missing key, a bad agent and a bad effort.
  {
    const std::string Bad = writeFile(
        Dir.Path / "bad.wasm", std::array<WasmEdge::Byte, 4>{1, 2, 3, 4});
    auto BadAgent = ArgsFor("start");
    BadAgent.back() = Bad;
    auto BadEffort = ArgsFor("start");
    BadEffort.insert(BadEffort.begin(), {"--effort", "turbo"});
    for (const auto &[Args, Status, Text] :
         {std::tuple{std::vector<std::string>{
                         "--serve", "127.0.0.1:0", "--session-dir", Sessions,
                         "--model", "default=openai:m", Agent},
                     1, "OPENAI_API_KEY"s},
          std::tuple{BadAgent, 1, Bad}, std::tuple{BadEffort, 2, "turbo"s}}) {
      ToolProcess Tool(Args, Dir.Path);
      EXPECT_EQ(Tool.wait(10s), Status) << Tool.err();
      EXPECT_NE(Tool.err().find(Text), std::string::npos) << Tool.err();
      EXPECT_EQ(Tool.err().find("Serving on"), std::string::npos) << Tool.err();
    }
  }

  // 4 and 5. A server with a token, and a second one on its session.
  {
    const std::string Token = "SECRET-TOKEN-0123456789";
    ToolProcess Tool(
        ArgsFor("lock"), Dir.Path,
        {"WASMEDGE_AGENT_SERVE_TOKEN=" + Token, "OPENAI_API_KEY=SECRET-KEY"});
    const uint16_t Port = Tool.servePort();
    ASSERT_NE(Port, 0);

    ToolProcess Second(ArgsFor("lock"), Dir.Path, {}, "second-");
    EXPECT_EQ(Second.wait(10s), 1);
    EXPECT_EQ(
        Second.err(),
        "wasmedge agent: session \"lock\" is in use by another command\n");

    EXPECT_EQ(ask(Port, runRequest("SECRET-MESSAGE")).rfind("HTTP/1.1 401 ", 0),
              0U);
    const std::string Answer =
        ask(Port, runRequest("SECRET-MESSAGE",
                             "Authorization: Bearer " + Token + "\r\n"));
    EXPECT_NE(Answer.find("SECRET-REPLY"), std::string::npos) << Answer;
    Tool.signal(SIGTERM);
    EXPECT_EQ(Tool.wait(15s), 0);
    EXPECT_EQ(Tool.err().find("SECRET"), std::string::npos) << Tool.err();
    EXPECT_EQ(Tool.out(), "");
  }

  // 6. A second signal exits 130 while an agent does not stop.
  {
    ToolProcess Tool(ArgsFor("second"), Dir.Path);
    const uint16_t Port = Tool.servePort();
    ASSERT_NE(Port, 0);
    const int Run = sendTo(Port, runRequest("early-spin"));
    const auto Until = std::chrono::steady_clock::now() + 10s;
    while (ask(Port, "GET /v1/session/status HTTP/1.1\r\n"
                     "Host: 127.0.0.1\r\n\r\n")
                   .find("running") == std::string::npos &&
           std::chrono::steady_clock::now() < Until) {
      std::this_thread::sleep_for(10ms);
    }
    Tool.signal(SIGTERM);
    // The server handled the signal once it accepts no more connections.
    for (int Fd = connectTo(Port);
         Fd >= 0 && std::chrono::steady_clock::now() < Until;
         Fd = connectTo(Port)) {
      ::close(Fd);
      std::this_thread::sleep_for(10ms);
    }
    Tool.signal(SIGTERM);
    EXPECT_EQ(Tool.wait(3s), 130) << Tool.err();
    ::close(Run);
  }

  // 7. A signal before the server is ready exits 0 at once.
  for (const int Signal : {SIGTERM, SIGINT}) {
    auto Args = ArgsFor("loop");
    Args.back() = writeFile(Dir.Path / "loop.wasm", loopingAgent());
    ToolProcess Tool(Args, Dir.Path);
    const auto Until = std::chrono::steady_clock::now() + 10s;
    while (Tool.err().find("experimental") == std::string::npos &&
           std::chrono::steady_clock::now() < Until) {
      std::this_thread::sleep_for(10ms);
    }
    // The agent is loaded now, and its start code comes next.
    std::this_thread::sleep_for(100ms);
    Tool.signal(Signal);
    EXPECT_EQ(Tool.wait(3s), 0) << Tool.err();
    EXPECT_EQ(Tool.err().find("Serving on"), std::string::npos) << Tool.err();
  }

  // 8. The line has the address that is bound, with brackets for IPv6.
  const auto HostFor = [&](const char *Address) {
    auto Args = ArgsFor("host");
    Args[1] = Address;
    ToolProcess Tool(Args, Dir.Path);
    const auto [Host, Port] = Tool.serveAddress();
    EXPECT_NE(Port, 0);
    Tool.signal(SIGTERM);
    EXPECT_EQ(Tool.wait(3s), 0) << Tool.err();
    return Host;
  };
  {
    const std::string Host = HostFor("localhost:0");
    EXPECT_TRUE(Host == "[::1]" || Host.rfind("127.", 0) == 0) << Host;
    const int Fd = ::socket(AF_INET6, SOCK_STREAM, 0);
    sockaddr_in6 Address{};
    Address.sin6_family = AF_INET6;
    Address.sin6_addr = in6addr_loopback;
    const bool HasV6 =
        Fd >= 0 && ::bind(Fd, reinterpret_cast<sockaddr *>(&Address),
                          sizeof(Address)) == 0;
    if (Fd >= 0) {
      ::close(Fd);
    }
    if (HasV6) {
      EXPECT_EQ(HostFor("[::1]:0"), "[::1]");
    }
  }
#endif
}

} // namespace
