// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "LinkerCommonTestHelpers.h"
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

struct ELFCase {
  Target Architecture;
  Endianness Endian;
  uint16_t Machine;
  uint32_t RelativeType;
  bool Is64;
};

[[maybe_unused]] std::string
elfCaseName(const testing::TestParamInfo<ELFCase> &Info) {
  return getArchitectureName(Info.param.Architecture);
}

class NativeWriterELFTest : public testing::Test,
                            public testing::WithParamInterface<ELFCase> {};

std::vector<WasmEdge::Byte> makePersonalityEHFrame(Endianness Endian,
                                                   uint8_t Encoding) {
  constexpr size_t CIERecordSize = 23;
  constexpr size_t FDERecordSize = 17;
  constexpr size_t TerminatorSize = 4;
  std::vector<WasmEdge::Byte> Bytes(CIERecordSize + FDERecordSize +
                                    TerminatorSize);
  writeInteger(Bytes, 0, 19, 4, Endian);
  Bytes[8] = 1;
  Bytes[9] = 'z';
  Bytes[10] = 'P';
  Bytes[11] = 'R';
  Bytes[13] = 1;
  Bytes[14] = 0x78;
  Bytes[15] = 16;
  Bytes[16] = 6;
  Bytes[17] = Encoding;
  Bytes[22] = 0x1B;
  writeInteger(Bytes, CIERecordSize, 13, 4, Endian);
  writeInteger(Bytes, CIERecordSize + 4, CIERecordSize + 4, 4, Endian);
  writeInteger(Bytes, CIERecordSize + 12, 2, 4, Endian);
  return Bytes;
}

Section makeEHFrameSection(std::string Name, Endianness Endian) {
  auto Bytes = makeEHFrame(Endian);
  const uint64_t Size = Bytes.size();
  return Section{std::move(Name),  SectionKind::Unwind,    8, Size, 0, 0,
                 std::move(Bytes), SectionPurpose::EHFrame};
}

LinkGraph makeELFGraph(const ELFCase &Test) {
  LinkGraph Graph(Test.Architecture, Test.Endian);
  EXPECT_TRUE(Graph.beginInput("writer.o"));
  if (Test.Architecture == Target::ARM) {
    EXPECT_TRUE(Graph.setELFFlags(llvm::ELF::EF_ARM_EABI_VER5 |
                                  llvm::ELF::EF_ARM_ABI_FLOAT_HARD));
  }
  const uint8_t PointerSize = Test.Is64 ? 8 : 4;
  auto Text = Graph.addSection(
      Section{".text", SectionKind::Text, 16, 4, 0, 0, {0xC3, 0, 0, 0}});
  auto Rodata = Graph.addSection(
      Section{".rodata", SectionKind::ReadOnly, 8, 4, 0, 0, {1, 2, 3, 4}});
  auto EHFrame = Graph.addSection(makeEHFrameSection(".eh_frame", Test.Endian));
  auto Data = Graph.addSection(
      Section{".data", SectionKind::Data, PointerSize, PointerSize, 0, 0,
              std::vector<WasmEdge::Byte>(PointerSize)});
  auto BSS = Graph.addSection(
      Section{".bss", SectionKind::BSS, PointerSize, PointerSize});
  EXPECT_TRUE(Text && Rodata && EHFrame && Data && BSS);
  EXPECT_TRUE(
      Graph.addSymbol(Symbol{"f0", *Text, 0, 4, true, std::nullopt, true}));
  EXPECT_TRUE(
      Graph.addSymbol(Symbol{"f1", *Text, 2, 2, true, std::nullopt, true}));
  EXPECT_TRUE(Graph.addSymbol(
      Symbol{"value", *Data, 0, PointerSize, true, std::nullopt, true}));
  EXPECT_TRUE(Graph.addRebase(
      Rebase{*Data, 0, Test.RelativeType, 0, PointerSize, ObjectFormat::ELF}));
  return Graph;
}

// Section IDs that makeELFGraph assigns.
constexpr SectionId ELFTextSection = 0;

constexpr SectionId ELFEHFrameSection = 2;

uint64_t getFDEFunctionAddress(const LinkGraph &Graph, SectionId Text,
                               uint64_t FirstFunctionOffset, size_t Index) {
  return Graph.getSections()[Text].Address + FirstFunctionOffset +
         Index * EHFrameFDERange;
}

LinkGraph pointFDEsAtText(const LinkGraph &Graph, Endianness Endian,
                          SectionId Text = ELFTextSection,
                          SectionId EHFrame = ELFEHFrameSection,
                          uint64_t FirstFunctionOffset = 0) {
  return rebuildWithSectionContent(Graph, EHFrame, [&](auto &EHContent) {
    for (size_t I = 0; I < EHFrameFDECount; ++I) {
      const size_t FieldOffset = getEHFrameFDELocation(I);
      const uint64_t FieldAddress =
          Graph.getSections()[EHFrame].Address + FieldOffset;
      writeInteger(EHContent, FieldOffset,
                   getFDEFunctionAddress(Graph, Text, FirstFunctionOffset, I) -
                       FieldAddress,
                   EHFrameFDELocationWidth, Endian);
    }
  });
}

uint32_t computeELFHash(std::string_view Name) {
  uint32_t Result = 0;
  for (const char Value : Name) {
    const auto Character = static_cast<unsigned char>(Value);
    Result = (Result << 4) + Character;
    const uint32_t High = Result & UINT32_C(0xF0000000);
    if (High != 0) {
      Result ^= High >> 24;
    }
    Result &= ~High;
  }
  return Result;
}

TEST_P(NativeWriterELFTest, WritesLoadableImage) {
  const auto &Test = GetParam();
  auto Graph = makeELFGraph(Test);
  ASSERT_TRUE(ELFWriter::layout(Graph));
  Graph = pointFDEsAtText(Graph, Test.Endian);
  Graph = rebuildWithSectionContent(Graph, 3, [&](auto &Data) {
    for (uint8_t I = 0; I < (Test.Is64 ? 8 : 4); ++I) {
      const uint8_t Shift =
          Test.Endian == Endianness::Little ? I : (Test.Is64 ? 7 - I : 3 - I);
      Data[I] = static_cast<WasmEdge::Byte>(Graph.getSections()[3].Address >>
                                            (Shift * 8));
    }
  });
  ASSERT_TRUE(applyRelocations(Graph));
  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  ASSERT_TRUE(ELFWriter::write(Graph, Output));
  std::vector<WasmEdge::Byte> SecondBytes;
  Writer SecondOutput(SecondBytes);
  ASSERT_TRUE(ELFWriter::write(Graph, SecondOutput));
  EXPECT_EQ(Bytes, SecondBytes);

  auto Object =
      llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
          llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                          Bytes.size()),
          "writer.so"));
  ASSERT_TRUE(static_cast<bool>(Object)) << llvm::toString(Object.takeError());
  EXPECT_TRUE((*Object)->isELF());
  EXPECT_EQ(readInteger(Bytes, 16, 2, Test.Endian), llvm::ELF::ET_DYN);
  EXPECT_EQ((*Object)->getArch(),
            Test.Architecture == Target::ARM       ? llvm::Triple::arm
            : Test.Architecture == Target::X86_64  ? llvm::Triple::x86_64
            : Test.Architecture == Target::AArch64 ? llvm::Triple::aarch64
            : Test.Architecture == Target::RISCV64 ? llvm::Triple::riscv64
                                                   : llvm::Triple::systemz);
  std::set<std::string> Sections;
  for (const auto &Section : (*Object)->sections()) {
    auto Name = getSectionName(Section);
    ASSERT_TRUE(static_cast<bool>(Name));
    Sections.emplace(Name->str());
  }
  for (const char *Name :
       {".text", ".rodata", ".eh_frame", ".eh_frame_hdr", ".data", ".bss",
        ".dynsym", ".dynstr", ".hash", ".dynamic", ".shstrtab"}) {
    EXPECT_TRUE(Sections.count(Name)) << Name;
  }
  EXPECT_TRUE(Sections.count(Test.Is64 ? ".rela.dyn" : ".rel.dyn"));
  std::set<std::string> Symbols;
  const auto *ELF = llvm::dyn_cast<llvm::object::ELFObjectFileBase>(&**Object);
  ASSERT_NE(ELF, nullptr);
  for (const auto &Symbol : ELF->getDynamicSymbolIterators()) {
    auto Name = Symbol.getName();
    ASSERT_TRUE(static_cast<bool>(Name));
    if (!Name->empty()) {
      Symbols.emplace(Name->str());
    }
  }
  EXPECT_EQ(Symbols, (std::set<std::string>{"f0", "f1", "value"}));

  const uint64_t ProgramHeaderOffset =
      readInteger(Bytes, Test.Is64 ? 32 : 28, Test.Is64 ? 8 : 4, Test.Endian);
  const uint16_t ProgramHeaderSize = static_cast<uint16_t>(
      readInteger(Bytes, Test.Is64 ? 54 : 42, 2, Test.Endian));
  const uint16_t ProgramHeaderCount = static_cast<uint16_t>(
      readInteger(Bytes, Test.Is64 ? 56 : 44, 2, Test.Endian));
  bool HasDynamic = false;
  bool HasEHFrame = false;
  bool HasNonExecutableStack = false;
  bool HasInterpreter = false;
  bool HasRXLoad = false;
  bool HasReadOnlyLoad = false;
  bool HasRWLoad = false;
  for (uint16_t I = 0; I < ProgramHeaderCount; ++I) {
    const uint64_t Offset = ProgramHeaderOffset + I * ProgramHeaderSize;
    const uint32_t Type =
        static_cast<uint32_t>(readInteger(Bytes, Offset, 4, Test.Endian));
    const uint32_t Flags = static_cast<uint32_t>(
        readInteger(Bytes, Offset + (Test.Is64 ? 4 : 24), 4, Test.Endian));
    HasDynamic |= Type == llvm::ELF::PT_DYNAMIC &&
                  Flags == (llvm::ELF::PF_R | llvm::ELF::PF_W);
    HasEHFrame |= Type == llvm::ELF::PT_GNU_EH_FRAME;
    HasNonExecutableStack |=
        Type == llvm::ELF::PT_GNU_STACK && (Flags & llvm::ELF::PF_X) == 0;
    HasInterpreter |= Type == llvm::ELF::PT_INTERP;
    if (Type == llvm::ELF::PT_LOAD) {
      const uint64_t FileOffset = readInteger(
          Bytes, Offset + (Test.Is64 ? 8 : 4), Test.Is64 ? 8 : 4, Test.Endian);
      const uint64_t Address = readInteger(Bytes, Offset + (Test.Is64 ? 16 : 8),
                                           Test.Is64 ? 8 : 4, Test.Endian);
      EXPECT_EQ(FileOffset % 4096, Address % 4096);
      EXPECT_NE(Flags & llvm::ELF::PF_R, 0U);
      EXPECT_FALSE((Flags & llvm::ELF::PF_X) != 0 &&
                   (Flags & llvm::ELF::PF_W) != 0);
      HasRXLoad |= Flags == (llvm::ELF::PF_R | llvm::ELF::PF_X);
      HasReadOnlyLoad |= Flags == llvm::ELF::PF_R;
      HasRWLoad |= Flags == (llvm::ELF::PF_R | llvm::ELF::PF_W);
    }
  }
  EXPECT_TRUE(HasDynamic);
  EXPECT_TRUE(HasEHFrame);
  EXPECT_TRUE(HasNonExecutableStack);
  EXPECT_FALSE(HasInterpreter);
  EXPECT_TRUE(HasRXLoad);
  EXPECT_TRUE(HasReadOnlyLoad);
  EXPECT_TRUE(HasRWLoad);

  llvm::object::SectionRef DynamicStorage;
  const auto *DynamicSection =
      findSection(**Object, ".dynamic", DynamicStorage);
  ASSERT_NE(DynamicSection, nullptr);
  EXPECT_NE(llvm::object::ELFSectionRef(*DynamicSection).getFlags() &
                llvm::ELF::SHF_WRITE,
            0U);
  auto DynamicContent = DynamicSection->getContents();
  ASSERT_TRUE(static_cast<bool>(DynamicContent));
  std::map<uint64_t, uint64_t> DynamicTags;
  const uint8_t AddressSize = Test.Is64 ? 8 : 4;
  const uint8_t DynamicEntrySize = AddressSize * 2;
  const std::vector<WasmEdge::Byte> DynamicBytes(DynamicContent->bytes_begin(),
                                                 DynamicContent->bytes_end());
  for (size_t Offset = 0; Offset < DynamicBytes.size();
       Offset += DynamicEntrySize) {
    const uint64_t Tag =
        readInteger(DynamicBytes, Offset, AddressSize, Test.Endian);
    const uint64_t Value = readInteger(DynamicBytes, Offset + AddressSize,
                                       AddressSize, Test.Endian);
    if (Tag == llvm::ELF::DT_NULL) {
      break;
    }
    EXPECT_NE(Tag, llvm::ELF::DT_NEEDED);
    DynamicTags.emplace(Tag, Value);
  }
  const uint8_t HashWordSize = Test.Architecture == Target::S390X ? 8 : 4;
  struct DynamicSectionCase {
    uint64_t AddressTag;
    uint64_t SizeTag;
    uint64_t EntryTag;
    const char *Name;
    uint64_t EntrySize;
  };
  const std::array<DynamicSectionCase, 4> DynamicSections{{
      {static_cast<uint64_t>(llvm::ELF::DT_HASH), 0, 0, ".hash", HashWordSize},
      {static_cast<uint64_t>(llvm::ELF::DT_STRTAB),
       static_cast<uint64_t>(llvm::ELF::DT_STRSZ), 0, ".dynstr", 1},
      {static_cast<uint64_t>(llvm::ELF::DT_SYMTAB), 0,
       static_cast<uint64_t>(llvm::ELF::DT_SYMENT), ".dynsym",
       Test.Is64 ? 24U : 16U},
      {Test.Is64 ? static_cast<uint64_t>(llvm::ELF::DT_RELA)
                 : static_cast<uint64_t>(llvm::ELF::DT_REL),
       Test.Is64 ? static_cast<uint64_t>(llvm::ELF::DT_RELASZ)
                 : static_cast<uint64_t>(llvm::ELF::DT_RELSZ),
       Test.Is64 ? static_cast<uint64_t>(llvm::ELF::DT_RELAENT)
                 : static_cast<uint64_t>(llvm::ELF::DT_RELENT),
       Test.Is64 ? ".rela.dyn" : ".rel.dyn", Test.Is64 ? 24U : 8U},
  }};
  for (const auto &Expected : DynamicSections) {
    llvm::object::SectionRef Storage;
    const auto *Section = findSection(**Object, Expected.Name, Storage);
    ASSERT_NE(Section, nullptr);
    EXPECT_EQ(DynamicTags[Expected.AddressTag], Section->getAddress());
    if (Expected.SizeTag != 0) {
      EXPECT_EQ(DynamicTags[Expected.SizeTag], Section->getSize());
    }
    if (Expected.EntryTag != 0) {
      EXPECT_EQ(DynamicTags[Expected.EntryTag], Expected.EntrySize);
    }
  }

  llvm::object::SectionRef HashStorage;
  const auto *HashSection = findSection(**Object, ".hash", HashStorage);
  ASSERT_NE(HashSection, nullptr);
  const uint64_t HashHeader =
      readInteger(Bytes, Test.Is64 ? 40 : 32, Test.Is64 ? 8 : 4, Test.Endian) +
      HashSection->getIndex() * (Test.Is64 ? 64 : 40);
  EXPECT_EQ(readInteger(Bytes, HashHeader + (Test.Is64 ? 48 : 32),
                        Test.Is64 ? 8 : 4, Test.Endian),
            HashWordSize);
  EXPECT_EQ(readInteger(Bytes, HashHeader + (Test.Is64 ? 56 : 36),
                        Test.Is64 ? 8 : 4, Test.Endian),
            HashWordSize);
  auto HashContent = HashSection->getContents();
  ASSERT_TRUE(static_cast<bool>(HashContent));
  const std::vector<WasmEdge::Byte> HashBytes(HashContent->bytes_begin(),
                                              HashContent->bytes_end());
  const uint32_t BucketCount = static_cast<uint32_t>(
      readInteger(HashBytes, 0, HashWordSize, Test.Endian));
  const uint32_t ChainCount = static_cast<uint32_t>(
      readInteger(HashBytes, HashWordSize, HashWordSize, Test.Endian));
  EXPECT_EQ(HashBytes.size(),
            (2 + BucketCount + uint64_t{ChainCount}) * HashWordSize);
  ASSERT_EQ(ChainCount, Symbols.size() + 1);
  std::vector<std::string> SymbolNames(ChainCount);
#if LLVM_VERSION_MAJOR < 11
  uint32_t SymbolIndex = 0;
#else
  uint32_t SymbolIndex = 1;
#endif
  for (const auto &Symbol : ELF->getDynamicSymbolIterators()) {
    auto Name = Symbol.getName();
    ASSERT_TRUE(static_cast<bool>(Name));
    if (!Name->empty()) {
      SymbolNames[SymbolIndex] = Name->str();
    }
    ++SymbolIndex;
  }
  ASSERT_EQ(SymbolIndex, ChainCount);
  for (uint32_t Wanted = 1; Wanted < ChainCount; ++Wanted) {
    uint32_t Index = static_cast<uint32_t>(readInteger(
        HashBytes,
        (2 + computeELFHash(SymbolNames[Wanted]) % BucketCount) * HashWordSize,
        HashWordSize, Test.Endian));
    std::set<uint32_t> Visited;
    while (Index != 0 && Index != Wanted) {
      ASSERT_LT(Index, ChainCount);
      ASSERT_TRUE(Visited.insert(Index).second);
      Index = static_cast<uint32_t>(
          readInteger(HashBytes, (2 + BucketCount + Index) * HashWordSize,
                      HashWordSize, Test.Endian));
    }
    EXPECT_EQ(Index, Wanted) << SymbolNames[Wanted];
  }

  bool CheckedRelocation = false;
  for (const auto &Section : (*Object)->sections()) {
    auto Name = getSectionName(Section);
    ASSERT_TRUE(static_cast<bool>(Name));
    if (*Name != (Test.Is64 ? ".rela.dyn" : ".rel.dyn")) {
      continue;
    }
    auto Content = Section.getContents();
    ASSERT_TRUE(static_cast<bool>(Content));
    ASSERT_EQ(Content->size(), Test.Is64 ? 24U : 8U);
    const auto *RelocationBytes =
        reinterpret_cast<const WasmEdge::Byte *>(Content->data());
    const uint64_t Info =
        readInteger(std::vector<WasmEdge::Byte>(
                        RelocationBytes, RelocationBytes + Content->size()),
                    Test.Is64 ? 8 : 4, Test.Is64 ? 8 : 4, Test.Endian);
    EXPECT_EQ(Test.Is64 ? static_cast<uint32_t>(Info)
                        : static_cast<uint32_t>(Info & 0xFF),
              Test.RelativeType);
    EXPECT_EQ(Test.Is64 ? Info >> 32 : Info >> 8, 0U);
    EXPECT_EQ(
        readInteger(std::vector<WasmEdge::Byte>(
                        RelocationBytes, RelocationBytes + Content->size()),
                    0, AddressSize, Test.Endian),
        Graph.getSections()[3].Address);
    if (Test.Is64) {
      EXPECT_EQ(
          readInteger(std::vector<WasmEdge::Byte>(
                          RelocationBytes, RelocationBytes + Content->size()),
                      16, 8, Test.Endian),
          Graph.getSections()[3].Address);
    }
    if (!Test.Is64) {
      EXPECT_EQ(
          readInteger(Bytes, Graph.getSections()[3].FileOffset, 4, Test.Endian),
          Graph.getSections()[3].Address);
    }
    CheckedRelocation = true;
  }
  EXPECT_TRUE(CheckedRelocation);

  llvm::object::SectionRef HeaderStorage;
  const auto *HeaderSection =
      findSection(**Object, ".eh_frame_hdr", HeaderStorage);
  ASSERT_NE(HeaderSection, nullptr);
  EXPECT_EQ(llvm::object::ELFSectionRef(*HeaderSection).getFlags() &
                llvm::ELF::SHF_WRITE,
            0U);
  auto HeaderContent = HeaderSection->getContents();
  ASSERT_TRUE(static_cast<bool>(HeaderContent));
  const std::vector<WasmEdge::Byte> HeaderBytes(HeaderContent->bytes_begin(),
                                                HeaderContent->bytes_end());
  ASSERT_EQ(HeaderBytes.size(), 12U + EHFrameFDECount * 8U);
  EXPECT_EQ(HeaderBytes[0], 1);
  EXPECT_EQ(HeaderBytes[1], 0x1B);
  EXPECT_EQ(HeaderBytes[2], 0x03);
  EXPECT_EQ(HeaderBytes[3], 0x3B);
  EXPECT_EQ(readInteger(HeaderBytes, 8, 4, Test.Endian), EHFrameFDECount);
  uint64_t Previous = 0;
  for (size_t I = 0; I < EHFrameFDECount; ++I) {
    const auto HeaderAddress =
        static_cast<int64_t>(HeaderSection->getAddress());
    const uint64_t FunctionAddress = static_cast<uint64_t>(
        HeaderAddress + static_cast<int32_t>(readInteger(
                            HeaderBytes, 12 + I * 8, 4, Test.Endian)));
    const uint64_t FDEAddress = static_cast<uint64_t>(
        HeaderAddress + static_cast<int32_t>(readInteger(
                            HeaderBytes, 16 + I * 8, 4, Test.Endian)));
    EXPECT_EQ(FunctionAddress,
              getFDEFunctionAddress(Graph, ELFTextSection, 0, I));
    EXPECT_EQ(FDEAddress, Graph.getSections()[ELFEHFrameSection].Address +
                              getEHFrameFDEOffset(I));
    if (I != 0) {
      EXPECT_LT(Previous, FunctionAddress);
    }
    Previous = FunctionAddress;
  }
}

TEST(NativeWriterELFTest, LoadSegment) {
  // Test the load segments.
  //
  //   1.  Use the maximum page size of the target.
  //   2.  Keep the page ranges apart with a large alignment.
  //   3.  Reserve program headers for segments, not for sections.
  //   4.  Split a segment before zero-filled data with a large alignment.
  //   5.  Start a new segment for data after zero-filled data.
  //   6.  Reject an inconsistent placement.

  // Use the maximum page size of the target.
  {
    for (const auto &Test :
         {ELFCase{Target::ARM, Endianness::Little,
                  static_cast<uint16_t>(llvm::ELF::EM_ARM),
                  static_cast<uint32_t>(llvm::ELF::R_ARM_RELATIVE), false},
          ELFCase{Target::AArch64, Endianness::Little,
                  static_cast<uint16_t>(llvm::ELF::EM_AARCH64),
                  static_cast<uint32_t>(llvm::ELF::R_AARCH64_RELATIVE),
                  true}}) {
      auto Graph = makeELFGraph(Test);
      ASSERT_TRUE(ELFWriter::layout(Graph));
      Graph = pointFDEsAtText(Graph, Test.Endian);
      ASSERT_TRUE(applyRelocations(Graph));
      std::vector<WasmEdge::Byte> Bytes;
      Writer Output(Bytes);
      ASSERT_TRUE(ELFWriter::write(Graph, Output));

      const uint8_t Width = Test.Is64 ? 8 : 4;
      const uint64_t ProgramHeaderOffset =
          readInteger(Bytes, Test.Is64 ? 32 : 28, Width, Test.Endian);
      const uint16_t ProgramHeaderSize = static_cast<uint16_t>(
          readInteger(Bytes, Test.Is64 ? 54 : 42, 2, Test.Endian));
      const uint16_t ProgramHeaderCount = static_cast<uint16_t>(
          readInteger(Bytes, Test.Is64 ? 56 : 44, 2, Test.Endian));
      size_t LoadCount = 0;
      for (uint16_t I = 0; I < ProgramHeaderCount; ++I) {
        const uint64_t Header = ProgramHeaderOffset + I * ProgramHeaderSize;
        if (readInteger(Bytes, Header, 4, Test.Endian) != llvm::ELF::PT_LOAD) {
          continue;
        }
        ++LoadCount;
        const uint64_t FileOffset = readInteger(
            Bytes, Header + (Test.Is64 ? 8 : 4), Width, Test.Endian);
        const uint64_t Address = readInteger(
            Bytes, Header + (Test.Is64 ? 16 : 8), Width, Test.Endian);
        const uint64_t Alignment = readInteger(
            Bytes, Header + (Test.Is64 ? 48 : 28), Width, Test.Endian);
        EXPECT_EQ(Alignment, UINT64_C(65536))
            << getArchitectureName(Test.Architecture);
        EXPECT_EQ(FileOffset % Alignment, Address % Alignment);
      }
      EXPECT_GE(LoadCount, 3U);
    }
  }

  // Keep the page ranges apart with a large alignment.
  {
    for (const auto &Test :
         {ELFCase{Target::ARM, Endianness::Little,
                  static_cast<uint16_t>(llvm::ELF::EM_ARM),
                  static_cast<uint32_t>(llvm::ELF::R_ARM_RELATIVE), false},
          ELFCase{Target::AArch64, Endianness::Little,
                  static_cast<uint16_t>(llvm::ELF::EM_AARCH64),
                  static_cast<uint32_t>(llvm::ELF::R_AARCH64_RELATIVE),
                  true}}) {
      LinkGraph Graph(Test.Architecture, Test.Endian);
      ASSERT_TRUE(Graph.beginInput("over-aligned.o"));
      if (Test.Architecture == Target::ARM) {
        ASSERT_TRUE(Graph.setELFFlags(llvm::ELF::EF_ARM_EABI_VER5 |
                                      llvm::ELF::EF_ARM_ABI_FLOAT_HARD));
      }
      ASSERT_TRUE(Graph.addSection(
          Section{".text", SectionKind::Text, 16, 1, 0, 0, {0}}));
      ASSERT_TRUE(
          Graph.addSection(Section{".rodata.a", SectionKind::ReadOnly, 8, 8, 0,
                                   0, std::vector<WasmEdge::Byte>(8)}));
      constexpr uint64_t OverAlignment = UINT64_C(1) << 20;
      ASSERT_TRUE(Graph.addSection(Section{".rodata.z", SectionKind::ReadOnly,
                                           OverAlignment, 8, 0, 0,
                                           std::vector<WasmEdge::Byte>(8)}));
      ASSERT_TRUE(ELFWriter::layout(Graph));
      ASSERT_TRUE(applyRelocations(Graph));
      std::vector<WasmEdge::Byte> Bytes;
      Writer Output(Bytes);
      ASSERT_TRUE(ELFWriter::write(Graph, Output));

      const uint8_t Width = Test.Is64 ? 8 : 4;
      const uint64_t ProgramHeaderOffset =
          readInteger(Bytes, Test.Is64 ? 32 : 28, Width, Test.Endian);
      const uint16_t ProgramHeaderSize = static_cast<uint16_t>(
          readInteger(Bytes, Test.Is64 ? 54 : 42, 2, Test.Endian));
      const uint16_t ProgramHeaderCount = static_cast<uint16_t>(
          readInteger(Bytes, Test.Is64 ? 56 : 44, 2, Test.Endian));
      uint64_t PreviousRoundedEnd = 0;
      bool FoundOverAlignedLoad = false;
      for (uint16_t I = 0; I < ProgramHeaderCount; ++I) {
        const uint64_t Header = ProgramHeaderOffset + I * ProgramHeaderSize;
        if (readInteger(Bytes, Header, 4, Test.Endian) != llvm::ELF::PT_LOAD) {
          continue;
        }
        const uint64_t FileOffset = readInteger(
            Bytes, Header + (Test.Is64 ? 8 : 4), Width, Test.Endian);
        const uint64_t Address = readInteger(
            Bytes, Header + (Test.Is64 ? 16 : 8), Width, Test.Endian);
        const uint64_t MemorySize = readInteger(
            Bytes, Header + (Test.Is64 ? 40 : 20), Width, Test.Endian);
        const uint64_t Alignment = readInteger(
            Bytes, Header + (Test.Is64 ? 48 : 28), Width, Test.Endian);
        const uint64_t RoundedStart = Address & ~UINT64_C(65535);
        const uint64_t RoundedEnd =
            (Address + MemorySize + UINT64_C(65535)) & ~UINT64_C(65535);
        EXPECT_GE(RoundedStart, PreviousRoundedEnd)
            << getArchitectureName(Test.Architecture);
        EXPECT_EQ(FileOffset % Alignment, Address % Alignment);
        PreviousRoundedEnd = RoundedEnd;
        FoundOverAlignedLoad |= Alignment >= OverAlignment;
      }
      EXPECT_TRUE(FoundOverAlignedLoad);
    }
  }

  // Reserve program headers for segments, not for sections.
  {
    constexpr size_t SectionCount = 2000;
    LinkGraph Graph(Target::X86_64, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("many-sections.o"));
    for (size_t I = 0; I < SectionCount; ++I) {
      ASSERT_TRUE(Graph.addSection(Section{".text." + std::to_string(I),
                                           SectionKind::Text,
                                           16,
                                           1,
                                           0,
                                           0,
                                           {0xC3}}));
    }
    ASSERT_TRUE(ELFWriter::layout(Graph));
    EXPECT_LT(Graph.getSections().front().FileOffset, UINT64_C(4096));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(ELFWriter::write(Graph, Output));

    const auto ProgramOffset = readInteger(Bytes, 32, 8, Endianness::Little);
    const auto ProgramEntrySize = readInteger(Bytes, 54, 2, Endianness::Little);
    const auto ProgramCount = readInteger(Bytes, 56, 2, Endianness::Little);
    EXPECT_LT(ProgramCount, 32U);
    size_t LoadCount = 0;
    for (uint64_t I = 0; I < ProgramCount; ++I) {
      LoadCount +=
          readInteger(Bytes,
                      static_cast<size_t>(ProgramOffset + I * ProgramEntrySize),
                      4, Endianness::Little) == llvm::ELF::PT_LOAD;
    }
    EXPECT_LE(LoadCount, 4U);
  }

  // Split a segment before zero-filled data with a large alignment.
  {
    for (const auto &Test :
         {ELFCase{Target::X86_64, Endianness::Little,
                  static_cast<uint16_t>(llvm::ELF::EM_X86_64),
                  static_cast<uint32_t>(llvm::ELF::R_X86_64_RELATIVE), true},
          ELFCase{Target::ARM, Endianness::Little,
                  static_cast<uint16_t>(llvm::ELF::EM_ARM),
                  static_cast<uint32_t>(llvm::ELF::R_ARM_RELATIVE), false},
          ELFCase{Target::AArch64, Endianness::Little,
                  static_cast<uint16_t>(llvm::ELF::EM_AARCH64),
                  static_cast<uint32_t>(llvm::ELF::R_AARCH64_RELATIVE),
                  true}}) {
      const uint64_t Page = Test.Architecture == Target::X86_64
                                ? UINT64_C(0x1000)
                                : UINT64_C(0x10000);
      LinkGraph Graph(Test.Architecture, Test.Endian);
      ASSERT_TRUE(Graph.beginInput("over-aligned-bss.o"));
      if (Test.Architecture == Target::ARM) {
        ASSERT_TRUE(Graph.setELFFlags(llvm::ELF::EF_ARM_EABI_VER5 |
                                      llvm::ELF::EF_ARM_ABI_FLOAT_HARD));
      }
      ASSERT_TRUE(Graph.addSection(
          Section{".text", SectionKind::Text, 4, 4, 0, 0, {0, 0, 0, 0}}));
      ASSERT_TRUE(
          Graph.addSection(Section{".rodata", SectionKind::ReadOnly, Page, 16,
                                   0, 0, std::vector<WasmEdge::Byte>(16)}));
      ASSERT_TRUE(
          Graph.addSection(Section{".data", SectionKind::Data, 8, 16, 0, 0,
                                   std::vector<WasmEdge::Byte>(16)}));
      ASSERT_TRUE(
          Graph.addSection(Section{".bss", SectionKind::BSS, Page * 2, 8}));
      ASSERT_TRUE(ELFWriter::layout(Graph));
      ASSERT_TRUE(applyRelocations(Graph));
      std::vector<WasmEdge::Byte> Bytes;
      Writer Output(Bytes);
      auto Result = ELFWriter::write(Graph, Output);
      ASSERT_TRUE(Result) << getArchitectureName(Test.Architecture) << ": "
                          << Result.error().Message;

      const uint8_t Width = Test.Is64 ? 8 : 4;
      const uint64_t ProgramHeaderOffset =
          readInteger(Bytes, Test.Is64 ? 32 : 28, Width, Test.Endian);
      const uint16_t ProgramHeaderSize = static_cast<uint16_t>(
          readInteger(Bytes, Test.Is64 ? 54 : 42, 2, Test.Endian));
      const uint16_t ProgramHeaderCount = static_cast<uint16_t>(
          readInteger(Bytes, Test.Is64 ? 56 : 44, 2, Test.Endian));
      const auto &BSS = Graph.getSections().back();
      uint64_t PreviousFileEnd = 0;
      bool CoversBSS = false;
      for (uint16_t I = 0; I < ProgramHeaderCount; ++I) {
        const uint64_t Header = ProgramHeaderOffset + I * ProgramHeaderSize;
        if (readInteger(Bytes, Header, 4, Test.Endian) != llvm::ELF::PT_LOAD) {
          continue;
        }
        const uint64_t FileOffset = readInteger(
            Bytes, Header + (Test.Is64 ? 8 : 4), Width, Test.Endian);
        const uint64_t Address = readInteger(
            Bytes, Header + (Test.Is64 ? 16 : 8), Width, Test.Endian);
        const uint64_t FileSize = readInteger(
            Bytes, Header + (Test.Is64 ? 32 : 16), Width, Test.Endian);
        const uint64_t MemorySize = readInteger(
            Bytes, Header + (Test.Is64 ? 40 : 20), Width, Test.Endian);
        const uint64_t Alignment = readInteger(
            Bytes, Header + (Test.Is64 ? 48 : 28), Width, Test.Endian);
        EXPECT_EQ(FileOffset % Alignment, Address % Alignment)
            << getArchitectureName(Test.Architecture);
        EXPECT_LE(FileOffset + FileSize, Bytes.size())
            << getArchitectureName(Test.Architecture);
        if (FileSize != 0) {
          EXPECT_GE(FileOffset, PreviousFileEnd)
              << getArchitectureName(Test.Architecture);
          PreviousFileEnd = FileOffset + FileSize;
        }
        CoversBSS |= Alignment == Page * 2 && Address <= BSS.Address &&
                     BSS.Address + BSS.VirtualSize <= Address + MemorySize;
      }
      EXPECT_TRUE(CoversBSS) << getArchitectureName(Test.Architecture);
    }
  }

  // Start a new segment for data after zero-filled data.
  {
    LinkGraph Graph(Target::X86_64, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("data-after-bss.o"));
    ASSERT_TRUE(Graph.addSection(
        Section{".text", SectionKind::Text, 16, 4, 0, 0, {0xC3, 0, 0, 0}}));
    auto Data = Graph.addSection(Section{".data", SectionKind::Data, 8, 8, 0, 0,
                                         std::vector<WasmEdge::Byte>(8, 1)});
    auto BSS = Graph.addSection(Section{".bss", SectionKind::BSS, 8, 8});
    ASSERT_TRUE(Data && BSS);
    ASSERT_TRUE(ELFWriter::layout(Graph));
    ASSERT_TRUE(Graph.setSectionAddress(
        *Data, Graph.getSections()[*Data].Address + UINT64_C(0x10000)));
    ASSERT_TRUE(Graph.setSectionFileOffset(
        *Data, Graph.getSections()[*Data].FileOffset + UINT64_C(0x10000)));
    ASSERT_TRUE(
        Graph.setSectionFileOffset(*BSS, Graph.getSections()[*BSS].Address));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    auto Result = ELFWriter::write(Graph, Output);
    ASSERT_TRUE(Result) << Result.error().Message;
    const uint64_t ProgramHeaderOffset =
        readInteger(Bytes, 32, 8, Endianness::Little);
    const uint64_t ProgramHeaderCount =
        readInteger(Bytes, 56, 2, Endianness::Little);
    const uint64_t DataAddress = Graph.getSections()[*Data].Address;
    const uint64_t BSSAddress = Graph.getSections()[*BSS].Address;
    std::set<std::pair<uint64_t, uint64_t>> Loads;
    for (uint64_t I = 0; I < ProgramHeaderCount; ++I) {
      const uint64_t Offset = ProgramHeaderOffset + I * 56;
      if (readInteger(Bytes, Offset, 4, Endianness::Little) ==
          llvm::ELF::PT_LOAD) {
        Loads.emplace(readInteger(Bytes, Offset + 16, 8, Endianness::Little),
                      readInteger(Bytes, Offset + 32, 8, Endianness::Little));
      }
    }
    EXPECT_EQ(Loads.count({BSSAddress & ~UINT64_C(0xFFF), 0}), 1U);
    EXPECT_EQ(Loads.count({DataAddress, 8}), 1U);
    EXPECT_EQ(Bytes[static_cast<size_t>(Graph.getSections()[*Data].FileOffset)],
              1);
  }

  // Reject an inconsistent placement.
  {
    const auto MakeGraph = [] {
      LinkGraph Graph(Target::X86_64, Endianness::Little);
      EXPECT_TRUE(Graph.beginInput("placement.o"));
      EXPECT_TRUE(Graph.addSection(
          Section{".text.a", SectionKind::Text, 16, 4, 0, 0, {0xC3, 0, 0, 0}}));
      EXPECT_TRUE(Graph.addSection(
          Section{".text.b", SectionKind::Text, 16, 4, 0, 0, {0xC3, 0, 0, 0}}));
      EXPECT_TRUE(Graph.addSection(
          Section{".rodata", SectionKind::ReadOnly, 8, 4, 0, 0, {1, 2, 3, 4}}));
      EXPECT_TRUE(ELFWriter::layout(Graph));
      return Graph;
    };
    const auto Move = [](LinkGraph &Graph, SectionId Id, SectionId Base,
                         uint64_t Delta) {
      EXPECT_TRUE(Graph.setSectionAddress(
          Id, Graph.getSections()[Base].Address + Delta));
      EXPECT_TRUE(Graph.setSectionFileOffset(
          Id, Graph.getSections()[Base].FileOffset + Delta));
    };
    struct Case {
      std::function<void(LinkGraph &)> Mutate;
      std::string_view Message;
    };
    const std::array<Case, 6> Cases{{
        {[&](LinkGraph &Graph) { Move(Graph, 1, 0, 2); },
         "ELF sections overlap in a load segment"},
        {[](LinkGraph &Graph) {
           EXPECT_TRUE(Graph.setSectionAddress(0, UINT64_C(0x800)));
           EXPECT_TRUE(Graph.setSectionFileOffset(0, UINT64_C(0x800)));
         },
         "ELF load segments share a page"},
        {[&](LinkGraph &Graph) { Move(Graph, 2, 1, 8); },
         "ELF load segments share a page"},
        {[](LinkGraph &Graph) {
           EXPECT_TRUE(Graph.setSectionFileOffset(
               0, Graph.getSections()[0].Address + UINT64_C(16)));
         },
         "ELF section address precedes its offset"},
        {[](LinkGraph &Graph) {
           EXPECT_TRUE(Graph.setSectionAddress(
               0, Graph.getSections()[0].Address + UINT64_C(16)));
         },
         "ELF load segment is misaligned"},
        {[](LinkGraph &Graph) {
           EXPECT_TRUE(Graph.setSectionFileOffset(
               1, Graph.getSections()[1].FileOffset + UINT64_C(16)));
         },
         "ELF load segment is misaligned"},
    }};
    for (const auto &Test : Cases) {
      auto Graph = MakeGraph();
      Test.Mutate(Graph);
      ASSERT_TRUE(applyRelocations(Graph));
      std::vector<WasmEdge::Byte> Bytes;
      Writer Output(Bytes);
      auto Result = ELFWriter::write(Graph, Output);
      ASSERT_FALSE(Result);
      EXPECT_EQ(Result.error().Message, Test.Message);
      EXPECT_TRUE(Bytes.empty());
    }
  }
}

TEST(NativeWriterELFTest, InvalidRebase) {
  // Test rebases that the writer rejects.
  //
  //   1.  Reject a rebase in a read-only section.
  //   2.  Reject unsupported rebases and an invalid graph state.

  // Reject a rebase in a read-only section.
  {
    LinkGraph Graph(Target::X86_64, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("read-only-rebase.o"));
    auto Text = Graph.addSection(
        Section{".text", SectionKind::Text, 16, 1, 0, 0, {0xC3}});
    auto Rodata =
        Graph.addSection(Section{".rodata", SectionKind::ReadOnly, 8, 8, 0, 0,
                                 std::vector<WasmEdge::Byte>(8)});
    ASSERT_TRUE(Text && Rodata);
    auto TargetSymbol = Graph.addSymbol(
        Symbol{"target", *Text, 0, 1, false, std::nullopt, false});
    ASSERT_TRUE(TargetSymbol);
    ASSERT_TRUE(Graph.addRelocation(
        Relocation{*Rodata, 0, llvm::ELF::R_X86_64_64, *TargetSymbol, 0, false,
                   ObjectFormat::ELF, 8}));
    ASSERT_TRUE(Graph.getRebases().empty());
    ASSERT_TRUE(ELFWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    ASSERT_EQ(Graph.getRebases().size(), 1U);

    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    auto Result = ELFWriter::write(Graph, Output);
    ASSERT_FALSE(Result);
    EXPECT_NE(Result.error().Message.find("non-writable"), std::string::npos);
    EXPECT_EQ(Result.error().Section, *Rodata);
    EXPECT_EQ(Result.error().SectionName, ".rodata");
    EXPECT_EQ(Result.error().Offset, 0U);
    EXPECT_EQ(Result.error().RelocationType, llvm::ELF::R_X86_64_64);
    EXPECT_EQ(Result.error().Kind, DiagnosticKind::Unsupported);
    EXPECT_TRUE(Bytes.empty());
  }

  // Reject unsupported rebases and an invalid graph state.
  {
    const ELFCase Test{Target::X86_64, Endianness::Little,
                       static_cast<uint16_t>(llvm::ELF::EM_X86_64),
                       static_cast<uint32_t>(llvm::ELF::R_X86_64_RELATIVE),
                       true};
    auto Graph = makeELFGraph(Test);
    ASSERT_TRUE(ELFWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    auto &RebaseValue =
        const_cast<std::vector<Rebase> &>(Graph.getRebases())[0];
    RebaseValue.Width = 4;
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    EXPECT_FALSE(ELFWriter::write(Graph, Output));
    EXPECT_TRUE(Bytes.empty());

    LinkGraph WrongEndian(Target::X86_64, Endianness::Big);
    ASSERT_TRUE(WrongEndian.beginInput("wrong.o"));
    ASSERT_TRUE(WrongEndian.addSection(
        Section{".text", SectionKind::Text, 1, 1, 0, 0, {0}}));
    EXPECT_FALSE(ELFWriter::layout(WrongEndian));
  }
}

TEST(NativeWriterELFTest, ZeroFilledContent) {
  // Test zero-filled content.
  //
  //   1.  Count a large .bss in memory but not in the file.
  //   2.  Keep the headers of an image with zero-filled sections only.
  //   3.  Fill the file range of a section with short content.

  // Count a large .bss in memory but not in the file.
  {
    constexpr uint64_t BSSSize = UINT64_C(4) * 1024 * 1024;
    LinkGraph Graph(Target::X86_64, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("large-bss.o"));
    ASSERT_TRUE(Graph.addSection(
        Section{".text", SectionKind::Text, 16, 1, 0, 0, {0xC3}}));
    ASSERT_TRUE(Graph.addSection(Section{".data", SectionKind::Data, 8, 8, 0, 0,
                                         std::vector<WasmEdge::Byte>(8)}));
    auto BSS =
        Graph.addSection(Section{".bss", SectionKind::BSS, 4096, BSSSize});
    ASSERT_TRUE(BSS);
    ASSERT_TRUE(ELFWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(ELFWriter::write(Graph, Output));
    EXPECT_LT(Bytes.size(), 128U * 1024U);

    auto Object =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                            Bytes.size()),
            "large-bss.so"));
    ASSERT_TRUE(static_cast<bool>(Object))
        << llvm::toString(Object.takeError());
    llvm::object::SectionRef Storage;
    const auto *BSSSection = findSection(**Object, ".bss", Storage);
    ASSERT_NE(BSSSection, nullptr);
    EXPECT_EQ(llvm::object::ELFSectionRef(*BSSSection).getType(),
              llvm::ELF::SHT_NOBITS);
    llvm::object::SectionRef DynamicStorage;
    const auto *DynamicSection =
        findSection(**Object, ".dynamic", DynamicStorage);
    ASSERT_NE(DynamicSection, nullptr);
    llvm::object::SectionRef DataStorage;
    const auto *DataSection = findSection(**Object, ".data", DataStorage);
    ASSERT_NE(DataSection, nullptr);
    llvm::object::SectionRef DynStrStorage;
    const auto *DynStrSection = findSection(**Object, ".dynstr", DynStrStorage);
    ASSERT_NE(DynStrSection, nullptr);

    const uint64_t ProgramHeaderOffset =
        readInteger(Bytes, 32, 8, Endianness::Little);
    const uint16_t ProgramHeaderSize =
        static_cast<uint16_t>(readInteger(Bytes, 54, 2, Endianness::Little));
    const uint16_t ProgramHeaderCount =
        static_cast<uint16_t>(readInteger(Bytes, 56, 2, Endianness::Little));
    const uint64_t SectionHeaderOffset =
        readInteger(Bytes, 40, 8, Endianness::Little);
    const uint64_t DynamicFileOffset = readInteger(
        Bytes, SectionHeaderOffset + DynamicSection->getIndex() * 64 + 24, 8,
        Endianness::Little);
    const auto SectionOffset = [&](const llvm::object::SectionRef &Section) {
      return readInteger(Bytes,
                         SectionHeaderOffset + Section.getIndex() * 64 + 24, 8,
                         Endianness::Little);
    };
    const uint64_t DataFileOffset = SectionOffset(*DataSection);
    const uint64_t BSSFileOffset = SectionOffset(*BSSSection);
    const uint64_t DynStrFileOffset = SectionOffset(*DynStrSection);
    const uint64_t DataFileEnd = DataFileOffset + DataSection->getSize();
    EXPECT_GE(BSSFileOffset, DataFileEnd);
    EXPECT_GE(DynStrFileOffset, DataFileEnd);
    EXPECT_LT(DynStrFileOffset, DataFileEnd + 8);
    EXPECT_EQ(DynStrFileOffset % 4096, DynStrSection->getAddress() % 4096);
    EXPECT_GE(DynStrSection->getAddress(),
              BSSSection->getAddress() + BSSSection->getSize());
    EXPECT_LT(DynStrFileOffset, DynStrSection->getAddress());
    bool FoundBSSLoad = false;
    bool FoundDynamic = false;
    for (uint16_t I = 0; I < ProgramHeaderCount; ++I) {
      const uint64_t Header = ProgramHeaderOffset + I * ProgramHeaderSize;
      const uint64_t Type = readInteger(Bytes, Header, 4, Endianness::Little);
      if (Type == llvm::ELF::PT_DYNAMIC) {
        FoundDynamic = true;
        EXPECT_EQ(readInteger(Bytes, Header + 8, 8, Endianness::Little),
                  DynamicFileOffset);
        EXPECT_EQ(readInteger(Bytes, Header + 16, 8, Endianness::Little),
                  DynamicSection->getAddress());
      }
      if (Type != llvm::ELF::PT_LOAD) {
        continue;
      }
      const uint64_t FileOffset =
          readInteger(Bytes, Header + 8, 8, Endianness::Little);
      const uint64_t Address =
          readInteger(Bytes, Header + 16, 8, Endianness::Little);
      const uint64_t FileSize =
          readInteger(Bytes, Header + 32, 8, Endianness::Little);
      const uint64_t MemorySize =
          readInteger(Bytes, Header + 40, 8, Endianness::Little);
      const uint64_t Alignment =
          readInteger(Bytes, Header + 48, 8, Endianness::Little);
      EXPECT_EQ(FileOffset % Alignment, Address % Alignment);
      if (BSSSection->getAddress() >= Address &&
          BSSSection->getAddress() < Address + MemorySize) {
        FoundBSSLoad = true;
        EXPECT_EQ(FileOffset + FileSize,
                  DataFileOffset + DataSection->getSize());
        EXPECT_EQ(Address + MemorySize,
                  BSSSection->getAddress() + BSSSection->getSize());
        EXPECT_EQ(MemorySize - FileSize,
                  BSSSize + BSSSection->getAddress() - (Address + FileSize));
        EXPECT_LE(FileOffset + FileSize, DynStrFileOffset);
      }
    }
    EXPECT_TRUE(FoundBSSLoad);
    EXPECT_TRUE(FoundDynamic);
  }

  // Keep the headers of an image with zero-filled sections only.
  {
    LinkGraph Graph(Target::X86_64, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("bss-only.o"));
    ASSERT_TRUE(Graph.addSection(Section{".bss", SectionKind::BSS, 16, 64}));
    ASSERT_TRUE(ELFWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(ELFWriter::write(Graph, Output));
    ASSERT_GE(Bytes.size(), 4U);
    EXPECT_TRUE(std::equal(Bytes.begin(), Bytes.begin() + 4,
                           "\x7f"
                           "ELF"));
    auto Object =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                            Bytes.size()),
            "bss-only.so"));
    ASSERT_TRUE(static_cast<bool>(Object))
        << llvm::toString(Object.takeError());
    llvm::object::SectionRef Storage;
    const auto *DynStr = findSection(**Object, ".dynstr", Storage);
    ASSERT_NE(DynStr, nullptr);
    const uint64_t SectionHeaderOffset =
        readInteger(Bytes, 40, 8, Endianness::Little);
    const uint64_t ProgramHeaderCount =
        readInteger(Bytes, 56, 2, Endianness::Little);
    const uint64_t DynStrOffset =
        readInteger(Bytes, SectionHeaderOffset + DynStr->getIndex() * 64 + 24,
                    8, Endianness::Little);
    EXPECT_GE(DynStrOffset, 64U + ProgramHeaderCount * 56U);
  }

  // Fill the file range of a section with short content.
  {
    LinkGraph Graph(Target::X86_64, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("short-progbits.o"));
    ASSERT_TRUE(Graph.addSection(
        Section{".text", SectionKind::Text, 16, 1, 0, 0, {0xC3}}));
    auto Short = Graph.addSection(
        Section{".data.a", SectionKind::Data, 1, 16, 0, 0, {1, 2, 3, 4}});
    auto Following = Graph.addSection(
        Section{".data.b", SectionKind::Data, 1, 4, 0, 0, {5, 6, 7, 8}});
    ASSERT_TRUE(Short && Following);
    ASSERT_TRUE(ELFWriter::layout(Graph));
    EXPECT_EQ(Graph.getSections()[*Following].FileOffset,
              Graph.getSections()[*Short].FileOffset +
                  Graph.getSections()[*Short].VirtualSize);
    ASSERT_TRUE(applyRelocations(Graph));

    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(ELFWriter::write(Graph, Output));
    auto Object =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                            Bytes.size()),
            "short-progbits.so"));
    ASSERT_TRUE(static_cast<bool>(Object))
        << llvm::toString(Object.takeError());
    llvm::object::SectionRef ShortStorage;
    const auto *ShortSection = findSection(**Object, ".data.a", ShortStorage);
    ASSERT_NE(ShortSection, nullptr);
    llvm::object::SectionRef FollowingStorage;
    const auto *FollowingSection =
        findSection(**Object, ".data.b", FollowingStorage);
    ASSERT_NE(FollowingSection, nullptr);
    llvm::object::SectionRef DynStrStorage;
    const auto *DynStrSection = findSection(**Object, ".dynstr", DynStrStorage);
    ASSERT_NE(DynStrSection, nullptr);

    const uint64_t SectionHeaderOffset =
        readInteger(Bytes, 40, 8, Endianness::Little);
    const auto SectionOffset = [&](const llvm::object::SectionRef &Section) {
      return readInteger(Bytes,
                         SectionHeaderOffset + Section.getIndex() * 64 + 24, 8,
                         Endianness::Little);
    };
    const uint64_t ShortOffset = SectionOffset(*ShortSection);
    const uint64_t FollowingOffset = SectionOffset(*FollowingSection);
    const uint64_t DynStrOffset = SectionOffset(*DynStrSection);
    EXPECT_EQ(FollowingOffset, ShortOffset + ShortSection->getSize());
    EXPECT_GE(DynStrOffset, FollowingOffset + FollowingSection->getSize());
    ASSERT_LE(ShortOffset + ShortSection->getSize(), Bytes.size());
    EXPECT_EQ(std::vector<WasmEdge::Byte>(
                  Bytes.begin() + static_cast<std::ptrdiff_t>(ShortOffset),
                  Bytes.begin() + static_cast<std::ptrdiff_t>(ShortOffset + 4)),
              (std::vector<WasmEdge::Byte>{1, 2, 3, 4}));
    EXPECT_TRUE(std::all_of(
        Bytes.begin() + static_cast<std::ptrdiff_t>(ShortOffset + 4),
        Bytes.begin() +
            static_cast<std::ptrdiff_t>(ShortOffset + ShortSection->getSize()),
        [](WasmEdge::Byte Value) { return Value == 0; }));
    EXPECT_EQ(
        std::vector<WasmEdge::Byte>(
            Bytes.begin() + static_cast<std::ptrdiff_t>(FollowingOffset),
            Bytes.begin() + static_cast<std::ptrdiff_t>(FollowingOffset + 4)),
        (std::vector<WasmEdge::Byte>{5, 6, 7, 8}));
  }
}

uint32_t getAbsoluteRebaseType(Target Architecture) {
  switch (Architecture) {
  case Target::ARM:
    return llvm::ELF::R_ARM_ABS32;
  case Target::X86_64:
    return llvm::ELF::R_X86_64_64;
  case Target::AArch64:
    return llvm::ELF::R_AARCH64_ABS64;
  case Target::RISCV64:
    return llvm::ELF::R_RISCV_64;
  case Target::S390X:
    return llvm::ELF::R_390_64;
  }
  return 0;
}

TEST_P(NativeWriterELFTest, ValidatesRebaseTypes) {
  const auto &Test = GetParam();
  const std::array<std::function<void(Rebase &)>, 4> Mutations{
      {[&](Rebase &Value) {
         Value.Type = getAbsoluteRebaseType(Test.Architecture);
       },
       [&](Rebase &Value) { Value.Type = Test.RelativeType; },
       [](Rebase &Value) { Value.Type = UINT32_C(0xFFFF); },
       [](Rebase &Value) { Value.Format = ObjectFormat::COFF; }}};
  for (size_t I = 0; I < Mutations.size(); ++I) {
    SCOPED_TRACE(I);
    auto Graph = makeELFGraph(Test);
    ASSERT_TRUE(ELFWriter::layout(Graph));
    Graph = pointFDEsAtText(Graph, Test.Endian);
    ASSERT_TRUE(applyRelocations(Graph));
    Mutations[I](const_cast<std::vector<Rebase> &>(Graph.getRebases())[0]);
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    auto Result = ELFWriter::write(Graph, Output);
    if (I < 2) {
      EXPECT_TRUE(Result);
      EXPECT_FALSE(Bytes.empty());
    } else {
      ASSERT_FALSE(Result);
      EXPECT_EQ(Result.error().Message, "unsupported ELF rebase");
      EXPECT_TRUE(Bytes.empty());
    }
  }
}

INSTANTIATE_TEST_SUITE_P(
    Architectures, NativeWriterELFTest,
    testing::Values(
        ELFCase{Target::ARM, Endianness::Little,
                static_cast<uint16_t>(llvm::ELF::EM_ARM),
                static_cast<uint32_t>(llvm::ELF::R_ARM_RELATIVE), false},
        ELFCase{Target::X86_64, Endianness::Little,
                static_cast<uint16_t>(llvm::ELF::EM_X86_64),
                static_cast<uint32_t>(llvm::ELF::R_X86_64_RELATIVE), true},
        ELFCase{Target::AArch64, Endianness::Little,
                static_cast<uint16_t>(llvm::ELF::EM_AARCH64),
                static_cast<uint32_t>(llvm::ELF::R_AARCH64_RELATIVE), true},
        ELFCase{Target::RISCV64, Endianness::Little,
                static_cast<uint16_t>(llvm::ELF::EM_RISCV),
                static_cast<uint32_t>(llvm::ELF::R_RISCV_RELATIVE), true},
        ELFCase{Target::S390X, Endianness::Big,
                static_cast<uint16_t>(llvm::ELF::EM_S390),
                static_cast<uint32_t>(llvm::ELF::R_390_RELATIVE), true}),
    elfCaseName);

TEST(NativeWriterELFTest, ExportsThumbFunctionWithStateBit) {
  LinkGraph Graph(Target::ARM, Endianness::Little);
  ASSERT_TRUE(Graph.beginInput("thumb.o"));
  ASSERT_TRUE(Graph.setELFFlags(llvm::ELF::EF_ARM_EABI_VER5 |
                                llvm::ELF::EF_ARM_ABI_FLOAT_HARD));
  auto Text = Graph.addSection(
      Section{".text", SectionKind::Text, 4, 2, 0, 0, {0x70, 0x47}});
  auto Exidx = Graph.addSection(Section{".ARM.exidx",
                                        SectionKind::Unwind,
                                        4,
                                        8,
                                        0,
                                        0,
                                        {0, 0, 0, 0, 1, 0, 0, 0},
                                        SectionPurpose::ARMExidx,
                                        0,
                                        *Text});
  ASSERT_TRUE(Text && Exidx);
  ASSERT_TRUE(Graph.addSymbol(
      Symbol{"thumb", *Text, 0, 2, true, std::nullopt, true, true}));
  ASSERT_TRUE(ELFWriter::layout(Graph));
  ASSERT_EQ(Graph.getSections()[*Text].Address & 1, 0U);
  ASSERT_TRUE(applyRelocations(Graph));

  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  ASSERT_TRUE(ELFWriter::write(Graph, Output));
  auto Object =
      llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
          llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                          Bytes.size()),
          "thumb.so"));
  ASSERT_TRUE(static_cast<bool>(Object));
  const auto *ELF = llvm::dyn_cast<llvm::object::ELFObjectFileBase>(&**Object);
  ASSERT_NE(ELF, nullptr);
  bool Found = false;
  llvm::object::SectionRef DynamicSymbols;
  const auto *DynamicSymbolSection =
      findSection(**Object, ".dynsym", DynamicSymbols);
  ASSERT_NE(DynamicSymbolSection, nullptr);
  auto DynamicSymbolContent = DynamicSymbolSection->getContents();
  ASSERT_TRUE(static_cast<bool>(DynamicSymbolContent));
  ASSERT_EQ(DynamicSymbolContent->size(), 32U);
  for (const auto &Symbol : ELF->getDynamicSymbolIterators()) {
    auto Name = Symbol.getName();
    ASSERT_TRUE(static_cast<bool>(Name));
    if (*Name != "thumb") {
      continue;
    }
    const std::vector<WasmEdge::Byte> Content(
        DynamicSymbolContent->bytes_begin(), DynamicSymbolContent->bytes_end());
    EXPECT_EQ(readInteger(Content, 16 + 4, 4, Endianness::Little),
              Graph.getSections()[*Text].Address | UINT64_C(1));
    Found = true;
  }
  EXPECT_TRUE(Found);
}

std::vector<WasmEdge::Byte>
makeCustomEHFrame(std::string_view Augmentation,
                  const std::vector<WasmEdge::Byte> &AugmentationData,
                  const std::vector<WasmEdge::Byte> &FDEBody) {
  std::vector<WasmEdge::Byte> Bytes(8);
  Bytes.push_back(1);
  Bytes.insert(Bytes.end(), Augmentation.begin(), Augmentation.end());
  Bytes.insert(Bytes.end(), {0, 1, 0x78, 16});
  Bytes.push_back(static_cast<WasmEdge::Byte>(AugmentationData.size()));
  Bytes.insert(Bytes.end(), AugmentationData.begin(), AugmentationData.end());
  writeInteger(Bytes, 0, Bytes.size() - 4, 4, Endianness::Little);
  if (!FDEBody.empty()) {
    const size_t FDE = Bytes.size();
    Bytes.resize(FDE + 8);
    Bytes.insert(Bytes.end(), FDEBody.begin(), FDEBody.end());
    writeInteger(Bytes, FDE, Bytes.size() - FDE - 4, 4, Endianness::Little);
    writeInteger(Bytes, FDE + 4, FDE + 4, 4, Endianness::Little);
  }
  Bytes.resize(Bytes.size() + 4);
  return Bytes;
}

struct TextField {
  size_t Offset;
  uint8_t Width;
};

LinkExpect<void> writeELFWithEHFrame(std::vector<WasmEdge::Byte> EH,
                                     std::vector<WasmEdge::Byte> &Bytes,
                                     std::optional<TextField> Field = {},
                                     uint64_t TextSize = 4) {
  LinkGraph Graph(Target::X86_64, Endianness::Little);
  EXPECT_TRUE(Graph.beginInput("custom-eh.o"));
  std::vector<WasmEdge::Byte> Text(TextSize);
  Text[0] = 0xC3;
  EXPECT_TRUE(Graph.addSection(Section{".text", SectionKind::Text, 16, TextSize,
                                       0, 0, std::move(Text)}));
  const uint64_t Size = EH.size();
  EXPECT_TRUE(
      Graph.addSection(Section{".eh_frame", SectionKind::Unwind, 8, Size, 0, 0,
                               std::move(EH), SectionPurpose::EHFrame}));
  EXPECT_TRUE(ELFWriter::layout(Graph));
  if (Field) {
    const uint64_t FieldAddress =
        Graph.getSections()[1].Address + Field->Offset;
    const uint64_t Delta = Graph.getSections()[0].Address - FieldAddress;
    Graph = rebuildWithSectionContent(Graph, 1, [&](auto &Content) {
      writeInteger(Content, Field->Offset, Delta, Field->Width,
                   Endianness::Little);
    });
  }
  EXPECT_TRUE(applyRelocations(Graph));
  Writer Output(Bytes);
  return ELFWriter::write(Graph, Output);
}

TEST(NativeWriterELFTest, EHFrameHeader) {
  // Test the .eh_frame_hdr section.
  //
  //   1.  Write no header without an EH frame.
  //   2.  Index the records of several EH frame sections.
  //   3.  Align the generated header.
  //   4.  Decode the pointer encodings.

  // Write no header without an EH frame.
  {
    LinkGraph Graph(Target::X86_64, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("no-eh.o"));
    ASSERT_TRUE(Graph.addSection(
        Section{".text", SectionKind::Text, 16, 1, 0, 0, {0xC3}}));
    ASSERT_TRUE(ELFWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(ELFWriter::write(Graph, Output));
    auto Object =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                            Bytes.size()),
            "no-eh.so"));
    ASSERT_TRUE(static_cast<bool>(Object));
    llvm::object::SectionRef Storage;
    EXPECT_EQ(findSection(**Object, ".eh_frame_hdr", Storage), nullptr);
    const uint64_t ProgramHeaderOffset =
        readInteger(Bytes, 32, 8, Endianness::Little);
    const uint16_t ProgramHeaderSize =
        static_cast<uint16_t>(readInteger(Bytes, 54, 2, Endianness::Little));
    const uint16_t ProgramHeaderCount =
        static_cast<uint16_t>(readInteger(Bytes, 56, 2, Endianness::Little));
    for (uint16_t I = 0; I < ProgramHeaderCount; ++I) {
      EXPECT_NE(readInteger(Bytes, ProgramHeaderOffset + I * ProgramHeaderSize,
                            4, Endianness::Little),
                llvm::ELF::PT_GNU_EH_FRAME);
    }
  }

  // Index the records of several EH frame sections.
  {
    LinkGraph Graph(Target::X86_64, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("multiple-eh.o"));
    auto Text = Graph.addSection(Section{".text",
                                         SectionKind::Text,
                                         16,
                                         8,
                                         0,
                                         0,
                                         {0xC3, 0, 0xC3, 0, 0xC3, 0, 0xC3}});
    ASSERT_TRUE(Text);
    std::array<SectionId, 2> EHSections{};
    for (size_t I = 0; I < EHSections.size(); ++I) {
      auto EH = Graph.addSection(makeEHFrameSection(
          ".eh_frame." + std::to_string(I), Endianness::Little));
      ASSERT_TRUE(EH);
      EHSections[I] = *EH;
    }
    ASSERT_TRUE(ELFWriter::layout(Graph));
    for (size_t SectionIndex = 0; SectionIndex < EHSections.size();
         ++SectionIndex) {
      Graph = pointFDEsAtText(Graph, Endianness::Little, *Text,
                              EHSections[SectionIndex],
                              SectionIndex * EHFrameFDECount * EHFrameFDERange);
    }
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(ELFWriter::write(Graph, Output));
    auto Object =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                            Bytes.size()),
            "multiple-eh.so"));
    ASSERT_TRUE(static_cast<bool>(Object));
    llvm::object::SectionRef Storage;
    const auto *Header = findSection(**Object, ".eh_frame_hdr", Storage);
    ASSERT_NE(Header, nullptr);
    auto Content = Header->getContents();
    ASSERT_TRUE(static_cast<bool>(Content));
    const std::vector<WasmEdge::Byte> HeaderBytes(Content->bytes_begin(),
                                                  Content->bytes_end());
    const size_t FDECount = EHSections.size() * EHFrameFDECount;
    EXPECT_EQ(readInteger(HeaderBytes, 8, 4, Endianness::Little), FDECount);
    EXPECT_EQ(HeaderBytes.size(), 12U + FDECount * 8U);
  }

  // Align the generated header.
  {
    LinkGraph Graph(Target::X86_64, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("odd-end.o"));
    auto Text =
        Graph.addSection(Section{".text", SectionKind::Text, 16, 8, 0, 0,
                                 std::vector<WasmEdge::Byte>(8, 0xC3)});
    auto EH =
        Graph.addSection(makeEHFrameSection(".eh_frame", Endianness::Little));
    auto Data = Graph.addSection(
        Section{".data", SectionKind::Data, 1, 3, 0, 0, {1, 2, 3}});
    ASSERT_TRUE(Text && EH && Data);
    ASSERT_TRUE(ELFWriter::layout(Graph));
    Graph = pointFDEsAtText(Graph, Endianness::Little, *Text, *EH);
    const auto &DataSection = Graph.getSections()[*Data];
    ASSERT_NE((DataSection.FileOffset + DataSection.VirtualSize) % 4, 0U);
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(ELFWriter::write(Graph, Output));
    auto Object =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                            Bytes.size()),
            "odd-end.so"));
    ASSERT_TRUE(static_cast<bool>(Object))
        << llvm::toString(Object.takeError());
    llvm::object::SectionRef Storage;
    const auto *Header = findSection(**Object, ".eh_frame_hdr", Storage);
    ASSERT_NE(Header, nullptr);
    const uint64_t SectionHeaderOffset =
        readInteger(Bytes, 40, 8, Endianness::Little);
    const uint64_t HeaderOffset =
        readInteger(Bytes, SectionHeaderOffset + Header->getIndex() * 64 + 24,
                    8, Endianness::Little);
    EXPECT_EQ(Header->getAddress() % 4, 0U);
    EXPECT_EQ(HeaderOffset % 4, 0U);
  }

  // Decode the pointer encodings.
  {
    const std::vector<std::vector<WasmEdge::Byte>> Frames{
        makeCustomEHFrame("zR", {0x1A}, {0, 0, 2, 0, 0, 0, 0}),
        makeCustomEHFrame("zR", {0x1C},
                          {0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0}),
        makeCustomEHFrame("zLR", {0x1B, 0x1B},
                          {0, 0, 0, 0, 2, 0, 0, 0, 4, 0, 0, 0, 0}),
        [] {
          auto Frame =
              makeCustomEHFrame("zR", {0x1B}, {0, 0, 0, 0, 2, 0, 0, 0, 0});
          Frame.resize(Frame.size() + 4);
          return Frame;
        }(),
        [] {
          auto Frame = makeCustomEHFrame(
              "zLR", {0x1B, 0x1B}, {0, 0, 0, 0, 2, 0, 0, 0, 4, 0, 0, 0, 0});
          const size_t LSDA =
              readInteger(Frame, 0, 4, Endianness::Little) + 4 + 8 + 4 + 4 + 1;
          writeInteger(Frame, LSDA,
                       static_cast<uint64_t>(-static_cast<int64_t>(LSDA)), 4,
                       Endianness::Little);
          return Frame;
        }(),
        [] {
          auto Frame =
              makeCustomEHFrame("zR", {0x1B}, {0, 0, 0, 0, 2, 0, 0, 0, 0});
          Frame[14] = 0x80;
          return Frame;
        }(),
    };
    const std::array<uint8_t, 6> Widths{2, 8, 4, 4, 4, 4};
    for (size_t I = 0; I < Frames.size(); ++I) {
      SCOPED_TRACE(I);
      std::vector<WasmEdge::Byte> Bytes;
      const size_t Field =
          readInteger(Frames[I], 0, 4, Endianness::Little) + 4 + 8;
      ASSERT_TRUE(
          writeELFWithEHFrame(Frames[I], Bytes, TextField{Field, Widths[I]}));
      auto Object =
          llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
              llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                              Bytes.size()),
              "encoded-eh.so"));
      ASSERT_TRUE(static_cast<bool>(Object));
      llvm::object::SectionRef Storage;
      const auto *Header = findSection(**Object, ".eh_frame_hdr", Storage);
      ASSERT_NE(Header, nullptr);
      auto Content = Header->getContents();
      ASSERT_TRUE(static_cast<bool>(Content));
      const std::vector<WasmEdge::Byte> HeaderBytes(Content->bytes_begin(),
                                                    Content->bytes_end());
      EXPECT_EQ(readInteger(HeaderBytes, 8, 4, Endianness::Little), 1U);
      llvm::object::SectionRef TextStorage;
      const auto *Text = findSection(**Object, ".text", TextStorage);
      ASSERT_NE(Text, nullptr);
      const uint64_t Function = Text->getAddress();
      EXPECT_EQ(readInteger(HeaderBytes, 12, 4, Endianness::Little),
                static_cast<uint32_t>(Function - Header->getAddress()));
    }
  }
}

TEST(NativeWriterELFTest, ARMExidx) {
  // Test the ARM exception index table.
  //
  //   1.  Write the table and the hard-float flag.
  //   2.  Keep the linked sections and use one segment.
  //   3.  Write no program header for an empty table.
  //   4.  Reject malformed content.
  //   5.  Reject content in an empty table.
  //   6.  Reject tables that are not contiguous.

  // Write the table and the hard-float flag.
  {
    LinkGraph Graph(Target::ARM, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("arm.o"));
    ASSERT_TRUE(Graph.setELFFlags(llvm::ELF::EF_ARM_EABI_VER5 |
                                  llvm::ELF::EF_ARM_ABI_FLOAT_HARD));
    auto Text = Graph.addSection(
        Section{".text", SectionKind::Text, 4, 4, 0, 0, {0, 0, 0, 0}});
    auto Exidx = Graph.addSection(Section{".ARM.exidx",
                                          SectionKind::Unwind,
                                          4,
                                          8,
                                          0,
                                          0,
                                          {0, 0, 0, 0, 1, 0, 0, 0},
                                          SectionPurpose::ARMExidx,
                                          0,
                                          *Text});
    ASSERT_TRUE(Text && Exidx);
    ASSERT_TRUE(ELFWriter::layout(Graph));
    ASSERT_TRUE(Graph.setSectionAddress(
        *Exidx, Graph.getSections()[*Exidx].Address + UINT64_C(65536)));
    ASSERT_NE(Graph.getSections()[*Exidx].FileOffset,
              Graph.getSections()[*Exidx].Address);
    ASSERT_TRUE(applyRelocations(Graph));
    const auto ExidxContent = Graph.getSections()[*Exidx].Content;
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(ELFWriter::write(Graph, Output));
    if (const char *Fixture = std::getenv("WASMEDGE_ARM_ELF_FIXTURE")) {
      std::ofstream File(Fixture, std::ios_base::binary);
      File.write(reinterpret_cast<const char *>(Bytes.data()),
                 static_cast<std::streamsize>(Bytes.size()));
      ASSERT_TRUE(File);
    }
    EXPECT_EQ(readInteger(Bytes, 36, 4, Endianness::Little),
              llvm::ELF::EF_ARM_EABI_VER5 | llvm::ELF::EF_ARM_ABI_FLOAT_HARD);

    auto Object =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                            Bytes.size()),
            "arm.so"));
    ASSERT_TRUE(static_cast<bool>(Object));
    llvm::object::SectionRef ExidxStorage;
    const auto *ExidxSection =
        findSection(**Object, ".ARM.exidx", ExidxStorage);
    ASSERT_NE(ExidxSection, nullptr);
    const llvm::object::ELFSectionRef ELFExidx(*ExidxSection);
    EXPECT_EQ(ELFExidx.getType(), llvm::ELF::SHT_ARM_EXIDX);
    EXPECT_EQ(ELFExidx.getFlags(),
              llvm::ELF::SHF_ALLOC | llvm::ELF::SHF_LINK_ORDER);
    const uint64_t SectionHeaderOffset =
        readInteger(Bytes, 32, 4, Endianness::Little);
    const uint64_t ExidxHeader =
        SectionHeaderOffset + ExidxSection->getIndex() * 40;
    EXPECT_EQ(readInteger(Bytes, ExidxHeader + 24, 4, Endianness::Little), 1U);
    auto Content = ExidxSection->getContents();
    ASSERT_TRUE(static_cast<bool>(Content));
    EXPECT_EQ(std::vector<WasmEdge::Byte>(Content->bytes_begin(),
                                          Content->bytes_end()),
              ExidxContent);
    const uint64_t ProgramHeaderOffset =
        readInteger(Bytes, 28, 4, Endianness::Little);
    const uint16_t ProgramHeaderSize =
        static_cast<uint16_t>(readInteger(Bytes, 42, 2, Endianness::Little));
    const uint16_t ProgramHeaderCount =
        static_cast<uint16_t>(readInteger(Bytes, 44, 2, Endianness::Little));
    bool HasExidx = false;
    for (uint16_t I = 0; I < ProgramHeaderCount; ++I) {
      const uint64_t Offset = ProgramHeaderOffset + I * ProgramHeaderSize;
      if (readInteger(Bytes, Offset, 4, Endianness::Little) ==
          llvm::ELF::PT_ARM_EXIDX) {
        HasExidx = true;
        EXPECT_EQ(readInteger(Bytes, Offset + 4, 4, Endianness::Little),
                  Graph.getSections()[*Exidx].FileOffset);
        EXPECT_EQ(readInteger(Bytes, Offset + 8, 4, Endianness::Little),
                  Graph.getSections()[*Exidx].Address);
        EXPECT_EQ(readInteger(Bytes, Offset + 16, 4, Endianness::Little),
                  ExidxSection->getSize());
        EXPECT_EQ(readInteger(Bytes, Offset + 20, 4, Endianness::Little),
                  ExidxSection->getSize());
        EXPECT_EQ(readInteger(Bytes, Offset + 28, 4, Endianness::Little), 4U);
      }
    }
    EXPECT_TRUE(HasExidx);
    llvm::object::SectionRef HeaderStorage;
    EXPECT_EQ(findSection(**Object, ".eh_frame_hdr", HeaderStorage), nullptr);
  }

  // Keep the linked sections and use one segment.
  {
    LinkGraph Graph(Target::ARM, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("many-arm.o"));
    ASSERT_TRUE(Graph.setELFFlags(llvm::ELF::EF_ARM_EABI_VER5 |
                                  llvm::ELF::EF_ARM_ABI_FLOAT_HARD));
    constexpr size_t SectionCount = 10;
    std::array<SectionId, SectionCount> Texts{};
    std::array<SectionId, SectionCount> Exidxs{};
    for (size_t I = 0; I < SectionCount; ++I) {
      const size_t NameOrdinal = SectionCount - I - 1;
      auto Text =
          Graph.addSection(Section{".text." + std::to_string(NameOrdinal),
                                   SectionKind::Text,
                                   4,
                                   4,
                                   0,
                                   0,
                                   {static_cast<WasmEdge::Byte>(I), 0, 0, 0}});
      ASSERT_TRUE(Text);
      Texts[I] = *Text;
      auto Exidx = Graph.addSection(
          Section{".ARM.exidx." + std::to_string(I),
                  SectionKind::Unwind,
                  4,
                  8,
                  0,
                  0,
                  {static_cast<WasmEdge::Byte>(I), 0, 0, 0, 1, 0, 0, 0},
                  SectionPurpose::ARMExidx,
                  0,
                  *Text});
      ASSERT_TRUE(Exidx);
      Exidxs[I] = *Exidx;
    }
    ASSERT_TRUE(ELFWriter::layout(Graph));
    for (const auto Exidx : Exidxs) {
      ASSERT_TRUE(Graph.setSectionAddress(
          Exidx, Graph.getSections()[Exidx].Address + UINT64_C(65536)));
    }
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(ELFWriter::write(Graph, Output));
    auto Object =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                            Bytes.size()),
            "many-arm.so"));
    ASSERT_TRUE(static_cast<bool>(Object));

    const uint64_t SectionHeaderOffset =
        readInteger(Bytes, 32, 4, Endianness::Little);
    uint64_t FirstAddress = UINT64_MAX;
    uint64_t FirstFileOffset = UINT64_MAX;
    uint64_t LastEnd = 0;
    std::vector<std::pair<uint64_t, uint64_t>> ExidxOrder;
    for (size_t I = 0; I < SectionCount; ++I) {
      llvm::object::SectionRef Storage;
      const auto *Exidx =
          findSection(**Object, ".ARM.exidx." + std::to_string(I), Storage);
      ASSERT_NE(Exidx, nullptr);
      const uint64_t Header = SectionHeaderOffset + Exidx->getIndex() * 40;
      EXPECT_EQ(readInteger(Bytes, Header + 24, 4, Endianness::Little),
                Texts[I] + 1);
      FirstAddress = std::min(FirstAddress, Exidx->getAddress());
      FirstFileOffset =
          std::min(FirstFileOffset, Graph.getSections()[Exidxs[I]].FileOffset);
      LastEnd = std::max(LastEnd, Exidx->getAddress() + Exidx->getSize());
      ExidxOrder.emplace_back(Exidx->getAddress(),
                              Graph.getSections()[Texts[I]].Address);
    }
    std::sort(ExidxOrder.begin(), ExidxOrder.end());
    for (size_t I = 1; I < ExidxOrder.size(); ++I) {
      EXPECT_LT(ExidxOrder[I - 1].second, ExidxOrder[I].second);
    }
    const uint64_t ProgramHeaderOffset =
        readInteger(Bytes, 28, 4, Endianness::Little);
    const uint16_t ProgramHeaderSize =
        static_cast<uint16_t>(readInteger(Bytes, 42, 2, Endianness::Little));
    const uint16_t ProgramHeaderCount =
        static_cast<uint16_t>(readInteger(Bytes, 44, 2, Endianness::Little));
    size_t ExidxSegmentCount = 0;
    for (uint16_t I = 0; I < ProgramHeaderCount; ++I) {
      const uint64_t Offset = ProgramHeaderOffset + I * ProgramHeaderSize;
      if (readInteger(Bytes, Offset, 4, Endianness::Little) !=
          llvm::ELF::PT_ARM_EXIDX) {
        continue;
      }
      ++ExidxSegmentCount;
      EXPECT_EQ(readInteger(Bytes, Offset + 4, 4, Endianness::Little),
                FirstFileOffset);
      EXPECT_EQ(readInteger(Bytes, Offset + 8, 4, Endianness::Little),
                FirstAddress);
      EXPECT_EQ(readInteger(Bytes, Offset + 16, 4, Endianness::Little),
                LastEnd - FirstAddress);
      EXPECT_EQ(readInteger(Bytes, Offset + 20, 4, Endianness::Little),
                LastEnd - FirstAddress);
      EXPECT_EQ(readInteger(Bytes, Offset + 28, 4, Endianness::Little), 4U);
    }
    EXPECT_EQ(ExidxSegmentCount, 1U);
  }

  // Write no program header for an empty table.
  {
    LinkGraph Graph(Target::ARM, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("empty-arm.o"));
    ASSERT_TRUE(Graph.setELFFlags(llvm::ELF::EF_ARM_EABI_VER5 |
                                  llvm::ELF::EF_ARM_ABI_FLOAT_HARD));
    auto Text = Graph.addSection(
        Section{".text", SectionKind::Text, 4, 4, 0, 0, {0, 0, 0, 0}});
    ASSERT_TRUE(Text);
    ASSERT_TRUE(Graph.addSection(Section{".ARM.exidx",
                                         SectionKind::Unwind,
                                         4,
                                         0,
                                         0,
                                         0,
                                         {},
                                         SectionPurpose::ARMExidx,
                                         0,
                                         *Text}));
    ASSERT_TRUE(ELFWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(ELFWriter::write(Graph, Output));
    const uint64_t ProgramHeaderOffset =
        readInteger(Bytes, 28, 4, Endianness::Little);
    const uint16_t ProgramHeaderSize =
        static_cast<uint16_t>(readInteger(Bytes, 42, 2, Endianness::Little));
    const uint16_t ProgramHeaderCount =
        static_cast<uint16_t>(readInteger(Bytes, 44, 2, Endianness::Little));
    for (uint16_t I = 0; I < ProgramHeaderCount; ++I) {
      EXPECT_NE(readInteger(Bytes, ProgramHeaderOffset + I * ProgramHeaderSize,
                            4, Endianness::Little),
                llvm::ELF::PT_ARM_EXIDX);
    }
  }

  // Reject malformed content.
  {
    for (const auto &[VirtualSize, ContentSize] :
         std::array<std::pair<uint64_t, size_t>, 2>{{{8, 4}, {4, 4}}}) {
      LinkGraph Graph(Target::ARM, Endianness::Little);
      ASSERT_TRUE(Graph.beginInput("malformed-arm.o"));
      ASSERT_TRUE(Graph.setELFFlags(llvm::ELF::EF_ARM_EABI_VER5 |
                                    llvm::ELF::EF_ARM_ABI_FLOAT_HARD));
      auto Text = Graph.addSection(
          Section{".text", SectionKind::Text, 4, 4, 0, 0, {0, 0, 0, 0}});
      ASSERT_TRUE(Text);
      ASSERT_TRUE(Graph.addSection(
          Section{".ARM.exidx", SectionKind::Unwind, 4, VirtualSize, 0, 0,
                  std::vector<WasmEdge::Byte>(ContentSize),
                  SectionPurpose::ARMExidx, 0, *Text}));
      ASSERT_TRUE(ELFWriter::layout(Graph));
      ASSERT_TRUE(applyRelocations(Graph));
      std::vector<WasmEdge::Byte> Bytes;
      Writer Output(Bytes);
      EXPECT_FALSE(ELFWriter::write(Graph, Output));
      EXPECT_TRUE(Bytes.empty());
    }
  }

  // Reject content in an empty table.
  {
    LinkGraph Graph(Target::ARM, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("malformed-empty-arm.o"));
    ASSERT_TRUE(Graph.setELFFlags(llvm::ELF::EF_ARM_EABI_VER5 |
                                  llvm::ELF::EF_ARM_ABI_FLOAT_HARD));
    auto Text = Graph.addSection(
        Section{".text", SectionKind::Text, 4, 4, 0, 0, {0, 0, 0, 0}});
    ASSERT_TRUE(Text);
    auto Exidx = Graph.addSection(Section{
        ".ARM.exidx", SectionKind::Unwind, 4, 8, 0, 0,
        std::vector<WasmEdge::Byte>(8), SectionPurpose::ARMExidx, 0, *Text});
    ASSERT_TRUE(Exidx);
    ASSERT_TRUE(ELFWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    auto &Sections = const_cast<std::vector<Section> &>(Graph.getSections());
    Sections[*Exidx].VirtualSize = 0;
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    auto Result = ELFWriter::write(Graph, Output);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message, "invalid ARM exception index section");
    EXPECT_TRUE(Bytes.empty());
  }

  // Reject tables that are not contiguous.
  {
    LinkGraph Graph(Target::ARM, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("split-arm.o"));
    ASSERT_TRUE(Graph.setELFFlags(llvm::ELF::EF_ARM_EABI_VER5 |
                                  llvm::ELF::EF_ARM_ABI_FLOAT_HARD));
    std::array<SectionId, 2> Exidxs{};
    for (size_t I = 0; I < Exidxs.size(); ++I) {
      auto Text = Graph.addSection(Section{".text." + std::to_string(I),
                                           SectionKind::Text,
                                           4,
                                           4,
                                           0,
                                           0,
                                           {0, 0, 0, 0}});
      ASSERT_TRUE(Text);
      auto Exidx = Graph.addSection(Section{
          ".ARM.exidx." + std::to_string(I), SectionKind::Unwind, 4, 8, 0, 0,
          std::vector<WasmEdge::Byte>(8), SectionPurpose::ARMExidx, 0, *Text});
      ASSERT_TRUE(Exidx);
      Exidxs[I] = *Exidx;
    }
    ASSERT_TRUE(ELFWriter::layout(Graph));
    ASSERT_TRUE(Graph.setSectionAddress(
        Exidxs[1], Graph.getSections()[Exidxs[1]].Address + UINT64_C(65536)));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    auto Result = ELFWriter::write(Graph, Output);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message,
              "ELF ARM exception index sections are not contiguous");
    EXPECT_TRUE(Bytes.empty());
  }
}

TEST(NativeWriterELFTest, ELFFlags) {
  // Test the ELF header flags.
  //
  //   1.  Write the supported ARM flags.
  //   2.  Reject ARM flags that conflict.
  //   3.  Reject unsupported ARM flags.
  //   4.  Reject unsupported flags and layout inputs.

  // Write the supported ARM flags.
  {
    const std::array<uint32_t, 3> Supported{
        llvm::ELF::EF_ARM_EABI_VER5 | llvm::ELF::EF_ARM_ABI_FLOAT_SOFT,
        llvm::ELF::EF_ARM_EABI_VER5 | llvm::ELF::EF_ARM_ABI_FLOAT_HARD,
        llvm::ELF::EF_ARM_EABI_VER5};
    for (const uint32_t Flags : Supported) {
      LinkGraph Graph(Target::ARM, Endianness::Little);
      ASSERT_TRUE(Graph.beginInput("arm-flags.o"));
      ASSERT_TRUE(Graph.setELFFlags(Flags));
      ASSERT_TRUE(Graph.addSection(
          Section{".text", SectionKind::Text, 4, 4, 0, 0, {0, 0, 0, 0}}));
      ASSERT_TRUE(ELFWriter::layout(Graph));
      ASSERT_TRUE(applyRelocations(Graph));
      std::vector<WasmEdge::Byte> Bytes;
      Writer Output(Bytes);
      ASSERT_TRUE(ELFWriter::write(Graph, Output));
      ASSERT_GE(Bytes.size(), 40U);
      EXPECT_EQ(readInteger(Bytes, 36, 4, Endianness::Little), Flags);
    }
  }

  // Reject ARM flags that conflict.
  {
    LinkGraph Graph(Target::ARM, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("arm.o"));
    ASSERT_TRUE(Graph.setELFFlags(llvm::ELF::EF_ARM_EABI_VER5 |
                                  llvm::ELF::EF_ARM_ABI_FLOAT_HARD |
                                  llvm::ELF::EF_ARM_ABI_FLOAT_SOFT));
    ASSERT_TRUE(Graph.addSection(
        Section{".text", SectionKind::Text, 4, 4, 0, 0, {0, 0, 0, 0}}));
    ASSERT_TRUE(ELFWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    EXPECT_FALSE(ELFWriter::write(Graph, Output));
    EXPECT_TRUE(Bytes.empty());
  }

  // Reject unsupported ARM flags.
  {
    constexpr uint32_t ARMRelExec = UINT32_C(0x00000001);
    const std::array<uint32_t, 2> Unsupported{
        llvm::ELF::EF_ARM_EABI_VER4 | llvm::ELF::EF_ARM_ABI_FLOAT_SOFT,
        llvm::ELF::EF_ARM_EABI_VER5 | llvm::ELF::EF_ARM_ABI_FLOAT_SOFT |
            ARMRelExec};
    for (const uint32_t Flags : Unsupported) {
      LinkGraph Graph(Target::ARM, Endianness::Little);
      ASSERT_TRUE(Graph.beginInput("unsupported-arm-flags.o"));
      ASSERT_TRUE(Graph.setELFFlags(Flags));
      ASSERT_TRUE(Graph.addSection(
          Section{".text", SectionKind::Text, 4, 4, 0, 0, {0, 0, 0, 0}}));
      ASSERT_TRUE(ELFWriter::layout(Graph));
      ASSERT_TRUE(applyRelocations(Graph));
      std::vector<WasmEdge::Byte> Bytes;
      Writer Output(Bytes);
      EXPECT_FALSE(ELFWriter::write(Graph, Output));
      EXPECT_TRUE(Bytes.empty());
    }
  }

  // Reject unsupported flags and layout inputs.
  {
    const auto MakeGraph = [](Target Architecture, Endianness Endian) {
      LinkGraph Graph(Architecture, Endian);
      EXPECT_TRUE(Graph.beginInput("flags.o"));
      EXPECT_TRUE(Graph.addSection(
          Section{".text", SectionKind::Text, 4, 4, 0, 0, {0, 0, 0, 0}}));
      return Graph;
    };
    for (const auto &[Architecture, Flags] :
         std::array<std::pair<Target, uint32_t>, 3>{
             {{Target::RISCV64, llvm::ELF::EF_RISCV_RVE},
              {Target::RISCV64, UINT32_C(0x10000000)},
              {Target::X86_64, UINT32_C(1)}}}) {
      auto Graph = MakeGraph(Architecture, Endianness::Little);
      ASSERT_TRUE(Graph.setELFFlags(Flags));
      ASSERT_TRUE(ELFWriter::layout(Graph));
      ASSERT_TRUE(applyRelocations(Graph));
      std::vector<WasmEdge::Byte> Bytes;
      Writer Output(Bytes);
      auto Result = ELFWriter::write(Graph, Output);
      ASSERT_FALSE(Result);
      EXPECT_EQ(Result.error().Message, "unsupported ELF flags");
      EXPECT_TRUE(Bytes.empty());
    }

    auto LittleS390X = MakeGraph(Target::S390X, Endianness::Little);
    EXPECT_FALSE(ELFWriter::layout(LittleS390X));
    auto Relocated = MakeGraph(Target::X86_64, Endianness::Little);
    ASSERT_TRUE(applyRelocations(Relocated));
    EXPECT_FALSE(ELFWriter::layout(Relocated));
    for (const auto *Graph : {&LittleS390X, &Relocated}) {
      EXPECT_EQ(Graph->getSections()[0].Address, 0U);
    }
  }
}

TEST(NativeWriterELFTest, Personality) {
  // Test personality routines in the EH frame.
  //
  //   1.  Accept a defined PC-relative routine.
  //   2.  Accept an indirect routine with a relative slot.
  //   3.  Reject unsupported encodings.

  // Accept a defined PC-relative routine.
  {
    LinkGraph Graph(Target::X86_64, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("personality.o"));
    auto Text = Graph.addSection(
        Section{".text", SectionKind::Text, 16, 4, 0, 0, {0xC3, 0, 0xC3, 0}});
    auto EH = Graph.addSection(
        Section{".eh_frame", SectionKind::Unwind, 8,
                makePersonalityEHFrame(Endianness::Little, 0x1B).size(), 0, 0,
                makePersonalityEHFrame(Endianness::Little, 0x1B),
                SectionPurpose::EHFrame});
    ASSERT_TRUE(Text && EH);
    ASSERT_TRUE(
        Graph.addSymbol(Symbol{"f0", *Text, 0, 1, true, std::nullopt, true}));
    ASSERT_TRUE(Graph.addSymbol(
        Symbol{"personality", *Text, 2, 1, false, std::nullopt, false}));
    ASSERT_TRUE(ELFWriter::layout(Graph));
    const uint64_t PersonalityField = Graph.getSections()[*EH].Address + 18;
    const int64_t PersonalityDelta =
        static_cast<int64_t>(Graph.getSections()[*Text].Address + 2) -
        static_cast<int64_t>(PersonalityField);
    const uint64_t FunctionField = Graph.getSections()[*EH].Address + 31;
    const int64_t FunctionDelta =
        static_cast<int64_t>(Graph.getSections()[*Text].Address) -
        static_cast<int64_t>(FunctionField);
    Graph = rebuildWithSectionContent(Graph, *EH, [&](auto &Content) {
      for (uint8_t I = 0; I < 4; ++I) {
        Content[18 + I] = static_cast<WasmEdge::Byte>(
            static_cast<uint32_t>(PersonalityDelta) >> (I * 8));
        Content[31 + I] = static_cast<WasmEdge::Byte>(
            static_cast<uint32_t>(FunctionDelta) >> (I * 8));
      }
    });
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    EXPECT_TRUE(ELFWriter::write(Graph, Output));
  }

  // Accept an indirect routine with a relative slot.
  {
    for (const bool HasRebase : {false, true}) {
      LinkGraph Graph(Target::X86_64, Endianness::Little);
      ASSERT_TRUE(Graph.beginInput("indirect-personality.o"));
      auto Text = Graph.addSection(
          Section{".text", SectionKind::Text, 16, 4, 0, 0, {0xC3, 0, 0xC3, 0}});
      auto Data = Graph.addSection(Section{".data", SectionKind::Data, 8, 8, 0,
                                           0, std::vector<WasmEdge::Byte>(8)});
      auto EH = Graph.addSection(
          Section{".eh_frame", SectionKind::Unwind, 8,
                  makePersonalityEHFrame(Endianness::Little, 0x9B).size(), 0, 0,
                  makePersonalityEHFrame(Endianness::Little, 0x9B),
                  SectionPurpose::EHFrame});
      ASSERT_TRUE(Text && Data && EH);
      ASSERT_TRUE(
          Graph.addSymbol(Symbol{"f0", *Text, 0, 1, true, std::nullopt, true}));
      ASSERT_TRUE(Graph.addSymbol(
          Symbol{"personality", *Text, 2, 1, false, std::nullopt, false}));
      ASSERT_TRUE(ELFWriter::layout(Graph));
      Graph = rebuildWithSectionContent(Graph, *Data, [&](auto &DataContent) {
        for (uint8_t I = 0; I < 8; ++I) {
          DataContent[I] = static_cast<WasmEdge::Byte>(
              (Graph.getSections()[*Text].Address + 2) >> (I * 8));
        }
      });
      const int64_t SlotDelta =
          static_cast<int64_t>(Graph.getSections()[*Data].Address) -
          static_cast<int64_t>(Graph.getSections()[*EH].Address + 18);
      const int64_t FunctionDelta =
          static_cast<int64_t>(Graph.getSections()[*Text].Address) -
          static_cast<int64_t>(Graph.getSections()[*EH].Address + 31);
      Graph = rebuildWithSectionContent(Graph, *EH, [&](auto &EHContent) {
        for (uint8_t I = 0; I < 4; ++I) {
          EHContent[18 + I] = static_cast<WasmEdge::Byte>(
              static_cast<uint32_t>(SlotDelta) >> (I * 8));
          EHContent[31 + I] = static_cast<WasmEdge::Byte>(
              static_cast<uint32_t>(FunctionDelta) >> (I * 8));
        }
      });
      if (HasRebase) {
        ASSERT_TRUE(Graph.addRebase(Rebase{
            *Data, 0, static_cast<uint32_t>(llvm::ELF::R_X86_64_64), 0, 8}));
      }
      ASSERT_TRUE(applyRelocations(Graph));
      std::vector<WasmEdge::Byte> Bytes;
      Writer Output(Bytes);
      EXPECT_EQ(static_cast<bool>(ELFWriter::write(Graph, Output)), HasRebase);
      if (HasRebase) {
        auto Object =
            llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
                llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                                Bytes.size()),
                "indirect.so"));
        ASSERT_TRUE(static_cast<bool>(Object));
        llvm::object::SectionRef Storage;
        const auto *Relocations = findSection(**Object, ".rela.dyn", Storage);
        ASSERT_NE(Relocations, nullptr);
        EXPECT_EQ(Relocations->getSize(), 24U);
      }
    }
  }

  // Reject unsupported encodings.
  {
    for (const uint8_t Encoding : {uint8_t{0x9B}, uint8_t{0x03}}) {
      LinkGraph Graph(Target::X86_64, Endianness::Little);
      ASSERT_TRUE(Graph.beginInput("personality.o"));
      ASSERT_TRUE(Graph.addSection(Section{
          ".text", SectionKind::Text, 16, 4, 0, 0, {0xC3, 0, 0xC3, 0}}));
      ASSERT_TRUE(Graph.addSection(
          Section{".eh_frame", SectionKind::Unwind, 8,
                  makePersonalityEHFrame(Endianness::Little, Encoding).size(),
                  0, 0, makePersonalityEHFrame(Endianness::Little, Encoding),
                  SectionPurpose::EHFrame}));
      ASSERT_TRUE(ELFWriter::layout(Graph));
      ASSERT_TRUE(applyRelocations(Graph));
      std::vector<WasmEdge::Byte> Bytes;
      Writer Output(Bytes);
      auto Result = ELFWriter::write(Graph, Output);
      ASSERT_FALSE(Result);
      EXPECT_EQ(Result.error().Section, 1U);
      EXPECT_EQ(Result.error().SectionName, ".eh_frame");
      if (Encoding == 0x03) {
        EXPECT_NE(Result.error().Message.find("personality encoding"),
                  std::string::npos);
        EXPECT_EQ(Result.error().Offset, 17U);
        EXPECT_EQ(Result.error().Kind, DiagnosticKind::Unsupported);
      } else {
        EXPECT_NE(Result.error().Message.find("personality target"),
                  std::string::npos);
        EXPECT_EQ(Result.error().Offset, 18U);
        EXPECT_EQ(Result.error().Kind, DiagnosticKind::Malformed);
      }
      EXPECT_TRUE(Bytes.empty());
    }
  }
}

constexpr uint64_t LSDATestField = 36;

constexpr uint64_t LSDATestInitialLocation = 27;

// Write an x86-64 image whose only FDE relocates its LSDA to TargetOffset in
// one of the text, exception table, and BSS sections, by TargetSection index.
void writeELFWithLSDA(size_t TargetSection, uint64_t TargetOffset,
                      std::optional<LinkExpect<void>> &Result) {
  Result.reset();
  LinkGraph Graph(Target::X86_64, Endianness::Little);
  ASSERT_TRUE(Graph.beginInput("lsda.o"));
  std::vector<WasmEdge::Byte> Text(16);
  Text[0] = 0xC3;
  std::array<SectionId, 3> Targets{};
  auto Added = Graph.addSection(
      Section{".text", SectionKind::Text, 16, 16, 0, 0, std::move(Text)});
  ASSERT_TRUE(Added);
  Targets[0] = *Added;
  Added =
      Graph.addSection(Section{".gcc_except_table", SectionKind::ReadOnly, 4,
                               16, 0, 0, std::vector<WasmEdge::Byte>(8, 0xFF)});
  ASSERT_TRUE(Added);
  Targets[1] = *Added;
  Added = Graph.addSection(Section{".bss", SectionKind::BSS, 8, 16});
  ASSERT_TRUE(Added);
  Targets[2] = *Added;
  auto Frame = makeCustomEHFrame("zLR", {0x1B, 0x1B},
                                 {0, 0, 0, 0, 2, 0, 0, 0, 4, 0, 0, 0, 0});
  const uint64_t Size = Frame.size();
  auto EH =
      Graph.addSection(Section{".eh_frame", SectionKind::Unwind, 8, Size, 0, 0,
                               std::move(Frame), SectionPurpose::EHFrame});
  ASSERT_TRUE(EH);
  auto Function = Graph.addSymbol(Symbol{"function", Targets[0], 0, 16, false});
  ASSERT_TRUE(Function);
  auto LSDA = Graph.addSymbol(
      Symbol{"lsda", Targets[TargetSection], TargetOffset, 0, false});
  ASSERT_TRUE(LSDA);
  ASSERT_TRUE(Graph.addRelocation(
      Relocation{*EH, LSDATestInitialLocation, llvm::ELF::R_X86_64_PC32,
                 *Function, 0, false, ObjectFormat::ELF, 4}));
  ASSERT_TRUE(Graph.addRelocation(Relocation{*EH, LSDATestField,
                                             llvm::ELF::R_X86_64_PC32, *LSDA, 0,
                                             false, ObjectFormat::ELF, 4}));
  ASSERT_TRUE(ELFWriter::layout(Graph));
  ASSERT_TRUE(applyRelocations(Graph));
  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  Result.emplace(ELFWriter::write(Graph, Output));
  EXPECT_EQ(static_cast<bool>(*Result), !Bytes.empty());
}

TEST(NativeWriterELFTest, InvalidEHFrame) {
  // Test invalid EH frames.
  //
  //   1.  Reject CIE fields that cross the end of the record.
  //   2.  Reject malformed records.
  //   3.  Reject invalid FDE fields.
  //   4.  Require an LSDA in data that the file holds.

  // Reject CIE fields that cross the end of the record.
  {
    auto Bytes = makeEHFrame(Endianness::Little);
    Bytes[12] = 0x80;
    Bytes[13] = 0x80;
    Bytes[14] = 0x80;
    Bytes[15] = 0x80;
    Bytes[16] = 0x80;
    LinkGraph Graph(Target::X86_64, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("bounded-eh.o"));
    ASSERT_TRUE(Graph.addSection(
        Section{".text", SectionKind::Text, 16, 4, 0, 0, {0xC3, 0, 0, 0}}));
    ASSERT_TRUE(Graph.addSection(Section{".eh_frame", SectionKind::Unwind, 8,
                                         Bytes.size(), 0, 0, std::move(Bytes),
                                         SectionPurpose::EHFrame}));
    ASSERT_TRUE(ELFWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> OutputBytes;
    Writer Output(OutputBytes);
    auto Result = ELFWriter::write(Graph, Output);
    ASSERT_FALSE(Result);
    EXPECT_NE(Result.error().Message.find("alignment fields"),
              std::string::npos);
    EXPECT_EQ(Result.error().Section, 1U);
    EXPECT_EQ(Result.error().SectionName, ".eh_frame");
    EXPECT_EQ(Result.error().Offset, 17U);
    EXPECT_EQ(Result.error().Kind, DiagnosticKind::Malformed);
    EXPECT_TRUE(OutputBytes.empty());
  }

  // Reject malformed records.
  {
    const std::vector<WasmEdge::Byte> Location{0, 0, 0, 0, 2, 0, 0, 0, 0};
    const auto Valid = makeCustomEHFrame("zR", {0x1B}, Location);
    auto Mutated = [&](size_t Offset, uint64_t Value, uint8_t Width) {
      auto Bytes = Valid;
      writeInteger(Bytes, Offset, Value, Width, Endianness::Little);
      return Bytes;
    };
    auto Truncated = Valid;
    Truncated.resize(Truncated.size() - 2);
    auto DataAfterPadding = Valid;
    DataAfterPadding.insert(DataAfterPadding.end(), {0, 0, 0, 0, 1, 0, 0, 0});
    auto BadAugmentationSize = Valid;
    BadAugmentationSize[15] = 0x80;
    BadAugmentationSize[16] = 0x80;
    struct Case {
      std::vector<WasmEdge::Byte> Bytes;
      std::string_view Message;
      std::optional<uint64_t> Offset;
      DiagnosticKind Kind;
      bool AtText = false;
    };
    const std::vector<WasmEdge::Byte> NegativeEight{0, 0, 0, 0, 0, 0, 0, 0x80};
    std::vector<WasmEdge::Byte> Personality{0x1C};
    Personality.insert(Personality.end(), NegativeEight.begin(),
                       NegativeEight.end());
    Personality.push_back(0x1B);
    const std::vector<Case> Cases{
        {Truncated, "truncated EH frame record length", Valid.size() - 4,
         DiagnosticKind::Malformed, true},
        {Mutated(17, 0, 4), "EH frame terminator is not final", 17,
         DiagnosticKind::Malformed},
        {DataAfterPadding, "EH frame terminator is not final", Valid.size() - 4,
         DiagnosticKind::Malformed, true},
        {Valid, "EH frame FDE range is outside text", 29,
         DiagnosticKind::Malformed},
        {Mutated(29, 0, 4), "EH frame FDE range is outside text", 29,
         DiagnosticKind::Malformed, true},
        {Mutated(29, 5, 4), "EH frame FDE range is outside text", 29,
         DiagnosticKind::Malformed, true},
        {Mutated(13, 0x80808080, 4), "invalid EH frame CIE alignment fields",
         std::nullopt, DiagnosticKind::Malformed},
        {Mutated(14, 0x808080, 3), "invalid EH frame CIE augmentation size",
         std::nullopt, DiagnosticKind::Malformed},
        {makeCustomEHFrame("zP", {0x13, 0, 0, 0, 0}, Location),
         "unsupported EH frame personality encoding", 16,
         DiagnosticKind::Unsupported},
        {makeCustomEHFrame("zP", {0x1F}, Location),
         "unsupported EH frame personality encoding", 16,
         DiagnosticKind::Unsupported},
        {makeCustomEHFrame("zP", {0x1C, 0, 0}, Location),
         "unsupported EH frame personality encoding", 16,
         DiagnosticKind::Unsupported},
        {makeCustomEHFrame("zPR", {0x1B, 0x00, 0xE0, 0xFF, 0xFF, 0x1B},
                           Location),
         "EH frame personality target is invalid", 18,
         DiagnosticKind::Malformed},
        {makeCustomEHFrame("zPR", {0x1B, 0x00, 0x00, 0x10, 0x00, 0x1B},
                           Location),
         "EH frame personality target is invalid", 18,
         DiagnosticKind::Malformed},
        {Mutated(0, UINT32_MAX, 4), "unsupported extended EH frame record", 0,
         DiagnosticKind::Unsupported},
        {Mutated(0, 2, 4), "invalid EH frame record length", 0,
         DiagnosticKind::Malformed},
        {Mutated(0, 1000, 4), "invalid EH frame record length", 0,
         DiagnosticKind::Malformed},
        {Mutated(0, 4, 4), "unsupported EH frame CIE version", 8,
         DiagnosticKind::Unsupported},
        {Mutated(8, 3, 1), "unsupported EH frame CIE version", 8,
         DiagnosticKind::Unsupported},
        {Mutated(0, 6, 4), "unsupported EH frame augmentation", 9,
         DiagnosticKind::Unsupported},
        {Mutated(9, 'y', 1), "unsupported EH frame augmentation", 9,
         DiagnosticKind::Unsupported},
        {Mutated(9, 0, 1), "unsupported EH frame augmentation", 9,
         DiagnosticKind::Unsupported},
        {Mutated(15, 0x10, 1), "invalid EH frame CIE augmentation size", 16,
         DiagnosticKind::Malformed},
        {BadAugmentationSize, "invalid EH frame CIE augmentation size",
         std::nullopt, DiagnosticKind::Malformed},
        {makeCustomEHFrame("zR", {}, Location), "missing EH frame FDE encoding",
         16, DiagnosticKind::Malformed},
        {makeCustomEHFrame("zP", {}, Location),
         "missing EH frame personality encoding", 16,
         DiagnosticKind::Malformed},
        {makeCustomEHFrame("zPR", Personality, Location),
         "invalid EH frame personality address", 18, DiagnosticKind::Malformed},
        {makeCustomEHFrame("zL", {}, Location),
         "missing EH frame LSDA encoding", 16, DiagnosticKind::Malformed},
        {makeCustomEHFrame("zLR", {0x00, 0x1B}, Location),
         "unsupported EH frame LSDA encoding", 17, DiagnosticKind::Unsupported},
        {makeCustomEHFrame("zR", {0x1B}, {0, 0, 0, 0, 2, 0, 0, 0}),
         "invalid EH frame FDE augmentation size", 33,
         DiagnosticKind::Malformed, true},
        {makeCustomEHFrame("zR", {0x1B},
                           {0, 0, 0, 0, 2, 0, 0, 0, 4, 0, 0, 0, 0}),
         "invalid EH frame FDE augmentation size", 33,
         DiagnosticKind::Malformed, true},

        {makeCustomEHFrame("zX", {}, Location),
         "unsupported EH frame augmentation character", 16,
         DiagnosticKind::Unsupported},
        {makeCustomEHFrame("z", {}, Location),
         "missing EH frame FDE address encoding", 15,
         DiagnosticKind::Unsupported},
        {makeCustomEHFrame("zR", {0x1B, 0}, Location),
         "invalid EH frame augmentation payload", 17,
         DiagnosticKind::Malformed},
        {Mutated(21, 1000, 4), "invalid EH frame CIE pointer", 21,
         DiagnosticKind::Malformed},
        {Mutated(21, 1, 4), "EH frame FDE references an unknown CIE", 21,
         DiagnosticKind::Malformed},
        {makeCustomEHFrame("zR", {0x10}, Location),
         "invalid EH frame FDE initial location", 25,
         DiagnosticKind::Malformed},
        {makeCustomEHFrame("zR", {0x0B},
                           {0xFF, 0xFF, 0xFF, 0xFF, 2, 0, 0, 0, 0}),
         "unsupported EH frame FDE address encoding", 16,
         DiagnosticKind::Unsupported},
        {makeCustomEHFrame("zR", {0x33}, Location),
         "unsupported EH frame FDE address encoding", 16,
         DiagnosticKind::Unsupported},
        {makeCustomEHFrame("zR", {0x03}, {1, 0}),
         "unsupported EH frame FDE address encoding", 16,
         DiagnosticKind::Unsupported},
        {makeCustomEHFrame("zR", {0x9B}, Location),
         "unsupported EH frame FDE address encoding", 16,
         DiagnosticKind::Unsupported},
        {makeCustomEHFrame("zR", {0x1C}, {1, 0}),
         "invalid EH frame FDE initial location", 25,
         DiagnosticKind::Malformed},
        {makeCustomEHFrame("zR", {0x1B}, {}), "ELF EH frame has no FDEs",
         std::nullopt, DiagnosticKind::Malformed},
        {makeCustomEHFrame(
             "zR", {0x14},
             {0, 0, 0, 0, 0, 0, 0, 0x70, 2, 0, 0, 0, 0, 0, 0, 0, 0}),
         "EH frame FDE range is outside text", 33, DiagnosticKind::Malformed},
    };
    for (size_t I = 0; I < Cases.size(); ++I) {
      SCOPED_TRACE(I);
      const auto &Test = Cases[I];
      std::vector<WasmEdge::Byte> Bytes;
      auto Result = writeELFWithEHFrame(
          Test.Bytes, Bytes,
          Test.AtText ? std::optional<TextField>(TextField{25, 4})
                      : std::nullopt);
      ASSERT_FALSE(Result);
      EXPECT_EQ(Result.error().Message, Test.Message);
      if (Test.Offset) {
        EXPECT_EQ(Result.error().Section, 1U);
        EXPECT_EQ(Result.error().Offset, *Test.Offset);
      }
      EXPECT_EQ(Result.error().Kind, Test.Kind);
      EXPECT_TRUE(Bytes.empty());
    }
  }

  // Reject invalid FDE fields.
  {
    struct Case {
      std::string_view Augmentation;
      std::vector<WasmEdge::Byte> AugmentationData;
      std::vector<WasmEdge::Byte> Body;
      TextField Location;
      std::string_view Message;
      uint64_t Offset;
    };
    const std::vector<Case> Cases{
        {"zR",
         {0x1A},
         {0, 0, 0xFE, 0xFF, 0},
         {25, 2},
         "EH frame FDE range is outside text",
         27},
        {"zR",
         {0x14},
         {0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0},
         {25, 8},
         "invalid EH frame FDE initial location",
         25},
        {"zLR",
         {0x1B, 0x1B},
         {0, 0, 0, 0, 2, 0, 0, 0, 0},
         {27, 4},
         "invalid EH frame FDE augmentation size",
         35},
        {"zLR",
         {0x1B, 0x1B},
         {0, 0, 0, 0, 2, 0, 0, 0, 4, 0xF0, 0xFF, 0xFF, 0x7F},
         {27, 4},
         "EH frame LSDA target is invalid",
         36},
    };
    for (size_t I = 0; I < Cases.size(); ++I) {
      SCOPED_TRACE(I);
      const auto &Test = Cases[I];
      std::vector<WasmEdge::Byte> Bytes;
      auto Result = writeELFWithEHFrame(makeCustomEHFrame(Test.Augmentation,
                                                          Test.AugmentationData,
                                                          Test.Body),
                                        Bytes, Test.Location, 0x10000);
      ASSERT_FALSE(Result);
      EXPECT_EQ(Result.error().Message, Test.Message);
      EXPECT_EQ(Result.error().Section, 1U);
      EXPECT_EQ(Result.error().Offset, Test.Offset);
      EXPECT_TRUE(Bytes.empty());
    }
  }

  // Require an LSDA in data that the file holds.
  {
    std::optional<LinkExpect<void>> Result;
    ASSERT_NO_FATAL_FAILURE(writeELFWithLSDA(1, 4, Result));
    EXPECT_TRUE(*Result);
    const std::array<std::pair<size_t, uint64_t>, 3> Invalid{
        {{0, 4}, {2, 4}, {1, 12}}};
    for (const auto &[TargetSection, TargetOffset] : Invalid) {
      SCOPED_TRACE(TargetSection);
      ASSERT_NO_FATAL_FAILURE(
          writeELFWithLSDA(TargetSection, TargetOffset, Result));
      ASSERT_FALSE(*Result);
      EXPECT_EQ(Result->error().Message, "EH frame LSDA target is invalid");
      EXPECT_EQ(Result->error().Section, 3U);
      EXPECT_EQ(Result->error().Offset, LSDATestField);
    }
  }
}

TEST(NativeWriterELFTest, AddressOverflow) {
  // Test address overflow.
  //
  //   1.  Reject an ELF32 layout that overflows.
  //   2.  Reject generated ELF32 metadata that overflows.
  //   3.  Reject a layout position that overflows.

  // Reject an ELF32 layout that overflows.
  {
    LinkGraph Graph(Target::ARM, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("overflow.o"));
    ASSERT_TRUE(Graph.setELFFlags(llvm::ELF::EF_ARM_EABI_VER5 |
                                  llvm::ELF::EF_ARM_ABI_FLOAT_HARD));
    ASSERT_TRUE(Graph.addSection(
        Section{".text", SectionKind::Text, 1, UINT64_C(1) << 32, 0, 0, {0}}));
    EXPECT_FALSE(ELFWriter::layout(Graph));
    EXPECT_EQ(Graph.getSections()[0].Address, 0U);
    EXPECT_EQ(Graph.getSections()[0].FileOffset, 0U);
  }

  // Reject generated ELF32 metadata that overflows.
  {
    LinkGraph Graph(Target::ARM, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("metadata-overflow.o"));
    ASSERT_TRUE(Graph.setELFFlags(llvm::ELF::EF_ARM_EABI_VER5 |
                                  llvm::ELF::EF_ARM_ABI_FLOAT_HARD));
    auto Text =
        Graph.addSection(Section{".text", SectionKind::Text, 1, 1, 0, 0, {0}});
    ASSERT_TRUE(Text);
    ASSERT_TRUE(Graph.setSectionAddress(*Text, UINT32_MAX - 2047));
    ASSERT_TRUE(Graph.setSectionFileOffset(*Text, UINT32_MAX - 2047));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    EXPECT_FALSE(ELFWriter::write(Graph, Output));
    EXPECT_TRUE(Bytes.empty());
  }

  // Reject a layout position that overflows.
  {
    const auto MakeGraph = [](uint64_t SecondAlignment) {
      LinkGraph Graph(Target::X86_64, Endianness::Little);
      EXPECT_TRUE(Graph.beginInput("cursor-overflow.o"));
      EXPECT_TRUE(Graph.addSection(Section{
          ".text", SectionKind::Text, 16, UINT64_MAX - 0x1010, 0, 0, {0}}));
      if (SecondAlignment != 0) {
        EXPECT_TRUE(Graph.addSection(Section{
            ".text.next", SectionKind::Text, SecondAlignment, 1, 0, 0, {0}}));
      }
      return Graph;
    };
    for (const uint64_t SecondAlignment : {UINT64_C(0), UINT64_C(0x4000)}) {
      auto Graph = MakeGraph(SecondAlignment);
      EXPECT_FALSE(ELFWriter::layout(Graph));
      for (const auto &Value : Graph.getSections()) {
        EXPECT_EQ(Value.Address, 0U);
        EXPECT_EQ(Value.FileOffset, 0U);
      }
    }
  }
}

TEST(NativeWriterELFTest, InvalidWriteInput) {
  // Test invalid inputs of the writer.
  //
  //   1.  Reject section content outside the output.
  //   2.  Reject invalid inputs.

  // Reject section content outside the output.
  {
    const ELFCase Test{Target::X86_64, Endianness::Little,
                       static_cast<uint16_t>(llvm::ELF::EM_X86_64),
                       static_cast<uint32_t>(llvm::ELF::R_X86_64_RELATIVE),
                       true};
    auto Graph = makeELFGraph(Test);
    ASSERT_TRUE(ELFWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    const_cast<Section &>(Graph.getSections()[0]).FileOffset = UINT64_MAX;
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    EXPECT_FALSE(ELFWriter::write(Graph, Output));
    EXPECT_TRUE(Bytes.empty());
  }

  // Reject invalid inputs.
  {
    const auto Write = [](const LinkGraph &Graph) {
      std::vector<WasmEdge::Byte> Bytes;
      Writer Output(Bytes);
      auto Result = ELFWriter::write(Graph, Output);
      EXPECT_TRUE(Bytes.empty());
      return Result;
    };
    const auto MakeARM = [](bool Linked) {
      LinkGraph Graph(Target::ARM, Endianness::Little);
      EXPECT_TRUE(Graph.beginInput("arm.o"));
      EXPECT_TRUE(Graph.setELFFlags(llvm::ELF::EF_ARM_EABI_VER5 |
                                    llvm::ELF::EF_ARM_ABI_FLOAT_HARD));
      auto Text = Graph.addSection(
          Section{".text", SectionKind::Text, 4, 4, 0, 0, {0, 0, 0, 0}});
      EXPECT_TRUE(Text);
      EXPECT_TRUE(Graph.addSection(
          Section{".ARM.exidx", SectionKind::Unwind, 4, 8, 0, 0,
                  std::vector<WasmEdge::Byte>(8), SectionPurpose::ARMExidx, 0,
                  Linked ? std::optional<SectionId>(*Text) : std::nullopt}));
      EXPECT_TRUE(ELFWriter::layout(Graph));
      return Graph;
    };

    LinkGraph Unrelocated(Target::X86_64, Endianness::Little);
    ASSERT_TRUE(Unrelocated.beginInput("unrelocated.o"));
    ASSERT_TRUE(Unrelocated.addSection(
        Section{".text", SectionKind::Text, 1, 1, 0, 0, {0xC3}}));
    ASSERT_TRUE(ELFWriter::layout(Unrelocated));
    auto Result = Write(Unrelocated);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message,
              "ELF writer requires a relocated ELF link graph");

    LinkGraph COFF(Target::X86_64, Endianness::Little, ObjectFormat::COFF);
    ASSERT_TRUE(COFF.beginInput("coff.obj"));
    ASSERT_TRUE(COFF.addSection(
        Section{".text", SectionKind::Text, 1, 1, 0, 0, {0xC3}}));
    EXPECT_FALSE(ELFWriter::layout(COFF));
    ASSERT_TRUE(applyRelocations(COFF));
    Result = Write(COFF);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message,
              "ELF writer requires a relocated ELF link graph");

    auto Unlinked = MakeARM(false);
    ASSERT_TRUE(applyRelocations(Unlinked));
    Result = Write(Unlinked);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message,
              "ARM exception index section has no linked section");
    EXPECT_EQ(Result.error().Section, 1U);

    const std::array<std::function<void(LinkGraph &)>, 3> WideMutations{
        {[](LinkGraph &Graph) {
           EXPECT_TRUE(Graph.setSectionAddress(0, UINT32_MAX - 1));
         },
         [](LinkGraph &Graph) {
           EXPECT_TRUE(Graph.setSectionAddress(0, UINT64_C(1) << 32));
         },
         [](LinkGraph &Graph) {
           EXPECT_TRUE(Graph.setSectionFileOffset(0, UINT64_C(1) << 32));
         }}};
    for (const auto &Mutate : WideMutations) {
      auto Wide = MakeARM(true);
      Mutate(Wide);
      ASSERT_TRUE(applyRelocations(Wide));
      Result = Write(Wide);
      ASSERT_FALSE(Result);
      EXPECT_EQ(Result.error().Message,
                "ELF32 section exceeds the address space");
    }
  }
}

TEST(NativeWriterELFTest, GeneratedSectionPlacement) {
  constexpr uint64_t PageSize = 4096;
  constexpr uint64_t TextSize = 2 * PageSize;
  struct Output {
    std::vector<WasmEdge::Byte> Bytes;
    uint64_t InputEnd = 0;
    uint64_t DynStrAddress = 0;
    uint64_t DynSymAddress = 0;
  };
  auto Build = [&](bool DataFirst, Output &Result) {
    LinkGraph Graph(Target::X86_64, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("order.o"));
    Section TextValue{".text", SectionKind::Text, 16, TextSize};
    TextValue.Content.assign(TextSize, 0xC3);
    Section DataValue{".data", SectionKind::Data, 8, 8};
    DataValue.Content.assign(8, 1);
    ASSERT_TRUE(Graph.addSection(DataFirst ? DataValue : TextValue));
    ASSERT_TRUE(Graph.addSection(DataFirst ? TextValue : DataValue));
    const SectionId Text = DataFirst ? 1 : 0;
    const SectionId Data = DataFirst ? 0 : 1;
    ASSERT_TRUE(
        Graph.addSymbol(Symbol{"f", Text, 0, 1, true, std::nullopt, true}));
    ASSERT_TRUE(ELFWriter::layout(Graph));
    const auto &TextSection = Graph.getSections()[Text];
    const auto &DataSection = Graph.getSections()[Data];
    ASSERT_LT(TextSection.Address, DataSection.Address);
    for (const auto &SectionValue : Graph.getSections()) {
      Result.InputEnd = std::max(Result.InputEnd, SectionValue.Address +
                                                      SectionValue.VirtualSize);
    }
    ASSERT_TRUE(applyRelocations(Graph));
    Writer Sink(Result.Bytes);
    auto Written = ELFWriter::write(Graph, Sink);
    ASSERT_TRUE(Written) << Written.error().Message;
    auto Object =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Result.Bytes.data()),
                            Result.Bytes.size()),
            "order.so"));
    ASSERT_TRUE(static_cast<bool>(Object))
        << llvm::toString(Object.takeError());
    llvm::object::SectionRef DynStrStorage;
    const auto *DynStr = findSection(**Object, ".dynstr", DynStrStorage);
    ASSERT_NE(DynStr, nullptr);
    Result.DynStrAddress = DynStr->getAddress();
    llvm::object::SectionRef DynSymStorage;
    const auto *DynSym = findSection(**Object, ".dynsym", DynSymStorage);
    ASSERT_NE(DynSym, nullptr);
    Result.DynSymAddress = DynSym->getAddress();
  };

  Output AddressOrder;
  Build(false, AddressOrder);
  ASSERT_FALSE(HasFatalFailure());
  Output ReverseOrder;
  Build(true, ReverseOrder);
  ASSERT_FALSE(HasFatalFailure());

  const uint64_t ExpectedStart =
      (AddressOrder.InputEnd + PageSize - 1) & ~(PageSize - 1);
  EXPECT_EQ(ReverseOrder.InputEnd, AddressOrder.InputEnd);
  EXPECT_EQ(AddressOrder.DynStrAddress & ~(PageSize - 1), ExpectedStart);
  EXPECT_EQ(ReverseOrder.DynStrAddress & ~(PageSize - 1), ExpectedStart);
  EXPECT_EQ(ReverseOrder.DynSymAddress, AddressOrder.DynSymAddress);
  EXPECT_EQ(ReverseOrder.Bytes.size(), AddressOrder.Bytes.size());
}

} // namespace
