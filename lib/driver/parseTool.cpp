// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/configure.h"
#include "common/filesystem.h"
#include "common/spdlog.h"
#include "driver/options.h"
#include "driver/tool.h"
#include "loader/loader.h"
#include "loader/print.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iostream>
#include <optional>
#include <string>

using namespace std::literals;

namespace WasmEdge {
namespace Driver {

int ParseTool(struct DriverToolOptions &Opt) noexcept {
  auto ConfRes = createConfigure(Opt);
  if (!ConfRes) {
    return EXIT_FAILURE;
  }
  const Configure &Conf = *ConfRes;
  const auto InputPath = getInputPath(Opt);
  if (!InputPath) {
    return EXIT_FAILURE;
  }
  std::optional<std::filesystem::path> OutputPath;
  if (!Opt.WatName.value().empty()) {
    OutputPath = getAbsolutePath(Opt.WatName.value(), "output file"sv);
    if (!OutputPath) {
      return EXIT_FAILURE;
    }
  }

  Loader::Loader Loader(Conf);
  auto Res = Loader.parseModule(*InputPath);
  if (!Res) {
    spdlog::error("Failed to parse WASM module."sv);
    return EXIT_FAILURE;
  }

  // Print the module in the text format, a piece at a time. A module that
  // does not print leaves the output as it is.
  Loader::Printer Printer(Conf);
  Printer.setSkeleton(Opt.Skeleton.value());
  Printer.setFoldInstructions(Opt.FoldInstructions.value());
  Printer.setNameUnnamed(Opt.NameUnnamed.value());
  if (!Printer.checkModule(**Res)) {
    spdlog::error("Failed to print WASM module."sv);
    return EXIT_FAILURE;
  }
  if (!OutputPath) {
    // The state of the stream after the flush covers the whole output.
    std::cout.clear();
    const auto Printed = Printer.printModule(**Res, std::cout);
    std::cout.flush();
    if (!Printed || !std::cout) {
      spdlog::error("Failed to write WAT module."sv);
      return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
  }

  // A stream that failed to open is in a failed state, and the close writes
  // the buffer, so the check after the close covers the whole output.
  std::ofstream Out(*OutputPath, std::ios::binary);
  const auto Printed = Printer.printModule(**Res, Out);
  Out.close();
  if (!Printed || !Out) {
    spdlog::error("Failed to write WAT module: {}"sv, u8string(*OutputPath));
    return EXIT_FAILURE;
  }

  return EXIT_SUCCESS;
}

} // namespace Driver
} // namespace WasmEdge
