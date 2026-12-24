// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/gc/GCTeardownTest.cpp - Collector shutdown tests ----===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains tests of the start of the collector workers, of the
/// shutdown of the collector, and of the exit of a process that has one.
///
//===----------------------------------------------------------------------===//

#include "common/defines.h"
#include "common/spdlog.h"
#include "executor/coredump.h"
#include "executor/executor.h"
#include "gc/allocator.h"
#include "gc/controller.h"
#include "runtime/hostfunc.h"
#include "runtime/instance/memory.h"
#include "runtime/instance/module.h"
#include "runtime/instance/table.h"
#include "runtime/refheap.h"
#include "vm/component_vm.h"
#include "vm/vm.h"
#ifdef GC_TEST_CAPI
#include "wasmedge/wasmedge.h"
#endif

#include "../common/gcaccess.h"
#include "../common/logcapture.h"
#include "../common/subprocess.h"
#include "gchelpers.h"
#include "gcmodule.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#if !WASMEDGE_OS_WINDOWS
#include <csignal>
#include <dirent.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#if defined(__SANITIZE_ADDRESS__)
#define GCTEARDOWN_TEST_LSAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define GCTEARDOWN_TEST_LSAN 1
#endif
#endif

#if defined(GCTEARDOWN_TEST_LSAN)
#include <sanitizer/lsan_interface.h>
#endif

namespace {

using namespace std::literals;
using namespace WasmEdge;
using namespace WasmEdge::GCTest;
using GC::ExclusiveState;
using GC::ExclusiveWindow;
using GC::WorkerState;
using HookMember = std::function<void()> GC::Allocator::Hooks::*;

/// Each hook that a cycle without an allocation failure calls.
constexpr std::array<HookMember, 4> kCycleHooks{
    &GC::Allocator::Hooks::PreCycle, &GC::Allocator::Hooks::TracerPause,
    &GC::Allocator::Hooks::PreTerminationCAS,
    &GC::Allocator::Hooks::SweepPause};

/// Number of the runs of a race.
constexpr int kRuns = 100;

void setHook(GC::Allocator &A, HookMember Hook, std::function<void()> F) {
  GC::Allocator::Hooks H;
  H.*Hook = std::move(F);
  A.setHooks(std::move(H));
}

/// A root for `Ref`, so that a cycle has an object to trace.
Expect<GC::RootReservation> makeRoot(GC::Allocator &A, RefVariant Ref) {
  EXPECTED_TRY(auto Root,
               GC::RootReservation::make(A, GC::RootKind::Scoped, &A, 1));
  Root.set(0, Ref);
  Root.commit();
  return Root;
}

TEST(GCTeardownTest, ReleaseUnderLockRunsNoCycle) {
  // Test a request while the thread owns the exclusive token and holds a long
  // lock.
  //
  //   1.  With no worker, the release leaves the request. A later release with
  //       no lock runs the cycle.
  //   2.  With workers, the release wakes one, which runs the cycle.
  forEachWorkerMode([](bool Workers) {
    GC_TEST_ENV(E);
    auto &C = *E.Ctrl;
    ASSERT_TRUE(!Workers || C.tryStartWorkers(true));
    std::atomic<int> Cycles{0};
    std::atomic<std::thread::id> Driver{std::thread::id()};
    setHook(E.alloc(), &GC::Allocator::Hooks::PreCycle, [&] {
      ++Cycles;
      Driver = std::this_thread::get_id();
    });
    std::vector<ValVariant> Stack;
    const auto R = C.registerStack(Stack);
    const auto Dead = newNode(E, 1);
    {
      const GC::LockDepthScope Lock;
      {
        const auto Window = ExclusiveWindow::enter(C, ExclusiveState::Grow);
        ASSERT_TRUE(Window);
        C.requestCycle();
      }
      if (!Workers) {
        EXPECT_EQ(Cycles, 0);
        EXPECT_TRUE(C.isCycleRequested());
        EXPECT_TRUE(E.isLive(Dead));
      }
    }
    if (Workers) {
      const GC::NativeScope Native(C);
      waitFor([&] {
        const auto Now = E.alloc().getPhase();
        return Now.Seq == 1 && Now.Current == GC::Phase::Idle;
      });
      EXPECT_NE(Driver.load(), std::this_thread::get_id());
    } else {
      const auto Window = ExclusiveWindow::enter(C, ExclusiveState::Grow);
      ASSERT_TRUE(Window);
    }
    EXPECT_EQ(Cycles, 1);
    EXPECT_FALSE(C.isCycleRequested());
    EXPECT_FALSE(E.isLive(Dead));
  });
}

TEST(GCTeardownTest, ShutdownAbortsCycle) {
  // Test a shutdown while a hook holds a cycle. The cycle aborts and frees
  // nothing, and the shutdown waits for it. No tracer takes another object.
  // Afterwards no phase is active, and
  // the allocator still works.
  for (size_t I = 0; I < kCycleHooks.size(); ++I) {
    SCOPED_TRACE(I);
    forEachWorkerMode([&](bool Workers) {
      GC_TEST_ENV(E);
      auto &C = *E.Ctrl;
      ASSERT_TRUE(!Workers || C.tryStartWorkers(true));
      const auto Dead = newNode(E, 1);
      const auto Kept = newNode(E, 2, newNode(E, 3));
      const auto Root = makeRoot(E.alloc(), Kept);
      ASSERT_TRUE(Root);
      std::atomic<int> Calls{0};
      std::atomic<bool> Released{false};
      setHook(E.alloc(), kCycleHooks[I], [&] {
        ++Calls;
        waitFor([&] { return C.isShutDown(); });
        letOthersRun();
        Released = true;
      });
      std::thread Driver;
      if (Workers) {
        GCAccess::runCycleOnWorker(C);
      } else {
        Driver = std::thread([&] { EXPECT_FALSE(C.collect()); });
      }
      waitFor([&] { return Calls.load() != 0; });
      C.shutdown();
      EXPECT_TRUE(Released);
      EXPECT_EQ(Calls, 1);
      EXPECT_EQ(E.alloc().getPhase().Current, GC::Phase::Idle);
      if (Driver.joinable()) {
        Driver.join();
      }
      for (const auto &Ref : {Dead, Kept}) {
        EXPECT_TRUE(E.isLive(Ref));
      }
      EXPECT_EQ(getValue(E, Dead), 1U);
      E.alloc().setHooks({});
      const auto New = newNode(E, 4);
      EXPECT_TRUE(E.isLive(New));
      E.alloc().storeRef(getNext(E, Kept), New);
      EXPECT_FALSE(C.collect());
      EXPECT_TRUE(E.isLive(Dead));
    });
  }
}

TEST(GCTeardownTest, ShutdownStopsTracers) {
  // Test a shutdown while the workers trace many objects and the thread that
  // drives the cycle is held.
  //
  //   1.  After the shutdown, no worker takes another object.
  //   2.  The cycle ends only after each worker finished its present object.
  GC_TEST_ENV(E);
  auto &C = *E.Ctrl;
  ASSERT_TRUE(C.tryStartWorkers(true));
  std::vector<GC::RootReservation> Roots;
  for (uint32_t I = 0; I < 2000; ++I) {
    auto Root = makeRoot(E.alloc(), newNode(E, I));
    ASSERT_TRUE(Root);
    Roots.push_back(std::move(*Root));
  }
  std::atomic<int> Traced{0}, Late{0}, Active{0};
  std::thread Driver([&] {
    setHook(E.alloc(), &GC::Allocator::Hooks::TracerPause,
            [&, Self = std::this_thread::get_id()] {
              if (std::this_thread::get_id() == Self) {
                waitFor([&] { return C.isShutDown(); });
                std::this_thread::sleep_for(10ms);
                return;
              }
              ++Active;
              Late += C.isShutDown() ? 1 : 0;
              ++Traced;
              waitFor([&] { return Traced < 8 || C.isShutDown(); });
              if (C.isShutDown()) {
                std::this_thread::sleep_for(40ms);
              }
              --Active;
            });
    EXPECT_FALSE(C.collect());
    EXPECT_EQ(Active, 0);
  });
  waitFor([&] { return Traced.load() >= 8; });
  C.shutdown();
  Driver.join();
  // Each of the four workers can have one that it took before.
  EXPECT_LE(Late, 4);
  EXPECT_LT(Traced, 100);
}

TEST(GCTeardownTest, ShutdownEndsHandshake) {
  // Test a shutdown while a cycle waits for a mutator that does not poll. The
  // shutdown and the cycle do not wait for the mutator.
  //
  //   1.  In the first handshake.
  //   2.  In the second one.
  for (const bool IsFirst : {true, false}) {
    SCOPED_TRACE(IsFirst);
    GC_TEST_ENV(E);
    auto &C = *E.Ctrl;
    const auto Dead = newNode(E, 1);
    std::atomic<bool> Enter{IsFirst}, Running{false}, Leave{false};
    std::thread Mutator([&] {
      waitFor([&] { return Enter.load(); });
      std::vector<ValVariant> Stack;
      const auto R = C.registerStack(Stack);
      Running = true;
      waitFor([&] { return Leave.load(); });
      C.gcSafepoint();
    });
    if (IsFirst) {
      waitFor([&] { return Running.load(); });
    } else {
      setHook(E.alloc(), &GC::Allocator::Hooks::PreTerminationCAS, [&] {
        Enter = true;
        waitFor([&] { return Running.load(); });
      });
    }
    std::thread Driver([&] { EXPECT_FALSE(C.collect()); });
    waitFor([&] { return Running.load() && GCAccess::isStopping(C); });
    C.shutdown();
    EXPECT_FALSE(GCAccess::isStopping(C));
    Driver.join();
    EXPECT_FALSE(Leave);
    Leave = true;
    Mutator.join();
    EXPECT_TRUE(E.isLive(Dead));
    E.alloc().setHooks({});
  }
}

TEST(GCTeardownTest, ShutdownWaitsForToken) {
  // Test a shutdown while another operation owns the exclusive token.
  //
  //   1.  A cycle that waits for the token refuses. The shutdown returns only
  //       after the release of the token.
  //   2.  The handshake of a grow goes on. It still waits for a mutator that
  //       does not poll, and does not wait for the registered thread that runs
  //       the shutdown.

  // A cycle that waits for the token refuses.
  {
    GC_TEST_ENV(E);
    auto &C = *E.Ctrl;
    auto Window = std::make_optional(
        ExclusiveWindow::enter(C, ExclusiveState::HostReader));
    ASSERT_TRUE(*Window);
    std::thread Cycle([&] { EXPECT_FALSE(C.collect()); });
    std::atomic<bool> Done{false};
    std::thread Shutdown([&] {
      C.shutdown();
      Done = true;
    });
    waitFor([&] { return C.isShutDown(); });
    Cycle.join();
    letOthersRun();
    EXPECT_FALSE(Done);
    Window.reset();
    Shutdown.join();
  }

  // The handshake of a grow goes on.
  {
    GC_TEST_ENV(E);
    auto &C = *E.Ctrl;
    std::vector<ValVariant> Stack;
    const auto R = C.registerStack(Stack);
    std::atomic<bool> Running{false}, Leave{false}, Grown{false};
    std::thread Mutator([&] {
      std::vector<ValVariant> Other;
      const auto OtherReg = C.registerStack(Other);
      Running = true;
      waitFor([&] { return Leave.load(); });
      C.gcSafepoint();
    });
    waitFor([&] { return Running.load(); });
    std::thread Grow([&] {
      const auto Window = ExclusiveWindow::enter(C, ExclusiveState::Grow);
      EXPECT_TRUE(Window);
      EXPECT_TRUE(Leave);
      letOthersRun();
      Grown = true;
    });
    waitFor([&] { return GCAccess::isStopping(C); });
    std::thread Release([&] {
      waitFor([&] { return C.isShutDown(); });
      letOthersRun();
      EXPECT_FALSE(Grown);
      Leave = true;
    });
    C.shutdown();
    EXPECT_TRUE(Grown);
    EXPECT_EQ(C.currentMutatorState(), GC::MutatorState::Running);
    Grow.join();
    Release.join();
    Mutator.join();
  }
}

TEST(GCTeardownTest, ShutdownInOwnCycle) {
  // Test a shutdown from a hook of a cycle, on the thread that drives it. The
  // shutdown does not wait for the thread itself, and the cycle then aborts.
  //
  //   1.  On a thread that calls `collect`.
  //   2.  On a worker. A later shutdown joins it.
  for (const auto Hook : {&GC::Allocator::Hooks::PreCycle,
                          &GC::Allocator::Hooks::PreTerminationCAS,
                          &GC::Allocator::Hooks::SweepPause}) {
    forEachWorkerMode([&](bool Workers) {
      GC_TEST_ENV(E);
      auto &C = *E.Ctrl;
      const auto Dead = newNode(E, 1);
      std::atomic<bool> Done{false};
      setHook(E.alloc(), Hook, [&] {
        C.shutdown();
        Done = true;
      });
      if (Workers) {
        ASSERT_TRUE(C.tryStartWorkers(true));
        GCAccess::runCycleOnWorker(C);
        waitFor([&] { return Done.load(); });
        C.shutdown();
      } else {
        EXPECT_FALSE(C.collect());
        EXPECT_TRUE(Done);
      }
      EXPECT_EQ(E.alloc().getPhase().Current, GC::Phase::Idle);
      EXPECT_TRUE(E.isLive(Dead));
      E.alloc().setHooks({});
    });
  }
}

TEST(GCTeardownTest, ShutdownRacesSweep) {
  // Test a shutdown at the start of a sweep. Either the cycle frees the dead
  // object before the shutdown returns, or it frees nothing. Best-effort race.
  for (int Run = 0; Run < kRuns; ++Run) {
    GC_TEST_ENV(E);
    auto &C = *E.Ctrl;
    const auto Dead = newNode(E, 1);
    std::atomic<bool> Held{false};
    setHook(E.alloc(), &GC::Allocator::Hooks::SweepPause, [&] {
      Held = true;
      for (int I = 0; I < Run % 8; ++I) {
        std::this_thread::yield();
      }
    });
    std::atomic<bool> Swept{false};
    std::thread Driver([&] { Swept = C.collect(); });
    waitFor([&] { return Held.load(); });
    C.shutdown();
    const bool IsLive = E.isLive(Dead);
    EXPECT_EQ(E.alloc().getPhase().Current, GC::Phase::Idle);
    Driver.join();
    ASSERT_EQ(Swept, !IsLive);
    ASSERT_EQ(E.isLive(Dead), IsLive);
  }
}

TEST(GCTeardownTest, ShutdownRacesAdmission) {
  // Test a shutdown while threads run cycles in a loop, with and without
  // workers. No cycle runs after the shutdown returned. Best-effort race.
  forEachWorkerMode([](bool Workers) {
    for (int Run = 0; Run < kRuns; ++Run) {
      GC_TEST_ENV(E);
      auto &C = *E.Ctrl;
      ASSERT_TRUE(!Workers || C.tryStartWorkers(true));
      std::atomic<int> Cycles{0};
      std::atomic<bool> Done{false};
      GC::Allocator::Hooks H;
      H.PreCycle = [&] {
        EXPECT_FALSE(Done);
        ++Cycles;
      };
      H.SweepPause = [&] { EXPECT_FALSE(Done); };
      E.alloc().setHooks(std::move(H));
      std::vector<std::thread> Threads;
      for (int I = 0; I < 3; ++I) {
        Threads.emplace_back([&, I] {
          std::vector<ValVariant> Stack;
          std::optional<GC::Registration> R;
          if (I != 0) {
            R.emplace(C, Stack, nullptr);
          }
          while (C.collect()) {
            C.requestCycle();
            C.gcSafepoint();
          }
        });
      }
      waitFor([&] { return Cycles.load() > Run % 4; });
      C.shutdown();
      Done = true;
      EXPECT_EQ(E.alloc().getPhase().Current, GC::Phase::Idle);
      for (auto &T : Threads) {
        T.join();
      }
      E.alloc().setHooks({});
    }
  });
}

TEST(GCTeardownTest, ShutdownRacesContainers) {
  // Test a shutdown while a cycle marks and another thread registers and
  // unregisters tables. The abort waits for the references that the thread
  // still shades, and the thread never hangs. Best-effort race.
  const AST::TableType Type(ValType(TypeCode::RefNull, TypeCode::AnyRef), 70);
  for (int Run = 0; Run < kRuns; ++Run) {
    GC_TEST_ENV(E);
    auto &C = *E.Ctrl;
    ASSERT_TRUE(Run % 2 == 0 || C.tryStartWorkers(true));
    const auto Node = newNode(E, 1);
    const auto Root = makeRoot(E.alloc(), Node);
    ASSERT_TRUE(Root);
    std::atomic<int> Rounds{0};
    std::atomic<bool> Stop{false};
    std::thread Other([&] {
      Runtime::Instance::TableInstance Tab(Type, Node);
      auto &Record = Tab.getContainerRecord();
      Runtime::RefHeap::getGlobal()
          ->getController()
          ->getAllocator()
          .unregisterContainer(Record);
      while (!Stop) {
        E.alloc().registerContainer(Record, nullptr);
        E.alloc().unregisterContainer(Record);
        ++Rounds;
      }
    });
    std::thread Driver([&] {
      while (C.collect()) {
      }
    });
    waitFor([&] { return Rounds.load() > Run % 8; });
    C.shutdown();
    EXPECT_EQ(E.alloc().getPhase().Current, GC::Phase::Idle);
    const int After = Rounds;
    waitFor([&] { return Rounds.load() > After + 1; });
    Stop = true;
    Other.join();
    Driver.join();
    EXPECT_TRUE(E.isLive(Node));
  }
}

TEST(GCTeardownTest, ShutdownDuringWorkerStart) {
  // Test a shutdown while another thread starts the workers. The start succeeds
  // or fails, and a later one fails. Best-effort race.
  for (int Run = 0; Run < kRuns; ++Run) {
    GC_TEST_ENV(E);
    auto &C = *E.Ctrl;
    std::atomic<bool> Ready{false};
    std::thread Starter([&] {
      Ready = true;
      const auto Res = C.tryStartWorkers(Run % 2 == 0);
      if (!Res) {
        EXPECT_EQ(Res.error(), ErrCode::Value::RuntimeInitFailed);
      }
    });
    waitFor([&] { return Ready.load(); });
    for (int I = 0; I < Run % 8; ++I) {
      std::this_thread::yield();
    }
    C.shutdown();
    EXPECT_EQ(C.getWorkerState(), WorkerState::ShutDown);
    Starter.join();
    const auto Late = C.tryStartWorkers(true);
    ASSERT_FALSE(Late);
    EXPECT_EQ(Late.error(), ErrCode::Value::RuntimeInitFailed);
    EXPECT_EQ(C.getWorkerState(), WorkerState::ShutDown);
  }
}

#if !WASMEDGE_OS_WINDOWS

/// Time limit of a child of the exit tests.
constexpr std::chrono::seconds kChildLimit = 30s;

/// Exit codes of a child.
constexpr int kExitedInHost = 41;
constexpr int kLateFailure = 42;

/// Run `Body` in a child and check its exit code. Returns the output of the
/// child, or nothing in a child of a later call, which skips this one.
std::optional<std::string> expectExit(const std::function<int()> &Body,
                                      int Code = 0,
                                      std::chrono::seconds Limit = 60s) {
  const auto Res = Subprocess::runChild(Body, Limit);
  if (std::getenv(Subprocess::Detail::kChildVar) != nullptr) {
    return std::nullopt;
  }
  EXPECT_FALSE(Res.TimedOut) << Res.Output;
  EXPECT_EQ(Res.ExitCode, Code) << Res.Output;
  return Res.Output;
}

GC::Controller &getController() {
  return *Runtime::RefHeap::getGlobal()->getController();
}

/// Word of a new struct of the process with no fields set.
uint64_t newGlobalNode() {
  auto &A = getController().getAllocator();
  auto Slot = A.reserve(Runtime::HeapKind::Struct, getNodeType(), 0,
                        2 * sizeof(uint64_t));
  return Slot ? A.publish(std::move(*Slot)).getOffset() : 0;
}

/// Let a worker of the process drive a cycle until `Hook`, which calls `F`.
void holdWorkerCycle(HookMember Hook, std::function<void()> F) {
  static std::atomic<bool> Held{false};
  auto &C = getController();
  EXPECT_TRUE(C.tryStartWorkers(true));
  setHook(C.getAllocator(), Hook, [F = std::move(F)] {
    Held = true;
    F();
  });
  GCAccess::runCycleOnWorker(C);
  waitFor([] { return Held.load(); });
}

/// Calls a function when the static objects of the child end. An object that
/// exists before the first use of the runtime ends after the shutdown.
class AtEnd {
public:
  ~AtEnd() {
    if (Func && !Func()) {
      _exit(kLateFailure);
    }
  }
  std::function<bool()> Func;
};
/// Call `F` at the end of the child. The result tells whether it passed.
void callAtEnd(std::function<bool()> F) {
  static AtEnd Last;
  Last.Func = std::move(F);
}

/// A VM with a module that calls the host function `OnCall` two times.
class HostVM {
public:
  HostVM() {
    EXPECT_EQ(Host.getHostAddError(), std::nullopt);
    Host.addHostFunc("first", std::make_unique<HostCall>(OnCall));
    Host.addHostFunc("second", std::make_unique<HostCall>(OnCall));
    EXPECT_TRUE(Machine.registerModule(Host));
  }

  bool load() {
    return Machine.loadWasm(getCode()) && Machine.validate() &&
           Machine.instantiate();
  }
  bool run() { return Machine.execute("run").has_value(); }

  static Span<const Byte> getCode() {
    // (module
    //   (import "host" "first" (func $first))
    //   (import "host" "second" (func $second))
    //   (func (export "run") (call $first) (call $second)))
    static constexpr std::array<Byte, 67> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
        0x00, 0x00, 0x02, 0x1c, 0x02, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x05, 0x66,
        0x69, 0x72, 0x73, 0x74, 0x00, 0x00, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x06,
        0x73, 0x65, 0x63, 0x6f, 0x6e, 0x64, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00,
        0x07, 0x07, 0x01, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x02, 0x0a, 0x08, 0x01,
        0x06, 0x00, 0x10, 0x00, 0x10, 0x01, 0x0b};
    return Wasm;
  }

  std::function<void()> OnCall;

private:
  class HostCall : public Runtime::HostFunction<HostCall> {
  public:
    explicit HostCall(const std::function<void()> &F) noexcept : Func(F) {}
    Expect<void> body(const Runtime::CallingFrame &) {
      if (Func) {
        Func();
      }
      return {};
    }

  private:
    const std::function<void()> &Func;
  };

  Runtime::Instance::ModuleInstance Host{"host"};

public:
  VM::VM Machine{Configure()};
};

/// Holds the mutex of the worker starts on another thread.
class StartBlocker {
public:
  StartBlocker()
      : Holder([this] {
          const std::lock_guard Lock(
              GCAccess::getWorkerStartMutex(getController()));
          Held = true;
          waitFor([this] { return Released.load(); });
        }) {
    waitFor([this] { return Held.load(); });
  }
  ~StartBlocker() { release(); }
  void release() {
    Released = true;
    if (Holder.joinable()) {
      Holder.join();
    }
  }

private:
  std::atomic<bool> Held{false}, Released{false};
  std::thread Holder;
};

// (component)
constexpr std::array<Byte, 8> kEmptyComponent{0x00, 0x61, 0x73, 0x6d,
                                              0x0d, 0x00, 0x01, 0x00};

// (component
//   (core module $m (func (export "f")))
//   (core instance $i (instantiate $m))
//   (func (export "f") (canon lift (core func $i "f"))))
constexpr std::array<Byte, 80> kFuncComponent{
    0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x1f, 0x00, 0x61,
    0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60, 0x00, 0x00,
    0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01, 0x66, 0x00, 0x00, 0x0a,
    0x04, 0x01, 0x02, 0x00, 0x0b, 0x02, 0x04, 0x01, 0x00, 0x00, 0x00, 0x06,
    0x07, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x66, 0x07, 0x05, 0x01, 0x40,
    0x00, 0x01, 0x00, 0x08, 0x06, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0b,
    0x07, 0x01, 0x00, 0x01, 0x66, 0x01, 0x00, 0x00};

Configure getComponentConf() {
  Configure Conf;
  Conf.addProposal(Proposal::Component);
  return Conf;
}

/// A file with the bytes of a module, in the working directory.
class WasmFile {
public:
  explicit WasmFile(Span<const Byte> Code)
      : Path("teardown-" + std::to_string(::getpid()) + "-" +
             std::to_string(Code.size()) + ".wasm") {
    std::ofstream(Path, std::ios::binary)
        .write(reinterpret_cast<const char *>(Code.data()),
               static_cast<std::streamsize>(Code.size()));
  }
  ~WasmFile() {
    std::error_code Error;
    std::filesystem::remove(Path, Error);
  }
  const std::filesystem::path Path;
};

/// The objects that the calls of the entry test use. Nothing here starts the
/// workers.
struct EntryEnv {
  EntryEnv() {
    const StartBlocker Blocker;
    EXPECT_TRUE(Core.load());
    EXPECT_TRUE(Core.run());
    Run = Core.Machine.getActiveModule()->findFuncExports("run");
    EXPECT_TRUE(Core.Machine.registerModule("core", Core.getCode()));
    if (auto Mod = Loader::Loader(Configure()).parseModule(Core.getCode())) {
      EXPECT_TRUE(Validator::Validator(Configure()).validate(**Mod));
      Module = std::move(*Mod);
    }
    for (const auto *Name : {"first", "second"}) {
      struct Nothing : Runtime::HostFunction<Nothing> {
        Expect<void> body(const Runtime::CallingFrame &) { return {}; }
      };
      Host.addHostFunc(Name, std::make_unique<Nothing>());
    }
    EXPECT_TRUE(Ex.registerModule(Store, Host));

    const auto Conf = getComponentConf();
    const auto Parse = [&Conf](Span<const Byte> Code) {
      auto Comp = Loader::Loader(Conf).parseComponent(Code);
      EXPECT_TRUE(Comp);
      if (Comp) {
        EXPECT_TRUE(Validator::Validator(Conf).validate(**Comp));
      }
      return Comp ? std::move(*Comp) : nullptr;
    };
    Empty = Parse(kEmptyComponent);
    Comp = Parse(kFuncComponent);
    EXPECT_TRUE(CompVM.registerComponent("comp", kFuncComponent));
    EXPECT_TRUE(CompVM.loadWasm(kFuncComponent) && CompVM.validate() &&
                CompVM.instantiate());
    if (auto Inst = CompExec.instantiateComponent(CompStore, *Comp)) {
      CompInst = std::move(*Inst);
    }
  }

  HostVM Core;
  const Runtime::Instance::FunctionInstance *Run = nullptr;
  std::unique_ptr<AST::Module> Module;
  Executor::Executor Ex{Configure()};
  Runtime::StoreManager Store;
  Runtime::Instance::ModuleInstance Host{"host"};
  WasmFile CoreFile{HostVM::getCode()};

  std::unique_ptr<AST::Component::Component> Empty, Comp;
  VM::ComponentVM CompVM{getComponentConf()};
  Executor::Executor CompCore{getComponentConf()};
  Executor::ComponentExecutor CompExec{CompCore};
  Runtime::Component::StoreManager CompStore;
  std::unique_ptr<Runtime::Instance::ComponentInstance> CompInst;
  WasmFile CompFile{kFuncComponent};
};

TEST(GCTeardownTest, EntriesStartWorkers) {
  // Test that each public call that runs guest code starts the workers of the
  // process, and that the other ones do not. Each call has its own process.
  struct Call {
    const char *Name;
    bool Starts;
    bool (*Func)(EntryEnv &);
  };
  const Call Calls[] = {
      {"VM load and validate", false,
       [](EntryEnv &E) {
         return E.Core.Machine.loadWasm(E.Core.getCode()) &&
                E.Core.Machine.validate();
       }},
      {"VM::registerModule, import", false,
       [](EntryEnv &E) {
         static const Runtime::Instance::ModuleInstance Other("other");
         return E.Core.Machine.registerModule(Other).has_value();
       }},
      {"VM::registerModule, path", true,
       [](EntryEnv &E) {
         return E.Core.Machine.registerModule("a", E.CoreFile.Path).has_value();
       }},
      {"VM::registerModule, code", true,
       [](EntryEnv &E) {
         return E.Core.Machine.registerModule("a", E.Core.getCode())
             .has_value();
       }},
      {"VM::registerModule, AST", true,
       [](EntryEnv &E) {
         return E.Core.Machine.registerModule("a", *E.Module).has_value();
       }},
      {"VM::runWasmFile, path", true,
       [](EntryEnv &E) {
         return E.Core.Machine.runWasmFile(E.CoreFile.Path, "run").has_value();
       }},
      {"VM::runWasmFile, code", true,
       [](EntryEnv &E) {
         return E.Core.Machine.runWasmFile(E.Core.getCode(), "run").has_value();
       }},
      {"VM::runWasmFile, AST", true,
       [](EntryEnv &E) {
         return E.Core.Machine.runWasmFile(*E.Module, "run").has_value();
       }},
      {"VM::instantiate", true,
       [](EntryEnv &E) { return E.Core.Machine.instantiate().has_value(); }},
      {"VM::execute", true,
       [](EntryEnv &E) { return E.Core.Machine.execute("run").has_value(); }},
      {"VM::execute, named module", true,
       [](EntryEnv &E) {
         return E.Core.Machine.execute("core", "run").has_value();
       }},
      {"VM::asyncExecute", true,
       [](EntryEnv &E) {
         return E.Core.Machine.asyncExecute("run").get().has_value();
       }},
      {"Executor::instantiateModule", true,
       [](EntryEnv &E) {
         return E.Ex.instantiateModule(E.Store, *E.Module).has_value();
       }},
      {"Executor::instantiateModule, finder", true,
       [](EntryEnv &E) {
         Runtime::Instance::ModuleInstance Inst("");
         return E.Ex
             .instantiateModule([&E](std::string_view) { return &E.Host; },
                                Inst, *E.Module)
             .has_value();
       }},
      {"Executor::registerModule", true,
       [](EntryEnv &E) {
         return E.Ex.registerModule(E.Store, *E.Module, "a").has_value();
       }},
      {"Executor::invoke", true,
       [](EntryEnv &E) { return E.Ex.invoke(E.Run, {}, {}).has_value(); }},
      {"Executor::asyncInvoke", true,
       [](EntryEnv &E) {
         return E.Ex.asyncInvoke(E.Run, {}, {}).get().has_value();
       }},
      {"ComponentVM load and validate", false,
       [](EntryEnv &E) {
         return E.CompVM.loadWasm(kFuncComponent) && E.CompVM.validate();
       }},
      {"ComponentVM::registerComponent, instance", false,
       [](EntryEnv &E) {
         static const Runtime::Instance::ComponentInstance Other("other");
         return E.CompVM.registerComponent(Other).has_value();
       }},
      {"ComponentVM::registerComponent, path", true,
       [](EntryEnv &E) {
         return E.CompVM.registerComponent("a", E.CompFile.Path).has_value();
       }},
      {"ComponentVM::registerComponent, code", true,
       [](EntryEnv &E) {
         return E.CompVM.registerComponent("a", kFuncComponent).has_value();
       }},
      {"ComponentVM::registerComponent, AST", true,
       [](EntryEnv &E) {
         return E.CompVM.registerComponent("a", *E.Comp).has_value();
       }},
      {"ComponentVM::instantiate", true,
       [](EntryEnv &E) { return E.CompVM.instantiate().has_value(); }},
      {"ComponentVM::execute", true,
       [](EntryEnv &E) { return E.CompVM.execute("f").has_value(); }},
      {"ComponentVM::execute, named component", true,
       [](EntryEnv &E) { return E.CompVM.execute("comp", "f").has_value(); }},
      {"ComponentVM::asyncExecute", true,
       [](EntryEnv &E) {
         return E.CompVM.asyncExecute("f").get().has_value();
       }},
      // With no core module in it, only the component executor can start them.
      {"ComponentExecutor::instantiateComponent", true,
       [](EntryEnv &E) {
         return E.CompExec.instantiateComponent(E.CompStore, *E.Empty)
             .has_value();
       }},
      {"ComponentExecutor::registerComponent", true,
       [](EntryEnv &E) {
         return E.CompExec.registerComponent(E.CompStore, *E.Empty, "a")
             .has_value();
       }},
      {"ComponentExecutor::invoke", true, [](EntryEnv &E) {
         return E.CompExec.invoke(E.CompInst->findFunction("f"), {}, {})
             .has_value();
       }}};
  for (const auto &C : Calls) {
    SCOPED_TRACE(C.Name);
    expectExit([&C] {
      EntryEnv E;
      EXPECT_EQ(getController().getWorkerState(), WorkerState::NotStarted);
      EXPECT_TRUE(C.Func(E));
      EXPECT_EQ(getController().getWorkerState(),
                C.Starts ? WorkerState::Running : WorkerState::NotStarted);
      return 0;
    });
  }
}

TEST(GCTeardownTest, RegisterDuringWorkerStart) {
  // Test a registration from a host function of a locked VM.
  //
  //   1.  Another thread holds the mutex of the worker starts. The registration
  //       does not wait.
  //   2.  The mutex is free. The registration starts no worker.
  //   3.  The same in the finalizer of a module, with no VM lock.
  expectExit([] {
    HostVM Outer, Inner;
    StartBlocker Blocker;
    EXPECT_TRUE(Outer.load());
    int Calls = 0;
    Outer.OnCall = [&] {
      if (++Calls == 2) {
        Blocker.release();
      }
      EXPECT_GT(GC::Controller::getLockDepth(), 0U);
      EXPECT_TRUE(Inner.Machine.registerModule(Calls == 1 ? "a" : "b",
                                               HostVM::getCode()));
      EXPECT_EQ(getController().getWorkerState(), WorkerState::NotStarted);
    };
    EXPECT_TRUE(Outer.run());
    EXPECT_EQ(Calls, 2);
    auto Finalizer = [](void *Data) {
      EXPECT_TRUE(static_cast<HostVM *>(Data)->Machine.registerModule(
          "c", HostVM::getCode()));
      EXPECT_EQ(getController().getWorkerState(), WorkerState::NotStarted);
    };
    std::make_unique<Runtime::Instance::ModuleInstance>("last", &Inner,
                                                        Finalizer)
        .reset();
    // The next outermost call starts them.
    Outer.OnCall = nullptr;
    EXPECT_TRUE(Outer.run());
    EXPECT_EQ(getController().getWorkerState(), WorkerState::Running);
    return 0;
  });
}

TEST(GCTeardownTest, EntriesRunUnderThreadLimit) {
  // Test calls after a failed start of the workers.
  //
  //   1.  They succeed, and there is one line in the log.
  //   2.  They do not try again, also when a start can succeed.
  //   3.  An explicit start tries again.
#if WASMEDGE_OS_LINUX
  constexpr int kNoLimit = 77;
  Subprocess::ChildLimits Limits;
  Limits.Threads = 1;
  const auto Res = Subprocess::runChild(
      [] {
        try {
          std::thread([] {}).join();
          return kNoLimit;
        } catch (const std::system_error &) {
        }
        spdlog::set_level(spdlog::level::warn);
        HostVM Machine;
        EXPECT_TRUE(Machine.load());
        for (int I = 0; I < 3; ++I) {
          EXPECT_TRUE(Machine.run());
        }
        EXPECT_EQ(getController().getWorkerState(), WorkerState::Failed);
        EXPECT_TRUE(Subprocess::raiseLimit(RLIMIT_NPROC));
        for (int I = 0; I < 3; ++I) {
          EXPECT_TRUE(Machine.run());
          EXPECT_EQ(getController().getWorkerState(), WorkerState::Failed);
        }
        // An entry that read the state before the failure gets here.
        EXPECT_TRUE(getController().tryStartWorkers(false));
        EXPECT_EQ(getController().getWorkerState(), WorkerState::Failed);
        EXPECT_TRUE(getController().tryStartWorkers(true));
        EXPECT_EQ(getController().getWorkerState(), WorkerState::Running);
        return 0;
      },
      60s, Limits);
  if (Res.ExitCode == kNoLimit) {
    GTEST_SKIP() << "this host or user has no thread limit for a process";
  }
  EXPECT_FALSE(Res.TimedOut);
  EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
  const std::string_view Line = "The threads of the garbage collector";
  const auto First = Res.Output.find(Line);
  ASSERT_NE(First, std::string::npos) << Res.Output;
  EXPECT_EQ(Res.Output.find(Line, First + 1), std::string::npos) << Res.Output;
#else
  GTEST_SKIP() << "the thread limit needs Linux";
#endif
}

#if WASMEDGE_OS_LINUX
int countThreads() {
  int Count = 0;
  if (DIR *Dir = opendir("/proc/self/task")) {
    while (const dirent *Entry = readdir(Dir)) {
      Count += Entry->d_name[0] != '.' ? 1 : 0;
    }
    closedir(Dir);
  }
  return Count;
}
#endif

#if WASMEDGE_OS_LINUX
/// Number of the threads after it did not change for a while. A joined thread
/// can still be in the list for a moment.
int countSettledThreads() {
  int Count = countThreads();
  for (int Same = 0, I = 0; Same < 50 && I < 5000; ++I) {
    std::this_thread::sleep_for(1ms);
    const int Now = countThreads();
    Same = Now == Count ? Same + 1 : 0;
    Count = Now;
  }
  return Count;
}
#endif

TEST(GCTeardownTest, ExitJoinsWorkers) {
  // Test the threads of the workers.
  //
  //   1.  There are at most four, on each host.
  //   2.  The exit ends them.
#if WASMEDGE_OS_LINUX
  expectExit([] {
    // A sanitizer can start its own thread with the first one of the process.
    std::thread([] {}).join();
    static const int Before = countSettledThreads();
    callAtEnd([] {
      // A joined thread can still be in the list for a moment.
      for (int I = 0; I < 1000 && countThreads() > Before; ++I) {
        std::this_thread::sleep_for(1ms);
      }
      return countThreads() == Before;
    });
    EXPECT_TRUE(getController().tryStartWorkers(true));
    EXPECT_GE(countThreads(), Before + 1);
    EXPECT_LE(countThreads(), Before + 4);
    return 0;
  });
#else
  GTEST_SKIP() << "the thread count needs Linux";
#endif
}

TEST(GCTeardownTest, LateStaticDestructorCalls) {
  // Test calls of the runtime from a static destructor that runs after the
  // shutdown.
  //
  //   1.  A VM still runs a function, and an allocation with room succeeds.
  //   2.  A collection does nothing. An allocation that needs one fails.
  //   3.  A grow, a restore, a capture, and a worker start fail.
  expectExit([] {
    callAtEnd([] {
      bool IsOk = true;
      const auto Check = [&IsOk](bool Passed, const char *What) {
        if (!Passed) {
          std::fprintf(stderr, "late call: %s\n", What);
          IsOk = false;
        }
      };
      const auto IsRefused = [](const auto &Res) {
        return !Res && Res.error() == ErrCode::Value::RuntimeInitFailed;
      };
      auto &C = getController();
      Check(C.isShutDown(), "the guard did not run");

      Executor::Executor Ex{Configure()};
      struct Count : Runtime::HostFunction<Count> {
        Expect<uint32_t> body(const Runtime::CallingFrame &) { return 7; }
      };
      Runtime::Instance::ModuleInstance Host("late");
      Host.addHostFunc("count", std::make_unique<Count>());
      const auto Res = Ex.invoke(Host.findFuncExports("count"), {}, {});
      Check(Res && (*Res)[0].first.get<uint32_t>() == 7, "invoke");
      const uint64_t Dead = newGlobalNode();
      Check(Dead != 0, "allocation");

      Check(!GCAccess::runCycle(C), "cycle");
      Check(!C.collect(), "collect");
      Check(Runtime::RefHeap::getGlobal()->isLiveObject(Dead), "object");
      auto &A = C.getAllocator();
      A.setHeapLimit(A.getLiveBytes());
      const auto Full = A.reserve(Runtime::HeapKind::Struct, getNodeType(), 0,
                                  2 * sizeof(uint64_t));
      Check(!Full && Full.error() == ErrCode::Value::RefHeapFull, "limit");

      Runtime::Instance::TableInstance Tab(
          AST::TableType(ValType(TypeCode::RefNull, TypeCode::AnyRef), 1));
      Check(!Tab.growTable(1, {}), "grow");
      Check(Tab.growTable(0, {}) == 1U, "grow by zero");
      Check(Tab.getSize() == 1, "size");
      std::array<Runtime::Instance::ModuleInstance *, 1> Targets{&Host};
      Check(IsRefused(Coredump::restore({Targets, "none"})), "restore");
      const std::array<const Runtime::Instance::ModuleInstance *, 1> Sources{
          &Host};
      Coredump::Request Req;
      Req.Modules = Sources;
      for (const auto Window :
           {ExclusiveState::HostReader, ExclusiveState::Stopping}) {
        Check(IsRefused(Coredump::captureModule(Req, Window)), "capture");
      }
      Check(IsRefused(C.tryStartWorkers(true)), "worker start");
      Check(C.getWorkerState() == WorkerState::ShutDown, "worker state");
      return IsOk;
    });
    HostVM Machine;
    EXPECT_TRUE(Machine.load());
    EXPECT_EQ(getController().getWorkerState(), WorkerState::Running);
    return 0;
  });
}

TEST(GCTeardownTest, ExitAbortsWorkerCycle) {
  // Test a normal exit while a worker holds a cycle. The worker sees the
  // shutdown, logs, and goes on. The exit waits for it, and the cycle frees
  // nothing.
  for (size_t I = 0; I < kCycleHooks.size(); ++I) {
    SCOPED_TRACE(I);
    const auto Output = expectExit([I] {
      static uint64_t Dead = 0;
      static std::atomic<bool> Logged{false};
      callAtEnd([] {
        return Logged && Runtime::RefHeap::getGlobal()->isLiveObject(Dead) &&
               getController().getAllocator().getPhase().Current ==
                   GC::Phase::Idle;
      });
      Dead = newGlobalNode();
      static const uint64_t Kept = newGlobalNode();
      RefVariant Ref;
      *Runtime::RefSlot::word(Ref) = Kept;
      static const auto Root = makeRoot(getController().getAllocator(), Ref);
      holdWorkerCycle(kCycleHooks[I], [] {
        waitFor([] { return getController().isShutDown(); });
        letOthersRun();
        spdlog::error("a line of the worker"sv);
        Logged = true;
      });
      return 0;
    });
    if (Output) {
      EXPECT_NE(Output->find("a line of the worker"), std::string::npos);
    }
  }
}

TEST(GCTeardownTest, ExitFromCycleHook) {
  // Test `std::exit` on the thread that drives a cycle, in a hook of it.
  for (const bool OnWorker : {false, true}) {
    SCOPED_TRACE(OnWorker);
    expectExit(
        [OnWorker]() -> int {
          auto &C = getController();
          const auto Exit = [] { std::exit(kExitedInHost); };
          if (OnWorker) {
            EXPECT_TRUE(C.tryStartWorkers(true));
            setHook(C.getAllocator(), &GC::Allocator::Hooks::SweepPause, Exit);
            GCAccess::runCycleOnWorker(C);
            while (true) {
              std::this_thread::sleep_for(1s);
            }
          }
          setHook(C.getAllocator(), &GC::Allocator::Hooks::SweepPause, Exit);
          GCAccess::runCycle(C);
          return 0;
        },
        kExitedInHost);
  }
}

TEST(GCTeardownTest, ExitFromHookUnderMutex) {
  // Test `std::exit` in a host function of a VM, whose mutex the thread holds.
  // In the second run, a worker drives a cycle at the same time.
  for (const bool InCycle : {false, true}) {
    SCOPED_TRACE(InCycle);
    expectExit(
        [InCycle] {
          HostVM Machine;
          EXPECT_TRUE(Machine.load());
          Machine.OnCall = [InCycle] {
            EXPECT_GT(GC::Controller::getLockDepth(), 0U);
            if (InCycle) {
              holdWorkerCycle(&GC::Allocator::Hooks::SweepPause, [] {
                waitFor([] { return getController().isShutDown(); });
              });
            }
            std::exit(testing::Test::HasFailure() ? 1 : kExitedInHost);
          };
          Machine.run();
          return 0;
        },
        kExitedInHost);
  }
}

TEST(GCTeardownTest, QuickExitSkipsGuard) {
  // Test an end of the process that runs no static destructor, after a VM ran.
  // It does not wait for a cycle that never ends.
  for (const bool IsQuick : {true, false}) {
#if !WASMEDGE_OS_LINUX
    if (IsQuick) {
      continue;
    }
#endif
    SCOPED_TRACE(IsQuick);
    expectExit(
        [IsQuick] {
          HostVM Machine;
          EXPECT_TRUE(Machine.load());
          EXPECT_TRUE(Machine.run());
          holdWorkerCycle(&GC::Allocator::Hooks::SweepPause, [] {
            while (true) {
              std::this_thread::sleep_for(1s);
            }
          });
          const int Code = testing::Test::HasFailure() ? 1 : kExitedInHost;
#if WASMEDGE_OS_LINUX
          if (IsQuick) {
            std::quick_exit(Code);
          }
#else
          static_cast<void>(IsQuick);
#endif
          _exit(Code);
          return 0;
        },
        kExitedInHost);
  }
}

TEST(GCTeardownTest, ForkedChildExits) {
  // Test a child after `fork`, which has no other thread. Its exit waits for
  // nothing, also if a worker of the parent holds a cycle.
  //
  //   1.  The workers run, and one holds a cycle.
  //   2.  No worker started, and a cycle ran.
  //   3.  The child calls `_exit`.
  for (const int Case : {1, 2, 3}) {
    SCOPED_TRACE(Case);
    expectExit([Case] {
      static std::atomic<bool> Resumed{false};
      auto &C = getController();
      if (Case == 2) {
        EXPECT_TRUE(GCAccess::runCycle(C));
        EXPECT_EQ(C.getWorkerState(), WorkerState::NotStarted);
      } else {
        holdWorkerCycle(&GC::Allocator::Hooks::SweepPause,
                        [] { waitFor([] { return Resumed.load(); }); });
      }
      // The sanitizers check the child at its exit, and there the threads of
      // the parent are gone.
      const pid_t Child = ::fork();
      if (Child == 0) {
        if (Case == 3) {
          _exit(kExitedInHost);
        }
        std::atexit([] {
          if (getController().isShutDown()) {
            _exit(kLateFailure);
          }
        });
        std::exit(kExitedInHost);
      }
      int Status = 0;
      pid_t Ended = 0;
      const auto Deadline = std::chrono::steady_clock::now() + 20s;
      while ((Ended = ::waitpid(Child, &Status, WNOHANG)) == 0 &&
             std::chrono::steady_clock::now() < Deadline) {
        std::this_thread::sleep_for(1ms);
      }
      if (Ended == 0) {
        ADD_FAILURE() << "the child does not end";
        ::kill(Child, SIGKILL);
        ::waitpid(Child, &Status, 0);
      } else {
        EXPECT_TRUE(WIFEXITED(Status));
        EXPECT_EQ(WEXITSTATUS(Status), kExitedInHost);
      }
      Resumed = true;
      return 0;
    });
  }
}

TEST(GCTeardownTest, ExitRacesOperations) {
  // Test an exit at some time while other threads work. Each process ends. No
  // thread logs, because the logger can be gone. Best-effort race.
  //
  //   1.  One thread grows a table, and one holds the entry lock of the table
  //       again and again.
  //   2.  One thread runs cycles, one is a mutator, and one starts the workers.
  for (int Run = 0; Run < 10; ++Run) {
    SCOPED_TRACE(Run);
    expectExit([Run] {
      static Runtime::Instance::TableInstance &Tab =
          *new Runtime::Instance::TableInstance(
              AST::TableType(ValType(TypeCode::RefNull, TypeCode::AnyRef), 1));
      static std::atomic<int> Started{0};
      std::thread([] {
        ++Started;
        while (Tab.growTable(1, {})) {
        }
      }).detach();
      std::thread([] {
        ++Started;
        while (true) {
          {
            const Runtime::ContainerRecord::ReadLock Entries(
                Tab.getContainerRecord());
            std::this_thread::sleep_for(200us);
          }
          std::this_thread::yield();
        }
      }).detach();
      std::thread([] {
        ++Started;
        while (GCAccess::runCycle(getController())) {
        }
      }).detach();
      std::thread([] {
        std::vector<ValVariant> Stack;
        const auto R = getController().registerStack(Stack);
        ++Started;
        while (true) {
          getController().gcSafepoint();
        }
      }).detach();
      waitFor([] { return Started.load() == 4; });
      std::thread([] {
        static_cast<void>(getController().tryStartWorkers(true));
      }).detach();
      std::this_thread::sleep_for(std::chrono::microseconds(300 * Run));
      return 0;
    });
  }
}

// (module
//   (table $t (export "t") 1 100000 funcref)
//   (elem (i32.const 0) $f)
//   (func $f (export "f"))
//   (func (export "grow") (param $n i32) (result i32)
//     (table.grow $t (ref.null func) (local.get $n)))
//   (func (export "size") (result i32) (table.size $t))
//   (func (export "spin") (param $n i32) (result i32) (local $s i32)
//     (loop $l
//       (local.set $s (i32.add (local.get $s) (local.get $n)))
//       (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
//     (local.get $s))
//   (func (export "trap") unreachable)
//   (func (export "growall")
//     (loop $l
//       (drop (table.grow $t (ref.null func) (i32.const 1)))
//       (br $l)))
//   (func (export "forever") (loop $l (br $l))))
const std::array<Byte, 186> kTableWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x03, 0x60,
    0x00, 0x00, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x60, 0x00, 0x01, 0x7f, 0x03,
    0x08, 0x07, 0x00, 0x01, 0x02, 0x01, 0x00, 0x00, 0x00, 0x04, 0x07, 0x01,
    0x70, 0x01, 0x01, 0xa0, 0x8d, 0x06, 0x07, 0x39, 0x08, 0x01, 0x74, 0x01,
    0x00, 0x01, 0x66, 0x00, 0x00, 0x04, 0x67, 0x72, 0x6f, 0x77, 0x00, 0x01,
    0x04, 0x73, 0x69, 0x7a, 0x65, 0x00, 0x02, 0x04, 0x73, 0x70, 0x69, 0x6e,
    0x00, 0x03, 0x04, 0x74, 0x72, 0x61, 0x70, 0x00, 0x04, 0x07, 0x67, 0x72,
    0x6f, 0x77, 0x61, 0x6c, 0x6c, 0x00, 0x05, 0x07, 0x66, 0x6f, 0x72, 0x65,
    0x76, 0x65, 0x72, 0x00, 0x06, 0x09, 0x07, 0x01, 0x00, 0x41, 0x00, 0x0b,
    0x01, 0x00, 0x0a, 0x4a, 0x07, 0x02, 0x00, 0x0b, 0x09, 0x00, 0xd0, 0x70,
    0x20, 0x00, 0xfc, 0x0f, 0x00, 0x0b, 0x05, 0x00, 0xfc, 0x10, 0x00, 0x0b,
    0x19, 0x01, 0x01, 0x7f, 0x03, 0x40, 0x20, 0x01, 0x20, 0x00, 0x6a, 0x21,
    0x01, 0x20, 0x00, 0x41, 0x01, 0x6b, 0x22, 0x00, 0x0d, 0x00, 0x0b, 0x20,
    0x01, 0x0b, 0x03, 0x00, 0x00, 0x0b, 0x0f, 0x00, 0x03, 0x40, 0xd0, 0x70,
    0x41, 0x01, 0xfc, 0x0f, 0x00, 0x1a, 0x0c, 0x00, 0x0b, 0x0b, 0x07, 0x00,
    0x03, 0x40, 0x0c, 0x00, 0x0b, 0x0b};

// (module
//   (type $v (func))
//   (table $t (export "t") 2 8 (ref $v) (ref.func $a))
//   (elem declare func $a $b)
//   (func $a (type $v))
//   (func $b (type $v))
//   (func (export "grow") (param $n i32) (result i32)
//     (table.grow $t (ref.func $b) (local.get $n)))
//   (func (export "fill") (param $n i32)
//     (loop $l
//       (local.set $n (i32.sub (local.get $n) (i32.const 1)))
//       (table.set $t (local.get $n) (ref.func $b))
//       (br_if $l (local.get $n)))))
const std::array<Byte, 114> kFuncTableWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x03, 0x60,
    0x00, 0x00, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x60, 0x01, 0x7f, 0x00, 0x03,
    0x05, 0x04, 0x00, 0x00, 0x01, 0x02, 0x04, 0x0b, 0x01, 0x40, 0x00, 0x64,
    0x00, 0x01, 0x02, 0x08, 0xd2, 0x00, 0x0b, 0x07, 0x13, 0x03, 0x01, 0x74,
    0x01, 0x00, 0x04, 0x67, 0x72, 0x6f, 0x77, 0x00, 0x02, 0x04, 0x66, 0x69,
    0x6c, 0x6c, 0x00, 0x03, 0x09, 0x06, 0x01, 0x03, 0x00, 0x02, 0x00, 0x01,
    0x0a, 0x28, 0x04, 0x02, 0x00, 0x0b, 0x02, 0x00, 0x0b, 0x09, 0x00, 0xd2,
    0x01, 0x20, 0x00, 0xfc, 0x0f, 0x00, 0x0b, 0x16, 0x00, 0x03, 0x40, 0x20,
    0x00, 0x41, 0x01, 0x6b, 0x21, 0x00, 0x20, 0x00, 0xd2, 0x01, 0x26, 0x00,
    0x20, 0x00, 0x0d, 0x00, 0x0b, 0x0b};

/// Number of the children of a loop test, and of an exit race.
constexpr int kLoopRuns = 50;
constexpr int kRaceRuns = 20;

/// Run `Body` in a child for each run, with the number of the run.
void expectExits(const std::function<int(int)> &Body, int Runs = kLoopRuns) {
  for (int Run = 0; Run < Runs; ++Run) {
    SCOPED_TRACE(Run);
    expectExit([&Body, Run] { return Body(Run); }, 0, kChildLimit);
  }
}

/// Sleep for a time from zero to two milliseconds, which depends on `Run`.
void sleepForRun(int Run) {
  std::this_thread::sleep_for(std::chrono::microseconds(Run * 397 % 2000));
}

/// Call `F` at the end of the child, after the shutdown. The result tells
/// whether it passed.
void callAfterShutdown(std::function<bool()> F) {
  callAtEnd([F = std::move(F)] { return getController().isShutDown() && F(); });
}

/// Wait at most ten seconds for `Done`. Returns whether it holds.
template <typename Fn> bool waitAtMost(Fn &&Done) {
  const auto End = std::chrono::steady_clock::now() + 10s;
  while (!Done()) {
    if (std::chrono::steady_clock::now() >= End) {
      return false;
    }
    std::this_thread::sleep_for(100us);
  }
  return true;
}

/// Wait at most 20 seconds for the child `Pid` of a `fork`. Returns its
/// exit code, or -1 if it does not end or ends with a signal.
int waitForFork(pid_t Pid) {
  int Status = 0;
  pid_t Ended = 0;
  const auto Deadline = std::chrono::steady_clock::now() + 20s;
  while ((Ended = ::waitpid(Pid, &Status, WNOHANG)) == 0 &&
         std::chrono::steady_clock::now() < Deadline) {
    std::this_thread::sleep_for(1ms);
  }
  if (Ended == 0) {
    ::kill(Pid, SIGKILL);
    ::waitpid(Pid, &Status, 0);
    return -1;
  }
  return WIFEXITED(Status) ? WEXITSTATUS(Status) : -1;
}

/// The records of the threads of a child, which a check at its end reads. Each
/// record is one write(2), so none is torn. A full pipe drops a record.
template <typename T> class RecordPipe {
public:
  RecordPipe() {
    if (::pipe(Fds) == 0) {
      ::fcntl(Fds[0], F_SETFL, O_NONBLOCK);
      ::fcntl(Fds[1], F_SETFL, O_NONBLOCK);
    }
  }
  void put(const T &Record) const {
    if (::write(Fds[1], &Record, sizeof(Record)) < 0) {
      return;
    }
  }
  std::vector<T> take() const {
    std::vector<T> Records;
    T Record;
    while (::read(Fds[0], &Record, sizeof(Record)) ==
           static_cast<ssize_t>(sizeof(Record))) {
      Records.push_back(Record);
    }
    return Records;
  }

private:
  int Fds[2] = {-1, -1};
};

/// Address of a private member, through an explicit instantiation.
template <typename Tag, typename Tag::Type Member> struct MemberAccess {
  friend typename Tag::Type getMember(Tag) noexcept { return Member; }
};
struct TokenTag {
  using Type = std::optional<ExclusiveState> GC::Controller::*;
  friend Type getMember(TokenTag) noexcept;
};
template struct MemberAccess<TokenTag, &GC::Controller::Token>;
struct CoordinatorsTag {
  using Type = uint32_t GC::Controller::*;
  friend Type getMember(CoordinatorsTag) noexcept;
};
template struct MemberAccess<CoordinatorsTag,
                             &GC::Controller::ActiveCoordinators>;
struct TicketTag {
  using Type = uint64_t GC::Controller::*;
  friend Type getMember(TicketTag) noexcept;
};
template struct MemberAccess<TicketTag, &GC::Controller::NextTicket>;
struct ServedTag {
  using Type = uint64_t GC::Controller::*;
  friend Type getMember(ServedTag) noexcept;
};
template struct MemberAccess<ServedTag, &GC::Controller::ServedTicket>;

/// Whether no thread of the process owns the token or drives a cycle.
bool isTokenFree() {
  auto &C = getController();
  const std::unique_lock Lock(C.*getMember(GCAccess::ControllerMutexTag()));
  return !(C.*getMember(TokenTag())) && C.*getMember(CoordinatorsTag()) == 0;
}

/// Number of the threads that wait for the token of the process.
uint64_t countTokenWaiters() {
  auto &C = getController();
  const std::unique_lock Lock(C.*getMember(GCAccess::ControllerMutexTag()));
  return C.*getMember(TicketTag()) - C.*getMember(ServedTag());
}

bool isIdle() {
  return getController().getAllocator().getPhase().Current == GC::Phase::Idle;
}

/// A table of the process with one null entry, which stays to the end.
Runtime::Instance::TableInstance &newGlobalTable() {
  return *new Runtime::Instance::TableInstance(
      AST::TableType(ValType(TypeCode::RefNull, TypeCode::AnyRef), 1));
}

/// A directory for the files of the children of a test, which it removes.
class ChildDir {
public:
  ChildDir()
      : Path(std::filesystem::temp_directory_path() /
             ("wasmedge-teardown-"s +
              testing::UnitTest::GetInstance()->current_test_info()->name() +
              "-" + std::to_string(::getpid()))) {
    std::error_code Error;
    std::filesystem::create_directories(Path, Error);
  }
  ~ChildDir() {
    std::error_code Error;
    std::filesystem::remove_all(Path, Error);
  }
  const std::filesystem::path Path;
};

/// Call `Make` and give its result. A child keeps the instances that `Make`
/// creates until its exit, and the leak check does not see the GC heap that
/// holds them, so the leak check ignores what `Make` allocates.
template <typename F> decltype(auto) keepToExit(F &&Make) {
#if defined(GCTEARDOWN_TEST_LSAN)
  const __lsan::ScopedDisabler Disabler;
#endif
  return Make();
}

/// A host module named "host" with the memories "m0" and "m1" and the
/// function table "t", of the sizes `Pages0`, `Pages1`, and `Entries`.
Runtime::Instance::ModuleInstance &
newSizedModule(uint32_t Pages0, uint32_t Pages1, uint32_t Entries) {
  using namespace Runtime::Instance;
  auto &Mod = *new ModuleInstance("host");
  const std::array<std::pair<const char *, uint32_t>, 2> Memories{
      {{"m0", Pages0}, {"m1", Pages1}}};
  for (const auto &[Name, Pages] : Memories) {
    EXPECT_TRUE(Mod.addHostMemory(
        Name, std::make_unique<MemoryInstance>(
                  AST::MemoryType(AST::Limit(Pages, 4, false, false)))));
  }
  EXPECT_TRUE(
      Mod.addHostTable("t", std::make_unique<TableInstance>(AST::TableType(
                                TypeCode::FuncRef, Entries, 8))));
  return Mod;
}

/// The sizes of the memories and of the table of a sized module.
std::array<uint64_t, 3> getSizes(const Runtime::Instance::ModuleInstance &Mod) {
  return {Mod.getMemoryInstances()[0]->getPageSize(),
          Mod.getMemoryInstances()[1]->getPageSize(),
          Mod.getTableInstances()[0]->getSize()};
}

/// Write a dump of `Mod` to `Path`.
void writeDump(const Runtime::Instance::ModuleInstance &Mod,
               const std::filesystem::path &Path) {
  const std::array<const Runtime::Instance::ModuleInstance *, 1> Modules{&Mod};
  Coredump::Request Req;
  Req.Modules = Modules;
  Req.Path = Path;
  EXPECT_TRUE(Coredump::generate(Req));
}

constexpr uint32_t getCode(ErrCode::Value Code) {
  return static_cast<uint32_t>(Code);
}

TEST(GCTeardownTest, ExitDuringHandshake) {
  // Test a normal exit while the handshake of a worker cycle waits for a
  // registered thread that does not poll again. The exit ends the wait, and the
  // cycle frees nothing. The worker uses the logger first, after its start.
  //
  //   1.  In the first handshake.
  //   2.  In the second one.
  for (const bool IsFirst : {true, false}) {
    SCOPED_TRACE(IsFirst);
    const auto Output = expectExit(
        [IsFirst] {
          static uint64_t Dead = 0;
          static std::atomic<bool> Running{false};
          callAfterShutdown([] {
            return Runtime::RefHeap::getGlobal()->isLiveObject(Dead) &&
                   isIdle();
          });
          auto &C = getController();
          Dead = newGlobalNode();
          const auto StartMutator = [] {
            std::thread([] {
              std::vector<ValVariant> Stack;
              const auto R = getController().registerStack(Stack);
              Running = true;
              while (true) {
                std::this_thread::sleep_for(1s);
              }
            }).detach();
            waitFor([] { return Running.load(); });
          };
          EXPECT_TRUE(C.tryStartWorkers(true));
          GC::Allocator::Hooks H;
          H.PreCycle = [] { spdlog::error("a line of the worker"sv); };
          if (IsFirst) {
            StartMutator();
          } else {
            H.PreTerminationCAS = StartMutator;
          }
          C.getAllocator().setHooks(std::move(H));
          GCAccess::runCycleOnWorker(C);
          waitFor([&C] { return Running.load() && GCAccess::isStopping(C); });
          return 0;
        },
        0, kChildLimit);
    if (Output) {
      EXPECT_NE(Output->find("a line of the worker"), std::string::npos);
    }
  }
}

TEST(GCTeardownTest, ExitDuringSweepAndTrace) {
  // Test a normal exit while a worker cycle sweeps or traces.
  //
  //   1.  A hook lets the sweep go on while the exit runs. Either the shutdown
  //       comes first, and the cycle frees nothing, or the commit comes first,
  //       and the cycle frees each dead object. Best-effort race.
  //   2.  A tracer waits for the shutdown. The cycle frees nothing.
  for (int Run = 0; Run < kRaceRuns; ++Run) {
    SCOPED_TRACE(Run);
    expectExit(
        [Run] {
          static std::array<uint64_t, 2> Dead{};
          static uint64_t Kept = 0;
          static std::atomic<bool> Exiting{false};
          callAfterShutdown([] {
            auto *Heap = Runtime::RefHeap::getGlobal();
            const bool IsKept = Heap->isLiveObject(Dead[0]);
            return IsKept == Heap->isLiveObject(Dead[1]) &&
                   Heap->isLiveObject(Kept) && isIdle();
          });
          Dead = {newGlobalNode(), newGlobalNode()};
          Kept = newGlobalNode();
          RefVariant Ref;
          *Runtime::RefSlot::word(Ref) = Kept;
          [[maybe_unused]] static const auto *Root =
              new auto(makeRoot(getController().getAllocator(), Ref));
          holdWorkerCycle(&GC::Allocator::Hooks::SweepPause, [Run] {
            waitFor([] { return Exiting.load(); });
            for (int I = 0; I < Run * 50; ++I) {
              std::this_thread::yield();
            }
          });
          Exiting = true;
          return 0;
        },
        0, kChildLimit);
  }

  // 2.
  expectExit(
      [] {
        static uint64_t Dead = 0;
        callAfterShutdown([] {
          return Runtime::RefHeap::getGlobal()->isLiveObject(Dead) && isIdle();
        });
        Dead = newGlobalNode();
        RefVariant Ref;
        *Runtime::RefSlot::word(Ref) = newGlobalNode();
        [[maybe_unused]] static const auto *Root =
            new auto(makeRoot(getController().getAllocator(), Ref));
        holdWorkerCycle(&GC::Allocator::Hooks::TracerPause, [] {
          waitFor([] { return getController().isShutDown(); });
          letOthersRun();
        });
        return 0;
      },
      0, kChildLimit);
}

TEST(GCTeardownTest, ExitDuringAdoption) {
  // Test a normal exit while worker cycles mark and a registered thread
  // changes tables that hold a struct. The abort waits for the shades of the
  // thread, and the struct stays. Best-effort race.
  //
  //   1.  The thread makes the tables and a module adopts each of them.
  //   2.  The thread makes the tables and unregisters each of them.
  for (const bool Adopts : {true, false}) {
    SCOPED_TRACE(Adopts);
    expectExits(
        [Adopts](int Run) {
          static uint64_t Node = 0;
          static std::atomic<int> Rounds{0};
          callAfterShutdown([] {
            return Runtime::RefHeap::getGlobal()->isLiveObject(Node) &&
                   isIdle();
          });
          auto &C = getController();
          EXPECT_TRUE(C.tryStartWorkers(true));
          RefVariant Ref;
          *Runtime::RefSlot::word(Ref) = newGlobalNode();
          Node = Ref.getOffset();
          [[maybe_unused]] static const auto *Root =
              new auto(makeRoot(C.getAllocator(), Ref));
          for (uint32_t I = 0; I < 200; ++I) {
            static_cast<void>(newGlobalNode());
          }
          setHook(C.getAllocator(), &GC::Allocator::Hooks::TracerPause,
                  [] { std::this_thread::sleep_for(20us); });
          std::thread([Adopts, Ref] {
            std::vector<ValVariant> Stack;
            const auto R = getController().registerStack(Stack);
            const AST::TableType Type(
                ValType(TypeCode::RefNull, TypeCode::AnyRef), 4);
            while (true) {
              auto Tab =
                  std::make_unique<Runtime::Instance::TableInstance>(Type, Ref);
              if (Adopts) {
                Runtime::Instance::ModuleInstance Mod("host");
                static_cast<void>(Mod.addHostTable("t", std::move(Tab)));
              }
              Tab.reset();
              ++Rounds;
              getController().gcSafepoint();
            }
          }).detach();
          std::thread([] {
            while (!getController().isShutDown()) {
              GCAccess::runCycleOnWorker(getController());
              std::this_thread::sleep_for(100us);
            }
          }).detach();
          waitFor([] {
            return Rounds.load() > 0 &&
                   getController().getAllocator().getPhase().Current ==
                       GC::Phase::Marking;
          });
          sleepForRun(Run);
          return 0;
        },
        kRaceRuns);
  }
}

TEST(GCTeardownTest, WaitersReturnAtExit) {
  // Test the threads at the wait points of the collector at a normal exit.
  //
  //   1.  A cycle, a table grow, and a host reader wait for the token that
  //       another thread owns. Each one returns with the error of the shutdown.
  //   2.  A worker cycle waits in its handshake for a thread that does not
  //       poll, and another thread waits in its poll. The poll returns.
  expectExit(
      [] {
        static std::atomic<int> Refused{0};
        static std::atomic<bool> Held{false};
        callAfterShutdown(
            [] { return waitAtMost([] { return Refused == 3; }); });
        static auto &Tab = newGlobalTable();
        std::thread([] {
          const auto Window = ExclusiveWindow::enter(
              getController(), ExclusiveState::HostReader);
          Held = true;
          waitFor([] { return getController().isShutDown(); });
          letOthersRun();
        }).detach();
        waitFor([] { return Held.load(); });
        std::thread([] {
          Refused += getController().collect() ? 0 : 1;
        }).detach();
        std::thread([] {
          const auto Res = Tab.growTable(1, {});
          Refused +=
              !Res && Res.error() == ErrCode::Value::RuntimeInitFailed ? 1 : 0;
        }).detach();
        std::thread([] {
          const auto Window = ExclusiveWindow::enter(
              getController(), ExclusiveState::HostReader);
          Refused +=
              !Window && Window.error() == ErrCode::Value::RuntimeInitFailed
                  ? 1
                  : 0;
        }).detach();
        waitFor([] { return countTokenWaiters() == 3; });
        return 0;
      },
      0, kChildLimit);

  // 2.
  expectExit(
      [] {
        static std::atomic<int> Registered{0};
        static std::atomic<bool> Resumed{false};
        callAfterShutdown([] {
          return waitAtMost([] { return Resumed.load(); }) && isIdle();
        });
        auto &C = getController();
        EXPECT_TRUE(C.tryStartWorkers(true));
        std::thread([] {
          std::vector<ValVariant> Stack;
          const auto R = getController().registerStack(Stack);
          ++Registered;
          while (true) {
            std::this_thread::sleep_for(1s);
          }
        }).detach();
        std::thread([] {
          std::vector<ValVariant> Stack;
          const auto R = getController().registerStack(Stack);
          ++Registered;
          while (!getController().isShutDown()) {
            getController().gcSafepoint();
          }
          Resumed = true;
          while (true) {
            std::this_thread::sleep_for(1s);
          }
        }).detach();
        waitFor([] { return Registered == 2; });
        GCAccess::runCycleOnWorker(C);
        waitFor([&C] { return GCAccess::isStopping(C); });
        letOthersRun();
        return 0;
      },
      0, kChildLimit);
}

TEST(GCTeardownTest, ExitDuringMutatorCycle) {
  // Test a normal exit while a registered thread with no workers runs cycles in
  // a loop. The shutdown returns after the end step of the cycle, so no thread
  // owns the token or drives a cycle then. Best-effort race.
  expectExits(
      [](int Run) {
        static std::atomic<int> Cycles{0};
        callAfterShutdown([] { return isTokenFree() && isIdle(); });
        std::thread([] {
          std::vector<ValVariant> Stack;
          const auto R = getController().registerStack(Stack);
          while (getController().collect()) {
            ++Cycles;
            static_cast<void>(newGlobalNode());
          }
        }).detach();
        waitFor([Run] { return Cycles.load() > Run % 4; });
        sleepForRun(Run);
        EXPECT_EQ(getController().getWorkerState(), WorkerState::NotStarted);
        return 0;
      },
      kRaceRuns);
}

TEST(GCTeardownTest, ForkAfterMutatorCycle) {
  // Test `fork` after a cycle of a registered thread, with no worker. The
  // child of the fork exits on the thread of the fork, and its shutdown guard
  // does nothing.
  expectExit(
      [] {
        static const pid_t Parent = ::getpid();
        callAtEnd([] {
          return ::getpid() == Parent || !getController().isShutDown();
        });
        auto &C = getController();
        const uint64_t Dead = newGlobalNode();
        {
          std::vector<ValVariant> Stack;
          const auto R = C.registerStack(Stack);
          EXPECT_TRUE(C.collect());
        }
        EXPECT_FALSE(Runtime::RefHeap::getGlobal()->isLiveObject(Dead));
        EXPECT_EQ(C.getWorkerState(), WorkerState::NotStarted);
        const pid_t Child = ::fork();
        if (Child == 0) {
          std::exit(kExitedInHost);
        }
        EXPECT_EQ(waitForFork(Child), kExitedInHost);
        return 0;
      },
      0, kChildLimit);
}

TEST(GCTeardownTest, ExitRacesAdmission) {
  // Test a normal exit while threads ask for cycles in a loop, with no workers
  // and with them. Each coordinator refuses or is counted: at the end no thread
  // owns the token or drives a cycle, and no cycle starts after the shutdown.
  // Best-effort race.
  forEachWorkerMode([](bool Workers) {
    expectExits(
        [Workers](int Run) {
          static std::atomic<bool> Ended{false};
          static std::atomic<int> Cycles{0}, Late{0};
          callAfterShutdown([] {
            Ended = true;
            letOthersRun();
            return isTokenFree() && Late == 0 && isIdle();
          });
          auto &C = getController();
          EXPECT_TRUE(!Workers || C.tryStartWorkers(true));
          setHook(C.getAllocator(), &GC::Allocator::Hooks::PreCycle, [] {
            ++Cycles;
            Late += Ended ? 1 : 0;
          });
          for (int I = 0; I < 3; ++I) {
            std::thread([I, Workers] {
              auto &Ctrl = getController();
              std::vector<ValVariant> Stack;
              std::optional<GC::Registration> R;
              if (I != 0) {
                R.emplace(Ctrl, Stack, nullptr);
              }
              while (!Ctrl.isShutDown()) {
                if (Workers) {
                  GCAccess::runCycleOnWorker(Ctrl);
                } else {
                  static_cast<void>(Ctrl.collect());
                }
                Ctrl.gcSafepoint();
              }
            }).detach();
          }
          waitFor([Run] { return Cycles.load() > Run % 4; });
          return 0;
        },
        kRaceRuns);
  });
}

TEST(GCTeardownTest, ExitRacesGrowAndCoordinator) {
  // Test a normal exit while one thread grows a table in a loop and a
  // registered thread runs cycles in a loop. The cycle waits for the token of
  // a grow in a NativeScope. The shutdown waits for a grow that owns the token,
  // and the cycle refuses at the end. Best-effort race.
  expectExits([](int Run) {
    static Runtime::Instance::TableInstance *Tab = nullptr;
    static std::atomic<uint64_t> Grown{0};
    static std::atomic<bool> Refused{false};
    callAfterShutdown([] {
      return waitAtMost([] { return Refused.load(); }) &&
             waitAtMost([] { return Tab->getSize() == Grown + 1; }) &&
             isTokenFree();
    });
    Tab = &newGlobalTable();
    std::thread([] {
      while (Tab->growTable(1, {})) {
        ++Grown;
      }
    }).detach();
    std::thread([] {
      auto &C = getController();
      std::vector<ValVariant> Stack;
      const auto R = C.registerStack(Stack);
      while (C.collect() || !C.isShutDown()) {
      }
      Refused = true;
    }).detach();
    waitFor([Run] { return Grown.load() > static_cast<uint64_t>(Run % 8); });
    sleepForRun(Run);
    return 0;
  });
}

TEST(GCTeardownTest, ExitWaitsForGrow) {
  // Test a shutdown while a table grow owns the token and waits for the entry
  // lock, which a registered reader holds in a NativeScope. The shutdown
  // returns after the grow. The reader parks when it leaves the NativeScope,
  // and runs on after the grow.
  expectExit(
      [] {
        auto &C = getController();
        Runtime::Instance::TableInstance Tab(
            AST::TableType(ValType(TypeCode::RefNull, TypeCode::AnyRef), 1));
        std::atomic<bool> Holding{false}, Release{false}, Done{false};
        std::atomic<uint64_t> SizeAfter{0};
        std::thread Reader([&] {
          std::vector<ValVariant> Stack;
          const auto R = C.registerStack(Stack);
          {
            const GC::NativeScope Native(C);
            const Runtime::ContainerRecord::ReadLock Entries(
                Tab.getContainerRecord());
            Holding = true;
            waitFor([&] { return Release.load(); });
          }
          SizeAfter = Tab.getSize();
        });
        waitFor([&] { return Holding.load(); });
        std::thread Grow([&] {
          const auto Res = Tab.growTable(1, {});
          EXPECT_TRUE(Res);
          EXPECT_EQ(Res.value_or(0), 1U);
        });
        waitFor([&] { return GCAccess::isStopping(C); });
        letOthersRun();
        std::thread Shutdown([&] {
          C.shutdown();
          Done = true;
        });
        waitFor([&] { return C.isShutDown(); });
        letOthersRun();
        EXPECT_FALSE(Done);
        Release = true;
        Shutdown.join();
        Grow.join();
        Reader.join();
        EXPECT_EQ(SizeAfter.load(), 2U);
        EXPECT_TRUE(isTokenFree());
        return 0;
      },
      0, kChildLimit);
}

TEST(GCTeardownTest, ExitLoopTableGrow) {
  // Test a normal exit at some time while one thread grows a table in a Wasm
  // loop and another one runs a Wasm loop, which polls. Neither call returns.
  // The runs take turns at the engines. Each process exits. Best-effort race.
  expectExits([](int Run) {
    const auto Engines = getEngines();
    static auto &R = *new GuestRunner(Engines[Run % Engines.size()]);
    auto *Inst = keepToExit([] { return R.instantiate(kTableWasm); });
    EXPECT_NE(Inst, nullptr);
    if (Inst == nullptr) {
      return 1;
    }
    static std::atomic<int> Started{0};
    for (const char *Name : {"growall", "forever"}) {
      std::thread([Func = Inst->findFuncExports(Name)] {
        ++Started;
        static_cast<void>(R.getExecutor().invoke(Func, {}, {}));
      }).detach();
    }
    waitFor([] { return Started == 2; });
    sleepForRun(Run);
    return 0;
  });
}

TEST(GCTeardownTest, ExitLoopSnapshot) {
  // Test a normal exit at some time while one thread grows a table in a loop
  // and another one takes snapshots of a VM in a loop. Each snapshot succeeds
  // and writes its file, or fails with RuntimeInitFailed and writes none.
  // Best-effort race.
  const ChildDir Dir;
  expectExits([&Dir](int Run) {
    struct Record {
      uint32_t Code;
      bool HasFile;
    };
    static RecordPipe<Record> Records;
    static std::atomic<bool> Stopped{false};
    callAfterShutdown([] {
      bool IsOk = waitAtMost([] { return Stopped.load(); });
      for (const auto &R : Records.take()) {
        IsOk = IsOk &&
               (R.Code == 0
                    ? R.HasFile
                    : R.Code == getCode(ErrCode::Value::RuntimeInitFailed) &&
                          !R.HasFile);
      }
      return IsOk;
    });
    static auto &Machine = *new VM::VM(Configure());
    EXPECT_TRUE(keepToExit([] {
      return Machine.loadWasm(kTableWasm) && Machine.validate() &&
             Machine.instantiate();
    }));
    static auto &Tab = newGlobalTable();
    static const auto &Base =
        *new std::filesystem::path(Dir.Path / std::to_string(Run));
    static std::atomic<int> Started{0};
    std::thread([] {
      ++Started;
      while (Tab.growTable(1, {})) {
      }
    }).detach();
    std::thread([] {
      ++Started;
      for (int I = 0;; ++I) {
        auto Path = Base;
        Path += "-" + std::to_string(I) + ".core";
        const auto Res = Machine.snapshot(Path);
        Records.put({Res ? 0 : getCode(Res.error().getEnum()),
                     ::access(Path.c_str(), F_OK) == 0});
        if (!Res) {
          break;
        }
      }
      Stopped = true;
    }).detach();
    waitFor([] { return Started == 2; });
    sleepForRun(Run);
    return 0;
  });
}

TEST(GCTeardownTest, ExitLoopRestore) {
  // Test a normal exit at some time while a thread restores two dumps in turn.
  // Each restore grows a table or a memory and shrinks a memory. Each result
  // is one of "Restore failures": success with the sizes of the dump,
  // RuntimeInitFailed with the old sizes, or RestorePartial with each size old
  // or new. Best-effort race.
  const ChildDir Dir;
  expectExits([&Dir](int Run) {
    using Sizes = std::array<uint64_t, 3>;
    struct Record {
      uint32_t Code;
      Sizes Before, After, Target;
    };
    static RecordPipe<Record> Records;
    static std::atomic<bool> Stopped{false};
    callAfterShutdown([] {
      bool IsOk = waitAtMost([] { return Stopped.load(); });
      for (const auto &R : Records.take()) {
        bool IsMixed = true;
        for (size_t I = 0; I < R.After.size(); ++I) {
          IsMixed = IsMixed &&
                    (R.After[I] == R.Before[I] || R.After[I] == R.Target[I]);
        }
        switch (static_cast<ErrCode::Value>(R.Code)) {
        case ErrCode::Value::Success:
          IsOk = IsOk && R.After == R.Target;
          break;
        case ErrCode::Value::RuntimeInitFailed:
          IsOk = IsOk && R.After == R.Before;
          break;
        case ErrCode::Value::RestorePartial:
          IsOk = IsOk && IsMixed;
          break;
        default:
          IsOk = false;
        }
      }
      return IsOk;
    });
    static const Sizes Small{1, 3, 1}, Large{3, 1, 4};
    static const auto &SmallPath = *new std::filesystem::path(
        Dir.Path / (std::to_string(Run) + "-s.core"));
    static const auto &LargePath = *new std::filesystem::path(
        Dir.Path / (std::to_string(Run) + "-l.core"));
    writeDump(keepToExit([]() -> auto & { return newSizedModule(1, 3, 1); }),
              SmallPath);
    writeDump(keepToExit([]() -> auto & { return newSizedModule(3, 1, 4); }),
              LargePath);
    static auto &Target =
        keepToExit([]() -> auto & { return newSizedModule(1, 3, 1); });
    static std::atomic<bool> Started{false};
    std::thread([] {
      const std::array<Runtime::Instance::ModuleInstance *, 1> Targets{&Target};
      Started = true;
      for (int I = 0;; ++I) {
        const bool ToLarge = I % 2 == 0;
        Record R{};
        R.Before = getSizes(Target);
        R.Target = ToLarge ? Large : Small;
        const auto Res =
            Coredump::restore({Targets, ToLarge ? LargePath : SmallPath});
        R.Code = Res ? 0 : getCode(Res.error().getEnum());
        R.After = getSizes(Target);
        Records.put(R);
        if (getController().isShutDown()) {
          break;
        }
      }
      Stopped = true;
    }).detach();
    waitFor([] { return Started.load(); });
    sleepForRun(Run);
    return 0;
  });
}

TEST(GCTeardownTest, ExitLoopTrigger) {
  // Test a normal exit at some time while a registered thread asks for a cycle
  // and grows a table in a loop, with no workers and with them. The release of
  // each grow checks the request. Each process exits. Best-effort race.
  expectExits([](int Run) {
    auto &C = getController();
    EXPECT_TRUE(Run % 2 == 0 || C.tryStartWorkers(true));
    static auto &Tab = newGlobalTable();
    static std::atomic<int> Grown{0};
    std::thread([] {
      auto &Ctrl = getController();
      std::vector<ValVariant> Stack;
      const auto R = Ctrl.registerStack(Stack);
      while (true) {
        GCAccess::requestCycle(Ctrl);
        if (!Tab.growTable(1, {})) {
          break;
        }
        ++Grown;
      }
    }).detach();
    waitFor([Run] { return Grown.load() > Run % 8; });
    sleepForRun(Run);
    return 0;
  });
}

TEST(GCTeardownTest, ExitLoopSharedReader) {
  // Test a normal exit at some time while a host reader holds the entry lock of
  // a table for a short time and another thread grows the table. If the grow
  // ran, the exit ended after the reader dropped the lock. Best-effort race.
  expectExits([](int Run) {
    static Runtime::Instance::TableInstance *Tab = nullptr;
    static std::atomic<bool> Holding{false}, Dropping{false};
    callAfterShutdown([] { return Dropping || Tab->getSize() == 1; });
    Tab = &newGlobalTable();
    std::thread([Run] {
      const Runtime::ContainerRecord::ReadLock Entries(
          Tab->getContainerRecord());
      Holding = true;
      std::this_thread::sleep_for(
          std::chrono::microseconds(500 + Run * 211 % 1500));
      Dropping = true;
    }).detach();
    waitFor([] { return Holding.load(); });
    std::thread([] { static_cast<void>(Tab->growTable(1, {})); }).detach();
    sleepForRun(Run);
    return 0;
  });
}

TEST(GCTeardownTest, ExitLoopShrinkingRestore) {
  // Test a normal exit at some time while a thread restores a dump in a loop
  // that grows nothing and shrinks a memory. A restore that changed the
  // contents never gives RuntimeInitFailed, and one that gives success always
  // changed them. Best-effort race.
  const ChildDir Dir;
  expectExits([&Dir](int Run) {
    struct Record {
      uint32_t Code;
      bool IsChanged;
    };
    static RecordPipe<Record> Records;
    static std::atomic<bool> Stopped{false};
    callAfterShutdown([] {
      bool IsOk = waitAtMost([] { return Stopped.load(); });
      for (const auto &R : Records.take()) {
        IsOk =
            IsOk &&
            (R.IsChanged ? R.Code != getCode(ErrCode::Value::RuntimeInitFailed)
                         : R.Code != 0);
      }
      return IsOk;
    });
    using Runtime::Instance::MemoryInstance;
    auto &Source =
        keepToExit([]() -> auto & { return newSizedModule(1, 1, 1); });
    EXPECT_TRUE(Source.getMemoryInstances()[0]->fillBytes(
        0x11, 0, MemoryInstance::kPageSize));
    static const auto &Path =
        *new std::filesystem::path(Dir.Path / (std::to_string(Run) + ".core"));
    writeDump(Source, Path);
    static auto &Target =
        keepToExit([]() -> auto & { return newSizedModule(3, 1, 1); });
    static std::atomic<bool> Started{false};
    std::thread([] {
      const std::array<Runtime::Instance::ModuleInstance *, 1> Targets{&Target};
      auto &Mem = *Target.getMemoryInstances()[0];
      Started = true;
      while (true) {
        if (Mem.getPageSize() < 3 && !Mem.growPage(3 - Mem.getPageSize())) {
          break;
        }
        if (!Mem.fillBytes(0x5A, 0, MemoryInstance::kPageSize)) {
          break;
        }
        const auto Res = Coredump::restore({Targets, Path});
        Records.put({Res ? 0 : getCode(Res.error().getEnum()),
                     Mem.getDataPtr()[0] == 0x11});
        if (getController().isShutDown()) {
          break;
        }
      }
      Stopped = true;
    }).detach();
    waitFor([] { return Started.load(); });
    sleepForRun(Run);
    return 0;
  });
}

TEST(GCTeardownTest, ExitLoopFuncrefGrow) {
  // Test a normal exit at some time while a thread restores a dump in a loop
  // that grows a table of non-nullable function references with a non-null
  // initial value. If the shutdown refuses the window of a restore, each new
  // entry is the initial value, and the old entries stay. Best-effort race.
  const ChildDir Dir;
  expectExits([&Dir](int Run) {
    struct Record {
      uint32_t Code;
      uint64_t Size;
      // 0 for the function $a, 1 for $b, and 2 for another value.
      std::array<uint8_t, 5> Entries;
    };
    static RecordPipe<Record> Records;
    static std::atomic<bool> Stopped{false};
    callAfterShutdown([] {
      bool IsOk = waitAtMost([] { return Stopped.load(); });
      constexpr std::array<uint8_t, 5> Dumped{1, 1, 1, 1, 1},
          Kept{0, 0, 0, 0, 0};
      for (const auto &R : Records.take()) {
        switch (static_cast<ErrCode::Value>(R.Code)) {
        case ErrCode::Value::Success:
          IsOk = IsOk && R.Size == 5 && R.Entries == Dumped;
          break;
        case ErrCode::Value::RuntimeInitFailed:
          IsOk = IsOk && R.Size == 2 && R.Entries == Kept;
          break;
        case ErrCode::Value::RestorePartial:
          IsOk = IsOk && R.Size == 5 && R.Entries == Kept;
          break;
        default:
          IsOk = false;
        }
      }
      return IsOk;
    });
    Configure Conf;
    Conf.addProposal(Proposal::FunctionReferences);
    static auto &R = *new GuestRunner(Engine::Interpreter, Conf);
    auto *Source = keepToExit([] { return R.instantiate(kFuncTableWasm); });
    static auto *Target =
        keepToExit([] { return R.instantiate(kFuncTableWasm); });
    EXPECT_TRUE(Source != nullptr && Target != nullptr);
    if (Source == nullptr || Target == nullptr) {
      return 1;
    }
    EXPECT_EQ(R.invoke(*Source, "grow", {ValVariant(3U)})
                  .value_or(std::vector<std::pair<ValVariant, ValType>>{})
                  .size(),
              1U);
    EXPECT_TRUE(R.invoke(*Source, "fill", {ValVariant(5U)}));
    static const auto &Path =
        *new std::filesystem::path(Dir.Path / (std::to_string(Run) + ".core"));
    writeDump(*Source, Path);
    static std::atomic<bool> Started{false};
    std::thread([] {
      const std::array<Runtime::Instance::ModuleInstance *, 1> Targets{Target};
      auto &Tab = *Target->getTableInstances()[0];
      const auto Funcs = Target->getFunctionInstances();
      const auto First = RefVariant::makeFunc(Funcs[0]);
      Started = true;
      while (true) {
        const auto Res = Coredump::restore({Targets, Path});
        Record Rec{Res ? 0 : getCode(Res.error().getEnum()),
                   Tab.getSize(),
                   {2, 2, 2, 2, 2}};
        for (uint64_t I = 0; I < Rec.Size && I < Rec.Entries.size(); ++I) {
          const auto *Func = Tab.getRefAddr(I)->getFuncInst();
          Rec.Entries[I] = Func == Funcs[0] ? 0 : Func == Funcs[1] ? 1 : 2;
        }
        for (uint64_t I = Rec.Size; I < Rec.Entries.size(); ++I) {
          Rec.Entries[I] = 0;
        }
        Records.put(Rec);
        if (getController().isShutDown() ||
            (Tab.getSize() > 2 && !Tab.shrinkTable(Tab.getSize() - 2))) {
          break;
        }
        for (uint64_t I = 0; I < 2; ++I) {
          static_cast<void>(Tab.setRefAddr(I, First));
        }
      }
      Stopped = true;
    }).detach();
    waitFor([] { return Started.load(); });
    sleepForRun(Run);
    return 0;
  });
}

TEST(GCTeardownTest, LateGrowFails) {
  // Test a table grow after the shutdown. The size and the entries stay.
  //
  //   1.  From Wasm, a grow by one gives -1, and a grow by zero gives the size.
  //   2.  From the C API, a grow by one fails with RuntimeInitFailed, and a
  //       grow by zero succeeds. Only a build with the C API has this case.
  forEachEngine([](Engine E) {
    expectExit(
        [E] {
          GuestRunner R(E);
          auto *Inst = R.instantiate(kTableWasm);
          EXPECT_NE(Inst, nullptr);
          if (Inst == nullptr) {
            return 1;
          }
          auto *Tab = Inst->findTableExports("t");
#ifdef GC_TEST_CAPI
          WasmEdge_LimitContext *Limit =
              WasmEdge_LimitCreateWithMax(1, 10, false, false);
          WasmEdge_TableTypeContext *Type =
              WasmEdge_TableTypeCreate(WasmEdge_ValTypeGenExternRef(), Limit);
          WasmEdge_TableInstanceContext *Host =
              WasmEdge_TableInstanceCreate(Type);
          int Data = 0;
          EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_TableInstanceSetData(
              Host, WasmEdge_ValueGenExternRef(&Data), 0)));
#endif
          getController().shutdown();

          // 1.
          EXPECT_EQ(R.call("grow", {ValVariant(1U)}), UINT32_MAX);
          EXPECT_EQ(R.call("grow", {ValVariant(0U)}), 1U);
          EXPECT_EQ(R.call("size"), 1U);
          EXPECT_EQ(Tab->getRefAddr(0)->getFuncInst(),
                    Inst->findFuncExports("f"));

#ifdef GC_TEST_CAPI
          // 2.
          EXPECT_EQ(WasmEdge_ResultGetCode(WasmEdge_TableInstanceGrow(Host, 1)),
                    WasmEdge_ErrCode_RuntimeInitFailed);
          EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_TableInstanceGrow(Host, 0)));
          EXPECT_EQ(WasmEdge_TableInstanceGetSize(Host), 1U);
          WasmEdge_Value Val;
          EXPECT_TRUE(
              WasmEdge_ResultOK(WasmEdge_TableInstanceGetData(Host, &Val, 0)));
          EXPECT_EQ(WasmEdge_ValueGetExternRef(Val), &Data);
          WasmEdge_TableInstanceDelete(Host);
          WasmEdge_TableTypeDelete(Type);
          WasmEdge_LimitDelete(Limit);
#endif
          return 0;
        },
        0, kChildLimit);
  });
}

TEST(GCTeardownTest, LateTrapSkipsDump) {
  // Test a trap with automatic dumps after the shutdown. It writes no dump,
  // logs a line, and gives the error of the trap.
  const ChildDir Dir;
  expectExit(
      [&Dir] {
        std::error_code Error;
        std::filesystem::current_path(Dir.Path, Error);
        EXPECT_FALSE(Error);
        Configure Conf;
        Conf.getRuntimeConfigure().setEnableCoredump(true);
        VM::VM Machine(Conf);
        EXPECT_TRUE(Machine.loadWasm(kTableWasm) && Machine.validate() &&
                    Machine.instantiate());
        getController().shutdown();
        const LogCapture Log;
        const auto Res = Machine.execute("trap");
        EXPECT_FALSE(Res);
        if (!Res) {
          EXPECT_EQ(Res.error(), ErrCode::Value::Unreachable);
        }
        EXPECT_NE(
            LogCapture::join(Log.Errors).find("Failed to generate coredump"),
            std::string::npos);
        EXPECT_TRUE(std::filesystem::is_empty(Dir.Path, Error));
        return 0;
      },
      0, kChildLimit);
}

TEST(GCTeardownTest, LatePollClearsRequest) {
  // Test a request after the shutdown. The next poll of the interpreter or of
  // compiled code clears it, so the later polls take the fast path again.
  forEachEngine([](Engine E) {
    expectExit(
        [E] {
          GuestRunner R(E);
          EXPECT_NE(R.instantiate(kTableWasm), nullptr);
          auto &C = getController();
          C.shutdown();
          GCAccess::requestCycle(C);
          EXPECT_EQ(R.call("spin", {ValVariant(3U)}), 6U);
          EXPECT_FALSE(C.isCycleRequested());
          EXPECT_EQ(C.getPollWord().load(), 0U);
          return 0;
        },
        0, kChildLimit);
  });
}

#endif

TEST(GCTeardownTest, CollectWithWorkersBlocked) {
  // Test the collector when a thread limit makes the start of the workers fail.
  // Each part has its own process.
  //
  //   1.  The first heap use succeeds, and the explicit start fails. A VM runs,
  //       and a cycle on the caller frees an unreachable struct and keeps one
  //       in a table. After the limit rises, the explicit start succeeds.
  //   2.  Two threads make the first heap objects at once while the limit
  //       holds. Both get the error of the start and collect on their own.
  //       After the limit rises, the explicit start succeeds.
#if WASMEDGE_OS_LINUX
  constexpr int kNoLimit = 77;
  const auto canStart = [] {
    try {
      std::thread([] {}).join();
      return true;
    } catch (const std::system_error &) {
      return false;
    }
  };

  // 1.
  {
    Subprocess::ChildLimits Limits;
    Limits.Threads = 1;
    const auto Res = Subprocess::runChild(
        [&] {
          if (canStart()) {
            return kNoLimit;
          }
          spdlog::set_level(spdlog::level::off);
          EXPECT_TRUE(Runtime::RefHeap::tryGetGlobal());
          Runtime::Instance::TableInstance Tab(
              AST::TableType(TypeCode::AnyRef, 1));
          auto &C = getController();
          EXPECT_FALSE(C.tryStartWorkers(true));
          EXPECT_EQ(C.getWorkerState(), WorkerState::Failed);
          const uint64_t Lost = newGlobalNode();
          const uint64_t Kept = newGlobalNode();
          EXPECT_TRUE(Tab.setRefAddr(0, RefVariant::makeStruct(Kept)));
          HostVM Machine;
          EXPECT_TRUE(Machine.load());
          EXPECT_TRUE(Machine.run());
          EXPECT_TRUE(C.collect());
          auto *Heap = Runtime::RefHeap::getGlobal();
          EXPECT_FALSE(Heap->isLiveObject(Lost));
          EXPECT_TRUE(Heap->isLiveObject(Kept));
          EXPECT_TRUE(Subprocess::raiseLimit(RLIMIT_NPROC));
          EXPECT_TRUE(C.tryStartWorkers(true));
          EXPECT_EQ(C.getWorkerState(), WorkerState::Running);
          EXPECT_TRUE(Tab.setRefAddr(0, RefVariant()));
          EXPECT_TRUE(C.collect());
          EXPECT_FALSE(Heap->isLiveObject(Kept));
          return 0;
        },
        60s, Limits);
    if (Res.ExitCode == kNoLimit) {
      GTEST_SKIP() << "this host or user has no thread limit for a process";
    }
    EXPECT_FALSE(Res.TimedOut);
    EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
  }

  // 2.
  {
    const auto Res = Subprocess::runChild(
        [&] {
          spdlog::set_level(spdlog::level::off);
          std::atomic<bool> Go{false};
          std::atomic<Runtime::RefHeap *> Heaps[2] = {};
          const auto Body = [&](int I) {
            waitFor([&] { return Go.load(); });
            EXPECT_NE(newGlobalNode(), 0U);
            Heaps[I].store(Runtime::RefHeap::getGlobal());
            auto &C = getController();
            const auto Started = C.tryStartWorkers(true);
            EXPECT_FALSE(Started);
            if (!Started) {
              EXPECT_EQ(Started.error(), ErrCode::Value::RuntimeInitFailed);
            }
            EXPECT_TRUE(C.collect());
          };
          std::thread First(Body, 0), Second(Body, 1);
          rlimit Limit{};
          EXPECT_EQ(getrlimit(RLIMIT_NPROC, &Limit), 0);
          Limit.rlim_cur = 1;
          const bool Limited =
              setrlimit(RLIMIT_NPROC, &Limit) == 0 && !canStart();
          Go.store(true);
          First.join();
          Second.join();
          if (!Limited) {
            return kNoLimit;
          }
          EXPECT_NE(Heaps[0].load(), nullptr);
          EXPECT_EQ(Heaps[0].load(), Heaps[1].load());
          EXPECT_TRUE(Subprocess::raiseLimit(RLIMIT_NPROC));
          EXPECT_TRUE(getController().tryStartWorkers(true));
          EXPECT_EQ(getController().getWorkerState(), WorkerState::Running);
          return 0;
        },
        60s);
    if (Res.ExitCode == kNoLimit) {
      GTEST_SKIP() << "this host or user has no thread limit for a process";
    }
    EXPECT_FALSE(Res.TimedOut);
    EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
  }
#else
  GTEST_SKIP() << "the thread limit needs Linux";
#endif
}

TEST(GCTeardownTest, PressureUnderVMMutex) {
  // Test guest allocations under a heap limit in a VM, which holds its mutex
  // while it runs them, when a thread limit stopped the workers. An allocation
  // that finds no room runs a cycle on the calling thread, and the call ends.
#if WASMEDGE_OS_LINUX
  constexpr int kNoLimit = 77;
  // (module
  //   (type $Node (struct (field (mut i32)) (field (mut anyref))))
  //   (func (export "churn") (param $n i32) (result i32)
  //     (local $i i32)
  //     (block $done
  //       (loop $next
  //         (br_if $done (i32.ge_u (local.get $i) (local.get $n)))
  //         (drop (struct.new $Node (local.get $i) (ref.null any)))
  //         (local.set $i (i32.add (local.get $i) (i32.const 1)))
  //         (br $next)))
  //     (local.get $i)))
  const std::array<Byte, 77> ChurnWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0c, 0x02,
      0x5f, 0x02, 0x7f, 0x01, 0x6e, 0x01, 0x60, 0x01, 0x7f, 0x01, 0x7f,
      0x03, 0x02, 0x01, 0x01, 0x07, 0x09, 0x01, 0x05, 0x63, 0x68, 0x75,
      0x72, 0x6e, 0x00, 0x00, 0x0a, 0x26, 0x01, 0x24, 0x01, 0x01, 0x7f,
      0x02, 0x40, 0x03, 0x40, 0x20, 0x01, 0x20, 0x00, 0x4f, 0x0d, 0x01,
      0x20, 0x01, 0xd0, 0x6e, 0xfb, 0x00, 0x00, 0x1a, 0x20, 0x01, 0x41,
      0x01, 0x6a, 0x21, 0x01, 0x0c, 0x00, 0x0b, 0x0b, 0x20, 0x01, 0x0b};
  Subprocess::ChildLimits Limits;
  Limits.Threads = 1;
  const auto Res = Subprocess::runChild(
      [&] {
        try {
          std::thread([] {}).join();
          return kNoLimit;
        } catch (const std::system_error &) {
        }
        spdlog::set_level(spdlog::level::off);
        VM::VM Machine(Configure{});
        EXPECT_TRUE(Machine.loadWasm(ChurnWasm));
        EXPECT_TRUE(Machine.validate());
        EXPECT_TRUE(Machine.instantiate());
        auto &C = getController();
        EXPECT_EQ(C.getWorkerState(), WorkerState::Failed);
        auto &A = C.getAllocator();
        EXPECT_TRUE(C.collect());
        A.setHeapLimit(A.getLiveBytes() + 64 * 64);
        std::atomic<uint32_t> Cycles{0};
        setHook(A, &GC::Allocator::Hooks::PreCycle, [&] { ++Cycles; });
        const auto Ret = Machine.execute(
            "churn", std::vector<ValVariant>{ValVariant(10000U)},
            std::vector<ValType>{ValType(TypeCode::I32)});
        A.setHooks({});
        if (Ret) {
          EXPECT_EQ((*Ret)[0].first.get<uint32_t>(), 10000U);
        } else {
          EXPECT_EQ(Ret.error(), ErrCode::Value::RefHeapFull);
        }
        EXPECT_GT(Cycles.load(), 0U);
        EXPECT_TRUE(Subprocess::raiseLimit(RLIMIT_NPROC));
        return 0;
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

TEST(GCTeardownTest, HostEntryRunsRequestedCycle) {
  // Test a requested cycle when the workers cannot start. A host function asks
  // for a cycle, and the entry of the next host function runs it, before its
  // body.
#if WASMEDGE_OS_LINUX
  constexpr int kNoLimit = 77;
  Subprocess::ChildLimits Limits;
  Limits.Threads = 1;
  const auto Res = Subprocess::runChild(
      [] {
        try {
          std::thread([] {}).join();
          return kNoLimit;
        } catch (const std::system_error &) {
        }
        spdlog::set_level(spdlog::level::off);
        HostVM Machine;
        EXPECT_TRUE(Machine.load());
        auto &C = getController();
        EXPECT_EQ(C.getWorkerState(), WorkerState::Failed);
        uint32_t Cycles = 0, Calls = 0, CyclesInSecond = 0;
        setHook(C.getAllocator(), &GC::Allocator::Hooks::PreCycle,
                [&] { ++Cycles; });
        Machine.OnCall = [&] {
          if (Calls++ == 0) {
            GCAccess::requestCycle(C);
          } else {
            CyclesInSecond = Cycles;
          }
        };
        auto &Ex = Machine.Machine.getExecutor();
        const auto *Func =
            Machine.Machine.getActiveModule()->findFuncExports("run");
        EXPECT_TRUE(Ex.invoke(Func, {}, {}));
        C.getAllocator().setHooks({});
        EXPECT_EQ(Calls, 2U);
        EXPECT_EQ(CyclesInSecond, 1U);
        EXPECT_TRUE(Subprocess::raiseLimit(RLIMIT_NPROC));
        return 0;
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

} // namespace
