// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/aot/version.h - version definition -----------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the WasmEdge AOT binary version and serialized host
/// OS and architecture contract.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/defines.h"
#include "runtime/heapmode.h"

#include <charconv>
#include <cstdint>
#include <optional>
#include <string_view>

namespace WasmEdge {
namespace AOT {

static inline constexpr const uint32_t kBinaryVersion [[maybe_unused]] = 5;

/// Flag in the version word of a binary that decodes flat mode offsets.
static inline constexpr const uint32_t kFlatModeVersion [[maybe_unused]] =
    UINT32_C(1) << 30;

/// Flag in the version word of a binary that decodes chunk mode offsets.
static inline constexpr const uint32_t kChunkModeVersion [[maybe_unused]] =
    UINT32_C(1) << 31;

/// Version word of a binary whose code decodes offsets of a heap in `Mode`,
/// or of a binary that decodes no offset if `Mode` is empty.
inline uint32_t
getBinaryVersion(std::optional<Runtime::HeapMode> Mode) noexcept {
  if (!Mode) {
    return kBinaryVersion;
  }
  return kBinaryVersion |
         (*Mode == Runtime::HeapMode::Chunk ? kChunkModeVersion
                                            : kFlatModeVersion);
}

/// Whether `Version` is the version word of a binary of this runtime, for
/// either heap mode or for none.
inline bool isBinaryVersion(uint32_t Version) noexcept {
  return Version == kBinaryVersion ||
         Version == (kBinaryVersion | kFlatModeVersion) ||
         Version == (kBinaryVersion | kChunkModeVersion);
}

/// Whether a binary with the version word `Version` needs the heap mode of
/// this process to match.
inline bool needsHeapMode(uint32_t Version) noexcept {
  return (Version & (kFlatModeVersion | kChunkModeVersion)) != 0;
}

// The enum values below are serialized into AOT binaries; never renumber them.
enum class OSType : uint8_t {
  Unsupported = UINT8_MAX,
  Linux = 1,
  MacOS = 2,
  Windows = 3,
};

enum class SectionKind : uint8_t {
  Text = 1,
  Data = 2,
  BSS = 3,
  Unwind = 4,
};

enum class Architecture : uint8_t {
  Unsupported = UINT8_MAX,
  X86_64 = 1,
  AArch64 = 2,
  RISCV64 = 3,
  /// ARMv7 written before the float ABI tags. Its float ABI is unknown, so no
  /// host loads it, and the loader falls back to interpretation.
  ARMv7Legacy = 4,
  S390X = 5,
  /// ARMv7 that passes floating-point values in VFP registers (hard-float).
  ARMv7HardFloat = 6,
  /// ARMv7 that passes floating-point values in core registers (softfp).
  ARMv7SoftFP = 7,
};

/// OS byte expected in AOT binaries for the current host.
#if WASMEDGE_OS_LINUX
static inline constexpr OSType kHostOSType = OSType::Linux;
#elif WASMEDGE_OS_MACOS
static inline constexpr OSType kHostOSType = OSType::MacOS;
#elif WASMEDGE_OS_WINDOWS
static inline constexpr OSType kHostOSType = OSType::Windows;
#else
static inline constexpr OSType kHostOSType = OSType::Unsupported;
#endif

/// Architecture byte expected in AOT binaries for the current host.
#if defined(__x86_64__) || defined(_M_X64)
static inline constexpr Architecture kHostArchitecture = Architecture::X86_64;
#elif defined(__aarch64__) || defined(_M_ARM64)
static inline constexpr Architecture kHostArchitecture = Architecture::AArch64;
#elif defined(__riscv) && __riscv_xlen == 64
static inline constexpr Architecture kHostArchitecture = Architecture::RISCV64;
#elif defined(__arm__) && defined(__ARM_ARCH) && __ARM_ARCH == 7 &&            \
    defined(__ARM_PCS_VFP)
static inline constexpr Architecture kHostArchitecture =
    Architecture::ARMv7HardFloat;
#elif (defined(__arm__) && defined(__ARM_ARCH) && __ARM_ARCH == 7) ||          \
    (defined(_M_ARM) && _M_ARM == 7)
static inline constexpr Architecture kHostArchitecture =
    Architecture::ARMv7SoftFP;
#elif defined(__s390x__)
static inline constexpr Architecture kHostArchitecture = Architecture::S390X;
#else
static inline constexpr Architecture kHostArchitecture =
    Architecture::Unsupported;
#endif

/// Index of a semantic symbol such as `f12` or `t3`, given without any
/// platform symbol prefix. The suffix must be a canonical decimal number.
static inline std::optional<uint64_t>
semanticSymbolIndex(std::string_view Name, char Prefix) noexcept {
  if (Name.size() < 2 || Name.front() != Prefix) {
    return std::nullopt;
  }
  const std::string_view Digits = Name.substr(1);
  if (Digits.size() > 1 && Digits.front() == '0') {
    return std::nullopt;
  }
  uint64_t Index = 0;
  const auto Result =
      std::from_chars(Digits.data(), Digits.data() + Digits.size(), Index);
  if (Result.ec != std::errc{} || Result.ptr != Digits.data() + Digits.size()) {
    return std::nullopt;
  }
  return Index;
}

enum class SemanticSymbolKind : uint8_t {
  Version,
  Intrinsics,
  GCCapable,
  Type,
  Code
};

struct SemanticSymbol {
  SemanticSymbolKind Kind;
  uint64_t Index = 0;
};

/// Classify a symbol name, given without any platform symbol prefix, as one
/// of the symbols that the AOT loader reads.
static inline std::optional<SemanticSymbol>
semanticSymbol(std::string_view Name) noexcept {
  if (Name == "version") {
    return SemanticSymbol{SemanticSymbolKind::Version};
  }
  if (Name == "intrinsics") {
    return SemanticSymbol{SemanticSymbolKind::Intrinsics};
  }
  if (Name == "gc.capable") {
    return SemanticSymbol{SemanticSymbolKind::GCCapable};
  }
  if (const auto Index = semanticSymbolIndex(Name, 't')) {
    return SemanticSymbol{SemanticSymbolKind::Type, *Index};
  }
  if (const auto Index = semanticSymbolIndex(Name, 'f')) {
    return SemanticSymbol{SemanticSymbolKind::Code, *Index};
  }
  return std::nullopt;
}

} // namespace AOT
} // namespace WasmEdge
