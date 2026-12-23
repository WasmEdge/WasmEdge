// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "codecrig.h"
#include "core/json.h"
#include "core/jsonread.h"
#include "core/openai.h"
#include "core/responses.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace WasmEdge::Agent;
using namespace WasmEdge::Agent::CodecTest;
using namespace std::literals;

constexpr std::string_view Router = "http://127.0.0.1:8000/v1";
constexpr std::string_view ReasoningBlock =
    R"({"type":"reasoning","id":"rs_1","summary":[],"encrypted_content":"abc"})";

struct Prepared {
  std::optional<PreparedRequest> Request;
  std::optional<JsonDoc> Body;
  simdjson::dom::element root() const { return Body->root(); }
  simdjson::dom::element input() const { return field(root(), "input"); }
};

Prepared run(const std::shared_ptr<const ModelHandle> &Model,
             const ChatRequest &Request) {
  Prepared Out;
  auto Codec = makeResponsesCodec(Model);
  if (prepare(*Codec, Request, Out.Request)) {
    auto Doc = JsonDoc::parse(Out.Request->Http.Body);
    EXPECT_TRUE(Doc);
    if (Doc) {
      Out.Body = std::move(*Doc);
    }
  }
  return Out;
}

Attachment bytes(std::string MediaType) {
  Attachment A;
  A.MediaType = std::move(MediaType);
  A.Bytes = {'%', 'P', 'D'};
  return A;
}

Attachment url(std::string MediaType, std::string Ref) {
  Attachment A;
  A.MediaType = std::move(MediaType);
  A.Kind = Attachment::SourceKind::Url;
  A.Ref = std::move(Ref);
  return A;
}

ToolDef jsonTool(std::string Name) {
  ToolDef Tool;
  Tool.Name = std::move(Name);
  Tool.Schema = R"({ "type": "object" })";
  return Tool;
}

ToolDef grammarTool(std::string Name, Grammar::Syntax Syntax) {
  ToolDef Tool;
  Tool.Name = std::move(Name);
  Tool.Description = "Apply a patch";
  Tool.Input = ToolDef::InputKind::Grammar;
  Tool.Rules = Grammar{Syntax, "start: /.+/"};
  return Tool;
}

AssistantPart part(AssistantContent Content,
                   std::optional<std::string> Frame = std::nullopt) {
  return AssistantPart{std::move(Content), std::move(Frame), {}};
}

ChatRequest turn(std::vector<AssistantPart> Parts) {
  return chat({UserMessage{{TextContent{"go"}}, std::nullopt},
               AssistantMessage{std::move(Parts)}});
}

Replay reply(std::string_view Sse, bool Clean = true) {
  auto Codec = makeResponsesCodec(openModel("gpt-6-luna"));
  std::optional<PreparedRequest> Keep;
  const auto *P = prepare(*Codec, hello(), Keep);
  return P ? replay(*Codec, *P, Sse, Clean) : Replay{};
}

// An event about the item at Index.
std::string itemEvent(std::string_view Type, uint32_t Index,
                      std::string_view Item) {
  return frame(R"({"type":"response.output_item.)" + std::string(Type) +
               R"(","output_index":)" + std::to_string(Index) + R"(,"item":)" +
               std::string(Item) + "}");
}

std::string deltaEvent(std::string_view Type, uint32_t Index,
                       std::string_view Delta) {
  JsonWriter W;
  W.beginObject().key("type").string("response." + std::string(Type));
  W.key("output_index").number(uint64_t{Index});
  W.key("delta").string(Delta).endObject();
  return frame(W.take());
}

std::string completed(std::string_view Output = "[]") {
  return frame(
      R"({"type":"response.completed","response":{"status":"completed","output":)" +
      std::string(Output) + "}}");
}

std::string incomplete(std::string_view Reason,
                       std::string_view Output = "[]") {
  return frame(
      R"({"type":"response.incomplete","response":{"incomplete_details":{"reason":")" +
      std::string(Reason) + R"("},"output":)" + std::string(Output) + "}}");
}

std::vector<std::string> textChunks(const Replay &R) {
  std::vector<std::string> Out;
  for (const auto &C : R.Chunks) {
    if (const auto *T = std::get_if<TextContent>(&C.Delta)) {
      Out.push_back(T->Text);
    }
  }
  return Out;
}

std::string textAt(const Completion &C, size_t Index) {
  const auto *T =
      Index < C.Message.Content.size()
          ? std::get_if<TextContent>(&C.Message.Content[Index].Content)
          : nullptr;
  EXPECT_TRUE(T) << Index;
  return T ? T->Text : "";
}

TEST(AgentResponsesTest, Request) {
  // Test preparing a Responses API request.
  // 1. The target, the headers and the fixed fields.
  // 2. System messages at the start, in the middle, empty, and alone.
  // 3. User text, images and PDFs.
  // 4. A user name.
  // 5. A refusal part, empty texts and an attachment in a reply.
  // 6. A JSON object and a schema response format.
  // 7. Effort, maximum tokens and the cache key.
  // 8. The sampling options by model.
  // 9. The options with no field, under the refuse policy too.
  // 10. include follows the reasoning flag.
  // 11. An error response.

  // 1. A POST to /responses that stores nothing.
  {
    const auto P = run(openModel("gpt-6-luna"), hello());
    ASSERT_TRUE(P.Body);
    const auto &Http = P.Request->Http;
    EXPECT_EQ(Http.Method, "POST");
    EXPECT_EQ(Http.Target.Path, "/v1/responses");
    EXPECT_EQ(header(Http, "Authorization"), "Bearer sk-test-123");
    EXPECT_EQ(header(Http, "Accept"), "text/event-stream");
    const auto Root = P.root();
    EXPECT_EQ(str(field(Root, "model")), "gpt-6-luna");
    EXPECT_EQ(getBool(Root, "store"), false);
    EXPECT_EQ(getBool(Root, "stream"), true);
    EXPECT_FALSE(hasField(Root, "previous_response_id"));
    EXPECT_FALSE(hasField(Root, "max_output_tokens"));
    EXPECT_FALSE(hasField(Root, "reasoning"));
    EXPECT_FALSE(hasField(Root, "tools"));
    const auto Input = P.input();
    EXPECT_EQ(str(field(Root, "instructions")), "Be brief.");
    ASSERT_EQ(count(Input), 1u);
    EXPECT_EQ(str(field(at(Input, 0), "type")), "message");
    EXPECT_EQ(str(field(at(Input, 0), "role")), "user");
    EXPECT_TRUE(P.Request->Adaptations.empty());
  }

  // 2. A later system message keeps its place, and an empty one gives none.
  {
    const auto P =
        run(openModel(), chat({UserMessage{{TextContent{"a"}}, std::nullopt},
                               SystemMessage{""}, SystemMessage{"Now."}}));
    ASSERT_TRUE(P.Body);
    EXPECT_FALSE(hasField(P.root(), "instructions"));
    ASSERT_EQ(count(P.input()), 2u);
    EXPECT_EQ(str(field(at(P.input(), 1), "role")), "system");
    const auto System = at(field(at(P.input(), 1), "content"), 0);
    EXPECT_EQ(str(field(System, "type")), "input_text");
    EXPECT_EQ(str(field(System, "text")), "Now.");
  }

  // The ones at the start are joined. Without other messages they stay input.
  {
    const std::vector<Message> Start{SystemMessage{"A"}, SystemMessage{""},
                                     SystemMessage{"B"}};
    auto Request = chat(Start);
    const auto Alone = run(openModel(), Request);
    ASSERT_TRUE(Alone.Body);
    EXPECT_FALSE(hasField(Alone.root(), "instructions"));
    EXPECT_EQ(count(Alone.input()), 2u);
    Request.Messages.push_back(UserMessage{{TextContent{"a"}}, std::nullopt});
    const auto P = run(openModel(), Request);
    ASSERT_TRUE(P.Body);
    EXPECT_EQ(str(field(P.root(), "instructions")), "A\n\nB");
    EXPECT_EQ(count(P.input()), 1u);
  }

  // 3. Images and PDFs from bytes or an allowed URL.
  {
    auto Named = bytes("application/pdf");
    Named.DisplayName = "doc.pdf";
    auto Request = chat({UserMessage{
        {TextContent{"see"}, bytes("image/png"), Named,
         url("image/png", "https://example.com/a.png"),
         url("application/pdf", "https://example.com/a.pdf"), bytes("text/csv"),
         url("application/pdf", "file:///etc/passwd")},
        std::nullopt}});
    Request.AllowUrl = [](std::string_view) { return true; };
    const auto P = run(openModel(), Request);
    ASSERT_TRUE(P.Body);
    const auto Parts = field(at(P.input(), 0), "content");
    ASSERT_EQ(count(Parts), 5u);
    EXPECT_EQ(str(field(at(Parts, 0), "type")), "input_text");
    EXPECT_EQ(str(field(at(Parts, 1), "type")), "input_image");
    EXPECT_EQ(str(field(at(Parts, 1), "image_url")),
              "data:image/png;base64,JVBE");
    EXPECT_EQ(str(field(at(Parts, 1), "detail")), "auto");
    EXPECT_EQ(str(field(at(Parts, 2), "type")), "input_file");
    EXPECT_EQ(str(field(at(Parts, 2), "filename")), "doc.pdf");
    EXPECT_EQ(str(field(at(Parts, 2), "file_data")),
              "data:application/pdf;base64,JVBE");
    EXPECT_EQ(str(field(at(Parts, 3), "image_url")),
              "https://example.com/a.png");
    EXPECT_EQ(str(field(at(Parts, 3), "detail")), "auto");
    EXPECT_EQ(str(field(at(Parts, 4), "file_url")),
              "https://example.com/a.pdf");
    ASSERT_EQ(P.Request->Adaptations.size(), 2u);
    EXPECT_EQ(P.Request->Adaptations[0].Location->PartIndex, 5u);
    EXPECT_EQ(P.Request->Adaptations[1].Location->PartIndex, 6u);
    Request.AllowUrl = nullptr;
    const auto Denied = run(openModel(), Request);
    ASSERT_TRUE(Denied.Body);
    EXPECT_EQ(Denied.Request->Http.Body.find("example.com"), std::string::npos);
    EXPECT_EQ(Denied.Request->Adaptations.size(), 4u);
  }

  // 4. A user name is reported as dropped.
  {
    const auto P = run(openModel(),
                       chat({UserMessage{{TextContent{"a"}}, "name-of-user"}}));
    ASSERT_TRUE(P.Body);
    EXPECT_EQ(P.Request->Http.Body.find("name-of-user"), std::string::npos);
    const auto *A = findPart(P.Request->Adaptations,
                             Adaptation::Kind::PartDropped, PartKind::Text);
    ASSERT_TRUE(A);
    EXPECT_EQ(A->Detail, "user name");
  }

  // 5. One item for each part that has content.
  {
    const auto P =
        run(openModel(),
            turn({part(TextContent{"one"}), part(TextContent{""}),
                  part(Refusal{"no"}), part(Refusal{""}),
                  part(bytes("image/png")), part(TextContent{"two"})}));
    ASSERT_TRUE(P.Body);
    const auto Input = P.input();
    ASSERT_EQ(count(Input), 4u);
    EXPECT_EQ(str(field(at(Input, 1), "role")), "assistant");
    const auto Text = at(field(at(Input, 1), "content"), 0);
    EXPECT_EQ(str(field(Text, "type")), "output_text");
    EXPECT_EQ(str(field(Text, "text")), "one");
    EXPECT_FALSE(hasField(at(Input, 1), "phase"));
    EXPECT_EQ(str(field(at(Input, 2), "role")), "assistant");
    const auto Said = at(field(at(Input, 2), "content"), 0);
    EXPECT_EQ(str(field(Said, "type")), "refusal");
    EXPECT_EQ(str(field(Said, "refusal")), "no");
    ASSERT_EQ(P.Request->Adaptations.size(), 1u);
    EXPECT_EQ(P.Request->Adaptations[0].Part, PartKind::Attachment);
    EXPECT_FALSE(P.Request->Adaptations[0].Unavoidable);
  }

  // 6. The response format goes into text.format.
  {
    auto Request = hello();
    Request.Options.Format.Case = ResponseFormat2::Kind::JsonObject;
    auto P = run(openModel(), Request);
    ASSERT_TRUE(P.Body);
    auto Format = field(field(P.root(), "text"), "format");
    EXPECT_EQ(str(field(Format, "type")), "json_object");
    Request.Options.Format.Case = ResponseFormat2::Kind::JsonSchema;
    Request.Options.Format.Schema = R"({ "type": "object" })";
    P = run(openModel(), Request);
    ASSERT_TRUE(P.Body);
    Format = field(field(P.root(), "text"), "format");
    EXPECT_EQ(str(field(Format, "type")), "json_schema");
    EXPECT_EQ(str(field(Format, "name")), "response");
    EXPECT_EQ(str(field(field(Format, "schema"), "type")), "object");
    EXPECT_EQ(getBool(Format, "strict"), true);
  }

  // 7. The effort list of this API has max.
  {
    auto Request = hello();
    Request.Options.Effort = "maximum";
    Request.Options.MaxTokens = 100;
    Request.CacheScope = "scope-secret";
    Request.Options.Meta.CacheKey = "conversation-1";
    const auto P = run(openModel("gpt-6-luna"), Request);
    ASSERT_TRUE(P.Body);
    EXPECT_EQ(str(field(field(P.root(), "reasoning"), "effort")), "max");
    EXPECT_EQ(getU32(P.root(), "max_output_tokens"), 100u);
    EXPECT_EQ(str(field(P.root(), "prompt_cache_key")).size(), 32u);
    EXPECT_EQ(P.Request->Http.Body.find("conversation-1"), std::string::npos);
    EXPECT_TRUE(P.Request->Adaptations.empty());
  }

  // 8. temperature and top-p are sent only to a model that samples.
  {
    auto Request = hello();
    Request.Options.Temperature = 0.5f;
    Request.Options.TopP = 0.25f;
    const auto P = run(openModel("gpt-4o"), Request);
    ASSERT_TRUE(P.Body);
    EXPECT_TRUE(hasField(P.root(), "temperature"));
    EXPECT_TRUE(hasField(P.root(), "top_p"));
    EXPECT_TRUE(P.Request->Adaptations.empty());
    const auto Fixed = run(openModel("gpt-5"), Request);
    ASSERT_TRUE(Fixed.Body);
    EXPECT_FALSE(hasField(Fixed.root(), "temperature"));
    EXPECT_FALSE(hasField(Fixed.root(), "top_p"));
    for (const auto Option :
         {RequestOption::Temperature, RequestOption::TopP}) {
      EXPECT_TRUE(hasOption(Fixed.Request->Adaptations,
                            Adaptation::Kind::OptionIgnored, Option));
    }
  }

  // 9. Each option with no field is reported, and refused when asked.
  {
    auto Request = hello();
    auto &O = Request.Options;
    O.Seed = 1;
    O.Stop = {"stop-word"};
    O.FrequencyPenalty = 0.5f;
    O.PresencePenalty = 0.5f;
    O.LogitBias = {{7, 1.0f}};
    O.TopK = 1;
    O.MinP = 0.5f;
    O.RepeatPenalty = 1.5f;
    O.PenaltyLastN = 1;
    O.Thinking = ThinkingMode{};
    const auto P = run(openModel(), Request);
    ASSERT_TRUE(P.Body);
    for (const auto *Key :
         {"seed", "stop", "frequency_penalty", "presence_penalty", "logit_bias",
          "top_k", "min_p", "repeat_penalty", "penalty_last_n", "thinking"}) {
      EXPECT_FALSE(hasField(P.root(), Key)) << Key;
    }
    for (const auto Option :
         {RequestOption::Seed, RequestOption::Stop,
          RequestOption::FrequencyPenalty, RequestOption::PresencePenalty,
          RequestOption::LogitBias, RequestOption::TopK, RequestOption::MinP,
          RequestOption::RepeatPenalty, RequestOption::PenaltyLastN,
          RequestOption::Thinking}) {
      EXPECT_TRUE(hasOption(P.Request->Adaptations,
                            Adaptation::Kind::OptionIgnored, Option))
          << static_cast<int>(Option);
    }
    O.RefuseUnrepresentable = true;
    auto Res = makeResponsesCodec(openModel())->prepare(Request);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().Case, RequestError::Kind::Unrepresentable);
  }

  // 10. Only a model that reasons asks for encrypted reasoning.
  {
    const auto P = run(openModel("gpt-6-luna"), hello());
    ASSERT_TRUE(P.Body);
    EXPECT_EQ(str(at(field(P.root(), "include"), 0)),
              "reasoning.encrypted_content");
    const auto Unknown =
        run(openModel("local-model", std::string(Router)), hello());
    ASSERT_TRUE(Unknown.Body);
    EXPECT_FALSE(hasField(Unknown.root(), "include"));
  }

  // 11. A param of this API is invalid-options.
  {
    auto Codec = makeResponsesCodec(openModel());
    for (const auto *Param :
         {"max_output_tokens", "temperature", "top_p", "text.format",
          "tools[0]", "tool_choice", "parallel_tool_calls", "reasoning.effort",
          "prompt_cache_key"}) {
      EXPECT_EQ(
          Codec
              ->classify(head(400), R"({"error":{"message":"bad","param":")"s +
                                        Param + R"("}})")
              .Case,
          RequestError::Kind::InvalidOptions)
          << Param;
    }
    EXPECT_EQ(
        Codec
            ->classify(head(400),
                       R"({"error":{"message":"bad","param":"input[0]"}})")
            .Case,
        RequestError::Kind::Other);
  }
}

TEST(AgentResponsesTest, Replay) {
  // Test replaying a history.
  // 1. A reasoning frame is sent unchanged, before its call.
  // 2. A frame from another model, host, port or scheme is dropped.
  // 3. Frames that are not a reasoning item of this API.
  // 4. A phase survives, and only the phase is read.
  // 5. A history from the Chat Completions client.
  // 6. The frame and its endpoint.

  const auto Model = openModel("gpt-6-luna", std::string(Router));
  const std::string Frame = makeResponsesFrame(*Model, ReasoningBlock);

  // 1. The reasoning item comes back as it was, for both part kinds.
  for (const auto &Content :
       {AssistantContent(Reasoning{{"thought"}}),
        AssistantContent(OpaqueBlock{"reasoning", "{}"})}) {
    const auto P =
        run(Model, turn({part(Content, Frame),
                         part(ToolCall{"call_1", "f", {false, "{}"}}, Frame)}));
    ASSERT_TRUE(P.Body);
    ASSERT_EQ(count(P.input()), 3u);
    EXPECT_EQ(minify(at(P.input(), 1)), ReasoningBlock);
    EXPECT_EQ(str(field(at(P.input(), 2), "type")), "function_call");
    EXPECT_TRUE(P.Request->Adaptations.empty());
  }

  const auto dropped = [](const std::shared_ptr<const ModelHandle> &To,
                          const std::string &Opaque) {
    auto Request = turn({part(Reasoning{{"thought"}}, Opaque),
                         part(OpaqueBlock{"reasoning", "{}"}, Opaque)});
    Request.Options.RefuseUnrepresentable = true;
    const auto P = run(To, Request);
    ASSERT_TRUE(P.Body);
    EXPECT_EQ(count(P.input()), 1u) << Opaque;
    ASSERT_EQ(P.Request->Adaptations.size(), 2u) << Opaque;
    EXPECT_EQ(P.Request->Adaptations[0].Part, PartKind::Reasoning);
    EXPECT_EQ(P.Request->Adaptations[1].Part, PartKind::Opaque);
    for (const auto &A : P.Request->Adaptations) {
      EXPECT_EQ(A.Case, Adaptation::Kind::PartDropped);
      EXPECT_TRUE(A.Unavoidable);
    }
  };

  // 2. The frame is bound to the model and the server.
  dropped(openModel("gpt-6.1-terra", std::string(Router)), Frame);
  dropped(openModel("gpt-6-luna", "http://localhost:8000/v1"), Frame);
  dropped(openModel("gpt-6-luna", "http://127.0.0.1:8001/v1"), Frame);
  dropped(openModel("gpt-6-luna", "https://127.0.0.1:8000/v1"), Frame);

  // 3. Other frames are not sent.
  dropped(Model, "not json");
  dropped(Model, makeOpaque("openai", "gpt-6-luna", ReasoningBlock));
  dropped(Model, makeOpaque("anthropic", "gpt-6-luna",
                            R"({"type":"thinking","signature":"s"})"));
  for (const auto *Block :
       {R"({"type":"message","phase":"commentary","content":[]})",
        R"({"type":"item_reference","id":"x","encrypted_content":"abc"})",
        R"({"type":"reasoning","id":"rs_1","summary":[]})",
        R"({"type":"reasoning","encrypted_content":1})",
        R"({"type":"reasoning","encrypted_content":"abc","type":"message"})",
        R"([1])"}) {
    dropped(Model, makeResponsesFrame(*Model, Block));
  }
  {
    auto Other = Frame;
    Other.replace(Other.find("responses"), 9, "messages");
    dropped(Model, Other);
  }

  // 4. A known phase is added to the text, and nothing else from the block.
  {
    const auto Phase = [&](std::string_view Block) {
      return part(TextContent{"ok"}, makeResponsesFrame(*Model, Block));
    };
    const auto P = run(
        Model,
        turn(
            {Phase(R"({"type":"message","phase":"commentary"})"),
             Phase(
                 R"({"type":"message","phase":"final_answer","role":"system"})"),
             Phase(R"({"type":"message","phase":"other"})"),
             Phase(ReasoningBlock), part(TextContent{"ok"}, "junk")}));
    ASSERT_TRUE(P.Body);
    const auto Input = P.input();
    ASSERT_EQ(count(Input), 6u);
    EXPECT_EQ(str(field(at(Input, 1), "phase")), "commentary");
    EXPECT_EQ(str(field(at(Input, 2), "phase")), "final_answer");
    EXPECT_EQ(str(field(at(Input, 2), "role")), "assistant");
    for (size_t I = 3; I < 6; ++I) {
      EXPECT_FALSE(hasField(at(Input, I), "phase")) << I;
      EXPECT_EQ(str(field(at(Input, I), "type")), "message") << I;
    }
    EXPECT_TRUE(P.Request->Adaptations.empty());
  }

  // 5. The calls and results keep their ids.
  {
    auto Chat = makeOpenAICodec(Model);
    auto Decoder = Chat->decoder(PreparedRequest{});
    std::vector<Chunk> Chunks;
    ASSERT_TRUE(Decoder->onEvent(
        {"",
         R"({"choices":[{"delta":{"reasoning_content":"think","content":"a","tool_calls":[{"index":0,"id":"call_a","function":{"name":"f","arguments":"{}"}},{"index":1,"id":"call_b","function":{"name":"f","arguments":"{}"}}]},"finish_reason":"tool_calls"}]})"},
        Chunks));
    auto Reply = Decoder->finish(true);
    ASSERT_TRUE(Reply);
    ToolMessage Tool;
    Tool.Results.push_back(ToolResult{"call_a", {TextContent{"1"}}, false});
    Tool.Results.push_back(ToolResult{"call_b", {TextContent{"2"}}, true});
    const auto P =
        run(Model, chat({UserMessage{{TextContent{"go"}}, std::nullopt},
                         std::move(Reply->Message), std::move(Tool)}));
    ASSERT_TRUE(P.Body);
    const auto Input = P.input();
    ASSERT_EQ(count(Input), 6u);
    EXPECT_EQ(str(field(at(Input, 2), "call_id")), "call_a");
    EXPECT_EQ(str(field(at(Input, 3), "call_id")), "call_b");
    EXPECT_EQ(str(field(at(Input, 4), "type")), "function_call_output");
    EXPECT_EQ(str(field(at(Input, 4), "call_id")), "call_a");
    EXPECT_EQ(str(field(at(Input, 4), "output")), "1");
    EXPECT_EQ(str(field(at(Input, 5), "call_id")), "call_b");
    EXPECT_EQ(str(field(at(Input, 5), "output")), "Error: 2");
  }

  // 6. The frame names the API and the server, with its port.
  {
    auto Doc = JsonDoc::parse(
        makeResponsesFrame(*openModel("gpt-6-luna"), ReasoningBlock));
    ASSERT_TRUE(Doc);
    const auto Root = Doc->root();
    EXPECT_EQ(getU32(Root, "v"), 1u);
    EXPECT_EQ(str(field(Root, "provider")), "openai");
    EXPECT_EQ(str(field(Root, "api")), "responses");
    EXPECT_EQ(str(field(Root, "endpoint")), "https://api.openai.com:443");
    EXPECT_EQ(str(field(Root, "model")), "gpt-6-luna");
    EXPECT_EQ(Frame.find(TestKey), std::string::npos);
    EXPECT_EQ(openResponsesFrame(*Model, Frame), ReasoningBlock);
  }
}

TEST(AgentResponsesTest, Tools) {
  // Test tools, tool calls and tool results.
  // 1. A JSON tool, a grammar tool, a regex tool and a text tool.
  // 2. The four tool choices.
  // 3. No tools sends no tool field.
  // 4. A text call pairs with a custom tool output.
  // 5. A tool result with an image or a PDF.

  auto Request = hello();
  auto TextTool = grammarTool("say", Grammar::Syntax::Lark);
  TextTool.Input = ToolDef::InputKind::Text;
  Request.Options.Tools = {
      jsonTool("lookup"), grammarTool("patch", Grammar::Syntax::Lark),
      grammarTool("match", Grammar::Syntax::Regex), TextTool};
  Request.Options.RefuseUnrepresentable = true;

  // 1. Freeform tools are native custom tools.
  {
    const auto P = run(openModel(), Request);
    ASSERT_TRUE(P.Body);
    const auto Tools = field(P.root(), "tools");
    ASSERT_EQ(count(Tools), 4u);
    const auto FunctionTool = at(Tools, 0);
    EXPECT_EQ(str(field(FunctionTool, "type")), "function");
    EXPECT_EQ(str(field(FunctionTool, "name")), "lookup");
    EXPECT_FALSE(hasField(FunctionTool, "description"));
    EXPECT_EQ(str(field(field(FunctionTool, "parameters"), "type")), "object");
    EXPECT_EQ(getBool(FunctionTool, "strict"), false);
    const auto CustomTool = at(Tools, 1);
    EXPECT_EQ(str(field(CustomTool, "type")), "custom");
    EXPECT_EQ(str(field(CustomTool, "name")), "patch");
    EXPECT_EQ(str(field(CustomTool, "description")), "Apply a patch");
    const auto Format = field(CustomTool, "format");
    EXPECT_EQ(str(field(Format, "type")), "grammar");
    EXPECT_EQ(str(field(Format, "syntax")), "lark");
    EXPECT_EQ(str(field(Format, "definition")), "start: /.+/");
    EXPECT_EQ(str(field(field(at(Tools, 2), "format"), "syntax")), "regex");
    EXPECT_EQ(str(field(field(at(Tools, 3), "format"), "type")), "text");
    EXPECT_TRUE(P.Request->FreeformTools.empty());
    EXPECT_FALSE(hasOption(P.Request->Adaptations,
                           Adaptation::Kind::OptionIgnored,
                           RequestOption::FreeformTools));
    EXPECT_FALSE(hasField(P.root(), "tool_choice"));
    EXPECT_FALSE(hasField(P.root(), "parallel_tool_calls"));
  }

  // 2. The choice is a name, or an object with the kind of the tool.
  {
    for (const auto &[Case, Name] :
         {std::pair{ToolChoice::Kind::Auto, "auto"sv},
          std::pair{ToolChoice::Kind::None, "none"sv},
          std::pair{ToolChoice::Kind::Required, "required"sv}}) {
      Request.Options.Choice = ToolChoice{Case, ""};
      const auto P = run(openModel(), Request);
      ASSERT_TRUE(P.Body);
      EXPECT_EQ(str(field(P.root(), "tool_choice")), Name);
    }
    Request.Options.ParallelToolCalls = false;
    for (const auto &[Name, Type] :
         {std::pair{"lookup"sv, "function"sv}, std::pair{"patch"sv, "custom"sv},
          std::pair{"say"sv, "custom"sv}}) {
      Request.Options.Choice =
          ToolChoice{ToolChoice::Kind::Specific, std::string(Name)};
      const auto P = run(openModel(), Request);
      ASSERT_TRUE(P.Body);
      const auto Choice = field(P.root(), "tool_choice");
      EXPECT_EQ(str(field(Choice, "type")), Type);
      EXPECT_EQ(str(field(Choice, "name")), Name);
      EXPECT_EQ(getBool(P.root(), "parallel_tool_calls"), false);
    }
  }

  // 3. A choice without tools is not sent.
  {
    Request.Options.Tools.clear();
    const auto P = run(openModel(), Request);
    ASSERT_TRUE(P.Body);
    for (const auto *Key : {"tools", "tool_choice", "parallel_tool_calls"}) {
      EXPECT_FALSE(hasField(P.root(), Key)) << Key;
    }
  }

  // 4. The output item matches the kind of its call.
  {
    ToolMessage Tool;
    Tool.Results.push_back(ToolResult{"call_t", {TextContent{"done"}}, false});
    Tool.Results.push_back(
        ToolResult{"call_j", {TextContent{"a"}, TextContent{"b"}}, false});
    Tool.Results.push_back(ToolResult{"call_unknown", {}, false});
    AssistantMessage Asked;
    Asked.Content.emplace_back(
        part(ToolCall{"call_t", "patch", {true, "*** raw\n"}}, "junk"));
    Asked.Content.emplace_back(
        part(ToolCall{"call_j", "lookup", {false, R"({ "a": 1 })"}}));
    auto History = chat({UserMessage{{TextContent{"go"}}, std::nullopt}});
    History.Messages.emplace_back(std::move(Asked));
    History.Messages.emplace_back(std::move(Tool));
    const auto P = run(openModel(), History);
    ASSERT_TRUE(P.Body);
    const auto Input = P.input();
    ASSERT_EQ(count(Input), 6u);
    EXPECT_EQ(str(field(at(Input, 1), "type")), "custom_tool_call");
    EXPECT_EQ(str(field(at(Input, 1), "call_id")), "call_t");
    EXPECT_EQ(str(field(at(Input, 1), "name")), "patch");
    EXPECT_EQ(str(field(at(Input, 1), "input")), "*** raw\n");
    EXPECT_FALSE(hasField(at(Input, 1), "id"));
    EXPECT_EQ(str(field(at(Input, 2), "type")), "function_call");
    EXPECT_EQ(str(field(at(Input, 2), "call_id")), "call_j");
    EXPECT_EQ(str(field(at(Input, 2), "name")), "lookup");
    EXPECT_EQ(str(field(at(Input, 2), "arguments")), R"({"a":1})");
    EXPECT_FALSE(hasField(at(Input, 2), "id"));
    EXPECT_EQ(str(field(at(Input, 3), "type")), "custom_tool_call_output");
    EXPECT_EQ(str(field(at(Input, 3), "output")), "done");
    EXPECT_EQ(str(field(at(Input, 4), "type")), "function_call_output");
    EXPECT_EQ(str(field(at(Input, 4), "output")), "a\nb");
    EXPECT_EQ(str(field(at(Input, 5), "type")), "function_call_output");
    EXPECT_EQ(str(field(at(Input, 5), "output")), "");
  }

  // 5. Media makes the output a list of parts.
  {
    ToolMessage Tool;
    Tool.Results.push_back(
        ToolResult{"call_0",
                   {TextContent{"see"}, bytes("image/png"),
                    bytes("application/pdf"), bytes("text/csv")},
                   true});
    Tool.Results.push_back(
        ToolResult{"call_1", {TextContent{"x"}, bytes("text/csv")}, false});
    auto History = chat({});
    History.Messages.emplace_back(std::move(Tool));
    const auto P = run(openModel(), History);
    ASSERT_TRUE(P.Body);
    const auto Output = field(at(P.input(), 0), "output");
    ASSERT_EQ(count(Output), 4u);
    EXPECT_EQ(str(field(at(Output, 0), "text")), "Error: ");
    EXPECT_EQ(str(field(at(Output, 1), "text")), "see");
    EXPECT_EQ(str(field(at(Output, 2), "type")), "input_image");
    EXPECT_EQ(str(field(at(Output, 2), "detail")), "auto");
    EXPECT_EQ(str(field(at(Output, 3), "type")), "input_file");
    EXPECT_EQ(str(field(at(P.input(), 1), "output")), "x");
    ASSERT_EQ(P.Request->Adaptations.size(), 2u);
    EXPECT_EQ(P.Request->Adaptations[0].Location->OutputIndex, 3u);
    EXPECT_EQ(P.Request->Adaptations[1].Location->PartIndex, 1u);
  }
}

TEST(AgentResponsesTest, Stream) {
  // Test decoding a Responses API stream.
  // 1. Text deltas, the final text, the model and the token counts.
  // 2. Only the final item, and only the terminal event.
  // 3. A final text that differs from its deltas.
  // 4. Two items in the wrong order and two text parts in one item.
  // 5. Citations after a non-ASCII character.
  // 6. A refusal.
  // 7. Events without an output_index.
  // 8. Unknown events and items, and [DONE].
  // 9. Events after the terminal event.
  // 10. A terminal event without any item.
  // 11. A phase.
  // 12. The part limit and the byte limit.
  // 13. A terminal event whose items differ from the stream.
  // 14. Two items with their own ids and no output_index.
  // 15. Two items at one output_index.
  // 16. A changed type, a repeated final item and a late delta.
  // 17. A final item with another id than its opening form.
  // 18. A final item whose content has no text.

  constexpr std::string_view Final =
      R"({"type":"message","id":"msg_1","status":"completed","content":[{"type":"output_text","text":"It's 21","annotations":[]}]})";
  constexpr std::string_view Opened =
      R"({"type":"message","id":"msg_1","status":"in_progress","content":[]})";

  // 1. The deltas are the chunks, and the terminal event ends the reply.
  {
    const auto R = reply(
        frame(
            R"({"type":"response.created","response":{"model":"gpt-6-luna-1","output":[]}})") +
        itemEvent("added", 0, Opened) +
        deltaEvent("output_text.delta", 0, "It") +
        deltaEvent("output_text.delta", 0, "'s 21") +
        frame(
            R"({"type":"response.output_text.done","output_index":0,"text":"It's 21"})") +
        itemEvent("done", 0, Final) +
        frame(
            R"({"type":"response.completed","response":{"output":[)" +
            std::string(Final) +
            R"(],"usage":{"input_tokens":10,"output_tokens":4,"input_tokens_details":{"cached_tokens":3,"cache_write_tokens":5},"output_tokens_details":{"reasoning_tokens":2}}}})"));
    EXPECT_EQ(textChunks(R), (std::vector<std::string>{"It", "'s 21"}));
    EXPECT_EQ(R.Chunks.size(), 2u);
    EXPECT_TRUE(R.Done);
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    const Completion &C = **R.Outcome;
    ASSERT_EQ(C.Message.Content.size(), 1u);
    EXPECT_EQ(textAt(C, 0), "It's 21");
    EXPECT_FALSE(C.Message.Content[0].Opaque);
    EXPECT_EQ(C.Finish.Case, FinishReason::Kind::Stop);
    EXPECT_EQ(C.Model, "gpt-6-luna-1");
    EXPECT_EQ(C.Tokens.PromptTokens, 10u);
    EXPECT_EQ(C.Tokens.CompletionTokens, 4u);
    EXPECT_EQ(C.Tokens.CachedPromptTokens, 3u);
    EXPECT_EQ(C.Tokens.CacheWriteTokens, 5u);
    EXPECT_EQ(C.Tokens.ReasoningTokens, 2u);
  }

  // 2. The final item supplies the text once.
  for (const auto &Sse :
       {itemEvent("done", 0, Final) + completed(),
        itemEvent("added", 0, Opened) + itemEvent("done", 0, Final) +
            completed("[" + std::string(Final) + "]"),
        itemEvent("added", 0, Opened) +
            completed("[" + std::string(Final) + "]"),
        completed("[" + std::string(Final) + "]")}) {
    const auto R = reply(Sse);
    EXPECT_EQ(textChunks(R), std::vector<std::string>{"It's 21"}) << Sse;
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    ASSERT_EQ((*R.Outcome)->Message.Content.size(), 1u) << Sse;
    EXPECT_EQ(textAt(**R.Outcome, 0), "It's 21");
  }

  // 3. The completion has the final text, and no extra chunk goes out.
  {
    const auto R = reply(deltaEvent("output_text.delta", 0, "It is") +
                         itemEvent("done", 0, Final) + completed());
    EXPECT_EQ(textChunks(R), std::vector<std::string>{"It is"});
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    EXPECT_EQ(textAt(**R.Outcome, 0), "It's 21");
  }

  // 4. The parts follow the output_index, then the place in the item.
  {
    const auto R = reply(
        itemEvent("done", 1, Final) +
        itemEvent(
            "done", 0,
            R"({"type":"message","id":"msg_0","content":[{"type":"output_text","text":"a"},{"type":"output_text","text":"b","annotations":[{"type":"url_citation","url":"https://example.com","start_index":0,"end_index":1}]}]})") +
        completed());
    EXPECT_EQ(textChunks(R), (std::vector<std::string>{"It's 21", "ab"}));
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    const Completion &C = **R.Outcome;
    ASSERT_EQ(C.Message.Content.size(), 3u);
    EXPECT_EQ(textAt(C, 0), "a");
    EXPECT_TRUE(C.Message.Content[0].Citations.empty());
    EXPECT_EQ(textAt(C, 1), "b");
    EXPECT_EQ(C.Message.Content[1].Citations.size(), 1u);
    EXPECT_EQ(textAt(C, 2), "It's 21");
  }

  // 5. Only a url_citation counts, once, with byte offsets.
  {
    const std::string Url =
        R"({"type":"url_citation","start_index":1,"end_index":2,"url":"https://example.com","title":"Ex"})";
    const std::string File =
        R"({"type":"file_citation","index":0,"file_id":"f","filename":"a.txt"})";
    const auto note = [](const std::string &Note) {
      return frame(
          R"({"type":"response.output_text.annotation.added","output_index":0,"annotation":)" +
          Note + "}");
    };
    const auto Streamed =
        deltaEvent("output_text.delta", 0, "éa") + note(File) + note(Url);
    for (
        const auto &Sse :
        {Streamed + completed(),
         Streamed +
             itemEvent(
                 "done", 0,
                 R"({"type":"message","content":[{"type":"output_text","text":"éa","annotations":[)" +
                     File + "," + Url + "]}]}") +
             completed()}) {
      const auto R = reply(Sse);
      ASSERT_TRUE(R.Outcome && *R.Outcome);
      ASSERT_EQ((*R.Outcome)->Message.Content.size(), 1u);
      const auto &Cites = (*R.Outcome)->Message.Content[0].Citations;
      ASSERT_EQ(Cites.size(), 1u);
      EXPECT_EQ(Cites[0].Url, "https://example.com");
      EXPECT_EQ(Cites[0].Title, "Ex");
      EXPECT_EQ(Cites[0].Span, std::make_pair(2u, 3u));
    }
  }

  // 6. A refusal is a part with no chunk, and the reply stops as usual.
  {
    const auto Delta = deltaEvent("refusal.delta", 0, "I can") +
                       deltaEvent("refusal.delta", 0, "not");
    for (
        const auto &Sse :
        {Delta + completed(),
         Delta +
             itemEvent(
                 "done", 0,
                 R"({"type":"message","content":[{"type":"refusal","refusal":"I cannot"}]})") +
             completed()}) {
      const auto R = reply(Sse);
      EXPECT_TRUE(R.Chunks.empty());
      ASSERT_TRUE(R.Outcome && *R.Outcome);
      const Completion &C = **R.Outcome;
      ASSERT_EQ(C.Message.Content.size(), 1u);
      const auto *Said = std::get_if<Refusal>(&C.Message.Content[0].Content);
      ASSERT_TRUE(Said);
      EXPECT_EQ(Said->Text, "I cannot");
      EXPECT_EQ(C.Finish.Case, FinishReason::Kind::Stop);
    }
  }

  // 7. The item_id selects the item, or else the newest item gets the event.
  {
    const auto R = reply(
        frame(
            R"({"type":"response.output_item.added","item":{"type":"message","id":"msg_a","content":[]}})") +
        frame(
            R"({"type":"response.output_item.added","item":{"type":"message","id":"msg_b","content":[]}})") +
        frame(
            R"({"type":"response.output_text.delta","item_id":"msg_a","delta":"a"})") +
        frame(R"({"type":"response.output_text.delta","delta":"b"})") +
        frame(
            R"({"type":"response.output_item.done","item":{"type":"message","id":"msg_a","content":[{"type":"output_text","text":"A"}]}})") +
        frame(
            R"({"type":"response.output_item.done","item":{"type":"message","content":[{"type":"output_text","text":"B"}]}})") +
        completed(
            R"([{"type":"message","id":"msg_b","content":[{"type":"output_text","text":"x"}]}])"));
    EXPECT_EQ(textChunks(R), (std::vector<std::string>{"a", "b"}));
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    ASSERT_EQ((*R.Outcome)->Message.Content.size(), 2u);
    EXPECT_EQ(textAt(**R.Outcome, 0), "A");
    EXPECT_EQ(textAt(**R.Outcome, 1), "B");
    const auto Bare = frame(
        R"({"type":"response.output_item.done","item":{"type":"message","content":[{"type":"output_text","text":"c"}]}})");
    EXPECT_EQ(textChunks(reply(Bare + Bare + completed())),
              (std::vector<std::string>{"c", "c"}));
  }

  // 8. Other events do not end the reply or change it.
  {
    const auto R = reply(
        "data: [DONE]\n\n" +
        frame(R"({"type":"response.future.delta","delta":"x"})") +
        frame(R"({"no":"type"})") +
        itemEvent("done", 0, R"({"type":"web_search_call","id":"ws_1"})") +
        deltaEvent("output_text.delta", 1, "ok") + "data: [DONE]\n\n" +
        completed());
    EXPECT_FALSE(R.EventError);
    EXPECT_EQ(textChunks(R), std::vector<std::string>{"ok"});
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    EXPECT_EQ((*R.Outcome)->Message.Content.size(), 1u);
  }

  // 9. Nothing changes a reply that has ended.
  {
    const auto R =
        reply(deltaEvent("output_text.delta", 0, "ok") + completed() +
              deltaEvent("output_text.delta", 0, "x") + "data: junk\n\n" +
              frame(R"({"type":"error","message":"late"})") +
              incomplete("content_filter") + "data: [DONE]\n\n");
    EXPECT_FALSE(R.EventError);
    EXPECT_EQ(R.Chunks.size(), 1u);
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    EXPECT_EQ(textAt(**R.Outcome, 0), "ok");
    EXPECT_EQ((*R.Outcome)->Finish.Case, FinishReason::Kind::Stop);
  }

  // 10. The completion is empty.
  for (const auto &Sse :
       {completed(), frame(R"({"type":"response.completed"})")}) {
    const auto R = reply(Sse);
    EXPECT_TRUE(R.Done);
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    EXPECT_TRUE((*R.Outcome)->Message.Content.empty());
    EXPECT_EQ((*R.Outcome)->Finish.Case, FinishReason::Kind::Stop);
  }

  // 11. Each text part keeps the phase in a frame for the next request.
  {
    const auto R = reply(
        itemEvent(
            "done", 0,
            R"({"type":"message","phase":"commentary","content":[{"type":"output_text","text":"a"},{"type":"output_text","text":"b"},{"type":"refusal","refusal":"no"}]})") +
        completed());
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    const auto &Parts = (*R.Outcome)->Message.Content;
    ASSERT_EQ(Parts.size(), 3u);
    EXPECT_TRUE(Parts[0].Opaque);
    EXPECT_TRUE(Parts[1].Opaque);
    EXPECT_FALSE(Parts[2].Opaque);
    const auto P = run(openModel("gpt-6-luna"), turn(Parts));
    ASSERT_TRUE(P.Body);
    ASSERT_EQ(count(P.input()), 4u);
    EXPECT_EQ(str(field(at(P.input(), 1), "phase")), "commentary");
    EXPECT_EQ(str(field(at(P.input(), 2), "phase")), "commentary");
  }

  // 12. A reply over a limit is an error, also when only final items come.
  {
    std::string List;
    for (size_t I = 0; I <= MaxReplyParts; ++I) {
      List +=
          std::string(I ? "," : "") + R"({"type":"output_text","text":"a"})";
    }
    std::string Empty;
    for (uint32_t I = 0; I <= MaxReplyParts; ++I) {
      Empty += itemEvent("added", I, R"({"type":"message"})");
    }
    const std::string Large(9 * 1024 * 1024, 'a');
    std::string Bytes, Finals;
    for (uint32_t I = 0; I < 8; ++I) {
      Bytes += deltaEvent("output_text.delta", I, Large);
      Finals += itemEvent(
          "done", I,
          R"({"type":"message","content":[{"type":"output_text","text":")" +
              Large + R"("}]})");
    }
    std::string Cites = R"({"type":"url_citation"})";
    for (size_t I = 0; I < MaxReplyParts; ++I) {
      Cites += R"(,{"type":"url_citation"})";
    }
    for (
        const auto &Sse :
        {itemEvent("done", 0, R"({"type":"message","content":[)" + List + "]}"),
         itemEvent(
             "done", 0,
             R"({"type":"message","content":[{"type":"output_text","text":"a","annotations":[)" +
                 Cites + "]}]}"),
         completed("[" + List + "]"), Empty, Bytes, Finals}) {
      const auto R = reply(Sse);
      ASSERT_TRUE(R.EventError);
      EXPECT_EQ(R.EventError->Case, GenerationError::Kind::Other);
      EXPECT_EQ(R.EventError->Text, "the reply is larger than the host limit");
    }
    // The final form of a text does not count again.
    std::string Both;
    for (uint32_t I = 0; I < 4; ++I) {
      Both +=
          deltaEvent("output_text.delta", I, Large) +
          itemEvent(
              "done", I,
              R"({"type":"message","content":[{"type":"output_text","text":")" +
                  Large + R"("}]})");
    }
    EXPECT_FALSE(reply(Both + completed()).EventError);
  }

  const auto message = [](std::string_view Id, std::string_view Text) {
    return R"({"type":"message",)" +
           (Id.empty() ? "" : R"("id":")" + std::string(Id) + R"(",)") +
           R"("content":[{"type":"output_text","text":")" + std::string(Text) +
           R"("}]})";
  };
  constexpr std::string_view Called =
      R"({"type":"function_call","id":"f1","call_id":"call_1","name":"f","arguments":"{}"})";

  // 13. A text comes once, and an item that only the terminal event has stays.
  {
    const auto streamed = [&](uint32_t Index) {
      return itemEvent("added", Index, R"({"type":"message","id":"m1"})") +
             deltaEvent("output_text.delta", Index, "Hello") +
             itemEvent("done", Index, message("m1", "Hello"));
    };
    const std::string Thought =
        R"({"type":"reasoning","id":"r9","summary":[],"encrypted_content":"abc"})";
    const auto Renamed =
        reply(streamed(0) +
              completed("[" + Thought + "," + message("m9", "Hello") + "]"));
    const auto Known =
        reply(streamed(0) +
              completed("[" + Thought + "," + message("m1", "Hello") + "]"));
    for (const auto *R : {&Renamed, &Known}) {
      EXPECT_EQ(textChunks(*R), std::vector<std::string>{"Hello"});
      ASSERT_TRUE(R->Outcome && *R->Outcome);
      const auto &Parts = (*R->Outcome)->Message.Content;
      ASSERT_EQ(Parts.size(), 2u);
      EXPECT_TRUE(std::holds_alternative<Reasoning>(Parts[0].Content));
      EXPECT_TRUE(Parts[0].Opaque);
      EXPECT_EQ(textAt(**R->Outcome, 1), "Hello");
    }
    const auto Shifted =
        reply(streamed(1) + completed("[" + message("", "Hello") + "]"));
    EXPECT_EQ(textChunks(Shifted), std::vector<std::string>{"Hello"});
    ASSERT_TRUE(Shifted.Outcome && *Shifted.Outcome);
    EXPECT_EQ((*Shifted.Outcome)->Message.Content.size(), 1u);
    const auto WithCall =
        reply(streamed(0) + completed("[" + std::string(Called) + "," +
                                      message("m1", "Hello") + "]"));
    EXPECT_EQ(textChunks(WithCall), std::vector<std::string>{"Hello"});
    ASSERT_TRUE(WithCall.Outcome && *WithCall.Outcome);
    const Completion &C = **WithCall.Outcome;
    ASSERT_EQ(C.Message.Content.size(), 2u);
    EXPECT_TRUE(std::holds_alternative<ToolCall>(C.Message.Content[0].Content));
    EXPECT_EQ(textAt(C, 1), "Hello");
    EXPECT_EQ(C.Finish.Case, FinishReason::Kind::ToolCalls);
    // The call_id tells two calls without an id apart.
    const auto call = [](std::string_view Id) {
      return R"({"type":"function_call","name":"f","arguments":"{}","call_id":")" +
             std::string(Id) + R"("})";
    };
    const auto Calls =
        reply(itemEvent("done", 0, call("call_b")) +
              completed("[" + call("call_a") + "," + call("call_b") + "]"));
    ASSERT_TRUE(Calls.Outcome && *Calls.Outcome);
    ASSERT_EQ(toolCallCount(**Calls.Outcome), 2u);
    EXPECT_EQ(toolCall(**Calls.Outcome, 0)->Id, "call_a");
    EXPECT_EQ(toolCall(**Calls.Outcome, 1)->Id, "call_b");
  }

  // 14. An unknown item_id opens a new item.
  {
    const auto delta = [](std::string_view Id, std::string_view Text) {
      return frame(R"({"type":"response.output_text.delta","item_id":")" +
                   std::string(Id) + R"(","delta":")" + std::string(Text) +
                   R"("})");
    };
    const auto done = [&](std::string_view Id, std::string_view Text) {
      return frame(R"({"type":"response.output_item.done","item":)" +
                   message(Id, Text) + "}");
    };
    const auto R =
        reply(delta("a", "A") + delta("b", "B") + delta("a", "1") +
              done("a", "A1") + done("b", "B") + done("c", "C") + completed());
    EXPECT_EQ(textChunks(R), (std::vector<std::string>{"A", "B", "1", "C"}));
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    ASSERT_EQ((*R.Outcome)->Message.Content.size(), 3u);
    EXPECT_EQ(textAt(**R.Outcome, 0), "A1");
    EXPECT_EQ(textAt(**R.Outcome, 1), "B");
    EXPECT_EQ(textAt(**R.Outcome, 2), "C");
  }

  // 15. The second item comes after the first and before the next index.
  {
    const auto R = reply(
        itemEvent("done", 1, message("m2", "end")) +
        itemEvent("added", 0, R"({"type":"message","id":"m1"})") +
        deltaEvent("output_text.delta", 0, "Hello") +
        itemEvent("done", 0, message("m1", "Hello")) +
        itemEvent(
            "added", 0,
            R"({"type":"function_call","id":"f1","call_id":"call_1","name":"f"})") +
        deltaEvent("function_call_arguments.delta", 0, "{}") +
        itemEvent("done", 0, Called) + completed());
    EXPECT_EQ(textChunks(R), (std::vector<std::string>{"end", "Hello"}));
    EXPECT_EQ(R.Chunks.size(), 4u);
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    const Completion &C = **R.Outcome;
    ASSERT_EQ(C.Message.Content.size(), 3u);
    EXPECT_EQ(textAt(C, 0), "Hello");
    EXPECT_TRUE(std::holds_alternative<ToolCall>(C.Message.Content[1].Content));
    EXPECT_EQ(textAt(C, 2), "end");
  }

  // 16. Only the first final form counts, and the terminal event fills a gap.
  {
    const auto R =
        reply(itemEvent("added", 0, R"({"type":"reasoning","id":"m1"})") +
              itemEvent("done", 0, message("m1", "changed")) +
              itemEvent("done", 1, message("m2", "once")) +
              itemEvent("done", 1, message("m2", "twice")) +
              deltaEvent("output_text.delta", 1, "late") +
              completed("[" + message("m1", "changed") + "," +
                        message("m2", "once") + "]"));
    EXPECT_EQ(textChunks(R), (std::vector<std::string>{"once", "changed"}));
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    ASSERT_EQ((*R.Outcome)->Message.Content.size(), 2u);
    EXPECT_EQ(textAt(**R.Outcome, 0), "changed");
    EXPECT_EQ(textAt(**R.Outcome, 1), "once");
  }

  // 17. It closes the open item, which keeps its call id and index.
  {
    const auto Last = message("b", "Hello");
    const std::string LastCall =
        R"({"type":"function_call","id":"g","call_id":"call_9","name":"f","arguments":"{}"})";
    const auto R = reply(
        itemEvent("added", 0, R"({"type":"message","id":"a"})") +
        deltaEvent("output_text.delta", 0, "Hello") +
        itemEvent("done", 0, Last) + itemEvent("done", 0, Last) +
        itemEvent(
            "added", 1,
            R"({"type":"function_call","id":"f","call_id":"call_1","name":"f"})") +
        deltaEvent("function_call_arguments.delta", 1, "{}") +
        itemEvent("done", 1, LastCall) +
        completed("[" + Last + "," + LastCall + "]"));
    EXPECT_EQ(textChunks(R), std::vector<std::string>{"Hello"});
    EXPECT_EQ(R.Chunks.size(), 3u);
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    const Completion &C = **R.Outcome;
    ASSERT_EQ(C.Message.Content.size(), 2u);
    EXPECT_EQ(textAt(C, 0), "Hello");
    ASSERT_EQ(toolCallCount(C), 1u);
    EXPECT_EQ(toolCall(C, 0)->Id, "call_1");
    EXPECT_EQ(toolCall(C, 0)->Arguments.Value, "{}");
    // A closed item, or one of another kind, stays as it is.
    const auto Two =
        reply(itemEvent("added", 0, R"({"type":"message","id":"a"})") +
              deltaEvent("output_text.delta", 0, "Hello") +
              itemEvent("done", 0, LastCall) +
              itemEvent("done", 0, message("a", "Hello")) +
              itemEvent("done", 0, message("c", "Bye")) + completed());
    EXPECT_EQ(textChunks(Two), (std::vector<std::string>{"Hello", "Bye"}));
    ASSERT_TRUE(Two.Outcome && *Two.Outcome);
    EXPECT_EQ((*Two.Outcome)->Message.Content.size(), 3u);
  }

  // 18. The streamed text stays.
  for (const std::string Content :
       {"[]", R"([{"type":"output_text","text":""}])"}) {
    const auto Item =
        R"({"type":"message","id":"a","content":)" + Content + "}";
    for (const auto &End : {itemEvent("done", 0, Item) + completed(),
                            completed("[" + Item + "]")}) {
      for (const bool Refused : {false, true}) {
        const auto R =
            reply(deltaEvent(Refused ? "refusal.delta" : "output_text.delta", 0,
                             "Hello") +
                  End);
        ASSERT_TRUE(R.Outcome && *R.Outcome);
        const auto &Parts = (*R.Outcome)->Message.Content;
        ASSERT_EQ(Parts.size(), 1u) << End;
        if (Refused) {
          EXPECT_TRUE(std::holds_alternative<Refusal>(Parts[0].Content));
        } else {
          EXPECT_EQ(textAt(**R.Outcome, 0), "Hello");
        }
      }
    }
  }
}

TEST(AgentResponsesTest, StreamTools) {
  // Test decoding tool calls.
  // 1. A function call.
  // 2. A custom call.
  // 3. Two calls with mixed deltas.
  // 4. Empty arguments.
  // 5. Only the final item.
  // 6. A call cut off at the token limit.
  // 7. Final arguments that differ from the deltas.
  // 8. Too many calls.
  // 9. A custom call without a status at the token limit.
  // 10. A terminal event that names a call in another way.
  // 11. A name that comes only in the final item.

  constexpr std::string_view Opened =
      R"({"type":"function_call","id":"fc_1","call_id":"call_1","name":"weather","arguments":"","status":"in_progress"})";
  constexpr std::string_view Final =
      R"({"type":"function_call","id":"fc_1","call_id":"call_1","name":"weather","arguments":"{\"city\":\"Paris\"}","status":"completed"})";
  constexpr std::string_view Note =
      R"({"type":"custom_tool_call","id":"ctc_1","call_id":"call_2","name":"note","input":"","status":"in_progress"})";
  constexpr std::string_view NoteFinal =
      R"({"type":"custom_tool_call","id":"ctc_1","call_id":"call_2","name":"note","input":"hello","status":"completed"})";
  const auto delta = [](const Replay &R, size_t Index) {
    const auto *D = Index < R.Chunks.size()
                        ? std::get_if<ToolCallDelta>(&R.Chunks[Index].Delta)
                        : nullptr;
    EXPECT_TRUE(D) << Index;
    return D ? *D : ToolCallDelta{};
  };

  // 1. The first chunk has the id and the name, and the rest has arguments.
  {
    const auto R =
        reply(itemEvent("added", 0, Opened) +
              deltaEvent("function_call_arguments.delta", 0, R"({"city":)") +
              deltaEvent("function_call_arguments.delta", 0, R"("Paris"})") +
              itemEvent("done", 0, Final) +
              completed("[" + std::string(Final) + "]"));
    ASSERT_EQ(R.Chunks.size(), 3u);
    EXPECT_EQ(delta(R, 0).Id, "call_1");
    EXPECT_EQ(delta(R, 0).Name, "weather");
    EXPECT_EQ(delta(R, 0).ArgumentsDelta, "");
    EXPECT_FALSE(delta(R, 1).Id);
    EXPECT_EQ(delta(R, 1).ArgumentsDelta, R"({"city":)");
    EXPECT_EQ(delta(R, 2).ArgumentsDelta, R"("Paris"})");
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    const Completion &C = **R.Outcome;
    ASSERT_EQ(toolCallCount(C), 1u);
    EXPECT_EQ(toolCall(C, 0)->Id, "call_1");
    EXPECT_EQ(toolCall(C, 0)->Name, "weather");
    EXPECT_FALSE(toolCall(C, 0)->Arguments.IsText);
    EXPECT_EQ(toolCall(C, 0)->Arguments.Value, R"({"city":"Paris"})");
    EXPECT_EQ(C.Finish.Case, FinishReason::Kind::ToolCalls);
  }

  // 2. The input of a custom call is raw text.
  {
    const auto R =
        reply(itemEvent("added", 0, Note) +
              deltaEvent("custom_tool_call_input.delta", 0, "hello") +
              itemEvent("done", 0, NoteFinal) + completed());
    ASSERT_EQ(R.Chunks.size(), 2u);
    EXPECT_EQ(delta(R, 0).Id, "call_2");
    EXPECT_EQ(delta(R, 1).ArgumentsDelta, "hello");
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    const Completion &C = **R.Outcome;
    ASSERT_EQ(toolCallCount(C), 1u);
    EXPECT_TRUE(toolCall(C, 0)->Arguments.IsText);
    EXPECT_EQ(toolCall(C, 0)->Arguments.Value, "hello");
    EXPECT_EQ(C.Finish.Case, FinishReason::Kind::ToolCalls);
    EXPECT_TRUE(C.Adaptations.empty());
  }

  // 3. The chunk index counts the calls only.
  {
    const auto R = reply(
        deltaEvent("output_text.delta", 0, "wait") +
        itemEvent("added", 1, Opened) + itemEvent("added", 2, Note) +
        deltaEvent("custom_tool_call_input.delta", 2, "hello") +
        deltaEvent("function_call_arguments.delta", 1, R"({"city":"Paris"})") +
        itemEvent("done", 2, NoteFinal) + itemEvent("done", 1, Final) +
        completed());
    ASSERT_EQ(R.Chunks.size(), 5u);
    EXPECT_EQ(delta(R, 1).Index, 0u);
    EXPECT_EQ(delta(R, 2).Index, 1u);
    EXPECT_EQ(delta(R, 3).Index, 1u);
    EXPECT_EQ(delta(R, 4).Index, 0u);
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    const Completion &C = **R.Outcome;
    ASSERT_EQ(C.Message.Content.size(), 3u);
    EXPECT_EQ(textAt(C, 0), "wait");
    ASSERT_EQ(toolCallCount(C), 2u);
    EXPECT_EQ(toolCall(C, 0)->Id, "call_1");
    EXPECT_EQ(toolCall(C, 1)->Id, "call_2");
  }

  // 4. A function without arguments gets {}, and a custom call empty text.
  {
    const auto R = reply(
        itemEvent("added", 0, Opened) +
        itemEvent(
            "done", 0,
            R"({"type":"function_call","call_id":"call_1","name":"weather","arguments":""})") +
        itemEvent(
            "done", 1,
            R"({"type":"custom_tool_call","call_id":"call_2","name":"note","input":""})") +
        completed());
    EXPECT_EQ(R.Chunks.size(), 2u);
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    const Completion &C = **R.Outcome;
    ASSERT_EQ(toolCallCount(C), 2u);
    EXPECT_EQ(toolCall(C, 0)->Arguments.Value, "{}");
    EXPECT_TRUE(toolCall(C, 1)->Arguments.IsText);
    EXPECT_EQ(toolCall(C, 1)->Arguments.Value, "");
  }

  // 5. One chunk has the id, the name and the arguments.
  for (const auto &Sse : {itemEvent("done", 0, Final) + completed(),
                          completed("[" + std::string(Final) + "]")}) {
    const auto R = reply(Sse);
    ASSERT_EQ(R.Chunks.size(), 1u);
    EXPECT_EQ(delta(R, 0).Id, "call_1");
    EXPECT_EQ(delta(R, 0).Name, "weather");
    EXPECT_EQ(delta(R, 0).ArgumentsDelta, R"({"city":"Paris"})");
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    EXPECT_EQ(toolCallCount(**R.Outcome), 1u);
  }

  // 6. An unfinished call is dropped, and an earlier call stays.
  {
    const auto Begin = itemEvent("done", 0, Final);
    const std::string Cut =
        R"({"type":"custom_tool_call","id":"ctc_1","call_id":"call_2","name":"note","input":"he","status":"incomplete"})";
    for (const auto &Sse :
         {Begin + itemEvent("added", 1, Opened) +
              deltaEvent("function_call_arguments.delta", 1, R"({"ci)"),
          Begin + itemEvent("added", 1, Opened),
          Begin + itemEvent("added", 1, Note) +
              deltaEvent("custom_tool_call_input.delta", 1, "he"),
          Begin + itemEvent("added", 1, Note) + itemEvent("done", 1, Cut)}) {
      const auto R = reply(Sse + incomplete("max_output_tokens"));
      ASSERT_TRUE(R.Outcome && *R.Outcome) << Sse;
      const Completion &C = **R.Outcome;
      EXPECT_EQ(C.Finish.Case, FinishReason::Kind::MaxTokens);
      ASSERT_EQ(toolCallCount(C), 1u) << Sse;
      EXPECT_EQ(toolCall(C, 0)->Id, "call_1");
      ASSERT_EQ(C.Adaptations.size(), 1u) << Sse;
      EXPECT_TRUE(findPart(C.Adaptations, Adaptation::Kind::PartDropped,
                           PartKind::ToolUse));
    }
  }

  // 7. The call has the final arguments, and no extra chunk goes out.
  {
    const auto R = reply(itemEvent("added", 0, Opened) +
                         deltaEvent("function_call_arguments.delta", 0, "{}") +
                         itemEvent("done", 0, Final) + completed());
    EXPECT_EQ(R.Chunks.size(), 2u);
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    ASSERT_EQ(toolCallCount(**R.Outcome), 1u);
    EXPECT_EQ(toolCall(**R.Outcome, 0)->Arguments.Value, R"({"city":"Paris"})");
  }

  // 8. A reply with 129 calls is refused.
  {
    std::string Sse;
    for (uint32_t I = 0; I <= MaxReplyToolCalls; ++I) {
      Sse += itemEvent("added", I, Opened);
    }
    const auto R = reply(Sse);
    ASSERT_TRUE(R.EventError);
    EXPECT_EQ(R.EventError->Text, "the reply is larger than the host limit");
  }

  // 9. Only a completed status keeps the last custom call.
  {
    const std::string Half =
        R"({"type":"custom_tool_call","id":"ctc_1","call_id":"call_2","name":"note","input":"half inp")";
    const auto Begin =
        itemEvent("added", 0, Note) +
        deltaEvent("custom_tool_call_input.delta", 0, "half inp");
    const auto R = reply(Begin + itemEvent("done", 0, Half + "}") +
                         incomplete("max_output_tokens"));
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    EXPECT_EQ(toolCallCount(**R.Outcome), 0u);
    EXPECT_EQ((*R.Outcome)->Finish.Case, FinishReason::Kind::MaxTokens);
    EXPECT_TRUE(findPart((*R.Outcome)->Adaptations,
                         Adaptation::Kind::PartDropped, PartKind::ToolUse));
    for (const auto &Sse :
         {Begin + itemEvent("done", 0, Half + R"(,"status":"completed"})") +
              incomplete("max_output_tokens"),
          Begin + itemEvent("done", 0, Half + "}") + completed()}) {
      const auto Kept = reply(Sse);
      ASSERT_TRUE(Kept.Outcome && *Kept.Outcome);
      EXPECT_EQ(toolCallCount(**Kept.Outcome), 1u);
      EXPECT_TRUE((*Kept.Outcome)->Adaptations.empty());
    }
  }

  // 10. The same call comes once, with the id that the agent saw first.
  {
    const auto call = [](std::string_view Id, std::string_view CallId,
                         std::string_view Arguments, bool Custom = false) {
      JsonWriter W;
      W.beginObject().key("type");
      W.string(Custom ? "custom_tool_call" : "function_call");
      if (!Id.empty()) {
        W.key("id").string(Id);
      }
      if (!CallId.empty()) {
        W.key("call_id").string(CallId);
      }
      W.key("name").string("f").key(Custom ? "input" : "arguments");
      W.string(Arguments).endObject();
      return W.take();
    };
    const auto ids = [](const Replay &R) {
      std::vector<std::string> Out;
      EXPECT_TRUE(R.Outcome && *R.Outcome);
      if (R.Outcome && *R.Outcome) {
        for (size_t I = 0; I < toolCallCount(**R.Outcome); ++I) {
          Out.push_back(toolCall(**R.Outcome, I)->Id);
        }
      }
      return Out;
    };
    const std::vector<std::string> One{"c1"}, Two{"c1", "c2"};
    for (const bool Custom : {false, true}) {
      const auto R =
          reply(itemEvent("added", 0, call("a", "c1", "", Custom)) +
                deltaEvent(Custom ? "custom_tool_call_input.delta"
                                  : "function_call_arguments.delta",
                           0, R"({"x":1})") +
                itemEvent("done", 0, call("a", "c1", R"({"x":1})", Custom)) +
                completed("[" + call("z", "c9", R"({"x":1})", Custom) + "]"));
      EXPECT_EQ(R.Chunks.size(), 2u);
      EXPECT_EQ(ids(R), One);
    }
    const auto Unnamed = reply(itemEvent("added", 0, call("a", "", "")) +
                               itemEvent("done", 0, call("a", "c1", "{}")) +
                               completed("[" + call("", "c1", "{}") + "]"));
    EXPECT_EQ(Unnamed.Chunks.size(), 2u);
    ASSERT_EQ(ids(Unnamed).size(), 1u);
    EXPECT_EQ(ids(Unnamed)[0], delta(Unnamed, 0).Id);
    const auto Open = reply(itemEvent("added", 0, call("a", "c1", "")) +
                            completed("[" + call("z", "c9", "{}") + "]"));
    EXPECT_EQ(Open.Chunks.size(), 2u);
    EXPECT_EQ(ids(Open), One);
    // The spaces in the arguments do not matter, and empty means {}.
    const auto Same = reply(itemEvent("done", 0, call("a", "c1", "{ }")) +
                            itemEvent("done", 1, call("b", "c2", "")) +
                            completed("[" + call("y", "c8", "{}") + "," +
                                      call("z", "c9", "{}") + "]"));
    EXPECT_EQ(Same.Chunks.size(), 2u);
    EXPECT_EQ(ids(Same), Two);
    // Other arguments or another kind make another call, listed first.
    const std::vector<std::string> NewFirst{"c2", "c1"};
    for (const auto &Listed :
         {call("z", "c2", R"({"x":2})"), call("z", "c2", R"({"x":1})", true)}) {
      const auto R = reply(itemEvent("done", 0, call("a", "c1", R"({"x":1})")) +
                           completed("[" + Listed + "]"));
      EXPECT_EQ(R.Chunks.size(), 2u);
      EXPECT_EQ(ids(R), NewFirst);
    }
    auto Renamed = call("z", "c2", "{}");
    Renamed.replace(Renamed.find(R"("f")"), 3, R"("g")");
    EXPECT_EQ(ids(reply(itemEvent("done", 0, call("a", "c1", "{}")) +
                        completed("[" + Renamed + "]"))),
              NewFirst);
  }

  // 11. The last chunk has the name, cleaned of the key.
  for (const bool Streamed : {false, true}) {
    const auto R = reply(
        itemEvent(
            "added", 0,
            R"({"type":"function_call","id":"fc_1","call_id":"call_1"})") +
        (Streamed ? deltaEvent("function_call_arguments.delta", 0, "{}") : "") +
        itemEvent(
            "done", 0,
            R"({"type":"function_call","id":"fc_1","call_id":"call_1","name":"f-sk-test-123","arguments":"{}"})") +
        completed());
    ASSERT_EQ(R.Chunks.size(), Streamed ? 3u : 2u);
    const auto Last = delta(R, R.Chunks.size() - 1);
    EXPECT_FALSE(Last.Id);
    EXPECT_EQ(Last.Name, "f-[key]");
    EXPECT_EQ(Last.ArgumentsDelta, Streamed ? "" : "{}");
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    ASSERT_EQ(toolCallCount(**R.Outcome), 1u);
    EXPECT_EQ(toolCall(**R.Outcome, 0)->Name, "f-[key]");
  }
  // The terminal event can give it with other ids.
  {
    const auto R = reply(
        itemEvent(
            "added", 0,
            R"({"type":"function_call","id":"fc_1","call_id":"call_1"})") +
        completed(
            R"([{"type":"function_call","id":"fc_9","call_id":"call_9","name":"f","arguments":"{}"}])"));
    EXPECT_EQ(R.Chunks.size(), 2u);
    const auto Last = delta(R, 1);
    EXPECT_FALSE(Last.Id);
    EXPECT_EQ(Last.Name, "f");
    EXPECT_EQ(Last.ArgumentsDelta, "{}");
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    ASSERT_EQ(toolCallCount(**R.Outcome), 1u);
    EXPECT_EQ(toolCall(**R.Outcome, 0)->Id, "call_1");
    EXPECT_EQ(toolCall(**R.Outcome, 0)->Name, "f");
  }
  // A streamed call with the listed name goes first, closed or open.
  for (const bool Closed : {true, false}) {
    SCOPED_TRACE(Closed);
    const auto R = reply(
        itemEvent("added", 0,
                  R"({"type":"function_call","id":"n1","call_id":"c1"})") +
        itemEvent(
            "added", 1,
            R"({"type":"function_call","id":"f2","call_id":"c2","name":"f"})") +
        (Closed
             ? itemEvent(
                   "done", 1,
                   R"({"type":"function_call","id":"f2","call_id":"c2","name":"f","arguments":"{\"a\":1}"})")
             : deltaEvent("function_call_arguments.delta", 1, R"({"a":1})")) +
        completed(
            R"([{"type":"function_call","id":"n2","call_id":"k2","name":"f","arguments":"{\"a\":1}"}])"));
    EXPECT_EQ(R.Chunks.size(), 3u);
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    ASSERT_EQ(toolCallCount(**R.Outcome), 1u);
    EXPECT_EQ(toolCall(**R.Outcome, 0)->Id, "c2");
    EXPECT_EQ(toolCall(**R.Outcome, 0)->Name, "f");
    EXPECT_EQ(toolCall(**R.Outcome, 0)->Arguments.Value, R"({"a":1})");
  }
}

TEST(AgentResponsesTest, StreamReasoning) {
  // Test decoding reasoning items.
  // 1. A summary and encrypted content.
  // 2. Encrypted content only, sent back in the next request.
  // 3. A summary only.
  // 4. Neither of them, and raw reasoning text.
  // 5. An unfinished item.
  // 6. A summary that comes only in the final item.
  // 7. The frames count for the byte limit.
  // 8. A summary list with junk, and one that is too long.
  // 9. An item that holds the key.
  // 10. A final item whose summary has no text.

  const auto Model = openModel("gpt-6-luna");
  constexpr std::string_view Item =
      R"({"id":"rs_1","type":"reasoning","summary":[{"type":"summary_text","text":"One."},{"type":"summary_text","text":"Two."}],"encrypted_content":"abc+/="})";
  const auto summary = [](uint32_t Index, std::string_view Text) {
    return frame(
        R"({"type":"response.reasoning_summary_text.delta","item_id":"rs_1","output_index":0,"summary_index":)" +
        std::to_string(Index) + R"(,"delta":")" + std::string(Text) + R"("})");
  };
  const auto thoughts = [](const Replay &R) {
    std::vector<std::string> Out;
    for (const auto &C : R.Chunks) {
      if (const auto *T = std::get_if<ReasoningText>(&C.Delta)) {
        Out.push_back(T->Text);
      }
    }
    return Out;
  };
  const auto opened = itemEvent(
      "added", 0,
      R"({"id":"rs_1","type":"reasoning","summary":[],"encrypted_content":"ab"})");

  // 1. The frame opens to the item that the server sent.
  {
    const auto R = reply(opened + summary(0, "One") + summary(0, ".") +
                         summary(1, "Two.") + itemEvent("done", 0, Item) +
                         completed("[" + std::string(Item) + "]"));
    EXPECT_EQ(thoughts(R), (std::vector<std::string>{"One", ".", "Two."}));
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    ASSERT_EQ((*R.Outcome)->Message.Content.size(), 1u);
    const auto &Part = (*R.Outcome)->Message.Content[0];
    const auto *Thought = std::get_if<Reasoning>(&Part.Content);
    ASSERT_TRUE(Thought);
    EXPECT_EQ(Thought->Summary, (std::vector<std::string>{"One.", "Two."}));
    ASSERT_TRUE(Part.Opaque);
    EXPECT_EQ(openResponsesFrame(*Model, *Part.Opaque), Item);
  }

  // 2. The part has no summary, and the item goes back unchanged.
  {
    const auto R =
        reply(opened + itemEvent("done", 0, ReasoningBlock) +
              deltaEvent("output_text.delta", 1, "ok") + completed());
    EXPECT_EQ(R.Chunks.size(), 1u);
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    const auto &Parts = (*R.Outcome)->Message.Content;
    ASSERT_EQ(Parts.size(), 2u);
    const auto *Thought = std::get_if<Reasoning>(&Parts[0].Content);
    ASSERT_TRUE(Thought);
    EXPECT_TRUE(Thought->Summary.empty());
    const auto P = run(Model, turn(Parts));
    ASSERT_TRUE(P.Body);
    ASSERT_EQ(count(P.input()), 3u);
    EXPECT_EQ(minify(at(P.input(), 1)), ReasoningBlock);
    EXPECT_TRUE(P.Request->Adaptations.empty());
  }

  // 3. Without encrypted content there is no frame.
  {
    const auto R = reply(
        summary(0, "One.") +
        itemEvent(
            "done", 0,
            R"({"id":"rs_1","type":"reasoning","summary":[{"type":"summary_text","text":"One."}],"encrypted_content":null})") +
        completed());
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    ASSERT_EQ((*R.Outcome)->Message.Content.size(), 1u);
    EXPECT_FALSE((*R.Outcome)->Message.Content[0].Opaque);
  }

  // 4. The item gives no part, and raw reasoning is ignored.
  {
    const auto R = reply(
        deltaEvent("reasoning_text.delta", 0, "raw") +
        itemEvent(
            "done", 0,
            R"({"id":"rs_1","type":"reasoning","summary":[],"content":[{"type":"reasoning_text","text":"raw"}]})") +
        completed());
    EXPECT_TRUE(R.Chunks.empty());
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    EXPECT_TRUE((*R.Outcome)->Message.Content.empty());
  }

  // 5. Encrypted content that may be incomplete is not kept.
  for (const auto &Sse :
       {opened, opened + itemEvent("done", 0,
                                   R"({"id":"rs_1","type":"reasoning",)"
                                   R"("summary":[],"encrypted_content":"ab",)"
                                   R"("status":"incomplete"})")}) {
    const auto R = reply(Sse + incomplete("max_output_tokens"));
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    EXPECT_TRUE((*R.Outcome)->Message.Content.empty());
  }

  // 6. The summary texts go out as one chunk.
  {
    const auto R = reply(itemEvent("done", 0, Item) + completed());
    EXPECT_EQ(thoughts(R), std::vector<std::string>{"One.Two."});
  }

  // 7. Eight items of 9 MiB are over the limit.
  {
    const std::string Large(9 * 1024 * 1024, 'a');
    std::string Sse;
    for (uint32_t I = 0; I < 8; ++I) {
      Sse += itemEvent(
          "done", I,
          R"({"type":"reasoning","summary":[],"encrypted_content":")" + Large +
              R"("})");
    }
    const auto R = reply(Sse);
    ASSERT_TRUE(R.EventError);
    EXPECT_EQ(R.EventError->Text, "the reply is larger than the host limit");
  }

  // 8. Only objects with a text count.
  {
    std::string Junk = "0", Texts = R"({"text":"a"})";
    for (size_t I = 0; I < MaxReplyParts; ++I) {
      Junk += ",0";
      Texts += R"(,{"text":"a"})";
    }
    const auto item = [](const std::string &List) {
      return itemEvent("done", 0,
                       R"({"type":"reasoning","summary":[)" + List + "]}");
    };
    const auto R = reply(item(Junk + R"(,{"text":"a"})") + completed());
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    ASSERT_EQ((*R.Outcome)->Message.Content.size(), 1u);
    const auto Long = reply(item(Texts));
    ASSERT_TRUE(Long.EventError);
    EXPECT_EQ(Long.EventError->Text, "the reply is larger than the host limit");
  }

  // 9. No frame is kept for it.
  {
    const auto R = reply(
        itemEvent(
            "done", 0,
            R"({"type":"reasoning","summary":[{"type":"summary_text","text":"One."}],"encrypted_content":"ab-sk-test-123"})") +
        completed());
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    ASSERT_EQ((*R.Outcome)->Message.Content.size(), 1u);
    EXPECT_FALSE((*R.Outcome)->Message.Content[0].Opaque);
  }

  // 10. The streamed summary stays, and the frame is kept.
  for (const std::string Summary :
       {"[]", R"([{"type":"summary_text","text":""}])"}) {
    const auto Bare = R"({"id":"rs_1","type":"reasoning","summary":)" +
                      Summary + R"(,"encrypted_content":"abc"})";
    for (const auto &End : {itemEvent("done", 0, Bare) + completed(),
                            completed("[" + Bare + "]")}) {
      const auto R = reply(summary(0, "One.") + summary(1, "Two.") + End);
      EXPECT_EQ(thoughts(R), (std::vector<std::string>{"One.", "Two."}));
      ASSERT_TRUE(R.Outcome && *R.Outcome);
      EXPECT_EQ((*R.Outcome)->Message.Content.size(), 1u) << End;
      for (const auto &Part : (*R.Outcome)->Message.Content) {
        const auto *Thought = std::get_if<Reasoning>(&Part.Content);
        ASSERT_TRUE(Thought);
        EXPECT_EQ(Thought->Summary, (std::vector<std::string>{"One.", "Two."}))
            << End;
        EXPECT_TRUE(Part.Opaque);
      }
    }
  }
}

TEST(AgentResponsesTest, StreamErrors) {
  // Test the other ends of a reply.
  // 1. The reasons of an incomplete reply.
  // 2. A body that is cut off.
  // 3. An invalid event.
  // 4. A failed response.
  // 5. The shapes of an error event.
  // 6. A key in the texts of the provider.

  // 1. An unknown reason keeps its name.
  for (const auto &[Reason, Case, Other] :
       {std::tuple{"max_output_tokens"sv, FinishReason::Kind::MaxTokens, ""sv},
        std::tuple{"content_filter"sv, FinishReason::Kind::ContentFilter, ""sv},
        std::tuple{"new_reason"sv, FinishReason::Kind::Other,
                   "new_reason"sv}}) {
    const auto R =
        reply(deltaEvent("output_text.delta", 0, "part") + incomplete(Reason));
    EXPECT_TRUE(R.Done);
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    EXPECT_EQ((*R.Outcome)->Finish.Case, Case) << Reason;
    EXPECT_EQ((*R.Outcome)->Finish.Other, Other);
    EXPECT_EQ(textAt(**R.Outcome, 0), "part");
  }

  // 2. Without a terminal event the reply is cut off, [DONE] or not.
  for (const bool Clean : {false, true}) {
    const auto R = reply(
        deltaEvent("output_text.delta", 0, "part") + "data: [DONE]\n\n", Clean);
    EXPECT_FALSE(R.Done);
    EXPECT_EQ(R.Chunks.size(), 1u);
    ASSERT_TRUE(R.Outcome);
    ASSERT_FALSE(*R.Outcome);
    EXPECT_EQ(R.Outcome->error().Case,
              GenerationError::Kind::TemporarilyUnavailable);
  }

  // 3. An event that is not a JSON object is an error.
  for (const auto *Data : {"{\"type\":", "[1]"}) {
    const auto R = reply(frame(Data));
    ASSERT_TRUE(R.EventError);
    EXPECT_EQ(R.EventError->Case, GenerationError::Kind::Other);
    EXPECT_EQ(R.EventError->Text, "the provider sent an invalid event");
  }

  // 4. The error comes from the response, if it has one.
  {
    const auto R = reply(frame(
        R"({"type":"response.failed","response":{"status":"failed","error":{"code":"rate_limit_exceeded","message":"Slow down"}}})"));
    ASSERT_TRUE(R.EventError);
    EXPECT_EQ(R.EventError->Case, GenerationError::Kind::RateLimited);
    EXPECT_EQ(R.EventError->Rate.Detail, "Slow down");
    const auto Bare =
        reply(frame(R"({"type":"response.failed","response":{"error":null}})"));
    ASSERT_TRUE(Bare.EventError);
    EXPECT_EQ(Bare.EventError->Case, GenerationError::Kind::Other);
    EXPECT_EQ(Bare.EventError->Text, "the provider reported an error");
  }

  // 5. The code and the message are at the top or in error, type or not.
  for (
      const auto *Data :
      {R"({"type":"error","code":"server_error","message":"Overloaded"})",
       R"({"type":"error","error":{"code":"server_error","message":"Overloaded"}})",
       R"({"error":{"code":"server_error","message":"Overloaded"}})"}) {
    const auto R = reply(frame(Data));
    ASSERT_TRUE(R.EventError) << Data;
    EXPECT_EQ(R.EventError->Case,
              GenerationError::Kind::TemporarilyUnavailable);
    EXPECT_EQ(R.EventError->Text, "Overloaded");
  }

  // 6. The key does not reach an error, a name or a finish reason.
  {
    const auto R = reply(
        frame(R"({"type":"error","message":"bad key sk-test-123 here"})"));
    ASSERT_TRUE(R.EventError);
    EXPECT_EQ(R.EventError->Text, "bad key [key] here");
    const auto Named = reply(
        frame(
            R"({"type":"response.created","response":{"model":"m-sk-test-123"}})") +
        itemEvent(
            "done", 0,
            R"({"type":"message","phase":"sk-test-123","content":[{"type":"output_text","text":"a"}]})") +
        incomplete("sk-test-123"));
    ASSERT_TRUE(Named.Outcome && *Named.Outcome);
    const Completion &C = **Named.Outcome;
    EXPECT_EQ(C.Model, "m-[key]");
    EXPECT_EQ(C.Finish.Other, "[key]");
    ASSERT_EQ(C.Message.Content.size(), 1u);
    ASSERT_TRUE(C.Message.Content[0].Opaque);
    EXPECT_EQ(C.Message.Content[0].Opaque->find(TestKey), std::string::npos);
  }
}

} // namespace
