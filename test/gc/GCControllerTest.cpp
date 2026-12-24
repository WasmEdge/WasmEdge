// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/gc/GCControllerTest.cpp - GC controller tests -------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains tests for the GC controller: the phase word, the mutator
/// registry, the safepoints, the exclusive token, and the worker states. Each
/// test has its own controller with an open gate on its own heap.
///
//===----------------------------------------------------------------------===//

#include "gchelpers.h"

#include "common/defines.h"
#include "common/types.h"
#include "gc/controller.h"
#include "gc/phase.h"
#include "runtime/instance/tag.h"
#include "runtime/refheap.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#if WASMEDGE_OS_LINUX
#include "../common/subprocess.h"

#include <system_error>

#include <dirent.h>
#include <pthread.h>
#endif

namespace {

using namespace WasmEdge;
using namespace WasmEdge::GCTest;
using Runtime::HeapMode;
using namespace std::literals;

/// Values in the registered stacks. The world stops meanwhile.
size_t countRoots(GC::Controller &C) {
  size_t Count = 0;
  auto Window = GC::ExclusiveWindow::enter(C, GC::ExclusiveState::Grow);
  EXPECT_TRUE(Window);
  C.forEachStackRoot([&](const ValVariant &) { ++Count; });
  return Count;
}

#if WASMEDGE_OS_LINUX
size_t countThreads() {
  size_t Count = 0;
  if (DIR *Dir = opendir("/proc/self/task")) {
    while (const dirent *Entry = readdir(Dir)) {
      Count += Entry->d_name[0] != '.' ? 1 : 0;
    }
    closedir(Dir);
  }
  return Count;
}

/// Exit code of a child whose limit does not stop a thread start.
constexpr int kNoLimit = 77;

bool canStartThread() {
  try {
    std::thread([] {}).join();
  } catch (const std::system_error &) {
    return false;
  }
  return true;
}
#endif

TEST(GCControllerTest, PhaseWordRoundTrip) {
  // Test the packing helper of the phase word at the top of the sequence.
  for (uint64_t Seq : {(1ULL << 56) - 2, (1ULL << 56) - 1})
    for (auto P : {GC::Phase::Idle, GC::Phase::Marking, GC::Phase::Sweeping,
                   GC::Phase::Completing})
      for (auto K : {GC::CycleKind::Object, GC::CycleKind::Module}) {
        const auto W = GC::unpackPhase(GC::packPhase({Seq, P, K}));
        EXPECT_EQ(W.Seq, Seq);
        EXPECT_EQ(W.Current, P);
        EXPECT_EQ(W.Kind, K);
        // The low bits do not depend on the sequence, and the sequence orders
        // the words.
        EXPECT_EQ(GC::packPhase({Seq, P, K}) & 0xFF,
                  GC::packPhase({0, P, K}) & 0xFF);
        EXPECT_LT(GC::packPhase({(1ULL << 56) - 2, GC::Phase::Completing,
                                 GC::CycleKind::Module}),
                  GC::packPhase({(1ULL << 56) - 1, P, K}));
      }
}

TEST(GCControllerTest, RegistryReentrantAndRefcounted) {
  // Test that nested registrations add and remove their own stacks.
  GC_TEST_ENV(E);
  std::vector<ValVariant> Outer(2, ValVariant(UINT32_C(1)));
  std::vector<ValVariant> Inner(5, ValVariant(UINT32_C(1)));
  {
    const auto R1 = E.Ctrl->registerStack(Outer);
    EXPECT_EQ(countRoots(*E.Ctrl), 2U);
    {
      const auto R2 = E.Ctrl->registerStack(Inner);
      EXPECT_EQ(countRoots(*E.Ctrl), 7U);
    }
    EXPECT_EQ(countRoots(*E.Ctrl), 2U);
  }
  EXPECT_EQ(countRoots(*E.Ctrl), 0U);
}

TEST(GCControllerTest, CurrentThreadRegisteredQuery) {
  // Test that only a thread with a registration has a state, per controller.
  GC_TEST_ENV(E);
  GC_TEST_ENV(Other);
  EXPECT_FALSE(E.Ctrl->currentMutatorState());
  {
    std::vector<ValVariant> Stack;
    const auto R = E.Ctrl->registerStack(Stack);
    EXPECT_EQ(E.Ctrl->currentMutatorState(), GC::MutatorState::Running);
    EXPECT_FALSE(Other.Ctrl->currentMutatorState());
    std::thread([&] { EXPECT_FALSE(E.Ctrl->currentMutatorState()); }).join();
  }
  EXPECT_FALSE(E.Ctrl->currentMutatorState());
}

TEST(GCControllerTest, NestedRegistrationState) {
  // Test the state of a thread that enters a guest again from host code.
  GC_TEST_ENV(E);
  auto &C = *E.Ctrl;
  std::vector<ValVariant> Outer, Inner;
  const auto R1 = C.registerStack(Outer);
  {
    const GC::NativeScope Native(C);
    EXPECT_EQ(C.currentMutatorState(), GC::MutatorState::NativeRunning);
    {
      const auto R2 = C.registerStack(Inner);
      EXPECT_EQ(C.currentMutatorState(), GC::MutatorState::Running);
      {
        const GC::NativeScope Nested(C);
        EXPECT_EQ(C.currentMutatorState(), GC::MutatorState::NativeRunning);
      }
      EXPECT_EQ(C.currentMutatorState(), GC::MutatorState::Running);
    }
    EXPECT_EQ(C.currentMutatorState(), GC::MutatorState::NativeRunning);
    {
      const GC::NativeScope Nested(C);
    }
    EXPECT_EQ(C.currentMutatorState(), GC::MutatorState::NativeRunning);
  }
  EXPECT_EQ(C.currentMutatorState(), GC::MutatorState::Running);
}

TEST(GCControllerTest, RecoverDropsSkippedScopes) {
  // Test a registration that recovers after a jump over the end of a callback,
  // its NativeScope, and a nested registration. The thread runs again with the
  // stack and the exception record of the registration, and the roots released
  // in the callback end.
  GC_TEST_ENV(E);
  // The skipped objects stay in this storage and never end.
  alignas(GC::CallbackScope) std::byte Callback[sizeof(GC::CallbackScope)];
  alignas(GC::NativeScope) std::byte Native[sizeof(GC::NativeScope)];
  alignas(GC::Registration) std::byte Nested[sizeof(GC::Registration)];
  const int Producer = 0;
  std::vector<ValVariant> Stack(1), Inner(2);
  GC::PendingExnRecord Default;
  GC::PendingExnRecord *Current = &Default;
  {
    GC::Registration Reg(*E.Ctrl, Stack, &Current);
    const auto Ref = newNode(E, 1);
    auto Root =
        GC::RootReservation::make(E.alloc(), GC::RootKind::Host, &Producer, 1);
    ASSERT_TRUE(Root);
    Root->set(0, Ref);
    Root->commit();

    new (Callback) GC::CallbackScope(Reg);
    new (Native) GC::NativeScope(*E.Ctrl);
    EXPECT_TRUE(E.alloc().releaseRef(&Producer, Ref));
    new (Nested) GC::Registration(*E.Ctrl, Inner, &Current);
    EXPECT_EQ(countRoots(*E.Ctrl), 3U);
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_TRUE(E.isLive(Ref));

    Reg.recover();
    EXPECT_EQ(E.Ctrl->currentMutatorState(), GC::MutatorState::Running);
    EXPECT_EQ(Current, &Reg.getPendingExn());
    EXPECT_EQ(countRoots(*E.Ctrl), 1U);
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_FALSE(E.isLive(Ref));
    const auto Late = newNode(E, 2);
    EXPECT_FALSE(E.alloc().releaseRef(&Producer, Late));
  }
  EXPECT_EQ(Current, &Default);
  EXPECT_EQ(E.Ctrl->currentMutatorState(), std::nullopt);
}

TEST(GCControllerTest, LongLocksAreCounted) {
  // Test the number of the long locks of a thread.
  //
  //   1.  A LockDepthScope and the exclusive token count, on this thread only.
  //   2.  The recovery of an invocation restores the number from its start.
  GC_TEST_ENV(E);
  const auto GetCounts = [] {
    return std::pair(GC::Controller::getLongLockCount(),
                     GC::Controller::getLockDepth());
  };
  const auto Expect = [&GetCounts](uint32_t Count) {
    EXPECT_EQ(GetCounts(), std::pair(Count, Count));
  };

  // A LockDepthScope and the exclusive token count, on this thread only.
  Expect(0);
  {
    const GC::LockDepthScope Lock(&E);
    Expect(1);
    {
      auto Window =
          GC::ExclusiveWindow::enter(*E.Ctrl, GC::ExclusiveState::Grow);
      ASSERT_TRUE(Window);
      Expect(2);
      std::thread([&Expect] { Expect(0); }).join();
    }
    Expect(1);

    // The recovery of an invocation restores the number from its start. The
    // skipped scope never ends.
    const GC::ProducerScope Invocation(&E);
    alignas(GC::LockDepthScope) std::byte Skipped[sizeof(GC::LockDepthScope)];
    new (Skipped) GC::LockDepthScope(&Skipped);
    Expect(2);
    Invocation.recover();
    Expect(1);
  }
  Expect(0);
}

TEST(GCControllerTest, AuxRootsRestoreAfterNesting) {
  // Test two nested registrations of one thread. Each one has its own auxiliary
  // roots and its own exception record, and all of them are roots.
  GC_TEST_ENV(E);
  auto &C = *E.Ctrl;
  const AST::SubType Func(AST::FunctionType(
      {ValType(TypeCode::I64), ValType(TypeCode::RefNull, TypeCode::AnyRef)},
      {}));
  Runtime::Instance::TagInstance Tag(AST::TagType(0, &Func), &Func);
  std::vector<ValVariant> Outer, Inner;
  GC::PendingExnRecord Default;
  GC::PendingExnRecord *Current = &Default;
  RefVariant OuterRefs[2], InnerRefs[2], Number;
  const auto Fill = [&](GC::Registration &R, RefVariant(&Refs)[2]) {
    EXPECT_EQ(Current, &R.getPendingExn());
    EXPECT_EQ(Current->Tag, nullptr);
    EXPECT_TRUE(R.getAuxRoots().empty());
    for (auto &Ref : Refs) {
      Ref = newNode(E, 1);
    }
    R.getAuxRoots().push_back(Refs[0]);
    const ValVariant Vals[] = {Number.getOffset(), Refs[1]};
    Current->set(Tag, 0, Vals);
  };
  {
    auto R1 = C.registerStack(Outer, &Current);
    Number = newNode(E, 1);
    Fill(R1, OuterRefs);
    {
      auto R2 = C.registerStack(Inner, &Current);
      Fill(R2, InnerRefs);
      EXPECT_TRUE(C.collect());
      for (const auto Ref :
           {OuterRefs[0], OuterRefs[1], InnerRefs[0], InnerRefs[1]}) {
        EXPECT_TRUE(E.isLive(Ref));
      }
      // The type of the tag says that this payload value is no reference.
      EXPECT_FALSE(E.isLive(Number));
    }
    EXPECT_EQ(Current, &R1.getPendingExn());
    EXPECT_EQ(Current->Tag, &Tag);
    EXPECT_EQ(R1.getAuxRoots().size(), 1U);
    EXPECT_TRUE(C.collect());
    for (int I = 0; I < 2; ++I) {
      EXPECT_TRUE(E.isLive(OuterRefs[I]));
      EXPECT_FALSE(E.isLive(InnerRefs[I]));
    }
    Current->clear();
    EXPECT_TRUE(C.collect());
    EXPECT_TRUE(E.isLive(OuterRefs[0]));
    EXPECT_FALSE(E.isLive(OuterRefs[1]));
    const auto R3 = C.registerStack(Inner);
    EXPECT_EQ(Current, &R1.getPendingExn());
  }
  EXPECT_EQ(Current, &Default);
  EXPECT_TRUE(C.collect());
  EXPECT_FALSE(E.isLive(OuterRefs[0]));
}

TEST(GCControllerTest, CandidateRuleChecksUpperBytes) {
  // Test that a stack slot with the word of a live object is a root only if the
  // bytes after the word are zero.
  GC_TEST_ENV(E);
  std::vector<ValVariant> Stack;
  const auto R = E.Ctrl->registerStack(Stack);
  for (const size_t Dirty : std::array<size_t, 5>{0, 4, 8, 12, 15}) {
    SCOPED_TRACE(Dirty);
    const auto Ref = newNode(E, 1);
    Stack.assign(1, makeCleanVal(Ref));
    if (Dirty != 0) {
      reinterpret_cast<uint8_t *>(Stack.data())[Dirty] = 1;
    }
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_EQ(E.isLive(Ref), Dirty == 0);
    Stack.clear();
    EXPECT_TRUE(E.Ctrl->collect());
    EXPECT_FALSE(E.isLive(Ref));
  }
}

TEST(GCControllerTest, SafepointParksAndReleases) {
  // Test that a window stops a polling thread, and that its end releases it.
  // Best-effort race: a thread that does not stop can also poll too late.
  GC_TEST_ENV(E);
  std::atomic<bool> InWindow{false};
  std::atomic<bool> Stop{false};
  std::atomic<uint64_t> Polls{0};
  std::thread Mutator([&] {
    std::vector<ValVariant> Stack;
    const auto R = E.Ctrl->registerStack(Stack);
    while (!Stop.load()) {
      EXPECT_FALSE(InWindow.load());
      ++Polls;
      E.Ctrl->gcSafepoint();
    }
  });
  waitFor([&] { return Polls.load() > 0; });
  uint64_t Seen = 0;
  {
    const auto Window =
        GC::ExclusiveWindow::enter(*E.Ctrl, GC::ExclusiveState::Grow);
    EXPECT_TRUE(Window);
    InWindow.store(true);
    Seen = Polls.load();
    letOthersRun();
    EXPECT_EQ(Polls.load(), Seen);
    InWindow.store(false);
  }
  waitFor([&] { return Polls.load() > Seen + 1; });
  Stop.store(true);
  Mutator.join();
}

TEST(GCControllerTest, AdmissionGateBlocksLateJoiner) {
  // Test that a registration during a window waits for its end. Best-effort
  // race: a thread that does not wait can also register too late.
  GC_TEST_ENV(E);
  std::atomic<bool> Started{false};
  std::atomic<bool> Released{false};
  std::atomic<bool> Admitted{false};
  std::thread Joiner;
  {
    const auto Window =
        GC::ExclusiveWindow::enter(*E.Ctrl, GC::ExclusiveState::Grow);
    EXPECT_TRUE(Window);
    Joiner = std::thread([&] {
      std::vector<ValVariant> Stack(1, ValVariant(UINT32_C(1)));
      Started.store(true);
      const auto R = E.Ctrl->registerStack(Stack);
      EXPECT_TRUE(Released.load());
      Admitted.store(true);
    });
    waitFor([&] { return Started.load(); });
    letOthersRun();
    EXPECT_FALSE(Admitted.load());
    size_t Count = 0;
    E.Ctrl->forEachStackRoot([&](const ValVariant &) { ++Count; });
    EXPECT_EQ(Count, 0U);
    Released.store(true);
  }
  Joiner.join();
  EXPECT_TRUE(Admitted.load());
}

TEST(GCControllerTest, NativeScopeDuringWindow) {
  // Test a thread in a NativeScope while another thread opens a window.
  //
  //   1.  The window does not wait for the thread, and sees its stack.
  //   2.  The end of the scope waits for the end of the window.
  //   3.  A nested registration waits too.
  //
  // Best-effort race: a thread that does not wait can also run too late.
  GC_TEST_ENV(E);
  for (const bool Nested : {false, true}) {
    SCOPED_TRACE(Nested ? "nested registration" : "end of the scope");
    std::atomic<bool> InNative{false};
    std::atomic<bool> Leave{false};
    std::atomic<bool> Left{false};
    std::atomic<bool> Released{false};
    std::thread Mutator([&] {
      std::vector<ValVariant> Stack(3, ValVariant(UINT32_C(1)));
      std::vector<ValVariant> Inner;
      const auto R = E.Ctrl->registerStack(Stack);
      std::optional<GC::NativeScope> Native;
      Native.emplace(*E.Ctrl);
      InNative.store(true);
      waitFor([&] { return Leave.load(); });
      if (Nested) {
        const auto R2 = E.Ctrl->registerStack(Inner);
        EXPECT_TRUE(Released.load());
        Left.store(true);
      }
      Native.reset();
      EXPECT_TRUE(Released.load());
      Left.store(true);
    });
    waitFor([&] { return InNative.load(); });
    {
      const auto Window =
          GC::ExclusiveWindow::enter(*E.Ctrl, GC::ExclusiveState::Stopping);
      EXPECT_TRUE(Window);
      size_t Count = 0;
      E.Ctrl->forEachStackRoot([&](const ValVariant &) { ++Count; });
      EXPECT_EQ(Count, 3U);
      Leave.store(true);
      letOthersRun();
      EXPECT_FALSE(Left.load());
      Released.store(true);
    }
    Mutator.join();
    EXPECT_TRUE(Left.load());
  }
}

TEST(GCControllerTest, WindowOwnerDoesNotPark) {
  // Test that the owner of a window never waits for itself.
  GC_TEST_ENV(E);
  auto &C = *E.Ctrl;
  std::vector<ValVariant> Stack;
  const auto R = C.registerStack(Stack);
  for (const bool InNative : {false, true}) {
    std::optional<GC::NativeScope> Outer;
    if (InNative) {
      Outer.emplace(C);
    }
    const auto State = C.currentMutatorState();
    {
      const auto Window =
          GC::ExclusiveWindow::enter(C, GC::ExclusiveState::Grow);
      ASSERT_TRUE(Window);
      C.gcSafepoint();
      {
        const GC::NativeScope Native(C);
      }
      std::vector<ValVariant> Inner;
      const auto R2 = C.registerStack(Inner);
    }
    EXPECT_EQ(C.currentMutatorState(), State);
  }
}

TEST(GCControllerTest, ReaderWindowKeepsMutators) {
  // Test that a reader window excludes the other windows but stops no thread.
  // Best-effort race: a window that does not wait can also open too late.
  GC_TEST_ENV(E);
  std::atomic<bool> Stop{false};
  std::atomic<bool> Reading{false};
  std::atomic<bool> Grown{false};
  std::atomic<uint64_t> Polls{0};
  std::thread Mutator([&] {
    std::vector<ValVariant> Stack;
    const auto R = E.Ctrl->registerStack(Stack);
    while (!Stop.load()) {
      ++Polls;
      E.Ctrl->gcSafepoint();
    }
  });
  std::thread Grower;
  {
    const auto Window =
        GC::ExclusiveWindow::enter(*E.Ctrl, GC::ExclusiveState::HostReader);
    EXPECT_TRUE(Window);
    Reading.store(true);
    Grower = std::thread([&] {
      std::vector<ValVariant> Stack;
      const auto R = E.Ctrl->registerStack(Stack);
      const auto Grow =
          GC::ExclusiveWindow::enter(*E.Ctrl, GC::ExclusiveState::Grow);
      EXPECT_TRUE(Grow);
      EXPECT_FALSE(Reading.load());
      Grown.store(true);
    });
    const uint64_t Seen = Polls.load();
    waitFor([&] { return Polls.load() > Seen + 1; });
    letOthersRun();
    EXPECT_FALSE(Grown.load());
    Reading.store(false);
  }
  Grower.join();
  EXPECT_TRUE(Grown.load());
  Stop.store(true);
  Mutator.join();
}

TEST(GCControllerTest, WindowsExcludeMutators) {
  // Test windows against threads that poll, call host code, and register. A
  // best-effort race: the plain counter below is written only in a window and
  // read only by running threads, so ThreadSanitizer reports a lost order.
  GC_TEST_ENV(E);
  auto &C = *E.Ctrl;
  constexpr uint64_t kWindows = 100;
  constexpr int kOwners = 3;
  constexpr int kMutators = 3;
  uint64_t Shared = 0;
  std::atomic<int> Ready{0};
  std::atomic<int> Owners{kOwners};
  std::vector<std::thread> Threads;
  const auto OpenWindow = [&](bool Grow) {
    const auto Window = GC::ExclusiveWindow::enter(
        C, Grow ? GC::ExclusiveState::Grow : GC::ExclusiveState::Stopping);
    EXPECT_TRUE(Window);
    size_t Count = 0;
    C.forEachStackRoot([&](const ValVariant &V) {
      EXPECT_EQ(V.get<uint32_t>(), 7U);
      ++Count;
    });
    EXPECT_EQ(Count % 2, 0U);
    ++Shared;
  };
  // One owner has a registered stack, and the others do not.
  for (int I = 0; I < kOwners; ++I) {
    Threads.emplace_back([&, I] {
      std::vector<ValVariant> Stack;
      waitFor([&] { return Ready.load() == kMutators; });
      for (uint64_t N = 0; N < kWindows; ++N) {
        if (I == 0) {
          const auto R = C.registerStack(Stack);
          OpenWindow(N % 2 == 0);
        } else {
          OpenWindow(N % 2 == 0);
        }
      }
      --Owners;
    });
  }
  for (int I = 0; I < kMutators; ++I) {
    Threads.emplace_back([&] {
      uint64_t Last = 0;
      ++Ready;
      while (Owners.load() > 0) {
        std::vector<ValVariant> Outer, Inner;
        const auto R1 = C.registerStack(Outer);
        for (int N = 0; N < 8; ++N) {
          // Both stacks have an even size at each point that can stop.
          Outer.resize(Outer.size() + 1, ValVariant(UINT32_C(7)));
          Outer.resize(Outer.size() + 1, ValVariant(UINT32_C(7)));
          EXPECT_GE(Shared, Last);
          Last = Shared;
          C.gcSafepoint();
          const GC::NativeScope Native(C);
          if (N % 2 == 0) {
            const auto R2 = C.registerStack(Inner);
            Inner.resize(Inner.size() + 2, ValVariant(UINT32_C(7)));
            C.gcSafepoint();
          }
          Inner.clear();
        }
      }
    });
  }
  for (auto &T : Threads) {
    T.join();
  }
  EXPECT_EQ(Shared, kWindows * kOwners);
  EXPECT_EQ(countRoots(C), 0U);
}

TEST(GCControllerTest, ShutdownRefusesWindows) {
  // Test the calls after the shutdown.
  //
  //   1.  A thread that waits for the token gets the error.
  //   2.  A new window and a worker start get the error.
  //   3.  A thread still polls, registers, and leaves a NativeScope.
  //
  // Best-effort race: the thread of case 1 can also ask for the token after the
  // shutdown.
  GC_TEST_ENV(E);
  auto &C = *E.Ctrl;
  EXPECT_TRUE(C.tryStartWorkers(true));

  // A thread that waits for the token gets the error.
  {
    std::atomic<bool> Started{false};
    std::optional<Expect<GC::ExclusiveWindow>> Window;
    Window.emplace(
        GC::ExclusiveWindow::enter(C, GC::ExclusiveState::HostReader));
    EXPECT_TRUE(*Window);
    std::thread Waiter([&] {
      std::vector<ValVariant> Stack;
      const auto R = C.registerStack(Stack);
      Started.store(true);
      const auto Late = GC::ExclusiveWindow::enter(C, GC::ExclusiveState::Grow);
      ASSERT_FALSE(Late);
      EXPECT_EQ(Late.error(), ErrCode::Value::RuntimeInitFailed);
    });
    waitFor([&] { return Started.load(); });
    letOthersRun();
    C.shutdown();
    Waiter.join();
    Window.reset();
  }

  // A new window and a worker start get the error.
  for (const auto State :
       {GC::ExclusiveState::Collect, GC::ExclusiveState::Grow,
        GC::ExclusiveState::HostReader, GC::ExclusiveState::Stopping}) {
    const auto Late = GC::ExclusiveWindow::enter(C, State);
    ASSERT_FALSE(Late);
    EXPECT_EQ(Late.error(), ErrCode::Value::RuntimeInitFailed);
  }
  for (const bool Wait : {false, true}) {
    const auto Res = C.tryStartWorkers(Wait);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::RuntimeInitFailed);
  }
  EXPECT_EQ(C.getWorkerState(), GC::WorkerState::ShutDown);

  // A thread still polls, registers, and leaves a NativeScope.
  std::vector<ValVariant> Stack;
  const auto R = C.registerStack(Stack);
  {
    const GC::NativeScope Native(C);
  }
  C.gcSafepoint();
  EXPECT_EQ(C.currentMutatorState(), GC::MutatorState::Running);
}

TEST(GCControllerTest, CycleRequestStays) {
  // Test that a request stays across a call of `collect`, and that a poll runs
  // the requested cycle.
  GC_TEST_ENV(E);
  EXPECT_FALSE(E.Ctrl->isCycleRequested());
  E.Ctrl->requestCycle();
  EXPECT_TRUE(E.Ctrl->isCycleRequested());
  EXPECT_TRUE(E.Ctrl->collect());
  EXPECT_TRUE(E.Ctrl->isCycleRequested());
  std::vector<ValVariant> Stack;
  const auto Reg = E.Ctrl->registerStack(Stack);
  E.Ctrl->gcSafepoint();
  EXPECT_FALSE(E.Ctrl->isCycleRequested());
}

TEST(GCControllerTest, WorkerStartStates) {
  // Test that the first call starts the workers and the next one does nothing.
  GC_TEST_ENV(E);
  EXPECT_EQ(E.Ctrl->getWorkerState(), GC::WorkerState::NotStarted);
  EXPECT_TRUE(E.Ctrl->tryStartWorkers(true));
  EXPECT_EQ(E.Ctrl->getWorkerState(), GC::WorkerState::Running);
#if WASMEDGE_OS_LINUX
  const size_t Before = countThreads();
#endif
  EXPECT_TRUE(E.Ctrl->tryStartWorkers(true));
  EXPECT_TRUE(E.Ctrl->tryStartWorkers(false));
  EXPECT_EQ(E.Ctrl->getWorkerState(), GC::WorkerState::Running);
#if WASMEDGE_OS_LINUX
  // A thread of an earlier test can still leave.
  EXPECT_LE(countThreads(), Before);
#endif
}

TEST(GCControllerTest, RacingWorkerStarts) {
  // Test worker starts from several threads. No later start replaces the
  // running workers, so the state never leaves Running. Best-effort race.
  GC_TEST_ENV(E);
  std::vector<std::thread> Threads;
  std::atomic<bool> Stop{false};
  std::thread Watcher([&] {
    waitFor(
        [&] { return E.Ctrl->getWorkerState() == GC::WorkerState::Running; });
    while (!Stop.load()) {
      ASSERT_EQ(E.Ctrl->getWorkerState(), GC::WorkerState::Running);
    }
  });
  for (int I = 0; I < 4; ++I) {
    Threads.emplace_back([&, I] {
      EXPECT_TRUE(E.Ctrl->tryStartWorkers(I % 2 == 0));
      if (I % 2 == 0) {
        EXPECT_EQ(E.Ctrl->getWorkerState(), GC::WorkerState::Running);
      }
    });
  }
  for (auto &T : Threads) {
    T.join();
  }
  Stop.store(true);
  Watcher.join();
  EXPECT_EQ(E.Ctrl->getWorkerState(), GC::WorkerState::Running);
}

#if WASMEDGE_OS_LINUX
/// Check failed worker starts under a limit, then raise the limit of
/// `Resource` and check a retry. The body of a child.
int startUnderLimit(decltype(RLIMIT_AS) Resource) {
  // A heap in chunk mode fits in a small address space.
  Env E(HeapMode::Chunk);
  if (!E.Ctrl) {
    return 2;
  }
  for (int I = 0; I < 2; ++I) {
    const auto Res = E.Ctrl->tryStartWorkers(true);
    EXPECT_FALSE(Res);
    if (!Res) {
      EXPECT_EQ(Res.error(), ErrCode::Value::RuntimeInitFailed);
    }
    EXPECT_EQ(E.Ctrl->getWorkerState(), GC::WorkerState::Failed);
  }
  EXPECT_TRUE(GC::ExclusiveWindow::enter(*E.Ctrl, GC::ExclusiveState::Grow));
  EXPECT_TRUE(Subprocess::raiseLimit(Resource));
  EXPECT_TRUE(E.Ctrl->tryStartWorkers(true));
  EXPECT_EQ(E.Ctrl->getWorkerState(), GC::WorkerState::Running);
  return 0;
}
#endif

TEST(GCControllerTest, WorkerStartUnderLimitRollsBack) {
  // Test a worker start that the thread limit stops, and a retry.
#if WASMEDGE_OS_LINUX
  Subprocess::ChildLimits Limits;
  Limits.Threads = 1;
  const auto Res = Subprocess::runChild(
      [] {
        if (canStartThread()) {
          return kNoLimit;
        }
        return startUnderLimit(RLIMIT_NPROC);
      },
      60s, Limits);
  if (Res.ExitCode == kNoLimit) {
    GTEST_SKIP() << "this host or user has no thread limit for a process";
  }
  EXPECT_FALSE(Res.TimedOut);
  EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
#else
  GTEST_SKIP() << "the thread limit needs Linux";
#endif
}

TEST(GCControllerTest, PartialWorkerStartRollsBack) {
  // Test a worker start that fails after the first worker. The address space
  // has room for one thread stack and not for two.
#if WASMEDGE_OS_LINUX
  if (!Subprocess::hasAddressSpaceLimit()) {
    GTEST_SKIP() << "the address space limit does not work here";
  }
  if (std::thread::hardware_concurrency() < 2) {
    GTEST_SKIP() << "the controller starts one worker only";
  }
  pthread_attr_t Attr;
  size_t StackSize = 0;
  ASSERT_EQ(pthread_attr_init(&Attr), 0);
  ASSERT_EQ(pthread_attr_getstacksize(&Attr, &StackSize), 0);
  pthread_attr_destroy(&Attr);
  // The heap takes a bit more than 1 MiB.
  constexpr size_t kRoom = 2 << 20;
  if (StackSize < kRoom) {
    GTEST_SKIP() << "the thread stacks are too small";
  }
  Subprocess::ChildLimits Limits;
  Limits.AddressSpace = StackSize + kRoom;
  const auto Res = Subprocess::runChild(
      [] {
        // One thread can start, so the failure comes after the first worker.
        EXPECT_TRUE(canStartThread());
        return startUnderLimit(RLIMIT_AS);
      },
      60s, Limits);
  EXPECT_FALSE(Res.TimedOut);
  EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
#else
  GTEST_SKIP() << "the address space limit needs Linux";
#endif
}

TEST(GCControllerTest, NestedExecutorAuxRoots) {
  // Test a host callback that enters a second registration on the same thread,
  // as a nested executor does. A struct in its auxiliary roots survives a
  // cycle in the nested call, and is freed after it. The auxiliary roots of
  // the outer registration stay roots.
  GC_TEST_ENV(E);
  auto &C = *E.Ctrl;
  std::vector<ValVariant> Outer, Inner;
  auto R1 = C.registerStack(Outer);
  const auto OuterRef = newNode(E, 1);
  R1.getAuxRoots().push_back(OuterRef);
  RefVariant InnerRef;
  {
    const GC::CallbackScope Callback(R1);
    const GC::NativeScope Native(C);
    auto R2 = C.registerStack(Inner);
    EXPECT_TRUE(R2.getAuxRoots().empty());
    InnerRef = newNode(E, 2);
    R2.getAuxRoots().push_back(InnerRef);
    EXPECT_TRUE(C.collect());
    EXPECT_TRUE(E.isLive(OuterRef));
    EXPECT_TRUE(E.isLive(InnerRef));
  }
  EXPECT_EQ(R1.getAuxRoots().size(), 1U);
  EXPECT_TRUE(C.collect());
  EXPECT_TRUE(E.isLive(OuterRef));
  EXPECT_FALSE(E.isLive(InnerRef));
  R1.getAuxRoots().clear();
  EXPECT_TRUE(C.collect());
  EXPECT_FALSE(E.isLive(OuterRef));
}

TEST(GCControllerTest, NestedUnwindKeepsPayload) {
  // Test an outer registration with a pending exception, whose host callback
  // enters a nested registration that throws another exception and catches it
  // to its stack. Both payloads survive a cycle in the nested call. After it,
  // the outer record is the current one again and keeps its payload.
  GC_TEST_ENV(E);
  auto &C = *E.Ctrl;
  const AST::SubType Func(
      AST::FunctionType({ValType(TypeCode::RefNull, TypeCode::AnyRef)}, {}));
  Runtime::Instance::TagInstance Tag(AST::TagType(0, &Func), &Func);
  std::vector<ValVariant> Outer, Inner;
  GC::PendingExnRecord Default;
  GC::PendingExnRecord *Current = &Default;
  auto R1 = C.registerStack(Outer, &Current);
  const auto OuterRef = newNode(E, 1);
  const ValVariant OuterVals[] = {OuterRef};
  Current->set(Tag, 0, OuterVals);
  RefVariant InnerRef;
  {
    const GC::CallbackScope Callback(R1);
    const GC::NativeScope Native(C);
    auto R2 = C.registerStack(Inner, &Current);
    EXPECT_EQ(Current, &R2.getPendingExn());
    InnerRef = newNode(E, 2);
    const ValVariant InnerVals[] = {InnerRef};
    Current->set(Tag, 0, InnerVals);
    EXPECT_TRUE(C.collect());
    EXPECT_TRUE(E.isLive(InnerRef));
    Current->clear();
    Inner.push_back(makeCleanVal(InnerRef));
    EXPECT_TRUE(C.collect());
    EXPECT_TRUE(E.isLive(OuterRef));
    EXPECT_TRUE(E.isLive(InnerRef));
    Inner.clear();
  }
  EXPECT_EQ(Current, &R1.getPendingExn());
  EXPECT_EQ(Current->Tag, &Tag);
  EXPECT_TRUE(C.collect());
  EXPECT_TRUE(E.isLive(OuterRef));
  EXPECT_FALSE(E.isLive(InnerRef));
  Current->clear();
  EXPECT_TRUE(C.collect());
  EXPECT_FALSE(E.isLive(OuterRef));
}

} // namespace
