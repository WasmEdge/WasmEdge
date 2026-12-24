// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

// The plug-in of the loader tests. Each library of it links another runtime or
// has one of these macros:
//   LOADER_PLUGIN_C             It has a C descriptor.
//   LOADER_PLUGIN_USES_RUNTIME  A static initializer uses the runtime.

#include "loaderplugin.h"

#include "common/defines.h"
#include "gc/controller.h"
#include "runtime/instance/component/component.h"
#include "runtime/instance/module.h"
#include "runtime/refheap.h"
#include "wasmedge/wasmedge.h"

#include <new>

namespace {

using namespace WasmEdge;

extern LoaderPluginTest::Control Control;

#if defined(LOADER_PLUGIN_C)

WasmEdge_ModuleInstanceContext *create(const WasmEdge_ModuleDescriptor *) {
  ++Control.Creates;
  const auto Name = WasmEdge_StringCreateByCString("loader_module");
  auto *Mod = WasmEdge_ModuleInstanceCreate(Name);
  WasmEdge_StringDelete(Name);
  return Mod;
}

WasmEdge_ModuleDescriptor Modules[]{{"loader_module", "", create}};

WasmEdge_PluginDescriptor Descriptor{
    /* Name */ "loader_plugin",
    /* Description */ "",
    /* APIVersion */ WasmEdge_Plugin_CurrentAPIVersion,
    /* Version */ {0, 1, 0, 0},
    /* ModuleCount */ 1,
    /* ProgramOptionCount */ 0,
    /* ModuleDescriptions */ Modules,
    /* ProgramOptions */ nullptr,
    WasmEdge_Plugin_RuntimeFields,
};

#else

Runtime::Instance::ModuleInstance *
create(const Plugin::PluginModule::ModuleDescriptor *) noexcept {
  ++Control.Creates;
  return new Runtime::Instance::ModuleInstance("loader_module");
}
Runtime::Instance::ComponentInstance *
createComponent(const Plugin::PluginComponent::ComponentDescriptor *) noexcept {
  ++Control.Creates;
  return new Runtime::Instance::ComponentInstance("loader:component");
}

Plugin::PluginModule::ModuleDescriptor Modules[]{{"loader_module", "", create}};
Plugin::PluginComponent::ComponentDescriptor Components[]{
    {"loader:component", "", createComponent}};

Plugin::Plugin::PluginDescriptor Descriptor{
    /* Name */ "loader_plugin",
    /* Description */ "",
    /* APIVersion */ Plugin::Plugin::CurrentAPIVersion,
    /* Version */ {0, 1, 0, 0},
    /* ModuleCount */ 1,
    /* ModuleDescriptions */ Modules,
    /* ComponentCount */ 1,
    /* ComponentDescriptions */ Components,
    /* AddOptions */ nullptr,
};

#endif

const auto DefaultAttach = Descriptor.RuntimeAttach;

uint32_t attach(const void *Envelope) noexcept {
  ++Control.Attaches;
  Control.OnAttach();
  return DefaultAttach(Envelope);
}

void poison() noexcept {
  auto *const Wrong = reinterpret_cast<char *>(uintptr_t{16});
  Descriptor.Name = Wrong;
  Descriptor.ModuleCount = 1U << 10;
  Descriptor.ModuleDescriptions =
      reinterpret_cast<decltype(Descriptor.ModuleDescriptions)>(Wrong);
  Descriptor.RuntimeProbe = nullptr;
  Descriptor.RuntimeAttach = nullptr;
}

const void *getLibraryState() noexcept {
  return WasmEdge_RuntimeGetBoundState();
}

bool hasWorkers() noexcept {
#if defined(LOADER_PLUGIN_USES_RUNTIME)
  return Runtime::RefHeap::getGlobal()->getController()->getWorkerState() ==
         GC::WorkerState::Running;
#else
  return false;
#endif
}

#if defined(LOADER_PLUGIN_USES_RUNTIME)
const bool IsRuntimeUsed = [] {
  auto &Ctrl = *Runtime::RefHeap::getGlobal()->getController();
  Ctrl.collect();
  return Ctrl.tryStartWorkers(true).has_value();
}();
#endif

LoaderPluginTest::Control Control{
    &Descriptor.Name,
    &Descriptor.APIVersion,
    &Descriptor.RuntimeProbe,
    &Descriptor.RuntimeAttach,
    poison,
#if defined(LOADER_PLUGIN_C)
    nullptr,
#else
    &Descriptor,
#endif
    nullptr,
    getLibraryState,
    reinterpret_cast<const void *>(
        static_cast<void *(*)(std::size_t)>(&::operator new)),
    hasWorkers,
    {},
    {},
};

const auto *getDescriptor() {
  ++Control.Descriptors;
  Control.OnDescriptor();
  return &Descriptor;
}

} // namespace

extern "C" WASMEDGE_EXPORT LoaderPluginTest::Control *
getLoaderPluginControl() noexcept;
extern "C" WASMEDGE_EXPORT LoaderPluginTest::Control *
getLoaderPluginControl() noexcept {
  Descriptor.RuntimeAttach = &attach;
  return &Control;
}

#if defined(LOADER_PLUGIN_C)
extern "C" WASMEDGE_CAPI_PLUGIN_EXPORT const WasmEdge_PluginDescriptor *
WasmEdge_Plugin_GetDescriptor(void) {
  return getDescriptor();
}
#else
extern "C" WASMEDGE_EXPORT const Plugin::Plugin::PluginDescriptor *
GetDescriptor();
extern "C" WASMEDGE_EXPORT const Plugin::Plugin::PluginDescriptor *
GetDescriptor() {
  return getDescriptor();
}
extern "C" WASMEDGE_CAPI_PLUGIN_EXPORT const WasmEdge_PluginDescriptor *
WasmEdge_Plugin_GetDescriptor(void) {
  return Control.SecondC;
}

/// The attach hook of earlier releases.
extern "C" WASMEDGE_EXPORT bool
wasmedge_plugin_refheap_attach(void *Heap, void *Types) noexcept;
extern "C" WASMEDGE_EXPORT bool
wasmedge_plugin_refheap_attach(void *Heap, void *Types) noexcept {
  return wasmedge_refheap_attach(Heap, Types);
}
#endif
