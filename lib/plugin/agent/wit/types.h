// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "common/errcode.h"
#include "core/inference.h"
#include "core/run.h"
#include "core/session.h"
#include "core/tooltypes.h"
#include "options/options.h"
#include "runtime/component/wit.h"
#include "wit/lines.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace WasmEdge {
namespace Runtime {
namespace Component {

#define AGENT_WIT(T)                                                           \
  template <> struct Wit<T> {                                                  \
    static ComponentValType type(const TypeMinter &Mint) noexcept;             \
    static T from(const ComponentValVariant &Val);                             \
    static ComponentValVariant into(T &&Val) noexcept;                         \
  };

// inference-types
AGENT_WIT(Agent::Attachment)
AGENT_WIT(Agent::ToolArguments)
AGENT_WIT(Agent::ToolCall)
AGENT_WIT(Agent::ToolOutput)
AGENT_WIT(Agent::ToolResult)
AGENT_WIT(Agent::OpaqueBlock)
AGENT_WIT(Agent::Reasoning)
AGENT_WIT(Agent::AssistantContent)
AGENT_WIT(Agent::Citation)
AGENT_WIT(Agent::AssistantPart)
AGENT_WIT(Agent::AssistantMessage)
AGENT_WIT(Agent::UserMessage)
AGENT_WIT(Agent::Message)
AGENT_WIT(Agent::ModelDescription)
AGENT_WIT(Agent::RequestMeta)
AGENT_WIT(Agent::ThinkingMode)
AGENT_WIT(Agent::ResponseFormat2)
AGENT_WIT(Agent::FinishReason)
AGENT_WIT(Agent::Usage)
AGENT_WIT(Agent::Completion)
AGENT_WIT(Agent::ToolCallDelta)
AGENT_WIT(Agent::Chunk)
AGENT_WIT(Agent::PartRef)
AGENT_WIT(Agent::Adaptation)
AGENT_WIT(Agent::ContextOverflow)
AGENT_WIT(Agent::Quota)
AGENT_WIT(Agent::RateLimit)
AGENT_WIT(Agent::SizeLimit)
AGENT_WIT(Agent::RequestError)
AGENT_WIT(Agent::GenerationError)
AGENT_WIT(Agent::ToolDef)
AGENT_WIT(Agent::Grammar)
AGENT_WIT(Agent::ToolChoice)
// models
AGENT_WIT(Agent::OpenError)
// session
AGENT_WIT(Agent::JournalEnd)
AGENT_WIT(Agent::SessionEntry)
AGENT_WIT(Agent::NewEntry)
AGENT_WIT(Agent::SessionState)
AGENT_WIT(Agent::Snapshot)
AGENT_WIT(Agent::StateCondition)
AGENT_WIT(Agent::CommitOptions)
AGENT_WIT(Agent::Committed)
AGENT_WIT(Agent::CommitResult)
AGENT_WIT(Agent::SessionError)
// run-types
AGENT_WIT(Agent::Step)
AGENT_WIT(Agent::RunCounts)
AGENT_WIT(Agent::SeqRange)
AGENT_WIT(Agent::CompactionInfo)
AGENT_WIT(Agent::PlanEntry)
AGENT_WIT(Agent::RunEvent)
AGENT_WIT(Agent::CitedReplyText)
AGENT_WIT(Agent::ReplyPart)
AGENT_WIT(Agent::Finish)
AGENT_WIT(Agent::ServedModel)
AGENT_WIT(Agent::RunOutcome)
AGENT_WIT(Agent::StartError)
AGENT_WIT(Agent::RunError)
// tool-types
AGENT_WIT(Agent::ToolAnnotations)
AGENT_WIT(Agent::SemverVersion)
AGENT_WIT(Agent::ToolVersion)
AGENT_WIT(Agent::OfferedTool)
AGENT_WIT(Agent::ToolResponse)
AGENT_WIT(Agent::DispatchError)
AGENT_WIT(Agent::OutcomeError)
AGENT_WIT(Agent::CallError)
AGENT_WIT(Agent::ListError)

#undef AGENT_WIT

/// tuple<u32, u32>
template <> struct Wit<std::pair<uint32_t, uint32_t>> {
  static ComponentValType type(const TypeMinter &Mint) noexcept;
  static std::pair<uint32_t, uint32_t> from(const ComponentValVariant &Val);
  static ComponentValVariant into(std::pair<uint32_t, uint32_t> &&Val) noexcept;
};
/// tuple<string, string>
template <> struct Wit<std::pair<std::string, std::string>> {
  static ComponentValType type(const TypeMinter &Mint) noexcept;
  static std::pair<std::string, std::string>
  from(const ComponentValVariant &Val);
  static ComponentValVariant
  into(std::pair<std::string, std::string> &&Val) noexcept;
};

template <> struct Wit<Agent::PartKind> : WitEnum<Agent::PartKind> {
  static constexpr const char *Labels[] = {
      "text", "reasoning", "tool-use", "tool-result", "attachment", "opaque"};
};
template <> struct Wit<Agent::RequestOption> : WitEnum<Agent::RequestOption> {
  static constexpr const char *Labels[] = {"tools",
                                           "tool-choice",
                                           "parallel-tool-calls",
                                           "freeform-tools",
                                           "response-format",
                                           "thinking",
                                           "effort",
                                           "max-tokens",
                                           "temperature",
                                           "top-k",
                                           "top-p",
                                           "min-p",
                                           "frequency-penalty",
                                           "presence-penalty",
                                           "repeat-penalty",
                                           "penalty-last-n",
                                           "logit-bias",
                                           "seed",
                                           "stop"};
};
template <>
struct Wit<Agent::Grammar::Syntax> : WitEnum<Agent::Grammar::Syntax> {
  static constexpr const char *Labels[] = {"lark", "regex"};
};
template <>
struct Wit<Agent::CompactionTrigger> : WitEnum<Agent::CompactionTrigger> {
  static constexpr const char *Labels[] = {"threshold", "overflow",
                                           "requested"};
};
template <> struct Wit<Agent::PlanStatus> : WitEnum<Agent::PlanStatus> {
  static constexpr const char *Labels[] = {"pending", "in-progress",
                                           "completed"};
};
/// `limit-scope`: the store never gives `host`, which reads as `session`.
template <> struct Wit<Agent::LimitScope> {
  static constexpr const char *Labels[] = {"entry", "session", "host"};
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitEnum<Agent::LimitScope>::type(Mint);
  }
  static Agent::LimitScope from(const ComponentValVariant &Val) {
    return getComponentVal<EnumVal>(Val).Case == 0 ? Agent::LimitScope::Entry
                                                   : Agent::LimitScope::Session;
  }
  static ComponentValVariant into(Agent::LimitScope Val) noexcept {
    return WitEnum<Agent::LimitScope>::into(Val);
  }
};

/// `effort`: an enum of the known levels on 0.4, and a variant with
/// `other(string)` after them on 0.5.
template <typename L> struct Wit<Agent::EffortOf<L>> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    AST::Component::DefValType DefValTy;
    if constexpr (L::EffortIsEnum) {
      AST::Component::EnumTy Ty;
      for (auto Name : Agent::KnownEfforts) {
        Ty.Labels.emplace_back(Name);
      }
      DefValTy.setEnum(std::move(Ty));
    } else {
      AST::Component::VariantTy Ty;
      for (auto Name : Agent::KnownEfforts) {
        Ty.Cases.emplace_back(std::string(Name), std::nullopt);
      }
      Ty.Cases.emplace_back("other", Wit<std::string>::type(Mint));
      DefValTy.setVariant(std::move(Ty));
    }
    return Mint.defValType(std::move(DefValTy));
  }
  static Agent::EffortOf<L> from(const ComponentValVariant &Val) {
    if constexpr (L::EffortIsEnum) {
      return {std::string(
          Agent::KnownEfforts.at(getComponentVal<EnumVal>(Val).Case))};
    } else {
      const auto &V = WitVariant::value(Val);
      if (V.Case < Agent::KnownEfforts.size()) {
        return {std::string(Agent::KnownEfforts[V.Case])};
      }
      return {Wit<std::string>::from(*V.Payload)};
    }
  }
  static ComponentValVariant into(Agent::EffortOf<L> &&Val) noexcept {
    const auto Index =
        static_cast<uint32_t>(std::find(Agent::KnownEfforts.begin(),
                                        Agent::KnownEfforts.end(), Val.Name) -
                              Agent::KnownEfforts.begin());
    if constexpr (L::EffortIsEnum) {
      assuming(Index < Agent::KnownEfforts.size());
      return makeComponentVal(EnumVal{Index});
    } else {
      if (Index < Agent::KnownEfforts.size()) {
        return WitVariant::into(Index);
      }
      return WitVariant::into(static_cast<uint32_t>(Agent::KnownEfforts.size()),
                              Wit<std::string>::into(std::move(Val.Name)));
    }
  }
};

/// The named WIT types that only their parent types map.
struct AgentNamedTypes {
  static ComponentValType attachmentSource(const TypeMinter &Mint) noexcept;
  static ComponentValType toolInput(const TypeMinter &Mint) noexcept;
  static ComponentValType adaptationKind(const TypeMinter &Mint) noexcept;
  static ComponentValType chunkDelta(const TypeMinter &Mint) noexcept;
  static ComponentValType stepContent(const TypeMinter &Mint) noexcept;
  static ComponentValType supportedOperations(const TypeMinter &Mint) noexcept;
  static ComponentValType responseFormats(const TypeMinter &Mint) noexcept;
  static ComponentValType
  unrepresentablePolicy(const TypeMinter &Mint) noexcept;
  static ComponentValType logitBias(const TypeMinter &Mint) noexcept;
  /// The `too-large` record of `session`.
  static ComponentValType sessionTooLarge(const TypeMinter &Mint) noexcept;
};

/// The fields of `chat-options` and `run-options` but `effort`, which the
/// line gives.
struct AgentOptionsWit {
  static constexpr size_t ChatEffortField = 17;
  static constexpr size_t RunEffortField = 6;
  static ComponentValType chatType(const TypeMinter &Mint,
                                   ComponentValType Effort) noexcept;
  static Agent::ChatOptions chatFrom(const ComponentValVariant &Val);
  static ComponentValVariant chatInto(Agent::ChatOptions &&Val,
                                      ComponentValVariant &&Effort) noexcept;
  static ComponentValType runType(const TypeMinter &Mint,
                                  ComponentValType Effort) noexcept;
  static Agent::RunOptions runFrom(const ComponentValVariant &Val);
  static ComponentValVariant runInto(Agent::RunOptions &&Val,
                                     ComponentValVariant &&Effort) noexcept;
};

template <typename L> struct Wit<Agent::ChatOptionsOf<L>> {
  using EffortWit = Wit<std::optional<Agent::EffortOf<L>>>;
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return AgentOptionsWit::chatType(Mint, EffortWit::type(Mint));
  }
  static Agent::ChatOptionsOf<L> from(const ComponentValVariant &Val) {
    Agent::ChatOptionsOf<L> Out{AgentOptionsWit::chatFrom(Val)};
    if (auto Effort = EffortWit::from(
            WitRecord::fields(Val)[AgentOptionsWit::ChatEffortField])) {
      Out.Value.Effort = std::move(Effort->Name);
    }
    return Out;
  }
  static ComponentValVariant into(Agent::ChatOptionsOf<L> &&Val) noexcept {
    std::optional<Agent::EffortOf<L>> Effort;
    if (Val.Value.Effort) {
      Effort.emplace(Agent::EffortOf<L>{std::move(*Val.Value.Effort)});
    }
    return AgentOptionsWit::chatInto(std::move(Val.Value),
                                     EffortWit::into(std::move(Effort)));
  }
};

template <typename L> struct Wit<Agent::RunOptionsOf<L>> {
  using EffortWit = Wit<std::optional<Agent::EffortOf<L>>>;
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return AgentOptionsWit::runType(Mint, EffortWit::type(Mint));
  }
  static Agent::RunOptionsOf<L> from(const ComponentValVariant &Val) {
    Agent::RunOptionsOf<L> Out{AgentOptionsWit::runFrom(Val)};
    if (auto Effort = EffortWit::from(
            WitRecord::fields(Val)[AgentOptionsWit::RunEffortField])) {
      Out.Value.Effort = std::move(Effort->Name);
    }
    return Out;
  }
  static ComponentValVariant into(Agent::RunOptionsOf<L> &&Val) noexcept {
    std::optional<Agent::EffortOf<L>> Effort;
    if (Val.Value.Effort) {
      Effort.emplace(Agent::EffortOf<L>{std::move(*Val.Value.Effort)});
    }
    return AgentOptionsWit::runInto(std::move(Val.Value),
                                    EffortWit::into(std::move(Effort)));
  }
};

} // namespace Component
} // namespace Runtime
} // namespace WasmEdge
