// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "linker/thunks.h"

#include "common/fmt.h"
#include "linker/byte_io.h"
#include "linker/relocation.h"

#include <llvm/BinaryFormat/COFF.h>
#include <llvm/BinaryFormat/ELF.h>
#include <llvm/BinaryFormat/MachO.h>
#include <llvm/Support/MathExtras.h>

#include <algorithm>
#include <array>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace LLVM {
namespace Linker {

namespace {

constexpr int64_t AArch64BranchRange = INT64_C(1) << 27;
constexpr int64_t ThunkPlacementMargin = INT64_C(1) << 20;
constexpr uint32_t AArch64BranchOpcodeMask = UINT32_C(0xFC000000);
constexpr uint32_t AArch64BranchClassMask = UINT32_C(0x7C000000);
constexpr uint32_t AArch64BranchClass = UINT32_C(0x14000000);
constexpr uint32_t AArch64BranchLinkBit = UINT32_C(0x80000000);
constexpr uint64_t AArch64InstructionAlignment = 4;
constexpr std::array<uint32_t, 3> AArch64ThunkCode{
    UINT32_C(0x90000010),
    UINT32_C(0x91000210),
    UINT32_C(0xD61F0200),
};
constexpr uint64_t AArch64ThunkSize =
    AArch64ThunkCode.size() * sizeof(uint32_t);
constexpr uint64_t AArch64ThunkLow12Offset = 4;

bool isAArch64Branch26(const Relocation &Rel) noexcept {
  switch (Rel.Format) {
  case ObjectFormat::ELF:
    return Rel.Type == llvm::ELF::R_AARCH64_CALL26 ||
           Rel.Type == llvm::ELF::R_AARCH64_JUMP26;
  case ObjectFormat::MachO:
    return Rel.Type == llvm::MachO::ARM64_RELOC_BRANCH26;
  case ObjectFormat::COFF:
    return Rel.Type == llvm::COFF::IMAGE_REL_ARM64_BRANCH26;
  }
  return false;
}

uint32_t getBranch26Type(ObjectFormat Format, uint32_t Instruction) noexcept {
  switch (Format) {
  case ObjectFormat::ELF:
    return (Instruction & AArch64BranchLinkBit) != 0
               ? llvm::ELF::R_AARCH64_CALL26
               : llvm::ELF::R_AARCH64_JUMP26;
  case ObjectFormat::MachO:
    return llvm::MachO::ARM64_RELOC_BRANCH26;
  case ObjectFormat::COFF:
    return llvm::COFF::IMAGE_REL_ARM64_BRANCH26;
  }
  return 0;
}

uint32_t getPage21Type(ObjectFormat Format) noexcept {
  switch (Format) {
  case ObjectFormat::ELF:
    return llvm::ELF::R_AARCH64_ADR_PREL_PG_HI21;
  case ObjectFormat::MachO:
    return llvm::MachO::ARM64_RELOC_PAGE21;
  case ObjectFormat::COFF:
    return llvm::COFF::IMAGE_REL_ARM64_PAGEBASE_REL21;
  }
  return 0;
}

uint32_t getLow12Type(ObjectFormat Format) noexcept {
  switch (Format) {
  case ObjectFormat::ELF:
    return llvm::ELF::R_AARCH64_ADD_ABS_LO12_NC;
  case ObjectFormat::MachO:
    return llvm::MachO::ARM64_RELOC_PAGEOFF12;
  case ObjectFormat::COFF:
    return llvm::COFF::IMAGE_REL_ARM64_PAGEOFFSET_12A;
  }
  return 0;
}

std::string getIslandName(ObjectFormat Format) {
  switch (Format) {
  case ObjectFormat::ELF:
    return ".text.thunks";
  case ObjectFormat::MachO:
    return "__thunks";
  case ObjectFormat::COFF:
    return ".text$thunks";
  }
  return {};
}

bool isReachable(uint64_t From, uint64_t To) noexcept {
  int64_t Delta = 0;
  return Internal::getSignedDelta(To, From, Delta) &&
         Delta >= -AArch64BranchRange + ThunkPlacementMargin &&
         Delta < AArch64BranchRange - ThunkPlacementMargin;
}

// Displacement of a PC-relative instruction that the assembler resolved. ADRP
// is absent, because the assembler always leaves a relocation for it.
std::optional<int64_t> getEncodedDisplacement(uint32_t Instruction) noexcept {
  if ((Instruction & AArch64BranchClassMask) == AArch64BranchClass) {
    return Internal::getAArch64Branch26Displacement(Instruction);
  }
  if ((Instruction & UINT32_C(0xFF000000)) == UINT32_C(0x54000000) ||
      (Instruction & UINT32_C(0x7E000000)) == UINT32_C(0x34000000) ||
      (Instruction & UINT32_C(0x3B000000)) == UINT32_C(0x18000000)) {
    return llvm::SignExtend64<19>((Instruction >> 5) & UINT32_C(0x7FFFF)) * 4;
  }
  if ((Instruction & UINT32_C(0x7E000000)) == UINT32_C(0x36000000)) {
    return llvm::SignExtend64<14>((Instruction >> 5) & UINT32_C(0x3FFF)) * 4;
  }
  if ((Instruction & UINT32_C(0x9F000000)) == UINT32_C(0x10000000)) {
    return Internal::getAArch64AdrImmediate(Instruction);
  }
  return std::nullopt;
}

// Byte addend of a relocation relative to its symbol, including an addend
// that the object stores in the patched field.
std::optional<int64_t> getRelocationAddend(const LinkGraph &Graph,
                                           const Relocation &Rel) {
  if (!Rel.AddendIsImplicit) {
    return Rel.Addend;
  }
  const auto &Content = Graph.getSections()[Rel.Section].Content;
  if (Rel.Format == ObjectFormat::MachO) {
    if (Rel.Type != llvm::MachO::ARM64_RELOC_UNSIGNED) {
      return Rel.Addend;
    }
    if (const auto Value = Internal::readSigned(
            Content, Rel.Offset, DoubleWordPatch, Endianness::Little)) {
      return *Value;
    }
    return std::nullopt;
  }
  if (Rel.Format != ObjectFormat::COFF) {
    return std::nullopt;
  }
  if (Rel.Type == llvm::COFF::IMAGE_REL_ARM64_ADDR64) {
    if (const auto Value = Internal::readSigned(
            Content, Rel.Offset, DoubleWordPatch, Endianness::Little)) {
      return *Value;
    }
    return std::nullopt;
  }
  const auto Word = Internal::readUnsigned(Content, Rel.Offset, WordPatch,
                                           Endianness::Little);
  if (!Word) {
    return std::nullopt;
  }
  const auto Instruction = static_cast<uint32_t>(*Word);
  int64_t Implicit = 0;
  switch (Rel.Type) {
  case llvm::COFF::IMAGE_REL_ARM64_ADDR32NB:
    Implicit = static_cast<int64_t>(*Word);
    break;
  case llvm::COFF::IMAGE_REL_ARM64_BRANCH26:
    Implicit = Internal::getAArch64Branch26Displacement(Instruction);
    break;
  case llvm::COFF::IMAGE_REL_ARM64_PAGEBASE_REL21:
    Implicit = Internal::getAArch64AdrImmediate(Instruction);
    break;
  case llvm::COFF::IMAGE_REL_ARM64_PAGEOFFSET_12A:
    Implicit = Internal::getAArch64Low12Immediate(Instruction);
    break;
  case llvm::COFF::IMAGE_REL_ARM64_PAGEOFFSET_12L: {
    const auto Scale = Internal::getAArch64LoadStoreScale(Instruction);
    if (!Scale) {
      return std::nullopt;
    }
    Implicit = static_cast<int64_t>(
        static_cast<uint64_t>(Internal::getAArch64Low12Immediate(Instruction))
        << *Scale);
    break;
  }
  default:
    return std::nullopt;
  }
  int64_t Addend = 0;
  if (!Internal::checkedAddSigned(Rel.Addend, Implicit, Addend)) {
    return std::nullopt;
  }
  return Addend;
}

bool isSymbolIn(const LinkGraph &Graph, SymbolId Id, SectionId Section) {
  return Id < Graph.getSymbols().size() &&
         Graph.getSymbols()[Id].Section == Section;
}

struct Retarget {
  size_t Relocation;
  size_t Piece;
  int64_t Addend;
};

struct SplitPlan {
  std::vector<uint64_t> Cuts;
  std::vector<std::pair<uint64_t, uint64_t>> Branches;
  std::vector<Retarget> Retargets;

  size_t findPiece(uint64_t Offset) const noexcept {
    return static_cast<size_t>(
        std::upper_bound(Cuts.begin(), Cuts.end(), Offset) - Cuts.begin());
  }
  uint64_t getStart(size_t Piece) const noexcept {
    return Piece == 0 ? 0 : Cuts[Piece - 1];
  }
};

std::vector<uint64_t> collectFunctionStarts(const LinkGraph &Graph,
                                            SectionId Id) {
  const auto &Text = Graph.getSections()[Id];
  std::vector<uint64_t> Starts;
  auto Add = [&](uint64_t Offset) {
    if (Offset > 0 && Offset < Text.Content.size() &&
        Offset % Text.Alignment == 0) {
      Starts.push_back(Offset);
    }
  };
  // Only unwind records verify a function entry. LLVM sizes Mach-O and COFF
  // symbols up to the next symbol, so a sized symbol can be an internal label.
  for (const auto &Record : Graph.getCompactUnwind()) {
    if (isSymbolIn(Graph, Record.Function, Id)) {
      Add(Graph.getSymbols()[Record.Function].Offset);
    }
  }
  for (const auto &Rel : Graph.getRelocations()) {
    if (Graph.getSections()[Rel.Section].Kind != SectionKind::Unwind ||
        !isSymbolIn(Graph, Rel.Symbol, Id)) {
      continue;
    }
    const auto Addend = getRelocationAddend(Graph, Rel);
    uint64_t Target = 0;
    if (Addend && Internal::checkedAddSigned(
                      Graph.getSymbols()[Rel.Symbol].Offset, *Addend, Target)) {
      Add(Target);
    }
  }
  for (const auto &Reference : Graph.getEHFrameReferences()) {
    uint64_t Target = 0;
    if (isSymbolIn(Graph, Reference.Symbol, Id) &&
        Internal::checkedAddSigned(Graph.getSymbols()[Reference.Symbol].Offset,
                                   Reference.Addend, Target)) {
      Add(Target);
    }
  }
  std::sort(Starts.begin(), Starts.end());
  Starts.erase(std::unique(Starts.begin(), Starts.end()), Starts.end());
  return Starts;
}

// Cuts at the returned starts break no symbol, relocation, rebase or
// assembler-resolved reference other than a branch to a function start.
std::vector<uint64_t>
getAllowedStarts(const LinkGraph &Graph, SectionId Id,
                 const std::vector<uint64_t> &Starts,
                 std::vector<std::pair<uint64_t, uint64_t>> &Branches) {
  const auto &Content = Graph.getSections()[Id].Content;
  std::vector<int64_t> Blocked(Starts.size() + 1);
  auto Forbid = [&](uint64_t Low, uint64_t High) {
    const auto First = std::upper_bound(Starts.begin(), Starts.end(), Low);
    const auto Last = std::upper_bound(Starts.begin(), Starts.end(), High);
    if (First >= Last) {
      return;
    }
    ++Blocked[static_cast<size_t>(First - Starts.begin())];
    --Blocked[static_cast<size_t>(Last - Starts.begin())];
  };
  std::vector<bool> Relocated(Content.size() / AArch64InstructionAlignment);
  for (const auto &Rel : Graph.getRelocations()) {
    if (Rel.Section != Id) {
      continue;
    }
    Forbid(Rel.Offset, Rel.Offset + std::max<uint64_t>(Rel.PatchSize, 1) - 1);
    if (Rel.Offset % AArch64InstructionAlignment == 0 &&
        Rel.Offset / AArch64InstructionAlignment < Relocated.size()) {
      Relocated[Rel.Offset / AArch64InstructionAlignment] = true;
    }
  }
  for (const auto &Value : Graph.getRebases()) {
    if (Value.Section == Id) {
      Forbid(Value.Offset,
             Value.Offset + std::max<uint64_t>(Value.Width, 1) - 1);
    }
  }
  for (const auto &Value : Graph.getSymbols()) {
    if (Value.Section == Id && Value.Size > 0) {
      Forbid(Value.Offset, Value.Offset + Value.Size - 1);
    }
  }
  for (uint64_t Index = 0; Index < Relocated.size(); ++Index) {
    if (Relocated[Index]) {
      continue;
    }
    const uint64_t Offset = Index * AArch64InstructionAlignment;
    const auto Instruction = static_cast<uint32_t>(
        Internal::getInteger(Content, Offset, WordPatch, Endianness::Little));
    const auto Displacement = getEncodedDisplacement(Instruction);
    uint64_t Target = 0;
    if (!Displacement || *Displacement == 0 ||
        !Internal::checkedAddSigned(Offset, *Displacement, Target) ||
        Target > Content.size()) {
      continue;
    }
    if ((Instruction & AArch64BranchClassMask) == AArch64BranchClass &&
        std::binary_search(Starts.begin(), Starts.end(), Target)) {
      Branches.emplace_back(Offset, Target);
      continue;
    }
    Forbid(std::min(Offset, Target), std::max(Offset, Target));
  }
  std::vector<uint64_t> Result;
  int64_t Depth = 0;
  for (size_t Index = 0; Index < Starts.size(); ++Index) {
    Depth += Blocked[Index];
    if (Depth == 0) {
      Result.push_back(Starts[Index]);
    }
  }
  return Result;
}

std::vector<uint64_t> chooseCuts(const std::vector<uint64_t> &Allowed,
                                 uint64_t Size, uint64_t PieceSize) {
  std::vector<uint64_t> Cuts;
  uint64_t Start = 0;
  while (Size - Start > PieceSize) {
    const auto Limit =
        std::upper_bound(Allowed.begin(), Allowed.end(), Start + PieceSize);
    auto Cut = Limit;
    if (Cut != Allowed.begin() && *std::prev(Cut) > Start) {
      Cut = std::prev(Cut);
    } else if (Cut == Allowed.end()) {
      break;
    }
    Cuts.push_back(*Cut);
    Start = *Cut;
  }
  return Cuts;
}

std::optional<SplitPlan> planSplit(const LinkGraph &Graph, SectionId Id,
                                   uint64_t PieceSize) {
  const auto &Text = Graph.getSections()[Id];
  if (Text.Kind != SectionKind::Text || Text.Anchor ||
      Text.Content.size() != Text.VirtualSize ||
      Text.Content.size() <= PieceSize) {
    return std::nullopt;
  }
  for (const auto &Value : Graph.getSections()) {
    if (Value.LinkedSection == Id) {
      return std::nullopt;
    }
  }
  const auto Starts = collectFunctionStarts(Graph, Id);
  SplitPlan Plan;
  std::vector<std::pair<uint64_t, uint64_t>> Branches;
  Plan.Cuts = chooseCuts(getAllowedStarts(Graph, Id, Starts, Branches),
                         Text.Content.size(), PieceSize);
  if (Plan.Cuts.empty()) {
    return std::nullopt;
  }
  for (const auto &Branch : Branches) {
    if (Plan.findPiece(Branch.first) != Plan.findPiece(Branch.second)) {
      Plan.Branches.push_back(Branch);
    }
  }
  const auto &Relocations = Graph.getRelocations();
  for (size_t Index = 0; Index < Relocations.size(); ++Index) {
    const auto &Rel = Relocations[Index];
    if (!isSymbolIn(Graph, Rel.Symbol, Id) ||
        (Rel.Format == ObjectFormat::MachO &&
         Rel.Type == llvm::MachO::ARM64_RELOC_SUBTRACTOR)) {
      continue;
    }
    const auto &Target = Graph.getSymbols()[Rel.Symbol];
    const auto Addend = getRelocationAddend(Graph, Rel);
    if (!Addend) {
      if (Target.Size == 0) {
        return std::nullopt;
      }
      continue;
    }
    uint64_t Offset = 0;
    if (!Internal::checkedAddSigned(Target.Offset, *Addend, Offset)) {
      return std::nullopt;
    }
    const size_t Piece = Plan.findPiece(Offset);
    if (Piece == Plan.findPiece(Target.Offset)) {
      continue;
    }
    if (!std::binary_search(Starts.begin(), Starts.end(), Offset) ||
        (Rel.Format == ObjectFormat::COFF &&
         Rel.Type == llvm::COFF::IMAGE_REL_ARM64_PAGEBASE_REL21)) {
      return std::nullopt;
    }
    Plan.Retargets.push_back(Retarget{
        Index, Piece, static_cast<int64_t>(Offset - Plan.getStart(Piece))});
  }
  for (const auto &Reference : Graph.getEHFrameReferences()) {
    if (!isSymbolIn(Graph, Reference.Symbol, Id)) {
      continue;
    }
    const uint64_t SymbolOffset = Graph.getSymbols()[Reference.Symbol].Offset;
    uint64_t Offset = 0;
    if (!Internal::checkedAddSigned(SymbolOffset, Reference.Addend, Offset) ||
        Plan.findPiece(Offset) != Plan.findPiece(SymbolOffset)) {
      return std::nullopt;
    }
  }
  return Plan;
}

} // namespace

LinkExpect<bool> splitTextSections(LinkGraph &Graph, uint64_t PieceSize) {
  if (Graph.getTarget() != Target::AArch64 || PieceSize == 0) {
    return false;
  }
  EXPECTED_TRY(Graph.checkMutable());
  bool Split = false;
  const SectionId Count = static_cast<SectionId>(Graph.Sections.size());
  for (SectionId Id = 0; Id < Count; ++Id) {
    const auto Plan = planSplit(Graph, Id, PieceSize);
    if (!Plan) {
      continue;
    }
    Graph.RelocationOverlapsChecked = false;
    std::vector<SectionId> Pieces{Id};
    std::vector<SymbolId> Anchors;
    for (size_t Piece = 1; Piece <= Plan->Cuts.size(); ++Piece) {
      const auto &Text = Graph.Sections[Id];
      const uint64_t Begin = Plan->getStart(Piece);
      const uint64_t End =
          Piece < Plan->Cuts.size() ? Plan->Cuts[Piece] : Text.Content.size();
      Section Value{Text.Name, Text.Kind, Text.Alignment, End - Begin};
      Value.Content.assign(
          Text.Content.begin() + static_cast<std::ptrdiff_t>(Begin),
          Text.Content.begin() + static_cast<std::ptrdiff_t>(End));
      Value.Purpose = Text.Purpose;
      Value.InputAddress = Text.InputAddress + Begin;
      EXPECTED_TRY(const SectionId PieceId, Graph.addSection(std::move(Value)));
      Pieces.push_back(PieceId);
    }
    auto &Text = Graph.Sections[Id];
    Text.Content.resize(Plan->Cuts.front());
    Text.Content.shrink_to_fit();
    Text.VirtualSize = Text.Content.size();
    for (const SectionId Piece : Pieces) {
      EXPECTED_TRY(
          const SymbolId Anchor,
          Graph.addSymbol(Symbol{fmt::format("$section.split.{}"sv, Piece),
                                 Piece, 0, 0, false}));
      Anchors.push_back(Anchor);
    }
    for (auto &Value : Graph.Symbols) {
      if (Value.Section != Id) {
        continue;
      }
      const size_t Piece = Plan->findPiece(Value.Offset);
      Value.Offset -= Plan->getStart(Piece);
      Value.Section = Pieces[Piece];
    }
    for (const auto &Change : Plan->Retargets) {
      auto &Rel = Graph.Relocations[Change.Relocation];
      Rel.Symbol = Anchors[Change.Piece];
      Rel.Addend = Change.Addend;
      Rel.AddendIsImplicit = false;
    }
    auto Move = [&](SectionId &Section, uint64_t &Offset) {
      if (Section != Id) {
        return;
      }
      const size_t Piece = Plan->findPiece(Offset);
      Offset -= Plan->getStart(Piece);
      Section = Pieces[Piece];
    };
    for (auto &Rel : Graph.Relocations) {
      Move(Rel.Section, Rel.Offset);
    }
    for (auto &Value : Graph.Rebases) {
      Move(Value.Section, Value.Offset);
    }
    for (auto &Value : Graph.EHFrameReferences) {
      Move(Value.Section, Value.Offset);
    }
    for (const auto &[Offset, Target] : Plan->Branches) {
      const size_t From = Plan->findPiece(Offset);
      const size_t To = Plan->findPiece(Target);
      const auto Instruction = static_cast<uint32_t>(Internal::getInteger(
          Graph.Sections[Pieces[From]].Content, Offset - Plan->getStart(From),
          WordPatch, Endianness::Little));
      EXPECTED_TRY(Graph.addRelocation(Relocation{
          Pieces[From], Offset - Plan->getStart(From),
          getBranch26Type(Graph.getFormat(), Instruction), Anchors[To],
          static_cast<int64_t>(Target - Plan->getStart(To)), false,
          Graph.getFormat(), WordPatch}));
    }
    Split = true;
  }
  if (Split) {
    EXPECTED_TRY(Graph.validate());
  }
  return Split;
}

LinkExpect<bool> insertBranchThunks(LinkGraph &Graph) {
  if (Graph.getTarget() != Target::AArch64) {
    return false;
  }
  EXPECTED_TRY(Graph.checkMutable());

  std::map<std::pair<SectionId, bool>, SectionId> Islands;
  for (SectionId Id = 0; Id < Graph.Sections.size(); ++Id) {
    if (const auto &Anchor = Graph.Sections[Id].Anchor) {
      Islands.emplace(std::pair(Anchor->Section, Anchor->After), Id);
    }
  }

  using ThunkKey = std::tuple<SectionId, SymbolId, int64_t>;
  std::map<ThunkKey, SymbolId> Thunks;
  if (!Islands.empty()) {
    std::map<std::pair<SectionId, uint64_t>, SymbolId> IslandSymbols;
    for (SymbolId Id = 0; Id < Graph.Symbols.size(); ++Id) {
      const auto &Value = Graph.Symbols[Id];
      if (Graph.Sections[Value.Section].Anchor) {
        IslandSymbols.emplace(std::pair(Value.Section, Value.Offset), Id);
      }
    }
    for (const auto &Rel : Graph.Relocations) {
      if (!Graph.Sections[Rel.Section].Anchor ||
          Rel.Type != getPage21Type(Graph.getFormat())) {
        continue;
      }
      if (const auto Found =
              IslandSymbols.find(std::pair(Rel.Section, Rel.Offset));
          Found != IslandSymbols.end()) {
        Thunks.emplace(ThunkKey{Rel.Section, Rel.Symbol, Rel.Addend},
                       Found->second);
      }
    }
  }

  bool Inserted = false;
  const size_t Count = Graph.Relocations.size();
  for (size_t Index = 0; Index < Count; ++Index) {
    const Relocation Rel = Graph.Relocations[Index];
    if (!isAArch64Branch26(Rel) ||
        Graph.Sections[Graph.Symbols[Rel.Symbol].Section].Anchor) {
      continue;
    }
    EXPECTED_TRY(const uint64_t S, Internal::getSymbolAddress(Graph, Rel));
    EXPECTED_TRY(const uint64_t P, Internal::placeAddress(Graph, Rel));
    int64_t Addend = Rel.Addend;
    if (Rel.AddendIsImplicit && Rel.Format == ObjectFormat::COFF) {
      const auto Word =
          Internal::readUnsigned(Graph.Sections[Rel.Section].Content,
                                 Rel.Offset, WordPatch, Endianness::Little);
      if (!Word) {
        return Internal::makeRelocationError(
            Graph, Rel, "relocation field exceeds section content");
      }
      if (!Internal::checkedAddSigned(Addend,
                                      Internal::getAArch64Branch26Displacement(
                                          static_cast<uint32_t>(*Word)),
                                      Addend)) {
        return Internal::makeRelocationError(Graph, Rel,
                                             "branch displacement overflows");
      }
    }
    uint64_t Destination = 0;
    if (!Internal::checkedAddSigned(S, Addend, Destination)) {
      return Internal::makeRelocationError(Graph, Rel,
                                           "branch displacement overflows");
    }
    if (isReachable(P, Destination)) {
      continue;
    }

    const auto &Caller = Graph.Sections[Rel.Section];
    std::optional<bool> After;
    if (isReachable(P, Caller.Address)) {
      After = false;
    } else if (isReachable(P, Caller.Address + Caller.VirtualSize)) {
      After = true;
    }
    if (!After) {
      continue;
    }

    SectionId Island = InvalidSectionId;
    if (const auto Found = Islands.find(std::pair(Rel.Section, *After));
        Found != Islands.end()) {
      Island = Found->second;
    } else {
      Section Value{getIslandName(Graph.getFormat()), SectionKind::Text,
                    AArch64InstructionAlignment};
      Value.Anchor = SectionAnchor{Rel.Section, *After};
      EXPECTED_TRY(Island, Graph.addSection(std::move(Value)));
      Islands.emplace(std::pair(Rel.Section, *After), Island);
    }

    const ThunkKey Key{Island, Rel.Symbol, Addend};
    auto Found = Thunks.find(Key);
    if (Found == Thunks.end()) {
      auto &IslandSection = Graph.Sections[Island];
      const uint64_t Offset = IslandSection.Content.size();
      IslandSection.Content.resize(Offset + AArch64ThunkSize);
      IslandSection.VirtualSize = IslandSection.Content.size();
      for (size_t I = 0; I < AArch64ThunkCode.size(); ++I) {
        Internal::putInteger(IslandSection.Content,
                             Offset + I * sizeof(uint32_t), AArch64ThunkCode[I],
                             WordPatch);
      }
      EXPECTED_TRY(
          const SymbolId Thunk,
          Graph.addSymbol(Symbol{
              fmt::format("__wasmedge_branch_thunk_{}"sv, Graph.Symbols.size()),
              Island, Offset, AArch64ThunkSize, false}));
      EXPECTED_TRY(Graph.addRelocation(
          Relocation{Island, Offset, getPage21Type(Graph.getFormat()),
                     Rel.Symbol, Addend, false, Graph.getFormat(), WordPatch}));
      EXPECTED_TRY(Graph.addRelocation(
          Relocation{Island, Offset + AArch64ThunkLow12Offset,
                     getLow12Type(Graph.getFormat()), Rel.Symbol, Addend, false,
                     Graph.getFormat(), WordPatch}));
      Found = Thunks.emplace(Key, Thunk).first;
    }

    auto &Redirected = Graph.Relocations[Index];
    Redirected.Symbol = Found->second;
    Redirected.Addend = 0;
    if (Redirected.AddendIsImplicit &&
        Redirected.Format == ObjectFormat::COFF) {
      auto &Content = Graph.Sections[Redirected.Section].Content;
      const uint64_t Word =
          Internal::getInteger(Content, Redirected.Offset, WordPatch) &
          AArch64BranchOpcodeMask;
      Internal::putInteger(Content, Redirected.Offset, Word, WordPatch);
    }
    Inserted = true;
  }
  return Inserted;
}

} // namespace Linker
} // namespace LLVM
} // namespace WasmEdge
