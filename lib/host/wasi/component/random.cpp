// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "host/wasi/component/random.h"

#include "common/defines.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <random>

#if WASMEDGE_OS_LINUX && !defined(__ANDROID__)
#include <sys/random.h>
#endif

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

namespace {

uint64_t getSecureU64() noexcept {
  std::array<uint8_t, sizeof(uint64_t)> Bytes;
  fillSecure(Bytes);
  uint64_t Value = 0;
  std::memcpy(&Value, Bytes.data(), sizeof(Value));
  return Value;
}

} // namespace

void fillSecure(Span<uint8_t> Out) noexcept {
  size_t Done = 0;
#if WASMEDGE_OS_MACOS || defined(__ANDROID__)
  ::arc4random_buf(Out.data(), Out.size());
  Done = Out.size();
#elif WASMEDGE_OS_LINUX
  // One call hands out a part of a long request.
  while (Done < Out.size()) {
    const auto Got = ::getrandom(Out.data() + Done, Out.size() - Done, 0);
    if (Got < 0 && errno != EINTR) {
      break;
    }
    Done += Got > 0 ? static_cast<size_t>(Got) : 0;
  }
#endif
  // The source of the standard library serves where no bulk call does.
  if (Done < Out.size()) {
    std::random_device Device;
    for (; Done < Out.size(); Done += sizeof(unsigned int)) {
      const unsigned int Word = Device();
      std::memcpy(Out.data() + Done, &Word,
                  std::min(sizeof(Word), Out.size() - Done));
    }
  }
}

void fillInsecure(Hash::RandomEngine &Engine, Span<uint8_t> Out) noexcept {
  for (size_t I = 0; I < Out.size(); I += sizeof(uint64_t)) {
    const uint64_t Word = Engine();
    std::memcpy(Out.data() + I, &Word, std::min(sizeof(Word), Out.size() - I));
  }
}

Expect<uint64_t> GetRandomU64::body(const Runtime::Component::CallingFrame &) {
  return getSecureU64();
}

Expect<uint64_t>
GetInsecureRandomU64::body(const Runtime::Component::CallingFrame &) {
  return Engine();
}

GetInsecureSeed::GetInsecureSeed() noexcept
    : Seed(getSecureU64(), getSecureU64()) {}

Expect<std::tuple<uint64_t, uint64_t>>
GetInsecureSeed::body(const Runtime::Component::CallingFrame &) {
  return Seed;
}

} // namespace WasiComponent
} // namespace Host
} // namespace WasmEdge
