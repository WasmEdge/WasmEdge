// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "host/wasi/p2/clocks.h"

#include <memory>

namespace WasmEdge {
namespace Host {
namespace WasiP2 {

Expect<Datetime> WallNow::body(const Runtime::Component::CallingFrame &) {
  EXPECTED_TRY(const uint64_t Now,
               WasiComponent::getClockTime(__WASI_CLOCKID_REALTIME));
  return Datetime::fromNanos(Now);
}

Expect<Datetime>
WallResolution::body(const Runtime::Component::CallingFrame &) {
  EXPECTED_TRY(const uint64_t Resolution,
               WasiComponent::getClockResolution(__WASI_CLOCKID_REALTIME));
  return Datetime::fromNanos(Resolution);
}

Expect<Runtime::Component::Own<PollSource>>
SubscribeInstant::body(const Runtime::Component::CallingFrame &,
                       uint64_t When) {
  return Runtime::Component::Own<PollSource>{
      Io.getPollables().add(std::make_unique<DeadlineSource>(When))};
}

Expect<Runtime::Component::Own<PollSource>>
SubscribeDuration::body(const Runtime::Component::CallingFrame &,
                        uint64_t When) {
  EXPECTED_TRY(const uint64_t Now,
               WasiComponent::getClockTime(__WASI_CLOCKID_MONOTONIC));
  const uint64_t Deadline = When > UINT64_MAX - Now ? UINT64_MAX : Now + When;
  return Runtime::Component::Own<PollSource>{
      Io.getPollables().add(std::make_unique<DeadlineSource>(Deadline))};
}

WallClockInstance::WallClockInstance()
    : ComponentInstance("wasi:clocks/wall-clock@0.2.12") {
  exportType(
      "datetime",
      Runtime::Component::Wit<Datetime>::type(getTypeMinter()).getTypeIndex());
  addHostFunc("now", std::make_unique<WallNow>());
  addHostFunc("resolution", std::make_unique<WallResolution>());
}

MonotonicClockInstance::MonotonicClockInstance(IoHost &HostIo)
    : ComponentInstance("wasi:clocks/monotonic-clock@0.2.12") {
  exportType("pollable",
             addSharedResourceType<PollSource>(HostIo.PollableType));
  const auto Mint = getTypeMinter();
  exportType("instant", Mint.primDefType(PrimValType::U64).getTypeIndex());
  exportType("duration", Mint.primDefType(PrimValType::U64).getTypeIndex());
  addHostFunc("now", std::make_unique<WasiComponent::MonotonicNow>());
  addHostFunc("resolution",
              std::make_unique<WasiComponent::MonotonicResolution>());
  addHostFunc("subscribe-instant", std::make_unique<SubscribeInstant>(HostIo));
  addHostFunc("subscribe-duration",
              std::make_unique<SubscribeDuration>(HostIo));
}

std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newClocksInstances(IoHost &HostIo) {
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Out;
  Out.push_back(std::make_unique<WallClockInstance>());
  Out.push_back(std::make_unique<MonotonicClockInstance>(HostIo));
  return Out;
}

} // namespace WasiP2
} // namespace Host
} // namespace WasmEdge
