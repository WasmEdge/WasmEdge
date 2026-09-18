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

TEST(WasiP3ClocksTest, InstanceNamesAreInterfaceIds) {
  EXPECT_EQ(Host::WasiP3::ClocksTypesInstance().getComponentName(),
            "wasi:clocks/types@0.3.3");
  EXPECT_EQ(Host::WasiP3::MonotonicClockInstance().getComponentName(),
            "wasi:clocks/monotonic-clock@0.3.3");
  EXPECT_EQ(Host::WasiP3::SystemClockInstance().getComponentName(),
            "wasi:clocks/system-clock@0.3.3");
}

TEST(WasiP3ClocksTest, MonotonicClockDeclaresItsInterface) {
  Host::WasiP3::MonotonicClockInstance Clock;
  auto *Now = Clock.findFunction("now");
  ASSERT_NE(Now, nullptr);
  EXPECT_FALSE(Now->getFuncType().isAsync());
  EXPECT_TRUE(Now->getFuncType().getParamList().empty());
  ASSERT_TRUE(Now->getFuncType().getResult().has_value());
  EXPECT_EQ(*Now->getFuncType().getResult(),
            ComponentValType(ComponentTypeCode::U64));
  auto *WaitFor = Clock.findFunction("wait-for");
  ASSERT_NE(WaitFor, nullptr);
  EXPECT_TRUE(WaitFor->getFuncType().isAsync());
  ASSERT_EQ(WaitFor->getFuncType().getParamList().size(), 1u);
  EXPECT_EQ(WaitFor->getFuncType().getParamList()[0].getLabel(), "how-long");
  EXPECT_FALSE(WaitFor->getFuncType().getResult().has_value());
  auto *WaitUntil = Clock.findFunction("wait-until");
  ASSERT_NE(WaitUntil, nullptr);
  EXPECT_TRUE(WaitUntil->getFuncType().isAsync());
  EXPECT_EQ(WaitUntil->getFuncType().getParamList()[0].getLabel(), "when");
  EXPECT_NE(Clock.findFunction("get-resolution"), nullptr);
  EXPECT_NE(Clock.findType("mark"), nullptr);
  EXPECT_NE(Clock.findType("duration"), nullptr);
}

TEST(WasiP3ClocksTest, MonotonicNowIsMonotone) {
  Host::WasiP3::MonotonicClockInstance Clock;
  auto First = call(Clock, "now", {});
  auto Second = call(Clock, "now", {});
  ASSERT_TRUE(First);
  ASSERT_TRUE(Second);
  EXPECT_LE(getU64(First), getU64(Second));
}

TEST(WasiP3ClocksTest, MonotonicResolutionIsPositive) {
  Host::WasiP3::MonotonicClockInstance Clock;
  auto Res = call(Clock, "get-resolution", {});
  ASSERT_TRUE(Res);
  EXPECT_GT(getU64(Res), 0u);
}

TEST(WasiP3ClocksTest, WaitForSleepsAtLeastDuration) {
  Host::WasiP3::MonotonicClockInstance Clock;
  const auto T0 = std::chrono::steady_clock::now();
  auto Res = call(Clock, "wait-for", {ComponentValVariant{uint64_t(20000000)}});
  ASSERT_TRUE(Res);
  EXPECT_TRUE(Res->empty());
  EXPECT_GE(std::chrono::steady_clock::now() - T0, 20ms);
}

TEST(WasiP3ClocksTest, WaitUntilInPastReturnsAtOnce) {
  Host::WasiP3::MonotonicClockInstance Clock;
  auto Now = call(Clock, "now", {});
  ASSERT_TRUE(Now);
  const auto T0 = std::chrono::steady_clock::now();
  auto Res = call(Clock, "wait-until", {ComponentValVariant{getU64(Now) - 1}});
  ASSERT_TRUE(Res);
  EXPECT_LT(std::chrono::steady_clock::now() - T0, 100ms);
}

TEST(WasiP3ClocksTest, WaitUntilInFutureSleeps) {
  Host::WasiP3::MonotonicClockInstance Clock;
  auto Now = call(Clock, "now", {});
  ASSERT_TRUE(Now);
  const uint64_t When = getU64(Now) + 20000000;
  auto Res = call(Clock, "wait-until", {ComponentValVariant{When}});
  ASSERT_TRUE(Res);
  auto After = call(Clock, "now", {});
  ASSERT_TRUE(After);
  EXPECT_GE(getU64(After), When);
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

TEST(WasiP3ClocksTest, SystemNowIsRecentInstant) {
  Host::WasiP3::SystemClockInstance Clock;
  auto *Now = Clock.findFunction("now");
  ASSERT_NE(Now, nullptr);
  ASSERT_TRUE(Now->getFuncType().getResult().has_value());
  const auto *Ty =
      *Clock.getType(Now->getFuncType().getResult()->getTypeIndex());
  ASSERT_NE(Ty, nullptr);
  ASSERT_TRUE(Ty->getDefValType().isRecordTy());
  EXPECT_EQ(Ty->getDefValType().getRecord().LabelTypes[0].getLabel(),
            "seconds");
  EXPECT_EQ(Ty->getDefValType().getRecord().LabelTypes[1].getLabel(),
            "nanoseconds");
  auto Res = call(Clock, "now", {});
  ASSERT_TRUE(Res);
  const auto &Aggregate = std::get<std::shared_ptr<ValComp>>((*Res)[0]);
  ASSERT_TRUE(Aggregate);
  const auto &R = std::get<RecordVal>(Aggregate->V);
  ASSERT_EQ(R.Fields.size(), 2u);
  // After 2023-11-14T22:13:20Z, and the remainder is below one second.
  EXPECT_GT(std::get<int64_t>(R.Fields[0]), int64_t(1700000000));
  EXPECT_LT(std::get<uint32_t>(R.Fields[1]), 1000000000u);
  EXPECT_NE(Clock.findType("instant"), nullptr);
  EXPECT_NE(Clock.findType("duration"), nullptr);
}

TEST(WasiP3ClocksTest, SystemResolutionIsPositive) {
  Host::WasiP3::SystemClockInstance Clock;
  auto Res = call(Clock, "get-resolution", {});
  ASSERT_TRUE(Res);
  EXPECT_GT(getU64(Res), 0u);
}

TEST(WasiP3ClocksTest, TypesInstanceExportsDuration) {
  Host::WasiP3::ClocksTypesInstance Types;
  const auto *Duration = Types.findType("duration");
  ASSERT_NE(Duration, nullptr);
  ASSERT_TRUE(Duration->getDefValType().isPrimValType());
  EXPECT_EQ(Duration->getDefValType().getPrimValType(), PrimValType::U64);
}

} // namespace
