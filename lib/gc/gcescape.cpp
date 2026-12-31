// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "runtime/escape.h"

#include "gc/allocator.h"
#include "gc/controller.h"
#include "gc/moduleregistry.h"
#include "runtime/instance/exception.h"
#include "runtime/instance/module.h"

#include <atomic>
#include <cstdint>
#include <optional>

namespace WasmEdge::Runtime::Detail {

void markEscapedObject(uint64_t Off,
                       const Instance::ModuleInstance *Target) noexcept {
  // The offset gives the kind, because a free of a stale slot can write the
  // kind in the header at the same time. An extern box names no module.
  const auto Kind = RefHeap::getObjectKind(Off).value_or(HeapKind::Free);
  if (Kind != HeapKind::Function && Kind != HeapKind::Exception) {
    return;
  }
  auto *Heap = RefHeap::getGlobal();
  assuming(Heap != nullptr);
  auto *Header = Heap->getHeader(Off);
  if (Header == nullptr) {
    return;
  }

  uint32_t Index = 0;
  switch (Kind) {
  case HeapKind::Function: {
    // The function can end meanwhile, and the field is then a list link. The
    // slot has no generation before that, so a check after the load finds it.
    const auto LoadIndex = [Header, Off]() noexcept -> std::optional<uint32_t> {
      const auto Value = Header->GrayNext.load(std::memory_order_seq_cst);
      if (Header->Generation.load(std::memory_order_acquire) !=
          RefHeap::getGeneration(Off)) {
        return std::nullopt;
      }
      return Value;
    };
    auto Loaded = LoadIndex();
    if (!Loaded) {
      return;
    }
    if (*Loaded == 0) {
      // An adoption stores the index and then loads the state word. So it sees
      // the flag, or the second load here sees the index. This also holds if
      // an earlier check set the flag. A canonical function never gets an
      // index, so only its first check writes the slot.
      if ((Header->State.load(std::memory_order_seq_cst) &
           RefHeap::kHandedOutFlag) == 0) {
        Header->State.fetch_or(RefHeap::kHandedOutFlag,
                               std::memory_order_seq_cst);
      }
      Loaded = LoadIndex();
      if (!Loaded) {
        return;
      }
      Index = *Loaded;
      break;
    }
    Index = *Loaded;
    const auto *Own = Target != nullptr ? Target->getNode() : nullptr;
    if (Own != nullptr && Own->Index == Index) {
      return;
    }
    break;
  }
  case HeapKind::Exception: {
    // The slot can end meanwhile, so the check follows the loads.
    const auto Id = Instance::ExceptionInstance::getTagModule(*Header);
    if (Header->Generation.load(std::memory_order_acquire) !=
        RefHeap::getGeneration(Off)) {
      return;
    }
    const auto *Own = Target != nullptr ? Target->getNode() : nullptr;
    if (Id.Index != 0 && (Own == nullptr || Own->Index != Id.Index)) {
      Heap->getController()->getAllocator().getModules().markEscaped(Id);
    }
    return;
  }
  default:
    return;
  }

  if (Index != 0) {
    Heap->getController()->getAllocator().getModules().markEscaped(Index);
  }
}

} // namespace WasmEdge::Runtime::Detail
