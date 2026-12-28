// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/filesystem.h"
#include "common/spdlog.h"
#include "driver/tool.h"
#include "vm/component_vm.h"
#include "vm/vm.h"

#include <cstdlib>
#include <memory>
#include <string_view>
#include <variant>

using namespace std::literals;

namespace WasmEdge {
namespace Driver {

int InstantiateTool(struct DriverToolOptions &Opt) noexcept {
  std::ios::sync_with_stdio(false);

  Configure Conf = createConfigure(Opt);

  setMemoryPageLimit(Opt, Conf);
  setTableSizeLimit(Opt, Conf);

  Conf.addHostRegistration(HostRegistration::Wasi);

  const auto InputPath = getInputPath(Opt);
  if (!InputPath) {
    return EXIT_FAILURE;
  }

  // Create VM and parse the WASM module or component.
  VM::VM VM(Conf);
  auto Unit = VM.getLoader().parseWasmUnit(*InputPath);
  if (!Unit) {
    return EXIT_FAILURE;
  }

  if (auto *CompAST =
          std::get_if<std::unique_ptr<AST::Component::Component>>(&*Unit)) {
    VM::ComponentVM CompVM(Conf);
    if (!registerLinkedModules(Opt, CompVM)) {
      return EXIT_FAILURE;
    }
    if (auto Result = CompVM.loadWasm(std::move(*CompAST)); !Result) {
      return EXIT_FAILURE;
    }
    if (auto Result = CompVM.validate(); !Result) {
      return EXIT_FAILURE;
    }
    if (auto Result = CompVM.instantiate(); !Result) {
      return EXIT_FAILURE;
    }
  } else {
    const auto &ModAST = std::get<std::unique_ptr<AST::Module>>(*Unit);
    if (auto Result = VM.loadWasm(*ModAST); !Result) {
      return EXIT_FAILURE;
    }
    if (auto Result = VM.validate(); !Result) {
      return EXIT_FAILURE;
    }
    if (!initWasi(Opt, VM, *InputPath) || !registerLinkedModules(Opt, VM)) {
      return EXIT_FAILURE;
    }
    if (auto Result = VM.instantiate(); !Result) {
      return EXIT_FAILURE;
    }
  }

  spdlog::info("Instantiation succeeded."sv);
  return EXIT_SUCCESS;
}

} // namespace Driver
} // namespace WasmEdge
