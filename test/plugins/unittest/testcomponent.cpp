// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "plugin/plugin.h"
#include "runtime/instance/component/component.h"

namespace WasmEdge {
namespace Host {
namespace {

class WasmEdgePluginTestComponent
    : public Runtime::Instance::ComponentInstance {
public:
  WasmEdgePluginTestComponent()
      : ComponentInstance("wasmedge:plugintest/component") {}
};

Runtime::Instance::ComponentInstance *
create(const Plugin::PluginComponent::ComponentDescriptor *) noexcept {
  return new WasmEdgePluginTestComponent;
}

Plugin::PluginComponent::ComponentDescriptor CD[]{
    {
        /* Name */ "wasmedge:plugintest/component",
        /* Description */ "This is for the plugin tests in WasmEdge.",
        /* Create */ create,
    },
};

const Plugin::Plugin::PluginDescriptor Descriptor{
    /* Name */ "wasmedge_plugintest_component",
    /* Description */ "",
    /* APIVersion */ Plugin::Plugin::CurrentAPIVersion,
    /* Version */ {0, 10, 0, 0},
    /* ModuleCount */ 0,
    /* ModuleDescriptions */ nullptr,
    /* ComponentCount */ 1,
    /* ComponentDescriptions */ CD,
    /* AddOptions */ nullptr,
};

EXPORT_GET_DESCRIPTOR(Descriptor)

} // namespace
} // namespace Host
} // namespace WasmEdge
