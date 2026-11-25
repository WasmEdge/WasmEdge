// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "LinkerCommonTestHelpers.h"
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
#include <limits>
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

static_assert(!std::is_move_constructible_v<Writer>);

class ScopedLoggingCallback {
public:
  explicit ScopedLoggingCallback(std::vector<std::string> &Logs)
      : Logger(spdlog::default_logger()), Level(spdlog::get_level()) {
    WasmEdge::Log::setLoggingCallback(
        [&](const spdlog::details::log_msg &Value) {
          Logs.emplace_back(Value.payload.data(), Value.payload.size());
        });
    WasmEdge::Log::setWarnLoggingLevel();
  }

  ~ScopedLoggingCallback() {
    spdlog::set_default_logger(Logger);
    spdlog::set_level(Level);
  }

private:
  std::shared_ptr<spdlog::logger> Logger;
  spdlog::level::level_enum Level;
};

struct ArchitectureCase {
  Target Architecture;
};

[[maybe_unused]] std::string
architectureCaseName(const testing::TestParamInfo<ArchitectureCase> &Info) {
  return getArchitectureName(Info.param.Architecture);
}

#if WASMEDGE_OS_WINDOWS
class ScopedInvalidParameterHandler {
public:
  ScopedInvalidParameterHandler()
      : Previous(_set_thread_local_invalid_parameter_handler(ignore)) {}

  ~ScopedInvalidParameterHandler() {
    _set_thread_local_invalid_parameter_handler(Previous);
  }

private:
  static void ignore(const wchar_t *, const wchar_t *, const wchar_t *,
                     unsigned int, uintptr_t) {}

  _invalid_parameter_handler Previous;
};
#endif

template <typename F>
LinkGraph rebuildWithSectionContent(const LinkGraph &Source, SectionId Id,
                                    F &&Mutate) {
  LinkGraph Result(Source.getTarget(), Source.getEndianness(),
                   Source.getFormat());
  EXPECT_TRUE(Result.beginInput("rebuilt-test-graph"));
  for (SectionId I = 0; I < Source.getSections().size(); ++I) {
    auto Value = Source.getSections()[I];
    if (I == Id) {
      Mutate(Value.Content);
    }
    EXPECT_TRUE(Result.addSection(std::move(Value)));
  }
  for (const auto &Value : Source.getSymbols()) {
    EXPECT_TRUE(Result.addSymbol(Value));
  }
  for (const auto &Value : Source.getRelocations()) {
    EXPECT_TRUE(Result.addRelocation(Value));
  }
  for (const auto &Value : Source.getRebases()) {
    EXPECT_TRUE(Result.addRebase(Value));
  }
  for (const auto &Value : Source.getEHFrameReferences()) {
    EXPECT_TRUE(Result.addEHFrameReference(Value));
  }
  for (const auto &Value : Source.getCompactUnwind()) {
    EXPECT_TRUE(Result.addCompactUnwind(Value));
  }
  if (Source.getFormat() == ObjectFormat::ELF) {
    EXPECT_TRUE(Result.setELFFlags(Source.getELFFlags()));
  }
  return Result;
}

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
  XDataContent[0] = 1;
  if (Architecture == Target::AArch64) {
    XDataContent[3] = 0x08;
    XDataContent[4] = 0xE4;
    std::fill(XDataContent.begin() + 5, XDataContent.begin() + 8, 0xE3);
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

class PEArchitectureTest
    : public testing::Test,
      public testing::WithParamInterface<ArchitectureCase> {};

class ELFArchitectureTest : public testing::Test,
                            public testing::WithParamInterface<ELFCase> {};

class MachOArchitectureTest
    : public testing::Test,
      public testing::WithParamInterface<ArchitectureCase> {};

void writeInteger(std::vector<WasmEdge::Byte> &Bytes, size_t Offset,
                  uint64_t Value, uint8_t Width, Endianness Endian) {
  for (uint8_t I = 0; I < Width; ++I) {
    const uint8_t Shift = Endian == Endianness::Little ? I : Width - I - 1;
    Bytes.at(Offset + I) = static_cast<WasmEdge::Byte>(Value >> (Shift * 8));
  }
}

std::vector<WasmEdge::Byte> makeEHFrame(Endianness Endian) {
  constexpr size_t CIERecordSize = 17;
  constexpr size_t FDERecordSize = 17;
  constexpr size_t TerminatorSize = 4;
  std::vector<WasmEdge::Byte> Bytes(CIERecordSize + FDERecordSize * 2 +
                                    TerminatorSize);
  writeInteger(Bytes, 0, 13, 4, Endian);
  Bytes[8] = 1;
  Bytes[9] = 'z';
  Bytes[10] = 'R';
  Bytes[12] = 1;
  Bytes[13] = 0x78;
  Bytes[14] = 16;
  Bytes[15] = 1;
  Bytes[16] = 0x1B;
  for (size_t I = 0; I < 2; ++I) {
    const size_t Offset = CIERecordSize + I * FDERecordSize;
    writeInteger(Bytes, Offset, 13, 4, Endian);
    writeInteger(Bytes, Offset + 4, Offset + 4, 4, Endian);
    writeInteger(Bytes, Offset + 12, 2, 4, Endian);
  }
  return Bytes;
}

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
  auto EHFrame = Graph.addSection(Section{
      ".eh_frame", SectionKind::Unwind, 8, makeEHFrame(Test.Endian).size(), 0,
      0, makeEHFrame(Test.Endian), SectionPurpose::EHFrame});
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

uint64_t readInteger(const std::vector<WasmEdge::Byte> &Bytes, size_t Offset,
                     uint8_t Width, Endianness Endian) {
  uint64_t Result = 0;
  for (uint8_t I = 0; I < Width; ++I) {
    const uint8_t Shift = Endian == Endianness::Little ? I : Width - I - 1;
    Result |= static_cast<uint64_t>(Bytes[Offset + I]) << (Shift * 8);
  }
  return Result;
}

uint64_t readULEB(const std::vector<WasmEdge::Byte> &Bytes, size_t &Offset,
                  size_t End) {
  uint64_t Result = 0;
  for (uint8_t Shift = 0; Shift < 64 && Offset < End; Shift += 7) {
    const uint8_t Value = Bytes[Offset++];
    Result |= static_cast<uint64_t>(Value & 0x7F) << Shift;
    if ((Value & 0x80) == 0) {
      return Result;
    }
  }
  ADD_FAILURE() << "malformed ULEB";
  return 0;
}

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

const llvm::object::SectionRef *
findSection(const llvm::object::ObjectFile &Object, std::string_view Wanted,
            llvm::object::SectionRef &Storage) {
  for (const auto &Section : Object.sections()) {
    auto Name = getSectionName(Section);
    EXPECT_TRUE(static_cast<bool>(Name));
    if (Name && *Name == llvm::StringRef(Wanted.data(), Wanted.size())) {
      Storage = Section;
      return &Storage;
    }
  }
  return nullptr;
}

LinkGraph pointFDEsAtText(const LinkGraph &Graph, Endianness Endian) {
  return rebuildWithSectionContent(Graph, 2, [&](auto &EHContent) {
    for (size_t I = 0; I < 2; ++I) {
      const size_t FieldOffset = 17 + I * 17 + 8;
      const uint64_t FieldAddress =
          Graph.getSections()[2].Address + FieldOffset;
      const uint64_t FunctionAddress = Graph.getSections()[0].Address + I * 2;
      const int64_t Delta = static_cast<int64_t>(FunctionAddress) -
                            static_cast<int64_t>(FieldAddress);
      for (uint8_t Byte = 0; Byte < 4; ++Byte) {
        const uint8_t Shift = Endian == Endianness::Little ? Byte : 3 - Byte;
        EHContent[FieldOffset + Byte] = static_cast<WasmEdge::Byte>(
            static_cast<uint32_t>(Delta) >> (Shift * 8));
      }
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

TEST_P(PEArchitectureTest, WritesDeterministicPE32PlusDLLs) {
  constexpr uint64_t ImageBase = UINT64_C(0x180000000);
  const auto Architecture = GetParam().Architecture;
  auto Graph = makePEGraph(Architecture);
  ASSERT_TRUE(PEWriter::layout(Graph));
  Graph = rebuildWithSectionContent(Graph, 2, [&](auto &Data) {
    for (uint8_t I = 0; I < 8; ++I) {
      Data[I] = static_cast<WasmEdge::Byte>(Graph.getSections()[0].Address >>
                                            (I * 8));
    }
  });
  Graph = rebuildWithSectionContent(Graph, 4, [&](auto &PData) {
    auto WritePData = [&](size_t Offset, uint64_t Value) {
      for (uint8_t I = 0; I < 4; ++I) {
        PData[Offset + I] = static_cast<WasmEdge::Byte>(Value >> (I * 8));
      }
    };
    WritePData(0, Graph.getSections()[0].Address - ImageBase);
    WritePData(4, (Architecture == Target::X86_64
                       ? Graph.getSections()[0].Address + 4
                       : Graph.getSections()[5].Address) -
                      ImageBase);
    if (Architecture == Target::X86_64) {
      WritePData(8, Graph.getSections()[5].Address - ImageBase);
    }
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
            Graph.getSections()[0].Address - ImageBase);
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
                {"alias", static_cast<uint32_t>(Graph.getSections()[0].Address -
                                                ImageBase)},
                {"alpha", static_cast<uint32_t>(Graph.getSections()[0].Address -
                                                ImageBase)}}));
  std::map<std::string, uint32_t> Sections;
  for (const auto &Section : PE->sections()) {
    auto Name = getSectionName(Section);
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
  for (const char *Name : {".rdata", ".pdata", ".reloc"}) {
    EXPECT_NE(Sections.count(Name), 0U) << Name;
  }
  for (const char *Name : {".xdata", ".edata"}) {
    EXPECT_EQ(Sections.count(Name), 0U) << Name;
  }
  EXPECT_EQ(Sections[".rdata"], llvm::COFF::IMAGE_SCN_CNT_INITIALIZED_DATA |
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
      static_cast<uint32_t>(Graph.getSections()[2].Address - ImageBase);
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
  const auto *Header = getPE32PlusHeader(*PE);
  ASSERT_NE(Header, nullptr);
  const auto *COFFHeader = getCOFFHeader(*PE);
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
  const auto *Header = getPE32PlusHeader(*PE);
  ASSERT_NE(Header, nullptr);
  EXPECT_EQ(Header->SizeOfHeaders % 512, 0U);
  EXPECT_NE(findSection(*PE, ".rdata", Storage), nullptr);
  EXPECT_GE(Storage.getAddress(), Header->ImageBase + Header->SizeOfHeaders);
}

TEST(PEWriterTest, RejectsInvalidRebasesAndOverflowAtomically) {
  auto Graph = makePEGraph(Target::X86_64);
  ASSERT_TRUE(PEWriter::layout(Graph));
  ASSERT_TRUE(applyRelocations(Graph));
  auto &RebaseValue = const_cast<std::vector<Rebase> &>(Graph.getRebases())[0];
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
  EXPECT_EQ(Overflow.getSections()[0].Address, 0U);
  EXPECT_EQ(Overflow.getSections()[0].FileOffset, 0U);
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
  EXPECT_EQ(Graph.getSections()[1].Address % 8192, 0U);
  EXPECT_EQ(Graph.getSections()[2].Address % 16384, 0U);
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
  ASSERT_NE(COFF->getPE32PlusHeader(), nullptr);
  uint64_t RawEnd = COFF->getPE32PlusHeader()->SizeOfHeaders;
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
    for (uint8_t I = 0; I < 4; ++I) {
      Content[I] = static_cast<WasmEdge::Byte>(Value >> (I * 8));
    }
    Graph = rebuildWithSectionContent(Graph, Section, [&](auto &Data) {
      std::copy(Content.begin(), Content.end(),
                Data.begin() + static_cast<std::ptrdiff_t>(Offset));
    });
  };
  const uint32_t TextRVA =
      static_cast<uint32_t>(Graph.getSections()[*Text].Address - ImageBase);
  const uint32_t XDataRVA =
      static_cast<uint32_t>(Graph.getSections()[*XData].Address - ImageBase);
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
  const uint64_t TableRVA = std::min(Graph.getSections()[*PDataA].Address,
                                     Graph.getSections()[*PDataB].Address) -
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
  EXPECT_EQ(Graph.getSections()[1].Address % 65536, 0U);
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
                Graph.getSections()[1].Address - UINT64_C(0x180000000) + 64);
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
  const uint64_t BSSRVA = Probe.getSections()[1].Address - ImageBase;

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
  ASSERT_NE(COFF->getPE32PlusHeader(), nullptr);
  EXPECT_EQ(COFF->getPE32PlusHeader()->SizeOfImage, ImageLimit);
}

TEST(PEWriterTest, RejectsSymbolsReferencingSortedRuntimeFunctions) {
  auto Graph = makePEGraph(Target::X86_64);
  ASSERT_TRUE(
      Graph.addSymbol(Symbol{"bad_pdata", 4, 0, 12, true, std::nullopt, true}));
  ASSERT_TRUE(PEWriter::layout(Graph));
  constexpr uint64_t ImageBase = UINT64_C(0x180000000);
  const uint32_t TextRVA =
      static_cast<uint32_t>(Graph.getSections()[0].Address - ImageBase);
  const uint32_t XDataRVA =
      static_cast<uint32_t>(Graph.getSections()[5].Address - ImageBase);
  Graph = rebuildWithSectionContent(Graph, 4, [&](auto &PData) {
    for (const auto &[Offset, Value] :
         std::array<std::pair<size_t, uint32_t>, 3>{
             {{0, TextRVA}, {4, TextRVA + 4}, {8, XDataRVA}}}) {
      for (uint8_t I = 0; I < 4; ++I) {
        PData[Offset + I] = static_cast<WasmEdge::Byte>(Value >> (I * 8));
      }
    }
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
      static_cast<uint32_t>(Graph.getSections()[0].Address - ImageBase);
  const uint32_t XDataRVA =
      static_cast<uint32_t>(Graph.getSections()[5].Address - ImageBase);
  Graph = rebuildWithSectionContent(Graph, 4, [&](auto &PData) {
    auto Write = [&](size_t Offset, uint32_t Value) {
      for (uint8_t I = 0; I < 4; ++I) {
        PData[Offset + I] = static_cast<WasmEdge::Byte>(Value >> (I * 8));
      }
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

TEST(PEWriterTest, RejectsDuplicateAndOverlappingX86RuntimeFunctions) {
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
        static_cast<uint32_t>(Graph.getSections()[*Text].Address - ImageBase);
    const uint32_t XDataRVA =
        static_cast<uint32_t>(Graph.getSections()[*XData].Address - ImageBase);
    Graph = rebuildWithSectionContent(Graph, *PData, [&](auto &Content) {
      auto Write = [&](size_t Offset, uint32_t Value) {
        for (uint8_t I = 0; I < 4; ++I) {
          Content[Offset + I] = static_cast<WasmEdge::Byte>(Value >> (I * 8));
        }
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

TEST(PEWriterTest, RejectsInvalidAArch64RuntimeFunctionEntries) {
  struct Case {
    uint32_t Unwind;
    std::string_view Message;
    uint64_t Offset;
    DiagnosticKind Kind;
    uint32_t XDataHeader = 0;
  };
  const std::array<Case, 6> Cases{{
      {0, "invalid AArch64 PE unwind record", 0, DiagnosticKind::Malformed},
      {0, "invalid AArch64 PE unwind record", 0, DiagnosticKind::Malformed,
       1 | (UINT32_C(5) << 27)},
      {0, "invalid AArch64 PE unwind record", 0, DiagnosticKind::Malformed,
       1 | (UINT32_C(1) << 18) | (UINT32_C(1) << 27)},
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
        static_cast<uint32_t>(Graph.getSections()[0].Address - PEImageBase);
    const uint32_t XDataRVA =
        static_cast<uint32_t>(Graph.getSections()[5].Address - PEImageBase);
    Graph = rebuildWithSectionContent(Graph, 4, [&](auto &PData) {
      writeInteger(PData, 0, TextRVA, 4, Endianness::Little);
      writeInteger(PData, 4, Test.Unwind == 0 ? XDataRVA : Test.Unwind, 4,
                   Endianness::Little);
    });
    Graph = rebuildWithSectionContent(Graph, 5, [&](auto &XData) {
      std::fill(XData.begin(), XData.end(), 0);
      writeInteger(XData, 0, Test.XDataHeader, 4, Endianness::Little);
    });
    auto Result = normalizePERuntimeFunctions(Graph);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message, Test.Message);
    EXPECT_EQ(Result.error().Section, 4U);
    EXPECT_EQ(Result.error().Offset, Test.Offset);
    EXPECT_EQ(Result.error().Kind, Test.Kind);
  }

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
    EXPECT_EQ(Graph.getSections()[0].Address, 0U);
    EXPECT_EQ(Graph.getSections()[0].FileOffset, 0U);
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
  auto &RebaseValue =
      const_cast<std::vector<Rebase> &>(Rebased.getRebases())[0];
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
    for (size_t I = 0; I < Count; ++I) {
      ASSERT_TRUE(Graph.addRebase(Rebase{*Data, I * 8,
                                         llvm::COFF::IMAGE_REL_AMD64_ADDR64, 0,
                                         8, ObjectFormat::COFF}));
    }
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

TEST_P(ELFArchitectureTest, LaysOutImage) {
  auto Graph = makeELFGraph(GetParam());
  EXPECT_TRUE(ELFWriter::layout(Graph));
}

TEST_P(ELFArchitectureTest, WritesLoadableImage) {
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
  ASSERT_EQ(HeaderBytes.size(), 12U + 2U * 8U);
  EXPECT_EQ(HeaderBytes[0], 1);
  EXPECT_EQ(HeaderBytes[1], 0x1B);
  EXPECT_EQ(HeaderBytes[2], 0x03);
  EXPECT_EQ(HeaderBytes[3], 0x3B);
  EXPECT_EQ(readInteger(HeaderBytes, 8, 4, Test.Endian), 2U);
  uint64_t Previous = 0;
  for (size_t I = 0; I < 2; ++I) {
    const auto HeaderAddress =
        static_cast<int64_t>(HeaderSection->getAddress());
    const uint64_t FunctionAddress = static_cast<uint64_t>(
        HeaderAddress + static_cast<int32_t>(readInteger(
                            HeaderBytes, 12 + I * 8, 4, Test.Endian)));
    const uint64_t FDEAddress = static_cast<uint64_t>(
        HeaderAddress + static_cast<int32_t>(readInteger(
                            HeaderBytes, 16 + I * 8, 4, Test.Endian)));
    EXPECT_EQ(FunctionAddress, Graph.getSections()[0].Address + I * 2);
    EXPECT_EQ(FDEAddress, Graph.getSections()[2].Address + 17 + I * 17);
    if (I != 0) {
      EXPECT_LT(Previous, FunctionAddress);
    }
    Previous = FunctionAddress;
  }
}

TEST(ELFWriterTest, UsesTargetMaximumPageSizeForLoadSegments) {
  for (const auto &Test :
       {ELFCase{Target::ARM, Endianness::Little,
                static_cast<uint16_t>(llvm::ELF::EM_ARM),
                static_cast<uint32_t>(llvm::ELF::R_ARM_RELATIVE), false},
        ELFCase{Target::AArch64, Endianness::Little,
                static_cast<uint16_t>(llvm::ELF::EM_AARCH64),
                static_cast<uint32_t>(llvm::ELF::R_AARCH64_RELATIVE), true}}) {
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
      const uint64_t FileOffset =
          readInteger(Bytes, Header + (Test.Is64 ? 8 : 4), Width, Test.Endian);
      const uint64_t Address =
          readInteger(Bytes, Header + (Test.Is64 ? 16 : 8), Width, Test.Endian);
      const uint64_t Alignment = readInteger(
          Bytes, Header + (Test.Is64 ? 48 : 28), Width, Test.Endian);
      EXPECT_EQ(Alignment, UINT64_C(65536))
          << getArchitectureName(Test.Architecture);
      EXPECT_EQ(FileOffset % Alignment, Address % Alignment);
    }
    EXPECT_GE(LoadCount, 3U);
  }
}

TEST(ELFWriterTest, KeepsRoundedLoadRangesDisjointWithOverAlignment) {
  for (const auto &Test :
       {ELFCase{Target::ARM, Endianness::Little,
                static_cast<uint16_t>(llvm::ELF::EM_ARM),
                static_cast<uint32_t>(llvm::ELF::R_ARM_RELATIVE), false},
        ELFCase{Target::AArch64, Endianness::Little,
                static_cast<uint16_t>(llvm::ELF::EM_AARCH64),
                static_cast<uint32_t>(llvm::ELF::R_AARCH64_RELATIVE), true}}) {
    LinkGraph Graph(Test.Architecture, Test.Endian);
    ASSERT_TRUE(Graph.beginInput("over-aligned.o"));
    if (Test.Architecture == Target::ARM) {
      ASSERT_TRUE(Graph.setELFFlags(llvm::ELF::EF_ARM_EABI_VER5 |
                                    llvm::ELF::EF_ARM_ABI_FLOAT_HARD));
    }
    ASSERT_TRUE(Graph.addSection(
        Section{".text", SectionKind::Text, 16, 1, 0, 0, {0}}));
    ASSERT_TRUE(
        Graph.addSection(Section{".rodata.a", SectionKind::ReadOnly, 8, 8, 0, 0,
                                 std::vector<WasmEdge::Byte>(8)}));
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
      const uint64_t FileOffset =
          readInteger(Bytes, Header + (Test.Is64 ? 8 : 4), Width, Test.Endian);
      const uint64_t Address =
          readInteger(Bytes, Header + (Test.Is64 ? 16 : 8), Width, Test.Endian);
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

TEST(ELFWriterTest, RejectsRebaseIntoReadOnlySectionBeforeEmission) {
  LinkGraph Graph(Target::X86_64, Endianness::Little);
  ASSERT_TRUE(Graph.beginInput("read-only-rebase.o"));
  auto Text = Graph.addSection(
      Section{".text", SectionKind::Text, 16, 1, 0, 0, {0xC3}});
  auto Rodata = Graph.addSection(Section{".rodata", SectionKind::ReadOnly, 8, 8,
                                         0, 0, std::vector<WasmEdge::Byte>(8)});
  ASSERT_TRUE(Text && Rodata);
  auto TargetSymbol = Graph.addSymbol(
      Symbol{"target", *Text, 0, 1, false, std::nullopt, false});
  ASSERT_TRUE(TargetSymbol);
  ASSERT_TRUE(Graph.addRelocation(Relocation{*Rodata, 0, llvm::ELF::R_X86_64_64,
                                             *TargetSymbol, 0, false,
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

TEST(ELFWriterTest, ReservesProgramHeadersForSegmentsNotSections) {
  constexpr size_t SectionCount = 2000;
  LinkGraph Graph(Target::X86_64, Endianness::Little);
  ASSERT_TRUE(Graph.beginInput("many-sections.o"));
  for (size_t I = 0; I < SectionCount; ++I) {
    ASSERT_TRUE(Graph.addSection(Section{
        ".text." + std::to_string(I), SectionKind::Text, 16, 1, 0, 0, {0xC3}}));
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

TEST(ELFWriterTest, KeepsLargeBSSOutOfFileAndInLoadMemorySize) {
  constexpr uint64_t BSSSize = UINT64_C(4) * 1024 * 1024;
  LinkGraph Graph(Target::X86_64, Endianness::Little);
  ASSERT_TRUE(Graph.beginInput("large-bss.o"));
  ASSERT_TRUE(Graph.addSection(
      Section{".text", SectionKind::Text, 16, 1, 0, 0, {0xC3}}));
  ASSERT_TRUE(Graph.addSection(Section{".data", SectionKind::Data, 8, 8, 0, 0,
                                       std::vector<WasmEdge::Byte>(8)}));
  auto BSS = Graph.addSection(Section{".bss", SectionKind::BSS, 4096, BSSSize});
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
  ASSERT_TRUE(static_cast<bool>(Object)) << llvm::toString(Object.takeError());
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
      EXPECT_EQ(FileOffset + FileSize, DataFileOffset + DataSection->getSize());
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

TEST(ELFWriterTest, SplitsLoadSegmentBeforeOverAlignedBSS) {
  for (const auto &Test :
       {ELFCase{Target::X86_64, Endianness::Little,
                static_cast<uint16_t>(llvm::ELF::EM_X86_64),
                static_cast<uint32_t>(llvm::ELF::R_X86_64_RELATIVE), true},
        ELFCase{Target::ARM, Endianness::Little,
                static_cast<uint16_t>(llvm::ELF::EM_ARM),
                static_cast<uint32_t>(llvm::ELF::R_ARM_RELATIVE), false},
        ELFCase{Target::AArch64, Endianness::Little,
                static_cast<uint16_t>(llvm::ELF::EM_AARCH64),
                static_cast<uint32_t>(llvm::ELF::R_AARCH64_RELATIVE), true}}) {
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
        Graph.addSection(Section{".rodata", SectionKind::ReadOnly, Page, 16, 0,
                                 0, std::vector<WasmEdge::Byte>(16)}));
    ASSERT_TRUE(Graph.addSection(Section{".data", SectionKind::Data, 8, 16, 0,
                                         0, std::vector<WasmEdge::Byte>(16)}));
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
    for (uint16_t I = 0; I < ProgramHeaderCount; ++I) {
      const uint64_t Header = ProgramHeaderOffset + I * ProgramHeaderSize;
      if (readInteger(Bytes, Header, 4, Test.Endian) != llvm::ELF::PT_LOAD) {
        continue;
      }
      const uint64_t FileOffset =
          readInteger(Bytes, Header + (Test.Is64 ? 8 : 4), Width, Test.Endian);
      const uint64_t Address =
          readInteger(Bytes, Header + (Test.Is64 ? 16 : 8), Width, Test.Endian);
      const uint64_t Alignment = readInteger(
          Bytes, Header + (Test.Is64 ? 48 : 28), Width, Test.Endian);
      EXPECT_EQ(FileOffset % Alignment, Address % Alignment)
          << getArchitectureName(Test.Architecture);
    }
  }
}

TEST(ELFWriterTest, ReservesZeroFilledFileRangeForShortPROGBITSContent) {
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
  ASSERT_TRUE(static_cast<bool>(Object)) << llvm::toString(Object.takeError());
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

TEST_P(ELFArchitectureTest, ValidatesRebaseTypes) {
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
    Architectures, ELFArchitectureTest,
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

TEST(ELFWriterTest, ExportsThumbFunctionWithStateBit) {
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

TEST(ELFWriterTest, OmitsEHFrameHeaderWithoutEHFrame) {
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
    EXPECT_NE(readInteger(Bytes, ProgramHeaderOffset + I * ProgramHeaderSize, 4,
                          Endianness::Little),
              llvm::ELF::PT_GNU_EH_FRAME);
  }
}

TEST(ELFWriterTest, WritesARMExidxAndHardFloatABI) {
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
  const auto *ExidxSection = findSection(**Object, ".ARM.exidx", ExidxStorage);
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
  EXPECT_EQ(
      std::vector<WasmEdge::Byte>(Content->bytes_begin(), Content->bytes_end()),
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

TEST(ELFWriterTest, PreservesARMExidxAssociationsAndUsesOneSegment) {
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

TEST(ELFWriterTest, RejectsMalformedARMExidxContent) {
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

TEST(ELFWriterTest, RejectsContentForEmptyARMExidx) {
  LinkGraph Graph(Target::ARM, Endianness::Little);
  ASSERT_TRUE(Graph.beginInput("malformed-empty-arm.o"));
  ASSERT_TRUE(Graph.setELFFlags(llvm::ELF::EF_ARM_EABI_VER5 |
                                llvm::ELF::EF_ARM_ABI_FLOAT_HARD));
  auto Text = Graph.addSection(
      Section{".text", SectionKind::Text, 4, 4, 0, 0, {0, 0, 0, 0}});
  ASSERT_TRUE(Text);
  auto Exidx = Graph.addSection(Section{".ARM.exidx", SectionKind::Unwind, 4, 8,
                                        0, 0, std::vector<WasmEdge::Byte>(8),
                                        SectionPurpose::ARMExidx, 0, *Text});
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

TEST(ELFWriterTest, OmitsEmptyARMExidxFromProgramHeaders) {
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
    EXPECT_NE(readInteger(Bytes, ProgramHeaderOffset + I * ProgramHeaderSize, 4,
                          Endianness::Little),
              llvm::ELF::PT_ARM_EXIDX);
  }
}

TEST(ELFWriterTest, WritesSupportedARMABIFlags) {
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

TEST(ELFWriterTest, RejectsConflictingARMABIFlags) {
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

TEST(ELFWriterTest, RejectsUnsupportedARMABIFlags) {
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

TEST(ELFWriterTest, AcceptsDefinedPCRelativePersonality) {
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

TEST(ELFWriterTest, RejectsUnsupportedPersonalityEncodings) {
  for (const uint8_t Encoding : {uint8_t{0x9B}, uint8_t{0x03}}) {
    LinkGraph Graph(Target::X86_64, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("personality.o"));
    ASSERT_TRUE(Graph.addSection(
        Section{".text", SectionKind::Text, 16, 4, 0, 0, {0xC3, 0, 0xC3, 0}}));
    ASSERT_TRUE(Graph.addSection(
        Section{".eh_frame", SectionKind::Unwind, 8,
                makePersonalityEHFrame(Endianness::Little, Encoding).size(), 0,
                0, makePersonalityEHFrame(Endianness::Little, Encoding),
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

TEST(ELFWriterTest, AcceptsIndirectPersonalityWithRelativeSlot) {
  for (const bool HasRebase : {false, true}) {
    LinkGraph Graph(Target::X86_64, Endianness::Little);
    ASSERT_TRUE(Graph.beginInput("indirect-personality.o"));
    auto Text = Graph.addSection(
        Section{".text", SectionKind::Text, 16, 4, 0, 0, {0xC3, 0, 0xC3, 0}});
    auto Data = Graph.addSection(Section{".data", SectionKind::Data, 8, 8, 0, 0,
                                         std::vector<WasmEdge::Byte>(8)});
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

TEST(ELFWriterTest, RejectsCIEFieldsCrossingRecordBoundary) {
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
  EXPECT_NE(Result.error().Message.find("alignment fields"), std::string::npos);
  EXPECT_EQ(Result.error().Section, 1U);
  EXPECT_EQ(Result.error().SectionName, ".eh_frame");
  EXPECT_EQ(Result.error().Offset, 17U);
  EXPECT_EQ(Result.error().Kind, DiagnosticKind::Malformed);
  EXPECT_TRUE(OutputBytes.empty());
}

TEST(ELFWriterTest, AggregatesMultipleEHFrameSections) {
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
    auto EH = Graph.addSection(
        Section{".eh_frame." + std::to_string(I), SectionKind::Unwind, 8,
                makeEHFrame(Endianness::Little).size(), 0, 0,
                makeEHFrame(Endianness::Little), SectionPurpose::EHFrame});
    ASSERT_TRUE(EH);
    EHSections[I] = *EH;
  }
  ASSERT_TRUE(ELFWriter::layout(Graph));
  for (size_t SectionIndex = 0; SectionIndex < EHSections.size();
       ++SectionIndex) {
    Graph = rebuildWithSectionContent(
        Graph, EHSections[SectionIndex], [&](auto &Content) {
          for (size_t I = 0; I < 2; ++I) {
            const size_t FieldOffset = 17 + I * 17 + 8;
            const uint64_t FieldAddress =
                Graph.getSections()[EHSections[SectionIndex]].Address +
                FieldOffset;
            const uint64_t FunctionAddress =
                Graph.getSections()[*Text].Address + (SectionIndex * 2 + I) * 2;
            const int64_t Delta = static_cast<int64_t>(FunctionAddress) -
                                  static_cast<int64_t>(FieldAddress);
            for (uint8_t Byte = 0; Byte < 4; ++Byte) {
              Content[FieldOffset + Byte] = static_cast<WasmEdge::Byte>(
                  static_cast<uint32_t>(Delta) >> (Byte * 8));
            }
          }
        });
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
  EXPECT_EQ(readInteger(HeaderBytes, 8, 4, Endianness::Little), 4U);
  EXPECT_EQ(HeaderBytes.size(), 12U + 4U * 8U);
}

TEST(ELFWriterTest, KeepsHeadersInBSSOnlyImages) {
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
  ASSERT_TRUE(static_cast<bool>(Object)) << llvm::toString(Object.takeError());
  llvm::object::SectionRef Storage;
  const auto *DynStr = findSection(**Object, ".dynstr", Storage);
  ASSERT_NE(DynStr, nullptr);
  const uint64_t SectionHeaderOffset =
      readInteger(Bytes, 40, 8, Endianness::Little);
  const uint64_t ProgramHeaderCount =
      readInteger(Bytes, 56, 2, Endianness::Little);
  const uint64_t DynStrOffset =
      readInteger(Bytes, SectionHeaderOffset + DynStr->getIndex() * 64 + 24, 8,
                  Endianness::Little);
  EXPECT_GE(DynStrOffset, 64U + ProgramHeaderCount * 56U);
}

TEST(ELFWriterTest, AlignsGeneratedEHFrameHeader) {
  LinkGraph Graph(Target::X86_64, Endianness::Little);
  ASSERT_TRUE(Graph.beginInput("odd-end.o"));
  auto Text = Graph.addSection(Section{".text", SectionKind::Text, 16, 8, 0, 0,
                                       std::vector<WasmEdge::Byte>(8, 0xC3)});
  auto EH = Graph.addSection(Section{".eh_frame", SectionKind::Unwind, 8,
                                     makeEHFrame(Endianness::Little).size(), 0,
                                     0, makeEHFrame(Endianness::Little),
                                     SectionPurpose::EHFrame});
  auto Data = Graph.addSection(
      Section{".data", SectionKind::Data, 1, 3, 0, 0, {1, 2, 3}});
  ASSERT_TRUE(Text && EH && Data);
  ASSERT_TRUE(ELFWriter::layout(Graph));
  Graph = rebuildWithSectionContent(Graph, *EH, [&](auto &Content) {
    for (size_t I = 0; I < 2; ++I) {
      const size_t FieldOffset = 17 + I * 17 + 8;
      const uint64_t FieldAddress =
          Graph.getSections()[*EH].Address + FieldOffset;
      const uint64_t FunctionAddress =
          Graph.getSections()[*Text].Address + I * 2;
      const int64_t Delta = static_cast<int64_t>(FunctionAddress) -
                            static_cast<int64_t>(FieldAddress);
      for (uint8_t Byte = 0; Byte < 4; ++Byte) {
        Content[FieldOffset + Byte] = static_cast<WasmEdge::Byte>(
            static_cast<uint32_t>(Delta) >> (Byte * 8));
      }
    }
  });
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
  ASSERT_TRUE(static_cast<bool>(Object)) << llvm::toString(Object.takeError());
  llvm::object::SectionRef Storage;
  const auto *Header = findSection(**Object, ".eh_frame_hdr", Storage);
  ASSERT_NE(Header, nullptr);
  const uint64_t SectionHeaderOffset =
      readInteger(Bytes, 40, 8, Endianness::Little);
  const uint64_t HeaderOffset =
      readInteger(Bytes, SectionHeaderOffset + Header->getIndex() * 64 + 24, 8,
                  Endianness::Little);
  EXPECT_EQ(Header->getAddress() % 4, 0U);
  EXPECT_EQ(HeaderOffset % 4, 0U);
}

TEST(ELFWriterTest, RejectsELF32LayoutOverflowAtomically) {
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

TEST(ELFWriterTest, RejectsELF32GeneratedMetadataOverflowAtomically) {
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

TEST(ELFWriterTest, RejectsUnsupportedRebasesAndInvalidState) {
  const ELFCase Test{Target::X86_64, Endianness::Little,
                     static_cast<uint16_t>(llvm::ELF::EM_X86_64),
                     static_cast<uint32_t>(llvm::ELF::R_X86_64_RELATIVE), true};
  auto Graph = makeELFGraph(Test);
  ASSERT_TRUE(ELFWriter::layout(Graph));
  ASSERT_TRUE(applyRelocations(Graph));
  auto &RebaseValue = const_cast<std::vector<Rebase> &>(Graph.getRebases())[0];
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

TEST(ELFWriterTest, RejectsSectionContentOutsideOutput) {
  const ELFCase Test{Target::X86_64, Endianness::Little,
                     static_cast<uint16_t>(llvm::ELF::EM_X86_64),
                     static_cast<uint32_t>(llvm::ELF::R_X86_64_RELATIVE), true};
  auto Graph = makeELFGraph(Test);
  ASSERT_TRUE(ELFWriter::layout(Graph));
  ASSERT_TRUE(applyRelocations(Graph));
  const_cast<Section &>(Graph.getSections()[0]).FileOffset = UINT64_MAX;
  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  EXPECT_FALSE(ELFWriter::write(Graph, Output));
  EXPECT_TRUE(Bytes.empty());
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
                                     std::optional<TextField> Field = {}) {
  LinkGraph Graph(Target::X86_64, Endianness::Little);
  EXPECT_TRUE(Graph.beginInput("custom-eh.o"));
  EXPECT_TRUE(Graph.addSection(
      Section{".text", SectionKind::Text, 16, 4, 0, 0, {0xC3, 0, 0, 0}}));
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

TEST(ELFWriterTest, RejectsMalformedEHFrameRecords) {
  const std::vector<WasmEdge::Byte> Location{0, 0, 0, 0, 2, 0, 0, 0, 0};
  const auto Valid = makeCustomEHFrame("zR", {0x1B}, Location);
  auto Mutated = [&](size_t Offset, uint64_t Value, uint8_t Width) {
    auto Bytes = Valid;
    writeInteger(Bytes, Offset, Value, Width, Endianness::Little);
    return Bytes;
  };
  auto Truncated = Valid;
  Truncated.resize(Truncated.size() - 2);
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
      {Valid, "EH frame FDE range is outside text", 29,
       DiagnosticKind::Malformed},
      {Mutated(29, 0, 4), "EH frame FDE range is outside text", 29,
       DiagnosticKind::Malformed, true},
      {Mutated(29, 5, 4), "EH frame FDE range is outside text", 29,
       DiagnosticKind::Malformed, true},
      {Mutated(17, 0, 4), "EH frame terminator is not final", 17,
       DiagnosticKind::Malformed},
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
      {makeCustomEHFrame("zPR", {0x1B, 0x00, 0xE0, 0xFF, 0xFF, 0x1B}, Location),
       "EH frame personality target is invalid", 18, DiagnosticKind::Malformed},
      {makeCustomEHFrame("zPR", {0x1B, 0x00, 0x00, 0x10, 0x00, 0x1B}, Location),
       "EH frame personality target is invalid", 18, DiagnosticKind::Malformed},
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
       "missing EH frame personality encoding", 16, DiagnosticKind::Malformed},
      {makeCustomEHFrame("zPR", Personality, Location),
       "invalid EH frame personality address", 18, DiagnosticKind::Malformed},
      {makeCustomEHFrame("zL", {}, Location), "missing EH frame LSDA encoding",
       16, DiagnosticKind::Malformed},
      {makeCustomEHFrame("zX", {}, Location),
       "unsupported EH frame augmentation character", 16,
       DiagnosticKind::Unsupported},
      {makeCustomEHFrame("z", {}, Location),
       "missing EH frame FDE address encoding", 15,
       DiagnosticKind::Unsupported},
      {makeCustomEHFrame("zR", {0x1B, 0}, Location),
       "invalid EH frame augmentation payload", 17, DiagnosticKind::Malformed},
      {Mutated(21, 1000, 4), "invalid EH frame CIE pointer", 21,
       DiagnosticKind::Malformed},
      {Mutated(21, 1, 4), "EH frame FDE references an unknown CIE", 21,
       DiagnosticKind::Malformed},
      {makeCustomEHFrame("zR", {0x10}, Location),
       "invalid EH frame FDE initial location", 25, DiagnosticKind::Malformed},
      {makeCustomEHFrame("zR", {0x0B}, {0xFF, 0xFF, 0xFF, 0xFF, 2, 0, 0, 0, 0}),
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
       "invalid EH frame FDE initial location", 25, DiagnosticKind::Malformed},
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

TEST(ELFWriterTest, DecodesEHFramePointerEncodings) {
  const std::vector<std::vector<WasmEdge::Byte>> Frames{
      makeCustomEHFrame("zR", {0x1A}, {0, 0, 2, 0, 0, 0, 0}),
      makeCustomEHFrame("zR", {0x1C},
                        {0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0}),
      makeCustomEHFrame("zLR", {0x1B, 0x1B},
                        {0, 0, 0, 0, 2, 0, 0, 0, 4, 0, 0, 0, 0}),
  };
  const std::array<uint8_t, 3> Widths{2, 8, 4};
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
  }
}

TEST(ELFWriterTest, RejectsLayoutCursorOverflowAtomically) {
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

TEST(ELFWriterTest, RejectsInvalidWriteInputs) {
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
  ASSERT_TRUE(
      COFF.addSection(Section{".text", SectionKind::Text, 1, 1, 0, 0, {0xC3}}));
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

TEST(ELFWriterTest, RejectsUnsupportedFlagsAndLayoutInputs) {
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

TEST(ELFWriterTest, RejectsInconsistentLoadSegmentPlacement) {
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
    EXPECT_TRUE(
        Graph.setSectionAddress(Id, Graph.getSections()[Base].Address + Delta));
    EXPECT_TRUE(Graph.setSectionFileOffset(
        Id, Graph.getSections()[Base].FileOffset + Delta));
  };
  struct Case {
    std::function<void(LinkGraph &)> Mutate;
    std::string_view Message;
  };
  const std::array<Case, 5> Cases{{
      {[&](LinkGraph &Graph) { Move(Graph, 1, 0, 2); },
       "ELF sections overlap in a load segment"},
      {[&](LinkGraph &Graph) { Move(Graph, 2, 1, 8); },
       "ELF load segments share a page"},
      {[](LinkGraph &Graph) {
         EXPECT_TRUE(Graph.setSectionFileOffset(
             0, Graph.getSections()[0].Address + UINT64_C(16)));
       },
       "ELF section address precedes its offset"},
      {[](LinkGraph &Graph) {
         EXPECT_TRUE(Graph.setSectionAddress(0, Graph.getSections()[0].Address +
                                                    UINT64_C(16)));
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

TEST(ELFWriterTest, StartsNewLoadSegmentForDataAfterBSS) {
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

TEST(ELFWriterTest, PlacesGeneratedSectionsAfterInputSectionsInAnyOrder) {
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

TEST(ELFWriterTest, RejectsNonContiguousARMExidxSections) {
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

TEST(MachOWriterTest, BuildsCompressedUnwindInfoAndWritesFinalSection) {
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

TEST(MachOWriterTest, EmitsContentDerivedUUIDLoadCommand) {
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

TEST(MachOWriterTest, SelectsRegularPagesAndPreservesNonMergeableRecords) {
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
  const size_t Index = readInteger(Unwind->Content, 20, 4, Endianness::Little);
  const size_t Page =
      readInteger(Unwind->Content, Index + 4, 4, Endianness::Little);
  EXPECT_EQ(readInteger(Unwind->Content, Page, 4, Endianness::Little), 2U);
  EXPECT_EQ(readInteger(Unwind->Content, Page + 6, 2, Endianness::Little),
            FunctionCount);
}

TEST(MachOWriterTest, EncodesDwarfFallbackFromEHFrameBase) {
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
  const size_t Index = readInteger(Unwind->Content, 20, 4, Endianness::Little);
  const size_t Page =
      readInteger(Unwind->Content, Index + 4, 4, Endianness::Little);
  ASSERT_EQ(readInteger(Unwind->Content, Page, 4, Endianness::Little), 2U);
  EXPECT_EQ(readInteger(Unwind->Content, Page + 12, 4, Endianness::Little),
            UINT32_C(0x0300000C));
}

TEST(MachOWriterTest, RejectsInvalidAArch64NativeCompactUnwind) {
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
    ASSERT_TRUE(TooManyPersonalities.addCompactUnwind(CompactUnwindRecord{
        static_cast<SymbolId>(I), 16, 0x02000000, *PersonalityValue, {}, {}}));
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
  ASSERT_TRUE(DwarfLSDA.addCompactUnwind(
      CompactUnwindRecord{0, 16, 0x03000000, {}, *DwarfLSDASymbol, *DwarfFDE}));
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
                SectionKind::Unwind, 4, 4, 0, 0, std::vector<WasmEdge::Byte>(4),
                Purpose}));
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

  for (const uint32_t Encoding : {UINT32_C(0x02000020), UINT32_C(0x02000040),
                                  UINT32_C(0x04000020), UINT32_C(0x04001000)}) {
    auto InvalidARM = makeMachOCompactGraph(Target::AArch64, 1);
    ASSERT_TRUE(InvalidARM.addCompactUnwind(
        CompactUnwindRecord{0, 16, Encoding, {}, {}, {}}));
    EXPECT_FALSE(computeMachOUnwindInfoSize(InvalidARM)) << Encoding;
  }
}

TEST(MachOWriterTest, RejectsInvalidX86NativeCompactUnwind) {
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

TEST(MachOWriterTest, RejectsArm64eCompactModeForGenericAArch64) {
  auto Graph = makeMachOCompactGraph(Target::AArch64, 1);
  ASSERT_TRUE(Graph.addCompactUnwind(
      CompactUnwindRecord{0, 16, 0x05000000, {}, {}, {}}));
  EXPECT_FALSE(computeMachOUnwindInfoSize(Graph));
}

TEST(MachOWriterTest, SizesUnwindInfoAcrossRegularPageBoundary) {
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

TEST(MachOWriterTest, CapsReservedCommonEncodings) {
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

TEST(MachOWriterTest, AccountsForEveryLSDAEntry) {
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

TEST(MachOWriterTest, PrunesUnreferencedEHFrameFromCompactOutput) {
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
  EXPECT_EQ(Graph.getSymbols()[*Graph.getCompactUnwind()[0].LSDA].Section, 1U);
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

TEST(MachOWriterTest, RebuildsIndexesAfterPruningEHFrame) {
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
  ASSERT_TRUE(
      Graph.addRebase(Rebase{*AddedSection, 0, 1, 0, 8, ObjectFormat::MachO}));
  ASSERT_TRUE(
      Graph.addRebase(Rebase{*AddedSection, 6, 1, 0, 2, ObjectFormat::MachO}));
  EXPECT_FALSE(Graph.validate());
}

TEST(MachOWriterTest, RejectsMoreThanTwoPatchRelocationsWithoutChangingGraph) {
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

TEST(MachOWriterTest, RetainsIndependentDwarfCoverageWithCompactRecords) {
  LinkGraph Source(Target::AArch64, Endianness::Little, ObjectFormat::MachO);
  ASSERT_TRUE(Source.beginInput("dwarf-source.o"));
  auto SourceText = Source.addSection(Section{
      "__text", SectionKind::Text, 4, 16, 0, 0, std::vector<WasmEdge::Byte>(16),
      SectionPurpose::Default, 0x1000});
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
  auto Text = Graph.addSection(Section{"__text", SectionKind::Text, 4, 32, 0, 0,
                                       std::vector<WasmEdge::Byte>(32),
                                       SectionPurpose::Default, 0x1000});
  auto EH = Graph.addSection(*SourceEH);
  ASSERT_TRUE(Text && EH);
  auto Compact = Graph.addSymbol(Symbol{"_f0", *Text, 0, 16, true, {}, true});
  auto Dwarf = Graph.addSymbol(Symbol{"_f1", *Text, 16, 16, true, {}, true});
  ASSERT_TRUE(Compact && Dwarf);
  ASSERT_TRUE(Graph.addEHFrameReference(
      EHFrameReference{*EH, Source.getEHFrameReferences()[0].Offset, *Dwarf}));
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

TEST(MachOWriterTest, AssignsDwarfEntryToInterleavedIndependentFDE) {
  LinkGraph Source(Target::AArch64, Endianness::Little, ObjectFormat::MachO);
  ASSERT_TRUE(Source.beginInput("dwarf-source.o"));
  auto SourceText = Source.addSection(Section{
      "__text", SectionKind::Text, 4, 16, 0, 0, std::vector<WasmEdge::Byte>(16),
      SectionPurpose::Default, 0x1000});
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
  auto Text = Graph.addSection(Section{"__text", SectionKind::Text, 4, 48, 0, 0,
                                       std::vector<WasmEdge::Byte>(48),
                                       SectionPurpose::Default, 0x1000});
  auto EH = Graph.addSection(*SourceEH);
  ASSERT_TRUE(Text && EH);
  auto First = Graph.addSymbol(Symbol{"_f0", *Text, 0, 16, true, {}, true});
  auto Middle = Graph.addSymbol(Symbol{"_f1", *Text, 16, 16, true, {}, true});
  auto Last = Graph.addSymbol(Symbol{"_f2", *Text, 32, 16, true, {}, true});
  ASSERT_TRUE(First && Middle && Last);
  ASSERT_TRUE(Graph.addEHFrameReference(
      EHFrameReference{*EH, Source.getEHFrameReferences()[0].Offset, *Middle}));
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

TEST(MachOWriterTest, MarksGapsBetweenCompactUnwindRecords) {
  LinkGraph Graph(Target::AArch64, Endianness::Little, ObjectFormat::MachO);
  ASSERT_TRUE(Graph.beginInput("gap-coverage.o"));
  auto Text = Graph.addSection(Section{"__text", SectionKind::Text, 4, 48, 0, 0,
                                       std::vector<WasmEdge::Byte>(48),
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

TEST(MachOWriterTest, RetainsEHFrameForCompactDwarfFallback) {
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

TEST(MachOWriterTest, LeavesEHOnlyGraphUnchangedWhenPruning) {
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

TEST(MachOWriterTest, RejectsUnfinalizedCompactUnwindGraphs) {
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

TEST(MachOWriterTest, TracksPopulatedUnwindInfoExplicitly) {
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

TEST(MachOWriterTest, RejectsGraphMutationAfterUnwindInfoPopulation) {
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
  EXPECT_FALSE(EHReferenceGraph.addEHFrameReference(EHFrameReference{1, 0, 0}));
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

TEST(MachOWriterTest, RejectsEHFrameConversionAfterUnwindInfoPopulation) {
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

TEST(MachOWriterTest, FailedPopulationRemainsReserved) {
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

TEST(MachOWriterTest, ManualUnwindInfoSectionIsNotFinalized) {
  auto Graph = makeMachOCompactGraph(Target::AArch64, 1);
  ASSERT_TRUE(Graph.addCompactUnwind(
      CompactUnwindRecord{0, 16, 0x02000000, {}, {}, {}}));
  std::vector<WasmEdge::Byte> Content(28);
  Content[0] = 1;
  ASSERT_TRUE(Graph.addSection(Section{"__unwind_info", SectionKind::Unwind, 4,
                                       28, 0, 0, std::move(Content),
                                       SectionPurpose::UnwindInfo}));
  EXPECT_EQ(Graph.getMachOUnwindInfoState(), MachOUnwindInfoState::None);
  EXPECT_FALSE(Graph.validate());
  EXPECT_FALSE(MachOWriter::layout(Graph));
}

TEST(MachOWriterTest, RejectsCompactSymbolAddressOverflow) {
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

TEST_P(MachOArchitectureTest, WritesDylibWithoutUnwindMetadata) {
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

TEST(MachOWriterTest, OmitsAbsentBuildVersionsFromLoadCommands) {
  LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::MachO);
  ASSERT_TRUE(Graph.beginInput("no-build-version.o"));
  ASSERT_TRUE(Graph.addSection(Section{"__data", SectionKind::Data, 8, 8, 0, 0,
                                       std::vector<WasmEdge::Byte>(8)}));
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

TEST(MachOWriterTest, WritesOrderedVariableSizeBuildVersions) {
  LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::MachO);
  ASSERT_TRUE(Graph.beginInput("build-versions.o"));
  ASSERT_TRUE(Graph.addSection(Section{"__data", SectionKind::Data, 8, 8, 0, 0,
                                       std::vector<WasmEdge::Byte>(8)}));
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
    EXPECT_EQ(readInteger(Bytes, Offset + 8, 4, Endianness::Little), Platform);
    EXPECT_EQ(readInteger(Bytes, Offset + 12, 4, Endianness::Little),
              MinimumOS);
    EXPECT_EQ(readInteger(Bytes, Offset + 16, 4, Endianness::Little), SDK);
    ASSERT_EQ(readInteger(Bytes, Offset + 20, 4, Endianness::Little),
              Tools.size());
    for (size_t I = 0; I < Tools.size(); ++I) {
      EXPECT_EQ(readInteger(Bytes, Offset + 24 + I * 8, 4, Endianness::Little),
                Tools[I].Tool);
      EXPECT_EQ(readInteger(Bytes, Offset + 28 + I * 8, 4, Endianness::Little),
                Tools[I].Version);
    }
  };
  Check(BuildVersions[0], 32, 1, UINT32_C(0x000D0102), UINT32_C(0x000E0304),
        {{3, UINT32_C(0x004A0000)}});
  Check(BuildVersions[1], 40, 7, UINT32_C(0x00100102), UINT32_C(0x00110304),
        {{1, UINT32_C(0x000F0000)}, {4, UINT32_C(0x00100000)}});
}

TEST(MachOWriterTest, PreservesLegacyVersionMinCommand) {
  LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::MachO);
  ASSERT_TRUE(Graph.beginInput("version-min.o"));
  ASSERT_TRUE(Graph.addSection(Section{"__data", SectionKind::Data, 8, 8, 0, 0,
                                       std::vector<WasmEdge::Byte>(8)}));
  ASSERT_TRUE(
      Graph.addMachOBuildVersion(MachOBuildVersion{llvm::MachO::PLATFORM_MACOS,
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
  EXPECT_EQ(readInteger(Bytes, VersionMin[0] + 4, 4, Endianness::Little), 16U);
  EXPECT_EQ(readInteger(Bytes, VersionMin[0] + 8, 4, Endianness::Little),
            UINT32_C(0x000A0D00));
  EXPECT_EQ(readInteger(Bytes, VersionMin[0] + 12, 4, Endianness::Little),
            UINT32_C(0x000E0000));
}

TEST(MachOWriterTest, ChecksBuildVersionCommandSizeBoundaries) {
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

TEST(MachOWriterTest, RejectsBuildVersionAddedAfterLayoutAtomically) {
  LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::MachO);
  ASSERT_TRUE(Graph.beginInput("stale-layout.o"));
  ASSERT_TRUE(Graph.addSection(Section{"__text", SectionKind::Text, 1, 32, 0, 0,
                                       std::vector<WasmEdge::Byte>(32)}));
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

TEST_P(MachOArchitectureTest, WritesDeterministicDylib) {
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

TEST(MachOWriterTest, WritesAdjacentSegmentRanges) {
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

TEST(MachOWriterTest, KeepsLargeBSSOutOfLinkEditFileOffsets) {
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
  std::sort(VirtualRanges.begin(), VirtualRanges.end(),
            [](const auto &L, const auto &R) { return L.Address < R.Address; });
  std::sort(
      FileRanges.begin(), FileRanges.end(),
      [](const auto &L, const auto &R) { return L.FileOffset < R.FileOffset; });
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

TEST(MachOWriterTest, RejectsSectionContentOutsideOutput) {
  auto Graph = makeMachOGraph(Target::X86_64);
  ASSERT_TRUE(MachOWriter::layout(Graph));
  ASSERT_TRUE(applyRelocations(Graph));
  const_cast<Section &>(Graph.getSections()[0]).FileOffset = UINT64_MAX;
  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  EXPECT_FALSE(MachOWriter::write(Graph, Output));
  EXPECT_TRUE(Bytes.empty());
}

TEST(MachOWriterTest, RejectsMutatedInvalidLayoutsAtomically) {
  const auto MoveOnto = [](LinkGraph &Graph, SectionId Moved,
                           SectionId Target) {
    EXPECT_TRUE(
        Graph.setSectionAddress(Moved, Graph.getSections()[Target].Address));
    EXPECT_TRUE(Graph.setSectionFileOffset(
        Moved, Graph.getSections()[Target].FileOffset));
  };
  const std::array<std::function<void(LinkGraph &)>, 5> Mutations{
      {[](LinkGraph &Graph) {
         EXPECT_TRUE(Graph.setSectionAddress(4, Graph.getSections()[4].Address +
                                                    UINT64_C(8)));
       },
       [](LinkGraph &Graph) { EXPECT_TRUE(Graph.setSectionFileOffset(1, 0)); },
       [](LinkGraph &Graph) { EXPECT_TRUE(Graph.setSectionFileOffset(5, 1)); },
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

TEST(MachOWriterTest, WritesPageBiasedVirtualAddresses) {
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
      TextFileOffset = readInteger(Bytes, Command + 40, 8, Endianness::Little);
    } else if (SegmentName == "__LINKEDIT") {
      LinkEditAddress = readInteger(Bytes, Command + 24, 8, Endianness::Little);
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

TEST(MachOWriterTest, OmitsEmptyDataConstSegment) {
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
  ASSERT_TRUE(Graph.addSection(Section{"__data", SectionKind::Data, 8, 8, 0, 0,
                                       std::vector<WasmEdge::Byte>(8)}));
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

TEST(MachOWriterTest, RejectsRawCompactUnwind) {
  LinkGraph Graph(Target::AArch64, Endianness::Little, ObjectFormat::MachO);
  ASSERT_TRUE(Graph.beginInput("compact.o"));
  ASSERT_TRUE(Graph.addSection(
      Section{"__compact_unwind", SectionKind::Unwind, 8, 32, 0, 0,
              std::vector<WasmEdge::Byte>(32), SectionPurpose::CompactUnwind}));
  EXPECT_FALSE(MachOWriter::layout(Graph));
}

TEST(MachOWriterTest, RejectsResidualCompactUnwindWithEHFrame) {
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
  ASSERT_TRUE(Graph.addSection(
      Section{"__compact_unwind", SectionKind::Unwind, 8, 32, 0, 0,
              std::vector<WasmEdge::Byte>(32), SectionPurpose::CompactUnwind}));
  EXPECT_FALSE(MachOWriter::layout(Graph));
}

TEST(MachOWriterTest, RejectsSectionlessGraphConsistently) {
  LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::MachO);
  ASSERT_TRUE(Graph.beginInput("sectionless.o"));
  EXPECT_FALSE(MachOWriter::layout(Graph));
  ASSERT_TRUE(applyRelocations(Graph));
  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  EXPECT_FALSE(MachOWriter::write(Graph, Output));
  EXPECT_TRUE(Bytes.empty());
}

TEST(MachOWriterTest, RejectsBSSOnlyGraph) {
  LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::MachO);
  ASSERT_TRUE(Graph.beginInput("bss-only.o"));
  ASSERT_TRUE(
      Graph.addSection(Section{"__bss", SectionKind::BSS, 8, 8, 0, 0, {}}));
  EXPECT_FALSE(MachOWriter::layout(Graph));
}

TEST(MachOWriterTest, WritesBSSOnlyDataSegment) {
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
  ASSERT_TRUE(static_cast<bool>(Object)) << llvm::toString(Object.takeError());
}

TEST_P(MachOArchitectureTest, AppliesMachOAbsolutePointersAsRebases) {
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

INSTANTIATE_TEST_SUITE_P(Architectures, MachOArchitectureTest,
                         testing::Values(ArchitectureCase{Target::X86_64},
                                         ArchitectureCase{Target::AArch64}),
                         architectureCaseName);

TEST(MachOWriterTest, BoundsSectionOrdinalsAtomically) {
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

TEST(MachOWriterTest, RejectsUnsupportedAndMisplacedRebases) {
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

TEST(MachOWriterTest, RejectsInvalidExportName) {
  for (const auto &Name : {std::string(), std::string("_a\0b", 4)}) {
    LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::MachO);
    ASSERT_TRUE(Graph.beginInput("export-name.o"));
    auto Text = Graph.addSection(
        Section{"__text", SectionKind::Text, 16, 4, 0, 0, {0xC3, 0, 0, 0}});
    ASSERT_TRUE(Text);
    ASSERT_TRUE(Graph.addSymbol(Symbol{"_f0", *Text, 0, 4, true, Name, true}));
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

TEST(MachOWriterTest, RejectsUnsupportedGraphs) {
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
  EXPECT_EQ(Result.error().Message,
            "Mach-O writer requires a relocated, finalized Mach-O link graph");
  EXPECT_TRUE(Bytes.empty());
}

TEST(MachOWriterTest, RejectsLayoutCursorOverflowAtomically) {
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

TEST(MachOWriterTest, MergesAdjacentCompactUnwindRecords) {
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

TEST(MachOWriterTest, StoresLocalEncodingsInCompressedPages) {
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

TEST(MachOWriterTest, RejectsInvalidUnwindInfoPopulation) {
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
    ASSERT_TRUE(Named.addSection(Section{Name, SectionKind::Unwind, 4, 4, 0, 0,
                                         std::vector<WasmEdge::Byte>(4)}));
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
  EXPECT_FALSE(populateMachOUnwindInfo(EndOverflow,
                                       (UINT64_C(1) << 33) - (UINT32_MAX - 7)));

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

TEST(MachOWriterTest, SkipsCompactRecordsWithExistingFDEs) {
  for (const bool Relocated : {false, true}) {
    auto Graph = makeMachOCompactGraph(Target::AArch64, 2);
    if (Relocated) {
      for (const auto &[Section, Offset, Target] :
           std::array<std::tuple<SectionId, uint64_t, SymbolId>, 3>{
               {{0, 0, 0}, {0, 16, 1}, {1, 8, 0}}}) {
        ASSERT_TRUE(Graph.addRelocation(
            Relocation{Section, Offset,
                       static_cast<uint32_t>(llvm::MachO::ARM64_RELOC_UNSIGNED),
                       Target, 0, false, ObjectFormat::MachO, 8}));
      }
    } else {
      ASSERT_TRUE(Graph.addEHFrameReference(EHFrameReference{1, 8, 0}));
    }
    ASSERT_TRUE(Graph.addCompactUnwind(
        CompactUnwindRecord{0, 16, 0x02000000, {}, {}, {}}));
    Graph = rebuildWithSectionContent(Graph, 1,
                                      [](auto &Content) { Content[16] = 16; });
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

TEST(MachOWriterTest, ValidatesCompactUnwindRecords) {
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

TEST(NativeWriterTest, OwnsDescriptorUntilClose) {
  llvm::SmallString<128> Path;
  int File = -1;
  ASSERT_FALSE(
      llvm::sys::fs::createUniqueFile("wasmedge-writer-%%%%%%", File, Path));
  struct Cleanup {
    llvm::SmallString<128> Path;
    ~Cleanup() { llvm::sys::fs::remove(Path); }
  } CleanupGuard{Path};
  const std::array<WasmEdge::Byte, 4> Bytes{0x00, 0x7F, 0x80, 0xFF};

  {
    Writer Output(File);
    ASSERT_TRUE(Output.write(Bytes));
    ASSERT_TRUE(Output.close());
    EXPECT_TRUE(Output.close());
  }

#if WASMEDGE_OS_WINDOWS
  const ScopedInvalidParameterHandler InvalidParameterHandler;
  errno = 0;
  const int Duplicate = ::_dup(File);
  const int Error = errno;
  if (Duplicate != -1) {
    EXPECT_EQ(::_close(Duplicate), 0);
  }
  EXPECT_EQ(Duplicate, -1);
  EXPECT_EQ(Error, EBADF);
#else
  EXPECT_EQ(::close(File), -1);
#endif
  std::ifstream Input(WasmEdge::u8path(Path.str().str()),
                      std::ios_base::binary);
  const std::vector<WasmEdge::Byte> Actual{
      std::istreambuf_iterator<char>(Input), std::istreambuf_iterator<char>()};
  EXPECT_EQ(Actual, std::vector<WasmEdge::Byte>(Bytes.begin(), Bytes.end()));
}

TEST(NativeWriterTest, CounterStopsAtMaximum) {
  uint64_t Count = 1;
  Writer Output(Count);
  ASSERT_TRUE(Output.writeZeros(std::numeric_limits<uint64_t>::max() - 2));
  ASSERT_TRUE(Output.writeByte(0));
  EXPECT_EQ(Count, std::numeric_limits<uint64_t>::max());
  EXPECT_FALSE(Output.writeByte(0));
  EXPECT_FALSE(Output.writeZeros(1));
  EXPECT_EQ(Count, std::numeric_limits<uint64_t>::max());
  EXPECT_TRUE(Output.writeZeros(0));
  ASSERT_TRUE(Output.close());
  EXPECT_FALSE(Output.writeByte(0));
  EXPECT_FALSE(Output.writeZeros(1));
  EXPECT_EQ(Count, std::numeric_limits<uint64_t>::max());
}

TEST(NativeWriterTest, BufferCloseIsIdempotentAndRejectsWrites) {
  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  ASSERT_TRUE(Output.writeByte(0x7F));
  ASSERT_TRUE(Output.close());
  EXPECT_TRUE(Output.close());
  EXPECT_FALSE(Output.writeByte(0x80));
  EXPECT_EQ(Bytes, (std::vector<WasmEdge::Byte>{0x7F}));
}

#if WASMEDGE_OS_LINUX
TEST(NativeWriterTest, DescriptorRejectsWritesAfterClose) {
  EXPECT_EXIT(
      {
        llvm::SmallString<128> Path;
        int File = -1;
        if (llvm::sys::fs::createUniqueFile("wasmedge-writer-%%%%%%", File,
                                            Path)) {
          _exit(2);
        }
        llvm::sys::fs::remove(Path);
        Writer Output(File);
        if (!Output.close()) {
          _exit(3);
        }
        if (Output.writeByte(0xFF)) {
          _exit(4);
        }
        _exit(0);
      },
      testing::ExitedWithCode(0), "");
}

TEST(NativeWriterTest, CloseReportsBufferedWriteFailure) {
  EXPECT_EXIT(
      {
        const int File = ::open("/dev/full", O_WRONLY);
        if (File == -1) {
          _exit(2);
        }
        Writer Output(File);
        if (!Output.writeByte(0xFF)) {
          _exit(3);
        }
        if (Output.close()) {
          _exit(4);
        }
        if (!Output.close()) {
          _exit(5);
        }
        _exit(0);
      },
      testing::ExitedWithCode(0), "");
}

TEST(NativeWriterTest, ELFWriterClassifiesOutputFailureAsIO) {
  LinkGraph Graph(Target::X86_64, Endianness::Little);
  ASSERT_TRUE(Graph.beginInput("io.o"));
  ASSERT_TRUE(Graph.addSection(
      Section{".text", SectionKind::Text, 16, 1, 0, 0, {0xC3}}));
  ASSERT_TRUE(ELFWriter::layout(Graph));
  ASSERT_TRUE(applyRelocations(Graph));
  const int File = ::open("/dev/full", O_WRONLY);
  ASSERT_NE(File, -1);
  Writer Output(File);
  auto Result = ELFWriter::write(Graph, Output);
  ASSERT_FALSE(Result);
  EXPECT_NE(Result.error().Message.find("ELF output"), std::string::npos);
  EXPECT_EQ(Result.error().Kind, DiagnosticKind::IO);
}

TEST(NativeWriterTest, PEWriterClassifiesOutputFailureAsIO) {
  LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::COFF);
  ASSERT_TRUE(Graph.beginInput("io.obj"));
  ASSERT_TRUE(Graph.addSection(
      Section{".text", SectionKind::Text, 16, 1, 0, 0, {0xC3}}));
  ASSERT_TRUE(PEWriter::layout(Graph));
  ASSERT_TRUE(applyRelocations(Graph));
  const int File = ::open("/dev/full", O_WRONLY);
  ASSERT_NE(File, -1);
  Writer Output(File);
  auto Result = PEWriter::write(Graph, "io.dll", Output);
  ASSERT_FALSE(Result);
  EXPECT_NE(Result.error().Message.find("PE output"), std::string::npos);
  EXPECT_EQ(Result.error().Kind, DiagnosticKind::IO);
}

TEST(NativeWriterTest, BufferedWriteFailureDoesNotAbortOnDestruction) {
  EXPECT_EXIT(
      {
        const int File = ::open("/dev/full", O_WRONLY);
        if (File == -1) {
          _exit(2);
        }
        {
          Writer Output(File);
          if (!Output.writeByte(0xFF)) {
            _exit(3);
          }
        }
        _exit(0);
      },
      testing::ExitedWithCode(0), "");
}
#endif

#if !WASMEDGE_OS_WINDOWS
TEST(NativeWriterTest, PublishFailurePreservesDestination) {
  llvm::SmallString<128> UniqueRoot;
  ASSERT_FALSE(llvm::sys::fs::createUniqueDirectory("wasmedge-publish-failure",
                                                    UniqueRoot));
  const auto Root = WasmEdge::u8path(UniqueRoot.str().str());
  struct Cleanup {
    std::filesystem::path Root;
    ~Cleanup() {
      std::error_code Error;
      std::filesystem::remove_all(Root, Error);
    }
  } CleanupGuard{Root};
  const auto Destination = Root / "library.so";
  const auto Existing = Destination / "existing";
  const auto Temporary = Root / "library.so.tmp-test";
  ASSERT_TRUE(std::filesystem::create_directory(Destination));
  {
    std::ofstream File(Existing, std::ios_base::binary);
    File.put(1);
  }
  {
    std::ofstream File(Temporary, std::ios_base::binary);
    File.put(2);
  }

  EXPECT_FALSE(Internal::publishAtomically(Temporary, Destination));
  EXPECT_TRUE(std::filesystem::is_directory(Destination));
  EXPECT_TRUE(std::filesystem::is_regular_file(Existing));
  EXPECT_FALSE(std::filesystem::exists(Temporary));
  size_t Entries = 0;
  for (const auto &Entry : std::filesystem::directory_iterator(Root)) {
    static_cast<void>(Entry);
    ++Entries;
  }
  EXPECT_EQ(Entries, 1U);
}

TEST(MachOWriterTest, PublishesUnsignedWhenSigningFails) {
  llvm::SmallString<128> UniqueRoot;
  ASSERT_FALSE(
      llvm::sys::fs::createUniqueDirectory("wasmedge-macho-sign", UniqueRoot));
  const auto Root = WasmEdge::u8path(UniqueRoot.str().str());
  struct Cleanup {
    std::filesystem::path Root;
    ~Cleanup() {
      std::error_code Error;
      std::filesystem::remove_all(Root, Error);
    }
  } CleanupGuard{Root};
  const auto Log = Root / "order.log";
  auto MakeHelper = [&](std::string_view Name, std::string_view Action) {
    const auto Path = Root / Name;
    std::ofstream Script(Path);
    Script << "#!/bin/sh\n"
              "printf '%s\\n' \"$@\" >> \""
           << Log.string() << "\"\n"
           << Action << "\n";
    Script.close();
    EXPECT_TRUE(Script);
    EXPECT_EQ(::chmod(Path.c_str(), 0700), 0);
    return Path;
  };
  const auto Success = MakeHelper(
      "success helper", "for Image; do :; done; chmod 0753 \"$Image\"");
  const auto Signaled = MakeHelper("signal helper", "kill -TERM $$");
  const auto Failed = MakeHelper("failure helper", "exit 7");
  const auto Mutates = MakeHelper(
      "mutating helper", "for Image; do :; done; : > \"$Image\"; exit 7");
  const auto Rejects = MakeHelper("status helper", "exit 1");

  const auto Destination = Root / "library.dylib";
  const std::vector<WasmEdge::Byte> Existing{1, 2, 3};
  const std::vector<WasmEdge::Byte> Replacement{4, 5, 6};
  constexpr mode_t TemporaryMode = 04753;
  auto Write = [](const std::filesystem::path &Path,
                  const std::vector<WasmEdge::Byte> &Bytes) {
    std::ofstream File(Path, std::ios_base::binary);
    File.write(reinterpret_cast<const char *>(Bytes.data()),
               static_cast<std::streamsize>(Bytes.size()));
  };
  auto Read = [](const std::filesystem::path &Path) {
    std::ifstream File(Path, std::ios_base::binary);
    return std::vector<WasmEdge::Byte>(std::istreambuf_iterator<char>(File),
                                       std::istreambuf_iterator<char>());
  };
  Write(Destination, Existing);

  std::vector<std::string> Logs;
  ScopedLoggingCallback Capture(Logs);

  const std::array<std::filesystem::path, 5> Failures{
      Root / "missing", Signaled, Failed, Mutates, Rejects};
  const std::array<std::string, 5> Reasons{
      (Root / "missing").string() + ": ", Signaled.string() + ": ",
      Failed.string() + " exited with status 7",
      Mutates.string() + " exited with status 7",
      Rejects.string() + " exited with status 1"};
  for (size_t I = 0; I < Failures.size(); ++I) {
    const auto Temporary = Root / ("temporary-" + std::to_string(I));
    Write(Destination, Existing);
    Write(Temporary, Replacement);
    ASSERT_EQ(::chmod(Temporary.c_str(), TemporaryMode), 0);
    std::filesystem::remove(Log);
    Logs.clear();
    EXPECT_FALSE(
        Internal::publishMachO(Temporary, Destination, Failures[I], false));
    EXPECT_EQ(Read(Destination), Existing);
    EXPECT_FALSE(std::filesystem::exists(Temporary));
    EXPECT_EQ(Logs.size(), 1U);
    if (Logs.size() == 1U) {
      EXPECT_EQ(Logs[0], "AOT output: Mach-O signing failed");
    }

    Write(Temporary, Replacement);
    ASSERT_EQ(::chmod(Temporary.c_str(), TemporaryMode), 0);
    std::filesystem::remove(Log);
    Logs.clear();
    EXPECT_TRUE(
        Internal::publishMachO(Temporary, Destination, Failures[I], true));
    EXPECT_EQ(Read(Destination), Replacement);
    struct stat DestinationStat{};
    ASSERT_EQ(::stat(Destination.c_str(), &DestinationStat), 0);
    EXPECT_EQ(DestinationStat.st_mode & 07777, TemporaryMode);
    EXPECT_FALSE(std::filesystem::exists(Temporary));
    size_t TemporaryEntries = 0;
    for (const auto &Entry : std::filesystem::directory_iterator(Root)) {
      if (const auto Name = Entry.path().filename().string();
          Name.find("temporary-") == 0 || Name.find(".wasmedge-") == 0) {
        ++TemporaryEntries;
      }
    }
    EXPECT_EQ(TemporaryEntries, 0U);
    EXPECT_EQ(Logs.size(), 1U);
    if (Logs.size() == 1U) {
      const std::string Prefix = "AOT output: Mach-O signing failed (";
      const std::string Suffix = "); publishing unsigned output";
      EXPECT_EQ(Logs[0].rfind(Prefix + Reasons[I], 0), 0U) << Logs[0];
      EXPECT_TRUE(Logs[0].size() > Suffix.size() &&
                  Logs[0].compare(Logs[0].size() - Suffix.size(), Suffix.size(),
                                  Suffix) == 0)
          << Logs[0];
    }
    std::string LogValue;
    if (std::filesystem::exists(Log)) {
      const auto LogBytes = Read(Log);
      LogValue.assign(LogBytes.begin(), LogBytes.end());
    }
    const auto ExpectedPrefix = "--sign\n-\n--identifier\nlibwasmedge-aot\n" +
                                (Root / ".wasmedge-").string();
    if (I == 0) {
      EXPECT_TRUE(LogValue.empty());
    } else {
      EXPECT_EQ(LogValue.find(ExpectedPrefix), 0U);
      ASSERT_FALSE(LogValue.empty());
      EXPECT_EQ(LogValue.back(), '\n');
    }
  }

  {
    const auto InPlace = Root / "temporary-in-place";
    Write(Destination, Existing);
    Write(InPlace, Replacement);
    ASSERT_EQ(::chmod(InPlace.c_str(), TemporaryMode), 0);
    std::filesystem::remove(Log);
    Logs.clear();
    EXPECT_TRUE(Internal::publishMachO(InPlace, Destination, Success, false));
    EXPECT_EQ(Read(Destination), Replacement);
    struct stat InPlaceStat{};
    ASSERT_EQ(::stat(Destination.c_str(), &InPlaceStat), 0);
    EXPECT_EQ(InPlaceStat.st_mode & 07777, TemporaryMode);
    EXPECT_FALSE(std::filesystem::exists(InPlace));
    EXPECT_TRUE(Logs.empty());
    const auto InPlaceLog = Read(Log);
    EXPECT_EQ(std::string(InPlaceLog.begin(), InPlaceLog.end()),
              "--sign\n-\n--identifier\nlibwasmedge-aot\n" + InPlace.string() +
                  "\n");
  }

  const auto Temporary = Root / "temporary-success";
  Write(Destination, Existing);
  Write(Temporary, Replacement);
  ASSERT_EQ(::chmod(Temporary.c_str(), TemporaryMode), 0);
  std::filesystem::remove(Log);
  Logs.clear();
  EXPECT_TRUE(Internal::publishMachO(Temporary, Destination, Success, true));
  EXPECT_EQ(Read(Destination), Replacement);
  struct stat DestinationStat{};
  ASSERT_EQ(::stat(Destination.c_str(), &DestinationStat), 0);
  EXPECT_EQ(DestinationStat.st_mode & 07777, TemporaryMode);
  EXPECT_FALSE(std::filesystem::exists(Temporary));
  size_t TemporaryEntries = 0;
  for (const auto &Entry : std::filesystem::directory_iterator(Root)) {
    if (const auto Name = Entry.path().filename().string();
        Name.find("temporary-") == 0 || Name.find(".wasmedge-") == 0) {
      ++TemporaryEntries;
    }
  }
  EXPECT_EQ(TemporaryEntries, 0U);
  EXPECT_TRUE(Logs.empty());
  const auto LogBytes = Read(Log);
  const std::string LogValue(LogBytes.begin(), LogBytes.end());
  EXPECT_EQ(LogValue.find("--sign\n-\n--identifier\nlibwasmedge-aot\n" +
                          (Root / ".wasmedge-").string()),
            0U);
  ASSERT_FALSE(LogValue.empty());
  EXPECT_EQ(LogValue.back(), '\n');
}

TEST(MachOWriterTest, PublicationFailureCleansSigningTemporaries) {
  llvm::SmallString<128> UniqueRoot;
  ASSERT_FALSE(llvm::sys::fs::createUniqueDirectory(
      "wasmedge-macho-publish-failure", UniqueRoot));
  const auto Root = WasmEdge::u8path(UniqueRoot.str().str());
  struct Cleanup {
    std::filesystem::path Root;
    ~Cleanup() {
      std::error_code Error;
      std::filesystem::remove_all(Root, Error);
    }
  } CleanupGuard{Root};
  const auto Success = Root / "success helper";
  {
    std::ofstream Script(Success);
    Script << "#!/bin/sh\nexit 0\n";
    Script.close();
    ASSERT_TRUE(Script);
  }
  ASSERT_EQ(::chmod(Success.c_str(), 0700), 0);
  const auto Destination = Root / "library.dylib";
  ASSERT_TRUE(std::filesystem::create_directory(Destination));
  const auto Sentinel = Destination / "sentinel";
  {
    std::ofstream File(Sentinel);
    File << "existing";
  }
  const std::array<std::filesystem::path, 2> Signers{Root / "missing", Success};
  for (size_t I = 0; I < Signers.size() * 2; ++I) {
    const auto Temporary = Root / ("temporary-" + std::to_string(I));
    {
      std::ofstream File(Temporary, std::ios_base::binary);
      File << "replacement";
    }
    EXPECT_FALSE(Internal::publishMachO(Temporary, Destination, Signers[I / 2],
                                        I % 2 == 0));
    EXPECT_TRUE(std::filesystem::is_directory(Destination));
    EXPECT_TRUE(std::filesystem::exists(Sentinel));
    EXPECT_FALSE(std::filesystem::exists(Temporary));
    size_t TemporaryEntries = 0;
    for (const auto &Entry : std::filesystem::directory_iterator(Root)) {
      if (const auto Name = Entry.path().filename().string();
          Name.find("temporary-") == 0 || Name.find(".wasmedge-") == 0) {
        ++TemporaryEntries;
      }
    }
    EXPECT_EQ(TemporaryEntries, 0U);
  }
}
#endif

constexpr std::array<WasmEdge::Byte, 8> UniversalEmptyWasm{
    0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00};

LinkGraph makeUniversalGraph(ObjectFormat Format, uint64_t Base) {
  LinkGraph Graph(Target::X86_64, Endianness::Little, Format);
  EXPECT_TRUE(Graph.beginInput("universal.o"));
  EXPECT_TRUE(Graph.setImageBase(Base));
  auto Text = Graph.addSection(
      Section{".text", SectionKind::Text, 1, 1, Base + 0x100, 0, {0}});
  auto Data = Graph.addSection(
      Section{".data", SectionKind::Data, 1, 2, Base + 0x200, 0, {0, 0}});
  EXPECT_TRUE(Text && Data);
  EXPECT_TRUE(Graph.addSymbol(Symbol{"version", *Data, 0, 1, true}));
  EXPECT_TRUE(Graph.addSymbol(Symbol{"intrinsics", *Data, 1, 1, true}));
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

TEST(UniversalWasmWriterTest, RejectsMultipleEHFrameSections) {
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

TEST(UniversalWasmWriterTest, RejectsInvalidGraphs) {
  if (getNativeTarget() != Target::X86_64) {
    GTEST_SKIP() << "X86_64 is not the native target";
  }
  const auto AddCode = [](LinkGraph &Graph) {
    EXPECT_TRUE(Graph.addSymbol(Symbol{"f0", 0, 0, 1, true}));
  };
  const auto AddPData = [](LinkGraph &Graph, uint64_t Address, uint32_t Begin) {
    std::vector<WasmEdge::Byte> Entry(12);
    writeInteger(Entry, 0, Begin, 4, Endianness::Little);
    writeInteger(Entry, 4, Begin + 0x10, 4, Endianness::Little);
    writeInteger(Entry, 8, 0x2000, 4, Endianness::Little);
    EXPECT_TRUE(
        Graph.addSection(Section{".pdata", SectionKind::Unwind, 4, 12, Address,
                                 0, std::move(Entry), SectionPurpose::PData}));
  };
  const auto AddPDataTargets = [](LinkGraph &Graph) {
    EXPECT_TRUE(Graph.addSection(Section{".text$x", SectionKind::Text, 4, 0x20,
                                         PEImageBase + 0x1000, 0,
                                         std::vector<WasmEdge::Byte>(0x20)}));
    EXPECT_TRUE(Graph.addSection(Section{".xdata",
                                         SectionKind::Unwind,
                                         4,
                                         4,
                                         PEImageBase + 0x2000,
                                         0,
                                         {1, 0, 0, 0},
                                         SectionPurpose::XData}));
  };
  const auto AddRebase = [](LinkGraph &Graph) {
    auto Pointer = Graph.addSection(Section{
        ".ptr", SectionKind::Data, 8, 8, Graph.getSections()[1].Address + 0x100,
        0, std::vector<WasmEdge::Byte>(8)});
    ASSERT_TRUE(Pointer);
    EXPECT_TRUE(
        Graph.addRebase(Rebase{*Pointer, 0, 0, 0, 8, Graph.getFormat()}));
  };
  struct Case {
    ObjectFormat Format;
    uint64_t Base;
    std::function<void(LinkGraph &)> Prepare;
    std::string_view Message;
  };
  const std::vector<Case> Cases{
      {ObjectFormat::ELF, 0,
       [&](LinkGraph &Graph) {
         AddCode(Graph);
         EXPECT_TRUE(
             Graph.addSymbol(Symbol{"alias", 1, 1, 1, true, "version"}));
       },
       "universal writer: duplicate version symbol"},
      {ObjectFormat::ELF, 0,
       [&](LinkGraph &Graph) {
         AddCode(Graph);
         EXPECT_TRUE(
             Graph.addSymbol(Symbol{"alias", 1, 0, 1, true, "intrinsics"}));
       },
       "universal writer: duplicate intrinsics symbol"},
      {ObjectFormat::ELF, 0,
       [&](LinkGraph &Graph) {
         AddCode(Graph);
         EXPECT_TRUE(
             Graph.addSymbol(Symbol{"f18446744073709551615", 0, 0, 1, true}));
       },
       "universal writer: code index out of range"},
      {ObjectFormat::ELF, 0,
       [&](LinkGraph &Graph) {
         AddCode(Graph);
         EXPECT_TRUE(
             Graph.addSymbol(Symbol{"t18446744073709551615", 1, 0, 1, true}));
       },
       "universal writer: type index out of range"},
      {ObjectFormat::ELF, 0,
       [&](LinkGraph &Graph) {
         AddCode(Graph);
         EXPECT_TRUE(Graph.addSection(
             Section{".data.next", SectionKind::Data, 1, 2, 0x201, 0, {0, 0}}));
       },
       "universal writer: section overlaps the previous output section"},
      {ObjectFormat::ELF, 0,
       [&](LinkGraph &Graph) {
         AddCode(Graph);
         AddPData(Graph, 0x300, 0x100);
       },
       "universal writer: PE runtime function table outside a COFF object"},
      {ObjectFormat::COFF, PEImageBase,
       [&](LinkGraph &Graph) {
         AddCode(Graph);
         AddPDataTargets(Graph);
         AddPData(Graph, PEImageBase + 0x1000, 0x1000);
       },
       "universal writer: PE runtime function table overlaps an output "
       "section"},
      {ObjectFormat::COFF, PEImageBase,
       [&](LinkGraph &Graph) {
         AddCode(Graph);
         AddPDataTargets(Graph);
         AddPData(Graph, PEImageBase + 0x3000, 0x1000);
         AddPData(Graph, PEImageBase + 0x3000, 0x1010);
       },
       "universal writer: PE runtime function table exceeds its reservation"},
      {ObjectFormat::COFF, PEImageBase,
       [&](LinkGraph &Graph) {
         AddCode(Graph);
         auto Low = Graph.addSection(
             Section{".rdata", SectionKind::ReadOnly, 1, 1, 0x300, 0, {0}});
         ASSERT_TRUE(Low);
         EXPECT_TRUE(Graph.addSymbol(Symbol{"low", *Low, 0, 1, false}));
       },
       "universal writer: symbol address precedes the image base"},
      {ObjectFormat::COFF, PEImageBase,
       [&](LinkGraph &Graph) {
         AddCode(Graph);
         AddRebase(Graph);
       },
       "universal writer: rebase unsupported width=8 format=COFF"},
      {ObjectFormat::MachO, 0,
       [&](LinkGraph &Graph) {
         AddCode(Graph);
         AddRebase(Graph);
       },
       "universal writer: rebase unsupported width=8 format=MachO"},
  };
  for (size_t I = 0; I < Cases.size(); ++I) {
    SCOPED_TRACE(I);
    const auto &Test = Cases[I];
    auto Graph = makeUniversalGraph(Test.Format, Test.Base);
    Test.Prepare(Graph);
    ASSERT_TRUE(applyRelocations(Graph));
    std::vector<WasmEdge::Byte> Bytes;
    Writer Output(Bytes);
    auto Result = UniversalWasmWriter::write(Graph, UniversalEmptyWasm, Output);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message, Test.Message);
    EXPECT_TRUE(Bytes.empty());
  }

  auto Oversized = makeUniversalGraph(ObjectFormat::ELF, 0);
  AddCode(Oversized);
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

TEST(UniversalWasmWriterTest, RejectsIncompleteSemanticTables) {
  if (getNativeTarget() != Target::X86_64) {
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
    for (const auto Name : Names) {
      ASSERT_TRUE(Graph.addSymbol(Symbol{std::string(Name), 0, 0, 1, true}));
    }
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
    auto Result = UniversalWasmWriter::buildTables(Invalid);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error().Message,
              "universal writer: " + std::string(Message));
  }
}

TEST(UniversalWasmWriterTest, KeepsEmptyCOFFPDataAndSkipsCompactUnwind) {
  if (getNativeTarget() != Target::X86_64) {
    GTEST_SKIP() << "X86_64 is not the native target";
  }
  auto Graph = makeUniversalGraph(ObjectFormat::COFF, PEImageBase);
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

TEST(UniversalWasmWriterTest, WritesCodeTableStartingAfterZero) {
  if (getNativeTarget() != Target::X86_64) {
    GTEST_SKIP() << "X86_64 is not the native target";
  }
  auto Graph = makeUniversalGraph(ObjectFormat::ELF, 0);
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
  if (getNativeTarget() != Target::X86_64) {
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
