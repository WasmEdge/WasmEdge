// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "wast/parser.h"
#include "common/spdlog.h"
#include "wat/lexical.h"

#include <cstddef>
#include <fstream>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace WAST {

namespace {

enum class ConstKind {
  I32,
  I64,
  F32,
  F64,
  V128,
  RefNull,
  RefExtern,
  RefHost,
  RefFunc,
};

enum class ResultKind {
  I32,
  I64,
  F32,
  F64,
  V128,
  RefNull,
  RefExtern,
  RefHost,
  RefFunc,
  Ref,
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

  WAT::Cursor RC(Root);
  if (RC.valid() && WAT::nodeType(RC.node()) == WAT::NodeType::Sexpr &&
      !commandKind(RC.node())) {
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

/// Return true if a node is a numeric token, which is u, s, or f.
bool Parser::isNumeric(WAT::Node N) const {
  auto T = WAT::nodeType(N);
  return T == WAT::NodeType::U || T == WAT::NodeType::S ||
         T == WAT::NodeType::F;
}

/// Give the NaN pattern of a node, for nan:canonical or nan:arithmetic.
Result::NaNPattern Parser::nanPattern(WAT::Node N) const {
  if (WAT::nodeType(N) != WAT::NodeType::Keyword) {
    return Result::NaNPattern::None;
  }
  auto Text = nodeText(N);
  if (Text == "nan:canonical"sv)
    return Result::NaNPattern::Canonical;
  if (Text == "nan:arithmetic"sv)
    return Result::NaNPattern::Arithmetic;
  return Result::NaNPattern::None;
}

/// Return the keyword text of the first child of an sexpr node. If the first
/// child is not a keyword, the function returns an empty string_view.
std::string_view Parser::firstKeyword(WAT::Node N) const {
  WAT::Cursor C(N);
  WAT::Node K = C.node();
  return WAT::nodeType(K) == WAT::NodeType::Keyword ? nodeText(K)
                                                    : std::string_view{};
}

// --- Helpers that decode the strings ---

// Decode a quoted token, a register name or a trap message, with its escapes
// resolved as in the runtime. A token that is not a valid string is an error.
std::string_view Parser::decodeQuoted(WAT::Node N) {
  return own(N, WAT::parseString(nodeText(N), /*ValidateUTF8=*/false),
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
  static constexpr std::pair<std::string_view, TypeCode> HeapTypes[] = {
      {"func"sv, TypeCode::FuncRef},
      {"extern"sv, TypeCode::ExternRef},
      {"any"sv, TypeCode::AnyRef},
      {"eq"sv, TypeCode::EqRef},
      {"i31"sv, TypeCode::I31Ref},
      {"struct"sv, TypeCode::StructRef},
      {"array"sv, TypeCode::ArrayRef},
      {"none"sv, TypeCode::NullRef},
      {"noextern"sv, TypeCode::NullExternRef},
      {"nofunc"sv, TypeCode::NullFuncRef},
      {"exn"sv, TypeCode::ExnRef},
      {"noexn"sv, TypeCode::NullExnRef},
  };
  if (const auto Code = WAT::lookupKeyword(HeapTypes, nodeText(N))) {
    return *Code;
  }
  reportError(N, "unknown heap type"sv);
  return TypeCode::FuncRef;
}

// --- Parse the const expressions, which are the invoke arguments ---

void Parser::parseConstExprV128(WAT::Node N, WAT::Cursor &C,
                                std::vector<ValVariant> &Args,
                                std::vector<ValType> &Types) {
  std::string_view Shape;
  std::vector<std::string_view> Lanes;
  for (; C.valid(); C.next()) {
    WAT::Node Child = C.node();
    auto CT = WAT::nodeType(Child);
    if (CT == WAT::NodeType::Keyword && Shape.empty()) {
      Shape = nodeText(Child);
    } else if (isNumeric(Child) && !Shape.empty()) {
      Lanes.push_back(nodeText(Child));
    } else {
      reportError(Child, "unexpected operand of a constant");
    }
  }
  Args.emplace_back(packV128(N, Shape, Lanes, [](size_t) { return false; }));
  Types.emplace_back(TypeCode::V128);
}

// A ref.null argument needs an abstract heap type. The harness has no
// module types, so an indexed heap type is an error.
void Parser::parseConstExprRefNull(WAT::Node N, WAT::Cursor &C,
                                   std::vector<ValVariant> &Args,
                                   std::vector<ValType> &Types) {
  TypeCode Code = TypeCode::FuncRef;
  bool HasHeapType = false;
  for (; C.valid(); C.next()) {
    WAT::Node Child = C.node();
    if (WAT::nodeType(Child) == WAT::NodeType::Keyword && !HasHeapType) {
      HasHeapType = true;
      Code = heapTypeToCode(Child);
    } else if (!HasHeapType) {
      HasHeapType = true;
      reportError(Child, "unsupported heap type of a constant");
    } else {
      reportError(Child, "unexpected operand of a constant");
    }
  }
  if (!HasHeapType) {
    reportError(N, "ref.null needs a heap type");
  }
  Args.emplace_back(RefVariant(Code));
  Types.emplace_back(Code);
}

void Parser::parseConstExprRefOpaque(WAT::Node N, WAT::Cursor &C,
                                     std::vector<ValVariant> &Args,
                                     std::vector<ValType> &Types,
                                     TypeCode Code) {
  const WAT::Node Operand = scalarOperand(N, C, false);
  const uint32_t Val = Operand.isNull() ? 0
                                        : literal(Operand, nodeText(Operand),
                                                  &WAT::parseInt<uint32_t>);
  Args.emplace_back(makeHostRef(Code, Val));
  Types.emplace_back(Code);
}

// A ref.func argument has no operand. It gives a null funcref, because a host
// value cannot refer to a function of a module.
void Parser::parseConstExprRefFunc(WAT::Cursor &C,
                                   std::vector<ValVariant> &Args,
                                   std::vector<ValType> &Types) {
  if (C.valid()) {
    reportError(C.node(), "unexpected operand of a constant");
  }
  Args.emplace_back(RefVariant(TypeCode::FuncRef));
  Types.emplace_back(TypeCode::FuncRef);
}

void Parser::parseConstExpr(WAT::Node N, std::vector<ValVariant> &Args,
                            std::vector<ValType> &Types) {
  WAT::Cursor C(N);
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
  };
  const auto Kind = WAT::lookupKeyword(Kinds, firstKeyword(N));
  if (!Kind) {
    reportError(N, "unknown constant expression");
    return;
  }
  C.next();
  switch (*Kind) {
  case ConstKind::I32:
    parseConstExprNumeric<uint32_t, TypeCode::I32>(N, C, Args, Types,
                                                   &WAT::parseInt<uint32_t>);
    break;
  case ConstKind::I64:
    parseConstExprNumeric<uint64_t, TypeCode::I64>(N, C, Args, Types,
                                                   &WAT::parseInt<uint64_t>);
    break;
  case ConstKind::F32:
    parseConstExprNumeric<uint32_t, TypeCode::F32>(
        N, C, Args, Types, &WAT::parseFloatBits<uint32_t>);
    break;
  case ConstKind::F64:
    parseConstExprNumeric<uint64_t, TypeCode::F64>(
        N, C, Args, Types, &WAT::parseFloatBits<uint64_t>);
    break;
  case ConstKind::V128:
    parseConstExprV128(N, C, Args, Types);
    break;
  case ConstKind::RefNull:
    parseConstExprRefNull(N, C, Args, Types);
    break;
  case ConstKind::RefExtern:
    parseConstExprRefOpaque(N, C, Args, Types, TypeCode::ExternRef);
    break;
  case ConstKind::RefHost:
    parseConstExprRefOpaque(N, C, Args, Types, TypeCode::AnyRef);
    break;
  case ConstKind::RefFunc:
    parseConstExprRefFunc(C, Args, Types);
    break;
  }
}

// --- Parse the results ---

Result Parser::parseResultV128(WAT::Cursor &C) {
  Result R;
  R.Type = ValType(TypeCode::V128);
  std::string_view Shape;
  std::vector<std::string_view> Lanes;
  const WAT::Node Where = C.node();

  for (; C.valid(); C.next()) {
    WAT::Node Child = C.node();
    auto CT = WAT::nodeType(Child);
    if (Shape.empty()) {
      if (CT == WAT::NodeType::Keyword) {
        Shape = nodeText(Child);
      } else {
        reportError(Child, "unexpected operand of a constant");
      }
    } else if (auto NaN = nanPattern(Child); NaN != Result::NaNPattern::None) {
      Lanes.emplace_back();
      R.V128LaneNaN.push_back(NaN);
    } else if (isNumeric(Child)) {
      Lanes.push_back(nodeText(Child));
      R.V128LaneNaN.push_back(Result::NaNPattern::None);
    } else {
      reportError(Child, "unexpected operand of a constant");
    }
  }

  R.V128Shape = std::string(Shape);
  R.Value = packV128(Where, Shape, Lanes, [&R](size_t K) {
    return R.V128LaneNaN[K] != Result::NaNPattern::None;
  });
  return R;
}

// A bare ref.null result matches any null reference. The harness has no
// module types, so an indexed heap type is an error.
Result Parser::parseResultRefNull(WAT::Cursor &C) {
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
  if (!HasHeapType) {
    Code = TypeCode::AnyRef;
    R.AnyNullRef = true;
  }
  R.Type = ValType(Code);
  R.Value = RefVariant(Code);
  return R;
}

// A host reference result without an operand matches any reference of the
// type.
Result Parser::parseResultHostRef(WAT::Cursor &C, TypeCode Code) {
  if (!C.valid()) {
    return makeOpaqueRefResult(Code);
  }
  const WAT::Node Operand = scalarOperand(C.node(), C, false);
  const uint32_t Val = Operand.isNull() ? 0
                                        : literal(Operand, nodeText(Operand),
                                                  &WAT::parseInt<uint32_t>);
  Result R;
  R.Type = ValType(Code);
  R.Value = makeHostRef(Code, Val);
  return R;
}

// An opaque reference result, such as ref.func, has no operand.
Result Parser::parseResultOpaqueRef(WAT::Cursor &C, TypeCode Code) {
  for (; C.valid(); C.next()) {
    reportError(C.node(), "unexpected operand of a constant");
  }
  return makeOpaqueRefResult(Code);
}

Result Parser::makeOpaqueRefResult(TypeCode Code) {
  Result R;
  R.Type = ValType(Code);
  R.Value = RefVariant(Code);
  R.OpaqueRef = true;
  return R;
}

Result Parser::parseResultConst(WAT::Node N) {
  WAT::Cursor C(N);
  static constexpr std::pair<std::string_view, ResultKind> Kinds[] = {
      {"i32.const"sv, ResultKind::I32},
      {"i64.const"sv, ResultKind::I64},
      {"f32.const"sv, ResultKind::F32},
      {"f64.const"sv, ResultKind::F64},
      {"v128.const"sv, ResultKind::V128},
      {"ref.null"sv, ResultKind::RefNull},
      {"ref.extern"sv, ResultKind::RefExtern},
      {"ref.host"sv, ResultKind::RefHost},
      {"ref.func"sv, ResultKind::RefFunc},
      {"ref"sv, ResultKind::Ref},
      {"ref.eq"sv, ResultKind::RefEq},
      {"ref.i31"sv, ResultKind::RefI31},
      {"ref.struct"sv, ResultKind::RefStruct},
      {"ref.array"sv, ResultKind::RefArray},
      {"ref.exn"sv, ResultKind::RefExn},
  };
  const auto Kind = WAT::lookupKeyword(Kinds, firstKeyword(N));
  if (!Kind) {
    reportError(N, "unknown result expression");
    return Result{};
  }
  C.next();
  switch (*Kind) {
  case ResultKind::I32:
    return parseResultScalar<uint32_t, TypeCode::I32>(N, C,
                                                      &WAT::parseInt<uint32_t>);
  case ResultKind::I64:
    return parseResultScalar<uint64_t, TypeCode::I64>(N, C,
                                                      &WAT::parseInt<uint64_t>);
  case ResultKind::F32:
    return parseResultScalar<uint32_t, TypeCode::F32>(
        N, C, &WAT::parseFloatBits<uint32_t>);
  case ResultKind::F64:
    return parseResultScalar<uint64_t, TypeCode::F64>(
        N, C, &WAT::parseFloatBits<uint64_t>);
  case ResultKind::V128:
    return parseResultV128(C);
  case ResultKind::RefNull:
    return parseResultRefNull(C);
  case ResultKind::RefExtern:
    return parseResultHostRef(C, TypeCode::ExternRef);
  case ResultKind::RefHost:
    return parseResultHostRef(C, TypeCode::AnyRef);
  case ResultKind::RefFunc:
    return parseResultOpaqueRef(C, TypeCode::FuncRef);
  case ResultKind::Ref: {
    Result R = parseResultOpaqueRef(C, TypeCode::AnyRef);
    R.AnyNonNullRef = true;
    return R;
  }
  case ResultKind::RefEq:
    return parseResultOpaqueRef(C, TypeCode::EqRef);
  case ResultKind::RefI31:
    return parseResultOpaqueRef(C, TypeCode::I31Ref);
  case ResultKind::RefStruct:
    return parseResultOpaqueRef(C, TypeCode::StructRef);
  case ResultKind::RefArray:
    return parseResultOpaqueRef(C, TypeCode::ArrayRef);
  case ResultKind::RefExn:
    return parseResultOpaqueRef(C, TypeCode::ExnRef);
  }
  return Result{};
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
      parseConstExpr(Child, Act.Args, Act.ArgTypes);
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

  std::string_view DefinitionKeyword;
  if (AtKeyword("definition"sv)) {
    DefinitionKeyword = nodeText(C.node());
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
  // their decoded bytes.
  if (AtKeyword("binary"sv) || AtKeyword("quote"sv)) {
    Cmd.ModType = nodeText(C.node()) == "binary"sv ? ModuleType::Binary
                                                   : ModuleType::Quote;
    std::string Bytes;
    for (C.next(); C.valid(); C.next()) {
      WAT::Node Child = C.node();
      if (WAT::nodeType(Child) != WAT::NodeType::String) {
        reportError(Child, "unexpected token in the module");
        continue;
      }
      auto Str = WAT::parseString(nodeText(Child), /*ValidateUTF8=*/false);
      if (!Str) {
        reportError(Child, "the module has a string that is not valid");
        continue;
      }
      Bytes += *Str;
    }
    CurScript.OwnedStrings.push_back(std::move(Bytes));
    Cmd.ModuleSource = CurScript.OwnedStrings.back();
    return;
  }

  if (!DefinitionKeyword.empty()) {
    // The module text of a definition is a plain module. Remove the
    // "definition" keyword and the spaces after it.
    const auto Src = Cmd.ModuleSource;
    const auto Pos = static_cast<size_t>(DefinitionKeyword.data() - Src.data());
    auto After = Pos + DefinitionKeyword.size();
    while (After < Src.size() && Src[After] == ' ') {
      ++After;
    }
    CurScript.OwnedStrings.push_back(std::string(Src.substr(0, Pos)) +
                                     std::string(Src.substr(After)));
    Cmd.ModuleSource = CurScript.OwnedStrings.back();
  }
}

// A quote module holds WAT text, so the runner reads it as a text module.
void Parser::resolveModuleSource(ScriptCommand &Cmd) {
  if (Cmd.ModType == ModuleType::Quote) {
    Cmd.ModType = ModuleType::Text;
  }
}

// --- Command converters ---

ScriptCommand Parser::newCommand(WAT::Node N, CommandType Type) {
  ScriptCommand Cmd;
  Cmd.Type = Type;
  Cmd.Line = N.startRow() + 1;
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
// so that a damaged command fails instead of a skipped assertion.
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
          ROE.Alternatives.push_back(parseResultConst(EChild));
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
      ROE.Alternatives.push_back(parseResultConst(Child));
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

  for (; C.valid(); C.next()) {
    WAT::Node Child = C.node();
    auto CT = WAT::nodeType(Child);

    if (CT == WAT::NodeType::Id && !Cmd.ThreadName) {
      Cmd.ThreadName = identifier(Child);
      continue;
    }
    if (CT != WAT::NodeType::Sexpr) {
      reportError(Child, "unexpected token in thread");
      continue;
    }

    if (firstKeyword(Child) == "shared"sv) {
      // The form is (shared (module $name) ...). Scan the sub-sexprs of
      // Child for a module.
      for (WAT::Cursor SC(Child); SC.valid(); SC.next()) {
        WAT::Node Sub = SC.node();
        if (WAT::nodeType(Sub) != WAT::NodeType::Sexpr ||
            firstKeyword(Sub) != "module"sv) {
          continue;
        }
        for (WAT::Cursor MC(Sub); MC.valid(); MC.next()) {
          WAT::Node MNode = MC.node();
          if (WAT::nodeType(MNode) == WAT::NodeType::Id) {
            // The executor finds the alias name of the module in the
            // register commands of the thread.
            Cmd.SharedModules.emplace_back(identifier(MNode));
          }
        }
      }
      continue;
    }

    // Every other command of the thread body is converted as a top-level
    // command, so its assertions run and its invokes get their arguments.
    Cmd.SubCommands.push_back(convertCommand(Child));
  }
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
      {"assert_uninstantiable"sv, CommandType::AssertUninstantiable},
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

  resolveModuleSource(Cmd);
  return Cmd;
}

} // namespace WAST
} // namespace WasmEdge
