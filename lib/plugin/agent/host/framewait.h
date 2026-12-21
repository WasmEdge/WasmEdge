// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "common/errcode.h"
#include "core/net.h"
#include "host/host.h"
#include "runtime/component/callingframe.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>

namespace WasmEdge {
namespace Agent {

/// The waiter of a host task: parks the task in the executor until the
/// handle is ready, Stop holds, the calls of the host are cancelled, or the
/// task is cancelled.
class FrameWait final : public IoWait {
public:
  FrameWait(Runtime::Component::CallingFrame &Frame, AgentHost &Host,
            std::function<bool()> Stop);

  WaitResult
  wait(uint64_t Handle, bool Write,
       std::chrono::steady_clock::time_point Until) noexcept override;
  bool cancelled() const noexcept override;
  std::optional<ErrCode> abortCode() const noexcept override;

private:
  bool stopping() const noexcept;

  Runtime::Component::CallingFrame &Frame;
  AgentHost &Host;
  std::function<bool()> Stop;
  bool Cancel = false;
  std::optional<ErrCode> Abort;
};

} // namespace Agent
} // namespace WasmEdge
