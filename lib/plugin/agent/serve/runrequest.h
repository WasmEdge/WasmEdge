// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "driver/engine.h"
#include "experimental/expected.hpp"
#include "options/options.h"
#include "serve/httprequest.h"

#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Agent {

/// The json_schema format of the reply.
struct SchemaFormat {
  std::string Name;
  std::string Schema; // JSON
  std::optional<std::string> Description;
  std::optional<bool> Strict;
};

struct RunRequest {
  RunSpec Spec;
  bool Stream = false;
  std::optional<SchemaFormat> Format;
  std::vector<std::pair<std::string, std::string>> Metadata;
};

/// Translates the body of POST /v1/responses. The error is a reply with 400.
/// Options supplies the defaults and the ceilings. DefaultLimit applies when
/// neither side gives a duration, and is the ceiling when Options has none.
/// When the agent is told a duration, the limit of the run is Grace longer, so
/// that the agent can stop by itself first.
cxx20::expected<RunRequest, HttpReply>
parseRunRequest(std::string_view Body, const AgentOptions &Options,
                std::chrono::milliseconds DefaultLimit,
                std::chrono::milliseconds Grace);

} // namespace Agent
} // namespace WasmEdge
