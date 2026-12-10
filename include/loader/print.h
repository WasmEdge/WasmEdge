// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/loader/print.h - Printer class definition ----------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the declaration of the Printer class, which prints an
/// AST Module in the text format.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "ast/module.h"
#include "common/errcode.h"
#include "common/span.h"
#include "common/types.h"
#include "loader/filemgr.h"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>

namespace WasmEdge {
namespace Loader {

class Printer {
public:
  Printer() noexcept = default;
  ~Printer() noexcept = default;

  /// Print a WASM module in the text format.
  Expect<std::string> printModule(const AST::Module &Mod);

private:
  /// The index spaces that the name section gives names to.
  enum class IndexSpace : uint8_t {
    Type,
    Func,
    Table,
    Memory,
    Global,
    Tag,
    Elem,
    Data,
    Max
  };
  using NameMap = std::unordered_map<uint32_t, std::string>;

  /// \name Print functions for WASM sections.
  /// @{
  void printSection(const AST::CustomSection &Sec, std::string_view Place);
  Expect<void> printSection(const AST::TypeSection &Sec);
  Expect<void> printSection(const AST::ImportSection &Sec);
  Expect<void> printSection(const AST::FunctionSection &Sec);
  Expect<void> printSection(const AST::TableSection &Sec);
  Expect<void> printSection(const AST::MemorySection &Sec);
  Expect<void> printSection(const AST::TagSection &Sec);
  Expect<void> printSection(const AST::GlobalSection &Sec);
  Expect<void> printSection(const AST::ExportSection &Sec);
  Expect<void> printSection(const AST::StartSection &Sec);
  Expect<void> printSection(const AST::ElementSection &Sec);
  Expect<void> printSection(const AST::DataCountSection &Sec);
  Expect<void> printSection(const AST::CodeSection &Sec);
  Expect<void> printSection(const AST::DataSection &Sec);
  /// @}

  /// \name Print functions for the other nodes of AST.
  /// @{
  void printSegment(const AST::TableSegment &Seg, uint32_t Idx);
  void printSegment(const AST::GlobalSegment &Seg, uint32_t Idx);
  void printSegment(const AST::ElementSegment &Seg, uint32_t Idx);
  Expect<void> printSegment(const AST::CodeSegment &Seg, uint32_t Idx);
  void printSegment(const AST::DataSegment &Seg, uint32_t Idx);
  void printDesc(const AST::ImportDesc &Desc, uint32_t Idx);
  void printDesc(const AST::ExportDesc &Desc);
  void printHeapType(const ValType &Type);
  void printRefType(const ValType &Type);
  void printValType(const ValType &Type);
  void printLimit(const AST::Limit &Lim);
  void printType(const AST::SubType &SType, uint32_t Idx);
  void printType(const AST::FunctionType &Type,
                 const NameMap *ParamNames = nullptr);
  void printType(const AST::TableType &Type);
  void printType(const AST::MemoryType &Type);
  void printType(const AST::GlobalType &Type);
  void printType(const AST::FieldType &Type);
  void printType(const AST::TagType &Type);
  void printExpression(const AST::Expression &Expr, bool IsBody = false);
  void printInstruction(const AST::Instruction &Instr);
  /// @}

  /// \name Helper functions
  /// @{
  /// Start a line at the current indentation.
  void startLine();
  /// Print Str as a string literal. Bytes is the same for a byte sequence.
  void printString(std::string_view Str);
  void printString(Span<const Byte> Bytes);
  /// Print Name as an identifier, in the quoted form if it needs one.
  void printName(std::string_view Name);
  /// Print the identifier and the index comment of a definition.
  void printId(IndexSpace Space, uint32_t Idx);
  /// Print the identifier of the index Idx, or the index if it has no name.
  void printIndex(IndexSpace Space, uint32_t Idx);
  void printIndex(const NameMap *Map, uint32_t Idx);
  /// Print a label index. In a function body, a comment gives its block.
  void printLabel(uint32_t Idx);
  /// Print one parameter or local. A run of unnamed ones shares a clause,
  /// and IsOpen tells if that clause is open.
  void printParam(std::string_view Keyword, const ValType &Type,
                  const std::string *Name, bool &IsOpen);
  /// Print a typeuse. WithClauses adds the parameters and the results.
  void printTypeUse(uint32_t TypeIdx, bool WithClauses,
                    const NameMap *ParamNames = nullptr);
  void printBlockType(const BlockType &Type);
  /// Print Expr as one folded instruction, or in a (Keyword ...) clause.
  void printWrappedExpr(const AST::Expression &Expr, std::string_view Keyword);

  /// Give the function type of the index TypeIdx, or null if it has none.
  const AST::FunctionType *getFuncType(uint32_t TypeIdx) const noexcept;
  /// Give the count of the indices of the space Space.
  uint64_t getIndexCount(IndexSpace Space) const noexcept;
  /// Give the count of the parameters and the locals of a defined function.
  uint64_t getLocalCount(uint32_t FuncIdx) const noexcept;
  /// Give the name of the index Idx in Map, or null if it has none.
  const std::string *getName(const NameMap *Map, uint32_t Idx) const noexcept;
  const NameMap *getNameMap(IndexSpace Space) const noexcept {
    return &Names[static_cast<size_t>(Space)];
  }
  /// @}

  /// \name Read functions for the name section.
  /// @{
  void readNames();
  Expect<void> readNameSubsection(uint8_t Id, Span<const Byte> Data);
  Expect<NameMap> readNameMap(FileMgr &Mgr, uint64_t Bound) const;
  /// @}

  /// \name Printer members
  /// @{
  /// The module in print. It is null outside of printModule.
  const AST::Module *CurMod = nullptr;
  std::string Out;
  uint32_t Indent = 0;
  /// The count of the open blocks of the function body in print.
  uint32_t LabelDepth = 0;
  bool IsInBody = false;
  /// The count of the imports of each external type.
  std::array<uint32_t, 5> ImportCounts{};
  /// The names of the name section that are valid as identifiers.
  std::string ModuleName;
  std::array<NameMap, static_cast<size_t>(IndexSpace::Max)> Names;
  std::unordered_map<uint32_t, NameMap> LocalNames;
  std::unordered_map<uint32_t, NameMap> FieldNames;
  /// The local names of the function in print, or null.
  const NameMap *CurLocalNames = nullptr;

  /// The text does not indent deeper than this level, which bounds its size
  /// for deeply nested blocks.
  static inline constexpr uint32_t MaxIndent = 50;
  /// A function with more locals does not print, because the text has one
  /// token for each local.
  static inline constexpr uint64_t MaxLocals = 50000;
  /// @}
};

} // namespace Loader
} // namespace WasmEdge
