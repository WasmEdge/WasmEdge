// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/component/random.h - Random byte sources -------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the random byte sources of the 0.2 and 0.3 hosts.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/defines.h"
#include "common/hash.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

#if WASMEDGE_OS_LINUX && !defined(__ANDROID__)
#include <sys/random.h>
#endif

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

/// A guest may ask for any length; one call hands out at most this many:
/// 0.3 answers with fewer bytes, and 0.2, which must answer in full, traps.
inline constexpr uint64_t MaxRandomBytesPerCall = 64U << 20;

/// Fill Out from the random source of the system.
inline void fillSecure(std::vector<uint8_t> &Out) noexcept {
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
  std::random_device Device;
  for (; Done < Out.size(); Done += sizeof(unsigned int)) {
    const unsigned int Word = Device();
    std::memcpy(Out.data() + Done, &Word,
                std::min(sizeof(Word), Out.size() - Done));
  }
}

/// Fill Out from the fast generator of the insecure interface.
inline void fillInsecure(Hash::RandomEngine &Engine,
                         std::vector<uint8_t> &Out) noexcept {
  for (size_t I = 0; I < Out.size(); I += sizeof(uint64_t)) {
    const uint64_t Word = Engine();
    std::memcpy(Out.data() + I, &Word, std::min(sizeof(Word), Out.size() - I));
  }
}

inline uint64_t secureU64() noexcept {
  std::vector<uint8_t> Out(sizeof(uint64_t));
  fillSecure(Out);
  uint64_t Value = 0;
  std::memcpy(&Value, Out.data(), sizeof(Value));
  return Value;
}

} // namespace WasiComponent
} // namespace Host
} // namespace WasmEdge
