// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/wast/parser.h - WAST parser flow control class definition ===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the declaration of the Parser class, which controls the
/// flow of parsing a WebAssembly script (.wast) into its commands.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/errcode.h"
#include "common/filesystem.h"
#include "common/types.h"
#include "wast/script.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace WasmEdge {

namespace WAT {
class Cursor;
class Node;
} // namespace WAT

namespace WAST {

/// WAST script parser flow control class.
class Parser {
public:
  Parser() = default;
  ~Parser() noexcept = default;

  /// Parse script from file path.
  Expect<Script> parseScript(const std::filesystem::path &FilePath);

  /// Parse script from source text.
  Expect<Script> parseScript(std::string Source);

private:
  /// \name Helper functions
  /// @{
  std::string_view nodeText(WAT::Node N) const;
  void reportError(uint32_t Line, std::string_view Message);
  void reportError(WAT::Node N, std::string_view Message);
  WAT::Node scalarOperand(WAT::Node Where, WAT::Cursor &C, bool AllowNaN);
  bool isNumeric(WAT::Node N) const;
  Result::NaNPattern nanPattern(WAT::Node N) const;
  std::string_view firstKeyword(WAT::Node N) const;
  std::string_view decodeQuoted(WAT::Node N);
  std::string_view identifier(WAT::Node N);
  std::string_view own(WAT::Node N, Expect<std::string> S,
                       std::string_view Message);
  TypeCode heapTypeToCode(WAT::Node N);
  /// @}

  /// \name Parse functions for the constants
  /// @{
  /// Parse the constant N, which is an argument of an action or, if IsResult
  /// is true, an expected result. Only a result takes a pattern.
  Result parseConst(WAT::Node N, bool IsResult);
  Result parseConstScalar(WAT::Node N, WAT::Cursor &C, TypeCode Code,
                          bool IsResult);
  Result parseConstV128(WAT::Node N, WAT::Cursor &C, bool IsResult);
  Result parseConstRefNull(WAT::Node N, WAT::Cursor &C, bool IsResult);
  Result parseConstHostRef(WAT::Node N, WAT::Cursor &C, TypeCode Code,
                           bool IsResult);
  Result parseConstOpaqueRef(WAT::Cursor &C, TypeCode Code);
  /// @}

  /// \name Parse functions for the actions and the modules
  /// @{
  Action parseAction(WAT::Node N);
  void parseModuleHeader(WAT::Node N, ScriptCommand &Cmd);
  /// @}

  /// \name Convert functions for the commands
  /// @{
  static uint32_t getLine(WAT::Node N);
  static ScriptCommand newCommand(WAT::Node N, CommandType Type);
  ScriptCommand convertModule(WAT::Node N, WAT::Cursor &C);
  ScriptCommand convertRegister(WAT::Node N, WAT::Cursor &C);
  ScriptCommand convertActionCommand(WAT::Node N);
  ScriptCommand convertAssertReturn(WAT::Node N, WAT::Cursor &C);
  ScriptCommand convertAssertion(WAT::Node N, WAT::Cursor &C, CommandType Type);
  ScriptCommand convertThread(WAT::Node N, WAT::Cursor &C);
  ScriptCommand convertWait(WAT::Node N, WAT::Cursor &C);
  std::optional<CommandType> commandKind(WAT::Node N) const;
  ScriptCommand convertCommand(WAT::Node Child);
  /// @}

  /// \name Parser members
  /// @{
  /// The script that parseScript builds.
  Script CurScript;
  std::string_view SourceView;
  bool HasError = false;
  /// The count of the thread commands around the command in conversion.
  uint32_t ThreadDepth = 0;

  /// A script nests at most this count of thread commands, which bounds the
  /// recursion of the conversion and the threads of a run.
  static inline constexpr uint32_t MaxThreadDepth = 100;
  /// @}
};

} // namespace WAST
} // namespace WasmEdge
