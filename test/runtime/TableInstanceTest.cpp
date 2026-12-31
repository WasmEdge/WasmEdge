// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/runtime/TableInstanceTest.cpp -----------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Tests for TableInstance: shrinking and regrowing the element storage, the
/// size limit, and the read guard.
///
//===----------------------------------------------------------------------===//

#include "common/types.h"
#include "gc/controller.h"
#include "runtime/instance/table.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <thread>
#include <vector>

namespace {

using namespace WasmEdge;

TEST(TableInstanceTest, ShrinkAndRegrow) {
  Runtime::Instance::TableInstance Table(
      AST::TableType(TypeCode::FuncRef, 1, 3));
  const auto *SizePtr = Table.getSizePtr();
  auto **DataPtr = Table.getDataAddr();
  ASSERT_TRUE(Table.growTable(2));
  EXPECT_FALSE(Table.shrinkTable(4));
  ASSERT_TRUE(Table.shrinkTable(2));
  EXPECT_EQ(Table.getSize(), 1U);
  EXPECT_EQ(*SizePtr, 1U);
  EXPECT_EQ(DataPtr, Table.getDataAddr());
  ASSERT_TRUE(Table.growTable(2));
  EXPECT_EQ(*SizePtr, 3U);
  ASSERT_TRUE(Table.shrinkTable(3));
  EXPECT_EQ(*SizePtr, 0U);
  ASSERT_TRUE(Table.growTable(1));
  EXPECT_TRUE(Table.getRefAddr(0)->isNull());
}

TEST(TableInstanceTest, OverlappingCopies) {
  // Test copies inside one table.
  //   1. A copy to a higher index that overlaps its source.
  //   2. A copy to a lower index that overlaps its source.
  //   3. A copy of the whole table onto itself.
  Runtime::Instance::TableInstance Table(
      AST::TableType(TypeCode::AnyRef, 8, 8));
  const auto Reset = [&Table]() {
    for (uint32_t I = 0; I < 8; ++I) {
      ASSERT_TRUE(Table.setRefAddr(I, RefVariant::makeI31(I)));
    }
  };
  const auto Expect = [&Table](std::vector<uint32_t> Want) {
    for (uint32_t I = 0; I < 8; ++I) {
      EXPECT_TRUE(Table.getRefAddr(I)->isSameRef(RefVariant::makeI31(Want[I])))
          << I;
    }
  };
  const auto Self = [&Table]() { return Table.getRefs(0, 8).value(); };

  // 1.
  Reset();
  ASSERT_TRUE(Table.setRefs(Self(), 2, 0, 5, nullptr));
  Expect({0, 1, 0, 1, 2, 3, 4, 7});

  // 2.
  Reset();
  ASSERT_TRUE(Table.setRefs(Self(), 0, 3, 5, nullptr));
  Expect({3, 4, 5, 6, 7, 5, 6, 7});

  // 3.
  Reset();
  ASSERT_TRUE(Table.setRefs(Self(), 0, 0, 8, nullptr));
  Expect({0, 1, 2, 3, 4, 5, 6, 7});
}

TEST(TableInstanceTest, SizeLimit) {
  Runtime::Instance::TableInstance Clamped(AST::TableType(TypeCode::FuncRef, 5),
                                           2);
  EXPECT_EQ(Clamped.getSize(), 2U);
  EXPECT_EQ(*Clamped.getSizePtr(), 2U);
  EXPECT_FALSE(Clamped.growTable(1));

  Runtime::Instance::TableInstance Table(
      AST::TableType(TypeCode::FuncRef, 1, 8), 4);
  EXPECT_EQ(Table.getSizeLimit(), 4U);
  EXPECT_FALSE(Table.growTable(4));
  ASSERT_TRUE(Table.growTable(3));
  EXPECT_EQ(Table.getSize(), 4U);
  EXPECT_FALSE(Table.growTable(1));

  Runtime::Instance::TableInstance Unlimited(
      AST::TableType(TypeCode::FuncRef, 1, 8));
  EXPECT_TRUE(Unlimited.growTable(7));
}

TEST(TableInstanceTest, ReadGuardLoadsOneEntry) {
  // Test a guard while another thread calls `setRefAddr` for the same
  // entry and `growTable`. A load gives the old or the new reference,
  // and the entries that the guard saw stay readable. This is a best-effort
  // race.
  Runtime::Instance::TableInstance Table(AST::TableType(TypeCode::AnyRef, 1));
  const auto Old = RefVariant::makeI31(1), New = RefVariant::makeI31(2);
  ASSERT_TRUE(Table.setRefAddr(0, Old));
  const auto Ctrl = Table.getContainerRecord().getController();
  ASSERT_TRUE(Ctrl);
  std::atomic<bool> Done = false;
  uint64_t Loads = 0;
  std::thread Reader([&] {
    uint64_t Size = 1;
    while (!Done.load(std::memory_order_relaxed)) {
      const auto Guard = Table.readLock();
      const auto Refs = Guard.getRefs();
      EXPECT_GE(Refs.size(), Size);
      Size = Refs.size();
      const auto First = Guard.load(0);
      EXPECT_TRUE(First.isSameRef(Old) || First.isSameRef(New));
      EXPECT_TRUE(Size == 1 || Guard.load(Size - 1).isSameRef(New));
      ++Loads;
    }
  });
  {
    std::vector<ValVariant> Stack;
    const auto Reg = (*Ctrl)->registerStack(Stack);
    for (uint32_t I = 0; I < 2000; ++I) {
      EXPECT_TRUE(Table.setRefAddr(0, I % 2 == 0 ? New : Old));
      if (I % 20 == 0) {
        EXPECT_TRUE(Table.growTable(1, New));
      }
    }
  }
  Done = true;
  Reader.join();
  EXPECT_EQ(Table.getSize(), 101U);
  EXPECT_TRUE(Table.loadRef(0)->isSameRef(Old));
  EXPECT_TRUE(Table.loadRef(100)->isSameRef(New));
  const auto Outside = Table.loadRef(101);
  ASSERT_FALSE(Outside);
  EXPECT_EQ(Outside.error(), ErrCode::Value::TableOutOfBounds);
}

#if !defined(NDEBUG) && GTEST_HAS_DEATH_TEST
TEST(TableInstanceTest, SafepointUnderGuardAborts) {
  // Test the debug check of a thread that reaches a safepoint or enters a
  // NativeScope with a guard.
  Runtime::Instance::TableInstance Table(AST::TableType(TypeCode::AnyRef, 1));
  const auto Ctrl = Table.getContainerRecord().getController();
  ASSERT_TRUE(Ctrl);
  std::vector<ValVariant> Stack;
  const auto Reg = (*Ctrl)->registerStack(Stack);
  {
    const auto Guard = Table.readLock();
    EXPECT_DEATH((*Ctrl)->gcSafepoint(), "");
    EXPECT_DEATH(const GC::NativeScope Native(**Ctrl), "");
  }
  (*Ctrl)->gcSafepoint();
  const GC::NativeScope Native(**Ctrl);
}
#endif

} // namespace
