// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/runtime/TableInstanceTest.cpp -----------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Tests for TableInstance: shrinking and regrowing the element storage, and
/// the size limit.
///
//===----------------------------------------------------------------------===//

#include "common/types.h"
#include "runtime/instance/table.h"

#include <gtest/gtest.h>

namespace {

using namespace WasmEdge;

TEST(TableInstanceTest, ShrinkAndRegrow) {
  Runtime::Instance::TableInstance Table(
      AST::TableType(TypeCode::FuncRef, 1, 3));
  const auto *SizePtr = Table.getSizePtr();
  auto **DataPtr = &Table.getDataPtr();
  ASSERT_TRUE(Table.growTable(2));
  EXPECT_FALSE(Table.shrinkTable(4));
  ASSERT_TRUE(Table.shrinkTable(2));
  EXPECT_EQ(Table.getSize(), 1U);
  EXPECT_EQ(*SizePtr, 1U);
  EXPECT_EQ(DataPtr, &Table.getDataPtr());
  ASSERT_TRUE(Table.growTable(2));
  EXPECT_EQ(*SizePtr, 3U);
  ASSERT_TRUE(Table.shrinkTable(3));
  EXPECT_EQ(*SizePtr, 0U);
  ASSERT_TRUE(Table.growTable(1));
  EXPECT_TRUE(Table.getRefAddr(0)->isNull());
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

} // namespace
