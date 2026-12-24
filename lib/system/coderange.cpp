// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "system/coderange.h"

#include "runtime/sharedstate.h"

#include <new>

namespace WasmEdge {

CodeRangeTable::~CodeRangeTable() noexcept {
  for (auto &Pointer : Chunks) {
    delete Pointer.load(std::memory_order_relaxed);
  }
}

CodeRangeTable::Record &
CodeRangeTable::getRecord(uint32_t Index) const noexcept {
  return Chunks[Index / kRangesPerChunk]
      .load(std::memory_order_acquire)
      ->Records[Index % kRangesPerChunk];
}

Expect<uint32_t> CodeRangeTable::add(const void *Start,
                                     const void *End) noexcept {
  const std::lock_guard Lock(Mutex);
  uint32_t Index = FreeHead;
  if (Index != kNoRecord) {
    FreeHead = getRecord(Index).NextFree;
  } else {
    Index = Count.load(std::memory_order_relaxed);
    if (Index % kRangesPerChunk == 0) {
      if (Index / kRangesPerChunk >= kMaxChunks) {
        return Unexpect(ErrCode::Value::AllocationFailed);
      }
      auto *const New = new (std::nothrow) Chunk;
      if (New == nullptr) {
        return Unexpect(ErrCode::Value::AllocationFailed);
      }
      Chunks[Index / kRangesPerChunk].store(New, std::memory_order_release);
    }
    Count.store(Index + 1, std::memory_order_release);
  }
  auto &Rec = getRecord(Index);
  Rec.Start.store(reinterpret_cast<uintptr_t>(Start),
                  std::memory_order_release);
  Rec.End.store(reinterpret_cast<uintptr_t>(End), std::memory_order_release);
  Rec.Sequence.fetch_add(1, std::memory_order_release);
  ++Live;
  return Index;
}

void CodeRangeTable::retire(uint32_t Record) noexcept {
  const std::lock_guard Lock(Mutex);
  auto &Rec = getRecord(Record);
  Rec.Sequence.fetch_add(1, std::memory_order_release);
  Rec.NextFree = FreeHead;
  FreeHead = Record;
  --Live;
}

bool CodeRangeTable::contains(uintptr_t PC) const noexcept {
  return find(PC).second != 0;
}

std::pair<uintptr_t, uintptr_t>
CodeRangeTable::find(uintptr_t PC) const noexcept {
  const uint32_t Size = Count.load(std::memory_order_acquire);
  for (uint32_t Index = 0; Index < Size; ++Index) {
    const auto &Rec = getRecord(Index);
    const uint64_t Before = Rec.Sequence.load(std::memory_order_acquire);
    if (Before % 2 != 0) {
      continue;
    }
    const uintptr_t Start = Rec.Start.load(std::memory_order_acquire);
    const uintptr_t End = Rec.End.load(std::memory_order_acquire);
    if (Rec.Sequence.load(std::memory_order_acquire) != Before) {
      continue;
    }
    if (Start <= PC && PC < End) {
      return {Start, End};
    }
  }
  return {0, 0};
}

uint32_t CodeRangeTable::getRecordCount() const noexcept {
  return Count.load(std::memory_order_acquire);
}

uint32_t CodeRangeTable::getLiveCount() const noexcept {
  const std::lock_guard Lock(Mutex);
  return Live;
}

Expect<void> CodeRangeRecords::add(const void *Start,
                                   const void *End) noexcept {
  if (Table == nullptr) {
    Table = &Runtime::getSharedState().CodeRanges;
  }
  Records.reserve(Records.size() + 1);
  EXPECTED_TRY(const uint32_t Record, Table->add(Start, End));
  Records.push_back(Record);
  return {};
}

void CodeRangeRecords::retire() noexcept {
  for (const uint32_t Record : Records) {
    Table->retire(Record);
  }
  Records.clear();
}

} // namespace WasmEdge
