// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/models.h"
#include "core/provider.h"

#include <algorithm>
#include <cstdlib>
#include <gtest/gtest.h>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace WasmEdge::Agent;

ModelBinding bind(std::string Alias, Provider Kind, std::string Model,
                  std::optional<std::string> Url = std::nullopt) {
  return ModelBinding{std::move(Alias), Kind, std::move(Model), std::move(Url)};
}

ModelRegistry makeRegistry(std::vector<ModelBinding> Bindings,
                           std::map<std::string, ModelInfo> Infos = {},
                           Credentials Keys = {}) {
  return ModelRegistry(std::move(Bindings), std::move(Infos), std::move(Keys));
}

bool has(const ModelDescription &Desc, RequestOption Option) {
  return std::find(Desc.SupportedOptions->begin(), Desc.SupportedOptions->end(),
                   Option) != Desc.SupportedOptions->end();
}

ModelInfo withApi(OpenAIApi Api) {
  ModelInfo Info;
  Info.Api = Api;
  return Info;
}

class EnvGuard {
public:
  EnvGuard(const char *Name, const char *Value) : Name(Name) {
    if (const char *Old = std::getenv(Name)) {
      Saved = Old;
    }
    setenv(Name, Value, 1);
  }
  ~EnvGuard() {
    if (Saved) {
      setenv(Name, Saved->c_str(), 1);
    } else {
      unsetenv(Name);
    }
  }

private:
  const char *Name;
  std::optional<std::string> Saved;
};

TEST(AgentModelsTest, Open) {
  // Test opening a model alias.
  // 1. The default OpenAI endpoint with a key.
  // 2. A custom loopback URL with no key.
  // 3. An unknown alias.
  // 4. A key with a plain http URL.
  // 5. No key with the default endpoint.
  // 6. Keys from the environment.
  // 7. A custom https URL with no key.
  // 8. A base URL with a query.
  // 9. An alias over 256 bytes.
  // 10. A custom server is any host but api.openai.com and those under it.
  // 11. Chat tools and efforts of OpenAI models on api.openai.com.
  // 12. An OpenAI model with a vendor prefix.
  // 13. An Anthropic model with a vendor prefix.
  // 14. The Responses endpoint of OpenAI aliases.
  // 15. The limits of the Pro and Codex models.

  // A key opens the default OpenAI endpoint.
  {
    Credentials Keys;
    Keys.OpenAI = "sk-secret";
    auto Reg =
        makeRegistry({bind("default", Provider::OpenAI, "gpt-4o")}, {}, Keys);
    auto Res = Reg.open("default");
    ASSERT_TRUE(Res);
    EXPECT_TRUE((*Res)->Endpoint.Tls);
    EXPECT_EQ((*Res)->Endpoint.Host, "api.openai.com");
    EXPECT_EQ((*Res)->Endpoint.Path, "/v1/chat/completions");
    EXPECT_EQ((*Res)->Key, "sk-secret");
  }

  // A loopback URL needs no key.
  {
    auto Reg = makeRegistry({bind("a", Provider::Anthropic, "claude-opus-5-5",
                                  "http://127.0.0.1:9/")});
    auto Res = Reg.open("a");
    ASSERT_TRUE(Res);
    EXPECT_FALSE((*Res)->Endpoint.Tls);
    EXPECT_EQ((*Res)->Endpoint.Port, 9);
    EXPECT_EQ((*Res)->Endpoint.Path, "/v1/messages");
    EXPECT_FALSE((*Res)->Key);
  }

  // An unknown alias.
  {
    auto Reg = makeRegistry({bind("a", Provider::OpenAI, "m")});
    auto Res = Reg.open("b");
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().Case, OpenError::Kind::UnknownAlias);
    EXPECT_EQ(Res.error().Text, "b");
  }

  // A key is never sent over plain http to a remote host.
  {
    Credentials Keys;
    Keys.OpenAI = "sk-secret";
    auto Reg = makeRegistry(
        {bind("a", Provider::OpenAI, "m", "http://example.com")}, {}, Keys);
    auto Res = Reg.open("a");
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().Case, OpenError::Kind::Denied);
    EXPECT_EQ(Res.error().Text,
              "refusing to send the API key over plain http to example.com");
    EXPECT_EQ(Res.error().Text.find("sk-secret"), std::string::npos);
  }

  // No key with the default endpoint.
  {
    auto Reg = makeRegistry({bind("a", Provider::OpenAI, "gpt-4o")});
    auto Res = Reg.open("a");
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().Case, OpenError::Kind::Unavailable);
    EXPECT_EQ(Res.error().Text, "OPENAI_API_KEY is not set");
    auto Reg2 = makeRegistry({bind("a", Provider::Anthropic, "claude-opus-5")});
    auto Res2 = Reg2.open("a");
    ASSERT_FALSE(Res2);
    EXPECT_EQ(Res2.error().Text, "ANTHROPIC_API_KEY is not set");
  }

  // The environment gives keys; empty or control bytes count as unset.
  {
    EnvGuard Anthropic("ANTHROPIC_API_KEY", "sk-ant");
    {
      EnvGuard OpenAI("OPENAI_API_KEY", "");
      Credentials Keys = Credentials::fromEnvironment();
      EXPECT_FALSE(Keys.OpenAI);
      EXPECT_EQ(Keys.Anthropic, "sk-ant");
    }
    {
      EnvGuard OpenAI("OPENAI_API_KEY", "sk-a\nb");
      EXPECT_FALSE(Credentials::fromEnvironment().OpenAI);
    }
    {
      EnvGuard OpenAI("OPENAI_API_KEY", "sk-ok");
      EXPECT_EQ(Credentials::fromEnvironment().OpenAI, "sk-ok");
    }
  }

  // A custom https URL with no key opens without a key.
  {
    auto Reg = makeRegistry(
        {bind("a", Provider::OpenAI, "m", "https://lan.example/v1")});
    auto Res = Reg.open("a");
    ASSERT_TRUE(Res);
    EXPECT_FALSE((*Res)->Key);
    EXPECT_EQ((*Res)->Endpoint.Path, "/v1/chat/completions");
  }

  // A query in the base URL fails.
  {
    auto Reg =
        makeRegistry({bind("a", Provider::OpenAI, "m", "https://h/v1?x=1")});
    auto Res = Reg.open("a");
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().Case, OpenError::Kind::Other);
  }

  // A long alias is too large.
  {
    auto Reg = makeRegistry({bind("a", Provider::OpenAI, "m")});
    auto Res = Reg.open(std::string(300, 'x'));
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error().Case, OpenError::Kind::TooLarge);
    EXPECT_EQ(Res.error().Size, 300U);
  }

  // Only api.openai.com and the hosts under it make a server no custom one.
  {
    Credentials Keys;
    Keys.OpenAI = "sk-secret";
    const auto Local = "http://127.0.0.1:1/v1";
    auto Reg =
        makeRegistry({bind("none", Provider::OpenAI, "gpt-6-sol"),
                      bind("url", Provider::OpenAI, "gpt-6-sol",
                           "https://api.openai.com/v1"),
                      bind("case", Provider::OpenAI, "gpt-6-sol",
                           "https://API.OpenAI.com/v1"),
                      bind("region", Provider::OpenAI, "gpt-6-sol",
                           "https://EU.api.openai.com/v1"),
                      bind("dot", Provider::OpenAI, "gpt-6-sol",
                           "https://api.openai.com./v1"),
                      bind("region dot", Provider::OpenAI, "gpt-6-sol",
                           "https://eu.api.openai.com./v1"),
                      bind("dots", Provider::OpenAI, "gpt-6-sol",
                           "https://api.openai.com../v1"),
                      bind("suffix", Provider::OpenAI, "gpt-6-sol",
                           "https://api.openai.com.evil.example/v1"),
                      bind("prefix", Provider::OpenAI, "gpt-6-sol",
                           "https://evilapi.openai.com/v1"),
                      bind("local", Provider::OpenAI, "gpt-5.5", Local),
                      bind("sol", Provider::OpenAI, "gpt-6-sol", Local),
                      bind("terra", Provider::OpenAI, "gpt-6.1-terra", Local)},
                     {}, Keys);
    for (const char *Alias :
         {"none", "url", "case", "region", "dot", "region dot"}) {
      auto Res = Reg.open(Alias);
      ASSERT_TRUE(Res);
      EXPECT_FALSE((*Res)->CustomServer) << Alias;
      EXPECT_EQ((*Res)->Traits.Tools, ChatTools::NoEffort) << Alias;
    }
    for (const char *Alias :
         {"local", "sol", "terra", "dots", "suffix", "prefix"}) {
      auto Res = Reg.open(Alias);
      ASSERT_TRUE(Res);
      EXPECT_TRUE((*Res)->CustomServer) << Alias;
      EXPECT_EQ((*Res)->Traits.Tools, ChatTools::Any) << Alias;
    }
  }

  // The chat tools and the efforts of each model on api.openai.com.
  {
    using List = std::vector<std::string>;
    const List NoEfforts;
    const List LowHigh{"low", "medium", "high"};
    const List MinimalHigh{"minimal", "low", "medium", "high"};
    const List LowXHigh{"low", "medium", "high", "xhigh"};
    const List LowMax{"low", "medium", "high", "xhigh", "max"};
    const List MediumXHigh{"medium", "high", "xhigh"};
    struct Expected {
      const char *Model;
      List Chat, Responses;
      ChatTools Tools;
    };
    const std::vector<Expected> Models{
        {"gpt-6.3-astra", LowXHigh, LowMax, ChatTools::Never},
        {"gpt-6.2-astra", LowHigh, LowHigh, ChatTools::Never},
        {"gpt-6.2-sol", LowXHigh, LowXHigh, ChatTools::Never},
        {"gpt-6.1-sol", LowXHigh, LowMax, ChatTools::Never},
        {"gpt-6.1-terra", LowXHigh, LowMax, ChatTools::Never},
        {"gpt-6-astra", LowXHigh, LowMax, ChatTools::Never},
        {"gpt-6-sol", LowXHigh, LowMax, ChatTools::NoEffort},
        {"gpt-6-luna", LowXHigh, LowMax, ChatTools::NoEffort},
        {"gpt-5.6-sol", LowXHigh, LowMax, ChatTools::NoEffort},
        {"gpt-5.6-terra", LowXHigh, LowMax, ChatTools::NoEffort},
        {"gpt-5.6-luna", LowXHigh, LowMax, ChatTools::NoEffort},
        {"gpt-5.5", LowXHigh, LowXHigh, ChatTools::NoEffort},
        {"gpt-5.4", LowXHigh, LowXHigh, ChatTools::NoEffort},
        {"gpt-5.4-mini", LowXHigh, LowXHigh, ChatTools::NoEffort},
        {"gpt-5.4-nano", LowXHigh, LowXHigh, ChatTools::NoEffort},
        {"gpt-5.5-pro", MediumXHigh, MediumXHigh, ChatTools::Never},
        {"gpt-5.4-pro", MediumXHigh, MediumXHigh, ChatTools::Never},
        {"gpt-5.2-pro", MediumXHigh, MediumXHigh, ChatTools::Never},
        {"gpt-5.3-codex", LowXHigh, LowXHigh, ChatTools::Never},
        {"gpt-5.2", LowXHigh, LowXHigh, ChatTools::Any},
        {"gpt-5.1", LowHigh, LowHigh, ChatTools::Any},
        {"gpt-5", MinimalHigh, MinimalHigh, ChatTools::Any},
        {"gpt-4.1", NoEfforts, NoEfforts, ChatTools::Any},
        {"gpt-4o", NoEfforts, NoEfforts, ChatTools::Any},
        {"o3", LowHigh, LowHigh, ChatTools::Any},
        {"o4-mini", LowHigh, LowHigh, ChatTools::Any},
        {"some-model", LowHigh, LowHigh, ChatTools::Any}};
    Credentials Keys;
    Keys.OpenAI = "sk-secret";
    for (const auto &[Model, Chat, Responses, Tools] : Models) {
      auto Reg = makeRegistry({bind("a", Provider::OpenAI, Model)}, {}, Keys);
      auto Res = Reg.open("a");
      ASSERT_TRUE(Res);
      EXPECT_EQ((*Res)->Traits.Efforts, Chat) << Model;
      EXPECT_EQ((*Res)->Traits.ResponsesEfforts, Responses) << Model;
      EXPECT_EQ((*Res)->Traits.Tools, Tools) << Model;
    }
  }

  // The lookup of an OpenAI model ignores a vendor prefix.
  {
    Credentials Keys;
    Keys.OpenAI = "sk-secret";
    auto Reg =
        makeRegistry({bind("local", Provider::OpenAI, "openai-codex/gpt-6-luna",
                           "http://127.0.0.1:1/v1"),
                      bind("a", Provider::OpenAI, "x/y/gpt-6-luna")},
                     {}, Keys);
    auto Local = Reg.open("local");
    ASSERT_TRUE(Local);
    EXPECT_EQ((*Local)->Description.ContextLength, 1050000U);
    EXPECT_EQ((*Local)->Description.Model, "openai-codex/gpt-6-luna");
    EXPECT_EQ((*Local)->Binding.Model, "openai-codex/gpt-6-luna");
    EXPECT_EQ(
        (*Local)->Traits.ResponsesEfforts,
        (std::vector<std::string>{"low", "medium", "high", "xhigh", "max"}));
    auto Res = Reg.open("a");
    ASSERT_TRUE(Res);
    EXPECT_EQ((*Res)->Traits.Tools, ChatTools::NoEffort);
  }

  // An Anthropic model name keeps its prefix, so no row matches it.
  {
    const auto Url = "http://127.0.0.1:9";
    auto Reg = makeRegistry(
        {bind("opus", Provider::Anthropic, "x/claude-opus-5-5", Url),
         bind("sonnet", Provider::Anthropic, "x/claude-sonnet-4-6", Url)});
    for (const char *Alias : {"opus", "sonnet"}) {
      auto Res = Reg.open(Alias);
      ASSERT_TRUE(Res);
      EXPECT_FALSE((*Res)->Traits.ThinkingOff) << Alias;
      EXPECT_FALSE((*Res)->Traits.ThinkingBudget) << Alias;
      EXPECT_FALSE((*Res)->Traits.ForcedToolChoice) << Alias;
      EXPECT_EQ((*Res)->Traits.Efforts.size(), 5U) << Alias;
      EXPECT_EQ((*Res)->Description.ContextLength, std::nullopt) << Alias;
    }
  }

  // The Responses endpoint is next to the chat endpoint of an OpenAI alias.
  {
    Credentials Keys;
    Keys.OpenAI = "sk-secret";
    auto Reg = makeRegistry(
        {bind("a", Provider::OpenAI, "gpt-6-sol"),
         bind("b", Provider::OpenAI, "m", "http://127.0.0.1:9/api/v1/")},
        {}, Keys);
    auto A = Reg.open("a");
    ASSERT_TRUE(A);
    EXPECT_TRUE((*A)->ResponsesEndpoint.Tls);
    EXPECT_EQ((*A)->ResponsesEndpoint.Host, "api.openai.com");
    EXPECT_EQ((*A)->ResponsesEndpoint.Path, "/v1/responses");
    EXPECT_EQ((*A)->Endpoint.Path, "/v1/chat/completions");
    auto B = Reg.open("b");
    ASSERT_TRUE(B);
    EXPECT_FALSE((*B)->ResponsesEndpoint.Tls);
    EXPECT_EQ((*B)->ResponsesEndpoint.Port, 9);
    EXPECT_EQ((*B)->ResponsesEndpoint.Path, "/api/v1/responses");
  }

  // The limits of the Pro and Codex models.
  {
    const std::vector<std::pair<const char *, uint32_t>> Models{
        {"gpt-5.5-pro", 1050000},
        {"gpt-5.4-pro", 1050000},
        {"gpt-5.2-pro", 400000},
        {"gpt-5.3-codex", 400000}};
    for (const auto &[Model, Context] : Models) {
      auto Reg = makeRegistry({bind("a", Provider::OpenAI, Model)});
      auto Res = Reg.describe("a");
      ASSERT_TRUE(Res);
      EXPECT_EQ(Res->ContextLength, Context) << Model;
      EXPECT_EQ(Res->MaxOutputTokens, 128000U) << Model;
      EXPECT_EQ(Res->Reasoning, true) << Model;
    }
  }
}

TEST(AgentModelsTest, Describe) {
  // Test describing a model.
  // 1. A model in the table.
  // 2. A date suffix matches.
  // 3. A non-date suffix does not match.
  // 4. A model info replaces one field.
  // 5. The supported options of OpenAI models with api=chat.
  // 6. The tools of OpenAI models that need the Responses API, with api=chat.
  // 7. The traits of Anthropic models.
  // 8. Later minor versions and unknown Claude models.
  // 9. The default endpoint needs no key.

  // A model in the table.
  {
    auto Reg =
        makeRegistry({bind("a", Provider::Anthropic, "claude-opus-5-5")});
    auto Res = Reg.describe("a");
    ASSERT_TRUE(Res);
    EXPECT_EQ(Res->Model, "claude-opus-5-5");
    EXPECT_EQ(Res->ContextLength, 1000000U);
    EXPECT_EQ(Res->MaxOutputTokens, 128000U);
    EXPECT_EQ(Res->Reasoning, true);
    EXPECT_TRUE(Res->Chat);
    EXPECT_FALSE(Res->Embeddings);
  }

  // A date suffix matches the key.
  {
    auto Reg = makeRegistry({bind("a", Provider::OpenAI, "gpt-4o-2024-08-06")});
    auto Res = Reg.describe("a");
    ASSERT_TRUE(Res);
    EXPECT_EQ(Res->ContextLength, 128000U);
    EXPECT_EQ(Res->MaxOutputTokens, 16384U);
    EXPECT_EQ(Res->Reasoning, false);
  }

  // A suffix that is no date does not match.
  {
    auto Reg = makeRegistry({bind("a", Provider::OpenAI, "gpt-4o-mini")});
    auto Res = Reg.describe("a");
    ASSERT_TRUE(Res);
    EXPECT_EQ(Res->ContextLength, std::nullopt);
    EXPECT_EQ(Res->MaxOutputTokens, std::nullopt);
    EXPECT_EQ(Res->Reasoning, std::nullopt);
  }

  // A model info replaces only the field that it sets.
  {
    ModelInfo Info;
    Info.ContextLength = 5000;
    auto Reg = makeRegistry({bind("default", Provider::OpenAI, "gpt-4o")},
                            {{"default", Info}});
    auto Res = Reg.describe("default");
    ASSERT_TRUE(Res);
    EXPECT_EQ(Res->ContextLength, 5000U);
    EXPECT_EQ(Res->MaxOutputTokens, 16384U);
  }

  // The supported options of OpenAI models with api=chat.
  {
    auto Reg = makeRegistry(
        {bind("a", Provider::OpenAI, "gpt-4o"),
         bind("b", Provider::OpenAI, "gpt-5")},
        {{"a", withApi(OpenAIApi::Chat)}, {"b", withApi(OpenAIApi::Chat)}});
    auto A = Reg.describe("a");
    ASSERT_TRUE(A);
    EXPECT_EQ(A->SupportedOptions->size(), 12U);
    EXPECT_TRUE(has(*A, RequestOption::Temperature));
    EXPECT_FALSE(has(*A, RequestOption::Effort));
    EXPECT_FALSE(has(*A, RequestOption::FreeformTools));
    auto B = Reg.describe("b");
    ASSERT_TRUE(B);
    EXPECT_EQ(B->SupportedOptions->size(), 8U);
    EXPECT_TRUE(has(*B, RequestOption::Effort));
    EXPECT_FALSE(has(*B, RequestOption::Temperature));
    EXPECT_EQ(B->ResponseFormats, 7U);
  }

  // The tools of OpenAI models that need the Responses API, with api=chat.
  {
    auto Reg = makeRegistry(
        {bind("a", Provider::OpenAI, "gpt-6.1-terra"),
         bind("b", Provider::OpenAI, "gpt-6.1-terra", "http://127.0.0.1:9/v1"),
         bind("c", Provider::OpenAI, "gpt-5.4-mini")},
        {{"a", withApi(OpenAIApi::Chat)},
         {"b", withApi(OpenAIApi::Chat)},
         {"c", withApi(OpenAIApi::Chat)}});
    auto A = Reg.describe("a");
    ASSERT_TRUE(A);
    EXPECT_EQ(A->Tools, false);
    EXPECT_FALSE(has(*A, RequestOption::Tools));
    EXPECT_EQ(A->ContextLength, 1050000U);
    auto B = Reg.describe("b");
    ASSERT_TRUE(B);
    EXPECT_EQ(B->Tools, true);
    EXPECT_TRUE(has(*B, RequestOption::Tools));
    auto C = Reg.describe("c");
    ASSERT_TRUE(C);
    EXPECT_EQ(C->Tools, true);
    EXPECT_EQ(C->ContextLength, 400000U);
  }

  // The traits of Anthropic models.
  {
    auto Reg = makeRegistry({bind("a", Provider::Anthropic, "claude-opus-5-5",
                                  "http://127.0.0.1:9"),
                             bind("b", Provider::Anthropic, "claude-haiku-4-5",
                                  "http://127.0.0.1:9")});
    auto A = Reg.open("a");
    ASSERT_TRUE(A);
    EXPECT_FALSE((*A)->Traits.ThinkingOff);
    EXPECT_FALSE((*A)->Traits.ForcedToolChoice);
    EXPECT_FALSE((*A)->Traits.Sampling);
    EXPECT_EQ((*A)->Traits.Efforts.size(), 5U);
    EXPECT_EQ((*A)->Description.ResponseFormats, 5U);
    auto B = Reg.open("b");
    ASSERT_TRUE(B);
    EXPECT_TRUE((*B)->Traits.ThinkingBudget);
    EXPECT_FALSE((*B)->Traits.ThinkingAdaptive);
    EXPECT_TRUE((*B)->Traits.Efforts.empty());
  }

  // A later minor version is no date suffix, and an unknown Claude model gets
  // the strict traits.
  {
    const auto Url = "http://127.0.0.1:9";
    auto Reg = makeRegistry(
        {bind("new", Provider::Anthropic, "claude-opus-5-6", Url),
         bind("next", Provider::Anthropic, "claude-opus-5-99", Url),
         bind("dated", Provider::Anthropic, "claude-haiku-4-5-20251001", Url)});
    for (const char *Alias : {"new", "next"}) {
      auto Res = Reg.open(Alias);
      ASSERT_TRUE(Res);
      EXPECT_TRUE((*Res)->Traits.ThinkingAdaptive) << Alias;
      EXPECT_FALSE((*Res)->Traits.ThinkingOff) << Alias;
      EXPECT_FALSE((*Res)->Traits.ThinkingBudget) << Alias;
      EXPECT_FALSE((*Res)->Traits.ForcedToolChoice) << Alias;
    }
    EXPECT_EQ(Reg.describe("new")->ContextLength, 1000000U);
    EXPECT_EQ(Reg.describe("next")->ContextLength, std::nullopt);
    EXPECT_EQ(Reg.describe("dated")->ContextLength, 200000U);
  }

  // The default endpoint needs no key to describe.
  {
    auto Reg = makeRegistry({bind("a", Provider::OpenAI, "gpt-4o")});
    EXPECT_TRUE(Reg.describe("a"));
    EXPECT_EQ(Reg.describe("x").error().Case, OpenError::Kind::UnknownAlias);
  }
}

// Test the API choice of a model.
// 1. The options and the tools that describe gives for each choice.
// 2. A flag set through one copy of a registry shows in the other copy.
// 3. api=responses and an Anthropic alias ignore the flag.
// 4. The codec and the endpoint follow the choice and the flag.
TEST(AgentModelsTest, Api) {
  const auto Url = "http://127.0.0.1:9/v1";

  // 1. The options and the tools that describe gives for each choice.
  {
    using Options = std::vector<RequestOption>;
    const Options Common{RequestOption::Tools,
                         RequestOption::ToolChoice,
                         RequestOption::ParallelToolCalls,
                         RequestOption::FreeformTools,
                         RequestOption::ResponseFormat,
                         RequestOption::MaxTokens};
    Options Reasoning = Common;
    Reasoning.push_back(RequestOption::Effort);
    Options Sampling = Common;
    Sampling.push_back(RequestOption::Temperature);
    Sampling.push_back(RequestOption::TopP);
    auto Reg = makeRegistry({bind("a", Provider::OpenAI, "gpt-6.1-terra"),
                             bind("b", Provider::OpenAI, "gpt-6.1-terra"),
                             bind("c", Provider::OpenAI, "gpt-6.1-terra"),
                             bind("d", Provider::OpenAI, "gpt-4o")},
                            {{"b", withApi(OpenAIApi::Responses)},
                             {"c", withApi(OpenAIApi::Chat)}});
    for (const char *Alias : {"a", "b"}) {
      auto Res = Reg.describe(Alias);
      ASSERT_TRUE(Res);
      EXPECT_EQ(Res->Tools, true) << Alias;
      EXPECT_EQ(Res->SupportedOptions, Reasoning) << Alias;
    }
    auto Chat = Reg.describe("c");
    ASSERT_TRUE(Chat);
    EXPECT_EQ(Chat->Tools, false);
    EXPECT_TRUE(has(*Chat, RequestOption::Seed));
    EXPECT_TRUE(has(*Chat, RequestOption::Stop));
    EXPECT_FALSE(has(*Chat, RequestOption::FreeformTools));
    EXPECT_EQ(Reg.describe("d")->SupportedOptions, Sampling);
  }

  // 2. A flag set through one copy of a registry shows in the other copy.
  {
    Credentials Keys;
    Keys.OpenAI = "sk-secret";
    auto Reg = makeRegistry({bind("a", Provider::OpenAI, "gpt-6.1-terra"),
                             bind("b", Provider::OpenAI, "gpt-6.1-terra")},
                            {}, Keys);
    const auto Copy = Reg;
    auto Held = Copy.open("a");
    ASSERT_TRUE(Held);
    EXPECT_TRUE((*Held)->usesResponses());
    auto Res = Reg.open("a");
    ASSERT_TRUE(Res);
    (*Res)->ChatOnly->store(true);
    EXPECT_FALSE((*Held)->usesResponses());
    auto A = Copy.describe("a");
    ASSERT_TRUE(A);
    EXPECT_EQ(A->Tools, false);
    EXPECT_TRUE(has(*A, RequestOption::Seed));
    EXPECT_EQ(Copy.describe("b")->Tools, true);
  }

  // 3. api=responses and an Anthropic alias ignore the flag.
  {
    auto Reg = makeRegistry({bind("a", Provider::OpenAI, "m", Url),
                             bind("b", Provider::Anthropic, "m", Url)},
                            {{"a", withApi(OpenAIApi::Responses)}});
    auto A = Reg.open("a");
    ASSERT_TRUE(A);
    (*A)->ChatOnly->store(true);
    EXPECT_TRUE((*A)->usesResponses());
    EXPECT_FALSE(has(*Reg.describe("a"), RequestOption::Seed));
    auto B = Reg.open("b");
    ASSERT_TRUE(B);
    EXPECT_FALSE((*B)->usesResponses());
  }

  // 4. The codec and the endpoint follow the choice and the flag.
  {
    auto Reg = makeRegistry({bind("a", Provider::OpenAI, "m", Url),
                             bind("b", Provider::OpenAI, "m", Url)},
                            {{"b", withApi(OpenAIApi::Chat)}});
    const auto PathOf = [&Reg](const char *Alias) {
      ChatRequest Request;
      Request.Messages.push_back(
          UserMessage{{TextContent{"Hi"}}, std::nullopt});
      auto Prepared = makeCodec(*Reg.open(Alias))->prepare(Request);
      EXPECT_TRUE(Prepared);
      return Prepared ? Prepared->Http.Target.Path : std::string();
    };
    EXPECT_EQ(PathOf("a"), "/v1/responses");
    EXPECT_EQ(PathOf("b"), "/v1/chat/completions");
    (*Reg.open("a"))->ChatOnly->store(true);
    EXPECT_EQ(PathOf("a"), "/v1/chat/completions");
  }
}

} // namespace
