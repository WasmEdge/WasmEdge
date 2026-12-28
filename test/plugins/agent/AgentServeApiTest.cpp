// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/jsonread.h"
#include "options/options.h"
#include "serve/httprequest.h"
#include "serve/runrequest.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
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

} // namespace
