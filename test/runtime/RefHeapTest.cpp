// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/runtime/RefHeapTest.cpp -----------------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Tests for the reference heap.
///
//===----------------------------------------------------------------------===//

#include "runtime/refheap.h"
#include "runtime/typetable.h"

#include "common/config.h"
#include "runtime/hostfunc.h"
#include "runtime/instance/module.h"
#include "runtime/storemgr.h"
#include "system/allocator.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <optional>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#if WASMEDGE_OS_LINUX
#include <sys/resource.h>
#endif
#if !WASMEDGE_OS_WINDOWS
#include "../common/subprocess.h"
#include "gc/controller.h"

#include <chrono>

#include <unistd.h>
#endif

namespace {
using WasmEdge::Runtime::RefHeap;

/// Slot offset of a reference word, without the generation.
constexpr uint32_t slotOf(uint64_t Off) noexcept {
  return RefHeap::getSlotOffset(Off);
}

/// Address of `Size` bytes at `Pos` in the live data slot at `Off`, or null.
uint8_t *dataSpan(const RefHeap &Heap, uint64_t Off, uint64_t Pos,
                  uint64_t Size) {
  const auto *Header = Heap.getHeader(Off);
  if (Header == nullptr) {
    return nullptr;
  }
  auto View = Heap.getDataView(Off, Header->Kind);
  return View ? View->getSpan(Pos, Size) : nullptr;
}

template <typename T>
std::optional<T> loadData(const RefHeap &Heap, uint64_t Off, uint32_t Pos) {
  const auto *P = dataSpan(Heap, Off, Pos, sizeof(T));
  if (P == nullptr) {
    return std::nullopt;
  }
  T V;
  std::memcpy(&V, P, sizeof(T));
  return V;
}

template <typename T>
bool storeData(const RefHeap &Heap, uint64_t Off, uint32_t Pos, T V) {
  auto *P = dataSpan(Heap, Off, Pos, sizeof(T));
  if (P == nullptr) {
    return false;
  }
  std::memcpy(P, &V, sizeof(T));
  return true;
}

struct Counted {
  explicit Counted(int &C, uint64_t V) noexcept : Count(C), Value(V) {}
  ~Counted() noexcept { ++Count; }
  int &Count;
  uint64_t Value;
};

struct Probe {
  Probe(WasmEdge::Runtime::RefHeap &H, uint64_t &Built,
        uint64_t &Destroyed) noexcept
      : Heap(H), SeenAtDestroy(Destroyed) {
    Built = Heap.getOffset(this);
  }
  ~Probe() noexcept { SeenAtDestroy = Heap.getOffset(this); }
  WasmEdge::Runtime::RefHeap &Heap;
  uint64_t &SeenAtDestroy;
};

/// Object whose constructor runs out of memory. It reports its word.
struct Throwing {
  explicit Throwing(uint64_t &Off) {
    const auto &Header =
        *(reinterpret_cast<const WasmEdge::Runtime::HeapHeader *>(this) - 1);
    Off = RefHeap::makeWord(Header.SelfOffset, Header.Length);
    throw std::bad_alloc();
  }
};

class Hidden {
public:
  uint64_t getValue() const noexcept { return Value; }

private:
  friend class WasmEdge::Runtime::RefHeap;
  explicit Hidden(uint64_t V) noexcept : Value(V) {}
  uint64_t Value;
};

} // namespace

namespace {
/// Allocations that the replaced `operator new` allows on this thread before
/// it throws, or a negative number for no limit.
thread_local int AllowedNews = -1;
thread_local uint64_t NewCount = 0;
} // namespace

#if defined(__SANITIZE_THREAD__)
#define REFHEAP_TEST_TSAN 1
#elif defined(__SANITIZE_ADDRESS__)
#define REFHEAP_TEST_ASAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define REFHEAP_TEST_TSAN 1
#elif __has_feature(address_sanitizer)
#define REFHEAP_TEST_ASAN 1
#endif
#endif

// ThreadSanitizer defines these operators itself, so a program that defines
// them again does not link.
#if !defined(REFHEAP_TEST_TSAN)
#if defined(__GNUC__) && !defined(__clang__)
#define REFHEAP_TEST_NOINLINE __attribute__((noinline))
#else
#define REFHEAP_TEST_NOINLINE
#endif
REFHEAP_TEST_NOINLINE void *operator new(std::size_t Size) {
  ++NewCount;
  if (AllowedNews == 0) {
    throw std::bad_alloc();
  }
  if (AllowedNews > 0) {
    --AllowedNews;
  }
  if (void *P = std::malloc(Size == 0 ? 1 : Size)) {
    return P;
  }
  throw std::bad_alloc();
}
REFHEAP_TEST_NOINLINE void operator delete(void *P) noexcept { std::free(P); }
REFHEAP_TEST_NOINLINE void operator delete(void *P, std::size_t) noexcept {
  std::free(P);
}
REFHEAP_TEST_NOINLINE void *operator new(std::size_t Size,
                                         const std::nothrow_t &) noexcept {
  try {
    return ::operator new(Size);
  } catch (const std::bad_alloc &) {
    return nullptr;
  }
}
REFHEAP_TEST_NOINLINE void *operator new[](std::size_t Size) {
  return ::operator new(Size);
}
REFHEAP_TEST_NOINLINE void *operator new[](std::size_t Size,
                                           const std::nothrow_t &Tag) noexcept {
  return ::operator new(Size, Tag);
}
REFHEAP_TEST_NOINLINE void operator delete[](void *P) noexcept { std::free(P); }
REFHEAP_TEST_NOINLINE void operator delete[](void *P, std::size_t) noexcept {
  std::free(P);
}
#endif

namespace WasmEdge::Runtime {
struct RefHeapTestAccess {
  using BlockState = RefHeap::BlockState;
  static BlockState getState(const RefHeap &Heap, uint64_t Off) noexcept {
    return Heap.Blocks[RefHeap::getSlotOffset(Off) / RefHeap::kBlockSize].State;
  }
  /// Slot size in the class word of the block of `Off`, or 0.
  static uint32_t getSlotSize(const RefHeap &Heap, uint64_t Off) noexcept {
    return static_cast<uint32_t>(
        Heap.Blocks[RefHeap::getSlotOffset(Off) / RefHeap::kBlockSize]
            .Info.load());
  }
  /// Each entry of the free-run index as first block and block count.
  static std::vector<std::pair<uint32_t, uint32_t>>
  getFreeRuns(const RefHeap &Heap) {
    std::vector<std::pair<uint32_t, uint32_t>> Runs;
    for (uint32_t Start : Heap.RunBins) {
      for (; Start != 0; Start = Heap.Blocks[Start].Next) {
        Runs.emplace_back(Start, Heap.Blocks[Start].Used - Start + 1);
      }
    }
    std::sort(Runs.begin(), Runs.end());
    return Runs;
  }
  static void setPageOps(RefHeap &Heap, RefHeap::PageOps Pages) noexcept {
    Heap.Pages = Pages;
  }
  /// Set the last generation of the free object slot at `Off`, or of the
  /// block of the data slot at `Off`.
  static void setGeneration(RefHeap &Heap, uint64_t Off,
                            uint32_t Generation) noexcept {
    const uint32_t SlotOff = RefHeap::getSlotOffset(Off);
    if (RefHeap::isObjectOffset(Off)) {
      reinterpret_cast<HeapHeader *>(Heap.getObjectAddr(SlotOff))->Length =
          Generation;
    } else {
      Heap.Blocks[SlotOff / RefHeap::kBlockSize].Generation = Generation;
    }
  }
};

template <> struct HeapTraits<Hidden> {
  static constexpr HeapKind Kind = HeapKind::Exception;
};
template <> struct HeapTraits<Counted> {
  static constexpr HeapKind Kind = HeapKind::Function;
};
template <> struct HeapTraits<Throwing> {
  static constexpr HeapKind Kind = HeapKind::Function;
};
template <> struct HeapTraits<Probe> {
  static constexpr HeapKind Kind = HeapKind::Function;
};
} // namespace WasmEdge::Runtime

namespace {
using namespace WasmEdge;
using namespace std::literals;
using Runtime::HeapHeader;
using Runtime::HeapKind;
using Runtime::RefHeap;

using Runtime::HeapMode;

std::unique_ptr<RefHeap> makeHeap(HeapMode Mode, RefHeap::Limits L = {}) {
  L.Mode = Mode;
  auto Res = RefHeap::create(L);
  if (!Res) {
    return nullptr;
  }
  return std::move(*Res);
}

/// The address modes that this host supports.
std::vector<HeapMode> supportedModes() {
  std::vector<HeapMode> Modes;
  for (const HeapMode Mode : {HeapMode::Flat, HeapMode::Chunk}) {
    if (RefHeap::isModeSupported(Mode)) {
      Modes.push_back(Mode);
    }
  }
  return Modes;
}

const char *modeName(HeapMode Mode) noexcept {
  return Mode == HeapMode::Flat ? "Flat" : "Chunk";
}

/// Whether the replaced `operator new` sees the allocations of the library.
bool newReachesLibrary() {
  const uint64_t Before = NewCount;
  static_cast<void>(makeHeap(RefHeap::getDefaultMode()));
  return NewCount != Before;
}

/// Resets and recommits of a slot of at least this size fail.
uint64_t FailingPageSize = 0;
uint64_t RecommitCalls = 0;

Allocator::ResetResult fakeReset(uint8_t *Pointer, uint64_t Size) noexcept {
  if (Size < FailingPageSize) {
    std::memset(Pointer, 0, Size);
    return Allocator::ResetResult::Zeroed;
  }
  if (!Allocator::set_chunk_no_access(Pointer, Size)) {
    ADD_FAILURE() << "cannot remove the access to the pages";
    return Allocator::ResetResult::Unchanged;
  }
  return Allocator::ResetResult::Decommitted;
}

bool fakeRecommit(uint8_t *Pointer, uint64_t Size) noexcept {
  ++RecommitCalls;
  if (Size >= FailingPageSize) {
    return false;
  }
  if (!Allocator::set_chunk_readable_writable(Pointer, Size)) {
    ADD_FAILURE() << "cannot restore the access to the pages";
    return false;
  }
  std::memset(Pointer, 0, Size);
  return true;
}

class NopHost : public Runtime::HostFunction<NopHost> {
public:
  Expect<void> body(const Runtime::CallingFrame &) { return {}; }
};

class UnknownTypeHost : public Runtime::HostFunction<UnknownTypeHost> {
public:
  UnknownTypeHost() {
    DefType.getCompositeType().getFuncType().getParamTypes().push_back(
        ValType(TypeCode::Ref, 99U));
  }
  Expect<void> body(const Runtime::CallingFrame &) { return {}; }
};

static const void *boxedHost(const RefHeap &Heap, uint64_t Off) noexcept {
  const auto *Box = static_cast<const WasmEdge::Runtime::ExternBox *>(
      Heap.decodeObject(HeapKind::ExternBox, Off));
  return Box != nullptr ? Box->Host : nullptr;
}

TEST(RefHeapTest, HeaderLayout) {
  // Test the layout of the heap object header.
  //
  //   1.  The header fields sit at fixed offsets in 32 bytes.

  EXPECT_EQ(sizeof(HeapHeader), 32U);
  EXPECT_EQ(alignof(HeapHeader), 16U);
  EXPECT_EQ(offsetof(HeapHeader, Kind), 0U);
  EXPECT_EQ(offsetof(HeapHeader, State), 2U);
  EXPECT_EQ(sizeof(HeapHeader::State), sizeof(uint16_t));
  EXPECT_EQ(offsetof(HeapHeader, SelfOffset), 4U);
  EXPECT_EQ(offsetof(HeapHeader, TypeId), 8U);
  EXPECT_EQ(offsetof(HeapHeader, Length), 12U);
  EXPECT_EQ(offsetof(HeapHeader, RefCount), 16U);
  EXPECT_EQ(offsetof(HeapHeader, AllNext), 20U);
  EXPECT_EQ(offsetof(HeapHeader, GrayNext), 24U);
  EXPECT_EQ(offsetof(HeapHeader, Generation), 28U);
}

TEST(RefHeapTest, DataSlot) {
  // Test the data slots of structs and arrays.
  //
  //   1.  A small slot gives a span that starts at its header.
  //   2.  A large slot spans several blocks and ends at its size.
  //   3.  A reused large slot reads as zeros.
  //   4.  Loads and stores stay inside the slot.
  //   5.  Forged offsets reach no slot and no object.
  //   6.  An allocation past the heap limits reports RefHeapFull.
  //   7.  The blocks of freed small slots serve other sizes.
  //   8.  In chunk mode, a large slot is contiguous.

  const std::vector<HeapMode> Modes = supportedModes();
  if (Modes.empty()) {
    GTEST_SKIP() << "this host supports no heap address mode";
  }

  // A small slot gives a span that starts at its header.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    auto A = Heap->allocate(HeapKind::Struct, 40);
    auto B = Heap->allocate(HeapKind::Struct, 100);
    ASSERT_TRUE(A);
    ASSERT_TRUE(B);
    EXPECT_NE(*A, 0U);
    EXPECT_NE(*B, 0U);
    EXPECT_NE(*A, *B);
    EXPECT_EQ(*A % 16, 0U);
    EXPECT_EQ(*B % 16, 0U);

    auto Span = dataSpan(*Heap, *A, 0, 40);
    ASSERT_TRUE(Span);
    auto *Header = Heap->getHeader(*A);
    ASSERT_NE(Header, nullptr);
    EXPECT_EQ(reinterpret_cast<uint8_t *>(Header), Span);
    EXPECT_EQ(Header->Kind, HeapKind::Struct);
    EXPECT_EQ(Header->SelfOffset, slotOf(*A));

    EXPECT_EQ(dataSpan(*Heap, *A, 0, 4096), nullptr);
    EXPECT_FALSE(dataSpan(*Heap, *A + 16, 0, 16));
    EXPECT_FALSE(dataSpan(*Heap, 0, 0, 16));

    Heap->free(*A);
    EXPECT_EQ(dataSpan(*Heap, *A, 0, 16), nullptr);
    EXPECT_EQ(Heap->getHeader(*A), nullptr);
    auto C = Heap->allocate(HeapKind::Struct, 48);
    ASSERT_TRUE(C);
    EXPECT_EQ(slotOf(*C), slotOf(*A));
  }

  // A large slot spans several blocks and ends at its size.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    auto A = Heap->allocate(HeapKind::Array, 200000);
    ASSERT_TRUE(A);
    EXPECT_TRUE(dataSpan(*Heap, *A, 0, 200000));
    EXPECT_TRUE(dataSpan(*Heap, *A, 199999, 1));
    EXPECT_FALSE(dataSpan(*Heap, *A, 0, 4 * 65536 + 1));
    EXPECT_FALSE(dataSpan(*Heap, *A, 4 * 65536, 1));

    Heap->free(*A);
    EXPECT_FALSE(dataSpan(*Heap, *A, 0, 16));
    std::vector<uint64_t> Small;
    for (uint32_t I = 0; I < 65536 / 64; ++I) {
      auto S = Heap->allocate(HeapKind::Struct, 64);
      ASSERT_TRUE(S);
      Small.push_back(*S);
    }
    EXPECT_FALSE(dataSpan(*Heap, *A, 0, 128));
    EXPECT_FALSE(dataSpan(*Heap, *A, 65536, 16));
  }

  // A reused large slot reads as zeros.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    constexpr uint64_t Payload = 200000 - sizeof(HeapHeader);
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    auto A = Heap->allocate(HeapKind::Array, 200000);
    ASSERT_TRUE(A);
    auto *Bytes = dataSpan(*Heap, *A, sizeof(HeapHeader), Payload);
    ASSERT_NE(Bytes, nullptr);
    std::memset(Bytes, 0xab, Payload);
    Heap->free(*A);
    auto B = Heap->allocate(HeapKind::Array, 200000);
    ASSERT_TRUE(B);
    EXPECT_EQ(slotOf(*B), slotOf(*A));
    Bytes = dataSpan(*Heap, *B, sizeof(HeapHeader), Payload);
    ASSERT_NE(Bytes, nullptr);
    EXPECT_TRUE(std::all_of(Bytes, Bytes + Payload,
                            [](uint8_t Byte) { return Byte == 0; }));
  }

  // Loads and stores stay inside the slot.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    auto A = Heap->allocate(HeapKind::Struct, 64);
    ASSERT_TRUE(A);
    ASSERT_TRUE(
        storeData<uint64_t>(*Heap, *A, 32, UINT64_C(0x0123456789ABCDEF)));
    auto V = loadData<uint64_t>(*Heap, *A, 32);
    ASSERT_TRUE(V);
    EXPECT_EQ(*V, UINT64_C(0x0123456789ABCDEF));
    EXPECT_FALSE(loadData<uint32_t>(*Heap, *A, 62));
    EXPECT_FALSE(storeData<uint32_t>(*Heap, *A, 62, 1));
  }

  // Forged offsets reach no slot and no object.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    auto D = Heap->allocate(HeapKind::Struct, 32);
    ASSERT_TRUE(D);
    EXPECT_FALSE(dataSpan(*Heap, UINT32_C(0xFFFFFFF0), 0, 16));
    EXPECT_FALSE(dataSpan(*Heap, *D, UINT32_C(0xFFFFFFF0), 32));
    EXPECT_FALSE(dataSpan(*Heap, *D, 16, UINT32_C(0xFFFFFFF8)));
    for (uint32_t Off = 1; Off < 4096; Off += 2) {
      ASSERT_FALSE(dataSpan(*Heap, *D + Off, 0, 1)) << Off;
    }
    EXPECT_FALSE(dataSpan(*Heap, *D | RefHeap::kTagObject, 0, 1));

    std::set<uint64_t> Live;
    for (int I = 0; I < 3; ++I) {
      auto F = Heap->allocate(HeapKind::Function, 64);
      ASSERT_TRUE(F);
      Live.insert(*F);
    }
    const uint64_t First = *Live.begin();
    for (uint64_t Off = First - 2; Off < First - 2 + 65536; Off += 2) {
      const bool Found = Heap->decodeObject(HeapKind::Function, Off) != nullptr;
      ASSERT_EQ(Found, Live.count(Off) == 1) << Off;
    }
    for (const uint32_t Generation : {0U, 2U, UINT32_MAX}) {
      const auto Off = RefHeap::makeWord(slotOf(First), Generation);
      EXPECT_EQ(Heap->decodeObject(HeapKind::Function, Off), nullptr);
      EXPECT_FALSE(
          dataSpan(*Heap, RefHeap::makeWord(slotOf(*D), Generation), 0, 1));
    }
    for (uint32_t Off = UINT32_C(1) << 20; Off < UINT32_C(1) << 31;
         Off += UINT32_C(1) << 20) {
      const auto Word = RefHeap::makeWord(Off | RefHeap::kTagObject, 1U);
      ASSERT_EQ(Heap->decodeObject(HeapKind::Function, Word), nullptr);
    }
    for (const uint32_t Off :
         {UINT32_C(0xFFFFFFF2), UINT32_C(0x7FFFFFF0), UINT32_C(0x7FFFFFF2)}) {
      EXPECT_EQ(Heap->getHeader(RefHeap::makeWord(Off, 1U)), nullptr) << Off;
    }
  }

  // An allocation past the heap limits reports RefHeapFull.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    {
      auto Heap = makeHeap(Mode, RefHeap::Limits{4 * 65536, UINT64_C(1) << 30});
      ASSERT_TRUE(Heap) << "heap creation failed";
      auto A = Heap->allocate(HeapKind::Array, 2 * 65536);
      ASSERT_TRUE(A);
      auto B = Heap->allocate(HeapKind::Array, 2 * 65536);
      ASSERT_FALSE(B);
      EXPECT_EQ(B.error(), ErrCode::Value::RefHeapFull);
      EXPECT_FALSE(Heap->allocate(HeapKind::Array, UINT64_C(1) << 33));
    }
    {
      auto Heap = makeHeap(Mode, RefHeap::Limits{UINT64_C(1) << 32, 65536});
      ASSERT_TRUE(Heap) << "heap creation failed";
      for (uint32_t I = 0; I < 256; ++I) {
        ASSERT_TRUE(Heap->allocate(HeapKind::Function, 200)) << I;
      }
      auto F = Heap->allocate(HeapKind::Function, 200);
      ASSERT_FALSE(F);
      EXPECT_EQ(F.error(), ErrCode::Value::RefHeapFull);
      EXPECT_TRUE(Heap->allocate(HeapKind::Exception, 64));
    }
  }

  // The blocks of freed small slots serve other sizes.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode, RefHeap::Limits{4 * 65536, UINT64_C(1) << 30});
    ASSERT_TRUE(Heap) << "heap creation failed";
    std::vector<uint64_t> Small;
    while (auto S = Heap->allocate(HeapKind::Struct, 64)) {
      Small.push_back(*S);
    }
    EXPECT_EQ(Small.size(), 3U * 65536 / 64);
    for (const auto Off : Small) {
      Heap->free(Off);
    }
    auto A = Heap->allocate(HeapKind::Array, 3 * 65536);
    ASSERT_TRUE(A);
    EXPECT_TRUE(dataSpan(*Heap, *A, 0, 3 * 65536));
    Heap->free(*A);
    for (uint32_t I = 0; I < 3 * 65536 / 128; ++I) {
      ASSERT_TRUE(Heap->allocate(HeapKind::Struct, 128)) << I;
    }
    EXPECT_FALSE(Heap->allocate(HeapKind::Struct, 64));
  }

  // In chunk mode, a large slot is contiguous.
  {
    auto Heap = makeHeap(HeapMode::Chunk);
    ASSERT_TRUE(Heap) << "heap creation failed";
    EXPECT_EQ(Heap->getMode(), HeapMode::Chunk);
    auto S = Heap->allocate(HeapKind::Struct, 64);
    ASSERT_TRUE(S);
    EXPECT_EQ(slotOf(*S), UINT32_C(1) << 16);
    const uint32_t Size = 20 * 65536;
    auto A = Heap->allocate(HeapKind::Array, Size);
    ASSERT_TRUE(A);
    EXPECT_EQ(slotOf(*A), RefHeap::kChunkSize);
    auto Span = dataSpan(*Heap, *A, 0, Size);
    ASSERT_TRUE(Span);
    std::memset(Span + sizeof(HeapHeader), 0x5A, Size - sizeof(HeapHeader));
    auto Last = loadData<uint8_t>(*Heap, *A, Size - 1);
    ASSERT_TRUE(Last);
    EXPECT_EQ(*Last, 0x5AU);
    EXPECT_FALSE(dataSpan(*Heap, *A, 0, Size + 65536));
    auto B = Heap->allocate(HeapKind::Array, 10 * 65536);
    ASSERT_TRUE(B);
    EXPECT_EQ(slotOf(*B), UINT32_C(2) << 16);
    auto BSpan = dataSpan(*Heap, *B, 0, 10 * 65536);
    ASSERT_TRUE(BSpan);
    std::memset(BSpan + sizeof(HeapHeader), 0x3C,
                10 * 65536 - sizeof(HeapHeader));
    EXPECT_EQ(Heap->getOffset(BSpan + sizeof(HeapHeader)), *B);
  }
}

TEST(RefHeapTest, ObjectSlot) {
  // Test the object slots of functions, exceptions, and boxes.
  //
  //   1.  An object slot decodes only for its own kind.
  //   2.  In chunk mode, object slots continue in the next chunk.
  //   3.  The descriptor finds a function slot as compiled code does.

  const std::vector<HeapMode> Modes = supportedModes();
  if (Modes.empty()) {
    GTEST_SKIP() << "this host supports no heap address mode";
  }

  // An object slot decodes only for its own kind.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    auto A = Heap->allocate(HeapKind::Function, 128);
    ASSERT_TRUE(A);
    EXPECT_EQ(*A & RefHeap::kTagObject, RefHeap::kTagObject);
    EXPECT_EQ(*A & RefHeap::kTagI31, 0U);

    auto *Obj =
        static_cast<uint8_t *>(Heap->decodeObject(HeapKind::Function, *A));
    ASSERT_NE(Obj, nullptr);
    auto *Header = Heap->getHeader(*A);
    ASSERT_NE(Header, nullptr);
    EXPECT_EQ(reinterpret_cast<uint8_t *>(Header) + sizeof(HeapHeader), Obj);
    EXPECT_EQ(Header->Kind, HeapKind::Function);
    EXPECT_EQ(Header->SelfOffset, slotOf(*A));
    EXPECT_EQ(Header->RefCount.load(), 1U);
    EXPECT_EQ(Heap->getOffset(Obj), *A);

    EXPECT_EQ(Heap->decodeObject(HeapKind::Exception, *A), nullptr);
    EXPECT_EQ(Heap->decodeObject(HeapKind::ExternBox, *A), nullptr);
    EXPECT_EQ(Heap->decodeObject(HeapKind::Function, *A + 16), nullptr);
    EXPECT_EQ(Heap->decodeObject(HeapKind::Function, 0), nullptr);
    EXPECT_EQ(Heap->getOffset(Obj + 16), 0U);
    EXPECT_EQ(Heap->getOffset(Obj + 2), 0U);
    EXPECT_EQ(Heap->getOffset(Obj + 4), 0U);

    std::memset(Obj, 0xA5, 256 - sizeof(HeapHeader));
    Heap->free(*A);
    EXPECT_EQ(Heap->decodeObject(HeapKind::Function, *A), nullptr);
    EXPECT_EQ(Heap->getOffset(Obj), 0U);
    for (uint32_t I = 0; I < 256 - sizeof(HeapHeader); ++I) {
      ASSERT_EQ(Obj[I], 0U) << I;
    }

    auto E = Heap->allocate(HeapKind::Exception, 64);
    auto X = Heap->allocate(HeapKind::ExternBox, 40);
    ASSERT_TRUE(E);
    ASSERT_TRUE(X);
    EXPECT_NE(Heap->decodeObject(HeapKind::Exception, *E), nullptr);
    EXPECT_NE(Heap->decodeObject(HeapKind::ExternBox, *X), nullptr);
    EXPECT_EQ(Heap->decodeObject(HeapKind::Function, *E), nullptr);
    EXPECT_EQ(Heap->decodeObject(HeapKind::Function, *X), nullptr);
    EXPECT_FALSE(Heap->allocate(HeapKind::ExternBox, 65));
  }

  // In chunk mode, object slots continue in the next chunk.
  {
    auto Heap = makeHeap(HeapMode::Chunk);
    ASSERT_TRUE(Heap) << "heap creation failed";
    const uint32_t PerChunk = RefHeap::kChunkSize / 256;
    std::vector<uint64_t> Offs;
    for (uint32_t I = 0; I <= PerChunk; ++I) {
      auto F = Heap->allocate(HeapKind::Function, 256);
      ASSERT_TRUE(F) << I;
      Offs.push_back(*F);
    }
    EXPECT_EQ(slotOf(Offs.back()) - slotOf(Offs.front()),
              RefHeap::kChunkSize >> RefHeap::kObjectShift);
    for (const uint64_t Off : {Offs.front(), Offs[PerChunk - 1], Offs.back()}) {
      auto *Obj =
          static_cast<uint8_t *>(Heap->decodeObject(HeapKind::Function, Off));
      ASSERT_NE(Obj, nullptr) << Off;
      std::memset(Obj, 0x11, 256 - sizeof(HeapHeader));
      EXPECT_EQ(Heap->getOffset(Obj), Off);
      EXPECT_EQ(Heap->getHeader(Off)->SelfOffset, slotOf(Off));
    }
    auto *Last = static_cast<uint8_t *>(
        Heap->decodeObject(HeapKind::Function, Offs[PerChunk - 1]));
    EXPECT_EQ(Heap->getOffset(Last + 256), 0U);
    int Local = 0;
    EXPECT_EQ(Heap->getOffset(&Local), 0U);
  }

  // The descriptor finds a function slot as compiled code does.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    int Count = 0;
    auto P = Heap->makeUnique<Counted>(Count, UINT64_C(4));
    ASSERT_TRUE(P);
    const uint64_t Off = P->getOffset();
    const auto &D = Heap->getDescriptor();
    ASSERT_NE(D.FuncTop, nullptr);
    const uint32_t Rel = slotOf(Off) - RefHeap::getPartBase(HeapKind::Function);
    const uint32_t Stride = RefHeap::getSlotStride(HeapKind::Function);
    EXPECT_LT(Rel, D.FuncTop->load());
    EXPECT_EQ(Rel % Stride, 0U);
    const uint64_t Raw =
        static_cast<uint64_t>(slotOf(Off) & ~RefHeap::kTagObject)
        << RefHeap::kObjectShift;
    uint8_t *Slot = nullptr;
    if (Mode == HeapMode::Flat) {
      ASSERT_NE(D.ObjectBase, nullptr);
      EXPECT_EQ(D.ObjectTable, nullptr);
      Slot = D.ObjectBase + Raw;
    } else {
      ASSERT_NE(D.ObjectTable, nullptr);
      EXPECT_EQ(D.ObjectBase, nullptr);
      Slot = D.ObjectTable[Raw >> RefHeap::kChunkShift].load() +
             (Raw & (RefHeap::kChunkSize - 1));
    }
    EXPECT_EQ(static_cast<void *>(Slot + sizeof(HeapHeader)),
              static_cast<void *>(P->get()));
    EXPECT_GE(D.FuncTop->load(), Rel + Stride);
    EXPECT_EQ(reinterpret_cast<const HeapHeader *>(Slot)->Generation.load(),
              RefHeap::getGeneration(Off));
  }
}

TEST(RefHeapTest, Generation) {
  // Test the generation of the heap slots.
  //
  //   1.  The word of a released object does not find the next object.
  //   2.  A second free of a word does not free the next object.
  //   3.  An object slot is not used again after its last generation.
  //   4.  The generation of a data slot starts again at 1.

  const std::vector<HeapMode> Modes = supportedModes();
  if (Modes.empty()) {
    GTEST_SKIP() << "this host supports no heap address mode";
  }
  struct Slot {
    HeapKind Kind;
    uint64_t Size;
  };
  const std::array<Slot, 5> Slots = {{{HeapKind::Function, 64},
                                      {HeapKind::Exception, 64},
                                      {HeapKind::ExternBox, 40},
                                      {HeapKind::Struct, 64},
                                      {HeapKind::Array, 2 * 65536}}};

  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    for (const auto &[Kind, Size] : Slots) {
      SCOPED_TRACE(static_cast<uint32_t>(Kind));
      auto Heap = makeHeap(Mode);
      ASSERT_TRUE(Heap) << "heap creation failed";

      // The word of a released object does not find the next object.
      auto A = Heap->allocate(Kind, Size);
      ASSERT_TRUE(A);
      Heap->free(*A);
      auto B = Heap->allocate(Kind, Size);
      ASSERT_TRUE(B);
      EXPECT_EQ(slotOf(*A), slotOf(*B));
      EXPECT_NE(*A, *B);
      EXPECT_EQ(Heap->getHeader(*A), nullptr);
      EXPECT_NE(Heap->getHeader(*B), nullptr);

      // A second free of a word does not free the next object.
      Heap->free(*A);
      EXPECT_NE(Heap->getHeader(*B), nullptr);

      // The slot gets its last generation.
      Heap->free(*B);
      Runtime::RefHeapTestAccess::setGeneration(*Heap, *B, UINT32_MAX - 1);
      auto Last = Heap->allocate(Kind, Size);
      ASSERT_TRUE(Last);
      EXPECT_EQ(slotOf(*Last), slotOf(*B));
      EXPECT_EQ(RefHeap::getGeneration(*Last), UINT32_MAX);
      EXPECT_NE(Heap->getHeader(*Last), nullptr);
      Heap->free(*Last);
      EXPECT_EQ(Heap->getHeader(*Last), nullptr);

      // The generation of a data slot starts again at 1.
      if (RefHeap::isDataOffset(*Last)) {
        auto Next = Heap->allocate(Kind, Size);
        ASSERT_TRUE(Next);
        EXPECT_EQ(*Next, RefHeap::makeWord(slotOf(*Last), 1U));
        EXPECT_NE(Heap->getHeader(*Next), nullptr);
        EXPECT_EQ(Heap->getHeader(*Last), nullptr);
        continue;
      }

      // An object slot is not used again after its last generation.
      for (int I = 0; I < 4; ++I) {
        auto Next = Heap->allocate(Kind, Size);
        ASSERT_TRUE(Next);
        EXPECT_NE(slotOf(*Next), slotOf(*Last));
        EXPECT_NE(Heap->getHeader(*Next), nullptr);
      }
    }
  }
}

TEST(RefHeapTest, WrapKeepsNeighbors) {
  // Test a block whose generation starts again at 1 while a slot is in use.
  for (const HeapMode Mode : supportedModes()) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    const auto A = Heap->allocate(HeapKind::Struct, 64);
    const auto B = Heap->allocate(HeapKind::Struct, 64);
    ASSERT_TRUE(A);
    ASSERT_TRUE(B);
    ASSERT_EQ(slotOf(*A) / RefHeap::kBlockSize,
              slotOf(*B) / RefHeap::kBlockSize);
    Runtime::RefHeapTestAccess::setGeneration(*Heap, *B, UINT32_MAX);
    Heap->free(*B);
    const auto Next = Heap->allocate(HeapKind::Struct, 64);
    ASSERT_TRUE(Next);
    EXPECT_EQ(*Next, RefHeap::makeWord(slotOf(*B), 1U));
    const auto *HeaderA = Heap->getHeader(*A);
    ASSERT_NE(HeaderA, nullptr);
    EXPECT_EQ(HeaderA->SelfOffset, slotOf(*A));
    const auto *HeaderB = Heap->getHeader(*Next);
    ASSERT_NE(HeaderB, nullptr);
    EXPECT_EQ(HeaderB->SelfOffset, slotOf(*B));
    EXPECT_EQ(Heap->getHeader(*B), nullptr);
  }
}

TEST(RefHeapTest, BlockKeepsGeneration) {
  // Test the generation of a block that gets slots of another size.
  //
  //   1.  It goes on from the last slot of the old size.
  //   2.  A large slot takes the generation of its first block, also after the
  //       last one.

  // It goes on from the last slot of the old size.
  for (const HeapMode Mode : supportedModes()) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(
        Mode, RefHeap::Limits{2 * RefHeap::kBlockSize, RefHeap::kBlockSize});
    ASSERT_TRUE(Heap) << "heap creation failed";
    std::vector<uint64_t> Offs;
    while (const auto Off = Heap->allocate(HeapKind::Struct, 64)) {
      Offs.push_back(*Off);
    }
    ASSERT_EQ(Offs.size(), RefHeap::kBlockSize / 64);
    for (const uint64_t Off : Offs) {
      Heap->sweepFree(slotOf(Off));
    }
    Heap->finishSweep();
    const auto Next = Heap->allocate(HeapKind::Struct, 1024);
    ASSERT_TRUE(Next);
    EXPECT_EQ(slotOf(*Next), slotOf(Offs.front()));
    EXPECT_GT(RefHeap::getGeneration(*Next),
              RefHeap::getGeneration(Offs.back()));
    for (const uint64_t Off : Offs) {
      ASSERT_EQ(Heap->getHeader(Off), nullptr) << Off;
    }
  }

  // A large slot takes the generation of its first block, also after the last
  // one.
  for (const HeapMode Mode : supportedModes()) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(
        Mode, RefHeap::Limits{4 * RefHeap::kBlockSize, RefHeap::kBlockSize});
    ASSERT_TRUE(Heap) << "heap creation failed";
    const auto Set = [&](uint32_t Block, uint32_t Generation) {
      Runtime::RefHeapTestAccess::setGeneration(
          *Heap, Block * RefHeap::kBlockSize, Generation);
    };
    Set(1, UINT32_MAX - 1);
    Set(2, 7);
    for (const uint32_t Generation : {UINT32_MAX, 1U, 2U}) {
      const auto Off = Heap->allocate(HeapKind::Array, 3 * RefHeap::kBlockSize);
      ASSERT_TRUE(Off);
      EXPECT_EQ(*Off, RefHeap::makeWord(RefHeap::kBlockSize, Generation));
      EXPECT_NE(Heap->getHeader(*Off), nullptr);
      Heap->free(*Off);
      EXPECT_EQ(Heap->getHeader(*Off), nullptr);
    }
    // The other blocks keep their own generation.
    const auto First = Heap->allocate(HeapKind::Struct, RefHeap::kBlockSize);
    const auto Second = Heap->allocate(HeapKind::Struct, RefHeap::kBlockSize);
    ASSERT_TRUE(First);
    ASSERT_TRUE(Second);
    EXPECT_EQ(*First, RefHeap::makeWord(RefHeap::kBlockSize, 3U));
    EXPECT_EQ(*Second, RefHeap::makeWord(2 * RefHeap::kBlockSize, 8U));
  }
}

TEST(RefHeapTest, NoAllocationNeeded) {
  // Test the heap operations that must not allocate.
  //
  //   1.  A data slot in a partly used block needs no allocation.
  //   2.  A free in a partly used block needs no allocation.
  //   3.  The reuse of a freed data slot needs no allocation.
  //   4.  A free next to a free run needs no allocation.
  //   5.  The free of object slots needs no allocation.

  const std::vector<HeapMode> Modes = supportedModes();
  if (Modes.empty()) {
    GTEST_SKIP() << "this host supports no heap address mode";
  }

  if (!newReachesLibrary()) {
    GTEST_SKIP() << "the replaced operator new does not reach the library";
  }

  // A data slot in a partly used block needs no allocation.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode, RefHeap::Limits{8 * 65536, 65536});
    ASSERT_TRUE(Heap) << "heap creation failed";
    auto A = Heap->allocate(HeapKind::Struct, 64);
    ASSERT_TRUE(A);
    const uint64_t Before = NewCount;
    AllowedNews = 0;
    auto B = Heap->allocate(HeapKind::Struct, 64);
    AllowedNews = -1;
    EXPECT_EQ(NewCount, Before);
    ASSERT_TRUE(B);
    EXPECT_EQ(slotOf(*B) >> 16, slotOf(*A) >> 16);
  }

  // A free in a partly used block needs no allocation.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode, RefHeap::Limits{8 * 65536, 65536});
    ASSERT_TRUE(Heap) << "heap creation failed";
    auto A = Heap->allocate(HeapKind::Struct, 64);
    auto B = Heap->allocate(HeapKind::Struct, 64);
    auto C = Heap->allocate(HeapKind::Struct, 1024);
    ASSERT_TRUE(A);
    ASSERT_TRUE(B);
    ASSERT_TRUE(C);
    const uint64_t Before = NewCount;
    AllowedNews = 0;
    Heap->free(*A);
    AllowedNews = -1;
    EXPECT_EQ(NewCount, Before);
    EXPECT_EQ(Heap->getHeader(*A), nullptr);
    auto Again = Heap->allocate(HeapKind::Struct, 64);
    ASSERT_TRUE(Again);
    EXPECT_EQ(slotOf(*Again), slotOf(*A));
  }

  // The reuse of a freed data slot needs no allocation.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    for (const uint64_t Size : {UINT64_C(64), UINT64_C(2) * 65536}) {
      auto Heap = makeHeap(Mode, RefHeap::Limits{8 * 65536, 65536});
      ASSERT_TRUE(Heap) << "heap creation failed";
      auto First = Heap->allocate(HeapKind::Array, Size);
      ASSERT_TRUE(First) << Size;
      Heap->free(*First);
      const uint64_t Before = NewCount;
      AllowedNews = 0;
      auto Again = Heap->allocate(HeapKind::Array, Size);
      AllowedNews = -1;
      EXPECT_EQ(NewCount, Before) << Size;
      ASSERT_TRUE(Again) << Size;
      EXPECT_EQ(slotOf(*Again), slotOf(*First)) << Size;
    }
  }

  // A free next to a free run needs no allocation.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode, RefHeap::Limits{17 * 65536, 65536});
    ASSERT_TRUE(Heap) << "heap creation failed";
    auto A = Heap->allocate(HeapKind::Array, 2 * 65536);
    auto B = Heap->allocate(HeapKind::Array, 2 * 65536);
    auto C = Heap->allocate(HeapKind::Array, 2 * 65536);
    ASSERT_TRUE(A);
    ASSERT_TRUE(B);
    ASSERT_TRUE(C);
    Heap->free(*A);
    const uint64_t Before = NewCount;
    AllowedNews = 0;
    Heap->free(*B);
    AllowedNews = -1;
    EXPECT_EQ(NewCount, Before);
    EXPECT_EQ(Heap->getHeader(*B), nullptr);
    auto Joined = Heap->allocate(HeapKind::Array, 4 * 65536);
    ASSERT_TRUE(Joined);
    EXPECT_EQ(slotOf(*Joined), slotOf(*A));
  }

  // The free of object slots needs no allocation.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode, RefHeap::Limits{4 * 65536, 65536});
    ASSERT_TRUE(Heap) << "heap creation failed";
    std::vector<uint64_t> Offs;
    Offs.reserve(65536 / RefHeap::getSlotSize(HeapKind::Function));
    while (auto Off = Heap->allocate(HeapKind::Function, 64)) {
      Offs.push_back(*Off);
    }
    ASSERT_FALSE(Offs.empty());
    AllowedNews = 0;
    for (const auto Off : Offs) {
      Heap->free(Off);
    }
    AllowedNews = -1;
    for (size_t I = 0; I < Offs.size(); ++I) {
      ASSERT_TRUE(Heap->allocate(HeapKind::Function, 64)) << I;
    }
    EXPECT_FALSE(Heap->allocate(HeapKind::Function, 64));
  }
}

TEST(RefHeapTest, AllocationFailure) {
  // Test the heap operations whose allocations fail.
  //
  //   1.  The heap creation reports RefHeapFull.
  //   2.  A failed allocation or free keeps the blocks.
  //   3.  A free without memory gives its blocks back.

  const std::vector<HeapMode> Modes = supportedModes();
  if (Modes.empty()) {
    GTEST_SKIP() << "this host supports no heap address mode";
  }

  if (!newReachesLibrary()) {
    GTEST_SKIP() << "the replaced operator new does not reach the library";
  }

  // The heap creation reports RefHeapFull.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    RefHeap::Limits L{4 * 65536, UINT64_C(1) << 30};
    L.Mode = Mode;

    const uint64_t Before = NewCount;
    ASSERT_TRUE(RefHeap::create(L)) << "heap creation failed";
    const uint64_t Needed = NewCount - Before;
    ASSERT_GT(Needed, 0U);
    ASSERT_LT(Needed, 4096U);

    for (uint64_t N = 0; N <= Needed; ++N) {
      AllowedNews = static_cast<int>(N);
      auto Res = RefHeap::create(L);
      AllowedNews = -1;
      if (N < Needed) {
        ASSERT_FALSE(Res) << N << " of " << Needed << " allocations";
        EXPECT_EQ(Res.error(), ErrCode::Value::RefHeapFull) << N;
      } else {
        EXPECT_TRUE(Res) << Needed << " allocations";
      }
    }
  }

  // A failed allocation or free keeps the blocks.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode, RefHeap::Limits{4 * 65536, UINT64_C(1) << 30});
    ASSERT_TRUE(Heap) << "heap creation failed";
    AllowedNews = 0;
    auto First = Heap->allocate(HeapKind::Array, 2 * 65536);
    AllowedNews = -1;
    ASSERT_FALSE(First);
    EXPECT_EQ(First.error(), ErrCode::Value::RefHeapFull);

    for (int N = 1; N < 16; ++N) {
      std::vector<uint64_t> Offs;
      Offs.reserve(4);
      AllowedNews = N;
      for (const uint64_t Size :
           {UINT64_C(40), UINT64_C(2) * 65536, UINT64_C(64), UINT64_C(1000)}) {
        if (auto Off = Heap->allocate(HeapKind::Struct, Size)) {
          Offs.push_back(*Off);
        }
      }
      AllowedNews = -1;
      for (const auto Off : Offs) {
        Heap->free(Off);
      }
    }
    auto All = Heap->allocate(HeapKind::Array, 3 * 65536);
    ASSERT_TRUE(All);
    Heap->free(*All);

    auto Fresh = makeHeap(Mode, RefHeap::Limits{4 * 65536, UINT64_C(1) << 30});
    ASSERT_TRUE(Fresh) << "heap creation failed";
    auto Large = Fresh->allocate(HeapKind::Array, 2 * 65536);
    ASSERT_TRUE(Large);
    AllowedNews = 0;
    Fresh->free(*Large);
    AllowedNews = -1;
    EXPECT_EQ(Fresh->getHeader(*Large), nullptr);
    EXPECT_FALSE(dataSpan(*Fresh, *Large, 0, 32));
    auto Again = Fresh->allocate(HeapKind::Array, 2 * 65536);
    ASSERT_TRUE(Again);
    EXPECT_EQ(slotOf(*Again), slotOf(*Large));
    auto Small = Fresh->allocate(HeapKind::Struct, 64);
    ASSERT_TRUE(Small);
    AllowedNews = 0;
    Fresh->free(*Small);
    AllowedNews = -1;
    EXPECT_EQ(Fresh->getHeader(*Small), nullptr);
    auto Block = Fresh->allocate(HeapKind::Array, 65536);
    ASSERT_TRUE(Block);
    EXPECT_EQ(slotOf(*Block), slotOf(*Small));
  }

  // A free without memory gives its blocks back.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode, RefHeap::Limits{17 * 65536, 65536});
    ASSERT_TRUE(Heap) << "heap creation failed";
    std::vector<uint64_t> Offs;
    Offs.reserve(8);
    while (auto Off = Heap->allocate(HeapKind::Array, 2 * 65536)) {
      Offs.push_back(*Off);
    }
    ASSERT_GE(Offs.size(), 4U);
    size_t Freed = 0;
    AllowedNews = 0;
    for (size_t I = 0; I < Offs.size(); I += 2) {
      Heap->free(Offs[I]);
      ++Freed;
    }
    AllowedNews = -1;
    for (size_t I = 0; I < Offs.size(); I += 2) {
      EXPECT_EQ(Heap->getHeader(Offs[I]), nullptr) << I;
    }
    size_t Reused = 0;
    while (Heap->allocate(HeapKind::Array, 2 * 65536)) {
      ++Reused;
    }
    EXPECT_EQ(Reused, Freed);
  }
}

TEST(RefHeapTest, DecommittedPages) {
  // Test the reuse of decommitted pages.
  //
  //   1.  Decommitted data waits for a sweep that recommits it.

  const std::vector<HeapMode> Modes = supportedModes();
  if (Modes.empty()) {
    GTEST_SKIP() << "this host supports no heap address mode";
  }

  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    FailingPageSize = 0;
    RecommitCalls = 0;
    constexpr uint64_t SmallSize = 200000;
    constexpr uint64_t BigSize = 600000;
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    Runtime::RefHeapTestAccess::setPageOps(*Heap, {&fakeReset, &fakeRecommit});
    auto Small = Heap->allocate(HeapKind::Array, SmallSize);
    ASSERT_TRUE(Small);
    auto Big = Heap->allocate(HeapKind::Array, BigSize);
    ASSERT_TRUE(Big);
    for (const auto &[Off, Size] :
         {std::pair{*Small, SmallSize}, std::pair{*Big, BigSize}}) {
      auto *Bytes =
          dataSpan(*Heap, Off, sizeof(HeapHeader), Size - sizeof(HeapHeader));
      ASSERT_NE(Bytes, nullptr);
      std::memset(Bytes, 0xab, Size - sizeof(HeapHeader));
    }

    FailingPageSize = 0;
    Heap->free(*Small);
    Heap->free(*Big);
    auto Other = Heap->allocate(HeapKind::Array, SmallSize);
    ASSERT_TRUE(Other);
    EXPECT_NE(slotOf(*Other), slotOf(*Small));
    EXPECT_NE(slotOf(*Other), slotOf(*Big));

    FailingPageSize = BigSize;
    Heap->finishSweep();
    auto Reused = Heap->allocate(HeapKind::Array, SmallSize);
    ASSERT_TRUE(Reused);
    EXPECT_EQ(slotOf(*Reused), slotOf(*Small));
    auto *Bytes = dataSpan(*Heap, *Reused, sizeof(HeapHeader),
                           SmallSize - sizeof(HeapHeader));
    ASSERT_NE(Bytes, nullptr);
    EXPECT_TRUE(std::all_of(Bytes, Bytes + SmallSize - sizeof(HeapHeader),
                            [](uint8_t Byte) { return Byte == 0; }));

    FailingPageSize = UINT64_MAX;
    Heap->finishSweep();
    auto BigReused = Heap->allocate(HeapKind::Array, BigSize);
    ASSERT_TRUE(BigReused);
    EXPECT_EQ(slotOf(*BigReused), slotOf(*Big));
    Bytes = dataSpan(*Heap, *BigReused, sizeof(HeapHeader),
                     BigSize - sizeof(HeapHeader));
    ASSERT_NE(Bytes, nullptr);
    EXPECT_TRUE(std::all_of(Bytes, Bytes + BigSize - sizeof(HeapHeader),
                            [](uint8_t Byte) { return Byte == 0; }));
  }
}

using BlockState = Runtime::RefHeapTestAccess::BlockState;
using Runtime::AllocFailure;

/// Field bytes of a data slot that takes `Size` bytes with its header.
constexpr uint64_t fieldBytes(uint64_t Size) noexcept {
  return Size - sizeof(HeapHeader);
}

/// Limits of a heap with `Count` usable data blocks.
RefHeap::Limits blockLimits(uint64_t Count) noexcept {
  return RefHeap::Limits{(Count + 1) * RefHeap::kBlockSize,
                         RefHeap::kBlockSize};
}

BlockState blockState(const RefHeap &Heap, uint64_t Off) noexcept {
  return Runtime::RefHeapTestAccess::getState(Heap, Off);
}

/// Fill all bytes after the header of a reserved slot.
void dirtySlot(const RefHeap::DataReservation &Slot) {
  const auto View = Slot.getDataView();
  std::memset(View.Slot + sizeof(HeapHeader), 0xAB,
              View.Size - sizeof(HeapHeader));
}

bool fieldsAreZero(const RefHeap::DataReservation &Slot) {
  const auto View = Slot.getDataView();
  return std::all_of(View.Slot + sizeof(HeapHeader), View.Slot + View.Size,
                     [](uint8_t Byte) { return Byte == 0; });
}

TEST(RefHeapTest, ReservationIsInvisible) {
  // Test the lookups of a reserved slot.
  //
  //   1.  No lookup finds a reserved data slot, and all find it once committed.
  //   2.  No lookup finds a reserved object slot until its commit.
  //   3.  A rolled back object slot serves the next reservation.
  //   4.  A failed constructor rolls its object slot back.

  // No lookup finds a reserved data slot, and all find it once committed.
  for (const HeapMode Mode : supportedModes()) {
    SCOPED_TRACE(modeName(Mode));
    for (const uint64_t Size : {UINT64_C(64), UINT64_C(200000)}) {
      SCOPED_TRACE(Size);
      auto Heap = makeHeap(Mode);
      ASSERT_TRUE(Heap) << "heap creation failed";
      auto Slot = Heap->reserveData(HeapKind::Array, 7U, 3U, fieldBytes(Size));
      ASSERT_TRUE(Slot);
      const uint64_t Off = Slot->getOffset();
      uint8_t *const Fields = Slot->getDataView().Slot + sizeof(HeapHeader);
      EXPECT_TRUE(RefHeap::isDataOffset(Off));
      EXPECT_TRUE(fieldsAreZero(*Slot));
      EXPECT_FALSE(Heap->isLiveObject(Off));
      EXPECT_EQ(Heap->getHeader(Off), nullptr);
      EXPECT_FALSE(Heap->getDataView(Off, HeapKind::Array));
      EXPECT_EQ(Heap->getOffset(Fields), 0U);
      Heap->free(Off);
      dirtySlot(*Slot);

      Heap->commitData(std::move(*Slot));
      EXPECT_TRUE(Heap->isLiveObject(Off));
      EXPECT_FALSE(Heap->isLiveObject(Off + 16));
      EXPECT_FALSE(Heap->isLiveObject(Off | RefHeap::kTagI31));
      EXPECT_FALSE(Heap->isLiveObject(Off | RefHeap::kTagObject));
      EXPECT_FALSE(Heap->isLiveObject(0));
      EXPECT_EQ(Heap->getOffset(Fields), Off);
      const auto *Header = Heap->getHeader(Off);
      ASSERT_NE(Header, nullptr);
      EXPECT_EQ(Header->Kind, HeapKind::Array);
      EXPECT_EQ(Header->Generation.load(), RefHeap::getGeneration(Off));
      EXPECT_EQ(Header->State.load(), 0U);
      EXPECT_EQ(Header->SelfOffset, slotOf(Off));
      EXPECT_EQ(Header->TypeId, 7U);
      EXPECT_EQ(Header->Length, 3U);
      EXPECT_EQ(loadData<uint8_t>(*Heap, Off, sizeof(HeapHeader)), 0xABU);
      EXPECT_EQ(loadData<uint8_t>(*Heap, Off, static_cast<uint32_t>(Size) - 1),
                0xABU);
    }
  }

  // No lookup finds a reserved object slot until its commit.
  {
    auto *Heap = RefHeap::getGlobal();
    ASSERT_NE(Heap, nullptr);
    auto Slot = Heap->reserveObject(HeapKind::Function);
    ASSERT_TRUE(Slot);
    const uint64_t Off = Slot->getOffset();
    uint8_t *const Obj = Slot->getDataView().Slot + sizeof(HeapHeader);
    const auto Ref = RefVariant::makeFunc(Off);
    EXPECT_EQ(Ref.getFuncInst(), nullptr);
    EXPECT_EQ(Heap->getHeader(Off), nullptr);
    EXPECT_EQ(Heap->getOffset(Obj), 0U);
    EXPECT_FALSE(Heap->isLiveObject(Off));
    Heap->free(Off);
    auto Other = Heap->reserveObject(HeapKind::Function);
    ASSERT_TRUE(Other);
    EXPECT_NE(slotOf(Other->getOffset()), slotOf(Off));

    Heap->commitObject(std::move(*Slot));
    EXPECT_EQ(static_cast<const void *>(Ref.getFuncInst()), Obj);
    ASSERT_NE(Heap->getHeader(Off), nullptr);
    EXPECT_EQ(Heap->getHeader(Off)->Kind, HeapKind::Function);
    EXPECT_EQ(Heap->getHeader(Off)->State.load(), 0U);
    EXPECT_EQ(Heap->getOffset(Obj), Off);
    EXPECT_FALSE(Heap->isLiveObject(Off));
    Heap->free(Off);
    EXPECT_EQ(Ref.getFuncInst(), nullptr);
  }

  // A rolled back object slot serves the next reservation.
  for (const HeapMode Mode : supportedModes()) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    uint64_t Off = 0;
    {
      auto Slot = Heap->reserveObject(HeapKind::Exception);
      ASSERT_TRUE(Slot);
      Off = Slot->getOffset();
      const auto View = Slot->getDataView();
      std::memset(View.Slot + sizeof(HeapHeader), 0xAB,
                  View.Size - sizeof(HeapHeader));
    }
    EXPECT_EQ(Heap->getHeader(Off), nullptr);
    auto Again = Heap->reserveObject(HeapKind::Exception);
    ASSERT_TRUE(Again);
    EXPECT_EQ(slotOf(Again->getOffset()), slotOf(Off));
    const auto View = Again->getDataView();
    EXPECT_TRUE(std::all_of(View.Slot + sizeof(HeapHeader),
                            View.Slot + View.Size,
                            [](uint8_t Byte) { return Byte == 0; }));
  }

  // A failed constructor rolls its object slot back.
  for (const HeapMode Mode : supportedModes()) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    uint64_t Off = 0;
    auto Failed = Heap->makeUnique<Throwing>(Off);
    ASSERT_FALSE(Failed);
    EXPECT_EQ(Failed.error(), ErrCode::Value::AllocationFailed);
    EXPECT_NE(Off, 0U);
    EXPECT_EQ(Heap->getHeader(Off), nullptr);
    auto Next = Heap->allocate(HeapKind::Function, 64);
    ASSERT_TRUE(Next);
    EXPECT_EQ(slotOf(*Next), slotOf(Off));
  }
}

TEST(RefHeapTest, RollbackUsesGeneration) {
  // Test the words of a slot that is reserved again after a rollback.
  const auto Test = [](RefHeap &Heap, auto &&Reserve, auto &&Commit) {
    uint64_t First = 0;
    {
      const auto Slot = Reserve();
      ASSERT_TRUE(Slot);
      First = Slot->getOffset();
      EXPECT_EQ(Heap.getHeader(First), nullptr);
    }
    EXPECT_EQ(Heap.getHeader(First), nullptr);
    auto Slot = Reserve();
    ASSERT_TRUE(Slot);
    const uint64_t Second = Slot->getOffset();
    EXPECT_EQ(slotOf(Second), slotOf(First));
    EXPECT_NE(Second, First);
    EXPECT_EQ(Heap.getHeader(First), nullptr);
    EXPECT_EQ(Heap.getHeader(Second), nullptr);
    Commit(std::move(*Slot));
    EXPECT_EQ(Heap.getHeader(First), nullptr);
    EXPECT_NE(Heap.getHeader(Second), nullptr);
  };
  for (const HeapMode Mode : supportedModes()) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    // Another slot keeps the block of the struct in use.
    ASSERT_TRUE(Heap->allocate(HeapKind::Struct, 64));
    Test(
        *Heap, [&] { return Heap->reserveData(HeapKind::Struct, 1, 0, 16); },
        [&](RefHeap::DataReservation &&Slot) {
          Heap->commitData(std::move(Slot));
        });
    Test(
        *Heap, [&] { return Heap->reserveObject(HeapKind::Function); },
        [&](RefHeap::ObjectReservation &&Slot) {
          Heap->commitObject(std::move(Slot));
        });
  }
}

TEST(RefHeapTest, LastRollbackRetiresSlot) {
  // Test the rollback of an object slot with its last generation.
  for (const HeapMode Mode : supportedModes()) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    const auto First = Heap->allocate(HeapKind::Function, 64);
    ASSERT_TRUE(First);
    Heap->free(*First);
    Runtime::RefHeapTestAccess::setGeneration(*Heap, *First, UINT32_MAX - 1);
    {
      const auto Last = Heap->reserveObject(HeapKind::Function);
      ASSERT_TRUE(Last);
      EXPECT_EQ(Last->getOffset(),
                RefHeap::makeWord(slotOf(*First), UINT32_MAX));
    }
    std::vector<RefHeap::ObjectReservation> Held;
    for (int I = 0; I < 4; ++I) {
      auto Next = Heap->reserveObject(HeapKind::Function);
      ASSERT_TRUE(Next);
      EXPECT_NE(slotOf(Next->getOffset()), slotOf(*First));
      Held.push_back(std::move(*Next));
    }
  }
}

TEST(RefHeapTest, BlockStates) {
  // Test the states of a block of small slots.
  //
  //   1.  Each reservation, commit, rollback, and free sets the state.
  //   2.  A moved reservation rolls back once.

  // Each reservation, commit, rollback, and free sets the state.
  for (const HeapMode Mode : supportedModes()) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode, blockLimits(1));
    ASSERT_TRUE(Heap) << "heap creation failed";
    constexpr uint64_t Bytes = fieldBytes(RefHeap::kBlockSize / 2);
    auto Reserve = [&] {
      return Heap->reserveData(HeapKind::Struct, 0, 0, Bytes);
    };
    auto A = Reserve();
    ASSERT_TRUE(A);
    const uint64_t OffA = A->getOffset();
    EXPECT_EQ(blockState(*Heap, OffA), BlockState::Partial);
    auto B = Reserve();
    ASSERT_TRUE(B);
    const uint64_t OffB = B->getOffset();
    EXPECT_EQ(blockState(*Heap, OffA), BlockState::ReservedFull);
    EXPECT_FALSE(Reserve());
    Heap->commitData(std::move(*A));
    EXPECT_EQ(blockState(*Heap, OffA), BlockState::ReservedFull);
    Heap->commitData(std::move(*B));
    EXPECT_EQ(blockState(*Heap, OffA), BlockState::Full);

    Heap->sweepFree(slotOf(OffA));
    EXPECT_EQ(blockState(*Heap, OffA), BlockState::Partial);
    {
      auto C = Reserve();
      ASSERT_TRUE(C);
      EXPECT_EQ(slotOf(C->getOffset()), slotOf(OffA));
      EXPECT_EQ(blockState(*Heap, OffA), BlockState::ReservedFull);
    }
    EXPECT_EQ(blockState(*Heap, OffA), BlockState::Partial);
    {
      auto C = Reserve();
      ASSERT_TRUE(C);
      Heap->sweepFree(slotOf(OffB));
      EXPECT_EQ(blockState(*Heap, OffA), BlockState::Partial);
    }
    EXPECT_EQ(blockState(*Heap, OffA), BlockState::Returned);
    EXPECT_FALSE(Reserve());
    Heap->finishSweep();
    EXPECT_EQ(blockState(*Heap, OffA), BlockState::Free);
    EXPECT_TRUE(Reserve());
  }

  // A moved reservation rolls back once.
  for (const HeapMode Mode : supportedModes()) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode, blockLimits(1));
    ASSERT_TRUE(Heap) << "heap creation failed";
    auto A = Heap->reserveData(HeapKind::Struct, 0, 0, 16);
    auto B = Heap->reserveData(HeapKind::Struct, 0, 0, 16);
    ASSERT_TRUE(A);
    ASSERT_TRUE(B);
    const uint64_t OffA = A->getOffset();
    const uint64_t OffB = B->getOffset();
    *A = std::move(*B);
    EXPECT_EQ(A->getOffset(), OffB);
    EXPECT_EQ(blockState(*Heap, OffB), BlockState::Partial);
    auto C = Heap->reserveData(HeapKind::Struct, 0, 0, 16);
    ASSERT_TRUE(C);
    EXPECT_EQ(slotOf(C->getOffset()), slotOf(OffA));
    Heap->commitData(std::move(*A));
    EXPECT_TRUE(Heap->isLiveObject(OffB));
  }
}

TEST(RefHeapTest, RollbackOfFullBlocks) {
  // Test the rollback of reservations that fill their blocks.
  //
  //   1.  The rollback needs no memory, and the next sweep frees the blocks.

  for (const HeapMode Mode : supportedModes()) {
    SCOPED_TRACE(modeName(Mode));
    constexpr uint32_t Blocks = 3;
    constexpr uint32_t Slots = Blocks * RefHeap::kBlockSize / 64;
    auto Heap = makeHeap(Mode, blockLimits(Blocks));
    ASSERT_TRUE(Heap) << "heap creation failed";
    std::vector<RefHeap::DataReservation> Held;
    Held.reserve(Slots);
    for (uint32_t I = 0; I < Slots; ++I) {
      auto Slot = Heap->reserveData(HeapKind::Struct, 1, 0, fieldBytes(64));
      ASSERT_TRUE(Slot) << I;
      dirtySlot(*Slot);
      Held.push_back(std::move(*Slot));
    }
    for (uint32_t B = 1; B <= Blocks; ++B) {
      EXPECT_EQ(blockState(*Heap, B * RefHeap::kBlockSize),
                BlockState::ReservedFull);
    }
    const uint64_t Before = NewCount;
    AllowedNews = 0;
    Held.clear();
    AllowedNews = -1;
    EXPECT_EQ(NewCount, Before);
    for (uint32_t B = 1; B <= Blocks; ++B) {
      const uint32_t Off = B * RefHeap::kBlockSize;
      EXPECT_EQ(blockState(*Heap, Off), BlockState::Returned);
      EXPECT_EQ(Runtime::RefHeapTestAccess::getSlotSize(*Heap, Off), 64U);
    }
    auto Early = Heap->reserveData(HeapKind::Struct, 1, 0, fieldBytes(128));
    ASSERT_FALSE(Early);
    EXPECT_EQ(Early.error(), AllocFailure::Capacity);

    Heap->finishSweep();
    auto All = Heap->reserveData(HeapKind::Array, 1, 0,
                                 fieldBytes(Blocks * RefHeap::kBlockSize));
    ASSERT_TRUE(All);
    EXPECT_TRUE(fieldsAreZero(*All));
  }
}

TEST(RefHeapTest, RollbackOfLargeSlot) {
  // Test the rollback of a large reservation.
  //
  //   1.  The next sweep gives the blocks back, and they read as zeros.

  for (const HeapMode Mode : supportedModes()) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode, blockLimits(3));
    ASSERT_TRUE(Heap) << "heap creation failed";
    constexpr uint64_t Bytes = fieldBytes(3 * RefHeap::kBlockSize);
    uint64_t Off = 0;
    {
      auto Slot = Heap->reserveData(HeapKind::Array, 1, 0, Bytes);
      ASSERT_TRUE(Slot);
      Off = Slot->getOffset();
      dirtySlot(*Slot);
      EXPECT_EQ(blockState(*Heap, Off), BlockState::Large);
    }
    EXPECT_EQ(Heap->getHeader(Off), nullptr);
    EXPECT_EQ(blockState(*Heap, Off), BlockState::Returned);
    auto Early = Heap->reserveData(HeapKind::Array, 1, 0, Bytes);
    ASSERT_FALSE(Early);
    EXPECT_EQ(Early.error(), AllocFailure::Capacity);

    Heap->finishSweep();
    auto Again = Heap->reserveData(HeapKind::Array, 1, 0, Bytes);
    ASSERT_TRUE(Again);
    EXPECT_EQ(slotOf(Again->getOffset()), slotOf(Off));
    EXPECT_TRUE(fieldsAreZero(*Again));
  }
}

TEST(RefHeapTest, ReservedSlotIsNotReused) {
  // Test two reservations in one block.
  //
  //   1.  A third reservation takes neither slot.
  //   2.  The commit of one slot and the rollback of the other are separate.

  for (const HeapMode Mode : supportedModes()) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    auto First = Heap->reserveData(HeapKind::Struct, 1, 0, 16);
    auto Second = Heap->reserveData(HeapKind::Struct, 1, 0, 16);
    ASSERT_TRUE(First);
    ASSERT_TRUE(Second);
    const uint64_t Kept = First->getOffset();
    const uint64_t Dropped = Second->getOffset();
    auto Third = Heap->reserveData(HeapKind::Struct, 1, 0, 16);
    ASSERT_TRUE(Third);
    EXPECT_NE(slotOf(Third->getOffset()), slotOf(Kept));
    EXPECT_NE(slotOf(Third->getOffset()), slotOf(Dropped));
    Heap->commitData(std::move(*First));
    {
      auto Gone = std::move(*Second);
    }
    EXPECT_TRUE(Heap->isLiveObject(Kept));
    EXPECT_FALSE(Heap->isLiveObject(Dropped));
    auto Fourth = Heap->reserveData(HeapKind::Struct, 1, 0, 16);
    ASSERT_TRUE(Fourth);
    EXPECT_EQ(slotOf(Fourth->getOffset()), slotOf(Dropped));
  }
}

TEST(RefHeapTest, BlockChangesSizeClass) {
  // Test a freed block that comes back with another size class.
  //
  //   1.  The slots of the old class are gone, and the new slots are zero.

  for (const HeapMode Mode : supportedModes()) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode, blockLimits(1));
    ASSERT_TRUE(Heap) << "heap creation failed";
    std::vector<uint64_t> Offs;
    while (auto Slot =
               Heap->reserveData(HeapKind::Struct, 1, 0, fieldBytes(64))) {
      Offs.push_back(Slot->getOffset());
      dirtySlot(*Slot);
      Heap->commitData(std::move(*Slot));
    }
    ASSERT_EQ(Offs.size(), RefHeap::kBlockSize / 64);
    for (const uint64_t Off : Offs) {
      Heap->sweepFree(slotOf(Off));
    }
    EXPECT_FALSE(Heap->reserveData(HeapKind::Struct, 1, 0, fieldBytes(4096)));
    Heap->finishSweep();
    for (uint32_t I = 0; I < RefHeap::kBlockSize / 4096; ++I) {
      auto Slot = Heap->reserveData(HeapKind::Struct, 1, 0, fieldBytes(4096));
      ASSERT_TRUE(Slot) << I;
      EXPECT_TRUE(fieldsAreZero(*Slot));
      Heap->commitData(std::move(*Slot));
    }
    for (const uint64_t Off : Offs) {
      EXPECT_FALSE(Heap->isLiveObject(Off)) << Off;
    }
  }
}

TEST(RefHeapTest, BlockJoinsLargeSlot) {
  // Test blocks of small slots that become part of a large slot.
  //
  //   1.  Only the start of the large slot is live.

  for (const HeapMode Mode : supportedModes()) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode, blockLimits(3));
    ASSERT_TRUE(Heap) << "heap creation failed";
    std::vector<uint64_t> Offs;
    for (const uint64_t Size : {UINT64_C(64), UINT64_C(1024), UINT64_C(128)}) {
      auto Slot = Heap->reserveData(HeapKind::Struct, 1, 0, fieldBytes(Size));
      ASSERT_TRUE(Slot);
      Offs.push_back(Slot->getOffset());
      Heap->commitData(std::move(*Slot));
    }
    for (const uint64_t Off : Offs) {
      Heap->sweepFree(slotOf(Off));
    }
    Heap->finishSweep();
    auto Large = Heap->reserveData(HeapKind::Array, 1, 0,
                                   fieldBytes(3 * RefHeap::kBlockSize));
    ASSERT_TRUE(Large);
    const uint64_t LargeOff = Large->getOffset();
    EXPECT_EQ(slotOf(LargeOff), slotOf(Offs[0]));
    dirtySlot(*Large);
    Heap->commitData(std::move(*Large));
    EXPECT_TRUE(Heap->isLiveObject(LargeOff));
    for (const uint64_t Off : Offs) {
      EXPECT_FALSE(Heap->isLiveObject(Off)) << Off;
      const auto Same =
          RefHeap::makeWord(slotOf(Off), RefHeap::getGeneration(LargeOff));
      EXPECT_EQ(Heap->isLiveObject(Same), Same == LargeOff) << Off;
    }
  }
}

TEST(RefHeapTest, LargeSlotPagesReset) {
  // Test a large slot whose pages are reset.
  //
  //   1.  A sweep free clears the pages, and the blocks serve the next slot.

  for (const HeapMode Mode : supportedModes()) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode, blockLimits(3));
    ASSERT_TRUE(Heap) << "heap creation failed";
    constexpr uint64_t Bytes = fieldBytes(3 * RefHeap::kBlockSize);
    auto Slot = Heap->reserveData(HeapKind::Array, 1, 2, Bytes);
    ASSERT_TRUE(Slot);
    const uint64_t Off = Slot->getOffset();
    const auto View = Slot->getDataView();
    dirtySlot(*Slot);
    Heap->commitData(std::move(*Slot));
    Heap->sweepFree(slotOf(Off));
    EXPECT_FALSE(Heap->isLiveObject(Off));
    EXPECT_TRUE(std::all_of(View.Slot, View.Slot + View.Size,
                            [](uint8_t Byte) { return Byte == 0; }));
    Heap->sweepFree(slotOf(Off));
    Heap->finishSweep();
    auto Again = Heap->reserveData(HeapKind::Array, 1, 2, Bytes);
    ASSERT_TRUE(Again);
    EXPECT_EQ(slotOf(Again->getOffset()), slotOf(Off));
  }
}

TEST(RefHeapTest, DecommittedSlotWaitsForSweep) {
  // Test a large slot whose reset leaves it without pages.
  //
  //   1.  The slot waits until a sweep commits its pages again.
  //   2.  A slot that still fails does not stop the walk to the next one.
  //   3.  The rollback of a reservation chains the slot too.

  // The slot waits until a sweep commits its pages again.
  for (const HeapMode Mode : supportedModes()) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode, blockLimits(3));
    ASSERT_TRUE(Heap) << "heap creation failed";
    Runtime::RefHeapTestAccess::setPageOps(*Heap, {&fakeReset, &fakeRecommit});
    constexpr uint64_t Bytes = fieldBytes(3 * RefHeap::kBlockSize);
    auto Slot = Heap->reserveData(HeapKind::Array, 1, 0, Bytes);
    ASSERT_TRUE(Slot);
    const uint64_t Off = Slot->getOffset();
    dirtySlot(*Slot);
    Heap->commitData(std::move(*Slot));

    FailingPageSize = 0;
    RecommitCalls = 0;
    Heap->sweepFree(slotOf(Off));
    EXPECT_FALSE(Heap->isLiveObject(Off));
    EXPECT_EQ(RecommitCalls, 0U);
    Heap->finishSweep();
    EXPECT_EQ(RecommitCalls, 1U);
    EXPECT_FALSE(Heap->reserveData(HeapKind::Array, 1, 0, Bytes));
    EXPECT_FALSE(Heap->reserveData(HeapKind::Struct, 1, 0, 16));
    EXPECT_EQ(RecommitCalls, 1U);

    FailingPageSize = UINT64_MAX;
    EXPECT_FALSE(Heap->reserveData(HeapKind::Array, 1, 0, Bytes));
    Heap->finishSweep();
    EXPECT_EQ(RecommitCalls, 2U);
    auto Again = Heap->reserveData(HeapKind::Array, 1, 0, Bytes);
    ASSERT_TRUE(Again);
    EXPECT_EQ(slotOf(Again->getOffset()), slotOf(Off));
    EXPECT_TRUE(fieldsAreZero(*Again));
  }

  // A slot that still fails does not stop the walk to the next one.
  for (const HeapMode Mode : supportedModes()) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode, blockLimits(9));
    ASSERT_TRUE(Heap) << "heap creation failed";
    Runtime::RefHeapTestAccess::setPageOps(*Heap, {&fakeReset, &fakeRecommit});
    std::vector<uint64_t> Offs;
    for (const uint32_t Count : {2U, 5U, 2U}) {
      auto Off = Heap->allocate(HeapKind::Array, Count * RefHeap::kBlockSize);
      ASSERT_TRUE(Off);
      Offs.push_back(*Off);
    }
    FailingPageSize = 0;
    for (const uint64_t Off : Offs) {
      Heap->sweepFree(slotOf(Off));
    }
    FailingPageSize = 5 * RefHeap::kBlockSize;
    Heap->finishSweep();
    const std::vector<std::pair<uint32_t, uint32_t>> Outer{{1, 2}, {8, 2}};
    EXPECT_EQ(Runtime::RefHeapTestAccess::getFreeRuns(*Heap), Outer);
    FailingPageSize = UINT64_MAX;
    Heap->finishSweep();
    const std::vector<std::pair<uint32_t, uint32_t>> All{{1, 9}};
    EXPECT_EQ(Runtime::RefHeapTestAccess::getFreeRuns(*Heap), All);
  }

  // The rollback of a reservation chains the slot too.
  for (const HeapMode Mode : supportedModes()) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode, blockLimits(3));
    ASSERT_TRUE(Heap) << "heap creation failed";
    Runtime::RefHeapTestAccess::setPageOps(*Heap, {&fakeReset, &fakeRecommit});
    constexpr uint64_t Bytes = fieldBytes(3 * RefHeap::kBlockSize);
    FailingPageSize = 0;
    ASSERT_TRUE(Heap->reserveData(HeapKind::Array, 1, 0, Bytes));
    Heap->finishSweep();
    EXPECT_FALSE(Heap->reserveData(HeapKind::Array, 1, 0, Bytes));
    FailingPageSize = UINT64_MAX;
    Heap->finishSweep();
    EXPECT_TRUE(Heap->reserveData(HeapKind::Array, 1, 0, Bytes));
  }
}

TEST(RefHeapTest, SweepFreeNeedsNoMemory) {
  // Test a sweep while every allocation fails.
  //
  //   1.  Each freed slot is reused by the next allocation of its class.

  if (!newReachesLibrary()) {
    GTEST_SKIP() << "the replaced operator new does not reach the library";
  }

  for (const HeapMode Mode : supportedModes()) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    constexpr uint64_t Sizes[] = {32, 64, 1024, 32768, 150000};
    std::vector<uint64_t> Freed;
    for (const uint64_t Size : Sizes) {
      auto Gone = Heap->allocate(HeapKind::Array, Size);
      auto Kept = Heap->allocate(HeapKind::Array, Size);
      ASSERT_TRUE(Gone);
      ASSERT_TRUE(Kept);
      Freed.push_back(*Gone);
    }
    const uint64_t Before = NewCount;
    AllowedNews = 0;
    for (const uint64_t Off : Freed) {
      Heap->sweepFree(slotOf(Off));
    }
    Heap->finishSweep();
    AllowedNews = -1;
    EXPECT_EQ(NewCount, Before);
    for (size_t I = 0; I < Freed.size(); ++I) {
      EXPECT_FALSE(Heap->isLiveObject(Freed[I])) << I;
      auto Again = Heap->allocate(HeapKind::Array, Sizes[I]);
      ASSERT_TRUE(Again) << I;
      EXPECT_EQ(slotOf(*Again), slotOf(Freed[I])) << I;
    }
  }
}

TEST(RefHeapTest, SweepKeepsReservedNeighbor) {
  // Test a sweep that frees all neighbors of a reserved slot.
  //
  //   1.  The block keeps its class, and the commit makes the slot live.
  //   2.  After a rollback, the next sweep resets the block.

  for (const HeapMode Mode : supportedModes()) {
    SCOPED_TRACE(modeName(Mode));
    for (const bool Commit : {true, false}) {
      SCOPED_TRACE(Commit ? "commit" : "rollback");
      auto Heap = makeHeap(Mode, blockLimits(1));
      ASSERT_TRUE(Heap) << "heap creation failed";
      std::vector<uint64_t> Neighbors;
      for (uint32_t I = 1; I < RefHeap::kBlockSize / 64; ++I) {
        auto Off = Heap->allocate(HeapKind::Struct, 64);
        ASSERT_TRUE(Off);
        Neighbors.push_back(*Off);
      }
      std::optional<RefHeap::DataReservation> Slot;
      {
        auto Res = Heap->reserveData(HeapKind::Struct, 5, 6, fieldBytes(64));
        ASSERT_TRUE(Res);
        Slot.emplace(std::move(*Res));
      }
      const uint64_t Off = Slot->getOffset();
      dirtySlot(*Slot);
      EXPECT_EQ(blockState(*Heap, Off), BlockState::ReservedFull);
      for (const uint64_t Neighbor : Neighbors) {
        Heap->sweepFree(slotOf(Neighbor));
      }
      Heap->finishSweep();
      EXPECT_EQ(blockState(*Heap, Off), BlockState::Partial);
      EXPECT_EQ(Runtime::RefHeapTestAccess::getSlotSize(*Heap, Off), 64U);
      EXPECT_FALSE(Heap->isLiveObject(Off));
      if (Commit) {
        Heap->commitData(std::move(*Slot));
        ASSERT_TRUE(Heap->isLiveObject(Off));
        EXPECT_EQ(Heap->getHeader(Off)->TypeId, 5U);
        EXPECT_EQ(Heap->getHeader(Off)->Length, 6U);
        EXPECT_EQ(loadData<uint8_t>(*Heap, Off, 63), 0xABU);
        EXPECT_EQ(blockState(*Heap, Off), BlockState::Partial);
      } else {
        Slot.reset();
        EXPECT_EQ(blockState(*Heap, Off), BlockState::Returned);
        EXPECT_EQ(Runtime::RefHeapTestAccess::getSlotSize(*Heap, Off), 64U);
        Heap->finishSweep();
        EXPECT_EQ(blockState(*Heap, Off), BlockState::Free);
        EXPECT_EQ(Runtime::RefHeapTestAccess::getSlotSize(*Heap, Off), 0U);
      }
    }
  }
}

TEST(RefHeapTest, LargeRollbacksKeepRunsUnique) {
  // Test many large rollbacks while every allocation fails.
  //
  //   1.  After the next sweep, each run is in the index exactly once.

  for (const HeapMode Mode : supportedModes()) {
    SCOPED_TRACE(modeName(Mode));
    constexpr uint32_t Rounds = 20;
    auto Heap = makeHeap(Mode, blockLimits(16 * 16 - 1));
    ASSERT_TRUE(Heap) << "heap creation failed";
    // Take all blocks once, so that they lie in one range of host memory.
    auto Whole =
        Heap->allocate(HeapKind::Array, UINT64_C(255) * RefHeap::kBlockSize);
    ASSERT_TRUE(Whole);
    Heap->free(*Whole);

    std::vector<RefHeap::DataReservation> Held;
    std::vector<uint64_t> Walls;
    std::vector<std::pair<uint32_t, uint32_t>> Expected;
    Held.reserve(2 * Rounds);
    uint32_t Next = 1;
    for (uint32_t I = 0; I < Rounds; ++I) {
      const uint32_t Counts[] = {2 + I % 3, 3};
      Expected.emplace_back(Next, Counts[0] + Counts[1]);
      for (const uint32_t Count : Counts) {
        auto Slot = Heap->reserveData(HeapKind::Array, 1, 0,
                                      fieldBytes(Count * RefHeap::kBlockSize));
        ASSERT_TRUE(Slot);
        ASSERT_EQ(slotOf(Slot->getOffset()), Next * RefHeap::kBlockSize);
        Next += Count;
        Held.push_back(std::move(*Slot));
      }
      auto Wall = Heap->allocate(HeapKind::Array, 2 * RefHeap::kBlockSize);
      ASSERT_TRUE(Wall);
      Walls.push_back(*Wall);
      Next += 2;
    }
    Expected.emplace_back(Next, 256 - Next);

    const uint64_t Before = NewCount;
    AllowedNews = 0;
    Held.clear();
    Heap->finishSweep();
    AllowedNews = -1;
    EXPECT_EQ(NewCount, Before);
    EXPECT_EQ(Runtime::RefHeapTestAccess::getFreeRuns(*Heap), Expected);
    Heap->finishSweep();
    EXPECT_EQ(Runtime::RefHeapTestAccess::getFreeRuns(*Heap), Expected);

    for (const uint64_t Wall : Walls) {
      Heap->sweepFree(slotOf(Wall));
    }
    Heap->finishSweep();
    const std::vector<std::pair<uint32_t, uint32_t>> All{{1, 255}};
    EXPECT_EQ(Runtime::RefHeapTestAccess::getFreeRuns(*Heap), All);
  }
}

TEST(RefHeapTest, AllocFailureReasons) {
  // Test the reason of a failed reservation.
  //
  //   1.  A full partition gives Capacity, and a free repairs it.
  //   2.  A request above the partition size gives Impossible.
  //   3.  A failed allocation of block metadata gives System.
  //   4.  Each reason reports RefHeapFull.

  // A full partition gives Capacity, and a free repairs it.
  for (const HeapMode Mode : supportedModes()) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode, blockLimits(2));
    ASSERT_TRUE(Heap) << "heap creation failed";
    auto First = Heap->allocate(HeapKind::Array, 2 * RefHeap::kBlockSize);
    ASSERT_TRUE(First);
    for (const uint64_t Size :
         {UINT64_C(64), UINT64_C(2) * RefHeap::kBlockSize}) {
      auto Slot = Heap->reserveData(HeapKind::Array, 1, 0, fieldBytes(Size));
      ASSERT_FALSE(Slot) << Size;
      EXPECT_EQ(Slot.error(), AllocFailure::Capacity) << Size;
    }
    Heap->sweepFree(slotOf(*First));
    Heap->finishSweep();
    EXPECT_TRUE(Heap->reserveData(HeapKind::Array, 1, 0, 16));

    std::vector<uint64_t> Offs;
    while (auto Slot = Heap->reserveObject(HeapKind::Function)) {
      Offs.push_back(Slot->getOffset());
      Heap->commitObject(std::move(*Slot));
    }
    EXPECT_EQ(Offs.size(),
              RefHeap::kBlockSize / RefHeap::getSlotSize(HeapKind::Function));
    auto Slot = Heap->reserveObject(HeapKind::Function);
    ASSERT_FALSE(Slot);
    EXPECT_EQ(Slot.error(), AllocFailure::Capacity);
    Heap->free(Offs.back());
    EXPECT_TRUE(Heap->reserveObject(HeapKind::Function));
  }

  // A request above the partition size gives Impossible.
  for (const HeapMode Mode : supportedModes()) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode, blockLimits(2));
    ASSERT_TRUE(Heap) << "heap creation failed";
    for (const uint64_t Bytes :
         {fieldBytes(UINT64_C(2) * RefHeap::kBlockSize) + 1, UINT64_C(1) << 32,
          UINT64_MAX}) {
      auto Slot = Heap->reserveData(HeapKind::Array, 1, 0, Bytes);
      ASSERT_FALSE(Slot) << Bytes;
      EXPECT_EQ(Slot.error(), AllocFailure::Impossible) << Bytes;
    }
    for (const uint64_t DataBytes : {0U, RefHeap::kBlockSize}) {
      auto Empty = makeHeap(Mode, RefHeap::Limits{DataBytes, 0});
      ASSERT_TRUE(Empty) << "heap creation failed";
      auto Data = Empty->reserveData(HeapKind::Struct, 1, 0, 0);
      ASSERT_FALSE(Data);
      EXPECT_EQ(Data.error(), AllocFailure::Impossible);
      auto Object = Empty->reserveObject(HeapKind::Exception);
      ASSERT_FALSE(Object);
      EXPECT_EQ(Object.error(), AllocFailure::Impossible);
    }
  }

  // A failed allocation of block metadata gives System.
  if (newReachesLibrary()) {
    for (const HeapMode Mode : supportedModes()) {
      SCOPED_TRACE(modeName(Mode));
      for (const uint64_t Size : {UINT64_C(64), UINT64_C(200000)}) {
        auto Heap = makeHeap(Mode);
        ASSERT_TRUE(Heap) << "heap creation failed";
        AllowedNews = 0;
        auto Slot = Heap->reserveData(HeapKind::Array, 1, 0, fieldBytes(Size));
        AllowedNews = -1;
        ASSERT_FALSE(Slot) << Size;
        EXPECT_EQ(Slot.error(), AllocFailure::System) << Size;
        EXPECT_TRUE(Heap->reserveData(HeapKind::Array, 1, 0, fieldBytes(Size)));
      }
    }
  }

  // Each reason reports RefHeapFull.
  for (const auto Reason : {AllocFailure::Capacity, AllocFailure::Impossible,
                            AllocFailure::System}) {
    EXPECT_EQ(Runtime::toErrCode(Reason), ErrCode::Value::RefHeapFull);
  }
}

TEST(RefHeapTest, Threads) {
  // Test the heap under concurrent use.
  //
  //   1.  Threads allocate, free, and roll back slots of all kinds.
  //   2.  A reader never finds a freed large slot.
  //   3.  Threads that box the same hosts get the same boxes.
  //   4.  A reader that finds a slot finds all its fields.

  const std::vector<HeapMode> Modes = supportedModes();
  if (Modes.empty()) {
    GTEST_SKIP() << "this host supports no heap address mode";
  }

  // Threads allocate, free, and roll back slots of all kinds.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    constexpr int kThreads = 4;
    std::vector<std::vector<uint64_t>> Kept(kThreads);
    std::vector<std::thread> Workers;
    for (int T = 0; T < kThreads; ++T) {
      Workers.emplace_back([&, T]() {
        const HeapKind Kinds[] = {HeapKind::Struct, HeapKind::Array,
                                  HeapKind::Function, HeapKind::ExternBox};
        const uint64_t Sizes[] = {48, 70000, 200, 40};
        for (int I = 0; I < 1000; ++I) {
          const auto K = static_cast<size_t>(I % 4);
          auto Off = Heap->allocate(Kinds[K], Sizes[K]);
          if (!Off) {
            continue;
          }
          if (I % 2 == 0) {
            Kept[static_cast<size_t>(T)].push_back(*Off);
          } else {
            Heap->free(*Off);
          }
          static_cast<void>(Heap->reserveData(HeapKind::Struct, 0, 0, 16));
          static_cast<void>(Heap->reserveObject(HeapKind::Function));
        }
      });
    }
    for (auto &W : Workers) {
      W.join();
    }
    std::set<uint64_t> All;
    size_t Count = 0;
    for (auto &V : Kept) {
      Count += V.size();
      All.insert(V.begin(), V.end());
    }
    EXPECT_EQ(Count, static_cast<size_t>(kThreads) * 500);
    EXPECT_EQ(All.size(), Count);
    for (auto Off : All) {
      ASSERT_NE(Heap->getHeader(Off), nullptr) << Off;
    }
  }

  // A reader never finds a freed large slot.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    // Each round uses a new heap that keeps at most 2000 slots of 64 KiB, about
    // 128 MiB, so that the test fits a 32-bit address space.
    for (int Round = 0; Round < 10; ++Round) {
      auto Heap = makeHeap(Mode);
      ASSERT_TRUE(Heap) << "heap creation failed";
      std::atomic<uint64_t> Probe{0};
      std::atomic<bool> Stop{false};
      std::atomic<uint32_t> Hits{0};
      std::atomic<uint32_t> Probes{0};
      std::thread Reader([&]() {
        while (!Stop.load(std::memory_order_relaxed)) {
          const uint64_t Off = Probe.load(std::memory_order_relaxed);
          if (Off != 0) {
            if (dataSpan(*Heap, Off, 65536, 1)) {
              Hits.fetch_add(1, std::memory_order_relaxed);
            }
            Probes.fetch_add(1, std::memory_order_relaxed);
          }
        }
      });
      struct JoinReader {
        std::atomic<bool> &Stop;
        std::thread &Reader;
        void join() {
          Stop.store(true);
          if (Reader.joinable()) {
            Reader.join();
          }
        }
        ~JoinReader() { join(); }
      } Join{Stop, Reader};
      for (int I = 0; I < 1000; ++I) {
        auto A = Heap->allocate(HeapKind::Array, 2 * 65536);
        ASSERT_TRUE(A);
        Probe.store(*A + 65536, std::memory_order_relaxed);
        Heap->free(*A);
        ASSERT_TRUE(Heap->allocate(HeapKind::Array, 65536));
        ASSERT_TRUE(Heap->allocate(HeapKind::Array, 65536));
      }
      while (Probes.load(std::memory_order_relaxed) == 0) {
        std::this_thread::yield();
      }
      Join.join();
      EXPECT_EQ(Hits.load(), 0U);
    }
  }

  // Threads that box the same hosts get the same boxes.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    constexpr uint32_t kThreads = 8;
    constexpr uint32_t kHosts = 64;
    std::vector<uint64_t> Hosts(kHosts);
    std::vector<std::vector<uint64_t>> Seen(kThreads);
    std::vector<std::thread> Workers;
    for (uint32_t T = 0; T < kThreads; ++T) {
      Workers.emplace_back([&, T] {
        for (uint32_t I = 0; I < kHosts; ++I) {
          auto Box = Heap->boxExtern(&Hosts[(I + T * 7) % kHosts]);
          Seen[T].push_back(Box ? *Box : 0U);
        }
      });
    }
    for (auto &W : Workers) {
      W.join();
    }
    for (uint32_t I = 0; I < kHosts; ++I) {
      auto Box = Heap->boxExtern(&Hosts[I]);
      ASSERT_TRUE(Box);
      for (uint32_t T = 0; T < kThreads; ++T) {
        const uint32_t Pos = (I + kHosts - (T * 7) % kHosts) % kHosts;
        EXPECT_EQ(Seen[T][Pos], *Box);
      }
      EXPECT_EQ(boxedHost(*Heap, *Box), &Hosts[I]);
    }
  }

  // A reader that finds a slot finds all its fields (best-effort race). It
  // gets the offset with relaxed order before the commit, so only the point of
  // publication orders the fields.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    constexpr uint32_t kRounds = 2000;
    std::vector<std::atomic<uint64_t>> Data(kRounds);
    std::vector<std::atomic<uint64_t>> Objects(kRounds);
    std::atomic<bool> Stop{false};
    uint32_t Wrong = 0;
    std::thread Reader([&] {
      auto Find = [&](const std::atomic<uint64_t> &From) -> const HeapHeader * {
        while (!Stop.load(std::memory_order_relaxed)) {
          const uint64_t Off = From.load(std::memory_order_relaxed);
          if (const auto *Header = Off != 0 ? Heap->getHeader(Off) : nullptr) {
            return Header;
          }
          std::this_thread::yield();
        }
        return nullptr;
      };
      for (uint32_t I = 0; I < kRounds; ++I) {
        for (const auto *From : {&Data[I], &Objects[I]}) {
          const auto *Header = Find(*From);
          if (Header == nullptr) {
            return;
          }
          const auto *Field = reinterpret_cast<const uint32_t *>(Header + 1);
          const uint64_t Off = From->load(std::memory_order_relaxed);
          if (Header->Generation.load(std::memory_order_acquire) !=
                  RefHeap::getGeneration(Off) ||
              Header->SelfOffset != slotOf(Off) || *Field != I + 1 ||
              (From == &Data[I] && Header->TypeId != I)) {
            ++Wrong;
          }
        }
      }
    });
    bool Filled = true;
    for (uint32_t I = 0; I < kRounds && Filled; ++I) {
      // The neighbors that come and go change the same bitmap word.
      auto Neighbor = Heap->reserveData(HeapKind::Struct, 0, 0, 16);
      auto Slot = Heap->reserveData(HeapKind::Struct, I, 0, 16);
      auto Object = Heap->reserveObject(HeapKind::Exception);
      Filled = Neighbor && Slot && Object;
      if (!Filled) {
        break;
      }
      const uint64_t Gone = Neighbor->getOffset();
      Data[I].store(Slot->getOffset(), std::memory_order_relaxed);
      Objects[I].store(Object->getOffset(), std::memory_order_relaxed);
      const uint32_t Value = I + 1;
      std::memcpy(Slot->getDataView().getSpan(sizeof(HeapHeader), 4), &Value,
                  4);
      Heap->commitData(std::move(*Neighbor));
      Heap->commitData(std::move(*Slot));
      Heap->sweepFree(slotOf(Gone));
      std::memcpy(Object->getDataView().getSpan(sizeof(HeapHeader), 4), &Value,
                  4);
      Heap->commitObject(std::move(*Object));
    }
    Stop.store(!Filled);
    Reader.join();
    EXPECT_TRUE(Filled);
    EXPECT_EQ(Wrong, 0U);
  }
}

TEST(RefHeapTest, UniqueHeapPtr) {
  // Test UniqueHeapPtr.
  //
  //   1.  The handle owns the object until a reset or a move.
  //   2.  An object is not live while it is built or destroyed.
  //   3.  The heap builds an object with a private constructor.
  //   4.  A released object can be adopted again.
  //   5.  The heap does not adopt an object that it does not own.

  const std::vector<HeapMode> Modes = supportedModes();
  if (Modes.empty()) {
    GTEST_SKIP() << "this host supports no heap address mode";
  }

  // The handle owns the object until a reset or a move.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    int Count = 0;
    {
      auto P = Heap->makeUnique<Counted>(Count, UINT64_C(42));
      ASSERT_TRUE(P);
      ASSERT_TRUE(*P);
      EXPECT_EQ((*P)->Value, 42U);
      const uint64_t Off = P->getOffset();
      EXPECT_EQ(Heap->decodeObject(HeapKind::Function, Off), P->get());

      Runtime::UniqueHeapPtr<Counted> Q = std::move(*P);
      EXPECT_FALSE(*P);
      EXPECT_EQ(P->get(), nullptr);
      EXPECT_EQ(P->getOffset(), 0U);
      EXPECT_EQ(Q.getOffset(), Off);
      EXPECT_EQ(Q->Value, 42U);
      EXPECT_EQ((*Q).Value, 42U);
      EXPECT_EQ(Count, 0);

      Q.reset();
      EXPECT_EQ(Count, 1);
      EXPECT_FALSE(Q);
      EXPECT_EQ(Heap->decodeObject(HeapKind::Function, Off), nullptr);
      Q.reset();
      EXPECT_EQ(Count, 1);
    }
    EXPECT_EQ(Count, 1);
    {
      auto P = Heap->makeUnique<Counted>(Count, UINT64_C(1));
      ASSERT_TRUE(P);
      auto Q = Heap->makeUnique<Counted>(Count, UINT64_C(2));
      ASSERT_TRUE(Q);
      *P = std::move(*Q);
      EXPECT_EQ(Count, 2);
      EXPECT_EQ((*P)->Value, 2U);
    }
    EXPECT_EQ(Count, 3);
  }

  // An object is not live while it is built or destroyed.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    uint64_t Built = 1;
    uint64_t Destroyed = 1;
    auto P = Heap->makeUnique<Probe>(*Heap, Built, Destroyed);
    ASSERT_TRUE(P);
    EXPECT_EQ(Built, 0U);
    const uint64_t Off = P->getOffset();
    P->reset();
    EXPECT_EQ(Destroyed, 0U);
    EXPECT_EQ(Heap->decodeObject(HeapKind::Function, Off), nullptr);
    auto Q = Heap->allocate(HeapKind::Function, 64);
    ASSERT_TRUE(Q);
    EXPECT_EQ(slotOf(*Q), slotOf(Off));
    Heap->free(Off);
    Heap->free(Off);
    auto R1 = Heap->allocate(HeapKind::Function, 64);
    auto R2 = Heap->allocate(HeapKind::Function, 64);
    ASSERT_TRUE(R1);
    ASSERT_TRUE(R2);
    EXPECT_NE(*R1, *R2);
  }

  // The heap builds an object with a private constructor.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    auto P = Heap->makeUnique<Hidden>(UINT64_C(11));
    ASSERT_TRUE(P);
    EXPECT_EQ((*P)->getValue(), 11U);
    EXPECT_EQ(Heap->decodeObject(HeapKind::Exception, P->getOffset()),
              P->get());
  }

  // A released object can be adopted again.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    int Count = 0;
    auto P = Heap->makeUnique<Counted>(Count, UINT64_C(9));
    ASSERT_TRUE(P);
    const uint64_t Off = P->getOffset();
    Counted *Raw = P->release();
    EXPECT_FALSE(*P);
    EXPECT_EQ(P->getOffset(), 0U);
    EXPECT_EQ(Count, 0);
    EXPECT_NE(Heap->getHeader(Off), nullptr);

    auto Q = Heap->adopt(Raw);
    ASSERT_TRUE(Q);
    EXPECT_EQ(Q.get(), Raw);
    EXPECT_EQ(Q.getOffset(), Off);
    EXPECT_EQ(Q->Value, 9U);
    Q.reset();
    EXPECT_EQ(Count, 1);
    EXPECT_EQ(Heap->getHeader(Off), nullptr);
  }

  // The heap does not adopt an object that it does not own.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    auto Other = makeHeap(Mode);
    ASSERT_TRUE(Other) << "heap creation failed";
    int Count = 0;
    Counted Local(Count, UINT64_C(1));
    EXPECT_FALSE(Heap->adopt(&Local));
    EXPECT_FALSE(Heap->adopt(static_cast<Counted *>(nullptr)));

    auto P = Other->makeUnique<Counted>(Count, UINT64_C(2));
    ASSERT_TRUE(P);
    EXPECT_FALSE(Heap->adopt(P->get()));
    EXPECT_EQ(Count, 0);

    auto H = Heap->makeUnique<Hidden>(UINT64_C(3));
    ASSERT_TRUE(H);
    EXPECT_FALSE(Heap->adopt(reinterpret_cast<Counted *>(H->get())));
    EXPECT_EQ(Count, 0);
  }
}

TEST(RefHeapTest, SharedHeapPtr) {
  // Test SharedHeapPtr.
  //
  //   1.  The copies share the reference count of the object.

  const std::vector<HeapMode> Modes = supportedModes();
  if (Modes.empty()) {
    GTEST_SKIP() << "this host supports no heap address mode";
  }

  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    int Count = 0;
    {
      auto P = Heap->makeShared<Counted>(Count, UINT64_C(5));
      ASSERT_TRUE(P);
      const uint64_t Off = P->getOffset();
      auto *Header = Heap->getHeader(Off);
      ASSERT_NE(Header, nullptr);
      EXPECT_EQ(P->getUseCount(), 1U);
      {
        Runtime::SharedHeapPtr<Counted> Q = *P;
        EXPECT_EQ(P->getUseCount(), 2U);
        EXPECT_EQ(Header->RefCount.load(), 2U);
        EXPECT_EQ(Q.get(), P->get());
        Runtime::SharedHeapPtr<Counted> R;
        R = Q;
        EXPECT_EQ(Q.getUseCount(), 3U);
        Runtime::SharedHeapPtr<Counted> S = std::move(R);
        EXPECT_FALSE(R);
        EXPECT_EQ(S.getUseCount(), 3U);
      }
      EXPECT_EQ(Count, 0);
      EXPECT_EQ(P->getUseCount(), 1U);
      P->reset();
      EXPECT_EQ(Count, 1);
      EXPECT_EQ(Heap->getHeader(Off), nullptr);
    }
    EXPECT_EQ(Count, 1);
  }
}

TEST(RefHeapTest, MakeData) {
  // Test RefHeap::makeData.
  //
  //   1.  A data slot has its header and a zeroed payload.
  //   2.  A data slot can have no payload.
  //   3.  A payload of 4 GiB reports RefHeapFull.
  //   4.  The reset of the slot handle frees the slot.

  const std::vector<HeapMode> Modes = supportedModes();
  if (Modes.empty()) {
    GTEST_SKIP() << "this host supports no heap address mode";
  }

  // A data slot has its header and a zeroed payload.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    auto P = Heap->makeData(HeapKind::Struct, 7U, 3U, 24U);
    ASSERT_TRUE(P);
    const uint64_t Off = P->Slot.getOffset();
    EXPECT_EQ(P->View.getOffset(), Off);
    EXPECT_EQ(P->View.Size, 64U);
    EXPECT_NE(Off, 0U);
    EXPECT_EQ(Off & (RefHeap::kTagI31 | RefHeap::kTagObject), 0U);
    const auto *Header = Heap->getHeader(Off);
    ASSERT_NE(Header, nullptr);
    EXPECT_EQ(Header->Kind, HeapKind::Struct);
    EXPECT_EQ(Header->TypeId, 7U);
    EXPECT_EQ(Header->Length, 3U);
    for (uint32_t Pos = sizeof(HeapHeader); Pos < sizeof(HeapHeader) + 24U;
         ++Pos) {
      auto B = loadData<uint8_t>(*Heap, Off, Pos);
      ASSERT_TRUE(B);
      EXPECT_EQ(*B, 0U);
    }
    ASSERT_TRUE(storeData<uint64_t>(*Heap, Off, sizeof(HeapHeader) + 8U,
                                    UINT64_C(0x1122334455667788)));
    auto V = loadData<uint64_t>(*Heap, Off, sizeof(HeapHeader) + 8U);
    ASSERT_TRUE(V);
    EXPECT_EQ(*V, UINT64_C(0x1122334455667788));
    EXPECT_FALSE(loadData<uint8_t>(*Heap, Off, 64U));
  }

  // A data slot can have no payload.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    auto P = Heap->makeData(HeapKind::Struct, 1U, 0U, 0U);
    ASSERT_TRUE(P);
    const auto *Header = Heap->getHeader(P->Slot.getOffset());
    ASSERT_NE(Header, nullptr);
    EXPECT_EQ(Header->Kind, HeapKind::Struct);
  }

  // A payload of 4 GiB reports RefHeapFull.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    auto P = Heap->makeData(HeapKind::Struct, 1U, 0U, UINT64_C(1) << 32);
    ASSERT_FALSE(P);
    EXPECT_EQ(P.error(), ErrCode::Value::RefHeapFull);
  }

  // The reset of the slot handle frees the slot.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    auto P = Heap->makeData(HeapKind::Struct, 1U, 0U, 16U);
    ASSERT_TRUE(P);
    const uint64_t Off = P->Slot.getOffset();
    P->Slot.reset();
    EXPECT_FALSE(P->Slot);
    EXPECT_EQ(Heap->getHeader(Off), nullptr);
  }
}

TEST(RefHeapTest, BoxExtern) {
  // Test RefHeap::boxExtern.
  //
  //   1.  A host pointer gets one box, and null gets offset 0.
  //   2.  A released box gives null, and its host pointer gets a new box.
  //   3.  A full box partition reports RefHeapFull until a box is released.

  const std::vector<HeapMode> Modes = supportedModes();
  if (Modes.empty()) {
    GTEST_SKIP() << "this host supports no heap address mode";
  }

  // A host pointer gets one box, and null gets offset 0.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    int HostA = 0;
    int HostB = 0;
    auto A1 = Heap->boxExtern(&HostA);
    auto A2 = Heap->boxExtern(&HostA);
    auto B = Heap->boxExtern(&HostB);
    ASSERT_TRUE(A1);
    ASSERT_TRUE(A2);
    ASSERT_TRUE(B);
    ASSERT_NE(*A1, 0U);
    EXPECT_EQ(*A1, *A2);
    EXPECT_NE(*A1, *B);
    EXPECT_EQ(RefHeap::getObjectKind(*A1), HeapKind::ExternBox);
    EXPECT_EQ(boxedHost(*Heap, *A1), &HostA);
    EXPECT_EQ(boxedHost(*Heap, *B), &HostB);

    auto Null = Heap->boxExtern(nullptr);
    ASSERT_TRUE(Null);
    EXPECT_EQ(*Null, 0U);
    int Count = 0;
    auto F = Heap->makeUnique<Counted>(Count, UINT64_C(1));
    ASSERT_TRUE(F);
    EXPECT_EQ(boxedHost(*Heap, F->getOffset()), nullptr);
  }

  // A released box gives null, and its host pointer gets a new box.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    int Host = 0;
    int Other = 0;
    auto Old = Heap->boxExtern(&Host);
    ASSERT_TRUE(Old);
    Heap->unboxExtern(&Other);
    Heap->unboxExtern(nullptr);
    EXPECT_EQ(boxedHost(*Heap, *Old), &Host);
    Heap->unboxExtern(&Host);
    EXPECT_EQ(boxedHost(*Heap, *Old), nullptr);
    Heap->unboxExtern(&Host);
    auto New = Heap->boxExtern(&Host);
    ASSERT_TRUE(New);
    EXPECT_NE(*New, *Old);
    EXPECT_EQ(boxedHost(*Heap, *New), &Host);
    EXPECT_EQ(boxedHost(*Heap, *Old), nullptr);
  }

  // A full box partition reports RefHeapFull until a box is released.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    auto Heap = makeHeap(Mode, RefHeap::Limits{4 * 65536, 65536});
    ASSERT_TRUE(Heap) << "heap creation failed";
    const uint32_t Slots = 65536 / RefHeap::getSlotSize(HeapKind::ExternBox);
    std::vector<uint8_t> Hosts(Slots + 1);
    uint32_t Boxed = 0;
    for (; Boxed <= Slots; ++Boxed) {
      auto Box = Heap->boxExtern(&Hosts[Boxed]);
      if (!Box) {
        EXPECT_EQ(Box.error(), ErrCode::Value::RefHeapFull);
        break;
      }
    }
    ASSERT_GT(Boxed, 0U);
    EXPECT_LE(Boxed, Slots);
    auto Again = Heap->boxExtern(&Hosts[0]);
    ASSERT_TRUE(Again);
    EXPECT_EQ(boxedHost(*Heap, *Again), &Hosts[0]);
    Heap->unboxExtern(&Hosts[0]);
    auto Last = Heap->boxExtern(&Hosts[Boxed]);
    ASSERT_TRUE(Last);
    EXPECT_EQ(boxedHost(*Heap, *Last), &Hosts[Boxed]);
  }
}

TEST(RefHeapTest, ModuleAllocationFailure) {
  // Test the module instances whose allocations fail.
  //
  //   1.  The module keeps the error of a failed add.
  //   2.  The module keeps the first add error.
  //   3.  A failed add leaves the module usable.
  //   4.  A failed registration leaves no name in the store.

  if (!newReachesLibrary()) {
    GTEST_SKIP() << "the replaced operator new does not reach the library";
  }

  // The module keeps the error of a failed add.
  {
    Runtime::Instance::ModuleInstance Mod("host"sv);
    EXPECT_FALSE(Mod.getHostAddError());
    auto Func = std::make_unique<NopHost>();
    AllowedNews = 0;
    auto Res = Mod.addHostFunc("nop"sv, std::move(Func));
    AllowedNews = -1;
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::TypeTableFull);
    ASSERT_TRUE(Mod.getHostAddError());
    EXPECT_EQ(*Mod.getHostAddError(), ErrCode::Value::TypeTableFull);
    EXPECT_EQ(Mod.findFuncExports("nop"sv), nullptr);
  }

  // The module keeps the first add error.
  {
    Runtime::Instance::ModuleInstance Mod("host"sv);
    auto First = Mod.addHostFunc("bad"sv, std::make_unique<UnknownTypeHost>());
    ASSERT_FALSE(First);
    EXPECT_EQ(First.error(), ErrCode::Value::IncompatibleImportType);
    auto Func = std::make_unique<NopHost>();
    AllowedNews = 0;
    auto Second = Mod.addHostFunc("nop"sv, std::move(Func));
    AllowedNews = -1;
    ASSERT_FALSE(Second);
    EXPECT_EQ(Second.error(), ErrCode::Value::TypeTableFull);
    ASSERT_TRUE(Mod.getHostAddError());
    EXPECT_EQ(*Mod.getHostAddError(), ErrCode::Value::IncompatibleImportType);
  }

  // A failed add leaves the module usable.
  {
    bool Added = false;
    for (int N = 0; N < 32 && !Added; ++N) {
      Runtime::Instance::ModuleInstance Mod("host"sv);
      ASSERT_TRUE(Mod.addHostFunc("first"sv, std::make_unique<NopHost>()));
      auto Func = Runtime::Instance::FunctionInstance::create(
          std::make_unique<NopHost>());
      ASSERT_TRUE(Func);
      Expect<void> Res;
      bool Threw = false;
      AllowedNews = N;
      try {
        Res = Mod.addHostFunc("second"sv, std::move(*Func));
      } catch (const std::bad_alloc &) {
        Threw = true;
      }
      AllowedNews = -1;
      if (!Threw && Res) {
        Added = true;
        EXPECT_NE(Mod.findFuncExports("second"sv), nullptr);
        continue;
      }
      EXPECT_NE(Func->get(), nullptr) << N;
      EXPECT_EQ(Mod.findFuncExports("second"sv), nullptr) << N;
      EXPECT_EQ(Mod.getFuncExportNum(), 1U) << N;
      ASSERT_TRUE(Mod.addHostFunc("third"sv, std::make_unique<NopHost>())) << N;
      EXPECT_EQ(Mod.getFuncExportNum(), 2U) << N;
    }
    EXPECT_TRUE(Added);
  }

  // A failed registration leaves no name in the store.
  {
    constexpr auto Name1 = "first module with a name on the heap"sv;
    constexpr auto Name2 = "second module with a name on the heap"sv;
    bool Registered = false;
    for (int N = 0; N < 64 && !Registered; ++N) {
      Runtime::StoreManager Store;
      Runtime::Instance::ModuleInstance Mod1(Name1);
      Runtime::Instance::ModuleInstance Mod2(Name2);
      bool Done1 = false;
      AllowedNews = N;
      try {
        Done1 = Store.registerModule(&Mod1).has_value();
        Registered = Store.registerModule(&Mod2).has_value();
      } catch (const std::bad_alloc &) {
      }
      AllowedNews = -1;
      EXPECT_EQ(Store.findModule(Name1) != nullptr, Done1) << N;
      EXPECT_EQ(Store.findModule(Name2) != nullptr, Registered) << N;
      if (Done1) {
        const uint64_t Before = NewCount;
        EXPECT_TRUE(Store.unregisterModule(Name1)) << N;
        EXPECT_EQ(NewCount, Before) << N;
      }
      if (!Registered) {
        EXPECT_TRUE(Store.registerModule(&Mod1)) << N;
        EXPECT_TRUE(Store.registerModule(&Mod2)) << N;
      }
    }
    EXPECT_TRUE(Registered);
  }
}

TEST(RefHeapTest, FunctionKnowsItsOffset) {
  // Test the heap offset of a function instance.
  //
  //   1.  A function instance knows its heap offset.

  Runtime::Instance::ModuleInstance Mod("host"sv);
  ASSERT_TRUE(Mod.addHostFunc("nop"sv, std::make_unique<NopHost>()));
  const auto *Func = Mod.findFuncExports("nop"sv);
  ASSERT_NE(Func, nullptr);
  const auto ByAddress = RefVariant::makeFunc(Func);
  ASSERT_FALSE(ByAddress.isNull());
  EXPECT_EQ(Func->getHeapOffset(), ByAddress.getOffset());
  const auto ByOffset = RefVariant::makeFunc(Func->getHeapOffset());
  EXPECT_TRUE(ByOffset.isSameRef(ByAddress));
  EXPECT_EQ(ByOffset.getFuncInst(), Func);
}

TEST(RefHeapTest, Modes) {
  // Test the address modes that this host supports.
  //
  //   1.  A mode is supported when the pages and pointers allow it.

#if WASMEDGE_OS_WINDOWS
  const bool BlockAlignedPages = true;
#else
  const long PageSize = ::sysconf(_SC_PAGESIZE);
  const bool BlockAlignedPages =
      PageSize > 0 &&
      RefHeap::kBlockSize % static_cast<unsigned long>(PageSize) == 0;
#endif
  EXPECT_EQ(RefHeap::isModeSupported(HeapMode::Chunk), BlockAlignedPages);
#if WASMEDGE_OS_WINDOWS || ((WASMEDGE_OS_LINUX || WASMEDGE_OS_MACOS) &&        \
                            (defined(__x86_64__) || defined(__aarch64__) ||    \
                             (defined(__riscv) && __riscv_xlen == 64)))
  EXPECT_EQ(RefHeap::isModeSupported(HeapMode::Flat),
            BlockAlignedPages && sizeof(void *) == 8);
#else
  if (!BlockAlignedPages || sizeof(void *) != 8) {
    EXPECT_FALSE(RefHeap::isModeSupported(HeapMode::Flat));
  }
#endif
  if (!RefHeap::isModeSupported(HeapMode::Chunk)) {
    const auto Heap = RefHeap::create(RefHeap::Limits{});
    ASSERT_FALSE(Heap);
    EXPECT_EQ(Heap.error(), ErrCode::Value::RefHeapUnsupported);
    const auto Mode = RefHeap::getGlobalMode();
    ASSERT_FALSE(Mode);
    EXPECT_EQ(Mode.error(), ErrCode::Value::RefHeapUnsupported);
  }
  if (!RefHeap::isModeSupported(HeapMode::Flat)) {
    EXPECT_EQ(RefHeap::getDefaultMode(), HeapMode::Chunk);
    RefHeap::Limits L;
    L.Mode = HeapMode::Flat;
    const auto Heap = RefHeap::create(L);
    ASSERT_FALSE(Heap);
    EXPECT_EQ(Heap.error(), ErrCode::Value::RefHeapUnsupported);
  }
}

TEST(RefHeapTest, Global) {
  // Test the global heap.
  //
  //   1.  The global heap is made once and keeps its mode.
  //   2.  The attach accepts only the global heap and type table.

  // The global heap is made once and keeps its mode.
  {
    auto *Heap = RefHeap::getGlobal();
    ASSERT_NE(Heap, nullptr);
    EXPECT_EQ(RefHeap::getGlobal(), Heap);
    EXPECT_EQ(RefHeap::getGlobalMode(), Heap->getMode());
  }

  // The attach accepts only the global heap and type table.
  {
    auto *Heap = RefHeap::getGlobal();
    ASSERT_NE(Heap, nullptr);
    EXPECT_TRUE(RefHeap::attachGlobal(Heap));
    EXPECT_EQ(RefHeap::getGlobal(), Heap);
    RefHeap::Limits L;
    L.Mode = HeapMode::Chunk;
    auto Other = RefHeap::create(L);
    ASSERT_TRUE(Other);
    EXPECT_FALSE(RefHeap::attachGlobal(Other->get()));
    EXPECT_FALSE(RefHeap::attachGlobal(nullptr));
    EXPECT_EQ(RefHeap::getGlobal(), Heap);

    auto &Types = Runtime::CanonicalTypeTable::getGlobal();
    EXPECT_TRUE(Runtime::CanonicalTypeTable::attachGlobal(&Types));
    Runtime::CanonicalTypeTable OtherTypes;
    EXPECT_FALSE(Runtime::CanonicalTypeTable::attachGlobal(&OtherTypes));
    EXPECT_EQ(&Runtime::CanonicalTypeTable::getGlobal(), &Types);

    EXPECT_TRUE(wasmedge_refheap_attach(Heap, &Types));
    EXPECT_FALSE(wasmedge_refheap_attach(Other->get(), &Types));
    EXPECT_FALSE(wasmedge_refheap_attach(Heap, &OtherTypes));
  }
}

TEST(RefHeapTest, GlobalPluginAttach) {
  // Test that the plugin attach sets both globals or neither.
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  auto Child = []() {
    RefHeap::Limits L;
    L.Mode = HeapMode::Chunk;
    auto Heap = RefHeap::create(L);
    if (!Heap) {
      std::exit(2);
    }
    if (wasmedge_refheap_attach(Heap->get(), nullptr)) {
      std::exit(3);
    }
    static_cast<void>(Runtime::CanonicalTypeTable::getGlobal());
    Runtime::CanonicalTypeTable Other;
    if (wasmedge_refheap_attach(Heap->get(), &Other)) {
      std::exit(4);
    }
    if (RefHeap::getGlobal() == Heap->get()) {
      std::exit(5);
    }
    std::exit(0);
  };
  EXPECT_EXIT(Child(), ::testing::ExitedWithCode(0), "");
}

TEST(RefHeapTest, StartupFailureIsRetried) {
  // Test that a failed allocation of the controller publishes nothing, and that
  // the next call starts the heap part.
#if !WASMEDGE_OS_WINDOWS
  if (!newReachesLibrary()) {
    GTEST_SKIP() << "the replaced operator new does not reach the library";
  }
  const auto Res = WasmEdge::Subprocess::runChild(
      [] {
        // The allocations of the heap fail first, then that of the controller.
        auto Error = ErrCode::Value::RefHeapFull;
        int Allowed = 0;
        for (; Allowed < 4096 && Error == ErrCode::Value::RefHeapFull;
             ++Allowed) {
          AllowedNews = Allowed;
          const auto Heap = RefHeap::tryGetGlobal();
          AllowedNews = -1;
          Error = Heap ? ErrCode::Value::Success : Heap.error().getEnum();
        }
        EXPECT_EQ(Error, ErrCode::Value::RuntimeInitFailed);
        AllowedNews = Allowed - 1;
        EXPECT_EQ(RefHeap::getGlobal(), nullptr);
        AllowedNews = -1;

        const auto Heap = RefHeap::tryGetGlobal();
        if (!Heap) {
          return 2;
        }
        EXPECT_EQ(RefHeap::getGlobal(), *Heap);
        auto *Ctrl = (*Heap)->getController();
        if (Ctrl == nullptr) {
          return 3;
        }
        EXPECT_EQ(&Ctrl->getHeap(), *Heap);
        EXPECT_EQ(Ctrl->getWorkerState(),
                  WasmEdge::GC::WorkerState::NotStarted);
        // The product gate is closed.
        Ctrl->requestCycle();
        EXPECT_FALSE(Ctrl->isCycleRequested());
        return 0;
      },
      std::chrono::seconds(60));
  EXPECT_FALSE(Res.TimedOut);
  EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
#else
  GTEST_SKIP() << "the child process needs a POSIX host";
#endif
}

TEST(RefHeapTest, GlobalUnderAddressLimit) {
  // Test the global heap under an address space limit.
  //
  //   1.  The global heap falls back to chunk mode.
  //   2.  Without a heap, the mode and the extern boxes report errors.

#if WASMEDGE_OS_LINUX
  // The global heap falls back to chunk mode.
  {
    if (RefHeap::isModeSupported(HeapMode::Flat) &&
        RefHeap::isModeSupported(HeapMode::Chunk)) {
      GTEST_FLAG_SET(death_test_style, "threadsafe");
      auto Child = []() {
        std::FILE *Statm = std::fopen("/proc/self/statm", "r");
        unsigned long Pages = 0;
        if (Statm == nullptr || std::fscanf(Statm, "%lu", &Pages) != 1) {
          std::exit(2);
        }
        std::fclose(Statm);
        const rlim_t Size = static_cast<rlim_t>(Pages) *
                                static_cast<rlim_t>(sysconf(_SC_PAGESIZE)) +
                            (static_cast<rlim_t>(4) << 30);
        const rlimit Limit{Size, Size};
        if (setrlimit(RLIMIT_AS, &Limit) != 0) {
          std::exit(3);
        }
        auto *Heap = RefHeap::getGlobal();
        if (Heap == nullptr || Heap->getMode() != HeapMode::Chunk ||
            RefHeap::getGlobalMode() != HeapMode::Chunk) {
          std::exit(4);
        }
        Runtime::Instance::ModuleInstance Mod("host"sv);
        if (!Mod.addHostFunc("nop"sv, std::make_unique<NopHost>())) {
          std::exit(5);
        }
        std::exit(0);
      };
      EXPECT_EXIT(Child(), ::testing::ExitedWithCode(0), "");
    }
  }

#if !defined(REFHEAP_TEST_TSAN) && !defined(REFHEAP_TEST_ASAN)
  // Without a heap, the mode and the extern boxes report errors. The limit
  // leaves no memory for the runtime of a sanitizer.
  {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    auto Child = []() {
      std::FILE *Statm = std::fopen("/proc/self/statm", "r");
      unsigned long Pages = 0;
      if (Statm == nullptr || std::fscanf(Statm, "%lu", &Pages) != 1) {
        std::exit(2);
      }
      std::fclose(Statm);
      const rlim_t Size = static_cast<rlim_t>(Pages) *
                              static_cast<rlim_t>(sysconf(_SC_PAGESIZE)) +
                          (static_cast<rlim_t>(64) << 10);
      const rlimit Limit{Size, Size};
      if (setrlimit(RLIMIT_AS, &Limit) != 0) {
        std::exit(3);
      }
      if (RefHeap::getGlobal() != nullptr) {
        std::exit(4);
      }
      const auto Mode = RefHeap::getGlobalMode();
      if (Mode || Mode.error() != ErrCode::Value::RefHeapFull) {
        std::exit(5);
      }
      int Host = 0;
      const auto Extern = RefVariant::tryMakeExtern(&Host);
      if (Extern || Extern.error() != ErrCode::Value::RefHeapFull ||
          !RefVariant::makeExtern(&Host).isNull() ||
          !RefVariant::tryMakeExtern(nullptr)->isNull()) {
        std::exit(6);
      }
      std::exit(0);
    };
    EXPECT_EXIT(Child(), ::testing::ExitedWithCode(0), "");
  }
#endif
#else
  GTEST_SKIP() << "the address space limit needs Linux";
#endif
}

} // namespace
