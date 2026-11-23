// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "debuginfo/dwarf_reader.h"

#include <llvm/ADT/SmallVector.h>
#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/DebugInfo/DWARF/DWARFDebugLine.h>
#include <llvm/DebugInfo/DWARF/DWARFDie.h>
#include <llvm/DebugInfo/DWARF/DWARFUnit.h>

#include <cstdint>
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

/// The location of D. ConstantsUsable lets a constant entry of a location
/// list win over an overlapping entry that is not in a wasm local.
std::optional<VariableLocation>
locationOf(DWARFDie D, bool ConstantsUsable = false) noexcept;

/// The linear memory address of a global variable: a single address
/// location, or a location list that gives one address at every address,
/// such as one DWARF 5 default entry. A list with a gap gives no address,
/// because the variable is unavailable in the gap.
std::optional<uint64_t>
globalAddress(const std::optional<VariableLocation> &L) noexcept;

/// The address of the variable D, with the same location that the function
/// variables use, so the memory base and the variables agree on each global.
std::optional<uint64_t> globalAddress(DWARFDie D) noexcept;

/// The sorted address ranges where the declaration D is in scope, from its
/// DW_AT_start_scope in Scope. Gives std::nullopt when D has no such
/// attribute, and no ranges when the attribute cannot be read.
std::optional<std::vector<std::pair<uint64_t, uint64_t>>>
startScopeRanges(DWARFDie Scope, DWARFDie D) noexcept;

/// The entries of L, cut to the sorted address ranges. The entries of L
/// must be sorted and disjoint, as locationOf() gives them.
std::vector<LocationEntry>
limitToRanges(const VariableLocation &L,
              const std::vector<std::pair<uint64_t, uint64_t>> &Ranges);

bool coversScope(DWARFDie Scope,
                 const std::vector<LocationEntry> &Entries) noexcept;

/// Tells if the sorted and merged ranges, as startScopeRanges() gives them,
/// cover each address range of Scope.
bool coversScope(
    DWARFDie Scope,
    const std::vector<std::pair<uint64_t, uint64_t>> &Ranges) noexcept;

std::string lineTableFile(const llvm::DWARFDebugLine::LineTable *LT,
                          llvm::DWARFUnit *U, uint64_t Index) noexcept;

std::string declFile(DWARFDie D) noexcept;

std::string callFile(DWARFDie D) noexcept;

unsigned line(DWARFDie D) noexcept;

llvm::StringRef name(DWARFDie D) noexcept;

/// A key that tells DIEs apart across .debug_info and the DWARF 4
/// .debug_types section, which have separate offset spaces.
uint64_t dieKey(DWARFDie D) noexcept;

/// The type of a DIE, also through DW_AT_abstract_origin and
/// DW_AT_specification. The reference resolves in the unit that holds it. A
/// type declaration with DW_AT_signature resolves to the definition in its
/// type unit.
DWARFDie ref(DWARFDie D) noexcept;

/// The inlined subroutines at Address, innermost first, and then the
/// subprogram, as DWARFUnit::getInlinedChainForAddress gives them. It reads
/// only U, never a split DWARF file that U names.
void inlinedChain(llvm::DWARFUnit &U, uint64_t Address,
                  llvm::SmallVectorImpl<DWARFDie> &Chain) noexcept;

/// The declaration of D: the DIE that DW_AT_specification or
/// DW_AT_abstract_origin of D leads to, or D itself.
DWARFDie declarationOf(DWARFDie D) noexcept;

/// True when Param is the parameter that DW_AT_object_pointer names. The
/// attribute comes from Fn or from the first DIE in its specification and
/// abstract origin chain that has it. Param matches directly or through its
/// abstract origins.
bool isObjectPointer(DWARFDie Fn, DWARFDie Param) noexcept;

/// True for a typedef or a qualifier, which keeps the layout of the type
/// that it names.
bool isTransparentQualifier(dwarf::Tag Tag) noexcept;

/// Follows typedefs and qualifiers to the type that they name.
DWARFDie stripAliases(DWARFDie T) noexcept;

bool isSignedType(DWARFDie T) noexcept;

uint64_t byteSize(DWARFDie D) noexcept;

/// The storage size in bits of the type T: its DW_AT_byte_size, or its
/// DW_AT_bit_size rounded up to whole bytes. An enumeration without either
/// takes the size of its underlying type. Gives 0 when no size is known.
uint64_t storageBits(DWARFDie T) noexcept;

/// The width and signedness of an integer, boolean, or enumeration type.
std::optional<std::pair<unsigned, bool>> integerType(DWARFDie T) noexcept;

bool isAggregate(dwarf::Tag Tag) noexcept;

/// True for a lexical block, a try block, or a catch block: a scope inside
/// a function that can hold variables and nested scopes.
bool isLexicalScope(dwarf::Tag Tag) noexcept;

/// The byte offset of a member or base in its parent, or std::nullopt if
/// the offset is not a constant or a lone DW_OP_plus_uconst.
std::optional<uint64_t> memberOffset(DWARFDie D) noexcept;

/// The bit offset of a member in its parent: from DW_AT_data_member_location
/// if it exists, else from DW_AT_data_bit_offset, else 0.
std::optional<uint64_t> memberBitOffset(DWARFDie D) noexcept;

/// The byte offset that a DW_AT_data_member_location value gives in a unit
/// of DWARF Version. Before DWARF 4, DW_FORM_data4 and DW_FORM_data8 point
/// to a location list, so they give no offset.
std::optional<uint64_t> memberOffset(const llvm::DWARFFormValue &V,
                                     uint16_t Version) noexcept;

/// The lexical blocks of a function by address. Each block belongs to its
/// frame, the subprogram or the inlined subroutine around it.
class ScopeIndex {
public:
  /// Adds an address range of a lexical block that is Depth levels deep.
  void add(DWARFDie Frame, DWARFDie Block, uint32_t Depth, uint64_t Low,
           uint64_t High);

  /// Builds the search index after the last add, and frees the added ranges.
  void build() noexcept;

  /// The innermost lexical block of the frame at the address, else the frame.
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
