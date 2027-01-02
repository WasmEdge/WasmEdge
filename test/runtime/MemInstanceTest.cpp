// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/runtime/MemInstanceTest.cpp -------------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Tests for MemoryInstance: page limits and memory.copy overlap handling.
///
//===----------------------------------------------------------------------===//

#include "common/config.h"
#include "common/configure.h"
#include "common/defines.h"
#include "common/spdlog.h"
#include "common/types.h"
#include "runtime/instance/memory.h"
#include "system/allocator.h"
#include "vm/vm.h"

#if WASMEDGE_OS_LINUX && defined(HAVE_MMAP)
#include <sys/mman.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::literals;
using namespace WasmEdge;

TEST(MemInstanceTest, ShrinkAndRegrow) {
  // Test shrinking and growing a memory again.
  //
  //   1.  Through the allocator.
  //   2.  Through the memory instance.

  // Through the allocator.
  {
    constexpr uint64_t PageSize = Runtime::Instance::MemoryInstance::kPageSize;
    auto *Pointer = Allocator::allocate(3);
    ASSERT_NE(Pointer, nullptr);
    std::fill_n(Pointer, 3 * PageSize, 0xA5);
    auto *Smaller = Allocator::shrink(Pointer, 3, 1);
    ASSERT_NE(Smaller, nullptr);
    EXPECT_TRUE(std::all_of(Smaller, Smaller + PageSize,
                            [](Byte B) { return B == 0xA5; }));
    Pointer = Allocator::resize(Smaller, 1, 3);
    ASSERT_NE(Pointer, nullptr);
    EXPECT_TRUE(std::all_of(Pointer + PageSize, Pointer + 3 * PageSize,
                            [](Byte B) { return B == 0; }));
    Smaller = Allocator::shrink(Pointer, 3, 0);
    ASSERT_NE(Smaller, nullptr);
    Pointer = Allocator::resize(Smaller, 0, 1);
    ASSERT_NE(Pointer, nullptr);
    EXPECT_TRUE(std::all_of(Pointer, Pointer + PageSize,
                            [](Byte B) { return B == 0; }));
    Allocator::release(Pointer, 1);
  }

  // Through the memory instance.
  {
    Runtime::Instance::MemoryInstance Mem(AST::MemoryType(1, 3));
    const auto *SizePtr = Mem.getPageSizePtr();
    auto **DataPtr = &Mem.getDataPtr();
    ASSERT_TRUE(Mem.growPage(2));
    ASSERT_TRUE(Mem.fillBytes(0xA5, 0, Mem.getSize()));
    EXPECT_FALSE(Mem.shrinkPage(4));
    ASSERT_TRUE(Mem.shrinkPage(2));
    EXPECT_EQ(Mem.getPageSize(), 1U);
    EXPECT_EQ(*SizePtr, 1U);
    EXPECT_EQ(DataPtr, &Mem.getDataPtr());
    ASSERT_TRUE(Mem.growPage(2));
    const auto Bytes = Mem.getBytes(Mem.kPageSize, 2 * Mem.kPageSize);
    ASSERT_TRUE(Bytes);
    EXPECT_TRUE(std::all_of(Bytes->begin(), Bytes->end(),
                            [](Byte B) { return B == 0; }));
    ASSERT_TRUE(Mem.shrinkPage(3));
    EXPECT_EQ(*SizePtr, 0U);
    ASSERT_TRUE(Mem.growPage(1));
    EXPECT_EQ(*SizePtr, 1U);
  }
}

struct ChunkDeleter {
  uint64_t Size;
  void operator()(uint8_t *Pointer) const noexcept {
    Allocator::release_chunk(Pointer, Size);
  }
};
using ChunkPtr = std::unique_ptr<uint8_t, ChunkDeleter>;

ChunkPtr allocateFilledChunk(uint64_t Size, Byte Fill) {
  ChunkPtr Chunk(Allocator::allocate_chunk(Size), ChunkDeleter{Size});
  if (Chunk) {
    std::fill_n(Chunk.get(), Size, Fill);
  }
  return Chunk;
}

bool allBytesAre(const uint8_t *Pointer, uint64_t Size, Byte Value) {
  return std::all_of(Pointer, Pointer + Size,
                     [Value](Byte B) { return B == Value; });
}

#if WASMEDGE_OS_WINDOWS || (WASMEDGE_OS_LINUX && defined(HAVE_MMAP))
TEST(MemInstanceTest, ResetChunkZeroesPages) {
  constexpr uint64_t Size = 65536;
  auto Chunk = allocateFilledChunk(Size, 0xA5);
  ASSERT_TRUE(Chunk);
  ASSERT_EQ(Allocator::reset_chunk(Chunk.get(), Size),
            Allocator::ResetResult::Zeroed);
  EXPECT_TRUE(allBytesAre(Chunk.get(), Size, 0));
  std::fill_n(Chunk.get(), Size, 0x5A);
  EXPECT_TRUE(allBytesAre(Chunk.get(), Size, 0x5A));
}
#else
TEST(MemInstanceTest, ResetChunkKeepsPagesWithoutDiscard) {
  constexpr uint64_t Size = 65536;
  auto Chunk = allocateFilledChunk(Size, 0xA5);
  ASSERT_TRUE(Chunk);
  ASSERT_EQ(Allocator::reset_chunk(Chunk.get(), Size),
            Allocator::ResetResult::Unchanged);
  EXPECT_TRUE(allBytesAre(Chunk.get(), Size, 0xA5));
}
#endif

#if WASMEDGE_OS_LINUX && defined(HAVE_MMAP)
TEST(MemInstanceTest, ResetChunkKeepsLockedPages) {
  constexpr uint64_t Size = 65536;
  auto Chunk = allocateFilledChunk(Size, 0xA5);
  ASSERT_TRUE(Chunk);
  if (mlock(Chunk.get(), Size) != 0) {
    GTEST_SKIP() << "mlock failed";
  }
  ASSERT_EQ(Allocator::reset_chunk(Chunk.get(), Size),
            Allocator::ResetResult::Unchanged);
  EXPECT_TRUE(allBytesAre(Chunk.get(), Size, 0xA5));
  std::fill_n(Chunk.get(), Size, 0x5A);
  EXPECT_TRUE(allBytesAre(Chunk.get(), Size, 0x5A));
}
#endif

#if WASMEDGE_OS_WINDOWS ||                                                     \
    (defined(HAVE_MMAP) &&                                                     \
     (defined(__x86_64__) || defined(__aarch64__) ||                           \
      (defined(__riscv) && __riscv_xlen == 64) || defined(__s390x__)))
TEST(MemInstanceTest, ReservedRegion) {
  // Test growth beyond the reserved region.
  //
  //   1.  Through the allocator.
  //   2.  Through the memory instance.

  // Through the allocator.
  {
    constexpr uint64_t MaxPageCount =
        UINT64_C(0x200000000) / Runtime::Instance::MemoryInstance::kPageSize;
    EXPECT_EQ(Allocator::allocate(MaxPageCount + 1), nullptr);
    auto *Pointer = Allocator::allocate(1);
    ASSERT_NE(Pointer, nullptr);
    EXPECT_EQ(Allocator::resize(Pointer, 1, MaxPageCount + 1), nullptr);
    Allocator::release(Pointer, 1);
  }

  // Through the memory instance.
  {
    constexpr uint64_t MaxPageCount =
        UINT64_C(0x200000000) / Runtime::Instance::MemoryInstance::kPageSize;
    Runtime::Instance::MemoryInstance Mem(AST::MemoryType(AST::Limit(1, true)));
    EXPECT_FALSE(Mem.growPage(MaxPageCount));
    EXPECT_EQ(Mem.getPageSize(), 1U);
    ASSERT_TRUE(Mem.growPage(1));
    EXPECT_EQ(Mem.getPageSize(), 2U);
  }
}
#endif

TEST(MemInstanceTest, LimitPages) {
  using MemInst = WasmEdge::Runtime::Instance::MemoryInstance;
  WasmEdge::Configure Conf;
  Conf.getRuntimeConfigure().setMaxMemoryPage(256);

  MemInst Inst1(WasmEdge::AST::MemoryType(257),
                Conf.getRuntimeConfigure().getMaxMemoryPage());
  ASSERT_FALSE(Inst1.getDataPtr() == nullptr);
  EXPECT_EQ(Inst1.getPageSize(), 256U);

  MemInst Inst2(WasmEdge::AST::MemoryType(257));
  ASSERT_FALSE(Inst2.getDataPtr() == nullptr);

  MemInst Inst3(WasmEdge::AST::MemoryType(1),
                Conf.getRuntimeConfigure().getMaxMemoryPage());
  ASSERT_FALSE(Inst3.getDataPtr() == nullptr);
  ASSERT_FALSE(Inst3.growPage(256));
  ASSERT_TRUE(Inst3.growPage(255));

  MemInst Inst4(WasmEdge::AST::MemoryType(1));
  ASSERT_FALSE(Inst4.getDataPtr() == nullptr);
  ASSERT_TRUE(Inst4.growPage(256));

  MemInst Inst5(WasmEdge::AST::MemoryType(1, 128),
                Conf.getRuntimeConfigure().getMaxMemoryPage());
  ASSERT_FALSE(Inst5.getDataPtr() == nullptr);
  ASSERT_FALSE(Inst5.growPage(128));
  ASSERT_TRUE(Inst5.growPage(127));

  MemInst Inst6(WasmEdge::AST::MemoryType(1),
                Conf.getRuntimeConfigure().getMaxMemoryPage());
  ASSERT_FALSE(Inst6.growPage(0xFFFFFFFF));
}

TEST(MemInstanceTest, ConcurrentGrow) {
  // Test concurrent MemoryInstance::growPage operations.
  //
  //   1.  Two growths report distinct previous page counts and final sum.
  //   2.  Zero-page growth succeeds concurrently and reports a valid size.
  //   3.  Concurrent growths obey the maximum page limit.
  //   4.  Allocation failure leaves the page count and output unchanged.
  //   5.  Multiple growers and concurrent readers observe consistent sizes.

  auto RunBarrier = [](std::atomic<int> &Ready, int Count) {
    Ready.fetch_add(1, std::memory_order_acq_rel);
    while (Ready.load(std::memory_order_acquire) < Count) {
    }
  };

  // Two growths report distinct previous page counts and final sum.
  for (int Trial = 0; Trial < 200; ++Trial) {
    Runtime::Instance::MemoryInstance Mem(AST::MemoryType(2, 16, true));
    std::atomic<int> Ready{0};
    uint64_t PrevA = 0, PrevB = 0;
    bool OkA = false, OkB = false;
    std::thread ThreadA([&] {
      RunBarrier(Ready, 2);
      OkA = Mem.growPage(4, &PrevA);
    });
    std::thread ThreadB([&] {
      RunBarrier(Ready, 2);
      OkB = Mem.growPage(3, &PrevB);
    });
    ThreadA.join();
    ThreadB.join();
    ASSERT_TRUE(OkA);
    ASSERT_TRUE(OkB);
    EXPECT_EQ(Mem.getPageSize(), 9U);
    EXPECT_TRUE((PrevA == 2U && PrevB == 6U) || (PrevA == 5U && PrevB == 2U));
  }

  // Zero-page growth succeeds concurrently and reports a valid size.
  for (int Trial = 0; Trial < 200; ++Trial) {
    Runtime::Instance::MemoryInstance Mem(AST::MemoryType(2, 16, true));
    std::atomic<int> Ready{0};
    uint64_t PrevGrow = 0, PrevZero = 0;
    bool OkGrow = false, OkZero = false;
    std::thread ThreadA([&] {
      RunBarrier(Ready, 2);
      OkGrow = Mem.growPage(2, &PrevGrow);
    });
    std::thread ThreadB([&] {
      RunBarrier(Ready, 2);
      OkZero = Mem.growPage(0, &PrevZero);
    });
    ThreadA.join();
    ThreadB.join();
    ASSERT_TRUE(OkGrow);
    ASSERT_TRUE(OkZero);
    EXPECT_EQ(PrevGrow, 2U);
    EXPECT_TRUE(PrevZero == 2U || PrevZero == 4U);
    EXPECT_EQ(Mem.getPageSize(), 4U);
  }

  // Concurrent growths obey the maximum page limit.
  for (int Trial = 0; Trial < 200; ++Trial) {
    Runtime::Instance::MemoryInstance Mem(AST::MemoryType(2, 16, true));
    std::atomic<int> Ready{0};
    constexpr uint64_t Sentinel = UINT64_MAX;
    uint64_t PrevA = Sentinel, PrevB = Sentinel;
    bool OkA = false, OkB = false;
    std::thread ThreadA([&] {
      RunBarrier(Ready, 2);
      OkA = Mem.growPage(8, &PrevA);
    });
    std::thread ThreadB([&] {
      RunBarrier(Ready, 2);
      OkB = Mem.growPage(8, &PrevB);
    });
    ThreadA.join();
    ThreadB.join();
    EXPECT_EQ(Mem.getPageSize(), 10U);
    EXPECT_TRUE((OkA && !OkB && PrevA == 2U && PrevB == Sentinel) ||
                (!OkA && OkB && PrevA == Sentinel && PrevB == 2U));
  }

#if WASMEDGE_OS_WINDOWS ||                                                     \
    (defined(HAVE_MMAP) &&                                                     \
     (defined(__x86_64__) || defined(__aarch64__) ||                           \
      (defined(__riscv) && __riscv_xlen == 64) || defined(__s390x__)))
  // Allocation failure leaves the page count and output unchanged.
  {
    constexpr uint64_t MaxPageCount =
        UINT64_C(0x200000000) / Runtime::Instance::MemoryInstance::kPageSize;
    Runtime::Instance::MemoryInstance Mem(AST::MemoryType(AST::Limit(1, true)));
    std::atomic<int> Ready{0};
    constexpr uint64_t Sentinel = UINT64_MAX;
    uint64_t PrevFail = Sentinel, PrevOk = Sentinel;
    bool OkFail = true, OkGrow = false;
    std::thread ThreadA([&] {
      RunBarrier(Ready, 2);
      OkFail = Mem.growPage(MaxPageCount, &PrevFail);
    });
    std::thread ThreadB([&] {
      RunBarrier(Ready, 2);
      OkGrow = Mem.growPage(1, &PrevOk);
    });
    ThreadA.join();
    ThreadB.join();
    EXPECT_FALSE(OkFail);
    EXPECT_EQ(PrevFail, Sentinel);
    EXPECT_TRUE(OkGrow);
    EXPECT_EQ(PrevOk, 1U);
    EXPECT_EQ(Mem.getPageSize(), 2U);
  }
#endif

  // Multiple growers and concurrent readers observe consistent sizes.
  {
    constexpr int NumGrowers = 4;
    constexpr int StepsPerGrower = 8;
    constexpr uint64_t InitPages = 2;
    constexpr uint64_t FinalPages = InitPages + NumGrowers * StepsPerGrower;
    Runtime::Instance::MemoryInstance Mem(
        AST::MemoryType(InitPages, FinalPages, true));
    std::atomic<int> Ready{0};
    std::atomic<bool> Done{false};
    std::vector<std::thread> Threads;
    std::array<std::array<uint64_t, StepsPerGrower>, NumGrowers> PrevPages{};
    bool ReaderOk = true;
    for (int G = 0; G < NumGrowers; ++G) {
      Threads.emplace_back([&, G] {
        RunBarrier(Ready, NumGrowers + 1);
        for (int S = 0; S < StepsPerGrower; ++S) {
          ASSERT_TRUE(Mem.growPage(1, &PrevPages[G][S]));
        }
      });
    }
    Threads.emplace_back([&] {
      RunBarrier(Ready, NumGrowers + 1);
      uint64_t Last = InitPages;
      while (!Done.load(std::memory_order_acquire)) {
        const uint64_t Curr = Mem.getPageSize();
        if (Curr < Last || Curr > FinalPages ||
            Mem.getSize() < Curr * Mem.kPageSize ||
            !Mem.checkAccessBound(Curr * Mem.kPageSize - 1, 1)) {
          ReaderOk = false;
        }
        Last = Curr;
      }
    });
    for (int G = 0; G < NumGrowers; ++G) {
      Threads[G].join();
    }
    Done.store(true, std::memory_order_release);
    Threads.back().join();
    EXPECT_TRUE(ReaderOk);
    EXPECT_EQ(Mem.getPageSize(), FinalPages);
    std::vector<uint64_t> AllPrev;
    for (const auto &Row : PrevPages) {
      AllPrev.insert(AllPrev.end(), Row.begin(), Row.end());
    }
    std::sort(AllPrev.begin(), AllPrev.end());
    for (size_t I = 0; I < AllPrev.size(); ++I) {
      EXPECT_EQ(AllPrev[I], InitPages + I);
    }
  }
}

// memory.copy must behave as memmove for overlapping, adjacent, disjoint, and
// empty ranges; a forward-only copy would clobber unread source bytes.
TEST(MemInstanceTest, CopyOverlap) {
  // (module
  //   (memory 1)
  //   (func (export "copy") (param $dst i32) (param $src i32) (param $len i32)
  //     local.get $dst
  //     local.get $src
  //     local.get $len
  //     memory.copy)
  //   (func (export "load8") (param $addr i32) (result i32)
  //     local.get $addr
  //     i32.load8_u)
  //   (func (export "store8") (param $addr i32) (param $val i32)
  //     local.get $addr
  //     local.get $val
  //     i32.store8)
  //   (export "mem" (memory 0)))
  std::array<WasmEdge::Byte, 105> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x11, 0x03, 0x60,
      0x03, 0x7f, 0x7f, 0x7f, 0x00, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x60, 0x02,
      0x7f, 0x7f, 0x00, 0x03, 0x04, 0x03, 0x00, 0x01, 0x02, 0x05, 0x03, 0x01,
      0x00, 0x01, 0x07, 0x1f, 0x04, 0x04, 0x63, 0x6f, 0x70, 0x79, 0x00, 0x00,
      0x05, 0x6c, 0x6f, 0x61, 0x64, 0x38, 0x00, 0x01, 0x06, 0x73, 0x74, 0x6f,
      0x72, 0x65, 0x38, 0x00, 0x02, 0x03, 0x6d, 0x65, 0x6d, 0x02, 0x00, 0x0a,
      0x20, 0x03, 0x0c, 0x00, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0xfc, 0x0a,
      0x00, 0x00, 0x0b, 0x07, 0x00, 0x20, 0x00, 0x2d, 0x00, 0x00, 0x0b, 0x09,
      0x00, 0x20, 0x00, 0x20, 0x01, 0x3a, 0x00, 0x00, 0x0b};

  // Each case fills [0, Fill) with 'A' + address, copies Len bytes from Src to
  // Dst, and expects Expected in the memory from address 0.
  struct Case {
    std::string_view Name;
    uint32_t Fill;
    uint32_t Dst;
    uint32_t Src;
    uint32_t Len;
    std::string Expected;
  };
  std::vector<Case> Cases{
      {"forward overlap"sv, 8, 3, 0, 5, "ABCABCDE"s},
      {"backward overlap"sv, 8, 0, 3, 5, "DEFGHFGH"s},
      {"exact overlap"sv, 8, 2, 2, 4, "ABCDEFGH"s},
      {"non-overlapping"sv, 5, 10, 0, 5, "ABCDE\0\0\0\0\0ABCDE"s},
      {"zero length"sv, 5, 0, 2, 0, "ABCDE"s},
      {"adjacent regions"sv, 5, 5, 0, 5, "ABCDEABCDE"s},
      {"single byte overlap"sv, 5, 4, 0, 5, "ABCDABCDE"s},
  };
  // The large case moves 200 of 256 filled bytes forward by 10.
  Case Large{"large forward overlap"sv, 256, 10, 0, 200, {}};
  for (uint32_t I = 0; I < 256; ++I) {
    Large.Expected.push_back(
        static_cast<char>('A' + (I >= 10 && I < 210 ? I - 10 : I)));
  }
  Cases.push_back(std::move(Large));

  const ValType I32(TypeCode::I32);
  for (const auto &C : Cases) {
    SCOPED_TRACE(C.Name);
    Configure Conf;
    VM::VM TestVM(Conf);
    ASSERT_TRUE(TestVM.loadWasm(Wasm));
    ASSERT_TRUE(TestVM.validate());
    ASSERT_TRUE(TestVM.instantiate());
    for (uint32_t I = 0; I < C.Fill; ++I) {
      ASSERT_TRUE(TestVM.execute("store8",
                                 {ValVariant(I), ValVariant(uint32_t('A') + I)},
                                 {I32, I32}));
    }
    ASSERT_TRUE(TestVM.execute(
        "copy", {ValVariant(C.Dst), ValVariant(C.Src), ValVariant(C.Len)},
        {I32, I32, I32}));
    std::string Actual;
    for (uint32_t I = 0; I < C.Expected.size(); ++I) {
      auto Res = TestVM.execute("load8", {ValVariant(I)}, {I32});
      ASSERT_TRUE(Res);
      Actual.push_back(static_cast<char>((*Res)[0].first.get<uint32_t>()));
    }
    EXPECT_EQ(Actual, C.Expected);
  }
}

} // namespace

GTEST_API_ int main(int argc, char **argv) {
  WasmEdge::Log::setErrorLoggingLevel();
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
