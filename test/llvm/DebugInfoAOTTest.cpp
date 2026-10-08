// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "DebugInfoTestUtils.h"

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

std::filesystem::path
compileModuleToSO(Configure Conf, const AST::Module &Mod, bool Debug,
                  CompilerConfigure::OptimizationLevel Level,
                  std::filesystem::path Out,
                  std::vector<Byte> Bytes = {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00,
                                             0x00, 0x00}) {
  Conf.getCompilerConfigure().setOutputFormat(
      CompilerConfigure::OutputFormat::Native);
  Conf.getCompilerConfigure().setOptimizationLevel(Level);
  Conf.getCompilerConfigure().setDebugInfo(Debug);
  LLVM::Compiler Compiler(Conf);
  auto Data = Compiler.compile(Mod, LLVM::Compiler::Consumer::CodeGen);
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
  //   2.  Line rows keep their discriminators.
  //   3.  A subprogram over two bodies keeps the other functions.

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
}

} // namespace
