// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/runtime/containerrecord.h - Container record -------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the record that makes a table, a global, or an element
/// segment known to the garbage collector, and the predicate that tells which
/// of them the collector reads.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/defines.h"
#include "common/errcode.h"
#include "common/span.h"
#include "common/types.h"
#include "gc/moduleregistry.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <shared_mutex>

namespace WasmEdge {

namespace GC {
class Allocator;
class Controller;
} // namespace GC

namespace Runtime {

class CanonicalTypeTable;

namespace Instance {
class ModuleInstance;
} // namespace Instance

/// Whether a value of the static type `Type` can hold a struct or an array. An
/// external reference can, because `extern.convert_any` gives one. Only a typed
/// reference reads `CanonicalId`, the id in `Types` of its defined type.
WASMEDGE_EXPORT bool canHoldObject(const ValType &Type,
                                   const CanonicalTypeTable &Types,
                                   uint32_t CanonicalId) noexcept;

/// Registration of one container, which is a table, a global, or an element
/// segment. The container embeds its record, so a registration allocates
/// nothing and cannot fail.
///
/// Each container of a reference type registers. It does so at the end of its
/// constructor, or at its first heap reference, import, or adoption if the
/// reference heap could not start before. So a container that is not registered
/// holds only null, i31, and numeric values.
///
/// The references of a registered container are roots of an object cycle, which
/// visits only the containers that can hold a struct or an array. A registered
/// container is also on the list of the node of its owner. A module cycle
/// visits it when it traces that node, and a container with no such node as a
/// root.
class ContainerRecord {
public:
  enum class Kind : uint8_t { Table, Global, Element };

  /// `Container` is the container that embeds this record.
  ContainerRecord(Kind K, const void *Container) noexcept
      : ThisContainer(Container), ThisKind(K) {}
  /// The container called `retire` before.
  ~ContainerRecord() noexcept { assuming(!isRegistered()); }
  ContainerRecord(const ContainerRecord &) = delete;
  ContainerRecord &operator=(const ContainerRecord &) = delete;

  bool isRegistered() const noexcept {
    return Alloc.load(std::memory_order_acquire) != nullptr;
  }
  /// Whether the container has a reference type, so that it registers.
  bool holdsRefs() const noexcept { return HoldsRefs; }
  /// Whether the container can hold a struct or an array, so that an object
  /// cycle visits it.
  bool scansObjects() const noexcept { return Scans; }
  /// The module that owns the container, or null. A registered container loses
  /// its owner when the module ends first. No thread uses the container while
  /// its module ends.
  const Instance::ModuleInstance *getOwner() const noexcept { return Owner; }

  /// Entry lock: keeps the storage and the size of the container stable. A
  /// thread holds at most one entry lock, and takes only the phase gate and the
  /// locks after it meanwhile.
  std::shared_lock<std::shared_mutex> lockShared() const {
    return std::shared_lock(EntryMtx);
  }
  std::unique_lock<std::shared_mutex> lockExclusive() const {
    return std::unique_lock(EntryMtx);
  }

  /// RAII entry lock in shared mode. The thread that made it destroys it. Until
  /// then, the thread enters no runtime call, waits for nothing, and does not
  /// return to the running state. A debug build asserts this at each safepoint
  /// and at both ends of each NativeScope.
  class ReadLock {
  public:
    explicit ReadLock(const ContainerRecord &Record)
        : Lock(Record.lockShared()) {
#ifndef NDEBUG
      ++getDepth();
#endif
    }
    ~ReadLock() noexcept {
#ifndef NDEBUG
      --getDepth();
#endif
    }
    ReadLock(const ReadLock &) = delete;
    ReadLock &operator=(const ReadLock &) = delete;

    /// Number of the locks of the calling thread. Only a debug build counts.
    WASMEDGE_EXPORT static uint32_t &getDepth() noexcept;

  private:
    const std::shared_lock<std::shared_mutex> Lock;
  };

  /// End of the constructor of the container, which has its initial values.
  /// Sets the owner, resolves the value type `Type` through it, and registers
  /// the container if it has a reference type and the reference heap can start.
  /// With no owner, a typed reference counts as one that can hold an object.
  WASMEDGE_EXPORT void publish(const ValType &Type,
                               const Instance::ModuleInstance *Mod) noexcept;
  /// Start of the destructor of the container. Can wait for the collector, so
  /// the thread holds no short lock.
  WASMEDGE_EXPORT void retire() noexcept;

  /// Before a store of `Refs` in the container: register it if this is its
  /// first heap reference.
  void prepareStore(Span<const RefVariant> Refs) noexcept {
    if (unlikely(HoldsRefs && !isRegistered())) {
      registerForStore(Refs);
    }
  }
  /// Store `New` in a reference slot of the container after `prepareStore`, and
  /// shade the reference that it replaces. The calling thread is a running
  /// mutator.
  WASMEDGE_EXPORT void storeRef(uint64_t *Slot, RefVariant New) noexcept;
  /// Copy `Count` references from `Src` to `Dst`, a slot of the container,
  /// with one coherent load and one store as by `storeRef` for each. Copies
  /// from the last one to the first if `Dst` is above `Src`, so the two ranges
  /// can overlap. The calling thread is a running mutator, after
  /// `prepareImport` or `prepareStore`.
  ///
  /// `From` is the owner of the container of `Src`, or null. Each reference
  /// passes `markEscaped` before its store, except if `From` also owns this
  /// container: a reference of another module passed the check when it entered
  /// the module.
  WASMEDGE_EXPORT void copyRefs(RefVariant *Dst, const RefVariant *Src,
                                uint64_t Count,
                                const Instance::ModuleInstance *From) noexcept;
  /// Store `New` in `Count` slots of the container from `Dst` on, each as by
  /// `storeRef`. The calling thread is a running mutator, after
  /// `prepareStore`.
  WASMEDGE_EXPORT void fillRefs(RefVariant *Dst, RefVariant New,
                                uint64_t Count) noexcept;
  /// Shade the references that leave the container, before the slots are
  /// cleared or out of its size. The calling thread is a running mutator, and
  /// holds at most the entry lock of this container.
  WASMEDGE_EXPORT void shadeRemoved(Span<const RefVariant> Refs) const noexcept;
  /// Get the controller that collects the references of the container, or that
  /// of the process if the container is not registered. Fails if the reference
  /// heap cannot start.
  WASMEDGE_EXPORT Expect<GC::Controller *> getController() const noexcept;
  /// Before another module uses the container, or before a store under the
  /// entry lock of another container: register it. The owner stays.
  void prepareImport() noexcept {
    if (unlikely(HoldsRefs && !isRegistered())) {
      registerLate();
    }
  }
  /// Make `Mod` the owner. No other thread uses the container before. If the
  /// collector can run a cycle, the thread is a running mutator. Can wait for a
  /// visit of the container.
  WASMEDGE_EXPORT void adopt(const Instance::ModuleInstance &Mod) noexcept;

private:
  friend struct WasmEdge::LayoutDigest;
  friend class GC::Allocator;

  WASMEDGE_EXPORT void registerForStore(Span<const RefVariant> Refs) noexcept;
  WASMEDGE_EXPORT void registerLate() noexcept;
  /// Set the owner and its node. The container is on no list of a node.
  void setOwner(const Instance::ModuleInstance *Mod) noexcept;

  const void *const ThisContainer;
  const Kind ThisKind;
  bool HoldsRefs = false;
  bool Scans = false;
  const Instance::ModuleInstance *Owner = nullptr;
  mutable std::shared_mutex EntryMtx;

  // The mutex of the container registry guards the fields below. No other
  // thread knows the container before its first registration.

  /// Node of the owner, or null for a container with no owner, with an owner
  /// that has no node, or with no reference type. The node is valid while the
  /// module lives. The end of the module resets the field.
  GC::ModuleNode *OwnerNode = nullptr;

  /// The registry, or null if the container is not registered or is closed.
  std::atomic<GC::Allocator *> Alloc{nullptr};
  /// Visits of the collector in progress.
  uint32_t Claims = 0;
  /// Sequence number of the last cycle that visited the container, or 0.
  uint64_t VisitSeq = 0;
  ContainerRecord *Prev = nullptr;
  ContainerRecord *Next = nullptr;
  /// Links of the list of `OwnerNode`.
  ContainerRecord *OwnerPrev = nullptr;
  ContainerRecord *OwnerNext = nullptr;
};

} // namespace Runtime
} // namespace WasmEdge
