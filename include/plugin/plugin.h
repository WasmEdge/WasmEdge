// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/plugin/plugin.h - Plugin class definition ----------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file defines the Plugin class.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/abi_fingerprint.h"
#include "common/defines.h"
#include "common/filesystem.h"
#include "common/hash.h"
#include "common/version.h"
#include "po/argument_parser.h"
#include "runtime/instance/component/component.h"
#include "runtime/instance/module.h"
#include "runtime/refheap.h"
#include "runtime/sharedstate.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <utility>
#include <vector>

#define EXPORT_GET_DESCRIPTOR(Descriptor)                                      \
  extern "C" WASMEDGE_EXPORT decltype(&Descriptor) GetDescriptor();            \
  extern "C" WASMEDGE_EXPORT decltype(&Descriptor) GetDescriptor() {           \
    return &Descriptor;                                                        \
  }                                                                            \
  extern "C" WASMEDGE_EXPORT bool wasmedge_plugin_refheap_attach(              \
      void *Heap, void *Types) noexcept;                                       \
  extern "C" WASMEDGE_EXPORT bool wasmedge_plugin_refheap_attach(              \
      void *Heap, void *Types) noexcept {                                      \
    return wasmedge_refheap_attach(Heap, Types);                               \
  }

namespace WasmEdge {
namespace Plugin {

/// Marks one load of plug-in modules or components by a VM on the calling
/// thread. The things that a VM makes in one load are a set. Scopes can nest.
class LoadScope {
public:
  LoadScope() noexcept : LoadScope(getIds()) {}
  ~LoadScope() noexcept { getIds().Current = Outer; }
  LoadScope(const LoadScope &) = delete;
  LoadScope &operator=(const LoadScope &) = delete;

  /// Id of the innermost load on the calling thread, or 0 outside of a load.
  /// Each load has an id of its own in the process.
  static uint64_t getId() noexcept { return getIds().Current; }

private:
  struct Ids {
    /// Of the calling thread.
    uint64_t &Current;
    /// The newest id of the process.
    std::atomic<uint64_t> &Last;
  };

  explicit LoadScope(const Ids &I) noexcept
      : Outer(std::exchange(
            I.Current, I.Last.fetch_add(1, std::memory_order_relaxed) + 1)) {}

  /// Each access uses this function, because a program can have a second copy
  /// of the runtime that replaces it.
  WASMEDGE_EXPORT static Ids getIds() noexcept;

  const uint64_t Outer;
};

class PluginModule {
public:
  PluginModule(const PluginModule &) = delete;
  PluginModule &operator=(const PluginModule &) = delete;
  PluginModule(PluginModule &&) noexcept = default;
  PluginModule &operator=(PluginModule &&) noexcept = default;

  struct ModuleDescriptor {
    const char *Name;
    const char *Description;
    Runtime::Instance::ModuleInstance *(*Create)(
        const ModuleDescriptor *) noexcept;
  };

  constexpr PluginModule() noexcept {}

  constexpr const char *name() const noexcept {
    assuming(Desc);
    return Desc->Name;
  }

  constexpr const char *description() const noexcept {
    assuming(Desc);
    return Desc->Description;
  }

  /// Create the module. Returns null and logs the error if a host function of
  /// the module could not be added. A VM can create modules while those of an
  /// earlier set still exist, so a plug-in must not tie a state to the process
  /// if a new VM or a cleanup must start clean. `LoadScope::getId` tells which
  /// modules are of one set.
  WASMEDGE_EXPORT std::unique_ptr<Runtime::Instance::ModuleInstance>
  create() const noexcept;

private:
  const ModuleDescriptor *Desc = nullptr;

  constexpr explicit PluginModule(const ModuleDescriptor *D) noexcept
      : Desc(D) {}
  friend class Plugin;
};

class PluginComponent {
public:
  PluginComponent(const PluginComponent &) = delete;
  PluginComponent &operator=(const PluginComponent &) = delete;
  PluginComponent(PluginComponent &&) noexcept = default;
  PluginComponent &operator=(PluginComponent &&) noexcept = default;

  struct ComponentDescriptor {
    const char *Name;
    const char *Description;
    Runtime::Instance::ComponentInstance *(*Create)(
        const ComponentDescriptor *) noexcept;
  };

  constexpr PluginComponent() noexcept {}

  constexpr const char *name() const noexcept {
    assuming(Desc);
    return Desc->Name;
  }

  constexpr const char *description() const noexcept {
    assuming(Desc);
    return Desc->Description;
  }

  std::unique_ptr<Runtime::Instance::ComponentInstance>
  create() const noexcept {
    assuming(Desc);
    return std::unique_ptr<Runtime::Instance::ComponentInstance>(
        Desc->Create(Desc));
  }

private:
  const ComponentDescriptor *Desc = nullptr;

  constexpr explicit PluginComponent(const ComponentDescriptor *D) noexcept
      : Desc(D) {}
  friend class Plugin;
};

class Plugin {
public:
  struct VersionData {
    uint32_t Major;
    uint32_t Minor;
    uint32_t Patch;
    uint32_t Build;
  };
  struct PluginDescriptor {
    const char *Name;
    const char *Description;
    uint32_t APIVersion;
    VersionData Version;
    size_t ModuleCount;
    PluginModule::ModuleDescriptor *ModuleDescriptions;
    size_t ComponentCount = 0;
    PluginComponent::ComponentDescriptor *ComponentDescriptions = nullptr;
    void (*AddOptions)(const PluginDescriptor *D,
                       PO::ArgumentParser &Parser) noexcept;

    // The fields below describe the code of the plugin. Keep their default
    // values, which the compiler of the plugin makes.

    /// Returns the address of the state that the runtime of the plugin uses.
    const void *(*RuntimeProbe)() noexcept = &Runtime::getBoundState;
    /// Makes the runtime of the plugin use the state of the host. The loader
    /// calls it only if the probe gives another state than that of the host.
    uint32_t (*RuntimeAttach)(const void *Envelope) noexcept =
        &wasmedge_plugin_runtime_attach_v1;
    uint64_t Fingerprint = getABIFingerprint();
    AllocationDomain (*Allocation)() noexcept = &getAllocationDomain;
  };

  // Const value of current plugin API version.
  static inline constexpr const uint32_t CurrentAPIVersion [[maybe_unused]] =
      kPluginCurrentAPIVersion;

  // Static function to load plugins from default paths.
  WASMEDGE_EXPORT static void loadFromDefaultPaths() noexcept;

  // Static function to get default plugin paths.
  static std::vector<std::filesystem::path> getDefaultPluginPaths() noexcept;

  /// Load the plugin at `Path`, or each plugin under the directory `Path`.
  /// Returns whether a plugin of them is available. Thread-safe.
  ///
  /// The loader refuses a plugin whose API version, copy of the runtime, C++
  /// ABI, or C++ allocator does not fit, and logs the reason. Such a file stays
  /// refused, by any path. The path of an accepted file stays accepted with no
  /// other check. The loader never unloads a library that it opened, also if it
  /// refuses the plugin.
  ///
  /// The call can wait for another thread that loads the same file. It fails
  /// instead if the calling thread loads a plugin itself, holds a lock of a VM,
  /// or runs a finalizer. `GetDescriptor` and the functions of the descriptor
  /// that the loader calls must not use a VM or an executor.
  WASMEDGE_EXPORT static bool load(const std::filesystem::path &Path) noexcept;

  /// Register the plugin of a descriptor after the checks of `load`. Returns
  /// false if the plugin is refused or its name is taken. Thread-safe.
  static bool registerPlugin(const PluginDescriptor *Desc) noexcept;

  // Static function to add plugin options from arguments.
  static void addPluginOptions(PO::ArgumentParser &Parser) noexcept;

  // Static function to find loaded plugin by name.
  WASMEDGE_EXPORT static const Plugin *find(std::string_view Name) noexcept;

  /// The loaded plugins. Do not use the list while another thread can load a
  /// plugin. `getPlugins` has no such limit.
  static const std::deque<Plugin> &plugins() noexcept;

  /// Number of the plugins that are loaded now. It never decreases.
  /// Thread-safe.
  static std::size_t getPluginCount() noexcept;

  /// The plugin with this index in the order of the loads, or null if there are
  /// not so many plugins. The pointer stays valid. Thread-safe.
  static const Plugin *getPlugin(std::size_t Index) noexcept;

  /// The plugins that are loaded now, in the order of their loads. The pointers
  /// stay valid. Throws std::bad_alloc if there is no memory. Thread-safe.
  static std::vector<const Plugin *> getPlugins();

  Plugin(const Plugin &) = delete;
  Plugin &operator=(const Plugin &) = delete;
  Plugin(Plugin &&) noexcept = default;
  Plugin &operator=(Plugin &&) noexcept = default;

  Plugin() noexcept = default;
  explicit Plugin(const PluginDescriptor *D) noexcept;

  constexpr const char *name() const noexcept {
    assuming(Desc);
    return Desc->Name;
  }

  constexpr const char *description() const noexcept {
    assuming(Desc);
    return Desc->Description;
  }

  constexpr VersionData version() const noexcept {
    assuming(Desc);
    return Desc->Version;
  }

  void registerOptions(PO::ArgumentParser &Parser) const noexcept {
    assuming(Desc);
    if (Desc->AddOptions) {
      Desc->AddOptions(Desc, Parser);
    }
  }

  Span<const PluginModule> modules() const noexcept {
    assuming(Desc);
    return ModuleRegistry;
  }
  Span<const PluginComponent> components() const noexcept {
    assuming(Desc);
    return ComponentRegistry;
  }

  WASMEDGE_EXPORT const PluginModule *
  findModule(std::string_view Name) const noexcept;

  WASMEDGE_EXPORT const PluginComponent *
  findComponent(std::string_view Name) const noexcept;

  std::filesystem::path path() const noexcept { return Path; }

private:
  // Guards PluginRegistry / PluginNameLookup.
  static std::shared_mutex Mutex;
  // std::deque (not std::vector) so that pointers/references returned by find()
  // and plugins() remain valid even when more plugins are appended later.
  static std::deque<Plugin> PluginRegistry;
  static std::unordered_map<std::string_view, std::size_t, Hash::Hash>
      PluginNameLookup;

  /// The checks and the registration of a plugin.
  struct Registrar;

  // Static function to register built-in plugins. Thread-safe.
  static void registerBuiltInPlugins() noexcept;

  // Plugin contents.
  std::filesystem::path Path;
  const PluginDescriptor *Desc = nullptr;
  std::vector<PluginModule> ModuleRegistry;
  std::vector<PluginComponent> ComponentRegistry;
  std::unordered_map<std::string_view, std::size_t, Hash::Hash>
      ModuleNameLookup;
  std::unordered_map<std::string_view, std::size_t, Hash::Hash>
      ComponentNameLookup;
};

} // namespace Plugin
} // namespace WasmEdge
