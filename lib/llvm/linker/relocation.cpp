// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "linker/relocation.h"

#include <optional>
#include <string>

namespace WasmEdge {
namespace LLVM {
namespace Linker {

namespace Internal {

Unexpected<Diagnostic> makeRelocationError(const LinkGraph &Graph,
                                           const Relocation &Rel,
                                           std::string_view Message,
                                           DiagnosticKind Kind) {
  Diagnostic Diag{std::string(Message)};
  Diag.Section = Rel.Section;
  Diag.Symbol = Rel.Symbol;
  Diag.RelocationType = Rel.Type;
  Diag.Offset = Rel.Offset;
  if (Rel.Section < Graph.getSections().size()) {
    Diag.SectionName = Graph.getSections()[Rel.Section].Name;
  }
  if (Rel.Symbol < Graph.getSymbols().size()) {
    Diag.SymbolName = Graph.getSymbols()[Rel.Symbol].Name;
  }
  Diag.Kind = Kind;
  return Unexpected<Diagnostic>(std::move(Diag));
}

LinkExpect<uint64_t> getSymbolAddress(const LinkGraph &Graph,
                                      const Relocation &Rel) {
  const auto Address = getSymbolAddress(Graph, Graph.getSymbols()[Rel.Symbol]);
  if (!Address) {
    return makeRelocationError(Graph, Rel, "symbol address overflows");
  }
  return *Address;
}

LinkExpect<uint64_t> placeAddress(const LinkGraph &Graph,
                                  const Relocation &Rel) {
  uint64_t Address = 0;
  if (!checkedAdd(Graph.getSections()[Rel.Section].Address, Rel.Offset,
                  Address)) {
    return makeRelocationError(Graph, Rel, "relocation place overflows");
  }
  return Address;
}

RelocationWriter::RelocationWriter(const LinkGraph &Graph)
    : Graph(Graph),
      Result{std::vector<std::vector<Byte>>(Graph.getSections().size()),
             std::vector<bool>(Graph.getSections().size(), false),
             Graph.getRebases()} {}

LinkExpect<void> RelocationWriter::writeAbsolute(const Relocation &Rel,
                                                 uint8_t Width,
                                                 Endianness Endian,
                                                 uint64_t Value,
                                                 int64_t Addend) {
  if (!writeUnsigned(getContent(Rel.Section), Rel.Offset, Width, Endian,
                     Value)) {
    return makeRelocationError(Graph, Rel, "absolute relocation overflows");
  }
  Result.Rebases.push_back(
      Rebase{Rel.Section, Rel.Offset, Rel.Type, Addend, Width, Rel.Format});
  return {};
}

int64_t getAArch64Branch26Displacement(uint32_t Instruction) noexcept {
  constexpr uint32_t ImmediateMask = UINT32_C(0x03FFFFFF);
  return llvm::SignExtend64<26>(Instruction & ImmediateMask) * 4;
}

int64_t getAArch64AdrImmediate(uint32_t Instruction) noexcept {
  constexpr unsigned LowShift = 29;
  constexpr uint32_t LowMask = UINT32_C(3);
  constexpr unsigned HighShift = 3;
  constexpr uint32_t HighMask = UINT32_C(0x001FFFFC);
  return llvm::SignExtend64<21>(((Instruction >> LowShift) & LowMask) |
                                ((Instruction >> HighShift) & HighMask));
}

uint32_t getAArch64Low12Immediate(uint32_t Instruction) noexcept {
  constexpr unsigned Shift = 10;
  constexpr uint32_t Mask = UINT32_C(0xFFF);
  return (Instruction >> Shift) & Mask;
}

std::optional<unsigned>
getAArch64LoadStoreScale(uint32_t Instruction) noexcept {
  constexpr uint32_t LoadStoreUnsignedImmediateMask = UINT32_C(0x3B000000);
  constexpr uint32_t LoadStoreUnsignedImmediate = UINT32_C(0x39000000);
  constexpr uint32_t VectorQuadWordBits = UINT32_C(0x04800000);
  constexpr unsigned SizeShift = 30;
  constexpr uint32_t SizeMask = UINT32_C(3);
  constexpr unsigned QuadWordScale = 4;
  if ((Instruction & LoadStoreUnsignedImmediateMask) !=
      LoadStoreUnsignedImmediate) {
    return std::nullopt;
  }
  const unsigned Size = (Instruction >> SizeShift) & SizeMask;
  if (Size == 0 && (Instruction & VectorQuadWordBits) == VectorQuadWordBits) {
    return QuadWordScale;
  }
  return Size;
}

} // namespace Internal

LinkExpect<void> applyRelocations(LinkGraph &Graph) {
  if (Graph.RelocationsApplied ||
      Graph.UnwindInfoState == MachOUnwindInfoState::Populated) {
    return Unexpected<Diagnostic>(
        Diagnostic{"link graph relocations already applied"});
  }
  if (auto Valid = Graph.validate(); !Valid) {
    return Unexpected<Diagnostic>(std::move(Valid.error()));
  }
  if (Graph.getEndianness() != getExpectedEndianness(Graph.getTarget())) {
    return Unexpected<Diagnostic>(
        Diagnostic{"target input has wrong endianness"});
  }
  Diagnostic Unsupported{"unsupported relocation target"};
  Unsupported.Kind = DiagnosticKind::Unsupported;
  LinkExpect<Internal::RelocationResult> Result =
      Unexpected<Diagnostic>(std::move(Unsupported));
  switch (Graph.getTarget()) {
  case Target::X86_64:
    Result = Internal::applyX86(Graph);
    break;
  case Target::ARM:
    Result = Internal::applyARM(Graph);
    break;
  case Target::AArch64:
    Result = Internal::applyAArch64(Graph);
    break;
  case Target::RISCV64:
    Result = Internal::applyRISCV(Graph);
    break;
  case Target::S390X:
    Result = Internal::applyS390X(Graph);
    break;
  }
  if (!Result) {
    return Unexpected<Diagnostic>(std::move(Result.error()));
  }
  if (Result->Content.size() != Graph.Sections.size() ||
      Result->Staged.size() != Graph.Sections.size()) {
    return Unexpected<Diagnostic>(
        Diagnostic{"relocation backend returned wrong section count"});
  }
  EXPECTED_TRY(LinkGraph::checkRebaseOverlaps(Result->Rebases));
  for (size_t I = 0; I < Result->Content.size(); ++I) {
    if (Result->Staged[I]) {
      Graph.Sections[I].Content.swap(Result->Content[I]);
    }
  }
  Graph.Rebases.swap(Result->Rebases);
  Graph.RelocationsApplied = true;
  return {};
}

} // namespace Linker
} // namespace LLVM
} // namespace WasmEdge
