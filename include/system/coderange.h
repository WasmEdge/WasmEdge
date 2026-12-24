// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/system/coderange.h - Table of guest code ranges ----------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the table of the address ranges of guest code, which a
/// fault handler reads to tell guest code from native code.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/errcode.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

namespace WasmEdge {

struct LayoutDigest;

/// Number of records in one chunk of a code range table.
inline constexpr uint32_t kRangesPerChunk = 256;

/// The address ranges of guest code of one runtime copy, one per shared state
/// block. Registrations and retirements take one mutex. A lookup takes no lock
/// and allocates nothing, so a signal handler can make it.
///
/// A record keeps its index until the table ends. A retired record is reused
/// by a later registration, so the number of records is the peak number of
/// live ranges. The chunks of records are freed only with the table.
class CodeRangeTable {
public:
  CodeRangeTable() noexcept = default;
  ~CodeRangeTable() noexcept;
  CodeRangeTable(const CodeRangeTable &) = delete;
  CodeRangeTable &operator=(const CodeRangeTable &) = delete;

  /// Register the guest code in [Start, End). Returns the index of its record.
  Expect<uint32_t> add(const void *Start, const void *End) noexcept;
  /// Retire the record `Record`, which `add` returned. After the return, no
  /// lookup that starts finds the range.
  void retire(uint32_t Record) noexcept;
  /// Whether `PC` is in a live range. Async-signal-safe.
  bool contains(uintptr_t PC) const noexcept;
  /// The live range [Start, End) that contains `PC`, or {0, 0}.
  /// Async-signal-safe.
  std::pair<uintptr_t, uintptr_t> find(uintptr_t PC) const noexcept;
  /// The number of records, which is the peak number of live ranges.
  uint32_t getRecordCount() const noexcept;
  /// The number of live ranges.
  uint32_t getLiveCount() const noexcept;

private:
  friend struct LayoutDigest;

  /// One range. An odd sequence means that the record is retired. The sequence
  /// only grows.
  struct Record {
    std::atomic<uintptr_t> Start{0};
    std::atomic<uintptr_t> End{0};
    std::atomic<uint64_t> Sequence{1};
    /// Next record of the free list, under the mutex.
    uint32_t NextFree = 0;
  };
  static_assert(std::atomic<uintptr_t>::is_always_lock_free);
  static_assert(alignof(std::atomic<uintptr_t>) == sizeof(uintptr_t));
  static_assert(std::atomic<uint64_t>::is_always_lock_free);
  static_assert(alignof(std::atomic<uint64_t>) == sizeof(uint64_t));

  struct Chunk {
    Record Records[kRangesPerChunk];
  };

  static constexpr uint32_t kMaxChunks = 1024;
  static constexpr uint32_t kNoRecord = UINT32_MAX;

  Record &getRecord(uint32_t Index) const noexcept;

  /// Guards the registrations and the retirements.
  mutable std::mutex Mutex;
  /// The number of records.
  std::atomic<uint32_t> Count{0};
  static_assert(std::atomic<uint32_t>::is_always_lock_free);
  static_assert(alignof(std::atomic<uint32_t>) == sizeof(uint32_t));
  /// The chunks of the records below the count.
  std::atomic<Chunk *> Chunks[kMaxChunks] = {};
  static_assert(std::atomic<Chunk *>::is_always_lock_free);
  static_assert(alignof(std::atomic<Chunk *>) == sizeof(Chunk *));
  /// Head of the list of retired records, under the mutex.
  uint32_t FreeHead = kNoRecord;
  /// The number of live ranges, under the mutex.
  uint32_t Live = 0;
};

/// The records of one owner of guest code, in the table of the shared state of
/// this copy. The owner retires them before it unmaps the code.
class CodeRangeRecords {
public:
  CodeRangeRecords() noexcept = default;
  ~CodeRangeRecords() noexcept { retire(); }
  CodeRangeRecords(const CodeRangeRecords &) = delete;
  CodeRangeRecords &operator=(const CodeRangeRecords &) = delete;

  /// Register the guest code in [Start, End).
  Expect<void> add(const void *Start, const void *End) noexcept;
  /// Retire every record.
  void retire() noexcept;

private:
  CodeRangeTable *Table = nullptr;
  std::vector<uint32_t> Records;
};

} // namespace WasmEdge
