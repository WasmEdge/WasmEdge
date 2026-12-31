// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/gc/nodetable.h - Table of module nodes -------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the node table of the collector: entries that never move,
/// named by ids of an index and a generation.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/errcode.h"
#include "system/allocator.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <new>
#include <utility>

namespace WasmEdge {

struct LayoutDigest;

namespace GC {

/// Id of an entry in a node table. Index 0 and generation 0 name no entry.
template <unsigned IndexBits, unsigned GenerationBits> struct NodeId {
  static_assert(IndexBits >= 1 && IndexBits <= 32, "the index has 32 bits");
  static_assert(GenerationBits >= 1 && GenerationBits <= 32,
                "the generation has 32 bits");

  static constexpr uint64_t kIndexCount = UINT64_C(1) << IndexBits;
  static constexpr uint32_t kMaxGeneration =
      static_cast<uint32_t>((UINT64_C(1) << GenerationBits) - 1);

  uint32_t Index = 0;
  uint32_t Generation = 0;
};

/// Table of entries that grows in chunks and never moves an entry. `EntryT` has
/// `uint32_t Index`, `std::atomic<uint32_t> Generation`, and `EntryT
/// *NextFree`. The table has no mutex. The `Locked` functions need the release
/// lock of the owner of the table. The table cannot assert it.
template <typename EntryT, typename IdT> class NodeTable {
  using Slot = std::atomic<EntryT *>;
  static_assert(sizeof(Slot) == sizeof(EntryT *) && Slot::is_always_lock_free,
                "a zero-filled directory holds null pointers");

public:
  static constexpr uint32_t kChunkEntries = static_cast<uint32_t>(
      std::min<uint64_t>(UINT64_C(4096), IdT::kIndexCount));

  /// Memory for one growth. The destructor releases what the table did not
  /// take, so it must run with no lock held.
  class Growth {
  public:
    Growth(Growth &&Other) noexcept
        : Chunk(std::exchange(Other.Chunk, nullptr)),
          Directory(std::exchange(Other.Directory, nullptr)) {}
    Growth &operator=(Growth &&) = delete;
    ~Growth() noexcept {
      delete[] Chunk;
      if (Directory != nullptr) {
        releaseDirectory(Directory);
      }
    }

  private:
    friend class NodeTable;
    Growth() noexcept = default;

    EntryT *Chunk = nullptr;
    Slot *Directory = nullptr;
  };

  NodeTable() noexcept = default;
  NodeTable(const NodeTable &) = delete;
  NodeTable &operator=(const NodeTable &) = delete;
  ~NodeTable() noexcept {
    if (Slot *Dir = Directory.load(std::memory_order_acquire)) {
      for (uint32_t I = 0; I < ChunkCount; ++I) {
        delete[] Dir[I].load(std::memory_order_relaxed);
      }
      releaseDirectory(Dir);
    }
  }

  /// Allocates the memory for one growth. The caller needs no lock.
  Expect<Growth> makeGrowth() const noexcept {
    Growth New;
    New.Chunk = new (std::nothrow) EntryT[kChunkEntries];
    if (New.Chunk == nullptr) {
      return Unexpect(ErrCode::Value::AllocationFailed);
    }
    for (uint32_t I = 0; I < kChunkEntries; ++I) {
      New.Chunk[I].Index = 0;
      New.Chunk[I].Generation.store(0, std::memory_order_relaxed);
      New.Chunk[I].NextFree = nullptr;
    }
    if (Directory.load(std::memory_order_acquire) == nullptr) {
      New.Directory = reinterpret_cast<Slot *>(
          WasmEdge::Allocator::allocate_chunk(kDirectoryBytes));
      if (New.Directory == nullptr) {
        return Unexpect(ErrCode::Value::AllocationFailed);
      }
    }
    return New;
  }

  /// Adds the chunk of `New` unless the table has all its chunks. The caller
  /// holds the release lock.
  void growLocked(Growth &New) noexcept {
    if (New.Chunk == nullptr || ChunkCount == kChunkCount) {
      return;
    }
    Slot *Dir = Directory.load(std::memory_order_acquire);
    if (Dir == nullptr) {
      assuming(New.Directory != nullptr);
      Dir = std::exchange(New.Directory, nullptr);
      Directory.store(Dir, std::memory_order_release);
    }
    EntryT *Chunk = std::exchange(New.Chunk, nullptr);
    const uint32_t Base = ChunkCount * kChunkEntries;
    for (uint32_t I = 0; I < kChunkEntries; ++I) {
      Chunk[I].Index = Base + I;
      Chunk[I].Generation.store(1, std::memory_order_release);
    }
    Dir[ChunkCount].store(Chunk, std::memory_order_release);
    ++ChunkCount;
  }

  /// Takes a free entry. Returns null if the table needs a growth or is full.
  /// The caller holds the release lock.
  EntryT *takeLocked() noexcept {
    if (EntryT *Entry = FreeList) {
      FreeList = std::exchange(Entry->NextFree, nullptr);
      return Entry;
    }
    if (NextUnused >= static_cast<uint64_t>(ChunkCount) * kChunkEntries) {
      return nullptr;
    }
    return get(static_cast<uint32_t>(NextUnused++));
  }

  /// Returns true if no take can succeed, with or without a growth. The caller
  /// holds the release lock.
  bool isFullLocked() const noexcept {
    return FreeList == nullptr && NextUnused == IdT::kIndexCount;
  }

  /// Frees a taken entry, so its id finds nothing. An entry at the last
  /// generation is retired. The caller holds the release lock.
  void freeLocked(EntryT &Entry) noexcept {
    const uint32_t Generation =
        Entry.Generation.load(std::memory_order_relaxed);
    assuming(Generation != 0);
    if (Generation == IdT::kMaxGeneration) {
      Entry.Generation.store(0, std::memory_order_release);
      return;
    }
    Entry.Generation.store(Generation + 1, std::memory_order_release);
    Entry.NextFree = FreeList;
    FreeList = &Entry;
  }

  /// Calls `F` with each entry that a take returned at least once, also with
  /// the freed ones. `F` takes and frees no entry. The caller holds the release
  /// lock.
  template <typename Fn> void forEachLocked(Fn &&F) const noexcept {
    for (uint64_t I = 1; I < NextUnused; ++I) {
      F(*get(static_cast<uint32_t>(I)));
    }
  }

  /// Returns the entry of `Index`. The chunk of the index must exist.
  EntryT *get(uint32_t Index) const noexcept {
    EntryT *Chunk = nullptr;
    const Slot *Dir = Directory.load(std::memory_order_acquire);
    if (Dir != nullptr && Index < IdT::kIndexCount) {
      Chunk = Dir[Index / kChunkEntries].load(std::memory_order_acquire);
    }
    assert(Chunk != nullptr);
    return Chunk == nullptr ? nullptr : Chunk + Index % kChunkEntries;
  }

  /// Returns the entry of `Id`, or null if its index or generation is 0 or its
  /// generation is not current. Otherwise the chunk of the index must exist.
  EntryT *find(IdT Id) const noexcept {
    if (Id.Index == 0 || Id.Generation == 0) {
      return nullptr;
    }
    EntryT *Entry = get(Id.Index);
    if (Entry == nullptr ||
        Entry->Generation.load(std::memory_order_acquire) != Id.Generation) {
      return nullptr;
    }
    return Entry;
  }

private:
  friend struct WasmEdge::LayoutDigest;

  static constexpr uint32_t kChunkCount =
      static_cast<uint32_t>(IdT::kIndexCount / kChunkEntries);
  static constexpr uint64_t kDirectoryBytes =
      static_cast<uint64_t>(kChunkCount) * sizeof(Slot);

  static void releaseDirectory(Slot *Dir) noexcept {
    WasmEdge::Allocator::release_chunk(reinterpret_cast<uint8_t *>(Dir),
                                       kDirectoryBytes);
  }

  std::atomic<Slot *> Directory{nullptr};
  uint32_t ChunkCount = 0;
  uint64_t NextUnused = 1;
  EntryT *FreeList = nullptr;
};

} // namespace GC
} // namespace WasmEdge
