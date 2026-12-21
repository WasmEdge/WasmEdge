// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/anthropic.h"
#include "core/json.h"
#include "core/jsonread.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <fmt/format.h>
#include <limits>
#include <map>
#include <tuple>
#include <utility>

namespace WasmEdge {
namespace Agent {

namespace {

using RequestUnex = cxx20::unexpected<RequestError>;
using GenerationUnex = cxx20::unexpected<GenerationError>;

constexpr std::string_view ProviderName = "anthropic";
constexpr std::string_view ApiVersion = "2026-10-21";
constexpr uint32_t DefaultMaxTokens = 64000;
constexpr uint32_t FallbackMaxTokens = 8192;
constexpr uint32_t MinThinkingBudget = 1024;
constexpr uint32_t AdaptiveFallbackBudget = 16000;
constexpr size_t MaxCachePoints = 4;

// A part location as a set key. The output index of a part without one is the
// largest value.
using PartKey = std::tuple<uint32_t, uint32_t, uint32_t>;

PartKey partKey(uint32_t Message, uint32_t Part,
                std::optional<uint32_t> Output = std::nullopt) {
  return {Message, Part, Output.value_or(std::numeric_limits<uint32_t>::max())};
}

PartKey partKey(const PartRef &Ref) {
  return partKey(Ref.MessageIndex, Ref.PartIndex, Ref.OutputIndex);
}

// True when an object anywhere in E has a cache_control key, or a source
// object of type url or file.
bool hasHostKey(simdjson::dom::element E) {
  if (simdjson::dom::object Object; !E.get(Object)) {
    for (auto Field : Object) {
      if (Field.key == "cache_control") {
        return true;
      }
      if (Field.key == "source" && Field.value.is_object()) {
        const std::string_view Type =
            getString(Field.value, "type").value_or("");
        if (Type == "url" || Type == "file") {
          return true;
        }
      }
      if (hasHostKey(Field.value)) {
        return true;
      }
    }
  } else if (simdjson::dom::array Array; !E.get(Array)) {
    for (simdjson::dom::element Item : Array) {
      if (hasHostKey(Item)) {
        return true;
      }
    }
  }
  return false;
}

// A replayed block may not be of a type the host maps itself, nor carry a
// cache mark or a url or file source.
bool replayable(std::string_view Block) {
  static constexpr std::array<std::string_view, 6> HostTypes{
      "image",    "document",    "search_result",
      "tool_use", "tool_result", "container_upload"};
  auto Doc = JsonDoc::parse(Block);
  if (!Doc) {
    return false;
  }
  const std::string_view Type = getString(Doc->root(), "type").value_or("");
  return std::find(HostTypes.begin(), HostTypes.end(), Type) ==
             HostTypes.end() &&
         !hasHostKey(Doc->root());
}

class RequestBuilder {
public:
  RequestBuilder(const ModelHandle &Model, const ChatRequest &Request,
                 std::vector<Adaptation> &Adapt,
                 std::set<std::string> &Freeform,
                 const std::set<PartKey> &Marks)
      : Model(Model), Request(Request), Adapt(Adapt), Freeform(Freeform),
        Marks(Marks) {}

  cxx20::expected<std::string, RequestError> build(uint32_t MaxTokens) {
    const auto &Messages = Request.Messages;
    size_t Leading = 0;
    while (Leading < Messages.size() &&
           std::holds_alternative<SystemMessage>(Messages[Leading])) {
      ++Leading;
    }
    W.beginObject().key("model").string(Model.Binding.Model);
    W.key("max_tokens").number(uint64_t{MaxTokens});
    system(Leading);
    W.key("messages").beginArray();
    for (size_t I = Leading; I < Messages.size(); ++I) {
      const auto Index = static_cast<uint32_t>(I);
      std::visit([&](const auto &M) { message(Index, M); }, Messages[I]);
    }
    W.endArray();
    W.key("stream").boolean(true);
    options(MaxTokens);
    W.endObject();
    std::string Body = W.take();
    if (Failure) {
      return RequestUnex(std::move(*Failure));
    }
    return Body;
  }

  // The blocks that a cache point can mark.
  const std::set<PartKey> &markable() const noexcept { return Markable; }

private:
  void drop(PartKind Part, PartRef Location, bool Unavoidable = false,
            std::string Detail = {}) {
    Adapt.push_back(partAdaptation(Adaptation::Kind::PartDropped, Part,
                                   Location, Unavoidable, std::move(Detail)));
  }

  void ignore(RequestOption Option) {
    Adapt.push_back(optionAdaptation(Adaptation::Kind::OptionIgnored, Option));
  }

  void clamp(RequestOption Option, std::string Detail = {}) {
    Adapt.push_back(optionAdaptation(Adaptation::Kind::OptionClamped, Option,
                                     std::move(Detail)));
  }

  // Ends a block object, with the cache mark of its part.
  void close(JsonWriter &Out, const PartKey &Key) {
    Markable.insert(Key);
    if (Marks.count(Key)) {
      Out.key("cache_control")
          .beginObject()
          .key("type")
          .string("ephemeral")
          .endObject();
    }
    Out.endObject();
  }

  bool textBlock(JsonWriter &Out, std::string_view Text, const PartKey &Key) {
    if (Text.empty()) {
      return false;
    }
    Out.beginObject().key("type").string("text").key("text").string(Text);
    close(Out, Key);
    return true;
  }

  // An image, or a PDF when Documents is true, from bytes or an allowed URL.
  bool mediaBlock(JsonWriter &Out, const Attachment &A, const PartKey &Key,
                  bool Documents) {
    const bool Image = isImage(A.MediaType);
    if (!Image && !(Documents && A.MediaType == "application/pdf")) {
      return false;
    }
    const bool Bytes = A.Kind == Attachment::SourceKind::Bytes;
    if (!Bytes && !(A.Kind == Attachment::SourceKind::Url &&
                    urlAllowed(Request, A.Ref))) {
      return false;
    }
    Out.beginObject()
        .key("type")
        .string(Image ? "image" : "document")
        .key("source")
        .beginObject();
    if (Bytes) {
      Out.key("type")
          .string("base64")
          .key("media_type")
          .string(A.MediaType)
          .key("data")
          .string(base64(A.Bytes));
    } else {
      Out.key("type").string("url").key("url").string(A.Ref);
    }
    Out.endObject();
    close(Out, Key);
    return true;
  }

  void emit(std::string_view Role, JsonWriter &Parts, size_t Sent,
            bool FromUser = false) {
    Parts.endArray();
    std::string Content = Parts.take();
    if (Sent == 0) {
      return;
    }
    LastSentUser = FromUser;
    W.beginObject().key("role").string(Role).key("content").raw(Content);
    W.endObject();
  }

  void system(size_t Leading) {
    JsonWriter Parts;
    Parts.beginArray();
    size_t Sent = 0;
    for (size_t I = 0; I < Leading; ++I) {
      const auto &M = std::get<SystemMessage>(Request.Messages[I]);
      Sent += textBlock(Parts, M.Text, partKey(static_cast<uint32_t>(I), 0));
    }
    Parts.endArray();
    std::string Content = Parts.take();
    if (Sent) {
      W.key("system").raw(Content);
    }
  }

  bool midSystemAllowed(uint32_t Index) const {
    const auto &Messages = Request.Messages;
    return Model.Traits.MidSystem && LastSentUser &&
           (Index + 1 == Messages.size() ||
            std::holds_alternative<AssistantMessage>(Messages[Index + 1]));
  }

  void message(uint32_t Index, const SystemMessage &M) {
    if (M.Text.empty()) {
      return;
    }
    JsonWriter Parts;
    Parts.beginArray();
    const size_t Sent = textBlock(Parts, M.Text, partKey(Index, 0));
    if (midSystemAllowed(Index)) {
      emit("system", Parts, Sent);
      return;
    }
    Adapt.push_back(partAdaptation(Adaptation::Kind::PartSubstituted,
                                   PartKind::Text,
                                   PartRef{Index, 0, std::nullopt}));
    emit("user", Parts, Sent);
  }

  void message(uint32_t Index, const UserMessage &M) {
    JsonWriter Parts;
    Parts.beginArray();
    size_t Sent = 0;
    for (size_t J = 0; J < M.Content.size(); ++J) {
      const auto Part = static_cast<uint32_t>(J);
      const PartKey Key = partKey(Index, Part);
      if (const auto *Text = std::get_if<TextContent>(&M.Content[J])) {
        Sent += textBlock(Parts, Text->Text, Key);
      } else if (mediaBlock(Parts, std::get<Attachment>(M.Content[J]), Key,
                            true)) {
        ++Sent;
      } else {
        drop(PartKind::Attachment, PartRef{Index, Part, std::nullopt});
      }
    }
    if (M.Name) {
      drop(PartKind::Text, PartRef{Index, 0, std::nullopt}, false, "user name");
    }
    emit("user", Parts, Sent, true);
  }

  std::string toolInput(const ToolArguments &Args, const PartRef &Ref) {
    if (Args.IsText) {
      JsonWriter Input;
      Input.beginObject().key("input").string(Args.Value).endObject();
      return Input.take();
    }
    if (auto Doc = JsonDoc::parse(Args.Value); Doc && Doc->root().is_object()) {
      return minify(Doc->root());
    }
    Adapt.push_back(partAdaptation(Adaptation::Kind::PartSubstituted,
                                   PartKind::ToolUse, Ref, true));
    return "{}";
  }

  void message(uint32_t Index, const AssistantMessage &M) {
    JsonWriter Parts;
    Parts.beginArray();
    size_t Sent = 0;
    for (size_t J = 0; J < M.Content.size(); ++J) {
      const auto &Part = M.Content[J];
      const PartRef Ref{Index, static_cast<uint32_t>(J), std::nullopt};
      const PartKey Key = partKey(Ref);
      const auto &C = Part.Content;
      if (Part.Opaque) {
        if (auto Block = openOpaque(ProviderName, *Part.Opaque);
            Block && replayable(*Block)) {
          Parts.raw(*Block);
          ++Sent;
          continue;
        }
      }
      if (const auto *T = std::get_if<TextContent>(&C)) {
        Sent += textBlock(Parts, T->Text, Key);
      } else if (const auto *R = std::get_if<Refusal>(&C)) {
        Adapt.push_back(partAdaptation(Adaptation::Kind::PartSubstituted,
                                       PartKind::Text, Ref));
        Sent += textBlock(Parts, R->Text, Key);
      } else if (const auto *Call = std::get_if<ToolCall>(&C)) {
        const std::string Input = toolInput(Call->Arguments, Ref);
        Parts.beginObject()
            .key("type")
            .string("tool_use")
            .key("id")
            .string(Call->Id)
            .key("name")
            .string(Call->Name)
            .key("input")
            .raw(Input);
        close(Parts, Key);
        ++Sent;
      } else if (std::holds_alternative<Reasoning>(C)) {
        drop(PartKind::Reasoning, Ref, true);
      } else if (std::holds_alternative<OpaqueBlock>(C)) {
        drop(PartKind::Opaque, Ref, true);
      } else {
        drop(PartKind::Attachment, Ref);
      }
    }
    emit("assistant", Parts, Sent);
  }

  void message(uint32_t Index, const ToolMessage &M) {
    JsonWriter Parts;
    Parts.beginArray();
    for (size_t J = 0; J < M.Results.size(); ++J) {
      const ToolResult &Result = M.Results[J];
      const auto ResultIndex = static_cast<uint32_t>(J);
      JsonWriter Content;
      Content.beginArray();
      size_t Outputs = 0;
      for (size_t K = 0; K < Result.Output.size(); ++K) {
        const auto OutputIndex = static_cast<uint32_t>(K);
        const PartKey Key = partKey(Index, ResultIndex, OutputIndex);
        if (const auto *T = std::get_if<TextContent>(&Result.Output[K])) {
          Outputs += textBlock(Content, T->Text, Key);
        } else if (mediaBlock(Content, std::get<Attachment>(Result.Output[K]),
                              Key, false)) {
          ++Outputs;
        } else {
          drop(PartKind::Attachment, PartRef{Index, ResultIndex, OutputIndex});
        }
      }
      Content.endArray();
      Parts.beginObject()
          .key("type")
          .string("tool_result")
          .key("tool_use_id")
          .string(Result.CallId);
      if (Result.IsError) {
        Parts.key("is_error").boolean(true);
      }
      std::string Blocks = Content.take();
      if (Outputs) {
        Parts.key("content").raw(Blocks);
      }
      close(Parts, partKey(Index, ResultIndex));
    }
    emit("user", Parts, M.Results.size());
  }

  void tools(const ChatOptions &O) {
    if (O.Tools.empty()) {
      return;
    }
    W.key("tools").beginArray();
    for (const auto &Tool : O.Tools) {
      W.beginObject().key("name").string(Tool.Name);
      if (!Tool.Description.empty()) {
        W.key("description").string(Tool.Description);
      }
      W.key("input_schema");
      if (Tool.Input == ToolDef::InputKind::JsonSchema) {
        W.raw(checkedSchema(Tool.Schema,
                            "the schema of tool " + Tool.Name +
                                " is not a JSON object",
                            Failure));
      } else {
        W.raw(freeformTool(Tool, Freeform, Adapt));
      }
      W.endObject();
    }
    W.endArray();

    std::string_view Type;
    std::string_view Name;
    if (O.Choice) {
      const bool Forced = Model.Traits.ForcedToolChoice && !ManualThinking;
      switch (O.Choice->Case) {
      case ToolChoice::Kind::Auto:
        Type = "auto";
        break;
      case ToolChoice::Kind::None:
        Type = "none";
        break;
      case ToolChoice::Kind::Required:
        Type = Forced ? "any" : "auto";
        break;
      case ToolChoice::Kind::Specific:
        Type = Forced ? "tool" : "auto";
        if (Forced) {
          Name = O.Choice->Name;
        }
        break;
      }
      if (!Forced && (O.Choice->Case == ToolChoice::Kind::Required ||
                      O.Choice->Case == ToolChoice::Kind::Specific)) {
        ignore(RequestOption::ToolChoice);
      }
    }
    const bool Serial = O.ParallelToolCalls && !*O.ParallelToolCalls;
    if (Serial && Type.empty()) {
      Type = "auto";
    }
    if (Type.empty()) {
      return;
    }
    W.key("tool_choice").beginObject().key("type").string(Type);
    if (!Name.empty()) {
      W.key("name").string(Name);
    }
    if (Serial && Type != "none") {
      W.key("disable_parallel_tool_use").boolean(true);
    }
    W.endObject();
  }

  void enabled(uint32_t Budget) {
    ManualThinking = true;
    W.key("thinking")
        .beginObject()
        .key("type")
        .string("enabled")
        .key("budget_tokens")
        .number(uint64_t{Budget})
        .endObject();
  }

  void adaptive() {
    W.key("thinking")
        .beginObject()
        .key("type")
        .string("adaptive")
        .key("display")
        .string("summarized")
        .endObject();
  }

  void thinking(const ThinkingMode &Mode, uint32_t MaxTokens,
                const std::optional<std::string> &Effort) {
    const ModelTraits &T = Model.Traits;
    const bool BudgetFits = MaxTokens > MinThinkingBudget;
    const uint32_t Ceiling = std::max(MinThinkingBudget, MaxTokens - 1);
    switch (Mode.Case) {
    case ThinkingMode::Kind::Adaptive:
      if (T.ThinkingAdaptive) {
        adaptive();
      } else if (T.ThinkingBudget && BudgetFits) {
        const uint32_t Budget =
            std::clamp(AdaptiveFallbackBudget, MinThinkingBudget, Ceiling);
        enabled(Budget);
        clamp(RequestOption::Thinking, std::to_string(Budget));
      } else {
        ignore(RequestOption::Thinking);
      }
      break;
    case ThinkingMode::Kind::Off: {
      const bool EffortFits = !Effort || *Effort == "low" ||
                              *Effort == "medium" || *Effort == "high";
      if (T.ThinkingOff && (!T.ThinkingOffAtHighOnly || EffortFits)) {
        W.key("thinking")
            .beginObject()
            .key("type")
            .string("disabled")
            .endObject();
      } else {
        ignore(RequestOption::Thinking);
      }
      break;
    }
    case ThinkingMode::Kind::Budget:
      if (T.ThinkingBudget && BudgetFits) {
        const uint32_t Budget =
            std::clamp(Mode.Budget, MinThinkingBudget, Ceiling);
        enabled(Budget);
        if (Budget != Mode.Budget) {
          clamp(RequestOption::Thinking, std::to_string(Budget));
        }
      } else if (!T.ThinkingBudget && T.ThinkingAdaptive) {
        adaptive();
        clamp(RequestOption::Thinking, "adaptive");
      } else {
        ignore(RequestOption::Thinking);
      }
      break;
    }
  }

  void outputConfig(const std::optional<std::string> &Effort,
                    const ResponseFormat2 &Format) {
    std::optional<std::string> Schema;
    if (Format.Case == ResponseFormat2::Kind::JsonObject) {
      ignore(RequestOption::ResponseFormat);
    } else if (Format.Case == ResponseFormat2::Kind::JsonSchema) {
      Schema = checkedSchema(
          Format.Schema,
          "the schema of the response format is not a JSON object", Failure);
    }
    if (!Effort && !Schema) {
      return;
    }
    W.key("output_config").beginObject();
    if (Effort) {
      W.key("effort").string(*Effort);
    }
    if (Schema) {
      W.key("format")
          .beginObject()
          .key("type")
          .string("json_schema")
          .key("schema")
          .raw(*Schema)
          .endObject();
    }
    W.endObject();
  }

  void options(uint32_t MaxTokens) {
    const ChatOptions &O = Request.Options;
    if (!O.Stop.empty()) {
      W.key("stop_sequences").beginArray();
      for (const auto &S : O.Stop) {
        W.string(S);
      }
      W.endArray();
    }
    std::optional<std::string> Effort;
    if (O.Effort) {
      Effort = mapEffort(*O.Effort, Model.Traits.Efforts, Adapt);
    }
    if (O.Thinking) {
      thinking(*O.Thinking, MaxTokens, Effort);
    }
    tools(O);
    outputConfig(Effort, O.Format);
    const std::array<std::pair<bool, RequestOption>, 10> Ignored{{
        {O.Temperature.has_value(), RequestOption::Temperature},
        {O.TopK.has_value(), RequestOption::TopK},
        {O.TopP.has_value(), RequestOption::TopP},
        {O.MinP.has_value(), RequestOption::MinP},
        {O.FrequencyPenalty.has_value(), RequestOption::FrequencyPenalty},
        {O.PresencePenalty.has_value(), RequestOption::PresencePenalty},
        {O.RepeatPenalty.has_value(), RequestOption::RepeatPenalty},
        {O.PenaltyLastN.has_value(), RequestOption::PenaltyLastN},
        {!O.LogitBias.empty(), RequestOption::LogitBias},
        {O.Seed.has_value(), RequestOption::Seed},
    }};
    for (const auto &[Set, Option] : Ignored) {
      if (Set) {
        ignore(Option);
      }
    }
  }

  const ModelHandle &Model;
  const ChatRequest &Request;
  std::vector<Adaptation> &Adapt;
  std::set<std::string> &Freeform;
  const std::set<PartKey> &Marks;
  std::set<PartKey> Markable;
  bool LastSentUser = false;
  bool ManualThinking = false;
  JsonWriter W;
  std::optional<RequestError> Failure;
};

// A content block rebuilt from content_block_start and its deltas.
struct StreamBlock {
  std::string Type;
  std::string Start;
  std::string Text;
  std::string Signature;
  std::string Json;
  bool HasJson = false;
  std::vector<std::string> CitationJson;
  std::vector<Citation> Citations;
  std::optional<size_t> Call;
  bool Closed = false;
};

// A finished reply part, or the position of a tool call.
struct ReplyEntry {
  std::optional<AssistantPart> Part;
  std::optional<size_t> Call;
};

class AnthropicDecoder final : public StreamDecoder {
public:
  AnthropicDecoder(std::optional<std::string> Key, std::string BindingModel,
                   const PreparedRequest &P)
      : Key(std::move(Key)), BindingModel(std::move(BindingModel)),
        Freeform(P.FreeformTools), Adaptations(P.Adaptations) {}

  cxx20::expected<void, GenerationError>
  onEvent(const SseEvent &Event, std::vector<Chunk> &Out) override {
    if (Done) {
      return {};
    }
    auto Doc = JsonDoc::parse(Event.Data);
    if (!Doc || !Doc->root().is_object()) {
      return GenerationUnex(invalidEvent());
    }
    const auto Root = Doc->root();
    const std::string_view Type = getString(Root, "type").value_or("");
    if (Type == "error") {
      simdjson::dom::element Error;
      if (Root["error"].get(Error) || !Error.is_object()) {
        return GenerationUnex(invalidEvent());
      }
      return GenerationUnex(eventError(Error));
    }
    if (Type == "message_start") {
      simdjson::dom::element Message;
      if (!Root["message"].get(Message) && Message.is_object()) {
        if (auto Name = getString(Message, "model"); Name && Model.empty()) {
          Model = safeText(*Name, Key);
        }
        if (auto U = getObject(Message, "usage")) {
          usage(*U);
        }
      }
      return {};
    }
    if (Type == "content_block_start") {
      return blockStart(Root, Out);
    }
    if (Type == "content_block_delta") {
      return blockDelta(Root, Out);
    }
    if (Type == "content_block_stop") {
      if (auto *Block = find(Root)) {
        close(*Block, Out);
      }
      return {};
    }
    if (Type == "message_delta") {
      if (auto Delta = getObject(Root, "delta")) {
        if (auto Reason =
                getString(simdjson::dom::element(*Delta), "stop_reason")) {
          Finish = finishReason(*Reason);
        }
      }
      if (auto U = getObject(Root, "usage")) {
        usage(*U);
        if (auto Output = getU32(simdjson::dom::element(*U), "output_tokens")) {
          OutputTokens = Output;
        }
      }
      return {};
    }
    if (Type == "message_stop") {
      Done = true;
    }
    return {};
  }

  bool done() const noexcept override { return Done; }

  cxx20::expected<Completion, GenerationError> finish(bool Clean) override {
    if (!Clean || !Done) {
      return GenerationUnex(replyCutOff());
    }
    std::vector<Chunk> Ignored;
    for (auto &Block : Blocks) {
      if (!Block.Closed) {
        close(Block, Ignored);
      }
    }
    Completion C;
    C.Model = Model;
    C.Finish = Finish.value_or(FinishReason{FinishReason::Kind::Other, ""});
    C.Adaptations = std::move(Adaptations);
    if (Input) {
      const uint64_t Prompt =
          uint64_t{*Input} + CacheRead.value_or(0) + CacheWrite.value_or(0);
      C.Tokens.PromptTokens = static_cast<uint32_t>(
          std::min<uint64_t>(Prompt, std::numeric_limits<uint32_t>::max()));
    }
    C.Tokens.CachedPromptTokens = CacheRead;
    C.Tokens.CacheWriteTokens = CacheWrite;
    C.Tokens.CompletionTokens = OutputTokens;
    const FinishReason Earlier{FinishReason::Kind::Stop, ""};
    for (auto &Entry : Entries) {
      if (Entry.Part) {
        C.Message.Content.push_back(std::move(*Entry.Part));
        continue;
      }
      const size_t Index = *Entry.Call;
      const bool Last = Index + 1 == Calls.size();
      auto Kept =
          finishToolCalls({std::move(Calls[Index])}, Last ? C.Finish : Earlier,
                          Freeform, C.Adaptations);
      for (auto &Call : Kept) {
        C.Message.Content.push_back(
            AssistantPart{std::move(Call), std::nullopt, {}});
      }
    }
    return C;
  }

private:
  static GenerationError invalidEvent() {
    return generationError(GenerationError::Kind::Other,
                           "the provider sent an invalid event");
  }

  GenerationError eventError(simdjson::dom::element E) const {
    const std::string_view Type = getString(E, "type").value_or("");
    auto Kind = GenerationError::Kind::Other;
    if (Type == "overloaded_error" || Type == "api_error") {
      Kind = GenerationError::Kind::TemporarilyUnavailable;
    } else if (Type == "rate_limit_error") {
      Kind = GenerationError::Kind::RateLimited;
    }
    auto Err = generationError(
        Kind,
        safeText(
            getString(E, "message").value_or("the provider reported an error"),
            Key));
    if (Kind == GenerationError::Kind::RateLimited) {
      Err.Rate.Detail = Err.Text;
    }
    return Err;
  }

  void usage(simdjson::dom::object Object) {
    const simdjson::dom::element U = Object;
    if (auto V = getU32(U, "input_tokens")) {
      Input = V;
    }
    if (auto V = getU32(U, "cache_read_input_tokens")) {
      CacheRead = V;
    }
    if (auto V = getU32(U, "cache_creation_input_tokens")) {
      CacheWrite = V;
    }
  }

  FinishReason finishReason(std::string_view Reason) const {
    FinishReason F;
    if (Reason == "end_turn") {
      F.Case = FinishReason::Kind::Stop;
    } else if (Reason == "stop_sequence") {
      F.Case = FinishReason::Kind::StopSequence;
    } else if (Reason == "max_tokens") {
      F.Case = FinishReason::Kind::MaxTokens;
    } else if (Reason == "tool_use") {
      F.Case = FinishReason::Kind::ToolCalls;
    } else if (Reason == "refusal") {
      F.Case = FinishReason::Kind::Refusal;
    } else if (Reason == "pause_turn") {
      F.Case = FinishReason::Kind::PauseTurn;
    } else if (Reason == "model_context_window_exceeded") {
      F.Case = FinishReason::Kind::ContextLength;
    } else {
      F.Case = FinishReason::Kind::Other;
      F.Other = safeText(Reason, Key);
    }
    return F;
  }

  StreamBlock *find(simdjson::dom::element Root) {
    auto Index = getU64(Root, "index");
    if (!Index) {
      return nullptr;
    }
    auto It = Positions.find(*Index);
    if (It == Positions.end() || Blocks[It->second].Closed) {
      return nullptr;
    }
    return &Blocks[It->second];
  }

  cxx20::expected<void, GenerationError> blockStart(simdjson::dom::element Root,
                                                    std::vector<Chunk> &Out) {
    auto Index = getU64(Root, "index");
    simdjson::dom::element Start;
    if (!Index || Root["content_block"].get(Start) || !Start.is_object() ||
        !getString(Start, "type") || Positions.count(*Index)) {
      return GenerationUnex(invalidEvent());
    }
    StreamBlock Block;
    Block.Type = std::string(*getString(Start, "type"));
    if (Block.Type == "tool_use") {
      if (!Limits.addToolCall()) {
        return GenerationUnex(replyTooLarge());
      }
      PendingToolCall Pending = openToolCall(
          getString(Start, "id"), getString(Start, "name").value_or(""),
          static_cast<uint32_t>(Calls.size()), Key);
      simdjson::dom::element ToolInput;
      Pending.Arguments =
          Start["input"].get(ToolInput) ? std::string() : minify(ToolInput);
      if (!Limits.addBytes(Pending.Arguments.size())) {
        return GenerationUnex(replyTooLarge());
      }
      ToolCallDelta Delta;
      Delta.Index = static_cast<uint32_t>(Calls.size());
      Delta.Id = Pending.Id;
      Delta.Name = Pending.Name;
      Out.push_back(Chunk{std::move(Delta), {}, {}, {}});
      Block.Call = Calls.size();
      Calls.push_back(std::move(Pending));
    } else {
      if (!Limits.addPart()) {
        return GenerationUnex(replyTooLarge());
      }
      if (Block.Type == "text") {
        Block.Text = getString(Start, "text").value_or("");
      } else if (Block.Type == "thinking") {
        Block.Text = getString(Start, "thinking").value_or("");
        Block.Signature = getString(Start, "signature").value_or("");
      } else {
        Block.Start = minify(Start);
      }
      if (!Limits.addBytes(Block.Text.size() + Block.Signature.size() +
                           Block.Start.size())) {
        return GenerationUnex(replyTooLarge());
      }
    }
    Positions.emplace(*Index, Blocks.size());
    Blocks.push_back(std::move(Block));
    return {};
  }

  cxx20::expected<void, GenerationError> blockDelta(simdjson::dom::element Root,
                                                    std::vector<Chunk> &Out) {
    StreamBlock *Block = find(Root);
    simdjson::dom::element Delta;
    if (!Block || Root["delta"].get(Delta) || !Delta.is_object()) {
      return {};
    }
    const std::string_view Type = getString(Delta, "type").value_or("");
    auto add = [&](std::string &Buf, std::string_view Piece) {
      if (!Limits.addBytes(Piece.size())) {
        return false;
      }
      Buf += Piece;
      return true;
    };
    if (Type == "text_delta") {
      const std::string_view Piece = getString(Delta, "text").value_or("");
      if (!add(Block->Text, Piece)) {
        return GenerationUnex(replyTooLarge());
      }
      if (!Piece.empty()) {
        Out.push_back(Chunk{TextContent{std::string(Piece)}, {}, {}, {}});
      }
    } else if (Type == "thinking_delta") {
      const std::string_view Piece = getString(Delta, "thinking").value_or("");
      if (!add(Block->Text, Piece)) {
        return GenerationUnex(replyTooLarge());
      }
      if (!Piece.empty()) {
        Out.push_back(Chunk{ReasoningText{std::string(Piece)}, {}, {}, {}});
      }
    } else if (Type == "signature_delta") {
      if (!add(Block->Signature, getString(Delta, "signature").value_or(""))) {
        return GenerationUnex(replyTooLarge());
      }
    } else if (Type == "citations_delta") {
      simdjson::dom::element Cite;
      if (!Delta["citation"].get(Cite) && Cite.is_object()) {
        return citation(*Block, Cite);
      }
    } else if (Type == "input_json_delta") {
      const std::string_view Piece =
          getString(Delta, "partial_json").value_or("");
      if (!add(Block->Json, Piece)) {
        return GenerationUnex(replyTooLarge());
      }
      Block->HasJson = true;
      if (Block->Call) {
        ToolCallDelta Chunked;
        Chunked.Index = static_cast<uint32_t>(*Block->Call);
        Chunked.ArgumentsDelta = std::string(Piece);
        Out.push_back(Chunk{std::move(Chunked), {}, {}, {}});
      }
    }
    return {};
  }

  cxx20::expected<void, GenerationError> citation(StreamBlock &Block,
                                                  simdjson::dom::element Cite) {
    Citation C;
    if (auto Url = getString(Cite, "url")) {
      C.Url = safeText(*Url, Key);
    }
    auto Title = getString(Cite, "title");
    if (!Title) {
      Title = getString(Cite, "document_title");
    }
    if (Title) {
      C.Title = safeText(*Title, Key);
    }
    if (auto Cited = getString(Cite, "cited_text")) {
      C.CitedText = std::string(*Cited);
    }
    std::string Json = minify(Cite);
    if (!Limits.addCitation(Json.size())) {
      return GenerationUnex(replyTooLarge());
    }
    Block.CitationJson.push_back(std::move(Json));
    Block.Citations.push_back(std::move(C));
    return {};
  }

  std::string opaque(std::string_view BlockJson) const {
    return makeOpaque(ProviderName, Model.empty() ? BindingModel : Model,
                      BlockJson);
  }

  // The start block with the joined input deltas in place of its input.
  static std::string rebuild(const StreamBlock &Block) {
    if (!Block.HasJson) {
      return Block.Start;
    }
    auto Start = JsonDoc::parse(Block.Start);
    auto Input = JsonDoc::parse(Block.Json);
    simdjson::dom::object Fields;
    if (!Start || !Input || Start->root().get(Fields)) {
      return Block.Start;
    }
    const std::string Joined = minify(Input->root());
    JsonWriter W;
    W.beginObject();
    bool Replaced = false;
    for (auto Field : Fields) {
      W.key(Field.key);
      if (Field.key == "input") {
        W.raw(Joined);
        Replaced = true;
      } else {
        W.raw(minify(Field.value));
      }
    }
    if (!Replaced) {
      W.key("input").raw(Joined);
    }
    W.endObject();
    return W.take();
  }

  void close(StreamBlock &Block, std::vector<Chunk> &Out) {
    Block.Closed = true;
    if (Block.Call) {
      if (Block.HasJson) {
        Calls[*Block.Call].Arguments = std::move(Block.Json);
      }
      Entries.push_back(ReplyEntry{std::nullopt, Block.Call});
      return;
    }
    if (Block.Type == "text") {
      if (Block.Text.empty() && Block.Citations.empty()) {
        return;
      }
      AssistantPart Part{TextContent{Block.Text}, std::nullopt, {}};
      if (!Block.Citations.empty()) {
        JsonWriter W;
        W.beginObject()
            .key("type")
            .string("text")
            .key("text")
            .string(Block.Text)
            .key("citations")
            .beginArray();
        for (const auto &Json : Block.CitationJson) {
          W.raw(Json);
        }
        W.endArray().endObject();
        Part.Opaque = opaque(W.take());
        Part.Citations = std::move(Block.Citations);
      }
      Entries.push_back(ReplyEntry{std::move(Part), std::nullopt});
      return;
    }
    if (Block.Type == "thinking") {
      JsonWriter W;
      W.beginObject()
          .key("type")
          .string("thinking")
          .key("thinking")
          .string(Block.Text)
          .key("signature")
          .string(Block.Signature)
          .endObject();
      Reasoning Thought;
      if (!Block.Text.empty()) {
        Thought.Summary.push_back(Block.Text);
      }
      Entries.push_back(
          ReplyEntry{AssistantPart{std::move(Thought), opaque(W.take()), {}},
                     std::nullopt});
      return;
    }
    AssistantPart Part;
    if (Block.Type == "redacted_thinking") {
      Part = AssistantPart{Reasoning{}, opaque(Block.Start), {}};
    } else {
      std::string Json = rebuild(Block);
      Part.Opaque = opaque(Json);
      Part.Content = OpaqueBlock{safeText(Block.Type, Key), std::move(Json)};
    }
    Out.push_back(Chunk{Part, {}, {}, {}});
    Entries.push_back(ReplyEntry{std::move(Part), std::nullopt});
  }

  std::optional<std::string> Key;
  std::string BindingModel;
  std::set<std::string> Freeform;
  std::vector<Adaptation> Adaptations;
  bool Done = false;
  std::string Model;
  std::vector<StreamBlock> Blocks;
  std::map<uint64_t, size_t> Positions;
  std::vector<ReplyEntry> Entries;
  std::vector<PendingToolCall> Calls;
  std::optional<FinishReason> Finish;
  std::optional<uint32_t> Input, CacheRead, CacheWrite, OutputTokens;
  ReplyLimits Limits;
};

bool contains(std::string_view Text, std::string_view Part) noexcept {
  return Text.find(Part) != std::string_view::npos;
}

bool isWordChar(char C) noexcept {
  return (C >= 'a' && C <= 'z') || (C >= 'A' && C <= 'Z') ||
         (C >= '0' && C <= '9') || C == '_';
}

// Field as `field`, as field: or as the start of a field.path.
bool namesField(std::string_view Message, std::string_view Field) noexcept {
  for (size_t Pos = Message.find(Field); Pos != std::string_view::npos;
       Pos = Message.find(Field, Pos + 1)) {
    const size_t End = Pos + Field.size();
    const char Before = Pos > 0 ? Message[Pos - 1] : ' ';
    const char After = End < Message.size() ? Message[End] : ' ';
    if (Before == '`' && After == '`') {
      return true;
    }
    if (isWordChar(Before) || Before == '.') {
      continue;
    }
    if (After == ':' || (After == '.' && End + 1 < Message.size() &&
                         isWordChar(Message[End + 1]))) {
      return true;
    }
  }
  return false;
}

// True when the message is about a path in the request messages.
bool namesMessages(std::string_view Message) noexcept {
  const std::string_view Path = Message.substr(0, Message.find(": "));
  return Path == "messages" || Path.rfind("messages.", 0) == 0;
}

bool namesOption(std::string_view Message) noexcept {
  static constexpr std::array<std::string_view, 6> Fields{
      "max_tokens",    "thinking",       "tool_choice",
      "output_config", "stop_sequences", "tools"};
  return std::any_of(Fields.begin(), Fields.end(), [&](std::string_view F) {
    return namesField(Message, F);
  });
}

class AnthropicCodec final : public ProviderCodec {
public:
  explicit AnthropicCodec(std::shared_ptr<const ModelHandle> Model)
      : Model(std::move(Model)) {}

  cxx20::expected<PreparedRequest, RequestError>
  prepare(const ChatRequest &Request) const override {
    PreparedRequest P;
    auto Checked = checkRequest(Request, *Model, P.Adaptations);
    if (!Checked) {
      return RequestUnex(Checked.error());
    }
    const uint32_t MaxTokens = Checked->value_or(
        Model->Description.MaxOutputTokens
            ? std::min(*Model->Description.MaxOutputTokens, DefaultMaxTokens)
            : FallbackMaxTokens);
    const std::set<PartKey> NoMarks;
    RequestBuilder Builder(*Model, Request, P.Adaptations, P.FreeformTools,
                           NoMarks);
    auto Body = Builder.build(MaxTokens);
    if (!Body) {
      return RequestUnex(std::move(Body.error()));
    }
    std::set<PartKey> Marks;
    for (const auto &Point : Request.Options.Meta.CachePoints) {
      if (Marks.size() == MaxCachePoints) {
        break;
      }
      if (Builder.markable().count(partKey(Point))) {
        Marks.insert(partKey(Point));
      }
    }
    if (!Marks.empty()) {
      std::vector<Adaptation> Again;
      std::set<std::string> Freeform;
      RequestBuilder Marked(*Model, Request, Again, Freeform, Marks);
      Body = Marked.build(MaxTokens);
      if (!Body) {
        return RequestUnex(std::move(Body.error()));
      }
    }
    P.Http.Body = std::move(*Body);
    P.Http.Method = "POST";
    P.Http.Target = Model->Endpoint;
    P.Http.Headers.emplace_back("Content-Type", "application/json");
    P.Http.Headers.emplace_back("Accept", "text/event-stream");
    P.Http.Headers.emplace_back("anthropic-version", std::string(ApiVersion));
    if (Model->Key) {
      P.Http.Headers.emplace_back("x-api-key", *Model->Key);
    }
    if (const auto &Trace = Request.Options.Meta.TraceParent;
        Trace && isTraceParent(*Trace)) {
      P.Http.Headers.emplace_back("traceparent", *Trace);
    }
    if (auto Res = checkPrepared(Request, P); !Res) {
      return RequestUnex(Res.error());
    }
    return P;
  }

  std::unique_ptr<StreamDecoder>
  decoder(const PreparedRequest &Prepared) const override {
    return std::make_unique<AnthropicDecoder>(Model->Key, Model->Binding.Model,
                                              Prepared);
  }

  RequestError classify(const ResponseHead &Head,
                        std::string_view Body) const override {
    const uint16_t Status = Head.Status;
    const std::string Http = fmt::format("HTTP {}", Status);
    std::string_view Type;
    std::optional<std::string_view> Message;
    auto Doc = JsonDoc::parse(Body);
    if (Doc) {
      if (auto Error = getObject(Doc->root(), "error")) {
        const simdjson::dom::element E = *Error;
        Type = getString(E, "type").value_or("");
        Message = getString(E, "message");
      }
    }
    const std::string_view Said = Message.value_or("");
    auto make = [&](RequestError::Kind Case) {
      return requestError(
          Case, safeText(Message ? std::string(*Message) : Http, Model->Key));
    };
    auto quota = [&]() {
      auto Err = make(RequestError::Kind::QuotaExhausted);
      Err.Account.Detail = Err.Text;
      return Err;
    };
    auto rate = [&]() {
      auto Err = make(RequestError::Kind::RateLimited);
      Err.Rate.RetryAfterSeconds = retryAfterSeconds(Head);
      Err.Rate.Detail = Err.Text;
      return Err;
    };
    auto tooLarge = [&]() {
      auto Err = make(RequestError::Kind::TooLarge);
      Err.Size.What = "request";
      return Err;
    };
    if (Type == "authentication_error" || Type == "permission_error" ||
        Status == 401 || Status == 403) {
      return requestError(
          RequestError::Kind::NotAuthenticated,
          fmt::format("the provider rejected the credentials (HTTP {})",
                      Status));
    }
    if (Type == "billing_error") {
      return quota();
    }
    if (Type == "rate_limit_error") {
      return rate();
    }
    if (Type == "request_too_large") {
      return tooLarge();
    }
    if (Type == "overloaded_error" || Type == "api_error" ||
        Type == "timeout_error") {
      return make(RequestError::Kind::TemporarilyUnavailable);
    }
    if (Type == "invalid_request_error") {
      if (Said.rfind("prompt is too long", 0) == 0 ||
          contains(Said, "exceed context limit")) {
        auto Err = make(RequestError::Kind::ContextLengthExceeded);
        Err.Overflow.Detail = Err.Text;
        unsigned Prompt = 0, Limit = 0;
        const std::string Text(Said);
        if (std::sscanf(Text.c_str(),
                        "prompt is too long: %u tokens > %u maximum", &Prompt,
                        &Limit) == 2) {
          Err.Overflow.PromptTokens = Prompt;
          Err.Overflow.ContextLength = Limit;
        }
        return Err;
      }
      if (contains(Said, "credit balance")) {
        return quota();
      }
      if (!namesMessages(Said) && namesOption(Said)) {
        return make(RequestError::Kind::InvalidOptions);
      }
    } else if (auto Err = statusError(
                   Head, safeText(Message ? std::string(*Message) : Http,
                                  Model->Key))) {
      return std::move(*Err);
    }
    return requestError(
        RequestError::Kind::Other,
        safeText(Message ? Http + ": " + std::string(*Message) : Http,
                 Model->Key));
  }

private:
  std::shared_ptr<const ModelHandle> Model;
};

} // namespace

std::unique_ptr<ProviderCodec>
makeAnthropicCodec(std::shared_ptr<const ModelHandle> Model) {
  return std::make_unique<AnthropicCodec>(std::move(Model));
}

} // namespace Agent
} // namespace WasmEdge
