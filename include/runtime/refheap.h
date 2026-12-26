// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/runtime/refheap.h - Reference heap -----------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the process-wide heap of the objects that a reference
/// can point to.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/defines.h"
#include "common/errcode.h"
#include "runtime/heapmode.h"
#include "system/allocator.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <set>
#include <shared_mutex>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Runtime {

class CanonicalTypeTable;

/// Kind of the object in a heap slot.
enum class HeapKind : uint8_t {
  Free = 0,
  Function,
  Exception,
  ExternBox,
  Struct,
  Array,
};

/// Header at the start of every heap slot.
struct alignas(16) HeapHeader {
  HeapKind Kind;
  uint8_t Reserved[3];
  uint32_t SelfOffset;
  uint32_t TypeId;
  /// Length of an array. An object slot keeps its last generation here, also
  /// while it is free.
  uint32_t Length;
  /// Owner count of a SharedHeapPtr.
  std::atomic<uint32_t> RefCount{0};
  /// Reserved for the garbage collector. The fields keep their place because
  /// compiled code reads the header at fixed positions.
  uint32_t AllNext;
  uint32_t GrayNext;
  /// Generation of the live object, or 0 while the slot is not live.
  std::atomic<uint32_t> Generation{0};
};
static_assert(std::is_standard_layout_v<HeapHeader>);
static_assert(std::is_trivially_destructible_v<HeapHeader>);
static_assert(sizeof(HeapHeader) == 32);
static_assert(alignof(HeapHeader) == 16);
static_assert(offsetof(HeapHeader, Kind) == 0);
static_assert(offsetof(HeapHeader, Generation) == 28);
static_assert(std::atomic<uint32_t>::is_always_lock_free);
static_assert(sizeof(std::atomic<uint32_t>) == sizeof(uint32_t));
static_assert(alignof(std::atomic<uint32_t>) == alignof(uint32_t));
static_assert(std::atomic<uint8_t *>::is_always_lock_free);
static_assert(sizeof(std::atomic<uint8_t *>) == sizeof(uint8_t *));
static_assert(alignof(std::atomic<uint8_t *>) == alignof(uint8_t *));

/// Heap fields that compiled code reads to decode a function offset.
struct RefHeapDescriptor {
  /// Base of the object region in flat mode, or null.
  uint8_t *ObjectBase;
  /// Chunk table of the object region in chunk mode, or null.
  std::atomic<uint8_t *> *ObjectTable;
  /// Committed bytes of the function part.
  const std::atomic<uint32_t> *FuncTop;
};
static_assert(std::is_standard_layout_v<RefHeapDescriptor>);
static_assert(offsetof(RefHeapDescriptor, ObjectBase) == 0);
static_assert(offsetof(RefHeapDescriptor, ObjectTable) == sizeof(void *));
static_assert(offsetof(RefHeapDescriptor, FuncTop) == 2 * sizeof(void *));

/// Map a C++ type to the kind of its heap slot. A type whose traits set
/// `StoresOffset` gets its heap offset in its `HeapOffset` member when the
/// heap constructs it.
template <typename T> struct HeapTraits;

template <typename T, typename = void>
struct HeapStoresOffset : std::false_type {};
template <typename T>
struct HeapStoresOffset<T, std::void_t<decltype(HeapTraits<T>::StoresOffset)>>
    : std::bool_constant<HeapTraits<T>::StoresOffset> {};

template <typename T> class UniqueHeapPtr;
template <typename T> class SharedHeapPtr;
class UniqueDataSlot;
struct NewDataSlot;

/// Box of a host pointer that an externref holds.
struct ExternBox {
  explicit ExternBox(const void *H) noexcept : Host(H) {}
  const void *Host;
};
template <> struct HeapTraits<ExternBox> {
  static constexpr HeapKind Kind = HeapKind::ExternBox;
};

/// Heap with a data region and an object region.
///
/// A reference to a slot is a 64-bit word. The low half is the tagged offset
/// of the slot, and the high half is the generation of the object. A slot
/// gives each object a new generation and is not used again when its
/// generations run out, so the word of a released object never finds a later
/// object.
class RefHeap {
public:
  static constexpr uint32_t kTagI31 = 1;
  static constexpr uint32_t kTagObject = 2;
  static constexpr uint32_t kBlockSize = 65536;
  /// An object offset counts units of `1 << kObjectShift` bytes.
  static constexpr uint32_t kObjectShift = 1;
  static constexpr uint32_t kChunkShift = 20;
  static constexpr uint32_t kChunkSize = UINT32_C(1) << kChunkShift;
  static constexpr uint32_t kChunkCount = UINT32_C(1) << (32 - kChunkShift);
  static constexpr uint32_t kObjectChunkCount = kChunkCount << kObjectShift;

  /// Address mode that `getGlobal` tries first.
  static HeapMode getDefaultMode() noexcept;

  /// Address mode of the global heap, or the error of tryGetGlobal if the
  /// global heap cannot be created. Once getGlobal gives a heap, the mode stays
  /// the same for the rest of the process, so a compilation that starts with a
  /// heap uses one mode for its code and its version word.
  WASMEDGE_EXPORT static Expect<HeapMode> getGlobalMode() noexcept;

  /// Whether this host can create a heap in `Mode`. Chunk mode needs memory
  /// that the allocator gives as zero pages and that it can make
  /// inaccessible, which the allocator does only with mmap or on Windows. Both
  /// modes need a host page size that divides the 64 KiB block, because the
  /// heap protects and discards whole blocks.
  static bool isModeSupported(HeapMode Mode) noexcept;

  /// Whether `Off` has the tag of an object slot. The slot can still be
  /// missing or released.
  static constexpr bool isObjectOffset(uint64_t Off) noexcept {
    return (Off & (kTagI31 | kTagObject)) == kTagObject;
  }
  /// Whether `Off` is not null and has the tag of a data slot. The slot can
  /// still be missing or released.
  static constexpr bool isDataOffset(uint64_t Off) noexcept {
    return Off != 0 && (Off & (kTagI31 | kTagObject)) == 0;
  }

  /// The tagged offset of a reference word, without the generation.
  static constexpr uint32_t getSlotOffset(uint64_t Off) noexcept {
    return static_cast<uint32_t>(Off);
  }
  /// The generation of a reference word.
  static constexpr uint32_t getGeneration(uint64_t Off) noexcept {
    return static_cast<uint32_t>(Off >> 32);
  }
  /// The reference word of a tagged offset and a generation.
  static constexpr uint64_t makeWord(uint32_t SlotOff,
                                     uint32_t Generation) noexcept {
    return (static_cast<uint64_t>(Generation) << 32) | SlotOff;
  }

  struct Limits {
    uint64_t DataBytes = UINT64_C(1) << 32;
    uint64_t PartBytes = UINT64_C(1) << 32;
    HeapMode Mode = getDefaultMode();
  };

  /// Slot size of an object region kind, or 0 for a data region kind.
  static constexpr uint32_t getSlotSize(HeapKind Kind) noexcept {
    switch (Kind) {
    case HeapKind::Function:
      return 256;
    case HeapKind::Exception:
      return 128;
    case HeapKind::ExternBox:
      return 64;
    default:
      return 0;
    }
  }

  /// Distance of the offsets of two neighbor slots of an object region kind.
  static constexpr uint32_t getSlotStride(HeapKind Kind) noexcept {
    return getSlotSize(Kind) >> kObjectShift;
  }

  /// Tagged offset of the first slot of an object region kind.
  static constexpr uint32_t getPartBase(HeapKind Kind) noexcept {
    switch (Kind) {
    case HeapKind::Function:
      return kTagObject;
    case HeapKind::Exception:
      return (UINT32_C(2) << 30) | kTagObject;
    case HeapKind::ExternBox:
      return (UINT32_C(3) << 30) | kTagObject;
    default:
      return 0;
    }
  }

  /// Number of offsets in the partition of an object region kind.
  static constexpr uint32_t getPartSize(HeapKind Kind) noexcept {
    switch (Kind) {
    case HeapKind::Function:
      return UINT32_C(2) << 30;
    case HeapKind::Exception:
    case HeapKind::ExternBox:
      return UINT32_C(1) << 30;
    default:
      return 0;
    }
  }

  /// Kind of the object partition that `Off` falls in, or nothing if `Off`
  /// has no tag of an object slot. The slot can still be missing or released.
  static constexpr std::optional<HeapKind>
  getObjectKind(uint64_t Off) noexcept {
    if (!isObjectOffset(Off)) {
      return std::nullopt;
    }
    switch (getSlotOffset(Off) >> 30) {
    case 2:
      return HeapKind::Exception;
    case 3:
      return HeapKind::ExternBox;
    default:
      return HeapKind::Function;
    }
  }

  static constexpr bool isObjectKind(HeapKind Kind) noexcept {
    return getSlotSize(Kind) != 0;
  }

  /// Create a heap. Fails when the host does not support the mode or the
  /// reservation fails.
  static Expect<std::unique_ptr<RefHeap>> create(const Limits &L) noexcept;

  /// The heap shared by the whole process. If a flat heap cannot be created,
  /// the global heap uses chunk mode. It is never destroyed. Fails with
  /// RefHeapUnsupported if this host supports no mode, or with RefHeapFull if
  /// the heap cannot be allocated. A later call tries again.
  WASMEDGE_EXPORT static Expect<RefHeap *> tryGetGlobal() noexcept;

  /// The heap of tryGetGlobal, or null if it cannot be created.
  WASMEDGE_EXPORT static RefHeap *getGlobal() noexcept;

  /// Use `Heap` as the global heap of this runtime copy. Fails if this copy
  /// already uses a different global heap, or cannot use the mode of `Heap`.
  WASMEDGE_EXPORT static bool attachGlobal(RefHeap *Heap) noexcept;

  /// Use `Heap` and `Types` as the global heap and the global canonical type
  /// table of this runtime copy, both or neither. Fails if this copy already
  /// uses a different heap or table, for example because a plugin used either
  /// one before the loader attached them.
  static bool attachGlobal(RefHeap *Heap, CanonicalTypeTable *Types) noexcept;

  ~RefHeap() noexcept;
  RefHeap(const RefHeap &) = delete;
  RefHeap &operator=(const RefHeap &) = delete;

  HeapMode getMode() const noexcept { return Mode; }

  /// Descriptor that compiled code reads to decode a function offset.
  const RefHeapDescriptor &getDescriptor() const noexcept { return Desc; }

  /// Allocate a slot of `Size` bytes with the header. Returns its word.
  Expect<uint64_t> allocate(HeapKind Kind, uint64_t Size) noexcept;

  /// Free the slot at `Off`. The caller already destroyed the object.
  WASMEDGE_EXPORT void free(uint64_t Off) noexcept;

  /// Header of the live slot at `Off`, or null.
  ///
  /// The lookups below check that a slot is live when they run. They do not
  /// keep it live. The caller keeps the owner of the slot alive for the lookup
  /// and for every use of the result, because a release by another thread can
  /// clear the header and reuse the storage.
  ///
  /// A later allocation can take the same slot, but with a new generation. A
  /// lookup of the word of a released object therefore always fails. A table,
  /// a global, or a field stores the word and does not keep the object alive.
  WASMEDGE_EXPORT HeapHeader *getHeader(uint64_t Off) const noexcept;

  /// Object of the live slot of `Kind` at `Off`, or null.
  void *decodeObject(HeapKind Kind, uint64_t Off) const noexcept;

  /// Word of the live slot whose object starts at `Obj`, or 0.
  WASMEDGE_EXPORT uint64_t getOffset(const void *Obj) const noexcept;

  /// A live data slot that one check found: the address and the size of the
  /// slot. The slot starts with its header, and the fields follow. The view
  /// does not own the slot, so it is valid only while the owner of the slot
  /// is alive.
  struct DataView {
    uint8_t *Slot;
    uint32_t Size;
    HeapHeader &getHeader() const noexcept {
      return *reinterpret_cast<HeapHeader *>(Slot);
    }
    /// Address of `Bytes` bytes at the slot position `Pos`, or null if they
    /// do not fit in the slot.
    uint8_t *getSpan(uint64_t Pos, uint64_t Bytes) const noexcept {
      if (Pos > Size || Bytes > Size - Pos) {
        return nullptr;
      }
      return Slot + Pos;
    }
    uint64_t getOffset() const noexcept {
      const auto &Header = getHeader();
      return makeWord(Header.SelfOffset,
                      Header.Generation.load(std::memory_order_relaxed));
    }
  };
  /// The live data slot of `Kind` at `Off`. Fails with MemoryOutOfBounds if
  /// `Off` is not the start of such a slot.
  Expect<DataView> getDataView(uint64_t Off, HeapKind Kind) const noexcept;

  /// Construct a `T` in a new slot.
  template <typename T, typename... ArgsT>
  Expect<UniqueHeapPtr<T>> makeUnique(ArgsT &&...Args) noexcept;
  /// New struct or array data slot with `FieldBytes` zero bytes after the
  /// header. The header holds `TypeId` and `Length`.
  Expect<NewDataSlot> makeData(HeapKind Kind, uint32_t TypeId, uint32_t Length,
                               uint64_t FieldBytes) noexcept;

  /// Word of the box of `Host`, or 0 for a null `Host`. The same host
  /// pointer gives the same box until `unboxExtern` releases it. Other boxes
  /// live until the heap is destroyed.
  WASMEDGE_EXPORT Expect<uint64_t> boxExtern(const void *Host) noexcept;

  /// Release the box of `Host`, if it has one. The words of the box then
  /// decode to null.
  WASMEDGE_EXPORT void unboxExtern(const void *Host) noexcept;

  /// Owning handle of an object that `UniqueHeapPtr::release` gave out, or
  /// an empty handle if `Ptr` is not a live object of `T` in this heap.
  template <typename T> UniqueHeapPtr<T> adopt(T *Ptr) noexcept;

  template <typename T, typename... ArgsT>
  Expect<SharedHeapPtr<T>> makeShared(ArgsT &&...Args) noexcept;

private:
  template <typename T> friend class UniqueHeapPtr;
  template <typename T> friend class SharedHeapPtr;
  friend struct RefHeapTestAccess;

  template <typename T> struct Constructed {
    HeapHeader *Header;
    T *Ptr;
    uint64_t Off;
  };

  /// Run `Fn` on `Data`, which constructs an object that may throw. Returns
  /// false if the construction runs out of memory.
  WASMEDGE_EXPORT static bool tryConstruct(void (*Fn)(void *),
                                           void *Data) noexcept;

  template <typename T, typename... ArgsT>
  Expect<Constructed<T>> construct(ArgsT &&...Args) noexcept {
    constexpr HeapKind Kind = HeapTraits<T>::Kind;
    static_assert(alignof(T) <= alignof(HeapHeader));
    if constexpr (isObjectKind(Kind)) {
      static_assert(sizeof(HeapHeader) + sizeof(T) <= getSlotSize(Kind));
    }
    EXPECTED_TRY(const uint64_t Off,
                 allocateSlot(Kind, sizeof(HeapHeader) + sizeof(T), false));
    uint8_t *Slot = isObjectKind(Kind) ? getObjectAddr(getSlotOffset(Off))
                                       : getDataAddr(getSlotOffset(Off));
    T *Ptr = nullptr;
    if constexpr (std::is_nothrow_constructible_v<T, ArgsT...>) {
      Ptr = new (Slot + sizeof(HeapHeader)) T(std::forward<ArgsT>(Args)...);
    } else {
      struct Request {
        uint8_t *At;
        std::tuple<ArgsT &&...> Args;
        T *Ptr;
      } Req{Slot + sizeof(HeapHeader),
            std::forward_as_tuple(std::forward<ArgsT>(Args)...), nullptr};
      if (!tryConstruct(
              [](void *Data) {
                auto &R = *static_cast<Request *>(Data);
                R.Ptr = std::apply(
                    [&R](auto &&...A) {
                      return new (R.At) T(std::forward<decltype(A)>(A)...);
                    },
                    std::move(R.Args));
              },
              &Req)) {
        free(Off);
        return Unexpect(ErrCode::Value::AllocationFailed);
      }
      Ptr = Req.Ptr;
    }
    if constexpr (HeapStoresOffset<T>::value) {
      Ptr->HeapOffset = Off;
    }
    if constexpr (isObjectKind(Kind)) {
      setLive(Off, true);
    }
    return Constructed<T>{reinterpret_cast<HeapHeader *>(Slot), Ptr, Off};
  }

  template <typename T>
  void destroy([[maybe_unused]] T *Ptr, uint64_t Off) noexcept {
    if constexpr (isObjectKind(HeapTraits<T>::Kind)) {
      setLive(Off, false);
    }
    if constexpr (!std::is_trivially_destructible_v<T>) {
      Ptr->~T();
    }
    free(Off);
  }

  static constexpr uint32_t kMinClassShift = 5;
  static constexpr uint32_t kMaxClassShift = 15;
  static constexpr uint32_t kClassCount = kMaxClassShift - kMinClassShift + 1;
  static constexpr uint32_t kPartCount = 3;
  static constexpr uint32_t kNoFreeSlot = UINT32_MAX;
  /// Alignment that keeps data of different writers on different cache lines.
  /// It is a fixed number because the layout is part of the plugin ABI.
  static constexpr std::size_t kCacheLineSize = 64;

  struct Block {
    /// First block of the slot in the high half, slot size in the low half.
    std::atomic<uint64_t> Info = 0;
    std::atomic<std::atomic<uint64_t> *> LiveBits = nullptr;
    /// Live slots of a small slot block, or the next decommitted slot.
    uint32_t Used = 0;
    /// Last generation of the slots that start in the block.
    uint32_t Generation = 0;
  };

  /// The sizes and positions of a partition count offsets, not bytes.
  struct alignas(kCacheLineSize) Part {
    uint32_t Base = 0;
    uint32_t Stride = 0;
    uint32_t Limit = 0;
    std::atomic<uint32_t> Top = 0;
    /// Guards the members below, and the writes to Top. Lookups read only the
    /// members above.
    alignas(kCacheLineSize) std::mutex Mutex;
    uint32_t Committed = 0;
    /// Part offset of the first free slot, or kNoFreeSlot. The TypeId of
    /// each free slot holds the part offset of the next one. A slot whose
    /// generations ran out is not in the list.
    uint32_t FreeHead = kNoFreeSlot;
  };

  struct Extent {
    uint64_t RawOff = 0;
    uint64_t Size = 0;
    bool Object = false;
  };

  RefHeap(const Limits &L);
  void initDescriptor() noexcept;

  static uint8_t *loadChunk(const std::atomic<uint8_t *> *Table,
                            uint64_t RawOff) noexcept {
    return Table[RawOff >> kChunkShift].load(std::memory_order_acquire) +
           (RawOff & (kChunkSize - 1));
  }
  uint8_t *getDataAddr(uint32_t Off) const noexcept {
    if (Mode == HeapMode::Flat) {
      return DataBase + Off;
    }
    return loadChunk(DataTable.get(), Off);
  }
  /// Byte position of the object offset `Off` in the object region.
  static constexpr uint64_t getObjectPos(uint32_t Off) noexcept {
    return static_cast<uint64_t>(Off & ~kTagObject) << kObjectShift;
  }
  uint8_t *getObjectAddr(uint32_t Off) const noexcept {
    if (Mode == HeapMode::Flat) {
      return ObjectBase + getObjectPos(Off);
    }
    return loadChunk(ObjectTable.get(), getObjectPos(Off));
  }
  /// Map `Count` new chunks at the byte position `RawOff` of a region.
  bool mapChunks(bool Object, uint64_t RawOff, uint32_t Count) noexcept;
  /// Byte position of `Addr` in its region, or nothing.
  std::optional<uint64_t> findRawOffset(uintptr_t Addr,
                                        bool &Object) const noexcept;

  static uint32_t getPartIndex(HeapKind Kind) noexcept {
    return static_cast<uint32_t>(Kind) -
           static_cast<uint32_t>(HeapKind::Function);
  }
  static uint32_t getClassIndex(uint64_t Size) noexcept;

  WASMEDGE_EXPORT Expect<uint64_t> allocateSlot(HeapKind Kind, uint64_t Size,
                                                bool Live) noexcept;
  /// New live data slot with `FieldBytes` zero bytes after the header. The
  /// header holds `TypeId` and `Length` before the slot becomes live.
  WASMEDGE_EXPORT Expect<DataView> allocateDataSlot(HeapKind Kind,
                                                    uint64_t FieldBytes,
                                                    uint32_t TypeId,
                                                    uint32_t Length) noexcept;
  Expect<uint64_t> allocateObject(HeapKind Kind, uint64_t Size,
                                  bool Live) noexcept;
  Expect<DataView> allocateData(HeapKind Kind, uint64_t Size, uint32_t TypeId,
                                uint32_t Length) noexcept;
  /// Prepare the spare bitmap if the block `Start` has no bitmap, and the
  /// spare run entries if `AddsRun`. Call it with `DataMutex` held, after the
  /// blocks are chosen and before they are taken.
  void reserveBlocks(uint32_t Start, bool AddsRun);
  /// Prepare the spare entries of a free run, or of a size class.
  void reserveRun();
  void reserveClass();
  /// Prepare only the spare entries that the release of the slot of
  /// `SlotSize` bytes in the block `BlockIdx` uses. Call it with `DataMutex`
  /// held, before the release changes any state.
  void reserveRelease(uint32_t BlockIdx, uint32_t SlotSize);
  /// Take `Count` contiguous blocks. Throws `std::bad_alloc` before it
  /// changes any state if the spare entries cannot be prepared.
  Expect<uint32_t> takeBlocks(uint32_t Count);
  /// Whether the `Count` blocks at `First` end where the block `Next` starts
  /// in host memory.
  bool isAdjacent(uint32_t First, uint32_t Count, uint32_t Next) const noexcept;
  /// Whether the free blocks join a neighbor free run.
  bool joinsRun(uint32_t Start, uint32_t Count) const noexcept;
  /// Add the free blocks to the free runs and merge the run with neighbor
  /// runs that are contiguous in host memory. A merged run reuses the index
  /// entries of a neighbor, and a run of its own uses the spare entries.
  void addRun(uint32_t Start, uint32_t Count) noexcept;
  /// Mark the blocks as one slot of `SlotSize` bytes, or as a block of small
  /// slots. The first block takes the spare bitmap if it has no bitmap.
  void setupBlocks(uint32_t Start, uint32_t Count, uint32_t SlotSize) noexcept;
  void freeObject(uint64_t Off) noexcept;
  /// Make the data slot at `Off` dead, then give its space back. If the
  /// index entries cannot be prepared, the slot keeps its live bit with a
  /// free header, so that no lookup finds it and no allocation reuses it,
  /// and waits in the pending list.
  void freeData(uint64_t Off) noexcept;
  /// Give the space of the dead slot of `SlotSize` bytes that starts in the
  /// block `BlockIdx` back to the indexes. Uses the spare index entries. A
  /// block whose generations ran out does not go back.
  void releaseData(uint32_t BlockIdx, uint32_t SlotSize) noexcept;
  /// Clear the live bit of the data slot `Slot`, the `SlotIdx`th slot of the
  /// block `BlockIdx`, end its header, clear or discard its bytes, and give
  /// it back with releaseData. A slot whose pages stay decommitted waits in
  /// the decommitted list instead.
  void retireData(uint8_t *Slot, uint32_t BlockIdx, uint32_t SlotIdx,
                  uint32_t SlotSize) noexcept;
  /// Release each pending dead slot whose spare entries can be prepared, then
  /// each decommitted slot that also gets its pages again. The other slots
  /// stay in their lists.
  void releasePending() noexcept;
  void initHeader(uint8_t *Slot, HeapKind Kind, uint32_t Off) noexcept;
  /// Make the object slot at `Off` live with the generation in `Off`, or make
  /// it not live.
  WASMEDGE_EXPORT void setLive(uint64_t Off, bool Live) noexcept;

  /// Part of the object slot start at `Off`, live or not, or null.
  const Part *findSlot(uint32_t Off) const noexcept;
  /// Part of the live object slot at `Off`, or null. The generation must
  /// match.
  const Part *findPart(uint64_t Off) const noexcept;
  /// A live data slot that one address resolution found: its address, its
  /// block, the index of its live bit, and its size.
  struct SlotRecord {
    uint8_t *Addr;
    uint32_t BlockIdx;
    uint32_t SlotIdx;
    uint32_t SlotSize;
  };
  /// The live data slot that starts at `Off`, or nothing.
  std::optional<SlotRecord> findDataSlot(uint64_t Off) const noexcept;
  /// Same as findDataSlot for a slot offset without a generation.
  std::optional<SlotRecord> findDataSlotAt(uint32_t Off) const noexcept;

  /// Members that lookups read and that do not change after the creation.
  alignas(kCacheLineSize) HeapMode Mode;
  uint8_t *DataBase = nullptr;
  uint8_t *ObjectBase = nullptr;
  uint8_t *NoAccess = nullptr;
  std::unique_ptr<std::atomic<uint8_t *>[]> DataTable;
  std::unique_ptr<std::atomic<uint8_t *>[]> ObjectTable;
  uint32_t DataBlocks = 0;
  std::unique_ptr<Block[]> Blocks;
  RefHeapDescriptor Desc = {};
  alignas(kCacheLineSize) mutable std::shared_mutex ExtentMutex;
  std::map<uintptr_t, Extent> Extents;
  /// Guards the members from here to the partitions.
  alignas(kCacheLineSize) std::mutex DataMutex;
  std::vector<std::unique_ptr<std::atomic<uint64_t>[]>> Bitmaps;
  uint32_t DataTop = 0;
  uint32_t DataCommitted = 0;
  /// Free block runs as (block count, first block) pairs.
  std::set<std::pair<uint32_t, uint32_t>> FreeRuns;
  /// Free block runs by first block.
  std::map<uint32_t, uint32_t> RunStarts;
  /// Small slot blocks with a free slot, for each size class.
  std::set<uint32_t> ClassBlocks[kClassCount];
  /// Offset of the first dead data slot whose space is not yet back in the
  /// indexes, or 0. The TypeId of each such slot holds the next offset.
  uint32_t PendingFree = 0;
  /// First block of the first dead large slot whose pages a reset left
  /// decommitted, or 0. The Used field of each such block holds the next.
  uint32_t DecommittedHead = 0;
  /// Page operations on dead large data slots.
  struct PageOps {
    /// Resets the pages of a slot that just died.
    Allocator::ResetResult (*Reset)(uint8_t *, uint64_t) noexcept;
    /// Gives pages again to a slot that a reset left decommitted.
    bool (*Recommit)(uint8_t *, uint64_t) noexcept;
  };
  PageOps Pages{&Allocator::reset_chunk, &Allocator::recommit_chunk};
  /// Entries and a bitmap that the reserve functions prepare, so that the
  /// indexes can change without an allocation.
  decltype(FreeRuns)::node_type SpareRun;
  decltype(RunStarts)::node_type SpareStart;
  std::set<uint32_t>::node_type SpareClass;
  std::unique_ptr<std::atomic<uint64_t>[]> SpareBitmap;
  Part Parts[kPartCount];
  alignas(kCacheLineSize) std::mutex BoxMutex;
  std::unordered_map<const void *, uint64_t> Boxes;
};

/// Owning handle of a heap object. It cannot be copied.
template <typename T> class UniqueHeapPtr {
public:
  UniqueHeapPtr() noexcept = default;
  UniqueHeapPtr(std::nullptr_t) noexcept {}
  UniqueHeapPtr(UniqueHeapPtr &&Other) noexcept
      : Heap(std::exchange(Other.Heap, nullptr)),
        Ptr(std::exchange(Other.Ptr, nullptr)),
        Off(std::exchange(Other.Off, 0)) {}
  UniqueHeapPtr &operator=(UniqueHeapPtr &&Other) noexcept {
    if (this != &Other) {
      reset();
      Heap = std::exchange(Other.Heap, nullptr);
      Ptr = std::exchange(Other.Ptr, nullptr);
      Off = std::exchange(Other.Off, 0);
    }
    return *this;
  }
  UniqueHeapPtr(const UniqueHeapPtr &) = delete;
  UniqueHeapPtr &operator=(const UniqueHeapPtr &) = delete;
  ~UniqueHeapPtr() noexcept { reset(); }

  T *get() const noexcept { return Ptr; }
  T &operator*() const noexcept { return *Ptr; }
  T *operator->() const noexcept { return Ptr; }
  explicit operator bool() const noexcept { return Ptr != nullptr; }
  uint64_t getOffset() const noexcept { return Off; }

  void reset() noexcept {
    if (Ptr != nullptr) {
      Heap->destroy(std::exchange(Ptr, nullptr), std::exchange(Off, 0));
      Heap = nullptr;
    }
  }

  /// Give up ownership without destroying the object. `RefHeap::adopt`
  /// takes it back.
  T *release() noexcept {
    Heap = nullptr;
    Off = 0;
    return std::exchange(Ptr, nullptr);
  }

private:
  friend class RefHeap;
  UniqueHeapPtr(RefHeap *H, T *P, uint64_t O) noexcept
      : Heap(H), Ptr(P), Off(O) {}

  RefHeap *Heap = nullptr;
  T *Ptr = nullptr;
  uint64_t Off = 0;
};

/// Shared handle of a heap object. The count lives in the slot header.
template <typename T> class SharedHeapPtr {
public:
  SharedHeapPtr() noexcept = default;
  SharedHeapPtr(std::nullptr_t) noexcept {}
  SharedHeapPtr(const SharedHeapPtr &Other) noexcept
      : Heap(Other.Heap), Header(Other.Header), Ptr(Other.Ptr), Off(Other.Off) {
    if (Ptr != nullptr) {
      Header->RefCount.fetch_add(1, std::memory_order_relaxed);
    }
  }
  SharedHeapPtr(SharedHeapPtr &&Other) noexcept
      : Heap(std::exchange(Other.Heap, nullptr)),
        Header(std::exchange(Other.Header, nullptr)),
        Ptr(std::exchange(Other.Ptr, nullptr)),
        Off(std::exchange(Other.Off, 0)) {}
  SharedHeapPtr &operator=(const SharedHeapPtr &Other) noexcept {
    SharedHeapPtr(Other).swap(*this);
    return *this;
  }
  SharedHeapPtr &operator=(SharedHeapPtr &&Other) noexcept {
    SharedHeapPtr(std::move(Other)).swap(*this);
    return *this;
  }
  ~SharedHeapPtr() noexcept { reset(); }

  T *get() const noexcept { return Ptr; }
  T &operator*() const noexcept { return *Ptr; }
  T *operator->() const noexcept { return Ptr; }
  explicit operator bool() const noexcept { return Ptr != nullptr; }
  uint64_t getOffset() const noexcept { return Off; }
  uint32_t getUseCount() const noexcept {
    return Ptr != nullptr ? Header->RefCount.load(std::memory_order_relaxed)
                          : 0;
  }

  void reset() noexcept {
    if (Ptr != nullptr) {
      if (Header->RefCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        Heap->destroy(Ptr, Off);
      }
      Heap = nullptr;
      Header = nullptr;
      Ptr = nullptr;
      Off = 0;
    }
  }

  void swap(SharedHeapPtr &Other) noexcept {
    std::swap(Heap, Other.Heap);
    std::swap(Header, Other.Header);
    std::swap(Ptr, Other.Ptr);
    std::swap(Off, Other.Off);
  }

private:
  friend class RefHeap;
  SharedHeapPtr(RefHeap *Hp, HeapHeader *Hd, T *P, uint64_t O) noexcept
      : Heap(Hp), Header(Hd), Ptr(P), Off(O) {}

  RefHeap *Heap = nullptr;
  HeapHeader *Header = nullptr;
  T *Ptr = nullptr;
  uint64_t Off = 0;
};

template <typename T, typename... ArgsT>
Expect<UniqueHeapPtr<T>> RefHeap::makeUnique(ArgsT &&...Args) noexcept {
  EXPECTED_TRY(auto Res, construct<T>(std::forward<ArgsT>(Args)...));
  return UniqueHeapPtr<T>(this, Res.Ptr, Res.Off);
}

/// Owning handle of a struct or array data slot. It holds only the offset,
/// because the slot holds field bytes and no C++ object. It cannot be copied.
class UniqueDataSlot {
public:
  UniqueDataSlot() noexcept = default;
  UniqueDataSlot(UniqueDataSlot &&Other) noexcept
      : Heap(std::exchange(Other.Heap, nullptr)),
        Off(std::exchange(Other.Off, 0)) {}
  UniqueDataSlot &operator=(UniqueDataSlot &&Other) noexcept {
    if (this != &Other) {
      reset();
      Heap = std::exchange(Other.Heap, nullptr);
      Off = std::exchange(Other.Off, 0);
    }
    return *this;
  }
  UniqueDataSlot(const UniqueDataSlot &) = delete;
  UniqueDataSlot &operator=(const UniqueDataSlot &) = delete;
  ~UniqueDataSlot() noexcept { reset(); }

  explicit operator bool() const noexcept { return Off != 0; }
  uint64_t getOffset() const noexcept { return Off; }

  void reset() noexcept {
    if (Off != 0) {
      std::exchange(Heap, nullptr)->free(std::exchange(Off, 0));
    }
  }

private:
  friend class RefHeap;
  UniqueDataSlot(RefHeap *H, uint64_t O) noexcept : Heap(H), Off(O) {}

  RefHeap *Heap = nullptr;
  uint64_t Off = 0;
};

/// A new data slot: its owning handle and a checked view of it.
struct NewDataSlot {
  UniqueDataSlot Slot;
  RefHeap::DataView View;
};

inline Expect<NewDataSlot> RefHeap::makeData(HeapKind Kind, uint32_t TypeId,
                                             uint32_t Length,
                                             uint64_t FieldBytes) noexcept {
  assuming(Kind == HeapKind::Struct || Kind == HeapKind::Array);
  EXPECTED_TRY(const auto View,
               allocateDataSlot(Kind, FieldBytes, TypeId, Length));
  return NewDataSlot{UniqueDataSlot(this, View.getOffset()), View};
}

template <typename T> UniqueHeapPtr<T> RefHeap::adopt(T *Ptr) noexcept {
  if (Ptr == nullptr) {
    return {};
  }
  const uint64_t Off = getOffset(Ptr);
  if (Off == 0) {
    return {};
  }
  const auto *Header = getHeader(Off);
  if (Header == nullptr || Header->Kind != HeapTraits<T>::Kind) {
    return {};
  }
  return UniqueHeapPtr<T>(this, Ptr, Off);
}

template <typename T, typename... ArgsT>
Expect<SharedHeapPtr<T>> RefHeap::makeShared(ArgsT &&...Args) noexcept {
  EXPECTED_TRY(auto Res, construct<T>(std::forward<ArgsT>(Args)...));
  return SharedHeapPtr<T>(this, Res.Header, Res.Ptr, Res.Off);
}

} // namespace Runtime
} // namespace WasmEdge

/// Give the runtime copy that defines this function the host heap and the
/// host canonical type table. The plugin loader calls it after it checks the
/// API version of the plugin descriptor.
///
/// Every runtime copy exports this function, the shared library included. A
/// C++ plugin also exports `wasmedge_plugin_refheap_attach` from
/// `EXPORT_GET_DESCRIPTOR`, which calls this function in the runtime copy that
/// the plugin links. The loader calls that hook first, because on Windows a
/// symbol lookup in a plugin does not search the libraries that the plugin
/// imports. A plugin that links the shared library of the host reaches the
/// host function, and the call does nothing. Without either function, the
/// loader takes the plugin to have no runtime copy of its own. The call sets
/// both or neither, and the loader rejects a plugin whose call fails.
///
/// The runtime copy of a plugin works on the C++ objects of the host, their
/// standard library containers and mutexes included. The plugin and the host
/// must use the same compiler ABI, the same C++ standard library, and on
/// Windows the same C runtime. The API version of the descriptor does not
/// check this.
extern "C" WASMEDGE_EXPORT bool wasmedge_refheap_attach(void *Heap,
                                                        void *Types) noexcept;
