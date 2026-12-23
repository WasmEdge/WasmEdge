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

} // namespace
