// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/driver/compiler.h - Compiler entry point -----------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the entry point for the compiler executable.
///
//===----------------------------------------------------------------------===//
#pragma once
#include "common/configure.h"
#include "common/span.h"
#include "common/types.h"
#include "driver/options.h"
#include "po/argument_parser.h"
#include <array>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

namespace WasmEdge {
namespace Driver {

/// Values of the --optimize option and the levels that they select.
inline constexpr std::array<
    std::pair<std::string_view, CompilerConfigure::OptimizationLevel>, 7>
    OptimizationLevels{{{"0", CompilerConfigure::OptimizationLevel::O0},
                        {"1", CompilerConfigure::OptimizationLevel::O1},
                        {"2", CompilerConfigure::OptimizationLevel::O2},
                        {"3", CompilerConfigure::OptimizationLevel::O3},
                        {"s", CompilerConfigure::OptimizationLevel::Os},
                        {"z", CompilerConfigure::OptimizationLevel::Oz},
                        {"g", CompilerConfigure::OptimizationLevel::Og}}};

/// Default value of the --optimize option.
inline constexpr std::string_view DefaultOptimizationLevel = "2";

constexpr bool hasOptimizationLevel(std::string_view Name) noexcept {
  for (const auto &Level : OptimizationLevels) {
    if (Level.first == Name) {
      return true;
    }
  }
  return false;
}
static_assert(hasOptimizationLevel(DefaultOptimizationLevel),
              "the default --optimize value must be in OptimizationLevels");

/// The values of OptimizationLevels as a comma-separated list.
std::string_view optimizationLevelNames() noexcept;

/// Help text of the --optimize option.
std::string_view optimizationLevelHelp() noexcept;

using namespace std::literals;

struct DriverCompilerOptions : public DriverProposalOptions,
                               public DriverStatisticsOptions,
                               public DriverLoggingOptions {
  DriverCompilerOptions()
      : WasmName(PO::Description("Wasm file"sv), PO::MetaVar("WASM"sv)),
        SoName(PO::Description("Wasm so file"sv), PO::MetaVar("WASM_SO"sv)),
        ConfGenericBinary(PO::Description("Generate a generic binary"sv)),
        ConfDumpIR(
            PO::Description("Dump LLVM IR to `wasm.ll` and `wasm-opt.ll`."sv)),
        ConfInterruptible(PO::Description("Generate a interruptible binary"sv)),
        ConfDebugInfo(PO::Description(
            "Generate native debug info from the DWARF sections of the "
            "module. Only the native shared library output keeps it. The "
            "universal wasm output ignores the option."sv)),
        PropOptimizationLevel(
            PO::Description(optimizationLevelHelp()),
            PO::DefaultValue(std::string(DefaultOptimizationLevel))),
        EnableWAT(PO::Description(
            "Enable WAT text format input, this is experimental"sv)) {}

  PO::Option<std::string> WasmName;
  PO::Option<std::string> SoName;
  PO::Option<PO::Toggle> ConfGenericBinary;
  PO::Option<PO::Toggle> ConfDumpIR;
  PO::Option<PO::Toggle> ConfInterruptible;
  PO::Option<PO::Toggle> ConfDebugInfo;
  PO::Option<std::string> PropOptimizationLevel;
  PO::Option<PO::Toggle> EnableWAT;

  void addOptions(PO::ArgumentParser &Parser) noexcept {
    addLoggingOptions(Parser);
    Parser.add_option(WasmName)
        .add_option(SoName)
        .add_option("dump"sv, ConfDumpIR)
        .add_option("interruptible"sv, ConfInterruptible)
        .add_option("debug-info"sv, ConfDebugInfo);
    addStatisticsOptions(Parser);
    Parser.add_option("generic-binary"sv, ConfGenericBinary);
    addProposalOptions(Parser);
    Parser.add_option("optimize"sv, PropOptimizationLevel)
        .add_option("enable-wat"sv, EnableWAT);
  }
};

int compileModule(const Configure &Conf, Span<const Byte> Data,
                  const std::filesystem::path &OutputPath) noexcept;

int Compiler(struct DriverCompilerOptions &Opt) noexcept;

} // namespace Driver
} // namespace WasmEdge
