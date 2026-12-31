// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/gc/allocator.h - Allocator of the collector --------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the allocator of the garbage collector: the allocation of
/// structs and arrays in the reference heap, the marking and the sweep of a
/// cycle, the barrier of a reference store, and the roots that no thread owns.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/defines.h"
#include "common/errcode.h"
#include "common/types.h"
#include "gc/moduleregistry.h"
#include "gc/phase.h"
#include "runtime/containerrecord.h"
#include "runtime/refheap.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <vector>

namespace WasmEdge {

namespace Runtime::Instance {
class ExceptionInstance;
} // namespace Runtime::Instance

namespace GC {

class Controller;
class RootReservation;

/// What a root of the process belongs to.
enum class RootKind : uint8_t {
  /// A reference that the host owns and releases.
  Host,
  /// A reference that native code holds in a scope.
  Scoped,
  /// A result of a call in progress.
  Operation,
  /// A result that waits in an async handle.
  AsyncResult,
};
inline constexpr size_t kRootKindCount = 4;

/// Owner of the structs and arrays of one reference heap. The controller of the
/// heap holds it and decides when a cycle runs.
///
/// An object cycle marks and frees structs and arrays. A module cycle does the
/// same and also marks the nodes of the modules that a root, a reference, or a
/// provider edge reaches. It frees no module yet.
///
/// The phase gate is one mutex. It guards the gray lists, the count of the
/// active tracers, the mark color, and every change of the phase word. The
/// mutex of the object list nests inside it, and the locks of the heap nest
/// inside both. A function with a `Locked` suffix needs the phase gate held.
///
/// Each root registry has its own mutex, which comes before the phase gate. A
/// thread holds at most one of them. A cycle reads a registry after it left the
/// idle phase, and the other threads can change the registry meanwhile. So each
/// insert and each removal shades its references before it drops the mutex.
///
/// The registry of the containers differs: the cycle drops its mutex while it
/// reads a container. It claims the container first, and an unregistration
/// waits until no claim is left. The entry lock of a container comes between
/// the mutex of the registry and the phase gate.
class Allocator {
public:
  /// Seams for tests. Each one runs with no lock held.
  struct Hooks {
    /// A cycle holds the exclusive token and is about to leave the idle phase.
    std::function<void()> PreCycle;
    /// A tracer took an object or a node from its gray list and is about to
    /// read the references. Runs on a worker or on the thread that drives the
    /// cycle.
    std::function<void()> TracerPause;
    /// No gray object or node is left, and the termination check is about to
    /// run.
    std::function<void()> PreTerminationCAS;
    /// The sweep is about to start. The mutators run.
    std::function<void()> SweepPause;
    /// An allocation that found no room is about to try again.
    std::function<void()> PressureRetry;
  };

  Allocator(Controller &C, Runtime::RefHeap &H) noexcept : Ctrl(C), Heap(H) {}
  /// No cycle runs, and every RootReservation, exception, and container is
  /// gone. The host roots can still exist.
  ~Allocator() noexcept;
  Allocator(const Allocator &) = delete;
  Allocator &operator=(const Allocator &) = delete;

  Controller &getController() const noexcept { return Ctrl; }
  /// The nodes of the modules.
  ModuleRegistry &getModules() noexcept { return Modules; }

  /// Replace the hooks. No cycle runs and no thread allocates meanwhile.
  void setHooks(Hooks H) noexcept;

  /// Reserve a struct or array slot of the canonical type `TypeId` with `Bytes`
  /// zero bytes after the header. The reference fields get their values
  /// through the slot of the reservation, with no barrier, before `publish`.
  ///
  /// If the heap has no room, the call runs a cycle on this thread and tries
  /// again, with two cycles at most. The second one frees what became garbage
  /// in the first one, and helps if another thread took the freed room. So the
  /// caller holds no lock that a running thread can wait for, and each
  /// reference that it still needs is in a root. Fails with RefHeapFull, at
  /// once if no cycle can help or run.
  Expect<Runtime::RefHeap::DataReservation> reserve(Runtime::HeapKind Kind,
                                                    uint32_t TypeId,
                                                    uint32_t Length,
                                                    uint64_t Bytes) noexcept;
  /// Give a filled slot to the collector and return the reference to it. The
  /// caller reaches no safepoint between `reserve` and `publish`, nor between
  /// `publish` and the store of the reference in a root.
  RefVariant publish(Runtime::RefHeap::DataReservation &&Slot) noexcept;

  /// Store a reference in a slot that other threads can read, and shade the one
  /// that it replaces. The calling thread is a running mutator.
  void storeRef(uint64_t *Slot, RefVariant New) noexcept;

  /// Keep what the word `Off` names alive in the present cycle: a live struct
  /// or array, and in a module cycle also the module of a function or of the
  /// tag of an exception. Does nothing for another word and outside the marking
  /// phase. Takes the phase gate.
  void shade(uint64_t Off) noexcept;
  void shadeLocked(uint64_t Off) noexcept;
  /// Shade each reference that leaves a container. Takes the phase gate in
  /// batches during the marking phase, and does nothing else.
  void shadeRefs(Span<const RefVariant> Refs) noexcept;

  /// Release one host root of `Producer` that holds the reference `Ref`. Reads
  /// only the word of `Ref`, which can be stale. Returns false if there is no
  /// such root, as for a null reference. In a CallbackScope, the object stays
  /// alive until the innermost callback ends. The caller holds no leaf lock and
  /// no lock of the collector.
  bool releaseRef(const void *Producer, RefVariant Ref) noexcept;
  /// Release every host root of `Producer`, each like `releaseRef`. The roots
  /// of the other producers and of the other kinds stay. The caller holds no
  /// leaf lock and no lock of the collector.
  void releaseAllRefs(const void *Producer) noexcept;
  /// Number of the roots of `Producer`, without the released ones and those of
  /// a reservation that was not committed.
  size_t getRootCount(RootKind Kind, const void *Producer) noexcept;

  /// Add or remove an exception instance, whose payload references are roots
  /// while it is registered. Allocates nothing.
  WASMEDGE_EXPORT void
  addException(Runtime::Instance::ExceptionInstance &Exn) noexcept;
  WASMEDGE_EXPORT void
  removeException(Runtime::Instance::ExceptionInstance &Exn) noexcept;

  /// Add a container to the registry and to the list of its owner, and shade
  /// its references. Sets the owner if `Owner` is not null. Does nothing for a
  /// container that is registered. The container has a reference type and its
  /// values, and its owner did not end. Allocates nothing.
  WASMEDGE_EXPORT void
  registerContainer(Runtime::ContainerRecord &R,
                    const Runtime::Instance::ModuleInstance *Owner) noexcept;
  /// Make `Owner` the owner of a container that has a reference type, and
  /// register the container if it is not. Waits for a visit in progress. No
  /// other thread uses the container before. The calling thread is a running
  /// mutator and holds no lock of the collector.
  WASMEDGE_EXPORT void
  adoptContainer(Runtime::ContainerRecord &R,
                 const Runtime::Instance::ModuleInstance &Owner) noexcept;
  /// Take a registered container out, and shade its references if the present
  /// cycle did not visit it. Waits for a visit in progress, as in a
  /// NativeScope, so the caller holds no short lock. No other thread uses the
  /// container any more. Allocates nothing, and works from any thread and after
  /// the shutdown.
  WASMEDGE_EXPORT void
  unregisterContainer(Runtime::ContainerRecord &R) noexcept;
  /// Take the owner from each container on the list of `N`, whose module ends,
  /// and shade its references if a module cycle marks and did not visit it. The
  /// containers stay registered. Waits for the visits in progress. The caller
  /// holds no lock of the collector, and allocates nothing.
  void detachContainers(ModuleNode &N) noexcept;

  /// Begin and end the free of the live function slot at `Off`, before and
  /// after the destructor of the function. After the begin, no normal lookup
  /// finds the slot. If the free began during a module cycle, the marker still
  /// reads the slot until that cycle ends, and the slot is free after both the
  /// cycle and the destructor ended. Else `endFunctionFree` frees it. Both take
  /// the phase gate and allocate nothing. The caller holds no lock of the
  /// collector from the phase gate on, and no lock of the heap.
  void beginFunctionFree(uint64_t Off) noexcept;
  void endFunctionFree(uint64_t Off) noexcept;

  /// Bytes of the struct and array slots that are reserved or not yet freed.
  uint64_t getLiveBytes() const noexcept { return Heap.getDataUsage(); }
  /// Let `reserve` fail rather than take more than `Bytes` for all slots.
  void setHeapLimit(uint64_t Bytes) noexcept { Heap.setDataLimit(Bytes); }

  PhaseWord getPhase() const noexcept {
    return unpackPhase(Word.load(std::memory_order_seq_cst));
  }

private:
  friend struct WasmEdge::LayoutDigest;
  friend class Controller;
  friend class ModuleRegistry;
  friend class RootReservation;

  /// One host root, or the room for one.
  struct HostRoot {
    struct Links {
      HostRoot *Prev = nullptr;
      HostRoot *Next = nullptr;
    };
    const void *Producer = nullptr;
    /// Word of the reference.
    uint64_t Offset = 0;
    /// Number of the callbacks on the thread that released the root in one.
    uint32_t Depth = 0;
    /// Bucket of the producer and the word, or the list of the released
    /// roots.
    Links ByRef;
    /// Bucket of the producer. For a released root, `Next` is the one that the
    /// same thread released before.
    Links ByProducer;
  };
  /// The committed host roots. The mutex of the registry of their kind guards
  /// the index. A root leaves the buckets when its producer releases it, and
  /// stays in the list of the released roots until the callback ends.
  struct HostRootIndex {
    /// Buckets by the hash of the producer and the word, and by that of the
    /// producer alone. Both have the same number of buckets, a power of two, or
    /// none before the first reservation.
    std::vector<HostRoot *> ByRef;
    std::vector<HostRoot *> ByProducer;
    /// Number of the roots in the buckets.
    size_t Count = 0;
    HostRoot *Released = nullptr;

    static HostRoot *&getBucket(std::vector<HostRoot *> &Buckets,
                                const void *Producer, uint64_t Off) noexcept;
    void insert(HostRoot &Root) noexcept;
    void remove(HostRoot &Root) noexcept;
    HostRoot *find(const void *Producer, uint64_t Off) noexcept;
    /// Call `F` with each root of `Producer`, which `F` can remove.
    template <typename Fn> void forEachOf(const void *Producer, Fn &&F);
    /// Call `F` with the word of each root, the released ones included.
    template <typename Fn> void forEachOffset(Fn &&F) const;
  };
  /// The roots of one reservation.
  struct RootBlock {
    RootBlock() noexcept = default;
    ~RootBlock() noexcept { freeRoots(Spare); }
    RootBlock(const RootBlock &) = delete;
    RootBlock &operator=(const RootBlock &) = delete;

    const void *Producer = nullptr;
    /// Words of the references, or 0 for no root.
    std::vector<uint64_t> Offsets;
    /// Number of the roots.
    size_t Count = 0;
    /// Room for the host roots that the commit makes, linked by `ByRef.Next`.
    HostRoot *Spare = nullptr;
    /// Write the record `Index` and return the word that it had.
    uint64_t replace(uint32_t Index, RefVariant Ref) noexcept;
    RootBlock *Prev = nullptr;
    RootBlock *Next = nullptr;
  };
  /// The committed roots of one kind.
  struct RootRegistry {
    std::mutex Mtx;
    RootBlock *Head = nullptr;
  };
  RootRegistry &getRegistry(RootKind Kind) noexcept {
    return Roots[static_cast<size_t>(Kind)];
  }
  /// Add `Node` in front of an intrusive list, or take it out.
  template <typename T> static void linkNode(T *&Head, T &Node) noexcept;
  template <typename T> static void unlinkNode(T *&Head, T &Node) noexcept;
  template <HostRoot::Links HostRoot::*List>
  static void linkRoot(HostRoot *&Head, HostRoot &Root) noexcept;
  template <HostRoot::Links HostRoot::*List>
  static void unlinkRoot(HostRoot *&Head, HostRoot &Root) noexcept;
  /// Delete roots that are linked by `ByRef.Next`.
  static void freeRoots(HostRoot *Root) noexcept;
  /// During the marking phase, call `ForEach` with a function that shades one
  /// word. Takes the phase gate meanwhile. The caller holds the mutex of the
  /// registry that has the references.
  template <typename Fn> void shadeEach(Fn &&ForEach) noexcept;
  void shadeBlock(const RootBlock &Block) noexcept;
  /// Make the buckets of the host roots enough for `Count` more roots. Throws
  /// `std::bad_alloc` and then changes nothing. The caller holds no lock.
  void reserveHostIndex(size_t Count);
  /// Add a host root for each reference of `Block`.
  void insertHostRoots(RootBlock &Block) noexcept;
  /// Keep a root that left the buckets until the end of the innermost callback
  /// of this thread, which has `Depth` callbacks. `Last` is the last root that
  /// the thread released in one. The caller holds the mutex of the registry.
  void deferRoot(HostRoot &Root, HostRoot *&Last, uint32_t Depth) noexcept;
  /// End the roots that callbacks of this thread after the first `Depth` ones
  /// released. `Last` is the last root that the thread released in a callback.
  /// Returns the last one that is left, or null.
  HostRoot *endDeferredRoots(HostRoot *Last, uint32_t Depth) noexcept;
  void insertRoots(RootKind Kind, RootBlock &Block) noexcept;
  void removeRoots(RootKind Kind, RootBlock &Block) noexcept;
  /// Write one record of an inserted block.
  void replaceRoot(RootKind Kind, RootBlock &Block, uint32_t Index,
                   RefVariant Ref) noexcept;

  /// Register a container that is not registered. The caller holds the mutex of
  /// the container registry.
  void insertContainer(Runtime::ContainerRecord &R) noexcept;
  /// Whether a cycle of `Kind` reads the references of a container. An object
  /// cycle reads those that can hold an object, and a module cycle reads all.
  static bool isVisitedBy(const Runtime::ContainerRecord &R,
                          CycleKind Kind) noexcept {
    return R.Scans || (R.HoldsRefs && Kind == CycleKind::Module);
  }
  /// Rule for each change of the owner of a registered container and for its
  /// unregistration, because no later visit may reach the container: if the
  /// present cycle reads such containers and did not visit this one, keep it
  /// from sweeping until `finishEdges` and return true. The caller holds the
  /// mutex of the container registry.
  bool deferSweep(const Runtime::ContainerRecord &R) noexcept;
  /// Take the entry lock of an element segment, or nothing for a table and a
  /// global, whose storage no thread changes during a cycle.
  static std::shared_lock<std::shared_mutex>
  lockEntries(const Runtime::ContainerRecord &R);
  /// Shade the references of a container for which `deferSweep` gave true. The
  /// caller holds the entry lock of an element segment.
  void finishEdges(const Runtime::ContainerRecord &R) noexcept;
  /// Claim a registered container, shade its references, and release it. `Lock`
  /// holds the mutex of the container registry at the start and at the end, and
  /// not during the visit. The claim keeps the container in the registry and on
  /// the list of its owner, so a walk can go on from it. A visit never waits
  /// for a mutator to stop, so a running mutator can wait for its end. It ends
  /// before the cycle releases the exclusive token.
  void visitContainer(std::unique_lock<std::mutex> &Lock,
                      Runtime::ContainerRecord &R) noexcept;
  /// Visit each registered container that is a root. Part of `scanRoots`. In an
  /// object cycle, each one that can hold an object is a root. In a module
  /// cycle, each one with no owner node is, and the trace of its node visits
  /// each other one.
  void scanContainers() noexcept;
  /// Add a container to the list of its owner node, if it has one, or take it
  /// out. The caller holds the mutex of the container registry.
  static void linkOwned(Runtime::ContainerRecord &R) noexcept;
  static void unlinkOwned(Runtime::ContainerRecord &R) noexcept;

  /// Colors of an object, in the bits `RefHeap::kColorMask` of its state word.
  /// A slot that `publish` did not make has the color `None`, and the collector
  /// ignores it. The other parity color than the mark color means unmarked.
  enum class Color : uint16_t { None, Parity0, Parity1, Gray };

  /// Most cycles that one allocation runs.
  static constexpr int kMaxPressureCycles = 2;

  static constexpr Color getOther(Color C) noexcept {
    return C == Color::Parity0 ? Color::Parity1 : Color::Parity0;
  }
  static Color getColor(const Runtime::HeapHeader &Header) noexcept;
  /// The functions that write a color keep the other bits of the state word.
  static void setColor(Runtime::HeapHeader &Header, Color C) noexcept;

  /// RAII owner of the phase gate.
  class GateLock {
  public:
    explicit GateLock(Allocator &A) noexcept;
    GateLock(Allocator &A, std::defer_lock_t Defer) noexcept
        : Alloc(A), Lock(A.GateMtx, Defer) {}
    ~GateLock() noexcept;
    GateLock(const GateLock &) = delete;
    GateLock &operator=(const GateLock &) = delete;
    void lock() noexcept;
    void unlock() noexcept;
    template <typename Pred>
    void wait(std::condition_variable &CV, Pred &&Done) noexcept;

  private:
    void setOwner(std::thread::id Id) noexcept;

    Allocator &Alloc;
    std::unique_lock<std::mutex> Lock;
  };
  bool ownsGate() const noexcept;

  /// Signals to the workers of one start attempt. The phase gate guards them.
  struct WorkerSignals {
    bool Started = false;
    bool Stop = false;
  };
  /// Let the workers of a complete attempt serve cycles.
  void releaseWorkers(WorkerSignals &S) noexcept;
  /// Ask the workers of an attempt to end.
  void stopWorkers(WorkerSignals &S) noexcept;
  /// Ask one worker to drive the requested cycle.
  void wakeDriver() noexcept;
  /// Let the thread that drives a cycle see the shutdown.
  void wakeCoordinator() noexcept;
  /// Body of a worker. Traces for the cycles of other threads. Returns true if
  /// the worker must drive a cycle, and false if it must end.
  bool serveCycles(const WorkerSignals &S) noexcept;

  /// Run one cycle. The calling thread owns the exclusive token and holds no
  /// lock. Needs no worker. Returns false if a shutdown aborted the cycle,
  /// which then freed nothing.
  bool runCycle(CycleKind Kind) noexcept;
  /// Start the marking phase. The mutators are stopped. A module cycle also
  /// takes the pending modules as its cohort, and shades each other module and
  /// the module of each frame.
  void startMarking(CycleKind Kind) noexcept;
  /// Shade every root. The mutators are stopped, and the phase is marking.
  /// Holds no lock at the start.
  void scanRoots() noexcept;
  /// Trace until no gray object or node is left, and switch to the sweeping
  /// phase. Returns false if it saw the shutdown before.
  bool mark() noexcept;
  /// Free each unmarked object. Returns false and frees nothing if the shutdown
  /// came first.
  bool sweep() noexcept;
  /// End the present cycle after the shutdown. Waits for the references that
  /// other threads still shade. The objects keep their colors, which no later
  /// cycle reads.
  void abortCycle() noexcept;
  /// Swap the meaning of the parity colors and go back to the idle phase. A
  /// module cycle also gives its cohort back to the pending list, and frees the
  /// nodes and the function slots that ended in it.
  void endCycle() noexcept;
  /// End a module cycle up to the completing phase. Holds no lock at the start
  /// and at the end. No node is gray and no tracer is active.
  void completeModuleCycle(bool FlipsColors) noexcept;

  /// `Kind` is the kind of the cycle that the marking phase starts. The other
  /// phases keep the kind.
  void setPhaseLocked(Phase P, CycleKind Kind = CycleKind::Object) noexcept;
  /// Whether a module cycle marks or sweeps.
  bool isModuleCycleLocked() const noexcept;
  /// End the deferral of each function slot whose free began in the module
  /// cycle that ends. Frees each slot whose destructor returned, and moves each
  /// other one to the retiring list.
  void endDeferredSlotsLocked() noexcept;
  /// Take a slot out of the retiring list.
  void unlinkRetiringLocked(const Runtime::HeapHeader &Header) noexcept;
  /// Put the object with the slot offset `SlotOff` in the gray list.
  void pushGrayLocked(uint32_t SlotOff, Runtime::HeapHeader &Header) noexcept;
  /// Whether a cycle of `Kind` can mark something that the word names.
  static bool needsShade(uint64_t Off, CycleKind Kind) noexcept;
  /// The node of the module of the function or of the tag of the exception that
  /// `Off` names, or null. The node can be one whose module ended, or the wrong
  /// one if a component lent the function to its module.
  ModuleNode *findModuleLocked(uint64_t Off) const noexcept;
  /// Mark a node and put it in the gray list, if it has no mark yet and its
  /// module did not end. Does nothing outside the marking phase.
  void shadeNodeLocked(ModuleNode &N) noexcept;
  /// Call `ForEach` with a function that takes one word, and shade the words.
  /// Takes the phase gate for each batch and returns with it held. The caller
  /// does not hold it.
  template <typename Fn>
  void shadeInBatches(GateLock &Lock, Fn &&ForEach) noexcept;
  /// Take one object or node from its gray list and trace it. Releases the
  /// phase gate meanwhile.
  void traceOne(GateLock &Lock) noexcept;
  /// Shade the references of the containers of a node, and its providers.
  /// Holds no lock at the start and at the end.
  void traceNode(ModuleNode &N) noexcept;
  bool hasGrayLocked() const noexcept {
    return GrayHead != 0 || GrayNodes != nullptr;
  }
  /// Whether a tracer can take something from a gray list.
  bool canTraceLocked() const noexcept;

  Controller &Ctrl;
  Runtime::RefHeap &Heap;
  Hooks TestHooks;

  std::mutex GateMtx;
  /// Thread that holds the phase gate.
  std::atomic<std::thread::id> GateOwner{std::thread::id()};
  /// Workers wait here for a gray object or node, a request, or their end.
  std::condition_variable WorkCV;
  /// The thread that drives a cycle waits here for the active tracers and the
  /// pending references of containers.
  std::condition_variable QuietCV;
  /// Written with the phase gate held.
  std::atomic<uint64_t> Word{packPhase({0, Phase::Idle, CycleKind::Object})};
  /// Slot offset of the first gray object, or 0. The objects link through
  /// `GrayNext`.
  uint32_t GrayHead = 0;
  /// First gray node, or null. The nodes link through `NextGray`.
  ModuleNode *GrayNodes = nullptr;
  /// Slot offset of the first function slot whose free began in the present
  /// module cycle, or 0. The slots link through `AllNext`.
  uint32_t DeferredHead = 0;
  /// Slot offset of the first function slot whose cycle ended before its
  /// destructor returned, or 0. The slots link forward through `AllNext` and
  /// backward through `GrayNext`.
  uint32_t RetiringHead = 0;
  /// Objects and nodes that left their gray list, and claimed containers, that
  /// still have references to shade.
  uint32_t ActiveTracers = 0;
  /// Containers that no visit will reach and that still have references to
  /// shade. The cycle does not sweep before the count is zero.
  uint32_t PendingEdges = 0;
  /// Color that the present or the next cycle gives a reached object.
  Color MarkColor = Color::Parity0;
  bool DriverWanted = false;
  /// Set when the shutdown aborts a cycle. No shade makes an object or a node
  /// gray afterwards, and `PendingEdges` does not rise. A new object can still
  /// be gray until the phase ends. The abort then drops the gray lists.
  bool Aborted = false;

  /// The registry of the host roots has only its mutex. They are in the index.
  std::array<RootRegistry, kRootKindCount> Roots;
  HostRootIndex HostRoots;
  std::mutex ExceptionMtx;
  /// First registered exception, or null.
  Runtime::Instance::ExceptionInstance *Exceptions = nullptr;

  std::mutex ContainerMtx;
  /// An unregistration, an adoption, and the end of a module wait here for the
  /// last claim of a container.
  std::condition_variable ClaimCV;
  /// Last registered container that no object cycle visits, and last one that
  /// it visits, or null. An object cycle reads only the second list.
  std::array<Runtime::ContainerRecord *, 2> Containers{};

  std::mutex AllMtx;
  /// Slot offset of the first published object, or 0. The objects link through
  /// `AllNext`.
  uint32_t AllHead = 0;

  ModuleRegistry Modules{*this};
};

/// RAII owner of the room for a fixed number of roots.
///
/// The records are no roots until `commit`: no cycle and no count sees them,
/// and no release finds them. So until then something else keeps each reference
/// alive that the owner set. Neither `set` nor `commit` can fail or allocate.
///
/// A committed `Host` root belongs to its producer, and `releaseRef` or
/// `releaseAllRefs` ends it. A committed root of another kind ends with the
/// reservation, or when the owner writes its record again.
///
/// The producer is only an identity, and nothing reads the object at its
/// address. If the producer of a `Host` reservation ends before the commit, the
/// owner can only destroy the reservation. No one would release the roots of a
/// later commit, or a new producer at the same address would own them.
class RootReservation {
public:
  /// Make room for `Count` roots. Fails with AllocationFailed and leaves
  /// nothing behind. The calling thread holds no lock of the collector.
  static Expect<RootReservation> make(Allocator &A, RootKind Kind,
                                      const void *Producer,
                                      uint32_t Count) noexcept;
  RootReservation(RootReservation &&Other) noexcept = default;
  RootReservation &operator=(RootReservation &&Other) noexcept;
  ~RootReservation() noexcept { reset(); }

  /// Write the record `Index`. For `Host` roots only before the commit. A
  /// record that was not written, or that holds a null reference, is no root.
  /// After the commit, the calling thread holds no lock of the collector.
  void set(uint32_t Index, RefVariant Ref) noexcept;
  /// Read the record `Index`. Not for committed `Host` roots.
  RefVariant get(uint32_t Index) const noexcept;
  /// Make the records roots, all at once. At most one time.
  void commit() noexcept;

private:
  RootReservation(Allocator &A, RootKind K,
                  std::unique_ptr<Allocator::RootBlock> B) noexcept
      : Alloc(&A), Kind(K), Block(std::move(B)) {}
  void reset() noexcept;

  Allocator *Alloc;
  RootKind Kind;
  bool Committed = false;
  /// Null for no record, after a move, and after the commit of host roots,
  /// which the collector owns.
  std::unique_ptr<Allocator::RootBlock> Block;
};

} // namespace GC
} // namespace WasmEdge
