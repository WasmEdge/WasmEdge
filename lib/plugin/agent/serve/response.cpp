// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "serve/response.h"
#include "core/json.h"
#include "core/jsonread.h"
#include "core/text.h"
#include "driver/engine.h"
#include "driver/printer.h"

#include <algorithm>
#include <fmt/format.h>
#include <variant>

namespace WasmEdge {
namespace Agent {

using namespace std::literals;

namespace {

constexpr std::string_view InProgress = "in_progress"sv;
constexpr std::string_view Completed = "completed"sv;
constexpr std::string_view Incomplete = "incomplete"sv;
constexpr std::string_view Failed = "failed"sv;
constexpr std::string_view Cancelled = "cancelled"sv;
constexpr std::string_view Commentary = "commentary"sv;
constexpr std::string_view FinalAnswer = "final_answer"sv;
constexpr std::string_view OutputRejected = "output_rejected"sv;

std::string newId(std::string_view Prefix) {
  std::string Hex = newRunId();
  Hex.erase(std::remove(Hex.begin(), Hex.end(), '-'), Hex.end());
  return std::string(Prefix) + Hex;
}

/// The number of characters before each byte offset, also before the end.
std::vector<size_t> charOffsets(std::string_view Text) {
  std::vector<size_t> Offsets;
  Offsets.reserve(Text.size() + 1);
  size_t Count = 0;
  for (const char C : Text) {
    Offsets.push_back(Count);
    if (startsChar(C)) {
      ++Count;
    }
  }
  Offsets.push_back(Count);
  return Offsets;
}

/// Empty for a run that completed.
std::string_view incompleteReason(Finish::Kind Case) noexcept {
  using K = Finish::Kind;
  switch (Case) {
  case K::Done:
  case K::InputRequired:
  case K::Refusal:
    return {};
  case K::MaxSteps:
    return "max_steps"sv;
  case K::MaxTotalTokens:
    return "max_output_tokens"sv;
  case K::MaxDuration:
    return "max_duration"sv;
  case K::ContentFilter:
    return "content_filter"sv;
  case K::Other:
    break;
  }
  return "other"sv;
}

template <typename K>
std::string_view modelCode(K Case, std::string_view Default) noexcept {
  switch (Case) {
  case K::RateLimited:
    return "rate_limit_exceeded"sv;
  case K::ContextLengthExceeded:
    return "context_length_exceeded"sv;
  default:
    return Default;
  }
}

std::string_view errorCode(const RunError &Error) noexcept {
  using K = RunError::Kind;
  switch (Error.Case) {
  case K::NoModel:
    return "no_model"sv;
  case K::ModelRefused:
    return modelCode(Error.Refused.Case, "model_refused"sv);
  case K::ModelFailed:
    return modelCode(Error.Failure.Case, "model_failed"sv);
  case K::NotRecorded:
    return "not_recorded"sv;
  case K::Superseded:
    return "superseded"sv;
  case K::OutputRejected:
    return OutputRejected;
  case K::Cancelled:
  case K::Failed:
  case K::Other:
    break;
  }
  return "agent_failed"sv;
}

void writeUsage(JsonWriter &W, const Usage &Tokens) {
  if (!Tokens.PromptTokens && !Tokens.CachedPromptTokens &&
      !Tokens.CacheWriteTokens && !Tokens.CompletionTokens &&
      !Tokens.ReasoningTokens) {
    W.null();
    return;
  }
  const uint64_t Input = Tokens.PromptTokens.value_or(0);
  const uint64_t Output = Tokens.CompletionTokens.value_or(0);
  W.beginObject().key("input_tokens"sv).number(Input);
  W.key("input_tokens_details"sv)
      .beginObject()
      .key("cached_tokens"sv)
      .number(uint64_t{Tokens.CachedPromptTokens.value_or(0)})
      .key("cache_write_tokens"sv)
      .number(uint64_t{Tokens.CacheWriteTokens.value_or(0)})
      .endObject();
  W.key("output_tokens"sv).number(Output);
  W.key("output_tokens_details"sv)
      .beginObject()
      .key("reasoning_tokens"sv)
      .number(uint64_t{Tokens.ReasoningTokens.value_or(0)})
      .endObject();
  W.key("total_tokens"sv).number(Input + Output).endObject();
}

void writeFormat(JsonWriter &W, const std::optional<SchemaFormat> &Format) {
  W.beginObject().key("type"sv);
  if (!Format) {
    W.string("text"sv).endObject();
    return;
  }
  W.string("json_schema"sv).key("name"sv).string(Format->Name);
  W.key("schema"sv).raw(Format->Schema);
  if (Format->Description) {
    W.key("description"sv).string(*Format->Description);
  }
  if (Format->Strict) {
    W.key("strict"sv).boolean(*Format->Strict);
  }
  W.endObject();
}

} // namespace

std::string newResponseId() { return newId("resp_"sv); }

void ResponseBuilder::Content::addText(std::string_view Part,
                                       const std::vector<Citation> &Sources) {
  if (std::any_of(Sources.begin(), Sources.end(),
                  [](const Citation &C) { return C.Url.has_value(); })) {
    const auto Offsets = charOffsets(Part);
    for (const auto &Source : Sources) {
      if (!Source.Url) {
        continue;
      }
      size_t Start = 0;
      size_t End = Part.size();
      if (Source.Span && Source.Span->first <= Source.Span->second &&
          Source.Span->second <= Part.size()) {
        Start = Source.Span->first;
        End = Source.Span->second;
      }
      Citations.push_back({*Source.Url, Source.Title.value_or(""),
                           Chars + Offsets[Start], Chars + Offsets[End]});
    }
  }
  Text += Part;
  Chars += countChars(Part);
}

ResponseBuilder::Content
ResponseBuilder::contentOf(const AssistantMessage &Step) {
  Content Body;
  for (const auto &Part : Step.Content) {
    if (const auto *Text = std::get_if<TextContent>(&Part.Content)) {
      Body.addText(Text->Text, Part.Citations);
    } else if (const auto *Declined = std::get_if<Refusal>(&Part.Content)) {
      Body.Refusal += Declined->Text;
    }
  }
  return Body;
}

ResponseBuilder::Content
ResponseBuilder::contentOf(const std::vector<ReplyPart> &Reply) {
  Content Body;
  for (const auto &Part : Reply) {
    if (const auto *Text = std::get_if<TextContent>(&Part)) {
      Body.addText(Text->Text, {});
    } else if (const auto *Cited = std::get_if<CitedReplyText>(&Part)) {
      Body.addText(Cited->Text, Cited->Citations);
    } else if (const auto *Declined = std::get_if<Refusal>(&Part)) {
      Body.Refusal += Declined->Text;
    }
  }
  return Body;
}

void ResponseBuilder::writeText(JsonWriter &W, const Content &Body) {
  W.beginObject().key("type"sv).string("output_text"sv);
  W.key("text"sv).string(Body.Text);
  W.key("annotations"sv).beginArray();
  for (const auto &Source : Body.Citations) {
    W.beginObject().key("type"sv).string("url_citation"sv);
    W.key("start_index"sv).number(uint64_t{Source.Start});
    W.key("end_index"sv).number(uint64_t{Source.End});
    W.key("url"sv).string(Source.Url);
    W.key("title"sv).string(Source.Title).endObject();
  }
  W.endArray().key("logprobs"sv).beginArray().endArray().endObject();
}

void ResponseBuilder::writeRefusal(JsonWriter &W, std::string_view Text) {
  W.beginObject().key("type"sv).string("refusal"sv);
  W.key("refusal"sv).string(Text).endObject();
}

void ResponseBuilder::writeMessage(JsonWriter &W, const Message &Item) {
  W.beginObject().key("id"sv).string(Item.Id);
  W.key("type"sv).string("message"sv);
  W.key("status"sv).string(Item.Status);
  W.key("role"sv).string("assistant"sv);
  if (!Item.Phase.empty()) {
    W.key("phase"sv).string(Item.Phase);
  }
  W.key("content"sv).beginArray();
  if (Item.HasText) {
    writeText(W, Item.Body);
  }
  if (!Item.Body.Refusal.empty()) {
    writeRefusal(W, Item.Body.Refusal);
  }
  W.endArray().endObject();
}

void ResponseBuilder::writeObject(JsonWriter &W) const {
  W.beginObject().key("id"sv).string(Meta.Id);
  W.key("object"sv).string("response"sv);
  W.key("created_at"sv).number(Meta.CreatedAt);
  W.key("status"sv).string(Status);
  W.key("model"sv).string(Meta.Model);
  W.key("output"sv).beginArray();
  for (const auto &Item : Output) {
    writeMessage(W, Item);
  }
  W.endArray().key("error"sv);
  if (ErrorCode.empty()) {
    W.null();
  } else {
    W.beginObject().key("code"sv).string(ErrorCode);
    W.key("message"sv).string(ErrorMessage).endObject();
  }
  W.key("incomplete_details"sv);
  if (IncompleteReason.empty()) {
    W.null();
  } else {
    W.beginObject().key("reason"sv).string(IncompleteReason).endObject();
  }
  W.key("instructions"sv).null();
  W.key("metadata"sv).beginObject();
  for (const auto &[Key, Value] : Meta.Metadata) {
    W.key(Key).string(Value);
  }
  W.endObject().key("usage"sv);
  writeUsage(W, Tokens);
  W.key("parallel_tool_calls"sv).boolean(true);
  W.key("tool_choice"sv).string("auto"sv);
  W.key("tools"sv).beginArray().endArray();
  W.key("temperature"sv).null();
  W.key("top_p"sv).null();
  W.key("previous_response_id"sv).null();
  W.key("text"sv).beginObject().key("format"sv);
  writeFormat(W, Meta.Format);
  W.endObject().endObject();
}

template <typename T>
void ResponseBuilder::send(std::string_view Type, const T &Fields) {
  if (!Out) {
    return;
  }
  JsonWriter W;
  W.beginObject().key("type"sv).string(Type);
  W.key("sequence_number"sv).number(Sequence++);
  Fields(W);
  W.endObject();
  Out(fmt::format("event: {}\ndata: {}\n\n"sv, Type, W.take()));
}

template <typename T>
void ResponseBuilder::sendPart(std::string_view Type, size_t Index,
                               const T &Fields) {
  send(Type, [&](JsonWriter &W) {
    W.key("item_id"sv).string(Output.back().Id);
    W.key("output_index"sv).number(uint64_t{Output.size() - 1});
    W.key("content_index"sv).number(uint64_t{Index});
    Fields(W);
  });
}

void ResponseBuilder::sendDelta(std::string_view Text) {
  sendPart("response.output_text.delta"sv, 0, [&](JsonWriter &W) {
    W.key("delta"sv).string(Text);
    W.key("logprobs"sv).beginArray().endArray();
  });
}

void ResponseBuilder::sendResponse(std::string_view Type) {
  send(Type, [this](JsonWriter &W) {
    W.key("response"sv);
    writeObject(W);
  });
}

void ResponseBuilder::openMessage() {
  Message Item;
  Item.Id = newId("msg_"sv);
  Item.Status = InProgress;
  Output.push_back(std::move(Item));
  Open = true;
  send("response.output_item.added"sv, [this](JsonWriter &W) {
    W.key("output_index"sv).number(uint64_t{Output.size() - 1});
    W.key("item"sv);
    writeMessage(W, Output.back());
  });
}

void ResponseBuilder::openText() {
  Output.back().HasText = true;
  sendPart("response.content_part.added"sv, 0, [](JsonWriter &W) {
    W.key("part"sv);
    writeText(W, {});
  });
}

void ResponseBuilder::finishMessage(Content Body, std::string_view NewStatus,
                                    std::string_view Phase) {
  if (!Open) {
    openMessage();
  }
  Message &Item = Output.back();
  if (!Item.HasText && !Body.Text.empty()) {
    openText();
    sendDelta(Body.Text);
  }
  Item.Body = std::move(Body);
  if (Item.HasText) {
    sendPart("response.output_text.done"sv, 0, [&](JsonWriter &W) {
      W.key("text"sv).string(Item.Body.Text);
      W.key("logprobs"sv).beginArray().endArray();
    });
    sendPart("response.content_part.done"sv, 0, [&](JsonWriter &W) {
      W.key("part"sv);
      writeText(W, Item.Body);
    });
  }
  if (const std::string &Text = Item.Body.Refusal; !Text.empty()) {
    const size_t Index = Item.HasText ? 1 : 0;
    const auto SendPart = [&](std::string_view Type, std::string_view Value) {
      sendPart(Type, Index, [&](JsonWriter &W) {
        W.key("part"sv);
        writeRefusal(W, Value);
      });
    };
    SendPart("response.content_part.added"sv, {});
    sendPart("response.refusal.delta"sv, Index,
             [&](JsonWriter &W) { W.key("delta"sv).string(Text); });
    sendPart("response.refusal.done"sv, Index,
             [&](JsonWriter &W) { W.key("refusal"sv).string(Text); });
    SendPart("response.content_part.done"sv, Text);
  }
  Item.Status = NewStatus;
  Item.Phase = Phase;
  Open = false;
  send("response.output_item.done"sv, [&](JsonWriter &W) {
    W.key("output_index"sv).number(uint64_t{Output.size() - 1});
    W.key("item"sv);
    writeMessage(W, Item);
  });
}

ResponseBuilder::ResponseBuilder(ResponseMeta M, Emit O)
    : Meta(std::move(M)), Out(std::move(O)), Status(InProgress) {}

void ResponseBuilder::accepted() {
  sendResponse("response.created"sv);
  sendResponse("response.in_progress"sv);
}

void ResponseBuilder::event(const RunEvent &Event) {
  if (Ended) {
    return;
  }
  using K = RunEvent::Kind;
  if (Event.Case == K::Counts) {
    Tokens = Event.CountsValue.Tokens;
  } else if (Meta.Format) {
    // Only the reply of the outcome is sent.
    return;
  } else if (Event.Case == K::TextDelta && !Event.Text.empty()) {
    if (!Open) {
      openMessage();
      openText();
    }
    Output.back().Body.Text += Event.Text;
    sendDelta(Event.Text);
  } else if (Event.Case == K::StepDone) {
    if (const auto *Message =
            std::get_if<AssistantMessage>(&Event.StepValue.Content)) {
      step(*Message);
    }
  }
}

void ResponseBuilder::step(const AssistantMessage &Step) {
  Content Body = contentOf(Step);
  if (!Open && Body.empty()) {
    return;
  }
  const bool CallsTools = std::any_of(
      Step.Content.begin(), Step.Content.end(), [](const AssistantPart &Part) {
        return std::holds_alternative<ToolCall>(Part.Content);
      });
  finishMessage(std::move(Body), Completed,
                CallsTools ? Commentary : FinalAnswer);
}

void ResponseBuilder::outcome(const RunOutcome &Outcome) {
  if (Ended) {
    return;
  }
  Content Reply = contentOf(Outcome.Reply);
  const bool HasJson = Meta.Format && Outcome.Structured &&
                       JsonDoc::parse(*Outcome.Structured).has_value();
  if (HasJson && Reply.Refusal.empty()) {
    // The client parses the whole text as JSON.
    Reply = {};
    Reply.Text = *Outcome.Structured;
  }
  if (Open && Reply.empty()) {
    Reply = std::move(Output.back().Body);
  }
  if (Open || (!Reply.empty() &&
               (Output.empty() || Output.back().Body.Text != Reply.Text ||
                Output.back().Body.Refusal != Reply.Refusal))) {
    finishMessage(std::move(Reply), Completed, FinalAnswer);
  }
  Tokens = Outcome.Counts.Tokens;
  if (Outcome.Model && !Outcome.Model->Model.empty()) {
    Meta.Model = Outcome.Model->Model;
  }
  if (Meta.Format && !HasJson && Outcome.End.Case == Finish::Kind::Done) {
    end(Failed, OutputRejected, "the reply of the agent is not JSON"sv);
    return;
  }
  IncompleteReason = incompleteReason(Outcome.End.Case);
  end(IncompleteReason.empty() ? Completed : Incomplete, {}, {});
}

void ResponseBuilder::failed(std::string_view Code, std::string_view Message) {
  end(Failed, Code, Message);
}

void ResponseBuilder::error(const RunError &Error) {
  end(Failed, errorCode(Error), runErrorText(Error));
}

void ResponseBuilder::cancelled() {
  end(Cancelled, Cancelled, "the run was stopped"sv);
}

void ResponseBuilder::end(std::string_view NewStatus, std::string_view Code,
                          std::string_view Message) {
  if (Ended) {
    return;
  }
  if (Open) {
    finishMessage(std::move(Output.back().Body), Incomplete, {});
  }
  Ended = true;
  Status = NewStatus;
  ErrorCode = Code;
  ErrorMessage = Message;
  sendResponse(Status == Completed    ? "response.completed"sv
               : Status == Incomplete ? "response.incomplete"sv
                                      : "response.failed"sv);
}

std::string ResponseBuilder::object() const {
  JsonWriter W;
  writeObject(W);
  return W.take();
}

} // namespace Agent
} // namespace WasmEdge
