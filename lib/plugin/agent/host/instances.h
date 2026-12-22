// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "host/host.h"
#include "runtime/instance/component/component.h"
#include "wit/lines.h"

#include <memory>
#include <vector>

namespace WasmEdge {
namespace Agent {

/// The cosmonic:agent instances of the line L over Host, in this order:
/// inference-types, tool-types, models, chat, tools, session, run-types.
/// They form one instance tree under inference-types.
template <typename L>
std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newLineInstances(AgentHost &Host);

extern template std::vector<
    std::unique_ptr<Runtime::Instance::ComponentInstance>>
newLineInstances<Line04>(AgentHost &Host);
extern template std::vector<
    std::unique_ptr<Runtime::Instance::ComponentInstance>>
newLineInstances<Line05>(AgentHost &Host);

/// inference-types and tool-types of the line L, as one instance tree.
template <typename L>
std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newTypeInstances();

extern template std::vector<
    std::unique_ptr<Runtime::Instance::ComponentInstance>>
newTypeInstances<Line04>();
extern template std::vector<
    std::unique_ptr<Runtime::Instance::ComponentInstance>>
newTypeInstances<Line05>();

} // namespace Agent
} // namespace WasmEdge
