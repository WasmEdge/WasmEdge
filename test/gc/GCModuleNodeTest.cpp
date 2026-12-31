// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/gc/GCModuleNodeTest.cpp - Module node tests ---------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains tests for the module nodes of the collector: the
/// lifetime word, the node table, the module graph, and the trigger.
///
//===----------------------------------------------------------------------===//

#include "../common/subprocess.h"
#include "gcmodule.h"

#include "gc/lifetimeword.h"
#include "gc/modulegraph.h"
#include "gc/moduleregistry.h"
#include "gc/nodetable.h"
#include "gc/phase.h"
#include "runtime/escape.h"
#include "runtime/instance/module.h"

// GCHostRootsTest.cpp has the operators of the binary.
#define WASMEDGE_TEST_ALLOC_FAIL_NO_OPERATORS
#include "../common/allocfail.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <vector>

namespace {

using namespace WasmEdge;
using GC::NodeState;
using GC::OwnerRelease;
using GC::PinKind;
using Graph = GC::ModuleGraph<2, GC::NodeId<4, 3>>;
using WideGraph = GC::ModuleGraph<30, GC::NodeId<32, 32>>;

struct TestEntry {
  uint32_t Index;
  std::atomic<uint32_t> Generation;
  TestEntry *NextFree;
};

// Takes an entry, and grows the table first if it has no room.
template <typename TableT> TestEntry *growAndTake(TableT &Table) {
  if (auto *Entry = Table.takeLocked()) {
    return Entry;
  }
  auto Growth = Table.makeGrowth();
  if (!Growth) {
    return nullptr;
  }
  Table.growLocked(*Growth);
  return Table.takeLocked();
}

template <typename SnapshotT>
void expectSame(const SnapshotT &A, const SnapshotT &B) {
  EXPECT_EQ(A.Owner, B.Owner);
  EXPECT_EQ(A.Escaped, B.Escaped);
  EXPECT_EQ(A.Pending, B.Pending);
  EXPECT_EQ(A.Closing, B.Closing);
  EXPECT_EQ(A.ImportPins, B.ImportPins);
  EXPECT_EQ(A.AsyncPins, B.AsyncPins);
}

// Creates a node with no module.
template <typename GraphT> typename GraphT::Node *makeNode(GraphT &G) {
  auto Res = G.createNode(nullptr);
  EXPECT_TRUE(Res);
  return Res ? *Res : nullptr;
}

// Shade of a graph with no module cycle.
constexpr auto NoShade = [](auto &Provider) {
  ADD_FAILURE() << "shaded node " << Provider.Index << " outside a cycle";
};

// Takes the place of a shade in a module cycle that a test does not check.
constexpr auto IgnoreShade = [](auto &) {};

// Adds an edge from `Importer` to each of `Providers`.
template <typename GraphT>
void link(GraphT &G, typename GraphT::Node &Importer,
          std::initializer_list<typename GraphT::Node *> Providers) {
  ASSERT_TRUE(
      G.reserveEdges(Importer, static_cast<uint32_t>(Providers.size())));
  for (auto *Provider : Providers) {
    EXPECT_TRUE(G.addEdge(Importer, *Provider, NoShade));
  }
}

// Ends `First` and each node that this lets go. Returns their indexes in order.
template <typename GraphT>
std::vector<uint32_t> endNode(GraphT &G, typename GraphT::Node &First) {
  std::vector<uint32_t> Indexes;
  typename GraphT::Node *Ended = nullptr;
  for (auto *N = &First; N != nullptr;) {
    Indexes.push_back(N->Index);
    G.beginDelete(*N);
    G.endModule(*N, Ended, NoShade);
    G.endDelete(*N);
    N = Ended;
    if (N != nullptr) {
      Ended = N->NextEnded;
    }
  }
  return Indexes;
}

// Starts a module cycle and returns the roots in the order of their indexes.
template <typename GraphT>
std::vector<typename GraphT::Node *> beginCycle(GraphT &G) {
  std::vector<typename GraphT::Node *> Roots;
  uint32_t Published = 0;
  G.beginCycle(
      [&]() {
        EXPECT_TRUE(Roots.empty());
        ++Published;
      },
      [&](typename GraphT::Node &N) {
        EXPECT_EQ(Published, 1U);
        Roots.push_back(&N);
      });
  EXPECT_EQ(Published, 1U);
  return Roots;
}

template <typename GraphT> void endCycle(GraphT &G) {
  uint32_t Published = 0;
  G.endCycle([&]() { ++Published; });
  EXPECT_EQ(Published, 1U);
}

// Runs `Setup`, then `A` and `B` on two threads at about the same time, then
// `Verify`, in each round. The threads swap `A` and `B` after each round. Ends
// early after a failure.
template <typename SetupT, typename AT, typename BT, typename VerifyT>
void runRace(uint32_t Rounds, SetupT &&Setup, AT &&A, BT &&B,
             VerifyT &&Verify) {
  std::atomic<uint32_t> Started{0}, Arrived{0}, Finished{0};
  std::atomic<bool> Stop{false};
  const auto Run = [&](uint32_t Round, bool First) {
    Arrived.fetch_add(1);
    for (uint32_t Spins = 0; Arrived.load() < 2 * Round; ++Spins) {
      if (Spins > 1000) {
        std::this_thread::yield();
      }
    }
    if (First) {
      A();
    } else {
      B();
    }
  };
  std::thread Other([&]() {
    for (uint32_t Round = 1;; ++Round) {
      while (Started.load() != Round) {
        if (Stop.load()) {
          return;
        }
        std::this_thread::yield();
      }
      Run(Round, Round % 2 == 0);
      Finished.store(Round);
    }
  });
  for (uint32_t Round = 1; Round <= Rounds; ++Round) {
    Setup();
    if (testing::Test::HasFailure()) {
      break;
    }
    Started.store(Round);
    Run(Round, Round % 2 != 0);
    while (Finished.load() != Round) {
      std::this_thread::yield();
    }
    Verify();
  }
  Stop.store(true);
  Other.join();
}

TEST(GCModuleNodeTest, WordCountsPins) {
  // Test the pin counts of the lifetime word.
  //
  //   1.  A new word has only the owner.
  //   2.  Import and async pins count apart.
  //   3.  A full count refuses a pin and changes nothing.
  //   4.  A reset gives the content of a new word.

  // 1. A new word has only the owner.
  {
    GC::LifetimeWord<> Word;
    const auto S = Word.load();
    EXPECT_TRUE(S.Owner);
    EXPECT_FALSE(S.Escaped);
    EXPECT_FALSE(S.Pending);
    EXPECT_FALSE(S.Closing);
    EXPECT_EQ(S.ImportPins, 0U);
    EXPECT_EQ(S.AsyncPins, 0U);
    EXPECT_FALSE(S.hasPins());
  }

  // 2. Import and async pins count apart.
  {
    GC::LifetimeWord<> Word;
    EXPECT_TRUE(Word.tryAdd(PinKind::Import));
    EXPECT_TRUE(Word.tryAdd(PinKind::Import));
    EXPECT_TRUE(Word.tryAdd(PinKind::Async));
    auto S = Word.load();
    EXPECT_EQ(S.ImportPins, 2U);
    EXPECT_EQ(S.AsyncPins, 1U);
    EXPECT_TRUE(S.hasPins());

    EXPECT_TRUE(Word.tryRelease(PinKind::Import));
    S = Word.load();
    EXPECT_EQ(S.ImportPins, 1U);
    EXPECT_EQ(S.AsyncPins, 1U);
    EXPECT_TRUE(S.Owner);
  }

  // 3. A full count refuses a pin and changes nothing.
  for (const auto Kind : {PinKind::Import, PinKind::Async}) {
    GC::LifetimeWord<3> Word;
    static_assert(GC::LifetimeWord<3>::kMaxPins == 7);
    for (uint32_t I = 0; I < 7; ++I) {
      EXPECT_TRUE(Word.tryAdd(Kind));
    }
    const auto Before = Word.load();
    EXPECT_FALSE(Word.tryAdd(Kind));
    const auto After = Word.load();
    EXPECT_EQ(After.Owner, Before.Owner);
    EXPECT_EQ(After.Escaped, Before.Escaped);
    EXPECT_EQ(After.Pending, Before.Pending);
    EXPECT_EQ(After.Closing, Before.Closing);
    EXPECT_EQ(After.ImportPins, Before.ImportPins);
    EXPECT_EQ(After.AsyncPins, Before.AsyncPins);

    const auto Other =
        Kind == PinKind::Import ? PinKind::Async : PinKind::Import;
    EXPECT_TRUE(Word.tryAdd(Other));
    const auto S = Word.load();
    EXPECT_EQ(S.ImportPins, Kind == PinKind::Import ? 7U : 1U);
    EXPECT_EQ(S.AsyncPins, Kind == PinKind::Async ? 7U : 1U);
  }

  // 4. A reset gives the content of a new word.
  {
    GC::LifetimeWord<> Word;
    EXPECT_TRUE(Word.tryAdd(PinKind::Import));
    EXPECT_TRUE(Word.tryAdd(PinKind::Async));
    Word.setEscaped();
    EXPECT_EQ(Word.releaseOwner(), OwnerRelease::Pending);
    Word.reset();
    expectSame(Word.load(), GC::LifetimeWord<>().load());
  }
}

TEST(GCModuleNodeTest, WordReleasesOwner) {
  // Test the release of the owner.
  //
  //   1.  With no pin, the owner deletes now.
  //   2.  A second release is repeated.
  //   3.  A pin of either kind makes the release pending.
  //   4.  An escaped module is pending with no pin.
  //   5.  `setClosing` sets only the closing flag, which stays set.
  //   6.  With `Defer`, a release with no pin is pending.

  // 1. With no pin, the owner deletes now. 2. A second release is repeated.
  {
    GC::LifetimeWord<> Word;
    EXPECT_EQ(Word.releaseOwner(), OwnerRelease::DeleteNow);
    auto S = Word.load();
    EXPECT_FALSE(S.Owner);
    EXPECT_FALSE(S.Pending);
    EXPECT_EQ(Word.releaseOwner(), OwnerRelease::Repeated);
    S = Word.load();
    EXPECT_FALSE(S.Owner);
    EXPECT_FALSE(S.Pending);
  }

  // 3. A pin of either kind makes the release pending.
  for (const auto Kind : {PinKind::Import, PinKind::Async}) {
    GC::LifetimeWord<> Word;
    EXPECT_TRUE(Word.tryAdd(Kind));
    EXPECT_EQ(Word.releaseOwner(), OwnerRelease::Pending);
    const auto S = Word.load();
    EXPECT_FALSE(S.Owner);
    EXPECT_TRUE(S.Pending);
    EXPECT_TRUE(S.hasPins());
    EXPECT_EQ(Word.releaseOwner(), OwnerRelease::Repeated);
  }

  // 4. An escaped module is pending with no pin.
  {
    GC::LifetimeWord<> Word;
    Word.setEscaped();
    Word.setEscaped();
    EXPECT_TRUE(Word.load().Escaped);
    EXPECT_EQ(Word.releaseOwner(), OwnerRelease::Pending);
    const auto S = Word.load();
    EXPECT_FALSE(S.Owner);
    EXPECT_TRUE(S.Escaped);
    EXPECT_TRUE(S.Pending);
  }

  // 5. `setClosing` sets only the closing flag, which stays set.
  {
    GC::LifetimeWord<> Word;
    EXPECT_TRUE(Word.tryAdd(PinKind::Import));
    EXPECT_TRUE(Word.tryAdd(PinKind::Async));
    Word.setEscaped();
    auto Expected = Word.load();
    Expected.Closing = true;
    Word.setClosing();
    expectSame(Word.load(), Expected);
    Word.setClosing();
    expectSame(Word.load(), Expected);
  }

  // 6. With `Defer`, a release with no pin is pending.
  {
    GC::LifetimeWord<> Word;
    EXPECT_EQ(Word.releaseOwner(true), OwnerRelease::Pending);
    const auto S = Word.load();
    EXPECT_FALSE(S.Owner);
    EXPECT_TRUE(S.Pending);
    EXPECT_FALSE(S.hasPins());
    EXPECT_EQ(Word.releaseOwner(true), OwnerRelease::Repeated);
  }
}

TEST(GCModuleNodeTest, WordReleasesPins) {
  // Test the release of pins.
  //
  //   1.  With an owner, the fast path takes the last pin.
  //   2.  When pending, the fast path leaves the last pin.
  //   3.  The slow path takes the last pin and reports the delete.
  //   4.  The slow path reports no delete while a pin is left.
  //   5.  The slow path reports no delete for an escaped module.

  // 1. With an owner, the fast path takes the last pin.
  for (const auto Kind : {PinKind::Import, PinKind::Async}) {
    GC::LifetimeWord<> Word;
    EXPECT_TRUE(Word.tryAdd(Kind));
    EXPECT_TRUE(Word.tryRelease(Kind));
    const auto S = Word.load();
    EXPECT_TRUE(S.Owner);
    EXPECT_FALSE(S.hasPins());
  }

  // 2. When pending, the fast path leaves the last pin. 3. The slow path takes
  // it and reports the delete.
  for (const auto Last : {PinKind::Import, PinKind::Async}) {
    const auto First =
        Last == PinKind::Import ? PinKind::Async : PinKind::Import;
    GC::LifetimeWord<> Word;
    EXPECT_TRUE(Word.tryAdd(PinKind::Import));
    EXPECT_TRUE(Word.tryAdd(PinKind::Async));
    EXPECT_EQ(Word.releaseOwner(), OwnerRelease::Pending);
    EXPECT_TRUE(Word.tryRelease(First));
    const auto Before = Word.load();
    EXPECT_FALSE(Word.tryRelease(Last));
    const auto After = Word.load();
    EXPECT_EQ(After.Pending, Before.Pending);
    EXPECT_EQ(After.ImportPins, Before.ImportPins);
    EXPECT_EQ(After.AsyncPins, Before.AsyncPins);
    EXPECT_TRUE(After.hasPins());

    EXPECT_TRUE(Word.releaseSlow(Last));
    const auto S = Word.load();
    EXPECT_TRUE(S.Pending);
    EXPECT_FALSE(S.hasPins());
  }

  // 4. The slow path reports no delete while a pin is left.
  {
    GC::LifetimeWord<> Word;
    EXPECT_TRUE(Word.tryAdd(PinKind::Import));
    EXPECT_TRUE(Word.tryAdd(PinKind::Async));
    EXPECT_EQ(Word.releaseOwner(), OwnerRelease::Pending);
    EXPECT_FALSE(Word.releaseSlow(PinKind::Import));
    EXPECT_EQ(Word.load().AsyncPins, 1U);
  }

  // 5. The slow path reports no delete for an escaped module.
  {
    GC::LifetimeWord<> Word;
    EXPECT_TRUE(Word.tryAdd(PinKind::Import));
    EXPECT_TRUE(Word.tryAdd(PinKind::Async));
    Word.setEscaped();
    EXPECT_EQ(Word.releaseOwner(), OwnerRelease::Pending);
    EXPECT_TRUE(Word.tryRelease(PinKind::Import));
    EXPECT_FALSE(Word.tryRelease(PinKind::Async));
    EXPECT_FALSE(Word.releaseSlow(PinKind::Async));
    const auto S = Word.load();
    EXPECT_TRUE(S.Escaped);
    EXPECT_FALSE(S.hasPins());
  }
}

TEST(GCModuleNodeTest, TableReusesEntries) {
  // Test the reuse of entries.
  //
  //   1.  The first entry has index 1 and generation 1.
  //   2.  A freed entry comes back with a new generation.
  //   3.  Growth keeps the indexes distinct and moves no entry.
  //   4.  Index 0 names no entry.
  using Id = GC::NodeId<32, 32>;
  using Table = GC::NodeTable<TestEntry, Id>;
  static_assert(Table::kChunkEntries == 4096);
  Table T;

  // 1. The first entry has index 1 and generation 1.
  EXPECT_EQ(T.takeLocked(), nullptr);
  EXPECT_FALSE(T.isFullLocked());
  EXPECT_EQ(T.find(Id{}), nullptr);
  TestEntry *First = growAndTake(T);
  ASSERT_NE(First, nullptr);
  EXPECT_EQ(First->Index, 1U);
  EXPECT_EQ(First->Generation.load(), 1U);
  EXPECT_EQ(T.get(1), First);
  EXPECT_EQ(T.find(Id{1, 1}), First);
  EXPECT_EQ(T.find(Id{1, 0}), nullptr);
  EXPECT_EQ(T.find(Id{1, 2}), nullptr);

  // 2. After a free, the old id finds nothing, and the entry comes back.
  T.freeLocked(*First);
  EXPECT_EQ(T.find(Id{1, 1}), nullptr);
  EXPECT_EQ(T.takeLocked(), First);
  EXPECT_EQ(First->Index, 1U);
  EXPECT_EQ(First->Generation.load(), 2U);
  EXPECT_EQ(T.find(Id{1, 2}), First);
  EXPECT_EQ(T.find(Id{1, 1}), nullptr);

  // 3. After 5,000 takes, the indexes are distinct and no entry moved.
  std::set<uint32_t> Indexes{First->Index};
  for (uint32_t I = 0; I < 5000; ++I) {
    TestEntry *Entry = growAndTake(T);
    ASSERT_NE(Entry, nullptr);
    EXPECT_EQ(T.get(Entry->Index), Entry);
    Indexes.insert(Entry->Index);
  }
  EXPECT_EQ(Indexes.size(), 5001U);
  EXPECT_EQ(Indexes.count(0), 0U);
  EXPECT_EQ(T.get(1), First);

  // 4. Index 0 names no entry, also with the generation of its chunk.
  EXPECT_EQ(T.get(0)->Generation.load(), 1U);
  EXPECT_EQ(T.find(Id{0, 1}), nullptr);
}

TEST(GCModuleNodeTest, TableAppendsChunks) {
  // Test growths that find chunks in the table.
  //
  //   1.  Two growths made for an empty table append two chunks.
  //   2.  Two growths made after the directory exists append two chunks.

  // 1. Two growths made for an empty table append two chunks.
  {
    using Id = GC::NodeId<13, 2>;
    using Table = GC::NodeTable<TestEntry, Id>;
    static_assert(Table::kChunkEntries == 4096);
    Table T;
    auto First = T.makeGrowth();
    auto Second = T.makeGrowth();
    ASSERT_TRUE(First);
    ASSERT_TRUE(Second);
    T.growLocked(*First);
    T.growLocked(*Second);
    for (uint32_t I = 1; I < 2 * 4096; ++I) {
      TestEntry *Entry = T.takeLocked();
      ASSERT_NE(Entry, nullptr);
      ASSERT_EQ(Entry->Index, I);
      ASSERT_EQ(T.find(Id{I, 1}), Entry);
    }
    EXPECT_EQ(T.takeLocked(), nullptr);
    EXPECT_TRUE(T.isFullLocked());
  }

  // 2. Two growths made after the directory exists append two chunks.
  {
    using Id = GC::NodeId<14, 2>;
    GC::NodeTable<TestEntry, Id> T;
    ASSERT_NE(growAndTake(T), nullptr);
    auto Second = T.makeGrowth();
    auto Third = T.makeGrowth();
    ASSERT_TRUE(Second);
    ASSERT_TRUE(Third);
    T.growLocked(*Second);
    T.growLocked(*Third);
    for (uint32_t I = 2; I < 3 * 4096; ++I) {
      TestEntry *Entry = T.takeLocked();
      ASSERT_NE(Entry, nullptr);
      ASSERT_EQ(Entry->Index, I);
      ASSERT_EQ(T.find(Id{I, 1}), Entry);
    }
    EXPECT_EQ(T.takeLocked(), nullptr);
    EXPECT_FALSE(T.isFullLocked());
  }
}

TEST(GCModuleNodeTest, TableRetiresEntries) {
  // Test the limits of the table.
  //
  //   1.  A table with no index left is full.
  //   2.  An entry at the last generation is retired.
  //   3.  A debug build refuses to free a retired entry.
  using Id = GC::NodeId<3, 2>;
  using Table = GC::NodeTable<TestEntry, Id>;
  static_assert(Table::kChunkEntries == 8);
  static_assert(Id::kMaxGeneration == 3);
  Table T;

  // 1. Seven takes pass, and then the table is full.
  TestEntry *First = nullptr;
  for (uint32_t I = 1; I <= 7; ++I) {
    TestEntry *Entry = growAndTake(T);
    ASSERT_NE(Entry, nullptr);
    EXPECT_EQ(Entry->Index, I);
    EXPECT_FALSE(I < 7 && T.isFullLocked());
    if (I == 1) {
      First = Entry;
    }
  }
  EXPECT_EQ(T.takeLocked(), nullptr);
  EXPECT_TRUE(T.isFullLocked());

  // 2. One entry goes through generations 1, 2, and 3.
  for (uint32_t Generation = 1; Generation <= 3; ++Generation) {
    EXPECT_EQ(First->Generation.load(), Generation);
    EXPECT_EQ(T.find(Id{1, Generation}), First);
    T.freeLocked(*First);
    if (Generation < 3) {
      EXPECT_FALSE(T.isFullLocked());
      ASSERT_EQ(T.takeLocked(), First);
    }
  }
  EXPECT_EQ(First->Generation.load(), 0U);
  EXPECT_EQ(T.takeLocked(), nullptr);
  EXPECT_TRUE(T.isFullLocked());
  for (uint32_t Generation = 0; Generation <= 3; ++Generation) {
    EXPECT_EQ(T.find(Id{1, Generation}), nullptr);
  }

  // 3. A debug build refuses to free a retired entry.
#if !defined(NDEBUG) && GTEST_HAS_DEATH_TEST
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_DEATH(T.freeLocked(*First), "");
#endif
}

TEST(GCModuleNodeTest, TableDropsUnusedGrowth) {
  // Test a growth that the table does not need.
  //
  //   1.  The second of two growths changes nothing.
  using Id = GC::NodeId<3, 2>;
  GC::NodeTable<TestEntry, Id> T;

  // 1. The second of two growths changes nothing.
  auto Used = T.makeGrowth();
  auto Unused = T.makeGrowth();
  ASSERT_TRUE(Used);
  ASSERT_TRUE(Unused);
  T.growLocked(*Used);
  TestEntry *First = T.takeLocked();
  TestEntry *Second = T.takeLocked();
  ASSERT_NE(First, nullptr);
  ASSERT_NE(Second, nullptr);
  T.growLocked(*Unused);
  EXPECT_EQ(T.get(1), First);
  EXPECT_EQ(T.get(2), Second);
  EXPECT_EQ(T.find(Id{1, 1}), First);
  EXPECT_EQ(T.find(Id{2, 1}), Second);
  for (uint32_t I = 3; I <= 7; ++I) {
    TestEntry *Entry = T.takeLocked();
    ASSERT_NE(Entry, nullptr);
    EXPECT_EQ(Entry->Index, I);
  }
  EXPECT_EQ(T.takeLocked(), nullptr);
  EXPECT_TRUE(T.isFullLocked());
}

TEST(GCModuleNodeTest, EdgesPinOnce) {
  // Test the edges and the pins that they hold.
  //
  //   1.  Two edges to one provider are one edge with one pin.
  //   2.  More room keeps the edges.
  //   3.  In a diamond, the end of an importer lowers each count by one.
  //   4.  The end of a chain ends each released provider once.

  // 1. Two edges to one provider are one edge with one pin.
  {
    Graph G;
    auto *Importer = makeNode(G);
    auto *Provider = makeNode(G);
    ASSERT_TRUE(Importer != nullptr && Provider != nullptr);
    link(G, *Importer, {Provider, Provider});
    EXPECT_EQ(Importer->Providers, std::vector<Graph::Node *>{Provider});
    EXPECT_EQ(Provider->Word.load().ImportPins, 1U);

    // 2. More room keeps the edges.
    const auto *Room = Importer->Providers.data();
    EXPECT_TRUE(G.reserveEdges(*Importer, 1));
    EXPECT_EQ(Importer->Providers.data(), Room);
    EXPECT_TRUE(G.reserveEdges(*Importer, 100));
    EXPECT_GE(Importer->Providers.capacity(), 101U);
    EXPECT_EQ(Importer->Providers, std::vector<Graph::Node *>{Provider});
    EXPECT_EQ(Provider->Word.load().ImportPins, 1U);
  }

  // 3. In a diamond, the end of an importer lowers each count by one.
  {
    Graph G;
    auto *Top = makeNode(G);
    auto *Left = makeNode(G);
    auto *Right = makeNode(G);
    auto *Bottom = makeNode(G);
    ASSERT_TRUE(Top != nullptr && Left != nullptr && Right != nullptr &&
                Bottom != nullptr);
    link(G, *Left, {Bottom});
    link(G, *Right, {Bottom});
    link(G, *Top, {Left, Right});
    EXPECT_EQ(Left->Word.load().ImportPins, 1U);
    EXPECT_EQ(Right->Word.load().ImportPins, 1U);
    EXPECT_EQ(Bottom->Word.load().ImportPins, 2U);

    EXPECT_EQ(endNode(G, *Top).size(), 1U);
    EXPECT_EQ(Left->Word.load().ImportPins, 0U);
    EXPECT_EQ(Right->Word.load().ImportPins, 0U);
    EXPECT_EQ(Bottom->Word.load().ImportPins, 2U);
    EXPECT_EQ(endNode(G, *Left).size(), 1U);
    EXPECT_EQ(Bottom->Word.load().ImportPins, 1U);
    EXPECT_EQ(endNode(G, *Right).size(), 1U);
    EXPECT_EQ(Bottom->Word.load().ImportPins, 0U);
    EXPECT_EQ(Bottom->State.load(), NodeState::Live);
    EXPECT_EQ(G.getNodeCount(), 1U);
  }

  // 4. The end of a chain ends each released provider once.
  {
    Graph G;
    auto *Importer = makeNode(G);
    auto *Middle = makeNode(G);
    auto *Last = makeNode(G);
    ASSERT_TRUE(Importer != nullptr && Middle != nullptr && Last != nullptr);
    link(G, *Middle, {Last});
    link(G, *Importer, {Middle});
    const std::vector<uint32_t> Expected{Importer->Index, Middle->Index,
                                         Last->Index};
    EXPECT_FALSE(G.releaseOwner(*Last));
    EXPECT_FALSE(G.releaseOwner(*Middle));
    EXPECT_EQ(G.getPendingCount(), 2U);
    ASSERT_TRUE(G.releaseOwner(*Importer));
    EXPECT_EQ(endNode(G, *Importer), Expected);
    EXPECT_EQ(G.getPendingCount(), 0U);
    EXPECT_EQ(G.getNodeCount(), 0U);
  }
}

TEST(GCModuleNodeTest, AdmissionFailureChangesNothing) {
  // Test the failures of an admission.
  //
  //   1.  A provider with a full count refuses an edge.
  //   2.  A pending provider refuses an edge.
  //   3.  A module with a full count refuses a holder.
  //   4.  A full table refuses a node.
  Graph G;
  auto *Importer = makeNode(G);
  auto *Provider = makeNode(G);
  ASSERT_TRUE(Importer != nullptr && Provider != nullptr);
  ASSERT_TRUE(G.reserveEdges(*Importer, 1));
  for (uint32_t I = 0; I < 3; ++I) {
    EXPECT_TRUE(G.addHolder(*Provider));
  }

  // 1. A provider with a full count refuses an edge.
  {
    const auto Before = Provider->Word.load();
    EXPECT_EQ(Before.ImportPins, 3U);
    const auto Res = G.addEdge(*Importer, *Provider, NoShade);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ModulePinLimit);
    EXPECT_TRUE(Importer->Providers.empty());
    expectSame(Provider->Word.load(), Before);
  }

  // 2. A pending provider refuses an edge, also with room for a pin.
  {
    EXPECT_FALSE(G.releaseOwner(*Provider));
    EXPECT_FALSE(G.releaseDependent(*Provider));
    const auto Before = Provider->Word.load();
    EXPECT_EQ(Before.ImportPins, 2U);
    const auto Res = G.addEdge(*Importer, *Provider, NoShade);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ModuleReleased);
    EXPECT_TRUE(Importer->Providers.empty());
    expectSame(Provider->Word.load(), Before);
    EXPECT_EQ(Provider->State.load(), NodeState::Pending);
  }

  // 3. A pending module takes a holder until its count is full.
  {
    EXPECT_TRUE(G.addHolder(*Provider));
    const auto Before = Provider->Word.load();
    EXPECT_EQ(Before.ImportPins, 3U);
    const auto Res = G.addHolder(*Provider);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ModulePinLimit);
    expectSame(Provider->Word.load(), Before);
  }

  // 4. A full table refuses a node.
  {
    for (uint32_t I = 3; I <= 15; ++I) {
      ASSERT_NE(makeNode(G), nullptr);
    }
    EXPECT_EQ(G.getNodeCount(), 15U);
    const auto Res = G.createNode(nullptr);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::AllocationFailed);
    EXPECT_EQ(G.getNodeCount(), 15U);
    EXPECT_EQ(G.getPendingCount(), 1U);
  }
}

TEST(GCModuleNodeTest, ReleaseStates) {
  // Test the states after the releases of the owner and a holder.
  //
  //   1.  With no pin, the owner release queues the delete.
  //   2.  With a holder, the last pin queues the delete.
  //   3.  Modules leave the pending list in any order.
  //   4.  An escaped module stays pending.
  Graph G;

  // 1. With no pin, the owner release queues the delete.
  {
    auto *N = makeNode(G);
    ASSERT_NE(N, nullptr);
    EXPECT_TRUE(G.releaseOwner(*N));
    EXPECT_EQ(N->State.load(), NodeState::DeletingQueued);
    EXPECT_EQ(G.getPendingCount(), 0U);
    EXPECT_FALSE(G.releaseOwner(*N));
    EXPECT_EQ(N->State.load(), NodeState::DeletingQueued);
    EXPECT_EQ(endNode(G, *N).size(), 1U);
  }

  // 2. With a holder, the last pin queues the delete.
  {
    auto *N = makeNode(G);
    ASSERT_NE(N, nullptr);
    EXPECT_TRUE(G.addHolder(*N));
    EXPECT_FALSE(G.releaseOwner(*N));
    EXPECT_EQ(N->State.load(), NodeState::Pending);
    EXPECT_EQ(G.getPendingCount(), 1U);
    EXPECT_FALSE(G.releaseOwner(*N));
    EXPECT_EQ(G.getPendingCount(), 1U);
    EXPECT_TRUE(G.releaseDependent(*N));
    EXPECT_EQ(N->State.load(), NodeState::DeletingQueued);
    EXPECT_EQ(G.getPendingCount(), 0U);
    EXPECT_EQ(endNode(G, *N).size(), 1U);
  }
  EXPECT_EQ(G.getNodeCount(), 0U);

  // 3. Modules leave the pending list in any order.
  {
    std::vector<Graph::Node *> Nodes;
    for (uint32_t I = 0; I < 3; ++I) {
      Nodes.push_back(makeNode(G));
      ASSERT_NE(Nodes.back(), nullptr);
      EXPECT_TRUE(G.addHolder(*Nodes.back()));
      EXPECT_FALSE(G.releaseOwner(*Nodes.back()));
    }
    EXPECT_EQ(G.getPendingCount(), 3U);
    uint64_t Left = 3;
    for (const uint32_t I : {1U, 0U, 2U}) {
      EXPECT_TRUE(G.releaseDependent(*Nodes[I]));
      EXPECT_EQ(G.getPendingCount(), --Left);
      EXPECT_EQ(endNode(G, *Nodes[I]).size(), 1U);
    }
  }
  EXPECT_EQ(G.getNodeCount(), 0U);

  // 4. An escaped module stays pending. The graph frees its node.
  {
    auto *N = makeNode(G);
    ASSERT_NE(N, nullptr);
    EXPECT_TRUE(G.addHolder(*N));
    N->Word.setEscaped();
    EXPECT_FALSE(G.releaseOwner(*N));
    EXPECT_FALSE(G.releaseDependent(*N));
    EXPECT_FALSE(N->Word.load().hasPins());
    EXPECT_EQ(N->State.load(), NodeState::Pending);
    EXPECT_EQ(G.getPendingCount(), 1U);
    EXPECT_EQ(G.getNodeCount(), 1U);
  }
}

TEST(GCModuleNodeTest, AsyncPins) {
  // Test the async pins of a module.
  //
  //   1.  With an async pin, the owner release makes the module pending.
  //   2.  The release of the last async pin leaves the module pending.
  //   3.  A pending module refuses an async pin.
  //   4.  A full count refuses an async pin and changes nothing.
  //   5.  With both kinds, the import pin goes first. Nothing ends the module.
  //   6.  With both kinds, the async pin goes first. The import pin ends the
  //       module.
  Graph G;

  // 1. With an async pin, the owner release makes the module pending.
  auto *N = makeNode(G);
  ASSERT_NE(N, nullptr);
  EXPECT_TRUE(G.addAsyncPin(*N));
  EXPECT_TRUE(G.addAsyncPin(*N));
  EXPECT_EQ(N->Word.load().AsyncPins, 2U);
  EXPECT_EQ(N->Word.load().ImportPins, 0U);
  G.releaseAsyncPin(*N);
  EXPECT_EQ(N->Word.load().AsyncPins, 1U);
  EXPECT_FALSE(G.releaseOwner(*N));
  EXPECT_EQ(N->State.load(), NodeState::Pending);
  EXPECT_EQ(G.getPendingCount(), 1U);

  // 2. The release of the last async pin leaves the module pending.
  G.releaseAsyncPin(*N);
  EXPECT_FALSE(N->Word.load().hasPins());
  EXPECT_EQ(N->State.load(), NodeState::Pending);
  EXPECT_EQ(G.getPendingCount(), 1U);
  EXPECT_EQ(G.getNodeCount(), 1U);

  // 3. A pending module refuses an async pin.
  {
    const auto Before = N->Word.load();
    const auto Res = G.addAsyncPin(*N);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ModuleReleased);
    expectSame(N->Word.load(), Before);
  }

  // 4. A full count refuses an async pin and changes nothing.
  {
    auto *Full = makeNode(G);
    ASSERT_NE(Full, nullptr);
    for (uint32_t I = 0; I < 3; ++I) {
      EXPECT_TRUE(G.addAsyncPin(*Full));
    }
    const auto Before = Full->Word.load();
    const auto Res = G.addAsyncPin(*Full);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ModulePinLimit);
    expectSame(Full->Word.load(), Before);
    EXPECT_EQ(Full->State.load(), NodeState::Live);
    for (uint32_t I = 0; I < 3; ++I) {
      G.releaseAsyncPin(*Full);
    }
    EXPECT_TRUE(G.releaseOwner(*Full));
    EXPECT_EQ(endNode(G, *Full).size(), 1U);
  }

  // 5. With both kinds, the import pin goes first. Nothing ends the module.
  {
    auto *Both = makeNode(G);
    ASSERT_NE(Both, nullptr);
    EXPECT_TRUE(G.addHolder(*Both));
    EXPECT_TRUE(G.addAsyncPin(*Both));
    EXPECT_FALSE(G.releaseOwner(*Both));
    EXPECT_FALSE(G.releaseDependent(*Both));
    G.releaseAsyncPin(*Both);
    EXPECT_FALSE(Both->Word.load().hasPins());
    EXPECT_EQ(Both->State.load(), NodeState::Pending);
    EXPECT_EQ(G.getPendingCount(), 2U);
  }

  // 6. With both kinds, the async pin goes first. The import pin ends the
  // module.
  {
    auto *Both = makeNode(G);
    ASSERT_NE(Both, nullptr);
    EXPECT_TRUE(G.addHolder(*Both));
    EXPECT_TRUE(G.addAsyncPin(*Both));
    EXPECT_FALSE(G.releaseOwner(*Both));
    G.releaseAsyncPin(*Both);
    EXPECT_EQ(Both->State.load(), NodeState::Pending);
    EXPECT_EQ(G.getPendingCount(), 3U);
    EXPECT_TRUE(G.releaseDependent(*Both));
    EXPECT_EQ(Both->State.load(), NodeState::DeletingQueued);
    EXPECT_EQ(G.getPendingCount(), 2U);
    EXPECT_EQ(endNode(G, *Both).size(), 1U);
  }
}

TEST(GCModuleNodeTest, CohortTakesPendingList) {
  // Test the cohort and the roots of a module cycle.
  //
  //   1.  A live node is a root, and a pending node is not.
  //   2.  A member of the cohort with an async pin is a root too.
  //   3.  A module released in the cycle is not in the cohort.
  //   4.  After the cycle, all are pending and can leave the list.
  //   5.  A module whose delete started before the cycle is not in the cohort
  //       and does not come back to the list. It is a root until it is dead.
  Graph G;
  auto *First = makeNode(G);
  auto *Live = makeNode(G);
  auto *Second = makeNode(G);
  ASSERT_TRUE(First != nullptr && Live != nullptr && Second != nullptr);
  for (auto *N : {First, Second}) {
    EXPECT_TRUE(G.addHolder(*N));
    EXPECT_FALSE(G.releaseOwner(*N));
  }

  // 1. A live node is a root, and a pending node is not.
  EXPECT_EQ(beginCycle(G), std::vector<Graph::Node *>{Live});
  EXPECT_TRUE(First->InCohort);
  EXPECT_TRUE(Second->InCohort);
  EXPECT_FALSE(Live->InCohort);
  EXPECT_EQ(G.getPendingCount(), 0U);
  endCycle(G);
  EXPECT_FALSE(First->InCohort);
  EXPECT_EQ(G.getPendingCount(), 2U);

  // 2. A member of the cohort with an async pin is a root too.
  auto *Async = makeNode(G);
  ASSERT_NE(Async, nullptr);
  EXPECT_TRUE(G.addAsyncPin(*Async));
  EXPECT_FALSE(G.releaseOwner(*Async));
  EXPECT_EQ(beginCycle(G), (std::vector<Graph::Node *>{Live, Async}));
  EXPECT_TRUE(Async->InCohort);

  // 3. A module released in the cycle is not in the cohort.
  EXPECT_TRUE(G.addHolder(*Live));
  EXPECT_FALSE(G.releaseOwner(*Live));
  EXPECT_FALSE(Live->InCohort);
  EXPECT_EQ(G.getPendingCount(), 1U);

  // 4. After the cycle, all are pending and can leave the list.
  endCycle(G);
  EXPECT_EQ(G.getPendingCount(), 4U);
  uint64_t Left = 4;
  for (auto *N : {Second, Live, First}) {
    EXPECT_EQ(N->State.load(), NodeState::Pending);
    EXPECT_TRUE(G.releaseDependent(*N));
    EXPECT_EQ(G.getPendingCount(), --Left);
    EXPECT_EQ(endNode(G, *N).size(), 1U);
  }
  EXPECT_EQ(Async->State.load(), NodeState::Pending);
  EXPECT_EQ(G.getNodeCount(), 1U);

  // 5. A delete that started before the cycle takes no part in the cohort.
  {
    auto *Queued = makeNode(G);
    auto *Dead = makeNode(G);
    ASSERT_TRUE(Queued != nullptr && Dead != nullptr);
    EXPECT_TRUE(G.addHolder(*Queued));
    EXPECT_FALSE(G.releaseOwner(*Queued));
    EXPECT_TRUE(G.releaseDependent(*Queued));
    Graph::Node *Ended = nullptr;
    G.beginDelete(*Dead);
    G.endModule(*Dead, Ended, NoShade);
    EXPECT_EQ(beginCycle(G), (std::vector<Graph::Node *>{Queued, Async}));
    EXPECT_FALSE(Queued->InCohort);
    EXPECT_FALSE(Dead->InCohort);
    G.beginDelete(*Queued);
    G.endDelete(*Dead);
    endCycle(G);
    EXPECT_EQ(Queued->State.load(), NodeState::DeletingRunning);
    EXPECT_EQ(G.getPendingCount(), 1U);
    EXPECT_EQ(G.getNodeCount(), 2U);
    G.endModule(*Queued, Ended, NoShade);
    G.endDelete(*Queued);
    EXPECT_EQ(Ended, nullptr);
    EXPECT_EQ(G.getNodeCount(), 1U);
  }
}

TEST(GCModuleNodeTest, MarksFollowEpoch) {
  // Test the marks of nodes.
  //
  //   1.  In a cycle, the first mark counts, and the second does not.
  //   2.  The next cycle needs a new mark.
  //   3.  A node made in the cycle is marked.
  //   4.  A dead node and a freed entry take no mark.
  //   5.  An entry that no module used takes no mark.
  //   6.  Of two threads, one gives the first mark. Best-effort race.
  Graph G;
  auto *N = makeNode(G);
  ASSERT_NE(N, nullptr);

  // 1. In a cycle, the first mark counts, and the second does not.
  beginCycle(G);
  EXPECT_FALSE(G.isMarked(*N));
  EXPECT_TRUE(G.tryMark(*N));
  EXPECT_TRUE(G.isMarked(*N));
  EXPECT_FALSE(G.tryMark(*N));
  EXPECT_TRUE(G.isMarked(*N));
  endCycle(G);

  // 2. The next cycle needs a new mark.
  beginCycle(G);
  EXPECT_FALSE(G.isMarked(*N));
  EXPECT_TRUE(G.tryMark(*N));

  // 3. A node made in the cycle is marked, until the next cycle.
  auto *New = makeNode(G);
  ASSERT_NE(New, nullptr);
  EXPECT_TRUE(G.isMarked(*New));
  EXPECT_FALSE(G.tryMark(*New));
  endCycle(G);
  beginCycle(G);
  EXPECT_FALSE(G.isMarked(*New));

  // 4. A dead node and a freed entry take no mark.
  Graph::Node *Ended = nullptr;
  G.beginDelete(*New);
  G.endModule(*New, Ended, IgnoreShade);
  EXPECT_FALSE(G.tryMark(*New));
  G.endDelete(*New);
  EXPECT_FALSE(G.tryMark(*New));
  endCycle(G);
  EXPECT_EQ(G.getNodeCount(), 1U);
  EXPECT_EQ(beginCycle(G), std::vector<Graph::Node *>{N});
  EXPECT_FALSE(G.tryMark(*New));
  EXPECT_FALSE(G.isMarked(*New));

  // 5. An entry that no module used takes no mark.
  EXPECT_FALSE(G.tryMark(*G.get(15)));
  endCycle(G);

  // 6. Of two threads, one gives the first mark. Best-effort race.
  std::atomic<uint32_t> Firsts{0};
  const auto Mark = [&]() { Firsts += G.tryMark(*N) ? 1U : 0U; };
  runRace(
      20000,
      [&]() {
        Firsts.store(0);
        beginCycle(G);
      },
      Mark, Mark,
      [&]() {
        EXPECT_EQ(Firsts.load(), 1U);
        endCycle(G);
      });
}

TEST(GCModuleNodeTest, EdgesShadeProviders) {
  // Test the calls of the shade for a change of an edge.
  //
  //   1.  In a cycle, a new edge shades its provider.
  //   2.  An edge that exists and an edge that fails shade nothing.
  //   3.  In a cycle, the end of a module shades each provider while the edges
  //       are still there and the module is not dead.
  //   4.  Outside a cycle, nothing is shaded.
  Graph G;
  auto *Importer = makeNode(G);
  auto *Before = makeNode(G);
  auto *Provider = makeNode(G);
  auto *Released = makeNode(G);
  ASSERT_TRUE(Importer != nullptr && Before != nullptr && Provider != nullptr &&
              Released != nullptr);
  std::vector<Graph::Node *> Shaded;
  const auto Shade = [&](Graph::Node &N) { Shaded.push_back(&N); };
  const auto GetProviders = [&](Graph::Node &N) {
    std::vector<Graph::Node *> Found;
    G.forEachProvider(N, [&](Graph::Node &P) { Found.push_back(&P); });
    return Found;
  };
  link(G, *Importer, {Before});
  EXPECT_TRUE(G.reserveEdges(*Importer, 2));
  EXPECT_TRUE(G.addHolder(*Released));
  EXPECT_FALSE(G.releaseOwner(*Released));

  // 1. In a cycle, a new edge shades its provider.
  beginCycle(G);
  EXPECT_TRUE(G.addEdge(*Importer, *Provider, Shade));
  EXPECT_EQ(Shaded, std::vector<Graph::Node *>{Provider});
  EXPECT_EQ(GetProviders(*Importer),
            (std::vector<Graph::Node *>{Before, Provider}));

  // 2. An edge that exists and an edge that fails shade nothing.
  Shaded.clear();
  EXPECT_TRUE(G.addEdge(*Importer, *Provider, Shade));
  EXPECT_FALSE(G.addEdge(*Importer, *Released, Shade));
  EXPECT_TRUE(Shaded.empty());

  // 3. In a cycle, the end of a module shades each provider while the edges are
  // still there and the module is not dead.
  Graph::Node *Ended = nullptr;
  G.beginDelete(*Importer);
  G.endModule(*Importer, Ended, [&](Graph::Node &N) {
    EXPECT_EQ(Importer->Providers.size(), 2U);
    EXPECT_FALSE(Importer->Dead.load());
    EXPECT_EQ(N.Word.load().ImportPins, 1U);
    Shade(N);
  });
  EXPECT_EQ(Shaded, (std::vector<Graph::Node *>{Before, Provider}));
  EXPECT_TRUE(GetProviders(*Importer).empty());
  EXPECT_TRUE(Importer->Dead.load());
  EXPECT_EQ(Provider->Word.load().ImportPins, 0U);
  EXPECT_EQ(Ended, nullptr);
  G.endDelete(*Importer);
  endCycle(G);

  // 4. Outside a cycle, nothing is shaded. The two calls use `NoShade`.
  link(G, *Before, {Provider});
  EXPECT_EQ(GetProviders(*Before), std::vector<Graph::Node *>{Provider});
  EXPECT_EQ(endNode(G, *Before).size(), 1U);
  EXPECT_EQ(Provider->Word.load().ImportPins, 0U);
}

TEST(GCModuleNodeTest, CycleDefersDeletes) {
  // Test the releases and the deletes in a module cycle.
  //
  //   1.  An owner release with no pin leaves the module pending.
  //   2.  The last import release leaves a member of the cohort pending.
  //   3.  The end of the last importer leaves the provider pending.
  //   4.  A module that ends is done, and its id is valid until the end of the
  //       cycle.
  //   5.  After the cycle, a module with no pin stays pending. The release of
  //       a later holder ends it.
  //   6.  After the cycle, the last async pin of a member that lost its import
  //       pin in the cycle leaves it pending.
  //   7.  The graph frees the cohort and the dead nodes of an active cycle.
  Graph G;
  auto *Owned = makeNode(G);
  auto *Member = makeNode(G);
  auto *Both = makeNode(G);
  auto *Importer = makeNode(G);
  auto *Provider = makeNode(G);
  ASSERT_TRUE(Owned != nullptr && Member != nullptr && Both != nullptr &&
              Importer != nullptr && Provider != nullptr);
  link(G, *Importer, {Provider});
  EXPECT_TRUE(G.addHolder(*Member));
  EXPECT_TRUE(G.addHolder(*Both));
  EXPECT_TRUE(G.addAsyncPin(*Both));
  for (auto *N : {Member, Both, Provider}) {
    EXPECT_FALSE(G.releaseOwner(*N));
  }
  beginCycle(G);

  // 1. An owner release with no pin leaves the module pending.
  EXPECT_FALSE(G.releaseOwner(*Owned));
  EXPECT_EQ(Owned->State.load(), NodeState::Pending);
  EXPECT_TRUE(Owned->Word.load().Pending);
  EXPECT_FALSE(G.releaseOwner(*Owned));
  EXPECT_EQ(G.getPendingCount(), 1U);

  // 2. The last import release leaves a member of the cohort pending.
  EXPECT_FALSE(G.releaseDependent(*Member));
  EXPECT_FALSE(G.releaseDependent(*Both));
  EXPECT_FALSE(Member->Word.load().hasPins());
  EXPECT_EQ(Member->State.load(), NodeState::Pending);

  // 3. The end of the last importer leaves the provider pending.
  const uint32_t Index = Importer->Index;
  const uint32_t Generation = Importer->Generation.load();
  Graph::Node *Ended = nullptr;
  G.beginDelete(*Importer);
  G.endModule(*Importer, Ended, IgnoreShade);
  EXPECT_EQ(Ended, nullptr);
  EXPECT_FALSE(Provider->Word.load().hasPins());
  EXPECT_EQ(Provider->State.load(), NodeState::Pending);

  // 4. A module that ends is done, and its id is valid until the end of the
  // cycle.
  G.endDelete(*Importer);
  EXPECT_EQ(Importer->State.load(), NodeState::Done);
  EXPECT_EQ(G.find({Index, Generation}), Importer);
  EXPECT_EQ(G.getNodeCount(), 5U);
  auto *New = makeNode(G);
  ASSERT_NE(New, nullptr);
  EXPECT_NE(New, Importer);
  endCycle(G);
  EXPECT_EQ(G.find({Index, Generation}), nullptr);
  EXPECT_EQ(G.getNodeCount(), 5U);
  EXPECT_EQ(makeNode(G), Importer);

  // 5. After the cycle, a module with no pin stays pending. The release of a
  // later holder ends it.
  EXPECT_EQ(G.getPendingCount(), 4U);
  uint64_t Left = 4;
  for (auto *N : {Owned, Member, Provider}) {
    EXPECT_EQ(N->State.load(), NodeState::Pending);
    EXPECT_FALSE(G.releaseOwner(*N));
    EXPECT_TRUE(G.addHolder(*N));
    EXPECT_TRUE(G.releaseDependent(*N));
    EXPECT_EQ(G.getPendingCount(), --Left);
    EXPECT_EQ(endNode(G, *N).size(), 1U);
  }

  // 6. The last async pin of a member that lost its import pin in the cycle
  // leaves it pending.
  G.releaseAsyncPin(*Both);
  EXPECT_FALSE(Both->Word.load().hasPins());
  EXPECT_EQ(Both->State.load(), NodeState::Pending);
  EXPECT_EQ(G.getPendingCount(), 1U);

  // 7. The graph frees the cohort and the dead nodes of an active cycle.
  beginCycle(G);
  G.beginDelete(*New);
  G.endModule(*New, Ended, IgnoreShade);
  G.endDelete(*New);
  EXPECT_TRUE(Both->InCohort);
  EXPECT_EQ(New->State.load(), NodeState::Done);
}

TEST(GCModuleNodeTest, UnseenCount) {
  // Test the count of the pending modules that no module cycle has seen, after
  // each operation of a table.
  Graph G;
  auto *Held = makeNode(G);
  auto *Escaped = makeNode(G);
  auto *Async = makeNode(G);
  auto *Mixed = makeNode(G);
  auto *Late = makeNode(G);
  auto *Seen = makeNode(G);
  auto *Free = makeNode(G);
  auto *Busy = makeNode(G);
  ASSERT_TRUE(Held != nullptr && Escaped != nullptr && Async != nullptr &&
              Mixed != nullptr && Late != nullptr && Seen != nullptr &&
              Free != nullptr && Busy != nullptr);
  for (auto *N : {Held, Mixed, Seen}) {
    EXPECT_TRUE(G.addHolder(*N));
  }
  for (auto *N : {Escaped, Async, Mixed, Late, Busy}) {
    EXPECT_TRUE(G.addAsyncPin(*N));
  }
  Escaped->Word.setEscaped();

  const auto Release = [&](Graph::Node *N) {
    return [&G, N]() { EXPECT_FALSE(G.releaseOwner(*N)); };
  };
  const auto ReleaseAsync = [&](Graph::Node *N) {
    return [&G, N]() { G.releaseAsyncPin(*N); };
  };
  const auto ReleaseImport = [&](Graph::Node *N, bool Delete) {
    return [&G, N, Delete]() { EXPECT_EQ(G.releaseDependent(*N), Delete); };
  };
  const auto Hold = [&](Graph::Node *N) {
    return [&G, N]() { EXPECT_TRUE(G.addHolder(*N)); };
  };
  const auto Begin = [&]() { beginCycle(G); };
  const auto End = [&]() { endCycle(G); };
  struct Step {
    const char *Name;
    std::function<void()> Run;
    uint64_t Unseen;
    uint64_t Pending;
  };
  const std::vector<Step> Steps = {
      {"owner release with a holder", Release(Held), 1, 1},
      {"repeated owner release", Release(Held), 1, 1},
      {"owner release with an async pin", Release(Async), 2, 2},
      {"delete of an unseen module", ReleaseImport(Held, true), 1, 1},
      {"owner release of an escaped module", Release(Escaped), 2, 2},
      {"owner release with both pins", Release(Mixed), 3, 3},
      {"owner release of another async one", Release(Late), 4, 4},
      {"owner release of another held one", Release(Seen), 5, 5},
      {"start of a cycle", Begin, 0, 0},
      {"last async pin of a member", ReleaseAsync(Async), 0, 0},
      {"last async pin of an escaped member", ReleaseAsync(Escaped), 0, 0},
      {"async pin of a member with a holder", ReleaseAsync(Mixed), 0, 0},
      {"last import pin of a member", ReleaseImport(Mixed, false), 0, 0},
      {"owner release in the cycle", Release(Free), 1, 1},
      {"async owner release in the cycle", Release(Busy), 2, 2},
      {"last async pin of an unseen module", ReleaseAsync(Busy), 2, 2},
      {"end of the cycle", End, 4, 7},
      {"start of the next cycle", Begin, 0, 0},
      {"end of the next cycle", End, 0, 7},
      {"last async pin of a seen module", ReleaseAsync(Late), 1, 7},
      {"delete of a seen module", ReleaseImport(Seen, true), 1, 6},
      {"holder of an unseen module", Hold(Late), 1, 6},
      {"delete of a module unseen again", ReleaseImport(Late, true), 0, 5},
  };
  EXPECT_EQ(G.getUnseenCount(), 0U);
  for (const auto &S : Steps) {
    S.Run();
    EXPECT_EQ(G.getUnseenCount(), S.Unseen) << S.Name;
    EXPECT_EQ(G.getPendingCount(), S.Pending) << S.Name;
  }
}

TEST(GCModuleNodeTest, TriggerCountsUnseen) {
  // Test the trigger of a module cycle with a threshold of 2 pending modules.
  //
  //   1.  Below the threshold, it is off.
  //   2.  At the threshold, it is on.
  //   3.  After a cycle, it is off, although the modules stay pending.
  //   4.  After one more release, it is on.
  //   5.  The last async pin of a member of the cohort ends in a cycle. It is
  //       off in the cycle, and on after it.
  constexpr uint64_t kThreshold = 2;
  Graph G;
  auto *First = makeNode(G);
  auto *Second = makeNode(G);
  auto *Async = makeNode(G);
  ASSERT_TRUE(First != nullptr && Second != nullptr && Async != nullptr);
  EXPECT_TRUE(G.addHolder(*First));
  EXPECT_TRUE(G.addHolder(*Second));
  EXPECT_TRUE(G.addAsyncPin(*Async));
  EXPECT_FALSE(G.isTriggered(kThreshold));

  // 1. Below the threshold, it is off.
  EXPECT_FALSE(G.releaseOwner(*First));
  EXPECT_EQ(G.getUnseenCount(), 1U);
  EXPECT_FALSE(G.isTriggered(kThreshold));

  // 2. At the threshold, it is on.
  EXPECT_FALSE(G.releaseOwner(*Second));
  EXPECT_TRUE(G.isTriggered(kThreshold));

  // 3. After a cycle, it is off, although the modules stay pending.
  beginCycle(G);
  EXPECT_FALSE(G.isTriggered(kThreshold));
  endCycle(G);
  EXPECT_EQ(G.getPendingCount(), 2U);
  EXPECT_FALSE(G.isTriggered(kThreshold));

  // 4. After one more release, it is on.
  EXPECT_FALSE(G.releaseOwner(*Async));
  EXPECT_TRUE(G.isTriggered(kThreshold));

  // 5. The last async pin of a member of the cohort ends in a cycle.
  beginCycle(G);
  G.releaseAsyncPin(*Async);
  EXPECT_FALSE(G.isTriggered(kThreshold));
  endCycle(G);
  EXPECT_TRUE(G.isTriggered(kThreshold));
}

TEST(GCModuleNodeTest, GateStaysClosed) {
  // Test 100 escaped and released modules, more than the threshold. They stay
  // pending and unseen, and no release requests a cycle. A safepoint starts
  // none.
  Subprocess::runWithPendingModules([] {
    constexpr uint64_t kCount = 100;
    static_assert(kCount > GC::kPendingThreshold);
    auto &C = GCTest::getProcessController();
    auto &Modules = C.getAllocator().getModules();
    std::vector<ValVariant> Stack;
    const auto Reg = C.registerStack(Stack);
    C.gcSafepoint();
    const uint64_t Seq = C.getAllocator().getPhase().Seq;
    const uint64_t Pending = Modules.getPendingCount();
    const uint64_t Unseen = Modules.getUnseenCount();
    for (uint64_t I = 0; I < kCount; ++I) {
      auto *const Mod = new Runtime::Instance::ModuleInstance("mod");
      ASSERT_TRUE(Mod->addHostFunc(
          "f", std::make_unique<GCTest::HostCall>(
                   std::vector<ValType>{}, std::vector<ValType>{},
                   [](auto &, auto, auto) -> Expect<void> { return {}; })));
      Runtime::markEscaped(RefVariant::makeFunc(Mod->findFuncExports("f")),
                           nullptr);
      Mod->terminate();
    }
    EXPECT_EQ(Modules.getPendingCount(), Pending + kCount);
    EXPECT_EQ(Modules.getUnseenCount(), Unseen + kCount);
    EXPECT_FALSE(C.isCycleRequested());
    C.gcSafepoint();
    EXPECT_EQ(C.getAllocator().getPhase().Seq, Seq);
  });
}

TEST(GCModuleNodeTest, FreedNodeLosesItsId) {
  // Test the free and the reuse of a node.
  //
  //   1.  The id of a freed node finds nothing.
  //   2.  The next node reuses the entry and keeps no old value.
  Graph G;
  int Storage = 0;
  auto *Mod = static_cast<Runtime::Instance::ModuleInstance *>(
      static_cast<void *>(&Storage));
  auto *Provider = makeNode(G);
  ASSERT_NE(Provider, nullptr);
  const auto Created = G.createNode(Mod);
  ASSERT_TRUE(Created);
  auto *Old = *Created;
  EXPECT_EQ(Old->Mod, Mod);
  const uint32_t Index = Old->Index;
  const uint32_t Generation = Old->Generation.load();
  EXPECT_EQ(G.find({Index, Generation}), Old);

  // 1. The id of a freed node finds nothing.
  link(G, *Old, {Provider});
  Old->Word.setEscaped();
  Old->NextEnded = Provider;
  Old->Cascade = Provider;
  EXPECT_EQ(endNode(G, *Old).size(), 1U);
  EXPECT_EQ(G.find({Index, Generation}), nullptr);
  EXPECT_EQ(Old->State.load(), NodeState::Done);
  EXPECT_TRUE(Old->Dead.load());
  EXPECT_EQ(Old->Mod, nullptr);
  EXPECT_EQ(G.getNodeCount(), 1U);

  // 2. The next node reuses the entry and keeps no old value.
  auto *New = makeNode(G);
  ASSERT_EQ(New, Old);
  EXPECT_EQ(New->Index, Index);
  EXPECT_EQ(New->Generation.load(), Generation + 1);
  EXPECT_EQ(G.find({Index, Generation}), nullptr);
  EXPECT_EQ(G.find({Index, Generation + 1}), New);
  expectSame(New->Word.load(), GC::LifetimeWord<2>().load());
  EXPECT_EQ(New->State.load(), NodeState::Live);
  EXPECT_FALSE(New->Dead.load());
  EXPECT_EQ(New->Holds, 0U);
  EXPECT_EQ(New->Mod, nullptr);
  EXPECT_TRUE(New->Providers.empty());
  EXPECT_EQ(New->PendingPrev, nullptr);
  EXPECT_EQ(New->PendingNext, nullptr);
  EXPECT_EQ(New->NextEnded, nullptr);
  EXPECT_EQ(New->Cascade, nullptr);
  EXPECT_EQ(G.getNodeCount(), 2U);
}

TEST(GCModuleNodeTest, OwnerReleaseRacesLastPin) {
  // Test the owner release against the release of the last pin. Exactly one of
  // them ends the node, and the other one reads no freed node. Best-effort
  // race.
  WideGraph G;
  WideGraph::Node *N = nullptr;
  std::atomic<uint32_t> Deletes{0};
  runRace(
      20000,
      [&]() {
        Deletes.store(0);
        N = makeNode(G);
        if (N != nullptr) {
          EXPECT_TRUE(G.addHolder(*N));
        }
      },
      [&]() {
        if (G.releaseOwner(*N)) {
          EXPECT_EQ(endNode(G, *N).size(), 1U);
          ++Deletes;
        }
      },
      [&]() {
        if (G.releaseDependent(*N)) {
          EXPECT_EQ(endNode(G, *N).size(), 1U);
          ++Deletes;
        }
      },
      [&]() {
        EXPECT_EQ(Deletes.load(), 1U);
        EXPECT_EQ(G.getNodeCount(), 0U);
        EXPECT_EQ(G.getPendingCount(), 0U);
      });
}

TEST(GCModuleNodeTest, AdmissionRacesOwnerRelease) {
  // Test an admission against the unlink and the owner release of the provider.
  // The importer misses the provider, or its edge keeps the provider until the
  // importer ends. Best-effort race.
  WideGraph G;
  WideGraph::Node *Importer = nullptr;
  WideGraph::Node *Provider = nullptr;
  std::mutex StoreMtx;
  bool Listed = false;
  bool Added = false;
  std::atomic<uint32_t> Ended{0};
  runRace(
      20000,
      [&]() {
        Listed = true;
        Added = false;
        Ended.store(0);
        Importer = makeNode(G);
        Provider = makeNode(G);
        if (Importer != nullptr) {
          EXPECT_TRUE(G.reserveEdges(*Importer, 1));
        }
      },
      [&]() {
        {
          const std::lock_guard<std::mutex> Lock(StoreMtx);
          Listed = false;
        }
        if (G.releaseOwner(*Provider)) {
          Ended += static_cast<uint32_t>(endNode(G, *Provider).size());
        }
      },
      [&]() {
        const std::lock_guard<std::mutex> Lock(StoreMtx);
        if (Listed) {
          EXPECT_TRUE(G.addEdge(*Importer, *Provider, NoShade));
          Added = true;
        }
      },
      [&]() {
        EXPECT_EQ(Ended.load(), Added ? 0U : 1U);
        EXPECT_EQ(G.getPendingCount(), Added ? 1U : 0U);
        EXPECT_EQ(G.getNodeCount(), Added ? 2U : 1U);
        EXPECT_TRUE(G.releaseOwner(*Importer));
        EXPECT_EQ(endNode(G, *Importer).size(), Added ? 2U : 1U);
        EXPECT_EQ(G.getPendingCount(), 0U);
        EXPECT_EQ(G.getNodeCount(), 0U);
      });
}

// Creates two nodes on two threads in a graph that has no chunk yet, then
// runs `Check` on the graph.
template <typename GraphT, typename FnT>
void raceGrowth(uint32_t Rounds, FnT &&Check) {
  std::optional<GraphT> G;
  typename GraphT::Node *A = nullptr;
  typename GraphT::Node *B = nullptr;
  runRace(
      Rounds, [&]() { G.emplace(); }, [&]() { A = makeNode(*G); },
      [&]() { B = makeNode(*G); },
      [&]() {
        ASSERT_TRUE(A != nullptr && B != nullptr);
        EXPECT_EQ(A->Index + B->Index, 3U);
        EXPECT_NE(A->Index, B->Index);
        EXPECT_EQ(G->getNodeCount(), 2U);
        Check(*G);
      });
}

// Expects that a graph with two nodes has one chunk of 4096 entries.
template <typename GraphT> void expectOneChunk(GraphT &G) {
#if WASMEDGE_TEST_HAS_ALLOC_FAIL
  // Entry 0 names no node, so the first chunk has room for 4095 nodes.
  for (uint32_t I = 3; I < 4096; ++I) {
    ASSERT_NE(makeNode(G), nullptr);
  }
  // The next node needs a growth, and its allocation fails.
  AllocFail::Allowed = 0;
  const auto Res = G.createNode(nullptr);
  AllocFail::Allowed = -1;
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::AllocationFailed);
#else
  static_cast<void>(G);
#endif
}

TEST(GCModuleNodeTest, CreationsRaceGrowth) {
  // Test two creations while the table needs a growth. Each one gets a node of
  // its own, also if both threads made a chunk. Best-effort race.
  //
  //   1.  A table with room for one chunk drops the other one.
  //   2.  A table with room for two chunks also adds only one.

  // 1. A table with room for one chunk drops the other one.
  raceGrowth<Graph>(5000, [](Graph &) {});

  // 2. A table with room for two chunks also adds only one.
  using TwoChunks = GC::ModuleGraph<2, GC::NodeId<13, 2>>;
  raceGrowth<TwoChunks>(500, expectOneChunk<TwoChunks>);
}

TEST(GCModuleNodeTest, LastImportersRace) {
  // Test two importers of one pending provider that end on two threads. Exactly
  // one of them ends the provider. Best-effort race.
  WideGraph G;
  WideGraph::Node *First = nullptr;
  WideGraph::Node *Second = nullptr;
  std::atomic<uint32_t> Ended{0};
  const auto End = [&](WideGraph::Node &Importer) {
    EXPECT_TRUE(G.releaseOwner(Importer));
    Ended += static_cast<uint32_t>(endNode(G, Importer).size());
  };
  runRace(
      20000,
      [&]() {
        Ended.store(0);
        First = makeNode(G);
        Second = makeNode(G);
        auto *Provider = makeNode(G);
        ASSERT_TRUE(First != nullptr && Second != nullptr &&
                    Provider != nullptr);
        link(G, *First, {Provider});
        link(G, *Second, {Provider});
        EXPECT_FALSE(G.releaseOwner(*Provider));
        EXPECT_EQ(G.getPendingCount(), 1U);
      },
      [&]() { End(*First); }, [&]() { End(*Second); },
      [&]() {
        EXPECT_EQ(Ended.load(), 3U);
        EXPECT_EQ(G.getPendingCount(), 0U);
        EXPECT_EQ(G.getNodeCount(), 0U);
      });
}

} // namespace
