// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/configure.h"
#include "common/defines.h"
#include "common/filesystem.h"
#include "common/spdlog.h"
#include "common/version.h"
#include "driver/compiler.h"
#include "driver/options.h"
#include "loader/loader.h"
#include "validator/validator.h"
#include "llvm/codegen.h"
#include "llvm/compiler.h"
#include <array>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Driver {

std::string_view optimizationLevelNames() noexcept {
  static const std::string Names = []() {
    std::string Result;
    for (const auto &[Name, Level] : OptimizationLevels) {
      if (!Result.empty()) {
        Result += ", ";
      }
      Result += Name;
    }
    return Result;
  }();
  return Names;
}

std::string_view optimizationLevelHelp() noexcept {
  static const std::string Help = "Optimization level, one of " +
                                  std::string(optimizationLevelNames()) + ".";
  return Help;
}

#ifdef WASMEDGE_USE_LLVM
int compileModule(const Configure &Conf, Span<const Byte> Data,
                  const std::filesystem::path &OutputPath) noexcept {
  using namespace std::literals;

  LLVM::Compiler Compiler(Conf);
  if (auto Res = Compiler.checkConfigure(); !Res) {
    const auto Err = static_cast<uint32_t>(Res.error());
    spdlog::error("Compiler Configure failed. Error code: {}"sv, Err);
    return EXIT_FAILURE;
  }

  Loader::Loader Loader(Conf);
  Loader::Loader::CompileInput Input;
  if (auto Res = Loader.parseCompileInput(Data)) {
    Input = std::move(*Res);
  } else {
    const auto Err = static_cast<uint32_t>(Res.error());
    spdlog::error("Parse Module failed. Error code: {}"sv, Err);
    return EXIT_FAILURE;
  }
  if (Input.Component) {
    Validator::Validator ValidatorEngine(Conf);
    if (auto Res = ValidatorEngine.validate(*Input.Component); !Res) {
      const auto Err = static_cast<uint32_t>(Res.error());
      spdlog::error("Validate Component failed. Error code: {}"sv, Err);
      return EXIT_FAILURE;
    }

    LLVM::CodeGen CodeGen(Conf);
    if (auto Res = Compiler.compile(*Input.Component); !Res) {
      const auto Err = static_cast<uint32_t>(Res.error());
      spdlog::error("Compilation failed. Error code: {}"sv, Err);
      return EXIT_FAILURE;
    } else if (auto Res2 = CodeGen.codegen(Data, *Input.Component,
                                           std::move(*Res), OutputPath);
               !Res2) {
      const auto Err = static_cast<uint32_t>(Res2.error());
      spdlog::error("Code Generation failed. Error code: {}"sv, Err);
      return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
  }
  auto &Module = Input.Module;

  {
    Validator::Validator ValidatorEngine(Conf);
    if (auto Res = ValidatorEngine.validate(*Module); !Res) {
      const auto Err = static_cast<uint32_t>(Res.error());
      spdlog::error("Validate Module failed. Error code: {}"sv, Err);
      return EXIT_FAILURE;
    }
  }

  if (auto Res = Loader.compileBinary(Input)) {
    Data = *Res;
  } else {
    const auto Err = static_cast<uint32_t>(Res.error());
    spdlog::error("Serialize Module failed. Error code: {}"sv, Err);
    return EXIT_FAILURE;
  }

  LLVM::CodeGen CodeGen(Conf);
  if (auto Res = Compiler.compile(*Module,
                                  WasmEdge::LLVM::Compiler::Consumer::CodeGen);
      !Res) {
    const auto Err = static_cast<uint32_t>(Res.error());
    spdlog::error("Compilation failed. Error code: {}"sv, Err);
    return EXIT_FAILURE;
  } else if (auto Res2 = CodeGen.codegen(Data, std::move(*Res), OutputPath);
             !Res2) {
    const auto Err = static_cast<uint32_t>(Res2.error());
    spdlog::error("Code Generation failed. Error code: {}"sv, Err);
    return EXIT_FAILURE;
  }

  return EXIT_SUCCESS;
}
#endif

int Compiler([[maybe_unused]] struct DriverCompilerOptions &Opt) noexcept {
  using namespace std::literals;

  std::ios::sync_with_stdio(false);
  setLoggingLevel(Opt);

#ifdef WASMEDGE_USE_LLVM

  Configure Conf = createProposalConfigure(Opt);
  if (Opt.PropComponent.value() || Opt.PropAll.value()) {
    Conf.addProposal(Proposal::Component);
    spdlog::warn("component model is enabled, this is experimental."sv);
  }
  if (Opt.EnableWAT.value()) {
    Conf.setEnableWAT(true);
#ifdef WASMEDGE_BUILD_WAT
    spdlog::warn("WAT text format input is enabled, this is experimental."sv);
#else
    spdlog::warn("WAT text format input is not in this build. The option "
                 "has no effect."sv);
#endif
  }

  auto Level = findOptimizationLevel(Opt.PropOptimizationLevel.value());
  if (!Level) {
    spdlog::warn("Unknown --optimize value: \"{}\"; using {}. Valid values: "
                 "{}."sv,
                 Opt.PropOptimizationLevel.value(), DefaultOptimizationLevel,
                 optimizationLevelNames());
    Level = findOptimizationLevel(DefaultOptimizationLevel);
  }
  Conf.getCompilerConfigure().setOptimizationLevel(*Level);

  // Set interpreter run mode here so the loader reads function bodies fully
  // (the AOT compiler needs the parsed instructions, not AOT symbols).
  Conf.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::Interpreter);

  const auto InputPath =
      getAbsolutePath(Opt.WasmName.value(), "input wasm file"sv);
  const auto OutputPath = getAbsolutePath(Opt.SoName.value(), "output file"sv);
  if (!InputPath || !OutputPath) {
    return EXIT_FAILURE;
  }

  std::vector<Byte> Data;
  if (auto Res = Loader::Loader(Conf).loadFile(*InputPath)) {
    Data = std::move(*Res);
  } else {
    const auto Err = static_cast<uint32_t>(Res.error());
    spdlog::error("Load failed. Error code: {}"sv, Err);
    return EXIT_FAILURE;
  }

  if (Opt.ConfDumpIR.value()) {
    Conf.getCompilerConfigure().setDumpIR(true);
  }
  if (Opt.ConfInterruptible.value()) {
    Conf.getCompilerConfigure().setInterruptible(true);
  }
  if (Opt.ConfDebugInfo.value()) {
    Conf.getCompilerConfigure().setDebugInfo(true);
  }
  setStatisticsConfigure(Opt, Conf);
  if (Opt.ConfGenericBinary.value()) {
    Conf.getCompilerConfigure().setGenericBinary(true);
  }
  if (Opt.ConfNativeLinker.value()) {
    Conf.getCompilerConfigure().setNativeLinker(true);
  }
  if (u8string(OutputPath->extension()) == WASMEDGE_LIB_EXTENSION) {
    Conf.getCompilerConfigure().setOutputFormat(
        CompilerConfigure::OutputFormat::Native);
  }

  return compileModule(Conf, Data, *OutputPath);
#else
  spdlog::error("Compilation is not supported!"sv);

  return EXIT_FAILURE;
#endif
}

} // namespace Driver
} // namespace WasmEdge
