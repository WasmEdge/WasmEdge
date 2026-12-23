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
//   (func (export "f") (result i32) i32.const 7))
const std::array<WasmEdge::Byte, 34> ConstFuncWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
    0x00, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01, 0x66,
    0x00, 0x00, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x41, 0x07, 0x0b};

TEST(VMTest, WorkflowOrder) {
  // Test the workflow order.
  //
  //   1.  Validate before load fails.
  //   2.  Instantiate before validate fails.
  //   3.  Execute without instance fails.
  //   4.  Load validate instantiate execute.
  //   5.  Reinstantiate after register.
  //   6.  Load a parsed module by move.
  //   7.  Empty module pointer keeps the loaded module.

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

  // Load a parsed module by move.
  {
    Configure Conf;
    VM::VM TestVM(Conf);
    auto Mod = TestVM.getLoader().parseModule(ConstFuncWasm);
    ASSERT_TRUE(Mod);
    ASSERT_TRUE(TestVM.loadWasm(std::move(*Mod)));
    ASSERT_TRUE(TestVM.validate());
    ASSERT_TRUE(TestVM.instantiate());
    auto Res = TestVM.execute("f");
    ASSERT_TRUE(Res);
    ASSERT_EQ(Res->size(), 1U);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 7U);
  }

  // Empty module pointer keeps the loaded module.
  {
    Configure Conf;
    VM::VM TestVM(Conf);
    ASSERT_TRUE(TestVM.loadWasm(ConstFuncWasm));
    EXPECT_FALSE(TestVM.loadWasm(std::unique_ptr<AST::Module>()));
    ASSERT_TRUE(TestVM.validate());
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
    // Same as ConstFuncWasm, but the function returns 9.
    auto OtherConstFuncWasm = ConstFuncWasm;
    OtherConstFuncWasm[32] = 0x09;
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

TEST(VMTest, WasiImport) {
  // Test the WASI import module.
  //
  //   1.  The module is there only when WASI is registered.
  //   2.  A module that imports WASI gets its filesystem.
  //   3.  A WASI call uses the memory exported as "memory".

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

  // A WASI call uses the memory exported as "memory".
  {
    // (module
    //   (import "wasi_snapshot_preview1" "args_sizes_get"
    //     (func (param i32 i32) (result i32)))
    //   (memory (export "other") 1)
    //   (memory (export "memory") 1)
    //   (data (memory 0) (i32.const 0) "\ff\ff\ff\ff")
    //   (data (memory 1) (i32.const 0) "\ff\ff\ff\ff")
    //   (func (export "f") (result i32 i32 i32)
    //     (call 0 (i32.const 0) (i32.const 4))
    //     (i32.load 0 (i32.const 0))
    //     (i32.load 1 (i32.const 0))))
    const std::array<WasmEdge::Byte, 146> WasiMemoryExportWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x02, 0x60,
        0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x60, 0x00, 0x03, 0x7f, 0x7f, 0x7f, 0x02,
        0x29, 0x01, 0x16, 0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70,
        0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77,
        0x31, 0x0e, 0x61, 0x72, 0x67, 0x73, 0x5f, 0x73, 0x69, 0x7a, 0x65, 0x73,
        0x5f, 0x67, 0x65, 0x74, 0x00, 0x00, 0x03, 0x02, 0x01, 0x01, 0x05, 0x05,
        0x02, 0x00, 0x01, 0x00, 0x01, 0x07, 0x16, 0x03, 0x05, 0x6f, 0x74, 0x68,
        0x65, 0x72, 0x02, 0x00, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02,
        0x01, 0x01, 0x66, 0x00, 0x01, 0x0a, 0x15, 0x01, 0x13, 0x00, 0x41, 0x00,
        0x41, 0x04, 0x10, 0x00, 0x41, 0x00, 0x28, 0x02, 0x00, 0x41, 0x00, 0x28,
        0x42, 0x01, 0x00, 0x0b, 0x0b, 0x14, 0x02, 0x00, 0x41, 0x00, 0x0b, 0x04,
        0xff, 0xff, 0xff, 0xff, 0x02, 0x01, 0x41, 0x00, 0x0b, 0x04, 0xff, 0xff,
        0xff, 0xff};

    // NoMemoryExportWasm exports that memory as "memorx", so its call fails.
    auto NoMemoryExportWasm = WasiMemoryExportWasm;
    NoMemoryExportWasm[94] = 0x78;
    std::vector<RunMode> Modes{RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
    Modes.push_back(RunMode::JIT);
#endif
    for (const auto Mode : Modes) {
      SCOPED_TRACE(static_cast<uint32_t>(Mode));
      Configure Conf;
      Conf.addHostRegistration(HostRegistration::Wasi);
      Conf.getRuntimeConfigure().setRunMode(Mode);
      VM::VM TestVM(Conf);
      auto Res = TestVM.runWasmFile(WasiMemoryExportWasm, "f");
      ASSERT_TRUE(Res);
      EXPECT_EQ(
          TestVM.getActiveModule()->findFuncExports("f")->isCompiledFunction(),
          Mode == RunMode::JIT);
      ASSERT_EQ(Res->size(), 3U);
      EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 0U);
      EXPECT_EQ((*Res)[1].first.get<uint32_t>(), UINT32_MAX);
      EXPECT_EQ((*Res)[2].first.get<uint32_t>(), 0U);

      Res = TestVM.runWasmFile(NoMemoryExportWasm, "f");
      ASSERT_FALSE(Res);
      EXPECT_EQ(Res.error(), ErrCode::Value::HostFuncError);
    }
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
      auto CompiledData =
          Compiler.compile(**Module, LLVM::Compiler::Consumer::CodeGen);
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

// S2 commit 8, which adds the collection of modules, turns this test on.
TEST(VMTest, DISABLED_FunctionGap) {
  // Test a struct field with a function of a deleted module. The function stays
  // as long as the struct, so a new module does not get its slot.
  // (module
  //   (type $f (;0;) (func (result i32)))
  //   (type $s (;1;) (struct (field funcref)))
  //   (type (;2;) (func (result anyref)))
  //   (type (;3;) (func (param anyref)))
  //   (global $g (mut anyref) (ref.null none))
  //   (func $old (export "f") (type $f) (i32.const 1))
  //   (func (export "make") (result anyref)
  //     (struct.new $s (ref.func $old)))
  //   (func (export "keep") (param anyref) (global.set $g (local.get 0)))
  //   (func (export "call") (result i32)
  //     (call_ref $f (ref.cast (ref $f)
  //       (struct.get $s 0 (ref.cast (ref $s) (global.get $g)))))))
  std::array<WasmEdge::Byte, 110> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x11, 0x04,
      0x60, 0x00, 0x01, 0x7f, 0x5f, 0x01, 0x70, 0x00, 0x60, 0x00, 0x01,
      0x6e, 0x60, 0x01, 0x6e, 0x00, 0x03, 0x05, 0x04, 0x00, 0x02, 0x03,
      0x00, 0x06, 0x06, 0x01, 0x6e, 0x01, 0xd0, 0x71, 0x0b, 0x07, 0x1a,
      0x04, 0x01, 0x66, 0x00, 0x00, 0x04, 0x6d, 0x61, 0x6b, 0x65, 0x00,
      0x01, 0x04, 0x6b, 0x65, 0x65, 0x70, 0x00, 0x02, 0x04, 0x63, 0x61,
      0x6c, 0x6c, 0x00, 0x03, 0x0a, 0x26, 0x04, 0x04, 0x00, 0x41, 0x01,
      0x0b, 0x07, 0x00, 0xd2, 0x00, 0xfb, 0x00, 0x01, 0x0b, 0x06, 0x00,
      0x20, 0x00, 0x24, 0x00, 0x0b, 0x10, 0x00, 0x23, 0x00, 0xfb, 0x16,
      0x01, 0xfb, 0x02, 0x01, 0x00, 0xfb, 0x16, 0x00, 0x14, 0x00, 0x0b};
  Configure Conf;
  VM::VM TestVM(Conf);
  ASSERT_TRUE(TestVM.registerModule("keeper", Wasm));
  ASSERT_TRUE(TestVM.registerModule("old", Wasm));
  const auto Struct = TestVM.execute("old", "make");
  ASSERT_TRUE(Struct);
  ASSERT_TRUE(TestVM.execute("keeper", "keep",
                             std::array<ValVariant, 1>{(*Struct)[0].first},
                             std::array<ValType, 1>{(*Struct)[0].second}));
  ASSERT_TRUE(TestVM.unregisterModule("old"));

  // The constant of $old.
  Wasm[76] = 2;
  ASSERT_TRUE(TestVM.registerModule("new", Wasm));
  const auto Res = TestVM.execute("keeper", "call");
  ASSERT_TRUE(Res);
  EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 1U);
}

// S2 commit 8, which adds the collection of modules, turns this test on.
TEST(VMTest, DISABLED_ExceptionGap) {
  // Test a struct field with an exception of a deleted module. The exception
  // stays as long as the struct, so a new module does not get its slot.
  // (module
  //   (type $s (;0;) (struct (field exnref)))
  //   (type (;1;) (func (param i32)))
  //   (type (;2;) (func (param anyref)))
  //   (type (;3;) (func (result i32)))
  //   (tag $t (export "t") (param i32))
  //   (global $g (mut anyref) (ref.null none))
  //   (func (export "keep") (param anyref) (global.set $g (local.get 0)))
  //   (func (export "call") (result i32)
  //     (block $caught (result i32)
  //       (try_table (catch $t $caught)
  //         (throw_ref (struct.get $s 0 (ref.cast (ref $s) (global.get $g)))))
  //       (unreachable))))
  const std::array<WasmEdge::Byte, 100> Keeper{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x11, 0x04, 0x5f,
      0x01, 0x69, 0x00, 0x60, 0x01, 0x7f, 0x00, 0x60, 0x01, 0x6e, 0x00, 0x60,
      0x00, 0x01, 0x7f, 0x03, 0x03, 0x02, 0x02, 0x03, 0x0d, 0x03, 0x01, 0x00,
      0x01, 0x06, 0x06, 0x01, 0x6e, 0x01, 0xd0, 0x71, 0x0b, 0x07, 0x13, 0x03,
      0x01, 0x74, 0x04, 0x00, 0x04, 0x6b, 0x65, 0x65, 0x70, 0x00, 0x00, 0x04,
      0x63, 0x61, 0x6c, 0x6c, 0x00, 0x01, 0x0a, 0x20, 0x02, 0x06, 0x00, 0x20,
      0x00, 0x24, 0x00, 0x0b, 0x17, 0x00, 0x02, 0x7f, 0x1f, 0x40, 0x01, 0x00,
      0x00, 0x00, 0x23, 0x00, 0xfb, 0x16, 0x00, 0xfb, 0x02, 0x00, 0x00, 0x0a,
      0x0b, 0x00, 0x0b, 0x0b};
  // (module
  //   (type $s (;0;) (struct (field exnref)))
  //   (type (;1;) (func (param i32)))
  //   (type (;2;) (func (result anyref)))
  //   (import "keeper" "t" (tag $t (param i32)))
  //   (func (export "make") (result anyref)
  //     (struct.new $s
  //       (block $caught (result exnref)
  //         (try_table (catch_all_ref $caught) (throw $t (i32.const 1)))
  //         (unreachable)))))
  std::array<WasmEdge::Byte, 75> Thrower{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x03,
      0x5f, 0x01, 0x69, 0x00, 0x60, 0x01, 0x7f, 0x00, 0x60, 0x00, 0x01,
      0x6e, 0x02, 0x0d, 0x01, 0x06, 0x6b, 0x65, 0x65, 0x70, 0x65, 0x72,
      0x01, 0x74, 0x04, 0x00, 0x01, 0x03, 0x02, 0x01, 0x02, 0x07, 0x08,
      0x01, 0x04, 0x6d, 0x61, 0x6b, 0x65, 0x00, 0x00, 0x0a, 0x15, 0x01,
      0x13, 0x00, 0x02, 0x69, 0x1f, 0x40, 0x01, 0x03, 0x00, 0x41, 0x01,
      0x08, 0x00, 0x0b, 0x00, 0x0b, 0xfb, 0x00, 0x00, 0x0b};
  Configure Conf;
  VM::VM TestVM(Conf);
  ASSERT_TRUE(TestVM.registerModule("keeper", Keeper));
  ASSERT_TRUE(TestVM.registerModule("old", Thrower));
  const auto Struct = TestVM.execute("old", "make");
  ASSERT_TRUE(Struct);
  ASSERT_TRUE(TestVM.execute("keeper", "keep",
                             std::array<ValVariant, 1>{(*Struct)[0].first},
                             std::array<ValType, 1>{(*Struct)[0].second}));
  ASSERT_TRUE(TestVM.unregisterModule("old"));

  // The payload of the exception.
  Thrower[65] = 2;
  ASSERT_TRUE(TestVM.registerModule("new", Thrower));
  ASSERT_TRUE(TestVM.execute("new", "make"));
  const auto Res = TestVM.execute("keeper", "call");
  ASSERT_TRUE(Res);
  EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 1U);
}

} // namespace

GTEST_API_ int main(int argc, char **argv) {
  WasmEdge::Log::setErrorLoggingLevel();
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
