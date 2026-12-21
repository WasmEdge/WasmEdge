// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "host/framewait.h"

#include "system/poll.h"

#include <utility>
#include <vector>

namespace WasmEdge {
namespace Agent {

FrameWait::FrameWait(Runtime::Component::CallingFrame &Frame, AgentHost &Host,
                     std::function<bool()> Stop)
    : Frame(Frame), Host(Host), Stop(std::move(Stop)) {}

bool FrameWait::stopping() const noexcept {
  return (Stop && Stop()) || Host.callsCancelled();
}

WaitResult
FrameWait::wait(uint64_t Handle, bool Write,
                std::chrono::steady_clock::time_point Until) noexcept {
  if (Abort) {
    return WaitResult::Aborted;
  }
  if (!Cancel && (stopping() || Frame.isCancelled())) {
    Cancel = true;
  }
  if (Cancel) {
    return WaitResult::Cancelled;
  }
  std::vector<PollEntry> Entries{PollEntry{Handle, Write, false}};
  if (const uint64_t Wake = Host.cancelHandle(); Wake != UINT64_MAX) {
    Entries.push_back(PollEntry{Wake, false, false});
  }
  auto Res =
      Frame.waitAny([this]() { return stopping(); }, Until, std::move(Entries));
  if (!Res) {
    Abort = Res.error();
    return WaitResult::Aborted;
  }
  if (stopping() || Frame.isCancelled()) {
    Cancel = true;
    return WaitResult::Cancelled;
  }
  return WaitResult::Ready;
}

bool FrameWait::cancelled() const noexcept { return Cancel; }

std::optional<ErrCode> FrameWait::abortCode() const noexcept { return Abort; }

} // namespace Agent
} // namespace WasmEdge
