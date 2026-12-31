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
#include "driver/tool.h"
#include "po/argument_parser.h"
#include <array>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace WasmEdge {
namespace Driver {

inline constexpr std::array<
    std::pair<std::string_view, CompilerConfigure::OptimizationLevel>, 7>
    OptimizationLevels{{{"0", CompilerConfigure::OptimizationLevel::O0},
                        {"1", CompilerConfigure::OptimizationLevel::O1},
                        {"2", CompilerConfigure::OptimizationLevel::O2},
                        {"3", CompilerConfigure::OptimizationLevel::O3},
                        {"s", CompilerConfigure::OptimizationLevel::Os},
                        {"z", CompilerConfigure::OptimizationLevel::Oz},
                        {"g", CompilerConfigure::OptimizationLevel::Og}}};

inline constexpr std::string_view DefaultOptimizationLevel = "2";

constexpr std::optional<CompilerConfigure::OptimizationLevel>
findOptimizationLevel(std::string_view Name) noexcept {
  for (const auto &Level : OptimizationLevels) {
    if (Level.first == Name) {
      return Level.second;
    }
  }
  return std::nullopt;
}
static_assert(findOptimizationLevel(DefaultOptimizationLevel).has_value(),
              "the default --optimize value must be in OptimizationLevels");

std::string_view optimizationLevelNames() noexcept;

std::string_view optimizationLevelHelp() noexcept;

using namespace std::literals;

struct DriverCompilerOptions : public DriverProposalOptions,
                               public DriverStatisticsOptions,
                               public DriverLoggingOptions {
  DriverCompilerOptions()
      : WasmName(PO::Description("Wasm file"sv), PO::MetaVar("WASM"sv)),
        SoName(PO::Description("Wasm so file"sv), PO::MetaVar("WASM_SO"sv)),
        ConfGenericBinary(PO::Description("Generate a generic binary"sv)),
        ConfDumpIR(PO::Description(
            "Dump LLVM IR to `wasm.ll` and `wasm-opt.ll`, and the unlinked "
            "object to `wasm.o`, in the current directory."sv)),
        ConfInterruptible(PO::Description("Generate a interruptible binary"sv)),
        ConfDebugInfo(PO::Description(
            "Generate native debug info from the DWARF sections of the "
            "module. Only a native shared library that lld links keeps it. "
            "The universal wasm output and the native linker ignore the "
            "option."sv)),
        PropOptimizationLevel(
            PO::Description(optimizationLevelHelp()),
            PO::DefaultValue(std::string(DefaultOptimizationLevel))),
        EnableWAT(PO::Description(
            "Enable WAT text format input, this is experimental"sv)) {}

  PO::Option<std::string> WasmName;
  PO::Option<std::string> SoName;
  PO::Option<PO::Toggle> ConfGenericBinary;
  PO::Option<PO::Toggle> ConfNativeLinker{
      PO::Description("Link with the native linker instead of lld. Builds "
                      "without lld always use the native linker."sv)};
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
    Parser.add_option("enable-native-linker"sv, ConfNativeLinker);
    addProposalOptions(Parser);
    Parser.add_option("optimize"sv, PropOptimizationLevel)
        .add_option("enable-wat"sv, EnableWAT);
  }

  /// Take the options given before the subcommand.
  void inheritGlobalOptions(const DriverToolOptions &Parent) noexcept {
    inheritLoggingOptions(Parent);
    inheritProposalOptions(Parent);
    inheritStatisticsOptions(Parent);
    ConfDebugInfo.value() |= Parent.ConfDebugInfo.value();
    EnableWAT.value() |= Parent.EnableWAT.value();
  }
};

int compileModule(const Configure &Conf, Span<const Byte> Data,
                  const std::filesystem::path &OutputPath) noexcept;

int Compiler(struct DriverCompilerOptions &Opt) noexcept;

} // namespace Driver
} // namespace WasmEdge
