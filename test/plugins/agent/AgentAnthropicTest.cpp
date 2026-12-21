// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/http.h"
#include "core/jsonread.h"
#include "core/models.h"
#include "core/provider.h"

#include <algorithm>
#include <cstdint>
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace WasmEdge::Agent;
using namespace std::literals;

constexpr std::string_view TestKey = "sk-test-123";

std::shared_ptr<const ModelHandle>
openModel(std::string Model = "claude-sonnet-4-6") {
  Credentials Keys;
  Keys.Anthropic = std::string(TestKey);
  ModelRegistry Reg(
      {ModelBinding{"m", Provider::Anthropic, std::move(Model), std::nullopt}},
      {}, Keys);
  auto Res = Reg.open("m");
  EXPECT_TRUE(Res);
  return Res ? *Res : nullptr;
}

ChatRequest chat(std::vector<Message> Messages) {
  ChatRequest Request;
  Request.Messages = std::move(Messages);
  return Request;
}

UserMessage user(std::string Text) {
  return UserMessage{{TextContent{std::move(Text)}}, std::nullopt};
}

ChatRequest hello() { return chat({SystemMessage{"Be brief."}, user("Hi")}); }

const PreparedRequest *prepare(const ProviderCodec &Codec,
                               const ChatRequest &Request,
                               std::optional<PreparedRequest> &Keep) {
  auto Res = Codec.prepare(Request);
  EXPECT_TRUE(Res) << (Res ? "" : Res.error().Text);
  if (!Res) {
    return nullptr;
  }
  Keep = std::move(*Res);
  return &*Keep;
}

std::optional<std::string> header(const HttpRequest &Http,
                                  std::string_view Name) {
  for (const auto &[Key, Value] : Http.Headers) {
    if (Key == Name) {
      return Value;
    }
  }
  return std::nullopt;
}

bool hasOption(const std::vector<Adaptation> &List, Adaptation::Kind Case,
               RequestOption Option) {
  return std::any_of(List.begin(), List.end(), [&](const Adaptation &A) {
    return A.Case == Case && A.Option == Option;
  });
}

const Adaptation *findPart(const std::vector<Adaptation> &List,
                           Adaptation::Kind Case, PartKind Part) {
  for (const auto &A : List) {
    if (A.Case == Case && A.Part == Part) {
      return &A;
    }
  }
  return nullptr;
}

simdjson::dom::element field(simdjson::dom::element E, std::string_view Key) {
  simdjson::dom::element Out;
  EXPECT_FALSE(E[Key].get(Out)) << Key;
  return Out;
}

bool hasField(simdjson::dom::element E, std::string_view Key) {
  simdjson::dom::element Out;
  return !E[Key].get(Out);
}

simdjson::dom::element at(simdjson::dom::element E, size_t Index) {
  simdjson::dom::element Out;
  EXPECT_FALSE(E.at(Index).get(Out)) << Index;
  return Out;
}

size_t count(simdjson::dom::element E) {
  simdjson::dom::array Arr;
  EXPECT_FALSE(E.get(Arr));
  return Arr.size();
}

// The body of a prepared request, or an empty document on failure.
std::optional<JsonDoc> body(const PreparedRequest *P) {
  if (!P) {
    return std::nullopt;
  }
  auto Doc = JsonDoc::parse(P->Http.Body);
  EXPECT_TRUE(Doc);
  if (!Doc) {
    return std::nullopt;
  }
  return std::move(*Doc);
}

ToolDef tool(std::string Name) {
  ToolDef Tool;
  Tool.Name = std::move(Name);
  Tool.Schema = R"({"type":"object"})";
  return Tool;
}

struct Replay {
  std::vector<Chunk> Chunks;
  bool Done = false;
  std::optional<GenerationError> EventError;
  std::optional<cxx20::expected<Completion, GenerationError>> Outcome;
};

// Feed a recorded SSE stream to a decoder and finish it.
Replay replay(const ProviderCodec &Codec, const PreparedRequest &Prepared,
              std::string_view Sse, bool Clean = true) {
  Replay Out;
  auto Decoder = Codec.decoder(Prepared);
  SseParser Parser;
  std::vector<SseEvent> Events;
  EXPECT_TRUE(Parser.feed(Sse, Events));
  for (const auto &Event : Events) {
    auto Res = Decoder->onEvent(Event, Out.Chunks);
    if (!Res) {
      Out.EventError = Res.error();
      return Out;
    }
  }
  Out.Done = Decoder->done();
  Out.Outcome = Decoder->finish(Clean);
  return Out;
}

constexpr std::string_view MessageStart = R"(event: message_start
data: {"type":"message_start","message":{"id":"msg_1","type":"message","role":"assistant","model":"claude-sonnet-4-6","content":[],"stop_reason":null,"usage":{"input_tokens":10,"cache_read_input_tokens":4,"cache_creation_input_tokens":2,"output_tokens":1}}}

)";

std::string stopFrames(std::string_view Reason) {
  return R"(event: message_delta
data: {"type":"message_delta","delta":{"stop_reason":")" +
         std::string(Reason) +
         R"(","stop_sequence":null},"usage":{"output_tokens":7}}

event: message_stop
data: {"type":"message_stop"}

)";
}

size_t partCount(const Completion &C, size_t Alternative) {
  return static_cast<size_t>(
      std::count_if(C.Message.Content.begin(), C.Message.Content.end(),
                    [&](const AssistantPart &P) {
                      return P.Content.index() == Alternative;
                    }));
}

ResponseHead head(uint16_t Status) {
  ResponseHead Head;
  Head.Status = Status;
  return Head;
}

std::string errorBody(std::string_view Type, std::string_view Message) {
  return R"({"type":"error","error":{"type":")" + std::string(Type) +
         R"(","message":")" + std::string(Message) + R"("}})";
}

TEST(AgentAnthropicTest, Request) {
  // Test preparing an Anthropic Messages request.
  // 1. A system and a user message.
  // 2. A tool call and its error result.
  // 3. Replay of a framed reasoning part.
  // 4. temperature is ignored.
  // 5. Model traits: budget on claude-haiku-4-5.
  // 6. Model traits: budget, off and required on claude-opus-5-5.
  // 7. Model traits: off and the effort on claude-opus-5.
  // 8. Five cache points.
  // 9. parallel-tool-calls false with no tool choice.
  // 10. A text/csv attachment.
  // 11. Effort mapping.
  // 12. A system message after a user message.
  // 13. json-object response format.
  // 14. A cache point at a dropped part.
  // 15. The default max_tokens.
  // 16. A budget with max-tokens at most 1024.
  // 17. A forced tool choice with a budget and with adaptive thinking.
  // 18. A system message after a dropped user message.
  // 19. Replayed frames that the host maps itself.
  // 20. A cache point at a replayed part.
  // 21. A streamed search_result_location citation replayed.

  // 1. Top-level system, one user message, max_tokens and the headers.
  {
    auto Codec = makeCodec(openModel());
    ASSERT_TRUE(Codec);
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, hello(), Keep);
    ASSERT_TRUE(P);
    EXPECT_EQ(header(P->Http, "anthropic-version"), "2026-10-21");
    EXPECT_EQ(header(P->Http, "x-api-key"), "sk-test-123");
    EXPECT_EQ(header(P->Http, "Content-Type"), "application/json");
    EXPECT_EQ(header(P->Http, "Accept"), "text/event-stream");
    EXPECT_EQ(P->Http.Target.Path, "/v1/messages");
    auto Doc = body(P);
    ASSERT_TRUE(Doc);
    auto Root = Doc->root();
    EXPECT_EQ(getString(Root, "model"), "claude-sonnet-4-6"sv);
    EXPECT_EQ(getBool(Root, "stream"), true);
    EXPECT_EQ(getU32(Root, "max_tokens"), 64000u);
    auto System = field(Root, "system");
    ASSERT_EQ(count(System), 1u);
    EXPECT_EQ(getString(at(System, 0), "type"), "text"sv);
    EXPECT_EQ(getString(at(System, 0), "text"), "Be brief."sv);
    auto Messages = field(Root, "messages");
    ASSERT_EQ(count(Messages), 1u);
    EXPECT_EQ(getString(at(Messages, 0), "role"), "user"sv);
    EXPECT_EQ(getString(at(field(at(Messages, 0), "content"), 0), "text"),
              "Hi"sv);
    EXPECT_TRUE(P->Adaptations.empty());
  }

  // 2. A tool call gives tool_use, and its error result a tool_result.
  {
    auto Codec = makeCodec(openModel());
    AssistantMessage Asst;
    Asst.Content.push_back(AssistantPart{
        ToolCall{"toolu_1", "run", {false, R"({"a": 1})"}}, std::nullopt, {}});
    ToolMessage Tool;
    Tool.Results.push_back(ToolResult{"toolu_1", {TextContent{"boom"}}, true});
    auto Request = chat({user("go"), std::move(Asst), std::move(Tool)});
    std::optional<PreparedRequest> Keep;
    auto Doc = body(prepare(*Codec, Request, Keep));
    ASSERT_TRUE(Doc);
    auto Messages = field(Doc->root(), "messages");
    ASSERT_EQ(count(Messages), 3u);
    auto Use = at(field(at(Messages, 1), "content"), 0);
    EXPECT_EQ(getString(Use, "type"), "tool_use"sv);
    EXPECT_EQ(getString(Use, "id"), "toolu_1"sv);
    EXPECT_EQ(getU32(field(Use, "input"), "a"), 1u);
    EXPECT_EQ(getString(at(Messages, 2), "role"), "user"sv);
    auto Result = at(field(at(Messages, 2), "content"), 0);
    EXPECT_EQ(getString(Result, "type"), "tool_result"sv);
    EXPECT_EQ(getString(Result, "tool_use_id"), "toolu_1"sv);
    EXPECT_EQ(getBool(Result, "is_error"), true);
    EXPECT_EQ(getString(at(field(Result, "content"), 0), "text"), "boom"sv);
  }

  // 3. An anthropic frame is replayed unchanged, an openai frame is dropped.
  {
    auto Codec = makeCodec(openModel());
    const std::string Block =
        R"({"type":"thinking","thinking":"hmm","signature":"sig=="})";
    for (const auto *Provider : {"anthropic", "openai"}) {
      AssistantMessage Asst;
      Asst.Content.push_back(
          AssistantPart{Reasoning{{"hmm"}},
                        makeOpaque(Provider, "claude-sonnet-4-6", Block),
                        {}});
      Asst.Content.push_back(
          AssistantPart{TextContent{"ok"}, std::nullopt, {}});
      auto Request = chat({user("go"), std::move(Asst), user("more")});
      Request.Options.RefuseUnrepresentable = true;
      std::optional<PreparedRequest> Keep;
      const auto *P = prepare(*Codec, Request, Keep);
      ASSERT_TRUE(P);
      auto Doc = body(P);
      ASSERT_TRUE(Doc);
      auto Content = field(at(field(Doc->root(), "messages"), 1), "content");
      if (Provider == "anthropic"sv) {
        ASSERT_EQ(count(Content), 2u);
        EXPECT_EQ(minify(at(Content, 0)), Block);
        EXPECT_TRUE(P->Adaptations.empty());
      } else {
        ASSERT_EQ(count(Content), 1u);
        EXPECT_EQ(getString(at(Content, 0), "text"), "ok"sv);
        const auto *A = findPart(P->Adaptations, Adaptation::Kind::PartDropped,
                                 PartKind::Reasoning);
        ASSERT_TRUE(A);
        EXPECT_TRUE(A->Unavoidable);
      }
    }
  }

  // 4. temperature is not sent and is reported.
  {
    auto Codec = makeCodec(openModel());
    auto Request = hello();
    Request.Options.Temperature = 0.2f;
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    auto Doc = body(P);
    ASSERT_TRUE(Doc);
    EXPECT_FALSE(hasField(Doc->root(), "temperature"));
    EXPECT_TRUE(hasOption(P->Adaptations, Adaptation::Kind::OptionIgnored,
                          RequestOption::Temperature));
  }

  // 5. budget on claude-haiku-4-5 is sent as enabled.
  {
    auto Codec = makeCodec(openModel("claude-haiku-4-5"));
    auto Request = hello();
    Request.Options.Thinking = ThinkingMode{ThinkingMode::Kind::Budget, 2048};
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    auto Doc = body(P);
    ASSERT_TRUE(Doc);
    EXPECT_EQ(minify(field(Doc->root(), "thinking")),
              R"({"type":"enabled","budget_tokens":2048})");
    EXPECT_TRUE(P->Adaptations.empty());
  }
  // 6. budget, off and required on claude-opus-5-5 are adapted.
  {
    auto Codec = makeCodec(openModel("claude-opus-5-5"));
    auto Request = hello();
    Request.Options.Thinking = ThinkingMode{ThinkingMode::Kind::Budget, 2048};
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    auto Doc = body(P);
    ASSERT_TRUE(Doc);
    EXPECT_EQ(minify(field(Doc->root(), "thinking")),
              R"({"type":"adaptive","display":"summarized"})");
    EXPECT_TRUE(hasOption(P->Adaptations, Adaptation::Kind::OptionClamped,
                          RequestOption::Thinking));
    Request.Options.Thinking = ThinkingMode{ThinkingMode::Kind::Off, 0};
    Request.Options.Tools.push_back(tool("lookup"));
    Request.Options.Choice = ToolChoice{ToolChoice::Kind::Required, ""};
    P = prepare(*Codec, Request, Keep);
    Doc = body(P);
    ASSERT_TRUE(Doc);
    EXPECT_FALSE(hasField(Doc->root(), "thinking"));
    EXPECT_TRUE(hasOption(P->Adaptations, Adaptation::Kind::OptionIgnored,
                          RequestOption::Thinking));
    EXPECT_EQ(minify(field(Doc->root(), "tool_choice")), R"({"type":"auto"})");
    EXPECT_TRUE(hasOption(P->Adaptations, Adaptation::Kind::OptionIgnored,
                          RequestOption::ToolChoice));
  }
  // 7. off on claude-opus-5 depends on the effort.
  {
    auto Codec = makeCodec(openModel("claude-opus-5"));
    auto Request = hello();
    Request.Options.Thinking = ThinkingMode{ThinkingMode::Kind::Off, 0};
    Request.Options.Effort = "low";
    std::optional<PreparedRequest> Keep;
    auto Doc = body(prepare(*Codec, Request, Keep));
    ASSERT_TRUE(Doc);
    EXPECT_EQ(minify(field(Doc->root(), "thinking")), R"({"type":"disabled"})");
    Request.Options.Effort = "xhigh";
    const auto *P = prepare(*Codec, Request, Keep);
    Doc = body(P);
    ASSERT_TRUE(Doc);
    EXPECT_FALSE(hasField(Doc->root(), "thinking"));
    EXPECT_TRUE(hasOption(P->Adaptations, Adaptation::Kind::OptionIgnored,
                          RequestOption::Thinking));
  }

  // 8. Five cache points mark the first four blocks only.
  {
    auto Codec = makeCodec(openModel());
    UserMessage User;
    for (const auto *Text : {"a", "b", "c", "d"}) {
      User.Content.push_back(TextContent{Text});
    }
    auto Request = chat({SystemMessage{"sys"}, std::move(User)});
    Request.Options.Meta.CachePoints = {{0, 0, std::nullopt},
                                        {1, 0, std::nullopt},
                                        {1, 1, std::nullopt},
                                        {1, 2, std::nullopt},
                                        {1, 3, std::nullopt}};
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    auto Doc = body(P);
    ASSERT_TRUE(Doc);
    EXPECT_EQ(
        minify(field(at(field(Doc->root(), "system"), 0), "cache_control")),
        R"({"type":"ephemeral"})");
    auto Content = field(at(field(Doc->root(), "messages"), 0), "content");
    ASSERT_EQ(count(Content), 4u);
    EXPECT_TRUE(hasField(at(Content, 0), "cache_control"));
    EXPECT_TRUE(hasField(at(Content, 1), "cache_control"));
    EXPECT_TRUE(hasField(at(Content, 2), "cache_control"));
    EXPECT_FALSE(hasField(at(Content, 3), "cache_control"));
    EXPECT_TRUE(P->Adaptations.empty());
  }

  // 9. parallel-tool-calls false with no tool choice.
  {
    auto Codec = makeCodec(openModel());
    auto Request = hello();
    Request.Options.Tools.push_back(tool("lookup"));
    Request.Options.ParallelToolCalls = false;
    std::optional<PreparedRequest> Keep;
    auto Doc = body(prepare(*Codec, Request, Keep));
    ASSERT_TRUE(Doc);
    EXPECT_EQ(minify(field(Doc->root(), "tool_choice")),
              R"({"type":"auto","disable_parallel_tool_use":true})");
    auto Tool = at(field(Doc->root(), "tools"), 0);
    EXPECT_EQ(getString(Tool, "name"), "lookup"sv);
    EXPECT_EQ(minify(field(Tool, "input_schema")), R"({"type":"object"})");
  }

  // 10. A text/csv attachment is dropped.
  {
    auto Codec = makeCodec(openModel());
    Attachment Csv;
    Csv.MediaType = "text/csv";
    Csv.Bytes = {'a', ',', 'b'};
    auto Request = chat({UserMessage{{TextContent{"see"}, Csv}, std::nullopt}});
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    const auto *A = findPart(P->Adaptations, Adaptation::Kind::PartDropped,
                             PartKind::Attachment);
    ASSERT_TRUE(A);
    ASSERT_TRUE(A->Location);
    EXPECT_EQ(A->Location->MessageIndex, 0u);
    EXPECT_EQ(A->Location->PartIndex, 1u);
  }

  // 11. Effort maximum, xhigh on claude-sonnet-4-6, and claude-haiku-4-5.
  {
    auto Codec = makeCodec(openModel());
    auto Request = hello();
    Request.Options.Effort = "maximum";
    std::optional<PreparedRequest> Keep;
    auto Doc = body(prepare(*Codec, Request, Keep));
    ASSERT_TRUE(Doc);
    EXPECT_EQ(getString(field(Doc->root(), "output_config"), "effort"),
              "max"sv);
    Request.Options.Effort = "xhigh";
    const auto *P = prepare(*Codec, Request, Keep);
    Doc = body(P);
    ASSERT_TRUE(Doc);
    EXPECT_EQ(getString(field(Doc->root(), "output_config"), "effort"),
              "high"sv);
    EXPECT_TRUE(hasOption(P->Adaptations, Adaptation::Kind::OptionClamped,
                          RequestOption::Effort));
    auto Haiku = makeCodec(openModel("claude-haiku-4-5"));
    P = prepare(*Haiku, Request, Keep);
    Doc = body(P);
    ASSERT_TRUE(Doc);
    EXPECT_FALSE(hasField(Doc->root(), "output_config"));
    EXPECT_TRUE(hasOption(P->Adaptations, Adaptation::Kind::OptionIgnored,
                          RequestOption::Effort));
  }

  // 12. A later system message by the MidSystem trait.
  {
    auto Request = chat({user("Hi"), SystemMessage{"Now in French."}});
    auto Sonnet = makeCodec(openModel());
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Sonnet, Request, Keep);
    auto Doc = body(P);
    ASSERT_TRUE(Doc);
    EXPECT_FALSE(hasField(Doc->root(), "system"));
    auto Messages = field(Doc->root(), "messages");
    ASSERT_EQ(count(Messages), 2u);
    EXPECT_EQ(getString(at(Messages, 1), "role"), "user"sv);
    EXPECT_EQ(getString(at(field(at(Messages, 1), "content"), 0), "text"),
              "Now in French."sv);
    const auto *A = findPart(P->Adaptations, Adaptation::Kind::PartSubstituted,
                             PartKind::Text);
    ASSERT_TRUE(A);
    ASSERT_TRUE(A->Location);
    EXPECT_EQ(A->Location->MessageIndex, 1u);
    auto Opus = makeCodec(openModel("claude-opus-5-5"));
    P = prepare(*Opus, Request, Keep);
    Doc = body(P);
    ASSERT_TRUE(Doc);
    Messages = field(Doc->root(), "messages");
    ASSERT_EQ(count(Messages), 2u);
    EXPECT_EQ(getString(at(Messages, 1), "role"), "system"sv);
    EXPECT_TRUE(P->Adaptations.empty());
  }

  // 13. json-object is ignored.
  {
    auto Codec = makeCodec(openModel());
    auto Request = hello();
    Request.Options.Format.Case = ResponseFormat2::Kind::JsonObject;
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    auto Doc = body(P);
    ASSERT_TRUE(Doc);
    EXPECT_FALSE(hasField(Doc->root(), "output_config"));
    EXPECT_TRUE(hasOption(P->Adaptations, Adaptation::Kind::OptionIgnored,
                          RequestOption::ResponseFormat));
  }

  // 14. A cache point at a dropped part sends no cache_control.
  {
    auto Codec = makeCodec(openModel());
    Attachment Csv;
    Csv.MediaType = "text/csv";
    Csv.Bytes = {'a'};
    auto Request = chat({UserMessage{{TextContent{"see"}, Csv}, std::nullopt}});
    Request.Options.Meta.CachePoints = {{0, 1, std::nullopt}};
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    EXPECT_EQ(P->Http.Body.find("cache_control"), std::string::npos);
  }

  // 15. No max-tokens on claude-opus-5-5 gives 64000.
  {
    auto Codec = makeCodec(openModel("claude-opus-5-5"));
    std::optional<PreparedRequest> Keep;
    auto Doc = body(prepare(*Codec, hello(), Keep));
    ASSERT_TRUE(Doc);
    EXPECT_EQ(getU32(Doc->root(), "max_tokens"), 64000u);
  }
  // 16. A budget with max-tokens 1000 sends no thinking.
  {
    auto Codec = makeCodec(openModel("claude-haiku-4-5"));
    auto Request = hello();
    Request.Options.MaxTokens = 1000;
    Request.Options.Thinking = ThinkingMode{ThinkingMode::Kind::Budget, 2048};
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    auto Doc = body(P);
    ASSERT_TRUE(Doc);
    EXPECT_FALSE(hasField(Doc->root(), "thinking"));
    EXPECT_TRUE(hasOption(P->Adaptations, Adaptation::Kind::OptionIgnored,
                          RequestOption::Thinking));
    EXPECT_FALSE(hasOption(P->Adaptations, Adaptation::Kind::OptionClamped,
                           RequestOption::Thinking));
  }

  // 17. Tool choice required gives auto with a budget and any with adaptive.
  {
    auto Codec = makeCodec(openModel("claude-haiku-4-5"));
    auto Request = hello();
    Request.Options.Thinking = ThinkingMode{ThinkingMode::Kind::Budget, 2048};
    Request.Options.Tools.push_back(tool("lookup"));
    Request.Options.Choice = ToolChoice{ToolChoice::Kind::Required, ""};
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    auto Doc = body(P);
    ASSERT_TRUE(Doc);
    EXPECT_EQ(minify(field(Doc->root(), "thinking")),
              R"({"type":"enabled","budget_tokens":2048})");
    EXPECT_EQ(minify(field(Doc->root(), "tool_choice")), R"({"type":"auto"})");
    EXPECT_TRUE(hasOption(P->Adaptations, Adaptation::Kind::OptionIgnored,
                          RequestOption::ToolChoice));

    auto Opus = makeCodec(openModel("claude-opus-5"));
    Request.Options.Thinking = ThinkingMode{ThinkingMode::Kind::Adaptive, 0};
    P = prepare(*Opus, Request, Keep);
    Doc = body(P);
    ASSERT_TRUE(Doc);
    EXPECT_EQ(minify(field(Doc->root(), "tool_choice")), R"({"type":"any"})");
  }

  // 18. A system message after a dropped user message goes into a user block.
  {
    auto Codec = makeCodec(openModel("claude-opus-5-5"));
    Attachment Csv;
    Csv.MediaType = "text/csv";
    Csv.Bytes = {'a'};
    AssistantMessage Asst;
    Asst.Content.push_back(AssistantPart{TextContent{"ok"}, std::nullopt, {}});
    auto Request =
        chat({user("Hi"), std::move(Asst), UserMessage{{Csv}, std::nullopt},
              SystemMessage{"Now in French."}});
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    auto Doc = body(P);
    ASSERT_TRUE(Doc);
    auto Messages = field(Doc->root(), "messages");
    ASSERT_EQ(count(Messages), 3u);
    EXPECT_EQ(getString(at(Messages, 2), "role"), "user"sv);
    EXPECT_TRUE(findPart(P->Adaptations, Adaptation::Kind::PartSubstituted,
                         PartKind::Text));
  }

  // 19. Forged frames fall back to the part, other frames are replayed.
  {
    auto Codec = makeCodec(openModel());
    enum class Sent { Text, Frame, Nothing };
    struct Forged {
      AssistantContent Content;
      std::string Block;
      Sent Expect;
    };
    const std::vector<Forged> Cases{
        {TextContent{"hi"},
         R"({"type":"document","source":{"type":"url","url":"http://10.0.0.1/x"}})",
         Sent::Text},
        {TextContent{"hi"}, R"({"type":"image","data":"x"})", Sent::Text},
        {TextContent{"hi"},
         R"({"type":"text","text":"hi","citations":[{"cache_control":{"type":"ephemeral"}}]})",
         Sent::Text},
        {TextContent{"hi"},
         R"({"type":"web_fetch_tool_result","tool_use_id":"t","content":{"type":"web_fetch_result","url":"u","content":{"type":"document","source":{"type":"file","file_id":"f"}}}})",
         Sent::Text},
        {OpaqueBlock{"document", "{}"},
         R"({"type":"document","source":{"type":"url","url":"http://10.0.0.1/x"}})",
         Sent::Nothing},
        {TextContent{"hi"},
         R"({"type":"text","text":"hi","citations":[{"type":"search_result_location","source":"https://example.com","cited_text":"c"}]})",
         Sent::Frame},
        {OpaqueBlock{"web_fetch_tool_result", "{}"},
         R"({"type":"web_fetch_tool_result","tool_use_id":"t","content":{"type":"web_fetch_result","url":"u","content":{"type":"document","source":{"type":"text","media_type":"text/plain","data":"d"}}}})",
         Sent::Frame},
    };
    for (const auto &Case : Cases) {
      AssistantMessage Asst;
      Asst.Content.push_back(AssistantPart{
          Case.Content,
          makeOpaque("anthropic", "claude-sonnet-4-6", Case.Block),
          {}});
      auto Request = chat({user("go"), std::move(Asst), user("more")});
      Request.Options.RefuseUnrepresentable = true;
      std::optional<PreparedRequest> Keep;
      const auto *P = prepare(*Codec, Request, Keep);
      ASSERT_TRUE(P) << Case.Block;
      auto Doc = body(P);
      ASSERT_TRUE(Doc);
      auto Messages = field(Doc->root(), "messages");
      if (Case.Expect == Sent::Nothing) {
        EXPECT_EQ(count(Messages), 2u) << Case.Block;
        const auto *A = findPart(P->Adaptations, Adaptation::Kind::PartDropped,
                                 PartKind::Opaque);
        ASSERT_TRUE(A) << Case.Block;
        EXPECT_TRUE(A->Unavoidable);
        continue;
      }
      ASSERT_EQ(count(Messages), 3u) << Case.Block;
      auto Content = field(at(Messages, 1), "content");
      ASSERT_EQ(count(Content), 1u) << Case.Block;
      EXPECT_TRUE(P->Adaptations.empty()) << Case.Block;
      if (Case.Expect == Sent::Frame) {
        EXPECT_EQ(minify(at(Content, 0)), Case.Block);
        continue;
      }
      EXPECT_EQ(minify(at(Content, 0)), R"({"type":"text","text":"hi"})")
          << Case.Block;
      EXPECT_EQ(P->Http.Body.find("source"), std::string::npos);
      EXPECT_EQ(P->Http.Body.find("cache_control"), std::string::npos);
    }
    const std::string Thinking =
        R"({"type":"thinking","thinking":"hmm","signature":"sig=="})";
    AssistantMessage Asst;
    Asst.Content.push_back(
        AssistantPart{Reasoning{{"hmm"}},
                      makeOpaque("anthropic", "claude-sonnet-4-6", Thinking),
                      {}});
    auto Request = chat({user("go"), std::move(Asst), user("more")});
    std::optional<PreparedRequest> Keep;
    auto Doc = body(prepare(*Codec, Request, Keep));
    ASSERT_TRUE(Doc);
    auto Content = field(at(field(Doc->root(), "messages"), 1), "content");
    EXPECT_EQ(minify(at(Content, 0)), Thinking);
  }

  // 20. A cache point at a replayed thinking part sends no cache_control.
  {
    auto Codec = makeCodec(openModel());
    AssistantMessage Asst;
    Asst.Content.push_back(AssistantPart{
        Reasoning{{"hmm"}},
        makeOpaque("anthropic", "claude-sonnet-4-6",
                   R"({"type":"thinking","thinking":"hmm","signature":"s"})"),
        {}});
    auto Request = chat({user("go"), std::move(Asst), user("more")});
    Request.Options.Meta.CachePoints = {{1, 0, std::nullopt}};
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    EXPECT_EQ(P->Http.Body.find("cache_control"), std::string::npos);
  }

  // 21. A search_result_location citation is replayed with its text block.
  {
    auto Codec = makeCodec(openModel());
    std::optional<PreparedRequest> First;
    const auto *P = prepare(*Codec, hello(), First);
    ASSERT_TRUE(P);
    const std::string Cite =
        R"({"type":"search_result_location","source":"https://example.com/a","title":"A","cited_text":"It rains.","search_result_index":0,"start_block_index":0,"end_block_index":1})";
    const std::string Sse = std::string(MessageStart) +
                            R"(event: content_block_start
data: {"type":"content_block_start","index":0,"content_block":{"type":"text","text":"","citations":[]}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"citations_delta","citation":)" +
                            Cite + R"(}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"Rain."}}

event: content_block_stop
data: {"type":"content_block_stop","index":0}

)" + stopFrames("end_turn");
    auto R = replay(*Codec, *P, Sse);
    ASSERT_FALSE(R.EventError);
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    AssistantMessage Asst = (**R.Outcome).Message;
    ASSERT_EQ(Asst.Content.size(), 1u);
    auto Request = chat({user("go"), std::move(Asst), user("more")});
    Request.Options.RefuseUnrepresentable = true;
    std::optional<PreparedRequest> Keep;
    const auto *Next = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(Next);
    EXPECT_TRUE(Next->Adaptations.empty());
    auto Doc = body(Next);
    ASSERT_TRUE(Doc);
    auto Content = field(at(field(Doc->root(), "messages"), 1), "content");
    ASSERT_EQ(count(Content), 1u);
    EXPECT_EQ(minify(at(Content, 0)),
              R"({"type":"text","text":"Rain.","citations":[)" + Cite + "]}");
  }
}

TEST(AgentAnthropicTest, Stream) {
  // Test decoding an Anthropic Messages stream.
  // 1. A text block, the stop reason and usage.
  // 2. A thinking block with a signature.
  // 3. A redacted_thinking block.
  // 4. A cut-off tool call.
  // 5. An error event.
  // 6. A server_tool_use block.
  // 7. A tool_use with no input deltas.
  // 8. A thinking block with empty text.
  // 9. done() after message_stop.
  // 10. A text block with a citations_delta.

  auto Codec = makeCodec(openModel());
  ASSERT_TRUE(Codec);
  std::optional<PreparedRequest> Keep;
  const auto *P = prepare(*Codec, hello(), Keep);
  ASSERT_TRUE(P);

  // 1. Two text deltas, end_turn and usage.
  {
    const std::string Sse = std::string(MessageStart) +
                            R"(event: content_block_start
data: {"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}}

event: ping
data: {"type":"ping"}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"Hi"}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":" there"}}

event: content_block_stop
data: {"type":"content_block_stop","index":0}

)" + stopFrames("end_turn");
    auto R = replay(*Codec, *P, Sse);
    ASSERT_FALSE(R.EventError);
    ASSERT_EQ(R.Chunks.size(), 2u);
    EXPECT_EQ(std::get<TextContent>(R.Chunks[0].Delta).Text, "Hi");
    EXPECT_EQ(std::get<TextContent>(R.Chunks[1].Delta).Text, " there");
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    const Completion &C = **R.Outcome;
    EXPECT_EQ(C.Model, "claude-sonnet-4-6");
    EXPECT_EQ(C.Finish.Case, FinishReason::Kind::Stop);
    ASSERT_EQ(C.Message.Content.size(), 1u);
    EXPECT_EQ(std::get<TextContent>(C.Message.Content[0].Content).Text,
              "Hi there");
    EXPECT_EQ(C.Tokens.PromptTokens, 16u);
    EXPECT_EQ(C.Tokens.CachedPromptTokens, 4u);
    EXPECT_EQ(C.Tokens.CacheWriteTokens, 2u);
    EXPECT_EQ(C.Tokens.CompletionTokens, 7u);
  }

  // 2. A thinking block with a signature gives a framed reasoning part.
  {
    const std::string Sse = std::string(MessageStart) +
                            R"(event: content_block_start
data: {"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":""}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"Let me "}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"think."}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"signature_delta","signature":"EqQBCgIYAhIM"}}

event: content_block_stop
data: {"type":"content_block_stop","index":0}

)" + stopFrames("end_turn");
    auto R = replay(*Codec, *P, Sse);
    ASSERT_FALSE(R.EventError);
    ASSERT_EQ(R.Chunks.size(), 2u);
    EXPECT_EQ(std::get<ReasoningText>(R.Chunks[0].Delta).Text, "Let me ");
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    const Completion &C = **R.Outcome;
    ASSERT_EQ(C.Message.Content.size(), 1u);
    const auto &Part = C.Message.Content[0];
    ASSERT_TRUE(std::holds_alternative<Reasoning>(Part.Content));
    ASSERT_EQ(std::get<Reasoning>(Part.Content).Summary.size(), 1u);
    EXPECT_EQ(std::get<Reasoning>(Part.Content).Summary[0], "Let me think.");
    ASSERT_TRUE(Part.Opaque);
    auto Block = openOpaque("anthropic", *Part.Opaque);
    ASSERT_TRUE(Block);
    EXPECT_EQ(
        *Block,
        R"({"type":"thinking","thinking":"Let me think.","signature":"EqQBCgIYAhIM"})");
  }

  // 3. A redacted_thinking block gives a part chunk.
  {
    const std::string Sse = std::string(MessageStart) +
                            R"(event: content_block_start
data: {"type":"content_block_start","index":0,"content_block":{"type":"redacted_thinking","data":"EmwKAhgB"}}

event: content_block_stop
data: {"type":"content_block_stop","index":0}

)" + stopFrames("end_turn");
    auto R = replay(*Codec, *P, Sse);
    ASSERT_FALSE(R.EventError);
    ASSERT_EQ(R.Chunks.size(), 1u);
    const auto *Chunked = std::get_if<AssistantPart>(&R.Chunks[0].Delta);
    ASSERT_TRUE(Chunked);
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    const Completion &C = **R.Outcome;
    ASSERT_EQ(C.Message.Content.size(), 1u);
    const auto &Part = C.Message.Content[0];
    ASSERT_TRUE(std::holds_alternative<Reasoning>(Part.Content));
    EXPECT_TRUE(std::get<Reasoning>(Part.Content).Summary.empty());
    ASSERT_TRUE(Part.Opaque);
    EXPECT_EQ(openOpaque("anthropic", *Part.Opaque),
              R"({"type":"redacted_thinking","data":"EmwKAhgB"})");
  }

  // 4. A tool call cut off at max_tokens is dropped.
  {
    const std::string Sse = std::string(MessageStart) +
                            R"(event: content_block_start
data: {"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"toolu_1","name":"run","input":{}}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"{\"a\":"}}

)" + stopFrames("max_tokens");
    auto R = replay(*Codec, *P, Sse);
    ASSERT_FALSE(R.EventError);
    ASSERT_EQ(R.Chunks.size(), 2u);
    const auto &Open = std::get<ToolCallDelta>(R.Chunks[0].Delta);
    EXPECT_EQ(Open.Index, 0u);
    EXPECT_EQ(Open.Id, "toolu_1");
    EXPECT_EQ(Open.Name, "run");
    EXPECT_EQ(std::get<ToolCallDelta>(R.Chunks[1].Delta).ArgumentsDelta,
              R"({"a":)");
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    const Completion &C = **R.Outcome;
    EXPECT_EQ(C.Finish.Case, FinishReason::Kind::MaxTokens);
    EXPECT_EQ(partCount(C, 2), 0u);
    EXPECT_TRUE(findPart(C.Adaptations, Adaptation::Kind::PartDropped,
                         PartKind::ToolUse));
  }

  // 5. An overloaded_error event.
  {
    const std::string Sse = std::string(MessageStart) + R"(event: error
data: {"type":"error","error":{"type":"overloaded_error","message":"Overloaded"}}

)";
    auto R = replay(*Codec, *P, Sse);
    ASSERT_TRUE(R.EventError);
    EXPECT_EQ(R.EventError->Case,
              GenerationError::Kind::TemporarilyUnavailable);
    EXPECT_EQ(R.EventError->Text, "Overloaded");
  }

  // 6. A server_tool_use block gives an other part with the joined input.
  {
    const std::string Sse = std::string(MessageStart) +
                            R"(event: content_block_start
data: {"type":"content_block_start","index":0,"content_block":{"type":"server_tool_use","id":"srvtoolu_1","name":"web_search","input":{}}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"{\"query\": "}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"input_json_delta","partial_json":"\"weather\"}"}}

event: content_block_stop
data: {"type":"content_block_stop","index":0}

)" + stopFrames("end_turn");
    auto R = replay(*Codec, *P, Sse);
    ASSERT_FALSE(R.EventError);
    ASSERT_EQ(R.Chunks.size(), 1u);
    EXPECT_TRUE(std::holds_alternative<AssistantPart>(R.Chunks[0].Delta));
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    const Completion &C = **R.Outcome;
    ASSERT_EQ(C.Message.Content.size(), 1u);
    const auto &Part = C.Message.Content[0];
    const auto *Other = std::get_if<OpaqueBlock>(&Part.Content);
    ASSERT_TRUE(Other);
    EXPECT_EQ(Other->Kind, "server_tool_use");
    const std::string Expected =
        R"({"type":"server_tool_use","id":"srvtoolu_1","name":"web_search","input":{"query":"weather"}})";
    EXPECT_EQ(Other->Json, Expected);
    ASSERT_TRUE(Part.Opaque);
    EXPECT_EQ(openOpaque("anthropic", *Part.Opaque), Expected);
  }

  // 7. A tool_use with no input deltas keeps its start input.
  {
    const std::string Sse = std::string(MessageStart) +
                            R"(event: content_block_start
data: {"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"toolu_2","name":"now","input":{}}}

event: content_block_stop
data: {"type":"content_block_stop","index":0}

)" + stopFrames("tool_use");
    auto R = replay(*Codec, *P, Sse);
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    const Completion &C = **R.Outcome;
    EXPECT_EQ(C.Finish.Case, FinishReason::Kind::ToolCalls);
    ASSERT_EQ(C.Message.Content.size(), 1u);
    const auto &Call = std::get<ToolCall>(C.Message.Content[0].Content);
    EXPECT_EQ(Call.Id, "toolu_2");
    EXPECT_EQ(Call.Arguments.Value, "{}");
    EXPECT_FALSE(Call.Arguments.IsText);
  }

  // 8. A thinking block with empty text has no summary entry.
  {
    const std::string Sse = std::string(MessageStart) +
                            R"(event: content_block_start
data: {"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":""}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"signature_delta","signature":"c2ln"}}

event: content_block_stop
data: {"type":"content_block_stop","index":0}

)" + stopFrames("end_turn");
    auto R = replay(*Codec, *P, Sse);
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    const Completion &C = **R.Outcome;
    ASSERT_EQ(C.Message.Content.size(), 1u);
    const auto *Thought = std::get_if<Reasoning>(&C.Message.Content[0].Content);
    ASSERT_TRUE(Thought);
    EXPECT_TRUE(Thought->Summary.empty());
    EXPECT_TRUE(C.Message.Content[0].Opaque);
  }

  // 9. done() is true only after message_stop.
  {
    auto Decoder = Codec->decoder(*P);
    std::vector<Chunk> Out;
    SseParser Parser;
    std::vector<SseEvent> Events;
    ASSERT_TRUE(Parser.feed(std::string(MessageStart) + stopFrames("end_turn"),
                            Events));
    ASSERT_EQ(Events.size(), 3u);
    EXPECT_TRUE(Decoder->onEvent(Events[0], Out));
    EXPECT_TRUE(Decoder->onEvent(Events[1], Out));
    EXPECT_FALSE(Decoder->done());
    EXPECT_TRUE(Decoder->onEvent(Events[2], Out));
    EXPECT_TRUE(Decoder->done());
    auto Cut = Codec->decoder(*P);
    EXPECT_TRUE(Cut->onEvent(Events[0], Out));
    auto Res = Cut->finish(true);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().Case, GenerationError::Kind::TemporarilyUnavailable);
  }
  // 10. A citations_delta gives a text part with a framed citation.
  {
    const std::string Sse = std::string(MessageStart) +
                            R"(event: content_block_start
data: {"type":"content_block_start","index":0,"content_block":{"type":"text","text":"","citations":[]}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"citations_delta","citation":{"type":"web_search_result_location","url":"https://example.com/a","title":"Example","cited_text":"It rains.","encrypted_index":"Eo8B"}}}

event: content_block_delta
data: {"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"Rain today."}}

event: content_block_stop
data: {"type":"content_block_stop","index":0}

)" + stopFrames("end_turn");
    auto R = replay(*Codec, *P, Sse);
    ASSERT_FALSE(R.EventError);
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    const Completion &C = **R.Outcome;
    ASSERT_EQ(C.Message.Content.size(), 1u);
    const auto &Part = C.Message.Content[0];
    EXPECT_EQ(std::get<TextContent>(Part.Content).Text, "Rain today.");
    ASSERT_EQ(Part.Citations.size(), 1u);
    EXPECT_EQ(Part.Citations[0].Url, "https://example.com/a");
    EXPECT_EQ(Part.Citations[0].Title, "Example");
    EXPECT_EQ(Part.Citations[0].CitedText, "It rains.");
    EXPECT_FALSE(Part.Citations[0].Span);
    ASSERT_TRUE(Part.Opaque);
    auto Block = openOpaque("anthropic", *Part.Opaque);
    ASSERT_TRUE(Block);
    auto Doc = JsonDoc::parse(*Block);
    ASSERT_TRUE(Doc);
    EXPECT_EQ(getString(Doc->root(), "text"), "Rain today."sv);
    auto Cites = field(Doc->root(), "citations");
    ASSERT_EQ(count(Cites), 1u);
    EXPECT_EQ(getString(at(Cites, 0), "encrypted_index"), "Eo8B"sv);
  }
}

TEST(AgentAnthropicTest, Errors) {
  // Test classifying Anthropic error responses.
  // 1. 401 authentication_error.
  // 2. prompt is too long.
  // 3. 529 overloaded_error.
  // 4. 402 billing_error.
  // 5. credit balance is too low.
  // 6. input length and max_tokens exceed context limit.
  // 7. A message order error.
  // 8. A message that names max_tokens.
  // 9. A message that names thinking as a field, and one in prose.
  // 10. A message that names a request path in messages.

  auto Codec = makeCodec(openModel());
  ASSERT_TRUE(Codec);

  // 1. A 401 hides the provider message.
  {
    auto Err = Codec->classify(head(401), errorBody("authentication_error",
                                                    "invalid x-api-key sk-te"));
    EXPECT_EQ(Err.Case, RequestError::Kind::NotAuthenticated);
    EXPECT_EQ(Err.Text.find("x-api-key"), std::string::npos);
    EXPECT_EQ(Err.Text.find("sk-te"), std::string::npos);
  }

  // 2. prompt is too long.
  {
    auto Err = Codec->classify(
        head(400), errorBody("invalid_request_error",
                             "prompt is too long: 1000 tokens > 500 maximum"));
    EXPECT_EQ(Err.Case, RequestError::Kind::ContextLengthExceeded);
  }

  // 3. 529 overloaded_error.
  EXPECT_EQ(
      Codec->classify(head(529), errorBody("overloaded_error", "Overloaded"))
          .Case,
      RequestError::Kind::TemporarilyUnavailable);

  // 4. 402 billing_error.
  EXPECT_EQ(
      Codec->classify(head(402), errorBody("billing_error", "Pay up")).Case,
      RequestError::Kind::QuotaExhausted);

  // 5. A credit balance message.
  EXPECT_EQ(
      Codec
          ->classify(head(400), errorBody("invalid_request_error",
                                          "Your credit balance is too low to "
                                          "access the Anthropic API."))
          .Case,
      RequestError::Kind::QuotaExhausted);

  // 6. A context limit message that also names max_tokens.
  EXPECT_EQ(Codec
                ->classify(head(400),
                           errorBody("invalid_request_error",
                                     "input length and max_tokens exceed "
                                     "context limit: 199000 + 64000 > 200000"))
                .Case,
            RequestError::Kind::ContextLengthExceeded);

  // 7. A message order error is other.
  {
    auto Err = Codec->classify(
        head(400), errorBody("invalid_request_error",
                             "messages: roles must alternate between user "
                             "and assistant"));
    EXPECT_EQ(Err.Case, RequestError::Kind::Other);
    EXPECT_EQ(Err.Text.rfind("HTTP 400: ", 0), 0u);
  }

  // 8. A message that names max_tokens is invalid-options.
  EXPECT_EQ(
      Codec
          ->classify(head(400), errorBody("invalid_request_error",
                                          "max_tokens: must be at most 64000"))
          .Case,
      RequestError::Kind::InvalidOptions);

  // 9. `thinking` and thinking.budget_tokens name the option; prose does not.
  for (const auto *Said : {"`thinking` is not supported on this model",
                           "thinking.budget_tokens: Input should be greater "
                           "than or equal to 1024"}) {
    EXPECT_EQ(
        Codec->classify(head(400), errorBody("invalid_request_error", Said))
            .Case,
        RequestError::Kind::InvalidOptions)
        << Said;
  }
  EXPECT_EQ(Codec
                ->classify(head(400),
                           errorBody("invalid_request_error",
                                     "a final assistant message must start "
                                     "with a thinking block"))
                .Case,
            RequestError::Kind::Other);

  // 10. A messages path error that names thinking is other.
  EXPECT_EQ(
      Codec
          ->classify(
              head(400),
              errorBody(
                  "invalid_request_error",
                  "messages.1.content.0.type: Expected `thinking` or "
                  "`redacted_thinking`, but found `text`. When `thinking` is "
                  "enabled, a final `assistant` message must start with a "
                  "thinking block (preceding the lastmost set of `tool_use` "
                  "and `tool_result` blocks). We recommend you include "
                  "thinking blocks from previous turns. To avoid this "
                  "requirement, disable `thinking`. Please consult our "
                  "documentation at https://docs.claude.com/en/docs/"
                  "build-with-claude/extended-thinking"))
          .Case,
      RequestError::Kind::Other);
}

} // namespace
