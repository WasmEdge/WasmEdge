// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "loader/print.h"

#include "common/errinfo.h"

#include <array>
#include <iterator>

using namespace std::literals;

namespace WasmEdge {
namespace Loader {

// Print custom section. See "include/loader/print.h".
void Printer::printSection(const AST::CustomSection &Sec,
                           std::string_view Place) {
  // Custom section: (@custom name place content). The names print as
  // identifiers, so the text does not repeat the name section.
  if (Sec.getName() == "name"sv) {
    return;
  }
  startLine();
  Out += "(@custom "sv;
  printString(Sec.getName());
  if (Place.empty()) {
    Out += " (before first) "sv;
  } else {
    fmt::format_to(std::back_inserter(Out), " (after {}) "sv, Place);
  }
  if (IsSkeleton) {
    Out += "...)"sv;
    return;
  }
  printString(Sec.getContent());
  Out += ')';
}

// Print type section. See "include/loader/print.h".
Expect<void> Printer::printSection(const AST::TypeSection &Sec) {
  // Type section: (type ...)* with (rec ...) around a recursive type group.
  const auto STypes = Sec.getContent();
  bool IsInRec = false;
  for (uint32_t I = 0; I < STypes.size(); I++) {
    const auto RecInfo = STypes[I].getRecursiveInfo();
    if (!IsInRec && STypes[I].isInRecType()) {
      startLine();
      Out += "(rec"sv;
      Indent++;
      IsInRec = true;
    }
    printType(STypes[I], I);
    if (IsInRec &&
        (RecInfo.Index + 1 >= RecInfo.RecTypeSize || I + 1 == STypes.size())) {
      Indent--;
      startLine();
      Out += ')';
      IsInRec = false;
    }
  }
  return {};
}

// Print import section. See "include/loader/print.h".
Expect<void> Printer::printSection(const AST::ImportSection &Sec) {
  // Import section: (import ...)*. Each external type counts its own indices.
  std::array<uint32_t, 5> NextIdx{};
  for (const auto &Desc : Sec.getContent()) {
    const auto Type = static_cast<size_t>(Desc.getExternalType());
    printDesc(Desc, Type < NextIdx.size() ? NextIdx[Type]++ : 0);
  }
  return {};
}

// Print function section. See "include/loader/print.h".
Expect<void> Printer::printSection(const AST::FunctionSection &) {
  // Function section: a function prints with its code segment.
  return {};
}

// Print table section. See "include/loader/print.h".
Expect<void> Printer::printSection(const AST::TableSection &Sec) {
  // Table section: (table ...)*.
  uint32_t Idx = ImportCounts[static_cast<size_t>(ExternalType::Table)];
  for (const auto &Seg : Sec.getContent()) {
    printSegment(Seg, Idx++);
  }
  return {};
}

// Print memory section. See "include/loader/print.h".
Expect<void> Printer::printSection(const AST::MemorySection &Sec) {
  // Memory section: (memory id memorytype)*.
  uint32_t Idx = ImportCounts[static_cast<size_t>(ExternalType::Memory)];
  for (const auto &Type : Sec.getContent()) {
    startLine();
    Out += "(memory"sv;
    printId(IndexSpace::Memory, Idx++);
    Out += ' ';
    printType(Type);
    Out += ')';
  }
  return {};
}

// Print tag section. See "include/loader/print.h".
Expect<void> Printer::printSection(const AST::TagSection &Sec) {
  // Tag section: (tag id typeuse)*.
  uint32_t Idx = ImportCounts[static_cast<size_t>(ExternalType::Tag)];
  for (const auto &Type : Sec.getContent()) {
    startLine();
    Out += "(tag"sv;
    printId(IndexSpace::Tag, Idx++);
    printType(Type);
    Out += ')';
  }
  return {};
}

// Print global section. See "include/loader/print.h".
Expect<void> Printer::printSection(const AST::GlobalSection &Sec) {
  // Global section: (global ...)*.
  uint32_t Idx = ImportCounts[static_cast<size_t>(ExternalType::Global)];
  for (const auto &Seg : Sec.getContent()) {
    printSegment(Seg, Idx++);
  }
  return {};
}

// Print export section. See "include/loader/print.h".
Expect<void> Printer::printSection(const AST::ExportSection &Sec) {
  // Export section: (export ...)*.
  for (const auto &Desc : Sec.getContent()) {
    printDesc(Desc);
  }
  return {};
}

// Print start section. See "include/loader/print.h".
Expect<void> Printer::printSection(const AST::StartSection &Sec) {
  // Start section: (start funcidx).
  if (Sec.getContent()) {
    startLine();
    Out += "(start "sv;
    printIndex(IndexSpace::Func, *Sec.getContent());
    Out += ')';
  }
  return {};
}

// Print element section. See "include/loader/print.h".
Expect<void> Printer::printSection(const AST::ElementSection &Sec) {
  // Element section: (elem ...)*.
  uint32_t Idx = 0;
  for (const auto &Seg : Sec.getContent()) {
    printSegment(Seg, Idx++);
  }
  return {};
}

// Print datacount section. See "include/loader/print.h".
Expect<void> Printer::printSection(const AST::DataCountSection &) {
  // Datacount section: the text has no field for the count.
  return {};
}

// Print code section. See "include/loader/print.h".
Expect<void> Printer::printSection(const AST::CodeSection &Sec) {
  // Code section: (func ...)*.
  uint32_t Idx = ImportCounts[static_cast<size_t>(ExternalType::Function)];
  for (const auto &Seg : Sec.getContent()) {
    EXPECTED_TRY(printSegment(Seg, Idx++).map_error([](auto E) {
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Sec_Code));
      return E;
    }));
  }
  return {};
}

// Print data section. See "include/loader/print.h".
Expect<void> Printer::printSection(const AST::DataSection &Sec) {
  // Data section: (data ...)*.
  uint32_t Idx = 0;
  for (const auto &Seg : Sec.getContent()) {
    printSegment(Seg, Idx++);
  }
  return {};
}

} // namespace Loader
} // namespace WasmEdge
