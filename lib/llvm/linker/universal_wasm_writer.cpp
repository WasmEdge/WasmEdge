// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "linker/universal_wasm_writer.h"

#include "aot/version.h"
#include "common/fmt.h"
#include "linker/architecture.h"
#include "linker/byte_io.h"
#include "linker/pe_writer.h"
#include "linker/writer.h"

#include <llvm/Support/LEB128.h>

#include <algorithm>
#include <array>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace LLVM {
namespace Linker {

namespace {

using Internal::checkedAdd;

constexpr uint8_t CustomSectionId = 0;
constexpr Byte LastCoreSectionId = 13;
constexpr unsigned MaxULEB32Length = 5;

bool overlaps(uint64_t LeftAddress, uint64_t LeftSize, uint64_t RightAddress,
              uint64_t RightSize) noexcept {
  if (LeftSize == 0 || RightSize == 0) {
    return false;
  }
  return LeftAddress <= RightAddress ? RightAddress - LeftAddress < LeftSize
                                     : LeftAddress - RightAddress < RightSize;
}

Unexpected<Diagnostic>
writeError(std::string_view Reason,
           DiagnosticKind Kind = DiagnosticKind::Malformed) {
  return makeDiagnosticError(fmt::format("universal writer: {}"sv, Reason),
                             Kind);
}

LinkExpect<void> checkEncoded(Expect<void> Result, std::string_view Action) {
  if (!Result) {
    return writeError(fmt::format("failed to {}"sv, Action),
                      DiagnosticKind::IO);
  }
  return {};
}

std::optional<AOT::SectionKind> getSectionKind(ObjectFormat Format,
                                               const Section &Value) noexcept {
  if (Value.Purpose == SectionPurpose::PData) {
    return AOT::SectionKind::Unwind;
  }
  if (Value.Purpose == SectionPurpose::EHFrame) {
    return Format == ObjectFormat::COFF ? AOT::SectionKind::Data
                                        : AOT::SectionKind::Unwind;
  }
  if (Value.Purpose == SectionPurpose::ARMExidx) {
    return AOT::SectionKind::Data;
  }
  switch (Value.Kind) {
  case SectionKind::Text:
    return AOT::SectionKind::Text;
  case SectionKind::ReadOnly:
  case SectionKind::Data:
  case SectionKind::Unwind:
    return AOT::SectionKind::Data;
  case SectionKind::BSS:
    return AOT::SectionKind::BSS;
  }
  return std::nullopt;
}

struct PDataReservation {
  std::vector<std::pair<uint64_t, uint64_t>> Ranges;
  uint64_t Address = UINT64_MAX;
  uint64_t End = 0;
  bool Present = false;
};

LinkExpect<PDataReservation> reservePData(const LinkGraph &Graph,
                                          uint64_t ImageBase) {
  PDataReservation Result;
  for (const auto &Value : Graph.getSections()) {
    if (Value.Purpose != SectionPurpose::PData) {
      continue;
    }
    uint64_t AbsoluteEnd = 0;
    if (Value.Address < ImageBase ||
        !checkedAdd(Value.Address, Value.VirtualSize, AbsoluteEnd)) {
      return writeError("PE runtime function table address overflow");
    }
    const uint64_t RelativeAddress = Value.Address - ImageBase;
    if (Value.VirtualSize != 0) {
      Result.Ranges.emplace_back(RelativeAddress, Value.VirtualSize);
    }
    Result.Address = std::min(Result.Address, RelativeAddress);
    Result.End = std::max(Result.End, AbsoluteEnd - ImageBase);
    Result.Present = true;
  }
  // Merge the ranges into sorted disjoint ones, so a lookup is a binary
  // search on their ends.
  auto &Ranges = Result.Ranges;
  std::sort(Ranges.begin(), Ranges.end());
  size_t Count = 0;
  for (size_t I = 0; I < Ranges.size(); ++I) {
    const auto [Address, Size] = Ranges[I];
    if (Count != 0 &&
        Address - Ranges[Count - 1].first <= Ranges[Count - 1].second) {
      auto &Last = Ranges[Count - 1];
      Last.second = std::max(Last.second, Address - Last.first + Size);
      continue;
    }
    Ranges[Count++] = Ranges[I];
  }
  Ranges.resize(Count);
  return Result;
}

struct OutputSections {
  std::vector<UniversalWasmSection> Sections;
  std::vector<Byte> PData;
};

uint64_t getSectionHeaderSize(uint64_t Address, uint64_t Size,
                              uint64_t ContentSize) noexcept {
  return 1 + llvm::getULEB128Size(Address) + llvm::getULEB128Size(Size) +
         llvm::getULEB128Size(ContentSize);
}

UniversalWasmSection makeOutputSection(AOT::SectionKind Kind, uint64_t Address,
                                       uint64_t Size,
                                       Span<const Byte> Content) {
  UniversalWasmSection Result{Kind, Address, Size, {}};
  if (Kind != AOT::SectionKind::BSS && !Content.empty()) {
    Result.Chunks.push_back(UniversalWasmChunk{0, Content});
  }
  return Result;
}

LinkExpect<OutputSections> buildOutputSections(const LinkGraph &Graph,
                                               uint64_t ImageBase) {
  std::vector<const Section *> Ordered;
  for (const auto &Value : Graph.getSections()) {
    if (Value.VirtualSize != 0 &&
        Value.Purpose != SectionPurpose::CompactUnwind &&
        Value.Purpose != SectionPurpose::PData) {
      Ordered.push_back(&Value);
    }
  }
  std::sort(Ordered.begin(), Ordered.end(),
            [&Graph](const auto *Left, const auto *Right) {
              const auto LeftKind = getSectionKind(Graph.getFormat(), *Left);
              const auto RightKind = getSectionKind(Graph.getFormat(), *Right);
              return std::tie(LeftKind, Left->Address, Left->Name) <
                     std::tie(RightKind, Right->Address, Right->Name);
            });
  std::vector<std::pair<uint64_t, uint64_t>> Ranges;
  Ranges.reserve(Ordered.size());
  for (const auto *Value : Ordered) {
    uint64_t End = 0;
    if (!checkedAdd(Value->Address, Value->VirtualSize, End)) {
      return writeError("section address overflow");
    }
    Ranges.emplace_back(Value->Address, End);
  }
  std::sort(Ranges.begin(), Ranges.end());
  for (size_t I = 1; I < Ranges.size(); ++I) {
    if (Ranges[I].first < Ranges[I - 1].second) {
      return writeError("section overlaps the previous output section");
    }
  }
  const auto StartsBetween = [&Ranges](uint64_t Begin, uint64_t End) {
    const auto First = std::lower_bound(
        Ranges.begin(), Ranges.end(), Begin,
        [](const auto &Range, uint64_t Value) { return Range.first < Value; });
    return First != Ranges.end() && First->first < End;
  };
  EXPECTED_TRY(auto Reserved, reservePData(Graph, ImageBase));
  const auto CrossesReserved = [&Reserved](const UniversalWasmSection &Output,
                                           uint64_t Address,
                                           uint64_t RelativeEnd) {
    if (Address < Output.Address || RelativeEnd < Output.Address) {
      return false;
    }
    const uint64_t Extent = RelativeEnd - Output.Address;
    const auto Next = std::upper_bound(
        Reserved.Ranges.begin(), Reserved.Ranges.end(), Output.Address,
        [](uint64_t Value, const auto &Range) {
          return Value - Range.first < Range.second || Value < Range.first;
        });
    return Next != Reserved.Ranges.end() &&
           overlaps(Next->first, Next->second, Output.Address, Extent);
  };
  OutputSections Output;
  auto &Result = Output.Sections;
  for (const auto *Value : Ordered) {
    const auto Kind = getSectionKind(Graph.getFormat(), *Value);
    if (!Kind) {
      return writeError("unsupported section kind");
    }
    if (Value->Content.size() > Value->VirtualSize) {
      return writeError("section content exceeds its virtual size");
    }
    uint64_t End = 0;
    if (Value->Address < ImageBase ||
        !checkedAdd(Value->Address, Value->VirtualSize, End)) {
      return writeError("section address overflow");
    }
    const uint64_t Address = Value->Address - ImageBase;
    const uint64_t RelativeEnd = End - ImageBase;
    const auto StartsSection = [&]() {
      const auto &Last = Result.back();
      if (Last.Kind != *Kind || CrossesReserved(Last, Address, RelativeEnd) ||
          StartsBetween(Last.Address + Last.Size + ImageBase, Value->Address)) {
        return true;
      }
      if (Last.Kind == AOT::SectionKind::BSS || Value->Content.empty() ||
          Address < Last.Address) {
        return false;
      }
      const uint64_t Filled = Last.Address + Last.getContentSize();
      return Address > Filled &&
             Address - Filled > getSectionHeaderSize(Address,
                                                     Value->VirtualSize,
                                                     Value->Content.size());
    };
    if (Result.empty() || StartsSection()) {
      Result.push_back(makeOutputSection(*Kind, Address, Value->VirtualSize,
                                         Value->Content));
      continue;
    }
    auto &Last = Result.back();
    if (Address < Last.Address || Last.Size > Address - Last.Address) {
      return writeError("section overlaps the previous output section");
    }
    if (Last.Kind != AOT::SectionKind::BSS && !Value->Content.empty()) {
      Last.Chunks.push_back(
          UniversalWasmChunk{Address - Last.Address, Value->Content});
    }
    if (Last.getContentSize() > std::numeric_limits<uint32_t>::max()) {
      return writeError("merged section content is too large");
    }
    Last.Size = RelativeEnd - Last.Address;
  }
  if (!Reserved.Present) {
    return Output;
  }
  if (Graph.getFormat() != ObjectFormat::COFF) {
    return writeError("PE runtime function table outside a COFF object");
  }
  auto PData = normalizePERuntimeFunctions(Graph, ImageBase);
  if (!PData) {
    auto Error = std::move(PData.error());
    Error.Message = fmt::format(
        "universal writer: PE runtime function table: {}"sv, Error.Message);
    return makeDiagnosticError(std::move(Error));
  }
  uint64_t End = 0;
  if (!checkedAdd(Reserved.Address, PData->size(), End) || End > Reserved.End) {
    return writeError("PE runtime function table exceeds its reservation");
  }
  if (std::any_of(Result.begin(), Result.end(), [&](const auto &Value) {
        return overlaps(Reserved.Address, PData->size(), Value.Address,
                        Value.Size);
      })) {
    return writeError("PE runtime function table overlaps an output section");
  }
  Output.PData = std::move(*PData);
  Result.push_back(makeOutputSection(AOT::SectionKind::Unwind, Reserved.Address,
                                     Output.PData.size(), Output.PData));
  std::sort(Result.begin(), Result.end(),
            [](const auto &Left, const auto &Right) {
              return std::tie(Left.Kind, Left.Address) <
                     std::tie(Right.Kind, Right.Address);
            });
  return Output;
}

std::optional<uint64_t> getRuntimeAddress(const LinkGraph &Graph,
                                          const Symbol &Value,
                                          uint64_t ImageBase) noexcept {
  const auto Address = Internal::getSymbolAddress(Graph, Value);
  if (!Address || *Address < ImageBase) {
    return std::nullopt;
  }
  return (*Address - ImageBase) | static_cast<uint64_t>(Value.Thumb);
}

LinkExpect<std::vector<SemanticAddress>>
collectSemanticAddresses(const LinkGraph &Graph, uint64_t ImageBase) {
  std::vector<SemanticAddress> Result;
  for (const auto &SymbolValue : Graph.getSymbols()) {
    const auto Address = getRuntimeAddress(Graph, SymbolValue, ImageBase);
    if (!Address) {
      return writeError("symbol address precedes the image base");
    }
    if (const auto Name = Internal::getSemanticSymbolName(Graph, SymbolValue)) {
      Result.push_back({*Name, *Address});
    }
  }
  return Result;
}

LinkExpect<std::vector<uint64_t>>
buildDenseTable(std::vector<std::pair<uint64_t, uint64_t>> Entries,
                std::string_view Kind, bool StartsAtZero) {
  std::sort(Entries.begin(), Entries.end());
  std::vector<uint64_t> Addresses;
  Addresses.reserve(Entries.size());
  for (size_t I = 0; I < Entries.size(); ++I) {
    const uint64_t Expected =
        (StartsAtZero ? 0 : Entries.front().first) + static_cast<uint64_t>(I);
    if (I != 0 && Entries[I].first == Entries[I - 1].first) {
      return writeError(fmt::format("duplicate {} index"sv, Kind));
    }
    if (Entries[I].first != Expected) {
      return writeError(fmt::format("missing {} table entry"sv, Kind));
    }
    Addresses.push_back(Entries[I].second);
  }
  return Addresses;
}

Expect<void> writeAddresses(Writer &Output, const UniversalWasmTables &Tables) {
  EXPECTED_TRY(Output.writeU64(Tables.Version));
  EXPECTED_TRY(Output.writeU64(Tables.Intrinsics));
  for (const auto *Table : {&Tables.Types, &Tables.Codes}) {
    EXPECTED_TRY(Output.writeU64(Table->size()));
    for (const auto Address : *Table) {
      EXPECTED_TRY(Output.writeU64(Address));
    }
  }
  return {};
}

Expect<void> writeHeader(Writer &Output, const UniversalWasmTables &Tables) {
  EXPECTED_TRY(Output.writeName("wasmedge"sv));
  EXPECTED_TRY(Output.writeU32(Tables.BinaryVersion));
  EXPECTED_TRY(Output.writeByte(static_cast<uint8_t>(AOT::kHostOSType)));
  EXPECTED_TRY(Output.writeByte(static_cast<uint8_t>(AOT::kHostArchitecture)));
  return Output.writeByte(Tables.GCCapable ? UINT8_C(1) : UINT8_C(0));
}

Expect<void> writeSections(Writer &Output,
                           Span<const UniversalWasmSection> Sections) {
  if (Sections.size() > std::numeric_limits<uint32_t>::max()) {
    return Unexpect(ErrCode::Value::IllegalPath);
  }
  EXPECTED_TRY(Output.writeU32(static_cast<uint32_t>(Sections.size())));
  for (const auto &Value : Sections) {
    const uint64_t ContentSize = Value.getContentSize();
    if (ContentSize > std::numeric_limits<uint32_t>::max()) {
      return Unexpect(ErrCode::Value::IllegalPath);
    }
    EXPECTED_TRY(Output.writeByte(static_cast<uint8_t>(Value.Kind)));
    EXPECTED_TRY(Output.writeU64(Value.Address));
    EXPECTED_TRY(Output.writeU64(Value.Size));
    EXPECTED_TRY(Output.writeU32(static_cast<uint32_t>(ContentSize)));
    uint64_t Written = 0;
    for (const auto &Chunk : Value.Chunks) {
      if (Chunk.Offset < Written) {
        return Unexpect(ErrCode::Value::IllegalPath);
      }
      EXPECTED_TRY(Output.writeZeros(Chunk.Offset - Written));
      EXPECTED_TRY(Output.write(Chunk.Bytes));
      Written = Chunk.Offset + Chunk.Bytes.size();
    }
  }
  return {};
}

Expect<void> writePayload(Writer &Output, const UniversalWasmTables &Tables,
                          Span<const UniversalWasmSection> Sections) {
  EXPECTED_TRY(writeHeader(Output, Tables));
  EXPECTED_TRY(writeAddresses(Output, Tables));
  return writeSections(Output, Sections);
}

std::string_view getObjectFormatName(ObjectFormat Format) noexcept {
  switch (Format) {
  case ObjectFormat::ELF:
    return "ELF"sv;
  case ObjectFormat::MachO:
    return "MachO"sv;
  case ObjectFormat::COFF:
    return "COFF"sv;
  }
  return "unknown"sv;
}

Unexpected<Diagnostic> makeUnsupportedRebase(const LinkGraph &Graph,
                                             const Rebase &Value) {
  Diagnostic Diag(
      fmt::format("universal writer: rebase unsupported width={} format={}"sv,
                  Value.Width, getObjectFormatName(Value.Format)));
  Diag.Section = Value.Section;
  Diag.Offset = Value.Offset;
  Diag.RelocationType = Value.Type;
  Diag.SectionName = Value.Section < Graph.getSections().size()
                         ? Graph.getSections()[Value.Section].Name
                         : "<invalid>";
  return makeDiagnosticError(std::move(Diag));
}

LinkExpect<void> validateWasmSections(Span<const Byte> Wasm) {
  constexpr std::array<Byte, 8> WasmHeader{0x00, 0x61, 0x73, 0x6D,
                                           0x01, 0x00, 0x00, 0x00};
  if (Wasm.size() < WasmHeader.size() ||
      !std::equal(WasmHeader.begin(), WasmHeader.end(), Wasm.begin())) {
    return writeError("invalid wasm header");
  }
  size_t Offset = WasmHeader.size();
  while (Offset < Wasm.size()) {
    const Byte SectionId = Wasm[Offset++];
    if (SectionId > LastCoreSectionId) {
      return writeError("invalid wasm section id");
    }
    unsigned Length = 0;
    const char *Error = nullptr;
    const uint64_t Size = llvm::decodeULEB128(
        Wasm.data() + Offset, &Length, Wasm.data() + Wasm.size(), &Error);
    if (Error || Length > MaxULEB32Length ||
        Size > std::numeric_limits<uint32_t>::max()) {
      return writeError("malformed wasm section size");
    }
    Offset += Length;
    if (Offset > Wasm.size() || Size > Wasm.size() - Offset) {
      return writeError("wasm section extends beyond the input");
    }
    Offset += Size;
  }
  return {};
}

} // namespace

LinkExpect<void> UniversalWasmWriter::write(const LinkGraph &Graph,
                                            Span<const Byte> Wasm,
                                            Writer &Result,
                                            uint32_t BinaryVersion) {
  EXPECTED_TRY(validateWasmSections(Wasm));
  const auto Arch =
      Internal::getArchitecture(Graph.getTarget(), Graph.getELFFlags());
  if (AOT::kHostOSType == AOT::OSType::Unsupported) {
    return writeError("unsupported host operating system");
  }
  if (!Arch) {
    return writeError("unsupported object architecture");
  }
  if (*Arch != AOT::kHostArchitecture) {
    return writeError("object architecture does not match the host");
  }
  if (!Graph.isRelocated()) {
    return writeError("relocations have not been applied");
  }
  if (!Graph.getRebases().empty()) {
    return makeUnsupportedRebase(Graph, Graph.getRebases().front());
  }
  if (Graph.getFormat() != ObjectFormat::COFF &&
      std::count_if(Graph.getSections().begin(), Graph.getSections().end(),
                    [](const Section &Value) {
                      return Value.Purpose == SectionPurpose::EHFrame &&
                             Value.VirtualSize != 0;
                    }) > 1) {
    return writeError("multiple eh_frame sections are not supported");
  }
  const uint64_t ImageBase = Graph.getImageBase();

  EXPECTED_TRY(const auto Symbols, collectSemanticAddresses(Graph, ImageBase));
  EXPECTED_TRY(auto Tables, buildTables(Symbols));
  Tables.BinaryVersion = BinaryVersion;
  EXPECTED_TRY(auto Output, buildOutputSections(Graph, ImageBase));
  return checkEncoded(encode(Result, Wasm, Tables, Output.Sections),
                      "write output");
}

LinkExpect<UniversalWasmTables>
UniversalWasmWriter::buildTables(Span<const SemanticAddress> Symbols) {
  UniversalWasmTables Result;
  bool HasVersion = false;
  bool HasIntrinsics = false;
  std::vector<std::pair<uint64_t, uint64_t>> Types;
  std::vector<std::pair<uint64_t, uint64_t>> Codes;
  for (const auto &[Name, Address] : Symbols) {
    const auto Semantic = AOT::semanticSymbol(Name);
    if (!Semantic) {
      continue;
    }
    if (Semantic->Index > std::numeric_limits<uint32_t>::max()) {
      return writeError(Semantic->Kind == AOT::SemanticSymbolKind::Type
                            ? "type index out of range"
                            : "code index out of range");
    }
    switch (Semantic->Kind) {
    case AOT::SemanticSymbolKind::Version:
      if (HasVersion) {
        return writeError("duplicate version symbol");
      }
      HasVersion = true;
      Result.Version = Address;
      break;
    case AOT::SemanticSymbolKind::Intrinsics:
      if (HasIntrinsics) {
        return writeError("duplicate intrinsics symbol");
      }
      HasIntrinsics = true;
      Result.Intrinsics = Address;
      break;
    case AOT::SemanticSymbolKind::GCCapable:
      if (Result.GCCapable) {
        return writeError("duplicate gc.capable symbol");
      }
      Result.GCCapable = true;
      break;
    case AOT::SemanticSymbolKind::Type:
      Types.emplace_back(Semantic->Index, Address);
      break;
    case AOT::SemanticSymbolKind::Code:
      Codes.emplace_back(Semantic->Index, Address);
      break;
    }
  }
  if (!HasVersion || !HasIntrinsics) {
    return writeError(
        fmt::format("invalid semantic symbol tables version={} intrinsics={}"sv,
                    HasVersion, HasIntrinsics));
  }
  EXPECTED_TRY(Result.Types, buildDenseTable(std::move(Types), "type", true));
  EXPECTED_TRY(Result.Codes, buildDenseTable(std::move(Codes), "code", false));
  return Result;
}

Expect<void>
UniversalWasmWriter::encode(Writer &Output, Span<const Byte> Wasm,
                            const UniversalWasmTables &Tables,
                            Span<const UniversalWasmSection> Sections) {
  uint64_t PayloadSize = 0;
  {
    Writer Counter(PayloadSize);
    EXPECTED_TRY(writePayload(Counter, Tables, Sections));
  }
  if (PayloadSize > std::numeric_limits<uint32_t>::max()) {
    return Unexpect(ErrCode::Value::IllegalPath);
  }
  EXPECTED_TRY(Output.write(Wasm));
  EXPECTED_TRY(Output.writeByte(CustomSectionId));
  EXPECTED_TRY(Output.writeU32(static_cast<uint32_t>(PayloadSize)));
  return writePayload(Output, Tables, Sections);
}

} // namespace Linker
} // namespace LLVM
} // namespace WasmEdge
