// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "wit/types.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace WasmEdge {
namespace Runtime {
namespace Component {

using namespace Agent;

namespace {

template <typename T> ComponentValType ty(const TypeMinter &Mint) noexcept {
  return Wit<T>::type(Mint);
}
template <typename T> T get(const ComponentValVariant &Val) {
  return Wit<T>::from(Val);
}
template <typename T> ComponentValVariant put(T &Val) noexcept {
  return Wit<T>::into(std::move(Val));
}
template <typename T> ComponentValVariant put(T &&Val) noexcept {
  return Wit<T>::into(std::move(Val));
}

const ComponentValVariant &payload(const VariantVal &Val) {
  return *Val.Payload;
}

/// A case of a variant whose payload is a string, or none.
struct TextCase {
  const char *Label;
  bool HasText;
};

template <size_t N>
ComponentValType textVariantType(const TypeMinter &Mint,
                                 const TextCase (&Cases)[N]) noexcept {
  WitVariant::Cases Out;
  for (const auto &Case : Cases) {
    Out.emplace_back(Case.Label, Case.HasText ? std::optional<ComponentValType>(
                                                    ty<std::string>(Mint))
                                              : std::nullopt);
  }
  return WitVariant::type(Mint, std::move(Out));
}

template <typename T>
T textVariantFrom(const ComponentValVariant &Val, std::string T::*Text) {
  const auto &V = WitVariant::value(Val);
  T Out;
  Out.Case = static_cast<typename T::Kind>(V.Case);
  if (V.Payload) {
    Out.*Text = get<std::string>(*V.Payload);
  }
  return Out;
}

template <typename T, size_t N>
ComponentValVariant textVariantInto(T &Val, const TextCase (&Cases)[N],
                                    std::string T::*Text) noexcept {
  const auto Case = static_cast<uint32_t>(Val.Case);
  if (Cases[Case].HasText) {
    return WitVariant::into(Case, put(Val.*Text));
  }
  return WitVariant::into(Case);
}

ComponentValType flagsType(const TypeMinter &Mint,
                           std::vector<std::string> Labels) noexcept {
  AST::Component::FlagsTy Ty;
  Ty.Labels = std::move(Labels);
  AST::Component::DefValType DefValTy;
  DefValTy.setFlags(std::move(Ty));
  return Mint.defValType(std::move(DefValTy));
}

ComponentValType enumType(const TypeMinter &Mint,
                          std::vector<std::string> Labels) noexcept {
  AST::Component::EnumTy Ty;
  Ty.Labels = std::move(Labels);
  AST::Component::DefValType DefValTy;
  DefValTy.setEnum(std::move(Ty));
  return Mint.defValType(std::move(DefValTy));
}

constexpr TextCase FinishReasonCases[] = {
    {"stop", false},           {"stop-sequence", false}, {"max-tokens", false},
    {"context-length", false}, {"tool-calls", false},    {"refusal", false},
    {"content-filter", false}, {"pause-turn", false},    {"other", true}};
constexpr TextCase FinishCases[] = {
    {"done", false},           {"input-required", false},
    {"max-steps", false},      {"max-total-tokens", false},
    {"max-duration", false},   {"refusal", false},
    {"content-filter", false}, {"other", true}};
constexpr TextCase StartErrorCases[] = {{"busy", false},
                                        {"duplicate", false},
                                        {"invalid-input", true},
                                        {"unavailable", true},
                                        {"other", true}};
constexpr TextCase DispatchErrorCases[] = {
    {"unknown-tool", true}, {"invalid-arguments", true}, {"upstream", true},
    {"denied", true},       {"cancelled", false},        {"timed-out", false},
    {"other", true}};
constexpr TextCase OutcomeErrorCases[] = {{"upstream", true},
                                          {"cancelled", false},
                                          {"timed-out", false},
                                          {"other", true}};
constexpr TextCase ListErrorCases[] = {
    {"unavailable", true}, {"denied", true}, {"other", true}};

std::vector<AST::Component::LabelValType>
toolDefFields(const TypeMinter &Mint) noexcept {
  return {{"name", ty<std::string>(Mint)},
          {"title", ty<std::optional<std::string>>(Mint)},
          {"description", ty<std::string>(Mint)},
          {"input", AgentNamedTypes::toolInput(Mint)},
          {"output-schema", ty<std::optional<std::string>>(Mint)}};
}

ToolDef toolDefFrom(Span<const ComponentValVariant> F) {
  ToolDef Out;
  Out.Name = get<std::string>(F[0]);
  Out.Title = get<std::optional<std::string>>(F[1]);
  Out.Description = get<std::string>(F[2]);
  const auto &Input = WitVariant::value(F[3]);
  Out.Input = static_cast<ToolDef::InputKind>(Input.Case);
  if (Out.Input == ToolDef::InputKind::JsonSchema) {
    Out.Schema = get<std::string>(payload(Input));
  } else if (Out.Input == ToolDef::InputKind::Grammar) {
    Out.Rules = get<Grammar>(payload(Input));
  }
  Out.OutputSchema = get<std::optional<std::string>>(F[4]);
  return Out;
}

std::vector<ComponentValVariant> toolDefInto(ToolDef &Val) noexcept {
  ComponentValVariant Input;
  switch (Val.Input) {
  case ToolDef::InputKind::JsonSchema:
    Input = WitVariant::into(0, put(Val.Schema));
    break;
  case ToolDef::InputKind::Grammar:
    Input = WitVariant::into(1, put(Val.Rules));
    break;
  case ToolDef::InputKind::Text:
    Input = WitVariant::into(2);
    break;
  }
  return {put(Val.Name), put(Val.Title), put(Val.Description), std::move(Input),
          put(Val.OutputSchema)};
}

} // namespace

ComponentValType
AgentNamedTypes::attachmentSource(const TypeMinter &Mint) noexcept {
  return WitVariant::type(Mint, {{"bytes", ty<std::vector<uint8_t>>(Mint)},
                                 {"url", ty<std::string>(Mint)},
                                 {"stored", ty<std::string>(Mint)}});
}
ComponentValType AgentNamedTypes::toolInput(const TypeMinter &Mint) noexcept {
  return WitVariant::type(Mint, {{"json-schema", ty<std::string>(Mint)},
                                 {"grammar", ty<Grammar>(Mint)},
                                 {"text", std::nullopt}});
}
ComponentValType
AgentNamedTypes::adaptationKind(const TypeMinter &Mint) noexcept {
  return WitVariant::type(Mint, {{"part-substituted", ty<PartKind>(Mint)},
                                 {"part-dropped", ty<PartKind>(Mint)},
                                 {"option-ignored", ty<RequestOption>(Mint)},
                                 {"option-clamped", ty<RequestOption>(Mint)}});
}
ComponentValType AgentNamedTypes::chunkDelta(const TypeMinter &Mint) noexcept {
  return WitVariant::type(Mint, {{"text", ty<std::string>(Mint)},
                                 {"reasoning-text", ty<std::string>(Mint)},
                                 {"tool-call", ty<ToolCallDelta>(Mint)},
                                 {"part", ty<AssistantPart>(Mint)}});
}
ComponentValType AgentNamedTypes::stepContent(const TypeMinter &Mint) noexcept {
  return WitVariant::type(Mint, {{"assistant", ty<AssistantMessage>(Mint)},
                                 {"tool", ty<std::vector<ToolResult>>(Mint)},
                                 {"user", ty<UserMessage>(Mint)},
                                 {"error", ty<std::string>(Mint)},
                                 {"other", ty<std::string>(Mint)}});
}
ComponentValType
AgentNamedTypes::supportedOperations(const TypeMinter &Mint) noexcept {
  return flagsType(Mint, {"chat", "embeddings"});
}
ComponentValType
AgentNamedTypes::responseFormats(const TypeMinter &Mint) noexcept {
  return flagsType(Mint, {"text", "json-object", "json-schema"});
}
ComponentValType
AgentNamedTypes::unrepresentablePolicy(const TypeMinter &Mint) noexcept {
  return enumType(Mint, {"adapt", "refuse"});
}
ComponentValType AgentNamedTypes::logitBias(const TypeMinter &Mint) noexcept {
  return WitRecord::type(
      Mint, {{"token", ty<uint32_t>(Mint)}, {"bias", ty<float>(Mint)}});
}
ComponentValType
AgentNamedTypes::sessionTooLarge(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint, {{"scope", ty<LimitScope>(Mint)},
                                {"limit", ty<uint64_t>(Mint)},
                                {"entry", ty<std::optional<uint32_t>>(Mint)}});
}

// inference-types

ComponentValType Wit<Attachment>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(
      Mint, {{"media-type", ty<std::string>(Mint)},
             {"source", AgentNamedTypes::attachmentSource(Mint)},
             {"display-name", ty<std::optional<std::string>>(Mint)}});
}
Attachment Wit<Attachment>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  Attachment Out;
  Out.MediaType = get<std::string>(F[0]);
  const auto &Source = WitVariant::value(F[1]);
  Out.Kind = static_cast<Attachment::SourceKind>(Source.Case);
  if (Out.Kind == Attachment::SourceKind::Bytes) {
    Out.Bytes = get<std::vector<uint8_t>>(payload(Source));
  } else {
    Out.Ref = get<std::string>(payload(Source));
  }
  Out.DisplayName = get<std::optional<std::string>>(F[2]);
  return Out;
}
ComponentValVariant Wit<Attachment>::into(Attachment &&Val) noexcept {
  const auto Case = static_cast<uint32_t>(Val.Kind);
  auto Source = Val.Kind == Attachment::SourceKind::Bytes
                    ? WitVariant::into(Case, put(Val.Bytes))
                    : WitVariant::into(Case, put(Val.Ref));
  return WitRecord::into(
      {put(Val.MediaType), std::move(Source), put(Val.DisplayName)});
}

ComponentValType Wit<ToolArguments>::type(const TypeMinter &Mint) noexcept {
  return WitVariant::type(
      Mint, {{"json", ty<std::string>(Mint)}, {"text", ty<std::string>(Mint)}});
}
ToolArguments Wit<ToolArguments>::from(const ComponentValVariant &Val) {
  const auto &V = WitVariant::value(Val);
  return {V.Case == 1, get<std::string>(payload(V))};
}
ComponentValVariant Wit<ToolArguments>::into(ToolArguments &&Val) noexcept {
  return WitVariant::into(Val.IsText ? 1 : 0, put(Val.Value));
}

ComponentValType Wit<ToolCall>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint, {{"id", ty<std::string>(Mint)},
                                {"name", ty<std::string>(Mint)},
                                {"arguments", ty<ToolArguments>(Mint)}});
}
ToolCall Wit<ToolCall>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<std::string>(F[0]), get<std::string>(F[1]),
          get<ToolArguments>(F[2])};
}
ComponentValVariant Wit<ToolCall>::into(ToolCall &&Val) noexcept {
  return WitRecord::into({put(Val.Id), put(Val.Name), put(Val.Arguments)});
}

ComponentValType Wit<ToolOutput>::type(const TypeMinter &Mint) noexcept {
  return WitVariant::type(Mint, {{"text", ty<std::string>(Mint)},
                                 {"attachment", ty<Attachment>(Mint)}});
}
ToolOutput Wit<ToolOutput>::from(const ComponentValVariant &Val) {
  const auto &V = WitVariant::value(Val);
  if (V.Case == 0) {
    return TextContent{get<std::string>(payload(V))};
  }
  return get<Attachment>(payload(V));
}
ComponentValVariant Wit<ToolOutput>::into(ToolOutput &&Val) noexcept {
  if (auto *Text = std::get_if<TextContent>(&Val)) {
    return WitVariant::into(0, put(Text->Text));
  }
  return WitVariant::into(1, put(std::get<Attachment>(Val)));
}

ComponentValType Wit<ToolResult>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint, {{"call-id", ty<std::string>(Mint)},
                                {"output", ty<std::vector<ToolOutput>>(Mint)},
                                {"is-error", ty<bool>(Mint)}});
}
ToolResult Wit<ToolResult>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<std::string>(F[0]), get<std::vector<ToolOutput>>(F[1]),
          get<bool>(F[2])};
}
ComponentValVariant Wit<ToolResult>::into(ToolResult &&Val) noexcept {
  return WitRecord::into({put(Val.CallId), put(Val.Output), put(Val.IsError)});
}

ComponentValType Wit<OpaqueBlock>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(
      Mint, {{"kind", ty<std::string>(Mint)}, {"json", ty<std::string>(Mint)}});
}
OpaqueBlock Wit<OpaqueBlock>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<std::string>(F[0]), get<std::string>(F[1])};
}
ComponentValVariant Wit<OpaqueBlock>::into(OpaqueBlock &&Val) noexcept {
  return WitRecord::into({put(Val.Kind), put(Val.Json)});
}

ComponentValType Wit<Reasoning>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint,
                         {{"summary", ty<std::vector<std::string>>(Mint)}});
}
Reasoning Wit<Reasoning>::from(const ComponentValVariant &Val) {
  return {get<std::vector<std::string>>(WitRecord::fields(Val)[0])};
}
ComponentValVariant Wit<Reasoning>::into(Reasoning &&Val) noexcept {
  return WitRecord::into({put(Val.Summary)});
}

ComponentValType Wit<AssistantContent>::type(const TypeMinter &Mint) noexcept {
  return WitVariant::type(Mint, {{"text", ty<std::string>(Mint)},
                                 {"reasoning", ty<Reasoning>(Mint)},
                                 {"tool-use", ty<ToolCall>(Mint)},
                                 {"attachment", ty<Attachment>(Mint)},
                                 {"refusal", ty<std::string>(Mint)},
                                 {"other", ty<OpaqueBlock>(Mint)}});
}
AssistantContent Wit<AssistantContent>::from(const ComponentValVariant &Val) {
  const auto &V = WitVariant::value(Val);
  const auto &P = payload(V);
  switch (V.Case) {
  case 0:
    return TextContent{get<std::string>(P)};
  case 1:
    return get<Reasoning>(P);
  case 2:
    return get<ToolCall>(P);
  case 3:
    return get<Attachment>(P);
  case 4:
    return Refusal{get<std::string>(P)};
  default:
    return get<OpaqueBlock>(P);
  }
}
ComponentValVariant
Wit<AssistantContent>::into(AssistantContent &&Val) noexcept {
  const auto Case = static_cast<uint32_t>(Val.index());
  return std::visit(
      [Case](auto &Content) {
        using T = std::decay_t<decltype(Content)>;
        if constexpr (std::is_same_v<T, TextContent> ||
                      std::is_same_v<T, Refusal>) {
          return WitVariant::into(Case, put(Content.Text));
        } else {
          return WitVariant::into(Case, put(Content));
        }
      },
      Val);
}

ComponentValType Wit<Citation>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(
      Mint, {{"url", ty<std::optional<std::string>>(Mint)},
             {"title", ty<std::optional<std::string>>(Mint)},
             {"cited-text", ty<std::optional<std::string>>(Mint)},
             {"span", ty<std::optional<std::pair<uint32_t, uint32_t>>>(Mint)}});
}
Citation Wit<Citation>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<std::optional<std::string>>(F[0]),
          get<std::optional<std::string>>(F[1]),
          get<std::optional<std::string>>(F[2]),
          get<std::optional<std::pair<uint32_t, uint32_t>>>(F[3])};
}
ComponentValVariant Wit<Citation>::into(Citation &&Val) noexcept {
  return WitRecord::into(
      {put(Val.Url), put(Val.Title), put(Val.CitedText), put(Val.Span)});
}

ComponentValType Wit<AssistantPart>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint,
                         {{"content", ty<AssistantContent>(Mint)},
                          {"opaque", ty<std::optional<std::string>>(Mint)},
                          {"citations", ty<std::vector<Citation>>(Mint)}});
}
AssistantPart Wit<AssistantPart>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<AssistantContent>(F[0]), get<std::optional<std::string>>(F[1]),
          get<std::vector<Citation>>(F[2])};
}
ComponentValVariant Wit<AssistantPart>::into(AssistantPart &&Val) noexcept {
  return WitRecord::into(
      {put(Val.Content), put(Val.Opaque), put(Val.Citations)});
}

ComponentValType Wit<AssistantMessage>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint,
                         {{"content", ty<std::vector<AssistantPart>>(Mint)}});
}
AssistantMessage Wit<AssistantMessage>::from(const ComponentValVariant &Val) {
  return {get<std::vector<AssistantPart>>(WitRecord::fields(Val)[0])};
}
ComponentValVariant
Wit<AssistantMessage>::into(AssistantMessage &&Val) noexcept {
  return WitRecord::into({put(Val.Content)});
}

ComponentValType Wit<UserMessage>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint,
                         {{"content", ty<std::vector<UserPart>>(Mint)},
                          {"name", ty<std::optional<std::string>>(Mint)}});
}
UserMessage Wit<UserMessage>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<std::vector<UserPart>>(F[0]),
          get<std::optional<std::string>>(F[1])};
}
ComponentValVariant Wit<UserMessage>::into(UserMessage &&Val) noexcept {
  return WitRecord::into({put(Val.Content), put(Val.Name)});
}

ComponentValType Wit<Message>::type(const TypeMinter &Mint) noexcept {
  return WitVariant::type(Mint, {{"system", ty<std::string>(Mint)},
                                 {"user", ty<UserMessage>(Mint)},
                                 {"assistant", ty<AssistantMessage>(Mint)},
                                 {"tool", ty<std::vector<ToolResult>>(Mint)}});
}
Message Wit<Message>::from(const ComponentValVariant &Val) {
  const auto &V = WitVariant::value(Val);
  const auto &P = payload(V);
  switch (V.Case) {
  case 0:
    return SystemMessage{get<std::string>(P)};
  case 1:
    return get<UserMessage>(P);
  case 2:
    return get<AssistantMessage>(P);
  default:
    return ToolMessage{get<std::vector<ToolResult>>(P)};
  }
}
ComponentValVariant Wit<Message>::into(Message &&Val) noexcept {
  const auto Case = static_cast<uint32_t>(Val.index());
  return std::visit(
      [Case](auto &M) {
        using T = std::decay_t<decltype(M)>;
        if constexpr (std::is_same_v<T, SystemMessage>) {
          return WitVariant::into(Case, put(M.Text));
        } else if constexpr (std::is_same_v<T, ToolMessage>) {
          return WitVariant::into(Case, put(M.Results));
        } else {
          return WitVariant::into(Case, put(M));
        }
      },
      Val);
}

ComponentValType Wit<ModelDescription>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(
      Mint,
      {{"model", ty<std::optional<std::string>>(Mint)},
       {"supported-operations", AgentNamedTypes::supportedOperations(Mint)},
       {"context-length", ty<std::optional<uint32_t>>(Mint)},
       {"max-output-tokens", ty<std::optional<uint32_t>>(Mint)},
       {"tools", ty<std::optional<bool>>(Mint)},
       {"reasoning", ty<std::optional<bool>>(Mint)},
       {"accepts", ty<std::optional<std::vector<std::string>>>(Mint)},
       {"response-formats",
        [&Mint]() {
          AST::Component::DefValType DefValTy;
          DefValTy.setOption(
              AST::Component::OptionTy{AgentNamedTypes::responseFormats(Mint)});
          return Mint.defValType(std::move(DefValTy));
        }()},
       {"supported-options",
        ty<std::optional<std::vector<RequestOption>>>(Mint)}});
}
ModelDescription Wit<ModelDescription>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  ModelDescription Out;
  Out.Model = get<std::optional<std::string>>(F[0]);
  const auto &Ops = getComponentVal<FlagsVal>(F[1]).Bits;
  Out.Chat = Ops.size() > 0 && Ops[0];
  Out.Embeddings = Ops.size() > 1 && Ops[1];
  Out.ContextLength = get<std::optional<uint32_t>>(F[2]);
  Out.MaxOutputTokens = get<std::optional<uint32_t>>(F[3]);
  Out.Tools = get<std::optional<bool>>(F[4]);
  Out.Reasoning = get<std::optional<bool>>(F[5]);
  Out.Accepts = get<std::optional<std::vector<std::string>>>(F[6]);
  if (const auto &Formats = getComponentVal<OptionVal>(F[7]).Value) {
    const auto &Bits = getComponentVal<FlagsVal>(*Formats).Bits;
    uint8_t Packed = 0;
    for (size_t I = 0; I < Bits.size() && I < 3; ++I) {
      if (Bits[I]) {
        Packed = static_cast<uint8_t>(Packed | (1U << I));
      }
    }
    Out.ResponseFormats = Packed;
  }
  Out.SupportedOptions = get<std::optional<std::vector<RequestOption>>>(F[8]);
  return Out;
}
ComponentValVariant
Wit<ModelDescription>::into(ModelDescription &&Val) noexcept {
  OptionVal Formats;
  if (Val.ResponseFormats) {
    FlagsVal Flags;
    for (uint32_t I = 0; I < 3; ++I) {
      Flags.Bits.push_back(((*Val.ResponseFormats >> I) & 1U) != 0);
    }
    Formats.Value = makeComponentVal(std::move(Flags));
  }
  return WitRecord::into(
      {put(Val.Model), makeComponentVal(FlagsVal{{Val.Chat, Val.Embeddings}}),
       put(Val.ContextLength), put(Val.MaxOutputTokens), put(Val.Tools),
       put(Val.Reasoning), put(Val.Accepts),
       makeComponentVal(std::move(Formats)), put(Val.SupportedOptions)});
}

ComponentValType Wit<RequestMeta>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(
      Mint,
      {{"trace-parent", ty<std::optional<std::string>>(Mint)},
       {"deadline-ms", ty<std::optional<uint32_t>>(Mint)},
       {"cache-key", ty<std::optional<std::string>>(Mint)},
       {"cache-points", ty<std::vector<PartRef>>(Mint)},
       {"labels", ty<std::vector<std::pair<std::string, std::string>>>(Mint)}});
}
RequestMeta Wit<RequestMeta>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {
      get<std::optional<std::string>>(F[0]), get<std::optional<uint32_t>>(F[1]),
      get<std::optional<std::string>>(F[2]), get<std::vector<PartRef>>(F[3]),
      get<std::vector<std::pair<std::string, std::string>>>(F[4])};
}
ComponentValVariant Wit<RequestMeta>::into(RequestMeta &&Val) noexcept {
  return WitRecord::into({put(Val.TraceParent), put(Val.DeadlineMs),
                          put(Val.CacheKey), put(Val.CachePoints),
                          put(Val.Labels)});
}

ComponentValType Wit<ThinkingMode>::type(const TypeMinter &Mint) noexcept {
  return WitVariant::type(Mint, {{"off", std::nullopt},
                                 {"adaptive", std::nullopt},
                                 {"budget", ty<uint32_t>(Mint)}});
}
ThinkingMode Wit<ThinkingMode>::from(const ComponentValVariant &Val) {
  const auto &V = WitVariant::value(Val);
  ThinkingMode Out;
  Out.Case = static_cast<ThinkingMode::Kind>(V.Case);
  if (Out.Case == ThinkingMode::Kind::Budget) {
    Out.Budget = get<uint32_t>(payload(V));
  }
  return Out;
}
ComponentValVariant Wit<ThinkingMode>::into(ThinkingMode &&Val) noexcept {
  const auto Case = static_cast<uint32_t>(Val.Case);
  if (Val.Case == ThinkingMode::Kind::Budget) {
    return WitVariant::into(Case, put(Val.Budget));
  }
  return WitVariant::into(Case);
}

ComponentValType Wit<ResponseFormat2>::type(const TypeMinter &Mint) noexcept {
  return WitVariant::type(Mint, {{"text", std::nullopt},
                                 {"json-object", std::nullopt},
                                 {"json-schema", ty<std::string>(Mint)}});
}
ResponseFormat2 Wit<ResponseFormat2>::from(const ComponentValVariant &Val) {
  const auto &V = WitVariant::value(Val);
  ResponseFormat2 Out;
  Out.Case = static_cast<ResponseFormat2::Kind>(V.Case);
  if (Out.Case == ResponseFormat2::Kind::JsonSchema) {
    Out.Schema = get<std::string>(payload(V));
  }
  return Out;
}
ComponentValVariant Wit<ResponseFormat2>::into(ResponseFormat2 &&Val) noexcept {
  const auto Case = static_cast<uint32_t>(Val.Case);
  if (Val.Case == ResponseFormat2::Kind::JsonSchema) {
    return WitVariant::into(Case, put(Val.Schema));
  }
  return WitVariant::into(Case);
}

ComponentValType Wit<FinishReason>::type(const TypeMinter &Mint) noexcept {
  return textVariantType(Mint, FinishReasonCases);
}
FinishReason Wit<FinishReason>::from(const ComponentValVariant &Val) {
  return textVariantFrom(Val, &FinishReason::Other);
}
ComponentValVariant Wit<FinishReason>::into(FinishReason &&Val) noexcept {
  return textVariantInto(Val, FinishReasonCases, &FinishReason::Other);
}

ComponentValType Wit<Usage>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(
      Mint, {{"prompt-tokens", ty<std::optional<uint32_t>>(Mint)},
             {"cached-prompt-tokens", ty<std::optional<uint32_t>>(Mint)},
             {"cache-write-tokens", ty<std::optional<uint32_t>>(Mint)},
             {"completion-tokens", ty<std::optional<uint32_t>>(Mint)},
             {"reasoning-tokens", ty<std::optional<uint32_t>>(Mint)}});
}
Usage Wit<Usage>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {
      get<std::optional<uint32_t>>(F[0]), get<std::optional<uint32_t>>(F[1]),
      get<std::optional<uint32_t>>(F[2]), get<std::optional<uint32_t>>(F[3]),
      get<std::optional<uint32_t>>(F[4])};
}
ComponentValVariant Wit<Usage>::into(Usage &&Val) noexcept {
  return WitRecord::into({put(Val.PromptTokens), put(Val.CachedPromptTokens),
                          put(Val.CacheWriteTokens), put(Val.CompletionTokens),
                          put(Val.ReasoningTokens)});
}

ComponentValType Wit<Completion>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint,
                         {{"finish-reason", ty<FinishReason>(Mint)},
                          {"usage", ty<Usage>(Mint)},
                          {"message", ty<AssistantMessage>(Mint)},
                          {"adaptations", ty<std::vector<Adaptation>>(Mint)},
                          {"model", ty<std::string>(Mint)}});
}
Completion Wit<Completion>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<FinishReason>(F[0]), get<Usage>(F[1]),
          get<AssistantMessage>(F[2]), get<std::vector<Adaptation>>(F[3]),
          get<std::string>(F[4])};
}
ComponentValVariant Wit<Completion>::into(Completion &&Val) noexcept {
  return WitRecord::into({put(Val.Finish), put(Val.Tokens), put(Val.Message),
                          put(Val.Adaptations), put(Val.Model)});
}

ComponentValType Wit<ToolCallDelta>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint, {{"index", ty<uint32_t>(Mint)},
                                {"id", ty<std::optional<std::string>>(Mint)},
                                {"name", ty<std::optional<std::string>>(Mint)},
                                {"arguments-delta", ty<std::string>(Mint)}});
}
ToolCallDelta Wit<ToolCallDelta>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<uint32_t>(F[0]), get<std::optional<std::string>>(F[1]),
          get<std::optional<std::string>>(F[2]), get<std::string>(F[3])};
}
ComponentValVariant Wit<ToolCallDelta>::into(ToolCallDelta &&Val) noexcept {
  return WitRecord::into(
      {put(Val.Index), put(Val.Id), put(Val.Name), put(Val.ArgumentsDelta)});
}

ComponentValType Wit<Chunk>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(
      Mint, {{"delta", AgentNamedTypes::chunkDelta(Mint)},
             {"adaptations", ty<std::vector<Adaptation>>(Mint)},
             {"finish-reason", ty<std::optional<FinishReason>>(Mint)},
             {"usage", ty<std::optional<Usage>>(Mint)}});
}
Chunk Wit<Chunk>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  Chunk Out;
  const auto &Delta = WitVariant::value(F[0]);
  const auto &P = payload(Delta);
  switch (Delta.Case) {
  case 0:
    Out.Delta = TextContent{get<std::string>(P)};
    break;
  case 1:
    Out.Delta = ReasoningText{get<std::string>(P)};
    break;
  case 2:
    Out.Delta = get<ToolCallDelta>(P);
    break;
  default:
    Out.Delta = get<AssistantPart>(P);
    break;
  }
  Out.Adaptations = get<std::vector<Adaptation>>(F[1]);
  Out.Finish = get<std::optional<FinishReason>>(F[2]);
  Out.Tokens = get<std::optional<Usage>>(F[3]);
  return Out;
}
ComponentValVariant Wit<Chunk>::into(Chunk &&Val) noexcept {
  const auto Case = static_cast<uint32_t>(Val.Delta.index());
  auto Delta = std::visit(
      [Case](auto &D) {
        using T = std::decay_t<decltype(D)>;
        if constexpr (std::is_same_v<T, TextContent> ||
                      std::is_same_v<T, ReasoningText>) {
          return WitVariant::into(Case, put(D.Text));
        } else {
          return WitVariant::into(Case, put(D));
        }
      },
      Val.Delta);
  return WitRecord::into({std::move(Delta), put(Val.Adaptations),
                          put(Val.Finish), put(Val.Tokens)});
}

ComponentValType Wit<PartRef>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint,
                         {{"message-index", ty<uint32_t>(Mint)},
                          {"part-index", ty<uint32_t>(Mint)},
                          {"output-index", ty<std::optional<uint32_t>>(Mint)}});
}
PartRef Wit<PartRef>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<uint32_t>(F[0]), get<uint32_t>(F[1]),
          get<std::optional<uint32_t>>(F[2])};
}
ComponentValVariant Wit<PartRef>::into(PartRef &&Val) noexcept {
  return WitRecord::into(
      {put(Val.MessageIndex), put(Val.PartIndex), put(Val.OutputIndex)});
}

ComponentValType Wit<Adaptation>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint, {{"location", ty<std::optional<PartRef>>(Mint)},
                                {"kind", AgentNamedTypes::adaptationKind(Mint)},
                                {"detail", ty<std::string>(Mint)}});
}
Adaptation Wit<Adaptation>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  Adaptation Out;
  Out.Location = get<std::optional<PartRef>>(F[0]);
  const auto &Kind = WitVariant::value(F[1]);
  Out.Case = static_cast<Adaptation::Kind>(Kind.Case);
  if (Out.Case == Adaptation::Kind::PartSubstituted ||
      Out.Case == Adaptation::Kind::PartDropped) {
    Out.Part = get<PartKind>(payload(Kind));
  } else {
    Out.Option = get<RequestOption>(payload(Kind));
  }
  Out.Detail = get<std::string>(F[2]);
  Out.Unavoidable = false;
  return Out;
}
ComponentValVariant Wit<Adaptation>::into(Adaptation &&Val) noexcept {
  const auto Case = static_cast<uint32_t>(Val.Case);
  auto Kind = Val.Case == Adaptation::Kind::PartSubstituted ||
                      Val.Case == Adaptation::Kind::PartDropped
                  ? WitVariant::into(Case, put(Val.Part))
                  : WitVariant::into(Case, put(Val.Option));
  return WitRecord::into({put(Val.Location), std::move(Kind), put(Val.Detail)});
}

ComponentValType Wit<ContextOverflow>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint,
                         {{"prompt-tokens", ty<std::optional<uint32_t>>(Mint)},
                          {"context-length", ty<std::optional<uint32_t>>(Mint)},
                          {"detail", ty<std::string>(Mint)}});
}
ContextOverflow Wit<ContextOverflow>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<std::optional<uint32_t>>(F[0]),
          get<std::optional<uint32_t>>(F[1]), get<std::string>(F[2])};
}
ComponentValVariant Wit<ContextOverflow>::into(ContextOverflow &&Val) noexcept {
  return WitRecord::into(
      {put(Val.PromptTokens), put(Val.ContextLength), put(Val.Detail)});
}

ComponentValType Wit<Quota>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint,
                         {{"top-up-url", ty<std::optional<std::string>>(Mint)},
                          {"detail", ty<std::string>(Mint)}});
}
Quota Wit<Quota>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<std::optional<std::string>>(F[0]), get<std::string>(F[1])};
}
ComponentValVariant Wit<Quota>::into(Quota &&Val) noexcept {
  return WitRecord::into({put(Val.TopUpUrl), put(Val.Detail)});
}

ComponentValType Wit<RateLimit>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(
      Mint, {{"retry-after-seconds", ty<std::optional<uint32_t>>(Mint)},
             {"detail", ty<std::string>(Mint)}});
}
RateLimit Wit<RateLimit>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<std::optional<uint32_t>>(F[0]), get<std::string>(F[1])};
}
ComponentValVariant Wit<RateLimit>::into(RateLimit &&Val) noexcept {
  return WitRecord::into({put(Val.RetryAfterSeconds), put(Val.Detail)});
}

ComponentValType Wit<SizeLimit>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(
      Mint, {{"limit", ty<uint64_t>(Mint)}, {"what", ty<std::string>(Mint)}});
}
SizeLimit Wit<SizeLimit>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<uint64_t>(F[0]), get<std::string>(F[1])};
}
ComponentValVariant Wit<SizeLimit>::into(SizeLimit &&Val) noexcept {
  return WitRecord::into({put(Val.Limit), put(Val.What)});
}

ComponentValType Wit<RequestError>::type(const TypeMinter &Mint) noexcept {
  return WitVariant::type(
      Mint, {{"cancelled", std::nullopt},
             {"timed-out", std::nullopt},
             {"context-length-exceeded", ty<ContextOverflow>(Mint)},
             {"invalid-options", ty<std::string>(Mint)},
             {"messages-incomplete", ty<std::string>(Mint)},
             {"unrepresentable", ty<std::vector<Adaptation>>(Mint)},
             {"not-authenticated", ty<std::string>(Mint)},
             {"rate-limited", ty<RateLimit>(Mint)},
             {"quota-exhausted", ty<Quota>(Mint)},
             {"temporarily-unavailable", ty<RateLimit>(Mint)},
             {"too-large", ty<SizeLimit>(Mint)},
             {"other", ty<std::string>(Mint)}});
}
RequestError Wit<RequestError>::from(const ComponentValVariant &Val) {
  using K = RequestError::Kind;
  const auto &V = WitVariant::value(Val);
  RequestError Out;
  Out.Case = static_cast<K>(V.Case);
  switch (Out.Case) {
  case K::Cancelled:
  case K::TimedOut:
    break;
  case K::ContextLengthExceeded:
    Out.Overflow = get<ContextOverflow>(payload(V));
    break;
  case K::Unrepresentable:
    Out.Adaptations = get<std::vector<Adaptation>>(payload(V));
    break;
  case K::RateLimited:
  case K::TemporarilyUnavailable:
    Out.Rate = get<RateLimit>(payload(V));
    break;
  case K::QuotaExhausted:
    Out.Account = get<Quota>(payload(V));
    break;
  case K::TooLarge:
    Out.Size = get<SizeLimit>(payload(V));
    break;
  default:
    Out.Text = get<std::string>(payload(V));
    break;
  }
  return Out;
}
ComponentValVariant Wit<RequestError>::into(RequestError &&Val) noexcept {
  using K = RequestError::Kind;
  const auto Case = static_cast<uint32_t>(Val.Case);
  switch (Val.Case) {
  case K::Cancelled:
  case K::TimedOut:
    return WitVariant::into(Case);
  case K::ContextLengthExceeded:
    return WitVariant::into(Case, put(Val.Overflow));
  case K::Unrepresentable:
    return WitVariant::into(Case, put(Val.Adaptations));
  case K::RateLimited:
  case K::TemporarilyUnavailable:
    return WitVariant::into(Case, put(Val.Rate));
  case K::QuotaExhausted:
    return WitVariant::into(Case, put(Val.Account));
  case K::TooLarge:
    return WitVariant::into(Case, put(Val.Size));
  default:
    return WitVariant::into(Case, put(Val.Text));
  }
}

ComponentValType Wit<GenerationError>::type(const TypeMinter &Mint) noexcept {
  return WitVariant::type(
      Mint, {{"cancelled", std::nullopt},
             {"timed-out", std::nullopt},
             {"rate-limited", ty<RateLimit>(Mint)},
             {"temporarily-unavailable", ty<RateLimit>(Mint)},
             {"context-length-exceeded", ty<ContextOverflow>(Mint)},
             {"other", ty<std::string>(Mint)}});
}
GenerationError Wit<GenerationError>::from(const ComponentValVariant &Val) {
  using K = GenerationError::Kind;
  const auto &V = WitVariant::value(Val);
  GenerationError Out;
  Out.Case = static_cast<K>(V.Case);
  switch (Out.Case) {
  case K::Cancelled:
  case K::TimedOut:
    break;
  case K::RateLimited:
  case K::TemporarilyUnavailable:
    Out.Rate = get<RateLimit>(payload(V));
    break;
  case K::ContextLengthExceeded:
    Out.Overflow = get<ContextOverflow>(payload(V));
    break;
  default:
    Out.Text = get<std::string>(payload(V));
    break;
  }
  return Out;
}
ComponentValVariant Wit<GenerationError>::into(GenerationError &&Val) noexcept {
  using K = GenerationError::Kind;
  const auto Case = static_cast<uint32_t>(Val.Case);
  switch (Val.Case) {
  case K::Cancelled:
  case K::TimedOut:
    return WitVariant::into(Case);
  case K::RateLimited:
  case K::TemporarilyUnavailable:
    return WitVariant::into(Case, put(Val.Rate));
  case K::ContextLengthExceeded:
    return WitVariant::into(Case, put(Val.Overflow));
  default:
    return WitVariant::into(Case, put(Val.Text));
  }
}

ComponentValType Wit<ToolDef>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint, toolDefFields(Mint));
}
ToolDef Wit<ToolDef>::from(const ComponentValVariant &Val) {
  return toolDefFrom(WitRecord::fields(Val));
}
ComponentValVariant Wit<ToolDef>::into(ToolDef &&Val) noexcept {
  return WitRecord::into(toolDefInto(Val));
}

ComponentValType Wit<Grammar>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint, {{"syntax", ty<Grammar::Syntax>(Mint)},
                                {"definition", ty<std::string>(Mint)}});
}
Grammar Wit<Grammar>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<Grammar::Syntax>(F[0]), get<std::string>(F[1])};
}
ComponentValVariant Wit<Grammar>::into(Grammar &&Val) noexcept {
  return WitRecord::into({put(Val.Kind), put(Val.Definition)});
}

ComponentValType Wit<ToolChoice>::type(const TypeMinter &Mint) noexcept {
  return WitVariant::type(Mint, {{"auto", std::nullopt},
                                 {"none", std::nullopt},
                                 {"required", std::nullopt},
                                 {"specific", ty<std::string>(Mint)}});
}
ToolChoice Wit<ToolChoice>::from(const ComponentValVariant &Val) {
  const auto &V = WitVariant::value(Val);
  ToolChoice Out;
  Out.Case = static_cast<ToolChoice::Kind>(V.Case);
  if (Out.Case == ToolChoice::Kind::Specific) {
    Out.Name = get<std::string>(payload(V));
  }
  return Out;
}
ComponentValVariant Wit<ToolChoice>::into(ToolChoice &&Val) noexcept {
  const auto Case = static_cast<uint32_t>(Val.Case);
  if (Val.Case == ToolChoice::Kind::Specific) {
    return WitVariant::into(Case, put(Val.Name));
  }
  return WitVariant::into(Case);
}

ComponentValType AgentOptionsWit::chatType(const TypeMinter &Mint,
                                           ComponentValType Effort) noexcept {
  return WitRecord::type(
      Mint,
      {{"max-tokens", ty<std::optional<uint32_t>>(Mint)},
       {"temperature", ty<std::optional<float>>(Mint)},
       {"top-k", ty<std::optional<uint32_t>>(Mint)},
       {"top-p", ty<std::optional<float>>(Mint)},
       {"min-p", ty<std::optional<float>>(Mint)},
       {"frequency-penalty", ty<std::optional<float>>(Mint)},
       {"presence-penalty", ty<std::optional<float>>(Mint)},
       {"repeat-penalty", ty<std::optional<float>>(Mint)},
       {"penalty-last-n", ty<std::optional<uint32_t>>(Mint)},
       {"logit-bias",
        [&Mint]() {
          AST::Component::DefValType DefValTy;
          DefValTy.setList(AST::Component::ListTy{
              AgentNamedTypes::logitBias(Mint), std::nullopt});
          return Mint.defValType(std::move(DefValTy));
        }()},
       {"seed", ty<std::optional<uint64_t>>(Mint)},
       {"stop", ty<std::vector<std::string>>(Mint)},
       {"response-format", ty<ResponseFormat2>(Mint)},
       {"tools", ty<std::vector<ToolDef>>(Mint)},
       {"tool-choice", ty<std::optional<ToolChoice>>(Mint)},
       {"parallel-tool-calls", ty<std::optional<bool>>(Mint)},
       {"thinking", ty<std::optional<ThinkingMode>>(Mint)},
       {"effort", Effort},
       {"meta", ty<RequestMeta>(Mint)},
       {"on-unrepresentable", AgentNamedTypes::unrepresentablePolicy(Mint)}});
}
ChatOptions AgentOptionsWit::chatFrom(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  ChatOptions Out;
  Out.MaxTokens = get<std::optional<uint32_t>>(F[0]);
  Out.Temperature = get<std::optional<float>>(F[1]);
  Out.TopK = get<std::optional<uint32_t>>(F[2]);
  Out.TopP = get<std::optional<float>>(F[3]);
  Out.MinP = get<std::optional<float>>(F[4]);
  Out.FrequencyPenalty = get<std::optional<float>>(F[5]);
  Out.PresencePenalty = get<std::optional<float>>(F[6]);
  Out.RepeatPenalty = get<std::optional<float>>(F[7]);
  Out.PenaltyLastN = get<std::optional<uint32_t>>(F[8]);
  for (const auto &Bias : getComponentVal<ListVal>(F[9]).Elements) {
    auto B = WitRecord::fields(Bias);
    Out.LogitBias.emplace_back(get<uint32_t>(B[0]), get<float>(B[1]));
  }
  Out.Seed = get<std::optional<uint64_t>>(F[10]);
  Out.Stop = get<std::vector<std::string>>(F[11]);
  Out.Format = get<ResponseFormat2>(F[12]);
  Out.Tools = get<std::vector<ToolDef>>(F[13]);
  Out.Choice = get<std::optional<ToolChoice>>(F[14]);
  Out.ParallelToolCalls = get<std::optional<bool>>(F[15]);
  Out.Thinking = get<std::optional<ThinkingMode>>(F[16]);
  Out.Meta = get<RequestMeta>(F[18]);
  Out.RefuseUnrepresentable = getComponentVal<EnumVal>(F[19]).Case == 1;
  return Out;
}
ComponentValVariant
AgentOptionsWit::chatInto(ChatOptions &&Val,
                          ComponentValVariant &&Effort) noexcept {
  ListVal Biases;
  for (auto &[Token, Bias] : Val.LogitBias) {
    Biases.Elements.push_back(WitRecord::into({put(Token), put(Bias)}));
  }
  return WitRecord::into(
      {put(Val.MaxTokens),
       put(Val.Temperature),
       put(Val.TopK),
       put(Val.TopP),
       put(Val.MinP),
       put(Val.FrequencyPenalty),
       put(Val.PresencePenalty),
       put(Val.RepeatPenalty),
       put(Val.PenaltyLastN),
       makeComponentVal(std::move(Biases)),
       put(Val.Seed),
       put(Val.Stop),
       put(Val.Format),
       put(Val.Tools),
       put(Val.Choice),
       put(Val.ParallelToolCalls),
       put(Val.Thinking),
       std::move(Effort),
       put(Val.Meta),
       makeComponentVal(EnumVal{Val.RefuseUnrepresentable ? 1U : 0U})});
}

// models

ComponentValType Wit<OpenError>::type(const TypeMinter &Mint) noexcept {
  return WitVariant::type(Mint, {{"unknown-alias", ty<std::string>(Mint)},
                                 {"denied", ty<std::string>(Mint)},
                                 {"unavailable", ty<std::string>(Mint)},
                                 {"too-large", ty<uint64_t>(Mint)},
                                 {"other", ty<std::string>(Mint)}});
}
OpenError Wit<OpenError>::from(const ComponentValVariant &Val) {
  const auto &V = WitVariant::value(Val);
  OpenError Out;
  Out.Case = static_cast<OpenError::Kind>(V.Case);
  if (Out.Case == OpenError::Kind::TooLarge) {
    Out.Size = get<uint64_t>(payload(V));
  } else {
    Out.Text = get<std::string>(payload(V));
  }
  return Out;
}
ComponentValVariant Wit<OpenError>::into(OpenError &&Val) noexcept {
  const auto Case = static_cast<uint32_t>(Val.Case);
  if (Val.Case == OpenError::Kind::TooLarge) {
    return WitVariant::into(Case, put(Val.Size));
  }
  return WitVariant::into(Case, put(Val.Text));
}

// session

ComponentValType Wit<JournalEnd>::type(const TypeMinter &Mint) noexcept {
  return WitVariant::type(
      Mint, {{"empty", std::nullopt}, {"at", ty<uint64_t>(Mint)}});
}
JournalEnd Wit<JournalEnd>::from(const ComponentValVariant &Val) {
  const auto &V = WitVariant::value(Val);
  if (V.Case == 0) {
    return JournalEnd{};
  }
  return JournalEnd{get<uint64_t>(payload(V))};
}
ComponentValVariant Wit<JournalEnd>::into(JournalEnd &&Val) noexcept {
  if (!Val.Last) {
    return WitVariant::into(0);
  }
  return WitVariant::into(1, put(*Val.Last));
}

ComponentValType Wit<SessionEntry>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint, {{"seq", ty<uint64_t>(Mint)},
                                {"author", ty<std::string>(Mint)},
                                {"at-ms", ty<uint64_t>(Mint)},
                                {"kind", ty<std::string>(Mint)},
                                {"data", ty<std::vector<uint8_t>>(Mint)}});
}
SessionEntry Wit<SessionEntry>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<uint64_t>(F[0]), get<std::string>(F[1]), get<uint64_t>(F[2]),
          get<std::string>(F[3]), get<std::vector<uint8_t>>(F[4])};
}
ComponentValVariant Wit<SessionEntry>::into(SessionEntry &&Val) noexcept {
  return WitRecord::into({put(Val.Seq), put(Val.Author), put(Val.AtMs),
                          put(Val.Kind), put(Val.Data)});
}

ComponentValType Wit<NewEntry>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint, {{"kind", ty<std::string>(Mint)},
                                {"data", ty<std::vector<uint8_t>>(Mint)}});
}
NewEntry Wit<NewEntry>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<std::string>(F[0]), get<std::vector<uint8_t>>(F[1])};
}
ComponentValVariant Wit<NewEntry>::into(NewEntry &&Val) noexcept {
  return WitRecord::into({put(Val.Kind), put(Val.Data)});
}

ComponentValType Wit<SessionState>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint, {{"value", ty<std::vector<uint8_t>>(Mint)},
                                {"version", ty<std::string>(Mint)},
                                {"through", ty<JournalEnd>(Mint)}});
}
SessionState Wit<SessionState>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<std::vector<uint8_t>>(F[0]), get<std::string>(F[1]),
          get<JournalEnd>(F[2])};
}
ComponentValVariant Wit<SessionState>::into(SessionState &&Val) noexcept {
  return WitRecord::into({put(Val.Value), put(Val.Version), put(Val.Through)});
}

ComponentValType Wit<Snapshot>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint,
                         {{"state", ty<std::optional<SessionState>>(Mint)},
                          {"end", ty<JournalEnd>(Mint)}});
}
Snapshot Wit<Snapshot>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<std::optional<SessionState>>(F[0]), get<JournalEnd>(F[1])};
}
ComponentValVariant Wit<Snapshot>::into(Snapshot &&Val) noexcept {
  return WitRecord::into({put(Val.State), put(Val.End)});
}

ComponentValType Wit<StateCondition>::type(const TypeMinter &Mint) noexcept {
  return WitVariant::type(
      Mint, {{"absent", std::nullopt}, {"version", ty<std::string>(Mint)}});
}
StateCondition Wit<StateCondition>::from(const ComponentValVariant &Val) {
  const auto &V = WitVariant::value(Val);
  if (V.Case == 0) {
    return StateCondition{};
  }
  return StateCondition{get<std::string>(payload(V))};
}
ComponentValVariant Wit<StateCondition>::into(StateCondition &&Val) noexcept {
  if (!Val.Version) {
    return WitVariant::into(0);
  }
  return WitVariant::into(1, put(*Val.Version));
}

ComponentValType Wit<CommitOptions>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(
      Mint, {{"require-state", ty<std::optional<StateCondition>>(Mint)},
             {"require-end", ty<std::optional<JournalEnd>>(Mint)},
             {"commit-id", ty<std::optional<std::string>>(Mint)}});
}
CommitOptions Wit<CommitOptions>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<std::optional<StateCondition>>(F[0]),
          get<std::optional<JournalEnd>>(F[1]),
          get<std::optional<std::string>>(F[2])};
}
ComponentValVariant Wit<CommitOptions>::into(CommitOptions &&Val) noexcept {
  return WitRecord::into(
      {put(Val.RequireState), put(Val.RequireEnd), put(Val.CommitId)});
}

ComponentValType Wit<Committed>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint,
                         {{"end", ty<JournalEnd>(Mint)},
                          {"version", ty<std::optional<std::string>>(Mint)}});
}
Committed Wit<Committed>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<JournalEnd>(F[0]), get<std::optional<std::string>>(F[1])};
}
ComponentValVariant Wit<Committed>::into(Committed &&Val) noexcept {
  return WitRecord::into({put(Val.End), put(Val.Version)});
}

ComponentValType Wit<CommitResult>::type(const TypeMinter &Mint) noexcept {
  return WitVariant::type(Mint, {{"committed", ty<Committed>(Mint)},
                                 {"stale", ty<Snapshot>(Mint)}});
}
CommitResult Wit<CommitResult>::from(const ComponentValVariant &Val) {
  const auto &V = WitVariant::value(Val);
  if (V.Case == 0) {
    return get<Committed>(payload(V));
  }
  return get<Snapshot>(payload(V));
}
ComponentValVariant Wit<CommitResult>::into(CommitResult &&Val) noexcept {
  const auto Case = static_cast<uint32_t>(Val.index());
  return std::visit([Case](auto &R) { return WitVariant::into(Case, put(R)); },
                    Val);
}

ComponentValType Wit<SessionError>::type(const TypeMinter &Mint) noexcept {
  return WitVariant::type(
      Mint, {{"too-large", AgentNamedTypes::sessionTooLarge(Mint)},
             {"invalid-argument", ty<std::string>(Mint)},
             {"unavailable", ty<std::string>(Mint)},
             {"other", ty<std::string>(Mint)}});
}
SessionError Wit<SessionError>::from(const ComponentValVariant &Val) {
  const auto &V = WitVariant::value(Val);
  SessionError Out{
      SessionError::Kind::Unavailable, {}, LimitScope::Entry, 0, std::nullopt};
  switch (V.Case) {
  case 0: {
    auto F = WitRecord::fields(payload(V));
    Out.Code = SessionError::Kind::TooLarge;
    Out.Scope = get<LimitScope>(F[0]);
    Out.Limit = get<uint64_t>(F[1]);
    Out.Index = get<std::optional<uint32_t>>(F[2]);
    break;
  }
  case 1:
    Out.Code = SessionError::Kind::InvalidArgument;
    Out.Message = get<std::string>(payload(V));
    break;
  default:
    Out.Message = get<std::string>(payload(V));
    break;
  }
  return Out;
}
ComponentValVariant Wit<SessionError>::into(SessionError &&Val) noexcept {
  switch (Val.Code) {
  case SessionError::Kind::TooLarge:
    return WitVariant::into(
        0, WitRecord::into({put(Val.Scope), put(Val.Limit), put(Val.Index)}));
  case SessionError::Kind::InvalidArgument:
    return WitVariant::into(1, put(Val.Message));
  default:
    return WitVariant::into(2, put(Val.Message));
  }
}

// run-types

ComponentValType AgentOptionsWit::runType(const TypeMinter &Mint,
                                          ComponentValType Effort) noexcept {
  return WitRecord::type(
      Mint, {{"run-id", ty<std::string>(Mint)},
             {"instructions", ty<std::optional<std::string>>(Mint)},
             {"schema", ty<std::optional<std::string>>(Mint)},
             {"max-steps", ty<std::optional<uint32_t>>(Mint)},
             {"max-total-tokens", ty<std::optional<uint64_t>>(Mint)},
             {"max-duration", ty<std::optional<uint64_t>>(Mint)},
             {"effort", Effort},
             {"trace-parent", ty<std::optional<std::string>>(Mint)}});
}
RunOptions AgentOptionsWit::runFrom(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  RunOptions Out;
  Out.RunId = get<std::string>(F[0]);
  Out.Instructions = get<std::optional<std::string>>(F[1]);
  Out.Schema = get<std::optional<std::string>>(F[2]);
  Out.MaxSteps = get<std::optional<uint32_t>>(F[3]);
  Out.MaxTotalTokens = get<std::optional<uint64_t>>(F[4]);
  Out.MaxDurationNs = get<std::optional<uint64_t>>(F[5]);
  Out.TraceParent = get<std::optional<std::string>>(F[7]);
  return Out;
}
ComponentValVariant
AgentOptionsWit::runInto(RunOptions &&Val,
                         ComponentValVariant &&Effort) noexcept {
  return WitRecord::into({put(Val.RunId), put(Val.Instructions),
                          put(Val.Schema), put(Val.MaxSteps),
                          put(Val.MaxTotalTokens), put(Val.MaxDurationNs),
                          std::move(Effort), put(Val.TraceParent)});
}

ComponentValType Wit<Step>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint, {{"content", AgentNamedTypes::stepContent(Mint)},
                                {"seq", ty<std::optional<uint64_t>>(Mint)}});
}
Step Wit<Step>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  Step Out;
  const auto &Content = WitVariant::value(F[0]);
  const auto &P = payload(Content);
  switch (Content.Case) {
  case 0:
    Out.Content = get<AssistantMessage>(P);
    break;
  case 1:
    Out.Content = ToolMessage{get<std::vector<ToolResult>>(P)};
    break;
  case 2:
    Out.Content = get<UserMessage>(P);
    break;
  case 3:
    Out.Content = StepError{get<std::string>(P)};
    break;
  default:
    Out.Content = StepOther{get<std::string>(P)};
    break;
  }
  Out.Seq = get<std::optional<uint64_t>>(F[1]);
  return Out;
}
ComponentValVariant Wit<Step>::into(Step &&Val) noexcept {
  const auto Case = static_cast<uint32_t>(Val.Content.index());
  auto Content = std::visit(
      [Case](auto &C) {
        using T = std::decay_t<decltype(C)>;
        if constexpr (std::is_same_v<T, ToolMessage>) {
          return WitVariant::into(Case, put(C.Results));
        } else if constexpr (std::is_same_v<T, StepError> ||
                             std::is_same_v<T, StepOther>) {
          return WitVariant::into(Case, put(C.Text));
        } else {
          return WitVariant::into(Case, put(C));
        }
      },
      Val.Content);
  return WitRecord::into({std::move(Content), put(Val.Seq)});
}

ComponentValType Wit<RunCounts>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint, {{"steps", ty<uint32_t>(Mint)},
                                {"tool-calls", ty<uint32_t>(Mint)},
                                {"usage", ty<Usage>(Mint)}});
}
RunCounts Wit<RunCounts>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<uint32_t>(F[0]), get<uint32_t>(F[1]), get<Usage>(F[2])};
}
ComponentValVariant Wit<RunCounts>::into(RunCounts &&Val) noexcept {
  return WitRecord::into({put(Val.Steps), put(Val.ToolCalls), put(Val.Tokens)});
}

ComponentValType Wit<SeqRange>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(
      Mint, {{"start", ty<uint64_t>(Mint)}, {"end", ty<uint64_t>(Mint)}});
}
SeqRange Wit<SeqRange>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<uint64_t>(F[0]), get<uint64_t>(F[1])};
}
ComponentValVariant Wit<SeqRange>::into(SeqRange &&Val) noexcept {
  return WitRecord::into({put(Val.Start), put(Val.End)});
}

ComponentValType Wit<CompactionInfo>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint,
                         {{"through", ty<SeqRange>(Mint)},
                          {"trigger", ty<CompactionTrigger>(Mint)},
                          {"kept", ty<uint32_t>(Mint)},
                          {"tokens-before", ty<std::optional<uint64_t>>(Mint)},
                          {"tokens-after", ty<std::optional<uint64_t>>(Mint)},
                          {"seq", ty<std::optional<uint64_t>>(Mint)}});
}
CompactionInfo Wit<CompactionInfo>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<SeqRange>(F[0]),
          get<CompactionTrigger>(F[1]),
          get<uint32_t>(F[2]),
          get<std::optional<uint64_t>>(F[3]),
          get<std::optional<uint64_t>>(F[4]),
          get<std::optional<uint64_t>>(F[5])};
}
ComponentValVariant Wit<CompactionInfo>::into(CompactionInfo &&Val) noexcept {
  return WitRecord::into({put(Val.Through), put(Val.Trigger), put(Val.Kept),
                          put(Val.TokensBefore), put(Val.TokensAfter),
                          put(Val.Seq)});
}

ComponentValType Wit<PlanEntry>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint, {{"content", ty<std::string>(Mint)},
                                {"status", ty<PlanStatus>(Mint)}});
}
PlanEntry Wit<PlanEntry>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<std::string>(F[0]), get<PlanStatus>(F[1])};
}
ComponentValVariant Wit<PlanEntry>::into(PlanEntry &&Val) noexcept {
  return WitRecord::into({put(Val.Content), put(Val.Status)});
}

ComponentValType Wit<RunEvent>::type(const TypeMinter &Mint) noexcept {
  return WitVariant::type(Mint, {{"text-delta", ty<std::string>(Mint)},
                                 {"reasoning-delta", ty<std::string>(Mint)},
                                 {"step", ty<Step>(Mint)},
                                 {"counts", ty<RunCounts>(Mint)},
                                 {"compacted", ty<CompactionInfo>(Mint)},
                                 {"plan", ty<std::vector<PlanEntry>>(Mint)},
                                 {"other", ty<std::string>(Mint)}});
}
RunEvent Wit<RunEvent>::from(const ComponentValVariant &Val) {
  using K = RunEvent::Kind;
  const auto &V = WitVariant::value(Val);
  RunEvent Out;
  Out.Case = static_cast<K>(V.Case);
  switch (Out.Case) {
  case K::StepDone:
    Out.StepValue = get<Step>(payload(V));
    break;
  case K::Counts:
    Out.CountsValue = get<RunCounts>(payload(V));
    break;
  case K::Compacted:
    Out.Compaction = get<CompactionInfo>(payload(V));
    break;
  case K::Plan:
    Out.Entries = get<std::vector<PlanEntry>>(payload(V));
    break;
  default:
    Out.Text = get<std::string>(payload(V));
    break;
  }
  return Out;
}
ComponentValVariant Wit<RunEvent>::into(RunEvent &&Val) noexcept {
  using K = RunEvent::Kind;
  const auto Case = static_cast<uint32_t>(Val.Case);
  switch (Val.Case) {
  case K::StepDone:
    return WitVariant::into(Case, put(Val.StepValue));
  case K::Counts:
    return WitVariant::into(Case, put(Val.CountsValue));
  case K::Compacted:
    return WitVariant::into(Case, put(Val.Compaction));
  case K::Plan:
    return WitVariant::into(Case, put(Val.Entries));
  default:
    return WitVariant::into(Case, put(Val.Text));
  }
}

ComponentValType Wit<CitedReplyText>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint,
                         {{"text", ty<std::string>(Mint)},
                          {"citations", ty<std::vector<Citation>>(Mint)}});
}
CitedReplyText Wit<CitedReplyText>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<std::string>(F[0]), get<std::vector<Citation>>(F[1])};
}
ComponentValVariant Wit<CitedReplyText>::into(CitedReplyText &&Val) noexcept {
  return WitRecord::into({put(Val.Text), put(Val.Citations)});
}

ComponentValType Wit<ReplyPart>::type(const TypeMinter &Mint) noexcept {
  return WitVariant::type(Mint, {{"text", ty<std::string>(Mint)},
                                 {"cited-text", ty<CitedReplyText>(Mint)},
                                 {"refusal", ty<std::string>(Mint)},
                                 {"attachment", ty<Attachment>(Mint)},
                                 {"opaque", ty<OpaqueBlock>(Mint)},
                                 {"other", ty<std::string>(Mint)}});
}
ReplyPart Wit<ReplyPart>::from(const ComponentValVariant &Val) {
  const auto &V = WitVariant::value(Val);
  const auto &P = payload(V);
  switch (V.Case) {
  case 0:
    return TextContent{get<std::string>(P)};
  case 1:
    return get<CitedReplyText>(P);
  case 2:
    return Refusal{get<std::string>(P)};
  case 3:
    return get<Attachment>(P);
  case 4:
    return get<OpaqueBlock>(P);
  default:
    return StepOther{get<std::string>(P)};
  }
}
ComponentValVariant Wit<ReplyPart>::into(ReplyPart &&Val) noexcept {
  const auto Case = static_cast<uint32_t>(Val.index());
  return std::visit(
      [Case](auto &Part) {
        using T = std::decay_t<decltype(Part)>;
        if constexpr (std::is_same_v<T, TextContent> ||
                      std::is_same_v<T, Refusal> ||
                      std::is_same_v<T, StepOther>) {
          return WitVariant::into(Case, put(Part.Text));
        } else {
          return WitVariant::into(Case, put(Part));
        }
      },
      Val);
}

ComponentValType Wit<Finish>::type(const TypeMinter &Mint) noexcept {
  return textVariantType(Mint, FinishCases);
}
Finish Wit<Finish>::from(const ComponentValVariant &Val) {
  return textVariantFrom(Val, &Finish::Other);
}
ComponentValVariant Wit<Finish>::into(Finish &&Val) noexcept {
  return textVariantInto(Val, FinishCases, &Finish::Other);
}

ComponentValType Wit<ServedModel>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint, {{"alias", ty<std::string>(Mint)},
                                {"model", ty<std::string>(Mint)}});
}
ServedModel Wit<ServedModel>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<std::string>(F[0]), get<std::string>(F[1])};
}
ComponentValVariant Wit<ServedModel>::into(ServedModel &&Val) noexcept {
  return WitRecord::into({put(Val.Alias), put(Val.Model)});
}

ComponentValType Wit<RunOutcome>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint,
                         {{"reply", ty<std::vector<ReplyPart>>(Mint)},
                          {"structured", ty<std::optional<std::string>>(Mint)},
                          {"counts", ty<RunCounts>(Mint)},
                          {"finish", ty<Finish>(Mint)},
                          {"model", ty<std::optional<ServedModel>>(Mint)}});
}
RunOutcome Wit<RunOutcome>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<std::vector<ReplyPart>>(F[0]),
          get<std::optional<std::string>>(F[1]), get<RunCounts>(F[2]),
          get<Finish>(F[3]), get<std::optional<ServedModel>>(F[4])};
}
ComponentValVariant Wit<RunOutcome>::into(RunOutcome &&Val) noexcept {
  return WitRecord::into({put(Val.Reply), put(Val.Structured), put(Val.Counts),
                          put(Val.End), put(Val.Model)});
}

ComponentValType Wit<StartError>::type(const TypeMinter &Mint) noexcept {
  return textVariantType(Mint, StartErrorCases);
}
StartError Wit<StartError>::from(const ComponentValVariant &Val) {
  return textVariantFrom(Val, &StartError::Text);
}
ComponentValVariant Wit<StartError>::into(StartError &&Val) noexcept {
  return textVariantInto(Val, StartErrorCases, &StartError::Text);
}

ComponentValType Wit<RunError>::type(const TypeMinter &Mint) noexcept {
  return WitVariant::type(Mint, {{"cancelled", std::nullopt},
                                 {"no-model", ty<std::string>(Mint)},
                                 {"model-refused", ty<RequestError>(Mint)},
                                 {"model-failed", ty<GenerationError>(Mint)},
                                 {"not-recorded", ty<std::string>(Mint)},
                                 {"superseded", std::nullopt},
                                 {"output-rejected", ty<std::string>(Mint)},
                                 {"failed", ty<std::string>(Mint)},
                                 {"other", ty<std::string>(Mint)}});
}
RunError Wit<RunError>::from(const ComponentValVariant &Val) {
  using K = RunError::Kind;
  const auto &V = WitVariant::value(Val);
  RunError Out;
  Out.Case = static_cast<K>(V.Case);
  switch (Out.Case) {
  case K::Cancelled:
  case K::Superseded:
    break;
  case K::ModelRefused:
    Out.Refused = get<RequestError>(payload(V));
    break;
  case K::ModelFailed:
    Out.Failure = get<GenerationError>(payload(V));
    break;
  default:
    Out.Text = get<std::string>(payload(V));
    break;
  }
  return Out;
}
ComponentValVariant Wit<RunError>::into(RunError &&Val) noexcept {
  using K = RunError::Kind;
  const auto Case = static_cast<uint32_t>(Val.Case);
  switch (Val.Case) {
  case K::Cancelled:
  case K::Superseded:
    return WitVariant::into(Case);
  case K::ModelRefused:
    return WitVariant::into(Case, put(Val.Refused));
  case K::ModelFailed:
    return WitVariant::into(Case, put(Val.Failure));
  default:
    return WitVariant::into(Case, put(Val.Text));
  }
}

// tool-types

ComponentValType Wit<ToolAnnotations>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint, {{"read-only", ty<std::optional<bool>>(Mint)},
                                {"destructive", ty<std::optional<bool>>(Mint)},
                                {"idempotent", ty<std::optional<bool>>(Mint)},
                                {"open-world", ty<std::optional<bool>>(Mint)}});
}
ToolAnnotations Wit<ToolAnnotations>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<std::optional<bool>>(F[0]), get<std::optional<bool>>(F[1]),
          get<std::optional<bool>>(F[2]), get<std::optional<bool>>(F[3])};
}
ComponentValVariant Wit<ToolAnnotations>::into(ToolAnnotations &&Val) noexcept {
  return WitRecord::into({put(Val.ReadOnly), put(Val.Destructive),
                          put(Val.Idempotent), put(Val.OpenWorld)});
}

ComponentValType Wit<SemverVersion>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint,
                         {{"major", ty<uint64_t>(Mint)},
                          {"minor", ty<uint64_t>(Mint)},
                          {"patch", ty<uint64_t>(Mint)},
                          {"pre", ty<std::optional<std::string>>(Mint)},
                          {"build", ty<std::optional<std::string>>(Mint)}});
}
SemverVersion Wit<SemverVersion>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<uint64_t>(F[0]), get<uint64_t>(F[1]), get<uint64_t>(F[2]),
          get<std::optional<std::string>>(F[3]),
          get<std::optional<std::string>>(F[4])};
}
ComponentValVariant Wit<SemverVersion>::into(SemverVersion &&Val) noexcept {
  return WitRecord::into({put(Val.Major), put(Val.Minor), put(Val.Patch),
                          put(Val.Pre), put(Val.Build)});
}

ComponentValType Wit<ToolVersion>::type(const TypeMinter &Mint) noexcept {
  return WitVariant::type(Mint, {{"semver", ty<SemverVersion>(Mint)},
                                 {"hash", ty<std::string>(Mint)},
                                 {"other", ty<std::string>(Mint)}});
}
ToolVersion Wit<ToolVersion>::from(const ComponentValVariant &Val) {
  const auto &V = WitVariant::value(Val);
  ToolVersion Out;
  Out.Case = static_cast<ToolVersion::Kind>(V.Case);
  if (Out.Case == ToolVersion::Kind::Semver) {
    Out.Semver = get<SemverVersion>(payload(V));
  } else {
    Out.Text = get<std::string>(payload(V));
  }
  return Out;
}
ComponentValVariant Wit<ToolVersion>::into(ToolVersion &&Val) noexcept {
  const auto Case = static_cast<uint32_t>(Val.Case);
  if (Val.Case == ToolVersion::Kind::Semver) {
    return WitVariant::into(Case, put(Val.Semver));
  }
  return WitVariant::into(Case, put(Val.Text));
}

ComponentValType Wit<OfferedTool>::type(const TypeMinter &Mint) noexcept {
  auto Fields = toolDefFields(Mint);
  Fields.emplace_back("annotations", ty<ToolAnnotations>(Mint));
  Fields.emplace_back("version", ty<std::optional<ToolVersion>>(Mint));
  return WitRecord::type(Mint, std::move(Fields));
}
OfferedTool Wit<OfferedTool>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {toolDefFrom(F), get<ToolAnnotations>(F[5]),
          get<std::optional<ToolVersion>>(F[6])};
}
ComponentValVariant Wit<OfferedTool>::into(OfferedTool &&Val) noexcept {
  auto Fields = toolDefInto(Val.Def);
  Fields.push_back(put(Val.Annotations));
  Fields.push_back(put(Val.Version));
  return WitRecord::into(std::move(Fields));
}

ComponentValType Wit<ToolResponse>::type(const TypeMinter &Mint) noexcept {
  return WitRecord::type(Mint,
                         {{"output", ty<std::vector<ToolOutput>>(Mint)},
                          {"structured", ty<std::optional<std::string>>(Mint)},
                          {"is-error", ty<bool>(Mint)}});
}
ToolResponse Wit<ToolResponse>::from(const ComponentValVariant &Val) {
  auto F = WitRecord::fields(Val);
  return {get<std::vector<ToolOutput>>(F[0]),
          get<std::optional<std::string>>(F[1]), get<bool>(F[2])};
}
ComponentValVariant Wit<ToolResponse>::into(ToolResponse &&Val) noexcept {
  return WitRecord::into(
      {put(Val.Output), put(Val.Structured), put(Val.IsError)});
}

ComponentValType Wit<DispatchError>::type(const TypeMinter &Mint) noexcept {
  return textVariantType(Mint, DispatchErrorCases);
}
DispatchError Wit<DispatchError>::from(const ComponentValVariant &Val) {
  return textVariantFrom(Val, &DispatchError::Text);
}
ComponentValVariant Wit<DispatchError>::into(DispatchError &&Val) noexcept {
  return textVariantInto(Val, DispatchErrorCases, &DispatchError::Text);
}

ComponentValType Wit<OutcomeError>::type(const TypeMinter &Mint) noexcept {
  return textVariantType(Mint, OutcomeErrorCases);
}
OutcomeError Wit<OutcomeError>::from(const ComponentValVariant &Val) {
  return textVariantFrom(Val, &OutcomeError::Text);
}
ComponentValVariant Wit<OutcomeError>::into(OutcomeError &&Val) noexcept {
  return textVariantInto(Val, OutcomeErrorCases, &OutcomeError::Text);
}

ComponentValType Wit<CallError>::type(const TypeMinter &Mint) noexcept {
  return WitVariant::type(Mint, {{"not-dispatched", ty<DispatchError>(Mint)},
                                 {"outcome-unknown", ty<OutcomeError>(Mint)}});
}
CallError Wit<CallError>::from(const ComponentValVariant &Val) {
  const auto &V = WitVariant::value(Val);
  CallError Out;
  Out.Dispatched = V.Case == 1;
  if (Out.Dispatched) {
    Out.Unknown = get<OutcomeError>(payload(V));
  } else {
    Out.NotDispatched = get<DispatchError>(payload(V));
  }
  return Out;
}
ComponentValVariant Wit<CallError>::into(CallError &&Val) noexcept {
  if (Val.Dispatched) {
    return WitVariant::into(1, put(Val.Unknown));
  }
  return WitVariant::into(0, put(Val.NotDispatched));
}

ComponentValType Wit<ListError>::type(const TypeMinter &Mint) noexcept {
  return textVariantType(Mint, ListErrorCases);
}
ListError Wit<ListError>::from(const ComponentValVariant &Val) {
  return textVariantFrom(Val, &ListError::Text);
}
ComponentValVariant Wit<ListError>::into(ListError &&Val) noexcept {
  return textVariantInto(Val, ListErrorCases, &ListError::Text);
}

// tuples

ComponentValType
Wit<std::pair<uint32_t, uint32_t>>::type(const TypeMinter &Mint) noexcept {
  return ty<std::tuple<uint32_t, uint32_t>>(Mint);
}
std::pair<uint32_t, uint32_t>
Wit<std::pair<uint32_t, uint32_t>>::from(const ComponentValVariant &Val) {
  auto [First, Second] = get<std::tuple<uint32_t, uint32_t>>(Val);
  return {First, Second};
}
ComponentValVariant Wit<std::pair<uint32_t, uint32_t>>::into(
    std::pair<uint32_t, uint32_t> &&Val) noexcept {
  return put(std::tuple<uint32_t, uint32_t>(Val.first, Val.second));
}

ComponentValType Wit<std::pair<std::string, std::string>>::type(
    const TypeMinter &Mint) noexcept {
  return ty<std::tuple<std::string, std::string>>(Mint);
}
std::pair<std::string, std::string>
Wit<std::pair<std::string, std::string>>::from(const ComponentValVariant &Val) {
  auto [First, Second] = get<std::tuple<std::string, std::string>>(Val);
  return {std::move(First), std::move(Second)};
}
ComponentValVariant Wit<std::pair<std::string, std::string>>::into(
    std::pair<std::string, std::string> &&Val) noexcept {
  return put(std::tuple<std::string, std::string>(std::move(Val.first),
                                                  std::move(Val.second)));
}

} // namespace Component
} // namespace Runtime
} // namespace WasmEdge
