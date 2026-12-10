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
  PO::SubCommand Wast2JsonSubCommand(
      PO::Description("Wasmedge wast2json tool subcommand"sv));
  PO::SubCommand Wast2WatSubCommand(
      PO::Description("Wasmedge wast2wat tool subcommand"sv));
  PO::SubCommand InstantiateSubCommand(
      PO::Description("Wasmedge instantiate tool subcommand"sv));
  PO::SubCommand ValidateSubCommand(
      PO::Description("Wasmedge validate tool subcommand"sv));
  struct DriverToolOptions ToolOptions;
  struct DriverCompilerOptions CompilerOptions;
  struct DriverToolOptions ParseOptions;
  struct DriverEncodeOptions EncodeOptions;
  struct DriverObjdumpOptions ObjdumpOptions;
  struct DriverStripOptions StripOptions;
  struct DriverWastOptions WastOptions;
  struct DriverWast2JsonOptions Wast2JsonOptions;
  struct DriverWast2WatOptions Wast2WatOptions;
  struct DriverToolOptions InstantiateOptions;
  struct DriverToolOptions ValidateOptions;

  auto AddOptions = [&](const ToolType Type) noexcept {
    switch (Type) {
    case ToolType::Tool:
      ToolOptions.addOptions(Parser);
      return true;
    case ToolType::Compiler:
      CompilerOptions.addOptions(Parser);
      return true;
    case ToolType::Parse:
      ParseOptions.addPrinterOptions(Parser);
      return true;
    case ToolType::Encode:
      EncodeOptions.addOptions(Parser);
      return true;
    case ToolType::Objdump:
      ObjdumpOptions.addOptions(Parser);
      return true;
    case ToolType::Strip:
      StripOptions.addOptions(Parser);
      return true;
    case ToolType::Wast:
      WastOptions.addOptions(Parser);
      return true;
    case ToolType::Wast2Json:
      Wast2JsonOptions.addOptions(Parser);
      return true;
    case ToolType::Wast2Wat:
      Wast2WatOptions.addOptions(Parser);
      return true;
    case ToolType::Instantiate:
      InstantiateOptions.addLinkerOptions(Parser);
      return true;
    case ToolType::Validate:
      ValidateOptions.addParserOptions(Parser);
      return true;
    default:
      return false;
    }
  };
  auto AddSubCommand = [&](PO::SubCommand &SubCommand, std::string_view Name,
                           const ToolType Type) noexcept {
    Parser.begin_subcommand(SubCommand, Name);
    AddOptions(Type);
    Parser.end_subcommand();
  };

  // Construct Parser Subcommands and Options
  if (ToolSelect == ToolType::All) {
    AddOptions(ToolType::Tool);
    AddSubCommand(CompilerSubCommand, "compile"sv, ToolType::Compiler);
    AddSubCommand(ToolSubCommand, "run"sv, ToolType::Tool);
    AddSubCommand(ParseSubCommand, "parse"sv, ToolType::Parse);
    AddSubCommand(EncodeSubCommand, "encode"sv, ToolType::Encode);
    AddSubCommand(ObjdumpSubCommand, "objdump"sv, ToolType::Objdump);
    AddSubCommand(StripSubCommand, "strip"sv, ToolType::Strip);
    AddSubCommand(WastSubCommand, "wast"sv, ToolType::Wast);
    AddSubCommand(Wast2JsonSubCommand, "wast2json"sv, ToolType::Wast2Json);
    AddSubCommand(Wast2WatSubCommand, "wast2wat"sv, ToolType::Wast2Wat);
    AddSubCommand(InstantiateSubCommand, "instantiate"sv,
                  ToolType::Instantiate);
    AddSubCommand(ValidateSubCommand, "validate"sv, ToolType::Validate);
  } else if (!AddOptions(ToolSelect)) {
    return EXIT_FAILURE;
  }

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

  // Forward Results
  ToolType Selected = ToolSelect;
  if (ToolSelect == ToolType::All) {
    if (CompilerSubCommand.is_selected()) {
      Selected = ToolType::Compiler;
    } else if (ParseSubCommand.is_selected()) {
      Selected = ToolType::Parse;
    } else if (EncodeSubCommand.is_selected()) {
      Selected = ToolType::Encode;
    } else if (ObjdumpSubCommand.is_selected()) {
      Selected = ToolType::Objdump;
    } else if (StripSubCommand.is_selected()) {
      Selected = ToolType::Strip;
    } else if (WastSubCommand.is_selected()) {
      Selected = ToolType::Wast;
    } else if (Wast2JsonSubCommand.is_selected()) {
      Selected = ToolType::Wast2Json;
    } else if (Wast2WatSubCommand.is_selected()) {
      Selected = ToolType::Wast2Wat;
    } else if (InstantiateSubCommand.is_selected()) {
      Selected = ToolType::Instantiate;
    } else if (ValidateSubCommand.is_selected()) {
      Selected = ToolType::Validate;
    } else {
      Selected = ToolType::Tool;
    }
  }
  switch (Selected) {
  case ToolType::Compiler:
    CompilerOptions.inheritLoggingOptions(ToolOptions);
    return Compiler(CompilerOptions);
  case ToolType::Parse:
    ParseOptions.inheritGlobalOptions(ToolOptions);
    return ParseTool(ParseOptions);
  case ToolType::Encode:
    EncodeOptions.inheritLoggingOptions(ToolOptions);
    return EncodeTool(EncodeOptions);
  case ToolType::Objdump:
    ObjdumpOptions.inheritLoggingOptions(ToolOptions);
    return ObjdumpTool(ObjdumpOptions);
  case ToolType::Strip:
    StripOptions.inheritLoggingOptions(ToolOptions);
    return StripTool(StripOptions);
  case ToolType::Wast:
    WastOptions.inheritLoggingOptions(ToolOptions);
    return WastTool(WastOptions);
  case ToolType::Wast2Json:
    Wast2JsonOptions.inheritLoggingOptions(ToolOptions);
    return Wast2JsonTool(Wast2JsonOptions);
  case ToolType::Wast2Wat:
    Wast2WatOptions.inheritLoggingOptions(ToolOptions);
    return Wast2WatTool(Wast2WatOptions);
  case ToolType::Instantiate:
    InstantiateOptions.inheritGlobalOptions(ToolOptions);
    return InstantiateTool(InstantiateOptions);
  case ToolType::Validate:
    ValidateOptions.inheritGlobalOptions(ToolOptions);
    return ValidateTool(ValidateOptions);
  default:
    return Tool(ToolOptions);
  }
}

} // namespace Driver
} // namespace WasmEdge
