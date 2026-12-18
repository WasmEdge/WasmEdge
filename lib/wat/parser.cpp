// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "wat/parser.h"
#include "common/errcode.h"
#include "common/errinfo.h"
#include "common/spdlog.h"
#include "wat/lexical.h"
#include "wat/literal.h"

#include <cctype>
#include <cstddef>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

using namespace std::string_view_literals;

namespace WasmEdge {
namespace WAT {

namespace {

// Decode the id Ref, and find it in Map. A malformed id and a missing id both
// give the error code Err.
template <typename MapT>
Expect<const typename MapT::mapped_type *>
lookupId(const MapT &Map, std::string_view Ref, ErrCode::Value Err) {
  EXPECTED_TRY(auto Decoded,
               decodeIdentifier(Ref).map_error([Err](auto) { return Err; }));
  auto It = Map.find(Decoded);
  if (It == Map.end()) {
    return Unexpect(Err);
  }
  return &It->second;
}

} // anonymous namespace

bool Parser::maybeWAT(Span<const uint8_t> Input) noexcept {
  // WAT text starts with '(' after an optional UTF-8 BOM, whitespace, and ';;'
  // line comments. Real .wat and .wast headers often have these three items. A
  // WASM binary starts with '\0asm' (NUL), so it can never match. A '(;' block
  // comment also starts with '(', and this function accepts it. Nonempty text
  // that holds only whitespace and ';;' line comments is an empty module, as
  // the module abbreviation of the spec permits. An empty buffer stays with
  // the binary loader, because it is also an empty binary, and the binary
  // loader reports it. The parser does the full validation.
  const std::string_view Text(reinterpret_cast<const char *>(Input.data()),
                              Input.size());
  const size_t N = Text.size();
  size_t I = hasUTF8BOM(Text) ? 3 : 0;
  while (I < N) {
    const uint8_t B = Input[I];
    if (isWatSpace(B)) {
      ++I;
    } else if (B == ';' && I + 1 < N && Input[I + 1] == ';') {
      // This is a ';;' line comment. Skip to the end of the line.
      I = lineCommentEnd(Text, I + 2);
    } else {
      break;
    }
  }
  if (I == N) {
    return N > 0;
  }
  return Input[I] == '(';
}

// module ::= ( module id? modulefield* )
// This is the main entry. It parses the source into a parse tree, and converts
// the tree into an AST::Module with two passes: the first pass collects the
// indices, and the second pass builds the module.
Expect<AST::Module> Parser::parseModule(std::string_view Src) {
  const Tree ParseTree(Src);
  Source = Src;
  Syms.clear();
  Order = {};
  ImportCounts = {};
  FuncTypeIndices.clear();
  FuncTypesSeen = 0;
  ImplicitTypeUses.clear();

  std::vector<size_t> AnnotationStarts;
  EXPECTED_TRY(scanSourceCharacters(Source, &AnnotationStarts));

  Node Root = ParseTree.rootNode();
  if (Root.isNull()) {
    return Unexpect(ErrCode::Value::WatUnexpectedEnd);
  }

  const bool HasError = Root.hasError();
  {
    // Walk the leaves once. Keep the first error of each check, and report
    // them in the order of the checks.
    Expect<void> ReservedRes, AnnotationRes, AdjacentRes;
    std::vector<std::pair<size_t, size_t>> AnnotationRanges;
    Node Prev;
    Root.forEachLeaf([&](Node Leaf, bool IsAnnotation) {
      if (IsAnnotation) {
        AnnotationRanges.emplace_back(Leaf.startByte(), Leaf.endByte());
        if (AnnotationRes) {
          AnnotationRes = checkAnnotation(Leaf.text(Source));
        }
        return;
      }
      if (ReservedRes) {
        ReservedRes = checkReservedLeaf(HasError, Leaf, AnnotationStarts);
      }
      if (AdjacentRes && !HasError && !Prev.isNull() &&
          Prev.endByte() == Leaf.startByte()) {
        AdjacentRes = checkAdjacentTokens(Prev.text(Source), Leaf.text(Source));
      }
      Prev = Leaf;
    });
    EXPECTED_TRY(ReservedRes);
    EXPECTED_TRY(AnnotationRes);
    EXPECTED_TRY(
        checkBareAnnotations(Root, AnnotationStarts, AnnotationRanges));
    EXPECTED_TRY(AdjacentRes);
  }

  // The root holds one module or a bare sequence of module fields.
  EXPECTED_TRY(auto Fields, moduleFields(Root));

  // Pass 1: collect identifiers and assign indices.
  EXPECTED_TRY(collectIndices(Fields));

  // Pass 2: build AST::Module.
  AST::Module Mod;
  Mod.getMagic() = {0x00, 0x61, 0x73, 0x6D};
  Mod.getVersion() = {0x01, 0x00, 0x00, 0x00};
  CurMod = &Mod;
  auto Built = buildModule(Root, Fields, Mod);
  CurMod = nullptr;
  EXPECTED_TRY(Built);
  finalizeModule(Mod);

  // If the conversion is successful but a parse error occurred, return the
  // parse error.
  if (HasError) {
    return Unexpect(classifyError(Root, AnnotationStarts));
  }

  return Mod;
}

Expect<AST::Module> Parser::parseModule(Span<const uint8_t> Code) {
  return parseModule(std::string_view(
      reinterpret_cast<const char *>(Code.data()), Code.size()));
}

void Parser::SymbolTable::clear() {
  for (auto &Map : Names) {
    Map.clear();
  }
  Next.fill(0);
  Labels.clear();
  LabelStack.clear();
  FieldNames.clear();
}

void Parser::SymbolTable::clearLocals() {
  Names[static_cast<size_t>(IndexSpace::Local)].clear();
  next(IndexSpace::Local) = 0;
  Labels.clear();
  LabelStack.clear();
}

Expect<void> Parser::SymbolTable::define(IndexSpace Space, std::string Name,
                                         ErrCode::Value DupErr) {
  uint32_t &Idx = next(Space);
  if (!Name.empty() &&
      !Names[static_cast<size_t>(Space)].emplace(std::move(Name), Idx).second) {
    return Unexpect(DupErr);
  }
  ++Idx;
  return {};
}

Expect<void> Parser::SymbolTable::pushLabel(std::string_view Label) {
  std::string Name;
  if (!Label.empty()) {
    // An empty id, such as $ or $"", is an error, and not a block with no
    // label.
    EXPECTED_TRY(Name, decodeIdentifier(Label));
  }
  if (!Name.empty()) {
    Labels[Name].push_back(static_cast<uint32_t>(LabelStack.size()));
  }
  LabelStack.push_back(std::move(Name));
  return {};
}

void Parser::SymbolTable::popLabel() {
  auto L = std::move(LabelStack.back());
  LabelStack.pop_back();
  if (!L.empty()) {
    auto It = Labels.find(L);
    It->second.pop_back();
    if (It->second.empty()) {
      Labels.erase(It);
    }
  }
}

bool Parser::isIndexOrId(Node N) {
  const auto Type = nodeType(N);
  return Type == NodeType::U || Type == NodeType::Id;
}

Expect<void> Parser::expectIndexOrId(Node N) {
  if (likely(isIndexOrId(N))) {
    return {};
  }
  return Unexpect(ErrCode::Value::WatUnexpectedToken);
}

Expect<uint32_t> Parser::SymbolTable::resolveIdx(const NameMap &Map,
                                                 std::string_view Ref) const {
  if (!Ref.empty() && Ref[0] == '$') {
    EXPECTED_TRY(auto Idx, lookupId(Map, Ref, ErrCode::Value::WatUnknownId));
    return *Idx;
  }
  // This is a numeric index in decimal or in 0x hex. An index that does not
  // fit in a u32 is malformed. An index that is out of range of its space is
  // not a syntax error. The validator reports it, as it does for a binary
  // module.
  return parseUint32(Ref);
}

Expect<uint32_t> Parser::SymbolTable::resolve(IndexSpace Space,
                                              std::string_view Ref) const {
  return resolveIdx(Names[static_cast<size_t>(Space)], Ref);
}

Expect<uint32_t> Parser::SymbolTable::resolveLabel(std::string_view Ref) const {
  if (!Ref.empty() && Ref[0] == '$') {
    EXPECTED_TRY(auto Depths,
                 lookupId(Labels, Ref, ErrCode::Value::WatUnknownLabel));
    return static_cast<uint32_t>(LabelStack.size() - 1 - Depths->back());
  }
  // This is a numeric label. A label index that does not fit in 32 bits is
  // out of range, as for every other index.
  return parseUint32(Ref).map_error([](auto E) {
    return E == ErrCode::Value::WatI32ConstOutOfRange
               ? E
               : ErrCode::Value::WatUnknownLabel;
  });
}

Expect<uint32_t> Parser::SymbolTable::resolveField(uint32_t TypeIdx,
                                                   std::string_view Ref) const {
  // A numeric field index that is out of range is an error, and it does not
  // wrap. A type without field names gives an empty map.
  static const NameMap NoNames;
  auto It = FieldNames.find(TypeIdx);
  return resolveIdx(It == FieldNames.end() ? NoNames : It->second, Ref);
}

std::optional<Parser::ExternKind> Parser::externKind(std::string_view KW) {
  using IndexSpace = SymbolTable::IndexSpace;
  static constexpr std::pair<std::string_view, ExternKind> Kinds[] = {
      {"func"sv,
       {ExternalType::Function, IndexSpace::Func,
        ErrCode::Value::WatDuplicateFunc}},
      {"table"sv,
       {ExternalType::Table, IndexSpace::Table,
        ErrCode::Value::WatDuplicateTable}},
      {"memory"sv,
       {ExternalType::Memory, IndexSpace::Memory,
        ErrCode::Value::WatDuplicateMemory}},
      {"global"sv,
       {ExternalType::Global, IndexSpace::Global,
        ErrCode::Value::WatDuplicateGlobal}},
      {"tag"sv,
       {ExternalType::Tag, IndexSpace::Tag, ErrCode::Value::WatDuplicateId}},
  };
  return lookupKeyword(Kinds, KW);
}

std::string_view Parser::nodeText(Node N) const { return N.text(Source); }

NodeType Parser::peekType(const Cursor &C) const {
  if (!C.valid()) {
    return NodeType::Unknown;
  }
  return nodeType(C.node());
}

std::string_view Parser::peekKeyword(const Cursor &C) const {
  return peekType(C) == NodeType::Keyword ? nodeText(C.node()) : ""sv;
}

bool Parser::sexprMatch(const Cursor &C, std::string_view KW) const {
  return C.valid() && sexprMatch(C.node(), KW);
}

bool Parser::sexprMatch(Node N, std::string_view KW) const {
  if (nodeType(N) != NodeType::Sexpr) {
    return false;
  }
  Cursor FC(N);
  return peekKeyword(FC) == KW;
}

Expect<uint32_t> Parser::takeIdx(Cursor &C, SymbolTable::IndexSpace Space) {
  Node Imm = C.node();
  EXPECTED_TRY(expectIndexOrId(Imm));
  EXPECTED_TRY(auto Idx, Syms.resolve(Space, nodeText(Imm)));
  C.next();
  return Idx;
}

Expect<uint32_t> Parser::takeLabelIdx(Cursor &C) {
  Node Imm = C.node();
  EXPECTED_TRY(expectIndexOrId(Imm));
  EXPECTED_TRY(auto Idx, Syms.resolveLabel(nodeText(Imm)));
  C.next();
  return Idx;
}

Expect<void> Parser::takeOptIdx(Cursor &C, SymbolTable::IndexSpace Space,
                                uint32_t &Idx) {
  if (isIndexOrId(C.node())) {
    EXPECTED_TRY(Idx, takeIdx(C, Space));
  }
  return {};
}

Expect<std::pair<uint32_t, uint32_t>>
Parser::takeOptIdxPair(Cursor &C, SymbolTable::IndexSpace Space) {
  if (!isIndexOrId(C.node())) {
    return std::pair<uint32_t, uint32_t>{0, 0};
  }
  EXPECTED_TRY(auto First, takeIdx(C, Space));
  EXPECTED_TRY(auto Second, takeIdx(C, Space));
  return std::pair{First, Second};
}

Expect<std::pair<std::optional<uint32_t>, uint32_t>>
Parser::takeOptIdxThenIdx(Cursor &C, SymbolTable::IndexSpace First,
                          SymbolTable::IndexSpace Second) {
  Node Imm = C.node();
  EXPECTED_TRY(expectIndexOrId(Imm));
  C.next();
  if (!isIndexOrId(C.node())) {
    // The only index is the second one.
    EXPECTED_TRY(auto SecondIdx, Syms.resolve(Second, nodeText(Imm)));
    return std::pair<std::optional<uint32_t>, uint32_t>{std::nullopt,
                                                        SecondIdx};
  }
  EXPECTED_TRY(auto FirstIdx, Syms.resolve(First, nodeText(Imm)));
  EXPECTED_TRY(auto SecondIdx, takeIdx(C, Second));
  return std::pair<std::optional<uint32_t>, uint32_t>{FirstIdx, SecondIdx};
}

std::string_view Parser::takeOptionalId(Cursor &C) const {
  if (peekType(C) != NodeType::Id) {
    return {};
  }
  auto Text = nodeText(C.node());
  C.next();
  return Text;
}

Expect<std::string> Parser::takeName(Cursor &C) {
  if (peekType(C) != NodeType::String) {
    return Unexpect(ErrCode::Value::WatUnexpectedToken);
  }
  EXPECTED_TRY(auto Name, parseString(nodeText(C.node())));
  C.next();
  return Name;
}

namespace {
// Give a key for the function type FT. Two function types have the same key
// if and only if they are equal.
std::string funcTypeKey(const AST::FunctionType &FT) {
  std::string Key;
  const auto Append = [&Key](const std::vector<ValType> &Types) {
    const auto Count = static_cast<uint32_t>(Types.size());
    Key.append(reinterpret_cast<const char *>(&Count), sizeof(Count));
    for (const auto &Type : Types) {
      Key.push_back(static_cast<char>(Type.getCode()));
      Key.push_back(static_cast<char>(Type.getHeapTypeCode()));
      const uint32_t Idx = Type.getTypeIndex();
      Key.append(reinterpret_cast<const char *>(&Idx), sizeof(Idx));
    }
  };
  Append(FT.getParamTypes());
  Append(FT.getReturnTypes());
  return Key;
}
} // namespace

uint32_t Parser::findOrCreateFuncType(AST::FunctionType FuncTy,
                                      AST::Module &Mod) {
  auto &Types = Mod.getTypeSection().getContent();
  // Add the types that came after the last call to the map. A type in a rec
  // group of two types or more has a distinct identity, even if the structure
  // is equal, so only a standalone type or a rec group of one type can be
  // used again. An inline function-type abbreviation also gives a final type
  // with no supertype. A definition that is not final, or that has a
  // supertype, has a different identity.
  for (; FuncTypesSeen < Types.size(); ++FuncTypesSeen) {
    const auto &Type = Types[FuncTypesSeen];
    if (Type.getRecursiveInfo().RecTypeSize > 1) {
      continue;
    }
    if (Type.isFinal() && Type.getSuperTypeIndices().empty() &&
        Type.getCompositeType().isFunc()) {
      FuncTypeIndices.emplace(
          funcTypeKey(Type.getCompositeType().getFuncType()),
          static_cast<uint32_t>(FuncTypesSeen));
    }
  }
  const auto NewIdx = static_cast<uint32_t>(Types.size());
  const auto [It, Inserted] =
      FuncTypeIndices.emplace(funcTypeKey(FuncTy), NewIdx);
  if (!Inserted) {
    return It->second;
  }
  Types.emplace_back(std::move(FuncTy));
  Types.back().setTypeIndex(NewIdx);
  FuncTypesSeen = Types.size();
  return NewIdx;
}

bool Parser::hasInlineSexpr(Node N, std::string_view KW) const {
  for (Cursor HC(N); HC.valid(); HC.next()) {
    if (sexprMatch(HC, KW)) {
      return true;
    }
  }
  return false;
}

// A func, table, memory, global, or tag with an inline import is an import,
// not a definition. An example is (func (import "m" "f") ...). The import
// comes after the optional id and the inline exports, as in
// convertInlineImportExport, so the test does not read the rest of the field.
bool Parser::hasInlineImport(Node N) const {
  Cursor C(N);
  C.next(); // Skip the keyword.
  takeOptionalId(C);
  while (sexprMatch(C, "export"sv)) {
    C.next();
  }
  return sexprMatch(C, "import"sv);
}

Expect<void> Parser::checkMutGlobalImport(const AST::GlobalType &GT) const {
  if (GT.getValMut() == ValMut::Var) {
    return needProposal(Proposal::ImportExportMutGlobals,
                        ErrCode::Value::MalformedMutability);
  }
  return {};
}

Expect<void> Parser::needProposal(Proposal P, ErrCode::Value Code) const {
  if (likely(Conf.hasProposal(P))) {
    return {};
  }
  if (!QuietProposal) {
    spdlog::error(ErrInfo::InfoProposal(P));
  }
  return Unexpect(Code);
}

Expect<void> Parser::checkInstrProposal(OpCode Code) const {
  if (auto Res = Conf.isInstrNeedProposal(Code); unlikely(!!Res)) {
    return needProposal(*Res, ErrCode::Value::IllegalOpCode);
  }
  return {};
}

Expect<void> Parser::checkMemIdxProposal() const {
  // The binary format holds a zero byte for the memory before the Multiple
  // Memories proposal.
  return needProposal(Proposal::MultiMemories,
                      ErrCode::Value::ZeroByteExpected);
}

ErrCode::Value Parser::refTypeFailCode() const {
  return Conf.hasProposal(Proposal::ReferenceTypes)
             ? ErrCode::Value::MalformedRefType
             : ErrCode::Value::MalformedElemType;
}

} // namespace WAT
} // namespace WasmEdge
