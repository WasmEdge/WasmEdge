// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/driver/options.h - Shared option definitions -------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the shared proposal, statistics, and logging options
/// base structs used by both the runtime tool and the compiler tool.
///
//===----------------------------------------------------------------------===//
#pragma once
#include "common/configure.h"
#include "po/argument_parser.h"
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace WasmEdge {
namespace Driver {

using namespace std::literals;

struct DriverProposalOptions {
  DriverProposalOptions()
      : PropWASM1(PO::Description("Set as WASM 1.0 standard."sv)),
        PropWASM2(PO::Description("Set as WASM 2.0 standard."sv)),
        PropWASM3(PO::Description("Set as WASM 3.0 standard (default)."sv)),
        PropMutGlobals(PO::Description(
            "Disable Import/Export of mutable globals proposal"sv)),
        PropNonTrapF2IConvs(PO::Description(
            "Disable Non-trapping float-to-int conversions proposal"sv)),
        PropSignExtendOps(
            PO::Description("Disable Sign-extension operators proposal"sv)),
        PropMultiValue(PO::Description("Disable Multi-value proposal"sv)),
        PropBulkMemOps(PO::Description(
            "Disable Bulk memory operations proposal, and the Reference "
            "types, Function Reference, GC, and Exception handling proposals "
            "depending on it"sv)),
        PropRefTypes(PO::Description(
            "Disable Reference types proposal, and the Function Reference, "
            "GC, and Exception handling proposals depending on it"sv)),
        PropSIMD(PO::Description(
            "Disable SIMD proposal, and the Relaxed SIMD proposal depending "
            "on it"sv)),
        PropTailCall(PO::Description("Disable Tail-call proposal"sv)),
        PropExtendConst(PO::Description("Disable Extended-const proposal"sv)),
        PropFunctionReference(PO::Description(
            "Disable Function Reference proposal, and the GC proposal "
            "depending on it"sv)),
        PropGC(PO::Description("Disable GC proposal"sv)),
        PropMultiMem(PO::Description("Disable Multiple memories proposal"sv)),
        PropRelaxedSIMD(PO::Description("Disable Relaxed SIMD proposal"sv)),
        PropExceptionHandling(
            PO::Description("Disable Exception handling proposal"sv)),
        PropMemory64(PO::Description("Disable Memory64 proposal"sv)),
        PropThreads(PO::Description("Enable Threads proposal"sv)),
        PropWideArithmetic(
            PO::Description("Enable Wide Arithmetic proposal"sv)),
        PropAll(PO::Description(
            "Enable all features. The disable options still apply."sv)) {}

  PO::Option<PO::Toggle> PropWASM1;
  PO::Option<PO::Toggle> PropWASM2;
  PO::Option<PO::Toggle> PropWASM3;
  PO::Option<PO::Toggle> PropMutGlobals;
  PO::Option<PO::Toggle> PropNonTrapF2IConvs;
  PO::Option<PO::Toggle> PropSignExtendOps;
  PO::Option<PO::Toggle> PropMultiValue;
  PO::Option<PO::Toggle> PropBulkMemOps;
  PO::Option<PO::Toggle> PropRefTypes;
  PO::Option<PO::Toggle> PropSIMD;
  PO::Option<PO::Toggle> PropTailCall;
  PO::Option<PO::Toggle> PropExtendConst;
  PO::Option<PO::Toggle> PropFunctionReference;
  PO::Option<PO::Toggle> PropGC;
  PO::Option<PO::Toggle> PropMultiMem;
  PO::Option<PO::Toggle> PropRelaxedSIMD;
  PO::Option<PO::Toggle> PropExceptionHandling;
  PO::Option<PO::Toggle> PropMemory64;
  PO::Option<PO::Toggle> PropThreads;
  PO::Option<PO::Toggle> PropWideArithmetic;
  PO::Option<PO::Toggle> PropAll;

  void addProposalOptions(PO::ArgumentParser &Parser) noexcept {
    Parser.add_option("wasm-1"sv, PropWASM1)
        .add_option("wasm-2"sv, PropWASM2)
        .add_option("wasm-3"sv, PropWASM3)
        .add_option("disable-import-export-mut-globals"sv, PropMutGlobals)
        .add_option("disable-non-trap-float-to-int"sv, PropNonTrapF2IConvs)
        .add_option("disable-sign-extension-operators"sv, PropSignExtendOps)
        .add_option("disable-multi-value"sv, PropMultiValue)
        .add_option("disable-bulk-memory"sv, PropBulkMemOps)
        .add_option("disable-reference-types"sv, PropRefTypes)
        .add_option("disable-simd"sv, PropSIMD)
        .add_option("disable-tail-call"sv, PropTailCall)
        .add_option("disable-extended-const"sv, PropExtendConst)
        .add_option("disable-function-reference"sv, PropFunctionReference)
        .add_option("disable-gc"sv, PropGC)
        .add_option("disable-multi-memory"sv, PropMultiMem)
        .add_option("disable-relaxed-simd"sv, PropRelaxedSIMD)
        .add_option("disable-exception-handling"sv, PropExceptionHandling)
        .add_option("disable-memory64"sv, PropMemory64)
        .add_option("enable-threads"sv, PropThreads)
        .add_option("enable-wide-arithmetic"sv, PropWideArithmetic)
        .add_option("enable-all"sv, PropAll);
  }

  /// Take the proposal flags given before the subcommand.
  void inheritProposalOptions(const DriverProposalOptions &Parent) noexcept {
    for (auto Member : {&DriverProposalOptions::PropWASM1,
                        &DriverProposalOptions::PropWASM2,
                        &DriverProposalOptions::PropWASM3,
                        &DriverProposalOptions::PropMutGlobals,
                        &DriverProposalOptions::PropNonTrapF2IConvs,
                        &DriverProposalOptions::PropSignExtendOps,
                        &DriverProposalOptions::PropMultiValue,
                        &DriverProposalOptions::PropBulkMemOps,
                        &DriverProposalOptions::PropRefTypes,
                        &DriverProposalOptions::PropSIMD,
                        &DriverProposalOptions::PropTailCall,
                        &DriverProposalOptions::PropExtendConst,
                        &DriverProposalOptions::PropFunctionReference,
                        &DriverProposalOptions::PropGC,
                        &DriverProposalOptions::PropMultiMem,
                        &DriverProposalOptions::PropRelaxedSIMD,
                        &DriverProposalOptions::PropExceptionHandling,
                        &DriverProposalOptions::PropMemory64,
                        &DriverProposalOptions::PropThreads,
                        &DriverProposalOptions::PropWideArithmetic,
                        &DriverProposalOptions::PropAll}) {
      (this->*Member).value() |= (Parent.*Member).value();
    }
  }
};

struct DriverStatisticsOptions {
  DriverStatisticsOptions()
      : ConfEnableInstructionCounting(PO::Description(
            "Enable generating code for counting Wasm instructions executed."sv)),
        ConfEnableGasMeasuring(PO::Description(
            "Enable generating code for counting gas burned during execution."sv)),
        ConfEnableTimeMeasuring(PO::Description(
            "Enable generating code for counting time during execution."sv)),
        ConfEnableAllStatistics(PO::Description(
            "Enable generating code for all statistics options include "
            "instruction counting, gas measuring, and execution time."sv)) {}

  PO::Option<PO::Toggle> ConfEnableInstructionCounting;
  PO::Option<PO::Toggle> ConfEnableGasMeasuring;
  PO::Option<PO::Toggle> ConfEnableTimeMeasuring;
  PO::Option<PO::Toggle> ConfEnableAllStatistics;

  void addStatisticsOptions(PO::ArgumentParser &Parser) noexcept {
    Parser
        .add_option("enable-instruction-count"sv, ConfEnableInstructionCounting)
        .add_option("enable-gas-measuring"sv, ConfEnableGasMeasuring)
        .add_option("enable-time-measuring"sv, ConfEnableTimeMeasuring)
        .add_option("enable-all-statistics"sv, ConfEnableAllStatistics);
  }

  /// Take the statistics flags given before the subcommand.
  void
  inheritStatisticsOptions(const DriverStatisticsOptions &Parent) noexcept {
    ConfEnableInstructionCounting.value() |=
        Parent.ConfEnableInstructionCounting.value();
    ConfEnableGasMeasuring.value() |= Parent.ConfEnableGasMeasuring.value();
    ConfEnableTimeMeasuring.value() |= Parent.ConfEnableTimeMeasuring.value();
    ConfEnableAllStatistics.value() |= Parent.ConfEnableAllStatistics.value();
  }
};

struct DriverLoggingOptions {
  DriverLoggingOptions()
      : LogLevel(
            PO::Description(
                "Set logging level. Valid values: off, trace, debug, info, "
                "warning, error, fatal. Default is info."sv),
            PO::MetaVar("LEVEL"sv), PO::DefaultValue(std::string())) {}

  PO::Option<std::string> LogLevel;

  void addLoggingOptions(PO::ArgumentParser &Parser) noexcept {
    Parser.add_option("log-level"sv, LogLevel);
  }

  /// Take the options given before the subcommand when not set again.
  void inheritLoggingOptions(const DriverLoggingOptions &Parent) noexcept {
    if (LogLevel.value().empty()) {
      LogLevel.value() = Parent.LogLevel.value();
    }
  }
};

Configure
createProposalConfigure(const struct DriverProposalOptions &Opt) noexcept;
void setLoggingLevel(const struct DriverLoggingOptions &Opt) noexcept;
std::optional<std::filesystem::path>
getAbsolutePath(const std::string &Name, std::string_view Kind) noexcept;
void setStatisticsConfigure(const struct DriverStatisticsOptions &Opt,
                            Configure &Conf) noexcept;

} // namespace Driver
} // namespace WasmEdge
