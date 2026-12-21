// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/openai.h"
#include "core/json.h"
#include "core/jsonread.h"
#include "core/openaishared.h"

#include <algorithm>
#include <array>
#include <fmt/format.h>
#include <limits>
#include <map>
#include <utility>

namespace WasmEdge {
namespace Agent {

namespace {

using RequestUnex = cxx20::unexpected<RequestError>;
using GenerationUnex = cxx20::unexpected<GenerationError>;

bool isImage(std::string_view MediaType) noexcept {
  return MediaType == "image/png" || MediaType == "image/jpeg" ||
         MediaType == "image/gif" || MediaType == "image/webp";
}

class RequestBuilder {
public:
  RequestBuilder(const ModelHandle &Model, const ChatRequest &Request,
                 std::vector<Adaptation> &Adapt,
                 std::set<std::string> &Freeform)
      : Model(Model), Request(Request), Adapt(Adapt), Freeform(Freeform) {}

  cxx20::expected<std::string, RequestError>
  build(std::optional<uint32_t> MaxTokens) {
    W.beginObject().key("model").string(Model.Binding.Model);
    W.key("messages").beginArray();
    for (size_t I = 0; I < Request.Messages.size(); ++I) {
      const auto Index = static_cast<uint32_t>(I);
      std::visit([&](const auto &M) { message(Index, M); },
                 Request.Messages[I]);
    }
    W.endArray();
    W.key("stream").boolean(true);
    W.key("stream_options")
        .beginObject()
        .key("include_usage")
        .boolean(true)
        .endObject();
    options(MaxTokens);
    W.endObject();
    std::string Body = W.take();
    if (Failure) {
      return RequestUnex(std::move(*Failure));
    }
    return Body;
  }

private:
  void drop(PartKind Part, PartRef Location, bool Unavoidable = false) {
    Adapt.push_back(partAdaptation(Adaptation::Kind::PartDropped, Part,
                                   Location, Unavoidable));
  }

  void ignore(RequestOption Option) {
    Adapt.push_back(optionAdaptation(Adaptation::Kind::OptionIgnored, Option));
  }

  void message(uint32_t, const SystemMessage &M) {
    if (M.Text.empty()) {
      return;
    }
    W.beginObject()
        .key("role")
        .string("system")
        .key("content")
        .string(M.Text)
        .endObject();
  }

  bool userAttachment(JsonWriter &Parts, const Attachment &A) {
    const bool Bytes = A.Kind == Attachment::SourceKind::Bytes;
    if (isImage(A.MediaType)) {
      std::string Url;
      if (Bytes) {
        Url = dataUrl(A);
      } else if (A.Kind == Attachment::SourceKind::Url &&
                 urlAllowed(Request, A.Ref)) {
        Url = A.Ref;
      } else {
        return false;
      }
      Parts.beginObject()
          .key("type")
          .string("image_url")
          .key("image_url")
          .beginObject()
          .key("url")
          .string(Url)
          .endObject()
          .endObject();
      return true;
    }
    if (A.MediaType == "application/pdf" && Bytes) {
      Parts.beginObject()
          .key("type")
          .string("file")
          .key("file")
          .beginObject()
          .key("filename")
          .string(A.DisplayName.value_or("file.pdf"))
          .key("file_data")
          .string(dataUrl(A))
          .endObject()
          .endObject();
      return true;
    }
    return false;
  }

  void message(uint32_t Index, const UserMessage &M) {
    JsonWriter Parts;
    Parts.beginArray();
    size_t Sent = 0;
    for (size_t J = 0; J < M.Content.size(); ++J) {
      const auto &Part = M.Content[J];
      if (const auto *Text = std::get_if<TextContent>(&Part)) {
        Parts.beginObject()
            .key("type")
            .string("text")
            .key("text")
            .string(Text->Text)
            .endObject();
        ++Sent;
      } else if (userAttachment(Parts, std::get<Attachment>(Part))) {
        ++Sent;
      } else {
        drop(PartKind::Attachment,
             PartRef{Index, static_cast<uint32_t>(J), std::nullopt});
      }
    }
    Parts.endArray();
    std::string Content = Parts.take();
    if (Sent == 0) {
      return;
    }
    W.beginObject().key("role").string("user").key("content").raw(Content);
    if (M.Name) {
      W.key("name").string(*M.Name);
    }
    W.endObject();
  }

  void message(uint32_t Index, const AssistantMessage &M) {
    std::string Text, RefusalText;
    bool HasText = false, HasRefusal = false;
    std::vector<const ToolCall *> Calls;
    for (size_t J = 0; J < M.Content.size(); ++J) {
      const PartRef Ref{Index, static_cast<uint32_t>(J), std::nullopt};
      const auto &C = M.Content[J].Content;
      if (const auto *T = std::get_if<TextContent>(&C)) {
        Text += T->Text;
        HasText = true;
      } else if (const auto *R = std::get_if<Refusal>(&C)) {
        RefusalText += R->Text;
        HasRefusal = true;
      } else if (const auto *Call = std::get_if<ToolCall>(&C)) {
        Calls.push_back(Call);
      } else if (std::holds_alternative<Reasoning>(C)) {
        drop(PartKind::Reasoning, Ref, true);
      } else if (std::holds_alternative<OpaqueBlock>(C)) {
        drop(PartKind::Opaque, Ref, true);
      } else {
        drop(PartKind::Attachment, Ref);
      }
    }
    W.beginObject().key("role").string("assistant").key("content");
    if (HasText || Calls.empty()) {
      W.string(Text);
    } else {
      W.null();
    }
    if (HasRefusal) {
      W.key("refusal").string(RefusalText);
    }
    if (!Calls.empty()) {
      W.key("tool_calls").beginArray();
      for (const auto *Call : Calls) {
        W.beginObject()
            .key("id")
            .string(Call->Id)
            .key("type")
            .string("function")
            .key("function")
            .beginObject()
            .key("name")
            .string(Call->Name)
            .key("arguments")
            .string(toolArguments(Call->Arguments))
            .endObject()
            .endObject();
      }
      W.endArray();
    }
    W.endObject();
  }

  void message(uint32_t Index, const ToolMessage &M) {
    for (size_t J = 0; J < M.Results.size(); ++J) {
      const ToolResult &Result = M.Results[J];
      for (size_t K = 0; K < Result.Output.size(); ++K) {
        if (!std::holds_alternative<TextContent>(Result.Output[K])) {
          drop(PartKind::Attachment, PartRef{Index, static_cast<uint32_t>(J),
                                             static_cast<uint32_t>(K)});
        }
      }
      W.beginObject()
          .key("role")
          .string("tool")
          .key("tool_call_id")
          .string(Result.CallId)
          .key("content")
          .string(toolResultText(Result))
          .endObject();
    }
  }

  void sampling(std::string_view Key, const std::optional<float> &Value,
                RequestOption Option) {
    if (!Value) {
      return;
    }
    if (Model.Traits.Sampling) {
      W.key(Key).raw(floatJson(*Value));
    } else {
      ignore(Option);
    }
  }

  void logitBias(const std::vector<std::pair<uint32_t, float>> &Bias) {
    if (Bias.empty()) {
      return;
    }
    if (!Model.Traits.Sampling) {
      ignore(RequestOption::LogitBias);
      return;
    }
    bool Changed = false;
    W.key("logit_bias").beginObject();
    for (const auto &[Token, Value] : Bias) {
      const float Clamped = std::clamp(Value, -100.0f, 100.0f);
      Changed = Changed || Clamped != Value;
      W.key(std::to_string(Token)).raw(floatJson(Clamped));
    }
    W.endObject();
    if (Changed) {
      Adapt.push_back(optionAdaptation(Adaptation::Kind::OptionClamped,
                                       RequestOption::LogitBias));
    }
  }

  void tools(const ChatOptions &O) {
    if (O.Tools.empty()) {
      return;
    }
    if (Model.Traits.Tools == ChatTools::Never) {
      Failure = requestError(RequestError::Kind::InvalidOptions,
                             Model.Binding.Model +
                                 " cannot call tools through the chat "
                                 "completions API");
      return;
    }
    W.key("tools").beginArray();
    for (const auto &Tool : O.Tools) {
      W.beginObject().key("type").string("function").key("function");
      W.beginObject().key("name").string(Tool.Name);
      if (!Tool.Description.empty()) {
        W.key("description").string(Tool.Description);
      }
      W.key("parameters");
      if (Tool.Input == ToolDef::InputKind::JsonSchema) {
        W.raw(checkedSchema(Tool.Schema,
                            "the schema of tool " + Tool.Name +
                                " is not a JSON object",
                            Failure));
      } else {
        W.raw(freeformTool(Tool, Freeform, Adapt));
      }
      W.endObject().endObject();
    }
    W.endArray();
    if (O.Choice) {
      W.key("tool_choice");
      switch (O.Choice->Case) {
      case ToolChoice::Kind::Auto:
        W.string("auto");
        break;
      case ToolChoice::Kind::None:
        W.string("none");
        break;
      case ToolChoice::Kind::Required:
        W.string("required");
        break;
      case ToolChoice::Kind::Specific:
        W.beginObject()
            .key("type")
            .string("function")
            .key("function")
            .beginObject()
            .key("name")
            .string(O.Choice->Name)
            .endObject()
            .endObject();
        break;
      }
    }
    if (O.ParallelToolCalls) {
      W.key("parallel_tool_calls").boolean(*O.ParallelToolCalls);
    }
  }

  void responseFormat(const ResponseFormat2 &Format) {
    if (Format.Case == ResponseFormat2::Kind::JsonObject) {
      W.key("response_format")
          .beginObject()
          .key("type")
          .string("json_object")
          .endObject();
    } else if (Format.Case == ResponseFormat2::Kind::JsonSchema) {
      const std::string Schema = checkedSchema(
          Format.Schema,
          "the schema of the response format is not a JSON object", Failure);
      W.key("response_format")
          .beginObject()
          .key("type")
          .string("json_schema")
          .key("json_schema")
          .beginObject()
          .key("name")
          .string("response")
          .key("schema")
          .raw(Schema)
          .key("strict")
          .boolean(true)
          .endObject()
          .endObject();
    }
  }

  void options(std::optional<uint32_t> MaxTokens) {
    const ChatOptions &O = Request.Options;
    if (MaxTokens) {
      W.key(Model.Binding.Url ? "max_tokens" : "max_completion_tokens")
          .number(uint64_t{*MaxTokens});
    }
    sampling("temperature", O.Temperature, RequestOption::Temperature);
    sampling("top_p", O.TopP, RequestOption::TopP);
    sampling("frequency_penalty", O.FrequencyPenalty,
             RequestOption::FrequencyPenalty);
    sampling("presence_penalty", O.PresencePenalty,
             RequestOption::PresencePenalty);
    logitBias(O.LogitBias);
    if (O.Seed) {
      W.key("seed").number(*O.Seed);
    }
    if (!O.Stop.empty()) {
      W.key("stop").beginArray();
      for (const auto &S : O.Stop) {
        W.string(S);
      }
      W.endArray();
    }
    responseFormat(O.Format);
    tools(O);
    if (O.Meta.CacheKey) {
      W.key("prompt_cache_key")
          .string(cacheKeyHash(Request.CacheScope, *O.Meta.CacheKey));
    }
    if (!O.Tools.empty() && Model.Traits.Tools == ChatTools::NoEffort) {
      W.key("reasoning_effort").string("none");
      if (O.Effort) {
        Adapt.push_back(optionAdaptation(Adaptation::Kind::OptionClamped,
                                         RequestOption::Effort,
                                         *O.Effort + " -> none"));
      }
    } else if (O.Effort) {
      if (auto Effort = mapEffort(*O.Effort, Model.Traits.Efforts, Adapt)) {
        W.key("reasoning_effort").string(*Effort);
      }
    }
    if (O.TopK) {
      ignore(RequestOption::TopK);
    }
    if (O.MinP) {
      ignore(RequestOption::MinP);
    }
    if (O.RepeatPenalty) {
      ignore(RequestOption::RepeatPenalty);
    }
    if (O.PenaltyLastN) {
      ignore(RequestOption::PenaltyLastN);
    }
    if (O.Thinking) {
      ignore(RequestOption::Thinking);
    }
  }

  const ModelHandle &Model;
  const ChatRequest &Request;
  std::vector<Adaptation> &Adapt;
  std::set<std::string> &Freeform;
  JsonWriter W;
  std::optional<RequestError> Failure;
};

class OpenAIDecoder final : public StreamDecoder {
public:
  OpenAIDecoder(std::optional<std::string> Key, const PreparedRequest &P)
      : Key(std::move(Key)), Freeform(P.FreeformTools),
        Adaptations(P.Adaptations) {}

  cxx20::expected<void, GenerationError>
  onEvent(const SseEvent &Event, std::vector<Chunk> &Out) override {
    if (Done) {
      return {};
    }
    if (Event.Data == "[DONE]") {
      Done = true;
      return {};
    }
    auto Doc = JsonDoc::parse(Event.Data);
    if (!Doc || !Doc->root().is_object()) {
      return GenerationUnex(generationError(
          GenerationError::Kind::Other, "the provider sent an invalid event"));
    }
    const auto Root = Doc->root();
    if (auto Error = getObject(Root, "error")) {
      return GenerationUnex(openAIEventError(*Error, Key));
    }
    if (!HasModel) {
      if (auto Name = getString(Root, "model")) {
        Model = safeText(*Name, Key);
        HasModel = true;
      }
    }
    if (auto Usage = getObject(Root, "usage")) {
      usage(*Usage);
    }
    simdjson::dom::array Choices;
    simdjson::dom::element Choice;
    if (Root["choices"].get(Choices) || Choices.at(0).get(Choice)) {
      return {};
    }
    if (auto Delta = getObject(Choice, "delta")) {
      if (auto Res = delta(*Delta, Out); !Res) {
        return Res;
      }
    }
    if (auto Reason = getString(Choice, "finish_reason")) {
      Finish = finishReason(*Reason);
    }
    return {};
  }

  bool done() const noexcept override { return Done; }

  cxx20::expected<Completion, GenerationError> finish(bool Clean) override {
    if (!Clean || !Finish) {
      return GenerationUnex(replyCutOff());
    }
    Completion C;
    C.Model = Model;
    C.Tokens = Tokens;
    C.Finish = *Finish;
    C.Adaptations = std::move(Adaptations);
    if (HasReasoning) {
      C.Message.Content.push_back(
          AssistantPart{Reasoning{{ReasoningBuf}}, std::nullopt, {}});
    }
    if (HasText || !Citations.empty()) {
      AssistantPart Part{TextContent{Text}, std::nullopt, {}};
      Part.Citations = resolveCitations(Text, Citations);
      C.Message.Content.push_back(std::move(Part));
    }
    if (HasRefusal) {
      C.Message.Content.push_back(
          AssistantPart{Refusal{RefusalBuf}, std::nullopt, {}});
    }
    auto Kept =
        finishToolCalls(std::move(Calls), C.Finish, Freeform, C.Adaptations);
    if (C.Finish.Case == FinishReason::Kind::Stop && !Kept.empty()) {
      C.Finish.Case = FinishReason::Kind::ToolCalls;
    }
    for (auto &Call : Kept) {
      C.Message.Content.push_back(
          AssistantPart{std::move(Call), std::nullopt, {}});
    }
    return C;
  }

private:
  void usage(simdjson::dom::object Object) {
    const simdjson::dom::element U = Object;
    Tokens.PromptTokens = getU32(U, "prompt_tokens");
    Tokens.CompletionTokens = getU32(U, "completion_tokens");
    if (auto Details = getObject(U, "prompt_tokens_details")) {
      Tokens.CachedPromptTokens =
          getU32(simdjson::dom::element(*Details), "cached_tokens");
    }
    if (auto Details = getObject(U, "completion_tokens_details")) {
      Tokens.ReasoningTokens =
          getU32(simdjson::dom::element(*Details), "reasoning_tokens");
    }
  }

  FinishReason finishReason(std::string_view Reason) const {
    FinishReason F;
    if (Reason == "stop") {
      F.Case = FinishReason::Kind::Stop;
    } else if (Reason == "length") {
      F.Case = FinishReason::Kind::MaxTokens;
    } else if (Reason == "tool_calls" || Reason == "function_call") {
      F.Case = FinishReason::Kind::ToolCalls;
    } else if (Reason == "content_filter") {
      F.Case = FinishReason::Kind::ContentFilter;
    } else {
      F.Case = FinishReason::Kind::Other;
      F.Other = safeText(Reason, Key);
    }
    return F;
  }

  // Appends Piece to Buf, opening a part the first time.
  bool append(std::string &Buf, bool &Has, std::string_view Piece) {
    if (!Has && !Limits.addPart()) {
      return false;
    }
    Has = true;
    if (!Limits.addBytes(Piece.size())) {
      return false;
    }
    Buf += Piece;
    return true;
  }

  cxx20::expected<void, GenerationError> delta(simdjson::dom::object Object,
                                               std::vector<Chunk> &Out) {
    const simdjson::dom::element D = Object;
    if (auto Piece = getString(D, "content"); Piece && !Piece->empty()) {
      if (!append(Text, HasText, *Piece)) {
        return GenerationUnex(replyTooLarge());
      }
      Out.push_back(Chunk{TextContent{std::string(*Piece)}, {}, {}, {}});
    }
    auto Thought = getString(D, "reasoning_content");
    if (!Thought) {
      Thought = getString(D, "reasoning");
    }
    if (Thought && !Thought->empty()) {
      if (!append(ReasoningBuf, HasReasoning, *Thought)) {
        return GenerationUnex(replyTooLarge());
      }
      Out.push_back(Chunk{ReasoningText{std::string(*Thought)}, {}, {}, {}});
    }
    if (auto Piece = getString(D, "refusal"); Piece && !Piece->empty()) {
      if (!append(RefusalBuf, HasRefusal, *Piece)) {
        return GenerationUnex(replyTooLarge());
      }
    }
    if (auto List = getArray(D, "tool_calls")) {
      for (simdjson::dom::element Call : *List) {
        if (auto Res = toolCall(Call, Out); !Res) {
          return Res;
        }
      }
    }
    if (auto List = getArray(D, "annotations")) {
      for (simdjson::dom::element Note : *List) {
        if (auto Res = annotation(Note); !Res) {
          return Res;
        }
      }
    }
    return {};
  }

  cxx20::expected<void, GenerationError> toolCall(simdjson::dom::element Call,
                                                  std::vector<Chunk> &Out) {
    const auto Wide = getU64(Call, "index");
    if (Wide && *Wide > std::numeric_limits<uint32_t>::max()) {
      return GenerationUnex(
          generationError(GenerationError::Kind::Other,
                          "the provider sent an invalid tool call index"));
    }
    std::optional<simdjson::dom::object> Fn = getObject(Call, "function");
    std::optional<simdjson::dom::element> FnElem;
    if (Fn) {
      FnElem = simdjson::dom::element(*Fn);
    }
    const auto Id = getString(Call, "id");
    size_t Position = Calls.size();
    if (Wide) {
      if (auto It = Positions.find(static_cast<uint32_t>(*Wide));
          It != Positions.end()) {
        Position = It->second;
      }
    } else if (!Calls.empty() &&
               (!Id || Id->empty() || safeText(*Id, Key) == Calls.back().Id)) {
      Position = Calls.size() - 1;
    }
    ToolCallDelta Delta;
    Delta.Index = static_cast<uint32_t>(Position);
    if (Position == Calls.size()) {
      if (!Limits.addToolCall()) {
        return GenerationUnex(replyTooLarge());
      }
      std::string_view Name;
      if (FnElem) {
        Name = getString(*FnElem, "name").value_or("");
      }
      PendingToolCall Pending =
          openToolCall(Id, Name, static_cast<uint32_t>(Position), Key);
      Delta.Id = Pending.Id;
      Delta.Name = Pending.Name;
      if (Wide) {
        Positions.emplace(static_cast<uint32_t>(*Wide), Position);
      }
      Calls.push_back(std::move(Pending));
    }
    if (FnElem) {
      if (auto Args = getString(*FnElem, "arguments")) {
        if (!Limits.addBytes(Args->size())) {
          return GenerationUnex(replyTooLarge());
        }
        Calls[Position].Arguments += *Args;
        Delta.ArgumentsDelta = std::string(*Args);
      }
    }
    Out.push_back(Chunk{std::move(Delta), {}, {}, {}});
    return {};
  }

  cxx20::expected<void, GenerationError>
  annotation(simdjson::dom::element Note) {
    if (getString(Note, "type") != std::string_view("url_citation")) {
      return {};
    }
    auto Body = getObject(Note, "url_citation");
    if (!Body) {
      return {};
    }
    RawCitation Cite = readUrlCitation(*Body, Key);
    if (!Limits.addCitation(Cite.Url.value_or("").size() +
                            Cite.Title.value_or("").size())) {
      return GenerationUnex(replyTooLarge());
    }
    Citations.push_back(std::move(Cite));
    return {};
  }

  std::optional<std::string> Key;
  std::set<std::string> Freeform;
  std::vector<Adaptation> Adaptations;
  bool Done = false;
  bool HasModel = false;
  std::string Model;
  std::string Text, ReasoningBuf, RefusalBuf;
  bool HasText = false, HasReasoning = false, HasRefusal = false;
  std::vector<RawCitation> Citations;
  std::map<uint32_t, size_t> Positions;
  std::vector<PendingToolCall> Calls;
  std::optional<FinishReason> Finish;
  Usage Tokens;
  ReplyLimits Limits;
};

constexpr std::array<std::string_view, 15> OptionFields{"max_completion_tokens",
                                                        "max_tokens",
                                                        "temperature",
                                                        "top_p",
                                                        "frequency_penalty",
                                                        "presence_penalty",
                                                        "logit_bias",
                                                        "seed",
                                                        "stop",
                                                        "response_format",
                                                        "tools",
                                                        "tool_choice",
                                                        "parallel_tool_calls",
                                                        "reasoning_effort",
                                                        "prompt_cache_key"};

class OpenAICodec final : public ProviderCodec {
public:
  explicit OpenAICodec(std::shared_ptr<const ModelHandle> Model)
      : Model(std::move(Model)) {}

  cxx20::expected<PreparedRequest, RequestError>
  prepare(const ChatRequest &Request) const override {
    PreparedRequest P;
    auto MaxTokens = checkRequest(Request, *Model, P.Adaptations);
    if (!MaxTokens) {
      return RequestUnex(MaxTokens.error());
    }
    RequestBuilder Builder(*Model, Request, P.Adaptations, P.FreeformTools);
    auto Body = Builder.build(*MaxTokens);
    if (!Body) {
      return RequestUnex(std::move(Body.error()));
    }
    P.Http.Body = std::move(*Body);
    fillOpenAIHttp(P, Model->Endpoint, *Model, Request);
    if (auto Res = checkPrepared(Request, P); !Res) {
      return RequestUnex(Res.error());
    }
    return P;
  }

  std::unique_ptr<StreamDecoder>
  decoder(const PreparedRequest &Prepared) const override {
    return std::make_unique<OpenAIDecoder>(Model->Key, Prepared);
  }

  RequestError classify(const ResponseHead &Head,
                        std::string_view Body) const override {
    return classifyOpenAI(Head, Body, Model->Key, OptionFields);
  }

private:
  std::shared_ptr<const ModelHandle> Model;
};

} // namespace

std::unique_ptr<ProviderCodec>
makeOpenAICodec(std::shared_ptr<const ModelHandle> Model) {
  return std::make_unique<OpenAICodec>(std::move(Model));
}

} // namespace Agent
} // namespace WasmEdge
