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

#include <array>
#include <cstdlib>
#include <ios>
#include <iterator>
#include <string>
#include <string_view>

using namespace std::literals;

namespace WasmEdge {
namespace Driver {

int ObjdumpTool(struct DriverObjdumpOptions &Opt) noexcept {
  std::ios::sync_with_stdio(false);
  setLoggingLevel(Opt);

  const auto InputPath =
      getAbsolutePath(Opt.WasmName.value(), "input wasm file"sv);
  if (!InputPath) {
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

  // Print the sections in the order of the binary, in the layout of the
  // section headers of wasm-objdump.
  static constexpr std::array<std::string_view, 14> Names = {
      "Custom"sv, "Type"sv,   "Import"sv,    "Function"sv, "Table"sv,
      "Memory"sv, "Global"sv, "Export"sv,    "Start"sv,    "Elem"sv,
      "Code"sv,   "Data"sv,   "DataCount"sv, "Tag"sv};
  std::string Out = fmt::format("{}:  file format wasm 0x1\n\nSections:\n\n"sv,
                                u8string(InputPath->filename()));
  for (const auto &Sec : *Sections) {
    fmt::format_to(std::back_inserter(Out),
                   "{:>9} start={:#010x} end={:#010x} (size={:#010x})"sv,
                   Sec.Id < Names.size() ? Names[Sec.Id] : "Unknown"sv,
                   Sec.ContentOffset, Sec.ContentOffset + Sec.ContentSize,
                   Sec.ContentSize);
    // A custom section starts with its name, the start section holds a
    // function index, and any other known section starts with a count.
    FileMgr Mgr;
    bool IsValid = static_cast<bool>(Mgr.setCode(
        Span<const Byte>(*Data).subspan(Sec.ContentOffset, Sec.ContentSize)));
    if (IsValid && Sec.Id == 0x00U) {
      const auto Name = Mgr.readName();
      IsValid = static_cast<bool>(Name);
      if (IsValid) {
        fmt::format_to(std::back_inserter(Out), " \"{}\""sv, *Name);
      }
    } else if (IsValid && Sec.Id < Names.size()) {
      const auto Num = Mgr.readU32();
      IsValid = static_cast<bool>(Num);
      if (IsValid) {
        fmt::format_to(std::back_inserter(Out), " {}: {}"sv,
                       Sec.Id == 0x08U ? "start"sv : "count"sv, *Num);
      }
    }
    if (!IsValid) {
      spdlog::error("Malformed section at offset {}."sv, Sec.Offset);
      return EXIT_FAILURE;
    }
    Out += '\n';
  }
  fmt::print("{}"sv, Out);

  return EXIT_SUCCESS;
}

} // namespace Driver
} // namespace WasmEdge
