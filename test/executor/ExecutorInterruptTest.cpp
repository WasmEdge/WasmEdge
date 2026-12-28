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

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <initializer_list>
#include <mutex>
#include <string_view>
#include <thread>

namespace {

using namespace std::literals;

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

TEST(ExecutorInterruptTest, AtomicWait) {
  // Test cancelling a thread blocked in memory.atomic.wait32.
  //
  //   1.  Another waiter left the same address before.
  //   2.  Another waiter left another address before.
  //   3.  Another waiter is blocked on another memory.

  // (module
  //   (memory (export "m0") 1 1 shared)
  //   (memory (export "m1") 1 1 shared)
  //   (func (export "wait0") (param i32 i64) (result i32)
  //     (memory.atomic.wait32 0 (local.get 0) (i32.const 0) (local.get 1)))
  //   (func (export "wait1") (param i32 i64) (result i32)
  //     (memory.atomic.wait32 1 (local.get 0) (i32.const 0) (local.get 1))))
  std::array<WasmEdge::Byte, 90> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x07, 0x01, 0x60,
      0x02, 0x7f, 0x7e, 0x01, 0x7f, 0x03, 0x03, 0x02, 0x00, 0x00, 0x05, 0x07,
      0x02, 0x03, 0x01, 0x01, 0x03, 0x01, 0x01, 0x07, 0x1b, 0x04, 0x02, 0x6d,
      0x30, 0x02, 0x00, 0x02, 0x6d, 0x31, 0x02, 0x01, 0x05, 0x77, 0x61, 0x69,
      0x74, 0x30, 0x00, 0x00, 0x05, 0x77, 0x61, 0x69, 0x74, 0x31, 0x00, 0x01,
      0x0a, 0x1c, 0x02, 0x0c, 0x00, 0x20, 0x00, 0x41, 0x00, 0x20, 0x01, 0xfe,
      0x01, 0x02, 0x00, 0x0b, 0x0d, 0x00, 0x20, 0x00, 0x41, 0x00, 0x20, 0x01,
      0xfe, 0x01, 0x42, 0x01, 0x00, 0x0b};
  const std::initializer_list<WasmEdge::ValType> ParamTypes{
      WasmEdge::ValType(WasmEdge::TypeCode::I32),
      WasmEdge::ValType(WasmEdge::TypeCode::I64)};
  constexpr int64_t Forever = -1;
  constexpr int64_t OneMillisecond = 1000000;
  constexpr auto Deadline = 10s;

  // Yields until the memory has a waiter. Returns false at the deadline.
  auto HasWaiter = [&](WasmEdge::VM::VM &VM, std::string_view Name) {
    auto *MemInst = VM.getActiveModule()->findMemoryExports(Name);
    const auto Until = std::chrono::steady_clock::now() + Deadline;
    while (std::chrono::steady_clock::now() < Until) {
      {
        std::unique_lock<std::mutex> Lock(MemInst->getWaiterMapMutex());
        if (!MemInst->getWaiterMap().empty()) {
          return true;
        }
      }
      std::this_thread::yield();
    }
    return false;
  };
  auto ExpectInterrupted = [&](WasmEdge::VM::VM &VM, auto &AsyncResult,
                               std::string_view Name) {
    const bool IsDone = AsyncResult.waitFor(Deadline);
    EXPECT_TRUE(IsDone);
    if (!IsDone) {
      // Release the blocked thread before the VM is destroyed.
      auto *MemInst = VM.getActiveModule()->findMemoryExports(Name);
      {
        std::unique_lock<std::mutex> Lock(MemInst->getWaiterMapMutex());
        for (auto &Entry : MemInst->getWaiterMap()) {
          std::unique_lock<std::mutex> EntryLock(Entry.second.Mutex);
          Entry.second.Notified = true;
        }
      }
      MemInst->notifyAllWaiters();
    }
    auto Result = AsyncResult.get();
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::Interrupted);
  };

  // Another waiter left the same address, or another address, before.
  for (const uint32_t Address : {UINT32_C(0), UINT32_C(8)}) {
    SCOPED_TRACE(Address);
    WasmEdge::Configure Conf;
    Conf.addProposal(WasmEdge::Proposal::Threads);
    WasmEdge::VM::VM VM(Conf);
    ASSERT_TRUE(VM.loadWasm(Wasm));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());
    auto Blocked = VM.asyncExecute(
        "wait0",
        std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), Forever},
        ParamTypes);
    EXPECT_TRUE(HasWaiter(VM, "m0"));
    auto Left = VM.execute(
        "wait0",
        std::initializer_list<WasmEdge::ValVariant>{Address, OneMillisecond},
        ParamTypes);
    EXPECT_TRUE(Left);
    if (Left) {
      EXPECT_EQ((*Left)[0].first.get<uint32_t>(), UINT32_C(2));
    }
    Blocked.cancel();
    ExpectInterrupted(VM, Blocked, "m0");
  }

  // Another waiter is blocked on another memory.
  {
    WasmEdge::Configure Conf;
    Conf.addProposal(WasmEdge::Proposal::Threads);
    WasmEdge::VM::VM VM(Conf);
    ASSERT_TRUE(VM.loadWasm(Wasm));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());
    auto First = VM.asyncExecute(
        "wait0",
        std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), Forever},
        ParamTypes);
    EXPECT_TRUE(HasWaiter(VM, "m0"));
    auto Second = VM.asyncExecute(
        "wait1",
        std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), Forever},
        ParamTypes);
    EXPECT_TRUE(HasWaiter(VM, "m1"));
    First.cancel();
    ExpectInterrupted(VM, First, "m0");
    ExpectInterrupted(VM, Second, "m1");
  }
}

} // namespace
