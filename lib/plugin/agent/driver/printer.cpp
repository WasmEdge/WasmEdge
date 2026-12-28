// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "driver/printer.h"
#include "core/json.h"
#include "core/text.h"

#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <fmt/format.h>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace WasmEdge {
namespace Agent {

using namespace std::literals;

namespace {

constexpr size_t LineLimit = 200;

// The WIT case names, in the order of the C++ enums and variants.
constexpr std::array EventNames{"text-delta"sv, "reasoning-delta"sv, "step"sv,
                                "counts"sv,     "compacted"sv,       "plan"sv,
                                "other"sv};
constexpr std::array TriggerNames{"threshold"sv, "overflow"sv, "requested"sv};
constexpr std::array PlanStatusNames{"pending"sv, "in-progress"sv,
                                     "completed"sv};
constexpr std::array FinishNames{"done"sv,           "input-required"sv,
                                 "max-steps"sv,      "max-total-tokens"sv,
                                 "max-duration"sv,   "refusal"sv,
                                 "content-filter"sv, "other"sv};
constexpr std::array FinishNotes{""sv,
                                 "the agent needs more input"sv,
                                 "the step limit was reached"sv,
                                 "the token budget was spent"sv,
                                 "the time limit passed"sv,
                                 "the model declined to answer"sv,
                                 "a content filter withheld or cut the reply"sv,
                                 "the agent stopped for another reason"sv};
constexpr std::array StartErrorNames{"busy"sv, "duplicate"sv, "invalid-input"sv,
                                     "unavailable"sv, "other"sv};
constexpr std::array RunErrorNames{
    "cancelled"sv,       "no-model"sv,     "model-refused"sv,
    "model-failed"sv,    "not-recorded"sv, "superseded"sv,
    "output-rejected"sv, "failed"sv,       "other"sv};
constexpr std::array RequestErrorNames{"cancelled"sv,
                                       "timed-out"sv,
                                       "context-length-exceeded"sv,
                                       "invalid-options"sv,
                                       "messages-incomplete"sv,
                                       "unrepresentable"sv,
                                       "not-authenticated"sv,
                                       "rate-limited"sv,
                                       "quota-exhausted"sv,
                                       "temporarily-unavailable"sv,
                                       "too-large"sv,
                                       "other"sv};
constexpr std::array GenerationErrorNames{"cancelled"sv,
                                          "timed-out"sv,
                                          "rate-limited"sv,
                                          "temporarily-unavailable"sv,
                                          "context-length-exceeded"sv,
                                          "other"sv};
constexpr std::array AdaptationNames{"part-substituted"sv, "part-dropped"sv,
                                     "option-ignored"sv, "option-clamped"sv};
constexpr std::array PartKindNames{"text"sv,       "reasoning"sv,
                                   "tool-use"sv,   "tool-result"sv,
                                   "attachment"sv, "opaque"sv};
constexpr std::array RequestOptionNames{"tools"sv,
                                        "tool-choice"sv,
                                        "parallel-tool-calls"sv,
                                        "freeform-tools"sv,
                                        "response-format"sv,
                                        "thinking"sv,
                                        "effort"sv,
                                        "max-tokens"sv,
                                        "temperature"sv,
                                        "top-k"sv,
                                        "top-p"sv,
                                        "min-p"sv,
                                        "frequency-penalty"sv,
                                        "presence-penalty"sv,
                                        "repeat-penalty"sv,
                                        "penalty-last-n"sv,
                                        "logit-bias"sv,
                                        "seed"sv,
                                        "stop"sv};

template <typename E> constexpr size_t caseCount(E Last) noexcept {
  return static_cast<size_t>(Last) + 1;
}

static_assert(EventNames.size() == caseCount(RunEvent::Kind::Other));
static_assert(TriggerNames.size() == caseCount(CompactionTrigger::Requested));
static_assert(PlanStatusNames.size() == caseCount(PlanStatus::Completed));
static_assert(FinishNames.size() == caseCount(Finish::Kind::Other));
static_assert(FinishNotes.size() == caseCount(Finish::Kind::Other));
static_assert(StartErrorNames.size() == caseCount(StartError::Kind::Other));
static_assert(RunErrorNames.size() == caseCount(RunError::Kind::Other));
static_assert(RequestErrorNames.size() == caseCount(RequestError::Kind::Other));
static_assert(GenerationErrorNames.size() ==
              caseCount(GenerationError::Kind::Other));
static_assert(AdaptationNames.size() ==
              caseCount(Adaptation::Kind::OptionClamped));
static_assert(PartKindNames.size() == caseCount(PartKind::Opaque));
static_assert(RequestOptionNames.size() == caseCount(RequestOption::Stop));

template <typename T, size_t N>
std::string_view nameOf(const std::array<std::string_view, N> &Names,
                        T Case) noexcept {
  return Names[static_cast<size_t>(Case)];
}

void write(JsonWriter &W, std::string_view Value) { W.string(Value); }
void write(JsonWriter &W, const std::string &Value) { W.string(Value); }
void write(JsonWriter &W, bool Value) { W.boolean(Value); }
void write(JsonWriter &W, uint32_t Value) {
  W.number(static_cast<uint64_t>(Value));
}
void write(JsonWriter &W, uint64_t Value) { W.number(Value); }

void write(JsonWriter &W, const TextContent &Value);
void write(JsonWriter &W, const Attachment &Value);
void write(JsonWriter &W, const ToolOutput &Value);
void write(JsonWriter &W, const ToolCall &Value);
void write(JsonWriter &W, const ToolResult &Value);
void write(JsonWriter &W, const OpaqueBlock &Value);
void write(JsonWriter &W, const Reasoning &Value);
void write(JsonWriter &W, const AssistantContent &Value);
void write(JsonWriter &W, const Citation &Value);
void write(JsonWriter &W, const AssistantPart &Value);
void write(JsonWriter &W, const AssistantMessage &Value);
void write(JsonWriter &W, const UserMessage &Value);
void write(JsonWriter &W, const Step &Value);
void write(JsonWriter &W, const Usage &Value);
void write(JsonWriter &W, const RunCounts &Value);
void write(JsonWriter &W, const CompactionInfo &Value);
void write(JsonWriter &W, const PlanEntry &Value);
void write(JsonWriter &W, const ReplyPart &Value);
void write(JsonWriter &W, const Finish &Value);
void write(JsonWriter &W, const ServedModel &Value);
void write(JsonWriter &W, const RunOutcome &Value);
void write(JsonWriter &W, const PartRef &Value);
void write(JsonWriter &W, const Adaptation &Value);
void write(JsonWriter &W, const RateLimit &Value);
void write(JsonWriter &W, const ContextOverflow &Value);
void write(JsonWriter &W, const Quota &Value);
void write(JsonWriter &W, const SizeLimit &Value);
void write(JsonWriter &W, const RequestError &Value);
void write(JsonWriter &W, const GenerationError &Value);
void write(JsonWriter &W, const RunError &Value);
void write(JsonWriter &W, const StartError &Value);
void write(JsonWriter &W, const std::pair<uint32_t, uint32_t> &Value);
template <typename T> void write(JsonWriter &W, const std::optional<T> &Value);
template <typename T> void write(JsonWriter &W, const std::vector<T> &Value);

template <typename T>
void field(JsonWriter &W, std::string_view Name, const T &Value) {
  W.key(Name);
  write(W, Value);
}

template <typename T>
void variantCase(JsonWriter &W, std::string_view Name, const T &Payload) {
  W.beginObject();
  field(W, Name, Payload);
  W.endObject();
}

void write(JsonWriter &W, const std::pair<uint32_t, uint32_t> &Value) {
  W.beginArray();
  write(W, Value.first);
  write(W, Value.second);
  W.endArray();
}

void write(JsonWriter &W, const TextContent &Value) {
  variantCase(W, "text"sv, Value.Text);
}

void write(JsonWriter &W, const Attachment &Value) {
  W.beginObject();
  field(W, "media_type"sv, Value.MediaType);
  W.key("source"sv);
  switch (Value.Kind) {
  case Attachment::SourceKind::Bytes:
    W.beginObject().key("bytes"sv).beginArray();
    for (const uint8_t Byte : Value.Bytes) {
      W.number(static_cast<uint64_t>(Byte));
    }
    W.endArray().endObject();
    break;
  case Attachment::SourceKind::Url:
    variantCase(W, "url"sv, Value.Ref);
    break;
  case Attachment::SourceKind::Stored:
    variantCase(W, "stored"sv, Value.Ref);
    break;
  }
  field(W, "display_name"sv, Value.DisplayName);
  W.endObject();
}

// The tool-output and user-part variants share their cases.
void write(JsonWriter &W, const ToolOutput &Value) {
  if (const auto *Text = std::get_if<TextContent>(&Value)) {
    write(W, *Text);
  } else {
    variantCase(W, "attachment"sv, std::get<Attachment>(Value));
  }
}

void write(JsonWriter &W, const ToolCall &Value) {
  W.beginObject();
  field(W, "id"sv, Value.Id);
  field(W, "name"sv, Value.Name);
  W.key("arguments"sv);
  variantCase(W, Value.Arguments.IsText ? "text"sv : "json"sv,
              Value.Arguments.Value);
  W.endObject();
}

void write(JsonWriter &W, const ToolResult &Value) {
  W.beginObject();
  field(W, "call_id"sv, Value.CallId);
  field(W, "output"sv, Value.Output);
  field(W, "is_error"sv, Value.IsError);
  W.endObject();
}

void write(JsonWriter &W, const OpaqueBlock &Value) {
  W.beginObject();
  field(W, "kind"sv, Value.Kind);
  field(W, "json"sv, Value.Json);
  W.endObject();
}

void write(JsonWriter &W, const Reasoning &Value) {
  W.beginObject();
  field(W, "summary"sv, Value.Summary);
  W.endObject();
}

void write(JsonWriter &W, const AssistantContent &Value) {
  std::visit(
      [&W](const auto &Content) {
        using T = std::decay_t<decltype(Content)>;
        if constexpr (std::is_same_v<T, TextContent>) {
          write(W, Content);
        } else if constexpr (std::is_same_v<T, Reasoning>) {
          variantCase(W, "reasoning"sv, Content);
        } else if constexpr (std::is_same_v<T, ToolCall>) {
          variantCase(W, "tool-use"sv, Content);
        } else if constexpr (std::is_same_v<T, Attachment>) {
          variantCase(W, "attachment"sv, Content);
        } else if constexpr (std::is_same_v<T, Refusal>) {
          variantCase(W, "refusal"sv, Content.Text);
        } else {
          variantCase(W, "other"sv, Content);
        }
      },
      Value);
}

void write(JsonWriter &W, const Citation &Value) {
  W.beginObject();
  field(W, "url"sv, Value.Url);
  field(W, "title"sv, Value.Title);
  field(W, "cited_text"sv, Value.CitedText);
  field(W, "span"sv, Value.Span);
  W.endObject();
}

void write(JsonWriter &W, const AssistantPart &Value) {
  W.beginObject();
  field(W, "content"sv, Value.Content);
  field(W, "opaque"sv, Value.Opaque);
  field(W, "citations"sv, Value.Citations);
  W.endObject();
}

void write(JsonWriter &W, const AssistantMessage &Value) {
  W.beginObject();
  field(W, "content"sv, Value.Content);
  W.endObject();
}

void write(JsonWriter &W, const UserMessage &Value) {
  W.beginObject();
  field(W, "content"sv, Value.Content);
  field(W, "name"sv, Value.Name);
  W.endObject();
}

void write(JsonWriter &W, const Step &Value) {
  W.beginObject();
  W.key("content"sv);
  std::visit(
      [&W](const auto &Content) {
        using T = std::decay_t<decltype(Content)>;
        if constexpr (std::is_same_v<T, AssistantMessage>) {
          variantCase(W, "assistant"sv, Content);
        } else if constexpr (std::is_same_v<T, ToolMessage>) {
          variantCase(W, "tool"sv, Content.Results);
        } else if constexpr (std::is_same_v<T, UserMessage>) {
          variantCase(W, "user"sv, Content);
        } else if constexpr (std::is_same_v<T, StepError>) {
          variantCase(W, "error"sv, Content.Text);
        } else {
          variantCase(W, "other"sv, Content.Text);
        }
      },
      Value.Content);
  field(W, "seq"sv, Value.Seq);
  W.endObject();
}

void write(JsonWriter &W, const Usage &Value) {
  W.beginObject();
  field(W, "prompt_tokens"sv, Value.PromptTokens);
  field(W, "cached_prompt_tokens"sv, Value.CachedPromptTokens);
  field(W, "cache_write_tokens"sv, Value.CacheWriteTokens);
  field(W, "completion_tokens"sv, Value.CompletionTokens);
  field(W, "reasoning_tokens"sv, Value.ReasoningTokens);
  W.endObject();
}

void write(JsonWriter &W, const RunCounts &Value) {
  W.beginObject();
  field(W, "steps"sv, Value.Steps);
  field(W, "tool_calls"sv, Value.ToolCalls);
  field(W, "usage"sv, Value.Tokens);
  W.endObject();
}

void write(JsonWriter &W, const CompactionInfo &Value) {
  W.beginObject();
  W.key("through"sv).beginObject();
  field(W, "start"sv, Value.Through.Start);
  field(W, "end"sv, Value.Through.End);
  W.endObject();
  field(W, "trigger"sv, nameOf(TriggerNames, Value.Trigger));
  field(W, "kept"sv, Value.Kept);
  field(W, "tokens_before"sv, Value.TokensBefore);
  field(W, "tokens_after"sv, Value.TokensAfter);
  field(W, "seq"sv, Value.Seq);
  W.endObject();
}

void write(JsonWriter &W, const PlanEntry &Value) {
  W.beginObject();
  field(W, "content"sv, Value.Content);
  field(W, "status"sv, nameOf(PlanStatusNames, Value.Status));
  W.endObject();
}

void write(JsonWriter &W, const ReplyPart &Value) {
  std::visit(
      [&W](const auto &Part) {
        using T = std::decay_t<decltype(Part)>;
        if constexpr (std::is_same_v<T, TextContent>) {
          write(W, Part);
        } else if constexpr (std::is_same_v<T, CitedReplyText>) {
          W.beginObject().key("cited-text"sv).beginObject();
          field(W, "text"sv, Part.Text);
          field(W, "citations"sv, Part.Citations);
          W.endObject().endObject();
        } else if constexpr (std::is_same_v<T, Refusal>) {
          variantCase(W, "refusal"sv, Part.Text);
        } else if constexpr (std::is_same_v<T, Attachment>) {
          variantCase(W, "attachment"sv, Part);
        } else if constexpr (std::is_same_v<T, OpaqueBlock>) {
          variantCase(W, "opaque"sv, Part);
        } else {
          variantCase(W, "other"sv, Part.Text);
        }
      },
      Value);
}

void write(JsonWriter &W, const Finish &Value) {
  if (Value.Case == Finish::Kind::Other) {
    variantCase(W, "other"sv, Value.Other);
  } else {
    W.string(nameOf(FinishNames, Value.Case));
  }
}

void write(JsonWriter &W, const ServedModel &Value) {
  W.beginObject();
  field(W, "alias"sv, Value.Alias);
  field(W, "model"sv, Value.Model);
  W.endObject();
}

void write(JsonWriter &W, const RunOutcome &Value) {
  W.beginObject();
  field(W, "reply"sv, Value.Reply);
  field(W, "structured"sv, Value.Structured);
  field(W, "counts"sv, Value.Counts);
  field(W, "finish"sv, Value.End);
  field(W, "model"sv, Value.Model);
  W.endObject();
}

void write(JsonWriter &W, const PartRef &Value) {
  W.beginObject();
  field(W, "message_index"sv, Value.MessageIndex);
  field(W, "part_index"sv, Value.PartIndex);
  field(W, "output_index"sv, Value.OutputIndex);
  W.endObject();
}

void write(JsonWriter &W, const Adaptation &Value) {
  W.beginObject();
  field(W, "location"sv, Value.Location);
  W.key("kind"sv);
  const bool OfPart = Value.Case == Adaptation::Kind::PartSubstituted ||
                      Value.Case == Adaptation::Kind::PartDropped;
  variantCase(W, nameOf(AdaptationNames, Value.Case),
              OfPart ? nameOf(PartKindNames, Value.Part)
                     : nameOf(RequestOptionNames, Value.Option));
  field(W, "detail"sv, Value.Detail);
  W.endObject();
}

void write(JsonWriter &W, const RateLimit &Value) {
  W.beginObject();
  field(W, "retry_after_seconds"sv, Value.RetryAfterSeconds);
  field(W, "detail"sv, Value.Detail);
  W.endObject();
}

void write(JsonWriter &W, const ContextOverflow &Value) {
  W.beginObject();
  field(W, "prompt_tokens"sv, Value.PromptTokens);
  field(W, "context_length"sv, Value.ContextLength);
  field(W, "detail"sv, Value.Detail);
  W.endObject();
}

void write(JsonWriter &W, const Quota &Value) {
  W.beginObject();
  field(W, "top_up_url"sv, Value.TopUpUrl);
  field(W, "detail"sv, Value.Detail);
  W.endObject();
}

void write(JsonWriter &W, const SizeLimit &Value) {
  W.beginObject();
  field(W, "limit"sv, Value.Limit);
  field(W, "what"sv, Value.What);
  W.endObject();
}

void write(JsonWriter &W, const RequestError &Value) {
  using K = RequestError::Kind;
  const auto Name = nameOf(RequestErrorNames, Value.Case);
  switch (Value.Case) {
  case K::Cancelled:
  case K::TimedOut:
    W.string(Name);
    break;
  case K::ContextLengthExceeded:
    variantCase(W, Name, Value.Overflow);
    break;
  case K::Unrepresentable:
    variantCase(W, Name, Value.Adaptations);
    break;
  case K::RateLimited:
  case K::TemporarilyUnavailable:
    variantCase(W, Name, Value.Rate);
    break;
  case K::QuotaExhausted:
    variantCase(W, Name, Value.Account);
    break;
  case K::TooLarge:
    variantCase(W, Name, Value.Size);
    break;
  default:
    variantCase(W, Name, Value.Text);
    break;
  }
}

void write(JsonWriter &W, const GenerationError &Value) {
  using K = GenerationError::Kind;
  const auto Name = nameOf(GenerationErrorNames, Value.Case);
  switch (Value.Case) {
  case K::Cancelled:
  case K::TimedOut:
    W.string(Name);
    break;
  case K::RateLimited:
  case K::TemporarilyUnavailable:
    variantCase(W, Name, Value.Rate);
    break;
  case K::ContextLengthExceeded:
    variantCase(W, Name, Value.Overflow);
    break;
  default:
    variantCase(W, Name, Value.Text);
    break;
  }
}

void write(JsonWriter &W, const RunError &Value) {
  using K = RunError::Kind;
  const auto Name = nameOf(RunErrorNames, Value.Case);
  switch (Value.Case) {
  case K::Cancelled:
  case K::Superseded:
    W.string(Name);
    break;
  case K::ModelRefused:
    variantCase(W, Name, Value.Refused);
    break;
  case K::ModelFailed:
    variantCase(W, Name, Value.Failure);
    break;
  default:
    variantCase(W, Name, Value.Text);
    break;
  }
}

void write(JsonWriter &W, const StartError &Value) {
  const auto Name = nameOf(StartErrorNames, Value.Case);
  if (Value.Case == StartError::Kind::Busy ||
      Value.Case == StartError::Kind::Duplicate) {
    W.string(Name);
  } else {
    variantCase(W, Name, Value.Text);
  }
}

template <typename T> void write(JsonWriter &W, const std::optional<T> &Value) {
  if (Value) {
    write(W, *Value);
  } else {
    W.null();
  }
}

template <typename T> void write(JsonWriter &W, const std::vector<T> &Value) {
  W.beginArray();
  for (const auto &Item : Value) {
    write(W, Item);
  }
  W.endArray();
}

template <typename T>
std::string typedLine(std::string_view Type, const T &Data) {
  JsonWriter W;
  W.beginObject();
  field(W, "type"sv, Type);
  field(W, "data"sv, Data);
  W.endObject();
  return W.take();
}

// Makes one terminal line of at most Limit characters.
std::string oneLine(std::string_view Text, size_t Limit = std::string::npos) {
  std::string Result = sanitize(Text);
  std::replace(Result.begin(), Result.end(), '\n', ' ');
  std::replace(Result.begin(), Result.end(), '\t', ' ');
  size_t Count = 0;
  for (size_t I = 0; I < Result.size(); ++I) {
    if ((static_cast<uint8_t>(Result[I]) & 0xC0) != 0x80 && Count++ == Limit) {
      Result.resize(I);
      break;
    }
  }
  return Result;
}

std::string tokens(const std::optional<uint32_t> &Value) {
  return Value ? fmt::format("{}"sv, *Value) : std::string("?");
}

std::string_view detailOf(const RequestError &Error) {
  using K = RequestError::Kind;
  switch (Error.Case) {
  case K::ContextLengthExceeded:
    return Error.Overflow.Detail;
  case K::Unrepresentable:
    return Error.Adaptations.empty()
               ? std::string_view()
               : std::string_view(Error.Adaptations.front().Detail);
  case K::RateLimited:
  case K::TemporarilyUnavailable:
    return Error.Rate.Detail;
  case K::QuotaExhausted:
    return Error.Account.Detail;
  case K::TooLarge:
    return Error.Size.What;
  default:
    return Error.Text;
  }
}

std::string_view detailOf(const GenerationError &Error) {
  using K = GenerationError::Kind;
  switch (Error.Case) {
  case K::RateLimited:
  case K::TemporarilyUnavailable:
    return Error.Rate.Detail;
  case K::ContextLengthExceeded:
    return Error.Overflow.Detail;
  default:
    return Error.Text;
  }
}

void append(std::string &Line, std::string_view Detail) {
  if (!Detail.empty()) {
    Line += ": "sv;
    Line += Detail;
  }
}

} // namespace

std::string eventJson(const RunEvent &Event) {
  using K = RunEvent::Kind;
  const auto Type = nameOf(EventNames, Event.Case);
  switch (Event.Case) {
  case K::StepDone:
    return typedLine(Type, Event.StepValue);
  case K::Counts:
    return typedLine(Type, Event.CountsValue);
  case K::Compacted:
    return typedLine(Type, Event.Compaction);
  case K::Plan:
    return typedLine(Type, Event.Entries);
  default:
    return typedLine(Type, Event.Text);
  }
}

std::string outcomeJson(const cxx20::expected<RunOutcome, RunError> &Outcome) {
  if (Outcome) {
    return typedLine("outcome"sv, *Outcome);
  }
  return typedLine("error"sv, Outcome.error());
}

std::string_view finishName(Finish::Kind Case) noexcept {
  return nameOf(FinishNames, Case);
}

std::string runErrorText(const RunError &Error) {
  std::string Line(nameOf(RunErrorNames, Error.Case));
  if (Error.Case == RunError::Kind::ModelRefused) {
    append(Line, nameOf(RequestErrorNames, Error.Refused.Case));
    append(Line, oneLine(detailOf(Error.Refused)));
  } else if (Error.Case == RunError::Kind::ModelFailed) {
    append(Line, nameOf(GenerationErrorNames, Error.Failure.Case));
    append(Line, oneLine(detailOf(Error.Failure)));
  } else {
    append(Line, oneLine(Error.Text));
  }
  return Line;
}

void EventPrinter::jsonLine(std::string_view Line) {
  // JSON escapes C0 controls; sanitize drops the raw DEL and C1 ones.
  std::string Text = Options.Terminal ? sanitize(Line) : std::string(Line);
  Text += '\n';
  std::fwrite(Text.data(), 1, Text.size(), Out);
  std::fflush(Out);
}

bool EventPrinter::sameFile(std::FILE *A, std::FILE *B) noexcept {
  struct stat StatA{};
  struct stat StatB{};
  if (A == nullptr || B == nullptr || ::fstat(::fileno(A), &StatA) != 0 ||
      ::fstat(::fileno(B), &StatB) != 0) {
    return A == B;
  }
  return StatA.st_dev == StatB.st_dev && StatA.st_ino == StatB.st_ino;
}

void EventPrinter::streamText(std::FILE *Stream, std::string_view Text,
                              bool &MidLine) {
  if (Text.empty()) {
    return;
  }
  std::fwrite(Text.data(), 1, Text.size(), Stream);
  std::fflush(Stream);
  MidLine = Text.back() != '\n';
}

void EventPrinter::flushHeld() {
  for (const auto &Line : Held) {
    streamText(Err, Line, ErrMidLine);
    streamText(Err, "\n"sv, ErrMidLine);
  }
  Held.clear();
}

void EventPrinter::endLines() {
  if (OutMidLine) {
    streamText(Out, "\n"sv, OutMidLine);
  }
  if (ErrMidLine) {
    streamText(Err, "\n"sv, ErrMidLine);
  }
  flushHeld();
}

void EventPrinter::statusLine(std::string_view Line) {
  if (!Options.Terminal && Shared && OutMidLine) {
    Held.emplace_back(Line);
    return;
  }
  if (Options.Terminal || Shared) {
    endLines();
  } else if (ErrMidLine) {
    streamText(Err, "\n"sv, ErrMidLine);
  }
  streamText(Err, Line, ErrMidLine);
  streamText(Err, "\n"sv, ErrMidLine);
}

void EventPrinter::step(const Step &Value) {
  if (const auto *Message = std::get_if<AssistantMessage>(&Value.Content)) {
    for (const auto &Part : Message->Content) {
      if (const auto *Call = std::get_if<ToolCall>(&Part.Content)) {
        statusLine(
            "tool call "s +
            oneLine(Call->Name + ' ' + Call->Arguments.Value, LineLimit));
      }
    }
  } else if (const auto *Tool = std::get_if<ToolMessage>(&Value.Content)) {
    for (const auto &Result : Tool->Results) {
      std::string Line = Result.CallId + ": ";
      for (const auto &Output : Result.Output) {
        if (const auto *Text = std::get_if<TextContent>(&Output)) {
          Line += Text->Text;
          break;
        }
      }
      statusLine("tool "s + oneLine(Line, LineLimit));
    }
  } else if (const auto *Error = std::get_if<StepError>(&Value.Content)) {
    statusLine("step error: "s + oneLine(Error->Text, LineLimit));
  }
}

void EventPrinter::event(const RunEvent &Event) {
  if (Options.Json) {
    jsonLine(eventJson(Event));
    return;
  }
  using K = RunEvent::Kind;
  switch (Event.Case) {
  case K::TextDelta: {
    if (ErrMidLine) {
      streamText(Err, "\n"sv, ErrMidLine);
    }
    SawText = SawText || !Event.Text.empty();
    const std::string Text =
        Options.Terminal ? sanitize(Event.Text) : Event.Text;
    const size_t LineEnd = Text.rfind('\n');
    if (Held.empty() || LineEnd == std::string::npos) {
      streamText(Out, Text, OutMidLine);
    } else {
      streamText(Out, std::string_view(Text).substr(0, LineEnd + 1),
                 OutMidLine);
      flushHeld();
      streamText(Out, std::string_view(Text).substr(LineEnd + 1), OutMidLine);
    }
    break;
  }
  case K::ReasoningDelta:
    if (!Options.ShowReasoning) {
      ++HiddenReasoning;
      break;
    }
    if (OutMidLine) {
      streamText(Out, "\n"sv, OutMidLine);
    }
    streamText(Err, sanitize(Event.Text), ErrMidLine);
    break;
  case K::StepDone:
    step(Event.StepValue);
    break;
  case K::Counts: {
    const auto &Counts = Event.CountsValue;
    statusLine(fmt::format("counts: {} steps, {} tool calls, {} prompt tokens, "
                           "{} completion tokens"sv,
                           Counts.Steps, Counts.ToolCalls,
                           tokens(Counts.Tokens.PromptTokens),
                           tokens(Counts.Tokens.CompletionTokens)));
    break;
  }
  case K::Compacted:
    statusLine(fmt::format("compacted: entries {}-{}, {} messages kept"sv,
                           Event.Compaction.Through.Start,
                           Event.Compaction.Through.End,
                           Event.Compaction.Kept));
    break;
  case K::Plan: {
    size_t Completed = 0;
    std::string Current;
    for (const auto &Entry : Event.Entries) {
      if (Entry.Status == PlanStatus::Completed) {
        ++Completed;
      } else if (Entry.Status == PlanStatus::InProgress && Current.empty()) {
        Current = ", in progress: " + oneLine(Entry.Content, LineLimit);
      }
    }
    statusLine(fmt::format("plan: {}/{} completed{}"sv, Completed,
                           Event.Entries.size(), Current));
    break;
  }
  case K::Other:
    break;
  }
}

void EventPrinter::outcome(const RunOutcome &Outcome) {
  if (Options.Json) {
    jsonLine(typedLine("outcome"sv, Outcome));
    return;
  }
  if (!SawText) {
    std::string Reply;
    for (const auto &Part : Outcome.Reply) {
      if (const auto *Text = std::get_if<TextContent>(&Part)) {
        Reply += Text->Text;
      } else if (const auto *Cited = std::get_if<CitedReplyText>(&Part)) {
        Reply += Cited->Text;
      } else if (const auto *Declined = std::get_if<Refusal>(&Part)) {
        Reply += Declined->Text;
      }
    }
    streamText(Out, Options.Terminal ? sanitize(Reply) : Reply, OutMidLine);
  }
  std::string Line = "finish: "s;
  Line += nameOf(FinishNames, Outcome.End.Case);
  append(Line, nameOf(FinishNotes, Outcome.End.Case));
  if (Outcome.End.Case == Finish::Kind::Other) {
    append(Line, oneLine(Outcome.End.Other));
  }
  if (HiddenReasoning != 0) {
    Line += fmt::format(" ({} reasoning delta{} not shown)"sv, HiddenReasoning,
                        HiddenReasoning == 1 ? ""sv : "s"sv);
  }
  endLines();
  statusLine(Line);
  finishRun();
}

void EventPrinter::error(const RunError &Error) {
  if (Options.Json) {
    jsonLine(typedLine("error"sv, Error));
    return;
  }
  endLines();
  statusLine("error: "s + runErrorText(Error));
  finishRun();
}

void EventPrinter::startError(const StartError &Error) {
  if (Options.Json) {
    jsonLine(typedLine("start-error"sv, Error));
    return;
  }
  std::string Line = "start error: "s;
  Line += nameOf(StartErrorNames, Error.Case);
  append(Line, oneLine(Error.Text));
  endLines();
  statusLine(Line);
  finishRun();
}

void EventPrinter::endRun() {
  endLines();
  finishRun();
}

void EventPrinter::droppedOutcome() {
  if (Options.Json) {
    jsonLine(typedLine("error"sv, "the agent dropped the outcome"sv));
  }
  endRun();
}

void EventPrinter::finishRun() {
  SawText = false;
  HiddenReasoning = 0;
}

} // namespace Agent
} // namespace WasmEdge
