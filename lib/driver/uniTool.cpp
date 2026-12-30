// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "driver/unitool.h"
#include "common/spdlog.h"
#include "common/version.h"
#include "driver/compiler.h"
#include "driver/tool.h"
#include "plugin/plugin.h"
#include "po/argument_parser.h"

#include <cstdlib>
#include <string_view>

namespace WasmEdge {
namespace Driver {

int UniTool(int Argc, const char *Argv[], const ToolType ToolSelect) noexcept {
  using namespace std::literals;

  std::ios::sync_with_stdio(false);

  auto Parser = PO::ArgumentParser();

  PO::SubCommand ToolSubCommand(
      PO::Description("Wasmedge runtime tool subcommand"sv));
  PO::SubCommand CompilerSubCommand(
      PO::Description("Wasmedge compiler subcommand"sv));
  PO::SubCommand ParseSubCommand(
      PO::Description("Wasmedge parse tool subcommand"sv));
  PO::SubCommand EncodeSubCommand(
      PO::Description("Wasmedge encode tool subcommand"sv));
  PO::SubCommand ObjdumpSubCommand(
      PO::Description("Wasmedge objdump tool subcommand"sv));
  PO::SubCommand StripSubCommand(
      PO::Description("Wasmedge strip tool subcommand"sv));
  PO::SubCommand WastSubCommand(
      PO::Description("Wasmedge wast tool subcommand"sv));
  PO::SubCommand InstantiateSubCommand(
      PO::Description("Wasmedge instantiate tool subcommand"sv));
  PO::SubCommand ValidateSubCommand(
      PO::Description("Wasmedge validate tool subcommand"sv));
  struct DriverToolOptions ToolOptions;
  struct DriverCompilerOptions CompilerOptions;
  struct DriverToolOptions ParseOptions(ModuleLimitScope::Printer);
  struct DriverEncodeOptions EncodeOptions;
  struct DriverObjdumpOptions ObjdumpOptions;
  struct DriverStripOptions StripOptions;
  struct DriverWastOptions WastOptions;
  struct DriverToolOptions InstantiateOptions;
  struct DriverToolOptions ValidateOptions;

  // Add the options of a tool: as its subcommand in the unified tool, which
  // runs the runtime tool without a subcommand, or else as the only options.
  const bool IsUnified = ToolSelect == ToolType::All;
  auto AddTool = [&](const ToolType Type, PO::SubCommand &SubCommand,
                     std::string_view Name, auto &&AddOptions) noexcept {
    if (IsUnified) {
      Parser.begin_subcommand(SubCommand, Name);
      AddOptions();
      Parser.end_subcommand();
    } else if (ToolSelect == Type) {
      AddOptions();
    }
  };
  if (IsUnified) {
    ToolOptions.addOptions(Parser);
  }
  AddTool(ToolType::Compiler, CompilerSubCommand, "compile"sv,
          [&]() { CompilerOptions.addOptions(Parser); });
  AddTool(ToolType::Tool, ToolSubCommand, "run"sv,
          [&]() { ToolOptions.addOptions(Parser); });
  AddTool(ToolType::Parse, ParseSubCommand, "parse"sv,
          [&]() { ParseOptions.addPrinterOptions(Parser); });
  AddTool(ToolType::Encode, EncodeSubCommand, "encode"sv,
          [&]() { EncodeOptions.addOptions(Parser); });
  AddTool(ToolType::Objdump, ObjdumpSubCommand, "objdump"sv,
          [&]() { ObjdumpOptions.addOptions(Parser); });
  AddTool(ToolType::Strip, StripSubCommand, "strip"sv,
          [&]() { StripOptions.addOptions(Parser); });
  AddTool(ToolType::Wast, WastSubCommand, "wast"sv,
          [&]() { WastOptions.addOptions(Parser); });
  AddTool(ToolType::Instantiate, InstantiateSubCommand, "instantiate"sv,
          [&]() { InstantiateOptions.addLinkerOptions(Parser); });
  AddTool(ToolType::Validate, ValidateSubCommand, "validate"sv,
          [&]() { ValidateOptions.addParserOptions(Parser); });

  // Parse
  if (!Parser.parse(stdout, Argc, Argv)) {
    return EXIT_FAILURE;
  }
  if (Parser.isVersion()) {
    fmt::print("{} version {}\n"sv, Argv[0], kVersionString);
    for (const auto &Plugin : Plugin::Plugin::plugins()) {
      auto PluginVersion = Plugin.version();
      fmt::print("{} (plugin \"{}\") version {}.{}.{}.{}\n"sv,
                 Plugin.path().string(), Plugin.name(), PluginVersion.Major,
                 PluginVersion.Minor, PluginVersion.Patch, PluginVersion.Build);
    }
    return EXIT_SUCCESS;
  }
  if (Parser.isHelp()) {
    return EXIT_SUCCESS;
  }

  // Run the selected tool with the options given before its subcommand.
  auto IsSelected = [&](const ToolType Type,
                        const PO::SubCommand &SubCommand) noexcept {
    return IsUnified ? SubCommand.is_selected() : ToolSelect == Type;
  };
  if (IsSelected(ToolType::Compiler, CompilerSubCommand)) {
    CompilerOptions.inheritLoggingOptions(ToolOptions);
    return Compiler(CompilerOptions);
  }
  if (IsSelected(ToolType::Parse, ParseSubCommand)) {
    ParseOptions.inheritGlobalOptions(ToolOptions);
    return ParseTool(ParseOptions);
  }
  if (IsSelected(ToolType::Encode, EncodeSubCommand)) {
    EncodeOptions.inheritLoggingOptions(ToolOptions);
    return EncodeTool(EncodeOptions);
  }
  if (IsSelected(ToolType::Objdump, ObjdumpSubCommand)) {
    ObjdumpOptions.inheritLoggingOptions(ToolOptions);
    return ObjdumpTool(ObjdumpOptions);
  }
  if (IsSelected(ToolType::Strip, StripSubCommand)) {
    StripOptions.inheritLoggingOptions(ToolOptions);
    return StripTool(StripOptions);
  }
  if (IsSelected(ToolType::Wast, WastSubCommand)) {
    WastOptions.inheritGlobalOptions(ToolOptions);
    return WastTool(WastOptions);
  }
  if (IsSelected(ToolType::Instantiate, InstantiateSubCommand)) {
    InstantiateOptions.inheritGlobalOptions(ToolOptions);
    return InstantiateTool(InstantiateOptions);
  }
  if (IsSelected(ToolType::Validate, ValidateSubCommand)) {
    ValidateOptions.inheritGlobalOptions(ToolOptions);
    return ValidateTool(ValidateOptions);
  }
  return Tool(ToolOptions);
}

} // namespace Driver
} // namespace WasmEdge
