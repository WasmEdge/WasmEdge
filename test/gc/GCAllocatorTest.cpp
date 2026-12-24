// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/gc/GCAllocatorTest.cpp - GC allocator tests ---------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains tests for the GC allocator: the reservation and the
/// publication of structs and arrays, the marking, the sweep, the barrier, and
/// the registration of the containers.
/// Each test has its own collector on its own heap.
///
//===----------------------------------------------------------------------===//

#include "../common/gcaccess.h"
#include "../common/subprocess.h"
#include "gchelpers.h"
#include "gcmodule.h"

#include "common/errcode.h"
#include "common/types.h"
#include "experimental/scope.hpp"
#include "gc/allocator.h"
#include "gc/controller.h"
#include "gc/phase.h"
#include "runtime/containerrecord.h"
#include "runtime/instance/elem.h"
#include "runtime/instance/global.h"
#include "runtime/instance/module.h"
#include "runtime/instance/table.h"
#include "runtime/matcher.h"
#include "runtime/refheap.h"
#include "runtime/refslot.h"
#include "runtime/typetable.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace WasmEdge;
using namespace WasmEdge::GCTest;
using Runtime::ContainerRecord;
using Runtime::HeapHeader;
using Runtime::HeapKind;
using Runtime::HeapMode;
using Runtime::RefHeap;
using Runtime::Instance::ElementInstance;
using Runtime::Instance::GlobalInstance;
using Runtime::Instance::ModuleInstance;
using Runtime::Instance::TableInstance;

/// Bytes of the slot of a node.
constexpr uint64_t kNodeSize = 64;

/// Holds the first thread that calls `pause` until `resume`.
class Latch {
public:
  void pause() {
    if (!Used.exchange(true)) {
      Paused.store(true);
      waitFor([this] { return Resumed.load(); });
    }
  }
  void waitForPause() const {
    waitFor([this] { return Paused.load(); });
  }
  void resume() { Resumed.store(true); }

private:
  std::atomic<bool> Used{false}, Paused{false}, Resumed{false};
};

/// Run one cycle on another thread, and `F` while the first call of `Hook`
/// holds that cycle.
template <typename Fn>
void collectWithPause(Env &E, std::function<void()> GC::Allocator::Hooks::*Hook,
                      Fn &&F) {
  Latch Pause;
  GC::Allocator::Hooks H;
  H.*Hook = [&] { Pause.pause(); };
  E.alloc().setHooks(std::move(H));
  std::thread Driver([&] { EXPECT_TRUE(E.Ctrl->collect()); });
  Pause.waitForPause();
  F();
  Pause.resume();
  Driver.join();
  E.alloc().setHooks({});
}

/// A new array of 8-byte elements whose words are `Elems`.
RefVariant newArray(Env &E, const ValType &Elem,
                    const std::vector<uint64_t> &Elems) {
  auto Slot = E.alloc().reserve(HeapKind::Array, getArrayType(Elem),
                                static_cast<uint32_t>(Elems.size()),
                                Elems.size() * sizeof(uint64_t));
  if (!Slot) {
    return {};
  }
  uint8_t *const Payload = Slot->getDataView().Slot + sizeof(HeapHeader);
  for (size_t I = 0; I < Elems.size(); ++I) {
    new (Payload + I * sizeof(uint64_t)) uint64_t(Elems[I]);
  }
  return E.alloc().publish(std::move(*Slot));
}

/// Move the record of a container from the collector of the process to that of
/// `E`.
void moveTo(Env &E, ContainerRecord &R) {
  RefHeap::getGlobal()->getController()->getAllocator().unregisterContainer(R);
  E.alloc().registerContainer(R, nullptr);
}

const AST::TableType kAnyTable(kAnyRef, 1);
const AST::GlobalType kAnyGlobal(kAnyRef, ValMut::Var);

TEST(GCAllocatorTest, UnreachedStructIsFreed) {
  // Test that a cycle frees a struct that no root reaches, and keeps one on a
  // registered stack. No reservation takes the slot before the sweep frees it.
  forEachHeapMode([](HeapMode Mode) {
    forEachWorkerMode([&](bool Workers) {
      Env E(Mode);
      ASSERT_TRUE(E.Ctrl);
      ASSERT_TRUE(!Workers || E.Ctrl->tryStartWorkers(true));
      std::vector<ValVariant> Stack;
      const auto R = E.Ctrl->registerStack(Stack);
      const auto Dead = newNode(E, 1);
      const auto Kept = newNode(E, 2);
      Stack.push_back(makeCleanVal(Kept));
      EXPECT_EQ(E.alloc().getLiveBytes(), 2 * kNodeSize);

      GC::Allocator::Hooks H;
      H.SweepPause = [&] {
        EXPECT_TRUE(E.isLive(Dead));
        EXPECT_NE(getSlot(newNode(E, 3)), getSlot(Dead));
      };
      E.alloc().setHooks(std::move(H));
      EXPECT_TRUE(E.Ctrl->collect());
      E.alloc().setHooks({});
      EXPECT_FALSE(E.isLive(Dead));
      ASSERT_TRUE(E.isLive(Kept));
      EXPECT_EQ(getValue(E, Kept), 2U);
      EXPECT_EQ(getSlot(newNode(E, 4)), getSlot(Dead));

      Stack.clear();
      EXPECT_TRUE(E.Ctrl->collect());
      EXPECT_FALSE(E.isLive(Kept));
      EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
    });
  });
}

TEST(GCAllocatorTest, StackCandidates) {
  // Test which words of a registered stack keep an object alive.
  GC_TEST_ENV(E);
  std::vector<ValVariant> Stack;
  const auto R = E.Ctrl->registerStack(Stack);
  const auto Freed = newNode(E, 0);
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_FALSE(E.isLive(Freed));

  const auto Test = [&](const char *Name, bool Kept, auto &&Make) {
    SCOPED_TRACE(Name);
    const auto Ref = newNode(E, 1);
    Stack.assign(1, Make(Ref.getOffset()));
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_EQ(E.isLive(Ref), Kept);
    Stack.clear();
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_FALSE(E.isLive(Ref));
  };
  // A number that looks like a reference is one.
  Test("i64 with the word", true,
       [](uint64_t Word) { return makeCleanVal(Word); });
  Test("i32 with the slot offset", false, [](uint64_t Word) {
    return makeCleanVal(RefHeap::getSlotOffset(Word));
  });
  for (const uint32_t Delta : {1U, UINT32_MAX}) {
    Test("another generation", false, [Delta](uint64_t Word) {
      return makeCleanVal(RefHeap::makeWord(
          RefHeap::getSlotOffset(Word), RefHeap::getGeneration(Word) + Delta));
    });
  }
  Test("a byte after the word", false, [](uint64_t Word) {
    auto Val = makeCleanVal(Word);
    reinterpret_cast<uint8_t *>(&Val)[8] = 1;
    return Val;
  });
  for (const uint32_t Delta :
       {16U, RefHeap::kTagI31, RefHeap::kTagObject, 1U << 20}) {
    Test("another slot offset", false,
         [Delta](uint64_t Word) { return makeCleanVal(Word + Delta); });
  }
}

TEST(GCAllocatorTest, PublishRacesNeighborFree) {
  // Test publications while the sweep frees the other slots of the same words
  // of live bits. Best-effort race.
  GC_TEST_ENV(E);
  constexpr uint32_t kCount = 128;
  for (int Run = 0; Run < 20; ++Run) {
    std::vector<RefVariant> Dead;
    std::vector<RefHeap::DataReservation> Slots;
    for (uint32_t I = 0; I < kCount; ++I) {
      Dead.push_back(newNode(E, I));
      auto Slot = reserveNode(E, I, {});
      ASSERT_TRUE(Slot);
      EXPECT_EQ(RefHeap::getSlotOffset(Slot->getOffset()),
                getSlot(Dead.back()) + kNodeSize);
      Slots.push_back(std::move(*Slot));
    }
    std::atomic<bool> Sweeping{false};
    GC::Allocator::Hooks H;
    H.SweepPause = [&] { Sweeping.store(true); };
    E.alloc().setHooks(std::move(H));
    std::vector<RefVariant> Published;
    std::thread Publisher([&] {
      waitFor([&] { return Sweeping.load(); });
      for (auto &Slot : Slots) {
        Published.push_back(E.alloc().publish(std::move(Slot)));
      }
    });
    EXPECT_TRUE(E.Ctrl->collect());
    Publisher.join();
    E.alloc().setHooks({});
    for (uint32_t I = 0; I < kCount; ++I) {
      EXPECT_FALSE(E.isLive(Dead[I]));
      ASSERT_TRUE(E.isLive(Published[I]));
      EXPECT_EQ(getValue(E, Published[I]), I);
    }
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
  }
}

TEST(GCAllocatorTest, BirthColorPerPhase) {
  // Test objects that are born in each phase. Each one survives the cycle that
  // runs at its birth. The next cycle keeps the reached one and frees the
  // other one.
  //
  //   1.  Before the first cycle.
  //   2.  In the marking phase.
  //   3.  In the sweeping phase.
  //   4.  Right after the parity flip.
  forEachWorkerMode([](bool Workers) {
    GC_TEST_ENV(E);
    ASSERT_TRUE(!Workers || E.Ctrl->tryStartWorkers(true));
    std::vector<ValVariant> Stack;
    const auto R = E.Ctrl->registerStack(Stack);
    std::vector<RefVariant> Reached, Unreached;
    const auto MakePair = [&](GC::Phase Expected) {
      EXPECT_EQ(E.alloc().getPhase().Current, Expected);
      Reached.push_back(newNode(E, 1));
      Unreached.push_back(newNode(E, 2));
    };
    const auto CheckPairs = [&] {
      for (size_t I = 0; I < Reached.size(); ++I) {
        SCOPED_TRACE(I);
        EXPECT_TRUE(E.isLive(Reached[I]));
        EXPECT_FALSE(E.isLive(Unreached[I]));
      }
    };

    // Before the first cycle.
    MakePair(GC::Phase::Idle);
    Stack.push_back(makeCleanVal(Reached[0]));

    // In the marking and the sweeping phase.
    GC::Allocator::Hooks H;
    std::atomic<bool> Marking{false};
    H.TracerPause = [&] {
      if (!Marking.exchange(true)) {
        MakePair(GC::Phase::Marking);
      }
    };
    H.SweepPause = [&] { MakePair(GC::Phase::Sweeping); };
    E.alloc().setHooks(std::move(H));
    EXPECT_TRUE(E.Ctrl->collect());
    E.alloc().setHooks({});
    EXPECT_TRUE(E.isLive(Reached[0]));
    EXPECT_FALSE(E.isLive(Unreached[0]));
    // A later object can take the slot.
    Unreached[0] = {};

    // Right after the parity flip.
    MakePair(GC::Phase::Idle);
    ASSERT_EQ(Reached.size(), 4U);
    for (size_t I = 1; I < Reached.size(); ++I) {
      SCOPED_TRACE(I);
      EXPECT_TRUE(E.isLive(Reached[I]));
      EXPECT_TRUE(E.isLive(Unreached[I]));
      Stack.push_back(makeCleanVal(Reached[I]));
    }

    EXPECT_TRUE(E.Ctrl->collect());
    CheckPairs();
    EXPECT_TRUE(E.Ctrl->collect());
    CheckPairs();
    Stack.clear();
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
  });
}

TEST(GCAllocatorTest, AllocateDuringSweepSurvives) {
  // Test structs of another thread that are born while the sweep waits. They
  // survive it, and a later cycle frees them.
  GC_TEST_ENV(E);
  std::vector<RefVariant> Fresh;
  collectWithPause(E, &GC::Allocator::Hooks::SweepPause, [&] {
    for (uint32_t I = 0; I < 100; ++I) {
      Fresh.push_back(newNode(E, I, Fresh.empty() ? RefVariant() : Fresh[0]));
    }
  });
  for (uint32_t I = 0; I < Fresh.size(); ++I) {
    ASSERT_TRUE(E.isLive(Fresh[I]));
    EXPECT_EQ(getValue(E, Fresh[I]), I);
  }
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
}

TEST(GCAllocatorTest, FailedConstructorReturnsSlot) {
  // Test a constructor that fails after its reservation in the marking phase.
  // No marker sees the slot, also if a stack holds its word, and the next
  // allocation takes it.
  GC_TEST_ENV(E);
  std::vector<ValVariant> Stack;
  const auto R = E.Ctrl->registerStack(Stack);
  Stack.push_back(makeCleanVal(newNode(E, 1)));
  auto Early = reserveNode(E, 2, {});
  ASSERT_TRUE(Early);
  const uint64_t EarlyOff = Early->getOffset();
  Stack.push_back(makeCleanVal(EarlyOff));

  GC::Allocator::Hooks H;
  H.TracerPause = [&] {
    EXPECT_EQ(E.alloc().getLiveBytes(), 2 * kNodeSize);
    {
      const auto Slot = reserveNode(E, 3, {});
      ASSERT_TRUE(Slot);
      E.alloc().shade(Slot->getOffset());
      EXPECT_FALSE(E.Heap->isLiveObject(Slot->getOffset()));
    }
    Early = Unexpect(ErrCode::Value::RuntimeError);
    EXPECT_FALSE(E.Heap->isLiveObject(EarlyOff));
    EXPECT_EQ(E.alloc().getLiveBytes(), kNodeSize);
  };
  E.alloc().setHooks(std::move(H));
  EXPECT_TRUE(E.Ctrl->collect());
  E.alloc().setHooks({});
  EXPECT_EQ(E.alloc().getLiveBytes(), kNodeSize);
  EXPECT_EQ(getSlot(newNode(E, 4)), RefHeap::getSlotOffset(EarlyOff));
}

TEST(GCAllocatorTest, RollbackDuringMarking) {
  // Test a rollback of the last slot of a full block in the marking phase, and
  // then an allocation of another size class. The block keeps its class until
  // the sweep ends.
  forEachHeapMode([](HeapMode Mode) {
    Env E(Mode, 3 * RefHeap::kBlockSize);
    ASSERT_TRUE(E.Ctrl);
    auto &A = E.alloc();
    std::vector<ValVariant> Stack;
    const auto R = E.Ctrl->registerStack(Stack);
    const auto Root = newNode(E, 1);
    Stack.push_back(makeCleanVal(Root));

    // Two slots fill the second block.
    constexpr uint64_t kHalf = RefHeap::kBlockSize / 2 - sizeof(HeapHeader);
    const uint32_t Bytes = getArrayType(ValType(TypeCode::I8));
    std::optional<RefHeap::DataReservation> Slots[2];
    for (auto &Slot : Slots) {
      auto Res = A.reserve(HeapKind::Array, Bytes, uint32_t(kHalf), kHalf);
      ASSERT_TRUE(Res);
      Slot.emplace(std::move(*Res));
      Stack.push_back(makeCleanVal(Slot->getOffset()));
    }
    const auto GetBlock = [](const RefHeap::DataReservation &Slot) {
      return RefHeap::getSlotOffset(Slot.getOffset()) / RefHeap::kBlockSize;
    };
    const uint32_t Block = GetBlock(*Slots[0]);
    EXPECT_EQ(GetBlock(*Slots[1]), Block);

    const auto TryOther = [&] {
      return E.Heap->reserveData(HeapKind::Array, Bytes, 1000, 1000);
    };
    GC::Allocator::Hooks H;
    H.TracerPause = [&] {
      Slots[0].reset();
      Slots[1].reset();
      const auto Other = TryOther();
      ASSERT_FALSE(Other);
      EXPECT_EQ(Other.error(), Runtime::AllocFailure::Capacity);
    };
    A.setHooks(std::move(H));
    EXPECT_TRUE(E.Ctrl->collect());
    A.setHooks({});
    EXPECT_TRUE(E.isLive(Root));
    const auto Other = TryOther();
    ASSERT_TRUE(Other);
    EXPECT_EQ(GetBlock(*Other), Block);
  });
}

TEST(GCAllocatorTest, TerminationWaitsForInFlightTracer) {
  // Test that the marking does not end while a worker holds an object whose
  // references it did not shade yet, although the gray list is empty.
  GC_TEST_ENV(E);
  ASSERT_TRUE(E.Ctrl->tryStartWorkers(true));
  for (int Run = 0; Run < 5; ++Run) {
    std::atomic<std::thread::id> Driver{std::thread::id()};
    std::atomic<bool> InWorker{false}, Resumed{false};
    RefVariant Parents[2], Children[2];
    GC::Allocator::Hooks H;
    H.TracerPause = [&] {
      if (E.alloc().getLiveBytes() != 4 * kNodeSize) {
        return;
      }
      // The driver traces its object to the end after a worker took the other
      // one.
      if (std::this_thread::get_id() == Driver.load()) {
        waitFor([&] { return InWorker.load(); });
      } else if (!InWorker.exchange(true)) {
        waitFor([&] { return Resumed.load(); });
      }
    };
    H.PreTerminationCAS = [&] { EXPECT_TRUE(Resumed.load()); };
    H.SweepPause = [&] { EXPECT_TRUE(Resumed.load()); };
    E.alloc().setHooks(std::move(H));
    std::thread Collector([&] {
      Driver.store(std::this_thread::get_id());
      std::vector<ValVariant> Stack;
      const auto R = E.Ctrl->registerStack(Stack);
      for (uint32_t I = 0; I < 2; ++I) {
        Children[I] = newNode(E, I);
        Parents[I] = newNode(E, I + 2, Children[I]);
        Stack.push_back(makeCleanVal(Parents[I]));
      }
      EXPECT_TRUE(E.Ctrl->collect());
    });
    waitFor([&] { return InWorker.load(); });
    letOthersRun();
    for (const auto &Ref : Children) {
      EXPECT_TRUE(E.isLive(Ref));
    }
    Resumed.store(true);
    Collector.join();
    for (uint32_t I = 0; I < 2; ++I) {
      EXPECT_TRUE(E.isLive(Parents[I]));
      ASSERT_TRUE(E.isLive(Children[I]));
      EXPECT_EQ(getValue(E, Children[I]), I);
    }
    E.alloc().setHooks({});
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
  }
}

TEST(GCAllocatorTest, TerminationSeesLateShade) {
  // Test a mutator that shades an object, or publishes one, after the gray list
  // got empty. The marking goes on, also with the references of that object.
  // The object is in no root at the cut, so only the late shade keeps it. With
  // workers, one of them holds it for a while after the first termination
  // check started. Best-effort race: the worker can also finish before the
  // check, and then the marking ends at once. In each order, no worker holds an
  // object when the sweep starts.
  forEachWorkerMode([](bool Workers) {
    GC_TEST_ENV(E);
    ASSERT_TRUE(!Workers || E.Ctrl->tryStartWorkers(true));
    for (int Run = 0; Run < (Workers ? 10 : 2); ++Run) {
      const bool Publish = Run % 2 != 0;
      SCOPED_TRACE(Publish ? "publish" : "store");
      std::vector<ValVariant> Stack;
      const auto R = E.Ctrl->registerStack(Stack);
      const auto Holder = newNode(E, 1);
      const auto Leaf = newNode(E, 2);
      const auto Late = newNode(E, 3, Leaf);
      Stack.push_back(makeCleanVal(Holder));
      RefVariant Born;
      std::atomic<int> Checks{0};
      std::atomic<bool> InWorker{false}, Held{false};
      GC::Allocator::Hooks H;
      H.TracerPause = [&] {
        if (Workers && Checks.load() == 1 && !Held.exchange(true)) {
          InWorker.store(true);
          letOthersRun();
          Held.store(false);
        }
      };
      H.SweepPause = [&] { EXPECT_FALSE(Held.load()); };
      H.PreTerminationCAS = [&] {
        if (++Checks == 1) {
          if (Publish) {
            Born = newNode(E, 4, Late);
          } else {
            E.alloc().storeRef(getNext(E, Holder), Late);
            E.alloc().storeRef(getNext(E, Holder), {});
          }
          waitFor([&] { return !Workers || InWorker.load(); });
        }
      };
      E.alloc().setHooks(std::move(H));
      EXPECT_TRUE(E.Ctrl->collect());
      E.alloc().setHooks({});
      if (!Workers) {
        EXPECT_EQ(Checks.load(), 2);
      }
      EXPECT_TRUE(E.isLive(Late));
      EXPECT_TRUE(E.isLive(Leaf));
      EXPECT_EQ(E.isLive(Born), Publish);
      Stack.clear();
      EXPECT_TRUE(E.Ctrl->collect());
      EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
    }
  });
}

TEST(GCAllocatorTest, RacingExchangesShadeBoth) {
  // Test two threads that store in one slot while a tracer holds the object
  // with the slot. Each one shades the value that it replaced. The order of the
  // two stores is a best-effort race. `Y` and `Z` are in no root, so only the
  // exchanges and the slot keep them.
  forEachWorkerMode([](bool Workers) {
    GC_TEST_ENV(E);
    ASSERT_TRUE(!Workers || E.Ctrl->tryStartWorkers(true));
    for (int Run = 0; Run < 20; ++Run) {
      std::vector<ValVariant> Stack;
      const auto R = E.Ctrl->registerStack(Stack);
      const auto X = newNode(E, 1);
      const auto Y = newNode(E, 2);
      const auto Z = newNode(E, 3);
      const auto Holder = newNode(E, 4, X);
      Stack.push_back(makeCleanVal(Holder));
      uint64_t *const Slot = getNext(E, Holder);
      {
        const GC::NativeScope Native(*E.Ctrl);
        collectWithPause(E, &GC::Allocator::Hooks::TracerPause, [&] {
          std::atomic<int> Ready{0};
          const auto Store = [&](RefVariant New) {
            std::vector<ValVariant> Own;
            const auto OwnR = E.Ctrl->registerStack(Own);
            ++Ready;
            waitFor([&] { return Ready.load() == 2; });
            E.alloc().storeRef(Slot, New);
          };
          std::thread First(Store, Y), Second(Store, Z);
          First.join();
          Second.join();
        });
      }
      EXPECT_TRUE(E.isLive(X));
      EXPECT_TRUE(E.isLive(Y));
      EXPECT_TRUE(E.isLive(Z));
      const uint64_t Last = Runtime::RefSlot::loadAcquire(Slot);
      EXPECT_TRUE(Last == Y.getOffset() || Last == Z.getOffset());

      EXPECT_TRUE(E.Ctrl->collect());
      EXPECT_FALSE(E.isLive(X));
      EXPECT_EQ(E.isLive(Y), Last == Y.getOffset());
      EXPECT_EQ(E.isLive(Z), Last == Z.getOffset());
      Stack.clear();
      EXPECT_TRUE(E.Ctrl->collect());
      EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
    }
  });
}

TEST(GCAllocatorTest, BarrierQuietDuringSweeping) {
  // Test that a store in the sweeping phase keeps nothing alive, neither the
  // value that it replaces nor the new one.
  forEachWorkerMode([](bool Workers) {
    GC_TEST_ENV(E);
    ASSERT_TRUE(!Workers || E.Ctrl->tryStartWorkers(true));
    const auto Old = newNode(E, 1);
    const auto New = newNode(E, 2);
    const auto Holder = newNode(E, 3, Old);
    GC::Allocator::Hooks H;
    H.SweepPause = [&] {
      EXPECT_EQ(E.alloc().getPhase().Current, GC::Phase::Sweeping);
      E.alloc().storeRef(getNext(E, Holder), New);
      EXPECT_EQ(*getNext(E, Holder), New.getOffset());
      E.alloc().shade(New.getOffset());
    };
    E.alloc().setHooks(std::move(H));
    EXPECT_TRUE(E.Ctrl->collect());
    E.alloc().setHooks({});
    EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
  });
}

TEST(GCAllocatorTest, NestedReferences) {
  // Test objects that only other objects reach: a cycle of two structs, and an
  // array that holds a struct, an i31 value, and null.
  forEachWorkerMode([](bool Workers) {
    GC_TEST_ENV(E);
    ASSERT_TRUE(!Workers || E.Ctrl->tryStartWorkers(true));
    std::vector<ValVariant> Stack;
    const auto R = E.Ctrl->registerStack(Stack);
    const auto First = newNode(E, 1);
    const auto Second = newNode(E, 2, First);
    E.alloc().storeRef(getNext(E, First), Second);
    const auto InArray = newNode(E, 3);
    const auto Array =
        newArray(E, kAnyRef,
                 {0, InArray.getOffset(), RefVariant::makeI31(5).getOffset()});
    Stack.push_back(makeCleanVal(Second));
    Stack.push_back(makeCleanVal(Array));
    for (int I = 0; I < 3; ++I) {
      EXPECT_TRUE(E.Ctrl->collect());
      for (const auto &Ref : {First, Second, InArray, Array}) {
        EXPECT_TRUE(E.isLive(Ref));
      }
    }

    // The value that the array loses goes, and the cycle goes with its root.
    E.alloc().storeRef(getElem(E, Array, 1), {});
    Stack.erase(Stack.begin());
    EXPECT_TRUE(E.Ctrl->collect());
    for (const auto &Ref : {First, Second, InArray}) {
      EXPECT_FALSE(E.isLive(Ref));
    }
    EXPECT_TRUE(E.isLive(Array));
    Stack.clear();
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
  });
}

TEST(GCAllocatorTest, LongAndWideGraphs) {
  // Test a list and an array with many references. The marking needs no stack
  // depth for either one.
  static constexpr uint32_t kCount = 50000;
  forEachWorkerMode([](bool Workers) {
    Env E(RefHeap::getDefaultMode(), UINT64_C(16) << 20);
    if (!E.Ctrl) {
      GTEST_SKIP() << "this host cannot create a reference heap";
    }
    ASSERT_TRUE(!Workers || E.Ctrl->tryStartWorkers(true));
    std::vector<ValVariant> Stack;
    const auto R = E.Ctrl->registerStack(Stack);
    RefVariant List;
    std::vector<uint64_t> Words;
    for (uint32_t I = 0; I < kCount; ++I) {
      List = newNode(E, I, List);
      Words.push_back(newNode(E, I).getOffset());
    }
    Stack.push_back(makeCleanVal(List));
    Stack.push_back(makeCleanVal(newArray(E, kAnyRef, Words)));
    const uint64_t Bytes = E.alloc().getLiveBytes();
    EXPECT_GT(Bytes, 2 * kCount * kNodeSize);
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_EQ(E.alloc().getLiveBytes(), Bytes);
    Stack.pop_back();
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_EQ(E.alloc().getLiveBytes(), kCount * kNodeSize);
    Stack.clear();
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
  });
}

TEST(GCAllocatorTest, DataSurvivesGC) {
  // Test that the fields of a reached struct keep their values through cycles
  // that free and reuse the slots around it.
  GC_TEST_ENV(E);
  std::vector<ValVariant> Stack;
  const auto R = E.Ctrl->registerStack(Stack);
  static_cast<void>(newNode(E, 0));
  const auto Leaf = newNode(E, 42);
  const auto Node = newNode(E, 43, Leaf);
  Stack.push_back(makeCleanVal(Node));
  for (uint32_t I = 0; I < 4; ++I) {
    EXPECT_TRUE(E.Ctrl->collect());
    for (int N = 0; N < 100; ++N) {
      static_cast<void>(newNode(E, UINT32_MAX, Node));
    }
    EXPECT_EQ(getValue(E, Node), 43U + I);
    EXPECT_EQ(*getNext(E, Node), Leaf.getOffset());
    EXPECT_EQ(getValue(E, Leaf), 42U);
    const uint32_t Next = 44 + I;
    std::memcpy(getPayload(E, Node), &Next, sizeof(Next));
  }
  Stack.clear();
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
}

TEST(GCAllocatorTest, ArrayOperations) {
  // Test arrays across cycles: a small and a large one of numbers, whose
  // elements are no references, and an empty one.
  Env E(RefHeap::getDefaultMode(), 8 * RefHeap::kBlockSize);
  if (!E.Ctrl) {
    GTEST_SKIP() << "this host cannot create a reference heap";
  }
  std::vector<ValVariant> Stack;
  const auto R = E.Ctrl->registerStack(Stack);
  const auto Target = newNode(E, 1);
  const ValType I64(TypeCode::I64);
  const auto Small = newArray(E, I64, {7, Target.getOffset(), 9});
  const auto Large = newArray(E, I64, std::vector<uint64_t>(20000, 5));
  const auto Empty = newArray(E, kAnyRef, {});
  for (const auto &Ref : {Small, Large, Empty}) {
    ASSERT_TRUE(E.isLive(Ref));
    Stack.push_back(makeCleanVal(Ref));
  }
  *getElem(E, Small, 2) = 42;
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_FALSE(E.isLive(Target));
  EXPECT_EQ(E.Heap->getHeader(Small.getOffset())->Length, 3U);
  EXPECT_EQ(*getElem(E, Small, 0), 7U);
  EXPECT_EQ(*getElem(E, Small, 2), 42U);
  EXPECT_EQ(*getElem(E, Large, 19999), 5U);
  EXPECT_EQ(E.Heap->getHeader(Empty.getOffset())->Length, 0U);
  Stack.clear();
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
}

TEST(GCAllocatorTest, SweepParityFlipSurvivesManyCycles) {
  // Test that a reached object survives each parity, and that the next cycle
  // frees it once no root reaches it.
  for (int Cycles = 1; Cycles < 6; ++Cycles) {
    SCOPED_TRACE(Cycles);
    GC_TEST_ENV(E);
    std::vector<ValVariant> Stack;
    const auto R = E.Ctrl->registerStack(Stack);
    const auto Live = newNode(E, 0xABCD, newNode(E, 1));
    Stack.push_back(makeCleanVal(Live));
    const uint64_t Seq = E.alloc().getPhase().Seq;
    for (int I = 1; I <= Cycles; ++I) {
      EXPECT_TRUE(E.Ctrl->collect());
      EXPECT_EQ(E.alloc().getLiveBytes(), 2 * kNodeSize);
      EXPECT_EQ(getValue(E, Live), 0xABCDU);
      EXPECT_EQ(E.alloc().getPhase().Seq, Seq + uint64_t(I));
      EXPECT_EQ(E.alloc().getPhase().Current, GC::Phase::Idle);
    }
    Stack.clear();
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
  }
}

TEST(GCAllocatorTest, PressureRetryLostRaceCollects) {
  // Test an allocation at the heap limit that races another one.
  //
  //   1.  It runs a cycle, and takes the room that the other one leaves.
  //   2.  If the other one takes all the room once, a second cycle helps.
  //   3.  If the other one takes all the room twice, it fails after two cycles.
  //       The next allocation succeeds.
  //   4.  A request above the limit fails with no cycle.
  //   5.  A cycle that the shutdown refuses ends the attempts.
  GC_TEST_ENV(E);
  auto &A = E.alloc();
  A.setHeapLimit(4 * kNodeSize);
  const auto Fill = [&] {
    while (A.getLiveBytes() < 4 * kNodeSize) {
      static_cast<void>(newNode(E, 1));
    }
  };
  int Cycles = 0, Retries = 0, Thefts = 0, Stolen = 0;
  GC::Allocator::Hooks H;
  H.PreCycle = [&] { ++Cycles; };
  H.PressureRetry = [&] {
    ++Retries;
    EXPECT_EQ(A.getLiveBytes(), 0U);
    if (Thefts > 0) {
      --Thefts;
      for (int I = 0; I < Stolen; ++I) {
        EXPECT_FALSE(newNode(E, 2).isNull());
      }
    }
  };
  A.setHooks(std::move(H));
  const auto Start = [&](int Times, int Count) {
    Fill();
    Cycles = Retries = 0;
    Thefts = Times;
    Stolen = Count;
  };

  // It runs a cycle, and takes the room that the other one leaves.
  Start(1, 3);
  EXPECT_FALSE(newNode(E, 3).isNull());
  EXPECT_EQ(Cycles, 1);
  EXPECT_EQ(Retries, 1);

  // If the other one takes all the room once, a second cycle helps.
  Start(1, 4);
  EXPECT_FALSE(newNode(E, 3).isNull());
  EXPECT_EQ(Cycles, 2);
  EXPECT_EQ(Retries, 2);

  // If the other one takes all the room twice, it fails after two cycles.
  Start(2, 4);
  const auto Lost = reserveNode(E, 3, {});
  ASSERT_FALSE(Lost);
  EXPECT_EQ(Lost.error(), ErrCode::Value::RefHeapFull);
  EXPECT_EQ(Cycles, 2);
  EXPECT_EQ(Retries, 2);
  EXPECT_FALSE(newNode(E, 3).isNull());
  EXPECT_EQ(Cycles, 3);

  // A request above the limit fails with no cycle.
  Start(0, 0);
  const auto Huge =
      A.reserve(HeapKind::Array, getArrayType(ValType(TypeCode::I8)),
                4 * kNodeSize, 4 * kNodeSize);
  ASSERT_FALSE(Huge);
  EXPECT_EQ(Huge.error(), ErrCode::Value::RefHeapFull);
  EXPECT_EQ(Cycles, 0);
  EXPECT_EQ(Retries, 0);

  // A cycle that the shutdown refuses ends the attempts.
  E.Ctrl->shutdown();
  const auto Late = reserveNode(E, 3, {});
  ASSERT_FALSE(Late);
  EXPECT_EQ(Late.error(), ErrCode::Value::RefHeapFull);
  EXPECT_EQ(Cycles, 0);
  EXPECT_EQ(Retries, 0);
  A.setHooks({});
}

TEST(GCAllocatorTest, PressureFreesGarbageOfFirstCycle) {
  // Test an allocation that needs the whole heap, while a struct is born and
  // lost in its first cycle. Only the second cycle frees that struct.
  GC_TEST_ENV(E);
  auto &A = E.alloc();
  A.setHeapLimit(4 * kNodeSize);
  const auto Old = newNode(E, 1);
  RefVariant Born;
  int Cycles = 0, Retries = 0;
  GC::Allocator::Hooks H;
  H.PreCycle = [&] { ++Cycles; };
  H.SweepPause = [&] {
    if (Cycles == 1) {
      Born = newNode(E, 2);
    }
  };
  H.PressureRetry = [&] {
    EXPECT_FALSE(E.isLive(Old));
    EXPECT_EQ(E.isLive(Born), ++Retries == 1);
  };
  A.setHooks(std::move(H));
  constexpr uint32_t kLength = 4 * kNodeSize - sizeof(HeapHeader);
  EXPECT_TRUE(A.reserve(HeapKind::Array, getArrayType(ValType(TypeCode::I8)),
                        kLength, kLength));
  EXPECT_EQ(Cycles, 2);
  EXPECT_EQ(Retries, 2);
  A.setHooks({});
}

TEST(GCAllocatorTest, PressureCycleKeepsInputs) {
  // Test a cycle inside an allocation. It keeps the inputs on the stack of the
  // thread, and the new object does not survive the next cycle by itself.
  forEachWorkerMode([](bool Workers) {
    GC_TEST_ENV(E);
    ASSERT_TRUE(!Workers || E.Ctrl->tryStartWorkers(true));
    E.alloc().setHeapLimit(4 * kNodeSize);
    std::vector<ValVariant> Stack;
    const auto R = E.Ctrl->registerStack(Stack);
    const auto Input = newNode(E, 1);
    Stack.push_back(makeCleanVal(Input));
    for (int I = 0; I < 3; ++I) {
      static_cast<void>(newNode(E, 2));
    }
    const auto Outer = newNode(E, 3, Input);
    ASSERT_FALSE(Outer.isNull());
    Stack[0] = makeCleanVal(Outer);
    EXPECT_EQ(E.alloc().getLiveBytes(), 2 * kNodeSize);
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_TRUE(E.isLive(Outer));
    EXPECT_TRUE(E.isLive(Input));
    EXPECT_EQ(getValue(E, Input), 1U);
    Stack.clear();
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
  });
}

TEST(GCAllocatorTest, PressureCollectionWaitsForGrower) {
  // Test an allocation at the heap limit while a table grow owns the exclusive
  // token. The allocation waits for the token, and does not fail.
  //
  //   1.  The grow stopped the mutators before the allocation starts.
  //   2.  The grow waits for the thread that allocates. Best-effort race.
  GC_TEST_ENV(E);
  auto &A = E.alloc();
  A.setHeapLimit(4 * kNodeSize);
  const auto Fill = [&] {
    while (A.getLiveBytes() < 4 * kNodeSize) {
      static_cast<void>(newNode(E, 1));
    }
  };

  // The grow stopped the mutators before the allocation starts.
  {
    Fill();
    std::atomic<bool> InWindow{false}, Released{false};
    std::thread Grower([&] {
      const auto Window =
          GC::ExclusiveWindow::enter(*E.Ctrl, GC::ExclusiveState::Grow);
      EXPECT_TRUE(Window);
      InWindow.store(true);
      letOthersRun();
      Released.store(true);
    });
    waitFor([&] { return InWindow.load(); });
    EXPECT_FALSE(newNode(E, 2).isNull());
    EXPECT_TRUE(Released.load());
    EXPECT_EQ(A.getLiveBytes(), kNodeSize);
    Grower.join();
  }

  // The grow waits for the thread that allocates.
  for (int Run = 0; Run < 20; ++Run) {
    Fill();
    std::atomic<bool> Started{false};
    std::vector<ValVariant> Stack;
    const auto R = E.Ctrl->registerStack(Stack);
    std::thread Grower([&] {
      std::vector<ValVariant> Own;
      const auto OwnR = E.Ctrl->registerStack(Own);
      Started.store(true);
      EXPECT_TRUE(
          GC::ExclusiveWindow::enter(*E.Ctrl, GC::ExclusiveState::Grow));
    });
    {
      const GC::NativeScope Native(*E.Ctrl);
      waitFor([&] { return Started.load(); });
    }
    EXPECT_FALSE(newNode(E, 2).isNull());
    {
      const GC::NativeScope Native(*E.Ctrl);
      Grower.join();
    }
  }
}

TEST(GCAllocatorTest, CollectRestoresPriorCoordinatorState) {
  // Test that a cycle gives its thread the earlier state back.
  GC_TEST_ENV(E);
  auto &C = *E.Ctrl;
  EXPECT_TRUE(C.collect());
  EXPECT_FALSE(C.currentMutatorState());
  std::vector<ValVariant> Stack;
  const auto R = C.registerStack(Stack);
  const auto Kept = newNode(E, 1);
  Stack.push_back(makeCleanVal(Kept));
  EXPECT_TRUE(C.collect());
  EXPECT_EQ(C.currentMutatorState(), GC::MutatorState::Running);
  {
    const GC::NativeScope Native(C);
    EXPECT_TRUE(C.collect());
    EXPECT_EQ(C.currentMutatorState(), GC::MutatorState::NativeRunning);
  }
  EXPECT_EQ(C.currentMutatorState(), GC::MutatorState::Running);
  EXPECT_TRUE(E.isLive(Kept));
}

TEST(GCAllocatorTest, RefusedCollect) {
  // Test the calls that run no cycle.
  //
  //   1.  The thread owns the exclusive token.
  //   2.  The controller is shut down.
  const auto ExpectRefused = [](Env &E) {
    const auto Dead = newNode(E, 1);
    const uint64_t Seq = E.alloc().getPhase().Seq;
    EXPECT_FALSE(E.Ctrl->collect());
    EXPECT_EQ(E.alloc().getPhase().Current, GC::Phase::Idle);
    EXPECT_EQ(E.alloc().getPhase().Seq, Seq);
    EXPECT_TRUE(E.isLive(Dead));
  };

  // The thread owns the exclusive token.
  GC_TEST_ENV(E);
  {
    const auto Window =
        GC::ExclusiveWindow::enter(*E.Ctrl, GC::ExclusiveState::HostReader);
    ASSERT_TRUE(Window);
    ExpectRefused(E);
  }
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_EQ(E.alloc().getLiveBytes(), 0U);

  // The controller is shut down.
  E.Ctrl->shutdown();
  ExpectRefused(E);
}

TEST(GCAllocatorTest, PendingTriggerRunsAfterRelease) {
  // Test a request while the thread owns the exclusive token. The cycle runs
  // after the release, and a request during a cycle gives one more cycle, with
  // no recursion. Another thread polls and requests too, so which thread runs a
  // cycle is a best-effort race.
  GC_TEST_ENV(E);
  auto &C = *E.Ctrl;
  std::atomic<int> Cycles{0}, Depth{0};
  std::atomic<bool> Owned{false}, Stop{false};
  GC::Allocator::Hooks H;
  H.PreCycle = [&] {
    EXPECT_FALSE(Owned.load());
    EXPECT_EQ(++Depth, 1);
    if (++Cycles % 3 != 0) {
      C.requestCycle();
    }
  };
  H.SweepPause = [&] { --Depth; };
  E.alloc().setHooks(std::move(H));
  std::thread Other([&] {
    std::vector<ValVariant> Stack;
    const auto R = C.registerStack(Stack);
    while (!Stop.load()) {
      C.gcSafepoint();
      std::this_thread::yield();
    }
  });
  ThreadGuard Guard(Other, &Stop);
  {
    std::vector<ValVariant> Stack;
    const auto R = C.registerStack(Stack);
    for (int Run = 0; Run < 20; ++Run) {
      RefVariant Dead;
      const int Before = Cycles.load();
      {
        // The last cycle of the run before can still free objects until the
        // window starts.
        const auto Window =
            GC::ExclusiveWindow::enter(C, GC::ExclusiveState::HostReader);
        ASSERT_TRUE(Window);
        Dead = newNode(E, 1);
        Owned.store(true);
        C.requestCycle();
        C.gcSafepoint();
        EXPECT_TRUE(C.isCycleRequested());
        EXPECT_TRUE(E.isLive(Dead));
        Owned.store(false);
      }
      // The other thread can run the cycle, and then this one polls.
      waitFor([&] {
        C.gcSafepoint();
        return Cycles.load() >= Before + 3;
      });
      EXPECT_FALSE(E.isLive(Dead));
    }
  }
  Guard.finish();
  E.alloc().setHooks({});
}

TEST(GCAllocatorTest, DriverScopeDefersCycle) {
  // Test a request while the thread is in a driver scope. Its windows and its
  // safepoints run no cycle and wake no worker. The end of the outermost scope
  // runs one cycle.
  GC_TEST_ENV(E);
  auto &C = *E.Ctrl;
  forEachWorkerMode([&](bool Workers) {
    if (Workers) {
      ASSERT_TRUE(C.tryStartWorkers(true));
    }
    std::vector<ValVariant> Stack;
    const auto R = C.registerStack(Stack);
    const auto Dead = newNode(E, 1);
    const uint64_t Seq = E.alloc().getPhase().Seq;
    {
      const GC::DriverScope Outer(C);
      for (const auto State :
           {GC::ExclusiveState::HostReader, GC::ExclusiveState::Grow,
            GC::ExclusiveState::Stopping}) {
        {
          const GC::DriverScope Inner(C);
          const auto Window = GC::ExclusiveWindow::enter(C, State);
          ASSERT_TRUE(Window);
          C.requestCycle();
        }
        C.gcSafepoint();
        letOthersRun();
        EXPECT_TRUE(C.isCycleRequested());
        EXPECT_EQ(E.alloc().getPhase().Seq, Seq);
        EXPECT_TRUE(E.isLive(Dead));
      }
    }
    EXPECT_FALSE(C.isCycleRequested());
    EXPECT_EQ(E.alloc().getPhase().Seq, Seq + 1);
    EXPECT_FALSE(E.isLive(Dead));

    // With no request, the end of a scope runs no cycle.
    {
      const GC::DriverScope Scope(C);
    }
    EXPECT_EQ(E.alloc().getPhase().Seq, Seq + 1);
  });
}

TEST(GCAllocatorTest, DriverScopeLeavesOthers) {
  // Test that a driver scope defers only the requested cycles of its thread.
  // Another thread runs one, and a synchronous collection works in the scope.
  GC_TEST_ENV(E);
  auto &C = *E.Ctrl;
  const GC::DriverScope Scope(C);
  const auto First = newNode(E, 1);
  C.requestCycle();
  std::thread([&] {
    std::vector<ValVariant> Stack;
    const auto R = C.registerStack(Stack);
    C.gcSafepoint();
  }).join();
  EXPECT_FALSE(C.isCycleRequested());
  EXPECT_FALSE(E.isLive(First));

  const auto Second = newNode(E, 2);
  EXPECT_TRUE(C.collect());
  EXPECT_FALSE(E.isLive(Second));
}

TEST(GCAllocatorTest, WorkerDrivesRequestedCycle) {
  // Test a request that no mutator can serve. With workers, the release of the
  // token wakes one, and without them the request stays for the next poll.
  GC_TEST_ENV(E);
  auto &C = *E.Ctrl;
  const auto RequestInWindow = [&] {
    const auto Window =
        GC::ExclusiveWindow::enter(C, GC::ExclusiveState::HostReader);
    EXPECT_TRUE(Window);
    C.requestCycle();
  };
  const auto Dead = newNode(E, 1);
  RequestInWindow();
  EXPECT_TRUE(C.isCycleRequested());
  EXPECT_TRUE(E.isLive(Dead));
  {
    std::vector<ValVariant> Stack;
    const auto R = C.registerStack(Stack);
    C.gcSafepoint();
  }
  EXPECT_FALSE(C.isCycleRequested());
  EXPECT_FALSE(E.isLive(Dead));

  ASSERT_TRUE(C.tryStartWorkers(true));
  for (int Run = 0; Run < 20; ++Run) {
    const auto Next = newNode(E, 1);
    uint64_t Last = E.alloc().getPhase().Seq + 1;
    if (Run % 2 == 0) {
      RequestInWindow();
    } else {
      // A synchronous cycle leaves the request to a worker.
      ++Last;
      C.requestCycle();
      EXPECT_TRUE(C.collect());
    }
    waitFor([&] {
      const auto Now = E.alloc().getPhase();
      return Now.Seq == Last && Now.Current == GC::Phase::Idle;
    });
    EXPECT_FALSE(C.isCycleRequested());
    EXPECT_FALSE(E.isLive(Next));
  }
}

TEST(GCAllocatorTest, MutatorsRaceCycles) {
  // Test cycles against threads that allocate, load, store, poll, and call host
  // code. Each thread checks every object that it reaches. Best-effort race.
  forEachWorkerMode([](bool Workers) {
    GC_TEST_ENV(E);
    ASSERT_TRUE(!Workers || E.Ctrl->tryStartWorkers(true));
    auto &C = *E.Ctrl;
    auto &A = E.alloc();
    constexpr uint32_t kShared = 8;
    constexpr int kMutators = 3;
    constexpr uint32_t kOps = 2000;
    A.setHeapLimit(2000 * kNodeSize);
    std::vector<ValVariant> Stack;
    const auto R = C.registerStack(Stack);
    const auto Shared = newArray(E, kAnyRef, std::vector<uint64_t>(kShared, 0));
    Stack.push_back(makeCleanVal(Shared));
    uint64_t *const Elems = getElem(E, Shared, 0);

    std::atomic<int> Active{kMutators};
    std::vector<std::thread> Threads;
    for (int I = 0; I < kMutators; ++I) {
      Threads.emplace_back([&, Rand = uint32_t(I + 1)]() mutable {
        const auto Next = [&Rand](uint32_t Bound) {
          Rand = Rand * 1664525U + 1013904223U;
          return (Rand >> 16) % Bound;
        };
        const auto Load = [](uint64_t *Slot) {
          return RefVariant::makeStruct(Runtime::RefSlot::loadAcquire(Slot));
        };
        std::vector<ValVariant> Own(4, makeCleanVal(RefVariant()));
        const auto OwnR = C.registerStack(Own);
        for (uint32_t Op = 0; Op < kOps; ++Op) {
          auto &Local = Own[Next(4)];
          uint64_t *const Slot = Elems + Next(kShared);
          switch (Next(8)) {
          case 0:
          case 1:
          case 2: {
            const auto Node = newNode(E, 0x5A5A, Local.get<RefVariant>());
            EXPECT_FALSE(Node.isNull());
            Local = makeCleanVal(Node);
            break;
          }
          case 3:
            A.storeRef(Slot, Local.get<RefVariant>());
            break;
          case 4:
            Local = makeCleanVal(Load(Slot));
            break;
          case 5: {
            // Cut a list, so that the heap never fills up with reached objects.
            auto Node = Local.get<RefVariant>();
            for (int N = 0; N < 8 && !Node.isNull(); ++N) {
              ASSERT_TRUE(E.isLive(Node));
              ASSERT_EQ(getValue(E, Node), 0x5A5AU);
              if (N == 7) {
                A.storeRef(getNext(E, Node), {});
              }
              Node = Load(getNext(E, Node));
            }
            break;
          }
          case 6: {
            const GC::NativeScope Native(C);
            std::this_thread::yield();
            break;
          }
          default:
            if (Next(16) == 0) {
              C.requestCycle();
            }
            break;
          }
          C.gcSafepoint();
        }
        --Active;
      });
    }
    while (Active.load() > 0) {
      EXPECT_TRUE(C.collect());
      const GC::NativeScope Native(C);
      letOthersRun();
    }
    {
      const GC::NativeScope Native(C);
      for (auto &T : Threads) {
        T.join();
      }
    }
    Stack.clear();
    EXPECT_TRUE(C.collect());
    EXPECT_EQ(A.getLiveBytes(), 0U);
  });
}

TEST(GCAllocatorTest, StaleBoxRacesCycles) {
  // Test a released box while cycles scan its word and another thread decodes
  // it. The word gives the host pointer or null. Best-effort race.
  forEachHeapMode([](Runtime::HeapMode Mode) {
    Env E(Mode);
    ASSERT_TRUE(E.Ctrl);
    std::vector<ValVariant> Stack;
    const auto R = E.Ctrl->registerStack(Stack);
    const auto Holder = newArray(E, kAnyRef, {0});
    Stack.push_back(makeCleanVal(Holder));
    uint64_t *const Elem = getElem(E, Holder, 0);
    int Hosts[2] = {};
    std::atomic<bool> Stop{false};
    std::atomic<int> Reads{0};
    std::thread Reader([&] {
      while (!Stop.load()) {
        const uint64_t Word = Runtime::RefSlot::loadAcquire(Elem);
        const void *const Host = E.Heap->getExternHost(Word);
        EXPECT_TRUE(Host == nullptr || Host == &Hosts[0]);
        ++Reads;
      }
    });
    std::thread Collector([&] {
      while (!Stop.load()) {
        EXPECT_TRUE(E.Ctrl->collect());
      }
    });
    for (int I = 0; I < 2000 || Reads.load() < 2000; ++I) {
      const auto Box = E.Heap->boxExtern(&Hosts[0]);
      EXPECT_TRUE(Box);
      const uint64_t Word = Box.value_or(0);
      E.alloc().storeRef(Elem, RefVariant::makeStruct(Word));
      EXPECT_EQ(E.Heap->getExternHost(Word), &Hosts[0]);
      E.Heap->unboxExtern(&Hosts[0]);
      // Another host pointer takes the slot, and the stale word stays null.
      EXPECT_TRUE(E.Heap->boxExtern(&Hosts[1]));
      EXPECT_EQ(E.Heap->getExternHost(Word), nullptr);
      E.Heap->unboxExtern(&Hosts[1]);
      E.Ctrl->gcSafepoint();
    }
    Stop.store(true);
    {
      const GC::NativeScope Native(*E.Ctrl);
      Reader.join();
      Collector.join();
    }
  });
}

TEST(GCAllocatorTest, ContainerPredicate) {
  // Test which value types can hold a struct or an array. A typed reference
  // counts by its canonical type, and its local index does not matter.
  const auto &Types = Runtime::CanonicalTypeTable::getGlobal();
  const auto Check = [&Types](const ValType &Type, uint32_t Id, bool Holds) {
    EXPECT_EQ(Runtime::canHoldObject(Type, Types, Id), Holds)
        << static_cast<int>(Type.getCode()) << ' '
        << static_cast<int>(Type.getHeapTypeCode());
  };
  for (const auto Code : {TypeCode::I32, TypeCode::I64, TypeCode::F32,
                          TypeCode::F64, TypeCode::V128}) {
    Check(ValType(Code), 0, false);
  }
  const AST::SubType Func{AST::FunctionType()};
  const uint32_t FuncId = registerType(Func);
  const uint32_t ArrayId = getArrayType(ValType(TypeCode::I32));
  for (const auto Null : {TypeCode::Ref, TypeCode::RefNull}) {
    for (const auto Heap :
         {TypeCode::AnyRef, TypeCode::EqRef, TypeCode::StructRef,
          TypeCode::ArrayRef, TypeCode::ExternRef}) {
      Check(ValType(Null, Heap), 0, true);
    }
    for (const auto Heap :
         {TypeCode::I31Ref, TypeCode::FuncRef, TypeCode::ExnRef,
          TypeCode::NullRef, TypeCode::NullFuncRef, TypeCode::NullExternRef,
          TypeCode::NullExnRef}) {
      Check(ValType(Null, Heap), 0, false);
    }
    Check(ValType(Null, 0U), getNodeType(), true);
    Check(ValType(Null, 0U), ArrayId, true);
    Check(ValType(Null, 0U), FuncId, false);
  }

  // The record keeps the result, and only a container that can hold an object
  // registers.
  TableInstance Objects(kAnyTable);
  EXPECT_TRUE(Objects.getContainerRecord().scansObjects());
  EXPECT_TRUE(Objects.getContainerRecord().isRegistered());
  TableInstance Funcs(AST::TableType(TypeCode::FuncRef, 1));
  EXPECT_FALSE(Funcs.getContainerRecord().scansObjects());
  EXPECT_FALSE(Funcs.getContainerRecord().isRegistered());
  GlobalInstance Number(AST::GlobalType(ValType(TypeCode::I32), ValMut::Const),
                        uint32_t(1));
  EXPECT_FALSE(Number.getContainerRecord().scansObjects());
  EXPECT_FALSE(Number.getContainerRecord().isRegistered());
}

TEST(GCAllocatorTest, ContainersAreRoots) {
  // Test that a cycle keeps the references of the registered containers, and
  // frees them after the container is gone.
  //
  //   1.  An entry of a table.
  //   2.  The initial value of a table with no such entry.
  //   3.  The value of a global.
  //   4.  A reference of an element segment.
  GC_TEST_ENV(E);
  const auto Dead = newNode(E, 0);
  std::array<RefVariant, 4> Nodes;
  for (auto &Node : Nodes) {
    Node = newNode(E, 1);
  }
  {
    const ModuleInstance Mod("m");
    TableInstance Entry(kAnyTable);
    TableInstance Init(kAnyTable, Nodes[1]);
    GlobalInstance Glob(kAnyGlobal, makeCleanVal(Nodes[2]));
    ElementInstance Elem(&Mod, 0, kAnyRef,
                         Span<const RefVariant>(&Nodes[3], 1));
    ASSERT_TRUE(Entry.setRefAddr(0, Nodes[0]));
    ASSERT_TRUE(Init.setRefAddr(0, {}));
    for (auto *R : {&Entry.getContainerRecord(), &Init.getContainerRecord(),
                    &Glob.getContainerRecord(), &Elem.getContainerRecord()}) {
      moveTo(E, *R);
      EXPECT_TRUE(R->isRegistered());
    }
    for (int Cycle = 0; Cycle < 2; ++Cycle) {
      EXPECT_TRUE(E.Ctrl->collect());
      for (const auto &Node : Nodes) {
        EXPECT_TRUE(E.isLive(Node));
      }
    }
    EXPECT_FALSE(E.isLive(Dead));
  }
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
}

TEST(GCAllocatorTest, TypedContainerWithoutOwner) {
  // Test a table and a global with a typed reference and no module that tells
  // what the type index means. Each one registers and keeps its struct.
  GC_TEST_ENV(E);
  const ValType Typed(TypeCode::RefNull, 0U);
  const auto InTable = newNode(E, 1);
  const auto InGlobal = newNode(E, 2);
  {
    TableInstance Tab(AST::TableType(Typed, 1));
    GlobalInstance Glob(AST::GlobalType(Typed, ValMut::Var),
                        makeCleanVal(InGlobal));
    ASSERT_TRUE(Tab.setRefAddr(0, InTable));
    for (auto *R : {&Tab.getContainerRecord(), &Glob.getContainerRecord()}) {
      EXPECT_EQ(R->getOwner(), nullptr);
      EXPECT_TRUE(R->scansObjects());
      ASSERT_TRUE(R->isRegistered());
      moveTo(E, *R);
    }
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_TRUE(E.isLive(InTable));
    EXPECT_TRUE(E.isLive(InGlobal));
  }
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
}

TEST(GCAllocatorTest, RegisterDuringMarking) {
  // Test that a container that registers after the roots were taken keeps its
  // initial references. No root has them when the cycle starts, so only the
  // registration can mark them.
  GC_TEST_ENV(E);
  const auto InTable = newNode(E, 1);
  const auto InGlobal = newNode(E, 2);
  const auto Dead = newNode(E, 3);
  std::optional<TableInstance> Tab;
  std::optional<GlobalInstance> Glob;
  collectWithPause(E, &GC::Allocator::Hooks::PreTerminationCAS, [&] {
    Tab.emplace(kAnyTable, InTable);
    Glob.emplace(kAnyGlobal, makeCleanVal(InGlobal));
    moveTo(E, Tab->getContainerRecord());
    moveTo(E, Glob->getContainerRecord());
  });
  EXPECT_TRUE(E.isLive(InTable));
  EXPECT_TRUE(E.isLive(InGlobal));
  EXPECT_FALSE(E.isLive(Dead));
  Tab.reset();
  Glob.reset();
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
}

TEST(GCAllocatorTest, UnregisterAtTermination) {
  // Test a container that unregisters at the termination check before the cycle
  // visited it. Its entry gets the reference after the registration, so only
  // the unregistration can mark it. The entry lock of another thread holds the
  // unregistration, and the cycle must not sweep meanwhile.
  forEachWorkerMode([](bool Workers) {
    GC_TEST_ENV(E);
    ASSERT_TRUE(!Workers || E.Ctrl->tryStartWorkers(true));
    const auto Entry = newNode(E, 1);
    const auto Init = newNode(E, 2);
    const auto Dead = newNode(E, 3);
    TableInstance Tab(kAnyTable, Init);
    auto &R = Tab.getContainerRecord();
    RefHeap::getGlobal()->getController()->getAllocator().unregisterContainer(
        R);

    std::atomic<bool> Locked{false}, Closed{false}, Unlocked{false};
    std::thread Holder([&] {
      const auto Entries = R.lockExclusive();
      Locked.store(true);
      waitFor([&] { return Closed.load(); });
      letOthersRun();
      EXPECT_EQ(E.alloc().getPhase().Current, GC::Phase::Marking);
      Unlocked.store(true);
    });
    waitFor([&] { return Locked.load(); });
    std::thread Owner;
    GC::Allocator::Hooks H;
    H.PreTerminationCAS = [&] {
      if (!Owner.joinable()) {
        E.alloc().registerContainer(R, nullptr);
        EXPECT_TRUE(Tab.setRefAddr(0, Entry));
        Owner = std::thread([&] { E.alloc().unregisterContainer(R); });
        waitFor([&] { return !R.isRegistered(); });
        Closed.store(true);
      }
    };
    H.SweepPause = [&] { EXPECT_TRUE(Unlocked.load()); };
    E.alloc().setHooks(std::move(H));
    EXPECT_TRUE(E.Ctrl->collect());
    E.alloc().setHooks({});
    Owner.join();
    Holder.join();
    EXPECT_TRUE(E.isLive(Entry));
    EXPECT_TRUE(E.isLive(Init));
    EXPECT_FALSE(E.isLive(Dead));

    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
  });
}

TEST(GCAllocatorTest, AdoptAtTermination) {
  // Test that an adoption marks the references of a container that the cycle
  // did not visit, sets the owner, and keeps the container registered.
  GC_TEST_ENV(E);
  const ModuleInstance Mod("m");
  const auto Kept = newNode(E, 1);
  const auto Dead = newNode(E, 2);
  TableInstance Tab(kAnyTable);
  auto &R = Tab.getContainerRecord();
  collectWithPause(E, &GC::Allocator::Hooks::PreTerminationCAS, [&] {
    moveTo(E, R);
    EXPECT_TRUE(Tab.setRefAddr(0, Kept));
    EXPECT_EQ(Tab.getModule(), nullptr);
    E.alloc().adoptContainer(R, Mod);
  });
  EXPECT_EQ(Tab.getModule(), &Mod);
  EXPECT_TRUE(R.isRegistered());
  EXPECT_TRUE(E.isLive(Kept));
  EXPECT_FALSE(E.isLive(Dead));
  E.alloc().unregisterContainer(R);
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
}

TEST(GCAllocatorTest, UnregisterDuringRootScan) {
  // Test a thread outside the collector that moves a reference to a container
  // that the cycle visited, and then unregisters the one that it did not. The
  // entry lock of a segment between the two holds the cycle. Best-effort race:
  // the cycle can reach the first container after the move.
  GC_TEST_ENV(E);
  const auto Kept = newNode(E, 1);
  const auto Dead = newNode(E, 2);
  const ModuleInstance Mod("m");
  TableInstance Last(kAnyTable);
  ElementInstance Middle(&Mod, 0, kAnyRef, {});
  TableInstance First(kAnyTable);
  ASSERT_TRUE(Last.setRefAddr(0, Kept));
  for (auto *R : {&Last.getContainerRecord(), &Middle.getContainerRecord(),
                  &First.getContainerRecord()}) {
    moveTo(E, *R);
  }
  auto Entries = Middle.getContainerRecord().lockExclusive();
  std::thread Driver([&] { EXPECT_TRUE(E.Ctrl->collect()); });
  waitFor([&] { return E.alloc().getPhase().Current == GC::Phase::Marking; });
  letOthersRun();
  Runtime::RefSlot::exchange(Runtime::RefSlot::word((*First.getDataAddr())[0]),
                             Kept.getOffset());
  E.alloc().unregisterContainer(Last.getContainerRecord());
  EXPECT_EQ(E.alloc().getPhase().Current, GC::Phase::Marking);
  Entries.unlock();
  Driver.join();
  EXPECT_TRUE(E.isLive(Kept));
  EXPECT_FALSE(E.isLive(Dead));
  E.alloc().unregisterContainer(First.getContainerRecord());
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
}

TEST(GCAllocatorTest, UnregisterWaitsForVisit) {
  // Test that an unregistration returns only after the cycle left the
  // container. The entry lock holds the cycle inside of it. Best-effort race:
  // if the unregistration comes first, it waits for the entry lock itself.
  GC_TEST_ENV(E);
  const ModuleInstance Mod("m");
  const auto Node = newNode(E, 1);
  ElementInstance Elem(&Mod, 0, kAnyRef, Span<const RefVariant>(&Node, 1));
  auto &R = Elem.getContainerRecord();
  moveTo(E, R);
  auto Entries = R.lockExclusive();
  std::thread Driver([&] { EXPECT_TRUE(E.Ctrl->collect()); });
  waitFor([&] { return E.alloc().getPhase().Current == GC::Phase::Marking; });
  letOthersRun();
  std::atomic<bool> Done{false};
  std::thread Owner([&] {
    E.alloc().unregisterContainer(R);
    Done.store(true);
  });
  waitFor([&] { return !R.isRegistered(); });
  letOthersRun();
  EXPECT_FALSE(Done.load());
  Entries.unlock();
  Owner.join();
  Driver.join();
  EXPECT_TRUE(E.isLive(Node));
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
}

TEST(GCAllocatorTest, UnregisterRacesSweepSwitch) {
  // Test threads that register containers, move a reference between them in a
  // NativeScope, and unregister them, while cycles run. Best-effort race: it
  // seldom hits the switch to the sweep, so a lost shade can stay unseen here.
  // UnregisterAtTermination tests that shade.
  forEachWorkerMode([](bool Workers) {
    GC_TEST_ENV(E);
    ASSERT_TRUE(!Workers || E.Ctrl->tryStartWorkers(true));
    constexpr uint32_t kThreads = 4;
    constexpr uint32_t kRounds = 200;
    auto &A = E.alloc();
    std::atomic<uint32_t> Active{kThreads};
    std::vector<std::thread> Threads;
    for (uint32_t T = 0; T < kThreads; ++T) {
      Threads.emplace_back([&, T] {
        const cxx20::scope_exit Leave([&Active]() noexcept { --Active; });
        std::vector<ValVariant> Stack;
        const auto Reg = E.Ctrl->registerStack(Stack);
        for (uint32_t I = 0; I < kRounds; ++I) {
          const uint32_t Value = T * kRounds + I;
          std::optional<TableInstance> Source;
          Source.emplace(kAnyTable);
          TableInstance Target(kAnyTable);
          moveTo(E, Source->getContainerRecord());
          moveTo(E, Target.getContainerRecord());
          const auto Node = newNode(E, Value);
          ASSERT_FALSE(Node.isNull());
          ASSERT_TRUE(Source->setRefAddr(0, Node));
          E.Ctrl->gcSafepoint();
          {
            const GC::NativeScope Native(*E.Ctrl);
            // The entry was null, so the store needs no barrier.
            Runtime::RefSlot::exchange(
                Runtime::RefSlot::word((*Target.getDataAddr())[0]),
                Node.getOffset());
            Source.reset();
          }
          E.Ctrl->gcSafepoint();
          ASSERT_TRUE(E.isLive(Node));
          ASSERT_EQ(getValue(E, Node), Value);
        }
      });
    }
    while (Active.load() > 0) {
      EXPECT_TRUE(E.Ctrl->collect());
    }
    for (auto &T : Threads) {
      T.join();
    }
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_EQ(A.getLiveBytes(), 0U);
  });
}

const AST::TableType kGrowTable(kAnyRef, 1, 4096);

TEST(GCAllocatorTest, AutoCollectWaitsForInterval) {
  // Test the timer of the cycles. No cycle starts before the interval ends, and
  // one starts after it. Each cycle starts a new interval. On a slow host, an
  // interval can end before a check that needs it, which then checks nothing.
  using Clock = std::chrono::steady_clock;
  auto Start = Clock::now();
  GC_TEST_ENV(E);
  uint32_t Cycles = 0;
  GC::Allocator::Hooks H;
  H.PreCycle = [&] { ++Cycles; };
  E.alloc().setHooks(std::move(H));
  const auto Wait = [] {
    std::this_thread::sleep_for(GC::Controller::AutoGCInterval +
                                std::chrono::milliseconds(1));
  };
  // The present interval started after `Start`.
  const auto CollectEarly = [&] {
    const uint32_t Before = Cycles;
    E.Ctrl->autoCollect();
    if (Clock::now() - Start < GC::Controller::AutoGCInterval) {
      EXPECT_EQ(Cycles, Before);
    }
  };
  std::vector<ValVariant> Stack;
  const auto Reg = E.Ctrl->registerStack(Stack);
  const auto Dead = newNode(E, 1);

  CollectEarly();
  EXPECT_EQ(E.isLive(Dead), Cycles == 0);
  Wait();
  uint32_t Before = Cycles;
  {
    // The owner of the exclusive token runs no cycle, and another thread does
    // not wait for it.
    const auto Window =
        GC::ExclusiveWindow::enter(*E.Ctrl, GC::ExclusiveState::Collect);
    ASSERT_TRUE(Window);
    E.Ctrl->autoCollect();
    std::thread([&] {
      std::vector<ValVariant> Other;
      const auto OtherReg = E.Ctrl->registerStack(Other);
      E.Ctrl->autoCollect();
    }).join();
  }
  {
    const GC::NativeScope Native(*E.Ctrl);
    E.Ctrl->autoCollect();
  }
  EXPECT_EQ(Cycles, Before);
  E.Ctrl->requestCycle();
  Start = Clock::now();
  E.Ctrl->autoCollect();
  EXPECT_EQ(Cycles, Before + 1);
  EXPECT_FALSE(E.isLive(Dead));
  EXPECT_FALSE(E.Ctrl->isCycleRequested());
  CollectEarly();

  Wait();
  Before = Cycles;
  Start = Clock::now();
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_EQ(Cycles, Before + 1);
  CollectEarly();
}

TEST(GCAllocatorTest, GrowTableAmongCollectCalls) {
  // Test a thread that grows a table while another one calls `collect` in a
  // loop. The first cycle waits until the grower asked for the exclusive token.
  // The grower then gets it before the calls that come later.
  GC_TEST_ENV(E);
  constexpr uint32_t kMaxCycles = 1000;
  TableInstance Tab(kGrowTable);
  moveTo(E, Tab.getContainerRecord());
  std::atomic<bool> First{false}, Done{false};
  uint32_t Cycles = 0, Late = 0;
  GC::Allocator::Hooks H;
  H.PreCycle = [&] {
    if (++Cycles == 1) {
      First.store(true);
      waitFor([&] { return GCAccess::hasTokenWaiter(*E.Ctrl); });
    } else if (Tab.getSize() == 1) {
      ++Late;
    }
  };
  E.alloc().setHooks(std::move(H));
  std::thread Grower([&] {
    std::vector<ValVariant> Stack;
    const auto Reg = E.Ctrl->registerStack(Stack);
    {
      const GC::NativeScope Native(*E.Ctrl);
      waitFor([&] { return First.load(); });
    }
    EXPECT_EQ(Tab.growTable(1, RefVariant::makeI31(1)), 1U);
    Done.store(true);
  });
  while (!Done.load() && Cycles < kMaxCycles) {
    EXPECT_TRUE(E.Ctrl->collect());
  }
  Grower.join();
  EXPECT_EQ(Tab.getSize(), 2U);
  EXPECT_EQ(Late, 0U);
}

TEST(GCAllocatorTest, GrowTableReturnsOldSize) {
  // Test two threads that grow one table. Each grow gets its own entry, which
  // has the value of its thread. Best-effort race.
  GC_TEST_ENV(E);
  constexpr uint32_t kThreads = 2;
  constexpr uint32_t kGrows = 1000;
  TableInstance Tab(kGrowTable);
  const auto *const SizePtr = Tab.getSizePtr();
  auto *const *const DataPtr = Tab.getDataAddr();
  moveTo(E, Tab.getContainerRecord());
  std::array<std::vector<uint64_t>, kThreads> Olds;
  std::vector<std::thread> Threads;
  for (uint32_t T = 0; T < kThreads; ++T) {
    Threads.emplace_back([&, T] {
      std::vector<ValVariant> Stack;
      const auto Reg = E.Ctrl->registerStack(Stack);
      for (uint32_t I = 0; I < kGrows; ++I) {
        const auto Old = Tab.growTable(1, RefVariant::makeI31(T));
        ASSERT_TRUE(Old);
        Olds[T].push_back(*Old);
        E.Ctrl->gcSafepoint();
      }
    });
  }
  for (auto &T : Threads) {
    T.join();
  }
  ASSERT_EQ(Tab.getSize(), 1 + kThreads * kGrows);
  EXPECT_EQ(*SizePtr, Tab.getSize());
  EXPECT_EQ(Tab.getDataAddr(), DataPtr);
  EXPECT_TRUE(Tab.getRefAddr(0)->isNull());
  std::vector<bool> Seen(Tab.getSize(), false);
  for (uint32_t T = 0; T < kThreads; ++T) {
    for (const uint64_t Old : Olds[T]) {
      ASSERT_LT(Old, Seen.size());
      EXPECT_FALSE(Seen[Old]);
      Seen[Old] = true;
      EXPECT_EQ(Tab.getRefAddr(Old)->getI31(), T);
    }
  }
  E.alloc().unregisterContainer(Tab.getContainerRecord());
}

TEST(GCAllocatorTest, GrowTableOverLimit) {
  // Test the grows that need no exclusive token, which another thread holds.
  //
  //   1.  A grow past the maximum of the type.
  //   2.  A grow past the configured limit.
  //   3.  A grow with a buffer that cannot exist.
  //   4.  A grow by zero, which returns the size.
  GC_TEST_ENV(E);
  std::atomic<bool> Locked{false}, Done{false};
  std::thread Holder([&] {
    const auto Window =
        GC::ExclusiveWindow::enter(*E.Ctrl, GC::ExclusiveState::HostReader);
    EXPECT_TRUE(Window);
    Locked.store(true);
    waitFor([&] { return Done.load(); });
  });
  waitFor([&] { return Locked.load(); });
  const auto Check = [&E](TableInstance &Tab, uint64_t Count,
                          ErrCode::Value Code) {
    moveTo(E, Tab.getContainerRecord());
    const uint64_t Size = Tab.getSize();
    const auto *const Data = Tab.getDataPtr();
    const auto Res = Tab.growTable(Count, RefVariant::makeI31(1));
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), Code);
    EXPECT_EQ(Tab.growTable(0, {}), Size);
    EXPECT_EQ(Tab.getSize(), Size);
    EXPECT_EQ(Tab.getDataPtr(), Data);
    E.alloc().unregisterContainer(Tab.getContainerRecord());
  };
  TableInstance Max(AST::TableType(kAnyRef, 2, 4));
  Check(Max, 3, ErrCode::Value::TableOutOfBounds);
  TableInstance Limited(kAnyTable, 3);
  Check(Limited, 3, ErrCode::Value::TableOutOfBounds);
  TableInstance Wide(AST::TableType(kAnyRef, AST::Limit(1, true)));
  Check(Wide, UINT64_MAX / 2, ErrCode::Value::AllocationFailed);
  Done.store(true);
  Holder.join();
}

TEST(GCAllocatorTest, GrowTableKeepsBuffer) {
  // Test a grow, a shrink that keeps the buffer, and a grow into the room that
  // it left. The new entries have the value of the last grow.
  GC_TEST_ENV(E);
  TableInstance Tab(kGrowTable);
  moveTo(E, Tab.getContainerRecord());
  EXPECT_EQ(Tab.growTable(7, RefVariant::makeI31(1)), 1U);
  const auto *const Data = Tab.getDataPtr();
  {
    const auto Window =
        GC::ExclusiveWindow::enter(*E.Ctrl, GC::ExclusiveState::Grow);
    ASSERT_TRUE(Window);
    Tab.shrinkTableHeld(*Window, 2);
  }
  EXPECT_EQ(Tab.getSize(), 2U);
  EXPECT_EQ(*Tab.getSizePtr(), 2U);
  EXPECT_EQ(Tab.growTable(6, RefVariant::makeI31(2)), 2U);
  EXPECT_EQ(Tab.getDataPtr(), Data);
  EXPECT_TRUE(Tab.getRefAddr(0)->isNull());
  for (uint64_t I = 1; I < 8; ++I) {
    EXPECT_EQ(Tab.getRefAddr(I)->getI31(), I < 2 ? 1U : 2U);
  }
  E.alloc().unregisterContainer(Tab.getContainerRecord());

  // A table that holds no object uses the controller of the process.
  TableInstance Funcs(AST::TableType(TypeCode::FuncRef, 1));
  EXPECT_EQ(Funcs.growTable(1, {}), 1U);
  EXPECT_EQ(Funcs.getSize(), 2U);
}

TEST(GCAllocatorTest, GrowTableRacesShrink) {
  // Test a grow that needs a buffer while another thread shrinks the table. If
  // the shrink comes first, the new entries start at the lower size.
  // Best-effort race.
  GC_TEST_ENV(E);
  for (uint32_t Round = 0; Round < 200; ++Round) {
    const auto Val = RefVariant::makeI31(Round + 1);
    TableInstance Tab(AST::TableType(kAnyRef, 8));
    moveTo(E, Tab.getContainerRecord());
    std::atomic<uint32_t> Ready{0};
    const auto Meet = [&] {
      ++Ready;
      waitFor([&] { return Ready.load() == 2; });
    };
    uint64_t Old = 0;
    std::thread Grower([&] {
      std::vector<ValVariant> Stack;
      const auto Reg = E.Ctrl->registerStack(Stack);
      Meet();
      const auto Res = Tab.growTable(8, Val);
      ASSERT_TRUE(Res);
      Old = *Res;
    });
    ThreadGuard Guard(Grower);
    Meet();
    {
      const auto Window =
          GC::ExclusiveWindow::enter(*E.Ctrl, GC::ExclusiveState::Grow);
      ASSERT_TRUE(Window);
      Tab.shrinkTableHeld(*Window, 2);
    }
    Guard.finish();
    if (Old == 2) {
      ASSERT_EQ(Tab.getSize(), 10U);
    } else {
      ASSERT_EQ(Old, 8U);
      ASSERT_EQ(Tab.getSize(), 2U);
    }
    for (uint64_t I = 0; I < Tab.getSize(); ++I) {
      ASSERT_TRUE(Tab.getRefAddr(I)->isSameRef(I < 2 ? RefVariant() : Val));
    }
    E.alloc().unregisterContainer(Tab.getContainerRecord());
  }
}

TEST(GCAllocatorTest, GrowTableAfterShutdown) {
  // Test that a grow after the shutdown fails and changes nothing, also if the
  // buffer has room. A grow by zero returns the size.
  GC_TEST_ENV(E);
  TableInstance Tab(kGrowTable);
  moveTo(E, Tab.getContainerRecord());
  ASSERT_TRUE(Tab.growTable(2, RefVariant::makeI31(1)));
  {
    const auto Window =
        GC::ExclusiveWindow::enter(*E.Ctrl, GC::ExclusiveState::Grow);
    ASSERT_TRUE(Window);
    Tab.shrinkTableHeld(*Window, 2);
  }
  const auto *const Data = Tab.getDataPtr();
  E.Ctrl->shutdown();
  for (const uint64_t Count : {UINT64_C(1), UINT64_C(1000)}) {
    EXPECT_FALSE(Tab.growTable(Count, {}));
  }
  EXPECT_EQ(Tab.growTable(0, {}), 2U);
  EXPECT_EQ(Tab.getSize(), 2U);
  EXPECT_EQ(Tab.getDataPtr(), Data);
  EXPECT_EQ(Tab.getRefAddr(1)->getI31(), 1U);
  E.alloc().unregisterContainer(Tab.getContainerRecord());
}

TEST(GCAllocatorTest, ExchangeShadesOldEntry) {
  // Test an exchange while a cycle marks. The reference that it replaces came
  // to the table after the cycle took the roots, so only the exchange marks it.
  GC_TEST_ENV(E);
  TableInstance Tab(kAnyTable);
  moveTo(E, Tab.getContainerRecord());
  const auto Old = newNode(E, 1);
  const auto Dead = newNode(E, 2);
  collectWithPause(E, &GC::Allocator::Hooks::PreTerminationCAS, [&] {
    Runtime::RefSlot::exchange(Runtime::RefSlot::word((*Tab.getDataAddr())[0]),
                               Old.getOffset());
    EXPECT_TRUE(Tab.setRefAddr(0, {}));
    const auto Res = Tab.setRefAddr(1, {});
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::TableOutOfBounds);
  });
  EXPECT_TRUE(E.isLive(Old));
  EXPECT_FALSE(E.isLive(Dead));

  // Outside of a cycle, the entry is the only root.
  const auto Kept = newNode(E, 3);
  EXPECT_TRUE(Tab.setRefAddr(0, Kept));
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_FALSE(E.isLive(Old));
  EXPECT_TRUE(E.isLive(Kept));
  E.alloc().unregisterContainer(Tab.getContainerRecord());
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
}

TEST(GCAllocatorTest, BulkStoresShadeOldEntries) {
  // Test a fill and a copy while a cycle marks. The references that they
  // replace came to the table after the cycle took the roots, so only the bulk
  // stores mark them.
  GC_TEST_ENV(E);
  TableInstance Tab(AST::TableType(kAnyRef, 4));
  moveTo(E, Tab.getContainerRecord());
  std::array<RefVariant, 4> Olds;
  for (auto &Old : Olds) {
    Old = newNode(E, 1);
  }
  const auto Dead = newNode(E, 2);
  const std::array<RefVariant, 2> Nulls{};
  collectWithPause(E, &GC::Allocator::Hooks::PreTerminationCAS, [&] {
    for (uint32_t I = 0; I < Olds.size(); ++I) {
      Runtime::RefSlot::exchange(
          Runtime::RefSlot::word((*Tab.getDataAddr())[I]), Olds[I].getOffset());
    }
    EXPECT_TRUE(Tab.fillRefs({}, 0, 2));
    EXPECT_TRUE(Tab.setRefs(Nulls, 2, 0, 2));
  });
  for (const auto &Old : Olds) {
    EXPECT_TRUE(E.isLive(Old));
  }
  EXPECT_FALSE(E.isLive(Dead));

  // Outside of a cycle, nothing keeps them.
  EXPECT_TRUE(E.Ctrl->collect());
  for (const auto &Old : Olds) {
    EXPECT_FALSE(E.isLive(Old));
  }
  E.alloc().unregisterContainer(Tab.getContainerRecord());
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
}

TEST(GCAllocatorTest, GrowTableRacesCycles) {
  // Test a thread that grows and shrinks a table, one that exchanges entries,
  // and one that reads the table in a NativeScope, while cycles run. The only
  // root of a new struct is the operand, and then its entry. Best-effort race.
  forEachWorkerMode([](bool Workers) {
    GC_TEST_ENV(E);
    ASSERT_TRUE(!Workers || E.Ctrl->tryStartWorkers(true));
    constexpr uint32_t kRounds = 300;
    constexpr uint32_t kFixed = 4;
    TableInstance Tab(AST::TableType(kAnyRef, kFixed, 4096));
    moveTo(E, Tab.getContainerRecord());
    std::atomic<uint32_t> Active{2};
    std::thread Grower([&] {
      const cxx20::scope_exit Leave([&Active]() noexcept { --Active; });
      std::vector<ValVariant> Stack;
      const auto Reg = E.Ctrl->registerStack(Stack);
      for (uint32_t I = 0; I < kRounds; ++I) {
        const auto Node = newNode(E, I);
        ASSERT_FALSE(Node.isNull());
        Stack.assign(1, makeCleanVal(Node));
        const auto Old = Tab.growTable(1 + I % 7, Node);
        ASSERT_TRUE(Old);
        Stack.clear();
        E.Ctrl->gcSafepoint();
        for (uint64_t J = *Old; J < Tab.getSize(); ++J) {
          ASSERT_TRUE(Tab.getRefAddr(J)->isSameRef(Node));
        }
        ASSERT_TRUE(E.isLive(Node));
        ASSERT_EQ(getValue(E, Node), I);
        if (I % 50 == 49) {
          const auto Window =
              GC::ExclusiveWindow::enter(*E.Ctrl, GC::ExclusiveState::Grow);
          ASSERT_TRUE(Window);
          Tab.shrinkTableHeld(*Window, kFixed);
        }
      }
    });
    std::thread Exchanger([&] {
      const cxx20::scope_exit Leave([&Active]() noexcept { --Active; });
      std::vector<ValVariant> Stack;
      const auto Reg = E.Ctrl->registerStack(Stack);
      for (uint32_t I = 0; I < kRounds; ++I) {
        const auto Node = newNode(E, I);
        ASSERT_FALSE(Node.isNull());
        const auto Old = Tab.getRefAddr(I % kFixed);
        ASSERT_TRUE(Old);
        Stack.assign(1, makeCleanVal(*Old));
        ASSERT_TRUE(Tab.setRefAddr(I % kFixed, Node));
        E.Ctrl->gcSafepoint();
        ASSERT_TRUE(Tab.getRefAddr(I % kFixed)->isSameRef(Node));
        ASSERT_TRUE(E.isLive(Node));
        ASSERT_EQ(getValue(E, Node), I);
        ASSERT_TRUE(Old->isNull() || E.isLive(*Old));
      }
    });
    std::thread Reader([&] {
      std::vector<ValVariant> Stack;
      const auto Reg = E.Ctrl->registerStack(Stack);
      const GC::NativeScope Native(*E.Ctrl);
      while (Active.load() > 0) {
        const auto Entries = Tab.getContainerRecord().lockShared();
        for (uint64_t I = 0; I < Tab.getSize(); ++I) {
          const uint64_t Word = Runtime::RefSlot::loadAcquire(
              Runtime::RefSlot::word((*Tab.getDataAddr())[I]));
          ASSERT_TRUE(Word == 0 || RefHeap::isDataOffset(Word));
        }
      }
    });
    while (Active.load() > 0) {
      EXPECT_TRUE(E.Ctrl->collect());
    }
    Grower.join();
    Exchanger.join();
    Reader.join();
    E.alloc().unregisterContainer(Tab.getContainerRecord());
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
  });
}

TEST(GCAllocatorTest, PressureKeepsConstructorInputs) {
  // Test pressure cycles in the allocation of `struct.new` in guest code. Each
  // one keeps the operands of the constructor, and none marks the reserved
  // slot, so the structs are freed after the call.
  //
  //   1.  The interpreter, AOT code, and JIT code.
  // (module
  //   (type $Node (struct (field i32) (field (mut anyref))))
  //   (type $Pair (array (mut anyref)))
  //   (func (export "pressure") (param $n i32) (result i32)
  //     (local $i i32) (local $bad i32) (local $x (ref null $Node))
  //     (local $p (ref null $Pair))
  //     (block $done
  //       (loop $next
  //         (br_if $done (i32.ge_u (local.get $i) (local.get $n)))
  //         (drop (struct.new $Node (local.get $i) (ref.null any)))
  //         (local.set $x
  //           (struct.new $Node (local.get $i)
  //             (struct.new $Node (i32.add (local.get $i) (i32.const 1))
  //               (ref.null any))))
  //         (local.set $bad
  //           (i32.add (local.get $bad)
  //             (i32.ne
  //               (struct.get $Node 0
  //                 (ref.cast (ref $Node) (struct.get $Node 1 (local.get $x))))
  //               (i32.add (local.get $i) (i32.const 1)))))
  //         (local.set $p
  //           (array.new_fixed $Pair 2
  //             (struct.new $Node (i32.add (local.get $i) (i32.const 2))
  //               (ref.null any))
  //             (struct.new $Node (i32.add (local.get $i) (i32.const 3))
  //               (ref.null any))))
  //         (local.set $bad
  //           (i32.add (local.get $bad)
  //             (i32.ne
  //               (struct.get $Node 0
  //                 (ref.cast (ref $Node)
  //                   (array.get $Pair (local.get $p) (i32.const 0))))
  //               (i32.add (local.get $i) (i32.const 2)))))
  //         (local.set $i (i32.add (local.get $i) (i32.const 1)))
  //         (br $next)))
  //     (local.get $bad)))
  const std::array<Byte, 183> PressureWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0f, 0x03, 0x5f,
      0x02, 0x7f, 0x00, 0x6e, 0x01, 0x5e, 0x6e, 0x01, 0x60, 0x01, 0x7f, 0x01,
      0x7f, 0x03, 0x02, 0x01, 0x02, 0x07, 0x0c, 0x01, 0x08, 0x70, 0x72, 0x65,
      0x73, 0x73, 0x75, 0x72, 0x65, 0x00, 0x00, 0x0a, 0x89, 0x01, 0x01, 0x86,
      0x01, 0x03, 0x02, 0x7f, 0x01, 0x63, 0x00, 0x01, 0x63, 0x01, 0x02, 0x40,
      0x03, 0x40, 0x20, 0x01, 0x20, 0x00, 0x4f, 0x0d, 0x01, 0x20, 0x01, 0xd0,
      0x6e, 0xfb, 0x00, 0x00, 0x1a, 0x20, 0x01, 0x20, 0x01, 0x41, 0x01, 0x6a,
      0xd0, 0x6e, 0xfb, 0x00, 0x00, 0xfb, 0x00, 0x00, 0x21, 0x03, 0x20, 0x02,
      0x20, 0x03, 0xfb, 0x02, 0x00, 0x01, 0xfb, 0x16, 0x00, 0xfb, 0x02, 0x00,
      0x00, 0x20, 0x01, 0x41, 0x01, 0x6a, 0x47, 0x6a, 0x21, 0x02, 0x20, 0x01,
      0x41, 0x02, 0x6a, 0xd0, 0x6e, 0xfb, 0x00, 0x00, 0x20, 0x01, 0x41, 0x03,
      0x6a, 0xd0, 0x6e, 0xfb, 0x00, 0x00, 0xfb, 0x08, 0x01, 0x02, 0x21, 0x04,
      0x20, 0x02, 0x20, 0x04, 0x41, 0x00, 0xfb, 0x0b, 0x01, 0xfb, 0x16, 0x00,
      0xfb, 0x02, 0x00, 0x00, 0x20, 0x01, 0x41, 0x02, 0x6a, 0x47, 0x6a, 0x21,
      0x02, 0x20, 0x01, 0x41, 0x01, 0x6a, 0x21, 0x01, 0x0c, 0x00, 0x0b, 0x0b,
      0x20, 0x02, 0x0b};
  forEachEngine([&](Engine E) {
    GuestRunner R(E);
    ASSERT_NE(R.instantiate(PressureWasm), nullptr);
    auto &C = getProcessController();
    auto &A = C.getAllocator();
    EXPECT_TRUE(C.collect());
    const uint64_t Start = A.getLiveBytes();
    std::atomic<int> Cycles{0};
    GC::Allocator::Hooks H;
    H.PreCycle = [&] { ++Cycles; };
    A.setHooks(std::move(H));
    A.setHeapLimit(Start + 12 * kNodeSize);
    EXPECT_EQ(R.call("pressure", {UINT32_C(300)}), 0U);
    A.setHeapLimit(UINT64_MAX);
    A.setHooks({});
    EXPECT_GT(Cycles.load(), 0);
    EXPECT_TRUE(C.collect());
    EXPECT_EQ(A.getLiveBytes(), Start);
  });
}

TEST(GCAllocatorTest, DeletedModuleShadesEdges) {
  // Test a module that a plain delete destroys at the termination check. Its
  // table registers during the cycle and gets its entry after that, so only the
  // unregistration marks the entry, and the marking goes on to its child.
  GC_TEST_ENV(E);
  const auto Child = newNode(E, 1);
  const auto Parent = newNode(E, 2, Child);
  const auto Dead = newNode(E, 3);
  auto Mod = std::make_unique<ModuleInstance>("m");
  ASSERT_TRUE(
      Mod->addHostTable("t", std::make_unique<TableInstance>(kAnyTable)));
  auto *Tab = Mod->findTableExports("t");
  ASSERT_NE(Tab, nullptr);
  auto &Rec = Tab->getContainerRecord();
  RefHeap::getGlobal()->getController()->getAllocator().unregisterContainer(
      Rec);
  collectWithPause(E, &GC::Allocator::Hooks::PreTerminationCAS, [&] {
    E.alloc().registerContainer(Rec, Mod.get());
    EXPECT_TRUE(Tab->setRefAddr(0, Parent));
    Mod.reset();
  });
  EXPECT_TRUE(E.isLive(Parent));
  EXPECT_TRUE(E.isLive(Child));
  EXPECT_FALSE(E.isLive(Dead));

  // With the module gone, the next cycle frees both.
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
}

TEST(GCAllocatorTest, GlobalBornDuringMarking) {
  // Test a module whose global gets a new struct while a cycle marks. The
  // global keeps it through that cycle and the next one, and the end of the
  // module frees it.
  // (module
  //   (type $Node (struct (field i32) (field (mut anyref))))
  //   (global $g anyref (struct.new $Node (i32.const 42) (ref.null any)))
  //   (func (export "get") (result i32)
  //     (struct.get $Node 0 (ref.cast (ref $Node) (global.get $g)))))
  const std::array<Byte, 62> BornWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0b, 0x02,
      0x5f, 0x02, 0x7f, 0x00, 0x6e, 0x01, 0x60, 0x00, 0x01, 0x7f, 0x03,
      0x02, 0x01, 0x01, 0x06, 0x0b, 0x01, 0x6e, 0x00, 0x41, 0x2a, 0xd0,
      0x6e, 0xfb, 0x00, 0x00, 0x0b, 0x07, 0x07, 0x01, 0x03, 0x67, 0x65,
      0x74, 0x00, 0x00, 0x0a, 0x0d, 0x01, 0x0b, 0x00, 0x23, 0x00, 0xfb,
      0x16, 0x00, 0xfb, 0x02, 0x00, 0x00, 0x0b};
  GuestRunner R(Engine::Interpreter);
  auto &C = getProcessController();
  EXPECT_TRUE(C.collect());
  const uint64_t Start = C.getAllocator().getLiveBytes();
  HeldCycle Held;
  Held.start();
  auto *Inst = R.instantiate(BornWasm);
  Held.finish();
  ASSERT_NE(Inst, nullptr);
  EXPECT_EQ(C.getAllocator().getLiveBytes(), Start + kNodeSize);
  EXPECT_EQ(R.call("get"), 42U);
  EXPECT_TRUE(C.collect());
  EXPECT_EQ(C.getAllocator().getLiveBytes(), Start + kNodeSize);
  EXPECT_EQ(R.call("get"), 42U);

  // The end of the module frees the struct.
  R.drop(Inst);
  EXPECT_TRUE(C.collect());
  EXPECT_EQ(C.getAllocator().getLiveBytes(), Start);
}

TEST(GCAllocatorTest, UniqueModuleCopiesStruct) {
  // Test a module owned through `std::unique_ptr` that copies a struct from its
  // table into a scanned table while a cycle marks, and then dies. The struct
  // survives in each order: the marker visited the table of the module before,
  // or the unregistration shades it. Best-effort race: no seam orders the
  // visit.
  GC_TEST_ENV(E);
  for (int Run = 0; Run < 20; ++Run) {
    const auto Copied = newNode(E, 1);
    const auto Dead = newNode(E, 2);
    TableInstance Scanned(kAnyTable);
    moveTo(E, Scanned.getContainerRecord());
    auto Mod = std::make_unique<ModuleInstance>("m");
    ASSERT_TRUE(Mod->addHostTable(
        "t", std::make_unique<TableInstance>(kAnyTable, Copied)));
    auto *Own = Mod->findTableExports("t");
    ASSERT_NE(Own, nullptr);
    moveTo(E, Own->getContainerRecord());
    collectWithPause(E, &GC::Allocator::Hooks::TracerPause, [&] {
      const auto Ref = Own->getRefAddr(0);
      ASSERT_TRUE(Ref);
      EXPECT_TRUE(Scanned.setRefAddr(0, *Ref));
      Mod.reset();
    });
    EXPECT_TRUE(E.isLive(Copied));
    EXPECT_FALSE(E.isLive(Dead));
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_TRUE(E.isLive(Copied));

    // Without the scanned entry, the struct goes.
    EXPECT_TRUE(Scanned.setRefAddr(0, {}));
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_FALSE(E.isLive(Copied));
    E.alloc().unregisterContainer(Scanned.getContainerRecord());
  }
  EXPECT_EQ(E.alloc().getLiveBytes(), 0U);
}

TEST(GCAllocatorTest, UnmanagedModuleKeepsStruct) {
  // Test modules built before the heap part exists, in a child whose address
  // space limit fails the first heap part.
  //
  //   1.  A table of such a module registers at its first struct store. A
  //       cycle keeps the struct, and after a plain delete of the module the
  //       next cycle frees it.
  //   2.  A second such module ends through `terminate` and is deleted.
#if WASMEDGE_OS_LINUX
  if (!Subprocess::hasAddressSpaceLimit()) {
    GTEST_SKIP() << "the address space limit does not work here";
  }
  constexpr int kHeapStarted = 77;
  const auto Res = Subprocess::runChild(
      [] {
        rlimit Old{};
        if (getrlimit(RLIMIT_AS, &Old) != 0) {
          return 2;
        }
        std::FILE *Statm = std::fopen("/proc/self/statm", "r");
        unsigned long Pages = 0;
        if (Statm == nullptr || std::fscanf(Statm, "%lu", &Pages) != 1) {
          return 3;
        }
        std::fclose(Statm);
        rlimit Low = Old;
        Low.rlim_cur = static_cast<rlim_t>(Pages) *
                           static_cast<rlim_t>(sysconf(_SC_PAGESIZE)) +
                       (static_cast<rlim_t>(64) << 10);
        if (setrlimit(RLIMIT_AS, &Low) != 0) {
          return 4;
        }
        bool Ended = false;
        auto First = std::make_unique<ModuleInstance>("first");
        auto *Second = new ModuleInstance("second", nullptr,
                                          [&Ended](void *) { Ended = true; });
        const bool HeapFailed = !RefHeap::tryGetGlobal();
        EXPECT_TRUE(First->addHostTable(
            "t", std::make_unique<TableInstance>(kAnyTable)));
        EXPECT_TRUE(Second->addHostTable(
            "t", std::make_unique<TableInstance>(kAnyTable)));
        if (setrlimit(RLIMIT_AS, &Old) != 0) {
          return 5;
        }
        if (!HeapFailed) {
          return kHeapStarted;
        }
        auto *Tab = First->findTableExports("t");
        EXPECT_FALSE(Tab->getContainerRecord().isRegistered());

        // 1.
        auto &C = getProcessController();
        auto &A = C.getAllocator();
        auto Slot = A.reserve(Runtime::HeapKind::Struct, getNodeType(), 0,
                              2 * sizeof(uint64_t));
        if (!Slot) {
          return 6;
        }
        const auto Struct = A.publish(std::move(*Slot));
        EXPECT_TRUE(Tab->setRefAddr(0, Struct));
        EXPECT_TRUE(Tab->getContainerRecord().isRegistered());
        EXPECT_EQ(Tab->getModule(), First.get());
        EXPECT_TRUE(C.collect());
        EXPECT_TRUE(isLiveInProcess(Struct.getOffset()));
        First.reset();
        EXPECT_TRUE(C.collect());
        EXPECT_FALSE(isLiveInProcess(Struct.getOffset()));

        // 2.
        Second->terminate();
        EXPECT_TRUE(Ended);
        return 0;
      },
      std::chrono::seconds(60));
  if (Res.ExitCode == kHeapStarted) {
    GTEST_SKIP() << "the heap part starts under the limit on this host";
  }
  EXPECT_FALSE(Res.TimedOut);
  EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
#else
  GTEST_SKIP() << "the address space limit needs Linux";
#endif
}

TEST(GCAllocatorTest, GuestStoresShadeOldValues) {
  // Test the barrier of each store of guest code into a struct or an array
  // while a cycle marks. The old values come to the slots after the cycle took
  // the roots, so only the barrier marks them, and the next cycle frees them.
  //
  //   1.  struct.set and array.set.
  //   2.  array.fill, array.copy, and array.init_elem, on 4 elements.
  // (module
  //   (type $Node (struct (field i32) (field (mut anyref))))
  //   (type $Arr (array (mut anyref)))
  //   (global $g (export "g") (mut anyref) (ref.null any))
  //   (table $t (export "t") 1 anyref)
  //   (global $n (mut (ref null $Node)) (ref.null $Node))
  //   (global $a (mut (ref null $Arr)) (ref.null $Arr))
  //   (global $src (mut (ref null $Arr)) (ref.null $Arr))
  //   (elem $e anyref
  //     (ref.null any) (ref.null any) (ref.null any) (ref.null any))
  //   (func (export "setup") (result anyref anyref)
  //     (global.set $n (struct.new $Node (i32.const 0) (ref.null any)))
  //     (global.set $a (array.new_default $Arr (i32.const 4)))
  //     (global.set $src (array.new_default $Arr (i32.const 4)))
  //     (global.get $n) (global.get $a))
  //   (func (export "global.set") (global.set $g (ref.null any)))
  //   (func (export "table.set") (table.set $t (i32.const 0) (ref.null any)))
  //   (func (export "struct.set")
  //     (struct.set $Node 1 (global.get $n) (ref.null any)))
  //   (func (export "array.set")
  //     (array.set $Arr (global.get $a) (i32.const 0) (ref.null any)))
  //   (func (export "array.fill")
  //     (array.fill $Arr (global.get $a) (i32.const 0) (ref.null any)
  //       (i32.const 4)))
  //   (func (export "array.copy")
  //     (array.copy $Arr $Arr (global.get $a) (i32.const 0) (global.get $src)
  //       (i32.const 0) (i32.const 4)))
  //   (func (export "array.init_elem")
  //     (array.init_elem $Arr $e (global.get $a) (i32.const 0) (i32.const 0)
  //       (i32.const 4))))
  const std::array<Byte, 320> BarrierWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x12, 0x04, 0x5f,
      0x02, 0x7f, 0x00, 0x6e, 0x01, 0x5e, 0x6e, 0x01, 0x60, 0x00, 0x02, 0x6e,
      0x6e, 0x60, 0x00, 0x00, 0x03, 0x09, 0x08, 0x02, 0x03, 0x03, 0x03, 0x03,
      0x03, 0x03, 0x03, 0x04, 0x04, 0x01, 0x6e, 0x00, 0x01, 0x06, 0x18, 0x04,
      0x6e, 0x01, 0xd0, 0x6e, 0x0b, 0x63, 0x00, 0x01, 0xd0, 0x00, 0x0b, 0x63,
      0x01, 0x01, 0xd0, 0x01, 0x0b, 0x63, 0x01, 0x01, 0xd0, 0x01, 0x0b, 0x07,
      0x6f, 0x0a, 0x01, 0x67, 0x03, 0x00, 0x01, 0x74, 0x01, 0x00, 0x05, 0x73,
      0x65, 0x74, 0x75, 0x70, 0x00, 0x00, 0x0a, 0x67, 0x6c, 0x6f, 0x62, 0x61,
      0x6c, 0x2e, 0x73, 0x65, 0x74, 0x00, 0x01, 0x09, 0x74, 0x61, 0x62, 0x6c,
      0x65, 0x2e, 0x73, 0x65, 0x74, 0x00, 0x02, 0x0a, 0x73, 0x74, 0x72, 0x75,
      0x63, 0x74, 0x2e, 0x73, 0x65, 0x74, 0x00, 0x03, 0x09, 0x61, 0x72, 0x72,
      0x61, 0x79, 0x2e, 0x73, 0x65, 0x74, 0x00, 0x04, 0x0a, 0x61, 0x72, 0x72,
      0x61, 0x79, 0x2e, 0x66, 0x69, 0x6c, 0x6c, 0x00, 0x05, 0x0a, 0x61, 0x72,
      0x72, 0x61, 0x79, 0x2e, 0x63, 0x6f, 0x70, 0x79, 0x00, 0x06, 0x0f, 0x61,
      0x72, 0x72, 0x61, 0x79, 0x2e, 0x69, 0x6e, 0x69, 0x74, 0x5f, 0x65, 0x6c,
      0x65, 0x6d, 0x00, 0x07, 0x09, 0x10, 0x01, 0x05, 0x6e, 0x04, 0xd0, 0x6e,
      0x0b, 0xd0, 0x6e, 0x0b, 0xd0, 0x6e, 0x0b, 0xd0, 0x6e, 0x0b, 0x0a, 0x74,
      0x08, 0x1d, 0x00, 0x41, 0x00, 0xd0, 0x6e, 0xfb, 0x00, 0x00, 0x24, 0x01,
      0x41, 0x04, 0xfb, 0x07, 0x01, 0x24, 0x02, 0x41, 0x04, 0xfb, 0x07, 0x01,
      0x24, 0x03, 0x23, 0x01, 0x23, 0x02, 0x0b, 0x06, 0x00, 0xd0, 0x6e, 0x24,
      0x00, 0x0b, 0x08, 0x00, 0x41, 0x00, 0xd0, 0x6e, 0x26, 0x00, 0x0b, 0x0a,
      0x00, 0x23, 0x01, 0xd0, 0x6e, 0xfb, 0x05, 0x00, 0x01, 0x0b, 0x0b, 0x00,
      0x23, 0x02, 0x41, 0x00, 0xd0, 0x6e, 0xfb, 0x0e, 0x01, 0x0b, 0x0d, 0x00,
      0x23, 0x02, 0x41, 0x00, 0xd0, 0x6e, 0x41, 0x04, 0xfb, 0x10, 0x01, 0x0b,
      0x10, 0x00, 0x23, 0x02, 0x41, 0x00, 0x23, 0x03, 0x41, 0x00, 0x41, 0x04,
      0xfb, 0x11, 0x01, 0x01, 0x0b, 0x0e, 0x00, 0x23, 0x02, 0x41, 0x00, 0x41,
      0x00, 0x41, 0x04, 0xfb, 0x13, 0x01, 0x00, 0x0b};
  forEachEngine([&](Engine E) {
    GuestRunner R(E);
    ASSERT_NE(R.instantiate(BarrierWasm), nullptr);
    auto &Ex = R.getExecutor();
    const uint64_t Start = getSettledBytes();
    const auto Holders = R.invoke("setup", {}, {});
    ASSERT_TRUE(Holders);
    const auto Node = (*Holders)[0].first.get<RefVariant>();
    const auto Array = (*Holders)[1].first.get<RefVariant>();
    EXPECT_TRUE(Ex.releaseRef(Node));
    EXPECT_TRUE(Ex.releaseRef(Array));
    const uint64_t WithHolders = getSettledBytes();
    EXPECT_GT(WithHolders, Start);
    const auto Check = [&](std::string_view Op, std::vector<uint64_t *> Slots) {
      SCOPED_TRACE(Op);
      std::vector<RefVariant> Olds;
      for (size_t I = 0; I < Slots.size(); ++I) {
        Olds.push_back(newProcessNode(static_cast<uint32_t>(I)));
      }
      {
        HeldCycle Held;
        Held.start();
        for (size_t I = 0; I < Slots.size(); ++I) {
          Runtime::RefSlot::exchange(Slots[I], Olds[I].getOffset());
        }
        EXPECT_TRUE(R.invoke(Op));
      }
      for (const auto &Old : Olds) {
        EXPECT_TRUE(isLiveInProcess(Old.getOffset()));
      }
      EXPECT_EQ(getSettledBytes(), WithHolders);
    };
    const auto Elems = [&](uint32_t N) {
      std::vector<uint64_t *> Slots;
      for (uint32_t I = 0; I < N; ++I) {
        Slots.push_back(getProcessWord(Array, I));
      }
      return Slots;
    };

    // 1.
    Check("struct.set", {getProcessWord(Node, 1)});
    Check("array.set", Elems(1));
    // 2.
    Check("array.fill", Elems(4));
    Check("array.copy", Elems(4));
    Check("array.init_elem", Elems(4));
  });
}

TEST(GCAllocatorTest, FirstStoreThenAdoption) {
  // Test a host table that no collector knows. A second thread makes its first
  // struct store, which registers it, and then a module adopts it. A third
  // thread finds it in the module, matches a struct to its type through the
  // new owner, and stores it. The table has one registration, with the module
  // as its owner, and keeps both structs until the module ends.
  auto &A = getProcessController().getAllocator();
  auto Tab = std::make_unique<TableInstance>(AST::TableType(kAnyRef, 2));
  auto *const Raw = Tab.get();
  auto &Rec = Tab->getContainerRecord();
  A.unregisterContainer(Rec);
  EXPECT_FALSE(Rec.isRegistered());
  const uint64_t Start = getSettledBytes();
  const auto First = newProcessNode(1);
  std::thread([&] { EXPECT_TRUE(Raw->setRefAddr(0, First)); }).join();
  EXPECT_TRUE(Rec.isRegistered());
  EXPECT_EQ(Rec.getOwner(), nullptr);
  auto Mod = std::make_unique<ModuleInstance>("m");
  ASSERT_TRUE(Mod->addHostTable("t", std::move(Tab)));
  EXPECT_TRUE(Rec.isRegistered());
  EXPECT_EQ(Rec.getOwner(), Mod.get());
  const auto Second = newProcessNode(2);
  std::thread([&] {
    auto *Found = Mod->findTableExports("t");
    ASSERT_EQ(Found, Raw);
    EXPECT_TRUE(Runtime::Matcher::matchRef(Found->getModule(),
                                           Found->getTableType().getRefType(),
                                           Second, kAnyRef));
    EXPECT_TRUE(Found->setRefAddr(1, Second));
  }).join();
  EXPECT_EQ(getSettledBytes(), Start + 2 * kNodeSize);
  EXPECT_TRUE(isLiveInProcess(First.getOffset()));
  EXPECT_TRUE(isLiveInProcess(Second.getOffset()));
  Mod.reset();
  EXPECT_EQ(getSettledBytes(), Start);
}

} // namespace
