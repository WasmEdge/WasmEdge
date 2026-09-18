// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/p3/random.h - wasi:random host -----------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the host component instances of `wasi:random@0.3.3`.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/errcode.h"
#include "common/hash.h"
#include "host/wasi/component/random.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/hostfunc.h"
#include "runtime/instance/component/component.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WasiP3 {

/// `random.get-random-bytes: func(max-len: u64) -> list<u8>`
class GetRandomBytes : public Runtime::Component::HostFunction<GetRandomBytes> {
public:
  static constexpr const char *ParamNames[] = {"max-len"};
  Expect<std::vector<uint8_t>> body(Runtime::Component::CallingFrame &Frame,
                                    uint64_t MaxLen);
};

/// `insecure.get-insecure-random-bytes: func(max-len: u64) -> list<u8>`
class GetInsecureRandomBytes
    : public Runtime::Component::HostFunction<GetInsecureRandomBytes> {
public:
  static constexpr const char *ParamNames[] = {"max-len"};
  GetInsecureRandomBytes(Hash::RandomEngine &Engine) noexcept
      : Engine(Engine) {}
  Expect<std::vector<uint8_t>> body(Runtime::Component::CallingFrame &Frame,
                                    uint64_t MaxLen);

private:
  Hash::RandomEngine &Engine;
};

/// `wasi:random/random@0.3.3`
class RandomInstance : public Runtime::Instance::ComponentInstance {
public:
  RandomInstance();
};

/// `wasi:random/insecure@0.3.3`, over its own fast generator.
class InsecureInstance : public Runtime::Instance::ComponentInstance {
public:
  InsecureInstance();

private:
  Hash::RandomEngine Engine;
};

/// `wasi:random/insecure-seed@0.3.3`
class InsecureSeedInstance : public Runtime::Instance::ComponentInstance {
public:
  InsecureSeedInstance();
};

/// The three instances of `wasi:random@0.3.3`.
std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newRandomInstances();

} // namespace WasiP3
} // namespace Host
} // namespace WasmEdge
