// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/vm/VMTest.cpp - VM characterization tests -----------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Tests of the VM stage machine, module registration, plugin mock fallback,
/// and reuse after cleanup.
///
//===----------------------------------------------------------------------===//

#include "vm/vm.h"

#include "common/configure.h"
#include "common/errcode.h"
#include "common/filesystem.h"
#include "common/spdlog.h"
#include "common/types.h"
#include "host/filesystem.h"
#include "host/wasi/wasimodule.h"
#include "runtime/callingframe.h"
#ifdef WASMEDGE_USE_LLVM
#include "llvm/codegen.h"
#include "llvm/compiler.h"
#endif

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using namespace WasmEdge;

// (module
//   (func (export "f") (result i32) i32.const <Result>))
// Result stays below 64, so that it is a one-byte LEB128 immediate.
constexpr std::array<WasmEdge::Byte, 34> constFuncWasm(WasmEdge::Byte Result) {
  return {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00,   0x00, 0x00, 0x01,
          0x05, 0x01, 0x60, 0x00, 0x01, 0x7f,   0x03, 0x02, 0x01,
          0x00, 0x07, 0x05, 0x01, 0x01, 0x66,   0x00, 0x00, 0x0a,
          0x06, 0x01, 0x04, 0x00, 0x41, Result, 0x0b};
}
const auto ConstFuncWasm = constFuncWasm(7);
const auto OtherConstFuncWasm = constFuncWasm(9);

TEST(VMTest, WorkflowOrder) {
  // Test the workflow order.
  //
  //   1.  Validate before load fails.
  //   2.  Instantiate before validate fails.
  //   3.  Execute without instance fails.
  //   4.  Load validate instantiate execute.
  //   5.  Reinstantiate after register.

  // Validate before load fails.
  {
    Configure Conf;
    VM::VM TestVM(Conf);
    auto Res = TestVM.validate();
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::WrongVMWorkflow);
  }

  // Instantiate before validate fails.
  {
    Configure Conf;
    VM::VM FreshVM(Conf);
    auto FreshRes = FreshVM.instantiate();
    ASSERT_FALSE(FreshRes);
    EXPECT_EQ(FreshRes.error(), ErrCode::Value::WrongVMWorkflow);

    VM::VM LoadedVM(Conf);
    ASSERT_TRUE(LoadedVM.loadWasm(ConstFuncWasm));
    auto LoadedRes = LoadedVM.instantiate();
    ASSERT_FALSE(LoadedRes);
    EXPECT_EQ(LoadedRes.error(), ErrCode::Value::WrongVMWorkflow);
  }

  // Execute without instance fails.
  {
    Configure Conf;
    VM::VM TestVM(Conf);
    auto Res = TestVM.execute("f");
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::WrongInstanceAddress);
  }

  // Load validate instantiate execute.
  {
    Configure Conf;
    VM::VM TestVM(Conf);
    EXPECT_FALSE(TestVM.holdsModule());
    ASSERT_TRUE(TestVM.loadWasm(ConstFuncWasm));
    ASSERT_TRUE(TestVM.validate());
    ASSERT_TRUE(TestVM.instantiate());
    EXPECT_TRUE(TestVM.holdsModule());
    auto Res = TestVM.execute("f");
    ASSERT_TRUE(Res);
    ASSERT_EQ(Res->size(), 1U);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 7U);

    auto FnList = TestVM.getFunctionList();
    ASSERT_EQ(FnList.size(), 1U);
    EXPECT_EQ(FnList[0].first, "f");
  }

  // Reinstantiate after register.
  {
    Configure Conf;
    VM::VM TestVM(Conf);
    ASSERT_TRUE(TestVM.loadWasm(ConstFuncWasm));
    ASSERT_TRUE(TestVM.validate());
    ASSERT_TRUE(TestVM.instantiate());
    ASSERT_TRUE(TestVM.registerModule("ext", ConstFuncWasm));
    ASSERT_TRUE(TestVM.instantiate());
    auto Res = TestVM.execute("f");
    ASSERT_TRUE(Res);
    ASSERT_EQ(Res->size(), 1U);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 7U);
  }
}

TEST(VMTest, RunWasmFile) {
  // Test runWasmFile.
  //
  //   1.  Keeps new instance.
  //   2.  From AST keeps stage.
  //   3.  Failed run wasm file tracks stored unit.

  {
    Configure Conf;
    VM::VM FreshVM(Conf);
    ASSERT_TRUE(FreshVM.runWasmFile(OtherConstFuncWasm, "f"));
    EXPECT_TRUE(FreshVM.instantiate());
    auto Res = FreshVM.execute("f");
    ASSERT_TRUE(Res);
    ASSERT_EQ(Res->size(), 1U);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 9U);

    VM::VM TestVM(Conf);
    ASSERT_TRUE(TestVM.loadWasm(ConstFuncWasm));
    ASSERT_TRUE(TestVM.validate());
    ASSERT_TRUE(TestVM.instantiate());
    Res = TestVM.runWasmFile(OtherConstFuncWasm, "f");
    ASSERT_TRUE(Res);
    ASSERT_EQ(Res->size(), 1U);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 9U);
    Res = TestVM.execute("f");
    ASSERT_TRUE(Res);
    ASSERT_EQ(Res->size(), 1U);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 9U);
    EXPECT_TRUE(TestVM.validate());
    EXPECT_TRUE(TestVM.instantiate());
    Res = TestVM.execute("f");
    ASSERT_TRUE(Res);
    ASSERT_EQ(Res->size(), 1U);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 9U);

    VM::VM FailedVM(Conf);
    ASSERT_TRUE(FailedVM.loadWasm(ConstFuncWasm));
    ASSERT_TRUE(FailedVM.validate());
    ASSERT_TRUE(FailedVM.instantiate());
    auto FailedRes = FailedVM.runWasmFile(OtherConstFuncWasm, "no-such-func");
    ASSERT_FALSE(FailedRes);
    EXPECT_EQ(FailedRes.error(), ErrCode::Value::FuncNotFound);
    Res = FailedVM.execute("f");
    ASSERT_TRUE(Res);
    ASSERT_EQ(Res->size(), 1U);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 9U);
    EXPECT_TRUE(FailedVM.instantiate());
    Res = FailedVM.execute("f");
    ASSERT_TRUE(Res);
    ASSERT_EQ(Res->size(), 1U);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 9U);
  }

  // From AST keeps stage.
  {
    Configure Conf;
    VM::VM TestVM(Conf);
    auto Module = TestVM.getLoader().parseModule(ConstFuncWasm);
    ASSERT_TRUE(Module);
    ASSERT_TRUE(TestVM.runWasmFile(**Module, "f"));
    auto ExecRes = TestVM.execute("f");
    ASSERT_TRUE(ExecRes);
    ASSERT_EQ(ExecRes->size(), 1U);
    EXPECT_EQ((*ExecRes)[0].first.get<uint32_t>(), 7U);
    auto Res = TestVM.validate();
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::WrongVMWorkflow);

    ASSERT_TRUE(TestVM.loadWasm(ConstFuncWasm));
    ASSERT_TRUE(TestVM.validate());
    ASSERT_TRUE(TestVM.instantiate());
    ASSERT_TRUE(TestVM.runWasmFile(**Module, "f"));
    EXPECT_TRUE(TestVM.instantiate());
    ExecRes = TestVM.execute("f");
    ASSERT_TRUE(ExecRes);
    ASSERT_EQ(ExecRes->size(), 1U);
    EXPECT_EQ((*ExecRes)[0].first.get<uint32_t>(), 7U);
  }

  {
    // (module
    //   (func (export "f") (result i32)))
    std::array<WasmEdge::Byte, 32> InvalidWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01,
        0x60, 0x00, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01,
        0x01, 0x66, 0x00, 0x00, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b};
    Configure Conf;
    VM::VM TestVM(Conf);
    ASSERT_TRUE(TestVM.loadWasm(ConstFuncWasm));
    ASSERT_TRUE(TestVM.validate());
    ASSERT_TRUE(TestVM.instantiate());
    ASSERT_FALSE(TestVM.runWasmFile(InvalidWasm, "f"));
    auto ExecRes = TestVM.execute("f");
    ASSERT_TRUE(ExecRes);
    ASSERT_EQ(ExecRes->size(), 1U);
    EXPECT_EQ((*ExecRes)[0].first.get<uint32_t>(), 7U);
    auto Res = TestVM.instantiate();
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::WrongVMWorkflow);
    EXPECT_FALSE(TestVM.validate());
  }
}

TEST(VMTest, RegisterModule) {
  // Test registering modules.
  //
  //   1.  Register and execute by name.
  //   2.  Register duplicate name fails.
  //   3.  Unregister removes store lookup.
  //   4.  Unregister unknown name succeeds.

  // Register and execute by name.
  {
    Configure Conf;
    VM::VM TestVM(Conf);
    ASSERT_TRUE(TestVM.registerModule("ext", ConstFuncWasm));
    auto Res = TestVM.execute("ext", "f");
    ASSERT_TRUE(Res);
    ASSERT_EQ(Res->size(), 1U);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 7U);
  }

  // Register duplicate name fails.
  {
    Configure Conf;
    VM::VM TestVM(Conf);
    ASSERT_TRUE(TestVM.registerModule("dup", ConstFuncWasm));
    auto Res = TestVM.registerModule("dup", ConstFuncWasm);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ModuleNameConflict);
  }

  // Unregister removes store lookup.
  {
    Configure Conf;
    VM::VM TestVM(Conf);
    ASSERT_TRUE(TestVM.registerModule("ext", ConstFuncWasm));
    {
      auto Res = TestVM.execute("ext", "f");
      ASSERT_TRUE(Res);
    }
    ASSERT_TRUE(TestVM.unregisterModule("ext"));
    auto Res = TestVM.execute("ext", "f");
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::WrongInstanceAddress);
  }

  // Unregister unknown name succeeds.
  {
    Configure Conf;
    VM::VM TestVM(Conf);
    EXPECT_TRUE(TestVM.unregisterModule("no-such-module"));
  }
}

TEST(VMTest, ReplacedActiveModule) {
  // Test importing from an active module that is replaced.
  //
  //   1.  Replaced by instantiate.
  //   2.  Replaced by runWasmFile.
  //   3.  Replaced by instantiate in the lazy JIT mode.

  // (module
  //   (import "a" "f" (func $f (result i32)))
  //   (func (export "g") (result i32) call $f))
  std::array<WasmEdge::Byte, 43> ImporterWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01,
      0x60, 0x00, 0x01, 0x7f, 0x02, 0x07, 0x01, 0x01, 0x61, 0x01, 0x66,
      0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01, 0x67,
      0x00, 0x01, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x10, 0x00, 0x0b};

  // Instantiate a module, register it as "a", and register its importer "b".
  auto Setup = [&ImporterWasm](VM::VM &TestVM) {
    ASSERT_TRUE(TestVM.loadWasm(ConstFuncWasm));
    ASSERT_TRUE(TestVM.validate());
    ASSERT_TRUE(TestVM.instantiate());
    ASSERT_NE(TestVM.getActiveModule(), nullptr);
    ASSERT_TRUE(TestVM.registerModule("a", *TestVM.getActiveModule()));
    ASSERT_TRUE(TestVM.registerModule("b", ImporterWasm));
  };
  auto ExpectResult =
      [](const Expect<std::vector<std::pair<ValVariant, ValType>>> &Res,
         uint32_t Expected) {
        ASSERT_TRUE(Res);
        ASSERT_EQ(Res->size(), 1U);
        EXPECT_EQ((*Res)[0].first.get<uint32_t>(), Expected);
      };

  // Replaced by instantiate.
  {
    Configure Conf;
    VM::VM TestVM(Conf);
    ASSERT_NO_FATAL_FAILURE(Setup(TestVM));
    const auto *OldModInst = TestVM.getActiveModule();
    ASSERT_TRUE(TestVM.instantiate());
    EXPECT_NE(TestVM.getActiveModule(), OldModInst);
    ExpectResult(TestVM.execute("b", "g"), 7U);
  }

  // Replaced by runWasmFile.
  {
    Configure Conf;
    VM::VM TestVM(Conf);
    ASSERT_NO_FATAL_FAILURE(Setup(TestVM));
    ExpectResult(TestVM.runWasmFile(OtherConstFuncWasm, "f"), 9U);
    ExpectResult(TestVM.execute("f"), 9U);
    ExpectResult(TestVM.execute("b", "g"), 7U);
  }

#ifdef WASMEDGE_USE_LLVM
  // Replaced by instantiate in the lazy JIT mode.
  {
    Configure Conf;
    Conf.getRuntimeConfigure().setRunMode(RunMode::LazyJIT);
    VM::VM TestVM(Conf);
    ASSERT_NO_FATAL_FAILURE(Setup(TestVM));
    ExpectResult(TestVM.execute("f"), 7U);
    const auto *OldModInst = TestVM.getActiveModule();
    ASSERT_TRUE(OldModInst->findFuncExports("f")->isCompiledFunction());
    ASSERT_TRUE(TestVM.instantiate());
    EXPECT_NE(TestVM.getActiveModule(), OldModInst);
    ExpectResult(TestVM.execute("f"), 7U);
    EXPECT_TRUE(
        TestVM.getActiveModule()->findFuncExports("f")->isCompiledFunction());
    ExpectResult(TestVM.execute("b", "g"), 7U);
  }
#endif
}

TEST(VMTest, FailedInstantiation) {
  // Test the lifetime of the modules whose instantiation fails.
  //
  //   1.  A module that wrote its function into a table stays alive.
  //   2.  A module whose start function wrote to a table stays alive.
  //   3.  A started module that imports only a number is freed.
  //   4.  A module that wrote only a null reference is freed.

  // (module
  //   (type $t (func (result i32)))
  //   (table (export "t") 4 funcref)
  //   (func (export "call") (param i32) (result i32)
  //     (call_indirect (type $t) (local.get 0))))
  std::array<WasmEdge::Byte, 55> TableCallerWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0a, 0x02,
      0x60, 0x00, 0x01, 0x7f, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x03, 0x02,
      0x01, 0x01, 0x04, 0x04, 0x01, 0x70, 0x00, 0x04, 0x07, 0x0c, 0x02,
      0x01, 0x74, 0x01, 0x00, 0x04, 0x63, 0x61, 0x6c, 0x6c, 0x00, 0x00,
      0x0a, 0x09, 0x01, 0x07, 0x00, 0x20, 0x00, 0x11, 0x00, 0x00, 0x0b};

  // (module
  //   (import "a" "t" (table 1 funcref))
  //   (memory 0)
  //   (func $f (result i32) i32.const 42)
  //   (elem (i32.const 0) $f)
  //   (data (i32.const 0) "x"))
  std::array<WasmEdge::Byte, 61> ElemWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01,
      0x60, 0x00, 0x01, 0x7f, 0x02, 0x09, 0x01, 0x01, 0x61, 0x01, 0x74,
      0x01, 0x70, 0x00, 0x01, 0x03, 0x02, 0x01, 0x00, 0x05, 0x03, 0x01,
      0x00, 0x00, 0x09, 0x07, 0x01, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x00,
      0x0a, 0x06, 0x01, 0x04, 0x00, 0x41, 0x2a, 0x0b, 0x0b, 0x07, 0x01,
      0x00, 0x41, 0x00, 0x0b, 0x01, 0x78};

  // Call a slot of the table of the registered module "a".
  auto ExpectSlot = [](VM::VM &TestVM, uint32_t Slot, uint32_t Expected) {
    SCOPED_TRACE(Slot);
    const std::array<ValVariant, 1> Params{Slot};
    const std::array<ValType, 1> ParamTypes{ValType(TypeCode::I32)};
    auto Res = TestVM.execute("a", "call", Params, ParamTypes);
    ASSERT_TRUE(Res);
    ASSERT_EQ(Res->size(), 1U);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), Expected);
  };

  // A heap module "p" that sets Freed when it is deleted.
  auto NewProvider = [](bool &Freed) {
    return new Runtime::Instance::ModuleInstance(
        "p", &Freed, [](void *Data) { *static_cast<bool *>(Data) = true; });
  };

  // A module that wrote its function into a table stays alive.
  {
    // The same module, with slot 1 and result 43, and slot 2 and result 44.
    auto ElemWasm1 = ElemWasm;
    ElemWasm1[40] = 0x01;
    ElemWasm1[50] = 0x2b;
    auto ElemWasm2 = ElemWasm;
    ElemWasm2[40] = 0x02;
    ElemWasm2[50] = 0x2c;
    Configure Conf;
    Conf.addProposal(Proposal::BulkMemoryOperations);
    VM::VM TestVM(Conf);
    ASSERT_TRUE(TestVM.registerModule("a", TableCallerWasm));
    ASSERT_TRUE(TestVM.loadWasm(ElemWasm));
    ASSERT_TRUE(TestVM.validate());
    auto Res = TestVM.instantiate();
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::MemoryOutOfBounds);
    // Neither a named nor an unnamed later failure frees a failed module.
    Res = TestVM.registerModule("c", ElemWasm1);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::MemoryOutOfBounds);
    ASSERT_NO_FATAL_FAILURE(ExpectSlot(TestVM, 1, 43U));
    ASSERT_TRUE(TestVM.loadWasm(ElemWasm2));
    ASSERT_TRUE(TestVM.validate());
    Res = TestVM.instantiate();
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::MemoryOutOfBounds);
    ExpectSlot(TestVM, 0, 42U);
    ExpectSlot(TestVM, 1, 43U);
    ExpectSlot(TestVM, 2, 44U);
  }

  // A module whose start function wrote to a table stays alive.
  {
    // (module
    //   (import "a" "t" (table 1 funcref))
    //   (func $f (result i32) i32.const 45)
    //   (func $start
    //     (table.set (i32.const 3) (ref.func $f))
    //     unreachable)
    //   (elem declare func $f)
    //   (start $start))
    std::array<WasmEdge::Byte, 62> StartWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02,
        0x60, 0x00, 0x01, 0x7f, 0x60, 0x00, 0x00, 0x02, 0x09, 0x01, 0x01,
        0x61, 0x01, 0x74, 0x01, 0x70, 0x00, 0x01, 0x03, 0x03, 0x02, 0x00,
        0x01, 0x08, 0x01, 0x01, 0x09, 0x05, 0x01, 0x03, 0x00, 0x01, 0x00,
        0x0a, 0x10, 0x02, 0x04, 0x00, 0x41, 0x2d, 0x0b, 0x09, 0x00, 0x41,
        0x03, 0xd2, 0x00, 0x26, 0x00, 0x00, 0x0b};
    Configure Conf;
    Conf.addProposal(Proposal::BulkMemoryOperations);
    VM::VM TestVM(Conf);
    ASSERT_TRUE(TestVM.registerModule("a", TableCallerWasm));
    ASSERT_TRUE(TestVM.loadWasm(StartWasm));
    ASSERT_TRUE(TestVM.validate());
    auto Res = TestVM.instantiate();
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::Unreachable);
    Res = TestVM.registerModule("c", ElemWasm);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::MemoryOutOfBounds);
    ExpectSlot(TestVM, 3, 45U);
  }

  // A started module that imports only a number is freed.
  {
    // (module
    //   (import "p" "g" (global i32))
    //   (func $start unreachable)
    //   (start $start))
    std::array<WasmEdge::Byte, 38> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
        0x01, 0x60, 0x00, 0x00, 0x02, 0x08, 0x01, 0x01, 0x70, 0x01,
        0x67, 0x03, 0x7f, 0x00, 0x03, 0x02, 0x01, 0x00, 0x08, 0x01,
        0x00, 0x0a, 0x05, 0x01, 0x03, 0x00, 0x00, 0x0b};
    bool Freed = false;
    auto *Provider = NewProvider(Freed);
    ASSERT_TRUE(Provider->addHostGlobal(
        "g", std::make_unique<Runtime::Instance::GlobalInstance>(
                 AST::GlobalType(TypeCode::I32, ValMut::Const))));
    Configure Conf;
    VM::VM TestVM(Conf);
    ASSERT_TRUE(TestVM.registerModule(*Provider));
    ASSERT_TRUE(TestVM.loadWasm(Wasm));
    ASSERT_TRUE(TestVM.validate());
    auto Res = TestVM.instantiate();
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::Unreachable);
    // The failed module holds no pin, so terminate() deletes the provider.
    Provider->terminate();
    EXPECT_TRUE(Freed);
  }

  // A module that wrote only a null reference is freed.
  {
    // (module
    //   (import "p" "t" (table 1 funcref))
    //   (memory 0)
    //   (elem (i32.const 0) funcref (ref.null func))
    //   (data (i32.const 0) "x"))
    std::array<WasmEdge::Byte, 44> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x02, 0x09, 0x01,
        0x01, 0x70, 0x01, 0x74, 0x01, 0x70, 0x00, 0x01, 0x05, 0x03, 0x01,
        0x00, 0x00, 0x09, 0x09, 0x01, 0x04, 0x41, 0x00, 0x0b, 0x01, 0xd0,
        0x70, 0x0b, 0x0b, 0x07, 0x01, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x78};
    bool Freed = false;
    auto *Provider = NewProvider(Freed);
    ASSERT_TRUE(Provider->addHostTable(
        "t", std::make_unique<Runtime::Instance::TableInstance>(
                 AST::TableType(TypeCode::FuncRef, 1))));
    Configure Conf;
    Conf.addProposal(Proposal::BulkMemoryOperations);
    VM::VM TestVM(Conf);
    ASSERT_TRUE(TestVM.registerModule(*Provider));
    ASSERT_TRUE(TestVM.loadWasm(Wasm));
    ASSERT_TRUE(TestVM.validate());
    auto Res = TestVM.instantiate();
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::MemoryOutOfBounds);
    // The failed module holds no pin, so terminate() deletes the provider.
    Provider->terminate();
    EXPECT_TRUE(Freed);
  }
}

TEST(VMTest, WasiImport) {
  // Test the WASI import module.
  //
  //   1.  The module is there only when WASI is registered.
  //   2.  A module that imports WASI gets its filesystem.

  // The module is there only when WASI is registered.
  {
    Configure ConfWithWasi;
    ConfWithWasi.addHostRegistration(HostRegistration::Wasi);
    VM::VM WasiVM(ConfWithWasi);
    EXPECT_NE(WasiVM.getImportModule(HostRegistration::Wasi), nullptr);

    Configure ConfPlain;
    VM::VM PlainVM(ConfPlain);
    EXPECT_EQ(PlainVM.getImportModule(HostRegistration::Wasi), nullptr);
  }

  // A module that imports WASI gets its filesystem.
  {
    // (module
    //   (import "wasi_snapshot_preview1" "proc_exit" (func (param i32)))
    //   (func (export "f") (result i32) i32.const 7))
    std::array<WasmEdge::Byte, 76> WasiImportWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x02,
        0x60, 0x01, 0x7f, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x02, 0x24, 0x01,
        0x16, 0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73,
        0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77,
        0x31, 0x09, 0x70, 0x72, 0x6f, 0x63, 0x5f, 0x65, 0x78, 0x69, 0x74,
        0x00, 0x00, 0x03, 0x02, 0x01, 0x01, 0x07, 0x05, 0x01, 0x01, 0x66,
        0x00, 0x01, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x41, 0x07, 0x0b};

    // The host functions called by a module importing WASI open its files with
    // the filesystem of the WASI module; a module without WASI has none.
    Configure Conf;
    Conf.addHostRegistration(HostRegistration::Wasi);
    VM::VM TestVM(Conf);
    ASSERT_TRUE(TestVM.loadWasm(WasiImportWasm));
    ASSERT_TRUE(TestVM.validate());
    ASSERT_TRUE(TestVM.instantiate());
    const auto *WasiMod = dynamic_cast<const Host::WasiModule *>(
        TestVM.getImportModule(HostRegistration::Wasi));
    ASSERT_NE(WasiMod, nullptr);
    ASSERT_NE(TestVM.getActiveModule(), nullptr);
    const Host::FileSystem *WasiFS = WasiMod->getEnv();
    EXPECT_EQ(Runtime::CallingFrame(nullptr, TestVM.getActiveModule())
                  .getFileSystem(),
              WasiFS);

    ASSERT_TRUE(TestVM.loadWasm(ConstFuncWasm));
    ASSERT_TRUE(TestVM.validate());
    ASSERT_TRUE(TestVM.instantiate());
    ASSERT_NE(TestVM.getActiveModule(), nullptr);
    EXPECT_EQ(Runtime::CallingFrame(nullptr, TestVM.getActiveModule())
                  .getFileSystem(),
              nullptr);
  }
}

TEST(VMTest, Cleanup) {
  // Test cleanup.
  //
  //   1.  Then reuse.
  //   2.  Restores builtin hosts.

  // Then reuse.
  {
    Configure Conf;
    VM::VM TestVM(Conf);
    ASSERT_TRUE(TestVM.loadWasm(ConstFuncWasm));
    ASSERT_TRUE(TestVM.validate());
    ASSERT_TRUE(TestVM.instantiate());
    auto Res = TestVM.execute("f");
    ASSERT_TRUE(Res);
    ASSERT_EQ(Res->size(), 1U);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 7U);

    TestVM.cleanup();
    auto AfterCleanup = TestVM.execute("f");
    ASSERT_FALSE(AfterCleanup);
    EXPECT_EQ(AfterCleanup.error(), ErrCode::Value::WrongInstanceAddress);

    ASSERT_TRUE(TestVM.loadWasm(ConstFuncWasm));
    ASSERT_TRUE(TestVM.validate());
    ASSERT_TRUE(TestVM.instantiate());
    auto AfterReuse = TestVM.execute("f");
    ASSERT_TRUE(AfterReuse);
    ASSERT_EQ(AfterReuse->size(), 1U);
    EXPECT_EQ((*AfterReuse)[0].first.get<uint32_t>(), 7U);
  }

  // Restores builtin hosts.
  {
    Configure Conf;
    Conf.addHostRegistration(HostRegistration::Wasi);
    VM::VM TestVM(Conf);
    ASSERT_NE(TestVM.getImportModule(HostRegistration::Wasi), nullptr);
    TestVM.cleanup();
    EXPECT_NE(TestVM.getImportModule(HostRegistration::Wasi), nullptr);
    // No module stands in for an uninstalled plugin in the store.
    EXPECT_EQ(TestVM.getStoreManager().findModule("wasi_ephemeral_nn"),
              nullptr);
  }
}

#ifdef WASMEDGE_USE_LLVM
TEST(VMTest, JITMode) {
  // Test the JIT run mode.
  //
  //   1.  A module registered from a buffer is compiled.
  //   2.  A module registered from an AST module is compiled.
  //   3.  A module run from a buffer is compiled.
  //   4.  A module run from an AST module is compiled.

  // A module registered from a buffer is compiled.
  {
    Configure Conf;
    Conf.getRuntimeConfigure().setRunMode(RunMode::JIT);
    VM::VM TestVM(Conf);
    ASSERT_TRUE(TestVM.registerModule("ext", ConstFuncWasm));
    const auto *ModInst = TestVM.getStoreManager().findModule("ext");
    ASSERT_NE(ModInst, nullptr);
    EXPECT_TRUE(ModInst->findFuncExports("f")->isCompiledFunction());
    auto Res = TestVM.execute("ext", "f");
    ASSERT_TRUE(Res);
    ASSERT_EQ(Res->size(), 1U);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 7U);
  }

  // A module registered from an AST module is compiled.
  {
    Configure Conf;
    Conf.getRuntimeConfigure().setRunMode(RunMode::JIT);
    VM::VM TestVM(Conf);
    auto Module = TestVM.getLoader().parseModule(ConstFuncWasm);
    ASSERT_TRUE(Module);
    ASSERT_TRUE(TestVM.registerModule("ext", **Module));
    EXPECT_FALSE((*Module)->getSymbol());
    const auto *ModInst = TestVM.getStoreManager().findModule("ext");
    ASSERT_NE(ModInst, nullptr);
    EXPECT_TRUE(ModInst->findFuncExports("f")->isCompiledFunction());
    auto Res = TestVM.execute("ext", "f");
    ASSERT_TRUE(Res);
    ASSERT_EQ(Res->size(), 1U);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 7U);
  }

  // A module run from a buffer is compiled.
  {
    Configure Conf;
    Conf.getRuntimeConfigure().setRunMode(RunMode::JIT);
    VM::VM TestVM(Conf);
    auto Res = TestVM.runWasmFile(ConstFuncWasm, "f");
    ASSERT_TRUE(Res);
    ASSERT_EQ(Res->size(), 1U);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 7U);
    const auto *ModInst = TestVM.getActiveModule();
    ASSERT_NE(ModInst, nullptr);
    EXPECT_TRUE(ModInst->findFuncExports("f")->isCompiledFunction());
  }

  // A module run from an AST module is compiled.
  {
    Configure Conf;
    Conf.getRuntimeConfigure().setRunMode(RunMode::JIT);
    VM::VM TestVM(Conf);
    auto Module = TestVM.getLoader().parseModule(ConstFuncWasm);
    ASSERT_TRUE(Module);
    auto Res = TestVM.runWasmFile(**Module, "f");
    ASSERT_TRUE(Res);
    EXPECT_FALSE((*Module)->getSymbol());
    ASSERT_EQ(Res->size(), 1U);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 7U);
    const auto *ModInst = TestVM.getActiveModule();
    ASSERT_NE(ModInst, nullptr);
    EXPECT_TRUE(ModInst->findFuncExports("f")->isCompiledFunction());
    Res = TestVM.execute("f");
    ASSERT_TRUE(Res);
    ASSERT_EQ(Res->size(), 1U);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 7U);
  }
}
#endif

TEST(VMTest, MultipleVM) {
  WasmEdge::Configure Conf;
  WasmEdge::VM::VM VM1(Conf);
  WasmEdge::VM::VM VM2(Conf);
  // (module
  //   (func (export "_start")))
  std::array<WasmEdge::Byte, 36> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
      0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x07, 0x0a, 0x01, 0x06, 0x5f, 0x73,
      0x74, 0x61, 0x72, 0x74, 0x00, 0x00, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b};
  ASSERT_TRUE(VM1.loadWasm(Wasm));
  ASSERT_TRUE(VM1.validate());
  ASSERT_TRUE(VM1.instantiate());
  ASSERT_TRUE(VM2.loadWasm(Wasm));
  ASSERT_TRUE(VM2.validate());
  ASSERT_TRUE(VM2.instantiate());
  auto Result1 = VM1.execute("_start");
  auto Result2 = VM2.execute("_start");
  EXPECT_TRUE(Result1);
  EXPECT_TRUE(Result2);
}

TEST(VMTest, SnapshotRoundTrip) {
  // (module
  //   (type (;0;) (func (result i32)))
  //   (type (;1;) (func))
  //   (table (;0;) 1 4 funcref)
  //   (memory (;0;) 1 3)
  //   (global (;0;) (mut i32) i32.const 7)
  //   (export "memory" (memory 0))
  //   (export "table" (table 0))
  //   (export "global" (global 0))
  //   (export "f" (func 2))
  //   (export "g" (func 3))
  //   (elem (;0;) (i32.const 0) func 0)
  //   (elem (;1;) declare func 1)
  //   (func (;0;) (type 0) (result i32)
  //     global.get 0
  //     i32.const 0
  //     i32.load
  //     i32.add
  //   )
  //   (func (;1;) (type 0) (result i32)
  //     i32.const 99
  //   )
  //   (func (;2;) (type 0) (result i32)
  //     i32.const 0
  //     call_indirect (type 0)
  //   )
  //   (func (;3;) (type 1)
  //     i32.const 11
  //     global.set 0
  //     i32.const 0
  //     i32.const 23
  //     i32.store
  //     i32.const 2
  //     memory.grow
  //     drop
  //     i32.const 131072
  //     i32.const 42
  //     i32.store
  //     ref.null func
  //     i32.const 2
  //     table.grow 0
  //     drop
  //     i32.const 0
  //     ref.func 1
  //     table.set 0
  //   )
  // )
  std::array<WasmEdge::Byte, 166> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x60,
      0x00, 0x01, 0x7f, 0x60, 0x00, 0x00, 0x03, 0x05, 0x04, 0x00, 0x00, 0x00,
      0x01, 0x04, 0x05, 0x01, 0x70, 0x01, 0x01, 0x04, 0x05, 0x04, 0x01, 0x01,
      0x01, 0x03, 0x06, 0x06, 0x01, 0x7f, 0x01, 0x41, 0x07, 0x0b, 0x07, 0x23,
      0x05, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00, 0x05, 0x74,
      0x61, 0x62, 0x6c, 0x65, 0x01, 0x00, 0x06, 0x67, 0x6c, 0x6f, 0x62, 0x61,
      0x6c, 0x03, 0x00, 0x01, 0x66, 0x00, 0x02, 0x01, 0x67, 0x00, 0x03, 0x09,
      0x0b, 0x02, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x00, 0x03, 0x00, 0x01, 0x01,
      0x0a, 0x44, 0x04, 0x0a, 0x00, 0x23, 0x00, 0x41, 0x00, 0x28, 0x02, 0x00,
      0x6a, 0x0b, 0x05, 0x00, 0x41, 0xe3, 0x00, 0x0b, 0x07, 0x00, 0x41, 0x00,
      0x11, 0x00, 0x00, 0x0b, 0x29, 0x00, 0x41, 0x0b, 0x24, 0x00, 0x41, 0x00,
      0x41, 0x17, 0x36, 0x02, 0x00, 0x41, 0x02, 0x40, 0x00, 0x1a, 0x41, 0x80,
      0x80, 0x08, 0x41, 0x2a, 0x36, 0x02, 0x00, 0xd0, 0x70, 0x41, 0x02, 0xfc,
      0x0f, 0x00, 0x1a, 0x41, 0x00, 0xd2, 0x01, 0x26, 0x00, 0x0b};
  const auto Dir =
      std::filesystem::temp_directory_path() / "wasmedge-vm-restore";
  std::filesystem::create_directories(Dir);
  struct Cleanup {
    std::filesystem::path Path;
    ~Cleanup() {
      std::error_code EC;
      std::filesystem::remove_all(Path, EC);
    }
  } Guard{Dir};
  for (unsigned Mode = 0; Mode <
#ifdef WASMEDGE_USE_LLVM
                          4
#else
                          1
#endif
       ;
       ++Mode) {
    SCOPED_TRACE(Mode);
    Configure Conf;
    Conf.addHostRegistration(HostRegistration::Wasi);
    if (Mode == 1) {
      Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
    }
    if (Mode == 2) {
      Conf.getRuntimeConfigure().setRunMode(RunMode::JIT);
    }
    if (Mode == 3) {
      Conf.getRuntimeConfigure().setRunMode(RunMode::LazyJIT);
    }
    VM::VM TestVM(Conf);
    std::vector<Byte> Code(Wasm.begin(), Wasm.end());
#ifdef WASMEDGE_USE_LLVM
    if (Mode == 1) {
      auto Module = TestVM.getLoader().parseModule(Code);
      ASSERT_TRUE(Module);
      ASSERT_TRUE(TestVM.getValidator().validate(**Module));
      LLVM::Compiler Compiler(Conf);
      auto CompiledData = Compiler.compile(**Module);
      ASSERT_TRUE(CompiledData);
      LLVM::CodeGen CodeGen(Conf);
      ASSERT_TRUE(
          CodeGen.codegen(Code, std::move(*CompiledData), Dir / "state.wasm"));
      const auto Compiled = Loader::Loader::loadFile(Dir / "state.wasm");
      ASSERT_TRUE(Compiled);
      Code = *Compiled;
    }
#endif
    ASSERT_TRUE(TestVM.registerModule("registered", Code));
    const auto NoActive = Dir / "no-active.core";
    ASSERT_TRUE(TestVM.snapshot(NoActive));
    ASSERT_TRUE(TestVM.restore(NoActive));
    ASSERT_TRUE(TestVM.loadWasm(Code));
    ASSERT_TRUE(TestVM.validate());
    ASSERT_TRUE(TestVM.instantiate());
    if (Mode == 1) {
      ASSERT_TRUE(
          TestVM.getActiveModule()->findFuncExports("f")->isCompiledFunction());
    }
    auto Result = TestVM.execute("f");
    ASSERT_TRUE(Result);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), 7U);
    const auto Path = Dir / "state.core";
    ASSERT_TRUE(TestVM.snapshot(Path));
    const auto Saved = Loader::Loader::loadFile(Path);
    ASSERT_TRUE(Saved);
    for (unsigned Iteration = 0; Iteration < 2; ++Iteration) {
      ASSERT_TRUE(TestVM.execute("g"));
      ASSERT_TRUE(TestVM.execute("registered", "g"));
      ASSERT_TRUE(TestVM.restore(Path));
      for (const bool Registered : {false, true}) {
        Result = Registered ? TestVM.execute("registered", "f")
                            : TestVM.execute("f");
        ASSERT_TRUE(Result);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), 7U);
      }
      const auto Again = Dir / "again.core";
      ASSERT_TRUE(TestVM.snapshot(Again));
      const auto Restored = Loader::Loader::loadFile(Again);
      ASSERT_TRUE(Restored);
      EXPECT_EQ(*Saved, *Restored);
    }
  }
}

} // namespace

GTEST_API_ int main(int argc, char **argv) {
  WasmEdge::Log::setErrorLoggingLevel();
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
