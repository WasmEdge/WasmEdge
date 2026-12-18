// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/configure.h"
#include "common/errinfo.h"
#include "common/filesystem.h"
#include "common/spdlog.h"
#include "driver/options.h"
#include "driver/tool.h"
#include "loader/loader.h"
#include "loader/serialize.h"
#ifdef WASMEDGE_BUILD_WAT
#include "wat/parser.h"
#endif

#include <cstdlib>
#include <fstream>
#include <ios>
#include <utility>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace Driver {

int EncodeTool([[maybe_unused]] struct DriverEncodeOptions &Opt) noexcept {
  std::ios::sync_with_stdio(false);
  setLoggingLevel(Opt);

#ifdef WASMEDGE_BUILD_WAT
  const Configure Conf = createProposalConfigure(Opt);
  const auto InputPath =
      getAbsolutePath(Opt.WatName.value(), "input wat file"sv);
  const auto OutputPath =
      getAbsolutePath(Opt.WasmName.value(), "output file"sv);
  if (!InputPath || !OutputPath) {
    return EXIT_FAILURE;
  }

  std::vector<Byte> Data;
  if (auto Res = Loader::Loader::loadFile(*InputPath)) {
    Data = std::move(*Res);
  } else {
    spdlog::error("Failed to load WAT module."sv);
    return EXIT_FAILURE;
  }

  // Parse the text, and serialize the module without a validation.
  auto Mod = WAT::Parser(Conf).parseModule(Data);
  if (!Mod) {
    spdlog::error(Mod.error());
    spdlog::error(ErrInfo::InfoFile(*InputPath));
    spdlog::error("Failed to parse WAT module."sv);
    return EXIT_FAILURE;
  }
  const Loader::Serializer Serializer;
  auto Bin = Serializer.serializeModule(*Mod);
  if (!Bin) {
    spdlog::error("Failed to serialize WASM module."sv);
    return EXIT_FAILURE;
  }

  // A stream that failed to open is in a failed state, and the close writes
  // the buffer, so the check after the close covers the whole output.
  std::ofstream Out(*OutputPath, std::ios::binary);
  Out.write(reinterpret_cast<const char *>(Bin->data()),
            static_cast<std::streamsize>(Bin->size()));
  Out.close();
  if (!Out) {
    spdlog::error("Failed to write WASM module: {}"sv, u8string(*OutputPath));
    return EXIT_FAILURE;
  }

  return EXIT_SUCCESS;
#else
  spdlog::error("WAT text format is not in this build."sv);

  return EXIT_FAILURE;
#endif
}

} // namespace Driver
} // namespace WasmEdge
