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

} // namespace RefSlot
} // namespace Runtime
} // namespace WasmEdge
