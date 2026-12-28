// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "linker/object_reader_context.h"

#include "common/fmt.h"
#include "linker/byte_io.h"
#include "linker/compact_unwind.h"
#include "linker/eh_frame.h"
#include "linker/relocation.h"

#include <llvm/BinaryFormat/MachO.h>
#include <llvm/Object/MachO.h>
#include <llvm/Support/Casting.h>

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace LLVM {
namespace Linker {

using namespace Reader;

namespace {

constexpr uint64_t CompactUnwindRecordSize = 32;
constexpr uint64_t CompactUnwindFunctionOffset = 0;
constexpr uint64_t CompactUnwindLengthOffset = 8;
constexpr uint64_t CompactUnwindEncodingOffset = 12;
constexpr uint64_t CompactUnwindPersonalityOffset = 16;
constexpr uint64_t CompactUnwindLSDAOffset = 24;

} // namespace

bool Internal::supportsMachORelocationMetadata(Target TargetValue,
                                               bool Scattered) noexcept {
  return !Scattered ||
         (TargetValue != Target::X86_64 && TargetValue != Target::AArch64);
}

bool Internal::supportsMachORelocationShape(Target TargetValue, uint32_t Type,
                                            bool PCRelative,
                                            uint8_t PatchSize) noexcept {
  const bool Word = PatchSize == WordPatch;
  const bool Pointer = PatchSize == WordPatch || PatchSize == DoubleWordPatch;
  if (TargetValue == Target::X86_64) {
    switch (Type) {
    case llvm::MachO::X86_64_RELOC_UNSIGNED:
    case llvm::MachO::X86_64_RELOC_SUBTRACTOR:
      return !PCRelative && Pointer;
    case llvm::MachO::X86_64_RELOC_SIGNED:
    case llvm::MachO::X86_64_RELOC_BRANCH:
    case llvm::MachO::X86_64_RELOC_GOT_LOAD:
    case llvm::MachO::X86_64_RELOC_GOT:
    case llvm::MachO::X86_64_RELOC_SIGNED_1:
    case llvm::MachO::X86_64_RELOC_SIGNED_2:
    case llvm::MachO::X86_64_RELOC_SIGNED_4:
    case llvm::MachO::X86_64_RELOC_TLV:
      return PCRelative && Word;
    default:
      return true;
    }
  }
  if (TargetValue == Target::AArch64) {
    switch (Type) {
    case llvm::MachO::ARM64_RELOC_UNSIGNED:
    case llvm::MachO::ARM64_RELOC_SUBTRACTOR:
      return !PCRelative && Pointer;
    case llvm::MachO::ARM64_RELOC_BRANCH26:
    case llvm::MachO::ARM64_RELOC_PAGE21:
    case llvm::MachO::ARM64_RELOC_GOT_LOAD_PAGE21:
    case llvm::MachO::ARM64_RELOC_TLVP_LOAD_PAGE21:
      return PCRelative && Word;
    case llvm::MachO::ARM64_RELOC_PAGEOFF12:
    case llvm::MachO::ARM64_RELOC_GOT_LOAD_PAGEOFF12:
    case llvm::MachO::ARM64_RELOC_TLVP_LOAD_PAGEOFF12:
      return !PCRelative && Word;
    case llvm::MachO::ARM64_RELOC_POINTER_TO_GOT:
      return PCRelative ? Word : PatchSize == DoubleWordPatch;
    default:
      return true;
    }
  }
  return true;
}

LinkExpect<void> Reader::associateRawX86MachOFDEs(LinkGraph &Graph) {
  if (Graph.getFormat() != ObjectFormat::MachO ||
      Graph.getTarget() != Target::X86_64) {
    return {};
  }
  if (std::none_of(Graph.getSections().begin(), Graph.getSections().end(),
                   [](const auto &Section) {
                     return Section.Purpose == SectionPurpose::EHFrame;
                   })) {
    return {};
  }

  std::set<std::pair<SectionId, uint64_t>> RelocatedFields;
  for (const auto &Relocation : Graph.getRelocations()) {
    RelocatedFields.emplace(Relocation.Section, Relocation.Offset);
  }

  struct AddressSymbols {
    std::optional<SymbolId> Text;
    bool HasText = false;
    bool HasNonText = false;
  };
  std::map<uint64_t, AddressSymbols> SymbolsByAddress;
  for (SymbolId Symbol = 0; Symbol < Graph.getSymbols().size(); ++Symbol) {
    const auto &Value = Graph.getSymbols()[Symbol];
    if (Value.Section >= Graph.getSections().size()) {
      continue;
    }
    const auto &TargetSection = Graph.getSections()[Value.Section];
    if (Value.Offset > UINT64_MAX - TargetSection.InputAddress) {
      return makeDiagnosticError("x86_64 Mach-O FDE symbol address overflows");
    }
    auto &Address = SymbolsByAddress[TargetSection.InputAddress + Value.Offset];
    if (TargetSection.Kind != SectionKind::Text) {
      Address.HasNonText = true;
      continue;
    }
    Address.HasText = true;
    if (!Address.Text && !isSectionSymbol(Value.Name)) {
      Address.Text = Symbol;
    }
  }

  for (SectionId Section = 0; Section < Graph.getSections().size(); ++Section) {
    const auto &EHFrame = Graph.getSections()[Section];
    if (EHFrame.Purpose != SectionPurpose::EHFrame) {
      continue;
    }
    auto Fields = findMachOEHFrameFields(EHFrame.Content, Target::X86_64);
    if (!Fields) {
      return makeDiagnosticError("malformed x86_64 Mach-O EH frame");
    }
    for (const auto Field : *Fields) {
      if (RelocatedFields.count({Section, Field}) != 0) {
        continue;
      }
      auto Delta = Internal::readSigned(EHFrame.Content, Field, DoubleWordPatch,
                                        Endianness::Little);
      if (!Delta) {
        return makeDiagnosticError(
            "cannot read x86_64 Mach-O FDE initial location");
      }
      auto Address = Internal::resolveMachOFDEAddress(0, EHFrame.InputAddress,
                                                      Field, *Delta);
      if (!Address) {
        return makeDiagnosticError(
            "x86_64 Mach-O FDE target address overflows");
      }

      const auto Symbols = SymbolsByAddress.find(*Address);
      if (Symbols == SymbolsByAddress.end() || !Symbols->second.Text) {
        if (Symbols != SymbolsByAddress.end() && Symbols->second.HasNonText &&
            !Symbols->second.HasText) {
          return makeDiagnosticError(
              "x86_64 Mach-O FDE target is not a text symbol");
        }
        return makeDiagnosticError("unresolved x86_64 Mach-O FDE target");
      }
      EXPECTED_TRY(Graph.addEHFrameReference(EHFrameReference{
          Section, static_cast<uint64_t>(Field), *Symbols->second.Text}));
    }
  }
  return {};
}

LinkExpect<MachOAddendPair> Reader::consumeAArch64MachOAddendPair(
    const llvm::object::ObjectFile &Object, Span<const Byte> Content,
    llvm::object::relocation_iterator &Relocation,
    const llvm::object::relocation_iterator &End) {
  const auto AddendMetadata =
      getRelocationMetadata(Object, *Relocation, Target::AArch64);
  if (!AddendMetadata || AddendMetadata->PatchSize != WordPatch ||
      AddendMetadata->PCRelative || AddendMetadata->External ||
      AddendMetadata->Scattered) {
    return makeDiagnosticError("malformed addend relocation metadata");
  }

  // LLVM MC and lld pair this signed 24-bit addend with BRANCH26, PAGE21, or
  // PAGEOFF12 at the same address.
  const auto *MachO = llvm::cast<llvm::object::MachOObjectFile>(&Object);
  const auto Raw = MachO->getRelocation(Relocation->getRawDataRefImpl());
  const uint32_t Payload =
      MachO->getPlainRelocationSymbolNum(Raw) & UINT32_C(0x00FFFFFF);
  int64_t Addend = static_cast<int64_t>(Payload);
  if ((Payload & UINT32_C(0x00800000)) != 0) {
    Addend -= INT64_C(1) << 24;
  }
  const uint64_t Offset = Relocation->getOffset();
  ++Relocation;
  if (Relocation == End) {
    return makeDiagnosticError(
        "AArch64 Mach-O addend relocation lacks successor");
  }
  if (Relocation->getType() > UINT32_MAX) {
    return makeDiagnosticError("relocation type is out of range");
  }
  const uint32_t Type = static_cast<uint32_t>(Relocation->getType());
  if (Type != llvm::MachO::ARM64_RELOC_BRANCH26 &&
      Type != llvm::MachO::ARM64_RELOC_PAGE21 &&
      Type != llvm::MachO::ARM64_RELOC_PAGEOFF12) {
    return makeDiagnosticError(
        "unsupported AArch64 Mach-O addend relocation successor",
        DiagnosticKind::Unsupported);
  }
  const auto Metadata =
      getRelocationMetadata(Object, *Relocation, Target::AArch64);
  const bool ExpectedPCRelative = Type != llvm::MachO::ARM64_RELOC_PAGEOFF12;
  if (!Metadata || Metadata->PatchSize != WordPatch || Metadata->Scattered ||
      !Metadata->External || Metadata->PCRelative != ExpectedPCRelative) {
    return makeDiagnosticError("malformed addend relocation successor");
  }
  if (Relocation->getOffset() != Offset) {
    return makeDiagnosticError(
        "AArch64 Mach-O addend relocation addresses differ");
  }
  const auto Embedded =
      Internal::readUnsigned(Content, Offset, WordPatch, Endianness::Little);
  if (!Embedded) {
    return makeDiagnosticError("cannot read AArch64 Mach-O addend field");
  }
  const uint32_t Instruction = static_cast<uint32_t>(*Embedded);
  const bool HasEmbeddedAddend =
      Type == llvm::MachO::ARM64_RELOC_BRANCH26
          ? (Instruction & UINT32_C(0x03FFFFFF)) != 0
      : Type == llvm::MachO::ARM64_RELOC_PAGE21
          ? (Instruction & UINT32_C(0x60FFFFE0)) != 0
          : (Instruction & UINT32_C(0x003FFC00)) != 0;
  if (HasEmbeddedAddend) {
    return makeDiagnosticError(
        "AArch64 Mach-O addend relocation conflicts with embedded addend");
  }
  return MachOAddendPair{Type, *Metadata, Addend};
}

namespace Internal {

LinkExpect<MachOBuildVersion> parseMachOBuildVersion(Span<const Byte> Command,
                                                     Endianness Endian) {
  constexpr uint64_t HeaderSize = 24;
  constexpr uint64_t ToolSize = 8;
  constexpr uint64_t CommandOffset = 0;
  constexpr uint64_t CommandSizeOffset = 4;
  constexpr uint64_t PlatformOffset = 8;
  constexpr uint64_t MinimumOSOffset = 12;
  constexpr uint64_t SDKOffset = 16;
  constexpr uint64_t ToolCountOffset = 20;
  const bool LittleEndian = Endian == Endianness::Little;
  uint32_t Type = 0;
  uint32_t CommandSize = 0;
  uint32_t Platform = 0;
  uint32_t MinimumOS = 0;
  uint32_t SDK = 0;
  uint32_t ToolCount = 0;
  if (Command.size() < HeaderSize ||
      !readInteger(Command, CommandOffset, LittleEndian, Type) ||
      !readInteger(Command, CommandSizeOffset, LittleEndian, CommandSize) ||
      !readInteger(Command, PlatformOffset, LittleEndian, Platform) ||
      !readInteger(Command, MinimumOSOffset, LittleEndian, MinimumOS) ||
      !readInteger(Command, SDKOffset, LittleEndian, SDK) ||
      !readInteger(Command, ToolCountOffset, LittleEndian, ToolCount) ||
      Type != llvm::MachO::LC_BUILD_VERSION || CommandSize != Command.size() ||
      ToolCount > (Command.size() - HeaderSize) / ToolSize ||
      HeaderSize + static_cast<uint64_t>(ToolCount) * ToolSize !=
          Command.size()) {
    return makeDiagnosticError("malformed Mach-O build version command");
  }

  MachOBuildVersion Result{Platform, MinimumOS, SDK, {}};
  Result.Tools.reserve(ToolCount);
  for (uint32_t I = 0; I < ToolCount; ++I) {
    const uint64_t Offset = HeaderSize + static_cast<uint64_t>(I) * ToolSize;
    uint32_t Tool = 0;
    uint32_t Version = 0;
    if (!readInteger(Command, Offset, LittleEndian, Tool) ||
        !readInteger(Command, Offset + 4, LittleEndian, Version)) {
      return makeDiagnosticError("malformed Mach-O build version command");
    }
    Result.Tools.push_back(MachOBuildToolVersion{Tool, Version});
  }
  return Result;
}

LinkExpect<uint64_t> resolveCompactUnwindTargetOffset(bool External,
                                                      uint64_t SectionAddress,
                                                      uint64_t SymbolOffset,
                                                      uint64_t RawAddend) {
  if (!External) {
    if (RawAddend < SectionAddress) {
      return makeDiagnosticError(
          "compact unwind local target precedes its section");
    }
    return RawAddend - SectionAddress;
  }
  if (RawAddend <= static_cast<uint64_t>(INT64_MAX)) {
    if (RawAddend > UINT64_MAX - SymbolOffset) {
      return makeDiagnosticError("compact unwind target address overflows");
    }
    return SymbolOffset + RawAddend;
  }
  const uint64_t Magnitude = UINT64_MAX - RawAddend + 1;
  if (Magnitude > SymbolOffset) {
    return makeDiagnosticError("compact unwind target address underflows");
  }
  return SymbolOffset - Magnitude;
}

LinkExpect<std::vector<DecodedCompactUnwindRecord>>
parseCompactUnwindSection(Target TargetValue, Span<const Byte> Content,
                          Span<const CompactUnwindRelocation> Relocations) {
  if (Content.size() % CompactUnwindRecordSize != 0) {
    return makeDiagnosticError("compact unwind size is not a multiple of 32");
  }
  const uint32_t ExpectedType =
      TargetValue == Target::AArch64
          ? static_cast<uint32_t>(llvm::MachO::ARM64_RELOC_UNSIGNED)
      : TargetValue == Target::X86_64
          ? static_cast<uint32_t>(llvm::MachO::X86_64_RELOC_UNSIGNED)
          : UINT32_MAX;
  std::set<uint64_t> Fields;
  for (const auto &Relocation : Relocations) {
    const uint64_t Field = Relocation.Offset % CompactUnwindRecordSize;
    if (Relocation.Offset >= Content.size() ||
        (Field != CompactUnwindFunctionOffset &&
         Field != CompactUnwindPersonalityOffset &&
         Field != CompactUnwindLSDAOffset)) {
      return makeDiagnosticError("unsupported compact unwind relocation field",
                                 DiagnosticKind::Unsupported);
    }
    if (!Fields.emplace(Relocation.Offset).second) {
      return makeDiagnosticError("duplicate compact unwind relocation field");
    }
    if (Relocation.Type != ExpectedType ||
        Relocation.PatchSize != DoubleWordPatch || Relocation.PCRelative ||
        Relocation.Scattered) {
      return makeDiagnosticError("unsupported compact unwind relocation",
                                 DiagnosticKind::Unsupported);
    }
  }

  std::vector<DecodedCompactUnwindRecord> Records;
  Records.reserve(Content.size() / CompactUnwindRecordSize);
  for (uint64_t Offset = 0; Offset < Content.size();
       Offset += CompactUnwindRecordSize) {
    if (Fields.count(Offset + CompactUnwindFunctionOffset) == 0) {
      return makeDiagnosticError(
          "compact unwind record lacks function relocation");
    }
    DecodedCompactUnwindRecord Record{};
    if (!readInteger(Content, Offset + CompactUnwindFunctionOffset, true,
                     Record.Function) ||
        !readInteger(Content, Offset + CompactUnwindLengthOffset, true,
                     Record.Length) ||
        !readInteger(Content, Offset + CompactUnwindEncodingOffset, true,
                     Record.Encoding) ||
        !readInteger(Content, Offset + CompactUnwindPersonalityOffset, true,
                     Record.Personality) ||
        !readInteger(Content, Offset + CompactUnwindLSDAOffset, true,
                     Record.LSDA)) {
      return makeDiagnosticError("cannot read compact unwind record");
    }
    if ((Record.Personality != 0 &&
         Fields.count(Offset + CompactUnwindPersonalityOffset) == 0) ||
        (Record.LSDA != 0 &&
         Fields.count(Offset + CompactUnwindLSDAOffset) == 0)) {
      return makeDiagnosticError("compact unwind target lacks relocation");
    }
    Records.push_back(Record);
  }
  return Records;
}

} // namespace Internal

LinkExpect<void> ObjectReader::ReadContext::readMachOBuildVersions() {
  const auto *MachO = llvm::dyn_cast<llvm::object::MachOObjectFile>(&Object);
  if (!MachO) {
    return {};
  }
  for (const auto &Command : MachO->load_commands()) {
    if (Command.C.cmd == llvm::MachO::LC_VERSION_MIN_MACOSX) {
      const auto VersionMin = MachO->getVersionMinLoadCommand(Command);
      if (auto Added = Graph.addMachOBuildVersion(
              MachOBuildVersion{llvm::MachO::PLATFORM_MACOS,
                                VersionMin.version,
                                VersionMin.sdk,
                                {},
                                true});
          !Added) {
        return addContext(std::move(Added.error()),
                          "cannot preserve Mach-O deployment target");
      }
      continue;
    }
    if (Command.C.cmd != llvm::MachO::LC_BUILD_VERSION) {
      continue;
    }
    const Span<const Byte> Bytes(reinterpret_cast<const Byte *>(Command.Ptr),
                                 Command.C.cmdsize);
    EXPECTED_TRY(auto Version, Internal::parseMachOBuildVersion(
                                   Bytes, Graph.getEndianness()));
    if (auto Added = Graph.addMachOBuildVersion(std::move(Version)); !Added) {
      return addContext(std::move(Added.error()),
                        "cannot preserve Mach-O build version");
    }
  }
  return {};
}

LinkExpect<void> ObjectReader::ReadContext::collectMachOFunctionSections() {
  if (!Object.isMachO()) {
    return {};
  }
  const auto *MachO = llvm::cast<llvm::object::MachOObjectFile>(&Object);
  for (const auto &InputSection : Object.sections()) {
    const uint32_t Flags =
        MachO->is64Bit()
            ? MachO->getSection64(InputSection.getRawDataRefImpl()).flags
            : MachO->getSection(InputSection.getRawDataRefImpl()).flags;
    if ((Flags & (llvm::MachO::S_ATTR_PURE_INSTRUCTIONS |
                  llvm::MachO::S_ATTR_SOME_INSTRUCTIONS)) != 0) {
      MachOFunctionSections.emplace(InputSection.getIndex());
    }
  }
  for (const auto &InputSymbol : Object.symbols()) {
    EXPECTED_TRY(const auto Type,
                 takeOr(InputSymbol.getType(), "cannot read symbol type"));
    EXPECTED_TRY(const uint32_t Flags, getSymbolFlags(InputSymbol));
    if (Type != llvm::object::SymbolRef::ST_Function &&
        (Flags & llvm::object::SymbolRef::SF_Executable) == 0) {
      continue;
    }
    EXPECTED_TRY(const auto InputSection,
                 takeOr(InputSymbol.getSection(),
                        "cannot read function symbol section"));
    if (InputSection != Object.section_end()) {
      MachOFunctionSections.emplace(InputSection->getIndex());
    }
  }
  for (const auto &InputSection : Object.sections()) {
    EXPECTED_TRY(
        const llvm::StringRef Name,
        takeOr(getSectionName(InputSection), "cannot read section name"));
    if (getSectionPurpose(Object, Name) != SectionPurpose::CompactUnwind) {
      continue;
    }
    for (const auto &Relocation : InputSection.relocations()) {
      if (Relocation.getOffset() % CompactUnwindRecordSize !=
          CompactUnwindFunctionOffset) {
        continue;
      }
      auto TargetSection = Object.section_end();
      const auto InputSymbol = Relocation.getSymbol();
      if (InputSymbol == Object.symbol_end()) {
        TargetSection = getMachORelocationSection(Relocation);
      } else {
        EXPECTED_TRY(TargetSection,
                     takeOr(InputSymbol->getSection(),
                            "cannot read compact unwind function section"));
      }
      if (TargetSection != Object.section_end()) {
        MachOFunctionSections.emplace(TargetSection->getIndex());
      }
    }
  }
  return {};
}

LinkExpect<SymbolId> ObjectReader::ReadContext::resolveCompactUnwindTarget(
    const llvm::object::RelocationRef &Relocation, uint64_t Addend) {
  const auto Metadata = getRelocationMetadata(Object, Relocation, ActualTarget);
  if (!Metadata) {
    return makeDiagnosticError("malformed compact unwind relocation");
  }
  const auto InputSymbol = Relocation.getSymbol();
  auto TargetSection = Object.section_end();
  uint64_t SymbolOffset = 0;
  if (InputSymbol == Object.symbol_end()) {
    if (!Object.isMachO()) {
      return makeDiagnosticError(
          "compact unwind relocation has no target symbol");
    }
    TargetSection = getMachORelocationSection(Relocation);
  } else {
    EXPECTED_TRY(TargetSection,
                 takeOr(InputSymbol->getSection(),
                        "cannot read compact unwind target section"));
    EXPECTED_TRY(const uint64_t Address,
                 takeOr(InputSymbol->getAddress(),
                        "cannot read compact unwind target address"));
    if (TargetSection != Object.section_end()) {
      const uint64_t Base = TargetSection->getAddress();
      if (Address < Base) {
        return makeDiagnosticError(
            "compact unwind target precedes its section");
      }
      SymbolOffset = Address - Base;
    }
  }
  if (TargetSection == Object.section_end()) {
    return makeDiagnosticError("compact unwind relocation target is undefined");
  }
  const auto GraphSection = getGraphSection(TargetSection);
  if (!GraphSection) {
    return makeDiagnosticError("compact unwind targets an unsupported section",
                               DiagnosticKind::Unsupported);
  }
  EXPECTED_TRY(const uint64_t Offset,
               Internal::resolveCompactUnwindTargetOffset(
                   Metadata->External, TargetSection->getAddress(),
                   SymbolOffset, Addend));
  if (Offset >= Graph.getSections()[*GraphSection].VirtualSize) {
    return makeDiagnosticError("compact unwind target is outside its section");
  }
  return Locations.findOrAdd(Graph, *GraphSection, Offset,
                             SectionSymbols::Exclude, preferVisibleSymbol, [&] {
                               return fmt::format("$compact_unwind.{}.{}"sv,
                                                  TargetSection->getIndex(),
                                                  Offset);
                             });
}

LinkExpect<void>
ObjectReader::ReadContext::indexDwarfFDEs(DwarfFDEIndex &Index) {
  for (const auto &EHSection : Object.sections()) {
    const auto GraphSection = SectionIds.find(EHSection.getIndex());
    if (GraphSection == SectionIds.end() ||
        Graph.getSections()[GraphSection->second].Purpose !=
            SectionPurpose::EHFrame) {
      continue;
    }
    EXPECTED_TRY(
        const llvm::StringRef EHContents,
        takeOr(EHSection.getContents(), "cannot read EH frame contents"));
    const Span<const Byte> EHBytes(
        reinterpret_cast<const Byte *>(EHContents.data()), EHContents.size());
    const size_t SectionIndex = Index.Sections.size();
    auto &Records = Index.Sections.emplace_back();
    Records.Section = GraphSection->second;
    uint64_t Cursor = 0;
    while (Cursor < EHBytes.size()) {
      uint32_t Length = 0;
      if (!readInteger(EHBytes, Cursor, true, Length) || Length == UINT32_MAX ||
          Length > EHBytes.size() - Cursor - Internal::EHFrameLengthFieldSize) {
        Records.Malformed = true;
        break;
      }
      if (Length == 0) {
        break;
      }
      uint32_t Id = 0;
      Records.FDEs.emplace(
          Cursor,
          readInteger(EHBytes, Cursor + Internal::EHFrameLengthFieldSize, true,
                      Id) &&
              Id != 0);
      Cursor += Internal::EHFrameLengthFieldSize + Length;
    }
    std::set<uint64_t> RelocatedFields;
    const auto RelocationEnd = EHSection.relocation_end();
    for (auto Current = EHSection.relocation_begin(); Current != RelocationEnd;
         ++Current) {
      const llvm::object::RelocationRef Relocation = *Current;
      const uint64_t Field = Relocation.getOffset();
      if (ActualTarget == Target::X86_64) {
        RelocatedFields.insert(Field);
      }
      if (ActualTarget == Target::AArch64 &&
          Relocation.getType() == llvm::MachO::ARM64_RELOC_UNSIGNED) {
        return makeRelocationError(
            GraphSection->second, Relocation,
            "AArch64 Mach-O EH frame unsigned relocation lacks subtractor");
      }
      const auto InputSymbol = Relocation.getSymbol();
      SectionId TargetSection = InvalidSectionId;
      uint64_t TargetOffset = 0;
      if (ActualTarget == Target::AArch64 &&
          Relocation.getType() == llvm::MachO::ARM64_RELOC_SUBTRACTOR) {
        EXPECTED_TRY(const auto Pair,
                     decodeAArch64MachOEHFramePair(GraphSection->second,
                                                   Current, RelocationEnd));
        AArch64MachOEHFramePairs.emplace_back(Relocation.getRawDataRefImpl(),
                                              Pair);
        TargetSection = Pair.TargetSection;
        TargetOffset = Pair.TargetOffset;
      } else if (ActualTarget == Target::X86_64) {
        if (Relocation.getType() == llvm::MachO::X86_64_RELOC_SUBTRACTOR) {
          continue;
        }
        const auto Metadata =
            getRelocationMetadata(Object, Relocation, ActualTarget);
        if (!Metadata) {
          continue;
        }
        const auto &EH = Graph.getSections()[GraphSection->second];
        if (InputSymbol == Object.symbol_end()) {
          const auto InputTargetSection = getMachORelocationSection(Relocation);
          const auto GraphTargetSection = getGraphSection(InputTargetSection);
          if (!GraphTargetSection) {
            continue;
          }
          EXPECTED_TRY(const auto SectionOffset,
                       resolveMachOSectionAddend(
                           EH, Relocation, InputTargetSection,
                           Graph.getSections()[*GraphTargetSection],
                           static_cast<uint32_t>(Relocation.getType()),
                           *Metadata, Metadata->PatchSize));
          if (!SectionOffset) {
            continue;
          }
          TargetSection = *GraphTargetSection;
          TargetOffset = static_cast<uint64_t>(*SectionOffset);
        } else {
          const auto Symbol = SymbolIds.find(InputSymbol->getRawDataRefImpl());
          if (Symbol == SymbolIds.end()) {
            continue;
          }
          const auto Addend =
              Internal::readSigned(EHBytes, Relocation.getOffset(),
                                   Metadata->PatchSize, Endianness::Little);
          if (!Addend) {
            continue;
          }
          const auto &Target = Graph.getSymbols()[Symbol->second];
          auto Resolved =
              Internal::resolveMachOFDEAddress(Target.Offset, 0, 0, *Addend);
          if (!Resolved) {
            return makeDiagnosticError("DWARF FDE target address overflows");
          }
          TargetSection = Target.Section;
          TargetOffset = *Resolved;
        }
      } else {
        if (InputSymbol == Object.symbol_end()) {
          continue;
        }
        const auto Symbol = SymbolIds.find(InputSymbol->getRawDataRefImpl());
        if (Symbol == SymbolIds.end()) {
          continue;
        }
        const auto &Target = Graph.getSymbols()[Symbol->second];
        TargetSection = Target.Section;
        TargetOffset = Target.Offset;
      }
      Index.ByTarget[{TargetSection, TargetOffset}].push_back(
          Index.Candidates.size());
      Index.Candidates.push_back({SectionIndex, Field});
    }
    if (ActualTarget != Target::X86_64) {
      continue;
    }
    const auto Fields = findMachOEHFrameFields(EHBytes, Target::X86_64);
    if (!Fields) {
      Records.Malformed = true;
      continue;
    }
    const uint64_t EHAddress =
        Graph.getSections()[GraphSection->second].InputAddress;
    for (const auto Field : *Fields) {
      if (RelocatedFields.count(Field) != 0) {
        continue;
      }
      const auto Delta = Internal::readSigned(EHBytes, Field, DoubleWordPatch,
                                              Endianness::Little);
      if (!Delta) {
        continue;
      }
      const auto Address =
          Internal::resolveMachOFDEAddress(0, EHAddress, Field, *Delta);
      if (!Address) {
        continue;
      }
      for (SectionId Text = 0; Text < Graph.getSections().size(); ++Text) {
        const auto &Candidate = Graph.getSections()[Text];
        if (Candidate.Kind != SectionKind::Text ||
            *Address < Candidate.InputAddress ||
            *Address - Candidate.InputAddress >= Candidate.VirtualSize) {
          continue;
        }
        Index.ByTarget[{Text, *Address - Candidate.InputAddress}].push_back(
            Index.Candidates.size());
        Index.Candidates.push_back({SectionIndex, Field});
        break;
      }
    }
  }
  return {};
}

LinkExpect<SymbolId>
ObjectReader::ReadContext::resolveDwarfFDE(SymbolId Function,
                                           uint32_t Encoding) {
  if (!Internal::isDwarfCompactUnwind(ActualTarget, Encoding)) {
    return makeDiagnosticError("compact unwind encoding is not DWARF");
  }
  if (Function >= Graph.getSymbols().size()) {
    return makeDiagnosticError("invalid DWARF compact unwind function");
  }
  const auto &FunctionSymbol = Graph.getSymbols()[Function];
  const uint32_t EncodedOffset =
      Encoding & Internal::CompactUnwindDwarfOffsetMask;
  if (!DwarfFDEs) {
    DwarfFDEs.emplace();
    if (auto Indexed = indexDwarfFDEs(*DwarfFDEs); !Indexed) {
      DwarfFDEs->Error = std::move(Indexed.error());
    }
  }
  const auto &Index = *DwarfFDEs;
  bool CanonicalCandidate = false;
  std::optional<std::pair<SectionId, uint64_t>> Match;
  const auto Candidates =
      Index.ByTarget.find({FunctionSymbol.Section, FunctionSymbol.Offset});
  if (Candidates != Index.ByTarget.end()) {
    for (const size_t Ordinal : Candidates->second) {
      const auto &Candidate = Index.Candidates[Ordinal];
      const auto &Records = Index.Sections[Candidate.Section];
      CanonicalCandidate = true;
      if (Candidate.Field < Internal::EHFrameRecordHeaderSize) {
        return makeDiagnosticError("invalid DWARF compact unwind FDE field");
      }
      const uint64_t Record =
          Candidate.Field - Internal::EHFrameRecordHeaderSize;
      const auto Boundary = Records.FDEs.find(Record);
      if (Boundary == Records.FDEs.end()) {
        if (Records.Malformed) {
          return makeDiagnosticError("malformed EH frame record");
        }
        return makeDiagnosticError("DWARF compact unwind offset is not an FDE");
      }
      if (!Boundary->second) {
        return makeDiagnosticError("invalid DWARF compact unwind FDE");
      }
      if (EncodedOffset != 0 && EncodedOffset != Record) {
        continue;
      }
      if (Match && *Match != std::pair{Records.Section, Record}) {
        return makeDiagnosticError("ambiguous DWARF compact unwind FDE");
      }
      Match = std::pair{Records.Section, Record};
    }
  }
  if (Index.Error) {
    return makeDiagnosticError(*Index.Error);
  }
  if (!Match && EncodedOffset != 0 && CanonicalCandidate) {
    return makeDiagnosticError("DWARF compact unwind FDE offset mismatch");
  }
  if (!Match) {
    return makeDiagnosticError("missing DWARF compact unwind FDE");
  }
  return Locations.findOrAdd(
      Graph, Match->first, Match->second, SectionSymbols::Include, nullptr,
      [&] { return fmt::format("$compact_unwind.fde.{}"sv, Match->second); });
}

LinkExpect<void> ObjectReader::ReadContext::readCompactUnwind() {
  if (!CompactUnwindSection) {
    return {};
  }
  auto InputSection = std::find_if(
      Object.sections().begin(), Object.sections().end(),
      [&](const auto &S) { return S.getIndex() == *CompactUnwindSection; });
  if (InputSection == Object.sections().end()) {
    return makeDiagnosticError("cannot find compact unwind section");
  }
  EXPECTED_TRY(const llvm::StringRef Contents,
               takeOr(InputSection->getContents(),
                      "cannot read compact unwind contents"));
  const Span<const Byte> Bytes(reinterpret_cast<const Byte *>(Contents.data()),
                               Contents.size());
  if (Bytes.size() % CompactUnwindRecordSize != 0) {
    return makeDiagnosticError("compact unwind size is not a multiple of 32");
  }

  std::map<uint64_t, llvm::object::RelocationRef> Relocations;
  std::vector<Internal::CompactUnwindRelocation> DecodedRelocations;
  for (const auto &Relocation : InputSection->relocations()) {
    const auto Metadata =
        getRelocationMetadata(Object, Relocation, ActualTarget);
    if (!Metadata || Relocation.getType() > UINT32_MAX) {
      return makeDiagnosticError("malformed compact unwind relocation");
    }
    DecodedRelocations.push_back(Internal::CompactUnwindRelocation{
        Relocation.getOffset(), static_cast<uint32_t>(Relocation.getType()),
        Metadata->PatchSize, Metadata->PCRelative, Metadata->External,
        Metadata->Scattered});
    Relocations.emplace(Relocation.getOffset(), Relocation);
  }
  EXPECTED_TRY(const auto Records,
               Internal::parseCompactUnwindSection(ActualTarget, Bytes,
                                                   DecodedRelocations));

  for (size_t I = 0; I < Records.size(); ++I) {
    const uint64_t Offset = I * CompactUnwindRecordSize;
    const auto &Record = Records[I];
    const auto FunctionRelocation =
        Relocations.find(Offset + CompactUnwindFunctionOffset);
    if (FunctionRelocation == Relocations.end()) {
      return makeDiagnosticError(
          "compact unwind record lacks function relocation");
    }
    EXPECTED_TRY(const SymbolId Function,
                 resolveCompactUnwindTarget(FunctionRelocation->second,
                                            Record.Function));
    const auto ResolveOptional =
        [&](uint64_t Field) -> LinkExpect<std::optional<SymbolId>> {
      const auto Relocation = Relocations.find(Offset + Field);
      if (Relocation == Relocations.end()) {
        return std::optional<SymbolId>{};
      }
      uint64_t Addend = 0;
      if (!readInteger(Bytes, Offset + Field, true, Addend)) {
        return makeDiagnosticError("cannot read compact unwind target");
      }
      EXPECTED_TRY(const SymbolId Symbol,
                   resolveCompactUnwindTarget(Relocation->second, Addend));
      return std::optional<SymbolId>{Symbol};
    };
    auto Personality = ResolveOptional(CompactUnwindPersonalityOffset);
    auto LSDA = ResolveOptional(CompactUnwindLSDAOffset);
    if (!Personality) {
      return makeDiagnosticError(std::move(Personality.error()));
    }
    if (!LSDA) {
      return makeDiagnosticError(std::move(LSDA.error()));
    }
    std::optional<SymbolId> FDE;
    if (Internal::isDwarfCompactUnwind(ActualTarget, Record.Encoding)) {
      EXPECTED_TRY(FDE, resolveDwarfFDE(Function, Record.Encoding));
    }
    EXPECTED_TRY(Graph.addCompactUnwind(CompactUnwindRecord{
        Function, Record.Length, Record.Encoding, *Personality, *LSDA, FDE}));
  }
  return {};
}

LinkExpect<ObjectReader::ReadContext::AArch64MachOEHFramePair>
ObjectReader::ReadContext::decodeAArch64MachOEHFramePair(
    SectionId Section, llvm::object::relocation_iterator &Relocation,
    const llvm::object::relocation_iterator &End) {
  const auto &Input = Graph.getSections()[Section];
  const llvm::object::RelocationRef SubtractorRelocation = *Relocation;
  const auto Fail = [&](const llvm::object::RelocationRef &Source,
                        std::string Message,
                        DiagnosticKind Kind = DiagnosticKind::Malformed) {
    return makeRelocationError(Section, Source, std::move(Message), Kind);
  };
  const auto SubtractorMetadata =
      getRelocationMetadata(Object, SubtractorRelocation, ActualTarget);
  if (!SubtractorMetadata) {
    return Fail(SubtractorRelocation, "malformed relocation metadata");
  }
  if (SubtractorMetadata->PatchSize != DoubleWordPatch ||
      SubtractorMetadata->PCRelative || !SubtractorMetadata->External ||
      SubtractorMetadata->Scattered) {
    return Fail(SubtractorRelocation,
                "malformed AArch64 Mach-O EH frame subtractor");
  }
  const uint64_t Offset = SubtractorRelocation.getOffset();
  auto CachedFields = MachOEHFrameFieldCache.find(Section);
  if (CachedFields == MachOEHFrameFieldCache.end()) {
    auto ParsedFields = findMachOEHFrameFields(Input.Content, ActualTarget);
    if (!ParsedFields) {
      return Fail(SubtractorRelocation, "malformed Mach-O EH frame");
    }
    CachedFields =
        MachOEHFrameFieldCache.emplace(Section, std::move(*ParsedFields)).first;
  }
  if (CachedFields->second.count(static_cast<size_t>(Offset)) == 0) {
    return Fail(SubtractorRelocation,
                "AArch64 Mach-O EH frame relocation is not an FDE "
                "initial-location field");
  }
  const auto SubtractorInputSymbol = SubtractorRelocation.getSymbol();
  if (SubtractorInputSymbol == Object.symbol_end()) {
    return Fail(SubtractorRelocation,
                "AArch64 Mach-O EH frame subtractor has no target symbol");
  }
  const auto Subtractor =
      SymbolIds.find(SubtractorInputSymbol->getRawDataRefImpl());
  if (Subtractor == SymbolIds.end() ||
      Graph.getSymbols()[Subtractor->second].Section != Section) {
    return Fail(SubtractorRelocation,
                "unsupported AArch64 Mach-O EH frame subtractor symbol",
                DiagnosticKind::Unsupported);
  }
  const auto &SubtractorSymbol = Graph.getSymbols()[Subtractor->second];
  if (SubtractorSymbol.Offset > Offset) {
    return Fail(SubtractorRelocation,
                "invalid AArch64 Mach-O EH frame subtractor symbol offset");
  }
  ++Relocation;
  if (Relocation == End ||
      Relocation->getType() != llvm::MachO::ARM64_RELOC_UNSIGNED) {
    return Fail(SubtractorRelocation,
                "AArch64 Mach-O EH frame subtractor is not followed by "
                "unsigned relocation");
  }
  const auto UnsignedMetadata =
      getRelocationMetadata(Object, *Relocation, ActualTarget);
  if (!UnsignedMetadata || UnsignedMetadata->PatchSize != DoubleWordPatch ||
      UnsignedMetadata->PCRelative || UnsignedMetadata->Scattered) {
    return Fail(*Relocation,
                "malformed AArch64 Mach-O EH frame unsigned relocation");
  }
  if (Relocation->getOffset() != Offset) {
    return Fail(*Relocation,
                "AArch64 Mach-O EH frame relocation pair addresses differ");
  }
  const auto UnsignedInputSymbol = Relocation->getSymbol();
  uint64_t Raw = 0;
  if (!readInteger(Input.Content, Offset, true, Raw)) {
    return Fail(*Relocation,
                "malformed AArch64 Mach-O EH frame relocation addend");
  }
  const uint64_t Delta = Offset - SubtractorSymbol.Offset;
  if (UnsignedMetadata->External) {
    if (UnsignedInputSymbol == Object.symbol_end()) {
      return Fail(*Relocation,
                  "AArch64 Mach-O EH frame unsigned relocation has no target "
                  "symbol");
    }
    const auto Symbol =
        SymbolIds.find(UnsignedInputSymbol->getRawDataRefImpl());
    if (Symbol == SymbolIds.end() || Raw != UINT64_C(0) - Delta) {
      return Fail(*Relocation,
                  "malformed AArch64 Mach-O EH frame relocation addend");
    }
    const auto &Target = Graph.getSymbols()[Symbol->second];
    return AArch64MachOEHFramePair{Offset, Target.Section, Target.Offset,
                                   Symbol->second};
  }
  const auto GraphTargetSection =
      getGraphSection(getMachORelocationSection(*Relocation));
  if (!GraphTargetSection) {
    return Fail(*Relocation,
                "AArch64 Mach-O EH frame relocation targets an unsupported "
                "section",
                DiagnosticKind::Unsupported);
  }
  auto TargetOffset = Internal::resolveMachOFDEAddress(
      0, 0, Delta, Internal::signExtend(Raw, 64));
  if (!TargetOffset) {
    return Fail(*Relocation, "DWARF FDE target address overflows");
  }
  return AArch64MachOEHFramePair{Offset, *GraphTargetSection, *TargetOffset,
                                 InvalidSymbolId};
}

LinkExpect<void> ObjectReader::ReadContext::readAArch64MachOEHFramePair(
    SectionId Section, llvm::object::relocation_iterator &Relocation,
    const llvm::object::relocation_iterator &End) {
  std::optional<AArch64MachOEHFramePair> Pair;
  if (NextAArch64MachOEHFramePair < AArch64MachOEHFramePairs.size() &&
      AArch64MachOEHFramePairs[NextAArch64MachOEHFramePair].first ==
          Relocation->getRawDataRefImpl()) {
    Pair = AArch64MachOEHFramePairs[NextAArch64MachOEHFramePair++].second;
    ++Relocation;
  } else {
    EXPECTED_TRY(Pair, decodeAArch64MachOEHFramePair(Section, Relocation, End));
  }
  SymbolId Unsigned = Pair->Symbol;
  if (Unsigned == InvalidSymbolId) {
    const auto Symbol =
        Locations.find(Graph, Pair->TargetSection, Pair->TargetOffset,
                       SectionSymbols::Exclude);
    if (!Symbol) {
      return makeRelocationError(
          Section, *Relocation,
          "AArch64 Mach-O EH frame relocation targets an unsupported symbol",
          DiagnosticKind::Unsupported);
    }
    Unsigned = *Symbol;
  }
  const auto &UnsignedSymbol = Graph.getSymbols()[Unsigned];
  if (UnsignedSymbol.Section >= Graph.getSections().size() ||
      Graph.getSections()[UnsignedSymbol.Section].Kind != SectionKind::Text) {
    return makeRelocationError(Section, *Relocation,
                               "AArch64 Mach-O EH frame relocation target is "
                               "not a function symbol",
                               DiagnosticKind::Unsupported);
  }
  if (auto Added = Graph.addEHFrameReference(
          EHFrameReference{Section, Pair->Field, Unsigned});
      !Added) {
    return addContext(std::move(Added.error()),
                      "invalid Mach-O EH frame relocation");
  }
  return {};
}

LinkExpect<std::optional<int64_t>>
ObjectReader::ReadContext::resolveMachOSectionAddend(
    const Section &Input, const llvm::object::RelocationRef &Relocation,
    llvm::object::section_iterator TargetSection, const Section &GraphTarget,
    uint32_t Type, const RelocationMetadata &Metadata,
    std::optional<uint8_t> PatchSize) {
  if (ActualTarget == Target::AArch64 &&
      (Type == llvm::MachO::ARM64_RELOC_BRANCH26 ||
       Type == llvm::MachO::ARM64_RELOC_PAGE21 ||
       Type == llvm::MachO::ARM64_RELOC_PAGEOFF12)) {
    return makeDiagnosticError(
        "unsupported non-external AArch64 Mach-O section relocation",
        DiagnosticKind::Unsupported);
  }
  if (ActualTarget == Target::X86_64 && Metadata.PCRelative) {
    uint64_t Suffix = 0;
    switch (Type) {
    case llvm::MachO::X86_64_RELOC_SIGNED:
    case llvm::MachO::X86_64_RELOC_BRANCH:
      break;
    case llvm::MachO::X86_64_RELOC_SIGNED_1:
      Suffix = 1;
      break;
    case llvm::MachO::X86_64_RELOC_SIGNED_2:
      Suffix = 2;
      break;
    case llvm::MachO::X86_64_RELOC_SIGNED_4:
      Suffix = 4;
      break;
    default:
      return makeDiagnosticError(
          "unsupported PC-relative x86_64 Mach-O section relocation "
          "type",
          DiagnosticKind::Unsupported);
    }
    const uint64_t Offset = Relocation.getOffset();
    auto Raw = Internal::readSigned(Input.Content, Offset, WordPatch,
                                    Endianness::Little);
    if (!Raw) {
      return makeDiagnosticError(
          "cannot read x86_64 Mach-O section relocation addend");
    }
    uint64_t Positive = Input.InputAddress;
    if (Offset > UINT64_MAX - Positive) {
      return makeDiagnosticError(
          "x86_64 Mach-O section relocation offset overflows");
    }
    Positive += Offset;
    if (WordPatch > UINT64_MAX - Positive) {
      return makeDiagnosticError(
          "x86_64 Mach-O section relocation offset overflows");
    }
    Positive += WordPatch;
    if (Suffix > UINT64_MAX - Positive) {
      return makeDiagnosticError(
          "x86_64 Mach-O section relocation offset overflows");
    }
    Positive += Suffix;
    uint64_t Negative = TargetSection->getAddress();
    if (*Raw >= 0) {
      const uint64_t Value = static_cast<uint64_t>(*Raw);
      if (Value > UINT64_MAX - Positive) {
        return makeDiagnosticError(
            "x86_64 Mach-O section relocation offset overflows");
      }
      Positive += Value;
    } else {
      const uint64_t Magnitude = static_cast<uint64_t>(-(*Raw + 1)) + 1;
      if (Magnitude > UINT64_MAX - Negative) {
        return makeDiagnosticError(
            "x86_64 Mach-O section relocation offset overflows");
      }
      Negative += Magnitude;
    }
    if (Positive < Negative) {
      return makeDiagnosticError(
          "x86_64 Mach-O section relocation target is negative");
    }
    const uint64_t TargetOffset = Positive - Negative;
    if (TargetOffset > static_cast<uint64_t>(INT64_MAX)) {
      return makeDiagnosticError(
          "x86_64 Mach-O section relocation offset overflows");
    }
    if (TargetOffset >= GraphTarget.VirtualSize) {
      return makeDiagnosticError(
          "x86_64 Mach-O section relocation target is outside its "
          "section");
    }
    return static_cast<int64_t>(TargetOffset);
  }
  if (PatchSize && ((ActualTarget == Target::X86_64 &&
                     Type == llvm::MachO::X86_64_RELOC_UNSIGNED) ||
                    (ActualTarget == Target::AArch64 &&
                     Type == llvm::MachO::ARM64_RELOC_UNSIGNED))) {
    const auto Raw = Internal::readUnsigned(
        Input.Content, Relocation.getOffset(), *PatchSize,
        Object.isLittleEndian() ? Endianness::Little : Endianness::Big);
    if (!Raw || *Raw < TargetSection->getAddress() ||
        *Raw - TargetSection->getAddress() > static_cast<uint64_t>(INT64_MAX)) {
      return makeDiagnosticError(
          "invalid Mach-O section relocation target offset");
    }
    const uint64_t TargetOffset = *Raw - TargetSection->getAddress();
    if (TargetOffset >= GraphTarget.VirtualSize) {
      return makeDiagnosticError(
          "Mach-O section relocation target is outside its section");
    }
    return static_cast<int64_t>(TargetOffset);
  }
  return std::optional<int64_t>{};
}

} // namespace Linker
} // namespace LLVM
} // namespace WasmEdge
