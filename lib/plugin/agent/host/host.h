// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "core/models.h"
#include "core/session.h"
#include "runtime/component/hostfunc.h"
#include "runtime/instance/component/component.h"
#include "system/wake.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace WasmEdge {
namespace Agent {

class ToolRegistry;

/// The state that the instance sets of both lines share, for one session.
class AgentHost {
public:
  /// The model handles that the agent holds, by resource representation.
  using ModelTable =
      Runtime::Component::ResourceTable<const ModelHandle,
                                        std::shared_ptr<const ModelHandle>>;

  AgentHost(ModelRegistry Models, SessionStore &Session, std::string CacheScope,
            bool DiscardOutput = false);
  ~AgentHost() noexcept;

  ModelRegistry &models() noexcept { return Models; }
  SessionStore &session() noexcept { return Session; }
  const std::string &cacheScope() const noexcept { return CacheScope; }
  /// Whether text of the agent stays out of the log.
  bool discardsOutput() const noexcept { return DiscardOutput; }
  ModelTable &modelHandles() noexcept { return Handles; }
  /// The tools that tools.list and tools.call serve; null when no tool was
  /// given.
  void setTools(std::shared_ptr<ToolRegistry> Registry) noexcept;
  ToolRegistry *tools() noexcept { return Tools.get(); }

  /// Clears the cancel flag and drains the cancel wake, before each run.
  void beginRun();
  /// Any thread. Sets the cancel flag and signals the cancel wake.
  void cancelCalls() noexcept;
  bool callsCancelled() const noexcept;
  /// The thread that pumps the store, between pumps. Cancels the calls once
  /// the outcome of the run is read; host writes that no reader takes and
  /// follow writers then stop too, at the next pump.
  void endRun() noexcept;
  bool runEnded() const noexcept;
  /// The readable handle of the cancel wake, or UINT64_MAX when the wake
  /// source could not open.
  uint64_t cancelHandle() const noexcept;

  /// The instance sets of both lines, in registration order. They keep this
  /// object alive by reference only.
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
  newInstances();

private:
  ModelRegistry Models;
  SessionStore &Session;
  std::string CacheScope;
  bool DiscardOutput;
  ModelTable Handles;
  std::shared_ptr<ToolRegistry> Tools;
  std::atomic<bool> Cancelled{false};
  std::atomic<bool> Ended{false};
  std::optional<WakeSource> CancelWake;
};

} // namespace Agent
} // namespace WasmEdge
