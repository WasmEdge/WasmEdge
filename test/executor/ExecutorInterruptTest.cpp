// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/executor/ExecutorInterruptTest.cpp - Interrupt ------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains tests of interrupting the asynchronous executions.
///
//===----------------------------------------------------------------------===//

#include "vm/vm.h"

#include "../common/gcaccess.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

// (module
//   (type (;0;) (func))
//   (memory (;0;) 1)
//   (export "_start" (func 0))
//   (func (;0;) (type 0)
//     loop ;; label = @1
//       br 0 (;@1;)
//     end
//   )
// )
std::array<WasmEdge::Byte, 46> AsyncWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
    0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07,
    0x0a, 0x01, 0x06, 0x5f, 0x73, 0x74, 0x61, 0x72, 0x74, 0x00, 0x00, 0x0a,
    0x09, 0x01, 0x07, 0x00, 0x03, 0x40, 0x0c, 0x00, 0x0b, 0x0b};

constexpr std::chrono::seconds Limit{10};

// (module
//   (import "host" "ready" (func $ready))
//   (memory (export "memory") 1 1 shared)
//   (func (export "loop") (call $ready) (loop (br 0)))
//   (func (export "answer") (result i32) (i32.const 42))
//   (func (export "wait") (param i64) (result i32)
//     (call $ready)
//     (memory.atomic.wait32 (i32.const 0) (i32.const 0) (local.get 0)))
//   (func (export "notify") (param i32) (result i32)
//     (memory.atomic.notify (i32.const 0) (local.get 0))))
std::array<WasmEdge::Byte, 145> LoopWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x12, 0x04, 0x60,
    0x00, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x60, 0x01, 0x7e, 0x01, 0x7f, 0x60,
    0x01, 0x7f, 0x01, 0x7f, 0x02, 0x0e, 0x01, 0x04, 0x68, 0x6f, 0x73, 0x74,
    0x05, 0x72, 0x65, 0x61, 0x64, 0x79, 0x00, 0x00, 0x03, 0x05, 0x04, 0x00,
    0x01, 0x02, 0x03, 0x05, 0x04, 0x01, 0x03, 0x01, 0x01, 0x07, 0x2a, 0x05,
    0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00, 0x04, 0x6c, 0x6f,
    0x6f, 0x70, 0x00, 0x01, 0x06, 0x61, 0x6e, 0x73, 0x77, 0x65, 0x72, 0x00,
    0x02, 0x04, 0x77, 0x61, 0x69, 0x74, 0x00, 0x03, 0x06, 0x6e, 0x6f, 0x74,
    0x69, 0x66, 0x79, 0x00, 0x04, 0x0a, 0x2a, 0x04, 0x09, 0x00, 0x10, 0x00,
    0x03, 0x40, 0x0c, 0x00, 0x0b, 0x0b, 0x04, 0x00, 0x41, 0x2a, 0x0b, 0x0e,
    0x00, 0x10, 0x00, 0x41, 0x00, 0x41, 0x00, 0x20, 0x00, 0xfe, 0x01, 0x02,
    0x00, 0x0b, 0x0a, 0x00, 0x41, 0x00, 0x20, 0x00, 0xfe, 0x00, 0x02, 0x00,
    0x0b};

// Host function that calls a function of the test.
class CallTest : public WasmEdge::Runtime::HostFunction<CallTest> {
public:
  explicit CallTest(std::function<void()> F) noexcept : Func(std::move(F)) {}
  WasmEdge::Expect<void> body(const WasmEdge::Runtime::CallingFrame &) {
    Func();
    return {};
  }

private:
  std::function<void()> Func;
};

// Owner of a module that an async call can still hold after its handle is
// ready.
struct TerminateModule {
  void operator()(WasmEdge::Runtime::Instance::ModuleInstance *Mod) const {
    Mod->terminate();
  }
};
using ModulePtr = std::unique_ptr<WasmEdge::Runtime::Instance::ModuleInstance,
                                  TerminateModule>;

// An executor with an instance of `LoopWasm`. `Ready` runs at the start of each
// call of "loop" or "wait". It owns what it uses, because a call that never
// ends keeps the runner for the rest of the process.
struct LoopRunner : std::enable_shared_from_this<LoopRunner> {
  explicit LoopRunner(std::function<void()> Ready) {
    Host->addHostFunc("ready", std::make_unique<CallTest>(std::move(Ready)));
    WasmEdge::Configure Conf;
    Conf.addProposal(WasmEdge::Proposal::Threads);
    auto AST = *WasmEdge::Loader::Loader(Conf).parseModule(LoopWasm);
    EXPECT_TRUE(WasmEdge::Validator::Validator(Conf).validate(*AST));
    EXPECT_TRUE(Ex.registerModule(Store, *Host));
    Module.reset((*Ex.instantiateModule(Store, *AST)).release());
  }

  const WasmEdge::Runtime::Instance::FunctionInstance *
  find(std::string_view Name) const {
    return Module->findFuncExports(Name);
  }

  void expectAnswer() {
    const auto Res = Ex.invoke(find("answer"), {}, {});
    ASSERT_TRUE(Res);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 42U);
  }

  // Wait for the end of a call. If it does not end, stops it. If that does not
  // help, keeps the runner and returns false.
  template <typename T> bool waitForEnd(const T &Call) {
    if (!Call.waitFor(Limit)) {
      ADD_FAILURE() << "the call still runs";
      Ex.stop();
      if (!Call.waitFor(Limit)) {
        keep();
        return false;
      }
    }
    return true;
  }

  void keep() {
    static auto &Kept = *new std::vector<std::shared_ptr<LoopRunner>>;
    Kept.push_back(shared_from_this());
  }

  // Wait for the end of a stopped call.
  template <typename T> void expectInterrupted(const T &Call) {
    if (waitForEnd(Call)) {
      const auto Res = Call.get();
      ASSERT_FALSE(Res);
      EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::Interrupted);
    }
  }

  // Run "notify" on the memory of `Mem` in this executor.
  uint32_t notify(const LoopRunner &Mem, uint32_t Count) {
    const WasmEdge::ValVariant Param(Count);
    const WasmEdge::ValType Type(WasmEdge::TypeCode::I32);
    const auto Res = Ex.invoke(Mem.find("notify"), {&Param, 1}, {&Type, 1});
    EXPECT_TRUE(Res);
    return Res ? (*Res)[0].first.get<uint32_t>() : 0U;
  }

  // Number of the entries in the waiter list of the memory.
  size_t countWaiters() const {
    auto *const Mem = Module->findMemoryExports("memory");
    std::unique_lock Lock(Mem->getWaiterMapMutex());
    return Mem->getWaiterMap().size();
  }

  WasmEdge::Executor::Executor Ex{WasmEdge::Configure()};
  WasmEdge::Runtime::StoreManager Store;
  ModulePtr Host{new WasmEdge::Runtime::Instance::ModuleInstance("host")};
  ModulePtr Module;
};

template <typename T> void waitUntilEqual(const std::atomic<T> &Var, T Val) {
  const auto Deadline = std::chrono::steady_clock::now() + Limit;
  while (Var.load() != Val) {
    ASSERT_LT(std::chrono::steady_clock::now(), Deadline);
    std::this_thread::yield();
  }
}

void waitForWaiters(const LoopRunner &Mem, size_t Count) {
  const auto Deadline = std::chrono::steady_clock::now() + Limit;
  while (Mem.countWaiters() != Count) {
    ASSERT_LT(std::chrono::steady_clock::now(), Deadline);
    std::this_thread::yield();
  }
}

void spinUntil(std::chrono::steady_clock::time_point Time) {
  while (std::chrono::steady_clock::now() < Time) {
  }
}

void spinFor(std::chrono::nanoseconds Time) {
  spinUntil(std::chrono::steady_clock::now() + Time);
}

// A call of "wait" in the executor of `On`, on the memory of `Mem`.
class WaitCall {
public:
  WaitCall(std::shared_ptr<LoopRunner> On, std::shared_ptr<LoopRunner> Mem,
           std::chrono::nanoseconds Timeout = std::chrono::nanoseconds(-1))
      : On(std::move(On)), Mem(std::move(Mem)) {
    const WasmEdge::ValVariant Param(static_cast<int64_t>(Timeout.count()));
    const WasmEdge::ValType Type(WasmEdge::TypeCode::I64);
    Call = this->On->Ex.asyncInvoke(this->Mem->find("wait"), {&Param, 1},
                                    {&Type, 1});
  }
  ~WaitCall() { end(); }
  WaitCall(const WaitCall &) = delete;
  WaitCall &operator=(const WaitCall &) = delete;

  void cancel() { Call.cancel(); }

  bool isBlocked() const {
    return !Call.waitFor(std::chrono::milliseconds(50));
  }

  // Wait for the end of the call and get the result of the wait.
  WasmEdge::Expect<uint32_t> get() {
    if (!end()) {
      return WasmEdge::Unexpect(WasmEdge::ErrCode::Value::RuntimeError);
    }
    const auto Res = Call.get();
    if (!Res) {
      return WasmEdge::Unexpect(Res.error());
    }
    return (*Res)[0].first.get<uint32_t>();
  }

  void expectInterrupted() {
    const auto Res = get();
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::Interrupted);
  }

  void expectValue(uint32_t Value) {
    const auto Res = get();
    ASSERT_TRUE(Res);
    EXPECT_EQ(*Res, Value);
  }

private:
  bool end() {
    if (!Ended) {
      Ended = On->waitForEnd(Call);
      if (!*Ended) {
        Mem->keep();
      }
    }
    return *Ended;
  }

  std::shared_ptr<LoopRunner> On, Mem;
  WasmEdge::Async<WasmEdge::Expect<
      std::vector<std::pair<WasmEdge::ValVariant, WasmEdge::ValType>>>>
      Call;
  std::optional<bool> Ended;
};

TEST(ExecutorInterruptTest, AsyncRunWasmFile) {
  WasmEdge::Configure Conf;
  WasmEdge::VM::VM VM(Conf);
  {
    auto Timeout =
        std::chrono::system_clock::now() + std::chrono::milliseconds(1);
    auto AsyncResult = VM.asyncRunWasmFile(AsyncWasm, "_start");
    EXPECT_FALSE(AsyncResult.waitUntil(Timeout));
    AsyncResult.cancel();
    auto Result = AsyncResult.get();
    EXPECT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::Interrupted);
  }
  {
    auto Timeout = std::chrono::milliseconds(1);
    auto AsyncResult = VM.asyncRunWasmFile(AsyncWasm, "_start");
    EXPECT_FALSE(AsyncResult.waitFor(Timeout));
    AsyncResult.cancel();
    auto Result = AsyncResult.get();
    EXPECT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::Interrupted);
  }
}

TEST(ExecutorInterruptTest, AsyncExecute) {
  WasmEdge::Configure Conf;
  WasmEdge::VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(AsyncWasm));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  {
    auto Timeout =
        std::chrono::system_clock::now() + std::chrono::milliseconds(1);
    auto AsyncResult = VM.asyncExecute("_start");
    EXPECT_FALSE(AsyncResult.waitUntil(Timeout));
    AsyncResult.cancel();
    auto Result = AsyncResult.get();
    EXPECT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::Interrupted);
  }
  {
    auto Timeout = std::chrono::milliseconds(1);
    auto AsyncResult = VM.asyncExecute("_start");
    EXPECT_FALSE(AsyncResult.waitFor(Timeout));
    AsyncResult.cancel();
    auto Result = AsyncResult.get();
    EXPECT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::Interrupted);
  }
}

TEST(ExecutorInterruptTest, AsyncInvoke) {
  WasmEdge::Configure Conf;
  WasmEdge::Loader::Loader LoadEngine(Conf);
  WasmEdge::Validator::Validator ValidEngine(Conf);
  WasmEdge::Executor::Executor ExecEngine(Conf);
  WasmEdge::Runtime::StoreManager Store;

  auto AST = LoadEngine.parseModule(AsyncWasm);
  ASSERT_TRUE(AST);
  ASSERT_TRUE(ValidEngine.validate(**AST));
  auto ModInst = ExecEngine.instantiateModule(Store, **AST);
  ASSERT_TRUE(ModInst);
  const ModulePtr Module((*ModInst).release());
  auto FuncInst = Module->findFuncExports("_start");
  ASSERT_NE(FuncInst, nullptr);
  {
    auto Timeout =
        std::chrono::system_clock::now() + std::chrono::milliseconds(1);
    auto AsyncResult = ExecEngine.asyncInvoke(FuncInst, {}, {});
    EXPECT_FALSE(AsyncResult.waitUntil(Timeout));
    AsyncResult.cancel();
    auto Result = AsyncResult.get();
    EXPECT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::Interrupted);
  }
  {
    auto Timeout = std::chrono::milliseconds(1);
    auto AsyncResult = ExecEngine.asyncInvoke(FuncInst, {}, {});
    EXPECT_FALSE(AsyncResult.waitFor(Timeout));
    AsyncResult.cancel();
    auto Result = AsyncResult.get();
    EXPECT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::Interrupted);
  }
}

TEST(ExecutorInterruptTest, StopReachesBothInvocations) {
  // Test that a stop of an executor ends each invocation that runs, and no
  // later one.
  const auto Ready = std::make_shared<std::atomic<uint32_t>>(0);
  const auto Runner = std::make_shared<LoopRunner>([Ready] { ++*Ready; });
  const auto First = Runner->Ex.asyncInvoke(Runner->find("loop"), {}, {});
  const auto Second = Runner->Ex.asyncInvoke(Runner->find("loop"), {}, {});
  waitUntilEqual(*Ready, 2U);
  Runner->Ex.stop();
  Runner->expectInterrupted(First);
  Runner->expectInterrupted(Second);
  Runner->expectAnswer();
}

TEST(ExecutorInterruptTest, CancelStopsInterpreterLoop) {
  // Test that a cancel ends only the invocation of its stop state.
  struct Shared {
    std::atomic<uint32_t> Ready{0};
    std::atomic<WasmEdge::Executor::StopState *> Stops[2] = {};
  };
  const auto State = std::make_shared<Shared>();
  const auto Runner = std::make_shared<LoopRunner>([State] {
    State->Stops[State->Ready] = WasmEdge::GCAccess::getCurrentStop();
    ++State->Ready;
  });
  // The stop state is valid only while its invocation runs.
  const auto Cancel = [&](const auto &Call, uint32_t Idx) {
    auto *const Stop = State->Stops[Idx].load();
    if (Stop != nullptr && !Call.waitFor(std::chrono::milliseconds(50))) {
      Runner->Ex.getProducer().cancel(*Stop);
    } else {
      ADD_FAILURE() << "call " << Idx << " does not run";
    }
    Runner->expectInterrupted(Call);
  };
  const auto First = Runner->Ex.asyncInvoke(Runner->find("loop"), {}, {});
  waitUntilEqual(State->Ready, 1U);
  const auto Second = Runner->Ex.asyncInvoke(Runner->find("loop"), {}, {});
  waitUntilEqual(State->Ready, 2U);
  Cancel(First, 0);
  Runner->expectAnswer();
  Cancel(Second, 1);
}

TEST(ExecutorInterruptTest, EarlyCancelStopsLaunch) {
  // Test a cancel right after the launch, which can precede the start of the
  // invocation on its thread. Best-effort race.
  const auto Runner = std::make_shared<LoopRunner>([] {});
  for (int I = 0; I < 100 && !HasFailure(); ++I) {
    auto Call = Runner->Ex.asyncInvoke(Runner->find("loop"), {}, {});
    Call.cancel();
    Runner->expectInterrupted(Call);
  }
  Runner->expectAnswer();
}

TEST(ExecutorInterruptTest, LateStopSparesNextCall) {
  // Test a stop with no invocation, and one that comes after the last poll of
  // an invocation. The next call runs to its end.
  const auto Runner = std::make_shared<LoopRunner>([] {});
  Runner->Ex.stop();
  Runner->expectAnswer();

  WasmEdge::Runtime::Instance::ModuleInstance Host("late");
  Host.addHostFunc("stop",
                   std::make_unique<CallTest>([&] { Runner->Ex.stop(); }));
  EXPECT_TRUE(Runner->Ex.invoke(Host.findFuncExports("stop"), {}, {}));
  Runner->expectAnswer();
}

TEST(ExecutorInterruptTest, NestedProducerKeepsRunning) {
  // Test a host function that calls another executor. A stop of the outer
  // executor does not end the inner call. The outer call ends at its next poll.
  const auto InnerReady = std::make_shared<std::atomic<bool>>(false);
  const auto InnerDone = std::make_shared<std::atomic<bool>>(false);
  const auto Inner =
      std::make_shared<LoopRunner>([InnerReady] { *InnerReady = true; });
  const auto Outer = std::make_shared<LoopRunner>([Inner, InnerDone] {
    const auto *const Stop = WasmEdge::GCAccess::getCurrentStop();
    const auto Res = Inner->Ex.invoke(Inner->find("loop"), {}, {});
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::Interrupted);
    EXPECT_EQ(WasmEdge::GCAccess::getCurrentStop(), Stop);
    *InnerDone = true;
  });
  const auto Call = Outer->Ex.asyncInvoke(Outer->find("loop"), {}, {});
  waitUntilEqual(*InnerReady, true);
  Outer->Ex.stop();
  EXPECT_FALSE(Call.waitFor(std::chrono::milliseconds(50)));
  EXPECT_FALSE(*InnerDone);
  Inner->Ex.stop();
  Outer->expectInterrupted(Call);
  EXPECT_TRUE(*InnerDone);
}

TEST(ExecutorInterruptTest, CancelSparesNestedCall) {
  // Test a host function that calls its own executor. A cancel of the outer
  // call does not end the inner one, and a stop of the executor does. The outer
  // call ends at its next poll.
  struct Shared {
    LoopRunner *Runner = nullptr;
    std::atomic<uint32_t> Ready{0};
    std::atomic<bool> InnerDone{false};
  };
  const auto State = std::make_shared<Shared>();
  const auto Runner = std::make_shared<LoopRunner>([State] {
    if (++State->Ready == 1) {
      auto &Own = *State->Runner;
      const auto Res = Own.Ex.invoke(Own.find("loop"), {}, {});
      ASSERT_FALSE(Res);
      EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::Interrupted);
      State->InnerDone = true;
    }
  });
  State->Runner = Runner.get();
  auto Call = Runner->Ex.asyncInvoke(Runner->find("loop"), {}, {});
  waitUntilEqual(State->Ready, 2U);
  Call.cancel();
  EXPECT_FALSE(Call.waitFor(std::chrono::milliseconds(50)));
  EXPECT_FALSE(State->InnerDone);
  Runner->Ex.stop();
  Runner->expectInterrupted(Call);
  EXPECT_TRUE(State->InnerDone);
}

TEST(ExecutorInterruptTest, StopRacesWaitRegistration) {
  // Test a stop before, during, and after the registration of a waiter. The
  // waiter always wakes. The waiter of another executor on the same memory
  // stays blocked. Best-effort race.
  const auto Ready = std::make_shared<std::atomic<uint32_t>>(0);
  const auto Runner = std::make_shared<LoopRunner>([Ready] { ++*Ready; });
  const auto Other = std::make_shared<LoopRunner>([] {});
  WaitCall Blocked(Other, Runner);
  waitForWaiters(*Runner, 1);
  for (uint32_t I = 0; I < 400 && !HasFailure(); ++I) {
    const uint32_t Count = *Ready;
    WaitCall Call(Runner, Runner);
    if (I % 4 != 0) {
      waitUntilEqual(*Ready, Count + 1);
      spinFor(std::chrono::nanoseconds(I % 100 * 50));
    }
    Runner->Ex.stop();
    Call.expectInterrupted();
  }
  EXPECT_TRUE(Blocked.isBlocked());
  EXPECT_EQ(Runner->countWaiters(), 1U);
  Other->Ex.stop();
  Blocked.expectInterrupted();
  EXPECT_EQ(Runner->countWaiters(), 0U);
}

TEST(ExecutorInterruptTest, StopWakesWaitersOnTwoMemories) {
  // Test a stop of an executor with waiters on two memories. It wakes both. The
  // waiters of another executor on these memories stay blocked.
  const auto First = std::make_shared<LoopRunner>([] {});
  const auto Second = std::make_shared<LoopRunner>([] {});
  WaitCall OnFirst(First, First), OnSecond(First, Second);
  WaitCall OtherOnFirst(Second, First), OtherOnSecond(Second, Second);
  waitForWaiters(*First, 2);
  waitForWaiters(*Second, 2);
  First->Ex.stop();
  OnFirst.expectInterrupted();
  OnSecond.expectInterrupted();
  EXPECT_TRUE(OtherOnFirst.isBlocked());
  EXPECT_TRUE(OtherOnSecond.isBlocked());
  Second->Ex.stop();
  OtherOnFirst.expectInterrupted();
  OtherOnSecond.expectInterrupted();
}

TEST(ExecutorInterruptTest, StopWakesOnlyOwnWaiter) {
  // Test two executors with waiters on one memory and equal start generations.
  // A stop of one executor wakes only its own waiter, whichever came first.
  for (const bool StopFirst : {true, false}) {
    SCOPED_TRACE(StopFirst ? "stop first" : "stop second");
    const auto Generation = std::make_shared<std::atomic<uint64_t>>(0);
    const auto Runner = std::make_shared<LoopRunner>([Generation] {
      *Generation = WasmEdge::GCAccess::getCurrentStop()->StartGeneration;
    });
    const auto Other = std::make_shared<LoopRunner>([] {});
    WaitCall First(Runner, Runner);
    waitForWaiters(*Runner, 1);
    const uint64_t Start = *Generation;
    WaitCall Second(Other, Runner);
    waitForWaiters(*Runner, 2);
    EXPECT_EQ(*Generation, Start);
    auto &Stopped = StopFirst ? First : Second;
    auto &Waiting = StopFirst ? Second : First;
    (StopFirst ? Runner : Other)->Ex.stop();
    Stopped.expectInterrupted();
    EXPECT_TRUE(Waiting.isBlocked());
    EXPECT_EQ(Runner->countWaiters(), 1U);
    EXPECT_EQ(Runner->notify(*Runner, 2), 1U);
    Waiting.expectValue(0);
  }
}

TEST(ExecutorInterruptTest, NestedWaitStopsWithItsProducer) {
  // Test a host function that enters another executor, which waits. A stop of
  // the outer executor does not wake the wait. A stop of the inner one does,
  // and the outer call returns.
  const auto Inner = std::make_shared<LoopRunner>([] {});
  const auto Outer = std::make_shared<LoopRunner>([Inner] {
    const WasmEdge::ValVariant Param(INT64_C(-1));
    const WasmEdge::ValType Type(WasmEdge::TypeCode::I64);
    const auto Res =
        Inner->Ex.invoke(Inner->find("wait"), {&Param, 1}, {&Type, 1});
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::Interrupted);
  });
  const auto Call = Outer->Ex.asyncInvoke(Outer->find("loop"), {}, {});
  waitForWaiters(*Inner, 1);
  Outer->Ex.stop();
  EXPECT_FALSE(Call.waitFor(std::chrono::milliseconds(50)));
  EXPECT_EQ(Inner->countWaiters(), 1U);
  Inner->Ex.stop();
  Outer->expectInterrupted(Call);
  EXPECT_EQ(Inner->countWaiters(), 0U);
}

TEST(ExecutorInterruptTest, LaterWaiterStaysParked) {
  // Test a wait that starts after a stop of its executor. Only a notify ends
  // it.
  const auto Runner = std::make_shared<LoopRunner>([] {});
  WaitCall Stopped(Runner, Runner);
  waitForWaiters(*Runner, 1);
  Runner->Ex.stop();
  WaitCall Later(Runner, Runner);
  Stopped.expectInterrupted();
  waitForWaiters(*Runner, 1);
  EXPECT_TRUE(Later.isBlocked());
  EXPECT_EQ(Runner->notify(*Runner, 1), 1U);
  Later.expectValue(0);
}

TEST(ExecutorInterruptTest, NotifySkipsLeavingWaiter) {
  // Test a notify with a count of 1 while one of two waiters of an executor
  // leaves. The notify always reaches a waiter. Best-effort race.
  //
  //   1.  A stop of the waiter is published, and its wake did not come yet.
  //   2.  A cancel of the waiter returned, and its entry can still be there.
  //   3.  The timeout of the waiter passes. The notify reaches either one.
  struct Shared {
    std::atomic<uint32_t> Ready{0};
    std::atomic<std::chrono::steady_clock::time_point> Start;
    std::atomic<WasmEdge::Executor::StopState *> Stop{nullptr};
  };
  const auto State = std::make_shared<Shared>();
  const auto Runner = std::make_shared<LoopRunner>([State] {
    State->Stop = WasmEdge::GCAccess::getCurrentStop();
    State->Start = std::chrono::steady_clock::now();
    ++State->Ready;
  });
  // 1. and 2.
  for (uint32_t I = 0; I < 100 && !HasFailure(); ++I) {
    WaitCall First(Runner, Runner);
    waitForWaiters(*Runner, 1);
    auto *const FirstStop = State->Stop.load();
    WaitCall Second(Runner, Runner);
    waitForWaiters(*Runner, 2);
    if (HasFailure()) {
      break;
    }
    const bool FirstLeaves = I % 2 == 0;
    auto &Leaving = FirstLeaves ? First : Second;
    auto &Staying = FirstLeaves ? Second : First;
    auto &Stop = FirstLeaves ? *FirstStop : *State->Stop.load();
    const bool IsCancel = I % 4 >= 2;
    if (IsCancel) {
      Runner->Ex.getProducer().cancel(Stop);
    } else {
      Stop.Flag.store(1);
    }
    EXPECT_EQ(Runner->notify(*Runner, 1), 1U);
    Staying.expectValue(0);
    if (!IsCancel) {
      Runner->Ex.stop();
    }
    Leaving.expectInterrupted();
  }

  // 3.
  constexpr std::chrono::microseconds Timeout{500};
  for (uint32_t I = 0; I < 50 && !HasFailure(); ++I) {
    WaitCall Staying(Runner, Runner);
    waitForWaiters(*Runner, 1);
    const uint32_t Ready = State->Ready;
    WaitCall Leaving(Runner, Runner, Timeout);
    waitUntilEqual(State->Ready, Ready + 1);
    spinUntil(State->Start.load() + Timeout + std::chrono::microseconds(2 * I));
    EXPECT_EQ(Runner->notify(*Runner, 1), 1U);
    const auto Res = Leaving.get();
    ASSERT_TRUE(Res);
    if (*Res == 0) {
      EXPECT_EQ(Runner->countWaiters(), 1U);
      EXPECT_EQ(Runner->notify(*Runner, 1), 1U);
    } else {
      EXPECT_EQ(*Res, 2U);
    }
    Staying.expectValue(0);
  }
}

TEST(ExecutorInterruptTest, TwoNotifiesWakeTwoWaiters) {
  // Test two notifies with a count of 1 in a row, with two waiters. Each wakes
  // one waiter, also while the entry of the first one is still in the list.
  // Best-effort race.
  const auto Runner = std::make_shared<LoopRunner>([] {});
  for (uint32_t I = 0; I < 300 && !HasFailure(); ++I) {
    WaitCall First(Runner, Runner), Second(Runner, Runner);
    waitForWaiters(*Runner, 2);
    EXPECT_EQ(Runner->notify(*Runner, 1), 1U);
    EXPECT_EQ(Runner->notify(*Runner, 1), 1U);
    First.expectValue(0);
    Second.expectValue(0);
  }
  EXPECT_EQ(Runner->countWaiters(), 0U);
}

TEST(ExecutorInterruptTest, NotifyRacesCancelAndDeadline) {
  // Test a notify with a count of 1 that races the end of the only waiter. It
  // returns 1 if and only if the wait returns 0. Best-effort race.
  //
  //   1.  A cancel of the call of the waiter.
  //   2.  The deadline of the wait.
  const auto Start =
      std::make_shared<std::atomic<std::chrono::steady_clock::time_point>>();
  const auto Ready = std::make_shared<std::atomic<uint32_t>>(0);
  const auto Runner = std::make_shared<LoopRunner>([Start, Ready] {
    *Start = std::chrono::steady_clock::now();
    ++*Ready;
  });
  // The cancel must not stop the notify.
  const auto Other = std::make_shared<LoopRunner>([] {});

  // 1.
  for (uint32_t I = 0; I < 100 && !HasFailure(); ++I) {
    WaitCall Call(Runner, Runner);
    waitForWaiters(*Runner, 1);
    std::atomic<bool> Go{false};
    std::thread Canceller([&] {
      while (!Go) {
      }
      spinFor(std::chrono::microseconds(I % 10));
      Call.cancel();
    });
    Go = true;
    const uint32_t Woken = Other->notify(*Runner, 1);
    Canceller.join();
    if (Woken == 0) {
      Call.expectInterrupted();
    } else {
      EXPECT_EQ(Woken, 1U);
      Call.expectValue(0);
    }
  }

  // 2.
  constexpr std::chrono::microseconds Timeout{500};
  for (uint32_t I = 0; I < 100 && !HasFailure(); ++I) {
    const uint32_t Count = *Ready;
    WaitCall Call(Runner, Runner, Timeout);
    waitUntilEqual(*Ready, Count + 1);
    spinUntil(Start->load() + Timeout + std::chrono::microseconds(I));
    const uint32_t Woken = Other->notify(*Runner, 1);
    EXPECT_LE(Woken, 1U);
    Call.expectValue(Woken == 0 ? 2 : 0);
  }
}

TEST(ExecutorInterruptTest, ParkedWaiterAllowsWindow) {
  // Test a thread that stops the world while a waiter is parked. The waiter
  // does not delay it. A stop then removes the waiter from the list, and the
  // call returns after the end of the window.
  const auto Runner = std::make_shared<LoopRunner>([] {});
  WaitCall Call(Runner, Runner);
  waitForWaiters(*Runner, 1);
  auto &Ctrl = *WasmEdge::Runtime::RefHeap::getGlobal()->getController();
  const auto Window = std::async(std::launch::async, [&] {
    const auto Entered = WasmEdge::GC::ExclusiveWindow::enter(
        Ctrl, WasmEdge::GC::ExclusiveState::Grow);
    EXPECT_TRUE(Entered);
    Runner->Ex.stop();
    waitForWaiters(*Runner, 0);
    EXPECT_TRUE(Call.isBlocked());
  });
  if (Window.wait_for(Limit) != std::future_status::ready) {
    ADD_FAILURE() << "the waiter delays the window";
    Runner->Ex.stop();
  }
  Window.wait();
  Call.expectInterrupted();
}

} // namespace
