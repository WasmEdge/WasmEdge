// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/runtime/instance/elem.h - Element Instance definition ----===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the element instance definition in store manager.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/span.h"
#include "common/types.h"
#include "runtime/containerrecord.h"

#include <cstdint>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Runtime {
namespace Instance {

class ModuleInstance;

/// A dropped segment stays valid and has no references. Another thread can drop
/// the segment at any time, so each reader holds the entry lock of the record.
class ElementInstance {
public:
  ElementInstance() = delete;
  /// Constructor for an element instance defined by a module.
  ElementInstance(const ModuleInstance *Mod, const uint64_t Offset,
                  const ValType &EType, Span<const RefVariant> Init) noexcept
      : Off(Offset), Type(EType), Refs(Init.begin(), Init.end()) {
    assuming(Type.isRefType());
    Record.publish(Type, Mod);
  }
  ElementInstance(const ElementInstance &) = delete;
  ElementInstance &operator=(const ElementInstance &) = delete;
  ~ElementInstance() noexcept { Record.retire(); }

  ContainerRecord &getContainerRecord() noexcept { return Record; }
  const ContainerRecord &getContainerRecord() const noexcept { return Record; }

  /// Get offset in element instance.
  uint64_t getOffset() const noexcept { return Off; }

  /// Get reference type of element instance.
  const ValType &getRefType() const noexcept { return Type; }

  /// Get reference lists in element instance. The caller holds the entry lock,
  /// or no other thread uses the segment.
  Span<const RefVariant> getRefs() const noexcept { return Refs; }

  /// Return the result of `F` for the references, and hold the entry lock
  /// meanwhile. `F` keeps no span, takes no other entry lock, reaches no
  /// safepoint, and writes no log.
  template <typename Fn> auto withRefs(Fn &&F) const {
    const auto Lock = Record.lockShared();
    return std::forward<Fn>(F)(getRefs());
  }

  /// Clear references in element instance.
  void clear() noexcept {
    const auto Lock = Record.lockExclusive();
    Refs.clear();
    Dropped = true;
  }

  bool isDropped() const noexcept {
    const auto Lock = Record.lockShared();
    return Dropped;
  }

private:
  /// \name Data of element instance.
  /// @{
  ContainerRecord Record{ContainerRecord::Kind::Element, this};
  const uint64_t Off;
  const ValType Type;
  std::vector<RefVariant> Refs;
  bool Dropped = false;
  /// @}
};

} // namespace Instance
} // namespace Runtime
} // namespace WasmEdge
