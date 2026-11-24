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

} // namespace
