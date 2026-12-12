// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4244)
#endif
#include <llvm/Support/JSON.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include "LinkerTestUtils.h"
#include "NativeWriterTestHelpers.h"
#include "linker/compact_unwind.h"
#include "linker/eh_frame.h"
#include "linker/elf_writer.h"
#include "linker/macho_writer.h"
#include "linker/native_linker.h"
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

TEST(UniversalWasmWriterTest, RejectsMalformedWasmSections) {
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

TEST(UniversalWasmWriterTest, RejectsForeignArchitecture) {
  const Target Foreign =
      nativeTarget() == Target::X86_64 ? Target::AArch64 : Target::X86_64;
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

TEST(UniversalWasmWriterTest, RejectsMultipleEHFrameSections) {
  LinkGraph Graph(nativeTarget(), Endianness::Little);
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

TEST(UniversalWasmWriterTest, RejectsInvalidGraphs) {
  if (nativeTarget() != Target::X86_64) {
    GTEST_SKIP() << "X86_64 is not the native target";
  }
  const auto AddCode = [](LinkGraph &Graph) -> LinkExpect<void> {
    EXPECTED_TRY(Graph.addSymbol(Symbol{"f0", 0, 0, 1, true}));
    return {};
  };
  const auto AddRebase = [](LinkGraph &Graph) -> LinkExpect<void> {
    EXPECTED_TRY(const auto Pointer,
                 Graph.addSection(Section{".ptr", SectionKind::Data, 8, 8,
                                          Graph.sections()[1].Address + 0x100,
                                          0, std::vector<WasmEdge::Byte>(8)}));
    return Graph.addRebase(Rebase{Pointer, 0, 0, 0, 8, Graph.format()});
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
         EXPECTED_TRY(Graph.addSection(
             Section{".data.next", SectionKind::Data, 1, 2, 0x201, 0, {0, 0}}));
         return {};
       },
       "universal writer: section overlaps the previous output section"},
      {ObjectFormat::ELF, 0,
       [](LinkGraph &Graph) -> LinkExpect<void> {
         EXPECTED_TRY(Graph.addSection(
             Section{".text.next", SectionKind::Text, 1, 2, 0x201, 0, {0, 0}}));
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
    auto Result = UniversalWasmWriter::write(Graph, UniversalEmptyWasm, Output);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message, Test.Message);
    EXPECT_TRUE(Bytes.empty());
  }

  auto OversizedGraph = makeUniversalGraph(ObjectFormat::ELF, 0);
  ASSERT_TRUE(OversizedGraph) << OversizedGraph.error().Message;
  auto &Oversized = *OversizedGraph;
  ASSERT_TRUE(AddCode(Oversized));
  ASSERT_TRUE(applyRelocations(Oversized));
  const_cast<Section &>(Oversized.sections()[1]).Content.push_back(0);
  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  auto Result =
      UniversalWasmWriter::write(Oversized, UniversalEmptyWasm, Output);
  ASSERT_FALSE(Result);
  EXPECT_EQ(Result.error().Message,
            "universal writer: section content exceeds its virtual size");
  EXPECT_TRUE(Bytes.empty());
}

TEST(UniversalWasmWriterTest, RejectsIncompleteSemanticTables) {
  if (nativeTarget() != Target::X86_64) {
    GTEST_SKIP() << "X86_64 is not the native target";
  }
  for (const auto &[Names, Message] :
       std::array<std::pair<std::vector<std::string_view>, std::string_view>,
                  3>{{
           {{"intrinsics", "f0"},
            "invalid semantic symbol tables version=false intrinsics=true"},
           {{"version", "f0"},
            "invalid semantic symbol tables version=true intrinsics=false"},
           {{"version", "intrinsics", "t1", "f0"}, "missing type table entry"},
       }}) {
    LinkGraph Graph(Target::X86_64, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("semantic.o"));
    ASSERT_TRUE(
        Graph.addSection(Section{".text", SectionKind::Text, 1, 1, 0, 0, {0}}));
    for (const auto Name : Names)
      ASSERT_TRUE(Graph.addSymbol(Symbol{std::string(Name), 0, 0, 1, true}));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    auto Result = UniversalWasmWriter::write(Graph, UniversalEmptyWasm, Output);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message,
              "universal writer: " + std::string(Message));
    EXPECT_TRUE(Bytes.empty());
  }
}

TEST(UniversalWasmWriterTest, BuildsDenseTablesFromSemanticAddresses) {
  const std::array<SemanticAddress, 6> Symbols{{{"f4", 0x40},
                                                {"t1", 0x11},
                                                {"version", 0x1},
                                                {"f3", 0x30},
                                                {"helper", 0x99},
                                                {"t0", 0x10}}};
  auto Missing = UniversalWasmWriter::tables(Symbols);
  ASSERT_FALSE(Missing);
  EXPECT_EQ(Missing.error().Message,
            "universal writer: invalid semantic symbol tables version=true "
            "intrinsics=false");

  std::vector<SemanticAddress> Complete(Symbols.begin(), Symbols.end());
  Complete.push_back({"intrinsics", 0x2});
  auto Tables = UniversalWasmWriter::tables(Complete);
  ASSERT_TRUE(Tables) << Tables.error().Message;
  EXPECT_EQ(Tables->Version, 0x1U);
  EXPECT_EQ(Tables->Intrinsics, 0x2U);
  EXPECT_EQ(Tables->Types, (std::vector<uint64_t>{0x10, 0x11}));
  EXPECT_EQ(Tables->Codes, (std::vector<uint64_t>{0x30, 0x40}));

  const std::array<std::pair<SemanticAddress, std::string_view>, 4> Malformed{{
      {{"f4", 0x41}, "duplicate code index"},
      {{"t0", 0x12}, "duplicate type index"},
      {{"f6", 0x60}, "missing code table entry"},
      {{"f4294967296", 0x60}, "code index out of range"},
  }};
  for (const auto &[Extra, Message] : Malformed) {
    SCOPED_TRACE(Message);
    auto Invalid = Complete;
    Invalid.push_back(Extra);
    auto Result = UniversalWasmWriter::tables(Invalid);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message,
              "universal writer: " + std::string(Message));
  }
}

TEST(UniversalWasmWriterTest, ForwardsPEUnwindDiagnostics) {
  if (nativeTarget() != Target::X86_64) {
    GTEST_SKIP() << "X86_64 is not the native target";
  }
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

TEST(UniversalWasmWriterTest, KeepsEmptyCOFFPDataAndSkipsCompactUnwind) {
  if (nativeTarget() != Target::X86_64) {
    GTEST_SKIP() << "X86_64 is not the native target";
  }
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
  Offset += 2;
  for (size_t I = 0; I < 3; ++I)
    readULEB(Bytes, Offset, End);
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

TEST(UniversalWasmWriterTest, WritesCodeTableStartingAfterZero) {
  if (nativeTarget() != Target::X86_64) {
    GTEST_SKIP() << "X86_64 is not the native target";
  }
  auto Initial = makeUniversalGraph(ObjectFormat::ELF, 0);
  ASSERT_TRUE(Initial) << Initial.error().Message;
  auto &Graph = *Initial;
  for (const auto *Name : {"f2", "f3", "t", "fx", "f1x"})
    ASSERT_TRUE(Graph.addSymbol(Symbol{Name, 0, 0, 1, true}));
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
  Offset += 2;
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
  EXPECT_EQ(Result.error().Message, "universal writer: failed to write output");
  EXPECT_EQ(Result.error().Kind, DiagnosticKind::IO);
  EXPECT_TRUE(Closed.empty());
}

TEST(UniversalWasmWriterTest, KeepsDataSectionsApartAcrossOtherSections) {
  if (nativeTarget() != Target::X86_64) {
    GTEST_SKIP() << "X86_64 is not the native target";
  }
  LinkGraph Graph(Target::X86_64, Endianness::Little);
  ASSERT_TRUE(Graph.beginInput("gaps.o"));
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

} // namespace
