// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "wast/parser.h"

#include "common/spdlog.h"
#include "wat/lexical.h"
#include "wat/literal.h"
#include "wat/parser.h"
#include "wat/tree_sitter.h"

#include <algorithm>
#include <cstddef>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace WAST {

namespace {

// The constants of a script. An argument is one of the kinds before Ref, and
// the kinds from Ref on are only patterns of an expected result.
enum class ConstKind {
  I32,
  I64,
  F32,
  F64,
  V128,
  RefNull,
  RefExtern,
  RefHost,
  Ref,
  RefFunc,
  RefEq,
  RefI31,
  RefStruct,
  RefArray,
  RefExn,
};

} // namespace

// Parse script from file path. See "include/wast/parser.h".
Expect<Script> Parser::parseScript(const std::filesystem::path &FilePath) {
  std::ifstream File(FilePath, std::ios::binary | std::ios::ate);
  if (!File.is_open()) {
    spdlog::error("Failed to open WAST file: {}"sv, u8string(FilePath));
    return Unexpect(ErrCode::Value::IllegalPath);
  }
  const std::streamoff Size = File.tellg();
  if (Size < 0) {
    spdlog::error("Failed to determine WAST file size: {}"sv,
                  u8string(FilePath));
    return Unexpect(ErrCode::Value::IllegalPath);
  }
  File.seekg(0, std::ios::beg);

  std::string Source;
  Source.resize(static_cast<size_t>(Size));
  File.read(Source.data(), Size);
  if (File.gcount() != Size) {
    spdlog::error("Failed to read WAST file: {} (read {} of {} bytes)"sv,
                  u8string(FilePath), static_cast<int64_t>(File.gcount()),
                  static_cast<int64_t>(Size));
    return Unexpect(ErrCode::Value::IllegalPath);
  }
  File.close();

  return parseScript(std::move(Source));
}

// Parse script from source text. See "include/wast/parser.h".
Expect<Script> Parser::parseScript(std::string Source) {
  // The script follows the lexical rules of WAT, also between the commands. A
  // string can hold any valid UTF-8, so a quoted module does not fail here.
  if (auto Res = WAT::scanSourceCharacters(Source, nullptr); !Res) {
    spdlog::error("Illegal character or malformed UTF-8 in the WAST script"sv);
    return Unexpect(Res.error());
  }

  // Walk a parse tree of the WAT grammar, and build a Script. The semantics
  // come from the keyword strings, as in the WAT parser.
  const WAT::Tree ParseTree(Source);
  if (ParseTree.rootNode().isNull()) {
    spdlog::error("Failed to parse the WAST script"sv);
    return Unexpect(ErrCode::Value::IllegalGrammar);
  }

  CurScript = Script();
  HasError = false;
  ThreadDepth = 0;
  CurScript.Source = std::make_unique<std::string>(std::move(Source));
  SourceView = *CurScript.Source;

  // A syntax error can hide a command, so the script is not valid. A malformed
  // module of an assertion is in a string, and makes no error here.
  WAT::Node Root = ParseTree.rootNode();
  if (Root.hasError()) {
    reportError(Root, "the script has a syntax error");
  }
  // The grammar skips each annotation as an extra, so its id is checked here.
  // Two tokens also need whitespace between them, as in WAT.
  WAT::Node Prev;
  Root.forEachLeaf([this, &Prev](WAT::Node Leaf, bool IsAnnotation) {
    if (IsAnnotation) {
      if (!WAT::checkAnnotation(Leaf.text(SourceView))) {
        reportError(Leaf, "malformed annotation");
      }
      return;
    }
    if (!Prev.isNull() && Prev.endByte() == Leaf.startByte() &&
        !WAT::checkAdjacentTokens(Prev.text(SourceView),
                                  Leaf.text(SourceView))) {
      reportError(Leaf, "two tokens need whitespace between them");
    }
    Prev = Leaf;
  });

  static constexpr std::string_view ModuleFields[] = {
      "type"sv,   "rec"sv, "import"sv, "func"sv,  "table"sv, "memory"sv,
      "global"sv, "tag"sv, "export"sv, "start"sv, "elem"sv,  "data"sv,
  };
  WAT::Cursor RC(Root);
  if (RC.valid() && WAT::nodeType(RC.node()) == WAT::NodeType::Sexpr &&
      std::find(std::begin(ModuleFields), std::end(ModuleFields),
                firstKeyword(RC.node())) != std::end(ModuleFields)) {
    // A script that starts with a module field is one module in the bare
    // form. All the top-level sexprs are the fields of this module.
    WAT::Node First = RC.node();
    WAT::Node Last = First;
    for (; RC.valid(); RC.next()) {
      Last = RC.node();
    }
    ScriptCommand Cmd = newCommand(First, CommandType::Module);
    Cmd.ModType = ModuleType::Text;
    Cmd.ModuleSource = SourceView.substr(First.startByte(),
                                         Last.endByte() - First.startByte());
    Cmd.ModulePlaces = {{0, First.startRow() + 1, First.startColumn() + 1}};
    CurScript.Commands.push_back(std::move(Cmd));
  } else {
    for (; RC.valid(); RC.next()) {
      WAT::Node Child = RC.node();
      if (WAT::nodeType(Child) != WAT::NodeType::Sexpr) {
        reportError(Child, "unexpected token at the top level");
        continue;
      }
      CurScript.Commands.push_back(convertCommand(Child));
    }
  }
  if (HasError) {
    return Unexpect(ErrCode::Value::IllegalGrammar);
  }

  return std::move(CurScript);
}

// --- Helpers, with the same pattern as the WAT parser ---

std::string_view Parser::nodeText(WAT::Node N) const {
  return N.text(SourceView);
}

// Report a malformed expectation. The conversion then fails at the end,
// so the test unit fails instead of a silent wrong expectation.
void Parser::reportError(uint32_t Line, std::string_view Message) {
  spdlog::error("WAST line {}: {}"sv, Line, Message);
  HasError = true;
}
void Parser::reportError(WAT::Node N, std::string_view Message) {
  reportError(N.startRow() + 1, Message);
}

// Take the one operand of a scalar constant from C: a number, or a NaN
// pattern if AllowNaN is true. Any other form is reported, and gives null.
WAT::Node Parser::scalarOperand(WAT::Node Where, WAT::Cursor &C,
                                bool AllowNaN) {
  WAT::Node Operand;
  for (; C.valid(); C.next()) {
    WAT::Node Child = C.node();
    const bool Accepted =
        isNumeric(Child) ||
        (AllowNaN && nanPattern(Child) != Result::NaNPattern::None);
    if (!Accepted || !Operand.isNull()) {
      reportError(Child, "unexpected operand of a constant");
      return {};
    }
    Operand = Child;
  }
  if (Operand.isNull()) {
    reportError(Where, "missing operand of a constant");
  }
  return Operand;
}

// Return true if a node is a numeric token, which is u, s, or f.
bool Parser::isNumeric(WAT::Node N) const {
  auto T = WAT::nodeType(N);
  return T == WAT::NodeType::U || T == WAT::NodeType::S ||
         T == WAT::NodeType::F;
}

// Give the NaN pattern of a node, for nan:canonical or nan:arithmetic.
Result::NaNPattern Parser::nanPattern(WAT::Node N) const {
  if (WAT::nodeType(N) != WAT::NodeType::Keyword) {
    return Result::NaNPattern::None;
  }
  auto Text = nodeText(N);
  if (Text == "nan:canonical"sv) {
    return Result::NaNPattern::Canonical;
  }
  if (Text == "nan:arithmetic"sv) {
    return Result::NaNPattern::Arithmetic;
  }
  return Result::NaNPattern::None;
}

// Return the keyword text of the first child of an sexpr node. If the first
// child is not a keyword, the function returns an empty string_view.
std::string_view Parser::firstKeyword(WAT::Node N) const {
  WAT::Cursor C(N);
  WAT::Node K = C.node();
  return WAT::nodeType(K) == WAT::NodeType::Keyword ? nodeText(K)
                                                    : std::string_view{};
}

// --- Helpers that decode the strings ---

// Decode a quoted token, a name or an expected message, with its escapes
// resolved. A token that is not a valid UTF-8 string is an error.
std::string_view Parser::decodeQuoted(WAT::Node N) {
  return own(N, WAT::parseString(nodeText(N), /*ValidateUTF8=*/true),
             "the string is not valid"sv);
}

// Decode the identifier N, as the WAT parser does ($abc -> abc,
// $"a\62" -> ab). An identifier that is not valid is an error.
std::string_view Parser::identifier(WAT::Node N) {
  return own(N, WAT::decodeIdentifier(nodeText(N)),
             "the identifier is not valid"sv);
}

// Keep the decoded token S of the node N in OwnedStrings, and give a view
// of it. A failed decoding reports Message on N, and gives an empty view.
std::string_view Parser::own(WAT::Node N, Expect<std::string> S,
                             std::string_view Message) {
  if (!S) {
    reportError(N, Message);
    return {};
  }
  CurScript.OwnedStrings.push_back(std::move(*S));
  return CurScript.OwnedStrings.back();
}

// --- Heap type keyword -> TypeCode ---

TypeCode Parser::heapTypeToCode(WAT::Node N) {
  if (const auto Found = WAT::Parser::absHeapType(nodeText(N))) {
    return Found->first;
  }
  reportError(N, "unknown heap type"sv);
  return TypeCode::FuncRef;
}

// --- Parse the constants: the arguments and the expected results ---

// An argument is a value. An expected result is a value or a pattern: a NaN
// pattern, or a reference kind that matches every reference of the kind.
Result Parser::parseConst(WAT::Node N, bool IsResult) {
  static constexpr std::pair<std::string_view, ConstKind> Kinds[] = {
      {"i32.const"sv, ConstKind::I32},
      {"i64.const"sv, ConstKind::I64},
      {"f32.const"sv, ConstKind::F32},
      {"f64.const"sv, ConstKind::F64},
      {"v128.const"sv, ConstKind::V128},
      {"ref.null"sv, ConstKind::RefNull},
      {"ref.extern"sv, ConstKind::RefExtern},
      {"ref.host"sv, ConstKind::RefHost},
      {"ref.func"sv, ConstKind::RefFunc},
      {"ref"sv, ConstKind::Ref},
      {"ref.eq"sv, ConstKind::RefEq},
      {"ref.i31"sv, ConstKind::RefI31},
      {"ref.struct"sv, ConstKind::RefStruct},
      {"ref.array"sv, ConstKind::RefArray},
      {"ref.exn"sv, ConstKind::RefExn},
  };
  const auto Kind = WAT::lookupKeyword(Kinds, firstKeyword(N));
  if (!Kind || (!IsResult && *Kind >= ConstKind::Ref)) {
    reportError(N, IsResult ? "unknown result expression"sv
                            : "unknown constant expression"sv);
    return Result{};
  }
  WAT::Cursor C(N);
  C.next();
  switch (*Kind) {
  case ConstKind::I32:
    return parseConstScalar(N, C, TypeCode::I32, IsResult);
  case ConstKind::I64:
    return parseConstScalar(N, C, TypeCode::I64, IsResult);
  case ConstKind::F32:
    return parseConstScalar(N, C, TypeCode::F32, IsResult);
  case ConstKind::F64:
    return parseConstScalar(N, C, TypeCode::F64, IsResult);
  case ConstKind::V128:
    return parseConstV128(N, C, IsResult);
  case ConstKind::RefNull:
    return parseConstRefNull(N, C, IsResult);
  case ConstKind::RefExtern:
    return parseConstHostRef(N, C, TypeCode::ExternRef, IsResult);
  case ConstKind::RefHost:
    return parseConstHostRef(N, C, TypeCode::AnyRef, IsResult);
  case ConstKind::RefFunc:
    return parseConstOpaqueRef(C, TypeCode::FuncRef);
  case ConstKind::Ref: {
    Result R = parseConstOpaqueRef(C, TypeCode::AnyRef);
    R.AnyNonNullRef = true;
    return R;
  }
  case ConstKind::RefEq:
    return parseConstOpaqueRef(C, TypeCode::EqRef);
  case ConstKind::RefI31:
    return parseConstOpaqueRef(C, TypeCode::I31Ref);
  case ConstKind::RefStruct:
    return parseConstOpaqueRef(C, TypeCode::StructRef);
  case ConstKind::RefArray:
    return parseConstOpaqueRef(C, TypeCode::ArrayRef);
  case ConstKind::RefExn:
    return parseConstOpaqueRef(C, TypeCode::ExnRef);
  }
  return Result{};
}

// A scalar constant of the type Code has one operand: a number, or a NaN
// pattern in a float result. The value of a float is its bit pattern.
Result Parser::parseConstScalar(WAT::Node N, WAT::Cursor &C, TypeCode Code,
                                bool IsResult) {
  const bool IsFloat = Code == TypeCode::F32 || Code == TypeCode::F64;
  Result R;
  R.Type = ValType(Code);
  if (Code == TypeCode::I32 || Code == TypeCode::F32) {
    R.Value = UINT32_C(0);
  } else {
    R.Value = UINT64_C(0);
  }
  const WAT::Node Operand = scalarOperand(N, C, IsResult && IsFloat);
  if (Operand.isNull()) {
    return R;
  }
  if (const auto NaN = nanPattern(Operand); NaN != Result::NaNPattern::None) {
    R.NaN = NaN;
    return R;
  }
  // Take the bits of the literal. A literal that is not valid is a malformed
  // expectation, so report it and keep zero.
  auto TakeLiteral = [this, &R, Operand](auto Parsed) {
    if (Parsed) {
      R.Value = *Parsed;
    } else {
      reportError(Operand, "literal is not valid or out of range");
    }
  };
  const auto Text = nodeText(Operand);
  switch (Code) {
  case TypeCode::I32:
    TakeLiteral(WAT::parseInt<uint32_t>(Text));
    break;
  case TypeCode::I64:
    TakeLiteral(WAT::parseInt<uint64_t>(Text));
    break;
  case TypeCode::F32:
    TakeLiteral(WAT::parseFloatBits<uint32_t>(Text));
    break;
  default:
    TakeLiteral(WAT::parseFloatBits<uint64_t>(Text));
    break;
  }
  return R;
}

// The operands are a shape and its lanes. A lane is a number, or a NaN
// pattern in a result, and such a lane stays zero.
Result Parser::parseConstV128(WAT::Node N, WAT::Cursor &C, bool IsResult) {
  Result R;
  R.Type = ValType(TypeCode::V128);
  std::string_view Shape;
  std::vector<std::string_view> Lanes;
  for (; C.valid(); C.next()) {
    WAT::Node Child = C.node();
    if (Shape.empty()) {
      if (WAT::nodeType(Child) == WAT::NodeType::Keyword) {
        Shape = nodeText(Child);
      } else {
        reportError(Child, "unexpected operand of a constant");
      }
    } else if (const auto NaN = nanPattern(Child);
               IsResult && NaN != Result::NaNPattern::None) {
      Lanes.emplace_back();
      R.V128LaneNaN.push_back(NaN);
    } else if (isNumeric(Child)) {
      Lanes.push_back(nodeText(Child));
      R.V128LaneNaN.push_back(Result::NaNPattern::None);
    } else {
      reportError(Child, "unexpected operand of a constant");
    }
  }

  uint128_t V128{};
  const auto S = WAT::simdShapeOf(Shape);
  if (!S || Lanes.size() != WAT::simdShapeLanes(*S)) {
    reportError(N, "v128 shape or lane count is not valid");
  } else {
    for (size_t K = 0; K < Lanes.size(); ++K) {
      if (R.V128LaneNaN[K] == Result::NaNPattern::None &&
          !WAT::setSimdLane(V128, *S, K, Lanes[K])) {
        reportError(N, "literal is not valid or out of range");
      }
    }
  }
  R.V128Shape = std::string(Shape);
  R.Value = V128;
  return R;
}

// An argument needs the heap type. A result with no heap type matches every
// null reference. The harness has no module types, so an index is an error.
Result Parser::parseConstRefNull(WAT::Node N, WAT::Cursor &C, bool IsResult) {
  Result R;
  TypeCode Code = TypeCode::FuncRef;
  bool HasHeapType = false;
  for (; C.valid(); C.next()) {
    WAT::Node Child = C.node();
    if (HasHeapType) {
      reportError(Child, "unexpected operand of a constant");
    } else if (WAT::nodeType(Child) == WAT::NodeType::Keyword) {
      Code = heapTypeToCode(Child);
    } else {
      reportError(Child, "unsupported heap type of a constant");
    }
    HasHeapType = true;
  }
  if (!HasHeapType && IsResult) {
    Code = TypeCode::AnyRef;
    R.AnyNullRef = true;
  } else if (!HasHeapType) {
    reportError(N, "ref.null needs a heap type");
  }
  R.Type = ValType(Code);
  R.Value = RefVariant();
  return R;
}

// A host reference has its number, with no sign. A ref.extern result with no
// number matches every external reference that is not null.
Result Parser::parseConstHostRef(WAT::Node N, WAT::Cursor &C, TypeCode Code,
                                 bool IsResult) {
  if (IsResult && Code == TypeCode::ExternRef && !C.valid()) {
    return parseConstOpaqueRef(C, Code);
  }
  uint32_t Val = 0;
  if (const WAT::Node Operand = scalarOperand(N, C, false); !Operand.isNull()) {
    const auto Parsed = WAT::parseInt<uint32_t>(nodeText(Operand));
    if (Parsed && WAT::nodeType(Operand) == WAT::NodeType::U) {
      Val = *Parsed;
    } else {
      reportError(Operand, "literal is not valid or out of range");
    }
  }
  Result R;
  R.Type = ValType(Code);
  if (auto Ref = tryMakeHostRef(Val)) {
    R.Value = *Ref;
  } else {
    reportError(N, "cannot box the host reference");
    R.Value = RefVariant();
  }
  return R;
}

// An opaque reference, such as ref.func, has no operand. It is a result that
// matches every reference of the type that is not null.
Result Parser::parseConstOpaqueRef(WAT::Cursor &C, TypeCode Code) {
  for (; C.valid(); C.next()) {
    reportError(C.node(), "unexpected operand of a constant");
  }
  Result R;
  R.Type = ValType(Code);
  R.Value = RefVariant();
  R.OpaqueRef = true;
  return R;
}

// --- Parse the actions, which are invoke and get ---

// action ::= (invoke id? name const*) | (get id? name)
// The fields come in this order, each at most once, or the action fails.
Action Parser::parseAction(WAT::Node N) {
  Action Act;
  Act.Type = ActionType::Get;
  WAT::Cursor C(N);
  if (WAT::nodeType(C.node()) == WAT::NodeType::Keyword) {
    if (nodeText(C.node()) == "invoke"sv) {
      Act.Type = ActionType::Invoke;
    }
    C.next();
  }
  if (WAT::nodeType(C.node()) == WAT::NodeType::Id) {
    Act.ModuleName = identifier(C.node());
    C.next();
  }
  if (WAT::nodeType(C.node()) == WAT::NodeType::String) {
    Act.FieldName = std::string(decodeQuoted(C.node()));
    C.next();
  } else {
    reportError(N, "the action has no field name");
  }
  for (; C.valid(); C.next()) {
    WAT::Node Child = C.node();
    if (Act.Type == ActionType::Invoke &&
        WAT::nodeType(Child) == WAT::NodeType::Sexpr) {
      Result Arg = parseConst(Child, false);
      Act.Args.push_back(Arg.Value);
      Act.ArgTypes.push_back(Arg.Type);
      Act.ArgShapes.push_back(std::move(Arg.V128Shape));
    } else {
      reportError(Child, "unexpected operand of the action");
    }
  }
  return Act;
}

// --- Read the header of a module ---

// Read the module sexpr N into Cmd: an optional "definition" or "instance"
// keyword, the ids, then an optional "binary" or "quote" keyword.
void Parser::parseModuleHeader(WAT::Node N, ScriptCommand &Cmd) {
  const bool IsCommand = Cmd.Type == CommandType::Module;
  // A text module keeps its text, and the WAT parser reports its errors.
  Cmd.ModType = ModuleType::Text;
  Cmd.ModuleSource = nodeText(N);
  WAT::Cursor C(N);
  C.next();
  auto AtKeyword = [this, &C](std::string_view Keyword) {
    return C.valid() && WAT::nodeType(C.node()) == WAT::NodeType::Keyword &&
           nodeText(C.node()) == Keyword;
  };

  // An assertion that instantiates a module can take a module instance, as
  // in the script grammar of the spec. The other assertions take a module.
  const bool InstantiatesModule =
      Cmd.Type == CommandType::AssertUnlinkable ||
      Cmd.Type == CommandType::AssertUninstantiable ||
      Cmd.Type == CommandType::AssertTrap;
  if (AtKeyword("instance"sv)) {
    if (IsCommand) {
      Cmd.Type = CommandType::ModuleInstance;
    } else if (InstantiatesModule) {
      Cmd.InstanceOperand = true;
    } else {
      reportError(C.node(), "the assertion has no module instance");
    }
    Cmd.ModuleSource = {};
    std::vector<std::string_view> Ids;
    for (C.next(); C.valid(); C.next()) {
      if (WAT::nodeType(C.node()) == WAT::NodeType::Id && Ids.size() < 2) {
        Ids.push_back(identifier(C.node()));
      } else {
        reportError(C.node(), "unexpected token in the module instance");
      }
    }
    // One id is the definition, and two ids are the instance and the
    // definition. An assertion keeps no instance, so it drops that id.
    if (Ids.size() == 2) {
      if (IsCommand) {
        Cmd.ModuleName = Ids[0];
      }
      Cmd.DefinitionName = Ids[1];
    } else if (Ids.size() == 1) {
      Cmd.DefinitionName = Ids[0];
    }
    return;
  }

  WAT::Node DefinitionKeyword;
  if (AtKeyword("definition"sv)) {
    DefinitionKeyword = C.node();
    if (IsCommand) {
      Cmd.Type = CommandType::ModuleDefinition;
    } else if (InstantiatesModule) {
      // An assertion that instantiates a module cannot take a definition,
      // because a definition makes no instance.
      reportError(C.node(), "misplaced module definition");
    }
    C.next();
  }
  if (C.valid() && WAT::nodeType(C.node()) == WAT::NodeType::Id) {
    if (IsCommand) {
      Cmd.ModuleName = identifier(C.node());
    }
    C.next();
  }

  // A binary or a quoted module holds only strings, and ModuleSource gets
  // their decoded bytes. The bytes of a quoted module are WAT text.
  if (AtKeyword("binary"sv) || AtKeyword("quote"sv)) {
    const bool IsQuote = nodeText(C.node()) == "quote"sv;
    Cmd.ModType = IsQuote ? ModuleType::Text : ModuleType::Binary;
    Cmd.IsQuoted = IsQuote;
    std::string Bytes;
    std::vector<std::pair<size_t, size_t>> Escapes;
    for (C.next(); C.valid(); C.next()) {
      WAT::Node Child = C.node();
      if (WAT::nodeType(Child) != WAT::NodeType::String) {
        reportError(Child, "unexpected token in the module");
        continue;
      }
      const size_t Size = Bytes.size();
      Escapes.clear();
      if (!WAT::appendString(nodeText(Child), Bytes,
                             IsQuote ? &Escapes : nullptr)) {
        reportError(Child, "the module has a string that is not valid");
        Bytes.resize(Size);
        continue;
      }
      if (IsQuote) {
        // The text of a string is at the place after its quote. An escape is
        // shorter in the text, so the text after it has a place of its own.
        const uint32_t Line = Child.startRow() + 1;
        const uint32_t Column = Child.startColumn() + 1;
        Cmd.ModulePlaces.push_back({Size, Line, Column + 1});
        for (const auto &[StrPos, BytePos] : Escapes) {
          Cmd.ModulePlaces.push_back(
              {BytePos, Line, Column + static_cast<uint32_t>(StrPos)});
        }
      }
    }
    CurScript.OwnedStrings.push_back(std::move(Bytes));
    Cmd.ModuleSource = CurScript.OwnedStrings.back();
    return;
  }

  // The text of the module is in the script as it is, at this place.
  Cmd.ModulePlaces = {{0, N.startRow() + 1, N.startColumn() + 1}};
  if (!DefinitionKeyword.isNull()) {
    // The module text of a definition is a plain module, with no "definition"
    // keyword and no spaces after it. The text after them keeps its place.
    const auto Src = Cmd.ModuleSource;
    const auto Pos = DefinitionKeyword.startByte() - N.startByte();
    auto After = Pos + nodeText(DefinitionKeyword).size();
    while (After < Src.size() && Src[After] == ' ') {
      ++After;
    }
    CurScript.OwnedStrings.push_back(std::string(Src.substr(0, Pos)) +
                                     std::string(Src.substr(After)));
    Cmd.ModuleSource = CurScript.OwnedStrings.back();
    Cmd.ModulePlaces.push_back({Pos, DefinitionKeyword.startRow() + 1,
                                DefinitionKeyword.startColumn() + 1 +
                                    static_cast<uint32_t>(After - Pos)});
  }
}

// --- Command converters ---

// The line of a command or of an operand is the line of its keyword, as in
// the JSON form of wast2json.
uint32_t Parser::getLine(WAT::Node N) {
  WAT::Cursor C(N);
  return (C.valid() ? C.node() : N).startRow() + 1;
}

ScriptCommand Parser::newCommand(WAT::Node N, CommandType Type) {
  ScriptCommand Cmd;
  Cmd.Type = Type;
  Cmd.Line = getLine(N);
  return Cmd;
}

ScriptCommand Parser::convertModule(WAT::Node N, WAT::Cursor &) {
  ScriptCommand Cmd = newCommand(N, CommandType::Module);
  parseModuleHeader(N, Cmd);
  return Cmd;
}

ScriptCommand Parser::convertRegister(WAT::Node N, WAT::Cursor &C) {
  ScriptCommand Cmd = newCommand(N, CommandType::Register);
  bool HasName = false;
  for (; C.valid(); C.next()) {
    WAT::Node Child = C.node();
    auto CT = WAT::nodeType(Child);
    if (CT == WAT::NodeType::String && !HasName) {
      Cmd.RegisterName = decodeQuoted(Child);
      HasName = true;
    } else if (CT == WAT::NodeType::Id && HasName && !Cmd.ModuleName) {
      Cmd.ModuleName = identifier(Child);
    } else {
      reportError(Child, "unexpected token in register");
    }
  }
  if (!HasName) {
    reportError(N, "register has no name");
  }
  return Cmd;
}

ScriptCommand Parser::convertActionCommand(WAT::Node N) {
  ScriptCommand Cmd = newCommand(N, CommandType::Action);
  Cmd.Act = parseAction(N);
  return Cmd;
}

// The form is (assert_return action result*). The action must come first,
// so that a damaged command fails instead of a skipped assertion. The line of
// an assertion is the line of its operand.
ScriptCommand Parser::convertAssertReturn(WAT::Node N, WAT::Cursor &C) {
  ScriptCommand Cmd = newCommand(N, CommandType::AssertReturn);
  for (; C.valid(); C.next()) {
    WAT::Node Child = C.node();
    if (WAT::nodeType(Child) != WAT::NodeType::Sexpr) {
      reportError(Child, "unexpected token in assert_return");
      continue;
    }

    auto CKW = firstKeyword(Child);

    if (CKW == "invoke"sv || CKW == "get"sv) {
      if (Cmd.Act) {
        reportError(Child, "assert_return has more than one action");
      } else if (!Cmd.Expected.empty()) {
        reportError(Child, "the action of assert_return must come first");
      } else {
        Cmd.Line = getLine(Child);
      }
      Cmd.Act = parseAction(Child);
    } else if (!Cmd.Act) {
      reportError(Child, "the action of assert_return must come first");
    } else if (CKW == "either"sv) {
      ResultOrEither ROE;
      WAT::Cursor EC(Child);
      for (EC.next(); EC.valid(); EC.next()) {
        WAT::Node EChild = EC.node();
        if (WAT::nodeType(EChild) == WAT::NodeType::Sexpr) {
          ROE.Alternatives.push_back(parseConst(EChild, true));
        } else {
          reportError(EChild, "unexpected token in either");
        }
      }
      if (ROE.Alternatives.empty()) {
        reportError(Child, "either has no result");
      }
      Cmd.Expected.push_back(std::move(ROE));
    } else {
      ResultOrEither ROE;
      ROE.Alternatives.push_back(parseConst(Child, true));
      Cmd.Expected.push_back(std::move(ROE));
    }
  }
  if (!Cmd.Act) {
    reportError(N, "assert_return has no action");
  }
  return Cmd;
}

// Convert an assertion other than assert_return. It holds exactly one action
// or module, then one message, and assert_exception has no message.
ScriptCommand Parser::convertAssertion(WAT::Node N, WAT::Cursor &C,
                                       CommandType Type) {
  ScriptCommand Cmd = newCommand(N, Type);
  bool HasOperand = false;
  bool HasMessage = false;
  for (; C.valid(); C.next()) {
    WAT::Node Child = C.node();
    auto CT = WAT::nodeType(Child);
    if (CT == WAT::NodeType::Sexpr) {
      if (HasOperand || HasMessage) {
        reportError(Child, "unexpected operand in the assertion");
      } else {
        Cmd.Line = getLine(Child);
      }
      HasOperand = true;
      auto CKW = firstKeyword(Child);
      if (CKW == "invoke"sv || CKW == "get"sv) {
        Cmd.Act = parseAction(Child);
      } else if (CKW == "module"sv) {
        parseModuleHeader(Child, Cmd);
      } else {
        reportError(Child, "unexpected operand in the assertion");
      }
    } else if (CT == WAT::NodeType::String) {
      if (HasMessage || !HasOperand) {
        reportError(Child, "unexpected message in the assertion");
      }
      HasMessage = true;
      Cmd.ExpectedMessage = decodeQuoted(Child);
    } else {
      reportError(Child, "unexpected token in the assertion");
    }
  }
  const bool NeedsAction = Type == CommandType::AssertExhaustion ||
                           Type == CommandType::AssertException;
  const bool AllowsAction = NeedsAction || Type == CommandType::AssertTrap;
  if (!HasOperand || (NeedsAction && !Cmd.Act) || (!AllowsAction && Cmd.Act)) {
    reportError(N, "the assertion has no valid action or module");
  }
  if (HasMessage == (Type == CommandType::AssertException)) {
    reportError(N, Type == CommandType::AssertException
                       ? "assert_exception has a message"sv
                       : "the assertion has no message"sv);
  }
  return Cmd;
}

ScriptCommand Parser::convertThread(WAT::Node N, WAT::Cursor &C) {
  ScriptCommand Cmd = newCommand(N, CommandType::Thread);
  if (ThreadDepth >= MaxThreadDepth) {
    reportError(N, "thread nesting too deep");
    return Cmd;
  }

  // The form is (thread id (shared (module id))* command*).
  if (C.valid() && WAT::nodeType(C.node()) == WAT::NodeType::Id) {
    Cmd.ThreadName = identifier(C.node());
    C.next();
  } else {
    reportError(N, "thread has no name");
  }
  for (; C.valid() && WAT::nodeType(C.node()) == WAT::NodeType::Sexpr &&
         firstKeyword(C.node()) == "shared"sv;
       C.next()) {
    // The executor finds the alias name of the module in the register
    // commands of the thread.
    WAT::Node Id;
    WAT::Cursor SC(C.node());
    SC.next();
    if (SC.valid() && WAT::nodeType(SC.node()) == WAT::NodeType::Sexpr &&
        firstKeyword(SC.node()) == "module"sv) {
      WAT::Cursor MC(SC.node());
      MC.next();
      if (MC.valid() && WAT::nodeType(MC.node()) == WAT::NodeType::Id) {
        Id = MC.node();
        MC.next();
        SC.next();
        if (MC.valid() || SC.valid()) {
          Id = WAT::Node();
        }
      }
    }
    if (Id.isNull()) {
      reportError(C.node(), "the shared clause is not (shared (module id))");
    } else {
      Cmd.SharedModules.emplace_back(identifier(Id));
    }
  }

  // Every command of the thread body is converted as a top-level command, so
  // its assertions run and its invokes get their arguments.
  ++ThreadDepth;
  for (; C.valid(); C.next()) {
    WAT::Node Child = C.node();
    if (WAT::nodeType(Child) != WAT::NodeType::Sexpr) {
      reportError(Child, "unexpected token in thread");
      continue;
    }
    Cmd.SubCommands.push_back(convertCommand(Child));
  }
  --ThreadDepth;
  return Cmd;
}

ScriptCommand Parser::convertWait(WAT::Node N, WAT::Cursor &C) {
  ScriptCommand Cmd = newCommand(N, CommandType::Wait);
  for (; C.valid(); C.next()) {
    WAT::Node Child = C.node();
    if (WAT::nodeType(Child) == WAT::NodeType::Id && !Cmd.ThreadName) {
      Cmd.ThreadName = identifier(Child);
    } else {
      reportError(Child, "unexpected token in wait");
    }
  }
  if (!Cmd.ThreadName) {
    reportError(N, "wait has no thread name");
  }
  return Cmd;
}

// Give the command kind of the sexpr N, or nothing if N is not a command.
std::optional<CommandType> Parser::commandKind(WAT::Node N) const {
  static constexpr std::pair<std::string_view, CommandType> Kinds[] = {
      {"module"sv, CommandType::Module},
      {"register"sv, CommandType::Register},
      {"invoke"sv, CommandType::Action},
      {"get"sv, CommandType::Action},
      {"assert_return"sv, CommandType::AssertReturn},
      {"assert_trap"sv, CommandType::AssertTrap},
      {"assert_exhaustion"sv, CommandType::AssertExhaustion},
      {"assert_invalid"sv, CommandType::AssertInvalid},
      {"assert_malformed"sv, CommandType::AssertMalformed},
      {"assert_unlinkable"sv, CommandType::AssertUnlinkable},
      {"assert_exception"sv, CommandType::AssertException},
      {"thread"sv, CommandType::Thread},
      {"wait"sv, CommandType::Wait},
  };
  return WAT::lookupKeyword(Kinds, firstKeyword(N));
}

// Convert one command sexpr of the top level or of a thread body. A sexpr
// that is not a command is an error, so its empty command never runs.
ScriptCommand Parser::convertCommand(WAT::Node Child) {
  const auto Kind = commandKind(Child);
  if (!Kind) {
    reportError(Child, "unknown command");
    return ScriptCommand{};
  }
  WAT::Cursor C(Child);
  C.next();

  ScriptCommand Cmd;
  switch (*Kind) {
  case CommandType::Module:
  case CommandType::ModuleDefinition:
  case CommandType::ModuleInstance:
    Cmd = convertModule(Child, C);
    break;
  case CommandType::Register:
    Cmd = convertRegister(Child, C);
    break;
  case CommandType::Action:
    Cmd = convertActionCommand(Child);
    break;
  case CommandType::AssertReturn:
    Cmd = convertAssertReturn(Child, C);
    break;
  case CommandType::AssertTrap:
  case CommandType::AssertExhaustion:
  case CommandType::AssertInvalid:
  case CommandType::AssertMalformed:
  case CommandType::AssertUnlinkable:
  case CommandType::AssertUninstantiable:
  case CommandType::AssertException:
    Cmd = convertAssertion(Child, C, *Kind);
    break;
  case CommandType::Thread:
    Cmd = convertThread(Child, C);
    break;
  case CommandType::Wait:
    Cmd = convertWait(Child, C);
    break;
  }
  return Cmd;
}

} // namespace WAST
} // namespace WasmEdge
