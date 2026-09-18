// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "host/wasi/p3/clocks.h"

#include <chrono>
#include <limits>
#include <memory>
#include <utility>

namespace WasmEdge {
namespace Host {
namespace WasiP3 {

std::optional<uint64_t> Instant::getNanos() const noexcept {
  if (Seconds < 0) {
    const uint64_t Back = static_cast<uint64_t>(-(Seconds + 1)) + 1;
    if (Back > 4 || Back * 1000000000U > Nanoseconds) {
      return std::nullopt;
    }
    return Nanoseconds - Back * 1000000000U;
  }
  const uint64_t Limit = std::numeric_limits<uint64_t>::max();
  if (static_cast<uint64_t>(Seconds) > (Limit - Nanoseconds) / 1000000000U) {
    return std::nullopt;
  }
  return static_cast<uint64_t>(Seconds) * 1000000000U + Nanoseconds;
}

Expect<void> MonotonicWaitUntil::body(Runtime::Component::CallingFrame &Frame,
                                      uint64_t When) {
  EXPECTED_TRY(const uint64_t Now,
               WasiComponent::getClockTime(__WASI_CLOCKID_MONOTONIC));
  if (When <= Now) {
    return {};
  }
  return Frame.waitAny(nullptr, WasiComponent::getSteadyDeadline(When - Now),
                       {});
}

Expect<void> MonotonicWaitFor::body(Runtime::Component::CallingFrame &Frame,
                                    uint64_t HowLong) {
  if (HowLong == 0) {
    return {};
  }
  return Frame.waitAny(nullptr, WasiComponent::getSteadyDeadline(HowLong), {});
}

Expect<Instant> SystemNow::body(Runtime::Component::CallingFrame &) {
  EXPECTED_TRY(const uint64_t Now,
               WasiComponent::getClockTime(__WASI_CLOCKID_REALTIME));
  return Instant::fromNanos(Now);
}

Expect<uint64_t> SystemResolution::body(Runtime::Component::CallingFrame &) {
  return WasiComponent::getClockResolution(__WASI_CLOCKID_REALTIME);
}

ClocksTypesInstance::ClocksTypesInstance()
    : ComponentInstance("wasi:clocks/types@0.3.3") {
  exportType("duration",
             getTypeMinter().primDefType(PrimValType::U64).getTypeIndex());
}

MonotonicClockInstance::MonotonicClockInstance()
    : ComponentInstance("wasi:clocks/monotonic-clock@0.3.3") {
  exportType("duration",
             getTypeMinter().primDefType(PrimValType::U64).getTypeIndex());
  exportType("mark",
             getTypeMinter().primDefType(PrimValType::U64).getTypeIndex());
  addHostFunc("now", std::make_unique<WasiComponent::MonotonicNow>());
  addHostFunc("get-resolution",
              std::make_unique<WasiComponent::MonotonicResolution>());
  addHostFunc("wait-until", std::make_unique<MonotonicWaitUntil>());
  addHostFunc("wait-for", std::make_unique<MonotonicWaitFor>());
}

SystemClockInstance::SystemClockInstance()
    : ComponentInstance("wasi:clocks/system-clock@0.3.3") {
  exportType("duration",
             getTypeMinter().primDefType(PrimValType::U64).getTypeIndex());
  const auto InstantType =
      Runtime::Component::Wit<Instant>::type(getTypeMinter());
  exportType("instant", InstantType.getTypeIndex());
  addHostFunc("now", std::make_unique<SystemNow>());
  addHostFunc("get-resolution", std::make_unique<SystemResolution>());
}

std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newClocksInstances() {
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Out;
  Out.push_back(std::make_unique<ClocksTypesInstance>());
  Out.push_back(std::make_unique<MonotonicClockInstance>());
  Out.push_back(std::make_unique<SystemClockInstance>());
  return Out;
}

} // namespace WasiP3
} // namespace Host
} // namespace WasmEdge
