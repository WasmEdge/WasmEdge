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
#include <optional>
#include <string>

using namespace std::literals;

namespace WasmEdge {
namespace Driver {

int ParseTool(struct DriverToolOptions &Opt) noexcept {
  std::ios::sync_with_stdio(false);

  Configure Conf = createConfigure(Opt);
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

  // Print the module in the text format.
  Loader::Printer Printer;
  Printer.setSkeleton(Opt.Skeleton.value());
  Printer.setFoldInstructions(Opt.FoldInstructions.value());
  Printer.setNameUnnamed(Opt.NameUnnamed.value());
  auto Text = Printer.printModule(**Res);
  if (!Text) {
    spdlog::error("Failed to print WASM module."sv);
    return EXIT_FAILURE;
  }
  if (!OutputPath) {
    fmt::print("{}"sv, *Text);
    return EXIT_SUCCESS;
  }

  // A stream that failed to open is in a failed state, and the close writes
  // the buffer, so the check after the close covers the whole output.
  std::ofstream Out(*OutputPath, std::ios::binary);
  Out.write(Text->data(), static_cast<std::streamsize>(Text->size()));
  Out.close();
  if (!Out) {
    spdlog::error("Failed to write WAT module: {}"sv, u8string(*OutputPath));
    return EXIT_FAILURE;
  }

  return EXIT_SUCCESS;
}

} // namespace Driver
} // namespace WasmEdge
