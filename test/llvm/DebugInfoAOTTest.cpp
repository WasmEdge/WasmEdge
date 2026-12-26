// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "DebugInfoTestUtils.h"

#include <array>
#include <cstdlib>
#include <memory>
#include <set>
#include <spdlog/sinks/ostream_sink.h>
#include <sstream>

namespace {

using namespace WasmEdge;
using namespace WasmEdge::DebugInfoTest;
using namespace std::literals;

/// Removes its files at exit, also after a failed assertion.
const std::filesystem::path &outputDirectory() {
  struct Directory {
    std::filesystem::path Path =
        std::filesystem::temp_directory_path() /
        fmt::format("wasmedge-dwarf-{}", std::random_device{}());
    Directory() { std::filesystem::create_directories(Path); }
    ~Directory() {
      std::error_code Error;
      std::filesystem::remove_all(Path, Error);
    }
  };
  static const Directory Output;
  return Output.Path;
}

std::filesystem::path tempOutput(std::string_view Stem) {
  return outputDirectory() / fmt::format("{}" WASMEDGE_LIB_EXTENSION, Stem);
}

Expect<LLVM::Data> compileToIR(Configure &Conf, const AST::Module &Mod,
                               CompilerConfigure::OptimizationLevel Level,
                               bool Debug = true) {
  Conf.getCompilerConfigure().setOutputFormat(
      CompilerConfigure::OutputFormat::Native);
  Conf.getCompilerConfigure().setOptimizationLevel(Level);
  Conf.getCompilerConfigure().setDebugInfo(Debug);
  return LLVM::Compiler(Conf).compile(Mod, LLVM::Compiler::Consumer::CodeGen);
}

std::filesystem::path
compileModuleToSO(Configure Conf, const AST::Module &Mod, bool Debug,
                  CompilerConfigure::OptimizationLevel Level,
                  std::filesystem::path Out,
                  std::vector<Byte> Bytes = {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00,
                                             0x00, 0x00}) {
  auto Data = compileToIR(Conf, Mod, Level, Debug);
  if (!Data) {
    return {};
  }
  LLVM::CodeGen CG(Conf);
  if (!CG.codegen(Bytes, std::move(*Data), Out)) {
    return {};
  }
  return Out;
}

std::filesystem::path compileToSO(Configure Conf, std::string_view Name,
                                  bool Debug,
                                  CompilerConfigure::OptimizationLevel Level,
                                  std::filesystem::path Out = {}) {
  Conf.getCompilerConfigure().setOutputFormat(
      CompilerConfigure::OutputFormat::Native);
  auto Mod = loadFixture(Conf, Name);
  if (!Mod) {
    return {};
  }
  if (Out.empty()) {
    Out = tempOutput(
        fmt::format("{}-{}-{}", Name, Debug, static_cast<int>(Level)));
  }
  return compileModuleToSO(Conf, *Mod, Debug, Level, Out);
}

/// Returns the object that the debug map of a macOS library names, or an empty
/// path. A library that cannot be read fails the test.
std::filesystem::path debugMapObjectOf(const std::filesystem::path &SO) {
#if WASMEDGE_OS_MACOS
  auto O = llvm::object::ObjectFile::createObjectFile(SO.string());
  if (!O) {
    ADD_FAILURE() << SO << ": " << llvm::toString(O.takeError());
    return {};
  }
  const auto *MachO =
      llvm::dyn_cast<llvm::object::MachOObjectFile>(O->getBinary());
  if (!MachO) {
    ADD_FAILURE() << SO << " is not a Mach-O file";
    return {};
  }
  for (const auto &Symbol : MachO->symbols()) {
    const auto Ref = Symbol.getRawDataRefImpl();
    if (MachO->getSymbol64TableEntry(Ref).n_type != llvm::MachO::N_OSO) {
      continue;
    }
    auto Name = Symbol.getName();
    if (!Name) {
      ADD_FAILURE() << SO << ": " << llvm::toString(Name.takeError());
      return {};
    }
    std::filesystem::path Object = Name->str();
    EXPECT_TRUE(Object.is_absolute()) << Object;
    return Object;
  }
#else
  static_cast<void>(SO);
#endif
  return {};
}

std::filesystem::path debugFileOf(const std::filesystem::path &SO) {
  auto Object = debugMapObjectOf(SO);
  return Object.empty() ? SO : Object;
}

void removeOutput(const std::filesystem::path &SO) {
  std::error_code Error;
  if (!std::filesystem::exists(SO, Error)) {
    return;
  }
  const auto Debug = debugFileOf(SO);
  std::filesystem::remove(SO, Error);
  std::filesystem::remove(Debug, Error);
}

std::vector<std::pair<std::string, std::string>>
sectionContents(const std::filesystem::path &P) {
  std::vector<std::pair<std::string, std::string>> Result;
  auto O = llvm::object::ObjectFile::createObjectFile(P.string());
  if (!O) {
    llvm::consumeError(O.takeError());
    return Result;
  }
  for (const auto &Sec : O->getBinary()->sections()) {
#if LLVM_VERSION_MAJOR < 10
    llvm::StringRef Name;
    if (Sec.getName(Name)) {
      continue;
    }
    std::string SecName = Name.str();
#else
    auto Name = Sec.getName();
    if (!Name) {
      llvm::consumeError(Name.takeError());
      continue;
    }
    std::string SecName = Name->str();
#endif
    auto Data = Sec.getContents();
    if (!Data) {
      llvm::consumeError(Data.takeError());
      continue;
    }
    Result.emplace_back(std::move(SecName), Data->str());
  }
  return Result;
}

struct NativeDwarf {
  llvm::object::OwningBinary<llvm::object::ObjectFile> Obj;
  std::unique_ptr<llvm::DWARFContext> Ctx;
  bool open(const std::filesystem::path &P) {
    auto O =
        llvm::object::ObjectFile::createObjectFile(debugFileOf(P).string());
    if (!O) {
      llvm::consumeError(O.takeError());
      return false;
    }
    Obj = std::move(*O);
    Ctx = llvm::DWARFContext::create(*Obj.getBinary());
    return Ctx->getNumCompileUnits() > 0;
  }
  bool hasSubprogram(std::string_view Name) {
    for (const auto &CU : Ctx->compile_units()) {
      for (const auto &Entry : CU->dies()) {
        llvm::DWARFDie D(CU.get(), &Entry);
        if (D.getTag() == llvm::dwarf::DW_TAG_subprogram &&
            D.getName(llvm::DINameKind::ShortName) &&
            Name == D.getName(llvm::DINameKind::ShortName)) {
          return true;
        }
      }
    }
    return false;
  }
  bool hasLine(std::string_view File, uint32_t Line) {
    for (const auto &CU : Ctx->compile_units()) {
      auto *LT = Ctx->getLineTableForUnit(CU.get());
      if (!LT) {
        continue;
      }
      for (const auto &Row : LT->Rows) {
        std::string Path;
        LT->getFileNameByIndex(
            Row.File, CU->getCompilationDir(),
            llvm::DILineInfoSpecifier::FileLineInfoKind::AbsoluteFilePath,
            Path);
        const std::string_view View(Path);
        if (Row.Line == Line && View.size() >= File.size() &&
            View.substr(View.size() - File.size()) == File) {
          return true;
        }
      }
    }
    return false;
  }
};

/// Returns the object of a debug build. On macOS, the object must have DWARF.
std::filesystem::path expectDebugObject(const std::filesystem::path &SO) {
  auto Object = debugMapObjectOf(SO);
#if WASMEDGE_OS_MACOS
  NativeDwarf D;
  EXPECT_TRUE(D.open(Object)) << Object;
#else
  EXPECT_TRUE(Object.empty()) << Object;
#endif
  return Object;
}

uint32_t markerLine(std::string_view Marker,
                    std::string_view Source = "dwarf_basic.c"sv) {
  std::ifstream In(fixture(Source));
  std::string Text;
  for (uint32_t N = 1; std::getline(In, Text); ++N) {
    if (Text.find(Marker) != std::string::npos) {
      return N;
    }
  }
  return 0;
}

#if LLVM_VERSION_MAJOR < 10
#else
std::vector<uint64_t> lineAddresses(NativeDwarf &D, uint32_t Line) {
  std::vector<uint64_t> Result;
  for (const auto &CU : D.Ctx->compile_units()) {
    if (auto *LT = D.Ctx->getLineTableForUnit(CU.get())) {
      for (const auto &Row : LT->Rows) {
        if (Row.Line == Line && !Row.EndSequence) {
          Result.push_back(Row.Address.Address);
        }
      }
    }
  }
  std::sort(Result.begin(), Result.end());
  return Result;
}

std::optional<uint64_t> constantOf(llvm::ArrayRef<uint8_t> Expr) {
  namespace dwarf = llvm::dwarf;
  if (Expr.size() < 2 || Expr.back() != dwarf::DW_OP_stack_value) {
    return std::nullopt;
  }
  const auto Op = Expr.front();
  if (Op >= dwarf::DW_OP_lit0 && Op <= dwarf::DW_OP_lit31) {
    return Expr.size() == 2 ? std::optional<uint64_t>(Op - dwarf::DW_OP_lit0)
                            : std::nullopt;
  }
  if (Op != dwarf::DW_OP_constu && Op != dwarf::DW_OP_consts) {
    return std::nullopt;
  }
  unsigned Size = 0;
  const char *Error = nullptr;
  const auto *Begin = Expr.data() + 1;
  const auto *End = Expr.data() + Expr.size() - 1;
  const uint64_t Value = Op == dwarf::DW_OP_constu
                             ? llvm::decodeULEB128(Begin, &Size, End, &Error)
                             : static_cast<uint64_t>(llvm::decodeSLEB128(
                                   Begin, &Size, End, &Error));
  if (Error || Begin + Size != End) {
    return std::nullopt;
  }
  return Value;
}
#endif

#if LLVM_VERSION_MAJOR < 18
#else
bool coversAddress(const llvm::DWARFLocationExpressionsVector &Locations,
                   uint64_t Address) {
  return std::any_of(Locations.begin(), Locations.end(),
                     [Address](const llvm::DWARFLocationExpression &L) {
                       return L.Range && L.Range->LowPC <= Address &&
                              Address < L.Range->HighPC && !L.Expr.empty();
                     });
}

#endif

TEST(DebugInfoAOTTest, ArtificialUnitComesLast) {
#if !WASMEDGE_OS_MACOS
  GTEST_SKIP() << "only a debug map depends on the order";
#else
  // ld64 names the debug map entry of an object after its first unit.
  for (auto Name :
       {"dwarf_basic_O0.wasm"sv, "dwarf_basic_mem64_import_O0.wasm"sv}) {
    Configure Conf;
    Conf.addProposal(Proposal::Memory64);
    const auto SO =
        compileToSO(Conf, Name, true, CompilerConfigure::OptimizationLevel::O0);
    ASSERT_FALSE(SO.empty()) << Name;
    NativeDwarf D;
    ASSERT_TRUE(D.open(SO)) << Name;
    std::vector<std::string> Units;
    for (const auto &CU : D.Ctx->compile_units()) {
      const char *Unit = CU->getUnitDIE().getName(llvm::DINameKind::ShortName);
      Units.emplace_back(Unit ? Unit : "");
    }
    ASSERT_GE(Units.size(), 2U) << Name;
    EXPECT_EQ(Units.front(), "dwarf_basic.c") << Name;
    EXPECT_EQ(Units.back(), "<wasm>") << Name;
    removeOutput(SO);
  }
#endif
}

TEST(DebugInfoAOTTest, InlinedSubroutine) {
  // Test the inlined subroutines.
  //
  //   1.  The inlined function twice has an inlined subroutine.
  //   2.  An inlined call keeps its call file.
  //   3.  An inlined function stays in its unit.

  // The inlined function twice has an inlined subroutine.
  {
    auto SO = compileToSO(Configure{}, "dwarf_basic_O0.wasm"sv, true,
                          CompilerConfigure::OptimizationLevel::O0);
    ASSERT_FALSE(SO.empty());
    NativeDwarf D;
    ASSERT_TRUE(D.open(SO));
    bool Found = false;
    for (const auto &CU : D.Ctx->compile_units()) {
      for (const auto &Entry : CU->dies()) {
        llvm::DWARFDie Die(CU.get(), &Entry);
        if (Die.getTag() == llvm::dwarf::DW_TAG_inlined_subroutine) {
          auto Origin = Die.getAttributeValueAsReferencedDie(
              llvm::dwarf::DW_AT_abstract_origin);
          Found |= Origin && Origin.getName(llvm::DINameKind::ShortName) &&
                   "twice"sv == Origin.getName(llvm::DINameKind::ShortName);
        }
      }
    }
    EXPECT_TRUE(Found);
    removeOutput(SO);
  }

  // An inlined call keeps its call file.
  {
    auto SO = compileToSO(Configure{}, "dwarf_inline_O2.wasm"sv, true,
                          CompilerConfigure::OptimizationLevel::O0);
    ASSERT_FALSE(SO.empty());
    NativeDwarf D;
    ASSERT_TRUE(D.open(SO));
    std::vector<std::pair<uint64_t, std::string>> Calls;
    for (const auto &CU : D.Ctx->compile_units()) {
      auto *LT = D.Ctx->getLineTableForUnit(CU.get());
      if (!LT) {
        continue;
      }
      for (const auto &Entry : CU->dies()) {
        llvm::DWARFDie Die(CU.get(), &Entry);
        if (Die.getTag() != llvm::dwarf::DW_TAG_inlined_subroutine) {
          continue;
        }
        auto File =
            llvm::dwarf::toUnsigned(Die.find(llvm::dwarf::DW_AT_call_file));
        std::string Path;
        if (File &&
            LT->getFileNameByIndex(
                *File, CU->getCompilationDir(),
                llvm::DILineInfoSpecifier::FileLineInfoKind::AbsoluteFilePath,
                Path)) {
          const auto Slash = Path.find_last_of("/\\");
          Calls.emplace_back(
              llvm::dwarf::toUnsigned(Die.find(llvm::dwarf::DW_AT_call_line),
                                      0),
              Slash == std::string::npos ? Path : Path.substr(Slash + 1));
        }
      }
    }
    auto Has = [&Calls](uint64_t Line, std::string_view File) {
      return std::find(Calls.begin(), Calls.end(),
                       std::make_pair(Line, std::string(File))) != Calls.end();
    };
    EXPECT_TRUE(Has(7, "dwarf_inline.c"sv));
    EXPECT_TRUE(Has(4, "dwarf_inline_body.inc"sv));
    EXPECT_FALSE(Has(4, "dwarf_inline.c"sv));
    removeOutput(SO);
  }

  // An inlined function stays in its unit.
  {
    auto SO = compileToSO(Configure{}, "dwarf_units_O2.wasm"sv, true,
                          CompilerConfigure::OptimizationLevel::O0);
    ASSERT_FALSE(SO.empty());
    NativeDwarf D;
    ASSERT_TRUE(D.open(SO));
    uint32_t Found = 0;
    for (const auto &CU : D.Ctx->compile_units()) {
      const char *UnitName =
          CU->getUnitDIE().getName(llvm::DINameKind::ShortName);
      for (const auto &Entry : CU->dies()) {
        llvm::DWARFDie Die(CU.get(), &Entry);
        const char *Name = Die.getName(llvm::DINameKind::ShortName);
        if (Die.getTag() != llvm::dwarf::DW_TAG_subprogram || !Name ||
            "helper"sv != Name) {
          continue;
        }
        ++Found;
        ASSERT_NE(UnitName, nullptr);
        const std::string_view Unit(UnitName);
        EXPECT_TRUE(
            Unit.size() >= "dwarf_units_helper.c"sv.size() &&
            Unit.substr(Unit.size() - "dwarf_units_helper.c"sv.size()) ==
                "dwarf_units_helper.c"sv)
            << Unit;
      }
    }
    EXPECT_GT(Found, 0U);
    removeOutput(SO);
  }
}

bool setSubprogramRanges(
    AST::Module &Mod,
    const std::map<std::string, std::pair<uint32_t, uint32_t>> &Ranges) {
  std::vector<std::pair<uint64_t, uint32_t>> Patches;
  {
    auto R = LLVM::DebugInfo::DwarfReader::create(Mod);
    if (!R) {
      return false;
    }
    for (const auto &CU : R->getContext().compile_units()) {
      for (const auto &Entry : CU->dies()) {
        llvm::DWARFDie Die(CU.get(), &Entry);
        const char *Name = Die.getName(llvm::DINameKind::ShortName);
        if (Die.getTag() != llvm::dwarf::DW_TAG_subprogram || !Name) {
          continue;
        }
        auto It = Ranges.find(Name);
        if (It == Ranges.end()) {
          continue;
        }
        const auto [Low, High] = It->second;
        for (const auto &A : Die.attributes()) {
          if (A.Attr == llvm::dwarf::DW_AT_low_pc && A.ByteSize == 4) {
            Patches.emplace_back(A.Offset, Low);
          } else if (A.Attr == llvm::dwarf::DW_AT_high_pc && A.ByteSize == 4 &&
                     A.Value.getForm() == llvm::dwarf::DW_FORM_data4) {
            Patches.emplace_back(A.Offset, High - Low);
          }
        }
      }
    }
  }
  for (auto &Custom : Mod.getCustomSections()) {
    if (Custom.getName() != ".debug_info"sv) {
      continue;
    }
    auto &Bytes = Custom.getContent();
    for (const auto &[Offset, Value] : Patches) {
      for (uint32_t I = 0; I < 4; ++I) {
        Bytes[Offset + I] = static_cast<uint8_t>(Value >> (I * 8));
      }
    }
  }
  return Patches.size() == Ranges.size() * 2;
}

TEST(DebugInfoAOTTest, LinesAndSubprograms) {
  // Test the lines and subprograms.
  //
  //   1.  Functions get subprograms and lines.
  //   2.  Optimized code is marked.
  //   3.  A function without DWARF gets an artificial subprogram.
  //   4.  Line rows keep their discriminators.
  //   5.  A subprogram over two bodies keeps the other functions.

  // Functions get subprograms and lines.
  {
    for (auto Level : {CompilerConfigure::OptimizationLevel::O0,
                       CompilerConfigure::OptimizationLevel::O2}) {
      auto SO = compileToSO(Configure{}, "dwarf_basic_O0.wasm"sv, true, Level);
      ASSERT_FALSE(SO.empty());
      NativeDwarf D;
      ASSERT_TRUE(D.open(SO));
      EXPECT_TRUE(D.hasSubprogram("sumList"sv));
      EXPECT_TRUE(D.hasSubprogram("fact"sv));
      EXPECT_TRUE(D.hasSubprogram("run"sv));
      EXPECT_TRUE(D.hasLine("dwarf_basic.c"sv, markerLine("BREAK_SUMLIST"sv)));
      EXPECT_TRUE(D.hasLine("dwarf_basic.c"sv, markerLine("BREAK_RUN"sv)));
      if (Level == CompilerConfigure::OptimizationLevel::O0) {
        EXPECT_TRUE(D.hasLine("dwarf_basic.c"sv, markerLine("BREAK_FACT"sv)));
      }
      removeOutput(SO);
    }
  }

  // Optimized code is marked.
  {
    for (const auto Level : {CompilerConfigure::OptimizationLevel::O0,
                             CompilerConfigure::OptimizationLevel::O2}) {
      Configure Conf;
      auto Mod = loadFixture(Conf, "dwarf_basic_O0.wasm"sv);
      ASSERT_NE(Mod, nullptr);
      auto Data = compileToIR(Conf, *Mod, Level);
      ASSERT_TRUE(Data);
      auto &M = *llvm::unwrap(Data->extract().LLModule.unwrap());
      const bool Optimized = Level != CompilerConfigure::OptimizationLevel::O0;
      uint32_t Units = 0;
      for (const auto *CU : M.debug_compile_units()) {
        EXPECT_EQ(CU->isOptimized(), Optimized) << CU->getProducer().str();
        ++Units;
      }
      EXPECT_GT(Units, 0U);
      uint32_t Subprograms = 0;
      for (const auto &F : M) {
        if (const auto *SP = F.getSubprogram()) {
          EXPECT_EQ(SP->isOptimized(), Optimized) << SP->getName().str();
          ++Subprograms;
        }
      }
      EXPECT_GT(Subprograms, 0U);
    }
  }

  // A function without DWARF gets an artificial subprogram.
  {
    for (auto Level : {CompilerConfigure::OptimizationLevel::O0,
                       CompilerConfigure::OptimizationLevel::O2}) {
      for (auto Name : {"dwarf_basic_O0.wasm"sv, "dwarf_basic_O2.wasm"sv}) {
        auto SO = compileToSO(Configure{}, Name, true, Level);
        ASSERT_FALSE(SO.empty());
        NativeDwarf D;
        ASSERT_TRUE(D.open(SO));
        EXPECT_TRUE(D.hasSubprogram("run"sv)) << Name;
        bool Artificial = false;
        for (const auto &CU : D.Ctx->compile_units()) {
          for (const auto &Entry : CU->dies()) {
            llvm::DWARFDie Die(CU.get(), &Entry);
            if (Die.getTag() == llvm::dwarf::DW_TAG_subprogram &&
                Die.getName(llvm::DINameKind::ShortName) &&
                "plain"sv == Die.getName(llvm::DINameKind::ShortName)) {
              Artificial =
                  static_cast<bool>(Die.find(llvm::dwarf::DW_AT_artificial));
            }
          }
        }
        EXPECT_TRUE(Artificial) << Name;
        removeOutput(SO);
      }
    }
  }

  // Line rows keep their discriminators.
  {
    const auto Line = markerLine("LOOP_LINE"sv, "dwarf_discriminator.c"sv);
    ASSERT_NE(Line, 0U);
    auto Discriminators = [Line](llvm::DWARFContext &Ctx) {
      std::set<uint32_t> Result;
      for (const auto &CU : Ctx.compile_units()) {
        if (const auto *LT = Ctx.getLineTableForUnit(CU.get())) {
          for (const auto &Row : LT->Rows) {
            if (Row.Line == Line && Row.Discriminator != 0) {
              Result.insert(Row.Discriminator);
            }
          }
        }
      }
      return Result;
    };
    std::set<uint32_t> Wasm;
    {
      Configure Conf;
      auto Mod = loadFixture(Conf, "dwarf_discriminator_O2.wasm"sv);
      ASSERT_NE(Mod, nullptr);
      auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
      ASSERT_NE(R, nullptr);
      Wasm = Discriminators(R->getContext());
    }
    ASSERT_FALSE(Wasm.empty());
    auto SO = compileToSO(Configure{}, "dwarf_discriminator_O2.wasm"sv, true,
                          CompilerConfigure::OptimizationLevel::O0);
    ASSERT_FALSE(SO.empty());
    NativeDwarf D;
    ASSERT_TRUE(D.open(SO));
    EXPECT_EQ(Discriminators(*D.Ctx), Wasm);
    removeOutput(SO);
  }

  // A subprogram over two bodies keeps the other functions.
  {
    Configure Conf;
    auto Mod = loadFixture(Conf, "dwarf_basic_O0.wasm"sv);
    ASSERT_NE(Mod, nullptr);
    std::map<std::string, std::pair<uint32_t, uint32_t>> Old;
    {
      auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
      ASSERT_NE(R, nullptr);
      for (uint32_t I = 0; I < Mod->getCodeSection().getContent().size(); ++I) {
        auto Die = R->getSubprogram(I);
        if (!Die) {
          continue;
        }
        auto Ranges = Die.getAddressRanges();
        ASSERT_TRUE(static_cast<bool>(Ranges));
        ASSERT_EQ(Ranges->size(), 1U);
        Old[Die.getName(llvm::DINameKind::ShortName)] = {
            static_cast<uint32_t>(Ranges->front().LowPC),
            static_cast<uint32_t>(Ranges->front().HighPC)};
      }
    }
    ASSERT_EQ(Old.count("sumList"), 1U);
    ASSERT_EQ(Old.count("fact"), 1U);
    ASSERT_LT(Old["sumList"].second, Old["fact"].first);
    ASSERT_TRUE(setSubprogramRanges(
        *Mod, {{"sumList", {Old["sumList"].first, Old["fact"].second}},
               {"fact", {0, Old["fact"].second}}}));
    {
      auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
      ASSERT_NE(R, nullptr);
      uint32_t Bodies = 0;
      for (uint32_t I = 0; I < Mod->getCodeSection().getContent().size(); ++I) {
        if (auto Die = R->getSubprogram(I);
            Die && Die.getName(llvm::DINameKind::ShortName) == "sumList"sv) {
          ++Bodies;
        }
      }
      ASSERT_EQ(Bodies, 2U);
    }
    const auto SO = compileModuleToSO(Conf, *Mod, true,
                                      CompilerConfigure::OptimizationLevel::O0,
                                      tempOutput("shared-subprogram"sv));
    ASSERT_FALSE(SO.empty());
    NativeDwarf D;
    ASSERT_TRUE(D.open(SO));
    EXPECT_TRUE(D.hasSubprogram("run"sv));
    EXPECT_TRUE(D.hasLine("dwarf_basic.c"sv, markerLine("BREAK_RUN"sv)));
    EXPECT_TRUE(D.hasLine("dwarf_basic.c"sv, markerLine("BREAK_SUMLIST"sv)));
    removeOutput(SO);
  }
}

TEST(DebugInfoAOTTest, Recompile) {
  // Test the debug objects of a library that is built again.
  //
  //   1.  A build with debug info keeps the replaced object.
  //   2.  A build without debug info keeps the object.
  //   3.  Concurrent builds keep every object.

  // A build with debug info keeps the replaced object.
  {
    const auto SO = tempOutput("recompile"sv);
    std::vector<std::filesystem::path> Neighbors;
    for (auto Suffix : {".0123456789abcdef.o"sv, ".o"sv}) {
      auto P = SO;
      P.replace_extension();
      P += Suffix;
      std::ofstream(P) << "user";
      Neighbors.push_back(std::move(P));
    }
    const auto Level = CompilerConfigure::OptimizationLevel::O0;
    ASSERT_EQ(
        compileToSO(Configure{}, "dwarf_basic_O0.wasm"sv, true, Level, SO), SO);
    const auto First = expectDebugObject(SO);
    ASSERT_EQ(
        compileToSO(Configure{}, "dwarf_basic_O0.wasm"sv, true, Level, SO), SO);
    const auto Second = expectDebugObject(SO);
    std::error_code Error;
    if (!First.empty()) {
      EXPECT_NE(First, Second);
      NativeDwarf D;
      EXPECT_TRUE(D.open(First)) << First;
      std::filesystem::remove(First, Error);
    }
    for (const auto &P : Neighbors) {
      EXPECT_TRUE(std::filesystem::exists(P)) << P;
      std::filesystem::remove(P, Error);
    }
    removeOutput(SO);
  }

  // A build without debug info keeps the object.
  {
    const auto SO = tempOutput("recompile-nodebug"sv);
    const auto Level = CompilerConfigure::OptimizationLevel::O0;
    ASSERT_EQ(
        compileToSO(Configure{}, "dwarf_basic_O0.wasm"sv, true, Level, SO), SO);
    const auto First = expectDebugObject(SO);
    ASSERT_EQ(
        compileToSO(Configure{}, "dwarf_basic_O0.wasm"sv, false, Level, SO),
        SO);
    EXPECT_TRUE(debugMapObjectOf(SO).empty());
    if (!First.empty()) {
      NativeDwarf D;
      EXPECT_TRUE(D.open(First)) << First;
      std::error_code Error;
      std::filesystem::remove(First, Error);
    }
    removeOutput(SO);
  }

  // Concurrent builds keep every object.
  {
    const auto SO = tempOutput("recompile-concurrent"sv);
    const auto Level = CompilerConfigure::OptimizationLevel::O0;
    ASSERT_EQ(
        compileToSO(Configure{}, "dwarf_basic_O0.wasm"sv, true, Level, SO), SO);
    std::atomic<uint32_t> Built = 0;
    std::vector<std::thread> Threads;
    for (uint32_t I = 0; I < 4; ++I) {
      Threads.emplace_back([&] {
        if (compileToSO(Configure{}, "dwarf_basic_O0.wasm"sv, true, Level,
                        SO) == SO) {
          ++Built;
        }
      });
    }
    for (auto &T : Threads) {
      T.join();
    }
    EXPECT_EQ(Built.load(), 4U);
    const auto Prefix = SO.stem().u8string() + ".";
    std::vector<std::string> Objects;
    for (const auto &E :
         std::filesystem::directory_iterator(SO.parent_path())) {
      const auto Name = E.path().filename().u8string();
      if (Name.size() == Prefix.size() + "0123456789abcdef.o"sv.size() &&
          Name.compare(0, Prefix.size(), Prefix) == 0 &&
          Name.compare(Name.size() - 2, 2, ".o") == 0) {
        Objects.push_back(Name);
      }
    }
    const auto Kept = expectDebugObject(SO);
    if (Kept.empty()) {
      EXPECT_TRUE(Objects.empty());
    } else {
      EXPECT_EQ(Objects.size(), 5U);
      EXPECT_NE(
          std::find(Objects.begin(), Objects.end(), Kept.filename().u8string()),
          Objects.end());
    }
    std::error_code Error;
    for (const auto &Name : Objects) {
      std::filesystem::remove(SO.parent_path() / Name, Error);
    }
    removeOutput(SO);
  }
}

TEST(DebugInfoAOTTest, FailedRebuild) {
#if WASMEDGE_OS_WINDOWS
  GTEST_SKIP() << "directory permissions do not stop the writes here";
#else
  auto Dir = tempOutput("readonly"sv);
  Dir += ".d";
  std::filesystem::create_directories(Dir);
  const auto SO = Dir / ("library" WASMEDGE_LIB_EXTENSION);
  const auto Level = CompilerConfigure::OptimizationLevel::O0;
  ASSERT_EQ(compileToSO(Configure{}, "dwarf_basic_O0.wasm"sv, true, Level, SO),
            SO);
  auto readAll = [](const std::filesystem::path &P) {
    std::ifstream In(P, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(In), {});
  };
  auto listDir = [&Dir]() {
    std::vector<std::filesystem::path> Names;
    for (const auto &E : std::filesystem::directory_iterator(Dir)) {
      Names.push_back(E.path().filename());
    }
    std::sort(Names.begin(), Names.end());
    return Names;
  };
  const auto Library = readAll(SO);
  const auto Before = listDir();
  std::filesystem::permissions(Dir,
                               std::filesystem::perms::owner_read |
                                   std::filesystem::perms::owner_exec,
                               std::filesystem::perm_options::replace);
  const bool Writable = static_cast<bool>(std::ofstream(Dir / "probe"));
  if (!Writable) {
    EXPECT_TRUE(
        compileToSO(Configure{}, "dwarf_basic_O0.wasm"sv, false, Level, SO)
            .empty());
  }
  std::filesystem::permissions(Dir, std::filesystem::perms::owner_all,
                               std::filesystem::perm_options::replace);
  std::error_code Error;
  if (Writable) {
    std::filesystem::remove_all(Dir, Error);
    GTEST_SKIP() << "the user can write to a read-only directory";
  }
  EXPECT_EQ(readAll(SO), Library);
  EXPECT_EQ(listDir(), Before);
  std::filesystem::remove_all(Dir, Error);
#endif
}

TEST(DebugInfoAOTTest, FailedPublicationLeavesNoFiles) {
  auto Dir = tempOutput("publication"sv);
  Dir += ".d";
  const auto SO = Dir / ("library" WASMEDGE_LIB_EXTENSION);
  std::filesystem::create_directories(SO);
  std::ostringstream Log;
  auto Sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(Log);
  auto &Sinks = spdlog::default_logger()->sinks();
  Sinks.push_back(Sink);
  // The link succeeds, and the publication onto a directory fails.
  EXPECT_TRUE(compileToSO(Configure{}, "dwarf_basic_O0.wasm"sv, true,
                          CompilerConfigure::OptimizationLevel::O0, SO)
                  .empty());
  Sinks.pop_back();
  EXPECT_NE(Log.str().find("AOT output: "), std::string::npos) << Log.str();
  std::vector<std::filesystem::path> Names;
  for (const auto &E : std::filesystem::directory_iterator(Dir)) {
    Names.push_back(E.path().filename());
  }
  EXPECT_EQ(Names, std::vector<std::filesystem::path>{SO.filename()});
  EXPECT_TRUE(std::filesystem::is_empty(SO));
  std::error_code Error;
  std::filesystem::remove_all(Dir, Error);
}

TEST(DebugInfoAOTTest, PercentInLibraryPath) {
  const auto SO = tempOutput("percent%name"sv);
  const auto Level = CompilerConfigure::OptimizationLevel::O0;
  ASSERT_EQ(compileToSO(Configure{}, "dwarf_basic_O0.wasm"sv, true, Level, SO),
            SO);
  const auto First = expectDebugObject(SO);
  if (First.empty()) {
    removeOutput(SO);
    GTEST_SKIP() << "the library keeps its own debug info";
  }
  const auto Prefix = SO.stem().u8string() + ".";
  EXPECT_EQ(First.parent_path(), SO.parent_path());
  EXPECT_EQ(First.filename().u8string().compare(0, Prefix.size(), Prefix), 0)
      << First;
  removeOutput(SO);
}

TEST(DebugInfoAOTTest, LongLibraryNameStillLinks) {
#if WASMEDGE_OS_WINDOWS
  GTEST_SKIP() << "the whole path is limited to 260 characters";
#else
  auto Dir = tempOutput("long-name"sv);
  Dir += ".d";
  std::filesystem::create_directories(Dir);
  const std::string_view Extension = WASMEDGE_LIB_EXTENSION;
  const auto SO =
      Dir / (std::string(255 - Extension.size(), 'n') + WASMEDGE_LIB_EXTENSION);
  for (const bool Debug : {false, true}) {
    ASSERT_EQ(compileToSO(Configure{}, "dwarf_basic_O0.wasm"sv, Debug,
                          CompilerConfigure::OptimizationLevel::O0, SO),
              SO)
        << Debug;
    std::set<std::filesystem::path> Expected = {SO};
    if (Debug) {
      if (const auto Object = expectDebugObject(SO); !Object.empty()) {
        Expected.insert(Dir / Object.filename());
      }
    } else {
      EXPECT_TRUE(debugMapObjectOf(SO).empty());
    }
    std::set<std::filesystem::path> Files;
    for (const auto &E : std::filesystem::directory_iterator(Dir)) {
      Files.insert(E.path());
    }
    EXPECT_EQ(Files, Expected) << Debug;
  }
  std::error_code Error;
  std::filesystem::remove_all(Dir, Error);
#endif
}

TEST(DebugInfoAOTTest, NoDebugInfo) {
  // Test the output without debug info.
  //
  //   1.  Without the option, the library has no debug sections.
  //   2.  For a module without DWARF, the option changes nothing.

  // Without the option, the library has no debug sections.
  {
    auto SO = compileToSO(Configure{}, "dwarf_basic_O0.wasm"sv, false,
                          CompilerConfigure::OptimizationLevel::O0);
    ASSERT_FALSE(SO.empty());
    NativeDwarf D;
    EXPECT_FALSE(D.open(SO));
    removeOutput(SO);
  }

  // For a module without DWARF, the option changes nothing.
  {
    const auto Out = tempOutput("nodebug"sv);
    auto Sections = [&Out](bool Debug) {
      std::vector<std::pair<std::string, std::string>> Result;
      if (!compileToSO(Configure{}, "dwarf_basic_nodebug.wasm"sv, Debug,
                       CompilerConfigure::OptimizationLevel::O2, Out)
               .empty()) {
        Result = sectionContents(Out);
      }
      // A DLL records the random name of the temporary file that lld wrote.
      for (auto &Section : Result) {
        constexpr auto Prefix = ".wasmedge-"sv;
        if (const auto Pos = Section.second.find(Prefix);
            Pos != std::string::npos) {
          Section.second.erase(Pos, Prefix.size() + 16);
        }
      }
      removeOutput(Out);
      return Result;
    };
    const auto Off = Sections(false);
    const auto On = Sections(true);
    ASSERT_FALSE(Off.empty());
    EXPECT_EQ(Off, On);
  }
}

TEST(DebugInfoAOTTest, MalformedDwarf) {
  // Test the modules with malformed DWARF.
  //
  //   1.  A module with corrupt DWARF compiles and runs.
  //   2.  A module with a self-referential type compiles.

  // A module with corrupt DWARF compiles and runs.
  {
    Configure Conf;
    auto Mod = loadFixture(Conf, "dwarf_basic_O0.wasm"sv);
    ASSERT_NE(Mod, nullptr);
    for (auto &Custom : Mod->getCustomSections()) {
      if (Custom.getName() == ".debug_info"sv) {
        auto &Bytes = Custom.getContent();
        Bytes.resize(Bytes.size() / 2);
      }
    }
    const auto SO = compileModuleToSO(
        Conf, *Mod, true, CompilerConfigure::OptimizationLevel::O0,
        tempOutput("corrupt"sv), readHexFixture("dwarf_basic_O0.wasm"sv));
    ASSERT_FALSE(SO.empty());
    {
      Configure RunConf;
      RunConf.getRuntimeConfigure().setRunMode(RunMode::AOT);
      VM::VM Machine(RunConf);
      ASSERT_TRUE(Machine.loadWasm(SO));
      ASSERT_TRUE(Machine.validate());
      ASSERT_TRUE(Machine.instantiate());
      auto R = Machine.execute("run"sv);
      ASSERT_TRUE(R);
      EXPECT_EQ((*R)[0].first.get<uint32_t>(), 43U);
    }
    removeOutput(SO);
  }

  // A module with a self-referential type compiles.
  {
    Configure Conf;
    Conf.getCompilerConfigure().setDebugInfo(true);
    auto Mod = loadFixture(Conf, "dwarf_basic_O0.wasm"sv);
    ASSERT_NE(Mod, nullptr);
    uint64_t ArrayOffset = 0;
    uint64_t AttrOffset = 0;
    uint32_t SelfRef = 0;
    {
      auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
      ASSERT_NE(R, nullptr);
      for (const auto &CU : R->getContext().compile_units()) {
        for (const auto &Entry : CU->dies()) {
          llvm::DWARFDie D(CU.get(), &Entry);
          if (AttrOffset != 0 || D.getTag() != llvm::dwarf::DW_TAG_array_type) {
            continue;
          }
          for (const auto &A : D.attributes()) {
            if (A.Attr == llvm::dwarf::DW_AT_type &&
                A.Value.getForm() == llvm::dwarf::DW_FORM_ref4) {
              ArrayOffset = D.getOffset();
              AttrOffset = A.Offset;
              SelfRef = static_cast<uint32_t>(D.getOffset() - CU->getOffset());
            }
          }
        }
      }
    }
    ASSERT_NE(AttrOffset, 0U);
    for (auto &Custom : Mod->getCustomSections()) {
      if (Custom.getName() == ".debug_info"sv) {
        auto &Bytes = Custom.getContent();
        ASSERT_LE(AttrOffset + 4, Bytes.size());
        for (uint32_t I = 0; I < 4; ++I) {
          Bytes[AttrOffset + I] = static_cast<Byte>(SelfRef >> (I * 8));
        }
      }
    }
    llvm::LLVMContext Ctx;
    llvm::Module M("t", Ctx);
    auto DI = LLVM::DebugInfo::ModuleDebugInfo::create(
        *Mod, llvm::wrap(&M), LLVM::DebugInfo::ModuleDebugInfo::Part::All);
    ASSERT_NE(DI, nullptr);
    EXPECT_NE(DI->translateType(ArrayOffset), nullptr);
    DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(M, &llvm::errs()));
    const auto SO = compileModuleToSO(Conf, *Mod, true,
                                      CompilerConfigure::OptimizationLevel::O0,
                                      tempOutput("self-referential"sv));
    EXPECT_FALSE(SO.empty());
    removeOutput(SO);
  }
}

TEST(DebugInfoAOTTest, UnrepresentableVariantsAreOmitted) {
  SKIP_IF_NATIVE_GETS_ONLY_LINES();
  namespace dwarf = llvm::dwarf;
  for (const bool DiscrList : {false, true}) {
    Configure Conf;
    auto Mod = loadFixture(Conf, "dwarf_enum_O0.wasm"sv);
    ASSERT_NE(Mod, nullptr);
    uint64_t Code = 0;
    {
      auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
      ASSERT_NE(R, nullptr);
      auto Tagged =
          findType(R->getContext(), dwarf::DW_TAG_structure_type, "Tagged"sv);
      ASSERT_TRUE(Tagged);
      for (auto Part : Tagged.children()) {
        if (Part.getTag() != dwarf::DW_TAG_variant_part) {
          continue;
        }
        auto Target =
            DiscrList
                ? Part.getFirstChild().getSibling()
                : Part.getAttributeValueAsReferencedDie(dwarf::DW_AT_discr);
        ASSERT_TRUE(Target);
        Code = Target.getAbbreviationDeclarationPtr()->getCode();
      }
    }
    ASSERT_NE(Code, 0U);
    ASSERT_GT(
        renameAbbrevAttribute(
            *Mod, [Code](uint64_t C, uint64_t) { return C == Code; },
            DiscrList ? dwarf::DW_AT_discr_value : dwarf::DW_AT_type,
            DiscrList ? dwarf::DW_AT_discr_list : dwarf::DW_AT_description),
        0U);
    const auto SO = compileModuleToSO(
        Conf, *Mod, true, CompilerConfigure::OptimizationLevel::O0,
        tempOutput(DiscrList ? "discr-list"sv : "no-discr"sv));
    ASSERT_FALSE(SO.empty()) << DiscrList;
    NativeDwarf D;
    ASSERT_TRUE(D.open(SO));
    auto Native = findType(*D.Ctx, dwarf::DW_TAG_structure_type, "Tagged"sv);
    ASSERT_TRUE(Native) << DiscrList;
    for (auto Part : Native.children()) {
      EXPECT_NE(Part.getTag(), dwarf::DW_TAG_variant_part) << DiscrList;
    }
    removeOutput(SO);
  }
}

llvm::DWARFDie findVariable(llvm::DWARFContext &Ctx, std::string_view Fn,
                            std::string_view Var) {
  for (const auto &CU : Ctx.compile_units()) {
    for (const auto &Entry : CU->dies()) {
      llvm::DWARFDie D(CU.get(), &Entry);
      const auto Tag = D.getTag();
      if ((Tag != llvm::dwarf::DW_TAG_variable &&
           Tag != llvm::dwarf::DW_TAG_formal_parameter) ||
          !D.getName(llvm::DINameKind::ShortName) ||
          Var != D.getName(llvm::DINameKind::ShortName)) {
        continue;
      }
      auto P = D.getParent();
      while (P && P.getTag() == llvm::dwarf::DW_TAG_lexical_block) {
        P = P.getParent();
      }
      const bool InFn = P && P.getName(llvm::DINameKind::ShortName) &&
                        Fn == P.getName(llvm::DINameKind::ShortName);
      const bool Global =
          Fn.empty() && P && P.getTag() == llvm::dwarf::DW_TAG_compile_unit;
      if (InFn || Global) {
        return D;
      }
    }
  }
  return {};
}

const llvm::Value *fakeUseOperand(const llvm::Instruction &I) {
  const auto *Call = llvm::dyn_cast<llvm::CallInst>(&I);
  if (!Call || Call->arg_size() == 0) {
    return nullptr;
  }
#if LLVM_VERSION_MAJOR < 20
#else
  if (Call->getIntrinsicID() == llvm::Intrinsic::fake_use) {
    return Call->getArgOperand(0);
  }
#endif
  if (const auto *IA =
          llvm::dyn_cast<llvm::InlineAsm>(Call->getCalledOperand());
      IA && IA->getAsmString().empty()) {
    return Call->getArgOperand(0);
  }
  return nullptr;
}

TEST(DebugInfoAOTTest, OgKeepsBlockVariablesUntilScopeEnd) {
  SKIP_IF_NATIVE_GETS_ONLY_LINES();
#if LLVM_VERSION_MAJOR < 19
  GTEST_SKIP() << "debug records need LLVM 19 or newer";
#else
  Configure Conf;
  auto Mod = loadFixture(Conf, "dwarf_scope_Og.wasm"sv);
  ASSERT_NE(Mod, nullptr);
  auto Data = compileToIR(Conf, *Mod, CompilerConfigure::OptimizationLevel::Og);
  ASSERT_TRUE(Data);
  auto &M = *llvm::unwrap(Data->extract().LLModule.unwrap());
  EXPECT_FALSE(llvm::verifyModule(M, &llvm::errs()));
  auto It = std::find_if(M.begin(), M.end(), [](const llvm::Function &F) {
    return F.getSubprogram() && F.getSubprogram()->getName() == "scoped";
  });
  ASSERT_NE(It, M.end());
  std::vector<const llvm::Value *> Steps;
  for (const auto &I : llvm::instructions(*It)) {
    for (const llvm::DbgVariableRecord &DVR :
         llvm::filterDbgVars(I.getDbgRecordRange())) {
      if (DVR.getVariable()->getName() == "Step") {
        for (const auto *V : DVR.location_ops()) {
          Steps.push_back(V);
        }
      }
    }
  }
  auto Returns = [](const llvm::BasicBlock &BB) {
    const auto *Term = BB.getTerminator();
    if (llvm::isa<llvm::ReturnInst>(Term)) {
      return true;
    }
#if LLVM_VERSION_MAJOR < 23
    const auto *Br = llvm::dyn_cast<llvm::BranchInst>(Term);
    return Br && Br->isUnconditional() &&
           llvm::isa<llvm::ReturnInst>(Br->getSuccessor(0)->getTerminator());
#else
    const auto *Br = llvm::dyn_cast<llvm::UncondBrInst>(Term);
    return Br &&
           llvm::isa<llvm::ReturnInst>(Br->getSuccessor()->getTerminator());
#endif
  };
  bool StepInScope = false;
  bool ArgAtRet = false;
  uint32_t MaxUsesAtRet = 0;
  for (const auto &BB : *It) {
    const bool AtRet = Returns(BB);
    uint32_t UsesAtRet = 0;
    for (const auto &I : BB) {
      const auto *V = fakeUseOperand(I);
      if (!V) {
        continue;
      }
      const bool IsStep =
          std::find(Steps.begin(), Steps.end(), V) != Steps.end();
      StepInScope |= IsStep && !AtRet;
      if (AtRet) {
        ++UsesAtRet;
        ArgAtRet |= llvm::isa<llvm::Argument>(V);
      }
    }
    MaxUsesAtRet = std::max(MaxUsesAtRet, UsesAtRet);
  }
  EXPECT_TRUE(StepInScope);
  EXPECT_TRUE(ArgAtRet);
  EXPECT_EQ(MaxUsesAtRet, 1U);
#endif
}

bool setGlobalAddress(AST::Module &Mod, std::string_view Var,
                      uint32_t Address) {
  uint64_t At = 0;
  {
    auto R = LLVM::DebugInfo::DwarfReader::create(Mod);
    if (!R) {
      return false;
    }
    auto Die = findVariable(R->getContext(), ""sv, Var);
    if (!Die) {
      return false;
    }
    for (const auto &A : Die.attributes()) {
      if (A.Attr == llvm::dwarf::DW_AT_location &&
          A.Value.getForm() == llvm::dwarf::DW_FORM_exprloc &&
          A.ByteSize == 6) {
        At = A.Offset + 2;
      }
    }
  }
  for (auto &Custom : Mod.getCustomSections()) {
    if (Custom.getName() != ".debug_info"sv || At == 0) {
      continue;
    }
    auto &Bytes = Custom.getContent();
    if (Bytes[At - 1] != llvm::dwarf::DW_OP_addr) {
      return false;
    }
    for (uint32_t I = 0; I < 4; ++I) {
      Bytes[At + I] = static_cast<uint8_t>(Address >> (I * 8));
    }
    return true;
  }
  return false;
}

TEST(DebugInfoAOTTest, VariableLocation) {
  // Test the locations of variables.
  //
  //   1.  Variables and globals have locations.
  //   2.  A variable without a location keeps its name.
  //   3.  A catch block keeps its locals.
  //   4.  Constant locals keep their value.
  //   5.  A global at address zero keeps its location.
  SKIP_IF_NATIVE_GETS_ONLY_LINES();

  // Variables and globals have locations.
  {
    auto SO = compileToSO(Configure{}, "dwarf_basic_O0.wasm"sv, true,
                          CompilerConfigure::OptimizationLevel::O0);
    ASSERT_FALSE(SO.empty());
    NativeDwarf D;
    ASSERT_TRUE(D.open(SO));
    for (auto [Fn, Var] :
         {std::pair{"sumList"sv, "Head"sv}, std::pair{"sumList"sv, "Total"sv},
          std::pair{"sumList"sv, "N"sv},
          std::pair{"sumList"sv, "__wasm_memory"sv}, std::pair{"fact"sv, "N"sv},
          std::pair{""sv, "Counter"sv}, std::pair{""sv, "Nodes"sv}}) {
      auto V = findVariable(*D.Ctx, Fn, Var);
      ASSERT_TRUE(V) << Fn << "::" << Var;
      EXPECT_TRUE(V.find(llvm::dwarf::DW_AT_location)) << Fn << "::" << Var;
    }
    removeOutput(SO);
  }

  // A variable without a location keeps its name.
  {
    namespace dwarf = llvm::dwarf;
    Configure Conf;
    auto Mod = loadFixture(Conf, "dwarf_basic_O0.wasm"sv);
    ASSERT_NE(Mod, nullptr);
    uint64_t Code = 0;
    {
      auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
      ASSERT_NE(R, nullptr);
      for (const auto &CU : R->getContext().compile_units()) {
        for (const auto &Entry : CU->dies()) {
          llvm::DWARFDie Die(CU.get(), &Entry);
          const char *Name = Die.getName(llvm::DINameKind::ShortName);
          if (Die.getTag() == dwarf::DW_TAG_variable && Name &&
              "Total"sv == Name) {
            Code = Die.getAbbreviationDeclarationPtr()->getCode();
          }
        }
      }
    }
    ASSERT_NE(Code, 0U);
    ASSERT_GT(renameAbbrevAttribute(
                  *Mod, [Code](uint64_t C, uint64_t) { return C == Code; },
                  dwarf::DW_AT_location, dwarf::DW_AT_description),
              0U);
    const auto SO = compileModuleToSO(Conf, *Mod, true,
                                      CompilerConfigure::OptimizationLevel::O0,
                                      tempOutput("no-location"sv));
    ASSERT_FALSE(SO.empty());
    NativeDwarf D;
    ASSERT_TRUE(D.open(SO));
    auto Total = findVariable(*D.Ctx, "sumList"sv, "Total"sv);
    ASSERT_TRUE(Total);
    EXPECT_FALSE(Total.find(dwarf::DW_AT_location));
    EXPECT_TRUE(Total.find(dwarf::DW_AT_type));
    removeOutput(SO);
  }

  // A catch block keeps its locals.
  {
    namespace dwarf = llvm::dwarf;
    Configure Conf;
    auto Mod = loadFixture(Conf, "dwarf_basic_O0.wasm"sv);
    ASSERT_NE(Mod, nullptr);
    std::set<uint64_t> Renamed;
    ASSERT_GT(editAbbrevs(
                  *Mod,
                  [&](uint64_t Code, uint64_t Tag, uint64_t) {
                    return Tag == dwarf::DW_TAG_lexical_block &&
                           Renamed.insert(Code).second;
                  },
                  [](std::vector<Byte> &Bytes, size_t AttrAt, size_t) {
                    Bytes[AttrAt - 2] = dwarf::DW_TAG_catch_block;
                  }),
              0U);
    const auto SO = compileModuleToSO(Conf, *Mod, true,
                                      CompilerConfigure::OptimizationLevel::O0,
                                      tempOutput("catch-block"sv));
    ASSERT_FALSE(SO.empty());
    NativeDwarf D;
    ASSERT_TRUE(D.open(SO));
    auto N = findVariable(*D.Ctx, "sumList"sv, "N"sv);
    ASSERT_TRUE(N);
    EXPECT_TRUE(N.find(dwarf::DW_AT_location));
    removeOutput(SO);
  }

  // Constant locals keep their value.
  {
    auto SO = compileToSO(Configure{}, "dwarf_const_O2.wasm"sv, true,
                          CompilerConfigure::OptimizationLevel::O0);
    ASSERT_FALSE(SO.empty());
    NativeDwarf D;
    ASSERT_TRUE(D.open(SO));
    for (const auto &[Name, Value] : {std::pair{"Fixed"sv, INT64_C(42)},
                                      std::pair{"Negative"sv, INT64_C(-2)}}) {
      auto V = findVariable(*D.Ctx, "scale"sv, Name);
      ASSERT_TRUE(V) << Name;
      auto Constant = V.find(llvm::dwarf::DW_AT_const_value);
      ASSERT_TRUE(Constant) << Name;
      auto Signed = Constant->getAsSignedConstant();
      ASSERT_TRUE(Signed) << Name;
      EXPECT_EQ(*Signed, Value) << Name;
    }
    removeOutput(SO);

    Configure Conf;
    auto Mod = loadFixture(Conf, "dwarf_const_O2.wasm"sv);
    ASSERT_NE(Mod, nullptr);
    auto Data =
        compileToIR(Conf, *Mod, CompilerConfigure::OptimizationLevel::O0);
    ASSERT_TRUE(Data);
    auto &M = *llvm::unwrap(Data->extract().LLModule.unwrap());
    uint32_t Guarded = 0;
    for (const auto &F : M) {
      if (F.isDeclaration()) {
        continue;
      }
      const auto &Entry = F.getEntryBlock();
      const bool HasGuard = std::any_of(
          Entry.begin(), Entry.end(), [](const llvm::Instruction &I) {
            const auto *Call = llvm::dyn_cast<llvm::CallInst>(&I);
            const auto *Callee = Call ? Call->getCalledFunction() : nullptr;
            return Callee &&
                   Callee->getIntrinsicID() == llvm::Intrinsic::stacksave;
          });
      if (!HasGuard) {
        continue;
      }
      ++Guarded;
      for (const auto &I : Entry) {
        EXPECT_FALSE(llvm::isa<llvm::StoreInst>(I)) << F.getName().str();
      }
    }
    EXPECT_GT(Guarded, 0U);
#if LLVM_VERSION_MAJOR < 19
#else
    std::map<std::string, int64_t> Values;
    for (const auto &F : M) {
      for (const auto &I : llvm::instructions(F)) {
        for (const llvm::DbgVariableRecord &DVR :
             llvm::filterDbgVars(I.getDbgRecordRange())) {
          const auto Name = DVR.getVariable()->getName().str();
          if (Name != "Fixed" && Name != "Negative") {
            continue;
          }
          EXPECT_NE(DVR.getType(),
                    llvm::DbgVariableRecord::LocationType::Declare)
              << Name;
          EXPECT_EQ(&I, &F.getEntryBlock().front()) << Name;
          if (const auto *C =
                  llvm::dyn_cast<llvm::ConstantInt>(DVR.getValue(0))) {
            EXPECT_EQ(C->getBitWidth(), 64U) << Name;
            Values[Name] = C->getSExtValue();
          }
        }
      }
    }
    EXPECT_EQ(Values["Fixed"], 42);
    EXPECT_EQ(Values["Negative"], -2);
#endif
  }

  // A global at address zero keeps its location.
  {
    for (const auto &[Address, Live] :
         {std::pair{UINT32_C(0), true},
          std::pair{UINT32_C(0xFFFFFFFF), false}}) {
      Configure Conf;
      auto Mod = loadFixture(Conf, "dwarf_data_O0.wasm"sv);
      ASSERT_NE(Mod, nullptr);
      ASSERT_TRUE(setGlobalAddress(*Mod, "Only"sv, Address));
      auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
      ASSERT_NE(R, nullptr);
      EXPECT_EQ(R->hasGlobalVariables(), Live) << Address;
      const auto SO = compileModuleToSO(
          Conf, *Mod, true, CompilerConfigure::OptimizationLevel::O0,
          tempOutput(fmt::format("global-{}", Address)));
      ASSERT_FALSE(SO.empty());
      NativeDwarf D;
      ASSERT_TRUE(D.open(SO));
      auto Only = findVariable(*D.Ctx, ""sv, "Only"sv);
      EXPECT_EQ(Only && Only.find(llvm::dwarf::DW_AT_location), Live)
          << Address;
      removeOutput(SO);
    }
  }
}

TEST(DebugInfoAOTTest, StartScope) {
  // Test the variables with a later DW_AT_start_scope.
  //
  //   1.  A frame variable is optimized out.
  //   2.  A local static is optimized out.
  SKIP_IF_NATIVE_GETS_ONLY_LINES();

  // A frame variable is optimized out.
  {
    namespace dwarf = llvm::dwarf;
    Configure Conf;
    auto Mod = loadFixture(Conf, "dwarf_basic_O0.wasm"sv);
    ASSERT_NE(Mod, nullptr);
    uint64_t Code = 0;
    {
      auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
      ASSERT_NE(R, nullptr);
      auto Total = findVariable(R->getContext(), "sumList"sv, "Total"sv);
      ASSERT_TRUE(Total);
      ASSERT_TRUE(Total.find(dwarf::DW_AT_decl_line));
      Code = Total.getAbbreviationDeclarationPtr()->getCode();
    }
    ASSERT_GT(renameAbbrevAttribute(
                  *Mod, [Code](uint64_t C, uint64_t) { return C == Code; },
                  dwarf::DW_AT_decl_line, dwarf::DW_AT_start_scope),
              0U);
    {
      auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
      ASSERT_NE(R, nullptr);
      auto Total = findVariable(R->getContext(), "sumList"sv, "Total"sv);
      ASSERT_TRUE(Total);
      const auto Start =
          LLVM::DebugInfo::startScopeRanges(Total.getParent(), Total);
      ASSERT_TRUE(Start && !Start->empty());
      auto Scope = Total.getParent().getAddressRanges();
      ASSERT_TRUE(static_cast<bool>(Scope))
          << llvm::toString(Scope.takeError());
      ASSERT_FALSE(Scope->empty());
      EXPECT_GT(Start->front().first, Scope->front().LowPC);
    }
    const auto SO = compileModuleToSO(Conf, *Mod, true,
                                      CompilerConfigure::OptimizationLevel::O0,
                                      tempOutput("start-scope"sv));
    ASSERT_FALSE(SO.empty());
    NativeDwarf D;
    ASSERT_TRUE(D.open(SO));
    auto Total = findVariable(*D.Ctx, "sumList"sv, "Total"sv);
    ASSERT_TRUE(Total);
    EXPECT_FALSE(Total.find(dwarf::DW_AT_location));
    removeOutput(SO);
  }

  // A local static is optimized out.
  {
    namespace dwarf = llvm::dwarf;
    Configure Conf;
    uint64_t Start = 0;
    {
      auto Mod = moduleWithDwarf(
          Conf, writeDwarfUnit(
                    4, TestDie{dwarf::DW_TAG_compile_unit,
                               {strAttr(dwarf::DW_AT_producer, "clang")}}));
      ASSERT_NE(Mod, nullptr);
      auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
      ASSERT_NE(R, nullptr);
      Start = R->toAddress(
          Mod->getCodeSection().getContent().front().getSegOffset());
    }
    for (const bool Later : {false, true}) {
      std::vector<TestDie::Attribute> Attributes = {
          strAttr(dwarf::DW_AT_name, "Calls"),
          refAttr(dwarf::DW_AT_type, 1),
          {dwarf::DW_AT_location,
           dwarf::DW_FORM_exprloc,
           0,
           {dwarf::DW_OP_addr, 0x00, 0x04, 0x00, 0x00}}};
      if (Later) {
        Attributes.push_back(
            {dwarf::DW_AT_start_scope, dwarf::DW_FORM_data1, 1});
      }
      TestDie Unit{
          dwarf::DW_TAG_compile_unit,
          {strAttr(dwarf::DW_AT_producer, "clang"),
           {dwarf::DW_AT_language, dwarf::DW_FORM_data2, dwarf::DW_LANG_C11}},
          {{dwarf::DW_TAG_base_type,
            {strAttr(dwarf::DW_AT_name, "int"),
             {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1,
              dwarf::DW_ATE_signed},
             {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
            {},
            1},
           {dwarf::DW_TAG_subprogram,
            {strAttr(dwarf::DW_AT_name, "count"),
             {dwarf::DW_AT_low_pc, dwarf::DW_FORM_addr, Start},
             {dwarf::DW_AT_high_pc, dwarf::DW_FORM_data4, 2}},
            {{dwarf::DW_TAG_variable, Attributes}}}}};
      auto Mod = moduleWithDwarf(Conf, writeDwarfUnit(4, Unit));
      ASSERT_NE(Mod, nullptr);
      const auto SO = compileModuleToSO(
          Conf, *Mod, true, CompilerConfigure::OptimizationLevel::O0,
          tempOutput(fmt::format("local-static-{}", Later)));
      ASSERT_FALSE(SO.empty());
      NativeDwarf D;
      ASSERT_TRUE(D.open(SO));
      auto Calls = findVariable(*D.Ctx, "count"sv, "Calls"sv);
      ASSERT_TRUE(Calls) << Later;
      EXPECT_NE(static_cast<bool>(Calls.find(dwarf::DW_AT_location)), Later);
      removeOutput(SO);
    }
  }
}

TEST(DebugInfoAOTTest, SubprogramDeclaration) {
  // Test the declarations of subprograms.
  //
  //   1.  C++ functions keep their scopes.
  //   2.  The out-of-line copy of an inlined function keeps its types.
  //   3.  A method with a local return type is emitted once.
  SKIP_IF_NATIVE_GETS_ONLY_LINES();

  // C++ functions keep their scopes.
  {
    namespace dwarf = llvm::dwarf;
    auto SO = compileToSO(Configure{}, "dwarf_scopes_O0.wasm"sv, true,
                          CompilerConfigure::OptimizationLevel::O0);
    ASSERT_FALSE(SO.empty());
    NativeDwarf D;
    ASSERT_TRUE(D.open(SO));
    auto NameOf = [](llvm::DWARFDie Die) {
      const char *N = Die ? Die.getName(llvm::DINameKind::ShortName) : nullptr;
      return std::string(N ? N : "");
    };
    std::set<std::string> RunScopes;
    bool MethodInClass = false;
    bool ScopedEnum = false;
    bool ThisIsPlain = false;
    for (const auto &CU : D.Ctx->compile_units()) {
      for (const auto &Entry : CU->dies()) {
        llvm::DWARFDie Die(CU.get(), &Entry);
        const auto Name = NameOf(Die);
        const auto Parent = Die.getParent();
        if (Die.getTag() == dwarf::DW_TAG_subprogram && Name == "run" &&
            Parent.getTag() == dwarf::DW_TAG_namespace) {
          RunScopes.insert(NameOf(Parent));
        }
        if (Die.getTag() == dwarf::DW_TAG_subprogram && Name == "add" &&
            Parent.getTag() == dwarf::DW_TAG_structure_type &&
            NameOf(Parent) == "Counter") {
          MethodInClass = true;
        }
        if (Die.getTag() == dwarf::DW_TAG_enumeration_type && Name == "Color") {
          ScopedEnum = dwarf::toUnsigned(Die.find(dwarf::DW_AT_enum_class), 0);
        }
        if (Die.getTag() == dwarf::DW_TAG_subprogram && Name == "add" &&
            Die.find(dwarf::DW_AT_low_pc)) {
          const auto This = Die.getFirstChild();
          ThisIsPlain =
              !Die.find(dwarf::DW_AT_object_pointer) &&
              NameOf(This) == "__this" &&
              dwarf::toUnsigned(This.find(dwarf::DW_AT_artificial), 0);
        }
      }
    }
    EXPECT_EQ(RunScopes, (std::set<std::string>{"a", "b"}));
    EXPECT_TRUE(MethodInClass);
    EXPECT_TRUE(ScopedEnum);
    EXPECT_TRUE(ThisIsPlain);
    removeOutput(SO);
  }

  // The out-of-line copy of an inlined function keeps its types.
  {
    auto SO = compileToSO(Configure{}, "dwarf_inline_O2.wasm"sv, true,
                          CompilerConfigure::OptimizationLevel::O0);
    ASSERT_FALSE(SO.empty());
    NativeDwarf D;
    ASSERT_TRUE(D.open(SO));
    auto TypeName = [](llvm::DWARFDie Die) -> std::string_view {
      while (Die) {
        if (auto T =
                Die.getAttributeValueAsReferencedDie(llvm::dwarf::DW_AT_type)) {
          const char *Name = T.getName(llvm::DINameKind::ShortName);
          return Name ? Name : ""sv;
        }
        Die = Die.getAttributeValueAsReferencedDie(
            llvm::dwarf::DW_AT_abstract_origin);
      }
      return {};
    };
    uint32_t Checked = 0;
    for (const auto &CU : D.Ctx->compile_units()) {
      for (const auto &Entry : CU->dies()) {
        llvm::DWARFDie Die(CU.get(), &Entry);
        if (Die.getTag() != llvm::dwarf::DW_TAG_subprogram ||
            !Die.find(llvm::dwarf::DW_AT_low_pc) ||
            !Die.getName(llvm::DINameKind::ShortName) ||
            "half"sv != Die.getName(llvm::DINameKind::ShortName)) {
          continue;
        }
        EXPECT_EQ(TypeName(Die), "int"sv);
        for (auto C : Die.children()) {
          if (C.getTag() == llvm::dwarf::DW_TAG_formal_parameter) {
            EXPECT_EQ(TypeName(C), "int"sv);
            ++Checked;
          }
        }
      }
    }
    EXPECT_EQ(Checked, 1U);
    removeOutput(SO);
  }

  // A method with a local return type is emitted once.
  {
    namespace dwarf = llvm::dwarf;
    Configure Conf;
    uint64_t Start = 0;
    {
      auto Mod = moduleWithDwarf(
          Conf, writeDwarfUnit(
                    4, TestDie{dwarf::DW_TAG_compile_unit,
                               {strAttr(dwarf::DW_AT_producer, "clang")}}));
      ASSERT_NE(Mod, nullptr);
      auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
      ASSERT_NE(R, nullptr);
      Start = R->toAddress(
          Mod->getCodeSection().getContent().front().getSegOffset());
    }
    for (const std::string_view Returned :
         {"Local"sv, "__wasm_ptr<Local>"sv, "Nested"sv}) {
      const uint32_t ReturnId = Returned == "Local"sv    ? 3
                                : Returned == "Nested"sv ? 6
                                                         : 4;
      TestDie Unit{
          dwarf::DW_TAG_compile_unit,
          {strAttr(dwarf::DW_AT_producer, "clang"),
           {dwarf::DW_AT_language, dwarf::DW_FORM_data2,
            dwarf::DW_LANG_C_plus_plus_14}},
          {{dwarf::DW_TAG_pointer_type, {refAttr(dwarf::DW_AT_type, 3)}, {}, 4},
           {dwarf::DW_TAG_structure_type,
            {strAttr(dwarf::DW_AT_name, "Outer"),
             {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
            {{dwarf::DW_TAG_member,
              {strAttr(dwarf::DW_AT_name, "Field"),
               refAttr(dwarf::DW_AT_type, 3),
               {dwarf::DW_AT_data_member_location, dwarf::DW_FORM_data1, 0}}},
             {dwarf::DW_TAG_structure_type,
              {strAttr(dwarf::DW_AT_name, "Nested"),
               {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 1}},
              {},
              6}},
            5},
           {dwarf::DW_TAG_structure_type,
            {strAttr(dwarf::DW_AT_name, "Box"),
             {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 1}},
            {{dwarf::DW_TAG_subprogram,
              {strAttr(dwarf::DW_AT_name, "make"),
               refAttr(dwarf::DW_AT_type, ReturnId),
               {dwarf::DW_AT_declaration, dwarf::DW_FORM_flag_present},
               {dwarf::DW_AT_external, dwarf::DW_FORM_flag_present}},
              {},
              2}},
            1},
           {dwarf::DW_TAG_subprogram,
            {refAttr(dwarf::DW_AT_specification, 2),
             {dwarf::DW_AT_low_pc, dwarf::DW_FORM_addr, Start},
             {dwarf::DW_AT_high_pc, dwarf::DW_FORM_data4, 2}},
            {{dwarf::DW_TAG_structure_type,
              {strAttr(dwarf::DW_AT_name, "Local"),
               {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
              {},
              3}}}}};
      auto Mod = moduleWithDwarf(Conf, writeDwarfUnit(4, Unit));
      ASSERT_NE(Mod, nullptr);
      const auto SO = compileModuleToSO(
          Conf, *Mod, true, CompilerConfigure::OptimizationLevel::O0,
          tempOutput(fmt::format("local-return-{}", ReturnId)));
      ASSERT_FALSE(SO.empty());
      NativeDwarf D;
      ASSERT_TRUE(D.open(SO));
      auto TypeOf = [](llvm::DWARFDie Die, dwarf::Attribute Attr) {
        auto Value = Die.findRecursively({Attr});
        return Value ? Die.getAttributeValueAsReferencedDie(*Value)
                     : llvm::DWARFDie();
      };
      llvm::DWARFDie Declaration;
      llvm::DWARFDie Definition;
      uint32_t Declarations = 0;
      uint32_t Definitions = 0;
      for (const auto &CU : D.Ctx->compile_units()) {
        for (const auto &Entry : CU->dies()) {
          llvm::DWARFDie Die(CU.get(), &Entry);
          if (Die.getTag() != dwarf::DW_TAG_subprogram) {
            continue;
          }
          const char *Name = Die.getName(llvm::DINameKind::ShortName);
          if (Name && Name != "make"sv) {
            continue;
          }
          if (Die.find(dwarf::DW_AT_declaration)) {
            ++Declarations;
            Declaration = Die;
          } else {
            ++Definitions;
            Definition = Die;
          }
        }
      }
#if LLVM_VERSION_MAJOR < 11
      EXPECT_EQ(Declarations, 0U) << Returned;
#else
      EXPECT_EQ(Declarations, 1U) << Returned;
#endif
      ASSERT_EQ(Definitions, 1U) << Returned;
      EXPECT_TRUE(Definition.find(dwarf::DW_AT_low_pc)) << Returned;
      const char *Name = Definition.getName(llvm::DINameKind::ShortName);
      EXPECT_STREQ(Name, "make") << Returned;
      const char *Type = TypeOf(Definition, dwarf::DW_AT_type)
                             .getName(llvm::DINameKind::ShortName);
      ASSERT_NE(Type, nullptr) << Returned;
      EXPECT_EQ(std::string_view(Type), Returned) << Returned;
#if LLVM_VERSION_MAJOR < 11
#else
      ASSERT_TRUE(Declaration) << Returned;
      EXPECT_EQ(Declaration.getParent().getTag(), dwarf::DW_TAG_structure_type);
      EXPECT_EQ(TypeOf(Definition, dwarf::DW_AT_specification), Declaration)
          << Returned;
      const char *Declared = TypeOf(Declaration, dwarf::DW_AT_type)
                                 .getName(llvm::DINameKind::ShortName);
      ASSERT_NE(Declared, nullptr) << Returned;
#if LLVM_VERSION_MAJOR < 22
      EXPECT_STREQ(Declared, "auto") << Returned;
#else
      EXPECT_EQ(std::string_view(Declared), Returned) << Returned;
#endif
#endif
      auto Local = findType(*D.Ctx, dwarf::DW_TAG_structure_type, "Local"sv);
      ASSERT_TRUE(Local) << Returned;
      EXPECT_EQ(Local.getParent(), Definition) << Returned;
      removeOutput(SO);
    }
  }
}

TEST(DebugInfoAOTTest, LocationListKeepsConstants) {
  SKIP_IF_NATIVE_GETS_ONLY_LINES();
#if LLVM_VERSION_MAJOR < 10
  GTEST_SKIP() << "LLVM 9 has no DWARFDie::getLocations";
#else
  auto SO = compileToSO(Configure{}, "dwarf_const_O2.wasm"sv, true,
                        CompilerConfigure::OptimizationLevel::O0);
  ASSERT_FALSE(SO.empty());
  NativeDwarf D;
  ASSERT_TRUE(D.open(SO));
  auto Step = findVariable(*D.Ctx, "steps"sv, "Step"sv);
  ASSERT_TRUE(Step);
  auto Locations = Step.getLocations(llvm::dwarf::DW_AT_location);
  ASSERT_TRUE(static_cast<bool>(Locations));
  std::vector<std::tuple<uint64_t, uint64_t, uint64_t>> Entries;
  for (const auto &L : *Locations) {
    ASSERT_TRUE(L.Range);
    EXPECT_LT(L.Range->LowPC, L.Range->HighPC);
    const auto Value = constantOf(L.Expr);
    ASSERT_TRUE(Value) << std::hex << L.Range->LowPC;
    Entries.emplace_back(L.Range->LowPC, L.Range->HighPC, *Value);
  }
  std::sort(Entries.begin(), Entries.end());
  for (size_t N = 1; N < Entries.size(); ++N) {
    EXPECT_LE(std::get<1>(Entries[N - 1]), std::get<0>(Entries[N]))
        << std::hex << std::get<0>(Entries[N]);
  }
  auto ValueAt = [&](uint64_t Address) -> std::optional<uint64_t> {
    for (const auto &[Low, High, Value] : Entries) {
      if (Low <= Address && Address < High) {
        return Value;
      }
    }
    return std::nullopt;
  };
  for (const auto &[Marker, Value] : {std::pair{"STEP_ONE"sv, UINT64_C(1)},
                                      std::pair{"STEP_TWO"sv, UINT64_C(2)},
                                      std::pair{"STEP_THREE"sv, UINT64_C(3)}}) {
    const auto Rows = lineAddresses(D, markerLine(Marker, "dwarf_const.c"sv));
    ASSERT_FALSE(Rows.empty()) << Marker;
    for (const auto Address : Rows) {
      EXPECT_EQ(ValueAt(Address), std::optional<uint64_t>(Value))
          << Marker << " " << std::hex << Address;
    }
  }
  removeOutput(SO);
#endif
}

TestDie variableAt(std::string_view Name, std::vector<uint8_t> Location) {
  namespace dwarf = llvm::dwarf;
  return {dwarf::DW_TAG_variable,
          {strAttr(dwarf::DW_AT_name, Name),
           refAttr(dwarf::DW_AT_type, 1),
           {dwarf::DW_AT_location, dwarf::DW_FORM_exprloc, 0,
            std::move(Location)}}};
}

/// The start and end offsets in the code section, with the size field.
std::pair<uint32_t, uint32_t> functionRange(const AST::Module &Mod,
                                            size_t Function) {
  const auto &Code = Mod.getCodeSection();
  const auto Bodies = Code.getContent();
  const auto &Body = Bodies[Function];
  const auto Base = Code.getContentOffset();
  return {
      static_cast<uint32_t>(Body.getSegOffset() - Base),
      static_cast<uint32_t>(Body.getBodyOffset() + Body.getSegSize() - Base)};
}

TestDwarf dwarfOfFunction(const AST::Module &Mod, size_t Function,
                          std::vector<TestDie> Variables,
                          uint16_t Version = 4) {
  namespace dwarf = llvm::dwarf;
  const auto [Start, End] = functionRange(Mod, Function);
  return writeDwarfUnit(
      Version,
      TestDie{
          dwarf::DW_TAG_compile_unit,
          {strAttr(dwarf::DW_AT_producer, "clang"),
           {dwarf::DW_AT_language, dwarf::DW_FORM_data2, dwarf::DW_LANG_C11}},
          {{dwarf::DW_TAG_base_type,
            {strAttr(dwarf::DW_AT_name, "int"),
             {dwarf::DW_AT_encoding, dwarf::DW_FORM_data1,
              dwarf::DW_ATE_signed},
             {dwarf::DW_AT_byte_size, dwarf::DW_FORM_data1, 4}},
            {},
            1},
           {dwarf::DW_TAG_subprogram,
            {strAttr(dwarf::DW_AT_name, "traced"),
             {dwarf::DW_AT_low_pc, dwarf::DW_FORM_addr, Start},
             {dwarf::DW_AT_high_pc, dwarf::DW_FORM_data4, End - Start},
             {dwarf::DW_AT_frame_base,
              dwarf::DW_FORM_exprloc,
              0,
              {0xed, 0x03, 0, 0, 0, 0, dwarf::DW_OP_stack_value}}},
            std::move(Variables)}}});
}

struct VariableRecord {
  std::string Name;
  bool Declare;
  const llvm::Value *Value;
  const llvm::DIExpression *Expression;
};

std::vector<VariableRecord> variableRecords(const llvm::Module &M) {
  std::vector<VariableRecord> Result;
  for (const auto &F : M) {
    for (const auto &I : llvm::instructions(F)) {
#if LLVM_VERSION_MAJOR < 19
      if (const auto *D = llvm::dyn_cast<llvm::DbgDeclareInst>(&I)) {
        Result.push_back({D->getVariable()->getName().str(), true,
                          D->getAddress(), D->getExpression()});
      } else if (const auto *V = llvm::dyn_cast<llvm::DbgValueInst>(&I)) {
        Result.push_back({V->getVariable()->getName().str(), false,
                          V->getValue(), V->getExpression()});
      }
#else
      for (const llvm::DbgVariableRecord &DVR :
           llvm::filterDbgVars(I.getDbgRecordRange())) {
        Result.push_back(
            {DVR.getVariable()->getName().str(),
             DVR.getType() == llvm::DbgVariableRecord::LocationType::Declare,
             DVR.getVariableLocationOp(0), DVR.getExpression()});
      }
#endif
    }
  }
  return Result;
}

/// For each store to the slot of a declared variable, the last constant that
/// the function stored before it, or 0.
std::map<std::string, std::vector<uint64_t>>
slotStores(const llvm::Module &M, const std::vector<VariableRecord> &Records) {
  std::map<const llvm::Value *, std::vector<std::string>> Slots;
  for (const auto &R : Records) {
    if (R.Declare) {
      Slots[R.Value].push_back(R.Name);
    }
  }
  std::map<std::string, std::vector<uint64_t>> Result;
  for (const auto &F : M) {
    uint64_t Last = 0;
    for (const auto &I : llvm::instructions(F)) {
      const auto *Store = llvm::dyn_cast<llvm::StoreInst>(&I);
      if (!Store) {
        continue;
      }
      if (const auto *Constant =
              llvm::dyn_cast<llvm::ConstantInt>(Store->getValueOperand())) {
        Last = Constant->getZExtValue();
      }
      if (const auto Slot = Slots.find(Store->getPointerOperand());
          Slot != Slots.end()) {
        for (const auto &Name : Slot->second) {
          Result[Name].push_back(Last);
        }
      }
    }
  }
  return Result;
}

TEST(DebugInfoAOTTest, WasmLocation) {
  // Test the variables in wasm globals and locals.
  //
  //   1.  Variables use wasm globals and locals.
  //   2.  A write to an imported global updates its aliases.
  SKIP_IF_NATIVE_GETS_ONLY_LINES();

  // Variables use wasm globals and locals.
  {
    namespace dwarf = llvm::dwarf;
    Configure Conf;
    auto Mod = loadFixture(Conf, "dwarf_basic_nodebug.wasm"sv);
    ASSERT_NE(Mod, nullptr);
    addDwarf(*Mod, dwarfOfFunction(
                       *Mod, 1,
                       {variableAt("InGlobal", {0xed, 3, 0, 0, 0, 0,
                                                dwarf::DW_OP_stack_value}),
                        variableAt("AtGlobal", {0xed, 3, 0, 0, 0, 0}),
                        variableAt("AtLocal", {0xed, 0, 0}),
                        variableAt("BelowFrame", {dwarf::DW_OP_fbreg, 0x7c}),
                        variableAt("NoGlobal", {0xed, 3, 9, 0, 0, 0,
                                                dwarf::DW_OP_stack_value}),
                        variableAt("NoLocal", {0xed, 0, 9})}));
    const auto SO = compileModuleToSO(Conf, *Mod, true,
                                      CompilerConfigure::OptimizationLevel::O0,
                                      tempOutput("wasm-globals"sv));
    ASSERT_FALSE(SO.empty());
    NativeDwarf D;
    ASSERT_TRUE(D.open(SO));
    for (const auto &[Name, Live] :
         {std::pair{"InGlobal"sv, true}, std::pair{"AtGlobal"sv, true},
          std::pair{"AtLocal"sv, true}, std::pair{"BelowFrame"sv, true},
          std::pair{"NoGlobal"sv, false}, std::pair{"NoLocal"sv, false}}) {
      auto V = findVariable(*D.Ctx, "traced"sv, Name);
      ASSERT_TRUE(V) << Name;
      EXPECT_EQ(static_cast<bool>(V.find(dwarf::DW_AT_location)), Live) << Name;
    }
    removeOutput(SO);
    auto Data =
        compileToIR(Conf, *Mod, CompilerConfigure::OptimizationLevel::O0);
    ASSERT_TRUE(Data);
    const auto &M = *llvm::unwrap(Data->extract().LLModule.unwrap());
    const auto Records = variableRecords(M);
    auto Stores = slotStores(M, Records);
    EXPECT_EQ(Stores["InGlobal"].size(), 1U);
    EXPECT_GT(Stores["AtGlobal"].size(), 2U);
    EXPECT_EQ(Stores["BelowFrame"], Stores["AtGlobal"]);
    std::vector<uint64_t> Operations;
    for (const auto &R : Records) {
      if (R.Name == "BelowFrame" && R.Declare) {
        Operations = R.Expression->getElements().vec();
      }
    }
    EXPECT_EQ(Operations,
              (std::vector<uint64_t>{dwarf::DW_OP_deref, dwarf::DW_OP_constu, 4,
                                     dwarf::DW_OP_minus}));
  }

  // A write to an imported global updates its aliases.
  {
    // (module
    //   (import "m" "a" (global (mut i32)))
    //   (import "m" "b" (global (mut i32)))
    //   (memory 1)
    //   (global (mut i32) (i32.const 0))
    //   (func
    //     (global.set 0 (i32.const 8))
    //     (global.set 2 (i32.const 16))))
    const std::array<uint8_t, 62> Wasm = {
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
        0x60, 0x00, 0x00, 0x02, 0x0f, 0x02, 0x01, 0x6d, 0x01, 0x61, 0x03,
        0x7f, 0x01, 0x01, 0x6d, 0x01, 0x62, 0x03, 0x7f, 0x01, 0x03, 0x02,
        0x01, 0x00, 0x05, 0x03, 0x01, 0x00, 0x01, 0x06, 0x06, 0x01, 0x7f,
        0x01, 0x41, 0x00, 0x0b, 0x0a, 0x0c, 0x01, 0x0a, 0x00, 0x41, 0x08,
        0x24, 0x00, 0x41, 0x10, 0x24, 0x02, 0x0b};
    Configure Conf;
    auto Mod = loadModule(Conf, Wasm);
    ASSERT_NE(Mod, nullptr);
    addDwarf(*Mod,
             dwarfOfFunction(*Mod, 0,
                             {variableAt("Written", {0xed, 3, 0, 0, 0, 0}),
                              variableAt("Alias", {0xed, 3, 1, 0, 0, 0}),
                              variableAt("Defined", {0xed, 3, 2, 0, 0, 0})}));
    auto Data =
        compileToIR(Conf, *Mod, CompilerConfigure::OptimizationLevel::O0);
    ASSERT_TRUE(Data);
    const auto &M = *llvm::unwrap(Data->extract().LLModule.unwrap());
    auto Stores = slotStores(M, variableRecords(M));
    EXPECT_EQ(Stores["Written"], (std::vector<uint64_t>{0, 8}));
    EXPECT_EQ(Stores["Alias"], (std::vector<uint64_t>{0, 8}));
    EXPECT_EQ(Stores["Defined"], (std::vector<uint64_t>{0, 16}));
  }
}

TEST(DebugInfoAOTTest, OgLiveness) {
  // Test the values that Og keeps alive.
  //
  //   1.  Variables keep their locations.
  //   2.  Fake uses are at the scope exits.
  //   3.  Float and vector locals stay alive.
  SKIP_IF_NATIVE_GETS_ONLY_LINES();

  // Variables keep their locations.
  {
    auto SO = compileToSO(Configure{}, "dwarf_basic_O0.wasm"sv, true,
                          CompilerConfigure::OptimizationLevel::Og);
    ASSERT_FALSE(SO.empty());
    NativeDwarf D;
    ASSERT_TRUE(D.open(SO));
    for (auto [Fn, Var] :
         {std::pair{"sumList"sv, "Head"sv}, std::pair{"sumList"sv, "Total"sv},
          std::pair{"sumList"sv, "N"sv},
          std::pair{"sumList"sv, "__wasm_memory"sv},
          std::pair{""sv, "Counter"sv}}) {
      auto V = findVariable(*D.Ctx, Fn, Var);
      ASSERT_TRUE(V) << Fn << "::" << Var;
      EXPECT_TRUE(V.find(llvm::dwarf::DW_AT_location)) << Fn << "::" << Var;
    }

    const auto Line = markerLine("BREAK_SUMLIST"sv);
    std::vector<uint64_t> Addresses;
    for (const auto &CU : D.Ctx->compile_units()) {
      if (auto *LT = D.Ctx->getLineTableForUnit(CU.get())) {
        for (const auto &Row : LT->Rows) {
          if (Row.Line == Line && !Row.EndSequence) {
            Addresses.push_back(Row.Address.Address);
          }
        }
      }
    }
    ASSERT_FALSE(Addresses.empty());
    auto Total = findVariable(*D.Ctx, "sumList"sv, "Total"sv);
    ASSERT_TRUE(Total);
    bool Covered = false;
#if LLVM_VERSION_MAJOR < 10
    auto Attr = Total.find(llvm::dwarf::DW_AT_location);
    ASSERT_TRUE(Attr);
    if (Attr->getAsBlock()) {
      Covered = true;
    } else if (auto Offset = Attr->getAsSectionOffset()) {
      const auto *List = D.Ctx->getDebugLoc()->getLocationListAtOffset(*Offset);
      ASSERT_NE(List, nullptr);
      const auto Base = Total.getDwarfUnit()->getBaseAddress();
      const uint64_t BaseAddress = Base ? Base->Address : 0;
      for (const auto &E : List->Entries) {
        for (const auto Address : Addresses) {
          Covered |=
              BaseAddress + E.Begin <= Address && Address < BaseAddress + E.End;
        }
      }
    }
#else
    auto Locations = Total.getLocations(llvm::dwarf::DW_AT_location);
    ASSERT_TRUE(static_cast<bool>(Locations));
    for (const auto &Loc : *Locations) {
      for (const auto Address : Addresses) {
        Covered |= !Loc.Range ||
                   (Loc.Range->LowPC <= Address && Address < Loc.Range->HighPC);
      }
    }
#endif
    EXPECT_TRUE(Covered);
    removeOutput(SO);
  }

  // Fake uses are at the scope exits.
  {
    Configure Conf;
    auto Mod = loadFixture(Conf, "dwarf_scope_Og.wasm"sv);
    ASSERT_NE(Mod, nullptr);
    auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
    ASSERT_NE(R, nullptr);
    auto Step = findVariable(R->getContext(), "scoped"sv, "Step"sv);
    ASSERT_TRUE(Step);
    auto Ranges = Step.getParent().getAddressRanges();
    ASSERT_TRUE(static_cast<bool>(Ranges));
    ASSERT_EQ(Ranges->size(), 1U);
    const auto Low = Ranges->front().LowPC;
    const auto High = Ranges->front().HighPC;
    const auto &Seg = Mod->getCodeSection().getContent()[1];

    llvm::LLVMContext Ctx;
    llvm::Module M("t", Ctx);
    auto DI = LLVM::DebugInfo::ModuleDebugInfo::create(
        *Mod, llvm::wrap(&M), LLVM::DebugInfo::ModuleDebugInfo::Part::All);
    ASSERT_NE(DI, nullptr);
    auto *I32 = llvm::Type::getInt32Ty(Ctx);
    auto *Fn = llvm::Function::Create(llvm::FunctionType::get(I32, {}, false),
                                      llvm::Function::ExternalLinkage, "f", M);
    auto FI = DI->beginFunction(1, 1, llvm::wrap(Fn), true);
    ASSERT_NE(FI, nullptr);
    auto *Entry = llvm::BasicBlock::Create(Ctx, "entry", Fn);
    llvm::IRBuilder<> B(Entry);
    std::vector<LLVMValueRef> Locals;
    for (uint32_t I = 0; I < 5; ++I) {
      Locals.push_back(llvm::wrap(B.CreateAlloca(I32)));
    }
    auto *Mark = B.CreateAlloca(I32);
    FI->bindFrame(Locals, nullptr, {}, false);
    auto *Body = llvm::BasicBlock::Create(Ctx, "body", Fn);
    B.CreateBr(Body);
    B.SetInsertPoint(Body);
    llvm::Instruction *EarlyRet = nullptr;
    llvm::Instruction *EndMark = nullptr;
    for (const auto &Instr : Seg.getExpr().getInstrs()) {
      FI->setLocation(llvm::wrap(&B), Instr.getOffset());
      const auto Addr = R->toAddress(Instr.getOffset());
      auto *Store = B.CreateStore(B.getInt32(Instr.getOffset()), Mark, true);
      if (!EndMark && Addr >= High) {
        EndMark = Store;
      }
      if (!EarlyRet && Low <= Addr && Addr < High) {
        auto *Early = llvm::BasicBlock::Create(Ctx, "early", Fn);
        auto *Next = llvm::BasicBlock::Create(Ctx, "next", Fn);
        B.CreateCondBr(B.CreateLoad(B.getInt1Ty(), Mark), Early, Next);
        B.SetInsertPoint(Early);
        EarlyRet = B.CreateRet(B.getInt32(0));
        B.SetInsertPoint(Next);
      }
    }
    auto *FinalRet = B.CreateRet(B.getInt32(0));
    ASSERT_NE(EarlyRet, nullptr);
    ASSERT_NE(EndMark, nullptr);
    FI->finish(llvm::wrap(Entry));
    DI->finalize();
    EXPECT_FALSE(llvm::verifyModule(M, &llvm::errs()));

    std::vector<std::pair<const llvm::Instruction *, LLVMValueRef>> Uses;
    for (const auto &I : llvm::instructions(*Fn)) {
      const auto *Op = fakeUseOperand(I);
      if (!Op) {
        continue;
      }
      EXPECT_FALSE(I.getDebugLoc());
      const auto *Next = I.getNextNode();
      while (llvm::isa<llvm::LoadInst>(Next) ||
             llvm::isa<llvm::IntrinsicInst>(Next) || fakeUseOperand(*Next)) {
        Next = Next->getNextNode();
      }
      const auto *Load = llvm::cast<llvm::LoadInst>(Op);
      Uses.emplace_back(Next, llvm::wrap(Load->getPointerOperand()));
    }
    auto Has = [&](const llvm::Instruction *At, uint32_t Local) {
      return std::count(Uses.begin(), Uses.end(), std::pair{At, Locals[Local]});
    };
    EXPECT_EQ(Has(EndMark, 2), 1);
    EXPECT_EQ(Has(EndMark, 0), 0);
    EXPECT_EQ(Has(EarlyRet, 2), 1);
    EXPECT_EQ(Has(EarlyRet, 0), 1);
    EXPECT_EQ(Has(FinalRet, 0), 1);
    EXPECT_EQ(Has(FinalRet, 2), 0);
    EXPECT_EQ(Uses.size(), 4U);
  }

  // Float and vector locals stay alive.
  {
    namespace dwarf = llvm::dwarf;
    // (module
    //   (memory 1)
    //   (func (param i32 f32 f64 v128)
    //     (nop)))
    const std::array<uint8_t, 34> Wasm = {
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x01, 0x60,
        0x04, 0x7f, 0x7d, 0x7c, 0x7b, 0x00, 0x03, 0x02, 0x01, 0x00, 0x05, 0x03,
        0x01, 0x00, 0x01, 0x0a, 0x05, 0x01, 0x03, 0x00, 0x01, 0x0b};
    Configure Conf;
    auto Mod = loadModule(Conf, Wasm);
    ASSERT_NE(Mod, nullptr);
    std::vector<TestDie> Variables;
    for (const auto &[Name, Index] :
         {std::pair{"Int"sv, 0}, std::pair{"Float"sv, 1},
          std::pair{"Double"sv, 2}, std::pair{"Vector"sv, 3}}) {
      Variables.push_back(
          variableAt(Name, {0xed, 0, static_cast<uint8_t>(Index),
                            dwarf::DW_OP_stack_value}));
    }
    addDwarf(*Mod, dwarfOfFunction(*Mod, 0, Variables));
    auto Data =
        compileToIR(Conf, *Mod, CompilerConfigure::OptimizationLevel::Og);
    ASSERT_TRUE(Data);
    uint32_t Uses = 0;
    for (const auto &F : *llvm::unwrap(Data->extract().LLModule.unwrap())) {
      for (const auto &I : llvm::instructions(F)) {
        Uses += fakeUseOperand(I) != nullptr;
      }
    }
    EXPECT_EQ(Uses, 4U);
    const auto SO = compileModuleToSO(Conf, *Mod, true,
                                      CompilerConfigure::OptimizationLevel::Og,
                                      tempOutput("og-types"sv));
    EXPECT_FALSE(SO.empty());
    removeOutput(SO);
  }
}

TEST(DebugInfoAOTTest, LocalWriteUpdatesVariable) {
  SKIP_IF_NATIVE_GETS_ONLY_LINES();
#if LLVM_VERSION_MAJOR < 12
  GTEST_SKIP() << "the test writes a DWARF 5 location list";
#else
  namespace dwarf = llvm::dwarf;
  // (module
  //   (memory 1)
  //   (func (param i32 i32)
  //     (local.set 0 (i32.const 7))
  //     (local.set 1 (i32.const 9))))
  const std::array<uint8_t, 39> Wasm = {
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06,
      0x01, 0x60, 0x02, 0x7f, 0x7f, 0x00, 0x03, 0x02, 0x01, 0x00,
      0x05, 0x03, 0x01, 0x00, 0x01, 0x0a, 0x0c, 0x01, 0x0a, 0x00,
      0x41, 0x07, 0x21, 0x00, 0x41, 0x09, 0x21, 0x01, 0x0b};
  Configure Conf;
  auto Mod = loadModule(Conf, Wasm);
  ASSERT_NE(Mod, nullptr);
  std::vector<uint8_t> LocLists = {0, 0, 0, 0, 5, 0, 4, 0, 0, 0, 0, 0};
  LocLists.push_back(dwarf::DW_LLE_start_end);
  const auto [Start, End] = functionRange(*Mod, 0);
  for (const uint32_t Address : {Start, End}) {
    for (uint32_t I = 0; I < 4; ++I) {
      LocLists.push_back(static_cast<uint8_t>(Address >> (I * 8)));
    }
  }
  LocLists.insert(LocLists.end(), {4, 0xed, 0, 0, dwarf::DW_OP_stack_value,
                                   dwarf::DW_LLE_end_of_list});
  LocLists[0] = static_cast<uint8_t>(LocLists.size() - 4);
  auto Variable = variableAt("N", {});
  Variable.Attributes.back() = {dwarf::DW_AT_location,
                                dwarf::DW_FORM_sec_offset, 12};
  addDwarf(*Mod, dwarfOfFunction(*Mod, 0, {Variable}, 5),
           {{".debug_loclists", LocLists}});
  auto Data = compileToIR(Conf, *Mod, CompilerConfigure::OptimizationLevel::O1);
  ASSERT_TRUE(Data);
  std::vector<uint64_t> Values;
  for (const auto &[Name, Declare, Value, Expression] :
       variableRecords(*llvm::unwrap(Data->extract().LLModule.unwrap()))) {
    const auto *Constant = llvm::dyn_cast_or_null<llvm::ConstantInt>(Value);
    if (Name == "N" && !Declare && Constant) {
      Values.push_back(Constant->getZExtValue());
    }
  }
  EXPECT_EQ(Values, std::vector<uint64_t>{7});
#endif
}

TEST(DebugInfoAOTTest, DebugSlotsKeepStackCheck) {
  SKIP_IF_NATIVE_GETS_ONLY_LINES();
  auto HasStackCheck = [](bool Debug) -> std::optional<bool> {
    Configure Conf;
    Conf.getCompilerConfigure().setOptimizationLevel(
        CompilerConfigure::OptimizationLevel::O0);
    Conf.getCompilerConfigure().setDebugInfo(Debug);
    Conf.getCompilerConfigure().setOutputFormat(
        CompilerConfigure::OutputFormat::Native);
    auto Mod = loadFixture(Conf, "dwarf_basic_O0.wasm"sv);
    if (!Mod) {
      return std::nullopt;
    }
    LLVM::Compiler Compiler(Conf);
    auto Data = Compiler.compile(*Mod, LLVM::Compiler::Consumer::CodeGen);
    if (!Data) {
      return std::nullopt;
    }
    auto *M = llvm::unwrap(Data->extract().LLModule.unwrap());
    auto R = LLVM::DebugInfo::DwarfReader::create(*Mod);
    if (!R) {
      return std::nullopt;
    }
    const auto &Imports = Mod->getImportSection().getContent();
    const auto Imported = static_cast<uint32_t>(std::count_if(
        Imports.begin(), Imports.end(), [](const AST::ImportDesc &D) {
          return D.getExternalType() == ExternalType::Function;
        }));
    for (uint32_t I = 0; I < Mod->getCodeSection().getContent().size(); ++I) {
      if (R->getFunctionName(I + Imported) != "sumList") {
        continue;
      }
      const auto *Fn = M->getFunction("f" + std::to_string(I + Imported));
      if (!Fn) {
        return std::nullopt;
      }
      for (const auto &B : *Fn) {
        for (const auto &Instr : B) {
          const auto *Call = llvm::dyn_cast<llvm::CallInst>(&Instr);
          const auto *Callee = Call ? Call->getCalledFunction() : nullptr;
          if (Callee && Callee->getName().substr(0, 14) == "llvm.stacksave") {
            return true;
          }
        }
      }
      return false;
    }
    return std::nullopt;
  };
  const auto Plain = HasStackCheck(false);
  const auto Debug = HasStackCheck(true);
  ASSERT_TRUE(Plain);
  ASSERT_TRUE(Debug);
  EXPECT_FALSE(*Plain);
  EXPECT_TRUE(*Debug);
}

TEST(DebugInfoAOTTest, UnitWithoutLineTableKeepsNamesAndTypes) {
  SKIP_IF_NATIVE_GETS_ONLY_LINES();
  Configure Conf;
  auto Mod = loadFixture(Conf, "dwarf_basic_O0.wasm"sv);
  ASSERT_NE(Mod, nullptr);
  auto &Customs = Mod->getCustomSections();
  Customs.erase(std::remove_if(Customs.begin(), Customs.end(),
                               [](const AST::CustomSection &C) {
                                 return C.getName() == ".debug_line"sv;
                               }),
                Customs.end());
  const auto SO = compileModuleToSO(
      Conf, *Mod, true, CompilerConfigure::OptimizationLevel::O0,
      tempOutput("nolines"sv), readHexFixture("dwarf_basic_O0.wasm"sv));
  ASSERT_FALSE(SO.empty());
  NativeDwarf D;
  ASSERT_TRUE(D.open(SO));
  auto Head = findVariable(*D.Ctx, "sumList"sv, "Head"sv);
  ASSERT_TRUE(Head);
  auto Type = Head.getAttributeValueAsReferencedDie(llvm::dwarf::DW_AT_type);
  ASSERT_TRUE(Type);
  const char *TypeName = Type.getName(llvm::DINameKind::ShortName);
  EXPECT_STREQ(TypeName ? TypeName : "", "__wasm_ptr<Node>");
  removeOutput(SO);
}

#if LLVM_VERSION_MAJOR < 18
#else
/// Joins the first wasm local range with the next entry.
bool widenFirstLocalRange(AST::Module &Mod, std::string_view Fn,
                          std::string_view Var) {
  uint64_t ListOffset = 0;
  {
    auto R = LLVM::DebugInfo::DwarfReader::create(Mod);
    if (!R) {
      return false;
    }
    auto Die = findVariable(R->getContext(), Fn, Var);
    if (!Die) {
      return false;
    }
    auto Offset =
        llvm::dwarf::toSectionOffset(Die.find(llvm::dwarf::DW_AT_location));
    if (!Offset) {
      return false;
    }
    ListOffset = *Offset;
  }
  for (auto &Custom : Mod.getCustomSections()) {
    if (Custom.getName() != ".debug_loc"sv) {
      continue;
    }
    auto &Bytes = Custom.getContent();
    auto read = [&](size_t At, size_t Size) {
      uint64_t Value = 0;
      for (size_t I = 0; I < Size; ++I) {
        Value |= static_cast<uint64_t>(Bytes[At + I]) << (I * 8);
      }
      return Value;
    };
    for (size_t At = ListOffset; At + 10 <= Bytes.size();) {
      const auto Begin = read(At, 4);
      const auto End = read(At + 4, 4);
      if (Begin == 0 && End == 0) {
        return false;
      }
      if (Begin == UINT32_MAX) {
        At += 8;
        continue;
      }
      const auto Size = read(At + 8, 2);
      const size_t Next = At + 10 + Size;
      const bool Local =
          Size >= 2 && Bytes[At + 10] == 0xed && Bytes[At + 11] == 0x00;
      if (Local && Next + 8 <= Bytes.size() && read(Next, 4) > End) {
        for (size_t I = 0; I < 4; ++I) {
          Bytes[At + 4 + I] = Bytes[Next + I];
        }
        return true;
      }
      At = Next;
    }
  }
  return false;
}
#endif

TEST(DebugInfoAOTTest, LocationListRanges) {
  // Test the ranges of location lists.
  //
  //   1.  A variable keeps its ranges.
  //   2.  A range reaches every path that enters it.
  SKIP_IF_NATIVE_GETS_ONLY_LINES();
#if LLVM_VERSION_MAJOR < 18
  GTEST_SKIP() << "LLVM 17 and older drop wasm local locations at O0";
#else
  // A variable keeps its ranges.
  {
    auto SO = compileToSO(Configure{}, "dwarf_basic_O2.wasm"sv, true,
                          CompilerConfigure::OptimizationLevel::O0);
    ASSERT_FALSE(SO.empty());
    NativeDwarf D;
    ASSERT_TRUE(D.open(SO));
    auto Head = findVariable(*D.Ctx, "sumList"sv, "Head"sv);
    ASSERT_TRUE(Head);
    auto Attr = Head.find(llvm::dwarf::DW_AT_location);
    ASSERT_TRUE(Attr);
    EXPECT_FALSE(Attr->getAsBlock());
    auto Locations = Head.getLocations(llvm::dwarf::DW_AT_location);
    ASSERT_TRUE(static_cast<bool>(Locations));
    const auto Live = lineAddresses(D, markerLine("struct Node *N = Head"sv));
    const auto Dead = lineAddresses(D, markerLine("return Total;"sv));
    ASSERT_FALSE(Live.empty());
    ASSERT_FALSE(Dead.empty());
    EXPECT_TRUE(coversAddress(*Locations, Live.front()))
        << std::hex << Live.front();
    for (const auto Address : Dead) {
      EXPECT_FALSE(coversAddress(*Locations, Address)) << std::hex << Address;
    }
    auto Total = findVariable(*D.Ctx, "sumList"sv, "Total"sv);
    ASSERT_TRUE(Total);
    auto TotalLocations = Total.getLocations(llvm::dwarf::DW_AT_location);
    ASSERT_TRUE(static_cast<bool>(TotalLocations));
    bool TotalIsZero = false;
    bool TotalInLocal = false;
    for (const auto &L : *TotalLocations) {
      if (const auto Value = constantOf(L.Expr)) {
        TotalIsZero |= *Value == 0;
      } else if (!L.Expr.empty()) {
        TotalInLocal = true;
      }
    }
    EXPECT_TRUE(TotalIsZero);
    EXPECT_TRUE(TotalInLocal);
    removeOutput(SO);
  }

  // A range reaches every path that enters it.
  {
    Configure Conf;
    auto Mod = loadFixture(Conf, "dwarf_branch_O2.wasm"sv);
    ASSERT_NE(Mod, nullptr);
    ASSERT_TRUE(widenFirstLocalRange(*Mod, "choose"sv, "R"sv));
    const auto SO = compileModuleToSO(Conf, *Mod, true,
                                      CompilerConfigure::OptimizationLevel::O0,
                                      tempOutput("branch"sv));
    ASSERT_FALSE(SO.empty());
    NativeDwarf D;
    ASSERT_TRUE(D.open(SO));
    auto R = findVariable(*D.Ctx, "choose"sv, "R"sv);
    ASSERT_TRUE(R);
    auto Locations = R.getLocations(llvm::dwarf::DW_AT_location);
    ASSERT_TRUE(static_cast<bool>(Locations));
    const auto Then =
        lineAddresses(D, markerLine("THEN_PATH"sv, "dwarf_branch.c"sv));
    const auto Else =
        lineAddresses(D, markerLine("ELSE_PATH"sv, "dwarf_branch.c"sv));
    ASSERT_FALSE(Then.empty());
    ASSERT_FALSE(Else.empty());
    for (const auto Address : Then) {
      EXPECT_FALSE(coversAddress(*Locations, Address)) << std::hex << Address;
    }
    for (const auto Address : Else) {
      EXPECT_TRUE(coversAddress(*Locations, Address)) << std::hex << Address;
    }
    removeOutput(SO);
  }
#endif
}

TEST(DebugInfoAOTTest, MemoryBaseHasFileBackedSection) {
  SKIP_IF_NATIVE_GETS_ONLY_LINES();
  auto SO = compileToSO(Configure{}, "dwarf_basic_O0.wasm"sv, true,
                        CompilerConfigure::OptimizationLevel::O0);
  ASSERT_FALSE(SO.empty());
  NativeDwarf D;
  ASSERT_TRUE(D.open(SO));
  const auto *Obj = D.Obj.getBinary();
  if (Obj->getTripleObjectFormat() != llvm::Triple::ELF) {
    removeOutput(SO);
    GTEST_SKIP() << "ELF only";
  }
  bool Found = false;
  for (const auto &Sym : Obj->symbols()) {
    auto Name = Sym.getName();
    if (!Name) {
      llvm::consumeError(Name.takeError());
      continue;
    }
    if (*Name != "__wasmedge_debug_membase") {
      continue;
    }
    auto Sec = Sym.getSection();
    ASSERT_TRUE(static_cast<bool>(Sec));
    ASSERT_NE(*Sec, Obj->section_end());
    EXPECT_FALSE((*Sec)->isBSS());
    Found = true;
  }
  EXPECT_TRUE(Found);
  const auto *ELF = llvm::cast<llvm::object::ELFObjectFileBase>(Obj);
  for (const auto &Sym : ELF->getDynamicSymbolIterators()) {
    auto Name = Sym.getName();
    if (!Name) {
      llvm::consumeError(Name.takeError());
      continue;
    }
    EXPECT_NE(*Name, "__wasmedge_debug_membase");
  }
  removeOutput(SO);
}

TEST(DebugInfoAOTTest, Memory) {
  // Test the memory of the module.
  //
  //   1.  A 64-bit memory gets only functions and lines.
  //   2.  A module without memory compiles.

  // A 64-bit memory gets only functions and lines.
  {
    for (auto Name : {"dwarf_basic_mem64_O0.wasm"sv,
                      "dwarf_basic_mem64_import_O0.wasm"sv}) {
      Configure Conf;
      Conf.addProposal(Proposal::Memory64);
      auto SO = compileToSO(Conf, Name, true,
                            CompilerConfigure::OptimizationLevel::O0);
      ASSERT_FALSE(SO.empty()) << Name;
      NativeDwarf D;
      ASSERT_TRUE(D.open(SO)) << Name;
      EXPECT_TRUE(D.hasSubprogram("sumList"sv)) << Name;
      EXPECT_TRUE(D.hasLine("dwarf_basic.c"sv, markerLine("BREAK_SUMLIST"sv)))
          << Name;
      EXPECT_FALSE(findVariable(*D.Ctx, "sumList"sv, "Head"sv)) << Name;
      EXPECT_FALSE(findVariable(*D.Ctx, ""sv, "Counter"sv)) << Name;
      EXPECT_FALSE(findVariable(*D.Ctx, "sumList"sv, "__wasm_memory"sv))
          << Name;
      bool HasTypes = false;
      for (const auto &CU : D.Ctx->compile_units()) {
        for (const auto &Entry : CU->dies()) {
          llvm::DWARFDie Die(CU.get(), &Entry);
          HasTypes |= Die.getTag() == llvm::dwarf::DW_TAG_structure_type ||
                      Die.getTag() == llvm::dwarf::DW_TAG_base_type;
        }
      }
      EXPECT_FALSE(HasTypes) << Name;
      removeOutput(SO);
    }
  }

  // A module without memory compiles.
  {
    auto SO = compileToSO(Configure{}, "dwarf_nomem_O1.wasm"sv, true,
                          CompilerConfigure::OptimizationLevel::O0);
    ASSERT_FALSE(SO.empty());
    NativeDwarf D;
    ASSERT_TRUE(D.open(SO));
    EXPECT_TRUE(D.hasSubprogram("add3"sv));
    removeOutput(SO);
  }
}

} // namespace
