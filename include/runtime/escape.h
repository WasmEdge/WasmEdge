// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/runtime/escape.h - Escape check of module references -----===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the check that records that a reference to a function or
/// a tag of a module leaves the module.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/defines.h"
#include "common/types.h"
#include "runtime/refheap.h"

#include <cstdint>

namespace WasmEdge {
namespace Runtime {
namespace Instance {
class ModuleInstance;
} // namespace Instance

namespace Detail {
/// The part of `markEscaped` for an offset with the tag of an object slot.
WASMEDGE_EXPORT void
markEscapedObject(uint64_t Off,
                  const Instance::ModuleInstance *Target) noexcept;
} // namespace Detail

/// Sets the escaped flag of the module that `Ref` names: the module of a
/// function, or the module of the tag of an exception. `Target` is the module
/// that owns the destination, or null for no owner, an object, a payload, or
/// the host. Does nothing if `Target` is the named module, or if `Ref` names no
/// module or a released slot.
///
/// A function that no module owns gets the flag `RefHeap::kHandedOutFlag` in
/// its slot, with any `Target`. The module that adopts it later then gets the
/// escaped flag.
///
/// The caller keeps the named module, or the function that no module owns,
/// alive. The check takes no lock, allocates nothing, and reaches no safepoint.
inline void markEscaped(RefVariant Ref,
                        const Instance::ModuleInstance *Target) noexcept {
  // Null, i31, and data offsets name no module, and need no header read.
  if (RefHeap::isObjectOffset(Ref.getOffset())) {
    Detail::markEscapedObject(Ref.getOffset(), Target);
  }
}

} // namespace Runtime
} // namespace WasmEdge
