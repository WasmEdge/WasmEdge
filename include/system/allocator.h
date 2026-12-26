// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/system/allocator.h - large memory allocator --------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the memory allocator for various operating systems.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/config.h"
#include "common/defines.h"
#include <cstdint>

namespace WasmEdge {

class Allocator {
public:
#if WASMEDGE_OS_WINDOWS || defined(HAVE_MMAP) && defined(__x86_64__) ||        \
    defined(__aarch64__) || (defined(__riscv) && __riscv_xlen == 64)
#define WASMEDGE_ALLOCATOR_IS_STABLE 1
#else
#define WASMEDGE_ALLOCATOR_IS_STABLE 0
#endif

  WASMEDGE_EXPORT static uint8_t *allocate(uint64_t PageCount) noexcept;

  WASMEDGE_EXPORT static uint8_t *resize(uint8_t *Pointer,
                                         uint64_t OldPageCount,
                                         uint64_t NewPageCount) noexcept;

  WASMEDGE_EXPORT static uint8_t *shrink(uint8_t *Pointer,
                                         uint64_t OldPageCount,
                                         uint64_t NewPageCount) noexcept;

  WASMEDGE_EXPORT static void release(uint8_t *Pointer,
                                      uint64_t PageCount) noexcept;

  static uint8_t *allocate_chunk(uint64_t Size) noexcept;
  static void release_chunk(uint8_t *Pointer, uint64_t Size) noexcept;
  static uint64_t chunk_page_size() noexcept;
  static bool set_chunk_executable(uint8_t *Pointer, uint64_t Size) noexcept;
  static bool set_chunk_readable(uint8_t *Pointer, uint64_t Size) noexcept;
  static bool set_chunk_readable_writable(uint8_t *Pointer,
                                          uint64_t Size) noexcept;
  static bool set_chunk_no_access(uint8_t *Pointer, uint64_t Size) noexcept;
  /// Result of reset_chunk.
  enum class ResetResult {
    /// The range keeps its access and reads as zero.
    Zeroed,
    /// The system cannot do it. The range is as it was.
    Unchanged,
    /// The range has no pages but stays reserved. It must not be used until
    /// a later recommit_chunk on it returns true.
    Decommitted,
  };
  /// Give the pages of a writable range back to the system and keep the
  /// range, which then reads as zero. The range always stays reserved.
  static ResetResult reset_chunk(uint8_t *Pointer, uint64_t Size) noexcept;
  /// Give pages again to a range that reset_chunk left decommitted. Returns
  /// true if the range is then writable and reads as zero.
  static bool recommit_chunk(uint8_t *Pointer, uint64_t Size) noexcept;

  /// Call `Fn(Data)` and return false if a memory allocation in it fails. Code
  /// built without exceptions can handle a failed allocation through it.
  WASMEDGE_EXPORT static bool tryAllocate(void (*Fn)(void *),
                                          void *Data) noexcept;
};

} // namespace WasmEdge
