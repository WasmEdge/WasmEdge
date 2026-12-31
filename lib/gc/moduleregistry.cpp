// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "gc/moduleregistry.h"

#include "gc/allocator.h"
#include "gc/controller.h"
#include "gc/phase.h"
#include "runtime/refheap.h"

#include <atomic>
#include <cstdint>

namespace WasmEdge::GC {

ModuleRegistry::ModuleRegistry(Allocator &A) noexcept : Alloc(A) {}
ModuleRegistry::~ModuleRegistry() noexcept = default;

Expect<ModuleNode *>
ModuleRegistry::createNode(Runtime::Instance::ModuleInstance *Mod) noexcept {
  return Graph.createNode(Mod);
}

Expect<void> ModuleRegistry::reserveEdges(ModuleNode &Importer,
                                          uint32_t Count) noexcept {
  return Graph.reserveEdges(Importer, Count);
}

Expect<void> ModuleRegistry::addEdge(ModuleNode &Importer,
                                     ModuleNode &Provider) noexcept {
  return Graph.addEdge(Importer, Provider,
                       [this](ModuleNode &N) noexcept { shade(N); });
}

Expect<void> ModuleRegistry::addHolder(ModuleNode &N) noexcept {
  return Graph.addHolder(N);
}

Expect<void> ModuleRegistry::addAsyncPin(ModuleNode &N) noexcept {
  return Graph.addAsyncPin(N);
}

void ModuleRegistry::releaseAsyncPin(ModuleNode &N) noexcept {
  Graph.releaseAsyncPin(N);
  requestIfTriggered();
}

bool ModuleRegistry::releaseOwner(ModuleNode &N) noexcept {
  if (Graph.releaseOwner(N)) {
    return true;
  }
  requestIfTriggered();
  return false;
}

bool ModuleRegistry::releaseDependent(ModuleNode &N) noexcept {
  return Graph.releaseDependent(N);
}

void ModuleRegistry::beginDelete(ModuleNode &N) noexcept {
  Graph.beginDelete(N);
}

void ModuleRegistry::endModule(ModuleNode &N, ModuleNode *&Ended) noexcept {
  Alloc.detachContainers(N);
  Graph.endModule(N, Ended,
                  [this](ModuleNode &Provider) noexcept { shade(Provider); });
}

void ModuleRegistry::endDelete(ModuleNode &N) noexcept { Graph.endDelete(N); }

void ModuleRegistry::shade(ModuleNode &N) noexcept {
  const Allocator::GateLock Gate(Alloc);
  Alloc.shadeNodeLocked(N);
}

ModuleNode *ModuleRegistry::find(ModuleId Id) const noexcept {
  return Graph.find(Id);
}

void ModuleRegistry::markEscaped(uint32_t Index) noexcept {
  assuming(Index != 0);
  Graph.get(Index)->Word.setEscaped();
}

void ModuleRegistry::markEscaped(ModuleId Id) noexcept {
  if (auto *Node = Graph.find(Id)) {
    Node->Word.setEscaped();
  }
}

uint64_t ModuleRegistry::getNodeCount() const noexcept {
  return Graph.getNodeCount();
}

uint64_t ModuleRegistry::getPendingCount() const noexcept {
  return Graph.getPendingCount();
}

uint64_t ModuleRegistry::getUnseenCount() const noexcept {
  return Graph.getUnseenCount();
}

void ModuleRegistry::requestIfTriggered() noexcept {
  if constexpr (kModuleCollections) {
    if (Graph.isTriggered(kPendingThreshold)) {
      Alloc.getController().requestCycle();
    }
  }
}

ModuleNodeOwner::ModuleNodeOwner(
    Runtime::Instance::ModuleInstance *Mod) noexcept {
  const auto Heap = Runtime::RefHeap::tryGetGlobal();
  if (!Heap) {
    return;
  }
  auto &Modules = (*Heap)->getController()->getAllocator().getModules();
  if (const auto Created = Modules.createNode(Mod)) {
    Registry = &Modules;
    Node = *Created;
  }
}

ModuleNodeOwner::~ModuleNodeOwner() noexcept {
  if (Node == nullptr) {
    return;
  }
  // No destructor of the module ran if its constructor threw.
  if (Node->State.load(std::memory_order_acquire) == NodeState::Live) {
    ModuleNode *Ended = nullptr;
    Registry->beginDelete(*Node);
    Registry->endModule(*Node, Ended);
    assuming(Ended == nullptr);
  }
  Registry->endDelete(*Node);
}

} // namespace WasmEdge::GC
