// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/component/clocks.h - Shared clocks -------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains what the 0.2 and 0.3 hosts of `wasi:clocks` share.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/errcode.h"
#include "host/wasi/clock.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/hostfunc.h"

#include <chrono>
#include <cstdint>

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

/// The time of the clock ClockId in nanoseconds.
Expect<uint64_t> getClockTime(__wasi_clockid_t ClockId) noexcept;

/// The resolution of the clock ClockId in nanoseconds.
Expect<uint64_t> getClockResolution(__wasi_clockid_t ClockId) noexcept;

/// The steady time Nanos from now, kept inside the range of the clock.
std::chrono::steady_clock::time_point
getSteadyDeadline(uint64_t Nanos) noexcept;

/// `monotonic-clock.now`
class MonotonicNow : public Runtime::Component::HostFunction<MonotonicNow> {
public:
  Expect<uint64_t> body(const Runtime::Component::CallingFrame &Frame);
};

/// `monotonic-clock.get-resolution`; `resolution` in 0.2.
class MonotonicResolution
    : public Runtime::Component::HostFunction<MonotonicResolution> {
public:
  Expect<uint64_t> body(const Runtime::Component::CallingFrame &Frame);
};

} // namespace WasiComponent
} // namespace Host
} // namespace WasmEdge
