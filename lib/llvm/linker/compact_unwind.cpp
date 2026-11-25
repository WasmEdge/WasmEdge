// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "linker/compact_unwind.h"

#include "linker/byte_io.h"
#include "linker/eh_frame.h"
#include "linker/link_graph.h"

#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/Support/Endian.h>
#include <llvm/Support/LEB128.h>

#include <algorithm>
#include <array>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace LLVM {
namespace Linker {

namespace {

using Internal::CompactUnwindModeMask;
using llvm::support::endian::read32le;
using llvm::support::endian::write16le;
using llvm::support::endian::write32le;
using llvm::support::endian::write64le;

// Encoding masks and __unwind_info layout follow Apple's compact unwind ABI,
// as documented by compact_unwind_encoding.h and unwind.h in llvm-project.
constexpr uint32_t UnwindIsNotFunctionStart = 0x80000000;
constexpr uint32_t UnwindHasLSDA = 0x40000000;
constexpr uint32_t UnwindPersonalityMask = 0x30000000;

constexpr uint32_t UnwindAArch64ModeFrameless = 0x02000000;
constexpr uint32_t UnwindAArch64ModeFrame = 0x04000000;
constexpr uint32_t UnwindAArch64FramelessStackSizeMask = 0x00FFF000;
constexpr uint32_t UnwindAArch64FrameRegisterMask = 0x00000F1F;

constexpr uint32_t UnwindX86ModeRBPFrame = 0x01000000;
constexpr uint32_t UnwindX86ModeStackImmediate = 0x02000000;
constexpr uint32_t UnwindX86ModeStackIndirect = 0x03000000;
constexpr uint32_t UnwindX86RBPFrameRegisters = 0x00007FFF;
constexpr uint32_t UnwindX86RBPFrameOffset = 0x00FF0000;

constexpr uint32_t UnwindInfoVersion = 1;
constexpr size_t UnwindHeaderSize = 28;
constexpr size_t UnwindHeaderVersionOffset = 0;
constexpr size_t UnwindHeaderCommonEncodingsOffset = 4;
constexpr size_t UnwindHeaderCommonEncodingsCountOffset = 8;
constexpr size_t UnwindHeaderPersonalitiesOffset = 12;
constexpr size_t UnwindHeaderPersonalitiesCountOffset = 16;
constexpr size_t UnwindHeaderIndexOffset = 20;
constexpr size_t UnwindHeaderIndexCountOffset = 24;
constexpr size_t UnwindEncodingSize = 4;
constexpr size_t UnwindIndexSize = 12;
constexpr size_t UnwindIndexFunctionOffset = 0;
constexpr size_t UnwindIndexPageOffset = 4;
constexpr size_t UnwindIndexLSDAOffset = 8;
constexpr size_t UnwindLSDASize = 8;
constexpr size_t UnwindLSDAFunctionOffset = 0;
constexpr size_t UnwindLSDAOffset = 4;
constexpr size_t UnwindPageSize = 4096;
constexpr size_t UnwindPageKindOffset = 0;
constexpr size_t UnwindPageEntriesOffset = 4;
constexpr size_t UnwindPageEntryCountOffset = 6;
constexpr size_t UnwindCompressedPageEncodingsOffset = 8;
constexpr size_t UnwindCompressedPageEncodingCountOffset = 10;
constexpr size_t RegularPageHeaderSize = 8;
constexpr size_t RegularPageEntrySize = 8;
constexpr size_t RegularEntryEncodingOffset = 4;
constexpr size_t CompressedPageHeaderSize = 12;
constexpr size_t CompressedPageEntrySize = 4;
constexpr uint32_t CompressedFunctionOffsetMask = 0x00FFFFFF;
constexpr unsigned CompressedEncodingIndexShift = 24;
constexpr size_t RegularPageCapacity =
    (UnwindPageSize - RegularPageHeaderSize) / RegularPageEntrySize;
constexpr size_t MaxCommonEncodings = 127;
constexpr size_t MaxEncodingIndexes = 256;

enum class UnwindPageKind : uint32_t {
  Regular = 2,
  Compressed = 3,
};

constexpr uint32_t AArch64DwarfLR = 30;
constexpr uint32_t AArch64DwarfSP = 31;
constexpr uint32_t X86DwarfRSP = 7;
constexpr uint32_t X86DwarfReturnAddress = 16;
// Compact unwind register numbers 1-6 name RBX, R12, R13, R14, R15 and RBP.
constexpr uint32_t X86CompactRegisterRBP = 6;
constexpr uint32_t X86CompactRegisterLimit = 7;
constexpr unsigned X86FramelessStackShift = 16;

// A frameless leaf has its return address in LR (AArch64) or at SP (x86-64)
// at every instruction, so it is the only encoding that converts to DWARF.
constexpr uint32_t AArch64LeafEncoding = UnwindAArch64ModeFrameless;
constexpr uint32_t X86LeafEncoding =
    UnwindX86ModeStackImmediate | (UINT32_C(1) << X86FramelessStackShift);

auto fail() noexcept { return Unexpect(ErrCode::Value::IllegalPath); }

void append32(std::vector<Byte> &Bytes, uint32_t Value) {
  const size_t Offset = Bytes.size();
  Bytes.resize(Offset + sizeof(Value));
  write32le(Bytes.data() + Offset, Value);
}

void append64(std::vector<Byte> &Bytes, uint64_t Value) {
  const size_t Offset = Bytes.size();
  Bytes.resize(Offset + sizeof(Value));
  write64le(Bytes.data() + Offset, Value);
}

void appendSLEB(std::vector<Byte> &Bytes, int64_t Value) {
  uint8_t Encoded[16];
  const unsigned Size = llvm::encodeSLEB128(Value, Encoded);
  Bytes.insert(Bytes.end(), Encoded, Encoded + Size);
}

void appendDefCFA(std::vector<Byte> &Bytes, uint32_t Register,
                  uint64_t Offset) {
  Bytes.push_back(llvm::dwarf::DW_CFA_def_cfa);
  Internal::appendULEB128(Bytes, Register);
  Internal::appendULEB128(Bytes, Offset);
}

void finishRecord(std::vector<Byte> &Bytes, size_t Start) {
  constexpr size_t RecordAlignment = 4;
  while ((Bytes.size() - Start) % RecordAlignment != 0) {
    Bytes.push_back(0);
  }
  write32le(Bytes.data() + Start,
            static_cast<uint32_t>(Bytes.size() - Start -
                                  Internal::EHFrameLengthFieldSize));
}

bool isValidAArch64Encoding(uint32_t Encoding) {
  const uint32_t Mode = Encoding & CompactUnwindModeMask;
  if (Mode == UnwindAArch64ModeFrame) {
    return (Encoding & ~(UnwindHasLSDA | CompactUnwindModeMask |
                         UnwindAArch64FrameRegisterMask)) == 0;
  }
  return Mode == UnwindAArch64ModeFrameless &&
         (Encoding & ~(UnwindHasLSDA | CompactUnwindModeMask |
                       UnwindAArch64FramelessStackSizeMask |
                       UnwindAArch64FrameRegisterMask)) == 0;
}

bool isValidPermutation(uint32_t Count, uint32_t Permutation) {
  if (Count > 6) {
    return false;
  }
  static constexpr std::array<std::array<uint32_t, 6>, 7> Divisors{
      {{},
       {{1}},
       {{5, 1}},
       {{20, 4, 1}},
       {{60, 12, 3, 1}},
       {{120, 24, 6, 2, 1}},
       {{120, 24, 6, 2, 1, 1}}}};
  for (uint32_t I = 0; I < Count; ++I) {
    const uint32_t Divisor = Divisors[Count][I];
    if (Permutation / Divisor >= 6 - I) {
      return false;
    }
    Permutation %= Divisor;
  }
  return Permutation == 0;
}

bool isValidX86FramelessEncoding(const LinkGraph &Graph,
                                 const CompactUnwindRecord &Record) {
  constexpr uint32_t StackMask = 0x00FF0000;
  constexpr uint32_t AdjustMask = 0x0000E000;
  constexpr uint32_t CountMask = 0x00001C00;
  constexpr uint32_t PermutationMask = 0x000003FF;
  constexpr unsigned AdjustShift = 13;
  constexpr unsigned CountShift = 10;
  constexpr uint64_t PointerSize = 8;
  constexpr uint64_t Imm32Size = 4;
  constexpr std::array<Byte, 3> SubRSPImm32Prefix{{0x48, 0x81, 0xEC}};
  const uint32_t Mode = Record.Encoding & CompactUnwindModeMask;
  if ((Mode != UnwindX86ModeStackImmediate &&
       Mode != UnwindX86ModeStackIndirect) ||
      (Record.Encoding & ~(UnwindHasLSDA | CompactUnwindModeMask | StackMask |
                           AdjustMask | CountMask | PermutationMask)) != 0) {
    return false;
  }
  const uint32_t Count = (Record.Encoding & CountMask) >> CountShift;
  if (!isValidPermutation(Count, Record.Encoding & PermutationMask)) {
    return false;
  }
  uint64_t StackSize = 0;
  if (Mode == UnwindX86ModeStackImmediate) {
    if ((Record.Encoding & AdjustMask) != 0) {
      return false;
    }
    StackSize = static_cast<uint64_t>((Record.Encoding & StackMask) >>
                                      X86FramelessStackShift) *
                PointerSize;
  } else {
    const auto &Function = Graph.getSymbols()[Record.Function];
    const auto &Content = Graph.getSections()[Function.Section].Content;
    const uint64_t Immediate =
        Function.Offset +
        ((Record.Encoding & StackMask) >> X86FramelessStackShift);
    const uint64_t FunctionEnd = Function.Offset + Record.Length;
    if (FunctionEnd < Function.Offset ||
        Immediate < Function.Offset + SubRSPImm32Prefix.size() ||
        Immediate > FunctionEnd || FunctionEnd - Immediate < Imm32Size ||
        Immediate > Content.size() || Content.size() - Immediate < Imm32Size ||
        !std::equal(SubRSPImm32Prefix.begin(), SubRSPImm32Prefix.end(),
                    Content.begin() +
                        static_cast<std::ptrdiff_t>(
                            Immediate - SubRSPImm32Prefix.size()))) {
      return false;
    }
    StackSize = read32le(Content.data() + Immediate);
    const uint64_t Adjust =
        static_cast<uint64_t>((Record.Encoding & AdjustMask) >> AdjustShift) *
        PointerSize;
    if (StackSize > UINT64_MAX - Adjust) {
      return false;
    }
    StackSize += Adjust;
  }
  return StackSize >= PointerSize * (Count + 1);
}

bool isValidX86RBPEncoding(uint32_t Encoding) {
  constexpr unsigned StackOffsetShift = 16;
  constexpr unsigned RegisterSlots = 5;
  constexpr unsigned RegisterBits = 3;
  constexpr uint32_t RegisterMask = 7;
  if ((Encoding & CompactUnwindModeMask) != UnwindX86ModeRBPFrame ||
      (Encoding & ~(UnwindHasLSDA | CompactUnwindModeMask |
                    UnwindX86RBPFrameOffset | UnwindX86RBPFrameRegisters)) !=
          0) {
    return false;
  }
  const uint32_t StackOffset =
      (Encoding & UnwindX86RBPFrameOffset) >> StackOffsetShift;
  uint32_t Registers = Encoding & UnwindX86RBPFrameRegisters;
  std::set<uint32_t> Seen;
  for (unsigned Slot = 0; Slot < RegisterSlots; ++Slot) {
    const uint32_t Register = Registers & RegisterMask;
    Registers >>= RegisterBits;
    if (Register == 0) {
      continue;
    }
    if (Register >= X86CompactRegisterLimit ||
        Register == X86CompactRegisterRBP || !Seen.emplace(Register).second ||
        Slot >= StackOffset) {
      return false;
    }
  }
  return Registers == 0;
}

bool isValidEncoding(const LinkGraph &Graph,
                     const CompactUnwindRecord &Record) {
  if (Graph.getTarget() == Target::AArch64) {
    return isValidAArch64Encoding(Record.Encoding);
  }
  if ((Record.Encoding & CompactUnwindModeMask) == UnwindX86ModeRBPFrame) {
    return isValidX86RBPEncoding(Record.Encoding);
  }
  return isValidX86FramelessEncoding(Graph, Record);
}

bool appendLeafCFI(Target Architecture, uint32_t Encoding,
                   std::vector<Byte> &Bytes) {
  if (Architecture == Target::AArch64) {
    if (Encoding != AArch64LeafEncoding) {
      return false;
    }
    appendDefCFA(Bytes, AArch64DwarfSP, 0);
    Bytes.push_back(llvm::dwarf::DW_CFA_same_value);
    Internal::appendULEB128(Bytes, AArch64DwarfLR);
    return true;
  }
  if (Encoding != X86LeafEncoding) {
    return false;
  }
  constexpr uint64_t ReturnAddressSize = 8;
  appendDefCFA(Bytes, X86DwarfRSP, ReturnAddressSize);
  Bytes.push_back(
      static_cast<Byte>(llvm::dwarf::DW_CFA_offset | X86DwarfReturnAddress));
  Internal::appendULEB128(Bytes, 1);
  return true;
}

struct FDEFunctionReference {
  SectionId Section;
  uint64_t Offset;
  SymbolId Symbol;
  uint64_t Target;
};

// Visit each FDE function reference, recorded or still in a relocation. Fail
// on an unreadable addend, an offset overflow, or a false from the visitor.
template <typename Visitor>
bool forEachFDEReference(const LinkGraph &Graph, Visitor &&Visit) {
  const auto Emit = [&](SectionId Section, uint64_t Offset, SymbolId Symbol,
                        std::optional<int64_t> Addend) {
    if (Symbol >= Graph.getSymbols().size() ||
        Section >= Graph.getSections().size()) {
      return true;
    }
    if (!Addend) {
      return false;
    }
    const auto Target = Internal::resolveMachOFDEAddress(
        Graph.getSymbols()[Symbol].Offset, 0, 0, *Addend);
    if (!Target) {
      return false;
    }
    return Visit(FDEFunctionReference{Section, Offset, Symbol, *Target});
  };
  for (const auto &Reference : Graph.getEHFrameReferences()) {
    if (!Emit(Reference.Section, Reference.Offset, Reference.Symbol,
              Reference.Addend)) {
      return false;
    }
  }
  for (const auto &Relocation : Graph.getRelocations()) {
    if (Relocation.Section >= Graph.getSections().size() ||
        Graph.getSections()[Relocation.Section].Purpose !=
            SectionPurpose::EHFrame) {
      continue;
    }
    std::optional<int64_t> Addend = Relocation.Addend;
    if (Relocation.AddendIsImplicit) {
      const auto Raw = Internal::readSigned(
          Graph.getSections()[Relocation.Section].Content, Relocation.Offset,
          Relocation.PatchSize, Graph.getEndianness());
      Addend = Raw ? std::optional<int64_t>(*Raw) : std::nullopt;
    }
    if (!Emit(Relocation.Section, Relocation.Offset, Relocation.Symbol,
              Addend)) {
      return false;
    }
  }
  return true;
}

class FunctionsWithFDE {
public:
  explicit FunctionsWithFDE(const LinkGraph &Graph) : Graph(Graph) {
    Valid = forEachFDEReference(Graph, [&](const FDEFunctionReference &Value) {
      const auto &Content = Graph.getSections()[Value.Section].Content;
      const auto Range = Internal::readUnsigned(
          Content, Value.Offset + Internal::EHFramePointerWidth,
          Internal::EHFramePointerWidth, Graph.getEndianness());
      Starts.emplace_back(Graph.getSymbols()[Value.Symbol].Section,
                          Value.Target, Range ? *Range : 0);
      return true;
    });
    std::sort(Starts.begin(), Starts.end());
  }

  bool isValid() const noexcept { return Valid; }

  std::optional<uint64_t> getRange(SymbolId Function) const {
    if (Function >= Graph.getSymbols().size()) {
      return std::nullopt;
    }
    const auto &Value = Graph.getSymbols()[Function];
    const auto Match = std::lower_bound(
        Starts.begin(), Starts.end(),
        std::make_tuple(Value.Section, Value.Offset, uint64_t{0}));
    if (Match == Starts.end() || std::get<0>(*Match) != Value.Section ||
        std::get<1>(*Match) != Value.Offset) {
      return std::nullopt;
    }
    return std::get<2>(*Match);
  }

private:
  const LinkGraph &Graph;
  std::vector<std::tuple<SectionId, uint64_t, uint64_t>> Starts;
  bool Valid = true;
};

class FDEAssociations {
public:
  explicit FDEAssociations(const LinkGraph &Graph) noexcept : Graph(Graph) {}

  bool contains(const CompactUnwindRecord &Record) {
    if (!Record.FDE || *Record.FDE >= Graph.getSymbols().size() ||
        Record.Function >= Graph.getSymbols().size()) {
      return false;
    }
    if (!Built) {
      build();
    }
    if (!Valid) {
      return false;
    }
    const auto &FDE = Graph.getSymbols()[*Record.FDE];
    const auto &Function = Graph.getSymbols()[Record.Function];
    return std::binary_search(
        Keys.begin(), Keys.end(),
        Key{FDE.Section, FDE.Offset + Internal::EHFrameRecordHeaderSize,
            Function.Section, Function.Offset});
  }

private:
  using Key = std::tuple<SectionId, uint64_t, SectionId, uint64_t>;

  void build() {
    Valid = forEachFDEReference(Graph, [&](const FDEFunctionReference &Value) {
      Keys.emplace_back(Value.Section, Value.Offset,
                        Graph.getSymbols()[Value.Symbol].Section, Value.Target);
      return true;
    });
    std::sort(Keys.begin(), Keys.end());
    Keys.erase(std::unique(Keys.begin(), Keys.end()), Keys.end());
    Built = true;
  }

  const LinkGraph &Graph;
  std::vector<Key> Keys;
  bool Built = false;
  bool Valid = true;
};

bool fdeCoversRecord(const LinkGraph &Graph,
                     const CompactUnwindRecord &Record) noexcept {
  const auto &FDE = Graph.getSymbols()[*Record.FDE];
  if (FDE.Section >= Graph.getSections().size()) {
    return false;
  }
  const auto &Content = Graph.getSections()[FDE.Section].Content;
  const uint64_t Field = FDE.Offset + Internal::EHFrameRecordHeaderSize +
                         Internal::EHFramePointerWidth;
  if (Field < FDE.Offset || Field > Content.size() ||
      Content.size() - Field < Internal::EHFramePointerWidth) {
    return false;
  }
  return llvm::support::endian::read64le(Content.data() + Field) >=
         Record.Length;
}

bool isValidCompactUnwindHeader(const LinkGraph &Graph,
                                const CompactUnwindRecord &Record,
                                bool AllowLSDA, FDEAssociations &Associations) {
  const bool HasLSDA = (Record.Encoding & UnwindHasLSDA) != 0;
  if (Record.Function >= Graph.getSymbols().size() || Record.Personality ||
      (Record.Encoding & (UnwindIsNotFunctionStart | UnwindPersonalityMask)) !=
          0 ||
      HasLSDA != static_cast<bool>(Record.LSDA) || (HasLSDA && !AllowLSDA)) {
    return false;
  }
  return !Internal::isDwarfCompactUnwind(Graph.getTarget(), Record.Encoding) ||
         (Associations.contains(Record) && fdeCoversRecord(Graph, Record));
}

bool isValidCompactUnwindRecord(const LinkGraph &Graph,
                                const CompactUnwindRecord &Record,
                                FDEAssociations &Associations) {
  if (!isValidCompactUnwindHeader(Graph, Record, true, Associations)) {
    return false;
  }
  if (Internal::isDwarfCompactUnwind(Graph.getTarget(), Record.Encoding)) {
    return true;
  }
  return !Record.FDE && isValidEncoding(Graph, Record);
}

bool findCanonicalEHFrameSection(const LinkGraph &Graph, SectionId &Result) {
  bool Found = false;
  for (SectionId I = 0; I < Graph.getSections().size(); ++I) {
    const auto &Section = Graph.getSections()[I];
    if (Section.Purpose != SectionPurpose::EHFrame) {
      continue;
    }
    if (Found || Section.Name != "__eh_frame") {
      return false;
    }
    Found = true;
    Result = I;
  }
  return Found;
}

std::optional<uint64_t> getSymbolAddress(const LinkGraph &Graph, SymbolId Id) {
  return Internal::getSymbolAddress(Graph, Graph.getSymbols()[Id]);
}

struct NativeRecord {
  uint64_t Address;
  uint32_t Length;
  uint32_t Encoding;
  std::optional<uint64_t> LSDA;
};

struct NativePage {
  UnwindPageKind Kind;
  size_t Begin;
  size_t Count;
  std::vector<uint32_t> LocalEncodings;
  std::map<uint32_t, uint8_t> EncodingIndexes;
};

struct NativeLayout {
  size_t ReservedCommonCount = 0;
  size_t ReservedPageCount = 0;
  size_t LSDACount = 0;
  std::vector<NativeRecord> Records;
  std::vector<uint32_t> CommonEncodings;
  std::map<uint32_t, uint8_t> CommonIndexes;
  std::vector<NativePage> Pages;
};

Expect<std::vector<NativeRecord>>
mergeAdjacentRecords(const LinkGraph &Graph,
                     std::vector<NativeRecord> Records) {
  std::sort(Records.begin(), Records.end(),
            [](const auto &L, const auto &R) { return L.Address < R.Address; });
  std::vector<NativeRecord> Merged;
  for (const auto &Record : Records) {
    if (!Merged.empty()) {
      const auto &Previous = Merged.back();
      const bool StackIndirect = Graph.getTarget() == Target::X86_64 &&
                                 (Record.Encoding & CompactUnwindModeMask) ==
                                     UnwindX86ModeStackIndirect;
      if (Previous.Address <= UINT64_MAX - Previous.Length &&
          Previous.Address + Previous.Length == Record.Address &&
          Previous.Encoding == Record.Encoding && !Previous.LSDA &&
          !Record.LSDA &&
          !Internal::isDwarfCompactUnwind(Graph.getTarget(), Record.Encoding) &&
          !StackIndirect) {
        if (Record.Length > UINT32_MAX - Merged.back().Length) {
          return fail();
        }
        Merged.back().Length += Record.Length;
        continue;
      }
    }
    Merged.push_back(Record);
  }
  std::vector<NativeRecord> Result;
  Result.reserve(Merged.size() * 2);
  for (const auto &Record : Merged) {
    if (!Result.empty()) {
      const auto &Previous = Result.back();
      if (Previous.Address > UINT64_MAX - Previous.Length) {
        return fail();
      }
      const uint64_t End = Previous.Address + Previous.Length;
      if (End < Record.Address) {
        if (Record.Address - End > UINT32_MAX) {
          return fail();
        }
        Result.push_back({End, static_cast<uint32_t>(Record.Address - End), 0,
                          std::nullopt});
      }
    }
    Result.push_back(Record);
  }
  return Result;
}

void assignCommonEncodings(NativeLayout &Layout) {
  std::map<uint32_t, size_t> Frequencies;
  for (const auto &Record : Layout.Records) {
    ++Frequencies[Record.Encoding];
  }
  std::vector<std::pair<uint32_t, size_t>> Ordered(Frequencies.begin(),
                                                   Frequencies.end());
  std::sort(Ordered.begin(), Ordered.end(), [](const auto &L, const auto &R) {
    return std::tie(L.second, L.first) > std::tie(R.second, R.first);
  });
  const size_t CommonCount =
      std::min(Layout.ReservedCommonCount, Ordered.size());
  for (size_t I = 0; I < CommonCount; ++I) {
    Layout.CommonIndexes.emplace(Ordered[I].first, static_cast<uint8_t>(I));
    Layout.CommonEncodings.push_back(Ordered[I].first);
  }
}

void buildPages(NativeLayout &Layout) {
  for (size_t Begin = 0; Begin < Layout.Records.size();) {
    const size_t RegularCount =
        std::min(RegularPageCapacity, Layout.Records.size() - Begin);
    // A compressed second-level page packs a 24-bit function delta and an
    // 8-bit common/local encoding index into each entry.
    NativePage Compressed{
        UnwindPageKind::Compressed, Begin, 0, {}, Layout.CommonIndexes};
    size_t Used = CompressedPageHeaderSize;
    for (size_t I = Begin; I < Layout.Records.size(); ++I) {
      const auto &Record = Layout.Records[I];
      if (Record.Address - Layout.Records[Begin].Address >
          CompressedFunctionOffsetMask) {
        break;
      }
      auto Encoding = Compressed.EncodingIndexes.find(Record.Encoding);
      if (Encoding == Compressed.EncodingIndexes.end()) {
        if (Compressed.EncodingIndexes.size() == MaxEncodingIndexes ||
            Used + UnwindEncodingSize + CompressedPageEntrySize >
                UnwindPageSize) {
          break;
        }
        const auto Index =
            static_cast<uint8_t>(Compressed.EncodingIndexes.size());
        Compressed.EncodingIndexes.emplace(Record.Encoding, Index);
        Compressed.LocalEncodings.push_back(Record.Encoding);
        Used += UnwindEncodingSize;
      }
      if (Used + CompressedPageEntrySize > UnwindPageSize) {
        break;
      }
      Used += CompressedPageEntrySize;
      ++Compressed.Count;
    }
    const size_t RegularUsed =
        RegularPageHeaderSize + RegularCount * RegularPageEntrySize;
    if (Compressed.Count < RegularCount ||
        (Compressed.Count == RegularCount && Used >= RegularUsed)) {
      // A regular page stores full function offsets and encodings.
      Layout.Pages.push_back(
          {UnwindPageKind::Regular, Begin, RegularCount, {}, {}});
      Begin += RegularCount;
    } else {
      Begin += Compressed.Count;
      Layout.Pages.push_back(std::move(Compressed));
    }
  }
}

// The unwinder uses the offset only to start its search for the FDE. Like lld,
// write 0 when the offset does not fit.
uint32_t getDwarfOffsetHint(uint64_t FDEOffset) noexcept {
  return FDEOffset > Internal::CompactUnwindDwarfOffsetMask
             ? 0
             : static_cast<uint32_t>(FDEOffset);
}

Expect<NativeLayout> buildNativeLayout(const LinkGraph &Graph, bool Final) {
  if (Graph.getFormat() != ObjectFormat::MachO ||
      Graph.getEndianness() != Endianness::Little ||
      (Graph.getTarget() != Target::X86_64 &&
       Graph.getTarget() != Target::AArch64) ||
      Graph.getCompactUnwind().empty()) {
    return fail();
  }
  NativeLayout Result;
  std::set<uint32_t> ReservedEncodings;
  FDEAssociations Associations(Graph);
  SectionId EHFrameSection = InvalidSectionId;
  const bool HasEHFrame = findCanonicalEHFrameSection(Graph, EHFrameSection);
  for (const auto &Record : Graph.getCompactUnwind()) {
    if (!isValidCompactUnwindRecord(Graph, Record, Associations)) {
      return fail();
    }
    uint32_t Encoding = Record.Encoding;
    if (Internal::isDwarfCompactUnwind(Graph.getTarget(), Record.Encoding)) {
      if (!HasEHFrame ||
          Graph.getSymbols()[*Record.FDE].Section != EHFrameSection) {
        return fail();
      }
      Encoding = (Encoding & ~Internal::CompactUnwindDwarfOffsetMask) |
                 getDwarfOffsetHint(Graph.getSymbols()[*Record.FDE].Offset);
    }
    if (Record.LSDA) {
      ++Result.LSDACount;
    }
    ReservedEncodings.insert(Encoding);
    if (!Final) {
      continue;
    }
    const auto FunctionAddress = getSymbolAddress(Graph, Record.Function);
    std::optional<uint64_t> LSDAAddress;
    if (Record.LSDA) {
      LSDAAddress = getSymbolAddress(Graph, *Record.LSDA);
    }
    if (!FunctionAddress || (Record.LSDA && !LSDAAddress)) {
      return fail();
    }
    Result.Records.push_back(
        {*FunctionAddress, Record.Length, Encoding, LSDAAddress});
  }
  // A second-level entry covers up to the next entry, so a function with only
  // an independent FDE needs its own DWARF-mode entry.
  std::set<std::pair<SectionId, uint64_t>> CoveredFunctions;
  for (const auto &Record : Graph.getCompactUnwind()) {
    if (Record.Function >= Graph.getSymbols().size()) {
      return fail();
    }
    const auto &Function = Graph.getSymbols()[Record.Function];
    CoveredFunctions.emplace(Function.Section, Function.Offset);
  }
  size_t SynthesizedCount = 0;
  if (HasEHFrame) {
    const uint32_t DwarfMode =
        Internal::getCompactUnwindDwarfMode(Graph.getTarget());
    const auto &Content = Graph.getSections()[EHFrameSection].Content;
    std::set<std::pair<SectionId, uint64_t>> Synthesized;
    const auto Synthesize = [&](const FDEFunctionReference &Reference) {
      if (Reference.Section != EHFrameSection ||
          Reference.Offset < Internal::EHFrameRecordHeaderSize) {
        return true;
      }
      const SectionId FunctionSection =
          Graph.getSymbols()[Reference.Symbol].Section;
      const auto Identity = std::make_pair(FunctionSection, Reference.Target);
      if (CoveredFunctions.count(Identity) != 0 ||
          !Synthesized.emplace(Identity).second) {
        return true;
      }
      const auto Length = Internal::readUnsigned(
          Content, Reference.Offset + Internal::EHFramePointerWidth,
          Internal::EHFramePointerWidth, Endianness::Little);
      if (!Length || *Length > UINT32_MAX) {
        return false;
      }
      const uint32_t Encoding =
          DwarfMode | getDwarfOffsetHint(Reference.Offset -
                                         Internal::EHFrameRecordHeaderSize);
      ReservedEncodings.insert(Encoding);
      ++SynthesizedCount;
      if (!Final) {
        return true;
      }
      uint64_t Address = 0;
      if (FunctionSection >= Graph.getSections().size() ||
          !Internal::checkedAdd(Graph.getSections()[FunctionSection].Address,
                                Reference.Target, Address)) {
        return false;
      }
      Result.Records.push_back(
          {Address, static_cast<uint32_t>(*Length), Encoding, std::nullopt});
      return true;
    };
    if (!forEachFDEReference(Graph, Synthesize)) {
      return fail();
    }
  }
  Result.ReservedCommonCount =
      std::min(ReservedEncodings.size(), MaxCommonEncodings);
  const size_t RecordCount = Graph.getCompactUnwind().size() + SynthesizedCount;
  Result.ReservedPageCount =
      (RecordCount * 2 + RegularPageCapacity - 1) / RegularPageCapacity;
  if (!Final) {
    return Result;
  }

  EXPECTED_TRY(Result.Records,
               mergeAdjacentRecords(Graph, std::move(Result.Records)));
  assignCommonEncodings(Result);
  buildPages(Result);
  if (Result.Pages.size() > Result.ReservedPageCount) {
    return fail();
  }
  return Result;
}

bool getDelta32(uint64_t Address, uint64_t Base, uint32_t &Result) noexcept {
  if (Address < Base || Address - Base > UINT32_MAX) {
    return false;
  }
  Result = static_cast<uint32_t>(Address - Base);
  return true;
}

bool narrowTo32(uint64_t Value, uint32_t &Result) noexcept {
  if (Value > UINT32_MAX) {
    return false;
  }
  Result = static_cast<uint32_t>(Value);
  return true;
}

Expect<uint64_t> getReservedUnwindInfoSize(const NativeLayout &Layout) {
  uint64_t Result = UnwindHeaderSize;
  const auto AddProduct = [&](uint64_t Count, uint64_t Width) {
    if (Count > (UINT64_MAX - Result) / Width) {
      return false;
    }
    Result += Count * Width;
    return true;
  };
  if (!AddProduct(Layout.ReservedCommonCount, UnwindEncodingSize) ||
      Layout.ReservedPageCount == std::numeric_limits<size_t>::max() ||
      !AddProduct(Layout.ReservedPageCount + 1, UnwindIndexSize) ||
      !AddProduct(Layout.LSDACount, UnwindLSDASize) ||
      !AddProduct(Layout.ReservedPageCount, UnwindPageSize) ||
      Result > UINT32_MAX) {
    return fail();
  }
  return Result;
}

// Size the section from the pages and common encodings actually used.
Expect<uint64_t> computeExactUnwindInfoSize(NativeLayout &Layout) {
  Layout.ReservedCommonCount = Layout.CommonEncodings.size();
  Layout.ReservedPageCount = Layout.Pages.size();
  return getReservedUnwindInfoSize(Layout);
}

std::optional<SectionId> findUnwindInfoSection(const LinkGraph &Graph) {
  const auto It =
      std::find_if(Graph.getSections().begin(), Graph.getSections().end(),
                   [](const auto &Section) {
                     return Section.Purpose == SectionPurpose::UnwindInfo;
                   });
  if (It == Graph.getSections().end()) {
    return std::nullopt;
  }
  return static_cast<SectionId>(It - Graph.getSections().begin());
}

} // namespace

Expect<uint64_t> computeMachOUnwindInfoSize(const LinkGraph &Graph) {
  EXPECTED_TRY(auto Layout, buildNativeLayout(Graph, false));
  return getReservedUnwindInfoSize(Layout);
}

Expect<void> reserveMachOUnwindInfo(LinkGraph &Graph) {
  if (Graph.isRelocated() ||
      std::any_of(Graph.getSections().begin(), Graph.getSections().end(),
                  [](const auto &Section) {
                    return Section.Purpose == SectionPurpose::UnwindInfo ||
                           Section.Purpose == SectionPurpose::CompactUnwind ||
                           Section.Name == "__unwind_info" ||
                           Section.Name == "__compact_unwind";
                  })) {
    return fail();
  }
  EXPECTED_TRY(auto Size, computeMachOUnwindInfoSize(Graph));
  if (!Internal::fitsSizeT(Size)) {
    return fail();
  }
  auto Reserved = Graph.reserveMachOUnwindInfoSection(
      Section{"__unwind_info", SectionKind::Unwind, 4, Size, 0, 0,
              std::vector<Byte>(static_cast<size_t>(Size)),
              SectionPurpose::UnwindInfo});
  if (!Reserved) {
    return fail();
  }
  return {};
}

Expect<void> fitMachOUnwindInfo(LinkGraph &Graph) {
  if (Graph.isRelocated() ||
      Graph.getMachOUnwindInfoState() != MachOUnwindInfoState::Reserved) {
    return fail();
  }
  const auto Id = findUnwindInfoSection(Graph);
  if (!Id) {
    return fail();
  }
  EXPECTED_TRY(auto Layout, buildNativeLayout(Graph, true));
  EXPECTED_TRY(const auto Size, computeExactUnwindInfoSize(Layout));
  if (!Graph.shrinkMachOUnwindInfoSection(*Id, Size)) {
    return fail();
  }
  return {};
}

Expect<void> populateMachOUnwindInfo(LinkGraph &Graph, uint64_t ImageBase) {
  if (!Graph.isRelocated()) {
    return fail();
  }
  EXPECTED_TRY(auto Layout, buildNativeLayout(Graph, true));
  const auto Found = findUnwindInfoSection(Graph);
  if (!Found) {
    return fail();
  }
  const SectionId Id = *Found;
  const auto &Existing = Graph.getSections()[Id];
  // The section keeps either the first reservation or the fitted size.
  EXPECTED_TRY(const auto ReservedSize, getReservedUnwindInfoSize(Layout));
  if (Existing.Content.size() != ReservedSize) {
    EXPECTED_TRY(const auto ExactSize, computeExactUnwindInfoSize(Layout));
    if (Existing.Content.size() != ExactSize) {
      return fail();
    }
  }
  if (Existing.VirtualSize != Existing.Content.size()) {
    return fail();
  }
  std::vector<Byte> Content(Existing.Content.size());
  const size_t CommonOffset = UnwindHeaderSize;
  const size_t PersonalityOffset =
      CommonOffset + Layout.ReservedCommonCount * UnwindEncodingSize;
  const size_t IndexOffset = PersonalityOffset;
  const size_t ReservedIndexCount = Layout.ReservedPageCount + 1;
  const size_t LSDAOffset = IndexOffset + ReservedIndexCount * UnwindIndexSize;
  const size_t PageOffset = LSDAOffset + Layout.LSDACount * UnwindLSDASize;
  uint32_t CommonOffset32 = 0;
  uint32_t PersonalityOffset32 = 0;
  uint32_t IndexOffset32 = 0;
  uint32_t CommonCount32 = 0;
  uint32_t IndexCount32 = 0;
  if (!narrowTo32(CommonOffset, CommonOffset32) ||
      !narrowTo32(PersonalityOffset, PersonalityOffset32) ||
      !narrowTo32(IndexOffset, IndexOffset32) ||
      !narrowTo32(Layout.CommonEncodings.size(), CommonCount32) ||
      !narrowTo32(Layout.Pages.size() + 1, IndexCount32)) {
    return fail();
  }
  const auto Put32 = [&Content](size_t Offset, uint32_t Value) {
    write32le(Content.data() + Offset, Value);
  };
  const auto Put16 = [&Content](size_t Offset, uint16_t Value) {
    write16le(Content.data() + Offset, Value);
  };
  Put32(UnwindHeaderVersionOffset, UnwindInfoVersion);
  Put32(UnwindHeaderCommonEncodingsOffset, CommonOffset32);
  Put32(UnwindHeaderCommonEncodingsCountOffset, CommonCount32);
  Put32(UnwindHeaderPersonalitiesOffset, PersonalityOffset32);
  Put32(UnwindHeaderPersonalitiesCountOffset, 0);
  Put32(UnwindHeaderIndexOffset, IndexOffset32);
  Put32(UnwindHeaderIndexCountOffset, IndexCount32);
  for (size_t I = 0; I < Layout.CommonEncodings.size(); ++I) {
    Put32(CommonOffset + I * UnwindEncodingSize, Layout.CommonEncodings[I]);
  }

  size_t LSDAIndex = 0;
  for (size_t I = 0; I < Layout.Pages.size(); ++I) {
    const auto &Page = Layout.Pages[I];
    uint32_t FunctionDelta = 0;
    if (!getDelta32(Layout.Records[Page.Begin].Address, ImageBase,
                    FunctionDelta)) {
      return fail();
    }
    Put32(IndexOffset + I * UnwindIndexSize + UnwindIndexFunctionOffset,
          FunctionDelta);
    uint32_t CurrentPageOffset = 0;
    uint32_t CurrentLSDAOffset = 0;
    if (!narrowTo32(PageOffset + I * UnwindPageSize, CurrentPageOffset) ||
        !narrowTo32(LSDAOffset + LSDAIndex * UnwindLSDASize,
                    CurrentLSDAOffset)) {
      return fail();
    }
    Put32(IndexOffset + I * UnwindIndexSize + UnwindIndexPageOffset,
          CurrentPageOffset);
    Put32(IndexOffset + I * UnwindIndexSize + UnwindIndexLSDAOffset,
          CurrentLSDAOffset);
    for (size_t J = 0; J < Page.Count; ++J) {
      if (Layout.Records[Page.Begin + J].LSDA) {
        ++LSDAIndex;
      }
    }
  }
  const auto &Last = Layout.Records.back();
  if (Last.Address > UINT64_MAX - Last.Length) {
    return fail();
  }
  uint32_t EndDelta = 0;
  if (!getDelta32(Last.Address + Last.Length, ImageBase, EndDelta)) {
    return fail();
  }
  const size_t Sentinel = IndexOffset + Layout.Pages.size() * UnwindIndexSize;
  Put32(Sentinel + UnwindIndexFunctionOffset, EndDelta);
  uint32_t LSDAEndOffset = 0;
  if (!narrowTo32(LSDAOffset + Layout.LSDACount * UnwindLSDASize,
                  LSDAEndOffset)) {
    return fail();
  }
  Put32(Sentinel + UnwindIndexLSDAOffset, LSDAEndOffset);

  size_t LSDAWrite = LSDAOffset;
  for (const auto &Record : Layout.Records) {
    if (!Record.LSDA) {
      continue;
    }
    uint32_t FunctionDelta = 0;
    uint32_t LSDADelta = 0;
    if (!getDelta32(Record.Address, ImageBase, FunctionDelta) ||
        !getDelta32(*Record.LSDA, ImageBase, LSDADelta)) {
      return fail();
    }
    Put32(LSDAWrite + UnwindLSDAFunctionOffset, FunctionDelta);
    Put32(LSDAWrite + UnwindLSDAOffset, LSDADelta);
    LSDAWrite += UnwindLSDASize;
  }

  for (size_t I = 0; I < Layout.Pages.size(); ++I) {
    const auto &Page = Layout.Pages[I];
    const size_t Offset = PageOffset + I * UnwindPageSize;
    Put32(Offset + UnwindPageKindOffset, static_cast<uint32_t>(Page.Kind));
    Put16(Offset + UnwindPageEntryCountOffset,
          static_cast<uint16_t>(Page.Count));
    if (Page.Kind == UnwindPageKind::Regular) {
      Put16(Offset + UnwindPageEntriesOffset, RegularPageHeaderSize);
      for (size_t J = 0; J < Page.Count; ++J) {
        const auto &Record = Layout.Records[Page.Begin + J];
        uint32_t FunctionDelta = 0;
        if (!getDelta32(Record.Address, ImageBase, FunctionDelta)) {
          return fail();
        }
        const size_t Entry =
            Offset + RegularPageHeaderSize + J * RegularPageEntrySize;
        Put32(Entry, FunctionDelta);
        Put32(Entry + RegularEntryEncodingOffset, Record.Encoding);
      }
    } else {
      const uint16_t EncodingOffset = static_cast<uint16_t>(
          CompressedPageHeaderSize + Page.Count * CompressedPageEntrySize);
      Put16(Offset + UnwindPageEntriesOffset, CompressedPageHeaderSize);
      Put16(Offset + UnwindCompressedPageEncodingsOffset, EncodingOffset);
      Put16(Offset + UnwindCompressedPageEncodingCountOffset,
            static_cast<uint16_t>(Page.LocalEncodings.size()));
      for (size_t J = 0; J < Page.Count; ++J) {
        const auto &Record = Layout.Records[Page.Begin + J];
        const uint64_t FunctionOffset =
            Record.Address - Layout.Records[Page.Begin].Address;
        const auto Encoding = Page.EncodingIndexes.find(Record.Encoding);
        if (Encoding == Page.EncodingIndexes.end() ||
            FunctionOffset > CompressedFunctionOffsetMask) {
          return fail();
        }
        Put32(Offset + CompressedPageHeaderSize + J * CompressedPageEntrySize,
              (static_cast<uint32_t>(Encoding->second)
               << CompressedEncodingIndexShift) |
                  static_cast<uint32_t>(FunctionOffset));
      }
      for (size_t J = 0; J < Page.LocalEncodings.size(); ++J) {
        Put32(Offset + EncodingOffset + J * UnwindEncodingSize,
              Page.LocalEncodings[J]);
      }
    }
  }
  auto Populated = Graph.populateMachOUnwindInfoSection(Id, std::move(Content));
  if (!Populated) {
    return fail();
  }
  return {};
}

Expect<void> convertCompactUnwindToEHFrame(LinkGraph &Graph) {
  if (Graph.getFormat() != ObjectFormat::MachO ||
      Graph.getEndianness() != Endianness::Little || Graph.isRelocated() ||
      Graph.getMachOUnwindInfoState() == MachOUnwindInfoState::Populated) {
    return fail();
  }
  struct PendingFDE {
    SymbolId Function;
    uint32_t Length;
    std::vector<Byte> CFI;
  };
  std::vector<PendingFDE> FDEs;
  const FunctionsWithFDE HasFDE(Graph);
  if (!HasFDE.isValid()) {
    return fail();
  }
  FDEAssociations Associations(Graph);
  for (const auto &Record : Graph.getCompactUnwind()) {
    if (!isValidCompactUnwindHeader(Graph, Record, false, Associations)) {
      return fail();
    }
    if (Internal::isDwarfCompactUnwind(Graph.getTarget(), Record.Encoding)) {
      continue;
    }
    if (const auto Range = HasFDE.getRange(Record.Function)) {
      if (*Range < Record.Length) {
        return fail();
      }
      continue;
    }
    std::vector<Byte> CFI;
    if (!appendLeafCFI(Graph.getTarget(), Record.Encoding, CFI)) {
      return fail();
    }
    FDEs.push_back(PendingFDE{Record.Function, Record.Length, std::move(CFI)});
  }
  if (FDEs.empty()) {
    return {};
  }

  std::optional<SectionId> ExistingSection;
  Section Synthetic{"__eh_frame", SectionKind::Unwind,    8, 0, 0, 0,
                    {},           SectionPurpose::EHFrame};
  std::vector<Byte> Content;
  for (SectionId I = 0; I < Graph.getSections().size(); ++I) {
    if (Graph.getSections()[I].Purpose != SectionPurpose::EHFrame) {
      continue;
    }
    const auto Terminator =
        Internal::findEHFrameTerminatorOffset(Graph.getSections()[I].Content);
    if (!Terminator) {
      return fail();
    }
    ExistingSection = I;
    Synthetic = Graph.getSections()[I];
    Content.assign(Synthetic.Content.data(),
                   Synthetic.Content.data() + *Terminator);
    break;
  }
  const bool AArch64 = Graph.getTarget() == Target::AArch64;
  const size_t CIE = Content.size();
  append32(Content, 0);
  append32(Content, 0);
  Content.push_back(Internal::EHFrameCIEVersion);
  Content.insert(Content.end(), Internal::EHFrameCIEAugmentation.begin(),
                 Internal::EHFrameCIEAugmentation.end());
  Content.push_back(0);
  Internal::appendULEB128(Content,
                          AArch64 ? Internal::EHFrameAArch64CIECodeAlignment
                                  : Internal::EHFrameCIECodeAlignment);
  appendSLEB(Content, Internal::EHFrameCIEDataAlignment);
  Internal::appendULEB128(Content,
                          AArch64 ? AArch64DwarfLR : X86DwarfReturnAddress);
  Internal::appendULEB128(Content, Internal::EHFrameCIEAugmentationLength);
  Content.push_back(Internal::EHFrameFDEPointerEncoding);
  finishRecord(Content, CIE);

  std::vector<EHFrameReference> References;
  References.reserve(FDEs.size());
  for (const auto &[Function, Length, CFI] : FDEs) {
    const size_t FDE = Content.size();
    append32(Content, 0);
    append32(Content, static_cast<uint32_t>(
                          FDE + Internal::EHFrameLengthFieldSize - CIE));
    const uint64_t FunctionField = Content.size();
    append64(Content, 0);
    append64(Content, Length);
    Internal::appendULEB128(Content, 0);
    Content.insert(Content.end(), CFI.begin(), CFI.end());
    finishRecord(Content, FDE);
    References.push_back(
        EHFrameReference{InvalidSectionId, FunctionField, Function});
  }
  Content.resize(Content.size() + Internal::EHFrameLengthFieldSize);
  Synthetic.Content = std::move(Content);
  Synthetic.VirtualSize = Synthetic.Content.size();
  auto Committed = Graph.addSynthesizedEHFrame(
      ExistingSection, std::move(Synthetic), std::move(References));
  if (!Committed) {
    return fail();
  }
  return {};
}

Expect<void> validateCompactUnwind(const LinkGraph &Graph) {
  if (Graph.getFormat() != ObjectFormat::MachO) {
    return {};
  }
  FDEAssociations Associations(Graph);
  for (const auto &Record : Graph.getCompactUnwind()) {
    if (!isValidCompactUnwindRecord(Graph, Record, Associations)) {
      return fail();
    }
  }
  return {};
}

} // namespace Linker
} // namespace LLVM
} // namespace WasmEdge
