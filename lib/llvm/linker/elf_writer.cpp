// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "linker/elf_writer.h"

#include "common/fmt.h"
#include "linker/architecture.h"
#include "linker/byte_io.h"
#include "linker/eh_frame.h"
#include "linker/layout.h"

#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/BinaryFormat/ELF.h>
#include <llvm/Support/MathExtras.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace LLVM {
namespace Linker {

namespace {

using Internal::checkedAdd;
using Internal::checkedAlign;
using Internal::checkedMul;
using Internal::fitsSizeT;
using Internal::getInteger;
using Internal::getMaximumPageSize;
using Internal::Placement;
using Internal::putInteger;

// File, program, section, dynamic, and symbol table layouts follow the System
// V ELF gABI; relocation values and e_flags follow each architecture psABI.
constexpr uint8_t EncodingFormatMask = 0x0F;
constexpr uint8_t EncodingApplicationMask = 0x70;
constexpr uint32_t ExtendedRecordLength = UINT32_MAX;
constexpr uint64_t FixedProgramHeaderCount = 6;
constexpr uint64_t GeneratedSectionCount = 8;
constexpr uint8_t EHFrameHeaderVersion = 1;
constexpr uint64_t EHFrameHeaderPrefixSize = 12;
constexpr uint64_t EHFrameHeaderEntrySize = 8;
constexpr uint64_t EHFrameHeaderAlignment = 4;
constexpr uint64_t HashHeaderWords = 2;
constexpr size_t DynamicTagCount = 9;
#if LLVM_VERSION_MAJOR < 22
constexpr uint64_t ProgramHeaderEscape = 0xffff;
#else
constexpr uint64_t ProgramHeaderEscape = llvm::ELF::PN_XNUM;
#endif

struct ELFClass {
  bool Wide;
  uint8_t AddressSize;
  uint64_t Maximum;
  uint64_t HeaderSize;
  uint64_t ProgramHeaderSize;
  uint64_t SectionHeaderSize;
  uint64_t SymbolSize;
  uint64_t RelocationSize;
  uint64_t DynamicSize;
};

bool is64(Target Value) noexcept { return Value != Target::ARM; }

ELFClass getELFClass(Target Value) noexcept {
  if (is64(Value)) {
    return ELFClass{true,
                    sizeof(llvm::ELF::Elf64_Addr),
                    UINT64_MAX,
                    sizeof(llvm::ELF::Elf64_Ehdr),
                    sizeof(llvm::ELF::Elf64_Phdr),
                    sizeof(llvm::ELF::Elf64_Shdr),
                    sizeof(llvm::ELF::Elf64_Sym),
                    sizeof(llvm::ELF::Elf64_Rela),
                    sizeof(llvm::ELF::Elf64_Dyn)};
  }
  return ELFClass{false,
                  sizeof(llvm::ELF::Elf32_Addr),
                  UINT32_MAX,
                  sizeof(llvm::ELF::Elf32_Ehdr),
                  sizeof(llvm::ELF::Elf32_Phdr),
                  sizeof(llvm::ELF::Elf32_Shdr),
                  sizeof(llvm::ELF::Elf32_Sym),
                  sizeof(llvm::ELF::Elf32_Rel),
                  sizeof(llvm::ELF::Elf32_Dyn)};
}

uint8_t getHashWordSize(Target Value) noexcept {
  return Value == Target::S390X ? 8 : 4;
}

bool checkedBoundedAdd(uint64_t Value, uint64_t Increment, uint64_t Maximum,
                       uint64_t &Result) noexcept {
  return checkedAdd(Value, Increment, Result) && Result <= Maximum;
}

bool checkedBoundedAlign(uint64_t Value, uint64_t Alignment, uint64_t Maximum,
                         uint64_t &Result) noexcept {
  return checkedAlign(Value, Alignment, Result) && Result <= Maximum;
}

bool getSignedDelta32(uint64_t Target, uint64_t Base,
                      int32_t &Result) noexcept {
  int64_t Delta = 0;
  if (!Internal::getSignedDelta(Target, Base, Delta) ||
      !llvm::isInt<32>(Delta)) {
    return false;
  }
  Result = static_cast<int32_t>(Delta);
  return true;
}

Expect<void> copyAt(Span<Byte> Bytes, uint64_t Offset,
                    Span<const Byte> Content) {
  if (Offset > Bytes.size() || Content.size() > Bytes.size() - Offset) {
    return Unexpect(ErrCode::Value::IllegalPath);
  }
  Bytes = Bytes.subspan(static_cast<size_t>(Offset), Content.size());
  std::copy(Content.begin(), Content.end(), Bytes.begin());
  return {};
}

uint16_t getMachine(Target Value) noexcept {
  switch (Value) {
  case Target::ARM:
    return llvm::ELF::EM_ARM;
  case Target::X86_64:
    return llvm::ELF::EM_X86_64;
  case Target::AArch64:
    return llvm::ELF::EM_AARCH64;
  case Target::RISCV64:
    return llvm::ELF::EM_RISCV;
  case Target::S390X:
    return llvm::ELF::EM_S390;
  }
  return llvm::ELF::EM_NONE;
}

uint32_t getRelativeType(Target Value) noexcept {
  switch (Value) {
  case Target::ARM:
    return llvm::ELF::R_ARM_RELATIVE;
  case Target::X86_64:
    return llvm::ELF::R_X86_64_RELATIVE;
  case Target::AArch64:
    return llvm::ELF::R_AARCH64_RELATIVE;
  case Target::RISCV64:
    return llvm::ELF::R_RISCV_RELATIVE;
  case Target::S390X:
    return llvm::ELF::R_390_RELATIVE;
  }
  return 0;
}

bool isValidRebase(const LinkGraph &Graph, const Rebase &Value) noexcept {
  const uint8_t Width = getELFClass(Graph.getTarget()).AddressSize;
  if (Value.Format != ObjectFormat::ELF || Value.Width != Width) {
    return false;
  }
  switch (Graph.getTarget()) {
  case Target::ARM:
    return Value.Type == llvm::ELF::R_ARM_ABS32 ||
           Value.Type == llvm::ELF::R_ARM_RELATIVE;
  case Target::X86_64:
    return Value.Type == llvm::ELF::R_X86_64_64 ||
           Value.Type == llvm::ELF::R_X86_64_RELATIVE;
  case Target::AArch64:
    return Value.Type == llvm::ELF::R_AARCH64_ABS64 ||
           Value.Type == llvm::ELF::R_AARCH64_RELATIVE;
  case Target::RISCV64:
    return Value.Type == llvm::ELF::R_RISCV_64 ||
           Value.Type == llvm::ELF::R_RISCV_RELATIVE;
  case Target::S390X:
    return Value.Type == llvm::ELF::R_390_64 ||
           Value.Type == llvm::ELF::R_390_RELATIVE;
  }
  return false;
}

bool isValidELFFlags(const LinkGraph &Graph) noexcept {
  if (Graph.getTarget() == Target::RISCV64) {
    constexpr uint32_t Supported = llvm::ELF::EF_RISCV_RVC |
#if LLVM_VERSION_MAJOR < 18
#else
                                   llvm::ELF::EF_RISCV_TSO |
#endif
                                   llvm::ELF::EF_RISCV_FLOAT_ABI;
    return (Graph.getELFFlags() & ~Supported) == 0;
  }
  if (Graph.getTarget() != Target::ARM) {
    return Graph.getELFFlags() == 0;
  }
  constexpr uint32_t Float =
      llvm::ELF::EF_ARM_ABI_FLOAT_SOFT | llvm::ELF::EF_ARM_ABI_FLOAT_HARD;
  constexpr uint32_t Supported = llvm::ELF::EF_ARM_EABIMASK | Float;
  return (Graph.getELFFlags() & llvm::ELF::EF_ARM_EABIMASK) ==
             llvm::ELF::EF_ARM_EABI_VER5 &&
         (Graph.getELFFlags() & Float) != Float &&
         (Graph.getELFFlags() & ~Supported) == 0;
}

// Each section kind needs a load segment, one more per member aligned above
// the page size, and a fixed count for generated sections and headers.
std::optional<uint64_t>
getReservedProgramHeaders(const LinkGraph &Graph) noexcept {
  const uint64_t PageSize =
      getMaximumPageSize(ObjectFormat::ELF, Graph.getTarget());
  std::array<bool, 5> UsedKinds{};
  uint64_t Result = FixedProgramHeaderCount + GeneratedSectionCount;
  for (const auto &SectionValue : Graph.getSections()) {
    auto &Used = UsedKinds[static_cast<size_t>(SectionValue.Kind)];
    if (!Used || SectionValue.Alignment > PageSize) {
      ++Result;
    }
    Used = true;
    if (Result >= ProgramHeaderEscape) {
      return std::nullopt;
    }
  }
  return Result;
}

uint32_t hash(std::string_view Name) noexcept {
  uint32_t Result = 0;
  for (const char CharacterValue : Name) {
    const auto Character = static_cast<unsigned char>(CharacterValue);
    Result = (Result << 4) + Character;
    const uint32_t High = Result & UINT32_C(0xF0000000);
    if (High != 0) {
      Result ^= High >> 24;
    }
    Result &= ~High;
  }
  return Result;
}

struct CIEInfo {
  uint8_t Encoding;
  uint8_t LSDAEncoding;
};

struct FDEInfo {
  uint64_t Function;
  uint64_t Address;
};

uint8_t getEncodingWidth(uint8_t Encoding) noexcept {
  switch (Encoding & EncodingFormatMask) {
  case llvm::dwarf::DW_EH_PE_sdata2:
  case llvm::dwarf::DW_EH_PE_udata2:
    return 2;
  case llvm::dwarf::DW_EH_PE_sdata4:
  case llvm::dwarf::DW_EH_PE_udata4:
    return 4;
  case llvm::dwarf::DW_EH_PE_sdata8:
  case llvm::dwarf::DW_EH_PE_udata8:
    return 8;
  default:
    return 0;
  }
}

struct EncodedValue {
  uint64_t Raw = 0;
  uint8_t Width = 0;
  bool Signed = false;

  int64_t getSignedValue() const noexcept {
    return Internal::signExtend(Raw, Width * 8U);
  }
  bool isNegative() const noexcept { return Signed && getSignedValue() < 0; }
};

bool readEncodedValue(Span<const Byte> Bytes, size_t Offset, uint8_t Encoding,
                      Endianness Endian, EncodedValue &Result) noexcept {
  const uint8_t Width = getEncodingWidth(Encoding);
  if (Width == 0 || Offset > Bytes.size() || Width > Bytes.size() - Offset) {
    return false;
  }
  Result.Raw = getInteger(Bytes, Offset, Width, Endian);
  Result.Width = Width;
  Result.Signed = (Encoding & llvm::dwarf::DW_EH_PE_signed) != 0;
  return true;
}

bool decodeFDEAddress(Span<const Byte> Bytes, size_t Offset, uint8_t Encoding,
                      uint64_t FieldAddress, Endianness Endian,
                      uint64_t &Result) noexcept {
  EncodedValue Value;
  if ((Encoding & EncodingApplicationMask) != llvm::dwarf::DW_EH_PE_pcrel ||
      !readEncodedValue(Bytes, Offset, Encoding, Endian, Value)) {
    return false;
  }
  return Value.Signed ? Internal::checkedAddSigned(
                            FieldAddress, Value.getSignedValue(), Result)
                      : Internal::checkedAdd(FieldAddress, Value.Raw, Result);
}

bool fileDataContains(const Internal::SectionIndex &Sections,
                      uint64_t Address) noexcept {
  const auto Owner = Sections.findOwner(Address);
  return Owner && Owner->Value->Kind != SectionKind::Text &&
         Owner->Value->Kind != SectionKind::BSS &&
         Owner->Offset < Owner->Value->Content.size();
}

bool textContainsRange(const Internal::SectionIndex &Sections, uint64_t Address,
                       uint64_t Size) noexcept {
  const auto Owner = Sections.findOwner(Address);
  return Owner && Owner->Value->Kind == SectionKind::Text &&
         Size <= Owner->Value->VirtualSize - Owner->Offset;
}

bool hasRebasedSlot(const LinkGraph &Graph,
                    const Internal::SectionIndex &Sections,
                    uint64_t Address) noexcept {
  const uint8_t PointerWidth = getELFClass(Graph.getTarget()).AddressSize;
  const auto Owner = Sections.findOwner(Address);
  if (!Owner || Owner->Offset >= Owner->Value->Content.size()) {
    return false;
  }
  return std::any_of(Graph.getRebases().begin(), Graph.getRebases().end(),
                     [&](const auto &RebaseValue) {
                       return RebaseValue.Section == Owner->Id &&
                              RebaseValue.Offset == Owner->Offset &&
                              RebaseValue.Width == PointerWidth;
                     });
}

LinkExpect<void> parseEHFrame(const LinkGraph &Graph,
                              const Internal::SectionIndex &Targets,
                              SectionId EHId, std::vector<FDEInfo> &FDEs) {
  const auto &EH = Graph.getSections()[EHId];
  const auto Endian = Graph.getEndianness();
  const Span<const Byte> Bytes(EH.Content.data(), EH.Content.size());
  auto Malformed = [&](std::string Message, size_t ErrorOffset) {
    return makeSectionError(std::move(Message), EH, EHId, ErrorOffset);
  };
  auto Unsupported = [&](std::string Message, size_t ErrorOffset) {
    return makeSectionError(std::move(Message), EH, EHId, ErrorOffset,
                            DiagnosticKind::Unsupported);
  };
  std::map<size_t, CIEInfo> CIEs;
  size_t Offset = 0;
  while (Offset < Bytes.size()) {
    if (Bytes.size() - Offset < Internal::EHFrameLengthFieldSize) {
      return Malformed("truncated EH frame record length", Offset);
    }
    const uint64_t Length =
        getInteger(Bytes, Offset, Internal::EHFrameLengthFieldSize, Endian);
    const size_t Body = Offset + Internal::EHFrameLengthFieldSize;
    if (Length == 0) {
      return std::all_of(Bytes.begin() + Body, Bytes.end(),
                         [](Byte Value) { return Value == 0; })
                 ? LinkExpect<void>{}
                 : Malformed("EH frame terminator is not final", Offset);
    }
    if (Length == ExtendedRecordLength || Length > Bytes.size() - Body ||
        Length < Internal::EHFrameLengthFieldSize) {
      return Length == ExtendedRecordLength
                 ? Unsupported("unsupported extended EH frame record", Offset)
                 : Malformed("invalid EH frame record length", Offset);
    }
    const size_t End = Body + static_cast<size_t>(Length);
    const auto Prefix = Bytes.subspan(0, End);
    const uint64_t Id =
        getInteger(Bytes, Body, Internal::EHFrameLengthFieldSize, Endian);
    const size_t Fields = Offset + Internal::EHFrameRecordHeaderSize;
    if (Id == 0) {
      size_t Cursor = Fields;
      if (Cursor >= End || Bytes[Cursor++] != Internal::EHFrameCIEVersion) {
        return Unsupported("unsupported EH frame CIE version", Fields);
      }
      std::string Augmentation;
      while (Cursor < End && Bytes[Cursor] != 0) {
        Augmentation.push_back(static_cast<char>(Bytes[Cursor++]));
      }
      if (Cursor >= End || Augmentation.empty() ||
          Augmentation.front() != 'z') {
        return Unsupported("unsupported EH frame augmentation", Fields + 1);
      }
      ++Cursor;
      uint64_t Ignored = 0;
      int64_t IgnoredSigned = 0;
      if (!Internal::readULEB128(Prefix, Cursor, Ignored) ||
          !Internal::readSLEB128(Prefix, Cursor, IgnoredSigned) ||
          Cursor >= End) {
        return Malformed("invalid EH frame CIE alignment fields", Cursor);
      }
      ++Cursor;
      uint64_t AugmentationSize = 0;
      if (!Internal::readULEB128(Prefix, Cursor, AugmentationSize) ||
          AugmentationSize > End - Cursor) {
        return Malformed("invalid EH frame CIE augmentation size", Cursor);
      }
      const size_t AugmentationEnd = Cursor + AugmentationSize;
      uint8_t Encoding = llvm::dwarf::DW_EH_PE_omit;
      uint8_t LSDAEncoding = llvm::dwarf::DW_EH_PE_omit;
      for (const char Character : Augmentation.substr(1)) {
        if (Character == 'R') {
          if (Cursor >= AugmentationEnd) {
            return Malformed("missing EH frame FDE encoding", Cursor);
          }
          Encoding = Bytes[Cursor++];
          if ((Encoding & EncodingApplicationMask) !=
                  llvm::dwarf::DW_EH_PE_pcrel ||
              (Encoding & llvm::dwarf::DW_EH_PE_indirect) != 0) {
            return Unsupported("unsupported EH frame FDE address encoding",
                               Cursor - 1);
          }
        } else if (Character == 'P') {
          if (Cursor >= AugmentationEnd) {
            return Malformed("missing EH frame personality encoding", Cursor);
          }
          const uint8_t PersonalityEncoding = Bytes[Cursor++];
          const uint8_t Width = getEncodingWidth(PersonalityEncoding);
          if ((PersonalityEncoding & EncodingApplicationMask) !=
                  llvm::dwarf::DW_EH_PE_pcrel ||
              (PersonalityEncoding & llvm::dwarf::DW_EH_PE_signed) == 0 ||
              Width == 0 || Width > AugmentationEnd - Cursor) {
            return Unsupported("unsupported EH frame personality encoding",
                               Cursor - 1);
          }
          uint64_t Personality = 0;
          if (!decodeFDEAddress(Prefix, Cursor, PersonalityEncoding,
                                EH.Address + Cursor, Endian, Personality)) {
            return Malformed("invalid EH frame personality address", Cursor);
          }
          const bool Indirect =
              (PersonalityEncoding & llvm::dwarf::DW_EH_PE_indirect) != 0;
          if (Indirect ? !hasRebasedSlot(Graph, Targets, Personality)
                       : !Targets.findOwner(Personality)) {
            return Malformed("EH frame personality target is invalid", Cursor);
          }
          Cursor += Width;
        } else if (Character == 'L') {
          if (Cursor >= AugmentationEnd) {
            return Malformed("missing EH frame LSDA encoding", Cursor);
          }
          LSDAEncoding = Bytes[Cursor++];
          if (LSDAEncoding != llvm::dwarf::DW_EH_PE_omit &&
              ((LSDAEncoding & EncodingApplicationMask) !=
                   llvm::dwarf::DW_EH_PE_pcrel ||
               (LSDAEncoding & llvm::dwarf::DW_EH_PE_indirect) != 0 ||
               getEncodingWidth(LSDAEncoding) == 0)) {
            return Unsupported("unsupported EH frame LSDA encoding",
                               Cursor - 1);
          }
        } else {
          return Unsupported("unsupported EH frame augmentation character",
                             Cursor);
        }
      }
      if (Cursor != AugmentationEnd || Encoding == llvm::dwarf::DW_EH_PE_omit) {
        return Encoding == llvm::dwarf::DW_EH_PE_omit
                   ? Unsupported("missing EH frame FDE address encoding",
                                 Cursor)
                   : Malformed("invalid EH frame augmentation payload", Cursor);
      }
      CIEs.emplace(Offset, CIEInfo{Encoding, LSDAEncoding});
    } else {
      const size_t PointerField = Body;
      if (Id > PointerField) {
        return Malformed("invalid EH frame CIE pointer", PointerField);
      }
      const auto CIE = CIEs.find(PointerField - static_cast<size_t>(Id));
      if (CIE == CIEs.end()) {
        return Malformed("EH frame FDE references an unknown CIE",
                         PointerField);
      }
      const size_t InitialLocation = Fields;
      uint64_t Function = 0;
      if (!decodeFDEAddress(Prefix, InitialLocation, CIE->second.Encoding,
                            EH.Address + InitialLocation, Endian, Function)) {
        return Malformed("invalid EH frame FDE initial location",
                         InitialLocation);
      }
      const uint8_t Width = getEncodingWidth(CIE->second.Encoding);
      const size_t RangeField = InitialLocation + Width;
      EncodedValue Range;
      if (!readEncodedValue(Prefix, RangeField, CIE->second.Encoding, Endian,
                            Range)) {
        return Malformed("missing EH frame FDE address range", RangeField);
      }
      if (Range.Raw == 0 || Range.isNegative() ||
          !textContainsRange(Targets, Function, Range.Raw)) {
        return Malformed("EH frame FDE range is outside text", RangeField);
      }
      const size_t AugmentationField = RangeField + Width;
      size_t Cursor = AugmentationField;
      uint64_t AugmentationSize = 0;
      const uint8_t LSDAWidth =
          CIE->second.LSDAEncoding == llvm::dwarf::DW_EH_PE_omit
              ? 0
              : getEncodingWidth(CIE->second.LSDAEncoding);
      if (!Internal::readULEB128(Prefix, Cursor, AugmentationSize) ||
          AugmentationSize != LSDAWidth || AugmentationSize > End - Cursor) {
        return Malformed("invalid EH frame FDE augmentation size",
                         AugmentationField);
      }
      if (LSDAWidth != 0 &&
          getInteger(Prefix, Cursor, LSDAWidth, Endian) != 0) {
        uint64_t LSDA = 0;
        if (!decodeFDEAddress(Prefix, Cursor, CIE->second.LSDAEncoding,
                              EH.Address + Cursor, Endian, LSDA) ||
            !fileDataContains(Targets, LSDA)) {
          return Malformed("EH frame LSDA target is invalid", Cursor);
        }
      }
      FDEs.push_back(FDEInfo{Function, EH.Address + Offset});
    }
    Offset = End;
  }
  return {};
}

struct OutputSection {
  std::string Name;
  uint32_t Type = llvm::ELF::SHT_PROGBITS;
  uint64_t Flags = 0;
  uint64_t Address = 0;
  uint64_t Offset = 0;
  uint64_t Size = 0;
  uint32_t Link = 0;
  uint32_t Info = 0;
  uint64_t Alignment = 1;
  uint64_t EntrySize = 0;
  std::vector<Byte> Content;
  Span<const Byte> InputContent;

  Span<const Byte> getBytes() const noexcept {
    return InputContent.empty() ? Span<const Byte>(Content) : InputContent;
  }
};

OutputSection makeGeneratedSection(std::string Name, uint32_t Type,
                                   uint64_t Flags, uint64_t Alignment,
                                   uint64_t EntrySize,
                                   std::vector<Byte> Content) {
  OutputSection Result;
  Result.Name = std::move(Name);
  Result.Type = Type;
  Result.Flags = Flags;
  Result.Size = Content.size();
  Result.Alignment = Alignment;
  Result.EntrySize = EntrySize;
  Result.Content = std::move(Content);
  return Result;
}

struct OutputSegment {
  uint32_t Type;
  uint32_t Flags;
  uint64_t Offset;
  uint64_t Address;
  uint64_t FileSize;
  uint64_t MemorySize;
  uint64_t Alignment;
};

struct Cursor {
  uint64_t Address;
  uint64_t File;
  uint64_t Maximum;

  bool align(uint64_t Alignment) noexcept {
    return checkedBoundedAlign(Address, Alignment, Maximum, Address) &&
           checkedBoundedAlign(File, Alignment, Maximum, File);
  }
  bool advance(uint64_t Size) noexcept {
    return checkedBoundedAdd(Address, Size, Maximum, Address) &&
           checkedBoundedAdd(File, Size, Maximum, File);
  }
  bool startSegment(uint64_t PageSize) noexcept {
    return checkedBoundedAlign(Address, PageSize, Maximum, Address) &&
           checkedBoundedAdd(Address, File % PageSize, Maximum, Address);
  }
};

LinkExpect<uint32_t> appendSection(std::vector<OutputSection> &Sections,
                                   Cursor &Position, OutputSection Value) {
  const auto Index = static_cast<uint32_t>(Sections.size());
  Value.Address = Position.Address;
  Value.Offset = Position.File;
  const uint64_t Size = Value.Size;
  const std::string Name = Value.Name;
  Sections.push_back(std::move(Value));
  if (!Position.advance(Size)) {
    return makeDiagnosticError(
        fmt::format("ELF {} section exceeds the ELF class"sv, Name));
  }
  return Index;
}

struct ELFEmissionContext {
  const LinkGraph &Graph;
  const ELFClass &Class;
  const std::vector<OutputSection> &Sections;
  Span<const uint32_t> SectionNameOffsets;
  Span<const OutputSegment> Segments;
  uint64_t FileSize;
  uint64_t SectionHeaderOffset;
  uint32_t SectionNameIndex;
};

uint64_t getSectionFlags(SectionKind Kind) noexcept {
  switch (Kind) {
  case SectionKind::Text:
    return llvm::ELF::SHF_ALLOC | llvm::ELF::SHF_EXECINSTR;
  case SectionKind::ReadOnly:
  case SectionKind::Unwind:
    return llvm::ELF::SHF_ALLOC;
  case SectionKind::Data:
  case SectionKind::BSS:
    return llvm::ELF::SHF_ALLOC | llvm::ELF::SHF_WRITE;
  }
  return 0;
}

std::vector<SectionId> orderSections(const LinkGraph &Graph, SectionKind Kind,
                                     Span<const Placement> Placements) {
  auto Result = Internal::getSectionsOfKind(Graph, Kind);
  if (Kind != SectionKind::Unwind) {
    return Result;
  }
  auto LinkedAddress = [&](const Section &Value) {
    return Value.LinkedSection && *Value.LinkedSection < Placements.size()
               ? Placements[*Value.LinkedSection].Address
               : UINT64_MAX;
  };
  std::sort(Result.begin(), Result.end(), [&](SectionId Left, SectionId Right) {
    const auto &L = Graph.getSections()[Left];
    const auto &R = Graph.getSections()[Right];
    const bool LExidx = L.Purpose == SectionPurpose::ARMExidx;
    const bool RExidx = R.Purpose == SectionPurpose::ARMExidx;
    if (LExidx != RExidx) {
      return LExidx;
    }
    if (LExidx) {
      return std::tuple(LinkedAddress(L), Left) <
             std::tuple(LinkedAddress(R), Right);
    }
    return std::tie(L.Name, Left) < std::tie(R.Name, Right);
  });
  return Result;
}

class FieldWriter {
public:
  FieldWriter(Span<Byte> Bytes, uint64_t Base, Endianness Endian) noexcept
      : Bytes(Bytes), Base(Base), Endian(Endian) {}

  void operator()(size_t Offset, size_t Width, uint64_t Value) const noexcept {
    putInteger(Bytes, Base + Offset, Value, static_cast<uint8_t>(Width),
               Endian);
  }

private:
  Span<Byte> Bytes;
  uint64_t Base;
  Endianness Endian;
};

template <typename Ehdr>
void putFileHeader(Span<Byte> Bytes, const ELFEmissionContext &Context) {
  const FieldWriter Put(Bytes, 0, Context.Graph.getEndianness());
  Put(offsetof(Ehdr, e_type), sizeof(Ehdr::e_type), llvm::ELF::ET_DYN);
  Put(offsetof(Ehdr, e_machine), sizeof(Ehdr::e_machine),
      getMachine(Context.Graph.getTarget()));
  Put(offsetof(Ehdr, e_version), sizeof(Ehdr::e_version),
      llvm::ELF::EV_CURRENT);
  Put(offsetof(Ehdr, e_phoff), sizeof(Ehdr::e_phoff), Context.Class.HeaderSize);
  Put(offsetof(Ehdr, e_shoff), sizeof(Ehdr::e_shoff),
      Context.SectionHeaderOffset);
  Put(offsetof(Ehdr, e_flags), sizeof(Ehdr::e_flags),
      Context.Graph.getELFFlags());
  Put(offsetof(Ehdr, e_ehsize), sizeof(Ehdr::e_ehsize),
      Context.Class.HeaderSize);
  Put(offsetof(Ehdr, e_phentsize), sizeof(Ehdr::e_phentsize),
      Context.Class.ProgramHeaderSize);
  Put(offsetof(Ehdr, e_phnum), sizeof(Ehdr::e_phnum), Context.Segments.size());
  Put(offsetof(Ehdr, e_shentsize), sizeof(Ehdr::e_shentsize),
      Context.Class.SectionHeaderSize);
  Put(offsetof(Ehdr, e_shnum), sizeof(Ehdr::e_shnum), Context.Sections.size());
  Put(offsetof(Ehdr, e_shstrndx), sizeof(Ehdr::e_shstrndx),
      Context.SectionNameIndex);
}

template <typename Phdr>
void putProgramHeader(Span<Byte> Bytes, uint64_t Offset, Endianness Endian,
                      const OutputSegment &Segment) {
  const FieldWriter Put(Bytes, Offset, Endian);
  Put(offsetof(Phdr, p_type), sizeof(Phdr::p_type), Segment.Type);
  Put(offsetof(Phdr, p_flags), sizeof(Phdr::p_flags), Segment.Flags);
  Put(offsetof(Phdr, p_offset), sizeof(Phdr::p_offset), Segment.Offset);
  Put(offsetof(Phdr, p_vaddr), sizeof(Phdr::p_vaddr), Segment.Address);
  Put(offsetof(Phdr, p_paddr), sizeof(Phdr::p_paddr), Segment.Address);
  Put(offsetof(Phdr, p_filesz), sizeof(Phdr::p_filesz), Segment.FileSize);
  Put(offsetof(Phdr, p_memsz), sizeof(Phdr::p_memsz), Segment.MemorySize);
  Put(offsetof(Phdr, p_align), sizeof(Phdr::p_align), Segment.Alignment);
}

template <typename Shdr>
void putSectionHeader(Span<Byte> Bytes, uint64_t Offset, Endianness Endian,
                      const OutputSection &Section, uint32_t NameOffset) {
  const FieldWriter Put(Bytes, Offset, Endian);
  Put(offsetof(Shdr, sh_name), sizeof(Shdr::sh_name), NameOffset);
  Put(offsetof(Shdr, sh_type), sizeof(Shdr::sh_type), Section.Type);
  Put(offsetof(Shdr, sh_flags), sizeof(Shdr::sh_flags), Section.Flags);
  Put(offsetof(Shdr, sh_addr), sizeof(Shdr::sh_addr), Section.Address);
  Put(offsetof(Shdr, sh_offset), sizeof(Shdr::sh_offset), Section.Offset);
  Put(offsetof(Shdr, sh_size), sizeof(Shdr::sh_size), Section.Size);
  Put(offsetof(Shdr, sh_link), sizeof(Shdr::sh_link), Section.Link);
  Put(offsetof(Shdr, sh_info), sizeof(Shdr::sh_info), Section.Info);
  Put(offsetof(Shdr, sh_addralign), sizeof(Shdr::sh_addralign),
      Section.Alignment);
  Put(offsetof(Shdr, sh_entsize), sizeof(Shdr::sh_entsize), Section.EntrySize);
}

template <typename Ehdr, typename Phdr, typename Shdr>
LinkExpect<void> fillImage(Span<Byte> Bytes,
                           const ELFEmissionContext &Context) {
  const auto Endian = Context.Graph.getEndianness();
  constexpr size_t MagicSize = sizeof(llvm::ELF::ElfMagic) - 1;
  std::copy_n(llvm::ELF::ElfMagic, MagicSize, Bytes.begin());
  Bytes[llvm::ELF::EI_CLASS] = static_cast<uint8_t>(
      Context.Class.Wide ? llvm::ELF::ELFCLASS64 : llvm::ELF::ELFCLASS32);
  Bytes[llvm::ELF::EI_DATA] = static_cast<uint8_t>(
      Endian == Endianness::Little ? llvm::ELF::ELFDATA2LSB
                                   : llvm::ELF::ELFDATA2MSB);
  Bytes[llvm::ELF::EI_VERSION] = static_cast<uint8_t>(llvm::ELF::EV_CURRENT);
  Bytes[llvm::ELF::EI_OSABI] = static_cast<uint8_t>(llvm::ELF::ELFOSABI_NONE);
  putFileHeader<Ehdr>(Bytes, Context);
  for (size_t I = 0; I < Context.Segments.size(); ++I) {
    putProgramHeader<Phdr>(
        Bytes, Context.Class.HeaderSize + I * Context.Class.ProgramHeaderSize,
        Endian, Context.Segments[I]);
  }
  for (size_t I = 1; I < Context.Sections.size(); ++I) {
    const auto &Section = Context.Sections[I];
    if (Section.Type != llvm::ELF::SHT_NOBITS && !Section.getBytes().empty() &&
        !copyAt(Bytes, Section.Offset, Section.getBytes())) {
      return makeDiagnosticError("ELF section content is outside output");
    }
    putSectionHeader<Shdr>(Bytes,
                           Context.SectionHeaderOffset +
                               I * Context.Class.SectionHeaderSize,
                           Endian, Section, Context.SectionNameOffsets[I]);
  }
  return {};
}

LinkExpect<void> emitELF(const ELFEmissionContext &Context, Writer &Output) {
  std::vector<Byte> Bytes(static_cast<size_t>(Context.FileSize));
  if (Context.Class.Wide) {
    EXPECTED_TRY((fillImage<llvm::ELF::Elf64_Ehdr, llvm::ELF::Elf64_Phdr,
                            llvm::ELF::Elf64_Shdr>(Bytes, Context)));
  } else {
    EXPECTED_TRY((fillImage<llvm::ELF::Elf32_Ehdr, llvm::ELF::Elf32_Phdr,
                            llvm::ELF::Elf32_Shdr>(Bytes, Context)));
  }
  return writeImage(Output, Bytes, "ELF");
}

LinkExpect<std::vector<Byte>> buildEHFrameHeader(const LinkGraph &Graph,
                                                 uint64_t HeaderAddress) {
  const auto Endian = Graph.getEndianness();
  std::vector<FDEInfo> FDEs;
  uint64_t EHAddress = UINT64_MAX;
  const Internal::SectionIndex Targets(Graph);
  for (SectionId I = 0; I < Graph.getSections().size(); ++I) {
    if (Graph.getSections()[I].Purpose != SectionPurpose::EHFrame) {
      continue;
    }
    EXPECTED_TRY(parseEHFrame(Graph, Targets, I, FDEs));
    EHAddress = std::min(EHAddress, Graph.getSections()[I].Address);
  }
  if (FDEs.empty()) {
    return makeDiagnosticError("ELF EH frame has no FDEs");
  }
  std::sort(FDEs.begin(), FDEs.end(), [](const auto &Left, const auto &Right) {
    return std::tie(Left.Function, Left.Address) <
           std::tie(Right.Function, Right.Address);
  });
  uint64_t HeaderSize = 0;
  uint64_t TableSize = 0;
  if (!checkedMul(FDEs.size(), EHFrameHeaderEntrySize, TableSize) ||
      !checkedAdd(EHFrameHeaderPrefixSize, TableSize, HeaderSize) ||
      FDEs.size() > UINT32_MAX) {
    return makeDiagnosticError("ELF EH frame header size overflows");
  }
  std::vector<Byte> Content(static_cast<size_t>(HeaderSize));
  Content[0] = EHFrameHeaderVersion;
  Content[1] = llvm::dwarf::DW_EH_PE_pcrel | llvm::dwarf::DW_EH_PE_sdata4;
  Content[2] = llvm::dwarf::DW_EH_PE_udata4;
  Content[3] = llvm::dwarf::DW_EH_PE_datarel | llvm::dwarf::DW_EH_PE_sdata4;
  int32_t Delta = 0;
  if (!getSignedDelta32(EHAddress, HeaderAddress + 4, Delta)) {
    return makeDiagnosticError("ELF EH frame pointer is out of range");
  }
  putInteger(Content, 4, static_cast<uint32_t>(Delta), 4, Endian);
  putInteger(Content, 8, FDEs.size(), 4, Endian);
  for (size_t I = 0; I < FDEs.size(); ++I) {
    const uint64_t Entry = EHFrameHeaderPrefixSize + I * EHFrameHeaderEntrySize;
    if (!getSignedDelta32(FDEs[I].Function, HeaderAddress, Delta)) {
      return makeDiagnosticError("ELF EH frame function is out of range");
    }
    putInteger(Content, Entry, static_cast<uint32_t>(Delta), 4, Endian);
    if (!getSignedDelta32(FDEs[I].Address, HeaderAddress, Delta)) {
      return makeDiagnosticError("ELF EH frame FDE is out of range");
    }
    putInteger(Content, Entry + 4, static_cast<uint32_t>(Delta), 4, Endian);
  }
  return Content;
}

struct StringTable {
  std::vector<Byte> Bytes;
  std::vector<uint32_t> Offsets;
};

bool appendString(StringTable &Table, std::string_view Value) {
  uint64_t NewSize = 0;
  if (!checkedAdd(Table.Bytes.size(), Value.size(), NewSize) ||
      !checkedAdd(NewSize, 1, NewSize) || NewSize > UINT32_MAX ||
      !fitsSizeT(NewSize)) {
    return false;
  }
  Table.Offsets.push_back(static_cast<uint32_t>(Table.Bytes.size()));
  Table.Bytes.insert(Table.Bytes.end(), Value.begin(), Value.end());
  Table.Bytes.push_back(0);
  return true;
}

LinkExpect<StringTable> buildDynamicStrings(Span<const Symbol *const> Exports) {
  StringTable Result{std::vector<Byte>(1), {}};
  for (const auto *SymbolValue : Exports) {
    if (!appendString(Result, SymbolValue->getExportedName())) {
      return makeDiagnosticError("ELF dynamic string table overflows");
    }
  }
  return Result;
}

template <typename Sym>
void putSymbol(Span<Byte> Bytes, uint64_t Offset, Endianness Endian,
               uint32_t NameOffset, uint8_t Info, uint8_t Other,
               uint16_t SectionIndex, uint64_t Address, uint64_t Size) {
  const FieldWriter Put(Bytes, Offset, Endian);
  Put(offsetof(Sym, st_name), sizeof(Sym::st_name), NameOffset);
  Put(offsetof(Sym, st_info), sizeof(Sym::st_info), Info);
  Put(offsetof(Sym, st_other), sizeof(Sym::st_other), Other);
  Put(offsetof(Sym, st_shndx), sizeof(Sym::st_shndx), SectionIndex);
  Put(offsetof(Sym, st_value), sizeof(Sym::st_value), Address);
  Put(offsetof(Sym, st_size), sizeof(Sym::st_size), Size);
}

LinkExpect<std::vector<Byte>>
buildDynamicSymbols(const LinkGraph &Graph, const ELFClass &Class,
                    Span<const Symbol *const> Exports,
                    Span<const uint32_t> NameOffsets,
                    Span<const uint32_t> GraphSectionIndices) {
  uint64_t SymbolCount = 0;
  uint64_t Size = 0;
  if (!checkedAdd(Exports.size(), 1, SymbolCount) || SymbolCount > UINT32_MAX ||
      !checkedMul(SymbolCount, Class.SymbolSize, Size) || !fitsSizeT(Size)) {
    return makeDiagnosticError("ELF dynamic symbol table overflows");
  }
  std::vector<Byte> Result(static_cast<size_t>(Size));
  for (size_t I = 0; I < Exports.size(); ++I) {
    const auto &SymbolValue = *Exports[I];
    const auto &Owner = Graph.getSections()[SymbolValue.Section];
    const uint64_t Address = (Owner.Address + SymbolValue.Offset) |
                             static_cast<uint64_t>(SymbolValue.Thumb);
    const uint8_t Type = static_cast<uint8_t>(Owner.Kind == SectionKind::Text
                                                  ? llvm::ELF::STT_FUNC
                                                  : llvm::ELF::STT_OBJECT);
    const uint8_t Info = llvm::ELF::STB_GLOBAL << 4 | Type;
    const uint8_t Other =
        static_cast<uint8_t>(SymbolValue.Protected ? llvm::ELF::STV_PROTECTED
                                                   : llvm::ELF::STV_DEFAULT);
    const uint64_t Offset = (I + 1) * Class.SymbolSize;
    const auto SectionIndex =
        static_cast<uint16_t>(GraphSectionIndices[SymbolValue.Section]);
    if (Class.Wide) {
      putSymbol<llvm::ELF::Elf64_Sym>(Result, Offset, Graph.getEndianness(),
                                      NameOffsets[I], Info, Other, SectionIndex,
                                      Address, SymbolValue.Size);
    } else {
      putSymbol<llvm::ELF::Elf32_Sym>(Result, Offset, Graph.getEndianness(),
                                      NameOffsets[I], Info, Other, SectionIndex,
                                      Address, SymbolValue.Size);
    }
  }
  return Result;
}

LinkExpect<std::vector<Byte>> buildHash(Span<const Symbol *const> Exports,
                                        uint8_t HashWordSize,
                                        Endianness Endian) {
  const uint64_t SymbolCount = Exports.size() + 1;
  const uint32_t BucketCount =
      std::max<uint32_t>(1, static_cast<uint32_t>(Exports.size()));
  uint64_t Words = 0;
  uint64_t Size = 0;
  if (!checkedAdd(HashHeaderWords, BucketCount, Words) ||
      !checkedAdd(Words, SymbolCount, Words) ||
      !checkedMul(Words, HashWordSize, Size) || !fitsSizeT(Size)) {
    return makeDiagnosticError("ELF hash table overflows");
  }
  std::vector<Byte> Result(static_cast<size_t>(Size));
  putInteger(Result, 0, BucketCount, HashWordSize, Endian);
  putInteger(Result, HashWordSize, SymbolCount, HashWordSize, Endian);
  for (size_t I = 0; I < Exports.size(); ++I) {
    const uint32_t Index = static_cast<uint32_t>(I + 1);
    const uint32_t Bucket = hash(Exports[I]->getExportedName()) % BucketCount;
    const uint64_t BucketOffset = (HashHeaderWords + Bucket) * HashWordSize;
    const auto Previous = static_cast<uint32_t>(
        getInteger(Result, BucketOffset, HashWordSize, Endian));
    putInteger(Result, BucketOffset, Index, HashWordSize, Endian);
    if (Previous != 0) {
      putInteger(Result, (HashHeaderWords + BucketCount + Index) * HashWordSize,
                 Previous, HashWordSize, Endian);
    }
  }
  return Result;
}

LinkExpect<std::vector<Byte>> buildRelocations(const LinkGraph &Graph,
                                               const ELFClass &Class) {
  const auto Endian = Graph.getEndianness();
  uint64_t Size = 0;
  if (!checkedMul(Graph.getRebases().size(), Class.RelocationSize, Size) ||
      !fitsSizeT(Size)) {
    return makeDiagnosticError("ELF dynamic relocation table overflows");
  }
  std::vector<Byte> Result(static_cast<size_t>(Size));
  for (size_t I = 0; I < Graph.getRebases().size(); ++I) {
    const auto &RebaseValue = Graph.getRebases()[I];
    const auto &TargetSection = Graph.getSections()[RebaseValue.Section];
    if ((getSectionFlags(TargetSection.Kind) & llvm::ELF::SHF_WRITE) == 0) {
      Diagnostic Diag("ELF rebase targets non-writable section");
      Diag.Section = RebaseValue.Section;
      Diag.SectionName = TargetSection.Name;
      Diag.RelocationType = RebaseValue.Type;
      Diag.Offset = RebaseValue.Offset;
      Diag.Kind = DiagnosticKind::Unsupported;
      return makeDiagnosticError(std::move(Diag));
    }
    const uint64_t Address = TargetSection.Address + RebaseValue.Offset;
    const FieldWriter Put(Result, I * Class.RelocationSize, Endian);
    if (Class.Wide) {
      using Rela = llvm::ELF::Elf64_Rela;
      Put(offsetof(Rela, r_offset), sizeof(Rela::r_offset), Address);
      Put(offsetof(Rela, r_info), sizeof(Rela::r_info),
          getRelativeType(Graph.getTarget()));
      Put(offsetof(Rela, r_addend), sizeof(Rela::r_addend),
          getInteger(TargetSection.Content, RebaseValue.Offset,
                     Class.AddressSize, Endian));
    } else {
      using Rel = llvm::ELF::Elf32_Rel;
      Put(offsetof(Rel, r_offset), sizeof(Rel::r_offset), Address);
      Put(offsetof(Rel, r_info), sizeof(Rel::r_info),
          getRelativeType(Graph.getTarget()));
    }
  }
  return Result;
}

struct DynamicTargets {
  const OutputSection &Hash;
  const OutputSection &Strings;
  const OutputSection &Symbols;
  const OutputSection &Relocations;
};

LinkExpect<std::vector<Byte>> buildDynamic(const ELFClass &Class,
                                           Endianness Endian,
                                           const DynamicTargets &Targets) {
  uint64_t Size = 0;
  if (!checkedMul(DynamicTagCount, Class.DynamicSize, Size) ||
      !fitsSizeT(Size)) {
    return makeDiagnosticError("ELF dynamic section overflows");
  }
  std::vector<Byte> Result(static_cast<size_t>(Size));
  size_t Index = 0;
  auto Add = [&](int64_t Tag, uint64_t Value) {
    const uint64_t Offset = Index++ * Class.DynamicSize;
    putInteger(Result, Offset, static_cast<uint64_t>(Tag), Class.AddressSize,
               Endian);
    putInteger(Result, Offset + Class.AddressSize, Value, Class.AddressSize,
               Endian);
  };
  Add(llvm::ELF::DT_HASH, Targets.Hash.Address);
  Add(llvm::ELF::DT_STRTAB, Targets.Strings.Address);
  Add(llvm::ELF::DT_STRSZ, Targets.Strings.Size);
  Add(llvm::ELF::DT_SYMTAB, Targets.Symbols.Address);
  Add(llvm::ELF::DT_SYMENT, Class.SymbolSize);
  Add(Class.Wide ? llvm::ELF::DT_RELA : llvm::ELF::DT_REL,
      Targets.Relocations.Address);
  Add(Class.Wide ? llvm::ELF::DT_RELASZ : llvm::ELF::DT_RELSZ,
      Targets.Relocations.Size);
  Add(Class.Wide ? llvm::ELF::DT_RELAENT : llvm::ELF::DT_RELENT,
      Class.RelocationSize);
  Add(llvm::ELF::DT_NULL, 0);
  return Result;
}

LinkExpect<StringTable>
buildSectionNames(const std::vector<OutputSection> &Sections,
                  std::string_view OwnName) {
  StringTable Result{std::vector<Byte>(1), std::vector<uint32_t>(1)};
  for (size_t I = 1; I < Sections.size(); ++I) {
    if (!appendString(Result, Sections[I].Name)) {
      return makeDiagnosticError("ELF section name table overflows");
    }
  }
  if (!appendString(Result, OwnName)) {
    return makeDiagnosticError("ELF section name table overflows");
  }
  return Result;
}

uint32_t getSegmentFlags(const OutputSection &Value) noexcept {
  return llvm::ELF::PF_R |
         ((Value.Flags & llvm::ELF::SHF_EXECINSTR) != 0 ? llvm::ELF::PF_X
                                                        : uint32_t{0}) |
         ((Value.Flags & llvm::ELF::SHF_WRITE) != 0 ? llvm::ELF::PF_W
                                                    : uint32_t{0});
}

LinkExpect<void> appendLoadSegments(std::vector<OutputSegment> &Segments,
                                    const std::vector<OutputSection> &Sections,
                                    uint64_t HeadersSize, uint64_t PageSize) {
  std::vector<const OutputSection *> Allocated;
  for (const auto &SectionValue : Sections) {
    if ((SectionValue.Flags & llvm::ELF::SHF_ALLOC) != 0 &&
        SectionValue.Size != 0) {
      Allocated.push_back(&SectionValue);
    }
  }
  std::sort(Allocated.begin(), Allocated.end(),
            [](const auto *Left, const auto *Right) {
              return std::tie(Left->Address, Left->Name) <
                     std::tie(Right->Address, Right->Name);
            });
  uint64_t PreviousRoundedEnd = 0;
  if (!checkedAlign(HeadersSize, PageSize, PreviousRoundedEnd)) {
    return makeDiagnosticError("ELF load segment end overflows");
  }
  for (size_t Begin = 0; Begin < Allocated.size();) {
    const uint32_t Flags = getSegmentFlags(*Allocated[Begin]);
    size_t End = Begin + 1;
    uint64_t Alignment = PageSize;
    const auto *First = Allocated[Begin];
    std::optional<uint64_t> FileBias;
    bool HasNOBITS = false;
    for (; End <= Allocated.size(); ++End) {
      const auto *SectionValue = Allocated[End - 1];
      const uint64_t CandidateAlignment =
          std::max(Alignment, SectionValue->Alignment);
      const uint64_t CandidateAddress =
          First->Address & ~(CandidateAlignment - 1);
      if (End - 1 != Begin &&
          (getSegmentFlags(*SectionValue) != Flags ||
           CandidateAddress < PreviousRoundedEnd ||
           (CandidateAlignment != Alignment &&
            (First->Address - First->Offset) % CandidateAlignment != 0) ||
           (HasNOBITS && SectionValue->Type != llvm::ELF::SHT_NOBITS))) {
        break;
      }
      if (SectionValue->Type != llvm::ELF::SHT_NOBITS) {
        if (SectionValue->Address < SectionValue->Offset) {
          return makeDiagnosticError("ELF section address precedes its offset");
        }
        const uint64_t Bias = SectionValue->Address - SectionValue->Offset;
        if (FileBias && *FileBias != Bias) {
          break;
        }
        FileBias = Bias;
      } else {
        HasNOBITS = true;
      }
      Alignment = CandidateAlignment;
      if (End == Allocated.size()) {
        ++End;
        break;
      }
    }
    --End;
    const bool FileBacked = First->Type != llvm::ELF::SHT_NOBITS;
    const uint64_t Address =
        FileBacked ? First->Address : First->Address & ~(Alignment - 1);
    const uint64_t Offset = FileBacked ? First->Offset : 0;
    uint64_t FileEnd = Offset;
    uint64_t MemoryEnd = Address;
    for (size_t I = Begin; I < End; ++I) {
      const auto *SectionValue = Allocated[I];
      if (I != Begin && SectionValue->Address < MemoryEnd) {
        return makeDiagnosticError("ELF sections overlap in a load segment");
      }
      MemoryEnd =
          std::max(MemoryEnd, SectionValue->Address + SectionValue->Size);
      if (SectionValue->Type != llvm::ELF::SHT_NOBITS) {
        FileEnd = std::max(FileEnd, SectionValue->Offset + SectionValue->Size);
      }
    }
    if (Offset % Alignment != Address % Alignment || FileEnd < Offset ||
        MemoryEnd < Address) {
      return makeDiagnosticError("ELF load segment is misaligned");
    }
    if ((Address & ~(PageSize - 1)) < PreviousRoundedEnd) {
      return makeDiagnosticError("ELF load segments share a page");
    }
    Segments.push_back({llvm::ELF::PT_LOAD, Flags, Offset, Address,
                        FileEnd - Offset, MemoryEnd - Address, Alignment});
    if (!checkedAlign(MemoryEnd, PageSize, PreviousRoundedEnd)) {
      return makeDiagnosticError("ELF load segment end overflows");
    }
    Begin = End;
  }
  return {};
}

LinkExpect<void> appendExidxSegment(std::vector<OutputSegment> &Segments,
                                    const std::vector<OutputSection> &Sections,
                                    uint64_t Maximum) {
  std::vector<const OutputSection *> ExidxSections;
  for (const auto &SectionValue : Sections) {
    if (SectionValue.Type == llvm::ELF::SHT_ARM_EXIDX &&
        SectionValue.Size != 0) {
      ExidxSections.push_back(&SectionValue);
    }
  }
  if (ExidxSections.empty()) {
    return {};
  }
  std::sort(ExidxSections.begin(), ExidxSections.end(),
            [](const auto *Left, const auto *Right) {
              return std::tie(Left->Address, Left->Offset) <
                     std::tie(Right->Address, Right->Offset);
            });
  const auto &First = *ExidxSections.front();
  uint64_t AddressEnd = 0;
  uint64_t FileEnd = 0;
  uint64_t Alignment = 1;
  for (size_t I = 0; I < ExidxSections.size(); ++I) {
    const auto &SectionValue = *ExidxSections[I];
    uint64_t NextAddressEnd = 0;
    uint64_t NextFileEnd = 0;
    if (!checkedBoundedAdd(SectionValue.Address, SectionValue.Size, Maximum,
                           NextAddressEnd) ||
        !checkedBoundedAdd(SectionValue.Offset, SectionValue.Size, Maximum,
                           NextFileEnd)) {
      return makeDiagnosticError("ELF ARM exception index range overflows");
    }
    if (I != 0 && ((First.Address >= First.Offset) !=
                       (SectionValue.Address >= SectionValue.Offset) ||
                   (First.Address >= First.Offset
                        ? First.Address - First.Offset !=
                              SectionValue.Address - SectionValue.Offset
                        : First.Offset - First.Address !=
                              SectionValue.Offset - SectionValue.Address) ||
                   SectionValue.Address != AddressEnd ||
                   SectionValue.Offset != FileEnd)) {
      return makeDiagnosticError("ELF ARM exception index sections are not "
                                 "contiguous");
    }
    AddressEnd = NextAddressEnd;
    FileEnd = NextFileEnd;
    Alignment = std::max(Alignment, SectionValue.Alignment);
  }
  if (First.Offset % Alignment != First.Address % Alignment) {
    return makeDiagnosticError("ELF ARM exception index segment is misaligned");
  }
  Segments.push_back({llvm::ELF::PT_ARM_EXIDX, llvm::ELF::PF_R, First.Offset,
                      First.Address, FileEnd - First.Offset,
                      AddressEnd - First.Address, Alignment});
  return {};
}

struct SegmentInputs {
  uint64_t ReservedHeaders;
  uint32_t DynamicIndex;
  uint32_t EHHeaderIndex;
};

LinkExpect<std::vector<OutputSegment>>
buildSegments(const LinkGraph &Graph, const ELFClass &Class,
              const std::vector<OutputSection> &Sections,
              const SegmentInputs &Inputs) {
  const uint64_t PageSize =
      getMaximumPageSize(ObjectFormat::ELF, Graph.getTarget());
  const uint64_t HeadersSize =
      Class.HeaderSize + Class.ProgramHeaderSize * Inputs.ReservedHeaders;
  std::vector<OutputSegment> Segments;
  Segments.push_back({llvm::ELF::PT_LOAD, llvm::ELF::PF_R, 0, 0, HeadersSize,
                      HeadersSize, PageSize});
  EXPECTED_TRY(appendLoadSegments(Segments, Sections, HeadersSize, PageSize));
  const auto &Dynamic = Sections[Inputs.DynamicIndex];
  Segments.push_back({llvm::ELF::PT_DYNAMIC, llvm::ELF::PF_R | llvm::ELF::PF_W,
                      Dynamic.Offset, Dynamic.Address, Dynamic.Size,
                      Dynamic.Size, Class.AddressSize});
  if (Inputs.EHHeaderIndex != 0) {
    const auto &Header = Sections[Inputs.EHHeaderIndex];
    Segments.push_back({llvm::ELF::PT_GNU_EH_FRAME, llvm::ELF::PF_R,
                        Header.Offset, Header.Address, Header.Size, Header.Size,
                        EHFrameHeaderAlignment});
  }
  EXPECTED_TRY(appendExidxSegment(Segments, Sections, Class.Maximum));
  Segments.push_back({llvm::ELF::PT_GNU_STACK,
                      llvm::ELF::PF_R | llvm::ELF::PF_W, 0, 0, 0, 0,
                      Class.AddressSize});
  if (Segments.size() > Inputs.ReservedHeaders ||
      Segments.size() >= ProgramHeaderEscape) {
    return makeDiagnosticError("ELF program headers exceed the reservation");
  }
  return Segments;
}

LinkExpect<void> validateWriteInput(const LinkGraph &Graph) {
  if (!Graph.isRelocated() || Graph.getFormat() != ObjectFormat::ELF) {
    return makeDiagnosticError(
        "ELF writer requires a relocated ELF link graph");
  }
  for (SectionId I = 0; I < Graph.getSections().size(); ++I) {
    const auto &SectionValue = Graph.getSections()[I];
    if (SectionValue.Purpose == SectionPurpose::ARMExidx &&
        (SectionValue.Content.size() != SectionValue.VirtualSize ||
         (SectionValue.VirtualSize != 0 &&
          SectionValue.VirtualSize % 8 != 0))) {
      return makeSectionError("invalid ARM exception index section",
                              SectionValue, I);
    }
  }
  if (!isValidELFFlags(Graph)) {
    return makeDiagnosticError("unsupported ELF flags");
  }
  for (const auto &RebaseValue : Graph.getRebases()) {
    if (!isValidRebase(Graph, RebaseValue)) {
      return makeDiagnosticError("unsupported ELF rebase");
    }
  }
  const auto Class = getELFClass(Graph.getTarget());
  uint64_t MaximumSectionCount = 0;
  if (!checkedAdd(Graph.getSections().size(), GeneratedSectionCount,
                  MaximumSectionCount) ||
      MaximumSectionCount >= llvm::ELF::SHN_LORESERVE ||
      Graph.getSymbols().size() > UINT32_MAX ||
      Graph.getRebases().size() > UINT32_MAX) {
    return makeDiagnosticError("ELF link graph has too many entries");
  }
  if (Class.Wide) {
    return {};
  }
  for (const auto &SectionValue : Graph.getSections()) {
    uint64_t End = 0;
    if (SectionValue.Address > UINT32_MAX ||
        SectionValue.FileOffset > UINT32_MAX ||
        SectionValue.VirtualSize > UINT32_MAX ||
        SectionValue.Content.size() > UINT32_MAX ||
        !checkedAdd(SectionValue.Address, SectionValue.VirtualSize, End) ||
        End > UINT32_MAX) {
      return makeDiagnosticError("ELF32 section exceeds the address space");
    }
  }
  for (const auto &SymbolValue : Graph.getSymbols()) {
    uint64_t Address = 0;
    if (SymbolValue.Size > UINT32_MAX ||
        !checkedAdd(Graph.getSections()[SymbolValue.Section].Address,
                    SymbolValue.Offset, Address) ||
        Address > UINT32_MAX) {
      return makeDiagnosticError("ELF32 symbol exceeds the address space");
    }
  }
  return {};
}

} // namespace

LinkExpect<void> addARMExidxBoundaries(LinkGraph &Graph) {
  constexpr uint32_t ExidxCantUnwind = 1;
  constexpr uint64_t ExidxEntrySize = 8;
  constexpr uint64_t ExidxAlignment = 4;
  if (Graph.getTarget() != Target::ARM ||
      Graph.getFormat() != ObjectFormat::ELF) {
    return {};
  }
  std::vector<bool> Indexed(Graph.getSections().size(), false);
  bool HasExidx = false;
  for (const auto &Value : Graph.getSections()) {
    if (Value.Purpose != SectionPurpose::ARMExidx) {
      continue;
    }
    HasExidx = true;
    if (Value.LinkedSection && *Value.LinkedSection < Indexed.size()) {
      Indexed[*Value.LinkedSection] = true;
    }
  }
  if (!HasExidx) {
    return {};
  }
  const auto AddEntry = [&](SectionId Text, uint64_t Offset,
                            std::string Name) -> LinkExpect<void> {
    std::vector<Byte> Content(ExidxEntrySize);
    putInteger(Content, 4, ExidxCantUnwind, WordPatch, Graph.getEndianness());
    Section Exidx{".ARM.exidx",
                  SectionKind::Unwind,
                  ExidxAlignment,
                  ExidxEntrySize,
                  0,
                  0,
                  std::move(Content),
                  SectionPurpose::ARMExidx};
    Exidx.LinkedSection = Text;
    EXPECTED_TRY(const SectionId ExidxId, Graph.addSection(std::move(Exidx)));
    EXPECTED_TRY(
        const SymbolId Start,
        Graph.addSymbol(Symbol{std::move(Name), Text, Offset, 0, false}));
    EXPECTED_TRY(Graph.addRelocation(
        Relocation{ExidxId, 0, llvm::ELF::R_ARM_PREL31, Start, 0, false,
                   ObjectFormat::ELF, WordPatch}));
    return {};
  };
  std::optional<SectionId> LastText;
  for (const SectionId Id :
       Internal::getSectionsOfKind(Graph, SectionKind::Text)) {
    if (Graph.getSections()[Id].VirtualSize != 0) {
      LastText = Id;
    }
  }
  const auto TextCount = static_cast<SectionId>(Graph.getSections().size());
  for (SectionId Id = 0; Id < TextCount; ++Id) {
    const auto &Text = Graph.getSections()[Id];
    if (Text.Kind != SectionKind::Text || Text.VirtualSize == 0 ||
        Indexed[Id]) {
      continue;
    }
    EXPECTED_TRY(
        AddEntry(Id, 0, fmt::format("__wasmedge_exidx_text_{}"sv, Id)));
  }
  if (LastText) {
    EXPECTED_TRY(AddEntry(*LastText, Graph.getSections()[*LastText].VirtualSize,
                          "__wasmedge_exidx_text_end"));
  }
  return {};
}

namespace {

// Move both cursors to a new virtual page. The file offset stays packed and
// keeps the same remainder as the address modulo the page size.
bool startSegment(uint64_t &Address, uint64_t &File,
                  uint64_t PageSize) noexcept {
  return checkedAlign(Address, PageSize, Address) &&
         checkedAdd(Address, File % PageSize, Address);
}

// Align both cursors for one section. The address minus the file offset
// stays a multiple of the page size and of the section alignment.
bool alignSection(uint64_t &Address, uint64_t &File, uint64_t Alignment,
                  uint64_t PageSize) noexcept {
  if (!checkedAlign(Address, Alignment, Address)) {
    return false;
  }
  if (Alignment <= PageSize) {
    return checkedAlign(File, Alignment, File);
  }
  return checkedAdd(File, (Address - File) % Alignment, File);
}

} // namespace

LinkExpect<void> ELFWriter::layout(LinkGraph &Graph) noexcept {
  try {
    if (Graph.getFormat() != ObjectFormat::ELF || Graph.isRelocated() ||
        getMachine(Graph.getTarget()) == llvm::ELF::EM_NONE ||
        Graph.getEndianness() != getExpectedEndianness(Graph.getTarget())) {
      return makeDiagnosticError("ELF layout requires an unrelocated ELF link "
                                 "graph for a supported target");
    }
    EXPECTED_TRY(Graph.validate());
    const auto Class = getELFClass(Graph.getTarget());
    const uint64_t PageSize =
        getMaximumPageSize(ObjectFormat::ELF, Graph.getTarget());
    const auto MaximumProgramHeaders = getReservedProgramHeaders(Graph);
    if (!MaximumProgramHeaders) {
      return makeDiagnosticError("ELF link graph has too many sections");
    }
    uint64_t AddressCursor = 0;
    uint64_t ProgramHeaderBytes = 0;
    if (!checkedMul(Class.ProgramHeaderSize, *MaximumProgramHeaders,
                    ProgramHeaderBytes) ||
        !checkedAdd(Class.HeaderSize, ProgramHeaderBytes, AddressCursor)) {
      return makeDiagnosticError("ELF headers exceed the address space");
    }
    uint64_t FileCursor = AddressCursor;
    constexpr std::array<SectionKind, 5> Kinds{
        SectionKind::Text, SectionKind::ReadOnly, SectionKind::Unwind,
        SectionKind::Data, SectionKind::BSS};
    std::vector<Placement> Placements(Graph.getSections().size());
    std::optional<uint64_t> PreviousFlags;
    for (const auto Kind : Kinds) {
      const auto Ordered = orderSections(Graph, Kind, Placements);
      if (Ordered.empty()) {
        continue;
      }
      if (PreviousFlags != getSectionFlags(Kind) &&
          !startSegment(AddressCursor, FileCursor, PageSize)) {
        return makeDiagnosticError("ELF segment exceeds the address space");
      }
      PreviousFlags = getSectionFlags(Kind);
      for (const SectionId Id : Ordered) {
        const auto &SectionValue = Graph.getSections()[Id];
        if (!alignSection(AddressCursor, FileCursor, SectionValue.Alignment,
                          PageSize)) {
          return makeSectionError("ELF section exceeds the address space",
                                  SectionValue, Id);
        }
        const uint64_t Address = AddressCursor;
        const uint64_t FileOffset = FileCursor;
        if (!checkedAdd(AddressCursor, SectionValue.VirtualSize,
                        AddressCursor) ||
            (Kind != SectionKind::BSS &&
             !checkedAdd(FileCursor, SectionValue.VirtualSize, FileCursor)) ||
            (!Class.Wide &&
             (Address > UINT32_MAX || FileOffset > UINT32_MAX ||
              SectionValue.VirtualSize > UINT32_MAX ||
              AddressCursor > UINT32_MAX || FileCursor > UINT32_MAX))) {
          return makeSectionError("ELF section exceeds the address space",
                                  SectionValue, Id);
        }
        Placements[Id] = {Address, FileOffset};
      }
    }
    EXPECTED_TRY(Internal::applyPlacements(Graph, Placements, 0));
    return {};
  } catch (...) {
    return makeDiagnosticError("ELF layout failed");
  }
}

LinkExpect<void> ELFWriter::write(const LinkGraph &Graph,
                                  Writer &Output) noexcept {
  try {
    EXPECTED_TRY(validateWriteInput(Graph));
    const auto Class = getELFClass(Graph.getTarget());
    const uint64_t PageSize =
        getMaximumPageSize(ObjectFormat::ELF, Graph.getTarget());
    const auto Endian = Graph.getEndianness();

    std::vector<OutputSection> Sections(1);
    std::vector<uint32_t> GraphSectionIndices(Graph.getSections().size());
    for (SectionId I = 0; I < Graph.getSections().size(); ++I) {
      const auto &Input = Graph.getSections()[I];
      GraphSectionIndices[I] = static_cast<uint32_t>(Sections.size());
      const bool ARMExidx = Input.Purpose == SectionPurpose::ARMExidx;
      OutputSection Converted;
      Converted.Name = Input.Name;
      Converted.Type = ARMExidx ? llvm::ELF::SHT_ARM_EXIDX
                       : Input.Kind == SectionKind::BSS
                           ? llvm::ELF::SHT_NOBITS
                           : llvm::ELF::SHT_PROGBITS;
      Converted.Flags = ARMExidx
                            ? llvm::ELF::SHF_ALLOC | llvm::ELF::SHF_LINK_ORDER
                            : getSectionFlags(Input.Kind);
      Converted.Address = Input.Address;
      Converted.Offset = Input.FileOffset;
      Converted.Size = Input.VirtualSize;
      Converted.Alignment = Input.Alignment;
      Converted.InputContent = Input.Content;
      Sections.push_back(std::move(Converted));
    }
    for (SectionId I = 0; I < Graph.getSections().size(); ++I) {
      const auto &Input = Graph.getSections()[I];
      if (Input.Purpose != SectionPurpose::ARMExidx) {
        continue;
      }
      if (!Input.LinkedSection) {
        return makeSectionError("ARM exception index section has no linked "
                                "section",
                                Input, I);
      }
      Sections[GraphSectionIndices[I]].Link =
          GraphSectionIndices[*Input.LinkedSection];
    }

    const auto ReservedHeaders = getReservedProgramHeaders(Graph);
    uint64_t HeadersSize = 0;
    if (!ReservedHeaders ||
        !checkedMul(Class.ProgramHeaderSize, *ReservedHeaders, HeadersSize) ||
        !checkedAdd(Class.HeaderSize, HeadersSize, HeadersSize)) {
      return makeDiagnosticError("ELF program header count overflows");
    }
    Cursor Position{HeadersSize, HeadersSize, Class.Maximum};
    for (const auto &SectionValue : Graph.getSections()) {
      if (SectionValue.Kind != SectionKind::BSS &&
          !SectionValue.Content.empty() &&
          SectionValue.FileOffset < HeadersSize) {
        return makeDiagnosticError("ELF headers overlap section content");
      }
      uint64_t AddressEnd = 0;
      uint64_t FileEnd = 0;
      if (!checkedAdd(SectionValue.Address, SectionValue.VirtualSize,
                      AddressEnd) ||
          (SectionValue.Kind != SectionKind::BSS &&
           !checkedAdd(SectionValue.FileOffset, SectionValue.VirtualSize,
                       FileEnd))) {
        return makeDiagnosticError("ELF input section end overflows");
      }
      Position.Address = std::max(Position.Address, AddressEnd);
      Position.File = std::max(Position.File, FileEnd);
    }
    if (!Position.startSegment(PageSize) ||
        !Position.align(EHFrameHeaderAlignment)) {
      return makeDiagnosticError("ELF generated sections exceed the ELF class");
    }

    uint32_t EHHeaderIndex = 0;
    if (std::any_of(Graph.getSections().begin(), Graph.getSections().end(),
                    [](const Section &Value) {
                      return Value.Purpose == SectionPurpose::EHFrame;
                    })) {
      EXPECTED_TRY(auto Header, buildEHFrameHeader(Graph, Position.Address));
      EXPECTED_TRY(EHHeaderIndex,
                   appendSection(Sections, Position,
                                 makeGeneratedSection(".eh_frame_hdr",
                                                      llvm::ELF::SHT_PROGBITS,
                                                      llvm::ELF::SHF_ALLOC,
                                                      EHFrameHeaderAlignment, 0,
                                                      std::move(Header))));
    }

    EXPECTED_TRY(auto Exports, getSortedUniqueExports(Graph));
    EXPECTED_TRY(auto DynStr, buildDynamicStrings(Exports));
    if (!Position.align(Class.AddressSize)) {
      return makeDiagnosticError("ELF .dynstr section exceeds the ELF class");
    }
    EXPECTED_TRY(
        const uint32_t DynStrIndex,
        appendSection(Sections, Position,
                      makeGeneratedSection(".dynstr", llvm::ELF::SHT_STRTAB,
                                           llvm::ELF::SHF_ALLOC, 1, 0,
                                           std::move(DynStr.Bytes))));

    if (!Position.align(Class.AddressSize)) {
      return makeDiagnosticError("ELF .dynsym section exceeds the ELF class");
    }
    EXPECTED_TRY(auto DynSym,
                 buildDynamicSymbols(Graph, Class, Exports, DynStr.Offsets,
                                     GraphSectionIndices));
    auto DynSymSection = makeGeneratedSection(
        ".dynsym", llvm::ELF::SHT_DYNSYM, llvm::ELF::SHF_ALLOC,
        Class.AddressSize, Class.SymbolSize, std::move(DynSym));
    DynSymSection.Link = DynStrIndex;
    DynSymSection.Info = 1;
    EXPECTED_TRY(const uint32_t DynSymIndex,
                 appendSection(Sections, Position, std::move(DynSymSection)));

    const uint8_t HashWordSize = getHashWordSize(Graph.getTarget());
    if (!Position.align(HashWordSize)) {
      return makeDiagnosticError("ELF .hash section exceeds the ELF class");
    }
    EXPECTED_TRY(auto Hash, buildHash(Exports, HashWordSize, Endian));
    auto HashSection =
        makeGeneratedSection(".hash", llvm::ELF::SHT_HASH, llvm::ELF::SHF_ALLOC,
                             HashWordSize, HashWordSize, std::move(Hash));
    HashSection.Link = DynSymIndex;
    EXPECTED_TRY(const uint32_t HashIndex,
                 appendSection(Sections, Position, std::move(HashSection)));

    if (!Position.align(Class.AddressSize)) {
      return makeDiagnosticError(
          "ELF relocation section exceeds the ELF class");
    }
    EXPECTED_TRY(auto Relocations, buildRelocations(Graph, Class));
    auto RelocationSection = makeGeneratedSection(
        Class.Wide ? ".rela.dyn" : ".rel.dyn",
        Class.Wide ? llvm::ELF::SHT_RELA : llvm::ELF::SHT_REL,
        llvm::ELF::SHF_ALLOC, Class.AddressSize, Class.RelocationSize,
        std::move(Relocations));
    RelocationSection.Link = DynSymIndex;
    EXPECTED_TRY(
        const uint32_t RelocationIndex,
        appendSection(Sections, Position, std::move(RelocationSection)));

    if (!Position.startSegment(PageSize)) {
      return makeDiagnosticError("ELF .dynamic section exceeds the ELF class");
    }
    const DynamicTargets Targets{Sections[HashIndex], Sections[DynStrIndex],
                                 Sections[DynSymIndex],
                                 Sections[RelocationIndex]};
    EXPECTED_TRY(auto Dynamic, buildDynamic(Class, Endian, Targets));
    auto DynamicSection = makeGeneratedSection(
        ".dynamic", llvm::ELF::SHT_DYNAMIC,
        llvm::ELF::SHF_ALLOC | llvm::ELF::SHF_WRITE, Class.AddressSize,
        Class.DynamicSize, std::move(Dynamic));
    DynamicSection.Link = DynStrIndex;
    EXPECTED_TRY(const uint32_t DynamicIndex,
                 appendSection(Sections, Position, std::move(DynamicSection)));

    constexpr std::string_view SectionNamesName = ".shstrtab";
    EXPECTED_TRY(auto SectionNames,
                 buildSectionNames(Sections, SectionNamesName));
    const auto SectionNameIndex = static_cast<uint32_t>(Sections.size());
    auto NamesSection = makeGeneratedSection(std::string(SectionNamesName),
                                             llvm::ELF::SHT_STRTAB, 0, 1, 0,
                                             std::move(SectionNames.Bytes));
    NamesSection.Offset = Position.File;
    Sections.push_back(std::move(NamesSection));
    uint64_t SectionHeaderOffset = 0;
    uint64_t SectionHeadersSize = 0;
    uint64_t FileSize = 0;
    if (!checkedBoundedAdd(Position.File, Sections.back().Size, Class.Maximum,
                           Position.File) ||
        !checkedBoundedAlign(Position.File, Class.AddressSize, Class.Maximum,
                             SectionHeaderOffset) ||
        !checkedMul(Sections.size(), Class.SectionHeaderSize,
                    SectionHeadersSize) ||
        !checkedBoundedAdd(SectionHeaderOffset, SectionHeadersSize,
                           Class.Maximum, FileSize) ||
        !fitsSizeT(FileSize)) {
      return makeDiagnosticError("ELF section headers exceed the ELF class");
    }

    const SegmentInputs Inputs{*ReservedHeaders, DynamicIndex, EHHeaderIndex};
    EXPECTED_TRY(auto Segments, buildSegments(Graph, Class, Sections, Inputs));

    return emitELF(ELFEmissionContext{Graph, Class, Sections,
                                      SectionNames.Offsets, Segments, FileSize,
                                      SectionHeaderOffset, SectionNameIndex},
                   Output);
  } catch (...) {
    return makeDiagnosticError("ELF writer failed");
  }
}

} // namespace Linker
} // namespace LLVM
} // namespace WasmEdge
