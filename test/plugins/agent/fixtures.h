// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "common/span.h"
#include "common/types.h"

namespace WasmEdge {
namespace Agent {
namespace AgentTest {

/// The agent of fixtures/agentwat.h, for each line.
Span<const Byte> agentFixture04();
Span<const Byte> agentFixture05();
/// An agent whose interfaces are newer than this host.
Span<const Byte> tooNewAgent();
/// An agent whose compact export has another type.
Span<const Byte> wrongCompact();

} // namespace AgentTest
} // namespace Agent
} // namespace WasmEdge
