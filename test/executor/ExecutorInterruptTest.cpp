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

#include "vm/component_vm.h"
#include "vm/vm.h"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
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

// Host function that runs the exported "spin" of its caller and ignores how it
// ends. It fails after too many calls, so that a broken limit cannot hang.
class RunSpin : public WasmEdge::Runtime::HostFunction<RunSpin> {
public:
  WasmEdge::Expect<void> body(const WasmEdge::Runtime::CallingFrame &Frame) {
    if (++Count > 200) {
      return WasmEdge::Unexpect(WasmEdge::ErrCode::Value::HostFuncError);
    }
    auto *Func = Frame.getModule()->findFuncExports("spin");
    Frame.getExecutor()->invoke(Func, {}, {});
    return {};
  }

private:
  uint32_t Count = 0;
};

TEST(ExecutorInterruptTest, TimeLimit) {
  // Test the time limit of the configuration.
  //
  //   1.  An execution over the limit is interrupted, and the next one has the
  //       whole limit again.
  //   2.  An execution within the limit is not interrupted.
  //   3.  An execution over the limit is interrupted when a host function
  //       ignores the interruption of the execution it runs.
  //   4.  A start function over the limit is interrupted at the instantiation.
  //   5.  A component is interrupted at the invocation of a function, and at
  //       the instantiation with that function as its start function.

  // (module
  //   (func (export "loop") (loop (br 0)))
  //   (func (export "nop")))
  std::array<WasmEdge::Byte, 49> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
      0x01, 0x60, 0x00, 0x00, 0x03, 0x03, 0x02, 0x00, 0x00, 0x07,
      0x0e, 0x02, 0x04, 0x6c, 0x6f, 0x6f, 0x70, 0x00, 0x00, 0x03,
      0x6e, 0x6f, 0x70, 0x00, 0x01, 0x0a, 0x0c, 0x02, 0x07, 0x00,
      0x03, 0x40, 0x0c, 0x00, 0x0b, 0x0b, 0x02, 0x00, 0x0b};

  // An execution over the limit is interrupted, twice in a row.
  {
    WasmEdge::Configure Conf;
    Conf.getRuntimeConfigure().setTimeLimit(1);
    WasmEdge::VM::VM VM(Conf);
    ASSERT_TRUE(VM.loadWasm(Wasm));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());
    for (uint32_t I = 0; I < 2; ++I) {
      auto Result = VM.execute("loop");
      EXPECT_FALSE(Result);
      EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::Interrupted);
    }
  }

  // An execution within the limit is not interrupted.
  {
    WasmEdge::Configure Conf;
    Conf.getRuntimeConfigure().setTimeLimit(5000);
    WasmEdge::VM::VM VM(Conf);
    ASSERT_TRUE(VM.loadWasm(Wasm));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());
    EXPECT_TRUE(VM.execute("nop"));
  }

  // The host function ignores the interruption of "spin", and "outer" is
  // still interrupted.
  {
    // (module
    //   (import "host" "f" (func))
    //   (func (export "outer") (loop (call 0) (br 0)))
    //   (func (export "spin") (loop (br 0))))
    std::array<WasmEdge::Byte, 70> NestedWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
        0x00, 0x00, 0x02, 0x0a, 0x01, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x01, 0x66,
        0x00, 0x00, 0x03, 0x03, 0x02, 0x00, 0x00, 0x07, 0x10, 0x02, 0x05, 0x6f,
        0x75, 0x74, 0x65, 0x72, 0x00, 0x01, 0x04, 0x73, 0x70, 0x69, 0x6e, 0x00,
        0x02, 0x0a, 0x13, 0x02, 0x09, 0x00, 0x03, 0x40, 0x10, 0x00, 0x0c, 0x00,
        0x0b, 0x0b, 0x07, 0x00, 0x03, 0x40, 0x0c, 0x00, 0x0b, 0x0b};
    WasmEdge::Configure Conf;
    Conf.getRuntimeConfigure().setTimeLimit(5);
    WasmEdge::Runtime::Instance::ModuleInstance HostMod("host");
    HostMod.addHostFunc("f", std::make_unique<RunSpin>());
    WasmEdge::VM::VM VM(Conf);
    ASSERT_TRUE(VM.registerModule(HostMod));
    ASSERT_TRUE(VM.loadWasm(NestedWasm));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());
    auto Result = VM.execute("outer");
    EXPECT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::Interrupted);
  }

  // The start function over the limit is interrupted at the instantiation.
  {
    // (module
    //   (func (loop (br 0)))
    //   (start 0))
    std::array<WasmEdge::Byte, 32> StartWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
        0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x08, 0x01, 0x00, 0x0a,
        0x09, 0x01, 0x07, 0x00, 0x03, 0x40, 0x0c, 0x00, 0x0b, 0x0b};
    WasmEdge::Configure Conf;
    Conf.getRuntimeConfigure().setTimeLimit(1);
    WasmEdge::VM::VM VM(Conf);
    ASSERT_TRUE(VM.loadWasm(StartWasm));
    ASSERT_TRUE(VM.validate());
    auto Result = VM.instantiate();
    EXPECT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::Interrupted);
  }

  // The callback of "spin" yields forever. The component is interrupted at
  // the invocation, and at the instantiation with a start section of "spin".
  {
    // (component
    //   (core module $M
    //     (func (export "f") (result i32) (i32.const 1))
    //     (func (export "cb") (param i32 i32 i32) (result i32) (i32.const 1)))
    //   (core instance $m (instantiate $M))
    //   (func (export "spin") async
    //     (canon lift (core func $m "f") async (callback (func $m "cb")))))
    std::array<WasmEdge::Byte, 114> CompWasm{
        0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x34, 0x00, 0x61,
        0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0c, 0x02, 0x60, 0x00, 0x01,
        0x7f, 0x60, 0x03, 0x7f, 0x7f, 0x7f, 0x01, 0x7f, 0x03, 0x03, 0x02, 0x00,
        0x01, 0x07, 0x0a, 0x02, 0x01, 0x66, 0x00, 0x00, 0x02, 0x63, 0x62, 0x00,
        0x01, 0x0a, 0x0b, 0x02, 0x04, 0x00, 0x41, 0x01, 0x0b, 0x04, 0x00, 0x41,
        0x01, 0x0b, 0x02, 0x04, 0x01, 0x00, 0x00, 0x00, 0x07, 0x05, 0x01, 0x43,
        0x00, 0x01, 0x00, 0x06, 0x0e, 0x02, 0x00, 0x00, 0x01, 0x00, 0x01, 0x66,
        0x00, 0x00, 0x01, 0x00, 0x02, 0x63, 0x62, 0x08, 0x09, 0x01, 0x00, 0x00,
        0x00, 0x02, 0x06, 0x07, 0x01, 0x00, 0x0b, 0x0a, 0x01, 0x00, 0x04, 0x73,
        0x70, 0x69, 0x6e, 0x01, 0x00, 0x00};
    WasmEdge::Configure Conf;
    Conf.addProposal(WasmEdge::Proposal::Component);
    Conf.getRuntimeConfigure().setTimeLimit(1);
    {
      WasmEdge::VM::ComponentVM VM(Conf);
      ASSERT_TRUE(VM.loadWasm(CompWasm));
      ASSERT_TRUE(VM.validate());
      ASSERT_TRUE(VM.instantiate());
      auto Result = VM.execute("spin");
      EXPECT_FALSE(Result);
      EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::Interrupted);
    }
    {
      // The start section is hand-encoded: (start 0).
      std::vector<WasmEdge::Byte> StartWasm(CompWasm.begin(), CompWasm.end());
      StartWasm.insert(StartWasm.end(), {0x09, 0x03, 0x00, 0x00, 0x00});
      WasmEdge::VM::ComponentVM VM(Conf);
      ASSERT_TRUE(VM.loadWasm(StartWasm));
      ASSERT_TRUE(VM.validate());
      auto Result = VM.instantiate();
      EXPECT_FALSE(Result);
      EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::Interrupted);
    }
  }
}

} // namespace
