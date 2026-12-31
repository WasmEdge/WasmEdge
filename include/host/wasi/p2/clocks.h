// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/p2/clocks.h - wasi:clocks host -----------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the host component instances of `wasi:clocks@0.2.12`.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "common/errcode.h"
#include "host/wasi/component/clocks.h"
#include "host/wasi/p2/io.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/hostfunc.h"
#include "runtime/component/wit.h"
#include "runtime/instance/component/component.h"

#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WasiP2 {

/// `wall-clock` `datetime`
struct Datetime {
  /// The nanoseconds since the epoch, none when they do not fit.
  std::optional<uint64_t> getNanos() const noexcept {
    const uint64_t Limit = std::numeric_limits<uint64_t>::max();
    if (Seconds > (Limit - Nanoseconds) / 1000000000U) {
      return std::nullopt;
    }
    return Seconds * 1000000000U + Nanoseconds;
  }
  /// The datetime Nanos nanoseconds after the epoch.
  static Datetime fromNanos(uint64_t Nanos) noexcept {
    return Datetime{Nanos / 1000000000U,
                    static_cast<uint32_t>(Nanos % 1000000000U)};
  }

  uint64_t Seconds = 0;
  uint32_t Nanoseconds = 0;
};

} // namespace WasiP2
} // namespace Host

namespace Runtime {
namespace Component {

template <> struct Wit<Host::WasiP2::Datetime> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitRecord::type(Mint, {{"seconds", Wit<uint64_t>::type(Mint)},
                                  {"nanoseconds", Wit<uint32_t>::type(Mint)}});
  }
  static Host::WasiP2::Datetime from(const ComponentValVariant &Val) {
    auto Fields = WitRecord::fields(Val);
    return {Wit<uint64_t>::from(Fields[0]), Wit<uint32_t>::from(Fields[1])};
  }
  static ComponentValVariant into(Host::WasiP2::Datetime &&Time) noexcept {
    return WitRecord::into({Wit<uint64_t>::into(Time.Seconds),
                            Wit<uint32_t>::into(Time.Nanoseconds)});
  }
};

} // namespace Component
} // namespace Runtime

namespace Host {
namespace WasiP2 {

/// `wall-clock.now: func() -> datetime`
class WallNow : public Runtime::Component::HostFunction<WallNow> {
public:
  Expect<Datetime> body(const Runtime::Component::CallingFrame &Frame);
};

/// `wall-clock.resolution: func() -> datetime`
class WallResolution : public Runtime::Component::HostFunction<WallResolution> {
public:
  Expect<Datetime> body(const Runtime::Component::CallingFrame &Frame);
};

/// `monotonic-clock.subscribe-instant: func(when: instant) -> pollable`
class SubscribeInstant : public IoFunction<SubscribeInstant> {
public:
  static constexpr const char *ParamNames[] = {"when"};
  SubscribeInstant(IoHost &HostIo) noexcept : IoFunction(HostIo) {}
  Expect<Runtime::Component::Own<PollSource>>
  body(const Runtime::Component::CallingFrame &Frame, uint64_t When);
};

/// `monotonic-clock.subscribe-duration: func(when: duration) -> pollable`
class SubscribeDuration : public IoFunction<SubscribeDuration> {
public:
  static constexpr const char *ParamNames[] = {"when"};
  SubscribeDuration(IoHost &HostIo) noexcept : IoFunction(HostIo) {}
  Expect<Runtime::Component::Own<PollSource>>
  body(const Runtime::Component::CallingFrame &Frame, uint64_t When);
};

/// `wasi:clocks/wall-clock@0.2.12`
class WallClockInstance : public Runtime::Instance::ComponentInstance {
public:
  WallClockInstance();
};

/// `wasi:clocks/monotonic-clock@0.2.12`, over the pollables of `wasi:io`.
class MonotonicClockInstance : public Runtime::Instance::ComponentInstance {
public:
  MonotonicClockInstance(IoHost &HostIo);
};

/// The two instances of `wasi:clocks@0.2.12`.
std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newClocksInstances(IoHost &HostIo);

} // namespace WasiP2
} // namespace Host
} // namespace WasmEdge
