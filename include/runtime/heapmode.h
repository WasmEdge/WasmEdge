// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/runtime/heapmode.h - Reference heap address mode ---------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the address mode of the reference heap.
///
//===----------------------------------------------------------------------===//
#pragma once

#include <cstdint>

namespace WasmEdge {
namespace Runtime {

/// Address mode of a heap.
enum class HeapMode : uint8_t {
  /// One reservation of 4 GiB and a guard for each region.
  Flat,
  /// A table of 1 MiB chunks for each region.
  Chunk,
};

} // namespace Runtime
} // namespace WasmEdge
