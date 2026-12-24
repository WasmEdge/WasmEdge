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
/// reservations, the exception instances, and the results of a host function.
/// Each test that needs a cycle has its own collector on its own heap.
///
//===----------------------------------------------------------------------===//

#include "../common/allocfail.h"
#include "gchelpers.h"
#include "gcmodule.h"

#include "common/configure.h"
#include "common/types.h"
#include "executor/executor.h"
#include "gc/allocator.h"
#include "gc/controller.h"
#include "gc/phase.h"
#include "runtime/callingframe.h"
#include "runtime/hostfunc.h"
#include "runtime/instance/exception.h"
#include "runtime/instance/global.h"
#include "runtime/instance/module.h"
#include "runtime/instance/table.h"
#include "runtime/instance/tag.h"
#include "runtime/refheap.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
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
  RefVariant Stale;
  *Runtime::RefSlot::word(Stale) = Runtime::RefHeap::makeWord(
      getSlot(First), Runtime::RefHeap::getGeneration(First.getOffset()) + 1);
  EXPECT_FALSE(E.alloc().releaseRef(&Producer, Stale));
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

TEST(GCHostRootsTest, ManyRootsKeepTheirProducer) {
  // Test more roots than the index has room for at first. Each single release
  // ends one root of its producer, and each producer keeps the other roots.
  GC_TEST_ENV(E);
  constexpr uint32_t kRefs = 500;
  const int Producers[3] = {};
  std::vector<RefVariant> Refs;
  for (uint32_t I = 0; I < kRefs; ++I) {
    Refs.push_back(newNode(E, I));
    for (const int &Producer : Producers) {
      reserveRoots(E, RootKind::Host, &Producer, {Refs.back()}).commit();
    }
  }
  for (uint32_t I = 0; I < kRefs; ++I) {
    EXPECT_TRUE(E.alloc().releaseRef(&Producers[0], Refs[I]));
    EXPECT_FALSE(E.alloc().releaseRef(&Producers[0], Refs[I]));
    if (I % 2 == 0) {
      EXPECT_TRUE(E.alloc().releaseRef(&Producers[1], Refs[I]));
    }
  }
  E.alloc().releaseAllRefs(&Producers[2]);
  EXPECT_EQ(E.alloc().getRootCount(RootKind::Host, &Producers[0]), 0U);
  EXPECT_EQ(E.alloc().getRootCount(RootKind::Host, &Producers[1]), kRefs / 2);
  EXPECT_EQ(E.alloc().getRootCount(RootKind::Host, &Producers[2]), 0U);
  EXPECT_TRUE(E.Ctrl->collect());
  for (uint32_t I = 0; I < kRefs; ++I) {
    EXPECT_EQ(E.isLive(Refs[I]), I % 2 != 0);
  }
  E.alloc().releaseAllRefs(&Producers[1]);
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_FALSE(E.isLive(Refs[1]));
}

TEST(GCHostRootsTest, FailedReservationLeavesNothing) {
  // Test a reservation of host roots that fails at each of its allocations,
  // also at those that make the index larger. The committed roots stay.
#if WASMEDGE_TEST_HAS_ALLOC_FAIL
  GC_TEST_ENV(E);
  constexpr uint32_t kCount = 100;
  const int Producer = 0;
  const auto Ref = newNode(E, 1);
  reserveRoots(E, RootKind::Host, &Producer, {Ref}).commit();
  uint32_t Failures = 0;
  for (bool Done = false; !Done; Failures += Done ? 0 : 1) {
    AllocFail::Allowed = Failures;
    auto Res =
        RootReservation::make(E.alloc(), RootKind::Host, &Producer, kCount);
    AllocFail::Allowed = -1;
    Done = Res.has_value();
    if (!Done) {
      EXPECT_EQ(Res.error(), ErrCode::Value::AllocationFailed);
    }
    EXPECT_EQ(E.alloc().getRootCount(RootKind::Host, &Producer), 1U);
  }
  // The block, its records, its roots, and the two arrays of the index.
  EXPECT_EQ(Failures, kCount + 4U);
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_TRUE(E.isLive(Ref));
  EXPECT_TRUE(E.alloc().releaseRef(&Producer, Ref));
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_FALSE(E.isLive(Ref));
#else
  GTEST_SKIP() << "the sanitizer replaces operator new";
#endif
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

TEST(GCHostRootsTest, ReleaseInCallbackIsDeferred) {
  // Test the release of host roots in a host callback. The root leaves its
  // producer at once, and the object stays alive until the callback ends.
  //
  //   1.  A release by value, in a nested callback too.
  //   2.  A release of all roots of a producer that ends in a nested callback.
  //   3.  Two callbacks at the same depth on two threads.
  GC_TEST_ENV(E);
  const int Producer = 0, Other = 0;
  std::vector<ValVariant> Stack;
  GC::Registration Reg(*E.Ctrl, Stack, nullptr);
  const auto Retain = [&E](const void *Owner, uint32_t Value) {
    const auto Ref = newNode(E, Value);
    reserveRoots(E, RootKind::Host, Owner, {Ref}).commit();
    return Ref;
  };
  const auto Count = [&E](const void *Owner) {
    return E.alloc().getRootCount(RootKind::Host, Owner);
  };

  // 1.
  {
    const auto Kept = newNode(E, 0), Outer = newNode(E, 1);
    reserveRoots(E, RootKind::Host, &Producer, {Kept, Outer, Outer}).commit();
    RefVariant Inner;
    {
      const GC::CallbackScope Callback(Reg);
      EXPECT_TRUE(E.alloc().releaseRef(&Producer, Outer));
      EXPECT_EQ(Count(&Producer), 2U);
      EXPECT_TRUE(E.alloc().releaseRef(&Producer, Outer));
      EXPECT_FALSE(E.alloc().releaseRef(&Producer, Outer));
      EXPECT_EQ(Count(&Producer), 1U);
      {
        const GC::CallbackScope Nested(Reg);
        Inner = Retain(&Producer, 2);
        EXPECT_TRUE(E.alloc().releaseRef(&Producer, Inner));
        EXPECT_TRUE(E.Ctrl->collect());
        EXPECT_TRUE(E.isLive(Inner));
      }
      EXPECT_TRUE(E.Ctrl->collect());
      EXPECT_FALSE(E.isLive(Inner));
      EXPECT_TRUE(E.isLive(Outer));
    }
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_FALSE(E.isLive(Outer));
    EXPECT_TRUE(E.isLive(Kept));
    EXPECT_TRUE(E.alloc().releaseRef(&Producer, Kept));
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_FALSE(E.isLive(Kept));
  }

  // 2.
  {
    const auto Outer = newNode(E, 1), Inner = newNode(E, 2);
    reserveRoots(E, RootKind::Host, &Producer, {Outer, Inner}).commit();
    const auto Foreign = Retain(&Other, 3);
    {
      const GC::CallbackScope Callback(Reg);
      EXPECT_TRUE(E.alloc().releaseRef(&Producer, Outer));
      {
        const GC::CallbackScope Nested(Reg);
        E.alloc().releaseAllRefs(&Producer);
        EXPECT_EQ(Count(&Producer), 0U);
        EXPECT_TRUE(E.Ctrl->collect());
        EXPECT_TRUE(E.isLive(Inner));
      }
      // A release on a thread without a callback skips the released root.
      std::thread([&] { E.alloc().releaseAllRefs(&Producer); }).join();
      EXPECT_TRUE(E.Ctrl->collect());
      EXPECT_FALSE(E.isLive(Inner));
      EXPECT_TRUE(E.isLive(Outer));
    }
    EXPECT_EQ(Count(&Other), 1U);
    E.alloc().releaseAllRefs(&Other);
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_FALSE(E.isLive(Outer));
    EXPECT_FALSE(E.isLive(Foreign));
  }

  // 3.
  {
    const auto Mine = newNode(E, 1), Theirs = newNode(E, 2);
    reserveRoots(E, RootKind::Host, &Producer, {Mine, Theirs}).commit();
    {
      const GC::CallbackScope Callback(Reg);
      EXPECT_TRUE(E.alloc().releaseRef(&Producer, Mine));
      std::thread([&] {
        std::vector<ValVariant> OtherStack;
        GC::Registration OtherReg(*E.Ctrl, OtherStack, nullptr);
        const GC::CallbackScope OtherCallback(OtherReg);
        EXPECT_TRUE(E.alloc().releaseRef(&Producer, Theirs));
      }).join();
      EXPECT_TRUE(E.Ctrl->collect());
      EXPECT_TRUE(E.isLive(Mine));
      EXPECT_FALSE(E.isLive(Theirs));
    }
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_FALSE(E.isLive(Mine));
  }
  EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
}

/// Host function that runs `Body` and returns a number and references.
class ResultFunc : public Runtime::HostFunctionBase {
public:
  using BodyType = std::function<Expect<void>(const Runtime::CallingFrame &,
                                              Span<ValVariant>)>;
  explicit ResultFunc(BodyType F) : HostFunctionBase(0), Body(std::move(F)) {
    DefType.getCompositeType().getFuncType().getReturnTypes() = {
        kAnyRef, ValType(TypeCode::I32), kAnyRef, kAnyRef};
  }
  Expect<void> run(const Runtime::CallingFrame &Frame, Span<const ValVariant>,
                   Span<ValVariant> Rets) override {
    return Body(Frame, Rets);
  }

private:
  BodyType Body;
};

/// Number of the operation roots of `Exec` in the collector of the process.
size_t countResultRoots(const Executor::Executor &Exec) {
  return Runtime::RefHeap::getGlobal()
      ->getController()
      ->getAllocator()
      .getRootCount(RootKind::Operation, &Exec);
}

TEST(GCHostRootsTest, HostResultRootsWin) {
  // Test a host function that writes results early. The caller receives these
  // references, a null one too, and not the entries of the result span. The
  // other results come from the span.
  const auto A = RefVariant::makeI31(1), B = RefVariant::makeI31(2);
  Executor::Executor Exec{Configure()};
  Runtime::Instance::ModuleInstance Host("host");
  Host.addHostFunc(
      "f", std::make_unique<ResultFunc>(
               [&](const Runtime::CallingFrame &Frame, Span<ValVariant> Rets) {
                 EXPECT_EQ(countResultRoots(Exec), 0U);
                 EXPECT_TRUE(Frame.writeResultRoot(0, B));
                 EXPECT_TRUE(Frame.writeResultRoot(0, A));
                 EXPECT_TRUE(Frame.writeResultRoot(3, {}));
                 EXPECT_EQ(countResultRoots(Exec), 1U);
                 EXPECT_FALSE(Frame.writeResultRoot(1, A));
                 EXPECT_FALSE(Frame.writeResultRoot(4, A));
                 Rets[0] = B;
                 Rets[1] = UINT32_C(7);
                 Rets[2] = B;
                 Rets[3] = B;
                 return Expect<void>{};
               }));
  size_t Published = 0;
  Exec.registerPostHostFunction(
      nullptr, [&](void *) { Published = countResultRoots(Exec); });
  const auto Res = Exec.invoke(Host.findFuncExports("f"), {}, {});
  ASSERT_TRUE(Res);
  ASSERT_EQ(Res->size(), 4U);
  EXPECT_TRUE((*Res)[0].first.get<RefVariant>().isSameRef(A));
  EXPECT_EQ((*Res)[1].first.get<uint32_t>(), 7U);
  EXPECT_TRUE((*Res)[2].first.get<RefVariant>().isSameRef(B));
  EXPECT_TRUE((*Res)[3].first.get<RefVariant>().isNull());
  EXPECT_EQ(Published, 2U);
  EXPECT_EQ(countResultRoots(Exec), 0U);

  const Runtime::CallingFrame Frame(&Exec, &Host);
  EXPECT_FALSE(Frame.writeResultRoot(0, A));
}

TEST(GCHostRootsTest, HostErrorDropsResultRoots) {
  // Test a host function that fails after it wrote a result early. No root is
  // left, the results of the span are not published, and the post-host hook
  // runs.
  Executor::Executor Exec{Configure()};
  Runtime::Instance::ModuleInstance Host("host");
  size_t During = 0, Published = 0;
  Host.addHostFunc(
      "f",
      std::make_unique<ResultFunc>([&](const Runtime::CallingFrame &Frame,
                                       Span<ValVariant> Rets) -> Expect<void> {
        EXPECT_TRUE(Frame.writeResultRoot(0, RefVariant::makeI31(1)));
        During = countResultRoots(Exec);
        Rets[2] = RefVariant::makeI31(2);
        return Unexpect(ErrCode::Value::HostFuncError);
      }));
  Exec.registerPostHostFunction(
      nullptr, [&](void *) { Published = countResultRoots(Exec); });
  const auto Res = Exec.invoke(Host.findFuncExports("f"), {}, {});
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::HostFuncError);
  EXPECT_EQ(During, 1U);
  EXPECT_EQ(Published, 1U);
  EXPECT_EQ(countResultRoots(Exec), 0U);
}

/// Host function that returns the given externref.
class ExternFunc : public Runtime::HostFunctionBase {
public:
  explicit ExternFunc(RefVariant R) : HostFunctionBase(0), Ref(R) {
    DefType.getCompositeType().getFuncType().getReturnTypes() = {
        ValType(TypeCode::ExternRef)};
  }
  Expect<void> run(const Runtime::CallingFrame &, Span<const ValVariant>,
                   Span<ValVariant> Rets) override {
    Rets[0] = Ref;
    return {};
  }

private:
  RefVariant Ref;
};

TEST(GCHostRootsTest, ExecutorRetainsObjects) {
  // Test the host roots of an executor in the collector of the process. A
  // struct gets one for each returned result and each retained read, also
  // behind an externref, and other references get none. The end of the executor
  // ends the others.
  auto &Alloc = Runtime::RefHeap::getGlobal()->getController()->getAllocator();
  auto Slot = Alloc.reserve(Runtime::HeapKind::Struct, getNodeType(), 0,
                            2 * sizeof(uint64_t));
  ASSERT_TRUE(Slot);
  const auto Struct = Alloc.publish(std::move(*Slot));
  int Object = 0;
  const auto Box = RefVariant::makeExtern(&Object);
  auto Exec = std::make_unique<Executor::Executor>(Configure());
  const void *const Key = Exec.get();
  const auto Count = [&] { return Alloc.getRootCount(RootKind::Host, Key); };
  Runtime::Instance::ModuleInstance Host("host");
  Host.addHostFunc("struct", std::make_unique<ExternFunc>(Struct));
  Host.addHostFunc("box", std::make_unique<ExternFunc>(Box));
  Host.addHostFunc("i31", std::make_unique<ExternFunc>(RefVariant::makeI31(1)));

  EXPECT_TRUE(Exec->invoke(Host.findFuncExports("box"), {}, {}));
  EXPECT_TRUE(Exec->invoke(Host.findFuncExports("i31"), {}, {}));
  EXPECT_EQ(Count(), 0U);
  const auto Res = Exec->invoke(Host.findFuncExports("struct"), {}, {});
  ASSERT_TRUE(Res);
  EXPECT_TRUE((*Res)[0].first.get<RefVariant>().isSameRef(Struct));
  EXPECT_EQ(Count(), 1U);
  const auto None =
      Exec->invoke(Host.findFuncExports("struct"), {}, {}, nullptr, nullptr, 0);
  ASSERT_TRUE(None);
  EXPECT_TRUE(None->empty());
  EXPECT_EQ(Count(), 1U);

  Runtime::Instance::GlobalInstance Global(
      AST::GlobalType(kAnyRef, ValMut::Var), Struct);
  Runtime::Instance::TableInstance Table(AST::TableType(TypeCode::AnyRef, 2));
  ASSERT_TRUE(Table.setRefAddr(0, Struct));
  ASSERT_TRUE(Table.setRefAddr(1, RefVariant::makeI31(1)));
  EXPECT_TRUE(Exec->getValueRetained(Global));
  EXPECT_EQ(Count(), 2U);
  EXPECT_TRUE(Exec->getRefRetained(Table, 0));
  EXPECT_EQ(Count(), 3U);
  EXPECT_TRUE(Exec->getRefRetained(Table, 1));
  EXPECT_FALSE(Exec->getRefRetained(Table, 2));
  EXPECT_EQ(Count(), 3U);
  const RefVariant Refs[] = {Struct, Box, {}, Struct};
  EXPECT_TRUE(Exec->retainRefs(Refs));
  EXPECT_EQ(Count(), 5U);
  EXPECT_EQ(Exec->releaseRefs(Refs), 2U);
  EXPECT_EQ(Count(), 3U);
  Exec.reset();
  EXPECT_EQ(Count(), 0U);
}

// (module
//   (type $Node (struct (field (mut i32)) (field (mut anyref))))
//   (import "host" "make" (func $make (result anyref)))
//   (import "host" "collect" (func $collect))
//   (import "host" "call" (func $call (result anyref)))
//   (import "host" "release" (func $release))
//   (global $g (export "g") (mut anyref) (ref.null any))
//   (func (export "reuse") (result i32)
//     (call $make) (drop) (i32.const 7) (call $collect))
//   (func (export "kept") (result i32)
//     (call $make) (call $collect) (ref.is_null))
//   (func (export "node") (param i32) (result anyref)
//     (struct.new $Node (local.get 0) (ref.null any)))
//   (func (export "nodes") (result anyref anyref anyref)
//     (struct.new $Node (i32.const 1) (ref.null any))
//     (struct.new $Node (i32.const 2) (ref.null any))
//     (struct.new $Node (i32.const 3) (ref.null any)))
//   (func (export "swap") (param i32)
//     (global.set $g (struct.new $Node (local.get 0) (ref.null any))))
//   (func (export "result") (result i32)
//     (call $call) (call $release)
//     (struct.get $Node 0 (ref.cast (ref $Node))))
//   (func (export "late") (result anyref) (call $call))
//   (func (export "collect") (call $collect)))
const std::array<Byte, 280> HostRootsWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x21, 0x07, 0x5f,
    0x02, 0x7f, 0x01, 0x6e, 0x01, 0x60, 0x00, 0x01, 0x6e, 0x60, 0x00, 0x00,
    0x60, 0x00, 0x01, 0x7f, 0x60, 0x01, 0x7f, 0x01, 0x6e, 0x60, 0x00, 0x03,
    0x6e, 0x6e, 0x6e, 0x60, 0x01, 0x7f, 0x00, 0x02, 0x37, 0x04, 0x04, 0x68,
    0x6f, 0x73, 0x74, 0x04, 0x6d, 0x61, 0x6b, 0x65, 0x00, 0x01, 0x04, 0x68,
    0x6f, 0x73, 0x74, 0x07, 0x63, 0x6f, 0x6c, 0x6c, 0x65, 0x63, 0x74, 0x00,
    0x02, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x04, 0x63, 0x61, 0x6c, 0x6c, 0x00,
    0x01, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x07, 0x72, 0x65, 0x6c, 0x65, 0x61,
    0x73, 0x65, 0x00, 0x02, 0x03, 0x09, 0x08, 0x03, 0x03, 0x04, 0x05, 0x06,
    0x03, 0x01, 0x02, 0x06, 0x06, 0x01, 0x6e, 0x01, 0xd0, 0x6e, 0x0b, 0x07,
    0x44, 0x09, 0x01, 0x67, 0x03, 0x00, 0x05, 0x72, 0x65, 0x75, 0x73, 0x65,
    0x00, 0x04, 0x04, 0x6b, 0x65, 0x70, 0x74, 0x00, 0x05, 0x04, 0x6e, 0x6f,
    0x64, 0x65, 0x00, 0x06, 0x05, 0x6e, 0x6f, 0x64, 0x65, 0x73, 0x00, 0x07,
    0x04, 0x73, 0x77, 0x61, 0x70, 0x00, 0x08, 0x06, 0x72, 0x65, 0x73, 0x75,
    0x6c, 0x74, 0x00, 0x09, 0x04, 0x6c, 0x61, 0x74, 0x65, 0x00, 0x0a, 0x07,
    0x63, 0x6f, 0x6c, 0x6c, 0x65, 0x63, 0x74, 0x00, 0x0b, 0x0a, 0x59, 0x08,
    0x09, 0x00, 0x10, 0x00, 0x1a, 0x41, 0x07, 0x10, 0x01, 0x0b, 0x07, 0x00,
    0x10, 0x00, 0x10, 0x01, 0xd1, 0x0b, 0x09, 0x00, 0x20, 0x00, 0xd0, 0x6e,
    0xfb, 0x00, 0x00, 0x0b, 0x17, 0x00, 0x41, 0x01, 0xd0, 0x6e, 0xfb, 0x00,
    0x00, 0x41, 0x02, 0xd0, 0x6e, 0xfb, 0x00, 0x00, 0x41, 0x03, 0xd0, 0x6e,
    0xfb, 0x00, 0x00, 0x0b, 0x0b, 0x00, 0x20, 0x00, 0xd0, 0x6e, 0xfb, 0x00,
    0x00, 0x24, 0x00, 0x0b, 0x0d, 0x00, 0x10, 0x02, 0x10, 0x03, 0xfb, 0x16,
    0x00, 0xfb, 0x02, 0x00, 0x00, 0x0b, 0x04, 0x00, 0x10, 0x02, 0x0b, 0x04,
    0x00, 0x10, 0x01, 0x0b};

TEST(GCHostRootsTest, ReusedSlotFreesStruct) {
  // Test a struct whose only reference is on the value stack, across a call
  // that collects.
  //
  //   1.  The slot was popped and reused for an `i32`. The cycle frees it.
  //   2.  The slot still holds it. It survives, and the next cycle after the
  //       function returns frees it.
  forEachEngine([](Engine E) {
    ShadowRunner S(E);
    ASSERT_NE(S.R.instantiate(HostRootsWasm), nullptr);
    std::optional<bool> Kept;
    S.AfterCollect = [&] { Kept = isLiveInProcess(S.Made.getOffset()); };

    // 1.
    S.Made = newProcessNode(1);
    EXPECT_EQ(S.R.call("reuse"), 7U);
    ASSERT_TRUE(Kept.has_value());
    EXPECT_FALSE(*Kept);

    // 2.
    Kept.reset();
    S.Made = newProcessNode(2);
    EXPECT_EQ(S.R.call("kept"), 0U);
    ASSERT_TRUE(Kept.has_value());
    EXPECT_TRUE(*Kept);
    EXPECT_TRUE(getProcessController().collect());
    EXPECT_FALSE(isLiveInProcess(S.Made.getOffset()));
  });
}

TEST(GCHostRootsTest, ProposalOffHoldsStruct) {
  // Test an executor with the GC proposal off, whose table holds a struct as
  // an externref. Collections that an executor with the proposal runs keep the
  // struct until the table drops it.
  // (module
  //   (import "host" "extern" (func $extern (result externref)))
  //   (table (export "t") 1 externref)
  //   (func (export "hold") (table.set 0 (i32.const 0) (call $extern)))
  //   (func (export "free") (table.set 0 (i32.const 0) (ref.null extern))))
  const std::array<Byte, 88> ExternWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02,
      0x60, 0x00, 0x01, 0x6f, 0x60, 0x00, 0x00, 0x02, 0x0f, 0x01, 0x04,
      0x68, 0x6f, 0x73, 0x74, 0x06, 0x65, 0x78, 0x74, 0x65, 0x72, 0x6e,
      0x00, 0x00, 0x03, 0x03, 0x02, 0x01, 0x01, 0x04, 0x04, 0x01, 0x6f,
      0x00, 0x01, 0x07, 0x13, 0x03, 0x01, 0x74, 0x01, 0x00, 0x04, 0x68,
      0x6f, 0x6c, 0x64, 0x00, 0x01, 0x04, 0x66, 0x72, 0x65, 0x65, 0x00,
      0x02, 0x0a, 0x13, 0x02, 0x08, 0x00, 0x41, 0x00, 0x10, 0x00, 0x26,
      0x00, 0x0b, 0x08, 0x00, 0x41, 0x00, 0xd0, 0x6f, 0x26, 0x00, 0x0b};
  forEachEngine([&](Engine E) {
    Configure NoGC;
    NoGC.removeProposal(Proposal::GC);
    ShadowRunner Holder(E, NoGC);
    ASSERT_NE(Holder.R.instantiate(ExternWasm), nullptr);
    ShadowRunner Collector(E);
    ASSERT_NE(Collector.R.instantiate(HostRootsWasm), nullptr);
    Holder.Made = newProcessNode(5);
    ASSERT_TRUE(Holder.R.invoke("hold"));
    for (int I = 0; I < 2; ++I) {
      ASSERT_TRUE(Collector.R.invoke("collect"));
      EXPECT_TRUE(isLiveInProcess(Holder.Made.getOffset()));
    }
    ASSERT_TRUE(Holder.R.invoke("free"));
    ASSERT_TRUE(Collector.R.invoke("collect"));
    EXPECT_FALSE(isLiveInProcess(Holder.Made.getOffset()));
  });
}

TEST(GCHostRootsTest, RetainedGetterDuringMarking) {
  // Test a retained read of a table entry while a cycle marks. Another thread
  // then replaces the entry. The struct survives that cycle and the next one,
  // and is freed after its release.
  ShadowRunner S(Engine::Interpreter);
  auto &R = S.R;
  auto *Inst = R.instantiate(HostRootsWasm);
  ASSERT_NE(Inst, nullptr);
  auto *Glob = Inst->findGlobalExports("g");
  ASSERT_NE(Glob, nullptr);
  auto &Ex = R.getExecutor();
  ASSERT_TRUE(R.invoke("swap", {ValVariant(8U)}));
  RefVariant Read;
  {
    HeldCycle Held;
    Held.start();
    const auto Got = Ex.getValueRetained(*Glob);
    ASSERT_TRUE(Got);
    Read = Got->get<RefVariant>();
    std::thread([&] {
      ASSERT_TRUE(R.invoke("swap", {ValVariant(9U)}));
    }).join();
  }
  EXPECT_TRUE(isLiveInProcess(Read.getOffset()));
  EXPECT_EQ(getProcessValue(Read), 8U);
  EXPECT_TRUE(getProcessController().collect());
  EXPECT_TRUE(isLiveInProcess(Read.getOffset()));
  EXPECT_TRUE(Ex.releaseRef(Read));
  EXPECT_TRUE(getProcessController().collect());
  EXPECT_FALSE(isLiveInProcess(Read.getOffset()));
}

TEST(GCHostRootsTest, RootHandoffInHandshake) {
  // Test a thread in a NativeScope that moves a struct from one root to another
  // while a cycle takes its first handshake. The cycle lets the thread go on
  // before it stops the mutators. The struct survives, and is freed after the
  // new root ends. Best-effort race: no seam is inside the handshake.
  //
  //   1.  From a scoped root to a host root.
  //   2.  From a host root to a scoped root, by `releaseAllRefs`.
  //   3.  From a scoped root to the root of an async result.
  GC_TEST_ENV(E);
  for (int Case = 1; Case <= 3; ++Case) {
    SCOPED_TRACE(Case);
    for (int Run = 0; Run < 20; ++Run) {
      const int Producer = 0;
      const auto Node = newNode(E, 1);
      const RootKind From = Case == 2 ? RootKind::Host : RootKind::Scoped;
      const RootKind To = Case == 1   ? RootKind::Host
                          : Case == 2 ? RootKind::Scoped
                                      : RootKind::AsyncResult;
      std::optional<RootReservation> Old =
          reserveRoots(E, From, &Producer, {Node});
      Old->commit();
      std::optional<RootReservation> New;
      std::atomic<bool> Inserted{false}, Go{false};
      std::thread Mover([&] {
        std::vector<ValVariant> Stack;
        GC::Registration Reg(*E.Ctrl, Stack, nullptr);
        const GC::NativeScope Native(*E.Ctrl);
        New = reserveRoots(E, To, &Producer, {Node});
        New->commit();
        Inserted.store(true);
        waitFor([&] { return Go.load(); });
        endRoots(E, From, &Producer, Old);
      });
      waitFor([&] { return Inserted.load(); });
      GC::Allocator::Hooks H;
      H.PreCycle = [&] { Go.store(true); };
      E.alloc().setHooks(std::move(H));
      EXPECT_TRUE(E.Ctrl->collect());
      E.alloc().setHooks({});
      Mover.join();
      EXPECT_TRUE(E.isLive(Node));
      EXPECT_TRUE(E.Ctrl->collect());
      EXPECT_TRUE(E.isLive(Node));
      endRoots(E, To, &Producer, New);
      EXPECT_TRUE(E.Ctrl->collect());
      EXPECT_FALSE(E.isLive(Node));
    }
  }
  EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
}

TEST(GCHostRootsTest, ResultHeldInPostHostHook) {
  // Test a host function that returns a struct from a nested call. Its root
  // from the nested call ends, and the post-host hook waits until a cycle
  // passed its first handshake. The struct reaches the caller, and is freed
  // after the call.
  forEachEngine([](Engine E) {
    ShadowRunner S(E);
    ASSERT_NE(S.R.instantiate(HostRootsWasm), nullptr);
    auto &Ex = S.R.getExecutor();
    const uint64_t Start = getSettledBytes();
    bool Armed = false;
    S.Call = [&] {
      auto Res = S.R.invoke("node", {ValVariant(9U)});
      EXPECT_TRUE(Res);
      const auto Ref = Res ? (*Res)[0].first.get<RefVariant>() : RefVariant();
      EXPECT_TRUE(Ex.releaseRef(Ref));
      Armed = true;
      return Ref;
    };
    ASSERT_TRUE(Ex.registerPostHostFunction(&S, [&](void *) {
      if (std::exchange(Armed, false)) {
        S.Held.start();
      }
    }));
    EXPECT_EQ(S.R.call("result"), 9U);
    EXPECT_EQ(getSettledBytes(), Start);
  });
}

TEST(GCHostRootsTest, NestedCallbackRoots) {
  // Test two threads, each in a callback in a callback. Each ends the producer
  // of a host root in its inner callback: the one on this thread while a cycle
  // traces, after the cycle marked the root. Each struct stays until the inner
  // callback of its thread ends.
  GC_TEST_ENV(E);
  const int Mine = 0, Theirs = 0;
  const auto MyNode = newNode(E, 1), TheirNode = newNode(E, 2);
  reserveRoots(E, RootKind::Host, &Mine, {MyNode}).commit();
  reserveRoots(E, RootKind::Host, &Theirs, {TheirNode}).commit();
  std::atomic<int> Step{0};
  std::thread Other([&] {
    std::vector<ValVariant> Stack;
    GC::Registration Reg(*E.Ctrl, Stack, nullptr);
    {
      const GC::CallbackScope Outer(Reg);
      const GC::CallbackScope Inner(Reg);
      E.alloc().releaseAllRefs(&Theirs);
      const GC::NativeScope Native(*E.Ctrl);
      Step.store(1);
      waitFor([&] { return Step.load() == 2; });
    }
  });
  std::vector<ValVariant> Stack;
  GC::Registration Reg(*E.Ctrl, Stack, nullptr);
  {
    const GC::CallbackScope Outer(Reg);
    {
      const GC::CallbackScope Inner(Reg);
      waitFor([&] { return Step.load() == 1; });
      collectWhileTracing(E, [&] { E.alloc().releaseAllRefs(&Mine); });
      EXPECT_TRUE(E.isLive(MyNode));
      EXPECT_TRUE(E.Ctrl->collect());
      EXPECT_TRUE(E.isLive(MyNode));
      EXPECT_TRUE(E.isLive(TheirNode));
      Step.store(2);
      Other.join();
      EXPECT_TRUE(E.Ctrl->collect());
      EXPECT_TRUE(E.isLive(MyNode));
      EXPECT_FALSE(E.isLive(TheirNode));
    }
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_FALSE(E.isLive(MyNode));
  }
}

TEST(GCHostRootsTest, DeferredReleaseIsScanned) {
  // Test a host function that writes a retained struct as its result, releases
  // its root, and returns while a cycle marks. The caller reads the struct,
  // which is freed after the call.
  forEachEngine([](Engine E) {
    ShadowRunner S(E);
    ASSERT_NE(S.R.instantiate(HostRootsWasm), nullptr);
    auto &Ex = S.R.getExecutor();
    const uint64_t Start = getSettledBytes();
    S.Call = [&] {
      const auto Ref = newProcessNode(4);
      const RefVariant Refs[] = {Ref};
      EXPECT_TRUE(Ex.retainRefs(Refs));
      EXPECT_TRUE(Ex.releaseRef(Ref));
      S.Held.start();
      return Ref;
    };
    EXPECT_EQ(S.R.call("result"), 4U);
    EXPECT_EQ(getSettledBytes(), Start);
  });
}

TEST(GCHostRootsTest, ResultCopyHoldsObjects) {
  // Test the copy of three struct results by `Executor::invoke`, and retained
  // reads of a global that the guest replaces, while another thread collects
  // in a loop. Every struct is live when the host gets it. Best-effort race: no
  // seam is between the pop of the results and the commit of their roots.
  forEachEngine([](Engine E) {
    ShadowRunner S(E);
    auto &R = S.R;
    auto *Inst = R.instantiate(HostRootsWasm);
    ASSERT_NE(Inst, nullptr);
    auto *Glob = Inst->findGlobalExports("g");
    ASSERT_NE(Glob, nullptr);
    auto &Ex = R.getExecutor();
    const uint64_t Start = getSettledBytes();
    std::atomic<bool> Done{false};
    std::thread Collector([&] {
      while (!Done.load()) {
        EXPECT_TRUE(getProcessController().collect());
      }
    });
    ThreadGuard Guard(Collector, &Done);
    for (uint32_t Run = 0; Run < 200; ++Run) {
      auto Res = R.invoke("nodes");
      ASSERT_TRUE(Res);
      ASSERT_EQ(Res->size(), 3U);
      for (uint32_t I = 0; I < 3; ++I) {
        const auto Ref = (*Res)[I].first.get<RefVariant>();
        EXPECT_TRUE(isLiveInProcess(Ref.getOffset()));
        EXPECT_EQ(getProcessValue(Ref), I + 1);
        EXPECT_TRUE(Ex.releaseRef(Ref));
      }
      ASSERT_TRUE(R.invoke("swap", {ValVariant(Run)}));
      const auto Got = Ex.getValueRetained(*Glob);
      ASSERT_TRUE(Got);
      const auto Ref = Got->get<RefVariant>();
      EXPECT_TRUE(isLiveInProcess(Ref.getOffset()));
      EXPECT_EQ(getProcessValue(Ref), Run);
      EXPECT_TRUE(Ex.releaseRef(Ref));
    }
    Guard.finish();
    ASSERT_TRUE(R.invoke("swap", {ValVariant(0U)}));
    EXPECT_EQ(getSettledBytes(), Start + 64U);
  });
}

TEST(GCHostRootsTest, RootIndexWalkIsBounded) {
  // Test a cycle after one million host roots and their release. The walk of
  // the root index covers each bucket that the roots used, so this test
  // records the time of a cycle before and after, and checks that no root
  // stays.
  constexpr uint32_t kRoots = 1U << 20;
  GC_TEST_ENV(E);
  const auto Time = [&E] {
    auto Best = std::chrono::steady_clock::duration::max();
    for (int I = 0; I < 5; ++I) {
      const auto T0 = std::chrono::steady_clock::now();
      EXPECT_TRUE(E.Ctrl->collect());
      Best = std::min(Best, std::chrono::steady_clock::now() - T0);
    }
    return std::chrono::duration_cast<std::chrono::microseconds>(Best).count();
  };
  const int Producer = 0;
  const auto Node = newNode(E, 1);
  const auto Before = Time();
  reserveRoots(E, RootKind::Host, &Producer,
               std::vector<RefVariant>(kRoots, Node))
      .commit();
  EXPECT_EQ(E.alloc().getRootCount(RootKind::Host, &Producer), kRoots);
  E.alloc().releaseAllRefs(&Producer);
  EXPECT_EQ(E.alloc().getRootCount(RootKind::Host, &Producer), 0U);
  const auto After = Time();
  EXPECT_FALSE(E.isLive(Node));
  RecordProperty("CycleMicrosBefore", std::to_string(Before));
  RecordProperty("CycleMicrosAfter", std::to_string(After));
}

TEST(GCHostRootsTest, GuardedLoadThenRetain) {
  // Test a guarded load of a table entry, then a writer that replaces the
  // entry and a cycle that frees the old struct, then a retained read. The read
  // gives the new struct with a root.
  //
  //   1.  A host function holds the guard on a latch, and the test thread
  //       writes and collects.
  //   2.  The test thread does each step.
  // (module
  //   (import "host" "call" (func $call (result anyref)))
  //   (table (export "t") 1 anyref)
  //   (func (export "late") (result anyref) (call $call)))
  const std::array<Byte, 62> GuardedWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01,
      0x60, 0x00, 0x01, 0x6e, 0x02, 0x0d, 0x01, 0x04, 0x68, 0x6f, 0x73,
      0x74, 0x04, 0x63, 0x61, 0x6c, 0x6c, 0x00, 0x00, 0x03, 0x02, 0x01,
      0x00, 0x04, 0x04, 0x01, 0x6e, 0x00, 0x01, 0x07, 0x0c, 0x02, 0x01,
      0x74, 0x01, 0x00, 0x04, 0x6c, 0x61, 0x74, 0x65, 0x00, 0x01, 0x0a,
      0x06, 0x01, 0x04, 0x00, 0x10, 0x00, 0x0b};
  ShadowRunner S(Engine::Interpreter);
  auto *Inst = S.R.instantiate(GuardedWasm);
  ASSERT_NE(Inst, nullptr);
  auto *Tab = Inst->findTableExports("t");
  ASSERT_NE(Tab, nullptr);
  auto &Ex = S.R.getExecutor();
  const auto Check = [&](RefVariant Old, RefVariant New, RefVariant Got) {
    EXPECT_TRUE(Got.isSameRef(New));
    EXPECT_FALSE(isLiveInProcess(Old.getOffset()));
    EXPECT_TRUE(getProcessController().collect());
    EXPECT_TRUE(isLiveInProcess(New.getOffset()));
    EXPECT_TRUE(Ex.releaseRef(New));
    ASSERT_TRUE(Tab->setRefAddr(0, RefVariant()));
    EXPECT_TRUE(getProcessController().collect());
    EXPECT_FALSE(isLiveInProcess(New.getOffset()));
  };

  // 1.
  {
    const auto Old = newProcessNode(1);
    ASSERT_TRUE(Tab->setRefAddr(0, Old));
    std::atomic<bool> Loaded{false}, Go{false};
    RefVariant Seen, Got;
    S.Call = [&] {
      {
        const auto Guard = Tab->readLock();
        Seen = Guard.load(0);
        Loaded.store(true);
        waitFor([&] { return Go.load(); });
      }
      auto Res = Ex.getRefRetained(*Tab, 0);
      EXPECT_TRUE(Res);
      Got = Res ? *Res : RefVariant();
      return RefVariant();
    };
    std::thread Caller([&] { EXPECT_TRUE(S.R.invoke("late")); });
    ThreadGuard CallerGuard(Caller, &Go);
    waitFor([&] { return Loaded.load(); });
    const auto New = newProcessNode(2);
    ASSERT_TRUE(Tab->setRefAddr(0, New));
    EXPECT_TRUE(getProcessController().collect());
    CallerGuard.finish();
    EXPECT_TRUE(Seen.isSameRef(Old));
    Check(Old, New, Got);
  }

  // 2.
  {
    const auto Old = newProcessNode(3);
    ASSERT_TRUE(Tab->setRefAddr(0, Old));
    EXPECT_TRUE(Tab->readLock().load(0).isSameRef(Old));
    const auto New = newProcessNode(4);
    ASSERT_TRUE(Tab->setRefAddr(0, New));
    EXPECT_TRUE(getProcessController().collect());
    auto Res = Ex.getRefRetained(*Tab, 0);
    ASSERT_TRUE(Res);
    Check(Old, New, *Res);
  }
}

TEST(GCHostRootsTest, UnreadHandleFreesResult) {
  // Test the struct result of an async call whose handle nobody reads. The
  // handle keeps it, and a cycle after the delete of the handle frees it.
  //
  //   1.  The delete comes after the worker finished. The teardown of the
  //       producer waits for the worker, which holds the result for a short
  //       time after the handle is ready.
  //   2.  The delete comes while the worker waits in a host function. The
  //       teardown of the producer waits for the worker, and then a cycle
  //       frees the result.
  forEachEngine([](Engine E) {
    // 1.
    {
      ShadowRunner S(E);
      auto &R = S.R;
      auto *Inst = R.instantiate(HostRootsWasm);
      ASSERT_NE(Inst, nullptr);
      const uint64_t Start = getSettledBytes();
      {
        const ValVariant Args[] = {ValVariant(3U)};
        const ValType Types[] = {ValType(TypeCode::I32)};
        auto Handle = R.getExecutor().asyncInvoke(Inst->findFuncExports("node"),
                                                  Args, Types);
        Handle.wait();
        R.getExecutor().getProducer().beginTeardown();
        EXPECT_EQ(getSettledBytes(), Start + 64U);
      }
      EXPECT_EQ(getSettledBytes(), Start);
    }

    // 2.
    {
      ShadowRunner S(E);
      auto *Inst = S.R.instantiate(HostRootsWasm);
      ASSERT_NE(Inst, nullptr);
      const uint64_t Start = getSettledBytes();
      std::atomic<bool> Entered{false}, Go{false};
      S.Call = [&] {
        Entered.store(true);
        waitFor([&] { return Go.load(); });
        return newProcessNode(6);
      };
      {
        auto Handle = S.R.getExecutor().asyncInvoke(
            Inst->findFuncExports("late"), {}, {});
        waitFor([&] { return Entered.load(); });
      }
      Go.store(true);
      S.R.getExecutor().getProducer().beginTeardown();
      EXPECT_EQ(getSettledBytes(), Start);
    }
  });
}

TEST(GCHostRootsTest, ReleaseInHostCallIsDeferred) {
  // Test a host function that releases the root of a struct that only its
  // executor holds, and then runs a cycle. The struct stays until the host
  // function returns, and the next cycle frees it.
  forEachEngine([](Engine E) {
    ShadowRunner S(E);
    ASSERT_NE(S.R.instantiate(HostRootsWasm), nullptr);
    auto &Ex = S.R.getExecutor();
    S.Made = newProcessNode(3);
    const RefVariant Refs[] = {S.Made};
    ASSERT_TRUE(Ex.retainRefs(Refs));
    std::optional<bool> Kept;
    S.Call = [&] {
      EXPECT_TRUE(Ex.releaseRef(S.Made));
      EXPECT_TRUE(getProcessController().collect());
      Kept = isLiveInProcess(S.Made.getOffset());
      return RefVariant();
    };
    EXPECT_TRUE(S.R.invoke("late"));
    ASSERT_TRUE(Kept.has_value());
    EXPECT_TRUE(*Kept);
    EXPECT_TRUE(getProcessController().collect());
    EXPECT_FALSE(isLiveInProcess(S.Made.getOffset()));
  });
}

} // namespace
