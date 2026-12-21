// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "codecrig.h"
#include "core/http.h"
#include "core/jsonread.h"
#include "core/models.h"
#include "core/provider.h"

#include <cmath>
#include <cstdint>
#include <gtest/gtest.h>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace WasmEdge::Agent;
using namespace WasmEdge::Agent::CodecTest;
using namespace std::literals;

// A model with api=chat.
std::shared_ptr<const ModelHandle>
chatModel(std::string Model = "gpt-4o",
          std::optional<std::string> Url = std::nullopt, bool WithKey = true) {
  return openModel(std::move(Model), std::move(Url), WithKey, OpenAIApi::Chat);
}

std::string toolFrame(uint32_t Index, std::string_view Rest) {
  return frame(
      R"({"model":"gpt-4o","choices":[{"index":0,"delta":{"tool_calls":[{"index":)" +
      std::to_string(Index) + std::string(Rest) + "]}}]}");
}

std::string finishFrame(std::string_view Reason) {
  return frame(
      R"({"model":"gpt-4o","choices":[{"index":0,"delta":{},"finish_reason":")" +
      std::string(Reason) + R"("}]})");
}

bool validUtf8(std::string_view Text) {
  auto Doc = JsonDoc::parse("\"" + std::string(Text) + "\"");
  return static_cast<bool>(Doc);
}

TEST(AgentOpenAITest, Request) {
  // Test preparing an OpenAI chat completions request.
  // 1. The default endpoint with max-tokens and a key.
  // 2. A custom URL with no key.
  // 3. A tool message with an error result.
  // 4. A grammar tool.
  // 5. top-k and the refuse policy.
  // 6. An assistant reasoning part under the refuse policy.
  // 7. max-tokens 0 and a tool schema that is not an object.
  // 8. An image attachment in a tool result.
  // 9. Effort mapping.
  // 10. Labels are not sent.
  // 11. Sampling and effort traits by model.
  // 12. Tool choice and parallel tool calls with no tools.
  // 13. trace-parent.
  // 14. URL attachments and AllowUrl.
  // 15. Float options.
  // 16. The prompt cache key.
  // 17. max-tokens above the model maximum.
  // 18. A tool choice that names a function.
  // 19. logit_bias clamping.
  // 20. A request body over 32 MiB.
  // 21. Schemas that are not JSON objects.
  // 22. A PDF attachment.
  // 23. An empty system message and a user message with no part left.
  // 24. Tools with models that limit them in chat completions.

  // 1. A system and a user message with max-tokens on the default endpoint.
  {
    auto Codec = makeCodec(chatModel());
    ASSERT_TRUE(Codec);
    auto Request = hello();
    Request.Options.MaxTokens = 100;
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    EXPECT_EQ(header(P->Http, "Authorization"), "Bearer sk-test-123");
    EXPECT_EQ(header(P->Http, "Content-Type"), "application/json");
    EXPECT_EQ(header(P->Http, "Accept"), "text/event-stream");
    EXPECT_EQ(P->Http.Target.Path, "/v1/chat/completions");
    auto Doc = JsonDoc::parse(P->Http.Body);
    ASSERT_TRUE(Doc);
    auto Root = Doc->root();
    EXPECT_EQ(str(field(Root, "model")), "gpt-4o");
    EXPECT_EQ(getBool(Root, "stream"), true);
    EXPECT_EQ(getBool(field(Root, "stream_options"), "include_usage"), true);
    EXPECT_EQ(getU32(Root, "max_completion_tokens"), 100u);
    EXPECT_FALSE(hasField(Root, "max_tokens"));
    auto Messages = field(Root, "messages");
    ASSERT_EQ(count(Messages), 2u);
    EXPECT_EQ(getString(at(Messages, 0), "role"), "system"sv);
    EXPECT_EQ(getString(at(Messages, 0), "content"), "Be brief."sv);
    EXPECT_EQ(getString(at(Messages, 1), "role"), "user"sv);
    auto Parts = field(at(Messages, 1), "content");
    EXPECT_EQ(getString(at(Parts, 0), "type"), "text"sv);
    EXPECT_EQ(getString(at(Parts, 0), "text"), "Hi"sv);
    EXPECT_TRUE(P->Adaptations.empty());
  }

  // 2. A custom URL with no key sends max_tokens and no Authorization.
  {
    auto Codec = makeCodec(chatModel("gpt-4o", "http://127.0.0.1:1/v1", false));
    ASSERT_TRUE(Codec);
    auto Request = hello();
    Request.Options.MaxTokens = 100;
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    EXPECT_FALSE(header(P->Http, "Authorization"));
    auto Doc = JsonDoc::parse(P->Http.Body);
    ASSERT_TRUE(Doc);
    EXPECT_EQ(getU32(Doc->root(), "max_tokens"), 100u);
    EXPECT_FALSE(hasField(Doc->root(), "max_completion_tokens"));
  }

  // 3. A tool message with an error result.
  {
    auto Codec = makeCodec(chatModel());
    AssistantMessage Asst;
    Asst.Content.push_back(AssistantPart{
        ToolCall{"call_1", "run", {false, R"({"a": 1})"}}, std::nullopt, {}});
    ToolMessage Tool;
    Tool.Results.push_back(ToolResult{"call_1", {TextContent{"boom"}}, true});
    auto Request = chat({UserMessage{{TextContent{"go"}}, std::nullopt},
                         std::move(Asst), std::move(Tool)});
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    auto Doc = JsonDoc::parse(P->Http.Body);
    ASSERT_TRUE(Doc);
    auto Messages = field(Doc->root(), "messages");
    ASSERT_EQ(count(Messages), 3u);
    auto Call = at(field(at(Messages, 1), "tool_calls"), 0);
    EXPECT_EQ(getString(Call, "id"), "call_1"sv);
    EXPECT_EQ(getString(field(Call, "function"), "arguments"), R"({"a":1})"sv);
    EXPECT_EQ(getString(at(Messages, 2), "role"), "tool"sv);
    EXPECT_EQ(getString(at(Messages, 2), "tool_call_id"), "call_1"sv);
    EXPECT_EQ(getString(at(Messages, 2), "content"), "Error: boom"sv);
  }

  // 4. A grammar tool is offered as a function with one input property.
  {
    auto Codec = makeCodec(chatModel());
    auto Request = hello();
    ToolDef Tool;
    Tool.Name = "apply_patch";
    Tool.Description = "Apply a patch";
    Tool.Input = ToolDef::InputKind::Grammar;
    Tool.Rules = Grammar{Grammar::Syntax::Lark, "start: /.+/"};
    Request.Options.Tools.push_back(Tool);
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    EXPECT_EQ(P->FreeformTools.count("apply_patch"), 1u);
    ASSERT_TRUE(hasOption(P->Adaptations, Adaptation::Kind::OptionIgnored,
                          RequestOption::FreeformTools));
    EXPECT_EQ(P->Adaptations[0].Detail, "apply_patch");
    auto Doc = JsonDoc::parse(P->Http.Body);
    ASSERT_TRUE(Doc);
    auto Fn = field(at(field(Doc->root(), "tools"), 0), "function");
    EXPECT_EQ(getString(Fn, "name"), "apply_patch"sv);
    auto Params = field(Fn, "parameters");
    EXPECT_EQ(
        getString(field(field(Params, "properties"), "input"), "description"),
        "Text matching this lark grammar: start: /.+/"sv);
    EXPECT_EQ(str(at(field(Params, "required"), 0)), "input");
    EXPECT_EQ(getBool(Params, "additionalProperties"), false);
  }

  // 5. top-k is ignored, and the refuse policy turns that into an error.
  {
    auto Codec = makeCodec(chatModel());
    auto Request = hello();
    Request.Options.TopK = 5;
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    EXPECT_TRUE(hasOption(P->Adaptations, Adaptation::Kind::OptionIgnored,
                          RequestOption::TopK));
    Request.Options.RefuseUnrepresentable = true;
    auto Res = Codec->prepare(Request);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().Case, RequestError::Kind::Unrepresentable);
    EXPECT_TRUE(hasOption(Res.error().Adaptations,
                          Adaptation::Kind::OptionIgnored,
                          RequestOption::TopK));
  }

  // 6. An assistant reasoning part is dropped as unavoidable.
  {
    auto Codec = makeCodec(chatModel());
    AssistantMessage Asst;
    Asst.Content.push_back(
        AssistantPart{Reasoning{{"thought"}}, std::nullopt, {}});
    Asst.Content.push_back(AssistantPart{TextContent{"ok"}, std::nullopt, {}});
    auto Request =
        chat({UserMessage{{TextContent{"go"}}, std::nullopt}, std::move(Asst)});
    Request.Options.RefuseUnrepresentable = true;
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    const auto *A = findPart(P->Adaptations, Adaptation::Kind::PartDropped,
                             PartKind::Reasoning);
    ASSERT_TRUE(A);
    EXPECT_TRUE(A->Unavoidable);
    ASSERT_TRUE(A->Location);
    EXPECT_EQ(A->Location->MessageIndex, 1u);
    EXPECT_EQ(A->Location->PartIndex, 0u);
  }

  // 7. max-tokens 0 and a tool schema that is not an object.
  {
    auto Codec = makeCodec(chatModel());
    auto Request = hello();
    Request.Options.MaxTokens = 0;
    auto Res = Codec->prepare(Request);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().Case, RequestError::Kind::InvalidOptions);
    Request.Options.MaxTokens.reset();
    ToolDef Tool;
    Tool.Name = "lookup";
    Tool.Schema = "[]";
    Request.Options.Tools.push_back(Tool);
    Res = Codec->prepare(Request);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().Case, RequestError::Kind::InvalidOptions);
    EXPECT_NE(Res.error().Text.find("lookup"), std::string::npos);
  }

  // 8. An image attachment in a tool result is dropped at its location.
  {
    auto Codec = makeCodec(chatModel());
    Attachment Image;
    Image.MediaType = "image/png";
    Image.Bytes = {1, 2, 3};
    ToolMessage Tool;
    Tool.Results.push_back(ToolResult{"call_0", {TextContent{"a"}}, false});
    Tool.Results.push_back(
        ToolResult{"call_1", {TextContent{"b"}, Image}, false});
    AssistantMessage Asst;
    Asst.Content.push_back(AssistantPart{
        ToolCall{"call_0", "f", {false, "{}"}}, std::nullopt, {}});
    Asst.Content.push_back(AssistantPart{
        ToolCall{"call_1", "f", {false, "{}"}}, std::nullopt, {}});
    auto Request = chat({UserMessage{{TextContent{"go"}}, std::nullopt},
                         std::move(Asst), std::move(Tool)});
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    const auto *A = findPart(P->Adaptations, Adaptation::Kind::PartDropped,
                             PartKind::Attachment);
    ASSERT_TRUE(A);
    ASSERT_TRUE(A->Location);
    EXPECT_EQ(A->Location->MessageIndex, 2u);
    EXPECT_EQ(A->Location->PartIndex, 1u);
    EXPECT_EQ(A->Location->OutputIndex, 1u);
  }

  // 9. Effort xhigh clamps to high, and an unknown effort is ignored.
  {
    auto Codec = makeCodec(chatModel("gpt-5"));
    auto Request = hello();
    Request.Options.Effort = "xhigh";
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    auto Doc = JsonDoc::parse(P->Http.Body);
    ASSERT_TRUE(Doc);
    EXPECT_EQ(getString(Doc->root(), "reasoning_effort"), "high"sv);
    EXPECT_TRUE(hasOption(P->Adaptations, Adaptation::Kind::OptionClamped,
                          RequestOption::Effort));
    Request.Options.Effort = "pro";
    P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    EXPECT_TRUE(hasOption(P->Adaptations, Adaptation::Kind::OptionIgnored,
                          RequestOption::Effort));
    EXPECT_EQ(P->Http.Body.find("reasoning_effort"), std::string::npos);
  }

  // 10. Labels do not appear in the body.
  {
    auto Codec = makeCodec(chatModel());
    auto Request = hello();
    Request.Options.Meta.Labels = {{"tenant", "label-secret-value"}};
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    EXPECT_EQ(P->Http.Body.find("label-secret-value"), std::string::npos);
    EXPECT_EQ(P->Http.Body.find("tenant"), std::string::npos);
  }

  // 11. gpt-5 ignores temperature, and gpt-4o ignores effort.
  {
    auto Codec = makeCodec(chatModel("gpt-5"));
    auto Request = hello();
    Request.Options.Temperature = 0.5f;
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    EXPECT_EQ(P->Http.Body.find("temperature"), std::string::npos);
    EXPECT_TRUE(hasOption(P->Adaptations, Adaptation::Kind::OptionIgnored,
                          RequestOption::Temperature));
    auto Old = makeCodec(chatModel("gpt-4o"));
    auto Request2 = hello();
    Request2.Options.Effort = "low";
    P = prepare(*Old, Request2, Keep);
    ASSERT_TRUE(P);
    EXPECT_TRUE(hasOption(P->Adaptations, Adaptation::Kind::OptionIgnored,
                          RequestOption::Effort));
    EXPECT_EQ(P->Http.Body.find("reasoning_effort"), std::string::npos);
  }

  // 12. No tools sends neither tool_choice nor parallel_tool_calls.
  {
    auto Codec = makeCodec(chatModel());
    auto Request = hello();
    Request.Options.ParallelToolCalls = false;
    Request.Options.Choice = ToolChoice{ToolChoice::Kind::Required, ""};
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    EXPECT_EQ(P->Http.Body.find("tool_choice"), std::string::npos);
    EXPECT_EQ(P->Http.Body.find("parallel_tool_calls"), std::string::npos);
    EXPECT_TRUE(P->Adaptations.empty());
  }

  // 13. A valid trace-parent is sent, and one with CR LF is not.
  {
    auto Codec = makeCodec(chatModel());
    auto Request = hello();
    Request.Options.Meta.TraceParent =
        "00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01";
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    EXPECT_EQ(header(P->Http, "traceparent"),
              "00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01");
    Request.Options.Meta.TraceParent =
        "00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01\r\nX: y";
    P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    EXPECT_FALSE(header(P->Http, "traceparent"));
    EXPECT_TRUE(P->Adaptations.empty());
    EXPECT_TRUE(encodeRequest(P->Http));
  }

  // 14. URL attachments go out only when allowed and http or https.
  {
    auto Codec = makeCodec(chatModel());
    Attachment Image;
    Image.MediaType = "image/png";
    Image.Kind = Attachment::SourceKind::Url;
    Image.Ref = "https://example.com/a.png";
    Attachment Local = Image;
    Local.Ref = "file:///etc/passwd";
    auto Request = chat({UserMessage{{Image, Local}, std::nullopt}});
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    EXPECT_EQ(P->Http.Body.find("example.com"), std::string::npos);
    EXPECT_EQ(P->Adaptations.size(), 2u);
    Request.AllowUrl = [](std::string_view) { return true; };
    P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    auto Doc = JsonDoc::parse(P->Http.Body);
    ASSERT_TRUE(Doc);
    auto Parts = field(at(field(Doc->root(), "messages"), 0), "content");
    ASSERT_EQ(count(Parts), 1u);
    EXPECT_EQ(getString(at(Parts, 0), "type"), "image_url"sv);
    EXPECT_EQ(getString(field(at(Parts, 0), "image_url"), "url"),
              "https://example.com/a.png"sv);
    const auto *A = findPart(P->Adaptations, Adaptation::Kind::PartDropped,
                             PartKind::Attachment);
    ASSERT_TRUE(A);
    EXPECT_EQ(A->Location->PartIndex, 1u);
    EXPECT_EQ(P->Http.Body.find("file:"), std::string::npos);
  }

  // 15. A NaN temperature is refused, and 0.2f writes 0.2.
  {
    auto Codec = makeCodec(chatModel());
    auto Request = hello();
    Request.Options.Temperature = std::numeric_limits<float>::quiet_NaN();
    auto Res = Codec->prepare(Request);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().Case, RequestError::Kind::InvalidOptions);
    Request.Options.Temperature = 0.2f;
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    EXPECT_NE(P->Http.Body.find(R"("temperature":0.2})"), std::string::npos)
        << P->Http.Body;
  }

  // 16. A cache key gives a short hash that does not hold the scope.
  {
    auto Codec = makeCodec(chatModel());
    auto Request = hello();
    Request.CacheScope = "scope-secret";
    Request.Options.Meta.CacheKey = "conversation-1";
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    auto Doc = JsonDoc::parse(P->Http.Body);
    ASSERT_TRUE(Doc);
    auto Key = getString(Doc->root(), "prompt_cache_key");
    ASSERT_TRUE(Key);
    EXPECT_EQ(Key->size(), 32u);
    EXPECT_EQ(Key->find_first_not_of("0123456789abcdef"), std::string::npos);
    EXPECT_EQ(P->Http.Body.find("scope-secret"), std::string::npos);
    EXPECT_EQ(P->Http.Body.find("conversation-1"), std::string::npos);
  }

  // 17. max-tokens above the gpt-4o maximum is clamped.
  {
    auto Codec = makeCodec(chatModel());
    auto Request = hello();
    Request.Options.MaxTokens = 999999;
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    auto Doc = JsonDoc::parse(P->Http.Body);
    ASSERT_TRUE(Doc);
    EXPECT_EQ(getU32(Doc->root(), "max_completion_tokens"), 16384u);
    EXPECT_TRUE(hasOption(P->Adaptations, Adaptation::Kind::OptionClamped,
                          RequestOption::MaxTokens));
  }

  // 18. A specific tool choice names the function.
  {
    auto Codec = makeCodec(chatModel());
    auto Request = hello();
    ToolDef Tool;
    Tool.Name = "lookup";
    Tool.Schema = R"({"type": "object"})";
    Request.Options.Tools.push_back(Tool);
    Request.Options.Choice = ToolChoice{ToolChoice::Kind::Specific, "lookup"};
    Request.Options.ParallelToolCalls = false;
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    auto Doc = JsonDoc::parse(P->Http.Body);
    ASSERT_TRUE(Doc);
    auto Choice = field(Doc->root(), "tool_choice");
    EXPECT_EQ(getString(Choice, "type"), "function"sv);
    EXPECT_EQ(getString(field(Choice, "function"), "name"), "lookup"sv);
    EXPECT_EQ(getBool(Doc->root(), "parallel_tool_calls"), false);
    EXPECT_NE(P->Http.Body.find(R"("parameters":{"type":"object"})"),
              std::string::npos);
  }

  // 19. logit_bias values are clamped to -100..100.
  {
    auto Codec = makeCodec(chatModel());
    auto Request = hello();
    Request.Options.LogitBias = {{50256, -250.0f}, {7, 5.5f}};
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    EXPECT_NE(P->Http.Body.find(R"("logit_bias":{"50256":-100,"7":5.5})"),
              std::string::npos)
        << P->Http.Body;
    EXPECT_TRUE(hasOption(P->Adaptations, Adaptation::Kind::OptionClamped,
                          RequestOption::LogitBias));
  }

  // 20. A user text of 33 MiB gives too-large with the limit.
  {
    auto Codec = makeCodec(chatModel());
    auto Request = chat({UserMessage{
        {TextContent{std::string(33 * 1024 * 1024, 'a')}}, std::nullopt}});
    auto Res = Codec->prepare(Request);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().Case, RequestError::Kind::TooLarge);
    EXPECT_EQ(Res.error().Size.Limit, 33554432u);
    EXPECT_EQ(Res.error().Size.What, "request");
  }

  // 21. A response schema and a tool schema that are not objects.
  {
    auto Codec = makeCodec(chatModel());
    auto Request = hello();
    Request.Options.Format.Case = ResponseFormat2::Kind::JsonSchema;
    Request.Options.Format.Schema = "[1]";
    auto Res = Codec->prepare(Request);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().Case, RequestError::Kind::InvalidOptions);
    Request.Options.Format.Case = ResponseFormat2::Kind::Text;
    ToolDef Tool;
    Tool.Name = "lookup";
    Tool.Schema = "{not json";
    Request.Options.Tools.push_back(Tool);
    Res = Codec->prepare(Request);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().Case, RequestError::Kind::InvalidOptions);
  }

  // 22. A PDF attachment gives a file part with a data URL.
  {
    auto Codec = makeCodec(chatModel());
    Attachment Pdf;
    Pdf.MediaType = "application/pdf";
    Pdf.Bytes = {'%', 'P', 'D'};
    Pdf.DisplayName = "doc.pdf";
    auto Request = chat({UserMessage{{Pdf}, std::nullopt}});
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    auto Doc = JsonDoc::parse(P->Http.Body);
    ASSERT_TRUE(Doc);
    auto Part = at(field(at(field(Doc->root(), "messages"), 0), "content"), 0);
    EXPECT_EQ(getString(Part, "type"), "file"sv);
    auto File = field(Part, "file");
    EXPECT_EQ(getString(File, "filename"), "doc.pdf"sv);
    EXPECT_EQ(getString(File, "file_data"),
              "data:application/pdf;base64,JVBE"sv);
  }

  // 23. An empty system message and an all-dropped user message are skipped.
  {
    auto Codec = makeCodec(chatModel());
    Attachment Csv;
    Csv.MediaType = "text/csv";
    Csv.Bytes = {'a'};
    auto Request = chat({SystemMessage{""}, UserMessage{{Csv}, std::nullopt},
                         UserMessage{{TextContent{"Hi"}}, std::nullopt}});
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Codec, Request, Keep);
    ASSERT_TRUE(P);
    auto Doc = JsonDoc::parse(P->Http.Body);
    ASSERT_TRUE(Doc);
    auto Messages = field(Doc->root(), "messages");
    ASSERT_EQ(count(Messages), 1u);
    EXPECT_EQ(getString(at(Messages, 0), "role"), "user"sv);
    EXPECT_TRUE(findPart(P->Adaptations, Adaptation::Kind::PartDropped,
                         PartKind::Attachment));
  }

  // 24. gpt-6-luna gets the effort none with tools and keeps it without, and
  // gpt-6.1-terra refuses tools on the default endpoint only.
  {
    auto Luna = makeCodec(chatModel("gpt-6-luna"));
    ToolDef Tool;
    Tool.Name = "f";
    Tool.Schema = "{}";
    auto Request = hello();
    Request.Options.Effort = "high";
    std::optional<PreparedRequest> Keep;
    const auto *P = prepare(*Luna, Request, Keep);
    ASSERT_TRUE(P);
    auto Doc = JsonDoc::parse(P->Http.Body);
    ASSERT_TRUE(Doc);
    EXPECT_EQ(getString(Doc->root(), "reasoning_effort"), "high"sv);
    Request.Options.Tools.push_back(Tool);
    P = prepare(*Luna, Request, Keep);
    ASSERT_TRUE(P);
    Doc = JsonDoc::parse(P->Http.Body);
    ASSERT_TRUE(Doc);
    EXPECT_EQ(getString(Doc->root(), "reasoning_effort"), "none"sv);
    EXPECT_TRUE(hasOption(P->Adaptations, Adaptation::Kind::OptionClamped,
                          RequestOption::Effort));
    Request.Options.Effort.reset();
    P = prepare(*Luna, Request, Keep);
    ASSERT_TRUE(P);
    Doc = JsonDoc::parse(P->Http.Body);
    ASSERT_TRUE(Doc);
    EXPECT_EQ(getString(Doc->root(), "reasoning_effort"), "none"sv);
    EXPECT_TRUE(P->Adaptations.empty());

    auto Res = makeCodec(chatModel("gpt-6.1-terra"))->prepare(Request);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().Case, RequestError::Kind::InvalidOptions);
    auto Custom =
        makeCodec(chatModel("gpt-6.1-terra", "http://127.0.0.1:1/v1", false));
    EXPECT_TRUE(Custom->prepare(Request));

    Request.Options.Effort = "high";
    auto Official = makeCodec(chatModel("gpt-5.5"));
    P = prepare(*Official, Request, Keep);
    ASSERT_TRUE(P);
    Doc = JsonDoc::parse(P->Http.Body);
    ASSERT_TRUE(Doc);
    EXPECT_EQ(getString(Doc->root(), "reasoning_effort"), "none"sv);
    auto Router =
        makeCodec(chatModel("gpt-6-luna", "http://127.0.0.1:1/v1", false));
    P = prepare(*Router, Request, Keep);
    ASSERT_TRUE(P);
    Doc = JsonDoc::parse(P->Http.Body);
    ASSERT_TRUE(Doc);
    EXPECT_EQ(getString(Doc->root(), "reasoning_effort"), "high"sv);
    EXPECT_TRUE(P->Adaptations.empty());
  }
}

TEST(AgentOpenAITest, Stream) {
  // Test decoding an OpenAI chat completions stream.
  // 1. Text frames, a finish reason, usage and [DONE].
  // 2. Two interleaved tool calls.
  // 3. A freeform tool call.
  // 4. A tool call cut off at max tokens.
  // 5. An error event.
  // 6. A stream that is cut off.
  // 7. A tool call with empty arguments.
  // 8. A forced function with finish reason stop.
  // 9. A large tool call index, and too many tool calls.
  // 10. done() before and after [DONE].
  // 11. A url_citation over multi-byte text.
  // 12. A freeform tool call with empty arguments.
  // 13. Citations past the part cap.
  // 14. The reply part, byte and citation caps.
  // 15. Tool call deltas without an index.
  // 16. A rate-limit error event.

  auto Codec = makeCodec(chatModel());
  ASSERT_TRUE(Codec);
  std::optional<PreparedRequest> Keep;
  const auto *Plain = prepare(*Codec, hello(), Keep);
  ASSERT_TRUE(Plain);

  // 1. Two text chunks, then the completion.
  {
    std::string Sse =
        frame(
            R"({"model":"gpt-4o-2024","choices":[{"index":0,"delta":{"role":"assistant","content":"He"}}]})") +
        frame(
            R"({"model":"gpt-4o-2024","choices":[{"index":0,"delta":{"content":"llo"}}]})") +
        frame(
            R"({"model":"gpt-4o-2024","choices":[{"index":0,"delta":{},"finish_reason":"stop"}]})") +
        frame(
            R"({"model":"gpt-4o-2024","choices":[],"usage":{"prompt_tokens":10,"completion_tokens":2,"prompt_tokens_details":{"cached_tokens":4},"completion_tokens_details":{"reasoning_tokens":1}}})") +
        "data: [DONE]\n\n";
    auto R = replay(*Codec, *Plain, Sse);
    ASSERT_FALSE(R.EventError);
    ASSERT_EQ(R.Chunks.size(), 2u);
    EXPECT_EQ(std::get<TextContent>(R.Chunks[0].Delta).Text, "He");
    EXPECT_EQ(std::get<TextContent>(R.Chunks[1].Delta).Text, "llo");
    ASSERT_TRUE(*R.Outcome);
    const Completion &C = **R.Outcome;
    ASSERT_EQ(C.Message.Content.size(), 1u);
    EXPECT_EQ(std::get<TextContent>(C.Message.Content[0].Content).Text,
              "Hello");
    EXPECT_EQ(C.Finish.Case, FinishReason::Kind::Stop);
    EXPECT_EQ(C.Tokens.PromptTokens, 10u);
    EXPECT_EQ(C.Tokens.CachedPromptTokens, 4u);
    EXPECT_EQ(C.Tokens.CompletionTokens, 2u);
    EXPECT_EQ(C.Tokens.ReasoningTokens, 1u);
    EXPECT_EQ(C.Model, "gpt-4o-2024");
  }

  // 2. Two interleaved tool calls by index.
  {
    std::string Sse =
        toolFrame(
            0,
            R"(,"id":"call_a","type":"function","function":{"name":"f","arguments":""}})") +
        toolFrame(
            1,
            R"(,"type":"function","function":{"name":"g","arguments":"{\"y\""}})") +
        toolFrame(0, R"(,"function":{"arguments":"{\"x\":1}"}})") +
        toolFrame(1, R"(,"function":{"arguments":":2}"}})") +
        finishFrame("tool_calls") + "data: [DONE]\n\n";
    auto R = replay(*Codec, *Plain, Sse);
    ASSERT_FALSE(R.EventError);
    ASSERT_EQ(R.Chunks.size(), 4u);
    const auto &First = std::get<ToolCallDelta>(R.Chunks[0].Delta);
    EXPECT_EQ(First.Index, 0u);
    EXPECT_EQ(First.Id, "call_a");
    EXPECT_EQ(First.Name, "f");
    const auto &Second = std::get<ToolCallDelta>(R.Chunks[1].Delta);
    EXPECT_EQ(Second.Index, 1u);
    EXPECT_EQ(Second.Name, "g");
    EXPECT_EQ(std::get<ToolCallDelta>(R.Chunks[3].Delta).ArgumentsDelta, ":2}");
    ASSERT_TRUE(*R.Outcome);
    const Completion &C = **R.Outcome;
    ASSERT_EQ(toolCallCount(C), 2u);
    EXPECT_EQ(toolCall(C, 0)->Id, "call_a");
    EXPECT_EQ(toolCall(C, 0)->Arguments.Value, R"({"x":1})");
    EXPECT_EQ(toolCall(C, 1)->Id.rfind("call_", 0), 0u);
    EXPECT_EQ(toolCall(C, 1)->Arguments.Value, R"({"y":2})");
    EXPECT_FALSE(toolCall(C, 1)->Arguments.IsText);
    EXPECT_EQ(C.Finish.Case, FinishReason::Kind::ToolCalls);
  }

  // 3. A freeform tool call unwraps its input text.
  {
    auto Request = hello();
    ToolDef Tool;
    Tool.Name = "apply_patch";
    Tool.Input = ToolDef::InputKind::Text;
    Request.Options.Tools.push_back(Tool);
    std::optional<PreparedRequest> FreeKeep;
    const auto *P = prepare(*Codec, Request, FreeKeep);
    ASSERT_TRUE(P);
    std::string Sse =
        toolFrame(
            0,
            R"(,"id":"c1","function":{"name":"apply_patch","arguments":"{\"input\":\"*** patch\"}"}})") +
        finishFrame("tool_calls") + "data: [DONE]\n\n";
    auto R = replay(*Codec, *P, Sse);
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    const Completion &C = **R.Outcome;
    ASSERT_EQ(toolCallCount(C), 1u);
    EXPECT_TRUE(toolCall(C, 0)->Arguments.IsText);
    EXPECT_EQ(toolCall(C, 0)->Arguments.Value, "*** patch");
    EXPECT_TRUE(hasOption(C.Adaptations, Adaptation::Kind::OptionIgnored,
                          RequestOption::FreeformTools));
  }

  // 4. Cut-off tool call at max tokens.
  {
    std::string Sse =
        toolFrame(
            0, R"(,"id":"c1","function":{"name":"f","arguments":"{\"a\":"}})") +
        finishFrame("length") + "data: [DONE]\n\n";
    auto R = replay(*Codec, *Plain, Sse);
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    const Completion &C = **R.Outcome;
    EXPECT_EQ(toolCallCount(C), 0u);
    EXPECT_TRUE(findPart(C.Adaptations, Adaptation::Kind::PartDropped,
                         PartKind::ToolUse));
    EXPECT_EQ(C.Finish.Case, FinishReason::Kind::MaxTokens);
  }

  // 5. An error event gives a GenerationError.
  {
    std::string Sse = frame(
        R"({"error":{"message":"The server is overloaded","type":"server_error","code":"server_error"}})");
    auto R = replay(*Codec, *Plain, Sse);
    ASSERT_TRUE(R.EventError);
    EXPECT_EQ(R.EventError->Case,
              GenerationError::Kind::TemporarilyUnavailable);
    EXPECT_EQ(R.EventError->Text, "The server is overloaded");
  }

  // 6. finish(false) gives temporarily-unavailable.
  {
    std::string Sse = frame(
        R"({"model":"gpt-4o","choices":[{"index":0,"delta":{"content":"He"}}]})");
    auto R = replay(*Codec, *Plain, Sse, false);
    ASSERT_EQ(R.Chunks.size(), 1u);
    ASSERT_FALSE(*R.Outcome);
    EXPECT_EQ(R.Outcome->error().Case,
              GenerationError::Kind::TemporarilyUnavailable);
    // A clean end with no finish reason is cut off too.
    auto Clean = replay(*Codec, *Plain, Sse, true);
    ASSERT_FALSE(*Clean.Outcome);
    EXPECT_EQ(Clean.Outcome->error().Case,
              GenerationError::Kind::TemporarilyUnavailable);
  }

  // 7. A tool call with empty arguments gets {}.
  {
    std::string Sse =
        toolFrame(0, R"(,"id":"c1","function":{"name":"f","arguments":""}})") +
        finishFrame("tool_calls") + "data: [DONE]\n\n";
    auto R = replay(*Codec, *Plain, Sse);
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    ASSERT_EQ(toolCallCount(**R.Outcome), 1u);
    EXPECT_EQ(toolCall(**R.Outcome, 0)->Arguments.Value, "{}");
  }

  // 8. A forced function with finish reason stop is tool-calls.
  {
    std::string Sse =
        toolFrame(0,
                  R"(,"id":"c1","function":{"name":"f","arguments":"{}"}})") +
        finishFrame("stop") + "data: [DONE]\n\n";
    auto R = replay(*Codec, *Plain, Sse);
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    EXPECT_EQ((*R.Outcome)->Finish.Case, FinishReason::Kind::ToolCalls);
  }

  // 9. A large tool call index gives ordinal 0, and 129 calls are refused.
  {
    std::string Sse =
        toolFrame(4294967295u,
                  R"(,"id":"c1","function":{"name":"f","arguments":"{}"}})") +
        finishFrame("tool_calls") + "data: [DONE]\n\n";
    auto R = replay(*Codec, *Plain, Sse);
    ASSERT_FALSE(R.EventError);
    EXPECT_EQ(std::get<ToolCallDelta>(R.Chunks[0].Delta).Index, 0u);
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    EXPECT_EQ(toolCallCount(**R.Outcome), 1u);
    std::string Many;
    for (uint32_t I = 0; I < 129; ++I) {
      Many += toolFrame(
          I, R"(,"id":"c","function":{"name":"f","arguments":"{}"}})");
    }
    auto Big = replay(*Codec, *Plain, Many);
    ASSERT_TRUE(Big.EventError);
    EXPECT_EQ(Big.EventError->Case, GenerationError::Kind::Other);
    EXPECT_EQ(Big.EventError->Text, "the reply is larger than the host limit");
  }

  // 10. done() is false before [DONE] and true after it.
  {
    auto Decoder = Codec->decoder(*Plain);
    std::vector<Chunk> Out;
    SseEvent Finish;
    Finish.Data =
        R"({"model":"gpt-4o","choices":[{"index":0,"delta":{},"finish_reason":"stop"}]})";
    ASSERT_TRUE(Decoder->onEvent(Finish, Out));
    EXPECT_FALSE(Decoder->done());
    SseEvent Done;
    Done.Data = "[DONE]";
    ASSERT_TRUE(Decoder->onEvent(Done, Out));
    EXPECT_TRUE(Decoder->done());
  }

  // 11. A url_citation counts code points and becomes byte offsets.
  {
    std::string Sse =
        frame(
            R"({"model":"gpt-4o","choices":[{"index":0,"delta":{"content":"éa"}}]})") +
        frame(
            R"({"model":"gpt-4o","choices":[{"index":0,"delta":{"annotations":[{"type":"url_citation","url_citation":{"start_index":1,"end_index":2,"url":"https://example.com","title":"Ex"}}]}}]})") +
        finishFrame("stop") + "data: [DONE]\n\n";
    auto R = replay(*Codec, *Plain, Sse);
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    const Completion &C = **R.Outcome;
    ASSERT_EQ(C.Message.Content.size(), 1u);
    const auto &Cites = C.Message.Content[0].Citations;
    ASSERT_EQ(Cites.size(), 1u);
    EXPECT_EQ(Cites[0].Url, "https://example.com");
    EXPECT_EQ(Cites[0].Title, "Ex");
    ASSERT_TRUE(Cites[0].Span);
    EXPECT_EQ(Cites[0].Span->first, 2u);
    EXPECT_EQ(Cites[0].Span->second, 3u);
  }

  // 12. A freeform tool with empty arguments gets empty text.
  {
    auto Request = hello();
    ToolDef Tool;
    Tool.Name = "apply_patch";
    Tool.Input = ToolDef::InputKind::Text;
    Request.Options.Tools.push_back(Tool);
    std::optional<PreparedRequest> FreeKeep;
    const auto *P = prepare(*Codec, Request, FreeKeep);
    ASSERT_TRUE(P);
    std::string Sse =
        toolFrame(
            0,
            R"(,"id":"c1","function":{"name":"apply_patch","arguments":""}})") +
        finishFrame("tool_calls") + "data: [DONE]\n\n";
    auto R = replay(*Codec, *P, Sse);
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    ASSERT_EQ(toolCallCount(**R.Outcome), 1u);
    EXPECT_TRUE(toolCall(**R.Outcome, 0)->Arguments.IsText);
    EXPECT_EQ(toolCall(**R.Outcome, 0)->Arguments.Value, "");
  }

  // 13. A text part and 4096 citations pass the 4096-part cap.
  {
    std::string Notes;
    for (int I = 0; I < 4096; ++I) {
      Notes +=
          std::string(I ? "," : "") +
          R"({"type":"url_citation","url_citation":{"start_index":0,"end_index":1,"url":"https://e.com","title":"t"}})";
    }
    std::string Sse =
        frame(
            R"({"model":"gpt-4o","choices":[{"index":0,"delta":{"content":"a"}}]})") +
        frame(
            R"({"model":"gpt-4o","choices":[{"index":0,"delta":{"annotations":[)" +
            Notes + "]}}]}");
    auto R = replay(*Codec, *Plain, Sse);
    ASSERT_TRUE(R.EventError);
    EXPECT_EQ(R.EventError->Case, GenerationError::Kind::Other);
    EXPECT_EQ(R.EventError->Text, "the reply is larger than the host limit");
  }

  // 14. ReplyLimits stops at each cap.
  {
    ReplyLimits Parts;
    for (size_t I = 0; I < MaxReplyParts; ++I) {
      ASSERT_TRUE(Parts.addPart());
    }
    EXPECT_FALSE(Parts.addPart());
    ReplyLimits Bytes;
    EXPECT_TRUE(Bytes.addBytes(MaxReplyBytes));
    EXPECT_FALSE(Bytes.addBytes(1));
    ReplyLimits Cites;
    EXPECT_TRUE(Cites.addCitation(MaxReplyBytes));
    EXPECT_FALSE(Cites.addCitation(1));
  }

  // 15. Deltas without an index join the open call until a new id comes.
  {
    auto Unindexed = [](std::string_view Call) {
      return frame(
          R"({"model":"gpt-4o","choices":[{"index":0,"delta":{"tool_calls":[)" +
          std::string(Call) + "]}}]}");
    };
    std::string Sse =
        Unindexed(R"({"id":"a","function":{"name":"f","arguments":"{"}})") +
        Unindexed(R"({"function":{"arguments":"}"}})") +
        Unindexed(R"({"id":"a","function":{"arguments":""}})") +
        Unindexed(R"({"id":"b","function":{"name":"g","arguments":"{}"}})") +
        finishFrame("tool_calls") + "data: [DONE]\n\n";
    auto R = replay(*Codec, *Plain, Sse);
    ASSERT_FALSE(R.EventError);
    ASSERT_EQ(R.Chunks.size(), 4u);
    EXPECT_EQ(std::get<ToolCallDelta>(R.Chunks[1].Delta).Index, 0u);
    EXPECT_EQ(std::get<ToolCallDelta>(R.Chunks[2].Delta).Index, 0u);
    const auto &Second = std::get<ToolCallDelta>(R.Chunks[3].Delta);
    EXPECT_EQ(Second.Index, 1u);
    EXPECT_EQ(Second.Id, "b");
    ASSERT_TRUE(R.Outcome && *R.Outcome);
    ASSERT_EQ(toolCallCount(**R.Outcome), 2u);
    EXPECT_EQ(toolCall(**R.Outcome, 0)->Arguments.Value, "{}");
    EXPECT_EQ(toolCall(**R.Outcome, 1)->Name, "g");
  }

  // 16. A rate-limit error event carries its detail.
  {
    std::string Sse = frame(
        R"({"error":{"message":"Slow down","code":"rate_limit_exceeded"}})");
    auto R = replay(*Codec, *Plain, Sse);
    ASSERT_TRUE(R.EventError);
    EXPECT_EQ(R.EventError->Case, GenerationError::Kind::RateLimited);
    EXPECT_EQ(R.EventError->Rate.Detail, "Slow down");
  }
}

TEST(AgentOpenAITest, Opaque) {
  // Test the opaque frame.
  // 1. A round trip.
  // 2. Forged frames.
  // 3. A block with extra spaces comes back minified.

  // 1. A round trip gives the block.
  EXPECT_EQ(openOpaque("openai", makeOpaque("openai", "m", R"({"type":"x"})")),
            R"({"type":"x"})");

  // 2. Forged frames give nothing.
  EXPECT_FALSE(
      openOpaque("openai", makeOpaque("anthropic", "m", R"({"type":"x"})")));
  EXPECT_FALSE(openOpaque(
      "openai",
      R"({"v":2,"provider":"openai","model":"m","block":{"type":"x"}})"));
  EXPECT_FALSE(openOpaque("openai", makeOpaque("openai", "m", "[]")));
  EXPECT_FALSE(
      openOpaque("openai", makeOpaque("openai", "m", R"({"type":1})")));
  EXPECT_FALSE(openOpaque(
      "openai",
      R"({"v":1,"provider":"openai","model":"m","block":{"type":"x"}],"model":"evil")"));

  // 3. Extra spaces are removed.
  EXPECT_EQ(openOpaque("openai", R"({"v":1,"provider":"openai","model":"m",
            "block": { "type" : "x" ,  "a" : [ 1 , 2 ] } })"),
            R"({"type":"x","a":[1,2]})");
}

TEST(AgentOpenAITest, Errors) {
  // Test classifying OpenAI error responses.
  // 1. A 401 that repeats part of a key.
  // 2. A 429 for insufficient quota.
  // 3. A 429 rate limit with retry-after.
  // 4. A 400 for context length.
  // 5. A 503 with no body.
  // 6. A 413.
  // 7. A 404.
  // 8. A message that holds the key.
  // 9. A 400 that names a request option, and one with no param.
  // 10. A 502 with an HTML body.
  // 11. A long message is cut at a character boundary.
  // 12. The quota codes of spend and usage limits.
  // 13. A 400 slow_down with retry-after.
  // 14. A 400 for an overloaded server.
  // 15. A slow_down error in a stream.
  // 16. A server_is_overloaded error in a stream.

  auto Codec = makeCodec(chatModel());
  ASSERT_TRUE(Codec);

  // 1. A 401 gives not-authenticated without the provider message.
  {
    auto Err = Codec->classify(
        head(401),
        R"({"error":{"message":"Incorrect API key provided: sk-abc123","code":"invalid_api_key"}})");
    EXPECT_EQ(Err.Case, RequestError::Kind::NotAuthenticated);
    EXPECT_EQ(Err.Text, "the provider rejected the credentials (HTTP 401)");
    EXPECT_EQ(Err.Text.find("sk-abc123"), std::string::npos);
  }

  // 2. Insufficient quota.
  EXPECT_EQ(
      Codec
          ->classify(
              head(429),
              R"({"error":{"message":"You exceeded your current quota","code":"insufficient_quota"}})")
          .Case,
      RequestError::Kind::QuotaExhausted);

  // 3. A rate limit with retry-after capped at 60.
  {
    auto Err = Codec->classify(
        head(429, {{"Retry-After", "120"}}),
        R"({"error":{"message":"Slow down","code":"rate_limit_exceeded"}})");
    EXPECT_EQ(Err.Case, RequestError::Kind::RateLimited);
    EXPECT_EQ(Err.Rate.RetryAfterSeconds, 60u);
  }

  // 4. Context length exceeded.
  EXPECT_EQ(
      Codec
          ->classify(
              head(400),
              R"({"error":{"message":"too long","code":"context_length_exceeded"}})")
          .Case,
      RequestError::Kind::ContextLengthExceeded);

  // 5. A 503 with no body.
  EXPECT_EQ(Codec->classify(head(503), "").Case,
            RequestError::Kind::TemporarilyUnavailable);

  // 6. A 413.
  EXPECT_EQ(Codec->classify(head(413), "").Case, RequestError::Kind::TooLarge);

  // 7. A 404 gives other.
  {
    auto Err = Codec->classify(
        head(404), R"({"error":{"message":"The model does not exist"}})");
    EXPECT_EQ(Err.Case, RequestError::Kind::Other);
    EXPECT_EQ(Err.Text.rfind("HTTP 404", 0), 0u);
  }

  // 8. The key in a message becomes [key].
  {
    auto Err = Codec->classify(
        head(400), R"({"error":{"message":"bad key sk-test-123 here"}})");
    EXPECT_EQ(Err.Text.find("sk-test-123"), std::string::npos);
    EXPECT_NE(Err.Text.find("[key]"), std::string::npos);
  }

  // 9. A param that names an option is invalid-options.
  EXPECT_EQ(
      Codec
          ->classify(
              head(400),
              R"({"error":{"message":"bad","param":"response_format","code":null}})")
          .Case,
      RequestError::Kind::InvalidOptions);
  EXPECT_EQ(Codec->classify(head(400), R"({"error":{"message":"bad"}})").Case,
            RequestError::Kind::Other);

  // 10. An HTML body gives no message.
  {
    auto Err = Codec->classify(head(502), "<html>Bad Gateway</html>");
    EXPECT_EQ(Err.Case, RequestError::Kind::TemporarilyUnavailable);
    EXPECT_EQ(Err.Text, "HTTP 502");
  }

  // 11. A message of 2000 bytes is cut at a character boundary.
  {
    std::string Long;
    for (int I = 0; I < 1000; ++I) {
      Long += "é";
    }
    auto Err = Codec->classify(head(400),
                               R"({"error":{"message":")" + Long + R"("}})");
    EXPECT_LE(Err.Text.size(), 1000u);
    EXPECT_TRUE(validUtf8(Err.Text));
    EXPECT_EQ(safeText("ab\xff", std::nullopt), "ab\xef\xbf\xbd");
  }

  // 12. Each of these codes is an exhausted quota.
  for (const auto *Code :
       {"credit_balance_exhausted", "project_spend_limit_exceeded",
        "organization_usage_limit_exceeded"}) {
    EXPECT_EQ(
        Codec
            ->classify(head(429), R"({"error":{"message":"no","code":")"s +
                                      Code + R"("}})")
            .Case,
        RequestError::Kind::QuotaExhausted)
        << Code;
  }

  // 13. A slow_down is a rate limit with its retry-after.
  {
    auto Err =
        Codec->classify(head(400, {{"Retry-After", "7"}}),
                        R"({"error":{"message":"no","code":"slow_down"}})");
    EXPECT_EQ(Err.Case, RequestError::Kind::RateLimited);
    EXPECT_EQ(Err.Rate.RetryAfterSeconds, 7u);
  }

  // 14. An overloaded server is temporarily unavailable.
  EXPECT_EQ(
      Codec
          ->classify(
              head(400),
              R"({"error":{"message":"no","code":"server_is_overloaded"}})")
          .Case,
      RequestError::Kind::TemporarilyUnavailable);

  std::optional<PreparedRequest> Keep;
  const auto *Plain = prepare(*Codec, hello(), Keep);
  ASSERT_TRUE(Plain);

  // 15. A slow_down in a stream is a rate limit.
  {
    auto R = replay(*Codec, *Plain,
                    frame(R"({"error":{"message":"no","code":"slow_down"}})"));
    ASSERT_TRUE(R.EventError);
    EXPECT_EQ(R.EventError->Case, GenerationError::Kind::RateLimited);
  }

  // 16. An overloaded server in a stream is temporarily unavailable.
  {
    auto R = replay(
        *Codec, *Plain,
        frame(R"({"error":{"message":"no","code":"server_is_overloaded"}})"));
    ASSERT_TRUE(R.EventError);
    EXPECT_EQ(R.EventError->Case,
              GenerationError::Kind::TemporarilyUnavailable);
  }
}

} // namespace
