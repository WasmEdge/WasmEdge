// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/system/wake.h - Wake source for other threads ------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the wake source that any OS thread signals.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/errcode.h"

#include <cstdint>

namespace WasmEdge {

/// A handle that any OS thread signals to wake a poll on it.
class WakeSource {
public:
  static Expect<WakeSource> create() noexcept;

  WakeSource(WakeSource &&Other) noexcept;
  WakeSource &operator=(WakeSource &&Other) noexcept;
  WakeSource(const WakeSource &) = delete;
  WakeSource &operator=(const WakeSource &) = delete;
  ~WakeSource() noexcept;

  /// Thread-safe and async-signal-safe. Signals before a drain merge.
  void signal() const noexcept;

  /// Clear the signals; true when at least one was pending.
  bool drain() const noexcept;

  /// The readable handle, for PollEntry and CallingFrame::waitReadable.
  uint64_t getHandle() const noexcept;

private:
  WakeSource(int ReadFd, int WriteFd) noexcept
      : ReadFd(ReadFd), WriteFd(WriteFd) {}
  void close() noexcept;

  int ReadFd = -1;
  int WriteFd = -1;
};

} // namespace WasmEdge
