// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/runtime/instance/global.h - Global Instance definition ---===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the global instance definition in store manager.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "ast/type.h"
#include "runtime/containerrecord.h"
#include "runtime/escape.h"
#include "runtime/refslot.h"

namespace WasmEdge {

namespace GC {
class ExclusiveWindow;
} // namespace GC

namespace Runtime {
namespace Instance {

class ModuleInstance;

class GlobalInstance {
public:
  GlobalInstance() = delete;
  GlobalInstance(const AST::GlobalType &GType,
                 ValVariant Val = uint128_t(0U)) noexcept
      : GlobalInstance(nullptr, GType, Val) {}
  /// Constructor for a global instance defined by a module.
  GlobalInstance(const ModuleInstance *Mod, const AST::GlobalType &GType,
                 ValVariant Val) noexcept
      : GlobType(GType), Value(Val) {
    assuming(GType.getValType().isNumType() ||
             GType.getValType().isNullableRefType() ||
             !Val.get<RefVariant>().isNull());
    if (GType.getValType().isRefType()) {
      markEscaped(Val.get<RefVariant>(), Mod);
    }
    Record.publish(GType.getValType(), Mod);
  }
  GlobalInstance(const GlobalInstance &) = delete;
  GlobalInstance &operator=(const GlobalInstance &) = delete;
  ~GlobalInstance() noexcept { Record.retire(); }

  /// Getter for the defining module instance, if any.
  const ModuleInstance *getModule() const noexcept { return Record.getOwner(); }

  ContainerRecord &getContainerRecord() noexcept { return Record; }
  const ContainerRecord &getContainerRecord() const noexcept { return Record; }

  /// Getter for global type.
  const AST::GlobalType &getGlobalType() const noexcept { return GlobType; }

  /// Get a copy of the value. Nothing keeps the object of a reference alive.
  /// `Executor::getValueRetained` makes a root for it.
  ValVariant getValue() const noexcept {
    if (GlobType.getValType().isRefType()) {
      return RefSlot::loadRef(Value.get<RefVariant>());
    }
    return Value;
  }

  /// Internal: get the address of the value for compiled code. Only a
  /// registered container takes a heap reference through it.
  ValVariant *getValueAddr() noexcept { return &Value; }

  /// Setter for value. A reference replaces the old one with a coherent
  /// exchange, and the old one is shaded. The calling thread is a running
  /// mutator.
  void setValue(const ValVariant &Val) noexcept {
    if (GlobType.getValType().isRefType()) {
      const auto &Ref = Val.get<RefVariant>();
      Record.prepareStore(Span<const RefVariant>(&Ref, 1));
      markEscaped(Ref, Record.getOwner());
      Record.storeRef(RefSlot::word(Value.get<RefVariant>()), Ref);
    } else {
      Value = Val;
    }
  }

  /// Write the value for a restore, with no barrier. `Held` is a window of the
  /// controller of this global. A global of a reference type is registered, or
  /// the new value is no heap reference.
  void setValueRestore([[maybe_unused]] const GC::ExclusiveWindow &Held,
                       const ValVariant &Val) noexcept {
    if (GlobType.getValType().isRefType()) {
      RefSlot::exchange(RefSlot::word(Value.get<RefVariant>()),
                        Val.get<RefVariant>().getOffset());
    } else {
      Value = Val;
    }
  }

private:
  friend struct WasmEdge::LayoutDigest;

  /// \name Data of global instance.
  /// @{
  ContainerRecord Record{ContainerRecord::Kind::Global, this};
  AST::GlobalType GlobType;
  alignas(16) ValVariant Value;
  /// @}
};

} // namespace Instance
} // namespace Runtime
} // namespace WasmEdge
