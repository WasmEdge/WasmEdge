// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "wast/json.h"

#include "common/spdlog.h"
#include "loader/serialize.h"
#include "wat/parser.h"

#include <cstdlib>
#include <fstream>
#include <ios>
#include <iterator>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace WAST {

namespace {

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

// Give the number of the host reference Ref, which the host object of
// makeHostRef holds.
uint64_t getHostRefNumber(const RefVariant &Ref) noexcept {
  const auto *Number = Ref.getExternPtr<uint64_t>();
  return Number != nullptr ? *Number : 0;
}

} // namespace

// Print the JSON form of a script. See "include/wast/json.h".
std::optional<std::string>
JsonWriter::printScript(const Script &Script, std::string_view SourceName) {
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

void JsonWriter::printV128(uint128_t Value, std::string_view Shape,
                           const std::vector<Result::NaNPattern> &LaneNaN) {
  // Vector: the lanes of its shape, such as f32x4, from the lowest. A lane is
  // its bits in decimal, or a NaN pattern. No shape gives the four i32 lanes.
  const auto Pos = Shape.find('x');
  uint32_t LaneCount = 0;
  if (Pos != std::string_view::npos) {
    LaneCount = static_cast<uint32_t>(
        std::strtoul(std::string(Shape.substr(Pos + 1)).c_str(), nullptr, 10));
  }
  std::string_view LaneType = Shape.substr(0, Pos);
  if (LaneCount != 2 && LaneCount != 4 && LaneCount != 8 && LaneCount != 16) {
    LaneType = "i32"sv;
    LaneCount = 4;
  }
  const uint32_t LaneBits = 128 / LaneCount;
  const uint64_t Mask =
      LaneBits == 64 ? UINT64_MAX : (UINT64_C(1) << LaneBits) - 1;
  fmt::format_to(std::back_inserter(Out),
                 "{{\"type\": \"v128\", \"lane_type\": \"{}\", \"value\": ["sv,
                 LaneType);
  for (uint32_t I = 0; I < LaneCount; ++I) {
    if (I > 0) {
      Out += ", "sv;
    }
    if (I < LaneNaN.size() && LaneNaN[I] != Result::NaNPattern::None) {
      Out += LaneNaN[I] == Result::NaNPattern::Canonical
                 ? "\"nan:canonical\""sv
                 : "\"nan:arithmetic\""sv;
    } else {
      fmt::format_to(std::back_inserter(Out), "\"{}\""sv,
                     static_cast<uint64_t>(Value >> (I * LaneBits)) & Mask);
    }
  }
  Out += "]}"sv;
}

void JsonWriter::printConst(const ValVariant &Val, const ValType &Type,
                            std::string_view Shape) {
  // Constant: {"type": type, "value": bits} with the bits in decimal, or the
  // number of a host reference, or "null".
  if (!Type.isRefType() && Type.getCode() == TypeCode::V128) {
    printV128(Val.get<uint128_t>(), Shape, {});
    return;
  }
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
  if (Type.getCode() == TypeCode::I32 || Type.getCode() == TypeCode::F32) {
    fmt::format_to(std::back_inserter(Out), ", \"value\": \"{}\"}}"sv,
                   Val.get<uint32_t>());
  } else {
    fmt::format_to(std::back_inserter(Out), ", \"value\": \"{}\"}}"sv,
                   Val.get<uint64_t>());
  }
}

void JsonWriter::printResult(const Result &Res) {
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
  if (!Res.Type.isRefType() && Res.Type.getCode() == TypeCode::V128) {
    printV128(Res.Value.get<uint128_t>(), Res.V128Shape, Res.V128LaneNaN);
    return;
  }
  if (Res.NaN != Result::NaNPattern::None) {
    fmt::format_to(
        std::back_inserter(Out), "{{\"type\": \"{}\", \"value\": \"{}\"}}"sv,
        getTypeName(Res.Type),
        Res.NaN == Result::NaNPattern::Canonical ? "nan:canonical"sv
                                                 : "nan:arithmetic"sv);
    return;
  }
  printConst(Res.Value, Res.Type, {});
}

void JsonWriter::printAction(const Action &Act) {
  // Action: {"type": "invoke", "module": id?, "field": name, "args": const*}
  //        |{"type": "get", "module": id?, "field": name}
  Out += Act.Type == ActionType::Invoke ? "{\"type\": \"invoke\""sv
                                        : "{\"type\": \"get\""sv;
  if (Act.ModuleName) {
    printId("module"sv, *Act.ModuleName);
  }
  Out += ", \"field\": "sv;
  printString(Act.FieldName);
  if (Act.Type == ActionType::Invoke) {
    Out += ", \"args\": ["sv;
    for (size_t I = 0; I < Act.Args.size(); ++I) {
      if (I > 0) {
        Out += ", "sv;
      }
      printConst(Act.Args[I], Act.ArgTypes[I],
                 I < Act.ArgShapes.size() ? std::string_view(Act.ArgShapes[I])
                                          : std::string_view());
    }
    Out += ']';
  }
  Out += '}';
}

void JsonWriter::printModule(const ScriptCommand &Cmd) {
  // Module file: "filename": name, "module_type": "binary" | "text". A text
  // becomes a binary. It stays a text in an assert_malformed, and in an
  // assert_invalid that quotes it, as wast2json keeps it.
  std::string_view Bytes = Cmd.ModuleSource;
  std::vector<Byte> Binary;
  bool IsText = Cmd.ModType == ModuleType::Text;
  const bool KeepsText =
      Cmd.Type == CommandType::AssertMalformed ||
      (Cmd.Type == CommandType::AssertInvalid && Cmd.IsQuoted);
  if (IsText && !KeepsText) {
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
      reportError(Cmd.Line, "the text module has no binary form"sv);
    }
  }

  const std::string FileName = fmt::format("{}.{}.{}"sv, Stem, ModuleCount++,
                                           IsText ? "wat"sv : "wasm"sv);
  // A stream that failed to open is in a failed state, and the close writes
  // the buffer, so the check after the close covers the whole output.
  const auto Path = OutputDir / u8path(FileName);
  std::ofstream File(Path, std::ios::binary);
  File.write(Bytes.data(), static_cast<std::streamsize>(Bytes.size()));
  File.close();
  if (!File) {
    spdlog::error("Failed to write file: {}"sv, u8string(Path));
    HasError = true;
  }

  Out += ", \"filename\": "sv;
  printString(FileName);
  Out += IsText ? ", \"module_type\": \"text\""sv
                : ", \"module_type\": \"binary\""sv;
}

void JsonWriter::printCommand(const ScriptCommand &Cmd) {
  // Command: {"type": type, "line": line, ...} with the fields of the type.
  // The module form of assert_trap has the type of an instantiation trap.
  std::string_view Type;
  switch (Cmd.Type) {
  case CommandType::Module:
    Type = "module"sv;
    break;
  case CommandType::ModuleDefinition:
    Type = "module_definition"sv;
    break;
  case CommandType::ModuleInstance:
    Type = "module_instance"sv;
    break;
  case CommandType::Register:
    Type = "register"sv;
    break;
  case CommandType::Action:
    Type = "action"sv;
    break;
  case CommandType::AssertReturn:
    Type = "assert_return"sv;
    break;
  case CommandType::AssertTrap:
    Type = Cmd.Act ? "assert_trap"sv : "assert_uninstantiable"sv;
    break;
  case CommandType::AssertExhaustion:
    Type = "assert_exhaustion"sv;
    break;
  case CommandType::AssertInvalid:
    Type = "assert_invalid"sv;
    break;
  case CommandType::AssertMalformed:
    Type = "assert_malformed"sv;
    break;
  case CommandType::AssertUnlinkable:
    Type = "assert_unlinkable"sv;
    break;
  case CommandType::AssertUninstantiable:
    Type = "assert_uninstantiable"sv;
    break;
  case CommandType::AssertException:
    Type = "assert_exception"sv;
    break;
  case CommandType::Thread:
    Type = "thread"sv;
    break;
  case CommandType::Wait:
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
  case CommandType::Module:
  case CommandType::ModuleDefinition:
    if (Cmd.ModuleName) {
      printId("name"sv, *Cmd.ModuleName);
    }
    printModule(Cmd);
    break;
  case CommandType::ModuleInstance:
    if (Cmd.ModuleName) {
      printId("name"sv, *Cmd.ModuleName);
    }
    if (Cmd.DefinitionName) {
      printId("definition"sv, *Cmd.DefinitionName);
    }
    break;
  case CommandType::Register:
    if (Cmd.ModuleName) {
      printId("name"sv, *Cmd.ModuleName);
    }
    Out += ", \"as\": "sv;
    printString(Cmd.RegisterName);
    break;
  case CommandType::AssertReturn: {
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
  case CommandType::Action:
  case CommandType::AssertException:
    Out += ", \"action\": "sv;
    printAction(*Cmd.Act);
    break;
  case CommandType::AssertExhaustion:
    Out += ", \"action\": "sv;
    printAction(*Cmd.Act);
    PrintText();
    break;
  case CommandType::AssertTrap:
  case CommandType::AssertInvalid:
  case CommandType::AssertMalformed:
  case CommandType::AssertUnlinkable:
  case CommandType::AssertUninstantiable:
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
  case CommandType::Thread: {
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
  case CommandType::Wait:
    if (Cmd.ThreadName) {
      printId("thread"sv, *Cmd.ThreadName);
    }
    break;
  }
  Out += '}';
}

void JsonWriter::reportError(uint32_t Line, std::string_view Message) {
  spdlog::error("WAST line {}: {}"sv, Line, Message);
  HasError = true;
}

} // namespace WAST
} // namespace WasmEdge
