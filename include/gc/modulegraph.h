// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/gc/modulegraph.h - Graph of module nodes -----------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the module graph of the collector: the nodes of the
/// modules, their provider edges, and the release lock.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/errcode.h"
#include "gc/lifetimeword.h"
#include "gc/nodetable.h"
#include "system/allocator.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace WasmEdge {

struct LayoutDigest;

namespace Runtime {
class ContainerRecord;
namespace Instance {
class ModuleInstance;
} // namespace Instance
} // namespace Runtime

namespace GC {

/// Progress of a module from its creation to its end.
enum class NodeState : uint8_t {
  /// The owner holds the module.
  Live,
  /// The owner released the module, and no thread deletes it yet. A pin or an
  /// escape holds it, or it waits for a module cycle.
  Pending,
  /// One thread must delete the module.
  DeletingQueued,
  /// The destructor of the module runs.
  DeletingRunning,
  /// The module is gone.
  Done
};

/// Nodes and provider edges of all modules. The graph never reads through the
/// module pointer of a node. The `Locked` functions need the release lock. A
/// node lock is taken after the release lock.
///
/// A module cycle is active from `beginCycle` to `endCycle`. It takes the
/// pending modules as its cohort. While it is active, no release tells a caller
/// to delete a module, and no node is freed.
template <unsigned PinBits, typename IdT> class ModuleGraph {
public:
  /// Lifetime record of one module. The release lock guards each field that has
  /// no other rule.
  struct Node {
    LifetimeWord<PinBits> Word;
    /// `Generation`, `State`, and `Dead` change only under the release lock. A
    /// thread without the lock can load them with acquire order.
    std::atomic<uint32_t> Generation{0};
    std::atomic<NodeState> State{NodeState::Live};
    /// Whether the functions and containers of the module are gone. It is also
    /// true for an entry that no module uses.
    std::atomic<bool> Dead{true};
    /// Epoch of the last module cycle that marked the node.
    std::atomic<uint64_t> Mark{0};
    /// Index in the node table. It never changes.
    uint32_t Index = 0;
    /// Count of the users that keep the node after the end of the module. A
    /// hold is added only before `endDelete`. That call frees a node with no
    /// hold or puts it on the dead list of the cycle, and no code frees a node
    /// whose last hold ends later.
    uint32_t Holds = 0;
    /// Whether the node is in the cohort of the active module cycle.
    bool InCohort = false;
    /// Whether no module cycle has seen the pending node in its present state.
    /// The release of the owner sets it. The release of an async pin that
    /// leaves no pin sets it too.
    bool Unseen = false;
    Runtime::Instance::ModuleInstance *Mod = nullptr;
    /// Node lock.
    std::mutex Mtx;
    /// Distinct modules that this one imports from. Each edge holds one import
    /// pin. The node lock guards the list. Only the thread that instantiates
    /// the module adds to it, so that thread can read it with no lock.
    std::vector<Node *> Providers;
    /// Last registered container of the module, or null. The mutex of the
    /// container registry guards the list. It is empty from `endModule` on.
    Runtime::ContainerRecord *Containers = nullptr;
    /// Links of the pending list or of the cohort.
    Node *PendingPrev = nullptr, *PendingNext = nullptr;
    /// Links for the thread that deletes the module.
    Node *NextEnded = nullptr, *Cascade = nullptr;
    /// Link of the gray list. The phase gate guards it.
    Node *NextGray = nullptr;
    /// Link of the list of the dead nodes that the end of the cycle frees.
    Node *NextDead = nullptr;
    /// Link of the free list of the node table.
    Node *NextFree = nullptr;
  };

  ModuleGraph() noexcept = default;
  ModuleGraph(const ModuleGraph &) = delete;
  ModuleGraph &operator=(const ModuleGraph &) = delete;
  /// Frees every node, also those of pending modules and dead ones.
  ~ModuleGraph() noexcept = default;

  /// Creates a live node with an owner. Returns `AllocationFailed` if there is
  /// no memory or no free index.
  Expect<Node *> createNode(Runtime::Instance::ModuleInstance *Mod) noexcept {
    {
      const ReleaseLock Lock(*this);
      if (Node *N = takeNodeLocked(Mod)) {
        return N;
      }
      assuming(ownsReleaseLock());
      if (Table.isFullLocked()) {
        return Unexpect(ErrCode::Value::AllocationFailed);
      }
    }
    // The lock ends before the growth, which frees its unused memory.
    auto Growth = Table.makeGrowth();
    const ReleaseLock Lock(*this);
    assuming(ownsReleaseLock());
    // Another thread can have grown the table meanwhile.
    if (Node *N = takeNodeLocked(Mod)) {
      return N;
    }
    if (!Growth) {
      return Unexpect(Growth.error());
    }
    Table.growLocked(*Growth);
    if (Node *N = takeNodeLocked(Mod)) {
      return N;
    }
    return Unexpect(ErrCode::Value::AllocationFailed);
  }

  /// Makes room for `Count` more edges of `Importer`. Only the thread that
  /// instantiates the importer calls this. Returns `AllocationFailed` and
  /// changes nothing if there is no memory.
  Expect<void> reserveEdges(Node &Importer, uint32_t Count) noexcept {
    std::vector<Node *> Buffer;
    const size_t Size = Importer.Providers.size();
    if (Importer.Providers.capacity() - Size >= Count) {
      return {};
    }
    if (Count > Buffer.max_size() - Size) {
      return Unexpect(ErrCode::Value::AllocationFailed);
    }
    struct Request {
      std::vector<Node *> &Buffer;
      size_t Room;
    } Req{Buffer, std::min(Buffer.max_size(),
                           Size + std::max(Size, static_cast<size_t>(Count)))};
    if (!WasmEdge::Allocator::tryAllocate(
            [](void *Data) {
              auto &R = *static_cast<Request *>(Data);
              R.Buffer.reserve(R.Room);
            },
            &Req)) {
      return Unexpect(ErrCode::Value::AllocationFailed);
    }
    Buffer.assign(Importer.Providers.begin(), Importer.Providers.end());
    const std::lock_guard<std::mutex> NodeLock(Importer.Mtx);
    Importer.Providers.swap(Buffer);
    return {};
  }

  /// Adds the edge from `Importer` to `Provider` with one import pin, unless it
  /// exists. The two modules differ, because a module never pins itself. The
  /// caller reserved the room and keeps both modules alive. Returns
  /// `ModuleReleased` if the provider is not live and `ModulePinLimit` if its
  /// pin count is full. A failure changes nothing. In an active module cycle, a
  /// new edge calls `Shade` with the provider, under the release lock and the
  /// node lock of the importer.
  template <typename ShadeT>
  Expect<void> addEdge(Node &Importer, Node &Provider,
                       ShadeT &&Shade) noexcept {
    assuming(&Importer != &Provider);
    const ReleaseLock Lock(*this);
    if (Provider.State.load(std::memory_order_relaxed) != NodeState::Live) {
      return Unexpect(ErrCode::Value::ModuleReleased);
    }
    const std::lock_guard<std::mutex> NodeLock(Importer.Mtx);
    auto &Providers = Importer.Providers;
    if (std::find(Providers.begin(), Providers.end(), &Provider) !=
        Providers.end()) {
      return {};
    }
    assuming(Providers.size() < Providers.capacity());
    if (!Provider.Word.tryAdd(PinKind::Import)) {
      return Unexpect(ErrCode::Value::ModulePinLimit);
    }
    Providers.push_back(&Provider);
    if (CycleActive) {
      Shade(Provider);
    }
    return {};
  }

  /// Adds one import pin with no edge. The caller keeps the module alive, which
  /// is live or pending. Returns `ModulePinLimit` and changes nothing if the
  /// pin count is full.
  Expect<void> addHolder(Node &N) noexcept {
    const ReleaseLock Lock(*this);
    assuming(N.State.load(std::memory_order_relaxed) == NodeState::Live ||
             N.State.load(std::memory_order_relaxed) == NodeState::Pending);
    if (!N.Word.tryAdd(PinKind::Import)) {
      return Unexpect(ErrCode::Value::ModulePinLimit);
    }
    return {};
  }

  /// Adds one async pin, for a call that runs a function of the module. The
  /// caller keeps the module alive. Returns `ModuleReleased` if the module is
  /// not live and `ModulePinLimit` if its pin count is full. A failure changes
  /// nothing.
  Expect<void> addAsyncPin(Node &N) noexcept {
    const ReleaseLock Lock(*this);
    if (N.State.load(std::memory_order_relaxed) != NodeState::Live) {
      return Unexpect(ErrCode::Value::ModuleReleased);
    }
    if (!N.Word.tryAdd(PinKind::Async)) {
      return Unexpect(ErrCode::Value::ModulePinLimit);
    }
    return {};
  }

  /// Releases one async pin, which the caller holds. The caller never deletes
  /// the module, and another thread can free the node at once. A pending module
  /// with no pin left stays pending and counts as unseen: it waits for a module
  /// cycle.
  void releaseAsyncPin(Node &N) noexcept {
    if (N.Word.tryRelease(PinKind::Async)) {
      return;
    }
    const ReleaseLock Lock(*this);
    static_cast<void>(N.Word.releaseSlow(PinKind::Async));
    // A holder can have come before the lock.
    if (!N.Word.load().hasPins()) {
      setUnseenLocked(N);
    }
  }

  /// Releases the owner. Returns true if the caller must delete the module. If
  /// not, another thread can free the node at once. In an active module cycle,
  /// the module always becomes pending.
  [[nodiscard]] bool releaseOwner(Node &N) noexcept {
    const ReleaseLock Lock(*this);
    switch (N.Word.releaseOwner(CycleActive)) {
    case OwnerRelease::DeleteNow:
      assuming(N.State.load(std::memory_order_relaxed) == NodeState::Live);
      N.State.store(NodeState::DeletingQueued, std::memory_order_release);
      return true;
    case OwnerRelease::Pending:
      assuming(N.State.load(std::memory_order_relaxed) == NodeState::Live);
      N.State.store(NodeState::Pending, std::memory_order_release);
      linkPendingLocked(N);
      setUnseenLocked(N);
      return false;
    case OwnerRelease::Repeated:
      return false;
    }
    assumingUnreachable();
  }

  /// Releases one import pin, which the caller holds. Returns true if the
  /// caller must delete the module. If not, another thread can free the node at
  /// once. In an active module cycle, the module stays pending.
  [[nodiscard]] bool releaseDependent(Node &N) noexcept {
    if (N.Word.tryRelease(PinKind::Import)) {
      return false;
    }
    const ReleaseLock Lock(*this);
    return releaseDependentLocked(N);
  }

  /// Starts the end of a module that is live or that a release told the caller
  /// to delete. The module has no pin. The node stays until `endDelete`.
  void beginDelete(Node &N) noexcept {
    const ReleaseLock Lock(*this);
    assuming(N.State.load(std::memory_order_relaxed) == NodeState::Live ||
             N.State.load(std::memory_order_relaxed) ==
                 NodeState::DeletingQueued);
    assuming(!N.Word.load().hasPins());
    N.State.store(NodeState::DeletingRunning, std::memory_order_release);
    ++N.Holds;
  }

  /// Marks the module as dead and drops its edges. Puts each provider that the
  /// caller must now delete in front of the list `Ended`, which links through
  /// `NextEnded`. In an active module cycle, no provider goes there, and each
  /// one goes to `Shade` first, under the release lock and the node lock of
  /// `N`.
  template <typename ShadeT>
  void endModule(Node &N, Node *&Ended, ShadeT &&Shade) noexcept {
    // The lock ends before the list, which frees its buffer.
    std::vector<Node *> Providers;
    const ReleaseLock Lock(*this);
    assuming(N.State.load(std::memory_order_relaxed) ==
             NodeState::DeletingRunning);
    {
      const std::lock_guard<std::mutex> NodeLock(N.Mtx);
      // The marker must not lose an edge before its provider is gray.
      if (CycleActive) {
        for (Node *Provider : N.Providers) {
          Shade(*Provider);
        }
      }
      N.Dead.store(true, std::memory_order_release);
      Providers.swap(N.Providers);
    }
    for (Node *Provider : Providers) {
      if (releaseDependentLocked(*Provider)) {
        Provider->NextEnded = Ended;
        Ended = Provider;
      }
    }
  }

  /// Ends the delete that `beginDelete` started, after `endModule`. The list of
  /// containers is empty. The caller does not use the node again. In an active
  /// module cycle, the node and its id stay valid until `endCycle`.
  void endDelete(Node &N) noexcept {
    const ReleaseLock Lock(*this);
    assuming(N.State.load(std::memory_order_relaxed) ==
             NodeState::DeletingRunning);
    assuming(N.Dead.load(std::memory_order_relaxed));
    assuming(N.Holds != 0);
    assuming(N.Containers == nullptr);
    N.State.store(NodeState::Done, std::memory_order_release);
    N.Mod = nullptr;
    --N.Holds;
    if (N.Holds != 0) {
      return;
    }
    if (CycleActive) {
      N.NextDead = DeadHead;
      DeadHead = &N;
    } else {
      freeNodeLocked(N);
    }
  }

  /// Starts a module cycle, and none is active. Takes the pending list as the
  /// cohort and raises the epoch. Then calls `Publish()`, and then `Root(N)`
  /// for each root: a node that is not dead and is outside the cohort or has an
  /// async pin. Both run under the release lock. `Publish` can take the phase
  /// gate and keep it after this call: after `Publish`, the graph takes no lock
  /// and allocates nothing.
  template <typename PublishT, typename RootT>
  void beginCycle(PublishT &&Publish, RootT &&Root) noexcept {
    const ReleaseLock Lock(*this);
    assuming(!CycleActive);
    assuming(CohortHead == nullptr && DeadHead == nullptr);
    CohortHead = std::exchange(PendingHead, nullptr);
    PendingCount = 0;
    for (Node *N = CohortHead; N != nullptr; N = N->PendingNext) {
      N->InCohort = true;
      N->Unseen = false;
    }
    UnseenCount = 0;
    CycleActive = true;
    Epoch.fetch_add(1, std::memory_order_seq_cst);
    Publish();
    Table.forEachLocked([&Root](Node &N) {
      if (!N.Dead.load(std::memory_order_relaxed) &&
          (!N.InCohort || N.Word.load().AsyncPins != 0)) {
        Root(N);
      }
    });
  }

  /// Ends the active module cycle. Calls `Publish()`, puts the cohort back on
  /// the pending list, and frees the nodes that died in the cycle, all under
  /// the release lock. `Publish` can take the phase gate and keep it, as in
  /// `beginCycle`.
  template <typename PublishT> void endCycle(PublishT &&Publish) noexcept {
    const ReleaseLock Lock(*this);
    assuming(CycleActive);
    Publish();
    CycleActive = false;
    // No delete starts for a member, so each one is still pending.
    for (Node *N = std::exchange(CohortHead, nullptr); N != nullptr;) {
      assuming(N->State.load(std::memory_order_relaxed) == NodeState::Pending);
      Node *const Next = N->PendingNext;
      N->InCohort = false;
      linkPendingLocked(*N);
      if (N->Unseen) {
        ++UnseenCount;
      }
      N = Next;
    }
    for (Node *N = std::exchange(DeadHead, nullptr); N != nullptr;) {
      Node *const Next = std::exchange(N->NextDead, nullptr);
      freeNodeLocked(*N);
      N = Next;
    }
  }

  /// Marks the node in the present epoch. Returns true for the first mark, and
  /// false for a later one or if the node is dead or not in use. Needs no lock.
  bool tryMark(Node &N) noexcept {
    if (N.Dead.load(std::memory_order_acquire)) {
      return false;
    }
    const uint64_t Now = Epoch.load(std::memory_order_acquire);
    return N.Mark.load(std::memory_order_relaxed) != Now &&
           N.Mark.exchange(Now, std::memory_order_acq_rel) != Now;
  }

  /// Returns true if the node has the mark of the present epoch. A node that
  /// was created in this epoch has it. Needs no lock.
  bool isMarked(const Node &N) const noexcept {
    return N.Mark.load(std::memory_order_acquire) ==
           Epoch.load(std::memory_order_acquire);
  }

  /// Calls `F` with each provider of `N`, under the node lock.
  template <typename Fn> void forEachProvider(Node &N, Fn &&F) noexcept {
    const std::lock_guard<std::mutex> NodeLock(N.Mtx);
    for (Node *Provider : N.Providers) {
      F(*Provider);
    }
  }

  /// Returns the node of `Id`, or null if the id is not current. Needs no lock.
  /// The caller keeps the module alive while it uses the node.
  Node *find(IdT Id) const noexcept { return Table.find(Id); }

  /// Returns the node at `Index`, the index of a node that was created. Needs
  /// no lock. The caller keeps the module of the node alive while it uses it.
  Node *get(uint32_t Index) const noexcept { return Table.get(Index); }

  /// Returns the count of the nodes that are not freed.
  uint64_t getNodeCount() const noexcept {
    const ReleaseLock Lock(*this);
    return NodeCount;
  }

  /// Returns the count of the pending modules outside the cohort.
  uint64_t getPendingCount() const noexcept {
    const ReleaseLock Lock(*this);
    return PendingCount;
  }

  /// Returns the count of the pending modules outside the cohort that no module
  /// cycle has seen in their present state.
  uint64_t getUnseenCount() const noexcept {
    const ReleaseLock Lock(*this);
    return UnseenCount;
  }

  /// Returns true if a module cycle can be of use: at least `Threshold` pending
  /// modules are outside the cohort, and no module cycle has seen one of them
  /// in its present state.
  bool isTriggered(uint64_t Threshold) const noexcept {
    const ReleaseLock Lock(*this);
    return PendingCount >= Threshold && UnseenCount != 0;
  }

private:
  friend struct WasmEdge::LayoutDigest;

  /// RAII owner of the release lock.
  class ReleaseLock {
  public:
    explicit ReleaseLock(const ModuleGraph &G) noexcept
        : Graph(G), Lock(G.ReleaseMtx) {
      Graph.ReleaseOwner.store(std::this_thread::get_id(),
                               std::memory_order_relaxed);
    }
    ~ReleaseLock() noexcept {
      Graph.ReleaseOwner.store({}, std::memory_order_relaxed);
    }
    ReleaseLock(const ReleaseLock &) = delete;
    ReleaseLock &operator=(const ReleaseLock &) = delete;

  private:
    const ModuleGraph &Graph;
    const std::lock_guard<std::mutex> Lock;
  };
  bool ownsReleaseLock() const noexcept {
    return ReleaseOwner.load(std::memory_order_relaxed) ==
           std::this_thread::get_id();
  }

  /// Takes an entry of the table and makes it a new node. Returns null if the
  /// table has no free entry.
  Node *takeNodeLocked(Runtime::Instance::ModuleInstance *Mod) noexcept {
    assuming(ownsReleaseLock());
    Node *N = Table.takeLocked();
    if (N == nullptr) {
      return nullptr;
    }
    // A reused entry keeps the values of its last module. A thread that reads
    // `Dead` as false also reads the mark.
    N->Word.reset();
    N->State.store(NodeState::Live, std::memory_order_release);
    N->Mark.store(Epoch.load(std::memory_order_relaxed),
                  std::memory_order_relaxed);
    N->Dead.store(false, std::memory_order_release);
    N->Holds = 0;
    N->InCohort = false;
    N->Unseen = false;
    N->Mod = Mod;
    N->Providers.clear();
    N->Containers = nullptr;
    N->PendingPrev = nullptr;
    N->PendingNext = nullptr;
    N->NextEnded = nullptr;
    N->Cascade = nullptr;
    ++NodeCount;
    return N;
  }

  /// Frees a node that is done and has no hold.
  void freeNodeLocked(Node &N) noexcept {
    assuming(ownsReleaseLock());
    assuming(N.State.load(std::memory_order_relaxed) == NodeState::Done);
    assuming(N.Holds == 0);
    Table.freeLocked(N);
    --NodeCount;
  }

  /// Releases one import pin, which the caller holds. Returns true if the
  /// caller must delete the module.
  bool releaseDependentLocked(Node &N) noexcept {
    assuming(ownsReleaseLock());
    if (N.Word.tryRelease(PinKind::Import) ||
        !N.Word.releaseSlow(PinKind::Import) || CycleActive) {
      return false;
    }
    unlinkPendingLocked(N);
    N.State.store(NodeState::DeletingQueued, std::memory_order_release);
    return true;
  }

  void linkPendingLocked(Node &N) noexcept {
    assuming(ownsReleaseLock());
    N.PendingPrev = nullptr;
    N.PendingNext = PendingHead;
    if (PendingHead != nullptr) {
      PendingHead->PendingPrev = &N;
    }
    PendingHead = &N;
    ++PendingCount;
  }

  /// Sets the unseen flag of a pending node. The end of the cycle counts a
  /// member of the cohort.
  void setUnseenLocked(Node &N) noexcept {
    assuming(ownsReleaseLock());
    assuming(N.State.load(std::memory_order_relaxed) == NodeState::Pending);
    if (!std::exchange(N.Unseen, true) && !N.InCohort) {
      ++UnseenCount;
    }
  }

  void unlinkPendingLocked(Node &N) noexcept {
    assuming(ownsReleaseLock());
    assuming(N.State.load(std::memory_order_relaxed) == NodeState::Pending);
    assuming(!N.InCohort);
    if (std::exchange(N.Unseen, false)) {
      --UnseenCount;
    }
    if (N.PendingPrev != nullptr) {
      N.PendingPrev->PendingNext = N.PendingNext;
    } else {
      PendingHead = N.PendingNext;
    }
    if (N.PendingNext != nullptr) {
      N.PendingNext->PendingPrev = N.PendingPrev;
    }
    N.PendingPrev = nullptr;
    N.PendingNext = nullptr;
    --PendingCount;
  }

  /// Release lock. It guards the members below.
  mutable std::mutex ReleaseMtx;
  /// Thread that holds the release lock.
  mutable std::atomic<std::thread::id> ReleaseOwner{std::thread::id()};
  NodeTable<Node, IdT> Table;
  Node *PendingHead = nullptr;
  uint64_t NodeCount = 0;
  uint64_t PendingCount = 0;
  /// Members of the cohort, which link as the pending list does.
  Node *CohortHead = nullptr;
  /// Nodes that died in the active module cycle.
  Node *DeadHead = nullptr;
  uint64_t UnseenCount = 0;
  /// Count of the started module cycles. It changes only under the release
  /// lock. A thread without the lock can load it.
  std::atomic<uint64_t> Epoch{0};
  bool CycleActive = false;
};

} // namespace GC
} // namespace WasmEdge
