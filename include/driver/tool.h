// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/driver/tool.h - Tool entry point -------------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the entry point for the tooling executable.
///
//===----------------------------------------------------------------------===//
#pragma once
#include "common/configure.h"
#include "common/span.h"
#include "common/types.h"
#include "driver/options.h"
#include "plugin/plugin.h"
#include "po/argument_parser.h"
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace WasmEdge {
namespace VM {
class ComponentVM;
class VM;
} // namespace VM

namespace Driver {

using namespace std::literals;

std::string_view jitOptimizationLevelHelp() noexcept;

struct JITOptimizationLevel {
  CompilerConfigure::OptimizationLevel Level;
  /// The level name if the --optimize value is unknown, else empty.
  std::string_view Fallback;
};

/// The default is Og with DebugInfo, else O1.
JITOptimizationLevel
jitOptimizationLevel(bool DebugInfo,
                     const std::optional<std::string> &Name) noexcept;

struct DriverToolOptions : public DriverProposalOptions,
                           public DriverLimitOptions,
                           public DriverStatisticsOptions,
                           public DriverGlobalOptions {
  explicit DriverToolOptions(ModuleLimitScope Scope = ModuleLimitScope::All)
      : DriverLimitOptions(Scope), SoName(PO::Description("Wasm or so file"sv),
                                          PO::MetaVar("WASM_OR_SO"sv)),
        Args(PO::Description("Execution arguments"sv), PO::MetaVar("ARG"sv)),
        Reactor(PO::Description(
            "Enable reactor mode. Reactor mode calls `_initialize` if exported."sv)),
        Dir(PO::Description(
                "Binding directories into WASI virtual filesystem. Each "
                "directory can be specified as --dir `VALUE`, where `VALUE` "
                "is one of:\n"
                "  `host_path`                      mapped to the same path\n"
                "  `guest_path:host_path`           mapped to `guest_path`\n"
                "  `guest_path:host_path:readonly`  mapped to `guest_path`, "
                "read only\n"
                "`guest_path` is the path in the guest for calls like `fopen`. "
                "The default permission is `readwrite`. If a path contains "
                "`:`, such as a Windows drive letter, use `::` as the "
                "separator instead:\n"
                "  `guest_path::host_path`\n"
                "  `guest_path::host_path::readonly`"sv),
            PO::MetaVar("PREOPEN_DIRS"sv)),
        Env(PO::Description(
                "Environ variables. Each variable can be specified as --env "
                "`NAME=VALUE`."sv),
            PO::MetaVar("ENVS"sv)),
        PropComponent(PO::Description(
            "Enable Component Model proposal, this is experimental"sv)),
        EnableWAT(PO::Description(
            "Enable WAT text format input, this is experimental"sv)),
        ConfEnableJIT(
            PO::Description("Enable Just-In-Time compiler for running WASM"sv)),
        ConfDebugInfo(PO::Description(
            "Generate native debug info for JIT compiled code from the DWARF "
            "sections of a core module. The JIT then compiles at --optimize "
            "g, unless --optimize sets another level. Has an effect only with "
            "--run-mode=jit or --run-mode=lazyjit, in a build with LLVM."sv)),
        PropOptimizationLevel(PO::Description(jitOptimizationLevelHelp()),
                              PO::MetaVar("LEVEL"sv),
                              PO::DefaultValue(std::optional<std::string>())),
        ConfEnableCoredump(PO::Description(
            "Enable coredump when WebAssembly enters a trap. Requires the "
            "interpreter run mode, otherwise it is disabled"sv)),
        ConfCoredumpWasmgdb(
            PO::Description("Enable coredump in the format expected by the "
                            "wasmgdb debugger, which differs from the one of "
                            "the WebAssembly tool conventions"sv)),
        ConfCoredumpPath(
            PO::Description(
                "Path of the coredump file of --enable-coredump or "
                "--coredump-for-wasmgdb, default is `coredump.<time>` in the "
                "working directory"sv),
            PO::MetaVar("PATH"sv), PO::DefaultValue(std::string())),
        ConfForceInterpreter(
            PO::Description("Forcibly run WASM in interpreter mode."sv)),
        ConfRunMode(PO::Description("Set execution mode. Valid values: "
                                    "interpreter, jit, aot, lazyjit. "
                                    "Default is interpreter."sv),
                    PO::MetaVar("MODE"sv), PO::DefaultValue(std::string())),
        ConfAFUNIX(PO::Description("Enable UNIX domain sockets"sv)),
        TimeLim(
            PO::Description(
                "Limitation of maximum time(in milliseconds) for execution, "
                "default value is 0 for no limitations"sv),
            PO::MetaVar("TIMEOUT"sv), PO::DefaultValue<uint64_t>(0)),
        GasLim(
            PO::Description(
                "Limitation of execution gas. Upper bound can be specified as "
                "--gas-limit `GAS_LIMIT`."sv),
            PO::MetaVar("GAS_LIMIT"sv)),
        LinkedModules(
            PO::Description(
                "Register additional WASM modules for linking. Each module "
                "can be specified as --module `name:path`, where `name` is "
                "the module name to export and `path` is the WASM file path."sv),
            PO::MetaVar("MODULES"sv)),
        WatName(PO::Description(
                    "Wat file of the output. The default is the standard "
                    "output."sv),
                PO::MetaVar("WAT"sv), PO::DefaultValue(std::string())),
        Skeleton(PO::Description(
            "Print only the outline of the module, with `...` in place of "
            "the function bodies and of the contents of the segments and of "
            "the custom sections."sv)),
        FoldInstructions(
            PO::Description("Print the instructions in the folded form."sv)),
        NameUnnamed(PO::Description(
            "Print an identifier for each index that has no name."sv)) {}

  PO::Option<std::string> SoName;
  PO::List<std::string> Args;
  PO::Option<PO::Toggle> Reactor;
  PO::List<std::string> Dir;
  PO::List<std::string> Env;
  PO::Option<PO::Toggle> PropComponent;
  PO::Option<PO::Toggle> EnableWAT;
  PO::Option<PO::Toggle> ConfEnableJIT;
  PO::Option<PO::Toggle> ConfDebugInfo;
  PO::Option<std::optional<std::string>> PropOptimizationLevel;
  PO::Option<PO::Toggle> ConfEnableCoredump;
  PO::Option<PO::Toggle> ConfCoredumpWasmgdb;
  PO::Option<std::string> ConfCoredumpPath;
  PO::Option<PO::Toggle> ConfForceInterpreter;
  PO::Option<std::string> ConfRunMode;
  PO::Option<PO::Toggle> ConfAFUNIX;
  PO::Option<uint64_t> TimeLim;
  PO::List<uint64_t> GasLim;
  PO::List<std::string> LinkedModules;
  PO::Option<std::string> WatName;
  PO::Option<PO::Toggle> Skeleton;
  PO::Option<PO::Toggle> FoldInstructions;
  PO::Option<PO::Toggle> NameUnnamed;

  void addParserOptions(PO::ArgumentParser &Parser) noexcept {
    addGlobalOptions(Parser);
    addProposalOptions(Parser);
    addLimitOptions(Parser);
    Parser.add_option("enable-component"sv, PropComponent)
        .add_option("enable-wat"sv, EnableWAT)
        .add_option(SoName);
  }

  void addPrinterOptions(PO::ArgumentParser &Parser) noexcept {
    addParserOptions(Parser);
    Parser.add_option("o"sv, WatName)
        .add_option("output"sv, WatName)
        .add_option("skeleton"sv, Skeleton)
        .add_option("fold-instructions"sv, FoldInstructions)
        .add_option("name-unnamed"sv, NameUnnamed);
  }

  void addLinkerOptions(PO::ArgumentParser &Parser) noexcept {
    addParserOptions(Parser);

    Plugin::Plugin::loadFromDefaultPaths();
    Plugin::Plugin::addPluginOptions(Parser);

    Parser.add_option("dir"sv, Dir)
        .add_option("env"sv, Env)
        .add_option("module"sv, LinkedModules)
        .add_option("memory-page-limit"sv, MemLim)
        .add_option("table-size-limit"sv, TabLim);
  }

  void addOptions(PO::ArgumentParser &Parser) noexcept {
    addLinkerOptions(Parser);

    // pure Execution and Profiling flags
    Parser.add_option(Args);
    addStatisticsOptions(Parser);
    Parser.add_option("enable-jit"sv, ConfEnableJIT)
        .add_option("debug-info"sv, ConfDebugInfo)
        .add_option("optimize"sv, PropOptimizationLevel)
        .add_option("enable-coredump"sv, ConfEnableCoredump)
        .add_option("coredump-for-wasmgdb"sv, ConfCoredumpWasmgdb)
        .add_option("coredump-path"sv, ConfCoredumpPath)
        .add_option("force-interpreter"sv, ConfForceInterpreter)
        .add_option("run-mode"sv, ConfRunMode)
        .add_option("allow-af-unix"sv, ConfAFUNIX)
        .add_option("time-limit"sv, TimeLim)
        .add_option("gas-limit"sv, GasLim)
        .add_option("stack-size-limit"sv, StackLim)
        .add_option("reactor"sv, Reactor);
  }
};

struct DriverEncodeOptions : public DriverProposalOptions,
                             public DriverLimitOptions,
                             public DriverLoggingOptions {
  DriverEncodeOptions()
      : DriverLimitOptions(ModuleLimitScope::Loader),
        WatName(PO::Description("Wat file"sv), PO::MetaVar("WAT"sv)),
        WasmName(PO::Description(
                     "Wasm file of the output. The option is required."sv),
                 PO::MetaVar("WASM"sv)) {}

  PO::Option<std::string> WatName;
  PO::Option<std::string> WasmName;

  void addOptions(PO::ArgumentParser &Parser) noexcept {
    addLoggingOptions(Parser);
    addProposalOptions(Parser);
    addLimitOptions(Parser);
    Parser.add_option(WatName)
        .add_option("o"sv, WasmName)
        .add_option("output"sv, WasmName);
  }
};

struct DriverObjdumpOptions : public DriverLoggingOptions {
  DriverObjdumpOptions()
      : WasmName(PO::Description("Wasm file"sv), PO::MetaVar("WASM"sv)) {}

  PO::Option<std::string> WasmName;

  void addOptions(PO::ArgumentParser &Parser) noexcept {
    addLoggingOptions(Parser);
    Parser.add_option(WasmName);
  }
};

struct DriverStripOptions : public DriverLoggingOptions {
  DriverStripOptions()
      : WasmName(PO::Description("Wasm file"sv), PO::MetaVar("WASM"sv)),
        OutName(PO::Description(
                    "Wasm file of the output. The option is required."sv),
                PO::MetaVar("OUTPUT"sv)),
        All(PO::Description("Remove every custom section."sv)),
        Delete(PO::Description(
                   "Remove only the custom sections of this name. Without "
                   "an option, the `name`, `dylink.0`, `wasmedge`, and "
                   "`component-type:` sections stay."sv),
               PO::MetaVar("NAME"sv)) {}

  PO::Option<std::string> WasmName;
  PO::Option<std::string> OutName;
  PO::Option<PO::Toggle> All;
  PO::List<std::string> Delete;

  void addOptions(PO::ArgumentParser &Parser) noexcept {
    addLoggingOptions(Parser);
    Parser.add_option(WasmName)
        .add_option("o"sv, OutName)
        .add_option("output"sv, OutName)
        .add_option("all"sv, All)
        .add_option("delete"sv, Delete);
  }
};

struct DriverWastOptions : public DriverProposalOptions,
                           public DriverLimitOptions,
                           public DriverGlobalOptions {
  DriverWastOptions()
      : WastNames(
            PO::Description(
                "Wast files, or directories to search for the wast files"sv),
            PO::MetaVar("WAST"sv), PO::OneOrMore()),
        Run(PO::Description(
            "Run the scripts. This is the default without a conversion."sv)),
        ToJson(PO::Description(
            "Convert each script to a JSON file with its module files beside "
            "it, in the output directory."sv)),
        ToWat(PO::Description(
            "Write the text modules of each script to the output "
            "directory."sv)),
        OutDir(PO::Description("Directory of the output. The --to-json and "
                               "--to-wat options need it."sv),
               PO::MetaVar("DIR"sv), PO::DefaultValue(std::string())),
        KeepGoing(PO::Description(
            "Skip the wast files that fail to parse, and do not report them "
            "as a failure."sv)),
        ConfRunMode(PO::Description("Set execution mode of the scripts. Valid "
                                    "values: interpreter, jit, lazyjit. "
                                    "Default is interpreter."sv),
                    PO::MetaVar("MODE"sv), PO::DefaultValue(std::string())) {}

  PO::List<std::string> WastNames;
  PO::Option<PO::Toggle> Run;
  PO::Option<PO::Toggle> ToJson;
  PO::Option<PO::Toggle> ToWat;
  PO::Option<std::string> OutDir;
  PO::Option<PO::Toggle> KeepGoing;
  PO::Option<std::string> ConfRunMode;

  void addOptions(PO::ArgumentParser &Parser) noexcept {
    addGlobalOptions(Parser);
    addProposalOptions(Parser);
    addLimitOptions(Parser);
    Parser.add_option("memory-page-limit"sv, MemLim)
        .add_option("table-size-limit"sv, TabLim)
        .add_option("stack-size-limit"sv, StackLim)
        .add_option(WastNames)
        .add_option("run"sv, Run)
        .add_option("to-json"sv, ToJson)
        .add_option("to-wat"sv, ToWat)
        .add_option("o"sv, OutDir)
        .add_option("output"sv, OutDir)
        .add_option("keep-going"sv, KeepGoing)
        .add_option("run-mode"sv, ConfRunMode);
  }
};

/// A section of the binary of a WASM module: its id, the offset of its
/// header, and the offset and the size of its content.
struct BinarySection {
  Byte Id;
  uint64_t Offset;
  uint64_t ContentOffset;
  uint32_t ContentSize;
};

std::optional<Configure>
createConfigure(const struct DriverToolOptions &Opt) noexcept;
std::optional<RunMode> parseRunModeArg(std::string_view S) noexcept;
std::optional<std::filesystem::path>
getInputPath(const struct DriverToolOptions &Opt) noexcept;
bool registerLinkedModules(const struct DriverToolOptions &Opt,
                           VM::VM &VM) noexcept;
bool registerLinkedModules(const struct DriverToolOptions &Opt,
                           VM::ComponentVM &VM) noexcept;
std::optional<std::vector<BinarySection>>
scanSections(Span<const Byte> Data) noexcept;

int Tool(struct DriverToolOptions &Opt) noexcept;
int ParseTool(struct DriverToolOptions &Opt) noexcept;
int EncodeTool(struct DriverEncodeOptions &Opt) noexcept;
int ObjdumpTool(struct DriverObjdumpOptions &Opt) noexcept;
int StripTool(struct DriverStripOptions &Opt) noexcept;
int WastTool(struct DriverWastOptions &Opt) noexcept;
int ValidateTool(struct DriverToolOptions &Opt) noexcept;
int InstantiateTool(struct DriverToolOptions &Opt) noexcept;

} // namespace Driver
} // namespace WasmEdge
