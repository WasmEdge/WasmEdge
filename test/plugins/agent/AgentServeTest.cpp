// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "agentrig.h"
#include "common/span.h"
#include "common/types.h"
#include "core/jsonread.h"
#include "core/session.h"
#include "fixtures.h"
#include "options/options.h"
#include "serve/service.h"
#include "system/wake.h"
#include "testserver.h"
#include "tools/registry.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

using namespace WasmEdge::Agent;
using namespace std::literals;
using AgentTest::agentFixture04;
using AgentTest::agentFixture05;
using AgentTest::SeenRequest;
using AgentTest::ServerScript;
using AgentTest::ServerStep;
using AgentTest::TestServer;
using Clock = std::chrono::steady_clock;
using Wasm = WasmEdge::Span<const WasmEdge::Byte>;

constexpr auto Patience = 20s;
/// The time in which an agent reaches its loop after the server takes the run.
constexpr auto LoopTime = 100ms;
constexpr std::string_view RunPath = "/v1/responses";
constexpr std::string_view StopAllPath = "/v1/session/stop-all";

bool eventually(const std::function<bool()> &Check) {
  const auto Until = Clock::now() + Patience;
  while (!Check()) {
    if (Clock::now() >= Until) {
      return false;
    }
    std::this_thread::sleep_for(5ms);
  }
  return true;
}

/// The string at the dotted path in Json; (none) when there is none.
std::string at(std::string_view Json, std::string_view Path) {
  const auto Doc = JsonDoc::parse(Json);
  if (!Doc) {
    return "(not JSON)";
  }
  auto Value = Doc->root();
  while (!Path.empty()) {
    const auto Dot = std::min(Path.find('.'), Path.size());
    if (Value.at_key(Path.substr(0, Dot)).get(Value)) {
      return "(none)";
    }
    Path.remove_prefix(std::min(Dot + 1, Path.size()));
  }
  std::string_view Text;
  return Value.get(Text) ? "(none)" : std::string(Text);
}

struct Answer {
  int Status = 0;
  std::string Head;
  std::string Body;

  std::string get(std::string_view Path) const { return at(Body, Path); }
};

/// One connection to the server on 127.0.0.1.
class Client {
public:
  Client(uint16_t Port, std::string_view Bytes)
      : Fd(::socket(AF_INET, SOCK_STREAM, 0)) {
#ifdef SO_NOSIGPIPE
    const int On = 1;
    ::setsockopt(Fd, SOL_SOCKET, SO_NOSIGPIPE, &On, sizeof(On));
#endif
#ifdef MSG_NOSIGNAL
    constexpr int Flags = MSG_NOSIGNAL;
#else
    constexpr int Flags = 0;
#endif
    sockaddr_in Address{};
    Address.sin_family = AF_INET;
    Address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    Address.sin_port = htons(Port);
    EXPECT_EQ(
        ::connect(Fd, reinterpret_cast<sockaddr *>(&Address), sizeof(Address)),
        0);
    EXPECT_EQ(::send(Fd, Bytes.data(), Bytes.size(), Flags),
              static_cast<ssize_t>(Bytes.size()));
  }
  ~Client() { close(); }
  Client(const Client &) = delete;
  Client &operator=(const Client &) = delete;

  void close() noexcept {
    if (Fd >= 0) {
      ::close(Fd);
    }
    Fd = -1;
  }

  /// Read until the text so far holds Text.
  bool readUntil(std::string_view Text) {
    while (Seen.find(Text) == std::string::npos) {
      if (!readSome()) {
        ADD_FAILURE() << "no " << Text << " in " << Seen;
        return false;
      }
    }
    return true;
  }

  /// The whole answer, once the server ends it.
  Answer finish() {
    while (readSome()) {
    }
    Answer Out;
    const auto End = Seen.find("\r\n\r\n");
    if (End == std::string::npos) {
      return Out;
    }
    Out.Status = std::atoi(Seen.c_str() + 9);
    Out.Head = Seen.substr(0, End + 2);
    Out.Body = Seen.substr(End + 4);
    return Out;
  }

  /// The response id of a stream, after its first event.
  std::string responseId() {
    if (!readUntil("event: response.in_progress")) {
      return {};
    }
    const auto Begin = Seen.find("resp_");
    return Seen.substr(Begin, 37);
  }

private:
  bool readSome() {
    pollfd Entry{Fd, POLLIN, 0};
    if (::poll(&Entry, 1, 20000) <= 0) {
      return false;
    }
    std::array<char, 16384> Buffer;
    const ssize_t Count = ::recv(Fd, Buffer.data(), Buffer.size(), 0);
    if (Count <= 0) {
      return false;
    }
    Seen.append(Buffer.data(), static_cast<size_t>(Count));
    return true;
  }

  int Fd;
  std::string Seen;
};

std::string request(std::string_view Method, std::string_view Path,
                    std::string_view Lines, std::string_view Body = {}) {
  return std::string(Method) + " " + std::string(Path) + " HTTP/1.1\r\n" +
         std::string(Lines) + "Content-Length: " + std::to_string(Body.size()) +
         "\r\n\r\n" + std::string(Body);
}

/// The request of a run. Fields are more JSON fields, each with a comma first.
std::string runRequest(std::string_view Input, std::string_view Fields = {}) {
  return request(
      "POST", RunPath, "Host: localhost\r\nContent-Type: application/json\r\n",
      R"({"input":")" + std::string(Input) + "\"" + std::string(Fields) + "}");
}

constexpr std::string_view Streamed = R"(,"stream":true)";

/// The model: a message with slow gives text for ever, any other one gives Hi.
std::vector<ServerStep> modelSteps(const SeenRequest &Request) {
  const auto Frame = [](std::string_view Delta, std::string_view Finish) {
    return R"(data: {"model":"m","choices":[{"index":0,"delta":{)" +
           std::string(Delta) + R"(},"finish_reason":)" + std::string(Finish) +
           "}]}\n\n";
  };
  std::vector<ServerStep> Steps{ServerStep::send(
      "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n\r\n")};
  if (Request.Body.find("slow") != std::string::npos) {
    for (int I = 0; I < 3000; ++I) {
      Steps.push_back(ServerStep::send(Frame(R"("content":"x")", "null")));
      Steps.push_back(ServerStep::sleep(20ms));
    }
    return Steps;
  }
  Steps.push_back(ServerStep::send(Frame(R"("content":"Hi")", "null") +
                                   Frame("", R"("stop")") +
                                   "data: [DONE]\n\n"));
  return Steps;
}

void writeWasm(const std::filesystem::path &Path, Wasm Bytes) {
  std::ofstream File(Path, std::ios::binary);
  File.write(reinterpret_cast<const char *>(Bytes.data()),
             static_cast<std::streamsize>(Bytes.size()));
}

ServeOptions shortGraces() {
  ServeOptions Serve;
  Serve.StopGrace = 300ms;
  return Serve;
}

/// A serveAgent with its model on a thread. A Sessions directory outlives it.
class ServeRig {
public:
  explicit ServeRig(Wasm Agent = agentFixture05(),
                    ServeOptions Serve = shortGraces(),
                    std::vector<ToolSpec> Tools = {},
                    const std::filesystem::path *Sessions = nullptr) {
    std::filesystem::create_directories(Dir.Path);
    ServerScript Script;
    Script.Answer = modelSteps;
    Script.Connections = 1000;
    Model.expect(std::move(Script));
    const std::string Url =
        "http://127.0.0.1:" + std::to_string(Model.port()) + "/v1";
    Options.AgentPath = (Dir.Path / "fixture.wasm").string();
    setAgent(Agent);
    Options.Models = {ModelBinding{"default", Provider::OpenAI, "m", Url}};
    Options.Tools = std::move(Tools);
    auto Opened = SessionStore::open(
        Sessions != nullptr ? *Sessions : Dir.Path / "sessions", "main",
        "fixture", false, [this]() { return now(); });
    auto Wake = WasmEdge::WakeSource::create();
    if (!Opened || !Wake) {
      ADD_FAILURE() << "the rig could not open";
      std::abort();
    }
    Store = std::move(*Opened);
    StopWake.emplace(std::move(*Wake));
    if (Serve.Address.Host.empty()) {
      Serve.Address.Host = "127.0.0.1";
    }
    auto Listening = Ready.get_future();
    Serve.Ready = [this,
                   Then = std::move(Serve.Ready)](const ServeAddress &Bound) {
      if (++ReadyCalls == 1) {
        Ready.set_value(Bound.Port);
      }
      if (Then) {
        Then(Bound);
      }
    };
    Status = std::async(
        std::launch::async, [this, Serve = std::move(Serve), Url]() mutable {
          return serveAgent(Options, std::move(Serve),
                            AgentTest::makeModels("m", Url, OpenAIApi::Chat),
                            *Store, *StopWake);
        });
    if (Listening.wait_for(Patience) != std::future_status::ready) {
      ADD_FAILURE() << "the server did not start";
      std::abort();
    }
    Port = Listening.get();
  }
  ~ServeRig() {
    release();
    stop();
  }

  /// The agent of the engines from now on. The old file stays intact, because
  /// the engine can have it mapped.
  void setAgent(Wasm Agent) {
    writeWasm(Dir.Path / "next.wasm", Agent);
    std::filesystem::rename(Dir.Path / "next.wasm", Options.AgentPath);
  }

  /// Do a run whose agent settles until release.
  void linger() {
    {
      std::unique_lock Lock(HoldMutex);
      // The first commit is the one of the run id.
      HoldAt = 2;
    }
    EXPECT_EQ(run("linger").get("status"), "completed");
    std::unique_lock Lock(HoldMutex);
    EXPECT_TRUE(HoldChanged.wait_for(Lock, Patience, [&]() { return Held; }));
  }
  void release() {
    std::unique_lock Lock(HoldMutex);
    HoldAt = 0;
    Held = false;
    HoldChanged.notify_all();
  }

  void signal() const { StopWake->signal(); }
  /// The exit status once the server ends.
  int wait() {
    if (Status.valid()) {
      Code = Status.get();
    }
    return Code;
  }
  int stop() {
    signal();
    return wait();
  }

  Answer send(std::string_view Bytes) const {
    return Client(Port, Bytes).finish();
  }
  Answer run(std::string_view Input, std::string_view Fields = {}) const {
    return send(runRequest(Input, Fields));
  }
  Answer cancel(std::string_view Id) const {
    return send(request(
        "POST", std::string(RunPath) + "/" + std::string(Id) + "/cancel",
        "Host: localhost\r\n"));
  }
  Answer stopAll(std::string_view Body = {}) const {
    return send(request("POST", StopAllPath, "Host: localhost\r\n", Body));
  }
  std::string status() const {
    return send(request("GET", "/v1/session/status", "Host: localhost\r\n"))
        .Body;
  }
  bool waitStatus(std::string_view Path, std::string_view Value) const {
    return eventually([&]() { return at(status(), Path) == Value; });
  }
  /// Run hello and expect its reply.
  void expectGoodRun() const {
    const auto Res = run("hello");
    EXPECT_EQ(Res.Status, 200) << Res.Body;
    EXPECT_EQ(Res.get("status"), "completed") << Res.Body;
  }
  /// How many requests reached the model.
  size_t modelRequests() { return Model.arrived().size(); }
  /// The run ids that the session log holds. Only after the server ended.
  std::vector<std::string> runIds() const {
    std::vector<std::string> Ids;
    for (const auto &Entry : Store->read(0, SessionStore::MaxReadPage)) {
      Ids.emplace_back(Entry.Data.begin(), Entry.Data.end());
    }
    return Ids;
  }

  AgentTest::TempDir Dir;
  uint16_t Port = 0;
  std::atomic<int> ReadyCalls{0};

private:
  /// The clock of the session, which each commit reads.
  uint64_t now() {
    std::unique_lock Lock(HoldMutex);
    if (HoldAt > 0 && --HoldAt == 0) {
      Held = true;
      HoldChanged.notify_all();
      HoldChanged.wait(Lock, [&]() { return !Held; });
    }
    return 1;
  }

  std::mutex HoldMutex;
  std::condition_variable HoldChanged;
  int HoldAt = 0;
  bool Held = false;
  std::promise<uint16_t> Ready;
  TestServer Model;
  AgentOptions Options;
  std::unique_ptr<SessionStore> Store;
  std::optional<WasmEdge::WakeSource> StopWake;
  std::future<int> Status;
  int Code = -1;
};

// Test a run over HTTP, for both fixtures.
// 1. A JSON reply.
// 2. A stream that ends with response.completed.
// 3. A new server on the same session sees the older runs.
// 4. Ready is called once.
TEST(AgentServeTest, Run) {
  for (const auto Agent : {agentFixture04(), agentFixture05()}) {
    AgentTest::TempDir Sessions;
    // 1. A JSON reply.
    {
      ServeRig Rig(Agent, shortGraces(), {}, &Sessions.Path);
      const auto Res = Rig.run(
          "hello", R"(,"metadata":{"k":"v"},"cosmonic":{"run_id":"r1"})");
      EXPECT_EQ(Res.Status, 200);
      EXPECT_EQ(Res.get("object"), "response") << Res.Body;
      EXPECT_EQ(Res.get("status"), "completed") << Res.Body;
      EXPECT_EQ(Res.get("model"), "m") << Res.Body;
      EXPECT_EQ(Res.get("metadata.k"), "v") << Res.Body;
      EXPECT_NE(Res.Body.find(R"("text":"Hi")"), std::string::npos) << Res.Body;

      // 2. A stream that ends with response.completed.
      const auto Stream =
          Rig.run("hello", R"(,"stream":true,"cosmonic":{"run_id":"r2"})");
      EXPECT_EQ(Stream.Status, 200);
      EXPECT_NE(Stream.Head.find("text/event-stream"), std::string::npos);
      EXPECT_EQ(Stream.Body.rfind("event: response.created\n", 0), 0U);
      const auto Last = Stream.Body.rfind("event: ");
      ASSERT_NE(Last, std::string::npos);
      EXPECT_EQ(Stream.Body.compare(Last, 26, "event: response.completed\n"), 0)
          << Stream.Body;
      EXPECT_EQ(Rig.stop(), 0);
      EXPECT_EQ(Rig.runIds(), (std::vector<std::string>{"r1", "r2"}));

      // 4. Ready is called once.
      EXPECT_EQ(Rig.ReadyCalls, 1);
    }

    // 3. follow sends the kind of the first entry.
    {
      ServeRig Rig(Agent, shortGraces(), {}, &Sessions.Path);
      const auto Res = Rig.run("follow", R"(,"cosmonic":{"run_id":"r3"})");
      EXPECT_NE(Res.Body.find("fixture.run"), std::string::npos) << Res.Body;
      EXPECT_EQ(Rig.stop(), 0);
      EXPECT_EQ(Rig.runIds(), (std::vector<std::string>{"r1", "r2", "r3"}));
    }
  }
}

// Test posts during a run.
// 1. Of eight posts at the same moment, one runs.
// 2. A second post gets 409 at once, and no client retries it.
// 3. A post directly after a reply runs.
// 4. While the agent settles, one post waits and the next gets 409.
// 5. A client that leaves while its post waits: no run starts.
// 6. stop-all ends a post that waits.
TEST(AgentServeTest, Busy) {
  ServeRig Rig;

  // 1. Of eight posts at the same moment, one runs.
  {
    std::atomic<int> Refused{0}, Ran{0};
    std::vector<std::thread> Posts;
    for (int I = 0; I < 8; ++I) {
      Posts.emplace_back([&]() {
        const auto Res = Rig.run("slow");
        ++(Res.Status == 409 ? Refused : Ran);
        // The stop below can come before the agent accepts the run.
        EXPECT_TRUE(Res.Status == 409 || Res.Status == 503 ||
                    Res.get("status") == "cancelled")
            << Res.Body;
      });
    }
    EXPECT_TRUE(eventually([&]() { return Refused == 7; }));

    // 2. A second post gets 409 at once.
    const auto Begin = Clock::now();
    const auto Res = Rig.run("hello");
    EXPECT_LT(Clock::now() - Begin, 5s);
    EXPECT_EQ(Res.Status, 409);
    EXPECT_EQ(Res.get("error.code"), "busy");
    EXPECT_NE(Res.Head.find("x-should-retry: false\r\n"), std::string::npos);

    EXPECT_EQ(Rig.stopAll().Status, 200);
    for (auto &Post : Posts) {
      Post.join();
    }
    EXPECT_EQ(Refused, 7);
    EXPECT_EQ(Ran, 1);
  }

  // 3. A post directly after a reply runs.
  for (int I = 0; I < 20; ++I) {
    Rig.expectGoodRun();
  }

  const auto Kept = [](std::string_view Id) {
    return runRequest("hello",
                      R"(,"cosmonic":{"run_id":")" + std::string(Id) + "\"}");
  };
  // 4 and 5. One post waits, and its client leaves.
  {
    Rig.linger();
    Client Waiting(Rig.Port, Kept("left"));
    EXPECT_TRUE(Rig.waitStatus("activity.run_id", "left"));
    EXPECT_EQ(Rig.run("hello").Status, 409);
    Waiting.close();
    EXPECT_TRUE(Rig.waitStatus("activity.type", "idle"));
    Rig.release();
    Rig.expectGoodRun();
  }

  // 6. stop-all ends a post that waits.
  {
    Rig.linger();
    Client Waiting(Rig.Port, Kept("stopped"));
    EXPECT_TRUE(Rig.waitStatus("activity.run_id", "stopped"));
    EXPECT_EQ(Rig.stopAll().Body, R"({"stopped":true})");
    EXPECT_EQ(Waiting.finish().Status, 503);
    Rig.release();
    Rig.expectGoodRun();
  }

  EXPECT_EQ(Rig.stop(), 0);
  for (const auto &Id : Rig.runIds()) {
    EXPECT_NE(Id, "left");
    EXPECT_NE(Id, "stopped");
  }
}

// Test the end of a run that does not start or that traps, for both fixtures.
// 1. Each start error, and a good run after it.
// 2. A trap after acceptance, and a good run after it.
TEST(AgentServeTest, StartErrors) {
  struct Row {
    std::string_view Word;
    int Status;
    std::string_view Code;
  };
  for (const auto Agent : {agentFixture04(), agentFixture05()}) {
    ServeRig Rig(Agent);

    // 1. Each start error, and a good run after it.
    for (const auto &[Word, Status, Code] :
         {Row{"refuse-busy", 409, "busy"},
          Row{"refuse-again", 409, "duplicate_run"},
          Row{"refuse-input", 400, "invalid_input"},
          Row{"refuse-later", 503, "unavailable"}}) {
      const auto Res = Rig.run(Word, Streamed);
      EXPECT_EQ(Res.Status, Status) << Word;
      EXPECT_EQ(Res.get("error.code"), Code) << Word;
      EXPECT_NE(Res.Head.find("x-should-retry: false\r\n"), std::string::npos);
      Rig.expectGoodRun();
    }

    // 2. A trap after acceptance, and a good run after it.
    const auto Res = Rig.run("trap");
    EXPECT_EQ(Res.Status, 200);
    EXPECT_EQ(Res.get("status"), "failed") << Res.Body;
    EXPECT_EQ(Res.get("error.code"), "agent_failed") << Res.Body;
    Rig.expectGoodRun();
  }
}

// Test the ways to stop a run whose agent ends when it is asked to.
// 1. cancel with another id does nothing.
// 2. cancel gives the response object, and the stream ends.
// 3. stop-all, also without a run and with a body.
// 4. A client that closes, with and without a stream.
// 5. cancel directly after the end of a run does not reach the next run.
// 6. cancel at the same time as the end of a run does not either.
// 7. An agent that ends with model-failed(cancelled) was cancelled too.
TEST(AgentServeTest, Stop) {
  ServeOptions Serve;
  Serve.StopGrace = 60s;
  ServeRig Rig(agentFixture05(), Serve);

  // 1 and 2. cancel.
  {
    Client Stream(Rig.Port, runRequest("slow", Streamed));
    const auto Id = Stream.responseId();
    const auto Other = Rig.cancel("resp_other");
    EXPECT_EQ(Other.Status, 404);
    EXPECT_EQ(Other.get("error.code"), "not_found");
    EXPECT_EQ(at(Rig.status(), "activity.type"), "running");

    const auto Res = Rig.cancel(Id);
    EXPECT_EQ(Res.Status, 200);
    EXPECT_EQ(Res.get("id"), Id) << Res.Body;
    EXPECT_EQ(Res.get("status"), "cancelled") << Res.Body;
    const auto Body = Stream.finish().Body;
    EXPECT_NE(Body.find("event: response.failed\n"), std::string::npos) << Body;
  }

  // 3. stop-all.
  {
    const auto None = Rig.stopAll();
    EXPECT_EQ(None.Status, 404);
    EXPECT_EQ(None.get("error.code"), "not_found");
    EXPECT_EQ(Rig.stopAll(R"({"run_id":"x"})").Status, 400);

    Client Post(Rig.Port, runRequest("slow"));
    EXPECT_TRUE(Rig.waitStatus("activity.type", "running"));
    const auto Res = Rig.stopAll();
    EXPECT_EQ(Res.Status, 200);
    EXPECT_EQ(Res.Body, R"({"stopped":true})");
    // The agent can have been asked before or after it accepted the run.
    const auto End = Post.finish();
    EXPECT_TRUE(End.Status == 503 || End.get("status") == "cancelled")
        << End.Body;
  }

  // 4. The model serves one connection at a time, so a next run that ends
  // within 10 s shows that the connection of the first one ended.
  for (const auto Fields : {Streamed, ""sv}) {
    const auto Before = Rig.modelRequests();
    Client Post(Rig.Port, runRequest("slow", Fields));
    EXPECT_TRUE(eventually([&]() { return Rig.modelRequests() > Before; }));
    const auto Begin = Clock::now();
    Post.close();
    EXPECT_TRUE(Rig.waitStatus("activity.type", "idle"));
    Rig.expectGoodRun();
    EXPECT_LT(Clock::now() - Begin, 10s);
  }

  // 5. cancel directly after the end of a run.
  for (int I = 0; I < 20; ++I) {
    const auto Res = Rig.run("hello");
    EXPECT_EQ(Rig.cancel(Res.get("id")).Status, 404);
    Rig.expectGoodRun();
  }

  // 6. cancel at the same time as the end of a run.
  for (int I = 0; I < 20; ++I) {
    Client Stream(Rig.Port, runRequest("hello", Streamed));
    const auto Id = Stream.responseId();
    std::this_thread::sleep_for(I * 200us);
    const auto Res = Rig.cancel(Id);
    EXPECT_TRUE(Res.Status == 200 || Res.Status == 404) << Res.Body;
    Stream.readUntil(Res.get("status") == "cancelled"
                         ? "event: response.failed\n"
                         : "event: response.completed\n");
    Rig.expectGoodRun();
  }

  // 7. An agent that ends with model-failed(cancelled).
  {
    Client Stream(Rig.Port, runRequest("unwind slow", Streamed));
    const auto Id = Stream.responseId();
    Stream.readUntil("output_text.delta");
    const auto Res = Rig.cancel(Id);
    EXPECT_EQ(Res.get("status"), "cancelled") << Res.Body;
    EXPECT_EQ(at(Rig.status(), "last_run.type"), "cancelled");
  }
}

// Test a stop that is due before the main thread takes the run: the run gets
// its answer, and the next one works.
TEST(AgentServeTest, StopBeforeStart) {
  std::promise<void> Gate;
  auto Serve = shortGraces();
  Serve.StopGrace = 50ms;
  Serve.StopWait = 200ms;
  // Ready runs on the main thread.
  Serve.Ready = [Open = Gate.get_future().share()](const ServeAddress &) {
    Open.wait();
  };
  ServeRig Rig(agentFixture05(), Serve);
  Client Post(Rig.Port, runRequest("hello"));
  EXPECT_TRUE(Rig.waitStatus("activity.type", "running"));
  // This answer comes after StopWait, so the agent was stopped by force.
  EXPECT_EQ(Rig.stopAll().Status, 503);
  Gate.set_value();
  EXPECT_EQ(Post.finish().Status, 503);
  Rig.expectGoodRun();
}

// Test the stops of an agent that does not end by itself.
// 1. An accepted run that loops, twice, so that a new engine is stopped too.
// 2. An accepted run that waits in a host call.
// 3. A stop request whose answer cannot wait for the end.
// 4. A run that loops before it is accepted.
// 5. A client that leaves such a run.
// 6. The session keeps the runs that were accepted.
TEST(AgentServeTest, ForcedStop) {
  ServeRig Rig;
  const auto Run = [&Rig](std::string_view Word, std::string_view Id) {
    return Client(Rig.Port,
                  runRequest(Word, R"(,"stream":true,"cosmonic":{"run_id":")" +
                                       std::string(Id) + "\"}"));
  };

  // 1. An accepted run that loops, twice.
  for (const auto Id : {"loop1", "loop2"}) {
    Client Stream(Run("late-spin", Id));
    const auto Res = Rig.cancel(Stream.responseId());
    EXPECT_EQ(Res.Status, 200);
    EXPECT_EQ(Res.get("status"), "cancelled") << Res.Body;
    Rig.expectGoodRun();
  }

  // 2. An accepted run that waits in a host call.
  {
    Client Stream(Run("late-wait", "wait"));
    const auto Res = Rig.cancel(Stream.responseId());
    EXPECT_EQ(Res.get("status"), "cancelled") << Res.Body;
    Rig.expectGoodRun();
  }

  // 3. A stop request whose answer cannot wait for the end.
  {
    auto Serve = shortGraces();
    Serve.StopGrace = 1s;
    Serve.StopWait = 100ms;
    ServeRig Other(agentFixture05(), Serve);
    Client Stream(Other.Port, runRequest("late-spin", Streamed));
    const auto Res = Other.cancel(Stream.responseId());
    EXPECT_EQ(Res.Status, 503);
    EXPECT_EQ(Res.get("error.code"), "unavailable");
    Stream.readUntil(R"("status":"cancelled")");
    Other.expectGoodRun();
  }

  // 4. A run that loops before it is accepted.
  {
    Client Post(Rig.Port, runRequest("early-spin", Streamed));
    EXPECT_TRUE(Rig.waitStatus("activity.type", "running"));
    std::this_thread::sleep_for(LoopTime);
    EXPECT_EQ(Rig.stopAll().Body, R"({"stopped":true})");
    const auto Res = Post.finish();
    EXPECT_EQ(Res.Status, 503);
    EXPECT_EQ(Res.get("error.code"), "unavailable");
    Rig.expectGoodRun();
  }

  // 5. A client that leaves such a run.
  {
    Client Post(Rig.Port, runRequest("early-spin"));
    EXPECT_TRUE(Rig.waitStatus("activity.type", "running"));
    std::this_thread::sleep_for(LoopTime);
    Post.close();
    EXPECT_TRUE(Rig.waitStatus("activity.type", "idle"));
    Rig.expectGoodRun();
  }

  // 6. The session keeps the runs that were accepted.
  EXPECT_EQ(Rig.stop(), 0);
  const auto Ids = Rig.runIds();
  EXPECT_EQ(Ids.size(), 8U);
  for (const auto Id : {"loop1", "loop2", "wait"}) {
    EXPECT_EQ(std::count(Ids.begin(), Ids.end(), Id), 1) << Id;
  }
}

// Test the time limit of a run.
// 1. A model that sends for ever.
// 2. A run that loops after it is accepted.
// 3. An agent that ends with model-failed(cancelled) at the limit.
// 4. A run that loops before it is accepted.
TEST(AgentServeTest, Deadline) {
  auto Serve = shortGraces();
  Serve.DefaultLimit = 1s;
  ServeRig Rig(agentFixture05(), Serve);

  // 1 to 3. The response fails with deadline, also when the caller gives none.
  for (const auto &[Word, Limit] :
       {std::pair{"slow"sv, R"(,"cosmonic":{"max_duration_secs":1})"sv},
        std::pair{"late-spin"sv, ""sv}, std::pair{"unwind slow"sv, ""sv}}) {
    const auto Begin = Clock::now();
    const auto Res = Rig.run(Word, Limit);
    EXPECT_GE(Clock::now() - Begin, 1s);
    EXPECT_EQ(Res.Status, 200);
    EXPECT_EQ(Res.get("status"), "failed") << Res.Body;
    EXPECT_EQ(Res.get("error.code"), "deadline") << Res.Body;
    Rig.expectGoodRun();
  }

  // 4. There is no response.
  const auto Res = Rig.run("early-spin");
  EXPECT_EQ(Res.Status, 504);
  EXPECT_EQ(Res.get("error.code"), "deadline") << Res.Body;
  Rig.expectGoodRun();
}

// Test an agent that waits in a host call before it accepts the run: after a
// stop, its client gets an answer and the process ends with 1.
TEST(AgentServeTest, StuckAgent) {
  ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  EXPECT_EXIT(
      {
        auto Serve = shortGraces();
        Serve.ExitGrace = 300ms;
        ServeRig Rig(agentFixture05(), Serve);
        // A stop can come before the agent starts, and then it is not stuck.
        while (true) {
          std::fprintf(stderr, "post\n");
          Client Post(Rig.Port, runRequest("early-wait"));
          Rig.waitStatus("activity.type", "running");
          std::this_thread::sleep_for(LoopTime);
          Client Stop(Rig.Port,
                      request("POST", StopAllPath, "Host: localhost\r\n"));
          std::fprintf(stderr, "got %d\n", Post.finish().Status);
          // A process that is about to end does so before the next post.
          std::this_thread::sleep_for(2s);
        }
      },
      ::testing::ExitedWithCode(1), "post\ngot 503\n$");
}

// Test the session status.
// 1. Before a run.
// 2. During a run.
// 3. After done, a refused run, a trap and a stop.
TEST(AgentServeTest, Status) {
  ServeRig Rig;

  // 1. Before a run.
  EXPECT_EQ(Rig.status(), R"({"activity":{"type":"idle"},"needs_input":null,)"
                          R"("last_run":null})");

  // 2. During a run.
  {
    Client Stream(Rig.Port,
                  runRequest("slow", R"(,"stream":true,)"
                                     R"("cosmonic":{"run_id":"r\"1"})"));
    Stream.responseId();
    EXPECT_EQ(Rig.status(), R"({"activity":{"type":"running","run_id":"r\"1"},)"
                            R"("needs_input":null,"last_run":null})");
    EXPECT_EQ(Rig.stopAll().Status, 200);
    EXPECT_EQ(at(Rig.status(), "last_run.type"), "cancelled");
  }

  // 3. A refused run was no run.
  Rig.expectGoodRun();
  EXPECT_EQ(Rig.run("refuse-busy").Status, 409);
  EXPECT_EQ(Rig.status(), R"({"activity":{"type":"idle"},"needs_input":null,)"
                          R"("last_run":{"type":"replied","finish":"done"}})");
  EXPECT_EQ(Rig.run("trap").Status, 200);
  EXPECT_EQ(at(Rig.status(), "last_run.type"), "failed");
}

// Test who can send requests.
// 1. The token.
// 2. With a token, Origin and Host are free.
// 3. Without a token, Origin and other hosts are refused.
// 4. The headers of a proxy, with and without a token.
// 5. The path, the method and the content type.
TEST(AgentServeTest, Access) {
  const auto Get = [](const ServeRig &Rig, std::string_view Lines,
                      std::string_view Path = "/v1/session/status") {
    return Rig.send(request("GET", Path, Lines));
  };

  constexpr std::array ProxyLines = {
      "Forwarded: for=192.0.2.1\r\n"sv,    "X-Forwarded-For: 192.0.2.1\r\n"sv,
      "x-forwarded-host: a.example\r\n"sv, "X-Forwarded-Proto: https\r\n"sv,
      "X-Real-IP: 192.0.2.1\r\n"sv,        "Via: 1.1 proxy\r\n"sv};

  // 1. The token.
  {
    auto Serve = shortGraces();
    Serve.Token = "0123456789abcdef";
    ServeRig Rig(agentFixture05(), Serve);
    const std::string Good =
        "Host: a\r\nAuthorization: Bearer 0123456789abcdef\r\n";
    for (const auto Lines :
         {"Host: a\r\n"sv, "Host: a\r\nAuthorization: Bearer nope\r\n"sv,
          "Host: a\r\nAuthorization: Bearer 0123456789abcde\r\n"sv,
          "Host: a\r\nAuthorization: Basic 0123456789abcdef\r\n"sv,
          "Host: a\r\nAuthorization: 0123456789abcdef\r\n"sv}) {
      for (const auto Path : {"/v1/session/status"sv, "/v1/foo"sv}) {
        const auto Res = Get(Rig, Lines, Path);
        EXPECT_EQ(Res.Status, 401) << Lines;
        EXPECT_NE(Res.Head.find("WWW-Authenticate: Bearer\r\n"),
                  std::string::npos);
        EXPECT_EQ(Res.Body.find("0123"), std::string::npos);
      }
    }
    EXPECT_EQ(Get(Rig, Good).Status, 200);
    EXPECT_EQ(Get(Rig, Good, "/v1/foo").Status, 404);

    // 2. With a token, Origin and Host are free.
    EXPECT_EQ(Get(Rig, Good + "Origin: http://evil.example\r\n").Status, 200);

    // 4. The headers of a proxy.
    for (const auto Line : ProxyLines) {
      EXPECT_EQ(Get(Rig, Good + std::string(Line)).Status, 200) << Line;
    }
  }

  ServeRig Rig;
  // 3. Without a token, Origin and other hosts are refused.
  {
    const std::string Port = ":" + std::to_string(Rig.Port) + "\r\n";
    EXPECT_EQ(Get(Rig, "Host: localhost\r\nOrigin: null\r\n").Status, 403);
    for (const auto Host :
         {"evil.example", "localhost.evil.example", "[::2]", "10.0.0.1"}) {
      EXPECT_EQ(Get(Rig, "Host: "s + Host + Port).Status, 403) << Host;
    }
    for (const auto Host : {"localhost", "LOCALHOST", "127.0.0.1", "[::1]"}) {
      EXPECT_EQ(Get(Rig, "Host: "s + Host + Port).Status, 200) << Host;
    }
  }

  // 4. The headers of a proxy.
  for (const auto Line : ProxyLines) {
    const auto Res = Get(Rig, "Host: localhost\r\n" + std::string(Line));
    EXPECT_EQ(Res.Status, 403) << Line;
    EXPECT_EQ(Res.get("error.code"), "forbidden") << Line;
    EXPECT_NE(Res.get("error.message").find("WASMEDGE_AGENT_SERVE_TOKEN"),
              std::string::npos)
        << Res.Body;
  }

  // 5. The path, the method and the content type.
  {
    const auto Post = [&Rig](std::string_view Type) {
      return Rig
          .send(request("POST", RunPath,
                        "Host: localhost\r\n" + std::string(Type),
                        R"({"input":"hello"})"))
          .Status;
    };
    EXPECT_EQ(Post("Content-Type: text/plain\r\n"), 415);
    EXPECT_EQ(Post(""), 415);
    EXPECT_EQ(Post("Content-Type: application/json; charset=utf-8\r\n"), 200);
    const auto Res = Get(Rig, "Host: localhost\r\n", RunPath);
    EXPECT_EQ(Res.Status, 405);
    EXPECT_NE(Res.Head.find("Allow: POST\r\n"), std::string::npos);
    for (const auto Path :
         {"/v1/foo", "/v1/responses/", "/v1/responses//cancel"}) {
      EXPECT_EQ(Get(Rig, "Host: localhost\r\n", Path).Status, 404) << Path;
    }
  }
}

// Test the end of the server.
// 1. While idle.
// 2. During a run.
// 3. While the agent settles and a post waits.
// 4. During a run that ignores the stop.
// 5. While an agent loops after its outcome.
// 6. While the start code of a new engine loops.
TEST(AgentServeTest, Shutdown) {
  // 1. While idle.
  {
    ServeRig Rig;
    const auto Begin = Clock::now();
    EXPECT_EQ(Rig.stop(), 0);
    EXPECT_LT(Clock::now() - Begin, 4s);
  }

  // 2. During a run.
  {
    ServeRig Rig;
    Client Stream(Rig.Port, runRequest("slow", Streamed));
    Stream.responseId();
    Rig.signal();
    const auto Body = Stream.finish().Body;
    EXPECT_NE(Body.find("event: response.failed\n"), std::string::npos) << Body;
    EXPECT_NE(Body.find(R"("status":"cancelled")"), std::string::npos) << Body;
    EXPECT_EQ(Rig.wait(), 0);
  }

  // 3. While the agent settles and a post waits.
  {
    ServeRig Rig;
    Rig.linger();
    Client Waiting(Rig.Port,
                   runRequest("hello", R"(,"cosmonic":{"run_id":"waiting"})"));
    EXPECT_TRUE(Rig.waitStatus("activity.run_id", "waiting"));
    Rig.signal();
    EXPECT_EQ(Waiting.finish().Status, 503);
    Rig.release();
    EXPECT_EQ(Rig.wait(), 0);
  }

  // 4. During a run that ignores the stop.
  {
    ServeRig Rig;
    Client Post(Rig.Port, runRequest("early-spin"));
    EXPECT_TRUE(Rig.waitStatus("activity.type", "running"));
    std::this_thread::sleep_for(LoopTime);
    Rig.signal();
    EXPECT_EQ(Post.finish().Status, 503);
    EXPECT_EQ(Rig.wait(), 0);
  }

  // 5 and 6. The server does not wait for the agent much longer than
  // StopGrace.
  for (const auto Word : {"after-spin", "trap"}) {
    ServeRig Rig;
    Rig.setAgent(AgentTest::loopingAgent());
    EXPECT_EQ(Rig.run(Word).Status, 200);
    std::this_thread::sleep_for(LoopTime);
    const auto Begin = Clock::now();
    EXPECT_EQ(Rig.stop(), 0);
    EXPECT_LT(Clock::now() - Begin, 5s) << Word;
  }
}

// Test the change of the engine after a run.
// 1. An agent that loops after its outcome.
// 2. A new engine that cannot start.
TEST(AgentServeTest, NewEngine) {
  auto Serve = shortGraces();
  Serve.SettleTime = 100ms;
  ServeRig Rig(agentFixture05(), Serve);

  // 1. The next post waits for the new engine.
  {
    EXPECT_EQ(Rig.run("after-spin").get("status"), "completed");
    const auto Begin = Clock::now();
    Rig.expectGoodRun();
    EXPECT_LT(Clock::now() - Begin, 5s);
  }

  // 2. Each run tries again.
  {
    constexpr std::array<WasmEdge::Byte, 4> Broken{0x01, 0x02, 0x03, 0x04};
    Rig.setAgent(Broken);
    EXPECT_EQ(Rig.run("trap").get("status"), "failed");
    for (int I = 0; I < 2; ++I) {
      const auto Res = Rig.run("hello");
      EXPECT_EQ(Res.Status, 500);
      EXPECT_EQ(Res.get("error.code"), "agent_failed") << Res.Body;
    }
    Rig.setAgent(agentFixture05());
    Rig.expectGoodRun();
  }
}

/// The cases of the test OverdueWorkers.
void checkOverdueWorkers() {
  AgentTest::TempDir Dir;
  std::filesystem::create_directories(Dir.Path);
  ToolSpec Kit;
  Kit.Path = (Dir.Path / "kit.wasm").string();
  writeWasm(Kit.Path, AgentTest::toolsKit());
  auto Serve = shortGraces();
  Serve.ToolDeadline = 500ms;
  Serve.MaxOverdueWorkers = 1;
  // Long enough that a slow machine still sees the worker as overdue.
  constexpr auto Nap = R"(tool:nap:{\"ms\":3000})"sv;

  // 1. The run gets its reply, and the server ends with 1.
  {
    ServeRig Rig(agentFixture05(), Serve, {Kit});
    const auto Res = Rig.run(Nap);
    EXPECT_EQ(Res.Status, 200);
    EXPECT_EQ(Res.get("status"), "completed") << Res.Body;
    EXPECT_NE(Res.Body.find("timed-out"), std::string::npos) << Res.Body;
    EXPECT_EQ(Rig.wait(), 1);
  }

  // 2. The worker of a cancelled run is overdue while the next run settles.
  {
    ServeRig Rig(agentFixture05(), Serve, {Kit});
    Client Stream(Rig.Port, runRequest(Nap, Streamed));
    const auto Id = Stream.responseId();
    std::this_thread::sleep_for(LoopTime);
    // The agent still gives an outcome after its call was cancelled.
    EXPECT_EQ(Rig.cancel(Id).Status, 200);
    Rig.linger();
    Client Waiting(Rig.Port, runRequest("hello"));
    EXPECT_TRUE(Rig.waitStatus("activity.type", "running"));
    std::this_thread::sleep_for(Serve.ToolDeadline);
    Rig.signal();
    EXPECT_EQ(Waiting.finish().Status, 503);
    Rig.release();
    EXPECT_EQ(Rig.wait(), 0);
  }
}

// Test a tool call that runs on after its deadline.
// 1. The run gets its reply, and the server ends with 1.
// 2. A server that was told to end before it saw that ends with 0.
TEST(AgentServeTest, OverdueWorkers) {
  ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  // The server leaves the worker behind, so the process ends as the command
  // does then, without the static destructors.
  EXPECT_EXIT(
      {
        checkOverdueWorkers();
        std::fflush(stdout);
        ::_exit(HasFailure() ? 1 : 0);
      },
      ::testing::ExitedWithCode(0), "");
}

} // namespace
