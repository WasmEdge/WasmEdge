// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "debuginfo/dwarf_reader.h"

#include <llvm/ADT/SmallVector.h>
#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/DebugInfo/DWARF/DWARFDebugLine.h>
#include <llvm/DebugInfo/DWARF/DWARFDie.h>
#include <llvm/DebugInfo/DWARF/DWARFUnit.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/LLVMContext.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace WasmEdge::LLVM::DebugInfo {

using llvm::DWARFDie;
namespace dwarf = llvm::dwarf;

inline constexpr uint32_t MaxDepth = 128;

struct VariableLocation {
  std::optional<WasmLocation> Single;
  std::vector<LocationEntry> Ranges;
};

/// ConstantsUsable: see normalizeLocationEntries.
std::optional<VariableLocation>
locationOf(DWARFDie D, bool ConstantsUsable = false) noexcept;

/// Gives nothing for a location list with a gap.
std::optional<uint64_t>
globalAddress(const std::optional<VariableLocation> &L) noexcept;

std::optional<uint64_t> globalAddress(DWARFDie D) noexcept;

/// The scope ranges from DW_AT_start_scope: std::nullopt without it, empty if
/// unreadable.
std::optional<std::vector<std::pair<uint64_t, uint64_t>>>
startScopeRanges(DWARFDie Scope, DWARFDie D) noexcept;

/// Entries must be sorted and disjoint.
std::vector<LocationEntry>
limitToRanges(const VariableLocation &L,
              const std::vector<std::pair<uint64_t, uint64_t>> &Ranges);

bool coversScope(DWARFDie Scope,
                 const std::vector<LocationEntry> &Entries) noexcept;

/// Ranges must be sorted and merged.
bool coversScope(
    DWARFDie Scope,
    const std::vector<std::pair<uint64_t, uint64_t>> &Ranges) noexcept;

std::string lineTableFile(const llvm::DWARFDebugLine::LineTable *LT,
                          llvm::DWARFUnit *U, uint64_t Index) noexcept;

/// Without the sequences at address 0, which older linkers use for dead code;
/// nullptr if it has none.
std::unique_ptr<llvm::DWARFDebugLine::LineTable>
withoutDeadSequences(const llvm::DWARFDebugLine::LineTable &LT);

std::string declFile(DWARFDie D) noexcept;

std::string callFile(DWARFDie D) noexcept;

unsigned line(DWARFDie D) noexcept;

llvm::StringRef name(DWARFDie D) noexcept;

/// Unique across .debug_info and .debug_types.
uint64_t dieKey(DWARFDie D) noexcept;

DWARFDie ref(DWARFDie D) noexcept;

/// Innermost first. Never reads a split DWARF file.
void inlinedChain(llvm::DWARFUnit &U, uint64_t Address,
                  llvm::SmallVectorImpl<DWARFDie> &Chain) noexcept;

DWARFDie declarationOf(DWARFDie D) noexcept;

bool isObjectPointer(DWARFDie Fn, DWARFDie Param) noexcept;

bool isTransparentQualifier(dwarf::Tag Tag) noexcept;

DWARFDie stripAliases(DWARFDie T) noexcept;

bool isSignedType(DWARFDie T) noexcept;

uint64_t byteSize(DWARFDie D) noexcept;

/// In bits, or 0 if unknown.
uint64_t storageBits(DWARFDie T) noexcept;

std::optional<std::pair<unsigned, bool>> integerType(DWARFDie T) noexcept;

/// The integer DW_AT_const_value of D, in the width of Type.
llvm::ConstantInt *
integerConstantOf(llvm::LLVMContext &Ctx, DWARFDie D,
                  std::optional<std::pair<unsigned, bool>> Type) noexcept;

bool isAggregate(dwarf::Tag Tag) noexcept;

bool isLexicalScope(dwarf::Tag Tag) noexcept;

std::optional<uint64_t> memberOffset(DWARFDie D) noexcept;

std::optional<uint64_t> memberBitOffset(DWARFDie D) noexcept;

/// Before DWARF 4, data4 and data8 forms are location lists.
std::optional<uint64_t> memberOffset(const llvm::DWARFFormValue &V,
                                     uint16_t Version) noexcept;

/// Lexical blocks by address, for each subprogram or inlined subroutine.
class ScopeIndex {
public:
  void add(DWARFDie Frame, DWARFDie Block, uint32_t Depth, uint64_t Low,
           uint64_t High);

  /// Call after the last add.
  void build() noexcept;

  /// The innermost block of the frame at the address, else the frame.
  DWARFDie innermost(DWARFDie Frame, uint64_t Addr) const noexcept;

private:
  struct Range {
    uint64_t Low;
    uint64_t High;
    uint32_t Depth;
    DWARFDie Block;
  };
  std::unordered_map<uint64_t, std::vector<Range>> Ranges;
  std::unordered_map<uint64_t, std::vector<AddressSpan<DWARFDie>>> Spans;
};

} // namespace WasmEdge::LLVM::DebugInfo
