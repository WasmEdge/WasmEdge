// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "common/errcode.h"
#include "core/models.h"
#include "core/run.h"
#include "core/session.h"
#include "experimental/expected.hpp"
#include "options/options.h"
#include "system/wake.h"

#include <chrono>
#include <memory>
#include <optional>
#include <string>

namespace WasmEdge {
namespace Agent {

class ToolRegistry;

struct EngineError {
  /// Without the "wasmedge agent: " prefix.
  std::string Message;
  /// The exit status of the command.
  int Status = 1;
};

/// What a run reports. All calls come from the thread that drives the engine.
class RunSink {
public:
  virtual ~RunSink() noexcept = default;
  /// From here on cancelCalls reaches this run; an earlier call was for the
  /// run before.
  virtual void starting() = 0;
  virtual void accepted() = 0;
  /// Null when the agent gave no reason.
  virtual void refused(const StartError *Error) = 0;
  virtual void event(const RunEvent &Event) = 0;
  virtual void outcome(const RunOutcome &Outcome) = 0;
  virtual void error(const RunError &Error) = 0;
  virtual void droppedOutcome() = 0;
  /// The engine could not prepare the agent, so the run did not start.
  virtual void failed(const EngineError &Error) = 0;
  virtual void trapped(const ErrCode &Code) = 0;
  /// The wake source was signalled, before the engine cancels the run.
  virtual void woken() = 0;
  /// The deadline passed, before the engine cancels the run.
  virtual void deadlinePassed() = 0;
  /// The agent did not stop in the grace time.
  virtual void gaveUp() = 0;
};

struct RunSpec {
  /// The message, or the focus of a compaction. Empty only for a compaction.
  std::optional<std::string> Text;
  /// Only for an engine whose options have Compact set.
  bool Compact = false;
  RunOptions Options;
  /// The time after the start call at which the engine cancels the run.
  std::chrono::milliseconds Limit{};
  /// The time the agent then has.
  std::chrono::milliseconds Grace{};
};

/// An agent component with its host. One thread drives it; only cancelCalls
/// and stopGuest are for any thread.
class AgentEngine {
public:
  /// How long settle waits by default.
  static constexpr auto SettleTime = std::chrono::seconds(10);

  /// Loads and validates the agent. A signal of Wake cancels the run in
  /// progress. Options, Session and Wake outlive the engine.
  static cxx20::expected<std::unique_ptr<AgentEngine>, EngineError>
  create(const AgentOptions &Options, ModelRegistry Models,
         SessionStore &Session, const WakeSource &Wake);
  AgentEngine(const AgentEngine &) = delete;
  AgentEngine &operator=(const AgentEngine &) = delete;
  ~AgentEngine() noexcept;

  /// Once, before the first run. Instantiates the agent and checks the types
  /// of its exports. Tools can be null.
  cxx20::expected<void, EngineError> start(std::shared_ptr<ToolRegistry> Tools);
  /// After start succeeded. Runs until the outcome is known or the run failed.
  /// False when this engine can take no more runs.
  bool run(const RunSpec &Spec, RunSink &Sink);
  /// After a run that returned true. Waits up to Time for the tasks of the
  /// agent; false after a trap or stopGuest.
  bool settle(RunSink &Sink, std::chrono::milliseconds Time = SettleTime);

  /// Ends the host calls that the agent waits for in this run.
  void cancelCalls() noexcept;
  /// Ends the agent at its next branch, call or return. A run that was
  /// accepted gives up, and so does settle. An agent that waits in a host call
  /// before it accepts the run stays there. The engine takes no more runs.
  void stopGuest() noexcept;

private:
  struct State;
  explicit AgentEngine(std::unique_ptr<State> S) noexcept;

  std::unique_ptr<State> S;
};

/// A random UUID.
std::string newRunId();

} // namespace Agent
} // namespace WasmEdge
