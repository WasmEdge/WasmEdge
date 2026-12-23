// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "runtime/refheap.h"
#include "runtime/typetable.h"

#include "common/config.h"
#include "common/spdlog.h"
#include "common/types.h"
#include "gc/controller.h"
#include "system/allocator.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <memory>
#include <new>
#include <string_view>

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif
#if !WASMEDGE_OS_WINDOWS && defined(HAVE_MMAP)
#include <unistd.h>
#endif

using namespace std::literals;

namespace WasmEdge {
namespace Runtime {

namespace {

constexpr uint32_t kBlockShift = 16;
constexpr uint32_t kBlockMask = RefHeap::kBlockSize - 1;
constexpr uint32_t kMaxSmallSize = UINT32_C(1) << 15;
/// Words of the live bits of a block. The reserved bits take as many more.
constexpr uint32_t kBitmapWords = RefHeap::kBlockSize / 32 / 64;
constexpr uint64_t k4G = UINT64_C(1) << 32;
constexpr uint32_t kChunkGuard = 65536;
constexpr uint32_t kBlocksPerChunk = RefHeap::kChunkSize / RefHeap::kBlockSize;
constexpr uint32_t kMaxGeneration = UINT32_MAX;
// Object offsets in a block and in a chunk.
constexpr uint32_t kBlockUnits = RefHeap::kBlockSize >> RefHeap::kObjectShift;
constexpr uint32_t kChunkUnits = RefHeap::kChunkSize >> RefHeap::kObjectShift;

// Index of the lowest set bit of `V`, which is not zero.
uint32_t getLowestSetBit(uint64_t V) noexcept {
#if defined(_MSC_VER) && !defined(__clang__)
  unsigned long Idx = 0;
  if (_BitScanForward(&Idx, static_cast<unsigned long>(V))) {
    return static_cast<uint32_t>(Idx);
  }
  _BitScanForward(&Idx, static_cast<unsigned long>(V >> 32));
  return static_cast<uint32_t>(Idx) + 32;
#else
  return static_cast<uint32_t>(__builtin_ctzll(V));
#endif
}

// Binary logarithm of `V`, which is not zero, rounded down.
uint32_t getLog2(uint32_t V) noexcept {
  uint32_t Log = 0;
  while ((V >>= 1) != 0) {
    ++Log;
  }
  return Log;
}

// Index of the slot of `SlotSize` bytes at `Off` in its block.
uint32_t getSlotIndex(uint32_t Off, uint32_t SlotSize) noexcept {
  return SlotSize <= kMaxSmallSize ? (Off & kBlockMask) / SlotSize : 0;
}

// Whether the host protects and discards memory in units that divide a block.
// The guards and the discards of the heap work on whole blocks.
bool hasBlockAlignedPages() noexcept {
#if WASMEDGE_OS_WINDOWS
  return true;
#elif defined(HAVE_MMAP)
  const long PageSize = ::sysconf(_SC_PAGESIZE);
  return PageSize > 0 &&
         RefHeap::kBlockSize % static_cast<unsigned long>(PageSize) == 0;
#else
  return false;
#endif
}

} // namespace

HeapMode RefHeap::getDefaultMode() noexcept {
#if defined(WASMEDGE_REFHEAP_FORCE_CHUNK_MODE)
  return HeapMode::Chunk;
#else
  return isModeSupported(HeapMode::Flat) ? HeapMode::Flat : HeapMode::Chunk;
#endif
}

bool RefHeap::tryConstruct(void (*Fn)(void *), void *Data) noexcept {
  return Allocator::tryAllocate(Fn, Data);
}

bool RefHeap::isModeSupported(HeapMode M) noexcept {
  if (!hasBlockAlignedPages()) {
    return false;
  }
  if (M == HeapMode::Chunk) {
#if WASMEDGE_OS_WINDOWS || defined(HAVE_MMAP)
    return true;
#else
    return false;
#endif
  }
#if WASMEDGE_ALLOCATOR_IS_STABLE
  return sizeof(void *) == 8;
#else
  return false;
#endif
}

RefHeap::RefHeap(const Limits &L)
    : Mode(L.Mode), DataBlocks(static_cast<uint32_t>(
                        std::min(L.DataBytes, k4G) / kBlockSize)),
      Blocks(new (std::nothrow) Block[DataBlocks]()), DataTop(1),
      DataCommitted(0) {
  for (uint32_t I = 0; I < kPartCount; ++I) {
    const auto Kind =
        static_cast<HeapKind>(static_cast<uint32_t>(HeapKind::Function) + I);
    Parts[I].Base = getPartBase(Kind);
    Parts[I].Stride = getSlotStride(Kind);
    Parts[I].Limit = static_cast<uint32_t>(
        std::min<uint64_t>(L.PartBytes >> kObjectShift, getPartSize(Kind)) &
        ~uint64_t(kBlockUnits - 1));
  }
}

Expect<std::unique_ptr<RefHeap>> RefHeap::create(const Limits &L) noexcept {
  if (!isModeSupported(L.Mode)) {
    return Unexpect(ErrCode::Value::RefHeapUnsupported);
  }
  std::unique_ptr<RefHeap> Heap;
  try {
    Heap.reset(new RefHeap(L));
  } catch (const std::bad_alloc &) {
    return Unexpect(ErrCode::Value::RefHeapFull);
  }
  if (!Heap->Blocks) {
    return Unexpect(ErrCode::Value::RefHeapFull);
  }
  if (L.Mode == HeapMode::Flat) {
#if WASMEDGE_ALLOCATOR_IS_STABLE
    Heap->DataBase = Allocator::allocate(0);
    Heap->ObjectBase = Allocator::allocate(0);
#endif
    if (Heap->DataBase == nullptr || Heap->ObjectBase == nullptr) {
      return Unexpect(ErrCode::Value::RefHeapFull);
    }
    Heap->initDescriptor();
    return Heap;
  }
  Heap->DataTable.reset(new (std::nothrow) std::atomic<uint8_t *>[kChunkCount]);
  Heap->ObjectTable.reset(new (std::nothrow)
                              std::atomic<uint8_t *>[kObjectChunkCount]);
  Heap->NoAccess = Allocator::allocate_chunk(kChunkSize + kChunkGuard);
  if (!Heap->DataTable || !Heap->ObjectTable || Heap->NoAccess == nullptr ||
      !Allocator::set_chunk_no_access(Heap->NoAccess,
                                      kChunkSize + kChunkGuard)) {
    return Unexpect(ErrCode::Value::RefHeapFull);
  }
  for (uint32_t I = 0; I < kChunkCount; ++I) {
    std::atomic_init(&Heap->DataTable[I], Heap->NoAccess);
  }
  for (uint32_t I = 0; I < kObjectChunkCount; ++I) {
    std::atomic_init(&Heap->ObjectTable[I], Heap->NoAccess);
  }
  Heap->initDescriptor();
  return Heap;
}

void RefHeap::initDescriptor() noexcept {
  auto &P = Parts[getPartIndex(HeapKind::Function)];
  Desc.ObjectBase = Mode == HeapMode::Flat ? ObjectBase : nullptr;
  Desc.ObjectTable = Mode == HeapMode::Chunk ? ObjectTable.get() : nullptr;
  Desc.FuncTop = &P.Top;
}

namespace {
std::atomic<RefHeap *> GlobalHeap = nullptr;
std::mutex GlobalHeapMutex;
} // namespace

Expect<RefHeap *> RefHeap::tryGetGlobal() noexcept {
  if (auto *Heap = GlobalHeap.load(std::memory_order_acquire)) {
    return Heap;
  }
  std::unique_lock Lock(GlobalHeapMutex);
  if (auto *Heap = GlobalHeap.load(std::memory_order_relaxed)) {
    return Heap;
  }
  auto Res = create(Limits{});
  if (!Res && getDefaultMode() == HeapMode::Flat &&
      isModeSupported(HeapMode::Chunk)) {
    Limits L;
    L.Mode = HeapMode::Chunk;
    Res = create(L);
  }
  if (!Res) {
    return Unexpect(Res);
  }
  try {
    (*Res)->Ctrl =
        std::make_unique<GC::Controller>(**Res, GC::CycleAdmission::Closed);
  } catch (const std::bad_alloc &) {
    return Unexpect(ErrCode::Value::RuntimeInitFailed);
  }
  auto *Heap = Res->release();
#ifdef WASMEDGE_GC_STAGE1_UNRELEASABLE
  spdlog::warn("This is an unreleasable build of the stage 1 garbage "
               "collector. It has a known memory-safety gap, and it is not "
               "for distribution."sv);
#endif
  GlobalHeap.store(Heap, std::memory_order_release);
  return Heap;
}

RefHeap *RefHeap::getGlobal() noexcept {
  if (auto Heap = tryGetGlobal()) {
    return *Heap;
  }
  return nullptr;
}

Expect<HeapMode> RefHeap::getGlobalMode() noexcept {
  EXPECTED_TRY(const auto *Heap, tryGetGlobal());
  return Heap->getMode();
}

bool RefHeap::attachGlobal(RefHeap *Heap) noexcept {
  if (Heap == nullptr || !isModeSupported(Heap->getMode())) {
    return false;
  }
  std::unique_lock Lock(GlobalHeapMutex);
  auto *Current = GlobalHeap.load(std::memory_order_relaxed);
  if (Current == nullptr) {
    GlobalHeap.store(Heap, std::memory_order_release);
    return true;
  }
  return Current == Heap;
}

bool RefHeap::attachGlobal(RefHeap *Heap, CanonicalTypeTable *Types) noexcept {
  if (Heap == nullptr || !isModeSupported(Heap->getMode())) {
    return false;
  }
  std::unique_lock Lock(GlobalHeapMutex);
  auto *Current = GlobalHeap.load(std::memory_order_relaxed);
  if ((Current != nullptr && Current != Heap) ||
      !CanonicalTypeTable::attachGlobal(Types)) {
    return false;
  }
  GlobalHeap.store(Heap, std::memory_order_release);
  return true;
}

RefHeap::~RefHeap() noexcept {
  Ctrl.reset();
  for (uint32_t B = 0; Blocks && B < DataBlocks; ++B) {
    delete[] Blocks[B].LiveBits.load(std::memory_order_relaxed);
  }
  if (DataBase != nullptr) {
    Allocator::release(DataBase, 0);
  }
  if (ObjectBase != nullptr) {
    Allocator::release(ObjectBase, 0);
  }
  for (const auto &[Host, E] : Extents) {
    Allocator::release_chunk(reinterpret_cast<uint8_t *>(Host),
                             E.Size + kChunkGuard);
  }
  if (NoAccess != nullptr) {
    Allocator::release_chunk(NoAccess, kChunkSize + kChunkGuard);
  }
}

bool RefHeap::mapChunks(bool Object, uint64_t RawOff, uint32_t Count) noexcept {
  const uint64_t Bytes = static_cast<uint64_t>(Count) * kChunkSize;
  if (Bytes + kChunkGuard >
      static_cast<uint64_t>(std::numeric_limits<std::ptrdiff_t>::max())) {
    return false;
  }
  uint8_t *Host = Allocator::allocate_chunk(Bytes + kChunkGuard);
  if (Host == nullptr) {
    return false;
  }
  if (!Allocator::set_chunk_no_access(Host + Bytes, kChunkGuard)) {
    Allocator::release_chunk(Host, Bytes + kChunkGuard);
    return false;
  }
  try {
    std::unique_lock Lock(ExtentMutex);
    Extents.emplace(reinterpret_cast<uintptr_t>(Host),
                    Extent{RawOff, Bytes, Object});
  } catch (const std::bad_alloc &) {
    Allocator::release_chunk(Host, Bytes + kChunkGuard);
    return false;
  }
  auto *Table = Object ? ObjectTable.get() : DataTable.get();
  for (uint32_t I = 0; I < Count; ++I) {
    Table[(RawOff >> kChunkShift) + I].store(Host + I * uint64_t(kChunkSize),
                                             std::memory_order_release);
  }
  return true;
}

std::optional<uint64_t> RefHeap::findRawOffset(uintptr_t Addr,
                                               bool &Object) const noexcept {
  std::shared_lock Lock(ExtentMutex);
  auto It = Extents.upper_bound(Addr);
  if (It == Extents.begin()) {
    return std::nullopt;
  }
  --It;
  const uint64_t Delta = Addr - It->first;
  if (Delta >= It->second.Size) {
    return std::nullopt;
  }
  Object = It->second.Object;
  return It->second.RawOff + Delta;
}

uint32_t RefHeap::getClassIndex(uint64_t Size) noexcept {
  uint32_t Shift = kMinClassShift;
  while ((UINT64_C(1) << Shift) < Size) {
    ++Shift;
  }
  return Shift - kMinClassShift;
}

void RefHeap::initHeader(uint8_t *Slot, HeapKind Kind, uint32_t Off,
                         uint32_t TypeId, uint16_t State) noexcept {
  auto *Header = reinterpret_cast<HeapHeader *>(Slot);
  Header->Kind = Kind;
  Header->State.store(State, std::memory_order_relaxed);
  Header->SelfOffset = Off;
  Header->TypeId = TypeId;
  Header->RefCount.store(1, std::memory_order_relaxed);
  Header->AllNext = 0;
  Header->GrayNext = 0;
}

void RefHeap::endLive(uint64_t Off) noexcept {
  auto *Header =
      reinterpret_cast<HeapHeader *>(getObjectAddr(getSlotOffset(Off)));
  Header->Generation.store(0, std::memory_order_release);
}

Expect<uint64_t> RefHeap::allocate(HeapKind Kind, uint64_t Size) noexcept {
  if (isObjectKind(Kind)) {
    if (Size > getSlotSize(Kind)) {
      return Unexpect(ErrCode::Value::RefHeapFull);
    }
    auto Slot = reserveObject(Kind);
    if (!Slot) {
      return Unexpect(toErrCode(Slot.error()));
    }
    const uint64_t Off = Slot->getOffset();
    commitObject(std::move(*Slot));
    return Off;
  }
  if (Kind == HeapKind::Struct || Kind == HeapKind::Array) {
    Size = std::max<uint64_t>(Size, sizeof(HeapHeader));
    auto Slot = reserveData(Kind, 0, 0, Size - sizeof(HeapHeader));
    if (!Slot) {
      return Unexpect(toErrCode(Slot.error()));
    }
    const uint64_t Off = Slot->getOffset();
    commitData(std::move(*Slot));
    return Off;
  }
  return Unexpect(ErrCode::Value::RefHeapFull);
}

Expected<RefHeap::ObjectReservation, AllocFailure>
RefHeap::reserveObject(HeapKind Kind) noexcept {
  assuming(isObjectKind(Kind));
  auto &P = Parts[getPartIndex(Kind)];
  if (P.Stride > P.Limit) {
    return Unexpected<AllocFailure>(AllocFailure::Impossible);
  }
  std::unique_lock Lock(P.Mutex);
  uint32_t Rel;
  bool Fresh = false;
  if (P.FreeHead != kNoFreeSlot) {
    Rel = P.FreeHead;
    P.FreeHead =
        reinterpret_cast<HeapHeader *>(getObjectAddr(P.Base + Rel))->TypeId;
  } else {
    Rel = P.Top.load(std::memory_order_relaxed);
    if (static_cast<uint64_t>(Rel) + P.Stride > P.Limit) {
      return Unexpected<AllocFailure>(AllocFailure::Capacity);
    }
    if (Rel + P.Stride > P.Committed) {
      const uint64_t PartPos = getObjectPos(P.Base);
      if (Mode == HeapMode::Flat) {
        const uint32_t BlockCount = P.Committed / kBlockUnits;
        if (Allocator::resize(ObjectBase + PartPos, BlockCount,
                              BlockCount + 1) == nullptr) {
          return Unexpected<AllocFailure>(AllocFailure::System);
        }
        P.Committed += kBlockUnits;
      } else {
        if (!mapChunks(true,
                       PartPos +
                           (static_cast<uint64_t>(P.Committed) << kObjectShift),
                       1)) {
          return Unexpected<AllocFailure>(AllocFailure::System);
        }
        P.Committed += kChunkUnits;
      }
    }
    Fresh = true;
  }
  const uint32_t SlotOff = P.Base + Rel;
  uint8_t *Slot = getObjectAddr(SlotOff);
  auto *Header = reinterpret_cast<HeapHeader *>(Slot);
  if (Fresh) {
    new (Slot) HeapHeader();
    Header->Length = 0;
  }
  initHeader(Slot, Kind, SlotOff, 0, kReservedFlag);
  const uint32_t Generation = ++Header->Length;
  if (Fresh) {
    P.Top.store(Rel + P.Stride, std::memory_order_release);
  }
  return ObjectReservation(this, DataView{Slot, getSlotSize(Kind)},
                           makeWord(SlotOff, Generation));
}

void RefHeap::commitObject(ObjectReservation &&Slot) noexcept {
  assuming(Slot.Heap == this);
  Slot.Heap = nullptr;
  auto &Header = Slot.View.getHeader();
  Header.State.fetch_and(static_cast<uint16_t>(~kReservedFlag),
                         std::memory_order_relaxed);
  Header.Generation.store(Header.Length, std::memory_order_release);
}

void RefHeap::rollbackObject(const DataView &View) noexcept {
  auto &P = Parts[getPartIndex(View.getHeader().Kind)];
  std::unique_lock Lock(P.Mutex);
  releaseObject(P, View.Slot);
}

bool RefHeap::prepareBitmap(uint32_t Start) noexcept {
  auto &Blk = Blocks[Start];
  if (Blk.LiveBits.load(std::memory_order_relaxed) != nullptr) {
    return true;
  }
  auto *Bits = new (std::nothrow) std::atomic<uint64_t>[2 * kBitmapWords];
  if (Bits == nullptr) {
    return false;
  }
  for (uint32_t I = 0; I < 2 * kBitmapWords; ++I) {
    std::atomic_init(&Bits[I], UINT64_C(0));
  }
  Blk.LiveBits.store(Bits, std::memory_order_release);
  return true;
}

Expected<uint32_t, AllocFailure> RefHeap::takeBlocks(uint32_t Count) noexcept {
  if (const uint32_t Start = findRun(Count); Start != 0) {
    if (!prepareBitmap(Start)) {
      return Unexpected<AllocFailure>(AllocFailure::System);
    }
    const uint32_t Have = Blocks[Start].Used - Start + 1;
    unlinkRun(Start);
    if (Have > Count) {
      linkRun(Start + Count, Have - Count);
    }
    return Start;
  }
  uint32_t Start = DataTop;
  const bool Grow = static_cast<uint64_t>(Start) + Count > DataCommitted;
  if (Grow && Mode == HeapMode::Chunk && Start < DataCommitted) {
    Start = DataCommitted;
  }
  if (static_cast<uint64_t>(Start) + Count > DataBlocks) {
    return Unexpected<AllocFailure>(AllocFailure::Capacity);
  }
  if (!prepareBitmap(Start)) {
    return Unexpected<AllocFailure>(AllocFailure::System);
  }
  if (Grow) {
    if (Mode == HeapMode::Flat) {
      if (Allocator::resize(DataBase, DataCommitted, Start + Count) ==
          nullptr) {
        return Unexpected<AllocFailure>(AllocFailure::System);
      }
      DataCommitted = Start + Count;
    } else {
      const uint32_t First = DataCommitted / kBlocksPerChunk;
      const uint32_t End =
          (Start + Count + kBlocksPerChunk - 1) / kBlocksPerChunk;
      if (!mapChunks(false, First << kChunkShift, End - First)) {
        return Unexpected<AllocFailure>(AllocFailure::System);
      }
      if (DataTop < Start) {
        addRun(DataTop, Start - DataTop);
      }
      DataCommitted = End * kBlocksPerChunk;
    }
  }
  DataTop = Start + Count;
  return Start;
}

bool RefHeap::isAdjacent(uint32_t First, uint32_t Count,
                         uint32_t Next) const noexcept {
  return First + Count == Next &&
         reinterpret_cast<uintptr_t>(getDataAddr(First << kBlockShift)) +
                 (static_cast<uintptr_t>(Count) << kBlockShift) ==
             reinterpret_cast<uintptr_t>(getDataAddr(Next << kBlockShift));
}

uint32_t *RefHeap::getList(uint32_t BlockIdx, BlockState State) noexcept {
  const auto GetClass = [&]() noexcept {
    return getClassIndex(static_cast<uint32_t>(
        Blocks[BlockIdx].Info.load(std::memory_order_relaxed)));
  };
  switch (State) {
  case BlockState::Partial:
    return &PartialBlocks[GetClass()];
  case BlockState::ReservedFull:
    return &ReservedFullBlocks[GetClass()];
  case BlockState::Full:
    return &FullBlocks[GetClass()];
  case BlockState::Returned:
    return &ReturnedRuns;
  default:
    return nullptr;
  }
}

void RefHeap::linkBlock(uint32_t &Head, uint32_t BlockIdx) noexcept {
  auto &Blk = Blocks[BlockIdx];
  Blk.Prev = 0;
  Blk.Next = Head;
  if (Head != 0) {
    Blocks[Head].Prev = BlockIdx;
  }
  Head = BlockIdx;
}

void RefHeap::unlinkBlock(uint32_t &Head, uint32_t BlockIdx) noexcept {
  auto &Blk = Blocks[BlockIdx];
  (Blk.Prev != 0 ? Blocks[Blk.Prev].Next : Head) = Blk.Next;
  if (Blk.Next != 0) {
    Blocks[Blk.Next].Prev = Blk.Prev;
  }
  Blk.Prev = 0;
  Blk.Next = 0;
}

void RefHeap::moveBlock(uint32_t BlockIdx, BlockState State) noexcept {
  auto &Blk = Blocks[BlockIdx];
  if (Blk.State == State) {
    return;
  }
  if (auto *List = getList(BlockIdx, Blk.State)) {
    unlinkBlock(*List, BlockIdx);
  }
  Blk.State = State;
  if (auto *List = getList(BlockIdx, State)) {
    linkBlock(*List, BlockIdx);
  }
}

uint32_t RefHeap::findRun(uint32_t Count) const noexcept {
  for (uint32_t Bin = getLog2(Count); Bin < kRunBinCount; ++Bin) {
    uint32_t Best = 0;
    uint32_t BestCount = UINT32_MAX;
    for (uint32_t B = RunBins[Bin]; B != 0; B = Blocks[B].Next) {
      const uint32_t Have = Blocks[B].Used - B + 1;
      if (Have == Count) {
        return B;
      }
      if (Have > Count && Have < BestCount) {
        Best = B;
        BestCount = Have;
      }
    }
    if (Best != 0) {
      return Best;
    }
  }
  return 0;
}

void RefHeap::linkRun(uint32_t Start, uint32_t Count) noexcept {
  const uint32_t Last = Start + Count - 1;
  Blocks[Start].State = BlockState::Free;
  Blocks[Last].State = BlockState::Free;
  Blocks[Start].Used = Last;
  Blocks[Last].Used = Start;
  linkBlock(RunBins[getLog2(Count)], Start);
}

void RefHeap::unlinkRun(uint32_t Start) noexcept {
  const uint32_t Last = Blocks[Start].Used;
  unlinkBlock(RunBins[getLog2(Last - Start + 1)], Start);
  Blocks[Start].State = BlockState::None;
  Blocks[Last].State = BlockState::None;
  Blocks[Start].Used = 0;
  Blocks[Last].Used = 0;
}

void RefHeap::addRun(uint32_t Start, uint32_t Count) noexcept {
  const uint32_t Next = Start + Count;
  if (Next < DataBlocks && Blocks[Next].State == BlockState::Free &&
      isAdjacent(Start, Count, Next)) {
    Count += Blocks[Next].Used - Next + 1;
    unlinkRun(Next);
  }
  if (Blocks[Start - 1].State == BlockState::Free) {
    const uint32_t Prev = Blocks[Start - 1].Used;
    if (isAdjacent(Prev, Start - Prev, Start)) {
      unlinkRun(Prev);
      Count += Start - Prev;
      Start = Prev;
    }
  }
  linkRun(Start, Count);
}

void RefHeap::setupBlocks(uint32_t Start, uint32_t Count,
                          uint32_t SlotSize) noexcept {
  for (uint32_t B = Start; B < Start + Count; ++B) {
    Blocks[B].Info.store((static_cast<uint64_t>(Start) << 32) | SlotSize,
                         std::memory_order_release);
  }
  moveBlock(Start, SlotSize <= kMaxSmallSize ? BlockState::Partial
                                             : BlockState::Large);
}

Expected<RefHeap::DataReservation, AllocFailure>
RefHeap::reserveData(HeapKind Kind, uint32_t TypeId, uint32_t Length,
                     uint64_t Bytes) noexcept {
  assuming(Kind == HeapKind::Struct || Kind == HeapKind::Array);
  if (Bytes > k4G) {
    return Unexpected<AllocFailure>(AllocFailure::Impossible);
  }
  const uint64_t Size = sizeof(HeapHeader) + Bytes;
  const uint64_t Count = (Size + kBlockSize - 1) / kBlockSize;
  // No slot uses the block 0.
  if (Count >= DataBlocks) {
    return Unexpected<AllocFailure>(AllocFailure::Impossible);
  }
  const bool Small = Size <= kMaxSmallSize;
  const uint32_t Class = Small ? getClassIndex(Size) : 0;
  const uint32_t SlotSize = Small ? UINT32_C(1) << (Class + kMinClassShift)
                                  : static_cast<uint32_t>(Count * kBlockSize);
  const uint64_t Limit = DataLimit.load(std::memory_order_relaxed);
  if (SlotSize > Limit) {
    return Unexpected<AllocFailure>(AllocFailure::Impossible);
  }
  uint32_t Off;
  uint32_t Generation;
  {
    std::unique_lock Lock(DataMutex);
    const uint64_t Usage = DataUsage.load(std::memory_order_relaxed) + SlotSize;
    if (Usage > Limit) {
      return Unexpected<AllocFailure>(AllocFailure::Capacity);
    }
    uint32_t B;
    uint32_t SlotIdx = 0;
    if (Small) {
      const uint32_t SlotCount = kBlockSize / SlotSize;
      if (PartialBlocks[Class] == 0) {
        EXPECTED_TRY(const uint32_t Start, takeBlocks(1));
        setupBlocks(Start, 1, SlotSize);
      }
      B = PartialBlocks[Class];
      const auto *Bits = Blocks[B].LiveBits.load(std::memory_order_relaxed);
      uint32_t Word = 0;
      uint64_t Free = 0;
      for (; Word * 64 < SlotCount; ++Word) {
        Free = ~(Bits[Word].load(std::memory_order_relaxed) |
                 Bits[kBitmapWords + Word].load(std::memory_order_relaxed));
        if (SlotCount - Word * 64 < 64) {
          Free &= (UINT64_C(1) << (SlotCount - Word * 64)) - 1;
        }
        if (Free != 0) {
          break;
        }
      }
      assuming(Free != 0);
      SlotIdx = Word * 64 + getLowestSetBit(Free);
      ++Blocks[B].Reserved;
      if (++Blocks[B].Used == SlotCount) {
        moveBlock(B, BlockState::ReservedFull);
      }
    } else {
      EXPECTED_TRY(B, takeBlocks(static_cast<uint32_t>(Count)));
      setupBlocks(B, static_cast<uint32_t>(Count), SlotSize);
    }
    Blocks[B]
        .LiveBits.load(std::memory_order_relaxed)[kBitmapWords + SlotIdx / 64]
        .fetch_or(UINT64_C(1) << (SlotIdx % 64), std::memory_order_relaxed);
    auto &Last = Blocks[B].Generation;
    Last = Last == kMaxGeneration ? 1 : Last + 1;
    Generation = Last;
    Off = (B << kBlockShift) + SlotIdx * SlotSize;
    DataUsage.store(Usage, std::memory_order_relaxed);
  }
  uint8_t *Slot = getDataAddr(Off);
  new (Slot) HeapHeader();
  initHeader(Slot, Kind, Off, TypeId, 0);
  auto *Header = reinterpret_cast<HeapHeader *>(Slot);
  Header->Length = Length;
  Header->Generation.store(Generation, std::memory_order_release);
  return DataReservation(this, DataView{Slot, SlotSize},
                         makeWord(Off, Generation));
}

void RefHeap::commitData(DataReservation &&Slot) noexcept {
  assuming(Slot.Heap == this);
  Slot.Heap = nullptr;
  const uint32_t Off = getSlotOffset(Slot.Off);
  const uint32_t B = Off >> kBlockShift;
  const uint32_t SlotIdx = getSlotIndex(Off, Slot.View.Size);
  const uint64_t Mask = UINT64_C(1) << (SlotIdx % 64);
  auto &Blk = Blocks[B];
  auto *Bits = Blk.LiveBits.load(std::memory_order_relaxed);
  Bits[SlotIdx / 64].fetch_or(Mask, std::memory_order_release);
  std::unique_lock Lock(DataMutex);
  Bits[kBitmapWords + SlotIdx / 64].fetch_and(~Mask, std::memory_order_relaxed);
  if (Slot.View.Size <= kMaxSmallSize && --Blk.Reserved == 0 &&
      Blk.State == BlockState::ReservedFull) {
    moveBlock(B, BlockState::Full);
  }
}

void RefHeap::rollbackData(const DataView &View) noexcept {
  const uint32_t Off = View.getHeader().SelfOffset;
  const uint32_t B = Off >> kBlockShift;
  const uint32_t SlotIdx = getSlotIndex(Off, View.Size);
  const uint64_t Mask = UINT64_C(1) << (SlotIdx % 64);
  std::unique_lock Lock(DataMutex);
  auto *Bits = Blocks[B].LiveBits.load(std::memory_order_relaxed);
  auto &Reserved = Bits[kBitmapWords + SlotIdx / 64];
  if ((Reserved.load(std::memory_order_relaxed) & Mask) == 0 ||
      (Bits[SlotIdx / 64].load(std::memory_order_relaxed) & Mask) != 0) {
    return;
  }
  Reserved.fetch_and(~Mask, std::memory_order_relaxed);
  if (View.Size <= kMaxSmallSize) {
    --Blocks[B].Reserved;
  }
  retireData(View.Slot, B, View.Size);
}

bool RefHeap::isLiveObject(uint64_t Off) const noexcept {
  return findDataSlot(Off).has_value();
}

std::optional<RefHeap::SlotRecord>
RefHeap::findDataSlot(uint64_t Off) const noexcept {
  const auto Slot = findDataSlotAt(getSlotOffset(Off));
  if (!Slot || reinterpret_cast<const HeapHeader *>(Slot->Addr)
                       ->Generation.load(std::memory_order_acquire) !=
                   RefHeap::getGeneration(Off)) {
    return std::nullopt;
  }
  return Slot;
}

std::optional<RefHeap::SlotRecord>
RefHeap::findDataSlotAt(uint32_t Off) const noexcept {
  if (Off == 0 || (Off & 15) != 0) {
    return std::nullopt;
  }
  const uint32_t B = Off >> kBlockShift;
  if (B >= DataBlocks) {
    return std::nullopt;
  }
  const uint64_t Info = Blocks[B].Info.load(std::memory_order_acquire);
  const auto S = static_cast<uint32_t>(Info);
  if (S == 0) {
    return std::nullopt;
  }
  const uint32_t SlotIdx = getSlotIndex(Off, S);
  if (S <= kMaxSmallSize) {
    if ((Off & kBlockMask) % S != 0) {
      return std::nullopt;
    }
  } else if ((Off & kBlockMask) != 0 || (Info >> 32) != B) {
    return std::nullopt;
  }
  const auto *Bits = Blocks[B].LiveBits.load(std::memory_order_acquire);
  if (Bits == nullptr ||
      ((Bits[SlotIdx / 64].load(std::memory_order_acquire) >> (SlotIdx % 64)) &
       1) == 0) {
    return std::nullopt;
  }
  return SlotRecord{getDataAddr(Off), B, SlotIdx, S};
}

const RefHeap::Part *RefHeap::findSlot(uint32_t Off) const noexcept {
  const auto Kind = getObjectKind(Off);
  if (!Kind) {
    return nullptr;
  }
  const auto &P = Parts[getPartIndex(*Kind)];
  const uint32_t Rel = Off - P.Base;
  if (Rel >= P.Top.load(std::memory_order_acquire) ||
      (Rel & (P.Stride - 1)) != 0) {
    return nullptr;
  }
  return &P;
}

const RefHeap::Part *RefHeap::findPart(uint64_t Off) const noexcept {
  const auto *P = findSlot(getSlotOffset(Off));
  if (P == nullptr) {
    return nullptr;
  }
  const auto *Header =
      reinterpret_cast<const HeapHeader *>(getObjectAddr(getSlotOffset(Off)));
  const uint32_t Generation =
      Header->Generation.load(std::memory_order_acquire);
  if (Generation == 0 || Generation != RefHeap::getGeneration(Off)) {
    return nullptr;
  }
  return P;
}

} // namespace Runtime

Expect<RefVariant> RefVariant::tryMakeExtern(const void *P) noexcept {
  if (P == nullptr) {
    return RefVariant();
  }
  EXPECTED_TRY(auto *Heap, Runtime::RefHeap::tryGetGlobal());
  EXPECTED_TRY(const uint64_t Box, Heap->boxExtern(P));
  return make(Box);
}

RefVariant RefVariant::makeExtern(const void *P) noexcept {
  if (auto Ref = tryMakeExtern(P)) {
    return *Ref;
  }
  return RefVariant();
}

void RefVariant::releaseExtern(const void *P) noexcept {
  if (auto *Heap = Runtime::RefHeap::getGlobal()) {
    Heap->unboxExtern(P);
  }
}

namespace {

void *decodeRef(Runtime::HeapKind Kind, uint64_t Off) noexcept {
  if (!Runtime::RefHeap::isObjectOffset(Off)) {
    return nullptr;
  }
  auto *Heap = Runtime::RefHeap::getGlobal();
  if (Heap == nullptr) {
    return nullptr;
  }
  return Heap->decodeObject(Kind, Off);
}

} // namespace

const void *RefVariant::getExternHost() const noexcept {
  if (!Runtime::RefHeap::isObjectOffset(getOffset())) {
    return nullptr;
  }
  const auto *Heap = Runtime::RefHeap::getGlobal();
  return Heap != nullptr ? Heap->getExternHost(getOffset()) : nullptr;
}

uint64_t RefVariant::encode(const void *P) noexcept {
  if (P == nullptr) {
    return 0;
  }
  auto *Heap = Runtime::RefHeap::getGlobal();
  return Heap != nullptr ? Heap->getOffset(P) : 0;
}

const Runtime::Instance::FunctionInstance *
RefVariant::getFuncInst() const noexcept {
  return static_cast<const Runtime::Instance::FunctionInstance *>(
      decodeRef(Runtime::HeapKind::Function, getOffset()));
}

const Runtime::Instance::ExceptionInstance *
RefVariant::getExceptionInst() const noexcept {
  return static_cast<const Runtime::Instance::ExceptionInstance *>(
      decodeRef(Runtime::HeapKind::Exception, getOffset()));
}

namespace Runtime {

Expect<uint64_t> RefHeap::boxExtern(const void *Host) noexcept {
  if (Host == nullptr) {
    return UINT64_C(0);
  }
  std::unique_lock Lock(BoxMutex);
  if (auto It = Boxes.find(Host); It != Boxes.end()) {
    return It->second;
  }
  EXPECTED_TRY(auto Res, construct<ExternBox>(Host));
  try {
    Boxes.emplace(Host, Res.Off);
  } catch (const std::bad_alloc &) {
    destroy(Res.Ptr, Res.Off);
    return Unexpect(ErrCode::Value::RefHeapFull);
  }
  return Res.Off;
}

void RefHeap::unboxExtern(const void *Host) noexcept {
  std::unique_lock Lock(BoxMutex);
  if (auto It = Boxes.find(Host); It != Boxes.end()) {
    const uint64_t Off = It->second;
    Boxes.erase(It);
    destroy(static_cast<ExternBox *>(decodeObject(HeapKind::ExternBox, Off)),
            Off);
  }
}

const void *RefHeap::getExternHost(uint64_t Off) const noexcept {
  if (decodeObject(HeapKind::ExternBox, Off) == nullptr) {
    return nullptr;
  }
  // The box can end after the check above, so read it under the mutex.
  std::unique_lock Lock(BoxMutex);
  const auto *Box =
      static_cast<const ExternBox *>(decodeObject(HeapKind::ExternBox, Off));
  return Box != nullptr ? Box->Host : nullptr;
}

HeapHeader *RefHeap::getHeader(uint64_t Off) const noexcept {
  if ((Off & kTagI31) != 0) {
    return nullptr;
  }
  if ((Off & kTagObject) != 0) {
    if (findPart(Off) == nullptr) {
      return nullptr;
    }
    return reinterpret_cast<HeapHeader *>(getObjectAddr(getSlotOffset(Off)));
  }
  const auto Slot = findDataSlot(Off);
  return Slot ? reinterpret_cast<HeapHeader *>(Slot->Addr) : nullptr;
}

void *RefHeap::decodeObject(HeapKind Kind, uint64_t Off) const noexcept {
  if (!isObjectKind(Kind)) {
    return nullptr;
  }
  const auto *P = findPart(Off);
  if (P != &Parts[getPartIndex(Kind)]) {
    return nullptr;
  }
  return getObjectAddr(getSlotOffset(Off)) + sizeof(HeapHeader);
}

uint64_t RefHeap::getOffset(const void *Obj) const noexcept {
  const auto Addr = reinterpret_cast<uintptr_t>(Obj) - sizeof(HeapHeader);
  auto CheckObject = [this](uint64_t Pos) noexcept -> uint64_t {
    if ((Pos & (alignof(HeapHeader) - 1)) != 0) {
      return 0;
    }
    const uint32_t Off =
        static_cast<uint32_t>(Pos >> kObjectShift) | kTagObject;
    if (findSlot(Off) == nullptr) {
      return 0;
    }
    const uint32_t Generation =
        reinterpret_cast<const HeapHeader *>(getObjectAddr(Off))
            ->Generation.load(std::memory_order_acquire);
    return Generation != 0 ? makeWord(Off, Generation) : 0;
  };
  auto CheckData = [this](uint32_t Off) noexcept -> uint64_t {
    const auto Slot = findDataSlotAt(Off);
    if (!Slot) {
      return 0;
    }
    return makeWord(Off, reinterpret_cast<const HeapHeader *>(Slot->Addr)
                             ->Generation.load(std::memory_order_acquire));
  };
  if (Mode == HeapMode::Chunk) {
    bool Object = false;
    const auto Pos = findRawOffset(Addr, Object);
    if (!Pos) {
      return 0;
    }
    return Object ? CheckObject(*Pos) : CheckData(static_cast<uint32_t>(*Pos));
  }
  const auto ObjDelta =
      static_cast<uint64_t>(Addr - reinterpret_cast<uintptr_t>(ObjectBase));
  if (ObjDelta < k4G << kObjectShift) {
    return CheckObject(ObjDelta);
  }
  const auto DataDelta =
      static_cast<uint64_t>(Addr - reinterpret_cast<uintptr_t>(DataBase));
  if (DataDelta < static_cast<uint64_t>(DataBlocks) * kBlockSize) {
    return CheckData(static_cast<uint32_t>(DataDelta));
  }
  return 0;
}

Expect<RefHeap::DataView> RefHeap::getDataView(uint64_t Off,
                                               HeapKind Kind) const noexcept {
  const auto Slot = findDataSlot(Off);
  if (!Slot || reinterpret_cast<const HeapHeader *>(Slot->Addr)->Kind != Kind) {
    return Unexpect(ErrCode::Value::MemoryOutOfBounds);
  }
  return DataView{Slot->Addr, Slot->SlotSize};
}

void RefHeap::free(uint64_t Off) noexcept {
  if (isObjectOffset(Off)) {
    freeObject(Off);
  } else if (isDataOffset(Off)) {
    std::unique_lock Lock(DataMutex);
    if (const auto Found = findDataSlot(Off)) {
      endData(*Found);
      releasePending();
      drainReturned();
    }
  }
}

void RefHeap::freeObject(uint64_t Off) noexcept {
  const uint32_t SlotOff = getSlotOffset(Off);
  const auto *Found = findSlot(SlotOff);
  if (Found == nullptr) {
    return;
  }
  auto &P = Parts[Found - Parts];
  std::unique_lock Lock(P.Mutex);
  uint8_t *Slot = getObjectAddr(SlotOff);
  auto *Header = reinterpret_cast<HeapHeader *>(Slot);
  if (Header->Kind == HeapKind::Free ||
      Header->Length != RefHeap::getGeneration(Off) ||
      (Header->State.load(std::memory_order_relaxed) & kReservedFlag) != 0) {
    return;
  }
  releaseObject(P, Slot);
}

void RefHeap::releaseObject(Part &P, uint8_t *Slot) noexcept {
  auto *Header = reinterpret_cast<HeapHeader *>(Slot);
  Header->Generation.store(0, std::memory_order_release);
  Header->Kind = HeapKind::Free;
  Header->State.store(0, std::memory_order_relaxed);
  std::memset(Slot + sizeof(HeapHeader), 0,
              (P.Stride << kObjectShift) - sizeof(HeapHeader));
  if (Header->Length != kMaxGeneration) {
    Header->TypeId = P.FreeHead;
    P.FreeHead = Header->SelfOffset - P.Base;
  }
}

void RefHeap::sweepFree(uint32_t SlotOff) noexcept {
  std::unique_lock Lock(DataMutex);
  if (const auto Found = findDataSlotAt(SlotOff)) {
    endData(*Found);
  }
}

void RefHeap::finishSweep() noexcept {
  std::unique_lock Lock(DataMutex);
  releasePending();
  drainReturned();
}

void RefHeap::endData(const SlotRecord &Found) noexcept {
  const auto [Slot, BlockIdx, SlotIdx, SlotSize] = Found;
  auto *Bits = Blocks[BlockIdx].LiveBits.load(std::memory_order_relaxed);
  Bits[SlotIdx / 64].fetch_and(~(UINT64_C(1) << (SlotIdx % 64)),
                               std::memory_order_acq_rel);
  retireData(Slot, BlockIdx, SlotSize);
}

void RefHeap::retireData(uint8_t *Slot, uint32_t BlockIdx,
                         uint32_t SlotSize) noexcept {
  std::destroy_at(reinterpret_cast<HeapHeader *>(Slot));
  DataUsage.store(DataUsage.load(std::memory_order_relaxed) - SlotSize,
                  std::memory_order_relaxed);
  if (SlotSize <= kMaxSmallSize) {
    std::memset(Slot, 0, SlotSize);
  } else {
    switch (Pages.Reset(Slot, SlotSize)) {
    case Allocator::ResetResult::Zeroed:
      break;
    case Allocator::ResetResult::Unchanged:
      std::memset(Slot, 0, SlotSize);
      break;
    case Allocator::ResetResult::Decommitted:
      Blocks[BlockIdx].Used = DecommittedHead;
      DecommittedHead = BlockIdx;
      return;
    }
  }
  releaseData(BlockIdx, SlotSize);
}

void RefHeap::releaseData(uint32_t BlockIdx, uint32_t SlotSize) noexcept {
  if (SlotSize > kMaxSmallSize || --Blocks[BlockIdx].Used == 0) {
    moveBlock(BlockIdx, BlockState::Returned);
  } else {
    moveBlock(BlockIdx, BlockState::Partial);
  }
}

void RefHeap::releasePending() noexcept {
  uint32_t *Link = &DecommittedHead;
  while (*Link != 0) {
    const uint32_t BlockIdx = *Link;
    auto &Blk = Blocks[BlockIdx];
    const auto SlotSize =
        static_cast<uint32_t>(Blk.Info.load(std::memory_order_relaxed));
    if (!Pages.Recommit(getDataAddr(BlockIdx << kBlockShift), SlotSize)) {
      Link = &Blk.Used;
      continue;
    }
    *Link = Blk.Used;
    Blk.Used = 0;
    releaseData(BlockIdx, SlotSize);
  }
}

void RefHeap::drainReturned() noexcept {
  while (ReturnedRuns != 0) {
    const uint32_t Start = ReturnedRuns;
    const auto SlotSize = static_cast<uint32_t>(
        Blocks[Start].Info.load(std::memory_order_relaxed));
    const uint32_t Count = std::max(SlotSize / kBlockSize, UINT32_C(1));
    moveBlock(Start, BlockState::None);
    for (uint32_t B = Start; B < Start + Count; ++B) {
      Blocks[B].Info.store(0, std::memory_order_release);
    }
    addRun(Start, Count);
  }
}

} // namespace Runtime
} // namespace WasmEdge

bool wasmedge_refheap_attach(void *Heap, void *Types) noexcept {
  using namespace WasmEdge::Runtime;
  return RefHeap::attachGlobal(static_cast<RefHeap *>(Heap),
                               static_cast<CanonicalTypeTable *>(Types));
}
