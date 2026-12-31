// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/runtime/instance/table.h - Table Instance definition -----===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the table instance definition in store manager.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "ast/segment.h"
#include "ast/type.h"
#include "common/errcode.h"
#include "common/errinfo.h"
#include "common/spdlog.h"
#include "runtime/containerrecord.h"
#include "runtime/escape.h"
#include "runtime/refslot.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <string_view>
#include <type_traits>

namespace WasmEdge {

namespace GC {
class ExclusiveWindow;
} // namespace GC

namespace Runtime {
namespace Instance {

class ModuleInstance;

class TableInstance {
public:
  TableInstance() = delete;
  TableInstance(const AST::TableType &TType,
                uint64_t SizeLim = getMaxAddress(AddressType::I64)) noexcept
      : TableInstance(TType, RefVariant(), SizeLim) {
    // The reference type should be nullable because there is no initial ref.
    assuming(TType.getRefType().isNullableRefType());
  }
  /// The table size stays 0 if the allocation of the initial size failed.
  TableInstance(const AST::TableType &TType, const RefVariant &InitVal,
                uint64_t SizeLim = getMaxAddress(AddressType::I64)) noexcept
      : TableInstance(Unpublished(), TType, InitVal, SizeLim) {
    markEscaped(InitVal, nullptr);
    Record.publish(TType.getRefType(), nullptr);
  }
  /// Constructor for a table instance defined by a module.
  TableInstance(const ModuleInstance *Mod, const AST::TableType &TType,
                const RefVariant &InitVal,
                uint64_t SizeLim = getMaxAddress(AddressType::I64)) noexcept
      : TableInstance(Unpublished(), TType, InitVal, SizeLim) {
    markEscaped(InitVal, Mod);
    Record.publish(TType.getRefType(), Mod);
  }
  TableInstance(const TableInstance &) = delete;
  TableInstance &operator=(const TableInstance &) = delete;
  ~TableInstance() noexcept {
    Record.retire();
    std::free(DataPtr);
  }

  /// Getter for the defining module instance, if any.
  const ModuleInstance *getModule() const noexcept { return Record.getOwner(); }

  ContainerRecord &getContainerRecord() noexcept { return Record; }
  const ContainerRecord &getContainerRecord() const noexcept { return Record; }

  /// Get size of table.refs. A grow writes it while it stops every other
  /// mutator, so a running mutator reads it with no lock. Any other caller
  /// holds a guard of `readLock`.
  uint64_t getSize() const noexcept {
    // The table size is bound to the limit in the table type.
    return TabType.getLimit().getMin();
  }

  /// Get the size limit from the configuration.
  uint64_t getSizeLimit() const noexcept { return SizeLimit; }

  /// Get a stable pointer to the live size field for compiled code.
  const uint64_t *getSizePtr() const noexcept { return &LiveSize; }

  /// Get the element buffer. The caller keeps it stable as for `getRefs`.
  const RefVariant *getDataPtr() const noexcept { return DataPtr; }

  /// Internal: get a stable pointer to the live element buffer for compiled
  /// code. Only a registered container takes a heap reference through it.
  RefVariant **getDataAddr() noexcept { return &DataPtr; }

  /// Entries of the table, whose buffer and size do not change while the guard
  /// exists. See `ContainerRecord::ReadLock` for what the thread must not do
  /// meanwhile.
  ///
  /// The guard does not keep the referenced objects alive, because another
  /// thread can store in an entry at any time. The only uses of a loaded
  /// reference are a null test, a comparison of words, and the value of an
  /// i31. A reference that stays in use needs a root, which
  /// `Executor::getRefRetained` makes.
  class ReadGuard {
  public:
    /// Load the entry `Index`, which is in the table, also while another thread
    /// stores in it.
    RefVariant load(uint64_t Index) const noexcept {
      assuming(Index < Refs.size());
      return RefSlot::loadRef(Refs[static_cast<size_t>(Index)]);
    }
    /// The entries. The caller reads them only while no thread can store in the
    /// table.
    Span<const RefVariant> getRefs() const noexcept { return Refs; }

  private:
    friend class TableInstance;
    explicit ReadGuard(const TableInstance &Tab)
        : Lock(Tab.Record),
          Refs(Tab.DataPtr, static_cast<size_t>(Tab.getSize())) {}

    const ContainerRecord::ReadLock Lock;
    const Span<const RefVariant> Refs;
  };
  ReadGuard readLock() const { return ReadGuard(*this); }

  /// Load the entry `Idx` under a guard. Nothing keeps the object alive.
  Expect<RefVariant> loadRef(const uint64_t Idx) const {
    uint64_t Size;
    {
      const auto Guard = readLock();
      Size = Guard.getRefs().size();
      if (Idx < Size) {
        return Guard.load(Idx);
      }
    }
    spdlog::error(ErrCode::Value::TableOutOfBounds);
    spdlog::error(ErrInfo::InfoBoundary(Idx, 1, Size));
    return Unexpect(ErrCode::Value::TableOutOfBounds);
  }

  /// Get the reference that a grow without a value gives to the new entries.
  const RefVariant &getInitValue() const noexcept { return InitValue; }

  /// Getter for table type.
  const AST::TableType &getTableType() const noexcept { return TabType; }

  /// Check whether access is out of bounds.
  bool checkAccessBound(const uint64_t Offset,
                        const uint64_t Length) const noexcept {
    // Due to applying the Memory64 proposal, we should avoid the overflow issue
    // of the following code:
    //   return Offset + Length <= Limit;
    const uint64_t Limit = TabType.getLimit().getMin();
    return std::numeric_limits<uint64_t>::max() - Offset >= Length &&
           Offset + Length <= Limit;
  }

  /// Whether the limits of the table and the configured size limit allow it to
  /// grow by `Count` elements.
  bool canGrow(const uint64_t Count) const noexcept {
    uint64_t MaxSizeCaped = getMaxAddress(TabType.getLimit().getAddrType());
    const uint64_t Min = TabType.getLimit().getMin();
    assuming(MaxSizeCaped >= Min);
    if (TabType.getLimit().hasMax()) {
      const uint64_t Max = TabType.getLimit().getMax();
      MaxSizeCaped = std::min(Max, MaxSizeCaped);
    }
    assuming(SizeLimit >= Min);
    return Count <= MaxSizeCaped - Min && Count <= SizeLimit - Min;
  }

  /// Grow the table while every other mutator is stopped. Returns the old size.
  /// A grow by zero only reads the size.
  ///
  /// The calling thread is a running mutator, or no other thread changes the
  /// size. It holds no lock that a running thread can wait for, and does not
  /// own the exclusive token. The call can wait for a cycle and run one, so
  /// `Val` is in a root outside of this table.
  ///
  /// Fails and leaves the table unchanged if a limit does not allow the size
  /// (TableOutOfBounds), if the allocation of the buffer failed
  /// (AllocationFailed), and after the shutdown of the collector
  /// (RuntimeInitFailed).
  WASMEDGE_EXPORT Expect<uint64_t> growTable(uint64_t Count,
                                             const RefVariant &Val) noexcept;
  /// Grow the table with the stored initial value.
  Expect<uint64_t> growTable(const uint64_t Count) noexcept {
    return growTable(Count, InitValue);
  }

  /// Lower the size to `NewSize` and keep the buffer, and shade the references
  /// that leave the table. `Held` is a window of the controller of this table,
  /// so no other mutator runs.
  WASMEDGE_EXPORT void shrinkTableHeld(const GC::ExclusiveWindow &Held,
                                       uint64_t NewSize) noexcept;

  /// Write the entries from the first one on for a restore, with no barrier.
  /// `Held` is a window of the controller of this table. A table of a reference
  /// type is registered, or no new entry is a heap reference.
  void setRefRestore([[maybe_unused]] const GC::ExclusiveWindow &Held,
                     Span<const RefVariant> Refs) noexcept {
    assuming(Refs.size() <= getSize());
    for (size_t I = 0; I < Refs.size(); ++I) {
      RefSlot::exchange(RefSlot::word(DataPtr[I]), Refs[I].getOffset());
    }
  }

  /// Set the entry `Addr`, and shade the reference that it replaces. The
  /// calling thread is a running mutator.
  WASMEDGE_EXPORT Expect<void> setRefAddr(uint64_t Addr,
                                          const RefVariant &Val) noexcept;

  /// Lower the size by `Count` and keep the buffer, while every other mutator
  /// is stopped. Shades the references that leave the table. The calling
  /// thread is as for `growTable`. Returns false and changes nothing if the
  /// table has fewer entries, or after the shutdown of the collector.
  WASMEDGE_EXPORT bool shrinkTable(uint64_t Count) noexcept;

  /// Get slice of Refs[Offset : Offset + Length - 1]. A running mutator can use
  /// it until its next safepoint. Any other caller holds a guard of `readLock`
  /// instead, because a grow of the table frees the buffer. To keep the module
  /// alive is not enough.
  Expect<Span<const RefVariant>> getRefs(const uint64_t Offset,
                                         const uint64_t Length) const noexcept {
    // Check the accessing boundary.
    if (!checkAccessBound(Offset, Length)) {
      spdlog::error(ErrCode::Value::TableOutOfBounds);
      spdlog::error(ErrInfo::InfoBoundary(Offset, Length, getSize()));
      return Unexpect(ErrCode::Value::TableOutOfBounds);
    }
    return Span<const RefVariant>(DataPtr + Offset, Length);
  }

  /// Replace the Refs[Dst :] by Slice[Src : Src + Length), with one coherent
  /// load and one store with the barrier for each entry. The slice can be of
  /// this table, also overlapping. The calling thread is a running mutator. If
  /// it holds the entry lock of an element segment, it called `prepareImport`
  /// of this table before.
  ///
  /// `From` is the owner of the container of the slice, or null. The escape
  /// check runs on each stored reference, except for a copy inside one module.
  Expect<void> setRefs(Span<const RefVariant> Slice, const uint64_t Dst,
                       const uint64_t Src, const uint64_t Length,
                       const ModuleInstance *From) noexcept {
    // Check the accessing boundary.
    if (!checkAccessBound(Dst, Length)) {
      spdlog::error(ErrCode::Value::TableOutOfBounds);
      spdlog::error(ErrInfo::InfoBoundary(Dst, Length, getSize()));
      return Unexpect(ErrCode::Value::TableOutOfBounds);
    }

    // Check the input data validation.
    if (std::numeric_limits<uint64_t>::max() - Src < Length ||
        Src + Length > Slice.size()) {
      spdlog::error(ErrCode::Value::TableOutOfBounds);
      spdlog::error(ErrInfo::InfoBoundary(Src, Length, Slice.size()));
      return Unexpect(ErrCode::Value::TableOutOfBounds);
    }

    if (likely(Length > 0)) {
      Record.prepareImport();
      Record.copyRefs(DataPtr + Dst, Slice.data() + Src, Length, From);
    }
    return {};
  }

  /// Fill the Refs[Offset : Offset + Length - 1] by Val, with one store with
  /// the barrier for each entry. The calling thread is a running mutator.
  Expect<void> fillRefs(const RefVariant &Val, const uint64_t Offset,
                        const uint64_t Length) noexcept {
    // Check the accessing boundary.
    if (!checkAccessBound(Offset, Length)) {
      spdlog::error(ErrCode::Value::TableOutOfBounds);
      spdlog::error(ErrInfo::InfoBoundary(Offset, Length, getSize()));
      return Unexpect(ErrCode::Value::TableOutOfBounds);
    }

    if (likely(Length > 0)) {
      Record.prepareStore(Span<const RefVariant>(&Val, 1));
      markEscaped(Val, Record.getOwner());
      Record.fillRefs(DataPtr + Offset, Val, Length);
    }
    return {};
  }

  /// Load the entry `Idx` with acquire order. The calling thread is a running
  /// mutator.
  Expect<RefVariant> getRefAddr(const uint64_t Idx) const noexcept {
    if (Idx >= getSize()) {
      spdlog::error(ErrCode::Value::TableOutOfBounds);
      spdlog::error(ErrInfo::InfoBoundary(Idx, 1, getSize()));
      return Unexpect(ErrCode::Value::TableOutOfBounds);
    }
    return RefSlot::loadRef(DataPtr[Idx]);
  }

private:
  friend struct WasmEdge::LayoutDigest;

  struct Unpublished {};
  /// Constructor for the others, which publish the record at their end.
  TableInstance(Unpublished, const AST::TableType &TType,
                const RefVariant &InitVal, uint64_t SizeLim) noexcept
      : TabType(TType), InitValue(InitVal), SizeLimit(SizeLim), LiveSize(0) {
    using namespace std::literals;
    // If the reference type is not nullable, the initial reference is required.
    assuming(TType.getRefType().isNullableRefType() || !InitVal.isNull());
    uint64_t Size = TType.getLimit().getMin();
    if (Size > SizeLimit) {
      spdlog::error("Table Instance: Limited {} size in configuration."sv,
                    SizeLimit);
      Size = SizeLimit;
    }
    TabType.getLimit().setMin(0);
    growRefs(Size, InitVal);
  }

  static constexpr uint64_t kMaxBufferSize =
      std::numeric_limits<size_t>::max() / sizeof(RefVariant);

  /// Capacity of a new buffer for `NewSize` entries. Grows geometrically, so
  /// the caller falls back to the exact size if the allocation failed.
  uint64_t getGrownCapacity(const uint64_t NewSize) const noexcept {
    return std::max(NewSize, std::min({kMaxBufferSize, SizeLimit,
                                       Capacity + Capacity / 2}));
  }

  /// Whether the table can grow by `Count` elements. Logs a configured limit
  /// that does not allow it.
  bool checkGrow(const uint64_t Count) const noexcept {
    using namespace std::literals;
    if (canGrow(Count)) {
      return true;
    }
    if (Count > SizeLimit - TabType.getLimit().getMin()) {
      spdlog::error("Table Instance: Table grow failed, exceeded limited {} "
                    "size in configuration."sv,
                    SizeLimit);
    }
    return false;
  }

  /// Append references. Fail without changes if the allocation failed.
  bool growRefs(const uint64_t Count, const RefVariant &Val) noexcept {
    static_assert(std::is_trivially_copyable_v<RefVariant>);
    const uint64_t Size = getSize();
    if (Count > kMaxBufferSize - Size) {
      return false;
    }
    const uint64_t NewSize = Size + Count;
    if (NewSize > Capacity) {
      const uint64_t NewCap = getGrownCapacity(NewSize);
      if (!reserveRefs(NewCap) &&
          (NewCap == NewSize || !reserveRefs(NewSize))) {
        return false;
      }
    }
    std::uninitialized_fill_n(DataPtr + Size, Count, Val);
    setLiveSize(NewSize);
    return true;
  }

  /// Reallocate the buffer. Fail without changes if the allocation failed.
  bool reserveRefs(const uint64_t NewCap) noexcept {
    auto *NewPtr = static_cast<RefVariant *>(std::realloc(
        DataPtr, static_cast<size_t>(NewCap) * sizeof(RefVariant)));
    if (NewPtr == nullptr) {
      return false;
    }
    DataPtr = NewPtr;
    Capacity = NewCap;
    return true;
  }

  /// Update the size in the limit and its live mirror synchronously.
  void setLiveSize(const uint64_t Size) noexcept {
    TabType.getLimit().setMin(Size);
    LiveSize = Size;
  }

  /// \name Data of table instance.
  /// @{
  ContainerRecord Record{ContainerRecord::Kind::Table, this};
  AST::TableType TabType;
  RefVariant InitValue;
  RefVariant *DataPtr = nullptr;
  uint64_t Capacity = 0;
  uint64_t SizeLimit;
  uint64_t LiveSize;
  /// @}
};

} // namespace Instance
} // namespace Runtime
} // namespace WasmEdge
