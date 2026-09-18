// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "host/wasi/component/clocks.h"

#include <algorithm>

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

Expect<uint64_t> getClockTime(__wasi_clockid_t ClockId) noexcept {
  __wasi_timestamp_t Now = 0;
  if (auto Res = WASI::Clock::clockTimeGet(ClockId, 1, Now); !Res) {
    return Unexpect(ErrCode::Value::HostFuncError);
  }
  return static_cast<uint64_t>(Now);
}

Expect<uint64_t> getClockResolution(__wasi_clockid_t ClockId) noexcept {
  __wasi_timestamp_t Resolution = 0;
  if (auto Res = WASI::Clock::clockResGet(ClockId, Resolution); !Res) {
    return Unexpect(ErrCode::Value::HostFuncError);
  }
  return static_cast<uint64_t>(Resolution);
}

std::chrono::steady_clock::time_point
getSteadyDeadline(uint64_t Nanos) noexcept {
  const auto Now = std::chrono::steady_clock::now();
  const auto Room = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::time_point::max() - Now);
  return Now + std::chrono::nanoseconds(static_cast<int64_t>(std::min<uint64_t>(
                   Nanos, static_cast<uint64_t>(Room.count()))));
}

Expect<uint64_t> MonotonicNow::body(const Runtime::Component::CallingFrame &) {
  return getClockTime(__WASI_CLOCKID_MONOTONIC);
}

Expect<uint64_t>
MonotonicResolution::body(const Runtime::Component::CallingFrame &) {
  return getClockResolution(__WASI_CLOCKID_MONOTONIC);
}

} // namespace WasiComponent
} // namespace Host
} // namespace WasmEdge
