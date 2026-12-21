// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/models.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <utility>

namespace WasmEdge {
namespace Agent {

namespace {

constexpr size_t MaxAliasBytes = 256;

using Unex = cxx20::unexpected<OpenError>;

Unex fail(OpenError::Kind Case, std::string Text, uint64_t Size = 0) {
  OpenError Err;
  Err.Case = Case;
  Err.Text = std::move(Text);
  Err.Size = Size;
  return Unex(std::move(Err));
}

std::optional<std::string> cleanKey(std::optional<std::string> Key) {
  if (!Key) {
    return Key;
  }
  if (Key->empty() || std::any_of(Key->begin(), Key->end(), [](char C) {
        const auto U = static_cast<unsigned char>(C);
        return U < 0x20 || U == 0x7F;
      })) {
    return std::nullopt;
  }
  return Key;
}

std::optional<std::string> readKey(const char *Name) {
  const char *Value = std::getenv(Name);
  if (!Value) {
    return std::nullopt;
  }
  return cleanKey(std::string(Value));
}

struct Limits {
  const char *Key;
  uint32_t Context;
  uint32_t MaxOutput;
  bool Reasoning;
};

constexpr std::array<Limits, 44> LimitTable{{
    {"claude-fable-5-2", 1000000, 128000, true},
    {"claude-mythos-5-2", 1000000, 128000, true},
    {"claude-mythos-5-1", 1000000, 128000, true},
    {"claude-mythos-5", 1000000, 128000, true},
    {"claude-fable-5-1", 1000000, 128000, true},
    {"claude-fable-5", 1000000, 128000, true},
    {"claude-opus-5-6", 1000000, 128000, true},
    {"claude-opus-5-5", 1000000, 128000, true},
    {"claude-opus-5", 1000000, 128000, true},
    {"claude-opus-4-8", 1000000, 128000, true},
    {"claude-opus-4-7", 1000000, 128000, true},
    {"claude-opus-4-6", 1000000, 128000, true},
    {"claude-sonnet-5-6", 1000000, 128000, true},
    {"claude-sonnet-5-5", 1000000, 128000, true},
    {"claude-sonnet-5", 1000000, 128000, true},
    {"claude-sonnet-4-6", 1000000, 128000, true},
    {"claude-haiku-5-5", 1000000, 128000, true},
    {"claude-haiku-4-5", 200000, 64000, true},
    {"gpt-6.3-astra", 1050000, 128000, true},
    {"gpt-6.2-astra", 1050000, 128000, true},
    {"gpt-6.2-sol", 1050000, 128000, true},
    {"gpt-6.1-sol", 1050000, 128000, true},
    {"gpt-6.1-terra", 1050000, 128000, true},
    {"gpt-6-astra", 1050000, 128000, true},
    {"gpt-6-sol", 1050000, 128000, true},
    {"gpt-6-luna", 1050000, 128000, true},
    {"gpt-5.6-sol", 1050000, 128000, true},
    {"gpt-5.6-terra", 1050000, 128000, true},
    {"gpt-5.6-luna", 1050000, 128000, true},
    {"gpt-5.5", 1050000, 128000, true},
    {"gpt-5.5-pro", 1050000, 128000, true},
    {"gpt-5.4", 1050000, 128000, true},
    {"gpt-5.4-mini", 400000, 128000, true},
    {"gpt-5.4-nano", 400000, 128000, true},
    {"gpt-5.4-pro", 1050000, 128000, true},
    {"gpt-5.3-codex", 400000, 128000, true},
    {"gpt-5.2", 400000, 128000, true},
    {"gpt-5.2-pro", 400000, 128000, true},
    {"gpt-5.1", 400000, 128000, true},
    {"gpt-5", 400000, 128000, true},
    {"gpt-4.1", 1047576, 32768, false},
    {"gpt-4o", 128000, 16384, false},
    {"o3", 200000, 100000, true},
    {"o4-mini", 200000, 100000, true},
}};

struct AnthropicRow {
  const char *Key;
  bool Adaptive, Off, OffHighOnly, Budget, Forced, MidSystem;
  bool FourEfforts;
  bool NoEfforts;
};

constexpr std::array<AnthropicRow, 17> AnthropicTable{{
    {"claude-fable-5-2", true, false, false, false, false, true, false, false},
    {"claude-mythos-5-2", true, false, false, false, false, true, false, false},
    {"claude-mythos-5-1", true, false, false, false, false, true, false, false},
    {"claude-mythos-5", true, false, false, false, true, true, false, false},
    {"claude-fable-5-1", true, false, false, false, false, true, false, false},
    {"claude-fable-5", true, false, false, false, true, true, false, false},
    {"claude-opus-5-6", true, false, false, false, false, true, false, false},
    {"claude-opus-5-5", true, false, false, false, false, true, false, false},
    {"claude-opus-5", true, false, true, false, true, true, false, false},
    {"claude-opus-4-8", true, true, false, false, true, true, false, false},
    {"claude-opus-4-7", true, true, false, false, true, false, false, false},
    {"claude-opus-4-6", true, true, false, false, true, false, true, false},
    {"claude-sonnet-5-6", true, false, false, false, false, true, false, false},
    {"claude-sonnet-5-5", true, false, false, false, false, true, false, false},
    {"claude-sonnet-5", true, true, false, false, true, false, false, false},
    {"claude-sonnet-4-6", true, true, false, false, true, false, true, false},
    {"claude-haiku-5-5", true, false, true, false, true, true, false, false},
}};

constexpr AnthropicRow HaikuFourFive = {
    "claude-haiku-4-5", false, true, false, true, true, false, false, true};

std::vector<std::string> efforts(std::initializer_list<const char *> Names) {
  return std::vector<std::string>(Names.begin(), Names.end());
}

// Whether Model is Key, with or without a date suffix such as -20251001 or
// -2024-08-06. A shorter number names another model: claude-opus-5-6 is no
// claude-opus-5.
bool matches(std::string_view Model, std::string_view Key) {
  if (Model == Key) {
    return true;
  }
  constexpr size_t DateSize = 8;
  return Model.size() > Key.size() + DateSize &&
         Model.substr(0, Key.size()) == Key && Model[Key.size()] == '-' &&
         std::all_of(Model.begin() + Key.size() + 1, Model.end(), [](char C) {
           return C == '-' || std::isdigit(static_cast<unsigned char>(C));
         });
}

template <typename Row, size_t N>
const Row *findRow(const std::array<Row, N> &Table, std::string_view Model) {
  const Row *Best = nullptr;
  size_t BestLen = 0;
  for (const auto &R : Table) {
    const std::string_view Key = R.Key;
    if (matches(Model, Key) && Key.size() >= BestLen) {
      Best = &R;
      BestLen = Key.size();
    }
  }
  return Best;
}

const Limits *findLimits(std::string_view Model) {
  return findRow(LimitTable, Model);
}

ModelTraits anthropicTraits(std::string_view Model) {
  ModelTraits T;
  T.Sampling = false;
  const AnthropicRow *Row = findRow(AnthropicTable, Model);
  if (!Row && matches(Model, HaikuFourFive.Key)) {
    Row = &HaikuFourFive;
  }
  if (!Row) {
    // An unknown model gets only what the newest models accept.
    T.ThinkingOff = false;
    T.ThinkingBudget = false;
    T.ForcedToolChoice = false;
    T.Efforts = efforts({"low", "medium", "high", "xhigh", "max"});
    return T;
  }
  T.ThinkingAdaptive = Row->Adaptive;
  T.ThinkingOff = Row->Off || Row->OffHighOnly;
  T.ThinkingOffAtHighOnly = Row->OffHighOnly;
  T.ThinkingBudget = Row->Budget;
  T.ForcedToolChoice = Row->Forced;
  T.MidSystem = Row->MidSystem;
  if (!Row->NoEfforts) {
    T.Efforts = Row->FourEfforts
                    ? efforts({"low", "medium", "high", "max"})
                    : efforts({"low", "medium", "high", "xhigh", "max"});
  }
  return T;
}

// The efforts of an OpenAI model. The chat completions API can refuse max, so
// a row uses LowMax only as its ResponsesEfforts.
enum class OpenAIEfforts : uint8_t {
  None,
  LowHigh,
  MinimalHigh,
  LowXHigh,
  MediumXHigh,
  LowMax
};

struct OpenAIRow {
  const char *Key;
  OpenAIEfforts Efforts;
  OpenAIEfforts ResponsesEfforts;
  ChatTools Tools;
};

constexpr std::array<OpenAIRow, 26> OpenAITable{{
    {"gpt-6.3-astra", OpenAIEfforts::LowXHigh, OpenAIEfforts::LowMax,
     ChatTools::Never},
    {"gpt-6.2-astra", OpenAIEfforts::LowHigh, OpenAIEfforts::LowHigh,
     ChatTools::Never},
    {"gpt-6.2-sol", OpenAIEfforts::LowXHigh, OpenAIEfforts::LowXHigh,
     ChatTools::Never},
    {"gpt-6.1-sol", OpenAIEfforts::LowXHigh, OpenAIEfforts::LowMax,
     ChatTools::Never},
    {"gpt-6.1-terra", OpenAIEfforts::LowXHigh, OpenAIEfforts::LowMax,
     ChatTools::Never},
    {"gpt-6-astra", OpenAIEfforts::LowXHigh, OpenAIEfforts::LowMax,
     ChatTools::Never},
    {"gpt-6-sol", OpenAIEfforts::LowXHigh, OpenAIEfforts::LowMax,
     ChatTools::NoEffort},
    {"gpt-6-luna", OpenAIEfforts::LowXHigh, OpenAIEfforts::LowMax,
     ChatTools::NoEffort},
    {"gpt-5.6-sol", OpenAIEfforts::LowXHigh, OpenAIEfforts::LowMax,
     ChatTools::NoEffort},
    {"gpt-5.6-terra", OpenAIEfforts::LowXHigh, OpenAIEfforts::LowMax,
     ChatTools::NoEffort},
    {"gpt-5.6-luna", OpenAIEfforts::LowXHigh, OpenAIEfforts::LowMax,
     ChatTools::NoEffort},
    {"gpt-5.5", OpenAIEfforts::LowXHigh, OpenAIEfforts::LowXHigh,
     ChatTools::NoEffort},
    {"gpt-5.5-pro", OpenAIEfforts::MediumXHigh, OpenAIEfforts::MediumXHigh,
     ChatTools::Never},
    {"gpt-5.4", OpenAIEfforts::LowXHigh, OpenAIEfforts::LowXHigh,
     ChatTools::NoEffort},
    {"gpt-5.4-mini", OpenAIEfforts::LowXHigh, OpenAIEfforts::LowXHigh,
     ChatTools::NoEffort},
    {"gpt-5.4-nano", OpenAIEfforts::LowXHigh, OpenAIEfforts::LowXHigh,
     ChatTools::NoEffort},
    {"gpt-5.4-pro", OpenAIEfforts::MediumXHigh, OpenAIEfforts::MediumXHigh,
     ChatTools::Never},
    {"gpt-5.3-codex", OpenAIEfforts::LowXHigh, OpenAIEfforts::LowXHigh,
     ChatTools::Never},
    {"gpt-5.2", OpenAIEfforts::LowXHigh, OpenAIEfforts::LowXHigh,
     ChatTools::Any},
    {"gpt-5.2-pro", OpenAIEfforts::MediumXHigh, OpenAIEfforts::MediumXHigh,
     ChatTools::Never},
    {"gpt-5.1", OpenAIEfforts::LowHigh, OpenAIEfforts::LowHigh, ChatTools::Any},
    {"gpt-5", OpenAIEfforts::MinimalHigh, OpenAIEfforts::MinimalHigh,
     ChatTools::Any},
    {"o3", OpenAIEfforts::LowHigh, OpenAIEfforts::LowHigh, ChatTools::Any},
    {"o4-mini", OpenAIEfforts::LowHigh, OpenAIEfforts::LowHigh, ChatTools::Any},
    {"gpt-4.1", OpenAIEfforts::None, OpenAIEfforts::None, ChatTools::Any},
    {"gpt-4o", OpenAIEfforts::None, OpenAIEfforts::None, ChatTools::Any},
}};

std::vector<std::string> effortNames(OpenAIEfforts Set) {
  switch (Set) {
  case OpenAIEfforts::None:
    break;
  case OpenAIEfforts::LowHigh:
    return efforts({"low", "medium", "high"});
  case OpenAIEfforts::MinimalHigh:
    return efforts({"minimal", "low", "medium", "high"});
  case OpenAIEfforts::LowXHigh:
    return efforts({"low", "medium", "high", "xhigh"});
  case OpenAIEfforts::MediumXHigh:
    return efforts({"medium", "high", "xhigh"});
  case OpenAIEfforts::LowMax:
    return efforts({"low", "medium", "high", "xhigh", "max"});
  }
  return {};
}

// A router names a model as vendor/model.
std::string_view withoutVendor(std::string_view Model) {
  return Model.substr(Model.rfind('/') + 1);
}

// Whether Host is api.openai.com or a host under it, with or without the dot
// that ends a full domain name.
bool isOpenAIHost(std::string_view Host) {
  constexpr std::string_view Official = "api.openai.com";
  if (!Host.empty() && Host.back() == '.') {
    Host.remove_suffix(1);
  }
  if (Host.size() > Official.size()) {
    const size_t Start = Host.size() - Official.size();
    if (Host[Start - 1] != '.') {
      return false;
    }
    Host.remove_prefix(Start);
  }
  return std::equal(Host.begin(), Host.end(), Official.begin(), Official.end(),
                    [](char A, char B) {
                      return std::tolower(static_cast<unsigned char>(A)) == B;
                    });
}

ModelTraits openaiTraits(std::string_view Model, bool CustomServer) {
  ModelTraits T;
  const OpenAIRow *Row = findRow(OpenAITable, Model);
  if (!Row) {
    T.Efforts = effortNames(OpenAIEfforts::LowHigh);
    T.ResponsesEfforts = T.Efforts;
    return T;
  }
  T.Sampling = Row->Efforts == OpenAIEfforts::None;
  // Another server can offer tools where api.openai.com does not.
  T.Tools = CustomServer ? ChatTools::Any : Row->Tools;
  T.Efforts = effortNames(Row->Efforts);
  T.ResponsesEfforts = effortNames(Row->ResponsesEfforts);
  return T;
}

std::string_view keyName(Provider Kind) {
  return Kind == Provider::OpenAI ? "OPENAI_API_KEY" : "ANTHROPIC_API_KEY";
}

} // namespace

Credentials Credentials::fromEnvironment() {
  Credentials Out;
  Out.OpenAI = readKey("OPENAI_API_KEY");
  Out.Anthropic = readKey("ANTHROPIC_API_KEY");
  return Out;
}

bool ModelHandle::usesResponses() const noexcept {
  if (Binding.Kind != Provider::OpenAI) {
    return false;
  }
  return Api == OpenAIApi::Responses ||
         (Api == OpenAIApi::Auto && !ChatOnly->load(std::memory_order_acquire));
}

ModelRegistry::ModelRegistry(std::vector<ModelBinding> Bindings,
                             std::map<std::string, ModelInfo> Infos,
                             Credentials Keys)
    : Bindings(std::move(Bindings)), Infos(std::move(Infos)),
      Keys(std::move(Keys)) {
  this->Keys.OpenAI = cleanKey(std::move(this->Keys.OpenAI));
  this->Keys.Anthropic = cleanKey(std::move(this->Keys.Anthropic));
  for (const auto &B : this->Bindings) {
    ChatOnly.emplace(B.Alias, std::make_shared<std::atomic<bool>>(false));
  }
}

cxx20::expected<std::shared_ptr<ModelHandle>, OpenError>
ModelRegistry::build(std::string_view Alias, bool NeedKey) const {
  if (Alias.size() > MaxAliasBytes) {
    return fail(OpenError::Kind::TooLarge, "the model alias is too long",
                Alias.size());
  }
  const ModelBinding *Found = nullptr;
  for (const auto &B : Bindings) {
    if (B.Alias == Alias) {
      Found = &B;
      break;
    }
  }
  if (!Found) {
    return fail(OpenError::Kind::UnknownAlias, std::string(Alias));
  }

  const bool IsOpenAI = Found->Kind == Provider::OpenAI;
  std::string Base = Found->Url.value_or(
      IsOpenAI ? "https://api.openai.com/v1" : "https://api.anthropic.com");
  auto Parsed = parseUrl(Base);
  if (!Parsed) {
    return fail(OpenError::Kind::Other, Parsed.error());
  }
  if (Parsed->Path.find('?') != std::string::npos) {
    return fail(OpenError::Kind::Other, "the base URL holds a query");
  }
  while (!Parsed->Path.empty() && Parsed->Path.back() == '/') {
    Parsed->Path.pop_back();
  }
  auto Handle = std::make_shared<ModelHandle>();
  Handle->Binding = *Found;
  Handle->ChatOnly = ChatOnly.at(Found->Alias);
  if (IsOpenAI) {
    Handle->ResponsesEndpoint = *Parsed;
    Handle->ResponsesEndpoint.Path += "/responses";
  }
  Parsed->Path += IsOpenAI ? "/chat/completions" : "/v1/messages";
  Handle->CustomServer = IsOpenAI && !isOpenAIHost(Parsed->Host);
  Handle->Endpoint = std::move(*Parsed);
  const auto &Key = IsOpenAI ? Keys.OpenAI : Keys.Anthropic;
  if (NeedKey) {
    if (Key && !Handle->Endpoint.Tls &&
        !isLoopbackHost(Handle->Endpoint.Host)) {
      return fail(OpenError::Kind::Denied,
                  "refusing to send the API key over plain http to " +
                      Handle->Endpoint.Host);
    }
    if (!Key && !Found->Url) {
      return fail(OpenError::Kind::Unavailable,
                  std::string(keyName(Found->Kind)) + " is not set");
    }
    Handle->Key = Key;
  }

  const std::string_view TableName =
      IsOpenAI ? withoutVendor(Found->Model) : std::string_view(Found->Model);
  Handle->Traits = IsOpenAI ? openaiTraits(TableName, Handle->CustomServer)
                            : anthropicTraits(TableName);
  const auto Info = Infos.find(Found->Alias);
  if (Info != Infos.end()) {
    Handle->Api = Info->second.Api.value_or(OpenAIApi::Auto);
  }
  const bool Responses = Handle->usesResponses();
  ModelDescription &D = Handle->Description;
  D.Model = Found->Model;
  D.Chat = true;
  D.Embeddings = false;
  D.Tools = Responses || Handle->Traits.Tools != ChatTools::Never;
  if (const Limits *L = findLimits(TableName)) {
    D.ContextLength = L->Context;
    D.MaxOutputTokens = L->MaxOutput;
    D.Reasoning = L->Reasoning;
  }
  const auto Bit = [](ResponseFormat F) { return static_cast<uint8_t>(F); };
  D.ResponseFormats = static_cast<uint8_t>(
      Bit(ResponseFormat::Text) | Bit(ResponseFormat::JsonSchema) |
      (IsOpenAI ? Bit(ResponseFormat::JsonObject) : 0));
  if (Info != Infos.end()) {
    const ModelInfo &I = Info->second;
    if (I.ContextLength) {
      D.ContextLength = I.ContextLength;
    }
    if (I.MaxOutput) {
      D.MaxOutputTokens = I.MaxOutput;
    }
    if (I.ResponseFormats) {
      D.ResponseFormats = I.ResponseFormats;
    }
    if (I.Reasoning) {
      D.Reasoning = I.Reasoning;
    }
  }
  D.Accepts = std::vector<std::string>{"image/png", "image/jpeg", "image/gif",
                                       "image/webp", "application/pdf"};
  std::vector<RequestOption> Opts;
  if (Responses) {
    Opts = {RequestOption::Tools,
            RequestOption::ToolChoice,
            RequestOption::ParallelToolCalls,
            RequestOption::FreeformTools,
            RequestOption::ResponseFormat,
            RequestOption::MaxTokens};
  } else if (IsOpenAI) {
    if (*D.Tools) {
      Opts = {RequestOption::Tools, RequestOption::ToolChoice,
              RequestOption::ParallelToolCalls};
    }
    Opts.insert(Opts.end(),
                {RequestOption::ResponseFormat, RequestOption::MaxTokens,
                 RequestOption::Seed, RequestOption::Stop});
  } else {
    Opts = {RequestOption::Tools,
            RequestOption::ToolChoice,
            RequestOption::ParallelToolCalls,
            RequestOption::ResponseFormat,
            RequestOption::Thinking,
            RequestOption::MaxTokens,
            RequestOption::Stop};
  }
  const auto &Efforts =
      Responses ? Handle->Traits.ResponsesEfforts : Handle->Traits.Efforts;
  if (!Efforts.empty()) {
    Opts.push_back(RequestOption::Effort);
  }
  if (IsOpenAI && Handle->Traits.Sampling) {
    Opts.insert(Opts.end(), {RequestOption::Temperature, RequestOption::TopP});
    if (!Responses) {
      Opts.insert(Opts.end(),
                  {RequestOption::FrequencyPenalty,
                   RequestOption::PresencePenalty, RequestOption::LogitBias});
    }
  }
  D.SupportedOptions = std::move(Opts);
  return Handle;
}

cxx20::expected<std::shared_ptr<const ModelHandle>, OpenError>
ModelRegistry::open(std::string_view Alias) const {
  auto Res = build(Alias, true);
  if (!Res) {
    return cxx20::unexpected(Res.error());
  }
  return std::shared_ptr<const ModelHandle>(std::move(*Res));
}

cxx20::expected<ModelDescription, OpenError>
ModelRegistry::describe(std::string_view Alias) const {
  auto Res = build(Alias, false);
  if (!Res) {
    return cxx20::unexpected(Res.error());
  }
  return std::move((*Res)->Description);
}

} // namespace Agent
} // namespace WasmEdge
