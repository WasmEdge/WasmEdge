// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "LinkerCommonTestHelpers.h"
#include "LinkerTestHelpers.h"
#include "NativeWriterTestHelpers.h"
#include "linker/compact_unwind.h"
#include "linker/eh_frame.h"
#include "linker/elf_writer.h"
#include "linker/layout.h"
#include "linker/macho_writer.h"
#include "linker/native_linker.h"
#include "linker/object_reader.h"
#include "linker/pe_writer.h"
#include "linker/relocation.h"
#include "linker/universal_wasm_writer.h"
#include "linker/writer.h"

#include "common/filesystem.h"
#include "common/spdlog.h"

#include <gtest/gtest.h>

#include <llvm/BinaryFormat/COFF.h>
#include <llvm/BinaryFormat/ELF.h>
#include <llvm/BinaryFormat/MachO.h>
#include <llvm/Object/COFF.h>
#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/FileSystem.h>
#if LLVM_VERSION_MAJOR < 12
#include <llvm/Support/MemoryBuffer.h>
#else
#include <llvm/Support/MemoryBufferRef.h>
#endif
#include <llvm/Support/Process.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>
#if WASMEDGE_OS_WINDOWS
#include <io.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

using namespace WasmEdge::LLVM::Linker;

using namespace WasmEdge::LLVM::Test;

// (module)
constexpr std::array<WasmEdge::Byte, 8> UniversalEmptyWasm{
    0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00};

LinkExpect<LinkGraph> makeUniversalGraph(ObjectFormat Format, uint64_t Base) {
  LinkGraph Graph(Target::X86_64, Endianness::Little, Format);
  EXPECTED_TRY(Graph.beginInput("universal.o"));
  EXPECTED_TRY(Graph.setImageBase(Base));
  EXPECTED_TRY(Graph.addSection(
      Section{".text", SectionKind::Text, 1, 1, Base + 0x100, 0, {0}}));
  EXPECTED_TRY(const auto Data,
               Graph.addSection(Section{
                   ".data", SectionKind::Data, 1, 2, Base + 0x200, 0, {0, 0}}));
  EXPECTED_TRY(Graph.addSymbol(Symbol{"version", Data, 0, 1, true}));
  EXPECTED_TRY(Graph.addSymbol(Symbol{"intrinsics", Data, 1, 1, true}));
  return Graph;
}

class NativeWriterUniversalWasmTest : public LinkerOutputTest {};

TEST_F(NativeWriterUniversalWasmTest, RejectsMalformedWasmSections) {
  LinkGraph Graph(Target::X86_64, Endianness::Little);
  ASSERT_TRUE(Graph.beginInput("wasm.o"));
  for (const auto &[Suffix, Message] :
       std::array<std::pair<std::vector<WasmEdge::Byte>, std::string_view>, 3>{
           {{{14, 0}, "universal writer: invalid wasm section id"},
            {{1}, "universal writer: malformed wasm section size"},
            {{1, 0x80, 0x80, 0x80, 0x80, 0x10},
             "universal writer: malformed wasm section size"}}}) {
    std::vector<WasmEdge::Byte> Wasm(UniversalEmptyWasm.begin(),
                                     UniversalEmptyWasm.end());
    Wasm.insert(Wasm.end(), Suffix.begin(), Suffix.end());
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    auto Result = UniversalWasmWriter::write(Graph, Wasm, Output);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message, Message);
    EXPECT_TRUE(Bytes.empty());
  }
}

TEST_F(NativeWriterUniversalWasmTest, RejectsForeignArchitecture) {
  const Target Foreign =
      getNativeTarget() == Target::X86_64 ? Target::AArch64 : Target::X86_64;
  LinkGraph Graph(Foreign, Endianness::Little);
  ASSERT_TRUE(Graph.beginInput("foreign.o"));
  ASSERT_TRUE(applyRelocations(Graph));
  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  auto Result = UniversalWasmWriter::write(Graph, UniversalEmptyWasm, Output);
  ASSERT_FALSE(Result);
  EXPECT_EQ(Result.error().Message,
            "universal writer: object architecture does not match the host");
  EXPECT_TRUE(Bytes.empty());
}

TEST_F(NativeWriterUniversalWasmTest, RejectsMultipleEHFrameSections) {
  LinkGraph Graph(getNativeTarget(), Endianness::Little);
  ASSERT_TRUE(Graph.beginInput("multiple-eh.o"));
  ASSERT_TRUE(setHostELFFlags(Graph));
  for (const char *Name : {".eh_frame.0", ".eh_frame.1"}) {
    ASSERT_TRUE(Graph.addSection(Section{
        Name, SectionKind::Unwind, 8, makeEHFrame(Endianness::Little).size(), 0,
        0, makeEHFrame(Endianness::Little), SectionPurpose::EHFrame}));
  }
  ASSERT_TRUE(applyRelocations(Graph));
  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  auto Result = UniversalWasmWriter::write(Graph, UniversalEmptyWasm, Output);
  ASSERT_FALSE(Result);
  EXPECT_EQ(Result.error().Message,
            "universal writer: multiple eh_frame sections are not supported");
  EXPECT_TRUE(Bytes.empty());
}

// One x64 runtime function: code at RVA 0x1000 and unwind info in .xdata at
// RVA 0x2000.
LinkExpect<void> addPData(LinkGraph &Graph, uint64_t Address, uint32_t Begin,
                          uint32_t UnwindInfo = 0x2000) {
  std::vector<WasmEdge::Byte> Entry(12);
  writeInteger(Entry, 0, Begin, 4, Endianness::Little);
  writeInteger(Entry, 4, Begin + 0x10, 4, Endianness::Little);
  writeInteger(Entry, 8, UnwindInfo, 4, Endianness::Little);
  EXPECTED_TRY(
      Graph.addSection(Section{".pdata", SectionKind::Unwind, 4, 12, Address, 0,
                               std::move(Entry), SectionPurpose::PData}));
  return {};
}

LinkExpect<SectionId> addPDataTargets(LinkGraph &Graph,
                                      std::vector<WasmEdge::Byte> XData = {
                                          1, 0, 0, 0}) {
  EXPECTED_TRY(Graph.addSection(Section{".text$x", SectionKind::Text, 4, 0x20,
                                        PEImageBase + 0x1000, 0,
                                        std::vector<WasmEdge::Byte>(0x20)}));
  const uint64_t Size = XData.size();
  return Graph.addSection(Section{".xdata", SectionKind::Unwind, 4, Size,
                                  PEImageBase + 0x2000, 0, std::move(XData),
                                  SectionPurpose::XData});
}

TEST_F(NativeWriterUniversalWasmTest, InvalidGraph) {
  // Test graphs that the writer rejects.
  //
  //   1.  Reject rebases in a relocated graph.
  //   2.  Reject sections with different COFF image bases.
  //   3.  Reject a section address that overflows.
  //   4.  Reject invalid symbols, sections, and rebases.

  REQUIRE_NATIVE_TARGET(Target::X86_64);

  // Reject rebases in a relocated graph.
  {
    // (module)
    constexpr std::array<WasmEdge::Byte, 8> EmptyWasm{0x00, 0x61, 0x73, 0x6D,
                                                      0x01, 0x00, 0x00, 0x00};
    LinkGraph Graph(Target::X86_64, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("rebases.o"));
    auto Text =
        Graph.addSection(Section{".text", SectionKind::Text, 8, 8, 0x1000, 0,
                                 std::vector<WasmEdge::Byte>(8)});
    auto Data = Graph.addSection(
        Section{".data", SectionKind::Data, 1, 2, 0x2000, 8, {0, 0}});
    ASSERT_TRUE(Text && Data);
    auto Version = Graph.addSymbol(Symbol{"version", *Data, 0, 1, true});
    ASSERT_TRUE(Version);
    ASSERT_TRUE(Graph.addSymbol(Symbol{"intrinsics", *Data, 1, 1, true}));
    ASSERT_TRUE(Graph.addSymbol(Symbol{"f0", *Text, 0, 1, true}));
    ASSERT_TRUE(Graph.addRelocation(Relocation{*Text, 0, llvm::ELF::R_X86_64_64,
                                               *Version, 0, false,
                                               ObjectFormat::ELF, 8}));
    ASSERT_TRUE(applyRelocations(Graph));
    ASSERT_FALSE(Graph.getRebases().empty());
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);

    auto Result = UniversalWasmWriter::write(Graph, EmptyWasm, Output);
    ASSERT_FALSE(Result);
    EXPECT_TRUE(Bytes.empty());
    EXPECT_EQ(Result.error().SectionName, ".text");
    EXPECT_EQ(Result.error().Section, 0U);
    EXPECT_EQ(Result.error().Offset, 0U);
    EXPECT_EQ(Result.error().RelocationType, 1U);
    EXPECT_NE(Result.error().Message.find("width=8"), std::string::npos);
    EXPECT_NE(Result.error().Message.find("format=ELF"), std::string::npos);
  }

  // Reject sections with different COFF image bases.
  {
    // (module)
    constexpr std::array<WasmEdge::Byte, 8> EmptyWasm{0x00, 0x61, 0x73, 0x6D,
                                                      0x01, 0x00, 0x00, 0x00};
    LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::COFF);
    ASSERT_TRUE(Graph.beginInput("mixed-image-base.obj"));
    ASSERT_TRUE(Graph.setImageBase(PEImageBase));
    auto Text = Graph.addSection(
        Section{".text", SectionKind::Text, 1, 1, PEImageBase + 0x100, 0, {0}});
    auto Data = Graph.addSection(Section{
        ".data", SectionKind::Data, 1, 2, PEImageBase + 0x200, 0, {0, 0}});
    ASSERT_TRUE(Graph.addSection(
        Section{".bss", SectionKind::BSS, 1, 1, 0x300, 0, {}}));
    ASSERT_TRUE(Text && Data);
    ASSERT_TRUE(Graph.addSymbol(Symbol{"version", *Data, 0, 1, true}));
    ASSERT_TRUE(Graph.addSymbol(Symbol{"intrinsics", *Data, 1, 1, true}));
    ASSERT_TRUE(Graph.addSymbol(Symbol{"f0", *Text, 0, 1, true}));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);

    EXPECT_FALSE(UniversalWasmWriter::write(Graph, EmptyWasm, Output));
    EXPECT_TRUE(Bytes.empty());
  }

  // Reject a section address that overflows.
  {
    // (module)
    constexpr std::array<WasmEdge::Byte, 8> EmptyWasm{0x00, 0x61, 0x73, 0x6D,
                                                      0x01, 0x00, 0x00, 0x00};
    LinkGraph Graph(Target::X86_64, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("section-overflow.o"));
    auto Text = Graph.addSection(
        Section{".text", SectionKind::Text, 1, 1, 0x100, 0, {0}});
    auto Data = Graph.addSection(
        Section{".data", SectionKind::Data, 1, 2, 0x200, 0, {0, 0}});
    ASSERT_TRUE(Graph.addSection(
        Section{".bss", SectionKind::BSS, 1, 2, UINT64_MAX, 0, {}}));
    ASSERT_TRUE(Text && Data);
    ASSERT_TRUE(Graph.addSymbol(Symbol{"version", *Data, 0, 1, true}));
    ASSERT_TRUE(Graph.addSymbol(Symbol{"intrinsics", *Data, 1, 1, true}));
    ASSERT_TRUE(Graph.addSymbol(Symbol{"f0", *Text, 0, 1, true}));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);

    EXPECT_FALSE(UniversalWasmWriter::write(Graph, EmptyWasm, Output));
    EXPECT_TRUE(Bytes.empty());
  }

  // Reject invalid symbols, sections, and rebases.
  {
    const auto AddCode = [](LinkGraph &Graph) -> LinkExpect<void> {
      EXPECTED_TRY(Graph.addSymbol(Symbol{"f0", 0, 0, 1, true}));
      return {};
    };
    const auto AddRebase = [](LinkGraph &Graph) -> LinkExpect<void> {
      EXPECTED_TRY(
          const auto Pointer,
          Graph.addSection(Section{".ptr", SectionKind::Data, 8, 8,
                                   Graph.getSections()[1].Address + 0x100, 0,
                                   std::vector<WasmEdge::Byte>(8)}));
      return Graph.addRebase(Rebase{Pointer, 0, 0, 0, 8, Graph.getFormat()});
    };
    struct Case {
      ObjectFormat Format;
      uint64_t Base;
      std::function<LinkExpect<void>(LinkGraph &)> Prepare;
      std::string_view Message;
    };
    const std::vector<Case> Cases{
        {ObjectFormat::ELF, 0,
         [](LinkGraph &Graph) -> LinkExpect<void> {
           EXPECTED_TRY(
               Graph.addSymbol(Symbol{"alias", 1, 1, 1, true, "version"}));
           return {};
         },
         "universal writer: duplicate version symbol"},
        {ObjectFormat::ELF, 0,
         [](LinkGraph &Graph) -> LinkExpect<void> {
           EXPECTED_TRY(
               Graph.addSymbol(Symbol{"alias", 1, 0, 1, true, "intrinsics"}));
           return {};
         },
         "universal writer: duplicate intrinsics symbol"},
        {ObjectFormat::ELF, 0,
         [](LinkGraph &Graph) -> LinkExpect<void> {
           EXPECTED_TRY(
               Graph.addSymbol(Symbol{"f18446744073709551615", 0, 0, 1, true}));
           return {};
         },
         "universal writer: code index out of range"},
        {ObjectFormat::ELF, 0,
         [](LinkGraph &Graph) -> LinkExpect<void> {
           EXPECTED_TRY(
               Graph.addSymbol(Symbol{"t18446744073709551615", 1, 0, 1, true}));
           return {};
         },
         "universal writer: type index out of range"},
        {ObjectFormat::ELF, 0,
         [](LinkGraph &Graph) -> LinkExpect<void> {
           EXPECTED_TRY(Graph.addSection(Section{
               ".data.next", SectionKind::Data, 1, 2, 0x201, 0, {0, 0}}));
           return {};
         },
         "universal writer: section overlaps the previous output section"},
        {ObjectFormat::ELF, 0,
         [](LinkGraph &Graph) -> LinkExpect<void> {
           EXPECTED_TRY(Graph.addSection(Section{
               ".text.next", SectionKind::Text, 1, 2, 0x201, 0, {0, 0}}));
           return {};
         },
         "universal writer: section overlaps the previous output section"},
        {ObjectFormat::ELF, 0,
         [](LinkGraph &Graph) -> LinkExpect<void> {
           EXPECTED_TRY(addPData(Graph, 0x300, 0x100));
           return {};
         },
         "universal writer: PE runtime function table outside a COFF object"},
        {ObjectFormat::COFF, PEImageBase,
         [](LinkGraph &Graph) -> LinkExpect<void> {
           EXPECTED_TRY(addPDataTargets(Graph));
           EXPECTED_TRY(addPData(Graph, PEImageBase + 0x1000, 0x1000));
           return {};
         },
         "universal writer: PE runtime function table overlaps an output "
         "section"},
        {ObjectFormat::COFF, PEImageBase,
         [](LinkGraph &Graph) -> LinkExpect<void> {
           EXPECTED_TRY(addPDataTargets(Graph));
           EXPECTED_TRY(addPData(Graph, PEImageBase + 0x3000, 0x1000));
           EXPECTED_TRY(addPData(Graph, PEImageBase + 0x3000, 0x1010));
           return {};
         },
         "universal writer: PE runtime function table exceeds its reservation"},
        {ObjectFormat::COFF, PEImageBase,
         [](LinkGraph &Graph) -> LinkExpect<void> {
           EXPECTED_TRY(
               const auto Low,
               Graph.addSection(Section{
                   ".rdata", SectionKind::ReadOnly, 1, 1, 0x300, 0, {0}}));
           EXPECTED_TRY(Graph.addSymbol(Symbol{"low", Low, 0, 1, false}));
           return {};
         },
         "universal writer: symbol address precedes the image base"},
        {ObjectFormat::COFF, PEImageBase,
         [&](LinkGraph &Graph) -> LinkExpect<void> {
           EXPECTED_TRY(AddRebase(Graph));
           return {};
         },
         "universal writer: rebase unsupported width=8 format=COFF"},
        {ObjectFormat::MachO, 0,
         [&](LinkGraph &Graph) -> LinkExpect<void> {
           EXPECTED_TRY(AddRebase(Graph));
           return {};
         },
         "universal writer: rebase unsupported width=8 format=MachO"},
    };
    for (size_t I = 0; I < Cases.size(); ++I) {
      SCOPED_TRACE(I);
      const auto &Test = Cases[I];
      auto Initial = makeUniversalGraph(Test.Format, Test.Base);
      ASSERT_TRUE(Initial) << Initial.error().Message;
      auto &Graph = *Initial;
      auto Code = AddCode(Graph);
      ASSERT_TRUE(Code) << Code.error().Message;
      auto Prepared = Test.Prepare(Graph);
      ASSERT_TRUE(Prepared) << Prepared.error().Message;
      ASSERT_TRUE(applyRelocations(Graph));
      std::vector<WasmEdge::Byte> Bytes;
      Writer Output(Bytes);
      auto Result =
          UniversalWasmWriter::write(Graph, UniversalEmptyWasm, Output);
      ASSERT_FALSE(Result);
      EXPECT_EQ(Result.error().Message, Test.Message);
      EXPECT_TRUE(Bytes.empty());
    }

    auto OversizedGraph = makeUniversalGraph(ObjectFormat::ELF, 0);
    ASSERT_TRUE(OversizedGraph) << OversizedGraph.error().Message;
    auto &Oversized = *OversizedGraph;
    ASSERT_TRUE(AddCode(Oversized));
    ASSERT_TRUE(applyRelocations(Oversized));
    const_cast<Section &>(Oversized.getSections()[1]).Content.push_back(0);
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    auto Result =
        UniversalWasmWriter::write(Oversized, UniversalEmptyWasm, Output);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message,
              "universal writer: section content exceeds its virtual size");
    EXPECT_TRUE(Bytes.empty());
  }
}

TEST_F(NativeWriterUniversalWasmTest, SemanticSymbols) {
  // Test the tables of semantic symbols.
  //
  //   1.  Reject invalid tables.
  //   2.  Reject indices beyond the capacity of a vector.
  //   3.  Reject incomplete tables.
  //   4.  Write a code table that starts after index zero.

  REQUIRE_NATIVE_TARGET(Target::X86_64);

  // Reject invalid tables.
  {
    // (module)
    constexpr std::array<WasmEdge::Byte, 8> EmptyWasm{0x00, 0x61, 0x73, 0x6D,
                                                      0x01, 0x00, 0x00, 0x00};
    auto MakeGraph = [] {
      LinkGraph Graph(Target::X86_64, Endianness::Little);
      EXPECT_TRUE(Graph.beginInput("symbols.o"));
      EXPECT_TRUE(Graph.addSection(
          Section{".text", SectionKind::Text, 1, 1, 0, 0, {0}}));
      EXPECT_TRUE(Graph.addSection(
          Section{".data", SectionKind::Data, 1, 3, 1, 1, {1, 2, 3}}));
      return Graph;
    };
    auto Write = [&](LinkGraph &Graph) {
      EXPECT_TRUE(applyRelocations(Graph));
      std::vector<WasmEdge::Byte> Bytes;
      Writer Output(Bytes);
      return UniversalWasmWriter::write(Graph, EmptyWasm, Output);
    };

    auto Missing = MakeGraph();
    EXPECT_FALSE(Write(Missing));

    auto LocalShadow = MakeGraph();
    ASSERT_TRUE(LocalShadow.addSymbol(Symbol{"local_version", 1, 0, 1, false}));
    ASSERT_TRUE(LocalShadow.addSymbol(Symbol{"version", 1, 1, 1, true}));
    ASSERT_TRUE(LocalShadow.addSymbol(Symbol{"intrinsics", 1, 2, 1, true}));
    ASSERT_TRUE(LocalShadow.addSymbol(Symbol{"f0", 0, 0, 1, true}));
    EXPECT_TRUE(Write(LocalShadow));

    auto Duplicate = MakeGraph();
    ASSERT_TRUE(Duplicate.addSymbol(Symbol{"version", 1, 0, 1, true}));
    ASSERT_TRUE(Duplicate.addSymbol(Symbol{"intrinsics", 1, 1, 1, true}));
    ASSERT_TRUE(Duplicate.addSymbol(Symbol{"f0", 0, 0, 1, true}));
    ASSERT_TRUE(Duplicate.addSymbol(Symbol{"other", 0, 0, 1, true, "f0"}));
    EXPECT_FALSE(Write(Duplicate));

    auto Sparse = MakeGraph();
    ASSERT_TRUE(Sparse.addSymbol(Symbol{"version", 1, 0, 1, true}));
    ASSERT_TRUE(Sparse.addSymbol(Symbol{"intrinsics", 1, 1, 1, true}));
    ASSERT_TRUE(Sparse.addSymbol(Symbol{"f0", 0, 0, 1, true}));
    ASSERT_TRUE(Sparse.addSymbol(Symbol{"f2", 0, 0, 1, true}));
    EXPECT_FALSE(Write(Sparse));

    auto NonCanonical = MakeGraph();
    ASSERT_TRUE(NonCanonical.addSymbol(Symbol{"version", 1, 0, 1, true}));
    ASSERT_TRUE(NonCanonical.addSymbol(Symbol{"intrinsics", 1, 1, 1, true}));
    ASSERT_TRUE(NonCanonical.addSymbol(Symbol{"f0", 0, 0, 1, true}));
    ASSERT_TRUE(NonCanonical.addSymbol(Symbol{"f01", 0, 0, 1, true}));
    EXPECT_TRUE(Write(NonCanonical));

    LinkGraph Darwin(Target::X86_64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Darwin.beginInput("symbols.o"));
    ASSERT_TRUE(Darwin.addSection(
        Section{"__text", SectionKind::Text, 1, 1, 0, 0, {0}}));
    ASSERT_TRUE(Darwin.addSection(
        Section{"__data", SectionKind::Data, 1, 2, 1, 1, {1, 2}}));
    ASSERT_TRUE(Darwin.addSymbol(Symbol{"_version", 1, 0, 1, true}));
    ASSERT_TRUE(Darwin.addSymbol(Symbol{"_intrinsics", 1, 1, 1, true}));
    ASSERT_TRUE(Darwin.addSymbol(Symbol{"_f0", 0, 0, 1, true}));
    EXPECT_TRUE(Write(Darwin));
  }

  // Reject indices beyond the capacity of a vector.
  {
    // (module)
    constexpr std::array<WasmEdge::Byte, 8> EmptyWasm{0x00, 0x61, 0x73, 0x6D,
                                                      0x01, 0x00, 0x00, 0x00};
    const auto Capacity = std::vector<uint64_t>().max_size();
    for (const char Prefix : {'t', 'f'}) {
      LinkGraph Graph(Target::X86_64, Endianness::Little);
      ASSERT_TRUE(Graph.beginInput("oversized-symbol.o"));
      auto Text = Graph.addSection(
          Section{".text", SectionKind::Text, 1, 1, 0, 0, {0}});
      auto Data = Graph.addSection(
          Section{".data", SectionKind::Data, 1, 2, 1, 1, {1, 2}});
      ASSERT_TRUE(Text && Data);
      ASSERT_TRUE(Graph.addSymbol(Symbol{"version", *Data, 0, 1, true}));
      ASSERT_TRUE(Graph.addSymbol(Symbol{"intrinsics", *Data, 1, 1, true}));
      ASSERT_TRUE(Graph.addSymbol(
          Symbol{std::string(1, Prefix) + std::to_string(Capacity), *Text, 0, 1,
                 true}));
      ASSERT_TRUE(applyRelocations(Graph));
      std::vector<WasmEdge::Byte> Bytes;
      Writer Output(Bytes);
      bool Written = true;

      EXPECT_NO_THROW(Written = static_cast<bool>(UniversalWasmWriter::write(
                          Graph, EmptyWasm, Output)));
      EXPECT_FALSE(Written);
      EXPECT_TRUE(Bytes.empty());
    }
  }

  // Reject incomplete tables.
  {
    for (const auto &[Names, Message] :
         std::array<std::pair<std::vector<std::string_view>, std::string_view>,
                    3>{{
             {{"intrinsics", "f0"},
              "invalid semantic symbol tables version=false intrinsics=true"},
             {{"version", "f0"},
              "invalid semantic symbol tables version=true intrinsics=false"},
             {{"version", "intrinsics", "t1", "f0"},
              "missing type table entry"},
         }}) {
      LinkGraph Graph(Target::X86_64, Endianness::Little);
      ASSERT_TRUE(Graph.beginInput("semantic.o"));
      ASSERT_TRUE(Graph.addSection(
          Section{".text", SectionKind::Text, 1, 1, 0, 0, {0}}));
      for (const auto Name : Names) {
        ASSERT_TRUE(Graph.addSymbol(Symbol{std::string(Name), 0, 0, 1, true}));
      }
      ASSERT_TRUE(applyRelocations(Graph));
      std::vector<WasmEdge::Byte> Bytes;
      Writer Output(Bytes);
      auto Result =
          UniversalWasmWriter::write(Graph, UniversalEmptyWasm, Output);
      ASSERT_FALSE(Result);
      EXPECT_EQ(Result.error().Message,
                "universal writer: " + std::string(Message));
      EXPECT_TRUE(Bytes.empty());
    }
  }

  // Write a code table that starts after index zero.
  {
    auto Initial = makeUniversalGraph(ObjectFormat::ELF, 0);
    ASSERT_TRUE(Initial) << Initial.error().Message;
    auto &Graph = *Initial;
    for (const auto *Name : {"f2", "f3", "t", "fx", "f1x"}) {
      ASSERT_TRUE(Graph.addSymbol(Symbol{Name, 0, 0, 1, true}));
    }
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(UniversalWasmWriter::write(Graph, UniversalEmptyWasm, Output));
    size_t Offset = UniversalEmptyWasm.size() + 1;
    const size_t End = Bytes.size();
    readULEB(Bytes, Offset, End);
    EXPECT_EQ(readULEB(Bytes, Offset, End), 8U);
    Offset += 8;
    readULEB(Bytes, Offset, End);
    // The system, the architecture, and no marker of the collector.
    Offset += 2;
    ASSERT_LT(Offset, End);
    EXPECT_EQ(Bytes[Offset++], 0U);
    EXPECT_EQ(readULEB(Bytes, Offset, End), 0x200U);
    EXPECT_EQ(readULEB(Bytes, Offset, End), 0x201U);
    EXPECT_EQ(readULEB(Bytes, Offset, End), 0U);
    EXPECT_EQ(readULEB(Bytes, Offset, End), 2U);
    EXPECT_EQ(readULEB(Bytes, Offset, End), 0x100U);
    EXPECT_EQ(readULEB(Bytes, Offset, End), 0x100U);

    std::vector<WasmEdge::Byte> Closed;
    Writer ClosedOutput(Closed);
    ASSERT_TRUE(ClosedOutput.close());
    auto Result =
        UniversalWasmWriter::write(Graph, UniversalEmptyWasm, ClosedOutput);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message,
              "universal writer: failed to write output");
    EXPECT_EQ(Result.error().Kind, DiagnosticKind::IO);
    EXPECT_TRUE(Closed.empty());
  }
}

TEST_F(NativeWriterUniversalWasmTest, BuildsDenseTablesFromSemanticAddresses) {
  const std::array<SemanticAddress, 6> Symbols{{{"f4", 0x40},
                                                {"t1", 0x11},
                                                {"version", 0x1},
                                                {"f3", 0x30},
                                                {"helper", 0x99},
                                                {"t0", 0x10}}};
  auto Missing = UniversalWasmWriter::buildTables(Symbols);
  ASSERT_FALSE(Missing);
  EXPECT_EQ(Missing.error().Message,
            "universal writer: invalid semantic symbol tables version=true "
            "intrinsics=false");

  std::vector<SemanticAddress> Complete(Symbols.begin(), Symbols.end());
  Complete.push_back({"intrinsics", 0x2});
  auto Tables = UniversalWasmWriter::buildTables(Complete);
  ASSERT_TRUE(Tables) << Tables.error().Message;
  EXPECT_EQ(Tables->Version, 0x1U);
  EXPECT_EQ(Tables->Intrinsics, 0x2U);
  EXPECT_FALSE(Tables->GCCapable);
  EXPECT_EQ(Tables->Types, (std::vector<uint64_t>{0x10, 0x11}));
  EXPECT_EQ(Tables->Codes, (std::vector<uint64_t>{0x30, 0x40}));

  Complete.push_back({"gc.capable", 0x3});
  Tables = UniversalWasmWriter::buildTables(Complete);
  ASSERT_TRUE(Tables) << Tables.error().Message;
  EXPECT_TRUE(Tables->GCCapable);

  const std::array<std::pair<SemanticAddress, std::string_view>, 5> Malformed{{
      {{"gc.capable", 0x4}, "duplicate gc.capable symbol"},
      {{"f4", 0x41}, "duplicate code index"},
      {{"t0", 0x12}, "duplicate type index"},
      {{"f6", 0x60}, "missing code table entry"},
      {{"f4294967296", 0x60}, "code index out of range"},
  }};
  for (const auto &[Extra, Message] : Malformed) {
    SCOPED_TRACE(Message);
    auto Invalid = Complete;
    Invalid.push_back(Extra);
    auto Result = UniversalWasmWriter::buildTables(Invalid);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message,
              "universal writer: " + std::string(Message));
  }
}

LinkGraph makeUniversalCOFFPDataGraph(size_t FirstSize = 12,
                                      size_t SecondSize = 12) {
  LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::COFF);
  EXPECT_TRUE(Graph.beginInput("runtime-functions.obj"));
  auto Text =
      Graph.addSection(Section{".text", SectionKind::Text, 16, 64, 0x100, 0,
                               std::vector<WasmEdge::Byte>(64)});
  auto Data = Graph.addSection(
      Section{".data", SectionKind::Data, 8, 2, 0x200, 0, {0, 0}});
  EXPECT_TRUE(Graph.addSection(Section{".xdata",
                                       SectionKind::Unwind,
                                       4,
                                       8,
                                       0x300,
                                       0,
                                       {1, 0, 0, 0, 1, 0, 0, 0},
                                       SectionPurpose::XData}));
  EXPECT_TRUE(Graph.addSection(
      Section{".pdata$a", SectionKind::Unwind, 4, FirstSize, 0x400, 0,
              std::vector<WasmEdge::Byte>(FirstSize), SectionPurpose::PData}));
  EXPECT_TRUE(Graph.addSection(
      Section{".pdata$b", SectionKind::Unwind, 4, SecondSize, 0x500, 0,
              std::vector<WasmEdge::Byte>(SecondSize), SectionPurpose::PData}));
  EXPECT_TRUE(Text && Data);
  EXPECT_TRUE(Graph.addSymbol(Symbol{"version", *Data, 0, 1, true}));
  EXPECT_TRUE(Graph.addSymbol(Symbol{"intrinsics", *Data, 1, 1, true}));
  EXPECT_TRUE(Graph.addSymbol(Symbol{"f0", *Text, 0, 1, true}));
  return Graph;
}

TEST_F(NativeWriterUniversalWasmTest, InvalidCOFFPData) {
  // Test invalid COFF .pdata sections.
  //
  //   1.  Reject malformed entries.
  //   2.  Reject entries that overlap.
  //   3.  Reject an address that overflows.
  //   4.  Forward the diagnostics of the PE unwind check.

  REQUIRE_NATIVE_TARGET(Target::X86_64);

  // Reject malformed entries.
  {
    // (module)
    constexpr std::array<WasmEdge::Byte, 8> EmptyWasm{0x00, 0x61, 0x73, 0x6D,
                                                      0x01, 0x00, 0x00, 0x00};
    for (auto Graph :
         {makeUniversalCOFFPDataGraph(13, 12), makeUniversalCOFFPDataGraph()}) {
      if (Graph.getSections()[3].VirtualSize == 12) {
        for (const SectionId Id : {SectionId{3}, SectionId{4}}) {
          write32le(const_cast<Section &>(Graph.getSections()[Id]).Content, 0,
                    0x100);
          write32le(const_cast<Section &>(Graph.getSections()[Id]).Content, 4,
                    0x120);
          write32le(const_cast<Section &>(Graph.getSections()[Id]).Content, 8,
                    0x300);
        }
      }
      ASSERT_TRUE(applyRelocations(Graph));
      std::vector<WasmEdge::Byte> Bytes;
      Writer Output(Bytes);
      EXPECT_FALSE(UniversalWasmWriter::write(Graph, EmptyWasm, Output));
      EXPECT_TRUE(Bytes.empty());
    }
  }

  // Reject entries that overlap.
  {
    // (module)
    constexpr std::array<WasmEdge::Byte, 8> EmptyWasm{0x00, 0x61, 0x73, 0x6D,
                                                      0x01, 0x00, 0x00, 0x00};
    auto Graph = makeUniversalCOFFPDataGraph();
    write32le(const_cast<Section &>(Graph.getSections()[3]).Content, 0, 0x100);
    write32le(const_cast<Section &>(Graph.getSections()[3]).Content, 4, 0x130);
    write32le(const_cast<Section &>(Graph.getSections()[3]).Content, 8, 0x300);
    write32le(const_cast<Section &>(Graph.getSections()[4]).Content, 0, 0x120);
    write32le(const_cast<Section &>(Graph.getSections()[4]).Content, 4, 0x140);
    write32le(const_cast<Section &>(Graph.getSections()[4]).Content, 8, 0x304);
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);

    EXPECT_FALSE(UniversalWasmWriter::write(Graph, EmptyWasm, Output));
    EXPECT_TRUE(Bytes.empty());
  }

  // Reject an address that overflows.
  {
    // (module)
    constexpr std::array<WasmEdge::Byte, 8> EmptyWasm{0x00, 0x61, 0x73, 0x6D,
                                                      0x01, 0x00, 0x00, 0x00};
    LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::COFF);
    ASSERT_TRUE(Graph.beginInput("pdata-overflow.obj"));
    auto Text = Graph.addSection(Section{".text", SectionKind::Text, 1, 0x20,
                                         PEImageBase + 0x100, 0,
                                         std::vector<WasmEdge::Byte>(0x20)});
    auto Data = Graph.addSection(Section{
        ".data", SectionKind::Data, 1, 2, PEImageBase + 0x200, 0, {0, 0}});
    ASSERT_TRUE(Graph.addSection(Section{".xdata",
                                         SectionKind::Unwind,
                                         1,
                                         4,
                                         PEImageBase + 0x300,
                                         0,
                                         {1, 0, 0, 0},
                                         SectionPurpose::XData}));
    std::vector<WasmEdge::Byte> PData(12);
    write32le(PData, 0, 0x100);
    write32le(PData, 4, 0x120);
    write32le(PData, 8, 0x300);
    ASSERT_TRUE(Graph.addSection(Section{".pdata", SectionKind::Unwind, 1, 12,
                                         UINT64_MAX - 5, 0, std::move(PData),
                                         SectionPurpose::PData}));
    ASSERT_TRUE(Text && Data);
    ASSERT_TRUE(Graph.addSymbol(Symbol{"version", *Data, 0, 1, true}));
    ASSERT_TRUE(Graph.addSymbol(Symbol{"intrinsics", *Data, 1, 1, true}));
    ASSERT_TRUE(Graph.addSymbol(Symbol{"f0", *Text, 0, 1, true}));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);

    EXPECT_FALSE(UniversalWasmWriter::write(Graph, EmptyWasm, Output));
    EXPECT_TRUE(Bytes.empty());
  }

  // Forward the diagnostics of the PE unwind check.
  {
    auto Initial = makeUniversalGraph(ObjectFormat::COFF, PEImageBase);
    ASSERT_TRUE(Initial) << Initial.error().Message;
    auto &Graph = *Initial;
    ASSERT_TRUE(Graph.addSymbol(Symbol{"f0", 0, 0, 1, true}));
    constexpr uint32_t HandlerRecord = 4;
    std::vector<WasmEdge::Byte> XData(HandlerRecord + 16);
    XData[0] = 1;
    XData[HandlerRecord] = 0x09;
    writeInteger(XData, HandlerRecord + 4, 0x1000, 4, Endianness::Little);
    const auto XDataId = addPDataTargets(Graph, std::move(XData));
    ASSERT_TRUE(XDataId);
    ASSERT_TRUE(
        addPData(Graph, PEImageBase + 0x3000, 0x1000, 0x2000 + HandlerRecord));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    auto Result = UniversalWasmWriter::write(Graph, UniversalEmptyWasm, Output);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message,
              "universal writer: PE runtime function table: unsupported x86_64 "
              "PE exception handler");
    EXPECT_EQ(Result.error().Section, *XDataId);
    EXPECT_EQ(Result.error().SectionName, ".xdata");
    EXPECT_EQ(Result.error().Offset, HandlerRecord);
    EXPECT_EQ(Result.error().Kind, DiagnosticKind::Unsupported);
    EXPECT_TRUE(Bytes.empty());
  }
}

TEST_F(NativeWriterUniversalWasmTest, COFFPData) {
  // Test COFF .pdata sections.
  //
  //   1.  Keep the section outside merged sections.
  //   2.  Compact and sort the entries.
  //   3.  Place the section at the lowest address.
  //   4.  Leave other COFF unwind sections unchanged.
  //   5.  Keep an empty section and skip compact unwind.

  REQUIRE_NATIVE_TARGET(Target::X86_64);

  // Keep the section outside merged sections.
  {
    LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::COFF);
    ASSERT_TRUE(Graph.beginInput("straddled-pdata.obj"));
    auto Text =
        Graph.addSection(Section{".text", SectionKind::Text, 16, 64, 0x100, 0,
                                 std::vector<WasmEdge::Byte>(64)});
    auto Data = Graph.addSection(
        Section{".data", SectionKind::Data, 8, 2, 0x200, 0, {0, 0}});
    ASSERT_TRUE(Graph.addSection(
        Section{".pdata", SectionKind::Unwind, 4, 12, 0x400, 0,
                std::vector<WasmEdge::Byte>(12), SectionPurpose::PData}));
    ASSERT_TRUE(Graph.addSection(Section{".xdata",
                                         SectionKind::Unwind,
                                         4,
                                         8,
                                         0x600,
                                         0,
                                         {1, 0, 0, 0, 1, 0, 0, 0},
                                         SectionPurpose::XData}));
    ASSERT_TRUE(Text && Data);
    ASSERT_TRUE(Graph.addSymbol(Symbol{"version", *Data, 0, 1, true}));
    ASSERT_TRUE(Graph.addSymbol(Symbol{"intrinsics", *Data, 1, 1, true}));
    ASSERT_TRUE(Graph.addSymbol(Symbol{"f0", *Text, 0, 1, true}));
    write32le(const_cast<Section &>(Graph.getSections()[2]).Content, 0, 0x100);
    write32le(const_cast<Section &>(Graph.getSections()[2]).Content, 4, 0x110);
    write32le(const_cast<Section &>(Graph.getSections()[2]).Content, 8, 0x600);
    ASSERT_TRUE(applyRelocations(Graph));
    const auto Output = Directory / "straddled-pdata.wasm";

    ASSERT_TRUE(writeUniversalWasmFile(Graph, TinyWasm, Output));
    const auto Metadata = parseAOTMetadata(Output);
    const auto PData =
        std::find_if(Metadata.Sections.begin(), Metadata.Sections.end(),
                     [](const auto &Value) { return std::get<0>(Value) == 4; });
    ASSERT_NE(PData, Metadata.Sections.end());
    EXPECT_EQ(std::get<1>(*PData), 0x400U);
    EXPECT_TRUE(std::none_of(Metadata.Sections.begin(), Metadata.Sections.end(),
                             [](const auto &Value) {
                               return std::get<0>(Value) != 4 &&
                                      std::get<1>(Value) <= 0x400 &&
                                      0x400 < std::get<1>(Value) +
                                                  std::get<2>(Value);
                             }));
  }

  // Compact and sort the entries.
  {
    auto Graph = makeUniversalCOFFPDataGraph();
    write32le(const_cast<Section &>(Graph.getSections()[3]).Content, 0, 0x120);
    write32le(const_cast<Section &>(Graph.getSections()[3]).Content, 4, 0x130);
    write32le(const_cast<Section &>(Graph.getSections()[3]).Content, 8, 0x304);
    write32le(const_cast<Section &>(Graph.getSections()[4]).Content, 0, 0x100);
    write32le(const_cast<Section &>(Graph.getSections()[4]).Content, 4, 0x110);
    write32le(const_cast<Section &>(Graph.getSections()[4]).Content, 8, 0x300);
    ASSERT_TRUE(applyRelocations(Graph));
    const auto Output = Directory / "sorted-pdata.wasm";

    ASSERT_TRUE(writeUniversalWasmFile(Graph, TinyWasm, Output));
    const auto Metadata = parseAOTMetadata(Output);
    const auto PData =
        std::find_if(Metadata.Sections.begin(), Metadata.Sections.end(),
                     [](const auto &Value) { return std::get<0>(Value) == 4; });
    ASSERT_NE(PData, Metadata.Sections.end());
    EXPECT_EQ(std::get<1>(*PData), 0x400U);
    EXPECT_EQ(std::get<2>(*PData), 24U);
    ASSERT_EQ(std::get<3>(*PData).size(), 24U);
    EXPECT_EQ(read32le(std::get<3>(*PData), 0), 0x100U);
    EXPECT_EQ(read32le(std::get<3>(*PData), 12), 0x120U);
    const auto XData = std::find_if(
        Metadata.Sections.begin(), Metadata.Sections.end(),
        [](const auto &Value) {
          return std::get<1>(Value) <= 0x300 &&
                 0x308 <= std::get<1>(Value) + std::get<3>(Value).size();
        });
    ASSERT_NE(XData, Metadata.Sections.end());
    EXPECT_EQ(std::get<0>(*XData), 2U);
  }

  // Place the section at the lowest address.
  {
    auto Graph = makeUniversalCOFFPDataGraph();
    auto &First = const_cast<Section &>(Graph.getSections()[3]);
    auto &Second = const_cast<Section &>(Graph.getSections()[4]);
    std::swap(First.Address, Second.Address);
    write32le(First.Content, 0, 0x120);
    write32le(First.Content, 4, 0x130);
    write32le(First.Content, 8, 0x304);
    write32le(Second.Content, 0, 0x100);
    write32le(Second.Content, 4, 0x110);
    write32le(Second.Content, 8, 0x300);
    ASSERT_TRUE(applyRelocations(Graph));
    const auto Output = Directory / "reverse-pdata.wasm";

    ASSERT_TRUE(writeUniversalWasmFile(Graph, TinyWasm, Output));
    const auto Metadata = parseAOTMetadata(Output);
    const auto PData =
        std::find_if(Metadata.Sections.begin(), Metadata.Sections.end(),
                     [](const auto &Value) { return std::get<0>(Value) == 4; });
    ASSERT_NE(PData, Metadata.Sections.end());
    EXPECT_EQ(std::get<1>(*PData), 0x400U);
    EXPECT_EQ(std::get<2>(*PData), 24U);
    EXPECT_EQ(read32le(std::get<3>(*PData), 0), 0x100U);
    EXPECT_EQ(read32le(std::get<3>(*PData), 12), 0x120U);
  }

  // Leave other COFF unwind sections unchanged.
  {
    LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::COFF);
    ASSERT_TRUE(Graph.beginInput("non-pdata.obj"));
    auto Text =
        Graph.addSection(Section{".text", SectionKind::Text, 1, 1, 0, 0, {0}});
    auto Data = Graph.addSection(
        Section{".data", SectionKind::Data, 1, 2, 0x100, 0, {0, 0}});
    ASSERT_TRUE(Graph.addSection(Section{".xdata",
                                         SectionKind::Unwind,
                                         1,
                                         3,
                                         0x200,
                                         0,
                                         {1, 2, 3},
                                         SectionPurpose::XData}));
    ASSERT_TRUE(Graph.addSection(Section{".eh_frame",
                                         SectionKind::Unwind,
                                         1,
                                         3,
                                         0x300,
                                         0,
                                         {4, 5, 6},
                                         SectionPurpose::EHFrame}));
    ASSERT_TRUE(Text && Data);
    ASSERT_TRUE(Graph.addSymbol(Symbol{"version", *Data, 0, 1, true}));
    ASSERT_TRUE(Graph.addSymbol(Symbol{"intrinsics", *Data, 1, 1, true}));
    ASSERT_TRUE(Graph.addSymbol(Symbol{"f0", *Text, 0, 1, true}));
    ASSERT_TRUE(applyRelocations(Graph));
    const auto Output = Directory / "non-pdata.wasm";

    ASSERT_TRUE(writeUniversalWasmFile(Graph, TinyWasm, Output));
    const auto Metadata = parseAOTMetadata(Output);
    EXPECT_TRUE(std::none_of(
        Metadata.Sections.begin(), Metadata.Sections.end(),
        [](const auto &Value) { return std::get<0>(Value) == 4; }));
    const auto HasDataSection = [&Metadata](uint64_t Address,
                                            std::vector<WasmEdge::Byte> Bytes) {
      return std::find(Metadata.Sections.begin(), Metadata.Sections.end(),
                       decltype(Metadata.Sections)::value_type{
                           2, Address, Bytes.size(), Bytes}) !=
             Metadata.Sections.end();
    };
    EXPECT_TRUE(HasDataSection(0x200, {1, 2, 3}));
    EXPECT_TRUE(HasDataSection(0x300, {4, 5, 6}));
  }

  // Keep an empty section and skip compact unwind.
  {
    auto Initial = makeUniversalGraph(ObjectFormat::COFF, PEImageBase);
    ASSERT_TRUE(Initial) << Initial.error().Message;
    auto &Graph = *Initial;
    ASSERT_TRUE(Graph.addSymbol(Symbol{"f0", 0, 0, 1, true}));
    ASSERT_TRUE(Graph.addSection(Section{".pdata",
                                         SectionKind::Unwind,
                                         4,
                                         0,
                                         PEImageBase + 0x300,
                                         0,
                                         {},
                                         SectionPurpose::PData}));
    ASSERT_TRUE(Graph.addSection(Section{
        "__compact_unwind", SectionKind::Unwind, 8, 8, PEImageBase + 0x400, 0,
        std::vector<WasmEdge::Byte>(8), SectionPurpose::CompactUnwind}));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(UniversalWasmWriter::write(Graph, UniversalEmptyWasm, Output));
    size_t Offset = UniversalEmptyWasm.size() + 1;
    const size_t End = Bytes.size();
    readULEB(Bytes, Offset, End);
    Offset += readULEB(Bytes, Offset, End);
    readULEB(Bytes, Offset, End);
    Offset += 3;
    for (size_t I = 0; I < 3; ++I) {
      readULEB(Bytes, Offset, End);
    }
    EXPECT_EQ(readULEB(Bytes, Offset, End), 1U);
    readULEB(Bytes, Offset, End);
    ASSERT_EQ(readULEB(Bytes, Offset, End), 3U);
    std::vector<std::pair<uint64_t, uint64_t>> Sections;
    for (size_t I = 0; I < 3; ++I) {
      ++Offset;
      const uint64_t Address = readULEB(Bytes, Offset, End);
      const uint64_t Size = readULEB(Bytes, Offset, End);
      Offset += readULEB(Bytes, Offset, End);
      Sections.emplace_back(Address, Size);
    }
    EXPECT_EQ(Sections, (std::vector<std::pair<uint64_t, uint64_t>>{
                            {0x100, 1}, {0x200, 2}, {0x300, 0}}));
  }
}

TEST_F(NativeWriterUniversalWasmTest, SectionMerging) {
  // Test the merging of output sections.
  //
  //   1.  Merge sections of one kind only across small gaps.
  //   2.  Keep data sections apart when another section is between them.

  // Merge sections of one kind only across small gaps.
  {
    LinkGraph Graph(getNativeTarget(), getNativeTarget() == Target::S390X
                                           ? Endianness::Big
                                           : Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("merge.o"));
    ASSERT_TRUE(setHostELFFlags(Graph));
    ASSERT_TRUE(Graph.addSection(
        Section{".text.a", SectionKind::Text, 1, 2, 0x10, 0, {1, 2}}));
    ASSERT_TRUE(Graph.addSection(
        Section{".text.b", SectionKind::Text, 8, 2, 0x18, 2, {3, 4}}));
    ASSERT_TRUE(Graph.addSection(
        Section{".data.a", SectionKind::Data, 1, 2, 0x1000, 4, {5, 6}}));
    ASSERT_TRUE(Graph.addSection(
        Section{".data.b", SectionKind::Data, 4, 1, 0x1004, 6, {7}}));
    ASSERT_TRUE(Graph.addSymbol(Symbol{"f0", 0, 0, 1, true}));
    ASSERT_TRUE(Graph.addSymbol(Symbol{"version", 2, 0, 1, true}));
    ASSERT_TRUE(Graph.addSymbol(Symbol{"intrinsics", 3, 0, 1, true}));
    ASSERT_TRUE(applyRelocations(Graph));
    const auto Output = Directory / "merged.wasm";

    ASSERT_TRUE(writeUniversalWasmFile(Graph, TinyWasm, Output));
    const auto Metadata = parseAOTMetadata(Output);
    ASSERT_EQ(Metadata.Sections.size(), 3U);
    EXPECT_EQ(Metadata.Sections[0],
              (decltype(Metadata.Sections)::value_type{1, 0x10, 2, {1, 2}}));
    EXPECT_EQ(Metadata.Sections[1],
              (decltype(Metadata.Sections)::value_type{1, 0x18, 2, {3, 4}}));
    EXPECT_EQ(Metadata.Sections[2], (decltype(Metadata.Sections)::value_type{
                                        2, 0x1000, 5, {5, 6, 0, 0, 7}}));
  }

  // Keep data sections apart when another section is between them.
  {
    LinkGraph Graph(getNativeTarget(), getNativeTarget() == Target::S390X
                                           ? Endianness::Big
                                           : Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("gaps.o"));
    ASSERT_TRUE(setHostELFFlags(Graph));
    ASSERT_TRUE(Graph.addSection(
        Section{".text", SectionKind::Text, 1, 4, 0x00000, 0, {0, 0, 0, 0}}));
    auto ReadOnly = Graph.addSection(Section{
        ".rodata", SectionKind::ReadOnly, 1, 4, 0x10000, 0, {1, 2, 3, 4}});
    ASSERT_TRUE(ReadOnly);
    ASSERT_TRUE(Graph.addSection(Section{".eh_frame",
                                         SectionKind::Unwind,
                                         4,
                                         4,
                                         0x20000,
                                         0,
                                         {0, 0, 0, 0},
                                         SectionPurpose::EHFrame}));
    auto Data = Graph.addSection(
        Section{".data", SectionKind::Data, 1, 4, 0x30000, 0, {5, 6, 7, 8}});
    ASSERT_TRUE(Data);
    ASSERT_TRUE(Graph.addSymbol(Symbol{"version", *Data, 0, 1, true}));
    ASSERT_TRUE(Graph.addSymbol(Symbol{"intrinsics", *Data, 1, 1, true}));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(UniversalWasmWriter::write(Graph, UniversalEmptyWasm, Output));
    EXPECT_LT(Bytes.size(), 4096U);
  }
}

TEST_F(NativeWriterUniversalWasmTest, SerializesLoaderSchema) {
  LinkGraph Graph(getNativeTarget(), getNativeTarget() == Target::S390X
                                         ? Endianness::Big
                                         : Endianness::Little);
  ASSERT_TRUE(Graph.beginInput("golden.o"));
  ASSERT_TRUE(setHostELFFlags(Graph));
  auto Text = Graph.addSection(
      Section{".text", SectionKind::Text, 4, 4, 0x20, 0, {1, 2, 3, 4}});
  auto Data = Graph.addSection(
      Section{".data", SectionKind::Data, 8, 3, 0x28, 4, {5, 6, 7}});
  auto Bss =
      Graph.addSection(Section{".bss", SectionKind::BSS, 16, 9, 0x30, 0, {}});
  auto Unwind = Graph.addSection(Section{".eh_frame",
                                         SectionKind::Unwind,
                                         8,
                                         2,
                                         0x40,
                                         7,
                                         {8, 9},
                                         SectionPurpose::EHFrame});
  ASSERT_TRUE(Text && Data && Bss && Unwind);
  ASSERT_TRUE(Graph.addSymbol(Symbol{"version", *Data, 1, 1, true}));
  ASSERT_TRUE(Graph.addSymbol(Symbol{"intrinsics", *Data, 2, 1, true}));
  ASSERT_TRUE(Graph.addSymbol(Symbol{"gc.capable", *Data, 1, 1, true}));
  ASSERT_TRUE(
      Graph.addSymbol(Symbol{"f0", *Text, 2, 1, true, {}, false, true}));
  ASSERT_TRUE(applyRelocations(Graph));
  const auto Output = Directory / "golden.wasm";

  ASSERT_TRUE(writeUniversalWasmFile(Graph, TinyWasm, Output));
  WasmEdge::Configure Conf;
  Conf.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::AOT);
  WasmEdge::Loader::Loader Loader(Conf);
  auto Module = Loader.parseModule(Output);
  ASSERT_TRUE(Module);
  const auto &AOT = (*Module)->getAOTSection();
  EXPECT_EQ(AOT.getVersion(), WasmEdge::AOT::kBinaryVersion);
  expectHostAOTHeader(AOT.getOSType(), AOT.getArchType());
  EXPECT_TRUE(AOT.getGCCapable());
  EXPECT_EQ(AOT.getVersionAddress(), 0x29U);
  EXPECT_EQ(AOT.getIntrinsicsAddress(), 0x2AU);
  EXPECT_TRUE(AOT.getTypesAddress().empty());
  EXPECT_EQ(AOT.getCodesAddress(), (std::vector<uintptr_t>{0x23}));
  EXPECT_EQ(AOT.getSections().size(), 4U);
  EXPECT_EQ(
      AOT.getSections()[0],
      (std::tuple<uint8_t, uint64_t, uint64_t, std::vector<WasmEdge::Byte>>{
          1, 0x20, 4, {1, 2, 3, 4}}));
  EXPECT_EQ(
      AOT.getSections()[1],
      (std::tuple<uint8_t, uint64_t, uint64_t, std::vector<WasmEdge::Byte>>{
          2, 0x28, 3, {5, 6, 7}}));
  EXPECT_EQ(
      AOT.getSections()[2],
      (std::tuple<uint8_t, uint64_t, uint64_t, std::vector<WasmEdge::Byte>>{
          3, 0x30, 9, {}}));
  EXPECT_EQ(
      AOT.getSections()[3],
      (std::tuple<uint8_t, uint64_t, uint64_t, std::vector<WasmEdge::Byte>>{
          4, 0x40, 2, {8, 9}}));
}

TEST_F(NativeWriterUniversalWasmTest, UnwindPurpose) {
  // Test the output kind of unwind sections.
  //
  //   1.  Select the kind by the purpose of the section.
  //   2.  Write an ELF section with the name .pdata as data.

  // Select the kind by the purpose of the section.
  {
    LinkGraph Graph(getNativeTarget(), getNativeTarget() == Target::S390X
                                           ? Endianness::Big
                                           : Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("unwind-kinds.o"));
    ASSERT_TRUE(setHostELFFlags(Graph));
    auto Text =
        Graph.addSection(Section{".text", SectionKind::Text, 1, 1, 0, 0, {0}});
    auto Data = Graph.addSection(
        Section{".data", SectionKind::Data, 1, 2, 0x1000, 0, {0, 0}});
    ASSERT_TRUE(Graph.addSection(Section{".ARM.exidx",
                                         SectionKind::Unwind,
                                         4,
                                         4,
                                         0x2000,
                                         0,
                                         {1, 2, 3, 4},
                                         SectionPurpose::ARMExidx}));
    ASSERT_TRUE(Graph.addSection(Section{".eh_frame",
                                         SectionKind::Unwind,
                                         4,
                                         4,
                                         0x3000,
                                         0,
                                         {0, 0, 0, 0},
                                         SectionPurpose::EHFrame}));
    ASSERT_TRUE(Graph.addSection(Section{
        ".unwind", SectionKind::Unwind, 4, 4, 0x4000, 0, {5, 6, 7, 8}}));
    ASSERT_TRUE(Text && Data);
    ASSERT_TRUE(Graph.addSymbol(Symbol{"version", *Data, 0, 1, true}));
    ASSERT_TRUE(Graph.addSymbol(Symbol{"intrinsics", *Data, 1, 1, true}));
    ASSERT_TRUE(Graph.addSymbol(Symbol{"f0", *Text, 0, 1, true}));
    ASSERT_TRUE(applyRelocations(Graph));
    const auto Output = Directory / "unwind-kinds.wasm";

    ASSERT_TRUE(writeUniversalWasmFile(Graph, TinyWasm, Output));
    const auto Metadata = parseAOTMetadata(Output);
    const auto Exidx = std::find_if(
        Metadata.Sections.begin(), Metadata.Sections.end(),
        [](const auto &Value) {
          const auto Address = std::get<1>(Value);
          const auto &Content = std::get<3>(Value);
          return Address <= 0x2000 && 0x2004 <= Address + Content.size() &&
                 std::equal(Content.begin() +
                                static_cast<std::ptrdiff_t>(0x2000 - Address),
                            Content.begin() +
                                static_cast<std::ptrdiff_t>(0x2004 - Address),
                            std::array<WasmEdge::Byte, 4>{1, 2, 3, 4}.begin());
        });
    const auto EHFrame = std::find_if(
        Metadata.Sections.begin(), Metadata.Sections.end(),
        [](const auto &Value) { return std::get<1>(Value) == 0x3000; });
    const auto Generic = std::find_if(
        Metadata.Sections.begin(), Metadata.Sections.end(),
        [](const auto &Value) {
          const auto Address = std::get<1>(Value);
          const auto &Content = std::get<3>(Value);
          return Address <= 0x4000 && 0x4004 <= Address + Content.size() &&
                 std::equal(Content.begin() +
                                static_cast<std::ptrdiff_t>(0x4000 - Address),
                            Content.begin() +
                                static_cast<std::ptrdiff_t>(0x4004 - Address),
                            std::array<WasmEdge::Byte, 4>{5, 6, 7, 8}.begin());
        });
    ASSERT_NE(Exidx, Metadata.Sections.end());
    ASSERT_NE(EHFrame, Metadata.Sections.end());
    ASSERT_NE(Generic, Metadata.Sections.end());
    EXPECT_EQ(std::get<0>(*Exidx), 2U);
    EXPECT_EQ(std::get<0>(*EHFrame), 4U);
    EXPECT_EQ(std::get<0>(*Generic), 2U);
  }

  // Write an ELF section with the name .pdata as data.
  {
    LinkGraph Graph(getNativeTarget(), getNativeTarget() == Target::S390X
                                           ? Endianness::Big
                                           : Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("ordinary-pdata.o"));
    ASSERT_TRUE(setHostELFFlags(Graph));
    auto Text =
        Graph.addSection(Section{".text", SectionKind::Text, 1, 1, 0, 0, {0}});
    auto Data = Graph.addSection(
        Section{".data", SectionKind::Data, 1, 2, 0x100, 0, {0, 0}});
    ASSERT_TRUE(Graph.addSection(Section{
        ".pdata", SectionKind::ReadOnly, 1, 4, 0x200, 0, {1, 2, 3, 4}}));
    ASSERT_TRUE(Text && Data);
    ASSERT_TRUE(Graph.addSymbol(Symbol{"version", *Data, 0, 1, true}));
    ASSERT_TRUE(Graph.addSymbol(Symbol{"intrinsics", *Data, 1, 1, true}));
    ASSERT_TRUE(Graph.addSymbol(Symbol{"f0", *Text, 0, 1, true}));
    ASSERT_TRUE(applyRelocations(Graph));
    const auto Output = Directory / "ordinary-pdata.wasm";

    ASSERT_TRUE(writeUniversalWasmFile(Graph, TinyWasm, Output));
    const auto Metadata = parseAOTMetadata(Output);
    EXPECT_TRUE(std::none_of(
        Metadata.Sections.begin(), Metadata.Sections.end(),
        [](const auto &Value) { return std::get<0>(Value) == 4; }));
    const auto PData =
        std::find_if(Metadata.Sections.begin(), Metadata.Sections.end(),
                     [](const auto &Value) {
                       const auto Address = std::get<1>(Value);
                       const auto &Content = std::get<3>(Value);
                       return std::get<0>(Value) == 2 && Address <= 0x200 &&
                              0x204 <= Address + Content.size();
                     });
    ASSERT_NE(PData, Metadata.Sections.end());
  }
}

TEST_F(NativeWriterUniversalWasmTest, OutputFile) {
  // Test failures of the output file.
  //
  //   1.  Keep the destination when the validation fails.
  //   2.  Report a destination that cannot be opened.

  // Keep the destination when the validation fails.
  {
    // (module)
    constexpr std::array<WasmEdge::Byte, 8> EmptyWasm{0x00, 0x61, 0x73, 0x6D,
                                                      0x01, 0x00, 0x00, 0x00};
    constexpr std::array<WasmEdge::Byte, 8> InvalidWasm{0x01, 0x61, 0x73, 0x6D,
                                                        0x01, 0x00, 0x00, 0x00};
    const std::vector<WasmEdge::Byte> Original{9, 8, 7, 6};
    const auto Output = Directory / "preserved.wasm";
    LinkGraph Graph(getNativeTarget(), getNativeTarget() == Target::S390X
                                           ? Endianness::Big
                                           : Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("invalid-graph.o"));
    ASSERT_TRUE(setHostELFFlags(Graph));

    for (const auto Wasm : {WasmEdge::Span<const WasmEdge::Byte>(InvalidWasm),
                            WasmEdge::Span<const WasmEdge::Byte>(EmptyWasm)}) {
      {
        std::ofstream File(Output,
                           std::ios_base::binary | std::ios_base::trunc);
        ASSERT_TRUE(File);
        File.write(reinterpret_cast<const char *>(Original.data()),
                   static_cast<std::streamsize>(Original.size()));
      }
      EXPECT_FALSE(writeUniversalWasmFile(Graph, Wasm, Output));
      EXPECT_EQ(readFile(Output), Original);
    }
  }

  // Report a destination that cannot be opened.
  {
    // (module)
    constexpr std::array<WasmEdge::Byte, 8> EmptyWasm{0x00, 0x61, 0x73, 0x6D,
                                                      0x01, 0x00, 0x00, 0x00};
    LinkGraph Graph(getNativeTarget(), getNativeTarget() == Target::S390X
                                           ? Endianness::Big
                                           : Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("valid.o"));
    ASSERT_TRUE(setHostELFFlags(Graph));
    auto Text =
        Graph.addSection(Section{".text", SectionKind::Text, 1, 1, 0, 0, {0}});
    auto Data = Graph.addSection(
        Section{".data", SectionKind::Data, 1, 2, 1, 1, {1, 2}});
    ASSERT_TRUE(Text && Data);
    ASSERT_TRUE(Graph.addSymbol(Symbol{"version", *Data, 0, 1, true}));
    ASSERT_TRUE(Graph.addSymbol(Symbol{"intrinsics", *Data, 1, 1, true}));
    ASSERT_TRUE(Graph.addSymbol(Symbol{"f0", *Text, 0, 1, true}));
    ASSERT_TRUE(applyRelocations(Graph));
    const auto Output = Directory / "missing" / "output.wasm";

    EXPECT_FALSE(writeUniversalWasmFile(Graph, EmptyWasm, Output));
    EXPECT_FALSE(std::filesystem::exists(Output));
  }
}

TEST_F(NativeWriterUniversalWasmTest, WritesConvertedCompactUnwind) {
#if !defined(__x86_64__) && !defined(_M_X64) && !defined(__aarch64__) &&       \
    !defined(_M_ARM64)
  GTEST_SKIP() << "compact unwind conversion requires x86_64 or AArch64";
#else
#if defined(__x86_64__) || defined(_M_X64)
  constexpr const char *Triple = "x86_64-apple-macosx";
  constexpr std::string_view Instructions = "retq\n";
  constexpr uint32_t Encoding = UINT32_C(0x02010000);
  constexpr WasmEdge::Byte AOTArchitecture = 1;
  const auto Architecture = Target::X86_64;
#elif defined(__aarch64__) || defined(_M_ARM64)
  constexpr const char *Triple = "arm64-apple-macosx";
  constexpr std::string_view Instructions = "ret\n";
  constexpr uint32_t Encoding = UINT32_C(0x02000000);
  constexpr WasmEdge::Byte AOTArchitecture = 2;
  const auto Architecture = Target::AArch64;
#endif
  REQUIRE_LLVM_TARGET(Triple);
  const auto Object = makeAssemblyObject(
      llvm::Triple(Triple),
      ".text\n.globl _f0\n_f0:\n" + std::string(Instructions) +
          ".globl _t0\n_t0:\n" + std::string(Instructions) +
          ".section __DATA,__const\n.globl _version\n_version:\n.long 1\n"
          ".globl _intrinsics\n_intrinsics:\n.long 2\n"
          ".section __LD,__compact_unwind,regular,debug\n.p2align 3\n"
          ".quad _f0\n.long 1\n.long " +
          std::to_string(Encoding) +
          "\n.quad 0\n.quad 0\n.quad _t0\n.long 1\n.long " +
          std::to_string(Encoding) + "\n.quad 0\n.quad 0\n");
  auto Graph = ObjectReader::read(Object, Architecture);
  ASSERT_TRUE(Graph);
  ASSERT_EQ(Graph->getCompactUnwind().size(), 2U);
  ASSERT_TRUE(convertCompactUnwindToEHFrame(*Graph));
  ASSERT_TRUE(layout(*Graph, 0, 0x4000));
  ASSERT_TRUE(normalizeMachOEHFrame(*Graph));
  ASSERT_TRUE(validateMachOEHFrameCoverage(*Graph));
  const auto Starts = getMachOEHFrameStarts(*Graph, 0);
  ASSERT_TRUE(Starts);
  ASSERT_EQ(Starts->size(), 2U);
  for (const std::string_view Name : {"_f0", "_t0"}) {
    const auto Symbol =
        std::find_if(Graph->getSymbols().begin(), Graph->getSymbols().end(),
                     [&](const auto &Value) { return Value.Name == Name; });
    ASSERT_NE(Symbol, Graph->getSymbols().end()) << Name;
    const uint64_t Address =
        Graph->getSections()[Symbol->Section].Address + Symbol->Offset;
    EXPECT_NE(std::find(Starts->begin(), Starts->end(), Address), Starts->end())
        << Name;
  }
  ASSERT_TRUE(applyRelocations(*Graph));
  ASSERT_TRUE(Graph->getRebases().empty());

  const auto Output = Directory / "compact-unwind.wasm";
  ASSERT_TRUE(writeUniversalWasmFile(*Graph, TinyWasm, Output));
  const auto Bytes = readFile(Output);
  ASSERT_GT(Bytes.size(), TinyWasm.size());
  EXPECT_TRUE(std::equal(TinyWasm.begin(), TinyWasm.end(), Bytes.begin()));
  size_t Cursor = TinyWasm.size();
  ASSERT_EQ(Bytes[Cursor++], 0U);
  const auto ReadULEB = [&](size_t &Offset) {
    uint64_t Value = 0;
    unsigned Shift = 0;
    while (Offset < Bytes.size()) {
      const WasmEdge::Byte Part = Bytes[Offset++];
      Value |= static_cast<uint64_t>(Part & 0x7F) << Shift;
      if ((Part & 0x80) == 0) {
        return Value;
      }
      Shift += 7;
    }
    return UINT64_MAX;
  };
  const uint64_t PayloadSize = ReadULEB(Cursor);
  ASSERT_EQ(Cursor + PayloadSize, Bytes.size());
  const uint64_t NameSize = ReadULEB(Cursor);
  ASSERT_EQ(
      std::string_view(reinterpret_cast<const char *>(Bytes.data() + Cursor),
                       NameSize),
      "wasmedge");
  Cursor += NameSize;
  EXPECT_EQ(ReadULEB(Cursor), WasmEdge::AOT::kBinaryVersion);
  static_cast<void>(Bytes[Cursor++]);
  EXPECT_EQ(Bytes[Cursor++], AOTArchitecture);
  EXPECT_EQ(Bytes[Cursor++], 0U);
  for (unsigned I = 0; I < 2; ++I) {
    static_cast<void>(ReadULEB(Cursor));
  }
  for (unsigned List = 0; List < 2; ++List) {
    const uint64_t Count = ReadULEB(Cursor);
    for (uint64_t I = 0; I < Count; ++I) {
      static_cast<void>(ReadULEB(Cursor));
    }
  }
  const uint64_t SectionCount = ReadULEB(Cursor);
  std::vector<WasmEdge::Byte> Unwind;
  for (uint64_t I = 0; I < SectionCount; ++I) {
    const WasmEdge::Byte Kind = Bytes[Cursor++];
    static_cast<void>(ReadULEB(Cursor));
    static_cast<void>(ReadULEB(Cursor));
    const uint64_t ContentSize = ReadULEB(Cursor);
    ASSERT_LE(ContentSize, Bytes.size() - Cursor);
    const auto NativeContentSize = static_cast<size_t>(ContentSize);
    if (Kind == 4) {
      Unwind.assign(Bytes.data() + Cursor,
                    Bytes.data() + Cursor + NativeContentSize);
    }
    Cursor += NativeContentSize;
  }
  ASSERT_FALSE(Unwind.empty());
  EXPECT_EQ(std::vector<WasmEdge::Byte>(Unwind.end() - 4, Unwind.end()),
            std::vector<WasmEdge::Byte>(4));
#endif
}

} // namespace
