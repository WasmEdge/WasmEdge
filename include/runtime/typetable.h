// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/runtime/typetable.h - Canonical type table ---------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the process-wide table of canonical defined types.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "ast/type.h"
#include "common/defines.h"
#include "common/errcode.h"
#include "common/span.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

namespace WasmEdge {
namespace Runtime {

/// Append-only table that gives structurally equal rec groups equal ids.
class CanonicalTypeTable {
public:
  static constexpr uint32_t kDefaultCap = UINT32_C(1) << 24;
  /// Largest total field size of a struct type.
  static constexpr uint64_t kMaxFieldBytes = (UINT64_C(1) << 32) - 64;

  /// A table that holds at most `Cap` sub types. `Cap` is at most
  /// `kDefaultCap`. The constructor does not allocate.
  explicit CanonicalTypeTable(uint32_t Cap = kDefaultCap) noexcept;
  ~CanonicalTypeTable() noexcept;
  CanonicalTypeTable(const CanonicalTypeTable &) = delete;
  CanonicalTypeTable &operator=(const CanonicalTypeTable &) = delete;

  /// The table shared by the whole process. It is never destroyed.
  WASMEDGE_EXPORT static CanonicalTypeTable &getGlobal() noexcept;

  /// Use `Table` as the global table of this runtime copy. Fails if this copy
  /// already uses a different global table.
  WASMEDGE_EXPORT static bool attachGlobal(CanonicalTypeTable *Table) noexcept;

  /// Register a rec group and return the id of its first sub type.
  ///
  /// `Start` is the module type index of `Group[0]`, and `ModuleIds` holds the
  /// canonical ids of the module types before it. The ids of a group are
  /// consecutive.
  WASMEDGE_EXPORT Expect<uint32_t>
  registerRecGroup(Span<const AST::SubType *const> Group, uint32_t Start,
                   Span<const uint32_t> ModuleIds) noexcept;

  /// Number of registered sub types.
  uint32_t size() const noexcept {
    return Size.load(std::memory_order_acquire);
  }

  /// Get a registered sub type. Its type references are canonical ids.
  const AST::SubType &getType(uint32_t Id) const noexcept {
    [[maybe_unused]] const uint32_t Count = size();
    assuming(Id < Count);
    return Blocks[Id / kBlockSize][Id % kBlockSize];
  }

  /// Storage size in bytes of a field of `StorageType`.
  WASMEDGE_EXPORT static uint32_t
  getFieldSize(const ValType &StorageType) noexcept;

  /// Layout of the fields of a struct type in the payload of its heap slot,
  /// which starts after the heap header.
  struct StructLayout {
    /// Position of each field in the payload.
    Span<const uint32_t> FieldPositions;
    /// Size in bytes of the payload.
    uint32_t PayloadSize = 0;
  };

  /// Layout of the struct type `Id`. Has no fields for other types.
  StructLayout getStructLayout(uint32_t Id) const noexcept {
    [[maybe_unused]] const uint32_t Count = size();
    assuming(Id < Count);
    const auto &Stored = Layouts[Id / kBlockSize][Id % kBlockSize];
    if (Stored.empty()) {
      return {};
    }
    return {Span<const uint32_t>(Stored.data(), Stored.size() - 1),
            Stored.back()};
  }

  /// Check whether the type `Got` is `Exp` or one of its declared subtypes.
  bool isSubType(uint32_t Exp, uint32_t Got) const noexcept {
    while (Got != Exp) {
      const auto Supers = getType(Got).getSuperTypeIndices();
      if (Supers.empty()) {
        return false;
      }
      Got = Supers[0];
    }
    return true;
  }

private:
  static constexpr uint32_t kBlockSize = 4096;

  /// Hash of a group key. The map keeps the seed, so a plugin that links
  /// its own copy of this code hashes a key of an attached table the same.
  struct KeyHash {
    uint64_t Seed;
    size_t operator()(const std::vector<uint64_t> &Key) const noexcept;
  };

  static constexpr uint32_t kMaxBlocks = kDefaultCap / kBlockSize;

  const uint32_t Cap;
  std::array<AST::SubType *, kMaxBlocks> Blocks = {};
  /// Field positions of each struct type, then its payload size, which
  /// getStructLayout splits. Empty for other types.
  std::array<std::vector<uint32_t> *, kMaxBlocks> Layouts = {};
  std::atomic<uint32_t> Size = 0;
  std::mutex Mutex;
  /// Created on the first registration, because some standard libraries
  /// allocate in the constructor of an unordered map.
  std::optional<std::unordered_map<std::vector<uint64_t>, uint32_t, KeyHash>>
      Groups;
};

} // namespace Runtime
} // namespace WasmEdge
