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
#include "common/configure.h"
#include "common/errcode.h"
#include "common/span.h"
#include "common/types.h"

#include <array>
#include <cstdint>
#include <ostream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Loader {

class Printer {
public:
  Printer(const Configure &Conf) noexcept : Conf(Conf) {}
  ~Printer() noexcept = default;

  /// Print a WASM module in the text format.
  Expect<std::string> printModule(const AST::Module &Mod);
  /// Print a WASM module in the text format to a stream, a piece at a time.
  Expect<void> printModule(const AST::Module &Mod, std::ostream &OS);
  /// Check that a WASM module prints. A function over the limit of the locals
  /// in the configuration does not print, unless only the outline is printed.
  Expect<void> checkModule(const AST::Module &Mod) const;

  /// Print only the outline of a module: "..." is in place of the body of a
  /// function, and of the content of a segment or of a custom section.
  void setSkeleton(bool IsOn) noexcept { IsSkeleton = IsOn; }
  /// Print the instructions in the folded form.
  void setFoldInstructions(bool IsOn) noexcept { IsFolded = IsOn; }
  /// Give an identifier to each index that has no name.
  void setNameUnnamed(bool IsOn) noexcept { IsNameUnnamed = IsOn; }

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

  /// An instruction of the folded form, with the indices of the instructions
  /// that give its operands.
  struct FoldedInstr {
    std::string Text;
    std::vector<uint32_t> Operands;
    uint32_t ResultCnt = 0;
  };
  /// An open block of the folded form, with the instructions of its body. An
  /// if also has its condition, and its first branch after an else.
  struct FoldedBlock {
    OpCode Code = OpCode::Block;
    uint32_t ParamCnt = 0;
    uint32_t ResultCnt = 0;
    bool HasElse = false;
    std::string Text;
    std::vector<uint32_t> Instrs;
    std::vector<uint32_t> Condition;
    std::vector<uint32_t> Then;
  };

  /// \name Print functions for WASM sections.
  /// @{
  void printSection(const AST::CustomSection &Sec, std::string_view Place);
  void printSection(const AST::TypeSection &Sec);
  void printSection(const AST::ImportSection &Sec);
  void printSection(const AST::FunctionSection &Sec);
  void printSection(const AST::TableSection &Sec);
  void printSection(const AST::MemorySection &Sec);
  void printSection(const AST::TagSection &Sec);
  void printSection(const AST::GlobalSection &Sec);
  void printSection(const AST::ExportSection &Sec);
  void printSection(const AST::StartSection &Sec);
  void printSection(const AST::ElementSection &Sec);
  void printSection(const AST::DataCountSection &Sec);
  void printSection(const AST::CodeSection &Sec);
  void printSection(const AST::DataSection &Sec);
  /// @}

  /// \name Print functions for the other nodes of AST.
  /// @{
  void printSegment(const AST::TableSegment &Seg, uint32_t Idx);
  void printSegment(const AST::GlobalSegment &Seg, uint32_t Idx);
  void printSegment(const AST::ElementSegment &Seg, uint32_t Idx);
  void printSegment(const AST::CodeSegment &Seg, uint32_t Idx);
  void printSegment(const AST::DataSegment &Seg, uint32_t Idx);
  void printDesc(const AST::ImportDesc &Desc, uint32_t Idx);
  void printDesc(const AST::ExportDesc &Desc);
  void printHeapType(const ValType &Type);
  void printRefType(const ValType &Type);
  void printValType(const ValType &Type);
  void printLimit(const AST::Limit &Lim);
  void printType(const AST::SubType &SType, uint32_t Idx);
  void printType(const AST::FunctionType &Type, bool WithIds = false);
  void printType(const AST::TableType &Type);
  void printType(const AST::MemoryType &Type);
  void printType(const AST::GlobalType &Type);
  void printType(const AST::FieldType &Type);
  void printType(const AST::TagType &Type);
  void printExpression(const AST::Expression &Expr, bool IsBody = false);
  void printFoldedExpression(const AST::Expression &Expr, bool IsBody);
  void printInstruction(const AST::Instruction &Instr);
  /// @}

  /// \name Helper functions
  /// @{
  /// Start a line at the current indentation.
  void startLine();
  /// Write the piece of the text in Out to the stream.
  void writePiece();
  /// Give the size of the text in print, with the pieces in the stream.
  uint64_t getTextSize() const noexcept { return WrittenSize + Out.size(); }
  /// Print Str as a string literal. Bytes is the same for a byte sequence.
  void printString(std::string_view Str);
  void printString(Span<const Byte> Bytes);
  /// Print Name as an identifier, in the quoted form if it needs one.
  void printName(std::string_view Name);
  /// Print the identifier and the index comment of a definition.
  void printId(IndexSpace Space, uint32_t Idx);
  /// Print the identifier of the index Idx, or the index if it has none: the
  /// name in Map, or one made of Kind if each index under Bound gets one.
  void printIndex(IndexSpace Space, uint32_t Idx);
  void printIndex(const NameMap *Map, std::string_view Kind, uint64_t Bound,
                  uint32_t Idx);
  /// Print a label index. In a function body, a comment gives its block.
  void printLabel(uint32_t Idx);
  /// Open the label of a block instruction of a function body, and print
  /// the comment that gives its depth if the label has no identifier.
  void openLabel();
  /// Print one parameter or local, with the identifier of the local Idx if
  /// WithId. IsOpen tells if the clause of the ones without one is open.
  void printParam(std::string_view Keyword, const ValType &Type, bool WithId,
                  uint32_t Idx, bool &IsOpen);
  /// Print a typeuse. WithClauses adds the parameters and the results, and
  /// WithIds the identifiers of the parameters of the function in print.
  void printTypeUse(uint32_t TypeIdx, bool WithClauses, bool WithIds = false);
  void printBlockType(const BlockType &Type);
  /// Print Expr as one folded instruction, or in a (Keyword ...) clause.
  void printWrappedExpr(const AST::Expression &Expr, std::string_view Keyword);

  /// Give the function type of the index TypeIdx, or null if it has none.
  const AST::FunctionType *getFuncType(uint32_t TypeIdx) const noexcept;
  /// Give the count of the indices of the space Space.
  uint64_t getIndexCount(IndexSpace Space) const noexcept;
  /// Give the count of the parameters and the locals of a defined function.
  uint64_t getLocalCount(uint32_t FuncIdx) const noexcept;
  /// Give the count of the fields of the struct type TypeIdx, or zero.
  uint64_t getFieldCount(uint32_t TypeIdx) const noexcept;
  /// Give the counts of the parameters and of the results of a block type.
  std::pair<uint32_t, uint32_t>
  getBlockArity(const BlockType &Type) const noexcept;
  /// Give the counts of the operands and of the results of the instruction
  /// Instr in the open blocks Blocks.
  std::pair<uint32_t, uint32_t>
  getArity(const AST::Instruction &Instr,
           Span<const FoldedBlock> Blocks) const noexcept;
  /// Give the name of the index Idx in Map, or null if it has none.
  const std::string *getName(const NameMap *Map, uint32_t Idx) const noexcept;
  const NameMap *getNameMap(IndexSpace Space) const noexcept {
    return &Names[static_cast<size_t>(Space)];
  }
  /// @}

  /// \name Read functions for the name section.
  /// @{
  void readNames();
  Expect<void> readNameSubsection(Byte Id, Span<const Byte> Data);
  void addName(NameMap &Map, std::unordered_set<std::string> &Used,
               uint64_t Bound, uint32_t Idx, std::string Name) const;
  /// @}

  /// \name Printer members
  /// @{
  const Configure Conf;
  /// The module in print. It is null outside of printModule.
  const AST::Module *CurMod = nullptr;
  /// The stream of the text, the size of the pieces that it has, and the
  /// piece in print.
  std::ostream *OutStream = nullptr;
  uint64_t WrittenSize = 0;
  std::string Out;
  uint32_t Indent = 0;
  /// The count of the open blocks of the function body in print.
  uint32_t LabelDepth = 0;
  bool IsInBody = false;
  /// The count of the imports of each external type.
  static inline constexpr size_t ExternCount =
      static_cast<size_t>(ExternalType::Tag) + 1;
  std::array<uint32_t, ExternCount> ImportCounts{};
  /// The names of the name section that are valid as identifiers.
  std::string ModuleName;
  std::array<NameMap, static_cast<size_t>(IndexSpace::Max)> Names;
  std::unordered_map<uint32_t, NameMap> LocalNames;
  std::unordered_map<uint32_t, NameMap> FieldNames;
  /// The local names, the count of the parameters and the locals, and the
  /// type of the function in print, or null and zero.
  const NameMap *CurLocalNames = nullptr;
  uint64_t CurLocalCount = 0;
  const AST::FunctionType *CurFuncType = nullptr;
  /// The type indices of the functions and of the tags.
  std::vector<uint32_t> FuncTypes;
  std::vector<uint32_t> TagTypes;
  /// The instructions of the folded form of the expression in print.
  std::vector<FoldedInstr> FoldedInstrs;
  /// The options of the form of the text.
  bool IsSkeleton = false;
  bool IsFolded = false;
  bool IsNameUnnamed = false;

  /// A piece of the text goes to the stream at the first line start after it
  /// reaches this size.
  static inline constexpr size_t PieceSize = 65536;
  /// The text does not indent deeper than this level, which bounds its size
  /// for deeply nested blocks.
  static inline constexpr uint32_t MaxIndent = 50;
  /// An instruction takes at most this count of instructions as its
  /// operands, which bounds the search for them.
  static inline constexpr size_t MaxFoldedOperands = 1000;
  /// @}
};

} // namespace Loader
} // namespace WasmEdge
