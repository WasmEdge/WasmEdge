// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/p3/future.h - Status futures -------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the status future resolution of the 0.3 hosts.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "executor/component/executor.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/wit.h"
#include "runtime/instance/component/component.h"

#include <cstdint>
#include <utility>

namespace WasmEdge {
namespace Host {
namespace WasiP3 {

/// Leave Value in the future behind HandleIdx and let go of the end: no task
/// waits for the reader. A copy body names its executor and its host.
template <typename T>
Expect<void> dropFutureHandle(const Runtime::Component::CallingFrame &Frame,
                              uint32_t HandleIdx, T Value) {
  return Frame.getExecutor().dropStreamHandle(
      Frame, HandleIdx, Runtime::Component::Wit<T>::into(std::move(Value)));
}
template <typename T>
Expect<void> dropFutureHandle(Executor::ComponentExecutor &Exec,
                              Runtime::Instance::ComponentInstance &Host,
                              uint32_t HandleIdx, T Value) {
  return Exec.dropStreamHandle(
      Host, HandleIdx, Runtime::Component::Wit<T>::into(std::move(Value)));
}

} // namespace WasiP3
} // namespace Host
} // namespace WasmEdge
