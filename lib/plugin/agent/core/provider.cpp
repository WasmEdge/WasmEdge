// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/provider.h"
#include "core/anthropic.h"
#include "core/json.h"
#include "core/jsonread.h"
#include "core/openai.h"
#include "core/responses.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <fmt/format.h>
#include <random>
#include <utility>

namespace WasmEdge {
namespace Agent {

namespace {

// The length of the valid UTF-8 character at the start of Text, or 0.
size_t utf8Length(std::string_view Text) noexcept {
  const auto B0 = static_cast<unsigned char>(Text[0]);
  if (B0 < 0x80) {
    return 1;
  }
  size_t Len = 0;
  uint32_t Min = 0;
  uint32_t Code = 0;
  if ((B0 & 0xE0) == 0xC0) {
    Len = 2;
    Min = 0x80;
    Code = B0 & 0x1F;
  } else if ((B0 & 0xF0) == 0xE0) {
    Len = 3;
    Min = 0x800;
    Code = B0 & 0x0F;
  } else if ((B0 & 0xF8) == 0xF0) {
    Len = 4;
    Min = 0x10000;
    Code = B0 & 0x07;
  } else {
    return 0;
  }
  if (Text.size() < Len) {
    return 0;
  }
  for (size_t I = 1; I < Len; ++I) {
    const auto B = static_cast<unsigned char>(Text[I]);
    if ((B & 0xC0) != 0x80) {
      return 0;
    }
    Code = (Code << 6) | (B & 0x3F);
  }
  if (Code < Min || Code > 0x10FFFF || (Code >= 0xD800 && Code <= 0xDFFF)) {
    return 0;
  }
  return Len;
}

bool isHex(char C) noexcept {
  return (C >= '0' && C <= '9') || (C >= 'a' && C <= 'f');
}

bool startsWithNoCase(std::string_view Text, std::string_view Prefix) noexcept {
  if (Text.size() < Prefix.size()) {
    return false;
  }
  for (size_t I = 0; I < Prefix.size(); ++I) {
    char C = Text[I];
    if (C >= 'A' && C <= 'Z') {
      C = static_cast<char>(C - 'A' + 'a');
    }
    if (C != Prefix[I]) {
      return false;
    }
  }
  return true;
}

bool hasStored(const Attachment &A) noexcept {
  return A.Kind == Attachment::SourceKind::Stored;
}

bool anyStored(const std::vector<Message> &Messages) {
  for (const auto &M : Messages) {
    if (const auto *User = std::get_if<UserMessage>(&M)) {
      for (const auto &Part : User->Content) {
        if (const auto *A = std::get_if<Attachment>(&Part);
            A && hasStored(*A)) {
          return true;
        }
      }
    } else if (const auto *Asst = std::get_if<AssistantMessage>(&M)) {
      for (const auto &Part : Asst->Content) {
        if (const auto *A = std::get_if<Attachment>(&Part.Content);
            A && hasStored(*A)) {
          return true;
        }
      }
    } else if (const auto *Tool = std::get_if<ToolMessage>(&M)) {
      for (const auto &Result : Tool->Results) {
        for (const auto &Out : Result.Output) {
          if (const auto *A = std::get_if<Attachment>(&Out);
              A && hasStored(*A)) {
            return true;
          }
        }
      }
    }
  }
  return false;
}

bool finite(const std::optional<float> &Value) noexcept {
  return !Value || std::isfinite(*Value);
}

using RequestUnex = cxx20::unexpected<RequestError>;

} // namespace

std::unique_ptr<ProviderCodec>
makeCodec(std::shared_ptr<const ModelHandle> Model) {
  if (!Model) {
    return nullptr;
  }
  if (Model->usesResponses()) {
    return makeResponsesCodec(std::move(Model));
  }
  if (Model->Binding.Kind == Provider::OpenAI) {
    return makeOpenAICodec(std::move(Model));
  }
  return makeAnthropicCodec(std::move(Model));
}

std::string base64(Span<const uint8_t> Bytes) {
  static constexpr char Table[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string Out;
  Out.reserve((Bytes.size() + 2) / 3 * 4);
  size_t I = 0;
  for (; I + 3 <= Bytes.size(); I += 3) {
    const uint32_t V = (uint32_t{Bytes[I]} << 16) |
                       (uint32_t{Bytes[I + 1]} << 8) | Bytes[I + 2];
    Out += Table[(V >> 18) & 0x3F];
    Out += Table[(V >> 12) & 0x3F];
    Out += Table[(V >> 6) & 0x3F];
    Out += Table[V & 0x3F];
  }
  if (const size_t Rest = Bytes.size() - I; Rest > 0) {
    uint32_t V = uint32_t{Bytes[I]} << 16;
    if (Rest == 2) {
      V |= uint32_t{Bytes[I + 1]} << 8;
    }
    Out += Table[(V >> 18) & 0x3F];
    Out += Table[(V >> 12) & 0x3F];
    Out += Rest == 2 ? Table[(V >> 6) & 0x3F] : '=';
    Out += '=';
  }
  return Out;
}

std::optional<uint32_t> retryAfterSeconds(const ResponseHead &Head) {
  auto Value = Head.header("retry-after");
  if (!Value || Value->empty()) {
    return std::nullopt;
  }
  uint32_t Seconds = 0;
  for (char C : *Value) {
    if (C < '0' || C > '9') {
      return std::nullopt;
    }
    Seconds =
        std::min<uint32_t>(Seconds * 10 + static_cast<uint32_t>(C - '0'), 1000);
  }
  return std::min<uint32_t>(Seconds, 60);
}

std::string makeOpaque(std::string_view Provider, std::string_view Model,
                       std::string_view BlockJson) {
  JsonWriter W;
  W.beginObject()
      .key("v")
      .number(int64_t{1})
      .key("provider")
      .string(Provider)
      .key("model")
      .string(Model)
      .key("block")
      .raw(BlockJson)
      .endObject();
  return W.take();
}

std::optional<std::string> openOpaque(std::string_view Provider,
                                      std::string_view Opaque) {
  auto Doc = JsonDoc::parse(Opaque);
  if (!Doc || !Doc->root().is_object()) {
    return std::nullopt;
  }
  const auto Root = Doc->root();
  if (getU64(Root, "v") != uint64_t{1} ||
      getString(Root, "provider") != Provider) {
    return std::nullopt;
  }
  simdjson::dom::element Block;
  if (Root["block"].get(Block) || !Block.is_object() ||
      !getString(Block, "type")) {
    return std::nullopt;
  }
  return minify(Block);
}

std::string newCallId(uint32_t Index) {
  std::random_device Device;
  const uint64_t Bits =
      (uint64_t{Device()} << 32) ^ uint64_t { static_cast<uint32_t>(Device()) };
  return fmt::format("call_{}_{:016x}", Index, Bits);
}

std::string safeText(std::string_view Text,
                     const std::optional<std::string> &Key, size_t Max) {
  std::string Keyless;
  if (Key && !Key->empty()) {
    size_t Pos = 0;
    while (true) {
      const size_t Hit = Text.find(*Key, Pos);
      if (Hit == std::string_view::npos) {
        Keyless += Text.substr(Pos);
        break;
      }
      Keyless += Text.substr(Pos, Hit - Pos);
      Keyless += "[key]";
      Pos = Hit + Key->size();
    }
  } else {
    Keyless = Text;
  }
  std::string Out;
  Out.reserve(std::min(Keyless.size(), Max));
  std::string_view Rest = Keyless;
  while (!Rest.empty()) {
    const size_t Len = utf8Length(Rest);
    const std::string_view Piece =
        Len ? Rest.substr(0, Len) : std::string_view("\xEF\xBF\xBD");
    if (Out.size() + Piece.size() > Max) {
      break;
    }
    Out += Piece;
    Rest.remove_prefix(Len ? Len : 1);
  }
  return Out;
}

bool isTraceParent(std::string_view Value) noexcept {
  if (Value.size() != 55 || Value[2] != '-' || Value[35] != '-' ||
      Value[52] != '-') {
    return false;
  }
  for (size_t I = 0; I < Value.size(); ++I) {
    if (I == 2 || I == 35 || I == 52) {
      continue;
    }
    if (!isHex(Value[I])) {
      return false;
    }
  }
  return true;
}

std::optional<std::string> mapEffort(std::string_view Wit,
                                     const std::vector<std::string> &Efforts,
                                     std::vector<Adaptation> &Out) {
  static constexpr std::array<std::string_view, 6> Order{
      "minimal", "low", "medium", "high", "xhigh", "max"};
  const std::string_view Name = Wit == "maximum" ? std::string_view("max")
                                : Wit == "max"   ? std::string_view()
                                                 : Wit;
  size_t Rank = Order.size();
  for (size_t I = 0; I < Order.size(); ++I) {
    if (Order[I] == Name) {
      Rank = I;
    }
  }
  if (Rank == Order.size() || Efforts.empty()) {
    Out.push_back(optionAdaptation(Adaptation::Kind::OptionIgnored,
                                   RequestOption::Effort, std::string(Wit)));
    return std::nullopt;
  }
  for (const auto &E : Efforts) {
    if (E == Name) {
      return E;
    }
  }
  std::optional<std::string> Best;
  size_t BestDistance = Order.size();
  for (size_t I = 0; I < Order.size(); ++I) {
    if (std::find(Efforts.begin(), Efforts.end(), Order[I]) == Efforts.end()) {
      continue;
    }
    const size_t Distance = I > Rank ? I - Rank : Rank - I;
    if (Distance < BestDistance) {
      BestDistance = Distance;
      Best = std::string(Order[I]);
    }
  }
  if (!Best) {
    Out.push_back(optionAdaptation(Adaptation::Kind::OptionIgnored,
                                   RequestOption::Effort, std::string(Wit)));
    return std::nullopt;
  }
  Out.push_back(optionAdaptation(Adaptation::Kind::OptionClamped,
                                 RequestOption::Effort,
                                 std::string(Wit) + " -> " + *Best));
  return Best;
}

cxx20::expected<std::optional<uint32_t>, RequestError>
checkRequest(const ChatRequest &Request, const ModelHandle &Model,
             std::vector<Adaptation> &Out) {
  const ChatOptions &O = Request.Options;
  std::optional<uint32_t> MaxTokens = O.MaxTokens;
  if (MaxTokens && *MaxTokens == 0) {
    return RequestUnex(requestError(RequestError::Kind::InvalidOptions,
                                    "max-tokens must be greater than 0"));
  }
  if (MaxTokens && Model.Description.MaxOutputTokens &&
      *MaxTokens > *Model.Description.MaxOutputTokens) {
    MaxTokens = Model.Description.MaxOutputTokens;
    Out.push_back(optionAdaptation(Adaptation::Kind::OptionClamped,
                                   RequestOption::MaxTokens,
                                   std::to_string(*MaxTokens)));
  }
  bool Finite = finite(O.Temperature) && finite(O.TopP) && finite(O.MinP) &&
                finite(O.FrequencyPenalty) && finite(O.PresencePenalty) &&
                finite(O.RepeatPenalty);
  for (const auto &[Token, Bias] : O.LogitBias) {
    Finite = Finite && std::isfinite(Bias);
  }
  if (!Finite) {
    return RequestUnex(requestError(RequestError::Kind::InvalidOptions,
                                    "a float option is not finite"));
  }
  if (anyStored(Request.Messages)) {
    return RequestUnex(
        requestError(RequestError::Kind::Other,
                     "stored attachments are not supported by this host"));
  }
  for (const auto &Tool : O.Tools) {
    if (Tool.Input == ToolDef::InputKind::JsonSchema &&
        !isJsonObject(Tool.Schema)) {
      return RequestUnex(requestError(RequestError::Kind::InvalidOptions,
                                      "the schema of tool " + Tool.Name +
                                          " is not a JSON object"));
    }
  }
  if (O.Format.Case == ResponseFormat2::Kind::JsonSchema &&
      !isJsonObject(O.Format.Schema)) {
    return RequestUnex(
        requestError(RequestError::Kind::InvalidOptions,
                     "the schema of the response format is not a JSON object"));
  }
  return MaxTokens;
}

cxx20::expected<void, RequestError>
checkPrepared(const ChatRequest &Request, const PreparedRequest &Prepared) {
  if (Request.Options.RefuseUnrepresentable) {
    for (const auto &A : Prepared.Adaptations) {
      if (!A.Unavoidable) {
        auto Err = requestError(
            RequestError::Kind::Unrepresentable,
            "the request cannot be sent without adapting it to the model");
        Err.Adaptations = Prepared.Adaptations;
        return RequestUnex(std::move(Err));
      }
    }
  }
  if (Prepared.Http.Body.size() > MaxRequestBodyBytes) {
    auto Err = requestError(RequestError::Kind::TooLarge,
                            "the request body is larger than 32 MiB");
    Err.Size.Limit = MaxRequestBodyBytes;
    Err.Size.What = "request";
    return RequestUnex(std::move(Err));
  }
  return {};
}

bool isImage(std::string_view MediaType) noexcept {
  return MediaType == "image/png" || MediaType == "image/jpeg" ||
         MediaType == "image/gif" || MediaType == "image/webp";
}

bool urlAllowed(const ChatRequest &Request, std::string_view Url) {
  if (!startsWithNoCase(Url, "http://") && !startsWithNoCase(Url, "https://")) {
    return false;
  }
  return Request.AllowUrl && Request.AllowUrl(Url);
}

std::string floatJson(float Value) { return fmt::format("{}", Value); }

std::string freeformSchema(const ToolDef &Tool) {
  std::string Description = "Plain text";
  if (Tool.Input == ToolDef::InputKind::Grammar) {
    Description =
        std::string("Text matching this ") +
        (Tool.Rules.Kind == Grammar::Syntax::Lark ? "lark" : "regex") +
        " grammar: " + Tool.Rules.Definition;
  }
  JsonWriter W;
  W.beginObject()
      .key("type")
      .string("object")
      .key("properties")
      .beginObject()
      .key("input")
      .beginObject()
      .key("type")
      .string("string")
      .key("description")
      .string(Description)
      .endObject()
      .endObject()
      .key("required")
      .beginArray()
      .string("input")
      .endArray()
      .key("additionalProperties")
      .boolean(false)
      .endObject();
  return W.take();
}

std::string checkedSchema(std::string_view Json, std::string Error,
                          std::optional<RequestError> &Failure) {
  auto Doc = JsonDoc::parse(Json);
  if (!Doc || !Doc->root().is_object()) {
    if (!Failure) {
      Failure =
          requestError(RequestError::Kind::InvalidOptions, std::move(Error));
    }
    return "{}";
  }
  return minify(Doc->root());
}

std::string freeformTool(const ToolDef &Tool, std::set<std::string> &Freeform,
                         std::vector<Adaptation> &Out) {
  if (Freeform.insert(Tool.Name).second) {
    Out.push_back(optionAdaptation(Adaptation::Kind::OptionIgnored,
                                   RequestOption::FreeformTools, Tool.Name));
  }
  return freeformSchema(Tool);
}

std::optional<RequestError> statusError(const ResponseHead &Head,
                                        std::string_view Message) {
  switch (Head.Status) {
  case 429: {
    auto Err =
        requestError(RequestError::Kind::RateLimited, std::string(Message));
    Err.Rate.RetryAfterSeconds = retryAfterSeconds(Head);
    Err.Rate.Detail = Err.Text;
    return Err;
  }
  case 402: {
    auto Err =
        requestError(RequestError::Kind::QuotaExhausted, std::string(Message));
    Err.Account.Detail = Err.Text;
    return Err;
  }
  case 413: {
    auto Err = requestError(RequestError::Kind::TooLarge, std::string(Message));
    Err.Size.What = "request";
    return Err;
  }
  case 500:
  case 502:
  case 503:
  case 504:
  case 529:
    return requestError(RequestError::Kind::TemporarilyUnavailable,
                        std::string(Message));
  default:
    return std::nullopt;
  }
}

GenerationError replyCutOff() {
  return generationError(GenerationError::Kind::TemporarilyUnavailable,
                         "the connection closed before the reply finished");
}

RequestError requestError(RequestError::Kind Case, std::string Text) {
  RequestError Err;
  Err.Case = Case;
  Err.Text = std::move(Text);
  return Err;
}

GenerationError generationError(GenerationError::Kind Case, std::string Text) {
  GenerationError Err;
  Err.Case = Case;
  Err.Text = std::move(Text);
  return Err;
}

Adaptation optionAdaptation(Adaptation::Kind Case, RequestOption Option,
                            std::string Detail) {
  Adaptation A;
  A.Case = Case;
  A.Option = Option;
  A.Detail = std::move(Detail);
  return A;
}

Adaptation partAdaptation(Adaptation::Kind Case, PartKind Part,
                          std::optional<PartRef> Location, bool Unavoidable,
                          std::string Detail) {
  Adaptation A;
  A.Case = Case;
  A.Part = Part;
  A.Location = Location;
  A.Unavoidable = Unavoidable;
  A.Detail = std::move(Detail);
  return A;
}

PendingToolCall openToolCall(std::optional<std::string_view> Id,
                             std::string_view Name, uint32_t Ordinal,
                             const std::optional<std::string> &Key) {
  PendingToolCall Call;
  if (Id && !Id->empty()) {
    Call.Id = safeText(*Id, Key);
  } else {
    Call.Id = newCallId(Ordinal);
  }
  Call.Name = safeText(Name, Key);
  return Call;
}

std::vector<ToolCall> finishToolCalls(std::vector<PendingToolCall> Calls,
                                      const FinishReason &Finish,
                                      const std::set<std::string> &Freeform,
                                      std::vector<Adaptation> &Out) {
  const bool CutOff = Finish.Case == FinishReason::Kind::MaxTokens ||
                      Finish.Case == FinishReason::Kind::ContextLength;
  std::vector<ToolCall> Kept;
  for (size_t I = 0; I < Calls.size(); ++I) {
    PendingToolCall &Call = Calls[I];
    const bool IsFreeform = Freeform.count(Call.Name) != 0;
    if (!IsFreeform && Call.Arguments.empty()) {
      Call.Arguments = "{}";
    }
    auto Doc = JsonDoc::parse(Call.Arguments);
    const bool IsObject = Doc && Doc->root().is_object();
    if ((CutOff && I + 1 == Calls.size() && !IsObject) ||
        (!IsFreeform && !IsObject)) {
      Out.push_back(partAdaptation(Adaptation::Kind::PartDropped,
                                   PartKind::ToolUse, std::nullopt, false,
                                   Call.Name));
      continue;
    }
    ToolCall Done;
    Done.Id = std::move(Call.Id);
    Done.Name = std::move(Call.Name);
    if (IsFreeform) {
      Done.Arguments.IsText = true;
      std::optional<std::string_view> Input;
      if (IsObject) {
        Input = getString(Doc->root(), "input");
      }
      Done.Arguments.Value = Input ? std::string(*Input) : Call.Arguments;
    } else {
      Done.Arguments.Value = minify(Doc->root());
    }
    Kept.push_back(std::move(Done));
  }
  return Kept;
}

bool ReplyLimits::addBytes(size_t N) noexcept {
  if (N > MaxReplyBytes - Bytes) {
    return false;
  }
  Bytes += N;
  return true;
}

bool ReplyLimits::addPart() noexcept { return ++Parts <= MaxReplyParts; }

bool ReplyLimits::addCitation(size_t N) noexcept {
  return addPart() && addBytes(N);
}

bool ReplyLimits::addToolCall() noexcept {
  return ++ToolCalls <= MaxReplyToolCalls && addPart();
}

GenerationError replyTooLarge() {
  return generationError(GenerationError::Kind::Other,
                         "the reply is larger than the host limit");
}

} // namespace Agent
} // namespace WasmEdge
