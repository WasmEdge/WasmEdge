// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors
#pragma once

#include "executor/coredump.h"
#include "gc/allocator.h"
#include "runtime/instance/module.h"

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Coredump {
namespace Detail {

/// Size of one table or memory during a staged restore.
enum class SizeState : uint8_t {
  /// The original size.
  Unchanged,
  /// Grown to the size of the dump, with the contents from before.
  Grown,
  /// The size and the contents of the dump.
  AtTarget,
  /// Above the size that it should have, because a shrink did not run yet or
  /// failed.
  Larger,
};

struct MemoryPlan {
  Runtime::Instance::MemoryInstance *Instance = nullptr;
  uint64_t Pages = 0;
  /// Sorted by the offset, with no overlap.
  std::vector<std::pair<uint64_t, std::vector<Byte>>> Segments;
  /// Index in the dump, and the number of pages before the restore.
  uint32_t Index = 0;
  uint64_t Original = 0;
  SizeState State = SizeState::Unchanged;
};

struct TablePlan {
  Runtime::Instance::TableInstance *Instance = nullptr;
  std::vector<RefVariant> Refs;
  /// Index in the dump, and the number of entries before the restore.
  uint32_t Index = 0;
  uint64_t Original = 0;
  SizeState State = SizeState::Unchanged;
};

struct RestorePlan {
  std::vector<MemoryPlan> Memories;
  std::vector<TablePlan> Tables;
  std::vector<std::pair<Runtime::Instance::GlobalInstance *, ValVariant>>
      Globals;
  std::vector<Runtime::Instance::DataInstance *> DataDrops;
  std::vector<Runtime::Instance::ElementInstance *> ElemDrops;
  /// Roots of the references above, for a staged restore.
  std::optional<GC::RootReservation> Roots;
  /// Whether a staged restore wrote all contents of the dump.
  bool Committed = false;
};

Expect<RestorePlan> preflight(const RestoreRequest &Req) noexcept;

/// Preflight of a staged restore. Has one entry for each instance, also if the
/// dump has more than one for it. Changes nothing, and fails with
/// CoredumpAllocationFailed if an allocation fails.
Expect<RestorePlan> preflightStaged(const RestoreRequest &Req,
                                    GC::Controller &Ctrl);

/// The phases of a staged restore after the preflight. The plan then tells what
/// the restore did. Calls no `operator new`, except for a log line.
Expect<void> applyPlan(RestorePlan &Plan, GC::Controller &Ctrl) noexcept;

} // namespace Detail
} // namespace Coredump
} // namespace WasmEdge
