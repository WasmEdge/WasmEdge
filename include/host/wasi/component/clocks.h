// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/component/clocks.h - Shared clock reads --------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// The clock reads the 0.2 and 0.3 clocks share.
//===----------------------------------------------------------------------===//
#pragma once

#include "common/errcode.h"
#include "common/expected.h"
#include "host/wasi/clock.h"

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

/// The time of the clock Id in nanoseconds.
inline Expect<uint64_t> readClock(__wasi_clockid_t Id) noexcept {
  __wasi_timestamp_t Now = 0;
  if (auto Res = WASI::Clock::clockTimeGet(Id, 1, Now); !Res) {
    return Unexpect(ErrCode::Value::HostFuncError);
  }
  return static_cast<uint64_t>(Now);
}

/// The resolution of the clock Id in nanoseconds.
inline Expect<uint64_t> readResolution(__wasi_clockid_t Id) noexcept {
  __wasi_timestamp_t Resolution = 0;
  if (auto Res = WASI::Clock::clockResGet(Id, Resolution); !Res) {
    return Unexpect(ErrCode::Value::HostFuncError);
  }
  return static_cast<uint64_t>(Resolution);
}

/// The steady time Nanos from now, kept inside the range of the clock.
inline std::chrono::steady_clock::time_point
getSteadyDeadline(uint64_t Nanos) noexcept {
  const auto Now = std::chrono::steady_clock::now();
  const auto Room = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::time_point::max() - Now);
  return Now + std::chrono::nanoseconds(static_cast<int64_t>(std::min<uint64_t>(
                   Nanos, static_cast<uint64_t>(Room.count()))));
}

} // namespace WasiComponent
} // namespace Host
} // namespace WasmEdge
