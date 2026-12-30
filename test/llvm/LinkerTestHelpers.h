// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors
#pragma once

#include "LinkerCommonTestHelpers.h"
#include "linker/eh_frame.h"
#include "linker/link_graph.h"

#include "common/span.h"
#include "common/types.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace WasmEdge {
namespace LLVM {
namespace Test {

using namespace Linker;

struct ObjectArchitectureCase {
  const char *Triple;
  Target Architecture;
};

[[maybe_unused]] std::string objectArchitectureCaseName(
    const testing::TestParamInfo<ObjectArchitectureCase> &Info);

// Contents of the variable that UnusedAllocatableSections adds.
inline constexpr std::array<WasmEdge::Byte, 4> UnusedDataMarker{0x67, 0x63,
                                                                0x6F, 0x6E};

std::vector<WasmEdge::Byte> makeObject(
    const llvm::Triple &Triple, bool Undefined = false, bool DLLExport = false,
    std::string FunctionName = "f0", std::string Directives = {},
    bool Hidden = false, bool HiddenData = false, std::string CPU = "generic",
    std::string Features = {}, bool UnwindTable = false, bool Optimize = false,
    bool Interruptible = false, bool Atomic = false,
    bool Representative = false, bool Exceptions = false,
    std::string ModuleAssembly = {}, bool SemanticSymbols = false,
    bool TypeWrapper = false, bool FloatingPoint = false,
    bool DefineFltused = false, bool UnusedAllocatableSections = false,
    bool DistinctTypeWrapperUnwind = false, bool UnusedFunctionUnwind = false);

uint64_t read64le(const std::vector<WasmEdge::Byte> &Bytes, size_t Offset);

uint32_t read32le(const std::vector<WasmEdge::Byte> &Bytes, size_t Offset);

struct RawCompactUnwindRecord {
  uint64_t Function;
  uint32_t Length;
  uint32_t Encoding;
  uint64_t Personality;
  uint64_t LSDA;
};

static_assert(sizeof(RawCompactUnwindRecord) == 32);

struct RawCompactUnwindRelocation {
  uint64_t Offset;
  uint64_t Type;
  std::string Symbol;
};

struct RawCompactUnwindInventory {
  std::vector<RawCompactUnwindRecord> Records;
  std::vector<RawCompactUnwindRelocation> Relocations;
  bool HasCompactUnwind = false;
  bool HasEHFrame = false;
};

RawCompactUnwindInventory
collectCompactUnwindInventory(const std::vector<WasmEdge::Byte> &Bytes);

void write64le(std::vector<WasmEdge::Byte> &Bytes, size_t Offset,
               uint64_t Value);

void write32le(std::vector<WasmEdge::Byte> &Bytes, size_t Offset,
               uint32_t Value);

struct MachOEHFrameObject {
  size_t Content = 0;
  size_t Size = 0;
  std::vector<size_t> Relocations;
};

MachOEHFrameObject
makeMachOEHFrameObject(const std::vector<WasmEdge::Byte> &Bytes);

std::vector<WasmEdge::Byte> makeAArch64MachOEHFrameObject();

struct X86MachOEHFrameFixture {
  std::vector<WasmEdge::Byte> Bytes;
  size_t Field = 0;
  uint64_t FieldAddress = 0;
  uint64_t DataAddress = 0;
};

X86MachOEHFrameFixture makeX86MachOEHFrameFixture(bool Raw, bool Alias = false,
                                                  bool Mixed = false,
                                                  bool DwarfCompact = false,
                                                  bool Terminated = true,
                                                  bool Addend = false);

void clearMachOSectionRelocations(std::vector<WasmEdge::Byte> &Bytes,
                                  std::string_view Name);

size_t
findELF64RelocationSectionHeader(const std::vector<WasmEdge::Byte> &Bytes);

std::vector<WasmEdge::Byte> makeNativeObject(bool Undefined = false);

std::vector<WasmEdge::Byte> makeSemanticObject(const llvm::Triple &Triple,
                                               bool Undefined = false);

std::vector<WasmEdge::Byte> makeAssemblyObject(const llvm::Triple &Triple,
                                               std::string Assembly,
                                               std::string Features = {},
                                               bool HardFloat = false);

std::vector<WasmEdge::Byte> makeX86ELFReaderFixture();

class LinkerOutputTest : public testing::Test {
protected:
  void SetUp() override {
    TempDirectory.emplace("WasmEdgeLinker-");
    if (std::getenv("WASMEDGE_KEEP_LINKER_FIXTURE") != nullptr) {
      TempDirectory->keep();
    }
    Directory = TempDirectory->getPath();
  }

  void TearDown() override { TempDirectory.reset(); }

  std::vector<WasmEdge::Byte>
  readFile(const std::filesystem::path &Path) const {
    std::ifstream Input(Path, std::ios_base::binary | std::ios_base::ate);
    const auto Size = Input ? Input.tellg() : std::streampos(-1);
    if (Size < 0) {
      ADD_FAILURE() << "cannot open " << Path;
      return {};
    }
    std::vector<WasmEdge::Byte> Result(static_cast<size_t>(Size));
    Input.seekg(0);
    if (!Input.read(reinterpret_cast<char *>(Result.data()), Size)) {
      ADD_FAILURE() << "cannot read " << Path;
      return {};
    }
    return Result;
  }

  void expectNoTemporaryFiles() const {
    for (const auto &Entry : std::filesystem::directory_iterator(Directory)) {
      EXPECT_EQ(Entry.path().extension(), ".wasm");
    }
  }

  std::vector<WasmEdge::Byte>
  compileTinyObject(WasmEdge::Span<const WasmEdge::Byte> Wasm,
                    const std::filesystem::path &Output, bool Native = false,
                    bool KeepOutput = false) const;

  uint32_t execute(const std::filesystem::path &Path) const;

  std::optional<ScopedTempDirectory> TempDirectory;
  std::filesystem::path Directory;
};

void expectGraphStateEquals(const LinkGraph &Actual, const LinkGraph &Expected);

uint64_t decodeAdrpTargetPage(uint32_t Instruction, uint64_t PatchAddress);

LinkGraph makeCompactUnwindGraph(
    Target Architecture, uint32_t Encoding, std::string Name = "_f0",
    std::vector<WasmEdge::Byte> Content = std::vector<WasmEdge::Byte>(64));

// (module (func (export "f") (result i32) (i32.const 7)))
inline constexpr std::array<WasmEdge::Byte, 34> TinyWasm{
    0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
    0x00, 0x01, 0x7F, 0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01, 0x66,
    0x00, 0x00, 0x0A, 0x06, 0x01, 0x04, 0x00, 0x41, 0x07, 0x0B};

std::optional<std::vector<uint32_t>>
getMachOUnwindFunctionStarts(const std::vector<WasmEdge::Byte> &Content);

struct AOTMetadata {
  using SectionTuple =
      std::tuple<uint8_t, uint64_t, uint64_t, std::vector<WasmEdge::Byte>>;

  uint32_t Version;
  uint8_t OS;
  uint8_t Arch;
  uint64_t VersionAddress;
  uint64_t IntrinsicsAddress;
  std::vector<uintptr_t> Types;
  std::vector<uintptr_t> Codes;
  std::vector<SectionTuple> Sections;
};

AOTMetadata parseAOTMetadata(const std::filesystem::path &Path);

void expectHostAOTHeader([[maybe_unused]] uint8_t OS,
                         [[maybe_unused]] uint8_t Arch);

} // namespace Test
} // namespace LLVM
} // namespace WasmEdge
