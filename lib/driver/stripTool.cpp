// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/filesystem.h"
#include "common/span.h"
#include "common/spdlog.h"
#include "common/types.h"
#include "driver/options.h"
#include "driver/tool.h"
#include "loader/filemgr.h"
#include "loader/loader.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <ios>
#include <string_view>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace Driver {

int StripTool(struct DriverStripOptions &Opt) noexcept {
  std::ios::sync_with_stdio(false);
  setLoggingLevel(Opt);

  const auto InputPath =
      getAbsolutePath(Opt.WasmName.value(), "input wasm file"sv);
  const auto OutputPath = getAbsolutePath(Opt.OutName.value(), "output file"sv);
  if (!InputPath || !OutputPath) {
    return EXIT_FAILURE;
  }
  const auto Data = Loader::Loader::loadFile(*InputPath);
  if (!Data) {
    spdlog::error("Failed to load WASM module."sv);
    return EXIT_FAILURE;
  }
  const auto Sections = scanSections(*Data);
  if (!Sections) {
    return EXIT_FAILURE;
  }

  // Tell if the custom section of the name Name goes. Without an option, the
  // sections that a module needs to link, to run, or to name its parts stay.
  const auto &Deleted = Opt.Delete.value();
  auto IsStripped = [&Opt, &Deleted](std::string_view Name) {
    if (Opt.All.value()) {
      return true;
    }
    if (!Deleted.empty()) {
      return std::find(Deleted.begin(), Deleted.end(), Name) != Deleted.end();
    }
    return Name != "name"sv && Name != "dylink.0"sv && Name != "wasmedge"sv &&
           Name.substr(0, 15) != "component-type:"sv;
  };

  // Copy the header and the bytes of each section that stays.
  std::vector<Byte> Out(Data->begin(), Data->begin() + 8);
  uint32_t RemovedCount = 0;
  for (const auto &Sec : *Sections) {
    const auto Bytes = Span<const Byte>(*Data).subspan(
        Sec.Offset, Sec.ContentOffset + Sec.ContentSize - Sec.Offset);
    if (Sec.Id == 0x00U) {
      // A custom section starts with its name.
      FileMgr Mgr;
      if (!Mgr.setCode(Bytes.subspan(Sec.ContentOffset - Sec.Offset))) {
        return EXIT_FAILURE;
      }
      const auto Name = Mgr.readName();
      if (!Name) {
        spdlog::error("Malformed section at offset {}."sv, Sec.Offset);
        return EXIT_FAILURE;
      }
      if (IsStripped(*Name)) {
        ++RemovedCount;
        continue;
      }
    }
    Out.insert(Out.end(), Bytes.begin(), Bytes.end());
  }

  // A stream that failed to open is in a failed state, and the close writes
  // the buffer, so the check after the close covers the whole output.
  std::ofstream File(*OutputPath, std::ios::binary);
  File.write(reinterpret_cast<const char *>(Out.data()),
             static_cast<std::streamsize>(Out.size()));
  File.close();
  if (!File) {
    spdlog::error("Failed to write WASM module: {}"sv, u8string(*OutputPath));
    return EXIT_FAILURE;
  }
  spdlog::info("Removed {} custom sections."sv, RemovedCount);

  return EXIT_SUCCESS;
}

} // namespace Driver
} // namespace WasmEdge
