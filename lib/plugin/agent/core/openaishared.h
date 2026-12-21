// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "common/span.h"
#include "core/http.h"
#include "core/inference.h"
#include "core/models.h"
#include "core/provider.h"

#include <cstdint>
#include <optional>
#include <simdjson.h>
#include <string>
#include <string_view>
#include <vector>

namespace WasmEdge {
namespace Agent {

std::string dataUrl(const Attachment &A);
std::string cacheKeyHash(std::string_view Scope, std::string_view Key);
std::string toolArguments(const ToolArguments &Args);
// Tool result text: "Error: " first for an error, the texts joined by '\n'.
std::string toolResultText(const ToolResult &Result);
// Method, target, headers, key and traceparent of an OpenAI request.
void fillOpenAIHttp(PreparedRequest &P, const Url &Target,
                    const ModelHandle &Model, const ChatRequest &Request);

// The fields hold raw provider text. Pass it through safeText before it goes to
// an agent or the log.
struct OpenAIError {
  // Code is error.code, or error.type.
  std::string Code, Param;
  std::optional<std::string> Message;
};
// Empty fields for a body that is not a JSON error.
OpenAIError parseOpenAIError(std::string_view Body);
// Whether Fields holds the first segment of Param, such as tools of
// tools[0].type.
bool isOptionField(std::string_view Param,
                   Span<const std::string_view> Fields) noexcept;
RequestError classifyOpenAI(const ResponseHead &Head, std::string_view Body,
                            const std::optional<std::string> &Key,
                            Span<const std::string_view> OptionFields);
// An error object of a stream.
GenerationError openAIEventError(simdjson::dom::element Error,
                                 const std::optional<std::string> &Key);

struct RawCitation {
  // Offsets in code points. Start > End means none.
  uint32_t Start = 0, End = 0;
  std::optional<std::string> Url, Title;
};
RawCitation readUrlCitation(simdjson::dom::element Body,
                            const std::optional<std::string> &Key);
std::vector<Citation> resolveCitations(std::string_view Text,
                                       const std::vector<RawCitation> &Raw);

} // namespace Agent
} // namespace WasmEdge
