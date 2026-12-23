// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "core/models.h"
#include "core/provider.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace WasmEdge {
namespace Agent {

std::unique_ptr<ProviderCodec>
makeResponsesCodec(std::shared_ptr<const ModelHandle> Model);
// The frame of a replayed block, bound to the model and its server.
std::string makeResponsesFrame(const ModelHandle &Model,
                               std::string_view BlockJson);
// The minified block, or std::nullopt for any frame that does not match.
std::optional<std::string> openResponsesFrame(const ModelHandle &Model,
                                              std::string_view Frame);

// What a refused Responses request means for an alias with api=auto.
enum class Fallback : uint8_t {
  // The error goes to the agent.
  No,
  // The server has no Responses API.
  Remember,
  // The server refuses a field that the host sets. Only an accepted Chat
  // Completions request shows that the fault is not in the request.
  RememberIfWorks,
  // The server refuses a field that the agent controls, or names no field.
  // Only this request goes to Chat Completions.
  Once
};
Fallback responsesFallback(bool CustomServer, uint16_t Status,
                           std::string_view Body);

} // namespace Agent
} // namespace WasmEdge
