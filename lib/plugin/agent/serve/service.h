// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "core/models.h"
#include "core/session.h"
#include "driver/engine.h"
#include "options/options.h"
#include "serve/httpserver.h"
#include "system/wake.h"
#include "tools/registry.h"

#include <chrono>
#include <cstddef>
#include <functional>
#include <optional>
#include <string>

namespace WasmEdge {
namespace Agent {

/// The environment variable of the command that holds ServeOptions::Token.
inline constexpr const char *TokenVariable = "WASMEDGE_AGENT_SERVE_TOKEN";

struct ServeOptions {
  ServeAddress Address;
  std::optional<std::string> Token;
  ServerLimits Limits;
  /// The limit of a run for which neither side gives a duration.
  std::chrono::milliseconds DefaultLimit = std::chrono::minutes(30);
  /// From a stop to ComponentVM::stop, and from there to the exit.
  std::chrono::milliseconds StopGrace{10000}, ExitGrace{10000};
  /// How long the answer to a stop request waits for the end of the run.
  std::chrono::milliseconds StopWait{10000};
  /// How long the agent can go on after the end of a run.
  std::chrono::milliseconds SettleTime = AgentEngine::SettleTime;
  /// The deadline of a tool call.
  std::chrono::milliseconds ToolDeadline = ToolRegistry::Deadline;
  size_t MaxOverdueWorkers = 16;
  /// Called with the bound address once the server accepts requests.
  std::function<void(const ServeAddress &)> Ready;
};

/// Serves until Stop is signalled. Returns the exit status. Ends the process
/// with 1 when an agent does not end ExitGrace after it was stopped by force.
int serveAgent(const AgentOptions &Options, ServeOptions Serve,
               ModelRegistry Models, SessionStore &Session,
               const WakeSource &Stop);

} // namespace Agent
} // namespace WasmEdge
