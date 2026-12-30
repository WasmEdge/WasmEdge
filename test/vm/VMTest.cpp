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
#include "loader/loader.h"
#include "runtime/callingframe.h"
#include "validator/validator.h"
#ifdef WASMEDGE_USE_LLVM
#include "llvm/codegen.h"
#include "llvm/compiler.h"
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <random>
#include <string>
#include <string_view>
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

TEST(VMTest, TrapCoredump) {
  // Test the coredump of a trap.
  //
  //   1.  Trap in every run mode.
  //   2.  Trap in a compiled function called by the interpreter.
  //   3.  Trap in the interpreter called by a compiled function.
  //   4.  Trap in a compiled function called by a compiled function.
  //   5.  Trap in a compiled function called through a table.
  //   6.  Trap in a start function.
  //   7.  Trap after a failure that a host callback ignored.
  //   8.  Trap two compiled modules below, called through a table.
  //   9.  Uncaught exception thrown in another module.
  //   10. Failure of a host function.
  //   11. Frame taking the place of a returned host function.
  //   12. Tail call of a host function.
  //   13. Trap in an instantiation inside a host function.
  //   14. Trap after an exception left a compiled function.
  //   15. Trap behind a table that is the only import.
  //   16. Uncaught exception after a caught one.
  //   17. Uncaught exception after one that a host callback ignored.
  //   18. Trap in the layout of wasmgdb.
  //   19. Uncaught exception of an unregistered module.

  // (module
  //   (type (;0;) (func (result i32)))
  //   (type (;1;) (func))
  //   (type (;2;) (func (param i32) (result i32)))
  //   (table (;0;) 1 4 funcref)
  //   (memory (;0;) 1 3)
  //   (global (;0;) (mut i32) i32.const 7)
  //   (export "memory" (memory 0))
  //   (export "get" (func 0))
  //   (export "set" (func 1))
  //   (export "div" (func 3))
  //   (export "oob" (func 4))
  //   (func (;0;) (type 0) (result i32)
  //     global.get 0
  //     i32.const 0
  //     i32.load
  //     i32.add
  //   )
  //   (func (;1;) (type 1)
  //     i32.const 1
  //     global.set 0
  //     i32.const 0
  //     i32.const 1
  //     i32.store
  //   )
  //   (func (;2;) (type 2) (param i32) (result i32)
  //     i32.const 11
  //     global.set 0
  //     i32.const 0
  //     i32.const 23
  //     i32.store
  //     i32.const 1
  //     memory.grow
  //     drop
  //     ref.null func
  //     i32.const 2
  //     table.grow 0
  //     drop
  //     i32.const 1
  //     local.get 0
  //     i32.div_u
  //   )
  //   (func (;3;) (type 0) (result i32)
  //     i32.const 0
  //     call 2
  //   )
  //   (func (;4;) (type 0) (result i32)
  //     i32.const 5
  //     global.set 0
  //     i32.const 2147483392
  //     i32.load
  //   )
  // )
  std::array<WasmEdge::Byte, 171> StateWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x03, 0x60,
      0x00, 0x01, 0x7f, 0x60, 0x00, 0x00, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x03,
      0x06, 0x05, 0x00, 0x01, 0x02, 0x00, 0x00, 0x04, 0x05, 0x01, 0x70, 0x01,
      0x01, 0x04, 0x05, 0x04, 0x01, 0x01, 0x01, 0x03, 0x06, 0x06, 0x01, 0x7f,
      0x01, 0x41, 0x07, 0x0b, 0x07, 0x22, 0x05, 0x06, 0x6d, 0x65, 0x6d, 0x6f,
      0x72, 0x79, 0x02, 0x00, 0x03, 0x67, 0x65, 0x74, 0x00, 0x00, 0x03, 0x73,
      0x65, 0x74, 0x00, 0x01, 0x03, 0x64, 0x69, 0x76, 0x00, 0x03, 0x03, 0x6f,
      0x6f, 0x62, 0x00, 0x04, 0x0a, 0x51, 0x05, 0x0a, 0x00, 0x23, 0x00, 0x41,
      0x00, 0x28, 0x02, 0x00, 0x6a, 0x0b, 0x0d, 0x00, 0x41, 0x01, 0x24, 0x00,
      0x41, 0x00, 0x41, 0x01, 0x36, 0x02, 0x00, 0x0b, 0x1f, 0x00, 0x41, 0x0b,
      0x24, 0x00, 0x41, 0x00, 0x41, 0x17, 0x36, 0x02, 0x00, 0x41, 0x01, 0x40,
      0x00, 0x1a, 0xd0, 0x70, 0x41, 0x02, 0xfc, 0x0f, 0x00, 0x1a, 0x41, 0x01,
      0x20, 0x00, 0x6e, 0x0b, 0x06, 0x00, 0x41, 0x00, 0x10, 0x02, 0x0b, 0x0f,
      0x00, 0x41, 0x05, 0x24, 0x00, 0x41, 0x80, 0xfe, 0xff, 0xff, 0x07, 0x28,
      0x02, 0x00, 0x0b};
#ifdef WASMEDGE_USE_LLVM
  // (module
  //   (type (;0;) (func))
  //   (table (;0;) 1 funcref)
  //   (memory (;0;) 1)
  //   (export "table" (table 0))
  //   (export "trap" (func 1))
  //   (elem (;0;) (i32.const 0) func 1)
  //   (func (;0;) (type 0))
  //   (func (;1;) (type 0)
  //     i32.const 0
  //     i32.const 9
  //     i32.store
  //     unreachable
  //   )
  // )
  std::array<WasmEdge::Byte, 74> LibWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
      0x60, 0x00, 0x00, 0x03, 0x03, 0x02, 0x00, 0x00, 0x04, 0x04, 0x01,
      0x70, 0x00, 0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0x10, 0x02,
      0x05, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x01, 0x00, 0x04, 0x74, 0x72,
      0x61, 0x70, 0x00, 0x01, 0x09, 0x07, 0x01, 0x00, 0x41, 0x00, 0x0b,
      0x01, 0x01, 0x0a, 0x0f, 0x02, 0x02, 0x00, 0x0b, 0x0a, 0x00, 0x41,
      0x00, 0x41, 0x09, 0x36, 0x02, 0x00, 0x00, 0x0b};
  // (module
  //   (type (;0;) (func))
  //   (type (;1;) (func (result i32)))
  //   (import "lib" "trap" (func (;0;) (type 0)))
  //   (import "lib" "table" (table (;0;) 1 funcref))
  //   (memory (;0;) 1)
  //   (export "direct" (func 1))
  //   (export "indirect" (func 2))
  //   (func (;1;) (type 1) (result i32)
  //     i32.const 0
  //     i32.const 3
  //     i32.store
  //     call 0
  //     i32.const 1
  //   )
  //   (func (;2;) (type 1) (result i32)
  //     i32.const 0
  //     call_indirect (type 0)
  //     i32.const 1
  //   )
  // )
  std::array<WasmEdge::Byte, 106> CallerWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x60,
      0x00, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x02, 0x1a, 0x02, 0x03, 0x6c, 0x69,
      0x62, 0x04, 0x74, 0x72, 0x61, 0x70, 0x00, 0x00, 0x03, 0x6c, 0x69, 0x62,
      0x05, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x01, 0x70, 0x00, 0x01, 0x03, 0x03,
      0x02, 0x01, 0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0x15, 0x02, 0x06,
      0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x00, 0x01, 0x08, 0x69, 0x6e, 0x64,
      0x69, 0x72, 0x65, 0x63, 0x74, 0x00, 0x02, 0x0a, 0x19, 0x02, 0x0d, 0x00,
      0x41, 0x00, 0x41, 0x03, 0x36, 0x02, 0x00, 0x10, 0x00, 0x41, 0x01, 0x0b,
      0x09, 0x00, 0x41, 0x00, 0x11, 0x00, 0x00, 0x41, 0x01, 0x0b};
#endif
  // (module
  //   (type (;0;) (func))
  //   (memory (;0;) 1)
  //   (start 1)
  //   (func (;0;) (type 0))
  //   (func (;1;) (type 0)
  //     unreachable
  //   )
  // )
  std::array<WasmEdge::Byte, 37> StartWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
      0x01, 0x60, 0x00, 0x00, 0x03, 0x03, 0x02, 0x00, 0x00, 0x05,
      0x03, 0x01, 0x00, 0x01, 0x08, 0x01, 0x01, 0x0a, 0x08, 0x02,
      0x02, 0x00, 0x0b, 0x03, 0x00, 0x00, 0x0b};
  // (module
  //   (type (;0;) (func (result i32)))
  //   (type (;1;) (func))
  //   (import "wasi_snapshot_preview1" "sched_yield" (func (;0;) (type 0)))
  //   (memory (;0;) 1)
  //   (export "run" (func 1))
  //   (func (;1;) (type 1)
  //     call 0
  //     drop
  //     unreachable
  //   )
  // )
  std::array<WasmEdge::Byte, 86> YieldWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02,
      0x60, 0x00, 0x01, 0x7f, 0x60, 0x00, 0x00, 0x02, 0x26, 0x01, 0x16,
      0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68,
      0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31,
      0x0b, 0x73, 0x63, 0x68, 0x65, 0x64, 0x5f, 0x79, 0x69, 0x65, 0x6c,
      0x64, 0x00, 0x00, 0x03, 0x02, 0x01, 0x01, 0x05, 0x03, 0x01, 0x00,
      0x01, 0x07, 0x07, 0x01, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x01, 0x0a,
      0x08, 0x01, 0x06, 0x00, 0x10, 0x00, 0x1a, 0x00, 0x0b};
  // (module
  //   (type (;0;) (func (param i32)))
  //   (type (;1;) (func))
  //   (import "wasi_snapshot_preview1" "proc_exit" (func (;0;) (type 0)))
  //   (memory (;0;) 1)
  //   (export "exit" (func 1))
  //   (func (;1;) (type 1)
  //     i32.const 0
  //     call 0
  //   )
  // )
  std::array<WasmEdge::Byte, 85> ExitWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02,
      0x60, 0x01, 0x7f, 0x00, 0x60, 0x00, 0x00, 0x02, 0x24, 0x01, 0x16,
      0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68,
      0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31,
      0x09, 0x70, 0x72, 0x6f, 0x63, 0x5f, 0x65, 0x78, 0x69, 0x74, 0x00,
      0x00, 0x03, 0x02, 0x01, 0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07,
      0x08, 0x01, 0x04, 0x65, 0x78, 0x69, 0x74, 0x00, 0x01, 0x0a, 0x08,
      0x01, 0x06, 0x00, 0x41, 0x00, 0x10, 0x00, 0x0b};
#ifdef WASMEDGE_USE_LLVM
  // (module
  //   (type (;0;) (func))
  //   (type (;1;) (func (result i32)))
  //   (import "lib" "table" (table (;0;) 1 funcref))
  //   (memory (;0;) 1)
  //   (export "call" (func 0))
  //   (func (;0;) (type 1) (result i32)
  //     i32.const 0
  //     call_indirect (type 0)
  //     i32.const 1
  //   )
  // )
  std::array<WasmEdge::Byte, 67> MidWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x60,
      0x00, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x02, 0x0f, 0x01, 0x03, 0x6c, 0x69,
      0x62, 0x05, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x01, 0x70, 0x00, 0x01, 0x03,
      0x02, 0x01, 0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0x08, 0x01, 0x04,
      0x63, 0x61, 0x6c, 0x6c, 0x00, 0x00, 0x0a, 0x0b, 0x01, 0x09, 0x00, 0x41,
      0x00, 0x11, 0x00, 0x00, 0x41, 0x01, 0x0b};
  // (module
  //   (type (;0;) (func (result i32)))
  //   (import "mid" "call" (func (;0;) (type 0)))
  //   (memory (;0;) 1)
  //   (export "run" (func 1))
  //   (func (;1;) (type 0) (result i32)
  //     call 0
  //     i32.const 1
  //     i32.add
  //   )
  // )
  std::array<WasmEdge::Byte, 58> TopWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
      0x00, 0x01, 0x7f, 0x02, 0x0c, 0x01, 0x03, 0x6d, 0x69, 0x64, 0x04, 0x63,
      0x61, 0x6c, 0x6c, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x05, 0x03, 0x01,
      0x00, 0x01, 0x07, 0x07, 0x01, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x01, 0x0a,
      0x09, 0x01, 0x07, 0x00, 0x10, 0x00, 0x41, 0x01, 0x6a, 0x0b};
#endif
  // (module
  //   (type (;0;) (func))
  //   (type (;1;) (func (result i32)))
  //   (import "lib" "throw" (func (;0;) (type 0)))
  //   (memory (;0;) 1)
  //   (export "run" (func 1))
  //   (func (;1;) (type 1) (result i32)
  //     call 0
  //     i32.const 1
  //   )
  // )
  std::array<WasmEdge::Byte, 61> CatcherWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02,
      0x60, 0x00, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x02, 0x0d, 0x01, 0x03,
      0x6c, 0x69, 0x62, 0x05, 0x74, 0x68, 0x72, 0x6f, 0x77, 0x00, 0x00,
      0x03, 0x02, 0x01, 0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0x07,
      0x01, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x01, 0x0a, 0x08, 0x01, 0x06,
      0x00, 0x10, 0x00, 0x41, 0x01, 0x0b};
  // (module
  //   (type (;0;) (func))
  //   (memory (;0;) 1)
  //   (tag (;0;) (type 0))
  //   (export "throw" (func 0))
  //   (func (;0;) (type 0)
  //     throw 0
  //   )
  // )
  std::array<WasmEdge::Byte, 47> ThrowerWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
      0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x05, 0x03, 0x01, 0x00, 0x01, 0x0d,
      0x03, 0x01, 0x00, 0x00, 0x07, 0x09, 0x01, 0x05, 0x74, 0x68, 0x72, 0x6f,
      0x77, 0x00, 0x00, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x08, 0x00, 0x0b};
  // (module
  //   (type (;0;) (func))
  //   (import "host" "fail" (func (;0;) (type 0)))
  //   (memory (;0;) 1)
  //   (export "run" (func 1))
  //   (func (;1;) (type 0)
  //     call 0
  //   )
  // )
  std::array<WasmEdge::Byte, 55> HostWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
      0x60, 0x00, 0x00, 0x02, 0x0d, 0x01, 0x04, 0x68, 0x6f, 0x73, 0x74,
      0x04, 0x66, 0x61, 0x69, 0x6c, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00,
      0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0x07, 0x01, 0x03, 0x72, 0x75,
      0x6e, 0x00, 0x01, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x10, 0x00, 0x0b};
  // (module
  //   (type (;0;) (func))
  //   (import "host" "fail" (func (;0;) (type 0)))
  //   (import "host" "pass" (func (;1;) (type 0)))
  //   (import "host" "spawn" (func (;2;) (type 0)))
  //   (memory (;0;) 1)
  //   (export "tail" (func 5))
  //   (export "reuse" (func 6))
  //   (export "nest" (func 7))
  //   (func (;3;) (type 0)
  //     unreachable
  //   )
  //   (func (;4;) (type 0)
  //     return_call 0
  //   )
  //   (func (;5;) (type 0)
  //     call 4
  //   )
  //   (func (;6;) (type 0)
  //     call 1
  //     call 3
  //   )
  //   (func (;7;) (type 0)
  //     call 2
  //   )
  // )
  std::array<WasmEdge::Byte, 121> FramesWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
      0x60, 0x00, 0x00, 0x02, 0x26, 0x03, 0x04, 0x68, 0x6f, 0x73, 0x74,
      0x04, 0x66, 0x61, 0x69, 0x6c, 0x00, 0x00, 0x04, 0x68, 0x6f, 0x73,
      0x74, 0x04, 0x70, 0x61, 0x73, 0x73, 0x00, 0x00, 0x04, 0x68, 0x6f,
      0x73, 0x74, 0x05, 0x73, 0x70, 0x61, 0x77, 0x6e, 0x00, 0x00, 0x03,
      0x06, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05, 0x03, 0x01, 0x00,
      0x01, 0x07, 0x17, 0x03, 0x04, 0x74, 0x61, 0x69, 0x6c, 0x00, 0x05,
      0x05, 0x72, 0x65, 0x75, 0x73, 0x65, 0x00, 0x06, 0x04, 0x6e, 0x65,
      0x73, 0x74, 0x00, 0x07, 0x0a, 0x1b, 0x05, 0x03, 0x00, 0x00, 0x0b,
      0x04, 0x00, 0x12, 0x00, 0x0b, 0x04, 0x00, 0x10, 0x04, 0x0b, 0x06,
      0x00, 0x10, 0x01, 0x10, 0x03, 0x0b, 0x04, 0x00, 0x10, 0x02, 0x0b};
#ifdef WASMEDGE_USE_LLVM
  // (module
  //   (type (;0;) (func (result i32)))
  //   (type (;1;) (func))
  //   (import "mid" "run" (func (;0;) (type 0)))
  //   (memory (;0;) 1)
  //   (export "run" (func 2))
  //   (func (;1;) (type 1)
  //     unreachable
  //   )
  //   (func (;2;) (type 1)
  //     block ;; label = @1
  //       try_table (catch_all 0 (;@1;)) ;; label = @2
  //         call 0
  //         drop
  //       end
  //     end
  //     call 1
  //   )
  // )
  std::array<WasmEdge::Byte, 74> UnwindWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02,
      0x60, 0x00, 0x01, 0x7f, 0x60, 0x00, 0x00, 0x02, 0x0b, 0x01, 0x03,
      0x6d, 0x69, 0x64, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x00, 0x03, 0x03,
      0x02, 0x01, 0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0x07, 0x01,
      0x03, 0x72, 0x75, 0x6e, 0x00, 0x02, 0x0a, 0x16, 0x02, 0x03, 0x00,
      0x00, 0x0b, 0x10, 0x00, 0x02, 0x40, 0x1f, 0x40, 0x01, 0x02, 0x00,
      0x10, 0x00, 0x1a, 0x0b, 0x0b, 0x10, 0x01, 0x0b};
#endif
  // (module
  //   (type (;0;) (func))
  //   (import "lib" "throw" (func (;0;) (type 0)))
  //   (memory (;0;) 1)
  //   (tag (;0;) (type 0))
  //   (export "run" (func 1))
  //   (func (;1;) (type 0)
  //     block ;; label = @1
  //       try_table (catch_all 0 (;@1;)) ;; label = @2
  //         call 0
  //       end
  //     end
  //     throw 0
  //   )
  // )
  std::array<WasmEdge::Byte, 71> RethrowWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
      0x00, 0x00, 0x02, 0x0d, 0x01, 0x03, 0x6c, 0x69, 0x62, 0x05, 0x74, 0x68,
      0x72, 0x6f, 0x77, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x05, 0x03, 0x01,
      0x00, 0x01, 0x0d, 0x03, 0x01, 0x00, 0x00, 0x07, 0x07, 0x01, 0x03, 0x72,
      0x75, 0x6e, 0x00, 0x01, 0x0a, 0x11, 0x01, 0x0f, 0x00, 0x02, 0x40, 0x1f,
      0x40, 0x01, 0x02, 0x00, 0x10, 0x00, 0x0b, 0x0b, 0x08, 0x00, 0x0b};
  // (module
  //   (type (;0;) (func))
  //   (import "host" "pass" (func (;0;) (type 0)))
  //   (memory (;0;) 1)
  //   (tag (;0;) (type 0))
  //   (export "run" (func 1))
  //   (func (;1;) (type 0)
  //     call 0
  //     throw 0
  //   )
  // )
  std::array<WasmEdge::Byte, 62> PassWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
      0x60, 0x00, 0x00, 0x02, 0x0d, 0x01, 0x04, 0x68, 0x6f, 0x73, 0x74,
      0x04, 0x70, 0x61, 0x73, 0x73, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00,
      0x05, 0x03, 0x01, 0x00, 0x01, 0x0d, 0x03, 0x01, 0x00, 0x00, 0x07,
      0x07, 0x01, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x01, 0x0a, 0x08, 0x01,
      0x06, 0x00, 0x10, 0x00, 0x08, 0x00, 0x0b};
  class Pass : public Runtime::HostFunction<Pass> {
  public:
    Expect<void> body(const Runtime::CallingFrame &) { return {}; }
  };
  class Spawn : public Runtime::HostFunction<Spawn> {
  public:
    Spawn(VM::VM *&V, const AST::Module *&M) : TestVM(V), Mod(M) {}
    Expect<void> body(const Runtime::CallingFrame &) {
      EXPECTED_TRY(TestVM->getExecutor().registerModule(
          TestVM->getStoreManager(), *Mod, "spawned"));
      return {};
    }

  private:
    VM::VM *&TestVM;
    const AST::Module *&Mod;
  };
  class Fail : public Runtime::HostFunction<Fail> {
  public:
    Expect<void> body(const Runtime::CallingFrame &) {
      return Unexpect(ErrCode::Value::HostFuncError);
    }
  };
  // The directory is of this run only, for the runs at the same time.
  const auto Dir =
      std::filesystem::temp_directory_path() /
      ("wasmedge-vm-trap-coredump-" + std::to_string(std::random_device()()));
  std::error_code Error;
  std::filesystem::remove_all(Dir, Error);
  std::filesystem::create_directories(Dir);
  struct Cleanup {
    std::filesystem::path Path;
    ~Cleanup() {
      std::error_code EC;
      std::filesystem::remove_all(Path, EC);
    }
  } Guard{Dir};

  // Runs a trapping action in a directory of its own, where the coredump is
  // written, and returns the path of the only coredump.
  auto Trap = [&Dir](auto &&Action, const std::string &Name,
                     std::filesystem::path &Dump) {
    const auto WorkDir = Dir / Name;
    ASSERT_TRUE(std::filesystem::create_directories(WorkDir));
    const auto Origin = std::filesystem::current_path();
    std::filesystem::current_path(WorkDir);
    const bool IsFailed = !Action();
    std::filesystem::current_path(Origin);
    ASSERT_TRUE(IsFailed);
    std::vector<std::filesystem::path> Dumps;
    for (const auto &Entry : std::filesystem::directory_iterator(WorkDir)) {
      Dumps.push_back(Entry.path());
    }
    ASSERT_EQ(Dumps.size(), 1U);
    Dump = Dumps[0];
  };

  // Expects the number of the memories and the frames of a coredump, each
  // frame as the instance index and the function index.
  using Frames = std::vector<std::pair<uint32_t, uint32_t>>;
  auto ExpectCoredump = [](VM::VM &TestVM, const std::filesystem::path &Dump,
                           size_t Memories, const Frames &Expected) {
    auto Module = TestVM.getLoader().parseModule(Dump);
    ASSERT_TRUE(Module);
    EXPECT_EQ((*Module)->getMemorySection().getContent().size(), Memories);

    Span<const Byte> Content;
    for (const auto &Section : (*Module)->getCustomSections()) {
      if (Section.getName() == "corestack") {
        Content = Section.getContent();
      }
    }
    size_t Pos = 0;
    bool IsTruncated = false;
    auto Read = [&Content, &Pos, &IsTruncated]() {
      uint32_t Value = 0;
      for (uint32_t Shift = 0; Pos < Content.size(); Shift += 7) {
        const Byte B = Content[Pos++];
        Value |= static_cast<uint32_t>(B & 0x7FU) << Shift;
        if ((B & 0x80U) == 0) {
          return Value;
        }
      }
      IsTruncated = true;
      return Value;
    };
    // The thread is named "main".
    ASSERT_GE(Content.size(), 6U);
    Pos = 6;
    Frames Found;
    for (uint32_t Count = Read(); Count > 0; --Count) {
      EXPECT_EQ(Read(), 0U);
      const auto Instance = Read();
      Found.emplace_back(Instance, Read());
      // The code offset is not compared. The functions have no local, and
      // their operand stacks are empty at the trap.
      Read();
      EXPECT_EQ(Read(), 0U);
      EXPECT_EQ(Read(), 0U);
    }
    EXPECT_FALSE(IsTruncated);
    EXPECT_EQ(Pos, Content.size());
    EXPECT_EQ(Found, Expected);
  };

#ifdef WASMEDGE_USE_LLVM
  auto Compile = [&Dir](Span<const Byte> Wasm, const std::string &Name,
                        std::vector<Byte> &Code) {
    Configure Conf;
    Loader::Loader Loader(Conf);
    Validator::Validator Validator(Conf);
    auto Module = Loader.parseModule(Wasm);
    ASSERT_TRUE(Module);
    ASSERT_TRUE(Validator.validate(**Module));
    LLVM::Compiler Compiler(Conf);
    auto CompiledData =
        Compiler.compile(**Module, LLVM::Compiler::Consumer::CodeGen);
    ASSERT_TRUE(CompiledData);
    LLVM::CodeGen CodeGen(Conf);
    ASSERT_TRUE(CodeGen.codegen(Wasm, std::move(*CompiledData), Dir / Name));
    const auto Compiled = Loader::Loader::loadFile(Dir / Name);
    ASSERT_TRUE(Compiled);
    Code = *Compiled;
  };
#endif

  // Trap in every run mode.
  {
    std::array<std::vector<Byte>, 2> Reference;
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
      Conf.getRuntimeConfigure().setEnableCoredump(true);
      std::vector<Byte> Code(StateWasm.begin(), StateWasm.end());
#ifdef WASMEDGE_USE_LLVM
      if (Mode == 1) {
        Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
        ASSERT_NO_FATAL_FAILURE(Compile(StateWasm, "state.wasm", Code));
      }
      if (Mode == 2) {
        Conf.getRuntimeConfigure().setRunMode(RunMode::JIT);
      }
      if (Mode == 3) {
        Conf.getRuntimeConfigure().setRunMode(RunMode::LazyJIT);
      }
#endif
      for (unsigned Case = 0; Case < 2; ++Case) {
        SCOPED_TRACE(Case);
        const std::string_view Func = Case == 0 ? "div" : "oob";
        VM::VM TestVM(Conf);
        // The modules off the stack of the trap are dumped as well.
        ASSERT_TRUE(TestVM.registerModule("spare", Code));
        ASSERT_TRUE(TestVM.loadWasm(Code));
        ASSERT_TRUE(TestVM.validate());
        ASSERT_TRUE(TestVM.instantiate());
        const auto Name = std::to_string(Mode) + "-" + std::to_string(Case);
        std::filesystem::path Dump;
        ASSERT_NO_FATAL_FAILURE(Trap(
            [&]() { return TestVM.execute(Func).has_value(); }, Name, Dump));
        // The lazy JIT compiles the function when it is executed.
        const bool IsCompiled = TestVM.getActiveModule()
                                    ->findFuncExports(Func)
                                    ->isCompiledFunction();
        EXPECT_EQ(IsCompiled, Mode != 0);
        const auto Dumped = Loader::Loader::loadFile(Dump);
        ASSERT_TRUE(Dumped);

        // The state is the one of every other run mode.
        const auto Path = Dir / (Name + ".core");
        ASSERT_TRUE(TestVM.snapshot(Path));
        const auto Snapshot = Loader::Loader::loadFile(Path);
        ASSERT_TRUE(Snapshot);
        if (Mode == 0) {
          Reference[Case] = *Snapshot;
        }
        EXPECT_EQ(*Snapshot, Reference[Case]);

        // The coredump restores the state of the trap.
        ASSERT_TRUE(TestVM.execute("set"));
        auto Result = TestVM.execute("get");
        ASSERT_TRUE(Result);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), 2U);
        ASSERT_TRUE(TestVM.restore(Dump));
        Result = TestVM.execute("get");
        ASSERT_TRUE(Result);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), Case == 0 ? 34U : 5U);
      }
    }
  }

#ifdef WASMEDGE_USE_LLVM
  std::vector<Byte> CompiledLib;
  std::vector<Byte> CompiledCaller;
  ASSERT_NO_FATAL_FAILURE(Compile(LibWasm, "lib.wasm", CompiledLib));
  ASSERT_NO_FATAL_FAILURE(Compile(CallerWasm, "caller.wasm", CompiledCaller));

  // Traps in the library, and expects the memories of both modules and the
  // given frames.
  auto Run = [&](bool IsLibCompiled, bool IsCallerCompiled,
                 std::string_view Func, const std::string &Name,
                 const Frames &Expected) {
    Configure Conf;
    Conf.getRuntimeConfigure().setEnableCoredump(true);
    Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
    VM::VM TestVM(Conf);
    ASSERT_TRUE(TestVM.registerModule("lib", IsLibCompiled
                                                 ? Span<const Byte>(CompiledLib)
                                                 : Span<const Byte>(LibWasm)));
    ASSERT_TRUE(TestVM.loadWasm(IsCallerCompiled
                                    ? Span<const Byte>(CompiledCaller)
                                    : Span<const Byte>(CallerWasm)));
    ASSERT_TRUE(TestVM.validate());
    ASSERT_TRUE(TestVM.instantiate());
    EXPECT_EQ(TestVM.getStoreManager()
                  .findModule("lib")
                  ->findFuncExports("trap")
                  ->isCompiledFunction(),
              IsLibCompiled);
    EXPECT_EQ(
        TestVM.getActiveModule()->findFuncExports(Func)->isCompiledFunction(),
        IsCallerCompiled);
    std::filesystem::path Dump;
    ASSERT_NO_FATAL_FAILURE(
        Trap([&]() { return TestVM.execute(Func).has_value(); }, Name, Dump));
    ASSERT_NO_FATAL_FAILURE(ExpectCoredump(TestVM, Dump, 2U, Expected));
  };

  // Trap in a compiled function called by the interpreter.
  ASSERT_NO_FATAL_FAILURE(
      Run(true, false, "direct", "mixed-2", {{1, 1}, {0, 1}}));

  // Trap in the interpreter called by a compiled function.
  ASSERT_NO_FATAL_FAILURE(
      Run(false, true, "direct", "mixed-3", {{1, 1}, {0, 1}}));

  // Trap in a compiled function called by a compiled function.
  ASSERT_NO_FATAL_FAILURE(
      Run(true, true, "direct", "mixed-4", {{1, 1}, {0, 1}}));

  // Trap in a compiled function called through a table. A compiled function
  // calls through it without a frame, so only the caller is reported.
  ASSERT_NO_FATAL_FAILURE(Run(true, true, "indirect", "mixed-5", {{0, 2}}));
#endif

  // Trap in a start function.
  for (unsigned Mode = 0; Mode <
#ifdef WASMEDGE_USE_LLVM
                          2
#else
                          1
#endif
       ;
       ++Mode) {
    SCOPED_TRACE(Mode);
    Configure Conf;
    Conf.getRuntimeConfigure().setEnableCoredump(true);
    std::vector<Byte> Code(StartWasm.begin(), StartWasm.end());
#ifdef WASMEDGE_USE_LLVM
    if (Mode == 1) {
      Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
      ASSERT_NO_FATAL_FAILURE(Compile(StartWasm, "start.wasm", Code));
    }
#endif
    VM::VM TestVM(Conf);
    ASSERT_TRUE(TestVM.loadWasm(Code));
    ASSERT_TRUE(TestVM.validate());
    std::filesystem::path Dump;
    ASSERT_NO_FATAL_FAILURE(
        Trap([&]() { return TestVM.instantiate().has_value(); },
             "start-" + std::to_string(Mode), Dump));
    ASSERT_NO_FATAL_FAILURE(ExpectCoredump(TestVM, Dump, 1U, {{0, 1}}));
  }

  // Trap after a failure that a host callback ignored. The module of that
  // failure is not on the stack of the trap.
  {
    Configure Conf;
    Conf.addHostRegistration(HostRegistration::Wasi);
    Conf.getRuntimeConfigure().setEnableCoredump(true);
    VM::VM TestVM(Conf);
    // Without the list of the VM, the modules come from the stack.
    TestVM.getExecutor().registerCoredumpModulesCallback(nullptr);
    ASSERT_TRUE(TestVM.registerModule("other", ExitWasm));
    ASSERT_TRUE(TestVM.loadWasm(YieldWasm));
    ASSERT_TRUE(TestVM.validate());
    ASSERT_TRUE(TestVM.instantiate());
    const auto *Exit =
        TestVM.getStoreManager().findModule("other")->findFuncExports("exit");
    ASSERT_NE(Exit, nullptr);
    bool IsExited = false;
    ASSERT_TRUE(
        TestVM.getExecutor().registerPostHostFunction(nullptr, [&](void *) {
          if (!IsExited) {
            IsExited = true;
            EXPECT_FALSE(TestVM.getExecutor().invoke(Exit, {}, {}));
          }
        }));
    std::filesystem::path Dump;
    ASSERT_NO_FATAL_FAILURE(Trap(
        [&]() { return TestVM.execute("run").has_value(); }, "callback", Dump));
    EXPECT_TRUE(IsExited);
    ASSERT_NO_FATAL_FAILURE(ExpectCoredump(TestVM, Dump, 1U, {{0, 1}}));
  }

#ifdef WASMEDGE_USE_LLVM
  // Trap two compiled modules below, called through a table.
  {
    std::vector<Byte> CompiledMid;
    std::vector<Byte> CompiledTop;
    ASSERT_NO_FATAL_FAILURE(Compile(MidWasm, "mid.wasm", CompiledMid));
    ASSERT_NO_FATAL_FAILURE(Compile(TopWasm, "top.wasm", CompiledTop));
    Configure Conf;
    Conf.getRuntimeConfigure().setEnableCoredump(true);
    Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
    VM::VM TestVM(Conf);
    ASSERT_TRUE(TestVM.registerModule("lib", CompiledLib));
    ASSERT_TRUE(TestVM.registerModule("mid", CompiledMid));
    ASSERT_TRUE(TestVM.loadWasm(CompiledTop));
    ASSERT_TRUE(TestVM.validate());
    ASSERT_TRUE(TestVM.instantiate());
    std::filesystem::path Dump;
    ASSERT_NO_FATAL_FAILURE(Trap(
        [&]() { return TestVM.execute("run").has_value(); }, "nested", Dump));
    ASSERT_NO_FATAL_FAILURE(ExpectCoredump(TestVM, Dump, 3U, {{2, 0}, {0, 1}}));
  }
#endif

  // Uncaught exception thrown in another module. The frames are unwound
  // before the exception is known to be uncaught, so none is reported.
  for (unsigned Mode = 0; Mode <
#ifdef WASMEDGE_USE_LLVM
                          2
#else
                          1
#endif
       ;
       ++Mode) {
    SCOPED_TRACE(Mode);
    Configure Conf;
    Conf.getRuntimeConfigure().setEnableCoredump(true);
    std::vector<Byte> Thrower(ThrowerWasm.begin(), ThrowerWasm.end());
    std::vector<Byte> Catcher(CatcherWasm.begin(), CatcherWasm.end());
#ifdef WASMEDGE_USE_LLVM
    if (Mode == 1) {
      Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
      ASSERT_NO_FATAL_FAILURE(Compile(ThrowerWasm, "thrower.wasm", Thrower));
      ASSERT_NO_FATAL_FAILURE(Compile(CatcherWasm, "catcher.wasm", Catcher));
    }
#endif
    VM::VM TestVM(Conf);
    // Without the list of the VM, the modules come from the stack.
    TestVM.getExecutor().registerCoredumpModulesCallback(nullptr);
    ASSERT_TRUE(TestVM.registerModule("lib", Thrower));
    ASSERT_TRUE(TestVM.loadWasm(Catcher));
    ASSERT_TRUE(TestVM.validate());
    ASSERT_TRUE(TestVM.instantiate());
    std::filesystem::path Dump;
    ASSERT_NO_FATAL_FAILURE(
        Trap([&]() { return TestVM.execute("run").has_value(); },
             "exception-" + std::to_string(Mode), Dump));
    ASSERT_NO_FATAL_FAILURE(ExpectCoredump(TestVM, Dump, 2U, {}));
  }

  // Failure of a host function.
  for (unsigned Mode = 0; Mode <
#ifdef WASMEDGE_USE_LLVM
                          2
#else
                          1
#endif
       ;
       ++Mode) {
    SCOPED_TRACE(Mode);
    Configure Conf;
    Conf.getRuntimeConfigure().setEnableCoredump(true);
    std::vector<Byte> Code(HostWasm.begin(), HostWasm.end());
#ifdef WASMEDGE_USE_LLVM
    if (Mode == 1) {
      Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
      ASSERT_NO_FATAL_FAILURE(Compile(HostWasm, "host.wasm", Code));
    }
#endif
    Runtime::Instance::ModuleInstance HostMod("host");
    HostMod.addHostFunc("fail", std::make_unique<Fail>());
    VM::VM TestVM(Conf);
    ASSERT_TRUE(TestVM.registerModule(HostMod));
    ASSERT_TRUE(TestVM.loadWasm(Code));
    ASSERT_TRUE(TestVM.validate());
    ASSERT_TRUE(TestVM.instantiate());
    std::filesystem::path Dump;
    ASSERT_NO_FATAL_FAILURE(Trap(
        [&]() {
          const auto Res = TestVM.execute("run");
          EXPECT_FALSE(Res);
          if (!Res) {
            EXPECT_EQ(Res.error(), ErrCode::Value::HostFuncError);
          }
          return Res.has_value();
        },
        "host-" + std::to_string(Mode), Dump));
    ASSERT_NO_FATAL_FAILURE(ExpectCoredump(TestVM, Dump, 1U, {{1, 0}, {0, 1}}));
    // The VM does not own the host module, so the coredump does not restore.
    const auto Restored = TestVM.restore(Dump);
    ASSERT_FALSE(Restored);
    EXPECT_EQ(Restored.error(), ErrCode::Value::CoredumpMismatch);
  }

  {
    VM::VM *Spawner = nullptr;
    const AST::Module *Spawned = nullptr;
    Runtime::Instance::ModuleInstance HostMod("host");
    HostMod.addHostFunc("fail", std::make_unique<Fail>());
    HostMod.addHostFunc("pass", std::make_unique<Pass>());
    HostMod.addHostFunc("spawn", std::make_unique<Spawn>(Spawner, Spawned));
    Configure Conf;
    Conf.getRuntimeConfigure().setEnableCoredump(true);
    VM::VM TestVM(Conf);
    ASSERT_TRUE(TestVM.registerModule(HostMod));
    ASSERT_TRUE(TestVM.loadWasm(FramesWasm));
    ASSERT_TRUE(TestVM.validate());
    ASSERT_TRUE(TestVM.instantiate());
    auto StartMod = TestVM.getLoader().parseModule(StartWasm);
    ASSERT_TRUE(StartMod);
    ASSERT_TRUE(TestVM.getValidator().validate(**StartMod));
    Spawner = &TestVM;
    Spawned = StartMod->get();
    std::filesystem::path Dump;

    // Frame taking the place of a returned host function.
    ASSERT_NO_FATAL_FAILURE(Trap(
        [&]() { return TestVM.execute("reuse").has_value(); }, "reuse", Dump));
    ASSERT_NO_FATAL_FAILURE(ExpectCoredump(TestVM, Dump, 1U, {{0, 3}, {0, 6}}));

    // Tail call of a host function. It takes the frame of its caller.
    ASSERT_NO_FATAL_FAILURE(Trap(
        [&]() { return TestVM.execute("tail").has_value(); }, "tail", Dump));
    ASSERT_NO_FATAL_FAILURE(ExpectCoredump(TestVM, Dump, 1U, {{1, 0}, {0, 5}}));

    // Trap in an instantiation inside a host function. The instantiation and
    // the invocation that it fails are two executions with a coredump each.
    {
      const auto WorkDir = Dir / "nest";
      ASSERT_TRUE(std::filesystem::create_directories(WorkDir));
      const auto Origin = std::filesystem::current_path();
      std::filesystem::current_path(WorkDir);
      const bool IsFailed = !TestVM.execute("nest").has_value();
      std::filesystem::current_path(Origin);
      ASSERT_TRUE(IsFailed);
      std::vector<std::filesystem::path> Dumps;
      for (const auto &Entry : std::filesystem::directory_iterator(WorkDir)) {
        Dumps.push_back(Entry.path());
      }
      ASSERT_EQ(Dumps.size(), 2U);
      // The second one has an index when both are written in one second.
      auto Order = [](const std::filesystem::path &Path) {
        const auto Name = Path.filename().string();
        return std::make_pair(std::count(Name.begin(), Name.end(), '.'), Name);
      };
      if (Order(Dumps[1]) < Order(Dumps[0])) {
        std::swap(Dumps[0], Dumps[1]);
      }
      ASSERT_NO_FATAL_FAILURE(ExpectCoredump(TestVM, Dumps[0], 2U, {{1, 1}}));
      ASSERT_NO_FATAL_FAILURE(
          ExpectCoredump(TestVM, Dumps[1], 1U, {{1, 2}, {0, 7}}));
    }
  }

#ifdef WASMEDGE_USE_LLVM
  // Trap after an exception left a compiled function. The interpreted
  // function takes the place of its frame.
  {
    std::vector<Byte> CompiledMid;
    ASSERT_NO_FATAL_FAILURE(Compile(CatcherWasm, "unwind.wasm", CompiledMid));
    Configure Conf;
    Conf.getRuntimeConfigure().setEnableCoredump(true);
    Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
    VM::VM TestVM(Conf);
    ASSERT_TRUE(TestVM.registerModule("lib", ThrowerWasm));
    ASSERT_TRUE(TestVM.registerModule("mid", CompiledMid));
    ASSERT_TRUE(TestVM.loadWasm(UnwindWasm));
    ASSERT_TRUE(TestVM.validate());
    ASSERT_TRUE(TestVM.instantiate());
    EXPECT_TRUE(TestVM.getStoreManager()
                    .findModule("mid")
                    ->findFuncExports("run")
                    ->isCompiledFunction());
    std::filesystem::path Dump;
    ASSERT_NO_FATAL_FAILURE(Trap(
        [&]() { return TestVM.execute("run").has_value(); }, "unwind", Dump));
    ASSERT_NO_FATAL_FAILURE(ExpectCoredump(TestVM, Dump, 3U, {{0, 1}, {0, 2}}));
  }

#if WASMEDGE_OS_LINUX && !defined(__ARM_EABI__)
  // Trap behind a table that is the only import. Only the native stack trace
  // names the library, and the other platforms miss the function of the trap.
  {
    std::vector<Byte> CompiledMid;
    ASSERT_NO_FATAL_FAILURE(Compile(MidWasm, "table.wasm", CompiledMid));
    Configure Conf;
    Conf.getRuntimeConfigure().setEnableCoredump(true);
    Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
    VM::VM TestVM(Conf);
    // Without the list of the VM, the modules come from the stack.
    TestVM.getExecutor().registerCoredumpModulesCallback(nullptr);
    ASSERT_TRUE(TestVM.registerModule("lib", CompiledLib));
    ASSERT_TRUE(TestVM.loadWasm(CompiledMid));
    ASSERT_TRUE(TestVM.validate());
    ASSERT_TRUE(TestVM.instantiate());
    std::filesystem::path Dump;
    ASSERT_NO_FATAL_FAILURE(Trap(
        [&]() { return TestVM.execute("call").has_value(); }, "table", Dump));
    ASSERT_NO_FATAL_FAILURE(ExpectCoredump(TestVM, Dump, 2U, {{0, 0}}));
  }
#endif
#endif

  // Uncaught exception after a caught one. The module that threw the caught
  // one is not dumped.
  for (unsigned Mode = 0; Mode <
#ifdef WASMEDGE_USE_LLVM
                          2
#else
                          1
#endif
       ;
       ++Mode) {
    SCOPED_TRACE(Mode);
    Configure Conf;
    Conf.getRuntimeConfigure().setEnableCoredump(true);
    std::vector<Byte> Code(RethrowWasm.begin(), RethrowWasm.end());
#ifdef WASMEDGE_USE_LLVM
    if (Mode == 1) {
      Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
      ASSERT_NO_FATAL_FAILURE(Compile(RethrowWasm, "rethrow.wasm", Code));
    }
#endif
    VM::VM TestVM(Conf);
    // Without the list of the VM, the modules come from the stack.
    TestVM.getExecutor().registerCoredumpModulesCallback(nullptr);
    ASSERT_TRUE(TestVM.registerModule("lib", ThrowerWasm));
    ASSERT_TRUE(TestVM.loadWasm(Code));
    ASSERT_TRUE(TestVM.validate());
    ASSERT_TRUE(TestVM.instantiate());
    std::filesystem::path Dump;
    ASSERT_NO_FATAL_FAILURE(
        Trap([&]() { return TestVM.execute("run").has_value(); },
             "rethrow-" + std::to_string(Mode), Dump));
    ASSERT_NO_FATAL_FAILURE(ExpectCoredump(TestVM, Dump, 1U, {}));
  }

  // Uncaught exception after one that a host callback ignored. The module of
  // the ignored one is not dumped.
  {
    Configure Conf;
    Conf.getRuntimeConfigure().setEnableCoredump(true);
    Runtime::Instance::ModuleInstance HostMod("host");
    HostMod.addHostFunc("pass", std::make_unique<Pass>());
    VM::VM TestVM(Conf);
    // Without the list of the VM, the modules come from the stack.
    TestVM.getExecutor().registerCoredumpModulesCallback(nullptr);
    ASSERT_TRUE(TestVM.registerModule(HostMod));
    ASSERT_TRUE(TestVM.registerModule("other", ThrowerWasm));
    ASSERT_TRUE(TestVM.loadWasm(PassWasm));
    ASSERT_TRUE(TestVM.validate());
    ASSERT_TRUE(TestVM.instantiate());
    const auto *Throw =
        TestVM.getStoreManager().findModule("other")->findFuncExports("throw");
    ASSERT_NE(Throw, nullptr);
    bool IsThrown = false;
    ASSERT_TRUE(
        TestVM.getExecutor().registerPostHostFunction(nullptr, [&](void *) {
          EXPECT_FALSE(TestVM.getExecutor().invoke(Throw, {}, {}));
          // Leave the coredump of the outer exception only.
          for (const auto &Entry : std::filesystem::directory_iterator(
                   std::filesystem::current_path())) {
            IsThrown = std::filesystem::remove(Entry.path());
          }
        }));
    std::filesystem::path Dump;
    ASSERT_NO_FATAL_FAILURE(Trap(
        [&]() { return TestVM.execute("run").has_value(); }, "ignored", Dump));
    EXPECT_TRUE(IsThrown);
    ASSERT_NO_FATAL_FAILURE(ExpectCoredump(TestVM, Dump, 1U, {}));
  }

  // Trap in the layout of wasmgdb. The registered module is not dumped, so the
  // memory of the trapping module is the first one.
  {
    Configure Conf;
    Conf.getRuntimeConfigure().setEnableCoredump(true);
    Conf.getRuntimeConfigure().setCoredumpWasmgdb(true);
    VM::VM TestVM(Conf);
    ASSERT_TRUE(TestVM.registerModule("state", StateWasm));
    ASSERT_TRUE(TestVM.loadWasm(StartWasm));
    ASSERT_TRUE(TestVM.validate());
    std::filesystem::path Dump;
    ASSERT_NO_FATAL_FAILURE(Trap(
        [&]() { return TestVM.instantiate().has_value(); }, "wasmgdb", Dump));
    ASSERT_NO_FATAL_FAILURE(ExpectCoredump(TestVM, Dump, 1U, {{0, 1}}));
  }

  // Uncaught exception of an unregistered module. The importer keeps it alive,
  // and the list of the VM leaves it out.
  for (unsigned Mode = 0; Mode <
#ifdef WASMEDGE_USE_LLVM
                          2
#else
                          1
#endif
       ;
       ++Mode) {
    SCOPED_TRACE(Mode);
    Configure Conf;
    Conf.getRuntimeConfigure().setEnableCoredump(true);
    std::vector<Byte> Thrower(ThrowerWasm.begin(), ThrowerWasm.end());
    std::vector<Byte> Code(CatcherWasm.begin(), CatcherWasm.end());
#ifdef WASMEDGE_USE_LLVM
    if (Mode == 1) {
      Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
      ASSERT_NO_FATAL_FAILURE(Compile(ThrowerWasm, "gone-lib.wasm", Thrower));
      ASSERT_NO_FATAL_FAILURE(Compile(CatcherWasm, "gone.wasm", Code));
    }
#endif
    VM::VM TestVM(Conf);
    ASSERT_TRUE(TestVM.registerModule("lib", Thrower));
    ASSERT_TRUE(TestVM.loadWasm(Code));
    ASSERT_TRUE(TestVM.validate());
    ASSERT_TRUE(TestVM.instantiate());
    ASSERT_TRUE(TestVM.unregisterModule("lib"));
    std::filesystem::path Dump;
    ASSERT_NO_FATAL_FAILURE(
        Trap([&]() { return TestVM.execute("run").has_value(); },
             "gone-" + std::to_string(Mode), Dump));
    ASSERT_NO_FATAL_FAILURE(ExpectCoredump(TestVM, Dump, 2U, {}));
  }
}

} // namespace

GTEST_API_ int main(int argc, char **argv) {
  WasmEdge::Log::setErrorLoggingLevel();
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
