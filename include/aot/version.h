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

#include "common/spdlog.h"
#include "runtime/refheap.h"

#include <cstdint>
#include <string_view>

namespace WasmEdge {
namespace AOT {

static inline constexpr const uint32_t kBinaryVersion [[maybe_unused]] = 5;

/// Flag in the version word of a binary that decodes chunk mode offsets.
static inline constexpr const uint32_t kChunkModeVersion [[maybe_unused]] =
    UINT32_C(1) << 31;

/// Version word of a binary whose code decodes offsets of a heap in `Mode`.
inline uint32_t getBinaryVersion(Runtime::HeapMode Mode) noexcept {
  return Mode == Runtime::HeapMode::Chunk ? kBinaryVersion | kChunkModeVersion
                                          : kBinaryVersion;
}

/// Log why a binary of version `Binary` does not load in a process whose
/// binaries have version `Host`, if the two differ only in the heap mode.
inline void logHeapModeMismatch(uint32_t Binary, uint32_t Host) noexcept {
  using namespace std::literals;
  if ((Binary ^ Host) != kChunkModeVersion) {
    return;
  }
  auto Name = [](uint32_t Version) {
    return (Version & kChunkModeVersion) != 0 ? "chunk"sv : "flat"sv;
  };
  spdlog::error(
      "    The binary decodes {} mode heap offsets, and this process uses {} mode."sv,
      Name(Binary), Name(Host));
}

/// Version word of a binary for the heap mode of this runtime.
inline uint32_t getBinaryVersion() noexcept {
  return getBinaryVersion(Runtime::RefHeap::getDefaultMode());
}

} // namespace AOT
} // namespace WasmEdge
