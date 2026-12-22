// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "runtime/refheap.h"
#include "runtime/typetable.h"

#include "common/config.h"
#include "common/types.h"
#include "system/allocator.h"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <limits>
#include <memory>
#include <new>

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif
#if !WASMEDGE_OS_WINDOWS && defined(HAVE_MMAP)
#include <unistd.h>
#endif

namespace WasmEdge {
namespace Runtime {

namespace {

constexpr uint32_t kBlockShift = 16;
constexpr uint32_t kBlockMask = RefHeap::kBlockSize - 1;
constexpr uint32_t kMaxSmallSize = UINT32_C(1) << 15;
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
  auto *Heap = Res->release();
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

void RefHeap::initHeader(uint8_t *Slot, HeapKind Kind, uint32_t Off) noexcept {
  auto *Header = reinterpret_cast<HeapHeader *>(Slot);
  Header->Kind = Kind;
  Header->SelfOffset = Off;
  Header->TypeId = 0;
  Header->RefCount.store(1, std::memory_order_relaxed);
  Header->AllNext = 0;
  Header->GrayNext = 0;
}

void RefHeap::setLive(uint64_t Off, bool Live) noexcept {
  auto *Header =
      reinterpret_cast<HeapHeader *>(getObjectAddr(getSlotOffset(Off)));
  Header->Generation.store(Live ? RefHeap::getGeneration(Off) : 0,
                           std::memory_order_release);
}

Expect<uint64_t> RefHeap::allocate(HeapKind Kind, uint64_t Size) noexcept {
  return allocateSlot(Kind, Size, true);
}

Expect<uint64_t> RefHeap::allocateSlot(HeapKind Kind, uint64_t Size,
                                       bool Live) noexcept {
  Size = std::max<uint64_t>(Size, sizeof(HeapHeader));
  if (isObjectKind(Kind)) {
    return allocateObject(Kind, Size, Live);
  }
  if (Kind == HeapKind::Struct || Kind == HeapKind::Array) {
    EXPECTED_TRY(const auto View, allocateData(Kind, Size, 0, 0));
    return View.getOffset();
  }
  return Unexpect(ErrCode::Value::RefHeapFull);
}

Expect<uint64_t> RefHeap::allocateObject(HeapKind Kind, uint64_t Size,
                                         bool Live) noexcept {
  auto &P = Parts[getPartIndex(Kind)];
  if (Size > getSlotSize(Kind)) {
    return Unexpect(ErrCode::Value::RefHeapFull);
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
      return Unexpect(ErrCode::Value::RefHeapFull);
    }
    if (Rel + P.Stride > P.Committed) {
      const uint64_t PartPos = getObjectPos(P.Base);
      if (Mode == HeapMode::Flat) {
        const uint32_t BlockCount = P.Committed / kBlockUnits;
        if (Allocator::resize(ObjectBase + PartPos, BlockCount,
                              BlockCount + 1) == nullptr) {
          return Unexpect(ErrCode::Value::RefHeapFull);
        }
        P.Committed += kBlockUnits;
      } else {
        if (!mapChunks(true,
                       PartPos +
                           (static_cast<uint64_t>(P.Committed) << kObjectShift),
                       1)) {
          return Unexpect(ErrCode::Value::RefHeapFull);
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
  initHeader(Slot, Kind, SlotOff);
  const uint64_t Off = makeWord(SlotOff, ++Header->Length);
  setLive(Off, Live);
  if (Fresh) {
    P.Top.store(Rel + P.Stride, std::memory_order_release);
  }
  return Off;
}

Expect<uint32_t> RefHeap::takeBlocks(uint32_t Count) {
  const auto It = FreeRuns.lower_bound({Count, 0});
  if (It != FreeRuns.end()) {
    const auto [Have, Start] = *It;
    reserveBlocks(Start, false);
    auto Node = FreeRuns.extract(It);
    auto StartNode = RunStarts.extract(Start);
    if (Have > Count) {
      Node.value() = {Have - Count, Start + Count};
      FreeRuns.insert(std::move(Node));
      StartNode.key() = Start + Count;
      StartNode.mapped() = Have - Count;
      RunStarts.insert(std::move(StartNode));
    }
    return Start;
  }
  uint32_t Start = DataTop;
  const bool Grow = static_cast<uint64_t>(Start) + Count > DataCommitted;
  if (Grow && Mode == HeapMode::Chunk && Start < DataCommitted) {
    Start = DataCommitted;
  }
  if (static_cast<uint64_t>(Start) + Count > DataBlocks) {
    return Unexpect(ErrCode::Value::RefHeapFull);
  }
  reserveBlocks(Start, DataTop < Start);
  if (Grow) {
    if (Mode == HeapMode::Flat) {
      if (Allocator::resize(DataBase, DataCommitted, Start + Count) ==
          nullptr) {
        return Unexpect(ErrCode::Value::RefHeapFull);
      }
      DataCommitted = Start + Count;
    } else {
      const uint32_t First = DataCommitted / kBlocksPerChunk;
      const uint32_t End =
          (Start + Count + kBlocksPerChunk - 1) / kBlocksPerChunk;
      if (!mapChunks(false, First << kChunkShift, End - First)) {
        return Unexpect(ErrCode::Value::RefHeapFull);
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

void RefHeap::reserveRun() {
  if (!SpareRun) {
    decltype(FreeRuns) Tmp;
    Tmp.emplace(0, 0);
    SpareRun = Tmp.extract(Tmp.begin());
  }
  if (!SpareStart) {
    decltype(RunStarts) Tmp;
    Tmp.emplace(0, 0);
    SpareStart = Tmp.extract(Tmp.begin());
  }
}

void RefHeap::reserveClass() {
  if (!SpareClass) {
    std::set<uint32_t> Tmp;
    Tmp.insert(0);
    SpareClass = Tmp.extract(Tmp.begin());
  }
}

void RefHeap::reserveRelease(uint32_t BlockIdx, uint32_t SlotSize) {
  if (SlotSize > kMaxSmallSize) {
    if (!joinsRun(BlockIdx, SlotSize / kBlockSize)) {
      reserveRun();
    }
  } else if (Blocks[BlockIdx].Used == 1) {
    if (!joinsRun(BlockIdx, 1)) {
      reserveRun();
    }
  } else if (Blocks[BlockIdx].Used == kBlockSize / SlotSize) {
    reserveClass();
  }
}

void RefHeap::reserveBlocks(uint32_t Start, bool AddsRun) {
  if (AddsRun) {
    reserveRun();
  }
  if (Blocks[Start].LiveBits.load(std::memory_order_relaxed) != nullptr) {
    return;
  }
  if (!SpareBitmap) {
    auto Bits = std::make_unique<std::atomic<uint64_t>[]>(kBitmapWords);
    for (uint32_t I = 0; I < kBitmapWords; ++I) {
      std::atomic_init(&Bits[I], UINT64_C(0));
    }
    SpareBitmap = std::move(Bits);
  }
  if (Bitmaps.size() == Bitmaps.capacity()) {
    Bitmaps.reserve(Bitmaps.size() * 2 + 1);
  }
}

bool RefHeap::isAdjacent(uint32_t First, uint32_t Count,
                         uint32_t Next) const noexcept {
  return First + Count == Next &&
         reinterpret_cast<uintptr_t>(getDataAddr(First << kBlockShift)) +
                 (static_cast<uintptr_t>(Count) << kBlockShift) ==
             reinterpret_cast<uintptr_t>(getDataAddr(Next << kBlockShift));
}

bool RefHeap::joinsRun(uint32_t Start, uint32_t Count) const noexcept {
  auto Next = RunStarts.lower_bound(Start);
  if (Next != RunStarts.end() && isAdjacent(Start, Count, Next->first)) {
    return true;
  }
  if (Next != RunStarts.begin()) {
    auto Prev = std::prev(Next);
    return isAdjacent(Prev->first, Prev->second, Start);
  }
  return false;
}

void RefHeap::addRun(uint32_t Start, uint32_t Count) noexcept {
  decltype(RunStarts)::node_type StartNode;
  decltype(FreeRuns)::node_type RunNode;
  auto Take = [&](decltype(RunStarts)::iterator It) noexcept {
    auto Run = FreeRuns.extract({It->second, It->first});
    auto Node = RunStarts.extract(It);
    if (!StartNode) {
      StartNode = std::move(Node);
      RunNode = std::move(Run);
    } else if (!SpareStart) {
      SpareStart = std::move(Node);
      SpareRun = std::move(Run);
    }
  };
  auto Next = RunStarts.lower_bound(Start);
  if (Next != RunStarts.end() && isAdjacent(Start, Count, Next->first)) {
    Count += Next->second;
    Take(Next++);
  }
  if (Next != RunStarts.begin()) {
    if (auto Prev = std::prev(Next);
        isAdjacent(Prev->first, Prev->second, Start)) {
      Start = Prev->first;
      Count += Prev->second;
      Take(Prev);
    }
  }
  if (!StartNode) {
    assuming(SpareStart && SpareRun);
    StartNode = std::move(SpareStart);
    RunNode = std::move(SpareRun);
  }
  StartNode.key() = Start;
  StartNode.mapped() = Count;
  RunStarts.insert(std::move(StartNode));
  RunNode.value() = {Count, Start};
  FreeRuns.insert(std::move(RunNode));
}

void RefHeap::setupBlocks(uint32_t Start, uint32_t Count,
                          uint32_t SlotSize) noexcept {
  auto &First = Blocks[Start];
  if (First.LiveBits.load(std::memory_order_relaxed) == nullptr) {
    assuming(SpareBitmap && Bitmaps.size() < Bitmaps.capacity());
    Bitmaps.push_back(std::move(SpareBitmap));
    First.LiveBits.store(Bitmaps.back().get(), std::memory_order_release);
  }
  for (uint32_t B = Start; B < Start + Count; ++B) {
    Blocks[B].Info.store((static_cast<uint64_t>(Start) << 32) | SlotSize,
                         std::memory_order_release);
  }
}

Expect<RefHeap::DataView> RefHeap::allocateDataSlot(HeapKind Kind,
                                                    uint64_t FieldBytes,
                                                    uint32_t TypeId,
                                                    uint32_t Length) noexcept {
  if (FieldBytes > k4G) {
    return Unexpect(ErrCode::Value::RefHeapFull);
  }
  return allocateData(Kind, sizeof(HeapHeader) + FieldBytes, TypeId, Length);
}

Expect<RefHeap::DataView> RefHeap::allocateData(HeapKind Kind, uint64_t Size,
                                                uint32_t TypeId,
                                                uint32_t Length) noexcept try {
  if (Size > static_cast<uint64_t>(DataBlocks) * kBlockSize) {
    return Unexpect(ErrCode::Value::RefHeapFull);
  }
  std::unique_lock Lock(DataMutex);
  releasePending();
  uint32_t Off;
  uint32_t SlotIdx = 0;
  uint32_t SlotSize;
  if (Size <= kMaxSmallSize) {
    const uint32_t Class = getClassIndex(Size);
    SlotSize = UINT32_C(1) << (Class + kMinClassShift);
    const uint32_t SlotCount = kBlockSize / SlotSize;
    auto &Partial = ClassBlocks[Class];
    if (Partial.empty()) {
      reserveClass();
      EXPECTED_TRY(const uint32_t Start, takeBlocks(1));
      setupBlocks(Start, 1, SlotSize);
      SpareClass.value() = Start;
      Partial.insert(std::move(SpareClass));
    }
    const uint32_t B = *Partial.begin();
    const auto *Bits = Blocks[B].LiveBits.load(std::memory_order_relaxed);
    uint32_t Word = 0;
    uint64_t Free = 0;
    for (; Word * 64 < SlotCount; ++Word) {
      Free = ~Bits[Word].load(std::memory_order_relaxed);
      if (SlotCount - Word * 64 < 64) {
        Free &= (UINT64_C(1) << (SlotCount - Word * 64)) - 1;
      }
      if (Free != 0) {
        break;
      }
    }
    assuming(Free != 0);
    SlotIdx = Word * 64 + getLowestSetBit(Free);
    auto &Blk = Blocks[B];
    if (++Blk.Used == SlotCount || Blk.Generation == kMaxGeneration - 1) {
      auto Node = Partial.extract(Partial.begin());
      if (!SpareClass) {
        SpareClass = std::move(Node);
      }
    }
    Off = (B << kBlockShift) + SlotIdx * SlotSize;
  } else {
    const auto Count =
        static_cast<uint32_t>((Size + kBlockSize - 1) / kBlockSize);
    EXPECTED_TRY(const uint32_t Start, takeBlocks(Count));
    SlotSize = Count * kBlockSize;
    setupBlocks(Start, Count, SlotSize);
    Off = Start << kBlockShift;
  }
  uint8_t *Slot = getDataAddr(Off);
  auto &Blk = Blocks[Off >> kBlockShift];
  new (Slot) HeapHeader();
  initHeader(Slot, Kind, Off);
  auto *Header = reinterpret_cast<HeapHeader *>(Slot);
  Header->TypeId = TypeId;
  Header->Length = Length;
  Header->Generation.store(++Blk.Generation, std::memory_order_release);
  auto *Bits = Blk.LiveBits.load(std::memory_order_relaxed);
  Bits[SlotIdx / 64].fetch_or(UINT64_C(1) << (SlotIdx % 64),
                              std::memory_order_release);
  return DataView{Slot, SlotSize};
} catch (const std::bad_alloc &) {
  return Unexpect(ErrCode::Value::RefHeapFull);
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
  uint32_t SlotIdx = 0;
  if (S <= kMaxSmallSize) {
    if ((Off & kBlockMask) % S != 0) {
      return std::nullopt;
    }
    SlotIdx = (Off & kBlockMask) / S;
  } else if ((Off & kBlockMask) != 0 || (Info >> 32) != B) {
    return std::nullopt;
  }
  const auto *Bits = Blocks[B].LiveBits.load(std::memory_order_acquire);
  if (Bits == nullptr ||
      ((Bits[SlotIdx / 64].load(std::memory_order_acquire) >> (SlotIdx % 64)) &
       1) == 0) {
    return std::nullopt;
  }
  uint8_t *Addr = getDataAddr(Off);
  if (reinterpret_cast<const HeapHeader *>(Addr)->Kind == HeapKind::Free) {
    return std::nullopt;
  }
  return SlotRecord{Addr, B, SlotIdx, S};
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
  const auto *Box = static_cast<const Runtime::ExternBox *>(
      decodeRef(Runtime::HeapKind::ExternBox, getOffset()));
  return Box != nullptr ? Box->Host : nullptr;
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
    freeData(Off);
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
      Header->Length != RefHeap::getGeneration(Off)) {
    return;
  }
  Header->Generation.store(0, std::memory_order_release);
  Header->Kind = HeapKind::Free;
  std::memset(Slot + sizeof(HeapHeader), 0,
              (P.Stride << kObjectShift) - sizeof(HeapHeader));
  if (Header->Length != kMaxGeneration) {
    Header->TypeId = P.FreeHead;
    P.FreeHead = SlotOff - P.Base;
  }
}

void RefHeap::freeData(uint64_t Off) noexcept {
  std::unique_lock Lock(DataMutex);
  const auto Found = findDataSlot(Off);
  if (!Found) {
    return;
  }
  const auto [Slot, BlockIdx, SlotIdx, SlotSize] = *Found;
  try {
    reserveRelease(BlockIdx, SlotSize);
  } catch (const std::bad_alloc &) {
    auto *Header = reinterpret_cast<HeapHeader *>(Slot);
    Header->Generation.store(0, std::memory_order_release);
    Header->Kind = HeapKind::Free;
    Header->TypeId = PendingFree;
    PendingFree = getSlotOffset(Off);
    return;
  }
  retireData(Slot, BlockIdx, SlotIdx, SlotSize);
  releasePending();
}

void RefHeap::retireData(uint8_t *Slot, uint32_t BlockIdx, uint32_t SlotIdx,
                         uint32_t SlotSize) noexcept {
  auto *Bits = Blocks[BlockIdx].LiveBits.load(std::memory_order_relaxed);
  Bits[SlotIdx / 64].fetch_and(~(UINT64_C(1) << (SlotIdx % 64)),
                               std::memory_order_acq_rel);
  std::destroy_at(reinterpret_cast<HeapHeader *>(Slot));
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
  if (Blocks[BlockIdx].Generation == kMaxGeneration) {
    return;
  }
  if (SlotSize <= kMaxSmallSize) {
    auto &Blk = Blocks[BlockIdx];
    auto &Partial = ClassBlocks[getClassIndex(SlotSize)];
    if (--Blk.Used == 0) {
      auto Node = Partial.extract(BlockIdx);
      if (!SpareClass) {
        SpareClass = std::move(Node);
      }
      Blk.Info.store(0, std::memory_order_release);
      addRun(BlockIdx, 1);
    } else if (Blk.Used + 1 == kBlockSize / SlotSize) {
      SpareClass.value() = BlockIdx;
      Partial.insert(std::move(SpareClass));
    }
    return;
  }
  const uint32_t Count = SlotSize / kBlockSize;
  for (uint32_t B = BlockIdx; B < BlockIdx + Count; ++B) {
    Blocks[B].Info.store(0, std::memory_order_release);
  }
  addRun(BlockIdx, Count);
}

void RefHeap::releasePending() noexcept {
  uint32_t *Pending = &PendingFree;
  while (*Pending != 0) {
    const uint32_t Off = *Pending;
    const uint32_t BlockIdx = Off >> kBlockShift;
    const auto SlotSize = static_cast<uint32_t>(
        Blocks[BlockIdx].Info.load(std::memory_order_relaxed));
    uint8_t *Slot = getDataAddr(Off);
    auto *Header = reinterpret_cast<HeapHeader *>(Slot);
    try {
      reserveRelease(BlockIdx, SlotSize);
    } catch (const std::bad_alloc &) {
      Pending = &Header->TypeId;
      continue;
    }
    *Pending = Header->TypeId;
    const uint32_t SlotIdx =
        SlotSize <= kMaxSmallSize ? (Off & kBlockMask) / SlotSize : 0;
    retireData(Slot, BlockIdx, SlotIdx, SlotSize);
  }
  uint32_t *Link = &DecommittedHead;
  while (*Link != 0) {
    const uint32_t BlockIdx = *Link;
    auto &Blk = Blocks[BlockIdx];
    const auto SlotSize =
        static_cast<uint32_t>(Blk.Info.load(std::memory_order_relaxed));
    try {
      reserveRelease(BlockIdx, SlotSize);
    } catch (const std::bad_alloc &) {
      Link = &Blk.Used;
      continue;
    }
    if (!Pages.Recommit(getDataAddr(BlockIdx << kBlockShift), SlotSize)) {
      Link = &Blk.Used;
      continue;
    }
    *Link = Blk.Used;
    Blk.Used = 0;
    releaseData(BlockIdx, SlotSize);
  }
}

} // namespace Runtime
} // namespace WasmEdge

bool wasmedge_refheap_attach(void *Heap, void *Types) noexcept {
  using namespace WasmEdge::Runtime;
  return RefHeap::attachGlobal(static_cast<RefHeap *>(Heap),
                               static_cast<CanonicalTypeTable *>(Types));
}
