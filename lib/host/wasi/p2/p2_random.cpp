// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/spdlog.h"
#include "host/wasi/p2/random.h"

#include <algorithm>

using namespace std::literals;

namespace WasmEdge {
namespace Host {
namespace WasiP2 {

Expect<std::vector<uint8_t>>
GetRandomBytes::body(const Runtime::Component::CallingFrame &, uint64_t Len) {
  // 0.2 hands out exactly Len bytes, or none beyond the bound of one call.
  if (Len > WasiComponent::MaxRandomBytesPerCall) {
    spdlog::error(ErrCode::Value::HostFuncError);
    spdlog::error("    {} random bytes asked for in one call, over {}"sv, Len,
                  WasiComponent::MaxRandomBytesPerCall);
    return Unexpect(ErrCode::Value::HostFuncError);
  }
  std::vector<uint8_t> Out(static_cast<size_t>(Len));
  WasiComponent::fillSecure(Out);
  return Out;
}

Expect<std::vector<uint8_t>>
GetInsecureRandomBytes::body(const Runtime::Component::CallingFrame &,
                             uint64_t Len) {
  if (Len > WasiComponent::MaxRandomBytesPerCall) {
    spdlog::error(ErrCode::Value::HostFuncError);
    spdlog::error("    {} random bytes asked for in one call, over {}"sv, Len,
                  WasiComponent::MaxRandomBytesPerCall);
    return Unexpect(ErrCode::Value::HostFuncError);
  }
  std::vector<uint8_t> Out(static_cast<size_t>(Len));
  WasiComponent::fillInsecure(Engine, Out);
  return Out;
}

RandomInstance::RandomInstance()
    : ComponentInstance("wasi:random/random@0.2.12") {
  addHostFunc("get-random-bytes", std::make_unique<GetRandomBytes>());
  addHostFunc("get-random-u64",
              std::make_unique<WasiComponent::GetRandomU64>());
}

InsecureInstance::InsecureInstance()
    : ComponentInstance("wasi:random/insecure@0.2.12") {
  addHostFunc("get-insecure-random-bytes",
              std::make_unique<GetInsecureRandomBytes>(Engine));
  addHostFunc("get-insecure-random-u64",
              std::make_unique<WasiComponent::GetInsecureRandomU64>(Engine));
}

InsecureSeedInstance::InsecureSeedInstance()
    : ComponentInstance("wasi:random/insecure-seed@0.2.12") {
  addHostFunc("insecure-seed",
              std::make_unique<WasiComponent::GetInsecureSeed>());
}

std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newRandomInstances() {
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Out;
  Out.push_back(std::make_unique<RandomInstance>());
  Out.push_back(std::make_unique<InsecureInstance>());
  Out.push_back(std::make_unique<InsecureSeedInstance>());
  return Out;
}

} // namespace WasiP2
} // namespace Host
} // namespace WasmEdge
