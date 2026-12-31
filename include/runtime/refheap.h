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
#include "common/types.h"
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
#include <shared_mutex>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace WasmEdge {
namespace GC {
class Allocator;
class Controller;
} // namespace GC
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

/// Reason of a failed reservation.
enum class AllocFailure : uint8_t {
  /// No slot is free, but the request fits its partition. A free can repair
  /// it.
  Capacity,
  /// The request needs more space than its partition, or the limit of the data
  /// slots, holds in total.
  Impossible,
  /// The system gave no memory for the pages or for the bookkeeping.
  System,
};

/// Public error code of a failed reservation.
constexpr ErrCode::Value toErrCode(AllocFailure) noexcept {
  return ErrCode::Value::RefHeapFull;
}

/// Header at the start of every heap slot.
struct alignas(16) HeapHeader {
  HeapKind Kind;
  uint8_t Reserved;
  /// State word. Every access has the full 16 bits. The collector keeps the
  /// color of the object in its bits `RefHeap::kColorMask`.
  std::atomic<uint16_t> State{0};
  uint32_t SelfOffset;
  uint32_t TypeId;
  /// Length of an array. An object slot keeps its last generation here, also
  /// while it is free.
  uint32_t Length;
  /// Owner count of a SharedHeapPtr.
  std::atomic<uint32_t> RefCount{0};
  /// Slot offset of the next object of the all-object list of the collector. In
  /// a function slot, the forward link of the deferred or the retiring list. In
  /// an exception slot, the node generation of the module of the tag, which a
  /// reader with no lock loads in the same way as `GrayNext`.
  std::atomic<uint32_t> AllNext{0};
  /// In a struct or array slot, the link of the gray list of the collector. In
  /// a function slot, the node index of the module that owns the function, or 0
  /// if no module owns it. In a retiring function slot, the backward link of
  /// the retiring list. So a reader with no lock loads `Generation` after this
  /// field, and ignores the field if the generation is not the expected one. In
  /// an exception slot, the node index of the module of the tag, or 0.
  std::atomic<uint32_t> GrayNext{0};
  /// Generation of the live object, or 0 while the slot is not live.
  std::atomic<uint32_t> Generation{0};
};
static_assert(std::is_standard_layout_v<HeapHeader>);
static_assert(std::is_trivially_destructible_v<HeapHeader>);
static_assert(sizeof(HeapHeader) == 32);
static_assert(alignof(HeapHeader) == 16);
static_assert(offsetof(HeapHeader, Kind) == 0);
static_assert(offsetof(HeapHeader, State) == 2);
static_assert(offsetof(HeapHeader, SelfOffset) == 4);
static_assert(offsetof(HeapHeader, TypeId) == 8);
static_assert(offsetof(HeapHeader, Length) == 12);
static_assert(offsetof(HeapHeader, AllNext) == 20);
static_assert(offsetof(HeapHeader, GrayNext) == 24);
static_assert(offsetof(HeapHeader, Generation) == 28);
static_assert(std::atomic<uint16_t>::is_always_lock_free);
static_assert(sizeof(std::atomic<uint16_t>) == sizeof(uint16_t));
static_assert(alignof(std::atomic<uint16_t>) == alignof(uint16_t));
static_assert(std::atomic<uint64_t>::is_always_lock_free);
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
  ExternBox(const void *H, ExternTag T) noexcept : Host(H), Tag(T) {}
  const void *Host;
  ExternTag Tag;
};
template <> struct HeapTraits<ExternBox> {
  static constexpr HeapKind Kind = HeapKind::ExternBox;
};

/// Heap with a data region and an object region.
///
/// A reference to a slot is a 64-bit word. The low half is the tagged offset
/// of the slot, and the high half is the generation of the object, which is
/// never 0. A slot gives each object a new generation, so the word of a
/// released object does not find a later object. An object slot is not used
/// again when its generations run out. The generations of a data block wrap, so
/// there an old word finds a later object only at the same slot and after an
/// exact multiple of 2^32 - 1 reservations in the block.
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
  /// Bits of the state word of a header that hold the color of the object.
  static constexpr uint16_t kColorMask = 0x0003;
  /// Bit of the state word of an object slot between its reservation and its
  /// commit.
  static constexpr uint16_t kReservedFlag = 0x0004;
  /// Bit of the state word of a function slot whose reference passed the escape
  /// check while no module owned the function. It stays set until the slot is
  /// free. The adoption of the function reads it.
  static constexpr uint16_t kHandedOutFlag = 0x0008;
  /// Bit of the state word of a function slot whose free began during a module
  /// cycle. The slot is not free before that cycle and the destructor of the
  /// function end. The phase gate guards this bit and the two below.
  static constexpr uint16_t kDeferredFlag = 0x0010;
  /// Bit of the state word of a deferred slot whose cycle ended before the
  /// destructor returned.
  static constexpr uint16_t kRetiringFlag = 0x0020;
  /// Bit of the state word of a deferred slot whose destructor returned before
  /// the cycle ended.
  static constexpr uint16_t kDestroyedFlag = 0x0040;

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

  /// The heap shared by the whole process, with its collector. If a flat heap
  /// cannot be created, the global heap uses chunk mode. It is never destroyed.
  /// The library with this copy of the runtime then stays until the process
  /// exits. Starts no thread. Fails with RefHeapUnsupported if this host
  /// supports no mode, with RefHeapFull if the heap cannot be allocated, or
  /// with RuntimeInitFailed if the controller of the collector cannot, or if
  /// the library cannot be kept. A failure publishes nothing, and a later call
  /// tries again.
  WASMEDGE_EXPORT static Expect<RefHeap *> tryGetGlobal() noexcept;

  /// The heap of tryGetGlobal, or null if it cannot be created.
  WASMEDGE_EXPORT static RefHeap *getGlobal() noexcept;

  ~RefHeap() noexcept;
  RefHeap(const RefHeap &) = delete;
  RefHeap &operator=(const RefHeap &) = delete;

  HeapMode getMode() const noexcept { return Mode; }

  /// Controller of the collector of a global heap, or null for a heap that
  /// `create` made.
  GC::Controller *getController() noexcept { return Ctrl.get(); }

  /// Descriptor that compiled code reads to decode a function offset.
  const RefHeapDescriptor &getDescriptor() const noexcept { return Desc; }

  /// Address and size of a slot. The slot starts with its header, and the
  /// fields follow. The view does not own the slot, so it is valid only while
  /// the owner of the slot or its reservation is alive.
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
    /// Word of the slot, if it is a live slot or a reserved data slot.
    uint64_t getOffset() const noexcept {
      const auto &Header = getHeader();
      return makeWord(Header.SelfOffset,
                      Header.Generation.load(std::memory_order_relaxed));
    }
  };

  /// Owner of a reserved slot that no lookup finds yet. The owner fills the
  /// fields after the header and then commits the slot. The destructor rolls a
  /// reservation back that was not committed. The rollback cannot fail and
  /// allocates nothing. A moved reservation can only be destroyed or assigned.
  template <bool Object> class Reservation {
  public:
    Reservation(Reservation &&Other) noexcept
        : Heap(std::exchange(Other.Heap, nullptr)), View(Other.View),
          Off(Other.Off) {}
    Reservation &operator=(Reservation &&Other) noexcept {
      if (this != &Other) {
        reset();
        Heap = std::exchange(Other.Heap, nullptr);
        View = Other.View;
        Off = Other.Off;
      }
      return *this;
    }
    Reservation(const Reservation &) = delete;
    Reservation &operator=(const Reservation &) = delete;
    ~Reservation() noexcept { reset(); }

    /// Word that finds the slot after the commit.
    uint64_t getOffset() const noexcept { return Off; }
    DataView getDataView() const noexcept { return View; }

  private:
    friend class RefHeap;
    Reservation(RefHeap *H, const DataView &V, uint64_t O) noexcept
        : Heap(H), View(V), Off(O) {}
    void reset() noexcept {
      if (Heap != nullptr) {
        if constexpr (Object) {
          Heap->rollbackObject(View);
        } else {
          Heap->rollbackData(View);
        }
        Heap = nullptr;
      }
    }

    RefHeap *Heap;
    DataView View;
    uint64_t Off;
  };
  using DataReservation = Reservation<false>;
  using ObjectReservation = Reservation<true>;

  /// Reserve a struct or array data slot with `Bytes` zero bytes after the
  /// header. The header holds `TypeId` and `Length`.
  WASMEDGE_EXPORT Expected<DataReservation, AllocFailure>
  reserveData(HeapKind Kind, uint32_t TypeId, uint32_t Length,
              uint64_t Bytes) noexcept;
  /// Publish a reserved data slot of this heap. A lookup that finds the slot
  /// sees every field that the owner wrote before the commit.
  WASMEDGE_EXPORT void commitData(DataReservation &&Slot) noexcept;

  /// Bytes of the data slots that are reserved or live.
  uint64_t getDataUsage() const noexcept {
    return DataUsage.load(std::memory_order_relaxed);
  }
  /// Refuse each data slot that would take the usage above `Bytes`.
  void setDataLimit(uint64_t Bytes) noexcept {
    DataLimit.store(Bytes, std::memory_order_relaxed);
  }

  /// Reserve a slot of an object region kind. The bytes after the header are
  /// zero.
  WASMEDGE_EXPORT Expected<ObjectReservation, AllocFailure>
  reserveObject(HeapKind Kind) noexcept;
  /// Publish a reserved object slot of this heap. A lookup that finds the slot
  /// sees the object that the owner constructed before the commit.
  WASMEDGE_EXPORT void commitObject(ObjectReservation &&Slot) noexcept;

  /// Whether `Off` is the start of a live struct or array slot. Takes no lock.
  bool isLiveObject(uint64_t Off) const noexcept;

  /// Free the struct or array slot at `SlotOff`, if it is live. Only the
  /// sweeper calls it, and only after the commitData of the slot returned. It
  /// reads nothing of the slot after the call, because a slot of a block that
  /// is not empty can serve a reservation at once. An empty block or large slot
  /// waits for the next finishSweep. Allocates nothing.
  void sweepFree(uint32_t SlotOff) noexcept;
  /// End a sweep: commit the pages of the decommitted slots again, then give
  /// each empty block and each empty large slot back to the free blocks, those
  /// of a rollback included. A slot whose pages do not come back waits for the
  /// next sweep. Allocates nothing.
  void finishSweep() noexcept;

  /// Allocate a live slot of `Size` bytes with the header. Returns its word.
  Expect<uint64_t> allocate(HeapKind Kind, uint64_t Size) noexcept;

  /// Free the slot at `Off`. The caller already destroyed the object. The free
  /// of a data slot also does the work of finishSweep. In a heap with a
  /// controller, the free of a function slot takes the phase gate, and the
  /// caller first ends its `Generation`, as destroy does, or the marker cannot
  /// read the slot. A slot that is free or reserved does not change.
  WASMEDGE_EXPORT void free(uint64_t Off) noexcept;

  /// Header of the live slot at `Off`, or null.
  ///
  /// The lookups below check that a slot is live when they run. They do not
  /// keep it live. The caller keeps the owner of the slot alive for the lookup
  /// and for every use of the result, because a release by another thread can
  /// clear the header and reuse the storage.
  ///
  /// A later allocation can take the same slot, but with a new generation. A
  /// lookup of the word of a released object therefore fails, except after a
  /// wrap of the generations of a data block. A table, a global, or a field
  /// stores the word and does not keep the object alive.
  WASMEDGE_EXPORT HeapHeader *getHeader(uint64_t Off) const noexcept;

  /// Header of the function slot at `Off` that a marker of the present module
  /// cycle can read, or null: the slot is live, or its free began in this
  /// cycle. The caller holds the phase gate, so no reservation takes a slot
  /// whose free began.
  HeapHeader *findReadableFunction(uint64_t Off) const noexcept;

  /// Object of the live slot of `Kind` at `Off`, or null.
  void *decodeObject(HeapKind Kind, uint64_t Off) const noexcept;

  /// Word of the live slot whose object starts at `Obj`, or 0.
  WASMEDGE_EXPORT uint64_t getOffset(const void *Obj) const noexcept;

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
  /// pointer and tag give the same box until `unboxExtern` releases it. Other
  /// boxes live until the heap is destroyed.
  WASMEDGE_EXPORT Expect<uint64_t>
  boxExtern(const void *Host, ExternTag Tag = ExternTag::Default) noexcept;
  /// Release the box of `Host` and `Tag`, if there is one. The words of the box
  /// then decode to null. Any thread can call this, registered or not, also
  /// while other threads decode the box or a cycle marks.
  WASMEDGE_EXPORT void unboxExtern(const void *Host,
                                   ExternTag Tag = ExternTag::Default) noexcept;

  /// Host pointer of the live box with the tag `Tag` at `Off`, or null.
  WASMEDGE_EXPORT const void *
  getExternHost(uint64_t Off,
                ExternTag Tag = ExternTag::Default) const noexcept;

  /// Owning handle of an object that `UniqueHeapPtr::release` gave out, or
  /// an empty handle if `Ptr` is not a live object of `T` in this heap.
  template <typename T> UniqueHeapPtr<T> adopt(T *Ptr) noexcept;

  template <typename T, typename... ArgsT>
  Expect<SharedHeapPtr<T>> makeShared(ArgsT &&...Args) noexcept;

private:
  friend struct WasmEdge::LayoutDigest;
  template <typename T> friend class UniqueHeapPtr;
  template <typename T> friend class SharedHeapPtr;
  friend struct RefHeapTestAccess;
  friend class GC::Allocator;

  /// Create a heap with its controller, for tryGetGlobal.
  static Expect<RefHeap *> createGlobal() noexcept;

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
    static_assert(isObjectKind(Kind));
    static_assert(alignof(T) <= alignof(HeapHeader));
    static_assert(sizeof(HeapHeader) + sizeof(T) <= getSlotSize(Kind));
    auto Reserved = reserveObject(Kind);
    if (!Reserved) {
      return Unexpect(toErrCode(Reserved.error()));
    }
    const uint64_t Off = Reserved->getOffset();
    uint8_t *Slot = Reserved->getDataView().Slot;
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
        return Unexpect(ErrCode::Value::AllocationFailed);
      }
      Ptr = Req.Ptr;
    }
    if constexpr (HeapStoresOffset<T>::value) {
      Ptr->HeapOffset = Off;
    }
    commitObject(std::move(*Reserved));
    return Constructed<T>{reinterpret_cast<HeapHeader *>(Slot), Ptr, Off};
  }

  template <typename T>
  void destroy([[maybe_unused]] T *Ptr, uint64_t Off) noexcept {
    endLive(Off);
    if constexpr (!std::is_trivially_destructible_v<T>) {
      Ptr->~T();
    }
    free(Off);
  }

  static constexpr uint32_t kMinClassShift = 5;
  static constexpr uint32_t kMaxClassShift = 15;
  static constexpr uint32_t kClassCount = kMaxClassShift - kMinClassShift + 1;
  static constexpr uint32_t kRunBinCount = 17;
  static constexpr uint32_t kPartCount = 3;
  static constexpr uint32_t kNoFreeSlot = UINT32_MAX;
  /// Alignment that keeps data of different writers on different cache lines.
  /// It is a fixed number because the layout is part of the plugin ABI.
  static constexpr std::size_t kCacheLineSize = 64;

  /// State of a block. The lists below link blocks through `Prev` and `Next`.
  /// A slot is occupied while its live bit or its reserved bit is set.
  enum class BlockState : uint8_t {
    /// Not the start of anything below, or not yet in use.
    None,
    /// First or last block of a free run. The first one is on a list of
    /// `RunBins`.
    Free,
    /// Small slots, some of them not occupied. On a list of `PartialBlocks`,
    /// the only one that a reservation takes a slot from.
    Partial,
    /// Small slots, all occupied and some reserved. On `ReservedFullBlocks`.
    ReservedFull,
    /// Small slots, all live. On `FullBlocks`.
    Full,
    /// No slot is occupied. The class word stays until finishSweep resets the
    /// block. On `ReturnedRuns`. The first block of a large slot can have this
    /// state too.
    Returned,
    /// First block of a large slot. On no list.
    Large,
  };

  struct Block {
    /// Class word: first block of the slot in the high half, slot size in the
    /// low half. Zero for a free block.
    std::atomic<uint64_t> Info = 0;
    /// The live bits of the slots, then as many words with their reserved bits.
    /// The reserved bits belong to `DataMutex`.
    std::atomic<std::atomic<uint64_t> *> LiveBits = nullptr;
    /// Occupied slots of a small slot block, the next decommitted slot, or the
    /// other end of a free run.
    uint32_t Used = 0;
    /// Last generation of the slots that start in the block. It goes from
    /// UINT32_MAX to 1, and nothing resets it. Guarded by `DataMutex`.
    uint32_t Generation = 0;
    uint32_t Prev = 0;
    uint32_t Next = 0;
    /// Reserved slots of a small slot block.
    uint16_t Reserved = 0;
    BlockState State = BlockState::None;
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

  // The functions from here to drainReturned need `DataMutex` held.

  /// Attach a bitmap to the block `Start` if it has none. Returns false if the
  /// allocation fails.
  bool prepareBitmap(uint32_t Start) noexcept;
  /// Take `Count` contiguous free blocks, whose first one then has a bitmap.
  /// Takes no block if it fails.
  Expected<uint32_t, AllocFailure> takeBlocks(uint32_t Count) noexcept;
  /// Whether the `Count` blocks at `First` end where the block `Next` starts
  /// in host memory.
  bool isAdjacent(uint32_t First, uint32_t Count, uint32_t Next) const noexcept;
  /// List that a block in `State` is on, or null.
  uint32_t *getList(uint32_t BlockIdx, BlockState State) noexcept;
  void linkBlock(uint32_t &Head, uint32_t BlockIdx) noexcept;
  void unlinkBlock(uint32_t &Head, uint32_t BlockIdx) noexcept;
  /// Change the state of a block that starts a slot or holds small slots, and
  /// move it to the list of that state.
  void moveBlock(uint32_t BlockIdx, BlockState State) noexcept;
  /// A free run with at least `Count` blocks, or 0. The run is the smallest
  /// one of the bin of `Count`, or else the first run of the next bin that has
  /// one. Each run of a higher bin has more than `Count` blocks.
  uint32_t findRun(uint32_t Count) const noexcept;
  void linkRun(uint32_t Start, uint32_t Count) noexcept;
  void unlinkRun(uint32_t Start) noexcept;
  /// Add the free blocks to the free runs and merge the run with neighbor
  /// runs that are contiguous in host memory.
  void addRun(uint32_t Start, uint32_t Count) noexcept;
  /// Mark the blocks as one large slot of `SlotSize` bytes, or the one block
  /// as a block of small slots.
  void setupBlocks(uint32_t Start, uint32_t Count, uint32_t SlotSize) noexcept;
  /// Clear or discard the bytes of a slot that is neither live nor reserved,
  /// and give it back with releaseData. A large slot whose pages stay
  /// decommitted waits in the decommitted list instead.
  void retireData(uint8_t *Slot, uint32_t BlockIdx, uint32_t SlotSize) noexcept;
  /// Account for the end of one occupied slot of the block `BlockIdx`.
  void releaseData(uint32_t BlockIdx, uint32_t SlotSize) noexcept;
  /// Release each decommitted slot that gets its pages again. The other slots
  /// stay in the list.
  void releasePending() noexcept;
  /// Reset each returned block and large slot, and add it to the free runs.
  void drainReturned() noexcept;
  WASMEDGE_EXPORT void rollbackData(const DataView &View) noexcept;

  WASMEDGE_EXPORT void rollbackObject(const DataView &View) noexcept;
  /// Whether the collector frees the slot at `Off`: a function slot of a heap
  /// with a controller.
  bool isCollectorFreed(uint64_t Off) const noexcept {
    return Ctrl != nullptr && getObjectKind(Off) == HeapKind::Function;
  }
  void freeObject(uint64_t Off) noexcept;
  /// Clear the object slot `Slot` and put it on the free list, unless its
  /// generations ran out. Call it with the mutex of `P` held.
  void releaseObject(Part &P, uint8_t *Slot) noexcept;
  /// Write the header of a reserved slot, except `Length` and `Generation`.
  static void initHeader(uint8_t *Slot, HeapKind Kind, uint32_t Off,
                         uint32_t TypeId, uint16_t State) noexcept;
  /// Hide the object slot at `Off` from the lookups before its object ends.
  WASMEDGE_EXPORT void endLive(uint64_t Off) noexcept;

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
  /// End the live data slot. Call it with `DataMutex` held.
  void endData(const SlotRecord &Found) noexcept;
  /// Header of the allocated struct or array slot at `SlotOff`. Only for the
  /// object lists of the collector, because it checks nothing.
  HeapHeader &getHeaderAt(uint32_t SlotOff) const noexcept {
    return *reinterpret_cast<HeapHeader *>(getDataAddr(SlotOff));
  }
  /// Same for an object slot, live or not.
  HeapHeader &getObjectHeaderAt(uint32_t SlotOff) const noexcept {
    return *reinterpret_cast<HeapHeader *>(getObjectAddr(SlotOff));
  }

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
  std::unique_ptr<GC::Controller> Ctrl;
  alignas(kCacheLineSize) mutable std::shared_mutex ExtentMutex;
  std::map<uintptr_t, Extent> Extents;
  /// Guards the members from here to the partitions.
  alignas(kCacheLineSize) std::mutex DataMutex;
  /// Written with `DataMutex` held.
  std::atomic<uint64_t> DataUsage = 0;
  std::atomic<uint64_t> DataLimit = UINT64_MAX;
  uint32_t DataTop = 0;
  uint32_t DataCommitted = 0;
  /// First block of each block list. The index 0 ends a list, because no slot
  /// uses the block 0.
  ///
  /// Free runs, by the binary logarithm of their block count.
  uint32_t RunBins[kRunBinCount] = {};
  /// Blocks of small slots, by size class.
  uint32_t PartialBlocks[kClassCount] = {};
  uint32_t ReservedFullBlocks[kClassCount] = {};
  uint32_t FullBlocks[kClassCount] = {};
  /// Empty blocks and large slots that wait for the next finishSweep.
  uint32_t ReturnedRuns = 0;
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
  Part Parts[kPartCount];
  /// Guards the boxes and their contents. A thread takes the mutex of the box
  /// partition under it, and no lock of the collector.
  alignas(kCacheLineSize) mutable std::mutex BoxMutex;
  /// Boxes of each tag by their host pointer.
  std::unordered_map<const void *, uint64_t> Boxes[kExternTagCount];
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
  friend struct WasmEdge::LayoutDigest;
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
  auto Reserved = reserveData(Kind, TypeId, Length, FieldBytes);
  if (!Reserved) {
    return Unexpect(toErrCode(Reserved.error()));
  }
  const auto View = Reserved->getDataView();
  commitData(std::move(*Reserved));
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

/// Attach hook of the plugin loaders before the shared state existed. Always
/// returns false and does nothing, because a copy that gets only the heap and
/// the type table would miss the collector. A runtime copy attaches with
/// `wasmedge_plugin_runtime_attach_v1`.
///
/// `EXPORT_GET_DESCRIPTOR` still exports `wasmedge_plugin_refheap_attach` from
/// each C++ plugin, which calls this function.
extern "C" WASMEDGE_EXPORT bool wasmedge_refheap_attach(void *Heap,
                                                        void *Types) noexcept;
