// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "linker/pe_writer.h"

#include "common/fmt.h"
#include "linker/byte_io.h"
#include "linker/layout.h"

#include <llvm/BinaryFormat/COFF.h>
#include <llvm/Object/COFF.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace LLVM {
namespace Linker {

namespace {

using Internal::checkedAdd;
using Internal::checkedAlign;
using Internal::fitsSizeT;
using Internal::getInteger;
using Internal::putInteger;

// Image, optional-header, section, export, exception, and base-relocation
// layouts follow the Microsoft PE/COFF specification for PE32+ images.
constexpr size_t MaximumExportCount = UINT16_MAX + size_t{1};
constexpr uint32_t SectionAlignment = 4096;
constexpr uint32_t FileAlignment = 512;
constexpr uint64_t MaximumInputAlignment = 65536;
constexpr uint64_t MaximumImageSize = UINT64_C(0x80000000);
constexpr uint32_t PEOffset = 0x80;
constexpr uint32_t DOSPageSize = 512;
constexpr uint32_t DOSParagraphSize = 16;
// The DOS program prints "This program cannot be run in DOS mode." and exits
// with status 1, like the stub that lld and link.exe write.
constexpr std::array<Byte, 56> DOSProgram{
    {0x0E, 0x1F, 0xBA, 0x0E, 0x00, 0xB4, 0x09, 0xCD, 0x21, 0xB8, 0x01, 0x4C,
     0xCD, 0x21, 'T',  'h',  'i',  's',  ' ',  'p',  'r',  'o',  'g',  'r',
     'a',  'm',  ' ',  'c',  'a',  'n',  'n',  'o',  't',  ' ',  'b',  'e',
     ' ',  'r',  'u',  'n',  ' ',  'i',  'n',  ' ',  'D',  'O',  'S',  ' ',
     'm',  'o',  'd',  'e',  '.',  '$',  0x00, 0x00}};
static_assert(sizeof(llvm::object::dos_header) + DOSProgram.size() <= PEOffset);
constexpr uint32_t DataDirectoryCount = 16;
constexpr uint32_t DataDirectoriesSize =
    DataDirectoryCount * sizeof(llvm::object::data_directory);
constexpr uint32_t OptionalHeaderSize =
    sizeof(llvm::object::pe32plus_header) + DataDirectoriesSize;
constexpr uint32_t SectionHeaderSize = llvm::COFF::SectionSize;
constexpr uint32_t FixedHeaderSize = PEOffset + sizeof(llvm::COFF::PEMagic) +
                                     llvm::COFF::Header16Size +
                                     OptionalHeaderSize;
constexpr uint16_t OperatingSystemMajorVersion = 6;
constexpr uint16_t SubsystemMajorVersion = 6;
constexpr uint64_t StackReserveSize = UINT64_C(0x100000);
constexpr uint64_t StackCommitSize = UINT64_C(0x1000);
constexpr uint64_t HeapReserveSize = UINT64_C(0x100000);
constexpr uint64_t HeapCommitSize = UINT64_C(0x1000);
constexpr uint64_t ExportDirectorySize =
    sizeof(llvm::object::export_directory_table_entry);
constexpr uint64_t ExportAddressSize = 4;
constexpr uint64_t ExportNamePointerSize = 4;
constexpr uint64_t ExportOrdinalSize = 2;
constexpr uint64_t ExportTableAlignment = 4;
constexpr uint32_t BaseRelocationPageMask = 0xFFF;
constexpr uint8_t BaseRelocationTypeShift = 12;
constexpr uint64_t BaseRelocationBlockHeaderSize =
    sizeof(llvm::object::coff_base_reloc_block_header);
constexpr uint64_t BaseRelocationEntrySize =
    sizeof(llvm::object::coff_base_reloc_block_entry);
constexpr size_t X86RuntimeFunctionSize = 12;
constexpr size_t AArch64RuntimeFunctionSize = 8;
constexpr uint32_t AArch64UnwindFlagMask = 0x3;
constexpr uint32_t AArch64UnwindFlagXData = 0x0;
constexpr uint32_t AArch64UnwindFlagParentLink = 0x3;
constexpr uint8_t AArch64PackedFunctionLengthShift = 2;
constexpr uint32_t AArch64PackedFunctionLengthMask = 0x7FF;
constexpr uint32_t AArch64XDataFunctionLengthMask = 0x3FFFF;
constexpr uint32_t AArch64XDataHeaderSize = 4;
constexpr uint32_t AArch64InstructionSize = 4;

// .rdata comes last so that the export table can extend it, and it holds the
// unwind data as lld does.
enum class OutputGroup : uint8_t { Text, Data, BSS, PData, ReadOnly };

size_t getRuntimeFunctionSize(Target Architecture) noexcept {
  return Architecture == Target::X86_64 ? X86RuntimeFunctionSize
                                        : AArch64RuntimeFunctionSize;
}

uint32_t get32(Span<const Byte> Bytes, size_t Offset) noexcept {
  return static_cast<uint32_t>(getInteger(Bytes, Offset, 4));
}

OutputGroup getOutputGroup(const Section &Value) noexcept {
  if (Value.Purpose == SectionPurpose::PData) {
    return OutputGroup::PData;
  }
  switch (Value.Kind) {
  case SectionKind::Text:
    return OutputGroup::Text;
  case SectionKind::Data:
    return OutputGroup::Data;
  case SectionKind::BSS:
    return OutputGroup::BSS;
  case SectionKind::ReadOnly:
  case SectionKind::Unwind:
    break;
  }
  return OutputGroup::ReadOnly;
}

std::string_view getGroupName(OutputGroup Group) noexcept {
  switch (Group) {
  case OutputGroup::Text:
    return ".text";
  case OutputGroup::ReadOnly:
    return ".rdata";
  case OutputGroup::Data:
    return ".data";
  case OutputGroup::BSS:
    return ".bss";
  case OutputGroup::PData:
    return ".pdata";
  }
  return {};
}

constexpr uint32_t ReadOnlyCharacteristics =
    llvm::COFF::IMAGE_SCN_CNT_INITIALIZED_DATA | llvm::COFF::IMAGE_SCN_MEM_READ;

uint32_t getCharacteristics(OutputGroup Group) noexcept {
  switch (Group) {
  case OutputGroup::Text:
    return llvm::COFF::IMAGE_SCN_CNT_CODE | llvm::COFF::IMAGE_SCN_MEM_EXECUTE |
           llvm::COFF::IMAGE_SCN_MEM_READ;
  case OutputGroup::Data:
    return llvm::COFF::IMAGE_SCN_CNT_INITIALIZED_DATA |
           llvm::COFF::IMAGE_SCN_MEM_READ | llvm::COFF::IMAGE_SCN_MEM_WRITE;
  case OutputGroup::BSS:
    return llvm::COFF::IMAGE_SCN_CNT_UNINITIALIZED_DATA |
           llvm::COFF::IMAGE_SCN_MEM_READ | llvm::COFF::IMAGE_SCN_MEM_WRITE;
  case OutputGroup::ReadOnly:
  case OutputGroup::PData:
    break;
  }
  return ReadOnlyCharacteristics;
}

struct OutputChunk {
  uint32_t Offset;
  Span<const Byte> Bytes;
};

// Input bytes stay in the link graph and the section keeps views of them.
// Only generated content, such as .pdata, .edata, and .reloc, is owned.
struct OutputSection {
  std::string Name;
  uint32_t RVA = 0;
  uint32_t VirtualSize = 0;
  uint32_t FileOffset = 0;
  uint32_t FileSize = 0;
  uint32_t Characteristics = 0;
  uint32_t ContentSize = 0;
  std::vector<OutputChunk> Chunks;
  uint32_t OwnedOffset = 0;
  std::vector<Byte> Owned;
};

std::optional<Internal::SectionOwner>
findRVAOwner(const Internal::SectionIndex &Sections, uint64_t RuntimeImageBase,
             uint32_t RVA) noexcept {
  uint64_t Address = 0;
  if (!Internal::checkedAdd(RuntimeImageBase, RVA, Address)) {
    return std::nullopt;
  }
  return Sections.findOwner(Address);
}

bool rangeFits(const Section &Value, uint64_t At, uint64_t Size) noexcept {
  return At <= Value.Content.size() && Size <= Value.Content.size() - At;
}

enum class UnwindStatus : uint8_t { Valid, Malformed, Handler, Chained };

struct AArch64Unwind {
  UnwindStatus Status;
  uint32_t FunctionLength = 0;
};

AArch64Unwind decodeAArch64Unwind(const Section &Value, uint64_t At) noexcept {
  constexpr uint32_t VersionShift = 18;
  constexpr uint32_t VersionMask = 0x3;
  constexpr uint32_t ExceptionDataBit = UINT32_C(1) << 20;
  constexpr uint32_t SingleEpilogBit = UINT32_C(1) << 21;
  constexpr uint32_t EpilogCountShift = 22;
  constexpr uint32_t EpilogCountMask = 0x1F;
  constexpr uint32_t CodeWordsShift = 27;
  constexpr uint32_t ExtendedEpilogCountMask = 0xFFFF;
  constexpr uint32_t ExtendedCodeWordsShift = 16;
  constexpr uint32_t ExtendedCodeWordsMask = 0xFF;
  constexpr uint32_t ExtendedUnusedMask = UINT32_C(0xFF) << 24;
  constexpr uint32_t EpilogStartOffsetMask = 0x3FFFF;
  constexpr uint32_t EpilogReservedMask = UINT32_C(0xF) << 18;
  constexpr uint32_t EpilogStartIndexShift = 22;
  constexpr uint64_t WordSize = 4;
  constexpr AArch64Unwind Malformed{UnwindStatus::Malformed};
  if (!rangeFits(Value, At, AArch64XDataHeaderSize)) {
    return Malformed;
  }
  const auto Header = get32(Value.Content, static_cast<size_t>(At));
  if (((Header >> VersionShift) & VersionMask) != 0) {
    return Malformed;
  }
  if ((Header & ExceptionDataBit) != 0) {
    return {UnwindStatus::Handler};
  }
  uint64_t EpilogCount = (Header >> EpilogCountShift) & EpilogCountMask;
  uint64_t CodeWords = Header >> CodeWordsShift;
  uint64_t Size = AArch64XDataHeaderSize;
  if (EpilogCount == 0 && CodeWords == 0) {
    if (!rangeFits(Value, At, Size + WordSize)) {
      return Malformed;
    }
    const auto Extended = get32(Value.Content, static_cast<size_t>(At + Size));
    if ((Extended & ExtendedUnusedMask) != 0) {
      return Malformed;
    }
    EpilogCount = Extended & ExtendedEpilogCountMask;
    CodeWords = (Extended >> ExtendedCodeWordsShift) & ExtendedCodeWordsMask;
    Size += WordSize;
  }
  const uint32_t FunctionLength = Header & AArch64XDataFunctionLengthMask;
  const uint64_t CodeBytes = CodeWords * WordSize;
  if (CodeWords == 0) {
    return Malformed;
  }
  const uint64_t Epilogs = At + Size;
  if ((Header & SingleEpilogBit) != 0) {
    if (EpilogCount >= CodeBytes) {
      return Malformed;
    }
  } else {
    if (!rangeFits(Value, At, Size + EpilogCount * WordSize)) {
      return Malformed;
    }
    std::optional<uint32_t> PreviousStart;
    for (uint64_t I = 0; I < EpilogCount; ++I) {
      const auto Scope =
          get32(Value.Content, static_cast<size_t>(Epilogs + I * WordSize));
      const uint32_t Start = Scope & EpilogStartOffsetMask;
      if (Start >= FunctionLength || (Scope & EpilogReservedMask) != 0 ||
          (PreviousStart && Start <= *PreviousStart) ||
          (Scope >> EpilogStartIndexShift) >= CodeBytes) {
        return Malformed;
      }
      PreviousStart = Start;
    }
    Size += EpilogCount * WordSize;
  }
  Size += CodeBytes;
  if (!rangeFits(Value, At, Size)) {
    return Malformed;
  }
  return {UnwindStatus::Valid, FunctionLength};
}

UnwindStatus decodeX86Unwind(const Section &Value, uint64_t At) noexcept {
  constexpr uint64_t UnwindInfoHeaderSize = 4;
  constexpr uint64_t UnwindCodeSize = 2;
  constexpr uint8_t VersionMask = 0x07;
  constexpr uint8_t FlagsShift = 3;
  constexpr uint8_t ExceptionHandler = 0x1;
  constexpr uint8_t TerminationHandler = 0x2;
  constexpr uint8_t ChainedInfo = 0x4;
  constexpr size_t CodeCountOffset = 2;
  if (!rangeFits(Value, At, UnwindInfoHeaderSize)) {
    return UnwindStatus::Malformed;
  }
  const auto Header = static_cast<size_t>(At);
  const uint8_t Version = Value.Content[Header] & VersionMask;
  const uint8_t Flags = Value.Content[Header] >> FlagsShift;
  if (Version != 1 && Version != 2) {
    return UnwindStatus::Malformed;
  }
  if (Flags == ChainedInfo) {
    return UnwindStatus::Chained;
  }
  if (Flags != 0) {
    return (Flags & ~(ExceptionHandler | TerminationHandler)) == 0
               ? UnwindStatus::Handler
               : UnwindStatus::Malformed;
  }
  const uint64_t Codes =
      (uint64_t{Value.Content[Header + CodeCountOffset]} + 1) & ~1ULL;
  return rangeFits(Value, At, UnwindInfoHeaderSize + Codes * UnwindCodeSize)
             ? UnwindStatus::Valid
             : UnwindStatus::Malformed;
}

Unexpected<Diagnostic>
makeUnsupportedUnwind(std::string Message,
                      const Internal::SectionOwner &Owner) {
  return makeSectionError(std::move(Message), *Owner.Value, Owner.Id,
                          Owner.Offset, DiagnosticKind::Unsupported);
}

} // namespace

LinkExpect<std::vector<Byte>>
normalizePERuntimeFunctions(const LinkGraph &Graph, uint64_t RuntimeImageBase) {
  const size_t EntrySize = getRuntimeFunctionSize(Graph.getTarget());
  std::vector<SectionId> PDataSections;
  for (SectionId I = 0; I < Graph.getSections().size(); ++I) {
    const auto &Value = Graph.getSections()[I];
    if (Value.Purpose != SectionPurpose::PData) {
      continue;
    }
    if (Value.VirtualSize % EntrySize != 0) {
      return makeSectionError(
          "invalid PE runtime function table size", Value, I,
          Value.VirtualSize - Value.VirtualSize % EntrySize);
    }
    if (Value.Content.size() != Value.VirtualSize) {
      return makeSectionError("PE runtime function table content size mismatch",
                              Value, I, Value.Content.size());
    }
    PDataSections.push_back(I);
  }
  auto IsPData = [&Graph](SectionId Id) {
    return Id < Graph.getSections().size() &&
           Graph.getSections()[Id].Purpose == SectionPurpose::PData;
  };
  const Internal::SectionIndex Code(Graph, [](const Section &Value) {
    return Value.Kind == SectionKind::Text;
  });
  const Internal::SectionIndex XData(Graph, [](const Section &Value) {
    return Value.Purpose == SectionPurpose::XData;
  });
  for (const auto &Symbol : Graph.getSymbols()) {
    if (IsPData(Symbol.Section) && (Symbol.Exported || Symbol.Size != 0)) {
      return makeSectionError("symbol references PE runtime function table",
                              Graph.getSections()[Symbol.Section],
                              Symbol.Section, Symbol.Offset);
    }
  }
  for (const auto &Relocation : Graph.getRelocations()) {
    if (IsPData(Graph.getSymbols()[Relocation.Symbol].Section)) {
      const auto &TargetSection =
          Graph.getSections()[Graph.getSymbols()[Relocation.Symbol].Section];
      Diagnostic Diag(fmt::format(
          "relocation targets PE runtime function target section '{}'"sv,
          TargetSection.Name));
      Diag.Section = Relocation.Section;
      Diag.Offset = Relocation.Offset;
      Diag.RelocationType = Relocation.Type;
      Diag.SectionName = Graph.getSections()[Relocation.Section].Name;
      return makeDiagnosticError(std::move(Diag));
    }
  }
  struct Entry {
    uint32_t Begin;
    uint32_t End;
    SectionId Section;
    size_t Offset;
  };
  std::vector<Entry> Entries;
  for (const SectionId Id : PDataSections) {
    const auto &Section = Graph.getSections()[Id];
    for (size_t Offset = 0; Offset < Section.Content.size();
         Offset += EntrySize) {
      const Span<const Byte> Bytes(Section.Content.data() + Offset, EntrySize);
      const uint32_t Begin = get32(Bytes, 0);
      uint32_t End = Begin;
      const auto Owner = findRVAOwner(Code, RuntimeImageBase, Begin);
      if (!Owner) {
        return makeSectionError("PE runtime function start is outside code",
                                Section, Id, Offset);
      }
      const auto EndsInOwner = [&](uint32_t Value) {
        return Value > Begin &&
               Value - Begin <= Owner->Value->VirtualSize - Owner->Offset;
      };
      if (Graph.getTarget() == Target::X86_64) {
        constexpr uint32_t UnwindInfoAlignment = 4;
        End = get32(Bytes, 4);
        const uint32_t Unwind = get32(Bytes, 8);
        const auto Info = Unwind % UnwindInfoAlignment == 0
                              ? findRVAOwner(XData, RuntimeImageBase, Unwind)
                              : std::nullopt;
        const auto Status = Info ? decodeX86Unwind(*Info->Value, Info->Offset)
                                 : UnwindStatus::Malformed;
        if (Status == UnwindStatus::Handler) {
          return makeUnsupportedUnwind(
              "unsupported x86_64 PE exception handler", *Info);
        }
        if (Status == UnwindStatus::Chained) {
          return makeUnsupportedUnwind(
              "unsupported x86_64 PE chained unwind information", *Info);
        }
        if (!EndsInOwner(End) || Status != UnwindStatus::Valid) {
          return makeSectionError("invalid x86_64 PE runtime function entry",
                                  Section, Id, Offset);
        }
      } else {
        const uint32_t Unwind = get32(Bytes, 4);
        const uint32_t Flag = Unwind & AArch64UnwindFlagMask;
        uint32_t FunctionLength = 0;
        if (Flag == AArch64UnwindFlagXData) {
          const auto Info = findRVAOwner(XData, RuntimeImageBase, Unwind);
          const auto Record =
              Info ? decodeAArch64Unwind(*Info->Value, Info->Offset)
                   : AArch64Unwind{UnwindStatus::Malformed};
          if (Record.Status == UnwindStatus::Handler) {
            return makeUnsupportedUnwind(
                "unsupported AArch64 PE exception handler", *Info);
          }
          const uint32_t Length = Record.FunctionLength;
          if (Record.Status != UnwindStatus::Valid || Length == 0 ||
              Begin > UINT32_MAX - Length * AArch64InstructionSize) {
            return makeSectionError("invalid AArch64 PE unwind record", Section,
                                    Id, Offset);
          }
          FunctionLength = Length;
        } else {
          if (Flag == AArch64UnwindFlagParentLink) {
            return makeSectionError("unsupported AArch64 PE unwind parent link",
                                    Section, Id, Offset + 4,
                                    DiagnosticKind::Unsupported);
          }
          FunctionLength = (Unwind >> AArch64PackedFunctionLengthShift) &
                           AArch64PackedFunctionLengthMask;
          if (FunctionLength == 0 ||
              Begin > UINT32_MAX - FunctionLength * AArch64InstructionSize) {
            return makeSectionError("invalid packed AArch64 PE unwind length",
                                    Section, Id, Offset + 4);
          }
        }
        End = Begin + FunctionLength * AArch64InstructionSize;
        if (!EndsInOwner(End)) {
          return makeSectionError(
              "AArch64 PE runtime function ends outside code", Section, Id,
              Offset);
        }
      }
      Entries.push_back(Entry{Begin, End, Id, Offset});
    }
  }
  std::sort(Entries.begin(), Entries.end(),
            [](const auto &Left, const auto &Right) {
              return Left.Begin < Right.Begin;
            });
  for (size_t I = 1; I < Entries.size(); ++I) {
    if (Entries[I - 1].Begin == Entries[I].Begin ||
        Entries[I - 1].End > Entries[I].Begin) {
      return makeSectionError("duplicate or overlapping PE runtime functions",
                              Graph.getSections()[Entries[I].Section],
                              Entries[I].Section, Entries[I].Offset);
    }
  }
  std::vector<Byte> Content(Entries.size() * EntrySize);
  const Span<Byte> Target(Content.data(), Content.size());
  size_t Offset = 0;
  for (const auto &Entry : Entries) {
    const auto &Source = Graph.getSections()[Entry.Section].Content;
    const auto Begin =
        Source.begin() + static_cast<std::ptrdiff_t>(Entry.Offset);
    std::copy(Begin, Begin + static_cast<std::ptrdiff_t>(EntrySize),
              Target.subspan(Offset, EntrySize).begin());
    Offset += EntrySize;
  }
  return Content;
}

namespace {

// Layout and emission both reserve one section header per input group plus
// headers for a synthesized .rdata and .reloc.
bool getHeaderReservation(size_t GroupCount, uint64_t &HeaderBytes) noexcept {
  return checkedAdd(FixedHeaderSize,
                    (static_cast<uint64_t>(GroupCount) + 2) *
                        static_cast<uint64_t>(SectionHeaderSize),
                    HeaderBytes) &&
         checkedAlign(HeaderBytes, FileAlignment, HeaderBytes) &&
         HeaderBytes <= UINT32_MAX;
}

// Size a section whose RVA and file offset are set, and move RVA and
// FileOffset past it.
bool finishSection(OutputSection &Section, uint64_t ContentSize,
                   uint64_t VirtualSize, uint64_t &RVA, uint64_t &FileOffset) {
  uint64_t RawSize = 0;
  uint64_t NextRVA = 0;
  uint64_t NextFile = 0;
  if (!checkedAlign(ContentSize, FileAlignment, RawSize) ||
      !checkedAdd(Section.RVA, VirtualSize, NextRVA) ||
      !checkedAlign(NextRVA, SectionAlignment, NextRVA) ||
      !checkedAdd(Section.FileOffset, RawSize, NextFile) ||
      VirtualSize > MaximumImageSize || RawSize > UINT32_MAX ||
      NextRVA > MaximumImageSize || NextFile > UINT32_MAX) {
    return false;
  }
  Section.VirtualSize = static_cast<uint32_t>(VirtualSize);
  Section.FileSize = static_cast<uint32_t>(RawSize);
  Section.ContentSize = static_cast<uint32_t>(ContentSize);
  RVA = NextRVA;
  FileOffset = NextFile;
  return true;
}

bool appendSection(std::vector<OutputSection> &Sections, std::string Name,
                   uint64_t &RVA, uint64_t &FileOffset,
                   std::vector<Byte> Content, uint64_t VirtualSize,
                   uint32_t Characteristics) {
  if (RVA > MaximumImageSize || FileOffset > UINT32_MAX) {
    return false;
  }
  OutputSection Value;
  Value.Name = std::move(Name);
  Value.RVA = static_cast<uint32_t>(RVA);
  Value.FileOffset = static_cast<uint32_t>(FileOffset);
  Value.Characteristics = Characteristics;
  if (!finishSection(Value, Content.size(), VirtualSize, RVA, FileOffset)) {
    return false;
  }
  Value.Owned = std::move(Content);
  Sections.push_back(std::move(Value));
  return true;
}

LinkExpect<std::map<OutputGroup, OutputSection>>
mergeInputSections(const LinkGraph &Graph) {
  std::map<OutputGroup, OutputSection> Inputs;
  for (const auto &Input : Graph.getSections()) {
    const uint64_t InputRVA64 = Input.Address - PEImageBase;
    if (Input.Address < PEImageBase || InputRVA64 > UINT32_MAX ||
        Input.VirtualSize > UINT32_MAX) {
      return makeSectionError("PE input section placement is invalid", Input,
                              std::nullopt);
    }
    const auto Group = getOutputGroup(Input);
    auto [Found, Inserted] = Inputs.try_emplace(Group);
    auto &Section = Found->second;
    if (Inserted || InputRVA64 < Section.RVA) {
      Section.RVA = static_cast<uint32_t>(InputRVA64);
      Section.FileOffset = static_cast<uint32_t>(Input.FileOffset);
    }
  }
  for (const auto &Input : Graph.getSections()) {
    const auto Group = getOutputGroup(Input);
    const uint64_t InputRVA64 = Input.Address - PEImageBase;
    auto &Section = Inputs[Group];
    Section.Name = std::string(getGroupName(Group));
    const uint64_t Offset = InputRVA64 - Section.RVA;
    uint64_t End = 0;
    if (InputRVA64 < Section.RVA ||
        !checkedAdd(Offset, Input.VirtualSize, End) || End > UINT32_MAX ||
        !fitsSizeT(End)) {
      return makeSectionError("PE output section size overflows", Input,
                              std::nullopt);
    }
    Section.VirtualSize =
        std::max(Section.VirtualSize, static_cast<uint32_t>(End));
    if (Input.Kind != SectionKind::BSS) {
      Section.ContentSize =
          std::max(Section.ContentSize, static_cast<uint32_t>(End));
      if (!Input.Content.empty()) {
        Section.Chunks.push_back(OutputChunk{
            static_cast<uint32_t>(Offset),
            Span<const Byte>(Input.Content.data(), Input.Content.size())});
      }
    }
    Section.Characteristics = getCharacteristics(Group);
  }
  return Inputs;
}

struct ExportTable {
  uint32_t RVA;
  std::vector<Byte> Bytes;
};

LinkExpect<ExportTable> buildExportTable(const LinkGraph &Graph,
                                         std::string_view DLLName,
                                         uint64_t RVA) {
  using Directory = llvm::object::export_directory_table_entry;
  EXPECTED_TRY(auto Exports, getSortedUniqueExports(Graph));
  if (Exports.size() > MaximumExportCount) {
    return makeDiagnosticError("PE image has too many exports");
  }
  const uint64_t AddressTable = ExportDirectorySize;
  const uint64_t NameTable = AddressTable + Exports.size() * ExportAddressSize;
  const uint64_t OrdinalTable =
      NameTable + Exports.size() * ExportNamePointerSize;
  const uint64_t Strings = OrdinalTable + Exports.size() * ExportOrdinalSize;
  uint64_t Size = 0;
  uint64_t End = 0;
  if (!checkedAdd(Strings, DLLName.size(), Size) ||
      !checkedAdd(Size, 1, Size)) {
    return makeDiagnosticError("PE export table size overflows");
  }
  for (const auto *Symbol : Exports) {
    if (!checkedAdd(Size, Symbol->getExportedName().size(), Size) ||
        !checkedAdd(Size, 1, Size)) {
      return makeDiagnosticError("PE export table size overflows");
    }
  }
  if (!checkedAdd(RVA, Size, End) || End > MaximumImageSize ||
      !fitsSizeT(Size)) {
    return makeDiagnosticError("PE export table size overflows");
  }
  std::vector<Byte> Bytes(static_cast<size_t>(Size));
  const uint32_t ExportRVA = static_cast<uint32_t>(RVA);
  const Span<Byte> Data(Bytes.data(), Bytes.size());
  auto Cursor = static_cast<size_t>(Strings);
  putInteger(Bytes, offsetof(Directory, NameRVA), ExportRVA + Cursor, 4);
  putInteger(Bytes, offsetof(Directory, OrdinalBase), 1, 4);
  putInteger(Bytes, offsetof(Directory, AddressTableEntries), Exports.size(),
             4);
  putInteger(Bytes, offsetof(Directory, NumberOfNamePointers), Exports.size(),
             4);
  putInteger(Bytes, offsetof(Directory, ExportAddressTableRVA),
             ExportRVA + AddressTable, 4);
  putInteger(Bytes, offsetof(Directory, NamePointerRVA), ExportRVA + NameTable,
             4);
  putInteger(Bytes, offsetof(Directory, OrdinalTableRVA),
             ExportRVA + OrdinalTable, 4);
  std::copy(DLLName.begin(), DLLName.end(),
            Data.subspan(Cursor, DLLName.size()).begin());
  Cursor += DLLName.size() + 1;
  for (size_t I = 0; I < Exports.size(); ++I) {
    const auto &Symbol = *Exports[I];
    const uint64_t Address =
        Graph.getSections()[Symbol.Section].Address + Symbol.Offset;
    if (Address < PEImageBase || Address - PEImageBase > UINT32_MAX) {
      return makeDiagnosticError("PE export address is outside the image");
    }
    putInteger(Bytes, AddressTable + I * ExportAddressSize,
               Address - PEImageBase, ExportAddressSize);
    putInteger(Bytes, NameTable + I * ExportNamePointerSize, ExportRVA + Cursor,
               ExportNamePointerSize);
    putInteger(Bytes, OrdinalTable + I * ExportOrdinalSize, I,
               ExportOrdinalSize);
    const auto &Name = Symbol.getExportedName();
    std::copy(Name.begin(), Name.end(),
              Data.subspan(Cursor, Name.size()).begin());
    Cursor += Name.size() + 1;
  }
  return ExportTable{ExportRVA, std::move(Bytes)};
}

LinkExpect<std::vector<Byte>> buildBaseRelocations(const LinkGraph &Graph) {
  const uint32_t Required =
      Graph.getTarget() == Target::X86_64
          ? static_cast<uint32_t>(llvm::COFF::IMAGE_REL_AMD64_ADDR64)
          : static_cast<uint32_t>(llvm::COFF::IMAGE_REL_ARM64_ADDR64);
  std::map<uint32_t, std::vector<uint16_t>> Pages;
  for (const auto &Rebase : Graph.getRebases()) {
    if (Rebase.Format != ObjectFormat::COFF || Rebase.Type != Required ||
        Rebase.Width != 8 || Rebase.Section >= Graph.getSections().size() ||
        Rebase.Offset > Graph.getSections()[Rebase.Section].Content.size() ||
        8 > Graph.getSections()[Rebase.Section].Content.size() -
                Rebase.Offset) {
      return makeDiagnosticError("unsupported PE rebase");
    }
    const uint64_t Address =
        Graph.getSections()[Rebase.Section].Address + Rebase.Offset;
    if (Address < PEImageBase || Address - PEImageBase > UINT32_MAX) {
      return makeDiagnosticError("PE rebase is outside the image");
    }
    const uint32_t Slot = static_cast<uint32_t>(Address - PEImageBase);
    Pages[Slot & ~BaseRelocationPageMask].push_back(static_cast<uint16_t>(
        (llvm::COFF::IMAGE_REL_BASED_DIR64 << BaseRelocationTypeShift) |
        (Slot & BaseRelocationPageMask)));
  }
  std::vector<Byte> Result;
  for (auto &[Page, Entries] : Pages) {
    std::sort(Entries.begin(), Entries.end());
    if (Entries.size() % 2 != 0) {
      Entries.push_back(llvm::COFF::IMAGE_REL_BASED_ABSOLUTE
                        << BaseRelocationTypeShift);
    }
    const size_t Start = Result.size();
    const size_t BlockSize = BaseRelocationBlockHeaderSize +
                             Entries.size() * BaseRelocationEntrySize;
    Result.resize(Start + BlockSize);
    putInteger(
        Result,
        Start + offsetof(llvm::object::coff_base_reloc_block_header, PageRVA),
        Page, 4);
    putInteger(
        Result,
        Start + offsetof(llvm::object::coff_base_reloc_block_header, BlockSize),
        BlockSize, 4);
    for (size_t I = 0; I < Entries.size(); ++I) {
      putInteger(Result,
                 Start + BaseRelocationBlockHeaderSize +
                     I * BaseRelocationEntrySize,
                 Entries[I], BaseRelocationEntrySize);
    }
  }
  return Result;
}

void putDataDirectory(Span<Byte> Bytes, size_t Optional,
                      llvm::COFF::DataDirectoryIndex Index, uint32_t RVA,
                      uint32_t Size) {
  const size_t Entry = Optional + sizeof(llvm::object::pe32plus_header) +
                       Index * sizeof(llvm::object::data_directory);
  putInteger(Bytes,
             Entry +
                 offsetof(llvm::object::data_directory, RelativeVirtualAddress),
             RVA, 4);
  putInteger(Bytes, Entry + offsetof(llvm::object::data_directory, Size), Size,
             4);
}

bool isSupportedPEGraph(const LinkGraph &Graph) noexcept {
  return Graph.getFormat() == ObjectFormat::COFF &&
         Graph.getEndianness() == Endianness::Little &&
         (Graph.getTarget() == Target::X86_64 ||
          Graph.getTarget() == Target::AArch64);
}

} // namespace

LinkExpect<void> PEWriter::layout(LinkGraph &Graph) noexcept {
  try {
    if (!isSupportedPEGraph(Graph) || Graph.isRelocated()) {
      return makeDiagnosticError("PE layout requires an unrelocated COFF link "
                                 "graph for a supported target");
    }
    EXPECTED_TRY(Graph.validate());
    std::map<OutputGroup, std::vector<SectionId>> Groups;
    for (SectionId I = 0; I < Graph.getSections().size(); ++I) {
      Groups[getOutputGroup(Graph.getSections()[I])].push_back(I);
    }
    for (auto &Entry : Groups) {
      Entry.second = Internal::placeAnchoredSections(Graph, Entry.second);
    }
    uint64_t HeaderBytes = 0;
    if (!getHeaderReservation(Groups.size(), HeaderBytes)) {
      return makeDiagnosticError("PE headers exceed the image size limit");
    }
    uint64_t RVA = SectionAlignment;
    uint64_t FileOffset = HeaderBytes;
    std::vector<Internal::Placement> Placements(Graph.getSections().size());
    for (const auto &[Group, Members] : Groups) {
      uint64_t GroupOffset = 0;
      for (const SectionId Id : Members) {
        const auto &Input = Graph.getSections()[Id];
        if (Input.Alignment > MaximumInputAlignment) {
          return makeSectionError("PE section alignment exceeds 64 KiB", Input,
                                  Id);
        }
        uint64_t Aligned = 0;
        if (!checkedAdd(RVA, GroupOffset, Aligned) ||
            !checkedAlign(Aligned, Input.Alignment, Aligned)) {
          return makeSectionError("PE section exceeds the image size limit",
                                  Input, Id);
        }
        GroupOffset = Aligned - RVA;
        uint64_t Address = 0;
        uint64_t End = 0;
        if (!checkedAdd(PEImageBase, RVA, Address) ||
            !checkedAdd(Address, GroupOffset, Address) ||
            !checkedAdd(GroupOffset, Input.VirtualSize, End) ||
            End > MaximumImageSize) {
          return makeSectionError("PE section exceeds the image size limit",
                                  Input, Id);
        }
        Placements[Id] = {Address, Input.Kind == SectionKind::BSS
                                       ? 0
                                       : FileOffset + GroupOffset};
        GroupOffset = End;
      }
      if (!checkedAdd(RVA, GroupOffset, RVA) ||
          !checkedAlign(RVA, SectionAlignment, RVA) || RVA > MaximumImageSize) {
        return makeDiagnosticError(
            "PE section group exceeds the image size limit");
      }
      if (Group != OutputGroup::BSS) {
        uint64_t RawSize = 0;
        if (!checkedAlign(GroupOffset, FileAlignment, RawSize) ||
            !checkedAdd(FileOffset, RawSize, FileOffset) ||
            FileOffset > UINT32_MAX) {
          return makeDiagnosticError("PE file exceeds the image size limit");
        }
      }
    }
    EXPECTED_TRY(Internal::applyPlacements(Graph, Placements, PEImageBase));
    return {};
  } catch (...) {
    return makeDiagnosticError("PE layout failed");
  }
}

LinkExpect<void> PEWriter::write(const LinkGraph &Graph,
                                 std::string_view DLLName,
                                 Writer &Output) noexcept {
  try {
    if (!Graph.isRelocated() || !isSupportedPEGraph(Graph)) {
      return makeDiagnosticError(
          "PE writer requires a relocated COFF link graph "
          "for a supported target");
    }
    if (DLLName.empty() || DLLName.find('\0') != DLLName.npos) {
      return makeDiagnosticError("invalid PE DLL name");
    }
    EXPECTED_TRY(auto Inputs, mergeInputSections(Graph));
    if (auto PData = Inputs.find(OutputGroup::PData); PData != Inputs.end()) {
      auto &PDataSection = PData->second;
      EXPECTED_TRY(PDataSection.Owned, normalizePERuntimeFunctions(Graph));
      PDataSection.Chunks.clear();
      PDataSection.ContentSize =
          static_cast<uint32_t>(PDataSection.Owned.size());
      PDataSection.VirtualSize = PDataSection.ContentSize;
    }
    std::vector<OutputSection> Sections;
    uint64_t RVA = SectionAlignment;
    uint64_t HeaderSize = 0;
    if (!getHeaderReservation(Inputs.size(), HeaderSize)) {
      return makeDiagnosticError("PE headers exceed the image size limit");
    }
    uint64_t FileOffset = HeaderSize;
    for (auto &Entry : Inputs) {
      auto &Section = Entry.second;
      if (Section.VirtualSize == 0) {
        continue;
      }
      uint64_t Start = 0;
      if (!checkedAlign(RVA, SectionAlignment, Start)) {
        return makeDiagnosticError("PE image size overflows");
      }
      if (Section.RVA > Start) {
        const uint64_t Padding = Section.RVA - Start;
        const bool FileBacked = Section.ContentSize != 0;
        if (Padding > UINT32_MAX - Section.VirtualSize ||
            (FileBacked && Padding > UINT32_MAX - Section.ContentSize)) {
          return makeDiagnosticError("PE section alignment padding overflows");
        }
        const auto Shift = static_cast<uint32_t>(Padding);
        Section.RVA -= Shift;
        Section.VirtualSize += Shift;
        if (FileBacked) {
          Section.ContentSize += Shift;
          Section.OwnedOffset += Shift;
          for (auto &Chunk : Section.Chunks) {
            Chunk.Offset += Shift;
          }
        }
      }
      uint64_t RawSize = 0;
      uint64_t RawOffset = 0;
      if (!checkedAlign(Section.ContentSize, FileAlignment, RawSize) ||
          RawSize > UINT32_MAX ||
          !checkedAlign(FileOffset, FileAlignment, RawOffset) ||
          RawOffset > UINT32_MAX - RawSize) {
        return makeDiagnosticError("PE section raw size overflows");
      }
      // Raw data follows the previous section in the file, whatever virtual
      // gap the compaction above closed.
      Section.FileOffset = static_cast<uint32_t>(RawOffset);
      Section.FileSize = static_cast<uint32_t>(RawSize);
      Sections.push_back(std::move(Section));
      RVA = std::max<uint64_t>(RVA, Sections.back().RVA +
                                        Sections.back().VirtualSize);
      if (RawSize != 0) {
        FileOffset = RawOffset + RawSize;
      }
    }
    if (!checkedAlign(RVA, SectionAlignment, RVA) ||
        !checkedAlign(FileOffset, FileAlignment, FileOffset)) {
      return makeDiagnosticError("PE image size overflows");
    }

    const auto ReadOnlyName = getGroupName(OutputGroup::ReadOnly);
    OutputSection *ReadOnly = nullptr;
    if (!Sections.empty() && Sections.back().Name == ReadOnlyName &&
        Sections.back().FileSize != 0) {
      ReadOnly = &Sections.back();
    }
    uint64_t ExportOffset = 0;
    if (ReadOnly != nullptr &&
        !checkedAlign(ReadOnly->ContentSize, ExportTableAlignment,
                      ExportOffset)) {
      return makeDiagnosticError("PE .rdata section overflows");
    }
    EXPECTED_TRY(auto Exports,
                 buildExportTable(
                     Graph, DLLName,
                     ReadOnly != nullptr ? ReadOnly->RVA + ExportOffset : RVA));
    const uint32_t ExportRVA = Exports.RVA;
    const uint32_t ExportSize = static_cast<uint32_t>(Exports.Bytes.size());
    if (ReadOnly != nullptr) {
      const uint64_t End = ExportOffset + ExportSize;
      if (!finishSection(*ReadOnly, End, End, RVA, FileOffset)) {
        return makeDiagnosticError("PE .rdata section overflows");
      }
      ReadOnly->OwnedOffset = static_cast<uint32_t>(ExportOffset);
      ReadOnly->Owned = std::move(Exports.Bytes);
    } else if (!appendSection(Sections, std::string(ReadOnlyName), RVA,
                              FileOffset, std::move(Exports.Bytes), ExportSize,
                              ReadOnlyCharacteristics)) {
      return makeDiagnosticError("PE .rdata section overflows");
    }

    EXPECTED_TRY(auto Reloc, buildBaseRelocations(Graph));
    const uint32_t RelocRVA = static_cast<uint32_t>(RVA);
    const uint32_t RelocSize = static_cast<uint32_t>(Reloc.size());
    if (RelocSize != 0 &&
        !appendSection(
            Sections, ".reloc", RVA, FileOffset, std::move(Reloc), RelocSize,
            ReadOnlyCharacteristics | llvm::COFF::IMAGE_SCN_MEM_DISCARDABLE)) {
      return makeDiagnosticError("PE .reloc section overflows");
    }
    if (Sections.size() > UINT16_MAX || RVA > MaximumImageSize ||
        !fitsSizeT(FileOffset)) {
      return makeDiagnosticError("PE image is too large");
    }

    if (HeaderSize < FixedHeaderSize + Sections.size() * SectionHeaderSize) {
      return makeDiagnosticError("PE headers overlap section content");
    }
    std::vector<Byte> Bytes(static_cast<size_t>(FileOffset));
    using DOSHeader = llvm::object::dos_header;
    Bytes[0] = 'M';
    Bytes[1] = 'Z';
    putInteger(Bytes, offsetof(DOSHeader, UsedBytesInTheLastPage),
               PEOffset % DOSPageSize, 2);
    putInteger(Bytes, offsetof(DOSHeader, FileSizeInPages),
               (PEOffset + DOSPageSize - 1) / DOSPageSize, 2);
    putInteger(Bytes, offsetof(DOSHeader, HeaderSizeInParagraphs),
               sizeof(DOSHeader) / DOSParagraphSize, 2);
    putInteger(Bytes, offsetof(DOSHeader, AddressOfRelocationTable),
               sizeof(DOSHeader), 2);
    putInteger(Bytes, offsetof(DOSHeader, AddressOfNewExeHeader), PEOffset, 4);
    std::copy(DOSProgram.begin(), DOSProgram.end(),
              Bytes.begin() + sizeof(DOSHeader));
    std::copy(std::begin(llvm::COFF::PEMagic), std::end(llvm::COFF::PEMagic),
              Bytes.begin() + PEOffset);
    using FileHeader = llvm::object::coff_file_header;
    const size_t COFF = PEOffset + sizeof(llvm::COFF::PEMagic);
    putInteger(Bytes, COFF + offsetof(FileHeader, Machine),
               Graph.getTarget() == Target::X86_64
                   ? llvm::COFF::IMAGE_FILE_MACHINE_AMD64
                   : llvm::COFF::IMAGE_FILE_MACHINE_ARM64,
               2);
    putInteger(Bytes, COFF + offsetof(FileHeader, NumberOfSections),
               Sections.size(), 2);
    putInteger(Bytes, COFF + offsetof(FileHeader, SizeOfOptionalHeader),
               OptionalHeaderSize, 2);
    putInteger(Bytes, COFF + offsetof(FileHeader, Characteristics),
               llvm::COFF::IMAGE_FILE_EXECUTABLE_IMAGE |
                   llvm::COFF::IMAGE_FILE_LARGE_ADDRESS_AWARE |
                   llvm::COFF::IMAGE_FILE_DLL,
               2);
    using OptionalHeader = llvm::object::pe32plus_header;
    const size_t Optional = COFF + llvm::COFF::Header16Size;
    putInteger(Bytes, Optional + offsetof(OptionalHeader, Magic),
               llvm::COFF::PE32Header::PE32_PLUS, 2);
    uint64_t CodeSize = 0;
    uint64_t InitializedSize = 0;
    uint64_t UninitializedSize = 0;
    uint32_t CodeRVA = 0;
    for (const auto &Section : Sections) {
      if ((Section.Characteristics & llvm::COFF::IMAGE_SCN_CNT_CODE) != 0) {
        CodeSize += Section.FileSize;
        CodeRVA = Section.RVA;
      } else if ((Section.Characteristics &
                  llvm::COFF::IMAGE_SCN_CNT_UNINITIALIZED_DATA) != 0) {
        UninitializedSize += Section.VirtualSize;
      } else {
        InitializedSize += Section.FileSize;
      }
    }
    if (CodeSize > UINT32_MAX || InitializedSize > UINT32_MAX ||
        UninitializedSize > UINT32_MAX) {
      return makeDiagnosticError("PE section size totals overflow");
    }
    putInteger(Bytes, Optional + offsetof(OptionalHeader, SizeOfCode), CodeSize,
               4);
    putInteger(Bytes,
               Optional + offsetof(OptionalHeader, SizeOfInitializedData),
               InitializedSize, 4);
    putInteger(Bytes,
               Optional + offsetof(OptionalHeader, SizeOfUninitializedData),
               UninitializedSize, 4);
    putInteger(Bytes, Optional + offsetof(OptionalHeader, BaseOfCode), CodeRVA,
               4);
    putInteger(Bytes, Optional + offsetof(OptionalHeader, ImageBase),
               PEImageBase, 8);
    putInteger(Bytes, Optional + offsetof(OptionalHeader, SectionAlignment),
               SectionAlignment, 4);
    putInteger(Bytes, Optional + offsetof(OptionalHeader, FileAlignment),
               FileAlignment, 4);
    putInteger(Bytes,
               Optional + offsetof(OptionalHeader, MajorOperatingSystemVersion),
               OperatingSystemMajorVersion, 2);
    putInteger(Bytes,
               Optional + offsetof(OptionalHeader, MajorSubsystemVersion),
               SubsystemMajorVersion, 2);
    putInteger(Bytes, Optional + offsetof(OptionalHeader, SizeOfImage), RVA, 4);
    putInteger(Bytes, Optional + offsetof(OptionalHeader, SizeOfHeaders),
               HeaderSize, 4);
    putInteger(Bytes, Optional + offsetof(OptionalHeader, Subsystem),
               llvm::COFF::IMAGE_SUBSYSTEM_WINDOWS_CUI, 2);
    putInteger(Bytes, Optional + offsetof(OptionalHeader, DLLCharacteristics),
               llvm::COFF::IMAGE_DLL_CHARACTERISTICS_NX_COMPAT |
                   llvm::COFF::IMAGE_DLL_CHARACTERISTICS_HIGH_ENTROPY_VA |
                   llvm::COFF::IMAGE_DLL_CHARACTERISTICS_DYNAMIC_BASE,
               2);
    putInteger(Bytes, Optional + offsetof(OptionalHeader, SizeOfStackReserve),
               StackReserveSize, 8);
    putInteger(Bytes, Optional + offsetof(OptionalHeader, SizeOfStackCommit),
               StackCommitSize, 8);
    putInteger(Bytes, Optional + offsetof(OptionalHeader, SizeOfHeapReserve),
               HeapReserveSize, 8);
    putInteger(Bytes, Optional + offsetof(OptionalHeader, SizeOfHeapCommit),
               HeapCommitSize, 8);
    putInteger(Bytes, Optional + offsetof(OptionalHeader, NumberOfRvaAndSize),
               DataDirectoryCount, 4);
    putDataDirectory(Bytes, Optional, llvm::COFF::EXPORT_TABLE, ExportRVA,
                     ExportSize);
    const auto PData =
        std::find_if(Sections.begin(), Sections.end(), [](const auto &Section) {
          return Section.Name == getGroupName(OutputGroup::PData);
        });
    if (PData != Sections.end()) {
      const auto TableSize = static_cast<uint32_t>(PData->Owned.size());
      if (TableSize % getRuntimeFunctionSize(Graph.getTarget()) != 0) {
        return makeDiagnosticError("invalid PE runtime function table size");
      }
      putDataDirectory(Bytes, Optional, llvm::COFF::EXCEPTION_TABLE,
                       PData->RVA + PData->OwnedOffset, TableSize);
    }
    if (RelocSize != 0) {
      putDataDirectory(Bytes, Optional, llvm::COFF::BASE_RELOCATION_TABLE,
                       RelocRVA, RelocSize);
    }
    using SectionHeader = llvm::object::coff_section;
    const Span<Byte> Target(Bytes.data(), Bytes.size());
    for (size_t I = 0; I < Sections.size(); ++I) {
      const auto &Section = Sections[I];
      const size_t Header =
          Optional + OptionalHeaderSize + I * SectionHeaderSize;
      std::copy(Section.Name.begin(), Section.Name.end(),
                Target.subspan(Header, Section.Name.size()).begin());
      putInteger(Bytes, Header + offsetof(SectionHeader, VirtualSize),
                 Section.VirtualSize, 4);
      putInteger(Bytes, Header + offsetof(SectionHeader, VirtualAddress),
                 Section.RVA, 4);
      putInteger(Bytes, Header + offsetof(SectionHeader, SizeOfRawData),
                 Section.FileSize, 4);
      putInteger(Bytes, Header + offsetof(SectionHeader, PointerToRawData),
                 Section.FileSize == 0 ? 0 : Section.FileOffset, 4);
      putInteger(Bytes, Header + offsetof(SectionHeader, Characteristics),
                 Section.Characteristics, 4);
      if (Section.ContentSize == 0) {
        continue;
      }
      const auto Content =
          Target.subspan(Section.FileOffset, Section.ContentSize);
      std::copy(
          Section.Owned.begin(), Section.Owned.end(),
          Content.subspan(Section.OwnedOffset, Section.Owned.size()).begin());
      for (const auto &Chunk : Section.Chunks) {
        std::copy(Chunk.Bytes.begin(), Chunk.Bytes.end(),
                  Content.subspan(Chunk.Offset, Chunk.Bytes.size()).begin());
      }
    }
    return writeImage(Output, Bytes, "PE");
  } catch (...) {
    return makeDiagnosticError("PE writer failed");
  }
}

} // namespace Linker
} // namespace LLVM
} // namespace WasmEdge
