// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/wast/json.h - WAST JSON writer class definition ----------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the declaration of the JsonWriter class, which writes
/// the JSON form of a WebAssembly script (.wast) in the format of wast2json.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/configure.h"
#include "common/filesystem.h"
#include "common/types.h"
#include "wast/script.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace WAST {

/// WAST script JSON writer class.
class JsonWriter {
public:
  /// The module files of a script go to OutputDir, with the names Stem.N.wasm
  /// and Stem.N.wat.
  JsonWriter(const Configure &Conf, std::filesystem::path OutputDir,
             std::string Stem)
      : Conf(Conf), OutputDir(std::move(OutputDir)), Stem(std::move(Stem)) {}

  /// Print the script Script, which the file SourceName holds. Give nothing
  /// if a command has no JSON form or a module file is not written.
  std::optional<std::string> printScript(const Script &Script,
                                         std::string_view SourceName);

private:
  /// \name Print functions
  /// @{
  void printString(std::string_view Str);
  void printId(std::string_view Key, std::string_view Id);
  void printV128(uint128_t Value, std::string_view Shape,
                 const std::vector<Result::NaNPattern> &LaneNaN);
  void printConst(const ValVariant &Val, const ValType &Type,
                  std::string_view Shape);
  void printResult(const Result &Res);
  void printAction(const Action &Act);
  void printModule(const ScriptCommand &Cmd);
  void printCommand(const ScriptCommand &Cmd);
  /// @}

  /// Report that the command at the line Line has no JSON form.
  void reportError(uint32_t Line, std::string_view Message);

  /// \name Writer members
  /// @{
  const Configure Conf;
  const std::filesystem::path OutputDir;
  const std::string Stem;
  std::string Out;
  uint32_t ModuleCount = 0;
  bool HasError = false;
  /// @}
};

} // namespace WAST
} // namespace WasmEdge
