// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "LinkerCommonTestHelpers.h"
#include "LinkerTestHelpers.h"
#include "linker/byte_io.h"
#include "linker/elf_writer.h"
#include "linker/layout.h"
#include "linker/link_graph.h"
#include "linker/object_reader.h"
#include "linker/pe_writer.h"
#include "linker/relocation.h"

#include <gtest/gtest.h>

#include <llvm/BinaryFormat/COFF.h>
#include <llvm/BinaryFormat/MachO.h>
#include <llvm/Config/llvm-config.h>

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4267)
#endif
#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Object/MachO.h>
#include <llvm/Object/ObjectFile.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace {

using namespace WasmEdge::LLVM::Linker;

using namespace WasmEdge::LLVM::Test;

struct FailingRelocationCase {
  const char *Triple;
  Target Architecture;
  Endianness WrongEndian;
  uint32_t AbsoluteType;
  uint8_t Width;
  const char *Features;
};

[[maybe_unused]] std::string failingRelocationCaseName(
    const testing::TestParamInfo<FailingRelocationCase> &Info) {
  return getArchitectureName(Info.param.Architecture);
}

std::vector<WasmEdge::Byte> makeX86AssemblyObject(std::string Assembly) {
  return makeAssemblyObject(llvm::Triple("x86_64-unknown-linux-gnu"),
                            std::move(Assembly));
}

TEST(LinkerRelocationTest, RelocationField) {
  // Test relocation fields.
  //
  //   1.  Read and write the limits of unsigned values.
  //   2.  Read and write the limits of signed values.
  //   3.  Accept misaligned fields and reject invalid ranges.

  // Read and write the limits of unsigned values.
  {
    struct Case {
      uint8_t Width;
      uint64_t Maximum;
    };
    const std::array<Case, 4> Cases{
        {{1, UINT8_MAX}, {2, UINT16_MAX}, {4, UINT32_MAX}, {8, UINT64_MAX}}};
    for (const auto Endian : {Endianness::Little, Endianness::Big}) {
      for (const auto &Test : Cases) {
        for (const uint64_t Value : {UINT64_C(0), Test.Maximum}) {
          std::array<WasmEdge::Byte, 10> Bytes{};
          ASSERT_TRUE(
              Internal::writeUnsigned(Bytes, 1, Test.Width, Endian, Value));
          for (uint8_t I = 0; I < Test.Width; ++I) {
            EXPECT_EQ(Bytes[1 + I], Value == 0 ? 0 : 0xFF);
          }
          auto Read = Internal::readUnsigned(Bytes, 1, Test.Width, Endian);
          ASSERT_TRUE(Read);
          EXPECT_EQ(*Read, Value);
        }
      }
    }
    std::array<WasmEdge::Byte, 4> Bytes{};
    ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                        UINT32_C(0x12345678)));
    EXPECT_EQ(Bytes, (std::array<WasmEdge::Byte, 4>{0x78, 0x56, 0x34, 0x12}));
    ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Big,
                                        UINT32_C(0x12345678)));
    EXPECT_EQ(Bytes, (std::array<WasmEdge::Byte, 4>{0x12, 0x34, 0x56, 0x78}));
  }

  // Read and write the limits of signed values.
  {
    struct Case {
      uint8_t Width;
      int64_t Minimum;
      int64_t Maximum;
    };
    const std::array<Case, 4> Cases{{{1, INT8_MIN, INT8_MAX},
                                     {2, INT16_MIN, INT16_MAX},
                                     {4, INT32_MIN, INT32_MAX},
                                     {8, INT64_MIN, INT64_MAX}}};
    for (const auto &Test : Cases) {
      for (const auto Endian : {Endianness::Little, Endianness::Big}) {
        for (const auto Value : {Test.Minimum, Test.Maximum}) {
          std::array<WasmEdge::Byte, 10> Bytes{};
          ASSERT_TRUE(
              Internal::writeSigned(Bytes, 1, Test.Width, Endian, Value));
          for (uint8_t I = 0; I < Test.Width; ++I) {
            const bool SignByte =
                Endian == Endianness::Little ? I == Test.Width - 1 : I == 0;
            const uint8_t Expected = Value == Test.Minimum
                                         ? SignByte ? 0x80 : 0x00
                                     : SignByte ? 0x7F
                                                : 0xFF;
            EXPECT_EQ(Bytes[1 + I], Expected);
          }
          auto Read = Internal::readSigned(Bytes, 1, Test.Width, Endian);
          ASSERT_TRUE(Read);
          EXPECT_EQ(*Read, Value);
        }
      }
    }
  }

  // Accept misaligned fields and reject invalid ranges.
  {
    std::array<WasmEdge::Byte, 8> Bytes{};
    ASSERT_TRUE(Internal::writeUnsigned(Bytes, 1, 4, Endianness::Little,
                                        UINT32_C(0x12345678)));
    EXPECT_EQ(*Internal::readUnsigned(Bytes, 1, 4, Endianness::Little),
              UINT32_C(0x12345678));
    EXPECT_FALSE(Internal::readUnsigned(Bytes, 0, 3, Endianness::Little));
    EXPECT_FALSE(
        Internal::readUnsigned(Bytes, UINT64_MAX, 1, Endianness::Little));
    for (const uint8_t Width : std::array<uint8_t, 4>{1, 2, 4, 8}) {
      const uint64_t Offset = Bytes.size() - Width + 1;
      EXPECT_FALSE(
          Internal::readUnsigned(Bytes, Offset, Width, Endianness::Little));
      EXPECT_FALSE(Internal::readSigned(Bytes, Offset, Width, Endianness::Big));
      EXPECT_FALSE(
          Internal::writeUnsigned(Bytes, Offset, Width, Endianness::Little, 0));
      EXPECT_FALSE(
          Internal::writeSigned(Bytes, Offset, Width, Endianness::Big, 0));
    }
    EXPECT_FALSE(Internal::writeUnsigned(Bytes, 0, 1, Endianness::Little, 256));
    EXPECT_FALSE(Internal::writeSigned(Bytes, 0, 1, Endianness::Little, 128));
    EXPECT_FALSE(Internal::writeSigned(Bytes, 0, 1, Endianness::Little, -129));
    for (const uint8_t Width : std::array<uint8_t, 3>{1, 2, 4}) {
      const uint8_t Bits =
          static_cast<uint8_t>(static_cast<uint32_t>(Width) * 8U);
      EXPECT_FALSE(Internal::writeUnsigned(Bytes, 0, Width, Endianness::Little,
                                           UINT64_C(1) << Bits));
      const int64_t Maximum = (INT64_C(1) << (Bits - 1)) - 1;
      const int64_t Minimum = -(INT64_C(1) << (Bits - 1));
      EXPECT_FALSE(
          Internal::writeSigned(Bytes, 0, Width, Endianness::Big, Maximum + 1));
      EXPECT_FALSE(
          Internal::writeSigned(Bytes, 0, Width, Endianness::Big, Minimum - 1));
    }
  }
}

LinkGraph makeRelocationGraph(
    uint32_t Type, int64_t Addend, bool Implicit = false,
    uint64_t TargetAddress = 0x1100, uint64_t PatchAddress = 0x1000,
    ObjectFormat Format = ObjectFormat::ELF,
    std::vector<WasmEdge::Byte> Bytes = std::vector<WasmEdge::Byte>(24),
    Target TargetValue = Target::X86_64) {
  LinkGraph Graph(TargetValue, Endianness::Little);
  EXPECT_TRUE(Graph.beginInput("input.o"));
  auto Patch =
      Graph.addSection(Section{".text", SectionKind::Text, 1, Bytes.size(),
                               PatchAddress, 0, std::move(Bytes)});
  auto TargetSection = Graph.addSection(
      Section{".data", SectionKind::Data, 1, 1, TargetAddress, 0, {0}});
  EXPECT_TRUE(Patch && TargetSection);
  auto TargetSymbol =
      Graph.addSymbol(Symbol{"target", *TargetSection, 0, 1, false});
  EXPECT_TRUE(TargetSymbol);
  Relocation Value{*Patch, 1, Type, *TargetSymbol, Addend, Implicit, Format};
  Value.PatchSize = Type == 1 ? 8 : 4;
  EXPECT_TRUE(Graph.addRelocation(Value));
  return Graph;
}

TEST(LinkerRelocationTest, X86Absolute) {
  // Test x86-64 absolute relocations.
  //
  //   1.  Apply a relocation and record one rebase.
  //   2.  Reject a big-endian graph without a change to it.
  //   3.  Decode an implicit addend.

  // Apply a relocation and record one rebase.
  {
    auto Graph = makeRelocationGraph(1, 5);
    ASSERT_TRUE(applyRelocations(Graph));
    auto Value = Internal::readUnsigned(Graph.getSections()[0].Content, 1, 8,
                                        Endianness::Little);
    ASSERT_TRUE(Value);
    EXPECT_EQ(*Value, 0x1105U);
    ASSERT_EQ(Graph.getRebases().size(), 1U);
    EXPECT_EQ(Graph.getRebases()[0].Section, 0U);
    EXPECT_EQ(Graph.getRebases()[0].Offset, 1U);
    EXPECT_EQ(Graph.getRebases()[0].Width, 8U);
    EXPECT_EQ(Graph.getRebases()[0].Type, 1U);
    EXPECT_EQ(Graph.getRebases()[0].Format, ObjectFormat::ELF);
    const auto Snapshot = Graph;
    EXPECT_FALSE(applyRelocations(Graph));
    expectGraphStateEquals(Graph, Snapshot);
  }

  // Reject a big-endian graph without a change to it.
  {
    LinkGraph Graph(Target::X86_64, Endianness::Big);
    ASSERT_TRUE(Graph.beginInput("input.o"));
    auto DataSection = Graph.addSection(Section{
        ".data", SectionKind::Data, 1, 8, 0x1000, 0, {1, 2, 3, 4, 5, 6, 7, 8}});
    ASSERT_TRUE(DataSection);
    auto TargetSymbol =
        Graph.addSymbol(Symbol{"target", *DataSection, 0, 8, false});
    ASSERT_TRUE(TargetSymbol);
    ASSERT_TRUE(Graph.addRelocation(Relocation{
        *DataSection, 0, 1, *TargetSymbol, 0, false, ObjectFormat::ELF, 8}));
    const auto Content = Graph.getSections()[0].Content;
    EXPECT_FALSE(applyRelocations(Graph));
    EXPECT_EQ(Graph.getSections()[0].Content, Content);
    EXPECT_TRUE(Graph.getRebases().empty());
    EXPECT_FALSE(Graph.isRelocated());
  }

  // Decode an implicit addend.
  {
    std::vector<WasmEdge::Byte> Bytes(24);
    ASSERT_TRUE(
        Internal::writeSigned(WasmEdge::Span<WasmEdge::Byte>(Bytes).subspan(1),
                              0, 8, Endianness::Little, -5));
    auto Graph = makeRelocationGraph(1, 0, true, 0x1100, 0x1000,
                                     ObjectFormat::ELF, std::move(Bytes));
    ASSERT_TRUE(applyRelocations(Graph));
    auto Value = Internal::readUnsigned(Graph.getSections()[0].Content, 1, 8,
                                        Endianness::Little);
    ASSERT_TRUE(Value);
    EXPECT_EQ(*Value, 0x10FBU);
  }
}

LinkGraph makeELFRelocationGraph(
    Target Architecture, Endianness Endian, uint32_t Type, uint8_t Width,
    uint64_t TargetAddress, uint64_t PatchAddress = 0x1000, uint64_t Offset = 0,
    int64_t Addend = 0, bool Implicit = false,
    std::vector<WasmEdge::Byte> Bytes = std::vector<WasmEdge::Byte>(16),
    ObjectFormat Format = ObjectFormat::ELF) {
  LinkGraph Graph(Architecture, Endian, Format);
  EXPECT_TRUE(Graph.beginInput("input.o"));
  auto Patch =
      Graph.addSection(Section{".text", SectionKind::Text, 4, Bytes.size(),
                               PatchAddress, 0, std::move(Bytes)});
  auto TargetSection = Graph.addSection(
      Section{".data", SectionKind::Data, 1, 1, TargetAddress, 0, {0}});
  EXPECT_TRUE(Patch && TargetSection);
  auto TargetSymbol =
      Graph.addSymbol(Symbol{"target", *TargetSection, 0, 1, false});
  EXPECT_TRUE(TargetSymbol);
  EXPECT_TRUE(Graph.addRelocation(Relocation{
      *Patch, Offset, Type, *TargetSymbol, Addend, Implicit, Format, Width}));
  return Graph;
}

void expectRelocationFailure(LinkGraph Graph, std::string_view Message) {
  const auto Snapshot = Graph;
  auto Result = applyRelocations(Graph);
  ASSERT_FALSE(Result);
  EXPECT_EQ(Result.error().Message, Message);
  expectGraphStateEquals(Graph, Snapshot);
}

void moveTargetSymbolPastAddressSpace(LinkGraph &Graph) {
  auto &Sections = const_cast<std::vector<Section> &>(Graph.getSections());
  Sections[1].Address = UINT64_MAX;
  Sections[1].VirtualSize = 2;
  const_cast<std::vector<Symbol> &>(Graph.getSymbols()).back().Offset = 1;
}

TEST(LinkerRelocationTest, X86Overflow) {
  // Test x86-64 address overflow.
  //
  //   1.  Check absolute relocations for overflow and underflow.
  //   2.  Reject an overflow without a partial change to the graph.
  //   3.  Reject symbol and place addresses that overflow.
  //   4.  Reject addends and image-relative values that overflow.

  // Check absolute relocations for overflow and underflow.
  {
    for (const auto &[Address, Addend] :
         std::array<std::pair<uint64_t, int64_t>, 2>{
             {{0, -1}, {UINT64_MAX, 1}}}) {
      auto Graph = makeRelocationGraph(1, Addend, false, Address);
      const auto Content = Graph.getSections()[0].Content;
      EXPECT_FALSE(applyRelocations(Graph));
      EXPECT_EQ(Graph.getSections()[0].Content, Content);
      EXPECT_TRUE(Graph.getRebases().empty());
    }
  }

  // Reject an overflow without a partial change to the graph.
  {
    auto Graph = makeRelocationGraph(1, 5);
    auto FarSection = Graph.addSection(Section{
        ".far", SectionKind::Data, 1, 1, UINT64_C(0x8000000000000001), 0, {0}});
    ASSERT_TRUE(FarSection);
    auto SecondSymbol =
        Graph.addSymbol(Symbol{"second", *FarSection, 0, 1, false});
    ASSERT_TRUE(SecondSymbol);
    ASSERT_TRUE(Graph.addRelocation(Relocation{
        0, 12, 1, *SecondSymbol, INT64_MAX, false, ObjectFormat::ELF, 8}));
    const auto Snapshot = Graph;
    auto Result = applyRelocations(Graph);
    ASSERT_FALSE(Result);
    EXPECT_NE(Result.error().Message.find("overflows"), std::string::npos);
    EXPECT_TRUE(Result.error().Section);
    EXPECT_TRUE(Result.error().Symbol);
    EXPECT_TRUE(Result.error().RelocationType);
    EXPECT_TRUE(Result.error().Offset);
    expectGraphStateEquals(Graph, Snapshot);
  }

  // Reject symbol and place addresses that overflow.
  {
    auto Symbol = makeELFRelocationGraph(Target::X86_64, Endianness::Little,
                                         llvm::ELF::R_X86_64_64, 8, 0x2000);
    moveTargetSymbolPastAddressSpace(Symbol);
    expectRelocationFailure(std::move(Symbol), "symbol address overflows");
    expectRelocationFailure(makeELFRelocationGraph(Target::X86_64,
                                                   Endianness::Little,
                                                   llvm::ELF::R_X86_64_64, 8,
                                                   0x2000, UINT64_MAX, 1),
                            "relocation place overflows");
  }

  // Reject addends and image-relative values that overflow.
  {
    expectRelocationFailure(
        makeELFRelocationGraph(
            Target::X86_64, Endianness::Little,
            llvm::MachO::X86_64_RELOC_SIGNED_1, 4, 0x2000, 0x1000, 0, INT64_MIN,
            false, std::vector<WasmEdge::Byte>(16), ObjectFormat::MachO),
        "relocation addend overflows");
    expectRelocationFailure(
        makeELFRelocationGraph(Target::X86_64, Endianness::Little,
                               llvm::COFF::IMAGE_REL_AMD64_ADDR32NB, 4,
                               PEImageBase + UINT64_C(0x100000000), 0x1000, 0,
                               0, false, std::vector<WasmEdge::Byte>(16),
                               ObjectFormat::COFF),
        "absolute relocation overflows");
    expectRelocationFailure(
        makeELFRelocationGraph(Target::X86_64, Endianness::Little,
                               llvm::ELF::R_X86_64_64, 8, UINT64_MAX - 0xF,
                               0x1000, 0, 0x100),
        "absolute relocation overflows");
  }
}

TEST(LinkerRelocationTest, X86PCRelative) {
  // Test x86-64 PC-relative relocations.
  //
  //   1.  Check the limits of the signed range.
  //   2.  Apply explicit and implicit addends.
  //   3.  Apply an addend that brings a distant symbol into range.

  // Check the limits of the signed range.
  {
    struct Case {
      int64_t Displacement;
      bool Accepted;
    };
    const std::array<Case, 6> Cases{
        {{INT32_MIN, true},
         {INT32_MAX, true},
         {static_cast<int64_t>(INT32_MIN) - 1, false},
         {static_cast<int64_t>(INT32_MAX) + 1, false},
         {-256, true},
         {256, true}}};
    constexpr uint64_t PatchAddress = UINT64_C(0x100000000);
    constexpr uint64_t Place = PatchAddress + 1;
    for (const uint32_t Type : {2U, 4U}) {
      for (const auto &Test : Cases) {
        const uint64_t Target =
            Test.Displacement < 0
                ? Place - static_cast<uint64_t>(-Test.Displacement)
                : Place + static_cast<uint64_t>(Test.Displacement);
        auto Graph = makeRelocationGraph(Type, 0, false, Target, PatchAddress);
        auto Result = applyRelocations(Graph);
        EXPECT_EQ(static_cast<bool>(Result), Test.Accepted);
        if (Test.Accepted) {
          auto Value = Internal::readSigned(Graph.getSections()[0].Content, 1,
                                            4, Endianness::Little);
          ASSERT_TRUE(Value);
          EXPECT_EQ(*Value, Test.Displacement);
        }
      }
    }
  }

  // Apply explicit and implicit addends.
  {
    struct Case {
      uint32_t Type;
      int64_t Addend;
      bool Implicit;
      uint64_t Target;
      int32_t Expected;
    };
    const std::array<Case, 4> Cases{{{2, -4, false, 0x1100, 0xFB},
                                     {4, -4, false, 0x0F00, -0x105},
                                     {2, 0, true, 0x1100, 0xFB},
                                     {4, 0, true, 0x0F00, -0x105}}};
    for (const auto &Test : Cases) {
      auto Graph = [&] {
        std::vector<WasmEdge::Byte> Bytes(24);
        if (Test.Implicit) {
          EXPECT_TRUE(Internal::writeSigned(
              WasmEdge::Span<WasmEdge::Byte>(Bytes).subspan(1), 0, 4,
              Endianness::Little, -4));
        }
        return makeRelocationGraph(Test.Type, Test.Addend, Test.Implicit,
                                   Test.Target, 0x1000, ObjectFormat::ELF,
                                   std::move(Bytes));
      }();
      ASSERT_TRUE(applyRelocations(Graph));
      auto Value = Internal::readSigned(Graph.getSections()[0].Content, 1, 4,
                                        Endianness::Little);
      ASSERT_TRUE(Value);
      EXPECT_EQ(*Value, Test.Expected);
    }
  }

  // Apply an addend that brings a distant symbol into range.
  {
    auto Graph = makeELFRelocationGraph(
        Target::X86_64, Endianness::Little, llvm::ELF::R_X86_64_PC32, 4,
        UINT64_C(0x8000000000001000), 0x1000, 0, INT64_MIN, false,
        std::vector<WasmEdge::Byte>(16, 0xFF));
    ASSERT_TRUE(applyRelocations(Graph));
    EXPECT_EQ(Internal::readSigned(Graph.getSections()[0].Content, 0, 4,
                                   Endianness::Little),
              0);
    EXPECT_TRUE(Graph.getRebases().empty());
  }
}

TEST(LinkerRelocationTest, AppliesMachOSignedSuffixBiasExactly) {
  struct Case {
    uint32_t Type;
    int64_t Suffix;
  };
  const std::array<Case, 4> Cases{{
      {llvm::MachO::X86_64_RELOC_SIGNED, 0},
      {llvm::MachO::X86_64_RELOC_SIGNED_1, 1},
      {llvm::MachO::X86_64_RELOC_SIGNED_2, 2},
      {llvm::MachO::X86_64_RELOC_SIGNED_4, 4},
  }};
  for (const auto &Test : Cases) {
    for (const uint64_t Target : {UINT64_C(0x1100), UINT64_C(0x0F00)}) {
      LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::MachO);
      ASSERT_TRUE(Graph.beginInput("signed.o"));
      auto Patch = Graph.addSection(
          Section{"__text", SectionKind::Text, 1, 4, 0x1000, 0, {0, 0, 0, 0}});
      auto TargetSection = Graph.addSection(
          Section{"__target", SectionKind::Text, 1, 1, Target, 0, {0}});
      ASSERT_TRUE(Patch && TargetSection);
      auto TargetSymbol =
          Graph.addSymbol(Symbol{"_target", *TargetSection, 0, 1, false});
      ASSERT_TRUE(TargetSymbol);
      ASSERT_TRUE(
          Graph.addRelocation(Relocation{*Patch, 0, Test.Type, *TargetSymbol, 0,
                                         true, ObjectFormat::MachO, 4}));
      ASSERT_TRUE(applyRelocations(Graph));
      auto Value = Internal::readSigned(Graph.getSections()[*Patch].Content, 0,
                                        4, Endianness::Little);
      ASSERT_TRUE(Value);
      EXPECT_EQ(*Value, static_cast<int64_t>(Target) - 0x1000 - 4)
          << Test.Suffix;

      LinkGraph Explicit(Target::X86_64, Endianness::Little,
                         ObjectFormat::MachO);
      ASSERT_TRUE(Explicit.beginInput("explicit-signed.o"));
      auto ExplicitPatch = Explicit.addSection(
          Section{"__text", SectionKind::Text, 1, 4, 0x1000, 0, {0, 0, 0, 0}});
      auto ExplicitTarget = Explicit.addSection(
          Section{"__target", SectionKind::Text, 1, 1, Target, 0, {0}});
      ASSERT_TRUE(ExplicitPatch && ExplicitTarget);
      auto ExplicitSymbol =
          Explicit.addSymbol(Symbol{"_target", *ExplicitTarget, 0, 1, false});
      ASSERT_TRUE(ExplicitSymbol);
      ASSERT_TRUE(Explicit.addRelocation(
          Relocation{*ExplicitPatch, 0, Test.Type, *ExplicitSymbol, 7, false,
                     ObjectFormat::MachO, 4}));
      ASSERT_TRUE(applyRelocations(Explicit));
      auto ExplicitValue =
          Internal::readSigned(Explicit.getSections()[*ExplicitPatch].Content,
                               0, 4, Endianness::Little);
      ASSERT_TRUE(ExplicitValue);
      EXPECT_EQ(*ExplicitValue,
                static_cast<int64_t>(Target) + 7 - 0x1000 - 4 - Test.Suffix);
    }
  }
}

TEST(LinkerRelocationTest, X86GeneratedObject) {
  // Test relocations in generated x86-64 objects.
  //
  //   1.  Read, lay out, and relocate an ELF object.
  //   2.  Read, lay out, and relocate Mach-O and COFF objects.
  //   3.  Apply the Mach-O signed relocation with a suffix.
  //   4.  Apply the ELF PC32 and PLT32 relocations.

  // Read, lay out, and relocate an ELF object.
  {
    const auto Object = makeX86ELFReaderFixture();
    ASSERT_EQ(Object.size(), 848U);
    auto Graph = ObjectReader::read(Object, Target::X86_64);
    ASSERT_TRUE(Graph) << Graph.error().Message;
    ASSERT_TRUE(layout(*Graph, 0x1000));
    ASSERT_TRUE(applyRelocations(*Graph));
    const auto Text = std::find_if(
        Graph->getSections().begin(), Graph->getSections().end(),
        [](const Section &Value) { return Value.Name == ".text"; });
    ASSERT_NE(Text, Graph->getSections().end());
    ASSERT_GE(Text->Content.size(), 7U);
    EXPECT_EQ(Text->Content[1], 0x8DU);
    auto Displacement =
        Internal::readSigned(Text->Content, 3, 4, Endianness::Little);
    ASSERT_TRUE(Displacement);
    const auto &Relocation = Graph->getRelocations()[0];
    const auto &Symbol = Graph->getSymbols()[Relocation.Symbol];
    EXPECT_EQ(
        *Displacement,
        static_cast<int64_t>(Graph->getSections()[Symbol.Section].Address +
                             Symbol.Offset) -
            static_cast<int64_t>(Text->Address + Relocation.Offset) - 4);
  }

  REQUIRE_LLVM_TARGET("x86_64-apple-macosx");

  // Read, lay out, and relocate Mach-O and COFF objects.
  {
    struct Case {
      const char *Triple;
      ObjectFormat Format;
      uint32_t Type;
    };
    const std::array<Case, 2> Cases{
        {{"x86_64-apple-macosx", ObjectFormat::MachO, 1},
         {"x86_64-pc-windows-msvc", ObjectFormat::COFF, 4}}};
    for (const auto &Test : Cases) {
      SCOPED_TRACE(Test.Triple);
      const llvm::Triple Triple(Test.Triple);
      auto Graph = ObjectReader::read(makeObject(Triple), Target::X86_64);
      ASSERT_TRUE(Graph);
      ASSERT_EQ(Graph->getRelocations().size(), 1U);
      EXPECT_EQ(Graph->getRelocations()[0].Format, Test.Format);
      EXPECT_EQ(Graph->getRelocations()[0].Type, Test.Type);
      EXPECT_EQ(Graph->getRelocations()[0].PatchSize, 4U);
      ASSERT_TRUE(layout(*Graph, 0x1000));
      const auto &Relocation = Graph->getRelocations()[0];
      const auto &Symbol = Graph->getSymbols()[Relocation.Symbol];
      const int64_t S = static_cast<int64_t>(
          Graph->getSections()[Symbol.Section].Address + Symbol.Offset);
      const int64_t P = static_cast<int64_t>(
          Graph->getSections()[Relocation.Section].Address + Relocation.Offset);
      auto Before =
          Internal::readSigned(Graph->getSections()[Relocation.Section].Content,
                               Relocation.Offset, 4, Endianness::Little);
      ASSERT_TRUE(Before);
      ASSERT_TRUE(applyRelocations(*Graph));
      auto After =
          Internal::readSigned(Graph->getSections()[Relocation.Section].Content,
                               Relocation.Offset, 4, Endianness::Little);
      ASSERT_TRUE(After);
      EXPECT_EQ(*After, S + *Before - P - 4);
    }
  }

  // Apply the Mach-O signed relocation with a suffix.
  {
    const auto Original = makeObject(llvm::Triple("x86_64-apple-macosx"));
    auto Parsed =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Original.data()),
                            Original.size()),
            "signed.o"));
    ASSERT_TRUE(static_cast<bool>(Parsed));
    const auto *MachO =
        llvm::dyn_cast<llvm::object::MachOObjectFile>(&**Parsed);
    ASSERT_NE(MachO, nullptr);
    size_t RelocationOffset = 0;
    for (const auto &Section : MachO->sections()) {
      if (Section.relocation_begin() == Section.relocation_end()) {
        continue;
      }
      const auto Ref = Section.relocation_begin()->getRawDataRefImpl();
      llvm::object::DataRefImpl SectionRef;
      SectionRef.d.a = Ref.d.a;
      RelocationOffset = MachO->getSection64(SectionRef).reloff + Ref.d.b * 8;
      break;
    }
    ASSERT_NE(RelocationOffset, 0U);
    for (const uint32_t Type : {llvm::MachO::X86_64_RELOC_SIGNED_1,
                                llvm::MachO::X86_64_RELOC_SIGNED_2,
                                llvm::MachO::X86_64_RELOC_SIGNED_4}) {
      auto Object = Original;
      const uint32_t Word = read32le(Object, RelocationOffset + 4);
      write32le(Object, RelocationOffset + 4,
                (Word & UINT32_C(0x0FFFFFFF)) | (Type << 28));
      auto Graph = ObjectReader::read(Object, Target::X86_64);
      ASSERT_TRUE(Graph) << Type;
      ASSERT_EQ(Graph->getRelocations().size(), 1U);
      EXPECT_EQ(Graph->getRelocations()[0].Type, Type);
      ASSERT_TRUE(layout(*Graph, 0, 4096));
      const auto Relocation = Graph->getRelocations()[0];
      ASSERT_TRUE(applyRelocations(*Graph));
      const auto &Symbol = Graph->getSymbols()[Relocation.Symbol];
      const uint64_t S =
          Graph->getSections()[Symbol.Section].Address + Symbol.Offset;
      const uint64_t P =
          Graph->getSections()[Relocation.Section].Address + Relocation.Offset;
      auto Value =
          Internal::readSigned(Graph->getSections()[Relocation.Section].Content,
                               Relocation.Offset, 4, Endianness::Little);
      ASSERT_TRUE(Value);
      EXPECT_EQ(*Value, static_cast<int64_t>(S) - static_cast<int64_t>(P) - 4);
    }
  }

  // Apply the ELF PC32 and PLT32 relocations.
  {
    auto Graph = ObjectReader::read(
        makeX86AssemblyObject(
            ".data\n.globl target_data\ntarget_data:\n.quad 0\n"
            ".globl absolute\nabsolute:\n.quad target_data + 5\n"
            ".text\n.globl caller\ncaller:\n"
            "movl target_data(%rip), %eax\ncall target_func\nret\n"
            ".section .text.target,\"ax\",@progbits\n"
            ".globl target_func\ntarget_func:\nret\n"),
        Target::X86_64);
    ASSERT_TRUE(Graph);
    ASSERT_EQ(Graph->getRelocations().size(), 3U);
    std::array<bool, 3> Seen{};
    for (const auto &Relocation : Graph->getRelocations()) {
      ASSERT_TRUE(Relocation.Type == 1 || Relocation.Type == 2 ||
                  Relocation.Type == 4);
      Seen[Relocation.Type == 1 ? 0 : Relocation.Type == 2 ? 1 : 2] = true;
      EXPECT_EQ(Relocation.Format, ObjectFormat::ELF);
      EXPECT_EQ(Relocation.PatchSize, Relocation.Type == 1 ? 8U : 4U);
      EXPECT_FALSE(Relocation.AddendIsImplicit);
      EXPECT_EQ(Relocation.Addend, Relocation.Type == 1 ? 5 : -4);
    }
    EXPECT_EQ(Seen, (std::array<bool, 3>{true, true, true}));
    ASSERT_TRUE(layout(*Graph, 0x1000));
    struct ExpectedPatch {
      SectionId Section;
      uint64_t Offset;
      uint8_t Width;
      uint64_t Bits;
    };
    std::vector<ExpectedPatch> Expected;
    for (const auto &Relocation : Graph->getRelocations()) {
      const auto &Symbol = Graph->getSymbols()[Relocation.Symbol];
      const uint64_t S =
          Graph->getSections()[Symbol.Section].Address + Symbol.Offset;
      const uint64_t P =
          Graph->getSections()[Relocation.Section].Address + Relocation.Offset;
      Expected.push_back(
          ExpectedPatch{Relocation.Section, Relocation.Offset,
                        static_cast<uint8_t>(Relocation.Type == 1 ? 8 : 4),
                        Relocation.Type == 1
                            ? S + static_cast<uint64_t>(Relocation.Addend)
                            : static_cast<uint32_t>(static_cast<int64_t>(S) +
                                                    Relocation.Addend -
                                                    static_cast<int64_t>(P))});
    }
    ASSERT_TRUE(applyRelocations(*Graph));
    for (const auto &Patch : Expected) {
      auto Value =
          Internal::readUnsigned(Graph->getSections()[Patch.Section].Content,
                                 Patch.Offset, Patch.Width, Endianness::Little);
      ASSERT_TRUE(Value);
      EXPECT_EQ(*Value, Patch.Bits);
    }
    ASSERT_EQ(Graph->getRebases().size(), 1U);
    EXPECT_EQ(Graph->getRebases()[0].Width, 8U);
  }
}

void expectGeneratedRebaseOverlapRejected(Target Architecture,
                                          Endianness Endian, uint32_t Type,
                                          uint8_t Width) {
  auto Graph =
      makeELFRelocationGraph(Architecture, Endian, Type, Width, 0x2000);
  ASSERT_TRUE(Graph.addRebase(Rebase{0, 0, Type, 0, Width}));
  const auto Snapshot = Graph;
  EXPECT_FALSE(applyRelocations(Graph));
  expectGraphStateEquals(Graph, Snapshot);
}

TEST(LinkerRelocationTest, RebaseOverlap) {
  // Test overlapping rebases.
  //
  //   1.  Reject an x86-64 relocation whose rebase overlaps.
  //   2.  Reject an ARM relocation whose rebase overlaps.
  //   3.  Reject an AArch64 relocation whose rebase overlaps.
  //   4.  Reject a RISC-V relocation whose rebase overlaps.
  //   5.  Reject an s390x relocation whose rebase overlaps.

  // Reject an x86-64 relocation whose rebase overlaps.
  {
    auto Graph = makeRelocationGraph(1, 5);
    ASSERT_TRUE(Graph.addRebase(Rebase{0, 4, 1, 0, 8}));
    const auto Snapshot = Graph;
    EXPECT_FALSE(applyRelocations(Graph));
    expectGraphStateEquals(Graph, Snapshot);
  }

  // Reject an ARM relocation whose rebase overlaps.
  {
    expectGeneratedRebaseOverlapRejected(Target::ARM, Endianness::Little, 2, 4);
  }

  // Reject an AArch64 relocation whose rebase overlaps.
  {
    expectGeneratedRebaseOverlapRejected(Target::AArch64, Endianness::Little,
                                         0x101, 8);
  }

  // Reject a RISC-V relocation whose rebase overlaps.
  {
    expectGeneratedRebaseOverlapRejected(Target::RISCV64, Endianness::Little, 2,
                                         8);
  }

  // Reject an s390x relocation whose rebase overlaps.
  {
    expectGeneratedRebaseOverlapRejected(Target::S390X, Endianness::Big, 22, 8);
  }
}

TEST(LinkerRelocationTest, RejectsInvalidGraph) {
  auto InvalidSection = makeRelocationGraph(2, -4);
  const_cast<std::vector<Relocation> &>(InvalidSection.getRelocations())[0]
      .Section = InvalidSectionId;
  EXPECT_FALSE(applyRelocations(InvalidSection));

  auto InvalidSymbol = makeRelocationGraph(2, -4);
  const_cast<std::vector<Relocation> &>(InvalidSymbol.getRelocations())[0]
      .Symbol = InvalidSymbolId;
  EXPECT_FALSE(applyRelocations(InvalidSymbol));

  auto UnsupportedType = makeRelocationGraph(2, 0);
  auto &UnsupportedTypeValue = const_cast<std::vector<Relocation> &>(
      UnsupportedType.getRelocations())[0];
  UnsupportedTypeValue.Type = 0xFFFF;
  auto UnsupportedTypeResult = applyRelocations(UnsupportedType);
  ASSERT_FALSE(UnsupportedTypeResult);
  EXPECT_EQ(UnsupportedTypeResult.error().Kind, DiagnosticKind::Malformed);
  auto UnsupportedFormat = makeRelocationGraph(2, -4);
  const_cast<std::vector<Relocation> &>(UnsupportedFormat.getRelocations())[0]
      .Format = ObjectFormat::COFF;
  EXPECT_FALSE(applyRelocations(UnsupportedFormat));
}

TEST(LinkerRelocationTest, X86Gotpcrelx) {
  // Test x86-64 GOTPCRELX relaxation.
  //
  //   1.  Relax a load of a defined symbol.
  //   2.  Validate the instruction and the addend.
  //   3.  Relax an indirect call and an indirect jump.
  //   4.  Relax indirect branches above 4 GiB.
  //   5.  Reject a branch displacement that overflows.

  // Relax a load of a defined symbol.
  {
    std::vector<WasmEdge::Byte> Content(24);
    Content[0] = 0x48;
    Content[1] = 0x8B;
    Content[2] = 0x05;
    auto Graph = makeRelocationGraph(42, -4, false, 0x1100, 0x1000,
                                     ObjectFormat::ELF, std::move(Content));
    auto &RelocationValue =
        const_cast<std::vector<Relocation> &>(Graph.getRelocations())[0];
    RelocationValue.PatchSize = 4;
    RelocationValue.Offset = 3;
    ASSERT_TRUE(applyRelocations(Graph));
    EXPECT_EQ(Graph.getSections()[0].Content[1], 0x8DU);
    auto Value = Internal::readSigned(Graph.getSections()[0].Content, 3, 4,
                                      Endianness::Little);
    ASSERT_TRUE(Value);
    EXPECT_EQ(*Value, 0xF9);
  }

  // Validate the instruction and the addend.
  {
    struct Case {
      uint32_t Type;
      int64_t Addend;
      std::array<WasmEdge::Byte, 3> Prefix;
      uint64_t Offset;
      bool Accepted;
    };
    const std::array<Case, 7> Cases{{
        {41, -4, {0, 0x8B, 0x05}, 3, true},
        {42, -4, {0x48, 0x8B, 0x05}, 3, true},
        {42, 0, {0x48, 0x8B, 0x05}, 3, false},
        {42, -4, {0x48, 0x89, 0x05}, 3, false},
        {42, -4, {0x48, 0x8B, 0x04}, 3, false},
        {42, -4, {0x90, 0x8B, 0x05}, 3, false},
        {41, -4, {0x8B, 0x05, 0x90}, 2, true},
    }};
    for (const auto &Test : Cases) {
      std::vector<WasmEdge::Byte> Bytes(24);
      std::copy(Test.Prefix.begin(), Test.Prefix.end(), Bytes.begin());
      auto Graph =
          makeRelocationGraph(Test.Type, Test.Addend, false, 0x1100, 0x1000,
                              ObjectFormat::ELF, std::move(Bytes));
      auto &RelocationValue =
          const_cast<std::vector<Relocation> &>(Graph.getRelocations())[0];
      RelocationValue.Offset = Test.Offset;
      RelocationValue.PatchSize = 4;
      EXPECT_EQ(static_cast<bool>(applyRelocations(Graph)), Test.Accepted);
    }
  }

  // Relax an indirect call and an indirect jump.
  {
    struct Case {
      WasmEdge::Byte ModRM;
      std::array<WasmEdge::Byte, 6> ExpectedPrefixAndPatch;
    };
    const std::array<Case, 2> Cases{{
        {0x15, {0x67, 0xE8, 0xFA, 0x00, 0x00, 0x00}},
        {0x25, {0xE9, 0xFB, 0x00, 0x00, 0x00, 0x90}},
    }};
    for (const auto &Test : Cases) {
      std::vector<WasmEdge::Byte> Bytes(24);
      Bytes[0] = 0xFF;
      Bytes[1] = Test.ModRM;
      auto Graph = makeRelocationGraph(41, -4, false, 0x1100, 0x1000,
                                       ObjectFormat::ELF, std::move(Bytes));
      auto &RelocationValue =
          const_cast<std::vector<Relocation> &>(Graph.getRelocations())[0];
      RelocationValue.Offset = 2;
      RelocationValue.PatchSize = 4;
      ASSERT_TRUE(applyRelocations(Graph));
      EXPECT_TRUE(std::equal(Test.ExpectedPrefixAndPatch.begin(),
                             Test.ExpectedPrefixAndPatch.end(),
                             Graph.getSections()[0].Content.begin()));
    }
  }

  // Relax indirect branches above 4 GiB.
  {
    struct Case {
      WasmEdge::Byte ModRM;
      std::array<WasmEdge::Byte, 6> Expected;
    };
    const std::array<Case, 2> Cases{{
        {0x15, {0x67, 0xE8, 0xFA, 0x00, 0x00, 0x00}},
        {0x25, {0xE9, 0xFB, 0x00, 0x00, 0x00, 0x90}},
    }};
    for (const auto &Test : Cases) {
      std::vector<WasmEdge::Byte> Bytes(24);
      Bytes[0] = 0xFF;
      Bytes[1] = Test.ModRM;
      auto Graph = makeRelocationGraph(41, -4, false, UINT64_C(0x100000100),
                                       UINT64_C(0x100000000), ObjectFormat::ELF,
                                       std::move(Bytes));
      auto &RelocationValue =
          const_cast<std::vector<Relocation> &>(Graph.getRelocations())[0];
      RelocationValue.Offset = 2;
      RelocationValue.PatchSize = 4;
      ASSERT_TRUE(applyRelocations(Graph));
      EXPECT_TRUE(std::equal(Test.Expected.begin(), Test.Expected.end(),
                             Graph.getSections()[0].Content.begin()));
    }
  }

  // Reject a branch displacement that overflows.
  {
    std::vector<WasmEdge::Byte> Bytes(24);
    Bytes[0] = 0xFF;
    Bytes[1] = 0x15;
    auto Graph =
        makeRelocationGraph(41, -4, false, UINT64_C(0x80001007), 0x1000,
                            ObjectFormat::ELF, std::move(Bytes));
    auto &RelocationValue =
        const_cast<std::vector<Relocation> &>(Graph.getRelocations())[0];
    RelocationValue.Offset = 2;
    RelocationValue.PatchSize = 4;
    EXPECT_FALSE(applyRelocations(Graph));
  }
}

TEST(LinkerRelocationTest, RejectsMutationAndLayoutAfterRelocation) {
  auto Graph = makeRelocationGraph(2, -4);
  auto EHFrame = Graph.addSection(
      Section{".eh_frame", SectionKind::Unwind, 8, 8, 0, 0,
              std::vector<WasmEdge::Byte>(8), SectionPurpose::EHFrame});
  ASSERT_TRUE(EHFrame);
  ASSERT_TRUE(applyRelocations(Graph));
  const auto ExpectRelocated = [](const auto &Result) {
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message, "link graph relocations already applied");
  };
  ExpectRelocated(Graph.beginInput("again.o"));
  ExpectRelocated(Graph.addSection(Section{"new", SectionKind::Data, 1, 0}));
  ExpectRelocated(Graph.addSymbol(Symbol{"new", 0, 0, 0, false}));
  ExpectRelocated(Graph.addRelocation(Relocation{0, 8, 2, 0, -4}));
  ExpectRelocated(Graph.addRebase(Rebase{0, 8, 1, 0, 8}));
  const auto EHFrameReferences = Graph.getEHFrameReferences();
  ExpectRelocated(Graph.addEHFrameReference(EHFrameReference{*EHFrame, 0, 0}));
  EXPECT_EQ(Graph.getEHFrameReferences().size(), EHFrameReferences.size());
  ExpectRelocated(Graph.setSectionAddress(0, 3));
  ExpectRelocated(Graph.setSectionFileOffset(0, 3));
  auto LayoutResult = layout(Graph);
  ASSERT_FALSE(LayoutResult);
  EXPECT_EQ(LayoutResult.error().Message, "cannot layout relocated link graph");
}

void setTargetThumb(LinkGraph &Graph, bool Thumb = true) {
  ASSERT_FALSE(Graph.getSymbols().empty());
  const_cast<Symbol &>(Graph.getSymbols().back()).Thumb = Thumb;
}

TEST(LinkerRelocationTest, ARMData) {
  // Test ARM data relocations.
  //
  //   1.  Apply data relocations and keep the top bit of PREL31.
  //   2.  Add the Thumb bit to the address of a function.

  // Apply data relocations and keep the top bit of PREL31.
  {
    auto Absolute = makeELFRelocationGraph(
        Target::ARM, Endianness::Little, 2, 4, 0x2000, 0x1000, 0, 0, true, [] {
          std::vector<WasmEdge::Byte> Bytes(16);
          EXPECT_TRUE(
              Internal::writeSigned(Bytes, 0, 4, Endianness::Little, -4));
          return Bytes;
        }());
    ASSERT_TRUE(applyRelocations(Absolute));
    EXPECT_EQ(*Internal::readUnsigned(Absolute.getSections()[0].Content, 0, 4,
                                      Endianness::Little),
              0x1FFCU);
    ASSERT_EQ(Absolute.getRebases().size(), 1U);
    EXPECT_EQ(Absolute.getRebases()[0].Width, 4U);

    auto Relative = makeELFRelocationGraph(Target::ARM, Endianness::Little, 3,
                                           4, 0x0F00, 0x1000, 0, 4);
    ASSERT_TRUE(applyRelocations(Relative));
    EXPECT_EQ(*Internal::readSigned(Relative.getSections()[0].Content, 0, 4,
                                    Endianness::Little),
              -0xFC);

    std::vector<WasmEdge::Byte> PrelBytes(16);
    ASSERT_TRUE(Internal::writeUnsigned(PrelBytes, 0, 4, Endianness::Little,
                                        UINT32_C(0x80000004)));
    auto Prel =
        makeELFRelocationGraph(Target::ARM, Endianness::Little, 42, 4, 0x1100,
                               0x1000, 0, 0, true, std::move(PrelBytes));
    ASSERT_TRUE(applyRelocations(Prel));
    EXPECT_EQ(*Internal::readUnsigned(Prel.getSections()[0].Content, 0, 4,
                                      Endianness::Little),
              UINT32_C(0x80000104));
  }

  // Add the Thumb bit to the address of a function.
  {
    for (const auto Type : {llvm::ELF::R_ARM_ABS32, llvm::ELF::R_ARM_REL32,
                            llvm::ELF::R_ARM_PREL31}) {
      auto Graph = makeELFRelocationGraph(Target::ARM, Endianness::Little, Type,
                                          4, 0x2000, 0x1000);
      setTargetThumb(Graph);
      ASSERT_TRUE(applyRelocations(Graph));
      const auto Value = Internal::readUnsigned(Graph.getSections()[0].Content,
                                                0, 4, Endianness::Little);
      ASSERT_TRUE(Value);
      EXPECT_EQ(*Value, Type == llvm::ELF::R_ARM_ABS32 ? 0x2001U : 0x1001U);
    }
  }
}

TEST(LinkerRelocationTest, ARMInterworking) {
  // Test branches between ARM and Thumb code.
  //
  //   1.  Convert calls to the other state and reject a jump.
  //   2.  Encode a negative halfword offset.
  //   3.  Change an ARM BLX to BL for an ARM target.
  //   4.  Ignore the H bit of an ARM BLX in the implicit addend.
  //   5.  Change a Thumb BLX to BL for a Thumb target.

  // Convert calls to the other state and reject a jump.
  {
    std::vector<WasmEdge::Byte> ArmBytes(16);
    ASSERT_TRUE(Internal::writeUnsigned(ArmBytes, 0, 4, Endianness::Little,
                                        UINT32_C(0xEB000000)));
    auto ArmCall = makeELFRelocationGraph(Target::ARM, Endianness::Little,
                                          llvm::ELF::R_ARM_CALL, 4, 0x1004,
                                          0x1000, 0, 0, false, ArmBytes);
    setTargetThumb(ArmCall);
    ASSERT_TRUE(applyRelocations(ArmCall));
    EXPECT_EQ(*Internal::readUnsigned(ArmCall.getSections()[0].Content, 0, 4,
                                      Endianness::Little),
              UINT32_C(0xFA000001));

    auto ArmJump = makeELFRelocationGraph(
        Target::ARM, Endianness::Little, llvm::ELF::R_ARM_JUMP24, 4, 0x1004,
        0x1000, 0, 0, false, std::move(ArmBytes));
    setTargetThumb(ArmJump);
    const auto JumpSnapshot = ArmJump;
    auto JumpResult = applyRelocations(ArmJump);
    ASSERT_FALSE(JumpResult);
    EXPECT_EQ(JumpResult.error().Kind, DiagnosticKind::Unsupported);
    expectGraphStateEquals(ArmJump, JumpSnapshot);

    std::vector<WasmEdge::Byte> ThumbBytes(16);
    ASSERT_TRUE(Internal::writeUnsigned(ThumbBytes, 0, 4, Endianness::Little,
                                        UINT32_C(0xF800F000)));
    auto ThumbCall = makeELFRelocationGraph(
        Target::ARM, Endianness::Little, llvm::ELF::R_ARM_THM_CALL, 4, 0x1004,
        0x1000, 0, 0, false, std::move(ThumbBytes));
    ASSERT_TRUE(applyRelocations(ThumbCall));
    EXPECT_EQ(*Internal::readUnsigned(ThumbCall.getSections()[0].Content, 0, 4,
                                      Endianness::Little),
              UINT32_C(0xE802F000));

    std::vector<WasmEdge::Byte> MisalignedBytes(16);
    ASSERT_TRUE(Internal::writeUnsigned(
        MisalignedBytes, 0, 4, Endianness::Little, UINT32_C(0xF800F000)));
    auto Misaligned = makeELFRelocationGraph(
        Target::ARM, Endianness::Little, llvm::ELF::R_ARM_THM_CALL, 4, 0x1002,
        0x1000, 0, 0, false, std::move(MisalignedBytes));
    EXPECT_FALSE(applyRelocations(Misaligned));
  }

  // Encode a negative halfword offset.
  {
    std::vector<WasmEdge::Byte> Bytes(16);
    ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                        UINT32_C(0xEB000000)));
    auto Graph = makeELFRelocationGraph(Target::ARM, Endianness::Little,
                                        llvm::ELF::R_ARM_CALL, 4, 0x0FFA,
                                        0x1000, 0, 0, false, std::move(Bytes));
    setTargetThumb(Graph);
    ASSERT_TRUE(applyRelocations(Graph));
    EXPECT_EQ(*Internal::readUnsigned(Graph.getSections()[0].Content, 0, 4,
                                      Endianness::Little),
              UINT32_C(0xFBFFFFFE));
  }

  // Change an ARM BLX to BL for an ARM target.
  {
    std::vector<WasmEdge::Byte> Bytes(16);
    ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                        UINT32_C(0xFA000000)));
    auto Graph = makeELFRelocationGraph(Target::ARM, Endianness::Little,
                                        llvm::ELF::R_ARM_CALL, 4, 0x1004,
                                        0x1000, 0, 0, true, std::move(Bytes));
    ASSERT_TRUE(applyRelocations(Graph));
    EXPECT_EQ(*Internal::readUnsigned(Graph.getSections()[0].Content, 0, 4,
                                      Endianness::Little),
              UINT32_C(0xEB000001));
  }

  // Ignore the H bit of an ARM BLX in the implicit addend.
  {
    for (const auto &[Destination, Expected] :
         std::array<std::pair<uint64_t, std::optional<uint32_t>>, 2>{{
             {0x1008, UINT32_C(0xEB000002)},
             {0x1006, std::nullopt},
         }}) {
      std::vector<WasmEdge::Byte> Bytes(16);
      ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                          UINT32_C(0xFB000000)));
      auto Graph = makeELFRelocationGraph(Target::ARM, Endianness::Little,
                                          llvm::ELF::R_ARM_CALL, 4, Destination,
                                          0x1000, 0, 0, true, std::move(Bytes));
      const auto Applied = applyRelocations(Graph);
      ASSERT_EQ(static_cast<bool>(Applied), Expected.has_value())
          << Destination;
      if (Expected) {
        EXPECT_EQ(*Internal::readUnsigned(Graph.getSections()[0].Content, 0, 4,
                                          Endianness::Little),
                  *Expected);
      }
    }
  }

  // Change a Thumb BLX to BL for a Thumb target.
  {
    std::vector<WasmEdge::Byte> Bytes(16);
    ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                        UINT32_C(0xE800F000)));
    auto Graph = makeELFRelocationGraph(Target::ARM, Endianness::Little,
                                        llvm::ELF::R_ARM_THM_CALL, 4, 0x1004,
                                        0x1000, 0, 0, true, std::move(Bytes));
    setTargetThumb(Graph);
    ASSERT_TRUE(applyRelocations(Graph));
    EXPECT_EQ(*Internal::readUnsigned(Graph.getSections()[0].Content, 0, 4,
                                      Endianness::Little),
              UINT32_C(0xF802F000));
  }
}

TEST(LinkerRelocationTest, ARMBranch) {
  // Test ARM branch relocations.
  //
  //   1.  Encode a call and check its range, alignment, and endianness.
  //   2.  Decode the implicit addend from the instruction.
  //   3.  Keep the encoded state when the target is not a function.

  // Encode a call and check its range, alignment, and endianness.
  {
    for (const auto &[Delta, Accepted] :
         std::array<std::pair<int64_t, bool>, 6>{{{4, true},
                                                  {-4, true},
                                                  {33554428, true},
                                                  {-33554432, true},
                                                  {2, false},
                                                  {33554432, false}}}) {
      const uint64_t Patch = UINT64_C(0x4000000);
      const uint64_t Target = Delta < 0 ? Patch - static_cast<uint64_t>(-Delta)
                                        : Patch + static_cast<uint64_t>(Delta);
      std::vector<WasmEdge::Byte> Bytes(16);
      ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                          UINT32_C(0xEB000000)));
      auto Graph =
          makeELFRelocationGraph(Target::ARM, Endianness::Little, 28, 4, Target,
                                 Patch, 0, 0, false, std::move(Bytes));
      const auto Snapshot = Graph;
      auto Result = applyRelocations(Graph);
      EXPECT_EQ(static_cast<bool>(Result), Accepted);
      if (!Accepted) {
        expectGraphStateEquals(Graph, Snapshot);
      }
    }

    auto Big =
        makeELFRelocationGraph(Target::ARM, Endianness::Big, 3, 4, 0x1100);
    const auto Snapshot = Big;
    EXPECT_FALSE(applyRelocations(Big));
    expectGraphStateEquals(Big, Snapshot);
  }

  // Decode the implicit addend from the instruction.
  {
    std::vector<WasmEdge::Byte> Bytes(16);
    ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                        UINT32_C(0xEBFFFFFE)));
    auto Graph =
        makeELFRelocationGraph(Target::ARM, Endianness::Little, 28, 4, 0x1004,
                               0x1000, 0, 0, true, std::move(Bytes));
    ASSERT_TRUE(applyRelocations(Graph));
    EXPECT_EQ(*Internal::readUnsigned(Graph.getSections()[0].Content, 0, 4,
                                      Endianness::Little),
              UINT32_C(0xEBFFFFFF));
  }

  // Keep the encoded state when the target is not a function.
  {
    struct Case {
      uint32_t Type;
      uint32_t Input;
      uint32_t Output;
    };
    const std::array<Case, 4> Cases{{
        {llvm::ELF::R_ARM_THM_CALL, UINT32_C(0xF800F000), UINT32_C(0xF802F000)},
        {llvm::ELF::R_ARM_THM_CALL, UINT32_C(0xE800F000), UINT32_C(0xE802F000)},
        {llvm::ELF::R_ARM_CALL, UINT32_C(0xEB000000), UINT32_C(0xEB000001)},
        {llvm::ELF::R_ARM_CALL, UINT32_C(0xFA000000), UINT32_C(0xFA000001)},
    }};
    for (const auto &Test : Cases) {
      std::vector<WasmEdge::Byte> Bytes(16);
      ASSERT_TRUE(
          Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little, Test.Input));
      auto Graph =
          makeELFRelocationGraph(Target::ARM, Endianness::Little, Test.Type, 4,
                                 0x1004, 0x1000, 0, 0, true, std::move(Bytes));
      const_cast<Symbol &>(Graph.getSymbols().back()).Function = false;
      ASSERT_TRUE(applyRelocations(Graph));
      EXPECT_EQ(*Internal::readUnsigned(Graph.getSections()[0].Content, 0, 4,
                                        Endianness::Little),
                Test.Output)
          << std::hex << Test.Input;
    }
  }
}

TEST(LinkerRelocationTest, ARMThumbBranch) {
  // Test Thumb branch relocations.
  //
  //   1.  Encode the call limits and an implicit addend.
  //   2.  Encode a jump and reject an ARM target.
  //   3.  Decode the implicit addends of jumps.
  //   4.  Reject a wrong opcode without a change to the graph.
  //   5.  Reject a malformed call without a change to the graph.

  // Encode the call limits and an implicit addend.
  {
    constexpr uint32_t ThumbBl = UINT32_C(0xF800F000);
    constexpr uint64_t PatchAddress = UINT64_C(0x2000000);
    struct Case {
      int64_t Delta;
      bool Accepted;
    };
    const std::array<Case, 6> Cases{{
        {-INT64_C(16777216), true},
        {INT64_C(16777214), true},
        {-INT64_C(16777218), false},
        {INT64_C(16777216), false},
        {-2, true},
        {1, false},
    }};
    for (const auto &Test : Cases) {
      const uint64_t TargetAddress =
          Test.Delta < 0 ? PatchAddress - static_cast<uint64_t>(-Test.Delta)
                         : PatchAddress + static_cast<uint64_t>(Test.Delta);
      std::vector<WasmEdge::Byte> Bytes(16);
      ASSERT_TRUE(
          Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little, ThumbBl));
      auto Graph = makeELFRelocationGraph(
          Target::ARM, Endianness::Little, llvm::ELF::R_ARM_THM_CALL, 4,
          TargetAddress, PatchAddress, 0, 0, false, std::move(Bytes));
      setTargetThumb(Graph);
      const auto Snapshot = Graph;
      EXPECT_EQ(static_cast<bool>(applyRelocations(Graph)), Test.Accepted);
      if (!Test.Accepted) {
        expectGraphStateEquals(Graph, Snapshot);
      }
    }

    std::vector<WasmEdge::Byte> Bytes(16);
    ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                        UINT32_C(0xFFFFF7FF)));
    auto Implicit = makeELFRelocationGraph(
        Target::ARM, Endianness::Little, llvm::ELF::R_ARM_THM_CALL, 4, 0x1002,
        0x1000, 0, 0, true, std::move(Bytes));
    setTargetThumb(Implicit);
    ASSERT_TRUE(applyRelocations(Implicit));
    EXPECT_EQ(*Internal::readUnsigned(Implicit.getSections()[0].Content, 0, 4,
                                      Endianness::Little),
              UINT32_C(0xF800F000));
  }

  // Encode a jump and reject an ARM target.
  {
    constexpr uint32_t ThumbBW = UINT32_C(0xB800F000);
    std::vector<WasmEdge::Byte> Bytes(16);
    ASSERT_TRUE(
        Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little, ThumbBW));
    auto SameState = makeELFRelocationGraph(Target::ARM, Endianness::Little,
                                            llvm::ELF::R_ARM_THM_JUMP24, 4,
                                            0x1004, 0x1000, 0, 0, false, Bytes);
    setTargetThumb(SameState);
    ASSERT_TRUE(applyRelocations(SameState));
    EXPECT_EQ(*Internal::readUnsigned(SameState.getSections()[0].Content, 0, 4,
                                      Endianness::Little),
              UINT32_C(0xB802F000));

    auto CrossState = makeELFRelocationGraph(
        Target::ARM, Endianness::Little, llvm::ELF::R_ARM_THM_JUMP24, 4, 0x1004,
        0x1000, 0, 0, false, std::move(Bytes));
    const auto Snapshot = CrossState;
    auto Result = applyRelocations(CrossState);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Kind, DiagnosticKind::Unsupported);
    expectGraphStateEquals(CrossState, Snapshot);

    constexpr uint64_t PatchAddress = UINT64_C(0x2000000);
    for (const auto &[Delta, Accepted] :
         std::array<std::pair<int64_t, bool>, 6>{{
             {-INT64_C(16777216), true},
             {INT64_C(16777214), true},
             {-INT64_C(16777218), false},
             {INT64_C(16777216), false},
             {-2, true},
             {1, false},
         }}) {
      const uint64_t TargetAddress =
          Delta < 0 ? PatchAddress - static_cast<uint64_t>(-Delta)
                    : PatchAddress + static_cast<uint64_t>(Delta);
      std::vector<WasmEdge::Byte> RangeBytes(16);
      ASSERT_TRUE(Internal::writeUnsigned(RangeBytes, 0, 4, Endianness::Little,
                                          ThumbBW));
      auto Range = makeELFRelocationGraph(
          Target::ARM, Endianness::Little, llvm::ELF::R_ARM_THM_JUMP24, 4,
          TargetAddress, PatchAddress, 0, 0, false, std::move(RangeBytes));
      setTargetThumb(Range);
      const auto RangeSnapshot = Range;
      EXPECT_EQ(static_cast<bool>(applyRelocations(Range)), Accepted);
      if (!Accepted) {
        expectGraphStateEquals(Range, RangeSnapshot);
      }
    }
  }

  // Decode the implicit addends of jumps.
  {
    struct Case {
      int64_t Addend;
      uint32_t Input;
      uint32_t Output;
    };
    const std::array<Case, 2> Cases{{
        {6, UINT32_C(0xB803F000), UINT32_C(0xB883F000)},
        {-6, UINT32_C(0xBFFDF7FF), UINT32_C(0xB87DF000)},
    }};
    for (const auto &Test : Cases) {
      std::vector<WasmEdge::Byte> Bytes(16);
      ASSERT_TRUE(
          Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little, Test.Input));
      auto Graph = makeELFRelocationGraph(
          Target::ARM, Endianness::Little, llvm::ELF::R_ARM_THM_JUMP24, 4,
          0x1100, 0x1000, 0, 0, true, std::move(Bytes));
      setTargetThumb(Graph);
      ASSERT_EQ(Graph.getRelocations().size(), 1U);
      EXPECT_TRUE(Graph.getRelocations()[0].AddendIsImplicit);
      ASSERT_TRUE(applyRelocations(Graph));
      const auto Encoded = Internal::readUnsigned(
          Graph.getSections()[0].Content, 0, 4, Endianness::Little);
      ASSERT_TRUE(Encoded);
      EXPECT_EQ(*Encoded, Test.Output);

      const uint16_t First = static_cast<uint16_t>(*Encoded);
      const uint16_t Second = static_cast<uint16_t>(*Encoded >> 16);
      const uint32_t Sign = (First >> 10) & 1;
      const uint32_t I1 = !(((Second >> 13) & 1) ^ Sign);
      const uint32_t I2 = !(((Second >> 11) & 1) ^ Sign);
      uint32_t Displacement =
          (Sign << 24) | (I1 << 23) | (I2 << 22) |
          (static_cast<uint32_t>(First & UINT16_C(0x03FF)) << 12) |
          (static_cast<uint32_t>(Second & UINT16_C(0x07FF)) << 1);
      if (Sign != 0) {
        Displacement |= UINT32_C(0xFE000000);
      }
      EXPECT_EQ(INT64_C(0x1000) + static_cast<int32_t>(Displacement),
                INT64_C(0x1100) + Test.Addend);
    }
  }

  // Reject a wrong opcode without a change to the graph.
  {
    struct Case {
      uint32_t Type;
      uint32_t Instruction;
    };
    const std::array<Case, 3> Cases{{
        {llvm::ELF::R_ARM_THM_JUMP24, UINT32_C(0xF800F000)},
        {llvm::ELF::R_ARM_THM_JUMP24, UINT32_C(0xE800F000)},
        {llvm::ELF::R_ARM_THM_CALL, UINT32_C(0xB800F000)},
    }};
    for (const auto &Test : Cases) {
      std::vector<WasmEdge::Byte> Bytes(16);
      ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                          Test.Instruction));
      auto Graph =
          makeELFRelocationGraph(Target::ARM, Endianness::Little, Test.Type, 4,
                                 0x1004, 0x1000, 0, 0, false, std::move(Bytes));
      setTargetThumb(Graph);
      const auto Snapshot = Graph;
      EXPECT_FALSE(applyRelocations(Graph));
      expectGraphStateEquals(Graph, Snapshot);
    }
  }

  // Reject a malformed call without a change to the graph.
  {
    for (const uint32_t Instruction :
         {UINT32_C(0x8000F000), UINT32_C(0xE801F000)}) {
      std::vector<WasmEdge::Byte> Bytes(16);
      ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                          Instruction));
      auto Graph = makeELFRelocationGraph(
          Target::ARM, Endianness::Little, llvm::ELF::R_ARM_THM_CALL, 4, 0x1004,
          0x1000, 0, 0, false, std::move(Bytes));
      const auto Snapshot = Graph;
      EXPECT_FALSE(applyRelocations(Graph));
      expectGraphStateEquals(Graph, Snapshot);
    }

    std::vector<WasmEdge::Byte> MisalignedBytes(16);
    ASSERT_TRUE(Internal::writeUnsigned(
        MisalignedBytes, 1, 4, Endianness::Little, UINT32_C(0xF800F000)));
    auto Misaligned = makeELFRelocationGraph(
        Target::ARM, Endianness::Little, llvm::ELF::R_ARM_THM_CALL, 4, 0x1004,
        0x1000, 1, 0, false, std::move(MisalignedBytes));
    const auto MisalignedSnapshot = Misaligned;
    EXPECT_FALSE(applyRelocations(Misaligned));
    expectGraphStateEquals(Misaligned, MisalignedSnapshot);
  }
}

TEST(LinkerRelocationTest, ARMGeneratedBranch) {
  // Test branches in generated ARM objects.
  //
  //   1.  Read and apply a wide Thumb jump.
  //   2.  Keep the link bit of a conditional call.
  //   3.  Relocate a self call and packed data at image base zero.
  //   4.  Relocate a Thumb self call at image base zero.

  REQUIRE_LLVM_TARGET("armv7-unknown-linux-gnueabi");

  // Read and apply a wide Thumb jump.
  {
    const auto ObjectBytes = makeAssemblyObject(
        llvm::Triple("armv7-unknown-linux-gnueabi"), R"(.syntax unified
.thumb
.section .text.caller,"ax",%progbits
.globl caller
.thumb_func
.type caller,%function
caller:
  b.w target
.section .text.target,"ax",%progbits
.globl target
.hidden target
.thumb_func
.type target,%function
target:
  bx lr
)",
        "+thumb-mode");
    auto Object =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(ObjectBytes.data()),
                            ObjectBytes.size()),
            "thumb-wide-jump.o"));
    ASSERT_TRUE(static_cast<bool>(Object));
    std::vector<uint64_t> Types;
    for (const auto &Section : (*Object)->sections()) {
      for (const auto &Relocation : Section.relocations()) {
        Types.push_back(Relocation.getType());
      }
    }
    EXPECT_EQ(Types, (std::vector<uint64_t>{llvm::ELF::R_ARM_THM_JUMP24}));

    auto Graph = ObjectReader::read(ObjectBytes, Target::ARM);
    ASSERT_TRUE(Graph);
    ASSERT_EQ(Graph->getRelocations().size(), 1U);
    EXPECT_EQ(Graph->getRelocations()[0].Type, llvm::ELF::R_ARM_THM_JUMP24);
    EXPECT_EQ(Graph->getRelocations()[0].PatchSize, 4U);
    EXPECT_TRUE(Graph->getRelocations()[0].AddendIsImplicit);
    ASSERT_TRUE(layout(*Graph, 0x1000));
    EXPECT_TRUE(applyRelocations(*Graph));
  }

  // Keep the link bit of a conditional call.
  {
    const auto ObjectBytes =
        makeAssemblyObject(llvm::Triple("armv7-unknown-linux-gnueabihf"),
                           R"(.syntax unified
.arm
.section .text,"ax",%progbits
.globl caller
.type caller,%function
caller:
  cmp r0, #0
  bleq target
  bne target
  bx lr
.section .text.target,"ax",%progbits
.type target,%function
target:
  bx lr
)",
                           "");
    auto Graph = ObjectReader::read(ObjectBytes, Target::ARM);
    ASSERT_TRUE(Graph);
    std::vector<uint32_t> Types;
    for (const auto &Relocation : Graph->getRelocations()) {
      Types.push_back(Relocation.Type);
    }
    ASSERT_EQ(Types, (std::vector<uint32_t>{llvm::ELF::R_ARM_JUMP24,
                                            llvm::ELF::R_ARM_JUMP24}));
    ASSERT_TRUE(layout(*Graph, 0x1000));
    ASSERT_TRUE(applyRelocations(*Graph));
    const auto Text = std::find_if(
        Graph->getSections().begin(), Graph->getSections().end(),
        [](const auto &Section) { return Section.Name == ".text"; });
    ASSERT_NE(Text, Graph->getSections().end());
    const auto Call =
        Internal::readUnsigned(Text->Content, 4, 4, Endianness::Little);
    const auto Jump =
        Internal::readUnsigned(Text->Content, 8, 4, Endianness::Little);
    ASSERT_TRUE(Call);
    ASSERT_TRUE(Jump);
    EXPECT_EQ(*Call & UINT32_C(0xFF000000), UINT32_C(0x0B000000));
    EXPECT_EQ(*Jump & UINT32_C(0xFF000000), UINT32_C(0x1A000000));
  }

  // Relocate a self call and packed data at image base zero.
  {
    const auto ObjectBytes = makeAssemblyObject(
        llvm::Triple("armv7-unknown-linux-gnueabihf"), R"(.syntax unified
.arm
.text
.globl self
.type self,%function
self:
  bl self
.section .data.packed,"aw",%progbits
.byte 0
.long self
.long self-.
)");
    auto Graph = ObjectReader::read(ObjectBytes, Target::ARM);
    ASSERT_TRUE(Graph);
    ASSERT_TRUE(layout(*Graph));
    EXPECT_TRUE(applyRelocations(*Graph));
  }

  // Relocate a Thumb self call at image base zero.
  {
    const auto ObjectBytes = makeAssemblyObject(
        llvm::Triple("armv7-unknown-linux-gnueabihf"), R"(.syntax unified
.thumb
.text
.globl self
.thumb_func
self:
  bl self
)",
        "+thumb-mode");
    auto Graph = ObjectReader::read(ObjectBytes, Target::ARM);
    ASSERT_TRUE(Graph);
    ASSERT_TRUE(layout(*Graph));
    EXPECT_TRUE(applyRelocations(*Graph));
  }
}

TEST(LinkerRelocationTest, ARMCantUnwind) {
  // Test ARM functions without unwind data.
  //
  //   1.  Read a generated object.
  //   2.  Relocate a generated object.
  //   3.  Add boundaries for text without an index entry.

  REQUIRE_LLVM_TARGET("armv7-unknown-linux-gnueabihf");

  // Read a generated object.
  {
    const auto ObjectBytes =
        makeAssemblyObject(llvm::Triple("armv7-unknown-linux-gnueabihf"),
                           R"(.syntax unified
.thumb
.section .text,"ax",%progbits
.globl caller
.thumb_func
.type caller,%function
caller:
.fnstart
  bl target
  bx lr
.cantunwind
.fnend
.section .text.target,"ax",%progbits
.thumb_func
.type target,%function
target:
  bx lr
)",
                           "+thumb-mode");
    auto Object =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(ObjectBytes.data()),
                            ObjectBytes.size()),
            "thumb.o"));
    ASSERT_TRUE(static_cast<bool>(Object));
    std::set<uint64_t> Types;
    for (const auto &Section : (*Object)->sections()) {
      for (const auto &Relocation : Section.relocations()) {
        Types.insert(Relocation.getType());
      }
    }
    EXPECT_EQ(Types, (std::set<uint64_t>{llvm::ELF::R_ARM_THM_CALL,
                                         llvm::ELF::R_ARM_PREL31}));
    auto Graph = ObjectReader::read(ObjectBytes, Target::ARM);
    ASSERT_TRUE(Graph);
    const auto TargetSymbol =
        std::find_if(Graph->getSymbols().begin(), Graph->getSymbols().end(),
                     [](const auto &Value) { return Value.Name == "target"; });
    ASSERT_NE(TargetSymbol, Graph->getSymbols().end());
    EXPECT_TRUE(TargetSymbol->Thumb);
    EXPECT_EQ(TargetSymbol->Offset & 1, 0U);
    const auto Exidx = std::find_if(
        Graph->getSections().begin(), Graph->getSections().end(),
        [](const auto &Section) { return Section.Name == ".ARM.exidx"; });
    ASSERT_NE(Exidx, Graph->getSections().end());
    EXPECT_EQ(Exidx->Kind, SectionKind::Unwind);
    EXPECT_FALSE(Exidx->Content.empty());
    ASSERT_TRUE(Exidx->LinkedSection);
    EXPECT_EQ(Graph->getSections()[*Exidx->LinkedSection].Name, ".text");
    const auto ExidxId =
        static_cast<SectionId>(Exidx - Graph->getSections().begin());
    EXPECT_TRUE(std::any_of(Graph->getRelocations().begin(),
                            Graph->getRelocations().end(),
                            [&](const auto &Value) {
                              return Value.Section == ExidxId &&
                                     Value.Type == llvm::ELF::R_ARM_PREL31;
                            }));
  }

  // Relocate a generated object.
  {
    const auto ObjectBytes =
        makeAssemblyObject(llvm::Triple("armv7-unknown-linux-gnueabihf"),
                           R"(.syntax unified
.thumb
.section .text,"ax",%progbits
.globl caller
.thumb_func
.type caller,%function
caller:
.fnstart
  bl target
  bx lr
.cantunwind
.fnend
.section .text.target,"ax",%progbits
.thumb_func
.type target,%function
target:
  bx lr
)",
                           "+thumb-mode");
    auto Graph = ObjectReader::read(ObjectBytes, Target::ARM);
    ASSERT_TRUE(Graph);
    ASSERT_TRUE(layout(*Graph, 0x1000));
    EXPECT_TRUE(applyRelocations(*Graph));
  }

  // Add boundaries for text without an index entry.
  {
    const auto ObjectBytes =
        makeAssemblyObject(llvm::Triple("armv7-unknown-linux-gnueabihf"),
                           R"(.syntax unified
.arm
.section .text.a,"ax",%progbits
.globl a
.type a,%function
a:
.fnstart
  push {r4, lr}
  pop {r4, pc}
.fnend
.section .text.b,"ax",%progbits
.globl b
.type b,%function
b:
  bx lr
.section .text.c,"ax",%progbits
.globl c
.type c,%function
c:
  bx lr
.section .text.d,"ax",%progbits
.globl d
.type d,%function
d:
.fnstart
  push {r4, lr}
  pop {r4, pc}
.fnend
)",
                           "");
    auto Graph = ObjectReader::read(ObjectBytes, Target::ARM);
    ASSERT_TRUE(Graph);
    ASSERT_TRUE(addARMExidxBoundaries(*Graph));
    ASSERT_TRUE(ELFWriter::layout(*Graph));
    ASSERT_TRUE(applyRelocations(*Graph));
    std::map<uint64_t, uint32_t> Entries;
    for (const auto &Value : Graph->getSections()) {
      if (Value.Purpose != SectionPurpose::ARMExidx) {
        continue;
      }
      for (uint64_t Offset = 0; Offset < Value.Content.size(); Offset += 8) {
        const auto Function = Internal::readUnsigned(Value.Content, Offset, 4,
                                                     Endianness::Little);
        const auto Data = Internal::readUnsigned(Value.Content, Offset + 4, 4,
                                                 Endianness::Little);
        ASSERT_TRUE(Function && Data);
        const int64_t Delta = llvm::SignExtend64<31>(*Function);
        Entries.emplace(
            static_cast<uint64_t>(static_cast<int64_t>(Value.Address + Offset) +
                                  Delta),
            static_cast<uint32_t>(*Data));
      }
    }
    for (const char *Name : {"a", "b", "c", "d"}) {
      const auto Found =
          std::find_if(Graph->getSymbols().begin(), Graph->getSymbols().end(),
                       [&](const auto &Value) { return Value.Name == Name; });
      ASSERT_NE(Found, Graph->getSymbols().end()) << Name;
      const uint64_t Address =
          Graph->getSections()[Found->Section].Address + Found->Offset;
      const auto Entry = Entries.find(Address);
      ASSERT_NE(Entry, Entries.end()) << Name;
      const bool Unindexed = Name[0] == 'b' || Name[0] == 'c';
      EXPECT_EQ(Entry->second == 1U, Unindexed) << Name;
    }
    const auto Last =
        std::find_if(Graph->getSections().begin(), Graph->getSections().end(),
                     [](const auto &Value) { return Value.Name == ".text.d"; });
    ASSERT_NE(Last, Graph->getSections().end());
    const auto End = Entries.find(Last->Address + Last->VirtualSize);
    ASSERT_NE(End, Entries.end());
    EXPECT_EQ(End->second, 1U);
    EXPECT_EQ(Entries.size(), 5U);
  }
}

TEST(LinkerRelocationTest, ARMUndefinedSymbol) {
  // Test undefined symbols in ARM objects.
  //
  //   1.  Accept the marker of a personality routine.
  //   2.  Reject a reference to a personality routine.
  //   3.  Reject markers for other symbols.
  //   4.  Reject an undefined division helper.

  REQUIRE_LLVM_TARGET("armv7-unknown-linux-gnueabihf");

  // Accept the marker of a personality routine.
  {
    const auto ObjectBytes =
        makeObject(llvm::Triple("armv7-unknown-linux-gnueabihf"), false, false,
                   "f0", {}, true, true, "generic", "+thumb-mode", true);
    auto Graph = ObjectReader::read(ObjectBytes, Target::ARM);
    ASSERT_TRUE(Graph);
    for (const auto &Relocation : Graph->getRelocations()) {
      EXPECT_NE(Relocation.Type, llvm::ELF::R_ARM_NONE);
    }
    ASSERT_TRUE(layout(*Graph, 0x1000));
    EXPECT_TRUE(applyRelocations(*Graph));
  }

  // Reject a reference to a personality routine.
  {
    const auto ObjectBytes = makeAssemblyObject(
        llvm::Triple("armv7-unknown-linux-gnueabihf"), R"(.syntax unified
.thumb
.text
.globl handler
.thumb_func
handler:
  bx lr
.section .ARM.extab,"a",%progbits
.align 2
  .word __aeabi_unwind_cpp_pr0(prel31)
)",
        "+thumb-mode");
    auto Result = ObjectReader::read(ObjectBytes, Target::ARM);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message, "undefined symbol");
    EXPECT_EQ(Result.error().SymbolName, "__aeabi_unwind_cpp_pr0");
  }

  // Reject markers for other symbols.
  {
    for (const char *Name : {"other_marker", "__aeabi_unwind_cpp_pr0"}) {
      SCOPED_TRACE(Name);
      const auto ObjectBytes =
          makeAssemblyObject(llvm::Triple("armv7-unknown-linux-gnueabihf"),
                             std::string(".syntax unified\n.globl ") + Name +
                                 "\n.text\n.globl handler\nhandler:\n"
                                 "  .reloc ., R_ARM_NONE, " +
                                 Name + "\n  bx lr\n");
      auto Object = llvm::object::ObjectFile::createObjectFile(
          llvm::MemoryBufferRef(llvm::StringRef(reinterpret_cast<const char *>(
                                                    ObjectBytes.data()),
                                                ObjectBytes.size()),
                                "marker.o"));
      ASSERT_TRUE(static_cast<bool>(Object));
      std::vector<std::string> Targets;
      for (const auto &Section : (*Object)->sections()) {
        for (const auto &Relocation : Section.relocations()) {
          ASSERT_EQ(Relocation.getType(), llvm::ELF::R_ARM_NONE);
          const auto Symbol = Relocation.getSymbol();
          ASSERT_NE(Symbol, (*Object)->symbol_end());
          auto SymbolName = Symbol->getName();
          ASSERT_TRUE(static_cast<bool>(SymbolName));
          Targets.emplace_back(SymbolName->str());
        }
      }
      EXPECT_EQ(Targets, (std::vector<std::string>{Name}));
      auto Result = ObjectReader::read(ObjectBytes, Target::ARM);
      ASSERT_FALSE(Result);
      EXPECT_EQ(Result.error().Message, "undefined symbol");
      EXPECT_EQ(Result.error().SymbolName, Name);
    }
  }

  // Reject an undefined division helper.
  {
    const auto ObjectBytes = makeAssemblyObject(
        llvm::Triple("armv7-unknown-linux-gnueabihf"), R"(.syntax unified
.thumb
.text
.globl divide
.thumb_func
divide:
  bl __aeabi_uldivmod
  bx lr
)",
        "+thumb-mode");
    auto Result = ObjectReader::read(ObjectBytes, Target::ARM);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message, "undefined symbol");
    EXPECT_EQ(Result.error().SymbolName, "__aeabi_uldivmod");
  }
}

std::vector<WasmEdge::Byte> makeLittleEndianWords(std::vector<uint32_t> Words,
                                                  size_t Size = 16) {
  std::vector<WasmEdge::Byte> Bytes(Size);
  for (size_t I = 0; I < Words.size(); ++I) {
    EXPECT_TRUE(
        Internal::writeUnsigned(Bytes, I * 4, 4, Endianness::Little, Words[I]));
  }
  return Bytes;
}

constexpr uint64_t UnreachableAddress = UINT64_C(0x9000000000000000);

TEST(LinkerRelocationTest, ARMInvalidRelocation) {
  // Test invalid ARM relocations.
  //
  //   1.  Accept R_ARM_NONE only with a zero width.
  //   2.  Reject unsupported types without a change to the graph.
  //   3.  Reject displacements that do not fit.

  // Accept R_ARM_NONE only with a zero width.
  {
    auto None =
        makeELFRelocationGraph(Target::ARM, Endianness::Little, 0, 0, 0x1000);
    ASSERT_TRUE(applyRelocations(None));
  }

  // Reject unsupported types without a change to the graph.
  {
    auto Unsupported =
        makeELFRelocationGraph(Target::ARM, Endianness::Little, 2, 4, 0x1100);
    const_cast<std::vector<Relocation> &>(Unsupported.getRelocations())[0]
        .Type = 99;
    const auto Snapshot = Unsupported;
    auto Result = applyRelocations(Unsupported);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Kind, DiagnosticKind::Malformed);
    expectGraphStateEquals(Unsupported, Snapshot);
  }

  // Reject displacements that do not fit.
  {
    expectRelocationFailure(makeELFRelocationGraph(Target::ARM,
                                                   Endianness::Little,
                                                   llvm::ELF::R_ARM_ABS32, 4,
                                                   UINT64_C(0x100000000)),
                            "absolute relocation overflows");
    expectRelocationFailure(
        makeELFRelocationGraph(Target::ARM, Endianness::Little,
                               llvm::ELF::R_ARM_REL32, 4,
                               UINT64_C(0xFFFFFFFFFFFFFF00), 0x1000, 0, 0x1000),
        "relative relocation overflows");
    expectRelocationFailure(
        makeELFRelocationGraph(Target::ARM, Endianness::Little,
                               llvm::ELF::R_ARM_REL32, 4, UnreachableAddress),
        "relative relocation overflows");
    auto Thumb = makeELFRelocationGraph(
        Target::ARM, Endianness::Little, llvm::ELF::R_ARM_THM_CALL, 4,
        UnreachableAddress, 0x1000, 0, 0, false,
        makeLittleEndianWords({UINT32_C(0xD000F000)}));
    setTargetThumb(Thumb);
    expectRelocationFailure(std::move(Thumb),
                            "Thumb branch displacement overflows");
    expectRelocationFailure(
        makeELFRelocationGraph(Target::ARM, Endianness::Little,
                               llvm::ELF::R_ARM_CALL, 4, UnreachableAddress,
                               0x1000, 0, 0, false,
                               makeLittleEndianWords({UINT32_C(0xEB000000)})),
        "ARM branch displacement overflows");
    expectRelocationFailure(
        makeELFRelocationGraph(Target::ARM, Endianness::Little,
                               llvm::ELF::R_ARM_PREL31, 4, UnreachableAddress),
        "PREL31 relocation overflows");
    expectRelocationFailure(makeELFRelocationGraph(Target::ARM,
                                                   Endianness::Little,
                                                   llvm::ELF::R_ARM_PREL31, 4,
                                                   UINT64_C(0x100001000)),
                            "PREL31 relocation overflows");
  }
}

TEST(LinkerRelocationTest, AArch64DataAndCall) {
  // Test AArch64 data and call relocations.
  //
  //   1.  Apply absolute, PC-relative, and call relocations.
  //   2.  Apply signed implicit addends in Mach-O.

  // Apply absolute, PC-relative, and call relocations.
  {
    auto Absolute = makeELFRelocationGraph(Target::AArch64, Endianness::Little,
                                           0x101, 8, 0x2000, 0x1000, 0, -8);
    ASSERT_TRUE(applyRelocations(Absolute));
    EXPECT_EQ(*Internal::readUnsigned(Absolute.getSections()[0].Content, 0, 8,
                                      Endianness::Little),
              0x1FF8U);
    ASSERT_EQ(Absolute.getRebases().size(), 1U);

    auto Prel = makeELFRelocationGraph(Target::AArch64, Endianness::Little,
                                       0x105, 4, 0x0F00, 0x1000, 0, 4);
    ASSERT_TRUE(applyRelocations(Prel));
    EXPECT_EQ(*Internal::readSigned(Prel.getSections()[0].Content, 0, 4,
                                    Endianness::Little),
              -0xFC);

    for (const auto &[Delta, Accepted] :
         std::array<std::pair<int64_t, bool>, 6>{{{4, true},
                                                  {-4, true},
                                                  {134217724, true},
                                                  {-134217728, true},
                                                  {2, false},
                                                  {134217728, false}}}) {
      const uint64_t Patch = UINT64_C(0x20000000);
      const uint64_t Target = Delta < 0 ? Patch - static_cast<uint64_t>(-Delta)
                                        : Patch + static_cast<uint64_t>(Delta);
      std::vector<WasmEdge::Byte> Bytes(16);
      ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                          UINT32_C(0x94000000)));
      auto Graph =
          makeELFRelocationGraph(Target::AArch64, Endianness::Little, 0x11B, 4,
                                 Target, Patch, 0, 0, false, std::move(Bytes));
      EXPECT_EQ(static_cast<bool>(applyRelocations(Graph)), Accepted);
    }
  }

  // Apply signed implicit addends in Mach-O.
  {
    struct Case {
      uint64_t Target;
      int64_t Addend;
      bool Accepted;
      uint64_t Expected;
    };
    const std::array<Case, 4> Cases{{
        {0x2000, -1, true, 0x1FFF},
        {UINT64_C(0x8000000000001000), INT64_MIN, true, 0x1000},
        {0, -1, false, 0},
        {UINT64_MAX, 1, false, 0},
    }};
    for (const auto &Test : Cases) {
      std::vector<WasmEdge::Byte> Bytes(16);
      ASSERT_TRUE(
          Internal::writeSigned(Bytes, 0, 8, Endianness::Little, Test.Addend));
      auto Graph = makeELFRelocationGraph(
          Target::AArch64, Endianness::Little,
          llvm::MachO::ARM64_RELOC_UNSIGNED, 8, Test.Target, 0x1000, 0,
          Test.Addend == 1 ? 1 : 0, Test.Addend != 1, std::move(Bytes),
          ObjectFormat::MachO);
      auto Result = applyRelocations(Graph);
      EXPECT_EQ(static_cast<bool>(Result), Test.Accepted);
      if (Test.Accepted) {
        EXPECT_EQ(*Internal::readUnsigned(Graph.getSections()[0].Content, 0, 8,
                                          Endianness::Little),
                  Test.Expected);
      }
    }
  }
}

TEST(LinkerRelocationTest, AArch64Page) {
  // Test AArch64 page relocations.
  //
  //   1.  Encode page and scaled low 12-bit relocations.
  //   2.  Check the limits of the ADRP page delta.
  //   3.  Encode ADRP pairs with ADD and loads.

  // Encode page and scaled low 12-bit relocations.
  {
    std::vector<WasmEdge::Byte> AdrBytes(16);
    ASSERT_TRUE(Internal::writeUnsigned(AdrBytes, 0, 4, Endianness::Little,
                                        UINT32_C(0x90000000)));
    auto Adr = makeELFRelocationGraph(Target::AArch64, Endianness::Little,
                                      0x113, 4, 0x201000, 0x1FFFFC, 0, 0, false,
                                      std::move(AdrBytes));
    ASSERT_TRUE(applyRelocations(Adr));
    EXPECT_EQ(*Internal::readUnsigned(Adr.getSections()[0].Content, 0, 4,
                                      Endianness::Little),
              UINT32_C(0xD0000000));

    struct Case {
      uint32_t Type;
      uint32_t Instruction;
      uint64_t Address;
      uint32_t Expected;
      bool Accepted;
    };
    const std::array<Case, 10> Cases{{
        {0x115, 0x91000000, 0x1ABC, 0x912AF000, true},
        {0x116, 0x39000000, 0x1ABC, 0x392AF000, true},
        {0x11C, 0x79000000, 0x1ABC, 0x79157800, true},
        {0x11D, 0xB9000000, 0x1ABC, 0xB90ABC00, true},
        {0x11E, 0xF9000000, 0x1AB8, 0xF9055C00, true},
        {0x12B, 0x3D800000, 0x1AB0, 0x3D82AC00, true},
        {0x11E, 0xF9000000, 0x1ABC, 0, false},
        {0x11E, 0xD503201F, 0x1AB8, 0, false},
        {0x11E, 0xBD400000, 0x1AB8, 0, false},
        {0x11E, 0x3DC00000, 0x1AB8, 0, false},
    }};
    for (const auto &Test : Cases) {
      std::vector<WasmEdge::Byte> Bytes(16);
      ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                          Test.Instruction));
      auto Graph = makeELFRelocationGraph(Target::AArch64, Endianness::Little,
                                          Test.Type, 4, Test.Address, 0x1000, 0,
                                          0, false, std::move(Bytes));
      auto Result = applyRelocations(Graph);
      EXPECT_EQ(static_cast<bool>(Result), Test.Accepted);
      if (Test.Accepted) {
        EXPECT_EQ(*Internal::readUnsigned(Graph.getSections()[0].Content, 0, 4,
                                          Endianness::Little),
                  Test.Expected);
      }
    }
  }

  // Check the limits of the ADRP page delta.
  {
    constexpr uint64_t PageSize = UINT64_C(1) << 12;
    constexpr uint64_t PatchAddress = UINT64_C(0x200000000);
    struct Case {
      int64_t Pages;
      bool Accepted;
    };
    const std::array<Case, 4> Cases{{
        {-INT64_C(1048576), true},
        {INT64_C(1048575), true},
        {-INT64_C(1048577), false},
        {INT64_C(1048576), false},
    }};
    for (const auto &Test : Cases) {
      const uint64_t TargetAddress =
          Test.Pages < 0
              ? PatchAddress - static_cast<uint64_t>(-Test.Pages) * PageSize
              : PatchAddress + static_cast<uint64_t>(Test.Pages) * PageSize;
      std::vector<WasmEdge::Byte> Bytes(16);
      ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                          UINT32_C(0x90000000)));
      auto Graph = makeELFRelocationGraph(
          Target::AArch64, Endianness::Little,
          llvm::ELF::R_AARCH64_ADR_PREL_PG_HI21, 4, TargetAddress,
          PatchAddress + PageSize - 4, 0, 0, false, std::move(Bytes));
      const auto Snapshot = Graph;
      EXPECT_EQ(static_cast<bool>(applyRelocations(Graph)), Test.Accepted);
      if (!Test.Accepted) {
        expectGraphStateEquals(Graph, Snapshot);
      }
    }
  }

  // Encode ADRP pairs with ADD and loads.
  {
    constexpr uint64_t PatchAddress = UINT64_C(0x1000);
    constexpr uint64_t TargetAddress = UINT64_C(0x3AB8);
    for (const auto &[LowType, LowInstruction, ExpectedLow] :
         std::array<std::tuple<uint32_t, uint32_t, uint32_t>, 2>{{
             {llvm::ELF::R_AARCH64_ADD_ABS_LO12_NC, UINT32_C(0x91000000),
              UINT32_C(0x912AE000)},
             {llvm::ELF::R_AARCH64_LDST64_ABS_LO12_NC, UINT32_C(0xF9400000),
              UINT32_C(0xF9455C00)},
         }}) {
      LinkGraph Graph(Target::AArch64, Endianness::Little);
      ASSERT_TRUE(Graph.beginInput("pair.o"));
      std::vector<WasmEdge::Byte> Bytes(8);
      ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                          UINT32_C(0x90000000)));
      ASSERT_TRUE(Internal::writeUnsigned(Bytes, 4, 4, Endianness::Little,
                                          LowInstruction));
      auto Text = Graph.addSection(Section{".text", SectionKind::Text, 4, 8,
                                           PatchAddress, 0, std::move(Bytes)});
      auto Data = Graph.addSection(
          Section{".data", SectionKind::Data, 8, 8, TargetAddress, 0, {0}});
      ASSERT_TRUE(Text && Data);
      auto TargetSymbol = Graph.addSymbol(Symbol{"target", *Data, 0, 8, false});
      ASSERT_TRUE(TargetSymbol);
      ASSERT_TRUE(Graph.addRelocation(
          Relocation{*Text, 0, llvm::ELF::R_AARCH64_ADR_PREL_PG_HI21,
                     *TargetSymbol, 0, false, ObjectFormat::ELF, 4}));
      ASSERT_TRUE(Graph.addRelocation(Relocation{
          *Text, 4, LowType, *TargetSymbol, 0, false, ObjectFormat::ELF, 4}));
      ASSERT_TRUE(applyRelocations(Graph));
      EXPECT_EQ(*Internal::readUnsigned(Graph.getSections()[0].Content, 0, 4,
                                        Endianness::Little),
                UINT32_C(0xD0000000));
      EXPECT_EQ(*Internal::readUnsigned(Graph.getSections()[0].Content, 4, 4,
                                        Endianness::Little),
                ExpectedLow);
    }
  }
}

TEST(LinkerRelocationTest, AArch64Low12) {
  // Test AArch64 low 12-bit relocations.
  //
  //   1.  Encode each instruction class of PAGEOFF12.
  //   2.  Reject a shifted ADD without a change to the graph.
  //   3.  Apply a 64-bit load to a D register.
  //   4.  Apply loads and stores of H and S registers.
  //   5.  Reject invalid loads and stores without a change to the graph.

  // Encode each instruction class of PAGEOFF12.
  {
    struct Case {
      uint32_t Instruction;
      uint64_t Address;
      uint32_t Expected;
      bool Accepted;
    };
    const std::array<Case, 8> Cases{{
        {0x39000000, 0x1ABC, 0x392AF000, true},
        {0x79000000, 0x1ABC, 0x79157800, true},
        {0xB9000000, 0x1ABC, 0xB90ABC00, true},
        {0xF9000000, 0x1AB8, 0xF9055C00, true},
        {0x3D800000, 0x1AB0, 0x3D82AC00, true},
        {0xF9000000, 0x1ABC, 0, false},
        {0x3D800000, 0x1AB8, 0, false},
        {0xD503201F, 0x1ABC, 0, false},
    }};
    for (const auto &Test : Cases) {
      std::vector<WasmEdge::Byte> Bytes(16);
      ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                          Test.Instruction));
      auto Graph = makeELFRelocationGraph(
          Target::AArch64, Endianness::Little,
          llvm::MachO::ARM64_RELOC_PAGEOFF12, 4, Test.Address, 0x1000, 0, 0,
          false, std::move(Bytes), ObjectFormat::MachO);
      auto Result = applyRelocations(Graph);
      EXPECT_EQ(static_cast<bool>(Result), Test.Accepted);
      if (Test.Accepted) {
        EXPECT_EQ(*Internal::readUnsigned(Graph.getSections()[0].Content, 0, 4,
                                          Endianness::Little),
                  Test.Expected);
      }
    }
  }

  // Reject a shifted ADD without a change to the graph.
  {
    std::vector<WasmEdge::Byte> Bytes(16);
    ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                        UINT32_C(0x91400000)));
    auto Graph =
        makeELFRelocationGraph(Target::AArch64, Endianness::Little,
                               llvm::ELF::R_AARCH64_ADD_ABS_LO12_NC, 4, 0x1ABC,
                               0x1000, 0, 0, false, std::move(Bytes));
    const auto Snapshot = Graph;
    EXPECT_FALSE(applyRelocations(Graph));
    expectGraphStateEquals(Graph, Snapshot);
  }

  // Apply a 64-bit load to a D register.
  {
    std::vector<WasmEdge::Byte> Bytes(8);
    ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                        UINT32_C(0xFD400000)));
    auto Graph =
        makeELFRelocationGraph(Target::AArch64, Endianness::Little,
                               llvm::ELF::R_AARCH64_LDST64_ABS_LO12_NC, 4,
                               0x1AB8, 0x1000, 0, 0, false, std::move(Bytes));

    ASSERT_TRUE(applyRelocations(Graph));
    EXPECT_EQ(*Internal::readUnsigned(Graph.getSections()[0].Content, 0, 4,
                                      Endianness::Little),
              UINT32_C(0xFD455C00));
  }

  // Apply loads and stores of H and S registers.
  {
    struct Case {
      uint32_t Type;
      uint32_t Instruction;
      uint64_t Target;
      uint32_t Expected;
    };
    const std::array<Case, 2> Cases{{
        {llvm::ELF::R_AARCH64_LDST16_ABS_LO12_NC, UINT32_C(0x7D400000),
         UINT64_C(0x1AB8), UINT32_C(0x7D557000)},
        {llvm::ELF::R_AARCH64_LDST32_ABS_LO12_NC, UINT32_C(0xBD400000),
         UINT64_C(0x1ABC), UINT32_C(0xBD4ABC00)},
    }};
    for (const auto &Test : Cases) {
      std::vector<WasmEdge::Byte> Bytes(8);
      ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                          Test.Instruction));
      auto Graph = makeELFRelocationGraph(Target::AArch64, Endianness::Little,
                                          Test.Type, 4, Test.Target, 0x1000, 0,
                                          0, false, std::move(Bytes));

      auto Result = applyRelocations(Graph);
      ASSERT_TRUE(Result) << Result.error().Message;
      EXPECT_EQ(*Internal::readUnsigned(Graph.getSections()[0].Content, 0, 4,
                                        Endianness::Little),
                Test.Expected);
    }
  }

  // Reject invalid loads and stores without a change to the graph.
  {
    struct Case {
      uint32_t Type;
      uint32_t Instruction;
    };
    const std::array<Case, 4> Cases{{
        {llvm::ELF::R_AARCH64_LDST16_ABS_LO12_NC, UINT32_C(0xB9400000)},
        {llvm::ELF::R_AARCH64_LDST32_ABS_LO12_NC, UINT32_C(0x79400000)},
        {llvm::ELF::R_AARCH64_LDST16_ABS_LO12_NC, UINT32_C(0x78400000)},
        {llvm::ELF::R_AARCH64_LDST32_ABS_LO12_NC, UINT32_C(0xB8400000)},
    }};
    for (const auto &Test : Cases) {
      std::vector<WasmEdge::Byte> Bytes(8);
      ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                          Test.Instruction));
      auto Graph = makeELFRelocationGraph(Target::AArch64, Endianness::Little,
                                          Test.Type, 4, 0x1AB8, 0x1000, 0, 0,
                                          false, std::move(Bytes));
      const auto Snapshot = Graph;

      EXPECT_FALSE(applyRelocations(Graph));
      expectGraphStateEquals(Graph, Snapshot);
    }
  }
}

TEST(LinkerRelocationTest, AArch64GeneratedObject) {
  // Test relocations in generated AArch64 objects.
  //
  //   1.  Relocate ADRP pairs.
  //   2.  Relocate loads of FP and SIMD registers.
  //   3.  Relocate COFF addends.

  REQUIRE_LLVM_TARGET("aarch64-unknown-linux-gnu");

  // Relocate ADRP pairs.
  {
    auto Graph = ObjectReader::read(
        makeAssemblyObject(llvm::Triple("aarch64-unknown-linux-gnu"),
                           R"(.text
.globl f
.type f,%function
f:
  adrp x0, data
  add x0, x0, :lo12:data
  adrp x1, data
  ldr x1, [x1, :lo12:data]
  ret
.data
.p2align 3
data:
  .xword 0
)"),
        Target::AArch64);
    ASSERT_TRUE(Graph);
    ASSERT_EQ(Graph->getRelocations().size(), 4U);
    const std::array<uint32_t, 4> Types{{
        llvm::ELF::R_AARCH64_ADR_PREL_PG_HI21,
        llvm::ELF::R_AARCH64_ADD_ABS_LO12_NC,
        llvm::ELF::R_AARCH64_ADR_PREL_PG_HI21,
        llvm::ELF::R_AARCH64_LDST64_ABS_LO12_NC,
    }};
    for (size_t I = 0; I < Types.size(); ++I) {
      EXPECT_EQ(Graph->getRelocations()[I].Type, Types[I]);
    }
    ASSERT_TRUE(layout(*Graph, 0x1000));
    ASSERT_TRUE(applyRelocations(*Graph));
    const auto &First = Graph->getRelocations()[0];
    const auto &Symbol = Graph->getSymbols()[First.Symbol];
    const uint64_t TargetAddress =
        Graph->getSections()[Symbol.Section].Address + Symbol.Offset;
    const uint32_t Low12 = static_cast<uint32_t>(TargetAddress & 0xFFF);
    const auto &Text = Graph->getSections()[First.Section];
    EXPECT_EQ(*Internal::readUnsigned(Text.Content, 4, 4, Endianness::Little),
              UINT32_C(0x91000000) | (Low12 << 10));
    EXPECT_EQ(*Internal::readUnsigned(Text.Content, 12, 4, Endianness::Little),
              UINT32_C(0xF9400021) | ((Low12 >> 3) << 10));
  }

  // Relocate loads of FP and SIMD registers.
  {
    auto Graph = ObjectReader::read(
        makeAssemblyObject(llvm::Triple("aarch64-unknown-linux-gnu"),
                           R"(.text
.globl f
.type f,%function
f:
  adrp x0, hdata
  ldr h0, [x0, :lo12:hdata]
  adrp x1, sdata
  ldr s0, [x1, :lo12:sdata]
  ret
.data
.p2align 1
hdata:
  .hword 0
.p2align 2
sdata:
  .word 0
)"),
        Target::AArch64);
    ASSERT_TRUE(Graph);
    ASSERT_EQ(Graph->getRelocations().size(), 4U);
    EXPECT_EQ(Graph->getRelocations()[1].Type,
              llvm::ELF::R_AARCH64_LDST16_ABS_LO12_NC);
    EXPECT_EQ(Graph->getRelocations()[3].Type,
              llvm::ELF::R_AARCH64_LDST32_ABS_LO12_NC);
    ASSERT_TRUE(layout(*Graph, 0x1000));
    auto Result = applyRelocations(*Graph);
    ASSERT_TRUE(Result) << Result.error().Message;
  }

  // Relocate COFF addends.
  {
    const auto Object =
        makeAssemblyObject(llvm::Triple("aarch64-pc-windows-msvc"), R"(
.text
.globl f
.globl target
f:
  adrp x0, data+4097
  add x0, x0, :lo12:data+4097
  adrp x1, data-1
  add x1, x1, :lo12:data-1
  bl target+8
target:
  ret
.data
.p2align 4
.globl data
data:
  .xword 0
)");
    auto Graph = ObjectReader::read(Object, Target::AArch64);
    ASSERT_TRUE(Graph);
    ASSERT_EQ(Graph->getRelocations().size(), 4U);
    ASSERT_TRUE(PEWriter::layout(*Graph));
    const auto Before =
        Graph->getSections()[Graph->getRelocations()[0].Section].Content;
    EXPECT_TRUE(std::any_of(Before.begin(), Before.end(),
                            [](WasmEdge::Byte Value) { return Value != 0; }));
    ASSERT_TRUE(applyRelocations(*Graph));
    const auto &Text = Graph->getSections()[Graph->getRelocations()[0].Section];
    const auto DataSymbol =
        std::find_if(Graph->getSymbols().begin(), Graph->getSymbols().end(),
                     [](const auto &Symbol) { return Symbol.Name == "data"; });
    ASSERT_NE(DataSymbol, Graph->getSymbols().end());
    const uint64_t DataAddress =
        Graph->getSections()[DataSymbol->Section].Address + DataSymbol->Offset;
    const auto FirstADRP =
        Internal::readUnsigned(Text.Content, 0, 4, Endianness::Little);
    const auto SecondADRP =
        Internal::readUnsigned(Text.Content, 8, 4, Endianness::Little);
    ASSERT_TRUE(FirstADRP && SecondADRP);
    EXPECT_EQ(
        decodeAdrpTargetPage(static_cast<uint32_t>(*FirstADRP), Text.Address),
        (DataAddress + 4097) & ~UINT64_C(0xFFF));
    EXPECT_EQ(decodeAdrpTargetPage(static_cast<uint32_t>(*SecondADRP),
                                   Text.Address + 8),
              (DataAddress - 1) & ~UINT64_C(0xFFF));
    EXPECT_EQ(*Internal::readUnsigned(Text.Content, 4, 4, Endianness::Little),
              UINT32_C(0x91000000) | (((DataAddress + 4097) & 0xFFF) << 10));
    EXPECT_EQ(*Internal::readUnsigned(Text.Content, 12, 4, Endianness::Little),
              UINT32_C(0x91000021) | (((DataAddress - 1) & 0xFFF) << 10));
  }
}

TEST(LinkerRelocationTest, AArch64COFFAddend) {
  // Test AArch64 COFF implicit addends.
  //
  //   1.  Decode the addend of each relocation type.
  //   2.  Resolve byte addends of page relocations.
  //   3.  Reject malformed instructions.

  // Decode the addend of each relocation type.
  {
    constexpr uint64_t ImageBase = UINT64_C(0x180000000);
    struct Case {
      uint32_t Type;
      uint32_t Initial;
      uint64_t Target;
      uint64_t Patch;
      uint32_t Expected;
    };
    const std::array<Case, 5> Cases{{
        {llvm::COFF::IMAGE_REL_ARM64_ADDR32NB, 5, ImageBase + 0x2000,
         ImageBase + 0x1000, 0x2005},
        {llvm::COFF::IMAGE_REL_ARM64_BRANCH26, 0x94000002, ImageBase + 0x1100,
         ImageBase + 0x1000, 0x94000042},
        {llvm::COFF::IMAGE_REL_ARM64_BRANCH26, 0x97FFFFFF, ImageBase + 0x1100,
         ImageBase + 0x1000, 0x9400003F},
        {llvm::COFF::IMAGE_REL_ARM64_PAGEOFFSET_12A, 0x91001400,
         ImageBase + 0x1FFC, ImageBase + 0x1000, 0x91000400},
        {llvm::COFF::IMAGE_REL_ARM64_PAGEOFFSET_12L, 0xF9400800,
         ImageBase + 0x1FF8, ImageBase + 0x1000, 0xF9400400},
    }};
    for (const auto &Test : Cases) {
      std::vector<WasmEdge::Byte> Bytes(8);
      ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                          Test.Initial));
      auto Graph = makeELFRelocationGraph(
          Target::AArch64, Endianness::Little, Test.Type, 4, Test.Target,
          Test.Patch, 0, 0, true, std::move(Bytes), ObjectFormat::COFF);
      ASSERT_TRUE(Graph.setImageBase(ImageBase));
      ASSERT_TRUE(applyRelocations(Graph));
      EXPECT_EQ(*Internal::readUnsigned(Graph.getSections()[0].Content, 0, 4,
                                        Endianness::Little),
                Test.Expected)
          << Test.Type;
    }

    std::vector<WasmEdge::Byte> SIMD(8);
    ASSERT_TRUE(Internal::writeUnsigned(SIMD, 0, 4, Endianness::Little,
                                        UINT32_C(0x3DC00400)));
    auto SIMDGraph = makeELFRelocationGraph(
        Target::AArch64, Endianness::Little,
        llvm::COFF::IMAGE_REL_ARM64_PAGEOFFSET_12L, 4, ImageBase + 0x1FF0,
        ImageBase + 0x1000, 0, 0, true, std::move(SIMD), ObjectFormat::COFF);
    ASSERT_TRUE(applyRelocations(SIMDGraph));
    EXPECT_EQ(*Internal::readUnsigned(SIMDGraph.getSections()[0].Content, 0, 4,
                                      Endianness::Little),
              UINT32_C(0x3DC00000));
  }

  // Resolve byte addends of page relocations.
  {
    constexpr uint64_t ImageBase = UINT64_C(0x180000000);
    struct Case {
      uint32_t Initial;
      uint64_t Target;
      uint64_t Patch;
      uint64_t ExpectedPage;
      bool Accepted;
    };
    const std::array<Case, 8> Cases{{
        {UINT32_C(0xB0000000), ImageBase + 0x5000, ImageBase + 0x1000,
         ImageBase + 0x5000, true},
        {UINT32_C(0xF0FFFFE0), ImageBase + 0x5001, ImageBase + 0x1000,
         ImageBase + 0x5000, true},
        {UINT32_C(0xB0000000), ImageBase + (UINT64_C(1048575) << 12), ImageBase,
         ImageBase + (UINT64_C(1048575) << 12), true},
        {UINT32_C(0xF0FFFFE0), ImageBase - (UINT64_C(1048576) << 12) + 1,
         ImageBase, ImageBase - (UINT64_C(1048576) << 12), true},
        {UINT32_C(0xB0008000), ImageBase + (UINT64_C(1048575) << 12), ImageBase,
         0, false},
        {UINT32_C(0xF0FF7FE0), ImageBase - (UINT64_C(1048576) << 12), ImageBase,
         0, false},
        {UINT32_C(0xB0000000), UINT64_MAX, ImageBase, 0, false},
        {UINT32_C(0xF0FFFFE0), 0, ImageBase, 0, false},
    }};
    for (const auto &Test : Cases) {
      std::vector<WasmEdge::Byte> Bytes(8);
      ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                          Test.Initial));
      auto Graph = makeELFRelocationGraph(
          Target::AArch64, Endianness::Little,
          llvm::COFF::IMAGE_REL_ARM64_PAGEBASE_REL21, 4, Test.Target,
          Test.Patch, 0, 0, true, std::move(Bytes), ObjectFormat::COFF);
      const auto Snapshot = Graph;
      ASSERT_EQ(static_cast<bool>(applyRelocations(Graph)), Test.Accepted)
          << Test.Initial;
      if (!Test.Accepted) {
        expectGraphStateEquals(Graph, Snapshot);
        continue;
      }
      const auto Instruction = Internal::readUnsigned(
          Graph.getSections()[0].Content, 0, 4, Endianness::Little);
      ASSERT_TRUE(Instruction);
      EXPECT_EQ(
          decodeAdrpTargetPage(static_cast<uint32_t>(*Instruction), Test.Patch),
          Test.ExpectedPage);
    }
  }

  // Reject malformed instructions.
  {
    for (const auto Type : {llvm::COFF::IMAGE_REL_ARM64_BRANCH26,
                            llvm::COFF::IMAGE_REL_ARM64_PAGEBASE_REL21,
                            llvm::COFF::IMAGE_REL_ARM64_PAGEOFFSET_12A,
                            llvm::COFF::IMAGE_REL_ARM64_PAGEOFFSET_12L}) {
      std::vector<WasmEdge::Byte> Bytes(8);
      ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                          UINT32_C(0xD503201F)));
      auto Graph = makeELFRelocationGraph(Target::AArch64, Endianness::Little,
                                          Type, 4, UINT64_C(0x180002000),
                                          UINT64_C(0x180001000), 0, 0, true,
                                          std::move(Bytes), ObjectFormat::COFF);
      const auto Snapshot = Graph;
      EXPECT_FALSE(applyRelocations(Graph)) << Type;
      expectGraphStateEquals(Graph, Snapshot);
    }
  }
}

TEST(LinkerRelocationTest, RISCVDataAndCall) {
  // Test RISC-V data and call relocations.
  //
  //   1.  Apply absolute, call, and unwind relocations.
  //   2.  Encode the CALL_PLT and PCREL_LO12_S types.

  // Apply absolute, call, and unwind relocations.
  {
    auto Absolute = makeELFRelocationGraph(Target::RISCV64, Endianness::Little,
                                           2, 8, 0x2000, 0x1000, 0, -8);
    ASSERT_TRUE(applyRelocations(Absolute));
    EXPECT_EQ(*Internal::readUnsigned(Absolute.getSections()[0].Content, 0, 8,
                                      Endianness::Little),
              0x1FF8U);
    ASSERT_EQ(Absolute.getRebases().size(), 1U);

    std::vector<WasmEdge::Byte> CallBytes(16);
    ASSERT_TRUE(Internal::writeUnsigned(CallBytes, 0, 4, Endianness::Little,
                                        UINT32_C(0x00000097)));
    ASSERT_TRUE(Internal::writeUnsigned(CallBytes, 4, 4, Endianness::Little,
                                        UINT32_C(0x000080E7)));
    auto Call = makeELFRelocationGraph(Target::RISCV64, Endianness::Little, 18,
                                       8, 0x11234, 0x10000, 0, 0, false,
                                       std::move(CallBytes));
    ASSERT_TRUE(applyRelocations(Call));
    EXPECT_EQ(*Internal::readUnsigned(Call.getSections()[0].Content, 0, 4,
                                      Endianness::Little),
              UINT32_C(0x00001097));
    EXPECT_EQ(*Internal::readUnsigned(Call.getSections()[0].Content, 4, 4,
                                      Endianness::Little),
              UINT32_C(0x234080E7));

    auto Unwind = makeELFRelocationGraph(Target::RISCV64, Endianness::Little,
                                         57, 4, 0x0F00, 0x1000, 0, 4);
    ASSERT_TRUE(applyRelocations(Unwind));
    EXPECT_EQ(*Internal::readSigned(Unwind.getSections()[0].Content, 0, 4,
                                    Endianness::Little),
              -0xFC);
  }

  // Encode the CALL_PLT and PCREL_LO12_S types.
  {
    std::vector<WasmEdge::Byte> CallBytes(16);
    ASSERT_TRUE(Internal::writeUnsigned(CallBytes, 0, 4, Endianness::Little,
                                        UINT32_C(0x00000097)));
    ASSERT_TRUE(Internal::writeUnsigned(CallBytes, 4, 4, Endianness::Little,
                                        UINT32_C(0x000080E7)));
    auto Call = makeELFRelocationGraph(
        Target::RISCV64, Endianness::Little, llvm::ELF::R_RISCV_CALL_PLT, 8,
        0x11234, 0x10000, 0, 0, false, std::move(CallBytes));
    ASSERT_TRUE(applyRelocations(Call));
    EXPECT_EQ(*Internal::readUnsigned(Call.getSections()[0].Content, 0, 4,
                                      Endianness::Little),
              UINT32_C(0x00001097));
    EXPECT_EQ(*Internal::readUnsigned(Call.getSections()[0].Content, 4, 4,
                                      Endianness::Little),
              UINT32_C(0x234080E7));

    LinkGraph Store(Target::RISCV64, Endianness::Little);
    ASSERT_TRUE(Store.beginInput("store.o"));
    std::vector<WasmEdge::Byte> Bytes(8);
    ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                        UINT32_C(0x00000297)));
    ASSERT_TRUE(Internal::writeUnsigned(Bytes, 4, 4, Endianness::Little,
                                        UINT32_C(0x0052A023)));
    auto Text = Store.addSection(
        Section{".text", SectionKind::Text, 4, 8, 0x1000, 0, std::move(Bytes)});
    auto Data = Store.addSection(
        Section{".data", SectionKind::Data, 4, 4, 0x2234, 0, {0}});
    ASSERT_TRUE(Text && Data);
    auto TargetSymbol = Store.addSymbol(Symbol{"target", *Data, 0, 4, false});
    auto HighSite = Store.addSymbol(Symbol{"high", *Text, 0, 0, false});
    ASSERT_TRUE(TargetSymbol && HighSite);
    ASSERT_TRUE(Store.addRelocation(
        Relocation{*Text, 0, llvm::ELF::R_RISCV_PCREL_HI20, *TargetSymbol, 0,
                   false, ObjectFormat::ELF, 4}));
    ASSERT_TRUE(Store.addRelocation(
        Relocation{*Text, 4, llvm::ELF::R_RISCV_PCREL_LO12_S, *HighSite, 0,
                   false, ObjectFormat::ELF, 4}));
    ASSERT_TRUE(applyRelocations(Store));
    EXPECT_EQ(*Internal::readUnsigned(Store.getSections()[0].Content, 4, 4,
                                      Endianness::Little),
              UINT32_C(0x2252AA23));
  }
}

TEST(LinkerRelocationTest, RISCVGeneratedDifference) {
  // Test symbol differences in generated RISC-V objects.
  //
  //   1.  Read a 32-bit difference.
  //   2.  Read a byte difference.

#if LLVM_VERSION_MAJOR < 15
  GTEST_SKIP() << "the RISC-V assembler cannot represent cross-section "
                  "symbol differences before LLVM 15; direct relocation logic "
                  "is tested separately";
#endif
  REQUIRE_LLVM_TARGET("riscv64-unknown-linux-gnu");

  // Read a 32-bit difference.
  {
    constexpr std::string_view Assembly = R"(
    .pushsection .rodata.symbol_begin,"a",@progbits
  begin:
    .byte 0
    .popsection
    .pushsection .rodata.symbol_end,"a",@progbits
  end:
    .byte 0
    .popsection
    .pushsection .rodata.symbol_difference,"a",@progbits
    .globl symbol_difference
  symbol_difference:
    .word end - begin
    .popsection
  )";
    const auto Object =
        makeObject(llvm::Triple("riscv64-unknown-linux-gnu"), false, false,
                   "f0", {}, true, true, "generic-rv64", "+a", false, false,
                   false, false, false, false, Assembly.data());
    auto Graph = ObjectReader::read(Object, Target::RISCV64);
    ASSERT_TRUE(Graph);
    std::set<uint32_t> Types;
    for (const auto &Relocation : Graph->getRelocations()) {
      if (Relocation.Type == llvm::ELF::R_RISCV_ADD32 ||
          Relocation.Type == llvm::ELF::R_RISCV_SUB32) {
        Types.insert(Relocation.Type);
        EXPECT_EQ(Relocation.PatchSize, 4U);
      }
    }
    EXPECT_EQ(Types, (std::set<uint32_t>{llvm::ELF::R_RISCV_ADD32,
                                         llvm::ELF::R_RISCV_SUB32}));
  }

  // Read a byte difference.
  {
    constexpr std::string_view Assembly = R"(
    .pushsection .rodata.symbol_begin,"a",@progbits
  begin:
    .byte 0
    .popsection
    .pushsection .rodata.symbol_end,"a",@progbits
  end:
    .byte 0
    .popsection
    .pushsection .rodata.symbol_difference,"a",@progbits
  symbol_difference:
    .byte end - begin
    .popsection
  )";
    const auto Object =
        makeObject(llvm::Triple("riscv64-unknown-linux-gnu"), false, false,
                   "f0", {}, true, true, "generic-rv64", "+a", false, false,
                   false, false, false, false, Assembly.data());
    auto Graph = ObjectReader::read(Object, Target::RISCV64);
    ASSERT_TRUE(Graph);
    std::set<uint32_t> Types;
    for (const auto &Relocation : Graph->getRelocations()) {
      if (Relocation.Type == llvm::ELF::R_RISCV_ADD8 ||
          Relocation.Type == llvm::ELF::R_RISCV_SET8 ||
          Relocation.Type == llvm::ELF::R_RISCV_SUB8) {
        Types.insert(Relocation.Type);
        EXPECT_EQ(Relocation.PatchSize, 1U);
      }
    }
    EXPECT_TRUE(Types == (std::set<uint32_t>{llvm::ELF::R_RISCV_ADD8,
                                             llvm::ELF::R_RISCV_SUB8}) ||
                Types == (std::set<uint32_t>{llvm::ELF::R_RISCV_SET8,
                                             llvm::ELF::R_RISCV_SUB8}));
  }
}

TEST(LinkerRelocationTest, RISCVSymbolDifference) {
  // Test RISC-V symbol difference relocations.
  //
  //   1.  Apply 32-bit pairs in either order with wraparound.
  //   2.  Apply a 6-bit pair and keep the high bits.
  //   3.  Reject a 6-bit record that is paired with a byte record.
  //   4.  Reject malformed pairs without a change to the graph.

  // Apply 32-bit pairs in either order with wraparound.
  {
    struct Case {
      uint64_t AddOffset;
      uint64_t SubOffset;
      uint32_t Expected;
    };
    const std::array<Case, 2> Cases{{
        {31, 4, UINT32_C(0x00000015)},
        {4, 31, UINT32_C(0xFFFFFFDF)},
    }};
    for (const auto &Test : Cases) {
      for (const bool Reverse : {false, true}) {
        LinkGraph Graph(Target::RISCV64, Endianness::Little);
        ASSERT_TRUE(Graph.beginInput("difference.o"));
        std::vector<WasmEdge::Byte> Bytes(4);
        ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                            UINT32_C(0xFFFFFFF0)));
        auto Field = Graph.addSection(Section{".data", SectionKind::Data, 4, 4,
                                              0x1000, 0, std::move(Bytes)});
        auto Symbols = Graph.addSection(
            Section{".symbols", SectionKind::Data, 1, 32, UINT64_MAX - 31, 0,
                    std::vector<WasmEdge::Byte>(32)});
        ASSERT_TRUE(Field && Symbols);
        auto AddSymbol =
            Graph.addSymbol(Symbol{"add", *Symbols, Test.AddOffset, 0, false});
        auto SubSymbol =
            Graph.addSymbol(Symbol{"sub", *Symbols, Test.SubOffset, 0, false});
        ASSERT_TRUE(AddSymbol && SubSymbol);
        const Relocation Add{
            *Field, 0,     llvm::ELF::R_RISCV_ADD32, *AddSymbol,
            7,      false, ObjectFormat::ELF,        4};
        const Relocation Sub{
            *Field, 0,     llvm::ELF::R_RISCV_SUB32, *SubSymbol,
            -3,     false, ObjectFormat::ELF,        4};
        ASSERT_TRUE(Graph.addRelocation(Reverse ? Sub : Add));
        ASSERT_TRUE(Graph.addRelocation(Reverse ? Add : Sub));
        ASSERT_TRUE(applyRelocations(Graph));
        EXPECT_EQ(*Internal::readUnsigned(Graph.getSections()[*Field].Content,
                                          0, 4, Endianness::Little),
                  Test.Expected);
      }
    }
  }

  // Apply a 6-bit pair and keep the high bits.
  {
    for (const bool Reverse : {false, true}) {
      LinkGraph Graph(Target::RISCV64, Endianness::Little);
      ASSERT_TRUE(Graph.beginInput("advance.o"));
      auto Field = Graph.addSection(
          Section{".eh_frame", SectionKind::Data, 1, 1, 0x1000, 0, {0x7F}});
      auto Symbols =
          Graph.addSection(Section{".text", SectionKind::Text, 4, 128, 0x2000,
                                   0, std::vector<WasmEdge::Byte>(128)});
      ASSERT_TRUE(Field && Symbols);
      auto Begin = Graph.addSymbol(Symbol{"begin", *Symbols, 4, 0, false});
      auto End = Graph.addSymbol(Symbol{"end", *Symbols, 90, 0, false});
      ASSERT_TRUE(Begin && End);
      const Relocation Set{*Field, 0,     llvm::ELF::R_RISCV_SET6, *End,
                           0,      false, ObjectFormat::ELF,       1};
      const Relocation Sub{*Field, 0,     llvm::ELF::R_RISCV_SUB6, *Begin,
                           0,      false, ObjectFormat::ELF,       1};
      ASSERT_TRUE(Graph.addRelocation(Reverse ? Sub : Set));
      ASSERT_TRUE(Graph.addRelocation(Reverse ? Set : Sub));
      ASSERT_TRUE(applyRelocations(Graph));
      EXPECT_EQ(Graph.getSections()[*Field].Content[0],
                0x40 | ((90 - 4) & 0x3F));
    }
  }

  // Reject a 6-bit record that is paired with a byte record.
  {
    LinkGraph Graph(Target::RISCV64, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("advance.o"));
    auto Data = Graph.addSection(
        Section{".data", SectionKind::Data, 1, 1, 0x1000, 0, {0x40}});
    ASSERT_TRUE(Data);
    auto TargetSymbol = Graph.addSymbol(Symbol{"symbol", *Data, 0, 0, false});
    ASSERT_TRUE(TargetSymbol);
    ASSERT_TRUE(Graph.addRelocation(
        Relocation{*Data, 0, llvm::ELF::R_RISCV_SET6, *TargetSymbol, 0, false,
                   ObjectFormat::ELF, 1}));
    ASSERT_TRUE(Graph.addRelocation(
        Relocation{*Data, 0, llvm::ELF::R_RISCV_SUB8, *TargetSymbol, 0, false,
                   ObjectFormat::ELF, 1}));
    EXPECT_FALSE(Graph.validate());
  }

  // Reject malformed pairs without a change to the graph.
  {
    for (const uint32_t SecondType :
         {llvm::ELF::R_RISCV_ADD32, llvm::ELF::R_RISCV_32_PCREL}) {
      LinkGraph Graph(Target::RISCV64, Endianness::Little);
      ASSERT_TRUE(Graph.beginInput("malformed.o"));
      auto Data = Graph.addSection(
          Section{".data", SectionKind::Data, 4, 4, 0x1000, 0, {1, 2, 3, 4}});
      ASSERT_TRUE(Data);
      auto TargetSymbol = Graph.addSymbol(Symbol{"symbol", *Data, 0, 0, false});
      ASSERT_TRUE(TargetSymbol);
      ASSERT_TRUE(Graph.addRelocation(
          Relocation{*Data, 0, llvm::ELF::R_RISCV_ADD32, *TargetSymbol, 0,
                     false, ObjectFormat::ELF, 4}));
      ASSERT_TRUE(
          Graph.addRelocation(Relocation{*Data, 0, SecondType, *TargetSymbol, 0,
                                         false, ObjectFormat::ELF, 4}));
      EXPECT_FALSE(Graph.validate());
      const auto Snapshot = Graph;
      EXPECT_FALSE(applyRelocations(Graph));
      expectGraphStateEquals(Graph, Snapshot);
    }
  }
}

TEST(LinkerRelocationTest, RISCVPcrelPair) {
  // Test RISC-V PC-relative pairs.
  //
  //   1.  Pair a low part with its high part and accept RELAX.
  //   2.  Pair a low part that comes before its high part.
  //   3.  Reject a malformed high part before a change to the graph.
  //   4.  Reject a missing pair and invalid opcodes.
  //   5.  Check the range of the rounded high part.

  // Pair a low part with its high part and accept RELAX.
  {
    LinkGraph Graph(Target::RISCV64, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("input.o"));
    std::vector<WasmEdge::Byte> Bytes(12);
    ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                        UINT32_C(0x00000297)));
    ASSERT_TRUE(Internal::writeUnsigned(Bytes, 4, 4, Endianness::Little,
                                        UINT32_C(0x00028293)));
    auto Text = Graph.addSection(Section{".text", SectionKind::Text, 4, 12,
                                         0x1000, 0, std::move(Bytes)});
    auto Data = Graph.addSection(
        Section{".data", SectionKind::Data, 1, 1, 0x2234, 0, {0}});
    ASSERT_TRUE(Text && Data);
    auto TargetSymbol = Graph.addSymbol(Symbol{"target", *Data, 0, 1, false});
    auto HighSite = Graph.addSymbol(Symbol{"high", *Text, 0, 0, false});
    ASSERT_TRUE(TargetSymbol && HighSite);
    ASSERT_TRUE(Graph.addRelocation(Relocation{*Text, 0, 23, *TargetSymbol, 0,
                                               false, ObjectFormat::ELF, 4}));
    ASSERT_TRUE(Graph.addRelocation(
        Relocation{*Text, 4, 24, *HighSite, 0, false, ObjectFormat::ELF, 4}));
    ASSERT_TRUE(Graph.addRelocation(Relocation{*Text, 0, 51, *TargetSymbol, 0,
                                               false, ObjectFormat::ELF, 0}));
    ASSERT_TRUE(applyRelocations(Graph));
    EXPECT_EQ(*Internal::readUnsigned(Graph.getSections()[0].Content, 0, 4,
                                      Endianness::Little),
              UINT32_C(0x00001297));
    EXPECT_EQ(*Internal::readUnsigned(Graph.getSections()[0].Content, 4, 4,
                                      Endianness::Little),
              UINT32_C(0x23428293));
  }

  // Pair a low part that comes before its high part.
  {
    LinkGraph Graph(Target::RISCV64, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("input.o"));
    std::vector<WasmEdge::Byte> Bytes(8);
    ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                        UINT32_C(0x00000297)));
    ASSERT_TRUE(Internal::writeUnsigned(Bytes, 4, 4, Endianness::Little,
                                        UINT32_C(0x00028293)));
    auto Text = Graph.addSection(
        Section{".text", SectionKind::Text, 4, 8, 0x1000, 0, std::move(Bytes)});
    auto Data = Graph.addSection(
        Section{".data", SectionKind::Data, 1, 1, 0x2234, 0, {0}});
    ASSERT_TRUE(Text && Data);
    auto TargetSymbol = Graph.addSymbol(Symbol{"target", *Data, 0, 1, false});
    auto HighSite = Graph.addSymbol(Symbol{"high", *Text, 0, 0, false});
    ASSERT_TRUE(TargetSymbol && HighSite);
    ASSERT_TRUE(Graph.addRelocation(
        Relocation{*Text, 4, llvm::ELF::R_RISCV_PCREL_LO12_I, *HighSite, 0,
                   false, ObjectFormat::ELF, 4}));
    ASSERT_TRUE(Graph.addRelocation(
        Relocation{*Text, 0, llvm::ELF::R_RISCV_PCREL_HI20, *TargetSymbol, 0,
                   false, ObjectFormat::ELF, 4}));
    ASSERT_TRUE(applyRelocations(Graph));
    EXPECT_EQ(*Internal::readUnsigned(Graph.getSections()[0].Content, 0, 4,
                                      Endianness::Little),
              UINT32_C(0x00001297));
    EXPECT_EQ(*Internal::readUnsigned(Graph.getSections()[0].Content, 4, 4,
                                      Endianness::Little),
              UINT32_C(0x23428293));
  }

  // Reject a malformed high part before a change to the graph.
  {
    LinkGraph Graph(Target::RISCV64, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("input.o"));
    std::vector<WasmEdge::Byte> Bytes(8);
    ASSERT_TRUE(Internal::writeUnsigned(Bytes, 4, 4, Endianness::Little,
                                        UINT32_C(0x00028293)));
    auto Text = Graph.addSection(
        Section{".text", SectionKind::Text, 4, 8, 0x1000, 0, std::move(Bytes)});
    auto Data = Graph.addSection(
        Section{".data", SectionKind::Data, 1, 1, 0x2234, 0, {0}});
    ASSERT_TRUE(Text && Data);
    auto TargetSymbol = Graph.addSymbol(Symbol{"target", *Data, 0, 1, false});
    auto HighSite = Graph.addSymbol(Symbol{"high", *Text, 0, 0, false});
    ASSERT_TRUE(TargetSymbol && HighSite);
    ASSERT_TRUE(Graph.addRelocation(
        Relocation{*Text, 4, llvm::ELF::R_RISCV_PCREL_LO12_I, *HighSite, 0,
                   false, ObjectFormat::ELF, 4}));
    ASSERT_TRUE(Graph.addRelocation(
        Relocation{*Text, 0, llvm::ELF::R_RISCV_PCREL_HI20, *TargetSymbol, 0,
                   false, ObjectFormat::ELF, 4}));
    const auto Snapshot = Graph;
    EXPECT_FALSE(applyRelocations(Graph));
    expectGraphStateEquals(Graph, Snapshot);
  }

  // Reject a missing pair and invalid opcodes.
  {
    std::vector<WasmEdge::Byte> Bytes(16);
    ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                        UINT32_C(0x00000293)));
    auto Missing =
        makeELFRelocationGraph(Target::RISCV64, Endianness::Little, 24, 4,
                               0x1000, 0x1000, 0, 0, false, std::move(Bytes));
    EXPECT_FALSE(applyRelocations(Missing));

    auto BadCall = makeELFRelocationGraph(Target::RISCV64, Endianness::Little,
                                          18, 8, 0x1100, 0x1000);
    EXPECT_FALSE(applyRelocations(BadCall));
  }

  // Check the range of the rounded high part.
  {
    constexpr uint64_t PatchAddress = UINT64_C(0x200000000);
    struct Case {
      int64_t Delta;
      bool Accepted;
      int64_t RoundedDelta;
    };
    const std::array<Case, 4> Cases{{
        {-INT64_C(0x80000800), true, -INT64_C(0x80000000)},
        {-INT64_C(0x80000801), false, 0},
        {INT64_C(0x7FFFF7FF), true, INT64_C(0x7FFFF000)},
        {INT64_C(0x7FFFF800), false, 0},
    }};
    for (const uint32_t Type :
         {llvm::ELF::R_RISCV_CALL, llvm::ELF::R_RISCV_CALL_PLT}) {
      for (const auto &Test : Cases) {
        std::vector<WasmEdge::Byte> Bytes(16);
        ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                            UINT32_C(0x00000097)));
        ASSERT_TRUE(Internal::writeUnsigned(Bytes, 4, 4, Endianness::Little,
                                            UINT32_C(0x000080E7)));
        const uint64_t TargetAddress =
            Test.Delta < 0 ? PatchAddress - static_cast<uint64_t>(-Test.Delta)
                           : PatchAddress + static_cast<uint64_t>(Test.Delta);
        auto Graph = makeELFRelocationGraph(
            Target::RISCV64, Endianness::Little, Type, 8, TargetAddress,
            PatchAddress, 0, 0, false, std::move(Bytes));
        const auto Snapshot = Graph;
        ASSERT_EQ(static_cast<bool>(applyRelocations(Graph)), Test.Accepted)
            << Type << " " << Test.Delta;
        if (!Test.Accepted) {
          expectGraphStateEquals(Graph, Snapshot);
          continue;
        }
        const auto High = Internal::readUnsigned(Graph.getSections()[0].Content,
                                                 0, 4, Endianness::Little);
        const auto Low = Internal::readUnsigned(Graph.getSections()[0].Content,
                                                4, 4, Endianness::Little);
        ASSERT_TRUE(High && Low);
        const int64_t HighDelta = static_cast<int32_t>(
            static_cast<uint32_t>(*High) & UINT32_C(0xFFFFF000));
        const int64_t LowDelta =
            static_cast<int32_t>(static_cast<uint32_t>(*Low) &
                                 UINT32_C(0xFFF00000)) >>
            20;
        EXPECT_EQ(PatchAddress + static_cast<uint64_t>(HighDelta) +
                      static_cast<uint64_t>(LowDelta),
                  TargetAddress);
      }
    }

    for (const auto &Test : Cases) {
      std::vector<WasmEdge::Byte> Bytes(16);
      ASSERT_TRUE(Internal::writeUnsigned(Bytes, 0, 4, Endianness::Little,
                                          UINT32_C(0x00000297)));
      const uint64_t TargetAddress =
          Test.Delta < 0 ? PatchAddress - static_cast<uint64_t>(-Test.Delta)
                         : PatchAddress + static_cast<uint64_t>(Test.Delta);
      auto Graph = makeELFRelocationGraph(
          Target::RISCV64, Endianness::Little, llvm::ELF::R_RISCV_PCREL_HI20, 4,
          TargetAddress, PatchAddress, 0, 0, false, std::move(Bytes));
      const auto Snapshot = Graph;
      ASSERT_EQ(static_cast<bool>(applyRelocations(Graph)), Test.Accepted)
          << Test.Delta;
      if (!Test.Accepted) {
        expectGraphStateEquals(Graph, Snapshot);
        continue;
      }
      const auto High = Internal::readUnsigned(Graph.getSections()[0].Content,
                                               0, 4, Endianness::Little);
      ASSERT_TRUE(High);
      const int64_t HighDelta = static_cast<int32_t>(
          static_cast<uint32_t>(*High) & UINT32_C(0xFFFFF000));
      EXPECT_EQ(PatchAddress + static_cast<uint64_t>(HighDelta),
                static_cast<uint64_t>(static_cast<int64_t>(PatchAddress) +
                                      Test.RoundedDelta));
    }
  }
}

TEST(LinkerRelocationTest, RISCVMisalignedSites) {
  REQUIRE_LLVM_TARGET("riscv64-unknown-linux-gnu");
#if LLVM_VERSION_MAJOR < 11
  GTEST_SKIP() << "the RISC-V assembler resolves local calls without a "
                  "relocation before LLVM 11";
#endif
  const auto ObjectBytes =
      makeAssemblyObject(llvm::Triple("riscv64-unknown-linux-gnu"), R"(
.text
.globl caller
caller:
  c.nop
  call target
.Lhi:
  auipc a0, %pcrel_hi(gvar)
  lw a1, %pcrel_lo(.Lhi)(a0)
  ret
.globl target
target:
  ret
.data
.globl gvar
gvar:
  .word 0
)",
                         "+c");
  auto Graph = ObjectReader::read(ObjectBytes, Target::RISCV64);
  ASSERT_TRUE(Graph);
  std::set<uint64_t> Offsets;
  for (const auto &Relocation : Graph->getRelocations()) {
    Offsets.insert(Relocation.Offset);
  }
  EXPECT_NE(Offsets.find(2), Offsets.end());
  ASSERT_TRUE(layout(*Graph, 0x1000));
  EXPECT_TRUE(applyRelocations(*Graph));
}

TEST(LinkerRelocationTest, RISCVFloatLoadsAndStores) {
  REQUIRE_LLVM_TARGET("riscv64-unknown-linux-gnu");
  const auto ObjectBytes =
      makeAssemblyObject(llvm::Triple("riscv64-unknown-linux-gnu"), R"(
.text
.globl fpaccess
fpaccess:
.Lstore:
  auipc a0, %pcrel_hi(gvar)
  fsd fa0, %pcrel_lo(.Lstore)(a0)
.Lload:
  auipc a1, %pcrel_hi(gvar)
  fld fa1, %pcrel_lo(.Lload)(a1)
  ret
.data
.globl gvar
gvar:
  .dword 0
)",
                         "+d");
  auto Graph = ObjectReader::read(ObjectBytes, Target::RISCV64);
  ASSERT_TRUE(Graph);
  ASSERT_TRUE(layout(*Graph, 0x1000));
  EXPECT_TRUE(applyRelocations(*Graph));
}

TEST(LinkerRelocationTest, S390X) {
  // Test s390x relocations.
  //
  //   1.  Apply absolute and PC-relative relocations.
  //   2.  Check the range and alignment of doubled displacements.
  //   3.  Reject a distance that does not fit.

  // Apply absolute and PC-relative relocations.
  {
    auto Absolute = makeELFRelocationGraph(Target::S390X, Endianness::Big, 22,
                                           8, 0x2000, 0x1000, 0, -8);
    ASSERT_TRUE(applyRelocations(Absolute));
    EXPECT_EQ(*Internal::readUnsigned(Absolute.getSections()[0].Content, 0, 8,
                                      Endianness::Big),
              0x1FF8U);
    ASSERT_EQ(Absolute.getRebases().size(), 1U);

    auto PC32 = makeELFRelocationGraph(Target::S390X, Endianness::Big, 5, 4,
                                       0x0F00, 0x1000, 0, 4);
    ASSERT_TRUE(applyRelocations(PC32));
    EXPECT_EQ(*Internal::readSigned(PC32.getSections()[0].Content, 0, 4,
                                    Endianness::Big),
              -0xFC);
  }

  // Check the range and alignment of doubled displacements.
  {
    struct Case {
      int64_t Delta;
      bool Accepted;
    };
    const std::array<Case, 6> Cases{{
        {-INT64_C(4294967296), true},
        {INT64_C(4294967294), true},
        {-INT64_C(4294967298), false},
        {INT64_C(4294967296), false},
        {2, true},
        {1, false},
    }};
    constexpr uint64_t Patch = UINT64_C(0x200000000);
    for (const uint32_t Type : {19U, 20U}) {
      for (const auto &Test : Cases) {
        const uint64_t Target = Test.Delta < 0
                                    ? Patch - static_cast<uint64_t>(-Test.Delta)
                                    : Patch + static_cast<uint64_t>(Test.Delta);
        auto Graph = makeELFRelocationGraph(Target::S390X, Endianness::Big,
                                            Type, 4, Target, Patch);
        EXPECT_EQ(static_cast<bool>(applyRelocations(Graph)), Test.Accepted);
      }
    }

    auto Little =
        makeELFRelocationGraph(Target::S390X, Endianness::Little, 5, 4, 0x1100);
    EXPECT_FALSE(applyRelocations(Little));
  }

  // Reject a distance that does not fit.
  {
    expectRelocationFailure(
        makeELFRelocationGraph(Target::S390X, Endianness::Big,
                               llvm::ELF::R_390_PC32, 4, UnreachableAddress),
        "PC-relative relocation overflows");
  }
}

void expectManyAdjacentAbsoluteRelocations(Target Architecture,
                                           Endianness Endian, uint32_t Type,
                                           uint8_t Width) {
  constexpr uint32_t RelocationCount = 20000;
  LinkGraph Graph(Architecture, Endian);
  ASSERT_TRUE(Graph.beginInput("many-absolute.o"));
  auto Data = Graph.addSection(
      Section{".data", SectionKind::Data, Width,
              static_cast<uint64_t>(RelocationCount) * Width, 0x1000, 0,
              std::vector<WasmEdge::Byte>(static_cast<size_t>(RelocationCount) *
                                          Width)});
  auto TargetSection = Graph.addSection(
      Section{".target", SectionKind::Data, 1, 1, 0x2000, 0, {0}});
  ASSERT_TRUE(Data && TargetSection);
  auto TargetSymbol =
      Graph.addSymbol(Symbol{"target", *TargetSection, 0, 1, false});
  ASSERT_TRUE(TargetSymbol);
  for (uint32_t I = 0; I < RelocationCount; ++I) {
    ASSERT_TRUE(Graph.addRelocation(
        Relocation{*Data, static_cast<uint64_t>(I) * Width, Type, *TargetSymbol,
                   0, false, ObjectFormat::ELF, Width}));
  }

  ASSERT_TRUE(applyRelocations(Graph));
  ASSERT_EQ(Graph.getRebases().size(), RelocationCount);
  for (uint32_t I = 0; I < RelocationCount; ++I) {
    EXPECT_EQ(Graph.getRebases()[I].Section, *Data);
    EXPECT_EQ(Graph.getRebases()[I].Offset, static_cast<uint64_t>(I) * Width);
    EXPECT_EQ(Graph.getRebases()[I].Width, Width);
  }
}

TEST(LinkerRelocationTest, ManyAdjacentRelocations) {
  // Test many adjacent absolute relocations.
  //
  //   1.  Apply x86-64 relocations.
  //   2.  Apply ARM relocations.
  //   3.  Apply AArch64 relocations.
  //   4.  Apply RISC-V relocations.
  //   5.  Apply s390x relocations.

  // Apply x86-64 relocations.
  {
    expectManyAdjacentAbsoluteRelocations(Target::X86_64, Endianness::Little,
                                          llvm::ELF::R_X86_64_64, 8);
  }

  // Apply ARM relocations.
  {
    expectManyAdjacentAbsoluteRelocations(Target::ARM, Endianness::Little,
                                          llvm::ELF::R_ARM_ABS32, 4);
  }

  // Apply AArch64 relocations.
  {
    expectManyAdjacentAbsoluteRelocations(Target::AArch64, Endianness::Little,
                                          llvm::ELF::R_AARCH64_ABS64, 8);
  }

  // Apply RISC-V relocations.
  {
    expectManyAdjacentAbsoluteRelocations(Target::RISCV64, Endianness::Little,
                                          llvm::ELF::R_RISCV_64, 8);
  }

  // Apply s390x relocations.
  {
    expectManyAdjacentAbsoluteRelocations(Target::S390X, Endianness::Big,
                                          llvm::ELF::R_390_64, 8);
  }
}

class LinkerRelocationTest
    : public testing::Test,
      public testing::WithParamInterface<FailingRelocationCase> {};

TEST_P(LinkerRelocationTest, FailingGeneratedObject) {
  // Test generated objects that fail to relocate.
  //
  //   1.  Reject a wrong endianness and another architecture.
  //   2.  Reject a failing relocation without a change to the graph.

  const auto &Test = GetParam();
  REQUIRE_LLVM_TARGET(Test.Triple);
  const auto ObjectBytes =
      makeObject(llvm::Triple(Test.Triple), false, false, "representative", {},
                 true, true, "generic", Test.Features, false, false, true, true,
                 true, Test.Architecture != Target::ARM);

  // Reject a wrong endianness and another architecture.
  {
    LinkGraph WrongEndianGraph(Test.Architecture, Test.WrongEndian);
    ASSERT_TRUE(WrongEndianGraph.beginInput("wrong-endian.o"));
    const auto WrongEndianSnapshot = WrongEndianGraph;
    EXPECT_FALSE(applyRelocations(WrongEndianGraph)) << Test.Triple;
    expectGraphStateEquals(WrongEndianGraph, WrongEndianSnapshot);

    const auto Mismatch =
        Test.Architecture == Target::ARM ? Target::AArch64 : Target::ARM;
    EXPECT_FALSE(ObjectReader::read(ObjectBytes, Mismatch)) << Test.Triple;
  }

  // Reject a failing relocation without a change to the graph.
  {
    auto Graph = ObjectReader::read(ObjectBytes, Test.Architecture);
    ASSERT_TRUE(Graph) << Test.Triple;
    ASSERT_TRUE(layout(*Graph, 0x1000));
    auto Patch = Graph->addSection(
        Section{".failure", SectionKind::Data, Test.Width, Test.Width, 0, 0,
                std::vector<WasmEdge::Byte>(Test.Width)});
    auto TargetSection = Graph->addSection(
        Section{".failure.target", SectionKind::Data, 1, 0, UINT64_MAX});
    ASSERT_TRUE(Patch && TargetSection);
    auto TargetSymbol =
        Graph->addSymbol(Symbol{"failure.target", *TargetSection, 0, 0, false});
    ASSERT_TRUE(TargetSymbol);
    ASSERT_TRUE(Graph->addRelocation(
        Relocation{*Patch, 0, Test.AbsoluteType, *TargetSymbol, 1, false,
                   ObjectFormat::ELF, Test.Width}));
    const auto Snapshot = *Graph;
    EXPECT_FALSE(applyRelocations(*Graph)) << Test.Triple;
    expectGraphStateEquals(*Graph, Snapshot);
  }
}

INSTANTIATE_TEST_SUITE_P(
    Architectures, LinkerRelocationTest,
    testing::Values(
        FailingRelocationCase{"armv7-unknown-linux-gnueabihf", Target::ARM,
                              Endianness::Big, llvm::ELF::R_ARM_ABS32, 4, ""},
        FailingRelocationCase{"aarch64-unknown-linux-gnu", Target::AArch64,
                              Endianness::Big, llvm::ELF::R_AARCH64_ABS64, 8,
                              ""},
        FailingRelocationCase{"riscv64-unknown-linux-gnu", Target::RISCV64,
                              Endianness::Big, llvm::ELF::R_RISCV_64, 8, "+a"},
        FailingRelocationCase{"s390x-unknown-linux-gnu", Target::S390X,
                              Endianness::Little, llvm::ELF::R_390_64, 8, ""}),
    failingRelocationCaseName);

TEST(LinkerRelocationTest, COFFAddr32NB) {
  // Test COFF image-relative relocations.
  //
  //   1.  Decode the implicit addend as unsigned.
  //   2.  Wrap the result at 32 bits.
  //   3.  Apply a relocation in a layout without an image base.
  //   4.  Apply an AArch64 relocation with a PE image base.
  //   5.  Use the image base of the layout.

  // Decode the implicit addend as unsigned.
  {
    constexpr uint64_t ImageBase = UINT64_C(0x180000000);
    constexpr uint32_t Addend = UINT32_C(0x80000000);
    std::vector<WasmEdge::Byte> Bytes(24);
    write32le(Bytes, 1, Addend);
    auto Graph = makeRelocationGraph(
        llvm::COFF::IMAGE_REL_AMD64_ADDR32NB, 0, true, ImageBase + 0x2000,
        ImageBase + 0x1000, ObjectFormat::COFF, std::move(Bytes));
    ASSERT_TRUE(Graph.setImageBase(ImageBase));
    ASSERT_TRUE(applyRelocations(Graph));
    auto Value = Internal::readUnsigned(Graph.getSections()[0].Content, 1, 4,
                                        Endianness::Little);
    ASSERT_TRUE(Value);
    EXPECT_EQ(*Value, static_cast<uint64_t>(Addend) + 0x2000);
  }

  // Wrap the result at 32 bits.
  {
    constexpr uint64_t ImageBase = UINT64_C(0x180000000);
    constexpr uint32_t Addend = UINT32_C(0xFFFFF000);
    for (const auto &[TargetValue, Type] :
         std::array<std::pair<Target, uint32_t>, 2>{
             {{Target::X86_64, llvm::COFF::IMAGE_REL_AMD64_ADDR32NB},
              {Target::AArch64, llvm::COFF::IMAGE_REL_ARM64_ADDR32NB}}}) {
      std::vector<WasmEdge::Byte> Bytes(24);
      write32le(Bytes, 1, Addend);
      auto Graph = makeRelocationGraph(Type, 0, true, ImageBase + 0x2000,
                                       ImageBase + 0x1000, ObjectFormat::COFF,
                                       std::move(Bytes), TargetValue);
      ASSERT_TRUE(Graph.setImageBase(ImageBase));
      ASSERT_TRUE(applyRelocations(Graph)) << getArchitectureName(TargetValue);
      auto Value = Internal::readUnsigned(Graph.getSections()[0].Content, 1, 4,
                                          Endianness::Little);
      ASSERT_TRUE(Value);
      EXPECT_EQ(*Value, 0x1000U) << getArchitectureName(TargetValue);
    }
  }

  // Apply a relocation in a layout without an image base.
  {
    constexpr uint32_t Addend = UINT32_C(0xFFFFF000);
    std::vector<WasmEdge::Byte> Bytes(24);
    write32le(Bytes, 1, Addend);
    auto Graph = makeRelocationGraph(llvm::COFF::IMAGE_REL_AMD64_ADDR32NB, 0,
                                     true, 0x2000, 0x1000, ObjectFormat::COFF,
                                     std::move(Bytes));
    ASSERT_TRUE(applyRelocations(Graph));
    auto Value = Internal::readUnsigned(Graph.getSections()[0].Content, 1, 4,
                                        Endianness::Little);
    ASSERT_TRUE(Value);
    EXPECT_EQ(*Value, 0x1000U);
  }

  // Apply an AArch64 relocation with a PE image base.
  {
    constexpr uint64_t ImageBase = UINT64_C(0x180000000);
    LinkGraph Graph(Target::AArch64, Endianness::Little, ObjectFormat::COFF);
    ASSERT_TRUE(Graph.beginInput("arm64-universal.obj"));
    auto Text = Graph.addSection(Section{
        ".text", SectionKind::Text, 4, 4, 0, 0, {0xC0, 0x03, 0x5F, 0xD6}});
    auto PData = Graph.addSection(Section{".pdata", SectionKind::Unwind, 4, 8,
                                          0, 0, std::vector<WasmEdge::Byte>(8),
                                          SectionPurpose::PData});
    ASSERT_TRUE(Text && PData);
    auto Function = Graph.addSymbol(Symbol{"function", *Text, 0, 4, false});
    ASSERT_TRUE(Function);
    ASSERT_TRUE(Graph.addRelocation(
        Relocation{*PData, 0, llvm::COFF::IMAGE_REL_ARM64_ADDR32NB, *Function,
                   0, true, ObjectFormat::COFF, 4}));
    write32le(const_cast<Section &>(Graph.getSections()[*PData]).Content, 4,
              (1U << 2) | 1U);

    ASSERT_TRUE(layout(Graph, ImageBase, 4096));
    ASSERT_TRUE(applyRelocations(Graph));
    EXPECT_EQ(read32le(Graph.getSections()[*PData].Content, 0),
              Graph.getSections()[*Text].Address - ImageBase);
    auto RuntimeFunctions = normalizePERuntimeFunctions(Graph, ImageBase);
    ASSERT_TRUE(RuntimeFunctions);
    ASSERT_EQ(RuntimeFunctions->size(), 8U);
    EXPECT_EQ(read32le(*RuntimeFunctions, 0),
              Graph.getSections()[*Text].Address - ImageBase);
  }

  // Use the image base of the layout.
  {
    constexpr uint64_t ImageBase = UINT64_C(0x10000);
    for (const auto &[Architecture, Type] :
         {std::pair(Target::X86_64, static_cast<uint32_t>(
                                        llvm::COFF::IMAGE_REL_AMD64_ADDR32NB)),
          std::pair(
              Target::AArch64,
              static_cast<uint32_t>(llvm::COFF::IMAGE_REL_ARM64_ADDR32NB))}) {
      LinkGraph Graph(Architecture, Endianness::Little, ObjectFormat::COFF);
      ASSERT_TRUE(Graph.beginInput("base.obj"));
      auto Text = Graph.addSection(Section{
          ".text", SectionKind::Text, 4, 4, 0, 0, {0xC3, 0x03, 0x5F, 0xD6}});
      auto Data =
          Graph.addSection(Section{".rdata", SectionKind::ReadOnly, 4, 4, 0, 0,
                                   std::vector<WasmEdge::Byte>(4)});
      ASSERT_TRUE(Text && Data);
      auto Function = Graph.addSymbol(Symbol{"function", *Text, 0, 4, false});
      ASSERT_TRUE(Function);
      ASSERT_TRUE(Graph.addRelocation(Relocation{
          *Data, 0, Type, *Function, 0, false, ObjectFormat::COFF, WordPatch}));
      ASSERT_TRUE(layout(Graph, ImageBase));
      EXPECT_EQ(Graph.getImageBase(), ImageBase);
      ASSERT_TRUE(applyRelocations(Graph));
      EXPECT_EQ(read32le(Graph.getSections()[*Data].Content, 0),
                Graph.getSections()[*Text].Address - ImageBase);
    }
  }
}

TEST(LinkerRelocationTest, AArch64Overflow) {
  expectRelocationFailure(
      makeELFRelocationGraph(Target::AArch64, Endianness::Little,
                             llvm::ELF::R_AARCH64_CALL26, 4, UnreachableAddress,
                             0x1000, 0, 0, false,
                             makeLittleEndianWords({UINT32_C(0x94000000)})),
      "branch displacement overflows");
  expectRelocationFailure(
      makeELFRelocationGraph(
          Target::AArch64, Endianness::Little,
          llvm::COFF::IMAGE_REL_ARM64_BRANCH26, 4,
          UINT64_C(0x1000) + UINT64_C(0x7FFFFFFFFFFFFF00), 0x1000, 0, 0, true,
          makeLittleEndianWords({UINT32_C(0x94000100)}), ObjectFormat::COFF),
      "branch displacement overflows");
  auto BelowImageBase = makeELFRelocationGraph(
      Target::AArch64, Endianness::Little, llvm::COFF::IMAGE_REL_ARM64_ADDR32NB,
      4, 0x2000, 0x1000, 0, 0, false, std::vector<WasmEdge::Byte>(16),
      ObjectFormat::COFF);
  ASSERT_TRUE(BelowImageBase.setImageBase(PEImageBase));
  expectRelocationFailure(std::move(BelowImageBase),
                          "ADDR32NB relocation overflows");
  expectRelocationFailure(makeELFRelocationGraph(Target::AArch64,
                                                 Endianness::Little,
                                                 llvm::ELF::R_AARCH64_PREL64, 8,
                                                 UnreachableAddress),
                          "PREL64 relocation overflows");
  expectRelocationFailure(makeELFRelocationGraph(Target::AArch64,
                                                 Endianness::Little,
                                                 llvm::ELF::R_AARCH64_PREL32, 4,
                                                 UINT64_C(0x100002000)),
                          "PREL32 relocation overflows");
  expectRelocationFailure(
      makeELFRelocationGraph(Target::AArch64, Endianness::Little,
                             llvm::ELF::R_AARCH64_CALL26, 4, 0x2000, 0x1000, 2),
      "invalid relocation field");
}

LinkGraph makeRISCVPcrelPairGraph(uint32_t LowType, uint32_t LowInstruction) {
  LinkGraph Graph(Target::RISCV64, Endianness::Little);
  EXPECT_TRUE(Graph.beginInput("input.o"));
  auto Text = Graph.addSection(Section{
      ".text", SectionKind::Text, 4, 8, 0x1000, 0,
      makeLittleEndianWords({UINT32_C(0x00000297), LowInstruction}, 8)});
  auto Data = Graph.addSection(
      Section{".data", SectionKind::Data, 1, 1, 0x2234, 0, {0}});
  EXPECT_TRUE(Text && Data);
  auto TargetSymbol = Graph.addSymbol(Symbol{"target", *Data, 0, 1, false});
  auto HighSite = Graph.addSymbol(Symbol{"high", *Text, 0, 0, false});
  EXPECT_TRUE(TargetSymbol && HighSite);
  EXPECT_TRUE(Graph.addRelocation(
      Relocation{*Text, 0, llvm::ELF::R_RISCV_PCREL_HI20, *TargetSymbol, 0,
                 false, ObjectFormat::ELF, 4}));
  EXPECT_TRUE(Graph.addRelocation(Relocation{*Text, 4, LowType, *HighSite, 0,
                                             false, ObjectFormat::ELF, 4}));
  return Graph;
}

TEST(LinkerRelocationTest, RISCVInvalidRelocation) {
  const auto Call =
      makeLittleEndianWords({UINT32_C(0x00000097), UINT32_C(0x000080E7)});
  const auto Auipc = makeLittleEndianWords({UINT32_C(0x00000297)});
  expectRelocationFailure(makeELFRelocationGraph(Target::RISCV64,
                                                 Endianness::Little,
                                                 llvm::ELF::R_RISCV_PCREL_HI20,
                                                 4, 0x2000, 0x1000, 1),
                          "invalid relocation field");
  expectRelocationFailure(
      makeELFRelocationGraph(
          Target::RISCV64, Endianness::Little, llvm::ELF::R_RISCV_PCREL_HI20, 4,
          UINT64_C(0x1000) + static_cast<uint64_t>(INT64_MAX), 0x1000, 0, 0,
          false, Auipc),
      "invalid PCREL_HI20 relocation");
  expectRelocationFailure(makeELFRelocationGraph(Target::RISCV64,
                                                 Endianness::Little,
                                                 llvm::ELF::R_RISCV_32_PCREL, 4,
                                                 UINT64_C(0x100002000)),
                          "32_PCREL relocation overflows");
  expectRelocationFailure(
      makeELFRelocationGraph(Target::RISCV64, Endianness::Little,
                             llvm::ELF::R_RISCV_CALL, 8, 0x2000, 0x1000, 1),
      "invalid relocation field");
  expectRelocationFailure(
      makeELFRelocationGraph(Target::RISCV64, Endianness::Little,
                             llvm::ELF::R_RISCV_CALL, 8, UINT64_C(0x100002000),
                             0x1000, 0, 0, false, Call),
      "call displacement overflows");
  expectRelocationFailure(
      makeRISCVPcrelPairGraph(llvm::ELF::R_RISCV_PCREL_LO12_I,
                              UINT32_C(0x00000033)),
      "invalid PCREL_LO12_I instruction");
  expectRelocationFailure(
      makeRISCVPcrelPairGraph(llvm::ELF::R_RISCV_PCREL_LO12_S,
                              UINT32_C(0x00000013)),
      "invalid PCREL_LO12_S instruction");

  auto Difference = makeELFRelocationGraph(Target::RISCV64, Endianness::Little,
                                           llvm::ELF::R_RISCV_ADD32, 4, 0x2000);
  ASSERT_TRUE(Difference.addRelocation(Relocation{
      0, 0, llvm::ELF::R_RISCV_SUB32, 0, 0, false, ObjectFormat::ELF, 4}));
  moveTargetSymbolPastAddressSpace(Difference);
  expectRelocationFailure(std::move(Difference),
                          "invalid symbol difference relocation");
}

TEST(LinkerRelocationTest, ByteArithmetic) {
  // Test the arithmetic helpers of byte_io.h.
  //
  //   1.  Round a division toward negative infinity.
  //   2.  Extend the sign of values of each width.
  //   3.  Reject overflow in checked operations.

  // Round a division toward negative infinity.
  EXPECT_EQ(Internal::floorDivide(0, 4096), 0);
  EXPECT_EQ(Internal::floorDivide(4095, 4096), 0);
  EXPECT_EQ(Internal::floorDivide(4096, 4096), 1);
  EXPECT_EQ(Internal::floorDivide(-1, 4096), -1);
  EXPECT_EQ(Internal::floorDivide(-4096, 4096), -1);
  EXPECT_EQ(Internal::floorDivide(-4097, 4096), -2);
  EXPECT_EQ(Internal::floorDivide(-6, 4), -2);
  EXPECT_EQ(Internal::floorDivide(INT64_MIN, 4096), INT64_MIN / 4096);

  // Extend the sign of values of each width.
  EXPECT_EQ(Internal::signExtend(0x7F, 8), 127);
  EXPECT_EQ(Internal::signExtend(0x80, 8), -128);
  EXPECT_EQ(Internal::signExtend(0xFFFF, 16), -1);
  EXPECT_EQ(Internal::signExtend(UINT64_C(0x1FFFF), 16), -1);
  EXPECT_EQ(Internal::signExtend(UINT64_C(0x40000000), 31),
            -INT64_C(0x40000000));
  EXPECT_EQ(Internal::signExtend(UINT64_C(0x7FFFFFFFFFFFFFFF), 64), INT64_MAX);
  EXPECT_EQ(Internal::signExtend(UINT64_C(0x8000000000000000), 64), INT64_MIN);
  EXPECT_EQ(Internal::signExtend(~UINT64_C(0), 64), -1);

  // Reject overflow in checked operations.
  {
    uint64_t Unsigned = 1;
    EXPECT_TRUE(Internal::checkedMul(0, UINT64_MAX, Unsigned));
    EXPECT_EQ(Unsigned, 0U);
    EXPECT_FALSE(Internal::checkedMul(2, UINT64_MAX / 2 + 1, Unsigned));
    EXPECT_TRUE(Internal::checkedAddSigned(UINT64_C(5), INT64_C(-5), Unsigned));
    EXPECT_EQ(Unsigned, 0U);
    EXPECT_FALSE(
        Internal::checkedAddSigned(UINT64_C(5), INT64_C(-6), Unsigned));
    int64_t Signed = 0;
    EXPECT_FALSE(Internal::checkedAddSigned(INT64_MAX, INT64_C(1), Signed));
    EXPECT_FALSE(Internal::checkedAddSigned(INT64_MIN, INT64_C(-1), Signed));
    EXPECT_FALSE(Internal::getSignedDelta(UINT64_MAX, 0, Signed));
    EXPECT_FALSE(Internal::getSignedDelta(0, UINT64_MAX, Signed));
    ASSERT_TRUE(Internal::getSignedDelta(0, UINT64_C(1) << 63, Signed));
    EXPECT_EQ(Signed, INT64_MIN);
    std::array<WasmEdge::Byte, 8> Bytes{};
    EXPECT_FALSE(Internal::writeSigned(Bytes, 0, 3, Endianness::Little, 0));
    EXPECT_EQ(Bytes, (std::array<WasmEdge::Byte, 8>{}));
  }
}

} // namespace
