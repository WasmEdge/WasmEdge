// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/gc/moduleregistry.h - Registry of module nodes -----------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the registry of the module nodes of a collector, and the
/// owner that ties a node to its module.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/defines.h"
#include "common/errcode.h"
#include "gc/modulegraph.h"
#include "gc/nodetable.h"

#include <cstdint>
#include <utility>

namespace WasmEdge {

struct LayoutDigest;

namespace Runtime::Instance {
class ModuleInstance;
} // namespace Runtime::Instance

namespace GC {

class Allocator;

/// Id of a module node.
using ModuleId = NodeId<(sizeof(void *) == 8 ? 32 : 24), 32>;
/// Lifetime record of a module.
using ModuleNode = ModuleGraph<30, ModuleId>::Node;

/// Nodes of the modules of one collector. The functions have the contracts of
/// `ModuleGraph`. Its `Shade` marks the provider in the allocator under the
/// phase gate, and the allocator then traces it. The release of an owner or of
/// an async pin also calls `requestIfTriggered`.
class ModuleRegistry {
public:
  /// `A` is the allocator that has this registry.
  WASMEDGE_EXPORT explicit ModuleRegistry(Allocator &A) noexcept;
  WASMEDGE_EXPORT ~ModuleRegistry() noexcept;
  ModuleRegistry(const ModuleRegistry &) = delete;
  ModuleRegistry &operator=(const ModuleRegistry &) = delete;

  WASMEDGE_EXPORT Expect<ModuleNode *>
  createNode(Runtime::Instance::ModuleInstance *Mod) noexcept;
  WASMEDGE_EXPORT Expect<void> reserveEdges(ModuleNode &Importer,
                                            uint32_t Count) noexcept;
  WASMEDGE_EXPORT Expect<void> addEdge(ModuleNode &Importer,
                                       ModuleNode &Provider) noexcept;
  WASMEDGE_EXPORT Expect<void> addHolder(ModuleNode &N) noexcept;
  WASMEDGE_EXPORT Expect<void> addAsyncPin(ModuleNode &N) noexcept;
  WASMEDGE_EXPORT void releaseAsyncPin(ModuleNode &N) noexcept;
  [[nodiscard]] WASMEDGE_EXPORT bool releaseOwner(ModuleNode &N) noexcept;
  [[nodiscard]] WASMEDGE_EXPORT bool releaseDependent(ModuleNode &N) noexcept;
  WASMEDGE_EXPORT void beginDelete(ModuleNode &N) noexcept;
  /// First takes the owner from each container that outlives the module, which
  /// can wait for a visit. The caller holds no lock of the collector.
  WASMEDGE_EXPORT void endModule(ModuleNode &N, ModuleNode *&Ended) noexcept;
  WASMEDGE_EXPORT void endDelete(ModuleNode &N) noexcept;
  template <typename PublishT, typename RootT>
  void beginCycle(PublishT &&Publish, RootT &&Root) noexcept {
    Graph.beginCycle(std::forward<PublishT>(Publish),
                     std::forward<RootT>(Root));
  }
  template <typename PublishT> void endCycle(PublishT &&Publish) noexcept {
    Graph.endCycle(std::forward<PublishT>(Publish));
  }
  bool tryMark(ModuleNode &N) noexcept { return Graph.tryMark(N); }
  bool isMarked(const ModuleNode &N) const noexcept {
    return Graph.isMarked(N);
  }
  template <typename Fn> void forEachProvider(ModuleNode &N, Fn &&F) noexcept {
    Graph.forEachProvider(N, std::forward<Fn>(F));
  }
  WASMEDGE_EXPORT ModuleNode *find(ModuleId Id) const noexcept;
  ModuleNode *get(uint32_t Index) const noexcept { return Graph.get(Index); }
  /// Sets the escaped flag of the node at `Index`, which is not 0. The caller
  /// keeps the module of the node alive. Takes no lock.
  WASMEDGE_EXPORT void markEscaped(uint32_t Index) noexcept;
  /// Sets the escaped flag of the node of `Id`, or does nothing if the id is
  /// not current. Takes no lock, so a node that ends meanwhile, or the next
  /// module of its entry, can get the flag. That only keeps a module longer.
  WASMEDGE_EXPORT void markEscaped(ModuleId Id) noexcept;
  WASMEDGE_EXPORT uint64_t getNodeCount() const noexcept;
  WASMEDGE_EXPORT uint64_t getPendingCount() const noexcept;
  WASMEDGE_EXPORT uint64_t getUnseenCount() const noexcept;
  /// Requests a cycle if the gate of the module collections is open and enough
  /// modules are pending. Called after each raise of the unseen count. The
  /// caller holds no lock of the collector and no mutex of a module.
  void requestIfTriggered() noexcept;

private:
  friend struct WasmEdge::LayoutDigest;
  /// The caller can hold the release lock and a node lock, but no later lock.
  void shade(ModuleNode &N) noexcept;

  using GraphT = ModuleGraph<30, ModuleId>;

  Allocator &Alloc;
  GraphT Graph;
};

/// RAII owner of the node of one module. It is the first data member of the
/// module, so the node outlives the other members.
class ModuleNodeOwner {
public:
  /// Creates the node of `Mod` in the global heap. If the heap cannot start or
  /// the node cannot be allocated, the module has no node.
  WASMEDGE_EXPORT explicit ModuleNodeOwner(
      Runtime::Instance::ModuleInstance *Mod) noexcept;
  /// Ends the delete that the destructor of the module started. If a
  /// constructor of the module threw, does the whole delete of the node.
  WASMEDGE_EXPORT ~ModuleNodeOwner() noexcept;
  ModuleNodeOwner(const ModuleNodeOwner &) = delete;
  ModuleNodeOwner &operator=(const ModuleNodeOwner &) = delete;

  /// Both are null if the module has no node.
  ModuleRegistry *getRegistry() const noexcept { return Registry; }
  ModuleNode *getNode() const noexcept { return Node; }

private:
  friend struct WasmEdge::LayoutDigest;

  ModuleRegistry *Registry = nullptr;
  ModuleNode *Node = nullptr;
};

} // namespace GC
} // namespace WasmEdge
