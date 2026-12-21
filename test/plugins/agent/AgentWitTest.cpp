// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "ast/component/type.h"
#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "core/inference.h"
#include "core/run.h"
#include "core/session.h"
#include "core/tooltypes.h"
#include "runtime/component/wit.h"
#include "wit/lines.h"
#include "wit/types.h"

#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace WasmEdge {
namespace Agent {

#define AGENT_EQ(T, ...)                                                       \
  [[maybe_unused]] static bool operator==(const T &A, const T &B) {            \
    auto Tie = [](const T &X) { return std::tie(__VA_ARGS__); };               \
    return Tie(A) == Tie(B);                                                   \
  }

AGENT_EQ(TextContent, X.Text)
AGENT_EQ(ReasoningText, X.Text)
AGENT_EQ(Attachment, X.MediaType, X.Kind, X.Bytes, X.Ref, X.DisplayName)
AGENT_EQ(ToolArguments, X.IsText, X.Value)
AGENT_EQ(ToolCall, X.Id, X.Name, X.Arguments)
AGENT_EQ(ToolResult, X.CallId, X.Output, X.IsError)
AGENT_EQ(OpaqueBlock, X.Kind, X.Json)
AGENT_EQ(Reasoning, X.Summary)
AGENT_EQ(Refusal, X.Text)
AGENT_EQ(Citation, X.Url, X.Title, X.CitedText, X.Span)
AGENT_EQ(AssistantPart, X.Content, X.Opaque, X.Citations)
AGENT_EQ(SystemMessage, X.Text)
AGENT_EQ(UserMessage, X.Content, X.Name)
AGENT_EQ(AssistantMessage, X.Content)
AGENT_EQ(ToolMessage, X.Results)
AGENT_EQ(PartRef, X.MessageIndex, X.PartIndex, X.OutputIndex)
AGENT_EQ(Adaptation, X.Case, X.Part, X.Option, X.Location, X.Detail,
         X.Unavoidable)
AGENT_EQ(Grammar, X.Kind, X.Definition)
AGENT_EQ(ToolDef, X.Name, X.Title, X.Description, X.Input, X.Schema, X.Rules,
         X.OutputSchema)
AGENT_EQ(ToolChoice, X.Case, X.Name)
AGENT_EQ(ThinkingMode, X.Case, X.Budget)
AGENT_EQ(ResponseFormat2, X.Case, X.Schema)
AGENT_EQ(RequestMeta, X.TraceParent, X.DeadlineMs, X.CacheKey, X.CachePoints,
         X.Labels)
AGENT_EQ(ChatOptions, X.MaxTokens, X.Temperature, X.TopK, X.TopP, X.MinP,
         X.FrequencyPenalty, X.PresencePenalty, X.RepeatPenalty, X.PenaltyLastN,
         X.LogitBias, X.Seed, X.Stop, X.Format, X.Tools, X.Choice,
         X.ParallelToolCalls, X.Thinking, X.Effort, X.Meta,
         X.RefuseUnrepresentable)
AGENT_EQ(FinishReason, X.Case, X.Other)
AGENT_EQ(Usage, X.PromptTokens, X.CachedPromptTokens, X.CacheWriteTokens,
         X.CompletionTokens, X.ReasoningTokens)
AGENT_EQ(Completion, X.Finish, X.Tokens, X.Message, X.Adaptations, X.Model)
AGENT_EQ(ToolCallDelta, X.Index, X.Id, X.Name, X.ArgumentsDelta)
AGENT_EQ(Chunk, X.Delta, X.Adaptations, X.Finish, X.Tokens)
AGENT_EQ(RateLimit, X.RetryAfterSeconds, X.Detail)
AGENT_EQ(ContextOverflow, X.PromptTokens, X.ContextLength, X.Detail)
AGENT_EQ(Quota, X.TopUpUrl, X.Detail)
AGENT_EQ(SizeLimit, X.Limit, X.What)
AGENT_EQ(RequestError, X.Case, X.Text, X.Rate, X.Overflow, X.Account, X.Size,
         X.Adaptations)
AGENT_EQ(GenerationError, X.Case, X.Text, X.Rate, X.Overflow)
AGENT_EQ(ModelDescription, X.Model, X.Chat, X.Embeddings, X.ContextLength,
         X.MaxOutputTokens, X.Tools, X.Reasoning, X.Accepts, X.ResponseFormats,
         X.SupportedOptions)
AGENT_EQ(OpenError, X.Case, X.Text, X.Size)
AGENT_EQ(SessionEntry, X.Seq, X.Author, X.AtMs, X.Kind, X.Data)
AGENT_EQ(NewEntry, X.Kind, X.Data)
AGENT_EQ(SessionState, X.Value, X.Version, X.Through)
AGENT_EQ(Snapshot, X.State, X.End)
AGENT_EQ(StateCondition, X.Version)
AGENT_EQ(CommitOptions, X.RequireState, X.RequireEnd, X.CommitId)
AGENT_EQ(Committed, X.End, X.Version)
AGENT_EQ(SessionError, X.Code, X.Message, X.Scope, X.Limit, X.Index)
AGENT_EQ(RunOptions, X.RunId, X.Instructions, X.Schema, X.MaxSteps,
         X.MaxTotalTokens, X.MaxDurationNs, X.Effort, X.TraceParent)
AGENT_EQ(StepError, X.Text)
AGENT_EQ(StepOther, X.Text)
AGENT_EQ(Step, X.Content, X.Seq)
AGENT_EQ(RunCounts, X.Steps, X.ToolCalls, X.Tokens)
AGENT_EQ(SeqRange, X.Start, X.End)
AGENT_EQ(CompactionInfo, X.Through, X.Trigger, X.Kept, X.TokensBefore,
         X.TokensAfter, X.Seq)
AGENT_EQ(PlanEntry, X.Content, X.Status)
AGENT_EQ(RunEvent, X.Case, X.Text, X.StepValue, X.CountsValue, X.Compaction,
         X.Entries)
AGENT_EQ(CitedReplyText, X.Text, X.Citations)
AGENT_EQ(Finish, X.Case, X.Other)
AGENT_EQ(ServedModel, X.Alias, X.Model)
AGENT_EQ(RunOutcome, X.Reply, X.Structured, X.Counts, X.End, X.Model)
AGENT_EQ(StartError, X.Case, X.Text)
AGENT_EQ(RunError, X.Case, X.Text, X.Refused, X.Failure)
AGENT_EQ(ToolAnnotations, X.ReadOnly, X.Destructive, X.Idempotent, X.OpenWorld)
AGENT_EQ(SemverVersion, X.Major, X.Minor, X.Patch, X.Pre, X.Build)
AGENT_EQ(ToolVersion, X.Case, X.Semver, X.Text)
AGENT_EQ(OfferedTool, X.Def, X.Annotations, X.Version)
AGENT_EQ(ToolResponse, X.Output, X.Structured, X.IsError)
AGENT_EQ(DispatchError, X.Case, X.Text)
AGENT_EQ(OutcomeError, X.Case, X.Text)
AGENT_EQ(CallError, X.Dispatched, X.NotDispatched, X.Unknown)
AGENT_EQ(ListError, X.Case, X.Text)
AGENT_EQ(ChatOptionsOf<Line04>, X.Value)
AGENT_EQ(ChatOptionsOf<Line05>, X.Value)
AGENT_EQ(RunOptionsOf<Line04>, X.Value)
AGENT_EQ(RunOptionsOf<Line05>, X.Value)

#undef AGENT_EQ

} // namespace Agent
} // namespace WasmEdge

namespace {

using namespace WasmEdge;
using namespace WasmEdge::Agent;
using WasmEdge::Runtime::Component::TypeMinter;
using WasmEdge::Runtime::Component::Wit;

TypeMinter recordInto(std::vector<AST::Component::DefType> &Types) {
  return TypeMinter([&Types](AST::Component::DefType &&Ty) {
    Types.push_back(std::move(Ty));
    return static_cast<uint32_t>(Types.size() - 1);
  });
}

bool fitsPrim(ComponentTypeCode Code, const ComponentValVariant &Val) {
  switch (Code) {
  case ComponentTypeCode::Bool:
    return std::holds_alternative<bool>(Val);
  case ComponentTypeCode::U8:
    return std::holds_alternative<uint8_t>(Val);
  case ComponentTypeCode::U32:
    return std::holds_alternative<uint32_t>(Val);
  case ComponentTypeCode::U64:
    return std::holds_alternative<uint64_t>(Val);
  case ComponentTypeCode::F32:
    return std::holds_alternative<float>(Val);
  case ComponentTypeCode::String:
    return std::holds_alternative<std::string>(Val);
  default:
    return false;
  }
}

// True when the value has the shape of the type the minter recorded.
bool fits(const std::vector<AST::Component::DefType> &Types,
          const ComponentValType &Ty, const ComponentValVariant &Val) {
  if (Ty.getCode() != ComponentTypeCode::TypeIndex) {
    return fitsPrim(Ty.getCode(), Val);
  }
  const auto &Def = Types.at(Ty.getTypeIndex()).getDefValType();
  if (Def.isPrimValType()) {
    return fitsPrim(static_cast<ComponentTypeCode>(Def.getPrimValType()), Val);
  }
  if (Def.isListTy()) {
    if (std::holds_alternative<std::vector<uint8_t>>(Val)) {
      return Def.getList().ValTy.getCode() == ComponentTypeCode::U8;
    }
    if (!isComponentVal<ListVal>(Val)) {
      return false;
    }
    for (const auto &Elem : getComponentVal<ListVal>(Val).Elements) {
      if (!fits(Types, Def.getList().ValTy, Elem)) {
        return false;
      }
    }
    return true;
  }
  if (Def.isRecordTy()) {
    const auto &Fields = Def.getRecord().LabelTypes;
    if (!isComponentVal<RecordVal>(Val) ||
        getComponentVal<RecordVal>(Val).Fields.size() != Fields.size()) {
      return false;
    }
    for (size_t I = 0; I < Fields.size(); ++I) {
      if (!fits(Types, Fields[I].getValType(),
                getComponentVal<RecordVal>(Val).Fields[I])) {
        return false;
      }
    }
    return true;
  }
  if (Def.isTupleTy()) {
    const auto &Elems = Def.getTuple().Types;
    if (!isComponentVal<TupleVal>(Val) ||
        getComponentVal<TupleVal>(Val).Values.size() != Elems.size()) {
      return false;
    }
    for (size_t I = 0; I < Elems.size(); ++I) {
      if (!fits(Types, Elems[I], getComponentVal<TupleVal>(Val).Values[I])) {
        return false;
      }
    }
    return true;
  }
  if (Def.isVariantTy()) {
    if (!isComponentVal<VariantVal>(Val)) {
      return false;
    }
    const auto &V = getComponentVal<VariantVal>(Val);
    const auto &Cases = Def.getVariant().Cases;
    if (V.Case >= Cases.size() ||
        Cases[V.Case].second.has_value() != V.Payload.has_value()) {
      return false;
    }
    return !V.Payload || fits(Types, *Cases[V.Case].second, *V.Payload);
  }
  if (Def.isOptionTy()) {
    if (!isComponentVal<OptionVal>(Val)) {
      return false;
    }
    const auto &O = getComponentVal<OptionVal>(Val);
    return !O.Value || fits(Types, Def.getOption().ValTy, *O.Value);
  }
  if (Def.isEnumTy()) {
    return isComponentVal<EnumVal>(Val) &&
           getComponentVal<EnumVal>(Val).Case < Def.getEnum().Labels.size();
  }
  if (Def.isFlagsTy()) {
    return isComponentVal<FlagsVal>(Val) &&
           getComponentVal<FlagsVal>(Val).Bits.size() ==
               Def.getFlags().Labels.size();
  }
  return false;
}

// The value has the shape of its type, and comes back from it unchanged.
template <typename T> bool roundTrips(const T &V) {
  std::vector<AST::Component::DefType> Types;
  const auto Ty = Wit<T>::type(recordInto(Types));
  T Copy = V;
  const auto Val = Wit<T>::into(std::move(Copy));
  return fits(Types, Ty, Val) && Wit<T>::from(Val) == V;
}

Attachment attachment(Attachment::SourceKind Kind) {
  Attachment A;
  A.MediaType = "image/png";
  A.Kind = Kind;
  if (Kind == Attachment::SourceKind::Bytes) {
    A.Bytes = {1, 2, 3};
  } else {
    A.Ref = "ref";
  }
  A.DisplayName = "pic";
  return A;
}

Usage fullUsage() { return Usage{10, 2, 3, 4, 5}; }

RateLimit rateLimit() { return RateLimit{7, "slow down"}; }

ContextOverflow overflow() { return ContextOverflow{100, 80, "too long"}; }

Adaptation adaptation(Adaptation::Kind Kind) {
  Adaptation A;
  A.Case = Kind;
  if (Kind == Adaptation::Kind::PartSubstituted ||
      Kind == Adaptation::Kind::PartDropped) {
    A.Part = PartKind::Opaque;
  } else {
    A.Option = RequestOption::Stop;
  }
  A.Location = PartRef{1, 2, 3};
  A.Detail = "detail";
  return A;
}

AssistantMessage assistantMessage() {
  AssistantMessage M;
  ToolCall Call{"c1", "lookup", ToolArguments{false, "{}"}};
  ToolCall TextCall{"c2", "shell", ToolArguments{true, "ls"}};
  M.Content.push_back({TextContent{"hi"}, "sig", {}});
  M.Content.push_back({Reasoning{{"a", "b"}}, std::nullopt, {}});
  M.Content.push_back({Call, std::nullopt, {}});
  M.Content.push_back({TextCall, std::nullopt, {}});
  M.Content.push_back(
      {attachment(Attachment::SourceKind::Url), std::nullopt, {}});
  M.Content.push_back({Refusal{"no"}, std::nullopt, {}});
  M.Content.push_back({OpaqueBlock{"server", "{\"a\":1}"}, std::nullopt, {}});
  M.Content[0].Citations.push_back(
      Citation{"https://example.com", "Example", "text",
               std::make_pair(uint32_t{1}, uint32_t{4})});
  M.Content[0].Citations.push_back(Citation{});
  return M;
}

UserMessage userMessage() {
  UserMessage M;
  M.Content.push_back(TextContent{"hello"});
  M.Content.push_back(attachment(Attachment::SourceKind::Bytes));
  M.Content.push_back(attachment(Attachment::SourceKind::Stored));
  M.Name = "me";
  return M;
}

ToolMessage toolMessage() {
  ToolMessage M;
  M.Results.push_back(
      ToolResult{"c1",
                 {TextContent{"out"}, attachment(Attachment::SourceKind::Url)},
                 true});
  return M;
}

ChatOptions fullChatOptions() {
  ChatOptions O;
  O.MaxTokens = 100;
  O.Temperature = 0.5F;
  O.TopK = 40;
  O.TopP = 0.9F;
  O.MinP = 0.1F;
  O.FrequencyPenalty = 0.2F;
  O.PresencePenalty = 0.3F;
  O.RepeatPenalty = 1.1F;
  O.PenaltyLastN = 64;
  O.LogitBias = {{5, -1.5F}, {6, 2.0F}};
  O.Seed = 42;
  O.Stop = {"END"};
  O.Format = ResponseFormat2{ResponseFormat2::Kind::JsonSchema, "{}"};
  ToolDef Json;
  Json.Name = "lookup";
  Json.Title = "Lookup";
  Json.Description = "find";
  Json.Input = ToolDef::InputKind::JsonSchema;
  Json.Schema = "{\"type\":\"object\"}";
  Json.OutputSchema = "{}";
  ToolDef Rules;
  Rules.Name = "sql";
  Rules.Description = "query";
  Rules.Input = ToolDef::InputKind::Grammar;
  Rules.Rules = Grammar{Grammar::Syntax::Regex, "[a-z]+"};
  ToolDef Text;
  Text.Name = "shell";
  Text.Description = "run";
  Text.Input = ToolDef::InputKind::Text;
  O.Tools = {Json, Rules, Text};
  O.Choice = ToolChoice{ToolChoice::Kind::Specific, "lookup"};
  O.ParallelToolCalls = true;
  O.Thinking = ThinkingMode{ThinkingMode::Kind::Budget, 1024};
  O.Effort = "high";
  O.Meta.TraceParent = "00-abc-def-01";
  O.Meta.DeadlineMs = 5000;
  O.Meta.CacheKey = "key";
  O.Meta.CachePoints = {PartRef{0, 1, std::nullopt}};
  O.Meta.Labels = {{"team", "core"}};
  O.RefuseUnrepresentable = true;
  return O;
}

RunOptions fullRunOptions() {
  RunOptions O;
  O.RunId = "r1";
  O.Instructions = "be brief";
  O.Schema = "{}";
  O.MaxSteps = 8;
  O.MaxTotalTokens = 10000;
  O.MaxDurationNs = 1000000000;
  O.Effort = "high";
  O.TraceParent = "00-abc-def-01";
  return O;
}

ToolDef plainToolDef() {
  ToolDef D;
  D.Name = "lookup";
  D.Description = "find";
  D.Schema = "{}";
  return D;
}

TEST(AgentWitTest, RoundTrip) {
  // Test the round trip of the agent types through component values.
  //   1. Every message case, every assistant content case, a cited span.
  //   2. The chat options of both lines with every field set.
  //   3. Chunks of each delta case, a completion with each adaptation.
  //   4. Every request error and generation error case.
  //   5. Run events, outcomes, run errors and start errors of each case.
  //   6. The session types.
  //   7. Offered tools, tool responses, call errors and list errors.

  // 1. Every message case, every assistant content case, a cited span.
  EXPECT_TRUE(roundTrips(Message{SystemMessage{"system"}}));
  EXPECT_TRUE(roundTrips(Message{userMessage()}));
  EXPECT_TRUE(roundTrips(Message{assistantMessage()}));
  EXPECT_TRUE(roundTrips(Message{toolMessage()}));
  EXPECT_TRUE(roundTrips(userMessage()));

  // 2. The chat options of both lines with every field set.
  EXPECT_TRUE(roundTrips(ChatOptionsOf<Line04>{fullChatOptions()}));
  EXPECT_TRUE(roundTrips(ChatOptionsOf<Line05>{fullChatOptions()}));
  EXPECT_TRUE(roundTrips(ChatOptionsOf<Line05>{ChatOptions{}}));

  // 3. Chunks of each delta case, a completion with each adaptation.
  {
    Chunk C;
    C.Delta = TextContent{"t"};
    C.Adaptations = {adaptation(Adaptation::Kind::OptionIgnored)};
    C.Finish = FinishReason{FinishReason::Kind::Other, "why"};
    C.Tokens = fullUsage();
    EXPECT_TRUE(roundTrips(C));
    C.Delta = ReasoningText{"r"};
    C.Finish = FinishReason{FinishReason::Kind::PauseTurn, ""};
    EXPECT_TRUE(roundTrips(C));
    C.Delta = ToolCallDelta{2, "c1", "lookup", "{\"a\""};
    C.Finish.reset();
    C.Tokens.reset();
    EXPECT_TRUE(roundTrips(C));
    C.Delta = assistantMessage().Content[0];
    EXPECT_TRUE(roundTrips(C));
  }
  {
    Completion C;
    C.Finish = FinishReason{FinishReason::Kind::ToolCalls, ""};
    C.Tokens = fullUsage();
    C.Message = assistantMessage();
    C.Adaptations = {adaptation(Adaptation::Kind::PartSubstituted),
                     adaptation(Adaptation::Kind::PartDropped),
                     adaptation(Adaptation::Kind::OptionIgnored),
                     adaptation(Adaptation::Kind::OptionClamped)};
    C.Adaptations[3].Location.reset();
    C.Model = "gpt-5.2";
    EXPECT_TRUE(roundTrips(C));
  }

  // 4. Every request error and generation error case.
  {
    using K = RequestError::Kind;
    for (auto Kind :
         {K::Cancelled, K::TimedOut, K::ContextLengthExceeded,
          K::InvalidOptions, K::MessagesIncomplete, K::Unrepresentable,
          K::NotAuthenticated, K::RateLimited, K::QuotaExhausted,
          K::TemporarilyUnavailable, K::TooLarge, K::Other}) {
      RequestError E;
      E.Case = Kind;
      switch (Kind) {
      case K::Cancelled:
      case K::TimedOut:
        break;
      case K::ContextLengthExceeded:
        E.Overflow = overflow();
        break;
      case K::Unrepresentable:
        E.Adaptations = {adaptation(Adaptation::Kind::OptionIgnored)};
        break;
      case K::RateLimited:
      case K::TemporarilyUnavailable:
        E.Rate = rateLimit();
        break;
      case K::QuotaExhausted:
        E.Account = Quota{"https://example.com/top-up", "empty"};
        break;
      case K::TooLarge:
        E.Size = SizeLimit{1024, "image"};
        break;
      default:
        E.Text = "text";
        break;
      }
      EXPECT_TRUE(roundTrips(E)) << static_cast<int>(Kind);
    }
  }
  {
    using K = GenerationError::Kind;
    for (auto Kind :
         {K::Cancelled, K::TimedOut, K::RateLimited, K::TemporarilyUnavailable,
          K::ContextLengthExceeded, K::Other}) {
      GenerationError E;
      E.Case = Kind;
      if (Kind == K::RateLimited || Kind == K::TemporarilyUnavailable) {
        E.Rate = rateLimit();
      } else if (Kind == K::ContextLengthExceeded) {
        E.Overflow = overflow();
      } else if (Kind == K::Other) {
        E.Text = "text";
      }
      EXPECT_TRUE(roundTrips(E)) << static_cast<int>(Kind);
    }
  }

  // 5. Run events, outcomes, run errors and start errors of each case.
  {
    RunCounts Counts{3, 2, fullUsage()};
    std::vector<RunEvent> Events(7);
    Events[0].Case = RunEvent::Kind::TextDelta;
    Events[0].Text = "t";
    Events[1].Case = RunEvent::Kind::ReasoningDelta;
    Events[1].Text = "r";
    Events[2].Case = RunEvent::Kind::StepDone;
    Events[2].StepValue = Step{assistantMessage(), 7};
    Events[3].Case = RunEvent::Kind::Counts;
    Events[3].CountsValue = Counts;
    Events[4].Case = RunEvent::Kind::Compacted;
    Events[4].Compaction = CompactionInfo{
        SeqRange{1, 9}, CompactionTrigger::Overflow, 3, 900, 100, 10};
    Events[5].Case = RunEvent::Kind::Plan;
    Events[5].Entries = {{"read", PlanStatus::Completed},
                         {"write", PlanStatus::InProgress},
                         {"test", PlanStatus::Pending}};
    Events[6].Case = RunEvent::Kind::Other;
    Events[6].Text = "o";
    for (const auto &E : Events) {
      EXPECT_TRUE(roundTrips(E)) << static_cast<int>(E.Case);
    }
    for (Step S :
         {Step{toolMessage(), std::nullopt}, Step{userMessage(), 1},
          Step{StepError{"e"}, 2}, Step{StepOther{"o"}, std::nullopt}}) {
      RunEvent E;
      E.Case = RunEvent::Kind::StepDone;
      E.StepValue = S;
      EXPECT_TRUE(roundTrips(E)) << S.Content.index();
    }

    RunOutcome Outcome;
    Outcome.Reply = {
        TextContent{"a"},
        CitedReplyText{"b", assistantMessage().Content[0].Citations},
        Refusal{"c"},
        attachment(Attachment::SourceKind::Bytes),
        OpaqueBlock{"k", "{}"},
        StepOther{"d"}};
    Outcome.Structured = "{}";
    Outcome.Counts = Counts;
    Outcome.Model = ServedModel{"default", "gpt-5.2"};
    using F = Finish::Kind;
    for (auto Kind : {F::Done, F::InputRequired, F::MaxSteps, F::MaxTotalTokens,
                      F::MaxDuration, F::Refusal, F::ContentFilter, F::Other}) {
      Outcome.End = Finish{Kind, Kind == F::Other ? "why" : ""};
      EXPECT_TRUE(roundTrips(Outcome)) << static_cast<int>(Kind);
    }
    Outcome.Model.reset();
    Outcome.Structured.reset();
    EXPECT_TRUE(roundTrips(Outcome));
  }
  {
    using K = RunError::Kind;
    for (auto Kind : {K::Cancelled, K::NoModel, K::ModelRefused, K::ModelFailed,
                      K::NotRecorded, K::Superseded, K::OutputRejected,
                      K::Failed, K::Other}) {
      RunError E;
      E.Case = Kind;
      if (Kind == K::ModelRefused) {
        E.Refused.Case = RequestError::Kind::RateLimited;
        E.Refused.Rate = rateLimit();
      } else if (Kind == K::ModelFailed) {
        E.Failure.Case = GenerationError::Kind::Other;
        E.Failure.Text = "broke";
      } else if (Kind != K::Cancelled && Kind != K::Superseded) {
        E.Text = "text";
      }
      EXPECT_TRUE(roundTrips(E)) << static_cast<int>(Kind);
    }
  }
  {
    using K = StartError::Kind;
    for (auto Kind :
         {K::Busy, K::Duplicate, K::InvalidInput, K::Unavailable, K::Other}) {
      StartError E;
      E.Case = Kind;
      if (Kind != K::Busy && Kind != K::Duplicate) {
        E.Text = "text";
      }
      EXPECT_TRUE(roundTrips(E)) << static_cast<int>(Kind);
    }
  }
  EXPECT_TRUE(roundTrips(RunOptionsOf<Line04>{fullRunOptions()}));
  EXPECT_TRUE(roundTrips(RunOptionsOf<Line05>{fullRunOptions()}));
  {
    RunOptions Bare;
    Bare.RunId = "r2";
    EXPECT_TRUE(roundTrips(RunOptionsOf<Line05>{Bare}));
  }

  // 6. The session types.
  {
    EXPECT_TRUE(roundTrips(SessionEntry{3, "agent", 1700, "note", {1, 2}}));
    EXPECT_TRUE(roundTrips(NewEntry{"note", {9}}));
    Snapshot WithState{SessionState{{1, 2, 3}, "v1", JournalEnd{4}},
                       JournalEnd{5}};
    EXPECT_TRUE(roundTrips(WithState));
    EXPECT_TRUE(roundTrips(Snapshot{std::nullopt, JournalEnd{}}));
    EXPECT_TRUE(roundTrips(
        CommitOptions{StateCondition{"v1"}, JournalEnd{4}, std::string("id")}));
    EXPECT_TRUE(roundTrips(
        CommitOptions{StateCondition{std::nullopt}, JournalEnd{}, {}}));
    EXPECT_TRUE(roundTrips(CommitOptions{}));
    EXPECT_TRUE(roundTrips(CommitResult{Committed{JournalEnd{6}, "v2"}}));
    EXPECT_TRUE(roundTrips(CommitResult{WithState}));
    EXPECT_TRUE(roundTrips(SessionError{SessionError::Kind::TooLarge, "",
                                        LimitScope::Session, 1024, 2}));
    EXPECT_TRUE(roundTrips(SessionError{SessionError::Kind::TooLarge, "",
                                        LimitScope::Entry, 16, std::nullopt}));
    EXPECT_TRUE(roundTrips(
        SessionError{SessionError::Kind::InvalidArgument, "bad", {}, 0, {}}));
    EXPECT_TRUE(roundTrips(
        SessionError{SessionError::Kind::Unavailable, "gone", {}, 0, {}}));
  }
  {
    ModelDescription D;
    D.Model = "gpt-5.2";
    D.Chat = true;
    D.Embeddings = true;
    D.ContextLength = 400000;
    D.MaxOutputTokens = 128000;
    D.Tools = true;
    D.Reasoning = false;
    D.Accepts = std::vector<std::string>{"image/png"};
    D.ResponseFormats = uint8_t{5};
    D.SupportedOptions =
        std::vector<RequestOption>{RequestOption::Tools, RequestOption::Stop};
    EXPECT_TRUE(roundTrips(D));
    EXPECT_TRUE(roundTrips(ModelDescription{}));
    EXPECT_TRUE(roundTrips(OpenError{OpenError::Kind::TooLarge, "", 99}));
    EXPECT_TRUE(roundTrips(OpenError{OpenError::Kind::UnknownAlias, "x", 0}));
  }

  // 7. Offered tools, tool responses, call errors and list errors.
  {
    OfferedTool Tool{plainToolDef(), ToolAnnotations{true, false, true, {}},
                     std::nullopt};
    EXPECT_TRUE(roundTrips(Tool));
    ToolVersion Semver;
    Semver.Case = ToolVersion::Kind::Semver;
    Semver.Semver = SemverVersion{1, 2, 3, "rc.1", "abc"};
    Tool.Version = Semver;
    EXPECT_TRUE(roundTrips(Tool));
    Tool.Version = ToolVersion{ToolVersion::Kind::Hash, {}, "sha256:00"};
    EXPECT_TRUE(roundTrips(Tool));
    Tool.Version = ToolVersion{ToolVersion::Kind::Other, {}, "latest"};
    EXPECT_TRUE(roundTrips(Tool));
    EXPECT_TRUE(roundTrips(ToolResponse{
        {TextContent{"ok"}, attachment(Attachment::SourceKind::Url)},
        "{}",
        true}));
  }
  {
    using D = DispatchError::Kind;
    for (auto Kind : {D::UnknownTool, D::InvalidArguments, D::Upstream,
                      D::Denied, D::Cancelled, D::TimedOut, D::Other}) {
      CallError E;
      E.NotDispatched.Case = Kind;
      if (Kind != D::Cancelled && Kind != D::TimedOut) {
        E.NotDispatched.Text = "text";
      }
      EXPECT_TRUE(roundTrips(E)) << static_cast<int>(Kind);
    }
    using O = OutcomeError::Kind;
    for (auto Kind : {O::Upstream, O::Cancelled, O::TimedOut, O::Other}) {
      CallError E;
      E.Dispatched = true;
      E.Unknown.Case = Kind;
      if (Kind != O::Cancelled && Kind != O::TimedOut) {
        E.Unknown.Text = "text";
      }
      EXPECT_TRUE(roundTrips(E)) << static_cast<int>(Kind);
    }
    using L = ListError::Kind;
    for (auto Kind : {L::Unavailable, L::Denied, L::Other}) {
      EXPECT_TRUE(roundTrips(ListError{Kind, "text"}))
          << static_cast<int>(Kind);
    }
  }
}

TEST(AgentWitTest, Effort) {
  // Test the effort of both lines.
  //   1. 0.4: `xhigh` is enum case 4, and comes back as `xhigh`.
  //   2. 0.5: `xhigh` is variant case 4 with no payload.
  //   3. 0.5: `turbo` is case 6 with payload `turbo`, and comes back.
  //   4. The 0.4 type is an enum of 6 labels, the 0.5 type a variant of 7.

  // 1. 0.4: `xhigh` is enum case 4, and comes back as `xhigh`.
  {
    auto Val = Wit<EffortOf<Line04>>::into(EffortOf<Line04>{"xhigh"});
    ASSERT_TRUE(isComponentVal<EnumVal>(Val));
    EXPECT_EQ(getComponentVal<EnumVal>(Val).Case, 4U);
    EXPECT_EQ(Wit<EffortOf<Line04>>::from(Val).Name, "xhigh");
  }

  // 2. 0.5: `xhigh` is variant case 4 with no payload.
  {
    auto Val = Wit<EffortOf<Line05>>::into(EffortOf<Line05>{"xhigh"});
    ASSERT_TRUE(isComponentVal<VariantVal>(Val));
    EXPECT_EQ(getComponentVal<VariantVal>(Val).Case, 4U);
    EXPECT_FALSE(getComponentVal<VariantVal>(Val).Payload.has_value());
    EXPECT_EQ(Wit<EffortOf<Line05>>::from(Val).Name, "xhigh");
  }

  // 3. 0.5: `turbo` is case 6 with payload `turbo`, and comes back.
  {
    auto Val = Wit<EffortOf<Line05>>::into(EffortOf<Line05>{"turbo"});
    ASSERT_TRUE(isComponentVal<VariantVal>(Val));
    const auto &V = getComponentVal<VariantVal>(Val);
    EXPECT_EQ(V.Case, 6U);
    ASSERT_TRUE(V.Payload.has_value());
    EXPECT_EQ(std::get<std::string>(*V.Payload), "turbo");
    EXPECT_EQ(Wit<EffortOf<Line05>>::from(Val).Name, "turbo");
  }

  // 4. The 0.4 type is an enum of 6 labels, the 0.5 type a variant of 7.
  {
    std::vector<AST::Component::DefType> Types;
    auto Ty = Wit<EffortOf<Line04>>::type(recordInto(Types));
    ASSERT_EQ(Ty.getCode(), ComponentTypeCode::TypeIndex);
    const auto &Def = Types.at(Ty.getTypeIndex()).getDefValType();
    ASSERT_TRUE(Def.isEnumTy());
    EXPECT_EQ(Def.getEnum().Labels,
              (std::vector<std::string>{"minimal", "low", "medium", "high",
                                        "xhigh", "maximum"}));
  }
  {
    std::vector<AST::Component::DefType> Types;
    auto Ty = Wit<EffortOf<Line05>>::type(recordInto(Types));
    ASSERT_EQ(Ty.getCode(), ComponentTypeCode::TypeIndex);
    const auto &Def = Types.at(Ty.getTypeIndex()).getDefValType();
    ASSERT_TRUE(Def.isVariantTy());
    const auto &Cases = Def.getVariant().Cases;
    ASSERT_EQ(Cases.size(), 7U);
    EXPECT_EQ(Cases[4].first, "xhigh");
    EXPECT_FALSE(Cases[4].second.has_value());
    EXPECT_EQ(Cases[6].first, "other");
    ASSERT_TRUE(Cases[6].second.has_value());
    EXPECT_EQ(Cases[6].second->getCode(), ComponentTypeCode::String);
  }
}

} // namespace
