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

LinkGraph makePEGraph(Target Architecture) {
  LinkGraph Graph(Architecture, Endianness::Little, ObjectFormat::COFF);
  EXPECT_TRUE(Graph.beginInput("writer.obj"));
  auto Text = Graph.addSection(
      Section{".text$f", SectionKind::Text, 16, 4, 0, 0,
              Architecture == Target::X86_64
                  ? std::vector<WasmEdge::Byte>{0xC3, 0, 0, 0}
                  : std::vector<WasmEdge::Byte>{0xC0, 0x03, 0x5F, 0xD6}});
  auto RData = Graph.addSection(
      Section{".rdata", SectionKind::ReadOnly, 8, 4, 0, 0, {1, 2, 3, 4}});
  auto Data = Graph.addSection(Section{".data", SectionKind::Data, 8, 8, 0, 0,
                                       std::vector<WasmEdge::Byte>(8)});
  auto BSS = Graph.addSection(Section{".bss", SectionKind::BSS, 8, 16});
  const size_t PDataSize = Architecture == Target::X86_64 ? 12 : 8;
  auto PData = Graph.addSection(
      Section{".pdata", SectionKind::Unwind, 4, PDataSize, 0, 0,
              std::vector<WasmEdge::Byte>(PDataSize), SectionPurpose::PData});
  std::vector<WasmEdge::Byte> XDataContent(16);
  if (Architecture == Target::X86_64) {
    XDataContent[0] = 1;
  } else {
    writeInteger(XDataContent, 0, 1 | (UINT32_C(1) << 27), 4,
                 Endianness::Little);
    writeInteger(XDataContent, 4, UINT32_C(0xE3E3E3E4), 4, Endianness::Little);
  }
  auto XData = Graph.addSection(
      Section{".xdata", SectionKind::Unwind, 4, XDataContent.size(), 0, 0,
              std::move(XDataContent), SectionPurpose::XData});
  EXPECT_TRUE(Text && RData && Data && BSS && PData && XData);
  EXPECT_TRUE(
      Graph.addSymbol(Symbol{"z_impl", *Text, 0, 4, true, "alias", true}));
  EXPECT_TRUE(
      Graph.addSymbol(Symbol{"alpha", *Text, 0, 4, true, std::nullopt, true}));
  EXPECT_TRUE(Graph.addRebase(
      Rebase{*Data, 0,
             Architecture == Target::X86_64
                 ? static_cast<uint32_t>(llvm::COFF::IMAGE_REL_AMD64_ADDR64)
                 : static_cast<uint32_t>(llvm::COFF::IMAGE_REL_ARM64_ADDR64),
             0, 8, ObjectFormat::COFF}));
  return Graph;
}

class PEArchitectureTest
    : public testing::Test,
      public testing::WithParamInterface<ArchitectureCase> {};

TEST_P(PEArchitectureTest, WritesDeterministicPE32PlusDLLs) {
  constexpr uint64_t ImageBase = UINT64_C(0x180000000);
  const auto Architecture = GetParam().Architecture;
  auto Graph = makePEGraph(Architecture);
  ASSERT_TRUE(PEWriter::layout(Graph));
  Graph = rebuildWithSectionContent(Graph, 2, [&](auto &Data) {
    for (uint8_t I = 0; I < 8; ++I)
      Data[I] =
          static_cast<WasmEdge::Byte>(Graph.sections()[0].Address >> (I * 8));
  });
  Graph = rebuildWithSectionContent(Graph, 4, [&](auto &PData) {
    auto WritePData = [&](size_t Offset, uint64_t Value) {
      for (uint8_t I = 0; I < 4; ++I)
        PData[Offset + I] = static_cast<WasmEdge::Byte>(Value >> (I * 8));
    };
    WritePData(0, Graph.sections()[0].Address - ImageBase);
    WritePData(4,
               (Architecture == Target::X86_64 ? Graph.sections()[0].Address + 4
                                               : Graph.sections()[5].Address) -
                   ImageBase);
    if (Architecture == Target::X86_64)
      WritePData(8, Graph.sections()[5].Address - ImageBase);
  });
  ASSERT_TRUE(applyRelocations(Graph));

  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  ASSERT_TRUE(PEWriter::write(Graph, "writer.dll", Output));
  std::vector<WasmEdge::Byte> Again;
  Writer Second(Again);
  ASSERT_TRUE(PEWriter::write(Graph, "writer.dll", Second));
  EXPECT_EQ(Bytes, Again);
  ASSERT_GE(Bytes.size(), 512U);
  EXPECT_EQ(Bytes[0], 'M');
  EXPECT_EQ(Bytes[1], 'Z');
  const uint32_t PEOffset =
      static_cast<uint32_t>(readInteger(Bytes, 0x3C, 4, Endianness::Little));
  EXPECT_GE(PEOffset, 0x40U);
  EXPECT_EQ(readInteger(Bytes, 0x02, 2, Endianness::Little), PEOffset);
  EXPECT_EQ(readInteger(Bytes, 0x04, 2, Endianness::Little), 1U);
  EXPECT_EQ(readInteger(Bytes, 0x08, 2, Endianness::Little), 4U);
  EXPECT_EQ(readInteger(Bytes, 0x18, 2, Endianness::Little), 0x40U);
  const std::string_view Message = "This program cannot be run in DOS mode.$";
  EXPECT_EQ(
      std::string_view(reinterpret_cast<const char *>(Bytes.data()) + 0x4E,
                       Message.size()),
      Message);
  EXPECT_EQ(readInteger(Bytes, PEOffset, 4, Endianness::Little),
            UINT32_C(0x00004550));
  const size_t COFF = PEOffset + 4;
  EXPECT_EQ(readInteger(Bytes, COFF, 2, Endianness::Little),
            Architecture == Target::X86_64
                ? llvm::COFF::IMAGE_FILE_MACHINE_AMD64
                : llvm::COFF::IMAGE_FILE_MACHINE_ARM64);
  EXPECT_EQ(readInteger(Bytes, COFF + 16, 2, Endianness::Little), 240U);
  const uint16_t Characteristics = static_cast<uint16_t>(
      readInteger(Bytes, COFF + 18, 2, Endianness::Little));
  EXPECT_EQ(Characteristics & (llvm::COFF::IMAGE_FILE_DLL |
                               llvm::COFF::IMAGE_FILE_EXECUTABLE_IMAGE |
                               llvm::COFF::IMAGE_FILE_LARGE_ADDRESS_AWARE),
            llvm::COFF::IMAGE_FILE_DLL |
                llvm::COFF::IMAGE_FILE_EXECUTABLE_IMAGE |
                llvm::COFF::IMAGE_FILE_LARGE_ADDRESS_AWARE);
  const size_t Optional = COFF + 20;
  EXPECT_EQ(readInteger(Bytes, Optional, 2, Endianness::Little), 0x20BU);
  EXPECT_NE(readInteger(Bytes, Optional + 4, 4, Endianness::Little), 0U);
  EXPECT_NE(readInteger(Bytes, Optional + 8, 4, Endianness::Little), 0U);
  EXPECT_EQ(readInteger(Bytes, Optional + 12, 4, Endianness::Little), 16U);
  EXPECT_EQ(readInteger(Bytes, Optional + 16, 4, Endianness::Little), 0U);
  EXPECT_EQ(readInteger(Bytes, Optional + 20, 4, Endianness::Little),
            Graph.sections()[0].Address - ImageBase);
  EXPECT_EQ(readInteger(Bytes, Optional + 24, 8, Endianness::Little),
            ImageBase);
  EXPECT_EQ(readInteger(Bytes, Optional + 32, 4, Endianness::Little), 4096U);
  EXPECT_EQ(readInteger(Bytes, Optional + 36, 4, Endianness::Little), 512U);
  EXPECT_EQ(readInteger(Bytes, Optional + 64, 4, Endianness::Little), 0U);
  EXPECT_EQ(readInteger(Bytes, Optional + 56, 4, Endianness::Little) % 4096,
            0U);
  EXPECT_EQ(readInteger(Bytes, Optional + 60, 4, Endianness::Little) % 512, 0U);
  EXPECT_EQ(readInteger(Bytes, Optional + 68, 2, Endianness::Little),
            llvm::COFF::IMAGE_SUBSYSTEM_WINDOWS_CUI);
  const uint16_t DLLCharacteristics = static_cast<uint16_t>(
      readInteger(Bytes, Optional + 70, 2, Endianness::Little));
  EXPECT_EQ(DLLCharacteristics &
                (llvm::COFF::IMAGE_DLL_CHARACTERISTICS_DYNAMIC_BASE |
                 llvm::COFF::IMAGE_DLL_CHARACTERISTICS_NX_COMPAT |
                 llvm::COFF::IMAGE_DLL_CHARACTERISTICS_HIGH_ENTROPY_VA),
            llvm::COFF::IMAGE_DLL_CHARACTERISTICS_DYNAMIC_BASE |
                llvm::COFF::IMAGE_DLL_CHARACTERISTICS_NX_COMPAT |
                llvm::COFF::IMAGE_DLL_CHARACTERISTICS_HIGH_ENTROPY_VA);
  EXPECT_EQ(readInteger(Bytes, Optional + 108, 4, Endianness::Little), 16U);

  auto Object =
      llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
          llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                          Bytes.size()),
          "writer.dll"));
  ASSERT_TRUE(static_cast<bool>(Object)) << llvm::toString(Object.takeError());
  const auto *PE = llvm::dyn_cast<llvm::object::COFFObjectFile>(&**Object);
  ASSERT_NE(PE, nullptr);
  std::map<std::string, uint32_t> Exports;
  for (const auto &Export : PE->export_directories()) {
    llvm::StringRef Name;
    llvm::StringRef DLL;
    uint32_t RVA = 0;
    uint32_t Base = 0;
    uint32_t Ordinal = 0;
    bool Forwarder = true;
    ASSERT_FALSE(Export.getSymbolName(Name));
    ASSERT_FALSE(Export.getDllName(DLL));
    ASSERT_FALSE(Export.getExportRVA(RVA));
    ASSERT_FALSE(Export.getOrdinalBase(Base));
    ASSERT_FALSE(Export.getOrdinal(Ordinal));
    ASSERT_FALSE(Export.isForwarder(Forwarder));
    EXPECT_EQ(DLL, "writer.dll");
    EXPECT_EQ(Base, 1U);
    EXPECT_FALSE(Forwarder);
    Exports.emplace(Name.str(), RVA);
  }
  EXPECT_EQ(Exports,
            (std::map<std::string, uint32_t>{
                {"alias", static_cast<uint32_t>(Graph.sections()[0].Address -
                                                ImageBase)},
                {"alpha", static_cast<uint32_t>(Graph.sections()[0].Address -
                                                ImageBase)}}));
  std::map<std::string, uint32_t> Sections;
  for (const auto &Section : PE->sections()) {
    auto Name = sectionName(Section);
    ASSERT_TRUE(static_cast<bool>(Name));
    const auto *Header = PE->getCOFFSection(Section);
    Sections.emplace(Name->str(), Header->Characteristics);
    EXPECT_FALSE(
        (Header->Characteristics & llvm::COFF::IMAGE_SCN_MEM_WRITE) != 0 &&
        (Header->Characteristics & llvm::COFF::IMAGE_SCN_MEM_EXECUTE) != 0);
  }
  EXPECT_EQ(Sections[".text"], llvm::COFF::IMAGE_SCN_CNT_CODE |
                                   llvm::COFF::IMAGE_SCN_MEM_EXECUTE |
                                   llvm::COFF::IMAGE_SCN_MEM_READ);
  EXPECT_NE(Sections[".data"] & llvm::COFF::IMAGE_SCN_MEM_WRITE, 0U);
  EXPECT_NE(Sections[".bss"] & llvm::COFF::IMAGE_SCN_CNT_UNINITIALIZED_DATA,
            0U);
  for (const char *Name : {".rdata", ".pdata", ".xdata", ".edata", ".reloc"})
    EXPECT_NE(Sections.count(Name), 0U) << Name;
  EXPECT_EQ(Sections[".edata"], llvm::COFF::IMAGE_SCN_CNT_INITIALIZED_DATA |
                                    llvm::COFF::IMAGE_SCN_MEM_READ);
  EXPECT_EQ(Sections[".reloc"], llvm::COFF::IMAGE_SCN_CNT_INITIALIZED_DATA |
                                    llvm::COFF::IMAGE_SCN_MEM_READ |
                                    llvm::COFF::IMAGE_SCN_MEM_DISCARDABLE);

  const std::array<size_t, 8> EmptyDirectories{1, 6, 9, 10, 11, 12, 13, 14};
  for (const size_t Index : EmptyDirectories) {
    const size_t Directory = Optional + 112 + Index * 8;
    EXPECT_EQ(readInteger(Bytes, Directory, 8, Endianness::Little), 0U)
        << Index;
  }
  const size_t ExportDirectory = Optional + 112;
  const size_t ExceptionDirectory = Optional + 112 + 3 * 8;
  const size_t RelocDirectory = Optional + 112 + 5 * 8;
  EXPECT_NE(readInteger(Bytes, ExportDirectory, 4, Endianness::Little), 0U);
  EXPECT_NE(readInteger(Bytes, RelocDirectory, 4, Endianness::Little), 0U);
  EXPECT_EQ(readInteger(Bytes, ExceptionDirectory + 4, 4, Endianness::Little),
            Architecture == Target::X86_64 ? 12U : 8U);
  llvm::object::SectionRef RelocStorage;
  const auto *RelocSection = findSection(*PE, ".reloc", RelocStorage);
  ASSERT_NE(RelocSection, nullptr);
  auto RelocContent = RelocSection->getContents();
  ASSERT_TRUE(static_cast<bool>(RelocContent));
  const std::vector<WasmEdge::Byte> RelocBytes(RelocContent->bytes_begin(),
                                               RelocContent->bytes_end());
  ASSERT_GE(RelocBytes.size(), 12U);
  const uint32_t DataRVA =
      static_cast<uint32_t>(Graph.sections()[2].Address - ImageBase);
  EXPECT_EQ(readInteger(RelocBytes, 0, 4, Endianness::Little),
            DataRVA & ~UINT32_C(0xFFF));
  EXPECT_EQ(readInteger(RelocBytes, 4, 4, Endianness::Little), 12U);
  EXPECT_EQ(readInteger(RelocBytes, 8, 2, Endianness::Little),
            (llvm::COFF::IMAGE_REL_BASED_DIR64 << 12) | (DataRVA & 0xFFF));
  EXPECT_EQ(readInteger(RelocBytes, 10, 2, Endianness::Little), 0U);
}

TEST(PEWriterTest, OmitsRelocationsWhenImageHasNoRebases) {
  LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::COFF);
  ASSERT_TRUE(Graph.beginInput("writer.obj"));
  auto Text = Graph.addSection(
      Section{".text", SectionKind::Text, 16, 1, 0, 0, {0xC3}});
  ASSERT_TRUE(Text);
  ASSERT_TRUE(
      Graph.addSymbol(Symbol{"f0", *Text, 0, 1, true, std::nullopt, true}));
  ASSERT_TRUE(PEWriter::layout(Graph));
  ASSERT_TRUE(applyRelocations(Graph));
  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  ASSERT_TRUE(PEWriter::write(Graph, "writer.dll", Output));

  auto Object =
      llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
          llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                          Bytes.size()),
          "writer.dll"));
  ASSERT_TRUE(static_cast<bool>(Object));
  const auto *PE = llvm::dyn_cast<llvm::object::COFFObjectFile>(&**Object);
  ASSERT_NE(PE, nullptr);
  llvm::object::SectionRef Storage;
  EXPECT_EQ(findSection(*PE, ".reloc", Storage), nullptr);
  const auto *Header = pe32PlusHeader(*PE);
  ASSERT_NE(Header, nullptr);
  const auto *COFFHeader = coffHeader(*PE);
  ASSERT_NE(COFFHeader, nullptr);
  EXPECT_EQ(
      COFFHeader->Characteristics & llvm::COFF::IMAGE_FILE_RELOCS_STRIPPED, 0U);
  const size_t Optional = readInteger(Bytes, 0x3C, 4, Endianness::Little) + 24;
  EXPECT_EQ(readInteger(Bytes, Optional + 112 + 5 * 8, 8, Endianness::Little),
            0U);
  EXPECT_EQ(Header->DLLCharacteristics &
                (llvm::COFF::IMAGE_DLL_CHARACTERISTICS_DYNAMIC_BASE |
                 llvm::COFF::IMAGE_DLL_CHARACTERISTICS_HIGH_ENTROPY_VA),
            llvm::COFF::IMAGE_DLL_CHARACTERISTICS_DYNAMIC_BASE |
                llvm::COFF::IMAGE_DLL_CHARACTERISTICS_HIGH_ENTROPY_VA);
}

TEST(PEWriterTest, WritesBSSOnlyImages) {
  LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::COFF);
  ASSERT_TRUE(Graph.beginInput("bss.obj"));
  auto BSS = Graph.addSection(Section{".bss", SectionKind::BSS, 16, 64});
  ASSERT_TRUE(BSS);
  ASSERT_TRUE(
      Graph.addSymbol(Symbol{"zeros", *BSS, 0, 64, true, std::nullopt, true}));
  ASSERT_TRUE(PEWriter::layout(Graph));
  ASSERT_TRUE(applyRelocations(Graph));
  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  ASSERT_TRUE(PEWriter::write(Graph, "bss.dll", Output));

  auto Object =
      llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
          llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                          Bytes.size()),
          "bss.dll"));
  ASSERT_TRUE(static_cast<bool>(Object));
  const auto *PE = llvm::dyn_cast<llvm::object::COFFObjectFile>(&**Object);
  ASSERT_NE(PE, nullptr);
  llvm::object::SectionRef Storage;
  const auto *BSSSection = findSection(*PE, ".bss", Storage);
  ASSERT_NE(BSSSection, nullptr);
  const auto *Raw = PE->getCOFFSection(*BSSSection);
  EXPECT_EQ(Raw->SizeOfRawData, 0U);
  EXPECT_EQ(Raw->PointerToRawData, 0U);
  EXPECT_GE(Raw->VirtualSize, 64U);
  const auto *Header = pe32PlusHeader(*PE);
  ASSERT_NE(Header, nullptr);
  EXPECT_EQ(Header->SizeOfHeaders % 512, 0U);
  EXPECT_NE(findSection(*PE, ".edata", Storage), nullptr);
  EXPECT_GE(Storage.getAddress(), Header->ImageBase + Header->SizeOfHeaders);
}

TEST(PEWriterTest, RejectsInvalidRebasesAndOverflowAtomically) {
  auto Graph = makePEGraph(Target::X86_64);
  ASSERT_TRUE(PEWriter::layout(Graph));
  ASSERT_TRUE(applyRelocations(Graph));
  auto &RebaseValue = const_cast<std::vector<Rebase> &>(Graph.rebases())[0];
  RebaseValue.Width = 4;
  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  EXPECT_FALSE(PEWriter::write(Graph, "invalid.dll", Output));
  EXPECT_TRUE(Bytes.empty());

  LinkGraph Overflow(Target::X86_64, Endianness::Little, ObjectFormat::COFF);
  ASSERT_TRUE(Overflow.beginInput("overflow.obj"));
  ASSERT_TRUE(Overflow.addSection(
      Section{".text", SectionKind::Text, 1, UINT64_C(1) << 32, 0, 0, {0}}));
  EXPECT_FALSE(PEWriter::layout(Overflow));
  EXPECT_EQ(Overflow.sections()[0].Address, 0U);
  EXPECT_EQ(Overflow.sections()[0].FileOffset, 0U);
}

TEST(PEWriterTest, HonorsInputAlignmentAboveSectionAlignment) {
  LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::COFF);
  ASSERT_TRUE(Graph.beginInput("aligned.obj"));
  ASSERT_TRUE(Graph.addSection(
      Section{".text$a", SectionKind::Text, 16, 1, 0, 0, {0xC3}}));
  ASSERT_TRUE(Graph.addSection(
      Section{".text$b", SectionKind::Text, 8192, 1, 0, 0, {0xC3}}));
  ASSERT_TRUE(Graph.addSection(Section{".data", SectionKind::Data, 16384, 8, 0,
                                       0, std::vector<WasmEdge::Byte>(8)}));
  ASSERT_TRUE(PEWriter::layout(Graph));
  EXPECT_EQ(Graph.sections()[1].Address % 8192, 0U);
  EXPECT_EQ(Graph.sections()[2].Address % 16384, 0U);
  ASSERT_TRUE(applyRelocations(Graph));
  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  ASSERT_TRUE(PEWriter::write(Graph, "aligned.dll", Output));
  auto Object =
      llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
          llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                          Bytes.size()),
          "aligned.dll"));
  ASSERT_TRUE(static_cast<bool>(Object)) << llvm::toString(Object.takeError());
  const auto *COFF = llvm::dyn_cast<llvm::object::COFFObjectFile>(&**Object);
  ASSERT_NE(COFF, nullptr);
  uint64_t Expected = 4096;
  ASSERT_NE(pe32PlusHeader(*COFF), nullptr);
  uint64_t RawEnd = pe32PlusHeader(*COFF)->SizeOfHeaders;
  size_t Count = 0;
  for (const auto &Section : COFF->sections()) {
    const auto *Header = COFF->getCOFFSection(Section);
    EXPECT_EQ(Header->VirtualAddress, Expected);
    Expected =
        (Header->VirtualAddress + Header->VirtualSize + 4095) & ~UINT64_C(4095);
    if (Header->SizeOfRawData != 0) {
      EXPECT_EQ(Header->PointerToRawData, (RawEnd + 511) & ~UINT64_C(511));
      RawEnd = Header->PointerToRawData + Header->SizeOfRawData;
    }
    ++Count;
  }
  EXPECT_GE(Count, 2U);
  EXPECT_EQ(RawEnd, Bytes.size());
}

TEST(PEWriterTest, RejectsInputAlignmentAboveImageBaseAlignment) {
  LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::COFF);
  ASSERT_TRUE(Graph.beginInput("over-aligned.obj"));
  ASSERT_TRUE(Graph.addSection(
      Section{".text", SectionKind::Text, 131072, 1, 0, 0, {0xC3}}));
  auto Result = PEWriter::layout(Graph);
  ASSERT_FALSE(Result);
  EXPECT_EQ(Result.error().Message, "PE section alignment exceeds 64 KiB");
}

namespace {
void expectSortedRuntimeFunctions(Target Architecture,
                                  uint64_t PDataAlignment) {
  SCOPED_TRACE(PDataAlignment);
  constexpr uint64_t ImageBase = UINT64_C(0x180000000);
  LinkGraph Graph(Architecture, Endianness::Little, ObjectFormat::COFF);
  ASSERT_TRUE(Graph.beginInput("unwind.obj"));
  auto Text = Graph.addSection(
      Section{".text", SectionKind::Text, 4, 64, 0, 0,
              std::vector<WasmEdge::Byte>(64, Architecture == Target::X86_64
                                                  ? WasmEdge::Byte{0x90}
                                                  : WasmEdge::Byte{0})});
  auto XData = Graph.addSection(Section{".xdata", SectionKind::Unwind, 4, 8, 0,
                                        0, std::vector<WasmEdge::Byte>(8),
                                        SectionPurpose::XData});
  const size_t EntrySize = Architecture == Target::X86_64 ? 12 : 8;
  auto PDataA = Graph.addSection(
      Section{".pdata$a", SectionKind::Unwind, PDataAlignment, EntrySize, 0, 0,
              std::vector<WasmEdge::Byte>(EntrySize), SectionPurpose::PData});
  auto PDataB = Graph.addSection(
      Section{".pdata$b", SectionKind::Unwind, 16, EntrySize, 0, 0,
              std::vector<WasmEdge::Byte>(EntrySize), SectionPurpose::PData});
  ASSERT_TRUE(Text && XData && PDataA && PDataB);
  ASSERT_TRUE(PEWriter::layout(Graph));
  auto Write32 = [&](SectionId Section, size_t Offset, uint32_t Value) {
    std::array<WasmEdge::Byte, 4> Content{};
    for (uint8_t I = 0; I < 4; ++I)
      Content[I] = static_cast<WasmEdge::Byte>(Value >> (I * 8));
    Graph = rebuildWithSectionContent(Graph, Section, [&](auto &Data) {
      std::copy(Content.begin(), Content.end(),
                Data.begin() + static_cast<std::ptrdiff_t>(Offset));
    });
  };
  const uint32_t TextRVA =
      static_cast<uint32_t>(Graph.sections()[*Text].Address - ImageBase);
  const uint32_t XDataRVA =
      static_cast<uint32_t>(Graph.sections()[*XData].Address - ImageBase);
  if (Architecture == Target::X86_64) {
    Write32(*XData, 0, 1);
    Write32(*XData, 4, 1);
    Write32(*PDataA, 0, TextRVA + 32);
    Write32(*PDataA, 4, TextRVA + 48);
    Write32(*PDataA, 8, XDataRVA + 4);
    Write32(*PDataB, 0, TextRVA);
    Write32(*PDataB, 4, TextRVA + 16);
    Write32(*PDataB, 8, XDataRVA);
  } else {
    Write32(*XData, 0, 4 | (UINT32_C(1) << 27));
    Write32(*XData, 4, UINT32_C(0xE3E3E3E4));
    Write32(*PDataA, 0, TextRVA + 32);
    Write32(*PDataA, 4, (4U << 2) | 1U);
    Write32(*PDataB, 0, TextRVA);
    Write32(*PDataB, 4, XDataRVA);
  }
  ASSERT_TRUE(applyRelocations(Graph));
  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  ASSERT_TRUE(PEWriter::write(Graph, "sorted.dll", Output));
  auto Object =
      llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
          llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                          Bytes.size()),
          "sorted.dll"));
  ASSERT_TRUE(static_cast<bool>(Object));
  llvm::object::SectionRef Storage;
  const auto *PData = findSection(**Object, ".pdata", Storage);
  ASSERT_NE(PData, nullptr);
  const uint32_t PEOffset =
      static_cast<uint32_t>(readInteger(Bytes, 0x3C, 4, Endianness::Little));
  const size_t ExceptionDirectory = PEOffset + 24 + 112 + 3 * 8;
  const uint64_t TableRVA = std::min(Graph.sections()[*PDataA].Address,
                                     Graph.sections()[*PDataB].Address) -
                            ImageBase;
  EXPECT_EQ(TableRVA % PDataAlignment, 0U);
  EXPECT_EQ(readInteger(Bytes, ExceptionDirectory, 4, Endianness::Little),
            TableRVA);
  EXPECT_EQ(readInteger(Bytes, ExceptionDirectory + 4, 4, Endianness::Little),
            EntrySize * 2);
  auto Content = PData->getContents();
  ASSERT_TRUE(static_cast<bool>(Content));
  std::vector<WasmEdge::Byte> PDataBytes(Content->bytes_begin(),
                                         Content->bytes_end());
  ASSERT_GE(TableRVA, PData->getAddress() - ImageBase);
  const size_t Table =
      static_cast<size_t>(TableRVA - (PData->getAddress() - ImageBase));
  ASSERT_LE(Table + EntrySize * 2, PDataBytes.size());
  EXPECT_EQ(readInteger(PDataBytes, Table, 4, Endianness::Little), TextRVA);
  EXPECT_EQ(readInteger(PDataBytes, Table + EntrySize, 4, Endianness::Little),
            TextRVA + 32);
}
} // namespace

TEST_P(PEArchitectureTest, SortsRuntimeFunctionTables) {
  expectSortedRuntimeFunctions(GetParam().Architecture, 4);
  expectSortedRuntimeFunctions(GetParam().Architecture, 65536);
}

TEST(PEWriterTest, PadsOverAlignedZeroFillSections) {
  LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::COFF);
  ASSERT_TRUE(Graph.beginInput("over-aligned-bss.obj"));
  ASSERT_TRUE(Graph.addSection(
      Section{".text", SectionKind::Text, 16, 1, 0, 0, {0xC3}}));
  ASSERT_TRUE(Graph.addSection(Section{".bss", SectionKind::BSS, 65536, 64}));
  ASSERT_TRUE(PEWriter::layout(Graph));
  EXPECT_EQ(Graph.sections()[1].Address % 65536, 0U);
  ASSERT_TRUE(applyRelocations(Graph));
  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  auto Written = PEWriter::write(Graph, "over-aligned-bss.dll", Output);
  ASSERT_TRUE(Written) << Written.error().Message;
  auto Object =
      llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
          llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                          Bytes.size()),
          "over-aligned-bss.dll"));
  ASSERT_TRUE(static_cast<bool>(Object)) << llvm::toString(Object.takeError());
  const auto *COFF = llvm::dyn_cast<llvm::object::COFFObjectFile>(&**Object);
  ASSERT_NE(COFF, nullptr);
  uint64_t Expected = 4096;
  bool FoundBSS = false;
  for (const auto &Section : COFF->sections()) {
    const auto *Header = COFF->getCOFFSection(Section);
    EXPECT_EQ(Header->VirtualAddress, Expected);
    Expected =
        (Header->VirtualAddress + Header->VirtualSize + 4095) & ~UINT64_C(4095);
    if (llvm::StringRef(Header->Name, 4) == ".bss") {
      FoundBSS = true;
      EXPECT_EQ(Header->SizeOfRawData, 0U);
      EXPECT_GE(Header->VirtualAddress + Header->VirtualSize,
                Graph.sections()[1].Address - UINT64_C(0x180000000) + 64);
    }
  }
  EXPECT_TRUE(FoundBSS);
}

TEST(PEWriterTest, LimitsImageSizeToTwoGiB) {
  constexpr uint64_t ImageBase = UINT64_C(0x180000000);
  constexpr uint64_t ImageLimit = UINT64_C(0x80000000);
  auto MakeGraph = [](uint64_t BSSSize) {
    LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::COFF);
    EXPECT_TRUE(Graph.beginInput("large-bss.obj"));
    EXPECT_TRUE(Graph.addSection(
        Section{".text", SectionKind::Text, 16, 1, 0, 0, {0xC3}}));
    EXPECT_TRUE(
        Graph.addSection(Section{".bss", SectionKind::BSS, 4096, BSSSize}));
    return Graph;
  };
  auto Probe = MakeGraph(4096);
  ASSERT_TRUE(PEWriter::layout(Probe));
  const uint64_t BSSRVA = Probe.sections()[1].Address - ImageBase;

  auto TooLarge = MakeGraph(ImageLimit - BSSRVA + 1);
  EXPECT_FALSE(PEWriter::layout(TooLarge));

  auto NoRoomForExports = MakeGraph(ImageLimit - BSSRVA);
  ASSERT_TRUE(PEWriter::layout(NoRoomForExports));
  ASSERT_TRUE(applyRelocations(NoRoomForExports));
  std::vector<WasmEdge::Byte> Rejected;
  Writer RejectedOutput(Rejected);
  EXPECT_FALSE(
      PEWriter::write(NoRoomForExports, "large-bss.dll", RejectedOutput));

  auto Fits = MakeGraph(ImageLimit - BSSRVA - 4096);
  ASSERT_TRUE(PEWriter::layout(Fits));
  ASSERT_TRUE(applyRelocations(Fits));
  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  auto Written = PEWriter::write(Fits, "large-bss.dll", Output);
  ASSERT_TRUE(Written) << Written.error().Message;
  auto Object =
      llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
          llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                          Bytes.size()),
          "large-bss.dll"));
  ASSERT_TRUE(static_cast<bool>(Object)) << llvm::toString(Object.takeError());
  const auto *COFF = llvm::dyn_cast<llvm::object::COFFObjectFile>(&**Object);
  ASSERT_NE(COFF, nullptr);
  ASSERT_NE(pe32PlusHeader(*COFF), nullptr);
  EXPECT_EQ(pe32PlusHeader(*COFF)->SizeOfImage, ImageLimit);
}

TEST(PEWriterTest, RejectsSymbolsReferencingSortedRuntimeFunctions) {
  auto Graph = makePEGraph(Target::X86_64);
  ASSERT_TRUE(
      Graph.addSymbol(Symbol{"bad_pdata", 4, 0, 12, true, std::nullopt, true}));
  ASSERT_TRUE(PEWriter::layout(Graph));
  constexpr uint64_t ImageBase = UINT64_C(0x180000000);
  const uint32_t TextRVA =
      static_cast<uint32_t>(Graph.sections()[0].Address - ImageBase);
  const uint32_t XDataRVA =
      static_cast<uint32_t>(Graph.sections()[5].Address - ImageBase);
  Graph = rebuildWithSectionContent(Graph, 4, [&](auto &PData) {
    for (const auto &[Offset, Value] :
         std::array<std::pair<size_t, uint32_t>, 3>{
             {{0, TextRVA}, {4, TextRVA + 4}, {8, XDataRVA}}})
      for (uint8_t I = 0; I < 4; ++I)
        PData[Offset + I] = static_cast<WasmEdge::Byte>(Value >> (I * 8));
  });
  ASSERT_TRUE(applyRelocations(Graph));
  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  EXPECT_FALSE(PEWriter::write(Graph, "bad-symbol.dll", Output));
  EXPECT_TRUE(Bytes.empty());
}

TEST(PEWriterTest, ReportsRelocationSourceTargetingRuntimeFunctions) {
  auto Graph = makePEGraph(Target::X86_64);
  auto Target = Graph.addSymbol(
      Symbol{"pdata_target", 4, 0, 0, false, std::nullopt, false});
  ASSERT_TRUE(Target);
  constexpr uint32_t Type = llvm::COFF::IMAGE_REL_AMD64_ADDR32NB;
  ASSERT_TRUE(Graph.addRelocation(
      Relocation{0, 0, Type, *Target, 0, false, ObjectFormat::COFF, 4}));
  ASSERT_TRUE(PEWriter::layout(Graph));
  ASSERT_TRUE(applyRelocations(Graph));
  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  auto Result = PEWriter::write(Graph, "pdata-relocation.dll", Output);
  ASSERT_FALSE(Result);
  EXPECT_NE(Result.error().Message.find("target section '.pdata'"),
            std::string::npos);
  EXPECT_EQ(Result.error().Section, 0U);
  EXPECT_EQ(Result.error().SectionName, ".text$f");
  EXPECT_EQ(Result.error().Offset, 0U);
  EXPECT_EQ(Result.error().RelocationType, Type);
  EXPECT_EQ(Result.error().Kind, DiagnosticKind::Malformed);
  EXPECT_TRUE(Bytes.empty());
}

TEST_P(PEArchitectureTest, RejectsInvalidRuntimeFunctionTables) {
  constexpr uint64_t ImageBase = UINT64_C(0x180000000);
  const auto Architecture = GetParam().Architecture;
  auto Graph = makePEGraph(Architecture);
  ASSERT_TRUE(PEWriter::layout(Graph));
  const uint32_t TextRVA =
      static_cast<uint32_t>(Graph.sections()[0].Address - ImageBase);
  const uint32_t XDataRVA =
      static_cast<uint32_t>(Graph.sections()[5].Address - ImageBase);
  Graph = rebuildWithSectionContent(Graph, 4, [&](auto &PData) {
    auto Write = [&](size_t Offset, uint32_t Value) {
      for (uint8_t I = 0; I < 4; ++I)
        PData[Offset + I] = static_cast<WasmEdge::Byte>(Value >> (I * 8));
    };
    Write(0, TextRVA);
    if (Architecture == Target::X86_64) {
      Write(4, TextRVA);
      Write(8, XDataRVA + 8);
    } else {
      Write(4, XDataRVA + 8);
    }
  });
  ASSERT_TRUE(applyRelocations(Graph));
  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  auto Result = PEWriter::write(Graph, "invalid-unwind.dll", Output);
  ASSERT_FALSE(Result);
  const auto Message =
      Architecture == Target::X86_64 ? "runtime function" : "PE unwind";
  EXPECT_NE(Result.error().Message.find(Message), std::string::npos);
  EXPECT_EQ(Result.error().Section, 4U);
  EXPECT_EQ(Result.error().SectionName, ".pdata");
  EXPECT_EQ(Result.error().Offset, 0U);
  EXPECT_EQ(Result.error().Kind, DiagnosticKind::Malformed);
  EXPECT_TRUE(Bytes.empty());
}

TEST(PEWriterTest, RejectsDuplicateAndOverlappingX86_64RuntimeFunctions) {
  constexpr uint64_t ImageBase = UINT64_C(0x180000000);
  for (const bool Duplicate : {true, false}) {
    LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::COFF);
    ASSERT_TRUE(Graph.beginInput("overlap.obj"));
    auto Text = Graph.addSection(Section{".text", SectionKind::Text, 4, 64, 0,
                                         0, std::vector<WasmEdge::Byte>(64)});
    auto XData = Graph.addSection(Section{".xdata",
                                          SectionKind::Unwind,
                                          4,
                                          4,
                                          0,
                                          0,
                                          {1, 0, 0, 0},
                                          SectionPurpose::XData});
    auto PData = Graph.addSection(Section{".pdata", SectionKind::Unwind, 4, 24,
                                          0, 0, std::vector<WasmEdge::Byte>(24),
                                          SectionPurpose::PData});
    ASSERT_TRUE(Text && XData && PData);
    ASSERT_TRUE(PEWriter::layout(Graph));
    const uint32_t TextRVA =
        static_cast<uint32_t>(Graph.sections()[*Text].Address - ImageBase);
    const uint32_t XDataRVA =
        static_cast<uint32_t>(Graph.sections()[*XData].Address - ImageBase);
    Graph = rebuildWithSectionContent(Graph, *PData, [&](auto &Content) {
      auto Write = [&](size_t Offset, uint32_t Value) {
        for (uint8_t I = 0; I < 4; ++I)
          Content[Offset + I] = static_cast<WasmEdge::Byte>(Value >> (I * 8));
      };
      Write(0, TextRVA);
      Write(4, TextRVA + 32);
      Write(8, XDataRVA);
      Write(12, TextRVA + (Duplicate ? 0 : 16));
      Write(16, TextRVA + 48);
      Write(20, XDataRVA);
    });
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    EXPECT_FALSE(PEWriter::write(Graph, "overlap.dll", Output));
    EXPECT_TRUE(Bytes.empty());
  }
}

TEST(PEWriterTest, RejectsMisSizedAArch64RuntimeFunctionTable) {
  LinkGraph MisSized(Target::AArch64, Endianness::Little, ObjectFormat::COFF);
  ASSERT_TRUE(MisSized.beginInput("mis-sized.obj"));
  ASSERT_TRUE(MisSized.addSection(Section{".text", SectionKind::Text, 4, 16, 0,
                                          0, std::vector<WasmEdge::Byte>(16)}));
  ASSERT_TRUE(MisSized.addSection(Section{".pdata", SectionKind::Unwind, 4, 9,
                                          0, 0, std::vector<WasmEdge::Byte>(9),
                                          SectionPurpose::PData}));
  ASSERT_TRUE(PEWriter::layout(MisSized));
  ASSERT_TRUE(applyRelocations(MisSized));
  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  auto Result = PEWriter::write(MisSized, "mis-sized.dll", Output);
  ASSERT_FALSE(Result);
  EXPECT_NE(Result.error().Message.find("runtime function table size"),
            std::string::npos);
  EXPECT_EQ(Result.error().Section, 1U);
  EXPECT_EQ(Result.error().SectionName, ".pdata");
  EXPECT_EQ(Result.error().Offset, 8U);
  EXPECT_EQ(Result.error().Kind, DiagnosticKind::Malformed);
  EXPECT_TRUE(Bytes.empty());
}

TEST(PEWriterTest, RejectsInvalidX86_64UnwindInfo) {
  constexpr std::string_view Invalid =
      "invalid x86_64 PE runtime function entry";
  constexpr std::string_view Handler =
      "unsupported x86_64 PE exception handler";
  constexpr std::string_view Chained =
      "unsupported x86_64 PE chained unwind information";
  struct Case {
    uint32_t Offset;
    std::array<WasmEdge::Byte, 4> Header;
    std::string_view Message;
  };
  const std::array<Case, 10> Cases{{
      {0, {1, 0, 0, 0}, {}},
      {2, {1, 0, 0, 0}, Invalid},
      {0, {0, 0, 0, 0}, Invalid},
      {0, {1, 0, 255, 0}, Invalid},
      {0, {0x09, 0, 0, 0}, Handler},
      {0, {0x11, 0, 0, 0}, Handler},
      {0, {0x19, 0, 2, 0}, Handler},
      {0, {0x21, 0, 0, 0}, Chained},
      {0, {0x29, 0, 0, 0}, Invalid},
      {0, {0x41, 0, 0, 0}, Invalid},
  }};
  for (const auto &Test : Cases) {
    SCOPED_TRACE(static_cast<int>(Test.Header[0]));
    SCOPED_TRACE(Test.Offset);
    auto Graph = makePEGraph(Target::X86_64);
    ASSERT_TRUE(PEWriter::layout(Graph));
    const uint32_t TextRVA =
        static_cast<uint32_t>(Graph.sections()[0].Address - PEImageBase);
    const uint32_t XDataRVA =
        static_cast<uint32_t>(Graph.sections()[5].Address - PEImageBase);
    Graph = rebuildWithSectionContent(Graph, 4, [&](auto &PData) {
      writeInteger(PData, 0, TextRVA, 4, Endianness::Little);
      writeInteger(PData, 4, TextRVA + 1, 4, Endianness::Little);
      writeInteger(PData, 8, XDataRVA + Test.Offset, 4, Endianness::Little);
    });
    Graph = rebuildWithSectionContent(Graph, 5, [&](auto &XData) {
      std::fill(XData.begin(), XData.end(), 0);
      std::copy(Test.Header.begin(), Test.Header.end(), XData.begin());
      writeInteger(XData, 4, TextRVA, 4, Endianness::Little);
    });
    auto Result = normalizePERuntimeFunctions(Graph);
    if (Test.Message.empty()) {
      EXPECT_TRUE(Result);
      continue;
    }
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message, Test.Message);
    const bool Unsupported = Test.Message != Invalid;
    EXPECT_EQ(Result.error().Section, Unsupported ? 5U : 4U);
    EXPECT_EQ(Result.error().Offset, 0U);
    EXPECT_EQ(Result.error().Kind, Unsupported ? DiagnosticKind::Unsupported
                                               : DiagnosticKind::Malformed);
  }
}

TEST(PEWriterTest, RejectsChainedX86_64UnwindInfo) {
  LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::COFF);
  ASSERT_TRUE(Graph.beginInput("chained.obj"));
  ASSERT_TRUE(Graph.addSection(Section{".text", SectionKind::Text, 16, 16, 0, 0,
                                       std::vector<WasmEdge::Byte>(16, 0x90)}));
  ASSERT_TRUE(Graph.addSection(Section{".pdata", SectionKind::Unwind, 4, 12, 0,
                                       0, std::vector<WasmEdge::Byte>(12),
                                       SectionPurpose::PData}));
  ASSERT_TRUE(Graph.addSection(Section{".xdata", SectionKind::Unwind, 4, 20, 0,
                                       0, std::vector<WasmEdge::Byte>(20),
                                       SectionPurpose::XData}));
  ASSERT_TRUE(PEWriter::layout(Graph));
  const uint32_t TextRVA =
      static_cast<uint32_t>(Graph.sections()[0].Address - PEImageBase);
  const uint32_t XDataRVA =
      static_cast<uint32_t>(Graph.sections()[2].Address - PEImageBase);
  Graph = rebuildWithSectionContent(Graph, 1, [&](auto &PData) {
    writeInteger(PData, 0, TextRVA, 4, Endianness::Little);
    writeInteger(PData, 4, TextRVA + 1, 4, Endianness::Little);
    writeInteger(PData, 8, XDataRVA, 4, Endianness::Little);
  });
  Graph = rebuildWithSectionContent(Graph, 2, [&](auto &XData) {
    XData[0] = 0x21;
    writeInteger(XData, 4, TextRVA, 4, Endianness::Little);
    writeInteger(XData, 8, TextRVA + 1, 4, Endianness::Little);
    writeInteger(XData, 12, XDataRVA + 16, 4, Endianness::Little);
    XData[16] = 1;
  });
  auto Result = normalizePERuntimeFunctions(Graph);
  ASSERT_FALSE(Result);
  EXPECT_EQ(Result.error().Message,
            "unsupported x86_64 PE chained unwind information");
  EXPECT_EQ(Result.error().Section, 2U);
  EXPECT_EQ(Result.error().Offset, 0U);
  EXPECT_EQ(Result.error().Kind, DiagnosticKind::Unsupported);
}

// Normalizes one AArch64 runtime function over a 16-byte function and a
// 16-byte `.xdata` record. Words fill the record from its start, and the rest
// holds the unwind-code padding word, or the text RVA in the last word when
// HandlerAtText is set.
void normalizeARM64XData(
    std::vector<uint32_t> Words, bool HandlerAtText,
    std::optional<LinkExpect<std::vector<WasmEdge::Byte>>> &Result) {
  Result.reset();
  LinkGraph Graph(Target::AArch64, Endianness::Little, ObjectFormat::COFF);
  ASSERT_TRUE(Graph.beginInput("xdata.obj"));
  ASSERT_TRUE(Graph.addSection(Section{".text", SectionKind::Text, 4, 16, 0, 0,
                                       std::vector<WasmEdge::Byte>(16)}));
  ASSERT_TRUE(Graph.addSection(Section{".pdata", SectionKind::Unwind, 4, 8, 0,
                                       0, std::vector<WasmEdge::Byte>(8),
                                       SectionPurpose::PData}));
  ASSERT_TRUE(Graph.addSection(Section{".xdata", SectionKind::Unwind, 4, 16, 0,
                                       0, std::vector<WasmEdge::Byte>(16),
                                       SectionPurpose::XData}));
  ASSERT_TRUE(PEWriter::layout(Graph));
  const uint64_t TextRVA = Graph.sections()[0].Address - PEImageBase;
  const uint64_t XDataRVA = Graph.sections()[2].Address - PEImageBase;
  Words.resize(4, UINT32_C(0xE3E3E3E4));
  if (HandlerAtText)
    Words[3] = static_cast<uint32_t>(TextRVA);
  Graph = rebuildWithSectionContent(Graph, 1, [&](auto &PData) {
    writeInteger(PData, 0, TextRVA, 4, Endianness::Little);
    writeInteger(PData, 4, XDataRVA, 4, Endianness::Little);
  });
  Graph = rebuildWithSectionContent(Graph, 2, [&](auto &XData) {
    for (size_t I = 0; I < Words.size(); ++I)
      writeInteger(XData, I * 4, Words[I], 4, Endianness::Little);
  });
  Result.emplace(normalizePERuntimeFunctions(Graph));
}

TEST(PEWriterTest, RejectsInvalidAArch64RuntimeFunctionEntries) {
  struct Case {
    uint32_t Unwind;
    std::string_view Message;
    uint64_t Offset;
    DiagnosticKind Kind;
    uint32_t XDataHeader = 0;
    uint32_t XDataWord = 0;
    uint32_t XDataWord2 = 0;
  };
  constexpr uint32_t OneCodeWord = 1 | (UINT32_C(1) << 27);
  const std::array<Case, 13> Cases{{
      {0, "invalid AArch64 PE unwind record", 0, DiagnosticKind::Malformed},
      {0, "invalid AArch64 PE unwind record", 0, DiagnosticKind::Malformed, 1},
      {0, "invalid AArch64 PE unwind record", 0, DiagnosticKind::Malformed,
       OneCodeWord | (UINT32_C(1) << 21) | (UINT32_C(4) << 22)},
      {0, "invalid AArch64 PE unwind record", 0, DiagnosticKind::Malformed,
       OneCodeWord | (UINT32_C(1) << 22), UINT32_C(4) << 22},
      {0, "invalid AArch64 PE unwind record", 0, DiagnosticKind::Malformed,
       OneCodeWord | (UINT32_C(1) << 22), 1},
      {0, "invalid AArch64 PE unwind record", 0, DiagnosticKind::Malformed,
       OneCodeWord | (UINT32_C(1) << 22), UINT32_C(1) << 18},
      {0, "invalid AArch64 PE unwind record", 0, DiagnosticKind::Malformed,
       4 | (UINT32_C(2) << 22) | (UINT32_C(1) << 27), 2, 1},
      {0, "invalid AArch64 PE unwind record", 0, DiagnosticKind::Malformed,
       1 | (UINT32_C(5) << 27)},
      {0, "invalid AArch64 PE unwind record", 0, DiagnosticKind::Malformed,
       1 | (UINT32_C(1) << 18) | (UINT32_C(1) << 27)},
      {0, "invalid AArch64 PE unwind record", 0, DiagnosticKind::Malformed, 1,
       (UINT32_C(1) << 16) | (UINT32_C(1) << 24)},
      {3, "unsupported AArch64 PE unwind parent link", 4,
       DiagnosticKind::Unsupported},
      {1, "invalid packed AArch64 PE unwind length", 4,
       DiagnosticKind::Malformed},
      {(5 << 2) | 1, "AArch64 PE runtime function ends outside code", 0,
       DiagnosticKind::Malformed},
  }};
  for (const auto &Test : Cases) {
    auto Graph = makePEGraph(Target::AArch64);
    ASSERT_TRUE(PEWriter::layout(Graph));
    const uint32_t TextRVA =
        static_cast<uint32_t>(Graph.sections()[0].Address - PEImageBase);
    const uint32_t XDataRVA =
        static_cast<uint32_t>(Graph.sections()[5].Address - PEImageBase);
    Graph = rebuildWithSectionContent(Graph, 4, [&](auto &PData) {
      writeInteger(PData, 0, TextRVA, 4, Endianness::Little);
      writeInteger(PData, 4, Test.Unwind == 0 ? XDataRVA : Test.Unwind, 4,
                   Endianness::Little);
    });
    Graph = rebuildWithSectionContent(Graph, 5, [&](auto &XData) {
      std::fill(XData.begin(), XData.end(), 0);
      writeInteger(XData, 0, Test.XDataHeader, 4, Endianness::Little);
      writeInteger(XData, 4, Test.XDataWord, 4, Endianness::Little);
      writeInteger(XData, 8, Test.XDataWord2, 4, Endianness::Little);
    });
    auto Result = normalizePERuntimeFunctions(Graph);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message, Test.Message);
    EXPECT_EQ(Result.error().Section, 4U);
    EXPECT_EQ(Result.error().Offset, Test.Offset);
    EXPECT_EQ(Result.error().Kind, Test.Kind);
  }

  std::optional<LinkExpect<std::vector<WasmEdge::Byte>>> XDataResult;
  ASSERT_NO_FATAL_FAILURE(
      normalizeARM64XData({4 | (UINT32_C(2) << 22) | (UINT32_C(1) << 27), 1, 2},
                          false, XDataResult));
  EXPECT_TRUE(*XDataResult);
  ASSERT_NO_FATAL_FAILURE(
      normalizeARM64XData({4 | (UINT32_C(2) << 22) | (UINT32_C(1) << 27), 2, 1},
                          false, XDataResult));
  ASSERT_FALSE(*XDataResult);
  EXPECT_EQ(XDataResult->error().Message, "invalid AArch64 PE unwind record");
  ASSERT_NO_FATAL_FAILURE(
      normalizeARM64XData({4, UINT32_C(1) << 16}, false, XDataResult));
  EXPECT_TRUE(*XDataResult);
  ASSERT_NO_FATAL_FAILURE(normalizeARM64XData(
      {OneCodeWord | (UINT32_C(1) << 22), 0}, false, XDataResult));
  EXPECT_TRUE(*XDataResult);
  ASSERT_NO_FATAL_FAILURE(normalizeARM64XData(
      {OneCodeWord | (UINT32_C(1) << 22) | (UINT32_C(1) << 20), 0}, true,
      XDataResult));
  ASSERT_FALSE(*XDataResult);
  EXPECT_EQ(XDataResult->error().Message,
            "unsupported AArch64 PE exception handler");
  EXPECT_EQ(XDataResult->error().Section, 2U);
  EXPECT_EQ(XDataResult->error().Offset, 0U);
  EXPECT_EQ(XDataResult->error().Kind, DiagnosticKind::Unsupported);

  LinkGraph Short(Target::AArch64, Endianness::Little, ObjectFormat::COFF);
  ASSERT_TRUE(Short.beginInput("short.obj"));
  ASSERT_TRUE(Short.addSection(Section{".text", SectionKind::Text, 4, 16, 0, 0,
                                       std::vector<WasmEdge::Byte>(16)}));
  ASSERT_TRUE(Short.addSection(Section{".pdata", SectionKind::Unwind, 4, 16, 0,
                                       0, std::vector<WasmEdge::Byte>(8),
                                       SectionPurpose::PData}));
  auto Result = normalizePERuntimeFunctions(Short);
  ASSERT_FALSE(Result);
  EXPECT_EQ(Result.error().Message,
            "PE runtime function table content size mismatch");
  EXPECT_EQ(Result.error().Offset, 8U);
}

TEST(PEWriterTest, RejectsUnsupportedLayoutInputsAtomically) {
  const auto MakeGraph = [](Target Architecture, Endianness Endian,
                            ObjectFormat Format, uint64_t Size) {
    LinkGraph Graph(Architecture, Endian, Format);
    EXPECT_TRUE(Graph.beginInput("layout.obj"));
    EXPECT_TRUE(Graph.addSection(
        Section{".text", SectionKind::Text, 16, Size, 0, 0, {0xC3}}));
    return Graph;
  };
  std::vector<LinkGraph> Graphs;
  Graphs.push_back(
      MakeGraph(Target::X86_64, Endianness::Little, ObjectFormat::ELF, 1));
  Graphs.push_back(
      MakeGraph(Target::X86_64, Endianness::Big, ObjectFormat::COFF, 1));
  Graphs.push_back(
      MakeGraph(Target::RISCV64, Endianness::Little, ObjectFormat::COFF, 1));
  Graphs.push_back(MakeGraph(Target::X86_64, Endianness::Little,
                             ObjectFormat::COFF, UINT64_C(0xFFFFF000)));
  Graphs.push_back(
      MakeGraph(Target::X86_64, Endianness::Little, ObjectFormat::COFF, 1));
  ASSERT_TRUE(applyRelocations(Graphs.back()));
  for (auto &Graph : Graphs) {
    EXPECT_FALSE(PEWriter::layout(Graph));
    EXPECT_EQ(Graph.sections()[0].Address, 0U);
    EXPECT_EQ(Graph.sections()[0].FileOffset, 0U);
  }
}

TEST(PEWriterTest, RejectsInvalidWriteInputs) {
  const auto Write = [](const LinkGraph &Graph, std::string_view Name) {
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    auto Result = PEWriter::write(Graph, Name, Output);
    EXPECT_TRUE(Bytes.empty());
    return Result;
  };
  auto Unrelocated = makePEGraph(Target::X86_64);
  ASSERT_TRUE(PEWriter::layout(Unrelocated));
  auto Result = Write(Unrelocated, "unrelocated.dll");
  ASSERT_FALSE(Result);
  EXPECT_EQ(Result.error().Message,
            "PE writer requires a relocated COFF link graph for a supported "
            "target");

  LinkGraph ELF(Target::X86_64, Endianness::Little);
  ASSERT_TRUE(ELF.beginInput("elf.o"));
  ASSERT_TRUE(
      ELF.addSection(Section{".text", SectionKind::Text, 1, 1, 0, 0, {0xC3}}));
  ASSERT_TRUE(applyRelocations(ELF));
  Result = Write(ELF, "elf.dll");
  ASSERT_FALSE(Result);
  EXPECT_EQ(Result.error().Message,
            "PE writer requires a relocated COFF link graph for a supported "
            "target");

  LinkGraph RISCV(Target::RISCV64, Endianness::Little, ObjectFormat::COFF);
  ASSERT_TRUE(RISCV.beginInput("riscv.obj"));
  ASSERT_TRUE(RISCV.addSection(
      Section{".text", SectionKind::Text, 4, 4, 0, 0, {0x67, 0x80, 0, 0}}));
  ASSERT_TRUE(applyRelocations(RISCV));
  Result = Write(RISCV, "riscv.dll");
  ASSERT_FALSE(Result);
  EXPECT_EQ(Result.error().Message,
            "PE writer requires a relocated COFF link graph for a supported "
            "target");

  auto Named = makePEGraph(Target::X86_64);
  ASSERT_TRUE(PEWriter::layout(Named));
  ASSERT_TRUE(applyRelocations(Named));
  for (const auto Name : {std::string_view(), std::string_view("a\0b", 3)}) {
    Result = Write(Named, Name);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message, "invalid PE DLL name");
  }

  auto Unplaced = makePEGraph(Target::X86_64);
  ASSERT_TRUE(applyRelocations(Unplaced));
  Result = Write(Unplaced, "unplaced.dll");
  ASSERT_FALSE(Result);
  EXPECT_EQ(Result.error().Message, "PE input section placement is invalid");

  LinkGraph Rebased(Target::X86_64, Endianness::Little, ObjectFormat::COFF);
  ASSERT_TRUE(Rebased.beginInput("rebased.obj"));
  ASSERT_TRUE(Rebased.addSection(
      Section{".text", SectionKind::Text, 16, 1, 0, 0, {0xC3}}));
  auto Data = Rebased.addSection(Section{".data", SectionKind::Data, 8, 8, 0, 0,
                                         std::vector<WasmEdge::Byte>(8)});
  ASSERT_TRUE(Data);
  ASSERT_TRUE(Rebased.addRebase(Rebase{
      *Data, 0, llvm::COFF::IMAGE_REL_AMD64_ADDR64, 0, 8, ObjectFormat::COFF}));
  ASSERT_TRUE(PEWriter::layout(Rebased));
  ASSERT_TRUE(applyRelocations(Rebased));
  auto &RebaseValue = const_cast<std::vector<Rebase> &>(Rebased.rebases())[0];
  for (const auto &Mutate : std::array<std::function<void(Rebase &)>, 2>{
           {[](Rebase &Value) {
              Value.Type = llvm::COFF::IMAGE_REL_AMD64_ADDR32;
            },
            [](Rebase &Value) { Value.Format = ObjectFormat::ELF; }}}) {
    auto Mutated = RebaseValue;
    Mutate(RebaseValue);
    Result = Write(Rebased, "rebased.dll");
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message, "unsupported PE rebase");
    RebaseValue = Mutated;
  }
}

TEST(PEWriterTest, PadsOnlyOddBaseRelocationBlocks) {
  for (const size_t Count : {size_t{1}, size_t{2}}) {
    LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::COFF);
    ASSERT_TRUE(Graph.beginInput("relocs.obj"));
    ASSERT_TRUE(Graph.addSection(
        Section{".text", SectionKind::Text, 16, 1, 0, 0, {0xC3}}));
    auto Data = Graph.addSection(Section{".data", SectionKind::Data, 8, 16, 0,
                                         0, std::vector<WasmEdge::Byte>(16)});
    ASSERT_TRUE(Data);
    for (size_t I = 0; I < Count; ++I)
      ASSERT_TRUE(Graph.addRebase(Rebase{*Data, I * 8,
                                         llvm::COFF::IMAGE_REL_AMD64_ADDR64, 0,
                                         8, ObjectFormat::COFF}));
    ASSERT_TRUE(PEWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(PEWriter::write(Graph, "relocs.dll", Output));
    const size_t Optional =
        readInteger(Bytes, 0x3C, 4, Endianness::Little) + 24;
    EXPECT_EQ(
        readInteger(Bytes, Optional + 112 + 5 * 8 + 4, 4, Endianness::Little),
        12U);
  }
}

INSTANTIATE_TEST_SUITE_P(Architectures, PEArchitectureTest,
                         testing::Values(ArchitectureCase{Target::X86_64},
                                         ArchitectureCase{Target::AArch64}),
                         architectureCaseName);

} // namespace
