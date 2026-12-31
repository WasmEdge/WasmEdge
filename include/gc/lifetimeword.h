// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/gc/lifetimeword.h - Lifetime word of a module node -------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the lifetime word of a module node: the owner bit, the
/// pin counts, and the flags of one module in one atomic word.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/errcode.h"

#include <atomic>
#include <cstdint>

namespace WasmEdge::GC {

/// Kind of a pin on a module.
enum class PinKind : uint8_t { Import, Async };

/// Result of the release of the owner.
enum class OwnerRelease : uint8_t { Repeated, DeleteNow, Pending };

/// Lifetime state of one module. From bit 0, the word holds the import pins and
/// the async pins, `PinBits` bits each, then the flags `Owner`, `Escaped`,
/// `Pending`, and `Closing`. A new word has only `Owner` set.
template <unsigned PinBits = 30> class LifetimeWord {
  static_assert(2 * PinBits + 4 <= 64,
                "the pin counts and the flags need one 64-bit word");

public:
  /// Largest pin count of one kind.
  static constexpr uint64_t kMaxPins = (UINT64_C(1) << PinBits) - 1;

  /// Content of the word at one moment.
  struct Snapshot {
    bool Owner, Escaped, Pending, Closing;
    uint32_t ImportPins, AsyncPins;
    bool hasPins() const noexcept { return ImportPins != 0 || AsyncPins != 0; }
  };

  /// Gives the word the value of a new one. Only a late `setEscaped` for a
  /// stale id or index can change the word during the call. It is harmless
  /// before the reset, which drops the flag, and after it, which only keeps the
  /// new module longer.
  void reset() noexcept { Word.store(kOwner, std::memory_order_release); }

  Snapshot load() const noexcept {
    const uint64_t Bits = Word.load(std::memory_order_acquire);
    return {(Bits & kOwner) != 0,
            (Bits & kEscaped) != 0,
            (Bits & kPending) != 0,
            (Bits & kClosing) != 0,
            static_cast<uint32_t>(count(Bits, PinKind::Import)),
            static_cast<uint32_t>(count(Bits, PinKind::Async))};
  }

  /// Adds one pin. Returns false and changes nothing if the count of `Kind` is
  /// `kMaxPins`. The word does not check the pending flag. For an edge or an
  /// async pin, the caller first refuses a module that is not live. A pin on a
  /// pending word is added only under the release lock.
  [[nodiscard]] bool tryAdd(PinKind Kind) noexcept {
    uint64_t Old = Word.load(std::memory_order_acquire);
    do {
      if (count(Old, Kind) == kMaxPins) {
        return false;
      }
    } while (!Word.compare_exchange_weak(Old, Old + unit(Kind),
                                         std::memory_order_acq_rel));
    return true;
  }

  /// Releases one pin, which the caller holds. Returns false and changes
  /// nothing if the word is pending and this is the last pin of both kinds. The
  /// caller then takes the release lock and calls `releaseSlow`.
  [[nodiscard]] bool tryRelease(PinKind Kind) noexcept {
    uint64_t Old = Word.load(std::memory_order_acquire);
    do {
      assuming(count(Old, Kind) != 0);
      if ((Old & kPending) != 0 && (Old & kAllPins) == unit(Kind)) {
        return false;
      }
    } while (!Word.compare_exchange_weak(Old, Old - unit(Kind),
                                         std::memory_order_acq_rel));
    return true;
  }

  /// Releases one pin, which the caller holds. The caller holds the release
  /// lock. Returns true if the word is pending, not escaped, and has no pin
  /// left.
  [[nodiscard]] bool releaseSlow(PinKind Kind) noexcept {
    const uint64_t Old = Word.fetch_sub(unit(Kind), std::memory_order_acq_rel);
    assuming(count(Old, Kind) != 0);
    const uint64_t New = Old - unit(Kind);
    return (New & (kPending | kEscaped | kAllPins)) == kPending;
  }

  /// Releases the owner. The result is `Repeated` if there is no owner,
  /// `DeleteNow` if no pin and no escape holds the module, and `Pending`
  /// otherwise. With `Defer`, it is `Pending` in place of `DeleteNow`. Only
  /// `Pending` sets the pending flag.
  [[nodiscard]] OwnerRelease releaseOwner(bool Defer = false) noexcept {
    uint64_t Old = Word.load(std::memory_order_acquire);
    uint64_t New;
    OwnerRelease Result;
    do {
      if ((Old & kOwner) == 0) {
        return OwnerRelease::Repeated;
      }
      New = Old & ~kOwner;
      if (!Defer && (Old & (kEscaped | kAllPins)) == 0) {
        Result = OwnerRelease::DeleteNow;
      } else {
        New |= kPending;
        Result = OwnerRelease::Pending;
      }
    } while (!Word.compare_exchange_weak(Old, New, std::memory_order_acq_rel));
    return Result;
  }

  /// Sets the escaped flag. It stays set.
  void setEscaped() noexcept {
    if ((Word.load(std::memory_order_relaxed) & kEscaped) != 0) {
      return;
    }
    Word.fetch_or(kEscaped, std::memory_order_seq_cst);
  }

  /// Sets the closing flag. It stays set.
  void setClosing() noexcept {
    Word.fetch_or(kClosing, std::memory_order_seq_cst);
  }

private:
  static constexpr uint64_t kOwner = UINT64_C(1) << (2 * PinBits);
  static constexpr uint64_t kEscaped = kOwner << 1;
  static constexpr uint64_t kPending = kOwner << 2;
  static constexpr uint64_t kClosing = kOwner << 3;
  static constexpr uint64_t kAllPins = kOwner - 1;

  static constexpr unsigned shift(PinKind Kind) noexcept {
    return Kind == PinKind::Import ? 0 : PinBits;
  }
  static constexpr uint64_t unit(PinKind Kind) noexcept {
    return UINT64_C(1) << shift(Kind);
  }
  static constexpr uint64_t count(uint64_t Bits, PinKind Kind) noexcept {
    return (Bits >> shift(Kind)) & kMaxPins;
  }

  std::atomic<uint64_t> Word{kOwner};
};

} // namespace WasmEdge::GC
