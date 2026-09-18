// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/component/random.h - Shared random -------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains what the 0.2 and 0.3 hosts of `wasi:random` share.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/errcode.h"
#include "common/hash.h"
#include "common/span.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/hostfunc.h"

#include <cstdint>
#include <tuple>

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

/// The most random bytes one call hands out: 0.3 answers with fewer, 0.2,
/// which must answer in full, traps.
inline constexpr uint64_t MaxRandomBytesPerCall = 64U << 20;

/// Fill Out from the random source of the system.
void fillSecure(Span<uint8_t> Out) noexcept;

/// Fill Out from the fast generator of the insecure interface.
void fillInsecure(Hash::RandomEngine &Engine, Span<uint8_t> Out) noexcept;

/// `random.get-random-u64: func() -> u64`
class GetRandomU64 : public Runtime::Component::HostFunction<GetRandomU64> {
public:
  Expect<uint64_t> body(const Runtime::Component::CallingFrame &Frame);
};

/// `insecure.get-insecure-random-u64: func() -> u64`
class GetInsecureRandomU64
    : public Runtime::Component::HostFunction<GetInsecureRandomU64> {
public:
  GetInsecureRandomU64(Hash::RandomEngine &Engine) noexcept : Engine(Engine) {}
  Expect<uint64_t> body(const Runtime::Component::CallingFrame &Frame);

private:
  Hash::RandomEngine &Engine;
};

/// `insecure-seed.get-insecure-seed: func() -> tuple<u64, u64>`; the seed
/// is drawn once, when the function is made.
class GetInsecureSeed
    : public Runtime::Component::HostFunction<GetInsecureSeed> {
public:
  GetInsecureSeed() noexcept;
  Expect<std::tuple<uint64_t, uint64_t>>
  body(const Runtime::Component::CallingFrame &Frame);

private:
  std::tuple<uint64_t, uint64_t> Seed;
};

} // namespace WasiComponent
} // namespace Host
} // namespace WasmEdge
