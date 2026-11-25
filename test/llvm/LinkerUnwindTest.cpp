// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "LinkerCommonTestHelpers.h"
#include "LinkerTestHelpers.h"
#include "linker/byte_io.h"
#include "linker/compact_unwind.h"
#include "linker/eh_frame.h"
#include "linker/layout.h"
#include "linker/link_graph.h"
#include "linker/macho_writer.h"
#include "linker/object_reader.h"
#include "linker/relocation.h"

#include <gtest/gtest.h>

#include <llvm/BinaryFormat/MachO.h>

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4267)
#endif
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/LEB128.h>
#include <llvm/Support/raw_ostream.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace {

using namespace WasmEdge::LLVM::Linker;

using namespace WasmEdge::LLVM::Test;

class LinkerUnwindTest
    : public testing::Test,
      public testing::WithParamInterface<ObjectArchitectureCase> {};

TEST_P(LinkerUnwindTest, NormalizesGeneratedMachOFrames) {
  const auto &Test = GetParam();
  REQUIRE_LLVM_TARGET(Test.Triple);
  const auto Triple = Test.Triple;
  const auto Architecture = Test.Architecture;
  const auto Object = makeObject(llvm::Triple(Triple), false, false, "f0", {},
                                 false, false, "generic", {}, true, false,
                                 false, false, false, false, {}, false, true);
  auto Graph = ObjectReader::read(Object, Architecture);
  ASSERT_TRUE(Graph) << Triple;
  ASSERT_TRUE(convertCompactUnwindToEHFrame(*Graph)) << Triple;
  ASSERT_TRUE(layout(*Graph, 0, 0x4000));
  ASSERT_TRUE(normalizeMachOEHFrame(*Graph)) << Triple;
  constexpr uint64_t FirstBase = UINT64_C(0x100000000);
  constexpr uint64_t SecondBase = UINT64_C(0x700000000);
  const auto First = getMachOEHFrameStarts(*Graph, FirstBase);
  const auto Second = getMachOEHFrameStarts(*Graph, SecondBase);
  ASSERT_TRUE(First) << Triple;
  ASSERT_TRUE(Second) << Triple;
  ASSERT_EQ(First->size(), Second->size());
  EXPECT_EQ(First->size(), 2U) << Triple;
  for (size_t I = 0; I < First->size(); ++I) {
    EXPECT_EQ((*First)[I] - FirstBase, (*Second)[I] - SecondBase) << Triple;
  }
  for (const std::string_view Name : {"_f0", "_t0"}) {
    const auto Symbol =
        std::find_if(Graph->getSymbols().begin(), Graph->getSymbols().end(),
                     [&](const auto &Value) { return Value.Name == Name; });
    ASSERT_NE(Symbol, Graph->getSymbols().end()) << Triple << " " << Name;
    const uint64_t Address = FirstBase +
                             Graph->getSections()[Symbol->Section].Address +
                             Symbol->Offset;
    EXPECT_NE(std::find(First->begin(), First->end(), Address), First->end())
        << Triple << " " << Name;
  }
}

INSTANTIATE_TEST_SUITE_P(
    Architectures, LinkerUnwindTest,
    testing::Values(
        ObjectArchitectureCase{"x86_64-apple-macosx", Target::X86_64},
        ObjectArchitectureCase{"arm64-apple-macosx", Target::AArch64}),
    objectArchitectureCaseName);

TEST(LinkerUnwindTest, EHFrameRelocation) {
  // Test the relocation of an FDE.
  //
  //   1.  Use the relocation for the address and apply its addend.
  //   2.  Reject a relocation without the pointer width.

  REQUIRE_LLVM_TARGET("x86_64-apple-macosx");

  // Use the relocation for the address and apply its addend.
  {
    auto Fixture = makeX86MachOEHFrameFixture(false);
    auto Graph = ObjectReader::read(Fixture.Bytes, Target::X86_64);
    ASSERT_TRUE(Graph);
    ASSERT_EQ(Graph->getRelocations().size(), 1U);
    auto &RelocationValue =
        const_cast<Relocation &>(Graph->getRelocations().front());
    ASSERT_EQ(RelocationValue.Offset, Fixture.Field);
    RelocationValue.Addend = 1;
    RelocationValue.AddendIsImplicit = false;
    const auto ReferencedSymbol = RelocationValue.Symbol;
    auto &EH =
        const_cast<Section &>(Graph->getSections()[RelocationValue.Section]);
    ASSERT_TRUE(Internal::writeUnsigned(EH.Content, Fixture.Field, 8,
                                        Endianness::Little,
                                        UINT64_C(0x7FFFFFFFFFFFFFFF)));

    ASSERT_TRUE(layout(*Graph, 0, 0x4000));
    ASSERT_TRUE(normalizeMachOEHFrame(*Graph));
    const auto Starts = getMachOEHFrameStarts(*Graph, 0);
    ASSERT_TRUE(Starts);
    ASSERT_EQ(Starts->size(), 1U);
    const auto &Symbol = Graph->getSymbols()[ReferencedSymbol];
    EXPECT_EQ(Starts->front(),
              Graph->getSections()[Symbol.Section].Address + Symbol.Offset + 1);
    ASSERT_EQ(Graph->getEHFrameReferences().size(), 1U);
    EXPECT_EQ(Graph->getEHFrameReferences().front().Symbol, ReferencedSymbol);
    EXPECT_EQ(Graph->getEHFrameReferences().front().Addend, 1);
  }

  // Reject a relocation without the pointer width.
  {
    auto Fixture = makeX86MachOEHFrameFixture(false);
    auto Graph = ObjectReader::read(Fixture.Bytes, Target::X86_64);
    ASSERT_TRUE(Graph);
    ASSERT_EQ(Graph->getRelocations().size(), 1U);
    ASSERT_TRUE(layout(*Graph, 0, 0x4000));
    const_cast<Relocation &>(Graph->getRelocations().front()).PatchSize = 4;
    EXPECT_FALSE(normalizeMachOEHFrame(*Graph));
  }
}

TEST_P(LinkerUnwindTest, GeneratedCompactUnwindRecords) {
  struct Fixture {
    const char *Name;
    bool UnwindTable;
    bool Optimize;
    bool Representative;
    bool Exceptions;
    bool TypeWrapper;
  };
  constexpr std::array<Fixture, 6> Fixtures{{
      {"leaf", false, false, false, false, false},
      {"default-unwind", true, false, false, false, false},
      {"optimized-unwind", true, true, false, false, false},
      {"representative-mixed", true, true, true, false, false},
      {"type-wrapper-compact-only", true, false, false, false, true},
      {"exceptions-mixed-zero-compact-personality-lsda", true, false, false,
       true, false},
  }};
  const auto &Test = GetParam();
  const auto Triple = Test.Triple;
  REQUIRE_LLVM_TARGET(Triple);
  for (const auto &Fixture : Fixtures) {
    const auto Inventory = collectCompactUnwindInventory(
        makeObject(llvm::Triple(Triple), false, false, "f0", {}, false, false,
                   "generic", {}, Fixture.UnwindTable, Fixture.Optimize, false,
                   false, Fixture.Representative, Fixture.Exceptions, {}, false,
                   Fixture.TypeWrapper));
    if (std::string_view(Triple) == "x86_64-apple-macosx") {
      EXPECT_FALSE(Inventory.HasCompactUnwind) << Fixture.Name;
      EXPECT_TRUE(Inventory.Records.empty()) << Fixture.Name;
      EXPECT_TRUE(Inventory.Relocations.empty()) << Fixture.Name;
      EXPECT_EQ(Inventory.HasEHFrame, Fixture.UnwindTable) << Fixture.Name;
      continue;
    }
    if (!Fixture.UnwindTable) {
      EXPECT_FALSE(Inventory.HasCompactUnwind) << Fixture.Name;
      EXPECT_TRUE(Inventory.Records.empty()) << Fixture.Name;
      EXPECT_TRUE(Inventory.Relocations.empty()) << Fixture.Name;
      EXPECT_FALSE(Inventory.HasEHFrame) << Fixture.Name;
      continue;
    }
    const size_t ExpectedCount = Fixture.TypeWrapper  ? 2U
                                 : Fixture.Exceptions ? 3U
                                                      : 1U;
    ASSERT_TRUE(Inventory.HasCompactUnwind) << Fixture.Name;
    ASSERT_EQ(Inventory.Records.size(), ExpectedCount) << Fixture.Name;
    ASSERT_EQ(Inventory.Relocations.size(), ExpectedCount) << Fixture.Name;
    const bool MixedCompactAndDwarf =
        Fixture.Representative || Fixture.Exceptions;
    EXPECT_EQ(Inventory.HasEHFrame, MixedCompactAndDwarf) << Fixture.Name;
    uint64_t Function = 0;
    std::set<uint64_t> RelocationOffsets;
    std::set<std::string> RelocationSymbols;
    for (size_t I = 0; I < Inventory.Records.size(); ++I) {
      const auto &Record = Inventory.Records[I];
      EXPECT_EQ(Record.Function, Function) << Fixture.Name << " " << I;
      EXPECT_GT(Record.Length, 0U) << Fixture.Name << " " << I;
      EXPECT_EQ(Record.Encoding,
                I == 0 && (Fixture.Representative || Fixture.Exceptions)
                    ? UINT32_C(0x03000000)
                    : UINT32_C(0x02000000))
          << Fixture.Name << " " << I;
      EXPECT_EQ(Record.Personality, 0U) << Fixture.Name << " " << I;
      EXPECT_EQ(Record.LSDA, 0U) << Fixture.Name << " " << I;
      Function += Record.Length;
    }
    for (const auto &Relocation : Inventory.Relocations) {
      EXPECT_EQ(Relocation.Type,
                static_cast<uint64_t>(llvm::MachO::ARM64_RELOC_UNSIGNED))
          << Fixture.Name;
      EXPECT_EQ(Relocation.Offset % sizeof(RawCompactUnwindRecord), 0U)
          << Fixture.Name;
      RelocationOffsets.emplace(Relocation.Offset);
      RelocationSymbols.emplace(Relocation.Symbol);
    }
    std::set<uint64_t> ExpectedOffsets;
    for (size_t I = 0; I < ExpectedCount; ++I) {
      ExpectedOffsets.emplace(I * sizeof(RawCompactUnwindRecord));
    }
    EXPECT_EQ(RelocationOffsets, ExpectedOffsets) << Fixture.Name;
    EXPECT_EQ(RelocationSymbols, (std::set<std::string>{""})) << Fixture.Name;
  }
}

// Convert an AArch64 leaf record whose function has an FDE with Addend. A
// matching FDE skips the conversion, and an error leaves the graph as is.
void convertLeafWithFDEAddend(int64_t Addend, std::optional<bool> &Converted) {
  Converted.reset();
  std::vector<WasmEdge::Byte> Frame(32);
  Frame[0] = 20;
  Frame[16] = 16;
  LinkGraph Graph(Target::AArch64, Endianness::Little, ObjectFormat::MachO);
  ASSERT_TRUE(Graph.beginInput("wrap.o"));
  auto Text = Graph.addSection(Section{"__text", SectionKind::Text, 4, 16, 0, 0,
                                       std::vector<WasmEdge::Byte>(16)});
  ASSERT_TRUE(Text);
  auto EH = Graph.addSection(Section{"__eh_frame", SectionKind::Unwind, 8, 32,
                                     0, 0, Frame, SectionPurpose::EHFrame});
  ASSERT_TRUE(EH);
  auto Function = Graph.addSymbol(Symbol{"_f0", *Text, 0, 16, true, {}, true});
  ASSERT_TRUE(Function);
  ASSERT_TRUE(
      Graph.addEHFrameReference(EHFrameReference{*EH, 8, *Function, Addend}));
  ASSERT_TRUE(Graph.addCompactUnwind(
      CompactUnwindRecord{*Function, 16, 0x02000000, {}, {}, {}}));
  const size_t SectionCount = Graph.getSections().size();
  Converted = static_cast<bool>(convertCompactUnwindToEHFrame(Graph));
  EXPECT_EQ(Graph.getSections().size(), SectionCount);
  EXPECT_EQ(Graph.getSections()[*EH].Content, Frame);
}

void expectUnsupportedCompactUnwindRejectedAtomically(Target Architecture,
                                                      uint32_t Encoding) {
  auto Graph = makeCompactUnwindGraph(Architecture, Encoding);
  const auto Sections = Graph.getSections();
  const auto References = Graph.getEHFrameReferences();
  EXPECT_FALSE(convertCompactUnwindToEHFrame(Graph));
  EXPECT_EQ(Graph.getSections().size(), Sections.size());
  EXPECT_EQ(Graph.getEHFrameReferences().size(), References.size());
  EXPECT_EQ(Graph.getSections().front().Content, Sections.front().Content);
}

TEST(LinkerUnwindTest, CompactUnwindToEHFrame) {
  // Test the conversion of compact unwind to an EH frame.
  //
  //   1.  Convert an AArch64 leaf function and cover it.
  //   2.  Convert an x86-64 leaf function.
  //   3.  Skip a function that has an FDE.
  //   4.  Reject an FDE reference whose addend wraps.
  //   5.  Convert several ordered records.
  //   6.  Reject unsupported x86-64 records without a change to the graph.
  //   7.  Reject unsupported AArch64 records without a change to the graph.
  //   8.  Keep existing DWARF frames and add the missing ones.

  // Convert an AArch64 leaf function and cover it.
  {
    auto Graph = makeCompactUnwindGraph(Target::AArch64, 0x02000000);
    ASSERT_TRUE(convertCompactUnwindToEHFrame(Graph));
    ASSERT_TRUE(layout(Graph, 0, 0x4000));
    ASSERT_TRUE(normalizeMachOEHFrame(Graph));
    EXPECT_TRUE(validateMachOEHFrameCoverage(Graph));
    const auto Starts = getMachOEHFrameStarts(Graph, 0);
    ASSERT_TRUE(Starts);
    ASSERT_EQ(Starts->size(), 1U);
    EXPECT_EQ(Starts->front(), Graph.getSections().front().Address);
    const auto EH =
        std::find_if(Graph.getSections().begin(), Graph.getSections().end(),
                     [](const auto &Section) {
                       return Section.Purpose == SectionPurpose::EHFrame;
                     });
    ASSERT_NE(EH, Graph.getSections().end());
    const std::vector<WasmEdge::Byte> CFI{0x0C, 31, 0, 0x08, 30};
    EXPECT_NE(std::search(EH->Content.begin(), EH->Content.end(), CFI.begin(),
                          CFI.end()),
              EH->Content.end());
    ASSERT_GE(EH->Content.size(), 4U);
    EXPECT_EQ(
        std::vector<WasmEdge::Byte>(EH->Content.end() - 4, EH->Content.end()),
        std::vector<WasmEdge::Byte>(4));
  }

  // Convert an x86-64 leaf function.
  {
    auto Graph = makeCompactUnwindGraph(Target::X86_64, 0x02010000);
    ASSERT_TRUE(convertCompactUnwindToEHFrame(Graph));
    ASSERT_TRUE(layout(Graph, 0, 0x4000));
    ASSERT_TRUE(normalizeMachOEHFrame(Graph));
    const auto Starts = getMachOEHFrameStarts(Graph, 0);
    ASSERT_TRUE(Starts);
    EXPECT_EQ(Starts->size(), 1U);
    const auto EH =
        std::find_if(Graph.getSections().begin(), Graph.getSections().end(),
                     [](const auto &Section) {
                       return Section.Purpose == SectionPurpose::EHFrame;
                     });
    ASSERT_NE(EH, Graph.getSections().end());
    const std::vector<WasmEdge::Byte> CFI{0x0C, 7, 8, 0x90, 1};
    EXPECT_NE(std::search(EH->Content.begin(), EH->Content.end(), CFI.begin(),
                          CFI.end()),
              EH->Content.end());
  }

  // Skip a function that has an FDE.
  {
    LinkGraph Graph(Target::AArch64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Graph.beginInput("alias.o"));
    auto Text = Graph.addSection(Section{"__text", SectionKind::Text, 4, 16, 0,
                                         0, std::vector<WasmEdge::Byte>(16)});
    std::vector<WasmEdge::Byte> Frame(32);
    Frame[16] = 16;
    auto EH = Graph.addSection(Section{"__eh_frame", SectionKind::Unwind, 8, 32,
                                       0, 0, Frame, SectionPurpose::EHFrame});
    ASSERT_TRUE(Text && EH);
    auto Function =
        Graph.addSymbol(Symbol{"_f0", *Text, 0, 16, true, {}, true});
    auto Alias =
        Graph.addSymbol(Symbol{"ltmp0", *Text, 0, 0, false, {}, false});
    ASSERT_TRUE(Function && Alias);
    ASSERT_TRUE(Graph.addEHFrameReference(EHFrameReference{*EH, 8, *Function}));
    ASSERT_TRUE(Graph.addCompactUnwind(
        CompactUnwindRecord{*Alias, 16, 0x04000000, {}, {}, {}}));
    const size_t SectionCount = Graph.getSections().size();
    ASSERT_TRUE(convertCompactUnwindToEHFrame(Graph));
    EXPECT_EQ(Graph.getSections().size(), SectionCount);
    EXPECT_EQ(Graph.getSections()[*EH].Content, Frame);
  }

  // Reject an FDE reference whose addend wraps.
  {
    std::optional<bool> Converted;
    ASSERT_NO_FATAL_FAILURE(convertLeafWithFDEAddend(0, Converted));
    EXPECT_TRUE(*Converted);
    ASSERT_NO_FATAL_FAILURE(convertLeafWithFDEAddend(-1, Converted));
    EXPECT_FALSE(*Converted);
  }

  // Convert several ordered records.
  {
    auto Graph = makeCompactUnwindGraph(Target::AArch64, 0x02000000, "_t0");
    auto Second = Graph.addSymbol(Symbol{"_f0", 0, 16, 16, true, {}, true});
    ASSERT_TRUE(Second);
    ASSERT_TRUE(Graph.addCompactUnwind(
        CompactUnwindRecord{*Second, 16, 0x02000000, {}, {}, {}}));
    ASSERT_TRUE(convertCompactUnwindToEHFrame(Graph));
    ASSERT_TRUE(layout(Graph, 0, 0x4000));
    ASSERT_TRUE(normalizeMachOEHFrame(Graph));
    EXPECT_TRUE(validateMachOEHFrameCoverage(Graph));
    const auto Starts = getMachOEHFrameStarts(Graph, 0);
    ASSERT_TRUE(Starts);
    EXPECT_EQ(Starts->size(), 2U);
    EXPECT_TRUE(std::is_sorted(Starts->begin(), Starts->end()));
  }

  // Reject unsupported x86-64 records without a change to the graph.
  {
    expectUnsupportedCompactUnwindRejectedAtomically(Target::X86_64,
                                                     0x01010009);
  }

  // Reject unsupported AArch64 records without a change to the graph.
  {
    expectUnsupportedCompactUnwindRejectedAtomically(Target::AArch64,
                                                     0x02000020);
    auto Graph = makeCompactUnwindGraph(Target::AArch64, 0x42000000);
    EXPECT_FALSE(convertCompactUnwindToEHFrame(Graph));
    EXPECT_EQ(Graph.getSections().size(), 1U);

    auto MissingFDE = makeCompactUnwindGraph(Target::AArch64, 0x03000000);
    EXPECT_FALSE(convertCompactUnwindToEHFrame(MissingFDE));
    EXPECT_EQ(MissingFDE.getSections().size(), 1U);

    for (const bool HasLSDA : {false, true}) {
      LinkGraph Optional(Target::AArch64, Endianness::Little,
                         ObjectFormat::MachO);
      ASSERT_TRUE(Optional.beginInput("optional.o"));
      auto Text = Optional.addSection(
          Section{"__text", SectionKind::Text, 4, 16, 0, 0,
                  std::vector<WasmEdge::Byte>(16), SectionPurpose::Default});
      auto Data = Optional.addSection(
          Section{"__data", SectionKind::Data, 8, 8, 0, 0,
                  std::vector<WasmEdge::Byte>(8), SectionPurpose::Default});
      ASSERT_TRUE(Text && Data);
      auto Function =
          Optional.addSymbol(Symbol{"_f0", *Text, 0, 16, true, {}, true});
      auto Value = Optional.addSymbol(Symbol{"optional", *Data, 0, 8, false});
      ASSERT_TRUE(Function && Value);
      ASSERT_TRUE(Optional.addCompactUnwind(CompactUnwindRecord{
          *Function,
          16,
          0x02000000,
          HasLSDA ? std::optional<SymbolId>{} : std::optional<SymbolId>{*Value},
          HasLSDA ? std::optional<SymbolId>{*Value} : std::optional<SymbolId>{},
          {}}));
      EXPECT_FALSE(convertCompactUnwindToEHFrame(Optional));
      EXPECT_EQ(Optional.getSections().size(), 2U);
    }
  }

  // Keep existing DWARF frames and add the missing ones.
  {
    auto Existing = makeCompactUnwindGraph(Target::AArch64, 0x02000000);
    ASSERT_TRUE(convertCompactUnwindToEHFrame(Existing));
    const auto ExistingEH =
        std::find_if(Existing.getSections().begin(),
                     Existing.getSections().end(), [](const auto &Section) {
                       return Section.Purpose == SectionPurpose::EHFrame;
                     });
    ASSERT_NE(ExistingEH, Existing.getSections().end());
    ASSERT_EQ(Existing.getEHFrameReferences().size(), 1U);

    LinkGraph Graph(Target::AArch64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Graph.beginInput("mixed.o"));
    auto Text = Graph.addSection(Section{"__text", SectionKind::Text, 4, 64, 0,
                                         0, std::vector<WasmEdge::Byte>(64),
                                         SectionPurpose::Default, 0x1000});
    auto EH = Graph.addSection(*ExistingEH);
    ASSERT_TRUE(Text && EH);
    auto First = Graph.addSymbol(Symbol{"_t0", *Text, 0, 16, true, {}, true});
    auto Second = Graph.addSymbol(Symbol{"_f0", *Text, 16, 16, true, {}, true});
    ASSERT_TRUE(First && Second);
    ASSERT_TRUE(Graph.addEHFrameReference(EHFrameReference{
        *EH, Existing.getEHFrameReferences().front().Offset, *First}));
    auto FDE = Graph.addSymbol(
        Symbol{"fallback_fde", *EH,
               Existing.getEHFrameReferences().front().Offset - 8, 0, false});
    ASSERT_TRUE(FDE);
    ASSERT_TRUE(Graph.addCompactUnwind(
        CompactUnwindRecord{*First, 16, 0x03000000, {}, {}, *FDE}));
    ASSERT_TRUE(Graph.addCompactUnwind(
        CompactUnwindRecord{*Second, 16, 0x02000000, {}, {}, {}}));
    ASSERT_TRUE(convertCompactUnwindToEHFrame(Graph));
    EXPECT_EQ(std::count_if(Graph.getSections().begin(),
                            Graph.getSections().end(),
                            [](const auto &Section) {
                              return Section.Purpose == SectionPurpose::EHFrame;
                            }),
              1);
    ASSERT_TRUE(layout(Graph, 0, 0x4000));
    ASSERT_TRUE(normalizeMachOEHFrame(Graph));
    EXPECT_TRUE(validateMachOEHFrameCoverage(Graph));
    const auto Starts = getMachOEHFrameStarts(Graph, 0);
    ASSERT_TRUE(Starts);
    EXPECT_EQ(Starts->size(), 2U);
  }
}

std::vector<WasmEdge::Byte> makeEHFrameBytes() {
  return {0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 'z',  'R',
          0x00, 0x01, 0x78, 0x1E, 0x01, 0x10, 0x00, 0x00, 0x00, 0x18, 0x00,
          0x00, 0x00, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
          0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
          0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
}

TEST(LinkerUnwindTest, EHFrameFields) {
  // Test the fields of EH frame records.
  //
  //   1.  Read the return address register as one byte.
  //   2.  Parse a minimal frame and reject malformed records.

  // Read the return address register as one byte.
  {
    auto Graph = makeCompactUnwindGraph(Target::AArch64, 0x02000000);
    ASSERT_TRUE(convertCompactUnwindToEHFrame(Graph));
    const auto EH =
        std::find_if(Graph.getSections().begin(), Graph.getSections().end(),
                     [](const auto &Section) {
                       return Section.Purpose == SectionPurpose::EHFrame;
                     });
    ASSERT_NE(EH, Graph.getSections().end());
    auto Bytes = EH->Content;
    constexpr size_t ReturnAddressRegister = 14;
    ASSERT_GT(Bytes.size(), ReturnAddressRegister);
    ASSERT_EQ(Bytes[ReturnAddressRegister], 30U);
    ASSERT_TRUE(findMachOEHFrameFields(Bytes, Target::AArch64));
    Bytes[ReturnAddressRegister] = 0x80;
    EXPECT_TRUE(findMachOEHFrameFields(Bytes, Target::AArch64));
  }

  // Parse a minimal frame and reject malformed records.
  {
    const auto Valid = makeEHFrameBytes();
    auto Fields = findMachOEHFrameFields(Valid, Target::X86_64);
    ASSERT_TRUE(Fields);
    EXPECT_EQ(*Fields, (std::set<size_t>{28}));
    EXPECT_EQ(Internal::findEHFrameTerminatorOffset(Valid), 48U);
    auto Unterminated = Valid;
    Unterminated.resize(48);
    auto UnterminatedFields =
        findMachOEHFrameFields(Unterminated, Target::X86_64);
    ASSERT_TRUE(UnterminatedFields);
    EXPECT_EQ(*UnterminatedFields, (std::set<size_t>{28}));
    auto AArch64Alignment = Valid;
    AArch64Alignment[12] = 4;
    EXPECT_TRUE(findMachOEHFrameFields(AArch64Alignment, Target::AArch64));

    struct Case {
      const char *Name;
      std::function<void(std::vector<WasmEdge::Byte> &)> Mutate;
    };
    const auto Set = [](size_t Offset, WasmEdge::Byte Value) {
      return [Offset, Value](std::vector<WasmEdge::Byte> &Bytes) {
        Bytes[Offset] = Value;
      };
    };
    const auto Resize = [](size_t Size) {
      return [Size](std::vector<WasmEdge::Byte> &Bytes) { Bytes.resize(Size); };
    };
    const std::vector<Case> Cases{
        {"truncated length", Resize(2)},
        {"terminator padding", [](auto &Bytes) { Bytes.push_back(1); }},
        {"DWARF64 length",
         [](auto &Bytes) {
           std::fill(Bytes.begin(), Bytes.begin() + 4, WasmEdge::Byte{0xFF});
         }},
        {"oversized length", Set(1, 1)},
        {"truncated identifier",
         [](auto &Bytes) { Bytes = {0x02, 0x00, 0x00, 0x00, 0x00, 0x00}; }},
        {"version", Set(8, 2)},
        {"augmentation", Set(10, 'X')},
        {"augmentation terminator", Set(11, 1)},
        {"truncated data alignment", Set(0, 9)},
        {"code alignment", Set(12, 4)},
        {"positive data alignment", Set(13, 0x08)},
        {"augmentation length", Set(15, 2)},
        {"pointer encoding", Set(16, 0)},
        {"truncated FDE range", Set(20, 12)},
        {"zero FDE range", Set(36, 0)},
        {"FDE augmentation", Set(44, 1)},
        {"FDE references itself", Set(24, 4)},
        {"FDE references beyond start", Set(24, 100)},
        {"truncated FDE", Resize(46)},
        {"terminator only",
         [](auto &Bytes) { Bytes = {0x00, 0x00, 0x00, 0x00}; }},
        {"CIE only",
         [](auto &Bytes) {
           Bytes.erase(Bytes.begin() + 20, Bytes.begin() + 48);
         }},
    };
    for (const auto &Test : Cases) {
      SCOPED_TRACE(Test.Name);
      auto Bytes = Valid;
      Test.Mutate(Bytes);
      EXPECT_FALSE(findMachOEHFrameFields(Bytes, Target::X86_64));
    }

    auto Truncated = Valid;
    Truncated.resize(2);
    EXPECT_FALSE(Internal::findEHFrameTerminatorOffset(Truncated));
    Truncated = Valid;
    Truncated.resize(48);
    EXPECT_FALSE(Internal::findEHFrameTerminatorOffset(Truncated));
  }
}

TEST(LinkerUnwindTest, EHFrameCoverage) {
  // Test the EH frame coverage of functions.
  //
  //   1.  Accept a graph without unwind data and Wasm functions.
  //   2.  Reject a Wasm function without unwind data.
  //   3.  Reject invalid symbols and missing frames.

  // Accept a graph without unwind data and Wasm functions.
  {
    LinkGraph Graph(Target::AArch64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Graph.beginInput("unwindless.o"));
    ASSERT_TRUE(Graph.addSection(Section{
        "__text", SectionKind::Text, 4, 4, 0, 0, {0xC0, 0x03, 0x5F, 0xD6}}));
    ASSERT_TRUE(layout(Graph, 0, 0x4000));

    EXPECT_TRUE(normalizeMachOEHFrame(Graph));
    EXPECT_TRUE(validateMachOEHFrameCoverage(Graph));
  }

  // Reject a Wasm function without unwind data.
  {
    LinkGraph Graph(Target::AArch64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Graph.beginInput("unwindless.o"));
    ASSERT_TRUE(Graph.addSection(Section{
        "__text", SectionKind::Text, 4, 4, 0, 0, {0xC0, 0x03, 0x5F, 0xD6}}));
    ASSERT_TRUE(Graph.addSymbol(Symbol{"_f0", 0, 0, 4, true, {}, true}));
    ASSERT_TRUE(layout(Graph, 0, 0x4000));

    EXPECT_TRUE(normalizeMachOEHFrame(Graph));
    EXPECT_FALSE(validateMachOEHFrameCoverage(Graph));
  }

  // Reject invalid symbols and missing frames.
  {
    const auto Make = [] {
      LinkGraph Graph(Target::AArch64, Endianness::Little, ObjectFormat::MachO);
      EXPECT_TRUE(Graph.beginInput("coverage.o"));
      auto Text = Graph.addSection(
          Section{"__text", SectionKind::Text, 4, 16, 0, 0, {}});
      auto UnwindInfo = Graph.addSection(Section{"__unwind_info",
                                                 SectionKind::Unwind,
                                                 4,
                                                 4,
                                                 0,
                                                 0,
                                                 {},
                                                 SectionPurpose::UnwindInfo});
      EXPECT_TRUE(Text && UnwindInfo);
      auto Function =
          Graph.addSymbol(Symbol{"_f0", *Text, 0, 4, true, std::nullopt, true});
      EXPECT_TRUE(Function);
      EXPECT_TRUE(Graph.addCompactUnwind(
          CompactUnwindRecord{*Function, 4, 0x02000000, {}, {}, {}}));
      return Graph;
    };
    auto Covered = Make();
    EXPECT_TRUE(validateMachOEHFrameCoverage(Covered));
    EXPECT_FALSE(getMachOEHFrameStarts(Covered, 0));

    auto InvalidFunction = Make();
    const_cast<std::vector<CompactUnwindRecord> &>(
        InvalidFunction.getCompactUnwind())[0]
        .Function = InvalidSymbolId;
    EXPECT_FALSE(validateMachOEHFrameCoverage(InvalidFunction));

    auto InvalidSection = Make();
    const_cast<std::vector<Symbol> &>(InvalidSection.getSymbols())[0].Section =
        InvalidSectionId;
    EXPECT_FALSE(validateMachOEHFrameCoverage(InvalidSection));

    auto InvalidSemantic = Make();
    ASSERT_TRUE(InvalidSemantic.addSymbol(
        Symbol{"_f1", 0, 8, 0, true, std::nullopt, true}));
    const_cast<std::vector<Symbol> &>(InvalidSemantic.getSymbols())[1].Section =
        InvalidSectionId;
    EXPECT_FALSE(validateMachOEHFrameCoverage(InvalidSemantic));

    auto Overflow = Make();
    ASSERT_TRUE(
        Overflow.addSymbol(Symbol{"_f1", 0, 8, 0, true, std::nullopt, true}));
    ASSERT_TRUE(Overflow.setSectionAddress(0, UINT64_MAX - 3));
    EXPECT_FALSE(validateMachOEHFrameCoverage(Overflow));

    LinkGraph ELF(Target::AArch64, Endianness::Little);
    ASSERT_TRUE(ELF.beginInput("elf.o"));
    ASSERT_TRUE(ELF.addSection(Section{".eh_frame",
                                       SectionKind::Unwind,
                                       8,
                                       4,
                                       0,
                                       0,
                                       {1, 2, 3, 4},
                                       SectionPurpose::EHFrame}));
    EXPECT_TRUE(normalizeMachOEHFrame(ELF));
    EXPECT_TRUE(validateMachOEHFrameCoverage(ELF));
    EXPECT_EQ(ELF.getSections()[0].Content,
              (std::vector<WasmEdge::Byte>{1, 2, 3, 4}));
  }
}

TEST(LinkerUnwindTest, GeneratedEHFrameCoverage) {
  // Test the coverage of generated objects.
  //
  //   1.  Require a frame for each type wrapper.
  //   2.  Accept one frame for functions at the same address.

  REQUIRE_LLVM_TARGET("arm64-apple-macosx");

  // Require a frame for each type wrapper.
  {
    auto Object = makeObject(llvm::Triple("arm64-apple-macosx"), false, false,
                             "f0", {}, false, false, "generic", {}, true, false,
                             false, false, false, false, {}, false, true);
    auto Graph = ObjectReader::read(Object, Target::AArch64);
    ASSERT_TRUE(Graph);
    ASSERT_TRUE(convertCompactUnwindToEHFrame(*Graph));
    ASSERT_TRUE(layout(*Graph, 0, 0x4000));
    ASSERT_TRUE(normalizeMachOEHFrame(*Graph));
    ASSERT_TRUE(validateMachOEHFrameCoverage(*Graph));

    const auto Starts = getMachOEHFrameStarts(*Graph, 0);
    ASSERT_TRUE(Starts);
    const auto T0 =
        std::find_if(Graph->getSymbols().begin(), Graph->getSymbols().end(),
                     [](const auto &Symbol) { return Symbol.Name == "_t0"; });
    const auto F0 =
        std::find_if(Graph->getSymbols().begin(), Graph->getSymbols().end(),
                     [](const auto &Symbol) { return Symbol.Name == "_f0"; });
    ASSERT_NE(T0, Graph->getSymbols().end());
    ASSERT_NE(F0, Graph->getSymbols().end());
    const uint64_t T0Address =
        Graph->getSections()[T0->Section].Address + T0->Offset;
    const uint64_t F0Address =
        Graph->getSections()[F0->Section].Address + F0->Offset;
    ASSERT_NE(std::find(Starts->begin(), Starts->end(), T0Address),
              Starts->end());
    ASSERT_NE(std::find(Starts->begin(), Starts->end(), F0Address),
              Starts->end());

    const auto EH =
        std::find_if(Graph->getSections().begin(), Graph->getSections().end(),
                     [](const auto &Section) {
                       return Section.Purpose == SectionPurpose::EHFrame;
                     });
    ASSERT_NE(EH, Graph->getSections().end());
    const SectionId EHId =
        static_cast<SectionId>(EH - Graph->getSections().begin());
    auto Content = Graph->getSections()[EHId].Content;
    bool Mutated = false;
    for (size_t Offset = 0; Offset + 16 <= Content.size();) {
      const uint32_t Length = read32le(Content, Offset);
      if (Length == 0) {
        break;
      }
      const uint32_t CIE = read32le(Content, Offset + 4);
      if (CIE != 0) {
        const size_t Field = Offset + 8;
        int64_t Delta = static_cast<int64_t>(read64le(Content, Field));
        if (static_cast<int64_t>(Graph->getSections()[EHId].Address + Field) +
                Delta ==
            static_cast<int64_t>(T0Address)) {
          Delta = static_cast<int64_t>(
              F0Address - (Graph->getSections()[EHId].Address + Field));
          write64le(Content, Field, static_cast<uint64_t>(Delta));
          Mutated = true;
          break;
        }
      }
      Offset += Length + 4;
    }
    ASSERT_TRUE(Mutated);
    LinkGraph Corrupted(Graph->getTarget(), Graph->getEndianness(),
                        Graph->getFormat());
    ASSERT_TRUE(Corrupted.beginInput("corrupted-eh-frame"));
    for (SectionId I = 0; I < Graph->getSections().size(); ++I) {
      auto SectionValue = Graph->getSections()[I];
      if (I == EHId) {
        SectionValue.Content = std::move(Content);
      }
      ASSERT_TRUE(Corrupted.addSection(std::move(SectionValue)));
    }
    for (const auto &Symbol : Graph->getSymbols()) {
      ASSERT_TRUE(Corrupted.addSymbol(Symbol));
    }
    for (const auto &Relocation : Graph->getRelocations()) {
      ASSERT_TRUE(Corrupted.addRelocation(Relocation));
    }
    for (const auto &Rebase : Graph->getRebases()) {
      ASSERT_TRUE(Corrupted.addRebase(Rebase));
    }
    for (const auto &Reference : Graph->getEHFrameReferences()) {
      ASSERT_TRUE(Corrupted.addEHFrameReference(Reference));
    }
    EXPECT_FALSE(validateMachOEHFrameCoverage(Corrupted));
  }

  // Accept one frame for functions at the same address.
  {
    auto Object = makeObject(llvm::Triple("arm64-apple-macosx"), false, false,
                             "f0", {}, false, false, "generic", {}, true, false,
                             false, false, false, false, {}, false, true);
    auto Covered = ObjectReader::read(Object, Target::AArch64);
    ASSERT_TRUE(Covered);
    ASSERT_TRUE(convertCompactUnwindToEHFrame(*Covered));
    ASSERT_TRUE(layout(*Covered, 0, 0x4000));
    auto &Symbols = const_cast<std::vector<Symbol> &>(Covered->getSymbols());
    const auto T0 =
        std::find_if(Symbols.begin(), Symbols.end(),
                     [](const auto &Symbol) { return Symbol.Name == "_t0"; });
    ASSERT_NE(T0, Symbols.end());
    const SectionId T0Section = T0->Section;
    const uint64_t T0Offset = T0->Offset;
    const uint64_t T0Size = T0->Size;
    Symbols.push_back(
        Symbol{"_t1", T0Section, T0Offset, T0Size, true, std::nullopt, true});
    ASSERT_TRUE(normalizeMachOEHFrame(*Covered));
    EXPECT_TRUE(validateMachOEHFrameCoverage(*Covered));
    Symbols.back().Offset = T0Offset + 1;
    EXPECT_FALSE(validateMachOEHFrameCoverage(*Covered));
  }
}

TEST(LinkerUnwindTest, LEB128) {
  // Test the LEB128 decoders.
  //
  //   1.  Decode signed 64-bit values.
  //   2.  Decode unsigned values and reject trailing bytes.

  // Decode signed 64-bit values.
  {
    const std::array<WasmEdge::Byte, 10> Max{0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
                                             0xFF, 0xFF, 0xFF, 0xFF, 0x00};
    const std::array<WasmEdge::Byte, 10> Min{0x80, 0x80, 0x80, 0x80, 0x80,
                                             0x80, 0x80, 0x80, 0x80, 0x7F};
    auto MaxValue = Internal::decodeSLEB128(Max);
    auto MinValue = Internal::decodeSLEB128(Min);
    ASSERT_TRUE(MaxValue);
    ASSERT_TRUE(MinValue);
    EXPECT_EQ(*MaxValue, INT64_MAX);
    EXPECT_EQ(*MinValue, INT64_MIN);
    EXPECT_FALSE(Internal::decodeSLEB128(std::array<WasmEdge::Byte, 10>{
        0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01}));
    EXPECT_FALSE(Internal::decodeSLEB128(std::array<WasmEdge::Byte, 10>{
        0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x7E}));
    EXPECT_FALSE(Internal::decodeSLEB128(std::array<WasmEdge::Byte, 11>{
        0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x00}));
    auto PaddedZero = Internal::decodeSLEB128(std::array<WasmEdge::Byte, 10>{
        0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x00});
    auto PaddedMinusOne =
        Internal::decodeSLEB128(std::array<WasmEdge::Byte, 10>{
            0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x7F});
    ASSERT_TRUE(PaddedZero);
    ASSERT_TRUE(PaddedMinusOne);
    EXPECT_EQ(*PaddedZero, 0);
    EXPECT_EQ(*PaddedMinusOne, -1);
    for (const int64_t Value :
         {INT64_C(0), INT64_C(1), INT64_C(-1), INT64_C(63), INT64_C(-64),
          INT64_C(1) << 40, -(INT64_C(1) << 40), INT64_MAX, INT64_MIN}) {
      for (const unsigned PadTo : {0U, 5U, 10U}) {
        std::string Encoded;
        llvm::raw_string_ostream Stream(Encoded);
        llvm::encodeSLEB128(Value, Stream, PadTo);
        Stream.flush();
        const auto *Data =
            reinterpret_cast<const WasmEdge::Byte *>(Encoded.data());
        auto Decoded = Internal::decodeSLEB128(
            WasmEdge::Span<const WasmEdge::Byte>(Data, Encoded.size()));
        ASSERT_TRUE(Decoded) << Value << " padded to " << PadTo;
        EXPECT_EQ(*Decoded, Value);
      }
    }
  }

  // Decode unsigned values and reject trailing bytes.
  {
    std::array<WasmEdge::Byte, 10> Bytes{0x80, 0x80, 0x80, 0x80, 0x80,
                                         0x80, 0x80, 0x80, 0x80, 0x01};
    size_t Offset = 0;
    uint64_t Value = 0;
    ASSERT_TRUE(Internal::readULEB128(Bytes, Offset, Value));
    EXPECT_EQ(Value, UINT64_C(1) << 63);
    EXPECT_EQ(Offset, Bytes.size());
    Bytes.back() = 0x02;
    Offset = 0;
    EXPECT_FALSE(Internal::readULEB128(Bytes, Offset, Value));
    EXPECT_FALSE(
        Internal::decodeSLEB128(std::array<WasmEdge::Byte, 2>{0x00, 0x00}));
  }
}

TEST(LinkerUnwindTest, ChecksResolvedAddressArithmetic) {
  EXPECT_EQ(Internal::resolveMachOFDEAddress(0, 0, 0, INT64_MAX),
            static_cast<uint64_t>(INT64_MAX));
  EXPECT_EQ(Internal::resolveMachOFDEAddress(UINT64_MAX, 0, 0, INT64_MIN),
            static_cast<uint64_t>(INT64_MAX));
  EXPECT_EQ(Internal::resolveMachOFDEAddress(UINT64_MAX - 10, 4, 3, 2),
            UINT64_MAX - 1);
  EXPECT_FALSE(Internal::resolveMachOFDEAddress(UINT64_MAX - 10, 8, 3, 1));
  EXPECT_EQ(Internal::resolveMachOFDEAddress(5, 4, 3, -2), 10U);
  EXPECT_FALSE(Internal::resolveMachOFDEAddress(0, 0, 1, -2));
  EXPECT_FALSE(Internal::resolveMachOFDEAddress(0, 0, 0, INT64_MIN));
}

LinkGraph makeRawEHFrameGraph(uint64_t InputAddress, int64_t Raw, size_t &Field,
                              SectionId &RawSection) {
  auto Graph = makeCompactUnwindGraph(Target::AArch64, 0x02000000);
  EXPECT_TRUE(convertCompactUnwindToEHFrame(Graph));
  const auto EH =
      std::find_if(Graph.getSections().begin(), Graph.getSections().end(),
                   [](const auto &Value) {
                     return Value.Purpose == SectionPurpose::EHFrame;
                   });
  EXPECT_NE(EH, Graph.getSections().end());
  if (EH == Graph.getSections().end()) {
    return Graph;
  }
  Section Copy = *EH;
  Copy.Name = "__eh_frame_raw";
  Copy.InputAddress = InputAddress;
  const auto Fields = findMachOEHFrameFields(Copy.Content, Target::AArch64);
  EXPECT_TRUE(Fields && Fields->size() == 1U);
  if (!Fields || Fields->empty()) {
    return Graph;
  }
  Field = *Fields->begin();
  EXPECT_TRUE(
      Internal::writeSigned(Copy.Content, Field, 8, Endianness::Little, Raw));
  auto Id = Graph.addSection(std::move(Copy));
  EXPECT_TRUE(Id);
  RawSection = Id ? *Id : InvalidSectionId;
  return Graph;
}

TEST(LinkerUnwindTest, NormalizeEHFrame) {
  // Test the normalization of EH frames.
  //
  //   1.  Reject malformed records without a change to the graph.
  //   2.  Reject a reference outside the initial location field.
  //   3.  Normalize an initial location without a relocation.
  //   4.  Normalize an implicit relocation and reject conflicts.
  //   5.  Reject a change that invalidates other patches.

  // Reject malformed records without a change to the graph.
  {
    LinkGraph Graph(Target::AArch64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Graph.beginInput("malformed.o"));
    ASSERT_TRUE(Graph.addSection(Section{"__eh_frame",
                                         SectionKind::Unwind,
                                         8,
                                         8,
                                         0,
                                         0,
                                         {4, 0, 0, 0, 0, 0, 0, 0},
                                         SectionPurpose::EHFrame}));
    const auto Before = Graph.getSections()[0].Content;
    EXPECT_FALSE(normalizeMachOEHFrame(Graph));
    EXPECT_EQ(Graph.getSections()[0].Content, Before);
  }

  // Reject a reference outside the initial location field.
  {
    auto Source = makeCompactUnwindGraph(Target::AArch64, 0x02000000);
    ASSERT_TRUE(convertCompactUnwindToEHFrame(Source));
    ASSERT_EQ(Source.getEHFrameReferences().size(), 1U);
    auto &References = const_cast<std::vector<EHFrameReference> &>(
        Source.getEHFrameReferences());
    References.front().Offset = 8;
    const auto Before = Source.getSections().back().Content;
    EXPECT_FALSE(normalizeMachOEHFrame(Source));
    EXPECT_EQ(Source.getSections().back().Content, Before);

    auto WrongSection = makeCompactUnwindGraph(Target::AArch64, 0x02000000);
    ASSERT_TRUE(convertCompactUnwindToEHFrame(WrongSection));
    auto &WrongReferences = const_cast<std::vector<EHFrameReference> &>(
        WrongSection.getEHFrameReferences());
    WrongReferences.front().Section = 0;
    EXPECT_FALSE(normalizeMachOEHFrame(WrongSection));
  }

  // Normalize an initial location without a relocation.
  {
    constexpr uint64_t InputAddress = 0x8000;
    size_t Field = 0;
    SectionId RawSection = InvalidSectionId;
    int64_t Raw = 0x1000 - static_cast<int64_t>(InputAddress);
    auto Graph = makeRawEHFrameGraph(InputAddress, 0, Field, RawSection);
    ASSERT_NE(RawSection, InvalidSectionId);
    Raw -= static_cast<int64_t>(Field);
    Graph = makeRawEHFrameGraph(InputAddress, Raw, Field, RawSection);
    ASSERT_NE(RawSection, InvalidSectionId);
    ASSERT_TRUE(layout(Graph, 0, 0x4000));
    ASSERT_TRUE(normalizeMachOEHFrame(Graph));
    const auto &Text = Graph.getSections()[0];
    const auto &Normalized = Graph.getSections()[RawSection];
    EXPECT_EQ(
        Internal::readSigned(Normalized.Content, Field, 8, Endianness::Little),
        static_cast<int64_t>(Text.Address) -
            static_cast<int64_t>(Normalized.Address + Field));
    EXPECT_FALSE(validateMachOEHFrameCoverage(Graph));

    for (const auto &[Address, Delta] :
         {std::pair<uint64_t, int64_t>{InputAddress, 0x7777},
          std::pair<uint64_t, int64_t>{0, -static_cast<int64_t>(Field) - 1}}) {
      auto Unresolved = makeRawEHFrameGraph(Address, Delta, Field, RawSection);
      ASSERT_NE(RawSection, InvalidSectionId);
      const auto Before = Unresolved.getSections()[RawSection].Content;
      EXPECT_FALSE(normalizeMachOEHFrame(Unresolved));
      EXPECT_EQ(Unresolved.getSections()[RawSection].Content, Before);
    }
  }

  // Normalize an implicit relocation and reject conflicts.
  {
    size_t Field = 0;
    SectionId RawSection = InvalidSectionId;
    auto Graph = makeRawEHFrameGraph(0x8000, 4, Field, RawSection);
    ASSERT_NE(RawSection, InvalidSectionId);
    Relocation Implicit{RawSection,
                        Field,
                        llvm::MachO::ARM64_RELOC_UNSIGNED,
                        0,
                        0,
                        true,
                        ObjectFormat::MachO,
                        8};
    ASSERT_TRUE(Graph.addRelocation(Implicit));
    ASSERT_TRUE(layout(Graph, 0, 0x4000));
    ASSERT_TRUE(normalizeMachOEHFrame(Graph));
    EXPECT_TRUE(Graph.getRelocations().empty());
    const auto &Normalized = Graph.getSections()[RawSection];
    EXPECT_EQ(
        Internal::readSigned(Normalized.Content, Field, 8, Endianness::Little),
        static_cast<int64_t>(Graph.getSections()[0].Address + 4) -
            static_cast<int64_t>(Normalized.Address + Field));

    auto Duplicate = makeRawEHFrameGraph(0x8000, 0, Field, RawSection);
    ASSERT_NE(RawSection, InvalidSectionId);
    const auto Referenced = Duplicate.getEHFrameReferences().front();
    ASSERT_TRUE(Duplicate.addRelocation(
        Relocation{Referenced.Section, Referenced.Offset,
                   llvm::MachO::ARM64_RELOC_UNSIGNED, 0, 0, false,
                   ObjectFormat::MachO, 8}));
    EXPECT_FALSE(normalizeMachOEHFrame(Duplicate));
    EXPECT_EQ(Duplicate.getRelocations().size(), 1U);

    auto Moved = makeRawEHFrameGraph(0x8000, 0, Field, RawSection);
    ASSERT_NE(RawSection, InvalidSectionId);
    auto Other = Moved.addSymbol(Symbol{"_other", 0, 4, 0, false});
    ASSERT_TRUE(Other);
    Implicit.Section = RawSection;
    Implicit.Offset = Field;
    Implicit.Symbol = *Other;
    ASSERT_TRUE(Moved.addRelocation(Implicit));
    const_cast<std::vector<Symbol> &>(Moved.getSymbols())[*Other].Section =
        InvalidSectionId;
    EXPECT_FALSE(normalizeMachOEHFrame(Moved));
    EXPECT_EQ(Moved.getRelocations().size(), 1U);
  }

  // Reject a change that invalidates other patches.
  {
    struct Case {
      const char *Name;
      std::function<void(LinkGraph &)> Mutate;
    };
    const std::array<Case, 4> Cases{{
        {"invalid relocation symbol",
         [](LinkGraph &Graph) {
           const_cast<std::vector<Relocation> &>(Graph.getRelocations())[0]
               .Symbol = InvalidSymbolId;
         }},
        {"duplicate relocation offset",
         [](LinkGraph &Graph) {
           const_cast<std::vector<Relocation> &>(Graph.getRelocations())[1]
               .Offset = 0;
         }},
        {"overlapping relocation",
         [](LinkGraph &Graph) {
           const_cast<std::vector<Relocation> &>(Graph.getRelocations())[1]
               .Offset = 4;
         }},
        {"rebase outside content",
         [](LinkGraph &Graph) {
           const_cast<std::vector<Rebase> &>(Graph.getRebases())[0].Offset = 16;
         }},
    }};
    for (const auto &Test : Cases) {
      SCOPED_TRACE(Test.Name);
      auto Graph = makeCompactUnwindGraph(Target::AArch64, 0x02000000);
      ASSERT_TRUE(convertCompactUnwindToEHFrame(Graph));
      auto Data =
          Graph.addSection(Section{"__data", SectionKind::Data, 8, 16, 0, 0,
                                   std::vector<WasmEdge::Byte>(16)});
      ASSERT_TRUE(Data);
      for (const uint64_t Offset : {UINT64_C(0), UINT64_C(8)}) {
        ASSERT_TRUE(Graph.addRelocation(
            Relocation{*Data, Offset, llvm::MachO::ARM64_RELOC_UNSIGNED, 0, 0,
                       false, ObjectFormat::MachO, 8}));
      }
      ASSERT_TRUE(
          Graph.addRebase(Rebase{*Data, 0, 0, 0, 8, ObjectFormat::MachO}));
      Test.Mutate(Graph);
      const auto EH =
          std::find_if(Graph.getSections().begin(), Graph.getSections().end(),
                       [](const auto &Value) {
                         return Value.Purpose == SectionPurpose::EHFrame;
                       });
      ASSERT_NE(EH, Graph.getSections().end());
      const auto Before = EH->Content;
      EXPECT_FALSE(normalizeMachOEHFrame(Graph));
      EXPECT_EQ(EH->Content, Before);
      EXPECT_EQ(Graph.getRelocations().size(), 2U);
    }
  }
}

TEST(LinkerUnwindTest, ReportsFDEInitialLocationFields) {
  REQUIRE_LLVM_TARGET("arm64-apple-macosx");
  const auto Bytes = makeAArch64MachOEHFrameObject();
  const auto Object = makeMachOEHFrameObject(Bytes);
  ASSERT_NE(Object.Content, 0U);
  auto Parsed =
      llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
          llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                          Bytes.size()),
          "eh-frame.o"));
  ASSERT_TRUE(static_cast<bool>(Parsed));
  for (const auto &Section : (*Parsed)->sections()) {
    auto Name = getSectionName(Section);
    ASSERT_TRUE(static_cast<bool>(Name));
    if (*Name != "__eh_frame") {
      continue;
    }
    auto Content = Section.getContents();
    ASSERT_TRUE(static_cast<bool>(Content));
    const std::vector<WasmEdge::Byte> Frame(Content->bytes_begin(),
                                            Content->bytes_end());
    auto Fields = findMachOEHFrameFields(Frame, Target::AArch64);
    ASSERT_TRUE(Fields);
    ASSERT_EQ(Fields->size(), 1U);
    return;
  }
  FAIL() << "generated object has no EH frame section";
}

TEST(LinkerUnwindTest, ValidateCompactUnwind) {
  // Test the validation of compact unwind.
  //
  //   1.  Reject frames that change inside the function.
  //   2.  Reject records that do not start a function.
  //   3.  Validate all documented AArch64 modes.
  //   4.  Reject malformed frameless x86-64 encodings.
  //   5.  Reject a malformed frameless AArch64 encoding.

  // Reject frames that change inside the function.
  {
    for (const auto &[Architecture, Encoding] :
         std::array<std::pair<Target, uint32_t>, 7>{{
             {Target::AArch64, 0x02002000},
             {Target::AArch64, 0x0200400F},
             {Target::AArch64, 0x04000303},
             {Target::X86_64, 0x01000000},
             {Target::X86_64, 0x01040081},
             {Target::X86_64, 0x02360804},
             {Target::X86_64, 0x02020000},
         }}) {
      SCOPED_TRACE(Encoding);
      auto Valid = makeCompactUnwindGraph(Architecture, Encoding);
      EXPECT_TRUE(validateCompactUnwind(Valid));
      expectUnsupportedCompactUnwindRejectedAtomically(Architecture, Encoding);
    }

    std::vector<WasmEdge::Byte> Text(64);
    const std::array<WasmEdge::Byte, 5> Instruction{0x48, 0x81, 0xEC, 0x48,
                                                    0x38};
    std::copy(Instruction.begin(), Instruction.end(), Text.begin() + 2);
    auto Indirect = makeCompactUnwindGraph(Target::X86_64, 0x03056804, "_f0",
                                           std::move(Text));
    EXPECT_TRUE(validateCompactUnwind(Indirect));
    EXPECT_FALSE(convertCompactUnwindToEHFrame(Indirect));
    EXPECT_EQ(Indirect.getSections().size(), 1U);
  }

  // Reject records that do not start a function.
  {
    for (const auto &[Architecture, Encoding] :
         std::array<std::pair<Target, uint32_t>, 2>{{
             {Target::AArch64, 0x82000000},
             {Target::X86_64, 0x82010000},
         }}) {
      auto Graph = makeCompactUnwindGraph(Architecture, Encoding);
      EXPECT_FALSE(validateCompactUnwind(Graph));
      EXPECT_FALSE(reserveMachOUnwindInfo(Graph));
      expectUnsupportedCompactUnwindRejectedAtomically(Architecture, Encoding);
    }
  }

  // Validate all documented AArch64 modes.
  {
    for (const uint32_t Encoding :
         {UINT32_C(0x04000F1F), UINT32_C(0x02001001)}) {
      auto Graph = makeCompactUnwindGraph(Target::AArch64, Encoding);
      EXPECT_TRUE(validateCompactUnwind(Graph));
    }
  }

  // Reject malformed frameless x86-64 encodings.
  {
    for (const uint32_t Encoding :
         {UINT32_C(0x02001C00), UINT32_C(0x02000406), UINT32_C(0x03056804)}) {
      auto Graph = makeCompactUnwindGraph(Target::X86_64, Encoding);
      EXPECT_FALSE(validateCompactUnwind(Graph));
      EXPECT_EQ(Graph.getSections().size(), 1U);
    }
    auto Truncated = makeCompactUnwindGraph(Target::X86_64, 0x030E6804);
    EXPECT_FALSE(validateCompactUnwind(Truncated));
  }

  // Reject a malformed frameless AArch64 encoding.
  {
    auto Reserved = makeCompactUnwindGraph(Target::AArch64, 0x02001020);
    EXPECT_FALSE(validateCompactUnwind(Reserved));
  }
}

LinkGraph makeX86DwarfFallbackGraph(bool CompactRecord) {
  auto Existing = makeCompactUnwindGraph(Target::X86_64, 0x02010000);
  EXPECT_TRUE(convertCompactUnwindToEHFrame(Existing));
  const auto EH =
      std::find_if(Existing.getSections().begin(), Existing.getSections().end(),
                   [](const auto &Section) {
                     return Section.Purpose == SectionPurpose::EHFrame;
                   });
  EXPECT_NE(EH, Existing.getSections().end());

  LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::MachO);
  EXPECT_TRUE(Graph.beginInput("x86-dwarf.o"));
  auto Text = Graph.addSection(Section{"__text", SectionKind::Text, 1, 16, 0, 0,
                                       std::vector<WasmEdge::Byte>(16, 0xC3)});
  auto Frame = Graph.addSection(*EH);
  EXPECT_TRUE(Text && Frame);
  const auto Fields = findMachOEHFrameFields(EH->Content, Target::X86_64);
  EXPECT_TRUE(Fields && !Fields->empty());
  const uint64_t Field = Fields && !Fields->empty() ? *Fields->begin() : 8;
  auto Function = Graph.addSymbol(Symbol{"_f0", *Text, 0, 16, true, {}, true});
  auto FDE = Graph.addSymbol(Symbol{"fde", *Frame, Field - 8, 0, false});
  EXPECT_TRUE(Function && FDE);
  EXPECT_TRUE(Graph.addRelocation(
      Relocation{*Frame, Field, llvm::MachO::X86_64_RELOC_UNSIGNED, *Function,
                 0, false, ObjectFormat::MachO, 8}));
  if (CompactRecord) {
    EXPECT_TRUE(Graph.addCompactUnwind(
        CompactUnwindRecord{*Function, 16, 0x04000000, {}, {}, *FDE}));
  }
  return Graph;
}

// Run the Mach-O stages of the native linker from reservation to
// population, so EH frame normalization sits between the two.
void expectMachOUnwindStages(LinkGraph &Graph) {
  ASSERT_TRUE(reserveMachOUnwindInfo(Graph));
  ASSERT_TRUE(MachOWriter::layout(Graph));
  ASSERT_TRUE(normalizeMachOEHFrame(Graph));
  EXPECT_TRUE(Graph.getRelocations().empty());
  ASSERT_TRUE(applyRelocations(Graph));
  ASSERT_TRUE(populateMachOUnwindInfo(Graph));
}

TEST(LinkerUnwindTest, LargeEHFrame) {
  // Test FDE offsets that do not fit in the 24-bit hint of an encoding.
  //
  //   1.  Write no hint for a compact record with such an FDE.
  //   2.  Write no hint for a function with only such an FDE.

  constexpr uint64_t FDEOffset = UINT64_C(0x01000000);
  for (const bool HasRecord : {true, false}) {
    SCOPED_TRACE(HasRecord);
    LinkGraph Graph(Target::AArch64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Graph.beginInput("large-eh-frame.o"));
    auto Text = Graph.addSection(Section{"__text", SectionKind::Text, 4, 32, 0,
                                         0, std::vector<WasmEdge::Byte>(32),
                                         SectionPurpose::Default, 0x1000});
    std::vector<WasmEdge::Byte> Content(FDEOffset + 32);
    ASSERT_TRUE(Internal::writeUnsigned(Content, FDEOffset + 16, 8,
                                        Endianness::Little, 16));
    auto EH = Graph.addSection(Section{"__eh_frame", SectionKind::Unwind, 8,
                                       Content.size(), 0, 0, std::move(Content),
                                       SectionPurpose::EHFrame});
    ASSERT_TRUE(Text && EH);
    auto Compact = Graph.addSymbol(Symbol{"_f0", *Text, 0, 16, true, {}, true});
    auto Dwarf = Graph.addSymbol(Symbol{"_f1", *Text, 16, 16, true, {}, true});
    auto FDE = Graph.addSymbol(Symbol{"fde", *EH, FDEOffset, 0, false});
    ASSERT_TRUE(Compact && Dwarf && FDE);
    ASSERT_TRUE(Graph.addEHFrameReference(
        EHFrameReference{*EH, FDEOffset + 8, *Dwarf}));
    ASSERT_TRUE(Graph.addCompactUnwind(
        CompactUnwindRecord{*Compact, 16, 0x02000000, {}, {}, {}}));
    if (HasRecord) {
      ASSERT_TRUE(Graph.addCompactUnwind(
          CompactUnwindRecord{*Dwarf, 16, 0x03000000, {}, {}, *FDE}));
    }
    ASSERT_TRUE(reserveMachOUnwindInfo(Graph));
    ASSERT_TRUE(layout(Graph, 0x4000, 0x4000));
    ASSERT_TRUE(applyRelocations(Graph));
    ASSERT_TRUE(populateMachOUnwindInfo(Graph));
    const auto Unwind =
        std::find_if(Graph.getSections().begin(), Graph.getSections().end(),
                     [](const auto &Section) {
                       return Section.Purpose == SectionPurpose::UnwindInfo;
                     });
    ASSERT_NE(Unwind, Graph.getSections().end());
    // Both encodings are common, and a compressed page refers to their indexes.
    const auto &Info = Unwind->Content;
    const size_t Common = read32le(Info, 4);
    ASSERT_EQ(read32le(Info, 8), 2U);
    EXPECT_EQ(read32le(Info, Common), UINT32_C(0x03000000));
    EXPECT_EQ(read32le(Info, Common + 4), UINT32_C(0x02000000));
    const size_t Page = read32le(Info, read32le(Info, 20) + 4);
    ASSERT_EQ(read32le(Info, Page), 3U);
    const size_t Entries = Page + (read32le(Info, Page + 4) & 0xFFFF);
    EXPECT_EQ(read32le(Info, Entries) >> 24, 1U);
    EXPECT_EQ(read32le(Info, Entries + 4) >> 24, 0U);
  }
}

TEST(LinkerUnwindTest, X86DwarfFallback) {
  // Test x86-64 DWARF fallback records.
  //
  //   1.  Keep the FDE of a record through the Mach-O output.
  //   2.  Index relocated FDEs that have no record.
  //   3.  Accept an FDE that is connected by a relocation.
  //   4.  Reject a record without an exact FDE.

  // Keep the FDE of a record through the Mach-O output.
  {
    auto Graph = makeX86DwarfFallbackGraph(true);
    expectMachOUnwindStages(Graph);
  }

  // Index relocated FDEs that have no record.
  {
    auto Graph = makeX86DwarfFallbackGraph(false);
    ASSERT_TRUE(Graph.addCompactUnwind(CompactUnwindRecord{
        Graph.addSymbol(Symbol{"_f1", 0, 15, 1, true, {}, true}).value(),
        1,
        0x02010000,
        {},
        {},
        {}}));
    expectMachOUnwindStages(Graph);
    const auto Find = [&](SectionPurpose Purpose) {
      return std::find_if(Graph.getSections().begin(),
                          Graph.getSections().end(),
                          [Purpose](const auto &Section) {
                            return Section.Purpose == Purpose;
                          });
    };
    const auto EH = Find(SectionPurpose::EHFrame);
    const auto Info = Find(SectionPurpose::UnwindInfo);
    ASSERT_NE(EH, Graph.getSections().end());
    ASSERT_NE(Info, Graph.getSections().end());
    const auto Fields = findMachOEHFrameFields(EH->Content, Target::X86_64);
    ASSERT_TRUE(Fields && Fields->size() == 1U);
    const uint32_t Encoding =
        Internal::CompactUnwindX86DwarfMode |
        static_cast<uint32_t>(*Fields->begin() -
                              Internal::EHFrameRecordHeaderSize);
    bool Found = false;
    for (size_t Offset = 0; Offset + 4 <= Info->Content.size(); Offset += 4) {
      Found = Found || Internal::readUnsigned(Info->Content, Offset, 4,
                                              Endianness::Little)
                               .value_or(0) == Encoding;
    }
    EXPECT_TRUE(Found);
  }

  // Accept an FDE that is connected by a relocation.
  {
    auto Existing = makeCompactUnwindGraph(Target::X86_64, 0x02010000);
    ASSERT_TRUE(convertCompactUnwindToEHFrame(Existing));
    const auto EH =
        std::find_if(Existing.getSections().begin(),
                     Existing.getSections().end(), [](const auto &Section) {
                       return Section.Purpose == SectionPurpose::EHFrame;
                     });
    ASSERT_NE(EH, Existing.getSections().end());

    LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Graph.beginInput("x86-dwarf.o"));
    auto Text = Graph.addSection(Section{"__text", SectionKind::Text, 1, 16, 0,
                                         0, std::vector<WasmEdge::Byte>(16)});
    auto Frame = Graph.addSection(*EH);
    ASSERT_TRUE(Text && Frame);
    auto Function =
        Graph.addSymbol(Symbol{"_f0", *Text, 0, 16, true, {}, true});
    auto FDE = Graph.addSymbol(Symbol{"fde", *Frame, 16, 0, false});
    ASSERT_TRUE(Function && FDE);
    ASSERT_TRUE(Graph.addRelocation(
        Relocation{*Frame, 24, llvm::MachO::X86_64_RELOC_UNSIGNED, *Function, 0,
                   false, ObjectFormat::MachO, 8}));
    ASSERT_TRUE(Graph.addCompactUnwind(
        CompactUnwindRecord{*Function, 16, 0x04000000, {}, {}, *FDE}));
    EXPECT_TRUE(convertCompactUnwindToEHFrame(Graph));
  }

  // Reject a record without an exact FDE.
  {
    auto Graph = makeCompactUnwindGraph(Target::X86_64, 0x04000000);
    const auto Sections = Graph.getSections();
    EXPECT_FALSE(convertCompactUnwindToEHFrame(Graph));
    EXPECT_EQ(Graph.getSections().size(), Sections.size());
    EXPECT_EQ(Graph.getSections().front().Content, Sections.front().Content);
  }
}

TEST(LinkerUnwindTest, X86DwarfCompactRecord) {
  // Test x86-64 compact records with a DWARF mode.
  //
  //   1.  Connect a record to an FDE without a relocation.
  //   2.  Connect a record through the addend of the FDE.
  //   3.  Connect a record through each target form of the FDE.
  //   4.  Reject an FDE that is shorter than the record.
  //   5.  Reserve unwind data for an implicit FDE addend.
  //   6.  Link DWARF and compact unwind data together.

  REQUIRE_LLVM_TARGET("x86_64-apple-macosx");

  // Connect a record to an FDE without a relocation.
  {
    for (const bool Terminated : {true, false}) {
      SCOPED_TRACE(Terminated);
      const auto Fixture =
          makeX86MachOEHFrameFixture(true, false, false, true, Terminated);
      const auto Input = makeMachOEHFrameObject(Fixture.Bytes);
      ASSERT_TRUE(Input.Relocations.empty());
      const auto Terminator = Internal::findEHFrameTerminatorOffset(
          WasmEdge::Span<const WasmEdge::Byte>(Fixture.Bytes)
              .subspan(Input.Content, Input.Size));
      EXPECT_EQ(Terminator.has_value(), Terminated);
      auto Graph = ObjectReader::read(Fixture.Bytes, Target::X86_64);
      ASSERT_TRUE(Graph) << Graph.error().Message;
      ASSERT_EQ(Graph->getCompactUnwind().size(), 1U);
      EXPECT_EQ(Graph->getSymbols()[Graph->getCompactUnwind()[0].Function].Name,
                "_f1");
      ASSERT_EQ(Graph->getEHFrameReferences().size(), 1U);
      EXPECT_EQ(
          Graph->getSymbols()[Graph->getEHFrameReferences()[0].Symbol].Name,
          "_f1");
    }
  }

  // Connect a record through the addend of the FDE.
  {
    const auto Fixture =
        makeX86MachOEHFrameFixture(false, false, false, true, true, true);
    ASSERT_EQ(makeMachOEHFrameObject(Fixture.Bytes).Relocations.size(), 1U);
    auto Graph = ObjectReader::read(Fixture.Bytes, Target::X86_64);
    ASSERT_TRUE(Graph) << Graph.error().Message;
    ASSERT_EQ(Graph->getCompactUnwind().size(), 1U);
    const auto &Record = Graph->getCompactUnwind()[0];
    EXPECT_EQ(Graph->getSymbols()[Record.Function].Name, "_f1");
    ASSERT_TRUE(Record.FDE);
    ASSERT_EQ(Graph->getRelocations().size(), 1U);
    const auto &FDE = Graph->getRelocations().front();
    EXPECT_EQ(Graph->getSymbols()[FDE.Symbol].Name, "_f0");
    EXPECT_EQ(Graph->getSymbols()[*Record.FDE].Section, FDE.Section);
    EXPECT_EQ(Graph->getSymbols()[*Record.FDE].Offset +
                  Internal::EHFrameRecordHeaderSize,
              FDE.Offset);

    ASSERT_TRUE(reserveMachOUnwindInfo(*Graph));
    ASSERT_TRUE(MachOWriter::layout(*Graph));
    ASSERT_TRUE(normalizeMachOEHFrame(*Graph));
    ASSERT_TRUE(applyRelocations(*Graph));
    EXPECT_TRUE(populateMachOUnwindInfo(*Graph));
  }

  // Connect a record through each target form of the FDE.
  {
    struct Case {
      std::string_view Text;
      std::string_view FDETarget;
      std::string_view Function;
      bool External;
    };
    const std::array<Case, 2> Cases{{
        {".globl _f0\n_f0:\nret\n.globl _f1\n_f1:\nret\n"
         ".globl _f2\n_f2:\nret\n",
         "_f2-1", "_f1", true},
        {"Lf0:\nret\n.globl _f1\n_f1:\nret\n", "Lf0", "Lf0", false},
    }};
    for (const auto &Test : Cases) {
      SCOPED_TRACE(Test.FDETarget);
      std::string Assembly(".text\n");
      Assembly += Test.Text;
      Assembly += R"(
.section __TEXT,__eh_frame,coalesced,no_toc+strip_static_syms+live_support
.p2align 3
Lcie:
.long Lcie_end-Lcie-4
.long 0
.byte 1
.asciz "zR"
.byte 1
.byte 0x78
.byte 16
.byte 1
.byte 0x10
.p2align 3
Lcie_end:
Lfde:
.long Lfde_end-Lfde-4
.long Lfde+4-Lcie
.quad )";
      Assembly += Test.FDETarget;
      Assembly += R"(
.quad 1
.byte 0
.p2align 3
Lfde_end:
.long 0
.section __LD,__compact_unwind,regular,debug
.p2align 3
.quad )";
      Assembly += Test.Function;
      Assembly += R"(
.long 1
.long 0x04000000
.quad 0
.quad 0
)";
      const auto Bytes = makeAssemblyObject(llvm::Triple("x86_64-apple-macosx"),
                                            std::move(Assembly), {}, false);
      const auto EH = makeMachOEHFrameObject(Bytes);
      ASSERT_EQ(EH.Relocations.size(), 1U);
      const uint32_t Info = read32le(Bytes, EH.Relocations[0] + 4);
      EXPECT_EQ((Info >> 27) & 1U, Test.External ? 1U : 0U);
      auto Graph = ObjectReader::read(Bytes, Target::X86_64);
      ASSERT_TRUE(Graph) << Graph.error().Message;
      ASSERT_EQ(Graph->getCompactUnwind().size(), 1U);
      const auto &Record = Graph->getCompactUnwind()[0];
      ASSERT_TRUE(Record.FDE);
      const auto &Function = Graph->getSymbols()[Record.Function];
      EXPECT_EQ(Function.Offset, Test.External ? 1U : 0U);
    }
  }

  // Reject an FDE that is shorter than the record.
  {
    for (const uint32_t Length : {UINT32_C(1), UINT32_C(2)}) {
      SCOPED_TRACE(Length);
      const auto Fixture =
          makeX86MachOEHFrameFixture(false, false, false, true);
      auto Graph = ObjectReader::read(Fixture.Bytes, Target::X86_64);
      ASSERT_TRUE(Graph) << Graph.error().Message;
      ASSERT_EQ(Graph->getCompactUnwind().size(), 1U);
      auto &Record =
          const_cast<CompactUnwindRecord &>(Graph->getCompactUnwind().front());
      Record.Encoding = UINT32_C(0x01000000);
      Record.Length = Length;
      Record.FDE.reset();
      EXPECT_EQ(static_cast<bool>(convertCompactUnwindToEHFrame(*Graph)),
                Length == 1);

      auto Dwarf = ObjectReader::read(Fixture.Bytes, Target::X86_64);
      ASSERT_TRUE(Dwarf) << Dwarf.error().Message;
      ASSERT_EQ(Dwarf->getCompactUnwind().size(), 1U);
      auto &DwarfRecord =
          const_cast<CompactUnwindRecord &>(Dwarf->getCompactUnwind().front());
      ASSERT_TRUE(DwarfRecord.FDE);
      DwarfRecord.Length = Length;
      auto Native = *Dwarf;
      EXPECT_EQ(static_cast<bool>(convertCompactUnwindToEHFrame(*Dwarf)),
                Length == 1);
      EXPECT_EQ(static_cast<bool>(reserveMachOUnwindInfo(Native)), Length == 1);
    }
  }

  // Reserve unwind data for an implicit FDE addend.
  {
    const auto Fixture = makeX86MachOEHFrameFixture(false, false, false, true);
    auto Graph = ObjectReader::read(Fixture.Bytes, Target::X86_64);
    ASSERT_TRUE(Graph) << Graph.error().Message;
    const auto Find = [&](std::string_view Name) {
      return static_cast<SymbolId>(std::find_if(Graph->getSymbols().begin(),
                                                Graph->getSymbols().end(),
                                                [&](const auto &Symbol) {
                                                  return Symbol.Name == Name;
                                                }) -
                                   Graph->getSymbols().begin());
    };
    const SymbolId F0 = Find("_f0");
    const SymbolId F1 = Find("_f1");
    ASSERT_LT(F1, Graph->getSymbols().size());
    ASSERT_EQ(Graph->getSymbols()[F0].Section, Graph->getSymbols()[F1].Section);
    ASSERT_EQ(Graph->getRelocations().size(), 1U);
    auto &FDE = const_cast<Relocation &>(Graph->getRelocations().front());
    ASSERT_TRUE(FDE.AddendIsImplicit);
    ASSERT_EQ(FDE.Symbol, F1);
    FDE.Symbol = F0;
    auto &EH = const_cast<Section &>(Graph->getSections()[FDE.Section]);
    ASSERT_TRUE(Internal::writeUnsigned(
        EH.Content, FDE.Offset, 8, Endianness::Little,
        Graph->getSymbols()[F1].Offset - Graph->getSymbols()[F0].Offset));
    ASSERT_EQ(Graph->getCompactUnwind().size(), 1U);
    ASSERT_EQ(Graph->getCompactUnwind()[0].Function, F1);

    ASSERT_TRUE(reserveMachOUnwindInfo(*Graph));
    ASSERT_TRUE(MachOWriter::layout(*Graph));
    ASSERT_TRUE(normalizeMachOEHFrame(*Graph));
    ASSERT_TRUE(applyRelocations(*Graph));
    ASSERT_TRUE(populateMachOUnwindInfo(*Graph));
    const auto Unwind = std::find_if(
        Graph->getSections().begin(), Graph->getSections().end(),
        [](const auto &S) { return S.Purpose == SectionPurpose::UnwindInfo; });
    ASSERT_NE(Unwind, Graph->getSections().end());
    const auto CompactStarts = getMachOUnwindFunctionStarts(Unwind->Content);
    ASSERT_TRUE(CompactStarts);
    const auto &Function = Graph->getSymbols()[F1];
    EXPECT_NE(std::find(CompactStarts->begin(), CompactStarts->end(),
                        Graph->getSections()[Function.Section].Address +
                            Function.Offset),
              CompactStarts->end());
  }

  // Link DWARF and compact unwind data together.
  {
    const auto Fixture = makeX86MachOEHFrameFixture(true, false, true);
    const auto Input = makeMachOEHFrameObject(Fixture.Bytes);
    ASSERT_NE(Input.Content, 0U);
    ASSERT_TRUE(Input.Relocations.empty());
    auto Graph = ObjectReader::read(Fixture.Bytes, Target::X86_64);
    ASSERT_TRUE(Graph);
    ASSERT_EQ(Graph->getEHFrameReferences().size(), 1U);
    EXPECT_EQ(Graph->getSymbols()[Graph->getEHFrameReferences()[0].Symbol].Name,
              "_f0");
    ASSERT_EQ(Graph->getCompactUnwind().size(), 1U);
    EXPECT_EQ(Graph->getSymbols()[Graph->getCompactUnwind()[0].Function].Name,
              "_t0");

    ASSERT_TRUE(Graph->pruneUnreferencedMachOEHFrame());
    ASSERT_EQ(Graph->getEHFrameReferences().size(), 1U);
    EXPECT_EQ(Graph->getSymbols()[Graph->getEHFrameReferences()[0].Symbol].Name,
              "_f0");
    ASSERT_EQ(Graph->getCompactUnwind().size(), 1U);
    EXPECT_EQ(Graph->getSymbols()[Graph->getCompactUnwind()[0].Function].Name,
              "_t0");
    EXPECT_TRUE(std::any_of(Graph->getSections().begin(),
                            Graph->getSections().end(),
                            [](const auto &Section) {
                              return Section.Purpose == SectionPurpose::EHFrame;
                            }));
    ASSERT_TRUE(reserveMachOUnwindInfo(*Graph));
    ASSERT_TRUE(MachOWriter::layout(*Graph));
    ASSERT_TRUE(normalizeMachOEHFrame(*Graph));
    ASSERT_TRUE(validateMachOEHFrameCoverage(*Graph));
    const auto Starts = getMachOEHFrameStarts(*Graph, 0);
    ASSERT_TRUE(Starts);
    ASSERT_EQ(Starts->size(), 1U);
    const auto F0 =
        std::find_if(Graph->getSymbols().begin(), Graph->getSymbols().end(),
                     [](const auto &Symbol) { return Symbol.Name == "_f0"; });
    const auto T0 =
        std::find_if(Graph->getSymbols().begin(), Graph->getSymbols().end(),
                     [](const auto &Symbol) { return Symbol.Name == "_t0"; });
    ASSERT_NE(F0, Graph->getSymbols().end());
    ASSERT_NE(T0, Graph->getSymbols().end());
    const uint64_t F0Address =
        Graph->getSections()[F0->Section].Address + F0->Offset;
    const uint64_t T0Address =
        Graph->getSections()[T0->Section].Address + T0->Offset;
    EXPECT_NE(std::find(Starts->begin(), Starts->end(), F0Address),
              Starts->end());
    EXPECT_EQ(
        Graph->getSections()
                [Graph->getSymbols()[Graph->getCompactUnwind()[0].Function]
                     .Section]
                    .Address +
            Graph->getSymbols()[Graph->getCompactUnwind()[0].Function].Offset,
        T0Address);
    ASSERT_TRUE(applyRelocations(*Graph));
    ASSERT_TRUE(populateMachOUnwindInfo(*Graph));
    const auto Unwind = std::find_if(
        Graph->getSections().begin(), Graph->getSections().end(),
        [](const auto &S) { return S.Purpose == SectionPurpose::UnwindInfo; });
    ASSERT_NE(Unwind, Graph->getSections().end());
    const auto CompactStarts = getMachOUnwindFunctionStarts(Unwind->Content);
    ASSERT_TRUE(CompactStarts);
    EXPECT_NE(
        std::find(CompactStarts->begin(), CompactStarts->end(), T0Address),
        CompactStarts->end());

    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(MachOWriter::write(*Graph, Output));
    auto Object =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                            Bytes.size()),
            "mixed-x86_64.dylib"));
    ASSERT_TRUE(static_cast<bool>(Object));
    std::set<std::string> Sections;
    for (const auto &Section : (*Object)->sections()) {
      auto Name = getSectionName(Section);
      ASSERT_TRUE(static_cast<bool>(Name));
      Sections.emplace(Name->str());
    }
    EXPECT_TRUE(Sections.count("__eh_frame"));
    EXPECT_TRUE(Sections.count("__unwind_info"));
    EXPECT_FALSE(Sections.count("__compact_unwind"));
  }
}

} // namespace
