// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/configure.h"
#include "common/filesystem.h"
#include "common/spdlog.h"
#include "driver/options.h"
#include "driver/tool.h"
#ifdef WASMEDGE_BUILD_WAT
#include "wast/parser.h"
#include "wast/runner.h"
#include "wast/vmcontext.h"
#endif

#include <cstdint>
#include <cstdlib>
#include <ios>
#include <string>
#include <string_view>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace Driver {

int WastTool([[maybe_unused]] struct DriverWastOptions &Opt) noexcept {
  std::ios::sync_with_stdio(false);
  setLoggingLevel(Opt);

#ifdef WASMEDGE_BUILD_WAT
  Configure Conf = createProposalConfigure(Opt);
  // The loader takes the text modules of a script.
  Conf.setEnableWAT(true);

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
  uint32_t FailedFiles = 0;
  for (const auto &Name : Opt.WastNames.value()) {
    const auto InputPath = getAbsolutePath(Name, "input wast file"sv);
    if (!InputPath) {
      ++FailedFiles;
      continue;
    }
    const auto Script = WAST::parseWast(*InputPath);
    if (!Script) {
      spdlog::error("Failed to parse WAST file: {}"sv, u8string(*InputPath));
      ++FailedFiles;
      continue;
    }

    if (IsQuiet) {
      Log::setLogOff();
    }
    Runner.runCommands(Script->Commands, Conf, false, u8string(*InputPath));
    if (IsQuiet) {
      Log::setInfoLoggingLevel();
    }
    for (const auto &Failure : Failures) {
      spdlog::error("{}"sv, Failure);
    }
    if (!Failures.empty()) {
      ++FailedFiles;
      Failures.clear();
    }
  }

  spdlog::info("Ran {} WAST files, {} failed."sv, Opt.WastNames.value().size(),
               FailedFiles);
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
