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
/// The 0.5 agent with start code that loops.
Span<const Byte> loopingAgent();
/// The 0.4 agent whose chats have the label SECRET=SECRET.
Span<const Byte> labellingAgent();
/// An agent whose interfaces are newer than this host.
Span<const Byte> tooNewAgent();
/// An agent whose compact export has another type.
Span<const Byte> wrongCompact();
/// The tool provider of fixtures/providerwat.h, for each line.
Span<const Byte> provider04();
Span<const Byte> provider05();
/// The 0.4 provider whose list fails with the text SECRET.
Span<const Byte> failingProvider();
/// The tools of fixtures/toolswat.h, and the docs package of tools.wit.
Span<const Byte> toolsKit();
Span<const Byte> toolsDocs();

} // namespace AgentTest
} // namespace Agent
} // namespace WasmEdge
