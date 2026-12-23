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
#include "runtime/instance/module.h"
#include "runtime/instance/table.h"
#include "runtime/refheap.h"
#include "vm/component_vm.h"
#include "vm/vm.h"

#include "../common/gcaccess.h"
#include "../common/subprocess.h"
#include "gchelpers.h"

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
#include <sys/wait.h>
#include <unistd.h>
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

/// Exit codes of a child.
constexpr int kExitedInHost = 41;
constexpr int kLateFailure = 42;

/// Run `Body` in a child and check its exit code. Returns the output of the
/// child, or nothing in a child of a later call, which skips this one.
std::optional<std::string> expectExit(const std::function<int()> &Body,
                                      int Code = 0) {
  const auto Res = Subprocess::runChild(Body, 60s);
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
      Check(!Tab.growTableExclusive(1, {}), "grow");
      Check(Tab.growTableExclusive(0, {}) == 1U, "grow by zero");
      Check(Tab.getSize() == 1, "size");
      std::array<Runtime::Instance::ModuleInstance *, 1> Targets{&Host};
      Check(IsRefused(Coredump::restoreStaged({Targets, "none"})), "restore");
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
        while (Tab.growTableExclusive(1, {})) {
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

#endif

} // namespace
