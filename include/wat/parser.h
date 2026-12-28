// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/wat/parser.h - WAT parser flow control class definition --===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the declaration of the Parser class, which controls the
/// flow of parsing the WebAssembly Text Format (.wat) into an AST::Module.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "ast/module.h"
#include "common/configure.h"
#include "common/errcode.h"
#include "common/hash.h"
#include "common/span.h"
#include "common/types.h"
#include "wat/tree_sitter.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace WAT {

/// Append the End instruction that closes the expression of Instrs.
Expect<void> appendExprEnd(AST::InstrBuf &Instrs, uint32_t Offset = 0);

/// WAT parser flow control class.
class Parser {
public:
  Parser(const Configure &Conf) noexcept : Conf(Conf) {}
  ~Parser() noexcept = default;

  /// Examine a buffer and find if its content is WAT text or a WASM binary.
  ///
  /// The function skips a UTF-8 BOM, whitespace, and ';;' line comments at the
  /// start of the buffer. The function then returns true if the next byte is
  /// '(', or if a nonempty buffer holds nothing else. Such a buffer is an empty
  /// module. An empty buffer is not WAT, so the binary loader reports it. This
  /// rule is sufficient, because a WASM binary starts with '\0asm'. The
  /// function does not validate the content. The parser does that.
  static bool maybeWAT(Span<const uint8_t> Input) noexcept;

  /// Give the type code of the abstract heap type keyword KW, such as func,
  /// with the proposal that it needs, or no value if KW is not such a keyword.
  static std::optional<std::pair<TypeCode, Proposal>>
  absHeapType(std::string_view KW) noexcept;

  /// Parse module from WAT source text. The function first builds a CST. Then
  /// it converts the CST into the WasmEdge internal AST.
  Expect<AST::Module> parseModule(std::string_view Src);

  /// Parse module from the bytes of WAT source text.
  Expect<AST::Module> parseModule(Span<const uint8_t> Code);

  /// Give the byte offset of the token that the last parse read last. A
  /// failed parse stopped at this token, or directly after it.
  size_t getLastOffset() const noexcept { return LastOffset; }

private:
  /// \name Check functions of the source before the conversion
  /// @{
  Expect<void> checkReservedLeaf(bool HasError, Node Leaf,
                                 Span<const size_t> AnnotationStarts) const;
  Expect<void> checkBareAnnotations(
      Node Root, Span<const size_t> AnnotationStarts,
      Span<const std::pair<size_t, size_t>> AnnotationRanges) const;
  /// @}

  /// The names and the next index of each index space of a module.
  struct SymbolTable {
    enum class IndexSpace : uint8_t {
      Type,
      Func,
      Table,
      Memory,
      Global,
      Tag,
      Elem,
      Data,
      Local,
    };
    static constexpr size_t SpaceCount =
        static_cast<size_t>(IndexSpace::Local) + 1;
    using NameMap = std::unordered_map<std::string, uint32_t, Hash::Hash>;

    // The names and the next index of each index space.
    std::array<NameMap, SpaceCount> Names;
    std::array<uint32_t, SpaceCount> Next{};
    std::unordered_map<std::string, std::vector<uint32_t>, Hash::Hash> Labels;
    // The map from a struct field name to a field index, for each type.
    std::unordered_map<uint32_t, NameMap> FieldNames;
    std::vector<std::string> LabelStack;

    void clear();
    void clearLocals();
    Expect<void> pushLabel(std::string_view Label);
    void popLabel();

    uint32_t &next(IndexSpace Space) {
      return Next[static_cast<size_t>(Space)];
    }
    /// Give the next index of the space Space to the name Name, and advance
    /// the index. An empty name only advances the index. If the name exists,
    /// return the error code DupErr.
    Expect<void> define(IndexSpace Space, std::string Name,
                        ErrCode::Value DupErr);

    Expect<uint32_t> resolveIdx(const NameMap &Map, std::string_view Ref) const;
    Expect<uint32_t> resolve(IndexSpace Space, std::string_view Ref) const;
    Expect<uint32_t> resolveLabel(std::string_view Ref) const;
    Expect<uint32_t> resolveField(uint32_t TypeIdx, std::string_view Ref) const;
  };

  /// The kind of a func, table, memory, global, or tag field, import, or
  /// export.
  struct ExternKind {
    ExternalType Type;
    SymbolTable::IndexSpace Space;
    /// The error code of a name that the space already holds.
    ErrCode::Value DupErr;
  };
  /// Give the kind of the keyword KW, or no value if KW is not such a kind.
  static std::optional<ExternKind> externKind(std::string_view KW);

  /// The rule for the parameter ids of a typeuse, a block type, or a functype.
  enum class ParamIds : uint8_t {
    /// A parameter cannot have an id, as in a block type.
    None,
    /// The ids bind names, so they must differ, as in a typeuse.
    Distinct,
    /// The ids are for documentation only, as in a functype. They can repeat.
    Free,
  };

  /// \name Convert functions for the module
  /// @{
  /// Give the module fields of the root. The root holds one (module ...)
  /// sexpr, or a bare sequence of module fields. Anything else at the root
  /// is malformed.
  Expect<std::vector<Node>> moduleFields(Node Root) const;
  // Pass 1: Collect identifiers and assign indices
  Expect<void> collectIndices(Span<const Node> Fields);
  Expect<void> collectModuleField(Node Field);
  // Pass 2: Build AST sections
  Expect<void> buildModule(Node Root, Span<const Node> Fields);
  Expect<void> buildModuleField(Node Field);
  void collectImplicitTypes(Node Root);
  void collectTypeUse(Cursor &C, ParamIds Ids);
  void finalizeModule();
  /// @}

  /// \name Convert functions for the types
  /// @{
  Expect<void> convertTypedef(Node N);
  Expect<void> convertRecType(Node N);
  Expect<AST::SubType> convertSubType(Node N, uint32_t TypeIdx);
  Expect<void> convertCompType(Node N, std::string_view KW, uint32_t TypeIdx,
                               AST::CompositeType &CompType);
  Expect<AST::FunctionType> convertFuncType(Node N);
  Expect<ValType> convertValType(Node N);
  /// Convert a reference type. If AsValType is true, the type is a value type,
  /// which needs the Reference Types proposal, as in Loader::loadValType.
  Expect<ValType> convertRefType(Node N, bool AsValType = false);
  Expect<ValType> convertRefTypeSexpr(Node N, bool AsValType = false);
  Expect<ValType> convertHeapType(Node N);
  Expect<std::vector<AST::FieldType>> convertStructFields(Node N,
                                                          uint32_t TypeIdx);
  Expect<AST::FieldType> convertArrayField(Node N);
  Expect<AST::FieldType> convertFieldType(Node N);
  Expect<ValType> convertStorageType(Node N);
  Expect<ValType> convertMutOperand(Node MutNode,
                                    Expect<ValType> (Parser::*Convert)(Node));
  Expect<AST::FieldType> parseMutField(Node MutNode);
  /// @}

  /// \name Convert functions for the sections
  /// @{
  Expect<void> takeImportNames(Cursor &C, AST::ImportDesc &Desc);
  Expect<std::pair<ExternKind, Cursor>> takeExternDesc(Cursor &C);
  Expect<AST::ImportDesc> convertInlineImport(Cursor &FC);
  Expect<void> convertInlineExport(Cursor &FC, ExternalType ExtType,
                                   uint32_t Idx);
  Expect<void> convertImport(Node N);
  void addImport(AST::ImportDesc Desc);
  Expect<void> convertImportDesc(ExternalType ExtType, Cursor &C,
                                 AST::ImportDesc &Desc);
  Expect<bool> convertInlineImportExport(Cursor &C, ExternalType ExtType,
                                         uint32_t Idx);
  Expect<void> convertExport(Node N);
  void addExport(std::string_view Name, ExternalType ExtType, uint32_t Idx);
  Expect<void> convertFunc(Node N);
  Expect<std::optional<uint32_t>>
  beginImportableField(Cursor &C, ExternalType ExtType, size_t DefCount);
  Expect<void> convertTable(Node N);
  Expect<void> convertTableInlineElem(Cursor &C, uint32_t TableIdx, bool Is64);
  Expect<void> convertMemory(Node N);
  Expect<void> convertGlobal(Node N);
  Expect<void> convertStart(Node N);
  Expect<void> convertElem(Node N);
  Expect<void> convertData(Node N);
  Expect<void> convertTag(Node N);
  Expect<void> convertWrappedExpr(Node N, std::string_view KW,
                                  AST::Expression &Expr);
  Expect<void> convertOffset(Cursor &C, AST::Expression &Expr);
  Expect<AST::Expression> convertElemItem(Node N);
  /// The prefix of an elemlist: the type of the segment, and true if the
  /// items are elemexprs.
  struct ElemListPrefix {
    ValType RefType;
    bool IsExpr;
  };
  Expect<std::optional<ElemListPrefix>> takeElemListPrefix(Cursor &C);
  Expect<void> appendElemItems(Cursor &C, std::optional<bool> IsExpr,
                               std::vector<AST::Expression> &Out);
  bool hasSegmentIds() const;
  Expect<void> needSegmentIds() const;
  Expect<bool> takeLegacySegmentTarget(Cursor &C, SymbolTable::IndexSpace Space,
                                       uint32_t &Idx);
  Expect<bool> takeSegmentUse(Cursor &C, std::string_view KW,
                              SymbolTable::IndexSpace Space, uint32_t &Idx);
  Expect<void> appendDataString(Cursor &C, std::vector<Byte> &Out);
  /// @}

  /// \name Convert functions for the instructions
  /// @{
  /// Take the cursor C, convert its remaining instructions into Expr, and
  /// append the implicit end at the byte offset EndOffset.
  Expect<void> convertExpression(Cursor C, AST::Expression &Expr,
                                 uint32_t EndOffset = 0);
  Expect<void> convertMixedInstrSeq(Cursor C, AST::InstrBuf &Instrs);

  Expect<void> convertPlainInstr(Cursor &C, OpCode Code, uint32_t Offset,
                                 AST::InstrBuf &Instrs);
  Expect<uint32_t> dispatchPlainInstr(Cursor &C, OpCode Code, uint32_t Offset,
                                      AST::InstrBuf &Instrs);
  Expect<void> convertFoldedInstr(Node N, AST::InstrBuf &Instrs);

  // The explicit stack of the instruction converter.
  struct InstrFrame;
  Expect<void> runInstrFrames(std::vector<InstrFrame> &Stack,
                              AST::InstrBuf &Instrs);
  Expect<void> convertFlatInstr(InstrFrame &F, Node Child,
                                AST::InstrBuf &Instrs);
  Expect<void> convertFoldedBlock(std::vector<InstrFrame> &Stack,
                                  AST::InstrBuf &Instrs);
  Expect<void> checkClosingLabel(Cursor &C);
  Expect<void>
  parseCatchClauses(Cursor &C,
                    std::vector<AST::Instruction::CatchDescriptor> &CatchList);

  // The category functions. The flat path (convertMixedInstrSeq) and the
  // folded path (convertPlainInstr) both use them. The cursor points at the
  // first immediate after the opcode keyword. They give the record position.
  Expect<uint32_t> convertSelectOp(Cursor &C, uint32_t Offset,
                                   AST::InstrBuf &Instrs);
  Expect<uint32_t> convertConstOp(Cursor &C, OpCode Code, uint32_t Offset,
                                  AST::InstrBuf &Instrs);
  Expect<uint32_t> convertVarOp(Cursor &C, OpCode Code, uint32_t Offset,
                                AST::InstrBuf &Instrs);
  Expect<uint32_t> convertBranchOp(Cursor &C, OpCode Code, uint32_t Offset,
                                   AST::InstrBuf &Instrs);
  Expect<uint32_t> convertCallOp(Cursor &C, OpCode Code, uint32_t Offset,
                                 AST::InstrBuf &Instrs);
  Expect<uint32_t> convertRefOp(Cursor &C, OpCode Code, uint32_t Offset,
                                AST::InstrBuf &Instrs);
  Expect<uint32_t> convertTableOp(Cursor &C, OpCode Code, uint32_t Offset,
                                  AST::InstrBuf &Instrs);
  Expect<uint32_t> convertMemControlOp(Cursor &C, OpCode Code, uint32_t Offset,
                                       AST::InstrBuf &Instrs);
  Expect<uint32_t> convertGCOp(Cursor &C, OpCode Code, uint32_t Offset,
                               AST::InstrBuf &Instrs);
  Expect<uint32_t> convertSimdConstOp(Cursor &C, OpCode Code, uint32_t Offset,
                                      AST::InstrBuf &Instrs);
  Expect<uint32_t> convertMemLoadStoreOp(Cursor &C, OpCode Code, uint32_t Align,
                                         uint32_t Offset,
                                         AST::InstrBuf &Instrs);
  Expect<uint32_t> convertSimdLaneOp(Cursor &C, OpCode Code, uint32_t Offset,
                                     AST::InstrBuf &Instrs);
  /// @}

  /// \name Helper functions
  /// @{
  // ERROR node classification
  ErrCode::Value classifyError(Node Root,
                               Span<const size_t> AnnotationStarts) const;

  std::string_view nodeText(Node N) const;
  /// Return true if N is an Id or a U token.
  static bool isIndexOrId(Node N);
  /// Make sure that N is an Id or a U token.
  Expect<void> expectIndexOrId(Node N) const;

  /// Give the node type at the current position of the cursor C.
  NodeType peekType(const Cursor &C) const;
  /// Give the text of the keyword at C, or an empty view if C is not at a
  /// keyword.
  std::string_view peekKeyword(const Cursor &C) const;

  /// Make sure that C is at the end of its sexpr.
  Expect<void> expectEnd(const Cursor &C) const {
    if (unlikely(C.valid())) {
      LastOffset = C.node().startByte();
      return Unexpect(ErrCode::Value::WatUnexpectedToken);
    }
    return {};
  }

  /// Return true if C is at a Sexpr, and its first keyword child is KW.
  bool sexprMatch(const Cursor &C, std::string_view KW) const;
  /// Return true if N is a Sexpr, and its first keyword child is KW.
  bool sexprMatch(Node N, std::string_view KW) const;

  /// Take the index of the space Space at C, and move C past it. The token
  /// must be an Id or a U.
  Expect<uint32_t> takeIdx(Cursor &C, SymbolTable::IndexSpace Space);
  /// Take a type index at C, as takeIdx does.
  Expect<uint32_t> takeTypeIdx(Cursor &C) {
    return takeIdx(C, SymbolTable::IndexSpace::Type);
  }
  /// Take zero or two indices of the space Space at C, as table.copy and
  /// memory.copy do. An absent index is 0.
  Expect<std::pair<uint32_t, uint32_t>>
  takeOptIdxPair(Cursor &C, SymbolTable::IndexSpace Space);
  /// Take an optional index of the space First and an index of the space
  /// Second at C, as table.init and memory.init do. An absent first index is
  /// std::nullopt.
  Expect<std::pair<std::optional<uint32_t>, uint32_t>>
  takeOptIdxThenIdx(Cursor &C, SymbolTable::IndexSpace First,
                    SymbolTable::IndexSpace Second);
  /// Take a label index at C, as takeIdx does.
  Expect<uint32_t> takeLabelIdx(Cursor &C);
  /// If C is at an Id or a U, take the index of the space Space into Idx.
  /// Otherwise, keep Idx and C.
  Expect<void> takeOptIdx(Cursor &C, SymbolTable::IndexSpace Space,
                          uint32_t &Idx);
  /// If C is at an Id, give its text and move C past it. Otherwise, give an
  /// empty view.
  std::string_view takeOptionalId(Cursor &C) const;
  /// Take the string token at C as a name, and move C past it.
  Expect<std::string> takeName(Cursor &C);

  /// The clauses of a typeuse or of a block type.
  struct TypeUseClauses {
    /// The byte offset of the first clause.
    size_t Offset = 0;
    std::optional<uint32_t> TypeIdx;
    AST::FunctionType Inline;
    /// The id of each inline parameter, or an empty string.
    std::vector<std::string> ParamNames;
    bool HasParam = false;
    bool HasResult = false;
    /// Return true if a (param ...) or a (result ...) clause comes. The
    /// syntax order uses this test.
    bool hasInline() const noexcept { return HasParam || HasResult; }
    /// Return true if the inline clauses declare a type. An empty (param) or
    /// (result) declares nothing, so it does not have to match a (type ...).
    bool hasInlineTypes() const noexcept {
      return !Inline.getParamTypes().empty() ||
             !Inline.getReturnTypes().empty();
    }
  };
  Expect<TypeUseClauses> parseTypeUseClauses(
      Cursor &C, ParamIds Ids,
      ErrCode::Value ResultBeforeParamErr = ErrCode::Value::WatUnexpectedToken);
  Expect<uint32_t> resolveTypeUse(TypeUseClauses &Use);
  Expect<uint32_t> resolveTypeUse(Cursor &C, ParamIds Ids = ParamIds::Distinct);
  Expect<void> checkTypeUseIdx(uint32_t TypeIdx, bool HasInline,
                               const AST::FunctionType &Inline) const;
  Expect<void> parseParamList(Cursor &FC, std::vector<ValType> &Types,
                              bool AcceptParamId,
                              std::vector<std::string> *Names);
  Expect<void> parseResultList(Cursor &RC, std::vector<ValType> &Types);
  std::optional<bool> peekAddrType(const Cursor &C) const;
  bool atLimits(const Cursor &C, std::optional<bool> AddrType) const;
  Expect<void> takeAbbrevAddrType(Cursor &C, bool Is64);
  Expect<AST::Limit> parseLimits(Cursor &C, bool AllowShared = true);
  Expect<AST::TableType> parseTabletype(Cursor &C);
  Expect<AST::GlobalType> parseGlobaltype(Cursor &C);
  Expect<BlockType> parseBlockType(Cursor &C);
  /// Return true if C is at a (param ...) or a (result ...) clause.
  bool atInlineClause(const Cursor &C) const;
  /// If collectImplicitTypes resolved the inline typeuse at C, move C past
  /// its clauses and give its type index.
  std::optional<uint32_t> takeImplicitTypeUse(Cursor &C);

  /// Find a function type that is equal to FuncTy. If there is no such type,
  /// make a new one. The function returns the type index.
  uint32_t findOrCreateFuncType(AST::FunctionType FuncTy);

  /// Make sure that the proposal P is on. If it is off, log the proposal and
  /// return the error code Code. The code is the same code that the binary
  /// loader gives for the same module, so that the two front ends agree.
  Expect<void> needProposal(Proposal P, ErrCode::Value Code) const;
  /// Make sure that the proposals of the instruction Code are on.
  Expect<void> checkInstrProposal(OpCode Code) const;
  /// Make sure that the Multiple Memories proposal is on for a memory index in
  /// the text. Before the proposal, the text grammar has no memory index, so
  /// an explicit 0 also needs the proposal. memory.size, memory.grow,
  /// memory.fill, memory.copy, and memory.init use this check. A load or a
  /// store holds its memory index in the memarg flags, and it uses a
  /// different error code.
  Expect<void> checkMemIdxProposal() const;
  /// Make sure that a mutable global import has its proposal.
  Expect<void> checkMutGlobalImport(const AST::GlobalType &GT) const;
  /// Return true if the field N holds an inline (import ...) sexpr.
  bool hasInlineImport(Node N) const;
  /// Return true if the field N holds a child sexpr that starts with KW.
  bool hasInlineSexpr(Node N, std::string_view KW) const;
  /// Give the error code of a reference type that a proposal gates. The binary
  /// loader gives a different code before the Reference Types proposal.
  ErrCode::Value refTypeFailCode() const;
  /// @}

  /// \name Parser members
  /// @{
  SymbolTable Syms;
  std::string_view Source;
  // The byte offset of the token that the parser read last. The read
  // functions are const, and they also set it.
  mutable size_t LastOffset = 0;
  // The module in conversion. parseModule() resets it for each module.
  AST::Module Mod;
  const Configure Conf;
  // The implicit-type walk resolves a typeuse before pass 2 and ignores its
  // errors. While this flag is true, needProposal does not log, so that the
  // log holds only the errors that pass 2 reports.
  bool QuietProposal = false;

  // The state of the import order. parseModule() resets it for each module.
  struct OrderState {
    bool HasFuncDef = false;
    bool HasTableDef = false;
    bool HasMemoryDef = false;
    bool HasGlobalDef = false;
    bool HasTagDef = false;
    bool HasStart = false;
  } Order;
  // An instruction names a data segment, so the binary form needs the data
  // count section. parseModule() resets it for each module.
  bool HasDataIdx = false;
  // The count of the imports of each external type. parseModule() resets it for
  // each module.
  static constexpr size_t ExternCount =
      static_cast<size_t>(ExternalType::Tag) + 1;
  std::array<uint32_t, ExternCount> ImportCounts{};
  // The first index of each function type that an inline typeuse can use
  // again. The key comes from funcTypeKey. The types before the index
  // FuncTypesSeen are in the map. parseModule() resets both for each module.
  std::unordered_map<std::string, uint32_t, Hash::Hash> FuncTypeIndices;
  size_t FuncTypesSeen = 0;
  // The type index of each inline typeuse and block type that
  // collectImplicitTypes resolved. The key is the start byte of the first
  // (param ...) or (result ...) clause. Pass 2 then skips the clauses and does
  // not resolve them again. parseModule() resets the map for each module.
  std::unordered_map<uint32_t, uint32_t> ImplicitTypeUses;
  /// @}
};

} // namespace WAT
} // namespace WasmEdge
