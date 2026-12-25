// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/loader/name_section.h - Name section reader --------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Readers of the name section.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/errcode.h"
#include "common/span.h"
#include "common/types.h"
#include "loader/filemgr.h"

#include <cstdint>
#include <string>
#include <utility>

namespace WasmEdge {
namespace Loader {

inline constexpr Byte ModuleNameSubsection = 0;
inline constexpr Byte FunctionNameSubsection = 1;
inline constexpr Byte LocalNameSubsection = 2;
inline constexpr Byte TypeNameSubsection = 4;
inline constexpr Byte TableNameSubsection = 5;
inline constexpr Byte MemoryNameSubsection = 6;
inline constexpr Byte GlobalNameSubsection = 7;
inline constexpr Byte ElemNameSubsection = 8;
inline constexpr Byte DataNameSubsection = 9;
inline constexpr Byte FieldNameSubsection = 10;
inline constexpr Byte TagNameSubsection = 11;

/// Visits each subsection until an error. Does not check order or repeats.
template <typename VisitorT>
Expect<void> forEachNameSubsection(Span<const Byte> Data, VisitorT &&Visit) {
  FileMgr Mgr;
  EXPECTED_TRY(Mgr.setCode(Data));
  while (Mgr.getRemainSize() > 0) {
    EXPECTED_TRY(Byte Id, Mgr.readByte());
    EXPECTED_TRY(uint32_t Size, Mgr.readU32());
    if (Size > Mgr.getRemainSize()) {
      return Unexpect(ErrCode::Value::LengthOutOfBounds);
    }
    const auto Start = Mgr.getOffset();
    Visit(Id, Data.subspan(Start, Size));
    Mgr.seek(Start + Size);
  }
  return {};
}

/// Reads the name of the module name subsection.
inline Expect<std::string> readModuleName(Span<const Byte> Data) {
  FileMgr Mgr;
  EXPECTED_TRY(Mgr.setCode(Data));
  EXPECTED_TRY(std::string Name, Mgr.readName());
  if (Mgr.getRemainSize() != 0) {
    return Unexpect(ErrCode::Value::SectionSizeMismatch);
  }
  return Name;
}

/// Visits each index and name until an error. Does not check order or repeats.
template <typename VisitorT>
Expect<void> readNameMap(Span<const Byte> Data, VisitorT &&Visit) {
  FileMgr Mgr;
  EXPECTED_TRY(Mgr.setCode(Data));
  EXPECTED_TRY(uint32_t Count, Mgr.readU32());
  for (uint32_t I = 0; I < Count; ++I) {
    EXPECTED_TRY(uint32_t Index, Mgr.readU32());
    EXPECTED_TRY(std::string Name, Mgr.readName());
    Visit(Index, std::move(Name));
  }
  if (Mgr.getRemainSize() != 0) {
    return Unexpect(ErrCode::Value::SectionSizeMismatch);
  }
  return {};
}

/// Visits each index, index in its name map, and name until an error. Does not
/// check order or repeats.
template <typename VisitorT>
Expect<void> readIndirectNameMap(Span<const Byte> Data, VisitorT &&Visit) {
  FileMgr Mgr;
  EXPECTED_TRY(Mgr.setCode(Data));
  EXPECTED_TRY(uint32_t Count, Mgr.readU32());
  for (uint32_t I = 0; I < Count; ++I) {
    EXPECTED_TRY(uint32_t Index, Mgr.readU32());
    EXPECTED_TRY(uint32_t NameCount, Mgr.readU32());
    for (uint32_t J = 0; J < NameCount; ++J) {
      EXPECTED_TRY(uint32_t SubIndex, Mgr.readU32());
      EXPECTED_TRY(std::string Name, Mgr.readName());
      Visit(Index, SubIndex, std::move(Name));
    }
  }
  if (Mgr.getRemainSize() != 0) {
    return Unexpect(ErrCode::Value::SectionSizeMismatch);
  }
  return {};
}

} // namespace Loader
} // namespace WasmEdge
