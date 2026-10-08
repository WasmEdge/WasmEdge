// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "jit_debug.h"

#include "common/defines.h"

#include <llvm/ExecutionEngine/JITEventListener.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/ExecutionEngine/Orc/RTDyldObjectLinkingLayer.h>
#if LLVM_VERSION_MAJOR < 15
#else
#include <llvm/ExecutionEngine/Orc/ObjectLinkingLayer.h>
#include <llvm/ExecutionEngine/Orc/Shared/ExecutorAddress.h>
#include <llvm/ExecutionEngine/Orc/TargetProcess/JITLoaderGDB.h>
#if LLVM_VERSION_MAJOR < 18
#include <llvm/ExecutionEngine/Orc/DebuggerSupportPlugin.h>
#else
#include <llvm/ExecutionEngine/Orc/Debugging/DebuggerSupportPlugin.h>
#endif
#if LLVM_VERSION_MAJOR < 17
#else
#include <llvm/ExecutionEngine/Orc/Shared/ExecutorSymbolDef.h>
#endif
#endif
#if LLVM_VERSION_MAJOR < 15
#elif LLVM_VERSION_MAJOR < 22
#include <llvm/ExecutionEngine/Orc/DebugObjectManagerPlugin.h>
#include <llvm/ExecutionEngine/Orc/EPCDebugObjectRegistrar.h>
#else
#include <llvm/Object/ELF.h>
#include <llvm/Support/MemoryBuffer.h>
#endif

#include <algorithm>
#include <atomic>
#include <cstring>
#include <optional>
#include <unordered_set>
#include <utility>

#if WASMEDGE_OS_WINDOWS
#else
extern "C" {
#if LLVM_VERSION_MAJOR < 18
struct jit_code_entry {
  struct jit_code_entry *next_entry;
  struct jit_code_entry *prev_entry;
  const char *symfile_addr;
  uint64_t symfile_size;
};

struct jit_descriptor {
  uint32_t version;
  uint32_t action_flag;
  struct jit_code_entry *relevant_entry;
  struct jit_code_entry *first_entry;
};
#endif

extern struct jit_descriptor __jit_debug_descriptor;
void __jit_debug_register_code();
}
#endif

namespace WasmEdge::LLVM {

void DebugObjectOwners::add(uintptr_t Key, const std::vector<uint64_t> &Ids) {
  if (Ids.empty()) {
    return;
  }
  std::lock_guard Lock(Mutex);
  auto &List = Owned[Key];
  List.insert(List.end(), Ids.begin(), Ids.end());
}

std::vector<uint64_t> DebugObjectOwners::take(uintptr_t Key) {
  std::lock_guard Lock(Mutex);
  auto It = Owned.find(Key);
  if (It == Owned.end()) {
    return {};
  }
  auto Ids = std::move(It->second);
  Owned.erase(It);
  return Ids;
}

void DebugObjectOwners::transfer(uintptr_t DstKey, uintptr_t SrcKey) {
  if (DstKey == SrcKey) {
    return;
  }
  auto Ids = take(SrcKey);
  add(DstKey, Ids);
}

std::vector<uint64_t> DebugObjectOwners::takeAll() {
  std::lock_guard Lock(Mutex);
  std::vector<uint64_t> Ids;
  for (auto &[Key, List] : Owned) {
    Ids.insert(Ids.end(), List.begin(), List.end());
  }
  Owned.clear();
  return Ids;
}

size_t countJITDebugObjects() noexcept {
#if WASMEDGE_OS_WINDOWS
  return 0;
#else
  size_t Count = 0;
  for (auto *E = __jit_debug_descriptor.first_entry; E; E = E->next_entry) {
    ++Count;
  }
  return Count;
#endif
}

#if LLVM_VERSION_MAJOR < 11
namespace {
struct GDBRegistrations {
  std::mutex Mutex;
  uint64_t LastKey = 0;
  std::unordered_map<const llvm::orc::LLJIT *, std::vector<uint64_t>> Keys;
};

GDBRegistrations &gdbRegistrations() noexcept {
  static auto *R = new GDBRegistrations();
  return *R;
}
} // namespace

void releaseJITDebugger(const llvm::orc::LLJIT &J) {
  auto &R = gdbRegistrations();
  std::unique_lock Lock(R.Mutex);
  if (auto It = R.Keys.find(&J); It != R.Keys.end()) {
    auto *Listener = llvm::JITEventListener::createGDBRegistrationListener();
    for (const auto Key : It->second) {
      Listener->notifyFreeingObject(Key);
    }
    R.Keys.erase(It);
  }
}
#endif

#if LLVM_VERSION_MAJOR < 15 || WASMEDGE_OS_WINDOWS
#else
namespace {

/// GDB JIT entries with unique IDs, because object addresses can repeat.
class DebugObjectRegistry {
public:
  static DebugObjectRegistry &get() noexcept {
    static auto *Registry = new DebugObjectRegistry();
    return *Registry;
  }

  /// Reserves a pending ID.
  uint64_t reserve() {
    const auto Id = NextId.fetch_add(1, std::memory_order_relaxed) + 1;
    std::lock_guard Lock(Mutex);
    Pending.insert(Id);
    return Id;
  }

  /// Skips a cancelled ID, and replaces a stale entry at the same address.
  void add(uint64_t Id, llvm::orc::ExecutorAddrRange Mem,
           bool AutoRegisterCode) {
    std::lock_guard Lock(Mutex);
    if (Pending.erase(Id) == 0) {
      return;
    }
    auto *E =
        new jit_code_entry{nullptr, nullptr,
                           reinterpret_cast<const char *>(
                               static_cast<uintptr_t>(Mem.Start.getValue())),
                           Mem.End.getValue() - Mem.Start.getValue()};
    if (auto It = IdByStart.find(Mem.Start.getValue()); It != IdByStart.end()) {
      removeLocked(It->second);
    }
    E->next_entry = __jit_debug_descriptor.first_entry;
    if (E->next_entry) {
      E->next_entry->prev_entry = E;
    }
    __jit_debug_descriptor.first_entry = E;
    __jit_debug_descriptor.relevant_entry = E;
    __jit_debug_descriptor.action_flag = RegisterFn;
    if (AutoRegisterCode) {
      __jit_debug_register_code();
    }
    ById.emplace(Id, E);
    IdByStart[Mem.Start.getValue()] = Id;
  }

  size_t pendingCount() {
    std::lock_guard Lock(Mutex);
    return Pending.size();
  }

  /// Also cancels pending IDs.
  void remove(const std::vector<uint64_t> &Ids) {
    std::lock_guard Lock(Mutex);
    for (const auto Id : Ids) {
      removeLocked(Id);
    }
  }

private:
  static constexpr uint32_t RegisterFn = 1;
  static constexpr uint32_t UnregisterFn = 2;

  void removeLocked(uint64_t Id) {
    const auto It = ById.find(Id);
    if (It == ById.end()) {
      Pending.erase(Id);
      return;
    }
    auto *E = It->second;
    ById.erase(It);
    const auto Start =
        static_cast<uint64_t>(reinterpret_cast<uintptr_t>(E->symfile_addr));
    if (auto ByStart = IdByStart.find(Start);
        ByStart != IdByStart.end() && ByStart->second == Id) {
      IdByStart.erase(ByStart);
    }
    unlink(E);
  }

  static void unlink(jit_code_entry *E) {
    if (E->prev_entry) {
      E->prev_entry->next_entry = E->next_entry;
    } else {
      __jit_debug_descriptor.first_entry = E->next_entry;
    }
    if (E->next_entry) {
      E->next_entry->prev_entry = E->prev_entry;
    }
    __jit_debug_descriptor.relevant_entry = E;
    __jit_debug_descriptor.action_flag = UnregisterFn;
    __jit_debug_register_code();
    delete E;
  }

  std::atomic<uint64_t> NextId = 0;
  std::mutex Mutex;
  std::unordered_map<uint64_t, jit_code_entry *> ById;
  std::unordered_map<uint64_t, uint64_t> IdByStart;
  std::unordered_set<uint64_t> Pending;
};

/// Removes the entries before Base frees the debug objects.
template <typename Base> class EntryReleasingPlugin : public Base {
public:
  using Base::Base;

  ~EntryReleasingPlugin() override {
    DebugObjectRegistry::get().remove(Owners.takeAll());
  }

#if LLVM_VERSION_MAJOR < 16
  llvm::Error notifyRemovingResources(llvm::orc::ResourceKey K) override {
    DebugObjectRegistry::get().remove(Owners.take(K));
    return Base::notifyRemovingResources(K);
  }

  void notifyTransferringResources(llvm::orc::ResourceKey DstKey,
                                   llvm::orc::ResourceKey SrcKey) override {
    Owners.transfer(DstKey, SrcKey);
    Base::notifyTransferringResources(DstKey, SrcKey);
  }
#else
  llvm::Error notifyRemovingResources(llvm::orc::JITDylib &JD,
                                      llvm::orc::ResourceKey K) override {
    DebugObjectRegistry::get().remove(Owners.take(K));
    return Base::notifyRemovingResources(JD, K);
  }

  void notifyTransferringResources(llvm::orc::JITDylib &JD,
                                   llvm::orc::ResourceKey DstKey,
                                   llvm::orc::ResourceKey SrcKey) override {
    Owners.transfer(DstKey, SrcKey);
    Base::notifyTransferringResources(JD, DstKey, SrcKey);
  }
#endif

protected:
  DebugObjectOwners Owners;
};

class ForwardingPlugin : public llvm::orc::ObjectLinkingLayer::Plugin {
public:
  explicit ForwardingPlugin(
      std::unique_ptr<llvm::orc::ObjectLinkingLayer::Plugin> Inner) noexcept
      : Inner(std::move(Inner)) {}

  void modifyPassConfig(llvm::orc::MaterializationResponsibility &MR,
                        llvm::jitlink::LinkGraph &G,
                        llvm::jitlink::PassConfiguration &Config) override {
    Inner->modifyPassConfig(MR, G, Config);
  }

  void notifyMaterializing(llvm::orc::MaterializationResponsibility &MR,
                           llvm::jitlink::LinkGraph &G,
                           llvm::jitlink::JITLinkContext &Ctx,
                           llvm::MemoryBufferRef InputObject) override {
    Inner->notifyMaterializing(MR, G, Ctx, InputObject);
  }

#if LLVM_VERSION_MAJOR < 21
  void notifyLoaded(llvm::orc::MaterializationResponsibility &MR) override {
    Inner->notifyLoaded(MR);
  }
#endif

  llvm::Error
  notifyEmitted(llvm::orc::MaterializationResponsibility &MR) override {
    return Inner->notifyEmitted(MR);
  }

  llvm::Error
  notifyFailed(llvm::orc::MaterializationResponsibility &MR) override {
    return Inner->notifyFailed(MR);
  }

#if LLVM_VERSION_MAJOR < 16
  llvm::Error notifyRemovingResources(llvm::orc::ResourceKey K) override {
    return Inner->notifyRemovingResources(K);
  }

  void notifyTransferringResources(llvm::orc::ResourceKey DstKey,
                                   llvm::orc::ResourceKey SrcKey) override {
    Inner->notifyTransferringResources(DstKey, SrcKey);
  }
#else
  llvm::Error notifyRemovingResources(llvm::orc::JITDylib &JD,
                                      llvm::orc::ResourceKey K) override {
    return Inner->notifyRemovingResources(JD, K);
  }

  void notifyTransferringResources(llvm::orc::JITDylib &JD,
                                   llvm::orc::ResourceKey DstKey,
                                   llvm::orc::ResourceKey SrcKey) override {
    Inner->notifyTransferringResources(JD, DstKey, SrcKey);
  }
#endif

private:
  std::unique_ptr<llvm::orc::ObjectLinkingLayer::Plugin> Inner;
};

using AllocActionResult =
    decltype(llvm_orc_registerJITLoaderGDBAllocAction(nullptr, 0));

AllocActionResult registerDebugObjectAction(const char *ArgData,
                                            size_t ArgSize) {
  using namespace llvm::orc::shared;
  return WrapperFunction<SPSError(uint64_t, SPSExecutorAddrRange, bool)>::
      handle(ArgData, ArgSize,
             [](uint64_t Id, llvm::orc::ExecutorAddrRange Mem,
                bool AutoRegisterCode) {
               DebugObjectRegistry::get().add(Id, Mem, AutoRegisterCode);
               return llvm::Error::success();
             })
          .release();
}

AllocActionResult deregisterDebugObjectAction(const char *ArgData,
                                              size_t ArgSize) {
  using namespace llvm::orc::shared;
  return WrapperFunction<SPSError(uint64_t)>::handle(
             ArgData, ArgSize,
             [](uint64_t Id) {
               DebugObjectRegistry::get().remove({Id});
               return llvm::Error::success();
             })
      .release();
}

/// LLVM never deregisters debug objects, so this also removes each entry.
class DebugObjectDeregistrationPlugin final
    : public EntryReleasingPlugin<ForwardingPlugin> {
public:
  using EntryReleasingPlugin::EntryReleasingPlugin;

  void modifyPassConfig(llvm::orc::MaterializationResponsibility &MR,
                        llvm::jitlink::LinkGraph &G,
                        llvm::jitlink::PassConfiguration &Config) override {
    EntryReleasingPlugin::modifyPassConfig(MR, G, Config);
    Config.PostFixupPasses.push_back(
        [this, &MR](llvm::jitlink::LinkGraph &Graph) {
          return pairActions(MR, Graph);
        });
  }

  llvm::Error
  notifyEmitted(llvm::orc::MaterializationResponsibility &MR) override {
    {
      std::lock_guard Lock(InFlightMutex);
      InFlight.erase(&MR);
    }
    return EntryReleasingPlugin::notifyEmitted(MR);
  }

  llvm::Error
  notifyFailed(llvm::orc::MaterializationResponsibility &MR) override {
    std::vector<uint64_t> Ids;
    {
      std::lock_guard Lock(InFlightMutex);
      if (auto It = InFlight.find(&MR); It != InFlight.end()) {
        Ids = std::move(It->second);
        InFlight.erase(It);
      }
    }
    DebugObjectRegistry::get().remove(Ids);
    return EntryReleasingPlugin::notifyFailed(MR);
  }

private:
  llvm::Error pairActions(llvm::orc::MaterializationResponsibility &MR,
                          llvm::jitlink::LinkGraph &G) {
    using namespace llvm::orc::shared;
    const auto Register = llvm::orc::ExecutorAddr::fromPtr(
        &llvm_orc_registerJITLoaderGDBAllocAction);
    std::vector<uint64_t> Ids;
    auto RollBack = [&Ids](llvm::Error Err) {
      DebugObjectRegistry::get().remove(Ids);
      return Err;
    };
    for (auto &A : G.allocActions()) {
      if (A.Finalize.getCallee() != Register || A.Dealloc) {
        continue;
      }
      const auto &Args = A.Finalize.getArgData();
      SPSInputBuffer IB(Args.data(), Args.size());
      llvm::orc::ExecutorAddrRange Mem;
      if (!SPSArgList<SPSExecutorAddrRange>::deserialize(IB, Mem)) {
        return RollBack(llvm::make_error<llvm::StringError>(
            "cannot read the debug object range",
            llvm::inconvertibleErrorCode()));
      }
      bool AutoRegisterCode = true;
      if (!SPSArgList<bool>::deserialize(IB, AutoRegisterCode)) {
        AutoRegisterCode = true;
      }
      const auto Id = DebugObjectRegistry::get().reserve();
      A.Finalize =
          llvm::cantFail(WrapperFunctionCall::Create<
                         SPSArgList<uint64_t, SPSExecutorAddrRange, bool>>(
              llvm::orc::ExecutorAddr::fromPtr(&registerDebugObjectAction), Id,
              Mem, AutoRegisterCode));
      A.Dealloc =
          llvm::cantFail(WrapperFunctionCall::Create<SPSArgList<uint64_t>>(
              llvm::orc::ExecutorAddr::fromPtr(&deregisterDebugObjectAction),
              Id));
      Ids.push_back(Id);
    }
    if (Ids.empty()) {
      return llvm::Error::success();
    }
    if (auto Err = MR.withResourceKeyDo(
            [&](llvm::orc::ResourceKey K) { Owners.add(K, Ids); })) {
      return RollBack(std::move(Err));
    }
    std::lock_guard Lock(InFlightMutex);
    InFlight[&MR] = std::move(Ids);
    return llvm::Error::success();
  }

  std::mutex InFlightMutex;
  /// Entries to cancel if the link fails.
  std::unordered_map<const llvm::orc::MaterializationResponsibility *,
                     std::vector<uint64_t>>
      InFlight;
};

#if LLVM_VERSION_MAJOR < 22
/// Registers debug objects and records their addresses.
class DebugObjectEntries final : public llvm::orc::DebugObjectRegistrar {
public:
#if LLVM_VERSION_MAJOR < 17
  llvm::Error registerDebugObject(llvm::orc::ExecutorAddrRange Mem) override {
    add(Mem, true);
    return llvm::Error::success();
  }
#else
  llvm::Error registerDebugObject(llvm::orc::ExecutorAddrRange Mem,
                                  bool AutoRegisterCode) override {
    add(Mem, AutoRegisterCode);
    return llvm::Error::success();
  }
#endif

  std::vector<uint64_t> takeAdded() noexcept {
    std::lock_guard Lock(Mutex);
    return std::exchange(Added, {});
  }

private:
  void add(llvm::orc::ExecutorAddrRange Mem, bool AutoRegisterCode) {
    auto &Registry = DebugObjectRegistry::get();
    const auto Id = Registry.reserve();
    Registry.add(Id, Mem, AutoRegisterCode);
    std::lock_guard Lock(Mutex);
    Added.push_back(Id);
  }

  std::mutex Mutex;
  std::vector<uint64_t> Added;
};

/// Entries by emission ID.
DebugObjectOwners &emissionEntries() noexcept {
  static auto *Entries = new DebugObjectOwners();
  return *Entries;
}

AllocActionResult releaseEmissionEntriesAction(const char *ArgData,
                                               size_t ArgSize) {
  using namespace llvm::orc::shared;
  return WrapperFunction<SPSError(uint64_t)>::handle(
             ArgData, ArgSize,
             [](uint64_t Emission) {
               DebugObjectRegistry::get().remove(
                   emissionEntries().take(static_cast<uintptr_t>(Emission)));
               return llvm::Error::success();
             })
      .release();
}

/// DebugObjectManagerPlugin frees objects without telling the debugger. This
/// removes their entries first.
class UnregisteringDebugObjectPlugin final
    : public EntryReleasingPlugin<llvm::orc::DebugObjectManagerPlugin> {
public:
  UnregisteringDebugObjectPlugin(llvm::orc::ExecutionSession &ES,
                                 std::unique_ptr<DebugObjectEntries> Target,
                                 DebugObjectEntries &Entries)
#if LLVM_VERSION_MAJOR < 17
      : EntryReleasingPlugin(ES, std::move(Target)),
#else
      : EntryReleasingPlugin(ES, std::move(Target), true, true),
#endif
        Entries(Entries) {
  }

  void modifyPassConfig(llvm::orc::MaterializationResponsibility &MR,
                        llvm::jitlink::LinkGraph &G,
                        llvm::jitlink::PassConfiguration &Config) override {
    EntryReleasingPlugin::modifyPassConfig(MR, G, Config);
    Config.PostFixupPasses.push_back(
        [this, &MR](llvm::jitlink::LinkGraph &Graph) -> llvm::Error {
          using namespace llvm::orc::shared;
          const auto Emission =
              NextEmission.fetch_add(1, std::memory_order_relaxed) + 1;
          auto Release = WrapperFunctionCall::Create<SPSArgList<uint64_t>>(
              llvm::orc::ExecutorAddr::fromPtr(&releaseEmissionEntriesAction),
              Emission);
          if (!Release) {
            return Release.takeError();
          }
          Graph.allocActions().push_back({{}, std::move(*Release)});
          std::lock_guard Lock(InFlightMutex);
          InFlight[&MR] = Emission;
          return llvm::Error::success();
        });
  }

  llvm::Error
  notifyEmitted(llvm::orc::MaterializationResponsibility &MR) override {
    const auto Emission = takeInFlight(MR);
    std::lock_guard EmitLock(EmitMutex);
    auto Err = EntryReleasingPlugin::notifyEmitted(MR);
    auto Added = Entries.takeAdded();
    if (Added.empty()) {
      return Err;
    }
    if (Emission) {
      emissionEntries().add(static_cast<uintptr_t>(Emission), Added);
    }
    bool Owned = false;
    auto KeyErr = MR.withResourceKeyDo([&](llvm::orc::ResourceKey K) {
      Owners.add(K, Added);
      Owned = true;
    });
    if (!Owned) {
      DebugObjectRegistry::get().remove(Added);
    }
    return llvm::joinErrors(std::move(Err), std::move(KeyErr));
  }

  llvm::Error
  notifyFailed(llvm::orc::MaterializationResponsibility &MR) override {
    takeInFlight(MR);
    return EntryReleasingPlugin::notifyFailed(MR);
  }

#if LLVM_VERSION_MAJOR < 16
  llvm::Error notifyRemovingResources(llvm::orc::ResourceKey K) override {
    std::lock_guard EmitLock(EmitMutex);
    return EntryReleasingPlugin::notifyRemovingResources(K);
  }
#else
  llvm::Error notifyRemovingResources(llvm::orc::JITDylib &JD,
                                      llvm::orc::ResourceKey K) override {
    std::lock_guard EmitLock(EmitMutex);
    return EntryReleasingPlugin::notifyRemovingResources(JD, K);
  }
#endif

private:
  uint64_t takeInFlight(llvm::orc::MaterializationResponsibility &MR) {
    std::lock_guard Lock(InFlightMutex);
    auto It = InFlight.find(&MR);
    if (It == InFlight.end()) {
      return 0;
    }
    const auto Emission = It->second;
    InFlight.erase(It);
    return Emission;
  }

  DebugObjectEntries &Entries;
  /// Keeps registration and removal apart.
  std::mutex EmitMutex;
  std::mutex InFlightMutex;
  std::unordered_map<const llvm::orc::MaterializationResponsibility *, uint64_t>
      InFlight;
  static inline std::atomic<uint64_t> NextEmission = 0;
};
#else
/// ELF copies by entry ID, until the code or its link goes away.
class DebugObjectCopies {
public:
  static DebugObjectCopies &get() noexcept {
    static auto *Copies = new DebugObjectCopies();
    return *Copies;
  }

  void keep(uint64_t Id, std::unique_ptr<llvm::WritableMemoryBuffer> Object) {
    std::lock_guard Lock(Mutex);
    Objects.emplace(Id, std::move(Object));
  }

  llvm::WritableMemoryBuffer *find(uint64_t Id) {
    std::lock_guard Lock(Mutex);
    auto It = Objects.find(Id);
    return It == Objects.end() ? nullptr : It->second.get();
  }

  void release(uint64_t Id) {
    DebugObjectRegistry::get().remove({Id});
    std::unique_ptr<llvm::WritableMemoryBuffer> Object;
    std::lock_guard Lock(Mutex);
    if (auto It = Objects.find(Id); It != Objects.end()) {
      Object = std::move(It->second);
      Objects.erase(It);
    }
  }

  size_t count() {
    std::lock_guard Lock(Mutex);
    return Objects.size();
  }

private:
  std::mutex Mutex;
  std::unordered_map<uint64_t, std::unique_ptr<llvm::WritableMemoryBuffer>>
      Objects;
};

AllocActionResult releaseDebugObjectCopyAction(const char *ArgData,
                                               size_t ArgSize) {
  using namespace llvm::orc::shared;
  return WrapperFunction<SPSError(uint64_t)>::handle(
             ArgData, ArgSize,
             [](uint64_t Id) {
               DebugObjectCopies::get().release(Id);
               return llvm::Error::success();
             })
      .release();
}

/// Gives the debugger a copy of each ELF object with load addresses.
class ELFDebugObjectPlugin final
    : public llvm::orc::ObjectLinkingLayer::Plugin {
public:
  ~ELFDebugObjectPlugin() override {
    for (auto &[MR, Object] : Pending) {
      DebugObjectCopies::get().release(Object.Id);
    }
  }

  void notifyMaterializing(llvm::orc::MaterializationResponsibility &MR,
                           llvm::jitlink::LinkGraph &G,
                           llvm::jitlink::JITLinkContext &,
                           llvm::MemoryBufferRef InputObject) override {
    if (G.getTargetTriple().getObjectFormat() != llvm::Triple::ELF ||
        InputObject.getBufferSize() == 0) {
      return;
    }
    auto Copy = llvm::WritableMemoryBuffer::getNewUninitMemBuffer(
        InputObject.getBufferSize(), InputObject.getBufferIdentifier());
    if (!Copy) {
      return;
    }
    std::memcpy(Copy->getBufferStart(), InputObject.getBufferStart(),
                InputObject.getBufferSize());
    const auto Id = DebugObjectRegistry::get().reserve();
    DebugObjectCopies::get().keep(Id, std::move(Copy));
    std::lock_guard Lock(Mutex);
    Pending[&MR] = {Id, false};
  }

  void modifyPassConfig(llvm::orc::MaterializationResponsibility &MR,
                        llvm::jitlink::LinkGraph &,
                        llvm::jitlink::PassConfiguration &Config) override {
    {
      std::lock_guard Lock(Mutex);
      if (Pending.count(&MR) == 0) {
        return;
      }
    }
    Config.PostAllocationPasses.push_back(
        [this, &MR](llvm::jitlink::LinkGraph &G) {
          return addRegistration(MR, G);
        });
  }

  llvm::Error
  notifyEmitted(llvm::orc::MaterializationResponsibility &MR) override {
    if (auto Object = takePending(MR); Object && !Object->Armed) {
      DebugObjectCopies::get().release(Object->Id);
    }
    return llvm::Error::success();
  }

  llvm::Error
  notifyFailed(llvm::orc::MaterializationResponsibility &MR) override {
    if (auto Object = takePending(MR)) {
      DebugObjectCopies::get().release(Object->Id);
    }
    return llvm::Error::success();
  }

  llvm::Error notifyRemovingResources(llvm::orc::JITDylib &,
                                      llvm::orc::ResourceKey) override {
    return llvm::Error::success();
  }

  void notifyTransferringResources(llvm::orc::JITDylib &,
                                   llvm::orc::ResourceKey,
                                   llvm::orc::ResourceKey) override {}

private:
  struct PendingObject {
    uint64_t Id;
    /// True when the allocation actions own the copy.
    bool Armed;
  };

  std::optional<PendingObject>
  takePending(llvm::orc::MaterializationResponsibility &MR) {
    std::lock_guard Lock(Mutex);
    auto It = Pending.find(&MR);
    if (It == Pending.end()) {
      return std::nullopt;
    }
    auto Object = It->second;
    Pending.erase(It);
    return Object;
  }

  /// Sets section addresses. A copy without a linked section gets no entry.
  llvm::Error addRegistration(llvm::orc::MaterializationResponsibility &MR,
                              llvm::jitlink::LinkGraph &G) {
    uint64_t Id = 0;
    {
      std::lock_guard Lock(Mutex);
      if (auto It = Pending.find(&MR); It != Pending.end()) {
        Id = It->second.Id;
      }
    }
    auto *Object = Id ? DebugObjectCopies::get().find(Id) : nullptr;
    if (!Object) {
      return llvm::Error::success();
    }
    const llvm::StringRef Buffer(Object->getBufferStart(),
                                 Object->getBufferSize());
    const auto [Class, Endian] = llvm::object::getElfArchType(Buffer);
    const bool Little = Endian == llvm::ELF::ELFDATA2LSB;
    auto Patched =
        Class == llvm::ELF::ELFCLASS64
            ? (Little ? setLoadAddresses<llvm::object::ELF64LE>(Buffer, G)
                      : setLoadAddresses<llvm::object::ELF64BE>(Buffer, G))
            : (Little ? setLoadAddresses<llvm::object::ELF32LE>(Buffer, G)
                      : setLoadAddresses<llvm::object::ELF32BE>(Buffer, G));
    if (!Patched || !*Patched) {
      if (auto Taken = takePending(MR)) {
        DebugObjectCopies::get().release(Taken->Id);
      }
      return Patched ? llvm::Error::success() : Patched.takeError();
    }
    using namespace llvm::orc::shared;
    const auto Start =
        llvm::orc::ExecutorAddr::fromPtr(Object->getBufferStart());
    const llvm::orc::ExecutorAddrRange Mem(Start,
                                           Start + Object->getBufferSize());
    auto Register = WrapperFunctionCall::Create<
        SPSArgList<uint64_t, SPSExecutorAddrRange, bool>>(
        llvm::orc::ExecutorAddr::fromPtr(&registerDebugObjectAction), Id, Mem,
        true);
    if (!Register) {
      return Register.takeError();
    }
    auto Release = WrapperFunctionCall::Create<SPSArgList<uint64_t>>(
        llvm::orc::ExecutorAddr::fromPtr(&releaseDebugObjectCopyAction), Id);
    if (!Release) {
      return Release.takeError();
    }
    G.allocActions().push_back({std::move(*Register), std::move(*Release)});
    std::lock_guard Lock(Mutex);
    if (auto It = Pending.find(&MR); It != Pending.end()) {
      It->second.Armed = true;
    }
    return llvm::Error::success();
  }

  template <typename ELFT>
  static llvm::Expected<bool> setLoadAddresses(llvm::StringRef Buffer,
                                               llvm::jitlink::LinkGraph &G) {
    auto File = llvm::object::ELFFile<ELFT>::create(Buffer);
    if (!File) {
      return File.takeError();
    }
    auto Headers = File->sections();
    if (!Headers) {
      return Headers.takeError();
    }
    bool Patched = false;
    for (const auto &Header : *Headers) {
      auto Name = File->getSectionName(Header);
      if (!Name) {
        return Name.takeError();
      }
      if (Name->empty()) {
        continue;
      }
      if (auto *S = G.findSectionByName(*Name)) {
        const_cast<typename ELFT::Shdr &>(Header).sh_addr =
            static_cast<typename ELFT::uint>(
                llvm::jitlink::SectionRange(*S).getStart().getValue());
        Patched = true;
      }
    }
    return Patched;
  }

  std::mutex Mutex;
  std::unordered_map<const llvm::orc::MaterializationResponsibility *,
                     PendingObject>
      Pending;
};
#endif

llvm::Error addMachODebuggerSupport(llvm::orc::LLJIT &J,
                                    llvm::orc::ObjectLinkingLayer &Linking) {
  auto &ES = J.getExecutionSession();
  auto &ProcessJD = ES.createBareJITDylib("<wasmedge-debugger-support>");
#if LLVM_VERSION_MAJOR < 17
  const llvm::JITEvaluatedSymbol AllocAction(
      llvm::pointerToJITTargetAddress(
          &llvm_orc_registerJITLoaderGDBAllocAction),
      llvm::JITSymbolFlags::Exported);
#else
  const llvm::orc::ExecutorSymbolDef AllocAction(
      llvm::orc::ExecutorAddr::fromPtr(
          &llvm_orc_registerJITLoaderGDBAllocAction),
      llvm::JITSymbolFlags::Exported);
#endif
  if (auto Err = ProcessJD.define(llvm::orc::absoluteSymbols(
          {{J.mangleAndIntern("llvm_orc_registerJITLoaderGDBAllocAction"),
            AllocAction}}))) {
    return Err;
  }
  auto Plugin = llvm::orc::GDBJITDebugInfoRegistrationPlugin::Create(
      ES, ProcessJD, J.getTargetTriple());
  if (!Plugin) {
    return Plugin.takeError();
  }
  Linking.addPlugin(
      std::make_unique<DebugObjectDeregistrationPlugin>(std::move(*Plugin)));
  return llvm::Error::success();
}

} // namespace
#endif

#if LLVM_VERSION_MAJOR < 15 || WASMEDGE_OS_WINDOWS
#else
uint64_t reserveJITDebugEntry() { return DebugObjectRegistry::get().reserve(); }

void addJITDebugEntry(uint64_t Id, uint64_t Start, uint64_t Size) {
  DebugObjectRegistry::get().add(
      Id,
      llvm::orc::ExecutorAddrRange(llvm::orc::ExecutorAddr(Start),
                                   llvm::orc::ExecutorAddr(Start + Size)),
      false);
}

void removeJITDebugEntries(const std::vector<uint64_t> &Ids) {
  DebugObjectRegistry::get().remove(Ids);
}

size_t pendingJITDebugEntries() {
  return DebugObjectRegistry::get().pendingCount();
}

#if LLVM_VERSION_MAJOR < 22
#else
size_t retainedJITDebugObjects() { return DebugObjectCopies::get().count(); }
#endif
#endif

llvm::Error enableJITDebugger(llvm::orc::LLJIT &J) {
#if WASMEDGE_OS_WINDOWS
  static_cast<void>(J);
  return llvm::make_error<llvm::StringError>("not supported on Windows",
                                             llvm::inconvertibleErrorCode());
#elif WASMEDGE_OS_MACOS && LLVM_VERSION_MAJOR < 13
  static_cast<void>(J);
  return llvm::make_error<llvm::StringError>("unknown JIT object layer",
                                             llvm::inconvertibleErrorCode());
#else
  auto &Layer = J.getObjLinkingLayer();
#if LLVM_VERSION_MAJOR < 11
  static_cast<llvm::orc::RTDyldObjectLinkingLayer &>(Layer).setNotifyLoaded(
      [JIT = &J](llvm::orc::VModuleKey, const llvm::object::ObjectFile &Obj,
                 const llvm::RuntimeDyld::LoadedObjectInfo &Info) {
        auto &R = gdbRegistrations();
        std::unique_lock Lock(R.Mutex);
        const auto Key = ++R.LastKey;
        R.Keys[JIT].push_back(Key);
        llvm::JITEventListener::createGDBRegistrationListener()
            ->notifyObjectLoaded(Key, Obj, Info);
      });
  return llvm::Error::success();
#elif LLVM_VERSION_MAJOR < 13
  static_cast<llvm::orc::RTDyldObjectLinkingLayer &>(Layer)
      .registerJITEventListener(
          *llvm::JITEventListener::createGDBRegistrationListener());
  return llvm::Error::success();
#else
  if (auto *RTDyld =
          llvm::dyn_cast<llvm::orc::RTDyldObjectLinkingLayer>(&Layer)) {
    RTDyld->registerJITEventListener(
        *llvm::JITEventListener::createGDBRegistrationListener());
    return llvm::Error::success();
  }
#if LLVM_VERSION_MAJOR < 15
  return llvm::make_error<llvm::StringError>("unknown JIT object layer",
                                             llvm::inconvertibleErrorCode());
#else
  auto *Linking = llvm::dyn_cast<llvm::orc::ObjectLinkingLayer>(&Layer);
  if (!Linking) {
    return llvm::make_error<llvm::StringError>("unknown JIT object layer",
                                               llvm::inconvertibleErrorCode());
  }
  if (J.getTargetTriple().isOSBinFormatMachO()) {
    return addMachODebuggerSupport(J, *Linking);
  }
#if LLVM_VERSION_MAJOR < 22
  auto Entries = std::make_unique<DebugObjectEntries>();
  auto &EntriesRef = *Entries;
  Linking->addPlugin(std::make_unique<UnregisteringDebugObjectPlugin>(
      J.getExecutionSession(), std::move(Entries), EntriesRef));
  return llvm::Error::success();
#else
  Linking->addPlugin(std::make_unique<ELFDebugObjectPlugin>());
  return llvm::Error::success();
#endif
#endif
#endif
#endif
}

} // namespace WasmEdge::LLVM
