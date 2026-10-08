// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "debuginfo/dwarf_reader.h"

#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/DebugInfo/DWARF/DWARFDebugLine.h>
#include <llvm/DebugInfo/DWARF/DWARFDie.h>
#include <llvm/DebugInfo/DWARF/DWARFUnit.h>

#include <cstdint>
#include <optional>
#include <string>

namespace WasmEdge::LLVM::DebugInfo {

using llvm::DWARFDie;
namespace dwarf = llvm::dwarf;

inline constexpr uint32_t MaxDepth = 128;

std::string lineTableFile(const llvm::DWARFDebugLine::LineTable *LT,
                          llvm::DWARFUnit *U, uint64_t Index) noexcept;

std::string declFile(DWARFDie D) noexcept;

unsigned line(DWARFDie D) noexcept;

llvm::StringRef name(DWARFDie D) noexcept;

/// Unique across .debug_info and .debug_types.
uint64_t dieKey(DWARFDie D) noexcept;

DWARFDie ref(DWARFDie D) noexcept;

DWARFDie declarationOf(DWARFDie D) noexcept;

bool isObjectPointer(DWARFDie Fn, DWARFDie Param) noexcept;

bool isTransparentQualifier(dwarf::Tag Tag) noexcept;

DWARFDie stripAliases(DWARFDie T) noexcept;

bool isSignedType(DWARFDie T) noexcept;

uint64_t byteSize(DWARFDie D) noexcept;

/// In bits, or 0 if unknown.
uint64_t storageBits(DWARFDie T) noexcept;

bool isAggregate(dwarf::Tag Tag) noexcept;

bool isLexicalScope(dwarf::Tag Tag) noexcept;

std::optional<uint64_t> memberOffset(DWARFDie D) noexcept;

std::optional<uint64_t> memberBitOffset(DWARFDie D) noexcept;

/// Before DWARF 4, data4 and data8 forms are location lists.
std::optional<uint64_t> memberOffset(const llvm::DWARFFormValue &V,
                                     uint16_t Version) noexcept;

} // namespace WasmEdge::LLVM::DebugInfo
