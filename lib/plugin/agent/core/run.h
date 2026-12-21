// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "core/inference.h"

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace WasmEdge {
namespace Agent {

struct RunOptions {
  std::string RunId;
  std::optional<std::string> Instructions, Schema;
  std::optional<uint32_t> MaxSteps;
  std::optional<uint64_t> MaxTotalTokens;
  std::optional<uint64_t> MaxDurationNs;
  std::optional<std::string> Effort;
  std::optional<std::string> TraceParent;
};
struct StepError {
  std::string Text;
};
struct StepOther {
  std::string Text;
};
struct Step {
  std::variant<AssistantMessage, ToolMessage, UserMessage, StepError, StepOther>
      Content;
  std::optional<uint64_t> Seq;
};
struct RunCounts {
  uint32_t Steps = 0, ToolCalls = 0;
  Usage Tokens;
};
struct SeqRange {
  uint64_t Start = 0, End = 0;
};
enum class CompactionTrigger : uint8_t { Threshold, Overflow, Requested };
struct CompactionInfo {
  SeqRange Through;
  CompactionTrigger Trigger = CompactionTrigger::Threshold;
  uint32_t Kept = 0;
  std::optional<uint64_t> TokensBefore, TokensAfter, Seq;
};
enum class PlanStatus : uint8_t { Pending, InProgress, Completed };
struct PlanEntry {
  std::string Content;
  PlanStatus Status = PlanStatus::Pending;
};
struct RunEvent {
  enum class Kind : uint8_t {
    TextDelta,
    ReasoningDelta,
    StepDone,
    Counts,
    Compacted,
    Plan,
    Other
  };
  Kind Case = Kind::Other;
  std::string Text;
  Step StepValue;
  RunCounts CountsValue;
  CompactionInfo Compaction;
  std::vector<PlanEntry> Entries;
};
struct CitedReplyText {
  std::string Text;
  std::vector<Citation> Citations;
};
using ReplyPart = std::variant<TextContent, CitedReplyText, Refusal, Attachment,
                               OpaqueBlock, StepOther>;
struct Finish {
  enum class Kind : uint8_t {
    Done,
    InputRequired,
    MaxSteps,
    MaxTotalTokens,
    MaxDuration,
    Refusal,
    ContentFilter,
    Other
  };
  Kind Case = Kind::Done;
  std::string Other;
};
struct ServedModel {
  std::string Alias, Model;
};
struct RunOutcome {
  std::vector<ReplyPart> Reply;
  std::optional<std::string> Structured;
  RunCounts Counts;
  Finish End;
  std::optional<ServedModel> Model;
};
struct StartError {
  enum class Kind : uint8_t {
    Busy,
    Duplicate,
    InvalidInput,
    Unavailable,
    Other
  };
  Kind Case = Kind::Other;
  std::string Text;
};
struct RunError {
  enum class Kind : uint8_t {
    Cancelled,
    NoModel,
    ModelRefused,
    ModelFailed,
    NotRecorded,
    Superseded,
    OutputRejected,
    Failed,
    Other
  };
  Kind Case = Kind::Other;
  std::string Text;
  RequestError Refused;
  GenerationError Failure;
};

} // namespace Agent
} // namespace WasmEdge
