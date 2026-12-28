// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "agentrig.h"
#include "common/span.h"
#include "common/types.h"
#include "core/inference.h"
#include "core/run.h"
#include "core/session.h"
#include "core/text.h"
#include "driver/gueststreams.h"
#include "driver/runner.h"
#include "driver/stopsignals.h"
#include "fixtures.h"
#include "options/options.h"
#include "system/wake.h"
#include "testserver.h"
#include "tools/registry.h"
#include "tools/store.h"
#include "wit/lines.h"

#include <gtest/gtest.h>
#include <simdjson.h>
#include <spdlog/sinks/ostream_sink.h>
#include <spdlog/spdlog.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace WasmEdge;
using namespace WasmEdge::Agent;
using namespace std::literals;
using AgentTest::agentFixture04;
using AgentTest::agentFixture05;
using AgentTest::AgentRig;
using AgentTest::failingProvider;
using AgentTest::labellingAgent;
using AgentTest::makeModels;
using AgentTest::provider04;
using AgentTest::runAgent;
using AgentTest::SeenRequest;
using AgentTest::ServerScript;
using AgentTest::ServerStep;
using AgentTest::TestServer;
using AgentTest::toolsKit;
using AgentTest::tooNewAgent;
using AgentTest::wrongCompact;

constexpr std::string_view SseHead =
    "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n\r\n";
constexpr std::string_view ChunkedSseHead =
    "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
    "Transfer-Encoding: chunked\r\n\r\n";

std::string chunked(std::string_view Data) {
  char Size[32];
  std::snprintf(Size, sizeof(Size), "%zx\r\n", Data.size());
  return std::string(Size) + std::string(Data) + "\r\n";
}

std::string textFrame(std::string_view Text) {
  return R"(data: {"model":"m","choices":[{"index":0,"delta":{"content":")" +
         std::string(Text) + "\"}}]}\n\n";
}

ServerScript respond(std::vector<ServerStep> Steps) {
  ServerScript Script;
  Script.Steps = std::move(Steps);
  return Script;
}

// The two text pieces of the hello reply, H-e-l and lo; the first is built
// from parts so that codespell does not read it as a typo.
const std::vector<std::string> HelloPieces{std::string("H") + "el", "lo"};

// The text frames of Pieces, a stop frame and [DONE].
ServerScript replyScript(const std::vector<std::string> &Pieces) {
  std::string Frames;
  for (const auto &Piece : Pieces) {
    Frames += textFrame(Piece);
  }
  return respond(
      {ServerStep::send(std::string(SseHead)),
       ServerStep::send(
           Frames + R"(data: {"model":"m","choices":[{"index":0,"delta":{},)"
                    R"("finish_reason":"stop"}]})"
                    "\n\ndata: [DONE]\n\n")});
}

ServerScript helloScript() { return replyScript(HelloPieces); }

AgentRig serverRig(const TestServer &Server,
                   std::optional<OpenAIApi> Api = OpenAIApi::Chat) {
  return AgentRig(makeModels(
      "m", "http://127.0.0.1:" + std::to_string(Server.port()) + "/v1", Api));
}

// A port with no listener.
uint16_t closedPort() {
  TestServer Closed;
  return Closed.port();
}

struct CloseFile {
  void operator()(std::FILE *Stream) const { std::fclose(Stream); }
};
using FilePtr = std::unique_ptr<std::FILE, CloseFile>;

std::string contents(std::FILE *Stream) {
  std::string Result;
  std::rewind(Stream);
  for (int C = std::fgetc(Stream); C != EOF; C = std::fgetc(Stream)) {
    Result += static_cast<char>(C);
  }
  return Result;
}

struct Driven {
  int Status = -1;
  std::string Out, Err;
  std::vector<SessionEntry> Entries;
};

// Run Wasm through runAgent, with default bound to the server at Port and In
// as the input. A Sessions directory keeps the session for the next call.
Driven drive(Span<const Byte> Wasm, AgentOptions Options, uint16_t Port,
             std::string_view In = {},
             std::chrono::milliseconds Grace = std::chrono::seconds(10),
             std::FILE *InFile = nullptr,
             std::chrono::milliseconds DefaultLimit = std::chrono::minutes(30),
             std::optional<OpenAIApi> Api = OpenAIApi::Chat,
             const std::filesystem::path *Sessions = nullptr) {
  Driven Res;
  AgentTest::TempDir Dir;
  std::filesystem::create_directories(Dir.Path);
  Options.AgentPath = (Dir.Path / "fixture.wasm").string();
  {
    std::ofstream File(Options.AgentPath, std::ios::binary);
    File.write(reinterpret_cast<const char *>(Wasm.data()),
               static_cast<std::streamsize>(Wasm.size()));
  }
  auto Store = SessionStore::open(Sessions != nullptr ? *Sessions
                                                      : Dir.Path / "sessions",
                                  "main"sv, "fixture", false);
  if (!Store) {
    ADD_FAILURE() << Store.error();
    return Res;
  }
  FilePtr Out(std::tmpfile()), Err(std::tmpfile()), Input(std::tmpfile());
  std::fwrite(In.data(), 1, In.size(), Input.get());
  std::rewind(Input.get());
  RunnerIo Io;
  Io.Out = Out.get();
  Io.Err = Err.get();
  Io.In = InFile != nullptr ? InFile : Input.get();
  Io.Grace = Grace;
  Io.DefaultLimit = DefaultLimit;
  Res.Status = runAgent(
      Options,
      makeModels("m", "http://127.0.0.1:" + std::to_string(Port) + "/v1", Api),
      **Store, Io);
  Res.Out = contents(Out.get());
  Res.Err = contents(Err.get());
  Res.Entries = (*Store)->read(0, SessionStore::MaxReadPage);
  return Res;
}

// Ignores SIGINT, and raises it from a thread After the runner installed
// its handler, then runs Then.
class InterruptAfter {
public:
  InterruptAfter(std::chrono::milliseconds After,
                 std::function<void()> Then = {},
                 std::function<bool()> Ready = {}) {
    struct sigaction Ignore = {};
    Ignore.sa_handler = SIG_IGN;
    sigemptyset(&Ignore.sa_mask);
    Ignored = sigaction(SIGINT, &Ignore, &Saved) == 0;
    Raiser = std::thread(
        [After, Then = std::move(Then), Ready = std::move(Ready)]() {
          const auto Until = std::chrono::steady_clock::now() + 5s;
          while (std::chrono::steady_clock::now() < Until) {
            struct sigaction Current = {};
            sigaction(SIGINT, nullptr, &Current);
            if (Current.sa_handler != SIG_IGN && (!Ready || Ready())) {
              break;
            }
            std::this_thread::sleep_for(10ms);
          }
          std::this_thread::sleep_for(After);
          std::raise(SIGINT);
          if (Then) {
            Then();
          }
        });
  }
  // Joins the thread; true when the runner restored SIG_IGN.
  bool finish() {
    Raiser.join();
    struct sigaction Restored = {};
    sigaction(SIGINT, &Saved, &Restored);
    return Ignored && Restored.sa_handler == SIG_IGN;
  }

private:
  struct sigaction Saved = {};
  bool Ignored = false;
  std::thread Raiser;
};

AgentOptions withMessage(std::string Message) {
  AgentOptions Options;
  Options.Message = std::move(Message);
  return Options;
}

template <typename L> void checkChat(Span<const Byte> Wasm) {
  // The server streams the hello pieces and [DONE].
  {
    TestServer Server;
    AgentRig Rig = serverRig(Server);
    ASSERT_TRUE(Rig.load(Wasm));
    Server.expect(helloScript());
    auto Res = runAgent<L>(Rig, "c1", "hello");
    EXPECT_EQ(Res.Texts, HelloPieces);
    ASSERT_TRUE(Res.Outcome);
    ASSERT_TRUE(*Res.Outcome);
    EXPECT_EQ((*Res.Outcome)->End.Case, Finish::Kind::Done);
    const auto Seen = Server.requests();
    ASSERT_EQ(Seen.size(), 1U);
    EXPECT_EQ(Seen[0].Head.rfind("POST /v1/chat/completions HTTP/1.1\r\n", 0),
              0U);
  }

  // A 401 gives model-refused with not-authenticated.
  {
    TestServer Server;
    AgentRig Rig = serverRig(Server);
    ASSERT_TRUE(Rig.load(Wasm));
    const std::string Body =
        R"({"error":{"message":"Incorrect API key","code":"invalid_api_key"}})";
    Server.expect(respond({ServerStep::send(
        "HTTP/1.1 401 Unauthorized\r\nContent-Type: application/json\r\n"
        "Content-Length: " +
        std::to_string(Body.size()) + "\r\n\r\n" + Body)}));
    auto Res = runAgent<L>(Rig, "c2", "hello");
    ASSERT_TRUE(Res.Outcome);
    ASSERT_FALSE(*Res.Outcome);
    EXPECT_EQ(Res.Outcome->error().Case, RunError::Kind::ModelRefused);
    EXPECT_EQ(Res.Outcome->error().Refused.Case,
              RequestError::Kind::NotAuthenticated);
  }

  // A stream cut after one frame gives model-failed.
  {
    TestServer Server;
    AgentRig Rig = serverRig(Server);
    ASSERT_TRUE(Rig.load(Wasm));
    Server.expect(respond({ServerStep::send(std::string(ChunkedSseHead)),
                           ServerStep::send(chunked(textFrame("Hi"))),
                           ServerStep::sleep(100ms), ServerStep::close()}));
    auto Res = runAgent<L>(Rig, "c3", "hello");
    EXPECT_EQ(Res.Texts, (std::vector<std::string>{"Hi"}));
    ASSERT_TRUE(Res.Outcome);
    ASSERT_FALSE(*Res.Outcome);
    EXPECT_EQ(Res.Outcome->error().Case, RunError::Kind::ModelFailed);
    EXPECT_EQ(Res.Outcome->error().Failure.Case,
              GenerationError::Kind::TemporarilyUnavailable);
  }

  // A drop of the events ends the call and closes the connection.
  {
    TestServer Server;
    AgentRig Rig = serverRig(Server);
    ASSERT_TRUE(Rig.load(Wasm));
    std::vector<ServerStep> Steps{ServerStep::send(std::string(SseHead))};
    for (int I = 0; I < 300; ++I) {
      Steps.push_back(ServerStep::send(textFrame("x")));
      Steps.push_back(ServerStep::sleep(100ms));
    }
    Server.expect(respond(std::move(Steps)));
    auto Res = runAgent<L>(Rig, "c4", "hello", std::nullopt, 1);
    EXPECT_EQ(Res.Texts, (std::vector<std::string>{"x"}));
    ASSERT_TRUE(Res.Outcome);
    ASSERT_FALSE(*Res.Outcome);
    EXPECT_EQ(Res.Outcome->error().Case, RunError::Kind::Cancelled);
    EXPECT_EQ(Server.requests().size(), 1U);
    ASSERT_TRUE(Res.DroppedAt);
    EXPECT_LT(std::chrono::steady_clock::now() - *Res.DroppedAt, 2s);
  }

  // A message that ends with ? finishes input-required.
  {
    TestServer Server;
    AgentRig Rig = serverRig(Server);
    ASSERT_TRUE(Rig.load(Wasm));
    Server.expect(helloScript());
    auto Res = runAgent<L>(Rig, "c5", "hello?");
    ASSERT_TRUE(Res.Outcome);
    ASSERT_TRUE(*Res.Outcome);
    EXPECT_EQ((*Res.Outcome)->End.Case, Finish::Kind::InputRequired);
  }

  // A freeform tool call streams its unwrapped input.
  {
    TestServer Server;
    AgentRig Rig = serverRig(Server);
    ASSERT_TRUE(Rig.load(Wasm));
    const std::string Head =
        R"(data: {"model":"m","choices":[{"index":0,"delta":{"tool_calls":[)";
    Server.expect(respond(
        {ServerStep::send(std::string(SseHead)),
         ServerStep::send(
             Head +
             R"({"index":0,"id":"c1","type":"function","function":{)"
             R"("name":"apply_patch","arguments":"{\"input\":\"*** pa"}}]}}]})"
             "\n\n" +
             Head +
             R"({"index":0,"function":{"arguments":"tch\"}"}}]}}]})"
             "\n\n"
             R"(data: {"model":"m","choices":[{"index":0,"delta":{},)"
             R"("finish_reason":"tool_calls"}]})"
             "\n\ndata: [DONE]\n\n")}));
    auto Res = runAgent<L>(Rig, "c6", "freeform");
    EXPECT_EQ(Res.Texts, (std::vector<std::string>{"*** pa", "tch"}));
    ASSERT_TRUE(Res.Outcome);
    EXPECT_TRUE(*Res.Outcome);
    const auto Seen = Server.requests();
    ASSERT_EQ(Seen.size(), 1U);
    EXPECT_NE(Seen[0].Body.find("apply_patch"), std::string::npos);
  }

  // The text of a native freeform call is not unwrapped, and the text of a
  // wrapped one is.
  {
    TestServer Server;
    AgentRig Rig = serverRig(Server, std::nullopt);
    ASSERT_TRUE(Rig.load(Wasm));
    ServerScript Script;
    Script.Connections = 3;
    Script.Answer = [Native = true](const SeenRequest &Request) mutable {
      if (Request.Head.rfind("POST /v1/responses ", 0) != 0) {
        return std::vector<ServerStep>{ServerStep::send(
            std::string(SseHead) +
            R"(data: {"model":"m","choices":[{"index":0,"delta":{)"
            R"("tool_calls":[{"index":0,"id":"c2","type":"function",)"
            R"("function":{"name":"apply_patch",)"
            R"("arguments":"{\"input\":\"x\"}"}}]}}]})"
            "\n\n"
            R"(data: {"model":"m","choices":[{"index":0,"delta":{},)"
            R"("finish_reason":"tool_calls"}]})"
            "\n\ndata: [DONE]\n\n")};
      }
      if (!std::exchange(Native, false)) {
        return std::vector<ServerStep>{ServerStep::send(
            "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n")};
      }
      return std::vector<ServerStep>{ServerStep::send(
          std::string(SseHead) +
          R"(data: {"type":"response.output_item.added","output_index":0,)"
          R"("item":{"type":"custom_tool_call","id":"i1","call_id":"c1",)"
          R"("name":"apply_patch","input":""}})"
          "\n\n"
          R"(data: {"type":"response.custom_tool_call_input.delta",)"
          R"("output_index":0,"delta":"{\"input\":\"x\"}"})"
          "\n\n"
          R"(data: {"type":"response.output_item.done","output_index":0,)"
          R"("item":{"type":"custom_tool_call","id":"i1","call_id":"c1",)"
          R"("name":"apply_patch","input":"{\"input\":\"x\"}"}})"
          "\n\n"
          R"(data: {"type":"response.completed","response":{"output":[]}})"
          "\n\n")};
    };
    Server.expect(std::move(Script));
    auto First = runAgent<L>(Rig, "n1", "freeform");
    EXPECT_EQ(First.Texts, (std::vector<std::string>{R"({"input":"x"})"}));
    ASSERT_TRUE(First.Outcome);
    EXPECT_TRUE(*First.Outcome);
    auto Second = runAgent<L>(Rig, "n2", "freeform");
    EXPECT_EQ(Second.Texts, (std::vector<std::string>{"x"}));
    ASSERT_TRUE(Second.Outcome);
    EXPECT_TRUE(*Second.Outcome);
    const auto Seen = Server.requests();
    ASSERT_EQ(Seen.size(), 3U);
    EXPECT_NE(Seen[0].Body.find(R"("type":"custom")"), std::string::npos);
    EXPECT_NE(Seen[2].Body.find(R"("type":"function")"), std::string::npos);
  }

  // An err on messages-done gives messages-incomplete with its text.
  {
    TestServer Server;
    AgentRig Rig = serverRig(Server);
    ASSERT_TRUE(Rig.load(Wasm));
    auto Res = runAgent<L>(Rig, "c7", "incomplete");
    ASSERT_TRUE(Res.Outcome);
    ASSERT_FALSE(*Res.Outcome);
    EXPECT_EQ(Res.Outcome->error().Case, RunError::Kind::ModelRefused);
    EXPECT_EQ(Res.Outcome->error().Refused.Case,
              RequestError::Kind::MessagesIncomplete);
    EXPECT_EQ(Res.Outcome->error().Refused.Text, "cut");
    EXPECT_TRUE(Server.requests().empty());
  }

  // A model that the host no longer knows gives other("unknown model").
  {
    TestServer Server;
    AgentRig Rig = serverRig(Server);
    ASSERT_TRUE(Rig.load(Wasm));
    auto Res = runAgent<L>(Rig, "c8", "unknown", std::nullopt, std::nullopt,
                           [&Rig](const RunEvent &) {
                             EXPECT_TRUE(Rig.Host->modelHandles().remove(1));
                           });
    EXPECT_EQ(Res.Texts, (std::vector<std::string>{"opened"}));
    ASSERT_TRUE(Res.Outcome);
    ASSERT_FALSE(*Res.Outcome);
    EXPECT_EQ(Res.Outcome->error().Case, RunError::Kind::ModelRefused);
    EXPECT_EQ(Res.Outcome->error().Refused.Case, RequestError::Kind::Other);
    EXPECT_EQ(Res.Outcome->error().Refused.Text, "unknown model");
    EXPECT_TRUE(Server.requests().empty());
  }
}

template <typename L> void checkDriver(Span<const Byte> Wasm) {
  // 1. A reply Hi prints Hi.
  {
    TestServer Server;
    Server.expect(replyScript({"Hi"}));
    auto Res = drive(Wasm, withMessage("hello"), Server.port());
    EXPECT_EQ(Res.Status, 0) << Res.Err;
    EXPECT_EQ(Res.Out, "Hi\n");
  }

  // 2. A message that ends with ? gives 3.
  {
    TestServer Server;
    Server.expect(replyScript({"Hi"}));
    auto Res = drive(Wasm, withMessage("hello?"), Server.port());
    EXPECT_EQ(Res.Status, 3) << Res.Err;
  }

  // 3. nomodel gives 1 and names the alias.
  {
    auto Res = drive(Wasm, withMessage("nomodel"), closedPort());
    EXPECT_EQ(Res.Status, 1);
    EXPECT_NE(Res.Err.find("missing"), std::string::npos) << Res.Err;
  }

  // 4. trap gives 1 and names the trap.
  {
    auto Res = drive(Wasm, withMessage("trap"), closedPort());
    EXPECT_EQ(Res.Status, 1);
    EXPECT_NE(Res.Err.find("unreachable"), std::string::npos) << Res.Err;
  }

  // 5. leak returns long before the settle limit.
  {
    const auto Start = std::chrono::steady_clock::now();
    auto Res = drive(Wasm, withMessage("leak"), closedPort());
    EXPECT_LT(std::chrono::steady_clock::now() - Start, 8s);
    EXPECT_EQ(Res.Status, 0) << Res.Err;
  }

  // 6. Loop mode: two runs, the status of the last.
  {
    TestServer Server;
    auto Script = replyScript({"Hi"});
    Script.Connections = 2;
    Server.expect(std::move(Script));
    auto Res = drive(Wasm, AgentOptions{}, Server.port(), "a\n\nb?\n");
    EXPECT_EQ(Res.Status, 3) << Res.Err;
    EXPECT_EQ(Server.requests().size(), 2U);
  }

  // 7. --json-events prints JSON lines, the outcome last.
  {
    TestServer Server;
    Server.expect(replyScript({"Hi"}));
    auto Options = withMessage("hello");
    Options.JsonEvents = true;
    auto Res = drive(Wasm, Options, Server.port());
    EXPECT_EQ(Res.Status, 0) << Res.Err;
    simdjson::dom::parser Parser;
    std::string_view Type;
    size_t Lines = 0;
    std::string_view Rest = Res.Out;
    while (!Rest.empty()) {
      const auto End = Rest.find('\n');
      ASSERT_NE(End, std::string_view::npos) << Res.Out;
      const std::string Line(Rest.substr(0, End));
      Rest.remove_prefix(End + 1);
      simdjson::dom::element Doc;
      ASSERT_EQ(Parser.parse(Line).get(Doc), simdjson::SUCCESS) << Line;
      ASSERT_EQ(Doc["type"].get(Type), simdjson::SUCCESS) << Line;
      ++Lines;
    }
    EXPECT_GE(Lines, 2U);
    EXPECT_EQ(Type, "outcome");
  }

  // 8. A Ctrl-C while chat waits for the head cancels the run.
  {
    TestServer Server;
    Server.expect(respond({ServerStep::sleep(10s)}));
    InterruptAfter Interrupt(300ms, {},
                             [&Server]() { return Server.received(); });
    const auto Start = std::chrono::steady_clock::now();
    auto Res = drive(Wasm, withMessage("hello"), Server.port());
    const auto Took = std::chrono::steady_clock::now() - Start;
    EXPECT_TRUE(Interrupt.finish());
    EXPECT_EQ(Res.Status, 1);
    EXPECT_LT(Took, 5s);
    EXPECT_NE(Res.Err.find("cancelled"), std::string::npos) << Res.Err;
  }

  // 9. The driver deadline cancels a stream that never ends.
  {
    TestServer Server;
    std::vector<ServerStep> Steps{ServerStep::send(std::string(SseHead))};
    for (int I = 0; I < 300; ++I) {
      Steps.push_back(ServerStep::send(textFrame("x")));
      Steps.push_back(ServerStep::sleep(100ms));
    }
    Server.expect(respond(std::move(Steps)));
    auto Options = withMessage("hello");
    Options.MaxDurationSeconds = 1;
    const auto Start = std::chrono::steady_clock::now();
    auto Res = drive(Wasm, Options, Server.port(), {}, 1s);
    EXPECT_LT(std::chrono::steady_clock::now() - Start, 15s);
    EXPECT_EQ(Res.Status, 1);
    EXPECT_NE(Res.Err.find("cancelled"), std::string::npos) << Res.Err;
  }

  // 10. A Ctrl-C at the loop-mode read ends the loop before a line comes.
  {
    std::array<int, 2> Fds;
    ASSERT_EQ(::pipe(Fds.data()), 0);
    FilePtr Input(::fdopen(Fds[0], "r"));
    ASSERT_TRUE(Input);
    const int Writer = Fds[1];
    InterruptAfter Interrupt(300ms, [Writer]() {
      std::this_thread::sleep_for(100ms);
      [[maybe_unused]] const auto Wrote = ::write(Writer, "hello\n", 6);
      ::close(Writer);
    });
    const auto Start = std::chrono::steady_clock::now();
    auto Res = drive(Wasm, AgentOptions{}, closedPort(), {}, 10s, Input.get());
    const auto Took = std::chrono::steady_clock::now() - Start;
    EXPECT_TRUE(Interrupt.finish());
    EXPECT_EQ(Res.Status, 1);
    EXPECT_LT(Took, 5s);
    EXPECT_TRUE(Res.Entries.empty());
    EXPECT_NE(Res.Err.find("interrupted"), std::string::npos) << Res.Err;
  }

  // 11. --compact leaves a fixture.compact entry.
  {
    auto Options = withMessage("focus");
    Options.Compact = true;
    auto Res = drive(Wasm, Options, closedPort());
    EXPECT_EQ(Res.Status, 0) << Res.Err;
    ASSERT_EQ(Res.Entries.size(), 1U);
    EXPECT_EQ(Res.Entries[0].Kind, "fixture.compact");
  }
}

TEST(AgentRunTest, Driver) {
  // Test runAgent, for both fixtures unless a case says otherwise.
  // 1. A reply Hi prints Hi on Out, and the status is 0.
  // 2. A message that ends with ? gives 3.
  // 3. nomodel gives 1, and Err names missing.
  // 4. trap gives 1, and Err holds the trap.
  // 5. leak keeps a session.follow stream past its outcome and gives 0
  //    within 3 s, long before the 10 s settle limit.
  // 6. Loop mode over a, an empty line and b? runs twice and gives 3.
  // 7. Each line of --json-events parses, and the last is the outcome.
  // 8. A Ctrl-C before acceptance gives 1 within 5 s, with cancelled.
  // 9. The driver deadline ends a stream that never ends, with 1.
  // 10. A Ctrl-C at the loop-mode read gives 1, and no run starts.
  // 11. --compact leaves a fixture.compact entry and gives 0.
  // 12. TooNewAgent gives 1 and names its run export and the imports.
  // 13. A run export of another type is refused with the shape message.
  // 14. --compact on an agent with no compact export gives 1.
  // 15. An agent with no run export, or a run of another line, gives 1
  //     and names the lines that this host serves.
  // 16. --compact on a compact export of another type gives 1 with the
  //     shape message.
  // 17. --effort turbo is a usage error on 0.4 and reaches the 0.5 agent.
  // 18. The first run instantiates the agent once.
  // 19. With no api setting, a text reply of /responses prints its text.

  // The agent of cases 13 and 14: a run with the right labels and a u32
  // result, and no compact.
  // (component
  //   (core module $m
  //     (memory (export "mem") 1)
  //     (func (export "run") (param i32 i32 i32 i32) (result i32)
  //       i32.const 0)
  //     (func (export "realloc") (param i32 i32 i32 i32) (result i32)
  //       i32.const 0))
  //   (core instance $i (instantiate $m))
  //   (func $run (param "message" string) (param "options" string)
  //     (result u32)
  //     (canon lift (core func $i "run") (memory $i "mem")
  //       (realloc (func $i "realloc"))))
  //   (instance $run-inst (export "run" (func $run)))
  //   (export "cosmonic:agent/run@0.5.0" (instance $run-inst)))
  std::array<WasmEdge::Byte, 262> WrongShape{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x4e, 0x00, 0x61,
      0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x01, 0x60, 0x04, 0x7f,
      0x7f, 0x7f, 0x7f, 0x01, 0x7f, 0x03, 0x03, 0x02, 0x00, 0x00, 0x05, 0x03,
      0x01, 0x00, 0x01, 0x07, 0x17, 0x03, 0x03, 0x6d, 0x65, 0x6d, 0x02, 0x00,
      0x03, 0x72, 0x75, 0x6e, 0x00, 0x00, 0x07, 0x72, 0x65, 0x61, 0x6c, 0x6c,
      0x6f, 0x63, 0x00, 0x01, 0x0a, 0x0b, 0x02, 0x04, 0x00, 0x41, 0x00, 0x0b,
      0x04, 0x00, 0x41, 0x00, 0x0b, 0x00, 0x09, 0x04, 0x6e, 0x61, 0x6d, 0x65,
      0x00, 0x02, 0x01, 0x6d, 0x02, 0x04, 0x01, 0x00, 0x00, 0x00, 0x07, 0x17,
      0x01, 0x40, 0x02, 0x07, 0x6d, 0x65, 0x73, 0x73, 0x61, 0x67, 0x65, 0x73,
      0x07, 0x6f, 0x70, 0x74, 0x69, 0x6f, 0x6e, 0x73, 0x73, 0x00, 0x79, 0x06,
      0x1d, 0x03, 0x00, 0x00, 0x01, 0x00, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x02,
      0x01, 0x00, 0x03, 0x6d, 0x65, 0x6d, 0x00, 0x00, 0x01, 0x00, 0x07, 0x72,
      0x65, 0x61, 0x6c, 0x6c, 0x6f, 0x63, 0x08, 0x0a, 0x01, 0x00, 0x00, 0x00,
      0x02, 0x03, 0x00, 0x04, 0x01, 0x00, 0x05, 0x0a, 0x01, 0x01, 0x01, 0x00,
      0x03, 0x72, 0x75, 0x6e, 0x01, 0x00, 0x0b, 0x1e, 0x01, 0x00, 0x18, 0x63,
      0x6f, 0x73, 0x6d, 0x6f, 0x6e, 0x69, 0x63, 0x3a, 0x61, 0x67, 0x65, 0x6e,
      0x74, 0x2f, 0x72, 0x75, 0x6e, 0x40, 0x30, 0x2e, 0x35, 0x2e, 0x30, 0x05,
      0x00, 0x00, 0x00, 0x36, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65,
      0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x06, 0x00, 0x11, 0x01,
      0x00, 0x01, 0x6d, 0x01, 0x06, 0x00, 0x12, 0x01, 0x00, 0x01, 0x69, 0x01,
      0x07, 0x01, 0x01, 0x00, 0x03, 0x72, 0x75, 0x6e, 0x01, 0x0c, 0x05, 0x01,
      0x00, 0x08, 0x72, 0x75, 0x6e, 0x2d, 0x69, 0x6e, 0x73, 0x74};
  checkDriver<Line04>(agentFixture04());
  checkDriver<Line05>(agentFixture05());

  // 12. TooNewAgent is refused at the link.
  {
    auto Res = drive(tooNewAgent(), withMessage("hello"), closedPort());
    EXPECT_EQ(Res.Status, 1);
    EXPECT_NE(Res.Err.find("cosmonic:agent/run@0.5.0#run"), std::string::npos)
        << Res.Err;
    EXPECT_NE(Res.Err.find("do not match"), std::string::npos) << Res.Err;
  }

  // 13. WrongShape is refused before its run starts.
  {
    auto Res = drive(WrongShape, withMessage("hello"), closedPort());
    EXPECT_EQ(Res.Status, 1);
    EXPECT_NE(Res.Err.find("cosmonic:agent/run@0.5.0#run, but its shape does "
                           "not match cosmonic:agent 0.5.0"),
              std::string::npos)
        << Res.Err;
  }

  // 14. WrongShape has no compact export.
  {
    auto Options = withMessage("focus");
    Options.Compact = true;
    auto Res = drive(WrongShape, Options, closedPort());
    EXPECT_EQ(Res.Status, 1);
    EXPECT_NE(Res.Err.find("fixture.wasm does not export compact"),
              std::string::npos)
        << Res.Err;
  }

  // 15. An empty component, and a run export of cosmonic:agent 0.6.0.
  {
    // (component)
    std::array<WasmEdge::Byte, 8> Empty{0x00, 0x61, 0x73, 0x6d,
                                        0x0d, 0x00, 0x01, 0x00};
    auto Res = drive(Empty, withMessage("hello"), closedPort());
    EXPECT_EQ(Res.Status, 1);
    EXPECT_NE(Res.Err.find("exports nothing, and this host serves "
                           "cosmonic:agent 0.4 and 0.5"),
              std::string::npos)
        << Res.Err;
  }
  {
    // (component
    //   (core module $m (func (export "run")))
    //   (core instance $i (instantiate $m))
    //   (func $run (canon lift (core func $i "run")))
    //   (instance $run-inst (export "run" (func $run)))
    //   (export "cosmonic:agent/run@0.6.0" (instance $run-inst)))
    std::array<WasmEdge::Byte, 186> NextLine{
        0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x2c, 0x00, 0x61,
        0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60, 0x00, 0x00,
        0x03, 0x02, 0x01, 0x00, 0x07, 0x07, 0x01, 0x03, 0x72, 0x75, 0x6e, 0x00,
        0x00, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b, 0x00, 0x09, 0x04, 0x6e, 0x61,
        0x6d, 0x65, 0x00, 0x02, 0x01, 0x6d, 0x02, 0x04, 0x01, 0x00, 0x00, 0x00,
        0x07, 0x05, 0x01, 0x40, 0x00, 0x01, 0x00, 0x06, 0x09, 0x01, 0x00, 0x00,
        0x01, 0x00, 0x03, 0x72, 0x75, 0x6e, 0x08, 0x06, 0x01, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x05, 0x0a, 0x01, 0x01, 0x01, 0x00, 0x03, 0x72, 0x75, 0x6e,
        0x01, 0x00, 0x0b, 0x1e, 0x01, 0x00, 0x18, 0x63, 0x6f, 0x73, 0x6d, 0x6f,
        0x6e, 0x69, 0x63, 0x3a, 0x61, 0x67, 0x65, 0x6e, 0x74, 0x2f, 0x72, 0x75,
        0x6e, 0x40, 0x30, 0x2e, 0x36, 0x2e, 0x30, 0x05, 0x00, 0x00, 0x00, 0x36,
        0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e,
        0x61, 0x6d, 0x65, 0x01, 0x06, 0x00, 0x11, 0x01, 0x00, 0x01, 0x6d, 0x01,
        0x06, 0x00, 0x12, 0x01, 0x00, 0x01, 0x69, 0x01, 0x07, 0x01, 0x01, 0x00,
        0x03, 0x72, 0x75, 0x6e, 0x01, 0x0c, 0x05, 0x01, 0x00, 0x08, 0x72, 0x75,
        0x6e, 0x2d, 0x69, 0x6e, 0x73, 0x74};
    auto Res = drive(NextLine, withMessage("hello"), closedPort());
    EXPECT_EQ(Res.Status, 1);
    EXPECT_NE(Res.Err.find("exports cosmonic:agent/run@0.6.0#run, and this "
                           "host serves cosmonic:agent 0.4 and 0.5"),
              std::string::npos)
        << Res.Err;
  }

  // 16. WrongCompact takes focus as a string.
  {
    auto Options = withMessage("focus");
    Options.Compact = true;
    auto Res = drive(wrongCompact(), Options, closedPort());
    EXPECT_EQ(Res.Status, 1);
    EXPECT_NE(Res.Err.find("cosmonic:agent/compact@0.5.0#compact, but its "
                           "shape does not match cosmonic:agent 0.5.0"),
              std::string::npos)
        << Res.Err;
  }

  // 17. --effort turbo on both lines.
  {
    auto Options = withMessage("effort");
    Options.Effort = "turbo";
    auto Res04 = drive(agentFixture04(), Options, closedPort());
    EXPECT_EQ(Res04.Status, 2);
    EXPECT_NE(Res04.Err.find("cosmonic:agent 0.4"), std::string::npos)
        << Res04.Err;
    auto Res05 = drive(agentFixture05(), Options, closedPort());
    EXPECT_EQ(Res05.Status, 0) << Res05.Err;
    EXPECT_EQ(Res05.Out, "turbo\n");
  }

  // 18. One debug line per instantiation.
  {
    std::ostringstream Log;
    auto Logger = std::make_shared<spdlog::logger>(
        "agent-run-lines",
        std::make_shared<spdlog::sinks::ostream_sink_mt>(Log));
    Logger->set_level(spdlog::level::debug);
    const auto Previous = spdlog::default_logger();
    spdlog::set_default_logger(Logger);
    auto Res = drive(agentFixture05(), withMessage("effort"), closedPort());
    spdlog::set_default_logger(Previous);
    EXPECT_EQ(Res.Status, 0) << Res.Err;
    const std::string Lines = Log.str();
    size_t Count = 0;
    for (auto At = Lines.find("agent instantiated: "); At != std::string::npos;
         At = Lines.find("agent instantiated: ", At + 1)) {
      ++Count;
    }
    EXPECT_EQ(Count, 1U) << Lines;
  }

  // 19. No api setting.
  {
    TestServer Server;
    Server.expect(respond({ServerStep::send(
        std::string(SseHead) +
        R"(data: {"type":"response.output_text.delta","output_index":0,)"
        R"("content_index":0,"delta":"Hi"})"
        "\n\n"
        R"(data: {"type":"response.completed","response":{"output":[]}})"
        "\n\n")}));
    auto Res = drive(agentFixture05(), withMessage("hello"), Server.port(), {},
                     10s, nullptr, 30min, std::nullopt);
    EXPECT_EQ(Res.Status, 0) << Res.Err;
    EXPECT_EQ(Res.Out, "Hi\n");
    const auto Seen = Server.requests();
    ASSERT_EQ(Seen.size(), 1U);
    EXPECT_EQ(Seen[0].Head.rfind("POST /v1/responses HTTP/1.1\r\n", 0), 0U);
  }
}

// Test the end of the signal handler while a signal is on its way: it does not
// use the wake source after that.
TEST(AgentRunTest, StopSignals) {
  for (int I = 0; I < 200; ++I) {
    const auto Wake = WakeSource::create();
    ASSERT_TRUE(Wake);
    std::thread Raiser;
    {
      const StopSignals Signals(*Wake, {SIGINT});
      Raiser = std::thread([]() { std::raise(SIGINT); });
      while (StopSignals::Count.load() == 0) {
        std::this_thread::yield();
      }
    }
    Wake->drain();
    Raiser.join();
    EXPECT_FALSE(Wake->drain()) << I;
  }
}

// Test the limit of a run without --max-duration.
// 1. Each run of loop mode whose stream never ends is cancelled at a limit
//    of its own, with a line on Err.
// 2. A run with a --max-duration larger than the limit is not cut.
// 3. A run that ends before the limit prints no line.
TEST(AgentRunTest, DefaultLimit) {
  const auto Slow = [](int Frames) {
    std::vector<ServerStep> Steps{ServerStep::send(std::string(SseHead))};
    for (int I = 0; I < Frames; ++I) {
      Steps.push_back(ServerStep::send(textFrame("x")));
      Steps.push_back(ServerStep::sleep(100ms));
    }
    return Steps;
  };
  const auto End = R"(data: {"model":"m","choices":[{"index":0,"delta":{},)"
                   R"("finish_reason":"stop"}]})"
                   "\n\ndata: [DONE]\n\n"s;
  constexpr auto Line = "wasmedge agent: the run reached the default limit of "
                        "30 minutes, pass --max-duration for a longer run\n"sv;

  // 1. Two runs whose streams never end.
  {
    TestServer Server;
    auto Script = respond(Slow(300));
    Script.Connections = 2;
    Server.expect(std::move(Script));
    const auto Start = std::chrono::steady_clock::now();
    auto Res = drive(agentFixture04(), AgentOptions{}, Server.port(), "a\nb\n",
                     10s, nullptr, 1s);
    const auto Took = std::chrono::steady_clock::now() - Start;
    EXPECT_GE(Took, 2s);
    EXPECT_LT(Took, 10s);
    EXPECT_EQ(Res.Status, 1) << Res.Err;
    EXPECT_NE(Res.Err.find("cancelled"), std::string::npos) << Res.Err;
    const auto At = Res.Err.find(Line);
    ASSERT_NE(At, std::string::npos) << Res.Err;
    EXPECT_NE(Res.Err.find(Line, At + 1), std::string::npos) << Res.Err;
    EXPECT_EQ(Server.requests().size(), 2U);
  }

  // 2. A run with a --max-duration larger than the limit.
  {
    TestServer Server;
    auto Steps = Slow(10);
    Steps.push_back(ServerStep::send(End));
    Server.expect(respond(std::move(Steps)));
    auto Options = withMessage("hello");
    Options.MaxDurationSeconds = 60;
    auto Res = drive(agentFixture04(), Options, Server.port(), {}, 10s, nullptr,
                     300ms);
    EXPECT_EQ(Res.Status, 0) << Res.Err;
    EXPECT_EQ(Res.Err.find("default limit"), std::string::npos) << Res.Err;
  }

  // 3. A run that ends before the limit.
  {
    TestServer Server;
    Server.expect(helloScript());
    auto Res = drive(agentFixture04(), withMessage("hello"), Server.port());
    EXPECT_EQ(Res.Status, 0) << Res.Err;
    EXPECT_EQ(Res.Err.find("default limit"), std::string::npos) << Res.Err;
  }
}

// Test the tools interface, with ToolsKit offered as a tool.
// 1. convert of 212 fahrenheit to celsius on the 0.4 fixture prints
//    {"value":100}.
// 2. The same on the 0.5 fixture.
// 3. A tool that does not exist prints unknown-tool.
// 4. With no tool, convert prints unknown-tool.
TEST(AgentRunTest, Tools) {
  AgentTest::TempDir Dir;
  std::filesystem::create_directories(Dir.Path);
  ToolSpec Kit;
  Kit.Path = (Dir.Path / "kit.wasm").string();
  {
    std::ofstream File(Kit.Path, std::ios::binary);
    File.write(reinterpret_cast<const char *>(toolsKit().data()),
               static_cast<std::streamsize>(toolsKit().size()));
  }
  const std::string Convert =
      R"(tool:convert:{"value":212,"from":"fahrenheit","to":"celsius"})";
  auto WithKit = [&Kit](std::string Message) {
    auto Options = withMessage(std::move(Message));
    Options.Tools.push_back(Kit);
    return Options;
  };

  // 1 and 2. convert on both fixtures.
  for (const auto Wasm : {Span<const Byte>(agentFixture04()),
                          Span<const Byte>(agentFixture05())}) {
    auto Res = drive(Wasm, WithKit(Convert), closedPort());
    EXPECT_EQ(Res.Status, 0) << Res.Err;
    EXPECT_EQ(Res.Out, "{\"value\":100}\n");
  }

  // 3. A tool that does not exist.
  {
    auto Res = drive(agentFixture04(), WithKit("tool:nope:{}"), closedPort());
    EXPECT_EQ(Res.Status, 0) << Res.Err;
    EXPECT_EQ(Res.Out, "unknown-tool\n");
  }

  // 4. No tool.
  {
    auto Res =
        drive(agentFixture04(), withMessage("tool:convert:{}"), closedPort());
    EXPECT_EQ(Res.Status, 0) << Res.Err;
    EXPECT_EQ(Res.Out, "unknown-tool\n");
  }
}

TEST(AgentRunTest, Chat) {
  // Test chat, for both fixtures, with default bound to a test server.
  // 1. The pieces H-e-l and lo, then [DONE], give one text-delta for each
  //    and finish done.
  // 2. A 401 gives model-refused with not-authenticated.
  // 3. The head, one frame and a close give model-failed with
  //    temporarily-unavailable.
  // 4. A drop of the events after the first one closes the connection
  //    within 2 s, and the outcome is cancelled.
  // 5. A message that ends with ? finishes input-required.
  // 6. A 0.4 run and a 0.5 run in turn in one store reach the same server.
  // 7. freeform offers apply_patch as a freeform tool, and the arguments of
  //    its call arrive unwrapped, piece by piece.
  // 8. The text of a native freeform call arrives as it is, and after a
  //    fallback the wrapped call arrives unwrapped.
  // 9. incomplete ends the messages with err("cut"): model-refused with
  //    messages-incomplete("cut"), and no request.
  // 10. unknown loses its model handle in the host after open: model-refused
  //     with other("unknown model"), and no request.
  checkChat<Line04>(agentFixture04());
  checkChat<Line05>(agentFixture05());

  // Both lines in one store.
  {
    TestServer Server;
    AgentRig Rig = serverRig(Server);
    ASSERT_TRUE(Rig.load(agentFixture04()));
    Server.expect(helloScript());
    auto Res04 = runAgent<Line04>(Rig, "b1", "hello");
    EXPECT_EQ(Res04.Texts, HelloPieces);
    ASSERT_TRUE(Rig.load(agentFixture05()));
    Server.expect(helloScript());
    auto Res05 = runAgent<Line05>(Rig, "b2", "hello");
    EXPECT_EQ(Res05.Texts, HelloPieces);
    EXPECT_EQ(Server.requests().size(), 2U);
  }
}

// Test reasoning across turns with the Responses API, for both fixtures.
// 1. replay: the second request holds the reasoning item as it was sent,
//    then the function_call, then the function_call_output.
// 2. resume in a new run of the session sends the item again.
// 3. resume with api=chat sends the call and its result, and no encrypted
//    text.
TEST(AgentRunTest, Reasoning) {
  constexpr std::string_view Item =
      R"({"type":"reasoning","id":"rs_1","summary":[],)"
      R"("encrypted_content":"sealed-bytes"})";
  constexpr std::string_view Call =
      R"({"type":"function_call","id":"fc_1","call_id":"call_1",)"
      R"("name":"convert","arguments":)"
      R"("{\"value\":212,\"from\":\"fahrenheit\",\"to\":\"celsius\"}"})";

  AgentTest::TempDir Dir;
  std::filesystem::create_directories(Dir.Path);
  ToolSpec Kit;
  Kit.Path = (Dir.Path / "kit.wasm").string();
  {
    std::ofstream File(Kit.Path, std::ios::binary);
    File.write(reinterpret_cast<const char *>(toolsKit().data()),
               static_cast<std::streamsize>(toolsKit().size()));
  }

  for (const auto &[Line, Wasm] :
       {std::pair{"04", Span<const Byte>(agentFixture04())},
        std::pair{"05", Span<const Byte>(agentFixture05())}}) {
    SCOPED_TRACE(Line);
    TestServer Server;
    ServerScript Script;
    Script.Connections = 4;
    Script.Answer = [&, First = true](const SeenRequest &Request) mutable {
      if (Request.Head.rfind("POST /v1/responses ", 0) != 0) {
        return replyScript({"Hi"}).Steps;
      }
      std::string Output;
      if (std::exchange(First, false)) {
        const std::array<std::string_view, 2> Items{Item, Call};
        for (size_t I = 0; I < Items.size(); ++I) {
          Output += R"(data: {"type":"response.output_item.done",)"
                    R"("output_index":)" +
                    std::to_string(I) + R"(,"item":)" + std::string(Items[I]) +
                    "}\n\n";
        }
      }
      Output += R"(data: {"type":"response.completed",)"
                R"("response":{"output":[]}})"
                "\n\n";
      return std::vector<ServerStep>{
          ServerStep::send(std::string(SseHead) + Output)};
    };
    Server.expect(std::move(Script));
    const auto Sessions = Dir.Path / Line;
    const auto Run = [&, Agent = Wasm](std::string Message,
                                       std::optional<OpenAIApi> Api =
                                           std::nullopt) {
      auto Options = withMessage(std::move(Message));
      Options.Tools.push_back(Kit);
      auto Res = drive(Agent, Options, Server.port(), {}, 10s, nullptr, 30min,
                       Api, &Sessions);
      EXPECT_EQ(Res.Status, 0) << Res.Err;
    };

    // 1. replay: the item, the call and the result.
    Run("replay");
    // 2. resume in a new run.
    Run("resume");
    // 3. resume with api=chat.
    Run("resume", OpenAIApi::Chat);

    // Every run has returned, so a missing request does not block here.
    const auto Seen = Server.arrived();
    ASSERT_EQ(Seen.size(), 4U);
    simdjson::dom::parser Parser;
    const auto Field = [](simdjson::dom::element Element,
                          std::string_view Name) {
      std::string_view Value;
      return Element[Name].get(Value) == simdjson::SUCCESS ? std::string(Value)
                                                           : std::string();
    };
    // The type, or the role of a message, of each element of Name.
    const auto Kinds = [&](const std::string &Body, std::string_view Name) {
      std::vector<std::string> Out;
      simdjson::dom::array Elements;
      if (Parser.parse(Body)[Name].get(Elements) == simdjson::SUCCESS) {
        for (const auto Element : Elements) {
          auto Kind = Field(Element, "type");
          Out.push_back(Kind.empty() || Kind == "message"
                            ? Field(Element, "role")
                            : Kind);
        }
      }
      return Out;
    };
    using Names = std::vector<std::string>;
    EXPECT_EQ(Kinds(Seen[0].Body, "input"), (Names{"user"}));
    EXPECT_EQ(
        Kinds(Seen[1].Body, "input"),
        (Names{"user", "reasoning", "function_call", "function_call_output"}));
    EXPECT_EQ(Kinds(Seen[2].Body, "input"),
              (Names{"user", "reasoning", "function_call",
                     "function_call_output", "user"}));
    for (const size_t I : {1U, 2U}) {
      EXPECT_NE(Seen[I].Body.find(Item), std::string::npos) << Seen[I].Body;
    }
    for (const size_t I : {1U, 2U, 3U}) {
      EXPECT_NE(Seen[I].Body.find(R"({\"value\":100})"), std::string::npos)
          << Seen[I].Body;
    }

    const auto &Chat = Seen[3];
    EXPECT_EQ(Chat.Head.rfind("POST /v1/chat/completions ", 0), 0U);
    EXPECT_EQ(Kinds(Chat.Body, "messages"),
              (Names{"user", "assistant", "tool", "user"}));
    simdjson::dom::element Messages;
    ASSERT_EQ(Parser.parse(Chat.Body)["messages"].get(Messages),
              simdjson::SUCCESS);
    simdjson::dom::element ToolCall;
    ASSERT_EQ(Messages.at(1)["tool_calls"].at(0).get(ToolCall),
              simdjson::SUCCESS);
    EXPECT_EQ(Field(ToolCall, "id"), "call_1");
    EXPECT_EQ(Field(Messages.at(2).value_unsafe(), "tool_call_id"), "call_1");
    EXPECT_EQ(Chat.Body.find("sealed-bytes"), std::string::npos) << Chat.Body;
    EXPECT_EQ(Chat.Body.find("encrypted"), std::string::npos) << Chat.Body;
  }
}

// Test the lines that GuestStreams logs.
// 1. Each line gets the label, and the last one needs no newline.
// 2. A line of 64 KiB is not cut.
// 3. A longer line is cut before the character at 64 KiB.
// 4. A cut in invalid UTF-8 or controls gives what sanitize gives.
// 5. With DiscardOutput, no line is logged.
TEST(AgentRunTest, GuestStreams) {
  constexpr size_t Cap = 65536;
  const auto LinesOf = [](std::string_view Text, bool DiscardOutput = false) {
    std::ostringstream Log;
    auto Logger = std::make_shared<spdlog::logger>(
        "guest-streams", std::make_shared<spdlog::sinks::ostream_sink_mt>(Log));
    Logger->set_level(spdlog::level::debug);
    Logger->set_pattern("%v");
    const auto Previous = spdlog::default_logger();
    spdlog::set_default_logger(Logger);
    {
      GuestStreams Streams("guest");
      EXPECT_TRUE(Streams.open(DiscardOutput));
      while (!Text.empty()) {
        const auto Put = ::write(Streams.out(), Text.data(), Text.size());
        if (Put <= 0) {
          ADD_FAILURE() << "cannot write to the pipe";
          break;
        }
        Text.remove_prefix(static_cast<size_t>(Put));
      }
    }
    spdlog::set_default_logger(Previous);
    std::vector<std::string> Lines;
    std::istringstream In(Log.str());
    for (std::string Line; std::getline(In, Line);) {
      EXPECT_EQ(Line.substr(0, 7), "guest: ");
      Lines.push_back(Line.substr(std::min<size_t>(Line.size(), 7)));
    }
    return Lines;
  };
  const auto Repeat = [](std::string_view Part, size_t Count) {
    std::string Text;
    for (size_t I = 0; I < Count; ++I) {
      Text += Part;
    }
    return Text;
  };
  using Lines = std::vector<std::string>;

  // 1. Each line gets the label, and the last one needs no newline.
  EXPECT_EQ(LinesOf("one\n\ntwo"), (Lines{"one", "", "two"}));

  // 2. A line of 64 KiB is not cut.
  {
    const std::string Full(Cap, 'x');
    EXPECT_EQ(LinesOf(Full + "\nend\n"), (Lines{Full, "end"}));
  }

  // 3. A longer line is cut before the character at 64 KiB.
  {
    const std::string Head = "ab" + Repeat("\u20ac", 21844);
    ASSERT_EQ(Head.size(), Cap - 2);
    EXPECT_EQ(LinesOf(Head + "\u20ac!\nend"), (Lines{Head, "\u20ac!", "end"}));
    const std::string Emoji = "a" + Repeat("\U0001F600", 40000);
    std::string Joined;
    const auto Pieces = LinesOf(Emoji);
    EXPECT_EQ(Pieces.size(), 3U);
    for (const auto &Piece : Pieces) {
      EXPECT_LE(Piece.size(), Cap);
      Joined += Piece;
    }
    EXPECT_EQ(Joined, Emoji);
  }

  // 4. A cut in invalid UTF-8 or controls gives what sanitize gives.
  for (const std::string &Text :
       {Repeat("\x80", 70000), "a" + Repeat("\xf0\x9f\x98", 30000),
        "a" + Repeat("\xc2\x9b", 40000), Repeat("\x1b[31m\xe2\x82", 20000)}) {
    std::string Joined;
    for (const auto &Piece : LinesOf(Text)) {
      Joined += Piece;
    }
    EXPECT_EQ(Joined, sanitize(Text));
  }

  // 5. With DiscardOutput, no line is logged.
  EXPECT_EQ(LinesOf("one\n" + std::string(Cap + 1, 'x') + "\ntwo", true),
            Lines{});
}

// Test what DiscardOutput keeps out of the log, at the trace level.
// 1. The output of an agent.
// 2. The output of a tool.
// 3. A chat label.
// 4. The error of a tool list. The warning itself stays.
// 5. The name of a tool that another provider has too.
TEST(AgentRunTest, DiscardOutput) {
  // This component prints SECRET in its start code.
  // (component
  //   (import "wasi:io/streams@0.2.0" (instance $streams
  //     (export "error" (type $e (sub resource)))
  //     (export "output-stream" (type $os (sub resource)))
  //     (type $se0 (variant (case "last-operation-failed" (own $e))
  //       (case "closed")))
  //     (export "stream-error" (type $se (eq $se0)))
  //     (export "[method]output-stream.blocking-write-and-flush"
  //       (func (param "self" (borrow $os)) (param "contents" (list u8))
  //         (result (result (error $se)))))))
  //   (alias export $streams "output-stream" (type $os))
  //   (import "wasi:cli/stdout@0.2.0" (instance $stdout
  //     (alias outer 1 $os (type $o))
  //     (export "get-stdout" (func (result (own $o))))))
  //   (core module $Memory (memory (export "mem") 1))
  //   (core instance $memory (instantiate $Memory))
  //   (alias core export $memory "mem" (core memory $mem))
  //   (core func $get-stdout (canon lower (func $stdout "get-stdout")))
  //   (core func $write (canon lower
  //     (func $streams "[method]output-stream.blocking-write-and-flush")
  //     (memory $mem)))
  //   (core module $M
  //     (import "" "mem" (memory 1))
  //     (import "" "get-stdout" (func $get-stdout (result i32)))
  //     (import "" "write" (func $write (param i32 i32 i32 i32)))
  //     (func $start
  //       (call $write (call $get-stdout) (i32.const 0) (i32.const 6)
  //         (i32.const 16)))
  //     (start $start)
  //     (data (i32.const 0) "SECRET"))
  //   (core instance (instantiate $M (with "" (instance
  //     (export "mem" (memory $mem))
  //     (export "get-stdout" (func $get-stdout))
  //     (export "write" (func $write))))))
  //   (instance $run)
  //   (export "cosmonic:agent/run@0.5.0" (instance $run)))
  const std::array<uint8_t, 589> Wasm = {
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0xac, 0x01, 0x01,
      0x42, 0x0a, 0x04, 0x00, 0x05, 0x65, 0x72, 0x72, 0x6f, 0x72, 0x03, 0x01,
      0x04, 0x00, 0x0d, 0x6f, 0x75, 0x74, 0x70, 0x75, 0x74, 0x2d, 0x73, 0x74,
      0x72, 0x65, 0x61, 0x6d, 0x03, 0x01, 0x01, 0x69, 0x00, 0x01, 0x71, 0x02,
      0x15, 0x6c, 0x61, 0x73, 0x74, 0x2d, 0x6f, 0x70, 0x65, 0x72, 0x61, 0x74,
      0x69, 0x6f, 0x6e, 0x2d, 0x66, 0x61, 0x69, 0x6c, 0x65, 0x64, 0x01, 0x02,
      0x00, 0x06, 0x63, 0x6c, 0x6f, 0x73, 0x65, 0x64, 0x00, 0x00, 0x04, 0x00,
      0x0c, 0x73, 0x74, 0x72, 0x65, 0x61, 0x6d, 0x2d, 0x65, 0x72, 0x72, 0x6f,
      0x72, 0x03, 0x00, 0x03, 0x01, 0x68, 0x01, 0x01, 0x70, 0x7d, 0x01, 0x6a,
      0x00, 0x01, 0x04, 0x01, 0x40, 0x02, 0x04, 0x73, 0x65, 0x6c, 0x66, 0x05,
      0x08, 0x63, 0x6f, 0x6e, 0x74, 0x65, 0x6e, 0x74, 0x73, 0x06, 0x00, 0x07,
      0x04, 0x00, 0x2e, 0x5b, 0x6d, 0x65, 0x74, 0x68, 0x6f, 0x64, 0x5d, 0x6f,
      0x75, 0x74, 0x70, 0x75, 0x74, 0x2d, 0x73, 0x74, 0x72, 0x65, 0x61, 0x6d,
      0x2e, 0x62, 0x6c, 0x6f, 0x63, 0x6b, 0x69, 0x6e, 0x67, 0x2d, 0x77, 0x72,
      0x69, 0x74, 0x65, 0x2d, 0x61, 0x6e, 0x64, 0x2d, 0x66, 0x6c, 0x75, 0x73,
      0x68, 0x01, 0x08, 0x0a, 0x1a, 0x01, 0x00, 0x15, 0x77, 0x61, 0x73, 0x69,
      0x3a, 0x69, 0x6f, 0x2f, 0x73, 0x74, 0x72, 0x65, 0x61, 0x6d, 0x73, 0x40,
      0x30, 0x2e, 0x32, 0x2e, 0x30, 0x05, 0x00, 0x06, 0x12, 0x01, 0x03, 0x00,
      0x00, 0x0d, 0x6f, 0x75, 0x74, 0x70, 0x75, 0x74, 0x2d, 0x73, 0x74, 0x72,
      0x65, 0x61, 0x6d, 0x07, 0x1f, 0x01, 0x42, 0x04, 0x02, 0x03, 0x02, 0x01,
      0x01, 0x01, 0x69, 0x00, 0x01, 0x40, 0x00, 0x00, 0x01, 0x04, 0x00, 0x0a,
      0x67, 0x65, 0x74, 0x2d, 0x73, 0x74, 0x64, 0x6f, 0x75, 0x74, 0x01, 0x02,
      0x0a, 0x1a, 0x01, 0x00, 0x15, 0x77, 0x61, 0x73, 0x69, 0x3a, 0x63, 0x6c,
      0x69, 0x2f, 0x73, 0x74, 0x64, 0x6f, 0x75, 0x74, 0x40, 0x30, 0x2e, 0x32,
      0x2e, 0x30, 0x05, 0x02, 0x01, 0x16, 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00,
      0x00, 0x00, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0x07, 0x01, 0x03, 0x6d,
      0x65, 0x6d, 0x02, 0x00, 0x02, 0x04, 0x01, 0x00, 0x00, 0x00, 0x06, 0x17,
      0x02, 0x00, 0x02, 0x01, 0x00, 0x03, 0x6d, 0x65, 0x6d, 0x01, 0x00, 0x01,
      0x0a, 0x67, 0x65, 0x74, 0x2d, 0x73, 0x74, 0x64, 0x6f, 0x75, 0x74, 0x08,
      0x05, 0x01, 0x01, 0x00, 0x00, 0x00, 0x06, 0x33, 0x01, 0x01, 0x00, 0x00,
      0x2e, 0x5b, 0x6d, 0x65, 0x74, 0x68, 0x6f, 0x64, 0x5d, 0x6f, 0x75, 0x74,
      0x70, 0x75, 0x74, 0x2d, 0x73, 0x74, 0x72, 0x65, 0x61, 0x6d, 0x2e, 0x62,
      0x6c, 0x6f, 0x63, 0x6b, 0x69, 0x6e, 0x67, 0x2d, 0x77, 0x72, 0x69, 0x74,
      0x65, 0x2d, 0x61, 0x6e, 0x64, 0x2d, 0x66, 0x6c, 0x75, 0x73, 0x68, 0x08,
      0x07, 0x01, 0x01, 0x00, 0x01, 0x01, 0x03, 0x00, 0x01, 0x60, 0x00, 0x61,
      0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0f, 0x03, 0x60, 0x00, 0x01,
      0x7f, 0x60, 0x04, 0x7f, 0x7f, 0x7f, 0x7f, 0x00, 0x60, 0x00, 0x00, 0x02,
      0x20, 0x03, 0x00, 0x03, 0x6d, 0x65, 0x6d, 0x02, 0x00, 0x01, 0x00, 0x0a,
      0x67, 0x65, 0x74, 0x2d, 0x73, 0x74, 0x64, 0x6f, 0x75, 0x74, 0x00, 0x00,
      0x00, 0x05, 0x77, 0x72, 0x69, 0x74, 0x65, 0x00, 0x01, 0x03, 0x02, 0x01,
      0x02, 0x08, 0x01, 0x02, 0x0a, 0x0e, 0x01, 0x0c, 0x00, 0x10, 0x00, 0x41,
      0x00, 0x41, 0x06, 0x41, 0x10, 0x10, 0x01, 0x0b, 0x0b, 0x0c, 0x01, 0x00,
      0x41, 0x00, 0x0b, 0x06, 0x53, 0x45, 0x43, 0x52, 0x45, 0x54, 0x02, 0x24,
      0x02, 0x01, 0x03, 0x03, 0x6d, 0x65, 0x6d, 0x02, 0x00, 0x0a, 0x67, 0x65,
      0x74, 0x2d, 0x73, 0x74, 0x64, 0x6f, 0x75, 0x74, 0x00, 0x00, 0x05, 0x77,
      0x72, 0x69, 0x74, 0x65, 0x00, 0x01, 0x00, 0x01, 0x01, 0x00, 0x12, 0x01,
      0x05, 0x03, 0x01, 0x01, 0x00, 0x0b, 0x1e, 0x01, 0x00, 0x18, 0x63, 0x6f,
      0x73, 0x6d, 0x6f, 0x6e, 0x69, 0x63, 0x3a, 0x61, 0x67, 0x65, 0x6e, 0x74,
      0x2f, 0x72, 0x75, 0x6e, 0x40, 0x30, 0x2e, 0x35, 0x2e, 0x30, 0x05, 0x02,
      0x00};
  const auto LogOf = [](const std::function<void()> &Run) {
    std::ostringstream Log;
    auto Logger = std::make_shared<spdlog::logger>(
        "agent-discard", std::make_shared<spdlog::sinks::ostream_sink_mt>(Log));
    Logger->set_level(spdlog::level::trace);
    const auto Previous = spdlog::default_logger();
    spdlog::set_default_logger(Logger);
    Run();
    spdlog::set_default_logger(Previous);
    return Log.str();
  };

  AgentTest::TempDir Dir;
  std::filesystem::create_directories(Dir.Path);
  const auto SpecOf = [&](std::string_view Name, Span<const Byte> Bytes,
                          bool DiscardOutput) {
    ToolSpec Spec;
    Spec.Path = (Dir.Path / Name).string();
    Spec.DiscardOutput = DiscardOutput;
    std::ofstream File(Spec.Path, std::ios::binary);
    File.write(reinterpret_cast<const char *>(Bytes.data()),
               static_cast<std::streamsize>(Bytes.size()));
    return Spec;
  };
  const auto List = [](const std::vector<ToolSpec> &Specs) {
    auto Registry = ToolRegistry::build(Specs);
    ASSERT_TRUE(Registry) << Registry.error();
    const auto Job = (*Registry)->startList();
    const auto Until = std::chrono::steady_clock::now() + 10s;
    while (!Job->done() && std::chrono::steady_clock::now() < Until) {
      std::this_thread::sleep_for(5ms);
    }
    EXPECT_TRUE(Job->done());
  };

  for (const bool DiscardOutput : {false, true}) {
    // Line is there without DiscardOutput only, and SECRET never with it.
    const auto Check = [&](std::string_view Line,
                           const std::function<void()> &Run) {
      const std::string Log = LogOf(Run);
      EXPECT_EQ(Log.find(Line) == std::string::npos, DiscardOutput) << Log;
      if (DiscardOutput) {
        EXPECT_EQ(Log.find("SECRET"), std::string::npos) << Log;
      }
    };
    auto Options = withMessage("hello");
    Options.DiscardOutput = DiscardOutput;

    // 1. The output of an agent.
    Check("agent output: SECRET",
          [&]() { EXPECT_EQ(drive(Wasm, Options, closedPort()).Status, 1); });

    // 2. The output of a tool.
    Check("tool output: SECRET", [&]() {
      auto Store =
          ToolStore::create(SpecOf("print.wasm", Wasm, DiscardOutput), Wasm);
      ASSERT_TRUE(Store) << Store.error();
      EXPECT_TRUE((*Store)->instantiate());
    });

    // 3. A chat label.
    Check("chat label SECRET=SECRET", [&]() {
      EXPECT_EQ(drive(labellingAgent(), Options, closedPort()).Status, 1);
    });

    // 4. The error of a tool list. The warning itself stays.
    Check("cannot list its tools: SECRET", [&]() {
      List({SpecOf("failing.wasm", failingProvider(), DiscardOutput)});
    });
    EXPECT_NE(LogOf([&]() {
                List(
                    {SpecOf("failing.wasm", failingProvider(), DiscardOutput)});
              }).find("failing.wasm cannot list its tools"),
              std::string::npos);

    // 5. The name of a tool that another provider has too.
    Check("provider_echo is not offered: the name is taken", [&]() {
      List({SpecOf("one.wasm", provider04(), DiscardOutput),
            SpecOf("two.wasm", provider04(), DiscardOutput)});
    });
  }
}

} // namespace
