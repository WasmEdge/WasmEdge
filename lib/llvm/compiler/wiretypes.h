// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/llvm/compiler/wiretypes.h - Types of intrinsics ----------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the table of the types that cross between compiled code
/// and the proxies of the executor. The compiler takes the type of a call from
/// it, and the proxy checks its own signature against it. It needs no LLVM.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/executable.h"
#include "common/types.h"

#include <cstdint>

namespace WasmEdge::Runtime::Instance {
class ModuleInstance;
} // namespace WasmEdge::Runtime::Instance

namespace WasmEdge::LLVM {

/// Function type of an intrinsic on the wire. A reference, a `ValType`, and
/// an element offset cross as `uint64_t`, a flag, an index, and a count as
/// `uint32_t`, and a buffer as a pointer. The result is `void` or one of the
/// first two.
///
/// `Type` is `void` for an intrinsic that is older than the table. Each one
/// from `kCatchPop` on has a row.
template <Executable::Intrinsics Index> struct IntrinsicWire {
  using Type = void;
};

/// Module instance, the cells of the numeric values of the payload, whether to
/// take the payload, whether to take the exception, and the reference buffer.
/// The buffer has one slot for each reference of the payload that it takes,
/// and then one for the exception.
template <> struct IntrinsicWire<Executable::Intrinsics::kCatchPop> {
  using Type = void(const Runtime::Instance::ModuleInstance *, ValVariant *,
                    uint32_t, uint32_t, uint64_t *);
};

template <> struct IntrinsicWire<Executable::Intrinsics::kGCSafepoint> {
  using Type = void();
};

/// Kind of a reference slot that `kCoherentRefStore` writes.
enum class RefSlotKind : uint32_t { Global, Table };

/// Module instance, `RefSlotKind`, index of the global or table in the module,
/// element offset (zero for a global), and reference. The offset is below the
/// size of the table.
template <> struct IntrinsicWire<Executable::Intrinsics::kCoherentRefStore> {
  using Type = void(const Runtime::Instance::ModuleInstance *, uint32_t,
                    uint32_t, uint64_t, uint64_t);
};

} // namespace WasmEdge::LLVM
