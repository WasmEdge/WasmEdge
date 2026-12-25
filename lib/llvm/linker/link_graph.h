// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/expected.h"
#include "common/span.h"
#include "common/types.h"

namespace WasmEdge {
namespace LLVM {
namespace Linker {

enum class Target : uint8_t { X86_64, ARM, AArch64, RISCV64, S390X };
enum class Endianness : uint8_t { Little, Big };

constexpr Endianness getExpectedEndianness(Target Value) noexcept {
  return Value == Target::S390X ? Endianness::Big : Endianness::Little;
}
enum class SectionKind : uint8_t { Text, ReadOnly, Data, BSS, Unwind };
enum class SectionPurpose : uint8_t {
  Default,
  EHFrame,
  PData,
  XData,
  CompactUnwind,
  UnwindInfo,
  ARMExidx,
};
enum class ObjectFormat : uint8_t { ELF, MachO, COFF };
enum class MachOUnwindInfoState : uint8_t { None, Reserved, Populated };

using SectionId = uint32_t;
using SymbolId = uint32_t;
inline constexpr SectionId InvalidSectionId = UINT32_MAX;
inline constexpr SymbolId InvalidSymbolId = UINT32_MAX;
inline constexpr uint8_t NoPatch = 0;
inline constexpr uint8_t BytePatch = 1;
inline constexpr uint8_t HalfPatch = 2;
inline constexpr uint8_t WordPatch = 4;
inline constexpr uint8_t DoubleWordPatch = 8;
inline constexpr uint8_t MinimumRebaseWidth = 1;

struct SectionAnchor {
  SectionId Section;
  bool After;
};

struct Section {
  std::string Name;
  SectionKind Kind;
  uint64_t Alignment;
  uint64_t VirtualSize = 0;
  uint64_t Address = 0;
  uint64_t FileOffset = 0;
  std::vector<Byte> Content{};
  SectionPurpose Purpose = SectionPurpose::Default;
  uint64_t InputAddress = 0;
  std::optional<SectionId> LinkedSection = std::nullopt;
  std::optional<SectionAnchor> Anchor = std::nullopt;
};

struct EHFrameReference {
  SectionId Section;
  uint64_t Offset;
  SymbolId Symbol;
  int64_t Addend = 0;
};

struct CompactUnwindRecord {
  SymbolId Function;
  uint32_t Length;
  uint32_t Encoding;
  std::optional<SymbolId> Personality;
  std::optional<SymbolId> LSDA;
  std::optional<SymbolId> FDE;
};

struct MachOBuildToolVersion {
  uint32_t Tool;
  uint32_t Version;
};

struct MachOBuildVersion {
  uint32_t Platform;
  uint32_t MinimumOS;
  uint32_t SDK;
  std::vector<MachOBuildToolVersion> Tools;
  bool VersionMin = false;
};

struct Symbol {
  std::string Name;
  SectionId Section;
  uint64_t Offset;
  uint64_t Size;
  bool Exported;
  std::optional<std::string> ExportName = std::nullopt;
  bool Global = false;
  bool Thumb = false;
  bool Protected = false;
  bool Function = true;

  const std::string &getExportedName() const noexcept {
    return ExportName ? *ExportName : Name;
  }
};

struct Relocation {
  SectionId Section;
  uint64_t Offset;
  uint32_t Type;
  SymbolId Symbol;
  int64_t Addend;
  bool AddendIsImplicit = false;
  ObjectFormat Format = ObjectFormat::ELF;
  uint8_t PatchSize = NoPatch;
};

struct Rebase {
  SectionId Section;
  uint64_t Offset;
  uint32_t Type;
  int64_t Addend;
  uint8_t Width = NoPatch;
  ObjectFormat Format = ObjectFormat::ELF;
};

enum class DiagnosticKind : uint8_t { Malformed, Unsupported, IO };

struct Diagnostic {
  explicit Diagnostic(std::string Value) : Message(std::move(Value)) {}

  std::string Message;
  std::optional<SectionId> Section;
  std::optional<SymbolId> Symbol;
  std::optional<uint32_t> RelocationType;
  std::optional<uint64_t> Offset;
  std::string SectionName;
  std::string SymbolName;
  DiagnosticKind Kind = DiagnosticKind::Malformed;
};

template <typename T> using LinkExpect = Expected<T, Diagnostic>;

inline Unexpected<Diagnostic> makeDiagnosticError(Diagnostic Value) {
  return Unexpected<Diagnostic>(std::move(Value));
}

inline Unexpected<Diagnostic>
makeDiagnosticError(std::string Message,
                    DiagnosticKind Kind = DiagnosticKind::Malformed) {
  Diagnostic Value{std::move(Message)};
  Value.Kind = Kind;
  return Unexpected<Diagnostic>(std::move(Value));
}

inline Unexpected<Diagnostic>
makeSectionError(std::string Message, const Section &Value,
                 std::optional<SectionId> Id,
                 std::optional<uint64_t> Offset = std::nullopt,
                 DiagnosticKind Kind = DiagnosticKind::Malformed) {
  Diagnostic Diag{std::move(Message)};
  Diag.Section = Id;
  Diag.Offset = Offset;
  Diag.SectionName = Value.Name;
  Diag.Kind = Kind;
  return Unexpected<Diagnostic>(std::move(Diag));
}

std::optional<uint8_t> getRelocationPatchSize(ObjectFormat Format,
                                              Target TargetValue, uint32_t Type,
                                              uint8_t MetadataSize) noexcept;

class ObjectReader;
namespace Internal {
bool isRISCVSymbolDifferenceAdd(const Relocation &Value) noexcept;
bool isRISCVSymbolDifferenceSub(const Relocation &Value) noexcept;
} // namespace Internal

class LinkGraph {
public:
  LinkGraph(Target TargetValue, Endianness EndianValue,
            ObjectFormat FormatValue = ObjectFormat::ELF) noexcept
      : TargetValue(TargetValue), EndianValue(EndianValue),
        FormatValue(FormatValue) {}
  LinkGraph(const LinkGraph &) = default;
  LinkGraph &operator=(const LinkGraph &Other);
  LinkGraph(LinkGraph &&Other) noexcept;
  LinkGraph &operator=(LinkGraph &&Other) noexcept;
  void swap(LinkGraph &Other) noexcept;

  LinkExpect<void> beginInput(std::string_view Name);
  LinkExpect<SectionId> addSection(Section Value);
  LinkExpect<SymbolId> addSymbol(Symbol Value);
  LinkExpect<void> addRelocation(Relocation Value);
  LinkExpect<void> addRebase(Rebase Value);
  LinkExpect<void> addEHFrameReference(EHFrameReference Value);
  LinkExpect<void> addCompactUnwind(CompactUnwindRecord Value);
  LinkExpect<void> addMachOBuildVersion(MachOBuildVersion Value);
  LinkExpect<void> pruneUnreferencedMachOEHFrame();
  LinkExpect<void> validate() const;
  LinkExpect<void> setSectionAddress(SectionId Id, uint64_t Address);
  LinkExpect<void> setSectionFileOffset(SectionId Id, uint64_t FileOffset);
  LinkExpect<void> setLinkedSection(SectionId Id, SectionId Linked);
  LinkExpect<void> setImageBase(uint64_t Address);
  LinkExpect<void> setELFFlags(uint32_t Flags);
  Target getTarget() const noexcept { return TargetValue; }
  Endianness getEndianness() const noexcept { return EndianValue; }
  ObjectFormat getFormat() const noexcept { return FormatValue; }
  uint32_t getELFFlags() const noexcept { return ELFFlags; }
  uint64_t getImageBase() const noexcept { return ImageBase; }
  const std::vector<Section> &getSections() const noexcept { return Sections; }
  const std::vector<Symbol> &getSymbols() const noexcept { return Symbols; }
  const std::vector<Relocation> &getRelocations() const noexcept {
    return Relocations;
  }
  const std::vector<Rebase> &getRebases() const noexcept { return Rebases; }
  const std::vector<EHFrameReference> &getEHFrameReferences() const noexcept {
    return EHFrameReferences;
  }
  const std::vector<CompactUnwindRecord> &getCompactUnwind() const noexcept {
    return CompactUnwind;
  }
  const std::vector<MachOBuildVersion> &getMachOBuildVersions() const noexcept {
    return MachOBuildVersions;
  }
  bool isRelocated() const noexcept { return RelocationsApplied; }
  MachOUnwindInfoState getMachOUnwindInfoState() const noexcept {
    return UnwindInfoState;
  }

private:
  Target TargetValue;
  Endianness EndianValue;
  ObjectFormat FormatValue;
  uint32_t ELFFlags = 0;
  uint64_t ImageBase = 0;
  std::optional<std::string> InputName;
  std::vector<Section> Sections;
  std::vector<Symbol> Symbols;
  std::unordered_map<std::string, SymbolId> SymbolNames;
  std::vector<Relocation> Relocations;
  std::vector<Rebase> Rebases;
  std::vector<EHFrameReference> EHFrameReferences;
  std::vector<CompactUnwindRecord> CompactUnwind;
  std::vector<MachOBuildVersion> MachOBuildVersions;
  MachOUnwindInfoState UnwindInfoState = MachOUnwindInfoState::None;
  bool RelocationsApplied = false;
  /// Set after the relocation overlap check passes and cleared whenever a
  /// relocation record or its place changes.
  mutable bool RelocationOverlapsChecked = false;

  friend LinkExpect<void> applyRelocations(LinkGraph &);
  friend LinkExpect<bool> insertBranchThunks(LinkGraph &);
  friend LinkExpect<bool> splitTextSections(LinkGraph &, uint64_t);
  friend class ObjectReader;
  friend Expect<void> convertCompactUnwindToEHFrame(LinkGraph &);
  friend Expect<void> reserveMachOUnwindInfo(LinkGraph &);
  friend Expect<void> fitMachOUnwindInfo(LinkGraph &);
  friend Expect<void> populateMachOUnwindInfo(LinkGraph &, uint64_t);
  friend Expect<void> normalizeMachOEHFrame(LinkGraph &);
  std::optional<SymbolId> findSymbol(const std::string &Name) const;
  LinkExpect<void> checkNotRelocated() const;
  LinkExpect<void> checkMutable() const;
  LinkExpect<void> checkSection(const Section &Value,
                                std::optional<SectionId> Id) const;
  LinkExpect<void> checkSymbol(const Symbol &Value,
                               std::optional<SymbolId> Id) const;
  LinkExpect<void> checkRelocation(const Relocation &Value) const;
  LinkExpect<void> checkRebase(const Rebase &Value) const;
  LinkExpect<void> validateSections() const;
  LinkExpect<void> validateUnwindInfoState() const;
  LinkExpect<void> validateSymbols() const;
  LinkExpect<void> validateRelocations() const;
  LinkExpect<void> validateRebases() const;
  LinkExpect<void> validateCompactUnwind() const;
  static LinkExpect<void>
  checkRelocationOverlaps(Target TargetValue, Span<const Relocation> Values);
  static LinkExpect<void> checkRebaseOverlaps(Span<const Rebase> Values);
  /// Replace EH frame contents, drop the relocations they absorbed, and keep
  /// each absorbed function association as an EH frame reference.
  LinkExpect<void> commitNormalizedEHFrame(
      std::vector<std::pair<SectionId, std::vector<Byte>>> Content,
      Span<const uint8_t> RemoveRelocations,
      std::vector<EHFrameReference> AddReferences);
  LinkExpect<void>
  addSynthesizedEHFrame(std::optional<SectionId> Existing, Section Value,
                        std::vector<EHFrameReference> References);
  LinkExpect<void> reserveMachOUnwindInfoSection(Section Value);
  /// Shrink the reserved unwind info section before relocation.
  LinkExpect<void> shrinkMachOUnwindInfoSection(SectionId Id, uint64_t Size);
  LinkExpect<void> populateMachOUnwindInfoSection(SectionId Id,
                                                  std::vector<Byte> Content);
};

namespace Internal {
/// Name of an exported or global symbol without the Mach-O symbol prefix.
std::optional<std::string_view> getSemanticSymbolName(const LinkGraph &Graph,
                                                      const Symbol &Value);
std::optional<uint64_t> getSymbolAddress(const LinkGraph &Graph,
                                         const Symbol &Value) noexcept;
} // namespace Internal

} // namespace Linker
} // namespace LLVM
} // namespace WasmEdge
