// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- test/host/wasi/WasiP3ClocksTest.cpp - wasi:clocks@0.3.3 host ------===//

#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "host/wasi/component/clocks.h"
#include "host/wasi/p3/clocks.h"
#include "hostcall.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <memory>

namespace {

using namespace WasmEdge;
using namespace std::chrono_literals;

using HostTest::call;
using HostTest::getU64;

TEST(WasiP3ClocksTest, InstancesAndTypes) {
  // Test the instances of wasi:clocks and the types they export.
  //
  //   1.  Each instance is named by its interface id.
  //   2.  The types instance exports `duration` as a u64.
  //   3.  The clocks export `duration` and the type of their readings.
  Host::WasiP3::ClocksTypesInstance Types;
  Host::WasiP3::MonotonicClockInstance Monotonic;
  Host::WasiP3::SystemClockInstance System;

  // 1. The ids of WASI 0.3.3.
  EXPECT_EQ(Types.getComponentName(), "wasi:clocks/types@0.3.3");
  EXPECT_EQ(Monotonic.getComponentName(), "wasi:clocks/monotonic-clock@0.3.3");
  EXPECT_EQ(System.getComponentName(), "wasi:clocks/system-clock@0.3.3");

  // 2. `duration` is a primitive type.
  {
    const auto *Duration = Types.findType("duration");
    ASSERT_NE(Duration, nullptr);
    ASSERT_TRUE(Duration->getDefValType().isPrimValType());
    EXPECT_EQ(Duration->getDefValType().getPrimValType(), PrimValType::U64);
  }

  // 3. The `mark` of monotonic-clock and the `instant` of system-clock.
  EXPECT_NE(Monotonic.findType("mark"), nullptr);
  EXPECT_NE(Monotonic.findType("duration"), nullptr);
  EXPECT_NE(System.findType("instant"), nullptr);
  EXPECT_NE(System.findType("duration"), nullptr);
}

TEST(WasiP3ClocksTest, MonotonicClock) {
  // Test wasi:clocks/monotonic-clock.
  //
  //   1.  `now` does not go back.
  //   2.  The resolution is positive.
  //   3.  `wait-for` sleeps at least its duration.
  //   4.  `wait-until` a mark in the past returns at once.
  //   5.  `wait-until` a mark in the future sleeps until it.
  Host::WasiP3::MonotonicClockInstance Clock;

  // 1. Two readings in a row.
  {
    auto First = call(Clock, "now", {});
    auto Second = call(Clock, "now", {});
    ASSERT_TRUE(First);
    ASSERT_TRUE(Second);
    EXPECT_LE(getU64(First), getU64(Second));
  }

  // 2. The resolution in nanoseconds.
  {
    auto Res = call(Clock, "get-resolution", {});
    ASSERT_TRUE(Res);
    EXPECT_GT(getU64(Res), 0u);
  }

  // 3. A wait of 20 ms returns nothing.
  {
    const auto T0 = std::chrono::steady_clock::now();
    auto Res =
        call(Clock, "wait-for", {ComponentValVariant{uint64_t(20000000)}});
    ASSERT_TRUE(Res);
    EXPECT_TRUE(Res->empty());
    EXPECT_GE(std::chrono::steady_clock::now() - T0, 20ms);
  }

  // 4. The mark just before now.
  {
    auto Now = call(Clock, "now", {});
    ASSERT_TRUE(Now);
    const auto T0 = std::chrono::steady_clock::now();
    auto Res =
        call(Clock, "wait-until", {ComponentValVariant{getU64(Now) - 1}});
    ASSERT_TRUE(Res);
    EXPECT_LT(std::chrono::steady_clock::now() - T0, 100ms);
  }

  // 5. The mark 20 ms after now.
  {
    auto Now = call(Clock, "now", {});
    ASSERT_TRUE(Now);
    const uint64_t When = getU64(Now) + 20000000;
    auto Res = call(Clock, "wait-until", {ComponentValVariant{When}});
    ASSERT_TRUE(Res);
    auto After = call(Clock, "now", {});
    ASSERT_TRUE(After);
    EXPECT_GE(getU64(After), When);
  }
}

TEST(WasiP3ClocksTest, DeadlineStaysInClockRange) {
  const auto Now = std::chrono::steady_clock::now();
  EXPECT_LT(Host::WasiComponent::getSteadyDeadline(1000000) - Now,
            std::chrono::seconds(1));
  // The longest waits do not wrap into the past.
  EXPECT_GT(Host::WasiComponent::getSteadyDeadline(UINT64_C(1) << 63) - Now,
            std::chrono::hours(24 * 365));
  EXPECT_GT(Host::WasiComponent::getSteadyDeadline(UINT64_MAX) - Now,
            std::chrono::hours(24 * 365));
}

TEST(WasiP3ClocksTest, SystemClock) {
  // Test wasi:clocks/system-clock.
  //
  //   1.  `now` is a recent instant.
  //   2.  The resolution is positive.
  Host::WasiP3::SystemClockInstance Clock;

  // 1. After 2023-11-14T22:13:20Z, and the remainder is below one second.
  {
    auto Res = call(Clock, "now", {});
    ASSERT_TRUE(Res);
    const auto &Aggregate = std::get<std::shared_ptr<ValComp>>((*Res)[0]);
    ASSERT_TRUE(Aggregate);
    const auto &R = std::get<RecordVal>(Aggregate->V);
    ASSERT_EQ(R.Fields.size(), 2u);
    EXPECT_GT(std::get<int64_t>(R.Fields[0]), int64_t(1700000000));
    EXPECT_LT(std::get<uint32_t>(R.Fields[1]), 1000000000u);
  }

  // 2. The resolution in nanoseconds.
  {
    auto Res = call(Clock, "get-resolution", {});
    ASSERT_TRUE(Res);
    EXPECT_GT(getU64(Res), 0u);
  }
}

} // namespace
