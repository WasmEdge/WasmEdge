// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "core/models.h"
#include "core/session.h"
#include "options/options.h"

#include <chrono>
#include <cstdio>

namespace WasmEdge {
namespace Agent {

struct RunnerIo {
  std::FILE *Out = stdout;
  std::FILE *Err = stderr;
  std::FILE *In = stdin;
  bool Terminal = false;
  /// The time after --max-duration at which the driver cancels the run. The
  /// driver gives up this time after it cancels a run at a deadline.
  std::chrono::milliseconds Grace = std::chrono::seconds(10);
  /// The time at which the driver cancels a run without --max-duration.
  std::chrono::milliseconds DefaultLimit = std::chrono::minutes(30);
};

/// Runs the command after the options and the session store are ready. Returns
/// the exit status.
int runAgent(const AgentOptions &Options, ModelRegistry Models,
             SessionStore &Session, RunnerIo Io);

} // namespace Agent
} // namespace WasmEdge
