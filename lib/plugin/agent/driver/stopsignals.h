// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "system/wake.h"

#include <signal.h>

#include <atomic>
#include <csignal>
#include <initializer_list>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Agent {

/// The handler of the signals that stop the command, while it lives. One
/// object at a time.
class StopSignals {
public:
  /// How many signals came. The next one signals Wake when it is 0, and ends
  /// the process with the status 130 when it is more. The owner can change it.
  static inline std::atomic<int> Count{0};
  /// A Count with which the next signal ends the process with the status 0.
  static constexpr int EndAtOnce = -1;

  /// Wake outlives this object.
  StopSignals(const WakeSource &Wake, std::initializer_list<int> Signals,
              int StartCount = 0);
  /// Waits for the handlers that still run on other threads.
  ~StopSignals() noexcept;
  StopSignals(const StopSignals &) = delete;
  StopSignals &operator=(const StopSignals &) = delete;

private:
  std::vector<std::pair<int, struct sigaction>> Saved;
};

/// Ignores SIGPIPE while it lives.
struct PipeSignalScope {
  void (*Saved)(int) = std::signal(SIGPIPE, SIG_IGN);
  ~PipeSignalScope() noexcept { std::signal(SIGPIPE, Saved); }
};

} // namespace Agent
} // namespace WasmEdge
