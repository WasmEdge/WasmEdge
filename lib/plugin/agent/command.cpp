// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "plugin/agent/command.h"
#include "common/spdlog.h"
#include "po/argument_parser.h"

#include <cstdlib>

namespace WasmEdge {
namespace Agent {

int command(int Argc, const char *Argv[]) noexcept {
  PO::ArgumentParser Parser;
  if (!Parser.parse(stdout, Argc, Argv)) {
    return 2;
  }
  if (Parser.isHelp()) {
    return EXIT_SUCCESS;
  }
  return EXIT_FAILURE;
}

} // namespace Agent
} // namespace WasmEdge
