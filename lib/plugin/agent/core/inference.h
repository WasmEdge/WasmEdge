// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace WasmEdge {
namespace Agent {

struct TextContent {
  std::string Text;
};
struct ReasoningText {
  std::string Text;
};
struct Attachment {
  enum class SourceKind : uint8_t { Bytes, Url, Stored };
  std::string MediaType;
  SourceKind Kind = SourceKind::Bytes;
  std::vector<uint8_t> Bytes;
  std::string Ref;
  std::optional<std::string> DisplayName;
};
struct ToolArguments {
  bool IsText = false;
  std::string Value;
};
struct ToolCall {
  std::string Id;
  std::string Name;
  ToolArguments Arguments;
};
using ToolOutput = std::variant<TextContent, Attachment>;
struct ToolResult {
  std::string CallId;
  std::vector<ToolOutput> Output;
  bool IsError = false;
};
struct OpaqueBlock {
  std::string Kind;
  std::string Json;
};
struct Reasoning {
  std::vector<std::string> Summary;
};
struct Refusal {
  std::string Text;
};
using AssistantContent = std::variant<TextContent, Reasoning, ToolCall,
                                      Attachment, Refusal, OpaqueBlock>;
struct Citation {
  std::optional<std::string> Url, Title, CitedText;
  std::optional<std::pair<uint32_t, uint32_t>> Span;
};
struct AssistantPart {
  AssistantContent Content;
  std::optional<std::string> Opaque;
  std::vector<Citation> Citations;
};
using UserPart = std::variant<TextContent, Attachment>;
struct SystemMessage {
  std::string Text;
};
struct UserMessage {
  std::vector<UserPart> Content;
  std::optional<std::string> Name;
};
struct AssistantMessage {
  std::vector<AssistantPart> Content;
};
struct ToolMessage {
  std::vector<ToolResult> Results;
};
using Message =
    std::variant<SystemMessage, UserMessage, AssistantMessage, ToolMessage>;

enum class RequestOption : uint8_t {
  Tools,
  ToolChoice,
  ParallelToolCalls,
  FreeformTools,
  ResponseFormat,
  Thinking,
  Effort,
  MaxTokens,
  Temperature,
  TopK,
  TopP,
  MinP,
  FrequencyPenalty,
  PresencePenalty,
  RepeatPenalty,
  PenaltyLastN,
  LogitBias,
  Seed,
  Stop
};
enum class PartKind : uint8_t {
  Text,
  Reasoning,
  ToolUse,
  ToolResult,
  Attachment,
  Opaque
};
struct PartRef {
  uint32_t MessageIndex = 0;
  uint32_t PartIndex = 0;
  std::optional<uint32_t> OutputIndex;
};
struct Adaptation {
  enum class Kind : uint8_t {
    PartSubstituted,
    PartDropped,
    OptionIgnored,
    OptionClamped
  };
  Kind Case = Kind::OptionIgnored;
  PartKind Part = PartKind::Text;
  RequestOption Option = RequestOption::Tools;
  std::optional<PartRef> Location;
  std::string Detail;
  bool Unavoidable = false;
};

struct Grammar {
  enum class Syntax : uint8_t { Lark, Regex };
  Syntax Kind = Syntax::Lark;
  std::string Definition;
};
struct ToolDef {
  enum class InputKind : uint8_t { JsonSchema, Grammar, Text };
  std::string Name;
  std::optional<std::string> Title;
  std::string Description;
  InputKind Input = InputKind::JsonSchema;
  std::string Schema;
  Grammar Rules;
  std::optional<std::string> OutputSchema;
};
struct ToolChoice {
  enum class Kind : uint8_t { Auto, None, Required, Specific };
  Kind Case = Kind::Auto;
  std::string Name;
};
struct ThinkingMode {
  enum class Kind : uint8_t { Off, Adaptive, Budget };
  Kind Case = Kind::Adaptive;
  uint32_t Budget = 0;
};
struct ResponseFormat2 {
  enum class Kind : uint8_t { Text, JsonObject, JsonSchema };
  Kind Case = Kind::Text;
  std::string Schema;
};
struct RequestMeta {
  std::optional<std::string> TraceParent;
  std::optional<uint32_t> DeadlineMs;
  std::optional<std::string> CacheKey;
  std::vector<PartRef> CachePoints;
  std::vector<std::pair<std::string, std::string>> Labels;
};
struct ChatOptions {
  std::optional<uint32_t> MaxTokens;
  std::optional<float> Temperature;
  std::optional<uint32_t> TopK;
  std::optional<float> TopP, MinP, FrequencyPenalty, PresencePenalty,
      RepeatPenalty;
  std::optional<uint32_t> PenaltyLastN;
  std::vector<std::pair<uint32_t, float>> LogitBias;
  std::optional<uint64_t> Seed;
  std::vector<std::string> Stop;
  ResponseFormat2 Format;
  std::vector<ToolDef> Tools;
  std::optional<ToolChoice> Choice;
  std::optional<bool> ParallelToolCalls;
  std::optional<ThinkingMode> Thinking;
  std::optional<std::string> Effort;
  RequestMeta Meta;
  bool RefuseUnrepresentable = false;
};
struct FinishReason {
  enum class Kind : uint8_t {
    Stop,
    StopSequence,
    MaxTokens,
    ContextLength,
    ToolCalls,
    Refusal,
    ContentFilter,
    PauseTurn,
    Other
  };
  Kind Case = Kind::Stop;
  std::string Other;
};
struct Usage {
  std::optional<uint32_t> PromptTokens, CachedPromptTokens, CacheWriteTokens,
      CompletionTokens, ReasoningTokens;
};
struct Completion {
  FinishReason Finish;
  Usage Tokens;
  AssistantMessage Message;
  std::vector<Adaptation> Adaptations;
  std::string Model;
};
struct ToolCallDelta {
  uint32_t Index = 0;
  std::optional<std::string> Id, Name;
  std::string ArgumentsDelta;
};
struct Chunk {
  std::variant<TextContent, ReasoningText, ToolCallDelta, AssistantPart> Delta;
  std::vector<Adaptation> Adaptations;
  std::optional<FinishReason> Finish;
  std::optional<Usage> Tokens;
};
struct RateLimit {
  std::optional<uint32_t> RetryAfterSeconds;
  std::string Detail;
};
struct ContextOverflow {
  std::optional<uint32_t> PromptTokens, ContextLength;
  std::string Detail;
};
struct Quota {
  std::optional<std::string> TopUpUrl;
  std::string Detail;
};
struct SizeLimit {
  uint64_t Limit = 0;
  std::string What;
};
struct RequestError {
  enum class Kind : uint8_t {
    Cancelled,
    TimedOut,
    ContextLengthExceeded,
    InvalidOptions,
    MessagesIncomplete,
    Unrepresentable,
    NotAuthenticated,
    RateLimited,
    QuotaExhausted,
    TemporarilyUnavailable,
    TooLarge,
    Other
  };
  Kind Case = Kind::Other;
  std::string Text;
  RateLimit Rate;
  ContextOverflow Overflow;
  Quota Account;
  SizeLimit Size;
  std::vector<Adaptation> Adaptations;
};
struct GenerationError {
  enum class Kind : uint8_t {
    Cancelled,
    TimedOut,
    RateLimited,
    TemporarilyUnavailable,
    ContextLengthExceeded,
    Other
  };
  Kind Case = Kind::Other;
  std::string Text;
  RateLimit Rate;
  ContextOverflow Overflow;
};
struct ModelDescription {
  std::optional<std::string> Model;
  bool Chat = true;
  bool Embeddings = false;
  std::optional<uint32_t> ContextLength, MaxOutputTokens;
  std::optional<bool> Tools, Reasoning;
  std::optional<std::vector<std::string>> Accepts;
  std::optional<uint8_t> ResponseFormats;
  std::optional<std::vector<RequestOption>> SupportedOptions;
};
struct OpenError {
  enum class Kind : uint8_t {
    UnknownAlias,
    Denied,
    Unavailable,
    TooLarge,
    Other
  };
  Kind Case = Kind::Other;
  std::string Text;
  uint64_t Size = 0;
};
struct ChatRequest {
  std::vector<Message> Messages;
  ChatOptions Options;
  std::string CacheScope;
  std::function<bool(std::string_view Url)> AllowUrl;
};

} // namespace Agent
} // namespace WasmEdge
