// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/gc/GCHostRootsTest.cpp - Root registry tests --------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains tests for the roots that no thread owns: the root
/// reservations and the exception instances. Each test has its own collector on
/// its own heap.
///
//===----------------------------------------------------------------------===//

#include "gchelpers.h"

#include "common/types.h"
#include "gc/allocator.h"
#include "gc/controller.h"
#include "gc/phase.h"
#include "runtime/instance/exception.h"
#include "runtime/instance/tag.h"
#include "runtime/refheap.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace WasmEdge;
using namespace WasmEdge::GCTest;
using GC::RootKind;
using GC::RootReservation;
using Runtime::Instance::ExceptionInstance;

const ValType kAnyRef(TypeCode::RefNull, TypeCode::AnyRef);
constexpr RootKind kKinds[] = {RootKind::Host, RootKind::Scoped,
                               RootKind::Operation, RootKind::AsyncResult};

/// A reservation that holds `Refs`, not committed.
RootReservation reserveRoots(Env &E, RootKind Kind, const void *Producer,
                             const std::vector<RefVariant> &Refs) {
  auto Res = RootReservation::make(E.alloc(), Kind, Producer,
                                   static_cast<uint32_t>(Refs.size()));
  EXPECT_TRUE(Res);
  for (uint32_t I = 0; I < Refs.size(); ++I) {
    Res->set(I, Refs[I]);
  }
  return std::move(*Res);
}

/// End the roots of a committed reservation.
void endRoots(Env &E, RootKind Kind, const void *Producer,
              std::optional<RootReservation> &Res) {
  if (Kind == RootKind::Host) {
    E.alloc().releaseAllRefs(Producer);
  }
  Res.reset();
}

/// A new exception with the payload `Vals`, which are of the types of `Tag`.
Runtime::UniqueHeapPtr<ExceptionInstance>
makeException(Env &E, Runtime::Instance::TagInstance &Tag,
              std::vector<ValVariant> Vals) {
  auto Exn =
      E.Heap->makeUnique<ExceptionInstance>(E.alloc(), &Tag, std::move(Vals));
  EXPECT_TRUE(Exn);
  return std::move(*Exn);
}

/// Run one cycle that has an object to trace, and `F` while it traces.
template <typename Fn> void collectWhileTracing(Env &E, Fn &&F) {
  const int Producer = 0;
  auto Traced = reserveRoots(E, RootKind::Scoped, &Producer, {newNode(E, 0)});
  Traced.commit();
  bool Called = false;
  GC::Allocator::Hooks H;
  H.TracerPause = [&] {
    if (!std::exchange(Called, true)) {
      F();
    }
  };
  E.alloc().setHooks(std::move(H));
  EXPECT_TRUE(E.Ctrl->collect());
  E.alloc().setHooks({});
  EXPECT_TRUE(Called);
}

TEST(GCHostRootsTest, ReservationKeepsReferences) {
  // Test the committed roots of each kind. They belong to the producer, and
  // end with the release of a host root, or else with the reservation.
  GC_TEST_ENV(E);
  const int Producer = 0, Other = 0;
  for (const auto Kind : kKinds) {
    SCOPED_TRACE(static_cast<int>(Kind));
    const auto Ref = newNode(E, 1);
    std::optional Res(reserveRoots(E, Kind, &Producer, {Ref, {}, Ref}));
    Res->commit();
    std::optional Moved(std::move(*Res));
    Res.reset();
    EXPECT_EQ(E.alloc().getRootCount(Kind, &Producer), 2U);
    EXPECT_EQ(E.alloc().getRootCount(Kind, &Other), 0U);
    E.alloc().releaseAllRefs(&Other);
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_TRUE(E.isLive(Ref));

    endRoots(E, Kind, &Producer, Moved);
    EXPECT_EQ(E.alloc().getRootCount(Kind, &Producer), 0U);
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_FALSE(E.isLive(Ref));
  }
}

TEST(GCHostRootsTest, ReleaseEndsOneRoot) {
  // Test the release by value. It ends one root of the producer, and none if
  // the producer has no root with this reference.
  GC_TEST_ENV(E);
  const int Producer = 0, Other = 0;
  const auto First = newNode(E, 1), Second = newNode(E, 2);
  reserveRoots(E, RootKind::Host, &Producer, {First, Second}).commit();
  reserveRoots(E, RootKind::Host, &Producer, {First}).commit();
  EXPECT_FALSE(E.alloc().releaseRef(&Other, First));
  EXPECT_FALSE(E.alloc().releaseRef(&Producer, {}));
  EXPECT_TRUE(E.alloc().releaseRef(&Producer, First));
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_TRUE(E.isLive(First));
  EXPECT_TRUE(E.alloc().releaseRef(&Producer, First));
  EXPECT_FALSE(E.alloc().releaseRef(&Producer, First));
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_FALSE(E.isLive(First));
  EXPECT_TRUE(E.isLive(Second));
  EXPECT_FALSE(E.alloc().releaseRef(&Producer, First));
  EXPECT_TRUE(E.alloc().releaseRef(&Producer, Second));
  EXPECT_EQ(E.alloc().getRootCount(RootKind::Host, &Producer), 0U);
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_FALSE(E.isLive(Second));
}

TEST(GCHostRootsTest, StaleReleaseKeepsRoot) {
  // Test the release of a freed object whose slot has another object with a
  // root of the same producer.
  GC_TEST_ENV(E);
  const int Producer = 0;
  const auto X = newNode(E, 1);
  reserveRoots(E, RootKind::Host, &Producer, {X}).commit();
  EXPECT_TRUE(E.alloc().releaseRef(&Producer, X));
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_FALSE(E.isLive(X));
  const auto Y = newNode(E, 2);
  ASSERT_EQ(getSlot(Y), getSlot(X));
  reserveRoots(E, RootKind::Host, &Producer, {Y}).commit();
  EXPECT_FALSE(E.alloc().releaseRef(&Producer, X));
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_TRUE(E.isLive(Y));
  EXPECT_TRUE(E.alloc().releaseRef(&Producer, Y));
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_FALSE(E.isLive(Y));
}

TEST(GCHostRootsTest, UncommittedReservationIsInvisible) {
  // Test that the records of a reservation are no roots before the commit, also
  // if the reservation is dropped, and that a release does not see them.
  GC_TEST_ENV(E);
  const int Producer = 0;
  for (const auto Kind : kKinds) {
    SCOPED_TRACE(static_cast<int>(Kind));
    const auto Ref = newNode(E, 1);
    {
      const auto Dropped = reserveRoots(E, Kind, &Producer, {Ref});
      EXPECT_EQ(E.alloc().getRootCount(Kind, &Producer), 0U);
      EXPECT_FALSE(E.alloc().releaseRef(&Producer, Ref));
      EXPECT_TRUE(E.Ctrl->collect());
      EXPECT_FALSE(E.isLive(Ref));
    }
    EXPECT_EQ(E.alloc().getRootCount(Kind, &Producer), 0U);

    const auto Kept = newNode(E, 2);
    std::optional Res(reserveRoots(E, Kind, &Producer, {Kept}));
    E.alloc().releaseAllRefs(&Producer);
    Res->commit();
    EXPECT_EQ(E.alloc().getRootCount(Kind, &Producer), 1U);
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_TRUE(E.isLive(Kept));
    endRoots(E, Kind, &Producer, Res);
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_FALSE(E.isLive(Kept));
  }
}

TEST(GCHostRootsTest, CommittedRangeTakesRoots) {
  // Test the records of a committed range that its owner writes later. A cycle
  // that marks keeps the new and the old reference of a record.
  GC_TEST_ENV(E);
  const int Producer = 0;
  for (const auto Kind : kKinds) {
    if (Kind == RootKind::Host) {
      continue;
    }
    SCOPED_TRACE(static_cast<int>(Kind));
    std::optional Res(reserveRoots(E, Kind, &Producer, {{}, {}}));
    Res->commit();
    const auto Count = [&] { return E.alloc().getRootCount(Kind, &Producer); };
    EXPECT_EQ(Count(), 0U);
    const auto Old = newNode(E, 1), Kept = newNode(E, 2);
    Res->set(0, Old);
    Res->set(1, Kept);
    EXPECT_EQ(Count(), 2U);
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_TRUE(E.isLive(Old));
    EXPECT_TRUE(E.isLive(Kept));

    const auto New = newNode(E, 3);
    collectWhileTracing(E, [&] { Res->set(0, New); });
    EXPECT_EQ(Count(), 2U);
    EXPECT_TRUE(E.isLive(Old));
    EXPECT_TRUE(E.isLive(New));
    Res->set(1, {});
    EXPECT_EQ(Count(), 1U);
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_FALSE(E.isLive(Old));
    EXPECT_FALSE(E.isLive(Kept));
    EXPECT_TRUE(E.isLive(New));
    Res.reset();
    EXPECT_EQ(Count(), 0U);
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_FALSE(E.isLive(New));
  }
}

TEST(GCHostRootsTest, RootInsertDuringMarkingShades) {
  // Test an insert and a removal while a cycle marks. Each one keeps the object
  // until the end of the cycle.
  GC_TEST_ENV(E);
  const int Producer = 0;
  for (const auto Kind : kKinds) {
    SCOPED_TRACE(static_cast<int>(Kind));
    const auto Inserted = newNode(E, 1), Removed = newNode(E, 2),
               Dead = newNode(E, 3);
    std::optional New(reserveRoots(E, Kind, &Producer, {Inserted}));
    std::optional Old(reserveRoots(E, Kind, &Producer, {Removed}));
    Old->commit();
    collectWhileTracing(E, [&] {
      endRoots(E, Kind, &Producer, Old);
      New->commit();
    });
    EXPECT_TRUE(E.isLive(Inserted));
    EXPECT_TRUE(E.isLive(Removed));
    EXPECT_FALSE(E.isLive(Dead));
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_TRUE(E.isLive(Inserted));
    EXPECT_FALSE(E.isLive(Removed));
    endRoots(E, Kind, &Producer, New);
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_FALSE(E.isLive(Inserted));
  }
}

TEST(GCHostRootsTest, RemovalBeforeScanShades) {
  // Test a removal between the start of the marking and the scan of the
  // registry: the roots of each kind, a release by value, and an exception.
  // Best-effort race: the scan of a long stack makes the time between them
  // longer.
  GC_TEST_ENV(E);
  const int Producer = 0;
  const AST::SubType Func(AST::FunctionType({kAnyRef}, {}));
  Runtime::Instance::TagInstance Tag(AST::TagType(0, &Func), &Func);
  std::vector<ValVariant> Stack(size_t(1) << 16, makeCleanVal(RefVariant()));
  const auto R = E.Ctrl->registerStack(Stack);
  const auto Test = [&](auto &&Remove) {
    std::atomic<bool> Ready{false}, Done{false};
    std::thread Remover([&] {
      Ready.store(true);
      waitFor([&] {
        return Done.load() ||
               E.alloc().getPhase().Current == GC::Phase::Marking;
      });
      Remove();
    });
    waitFor([&] { return Ready.load(); });
    EXPECT_TRUE(E.Ctrl->collect());
    Done.store(true);
    Remover.join();
  };
  for (const auto Kind : kKinds) {
    SCOPED_TRACE(static_cast<int>(Kind));
    const auto Ref = newNode(E, 1);
    std::optional Res(reserveRoots(E, Kind, &Producer, {Ref}));
    Res->commit();
    Test([&] { endRoots(E, Kind, &Producer, Res); });
    EXPECT_TRUE(E.isLive(Ref));
  }
  const auto Released = newNode(E, 1);
  reserveRoots(E, RootKind::Host, &Producer, {Released}).commit();
  Test([&] { EXPECT_TRUE(E.alloc().releaseRef(&Producer, Released)); });
  EXPECT_TRUE(E.isLive(Released));

  const auto Thrown = newNode(E, 1);
  auto Exn = makeException(E, Tag, {Thrown});
  Test([&] { Exn.reset(); });
  EXPECT_TRUE(E.isLive(Thrown));
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
}

TEST(GCHostRootsTest, HandoffRacesCycles) {
  // Test a reference that moves from kind to kind while cycles run. The next
  // root exists before the last one ends. Best-effort race.
  GC_TEST_ENV(E);
  const int Producer = 0;
  const auto Leaf = newNode(E, 1);
  const auto Ref = newNode(E, 2, Leaf);
  std::optional Res(reserveRoots(E, kKinds[0], &Producer, {Ref}));
  Res->commit();
  std::atomic<bool> Stop{false};
  std::atomic<int> Moves{0};
  std::thread Mover([&] {
    for (size_t I = 0; !Stop.load(); ++I) {
      std::optional Next(
          reserveRoots(E, kKinds[(I + 1) % 4], &Producer, {Ref}));
      Next->commit();
      endRoots(E, kKinds[I % 4], &Producer, Res);
      Res.emplace(std::move(*Next));
      ++Moves;
    }
    Res.reset();
    E.alloc().releaseAllRefs(&Producer);
  });
  while (Moves.load() < 2000) {
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_TRUE(E.isLive(Ref));
    EXPECT_TRUE(E.isLive(Leaf));
  }
  Stop.store(true);
  Mover.join();
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
}

TEST(GCHostRootsTest, ExceptionPayloadIsRoot) {
  // Test the payload of an exception. A value of a reference type is a root as
  // long as the exception exists.
  GC_TEST_ENV(E);
  const AST::SubType Func(
      AST::FunctionType({ValType(TypeCode::I64), kAnyRef}, {}));
  Runtime::Instance::TagInstance Tag(AST::TagType(0, &Func), &Func);
  // Outside a cycle.
  const auto Number = newNode(E, 1), Ref = newNode(E, 2);
  auto Exn = makeException(E, Tag, {Number.getOffset(), Ref});
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_FALSE(E.isLive(Number));
  EXPECT_TRUE(E.isLive(Ref));

  // While a cycle marks.
  const auto Late = newNode(E, 3);
  std::optional<decltype(Exn)> LateExn;
  collectWhileTracing(E, [&] {
    LateExn.emplace(makeException(E, Tag, {UINT64_C(0), Late}));
    Exn.reset();
  });
  EXPECT_TRUE(E.isLive(Late));
  EXPECT_TRUE(E.isLive(Ref));
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_TRUE(E.isLive(Late));
  EXPECT_FALSE(E.isLive(Ref));
  LateExn.reset();
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_FALSE(E.isLive(Late));
}

} // namespace
