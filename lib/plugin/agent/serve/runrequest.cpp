// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "serve/runrequest.h"
#include "common/expected.h"
#include "core/jsonread.h"
#include "core/text.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <fmt/format.h>
#include <limits>
#include <type_traits>

using namespace std::literals;

namespace WasmEdge {
namespace Agent {

namespace {

using simdjson::dom::array;
using simdjson::dom::element;
using simdjson::dom::object;

template <typename T> using Checked = cxx20::expected<T, HttpReply>;

constexpr size_t MaxRunIdBytes = 124;
constexpr size_t MaxMetadataPairs = 16;
constexpr size_t MaxKeyChars = 64;
constexpr size_t MaxValueChars = 512;
constexpr size_t MaxNameChars = 64;
/// The first events and the last one of a stream repeat the schema, and all of
/// them have to fit in ServerLimits::Unread.
constexpr size_t MaxSchemaBytes = 256 * 1024;
constexpr uint64_t MaxCallerSeconds = 3600;
/// About 146 years. The engine adds the limit to a clock in nanoseconds.
constexpr auto MaxLimit = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::nanoseconds::max() / 2);

constexpr std::array RefusedFields = {"previous_response_id"sv,
                                      "tools"sv,
                                      "temperature"sv,
                                      "conversation"sv,
                                      "prompt"sv,
                                      "tool_choice"sv,
                                      "top_p"sv,
                                      "max_output_tokens"sv,
                                      "max_tool_calls"sv};

cxx20::unexpected<HttpReply> invalid(std::string_view Param,
                                     std::string_view Need) {
  return cxx20::unexpected(errorReply(
      400, "invalid_value"sv, fmt::format("{} {}"sv, Param, Need), Param));
}

/// The field at the last name of the dotted path Param. Null counts as
/// absent. Of two equal keys the first one counts.
std::optional<element> findField(object Obj, std::string_view Param) {
  element Field;
  if (Obj.at_key(Param.substr(Param.rfind('.') + 1)).get(Field) ||
      Field.is_null()) {
    return std::nullopt;
  }
  return Field;
}

/// Like findField, but refuses a value of another type.
template <typename T>
Checked<std::optional<T>> readField(object Obj, std::string_view Param) {
  const auto Field = findField(Obj, Param);
  if (!Field) {
    return std::nullopt;
  }
  T Value;
  if (Field->get(Value)) {
    if constexpr (std::is_same_v<T, bool>) {
      return invalid(Param, "must be true or false"sv);
    } else if constexpr (std::is_same_v<T, uint64_t>) {
      return invalid(Param, "must be a whole number that is not negative"sv);
    } else if constexpr (std::is_same_v<T, object>) {
      return invalid(Param, "must be an object"sv);
    } else {
      static_assert(std::is_same_v<T, std::string_view>);
      return invalid(Param, "must be a string"sv);
    }
  }
  return Value;
}

/// The smaller value of the two sides.
template <typename T>
std::optional<T> smaller(std::optional<T> Caller, std::optional<T> Server) {
  return Caller && Server ? std::min(*Caller, *Server)
                          : (Caller ? Caller : Server);
}

Checked<std::string> readContent(object Message) {
  const auto Content = findField(Message, "content"sv);
  std::string_view Text;
  if (Content && !Content->get(Text)) {
    return std::string(Text);
  }
  array Parts;
  if (!Content || Content->get(Parts)) {
    return invalid("input"sv,
                   "needs a message whose content is a string or a list"sv);
  }
  std::string Joined;
  bool First = true;
  for (const element Part : Parts) {
    const auto PartText = getString(Part, "text"sv);
    if (getString(Part, "type"sv) != "input_text"sv || !PartText) {
      return invalid("input"sv, "can hold only input_text parts with text"sv);
    }
    if (!First) {
      Joined += '\n';
    }
    First = false;
    Joined += *PartText;
  }
  return Joined;
}

Checked<std::string> readInput(object Root) {
  const auto Input = findField(Root, "input"sv);
  if (!Input) {
    return invalid("input"sv, "is required"sv);
  }
  std::string Text;
  std::string_view Plain;
  array Items;
  if (!Input->get(Plain)) {
    Text = Plain;
  } else if (Input->get(Items)) {
    return invalid("input"sv, "must be a string or a list"sv);
  } else {
    std::optional<element> Item;
    for (const element Next : Items) {
      if (Item) {
        return invalid("input"sv,
                       "must hold exactly one message, because the session "
                       "already holds the older messages"sv);
      }
      Item = Next;
    }
    object Message;
    if (!Item || Item->get(Message)) {
      return invalid("input"sv, "must hold one user message"sv);
    }
    if ((findField(Message, "type"sv) &&
         getString(Message, "type"sv) != "message"sv) ||
        getString(Message, "role"sv) != "user"sv) {
      return invalid("input"sv, "can hold only a message of the role user"sv);
    }
    EXPECTED_TRY(Text, readContent(Message));
  }
  if (Text.empty()) {
    return invalid("input"sv, "must not be empty"sv);
  }
  return Text;
}

Checked<std::optional<std::string>> readEffort(object Root,
                                               const AgentOptions &Options) {
  constexpr auto Param = "reasoning.effort"sv;
  EXPECTED_TRY(const auto Reasoning, readField<object>(Root, "reasoning"sv));
  std::optional<std::string_view> Caller;
  if (Reasoning) {
    EXPECTED_TRY(Caller, readField<std::string_view>(*Reasoning, Param));
  }
  if (!Caller) {
    return Options.Effort;
  }
  if (*Caller == "max"sv) {
    return "maximum"s;
  }
  if (*Caller == "maximum"sv ||
      std::find(KnownEfforts.begin(), KnownEfforts.end(), *Caller) ==
          KnownEfforts.end()) {
    return invalid(
        Param, "must be one of minimal, low, medium, high, xhigh and max"sv);
  }
  return std::string(*Caller);
}

Checked<std::optional<SchemaFormat>> readFormat(object Root) {
  EXPECTED_TRY(const auto Text, readField<object>(Root, "text"sv));
  if (!Text) {
    return std::nullopt;
  }
  EXPECTED_TRY(const auto Format, readField<object>(*Text, "text.format"sv));
  if (!Format) {
    return std::nullopt;
  }
  EXPECTED_TRY(const auto Type,
               readField<std::string_view>(*Format, "text.format.type"sv));
  if (Type == "text"sv) {
    return std::nullopt;
  }
  if (Type != "json_schema"sv) {
    return invalid("text.format.type"sv, "must be text or json_schema"sv);
  }
  EXPECTED_TRY(const auto Name,
               readField<std::string_view>(*Format, "text.format.name"sv));
  if (!Name || Name->empty()) {
    return invalid("text.format.name"sv, "is required"sv);
  }
  if (countChars(*Name) > MaxNameChars) {
    return invalid("text.format.name"sv, "can have at most 64 characters"sv);
  }
  EXPECTED_TRY(const auto Schema,
               readField<object>(*Format, "text.format.schema"sv));
  if (!Schema) {
    return invalid("text.format.schema"sv, "is required"sv);
  }
  EXPECTED_TRY(
      const auto Description,
      readField<std::string_view>(*Format, "text.format.description"sv));
  EXPECTED_TRY(const auto Strict,
               readField<bool>(*Format, "text.format.strict"sv));
  SchemaFormat Out;
  Out.Name = *Name;
  Out.Schema = minify(*Schema);
  if (Out.Schema.size() > MaxSchemaBytes) {
    return invalid("text.format.schema"sv, "can have at most 256 KiB"sv);
  }
  if (Description) {
    Out.Description.emplace(*Description);
  }
  Out.Strict = Strict;
  return Out;
}

Checked<std::vector<std::pair<std::string, std::string>>>
readMetadata(object Root) {
  constexpr auto Param = "metadata"sv;
  std::vector<std::pair<std::string, std::string>> Out;
  EXPECTED_TRY(const auto Pairs, readField<object>(Root, Param));
  if (!Pairs) {
    return Out;
  }
  size_t Count = 0;
  for (const auto Pair : *Pairs) {
    std::string_view Value;
    if (++Count > MaxMetadataPairs) {
      return invalid(Param, "can hold at most 16 pairs"sv);
    }
    if (Pair.value.get(Value)) {
      return invalid(Param, "can hold only strings"sv);
    }
    if (countChars(Pair.key) > MaxKeyChars ||
        countChars(Value) > MaxValueChars) {
      return invalid(Param, "can hold only keys of at most 64 characters and "
                            "values of at most 512"sv);
    }
    if (std::none_of(Out.begin(), Out.end(), [&](const auto &Other) {
          return Other.first == Pair.key;
        })) {
      Out.emplace_back(Pair.key, Value);
    }
  }
  return Out;
}

/// Reads the run id and the limits.
Checked<void> readCosmonic(object Root, const AgentOptions &Options,
                           std::chrono::milliseconds DefaultLimit,
                           std::chrono::milliseconds Grace, RunSpec &Spec) {
  std::optional<std::string_view> RunId;
  std::optional<uint64_t> Steps, Tokens, Seconds;
  EXPECTED_TRY(const auto Cosmonic, readField<object>(Root, "cosmonic"sv));
  if (Cosmonic) {
    EXPECTED_TRY(RunId,
                 readField<std::string_view>(*Cosmonic, "cosmonic.run_id"sv));
    EXPECTED_TRY(Steps, readField<uint64_t>(*Cosmonic, "cosmonic.max_steps"sv));
    EXPECTED_TRY(Tokens,
                 readField<uint64_t>(*Cosmonic, "cosmonic.max_total_tokens"sv));
    EXPECTED_TRY(Seconds, readField<uint64_t>(*Cosmonic,
                                              "cosmonic.max_duration_secs"sv));
    EXPECTED_TRY(readField<bool>(*Cosmonic, "cosmonic.extensions"sv));
  }

  if (RunId && (RunId->empty() || RunId->size() > MaxRunIdBytes)) {
    return invalid("cosmonic.run_id"sv, "must have 1 to 124 bytes"sv);
  }
  Spec.Options.RunId = RunId ? std::string(*RunId) : newRunId();

  if (Steps && *Steps > std::numeric_limits<uint32_t>::max()) {
    return invalid("cosmonic.max_steps"sv, "must fit in 32 bits"sv);
  }
  if (Steps) {
    Spec.Options.MaxSteps = static_cast<uint32_t>(*Steps);
  }
  Spec.Options.MaxSteps = smaller(Spec.Options.MaxSteps, Options.MaxSteps);
  Spec.Options.MaxTotalTokens = smaller(Tokens, Options.MaxTotalTokens);

  if (Seconds && (*Seconds < 1 || *Seconds > MaxCallerSeconds)) {
    return invalid("cosmonic.max_duration_secs"sv, "must be 1 to 3600"sv);
  }
  Spec.Grace = Grace;
  Spec.Limit = DefaultLimit;
  if (Options.MaxDurationSeconds) {
    Spec.Limit = std::chrono::seconds(*Options.MaxDurationSeconds);
  }
  if (Seconds) {
    Spec.Limit = std::min<std::chrono::milliseconds>(
        Spec.Limit, std::chrono::seconds(*Seconds));
  }
  if (Seconds || Options.MaxDurationSeconds) {
    Spec.Options.MaxDurationNs =
        static_cast<uint64_t>(Spec.Limit.count()) * 1000000U;
    Spec.Limit = std::min(Spec.Limit + Grace, MaxLimit);
  }
  return {};
}

} // namespace

cxx20::expected<RunRequest, HttpReply>
parseRunRequest(std::string_view Body, const AgentOptions &Options,
                std::chrono::milliseconds DefaultLimit,
                std::chrono::milliseconds Grace) {
  const auto Doc = JsonDoc::parse(Body);
  object Root;
  if (!Doc || Doc->root().get(Root)) {
    return cxx20::unexpected(
        errorReply(400, "invalid_json"sv,
                   Doc ? "the request body must be a JSON object"s
                       : fmt::format("the request body cannot be read: {}"sv,
                                     Doc.error())));
  }

  for (const auto Name : RefusedFields) {
    const auto Field = findField(Root, Name);
    array List;
    if (Field && (Field->get(List) || List.begin() != List.end())) {
      return cxx20::unexpected(
          errorReply(400, "unsupported_field"sv,
                     fmt::format("{} is not supported"sv, Name), Name));
    }
  }
  EXPECTED_TRY(const auto Background, readField<bool>(Root, "background"sv));
  if (Background.value_or(false)) {
    return cxx20::unexpected(errorReply(400, "unsupported_field"sv,
                                        "background is not supported"sv,
                                        "background"sv));
  }
  EXPECTED_TRY(readField<std::string_view>(Root, "model"sv));

  RunRequest Out;
  EXPECTED_TRY(Out.Spec.Text, readInput(Root));
  EXPECTED_TRY(const auto Stream, readField<bool>(Root, "stream"sv));
  Out.Stream = Stream.value_or(false);

  Out.Spec.Options.Instructions = Options.Instructions;
  EXPECTED_TRY(const auto Instructions,
               readField<std::string_view>(Root, "instructions"sv));
  if (Instructions && !Instructions->empty()) {
    auto &All = Out.Spec.Options.Instructions;
    if (All && !All->empty()) {
      *All += "\n\n"sv;
      *All += *Instructions;
    } else {
      All.emplace(*Instructions);
    }
  }

  EXPECTED_TRY(Out.Spec.Options.Effort, readEffort(Root, Options));
  EXPECTED_TRY(Out.Format, readFormat(Root));
  if (Out.Format) {
    Out.Spec.Options.Schema = Out.Format->Schema;
  }
  EXPECTED_TRY(Out.Metadata, readMetadata(Root));
  EXPECTED_TRY(readCosmonic(Root, Options, DefaultLimit, Grace, Out.Spec));
  return Out;
}

} // namespace Agent
} // namespace WasmEdge
