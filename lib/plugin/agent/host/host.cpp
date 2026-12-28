// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "host/host.h"

#include "host/instances.h"
#include "tools/registry.h"
#include "wit/lines.h"

#include <utility>

namespace WasmEdge {
namespace Agent {

AgentHost::AgentHost(ModelRegistry Models, SessionStore &Session,
                     std::string CacheScope, bool DiscardOutput)
    : Models(std::move(Models)), Session(Session),
      CacheScope(std::move(CacheScope)), DiscardOutput(DiscardOutput) {
  if (auto Wake = WakeSource::create()) {
    CancelWake.emplace(std::move(*Wake));
  }
}

AgentHost::~AgentHost() noexcept = default;

void AgentHost::setTools(std::shared_ptr<ToolRegistry> Registry) noexcept {
  Tools = std::move(Registry);
}

void AgentHost::beginRun() {
  Cancelled.store(false, std::memory_order_release);
  Ended.store(false, std::memory_order_release);
  if (CancelWake) {
    CancelWake->drain();
  }
}

void AgentHost::cancelCalls() noexcept {
  Cancelled.store(true, std::memory_order_release);
  if (CancelWake) {
    CancelWake->signal();
  }
}

bool AgentHost::callsCancelled() const noexcept {
  return Cancelled.load(std::memory_order_acquire);
}

void AgentHost::endRun() noexcept {
  Ended.store(true, std::memory_order_release);
  cancelCalls();
}

bool AgentHost::runEnded() const noexcept {
  return Ended.load(std::memory_order_acquire);
}

uint64_t AgentHost::cancelHandle() const noexcept {
  return CancelWake ? CancelWake->getHandle() : UINT64_MAX;
}

std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
AgentHost::newInstances() {
  auto Insts = newLineInstances<Line04>(*this);
  for (auto &Inst : newLineInstances<Line05>(*this)) {
    Insts.push_back(std::move(Inst));
  }
  return Insts;
}

} // namespace Agent
} // namespace WasmEdge
