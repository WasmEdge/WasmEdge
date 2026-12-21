// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/chat.h"
#include "core/freeform.h"
#include "core/models.h"
#include "core/net.h"
#include "core/responses.h"
#include "testserver.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <set>
#include <spdlog/sinks/ostream_sink.h>
#include <spdlog/spdlog.h>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace WasmEdge::Agent;
using namespace std::literals;
using AgentTest::SeenRequest;
using AgentTest::ServerScript;
using AgentTest::ServerStep;
using AgentTest::TestServer;
using Clock = std::chrono::steady_clock;

// A model with api=chat for OpenAI.
std::shared_ptr<const ModelHandle> openModel(Provider Kind, uint16_t Port) {
  const std::string Base = "http://127.0.0.1:" + std::to_string(Port);
  ModelInfo Info;
  Info.Api = OpenAIApi::Chat;
  ModelRegistry Reg(
      {ModelBinding{"m", Kind, "m",
                    Kind == Provider::OpenAI ? Base + "/v1" : Base}},
      {{"m", Info}}, Credentials{});
  auto Res = Reg.open("m");
  EXPECT_TRUE(Res);
  return Res ? *Res : nullptr;
}

ChatRequest hello(std::optional<uint32_t> DeadlineMs = std::nullopt) {
  ChatRequest Request;
  Request.Messages.push_back(UserMessage{{TextContent{"Hi"}}, std::nullopt});
  Request.Options.Meta.DeadlineMs = DeadlineMs;
  return Request;
}

std::unique_ptr<PollWait> makeWait() {
  auto Res = PollWait::create();
  EXPECT_TRUE(Res);
  return Res ? std::move(*Res) : nullptr;
}

ServerScript respond(std::vector<ServerStep> Steps) {
  ServerScript Script;
  Script.Steps = std::move(Steps);
  return Script;
}

std::chrono::milliseconds since(Clock::time_point Start) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() -
                                                               Start);
}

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

const std::string OpenAIStream =
    textFrame("He") + textFrame("llo") +
    R"(data: {"model":"m","choices":[{"index":0,"delta":{},"finish_reason":"stop"}]})"
    "\n\ndata: [DONE]\n\n";

const std::string AnthropicStream =
    R"(event: message_start
data: {"type":"message_start","message":{"id":"msg_1","type":"message","role":"assistant","model":"m","content":[],"stop_reason":null,"usage":{"input_tokens":3,"output_tokens":1}}}

event: content_block_start
data: {"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"Hi"}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":" there"}}

event: content_block_stop
data: {"type":"content_block_stop","index":0}

event: message_delta
data: {"type":"message_delta","delta":{"stop_reason":"end_turn","stop_sequence":null},"usage":{"output_tokens":2}}

event: message_stop
data: {"type":"message_stop"}

)";

// A wait that aborts its caller once Abort is set.
class AbortWait final : public IoWait {
public:
  WaitResult wait(uint64_t Handle, bool Write,
                  Clock::time_point Until) noexcept override {
    if (Abort) {
      return WaitResult::Aborted;
    }
    return Inner->wait(Handle, Write, Until);
  }
  bool cancelled() const noexcept override { return Inner->cancelled(); }
  std::optional<WasmEdge::ErrCode> abortCode() const noexcept override {
    if (Abort) {
      return WasmEdge::ErrCode::Value::Interrupted;
    }
    return std::nullopt;
  }

  std::unique_ptr<PollWait> Inner = makeWait();
  bool Abort = false;
};

std::string errorHead(size_t Length) {
  return "HTTP/1.1 500 Internal Server Error\r\n"
         "Content-Type: application/json\r\nContent-Length: " +
         std::to_string(Length) + "\r\n\r\n";
}

// The text of every text chunk, then the outcome.
struct Drained {
  std::vector<std::string> Texts;
  std::optional<cxx20::expected<Completion, GenerationError>> Outcome;
};

Drained drain(ChatCall &Call, IoWait &Wait) {
  Drained Out;
  while (auto Chunks = Call.next(Wait)) {
    EXPECT_FALSE(Chunks->empty());
    for (const auto &C : *Chunks) {
      if (const auto *Text = std::get_if<TextContent>(&C.Delta)) {
        Out.Texts.push_back(Text->Text);
      }
    }
  }
  Out.Outcome = Call.outcome();
  return Out;
}

std::string feedAll(std::string_view Text, size_t Step) {
  FreeformUnwrapper Unwrap;
  std::string Out;
  for (size_t I = 0; I < Text.size(); I += Step) {
    Out += Unwrap.feed(Text.substr(I, Step));
  }
  return Out;
}

const std::string ResponsesStream =
    R"(data: {"type":"response.output_text.delta","output_index":0,"content_index":0,"delta":"Hi"}

data: {"type":"response.completed","response":{"status":"completed","output":[]}}

)";

std::string errorAnswer(uint16_t Status, std::string_view Body) {
  return "HTTP/1.1 " + std::to_string(Status) +
         " Error\r\nContent-Length: " + std::to_string(Body.size()) +
         "\r\n\r\n" + std::string(Body);
}

std::string errorBody(std::string_view Code, std::string_view Param = {}) {
  return R"({"error":{"message":"refused","code":")" + std::string(Code) +
         R"(","param":")" + std::string(Param) + "\"}}";
}

bool isResponses(const SeenRequest &Request) {
  return Request.Head.rfind("POST /v1/responses HTTP/1.1\r\n", 0) == 0;
}

using Steps = std::vector<ServerStep>;

// Answers up to 8 connections by the path of the request.
ServerScript byPath(Steps Responses, Steps Chat) {
  ServerScript Script;
  Script.Connections = 8;
  Script.Answer = [Responses = std::move(Responses),
                   Chat = std::move(Chat)](const SeenRequest &Request) {
    return isResponses(Request) ? Responses : Chat;
  };
  return Script;
}

const Steps ChatReply{ServerStep::send(std::string(SseHead) + OpenAIStream)};
const Steps ResponsesReply{
    ServerStep::send(std::string(SseHead) + ResponsesStream)};

Steps refusal(uint16_t Status, std::string_view Body = {}) {
  return {ServerStep::send(errorAnswer(Status, Body))};
}

// R for each request to /responses so far, and C for each other one.
std::string paths(TestServer &Server) {
  std::string Out;
  for (const auto &Request : Server.arrived()) {
    Out += isResponses(Request) ? 'R' : 'C';
  }
  return Out;
}

// The log line of a fallback that is remembered.
std::string logLine(std::string_view Status, std::string_view Alias = "m") {
  return "<info> model '" + std::string(Alias) +
         "': the server does not support this Responses API request (HTTP " +
         std::string(Status) + "), using chat completions\n";
}

// The log line of a fallback for one call only.
std::string onceLine(std::string_view Status, std::string_view Alias = "m") {
  return "<info> model '" + std::string(Alias) +
         "': using chat completions for this call only (HTTP " +
         std::string(Status) + ")\n";
}

constexpr std::string_view SecretKey = "sk-secret";

ModelRegistry registry(const TestServer &Server,
                       OpenAIApi Api = OpenAIApi::Auto,
                       std::string Alias = "m") {
  Credentials Keys;
  Keys.OpenAI = std::string(SecretKey);
  ModelInfo Info;
  Info.Api = Api;
  return ModelRegistry(
      {ModelBinding{Alias, Provider::OpenAI, "m",
                    "http://127.0.0.1:" + std::to_string(Server.port()) +
                        "/v1"}},
      {{Alias, Info}}, std::move(Keys));
}

// The text of the whole reply, or the error of start.
cxx20::expected<std::string, RequestError>
call(const ModelRegistry &Reg, const ChatRequest &Request = hello(),
     std::string_view Alias = "m") {
  auto Wait = makeWait();
  auto Call = ChatCall::start(*Reg.open(Alias), Request, *Wait, Clock::now());
  if (!Call) {
    return cxx20::unexpected(Call.error());
  }
  auto R = drain(**Call, *Wait);
  EXPECT_TRUE(R.Outcome && *R.Outcome);
  std::string Text;
  for (const auto &Piece : R.Texts) {
    Text += Piece;
  }
  return Text;
}

// Collects the lines of the default logger while it lives.
class LogLines {
public:
  LogLines() : Previous(spdlog::default_logger()) {
    auto Logger = std::make_shared<spdlog::logger>(
        "agent-chat", std::make_shared<spdlog::sinks::ostream_sink_mt>(Log));
    Logger->set_pattern("<%l> %v");
    Logger->set_level(spdlog::level::info);
    spdlog::set_default_logger(std::move(Logger));
  }
  ~LogLines() { spdlog::set_default_logger(Previous); }
  std::string text() const { return Log.str(); }

private:
  std::ostringstream Log;
  std::shared_ptr<spdlog::logger> Previous;
};

// A wait that is aborted without a stop of the request in progress.
class LateAbortWait final : public IoWait {
public:
  WaitResult wait(uint64_t Handle, bool Write,
                  Clock::time_point Until) noexcept override {
    return Inner->wait(Handle, Write, Until);
  }
  bool cancelled() const noexcept override { return false; }
  std::optional<WasmEdge::ErrCode> abortCode() const noexcept override {
    return WasmEdge::ErrCode::Value::Interrupted;
  }

private:
  std::unique_ptr<PollWait> Inner = makeWait();
};

// Test ChatCall.
// 1. An OpenAI stream gives its chunks, then the completion.
// 2. An Anthropic stream gives its chunks, then the completion.
// 3. A 401 gives not-authenticated from start.
// 4. A cut-off stream gives its chunk, then temporarily-unavailable.
// 5. A deadline with a silent server times out start.
// 6. A deadline after the head times out the generation.
// 7. A cancel during a wait, and a cancel after the completion.
// 8. A port with no listener gives temporarily-unavailable.
// 9. A server that does not close after [DONE].
// 10. A 2xx JSON body gives other.
// 11. A deadline that passed before start.
// 12. A null model.
// 13. A request that does not encode.
// 14. The request adaptations ride on the first chunk.
// 15. An abort after the head.
// 16. A 2 MiB error body.
// 17. An event over the SSE limit.
// 18. A deadline while the error body arrives.
TEST(AgentChatTest, Call) {
  // 1. An OpenAI stream gives its text chunks in order.
  {
    TestServer Server;
    Server.expect(respond({ServerStep::send(std::string(SseHead)),
                           ServerStep::send(OpenAIStream)}));
    auto Wait = makeWait();
    auto Call = ChatCall::start(openModel(Provider::OpenAI, Server.port()),
                                hello(), *Wait, Clock::now());
    ASSERT_TRUE(Call) << Call.error().Text;
    auto R = drain(**Call, *Wait);
    EXPECT_EQ(R.Texts, (std::vector<std::string>{"He", "llo"}));
    ASSERT_TRUE(R.Outcome && *R.Outcome) << R.Outcome->error().Text;
    EXPECT_EQ((*R.Outcome)->Finish.Case, FinishReason::Kind::Stop);
    const auto Seen = Server.requests();
    ASSERT_EQ(Seen.size(), 1u);
    EXPECT_EQ(Seen[0].Head.rfind("POST /v1/chat/completions HTTP/1.1\r\n", 0),
              0u);
  }

  // 2. An Anthropic stream gives its chunks.
  {
    TestServer Server;
    Server.expect(respond({ServerStep::send(std::string(SseHead)),
                           ServerStep::send(AnthropicStream)}));
    auto Wait = makeWait();
    auto Call = ChatCall::start(openModel(Provider::Anthropic, Server.port()),
                                hello(), *Wait, Clock::now());
    ASSERT_TRUE(Call) << Call.error().Text;
    auto R = drain(**Call, *Wait);
    EXPECT_EQ(R.Texts, (std::vector<std::string>{"Hi", " there"}));
    ASSERT_TRUE(R.Outcome && *R.Outcome) << R.Outcome->error().Text;
    EXPECT_EQ((*R.Outcome)->Finish.Case, FinishReason::Kind::Stop);
    const auto Seen = Server.requests();
    ASSERT_EQ(Seen.size(), 1u);
    EXPECT_EQ(Seen[0].Head.rfind("POST /v1/messages HTTP/1.1\r\n", 0), 0u);
  }

  // 3. A 401 gives not-authenticated from start.
  {
    TestServer Server;
    const std::string Body =
        R"({"error":{"message":"Incorrect API key","code":"invalid_api_key"}})";
    Server.expect(respond({ServerStep::send(
        "HTTP/1.1 401 Unauthorized\r\nContent-Type: application/json\r\n"
        "Content-Length: " +
        std::to_string(Body.size()) + "\r\n\r\n" + Body)}));
    auto Wait = makeWait();
    auto Call = ChatCall::start(openModel(Provider::OpenAI, Server.port()),
                                hello(), *Wait, Clock::now());
    ASSERT_FALSE(Call);
    EXPECT_EQ(Call.error().Case, RequestError::Kind::NotAuthenticated);
  }

  // 4. The server sends the head and one text frame, then closes.
  {
    TestServer Server;
    Server.expect(respond({ServerStep::send(std::string(ChunkedSseHead)),
                           ServerStep::send(chunked(textFrame("Hi"))),
                           ServerStep::sleep(100ms), ServerStep::close()}));
    auto Wait = makeWait();
    auto Call = ChatCall::start(openModel(Provider::OpenAI, Server.port()),
                                hello(), *Wait, Clock::now());
    ASSERT_TRUE(Call) << Call.error().Text;
    auto R = drain(**Call, *Wait);
    EXPECT_EQ(R.Texts, (std::vector<std::string>{"Hi"}));
    ASSERT_TRUE(R.Outcome && !*R.Outcome);
    EXPECT_EQ(R.Outcome->error().Case,
              GenerationError::Kind::TemporarilyUnavailable);
  }

  // 5. deadline-ms 200 with a server that never answers.
  {
    TestServer Server;
    Server.expect(respond({ServerStep::sleep(30s)}));
    auto Wait = makeWait();
    const auto Start = Clock::now();
    auto Call = ChatCall::start(openModel(Provider::OpenAI, Server.port()),
                                hello(200), *Wait, Start);
    ASSERT_FALSE(Call);
    EXPECT_EQ(Call.error().Case, RequestError::Kind::TimedOut);
    EXPECT_LT(since(Start), 5s);
  }

  // 6. deadline-ms 2000 with a server that sends the head, then waits.
  {
    TestServer Server;
    Server.expect(respond(
        {ServerStep::send(std::string(SseHead)), ServerStep::sleep(30s)}));
    auto Wait = makeWait();
    const auto Start = Clock::now();
    auto Call = ChatCall::start(openModel(Provider::OpenAI, Server.port()),
                                hello(2000), *Wait, Start);
    ASSERT_TRUE(Call) << Call.error().Text;
    auto R = drain(**Call, *Wait);
    ASSERT_TRUE(R.Outcome && !*R.Outcome);
    EXPECT_EQ(R.Outcome->error().Case, GenerationError::Kind::TimedOut);
    EXPECT_LT(since(Start), 10s);
  }

  // 7. A cancel from a second thread while next waits.
  {
    TestServer Server;
    Server.expect(respond(
        {ServerStep::send(std::string(SseHead)), ServerStep::sleep(30s)}));
    auto Wait = makeWait();
    const auto Start = Clock::now();
    auto Call = ChatCall::start(openModel(Provider::OpenAI, Server.port()),
                                hello(), *Wait, Start);
    ASSERT_TRUE(Call) << Call.error().Text;
    ChatCall &Ref = **Call;
    std::thread Canceller([&Ref, &Wait]() {
      std::this_thread::sleep_for(100ms);
      Ref.cancel();
      Wait->cancel();
    });
    auto R = drain(Ref, *Wait);
    Canceller.join();
    ASSERT_TRUE(R.Outcome && !*R.Outcome);
    EXPECT_EQ(R.Outcome->error().Case, GenerationError::Kind::Cancelled);
    EXPECT_FALSE(Ref.abortCode());
    EXPECT_LT(since(Start), 5s);
  }
  // 7. A cancel after the completion leaves the completion.
  {
    TestServer Server;
    Server.expect(respond({ServerStep::send(std::string(SseHead)),
                           ServerStep::send(OpenAIStream)}));
    auto Wait = makeWait();
    auto Call = ChatCall::start(openModel(Provider::OpenAI, Server.port()),
                                hello(), *Wait, Clock::now());
    ASSERT_TRUE(Call) << Call.error().Text;
    auto R = drain(**Call, *Wait);
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    (*Call)->cancel();
    Wait->cancel();
    EXPECT_FALSE((*Call)->next(*Wait));
    EXPECT_TRUE((*Call)->outcome());
  }

  // 8. A port with no listener.
  {
    uint16_t Port = 0;
    {
      TestServer Closed;
      Port = Closed.port();
    }
    auto Wait = makeWait();
    auto Call = ChatCall::start(openModel(Provider::OpenAI, Port), hello(),
                                *Wait, Clock::now());
    ASSERT_FALSE(Call);
    EXPECT_EQ(Call.error().Case, RequestError::Kind::TemporarilyUnavailable);
  }

  // 9. The server sends a whole stream, then waits 30 s without closing.
  {
    TestServer Server;
    Server.expect(
        respond({ServerStep::send(std::string(SseHead)),
                 ServerStep::send(OpenAIStream), ServerStep::sleep(30s)}));
    auto Wait = makeWait();
    const auto Start = Clock::now();
    auto Call = ChatCall::start(openModel(Provider::OpenAI, Server.port()),
                                hello(), *Wait, Start);
    ASSERT_TRUE(Call) << Call.error().Text;
    auto R = drain(**Call, *Wait);
    ASSERT_TRUE(R.Outcome && *R.Outcome) << R.Outcome->error().Text;
    EXPECT_LT(since(Start), 5s);
  }

  // 10. A 2xx application/json body.
  {
    TestServer Server;
    const std::string Body = R"({"id":"x","choices":[]})";
    Server.expect(respond({ServerStep::send(
        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
        "Content-Length: " +
        std::to_string(Body.size()) + "\r\n\r\n" + Body)}));
    auto Wait = makeWait();
    auto Call = ChatCall::start(openModel(Provider::OpenAI, Server.port()),
                                hello(), *Wait, Clock::now());
    ASSERT_TRUE(Call) << Call.error().Text;
    auto R = drain(**Call, *Wait);
    EXPECT_TRUE(R.Texts.empty());
    ASSERT_TRUE(R.Outcome && !*R.Outcome);
    EXPECT_EQ(R.Outcome->error().Case, GenerationError::Kind::Other);
    EXPECT_EQ(R.Outcome->error().Text,
              "the provider reply is not an event stream");
  }

  // 11. deadline-ms 1000 with CallStart 2 s in the past.
  {
    TestServer Server;
    auto Wait = makeWait();
    const auto Start = Clock::now();
    auto Call = ChatCall::start(openModel(Provider::OpenAI, Server.port()),
                                hello(1000), *Wait, Start - 2s);
    ASSERT_FALSE(Call);
    EXPECT_EQ(Call.error().Case, RequestError::Kind::TimedOut);
    EXPECT_LT(since(Start), 1s);
    EXPECT_TRUE(Server.requests().empty());
  }

  // 12. A null model gives other.
  {
    auto Wait = makeWait();
    auto Call = ChatCall::start(nullptr, hello(), *Wait, Clock::now());
    ASSERT_FALSE(Call);
    EXPECT_EQ(Call.error().Case, RequestError::Kind::Other);
    EXPECT_EQ(Call.error().Text, "no model");
  }

  // 13. A host with a space gives other before any connection.
  {
    TestServer Server;
    auto Bad = std::make_shared<ModelHandle>(
        *openModel(Provider::OpenAI, Server.port()));
    Bad->Endpoint.Host = "bad host";
    auto Wait = makeWait();
    auto Call = ChatCall::start(Bad, hello(), *Wait, Clock::now());
    ASSERT_FALSE(Call);
    EXPECT_EQ(Call.error().Case, RequestError::Kind::Other);
    EXPECT_TRUE(Server.requests().empty());
  }

  // 14. A dropped attachment is reported on the first chunk only.
  {
    TestServer Server;
    Server.expect(respond({ServerStep::send(std::string(SseHead)),
                           ServerStep::send(OpenAIStream)}));
    auto Request = hello();
    Attachment Csv;
    Csv.MediaType = "text/csv";
    Csv.Bytes = {'a'};
    std::get<UserMessage>(Request.Messages[0]).Content.push_back(Csv);
    auto Wait = makeWait();
    auto Call = ChatCall::start(openModel(Provider::OpenAI, Server.port()),
                                Request, *Wait, Clock::now());
    ASSERT_TRUE(Call) << Call.error().Text;
    std::vector<Chunk> Chunks;
    while (auto Next = (*Call)->next(*Wait)) {
      Chunks.insert(Chunks.end(), Next->begin(), Next->end());
    }
    ASSERT_EQ(Chunks.size(), 2u);
    ASSERT_EQ(Chunks[0].Adaptations.size(), 1u);
    EXPECT_EQ(Chunks[0].Adaptations[0].Case, Adaptation::Kind::PartDropped);
    EXPECT_EQ(Chunks[0].Adaptations[0].Part, PartKind::Attachment);
    EXPECT_TRUE(Chunks[1].Adaptations.empty());
    auto Outcome = (*Call)->outcome();
    ASSERT_TRUE(Outcome);
    EXPECT_EQ(Outcome->Adaptations.size(), 1u);
  }

  // 15. An abort while next waits gives cancelled and the abort code.
  {
    TestServer Server;
    Server.expect(respond(
        {ServerStep::send(std::string(SseHead)), ServerStep::sleep(30s)}));
    AbortWait Wait;
    const auto Start = Clock::now();
    auto Call = ChatCall::start(openModel(Provider::OpenAI, Server.port()),
                                hello(), Wait, Start);
    ASSERT_TRUE(Call) << Call.error().Text;
    Wait.Abort = true;
    auto R = drain(**Call, Wait);
    ASSERT_TRUE(R.Outcome && !*R.Outcome);
    EXPECT_EQ(R.Outcome->error().Case, GenerationError::Kind::Cancelled);
    ASSERT_TRUE((*Call)->abortCode());
    EXPECT_EQ(*(*Call)->abortCode(), WasmEdge::ErrCode::Value::Interrupted);
    EXPECT_LT(since(Start), 5s);
  }

  // 16. A 500 with a 2 MiB body is read up to 1 MiB and classified.
  {
    TestServer Server;
    const std::string Body(2 * 1024 * 1024, 'x');
    Server.expect(respond({ServerStep::send(errorHead(Body.size()) + Body)}));
    auto Wait = makeWait();
    auto Call = ChatCall::start(openModel(Provider::OpenAI, Server.port()),
                                hello(), *Wait, Clock::now());
    ASSERT_FALSE(Call);
    EXPECT_EQ(Call.error().Case, RequestError::Kind::TemporarilyUnavailable);
    EXPECT_EQ(Call.error().Text, "HTTP 500");
  }

  // 17. A data line of more than 16 MiB gives other.
  {
    TestServer Server;
    Server.expect(respond(
        {ServerStep::send(std::string(SseHead)),
         ServerStep::send("data: " + std::string(17 * 1024 * 1024, 'x'))}));
    auto Wait = makeWait();
    auto Call = ChatCall::start(openModel(Provider::OpenAI, Server.port()),
                                hello(), *Wait, Clock::now());
    ASSERT_TRUE(Call) << Call.error().Text;
    auto R = drain(**Call, *Wait);
    ASSERT_TRUE(R.Outcome && !*R.Outcome);
    EXPECT_EQ(R.Outcome->error().Case, GenerationError::Kind::Other);
  }

  // 18. deadline-ms 500 with a 500 head and a body that stalls.
  {
    TestServer Server;
    Server.expect(respond({ServerStep::send(errorHead(100) + R"({"error":)"),
                           ServerStep::sleep(30s)}));
    auto Wait = makeWait();
    const auto Start = Clock::now();
    auto Call = ChatCall::start(openModel(Provider::OpenAI, Server.port()),
                                hello(500), *Wait, Start);
    ASSERT_FALSE(Call);
    EXPECT_EQ(Call.error().Case, RequestError::Kind::TemporarilyUnavailable);
    EXPECT_LT(since(Start), 5s);
  }
}

// Test the fallback from the Responses API to Chat Completions.
// 1. Two calls for each first answer: the paths and the result.
// 2. A 2xx body that is no event stream causes no fallback.
// 3. The classes of responsesFallback.
// 4. A refused option that only Chat Completions has goes there directly.
// 5. A refused option that neither API has opens no connection.
// 6. A chat request that cannot be prepared after a refusal gives its error.
// 7. The adaptations are those of the request that was accepted.
// 8. A deadline that ends during a slow 404.
// 9. A cancel during the first and during the second request.
// 10. An abort during the first request.
// 11. Two threads log one line, without the key.
// 12. A replayed reasoning item that the server refuses.
// 13. A grammar tool and an effort that the server refuses.
TEST(AgentChatTest, Fallback) {
  using Kind = RequestError::Kind;
  const LogLines Quiet;
  const auto Refusing = [] {
    auto Request = hello();
    Request.Options.RefuseUnrepresentable = true;
    return Request;
  };

  // 1. Two calls for each first answer: the paths and the result.
  {
    struct Case {
      std::string Name;
      Steps Responses;
      Steps Chat;
      std::string Paths;
      std::optional<Kind> Error;
      std::string Text = {};
      OpenAIApi Api = OpenAIApi::Auto;
    };
    std::vector<Case> Cases{
        {"a stream", ResponsesReply, ChatReply, "RR", std::nullopt, "Hi"},
        {"404 HTML", refusal(404, "<html>Not Found</html>"), ChatReply, "RCC",
         std::nullopt, "Hello"},
        {"404 empty", refusal(404), ChatReply, "RCC", std::nullopt, "Hello"},
        {"405", refusal(405), ChatReply, "RCC", std::nullopt, "Hello"},
        {"501", refusal(501), ChatReply, "RCC", std::nullopt, "Hello"},
        {"404 cut off",
         {ServerStep::send("HTTP/1.1 404 Not Found\r\n"
                           "Content-Length: 100\r\n\r\n<html>")},
         ChatReply,
         "RCRC",
         std::nullopt,
         "Hello"},
        {"404 over 1 MiB", refusal(404, std::string(2 * 1024 * 1024, 'x')),
         ChatReply, "RCRC", std::nullopt, "Hello"},
        {"404 context", refusal(404, errorBody("context_length_exceeded")),
         ChatReply, "RR", Kind::ContextLengthExceeded, "refused"},
        {"404 model", refusal(404, errorBody("model_not_found")), ChatReply,
         "RR", Kind::Other, "HTTP 404: refused"},
        {"404, then 500", refusal(404), refusal(500), "RCC",
         Kind::TemporarilyUnavailable, "HTTP 500"},
        {"400, then 400", refusal(400, errorBody("", "store")),
         refusal(400, R"({"error":{"message":"second"}})"), "RCRC", Kind::Other,
         "HTTP 400: second"},
        {"422 store", refusal(422, errorBody("", "store")), ChatReply, "RCC",
         std::nullopt, "Hello"},
        {"400 max_output_tokens",
         refusal(400, errorBody("", "max_output_tokens")), ChatReply, "RR",
         Kind::InvalidOptions, "refused"},
        {"400 tool_choice", refusal(400, errorBody("", "tool_choice")),
         ChatReply, "RR", Kind::InvalidOptions, "refused"},
        {"400 no param", refusal(400, errorBody("")), ChatReply, "RCRC",
         std::nullopt, "Hello"},
        {"400 no error object", refusal(400, R"({"detail":"refused"})"),
         ChatReply, "RCRC", std::nullopt, "Hello"},
        {"422 empty", refusal(422), ChatReply, "RCRC", std::nullopt, "Hello"},
        {"400 context",
         refusal(400, errorBody("context_length_exceeded", "input")), ChatReply,
         "RR", Kind::ContextLengthExceeded, "refused"},
        {"401", refusal(401), ChatReply, "RR", Kind::NotAuthenticated,
         "the provider rejected the credentials (HTTP 401)"},
        {"429", refusal(429), ChatReply, "RR", Kind::RateLimited, "HTTP 429"},
        {"500", refusal(500), ChatReply, "RR", Kind::TemporarilyUnavailable,
         "HTTP 500"},
        {"404, api=responses", refusal(404), ChatReply, "RR", Kind::Other,
         "HTTP 404", OpenAIApi::Responses},
        {"400, api=responses", refusal(400, errorBody("", "store")), ChatReply,
         "RR", Kind::Other, "HTTP 400: refused", OpenAIApi::Responses},
        {"api=chat", ResponsesReply, ChatReply, "CC", std::nullopt, "Hello",
         OpenAIApi::Chat}};
    for (const auto &[Param, Paths] :
         {std::pair{"store", "RCC"}, std::pair{"include[0]", "RCC"},
          std::pair{"input[1].type", "RCRC"},
          std::pair{"reasoning.effort", "RCRC"},
          std::pair{"tools[0].type", "RCRC"}}) {
      Cases.push_back({"400 "s + Param, refusal(400, errorBody("", Param)),
                       ChatReply, Paths, std::nullopt, "Hello"});
    }
    for (const auto &C : Cases) {
      SCOPED_TRACE(C.Name);
      const LogLines Log;
      TestServer Server;
      Server.expect(byPath(C.Responses, C.Chat));
      const auto Reg = registry(Server, C.Api);
      for (int I = 0; I < 2; ++I) {
        auto Res = call(Reg);
        if (C.Error) {
          ASSERT_FALSE(Res);
          EXPECT_EQ(Res.error().Case, *C.Error);
          EXPECT_EQ(Res.error().Text, C.Text);
        } else {
          ASSERT_TRUE(Res) << Res.error().Text;
          EXPECT_EQ(*Res, C.Text);
        }
      }
      EXPECT_EQ(paths(Server), C.Paths);
      // The name of a fallback starts with the status. RCC is remembered,
      // RCRC is not.
      const auto Status = C.Name.substr(0, 3);
      EXPECT_EQ(Log.text(), C.Paths == "RCC" ? logLine(Status)
                            : C.Paths == "RCRC"
                                ? onceLine(Status) + onceLine(Status)
                                : "");
    }
  }

  // 2. A 2xx body that is no event stream causes no fallback.
  {
    TestServer Server;
    Server.expect(byPath(
        {ServerStep::send("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\n{}")},
        ChatReply));
    const auto Reg = registry(Server);
    auto Wait = makeWait();
    auto Call = ChatCall::start(*Reg.open("m"), hello(), *Wait, Clock::now());
    ASSERT_TRUE(Call) << Call.error().Text;
    auto R = drain(**Call, *Wait);
    ASSERT_TRUE(R.Outcome && !*R.Outcome);
    EXPECT_EQ(R.Outcome->error().Case, GenerationError::Kind::Other);
    EXPECT_EQ(paths(Server), "R");
  }

  // 3. The classes of responsesFallback.
  {
    const auto Store = errorBody("", "store");
    EXPECT_EQ(responsesFallback(false, 400, Store), Fallback::No);
    EXPECT_EQ(responsesFallback(false, 422, Store), Fallback::No);
    EXPECT_EQ(responsesFallback(true, 400, Store), Fallback::RememberIfWorks);
    EXPECT_EQ(responsesFallback(true, 422, Store), Fallback::RememberIfWorks);
    EXPECT_EQ(responsesFallback(true, 403, Store), Fallback::No);
    EXPECT_EQ(responsesFallback(true, 400, errorBody("", "input_x")),
              Fallback::No);
    // An empty name stands for an error that names no field.
    for (const char *Param : {"input[1].type", "tools[0].format.definition",
                              "reasoning.effort", "instructions", ""}) {
      const auto Body = errorBody("", Param);
      EXPECT_EQ(responsesFallback(true, 400, Body), Fallback::Once) << Param;
      EXPECT_EQ(responsesFallback(true, 422, Body), Fallback::Once) << Param;
      EXPECT_EQ(responsesFallback(false, 400, Body), Fallback::No) << Param;
    }
    for (const bool Custom : {false, true}) {
      EXPECT_EQ(responsesFallback(Custom, 404, ""), Fallback::Remember);
      EXPECT_EQ(responsesFallback(Custom, 404, errorBody("model_not_found")),
                Fallback::No);
    }
  }

  // 4. A refused option that only Chat Completions has goes there directly.
  {
    TestServer Server;
    Server.expect(byPath(ResponsesReply, ChatReply));
    const auto Reg = registry(Server);
    LogLines Log;
    auto Request = Refusing();
    Request.Options.Stop = {"x"};
    auto Res = call(Reg, Request);
    ASSERT_TRUE(Res) << Res.error().Text;
    EXPECT_EQ(*Res, "Hello");
    EXPECT_EQ(paths(Server), "C");
    Res = call(Reg, Refusing());
    ASSERT_TRUE(Res) << Res.error().Text;
    EXPECT_EQ(*Res, "Hi");
    EXPECT_EQ(paths(Server), "CR");
    EXPECT_EQ(Log.text(), "");
    Res = call(registry(Server, OpenAIApi::Responses), Request);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().Case, Kind::Unrepresentable);
    EXPECT_EQ(paths(Server), "CR");
  }

  // 5. A refused option that neither API has opens no connection.
  {
    TestServer Server;
    Server.expect(byPath(ResponsesReply, ChatReply));
    auto Request = Refusing();
    Request.Options.Stop = {"x"};
    Request.Options.TopK = 5;
    auto Res = call(registry(Server), Request);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().Case, Kind::Unrepresentable);
    ASSERT_EQ(Res.error().Adaptations.size(), 2u);
    EXPECT_EQ(Res.error().Adaptations[0].Option, RequestOption::Stop);
    EXPECT_EQ(Res.error().Adaptations[1].Option, RequestOption::TopK);
    EXPECT_EQ(paths(Server), "");
  }

  ToolDef Freeform;
  Freeform.Name = "note";
  Freeform.Input = ToolDef::InputKind::Text;

  // 6. A chat request that cannot be prepared after a refusal gives its error,
  //    and a 400 is then not remembered.
  for (const auto &[Answer, Line] :
       {std::pair{refusal(404), logLine("404")},
        std::pair{refusal(400, errorBody("", "store")), onceLine("400")}}) {
    const LogLines Log;
    TestServer Server;
    Server.expect(byPath(Answer, ChatReply));
    auto Request = Refusing();
    Request.Options.Tools = {Freeform};
    auto Res = call(registry(Server), Request);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().Case, Kind::Unrepresentable);
    EXPECT_EQ(paths(Server), "R");
    EXPECT_EQ(Log.text(), Line);
  }

  // 7. The adaptations are those of the request that was accepted.
  {
    TestServer Server;
    Server.expect(byPath(refusal(404), ChatReply));
    auto Request = hello();
    Request.Options.Stop = {"x"};
    Request.Options.Tools = {Freeform};
    const auto Reg = registry(Server);
    auto Wait = makeWait();
    auto Call = ChatCall::start(*Reg.open("m"), Request, *Wait, Clock::now());
    ASSERT_TRUE(Call) << Call.error().Text;
    EXPECT_EQ((*Call)->wrappedTools(), (std::set<std::string>{"note"}));
    auto Chunks = (*Call)->next(*Wait);
    ASSERT_TRUE(Chunks);
    ASSERT_EQ(Chunks->front().Adaptations.size(), 1u);
    EXPECT_EQ(Chunks->front().Adaptations[0].Option,
              RequestOption::FreeformTools);
  }

  // 8. A deadline that ends during a slow 404 gives timed-out, and only the
  //    next call connects again.
  {
    TestServer Server;
    ServerScript Script;
    Script.Connections = 8;
    Script.Answer = [Slow = true](const SeenRequest &Request) mutable {
      if (std::exchange(Slow, false)) {
        return Steps{ServerStep::send("HTTP/1.1 404 Not Found\r\n"
                                      "Content-Length: 100\r\n\r\n<html>"),
                     ServerStep::sleep(1s)};
      }
      return isResponses(Request) ? refusal(404) : ChatReply;
    };
    Server.expect(std::move(Script));
    const auto Reg = registry(Server);
    auto Res = call(Reg, hello(400));
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().Case, Kind::TimedOut);
    EXPECT_EQ(Res.error().Text,
              "the deadline passed before the provider accepted the request");
    Res = call(Reg);
    ASSERT_TRUE(Res) << Res.error().Text;
    EXPECT_EQ(paths(Server), "RRC");
  }

  // 9. A cancel during the first and during the second request.
  for (const size_t Requests : {1u, 2u}) {
    TestServer Server;
    const Steps Stall{ServerStep::sleep(30s)};
    const Steps SlowBody{ServerStep::send("HTTP/1.1 404 Not Found\r\n"
                                          "Content-Length: 100\r\n\r\n<html>"),
                         ServerStep::sleep(30s)};
    Server.expect(byPath(Requests == 1 ? SlowBody : refusal(404), Stall));
    const auto Reg = registry(Server);
    auto Wait = makeWait();
    std::thread Canceller([&]() {
      const auto Until = Clock::now() + 10s;
      while (Server.arrived().size() < Requests && Clock::now() < Until) {
        std::this_thread::sleep_for(5ms);
      }
      std::this_thread::sleep_for(50ms);
      Wait->cancel();
    });
    const auto Start = Clock::now();
    auto Call = ChatCall::start(*Reg.open("m"), hello(), *Wait, Start);
    Canceller.join();
    ASSERT_FALSE(Call);
    EXPECT_EQ(Call.error().Case, Kind::Cancelled);
    EXPECT_LT(since(Start), 15s);
    EXPECT_EQ(paths(Server), Requests == 1 ? "R" : "RC");
  }

  // 10. An abort during the first request stops the second one.
  {
    TestServer Server;
    Server.expect(byPath(refusal(404), ChatReply));
    LateAbortWait Wait;
    const auto Reg = registry(Server);
    auto Call = ChatCall::start(*Reg.open("m"), hello(), Wait, Clock::now());
    ASSERT_FALSE(Call);
    EXPECT_EQ(Call.error().Case, Kind::Cancelled);
    EXPECT_EQ(paths(Server), "R");
  }

  // 11. Two threads log one line, without the key.
  {
    TestServer Server;
    auto Script = byPath(refusal(404, "sk-secret"), ChatReply);
    // The first answer waits for the connection of the other call.
    Script.Answer = [&Server, First = true, Answer = std::move(Script.Answer)](
                        const SeenRequest &Request) mutable {
      if (std::exchange(First, false)) {
        EXPECT_TRUE(Server.waitConnection());
      }
      return Answer(Request);
    };
    Server.expect(std::move(Script));
    const std::string Alias = "m\x1b-" + std::string(SecretKey);
    const auto Reg = registry(Server, OpenAIApi::Auto, Alias);
    LogLines Log;
    std::vector<std::string> Texts(2);
    std::vector<std::thread> Threads;
    for (auto &Text : Texts) {
      Threads.emplace_back(
          [&]() { Text = call(Reg, hello(), Alias).value_or(""); });
    }
    for (auto &Thread : Threads) {
      Thread.join();
    }
    EXPECT_EQ(Texts, (std::vector<std::string>{"Hello", "Hello"}));
    const auto Seen = paths(Server);
    EXPECT_EQ(std::count(Seen.begin(), Seen.end(), 'R'), 2);
    EXPECT_EQ(std::count(Seen.begin(), Seen.end(), 'C'), 2);
    EXPECT_EQ(Log.text(), logLine("404", "m-[key]"));
  }

  // 12. A replayed reasoning item that the server refuses goes to chat
  //     without it, and the next call uses the Responses API.
  {
    TestServer Server;
    ServerScript Script;
    Script.Connections = 8;
    Script.Answer = [](const SeenRequest &Request) {
      if (!isResponses(Request)) {
        return ChatReply;
      }
      return Request.Body.find("sealed") == std::string::npos
                 ? ResponsesReply
                 : refusal(400, errorBody("", "input[1].encrypted_content"));
    };
    Server.expect(std::move(Script));
    const std::string Alias = "m\x1b-" + std::string(SecretKey);
    const auto Reg = registry(Server, OpenAIApi::Auto, Alias);
    const LogLines Log;
    auto Request = hello();
    const auto Frame = makeResponsesFrame(
        **Reg.open(Alias),
        R"({"type":"reasoning","id":"rs_1","summary":[],"encrypted_content":"sealed"})");
    Request.Messages.push_back(AssistantMessage{
        {AssistantPart{Reasoning{}, Frame, {}},
         AssistantPart{TextContent{"Hey"}, std::nullopt, {}}}});
    Request.Messages.push_back(
        UserMessage{{TextContent{"Again"}}, std::nullopt});
    auto Res = call(Reg, Request, Alias);
    ASSERT_TRUE(Res) << Res.error().Text;
    EXPECT_EQ(*Res, "Hello");
    const auto Seen = Server.arrived();
    ASSERT_EQ(Seen.size(), 2u);
    EXPECT_NE(Seen[0].Body.find("sealed"), std::string::npos);
    EXPECT_EQ(Seen[1].Body.find("sealed"), std::string::npos);
    Res = call(Reg, hello(), Alias);
    ASSERT_TRUE(Res) << Res.error().Text;
    EXPECT_EQ(*Res, "Hi");
    EXPECT_EQ(paths(Server), "RCR");
    EXPECT_EQ(Log.text(), onceLine("400", "m-[key]"));
  }

  // 13. A refused grammar tool or effort goes to chat for that call only.
  {
    ToolDef Patch;
    Patch.Name = "patch";
    Patch.Input = ToolDef::InputKind::Grammar;
    Patch.Rules = Grammar{Grammar::Syntax::Lark, "start: /.+/"};
    auto Tool = hello(), Effort = hello();
    Tool.Options.Tools = {Patch};
    Effort.Options.Effort = "high";
    for (const auto &[Request, Param, Part] :
         {std::tuple{Tool, "tools[0].format.definition", R"("definition")"},
          std::tuple{Effort, "reasoning.effort", R"("effort")"}}) {
      SCOPED_TRACE(Param);
      TestServer Server;
      ServerScript Script;
      Script.Connections = 8;
      Script.Answer = [Name = Param, Marker = Part](const SeenRequest &Seen) {
        if (!isResponses(Seen)) {
          return ChatReply;
        }
        return Seen.Body.find(Marker) == std::string::npos
                   ? ResponsesReply
                   : refusal(400, errorBody("", Name));
      };
      Server.expect(std::move(Script));
      const auto Reg = registry(Server);
      const LogLines Log;
      auto Res = call(Reg, Request);
      ASSERT_TRUE(Res) << Res.error().Text;
      EXPECT_EQ(*Res, "Hello");
      Res = call(Reg);
      ASSERT_TRUE(Res) << Res.error().Text;
      EXPECT_EQ(*Res, "Hi");
      EXPECT_EQ(paths(Server), "RCR");
      EXPECT_EQ(Log.text(), onceLine("400"));
    }
  }
}

TEST(AgentChatTest, Freeform) {
  // Test FreeformUnwrapper.
  // 1. {"input":"a\"b\n"} fed whole gives a"b and a real newline.
  // 2. The same text fed one byte at a time gives the same result.
  // 3. { "input" : "\u00e9"} gives é, also split inside the escape.
  // 4. {"other":1} gives nothing.
  // 5. The end of a cut stream gives U+FFFD for a partial character or a
  //    lone high surrogate.
  constexpr std::string_view Escaped = R"({"input":"a\"b\n"})";
  constexpr std::string_view Unicode = R"({ "input" : "\u00e9"})";

  // Fed whole.
  EXPECT_EQ(feedAll(Escaped, Escaped.size()), "a\"b\n");
  EXPECT_EQ(FreeformUnwrapper().feed(R"({"input":"c\\d\/"})"), "c\\d/");

  // Fed one byte at a time.
  EXPECT_EQ(feedAll(Escaped, 1), "a\"b\n");

  // A \u escape, whole and split.
  EXPECT_EQ(feedAll(Unicode, Unicode.size()), "\xc3\xa9");
  EXPECT_EQ(feedAll(Unicode, 1), "\xc3\xa9");
  EXPECT_EQ(feedAll(Unicode, 3), "\xc3\xa9");
  EXPECT_EQ(feedAll(R"({"input":"\ud83d\ude00"})", 1), "\xf0\x9f\x98\x80");

  // A raw UTF-8 character split between pieces comes out whole.
  {
    FreeformUnwrapper Unwrap;
    EXPECT_EQ(Unwrap.feed("{\"input\":\"\xc3"), "");
    EXPECT_EQ(Unwrap.feed("\xa9\"}"), "\xc3\xa9");
  }

  // Another shape gives nothing, and so does text after the value.
  EXPECT_EQ(feedAll(R"({"other":1})", 1), "");
  EXPECT_EQ(FreeformUnwrapper().feed(R"({"input":"a"} "b")"), "a");

  // The end of a cut stream.
  {
    FreeformUnwrapper Unwrap;
    EXPECT_EQ(Unwrap.feed("{\"input\":\"a\xc3"), "a");
    EXPECT_EQ(Unwrap.finish(), "\xef\xbf\xbd");
    EXPECT_EQ(Unwrap.finish(), "");
  }
  {
    FreeformUnwrapper Unwrap;
    EXPECT_EQ(Unwrap.feed(R"({"input":"\ud83d)"), "");
    EXPECT_EQ(Unwrap.finish(), "\xef\xbf\xbd");
  }
  EXPECT_EQ(FreeformUnwrapper().finish(), "");
}

} // namespace
