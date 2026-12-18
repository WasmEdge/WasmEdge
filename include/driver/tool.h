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
#include "common/span.h"
#include "common/types.h"
#include "driver/options.h"
#include "plugin/plugin.h"
#include "po/argument_parser.h"
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string_view>
#include <vector>

namespace WasmEdge {
namespace VM {
class ComponentVM;
class VM;
} // namespace VM

namespace Driver {

using namespace std::literals;

struct DriverToolOptions : public DriverProposalOptions,
                           public DriverStatisticsOptions,
                           public DriverLoggingOptions {
  DriverToolOptions()
      : SoName(PO::Description("Wasm or so file"sv),
               PO::MetaVar("WASM_OR_SO"sv)),
        Args(PO::Description("Execution arguments"sv), PO::MetaVar("ARG"sv)),
        Reactor(PO::Description(
            "Enable reactor mode. Reactor mode calls `_initialize` if exported."sv)),
        Dir(PO::Description(
                "Binding directories into WASI virtual filesystem. Each "
                "directory can be specified as --dir `host_path`. You can also "
                "map a guest directory to a host directory by --dir "
                "`guest_path:host_path`, where `guest_path` specifies the path "
                "that will correspond to `host_path` for calls like `fopen` in "
                "the guest. The default permission is `readwrite`, however, "
                "you can use --dir `guest_path:host_path:readonly` to make the "
                "mapping directory become a read only mode. If a path "
                "contains `:`, such as a Windows drive letter, use `::` as "
                "the separator instead: --dir `guest_path::host_path` or "
                "--dir `guest_path::host_path::readonly`."sv),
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
        ConfEnableCoredump(PO::Description(
            "Enable coredump when WebAssembly enters a trap. Requires the "
            "interpreter run mode, otherwise it is disabled"sv)),
        ConfCoredumpWasmgdb(
            PO::Description("Enable coredump in the format expected by the "
                            "wasmgdb debugger, which differs from the one of "
                            "the WebAssembly tool conventions"sv)),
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
        MemLim(
            PO::Description(
                "Limitation of pages(as size of 64 KiB) in every memory "
                "instance. Upper bound can be specified as --memory-page-limit "
                "`PAGE_COUNT`."sv),
            PO::MetaVar("PAGE_COUNT"sv)),
        TabLim(PO::Description(
                   "Limitation of elements in every table instance, default "
                   "value is 10000000. Upper bound can be specified as "
                   "--table-size-limit `TABLE_SIZE`."sv),
               PO::MetaVar("TABLE_SIZE"sv)),
        StackLim(PO::Description(
                     "Limitation of stack size (in bytes) for execution, "
                     "default value is 0 for the engine default (8 MiB for "
                     "the interpreter, 512 KiB for compiled code)"sv),
                 PO::MetaVar("BYTES"sv), PO::DefaultValue<uint64_t>(0)),
        LinkedModules(
            PO::Description(
                "Register additional WASM modules for linking. Each module "
                "can be specified as --module `name:path`, where `name` is "
                "the module name to export and `path` is the WASM file path."sv),
            PO::MetaVar("MODULES"sv)),
        ForbiddenPlugins(PO::Description("List of plugins to ignore."sv),
                         PO::MetaVar("NAMES"sv)),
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
  PO::Option<PO::Toggle> ConfEnableCoredump;
  PO::Option<PO::Toggle> ConfCoredumpWasmgdb;
  PO::Option<PO::Toggle> ConfForceInterpreter;
  PO::Option<std::string> ConfRunMode;
  PO::Option<PO::Toggle> ConfAFUNIX;
  PO::Option<uint64_t> TimeLim;
  PO::List<uint64_t> GasLim;
  PO::List<uint64_t> MemLim;
  PO::List<uint64_t> TabLim;
  PO::Option<uint64_t> StackLim;
  PO::List<std::string> LinkedModules;
  PO::List<std::string> ForbiddenPlugins;
  PO::Option<std::string> WatName;
  PO::Option<PO::Toggle> Skeleton;
  PO::Option<PO::Toggle> FoldInstructions;
  PO::Option<PO::Toggle> NameUnnamed;

private:
  void addGlobalOptions(PO::ArgumentParser &Parser) noexcept {
    addLoggingOptions(Parser);
    Parser.add_option("forbidden-plugin"sv, ForbiddenPlugins);
  }

public:
  /// Take the global options given before the subcommand.
  void inheritGlobalOptions(const DriverToolOptions &Parent) noexcept {
    inheritLoggingOptions(Parent);
    ForbiddenPlugins.value().insert(ForbiddenPlugins.value().begin(),
                                    Parent.ForbiddenPlugins.value().begin(),
                                    Parent.ForbiddenPlugins.value().end());
  }

  void addParserOptions(PO::ArgumentParser &Parser) noexcept {
    addGlobalOptions(Parser);
    addProposalOptions(Parser);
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
        .add_option("enable-coredump"sv, ConfEnableCoredump)
        .add_option("coredump-for-wasmgdb"sv, ConfCoredumpWasmgdb)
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
                             public DriverLoggingOptions {
  DriverEncodeOptions()
      : WatName(PO::Description("Wat file"sv), PO::MetaVar("WAT"sv)),
        WasmName(PO::Description(
                     "Wasm file of the output. The option is required."sv),
                 PO::MetaVar("WASM"sv)) {}

  PO::Option<std::string> WatName;
  PO::Option<std::string> WasmName;

  void addOptions(PO::ArgumentParser &Parser) noexcept {
    addLoggingOptions(Parser);
    Parser.add_option(WatName)
        .add_option("o"sv, WasmName)
        .add_option("output"sv, WasmName);
    addProposalOptions(Parser);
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
                           public DriverLoggingOptions {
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
                    PO::MetaVar("MODE"sv), PO::DefaultValue(std::string())),
        MemLim(
            PO::Description(
                "Limitation of pages(as size of 64 KiB) in every memory "
                "instance. Upper bound can be specified as --memory-page-limit "
                "`PAGE_COUNT`."sv),
            PO::MetaVar("PAGE_COUNT"sv)),
        TabLim(PO::Description(
                   "Limitation of elements in every table instance, default "
                   "value is 10000000. Upper bound can be specified as "
                   "--table-size-limit `TABLE_SIZE`."sv),
               PO::MetaVar("TABLE_SIZE"sv)),
        StackLim(PO::Description(
                     "Limitation of stack size (in bytes) for execution, "
                     "default value is 0 for the engine default (8 MiB for "
                     "the interpreter, 512 KiB for compiled code)"sv),
                 PO::MetaVar("BYTES"sv), PO::DefaultValue<uint64_t>(0)),
        ForbiddenPlugins(PO::Description("List of plugins to ignore."sv),
                         PO::MetaVar("NAMES"sv)) {}

  PO::List<std::string> WastNames;
  PO::Option<PO::Toggle> Run;
  PO::Option<PO::Toggle> ToJson;
  PO::Option<PO::Toggle> ToWat;
  PO::Option<std::string> OutDir;
  PO::Option<PO::Toggle> KeepGoing;
  PO::Option<std::string> ConfRunMode;
  PO::List<uint64_t> MemLim;
  PO::List<uint64_t> TabLim;
  PO::Option<uint64_t> StackLim;
  PO::List<std::string> ForbiddenPlugins;

  /// Take the global options given before the subcommand.
  void inheritGlobalOptions(const DriverToolOptions &Parent) noexcept {
    inheritLoggingOptions(Parent);
    ForbiddenPlugins.value().insert(ForbiddenPlugins.value().begin(),
                                    Parent.ForbiddenPlugins.value().begin(),
                                    Parent.ForbiddenPlugins.value().end());
  }

  void addOptions(PO::ArgumentParser &Parser) noexcept {
    addLoggingOptions(Parser);
    Parser.add_option("forbidden-plugin"sv, ForbiddenPlugins)
        .add_option(WastNames)
        .add_option("run"sv, Run)
        .add_option("to-json"sv, ToJson)
        .add_option("to-wat"sv, ToWat)
        .add_option("o"sv, OutDir)
        .add_option("output"sv, OutDir)
        .add_option("keep-going"sv, KeepGoing)
        .add_option("run-mode"sv, ConfRunMode)
        .add_option("memory-page-limit"sv, MemLim)
        .add_option("table-size-limit"sv, TabLim)
        .add_option("stack-size-limit"sv, StackLim);
    addProposalOptions(Parser);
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

Configure createConfigure(const struct DriverToolOptions &Opt) noexcept;
std::optional<RunMode> parseRunModeArg(std::string_view S) noexcept;
std::optional<std::filesystem::path>
getInputPath(const struct DriverToolOptions &Opt) noexcept;
void setMemoryPageLimit(const struct DriverToolOptions &Opt,
                        Configure &Conf) noexcept;
void setTableSizeLimit(const struct DriverToolOptions &Opt,
                       Configure &Conf) noexcept;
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
