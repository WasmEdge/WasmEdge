// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "host/wasi/p3/random.h"

#include <algorithm>

namespace WasmEdge {
namespace Host {
namespace WasiP3 {

Expect<std::vector<uint8_t>>
GetRandomBytes::body(const Runtime::Component::CallingFrame &,
                     uint64_t MaxLen) {
  std::vector<uint8_t> Out(static_cast<size_t>(
      std::min(MaxLen, WasiComponent::MaxRandomBytesPerCall)));
  WasiComponent::fillSecure(Out);
  return Out;
}

Expect<std::vector<uint8_t>>
GetInsecureRandomBytes::body(const Runtime::Component::CallingFrame &,
                             uint64_t MaxLen) {
  std::vector<uint8_t> Out(static_cast<size_t>(
      std::min(MaxLen, WasiComponent::MaxRandomBytesPerCall)));
  WasiComponent::fillInsecure(Engine, Out);
  return Out;
}

RandomInstance::RandomInstance()
    : ComponentInstance("wasi:random/random@0.3.3") {
  addHostFunc("get-random-bytes", std::make_unique<GetRandomBytes>());
  addHostFunc("get-random-u64",
              std::make_unique<WasiComponent::GetRandomU64>());
}

InsecureInstance::InsecureInstance()
    : ComponentInstance("wasi:random/insecure@0.3.3") {
  addHostFunc("get-insecure-random-bytes",
              std::make_unique<GetInsecureRandomBytes>(Engine));
  addHostFunc("get-insecure-random-u64",
              std::make_unique<WasiComponent::GetInsecureRandomU64>(Engine));
}

InsecureSeedInstance::InsecureSeedInstance()
    : ComponentInstance("wasi:random/insecure-seed@0.3.3") {
  addHostFunc("get-insecure-seed",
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

} // namespace WasiP3
} // namespace Host
} // namespace WasmEdge
