// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/configure.h"
#include "common/filesystem.h"
#include "common/spdlog.h"
#include "driver/options.h"
#include "driver/tool.h"
#ifdef WASMEDGE_BUILD_WAT
#include "wast/json.h"
#include "wast/parser.h"
#include "wast/runner.h"
#include "wast/vmcontext.h"
#endif

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace Driver {

#ifdef WASMEDGE_BUILD_WAT
namespace {

// Write Bytes to the file Path. Give false if the file is not written.
bool writeFile(const std::filesystem::path &Path, std::string_view Bytes) {
  // A stream that failed to open is in a failed state, and the close writes
  // the buffer, so the check after the close covers the whole output.
  std::ofstream Out(Path, std::ios::binary);
  Out.write(Bytes.data(), static_cast<std::streamsize>(Bytes.size()));
  Out.close();
  if (!Out) {
    spdlog::error("Failed to write file: {}"sv, u8string(Path));
    return false;
  }
  return true;
}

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

// Write the text modules of Script to the directory Dir as "Stem-NNN.wat".
// Give false if a file is not written.
bool writeTextModules(const WAST::Script &Script,
                      const std::filesystem::path &Dir,
                      const std::string &Stem) {
  std::vector<std::string_view> Modules;
  collectTextModules(Script.Commands, Modules);
  bool IsWritten = true;
  uint32_t ModIdx = 0;
  for (const auto Module : Modules) {
    const auto FileName = fmt::format("{}-{:03}.wat"sv, Stem, ModIdx++);
    if (!writeFile(Dir / u8path(FileName), Module)) {
      IsWritten = false;
    }
  }
  return IsWritten;
}

// Write the JSON form of Script to the directory Dir as "Stem.json", with its
// module files beside it. Give false if the script has no JSON form.
bool writeJson(const WAST::Script &Script, const Configure &Conf,
               const std::filesystem::path &Dir, const std::string &Stem,
               std::string_view SourceName) {
  WAST::JsonWriter Writer(Conf, Dir, Stem);
  const auto Json = Writer.printScript(Script, SourceName);
  if (!Json) {
    spdlog::error("Failed to convert WAST file: {}"sv, SourceName);
    return false;
  }
  return writeFile(Dir / u8path(Stem + ".json"s), *Json);
}

// Set the run mode, the profile, and the limits of the options Opt to Conf.
// Give false for a mode that cannot run a script.
bool setRunConfigure(const struct DriverWastOptions &Opt,
                     Configure &Conf) noexcept {
  RunMode Mode = RunMode::Interpreter;
  if (!Opt.ConfRunMode.value().empty()) {
    const auto Parsed = parseRunModeArg(Opt.ConfRunMode.value());
    if (!Parsed) {
      spdlog::error("Unknown --run-mode value: \"{}\". Valid values: "
                    "interpreter, jit, lazyjit."sv,
                    Opt.ConfRunMode.value());
      return false;
    }
    Mode = *Parsed;
  }
  // The AOT mode takes compiled modules, and a script has none. A fallback
  // to the interpreter would pass for a run of the compiled code.
  if (Mode == RunMode::AOT) {
    spdlog::error("The aot run mode needs compiled modules, which a script "
                  "does not have. Use jit to run the scripts with the "
                  "compiler."sv);
    return false;
  }
#ifndef WASMEDGE_USE_LLVM
  if (Mode != RunMode::Interpreter) {
    spdlog::error("The {} run mode is not in this build, which is without "
                  "LLVM."sv,
                  Opt.ConfRunMode.value());
    return false;
  }
#endif
  Conf.getRuntimeConfigure().setRunMode(Mode);
  if (Mode == RunMode::JIT || Mode == RunMode::LazyJIT) {
    Conf.getCompilerConfigure().setOptimizationLevel(
        CompilerConfigure::OptimizationLevel::O1);
  }

  return setLimitConfigure(Opt, Conf);
}

} // namespace
#endif

int WastTool([[maybe_unused]] struct DriverWastOptions &Opt) noexcept {
  setLoggingLevel(Opt);

#ifdef WASMEDGE_BUILD_WAT
  // The scripts run, unless the options ask for a conversion only.
  const bool IsToJson = Opt.ToJson.value();
  const bool IsToWat = Opt.ToWat.value();
  const bool IsRun = Opt.Run.value() || (!IsToJson && !IsToWat);
  std::optional<std::filesystem::path> OutputDir;
  if (IsToJson || IsToWat) {
    if (Opt.OutDir.value().empty()) {
      spdlog::error("The --to-json and --to-wat options need the output "
                    "directory of the -o option."sv);
      return EXIT_FAILURE;
    }
    OutputDir = getAbsolutePath(Opt.OutDir.value(), "output directory"sv);
    if (!OutputDir) {
      return EXIT_FAILURE;
    }
  } else if (!Opt.OutDir.value().empty()) {
    spdlog::error("The -o option needs the --to-json or the --to-wat "
                  "option."sv);
    return EXIT_FAILURE;
  }

  Configure Conf = createProposalConfigure(Opt);
  setForbiddenPlugins(Opt, Conf);
  if (!setRunConfigure(Opt, Conf)) {
    return EXIT_FAILURE;
  }

  // The runner keeps the failures of a script, and the tool logs them after
  // the script.
  std::vector<std::string> Failures;
  WAST::Runner Runner;
  WAST::setCallbacks<WAST::VMContext>(Runner, Conf);
  Runner.OnFailure = [&Failures](std::string_view File, uint32_t Line,
                                 std::string_view Message) {
    Failures.push_back(fmt::format("{}:{}: {}"sv, File, Line, Message));
  };

  // The engine logs every error that an assertion expects. The logs are off
  // while a script runs, unless the user gives a level.
  const bool IsQuiet = Opt.LogLevel.value().empty();
  const bool IsKeepGoing = Opt.KeepGoing.value();
  uint32_t TotalFiles = 0;
  uint32_t FailedFiles = 0;
  uint32_t SkippedFiles = 0;
  std::set<std::filesystem::path> OutputNames;

  // Handle the script Path. The outputs keep RelPath, the path under the
  // input directory, so two scripts of a directory never write one file.
  auto HandleScript = [&](const std::filesystem::path &Path,
                          const std::filesystem::path &RelPath) {
    ++TotalFiles;
    const auto Script = WAST::Parser().parseScript(Path);
    if (!Script) {
      if (IsKeepGoing) {
        spdlog::warn("Failed to parse WAST file: {}"sv, u8string(Path));
        ++SkippedFiles;
      } else {
        spdlog::error("Failed to parse WAST file: {}"sv, u8string(Path));
        ++FailedFiles;
      }
      return;
    }

    bool IsFailed = false;
    if (OutputDir) {
      // Two inputs can give one name, and the second would replace the files
      // of the first.
      auto OutputName = RelPath;
      OutputName.replace_extension();
      if (!OutputNames.insert(OutputName).second) {
        spdlog::error("The outputs of {} have the names of another script."sv,
                      u8string(Path));
        ++FailedFiles;
        return;
      }
      const auto ScriptDir = *OutputDir / RelPath.parent_path();
      std::error_code Err;
      std::filesystem::create_directories(ScriptDir, Err);
      if (Err) {
        spdlog::error("Failed to create directory: {}"sv, u8string(ScriptDir));
        ++FailedFiles;
        return;
      }
      const std::string Stem = u8string(RelPath.stem());
      if (IsToWat && !writeTextModules(*Script, ScriptDir, Stem)) {
        IsFailed = true;
      }
      if (IsToJson && !writeJson(*Script, Conf, ScriptDir, Stem,
                                 u8string(Path.filename()))) {
        IsFailed = true;
      }
    }

    if (IsRun) {
      if (IsQuiet) {
        Log::setLogOff();
      }
      Runner.runCommands(Script->Commands, Conf, false, u8string(Path));
      if (IsQuiet) {
        Log::setInfoLoggingLevel();
      }
      for (const auto &Failure : Failures) {
        spdlog::error("{}"sv, Failure);
      }
      if (!Failures.empty()) {
        IsFailed = true;
        Failures.clear();
      }
    }
    if (IsFailed) {
      ++FailedFiles;
    }
  };

  // An input is one script, or a directory to search for the scripts.
  for (const auto &Name : Opt.WastNames.value()) {
    const auto InputPath = getAbsolutePath(Name, "input wast"sv);
    if (!InputPath) {
      ++FailedFiles;
      continue;
    }
    std::error_code Err;
    if (std::filesystem::is_directory(*InputPath, Err)) {
      std::filesystem::recursive_directory_iterator It(*InputPath, Err);
      for (; !Err && It != std::filesystem::recursive_directory_iterator();
           It.increment(Err)) {
        std::error_code FileErr;
        if (!It->is_regular_file(FileErr) ||
            It->path().extension() != ".wast") {
          continue;
        }
        // The path is relative by its text, so a link in the input directory
        // cannot lead the output out of the output directory.
        auto RelPath = It->path().lexically_relative(*InputPath);
        if (RelPath.empty() || *RelPath.begin() == "..") {
          RelPath = It->path().filename();
        }
        HandleScript(It->path(), RelPath);
      }
      if (Err) {
        spdlog::error("Failed to read directory \"{}\": {}"sv,
                      u8string(*InputPath), Err.message());
        ++FailedFiles;
      }
    } else if (std::filesystem::is_regular_file(*InputPath, Err)) {
      HandleScript(*InputPath, InputPath->filename());
    } else {
      spdlog::error("Input is not a WAST file or a directory: {}"sv,
                    u8string(*InputPath));
      ++FailedFiles;
    }
  }

  // A run of no script is not a run that passed.
  if (TotalFiles == 0 && FailedFiles == 0) {
    spdlog::error("No WAST file in the inputs."sv);
    return EXIT_FAILURE;
  }
  std::string Summary = fmt::format("Processed {} WAST files, {} failed"sv,
                                    TotalFiles, FailedFiles);
  if (SkippedFiles > 0) {
    Summary += fmt::format(", {} skipped"sv, SkippedFiles);
  }
  spdlog::info("{}."sv, Summary);
  if (FailedFiles > 0) {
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
