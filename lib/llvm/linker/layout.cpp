// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "linker/layout.h"

#include "linker/byte_io.h"

#include <llvm/Support/MathExtras.h>

#include <algorithm>
#include <array>
#include <iterator>
#include <numeric>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace LLVM {
namespace Linker {

namespace {

enum class SectionOrder : uint8_t {
  Text,
  ReadOnly,
  Unwind,
  Data,
  BSS,
  Invalid = UINT8_MAX,
};

SectionOrder kindOrder(SectionKind Kind) noexcept {
  switch (Kind) {
  case SectionKind::Text:
    return SectionOrder::Text;
  case SectionKind::ReadOnly:
    return SectionOrder::ReadOnly;
  case SectionKind::Unwind:
    return SectionOrder::Unwind;
  case SectionKind::Data:
    return SectionOrder::Data;
  case SectionKind::BSS:
    return SectionOrder::BSS;
  }
  return SectionOrder::Invalid;
}

} // namespace

std::vector<SectionId> Internal::sectionsOfKind(const LinkGraph &Graph,
                                                SectionKind Kind) {
  const auto &Sections = Graph.sections();
  std::vector<SectionId> Result;
  for (SectionId Id = 0; Id < Sections.size(); ++Id)
    if (Sections[Id].Kind == Kind)
      Result.push_back(Id);
  std::sort(Result.begin(), Result.end(), [&](SectionId Left, SectionId Right) {
    return std::tie(Sections[Left].Name, Left) <
           std::tie(Sections[Right].Name, Right);
  });
  return placeAnchoredSections(Graph, Result);
}

std::vector<SectionId>
Internal::placeAnchoredSections(const LinkGraph &Graph,
                                Span<const SectionId> Order) {
  const auto &Sections = Graph.sections();
  std::vector<bool> Listed(Sections.size());
  for (const SectionId Id : Order)
    Listed[Id] = true;
  auto Anchored = [&](SectionId Id) {
    const auto &Anchor = Sections[Id].Anchor;
    return Anchor && Anchor->Section < Sections.size() &&
           Listed[Anchor->Section] && !Sections[Anchor->Section].Anchor;
  };
  std::unordered_map<SectionId, std::array<std::vector<SectionId>, 2>> Children;
  for (const SectionId Id : Order)
    if (Anchored(Id)) {
      const auto &Anchor = *Sections[Id].Anchor;
      Children[Anchor.Section][Anchor.After ? 1 : 0].push_back(Id);
    }
  std::vector<SectionId> Result;
  Result.reserve(Order.size());
  for (const SectionId Id : Order) {
    if (Anchored(Id))
      continue;
    const auto Found = Children.find(Id);
    if (Found == Children.end()) {
      Result.push_back(Id);
      continue;
    }
    const auto &[Before, After] = Found->second;
    Result.insert(Result.end(), Before.begin(), Before.end());
    Result.push_back(Id);
    Result.insert(Result.end(), After.begin(), After.end());
  }
  return Result;
}

LinkExpect<void> Internal::applyPlacements(LinkGraph &Graph,
                                           Span<const Placement> Placements,
                                           uint64_t ImageBase) {
  EXPECTED_TRY(Graph.setImageBase(ImageBase));
  for (SectionId Id = 0; Id < Placements.size(); ++Id) {
    EXPECTED_TRY(Graph.setSectionAddress(Id, Placements[Id].Address));
    EXPECTED_TRY(Graph.setSectionFileOffset(Id, Placements[Id].FileOffset));
  }
  return {};
}

void Internal::SectionIndex::sortByAddress() {
  std::stable_sort(
      Ids.begin(), Ids.end(), [this](SectionId Left, SectionId Right) {
        return Graph.sections()[Left].Address < Graph.sections()[Right].Address;
      });
}

std::optional<Internal::SectionOwner>
Internal::SectionIndex::owner(uint64_t Address) const noexcept {
  auto Iter =
      std::upper_bound(Ids.begin(), Ids.end(), Address,
                       [this](uint64_t Value, SectionId Candidate) {
                         return Value < Graph.sections()[Candidate].Address;
                       });
  if (Iter == Ids.begin())
    return std::nullopt;
  const SectionId Id = *std::prev(Iter);
  const auto &Value = Graph.sections()[Id];
  const uint64_t Offset = Address - Value.Address;
  if (Offset >= Value.VirtualSize)
    return std::nullopt;
  return SectionOwner{Id, &Value, Offset};
}

LinkExpect<void> layout(LinkGraph &Graph, uint64_t ImageBase,
                        uint64_t SegmentAlignment) {
  if (!llvm::isPowerOf2_64(SegmentAlignment)) {
    return diagnosticError("invalid segment alignment");
  }
  if (Graph.relocationsApplied()) {
    return diagnosticError("cannot layout relocated link graph");
  }
  EXPECTED_TRY(Graph.validate());

  const auto &Sections = Graph.sections();
  std::vector<SectionId> Order(Sections.size());
  std::iota(Order.begin(), Order.end(), SectionId{0});
  std::sort(Order.begin(), Order.end(), [&](SectionId Left, SectionId Right) {
    const auto &L = Sections[Left];
    const auto &R = Sections[Right];
    const auto LeftOrder = kindOrder(L.Kind);
    const auto RightOrder = kindOrder(R.Kind);
    return std::tie(LeftOrder, L.Name, Left) <
           std::tie(RightOrder, R.Name, Right);
  });
  Order = Internal::placeAnchoredSections(Graph, Order);

  std::vector<Internal::Placement> Placements(Sections.size());
  uint64_t Address = ImageBase;
  uint64_t FileOffset = 0;
  SectionOrder Previous = SectionOrder::Invalid;
  for (const SectionId Id : Order) {
    const auto &SectionValue = Sections[Id];
    const auto Current = kindOrder(SectionValue.Kind);
    if (Previous != SectionOrder::Invalid && Current != Previous &&
        !Internal::checkedAlign(Address, SegmentAlignment, Address)) {
      return sectionError("section segment alignment overflows", SectionValue,
                          Id);
    }
    if (!Internal::checkedAlign(Address, SectionValue.Alignment, Address)) {
      return sectionError("section address alignment overflows", SectionValue,
                          Id);
    }
    if (SectionValue.Kind != SectionKind::BSS &&
        !Internal::checkedAlign(FileOffset, SectionValue.Alignment,
                                FileOffset)) {
      return sectionError("section file offset alignment overflows",
                          SectionValue, Id);
    }
    Placements[Id] = Internal::Placement{
        Address, SectionValue.Kind == SectionKind::BSS ? 0 : FileOffset};
    if (!Internal::addUnsigned(Address, SectionValue.VirtualSize, Address)) {
      return sectionError("section virtual size overflows", SectionValue, Id);
    }
    if (SectionValue.Kind != SectionKind::BSS &&
        !Internal::addUnsigned(FileOffset, SectionValue.Content.size(),
                               FileOffset)) {
      return sectionError("section file size overflows", SectionValue, Id);
    }
    Previous = Current;
  }

  return Internal::applyPlacements(Graph, Placements, ImageBase);
}

} // namespace Linker
} // namespace LLVM
} // namespace WasmEdge
