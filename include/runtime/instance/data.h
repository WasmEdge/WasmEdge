// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/runtime/instance/data.h - Data Instance definition -------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the data instance definition in store manager.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/span.h"
#include "common/types.h"

#include <cstdint>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Runtime {
namespace Instance {

/// A dropped segment stays valid and has no bytes. Another thread can drop the
/// segment at any time, so each reader holds the entry lock.
class DataInstance {
public:
  DataInstance() = delete;
  DataInstance(const uint64_t Offset, Span<const Byte> Init) noexcept
      : Off(Offset), Data(Init.begin(), Init.end()) {}

  /// Get offset in data instance.
  uint64_t getOffset() const noexcept { return Off; }

  /// Get data in data instance. The caller holds the entry lock, or no other
  /// thread uses the segment.
  Span<const Byte> getData() const noexcept { return Data; }

  /// Return the result of `F` for the bytes, and hold the entry lock meanwhile.
  /// `F` keeps no span, takes no other entry lock, reaches no safepoint, and
  /// writes no log.
  template <typename Fn> auto withData(Fn &&F) const {
    const std::shared_lock Lock(EntryMtx);
    return std::forward<Fn>(F)(getData());
  }

  /// Copy the bytes from `Offset` to `Dst`. Returns false and copies nothing if
  /// the segment is too short.
  bool copyOut(const uint64_t Offset, Span<Byte> Dst) const noexcept {
    return withData([&](Span<const Byte> Src) noexcept {
      if (Offset > Src.size() || Dst.size() > Src.size() - Offset) {
        return false;
      }
      if (!Dst.empty()) {
        std::memcpy(Dst.data(), Src.data() + Offset, Dst.size());
      }
      return true;
    });
  }

  /// Load bytes to value.
  ValVariant loadValue(const uint64_t Offset, const uint32_t N) const noexcept {
    assuming(N <= 16);
    EndianValue<uint128_t> Value;
    if (unlikely(!copyOut(
            Offset, Span<Byte>(reinterpret_cast<Byte *>(&Value.raw()), N)))) {
      return 0;
    }
    if constexpr (Endian::native == Endian::big) {
      Value.raw() >>= (128 - N * 8);
    }
    return Value.le();
  }

  /// Clear data in data instance.
  void clear() noexcept {
    const std::unique_lock Lock(EntryMtx);
    Data.clear();
    Dropped = true;
  }

  bool isDropped() const noexcept {
    const std::shared_lock Lock(EntryMtx);
    return Dropped;
  }

private:
  friend struct WasmEdge::LayoutDigest;

  /// \name Data of data instance.
  /// @{
  mutable std::shared_mutex EntryMtx;
  const uint64_t Off;
  std::vector<Byte> Data;
  bool Dropped = false;
  /// @}
};

} // namespace Instance
} // namespace Runtime
} // namespace WasmEdge
