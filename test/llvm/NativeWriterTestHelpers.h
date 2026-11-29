// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "LinkerTestUtils.h"
#include "linker/link_graph.h"

#include "common/types.h"

#include <gtest/gtest.h>

#include <llvm/Object/ObjectFile.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace LLVM {
namespace Test {

using namespace Linker;

struct ArchitectureCase {
  Target Architecture;
};

[[maybe_unused]] inline std::string
architectureCaseName(const testing::TestParamInfo<ArchitectureCase> &Info) {
  return architectureName(Info.param.Architecture);
}

template <typename F>
LinkGraph rebuildWithSectionContent(const LinkGraph &Source, SectionId Id,
                                    F &&Mutate) {
  LinkGraph Result(Source.target(), Source.endianness(), Source.format());
  EXPECT_TRUE(Result.beginInput("rebuilt-test-graph"));
  for (SectionId I = 0; I < Source.sections().size(); ++I) {
    auto Value = Source.sections()[I];
    if (I == Id)
      Mutate(Value.Content);
    EXPECT_TRUE(Result.addSection(std::move(Value)));
  }
  for (const auto &Value : Source.symbols())
    EXPECT_TRUE(Result.addSymbol(Value));
  for (const auto &Value : Source.relocations())
    EXPECT_TRUE(Result.addRelocation(Value));
  for (const auto &Value : Source.rebases())
    EXPECT_TRUE(Result.addRebase(Value));
  for (const auto &Value : Source.ehFrameReferences())
    EXPECT_TRUE(Result.addEHFrameReference(Value));
  for (const auto &Value : Source.compactUnwind())
    EXPECT_TRUE(Result.addCompactUnwind(Value));
  if (Source.format() == ObjectFormat::ELF) {
    EXPECT_TRUE(Result.setELFFlags(Source.elfFlags()));
  }
  return Result;
}

inline void writeInteger(std::vector<WasmEdge::Byte> &Bytes, size_t Offset,
                         uint64_t Value, uint8_t Width, Endianness Endian) {
  for (uint8_t I = 0; I < Width; ++I) {
    const uint8_t Shift = Endian == Endianness::Little ? I : Width - I - 1;
    Bytes.at(Offset + I) = static_cast<WasmEdge::Byte>(Value >> (Shift * 8));
  }
}

// makeEHFrame layout: one CIE, then EHFrameFDECount FDEs of equal size, each
// with a 4-byte pc-relative initial location and an EHFrameFDERange range.
constexpr size_t EHFrameCIESize = 17;
constexpr size_t EHFrameFDESize = 17;
constexpr size_t EHFrameFDECount = 2;
constexpr size_t EHFrameFDELocationOffset = 8;
constexpr uint8_t EHFrameFDELocationWidth = 4;
constexpr uint64_t EHFrameFDERange = 2;

inline size_t ehFrameFDEOffset(size_t Index) {
  return EHFrameCIESize + Index * EHFrameFDESize;
}

inline size_t ehFrameFDELocation(size_t Index) {
  return ehFrameFDEOffset(Index) + EHFrameFDELocationOffset;
}

inline std::vector<WasmEdge::Byte> makeEHFrame(Endianness Endian) {
  constexpr size_t CIERecordSize = EHFrameCIESize;
  constexpr size_t FDERecordSize = EHFrameFDESize;
  constexpr size_t TerminatorSize = 4;
  std::vector<WasmEdge::Byte> Bytes(
      CIERecordSize + FDERecordSize * EHFrameFDECount + TerminatorSize);
  writeInteger(Bytes, 0, 13, 4, Endian);
  Bytes[8] = 1;
  Bytes[9] = 'z';
  Bytes[10] = 'R';
  Bytes[12] = 1;
  Bytes[13] = 0x78;
  Bytes[14] = 16;
  Bytes[15] = 1;
  Bytes[16] = 0x1B;
  for (size_t I = 0; I < EHFrameFDECount; ++I) {
    const size_t Offset = ehFrameFDEOffset(I);
    writeInteger(Bytes, Offset, 13, 4, Endian);
    writeInteger(Bytes, Offset + 4, Offset + 4, 4, Endian);
    writeInteger(Bytes, Offset + 12, EHFrameFDERange, 4, Endian);
  }
  return Bytes;
}

inline uint64_t readInteger(const std::vector<WasmEdge::Byte> &Bytes,
                            size_t Offset, uint8_t Width, Endianness Endian) {
  uint64_t Result = 0;
  for (uint8_t I = 0; I < Width; ++I) {
    const uint8_t Shift = Endian == Endianness::Little ? I : Width - I - 1;
    Result |= static_cast<uint64_t>(Bytes[Offset + I]) << (Shift * 8);
  }
  return Result;
}

inline uint64_t readULEB(const std::vector<WasmEdge::Byte> &Bytes,
                         size_t &Offset, size_t End) {
  uint64_t Result = 0;
  for (uint8_t Shift = 0; Shift < 64 && Offset < End; Shift += 7) {
    const uint8_t Value = Bytes[Offset++];
    Result |= static_cast<uint64_t>(Value & 0x7F) << Shift;
    if ((Value & 0x80) == 0)
      return Result;
  }
  ADD_FAILURE() << "malformed ULEB";
  return 0;
}

inline const llvm::object::SectionRef *
findSection(const llvm::object::ObjectFile &Object, std::string_view Wanted,
            llvm::object::SectionRef &Storage) {
  for (const auto &Section : Object.sections()) {
    auto Name = sectionName(Section);
    EXPECT_TRUE(static_cast<bool>(Name));
    if (Name && *Name == llvm::StringRef(Wanted.data(), Wanted.size())) {
      Storage = Section;
      return &Storage;
    }
  }
  return nullptr;
}

} // namespace Test
} // namespace LLVM
} // namespace WasmEdge
