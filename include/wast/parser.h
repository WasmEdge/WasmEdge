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
#include "wat/literal.h"
#include "wat/tree_sitter.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace WasmEdge {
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

  // Parse the literal Text with Parse. A literal that is not valid is a
  // malformed expectation, so report it on Where and give zero.
  template <typename T>
  T literal(WAT::Node Where, std::string_view Text,
            Expect<T> (*Parse)(std::string_view)) {
    if (auto V = Parse(Text)) {
      return *V;
    }
    reportError(Where, "literal is not valid or out of range");
    return T{};
  }

  WAT::Node scalarOperand(WAT::Node Where, WAT::Cursor &C, bool AllowNaN);
  bool isNumeric(WAT::Node N) const;
  Result::NaNPattern nanPattern(WAT::Node N) const;
  std::string_view firstKeyword(WAT::Node N) const;
  std::string_view decodeQuoted(WAT::Node N);
  std::string_view identifier(WAT::Node N);
  std::string_view own(WAT::Node N, Expect<std::string> S,
                       std::string_view Message);
  TypeCode heapTypeToCode(WAT::Node N);

  // Pack the lanes of a v128 of the shape Shape. Lane K stays zero if Skip(K)
  // is true. A wrong shape, lane count, or lane is reported on Where.
  template <typename SkipFn>
  uint128_t packV128(WAT::Node Where, std::string_view Shape,
                     const std::vector<std::string_view> &Lanes, SkipFn Skip) {
    uint128_t V128{};
    const auto S = WAT::simdShapeOf(Shape);
    if (!S || Lanes.size() != WAT::simdShapeLanes(*S)) {
      reportError(Where, "v128 shape or lane count is not valid");
      return V128;
    }
    for (size_t K = 0; K < Lanes.size(); ++K) {
      if (!Skip(K) && !WAT::setSimdLane(V128, *S, K, Lanes[K])) {
        reportError(Where, "literal is not valid or out of range");
      }
    }
    return V128;
  }
  /// @}

  /// \name Parse functions for the constants and the results
  /// @{
  template <typename T, TypeCode TC>
  void parseConstExprNumeric(WAT::Node N, WAT::Cursor &C,
                             std::vector<ValVariant> &Args,
                             std::vector<ValType> &Types,
                             Expect<T> (*ParseFn)(std::string_view)) {
    const WAT::Node Operand = scalarOperand(N, C, false);
    Args.emplace_back(
        Operand.isNull() ? T{} : literal(Operand, nodeText(Operand), ParseFn));
    Types.emplace_back(TC);
  }
  void parseConstExprV128(WAT::Node N, WAT::Cursor &C,
                          std::vector<ValVariant> &Args,
                          std::vector<ValType> &Types);
  void parseConstExprRefNull(WAT::Node N, WAT::Cursor &C,
                             std::vector<ValVariant> &Args,
                             std::vector<ValType> &Types);
  void parseConstExprRefOpaque(WAT::Node N, WAT::Cursor &C,
                               std::vector<ValVariant> &Args,
                               std::vector<ValType> &Types, TypeCode Code);
  void parseConstExprRefFunc(WAT::Cursor &C, std::vector<ValVariant> &Args,
                             std::vector<ValType> &Types);
  void parseConstExpr(WAT::Node N, std::vector<ValVariant> &Args,
                      std::vector<ValType> &Types);

  // Parse a scalar result of the type TC. A float result can also be a NaN
  // pattern.
  template <typename T, TypeCode TC>
  Result parseResultScalar(WAT::Node N, WAT::Cursor &C,
                           Expect<T> (*ParseFn)(std::string_view)) {
    constexpr bool IsFloat = TC == TypeCode::F32 || TC == TypeCode::F64;
    Result R;
    R.Type = ValType(TC);
    R.Value = T(0);
    const WAT::Node Operand = scalarOperand(N, C, IsFloat);
    if (Operand.isNull()) {
      return R;
    }
    if (auto NaN = nanPattern(Operand); NaN != Result::NaNPattern::None) {
      R.NaN = NaN;
    } else {
      R.Value = literal(Operand, nodeText(Operand), ParseFn);
    }
    return R;
  }
  Result parseResultV128(WAT::Cursor &C);
  Result parseResultRefNull(WAT::Cursor &C);
  Result parseResultHostRef(WAT::Cursor &C, TypeCode Code);
  Result parseResultOpaqueRef(WAT::Cursor &C, TypeCode Code);
  Result makeOpaqueRefResult(TypeCode Code);
  Result parseResultConst(WAT::Node N);
  /// @}

  /// \name Parse functions for the actions and the modules
  /// @{
  Action parseAction(WAT::Node N);
  void parseModuleHeader(WAT::Node N, ScriptCommand &Cmd);
  static void resolveModuleSource(ScriptCommand &Cmd);
  /// @}

  /// \name Convert functions for the commands
  /// @{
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
  // The script that parseScript builds.
  Script CurScript;
  std::string_view SourceView;
  bool HasError = false;
  /// @}
};

} // namespace WAST
} // namespace WasmEdge
