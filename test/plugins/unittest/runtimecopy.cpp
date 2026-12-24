// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "runtimecopy.h"

#include "common/defines.h"

/// The operations of the runtime copy in this library.
extern "C" WASMEDGE_EXPORT const WasmEdge::RuntimeCopyTest::RuntimeOps *
getRuntimeCopyOps() noexcept;
extern "C" WASMEDGE_EXPORT const WasmEdge::RuntimeCopyTest::RuntimeOps *
getRuntimeCopyOps() noexcept {
  return &WasmEdge::RuntimeCopyTest::getRuntimeOps();
}
