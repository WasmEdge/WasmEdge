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
#include <vector>

#if WASMEDGE_OS_LINUX
#include <sys/resource.h>
#endif
#if !WASMEDGE_OS_WINDOWS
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

namespace WasmEdge::Runtime {
struct RefHeapTestAccess {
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

class DataModule : public Runtime::Instance::ModuleInstance {
public:
  using ModuleInstance::ModuleInstance;
  using ModuleInstance::newStruct;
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
  //   3.  A slot is not used again after its last generation.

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

      // A slot is not used again after its last generation.
      Heap->free(*B);
      Runtime::RefHeapTestAccess::setGeneration(*Heap, *B, UINT32_MAX - 1);
      auto Last = Heap->allocate(Kind, Size);
      ASSERT_TRUE(Last);
      EXPECT_EQ(slotOf(*Last), slotOf(*B));
      EXPECT_EQ(RefHeap::getGeneration(*Last), UINT32_MAX);
      EXPECT_NE(Heap->getHeader(*Last), nullptr);
      Heap->free(*Last);
      EXPECT_EQ(Heap->getHeader(*Last), nullptr);
      for (int I = 0; I < 4; ++I) {
        auto Next = Heap->allocate(Kind, Size);
        ASSERT_TRUE(Next);
        EXPECT_NE(slotOf(*Next), slotOf(*Last));
        EXPECT_NE(Heap->getHeader(*Next), nullptr);
      }
    }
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
  //   3.  A free without memory waits for the next free.
  //   4.  The decommitted scan passes a slot without free-index memory.
  //   5.  The pending scan passes a blocked free and recommits a slot.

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

  // A free without memory waits for the next free.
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
    Heap->free(Offs[1]);
    ++Freed;
    size_t Reused = 0;
    while (Heap->allocate(HeapKind::Array, 2 * 65536)) {
      ++Reused;
    }
    EXPECT_EQ(Reused, Freed);
  }

  // The decommitted scan passes a slot without free-index memory.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    FailingPageSize = 0;
    RecommitCalls = 0;
    constexpr uint64_t PlainSize = 150000;
    constexpr uint64_t BigSize = 200000;
    constexpr uint64_t FillSize = 100000;
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    Runtime::RefHeapTestAccess::setPageOps(*Heap, {&fakeReset, &fakeRecommit});
    std::vector<uint64_t> Offs;
    for (const uint64_t Size : {PlainSize, BigSize, PlainSize, PlainSize,
                                FillSize, PlainSize, BigSize}) {
      auto Off = Heap->allocate(HeapKind::Array, Size);
      ASSERT_TRUE(Off);
      Offs.push_back(*Off);
    }
    const uint64_t Big = Offs[1];
    const uint64_t Isolated = Offs[3];
    const uint64_t Last = Offs[6];

    FailingPageSize = BigSize;
    Heap->free(Offs[5]);
    Heap->free(Last);
    Heap->free(Big);

    FailingPageSize = UINT64_MAX;
    RecommitCalls = 0;
    AllowedNews = 0;
    Heap->free(Isolated);
    AllowedNews = -1;
    EXPECT_EQ(RecommitCalls, 1U);

    auto Reused = Heap->allocate(HeapKind::Array, BigSize);
    ASSERT_TRUE(Reused);
    EXPECT_EQ(slotOf(*Reused), slotOf(Big));
    EXPECT_EQ(RecommitCalls, 2U);
  }

  // The pending scan passes a blocked free and recommits a slot.
  for (const HeapMode Mode : Modes) {
    SCOPED_TRACE(modeName(Mode));
    FailingPageSize = 0;
    RecommitCalls = 0;
    constexpr uint64_t PlainSize = 100000;
    constexpr uint64_t BigSize = 200000;
    constexpr uint64_t RunSize = 10 * RefHeap::kBlockSize;
    auto Heap = makeHeap(Mode);
    ASSERT_TRUE(Heap) << "heap creation failed";
    Runtime::RefHeapTestAccess::setPageOps(*Heap, {&fakeReset, &fakeRecommit});
    std::vector<uint64_t> Offs;
    for (const uint64_t Size :
         {PlainSize, PlainSize, BigSize, PlainSize, PlainSize, PlainSize}) {
      auto Off = Heap->allocate(HeapKind::Array, Size);
      ASSERT_TRUE(Off);
      Offs.push_back(*Off);
    }
    const uint64_t Isolated = Offs[0];
    const uint64_t Big = Offs[2];
    const uint64_t Next = Offs[4];
    const uint64_t Joining = Offs[5];

    FailingPageSize = BigSize;
    Heap->free(Offs[3]);
    Heap->free(Big);

    FailingPageSize = UINT64_MAX;
    RecommitCalls = 0;
    AllowedNews = 0;
    Heap->free(Joining);
    Heap->free(Isolated);
    Heap->free(Next);
    auto Run = Heap->allocate(HeapKind::Array, RunSize);
    AllowedNews = -1;
    EXPECT_EQ(RecommitCalls, 1U);
    ASSERT_TRUE(Run);
    EXPECT_EQ(slotOf(*Run), slotOf(Big));

    auto Reused = Heap->allocate(HeapKind::Array, PlainSize);
    ASSERT_TRUE(Reused);
    EXPECT_EQ(slotOf(*Reused), slotOf(Isolated));
  }
}

TEST(RefHeapTest, DecommittedPages) {
  // Test the reuse of decommitted pages.
  //
  //   1.  Decommitted data waits for a recommit.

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
    auto Reused = Heap->allocate(HeapKind::Array, SmallSize);
    ASSERT_TRUE(Reused);
    EXPECT_EQ(slotOf(*Reused), slotOf(*Small));
    auto *Bytes = dataSpan(*Heap, *Reused, sizeof(HeapHeader),
                           SmallSize - sizeof(HeapHeader));
    ASSERT_NE(Bytes, nullptr);
    EXPECT_TRUE(std::all_of(Bytes, Bytes + SmallSize - sizeof(HeapHeader),
                            [](uint8_t Byte) { return Byte == 0; }));

    FailingPageSize = UINT64_MAX;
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

TEST(RefHeapTest, Threads) {
  // Test the heap under concurrent use.
  //
  //   1.  Threads allocate and free slots of all kinds.
  //   2.  A reader never finds a freed large slot.
  //   3.  Threads that box the same hosts get the same boxes.

  const std::vector<HeapMode> Modes = supportedModes();
  if (Modes.empty()) {
    GTEST_SKIP() << "this host supports no heap address mode";
  }

  // Threads allocate and free slots of all kinds.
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
  //   4.  A struct that the module cannot own reports RefHeapFull.
  //   5.  A failed registration leaves no name in the store.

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

  // A struct that the module cannot own reports RefHeapFull.
  {
    DataModule Mod("data"sv);
    ASSERT_TRUE(Mod.addHostFunc("nop"sv, std::make_unique<NopHost>()));
    ASSERT_TRUE(Mod.newStruct(0, 16));
    ASSERT_TRUE(Mod.newStruct(0, 16));
    AllowedNews = 0;
    auto Failed = Mod.newStruct(0, 16);
    AllowedNews = -1;
    ASSERT_FALSE(Failed);
    EXPECT_EQ(Failed.error(), ErrCode::Value::RefHeapFull);
    ASSERT_TRUE(Mod.newStruct(0, 16));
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

  // Without a heap, the mode and the extern boxes report errors.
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
#else
  GTEST_SKIP() << "the address space limit needs Linux";
#endif
}

} // namespace
