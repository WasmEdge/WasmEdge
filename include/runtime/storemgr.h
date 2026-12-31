// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/runtime/storemgr.h - Store Manager definition ------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the definition of Store Manager.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "runtime/instance/module.h"

#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <utility>

namespace WasmEdge {

namespace Executor {
class Executor;
}

namespace Runtime {

/// Outlives its store, because each link of a module shares it.
struct StoreHandle {
  explicit StoreHandle(StoreManager *S) noexcept : Store(S) {}

  /// Comes before the lock of the store in the lock order.
  std::mutex Mutex;
  /// Null after the end of the store. Guarded by `Mutex`.
  StoreManager *Store;
};

class StoreManager {
public:
  StoreManager() : Handle(std::make_shared<StoreHandle>(this)) {}
  ~StoreManager() {
    {
      std::unique_lock HandleLock(Handle->Mutex);
      std::unique_lock Lock(Mutex);
      unsafeDetachAll();
      Handle->Store = nullptr;
    }
    // The end of a module can run a finalizer, so no lock is held here.
    if (FailedMod) {
      FailedMod.release()->terminate();
    }
  }

  /// Get the length of the list of registered modules.
  uint32_t getModuleListSize() const noexcept {
    std::shared_lock Lock(Mutex);
    return static_cast<uint32_t>(NamedMod.size());
  }

  /// Get list of registered modules.
  template <typename CallbackT> auto getModuleList(CallbackT &&CallBack) const {
    std::shared_lock Lock(Mutex);
    return std::forward<CallbackT>(CallBack)(NamedMod);
  }

  /// Run Callback with the named module instance (or nullptr) while holding the
  /// shared lock, so the caller can pin a dependency before a concurrent
  /// unregisterModule destroys it.
  template <typename CallbackT>
  auto withModuleLocked(std::string_view Name, CallbackT &&Callback) const {
    return getModuleList([&](const auto &Mods) {
      const Instance::ModuleInstance *Found = nullptr;
      if (auto Iter = Mods.find(Name); likely(Iter != Mods.cend())) {
        Found = Iter->second.ModInst;
      }
      return std::forward<CallbackT>(Callback)(Found);
    });
  }

  /// Find module by name. Returns the pointer with the lock already released;
  /// use withModuleLocked to pin or dereference the result race-free.
  const Instance::ModuleInstance *findModule(std::string_view Name) const {
    return withModuleLocked(
        Name, [](const Instance::ModuleInstance *Found) { return Found; });
  }

  /// Reset this store manager and unlink all the registered module instances.
  void reset() noexcept {
    std::unique_lock HandleLock(Handle->Mutex);
    std::unique_lock Lock(Mutex);
    unsafeDetachAll();
  }

  /// Register a named module in this store.
  Expect<void> registerModule(const Instance::ModuleInstance *ModInst) {
    return registerModule(ModInst, ModInst->getModuleName());
  }

  /// Register a module instance in this store under the given alias name. Fails
  /// as `addRegistration` does.
  Expect<void> registerModule(const Instance::ModuleInstance *ModInst,
                              std::string_view Name) {
    EXPECTED_TRY(addRegistration(ModInst, Name));
    return {};
  }

  /// Register a module instance in this store under the given alias name, and
  /// give the id of the registration. Fails with RuntimeInitFailed if the
  /// instance has no node, with ModuleNameConflict if the name is taken, and
  /// with ModuleReleased after the release of the instance started. A failure
  /// leaves no entry and no link. The first success finalizes the instance, so
  /// it takes no export after that. A failure does not finalize it.
  Expect<RegistrationId>
  addRegistration(const Instance::ModuleInstance *ModInst,
                  std::string_view Name) {
    if (unlikely(ModInst->getNode() == nullptr)) {
      return Unexpect(ErrCode::Value::RuntimeInitFailed);
    }
    std::unique_lock Lock(Mutex);
    if (unlikely(NamedMod.find(Name) != NamedMod.cend())) {
      return Unexpect(ErrCode::Value::ModuleNameConflict);
    }
    const RegistrationId Id = ++LastId;
    // Make the entry first, so that a failed allocation registers nothing.
    decltype(NamedMod) Entry;
    Entry.emplace(std::string(Name), Registration{ModInst, Id});
    EXPECTED_TRY(const_cast<Instance::ModuleInstance *>(ModInst)->linkStore(
        Handle, Name, Id));
    ModInst->finalizeInstantiation();
    // Moves the node of the entry, so it cannot fail.
    NamedMod.merge(Entry);
    return Id;
  }

  /// Unregister a named module from this store.
  Expect<void> unregisterModule(std::string_view Name) {
    std::unique_lock Lock(Mutex);
    const auto Iter = NamedMod.find(Name);
    if (Iter == NamedMod.cend()) {
      return Unexpect(ErrCode::Value::UnknownImport);
    }
    unsafeRemove(Iter);
    return {};
  }

  /// Remove the entry of `Name` if it has the id `Id`. Returns whether it did.
  bool removeRegistration(std::string_view Name, RegistrationId Id) noexcept {
    std::unique_lock Lock(Mutex);
    const auto Iter = NamedMod.find(Name);
    if (Iter == NamedMod.cend() || Iter->second.Id != Id) {
      return false;
    }
    unsafeRemove(Iter);
    return true;
  }

private:
  friend struct WasmEdge::LayoutDigest;
  friend class Executor::Executor;
  friend class Instance::ModuleInstance;

  /// One entry. While a thread holds the lock of the store and sees an entry,
  /// the node of the module is in the state `Live`. This is because
  /// `terminate()` and the destructor of the module remove all its entries
  /// before they release the owner. But the link of the entry can be gone
  /// already, because a release removes the link first.
  struct Registration {
    const Instance::ModuleInstance *ModInst;
    RegistrationId Id;
  };
  using RegistrationMap = std::map<std::string, Registration, std::less<>>;

  /// Remove the link of an entry, and then the entry. Another thread can delete
  /// the module when its link is gone, so nothing reads the module after that.
  /// Needs the lock of the store.
  void unsafeRemove(RegistrationMap::const_iterator Iter) noexcept {
    const_cast<Instance::ModuleInstance *>(Iter->second.ModInst)
        ->unlinkStore(Handle.get(), Iter->second.Id);
    NamedMod.erase(Iter);
  }

  /// Remove all entries. Needs the mutex of the handle and the lock of the
  /// store.
  void unsafeDetachAll() noexcept {
    while (!NamedMod.empty()) {
      unsafeRemove(NamedMod.cbegin());
    }
  }

  /// Remove the entry of a link that the release of a module took out. Does
  /// nothing if the store ended or the name has another registration.
  static void eraseReleased(StoreHandle &Shared, std::string_view Name,
                            RegistrationId Id) noexcept {
    std::unique_lock HandleLock(Shared.Mutex);
    auto *const Store = Shared.Store;
    if (Store == nullptr) {
      return;
    }
    std::unique_lock Lock(Store->Mutex);
    const auto Iter = Store->NamedMod.find(Name);
    if (Iter != Store->NamedMod.cend() && Iter->second.Id == Id) {
      Store->NamedMod.erase(Iter);
    }
  }

  /// \name Mutex for thread-safe.
  mutable std::shared_mutex Mutex;

  /// Collect the instantiation failed module.
  void recycleModule(std::unique_ptr<Instance::ModuleInstance> &&Mod) {
    auto *OldMod = FailedMod.release();
    FailedMod = std::move(Mod);
    if (OldMod) {
      OldMod->terminate();
    }
  }

  /// \name Module name mapping.
  RegistrationMap NamedMod;

  /// \name Id of the last registration. Guarded by the lock of the store.
  RegistrationId LastId = 0;

  /// \name Handle that the links of the modules share.
  const std::shared_ptr<StoreHandle> Handle;

  /// \name Last instantiation failed module.
  /// According to the current spec, instances should remain referenceable even
  /// if instantiation failed. Therefore, store the failed module instance here
  /// to keep the instances alive.
  /// FIXME: Is this necessary to be a vector?
  std::unique_ptr<Instance::ModuleInstance> FailedMod;
};

inline void Instance::ModuleInstance::unlinkAllStores() noexcept {
  // A temporary container can allocate, even an empty one.
  auto *const Node = NodeOwner.getNode();
  while (true) {
    std::unique_lock Lock(LinkMutex);
    // No link is added from here on, so each one left can only leave the map.
    if (Node != nullptr) {
      Node->Word.setClosing();
    }
    if (LinkedStore.empty()) {
      return;
    }
    const auto Link = LinkedStore.extract(LinkedStore.begin());
    // The mutex of the handle comes first in the lock order.
    Lock.unlock();
    StoreManager::eraseReleased(*Link.mapped().Handle, Link.mapped().Name,
                                Link.key().second);
  }
}

} // namespace Runtime
} // namespace WasmEdge
