// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/executor/stopstate.h - Stop state of an invocation -------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the stop state of one invocation.
///
//===----------------------------------------------------------------------===//
#pragma once

#include <atomic>
#include <cstdint>

namespace WasmEdge {
namespace Executor {

class Producer;

/// Stop state of one invocation. A cancel of the invocation sets the flag. A
/// stop of its producer raises the generation, which stops each invocation with
/// an older start generation. A check consumes nothing, so a stopped invocation
/// stays stopped.
struct StopState {
  std::atomic<uint32_t> Flag{0};
  uint32_t Reserved = 0;
  /// Generation of the producer at the start of the invocation.
  uint64_t StartGeneration = 0;
  /// Generation of the producer, which is not null while the invocation runs.
  const std::atomic<uint64_t> *Generation = nullptr;
  /// The producer, which also has the waits of the invocation. Null only for
  /// the state of a component task that unwinds, which has its flag set.
  const Producer *Owner = nullptr;

  bool isStopped() const noexcept {
    return Flag.load(std::memory_order_acquire) != 0 ||
           Generation->load(std::memory_order_acquire) != StartGeneration;
  }
};

} // namespace Executor
} // namespace WasmEdge
