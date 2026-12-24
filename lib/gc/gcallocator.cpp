// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "gc/allocator.h"

#include "gc/controller.h"
#include "runtime/instance/elem.h"
#include "runtime/instance/exception.h"
#include "runtime/instance/global.h"
#include "runtime/instance/module.h"
#include "runtime/instance/table.h"
#include "runtime/refslot.h"
#include "runtime/typetable.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <new>
#include <stdexcept>
#include <utility>

namespace WasmEdge {
namespace GC {

using Runtime::ContainerRecord;
using Runtime::HeapHeader;
using Runtime::HeapKind;
using Runtime::RefHeap;

namespace {

/// Call `F` with the word of each reference field of a live struct or array.
template <typename Fn>
void forEachReference(const HeapHeader &Header, Fn &&F) noexcept {
  const auto &Types = Runtime::CanonicalTypeTable::getGlobal();
  const auto &Fields =
      Types.getType(Header.TypeId).getCompositeType().getFieldTypes();
  const auto *Payload =
      reinterpret_cast<const uint8_t *>(&Header) + sizeof(HeapHeader);
  const auto Load = [Payload](uint64_t Pos) noexcept {
    return Runtime::RefSlot::loadRelaxed(
        reinterpret_cast<const uint64_t *>(Payload + Pos));
  };
  if (Header.Kind == HeapKind::Struct) {
    const auto Positions = Types.getStructLayout(Header.TypeId).FieldPositions;
    assuming(Positions.size() == Fields.size());
    for (size_t I = 0; I < Fields.size(); ++I) {
      if (Fields[I].getStorageType().isRefType()) {
        F(Load(Positions[I]));
      }
    }
  } else if (Fields[0].getStorageType().isRefType()) {
    for (uint64_t I = 0; I < Header.Length; ++I) {
      F(Load(I * sizeof(uint64_t)));
    }
  }
}

/// Call `F` with the word of each reference of a container. No other thread
/// changes the storage or the size of the container meanwhile: its entry lock
/// is held, or for a table and a global, the mutators are stopped or this
/// thread is the only user. A table grows only while it stops the mutators.
template <typename Fn>
void forEachEdge(ContainerRecord::Kind Kind, const void *Container,
                 Fn &&F) noexcept {
  const auto Visit = [&F](const RefVariant &Ref) noexcept {
    F(Runtime::RefSlot::loadRelaxed(Runtime::RefSlot::word(Ref)));
  };
  switch (Kind) {
  case ContainerRecord::Kind::Table: {
    const auto &Tab =
        *static_cast<const Runtime::Instance::TableInstance *>(Container);
    Visit(Tab.getInitValue());
    const RefVariant *const Refs = Tab.getDataPtr();
    for (uint64_t I = 0; I < Tab.getSize(); ++I) {
      Visit(Refs[I]);
    }
    break;
  }
  case ContainerRecord::Kind::Global:
    Visit(static_cast<const Runtime::Instance::GlobalInstance *>(Container)
              ->getValue()
              .get<RefVariant>());
    break;
  case ContainerRecord::Kind::Element:
    for (const auto &Ref :
         static_cast<const Runtime::Instance::ElementInstance *>(Container)
             ->getRefs()) {
      Visit(Ref);
    }
    break;
  }
}

/// Allocator of the heap of the process, or null if the heap cannot start.
Allocator *getGlobalAllocator() noexcept {
  const auto Heap = RefHeap::tryGetGlobal();
  return Heap ? &(*Heap)->getController()->getAllocator() : nullptr;
}

/// Whether the word is a reference that only a started heap gives.
constexpr bool isHeapWord(uint64_t Word) noexcept {
  return RefHeap::isDataOffset(Word) || RefHeap::isObjectOffset(Word);
}

} // namespace

template <typename T> void Allocator::linkNode(T *&Head, T &Node) noexcept {
  Node.Prev = nullptr;
  Node.Next = std::exchange(Head, &Node);
  if (Node.Next != nullptr) {
    Node.Next->Prev = &Node;
  }
}

template <typename T> void Allocator::unlinkNode(T *&Head, T &Node) noexcept {
  (Node.Prev != nullptr ? Node.Prev->Next : Head) = Node.Next;
  if (Node.Next != nullptr) {
    Node.Next->Prev = Node.Prev;
  }
}

Allocator::~Allocator() noexcept {
  assuming(Exceptions == nullptr && Containers == nullptr);
  assuming(std::all_of(Roots.begin(), Roots.end(), [](const RootRegistry &Reg) {
    return Reg.Head == nullptr;
  }));
  freeRoots(HostRoots.Released);
  for (auto *const Root : HostRoots.ByRef) {
    freeRoots(Root);
  }
}

template <Allocator::HostRoot::Links Allocator::HostRoot::*List>
void Allocator::linkRoot(HostRoot *&Head, HostRoot &Root) noexcept {
  auto &Links = Root.*List;
  Links = {nullptr, std::exchange(Head, &Root)};
  if (Links.Next != nullptr) {
    (Links.Next->*List).Prev = &Root;
  }
}

template <Allocator::HostRoot::Links Allocator::HostRoot::*List>
void Allocator::unlinkRoot(HostRoot *&Head, HostRoot &Root) noexcept {
  const auto &Links = Root.*List;
  (Links.Prev != nullptr ? (Links.Prev->*List).Next : Head) = Links.Next;
  if (Links.Next != nullptr) {
    (Links.Next->*List).Prev = Links.Prev;
  }
}

void Allocator::freeRoots(HostRoot *Root) noexcept {
  while (Root != nullptr) {
    delete std::exchange(Root, Root->ByRef.Next);
  }
}

Allocator::HostRoot *&
Allocator::HostRootIndex::getBucket(std::vector<HostRoot *> &Buckets,
                                    const void *Producer,
                                    uint64_t Off) noexcept {
  uint64_t Hash = reinterpret_cast<uintptr_t>(Producer) +
                  Off * UINT64_C(0x9E3779B97F4A7C15);
  Hash = (Hash ^ (Hash >> 32)) * UINT64_C(0xD6E8FEB86659FD93);
  return Buckets[static_cast<size_t>(Hash >> 32) & (Buckets.size() - 1)];
}

void Allocator::HostRootIndex::insert(HostRoot &Root) noexcept {
  linkRoot<&HostRoot::ByRef>(getBucket(ByRef, Root.Producer, Root.Offset),
                             Root);
  linkRoot<&HostRoot::ByProducer>(getBucket(ByProducer, Root.Producer, 0),
                                  Root);
  ++Count;
}

void Allocator::HostRootIndex::remove(HostRoot &Root) noexcept {
  unlinkRoot<&HostRoot::ByRef>(getBucket(ByRef, Root.Producer, Root.Offset),
                               Root);
  unlinkRoot<&HostRoot::ByProducer>(getBucket(ByProducer, Root.Producer, 0),
                                    Root);
  --Count;
}

Allocator::HostRoot *Allocator::HostRootIndex::find(const void *Producer,
                                                    uint64_t Off) noexcept {
  if (ByRef.empty()) {
    return nullptr;
  }
  auto *Root = getBucket(ByRef, Producer, Off);
  while (Root != nullptr &&
         (Root->Producer != Producer || Root->Offset != Off)) {
    Root = Root->ByRef.Next;
  }
  return Root;
}

template <typename Fn>
void Allocator::HostRootIndex::forEachOf(const void *Producer, Fn &&F) {
  if (ByProducer.empty()) {
    return;
  }
  for (auto *Root = getBucket(ByProducer, Producer, 0); Root != nullptr;) {
    auto &Current = *std::exchange(Root, Root->ByProducer.Next);
    if (Current.Producer == Producer) {
      F(Current);
    }
  }
}

template <typename Fn>
void Allocator::HostRootIndex::forEachOffset(Fn &&F) const {
  const auto Walk = [&F](const HostRoot *Root) {
    for (; Root != nullptr; Root = Root->ByRef.Next) {
      F(Root->Offset);
    }
  };
  for (const auto *const Bucket : ByRef) {
    Walk(Bucket);
  }
  Walk(Released);
}

Allocator::GateLock::GateLock(Allocator &A) noexcept
    : Alloc(A), Lock(A.GateMtx) {
  setOwner(std::this_thread::get_id());
}

Allocator::GateLock::~GateLock() noexcept {
  if (Lock.owns_lock()) {
    unlock();
  }
}

void Allocator::GateLock::lock() noexcept {
  Lock.lock();
  setOwner(std::this_thread::get_id());
}

void Allocator::GateLock::unlock() noexcept {
  setOwner({});
  Lock.unlock();
}

template <typename Pred>
void Allocator::GateLock::wait(std::condition_variable &CV,
                               Pred &&Done) noexcept {
  setOwner({});
  CV.wait(Lock, std::forward<Pred>(Done));
  setOwner(std::this_thread::get_id());
}

void Allocator::GateLock::setOwner(std::thread::id Id) noexcept {
  Alloc.GateOwner.store(Id, std::memory_order_relaxed);
}

bool Allocator::ownsGate() const noexcept {
  return GateOwner.load(std::memory_order_relaxed) ==
         std::this_thread::get_id();
}

Allocator::Color Allocator::getColor(const HeapHeader &Header) noexcept {
  return static_cast<Color>(Header.State.load(std::memory_order_relaxed) &
                            RefHeap::kColorMask);
}

void Allocator::setColor(HeapHeader &Header, Color C) noexcept {
  uint16_t Old = Header.State.load(std::memory_order_relaxed);
  while (!Header.State.compare_exchange_weak(
      Old,
      static_cast<uint16_t>((Old & ~RefHeap::kColorMask) |
                            static_cast<uint16_t>(C)),
      std::memory_order_relaxed)) {
  }
}

void Allocator::setHooks(Hooks H) noexcept { TestHooks = std::move(H); }

Expect<RefHeap::DataReservation> Allocator::reserve(HeapKind Kind,
                                                    uint32_t TypeId,
                                                    uint32_t Length,
                                                    uint64_t Bytes) noexcept {
  auto Slot = Heap.reserveData(Kind, TypeId, Length, Bytes);
  for (int Retries = 0;
       !Slot && Slot.error() == Runtime::AllocFailure::Capacity &&
       Retries < kMaxPressureCycles && Ctrl.makeRoom();
       ++Retries) {
    if (TestHooks.PressureRetry) {
      TestHooks.PressureRetry();
    }
    Slot = Heap.reserveData(Kind, TypeId, Length, Bytes);
  }
  if (!Slot) {
    return Unexpect(toErrCode(Slot.error()));
  }
  return std::move(*Slot);
}

RefVariant Allocator::publish(RefHeap::DataReservation &&Slot) noexcept {
  const uint64_t Off = Slot.getOffset();
  const uint32_t SlotOff = RefHeap::getSlotOffset(Off);
  auto &Header = Slot.getDataView().getHeader();
  GateLock Gate(*this);
  const auto Current = getPhase().Current;
  if (Current == Phase::Marking) {
    pushGrayLocked(SlotOff, Header);
  } else {
    setColor(Header,
             Current == Phase::Sweeping ? MarkColor : getOther(MarkColor));
  }
  {
    std::unique_lock Lock(AllMtx);
    Header.AllNext = std::exchange(AllHead, SlotOff);
  }
  Heap.commitData(std::move(Slot));
  return Header.Kind == HeapKind::Struct ? RefVariant::makeStruct(Off)
                                         : RefVariant::makeArray(Off);
}

void Allocator::storeRef(uint64_t *Slot, RefVariant New) noexcept {
  shade(Runtime::RefSlot::exchange(Slot, New.getOffset()));
}

void Allocator::shade(uint64_t Off) noexcept {
  if (RefHeap::isDataOffset(Off) && getPhase().Current == Phase::Marking) {
    const GateLock Gate(*this);
    shadeLocked(Off);
  }
}

void Allocator::shadeLocked(uint64_t Off) noexcept {
  assuming(ownsGate());
  if (!RefHeap::isDataOffset(Off) || getPhase().Current != Phase::Marking ||
      Aborted) {
    return;
  }
  if (auto *Header = Heap.getHeader(Off);
      Header != nullptr && getColor(*Header) == getOther(MarkColor)) {
    pushGrayLocked(RefHeap::getSlotOffset(Off), *Header);
  }
}

void Allocator::shadeRefs(Span<const RefVariant> Refs) noexcept {
  if (getPhase().Current != Phase::Marking) {
    return;
  }
  GateLock Gate(*this, std::defer_lock);
  shadeInBatches(Gate, [Refs](auto &&Shade) noexcept {
    for (const auto &Ref : Refs) {
      Shade(Runtime::RefSlot::loadRelaxed(Runtime::RefSlot::word(Ref)));
    }
  });
}

template <typename Fn> void Allocator::shadeEach(Fn &&ForEach) noexcept {
  if (getPhase().Current == Phase::Marking) {
    const GateLock Gate(*this);
    ForEach([this](uint64_t Off) noexcept { shadeLocked(Off); });
  }
}

void Allocator::insertRoots(RootKind Kind, RootBlock &Block) noexcept {
  auto &Registry = getRegistry(Kind);
  const std::unique_lock Lock(Registry.Mtx);
  if (Kind == RootKind::Host) {
    insertHostRoots(Block);
  } else {
    linkNode(Registry.Head, Block);
  }
  shadeBlock(Block);
}

void Allocator::insertHostRoots(RootBlock &Block) noexcept {
  for (const uint64_t Off : Block.Offsets) {
    if (Off != 0) {
      auto &Root = *std::exchange(Block.Spare, Block.Spare->ByRef.Next);
      Root.Producer = Block.Producer;
      Root.Offset = Off;
      HostRoots.insert(Root);
    }
  }
}

void Allocator::reserveHostIndex(size_t Count) {
  constexpr size_t kMinBuckets = 64;
  auto &Mtx = getRegistry(RootKind::Host).Mtx;
  size_t Buckets = kMinBuckets;
  {
    const std::unique_lock Lock(Mtx);
    const size_t Needed = HostRoots.Count + Count;
    if (Needed <= HostRoots.ByRef.size()) {
      return;
    }
    while (Buckets < Needed) {
      Buckets *= 2;
    }
  }
  // The old buckets go after the mutex.
  std::vector<HostRoot *> ByRef(Buckets), ByProducer(Buckets);
  const std::unique_lock Lock(Mtx);
  if (Buckets <= HostRoots.ByRef.size()) {
    return;
  }
  ByRef.swap(HostRoots.ByRef);
  ByProducer.swap(HostRoots.ByProducer);
  HostRoots.Count = 0;
  for (auto *Root : ByRef) {
    while (Root != nullptr) {
      HostRoots.insert(*std::exchange(Root, Root->ByRef.Next));
    }
  }
}

void Allocator::removeRoots(RootKind Kind, RootBlock &Block) noexcept {
  auto &Registry = getRegistry(Kind);
  const std::unique_lock Lock(Registry.Mtx);
  unlinkNode(Registry.Head, Block);
  shadeBlock(Block);
}

void Allocator::replaceRoot(RootKind Kind, RootBlock &Block, uint32_t Index,
                            RefVariant Ref) noexcept {
  const std::unique_lock Lock(getRegistry(Kind).Mtx);
  const uint64_t Old = Block.replace(Index, Ref);
  shadeEach([&](auto &&Shade) noexcept {
    Shade(Old);
    Shade(Ref.getOffset());
  });
}

uint64_t Allocator::RootBlock::replace(uint32_t Index,
                                       RefVariant Ref) noexcept {
  const uint64_t Old = std::exchange(Offsets[Index], Ref.getOffset());
  Count -= Old != 0 ? 1 : 0;
  Count += Offsets[Index] != 0 ? 1 : 0;
  return Old;
}

void Allocator::shadeBlock(const RootBlock &Block) noexcept {
  shadeEach([&](auto &&Shade) noexcept {
    for (const uint64_t Off : Block.Offsets) {
      Shade(Off);
    }
  });
}

bool Allocator::releaseRef(const void *Producer, RefVariant Ref) noexcept {
  if (Ref.isNull()) {
    return false;
  }
  auto *const Callback = Ctrl.findCallbackRecord();
  HostRoot *Root;
  {
    const std::unique_lock Lock(getRegistry(RootKind::Host).Mtx);
    Root = HostRoots.find(Producer, Ref.getOffset());
    if (Root == nullptr) {
      return false;
    }
    HostRoots.remove(*Root);
    if (Callback != nullptr) {
      deferRoot(*Root, Callback->LastRelease, Callback->Callbacks);
      return true;
    }
    shade(Ref.getOffset());
  }
  delete Root;
  return true;
}

void Allocator::releaseAllRefs(const void *Producer) noexcept {
  auto *const Callback = Ctrl.findCallbackRecord();
  HostRoot *Ended = nullptr;
  {
    const std::unique_lock Lock(getRegistry(RootKind::Host).Mtx);
    if (Callback != nullptr) {
      HostRoots.forEachOf(Producer, [&](HostRoot &Root) noexcept {
        HostRoots.remove(Root);
        deferRoot(Root, Callback->LastRelease, Callback->Callbacks);
      });
    } else {
      shadeEach([&](auto &&Shade) noexcept {
        HostRoots.forEachOf(
            Producer, [&](HostRoot &Root) noexcept { Shade(Root.Offset); });
      });
      HostRoots.forEachOf(Producer, [&](HostRoot &Root) noexcept {
        HostRoots.remove(Root);
        Root.ByRef.Next = std::exchange(Ended, &Root);
      });
    }
  }
  freeRoots(Ended);
}

void Allocator::deferRoot(HostRoot &Root, HostRoot *&Last,
                          uint32_t Depth) noexcept {
  Root.Depth = Depth;
  linkRoot<&HostRoot::ByRef>(HostRoots.Released, Root);
  Root.ByProducer = {nullptr, std::exchange(Last, &Root)};
}

Allocator::HostRoot *Allocator::endDeferredRoots(HostRoot *Last,
                                                 uint32_t Depth) noexcept {
  HostRoot *Ended = nullptr;
  {
    const std::unique_lock Lock(getRegistry(RootKind::Host).Mtx);
    shadeEach([&](auto &&Shade) noexcept {
      for (const auto *Root = Last; Root != nullptr && Root->Depth > Depth;
           Root = Root->ByProducer.Next) {
        Shade(Root->Offset);
      }
    });
    while (Last != nullptr && Last->Depth > Depth) {
      auto &Root = *std::exchange(Last, Last->ByProducer.Next);
      unlinkRoot<&HostRoot::ByRef>(HostRoots.Released, Root);
      Root.ByRef.Next = std::exchange(Ended, &Root);
    }
  }
  freeRoots(Ended);
  return Last;
}

size_t Allocator::getRootCount(RootKind Kind, const void *Producer) noexcept {
  auto &Registry = getRegistry(Kind);
  const std::unique_lock Lock(Registry.Mtx);
  size_t Count = 0;
  if (Kind == RootKind::Host) {
    HostRoots.forEachOf(Producer, [&](HostRoot &) noexcept { ++Count; });
    return Count;
  }
  for (const auto *Block = Registry.Head; Block != nullptr;
       Block = Block->Next) {
    Count += Block->Producer == Producer ? Block->Count : 0;
  }
  return Count;
}

void Allocator::addException(
    Runtime::Instance::ExceptionInstance &Exn) noexcept {
  const std::unique_lock Lock(ExceptionMtx);
  linkNode(Exceptions, Exn);
  shadeEach([&](auto &&Shade) noexcept { Exn.forEachReference(Shade); });
}

void Allocator::removeException(
    Runtime::Instance::ExceptionInstance &Exn) noexcept {
  const std::unique_lock Lock(ExceptionMtx);
  unlinkNode(Exceptions, Exn);
  shadeEach([&](auto &&Shade) noexcept { Exn.forEachReference(Shade); });
}

void Allocator::registerContainer(
    ContainerRecord &R,
    const Runtime::Instance::ModuleInstance *Owner) noexcept {
  const std::unique_lock Lock(ContainerMtx);
  if (R.isRegistered()) {
    return;
  }
  if (Owner != nullptr) {
    R.Owner = Owner;
  }
  insertContainer(R);
}

void Allocator::adoptContainer(
    ContainerRecord &R,
    const Runtime::Instance::ModuleInstance &Owner) noexcept {
  {
    const std::unique_lock Lock(ContainerMtx);
    R.Owner = &Owner;
    if (!R.isRegistered()) {
      insertContainer(R);
      return;
    }
    if (!deferSweep(R)) {
      return;
    }
  }
  std::shared_lock<std::shared_mutex> Entries;
  if (R.ThisKind == ContainerRecord::Kind::Element) {
    Entries = R.lockShared();
  }
  finishEdges(R);
}

void Allocator::unregisterContainer(ContainerRecord &R) noexcept {
  std::unique_lock Lock(ContainerMtx);
  assuming(R.Alloc.load(std::memory_order_relaxed) == this);
  const bool Pending = deferSweep(R);
  R.Alloc.store(nullptr, std::memory_order_release);
  if (Pending || R.Claims != 0) {
    Lock.unlock();
    {
      const NativeScope Native(Ctrl);
      Lock.lock();
      ClaimCV.wait(Lock, [&R]() noexcept { return R.Claims == 0; });
      Lock.unlock();
      if (Pending) {
        const auto Entries = R.lockShared();
        finishEdges(R);
      }
    }
    Lock.lock();
  }
  unlinkNode(Containers, R);
}

void Allocator::insertContainer(ContainerRecord &R) noexcept {
  assuming(R.Scans);
  linkNode(Containers, R);
  R.VisitSeq = 0;
  shadeEach([&R](auto &&Shade) noexcept {
    forEachEdge(R.ThisKind, R.ThisContainer, Shade);
  });
  R.Alloc.store(this, std::memory_order_release);
}

bool Allocator::deferSweep(const ContainerRecord &R) noexcept {
  const GateLock Gate(*this);
  const auto Now = getPhase();
  if (Now.Current != Phase::Marking || R.VisitSeq == Now.Seq || Aborted) {
    return false;
  }
  ++PendingEdges;
  return true;
}

void Allocator::finishEdges(const ContainerRecord &R) noexcept {
  GateLock Gate(*this, std::defer_lock);
  shadeInBatches(Gate, [&R](auto &&Shade) noexcept {
    forEachEdge(R.ThisKind, R.ThisContainer, Shade);
  });
  if (--PendingEdges == 0) {
    QuietCV.notify_one();
  }
}

void Allocator::pushGrayLocked(uint32_t SlotOff, HeapHeader &Header) noexcept {
  assuming(ownsGate());
  setColor(Header, Color::Gray);
  Header.GrayNext = std::exchange(GrayHead, SlotOff);
  if (Header.GrayNext == 0) {
    WorkCV.notify_one();
  }
}

void Allocator::setPhaseLocked(Phase P) noexcept {
  assuming(ownsGate());
  auto Next = getPhase();
  Next.Current = P;
  if (P == Phase::Marking) {
    ++Next.Seq;
    Next.Kind = CycleKind::Object;
  }
  Word.store(packPhase(Next), std::memory_order_seq_cst);
}

void Allocator::releaseWorkers(WorkerSignals &S) noexcept {
  const GateLock Gate(*this);
  S.Started = true;
  WorkCV.notify_all();
}

void Allocator::stopWorkers(WorkerSignals &S) noexcept {
  const GateLock Gate(*this);
  S.Stop = true;
  WorkCV.notify_all();
}

void Allocator::wakeDriver() noexcept {
  const GateLock Gate(*this);
  DriverWanted = true;
  WorkCV.notify_one();
}

void Allocator::wakeCoordinator() noexcept {
  const GateLock Gate(*this);
  QuietCV.notify_all();
}

bool Allocator::canTraceLocked() const noexcept {
  return GrayHead != 0 && !Ctrl.isShutDown();
}

bool Allocator::serveCycles(const WorkerSignals &S) noexcept {
  GateLock Gate(*this);
  while (true) {
    Gate.wait(WorkCV, [&]() noexcept {
      return S.Stop || (S.Started && (canTraceLocked() || DriverWanted));
    });
    if (S.Stop) {
      return false;
    }
    if (!canTraceLocked()) {
      DriverWanted = false;
      return true;
    }
    traceOne(Gate);
  }
}

void Allocator::traceOne(GateLock &Lock) noexcept {
  auto &Header = Heap.getHeaderAt(GrayHead);
  GrayHead = std::exchange(Header.GrayNext, 0);
  setColor(Header, MarkColor);
  ++ActiveTracers;
  if (GrayHead != 0) {
    WorkCV.notify_one();
  }
  Lock.unlock();
  if (TestHooks.TracerPause) {
    TestHooks.TracerPause();
  }
  shadeInBatches(Lock, [&Header](auto &&Shade) noexcept {
    forEachReference(Header, Shade);
  });
  if (--ActiveTracers == 0) {
    QuietCV.notify_one();
  }
}

template <typename Fn>
void Allocator::shadeInBatches(GateLock &Lock, Fn &&ForEach) noexcept {
  std::array<uint64_t, 64> Batch;
  size_t Count = 0;
  const auto ShadeBatchLocked = [&]() noexcept {
    for (size_t I = 0; I < Count; ++I) {
      shadeLocked(Batch[I]);
    }
    Count = 0;
  };
  ForEach([&](uint64_t Ref) noexcept {
    if (!RefHeap::isDataOffset(Ref)) {
      return;
    }
    if (Count == Batch.size()) {
      Lock.lock();
      ShadeBatchLocked();
      Lock.unlock();
    }
    Batch[Count++] = Ref;
  });
  Lock.lock();
  ShadeBatchLocked();
}

bool Allocator::runCycle() noexcept {
  if (TestHooks.PreCycle) {
    TestHooks.PreCycle();
  }
  const bool Stopped = Ctrl.stopMutators(ExclusiveState::Collect);
  if (Stopped) {
    {
      const GateLock Gate(*this);
      setPhaseLocked(Phase::Marking);
    }
    scanRoots();
  }
  Ctrl.resumeMutators();
  if (!Stopped || !mark() || !sweep()) {
    abortCycle();
    return false;
  }
  endCycle();
  return true;
}

void Allocator::scanRoots() noexcept {
  {
    const GateLock Gate(*this);
    Ctrl.forEachStackRoot([this](const ValVariant &Val) noexcept {
      if (isZeroAbove(Val, sizeof(RefVariant))) {
        shadeLocked(Val.get<RefVariant>().getOffset());
      }
    });
    Ctrl.forEachAuxRoot([this](const RefVariant &Ref) noexcept {
      shadeLocked(Ref.getOffset());
    });
    Ctrl.forEachShadowRoot([this](uint64_t Off) noexcept { shadeLocked(Off); });
  }
  {
    const std::unique_lock Lock(getRegistry(RootKind::Host).Mtx);
    GateLock Gate(*this, std::defer_lock);
    shadeInBatches(Gate, [this](auto &&Shade) noexcept {
      HostRoots.forEachOffset(Shade);
    });
  }
  for (auto &Registry : Roots) {
    const std::unique_lock Lock(Registry.Mtx);
    for (const auto *Block = Registry.Head; Block != nullptr;
         Block = Block->Next) {
      shadeBlock(*Block);
    }
  }
  {
    const std::unique_lock Lock(ExceptionMtx);
    shadeEach([this](auto &&Shade) noexcept {
      for (const auto *Exn = Exceptions; Exn != nullptr; Exn = Exn->Next) {
        Exn->forEachReference(Shade);
      }
    });
  }
  scanContainers();
}

void Allocator::scanContainers() noexcept {
  std::unique_lock Lock(ContainerMtx);
  for (auto *R = Containers; R != nullptr;) {
    // An unregistration shades the references of a closed container.
    if (R->isRegistered()) {
      assuming(R->Scans);
      ++R->Claims;
      GateLock Gate(*this);
      R->VisitSeq = getPhase().Seq;
      ++ActiveTracers;
      Gate.unlock();
      Lock.unlock();
      {
        std::shared_lock<std::shared_mutex> Entries;
        if (R->ThisKind == ContainerRecord::Kind::Element) {
          Entries = R->lockShared();
        }
        shadeInBatches(Gate, [R](auto &&Shade) noexcept {
          forEachEdge(R->ThisKind, R->ThisContainer, Shade);
        });
        if (--ActiveTracers == 0) {
          QuietCV.notify_one();
        }
        Gate.unlock();
      }
      Lock.lock();
      if (--R->Claims == 0) {
        ClaimCV.notify_all();
      }
    }
    R = R->Next;
  }
}

bool Allocator::mark() noexcept {
  GateLock Gate(*this);
  while (true) {
    while (GrayHead != 0 || ActiveTracers != 0 || PendingEdges != 0) {
      if (Ctrl.isShutDown()) {
        return false;
      }
      if (GrayHead != 0) {
        traceOne(Gate);
      } else {
        Gate.wait(QuietCV, [this]() noexcept {
          return GrayHead != 0 || Ctrl.isShutDown() ||
                 (ActiveTracers == 0 && PendingEdges == 0);
        });
      }
    }
    Gate.unlock();
    if (TestHooks.PreTerminationCAS) {
      TestHooks.PreTerminationCAS();
    }
    if (!Ctrl.stopMutators(ExclusiveState::Collect)) {
      Ctrl.resumeMutators();
      return false;
    }
    Gate.lock();
    const bool Done = GrayHead == 0 && ActiveTracers == 0 && PendingEdges == 0;
    if (Done) {
      setPhaseLocked(Phase::Sweeping);
    }
    Gate.unlock();
    Ctrl.resumeMutators();
    if (Done) {
      return true;
    }
    Gate.lock();
  }
}

bool Allocator::sweep() noexcept {
  if (TestHooks.SweepPause) {
    TestHooks.SweepPause();
  }
  uint32_t Next;
  {
    const GateLock Gate(*this);
    if (!Ctrl.commitCycle()) {
      return false;
    }
    const std::unique_lock Lock(AllMtx);
    Next = std::exchange(AllHead, 0);
  }
  uint32_t First = 0;
  HeapHeader *Last = nullptr;
  while (Next != 0) {
    const uint32_t SlotOff = Next;
    auto &Header = Heap.getHeaderAt(SlotOff);
    Next = Header.AllNext;
    const Color C = getColor(Header);
    assuming(C == MarkColor || C == getOther(MarkColor));
    if (C != MarkColor) {
      Heap.sweepFree(SlotOff);
      continue;
    }
    Header.AllNext = std::exchange(First, SlotOff);
    if (Last == nullptr) {
      Last = &Header;
    }
  }
  if (Last != nullptr) {
    const std::unique_lock Lock(AllMtx);
    Last->AllNext = std::exchange(AllHead, First);
  }
  Heap.finishSweep();
  return true;
}

void Allocator::abortCycle() noexcept {
  GateLock Gate(*this);
  Aborted = true;
  Gate.wait(QuietCV, [this]() noexcept {
    return ActiveTracers == 0 && PendingEdges == 0;
  });
  GrayHead = 0;
  setPhaseLocked(Phase::Idle);
}

void Allocator::endCycle() noexcept {
  const GateLock Gate(*this);
  MarkColor = getOther(MarkColor);
  setPhaseLocked(Phase::Completing);
  setPhaseLocked(Phase::Idle);
}

Expect<RootReservation> RootReservation::make(Allocator &A, RootKind Kind,
                                              const void *Producer,
                                              uint32_t Count) noexcept {
  std::unique_ptr<Allocator::RootBlock> Block;
  if (Count != 0) {
    try {
      Block = std::make_unique<Allocator::RootBlock>();
      Block->Offsets.resize(Count);
      if (Kind == RootKind::Host) {
        for (uint32_t I = 0; I < Count; ++I) {
          auto *const Root = new Allocator::HostRoot();
          Root->ByRef.Next = std::exchange(Block->Spare, Root);
        }
        A.reserveHostIndex(Count);
      }
    } catch (const std::bad_alloc &) {
      return Unexpect(ErrCode::Value::AllocationFailed);
    } catch (const std::length_error &) {
      return Unexpect(ErrCode::Value::AllocationFailed);
    }
    Block->Producer = Producer;
  }
  return RootReservation(A, Kind, std::move(Block));
}

RootReservation &RootReservation::operator=(RootReservation &&Other) noexcept {
  if (this != &Other) {
    reset();
    Alloc = Other.Alloc;
    Kind = Other.Kind;
    Committed = Other.Committed;
    Block = std::move(Other.Block);
  }
  return *this;
}

void RootReservation::reset() noexcept {
  if (Block && Committed) {
    Alloc->removeRoots(Kind, *Block);
  }
  Block.reset();
}

void RootReservation::set(uint32_t Index, RefVariant Ref) noexcept {
  assuming(Block && Index < Block->Offsets.size());
  if (Committed) {
    Alloc->replaceRoot(Kind, *Block, Index, Ref);
  } else {
    Block->replace(Index, Ref);
  }
}

RefVariant RootReservation::get(uint32_t Index) const noexcept {
  assuming(Block && Index < Block->Offsets.size());
  RefVariant Ref;
  *Runtime::RefSlot::word(Ref) = Block->Offsets[Index];
  return Ref;
}

void RootReservation::commit() noexcept {
  assuming(!Committed);
  Committed = true;
  if (!Block) {
    return;
  }
  if (Kind != RootKind::Host || Block->Count != 0) {
    Alloc->insertRoots(Kind, *Block);
  }
  if (Kind == RootKind::Host) {
    Block.reset();
  }
}

} // namespace GC

namespace Runtime {

bool canHoldObject(const ValType &Type, const CanonicalTypeTable &Types,
                   uint32_t CanonicalId) noexcept {
  if (!Type.isRefType()) {
    return false;
  }
  switch (Type.getHeapTypeCode()) {
  case TypeCode::AnyRef:
  case TypeCode::EqRef:
  case TypeCode::StructRef:
  case TypeCode::ArrayRef:
  case TypeCode::ExternRef:
    return true;
  case TypeCode::TypeIndex:
    return !Types.getType(CanonicalId).getCompositeType().isFunc();
  default:
    return false;
  }
}

void ContainerRecord::publish(const ValType &Type,
                              const Instance::ModuleInstance *Mod) noexcept {
  const bool Typed = Type.isRefType() && !Type.isAbsHeapType();
  Owner = Mod;
  Scans =
      (Typed && Mod == nullptr) ||
      canHoldObject(Type, CanonicalTypeTable::getGlobal(),
                    Typed ? Mod->getCanonicalTypeId(Type.getTypeIndex()) : 0);
  if (!Scans) {
    return;
  }
  if (auto *A = GC::getGlobalAllocator()) {
    A->registerContainer(*this, Mod);
    return;
  }
#ifndef NDEBUG
  GC::forEachEdge(ThisKind, ThisContainer, [](uint64_t Word) noexcept {
    assuming(!GC::isHeapWord(Word));
  });
#endif
}

void ContainerRecord::retire() noexcept {
  if (auto *A = Alloc.load(std::memory_order_acquire)) {
    A->unregisterContainer(*this);
  }
}

void ContainerRecord::adopt(const Instance::ModuleInstance &Mod) noexcept {
  auto *A = Alloc.load(std::memory_order_acquire);
  if (A == nullptr && Scans) {
    A = GC::getGlobalAllocator();
  }
  if (A != nullptr) {
    A->adoptContainer(*this, Mod);
  } else {
    Owner = &Mod;
  }
}

Expect<GC::Controller *> ContainerRecord::getController() const noexcept {
  if (const auto *A = Alloc.load(std::memory_order_acquire)) {
    return &A->getController();
  }
  EXPECTED_TRY(auto *Heap, RefHeap::tryGetGlobal());
  return Heap->getController();
}

void ContainerRecord::storeRef(uint64_t *Slot, RefVariant New) noexcept {
  if (auto *A = Alloc.load(std::memory_order_acquire)) {
    A->storeRef(Slot, New);
  } else {
    RefSlot::exchange(Slot, New.getOffset());
  }
}

void ContainerRecord::copyRefs(RefVariant *Dst, const RefVariant *Src,
                               const uint64_t Count) noexcept {
  auto *A = Alloc.load(std::memory_order_acquire);
  RefSlot::copy(Dst, Src, Count,
                A != nullptr && A->getPhase().Current == GC::Phase::Marking,
                [A](uint64_t Old) noexcept { A->shade(Old); });
}

void ContainerRecord::fillRefs(RefVariant *Dst, const RefVariant New,
                               const uint64_t Count) noexcept {
  auto *A = Alloc.load(std::memory_order_acquire);
  RefSlot::fill(Dst, New.getOffset(), Count,
                A != nullptr && A->getPhase().Current == GC::Phase::Marking,
                [A](uint64_t Old) noexcept { A->shade(Old); });
}

void ContainerRecord::shadeRemoved(Span<const RefVariant> Refs) const noexcept {
  if (auto *A = Alloc.load(std::memory_order_acquire)) {
    A->shadeRefs(Refs);
  }
}

void ContainerRecord::registerForStore(Span<const RefVariant> Refs) noexcept {
  for (const auto &Ref : Refs) {
    if (GC::isHeapWord(Ref.getOffset())) {
      registerLate();
      assuming(isRegistered());
      return;
    }
  }
}

void ContainerRecord::registerLate() noexcept {
  if (auto *A = GC::getGlobalAllocator()) {
    A->registerContainer(*this, nullptr);
  }
}

} // namespace Runtime
} // namespace WasmEdge
