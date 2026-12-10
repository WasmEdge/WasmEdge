// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/filesystem.h"
#include "common/spdlog.h"
#include "driver/options.h"
#include "driver/tool.h"
#ifdef WASMEDGE_BUILD_WAT
#include "wast/parser.h"
#endif

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace Driver {

#ifdef WASMEDGE_BUILD_WAT
namespace {

// Append the text modules of Commands to Modules in source order. A thread
// holds its commands in SubCommands, so the function also walks them.
void collectTextModules(const std::vector<WAST::ScriptCommand> &Commands,
                        std::vector<std::string_view> &Modules) {
  for (const auto &Cmd : Commands) {
    if (!Cmd.ModuleSource.empty() && Cmd.ModType == WAST::ModuleType::Text) {
      Modules.push_back(Cmd.ModuleSource);
    }
    collectTextModules(Cmd.SubCommands, Modules);
  }
}

} // namespace
#endif

int Wast2WatTool([[maybe_unused]] struct DriverWast2WatOptions &Opt) noexcept {
  std::ios::sync_with_stdio(false);
  setLoggingLevel(Opt);

#ifdef WASMEDGE_BUILD_WAT
  const auto InputPath = getAbsolutePath(Opt.WastName.value(), "input wast"sv);
  const auto OutputDir =
      getAbsolutePath(Opt.WatDir.value(), "output directory"sv);
  if (!InputPath || !OutputDir) {
    return EXIT_FAILURE;
  }
  const bool KeepGoing = Opt.KeepGoing.value();

  uint32_t TotalFiles = 0;
  uint32_t TotalModules = 0;
  uint32_t ParseErrors = 0;
  uint32_t WriteErrors = 0;

  // Write the text modules of the script Path. The output keeps RelPath, the
  // path under the input directory, so two scripts never write one file.
  auto ExtractModules = [&](const std::filesystem::path &Path,
                            const std::filesystem::path &RelPath) {
    auto Res = WAST::parseWast(Path);
    if (!Res) {
      if (KeepGoing) {
        spdlog::warn("Failed to parse WAST file: {}"sv, u8string(Path));
      } else {
        spdlog::error("Failed to parse WAST file: {}"sv, u8string(Path));
      }
      ++ParseErrors;
      return;
    }
    ++TotalFiles;

    const auto OutDir = *OutputDir / RelPath.parent_path();
    std::error_code Err;
    std::filesystem::create_directories(OutDir, Err);
    if (Err) {
      spdlog::error("Failed to create directory: {}"sv, u8string(OutDir));
      ++WriteErrors;
      return;
    }

    std::vector<std::string_view> Modules;
    collectTextModules(Res->Commands, Modules);
    uint32_t ModIdx = 0;
    for (const auto Module : Modules) {
      auto FileName = RelPath.stem();
      FileName += fmt::format("-{:03}.wat"sv, ModIdx++);
      const auto OutPath = OutDir / FileName;

      // A stream that failed to open is in a failed state, and the close
      // writes the buffer, so the check after it covers the whole output.
      std::ofstream Out(OutPath, std::ios::binary);
      Out.write(Module.data(), static_cast<std::streamsize>(Module.size()));
      Out.close();
      if (!Out) {
        spdlog::error("Failed to write WAT file: {}"sv, u8string(OutPath));
        ++WriteErrors;
        continue;
      }
      ++TotalModules;
    }
  };

  // The input is one script, or a directory to search for the scripts.
  std::error_code Err;
  if (std::filesystem::is_directory(*InputPath, Err)) {
    std::filesystem::recursive_directory_iterator It(*InputPath, Err);
    for (; !Err && It != std::filesystem::recursive_directory_iterator();
         It.increment(Err)) {
      std::error_code FileErr;
      if (!It->is_regular_file(FileErr) || It->path().extension() != ".wast") {
        continue;
      }
      // The path is relative by its text, so a link in the input directory
      // cannot lead the output out of the output directory.
      auto RelPath = It->path().lexically_relative(*InputPath);
      if (RelPath.empty() || *RelPath.begin() == "..") {
        RelPath = It->path().filename();
      }
      ExtractModules(It->path(), RelPath);
    }
    if (Err) {
      spdlog::error("Failed to read directory \"{}\": {}"sv,
                    u8string(*InputPath), Err.message());
      return EXIT_FAILURE;
    }
  } else if (std::filesystem::is_regular_file(*InputPath, Err)) {
    ExtractModules(*InputPath, InputPath->filename());
  } else {
    spdlog::error("Input is not a WAST file or a directory: {}"sv,
                  u8string(*InputPath));
    return EXIT_FAILURE;
  }

  std::string Summary =
      fmt::format("Processed {} WAST files, extracted {} modules"sv, TotalFiles,
                  TotalModules);
  if (ParseErrors > 0) {
    Summary += fmt::format(", {} parse errors"sv, ParseErrors);
  }
  if (WriteErrors > 0) {
    Summary += fmt::format(", {} write errors"sv, WriteErrors);
  }
  spdlog::info("{}."sv, Summary);
  if (WriteErrors > 0 || (ParseErrors > 0 && !KeepGoing)) {
    return EXIT_FAILURE;
  }

  return EXIT_SUCCESS;
#else
  spdlog::error("WAST script format is not in this build."sv);

  return EXIT_FAILURE;
#endif
}

} // namespace Driver
} // namespace WasmEdge
