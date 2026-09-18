// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/p3/clocks.h - wasi:clocks host -----------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the host component instances of `wasi:clocks@0.3.3`.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "common/errcode.h"
#include "host/wasi/component/clocks.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/hostfunc.h"
#include "runtime/component/wit.h"
#include "runtime/instance/component/component.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WasiP3 {

/// `system-clock` `instant`
struct Instant {
  /// The nanoseconds since the epoch, none when they do not fit: an instant
  /// before the epoch, or too far after it.
  std::optional<uint64_t> getNanos() const noexcept;
  /// The instant Nanos nanoseconds after the epoch.
  static Instant fromNanos(uint64_t Nanos) noexcept {
    return Instant{static_cast<int64_t>(Nanos / 1000000000U),
                   static_cast<uint32_t>(Nanos % 1000000000U)};
  }

  int64_t Seconds = 0;
  uint32_t Nanoseconds = 0;
};

} // namespace WasiP3
} // namespace Host

namespace Runtime {
namespace Component {

template <> struct Wit<Host::WasiP3::Instant> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitRecord::type(Mint, {{"seconds", Wit<int64_t>::type(Mint)},
                                  {"nanoseconds", Wit<uint32_t>::type(Mint)}});
  }
  static Host::WasiP3::Instant from(const ComponentValVariant &Val) {
    auto Fields = WitRecord::fields(Val);
    return {Wit<int64_t>::from(Fields[0]), Wit<uint32_t>::from(Fields[1])};
  }
  static ComponentValVariant into(Host::WasiP3::Instant &&Time) noexcept {
    return WitRecord::into({Wit<int64_t>::into(Time.Seconds),
                            Wit<uint32_t>::into(Time.Nanoseconds)});
  }
};

} // namespace Component
} // namespace Runtime

namespace Host {
namespace WasiP3 {

/// `monotonic-clock.wait-until: async func(when: mark)`
class MonotonicWaitUntil
    : public Runtime::Component::HostFunction<MonotonicWaitUntil> {
public:
  static constexpr const char *ParamNames[] = {"when"};
  MonotonicWaitUntil() : HostFunction(/*Async=*/true) {}
  Expect<Runtime::Component::Later<void>>
  body(const Runtime::Component::CallingFrame &Frame, uint64_t When);
};

/// `monotonic-clock.wait-for: async func(how-long: duration)`
class MonotonicWaitFor
    : public Runtime::Component::HostFunction<MonotonicWaitFor> {
public:
  static constexpr const char *ParamNames[] = {"how-long"};
  MonotonicWaitFor() : HostFunction(/*Async=*/true) {}
  Expect<Runtime::Component::Later<void>>
  body(const Runtime::Component::CallingFrame &Frame, uint64_t HowLong);
};

/// `system-clock.now: func() -> instant`
class SystemNow : public Runtime::Component::HostFunction<SystemNow> {
public:
  Expect<Instant> body(const Runtime::Component::CallingFrame &Frame);
};

/// `system-clock.get-resolution: func() -> duration`
class SystemResolution
    : public Runtime::Component::HostFunction<SystemResolution> {
public:
  Expect<uint64_t> body(const Runtime::Component::CallingFrame &Frame);
};

/// `wasi:clocks/types@0.3.3`: type-only, `duration` is u64 nanoseconds.
class ClocksTypesInstance : public Runtime::Instance::ComponentInstance {
public:
  ClocksTypesInstance();
};

/// `wasi:clocks/monotonic-clock@0.3.3`
class MonotonicClockInstance : public Runtime::Instance::ComponentInstance {
public:
  MonotonicClockInstance();
};

/// `wasi:clocks/system-clock@0.3.3`
class SystemClockInstance : public Runtime::Instance::ComponentInstance {
public:
  SystemClockInstance();
};

/// The three instances of `wasi:clocks@0.3.3`, `types` first.
std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newClocksInstances();

} // namespace WasiP3
} // namespace Host
} // namespace WasmEdge
