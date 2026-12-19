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
#include <llvm/Object/MachO.h>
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

class NativeWriterMachOTest
    : public testing::Test,
      public testing::WithParamInterface<ArchitectureCase> {};

void readExportNode(const std::vector<WasmEdge::Byte> &Bytes, size_t Base,
                    size_t Start, size_t End, const std::string &Prefix,
                    std::map<std::string, uint64_t> &Exports,
                    std::set<size_t> &Visited) {
  ASSERT_LT(Start, End);
  ASSERT_TRUE(Visited.insert(Start).second);
  size_t Offset = Start;
  const uint64_t TerminalSize = readULEB(Bytes, Offset, End);
  ASSERT_LE(TerminalSize, End - Offset);
  const size_t TerminalEnd = Offset + TerminalSize;
  if (TerminalSize != 0) {
    const uint64_t Flags = readULEB(Bytes, Offset, TerminalEnd);
    EXPECT_EQ(Flags, llvm::MachO::EXPORT_SYMBOL_FLAGS_KIND_REGULAR);
    const uint64_t Address = readULEB(Bytes, Offset, TerminalEnd);
    EXPECT_EQ(Offset, TerminalEnd);
    Exports.emplace(Prefix, Address);
  }
  Offset = TerminalEnd;
  ASSERT_LT(Offset, End);
  const uint8_t ChildCount = Bytes[Offset++];
  std::set<char> ChildPrefixes;
  for (uint8_t I = 0; I < ChildCount; ++I) {
    std::string Suffix;
    while (Offset < End && Bytes[Offset] != 0) {
      Suffix.push_back(static_cast<char>(Bytes[Offset++]));
    }
    ASSERT_LT(Offset, End);
    ++Offset;
    ASSERT_FALSE(Suffix.empty());
    EXPECT_TRUE(ChildPrefixes.insert(Suffix.front()).second);
    const uint64_t Child = readULEB(Bytes, Offset, End);
    ASSERT_LT(Child, End - Base);
    readExportNode(Bytes, Base, Base + Child, End, Prefix + Suffix, Exports,
                   Visited);
  }
}

LinkGraph makeMachOGraph(Target Architecture) {
  LinkGraph Graph(Architecture, Endianness::Little, ObjectFormat::MachO);
  EXPECT_TRUE(Graph.beginInput("writer.o"));
  auto Text = Graph.addSection(
      Section{"__text", SectionKind::Text, 16, 4, 0, 0,
              Architecture == Target::X86_64
                  ? std::vector<WasmEdge::Byte>{0xC3, 0, 0, 0}
                  : std::vector<WasmEdge::Byte>{0xC0, 0x03, 0x5F, 0xD6}});
  auto Constant =
      Graph.addSection(Section{"__const", SectionKind::ReadOnly, 8, 8, 0, 0,
                               std::vector<WasmEdge::Byte>(8)});
  auto EHFrame = Graph.addSection(Section{"__eh_frame",
                                          SectionKind::Unwind,
                                          8,
                                          4,
                                          0,
                                          0,
                                          {0, 0, 0, 0},
                                          SectionPurpose::EHFrame});
  auto Data = Graph.addSection(Section{"__data", SectionKind::Data, 8, 8, 0, 0,
                                       std::vector<WasmEdge::Byte>(8)});
  auto Pointer =
      Graph.addSection(Section{"__pointer", SectionKind::Data, 8, 8, 0, 0,
                               std::vector<WasmEdge::Byte>(8)});
  auto BSS =
      Graph.addSection(Section{"__bss", SectionKind::BSS, 8, 8, 0, 0, {}});
  EXPECT_TRUE(Text && Constant && EHFrame && Data && Pointer && BSS);
  EXPECT_TRUE(
      Graph.addSymbol(Symbol{"_f0", *Text, 0, 4, true, std::nullopt, true}));
  EXPECT_TRUE(
      Graph.addSymbol(Symbol{"_value", *Data, 0, 8, true, std::nullopt, true}));
  EXPECT_TRUE(Graph.addRebase(
      Rebase{*Constant, 0,
             Architecture == Target::X86_64
                 ? static_cast<uint32_t>(llvm::MachO::X86_64_RELOC_UNSIGNED)
                 : static_cast<uint32_t>(llvm::MachO::ARM64_RELOC_UNSIGNED),
             0, 8, ObjectFormat::MachO}));
  EXPECT_TRUE(Graph.addRebase(
      Rebase{*Data, 0,
             Architecture == Target::X86_64
                 ? static_cast<uint32_t>(llvm::MachO::X86_64_RELOC_UNSIGNED)
                 : static_cast<uint32_t>(llvm::MachO::ARM64_RELOC_UNSIGNED),
             0, 8, ObjectFormat::MachO}));
  EXPECT_TRUE(Graph.addRebase(
      Rebase{*Pointer, 0,
             Architecture == Target::X86_64
                 ? static_cast<uint32_t>(llvm::MachO::X86_64_RELOC_UNSIGNED)
                 : static_cast<uint32_t>(llvm::MachO::ARM64_RELOC_UNSIGNED),
             0, 8, ObjectFormat::MachO}));
  return Graph;
}

LinkGraph makeMachOCompactGraph(Target Architecture, size_t FunctionCount,
                                std::optional<uint64_t> FDERange = {}) {
  LinkGraph Graph(Architecture, Endianness::Little, ObjectFormat::MachO);
  EXPECT_TRUE(Graph.beginInput("compact-writer.o"));
  const uint64_t TextSize = std::max<size_t>(FunctionCount, 1) * 16;
  auto Text = Graph.addSection(
      Section{"__text", SectionKind::Text, 16, TextSize, 0, 0,
              std::vector<WasmEdge::Byte>(static_cast<size_t>(TextSize)),
              SectionPurpose::Default, 0x1000});
  std::vector<WasmEdge::Byte> EHContent(FDERange ? 40 : 32);
  if (FDERange) {
    writeInteger(EHContent, 28, *FDERange, 8, Endianness::Little);
  }
  auto EH = Graph.addSection(
      Section{"__eh_frame", SectionKind::Unwind, 8, EHContent.size(), 0, 0,
              std::move(EHContent), SectionPurpose::EHFrame});
  auto LSDA =
      Graph.addSection(Section{"__gcc_except_tab", SectionKind::ReadOnly, 4, 4,
                               0, 0, std::vector<WasmEdge::Byte>(4)});
  EXPECT_TRUE(Text && EH && LSDA);
  for (size_t I = 0; I < FunctionCount; ++I) {
    auto Function = Graph.addSymbol(
        Symbol{"_f" + std::to_string(I), *Text, I * 16, 16, false, {}, true});
    EXPECT_TRUE(Function);
  }
  return Graph;
}

const Section *findGraphSection(const LinkGraph &Graph,
                                SectionPurpose Purpose) {
  const auto Result = std::find_if(
      Graph.getSections().begin(), Graph.getSections().end(),
      [&](const auto &Section) { return Section.Purpose == Purpose; });
  return Result == Graph.getSections().end() ? nullptr : &*Result;
}

std::optional<std::array<uint8_t, 16>>
findMachOUUID(const std::vector<WasmEdge::Byte> &Bytes) {
  constexpr uint64_t HeaderSize = 32;
  if (Bytes.size() < HeaderSize) {
    return std::nullopt;
  }
  const uint64_t Count = readInteger(Bytes, 16, 4, Endianness::Little);
  uint64_t Offset = HeaderSize;
  for (uint64_t I = 0; I < Count; ++I) {
    if (Offset + 8 > Bytes.size()) {
      return std::nullopt;
    }
    const uint64_t Command = readInteger(Bytes, Offset, 4, Endianness::Little);
    const uint64_t Size = readInteger(Bytes, Offset + 4, 4, Endianness::Little);
    if (Size < 8 || Offset + Size > Bytes.size()) {
      return std::nullopt;
    }
    if (Command == llvm::MachO::LC_UUID) {
      if (Size != 24) {
        return std::nullopt;
      }
      std::array<uint8_t, 16> UUID{};
      for (size_t Index = 0; Index < UUID.size(); ++Index) {
        UUID[Index] = static_cast<uint8_t>(
            Bytes[static_cast<size_t>(Offset) + 8 + Index]);
      }
      return UUID;
    }
    Offset += Size;
  }
  return std::nullopt;
}

bool findUnwindEncoding(const LinkGraph &Graph, uint64_t Address,
                        uint32_t &Encoding) {
  const auto *Unwind = findGraphSection(Graph, SectionPurpose::UnwindInfo);
  if (Unwind == nullptr) {
    return false;
  }
  const auto &Content = Unwind->Content;
  const size_t CommonOffset = readInteger(Content, 4, 4, Endianness::Little);
  const size_t CommonCount = readInteger(Content, 8, 4, Endianness::Little);
  const size_t IndexOffset = readInteger(Content, 20, 4, Endianness::Little);
  const size_t IndexCount = readInteger(Content, 24, 4, Endianness::Little);
  if (IndexCount < 2) {
    return false;
  }
  size_t Chosen = IndexCount;
  for (size_t I = 0; I + 1 < IndexCount; ++I) {
    const uint64_t Begin =
        readInteger(Content, IndexOffset + I * 12, 4, Endianness::Little);
    const uint64_t End =
        readInteger(Content, IndexOffset + (I + 1) * 12, 4, Endianness::Little);
    if (Address >= Begin && Address < End) {
      Chosen = I;
      break;
    }
  }
  if (Chosen == IndexCount) {
    return false;
  }
  const uint64_t Base =
      readInteger(Content, IndexOffset + Chosen * 12, 4, Endianness::Little);
  const size_t Page = readInteger(Content, IndexOffset + Chosen * 12 + 4, 4,
                                  Endianness::Little);
  if (Page == 0) {
    return false;
  }
  const uint64_t Kind = readInteger(Content, Page, 4, Endianness::Little);
  const size_t EntryOffset =
      readInteger(Content, Page + 4, 2, Endianness::Little);
  const size_t EntryCount =
      readInteger(Content, Page + 6, 2, Endianness::Little);
  bool Found = false;
  if (Kind == 2) {
    for (size_t I = 0; I < EntryCount; ++I) {
      const size_t Entry = Page + EntryOffset + I * 8;
      if (readInteger(Content, Entry, 4, Endianness::Little) > Address) {
        break;
      }
      Encoding = static_cast<uint32_t>(
          readInteger(Content, Entry + 4, 4, Endianness::Little));
      Found = true;
    }
    return Found;
  }
  if (Kind != 3) {
    return false;
  }
  const size_t LocalOffset =
      readInteger(Content, Page + 8, 2, Endianness::Little);
  const size_t LocalCount =
      readInteger(Content, Page + 10, 2, Endianness::Little);
  for (size_t I = 0; I < EntryCount; ++I) {
    const uint32_t Entry = static_cast<uint32_t>(readInteger(
        Content, Page + EntryOffset + I * 4, 4, Endianness::Little));
    if (Base + (Entry & UINT32_C(0x00FFFFFF)) > Address) {
      break;
    }
    const size_t Index = Entry >> 24;
    if (Index < CommonCount) {
      Encoding = static_cast<uint32_t>(readInteger(
          Content, CommonOffset + Index * 4, 4, Endianness::Little));
    } else if (Index - CommonCount < LocalCount) {
      Encoding = static_cast<uint32_t>(
          readInteger(Content, Page + LocalOffset + (Index - CommonCount) * 4,
                      4, Endianness::Little));
    } else {
      return false;
    }
    Found = true;
  }
  return Found;
}

TEST(NativeWriterMachOTest, UnwindInfoPages) {
  // Test the pages of __unwind_info.
  //
  //   1.  Build a compressed page and write the section.
  //   2.  Select regular pages and keep records that cannot merge.
  //   3.  Merge adjacent records.
  //   4.  Store local encodings in a compressed page.
  //   5.  Mark the gaps between records.

  // Build a compressed page and write the section.
  {
    constexpr size_t FunctionCount = 1022;
    auto Graph = makeMachOCompactGraph(Target::AArch64, FunctionCount);
    auto LSDA = Graph.addSymbol(Symbol{"lsda", 2, 0, 4, false});
    ASSERT_TRUE(LSDA);
    for (size_t I = 0; I < FunctionCount; ++I) {
      const uint32_t Encoding =
          I % 2 == 0 ? UINT32_C(0x02001000) : UINT32_C(0x04000001);
      ASSERT_TRUE(Graph.addCompactUnwind(CompactUnwindRecord{
          static_cast<SymbolId>(I),
          16,
          I == 7 ? Encoding | UINT32_C(0x40000000) : Encoding,
          {},
          I == 7 ? std::optional<SymbolId>{*LSDA} : std::optional<SymbolId>{},
          {}}));
    }
    auto Size = computeMachOUnwindInfoSize(Graph);
    ASSERT_TRUE(Size);
    EXPECT_EQ((*Size - 28 - 3 * 4 - 5 * 12 - 8) % 4096, 0U);
    ASSERT_TRUE(reserveMachOUnwindInfo(Graph));
    ASSERT_TRUE(MachOWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    ASSERT_TRUE(populateMachOUnwindInfo(Graph));
    const auto *Unwind = findGraphSection(Graph, SectionPurpose::UnwindInfo);
    ASSERT_NE(Unwind, nullptr);
    const auto &Content = Unwind->Content;
    ASSERT_EQ(Content.size(), *Size);
    EXPECT_EQ(readInteger(Content, 0, 4, Endianness::Little), 1U);
    EXPECT_EQ(readInteger(Content, 4, 4, Endianness::Little), 28U);
    EXPECT_EQ(readInteger(Content, 8, 4, Endianness::Little), 3U);
    EXPECT_EQ(readInteger(Content, 16, 4, Endianness::Little), 0U);
    EXPECT_EQ(readInteger(Content, 24, 4, Endianness::Little), 3U);
    const size_t Index = readInteger(Content, 20, 4, Endianness::Little);
    const size_t FirstPage =
        readInteger(Content, Index + 4, 4, Endianness::Little);
    const size_t SecondPage =
        readInteger(Content, Index + 16, 4, Endianness::Little);
    EXPECT_EQ(readInteger(Content, FirstPage, 4, Endianness::Little), 3U);
    EXPECT_EQ(readInteger(Content, SecondPage, 4, Endianness::Little), 2U);
    EXPECT_EQ(SecondPage - FirstPage, 4096U);
    const size_t LSDAIndex =
        readInteger(Content, Index + 8, 4, Endianness::Little);
    EXPECT_EQ(readInteger(Content, LSDAIndex, 4, Endianness::Little),
              Graph.getSections()[0].Address + 7 * 16);
    EXPECT_EQ(readInteger(Content, LSDAIndex + 4, 4, Endianness::Little),
              Graph.getSections()[2].Address);

    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(MachOWriter::write(Graph, Output));
    auto Object =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                            Bytes.size()),
            "compact.dylib"));
    ASSERT_TRUE(static_cast<bool>(Object));
    llvm::object::SectionRef Storage;
    EXPECT_NE(findSection(**Object, "__unwind_info", Storage), nullptr);
    EXPECT_EQ(findSection(**Object, "__compact_unwind", Storage), nullptr);
  }

  // Select regular pages and keep records that cannot merge.
  {
    constexpr size_t FunctionCount = 300;
    auto Graph = makeMachOCompactGraph(Target::X86_64, FunctionCount);
    for (size_t I = 0; I < FunctionCount; ++I) {
      const uint32_t First = static_cast<uint32_t>(I % 5 + 1);
      uint32_t Second = static_cast<uint32_t>((I / 5) % 4 + 1);
      if (Second >= First) {
        ++Second;
      }
      ASSERT_TRUE(Graph.addCompactUnwind(CompactUnwindRecord{
          static_cast<SymbolId>(I),
          16,
          UINT32_C(0x01000000) | (static_cast<uint32_t>(I / 20 + 2) << 16) |
              First | (Second << 3),
          {},
          {},
          {}}));
    }
    ASSERT_TRUE(reserveMachOUnwindInfo(Graph));
    ASSERT_TRUE(MachOWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    ASSERT_TRUE(populateMachOUnwindInfo(Graph));
    const auto *Unwind = findGraphSection(Graph, SectionPurpose::UnwindInfo);
    ASSERT_NE(Unwind, nullptr);
    const size_t Index =
        readInteger(Unwind->Content, 20, 4, Endianness::Little);
    const size_t Page =
        readInteger(Unwind->Content, Index + 4, 4, Endianness::Little);
    EXPECT_EQ(readInteger(Unwind->Content, Page, 4, Endianness::Little), 2U);
    EXPECT_EQ(readInteger(Unwind->Content, Page + 6, 2, Endianness::Little),
              FunctionCount);
  }

  // Merge adjacent records.
  {
    struct Case {
      Target Architecture;
      size_t Functions;
      std::vector<SymbolId> Records;
      uint32_t Encoding;
      size_t Entries;
    };
    const std::array<Case, 4> Cases{{
        {Target::AArch64, 2, {0, 1}, 0x02000000, 1},
        {Target::X86_64, 2, {0, 1}, 0x01000000, 1},
        {Target::AArch64, 3, {0, 2}, 0x02000000, 3},
        {Target::AArch64, 2, {0, 1}, 0x42000000, 2},
    }};
    for (const auto &Test : Cases) {
      auto Graph = makeMachOCompactGraph(Test.Architecture, Test.Functions);
      auto LSDA = Graph.addSymbol(Symbol{"lsda", 2, 0, 4, false});
      ASSERT_TRUE(LSDA);
      const bool HasLSDA = (Test.Encoding & UINT32_C(0x40000000)) != 0;
      for (const SymbolId Function : Test.Records) {
        ASSERT_TRUE(Graph.addCompactUnwind(CompactUnwindRecord{
            Function,
            16,
            Test.Encoding,
            {},
            HasLSDA ? std::optional<SymbolId>(*LSDA) : std::nullopt,
            {}}));
      }
      ASSERT_TRUE(reserveMachOUnwindInfo(Graph));
      ASSERT_TRUE(MachOWriter::layout(Graph));
      ASSERT_TRUE(applyRelocations(Graph));
      ASSERT_TRUE(populateMachOUnwindInfo(Graph));
      const auto *Unwind = findGraphSection(Graph, SectionPurpose::UnwindInfo);
      ASSERT_NE(Unwind, nullptr);
      const size_t Index =
          readInteger(Unwind->Content, 20, 4, Endianness::Little);
      const size_t Page =
          readInteger(Unwind->Content, Index + 4, 4, Endianness::Little);
      EXPECT_EQ(readInteger(Unwind->Content, Page + 6, 2, Endianness::Little),
                Test.Entries);
      EXPECT_EQ(readInteger(Unwind->Content, Index + 12, 4, Endianness::Little),
                Graph.getSections()[0].Address + Test.Records.back() * 16 + 16);
    }
  }

  // Store local encodings in a compressed page.
  {
    constexpr size_t Count = 128;
    auto Graph = makeMachOCompactGraph(Target::AArch64, Count);
    for (size_t I = 0; I < Count; ++I) {
      ASSERT_TRUE(Graph.addCompactUnwind(CompactUnwindRecord{
          static_cast<SymbolId>(I),
          16,
          UINT32_C(0x02000000) | (static_cast<uint32_t>(I) << 12),
          {},
          {},
          {}}));
    }
    ASSERT_TRUE(reserveMachOUnwindInfo(Graph));
    ASSERT_TRUE(MachOWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    ASSERT_TRUE(populateMachOUnwindInfo(Graph));
    const auto *Unwind = findGraphSection(Graph, SectionPurpose::UnwindInfo);
    ASSERT_NE(Unwind, nullptr);
    const auto &Content = Unwind->Content;
    EXPECT_EQ(readInteger(Content, 8, 4, Endianness::Little), 127U);
    const size_t Index = readInteger(Content, 20, 4, Endianness::Little);
    const size_t Page = readInteger(Content, Index + 4, 4, Endianness::Little);
    ASSERT_EQ(readInteger(Content, Page, 4, Endianness::Little), 3U);
    EXPECT_EQ(readInteger(Content, Page + 6, 2, Endianness::Little), Count);
    ASSERT_EQ(readInteger(Content, Page + 10, 2, Endianness::Little), 1U);
    const size_t Encodings =
        Page + readInteger(Content, Page + 8, 2, Endianness::Little);
    EXPECT_EQ(readInteger(Content, Encodings, 4, Endianness::Little),
              UINT32_C(0x02000000));
  }

  // Mark the gaps between records.
  {
    LinkGraph Graph(Target::AArch64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Graph.beginInput("gap-coverage.o"));
    auto Text = Graph.addSection(Section{"__text", SectionKind::Text, 4, 48, 0,
                                         0, std::vector<WasmEdge::Byte>(48),
                                         SectionPurpose::Default, 0x1000});
    ASSERT_TRUE(Text);
    auto First = Graph.addSymbol(Symbol{"_f0", *Text, 0, 16, true, {}, true});
    auto Last = Graph.addSymbol(Symbol{"_f2", *Text, 32, 16, true, {}, true});
    ASSERT_TRUE(First && Last);
    ASSERT_TRUE(Graph.addCompactUnwind(
        CompactUnwindRecord{*First, 16, 0x02000000, {}, {}, {}}));
    ASSERT_TRUE(Graph.addCompactUnwind(
        CompactUnwindRecord{*Last, 16, 0x02000000, {}, {}, {}}));

    ASSERT_TRUE(Graph.pruneUnreferencedMachOEHFrame());
    ASSERT_TRUE(reserveMachOUnwindInfo(Graph));
    ASSERT_TRUE(MachOWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    ASSERT_TRUE(populateMachOUnwindInfo(Graph));

    const uint64_t TextAddress = Graph.getSections()[*Text].Address;
    uint32_t Encoding = UINT32_MAX;
    ASSERT_TRUE(findUnwindEncoding(Graph, TextAddress + 4, Encoding));
    EXPECT_EQ(Encoding, UINT32_C(0x02000000));
    ASSERT_TRUE(findUnwindEncoding(Graph, TextAddress + 20, Encoding));
    EXPECT_EQ(Encoding, 0U);
    ASSERT_TRUE(findUnwindEncoding(Graph, TextAddress + 36, Encoding));
    EXPECT_EQ(Encoding, UINT32_C(0x02000000));
  }
}

TEST(NativeWriterMachOTest, EmitsContentDerivedUUIDLoadCommand) {
  const auto Build = [](size_t FunctionCount) {
    auto Graph = makeMachOCompactGraph(Target::X86_64, FunctionCount);
    EXPECT_TRUE(MachOWriter::layout(Graph));
    EXPECT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    EXPECT_TRUE(MachOWriter::write(Graph, Output));
    return Bytes;
  };
  const auto FirstUUID = findMachOUUID(Build(2));
  ASSERT_TRUE(FirstUUID.has_value());
  EXPECT_NE(*FirstUUID, (std::array<uint8_t, 16>{}));
  EXPECT_EQ((*FirstUUID)[6] & 0xF0, 0x30);
  EXPECT_EQ((*FirstUUID)[8] & 0xC0, 0x80);
  const auto RepeatUUID = findMachOUUID(Build(2));
  ASSERT_TRUE(RepeatUUID.has_value());
  EXPECT_EQ(*FirstUUID, *RepeatUUID);
  const auto OtherUUID = findMachOUUID(Build(3));
  ASSERT_TRUE(OtherUUID.has_value());
  EXPECT_NE(*FirstUUID, *OtherUUID);
}

TEST(NativeWriterMachOTest, UnwindInfoDwarfEntry) {
  // Test the DWARF entries of __unwind_info.
  //
  //   1.  Encode the FDE offset from the start of the EH frame.
  //   2.  Keep FDEs without a record next to compact records.
  //   3.  Add an entry for an FDE between two records.
  //   4.  Skip records of functions that have an FDE.

  // Encode the FDE offset from the start of the EH frame.
  {
    auto Graph = makeMachOCompactGraph(Target::AArch64, 1, 16);
    auto FDE = Graph.addSymbol(Symbol{"fde", 1, 12, 0, false});
    ASSERT_TRUE(FDE);
    ASSERT_TRUE(Graph.addEHFrameReference(EHFrameReference{1, 20, 0}));
    ASSERT_TRUE(Graph.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x03000000, {}, {}, *FDE}));
    ASSERT_TRUE(reserveMachOUnwindInfo(Graph));
    ASSERT_TRUE(MachOWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    ASSERT_TRUE(populateMachOUnwindInfo(Graph));
    const auto *Unwind = findGraphSection(Graph, SectionPurpose::UnwindInfo);
    ASSERT_NE(Unwind, nullptr);
    const size_t Index =
        readInteger(Unwind->Content, 20, 4, Endianness::Little);
    const size_t Page =
        readInteger(Unwind->Content, Index + 4, 4, Endianness::Little);
    ASSERT_EQ(readInteger(Unwind->Content, Page, 4, Endianness::Little), 2U);
    EXPECT_EQ(readInteger(Unwind->Content, Page + 12, 4, Endianness::Little),
              UINT32_C(0x0300000C));
  }

  // Keep FDEs without a record next to compact records.
  {
    LinkGraph Source(Target::AArch64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Source.beginInput("dwarf-source.o"));
    auto SourceText = Source.addSection(Section{
        "__text", SectionKind::Text, 4, 16, 0, 0,
        std::vector<WasmEdge::Byte>(16), SectionPurpose::Default, 0x1000});
    ASSERT_TRUE(SourceText);
    auto SourceFunction =
        Source.addSymbol(Symbol{"_f1", *SourceText, 0, 16, true, {}, true});
    ASSERT_TRUE(SourceFunction);
    ASSERT_TRUE(Source.addCompactUnwind(
        CompactUnwindRecord{*SourceFunction, 16, 0x02000000, {}, {}, {}}));
    ASSERT_TRUE(convertCompactUnwindToEHFrame(Source));
    const auto SourceEH =
        std::find_if(Source.getSections().begin(), Source.getSections().end(),
                     [](const auto &Section) {
                       return Section.Purpose == SectionPurpose::EHFrame;
                     });
    ASSERT_NE(SourceEH, Source.getSections().end());
    ASSERT_EQ(Source.getEHFrameReferences().size(), 1U);

    LinkGraph Graph(Target::AArch64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Graph.beginInput("mixed-coverage.o"));
    auto Text = Graph.addSection(Section{"__text", SectionKind::Text, 4, 32, 0,
                                         0, std::vector<WasmEdge::Byte>(32),
                                         SectionPurpose::Default, 0x1000});
    auto EH = Graph.addSection(*SourceEH);
    ASSERT_TRUE(Text && EH);
    auto Compact = Graph.addSymbol(Symbol{"_f0", *Text, 0, 16, true, {}, true});
    auto Dwarf = Graph.addSymbol(Symbol{"_f1", *Text, 16, 16, true, {}, true});
    ASSERT_TRUE(Compact && Dwarf);
    ASSERT_TRUE(Graph.addEHFrameReference(EHFrameReference{
        *EH, Source.getEHFrameReferences()[0].Offset, *Dwarf}));
    ASSERT_TRUE(Graph.addCompactUnwind(
        CompactUnwindRecord{*Compact, 16, 0x02000000, {}, {}, {}}));

    ASSERT_TRUE(Graph.pruneUnreferencedMachOEHFrame());
    EXPECT_NE(findGraphSection(Graph, SectionPurpose::EHFrame), nullptr);
    ASSERT_TRUE(reserveMachOUnwindInfo(Graph));
    ASSERT_TRUE(MachOWriter::layout(Graph));
    ASSERT_TRUE(normalizeMachOEHFrame(Graph));
    ASSERT_TRUE(validateMachOEHFrameCoverage(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    ASSERT_TRUE(populateMachOUnwindInfo(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(MachOWriter::write(Graph, Output));
    auto Object =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                            Bytes.size()),
            "mixed-coverage.dylib"));
    ASSERT_TRUE(static_cast<bool>(Object));
    llvm::object::SectionRef Storage;
    EXPECT_NE(findSection(**Object, "__eh_frame", Storage), nullptr);
    EXPECT_NE(findSection(**Object, "__unwind_info", Storage), nullptr);

    const uint64_t TextAddress = Graph.getSections()[*Text].Address;
    const uint32_t ExpectedDwarf =
        UINT32_C(0x03000000) |
        static_cast<uint32_t>(Source.getEHFrameReferences()[0].Offset - 8);
    uint32_t Encoding = 0;
    ASSERT_TRUE(findUnwindEncoding(Graph, TextAddress, Encoding));
    EXPECT_EQ(Encoding, UINT32_C(0x02000000));
    ASSERT_TRUE(findUnwindEncoding(Graph, TextAddress + 16, Encoding));
    EXPECT_EQ(Encoding, ExpectedDwarf);
  }

  // Add an entry for an FDE between two records.
  {
    LinkGraph Source(Target::AArch64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Source.beginInput("dwarf-source.o"));
    auto SourceText = Source.addSection(Section{
        "__text", SectionKind::Text, 4, 16, 0, 0,
        std::vector<WasmEdge::Byte>(16), SectionPurpose::Default, 0x1000});
    ASSERT_TRUE(SourceText);
    auto SourceFunction =
        Source.addSymbol(Symbol{"_f1", *SourceText, 0, 16, true, {}, true});
    ASSERT_TRUE(SourceFunction);
    ASSERT_TRUE(Source.addCompactUnwind(
        CompactUnwindRecord{*SourceFunction, 16, 0x02000000, {}, {}, {}}));
    ASSERT_TRUE(convertCompactUnwindToEHFrame(Source));
    const auto SourceEH =
        std::find_if(Source.getSections().begin(), Source.getSections().end(),
                     [](const auto &Section) {
                       return Section.Purpose == SectionPurpose::EHFrame;
                     });
    ASSERT_NE(SourceEH, Source.getSections().end());
    ASSERT_EQ(Source.getEHFrameReferences().size(), 1U);

    LinkGraph Graph(Target::AArch64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Graph.beginInput("interleaved-coverage.o"));
    auto Text = Graph.addSection(Section{"__text", SectionKind::Text, 4, 48, 0,
                                         0, std::vector<WasmEdge::Byte>(48),
                                         SectionPurpose::Default, 0x1000});
    auto EH = Graph.addSection(*SourceEH);
    ASSERT_TRUE(Text && EH);
    auto First = Graph.addSymbol(Symbol{"_f0", *Text, 0, 16, true, {}, true});
    auto Middle = Graph.addSymbol(Symbol{"_f1", *Text, 16, 16, true, {}, true});
    auto Last = Graph.addSymbol(Symbol{"_f2", *Text, 32, 16, true, {}, true});
    ASSERT_TRUE(First && Middle && Last);
    ASSERT_TRUE(Graph.addEHFrameReference(EHFrameReference{
        *EH, Source.getEHFrameReferences()[0].Offset, *Middle}));
    ASSERT_TRUE(Graph.addCompactUnwind(
        CompactUnwindRecord{*First, 16, 0x02000000, {}, {}, {}}));
    ASSERT_TRUE(Graph.addCompactUnwind(
        CompactUnwindRecord{*Last, 16, 0x02000000, {}, {}, {}}));

    ASSERT_TRUE(Graph.pruneUnreferencedMachOEHFrame());
    ASSERT_TRUE(reserveMachOUnwindInfo(Graph));
    ASSERT_TRUE(MachOWriter::layout(Graph));
    ASSERT_TRUE(normalizeMachOEHFrame(Graph));
    ASSERT_TRUE(validateMachOEHFrameCoverage(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    ASSERT_TRUE(populateMachOUnwindInfo(Graph));

    const uint64_t TextAddress = Graph.getSections()[*Text].Address;
    const uint32_t ExpectedDwarf =
        UINT32_C(0x03000000) |
        static_cast<uint32_t>(Source.getEHFrameReferences()[0].Offset - 8);
    uint32_t Encoding = 0;
    ASSERT_TRUE(findUnwindEncoding(Graph, TextAddress, Encoding));
    EXPECT_EQ(Encoding, UINT32_C(0x02000000));
    ASSERT_TRUE(findUnwindEncoding(Graph, TextAddress + 16, Encoding));
    EXPECT_EQ(Encoding, ExpectedDwarf);
    ASSERT_TRUE(findUnwindEncoding(Graph, TextAddress + 32, Encoding));
    EXPECT_EQ(Encoding, UINT32_C(0x02000000));
  }

  // Skip records of functions that have an FDE.
  {
    for (const bool Relocated : {false, true}) {
      auto Graph = makeMachOCompactGraph(Target::AArch64, 2);
      if (Relocated) {
        for (const auto &[Section, Offset, Target] :
             std::array<std::tuple<SectionId, uint64_t, SymbolId>, 3>{
                 {{0, 0, 0}, {0, 16, 1}, {1, 8, 0}}}) {
          ASSERT_TRUE(Graph.addRelocation(Relocation{
              Section, Offset,
              static_cast<uint32_t>(llvm::MachO::ARM64_RELOC_UNSIGNED), Target,
              0, false, ObjectFormat::MachO, 8}));
        }
      } else {
        ASSERT_TRUE(Graph.addEHFrameReference(EHFrameReference{1, 8, 0}));
      }
      ASSERT_TRUE(Graph.addCompactUnwind(
          CompactUnwindRecord{0, 16, 0x02000000, {}, {}, {}}));
      Graph = rebuildWithSectionContent(
          Graph, 1, [](auto &Content) { Content[16] = 16; });
      const auto Frame = Graph.getSections()[1].Content;
      const size_t SectionCount = Graph.getSections().size();
      ASSERT_TRUE(convertCompactUnwindToEHFrame(Graph));
      EXPECT_EQ(Graph.getSections().size(), SectionCount);
      EXPECT_EQ(Graph.getSections()[1].Content, Frame);
    }

    auto Unterminated = rebuildWithSectionContent(
        makeMachOCompactGraph(Target::AArch64, 1), 1,
        [](auto &Content) { std::fill(Content.begin(), Content.end(), 0xFF); });
    ASSERT_TRUE(Unterminated.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x02000000, {}, {}, {}}));
    EXPECT_FALSE(convertCompactUnwindToEHFrame(Unterminated));
    EXPECT_EQ(Unterminated.getSections()[1].Content,
              std::vector<WasmEdge::Byte>(32, 0xFF));
  }
}

TEST(NativeWriterMachOTest, InvalidCompactUnwind) {
  // Test invalid compact unwind records.
  //
  //   1.  Reject invalid AArch64 records.
  //   2.  Reject invalid x86-64 records.
  //   3.  Reject the arm64e mode for AArch64.
  //   4.  Reject a symbol address that overflows.
  //   5.  Validate the records of a graph.

  // Reject invalid AArch64 records.
  {
    auto Personality = makeMachOCompactGraph(Target::AArch64, 1);
    auto PersonalitySymbol =
        Personality.addSymbol(Symbol{"personality", 0, 0, 0, false});
    ASSERT_TRUE(PersonalitySymbol);
    ASSERT_TRUE(Personality.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x02000000, *PersonalitySymbol, {}, {}}));
    EXPECT_FALSE(computeMachOUnwindInfoSize(Personality));

    auto TooManyPersonalities = makeMachOCompactGraph(Target::AArch64, 4);
    for (size_t I = 0; I < 4; ++I) {
      auto PersonalityValue = TooManyPersonalities.addSymbol(
          Symbol{"personality" + std::to_string(I), 0, I * 16, 0, false});
      ASSERT_TRUE(PersonalityValue);
      ASSERT_TRUE(TooManyPersonalities.addCompactUnwind(
          CompactUnwindRecord{static_cast<SymbolId>(I),
                              16,
                              0x02000000,
                              *PersonalityValue,
                              {},
                              {}}));
    }
    EXPECT_FALSE(computeMachOUnwindInfoSize(TooManyPersonalities));

    auto MissingLSDA = makeMachOCompactGraph(Target::AArch64, 1);
    ASSERT_TRUE(MissingLSDA.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x42000000, {}, {}, {}}));
    EXPECT_FALSE(computeMachOUnwindInfoSize(MissingLSDA));

    auto UnexpectedLSDA = makeMachOCompactGraph(Target::AArch64, 1);
    auto UnexpectedLSDASymbol =
        UnexpectedLSDA.addSymbol(Symbol{"lsda", 2, 0, 4, false});
    ASSERT_TRUE(UnexpectedLSDASymbol);
    ASSERT_TRUE(UnexpectedLSDA.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x02000000, {}, *UnexpectedLSDASymbol, {}}));
    EXPECT_FALSE(computeMachOUnwindInfoSize(UnexpectedLSDA));

    auto MissingFDE = makeMachOCompactGraph(Target::AArch64, 1);
    auto FDE = MissingFDE.addSymbol(Symbol{"fde", 1, 0, 0, false});
    ASSERT_TRUE(FDE);
    ASSERT_TRUE(MissingFDE.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x03000000, {}, {}, *FDE}));
    EXPECT_FALSE(computeMachOUnwindInfoSize(MissingFDE));

    auto DwarfLSDA = makeMachOCompactGraph(Target::AArch64, 1);
    auto DwarfFDE = DwarfLSDA.addSymbol(Symbol{"fde", 1, 12, 0, false});
    auto DwarfLSDASymbol = DwarfLSDA.addSymbol(Symbol{"lsda", 2, 0, 4, false});
    ASSERT_TRUE(DwarfFDE && DwarfLSDASymbol);
    ASSERT_TRUE(DwarfLSDA.addEHFrameReference(EHFrameReference{1, 20, 0}));
    ASSERT_TRUE(DwarfLSDA.addCompactUnwind(CompactUnwindRecord{
        0, 16, 0x03000000, {}, *DwarfLSDASymbol, *DwarfFDE}));
    EXPECT_FALSE(computeMachOUnwindInfoSize(DwarfLSDA));

    auto MultipleEH = makeMachOCompactGraph(Target::AArch64, 1);
    auto MultipleFDE = MultipleEH.addSymbol(Symbol{"fde", 1, 12, 0, false});
    ASSERT_TRUE(MultipleFDE);
    ASSERT_TRUE(MultipleEH.addEHFrameReference(EHFrameReference{1, 20, 0}));
    ASSERT_TRUE(MultipleEH.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x03000000, {}, {}, *MultipleFDE}));
    ASSERT_TRUE(MultipleEH.addSection(
        Section{"__eh_frame", SectionKind::Unwind, 8, 4, 0, 0,
                std::vector<WasmEdge::Byte>(4), SectionPurpose::EHFrame}));
    EXPECT_FALSE(computeMachOUnwindInfoSize(MultipleEH));

    for (const auto Purpose :
         {SectionPurpose::UnwindInfo, SectionPurpose::CompactUnwind}) {
      auto Existing = makeMachOCompactGraph(Target::AArch64, 1);
      ASSERT_TRUE(Existing.addCompactUnwind(
          CompactUnwindRecord{0, 16, 0x02000000, {}, {}, {}}));
      ASSERT_TRUE(Existing.addSection(
          Section{Purpose == SectionPurpose::UnwindInfo ? "__unwind_info"
                                                        : "__compact_unwind",
                  SectionKind::Unwind, 4, 4, 0, 0,
                  std::vector<WasmEdge::Byte>(4), Purpose}));
      EXPECT_FALSE(reserveMachOUnwindInfo(Existing));
    }

    auto Overflow = makeMachOCompactGraph(Target::AArch64, 1);
    ASSERT_TRUE(Overflow.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x02000000, {}, {}, {}}));
    ASSERT_TRUE(reserveMachOUnwindInfo(Overflow));
    ASSERT_TRUE(MachOWriter::layout(Overflow));
    ASSERT_TRUE(Overflow.setSectionAddress(0, UINT64_C(1) << 32));
    ASSERT_TRUE(applyRelocations(Overflow));
    EXPECT_FALSE(populateMachOUnwindInfo(Overflow));

    auto LSDAOverflow = makeMachOCompactGraph(Target::AArch64, 1);
    auto LSDA = LSDAOverflow.addSymbol(Symbol{"lsda", 2, 0, 4, false});
    ASSERT_TRUE(LSDA);
    ASSERT_TRUE(LSDAOverflow.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x42000000, {}, *LSDA, {}}));
    ASSERT_TRUE(reserveMachOUnwindInfo(LSDAOverflow));
    ASSERT_TRUE(MachOWriter::layout(LSDAOverflow));
    ASSERT_TRUE(LSDAOverflow.setSectionAddress(2, UINT64_C(1) << 32));
    ASSERT_TRUE(applyRelocations(LSDAOverflow));
    EXPECT_FALSE(populateMachOUnwindInfo(LSDAOverflow));

    auto Malformed = makeMachOCompactGraph(Target::AArch64, 1);
    ASSERT_TRUE(Malformed.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x02000000, {}, {}, {}}));
    auto &Record =
        const_cast<CompactUnwindRecord &>(Malformed.getCompactUnwind()[0]);
    Record.Encoding = 0x0F000000;
    EXPECT_FALSE(computeMachOUnwindInfoSize(Malformed));

    for (const uint32_t Encoding :
         {UINT32_C(0x02000020), UINT32_C(0x02000040), UINT32_C(0x04000020),
          UINT32_C(0x04001000)}) {
      auto InvalidARM = makeMachOCompactGraph(Target::AArch64, 1);
      ASSERT_TRUE(InvalidARM.addCompactUnwind(
          CompactUnwindRecord{0, 16, Encoding, {}, {}, {}}));
      EXPECT_FALSE(computeMachOUnwindInfoSize(InvalidARM)) << Encoding;
    }
  }

  // Reject invalid x86-64 records.
  {
    for (const uint32_t Encoding :
         {UINT32_C(0x01000006), UINT32_C(0x01000009), UINT32_C(0x02000000),
          UINT32_C(0x03000000), UINT32_C(0x00000000), UINT32_C(0x05000000),
          UINT32_C(0x02012000), UINT32_C(0x01008000), UINT32_C(0x01000200),
          UINT32_C(0x01000007)}) {
      auto InvalidX86 = makeMachOCompactGraph(Target::X86_64, 1);
      ASSERT_TRUE(InvalidX86.addCompactUnwind(
          CompactUnwindRecord{0, 16, Encoding, {}, {}, {}}));
      EXPECT_FALSE(computeMachOUnwindInfoSize(InvalidX86)) << Encoding;
    }
    auto ValidHoles = makeMachOCompactGraph(Target::X86_64, 1);
    ASSERT_TRUE(ValidHoles.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x01040081, {}, {}, {}}));
    EXPECT_TRUE(computeMachOUnwindInfoSize(ValidHoles));
  }

  // Reject the arm64e mode for AArch64.
  {
    auto Graph = makeMachOCompactGraph(Target::AArch64, 1);
    ASSERT_TRUE(Graph.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x05000000, {}, {}, {}}));
    EXPECT_FALSE(computeMachOUnwindInfoSize(Graph));
  }

  // Reject a symbol address that overflows.
  {
    auto FunctionOverflow = makeMachOCompactGraph(Target::AArch64, 1);
    ASSERT_TRUE(FunctionOverflow.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x02000000, {}, {}, {}}));
    ASSERT_TRUE(reserveMachOUnwindInfo(FunctionOverflow));
    ASSERT_TRUE(MachOWriter::layout(FunctionOverflow));
    ASSERT_TRUE(FunctionOverflow.setSectionAddress(0, UINT64_MAX - 7));
    auto &OverflowSymbol =
        const_cast<Symbol &>(FunctionOverflow.getSymbols().front());
    OverflowSymbol.Offset = 8;
    EXPECT_FALSE(applyRelocations(FunctionOverflow));

    auto RangeOverflow = makeMachOCompactGraph(Target::AArch64, 1);
    ASSERT_TRUE(RangeOverflow.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x02000000, {}, {}, {}}));
    ASSERT_TRUE(reserveMachOUnwindInfo(RangeOverflow));
    ASSERT_TRUE(MachOWriter::layout(RangeOverflow));
    ASSERT_TRUE(RangeOverflow.setSectionAddress(0, UINT64_MAX - 15));
    ASSERT_TRUE(applyRelocations(RangeOverflow));
    EXPECT_FALSE(populateMachOUnwindInfo(RangeOverflow));
  }

  // Validate the records of a graph.
  {
    LinkGraph ELF(Target::AArch64, Endianness::Little);
    ASSERT_TRUE(ELF.beginInput("elf.o"));
    EXPECT_TRUE(validateCompactUnwind(ELF));

    struct Case {
      uint32_t Encoding;
      bool Personality;
      bool FDE;
      bool Valid;
    };
    const std::array<Case, 7> Cases{{
        {0x02000000, false, false, true},
        {0x02000000, true, false, false},
        {0x42000000, false, false, false},
        {0x03000000, false, false, false},
        {0x02000000, false, true, false},
        {0x02000020, false, false, false},
        {0x12000000, false, false, false},
    }};
    for (const auto &Test : Cases) {
      auto Graph = makeMachOCompactGraph(Target::AArch64, 1);
      auto Extra = Graph.addSymbol(Symbol{"extra", 1, 12, 0, false});
      ASSERT_TRUE(Extra);
      ASSERT_TRUE(Graph.addCompactUnwind(CompactUnwindRecord{
          0,
          16,
          Test.Encoding,
          Test.Personality ? std::optional<SymbolId>(*Extra) : std::nullopt,
          {},
          Test.FDE ? std::optional<SymbolId>(*Extra) : std::nullopt}));
      EXPECT_EQ(static_cast<bool>(validateCompactUnwind(Graph)), Test.Valid)
          << Test.Encoding;
    }
  }
}

TEST(NativeWriterMachOTest, UnwindInfoSize) {
  // Test the size of __unwind_info.
  //
  //   1.  Compute the size across the limit of a regular page.
  //   2.  Fit the size to the final pages.
  //   3.  Limit the reserved common encodings.
  //   4.  Count every LSDA entry.

  // Compute the size across the limit of a regular page.
  {
    const auto MakeGraph = [](size_t Count) {
      auto Graph = makeMachOCompactGraph(Target::AArch64, Count);
      for (size_t I = 0; I < Count; ++I) {
        EXPECT_TRUE(Graph.addCompactUnwind(CompactUnwindRecord{
            static_cast<SymbolId>(I), 16, 0x02000000, {}, {}, {}}));
      }
      return Graph;
    };

    auto LastOnePage = MakeGraph(255);
    auto FirstTwoPages = MakeGraph(256);
    auto OnePageSize = computeMachOUnwindInfoSize(LastOnePage);
    auto TwoPageSize = computeMachOUnwindInfoSize(FirstTwoPages);
    ASSERT_TRUE(OnePageSize && TwoPageSize);
    EXPECT_EQ(*OnePageSize, 4152U);
    EXPECT_EQ(*TwoPageSize, 8260U);
    EXPECT_EQ(*TwoPageSize - *OnePageSize, 4096U + 12U);

    ASSERT_TRUE(reserveMachOUnwindInfo(LastOnePage));
    ASSERT_TRUE(reserveMachOUnwindInfo(FirstTwoPages));
    EXPECT_EQ(LastOnePage.getSections().back().Content.size(), *OnePageSize);
    EXPECT_EQ(FirstTwoPages.getSections().back().Content.size(), *TwoPageSize);
  }

  // Fit the size to the final pages.
  {
    constexpr size_t FunctionCount = 1022;
    auto Graph = makeMachOCompactGraph(Target::AArch64, FunctionCount);
    for (size_t I = 0; I < FunctionCount; ++I) {
      ASSERT_TRUE(Graph.addCompactUnwind(CompactUnwindRecord{
          static_cast<SymbolId>(I), 16, 0x02000000, {}, {}, {}}));
    }
    auto Reserved = computeMachOUnwindInfoSize(Graph);
    ASSERT_TRUE(Reserved);
    ASSERT_TRUE(reserveMachOUnwindInfo(Graph));
    ASSERT_TRUE(MachOWriter::layout(Graph));
    const uint64_t TextAddress = Graph.getSections()[0].Address;
    ASSERT_TRUE(fitMachOUnwindInfo(Graph));
    ASSERT_TRUE(MachOWriter::layout(Graph));
    EXPECT_EQ(Graph.getSections()[0].Address, TextAddress);
    ASSERT_TRUE(applyRelocations(Graph));
    ASSERT_TRUE(populateMachOUnwindInfo(Graph));

    // The adjacent records merge into one entry, so one page is enough.
    const auto *Unwind = findGraphSection(Graph, SectionPurpose::UnwindInfo);
    ASSERT_NE(Unwind, nullptr);
    EXPECT_LT(Unwind->Content.size(), *Reserved);
    EXPECT_EQ(Unwind->Content.size(), 28U + 4U + 2U * 12U + 4096U);
    EXPECT_EQ(readInteger(Unwind->Content, 24, 4, Endianness::Little), 2U);
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(MachOWriter::write(Graph, Output));
  }

  // Limit the reserved common encodings.
  {
    const auto MakeGraph = [](size_t Count) {
      auto Graph = makeMachOCompactGraph(Target::AArch64, Count);
      for (size_t I = 0; I < Count; ++I) {
        EXPECT_TRUE(Graph.addCompactUnwind(CompactUnwindRecord{
            static_cast<SymbolId>(I),
            16,
            UINT32_C(0x02000000) | (static_cast<uint32_t>(I) << 12),
            {},
            {},
            {}}));
      }
      return Graph;
    };

    auto AtLimit = computeMachOUnwindInfoSize(MakeGraph(127));
    auto AboveLimit = computeMachOUnwindInfoSize(MakeGraph(128));
    ASSERT_TRUE(AtLimit && AboveLimit);
    EXPECT_EQ(*AtLimit, 4656U);
    EXPECT_EQ(*AboveLimit, *AtLimit);
  }

  // Count every LSDA entry.
  {
    constexpr size_t Count = 511;
    auto WithoutLSDA = makeMachOCompactGraph(Target::AArch64, Count);
    auto WithLSDA = makeMachOCompactGraph(Target::AArch64, Count);
    auto LSDA = WithLSDA.addSymbol(Symbol{"lsda", 2, 0, 4, false});
    ASSERT_TRUE(LSDA);
    for (size_t I = 0; I < Count; ++I) {
      ASSERT_TRUE(WithoutLSDA.addCompactUnwind(CompactUnwindRecord{
          static_cast<SymbolId>(I), 16, 0x02000000, {}, {}, {}}));
      ASSERT_TRUE(WithLSDA.addCompactUnwind(CompactUnwindRecord{
          static_cast<SymbolId>(I), 16, 0x42000000, {}, *LSDA, {}}));
    }
    auto BaseSize = computeMachOUnwindInfoSize(WithoutLSDA);
    auto LSDASize = computeMachOUnwindInfoSize(WithLSDA);
    ASSERT_TRUE(BaseSize && LSDASize);
    EXPECT_EQ(*LSDASize - *BaseSize, Count * 8U);
    EXPECT_TRUE(reserveMachOUnwindInfo(WithLSDA));
  }
}

TEST(NativeWriterMachOTest, PruneEHFrame) {
  // Test the pruning of the EH frame.
  //
  //   1.  Prune an unreferenced EH frame.
  //   2.  Rebuild the indexes after the pruning.
  //   3.  Reject more than two relocations at one site.
  //   4.  Keep an EH frame that a compact record needs.
  //   5.  Leave a graph with an EH frame only unchanged.

  // Prune an unreferenced EH frame.
  {
    auto Graph = makeMachOCompactGraph(Target::AArch64, 1);
    auto FDE = Graph.addSymbol(Symbol{"fde", 1, 0, 4, false});
    auto LSDA = Graph.addSymbol(Symbol{"lsda", 2, 0, 4, false});
    ASSERT_TRUE(FDE && LSDA);
    ASSERT_TRUE(Graph.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x42000000, {}, *LSDA, {}}));
    ASSERT_TRUE(Graph.pruneUnreferencedMachOEHFrame());
    EXPECT_EQ(findGraphSection(Graph, SectionPurpose::EHFrame), nullptr);
    ASSERT_TRUE(Graph.validate());
    EXPECT_FALSE(Graph.addSymbol(Symbol{"lsda", 1, 0, 4, false}));
    EXPECT_TRUE(Graph.addSymbol(Symbol{"fde", 1, 0, 4, false}));
    ASSERT_TRUE(Graph.getCompactUnwind()[0].LSDA);
    EXPECT_EQ(Graph.getSymbols()[*Graph.getCompactUnwind()[0].LSDA].Section,
              1U);
    ASSERT_TRUE(reserveMachOUnwindInfo(Graph));
    ASSERT_TRUE(MachOWriter::layout(Graph));
    ASSERT_TRUE(normalizeMachOEHFrame(Graph));
    ASSERT_TRUE(validateMachOEHFrameCoverage(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    ASSERT_TRUE(populateMachOUnwindInfo(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(MachOWriter::write(Graph, Output));
    auto Object =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                            Bytes.size()),
            "compact-no-eh.dylib"));
    ASSERT_TRUE(static_cast<bool>(Object));
    llvm::object::SectionRef Storage;
    EXPECT_EQ(findSection(**Object, "__eh_frame", Storage), nullptr);
    EXPECT_NE(findSection(**Object, "__unwind_info", Storage), nullptr);
  }

  // Rebuild the indexes after the pruning.
  {
    auto Graph = makeMachOCompactGraph(Target::AArch64, 1);
    auto FDE = Graph.addSymbol(Symbol{"fde", 1, 0, 4, false});
    auto LSDA = Graph.addSymbol(Symbol{"lsda", 2, 0, 4, false});
    ASSERT_TRUE(FDE && LSDA);
    ASSERT_TRUE(Graph.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x42000000, {}, *LSDA, {}}));
    ASSERT_TRUE(Graph.pruneUnreferencedMachOEHFrame());

    EXPECT_FALSE(Graph.addSymbol(Symbol{"lsda", 1, 0, 4, false}));
    EXPECT_TRUE(Graph.addSymbol(Symbol{"fde", 1, 0, 4, false}));
    auto AddedSection = Graph.addSection(
        Section{"__data", SectionKind::Data, 8, 8, 0, 0,
                std::vector<WasmEdge::Byte>(8), SectionPurpose::Default});
    ASSERT_TRUE(AddedSection);
    auto Added =
        Graph.addSymbol(Symbol{"after-prune", *AddedSection, 0, 8, false});
    ASSERT_TRUE(Added);
    EXPECT_FALSE(
        Graph.addSymbol(Symbol{"after-prune", *AddedSection, 0, 8, false}));
    ASSERT_TRUE(Graph.addRebase(
        Rebase{*AddedSection, 0, 1, 0, 8, ObjectFormat::MachO}));
    ASSERT_TRUE(Graph.addRebase(
        Rebase{*AddedSection, 6, 1, 0, 2, ObjectFormat::MachO}));
    EXPECT_FALSE(Graph.validate());
  }

  // Reject more than two relocations at one site.
  {
    auto Graph = makeMachOCompactGraph(Target::AArch64, 2);
    ASSERT_TRUE(Graph.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x02000000, {}, {}, {}}));
    for (const uint64_t Offset : {UINT64_C(0), UINT64_C(8), UINT64_C(16)}) {
      ASSERT_TRUE(Graph.addRelocation(
          Relocation{0, Offset, llvm::MachO::ARM64_RELOC_UNSIGNED, 0, 0, false,
                     ObjectFormat::MachO, 8}));
    }
    auto &Relocations =
        const_cast<std::vector<Relocation> &>(Graph.getRelocations());
    Relocations[1].Offset = 0;
    Relocations[2].Offset = 0;

    const auto Sections = Graph.getSections();
    const auto Symbols = Graph.getSymbols();
    const auto Rebases = Graph.getRebases();
    const auto References = Graph.getEHFrameReferences();
    const auto CompactUnwind = Graph.getCompactUnwind();
    const auto State = Graph.getMachOUnwindInfoState();
    const auto Applied = Graph.isRelocated();
    const auto Result = Graph.pruneUnreferencedMachOEHFrame();

    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message, "overlapping relocation patches");
    EXPECT_EQ(Graph.getSections().size(), Sections.size());
    EXPECT_EQ(Graph.getSymbols().size(), Symbols.size());
    EXPECT_EQ(Graph.getRelocations().size(), Relocations.size());
    EXPECT_EQ(Graph.getRebases().size(), Rebases.size());
    EXPECT_EQ(Graph.getEHFrameReferences().size(), References.size());
    EXPECT_EQ(Graph.getCompactUnwind().size(), CompactUnwind.size());
    EXPECT_EQ(Graph.getMachOUnwindInfoState(), State);
    EXPECT_EQ(Graph.isRelocated(), Applied);
    for (size_t I = 0; I < Sections.size(); ++I) {
      EXPECT_EQ(Graph.getSections()[I].Name, Sections[I].Name);
      EXPECT_EQ(Graph.getSections()[I].Content, Sections[I].Content);
    }
    for (size_t I = 0; I < Symbols.size(); ++I) {
      EXPECT_EQ(Graph.getSymbols()[I].Name, Symbols[I].Name);
      EXPECT_EQ(Graph.getSymbols()[I].Section, Symbols[I].Section);
      EXPECT_EQ(Graph.getSymbols()[I].Offset, Symbols[I].Offset);
    }
    for (size_t I = 0; I < Relocations.size(); ++I) {
      EXPECT_EQ(Graph.getRelocations()[I].Section, Relocations[I].Section);
      EXPECT_EQ(Graph.getRelocations()[I].Offset, Relocations[I].Offset);
      EXPECT_EQ(Graph.getRelocations()[I].Symbol, Relocations[I].Symbol);
    }
  }

  // Keep an EH frame that a compact record needs.
  {
    auto Graph = makeMachOCompactGraph(Target::AArch64, 1);
    auto FDE = Graph.addSymbol(Symbol{"fde", 1, 12, 0, false});
    ASSERT_TRUE(FDE);
    ASSERT_TRUE(Graph.addEHFrameReference(EHFrameReference{1, 20, 0}));
    ASSERT_TRUE(Graph.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x03000000, {}, {}, *FDE}));
    const auto Sections = Graph.getSections().size();
    ASSERT_TRUE(Graph.pruneUnreferencedMachOEHFrame());
    EXPECT_EQ(Graph.getSections().size(), Sections);
    EXPECT_NE(findGraphSection(Graph, SectionPurpose::EHFrame), nullptr);
  }

  // Leave a graph with an EH frame only unchanged.
  {
    auto Graph = makeMachOGraph(Target::X86_64);
    const auto Sections = Graph.getSections();
    const auto Symbols = Graph.getSymbols();
    ASSERT_TRUE(Graph.pruneUnreferencedMachOEHFrame());
    ASSERT_EQ(Graph.getSections().size(), Sections.size());
    ASSERT_EQ(Graph.getSymbols().size(), Symbols.size());
    for (size_t I = 0; I < Sections.size(); ++I) {
      EXPECT_EQ(Graph.getSections()[I].Name, Sections[I].Name);
      EXPECT_EQ(Graph.getSections()[I].Purpose, Sections[I].Purpose);
    }
  }
}

TEST(NativeWriterMachOTest, UnwindInfoState) {
  // Test the states of __unwind_info.
  //
  //   1.  Reject a graph without the final section.
  //   2.  Track whether the section has its content.
  //   3.  Reject changes to the graph after the content is written.
  //   4.  Reject an EH frame conversion after the content is written.
  //   5.  Keep the section reserved when the content fails.
  //   6.  Do not accept a section that was added by hand.
  //   7.  Reject invalid input for the content.

  // Reject a graph without the final section.
  {
    auto Graph = makeMachOCompactGraph(Target::AArch64, 1);
    ASSERT_TRUE(Graph.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x02000000, {}, {}, {}}));
    EXPECT_FALSE(MachOWriter::layout(Graph));

    ASSERT_TRUE(reserveMachOUnwindInfo(Graph));
    EXPECT_EQ(Graph.getMachOUnwindInfoState(), MachOUnwindInfoState::Reserved);
    ASSERT_TRUE(MachOWriter::layout(Graph));
    EXPECT_EQ(Graph.getMachOUnwindInfoState(), MachOUnwindInfoState::Reserved);
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    EXPECT_FALSE(MachOWriter::write(Graph, Output));
    EXPECT_TRUE(Bytes.empty());
  }

  // Track whether the section has its content.
  {
    auto Graph = makeMachOCompactGraph(Target::AArch64, 1);
    ASSERT_TRUE(Graph.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x02000000, {}, {}, {}}));
    EXPECT_EQ(Graph.getMachOUnwindInfoState(), MachOUnwindInfoState::None);
    ASSERT_TRUE(reserveMachOUnwindInfo(Graph));
    EXPECT_EQ(Graph.getMachOUnwindInfoState(), MachOUnwindInfoState::Reserved);
    ASSERT_TRUE(MachOWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    ASSERT_TRUE(populateMachOUnwindInfo(Graph));
    EXPECT_EQ(Graph.getMachOUnwindInfoState(), MachOUnwindInfoState::Populated);
    const auto Unwind =
        std::find_if(Graph.getSections().begin(), Graph.getSections().end(),
                     [](const auto &Section) {
                       return Section.Purpose == SectionPurpose::UnwindInfo;
                     });
    ASSERT_NE(Unwind, Graph.getSections().end());
    const auto UnwindId =
        static_cast<SectionId>(Unwind - Graph.getSections().begin());
    const auto Content = Unwind->Content;
    EXPECT_EQ(Graph.getSections()[UnwindId].Content, Content);
    EXPECT_EQ(Graph.getMachOUnwindInfoState(), MachOUnwindInfoState::Populated);
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    EXPECT_TRUE(MachOWriter::write(Graph, Output));
  }

  // Reject changes to the graph after the content is written.
  {
    const auto MakePopulated = [] {
      auto Graph = makeMachOCompactGraph(Target::AArch64, 1);
      EXPECT_TRUE(Graph.addCompactUnwind(
          CompactUnwindRecord{0, 16, 0x02000000, {}, {}, {}}));
      EXPECT_TRUE(reserveMachOUnwindInfo(Graph));
      EXPECT_TRUE(MachOWriter::layout(Graph));
      EXPECT_TRUE(applyRelocations(Graph));
      EXPECT_TRUE(populateMachOUnwindInfo(Graph));
      return Graph;
    };

    auto SectionGraph = MakePopulated();
    EXPECT_FALSE(SectionGraph.addSection(
        Section{"__late", SectionKind::Data, 1, 1, 0, 0, {0}}));
    auto SymbolGraph = MakePopulated();
    EXPECT_FALSE(SymbolGraph.addSymbol(Symbol{"late", 0, 0, 0, false}));
    auto CompactGraph = MakePopulated();
    EXPECT_FALSE(CompactGraph.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x02000000, {}, {}, {}}));
    auto RelocationGraph = MakePopulated();
    EXPECT_FALSE(RelocationGraph.addRelocation(
        Relocation{0, 0, llvm::MachO::ARM64_RELOC_UNSIGNED, 0, 0, false,
                   ObjectFormat::MachO, 8}));
    auto RebaseGraph = MakePopulated();
    EXPECT_FALSE(RebaseGraph.addRebase(Rebase{
        0, 0, llvm::MachO::ARM64_RELOC_UNSIGNED, 0, 8, ObjectFormat::MachO}));
    auto EHReferenceGraph = MakePopulated();
    EXPECT_FALSE(
        EHReferenceGraph.addEHFrameReference(EHFrameReference{1, 0, 0}));
    auto AddressGraph = MakePopulated();
    EXPECT_FALSE(AddressGraph.setSectionAddress(0, 4096));
    auto FileOffsetGraph = MakePopulated();
    EXPECT_FALSE(FileOffsetGraph.setSectionFileOffset(0, 4096));
    auto LinkedGraph = MakePopulated();
    EXPECT_FALSE(LinkedGraph.setLinkedSection(0, 1));
    auto PruneGraph = MakePopulated();
    EXPECT_FALSE(PruneGraph.pruneUnreferencedMachOEHFrame());

    auto RelocatedGraph = MakePopulated();
    EXPECT_FALSE(applyRelocations(RelocatedGraph));
  }

  // Reject an EH frame conversion after the content is written.
  {
    auto Graph = makeMachOCompactGraph(Target::AArch64, 1);
    ASSERT_TRUE(Graph.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x02000000, {}, {}, {}}));
    ASSERT_TRUE(reserveMachOUnwindInfo(Graph));
    ASSERT_TRUE(MachOWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    ASSERT_TRUE(populateMachOUnwindInfo(Graph));
    const auto Sections = Graph.getSections();
    const auto References = Graph.getEHFrameReferences();
    const auto State = Graph.getMachOUnwindInfoState();

    EXPECT_FALSE(convertCompactUnwindToEHFrame(Graph));
    ASSERT_EQ(Graph.getSections().size(), Sections.size());
    for (size_t I = 0; I < Sections.size(); ++I) {
      EXPECT_EQ(Graph.getSections()[I].Name, Sections[I].Name);
      EXPECT_EQ(Graph.getSections()[I].Content, Sections[I].Content);
    }
    EXPECT_EQ(Graph.getEHFrameReferences().size(), References.size());
    EXPECT_EQ(Graph.getMachOUnwindInfoState(), State);
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    EXPECT_TRUE(MachOWriter::write(Graph, Output));
  }

  // Keep the section reserved when the content fails.
  {
    auto Graph = makeMachOCompactGraph(Target::AArch64, 1);
    ASSERT_TRUE(Graph.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x02000000, {}, {}, {}}));
    ASSERT_TRUE(reserveMachOUnwindInfo(Graph));
    ASSERT_TRUE(MachOWriter::layout(Graph));
    ASSERT_TRUE(Graph.setSectionAddress(0, UINT64_C(1) << 32));
    ASSERT_TRUE(applyRelocations(Graph));
    EXPECT_FALSE(populateMachOUnwindInfo(Graph));
    EXPECT_EQ(Graph.getMachOUnwindInfoState(), MachOUnwindInfoState::Reserved);
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    EXPECT_FALSE(MachOWriter::write(Graph, Output));
    EXPECT_TRUE(Bytes.empty());
  }

  // Do not accept a section that was added by hand.
  {
    auto Graph = makeMachOCompactGraph(Target::AArch64, 1);
    ASSERT_TRUE(Graph.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x02000000, {}, {}, {}}));
    std::vector<WasmEdge::Byte> Content(28);
    Content[0] = 1;
    ASSERT_TRUE(Graph.addSection(Section{"__unwind_info", SectionKind::Unwind,
                                         4, 28, 0, 0, std::move(Content),
                                         SectionPurpose::UnwindInfo}));
    EXPECT_EQ(Graph.getMachOUnwindInfoState(), MachOUnwindInfoState::None);
    EXPECT_FALSE(Graph.validate());
    EXPECT_FALSE(MachOWriter::layout(Graph));
  }

  // Reject invalid input for the content.
  {
    const auto MakeGraph = [] {
      auto Graph = makeMachOCompactGraph(Target::AArch64, 1);
      EXPECT_TRUE(Graph.addCompactUnwind(
          CompactUnwindRecord{0, 16, 0x02000000, {}, {}, {}}));
      return Graph;
    };

    EXPECT_FALSE(
        computeMachOUnwindInfoSize(makeMachOCompactGraph(Target::AArch64, 1)));
    for (const auto &[Architecture, Endian, Format] :
         std::array<std::tuple<Target, Endianness, ObjectFormat>, 3>{
             {{Target::AArch64, Endianness::Little, ObjectFormat::ELF},
              {Target::AArch64, Endianness::Big, ObjectFormat::MachO},
              {Target::RISCV64, Endianness::Little, ObjectFormat::MachO}}}) {
      LinkGraph Unsupported(Architecture, Endian, Format);
      EXPECT_FALSE(computeMachOUnwindInfoSize(Unsupported));
      EXPECT_EQ(static_cast<bool>(convertCompactUnwindToEHFrame(Unsupported)),
                Architecture == Target::RISCV64);
    }

    auto Applied = MakeGraph();
    ASSERT_TRUE(applyRelocations(Applied));
    EXPECT_FALSE(reserveMachOUnwindInfo(Applied));
    EXPECT_FALSE(convertCompactUnwindToEHFrame(Applied));
    for (const auto *Name : {"__unwind_info", "__compact_unwind"}) {
      auto Named = MakeGraph();
      ASSERT_TRUE(Named.addSection(Section{Name, SectionKind::Unwind, 4, 4, 0,
                                           0, std::vector<WasmEdge::Byte>(4)}));
      EXPECT_FALSE(reserveMachOUnwindInfo(Named));
    }

    auto Unrelocated = MakeGraph();
    ASSERT_TRUE(reserveMachOUnwindInfo(Unrelocated));
    ASSERT_TRUE(MachOWriter::layout(Unrelocated));
    EXPECT_FALSE(populateMachOUnwindInfo(Unrelocated));

    auto Unreserved = MakeGraph();
    ASSERT_TRUE(applyRelocations(Unreserved));
    EXPECT_FALSE(populateMachOUnwindInfo(Unreserved));

    auto Twice = MakeGraph();
    ASSERT_TRUE(reserveMachOUnwindInfo(Twice));
    ASSERT_TRUE(MachOWriter::layout(Twice));
    ASSERT_TRUE(applyRelocations(Twice));
    ASSERT_TRUE(populateMachOUnwindInfo(Twice));
    const auto Populated = findGraphSection(Twice, SectionPurpose::UnwindInfo);
    ASSERT_NE(Populated, nullptr);
    const auto Content = Populated->Content;
    EXPECT_FALSE(populateMachOUnwindInfo(Twice));
    EXPECT_EQ(Populated->Content, Content);

    auto EndOverflow = MakeGraph();
    ASSERT_TRUE(reserveMachOUnwindInfo(EndOverflow));
    ASSERT_TRUE(MachOWriter::layout(EndOverflow));
    ASSERT_TRUE(EndOverflow.setSectionAddress(0, UINT64_C(1) << 33));
    ASSERT_TRUE(applyRelocations(EndOverflow));
    EXPECT_FALSE(populateMachOUnwindInfo(EndOverflow, (UINT64_C(1) << 33) -
                                                          (UINT32_MAX - 7)));

    auto Baseline = makeMachOCompactGraph(Target::AArch64, 2);
    ASSERT_TRUE(Baseline.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x02000000, {}, {}, {}}));
    auto Synthesized = makeMachOCompactGraph(Target::AArch64, 2);
    ASSERT_TRUE(Synthesized.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x02000000, {}, {}, {}}));
    for (const uint64_t Offset : {UINT64_C(0), UINT64_C(8), UINT64_C(16)}) {
      ASSERT_TRUE(
          Synthesized.addEHFrameReference(EHFrameReference{1, Offset, 1}));
    }
    auto BaselineSize = computeMachOUnwindInfoSize(Baseline);
    auto SynthesizedSize = computeMachOUnwindInfoSize(Synthesized);
    ASSERT_TRUE(BaselineSize && SynthesizedSize);
    EXPECT_EQ(*SynthesizedSize, *BaselineSize + 4);

    auto ShortFDE = makeMachOCompactGraph(Target::AArch64, 2);
    ASSERT_TRUE(ShortFDE.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x02000000, {}, {}, {}}));
    ASSERT_TRUE(ShortFDE.addEHFrameReference(EHFrameReference{1, 24, 1}));
    EXPECT_FALSE(computeMachOUnwindInfoSize(ShortFDE));
  }
}

TEST_P(NativeWriterMachOTest, WritesDylibWithoutUnwindMetadata) {
  const auto Architecture = GetParam().Architecture;
  LinkGraph Graph(Architecture, Endianness::Little, ObjectFormat::MachO);
  ASSERT_TRUE(Graph.beginInput("no-unwind.o"));
  ASSERT_TRUE(Graph.addSection(Section{"__data", SectionKind::Data, 8, 8, 0, 0,
                                       std::vector<WasmEdge::Byte>(8)}));
  ASSERT_TRUE(MachOWriter::layout(Graph));
  ASSERT_TRUE(applyRelocations(Graph));
  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  ASSERT_TRUE(MachOWriter::write(Graph, Output));

  auto Object =
      llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
          llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                          Bytes.size()),
          "no-unwind.dylib"));
  ASSERT_TRUE(static_cast<bool>(Object)) << llvm::toString(Object.takeError());
  std::set<std::string> Sections;
  for (const auto &Section : (*Object)->sections()) {
    auto Name = getSectionName(Section);
    ASSERT_TRUE(static_cast<bool>(Name)) << llvm::toString(Name.takeError());
    Sections.emplace(Name->str());
  }
  EXPECT_FALSE(Sections.count("__eh_frame"));
  EXPECT_FALSE(Sections.count("__compact_unwind"));
  EXPECT_FALSE(Sections.count("__unwind_info"));
}

TEST(NativeWriterMachOTest, BuildVersion) {
  // Test the build version commands.
  //
  //   1.  Write no command without a version.
  //   2.  Write commands of different sizes in order.
  //   3.  Keep a version-min command.
  //   4.  Check the limits of the command size.
  //   5.  Reject a version that was added after the layout.

  // Write no command without a version.
  {
    LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Graph.beginInput("no-build-version.o"));
    ASSERT_TRUE(Graph.addSection(Section{"__data", SectionKind::Data, 8, 8, 0,
                                         0, std::vector<WasmEdge::Byte>(8)}));
    ASSERT_TRUE(MachOWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(MachOWriter::write(Graph, Output));

    EXPECT_EQ(readInteger(Bytes, 16, 4, Endianness::Little), 9U);
    const uint64_t CommandsSize = readInteger(Bytes, 20, 4, Endianness::Little);
    size_t Command = 32;
    for (uint32_t I = 0; I < 9; ++I) {
      ASSERT_NE(readInteger(Bytes, Command, 4, Endianness::Little),
                llvm::MachO::LC_BUILD_VERSION);
      Command += readInteger(Bytes, Command + 4, 4, Endianness::Little);
    }
    EXPECT_EQ(Command, 32U + CommandsSize);
  }

  // Write commands of different sizes in order.
  {
    LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Graph.beginInput("build-versions.o"));
    ASSERT_TRUE(Graph.addSection(Section{"__data", SectionKind::Data, 8, 8, 0,
                                         0, std::vector<WasmEdge::Byte>(8)}));
    ASSERT_TRUE(Graph.addMachOBuildVersion(
        MachOBuildVersion{1,
                          UINT32_C(0x000D0102),
                          UINT32_C(0x000E0304),
                          {{3, UINT32_C(0x004A0000)}}}));
    ASSERT_TRUE(Graph.addMachOBuildVersion(MachOBuildVersion{
        7,
        UINT32_C(0x00100102),
        UINT32_C(0x00110304),
        {{1, UINT32_C(0x000F0000)}, {4, UINT32_C(0x00100000)}}}));
    ASSERT_TRUE(MachOWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(MachOWriter::write(Graph, Output));

    EXPECT_EQ(readInteger(Bytes, 16, 4, Endianness::Little), 11U);
    const uint64_t CommandsSize = readInteger(Bytes, 20, 4, Endianness::Little);
    size_t Command = 32;
    uint64_t FirstSectionOffset = 0;
    std::vector<size_t> BuildVersions;
    for (uint32_t I = 0; I < 11; ++I) {
      const uint32_t Type = static_cast<uint32_t>(
          readInteger(Bytes, Command, 4, Endianness::Little));
      if (Type == llvm::MachO::LC_SEGMENT_64 && FirstSectionOffset == 0 &&
          readInteger(Bytes, Command + 64, 4, Endianness::Little) != 0) {
        FirstSectionOffset = static_cast<size_t>(
            readInteger(Bytes, Command + 72 + 48, 4, Endianness::Little));
      }
      if (Type == llvm::MachO::LC_BUILD_VERSION) {
        BuildVersions.push_back(Command);
      }
      Command += readInteger(Bytes, Command + 4, 4, Endianness::Little);
    }
    ASSERT_EQ(BuildVersions.size(), 2U);
    EXPECT_EQ(Command, 32U + CommandsSize);
    EXPECT_EQ(FirstSectionOffset, Graph.getSections()[0].FileOffset);
    EXPECT_GE(FirstSectionOffset, Command + 16U);

    const auto Check = [&](size_t Offset, uint32_t Size, uint32_t Platform,
                           uint32_t MinimumOS, uint32_t SDK,
                           const std::vector<MachOBuildToolVersion> &Tools) {
      EXPECT_EQ(readInteger(Bytes, Offset + 4, 4, Endianness::Little), Size);
      EXPECT_EQ(readInteger(Bytes, Offset + 8, 4, Endianness::Little),
                Platform);
      EXPECT_EQ(readInteger(Bytes, Offset + 12, 4, Endianness::Little),
                MinimumOS);
      EXPECT_EQ(readInteger(Bytes, Offset + 16, 4, Endianness::Little), SDK);
      ASSERT_EQ(readInteger(Bytes, Offset + 20, 4, Endianness::Little),
                Tools.size());
      for (size_t I = 0; I < Tools.size(); ++I) {
        EXPECT_EQ(
            readInteger(Bytes, Offset + 24 + I * 8, 4, Endianness::Little),
            Tools[I].Tool);
        EXPECT_EQ(
            readInteger(Bytes, Offset + 28 + I * 8, 4, Endianness::Little),
            Tools[I].Version);
      }
    };
    Check(BuildVersions[0], 32, 1, UINT32_C(0x000D0102), UINT32_C(0x000E0304),
          {{3, UINT32_C(0x004A0000)}});
    Check(BuildVersions[1], 40, 7, UINT32_C(0x00100102), UINT32_C(0x00110304),
          {{1, UINT32_C(0x000F0000)}, {4, UINT32_C(0x00100000)}});
  }

  // Keep a version-min command.
  {
    LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Graph.beginInput("version-min.o"));
    ASSERT_TRUE(Graph.addSection(Section{"__data", SectionKind::Data, 8, 8, 0,
                                         0, std::vector<WasmEdge::Byte>(8)}));
    ASSERT_TRUE(Graph.addMachOBuildVersion(
        MachOBuildVersion{llvm::MachO::PLATFORM_MACOS,
                          UINT32_C(0x000A0D00),
                          UINT32_C(0x000E0000),
                          {},
                          true}));
    ASSERT_TRUE(MachOWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(MachOWriter::write(Graph, Output));

    const uint64_t CommandCount = readInteger(Bytes, 16, 4, Endianness::Little);
    const uint64_t CommandsSize = readInteger(Bytes, 20, 4, Endianness::Little);
    size_t Command = 32;
    std::vector<size_t> VersionMin;
    bool HasBuildVersion = false;
    for (uint64_t I = 0; I < CommandCount; ++I) {
      const auto Type = readInteger(Bytes, Command, 4, Endianness::Little);
      if (Type == llvm::MachO::LC_VERSION_MIN_MACOSX) {
        VersionMin.push_back(Command);
      }
      HasBuildVersion |= Type == llvm::MachO::LC_BUILD_VERSION;
      Command += readInteger(Bytes, Command + 4, 4, Endianness::Little);
    }
    EXPECT_EQ(Command, 32U + CommandsSize);
    EXPECT_FALSE(HasBuildVersion);
    ASSERT_EQ(VersionMin.size(), 1U);
    EXPECT_EQ(readInteger(Bytes, VersionMin[0] + 4, 4, Endianness::Little),
              16U);
    EXPECT_EQ(readInteger(Bytes, VersionMin[0] + 8, 4, Endianness::Little),
              UINT32_C(0x000A0D00));
    EXPECT_EQ(readInteger(Bytes, VersionMin[0] + 12, 4, Endianness::Little),
              UINT32_C(0x000E0000));
  }

  // Check the limits of the command size.
  {
    uint32_t Size = 0;
    constexpr uint64_t MaximumTools =
        (static_cast<uint64_t>(UINT32_MAX) - 24) / 8;
    EXPECT_TRUE(Internal::getMachOBuildVersionCommandSize(MaximumTools, Size));
    EXPECT_EQ(Size, UINT32_C(0xFFFFFFF8));
    Size = UINT32_C(0xA5A5A5A5);
    EXPECT_FALSE(
        Internal::getMachOBuildVersionCommandSize(MaximumTools + 1, Size));
    EXPECT_EQ(Size, UINT32_C(0xA5A5A5A5));
  }

  // Reject a version that was added after the layout.
  {
    LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Graph.beginInput("stale-layout.o"));
    ASSERT_TRUE(Graph.addSection(Section{"__text", SectionKind::Text, 1, 32, 0,
                                         0, std::vector<WasmEdge::Byte>(32)}));
    ASSERT_TRUE(MachOWriter::layout(Graph));
    const uint64_t OriginalOffset = Graph.getSections()[0].FileOffset;
    ASSERT_TRUE(Graph.addMachOBuildVersion(MachOBuildVersion{
        1,
        UINT32_C(0x000D0000),
        UINT32_C(0x000E0000),
        {{3, UINT32_C(0x004A0000)}, {4, UINT32_C(0x000E0100)}}}));
    ASSERT_TRUE(applyRelocations(Graph));

    const std::vector<WasmEdge::Byte> Existing{1, 2, 3};
    auto Bytes = Existing;
    Writer Output(Bytes);
    EXPECT_FALSE(MachOWriter::write(Graph, Output));
    EXPECT_EQ(Bytes, Existing);
    EXPECT_EQ(Graph.getSections()[0].FileOffset, OriginalOffset);
  }
}

TEST_P(NativeWriterMachOTest, WritesDeterministicDylib) {
  const auto Architecture = GetParam().Architecture;
  auto Graph = makeMachOGraph(Architecture);
  ASSERT_TRUE(MachOWriter::layout(Graph));
  Graph = rebuildWithSectionContent(Graph, 3, [&](auto &Data) {
    for (uint8_t I = 0; I < 8; ++I) {
      Data[I] = static_cast<WasmEdge::Byte>(Graph.getSections()[3].Address >>
                                            (I * 8));
    }
  });
  Graph = rebuildWithSectionContent(Graph, 4, [&](auto &Pointer) {
    for (uint8_t I = 0; I < 8; ++I) {
      Pointer[I] = static_cast<WasmEdge::Byte>(Graph.getSections()[4].Address >>
                                               (I * 8));
    }
  });
  ASSERT_TRUE(applyRelocations(Graph));
  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  ASSERT_TRUE(MachOWriter::write(Graph, Output));
  std::vector<WasmEdge::Byte> Again;
  Writer Second(Again);
  ASSERT_TRUE(MachOWriter::write(Graph, Second));
  EXPECT_EQ(Bytes, Again);

  auto Object =
      llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
          llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                          Bytes.size()),
          "writer.dylib"));
  ASSERT_TRUE(static_cast<bool>(Object)) << llvm::toString(Object.takeError());
  EXPECT_TRUE((*Object)->isMachO());
  EXPECT_EQ(readInteger(Bytes, 0, 4, Endianness::Little),
            llvm::MachO::MH_MAGIC_64);
  EXPECT_EQ(readInteger(Bytes, 12, 4, Endianness::Little),
            llvm::MachO::MH_DYLIB);
  EXPECT_EQ(readInteger(Bytes, 24, 4, Endianness::Little),
            llvm::MachO::MH_NOUNDEFS | llvm::MachO::MH_DYLDLINK |
                llvm::MachO::MH_TWOLEVEL);

  size_t Command = 32;
  uint64_t FirstSectionOffset = UINT64_MAX;
  size_t DyldInfo = 0;
  size_t Dysymtab = 0;
  std::set<uint32_t> Commands;
  std::set<std::string> SegmentNames;
  for (uint32_t I = 0; I < readInteger(Bytes, 16, 4, Endianness::Little); ++I) {
    const uint32_t Type = static_cast<uint32_t>(
        readInteger(Bytes, Command, 4, Endianness::Little));
    const uint32_t Size = static_cast<uint32_t>(
        readInteger(Bytes, Command + 4, 4, Endianness::Little));
    ASSERT_GE(Size, 8U);
    ASSERT_LE(Command + Size, Bytes.size());
    Commands.insert(Type);
    if (Type == llvm::MachO::LC_DYLD_INFO_ONLY) {
      DyldInfo = Command;
    }
    if (Type == llvm::MachO::LC_DYSYMTAB) {
      Dysymtab = Command;
    }
    if (Type == llvm::MachO::LC_SEGMENT_64) {
      const char *Name =
          reinterpret_cast<const char *>(Bytes.data() + Command + 8);
      SegmentNames.emplace(Name, strnlen(Name, 16));
      const uint32_t MaxProtection = static_cast<uint32_t>(
          readInteger(Bytes, Command + 56, 4, Endianness::Little));
      const uint32_t InitialProtection = static_cast<uint32_t>(
          readInteger(Bytes, Command + 60, 4, Endianness::Little));
      const uint32_t Flags = static_cast<uint32_t>(
          readInteger(Bytes, Command + 68, 4, Endianness::Little));
      EXPECT_EQ(InitialProtection & ~MaxProtection, 0U);
      EXPECT_FALSE((InitialProtection & llvm::MachO::VM_PROT_WRITE) != 0 &&
                   (InitialProtection & llvm::MachO::VM_PROT_EXECUTE) != 0);
      if (std::string_view(Name, strnlen(Name, 16)) == "__DATA_CONST") {
        EXPECT_EQ(MaxProtection,
                  llvm::MachO::VM_PROT_READ | llvm::MachO::VM_PROT_WRITE);
        EXPECT_EQ(InitialProtection,
                  llvm::MachO::VM_PROT_READ | llvm::MachO::VM_PROT_WRITE);
        EXPECT_EQ(Flags, 0x10U);
      }
      const uint32_t SectionCount = static_cast<uint32_t>(
          readInteger(Bytes, Command + 64, 4, Endianness::Little));
      for (uint32_t Section = 0; Section < SectionCount; ++Section) {
        const uint64_t Offset = readInteger(
            Bytes, Command + 72 + Section * 80 + 48, 4, Endianness::Little);
        if (Offset != 0) {
          FirstSectionOffset = std::min(FirstSectionOffset, Offset);
        }
      }
    }
    Command += Size;
  }
  EXPECT_EQ(Command, 32U + readInteger(Bytes, 20, 4, Endianness::Little));
  ASSERT_NE(FirstSectionOffset, UINT64_MAX);
  EXPECT_GE(FirstSectionOffset - Command, 16U);
  EXPECT_EQ(SegmentNames, (std::set<std::string>{"__TEXT", "__DATA_CONST",
                                                 "__DATA", "__LINKEDIT"}));
  for (const uint32_t Required :
       {llvm::MachO::LC_DYLD_INFO_ONLY, llvm::MachO::LC_SYMTAB,
        llvm::MachO::LC_DYSYMTAB, llvm::MachO::LC_ID_DYLIB,
        llvm::MachO::LC_LOAD_DYLIB}) {
    EXPECT_TRUE(Commands.count(Required)) << Required;
  }
  EXPECT_FALSE(Commands.count(llvm::MachO::LC_BUILD_VERSION));
  EXPECT_TRUE(Commands.count(llvm::MachO::LC_UUID));
  ASSERT_NE(DyldInfo, 0U);
  ASSERT_NE(Dysymtab, 0U);
  EXPECT_EQ(readInteger(Bytes, Dysymtab + 24, 4, Endianness::Little),
            Graph.getSymbols().size());
  EXPECT_EQ(readInteger(Bytes, Dysymtab + 28, 4, Endianness::Little), 0U);
  EXPECT_EQ(readInteger(Bytes, DyldInfo + 16, 4, Endianness::Little), 0U);
  EXPECT_EQ(readInteger(Bytes, DyldInfo + 20, 4, Endianness::Little), 0U);
  EXPECT_EQ(readInteger(Bytes, DyldInfo + 24, 4, Endianness::Little), 0U);
  EXPECT_EQ(readInteger(Bytes, DyldInfo + 28, 4, Endianness::Little), 0U);
  EXPECT_EQ(readInteger(Bytes, DyldInfo + 32, 4, Endianness::Little), 0U);
  EXPECT_EQ(readInteger(Bytes, DyldInfo + 36, 4, Endianness::Little), 0U);

  const size_t ExportOffset = static_cast<size_t>(
      readInteger(Bytes, DyldInfo + 40, 4, Endianness::Little));
  EXPECT_EQ(ExportOffset % 8, 0U);
  const size_t ExportEnd =
      ExportOffset + static_cast<size_t>(readInteger(Bytes, DyldInfo + 44, 4,
                                                     Endianness::Little));
  std::map<std::string, uint64_t> TrieExports;
  std::set<size_t> Visited;
  readExportNode(Bytes, ExportOffset, ExportOffset, ExportEnd, "", TrieExports,
                 Visited);
  EXPECT_EQ(TrieExports, (std::map<std::string, uint64_t>{
                             {"_f0", Graph.getSections()[0].Address},
                             {"_value", Graph.getSections()[3].Address}}));
  EXPECT_EQ(Visited.size(), 4U);

  const size_t RebaseOffset = static_cast<size_t>(
      readInteger(Bytes, DyldInfo + 8, 4, Endianness::Little));
  const size_t RebaseEnd =
      RebaseOffset + static_cast<size_t>(readInteger(Bytes, DyldInfo + 12, 4,
                                                     Endianness::Little));
  EXPECT_LE(RebaseEnd, ExportOffset);
  size_t RebaseCursor = RebaseOffset;
  ASSERT_LT(RebaseCursor, RebaseEnd);
  EXPECT_EQ(Bytes[RebaseCursor++],
            static_cast<uint8_t>(llvm::MachO::REBASE_OPCODE_SET_TYPE_IMM) |
                static_cast<uint8_t>(llvm::MachO::REBASE_TYPE_POINTER));
  std::set<uint64_t> RebasedAddresses;
  while (RebaseCursor < RebaseEnd &&
         Bytes[RebaseCursor] != llvm::MachO::REBASE_OPCODE_DONE) {
    const uint8_t SegmentOpcode = Bytes[RebaseCursor++];
    EXPECT_EQ(SegmentOpcode & llvm::MachO::REBASE_OPCODE_MASK,
              llvm::MachO::REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB);
    const uint8_t SegmentIndex =
        SegmentOpcode & llvm::MachO::REBASE_IMMEDIATE_MASK;
    ASSERT_LT(SegmentIndex, 4U);
    const uint64_t SegmentOffset = readULEB(Bytes, RebaseCursor, RebaseEnd);
    ASSERT_LT(RebaseCursor, RebaseEnd);
    EXPECT_EQ(Bytes[RebaseCursor++],
              llvm::MachO::REBASE_OPCODE_DO_REBASE_IMM_TIMES | 1);
    const uint64_t SegmentAddress =
        SegmentIndex == 1 ? Graph.getSections()[1].Address & ~UINT64_C(0xFFF)
                          : Graph.getSections()[3].Address;
    RebasedAddresses.insert(SegmentAddress + SegmentOffset);
  }
  ASSERT_LT(RebaseCursor, RebaseEnd);
  EXPECT_EQ(Bytes[RebaseCursor++], llvm::MachO::REBASE_OPCODE_DONE);
  EXPECT_EQ(RebaseCursor, RebaseEnd);
  std::set<uint64_t> ExpectedRebases;
  for (const auto &Rebase : Graph.getRebases()) {
    EXPECT_EQ(Rebase.Width, 8U);
    EXPECT_EQ(Rebase.Format, ObjectFormat::MachO);
    EXPECT_TRUE(Graph.getSections()[Rebase.Section].Kind ==
                    SectionKind::ReadOnly ||
                Graph.getSections()[Rebase.Section].Kind == SectionKind::Data ||
                Graph.getSections()[Rebase.Section].Kind == SectionKind::BSS);
    ExpectedRebases.insert(Graph.getSections()[Rebase.Section].Address +
                           Rebase.Offset);
  }
  EXPECT_EQ(RebasedAddresses, ExpectedRebases);

  std::set<std::string> Names;
  for (const auto &Symbol : (*Object)->symbols()) {
    auto Name = Symbol.getName();
    ASSERT_TRUE(static_cast<bool>(Name));
    Names.emplace(Name->str());
    llvm::Expected<uint32_t> Flags = Symbol.getFlags();
    ASSERT_TRUE(static_cast<bool>(Flags));
    EXPECT_EQ(*Flags & llvm::object::SymbolRef::SF_Undefined, 0U);
  }
  EXPECT_EQ(Names, (std::set<std::string>{"_f0", "_value"}));
}

TEST(NativeWriterMachOTest, Segment) {
  // Test the segments of the image.
  //
  //   1.  Write adjacent segment ranges.
  //   2.  Keep a large .bss out of the __LINKEDIT file offsets.
  //   3.  Write virtual addresses with a page offset.
  //   4.  Leave out an empty __DATA_CONST segment.
  //   5.  Write a __DATA segment with zero-filled sections only.

  // Write adjacent segment ranges.
  {
    for (const auto Architecture : {Target::X86_64, Target::AArch64}) {
      auto Graph = makeMachOGraph(Architecture);
      ASSERT_TRUE(MachOWriter::layout(Graph));
      ASSERT_TRUE(applyRelocations(Graph));
      std::vector<WasmEdge::Byte> Bytes;
      Writer Output(Bytes);
      ASSERT_TRUE(MachOWriter::write(Graph, Output));
      auto Object =
          llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
              llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                              Bytes.size()),
              "adjacent.dylib"));
      ASSERT_TRUE(static_cast<bool>(Object))
          << llvm::toString(Object.takeError());
      const auto *MachO =
          llvm::dyn_cast<llvm::object::MachOObjectFile>(&**Object);
      ASSERT_NE(MachO, nullptr);
      std::vector<llvm::MachO::segment_command_64> Segments;
      for (const auto &Command : MachO->load_commands()) {
        if (Command.C.cmd == llvm::MachO::LC_SEGMENT_64) {
          Segments.push_back(MachO->getSegment64LoadCommand(Command));
        }
      }
      ASSERT_GE(Segments.size(), 2U);
      for (size_t I = 1; I < Segments.size(); ++I) {
        const auto &Previous = Segments[I - 1];
        const auto &Current = Segments[I];
        if (Previous.vmsize == 0 || Current.vmsize == 0) {
          continue;
        }
        EXPECT_EQ(Previous.vmaddr + Previous.vmsize, Current.vmaddr)
            << Previous.segname << ' ' << Current.segname;
        if (Previous.filesize != 0 && Current.filesize != 0) {
          EXPECT_EQ(Previous.fileoff + Previous.filesize, Current.fileoff)
              << Previous.segname << ' ' << Current.segname;
        }
      }
    }
  }

  // Keep a large .bss out of the __LINKEDIT file offsets.
  {
    constexpr uint64_t BSSSize = UINT64_C(8) * 1024 * 1024;
    auto Graph = makeMachOGraph(Target::X86_64);
    auto &BSS = const_cast<Section &>(Graph.getSections()[5]);
    BSS.VirtualSize = BSSSize;
    ASSERT_TRUE(MachOWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(MachOWriter::write(Graph, Output));
    EXPECT_LT(Bytes.size(), BSSSize / 2);

    struct SegmentRange {
      uint64_t Address;
      uint64_t Size;
      uint64_t FileOffset;
      uint64_t FileSize;
    };
    std::map<std::string, SegmentRange> Segments;
    size_t DyldInfo = 0;
    size_t Symtab = 0;
    size_t Command = 32;
    const uint32_t CommandCount =
        static_cast<uint32_t>(readInteger(Bytes, 16, 4, Endianness::Little));
    for (uint32_t I = 0; I < CommandCount; ++I) {
      const uint32_t Type = static_cast<uint32_t>(
          readInteger(Bytes, Command, 4, Endianness::Little));
      const uint32_t Size = static_cast<uint32_t>(
          readInteger(Bytes, Command + 4, 4, Endianness::Little));
      ASSERT_GE(Size, 8U);
      ASSERT_LE(Command + Size, Bytes.size());
      if (Type == llvm::MachO::LC_SEGMENT_64) {
        const char *Name =
            reinterpret_cast<const char *>(Bytes.data() + Command + 8);
        Segments.emplace(
            std::string(Name, strnlen(Name, 16)),
            SegmentRange{
                readInteger(Bytes, Command + 24, 8, Endianness::Little),
                readInteger(Bytes, Command + 32, 8, Endianness::Little),
                readInteger(Bytes, Command + 40, 8, Endianness::Little),
                readInteger(Bytes, Command + 48, 8, Endianness::Little)});
      } else if (Type == llvm::MachO::LC_DYLD_INFO_ONLY) {
        DyldInfo = Command;
      } else if (Type == llvm::MachO::LC_SYMTAB) {
        Symtab = Command;
      }
      Command += Size;
    }

    ASSERT_EQ(Segments.size(), 4U);
    ASSERT_TRUE(Segments.count("__DATA"));
    ASSERT_TRUE(Segments.count("__LINKEDIT"));
    const auto &Data = Segments.at("__DATA");
    const auto &LinkEdit = Segments.at("__LINKEDIT");
    const auto PageEnd = [](uint64_t Value) {
      return (Value + 4095) & ~UINT64_C(4095);
    };
    EXPECT_EQ(Data.Size,
              PageEnd(Graph.getSections()[5].Address + BSSSize) - Data.Address);
    EXPECT_EQ(Data.FileSize, PageEnd(Graph.getSections()[4].FileOffset +
                                     Graph.getSections()[4].Content.size()) -
                                 Data.FileOffset);
    EXPECT_GT(Data.Size, Data.FileSize);
    EXPECT_EQ(LinkEdit.Address, Data.Address + Data.Size);
    EXPECT_EQ(LinkEdit.FileOffset, Data.FileOffset + Data.FileSize);
    EXPECT_LT(LinkEdit.FileOffset, LinkEdit.Address);
    EXPECT_EQ(LinkEdit.Address % 4096, LinkEdit.FileOffset % 4096);
    EXPECT_EQ(LinkEdit.FileOffset + LinkEdit.FileSize, Bytes.size());

    std::vector<SegmentRange> VirtualRanges;
    std::vector<SegmentRange> FileRanges;
    for (const auto &Entry : Segments) {
      const auto &Segment = Entry.second;
      EXPECT_EQ(Segment.Address % 4096, Segment.FileOffset % 4096);
      if (Segment.Size != 0) {
        VirtualRanges.push_back(Segment);
      }
      if (Segment.FileSize != 0) {
        FileRanges.push_back(Segment);
      }
    }
    std::sort(
        VirtualRanges.begin(), VirtualRanges.end(),
        [](const auto &L, const auto &R) { return L.Address < R.Address; });
    std::sort(FileRanges.begin(), FileRanges.end(),
              [](const auto &L, const auto &R) {
                return L.FileOffset < R.FileOffset;
              });
    for (size_t I = 1; I < VirtualRanges.size(); ++I) {
      EXPECT_LE(VirtualRanges[I - 1].Address + VirtualRanges[I - 1].Size,
                VirtualRanges[I].Address);
    }
    for (size_t I = 1; I < FileRanges.size(); ++I) {
      EXPECT_LE(FileRanges[I - 1].FileOffset + FileRanges[I - 1].FileSize,
                FileRanges[I].FileOffset);
    }

    ASSERT_NE(DyldInfo, 0U);
    ASSERT_NE(Symtab, 0U);
    for (const auto &[Offset, Size] :
         std::array<std::pair<uint64_t, uint64_t>, 4>{
             {{readInteger(Bytes, DyldInfo + 8, 4, Endianness::Little),
               readInteger(Bytes, DyldInfo + 12, 4, Endianness::Little)},
              {readInteger(Bytes, DyldInfo + 40, 4, Endianness::Little),
               readInteger(Bytes, DyldInfo + 44, 4, Endianness::Little)},
              {readInteger(Bytes, Symtab + 8, 4, Endianness::Little),
               readInteger(Bytes, Symtab + 12, 4, Endianness::Little) * 16},
              {readInteger(Bytes, Symtab + 16, 4, Endianness::Little),
               readInteger(Bytes, Symtab + 20, 4, Endianness::Little)}}}) {
      EXPECT_GE(Offset, LinkEdit.FileOffset);
      EXPECT_LE(Offset + Size, Bytes.size());
    }
  }

  // Write virtual addresses with a page offset.
  {
    constexpr uint64_t Bias = UINT64_C(65536);
    auto Graph = makeMachOGraph(Target::X86_64);
    ASSERT_TRUE(MachOWriter::layout(Graph));
    for (SectionId Id = 0; Id < Graph.getSections().size(); ++Id) {
      ASSERT_TRUE(
          Graph.setSectionAddress(Id, Graph.getSections()[Id].Address + Bias));
    }
    ASSERT_EQ(Graph.getSections()[0].Address,
              Bias + Graph.getSections()[0].FileOffset);
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(MachOWriter::write(Graph, Output));

    uint64_t TextAddress = 0;
    uint64_t TextFileOffset = UINT64_MAX;
    uint64_t LinkEditAddress = 0;
    uint64_t LinkEditFileOffset = UINT64_MAX;
    size_t Command = 32;
    for (uint32_t I = 0; I < 4; ++I) {
      ASSERT_EQ(readInteger(Bytes, Command, 4, Endianness::Little),
                llvm::MachO::LC_SEGMENT_64);
      const char *Name =
          reinterpret_cast<const char *>(Bytes.data() + Command + 8);
      const std::string SegmentName(Name, strnlen(Name, 16));
      if (SegmentName == "__TEXT") {
        TextAddress = readInteger(Bytes, Command + 24, 8, Endianness::Little);
        TextFileOffset =
            readInteger(Bytes, Command + 40, 8, Endianness::Little);
      } else if (SegmentName == "__LINKEDIT") {
        LinkEditAddress =
            readInteger(Bytes, Command + 24, 8, Endianness::Little);
        LinkEditFileOffset =
            readInteger(Bytes, Command + 40, 8, Endianness::Little);
      }
      Command += readInteger(Bytes, Command + 4, 4, Endianness::Little);
    }
    EXPECT_EQ(TextAddress, Bias);
    EXPECT_EQ(TextFileOffset, 0U);
    ASSERT_NE(LinkEditFileOffset, UINT64_MAX);
    EXPECT_EQ(LinkEditAddress, Bias + LinkEditFileOffset);

    ASSERT_EQ(readInteger(Bytes, Command, 4, Endianness::Little),
              llvm::MachO::LC_DYLD_INFO_ONLY);
    const size_t ExportOffset = static_cast<size_t>(
        readInteger(Bytes, Command + 40, 4, Endianness::Little));
    const size_t ExportEnd =
        ExportOffset + static_cast<size_t>(readInteger(Bytes, Command + 44, 4,
                                                       Endianness::Little));
    std::map<std::string, uint64_t> Exports;
    std::set<size_t> Visited;
    readExportNode(Bytes, ExportOffset, ExportOffset, ExportEnd, "", Exports,
                   Visited);
    EXPECT_EQ(Exports["_f0"], Graph.getSections()[0].Address - TextAddress);
    EXPECT_EQ(Exports["_value"], Graph.getSections()[3].Address - TextAddress);
  }

  // Leave out an empty __DATA_CONST segment.
  {
    LinkGraph Graph(Target::AArch64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Graph.beginInput("writer.o"));
    ASSERT_TRUE(Graph.addSection(Section{
        "__text", SectionKind::Text, 4, 4, 0, 0, {0xC0, 0x03, 0x5F, 0xD6}}));
    ASSERT_TRUE(Graph.addSection(Section{"__eh_frame",
                                         SectionKind::Unwind,
                                         8,
                                         4,
                                         0,
                                         0,
                                         {0, 0, 0, 0},
                                         SectionPurpose::EHFrame}));
    ASSERT_TRUE(Graph.addSection(Section{"__data", SectionKind::Data, 8, 8, 0,
                                         0, std::vector<WasmEdge::Byte>(8)}));
    ASSERT_TRUE(MachOWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(MachOWriter::write(Graph, Output));

    size_t Command = 32;
    uint64_t PreviousFileOffset = 0;
    std::vector<std::string> Names;
    for (uint32_t I = 0; I < 3; ++I) {
      ASSERT_EQ(readInteger(Bytes, Command, 4, Endianness::Little),
                llvm::MachO::LC_SEGMENT_64);
      const char *Name =
          reinterpret_cast<const char *>(Bytes.data() + Command + 8);
      Names.emplace_back(Name, strnlen(Name, 16));
      const uint64_t FileOffset =
          readInteger(Bytes, Command + 40, 8, Endianness::Little);
      EXPECT_GE(FileOffset, PreviousFileOffset);
      PreviousFileOffset = FileOffset;
      Command += readInteger(Bytes, Command + 4, 4, Endianness::Little);
    }
    EXPECT_NE(readInteger(Bytes, Command, 4, Endianness::Little),
              llvm::MachO::LC_SEGMENT_64);
    EXPECT_EQ(Names,
              (std::vector<std::string>{"__TEXT", "__DATA", "__LINKEDIT"}));
  }

  // Write a __DATA segment with zero-filled sections only.
  {
    LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Graph.beginInput("bss.o"));
    ASSERT_TRUE(Graph.addSection(
        Section{"__text", SectionKind::Text, 1, 1, 0, 0, {0xC3}}));
    ASSERT_TRUE(Graph.addSection(Section{"__eh_frame",
                                         SectionKind::Unwind,
                                         8,
                                         4,
                                         0,
                                         0,
                                         {0, 0, 0, 0},
                                         SectionPurpose::EHFrame}));
    ASSERT_TRUE(
        Graph.addSection(Section{"__bss", SectionKind::BSS, 8, 8, 0, 0, {}}));
    ASSERT_TRUE(MachOWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(MachOWriter::write(Graph, Output));
    auto Object =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                            Bytes.size()),
            "bss.dylib"));
    ASSERT_TRUE(static_cast<bool>(Object))
        << llvm::toString(Object.takeError());
  }
}

TEST(NativeWriterMachOTest, InvalidPlacement) {
  // Test invalid section placement.
  //
  //   1.  Reject section content outside the output.
  //   2.  Reject layouts that were changed to an invalid state.
  //   3.  Reject a layout position that overflows.

  // Reject section content outside the output.
  {
    auto Graph = makeMachOGraph(Target::X86_64);
    ASSERT_TRUE(MachOWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    const_cast<Section &>(Graph.getSections()[0]).FileOffset = UINT64_MAX;
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    EXPECT_FALSE(MachOWriter::write(Graph, Output));
    EXPECT_TRUE(Bytes.empty());
  }

  // Reject layouts that were changed to an invalid state.
  {
    const auto MoveOnto = [](LinkGraph &Graph, SectionId Moved,
                             SectionId Target) {
      EXPECT_TRUE(
          Graph.setSectionAddress(Moved, Graph.getSections()[Target].Address));
      EXPECT_TRUE(Graph.setSectionFileOffset(
          Moved, Graph.getSections()[Target].FileOffset));
    };
    const std::array<std::function<void(LinkGraph &)>, 5> Mutations{
        {[](LinkGraph &Graph) {
           EXPECT_TRUE(Graph.setSectionAddress(
               4, Graph.getSections()[4].Address + UINT64_C(8)));
         },
         [](LinkGraph &Graph) {
           EXPECT_TRUE(Graph.setSectionFileOffset(1, 0));
         },
         [](LinkGraph &Graph) {
           EXPECT_TRUE(Graph.setSectionFileOffset(5, 1));
         },
         [&](LinkGraph &Graph) { MoveOnto(Graph, 2, 1); },
         [&](LinkGraph &Graph) { MoveOnto(Graph, 4, 3); }}};
    for (const auto &Mutate : Mutations) {
      auto Graph = makeMachOGraph(Target::X86_64);
      ASSERT_TRUE(MachOWriter::layout(Graph));
      Mutate(Graph);
      ASSERT_TRUE(applyRelocations(Graph));
      const std::vector<WasmEdge::Byte> Existing{1, 2, 3};
      auto Bytes = Existing;
      Writer Output(Bytes);
      EXPECT_FALSE(MachOWriter::write(Graph, Output));
      EXPECT_EQ(Bytes, Existing);
    }
  }

  // Reject a layout position that overflows.
  {
    const auto MakeGraph = [](uint64_t Size, bool Unwind) {
      LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::MachO);
      EXPECT_TRUE(Graph.beginInput("cursor-overflow.o"));
      EXPECT_TRUE(Graph.addSection(
          Section{"__text", SectionKind::Text, 16, Size, 0, 0, {0xC3}}));
      if (Unwind) {
        EXPECT_TRUE(Graph.addSection(Section{"__eh_frame",
                                             SectionKind::Unwind,
                                             16,
                                             4,
                                             0,
                                             0,
                                             {0, 0, 0, 0},
                                             SectionPurpose::EHFrame}));
      }
      return Graph;
    };
    for (const bool Unwind : {false, true}) {
      auto Probe = MakeGraph(1, Unwind);
      ASSERT_TRUE(MachOWriter::layout(Probe));
      const uint64_t Start = Probe.getSections()[0].Address;
      for (const uint64_t Size : {UINT64_MAX - Start - 1, UINT64_MAX}) {
        auto Graph = MakeGraph(Size, Unwind);
        EXPECT_FALSE(MachOWriter::layout(Graph));
        for (const auto &Value : Graph.getSections()) {
          EXPECT_EQ(Value.Address, 0U);
          EXPECT_EQ(Value.FileOffset, 0U);
        }
      }
    }
  }
}

TEST(NativeWriterMachOTest, SectionHeader) {
  // Test the section headers.
  //
  //   1.  Order the headers by address.
  //   2.  Reject more sections than the ordinals allow.

  // Order the headers by address.
  {
    LinkGraph Graph(Target::AArch64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Graph.beginInput("writer.o"));
    auto Literal =
        Graph.addSection(Section{"__literal16", SectionKind::ReadOnly, 16, 16,
                                 0, 0, std::vector<WasmEdge::Byte>(16)});
    ASSERT_TRUE(Literal);
    ASSERT_TRUE(Graph.addSection(Section{
        "__text", SectionKind::Text, 4, 4, 0, 0, {0xC0, 0x03, 0x5F, 0xD6}}));
    auto Constant =
        Graph.addSection(Section{"__const", SectionKind::ReadOnly, 8, 8, 0, 0,
                                 std::vector<WasmEdge::Byte>(8)});
    ASSERT_TRUE(Constant);
    ASSERT_TRUE(
        Graph.addSymbol(Symbol{"_literal", *Literal, 0, 16, true, std::nullopt,
                               true, false, false, false}));
    ASSERT_TRUE(
        Graph.addSymbol(Symbol{"_constant", *Constant, 0, 8, true, std::nullopt,
                               true, false, false, false}));
    ASSERT_TRUE(MachOWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(MachOWriter::write(Graph, Output));
    auto Object =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                            Bytes.size()),
            "ordered.dylib"));
    ASSERT_TRUE(static_cast<bool>(Object))
        << llvm::toString(Object.takeError());

    std::vector<std::string> Names;
    uint64_t PreviousAddress = 0;
    for (const auto &SectionValue : (*Object)->sections()) {
      auto Name = getSectionName(SectionValue);
      ASSERT_TRUE(static_cast<bool>(Name));
      Names.emplace_back(Name->str());
      EXPECT_GE(SectionValue.getAddress(), PreviousAddress) << Name->str();
      PreviousAddress = SectionValue.getAddress();
    }
    EXPECT_EQ(Names,
              (std::vector<std::string>{"__text", "__const", "__literal16"}));

    std::map<std::string, std::string> Owners;
    for (const auto &SymbolValue : (*Object)->symbols()) {
      auto Name = SymbolValue.getName();
      auto Owner = SymbolValue.getSection();
      ASSERT_TRUE(static_cast<bool>(Name) && static_cast<bool>(Owner));
      if (*Owner == (*Object)->section_end()) {
        continue;
      }
      auto OwnerName = getSectionName(**Owner);
      ASSERT_TRUE(static_cast<bool>(OwnerName));
      Owners.emplace(Name->str(), OwnerName->str());
    }
    EXPECT_EQ(Owners["_literal"], "__literal16");
    EXPECT_EQ(Owners["_constant"], "__const");
  }

  // Reject more sections than the ordinals allow.
  {
    auto MakeGraph = [](size_t Count) {
      LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::MachO);
      EXPECT_TRUE(Graph.beginInput("many-sections.o"));
      EXPECT_TRUE(Graph.addSection(Section{"__eh_frame",
                                           SectionKind::Unwind,
                                           8,
                                           4,
                                           0,
                                           0,
                                           {0, 0, 0, 0},
                                           SectionPurpose::EHFrame}));
      for (size_t I = 1; I < Count; ++I) {
        EXPECT_TRUE(Graph.addSection(Section{"__text" + std::to_string(I),
                                             SectionKind::Text,
                                             1,
                                             1,
                                             0,
                                             0,
                                             {0xC3}}));
      }
      return Graph;
    };

    auto Boundary = MakeGraph(UINT8_MAX);
    ASSERT_TRUE(MachOWriter::layout(Boundary));
    ASSERT_TRUE(applyRelocations(Boundary));
    std::vector<WasmEdge::Byte> BoundaryBytes;
    Writer BoundaryOutput(BoundaryBytes);
    EXPECT_TRUE(MachOWriter::write(Boundary, BoundaryOutput));

    auto Overflow = MakeGraph(static_cast<size_t>(UINT8_MAX) + 1);
    ASSERT_TRUE(MachOWriter::layout(Overflow));
    ASSERT_TRUE(applyRelocations(Overflow));
    const std::vector<WasmEdge::Byte> Existing{1, 2, 3};
    auto Bytes = Existing;
    Writer Output(Bytes);
    EXPECT_FALSE(MachOWriter::write(Overflow, Output));
    EXPECT_EQ(Bytes, Existing);
    auto SecondBytes = Existing;
    Writer SecondOutput(SecondBytes);
    EXPECT_FALSE(MachOWriter::write(Overflow, SecondOutput));
    EXPECT_EQ(SecondBytes, Existing);
  }
}

TEST(NativeWriterMachOTest, SymbolTable) {
  // Test the symbol table.
  //
  //   1.  Leave out synthetic symbols.
  //   2.  Reject an invalid export name.

  // Leave out synthetic symbols.
  {
    LinkGraph Graph(Target::AArch64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Graph.beginInput("synthetic.o"));
    auto Text = Graph.addSection(Section{
        "__text", SectionKind::Text, 4, 4, 0, 0, {0xC0, 0x03, 0x5F, 0xD6}});
    ASSERT_TRUE(Text);
    ASSERT_TRUE(
        Graph.addSymbol(Symbol{"_f0", *Text, 0, 4, true, std::nullopt, true}));
    ASSERT_TRUE(Graph.addSymbol(Symbol{"_local", *Text, 0, 4, false}));
    ASSERT_TRUE(
        Graph.addSymbol(Symbol{"$compact_unwind.fde.0", *Text, 0, 0, false}));
    ASSERT_TRUE(MachOWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    ASSERT_TRUE(MachOWriter::write(Graph, Output));
    auto Object =
        llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
            llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                            Bytes.size()),
            "synthetic.dylib"));
    ASSERT_TRUE(static_cast<bool>(Object))
        << llvm::toString(Object.takeError());

    std::set<std::string> Names;
    for (const auto &SymbolValue : (*Object)->symbols()) {
      auto Name = SymbolValue.getName();
      ASSERT_TRUE(static_cast<bool>(Name));
      Names.insert(Name->str());
    }
    EXPECT_EQ(Names, (std::set<std::string>{"_f0", "_local"}));
  }

  // Reject an invalid export name.
  {
    for (const auto &Name : {std::string(), std::string("_a\0b", 4)}) {
      LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::MachO);
      ASSERT_TRUE(Graph.beginInput("export-name.o"));
      auto Text = Graph.addSection(
          Section{"__text", SectionKind::Text, 16, 4, 0, 0, {0xC3, 0, 0, 0}});
      ASSERT_TRUE(Text);
      ASSERT_TRUE(
          Graph.addSymbol(Symbol{"_f0", *Text, 0, 4, true, Name, true}));
      ASSERT_TRUE(MachOWriter::layout(Graph));
      ASSERT_TRUE(applyRelocations(Graph));
      std::vector<WasmEdge::Byte> Bytes;
      Writer Output(Bytes);
      auto Result = MachOWriter::write(Graph, Output);
      ASSERT_FALSE(Result);
      EXPECT_EQ(Result.error().Message, "invalid Mach-O export name");
      EXPECT_TRUE(Bytes.empty());
    }
  }
}

TEST(NativeWriterMachOTest, InvalidGraph) {
  // Test graphs that the writer rejects.
  //
  //   1.  Reject a raw compact unwind section.
  //   2.  Reject compact unwind records next to an EH frame.
  //   3.  Reject a graph without sections in every step.
  //   4.  Reject a graph with zero-filled sections only.
  //   5.  Reject unsupported targets and formats.

  // Reject a raw compact unwind section.
  {
    LinkGraph Graph(Target::AArch64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Graph.beginInput("compact.o"));
    ASSERT_TRUE(Graph.addSection(Section{
        "__compact_unwind", SectionKind::Unwind, 8, 32, 0, 0,
        std::vector<WasmEdge::Byte>(32), SectionPurpose::CompactUnwind}));
    EXPECT_FALSE(MachOWriter::layout(Graph));
  }

  // Reject compact unwind records next to an EH frame.
  {
    LinkGraph Graph(Target::AArch64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Graph.beginInput("mixed-unwind.o"));
    ASSERT_TRUE(Graph.addSection(Section{"__eh_frame",
                                         SectionKind::Unwind,
                                         8,
                                         4,
                                         0,
                                         0,
                                         {0, 0, 0, 0},
                                         SectionPurpose::EHFrame}));
    ASSERT_TRUE(Graph.addSection(Section{
        "__compact_unwind", SectionKind::Unwind, 8, 32, 0, 0,
        std::vector<WasmEdge::Byte>(32), SectionPurpose::CompactUnwind}));
    EXPECT_FALSE(MachOWriter::layout(Graph));
  }

  // Reject a graph without sections in every step.
  {
    LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Graph.beginInput("sectionless.o"));
    EXPECT_FALSE(MachOWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    EXPECT_FALSE(MachOWriter::write(Graph, Output));
    EXPECT_TRUE(Bytes.empty());
  }

  // Reject a graph with zero-filled sections only.
  {
    LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Graph.beginInput("bss-only.o"));
    ASSERT_TRUE(
        Graph.addSection(Section{"__bss", SectionKind::BSS, 8, 8, 0, 0, {}}));
    EXPECT_FALSE(MachOWriter::layout(Graph));
  }

  // Reject unsupported targets and formats.
  {
    const auto MakeGraph = [](Target Architecture, Endianness Endian,
                              ObjectFormat Format) {
      LinkGraph Graph(Architecture, Endian, Format);
      EXPECT_TRUE(Graph.beginInput("unsupported.o"));
      EXPECT_TRUE(Graph.addSection(
          Section{"__text", SectionKind::Text, 16, 4, 0, 0, {0xC3, 0, 0, 0}}));
      return Graph;
    };
    std::vector<LinkGraph> Graphs;
    Graphs.push_back(
        MakeGraph(Target::X86_64, Endianness::Little, ObjectFormat::ELF));
    Graphs.push_back(
        MakeGraph(Target::X86_64, Endianness::Big, ObjectFormat::MachO));
    Graphs.push_back(
        MakeGraph(Target::RISCV64, Endianness::Little, ObjectFormat::MachO));
    Graphs.push_back(
        MakeGraph(Target::X86_64, Endianness::Little, ObjectFormat::MachO));
    ASSERT_TRUE(applyRelocations(Graphs.back()));
    for (auto &Graph : Graphs) {
      EXPECT_FALSE(MachOWriter::layout(Graph));
      EXPECT_EQ(Graph.getSections()[0].Address, 0U);
    }

    auto Unrelocated =
        MakeGraph(Target::X86_64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(MachOWriter::layout(Unrelocated));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    auto Result = MachOWriter::write(Unrelocated, Output);
    ASSERT_FALSE(Result);
    EXPECT_EQ(
        Result.error().Message,
        "Mach-O writer requires a relocated, finalized Mach-O link graph");
    EXPECT_TRUE(Bytes.empty());
  }
}

TEST_P(NativeWriterMachOTest, AppliesMachOAbsolutePointersAsRebases) {
  const auto Architecture = GetParam().Architecture;
  LinkGraph Graph(Architecture, Endianness::Little, ObjectFormat::MachO);
  ASSERT_TRUE(Graph.beginInput("absolute.o"));
  auto Text = Graph.addSection(
      Section{"__text", SectionKind::Text, 4, 4, 0, 0,
              Architecture == Target::X86_64
                  ? std::vector<WasmEdge::Byte>{0xC3, 0, 0, 0}
                  : std::vector<WasmEdge::Byte>{0xC0, 0x03, 0x5F, 0xD6}});
  auto Data = Graph.addSection(Section{"__data", SectionKind::Data, 8, 8, 0, 0,
                                       std::vector<WasmEdge::Byte>(8)});
  auto EHFrame = Graph.addSection(Section{"__eh_frame",
                                          SectionKind::Unwind,
                                          8,
                                          4,
                                          0,
                                          0,
                                          {0, 0, 0, 0},
                                          SectionPurpose::EHFrame});
  ASSERT_TRUE(Text && Data && EHFrame);
  auto Function =
      Graph.addSymbol(Symbol{"_f0", *Text, 0, 4, true, std::nullopt, true});
  ASSERT_TRUE(Function);
  const uint32_t Type = Architecture == Target::X86_64
                            ? llvm::MachO::X86_64_RELOC_UNSIGNED
                            : llvm::MachO::ARM64_RELOC_UNSIGNED;
  ASSERT_TRUE(Graph.addRelocation(
      Relocation{*Data, 0, Type, *Function, 0, true, ObjectFormat::MachO, 8}));
  ASSERT_TRUE(MachOWriter::layout(Graph));
  ASSERT_TRUE(applyRelocations(Graph));
  ASSERT_EQ(Graph.getRebases().size(), 1U);
  EXPECT_EQ(
      readInteger(Graph.getSections()[*Data].Content, 0, 8, Endianness::Little),
      Graph.getSections()[*Text].Address);

  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  ASSERT_TRUE(MachOWriter::write(Graph, Output));
  auto Object =
      llvm::object::ObjectFile::createObjectFile(llvm::MemoryBufferRef(
          llvm::StringRef(reinterpret_cast<const char *>(Bytes.data()),
                          Bytes.size()),
          "absolute.dylib"));
  ASSERT_TRUE(static_cast<bool>(Object)) << llvm::toString(Object.takeError());
  auto *MachO = llvm::dyn_cast<llvm::object::MachOObjectFile>(&**Object);
  ASSERT_NE(MachO, nullptr);
  llvm::Error Error = llvm::Error::success();
  std::vector<std::pair<std::string, uint64_t>> Rebased;
  for (const auto &Entry : MachO->rebaseTable(Error)) {
    Rebased.emplace_back(Entry.segmentName().str(), Entry.address());
  }
  ASSERT_FALSE(static_cast<bool>(Error)) << llvm::toString(std::move(Error));
  EXPECT_EQ(Rebased, (std::vector<std::pair<std::string, uint64_t>>{
                         {"__DATA", Graph.getSections()[*Data].Address}}));
}

INSTANTIATE_TEST_SUITE_P(Architectures, NativeWriterMachOTest,
                         testing::Values(ArchitectureCase{Target::X86_64},
                                         ArchitectureCase{Target::AArch64}),
                         architectureCaseName);

TEST(NativeWriterMachOTest, RejectsUnsupportedAndMisplacedRebases) {
  const std::array<std::function<void(Rebase &)>, 3> Mutations{
      {[](Rebase &Value) { Value.Type = llvm::MachO::X86_64_RELOC_SIGNED; },
       [](Rebase &Value) { Value.Width = 4; },
       [](Rebase &Value) { Value.Format = ObjectFormat::ELF; }}};
  for (const auto &Mutate : Mutations) {
    auto Graph = makeMachOGraph(Target::X86_64);
    ASSERT_TRUE(MachOWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    Mutate(const_cast<std::vector<Rebase> &>(Graph.getRebases())[0]);
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    auto Result = MachOWriter::write(Graph, Output);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message, "unsupported Mach-O rebase");
    EXPECT_TRUE(Bytes.empty());
  }

  for (const bool HasData : {false, true}) {
    LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Graph.beginInput("text-rebase.o"));
    auto Text = Graph.addSection(Section{"__text", SectionKind::Text, 16, 16, 0,
                                         0, std::vector<WasmEdge::Byte>(16)});
    ASSERT_TRUE(Text);
    if (HasData) {
      ASSERT_TRUE(Graph.addSection(Section{"__data", SectionKind::Data, 8, 8, 0,
                                           0, std::vector<WasmEdge::Byte>(8)}));
    }
    ASSERT_TRUE(Graph.addRebase(Rebase{
        *Text, 8, static_cast<uint32_t>(llvm::MachO::X86_64_RELOC_UNSIGNED), 0,
        8, ObjectFormat::MachO}));
    ASSERT_TRUE(MachOWriter::layout(Graph));
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    auto Result = MachOWriter::write(Graph, Output);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message,
              HasData ? "Mach-O rebase precedes its segment"
                      : "Mach-O rebase targets an empty segment");
    EXPECT_TRUE(Bytes.empty());
  }
}

} // namespace
