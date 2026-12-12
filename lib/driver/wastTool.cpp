// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/configure.h"
#include "common/filesystem.h"
#include "common/spdlog.h"
#include "driver/options.h"
#include "driver/tool.h"
#ifdef WASMEDGE_BUILD_WAT
#include "common/types.h"
#include "loader/serialize.h"
#include "wast/parser.h"
#include "wast/runner.h"
#include "wast/vmcontext.h"
#include "wat/parser.h"
#endif

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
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

// The writer of the JSON form of a script, in the format of wast2json. It
// also writes the modules of the commands to files beside the JSON file.
class JsonWriter {
public:
  JsonWriter(const Configure &Conf, std::filesystem::path OutputDir,
             std::string Stem)
      : Conf(Conf), OutputDir(std::move(OutputDir)), Stem(std::move(Stem)) {}

  // Print the script Script, which the file SourceName holds. Give nothing
  // if a command has no JSON form or a module file is not written.
  std::optional<std::string> printScript(const WAST::WastScript &Script,
                                         std::string_view SourceName);

private:
  void printString(std::string_view Str);
  void printId(std::string_view Key, std::string_view Id);
  void printConst(const ValVariant &Val, const ValType &Type);
  void printResult(const WAST::Result &Res);
  void printAction(const WAST::Action &Act);
  void printModule(const WAST::ScriptCommand &Cmd);
  void printCommand(const WAST::ScriptCommand &Cmd);

  // Report that the command at the line Line has no JSON form.
  void reportError(uint32_t Line, std::string_view Message) {
    spdlog::error("WAST line {}: {}"sv, Line, Message);
    HasError = true;
  }

  const Configure &Conf;
  const std::filesystem::path OutputDir;
  const std::string Stem;
  std::string Out;
  uint32_t ModuleCount = 0;
  bool HasError = false;
};

// Give the name of the value type Type in the JSON form, or an empty name.
std::string_view getTypeName(const ValType &Type) noexcept {
  switch (Type.isRefType() ? Type.getHeapTypeCode() : Type.getCode()) {
  case TypeCode::I32:
    return "i32"sv;
  case TypeCode::I64:
    return "i64"sv;
  case TypeCode::F32:
    return "f32"sv;
  case TypeCode::F64:
    return "f64"sv;
  case TypeCode::V128:
    return "v128"sv;
  case TypeCode::FuncRef:
    return "funcref"sv;
  case TypeCode::ExternRef:
    return "externref"sv;
  case TypeCode::AnyRef:
    return "anyref"sv;
  case TypeCode::EqRef:
    return "eqref"sv;
  case TypeCode::I31Ref:
    return "i31ref"sv;
  case TypeCode::StructRef:
    return "structref"sv;
  case TypeCode::ArrayRef:
    return "arrayref"sv;
  case TypeCode::NullRef:
    return "nullref"sv;
  case TypeCode::NullFuncRef:
    return "nullfuncref"sv;
  case TypeCode::NullExternRef:
    return "nullexternref"sv;
  case TypeCode::ExnRef:
    return "exnref"sv;
  case TypeCode::NullExnRef:
    return "nullexnref"sv;
  default:
    return {};
  }
}

// Give the number of the host reference Ref, which makeHostRef keeps in the
// low bits of the pointer.
uint32_t getHostRefNumber(const RefVariant &Ref) noexcept {
  return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(Ref.getPtr<void>()));
}

std::optional<std::string>
JsonWriter::printScript(const WAST::WastScript &Script,
                        std::string_view SourceName) {
  Out = "{\"source_filename\": "s;
  printString(SourceName);
  Out += ",\n \"commands\": ["sv;
  bool IsFirst = true;
  for (const auto &Cmd : Script.Commands) {
    Out += IsFirst ? "\n  "sv : ",\n  "sv;
    IsFirst = false;
    printCommand(Cmd);
  }
  Out += "]}\n"sv;
  if (HasError) {
    return std::nullopt;
  }
  return std::move(Out);
}

void JsonWriter::printString(std::string_view Str) {
  // A quote, a backslash, and a control character need an escape.
  Out += '"';
  for (const char Ch : Str) {
    const auto C = static_cast<uint8_t>(Ch);
    if (C == '"' || C == '\\') {
      Out += '\\';
      Out += Ch;
    } else if (C < 0x20 || C == 0x7F) {
      fmt::format_to(std::back_inserter(Out), "\\u{:04x}"sv, C);
    } else {
      Out += Ch;
    }
  }
  Out += '"';
}

void JsonWriter::printId(std::string_view Key, std::string_view Id) {
  // The parser gives an identifier without its dollar sign.
  fmt::format_to(std::back_inserter(Out), ", \"{}\": "sv, Key);
  printString("$"s + std::string(Id));
}

void JsonWriter::printConst(const ValVariant &Val, const ValType &Type) {
  // Constant: {"type": type, "value": bits} with the bits in decimal, or the
  // number of a host reference, or "null".
  fmt::format_to(std::back_inserter(Out), "{{\"type\": \"{}\""sv,
                 getTypeName(Type));
  if (Type.isRefType()) {
    const auto &Ref = Val.get<RefVariant>();
    if (Ref.isNull()) {
      Out += ", \"value\": \"null\"}"sv;
    } else {
      fmt::format_to(std::back_inserter(Out), ", \"value\": \"{}\"}}"sv,
                     getHostRefNumber(Ref));
    }
    return;
  }
  switch (Type.getCode()) {
  case TypeCode::I32:
  case TypeCode::F32:
    fmt::format_to(std::back_inserter(Out), ", \"value\": \"{}\"}}"sv,
                   Val.get<uint32_t>());
    break;
  case TypeCode::I64:
  case TypeCode::F64:
    fmt::format_to(std::back_inserter(Out), ", \"value\": \"{}\"}}"sv,
                   Val.get<uint64_t>());
    break;
  default: {
    // A vector argument keeps no shape, so it has the four i32 lanes.
    const uint128_t Value = Val.get<uint128_t>();
    Out += ", \"lane_type\": \"i32\", \"value\": ["sv;
    for (uint32_t I = 0; I < 4; ++I) {
      fmt::format_to(std::back_inserter(Out), "{}\"{}\""sv,
                     I == 0 ? ""sv : ", "sv,
                     static_cast<uint32_t>(Value >> (I * 32)));
    }
    Out += "]}"sv;
    break;
  }
  }
}

void JsonWriter::printResult(const WAST::Result &Res) {
  auto PrintPattern = [this](WAST::Result::NaNPattern NaN) {
    Out += NaN == WAST::Result::NaNPattern::Canonical ? "\"nan:canonical\""sv
                                                      : "\"nan:arithmetic\""sv;
  };

  // A bare reference result has the type "ref".
  if (Res.AnyNullRef) {
    Out += "{\"type\": \"ref\", \"value\": \"null\"}"sv;
    return;
  }
  if (Res.AnyNonNullRef) {
    Out += "{\"type\": \"ref\"}"sv;
    return;
  }
  // An opaque reference result has no value.
  if (Res.Type.isRefType() && Res.OpaqueRef) {
    fmt::format_to(std::back_inserter(Out), "{{\"type\": \"{}\"}}"sv,
                   getTypeName(Res.Type));
    return;
  }

  switch (Res.Type.getCode()) {
  case TypeCode::I32:
  case TypeCode::I64:
  case TypeCode::F32:
  case TypeCode::F64:
    if (Res.NaN != WAST::Result::NaNPattern::None) {
      fmt::format_to(std::back_inserter(Out),
                     "{{\"type\": \"{}\", \"value\": "sv,
                     getTypeName(Res.Type));
      PrintPattern(Res.NaN);
      Out += '}';
      return;
    }
    break;
  case TypeCode::V128: {
    // Vector result: the lanes of its shape, such as f32x4, from the lowest.
    // A lane is its bits in decimal, or a NaN pattern.
    const auto Pos = Res.V128Shape.find('x');
    uint32_t LaneCount = 0;
    if (Pos != std::string::npos) {
      LaneCount = static_cast<uint32_t>(
          std::strtoul(&Res.V128Shape[Pos + 1], nullptr, 10));
    }
    std::string_view LaneType = std::string_view(Res.V128Shape).substr(0, Pos);
    if (LaneCount != 2 && LaneCount != 4 && LaneCount != 8 && LaneCount != 16) {
      LaneType = "i32"sv;
      LaneCount = 4;
    }
    const uint32_t LaneBits = 128 / LaneCount;
    const uint64_t Mask =
        LaneBits == 64 ? UINT64_MAX : (UINT64_C(1) << LaneBits) - 1;
    const uint128_t Value = Res.Value.get<uint128_t>();
    fmt::format_to(
        std::back_inserter(Out),
        "{{\"type\": \"v128\", \"lane_type\": \"{}\", \"value\": ["sv,
        LaneType);
    for (uint32_t I = 0; I < LaneCount; ++I) {
      if (I > 0) {
        Out += ", "sv;
      }
      if (I < Res.V128LaneNaN.size() &&
          Res.V128LaneNaN[I] != WAST::Result::NaNPattern::None) {
        PrintPattern(Res.V128LaneNaN[I]);
      } else {
        fmt::format_to(std::back_inserter(Out), "\"{}\""sv,
                       static_cast<uint64_t>(Value >> (I * LaneBits)) & Mask);
      }
    }
    Out += "]}"sv;
    return;
  }
  default:
    break;
  }
  printConst(Res.Value, Res.Type);
}

void JsonWriter::printAction(const WAST::Action &Act) {
  // Action: {"type": "invoke", "module": id?, "field": name, "args": const*}
  //        |{"type": "get", "module": id?, "field": name}
  Out += Act.Type == WAST::ActionType::Invoke ? "{\"type\": \"invoke\""sv
                                              : "{\"type\": \"get\""sv;
  if (Act.ModuleName) {
    printId("module"sv, *Act.ModuleName);
  }
  Out += ", \"field\": "sv;
  printString(Act.FieldName);
  if (Act.Type == WAST::ActionType::Invoke) {
    Out += ", \"args\": ["sv;
    for (size_t I = 0; I < Act.Args.size(); ++I) {
      if (I > 0) {
        Out += ", "sv;
      }
      printConst(Act.Args[I], Act.ArgTypes[I]);
    }
    Out += ']';
  }
  Out += '}';
}

void JsonWriter::printModule(const WAST::ScriptCommand &Cmd) {
  // Module file: "filename": name, "module_type": "binary" | "text". A text
  // becomes a binary, except in an assert_malformed or an assert_invalid.
  std::string_view Bytes = Cmd.ModuleSource;
  std::vector<Byte> Binary;
  bool IsText = Cmd.ModType == WAST::ModuleType::Text;
  if (IsText && Cmd.Type != WAST::CommandType::AssertMalformed &&
      Cmd.Type != WAST::CommandType::AssertInvalid) {
    if (auto Mod = WAT::Parser(Conf).parseModule(Bytes)) {
      const Loader::Serializer Serializer;
      if (auto Res = Serializer.serializeModule(*Mod)) {
        Binary = std::move(*Res);
        Bytes = std::string_view(reinterpret_cast<const char *>(Binary.data()),
                                 Binary.size());
        IsText = false;
      }
    }
    if (IsText) {
      spdlog::warn("WAST line {}: the module stays in the text format."sv,
                   Cmd.Line);
    }
  }

  const std::string FileName = fmt::format("{}.{}.{}"sv, Stem, ModuleCount++,
                                           IsText ? "wat"sv : "wasm"sv);
  if (!writeFile(OutputDir / u8path(FileName), Bytes)) {
    HasError = true;
  }

  Out += ", \"filename\": "sv;
  printString(FileName);
  Out += IsText ? ", \"module_type\": \"text\""sv
                : ", \"module_type\": \"binary\""sv;
}

void JsonWriter::printCommand(const WAST::ScriptCommand &Cmd) {
  // Command: {"type": type, "line": line, ...} with the fields of the type.
  // The module form of assert_trap has the type of an instantiation trap.
  std::string_view Type;
  switch (Cmd.Type) {
  case WAST::CommandType::Module:
    Type = "module"sv;
    break;
  case WAST::CommandType::ModuleDefinition:
    Type = "module_definition"sv;
    break;
  case WAST::CommandType::ModuleInstance:
    Type = "module_instance"sv;
    break;
  case WAST::CommandType::Register:
    Type = "register"sv;
    break;
  case WAST::CommandType::Action:
    Type = "action"sv;
    break;
  case WAST::CommandType::AssertReturn:
    Type = "assert_return"sv;
    break;
  case WAST::CommandType::AssertTrap:
    Type = Cmd.Act ? "assert_trap"sv : "assert_uninstantiable"sv;
    break;
  case WAST::CommandType::AssertExhaustion:
    Type = "assert_exhaustion"sv;
    break;
  case WAST::CommandType::AssertInvalid:
    Type = "assert_invalid"sv;
    break;
  case WAST::CommandType::AssertMalformed:
    Type = "assert_malformed"sv;
    break;
  case WAST::CommandType::AssertUnlinkable:
    Type = "assert_unlinkable"sv;
    break;
  case WAST::CommandType::AssertUninstantiable:
    Type = "assert_uninstantiable"sv;
    break;
  case WAST::CommandType::AssertException:
    Type = "assert_exception"sv;
    break;
  case WAST::CommandType::Thread:
    Type = "thread"sv;
    break;
  case WAST::CommandType::Wait:
    Type = "wait"sv;
    break;
  }
  fmt::format_to(std::back_inserter(Out), "{{\"type\": \"{}\", \"line\": {}"sv,
                 Type, Cmd.Line);

  auto PrintText = [this, &Cmd]() {
    Out += ", \"text\": "sv;
    printString(Cmd.ExpectedMessage);
  };

  switch (Cmd.Type) {
  case WAST::CommandType::Module:
  case WAST::CommandType::ModuleDefinition:
    if (Cmd.ModuleName) {
      printId("name"sv, *Cmd.ModuleName);
    }
    printModule(Cmd);
    break;
  case WAST::CommandType::ModuleInstance:
    if (Cmd.ModuleName) {
      printId("name"sv, *Cmd.ModuleName);
    }
    if (Cmd.DefinitionName) {
      printId("definition"sv, *Cmd.DefinitionName);
    }
    break;
  case WAST::CommandType::Register:
    if (Cmd.ModuleName) {
      printId("name"sv, *Cmd.ModuleName);
    }
    Out += ", \"as\": "sv;
    printString(Cmd.RegisterName);
    break;
  case WAST::CommandType::AssertReturn: {
    Out += ", \"action\": "sv;
    printAction(*Cmd.Act);
    // The alternatives of one result are an "either" list. The format has no
    // form for them beside other results.
    const bool IsEither =
        Cmd.Expected.size() == 1 && Cmd.Expected[0].Alternatives.size() > 1;
    Out += IsEither ? ", \"either\": ["sv : ", \"expected\": ["sv;
    bool IsFirst = true;
    for (const auto &Expected : Cmd.Expected) {
      if (!IsEither && Expected.Alternatives.size() != 1) {
        reportError(Cmd.Line, "no JSON form for either with other results"sv);
        break;
      }
      for (const auto &Res : Expected.Alternatives) {
        if (!IsFirst) {
          Out += ", "sv;
        }
        IsFirst = false;
        printResult(Res);
      }
    }
    Out += ']';
    break;
  }
  case WAST::CommandType::Action:
  case WAST::CommandType::AssertException:
    Out += ", \"action\": "sv;
    printAction(*Cmd.Act);
    break;
  case WAST::CommandType::AssertExhaustion:
    Out += ", \"action\": "sv;
    printAction(*Cmd.Act);
    PrintText();
    break;
  case WAST::CommandType::AssertTrap:
  case WAST::CommandType::AssertInvalid:
  case WAST::CommandType::AssertMalformed:
  case WAST::CommandType::AssertUnlinkable:
  case WAST::CommandType::AssertUninstantiable:
    if (Cmd.Act) {
      Out += ", \"action\": "sv;
      printAction(*Cmd.Act);
    } else if (Cmd.InstanceOperand) {
      reportError(Cmd.Line, "no JSON form for a module instance operand"sv);
    } else {
      printModule(Cmd);
    }
    PrintText();
    break;
  case WAST::CommandType::Thread: {
    if (Cmd.ThreadName) {
      printId("name"sv, *Cmd.ThreadName);
    }
    Out += ", \"shared\": ["sv;
    bool IsFirst = true;
    for (const auto &Name : Cmd.SharedModules) {
      Out += IsFirst ? "{\"module\": "sv : ", {\"module\": "sv;
      IsFirst = false;
      printString("$"s + Name);
      Out += '}';
    }
    Out += "], \"commands\": ["sv;
    IsFirst = true;
    for (const auto &SubCmd : Cmd.SubCommands) {
      if (!IsFirst) {
        Out += ", "sv;
      }
      IsFirst = false;
      printCommand(SubCmd);
    }
    Out += ']';
    break;
  }
  case WAST::CommandType::Wait:
    if (Cmd.ThreadName) {
      printId("thread"sv, *Cmd.ThreadName);
    }
    break;
  }
  Out += '}';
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
bool writeTextModules(const WAST::WastScript &Script,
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
bool writeJson(const WAST::WastScript &Script, const Configure &Conf,
               const std::filesystem::path &Dir, const std::string &Stem,
               std::string_view SourceName) {
  JsonWriter Writer(Conf, Dir, Stem);
  const auto Json = Writer.printScript(Script, SourceName);
  if (!Json) {
    spdlog::error("Failed to convert WAST file: {}"sv, SourceName);
    return false;
  }
  return writeFile(Dir / u8path(Stem + ".json"s), *Json);
}

// Set the run mode and the limits of the options Opt to Conf. Give false for
// a mode that cannot run a script.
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

  if (!Opt.MemLim.value().empty()) {
    Conf.getRuntimeConfigure().setMaxMemoryPage(Opt.MemLim.value().back());
  }
  if (!Opt.TabLim.value().empty()) {
    Conf.getRuntimeConfigure().setMaxTableSize(Opt.TabLim.value().back());
  }
  Conf.getRuntimeConfigure().setMaxStackSize(Opt.StackLim.value());
  return true;
}

} // namespace
#endif

int WastTool([[maybe_unused]] struct DriverWastOptions &Opt) noexcept {
  std::ios::sync_with_stdio(false);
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
  // The loader takes the text modules of a script.
  Conf.setEnableWAT(true);
  for (const auto &Name : Opt.ForbiddenPlugins.value()) {
    Conf.addForbiddenPlugins(Name);
  }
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
    const auto Script = WAST::parseWast(Path);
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
