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

#include "common/defines.h"
#include "common/filesystem.h"
#include "common/hash.h"
#include "common/version.h"
#include "loader/shared_library.h"
#include "po/argument_parser.h"
#include "runtime/instance/component/component.h"
#include "runtime/instance/module.h"
#include "runtime/refheap.h"

#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <shared_mutex>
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
  /// the module could not be added.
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
  };

  // Const value of current plugin API version.
  static inline constexpr const uint32_t CurrentAPIVersion [[maybe_unused]] =
      kPluginCurrentAPIVersion;

  // Static function to load plugins from default paths.
  WASMEDGE_EXPORT static void loadFromDefaultPaths() noexcept;

  // Static function to get default plugin paths.
  static std::vector<std::filesystem::path> getDefaultPluginPaths() noexcept;

  // Static function to load all plugins from given path.
  WASMEDGE_EXPORT static bool load(const std::filesystem::path &Path) noexcept;

  // Static function to register plugin with descriptor. Thread-safe.
  static bool registerPlugin(const PluginDescriptor *Desc) noexcept;

  // Static function to add plugin options from arguments.
  static void addPluginOptions(PO::ArgumentParser &Parser) noexcept;

  // Static function to find loaded plugin by name.
  WASMEDGE_EXPORT static const Plugin *find(std::string_view Name) noexcept;

  // Static function to list loaded plugins.
  static const std::deque<Plugin> &plugins() noexcept;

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

  // Static function to load plugin from file. Thread-safe. Idempotent: a file
  // that has already been loaded in this process is skipped (not re-dlopen'd).
  static bool loadFile(const std::filesystem::path &Path) noexcept;

  // Static function to register plugin with descriptor. The caller must hold
  // the exclusive lock of Mutex.
  static bool unsafeRegisterPlugin(const PluginDescriptor *Desc) noexcept;

  // Static function to register built-in plugins. Thread-safe.
  static void registerBuiltInPlugins() noexcept;

  // Plugin contents.
  std::filesystem::path Path;
  const PluginDescriptor *Desc = nullptr;
  std::shared_ptr<Loader::SharedLibrary> Lib;
  std::vector<PluginModule> ModuleRegistry;
  std::vector<PluginComponent> ComponentRegistry;
  std::unordered_map<std::string_view, std::size_t, Hash::Hash>
      ModuleNameLookup;
  std::unordered_map<std::string_view, std::size_t, Hash::Hash>
      ComponentNameLookup;
};

} // namespace Plugin
} // namespace WasmEdge
