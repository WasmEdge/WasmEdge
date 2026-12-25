// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "loader/print.h"

#include "common/errinfo.h"
#include "common/spdlog.h"
#include "loader/name_section.h"

#include <algorithm>
#include <ios>
#include <iterator>
#include <sstream>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace Loader {

// Print module. See "include/loader/print.h".
Expect<std::string> Printer::printModule(const AST::Module &Mod) {
  std::ostringstream OS;
  EXPECTED_TRY(printModule(Mod, OS));
  return OS.str();
}

// Print module to stream. See "include/loader/print.h".
Expect<void> Printer::printModule(const AST::Module &Mod, std::ostream &OS) {
  // The check is before the text, so that the stream has no part of a module
  // that does not print.
  EXPECTED_TRY(checkModule(Mod));

  CurMod = &Mod;
  OutStream = &OS;
  WrittenSize = 0;
  Out.clear();
  Indent = 1;
  ImportCounts.fill(0);
  FuncTypes.clear();
  TagTypes.clear();
  for (const auto &Desc : Mod.getImportSection().getContent()) {
    const auto Type = static_cast<size_t>(Desc.getExternalType());
    if (Type < ImportCounts.size()) {
      ++ImportCounts[Type];
    }
    if (Desc.getExternalType() == ExternalType::Function) {
      FuncTypes.push_back(Desc.getExternalFuncTypeIdx());
    } else if (Desc.getExternalType() == ExternalType::Tag) {
      TagTypes.push_back(Desc.getExternalTagType().getTypeIdx());
    }
  }
  for (const uint32_t TypeIdx : Mod.getFunctionSection().getContent()) {
    FuncTypes.push_back(TypeIdx);
  }
  for (const auto &Type : Mod.getTagSection().getContent()) {
    TagTypes.push_back(Type.getTypeIdx());
  }
  readNames();

  Out += "(module"sv;
  if (!ModuleName.empty()) {
    Out += ' ';
    printName(ModuleName);
  }
  const uint64_t HeadSize = getTextSize();

  using SecVariant =
      std::variant<const AST::TypeSection *, const AST::ImportSection *,
                   const AST::FunctionSection *, const AST::TableSection *,
                   const AST::MemorySection *, const AST::TagSection *,
                   const AST::GlobalSection *, const AST::ExportSection *,
                   const AST::StartSection *, const AST::ElementSection *,
                   const AST::DataCountSection *, const AST::CodeSection *,
                   const AST::DataSection *>;

  // The known sections, in the order of the binary format, with the keyword
  // that places a custom section after them.
  const std::pair<SecVariant, std::string_view> Ordered[] = {
      {&Mod.getTypeSection(), "type"sv},
      {&Mod.getImportSection(), "import"sv},
      {&Mod.getFunctionSection(), "func"sv},
      {&Mod.getTableSection(), "table"sv},
      {&Mod.getMemorySection(), "memory"sv},
      {&Mod.getTagSection(), "tag"sv},
      {&Mod.getGlobalSection(), "global"sv},
      {&Mod.getExportSection(), "export"sv},
      {&Mod.getStartSection(), "start"sv},
      {&Mod.getElementSection(), "elem"sv},
      {&Mod.getDataCountSection(), "datacount"sv},
      {&Mod.getCodeSection(), "code"sv},
      {&Mod.getDataSection(), "data"sv}};

  // Custom sections can be anywhere, so they merge into the known sections by
  // offset, as in the serializer.
  std::vector<const AST::CustomSection *> Customs;
  Customs.reserve(Mod.getCustomSections().size());
  for (const auto &Custom : Mod.getCustomSections()) {
    Customs.push_back(&Custom);
  }
  std::stable_sort(Customs.begin(), Customs.end(),
                   [](const auto *A, const auto *B) {
                     return A->getStartOffset() < B->getStartOffset();
                   });

  auto It = Customs.begin();
  const auto End = Customs.end();
  std::string_view Place;
  for (const auto &Entry : Ordered) {
    const uint64_t Offset = std::visit(
        [](const auto *S) { return S->getStartOffset(); }, Entry.first);
    for (; It != End && (*It)->getStartOffset() < Offset; ++It) {
      printSection(**It, Place);
    }
    if (Offset != 0) {
      Place = Entry.second;
    }
    std::visit([this](const auto *S) { printSection(*S); }, Entry.first);
  }
  for (; It != End; ++It) {
    printSection(**It, Place);
  }

  // The fields are on lines of their own, and then the module closes on one.
  if (getTextSize() != HeadSize) {
    Out += '\n';
  }
  Out += ")\n"sv;
  writePiece();
  CurMod = nullptr;
  OutStream = nullptr;
  return {};
}

// Check module. See "include/loader/print.h".
Expect<void> Printer::checkModule(const AST::Module &Mod) const {
  // The text has one token for each local, and the outline has none.
  if (IsSkeleton) {
    return {};
  }
  // The number of locals, parameters included, is limited as in the validator.
  const auto Types = Mod.getTypeSection().getContent();
  const auto Funcs = Mod.getFunctionSection().getContent();
  const auto Codes = Mod.getCodeSection().getContent();
  for (size_t I = 0; I < Codes.size(); ++I) {
    uint64_t LocalCnt = 0;
    if (I < Funcs.size() && Funcs[I] < Types.size() &&
        Types[Funcs[I]].getCompositeType().isFunc()) {
      const auto &FuncType = Types[Funcs[I]].getCompositeType().getFuncType();
      LocalCnt = FuncType.getParamTypes().size();
    }
    for (const auto &Locals : Codes[I].getLocals()) {
      LocalCnt += Locals.first;
    }
    if (LocalCnt > Conf.getRuntimeConfigure().getMaxFuncLocalCount()) {
      spdlog::error(ErrCode::Value::TooManyLocals);
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Seg_Code));
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Sec_Code));
      return Unexpect(ErrCode::Value::TooManyLocals);
    }
  }
  return {};
}

// Start a line. See "include/loader/print.h".
void Printer::startLine() {
  if (Out.size() >= PieceSize) {
    writePiece();
  }
  Out += '\n';
  Out.append(static_cast<size_t>(std::min(Indent, MaxIndent)) * 2, ' ');
}

// Write piece. See "include/loader/print.h".
void Printer::writePiece() {
  OutStream->write(Out.data(), static_cast<std::streamsize>(Out.size()));
  WrittenSize += Out.size();
  Out.clear();
}

// Print string literal. See "include/loader/print.h".
void Printer::printString(std::string_view Str) {
  // A printable ASCII character other than the quote and the backslash is
  // itself. Every other byte is a hexadecimal escape.
  static constexpr std::string_view Digits = "0123456789abcdef"sv;
  Out += '"';
  for (const char Ch : Str) {
    const auto C = static_cast<uint8_t>(Ch);
    if (C >= 0x20 && C < 0x7F && C != '"' && C != '\\') {
      Out += Ch;
    } else {
      Out += '\\';
      Out += Digits[C >> 4];
      Out += Digits[C & 0x0F];
    }
  }
  Out += '"';
}

// Print byte sequence as string literal. See "include/loader/print.h".
void Printer::printString(Span<const Byte> Bytes) {
  printString(std::string_view(reinterpret_cast<const char *>(Bytes.data()),
                               Bytes.size()));
}

// Print identifier. See "include/loader/print.h".
void Printer::printName(std::string_view Name) {
  // An idchar is a printable ASCII character that is not a space, a quote, a
  // comma, a semicolon, a parenthesis, a bracket, or a brace.
  const bool IsPlain = std::all_of(Name.begin(), Name.end(), [](const char C) {
    return C > 0x20 && C < 0x7F &&
           "\",;()[]{}"sv.find(C) == std::string_view::npos;
  });
  Out += '$';
  if (IsPlain) {
    Out += Name;
  } else {
    printString(Name);
  }
}

// Print identifier of definition. See "include/loader/print.h".
void Printer::printId(IndexSpace Space, uint32_t Idx) {
  if (IsNameUnnamed || getName(getNameMap(Space), Idx) != nullptr) {
    Out += ' ';
    printIndex(Space, Idx);
  }
  fmt::format_to(std::back_inserter(Out), " (;{};)"sv, Idx);
}

// Print index. See "include/loader/print.h".
void Printer::printIndex(IndexSpace Space, uint32_t Idx) {
  // The kinds of the index spaces, which make the identifiers of the indices
  // without a name.
  static constexpr std::array<std::string_view,
                              static_cast<size_t>(IndexSpace::Max)>
      Kinds = {"type"sv,   "func"sv, "table"sv, "memory"sv,
               "global"sv, "tag"sv,  "elem"sv,  "data"sv};
  printIndex(getNameMap(Space), Kinds[static_cast<size_t>(Space)],
             getIndexCount(Space), Idx);
}

// Print index with name map. See "include/loader/print.h".
void Printer::printIndex(const NameMap *Map, std::string_view Kind,
                         uint64_t Bound, uint32_t Idx) {
  if (const auto *Name = getName(Map, Idx)) {
    printName(*Name);
  } else if (IsNameUnnamed && Idx < Bound) {
    fmt::format_to(std::back_inserter(Out), "$#{}{}"sv, Kind, Idx);
  } else {
    fmt::format_to(std::back_inserter(Out), "{}"sv, Idx);
  }
}

// Get function type. See "include/loader/print.h".
const AST::FunctionType *Printer::getFuncType(uint32_t TypeIdx) const noexcept {
  const auto Types = CurMod->getTypeSection().getContent();
  if (TypeIdx < Types.size() && Types[TypeIdx].getCompositeType().isFunc()) {
    return &Types[TypeIdx].getCompositeType().getFuncType();
  }
  return nullptr;
}

// Get index count of index space. See "include/loader/print.h".
uint64_t Printer::getIndexCount(IndexSpace Space) const noexcept {
  auto ImportCount = [this](ExternalType Type) noexcept -> uint64_t {
    return ImportCounts[static_cast<size_t>(Type)];
  };
  switch (Space) {
  case IndexSpace::Type:
    return CurMod->getTypeSection().getContent().size();
  case IndexSpace::Func:
    return ImportCount(ExternalType::Function) +
           CurMod->getFunctionSection().getContent().size();
  case IndexSpace::Table:
    return ImportCount(ExternalType::Table) +
           CurMod->getTableSection().getContent().size();
  case IndexSpace::Memory:
    return ImportCount(ExternalType::Memory) +
           CurMod->getMemorySection().getContent().size();
  case IndexSpace::Global:
    return ImportCount(ExternalType::Global) +
           CurMod->getGlobalSection().getContent().size();
  case IndexSpace::Tag:
    return ImportCount(ExternalType::Tag) +
           CurMod->getTagSection().getContent().size();
  case IndexSpace::Elem:
    return CurMod->getElementSection().getContent().size();
  case IndexSpace::Data:
    return CurMod->getDataSection().getContent().size();
  default:
    return 0;
  }
}

// Get parameter and local count. See "include/loader/print.h".
uint64_t Printer::getLocalCount(uint32_t FuncIdx) const noexcept {
  const uint32_t ImportCount =
      ImportCounts[static_cast<size_t>(ExternalType::Function)];
  const auto Funcs = CurMod->getFunctionSection().getContent();
  const auto Codes = CurMod->getCodeSection().getContent();
  if (FuncIdx < ImportCount) {
    return 0;
  }
  const uint32_t DefIdx = FuncIdx - ImportCount;
  if (DefIdx >= Funcs.size() || DefIdx >= Codes.size()) {
    return 0;
  }
  const auto *FuncType = getFuncType(Funcs[DefIdx]);
  if (FuncType == nullptr) {
    return 0;
  }
  uint64_t Count = FuncType->getParamTypes().size();
  for (const auto &Locals : Codes[DefIdx].getLocals()) {
    Count += Locals.first;
  }
  return Count;
}

// Get field count of struct type. See "include/loader/print.h".
uint64_t Printer::getFieldCount(uint32_t TypeIdx) const noexcept {
  const auto Types = CurMod->getTypeSection().getContent();
  if (TypeIdx < Types.size() &&
      Types[TypeIdx].getCompositeType().getContentTypeCode() ==
          TypeCode::Struct) {
    return Types[TypeIdx].getCompositeType().getFieldTypes().size();
  }
  return 0;
}

// Get name of index. See "include/loader/print.h".
const std::string *Printer::getName(const NameMap *Map,
                                    uint32_t Idx) const noexcept {
  if (Map != nullptr) {
    if (auto It = Map->find(Idx); It != Map->end()) {
      return &It->second;
    }
  }
  return nullptr;
}

// Read name section. See "include/loader/print.h".
void Printer::readNames() {
  ModuleName.clear();
  for (auto &Map : Names) {
    Map.clear();
  }
  LocalNames.clear();
  FieldNames.clear();

  for (const auto &Custom : CurMod->getCustomSections()) {
    if (Custom.getName() != "name"sv) {
      continue;
    }
    // Read each subsection within its own size.
    const auto Res = forEachNameSubsection(
        Custom.getContent(), [this](Byte Id, Span<const Byte> Data) {
          if (!readNameSubsection(Id, Data)) {
            spdlog::warn(
                "Malformed name subsection {}; its names are ignored."sv, Id);
          }
        });
    if (!Res) {
      spdlog::warn(
          "Malformed name section; the remaining names are ignored."sv);
    }
    return;
  }
}

// Read name subsection. See "include/loader/print.h".
Expect<void> Printer::readNameSubsection(Byte Id, Span<const Byte> Data) {
  // A subsection of indirect name maps. GetBound gives the count of the names
  // that an index can have.
  auto ReadIndirectNameMap = [this,
                              Data](std::unordered_map<uint32_t, NameMap> &Maps,
                                    auto &&GetBound) -> Expect<void> {
    struct IndexNames {
      NameMap Map;
      std::unordered_set<std::string> Used;
      uint64_t Bound = 0;
    };
    std::unordered_map<uint32_t, IndexNames> Result;
    EXPECTED_TRY(readIndirectNameMap(
        Data, [&](uint32_t Idx, uint32_t SubIdx, std::string Name) {
          auto [It, IsNew] = Result.try_emplace(Idx);
          if (IsNew) {
            It->second.Bound = GetBound(Idx);
          }
          addName(It->second.Map, It->second.Used, It->second.Bound, SubIdx,
                  std::move(Name));
        }));
    Maps.clear();
    for (auto &Entry : Result) {
      Maps.emplace(Entry.first, std::move(Entry.second.Map));
    }
    return {};
  };

  switch (Id) {
  case ModuleNameSubsection: {
    EXPECTED_TRY(ModuleName, readModuleName(Data));
    return {};
  }
  case LocalNameSubsection:
    return ReadIndirectNameMap(
        LocalNames, [this](uint32_t Idx) { return getLocalCount(Idx); });
  case FieldNameSubsection:
    return ReadIndirectNameMap(
        FieldNames, [this](uint32_t Idx) { return getFieldCount(Idx); });
  default:
    break;
  }

  // The other subsections are name maps of one index space.
  IndexSpace Space;
  switch (Id) {
  case FunctionNameSubsection:
    Space = IndexSpace::Func;
    break;
  case TypeNameSubsection:
    Space = IndexSpace::Type;
    break;
  case TableNameSubsection:
    Space = IndexSpace::Table;
    break;
  case MemoryNameSubsection:
    Space = IndexSpace::Memory;
    break;
  case GlobalNameSubsection:
    Space = IndexSpace::Global;
    break;
  case ElemNameSubsection:
    Space = IndexSpace::Elem;
    break;
  case DataNameSubsection:
    Space = IndexSpace::Data;
    break;
  case TagNameSubsection:
    Space = IndexSpace::Tag;
    break;
  default:
    // The label names and the unknown subsections give no identifier.
    return {};
  }
  NameMap Map;
  std::unordered_set<std::string> Used;
  const uint64_t Bound = getIndexCount(Space);
  EXPECTED_TRY(readNameMap(Data, [&](uint32_t Idx, std::string Name) {
    addName(Map, Used, Bound, Idx, std::move(Name));
  }));
  Names[static_cast<size_t>(Space)] = std::move(Map);
  return {};
}

// Add name of index. See "include/loader/print.h".
void Printer::addName(NameMap &Map, std::unordered_set<std::string> &Used,
                      uint64_t Bound, uint32_t Idx, std::string Name) const {
  // The last name of an index is its name, and only the first index of a name
  // keeps it. An empty name and a name like a made identifier give none.
  if (Idx >= Bound) {
    return;
  }
  Map.erase(Idx);
  if (!Name.empty() && !(IsNameUnnamed && Name[0] == '#') &&
      Used.insert(Name).second) {
    Map.emplace(Idx, std::move(Name));
  }
}

} // namespace Loader
} // namespace WasmEdge
