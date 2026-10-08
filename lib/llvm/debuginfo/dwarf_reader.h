// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "ast/module.h"

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/StringMap.h>
#include <llvm/DebugInfo/DWARF/DWARFContext.h>
#include <llvm/DebugInfo/DWARF/DWARFDie.h>
#include <llvm/DebugInfo/DWARF/DWARFFormValue.h>
#include <llvm/DebugInfo/DWARF/DWARFUnit.h>
#include <llvm/Support/MemoryBuffer.h>

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace WasmEdge::LLVM::DebugInfo {

template <typename T> struct AddressSpan {
  uint64_t Low;
  uint64_t High;
  T Value;
};

/// Intervals must be sorted and disjoint.
template <typename Interval>
std::optional<size_t> findInterval(llvm::ArrayRef<Interval> Intervals,
                                   uint64_t Address) noexcept {
  const auto It =
      std::upper_bound(Intervals.begin(), Intervals.end(), Address,
                       [](uint64_t A, const Interval &I) { return A < I.Low; });
  if (It == Intervals.begin() || Address >= std::prev(It)->High) {
    return std::nullopt;
  }
  return static_cast<size_t>(std::prev(It) - Intervals.begin());
}

/// Merges intervals into sorted, disjoint spans. Winner picks each value.
template <typename T, typename Interval, typename EnterFn, typename LeaveFn,
          typename WinnerFn>
std::vector<AddressSpan<T>> sweepIntervals(llvm::ArrayRef<Interval> Intervals,
                                           EnterFn Enter, LeaveFn Leave,
                                           WinnerFn Winner) {
  std::vector<std::pair<uint64_t, size_t>> Events;
  Events.reserve(Intervals.size() * 2);
  for (size_t I = 0; I < Intervals.size(); ++I) {
    Events.emplace_back(Intervals[I].Low, I);
    Events.emplace_back(Intervals[I].High, I);
  }
  std::sort(Events.begin(), Events.end());
  std::vector<AddressSpan<T>> Result;
  for (size_t I = 0; I < Events.size();) {
    const auto Addr = Events[I].first;
    for (; I < Events.size() && Events[I].first == Addr; ++I) {
      if (Intervals[Events[I].second].Low == Addr) {
        Enter(Events[I].second);
      } else {
        Leave(Events[I].second);
      }
    }
    if (I == Events.size()) {
      break;
    }
    std::optional<T> Value = Winner();
    if (!Value) {
      continue;
    }
    const auto Next = Events[I].first;
    if (!Result.empty() && Result.back().High == Addr &&
        Result.back().Value == *Value) {
      Result.back().High = Next;
    } else {
      Result.push_back({Addr, Next, std::move(*Value)});
    }
  }
  return Result;
}

/// For Constant, Index holds the bits of the value.
struct WasmLocation {
  enum class Kind : uint8_t {
    None,
    Local,
    Global,
    FrameBaseOffset,
    Address,
    Constant
  };
  Kind K = Kind::None;
  uint64_t Index = 0;
  int64_t Offset = 0;
  bool Indirect = false;
};

inline bool sameLocation(const WasmLocation &L,
                         const WasmLocation &R) noexcept {
  return L.K == R.K && L.Index == R.Index && L.Offset == R.Offset &&
         L.Indirect == R.Indirect;
}

inline bool operator==(const WasmLocation &L, const WasmLocation &R) noexcept {
  return sameLocation(L, R);
}

/// Address 0 is valid in linear memory.
inline bool isTombstoneDataAddress(uint64_t Address) noexcept {
  return Address == UINT32_C(0xFFFFFFFF) || Address == UINT32_C(0xFFFFFFFE) ||
         Address == UINT64_MAX;
}

/// Older linkers use 0.
inline bool isTombstoneAddress(uint64_t Address) noexcept {
  return Address == 0 || isTombstoneDataAddress(Address);
}

/// The meaning of DW_OP_WASM_location without DW_OP_stack_value.
enum class WasmLocationConvention : uint8_t {
  /// The address of the value.
  LLVM,
  /// The value.
  Standard,
  /// No location.
  Unknown,
};

/// From DW_AT_producer.
WasmLocationConvention locationConvention(llvm::DWARFUnit *U) noexcept;

WasmLocation decodeLocation(llvm::ArrayRef<uint8_t> Bytes, llvm::DWARFUnit *U,
                            WasmLocationConvention Convention) noexcept;

inline WasmLocation decodeLocation(llvm::ArrayRef<uint8_t> Bytes,
                                   llvm::DWARFUnit *U) noexcept {
  return decodeLocation(Bytes, U, locationConvention(U));
}

struct LocationEntry {
  uint64_t Low;
  uint64_t High;
  WasmLocation L;
};

/// Sorts entries into disjoint intervals. Priority: wasm locals, usable
/// constants, other supported entries, unsupported entries, default entries.
std::vector<LocationEntry>
normalizeLocationEntries(std::vector<LocationEntry> Bounded,
                         llvm::ArrayRef<WasmLocation> Defaults,
                         bool ConstantsUsable = false) noexcept;

std::optional<size_t> findLocationEntry(llvm::ArrayRef<LocationEntry> Entries,
                                        uint64_t Address) noexcept;

/// Entries must be sorted and disjoint.
bool coversRange(llvm::ArrayRef<LocationEntry> Entries, uint64_t Low,
                 uint64_t High) noexcept;

struct IntegerConstant {
  bool Signed = false;
  int64_t SignedValue = 0;
  uint64_t UnsignedValue = 0;

  uint64_t bits() const noexcept {
    return Signed ? static_cast<uint64_t>(SignedValue) : UnsignedValue;
  }

  /// Nothing if above INT64_MAX.
  std::optional<int64_t> toInt64() const noexcept {
    if (Signed) {
      return SignedValue;
    }
    if (UnsignedValue > static_cast<uint64_t>(INT64_MAX)) {
      return std::nullopt;
    }
    return static_cast<int64_t>(UnsignedValue);
  }
};

/// Signed forms and types sign-extend.
std::optional<IntegerConstant> integerConstant(const llvm::DWARFFormValue &V,
                                               bool Signed) noexcept;

/// Codes that some supported LLVM releases do not name.
enum NewerLanguage : uint16_t {
  LangCPlusPlus17 = 0x2a,
  LangCPlusPlus20 = 0x2b,
  LangC17 = 0x2c,
  LangFortran18 = 0x2d,
  LangAda2005 = 0x2e,
  LangAda2012 = 0x2f,
  LangHIP = 0x30,
  LangOpenCLCPP = 0x37,
  LangCPPForOpenCL = 0x38,
  LangSYCL = 0x39,
  LangMetal = 0x3d,
  LangFortran23 = 0x3f,
};

/// From DWARF 5 table 7.17.
int64_t defaultLowerBound(uint64_t Language) noexcept;

bool isColumnMajorLanguage(uint64_t Language) noexcept;

class DwarfReader {
public:
  static bool hasDwarf(const AST::Module &Mod) noexcept;

  /// Mod must outlive the reader unchanged. The last repeated section wins.
  static std::unique_ptr<DwarfReader> create(const AST::Module &Mod) noexcept;

  llvm::DWARFContext &getContext() noexcept { return *Ctx; }
  /// Wraps modulo 2^32, as code addresses are 32-bit.
  uint64_t toAddress(uint64_t FileOffset) const noexcept {
    return static_cast<uint32_t>(FileOffset - CodeOffset);
  }
  llvm::DWARFDie getSubprogram(uint32_t DefinedIndex) const noexcept;
  std::string getFunctionName(uint32_t FuncIndex) const;
  /// Excludes errors that lookups return.
  uint32_t getErrorCount() const noexcept { return *Errors; }
  bool hasGlobalVariables() const noexcept { return HasGlobals; }
  /// Unique in the process.
  uint64_t getModuleId() const noexcept { return ModuleId; }

private:
  DwarfReader() = default;
  void indexSubprograms(const AST::Module &Mod) noexcept;
  /// The first name of a repeated index wins.
  void parseNames(const AST::Module &Mod) noexcept;

  llvm::StringMap<std::unique_ptr<llvm::MemoryBuffer>> Sections;
  std::unique_ptr<llvm::DWARFContext> Ctx;
  std::shared_ptr<uint32_t> Errors = std::make_shared<uint32_t>(0);
  uint64_t CodeOffset = 0;
  uint64_t ModuleId = 0;
  bool HasGlobals = false;
  std::vector<llvm::DWARFDie> Subprograms;
  std::unordered_map<uint32_t, std::string> Names;
};

/// The children of a DIE, up to the first one that failed to parse.
class ChildDies {
public:
  struct End {};
  class Iterator {
  public:
    Iterator(llvm::DWARFDie::iterator It,
             llvm::DWARFDie::iterator Last) noexcept
        : It(It), Last(Last) {}
    llvm::DWARFDie operator*() const noexcept { return *It; }
    Iterator &operator++() noexcept {
      ++It;
      return *this;
    }
    bool operator!=(End) const noexcept {
      return It != Last && (*It).isValid();
    }

  private:
    llvm::DWARFDie::iterator It;
    llvm::DWARFDie::iterator Last;
  };
  explicit ChildDies(llvm::DWARFDie D) noexcept : D(D) {}
  Iterator begin() const noexcept { return Iterator(D.begin(), D.end()); }
  End end() const noexcept { return {}; }

private:
  llvm::DWARFDie D;
};

inline ChildDies childrenOf(llvm::DWARFDie D) noexcept { return ChildDies(D); }

} // namespace WasmEdge::LLVM::DebugInfo
