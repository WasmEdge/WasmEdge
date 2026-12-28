// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/jsonread.h"
#include "core/run.h"
#include "options/options.h"
#include "serve/httprequest.h"
#include "serve/response.h"
#include "serve/runrequest.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <simdjson.h>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace WasmEdge::Agent;
using namespace std::literals;

constexpr std::chrono::milliseconds DefaultLimit = 30min;
constexpr std::chrono::milliseconds Grace = 7s;

auto translate(std::string_view Body, const AgentOptions &Options = {}) {
  return parseRunRequest(Body, Options, DefaultLimit, Grace);
}

// A body with a good input and the given fields.
std::string with(std::string_view Fields) {
  return R"({"input":"hi",)" + std::string(Fields) + "}";
}

// Count two-byte characters.
std::string wide(size_t Count) {
  std::string Out;
  while (Count-- > 0) {
    Out += "\xc3\xa9";
  }
  return Out;
}

struct Refusal {
  uint16_t Status = 0;
  std::string Param;
  std::string Code;
  std::string Message;
};

// The refusal of a body. The status is 0 when the body passes.
Refusal refusal(std::string_view Body, const AgentOptions &Options = {}) {
  const auto Res = translate(Body, Options);
  if (Res) {
    return {};
  }
  const auto Doc = JsonDoc::parse(Res.error().Body);
  if (!Doc) {
    return {};
  }
  const auto Error = getObject(Doc->root(), "error");
  if (!Error) {
    return {};
  }
  const auto Text = [&](std::string_view Key) {
    return std::string(getString(*Error, Key).value_or("(null)"));
  };
  return {Res.error().Status, Text("param"), Text("code"), Text("message")};
}

void expectRefused(std::string_view Body, std::string_view Param,
                   std::string_view Code = "invalid_value") {
  const Refusal Got = refusal(Body);
  EXPECT_EQ(Got.Status, 400) << Body;
  EXPECT_EQ(Got.Param, Param) << Body;
  EXPECT_EQ(Got.Code, Code) << Body;
  EXPECT_LT(Got.Message.size(), 200U) << Body;
}

void expectAccepted(std::string_view Body) {
  EXPECT_EQ(refusal(Body).Status, 0) << Body;
  EXPECT_TRUE(translate(Body)) << Body;
}

// Test the input of a request.
// 1. A string.
// 2. A list with one message and string content.
// 3. Two text parts, joined with a newline.
// 4. An input that is missing, empty or of another type.
// 5. Older messages, whose refusal names the session.
// 6. Other roles, item kinds and parts.
TEST(AgentServeApiTest, Input) {
  const auto TextOf = [](std::string_view Input) {
    const auto Res = translate(R"({"input":)" + std::string(Input) + "}");
    return Res ? Res->Spec.Text.value_or("(none)") : "(refused)"s;
  };
  // 1. A string.
  EXPECT_EQ(TextOf(R"("a\n\"b\" \u00e9")"), "a\n\"b\" \xc3\xa9");
  // 2. A list with one message and string content.
  EXPECT_EQ(TextOf(R"([{"role":"user","content":"hi"}])"), "hi");
  EXPECT_EQ(TextOf(R"([{"type":"message","role":"user","content":"hi"}])"),
            "hi");
  // 3. Two text parts, joined with a newline.
  EXPECT_EQ(TextOf(R"([{"role":"user","content":[
                       {"type":"input_text","text":"a"},
                       {"type":"input_text","text":"b"}]}])"),
            "a\nb");
  // 4. An input that is missing, empty or of another type.
  expectRefused("{}", "input");
  for (const auto Input :
       {R"("")", "null", "5", "true", "{}", "[]", "[5]", "[[]]",
        R"([{"role":"user"}])", R"([{"role":"user","content":""}])",
        R"([{"role":"user","content":[]}])", R"([{"role":"user","content":5}])",
        R"([{"role":"user","content":["a"]}])",
        R"([{"role":"user","content":[{"type":"input_text","text":""}]}])",
        R"([{"role":"user","content":[{"type":"input_text"}]}])"}) {
    expectRefused(R"({"input":)" + std::string(Input) + "}", "input");
  }
  // 5. Older messages, whose refusal names the session.
  {
    const Refusal Got = refusal(R"({"input":[
        {"role":"user","content":"a"},{"role":"user","content":"b"}]})");
    EXPECT_EQ(Got.Status, 400);
    EXPECT_EQ(Got.Param, "input");
    EXPECT_NE(Got.Message.find("session"), std::string::npos);
  }
  // 6. Other roles, item kinds and parts.
  for (const auto Item :
       {R"({"role":"system","content":"a"})", R"({"content":"a"})",
        R"({"type":"function_call_output","role":"user","content":"a"})",
        R"({"type":5,"role":"user","content":"a"})",
        R"({"role":"user","content":[
            {"type":"input_text","text":"a"},
            {"type":"input_image","image_url":"http://a/b.png"}]})"}) {
    expectRefused(R"({"input":[)" + std::string(Item) + "]}", "input");
  }
}

// Test the options of a run.
// 1. The instructions of both sides.
// 2. The reasoning effort.
// 3. The step and token limits.
// 4. The duration.
// 5. The run id.
// 6. The text format.
// 7. The metadata.
// 8. The switches.
// 9. An object field of another type.
TEST(AgentServeApiTest, Options) {
  // 1. The instructions of both sides.
  {
    AgentOptions Server;
    Server.Instructions = "server";
    const auto Body = with(R"("instructions":"caller")");
    const auto Alone = translate(Body);
    ASSERT_TRUE(Alone);
    EXPECT_EQ(Alone->Spec.Options.Instructions, "caller");
    const auto Both = translate(Body, Server);
    ASSERT_TRUE(Both);
    EXPECT_EQ(Both->Spec.Options.Instructions, "server\n\ncaller");
    for (const auto Fields :
         {R"("instructions":null)", R"("instructions":"")"}) {
      const auto Absent = translate(with(Fields), Server);
      ASSERT_TRUE(Absent);
      EXPECT_EQ(Absent->Spec.Options.Instructions, "server");
    }
    const auto Neither = translate(R"({"input":"hi"})");
    ASSERT_TRUE(Neither);
    EXPECT_EQ(Neither->Spec.Options.Instructions, std::nullopt);
    expectRefused(with(R"("instructions":["a"])"), "instructions");
  }
  // 2. The reasoning effort.
  {
    AgentOptions Server;
    Server.Effort = "low";
    const std::vector<std::pair<std::string, std::string>> Efforts = {
        {"minimal", "minimal"}, {"low", "low"},     {"medium", "medium"},
        {"high", "high"},       {"xhigh", "xhigh"}, {"max", "maximum"}};
    for (const auto &[Name, Level] : Efforts) {
      const auto Res = translate(
          with(R"("reasoning":{"effort":")" + Name + R"("})"), Server);
      ASSERT_TRUE(Res) << Name;
      EXPECT_EQ(Res->Spec.Options.Effort, Level);
    }
    for (const auto Reasoning : {"null", "{}", R"({"effort":null})"}) {
      const auto Body = with(R"("reasoning":)" + std::string(Reasoning));
      const auto Default = translate(Body, Server);
      ASSERT_TRUE(Default);
      EXPECT_EQ(Default->Spec.Options.Effort, "low");
      const auto Unset = translate(Body);
      ASSERT_TRUE(Unset);
      EXPECT_EQ(Unset->Spec.Options.Effort, std::nullopt);
    }
    for (const auto Effort :
         {R"("none")", R"("maximum")", R"("")", R"("High")", "3"}) {
      expectRefused(
          with(R"("reasoning":{"effort":)" + std::string(Effort) + "}"),
          "reasoning.effort");
    }
    // A custom level of the server passes, but not one of the caller.
    Server.Effort = "turbo";
    const auto Custom = translate(R"({"input":"hi"})", Server);
    ASSERT_TRUE(Custom);
    EXPECT_EQ(Custom->Spec.Options.Effort, "turbo");
    EXPECT_EQ(refusal(with(R"("reasoning":{"effort":"turbo"})"), Server).Param,
              "reasoning.effort");
  }
  // 3. The step and token limits.
  {
    struct Case {
      std::optional<uint32_t> Caller, Server, Want;
    };
    const std::vector<Case> Cases = {
        {5, 3, 3},
        {2, 3, 2},
        {0, 3, 0},
        {5, std::nullopt, 5},
        {std::nullopt, 3, 3},
        {std::nullopt, std::nullopt, std::nullopt}};
    for (const auto &C : Cases) {
      AgentOptions Server;
      Server.MaxSteps = C.Server;
      Server.MaxTotalTokens = C.Server;
      const std::string Value = C.Caller ? std::to_string(*C.Caller) : "null";
      const auto Res = translate(with(R"("cosmonic":{"max_steps":)" + Value +
                                      R"(,"max_total_tokens":)" + Value + "}"),
                                 Server);
      ASSERT_TRUE(Res);
      EXPECT_EQ(Res->Spec.Options.MaxSteps, C.Want);
      EXPECT_EQ(Res->Spec.Options.MaxTotalTokens, C.Want);
    }
    // A second key does not pass the ceiling of the server.
    for (const auto Fields :
         {R"("max_steps":9,"max_steps":1)", R"("max_steps":1,"max_steps":9)"}) {
      AgentOptions Server;
      Server.MaxSteps = 3;
      const auto Res = translate(
          with(R"("cosmonic":{)" + std::string(Fields) + "}"), Server);
      ASSERT_TRUE(Res);
      EXPECT_LE(Res->Spec.Options.MaxSteps.value_or(UINT32_MAX), 3U) << Fields;
    }
    const auto Largest = translate(with(R"("cosmonic":{"max_steps":4294967295,
                            "max_total_tokens":18446744073709551615})"));
    ASSERT_TRUE(Largest);
    EXPECT_EQ(Largest->Spec.Options.MaxSteps, UINT32_MAX);
    EXPECT_EQ(Largest->Spec.Options.MaxTotalTokens, UINT64_MAX);
    expectRefused(with(R"("cosmonic":{"max_steps":4294967296})"),
                  "cosmonic.max_steps");
    for (const std::string Name :
         {"max_steps", "max_total_tokens", "max_duration_secs"}) {
      for (const std::string Value :
           {"-1", "-9223372036854775808", "1.5", "2.0", "1e3", "1e300",
            R"("5")", "true", "[1]"}) {
        expectRefused(with(R"("cosmonic":{")" + Name + R"(":)" + Value + "}"),
                      "cosmonic." + Name);
      }
    }
  }
  // 4. The duration.
  {
    struct Case {
      std::optional<uint64_t> Caller, Server;
      std::optional<uint64_t> ToldNs;
      std::chrono::milliseconds Limit;
    };
    const std::vector<Case> Cases = {
        {60, 30, 30'000'000'000U, 30s + Grace},
        {30, 60, 30'000'000'000U, 30s + Grace},
        {std::nullopt, 7200, 7'200'000'000'000U, 7200s + Grace},
        {3600, 7200, 3'600'000'000'000U, 3600s + Grace},
        {60, std::nullopt, 60'000'000'000U, 60s + Grace},
        {3600, std::nullopt, 1'800'000'000'000U, DefaultLimit + Grace},
        {std::nullopt, std::nullopt, std::nullopt, DefaultLimit}};
    for (const auto &C : Cases) {
      AgentOptions Server;
      Server.MaxDurationSeconds = C.Server;
      const std::string Value = C.Caller ? std::to_string(*C.Caller) : "null";
      const auto Res = translate(
          with(R"("cosmonic":{"max_duration_secs":)" + Value + "}"), Server);
      ASSERT_TRUE(Res);
      EXPECT_EQ(Res->Spec.Options.MaxDurationNs, C.ToldNs);
      EXPECT_EQ(Res->Spec.Limit, C.Limit);
      EXPECT_EQ(Res->Spec.Grace, Grace);
    }
    // The longest --max-duration leaves room for the clock of the engine.
    {
      AgentOptions Server;
      Server.MaxDurationSeconds = 18446744073U;
      const auto Res = translate(R"({"input":"hi"})", Server);
      ASSERT_TRUE(Res);
      EXPECT_EQ(Res->Spec.Options.MaxDurationNs, 18'446'744'073'000'000'000U);
      EXPECT_GT(Res->Spec.Limit, 24h * 365 * 100);
      EXPECT_LT(Res->Spec.Limit, 24h * 365 * 200);
    }
    for (const auto Value : {"0", "3601", "18446744073709551615"}) {
      expectRefused(with(R"("cosmonic":{"max_duration_secs":)" +
                         std::string(Value) + "}"),
                    "cosmonic.max_duration_secs");
    }
  }
  // 5. The run id.
  {
    const auto Body = [](const std::string &Id) {
      return with(R"("cosmonic":{"run_id":")" + Id + R"("})");
    };
    // The id is measured in bytes.
    for (const auto &Id : {"r"s, std::string(124, 'r'), wide(62)}) {
      const auto Res = translate(Body(Id));
      ASSERT_TRUE(Res);
      EXPECT_EQ(Res->Spec.Options.RunId, Id);
    }
    for (const auto &Id : {""s, std::string(125, 'r'), wide(62) + "r"}) {
      expectRefused(Body(Id), "cosmonic.run_id");
    }
    expectRefused(with(R"("cosmonic":{"run_id":7})"), "cosmonic.run_id");
    const auto First = translate(R"({"input":"hi"})");
    const auto Second = translate(R"({"input":"hi"})");
    ASSERT_TRUE(First);
    ASSERT_TRUE(Second);
    EXPECT_EQ(First->Spec.Options.RunId.size(), 36U);
    EXPECT_NE(First->Spec.Options.RunId, Second->Spec.Options.RunId);
  }
  // 6. The text format.
  {
    const auto Body = [](std::string_view Format) {
      return with(R"("text":{"format":)" + std::string(Format) + "}");
    };
    for (const auto Format : {"null", R"({"type":"text"})"}) {
      const auto Res = translate(Body(Format));
      ASSERT_TRUE(Res);
      EXPECT_FALSE(Res->Format);
      EXPECT_EQ(Res->Spec.Options.Schema, std::nullopt);
    }
    const auto Short = translate(Body(
        R"({"type":"json_schema","name":"n","schema":{ "type" : "object" }})"));
    ASSERT_TRUE(Short);
    ASSERT_TRUE(Short->Format);
    EXPECT_EQ(Short->Format->Name, "n");
    EXPECT_EQ(Short->Format->Schema, R"({"type":"object"})");
    EXPECT_EQ(Short->Spec.Options.Schema, R"({"type":"object"})");
    EXPECT_EQ(Short->Format->Description, std::nullopt);
    EXPECT_EQ(Short->Format->Strict, std::nullopt);
    const auto Full = translate(Body(
        R"({"type":"json_schema","name":"n","schema":{},
            "description":"d","strict":false})"));
    ASSERT_TRUE(Full);
    ASSERT_TRUE(Full->Format);
    EXPECT_EQ(Full->Format->Description, "d");
    EXPECT_EQ(Full->Format->Strict, false);
    // The name is measured in characters.
    const auto Named = [&](size_t Size) {
      return Body(R"({"type":"json_schema","schema":{},"name":")" + wide(Size) +
                  R"("})");
    };
    const auto Longest = translate(Named(64));
    ASSERT_TRUE(Longest);
    ASSERT_TRUE(Longest->Format);
    EXPECT_EQ(Longest->Format->Name, wide(64));
    expectRefused(Named(65), "text.format.name");
    // A schema with the nesting that the parser still takes.
    const auto Deep = std::string(1000, '[') + std::string(1000, ']');
    const auto Nested = translate(Body(
        R"({"type":"json_schema","name":"n","schema":{"a":)" + Deep + "}}"));
    ASSERT_TRUE(Nested);
    EXPECT_EQ(Nested->Spec.Options.Schema, R"({"a":)" + Deep + "}");
    // The size of the schema is measured without the white space.
    const auto Sized = [&](size_t Size) {
      const std::string Frame = R"({"a":""})";
      return Body(R"({"type":"json_schema","name":"n","schema":{ "a" : ")" +
                  std::string(Size - Frame.size(), 'x') + R"(" }})");
    };
    const auto Largest = translate(Sized(256 * 1024));
    ASSERT_TRUE(Largest);
    ASSERT_TRUE(Largest->Format);
    EXPECT_EQ(Largest->Format->Schema.size(), 256U * 1024);
    EXPECT_EQ(refusal(Sized(256 * 1024 + 1)).Status, 400);
    EXPECT_EQ(refusal(Sized(256 * 1024 + 1)).Param, "text.format.schema");
    expectRefused(Body("5"), "text.format");
    expectRefused(Body("{}"), "text.format.type");
    expectRefused(Body(R"({"type":"json_object"})"), "text.format.type");
    expectRefused(Body(R"({"type":"json_schema","name":"n","schema":[]})"),
                  "text.format.schema");
    expectRefused(Body(R"({"type":"json_schema","name":"n"})"),
                  "text.format.schema");
    expectRefused(Body(R"({"type":"json_schema","schema":{}})"),
                  "text.format.name");
    expectRefused(Body(R"({"type":"json_schema","name":"","schema":{}})"),
                  "text.format.name");
    expectRefused(
        Body(R"({"type":"json_schema","name":"n","schema":{},"strict":1})"),
        "text.format.strict");
    expectRefused(Body(R"({"type":"json_schema","name":"n","schema":{},
                           "description":1})"),
                  "text.format.description");
  }
  // 7. The metadata.
  {
    std::vector<std::pair<std::string, std::string>> Want;
    std::string Pairs;
    for (int I = 16; I > 0; --I) {
      Want.emplace_back("k" + std::to_string(I), "v" + std::to_string(I));
      Pairs += (Pairs.empty() ? "\"" : ",\"") + Want.back().first + "\":\"" +
               Want.back().second + "\"";
    }
    const auto Res = translate(with(R"("metadata":{)" + Pairs + "}"));
    ASSERT_TRUE(Res);
    EXPECT_EQ(Res->Metadata, Want);
    expectRefused(with(R"("metadata":{)" + Pairs + R"(,"z":"z"})"), "metadata");
    expectRefused(with(R"("metadata":{"a":1})"), "metadata");
    expectRefused(with(R"("metadata":"a")"), "metadata");
    // Keys and values are measured in characters.
    const auto Pair = [](size_t Key, size_t Value) {
      return with(R"("metadata":{")" + wide(Key) + R"(":")" + wide(Value) +
                  R"("})");
    };
    const auto Longest = translate(Pair(64, 512));
    ASSERT_TRUE(Longest);
    ASSERT_EQ(Longest->Metadata.size(), 1U);
    EXPECT_EQ(Longest->Metadata[0].first, wide(64));
    EXPECT_EQ(Longest->Metadata[0].second, wide(512));
    expectRefused(Pair(65, 1), "metadata");
    expectRefused(Pair(1, 513), "metadata");
    // The first of two equal keys counts, as in the other objects.
    const auto Twice = translate(with(R"("metadata":{"a":"1","a":"2"})"));
    ASSERT_TRUE(Twice);
    ASSERT_EQ(Twice->Metadata.size(), 1U);
    EXPECT_EQ(Twice->Metadata[0].second, "1");
  }
  // 8. The switches.
  {
    const auto On = translate(with(R"("stream":true)"));
    ASSERT_TRUE(On);
    EXPECT_TRUE(On->Stream);
    for (const auto Fields : {R"("stream":false)", R"("stream":null)"}) {
      const auto Off = translate(with(Fields));
      ASSERT_TRUE(Off);
      EXPECT_FALSE(Off->Stream);
    }
    expectRefused(with(R"("stream":"true")"), "stream");
    expectAccepted(with(R"("cosmonic":{"extensions":true})"));
    expectRefused(with(R"("cosmonic":{"extensions":"yes"})"),
                  "cosmonic.extensions");
  }
  // 9. An object field of another type.
  for (const std::string Name : {"reasoning", "text", "cosmonic"}) {
    expectAccepted(with("\"" + Name + "\":null"));
    expectRefused(with("\"" + Name + "\":\"a\""), Name);
  }
}

// Test the fields that the server refuses or ignores.
// 1. A refused field with a value, null and an empty list.
// 2. A background run.
// 3. Ignored fields.
TEST(AgentServeApiTest, RefusedFields) {
  // 1. A refused field with a value, null and an empty list.
  for (const std::string Name :
       {"previous_response_id", "tools", "temperature", "conversation",
        "prompt", "tool_choice", "top_p", "max_output_tokens",
        "max_tool_calls"}) {
    for (const std::string Value : {"\"a\"", "0", "{}", "[1]"}) {
      const auto Body = with("\"" + Name + "\":" + Value);
      expectRefused(Body, Name, "unsupported_field");
      EXPECT_NE(refusal(Body).Message.find(Name), std::string::npos);
    }
    expectAccepted(with("\"" + Name + "\":null"));
    expectAccepted(with("\"" + Name + "\":[]"));
  }
  // 2. A background run.
  expectRefused(with(R"("background":true)"), "background",
                "unsupported_field");
  expectRefused(with(R"("background":"no")"), "background");
  expectAccepted(with(R"("background":false)"));
  expectAccepted(with(R"("background":null)"));
  // 3. Ignored fields.
  expectAccepted(with(R"("store":false)"));
  expectAccepted(with(R"("include":["reasoning.encrypted_content"])"));
  expectAccepted(with(R"("model":"gpt")"));
  expectAccepted(with(R"("foo":{"bar":1})"));
  expectRefused(with(R"("model":5)"), "model");
}

// Test bodies that are not a JSON object.
// 1. Other values, broken text and deep nesting.
// 2. Text that is not Unicode.
// 3. Numbers that no type holds.
TEST(AgentServeApiTest, Body) {
  const auto ExpectInvalid = [](std::string_view Body) {
    const Refusal Got = refusal(Body);
    EXPECT_EQ(Got.Status, 400) << Body.substr(0, 40);
    EXPECT_EQ(Got.Code, "invalid_json") << Body.substr(0, 40);
    EXPECT_EQ(Got.Param, "(null)") << Body.substr(0, 40);
  };
  // 1. Other values, broken text and deep nesting.
  ExpectInvalid("");
  ExpectInvalid("[]");
  ExpectInvalid("{");
  ExpectInvalid(R"({"input":"a"} {})");
  ExpectInvalid(std::string(2000, '[') + std::string(2000, ']'));
  ExpectInvalid(
      with(R"("foo":)" + std::string(2000, '[') + std::string(2000, ']')));
  // 2. Text that is not Unicode.
  ExpectInvalid(R"({"input":"\ud800"})");
  ExpectInvalid(R"({"input":"a\udc00b"})");
  ExpectInvalid("{\"input\":\"\xff\"}");
  // 3. Numbers that no type holds.
  ExpectInvalid(with(R"("cosmonic":{"max_steps":99999999999999999999999})"));
  ExpectInvalid(with(R"("cosmonic":{"max_duration_secs":1e999})"));
}

// The JSON at a pointer, or (none).
std::string at(const JsonDoc &Doc, std::string_view Pointer) {
  simdjson::dom::element Value;
  return Doc.root().at_pointer(Pointer).get(Value) ? "(none)"s : minify(Value);
}

JsonDoc parsed(std::string_view Json) {
  auto Doc = JsonDoc::parse(Json);
  EXPECT_TRUE(Doc) << Json;
  return Doc ? std::move(*Doc) : std::move(*JsonDoc::parse("{}"));
}

RunEvent delta(std::string Text) {
  RunEvent Event;
  Event.Case = RunEvent::Kind::TextDelta;
  Event.Text = std::move(Text);
  return Event;
}

RunEvent assistant(std::vector<AssistantContent> Parts) {
  AssistantMessage Message;
  for (auto &Part : Parts) {
    Message.Content.push_back({std::move(Part), {}, {}});
  }
  RunEvent Event;
  Event.Case = RunEvent::Kind::StepDone;
  Event.StepValue.Content = std::move(Message);
  return Event;
}

RunEvent toolStep() {
  RunEvent Event;
  Event.Case = RunEvent::Kind::StepDone;
  Event.StepValue.Content = ToolMessage{{{"c", {TextContent{"out"}}, false}}};
  return Event;
}

RunOutcome finished(Finish::Kind Case, std::vector<ReplyPart> Reply = {}) {
  RunOutcome Outcome;
  Outcome.End.Case = Case;
  Outcome.Reply = std::move(Reply);
  return Outcome;
}

ResponseMeta schemaMeta() {
  ResponseMeta Meta;
  Meta.Format = SchemaFormat{"n", R"({"type":"object"})", "d", true};
  return Meta;
}

// A response whose agent accepted the run, and its frames.
struct Reply {
  explicit Reply(ResponseMeta Meta = {})
      : Builder(std::move(Meta), [this](std::string Frame) {
          Frames.push_back(std::move(Frame));
        }) {
    Builder.accepted();
  }

  // Checks each frame and returns the data of all.
  std::vector<JsonDoc> events() const {
    std::vector<JsonDoc> Out;
    for (const auto &Frame : Frames) {
      Out.push_back(parsed("{}"));
      const size_t Line = Frame.find('\n');
      EXPECT_EQ(Frame.substr(0, 7), "event: ");
      EXPECT_EQ(Frame.substr(Line, 7), "\ndata: ");
      EXPECT_EQ(Frame.substr(Frame.size() - 2), "\n\n");
      EXPECT_EQ(std::count(Frame.begin(), Frame.end(), '\n'), 3) << Frame;
      EXPECT_EQ(Frame.find('\r'), std::string::npos) << Frame;
      Out.back() = parsed(Frame.substr(Line + 7, Frame.size() - Line - 9));
      EXPECT_EQ(at(Out.back(), "/type"), '"' + Frame.substr(7, Line - 7) + '"');
      EXPECT_EQ(at(Out.back(), "/sequence_number"),
                std::to_string(Out.size() - 1));
    }
    return Out;
  }

  // The event types from Begin on, without "response.".
  std::string types(size_t Begin = 2) const {
    std::string Out;
    for (size_t I = Begin; I < Frames.size(); ++I) {
      Out += Out.empty() ? "" : " ";
      Out += Frames[I].substr(16, Frames[I].find('\n') - 16);
    }
    return Out;
  }

  // The values at a pointer in all events that have it.
  std::string all(std::string_view Pointer) const {
    std::string Out;
    for (const auto &Event : events()) {
      const auto Value = at(Event, Pointer);
      if (Value != "(none)") {
        Out += (Out.empty() ? "" : " ") + Value;
      }
    }
    return Out;
  }

  JsonDoc object() const { return parsed(Builder.object()); }
  std::string get(std::string_view Pointer) const {
    return at(object(), Pointer);
  }

  std::vector<std::string> Frames;
  ResponseBuilder Builder;
};

const std::string Opened = "output_item.added content_part.added";
const std::string Closed =
    "output_text.done content_part.done output_item.done";
const std::string Whole = Opened + " output_text.delta " + Closed;

// Test a run with one step.
// 1. The order of the events, and the ids and indices that join them.
// 2. The object, which is also in the last event.
// 3. A builder without Emit.
TEST(AgentServeApiTest, OneStep) {
  const auto Drive = [](ResponseBuilder &Builder) {
    Builder.event(delta("He"
                        "l"));
    Builder.event(delta(""));
    Builder.event(delta("lo"));
    Builder.event(assistant({TextContent{"Hello"}}));
    auto Outcome = finished(Finish::Kind::Done, {TextContent{"Hello"}});
    Outcome.Counts.Tokens = {10, 4, 1, 5, 2};
    Outcome.Model = ServedModel{"main", "served"};
    Builder.outcome(Outcome);
  };
  ResponseMeta Meta;
  Meta.Id = newResponseId();
  Meta.Model = "asked";
  EXPECT_EQ(Meta.Id.size(), 37U);
  EXPECT_EQ(Meta.Id.substr(0, 5), "resp_");
  EXPECT_EQ(Meta.Id.find_first_not_of("0123456789abcdef", 5),
            std::string::npos);
  EXPECT_NE(Meta.Id, newResponseId());
  Reply R(Meta);
  EXPECT_FALSE(R.Builder.ended());
  Drive(R.Builder);
  EXPECT_TRUE(R.Builder.ended());
  // 1. The order of the events, and the ids and indices that join them.
  EXPECT_EQ(R.types(0), "created in_progress " + Opened +
                            " output_text.delta output_text.delta " + Closed +
                            " completed");
  const auto Events = R.events();
  ASSERT_EQ(Events.size(), 10U);
  EXPECT_EQ(at(Events[0], "/response/status"), R"("in_progress")");
  EXPECT_EQ(at(Events[1], "/response/model"), R"("asked")");
  const auto ItemId = at(Events[2], "/item/id");
  EXPECT_EQ(ItemId.size(), 38U);
  EXPECT_EQ(ItemId.substr(0, 5), "\"msg_");
  EXPECT_EQ(at(Events[2], "/item"),
            R"({"id":)" + ItemId +
                R"(,"type":"message","status":"in_progress",)"
                R"("role":"assistant","content":[]})");
  for (size_t I = 3; I < 8; ++I) {
    EXPECT_EQ(at(Events[I], "/item_id"), ItemId);
    EXPECT_EQ(at(Events[I], "/output_index"), "0");
    EXPECT_EQ(at(Events[I], "/content_index"), "0");
  }
  EXPECT_EQ(at(Events[3], "/part/text"), R"("")");
  EXPECT_EQ(at(Events[4], "/delta") + at(Events[5], "/delta"), R"("He)"
                                                               R"(l""lo")");
  EXPECT_EQ(at(Events[6], "/text"), R"("Hello")");
  EXPECT_EQ(at(Events[7], "/part/text"), R"("Hello")");
  EXPECT_EQ(at(Events[8], "/item/phase"), R"("final_answer")");
  // 2. The object, which is also in the last event.
  EXPECT_EQ(at(Events[9], "/response"), minify(R.object().root()));
  EXPECT_EQ(R.get("/status"), R"("completed")");
  EXPECT_EQ(R.get("/model"), R"("served")");
  EXPECT_EQ(R.get("/output/0"), at(Events[8], "/item"));
  EXPECT_EQ(R.get("/output/0/status"), R"("completed")");
  EXPECT_EQ(R.get("/output/0/content/0/text"), R"("Hello")");
  EXPECT_EQ(R.get("/output/0/content/1"), "(none)");
  EXPECT_EQ(R.get("/output/1"), "(none)");
  EXPECT_EQ(R.get("/usage"),
            R"({"input_tokens":10,)"
            R"("input_tokens_details":{"cached_tokens":4,)"
            R"("cache_write_tokens":1},)"
            R"("output_tokens":5,)"
            R"("output_tokens_details":{"reasoning_tokens":2},)"
            R"("total_tokens":15})");
  // 3. A builder without Emit.
  ResponseBuilder Silent(Meta, {});
  Silent.accepted();
  Drive(Silent);
  EXPECT_EQ(at(parsed(Silent.object()), "/output/0/content"),
            R.get("/output/0/content"));
}

// Test the messages of the steps.
// 1. A tool call with text, a tool step and a final step.
// 2. A tool call without text, and events that send nothing.
// 3. A step without deltas.
// 4. A step whose text differs from the deltas.
// 5. The reply of the outcome.
// 6. Open deltas when the outcome arrives.
// 7. A refusal, alone and after text.
// 8. Cited text with and without a URL.
TEST(AgentServeApiTest, Steps) {
  using Declined = WasmEdge::Agent::Refusal;
  // 1. A tool call with text, a tool step and a final step.
  {
    Reply R;
    R.Builder.event(delta("Look"));
    R.Builder.event(
        assistant({TextContent{"Look"}, ToolCall{"c", "t", {false, "{}"}}}));
    R.Builder.event(toolStep());
    R.Builder.event(delta("Done"));
    R.Builder.event(assistant({TextContent{"Done"}}));
    R.Builder.outcome(finished(Finish::Kind::Done, {TextContent{"Done"}}));
    EXPECT_EQ(R.types(), Whole + " " + Whole + " completed");
    EXPECT_EQ(R.all("/output_index"), "0 0 0 0 0 0 1 1 1 1 1 1");
    EXPECT_EQ(R.all("/item/phase"), R"("commentary" "final_answer")");
    EXPECT_EQ(R.get("/output/0/phase"), R"("commentary")");
    EXPECT_EQ(R.get("/output/1/phase"), R"("final_answer")");
    EXPECT_NE(R.get("/output/0/id"), R.get("/output/1/id"));
  }
  // 2. A tool call without text, and events that send nothing.
  {
    Reply R;
    R.Builder.event(assistant({ToolCall{"c", "t", {false, "{}"}}}));
    R.Builder.event(toolStep());
    for (const auto Kind : {RunEvent::Kind::ReasoningDelta,
                            RunEvent::Kind::Counts, RunEvent::Kind::Compacted,
                            RunEvent::Kind::Plan, RunEvent::Kind::Other}) {
      RunEvent Event;
      Event.Case = Kind;
      Event.Text = "hidden";
      R.Builder.event(Event);
    }
    EXPECT_EQ(R.types(), "");
    EXPECT_EQ(R.get("/output"), "[]");
  }
  // 3. A step without deltas.
  {
    Reply R;
    R.Builder.event(assistant({TextContent{"a "}, TextContent{"b"}}));
    EXPECT_EQ(R.types(), Whole);
    EXPECT_EQ(R.all("/delta"), R"("a b")");
  }
  // 4. A step whose text differs from the deltas.
  {
    Reply R;
    R.Builder.event(delta("draft"));
    R.Builder.event(assistant({TextContent{"final"}}));
    EXPECT_EQ(R.types(), Whole);
    EXPECT_EQ(R.all("/delta"), R"("draft")");
    EXPECT_EQ(R.all("/text"), R"("final")");
    EXPECT_EQ(R.all("/item/content/0/text"), R"("final")");
    // A step without text closes the message too.
    R.Builder.event(delta("draft"));
    R.Builder.event(assistant({ToolCall{"c", "t", {false, "{}"}}}));
    EXPECT_EQ(R.types(), Whole + " " + Whole);
    EXPECT_EQ(R.get("/output/1/content/0/text"), R"("")");
  }
  // 5. The reply of the outcome.
  {
    Reply R;
    R.Builder.event(assistant({TextContent{"step"}}));
    R.Builder.outcome(finished(Finish::Kind::Done,
                               {TextContent{"re"}, OpaqueBlock{"k", "{}"},
                                CitedReplyText{"ply", {}}, StepOther{"x"}}));
    EXPECT_EQ(R.types(), Whole + " " + Whole + " completed");
    EXPECT_EQ(R.get("/output/1/content/0/text"), R"("reply")");
    EXPECT_EQ(R.get("/output/1/phase"), R"("final_answer")");
    // The text of the last step, in other parts.
    Reply Same;
    Same.Builder.event(assistant({TextContent{"step"}}));
    Same.Builder.outcome(
        finished(Finish::Kind::Done, {TextContent{"st"}, TextContent{"ep"}}));
    EXPECT_EQ(Same.types(), Whole + " completed");
  }
  // 6. Open deltas when the outcome arrives.
  {
    Reply R;
    R.Builder.event(delta("dra"));
    R.Builder.outcome(finished(Finish::Kind::Done, {TextContent{"reply"}}));
    EXPECT_EQ(R.types(), Whole + " completed");
    EXPECT_EQ(R.get("/output/0/content/0/text"), R"("reply")");
    EXPECT_EQ(R.get("/output/0/status"), R"("completed")");
    Reply Silent;
    Silent.Builder.event(delta("dra"));
    Silent.Builder.outcome(finished(Finish::Kind::MaxSteps));
    EXPECT_EQ(Silent.types(), Whole + " incomplete");
    EXPECT_EQ(Silent.get("/output/0/content/0/text"), R"("dra")");
    EXPECT_EQ(Silent.get("/output/0/status"), R"("completed")");
  }
  // 7. A refusal, alone and after text.
  {
    const auto Refused = "content_part.added refusal.delta refusal.done "
                         "content_part.done"s;
    Reply R;
    R.Builder.event(assistant({Declined{"no"}}));
    R.Builder.outcome(finished(Finish::Kind::Refusal, {Declined{"no"}}));
    EXPECT_EQ(R.types(),
              "output_item.added " + Refused + " output_item.done completed");
    EXPECT_EQ(R.all("/delta"), R"("no")");
    EXPECT_EQ(R.all("/refusal"), R"("no")");
    EXPECT_EQ(R.all("/content_index"), "0 0 0 0");
    EXPECT_EQ(R.get("/output/0/content"),
              R"([{"type":"refusal","refusal":"no"}])");
    Reply Mixed;
    Mixed.Builder.event(delta("well"));
    Mixed.Builder.event(assistant({TextContent{"well"}, Declined{"no"}}));
    EXPECT_EQ(Mixed.types(),
              Opened +
                  " output_text.delta output_text.done content_part.done " +
                  Refused + " output_item.done");
    EXPECT_EQ(Mixed.all("/content_index"), "0 0 0 0 1 1 1 1");
    EXPECT_EQ(Mixed.get("/output/0/content/1/refusal"), R"("no")");
  }
  // 8. Cited text with and without a URL.
  {
    // The offsets of the agent count bytes, and those of the reply characters.
    const std::vector<Citation> Cites = {
        {"http://a/", "A", {}, std::make_pair(2U, 5U)},
        {{}, "no url", "quote", {}},
        {"http://b/", {}, {}, {}},
        {"http://c/", "C", {}, std::make_pair(3U, 99U)},
        {"http://d/", "D", {}, std::make_pair(4U, 3U)}};
    const auto Annotation = [](std::string Url, std::string Title, int Start,
                               int End) {
      return R"({"type":"url_citation","start_index":)" +
             std::to_string(Start) + R"(,"end_index":)" + std::to_string(End) +
             R"(,"url":")" + Url + R"(","title":")" + Title + R"("})";
    };
    // The second part starts at character 3 and has 4 characters.
    const auto Want = "[" + Annotation("http://a/", "A", 4, 6) + "," +
                      Annotation("http://b/", "", 3, 7) + "," +
                      Annotation("http://c/", "C", 3, 7) + "," +
                      Annotation("http://d/", "D", 3, 7) + "]";
    Reply R;
    R.Builder.outcome(finished(Finish::Kind::Done,
                               {TextContent{wide(3)},
                                CitedReplyText{wide(1) + "a" + wide(2), Cites},
                                TextContent{"z"}}));
    EXPECT_EQ(R.get("/output/0/content/0/annotations"), Want);
    EXPECT_EQ(R.all("/item/content/0/annotations"), Want);
    Reply Step;
    auto Event =
        assistant({TextContent{wide(3)}, TextContent{wide(1) + "a" + wide(2)}});
    std::get<AssistantMessage>(Event.StepValue.Content).Content[1].Citations =
        Cites;
    Step.Builder.event(Event);
    EXPECT_EQ(Step.get("/output/0/content/0/annotations"), Want);
    Reply Plain;
    Plain.Builder.outcome(
        finished(Finish::Kind::Done, {CitedReplyText{"text", {Cites[1]}}}));
    EXPECT_EQ(Plain.get("/output/0/content/0/annotations"), "[]");
    EXPECT_EQ(Plain.get("/output/0/content/0/text"), R"("text")");
  }
}

// Test the ends of a run.
// 1. Each finish of an outcome.
// 2. Each run error.
// 3. A stop and a failure of the server.
// 4. An end in the middle of a message.
// 5. Calls after the end.
TEST(AgentServeApiTest, Ends) {
  // 1. Each finish of an outcome.
  {
    using K = Finish::Kind;
    const std::vector<std::pair<K, std::string>> Cases = {
        {K::Done, ""},
        {K::InputRequired, ""},
        {K::Refusal, ""},
        {K::MaxSteps, "max_steps"},
        {K::MaxTotalTokens, "max_output_tokens"},
        {K::MaxDuration, "max_duration"},
        {K::ContentFilter, "content_filter"},
        {K::Other, "other"}};
    for (const auto &[Case, Reason] : Cases) {
      Reply R;
      R.Builder.outcome(finished(Case));
      const std::string Status = Reason.empty() ? "completed" : "incomplete";
      EXPECT_EQ(R.types(), Status);
      EXPECT_EQ(R.get("/status"), '"' + Status + '"');
      EXPECT_EQ(R.get("/incomplete_details"),
                Reason.empty() ? "null" : R"({"reason":")" + Reason + R"("})");
      EXPECT_EQ(R.get("/error"), "null");
    }
  }
  // 2. Each run error.
  {
    using K = RunError::Kind;
    const std::vector<std::pair<K, std::string>> Cases = {
        {K::Cancelled, "agent_failed"},
        {K::NoModel, "no_model"},
        {K::ModelRefused, "model_refused"},
        {K::ModelFailed, "model_failed"},
        {K::NotRecorded, "not_recorded"},
        {K::Superseded, "superseded"},
        {K::OutputRejected, "output_rejected"},
        {K::Failed, "agent_failed"},
        {K::Other, "agent_failed"}};
    const auto Expect = [](const RunError &Error, const std::string &Code) {
      Reply R;
      R.Builder.error(Error);
      EXPECT_EQ(R.types(), "failed");
      EXPECT_EQ(R.get("/status"), R"("failed")");
      EXPECT_EQ(R.get("/error/code"), '"' + Code + '"');
      EXPECT_EQ(R.get("/incomplete_details"), "null");
      return R.get("/error/message");
    };
    for (const auto &[Case, Code] : Cases) {
      RunError Error;
      Error.Case = Case;
      Expect(Error, Code);
    }
    RunError Error;
    Error.Case = K::ModelRefused;
    Error.Refused.Case = RequestError::Kind::RateLimited;
    Error.Refused.Rate.Detail = "slow down";
    EXPECT_EQ(Expect(Error, "rate_limit_exceeded"),
              R"("model-refused: rate-limited: slow down")");
    Error.Refused.Case = RequestError::Kind::ContextLengthExceeded;
    Expect(Error, "context_length_exceeded");
    Error.Case = K::ModelFailed;
    Error.Failure.Case = GenerationError::Kind::RateLimited;
    Expect(Error, "rate_limit_exceeded");
    Error.Failure.Case = GenerationError::Kind::ContextLengthExceeded;
    Expect(Error, "context_length_exceeded");
  }
  // 3. A stop and a failure of the server.
  {
    Reply R;
    R.Builder.cancelled();
    EXPECT_EQ(R.types(), "failed");
    EXPECT_EQ(R.get("/status"), R"("cancelled")");
    EXPECT_EQ(R.get("/error/code"), R"("cancelled")");
    Reply Late;
    Late.Builder.failed("deadline", "too late");
    EXPECT_EQ(Late.types(), "failed");
    EXPECT_EQ(Late.get("/status"), R"("failed")");
    EXPECT_EQ(Late.get("/error"),
              R"({"code":"deadline","message":"too late"})");
  }
  // 4. An end in the middle of a message.
  {
    Reply R;
    R.Builder.event(delta("so "));
    R.Builder.event(delta("far"));
    EXPECT_EQ(R.get("/output/0/status"), R"("in_progress")");
    R.Builder.cancelled();
    EXPECT_EQ(R.types(), Opened + " output_text.delta output_text.delta " +
                             Closed + " failed");
    EXPECT_EQ(R.all("/text"), R"("so far")");
    EXPECT_EQ(R.all("/item/status"), R"("in_progress" "incomplete")");
    EXPECT_EQ(R.get("/output/0/status"), R"("incomplete")");
    EXPECT_EQ(R.get("/output/0/content/0/text"), R"("so far")");
    EXPECT_EQ(R.get("/output/0/phase"), "(none)");
  }
  // 5. Calls after the end.
  {
    Reply R;
    R.Builder.failed("deadline", "too late");
    const auto Object = R.Builder.object();
    const size_t Count = R.Frames.size();
    R.Builder.event(delta("more"));
    R.Builder.event(assistant({TextContent{"more"}}));
    R.Builder.outcome(finished(Finish::Kind::Done, {TextContent{"more"}}));
    R.Builder.error({});
    R.Builder.cancelled();
    R.Builder.failed("agent_failed", "again");
    EXPECT_EQ(R.Frames.size(), Count);
    EXPECT_EQ(R.Builder.object(), Object);
  }
}

// Test a run with a json_schema format.
// 1. Two steps and a structured reply.
// 2. A done run without JSON, or with broken JSON.
// 3. A limit and a refusal.
// 4. An end without an outcome.
TEST(AgentServeApiTest, Schema) {
  const auto Drive = [](Reply &R) {
    R.Builder.event(delta("Look"));
    R.Builder.event(
        assistant({TextContent{"Look"}, ToolCall{"c", "t", {false, "{}"}}}));
    R.Builder.event(delta("{}"));
    R.Builder.event(assistant({TextContent{"{}"}}));
    EXPECT_EQ(R.types(), "");
  };
  // 1. Two steps and a structured reply.
  {
    Reply R(schemaMeta());
    Drive(R);
    // The text is the JSON value, not the reply that it comes from.
    auto Outcome = finished(Finish::Kind::Done, {TextContent{" {} "}});
    Outcome.Structured = "{}";
    R.Builder.outcome(Outcome);
    EXPECT_EQ(R.types(), Whole + " completed");
    EXPECT_EQ(R.get("/output/0/content/0/text"), R"("{}")");
    EXPECT_EQ(R.get("/output/0/phase"), R"("final_answer")");
    EXPECT_EQ(R.get("/output/1"), "(none)");
  }
  // 2. A done run without JSON, or with broken JSON.
  for (const auto &Structured :
       {std::optional<std::string>(), std::optional<std::string>("{")}) {
    Reply R(schemaMeta());
    Drive(R);
    auto Outcome = finished(Finish::Kind::Done, {TextContent{"text"}});
    Outcome.Structured = Structured;
    R.Builder.outcome(Outcome);
    EXPECT_EQ(R.types(), Whole + " failed");
    EXPECT_EQ(R.get("/status"), R"("failed")");
    EXPECT_EQ(R.get("/error/code"), R"("output_rejected")");
  }
  // 3. A limit and a refusal.
  {
    Reply R(schemaMeta());
    R.Builder.outcome(finished(Finish::Kind::MaxSteps));
    EXPECT_EQ(R.types(), "incomplete");
    EXPECT_EQ(R.get("/error"), "null");
    Reply Refused(schemaMeta());
    Refused.Builder.outcome(
        finished(Finish::Kind::Refusal, {WasmEdge::Agent::Refusal{"no"}}));
    EXPECT_EQ(Refused.get("/status"), R"("completed")");
    EXPECT_EQ(Refused.get("/output/0/content/0/refusal"), R"("no")");
  }
  // 4. An end without an outcome.
  {
    Reply R(schemaMeta());
    R.Builder.event(delta("{"));
    R.Builder.cancelled();
    EXPECT_EQ(R.types(), "failed");
    EXPECT_EQ(R.get("/output"), "[]");
  }
}

// Test the fields of the response object.
// 1. A run without output.
// 2. The usage.
// 3. The text format.
// 4. Text that could break a frame.
TEST(AgentServeApiTest, Object) {
  // 1. A run without output.
  {
    ResponseMeta Meta;
    Meta.Id = "resp_1";
    Meta.CreatedAt = 1766900000;
    Meta.Model = "m";
    Meta.Metadata = {{"z", "1"}, {"a", "\"2\""}};
    Reply R(Meta);
    EXPECT_EQ(R.Builder.object(),
              R"({"id":"resp_1","object":"response","created_at":1766900000,)"
              R"("status":"in_progress","model":"m","output":[],"error":null,)"
              R"("incomplete_details":null,"instructions":null,)"
              R"("metadata":{"z":"1","a":"\"2\""},"usage":null,)"
              R"("parallel_tool_calls":true,"tool_choice":"auto","tools":[],)"
              R"("temperature":null,"top_p":null,"previous_response_id":null,)"
              R"("text":{"format":{"type":"text"}}})");
    R.Builder.outcome(finished(Finish::Kind::Done));
    EXPECT_EQ(R.get("/model"), R"("m")");
  }
  // 2. The usage.
  {
    Reply R;
    RunEvent Event;
    Event.Case = RunEvent::Kind::Counts;
    Event.CountsValue.Tokens.PromptTokens = UINT32_MAX;
    R.Builder.event(Event);
    Event.CountsValue.Tokens.CompletionTokens = 1;
    R.Builder.event(Event);
    R.Builder.failed("agent_failed", "trap");
    EXPECT_EQ(R.get("/usage"),
              R"({"input_tokens":4294967295,)"
              R"("input_tokens_details":{"cached_tokens":0,)"
              R"("cache_write_tokens":0},)"
              R"("output_tokens":1,)"
              R"("output_tokens_details":{"reasoning_tokens":0},)"
              R"("total_tokens":4294967296})");
    Reply None;
    None.Builder.outcome(finished(Finish::Kind::Done));
    EXPECT_EQ(None.get("/usage"), "null");
  }
  // 3. The text format.
  {
    EXPECT_EQ(Reply(schemaMeta()).get("/text"),
              R"({"format":{"type":"json_schema","name":"n",)"
              R"("schema":{"type":"object"},"description":"d",)"
              R"("strict":true}})");
    ResponseMeta Short;
    Short.Format = SchemaFormat{"n", "{}", {}, {}};
    EXPECT_EQ(Reply(Short).get("/text/format"),
              R"({"type":"json_schema","name":"n","schema":{}})");
  }
  // 4. Text that could break a frame.
  {
    const auto Text = "\xff\"\r\n\n\ndata: x\n\nevent: y\0\x1b"s;
    const auto Want = "\"\xef\xbf\xbd"
                      R"(\"\r\n\n\ndata: x\n\nevent: y\u0000\u001b")";
    Reply R;
    R.Builder.event(delta(Text));
    R.Builder.event(assistant({TextContent{Text}}));
    R.Builder.failed(Text, Text);
    EXPECT_EQ(R.types(), Whole + " failed");
    EXPECT_EQ(R.all("/delta"), Want);
    EXPECT_EQ(R.get("/output/0/content/0/text"), Want);
    EXPECT_EQ(R.get("/error/message"), Want);
    // A character that is split between two deltas.
    Reply Split;
    Split.Builder.event(delta("\xc3"));
    Split.Builder.event(delta("\xa9"));
    EXPECT_EQ(Split.all("/delta"), "\"\xef\xbf\xbd\" \"\xef\xbf\xbd\"");
    Split.Builder.cancelled();
    EXPECT_EQ(Split.all("/text"), '"' + wide(1) + '"');
  }
}

} // namespace
