// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/gc/GCConcurrencyTest.cpp - Concurrency tests --------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains tests for guest threads and cycles at the same time:
/// table grows, shared containers, segment readers, async calls, and long
/// loops.
///
//===----------------------------------------------------------------------===//

#include "gchelpers.h"
#include "gcmodule.h"

#include "common/spdlog.h"
#include "runtime/instance/table.h"
#include "runtime/stackmgr.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace WasmEdge;
using namespace WasmEdge::GCTest;
using Runtime::Instance::TableInstance;

/// No error is logged during the scope.
class QuietLog {
public:
  QuietLog() : Level(spdlog::get_level()) {
    spdlog::set_level(spdlog::level::off);
  }
  ~QuietLog() { spdlog::set_level(Level); }

private:
  const spdlog::level::level_enum Level;
};

/// Run `collect` of the process on another thread, with a pause of `Pause`
/// between two cycles, until the scope ends. Each cycle completes.
class CycleLoop {
public:
  explicit CycleLoop(
      std::chrono::milliseconds Pause = std::chrono::milliseconds(1))
      : Thread([this, Pause] {
          while (!Stop.load()) {
            EXPECT_TRUE(getProcessController().collect());
            Cycles.fetch_add(1);
            std::this_thread::sleep_for(Pause);
          }
        }) {}
  ~CycleLoop() {
    Stop.store(true);
    Thread.join();
  }
  uint32_t getCycles() const noexcept { return Cycles.load(); }

private:
  std::atomic<bool> Stop{false};
  std::atomic<uint32_t> Cycles{0};
  std::thread Thread;
};

// (module
//   (type $S (struct (field i32)))
//   (table $t (export "t") 1 5000 anyref)
//   (func (export "grow") (result i32)
//     (table.grow $t (ref.null any) (i32.const 1)))
//   (func (export "grow-struct") (param i32) (result i32)
//     (table.grow $t (struct.new $S (local.get 0)) (i32.const 1)))
//   (func (export "set") (param i32 i32)
//     (table.set $t (local.get 0) (struct.new $S (local.get 1))))
//   (func (export "clear") (param i32)
//     (table.set $t (local.get 0) (ref.null any)))
//   (func (export "get") (param i32) (result i32)
//     (struct.get $S 0 (ref.cast (ref $S) (table.get $t (local.get 0)))))
//   (func (export "size") (result i32) (table.size $t)))
const std::array<Byte, 172> GrowWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x17, 0x05, 0x5f,
    0x01, 0x7f, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x60, 0x01, 0x7f, 0x01, 0x7f,
    0x60, 0x02, 0x7f, 0x7f, 0x00, 0x60, 0x01, 0x7f, 0x00, 0x03, 0x07, 0x06,
    0x01, 0x02, 0x03, 0x04, 0x02, 0x01, 0x04, 0x06, 0x01, 0x6e, 0x01, 0x01,
    0x88, 0x27, 0x07, 0x35, 0x07, 0x01, 0x74, 0x01, 0x00, 0x04, 0x67, 0x72,
    0x6f, 0x77, 0x00, 0x00, 0x0b, 0x67, 0x72, 0x6f, 0x77, 0x2d, 0x73, 0x74,
    0x72, 0x75, 0x63, 0x74, 0x00, 0x01, 0x03, 0x73, 0x65, 0x74, 0x00, 0x02,
    0x05, 0x63, 0x6c, 0x65, 0x61, 0x72, 0x00, 0x03, 0x03, 0x67, 0x65, 0x74,
    0x00, 0x04, 0x04, 0x73, 0x69, 0x7a, 0x65, 0x00, 0x05, 0x0a, 0x41, 0x06,
    0x09, 0x00, 0xd0, 0x6e, 0x41, 0x01, 0xfc, 0x0f, 0x00, 0x0b, 0x0c, 0x00,
    0x20, 0x00, 0xfb, 0x00, 0x00, 0x41, 0x01, 0xfc, 0x0f, 0x00, 0x0b, 0x0b,
    0x00, 0x20, 0x00, 0x20, 0x01, 0xfb, 0x00, 0x00, 0x26, 0x00, 0x0b, 0x08,
    0x00, 0x20, 0x00, 0xd0, 0x6e, 0x26, 0x00, 0x0b, 0x0d, 0x00, 0x20, 0x00,
    0x25, 0x00, 0xfb, 0x16, 0x00, 0xfb, 0x02, 0x00, 0x00, 0x0b, 0x05, 0x00,
    0xfc, 0x10, 0x00, 0x0b};

// (module
//   (type $S (struct (field i32)))
//   (import "a" "t" (table $t 1 5000 anyref))
//   (import "host" "collect" (func $collect))
//   (func (export "grow") (result i32)
//     (table.grow $t (ref.null any) (i32.const 1)))
//   (func (export "collect-get") (param i32) (result i32)
//     (call $collect)
//     (struct.get $S 0 (ref.cast (ref $S) (table.get $t (local.get 0))))))
const std::array<Byte, 113> GrowUserWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x11, 0x04, 0x5f,
    0x01, 0x7f, 0x00, 0x60, 0x00, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x60, 0x01,
    0x7f, 0x01, 0x7f, 0x02, 0x1a, 0x02, 0x01, 0x61, 0x01, 0x74, 0x01, 0x6e,
    0x01, 0x01, 0x88, 0x27, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x07, 0x63, 0x6f,
    0x6c, 0x6c, 0x65, 0x63, 0x74, 0x00, 0x01, 0x03, 0x03, 0x02, 0x02, 0x03,
    0x07, 0x16, 0x02, 0x04, 0x67, 0x72, 0x6f, 0x77, 0x00, 0x01, 0x0b, 0x63,
    0x6f, 0x6c, 0x6c, 0x65, 0x63, 0x74, 0x2d, 0x67, 0x65, 0x74, 0x00, 0x02,
    0x0a, 0x1b, 0x02, 0x09, 0x00, 0xd0, 0x6e, 0x41, 0x01, 0xfc, 0x0f, 0x00,
    0x0b, 0x0f, 0x00, 0x10, 0x00, 0x20, 0x00, 0x25, 0x00, 0xfb, 0x16, 0x00,
    0xfb, 0x02, 0x00, 0x00, 0x0b};

/// A runner of `GrowUserWasm` for `E`, which imports the table of `Owner`.
std::unique_ptr<GuestRunner>
makeGrowUser(Engine E, const Runtime::Instance::ModuleInstance &Owner) {
  auto User = std::make_unique<GuestRunner>(E);
  User->addHostFunc("collect", {}, {}, [](auto &&...) -> Expect<void> {
    EXPECT_TRUE(getProcessController().collect());
    return {};
  });
  EXPECT_TRUE(User->getExecutor().registerModule(User->getStore(), Owner, "a"));
  EXPECT_NE(User->instantiate(GrowUserWasm), nullptr);
  return User;
}

TEST(GCConcurrencyTest, GrowFromTwoEngines) {
  // Test an interpreted and a compiled caller that each grow one table by 1,
  // 1000 times at once. Each grow returns another old size, and the table grows
  // by 2000. A build without a compiler uses two interpreted callers.
  auto Engines = getCompiledEngines();
  if (Engines.empty()) {
    Engines.push_back(Engine::Interpreter);
  }
  for (const auto E : Engines) {
    SCOPED_TRACE(getEngineName(E));
    GuestRunner Owner(Engine::Interpreter);
    const auto *A = Owner.instantiate(GrowWasm, "a");
    ASSERT_NE(A, nullptr);
    auto User = makeGrowUser(E, *A);
    constexpr uint32_t kGrows = 1000;
    const uint32_t Start = Owner.call("size");
    std::vector<uint32_t> Sizes, Others;
    std::thread Other([&] {
      for (uint32_t I = 0; I < kGrows; ++I) {
        Others.push_back(User->call("grow"));
      }
    });
    for (uint32_t I = 0; I < kGrows; ++I) {
      Sizes.push_back(Owner.call("grow"));
    }
    Other.join();
    Sizes.insert(Sizes.end(), Others.begin(), Others.end());
    std::sort(Sizes.begin(), Sizes.end());
    for (uint32_t I = 0; I < Sizes.size(); ++I) {
      ASSERT_EQ(Sizes[I], Start + I);
    }
    EXPECT_EQ(Owner.call("size"), Start + 2 * kGrows);
    User.reset();
  }
}

TEST(GCConcurrencyTest, GrowInitializerSurvives) {
  // Test table.grow with a new struct as the initializer while another thread
  // runs cycles without a break. Each new entry holds its struct.
  // Best-effort race.
  forEachEngine([](Engine E) {
    GuestRunner R(E);
    ASSERT_NE(R.instantiate(GrowWasm), nullptr);
    {
      const CycleLoop Loop;
      for (uint32_t I = 1; I < 2000; ++I) {
        EXPECT_EQ(R.call("grow-struct", {I}), I);
      }
    }
    EXPECT_TRUE(getProcessController().collect());
    for (uint32_t I = 1; I < 2000; ++I) {
      ASSERT_EQ(R.call("get", {I}), I);
    }
  });
}

TEST(GCConcurrencyTest, SharedTableKeepsStruct) {
  // Test a struct in a table of one executor while another executor that
  // imports the table runs a cycle. The struct survives, and a cycle after the
  // store of null frees it.
  forEachEngine([](Engine E) {
    GuestRunner Owner(Engine::Interpreter);
    const auto *A = Owner.instantiate(GrowWasm, "a");
    ASSERT_NE(A, nullptr);
    auto User = makeGrowUser(E, *A);
    ASSERT_TRUE(Owner.invoke("set", {UINT32_C(0), UINT32_C(77)}));
    const auto *Tab = A->findTableExports("t");
    ASSERT_NE(Tab, nullptr);
    const uint64_t Word = Tab->loadRef(0)->getOffset();
    EXPECT_EQ(User->call("collect-get", {UINT32_C(0)}), 77U);
    EXPECT_TRUE(isLiveInProcess(Word));
    ASSERT_TRUE(Owner.invoke("clear", {UINT32_C(0)}));
    EXPECT_TRUE(getProcessController().collect());
    EXPECT_FALSE(isLiveInProcess(Word));
    User.reset();
  });
}

// (module
//   (type $S (struct (field i32) (field i32)))
//   (table $t 100 anyref)
//   (func (export "churn") (param $n i32) (result i32) (local $i i32)
//     (block $done
//       (loop $l
//         (br_if $done (i32.ge_u (local.get $i) (local.get $n)))
//         (table.set $t (i32.rem_u (local.get $i) (i32.const 100))
//           (struct.new $S (local.get $i) (local.get $i)))
//         (local.set $i (i32.add (local.get $i) (i32.const 1)))
//         (br $l)))
//     (struct.get $S 0 (ref.cast (ref $S) (table.get $t (i32.const 99)))))
//   (func (export "clear")
//     (table.fill $t (i32.const 0) (ref.null any) (i32.const 100))))
const std::array<Byte, 125> ChurnWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0f, 0x03, 0x5f,
    0x02, 0x7f, 0x00, 0x7f, 0x00, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x60, 0x00,
    0x00, 0x03, 0x03, 0x02, 0x01, 0x02, 0x04, 0x04, 0x01, 0x6e, 0x00, 0x64,
    0x07, 0x11, 0x02, 0x05, 0x63, 0x68, 0x75, 0x72, 0x6e, 0x00, 0x00, 0x05,
    0x63, 0x6c, 0x65, 0x61, 0x72, 0x00, 0x01, 0x0a, 0x44, 0x02, 0x35, 0x01,
    0x01, 0x7f, 0x02, 0x40, 0x03, 0x40, 0x20, 0x01, 0x20, 0x00, 0x4f, 0x0d,
    0x01, 0x20, 0x01, 0x41, 0xe4, 0x00, 0x70, 0x20, 0x01, 0x20, 0x01, 0xfb,
    0x00, 0x00, 0x26, 0x00, 0x20, 0x01, 0x41, 0x01, 0x6a, 0x21, 0x01, 0x0c,
    0x00, 0x0b, 0x0b, 0x41, 0xe3, 0x00, 0x25, 0x00, 0xfb, 0x16, 0x00, 0xfb,
    0x02, 0x00, 0x00, 0x0b, 0x0c, 0x00, 0x41, 0x00, 0xd0, 0x6e, 0x41, 0xe4,
    0x00, 0xfc, 0x11, 0x00, 0x0b};

TEST(GCConcurrencyTest, DroppedStructsStayBounded) {
  // Test a guest that stores one million structs through a table of 100
  // entries. After a cycle, less than 1000 structs stay, and none after the
  // table is cleared.
  static constexpr uint64_t kStructBytes = 64;
  forEachEngine([](Engine E) {
    GuestRunner R(E);
    ASSERT_NE(R.instantiate(ChurnWasm), nullptr);
    auto &C = getProcessController();
    ASSERT_TRUE(C.collect());
    const uint64_t Start = C.getAllocator().getLiveBytes();
    EXPECT_EQ(R.call("churn", {UINT32_C(1000000)}), 999999U);
    ASSERT_TRUE(C.collect());
    EXPECT_LT(C.getAllocator().getLiveBytes(), Start + 1000 * kStructBytes);
    ASSERT_TRUE(R.invoke("clear"));
    ASSERT_TRUE(C.collect());
    EXPECT_EQ(C.getAllocator().getLiveBytes(), Start);
  });
}

// (module
//   (func (export "sum") (param $n i32) (result i32)
//     (local $i i32) (local $s i32)
//     (block $done
//       (loop $l
//         (br_if $done (i32.ge_u (local.get $i) (local.get $n)))
//         (local.set $s (i32.add (local.get $s)
//           (i32.xor (local.get $i) (i32.shl (local.get $i) (i32.const 3)))))
//         (local.set $i (i32.add (local.get $i) (i32.const 1)))
//         (br $l)))
//     (local.get $s)))
const std::array<Byte, 74> NumericWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01,
    0x60, 0x01, 0x7f, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x07, 0x07,
    0x01, 0x03, 0x73, 0x75, 0x6d, 0x00, 0x00, 0x0a, 0x2b, 0x01, 0x29,
    0x01, 0x02, 0x7f, 0x02, 0x40, 0x03, 0x40, 0x20, 0x01, 0x20, 0x00,
    0x4f, 0x0d, 0x01, 0x20, 0x02, 0x20, 0x01, 0x20, 0x01, 0x41, 0x03,
    0x74, 0x73, 0x6a, 0x21, 0x02, 0x20, 0x01, 0x41, 0x01, 0x6a, 0x21,
    0x01, 0x0c, 0x00, 0x0b, 0x0b, 0x20, 0x02, 0x0b};

TEST(GCConcurrencyTest, NumericLoopDuringCollections) {
  // Test a long numeric loop while another thread runs a cycle every 10
  // milliseconds. The loop gives the right sum, and each cycle ends.
  forEachEngine([](Engine E) {
    GuestRunner R(E);
    ASSERT_NE(R.instantiate(NumericWasm), nullptr);
    const uint32_t N =
        E == Engine::Interpreter ? UINT32_C(500000) : UINT32_C(60000000);
    uint32_t Sum = 0;
    for (uint32_t I = 0; I < N; ++I) {
      Sum += I ^ (I << 3);
    }
    uint32_t Cycles;
    {
      const CycleLoop Loop(std::chrono::milliseconds(10));
      EXPECT_EQ(R.call("sum", {N}), Sum);
      Cycles = Loop.getCycles();
    }
    EXPECT_GT(Cycles, 0U);
  });
}

TEST(GCConcurrencyTest, GuardedReaderRacesGrow) {
  // Test a reader in a NativeScope that reads each entry under the entry lock
  // while another thread grows the table. The reader sees each entry of each
  // size, and never a freed buffer. It yields without the lock, because the
  // lock of Windows is not fair and else the grow waits very long.
  auto &C = getProcessController();
  TableInstance Tab(AST::TableType(TypeCode::AnyRef, 1, 10000));
  const auto Fill = RefVariant::makeI31(5);
  std::atomic<bool> Done{false};
  std::thread Reader([&] {
    std::vector<ValVariant> Stack;
    const auto Reg = C.registerStack(Stack);
    const GC::NativeScope Native(C);
    uint64_t Size = 1;
    while (!Done.load()) {
      std::this_thread::yield();
      const auto Guard = Tab.readLock();
      const uint64_t Now = Guard.getRefs().size();
      EXPECT_GE(Now, Size);
      Size = Now;
      EXPECT_TRUE(Guard.load(0).isNull());
      for (uint64_t I = 1; I < Now; ++I) {
        ASSERT_TRUE(Guard.load(I).isSameRef(Fill));
      }
    }
  });
  ThreadGuard ReaderGuard(Reader, &Done);
  {
    std::vector<ValVariant> Stack;
    const auto Reg = C.registerStack(Stack);
    for (uint64_t I = 1; I < 3000; ++I) {
      const auto Old = Tab.growTable(1, Fill);
      ASSERT_TRUE(Old);
      EXPECT_EQ(*Old, I);
    }
  }
  ReaderGuard.finish();
  EXPECT_EQ(Tab.getSize(), 3000U);
}

// (module
//   (type $S (struct (field i32)))
//   (table $t 4 10000 anyref)
//   (elem $e anyref
//     (item (struct.new $S (i32.const 1)))
//     (item (struct.new $S (i32.const 2)))
//     (item (struct.new $S (i32.const 3)))
//     (item (struct.new $S (i32.const 4))))
//   (func (export "init") (result i32)
//     (table.init $t $e (i32.const 0) (i32.const 0) (i32.const 4))
//     (i32.add
//       (i32.add
//         (struct.get $S 0 (ref.cast (ref $S) (table.get $t (i32.const 0))))
//         (struct.get $S 0 (ref.cast (ref $S) (table.get $t (i32.const 1)))))
//       (i32.add
//         (struct.get $S 0 (ref.cast (ref $S) (table.get $t (i32.const 2))))
//         (struct.get $S 0 (ref.cast (ref $S) (table.get $t (i32.const 3)))))))
//   (func (export "drop") (elem.drop $e))
//   (func (export "grow") (result i32)
//     (table.grow $t (ref.null any) (i32.const 1))))
const std::array<Byte, 169> TableInitWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0c, 0x03, 0x5f,
    0x01, 0x7f, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x60, 0x00, 0x00, 0x03, 0x04,
    0x03, 0x01, 0x02, 0x01, 0x04, 0x06, 0x01, 0x6e, 0x01, 0x04, 0x90, 0x4e,
    0x07, 0x16, 0x03, 0x04, 0x69, 0x6e, 0x69, 0x74, 0x00, 0x00, 0x04, 0x64,
    0x72, 0x6f, 0x70, 0x00, 0x01, 0x04, 0x67, 0x72, 0x6f, 0x77, 0x00, 0x02,
    0x09, 0x1c, 0x01, 0x05, 0x6e, 0x04, 0x41, 0x01, 0xfb, 0x00, 0x00, 0x0b,
    0x41, 0x02, 0xfb, 0x00, 0x00, 0x0b, 0x41, 0x03, 0xfb, 0x00, 0x00, 0x0b,
    0x41, 0x04, 0xfb, 0x00, 0x00, 0x0b, 0x0a, 0x4d, 0x03, 0x3b, 0x00, 0x41,
    0x00, 0x41, 0x00, 0x41, 0x04, 0xfc, 0x0c, 0x00, 0x00, 0x41, 0x00, 0x25,
    0x00, 0xfb, 0x16, 0x00, 0xfb, 0x02, 0x00, 0x00, 0x41, 0x01, 0x25, 0x00,
    0xfb, 0x16, 0x00, 0xfb, 0x02, 0x00, 0x00, 0x6a, 0x41, 0x02, 0x25, 0x00,
    0xfb, 0x16, 0x00, 0xfb, 0x02, 0x00, 0x00, 0x41, 0x03, 0x25, 0x00, 0xfb,
    0x16, 0x00, 0xfb, 0x02, 0x00, 0x00, 0x6a, 0x6a, 0x0b, 0x05, 0x00, 0xfc,
    0x0d, 0x00, 0x0b, 0x09, 0x00, 0xd0, 0x6e, 0x41, 0x01, 0xfc, 0x0f, 0x00,
    0x0b};

TEST(GCConcurrencyTest, TableInitRacesDropAndGrow) {
  // Test table.init of a segment of structs on one thread, while a second
  // thread grows the table and a third drops the segment. Nothing deadlocks,
  // and each table.init copies the whole segment or traps. Best-effort race.
  const QuietLog Quiet;
  forEachEngine([](Engine E) {
    for (int Round = 0; Round < 10; ++Round) {
      GuestRunner R(E);
      ASSERT_NE(R.instantiate(TableInitWasm), nullptr);
      std::atomic<uint32_t> Copies{0};
      std::atomic<bool> Stop{false};
      std::thread Init([&] {
        while (!Stop.load()) {
          const auto Res = R.invoke("init");
          if (!Res) {
            EXPECT_EQ(Res.error(), ErrCode::Value::TableOutOfBounds);
            return;
          }
          EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 10U);
          Copies.fetch_add(1);
        }
      });
      const ThreadGuard InitGuard(Init, &Stop);
      std::thread Grow([&] {
        for (uint32_t I = 0; I < 50; ++I) {
          EXPECT_EQ(R.call("grow"), 4U + I);
        }
      });
      const ThreadGuard GrowGuard(Grow);
      waitFor([&] { return Copies.load() > 0; });
      ASSERT_TRUE(R.invoke("drop"));
      Init.join();
      Grow.join();
      EXPECT_TRUE(getProcessController().collect());
    }
  });
}

// (module
//   (type $S (struct (field i32)))
//   (global $g (export "g") (mut anyref) (ref.null any))
//   (table $t (export "t") 1 anyref)
//   (func (export "make") (param i32) (result anyref)
//     (struct.new $S (local.get 0)))
//   (func (export "read") (param anyref) (result i32)
//     (struct.get $S 0 (ref.cast (ref $S) (local.get 0))))
//   (func (export "store") (param i32)
//     (global.set $g (struct.new $S (local.get 0)))
//     (table.set $t (i32.const 0) (struct.new $S (local.get 0))))
//   (func (export "get") (result i32)
//     (struct.get $S 0 (ref.cast (ref $S) (global.get $g)))))
const std::array<Byte, 147> KeepWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x17, 0x05, 0x5f,
    0x01, 0x7f, 0x00, 0x60, 0x01, 0x7f, 0x01, 0x6e, 0x60, 0x01, 0x6e, 0x01,
    0x7f, 0x60, 0x01, 0x7f, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x03, 0x05, 0x04,
    0x01, 0x02, 0x03, 0x04, 0x04, 0x04, 0x01, 0x6e, 0x00, 0x01, 0x06, 0x06,
    0x01, 0x6e, 0x01, 0xd0, 0x6e, 0x0b, 0x07, 0x25, 0x06, 0x01, 0x67, 0x03,
    0x00, 0x01, 0x74, 0x01, 0x00, 0x04, 0x6d, 0x61, 0x6b, 0x65, 0x00, 0x00,
    0x04, 0x72, 0x65, 0x61, 0x64, 0x00, 0x01, 0x05, 0x73, 0x74, 0x6f, 0x72,
    0x65, 0x00, 0x02, 0x03, 0x67, 0x65, 0x74, 0x00, 0x03, 0x0a, 0x34, 0x04,
    0x07, 0x00, 0x20, 0x00, 0xfb, 0x00, 0x00, 0x0b, 0x0b, 0x00, 0x20, 0x00,
    0xfb, 0x16, 0x00, 0xfb, 0x02, 0x00, 0x00, 0x0b, 0x12, 0x00, 0x20, 0x00,
    0xfb, 0x00, 0x00, 0x24, 0x00, 0x41, 0x00, 0x20, 0x00, 0xfb, 0x00, 0x00,
    0x26, 0x00, 0x0b, 0x0b, 0x00, 0x23, 0x00, 0xfb, 0x16, 0x00, 0xfb, 0x02,
    0x00, 0x00, 0x0b};

TEST(GCConcurrencyTest, RootedGettersDuringCycles) {
  // Test the rooted getters of a global and a table in a loop while another
  // thread allocates and runs cycles. Each getter gives the stored struct.
  // ThreadSanitizer reports no race. Best-effort race.
  GuestRunner R(Engine::Interpreter);
  auto *Inst = R.instantiate(KeepWasm);
  ASSERT_NE(Inst, nullptr);
  ASSERT_TRUE(R.invoke("store", {UINT32_C(9)}));
  const auto *Glob = Inst->findGlobalExports("g");
  const auto *Tab = Inst->findTableExports("t");
  ASSERT_NE(Glob, nullptr);
  ASSERT_NE(Tab, nullptr);
  auto &Ex = R.getExecutor();
  std::atomic<bool> Done{false};
  std::thread Churn([&] {
    GuestRunner Other(Engine::Interpreter);
    ASSERT_NE(Other.instantiate(ChurnWasm), nullptr);
    while (!Done.load()) {
      EXPECT_EQ(Other.call("churn", {UINT32_C(1000)}), 999U);
      EXPECT_TRUE(getProcessController().collect());
    }
  });
  const ThreadGuard Guard(Churn, &Done);
  for (uint32_t I = 0; I < 2000; ++I) {
    const auto Val = Ex.getValueRetained(*Glob);
    ASSERT_TRUE(Val);
    const auto Ref = Ex.getRefRetained(*Tab, 0);
    ASSERT_TRUE(Ref);
    const auto Read = R.invoke("read", {*Val}, {kAnyRef});
    ASSERT_TRUE(Read);
    EXPECT_EQ((*Read)[0].first.get<uint32_t>(), 9U);
    EXPECT_TRUE(Ex.releaseRef(Val->get<RefVariant>()));
    EXPECT_TRUE(Ex.releaseRef(*Ref));
  }
}

// (module
//   (type $S (struct (field i32)))
//   (import "keep" "g" (global $g (mut anyref)))
//   (table $t 1 anyref)
//   (func $start
//     (table.set $t (i32.const 0) (struct.new $S (i32.const 1)))
//     (global.set $g (struct.new $S (i32.const 2))))
//   (start $start))
const std::array<Byte, 66> CopierWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02,
    0x5f, 0x01, 0x7f, 0x00, 0x60, 0x00, 0x00, 0x02, 0x0b, 0x01, 0x04,
    0x6b, 0x65, 0x65, 0x70, 0x01, 0x67, 0x03, 0x6e, 0x01, 0x03, 0x02,
    0x01, 0x01, 0x04, 0x04, 0x01, 0x6e, 0x00, 0x01, 0x08, 0x01, 0x00,
    0x0a, 0x14, 0x01, 0x12, 0x00, 0x41, 0x00, 0x41, 0x01, 0xfb, 0x00,
    0x00, 0x26, 0x00, 0x41, 0x02, 0xfb, 0x00, 0x00, 0x24, 0x00, 0x0b};

// (module
//   (type $s (struct (field i8) (field (mut (ref null $s))) (field i16)
//     (field (mut (ref null $s)))))
//   (global $g (mut (ref null $s)) (ref.null $s))
//   (func (export "run") (param $n i32) (result i32) (local $i i32)
//     (local $bad i32)
//     (global.set $g (struct.new $s
//       (i32.const 0) (ref.null $s) (i32.const 0) (ref.null $s)))
//     (loop $l
//       (struct.set $s 1 (global.get $g) (struct.new $s
//         (local.get $i) (ref.null $s) (local.get $i) (ref.null $s)))
//       (struct.set $s 3 (global.get $g) (struct.new $s
//         (i32.add (local.get $i) (i32.const 1))
//         (struct.get $s 1 (global.get $g))
//         (i32.add (local.get $i) (i32.const 1)) (ref.null $s)))
//       (local.set $bad (i32.or (i32.or (i32.or (local.get $bad)
//         (i32.and (i32.const 255) (i32.xor (local.get $i)
//           (struct.get_u $s 0 (struct.get $s 1 (global.get $g))))))
//         (i32.and (i32.const 65535) (i32.xor
//           (i32.add (local.get $i) (i32.const 1))
//           (struct.get_u $s 2 (struct.get $s 3 (global.get $g))))))
//         (i32.and (i32.const 65535) (i32.xor (local.get $i)
//           (struct.get_u $s 2
//             (struct.get $s 1 (struct.get $s 3 (global.get $g))))))))
//       (br_if $l (i32.lt_u
//         (local.tee $i (i32.add (local.get $i) (i32.const 1)))
//         (local.get $n))))
//     (local.get $bad)))
const std::array<Byte, 201> MixedWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x12, 0x02, 0x5f,
    0x04, 0x78, 0x00, 0x63, 0x00, 0x01, 0x77, 0x00, 0x63, 0x00, 0x01, 0x60,
    0x01, 0x7f, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x01, 0x06, 0x07, 0x01, 0x63,
    0x00, 0x01, 0xd0, 0x00, 0x0b, 0x07, 0x07, 0x01, 0x03, 0x72, 0x75, 0x6e,
    0x00, 0x00, 0x0a, 0x94, 0x01, 0x01, 0x91, 0x01, 0x01, 0x02, 0x7f, 0x41,
    0x00, 0xd0, 0x00, 0x41, 0x00, 0xd0, 0x00, 0xfb, 0x00, 0x00, 0x24, 0x00,
    0x03, 0x40, 0x23, 0x00, 0x20, 0x01, 0xd0, 0x00, 0x20, 0x01, 0xd0, 0x00,
    0xfb, 0x00, 0x00, 0xfb, 0x05, 0x00, 0x01, 0x23, 0x00, 0x20, 0x01, 0x41,
    0x01, 0x6a, 0x23, 0x00, 0xfb, 0x02, 0x00, 0x01, 0x20, 0x01, 0x41, 0x01,
    0x6a, 0xd0, 0x00, 0xfb, 0x00, 0x00, 0xfb, 0x05, 0x00, 0x03, 0x20, 0x02,
    0x23, 0x00, 0xfb, 0x02, 0x00, 0x01, 0xfb, 0x04, 0x00, 0x00, 0x20, 0x01,
    0x73, 0x41, 0xff, 0x01, 0x71, 0x72, 0x23, 0x00, 0xfb, 0x02, 0x00, 0x03,
    0xfb, 0x04, 0x00, 0x02, 0x20, 0x01, 0x41, 0x01, 0x6a, 0x73, 0x41, 0xff,
    0xff, 0x03, 0x71, 0x72, 0x23, 0x00, 0xfb, 0x02, 0x00, 0x03, 0xfb, 0x02,
    0x00, 0x01, 0xfb, 0x04, 0x00, 0x02, 0x20, 0x01, 0x73, 0x41, 0xff, 0xff,
    0x03, 0x71, 0x72, 0x21, 0x02, 0x20, 0x01, 0x41, 0x01, 0x6a, 0x22, 0x01,
    0x20, 0x00, 0x49, 0x0d, 0x00, 0x0b, 0x20, 0x02, 0x0b};

TEST(GCConcurrencyTest, MixedFieldsDuringCycles) {
  // Test a struct with an `i8`, a reference, an `i16`, and a reference while
  // another thread runs cycles. A loop stores new nodes in both references, and
  // each read gives the last stored node with its value. Best-effort race.
  forEachEngine([](Engine E) {
    GuestRunner R(E);
    ASSERT_NE(R.instantiate(MixedWasm), nullptr);
    uint32_t Cycles = 0;
    {
      const CycleLoop Loop;
      waitFor([&Loop] { return Loop.getCycles() > 0; });
      EXPECT_EQ(R.call("run", {UINT32_C(200000)}), 0U);
      Cycles = Loop.getCycles();
    }
    EXPECT_GT(Cycles, 1U);
  });
}

TEST(GCConcurrencyTest, PlainDeletesDuringCycles) {
  // Test cycles without a break while a loop makes and deletes modules. The
  // table of each holds a struct, and its start function copies another
  // struct into a global of a module that stays. The last copied struct stays
  // valid, and a store in the global frees it. Best-effort race.
  forEachEngine([](Engine E) {
    GuestRunner R(E);
    const auto *Keep = R.instantiate(KeepWasm, "keep");
    ASSERT_NE(Keep, nullptr);
    {
      const CycleLoop Loop;
      for (int I = 0; I < 50; ++I) {
        const auto *Copier = R.instantiate(CopierWasm);
        ASSERT_NE(Copier, nullptr);
        R.drop(Copier);
      }
    }
    EXPECT_EQ(R.invoke(*Keep, "get")->at(0).first.get<uint32_t>(), 2U);
    const uint64_t Word =
        Keep->findGlobalExports("g")->getValue().get<RefVariant>().getOffset();
    EXPECT_TRUE(getProcessController().collect());
    EXPECT_TRUE(isLiveInProcess(Word));
    ASSERT_TRUE(R.invoke(*Keep, "store", {UINT32_C(5)}));
    EXPECT_TRUE(getProcessController().collect());
    EXPECT_FALSE(isLiveInProcess(Word));
  });
}

TEST(GCConcurrencyTest, QueuedArgumentSurvives) {
  // Test a struct whose only root is the argument of an async call, while a
  // cycle runs at the launch. The worker reads the struct. A worker drops the
  // roots of its arguments after the handle is ready, so the structs are freed
  // after the end of the workers. Best-effort race: the worker can start before
  // the cycle.
  forEachEngine([](Engine E) {
    auto &C = getProcessController();
    GuestRunner R(E);
    auto *Inst = R.instantiate(KeepWasm);
    ASSERT_NE(Inst, nullptr);
    auto &Ex = R.getExecutor();
    EXPECT_TRUE(C.collect());
    const uint64_t Start = C.getAllocator().getLiveBytes();
    for (int I = 0; I < 20; ++I) {
      const auto Made = R.invoke("make", {UINT32_C(31)});
      ASSERT_TRUE(Made);
      const auto Ref = (*Made)[0].first.get<RefVariant>();
      auto Handle = Ex.asyncInvoke(Inst->findFuncExports("read"),
                                   std::vector<ValVariant>{Ref},
                                   std::vector<ValType>{kAnyRef});
      EXPECT_TRUE(Ex.releaseRef(Ref));
      EXPECT_TRUE(C.collect());
      const auto Res = Handle.get();
      ASSERT_TRUE(Res);
      EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 31U);
    }
    Ex.getProducer().beginTeardown();
    EXPECT_TRUE(C.collect());
    EXPECT_EQ(C.getAllocator().getLiveBytes(), Start);
  });
}

TEST(GCConcurrencyTest, AsyncGetDuringHandshake) {
  // Test a registered thread that waits for an async call while the worker and
  // another thread take part in cycles. Each cycle ends, and the wait returns.
  forEachEngine([](Engine E) {
    GuestRunner R(E);
    auto *Inst = R.instantiate(ChurnWasm);
    ASSERT_NE(Inst, nullptr);
    auto &C = getProcessController();
    const CycleLoop Loop;
    std::vector<ValVariant> Stack;
    const auto Reg = C.registerStack(Stack);
    for (int I = 0; I < 5; ++I) {
      auto Handle = R.getExecutor().asyncInvoke(
          Inst->findFuncExports("churn"),
          std::vector<ValVariant>{UINT32_C(2000)},
          std::vector<ValType>{ValType(TypeCode::I32)});
      const auto Res = Handle.get();
      ASSERT_TRUE(Res);
      EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 1999U);
    }
  });
}

TEST(GCConcurrencyTest, AllocationsRunAutoCycles) {
  // Test guest allocations in each engine, with no other cycle in the process.
  // After the interval of the automatic cycles, an allocation runs a cycle,
  // which frees a struct that nothing reaches.
  // (module
  //   (type $Node (struct (field (mut i32)) (field (mut anyref))))
  //   (func (export "churn") (param $n i32) (result i32)
  //     (local $i i32)
  //     (block $done
  //       (loop $next
  //         (br_if $done (i32.ge_u (local.get $i) (local.get $n)))
  //         (drop (struct.new $Node (local.get $i) (ref.null any)))
  //         (local.set $i (i32.add (local.get $i) (i32.const 1)))
  //         (br $next)))
  //     (local.get $i)))
  const std::array<Byte, 77> AllocWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0c, 0x02,
      0x5f, 0x02, 0x7f, 0x01, 0x6e, 0x01, 0x60, 0x01, 0x7f, 0x01, 0x7f,
      0x03, 0x02, 0x01, 0x01, 0x07, 0x09, 0x01, 0x05, 0x63, 0x68, 0x75,
      0x72, 0x6e, 0x00, 0x00, 0x0a, 0x26, 0x01, 0x24, 0x01, 0x01, 0x7f,
      0x02, 0x40, 0x03, 0x40, 0x20, 0x01, 0x20, 0x00, 0x4f, 0x0d, 0x01,
      0x20, 0x01, 0xd0, 0x6e, 0xfb, 0x00, 0x00, 0x1a, 0x20, 0x01, 0x41,
      0x01, 0x6a, 0x21, 0x01, 0x0c, 0x00, 0x0b, 0x0b, 0x20, 0x01, 0x0b};
  forEachEngine([&](Engine E) {
    GuestRunner R(E);
    ASSERT_NE(R.instantiate(AllocWasm), nullptr);
    const auto Lost = newProcessNode(12345);
    ASSERT_FALSE(Lost.isNull());
    const auto IsGone = [&] {
      return !isLiveInProcess(Lost.getOffset()) ||
             getProcessValue(Lost) != 12345U;
    };
    const auto Deadline =
        std::chrono::steady_clock::now() + GC::Controller::AutoGCInterval * 10;
    while (!IsGone() && std::chrono::steady_clock::now() < Deadline) {
      EXPECT_EQ(R.call("churn", {ValVariant(1000U)}), 1000U);
    }
    EXPECT_TRUE(IsGone());
  });
}

TEST(GCConcurrencyTest, ValueStackGrowsDuringCycles) {
  // Test a thread that pushes past the reserved room of its value stack, with a
  // poll after every fourth push, while another thread runs cycles. A struct at
  // the bottom of the stack survives, and a cycle after the stack ends frees
  // it. ThreadSanitizer reports no race. Best-effort race.
  auto &C = getProcessController();
  for (int Run = 0; Run < 2; ++Run) {
    const auto Kept = newProcessNode(77);
    ASSERT_FALSE(Kept.isNull());
    std::atomic<bool> Pushed{false}, Done{false};
    std::thread Pusher([&] {
      Runtime::StackManager StackMgr(C, nullptr);
      StackMgr.push(Kept);
      Pushed.store(true);
      for (uint32_t I = 0; I < 3000U; ++I) {
        StackMgr.push(I);
        if (I % 4 == 0) {
          StackMgr.pollSafepoint();
        }
      }
      EXPECT_TRUE(isLiveInProcess(Kept.getOffset()));
      EXPECT_EQ(getProcessValue(Kept), 77U);
      Done.store(true);
    });
    while (!Pushed.load()) {
      std::this_thread::yield();
    }
    while (!Done.load()) {
      EXPECT_TRUE(C.collect());
    }
    Pusher.join();
    EXPECT_TRUE(C.collect());
    EXPECT_TRUE(C.collect());
    EXPECT_FALSE(isLiveInProcess(Kept.getOffset()) &&
                 getProcessValue(Kept) == 77U);
  }
}

} // namespace
