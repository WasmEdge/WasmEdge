// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "driver/tool.h"

#ifdef WASMEDGE_BUILD_AGENT
#include "plugin/agent/command.h"
#else
#include "common/spdlog.h"
#endif

namespace WasmEdge {
namespace Driver {

int AgentTool(int Argc, const char *Argv[]) noexcept {
#ifdef WASMEDGE_BUILD_AGENT
  return Agent::command(Argc, Argv);
#else
  using namespace std::literals;
  static_cast<void>(Argc);
  static_cast<void>(Argv);
  fmt::print(stderr, "this build has no agent support, configure with "
                     "-DWASMEDGE_BUILD_AGENT=ON\n"sv);
  return 2;
#endif
}

} // namespace Driver
} // namespace WasmEdge
