// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/runtime/refslot.h - Reference slot functions -------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the only functions that access a reference slot. A slot
/// is a plain 64-bit object that a guest thread and the collector can access
/// at the same time.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/types.h"

#include <atomic>
#include <cstdint>

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif

namespace WasmEdge {
namespace Runtime {
namespace RefSlot {

static_assert(std::atomic<uint64_t>::is_always_lock_free);

/// Get the slot word of a reference.
inline uint64_t *word(RefVariant &Ref) noexcept { return &Ref.Word; }
inline const uint64_t *word(const RefVariant &Ref) noexcept {
  return &Ref.Word;
}

/// Load the word of a slot with acquire order.
inline uint64_t loadAcquire(const uint64_t *Slot) noexcept {
#if defined(_MSC_VER) && !defined(__clang__)
  const uint64_t Value = static_cast<uint64_t>(
      __iso_volatile_load64(reinterpret_cast<const volatile __int64 *>(Slot)));
#if defined(_M_ARM) || defined(_M_ARM64) || defined(_M_ARM64EC)
  __dmb(0xB);
#endif
  _ReadWriteBarrier();
  return Value;
#else
  return __atomic_load_n(Slot, __ATOMIC_ACQUIRE);
#endif
}

/// Load the reference in a slot with acquire order.
inline RefVariant loadRef(const RefVariant &Slot) noexcept {
  RefVariant Ref;
  *word(Ref) = loadAcquire(word(Slot));
  return Ref;
}

/// Load the word of a slot with relaxed order.
inline uint64_t loadRelaxed(const uint64_t *Slot) noexcept {
#if defined(_MSC_VER) && !defined(__clang__)
  return static_cast<uint64_t>(
      __iso_volatile_load64(reinterpret_cast<const volatile __int64 *>(Slot)));
#else
  return __atomic_load_n(Slot, __ATOMIC_RELAXED);
#endif
}

/// Store a new word and return the old one, with acquire and release order.
inline uint64_t exchange(uint64_t *Slot, uint64_t New) noexcept {
#if defined(_MSC_VER) && !defined(__clang__)
  return static_cast<uint64_t>(_InterlockedExchange64(
      reinterpret_cast<volatile __int64 *>(Slot), static_cast<__int64>(New)));
#else
  return __atomic_exchange_n(Slot, New, __ATOMIC_ACQ_REL);
#endif
}

/// Get the word of a slot in a table or a segment, or of an array element.
inline uint64_t *slotWord(RefVariant *Slot) noexcept { return word(*Slot); }
inline const uint64_t *slotWord(const RefVariant *Slot) noexcept {
  return word(*Slot);
}
inline uint64_t *slotWord(uint64_t *Slot) noexcept { return Slot; }
inline const uint64_t *slotWord(const uint64_t *Slot) noexcept { return Slot; }

/// Whether a copy from `Src` to `Dst` runs from the last slot to the first.
/// It does if `Dst` is above `Src`, so a copy inside one table or array
/// with overlapping ranges reads each source slot before it overwrites it,
/// also through two imports of one table. For two containers both orders give
/// the same result.
inline bool copiesBackward(const void *Dst, const void *Src) noexcept {
  return reinterpret_cast<uintptr_t>(Dst) > reinterpret_cast<uintptr_t>(Src);
}

/// Store `New` in `Count` slots from `Dst` on, each with one exchange. If
/// `Marking`, pass each replaced word to `Shade`. The caller reads the phase
/// once, after its last safepoint, and reaches no safepoint here.
template <typename Slot, typename Fn>
inline void fill(Slot *Dst, uint64_t New, uint64_t Count, bool Marking,
                 Fn &&Shade) noexcept {
  if (Marking) {
    for (uint64_t I = 0; I < Count; ++I) {
      Shade(exchange(slotWord(Dst + I), New));
    }
  } else {
    for (uint64_t I = 0; I < Count; ++I) {
      exchange(slotWord(Dst + I), New);
    }
  }
}

/// Copy `Count` slots from `Src` to `Dst`, each with one acquire load and
/// one exchange, in the order of `copiesBackward`. Pass each loaded word to
/// `OnNew` before its exchange. If `Marking`, pass each replaced word to
/// `Shade`. The caller reads the phase once, after its last safepoint, and
/// reaches no safepoint here.
template <typename DstSlot, typename SrcSlot, typename ShadeFn, typename NewFn>
inline void copy(DstSlot *Dst, const SrcSlot *Src, uint64_t Count, bool Marking,
                 ShadeFn &&Shade, NewFn &&OnNew) noexcept {
  const auto Step = [&](uint64_t I) noexcept {
    const uint64_t New = loadAcquire(slotWord(Src + I));
    OnNew(New);
    const uint64_t Old = exchange(slotWord(Dst + I), New);
    if (Marking) {
      Shade(Old);
    }
  };
  if (copiesBackward(Dst, Src)) {
    for (uint64_t I = Count; I-- > 0;) {
      Step(I);
    }
  } else {
    for (uint64_t I = 0; I < Count; ++I) {
      Step(I);
    }
  }
}

} // namespace RefSlot
} // namespace Runtime
} // namespace WasmEdge
