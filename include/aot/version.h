// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/aot/version.h - version definition -----------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the binary version signature of WasmEdge.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "runtime/heapmode.h"

#include <cstdint>
#include <optional>

namespace WasmEdge {
namespace AOT {

static inline constexpr const uint32_t kBinaryVersion [[maybe_unused]] = 5;

/// Flag in the version word of a binary that decodes flat mode offsets.
static inline constexpr const uint32_t kFlatModeVersion [[maybe_unused]] =
    UINT32_C(1) << 30;

/// Flag in the version word of a binary that decodes chunk mode offsets.
static inline constexpr const uint32_t kChunkModeVersion [[maybe_unused]] =
    UINT32_C(1) << 31;

/// Version word of a binary whose code decodes offsets of a heap in `Mode`,
/// or of a binary that decodes no offset if `Mode` is empty.
inline uint32_t
getBinaryVersion(std::optional<Runtime::HeapMode> Mode) noexcept {
  if (!Mode) {
    return kBinaryVersion;
  }
  return kBinaryVersion |
         (*Mode == Runtime::HeapMode::Chunk ? kChunkModeVersion
                                            : kFlatModeVersion);
}

/// Whether `Version` is the version word of a binary of this runtime, for
/// either heap mode or for none.
inline bool isBinaryVersion(uint32_t Version) noexcept {
  return Version == kBinaryVersion ||
         Version == (kBinaryVersion | kFlatModeVersion) ||
         Version == (kBinaryVersion | kChunkModeVersion);
}

/// Whether a binary with the version word `Version` needs the heap mode of
/// this process to match.
inline bool needsHeapMode(uint32_t Version) noexcept {
  return (Version & (kFlatModeVersion | kChunkModeVersion)) != 0;
}

} // namespace AOT
} // namespace WasmEdge
