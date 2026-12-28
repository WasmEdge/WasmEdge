// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "options/options.h"
#include "plugin/agent/command.h"
#include "serve/httpserver.h"

#include <array>
#include <cstdlib>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace {

using namespace WasmEdge::Agent;
using namespace std::literals;

AgentOptions boundOptions() {
  AgentOptions Options;
  auto Binding = parseModelSpec("default=openai:gpt-4o");
  Options.Models.push_back(*Binding);
  return Options;
}

// Test parseModelSpec.
// 1. A plain binding has no URL.
// 2. A URL after the last '@' is split off.
// 3. An '@' in the model stays when a URL follows.
// 4. An '@' before another scheme stays in the model.
// 5. Malformed values are errors.
TEST(AgentOptionsTest, ModelSpec) {
  // 1. A plain binding has no URL.
  {
    auto Res = parseModelSpec("default=openai:gpt-4o");
    ASSERT_TRUE(Res);
    EXPECT_EQ(Res->Alias, "default");
    EXPECT_EQ(Res->Kind, Provider::OpenAI);
    EXPECT_EQ(Res->Model, "gpt-4o");
    EXPECT_FALSE(Res->Url);
  }
  // 2. A URL after the last '@' is split off.
  {
    auto Res = parseModelSpec("local=openai:llama3@http://127.0.0.1:8080/v1");
    ASSERT_TRUE(Res);
    EXPECT_EQ(Res->Model, "llama3");
    EXPECT_EQ(Res->Url, "http://127.0.0.1:8080/v1");
  }
  // 3. An '@' in the model stays when a URL follows.
  {
    auto Res = parseModelSpec("a=anthropic:claude@x@https://h/v1");
    ASSERT_TRUE(Res);
    EXPECT_EQ(Res->Kind, Provider::Anthropic);
    EXPECT_EQ(Res->Model, "claude@x");
    EXPECT_EQ(Res->Url, "https://h/v1");
  }
  // 4. An '@' before another scheme stays in the model.
  {
    auto Res = parseModelSpec("a=openai:m@ftp://h");
    ASSERT_TRUE(Res);
    EXPECT_EQ(Res->Model, "m@ftp://h");
    EXPECT_FALSE(Res->Url);
  }
  // 5. Malformed values are errors.
  for (const char *Bad :
       {"openai:gpt-4o", "=openai:m", "a=gemini:m", "a=openai:", "a=openai"}) {
    EXPECT_FALSE(parseModelSpec(Bad)) << Bad;
  }
}

// Test applyModelInfo.
// 1. A number key sets its field.
// 2. The format list sets bits, and an empty value sets none.
// 3. The reasoning key sets a flag.
// 4. The api key selects the API of an openai model.
// 5. Bad values, unbound aliases and repeated keys are errors.
TEST(AgentOptionsTest, ModelInfo) {
  // 1. A number key sets its field.
  {
    auto Options = boundOptions();
    ASSERT_TRUE(applyModelInfo("default:context-length=128000", Options));
    ASSERT_TRUE(applyModelInfo("default:max-output=4096", Options));
    EXPECT_EQ(Options.Infos["default"].ContextLength, 128000U);
    EXPECT_EQ(Options.Infos["default"].MaxOutput, 4096U);
  }
  // 2. The format list sets bits, and an empty value sets none.
  {
    auto Options = boundOptions();
    ASSERT_TRUE(
        applyModelInfo("default:response-formats=text,json-schema", Options));
    EXPECT_EQ(Options.Infos["default"].ResponseFormats, 5U);
    auto Empty = boundOptions();
    ASSERT_TRUE(applyModelInfo("default:response-formats=", Empty));
    EXPECT_EQ(Empty.Infos["default"].ResponseFormats, 0U);
  }
  // 3. The reasoning key sets a flag.
  {
    auto Options = boundOptions();
    ASSERT_TRUE(applyModelInfo("default:reasoning=true", Options));
    EXPECT_EQ(Options.Infos["default"].Reasoning, true);
  }
  // 4. The api key selects the API of an openai model.
  {
    const std::pair<const char *, OpenAIApi> Values[] = {
        {"default:api=auto", OpenAIApi::Auto},
        {"default:api=responses", OpenAIApi::Responses},
        {"default:api=chat", OpenAIApi::Chat}};
    for (const auto &[Arg, Api] : Values) {
      auto Options = boundOptions();
      ASSERT_TRUE(applyModelInfo(Arg, Options)) << Arg;
      EXPECT_EQ(Options.Infos["default"].Api, Api) << Arg;
      EXPECT_FALSE(applyModelInfo("default:api=auto", Options)) << Arg;
    }
    auto Options = boundOptions();
    Options.Models.push_back(*parseModelSpec("c=anthropic:claude-opus-5-5"));
    auto Res = applyModelInfo("c:api=chat", Options);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), "api is only for openai models, 'c' is not one");
  }
  // 5. Bad values, unbound aliases and repeated keys are errors.
  for (const char *Bad :
       {"other:reasoning=true", "default:color=red",
        "default:context-length=-1", "default:context-length=4294967296",
        "default:reasoning=yes", "default:api=x",
        "default:api=", "default:response-formats=text,,html",
        "default:context-length", "default"}) {
    auto Options = boundOptions();
    EXPECT_FALSE(applyModelInfo(Bad, Options)) << Bad;
  }
  {
    auto Options = boundOptions();
    ASSERT_TRUE(applyModelInfo("default:context-length=1", Options));
    EXPECT_FALSE(applyModelInfo("default:context-length=2", Options));
  }
}

// Test parseToolSpec.
// 1. A bare path gives only the path.
// 2. The docs and the allowed hosts are kept.
// 3. The dir grants take the three forms.
// 4. Bad specs are errors.
TEST(AgentOptionsTest, ToolSpec) {
  // 1. A bare path gives only the path.
  {
    auto Res = parseToolSpec("units.wasm");
    ASSERT_TRUE(Res);
    EXPECT_EQ(Res->Path, "units.wasm");
    EXPECT_FALSE(Res->Docs);
    EXPECT_TRUE(Res->AllowHosts.empty());
    EXPECT_TRUE(Res->Dirs.empty());
  }
  // 2. The docs and the allowed hosts are kept.
  {
    auto Res = parseToolSpec("t.wasm,docs=t-wit.wasm,allow-host=api.example."
                             "com,allow-host=10.0.0.1");
    ASSERT_TRUE(Res);
    EXPECT_EQ(Res->Docs, "t-wit.wasm");
    ASSERT_EQ(Res->AllowHosts.size(), 2U);
    EXPECT_EQ(Res->AllowHosts[0], "api.example.com");
    EXPECT_EQ(Res->AllowHosts[1], "10.0.0.1");
  }
  // 3. The dir grants take the three forms.
  {
    auto Plain = parseToolSpec("t.wasm,dir=/data");
    ASSERT_TRUE(Plain);
    ASSERT_EQ(Plain->Dirs.size(), 1U);
    EXPECT_EQ(Plain->Dirs[0].HostDir, "/data");
    EXPECT_EQ(Plain->Dirs[0].GuestDir, "/data");
    EXPECT_FALSE(Plain->Dirs[0].ReadOnly);
    auto Mapped = parseToolSpec("t.wasm,dir=/data:/mnt:ro");
    ASSERT_TRUE(Mapped);
    EXPECT_EQ(Mapped->Dirs[0].GuestDir, "/mnt");
    EXPECT_TRUE(Mapped->Dirs[0].ReadOnly);
    auto ReadOnly = parseToolSpec("t.wasm,dir=/data:ro");
    ASSERT_TRUE(ReadOnly);
    EXPECT_EQ(ReadOnly->Dirs[0].HostDir, "/data");
    EXPECT_EQ(ReadOnly->Dirs[0].GuestDir, "/data");
    EXPECT_TRUE(ReadOnly->Dirs[0].ReadOnly);
  }
  // 4. Bad specs are errors.
  for (const char *Bad :
       {",docs=a", "t.wasm,docs=a,docs=b", "t.wasm,color=red", "t.wasm,dir",
        "t.wasm,dir=a:b:c:ro", "t.wasm,allow-host=", "t.wasm,allow-host=a b"}) {
    EXPECT_FALSE(parseToolSpec(Bad)) << Bad;
  }
}

// Test isValidSessionName.
// 1. Letters, digits, dot, dash and underscore are valid.
// 2. Empty, dot, dotdot, separators and long names are not.
TEST(AgentOptionsTest, SessionName) {
  // 1. Letters, digits, dot, dash and underscore are valid.
  for (const std::string &Good :
       {"default"s, "work-1"s, "a.b_c"s, std::string(128, 'a')}) {
    EXPECT_TRUE(isValidSessionName(Good)) << Good;
  }
  // 2. Empty, dot, dotdot, separators and long names are not.
  for (const std::string &Bad :
       {""s, "."s, ".."s, "a..b"s, "../x"s, "a/b"s, "a\\b"s, "a b"s,
        std::string(129, 'a'), "\xC3\xBC"s}) {
    EXPECT_FALSE(isValidSessionName(Bad)) << Bad;
  }
}

// Test defaultSessionDir.
// 1. An absolute XDG_STATE_HOME wins.
// 2. A relative XDG_STATE_HOME is ignored.
// 3. No usable value gives nothing.
TEST(AgentOptionsTest, DefaultSessionDir) {
#if defined(__APPLE__)
  const std::filesystem::path HomeDefault =
      "/home/u/Library/Application Support/wasmedge/agent";
#else
  const std::filesystem::path HomeDefault =
      "/home/u/.local/state/wasmedge/agent";
#endif
  // 1. An absolute XDG_STATE_HOME wins.
  EXPECT_EQ(defaultSessionDir("/state"sv, "/home/u"sv),
            std::filesystem::path("/state/wasmedge/agent"));
  // 2. A relative XDG_STATE_HOME is ignored.
  EXPECT_EQ(defaultSessionDir("state"sv, "/home/u"sv), HomeDefault);
  // 3. No usable value gives nothing.
  EXPECT_EQ(defaultSessionDir(std::nullopt, std::nullopt), std::nullopt);
}

// Test parseServeAddress.
// 1. A name, an IPv4 address or an IPv6 address in brackets, with a port.
// 2. Malformed values are errors that name the option.
TEST(AgentOptionsTest, ServeAddress) {
  // 1. A name, an IPv4 address or an IPv6 address in brackets, with a port.
  for (const auto &[Text, Host, Port] :
       {std::tuple{"127.0.0.1:0"sv, "127.0.0.1"sv, 0},
        {"localhost:8080"sv, "localhost"sv, 8080},
        {"[::1]:80"sv, "::1"sv, 80},
        {"0.0.0.0:65535"sv, "0.0.0.0"sv, 65535}}) {
    const auto Res = parseServeAddress(Text);
    ASSERT_TRUE(Res) << Res.error();
    EXPECT_EQ(Res->Host, Host);
    EXPECT_EQ(Res->Port, Port);
  }
  // 2. Malformed values are errors that name the option.
  for (const auto Text : {""sv, "8080"sv, ":80"sv, "host:"sv, "host:65536"sv,
                          "host:+1"sv, "host:8 "sv, "::1:80"sv, "[::1]"sv,
                          "[::1]80"sv, "[]:80"sv, "[host]:80"sv, "[::1:80"sv}) {
    const auto Res = parseServeAddress(Text);
    ASSERT_FALSE(Res) << Text;
    EXPECT_NE(Res.error().find("--serve"), std::string::npos) << Res.error();
  }
}

// Test the agent command options.
// 1. No positional argument is an error.
// 2. Three positional arguments are an error.
// 3. --run-id needs a message.
// 4. A bad session name is an error.
// 5. Numbers out of range are errors.
// 6. --model-info needs a bound alias.
// 7. Option errors come first without HOME and XDG_STATE_HOME.
TEST(AgentOptionsTest, Command) {
  auto Run = [](std::vector<const char *> Args, std::string &Err) {
    Args.insert(Args.begin(), "agent");
    testing::internal::CaptureStderr();
    int Code = command(static_cast<int>(Args.size()), Args.data());
    Err = testing::internal::GetCapturedStderr();
    return Code;
  };
  std::string Err;
  // 1. No positional argument is an error.
  EXPECT_EQ(Run({}, Err), 2);
  EXPECT_EQ(Err.rfind("wasmedge agent: ", 0), 0U) << Err;
  // 2. Three positional arguments are an error.
  EXPECT_EQ(Run({"a.wasm", "hi", "extra"}, Err), 2);
  EXPECT_EQ(Err.rfind("wasmedge agent: ", 0), 0U) << Err;
  // 3. --run-id needs a message.
  EXPECT_EQ(Run({"--run-id", "r1", "a.wasm"}, Err), 2);
  EXPECT_EQ(Err,
            "wasmedge agent: --run-id needs a message on the command line\n");
  // 4. A bad session name is an error.
  EXPECT_EQ(Run({"--session", "../x", "a.wasm", "hi"}, Err), 2);
  EXPECT_EQ(Err.rfind("wasmedge agent: ", 0), 0U) << Err;
  // 5. Numbers out of range are errors.
  EXPECT_EQ(Run({"--max-duration", "0", "a.wasm", "hi"}, Err), 2);
  EXPECT_EQ(Err.rfind("wasmedge agent: ", 0), 0U) << Err;
  EXPECT_EQ(Run({"--max-steps", "4294967296", "a.wasm", "hi"}, Err), 2);
  EXPECT_EQ(Err.rfind("wasmedge agent: ", 0), 0U) << Err;
  // 6. --model-info needs a bound alias.
  EXPECT_EQ(Run({"--model-info", "x:reasoning=true", "a.wasm", "hi"}, Err), 2);
  EXPECT_EQ(Err.rfind("wasmedge agent: ", 0), 0U) << Err;
  // 7. Option errors come first without HOME and XDG_STATE_HOME.
  {
    std::optional<std::string> Saved[2];
    const char *Names[2] = {"HOME", "XDG_STATE_HOME"};
    for (int I = 0; I < 2; ++I) {
      if (const char *Value = std::getenv(Names[I])) {
        Saved[I] = Value;
      }
      ::unsetenv(Names[I]);
    }
    EXPECT_EQ(Run({"--run-id", "r1", "a.wasm"}, Err), 2);
    EXPECT_EQ(Err,
              "wasmedge agent: --run-id needs a message on the command line\n");
    for (int I = 0; I < 2; ++I) {
      if (Saved[I]) {
        ::setenv(Names[I], Saved[I]->c_str(), 1);
      }
    }
  }
}

} // namespace
