// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/executor/segmenthelpers.h - Segment tests -----------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the tests of the element and data segments that run in
/// the interpreter and in compiled code.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/spdlog.h"
#include "executor/executor.h"
#include "gc/controller.h"
#include "runtime/refheap.h"
#include "runtime/storemgr.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

namespace WasmEdge {
namespace SegmentTest {

/// Each function with two parameters reads a segment from the offset of the
/// first one with the length of the second one, and returns the sum of what it
/// copied. The whole segment gives 10.
// (module
//   (type $a (array (mut anyref)))
//   (type $b (array (mut i8)))
//   (type $r (func (param i32 i32) (result i32)))
//   (type $v (func))
//   (table $t 8 anyref)
//   (memory 1)
//   (elem $e anyref
//     (ref.i31 (i32.const 1)) (ref.i31 (i32.const 2))
//     (ref.i31 (i32.const 3)) (ref.i31 (i32.const 4)))
//   (data $d "\01\02\03\04")
//   (func $refs (param $a (ref $a)) (result i32)
//     (local $i i32) (local $sum i32)
//     (block $done
//       (loop $next
//         (br_if $done
//           (i32.eq (local.get $i) (array.len (local.get $a))))
//         (local.set $sum
//           (i32.add (local.get $sum)
//             (i31.get_u (ref.cast i31ref
//               (array.get $a (local.get $a) (local.get $i))))))
//         (local.set $i (i32.add (local.get $i) (i32.const 1)))
//         (br $next)))
//     (local.get $sum))
//   (func $bytes (param $b (ref $b)) (result i32)
//     (local $i i32) (local $sum i32)
//     (block $done
//       (loop $next
//         (br_if $done
//           (i32.eq (local.get $i) (array.len (local.get $b))))
//         (local.set $sum
//           (i32.add (local.get $sum)
//             (array.get_u $b (local.get $b) (local.get $i))))
//         (local.set $i (i32.add (local.get $i) (i32.const 1)))
//         (br $next)))
//     (local.get $sum))
//   (func (export "array.new_elem") (type $r)
//     (call $refs (array.new_elem $a $e (local.get 0) (local.get 1))))
//   (func (export "array.init_elem") (type $r)
//     (local $a (ref $a))
//     (local.set $a
//       (array.new $a (ref.i31 (i32.const 0)) (i32.const 8)))
//     (array.init_elem $a $e
//       (local.get $a) (i32.const 0) (local.get 0) (local.get 1))
//     (call $refs (local.get $a)))
//   (func (export "table.init") (type $r)
//     (local $a (ref $a))
//     (table.fill $t (i32.const 0) (ref.i31 (i32.const 0)) (i32.const 8))
//     (table.init $t $e (i32.const 0) (local.get 0) (local.get 1))
//     (call $refs
//       (array.new_fixed $a 4
//         (table.get $t (i32.const 0)) (table.get $t (i32.const 1))
//         (table.get $t (i32.const 2)) (table.get $t (i32.const 3)))))
//   (func (export "elem.drop") (type $v) (elem.drop $e))
//   (func (export "array.new_data") (type $r)
//     (call $bytes (array.new_data $b $d (local.get 0) (local.get 1))))
//   (func (export "array.init_data") (type $r)
//     (local $b (ref $b))
//     (local.set $b (array.new_default $b (i32.const 8)))
//     (array.init_data $b $d
//       (local.get $b) (i32.const 0) (local.get 0) (local.get 1))
//     (call $bytes (local.get $b)))
//   (func (export "memory.init") (type $r)
//     (i32.store (i32.const 0) (i32.const 0))
//     (memory.init $d (i32.const 0) (local.get 0) (local.get 1))
//     (i32.rem_u (i32.load (i32.const 0)) (i32.const 255)))
//   (func (export "data.drop") (type $v) (data.drop $d)))
inline const std::array<WasmEdge::Byte, 497> kWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x1c, 0x06, 0x5e,
    0x6e, 0x01, 0x5e, 0x78, 0x01, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x60,
    0x00, 0x00, 0x60, 0x01, 0x64, 0x00, 0x01, 0x7f, 0x60, 0x01, 0x64, 0x01,
    0x01, 0x7f, 0x03, 0x0b, 0x0a, 0x04, 0x05, 0x02, 0x02, 0x02, 0x03, 0x02,
    0x02, 0x02, 0x03, 0x04, 0x04, 0x01, 0x6e, 0x00, 0x08, 0x05, 0x03, 0x01,
    0x00, 0x01, 0x07, 0x7a, 0x08, 0x0e, 0x61, 0x72, 0x72, 0x61, 0x79, 0x2e,
    0x6e, 0x65, 0x77, 0x5f, 0x65, 0x6c, 0x65, 0x6d, 0x00, 0x02, 0x0f, 0x61,
    0x72, 0x72, 0x61, 0x79, 0x2e, 0x69, 0x6e, 0x69, 0x74, 0x5f, 0x65, 0x6c,
    0x65, 0x6d, 0x00, 0x03, 0x0a, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x2e, 0x69,
    0x6e, 0x69, 0x74, 0x00, 0x04, 0x09, 0x65, 0x6c, 0x65, 0x6d, 0x2e, 0x64,
    0x72, 0x6f, 0x70, 0x00, 0x05, 0x0e, 0x61, 0x72, 0x72, 0x61, 0x79, 0x2e,
    0x6e, 0x65, 0x77, 0x5f, 0x64, 0x61, 0x74, 0x61, 0x00, 0x06, 0x0f, 0x61,
    0x72, 0x72, 0x61, 0x79, 0x2e, 0x69, 0x6e, 0x69, 0x74, 0x5f, 0x64, 0x61,
    0x74, 0x61, 0x00, 0x07, 0x0b, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x2e,
    0x69, 0x6e, 0x69, 0x74, 0x00, 0x08, 0x09, 0x64, 0x61, 0x74, 0x61, 0x2e,
    0x64, 0x72, 0x6f, 0x70, 0x00, 0x09, 0x09, 0x18, 0x01, 0x05, 0x6e, 0x04,
    0x41, 0x01, 0xfb, 0x1c, 0x0b, 0x41, 0x02, 0xfb, 0x1c, 0x0b, 0x41, 0x03,
    0xfb, 0x1c, 0x0b, 0x41, 0x04, 0xfb, 0x1c, 0x0b, 0x0c, 0x01, 0x01, 0x0a,
    0x8e, 0x02, 0x0a, 0x2f, 0x01, 0x02, 0x7f, 0x02, 0x40, 0x03, 0x40, 0x20,
    0x01, 0x20, 0x00, 0xfb, 0x0f, 0x46, 0x0d, 0x01, 0x20, 0x02, 0x20, 0x00,
    0x20, 0x01, 0xfb, 0x0b, 0x00, 0xfb, 0x17, 0x6c, 0xfb, 0x1e, 0x6a, 0x21,
    0x02, 0x20, 0x01, 0x41, 0x01, 0x6a, 0x21, 0x01, 0x0c, 0x00, 0x0b, 0x0b,
    0x20, 0x02, 0x0b, 0x2a, 0x01, 0x02, 0x7f, 0x02, 0x40, 0x03, 0x40, 0x20,
    0x01, 0x20, 0x00, 0xfb, 0x0f, 0x46, 0x0d, 0x01, 0x20, 0x02, 0x20, 0x00,
    0x20, 0x01, 0xfb, 0x0d, 0x01, 0x6a, 0x21, 0x02, 0x20, 0x01, 0x41, 0x01,
    0x6a, 0x21, 0x01, 0x0c, 0x00, 0x0b, 0x0b, 0x20, 0x02, 0x0b, 0x0c, 0x00,
    0x20, 0x00, 0x20, 0x01, 0xfb, 0x0a, 0x00, 0x00, 0x10, 0x00, 0x0b, 0x20,
    0x01, 0x01, 0x64, 0x00, 0x41, 0x00, 0xfb, 0x1c, 0x41, 0x08, 0xfb, 0x06,
    0x00, 0x21, 0x02, 0x20, 0x02, 0x41, 0x00, 0x20, 0x00, 0x20, 0x01, 0xfb,
    0x13, 0x00, 0x00, 0x20, 0x02, 0x10, 0x00, 0x0b, 0x30, 0x01, 0x01, 0x64,
    0x00, 0x41, 0x00, 0x41, 0x00, 0xfb, 0x1c, 0x41, 0x08, 0xfc, 0x11, 0x00,
    0x41, 0x00, 0x20, 0x00, 0x20, 0x01, 0xfc, 0x0c, 0x00, 0x00, 0x41, 0x00,
    0x25, 0x00, 0x41, 0x01, 0x25, 0x00, 0x41, 0x02, 0x25, 0x00, 0x41, 0x03,
    0x25, 0x00, 0xfb, 0x08, 0x00, 0x04, 0x10, 0x00, 0x0b, 0x05, 0x00, 0xfc,
    0x0d, 0x00, 0x0b, 0x0c, 0x00, 0x20, 0x00, 0x20, 0x01, 0xfb, 0x09, 0x01,
    0x00, 0x10, 0x01, 0x0b, 0x1c, 0x01, 0x01, 0x64, 0x01, 0x41, 0x08, 0xfb,
    0x07, 0x01, 0x21, 0x02, 0x20, 0x02, 0x41, 0x00, 0x20, 0x00, 0x20, 0x01,
    0xfb, 0x12, 0x01, 0x00, 0x20, 0x02, 0x10, 0x01, 0x0b, 0x1c, 0x00, 0x41,
    0x00, 0x41, 0x00, 0x36, 0x02, 0x00, 0x41, 0x00, 0x20, 0x00, 0x20, 0x01,
    0xfc, 0x08, 0x00, 0x00, 0x41, 0x00, 0x28, 0x02, 0x00, 0x41, 0xff, 0x01,
    0x70, 0x0b, 0x05, 0x00, 0xfc, 0x09, 0x00, 0x0b, 0x0b, 0x07, 0x01, 0x01,
    0x04, 0x01, 0x02, 0x03, 0x04};

/// An export of the module that reads a segment.
struct Reader {
  const char *Name;
  const char *Drop;
  /// Error of an access outside of the segment.
  ErrCode::Value Bounds;
};
inline constexpr std::array<Reader, 6> kReaders{{
    {"array.new_elem", "elem.drop", ErrCode::Value::TableOutOfBounds},
    {"array.new_data", "data.drop", ErrCode::Value::MemoryOutOfBounds},
    {"array.init_elem", "elem.drop", ErrCode::Value::TableOutOfBounds},
    {"table.init", "elem.drop", ErrCode::Value::TableOutOfBounds},
    {"array.init_data", "data.drop", ErrCode::Value::MemoryOutOfBounds},
    {"memory.init", "data.drop", ErrCode::Value::MemoryOutOfBounds},
}};
/// Number of the first readers, which allocate an array of the length that they
/// read.
inline constexpr size_t kNewReaders = 2;

/// An instance of the module.
class Instance {
public:
  explicit Instance(const AST::Module &Mod) {
    if (auto Res = Exec.instantiateModule(Store, Mod)) {
      Inst = std::move(*Res);
    }
    EXPECT_NE(Inst, nullptr);
  }
  Expect<uint32_t> read(const Reader &R, uint32_t Off, uint32_t Len) {
    const std::array<ValVariant, 2> Args{Off, Len};
    const std::array<ValType, 2> Types{TypeCode::I32, TypeCode::I32};
    EXPECTED_TRY(auto Res,
                 Exec.invoke(Inst->findFuncExports(R.Name), Args, Types));
    return Res[0].first.get<uint32_t>();
  }
  void drop(const char *Name) {
    EXPECT_TRUE(Exec.invoke(Inst->findFuncExports(Name), {}, {}));
  }

private:
  Executor::Executor Exec{Configure()};
  Runtime::StoreManager Store;
  std::unique_ptr<Runtime::Instance::ModuleInstance> Inst;
};

inline void expectValue(const Expect<uint32_t> &Res, uint32_t Sum) {
  ASSERT_TRUE(Res);
  EXPECT_EQ(*Res, Sum);
}
inline void expectError(const Expect<uint32_t> &Res, ErrCode::Value Code) {
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), Code);
}

/// No error is logged during the scope.
class QuietLog {
public:
  ~QuietLog() { spdlog::set_level(Level); }

private:
  const spdlog::level::level_enum Level = [] {
    const auto Old = spdlog::get_level();
    Log::setLogOff();
    return Old;
  }();
};

/// The allocator of the process has no room for an array during the scope. A
/// cycle frees the garbage first, so the cycles of a failed allocation free
/// nothing.
class FullHeap {
public:
  FullHeap() {
    EXPECT_TRUE(getAllocator().getController().collect());
    getAllocator().setHeapLimit(getAllocator().getLiveBytes());
  }
  ~FullHeap() { getAllocator().setHeapLimit(UINT64_MAX); }

  static GC::Allocator &getAllocator() {
    return Runtime::RefHeap::getGlobal()->getController()->getAllocator();
  }
};

/// Test the bounds of each access to a segment before and after its drop. A
/// dropped segment is empty, so only a zero length at offset 0 is in bounds.
inline void testDroppedSegmentZeroLength(const AST::Module &Mod) {
  Instance I(Mod);
  for (const auto &R : kReaders) {
    SCOPED_TRACE(R.Name);
    expectValue(I.read(R, 0, 4), 10);
    expectValue(I.read(R, 1, 2), 5);
    expectValue(I.read(R, 4, 0), 0);
    expectError(I.read(R, 5, 0), R.Bounds);
    expectError(I.read(R, 4, 1), R.Bounds);
    expectError(I.read(R, UINT32_MAX, 2), R.Bounds);
  }
  // The second drop does nothing.
  for (const char *Name : {"elem.drop", "data.drop", "elem.drop"}) {
    I.drop(Name);
  }
  for (const auto &R : kReaders) {
    SCOPED_TRACE(R.Name);
    expectValue(I.read(R, 0, 0), 0);
    expectError(I.read(R, 0, 1), R.Bounds);
    expectError(I.read(R, 1, 0), R.Bounds);
  }
}

/// Test that the check of the segment comes before the allocation of the array.
/// So a full heap gives the error of the segment, or else RefHeapFull.
inline void testSegmentTrapBeforeAllocation(const AST::Module &Mod) {
  Instance I(Mod);
  const FullHeap Full;
  for (size_t N = 0; N < kNewReaders; ++N) {
    const auto &R = kReaders[N];
    SCOPED_TRACE(R.Name);
    expectError(I.read(R, 0, 5), R.Bounds);
    expectError(I.read(R, 5, 0), R.Bounds);
    expectError(I.read(R, 0, 4), ErrCode::Value::RefHeapFull);
    I.drop(R.Drop);
    expectError(I.read(R, 0, 4), R.Bounds);
    expectError(I.read(R, 0, 0), ErrCode::Value::RefHeapFull);
  }
}

/// Test a thread per reader while another thread drops the segments. Each read
/// copies the whole segment or traps. Best-effort race.
inline void testSegmentReadersRaceDrop(const AST::Module &Mod) {
  const QuietLog Quiet;
  for (int Round = 0; Round < 20; ++Round) {
    Instance I(Mod);
    std::atomic<size_t> Started{0};
    std::vector<std::thread> Threads;
    for (const auto &R : kReaders) {
      Threads.emplace_back([&I, &R, &Started] {
        auto Res = I.read(R, 0, 4);
        ++Started;
        for (; Res; Res = I.read(R, 0, 4)) {
          EXPECT_EQ(*Res, 10U) << R.Name;
        }
        EXPECT_EQ(Res.error(), R.Bounds) << R.Name;
      });
    }
    while (Started.load() < kReaders.size()) {
      std::this_thread::yield();
    }
    I.drop("elem.drop");
    I.drop("data.drop");
    for (auto &T : Threads) {
      T.join();
    }
  }
}

/// Test a drop during the allocation of an array from the segment, with room in
/// the heap and without. Best-effort race.
///
///   1.  A read of the whole segment traps after the drop. A failed read keeps
///       no slot.
///   2.  A read of length zero does not see the drop.
///   3.  In a full heap, a read that passed the first check gives RefHeapFull.
inline void testSegmentDropDuringAllocation(const AST::Module &Mod) {
  const QuietLog Quiet;
  auto &Alloc = FullHeap::getAllocator();
  for (size_t N = 0; N < kNewReaders; ++N) {
    const auto &R = kReaders[N];
    SCOPED_TRACE(R.Name);
    const auto Race = [&](Instance &I, auto &&Whole, auto &&Empty) {
      std::atomic<size_t> Started{0};
      std::atomic<bool> Dropped{false};
      const auto Run = [&](auto &Read) {
        while (Read(true) && !Dropped.load()) {
          ++Started;
        }
        // The drop ended before this read.
        while (!Dropped.load()) {
          std::this_thread::yield();
        }
        Read(false);
      };
      std::thread First([&] { Run(Whole); });
      std::thread Second([&] { Run(Empty); });
      while (Started.load() < 4) {
        std::this_thread::yield();
      }
      I.drop(R.Drop);
      Dropped.store(true);
      First.join();
      Second.join();
    };
    for (int Round = 0; Round < 20; ++Round) {
      {
        Instance I(Mod);
        // A cycle during the round changes the count. The next one that the
        // timer starts is an interval away.
        ASSERT_TRUE(Alloc.getController().collect());
        const uint64_t Start = Alloc.getLiveBytes();
        expectValue(I.read(R, 0, 4), 10);
        const uint64_t WholeSize = Alloc.getLiveBytes() - Start;
        expectValue(I.read(R, 0, 0), 0);
        const uint64_t EmptySize = Alloc.getLiveBytes() - Start - WholeSize;
        uint64_t WholeCount = 1, EmptyCount = 1;
        Race(
            I,
            [&](bool MayPass) {
              const auto Res = I.read(R, 0, 4);
              if (Res) {
                EXPECT_TRUE(MayPass);
                EXPECT_EQ(*Res, 10U);
                ++WholeCount;
                return true;
              }
              EXPECT_EQ(Res.error(), R.Bounds);
              return false;
            },
            [&](bool) {
              expectValue(I.read(R, 0, 0), 0);
              ++EmptyCount;
              return true;
            });
        EXPECT_EQ(Alloc.getLiveBytes() - Start,
                  WholeCount * WholeSize + EmptyCount * EmptySize);
      }
      {
        Instance I(Mod);
        const FullHeap Full;
        Race(
            I,
            [&](bool MayPass) {
              const auto Res = I.read(R, 0, 4);
              EXPECT_FALSE(Res);
              if (!Res && Res.error() == ErrCode::Value::RefHeapFull) {
                EXPECT_TRUE(MayPass);
                return true;
              }
              expectError(Res, R.Bounds);
              return false;
            },
            [&](bool) {
              expectError(I.read(R, 0, 0), ErrCode::Value::RefHeapFull);
              return true;
            });
      }
    }
  }
}

} // namespace SegmentTest
} // namespace WasmEdge
