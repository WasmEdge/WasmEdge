// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "linker/link_graph.h"

#include <cstdint>
#include <optional>
#include <vector>

namespace WasmEdge {
namespace LLVM {
namespace Linker {

namespace Internal {

struct Placement {
  uint64_t Address = 0;
  uint64_t FileOffset = 0;
};

std::vector<SectionId> getSectionsOfKind(const LinkGraph &Graph,
                                         SectionKind Kind);
std::vector<SectionId> placeAnchoredSections(const LinkGraph &Graph,
                                             Span<const SectionId> Order);
LinkExpect<void> applyPlacements(LinkGraph &Graph,
                                 Span<const Placement> Placements,
                                 uint64_t ImageBase);

struct SectionOwner {
  SectionId Id;
  const Section *Value;
  uint64_t Offset;
};

/// Nonempty laid-out sections that a filter selects, sorted by address.
/// Sections do not overlap, so the last one at or before an address owns it.
class SectionIndex {
public:
  template <typename Filter>
  SectionIndex(const LinkGraph &Graph, Filter &&Matches) : Graph(Graph) {
    for (SectionId I = 0; I < Graph.getSections().size(); ++I) {
      if (Graph.getSections()[I].VirtualSize != 0 &&
          Matches(Graph.getSections()[I])) {
        Ids.push_back(I);
      }
    }
    sortByAddress();
  }
  explicit SectionIndex(const LinkGraph &Graph)
      : SectionIndex(Graph, [](const Section &) { return true; }) {}

  std::optional<SectionOwner> findOwner(uint64_t Address) const noexcept;

private:
  void sortByAddress();

  const LinkGraph &Graph;
  std::vector<SectionId> Ids;
};

} // namespace Internal

LinkExpect<void> layout(LinkGraph &Graph, uint64_t ImageBase = 0,
                        uint64_t SegmentAlignment = 1);

} // namespace Linker
} // namespace LLVM
} // namespace WasmEdge
