// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/executor/ExecutorInterruptTest.cpp - Interrupt ------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains tests of stopping and cancelling executions.
///
//===----------------------------------------------------------------------===//

#include "vm/vm.h"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <vector>

namespace {

using namespace WasmEdge;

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
  auto Module = ExecEngine.instantiateModule(Store, **AST);
  ASSERT_TRUE(Module);
  auto FuncInst = (*Module)->findFuncExports("_start");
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

// A stop without an active run and the cancel of a finished run do not reach
// the next run.
TEST(ExecutorInterruptTest, StaleStop) {
  // (module (func (export "f")))
  std::array<WasmEdge::Byte, 31> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
      0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01,
      0x66, 0x00, 0x00, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b};
  WasmEdge::Configure Conf;
  WasmEdge::VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(Wasm));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  VM.stop();
  EXPECT_TRUE(VM.execute("f"));
  {
    auto AsyncResult = VM.asyncExecute("f");
    AsyncResult.wait();
    AsyncResult.cancel();
    EXPECT_TRUE(AsyncResult.get());
  }
  EXPECT_TRUE(VM.execute("f"));
}

// Host function that stops the executor that calls it.
class StopExecutor : public Runtime::HostFunction<StopExecutor> {
public:
  Expect<void> body(const Runtime::CallingFrame &Frame) {
    Frame.getExecutor()->stop();
    return {};
  }
};

// Host function that calls the "inner" and then the "probe" export of the
// calling module, and handles the errors of both calls.
class CallInnerAndProbe : public Runtime::HostFunction<CallInnerAndProbe> {
public:
  Expect<void> body(const Runtime::CallingFrame &Frame) {
    auto *Executor = Frame.getExecutor();
    const auto *Module = Frame.getModule();
    auto Inner = Executor->invoke(Module->findFuncExports("inner"), {}, {});
    InnerInterrupted = !Inner && Inner.error() == ErrCode::Value::Interrupted;
    auto Probe = Executor->invoke(Module->findFuncExports("probe"), {}, {});
    ProbeInterrupted = !Probe && Probe.error() == ErrCode::Value::Interrupted;
    return {};
  }
  bool InnerInterrupted = false;
  bool ProbeInterrupted = false;
};

// Module "host" with the host functions of the stop tests.
class StopHostModule : public Runtime::Instance::ModuleInstance {
public:
  StopHostModule() : ModuleInstance("host") {
    addHostFunc("stop", std::make_unique<StopExecutor>());
    auto CP = std::make_unique<CallInnerAndProbe>();
    C = CP.get();
    addHostFunc("call_inner_and_probe", std::move(CP));
  }
  const CallInnerAndProbe &callback() const noexcept { return *C; }

private:
  CallInnerAndProbe *C = nullptr;
};

// A stop request stays set for the whole run. A nested call that it interrupts
// does not clear it, so the next nested call and the caller see it too.
TEST(ExecutorInterruptTest, NestedCallKeepsStop) {
  // (module
  //   (import "host" "stop" (func $stop))
  //   (import "host" "call_inner_and_probe" (func $cb))
  //   (func $inner (export "inner") (call $stop) (block (br 0)))
  //   (func $probe (export "probe") (block))
  //   (func (export "outer") (call $cb) (call $probe)))
  std::array<WasmEdge::Byte, 116> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
      0x00, 0x00, 0x02, 0x29, 0x02, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x04, 0x73,
      0x74, 0x6f, 0x70, 0x00, 0x00, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x14, 0x63,
      0x61, 0x6c, 0x6c, 0x5f, 0x69, 0x6e, 0x6e, 0x65, 0x72, 0x5f, 0x61, 0x6e,
      0x64, 0x5f, 0x70, 0x72, 0x6f, 0x62, 0x65, 0x00, 0x00, 0x03, 0x04, 0x03,
      0x00, 0x00, 0x00, 0x07, 0x19, 0x03, 0x05, 0x69, 0x6e, 0x6e, 0x65, 0x72,
      0x00, 0x02, 0x05, 0x70, 0x72, 0x6f, 0x62, 0x65, 0x00, 0x03, 0x05, 0x6f,
      0x75, 0x74, 0x65, 0x72, 0x00, 0x04, 0x0a, 0x18, 0x03, 0x09, 0x00, 0x10,
      0x00, 0x02, 0x40, 0x0c, 0x00, 0x0b, 0x0b, 0x05, 0x00, 0x02, 0x40, 0x0b,
      0x0b, 0x06, 0x00, 0x10, 0x01, 0x10, 0x03, 0x0b};
  std::vector<RunMode> Modes{RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
  Modes.push_back(RunMode::JIT);
#endif
  for (const auto Mode : Modes) {
    SCOPED_TRACE(static_cast<unsigned>(Mode));
    Configure Conf;
    Conf.getRuntimeConfigure().setRunMode(Mode);
    Conf.getCompilerConfigure().setInterruptible(true);
    StopHostModule HostMod;
    VM::VM VM(Conf);
    ASSERT_TRUE(VM.registerModule(HostMod));
    ASSERT_TRUE(VM.loadWasm(Wasm));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());
    ASSERT_EQ(
        VM.getActiveModule()->findFuncExports("inner")->isCompiledFunction(),
        Mode == RunMode::JIT);
    auto Res = VM.execute("outer");
    EXPECT_TRUE(HostMod.callback().InnerInterrupted);
    EXPECT_TRUE(HostMod.callback().ProbeInterrupted);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::Interrupted);
    EXPECT_TRUE(VM.execute("probe"));
  }
}

// Host function that calls an exported function on another executor.
class CallOther : public Runtime::HostFunction<CallOther> {
public:
  CallOther(Executor::Executor &E) : Exec(E) {}
  Expect<void> body(const Runtime::CallingFrame &) {
    return Exec.invoke(Func, {}, {}).map([](auto &&) {});
  }
  Executor::Executor &Exec;
  const Runtime::Instance::FunctionInstance *Func = nullptr;
};

// Host function that stops another executor, calls an exported function on
// it, and handles the error of that call.
class StopOtherAndCall : public Runtime::HostFunction<StopOtherAndCall> {
public:
  StopOtherAndCall(Executor::Executor &E) : Exec(E) {}
  Expect<void> body(const Runtime::CallingFrame &) {
    Exec.stop();
    auto Res = Exec.invoke(Func, {}, {});
    NestedInterrupted = !Res && Res.error() == ErrCode::Value::Interrupted;
    return {};
  }
  Executor::Executor &Exec;
  const Runtime::Instance::FunctionInstance *Func = nullptr;
  bool NestedInterrupted = false;
};

// A call of executor A, through executor B, back into A joins the run of
// the outer call of A, so a stop of A reaches it.
TEST(ExecutorInterruptTest, ReentryThroughOtherExecutorSharesRun) {
  // (module
  //   (import "host" "call_b" (func $call_b))
  //   (func $probe (export "probe") (block))
  //   (func (export "outer") (call $call_b) (call $probe)))
  std::array<WasmEdge::Byte, 71> WasmA{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
      0x00, 0x00, 0x02, 0x0f, 0x01, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x06, 0x63,
      0x61, 0x6c, 0x6c, 0x5f, 0x62, 0x00, 0x00, 0x03, 0x03, 0x02, 0x00, 0x00,
      0x07, 0x11, 0x02, 0x05, 0x70, 0x72, 0x6f, 0x62, 0x65, 0x00, 0x01, 0x05,
      0x6f, 0x75, 0x74, 0x65, 0x72, 0x00, 0x02, 0x0a, 0x0e, 0x02, 0x05, 0x00,
      0x02, 0x40, 0x0b, 0x0b, 0x06, 0x00, 0x10, 0x00, 0x10, 0x01, 0x0b};
  // (module
  //   (import "host" "stop_a_and_probe" (func $f))
  //   (func (export "run") (call $f)))
  std::array<WasmEdge::Byte, 62> WasmB{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
      0x60, 0x00, 0x00, 0x02, 0x19, 0x01, 0x04, 0x68, 0x6f, 0x73, 0x74,
      0x10, 0x73, 0x74, 0x6f, 0x70, 0x5f, 0x61, 0x5f, 0x61, 0x6e, 0x64,
      0x5f, 0x70, 0x72, 0x6f, 0x62, 0x65, 0x00, 0x00, 0x03, 0x02, 0x01,
      0x00, 0x07, 0x07, 0x01, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x01, 0x0a,
      0x06, 0x01, 0x04, 0x00, 0x10, 0x00, 0x0b};
  Configure Conf;
  Loader::Loader Loader(Conf);
  Validator::Validator Validator(Conf);
  Executor::Executor ExecA(Conf);
  Executor::Executor ExecB(Conf);
  Runtime::StoreManager StoreA;
  Runtime::StoreManager StoreB;

  auto CallBP = std::make_unique<CallOther>(ExecB);
  auto &CallB = *CallBP;
  Runtime::Instance::ModuleInstance HostA("host");
  HostA.addHostFunc("call_b", std::move(CallBP));
  ASSERT_TRUE(ExecA.registerModule(StoreA, HostA));
  auto StopAP = std::make_unique<StopOtherAndCall>(ExecA);
  auto &StopA = *StopAP;
  Runtime::Instance::ModuleInstance HostB("host");
  HostB.addHostFunc("stop_a_and_probe", std::move(StopAP));
  ASSERT_TRUE(ExecB.registerModule(StoreB, HostB));

  auto ModA = Loader.parseModule(WasmA);
  ASSERT_TRUE(ModA);
  ASSERT_TRUE(Validator.validate(**ModA));
  auto InstA = ExecA.instantiateModule(StoreA, **ModA);
  ASSERT_TRUE(InstA);
  auto ModB = Loader.parseModule(WasmB);
  ASSERT_TRUE(ModB);
  ASSERT_TRUE(Validator.validate(**ModB));
  auto InstB = ExecB.instantiateModule(StoreB, **ModB);
  ASSERT_TRUE(InstB);
  CallB.Func = (*InstB)->findFuncExports("run");
  StopA.Func = (*InstA)->findFuncExports("probe");

  auto Res = ExecA.invoke((*InstA)->findFuncExports("outer"), {}, {});
  EXPECT_TRUE(StopA.NestedInterrupted);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::Interrupted);
}

// runWasmFile() is one run: a stop request from the start function also
// interrupts the requested function.
TEST(ExecutorInterruptTest, RunWasmFileIsOneRun) {
  // (module
  //   (import "host" "stop" (func $stop))
  //   (start $stop)
  //   (func (export "probe") (block)))
  std::array<WasmEdge::Byte, 56> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
      0x00, 0x00, 0x02, 0x0d, 0x01, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x04, 0x73,
      0x74, 0x6f, 0x70, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x07, 0x09, 0x01,
      0x05, 0x70, 0x72, 0x6f, 0x62, 0x65, 0x00, 0x01, 0x08, 0x01, 0x00, 0x0a,
      0x07, 0x01, 0x05, 0x00, 0x02, 0x40, 0x0b, 0x0b};
  Configure Conf;
  StopHostModule HostMod;
  VM::VM VM(Conf);
  ASSERT_TRUE(VM.registerModule(HostMod));
  auto Res = VM.runWasmFile(Wasm, "probe");
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::Interrupted);
  EXPECT_TRUE(VM.execute("probe"));
}

} // namespace
