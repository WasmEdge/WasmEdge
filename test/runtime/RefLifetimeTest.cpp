// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2019-2026 Second State INC

//===-- wasmedge/test/runtime/RefLifetimeTest.cpp -------------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Tests for RefLifetime: the owner-flag + dependent-count state machine and
/// concurrent releases that must delete exactly once.
///
//===----------------------------------------------------------------------===//

#include "runtime/instance/reflifetime.h"

#include "common/configure.h"
#include "common/types.h"
#include "gc/controller.h"
#include "runtime/refheap.h"
#include "vm/vm.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <gtest/gtest.h>
#include <thread>
#include <vector>

namespace {

using WasmEdge::Runtime::Instance::RefLifetime;

TEST(RefLifetimeTest, ReleaseOwner) {
  // Test releasing the owner.
  //
  //   1.  Owner only deletes on release owner.
  //   2.  Is idempotent.

  // Owner only deletes on release owner.
  {
    RefLifetime Life;
    EXPECT_FALSE(Life.hasDependents());
    EXPECT_TRUE(Life.releaseOwner());
  }

  // Is idempotent.
  {
    RefLifetime Life;
    EXPECT_TRUE(Life.releaseOwner());
    EXPECT_FALSE(Life.releaseOwner());
  }
}

TEST(RefLifetimeTest, Dependents) {
  // Test dependent instances.
  //
  //   1.  Owner delete deferred by dependent.
  //   2.  Dependent release keeps owner.
  //   3.  Multiple dependents delete on last.

  // Owner delete deferred by dependent.
  {
    RefLifetime Life;
    Life.addDependent();
    EXPECT_TRUE(Life.hasDependents());
    EXPECT_FALSE(Life.releaseOwner());
    EXPECT_TRUE(Life.releaseDependent());
  }

  // Dependent release keeps owner.
  {
    RefLifetime Life;
    Life.addDependent();
    EXPECT_FALSE(Life.releaseDependent());
    EXPECT_FALSE(Life.hasDependents());
    EXPECT_TRUE(Life.releaseOwner());
  }

  // Multiple dependents delete on last.
  {
    RefLifetime Life;
    Life.addDependent();
    Life.addDependent();
    Life.addDependent();
    EXPECT_FALSE(Life.releaseOwner());
    EXPECT_FALSE(Life.releaseDependent());
    EXPECT_FALSE(Life.releaseDependent());
    EXPECT_TRUE(Life.releaseDependent());
  }
}

TEST(RefLifetimeTest, ConcurrentReleasesDeleteExactlyOnce) {
  constexpr int Dependents = 8;
  constexpr int Iterations = 256;
  for (int Iter = 0; Iter < Iterations; ++Iter) {
    // Real heap object guarded by Life, so ASan/TSan catches a premature or
    // double delete.
    auto *Payload = new std::atomic<int>(0);
    RefLifetime Life;
    for (int I = 0; I < Dependents; ++I) {
      Life.addDependent();
    }
    std::atomic<int> Deletes{0};
    std::atomic<bool> Start{false};
    std::vector<std::thread> Threads;
    Threads.reserve(Dependents + 1);
    for (int I = 0; I < Dependents; ++I) {
      Threads.emplace_back([&Life, &Deletes, &Start, Payload] {
        while (!Start.load(std::memory_order_acquire)) {
          std::this_thread::yield();
        }
        // The pin this thread still holds keeps Payload alive for this access.
        Payload->fetch_add(0, std::memory_order_relaxed);
        if (Life.releaseDependent()) {
          delete Payload;
          Deletes.fetch_add(1, std::memory_order_relaxed);
        }
      });
    }
    Threads.emplace_back([&Life, &Deletes, &Start, Payload] {
      while (!Start.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      Payload->fetch_add(0, std::memory_order_relaxed);
      if (Life.releaseOwner()) {
        delete Payload;
        Deletes.fetch_add(1, std::memory_order_relaxed);
      }
    });
    Start.store(true, std::memory_order_release);
    for (auto &T : Threads) {
      T.join();
    }
    EXPECT_EQ(Deletes.load(), 1) << "iteration " << Iter;
  }
}

/// Word of a struct of a module that is gone, or 0.
uint64_t makeStructOfDeadModule() {
  // (module
  //   (type $S (;0;) (struct (field i32)))
  //   (type $F (;1;) (func (result (ref $S))))
  //   (export "f" (func $f))
  //   (func $f (;0;) (type $F) (result (ref $S))
  //     struct.new_default $S
  //   )
  // )
  const std::array<WasmEdge::Byte, 40> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0a,
      0x02, 0x5f, 0x01, 0x7f, 0x00, 0x60, 0x00, 0x01, 0x64, 0x00,
      0x03, 0x02, 0x01, 0x01, 0x07, 0x05, 0x01, 0x01, 0x66, 0x00,
      0x00, 0x0a, 0x07, 0x01, 0x05, 0x00, 0xfb, 0x01, 0x00, 0x0b};
  WasmEdge::Configure Conf;
  WasmEdge::VM::VM VM(Conf);
  const auto Res = VM.runWasmFile(Wasm, "f");
  EXPECT_TRUE(Res);
  return Res ? (*Res)[0].first.get<WasmEdge::RefVariant>().getOffset() : 0;
}

TEST(RefLifetimeTest, StructOutlivesModule) {
  // Test that the end of a module frees no struct that it made.
  const uint64_t Off = makeStructOfDeadModule();
  ASSERT_NE(Off, 0U);
  EXPECT_TRUE(WasmEdge::Runtime::RefHeap::getGlobal()->isLiveObject(Off));
}

// Plan 4 (commit 4 of stage 1) opens the gate of the process-wide controller
// and turns this test on.
TEST(RefLifetimeTest, DISABLED_CycleFreesStructOfDeadModule) {
  // Test that a cycle frees a struct whose module is gone.
  const uint64_t Off = makeStructOfDeadModule();
  ASSERT_NE(Off, 0U);
  auto *Heap = WasmEdge::Runtime::RefHeap::getGlobal();
  EXPECT_TRUE(Heap->isLiveObject(Off));
  EXPECT_TRUE(Heap->getController()->collect());
  EXPECT_FALSE(Heap->isLiveObject(Off));
}

} // namespace
