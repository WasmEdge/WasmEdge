// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/common/CodeRangeTest.cpp - Code range table tests ---===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains tests of the table of guest code ranges.
///
//===----------------------------------------------------------------------===//

#include "system/coderange.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

namespace {

using namespace WasmEdge;

/// The live range, which every lookup must find.
constexpr uintptr_t LiveStart = 0x1000;
constexpr uintptr_t LiveEnd = 0x2000;
/// An address that no range covers.
constexpr uintptr_t Gap = 0x3000;

const void *toPointer(uintptr_t Address) noexcept {
  return reinterpret_cast<const void *>(Address);
}

/// The range number `Index` of the thread that registers.
uintptr_t getStart(uint32_t Index) noexcept {
  return 0x100000 + uintptr_t{Index} * 0x100;
}

/// Look up the live range and the gap until `Done`. Gives the number of wrong
/// results.
uint64_t lookUpUntil(const CodeRangeTable &Table,
                     const std::atomic<bool> &Done) noexcept {
  uint64_t Wrong = 0;
  do {
    Wrong += !Table.contains(LiveStart) + !Table.contains(LiveEnd - 1) +
             Table.contains(Gap) + Table.contains(getStart(0) + 0x80);
  } while (!Done.load(std::memory_order_acquire));
  return Wrong;
}

TEST(CodeRangeTest, LookupDuringAppend) {
  // Best-effort race: one thread appends records past the first chunk, while
  // another looks up a PC in the live range and one in no range.
  for (int Round = 0; Round < 50; ++Round) {
    CodeRangeTable Table;
    ASSERT_TRUE(Table.add(toPointer(LiveStart), toPointer(LiveEnd)));
    std::atomic<bool> Done{false};
    uint32_t Failures = 0;
    std::thread Writer([&]() {
      for (uint32_t I = 0; I < 2 * kRangesPerChunk; ++I) {
        Failures +=
            !Table.add(toPointer(getStart(I)), toPointer(getStart(I) + 0x80));
      }
      Done.store(true, std::memory_order_release);
    });
    EXPECT_EQ(lookUpUntil(Table, Done), 0U);
    Writer.join();
    EXPECT_EQ(Failures, 0U);
    EXPECT_EQ(Table.getRecordCount(), 2 * kRangesPerChunk + 1);
    EXPECT_EQ(Table.getLiveCount(), 2 * kRangesPerChunk + 1);
    EXPECT_TRUE(Table.contains(getStart(2 * kRangesPerChunk - 1)));
  }
}

TEST(CodeRangeTest, LookupDuringReuse) {
  // Best-effort race: one thread registers and retires ranges in retired
  // records, each time in the other one of two ranges far apart. Another
  // thread looks up a PC in the live range, a PC in no range, a PC in a range
  // that stays retired, and a PC between the two ranges, which only a record
  // read while it changes could cover.
  constexpr uintptr_t RetiredStart = 0x5000;
  constexpr uintptr_t Low = 0x300000;
  constexpr uintptr_t High = 0x400000;
  constexpr uintptr_t Between = 0x380000;
  constexpr uint32_t Hot = 4;
  for (int Round = 0; Round < 20; ++Round) {
    CodeRangeTable Table;
    std::vector<uint32_t> Records;
    auto Retired =
        Table.add(toPointer(RetiredStart), toPointer(RetiredStart + 0x80));
    ASSERT_TRUE(Retired);
    ASSERT_TRUE(Table.add(toPointer(LiveStart), toPointer(LiveEnd)));
    for (uint32_t I = 0; I < Hot; ++I) {
      auto Record = Table.add(toPointer(High), toPointer(High + 0x80));
      ASSERT_TRUE(Record);
      Records.push_back(*Record);
    }
    Table.retire(*Retired);
    for (const uint32_t Record : Records) {
      Table.retire(Record);
    }
    ASSERT_EQ(Table.getLiveCount(), 1U);
    const uint32_t Count = Table.getRecordCount();
    std::atomic<bool> Done{false};
    uint32_t Failures = 0;
    std::thread Writer([&]() {
      for (uint32_t I = 0; I < 20000; ++I) {
        const uintptr_t Start = I % 2 == 0 ? Low : High;
        std::vector<uint32_t> Added;
        for (uint32_t J = 0; J < Hot; ++J) {
          if (auto Record =
                  Table.add(toPointer(Start), toPointer(Start + 0x80));
              Record) {
            Added.push_back(*Record);
          } else {
            ++Failures;
          }
        }
        for (const uint32_t Record : Added) {
          Table.retire(Record);
        }
      }
      Done.store(true, std::memory_order_release);
    });
    uint64_t Wrong = 0;
    do {
      Wrong += !Table.contains(LiveStart) + Table.contains(Gap) +
               Table.contains(RetiredStart) + Table.contains(Between);
    } while (!Done.load(std::memory_order_acquire));
    Writer.join();
    EXPECT_EQ(Wrong, 0U);
    EXPECT_EQ(Failures, 0U);
    EXPECT_EQ(Table.getRecordCount(), Count);
    EXPECT_EQ(Table.getLiveCount(), 1U);
  }
}

TEST(CodeRangeTest, RetiredRecordIsReused) {
  // Test 1000 registrations, each retired before the next one.
  CodeRangeTable Table;
  for (uint32_t I = 0; I < 1000; ++I) {
    const auto Start = getStart(I);
    auto Record = Table.add(toPointer(Start), toPointer(Start + 0x80));
    ASSERT_TRUE(Record);
    EXPECT_TRUE(Table.contains(Start));
    EXPECT_TRUE(Table.contains(Start + 0x7F));
    EXPECT_FALSE(Table.contains(Start + 0x80));
    EXPECT_EQ(Table.getLiveCount(), 1U);
    Table.retire(*Record);
    EXPECT_FALSE(Table.contains(Start));
    EXPECT_EQ(Table.getLiveCount(), 0U);
  }
  EXPECT_EQ(Table.getRecordCount(), 1U);
}

} // namespace
