// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "linker/eh_frame.h"

#include "aot/version.h"
#include "linker/byte_io.h"

#include <llvm/Support/LEB128.h>

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string_view>
#include <utility>

namespace WasmEdge {
namespace LLVM {
namespace Linker {

namespace {

using Internal::checkedAdd;
using Internal::checkedAddSigned;
using Internal::EHFrameLengthFieldSize;
using Internal::EHFramePointerWidth;
using Internal::EHFrameRecordHeaderSize;
using Internal::getSignedDelta;
using Internal::isValidField;

auto fail() noexcept { return Unexpect(ErrCode::Value::IllegalPath); }

bool readU32(Span<const Byte> Bytes, size_t Offset, uint32_t &Value) noexcept {
  const auto Read =
      Internal::readUnsigned(Bytes, Offset, sizeof(Value), Endianness::Little);
  if (!Read) {
    return false;
  }
  Value = static_cast<uint32_t>(*Read);
  return true;
}

bool readU64(Span<const Byte> Bytes, size_t Offset, uint64_t &Value) noexcept {
  const auto Read =
      Internal::readUnsigned(Bytes, Offset, sizeof(Value), Endianness::Little);
  if (!Read) {
    return false;
  }
  Value = *Read;
  return true;
}

bool addAddressDelta(uint64_t First, uint64_t Second, uint64_t Third,
                     int64_t Delta, uint64_t &Result) noexcept {
  if (Delta < 0) {
    uint64_t Magnitude = static_cast<uint64_t>(-(Delta + 1)) + 1;
    const uint64_t FromThird = std::min(Third, Magnitude);
    Third -= FromThird;
    Magnitude -= FromThird;
    const uint64_t FromSecond = std::min(Second, Magnitude);
    Second -= FromSecond;
    Magnitude -= FromSecond;
    const uint64_t FromFirst = std::min(First, Magnitude);
    First -= FromFirst;
    Magnitude -= FromFirst;
    if (Magnitude != 0) {
      return false;
    }
    Delta = 0;
  }
  return checkedAdd(First, Second, Result) &&
         checkedAdd(Result, Third, Result) &&
         checkedAddSigned(Result, Delta, Result);
}

bool isRequiredSemanticFunction(const LinkGraph &Graph,
                                const Symbol &Symbol) noexcept {
  const auto Name = Internal::getSemanticSymbolName(Graph, Symbol);
  if (!Name) {
    return false;
  }
  const auto Semantic = AOT::semanticSymbol(*Name);
  return Semantic && (Semantic->Kind == AOT::SemanticSymbolKind::Type ||
                      Semantic->Kind == AOT::SemanticSymbolKind::Code);
}

bool expectByte(Span<const Byte> Bytes, size_t &Cursor,
                Byte Expected) noexcept {
  return Cursor < Bytes.size() && Bytes[Cursor++] == Expected;
}

// Return the end offset of the record at Offset, or std::nullopt when it is
// the zero terminator followed only by zero padding.
Expect<std::optional<size_t>> findRecordEnd(Span<const Byte> Bytes,
                                            size_t Offset) noexcept {
  constexpr uint32_t Dwarf64Marker = UINT32_MAX;
  uint32_t Length = 0;
  if (!readU32(Bytes, Offset, Length)) {
    return fail();
  }
  const size_t Body = Offset + EHFrameLengthFieldSize;
  if (Length == 0) {
    if (std::any_of(Bytes.begin() + Body, Bytes.end(),
                    [](Byte Value) { return Value != 0; })) {
      return fail();
    }
    return std::optional<size_t>{};
  }
  if (Length == Dwarf64Marker || Length > Bytes.size() - Body) {
    return fail();
  }
  return std::optional<size_t>{Body + Length};
}

Expect<void> parseCIE(Span<const Byte> Record, size_t Cursor,
                      Target Architecture) {
  if (!expectByte(Record, Cursor, Internal::EHFrameCIEVersion)) {
    return fail();
  }
  for (const char Value : Internal::EHFrameCIEAugmentation) {
    if (!expectByte(Record, Cursor, static_cast<Byte>(Value))) {
      return fail();
    }
  }
  if (!expectByte(Record, Cursor, 0)) {
    return fail();
  }
  uint64_t CodeAlignment = 0;
  int64_t DataAlignment = 0;
  uint64_t AugmentationLength = 0;
  if (!Internal::readULEB128(Record, Cursor, CodeAlignment) ||
      !Internal::readSLEB128(Record, Cursor, DataAlignment) ||
      Cursor >= Record.size()) {
    return fail();
  }
  ++Cursor;
  if (!Internal::readULEB128(Record, Cursor, AugmentationLength)) {
    return fail();
  }
  const bool ValidCodeAlignment =
      CodeAlignment == Internal::EHFrameCIECodeAlignment ||
      (Architecture == Target::AArch64 &&
       CodeAlignment == Internal::EHFrameAArch64CIECodeAlignment);
  if (!ValidCodeAlignment || DataAlignment >= 0) {
    return fail();
  }
  if (AugmentationLength != Internal::EHFrameCIEAugmentationLength ||
      !expectByte(Record, Cursor, Internal::EHFrameFDEPointerEncoding)) {
    return fail();
  }
  return {};
}

Expect<void> parseFDE(Span<const Byte> Record, size_t PCBegin) {
  const size_t PCRange = PCBegin + EHFramePointerWidth;
  if (!isValidField(Record, PCBegin, EHFramePointerWidth) ||
      !isValidField(Record, PCRange, EHFramePointerWidth)) {
    return fail();
  }
  uint64_t Range = 0;
  if (!readU64(Record, PCRange, Range) || Range == 0) {
    return fail();
  }
  size_t Cursor = PCRange + EHFramePointerWidth;
  uint64_t AugmentationLength = 0;
  if (!Internal::readULEB128(Record, Cursor, AugmentationLength) ||
      AugmentationLength != 0) {
    return fail();
  }
  return {};
}

Expect<std::set<size_t>> parse(Span<const Byte> Bytes, Target Architecture) {
  std::set<size_t> FDEFields;
  std::set<size_t> CIEs;
  size_t Offset = 0;
  while (Offset < Bytes.size()) {
    EXPECTED_TRY(const auto End, findRecordEnd(Bytes, Offset));
    if (!End) {
      break;
    }
    const auto Record = Bytes.first(*End);
    const size_t IdOffset = Offset + EHFrameLengthFieldSize;
    const size_t BodyOffset = Offset + EHFrameRecordHeaderSize;
    uint32_t Id = 0;
    if (!readU32(Record, IdOffset, Id)) {
      return fail();
    }
    if (Id == 0) {
      EXPECTED_TRY(parseCIE(Record, BodyOffset, Architecture));
      CIEs.insert(Offset);
    } else {
      if (Id > IdOffset || CIEs.count(IdOffset - Id) == 0) {
        return fail();
      }
      EXPECTED_TRY(parseFDE(Record, BodyOffset));
      FDEFields.insert(BodyOffset);
    }
    Offset = *End;
  }
  if (CIEs.empty() || FDEFields.empty()) {
    return fail();
  }
  return FDEFields;
}

} // namespace

bool Internal::readULEB128(Span<const Byte> Bytes, size_t &Offset,
                           uint64_t &Value) noexcept {
  if (Offset > Bytes.size()) {
    return false;
  }
  unsigned Length = 0;
  const char *Error = nullptr;
  Value = llvm::decodeULEB128(Bytes.data() + Offset, &Length,
                              Bytes.data() + Bytes.size(), &Error);
  Offset += Length;
  return Error == nullptr;
}

bool Internal::readSLEB128(Span<const Byte> Bytes, size_t &Offset,
                           int64_t &Value) noexcept {
  constexpr size_t MaxBytes = 10;
  uint64_t Raw = 0;
  for (size_t I = 0; I < MaxBytes; ++I) {
    if (Offset >= Bytes.size()) {
      return false;
    }
    const uint8_t Byte = Bytes[Offset++];
    const uint8_t Payload = Byte & 0x7F;
    if (I == MaxBytes - 1) {
      if ((Byte & 0x80) != 0 || (Payload != 0x00 && Payload != 0x7F)) {
        return false;
      }
      if (Payload == 0x7F) {
        Raw |= UINT64_C(1) << 63;
      }
      Value = signExtend(Raw, 64);
      return true;
    }
    const unsigned Shift = static_cast<unsigned>(I * 7);
    Raw |= static_cast<uint64_t>(Payload) << Shift;
    if ((Byte & 0x80) == 0) {
      const unsigned UsedBits = Shift + 7;
      if ((Byte & 0x40) != 0) {
        Raw |= UINT64_MAX << UsedBits;
      }
      Value = signExtend(Raw, 64);
      return true;
    }
  }
  return false;
}

namespace Internal {

std::optional<size_t> findEHFrameTerminatorOffset(Span<const Byte> Bytes) {
  size_t Offset = 0;
  while (Offset < Bytes.size()) {
    const auto End = findRecordEnd(Bytes, Offset);
    if (!End) {
      return std::nullopt;
    }
    if (!*End) {
      return Offset;
    }
    Offset = **End;
  }
  return std::nullopt;
}

Expect<int64_t> decodeSLEB128(Span<const Byte> Bytes) {
  size_t Offset = 0;
  int64_t Value = 0;
  if (!readSLEB128(Bytes, Offset, Value) || Offset != Bytes.size()) {
    return fail();
  }
  return Value;
}

Expect<uint64_t> resolveMachOFDEAddress(uint64_t LoadBase,
                                        uint64_t SectionAddress, uint64_t Field,
                                        int64_t Delta) {
  uint64_t Value = 0;
  if (!addAddressDelta(LoadBase, SectionAddress, Field, Delta, Value)) {
    return fail();
  }
  return Value;
}

} // namespace Internal

Expect<std::vector<std::pair<uint64_t, uint64_t>>>
getMachOEHFrameRanges(const LinkGraph &Graph, uint64_t LoadBase) {
  std::vector<std::pair<uint64_t, uint64_t>> Result;
  for (const auto &Section : Graph.getSections()) {
    if (Section.Purpose != SectionPurpose::EHFrame) {
      continue;
    }
    EXPECTED_TRY(const auto FDEFields,
                 parse(Section.Content, Graph.getTarget()));
    for (const auto Field : FDEFields) {
      uint64_t Raw = 0;
      uint64_t Range = 0;
      if (!readU64(Section.Content, Field, Raw) ||
          !readU64(Section.Content, Field + EHFramePointerWidth, Range)) {
        return fail();
      }
      const int64_t Delta = Internal::signExtend(Raw, 64);
      EXPECTED_TRY(auto Address, Internal::resolveMachOFDEAddress(
                                     LoadBase, Section.Address, Field, Delta));
      Result.emplace_back(Address, Range);
    }
  }
  if (Result.empty()) {
    return fail();
  }
  return Result;
}

Expect<std::set<size_t>> findMachOEHFrameFields(Span<const Byte> Bytes,
                                                Target Architecture) {
  return parse(Bytes, Architecture);
}

Expect<void> normalizeMachOEHFrame(LinkGraph &Graph) {
  if (Graph.getFormat() != ObjectFormat::MachO) {
    return {};
  }
  const auto &Sections = Graph.getSections();
  const auto &Relocations = Graph.getRelocations();
  std::vector<std::pair<SectionId, std::vector<Byte>>> Content;
  std::vector<std::set<size_t>> Fields(Sections.size());
  for (SectionId I = 0; I < Sections.size(); ++I) {
    if (Sections[I].Purpose != SectionPurpose::EHFrame) {
      continue;
    }
    Content.emplace_back(I, Sections[I].Content);
    EXPECTED_TRY(Fields[I], parse(Content.back().second, Graph.getTarget()));
  }
  if (Content.empty() && Graph.getEHFrameReferences().empty()) {
    return {};
  }
  std::set<std::pair<SectionId, uint64_t>> ReferenceFields;
  std::vector<std::vector<size_t>> SectionReferences(Sections.size());
  for (size_t K = 0; K < Graph.getEHFrameReferences().size(); ++K) {
    const auto &Reference = Graph.getEHFrameReferences()[K];
    if (Reference.Section >= Sections.size() ||
        Sections[Reference.Section].Purpose != SectionPurpose::EHFrame ||
        Reference.Symbol >= Graph.getSymbols().size() ||
        Graph.getSymbols()[Reference.Symbol].Section >= Sections.size() ||
        Fields[Reference.Section].count(
            static_cast<size_t>(Reference.Offset)) == 0 ||
        !ReferenceFields.emplace(Reference.Section, Reference.Offset).second) {
      return fail();
    }
    SectionReferences[Reference.Section].push_back(K);
  }
  std::vector<std::vector<size_t>> SectionRelocations(Sections.size());
  for (size_t J = 0; J < Relocations.size(); ++J) {
    const SectionId Owner = Relocations[J].Section;
    if (Owner < Sections.size() &&
        Sections[Owner].Purpose == SectionPurpose::EHFrame) {
      SectionRelocations[Owner].push_back(J);
    }
  }
  std::optional<std::map<uint64_t, std::pair<bool, SymbolId>>> SymbolsByAddress;
  const auto SymbolAt = [&](uint64_t Address) -> std::optional<SymbolId> {
    if (!SymbolsByAddress) {
      SymbolsByAddress.emplace();
      for (size_t Id = 0; Id < Graph.getSymbols().size(); ++Id) {
        const auto &Value = Graph.getSymbols()[Id];
        if (Value.Section >= Sections.size()) {
          continue;
        }
        const auto &Owner = Sections[Value.Section];
        const bool PastEnd = Value.Offset >= Owner.VirtualSize;
        const auto [It, Inserted] =
            SymbolsByAddress->try_emplace(Owner.InputAddress + Value.Offset,
                                          PastEnd, static_cast<SymbolId>(Id));
        if (!Inserted && It->second.first && !PastEnd) {
          It->second = {PastEnd, static_cast<SymbolId>(Id)};
        }
      }
    }
    const auto Found = SymbolsByAddress->find(Address);
    if (Found == SymbolsByAddress->end()) {
      return std::nullopt;
    }
    return Found->second.second;
  };
  std::vector<uint8_t> Remove(Relocations.size());
  std::vector<EHFrameReference> Associations;
  for (auto &[I, Bytes] : Content) {
    const auto &FDEFields = Fields[I];
    struct TargetReference {
      SymbolId Symbol;
      int64_t Addend;
    };
    std::map<size_t, TargetReference> References;
    for (const size_t K : SectionReferences[I]) {
      const auto &Entry = Graph.getEHFrameReferences()[K];
      References.emplace(Entry.Offset,
                         TargetReference{Entry.Symbol, Entry.Addend});
    }
    for (const size_t J : SectionRelocations[I]) {
      const auto &Relocation = Relocations[J];
      if (FDEFields.count(Relocation.Offset) == 0 ||
          Relocation.PatchSize != EHFramePointerWidth ||
          Relocation.Symbol >= Graph.getSymbols().size()) {
        return fail();
      }
      const auto &Symbol = Graph.getSymbols()[Relocation.Symbol];
      if (Symbol.Section >= Sections.size()) {
        return fail();
      }
      int64_t Addend = Relocation.Addend;
      if (Relocation.AddendIsImplicit) {
        const auto Raw = Internal::readSigned(
            Bytes, Relocation.Offset, EHFramePointerWidth, Endianness::Little);
        if (!Raw) {
          return fail();
        }
        Addend = *Raw;
      }
      if (!References
               .emplace(Relocation.Offset,
                        TargetReference{Relocation.Symbol, Addend})
               .second) {
        return fail();
      }
      Remove[J] = true;
      Associations.push_back(
          EHFrameReference{I, Relocation.Offset, Relocation.Symbol, Addend});
    }
    for (const auto Field : FDEFields) {
      if (References.count(Field) != 0) {
        continue;
      }
      uint64_t Raw = 0;
      if (!readU64(Bytes, Field, Raw)) {
        return fail();
      }
      uint64_t Target = 0;
      if (!addAddressDelta(Sections[I].InputAddress, Field, 0,
                           Internal::signExtend(Raw, 64), Target)) {
        return fail();
      }
      const auto Symbol = SymbolAt(Target);
      if (!Symbol) {
        return fail();
      }
      References.emplace(Field, TargetReference{*Symbol, 0});
    }
    for (const auto &[Field, Entry] : References) {
      const auto &Symbol = Graph.getSymbols()[Entry.Symbol];
      uint64_t SymbolAddress = 0;
      uint64_t FieldAddress = 0;
      int64_t Delta = 0;
      if (!checkedAdd(Sections[Symbol.Section].Address, Symbol.Offset,
                      SymbolAddress) ||
          !addAddressDelta(SymbolAddress, 0, 0, Entry.Addend, SymbolAddress) ||
          !checkedAdd(Sections[I].Address, Field, FieldAddress) ||
          !getSignedDelta(SymbolAddress, FieldAddress, Delta)) {
        return fail();
      }
      if (!Internal::writeSigned(Bytes, Field, EHFramePointerWidth,
                                 Endianness::Little, Delta)) {
        return fail();
      }
    }
    EXPECTED_TRY(parse(Bytes, Graph.getTarget()));
  }
  auto Committed = Graph.commitNormalizedEHFrame(std::move(Content), Remove,
                                                 std::move(Associations));
  if (!Committed) {
    return fail();
  }
  return {};
}

Expect<void> validateMachOEHFrameCoverage(const LinkGraph &Graph) {
  if (Graph.getFormat() != ObjectFormat::MachO) {
    return {};
  }
  std::set<uint64_t> CoveredAddresses;
  const bool HasEHFrame =
      std::any_of(Graph.getSections().begin(), Graph.getSections().end(),
                  [](const auto &Section) {
                    return Section.Purpose == SectionPurpose::EHFrame;
                  });
  if (HasEHFrame) {
    EXPECTED_TRY(auto Ranges, getMachOEHFrameRanges(Graph, 0));
    std::sort(Ranges.begin(), Ranges.end());
    uint64_t PreviousEnd = 0;
    for (const auto &[Start, Range] : Ranges) {
      const auto Text =
          std::find_if(Graph.getSections().begin(), Graph.getSections().end(),
                       [Address = Start](const auto &Section) {
                         return Section.Kind == SectionKind::Text &&
                                Address >= Section.Address &&
                                Address - Section.Address < Section.VirtualSize;
                       });
      if (Start < PreviousEnd || Text == Graph.getSections().end() ||
          Range > Text->VirtualSize - (Start - Text->Address)) {
        return fail();
      }
      PreviousEnd = Start + Range;
      CoveredAddresses.insert(Start);
    }
  }
  const bool HasUnwindInfo =
      std::any_of(Graph.getSections().begin(), Graph.getSections().end(),
                  [](const auto &Section) {
                    return Section.Purpose == SectionPurpose::UnwindInfo;
                  });
  if (HasUnwindInfo) {
    for (const auto &Record : Graph.getCompactUnwind()) {
      if (Record.Function >= Graph.getSymbols().size()) {
        return fail();
      }
      const auto &Symbol = Graph.getSymbols()[Record.Function];
      if (Symbol.Section >= Graph.getSections().size()) {
        return fail();
      }
      CoveredAddresses.insert(Graph.getSections()[Symbol.Section].Address +
                              Symbol.Offset);
    }
  }
  std::set<uint64_t> RequiredAddresses;
  for (const auto &Symbol : Graph.getSymbols()) {
    if (!isRequiredSemanticFunction(Graph, Symbol)) {
      continue;
    }
    if (Symbol.Section >= Graph.getSections().size()) {
      return fail();
    }
    uint64_t Address = 0;
    if (!checkedAdd(Graph.getSections()[Symbol.Section].Address, Symbol.Offset,
                    Address)) {
      return fail();
    }
    RequiredAddresses.insert(Address);
  }
  if (!std::includes(CoveredAddresses.begin(), CoveredAddresses.end(),
                     RequiredAddresses.begin(), RequiredAddresses.end())) {
    return fail();
  }
  return {};
}

Expect<std::vector<uint64_t>> getMachOEHFrameStarts(const LinkGraph &Graph,
                                                    uint64_t LoadBase) {
  EXPECTED_TRY(const auto Ranges, getMachOEHFrameRanges(Graph, LoadBase));
  std::vector<uint64_t> Result;
  Result.reserve(Ranges.size());
  for (const auto &Range : Ranges) {
    Result.push_back(Range.first);
  }
  return Result;
}

} // namespace Linker
} // namespace LLVM
} // namespace WasmEdge
