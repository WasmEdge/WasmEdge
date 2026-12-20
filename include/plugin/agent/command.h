// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

namespace WasmEdge {
namespace Agent {

/// Run the agent command. Argv[0] is "agent".
int command(int Argc, const char *Argv[]) noexcept;

} // namespace Agent
} // namespace WasmEdge
