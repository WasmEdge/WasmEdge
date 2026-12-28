// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "driver/stopsignals.h"

#include <thread>
#include <unistd.h>

namespace WasmEdge {
namespace Agent {

namespace {

std::atomic<const WakeSource *> SignalWake{nullptr};
/// The handlers that can hold the value of SignalWake.
std::atomic<int> Running{0};

void onSignal(int) {
  Running.fetch_add(1);
  if (StopSignals::Count.fetch_add(1) > 0) {
    ::_exit(130);
  }
  if (const auto *Wake = SignalWake.load()) {
    Wake->signal();
  }
  Running.fetch_sub(1);
}

} // namespace

StopSignals::StopSignals(const WakeSource &Wake,
                         std::initializer_list<int> Signals) {
  Saved.reserve(Signals.size());
  Count.store(0);
  SignalWake.store(&Wake);
  struct sigaction Action = {};
  Action.sa_handler = onSignal;
  sigemptyset(&Action.sa_mask);
  Action.sa_flags = SA_RESTART;
  for (const int Signal : Signals) {
    struct sigaction Old = {};
    if (::sigaction(Signal, &Action, &Old) == 0) {
      Saved.emplace_back(Signal, Old);
    }
  }
}

StopSignals::~StopSignals() noexcept {
  for (const auto &[Signal, Old] : Saved) {
    ::sigaction(Signal, &Old, nullptr);
  }
  SignalWake.store(nullptr);
  // A handler on this thread returns before the loop goes on, so the loop waits
  // only for other threads.
  while (Running.load() != 0) {
    std::this_thread::yield();
  }
}

} // namespace Agent
} // namespace WasmEdge
