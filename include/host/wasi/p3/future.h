// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/p3/future.h - Status futures -------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the status future resolution of the 0.3 hosts and the
/// query for a stream or future end the guest dropped.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "executor/component/executor.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/wit.h"
#include "runtime/instance/component/component.h"

#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WasiP3 {

/// Write Value to the future Done from a detached host task: for a host
/// function that returns the future, which is read only after its return.
template <typename T>
void spawnFutureWrite(Runtime::Component::CallingFrame &Frame, uint32_t Done,
                      T Value) noexcept {
  Frame.getExecutor().spawnStreamWrite(
      Frame, Done, Runtime::Component::Wit<T>::into(std::move(Value)));
}

/// Write Val to the future Done and drop the end: the last step of a
/// detached host task, which waits here for the reader.
inline Expect<void> writeFuture(Runtime::Component::CallingFrame &Frame,
                                uint32_t Done, ComponentValVariant Val) {
  auto &Exec = Frame.getExecutor();
  auto Res = Exec.writeStream(Frame, Done,
                              std::vector<ComponentValVariant>{std::move(Val)});
  Exec.dropStreamHandle(Frame, Done);
  EXPECTED_TRY(Res);
  return {};
}
template <typename T>
Expect<void> writeFuture(Runtime::Component::CallingFrame &Frame, uint32_t Done,
                         T Value) {
  return writeFuture(Frame, Done,
                     Runtime::Component::Wit<T>::into(std::move(Value)));
}

/// Whether the other end of the stream or future behind the host handle
/// HandleIdx was dropped.
inline bool isPeerGone(const Runtime::Instance::ComponentInstance &Host,
                       uint32_t HandleIdx) noexcept {
  const auto *End = Host.getRoot()->findHostStreamHandle(HandleIdx);
  return End == nullptr || End->Stream->getPeer(End->Role) == nullptr;
}
inline bool isPeerGone(const Runtime::Component::CallingFrame &Frame,
                       uint32_t HandleIdx) noexcept {
  return isPeerGone(*Frame.getInstance(), HandleIdx);
}

/// Read the stream behind HandleIdx until Consume fails or the writer drops,
/// then drop the handle; true when it stopped before the writer dropped.
inline Expect<bool>
consumeStream(Runtime::Component::CallingFrame &Frame, uint32_t HandleIdx,
              const std::function<bool(Span<const uint8_t>)> &Consume) {
  using CopyResult = Runtime::Instance::Component::StreamInstance::CopyResult;
  auto &Exec = Frame.getExecutor();
  std::vector<uint8_t> Chunk;
  while (true) {
    // An empty read waits for a write and leaves its bytes with the writer.
    EXPECTED_TRY(auto Outcome, Exec.readStream(Frame, HandleIdx, Chunk, 0));
    if (Outcome == CopyResult::Completed) {
      EXPECTED_TRY(Outcome, Exec.readStream(Frame, HandleIdx, Chunk, 65536));
    }
    const bool Stopped = (!Chunk.empty() && !Consume(Chunk)) ||
                         Outcome == CopyResult::Cancelled ||
                         Frame.isCancelled();
    if (Stopped || Outcome == CopyResult::Dropped) {
      Exec.dropStreamHandle(Frame, HandleIdx);
      return Stopped;
    }
  }
}

} // namespace WasiP3
} // namespace Host
} // namespace WasmEdge
