// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/gc/phase.h - Phase word of the collector -----------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the phase of a collection cycle and the packing of the
/// 64-bit word that publishes it.
///
//===----------------------------------------------------------------------===//
#pragma once

#include <atomic>
#include <cstdint>

namespace WasmEdge::GC {

/// Phase of the collector.
enum class Phase : uint8_t { Idle, Marking, Sweeping, Completing };

/// What a cycle collects.
enum class CycleKind : uint8_t { Object, Module };

/// Bits of the phase word that hold the cycle sequence. They are the high bits,
/// so the sequence orders two words.
inline constexpr uint32_t kCycleSeqBits = 56;

/// Content of the phase word. `Seq` is the sequence of the latest cycle and is
/// below 2^56.
struct PhaseWord {
  uint64_t Seq;
  Phase Current;
  CycleKind Kind;
};

constexpr uint64_t packPhase(const PhaseWord &W) noexcept {
  return (W.Seq << (64 - kCycleSeqBits)) |
         (static_cast<uint64_t>(W.Kind) << 2) |
         static_cast<uint64_t>(W.Current);
}

constexpr PhaseWord unpackPhase(uint64_t Bits) noexcept {
  return {Bits >> (64 - kCycleSeqBits), static_cast<Phase>(Bits & 3),
          static_cast<CycleKind>((Bits >> 2) & 1)};
}

/// Gate of the module collections. While it is false, no release of a module
/// requests a cycle, and no production code runs a module cycle.
inline constexpr bool kModuleCollections = false;

/// Number of pending modules from which on a release requests a cycle.
inline constexpr uint64_t kPendingThreshold = 64;

static_assert(std::atomic<uint64_t>::is_always_lock_free,
              "the phase word needs lock-free 64-bit atomic operations");

} // namespace WasmEdge::GC
