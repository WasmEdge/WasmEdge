// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "gc/controller.h"
#include "runtime/escape.h"
#include "runtime/instance/table.h"
#include "runtime/refslot.h"

#include <cstdlib>
#include <memory>
#include <mutex>
#include <new>
#include <utility>

namespace WasmEdge {
namespace Runtime {
namespace Instance {

namespace {

struct FreeBuffer {
  void operator()(RefVariant *Ptr) const noexcept { std::free(Ptr); }
};
using Buffer = std::unique_ptr<RefVariant, FreeBuffer>;

Buffer allocateRefs(const uint64_t Count) noexcept {
  return Buffer(static_cast<RefVariant *>(
      std::malloc(static_cast<size_t>(Count) * sizeof(RefVariant))));
}

} // namespace

Expect<uint64_t> TableInstance::growTable(const uint64_t Count,
                                          const RefVariant &Val) noexcept {
  if (Count == 0) {
    return getSize();
  }
  Record.prepareStore(Span<const RefVariant>(&Val, 1));
  EXPECTED_TRY(auto *Ctrl, Record.getController());
  if (Ctrl->isShutDown()) {
    return Unexpect(ErrCode::Value::RuntimeInitFailed);
  }
  while (true) {
    if (!checkGrow(Count)) {
      return Unexpect(ErrCode::Value::TableOutOfBounds);
    }
    const uint64_t Size = getSize();
    if (Count > kMaxBufferSize - Size) {
      return Unexpect(ErrCode::Value::AllocationFailed);
    }
    const uint64_t NewSize = Size + Count;
    // Freed after the window.
    Buffer Spare;
    uint64_t SpareCap = 0;
    if (NewSize > Capacity) {
      SpareCap = getGrownCapacity(NewSize);
      Spare = allocateRefs(SpareCap);
      if (!Spare && SpareCap != NewSize) {
        SpareCap = NewSize;
        Spare = allocateRefs(SpareCap);
      }
      if (!Spare) {
        return Unexpect(ErrCode::Value::AllocationFailed);
      }
      std::uninitialized_fill_n(Spare.get() + Size, Count, Val);
    }

    EXPECTED_TRY(const auto Window,
                 GC::ExclusiveWindow::enter(*Ctrl, GC::ExclusiveState::Grow));
    const auto Entries = Record.lockExclusive();
    const uint64_t OldSize = getSize();
    if (!canGrow(Count) || OldSize + Count > std::max(Capacity, SpareCap)) {
      continue;
    }
    markEscaped(Val, Record.getOwner());
    if (OldSize + Count <= Capacity) {
      std::uninitialized_fill_n(DataPtr + OldSize, Count, Val);
    } else {
      RefVariant *const NewPtr = Spare.release();
      for (uint64_t I = 0; I < OldSize; ++I) {
        *RefSlot::word(*new (NewPtr + I) RefVariant()) =
            RefSlot::loadAcquire(RefSlot::word(DataPtr[I]));
      }
      if (OldSize != Size) {
        std::uninitialized_fill_n(NewPtr + OldSize, Count, Val);
      }
      Spare.reset(std::exchange(DataPtr, NewPtr));
      Capacity = SpareCap;
    }
    setLiveSize(OldSize + Count);
    return OldSize;
  }
}

void TableInstance::shrinkTableHeld(const GC::ExclusiveWindow &,
                                    const uint64_t NewSize) noexcept {
  assuming(NewSize <= getSize());
  const auto Entries = Record.lockExclusive();
  Record.shadeRemoved(Span<const RefVariant>(
      DataPtr + NewSize, static_cast<size_t>(getSize() - NewSize)));
  setLiveSize(NewSize);
}

bool TableInstance::shrinkTable(const uint64_t Count) noexcept {
  auto Ctrl = Record.getController();
  if (!Ctrl) {
    return false;
  }
  const auto Window =
      GC::ExclusiveWindow::enter(**Ctrl, GC::ExclusiveState::Grow);
  if (!Window || Count > getSize()) {
    return false;
  }
  shrinkTableHeld(*Window, getSize() - Count);
  return true;
}

Expect<void> TableInstance::setRefAddr(const uint64_t Addr,
                                       const RefVariant &Val) noexcept {
  if (Addr >= getSize()) {
    spdlog::error(ErrCode::Value::TableOutOfBounds);
    spdlog::error(ErrInfo::InfoBoundary(Addr, 1, getSize()));
    return Unexpect(ErrCode::Value::TableOutOfBounds);
  }
  Record.prepareStore(Span<const RefVariant>(&Val, 1));
  markEscaped(Val, Record.getOwner());
  Record.storeRef(RefSlot::word(DataPtr[Addr]), Val);
  return {};
}

} // namespace Instance
} // namespace Runtime
} // namespace WasmEdge
