// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/llvm/LLVMRegressionTest.cpp - Regression tests ------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains regression tests of the AOT and JIT compilation.
///
//===----------------------------------------------------------------------===//

#include "common/defines.h"
#include "common/filesystem.h"
#include "common/spdlog.h"
#include "executor/executor.h"
#include "gc/controller.h"
#include "loader/loader.h"
#include "runtime/matcher.h"
#include "runtime/refheap.h"
#include "runtime/sharedstate.h"
#include "runtime/typetable.h"
#include "system/stacktrace.h"
#include "validator/validator.h"
#include "vm/vm.h"
#include "llvm/codegen.h"
#include "llvm/compiler.h"
#include "llvm/jit.h"

#include "../../lib/llvm/compiler/wiretypes.h"
#include "../common/irdump.h"
#include "../common/logcapture.h"
#include "../common/subprocess.h"
#include "../executor/escapehelpers.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#if WASMEDGE_OS_LINUX || WASMEDGE_OS_MACOS
#include <dlfcn.h>
#endif

namespace {

using namespace std::literals;
using namespace WasmEdge;

// (module
//   (type $t (;0;) (func (result i32)))
//   (memory (;0;) 5)
//   (global $g (;0;) (mut i32) i32.const 187)
//   (export "read" (func 0))
//   (func (;0;) (type $t) (result i32)
//     global.get $g
//   )
// )
const std::array<WasmEdge::Byte, 70> CrossModuleCalleeWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
    0x00, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x05, 0x03, 0x01, 0x00, 0x05,
    0x06, 0x07, 0x01, 0x7f, 0x01, 0x41, 0xbb, 0x01, 0x0b, 0x07, 0x08, 0x01,
    0x04, 0x72, 0x65, 0x61, 0x64, 0x00, 0x00, 0x0a, 0x06, 0x01, 0x04, 0x00,
    0x23, 0x00, 0x0b, 0x00, 0x11, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x04, 0x04,
    0x01, 0x00, 0x01, 0x74, 0x07, 0x04, 0x01, 0x00, 0x01, 0x67};

// run_* compute read() * 10 + memory.grow(0): 1871 with separate contexts, 1875
// when the callee's 5-page memory leaks into the caller.
// (module
//   (type $t (;0;) (func (result i32)))
//   (import "callee" "read" (func $read (;0;) (type $t)))
//   (table (;0;) 1 funcref)
//   (memory (;0;) 1)
//   (global $g (;0;) (mut i32) i32.const 170)
//   (export "run_ref" (func 1))
//   (export "run_direct" (func 2))
//   (export "run_indirect" (func 3))
//   (elem (;0;) (i32.const 0) func $read)
//   (func (;1;) (type $t) (result i32)
//     ref.func $read
//     call_ref $t
//     i32.const 10
//     i32.mul
//     i32.const 0
//     memory.grow
//     i32.add
//   )
//   (func (;2;) (type $t) (result i32)
//     call $read
//     i32.const 10
//     i32.mul
//     i32.const 0
//     memory.grow
//     i32.add
//   )
//   (func (;3;) (type $t) (result i32)
//     i32.const 0
//     call_indirect (type $t)
//     i32.const 10
//     i32.mul
//     i32.const 0
//     memory.grow
//     i32.add
//   )
// )
const std::array<WasmEdge::Byte, 183> CrossModuleCallerWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
    0x00, 0x01, 0x7f, 0x02, 0x0f, 0x01, 0x06, 0x63, 0x61, 0x6c, 0x6c, 0x65,
    0x65, 0x04, 0x72, 0x65, 0x61, 0x64, 0x00, 0x00, 0x03, 0x04, 0x03, 0x00,
    0x00, 0x00, 0x04, 0x04, 0x01, 0x70, 0x00, 0x01, 0x05, 0x03, 0x01, 0x00,
    0x01, 0x06, 0x07, 0x01, 0x7f, 0x01, 0x41, 0xaa, 0x01, 0x0b, 0x07, 0x27,
    0x03, 0x07, 0x72, 0x75, 0x6e, 0x5f, 0x72, 0x65, 0x66, 0x00, 0x01, 0x0a,
    0x72, 0x75, 0x6e, 0x5f, 0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x00, 0x02,
    0x0c, 0x72, 0x75, 0x6e, 0x5f, 0x69, 0x6e, 0x64, 0x69, 0x72, 0x65, 0x63,
    0x74, 0x00, 0x03, 0x09, 0x07, 0x01, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x00,
    0x0a, 0x2d, 0x03, 0x0e, 0x00, 0xd2, 0x00, 0x14, 0x00, 0x41, 0x0a, 0x6c,
    0x41, 0x00, 0x40, 0x00, 0x6a, 0x0b, 0x0c, 0x00, 0x10, 0x00, 0x41, 0x0a,
    0x6c, 0x41, 0x00, 0x40, 0x00, 0x6a, 0x0b, 0x0f, 0x00, 0x41, 0x00, 0x11,
    0x00, 0x00, 0x41, 0x0a, 0x6c, 0x41, 0x00, 0x40, 0x00, 0x6a, 0x0b, 0x00,
    0x1a, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x07, 0x01, 0x00, 0x04, 0x72,
    0x65, 0x61, 0x64, 0x04, 0x04, 0x01, 0x00, 0x01, 0x74, 0x07, 0x04, 0x01,
    0x00, 0x01, 0x67};

// Parses, validates, and JIT-compiles a module; the Loader needs the executor's
// intrinsics table, or intrinsic calls jump through a null table.
std::shared_ptr<AST::Module> compileToJIT(const Configure &Conf,
                                          Span<const Byte> Bytes) {
  Loader::Loader LoaderEngine(Conf, &Executor::Executor::Intrinsics);
  Validator::Validator ValidatorEngine(Conf);
  auto ModOrErr = LoaderEngine.parseModule(Bytes);
  if (!ModOrErr) {
    return nullptr;
  }
  std::shared_ptr<AST::Module> Mod{std::move(*ModOrErr)};
  if (!ValidatorEngine.validate(*Mod)) {
    return nullptr;
  }
  LLVM::Compiler Compiler(Conf);
  if (!Compiler.checkConfigure()) {
    return nullptr;
  }
  auto Data = Compiler.compile(*Mod, LLVM::Compiler::Consumer::JIT);
  if (!Data) {
    return nullptr;
  }
  LLVM::JIT JIT(Conf);
  auto Exec = JIT.load(std::move(*Data));
  if (!Exec) {
    return nullptr;
  }
  if (!LoaderEngine.loadExecutable(*Mod, std::move(*Exec))) {
    return nullptr;
  }
  return Mod;
}

// Host function returning the first i32 of the calling frame's memory 0.
class CrossModuleReadMem0 : public Runtime::HostFunction<CrossModuleReadMem0> {
public:
  Expect<uint32_t> body(const Runtime::CallingFrame &Frame) {
    auto *MemInst = Frame.getMemoryByIndex(0);
    if (MemInst == nullptr) {
      return Unexpect(ErrCode::Value::HostFuncError);
    }
    const auto *Ptr = MemInst->getPointer<const uint32_t *>(0);
    if (Ptr == nullptr) {
      return Unexpect(ErrCode::Value::HostFuncError);
    }
    return *Ptr;
  }
};

class CrossModuleHostModule : public Runtime::Instance::ModuleInstance {
public:
  CrossModuleHostModule() : ModuleInstance("host") {
    addHostFunc("read0", std::make_unique<CrossModuleReadMem0>());
  }
};

// Owns a uniquely named file under the system temporary directory and removes
// it when the scope exits, including when an assertion returns early.
class ScopedTempFile {
public:
  explicit ScopedTempFile(std::string_view Stem,
                          std::string_view Extension = ""sv)
      : Path(std::filesystem::temp_directory_path() /
             u8path(std::string(Stem) + "-" +
                    std::to_string(std::hash<std::thread::id>{}(
                        std::this_thread::get_id())) +
                    std::string(Extension))) {}
  ScopedTempFile(const ScopedTempFile &) = delete;
  ScopedTempFile &operator=(const ScopedTempFile &) = delete;
  ~ScopedTempFile() noexcept {
    std::error_code EC;
    std::filesystem::remove(Path, EC);
  }

  const std::filesystem::path &get() const noexcept { return Path; }

private:
  std::filesystem::path Path;
};

TEST(LLVMRegressionTest, CompilerCheckConfigure) {
  {
    WasmEdge::Configure Conf;
    WasmEdge::LLVM::Compiler Compiler(Conf);
    auto Result = Compiler.checkConfigure();
    EXPECT_TRUE(Result);
  }
  {
    WasmEdge::Configure Conf;
    Conf.addProposal(Proposal::Annotations);
    WasmEdge::LLVM::Compiler Compiler(Conf);
    auto Result = Compiler.checkConfigure();
    EXPECT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::InvalidAOTConfigure);
  }
}

TEST(LLVMRegressionTest, SharedLibraryRequiresAOTMode) {
  // (module
  //   (type (;0;) (func (result i32)))
  //   (export "f" (func 0))
  //   (func (;0;) (type 0) (result i32)
  //     i32.const 42
  //   )
  // )
  std::array<WasmEdge::Byte, 34> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
      0x00, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01, 0x66,
      0x00, 0x00, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x41, 0x2a, 0x0b};

  const ScopedTempFile Artifact("NativeRunModeTest", WASMEDGE_LIB_EXTENSION);
  const auto &Path = Artifact.get();

  {
    WasmEdge::Configure Conf;
    Conf.getCompilerConfigure().setOutputFormat(
        CompilerConfigure::OutputFormat::Native);
    Conf.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::AOT);

    WasmEdge::Loader::Loader Loader(Conf);
    WasmEdge::Validator::Validator ValidatorEngine(Conf);
    WasmEdge::LLVM::Compiler Compiler(Conf);
    WasmEdge::LLVM::CodeGen CodeGen(Conf);

    auto Module = Loader.parseModule(Wasm);
    ASSERT_TRUE(Module);
    ASSERT_TRUE(ValidatorEngine.validate(**Module));
    auto Data = Compiler.compile(**Module, LLVM::Compiler::Consumer::CodeGen);
    ASSERT_TRUE(Data);
    ASSERT_TRUE(CodeGen.codegen(Wasm, std::move(*Data), Path));
  }

  for (const auto Mode : {WasmEdge::RunMode::Interpreter,
                          WasmEdge::RunMode::JIT, WasmEdge::RunMode::LazyJIT}) {
    WasmEdge::Configure Conf;
    Conf.getRuntimeConfigure().setRunMode(Mode);
    WasmEdge::VM::VM VM(Conf);
    auto Res = VM.loadWasm(Path);
    EXPECT_FALSE(Res);
    if (!Res) {
      EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::MalformedMagic);
    }
    VM.cleanup();
  }

  {
    WasmEdge::Configure Conf;
    Conf.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::AOT);
    WasmEdge::VM::VM VM(Conf);
    EXPECT_TRUE(VM.loadWasm(Path));
    VM.cleanup();
  }
}

TEST(LLVMRegressionTest, MeteringRunsWithStatisticsOff) {
  // Code compiled with instruction counting and gas measuring must run when
  // the statistics are off at run time (issue #5776).
  // (module
  //   (func (param i32 i32) (result i32)
  //     (i32.add (local.get 0) (local.get 1)))
  //   (func (export "sum") (result i32)
  //     (local i32 i32)
  //     (loop
  //       (local.set 1 (call 0 (local.get 1) (local.get 0)))
  //       (local.set 0 (i32.add (local.get 0) (i32.const 1)))
  //       (br_if 0 (i32.lt_u (local.get 0) (i32.const 10))))
  //     (local.get 1)))
  std::array<WasmEdge::Byte, 78> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0b, 0x02, 0x60,
      0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x60, 0x00, 0x01, 0x7f, 0x03, 0x03, 0x02,
      0x00, 0x01, 0x07, 0x07, 0x01, 0x03, 0x73, 0x75, 0x6d, 0x00, 0x01, 0x0a,
      0x29, 0x02, 0x07, 0x00, 0x20, 0x00, 0x20, 0x01, 0x6a, 0x0b, 0x1f, 0x01,
      0x02, 0x7f, 0x03, 0x40, 0x20, 0x01, 0x20, 0x00, 0x10, 0x00, 0x21, 0x01,
      0x20, 0x00, 0x41, 0x01, 0x6a, 0x21, 0x00, 0x20, 0x00, 0x41, 0x0a, 0x49,
      0x0d, 0x00, 0x0b, 0x20, 0x01, 0x0b};

  const ScopedTempFile Artifact("AOTMeteringTest", WASMEDGE_LIB_EXTENSION);
  {
    Configure Conf;
    Conf.getStatisticsConfigure().setInstructionCounting(true);
    Conf.getStatisticsConfigure().setCostMeasuring(true);
    Conf.getCompilerConfigure().setOutputFormat(
        CompilerConfigure::OutputFormat::Native);
    Loader::Loader LoaderEngine(Conf);
    Validator::Validator ValidatorEngine(Conf);
    LLVM::Compiler Compiler(Conf);
    LLVM::CodeGen CodeGen(Conf);

    auto Module = LoaderEngine.parseModule(Wasm);
    ASSERT_TRUE(Module);
    ASSERT_TRUE(ValidatorEngine.validate(**Module));
    auto Data = Compiler.compile(**Module, LLVM::Compiler::Consumer::CodeGen);
    ASSERT_TRUE(Data);
    ASSERT_TRUE(CodeGen.codegen(Wasm, std::move(*Data), Artifact.get()));
  }

  Configure Conf;
  Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
  VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(Artifact.get()));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  const auto *Func = VM.getActiveModule()->findFuncExports("sum");
  ASSERT_NE(Func, nullptr);
  ASSERT_TRUE(Func->isCompiledFunction());
  auto Res = VM.execute("sum");
  ASSERT_TRUE(Res);
  ASSERT_EQ(Res->size(), 1u);
  EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 45u);
  EXPECT_EQ(VM.getStatistics().getInstrCount(), 0u);
  EXPECT_EQ(VM.getStatistics().getTotalCost(), 0u);
  VM.cleanup();
}

// Only the Linux link keeps an undefined symbol; lld rejects it on the others.
#if WASMEDGE_OS_LINUX
TEST(LLVMRegressionTest, WasmOutputIgnoresExternalSymbols) {
  // On x86_64, the max inlined into function 1 becomes a call to the external
  // fmaxf, which must not replace the address of function 0 (issue #5521).
  // (module
  //   (func (export "max") (param f32 f32) (result f32)
  //     (f32.max (local.get 0) (local.get 1)))
  //   (func (param f32 f32) (result f32)
  //     (call 0 (local.get 0) (local.get 1))))
  std::array<WasmEdge::Byte, 51> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x07, 0x01,
      0x60, 0x02, 0x7d, 0x7d, 0x01, 0x7d, 0x03, 0x03, 0x02, 0x00, 0x00,
      0x07, 0x07, 0x01, 0x03, 0x6d, 0x61, 0x78, 0x00, 0x00, 0x0a, 0x12,
      0x02, 0x07, 0x00, 0x20, 0x00, 0x20, 0x01, 0x97, 0x0b, 0x08, 0x00,
      0x20, 0x00, 0x20, 0x01, 0x10, 0x00, 0x0b};

  const ScopedTempFile Artifact("AOTExternalSymbolTest", ".wasm"sv);
  {
    Configure Conf;
    Conf.getCompilerConfigure().setOutputFormat(
        CompilerConfigure::OutputFormat::Wasm);
    Loader::Loader LoaderEngine(Conf);
    Validator::Validator ValidatorEngine(Conf);
    LLVM::Compiler Compiler(Conf);
    LLVM::CodeGen CodeGen(Conf);

    auto Module = LoaderEngine.parseModule(Wasm);
    ASSERT_TRUE(Module);
    ASSERT_TRUE(ValidatorEngine.validate(**Module));
    auto Data = Compiler.compile(**Module, LLVM::Compiler::Consumer::CodeGen);
    ASSERT_TRUE(Data);
    ASSERT_TRUE(CodeGen.codegen(Wasm, std::move(*Data), Artifact.get()));
  }

  Configure Conf;
  Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
  VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(Artifact.get()));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  const auto *Func = VM.getActiveModule()->findFuncExports("max");
  ASSERT_NE(Func, nullptr);
  ASSERT_TRUE(Func->isCompiledFunction());
  const std::array<ValVariant, 2> Args{ValVariant(1.5F), ValVariant(2.5F)};
  const std::array<ValType, 2> ArgTypes{ValType(TypeCode::F32),
                                        ValType(TypeCode::F32)};
  auto Res = VM.execute("max", Args, ArgTypes);
  ASSERT_TRUE(Res);
  ASSERT_EQ(Res->size(), 1u);
  EXPECT_EQ((*Res)[0].first.get<float>(), 2.5F);
  VM.cleanup();
}
#endif

TEST(LLVMRegressionTest, CrossModuleCalls) {
  // Test calls across modules.
  //
  //   1.  Cross module call uses callee context.
  //   2.  Cross module tail call uses callee context.
  //   3.  Cross module return call constant space.
  //   4.  Cross module two instances keep own state.
  //   5.  Cross module host func sees callee memory.
  //   6.  Cross module struct new owned by callee.
  //   7.  Cross module throw uses callee tags.
  //   8.  Cross module gas metering spans call.
  //   9.  Cross module recursion shares stack limit.
  //   10. Cross module interpreter trap attribution.

  // Compiled and lazy JIT cross-module call_ref, call, and call_indirect must
  // run the callee with its own context and restore the caller's on return.
  {
    const auto Names = {"run_ref"sv, "run_direct"sv, "run_indirect"sv};
    {
      Configure Conf;
      // Declared before the instances that reference their compiled code.
      auto CalleeMod = compileToJIT(Conf, CrossModuleCalleeWasm);
      ASSERT_NE(CalleeMod, nullptr);
      auto CallerMod = compileToJIT(Conf, CrossModuleCallerWasm);
      ASSERT_NE(CallerMod, nullptr);

      Executor::Executor ExecEngine(Conf);
      Runtime::StoreManager Store;
      // CalleeInst is declared first so the dependent caller tears down first.
      auto CalleeInstOrErr =
          ExecEngine.registerModule(Store, *CalleeMod, "callee");
      ASSERT_TRUE(CalleeInstOrErr);
      auto CalleeInst = std::move(*CalleeInstOrErr);
      const auto *ReadFn = CalleeInst->findFuncExports("read");
      ASSERT_NE(ReadFn, nullptr);
      ASSERT_TRUE(ReadFn->isCompiledFunction());
      auto CallerInstOrErr = ExecEngine.instantiateModule(Store, *CallerMod);
      ASSERT_TRUE(CallerInstOrErr);
      auto CallerInst = std::move(*CallerInstOrErr);

      for (const auto Name : Names) {
        const auto *Run = CallerInst->findFuncExports(Name);
        ASSERT_NE(Run, nullptr) << Name;
        ASSERT_TRUE(Run->isCompiledFunction()) << Name;
        auto R = ExecEngine.invoke(Run, {}, {});
        ASSERT_TRUE(R) << Name;
        ASSERT_EQ(R->size(), 1u) << Name;
        EXPECT_EQ((*R)[0].first.get<uint32_t>(), 1871u)
            << Name << " did not keep the two modules' contexts apart";
      }
    }
    // Lazy JIT resolves calls through its own per-function symbol cache.
    Subprocess::runWithPendingModules([&] {
      Configure Conf;
      Conf.getRuntimeConfigure().setRunMode(RunMode::LazyJIT);
      VM::VM VM(Conf);
      ASSERT_TRUE(VM.registerModule("callee"sv, CrossModuleCalleeWasm));
      ASSERT_TRUE(VM.loadWasm(CrossModuleCallerWasm));
      ASSERT_TRUE(VM.validate());
      ASSERT_TRUE(VM.instantiate());
      for (const auto Name : Names) {
        auto R = VM.execute(Name);
        ASSERT_TRUE(R) << Name;
        ASSERT_EQ(R->size(), 1u) << Name;
        EXPECT_EQ((*R)[0].first.get<uint32_t>(), 1871u)
            << Name << " did not keep the two modules' contexts apart";
      }
    });
  }

  // Cross-module return_call_ref and return_call_indirect must run the callee
  // with its own context and give the caller's caller back its own.
  {
    // (module
    //   (type $t (func (param i32) (result i32)))
    //   (type $r (func (result i32)))
    //   (memory 5)
    //   (global $g (mut i32) i32.const 187)
    //   (global $peer (export "peer") (mut (ref null $t)) ref.null $t)
    //   (func (export "f") (type $t) (param i32) (result i32)
    //     global.get $g
    //     i32.const 187
    //     i32.ne
    //     if
    //       i32.const 1
    //       return
    //     end
    //     local.get 0
    //     i32.eqz
    //     if
    //       i32.const 0
    //       return
    //     end
    //     local.get 0
    //     i32.const 1
    //     i32.sub
    //     global.get $peer
    //     return_call_ref $t)
    //   (func (export "c") (type $r)
    //     global.get $g)
    //   (func (export "probe") (type $r)
    //     global.get $g
    //     i32.const 10
    //     i32.mul
    //     i32.const 0
    //     memory.grow
    //     i32.add))
    std::array<WasmEdge::Byte, 126> CalleeWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0a, 0x02, 0x60,
        0x01, 0x7f, 0x01, 0x7f, 0x60, 0x00, 0x01, 0x7f, 0x03, 0x04, 0x03, 0x00,
        0x01, 0x01, 0x05, 0x03, 0x01, 0x00, 0x05, 0x06, 0x0d, 0x02, 0x7f, 0x01,
        0x41, 0xbb, 0x01, 0x0b, 0x63, 0x00, 0x01, 0xd0, 0x00, 0x0b, 0x07, 0x18,
        0x04, 0x04, 0x70, 0x65, 0x65, 0x72, 0x03, 0x01, 0x01, 0x66, 0x00, 0x00,
        0x01, 0x63, 0x00, 0x01, 0x05, 0x70, 0x72, 0x6f, 0x62, 0x65, 0x00, 0x02,
        0x0a, 0x34, 0x03, 0x20, 0x00, 0x23, 0x00, 0x41, 0xbb, 0x01, 0x47, 0x04,
        0x40, 0x41, 0x01, 0x0f, 0x0b, 0x20, 0x00, 0x45, 0x04, 0x40, 0x41, 0x00,
        0x0f, 0x0b, 0x20, 0x00, 0x41, 0x01, 0x6b, 0x23, 0x01, 0x15, 0x00, 0x0b,
        0x04, 0x00, 0x23, 0x00, 0x0b, 0x0c, 0x00, 0x23, 0x00, 0x41, 0x0a, 0x6c,
        0x41, 0x00, 0x40, 0x00, 0x6a, 0x0b};
    // (module
    //   (type $t (func (param i32) (result i32)))
    //   (type $r (func (result i32)))
    //   (import "callee" "f" (func $f (type $t)))
    //   (import "callee" "peer" (global $peer (mut (ref null $t))))
    //   (import "callee" "c" (func $c (type $r)))
    //   (import "callee" "probe" (func $probe (type $r)))
    //   (table 1 funcref)
    //   (memory 1)
    //   (global $g (mut i32) i32.const 170)
    //   (elem (i32.const 0) func $probe)
    //   (elem declare func $a $f $c)
    //   (func $a (type $t) (param i32) (result i32)
    //     global.get $g
    //     i32.const 170
    //     i32.ne
    //     if
    //       i32.const 2
    //       return
    //     end
    //     local.get 0
    //     i32.eqz
    //     if
    //       i32.const 0
    //       return
    //     end
    //     local.get 0
    //     i32.const 1
    //     i32.sub
    //     ref.func $f
    //     return_call_ref $t)
    //   (func (export "run_ref") (type $t) (param i32) (result i32)
    //     ref.func $a
    //     global.set $peer
    //     local.get 0
    //     ref.func $f
    //     return_call_ref $t)
    //   (func $b (type $r)
    //     ref.func $c
    //     return_call_ref $r)
    //   (func (export "run_return") (type $r)
    //     call $b
    //     i32.const 10
    //     i32.mul
    //     i32.const 0
    //     memory.grow
    //     i32.add)
    //   (func (export "run_indirect") (type $r)
    //     i32.const 0
    //     return_call_indirect (type $r)))
    std::array<WasmEdge::Byte, 237> CallerWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0a, 0x02, 0x60,
        0x01, 0x7f, 0x01, 0x7f, 0x60, 0x00, 0x01, 0x7f, 0x02, 0x36, 0x04, 0x06,
        0x63, 0x61, 0x6c, 0x6c, 0x65, 0x65, 0x01, 0x66, 0x00, 0x00, 0x06, 0x63,
        0x61, 0x6c, 0x6c, 0x65, 0x65, 0x04, 0x70, 0x65, 0x65, 0x72, 0x03, 0x63,
        0x00, 0x01, 0x06, 0x63, 0x61, 0x6c, 0x6c, 0x65, 0x65, 0x01, 0x63, 0x00,
        0x01, 0x06, 0x63, 0x61, 0x6c, 0x6c, 0x65, 0x65, 0x05, 0x70, 0x72, 0x6f,
        0x62, 0x65, 0x00, 0x01, 0x03, 0x06, 0x05, 0x00, 0x00, 0x01, 0x01, 0x01,
        0x04, 0x04, 0x01, 0x70, 0x00, 0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x06,
        0x07, 0x01, 0x7f, 0x01, 0x41, 0xaa, 0x01, 0x0b, 0x07, 0x27, 0x03, 0x07,
        0x72, 0x75, 0x6e, 0x5f, 0x72, 0x65, 0x66, 0x00, 0x04, 0x0a, 0x72, 0x75,
        0x6e, 0x5f, 0x72, 0x65, 0x74, 0x75, 0x72, 0x6e, 0x00, 0x06, 0x0c, 0x72,
        0x75, 0x6e, 0x5f, 0x69, 0x6e, 0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x00,
        0x07, 0x09, 0x0d, 0x02, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x02, 0x03, 0x00,
        0x03, 0x03, 0x00, 0x01, 0x0a, 0x4b, 0x05, 0x20, 0x00, 0x23, 0x01, 0x41,
        0xaa, 0x01, 0x47, 0x04, 0x40, 0x41, 0x02, 0x0f, 0x0b, 0x20, 0x00, 0x45,
        0x04, 0x40, 0x41, 0x00, 0x0f, 0x0b, 0x20, 0x00, 0x41, 0x01, 0x6b, 0xd2,
        0x00, 0x15, 0x00, 0x0b, 0x0c, 0x00, 0xd2, 0x03, 0x24, 0x00, 0x20, 0x00,
        0xd2, 0x00, 0x15, 0x00, 0x0b, 0x06, 0x00, 0xd2, 0x01, 0x15, 0x01, 0x0b,
        0x0c, 0x00, 0x10, 0x05, 0x41, 0x0a, 0x6c, 0x41, 0x00, 0x40, 0x00, 0x6a,
        0x0b, 0x07, 0x00, 0x41, 0x00, 0x13, 0x01, 0x00, 0x0b};

    Configure Conf;
    auto CalleeMod = compileToJIT(Conf, CalleeWasm);
    ASSERT_NE(CalleeMod, nullptr);
    auto CallerMod = compileToJIT(Conf, CallerWasm);
    ASSERT_NE(CallerMod, nullptr);

    Executor::Executor ExecEngine(Conf);
    Runtime::StoreManager Store;
    auto CalleeInstOrErr =
        ExecEngine.registerModule(Store, *CalleeMod, "callee");
    ASSERT_TRUE(CalleeInstOrErr);
    auto CalleeInst = std::move(*CalleeInstOrErr);
    auto CallerInstOrErr = ExecEngine.instantiateModule(Store, *CallerMod);
    ASSERT_TRUE(CallerInstOrErr);
    auto CallerInst = std::move(*CallerInstOrErr);

    struct Case {
      std::string_view Name;
      std::vector<ValVariant> Args;
      std::vector<ValType> ArgTypes;
      uint32_t Expected;
    };
    // run_ref gives 0 with both globals kept apart, run_return 1871 with the
    // caller's 1-page memory, and run_indirect 1875 with the callee's 5 pages.
    const std::array<Case, 3> Cases{
        Case{"run_ref"sv, {ValVariant(uint32_t(8U))}, {TypeCode::I32}, 0u},
        Case{"run_return"sv, {}, {}, 1871u},
        Case{"run_indirect"sv, {}, {}, 1875u}};
    for (const auto &C : Cases) {
      const auto *Func = CallerInst->findFuncExports(C.Name);
      ASSERT_NE(Func, nullptr) << C.Name;
      ASSERT_TRUE(Func->isCompiledFunction()) << C.Name;
      auto R = ExecEngine.invoke(Func, C.Args, C.ArgTypes);
      ASSERT_TRUE(R) << C.Name;
      ASSERT_EQ(R->size(), 1u) << C.Name;
      EXPECT_EQ((*R)[0].first.get<uint32_t>(), C.Expected) << C.Name;
    }
  }

  // A return_call to an imported compiled function must run in constant space,
  // under the JIT and under the lazy JIT.
  {
    // (module
    //   (type $t (;0;) (func (param i32) (result i32)))
    //   (table (;0;) 1 funcref)
    //   (export "tab" (table 0))
    //   (export "f" (func 0))
    //   (func (;0;) (type $t) (param i32) (result i32)
    //     local.get 0
    //     i32.eqz
    //     if (result i32) ;; label = @1
    //       i32.const 42
    //     else
    //       local.get 0
    //       i32.const 1
    //       i32.sub
    //       i32.const 0
    //       return_call_indirect (type $t)
    //     end
    //   )
    // )
    std::array<WasmEdge::Byte, 77> CalleeWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01,
        0x60, 0x01, 0x7f, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x04, 0x04,
        0x01, 0x70, 0x00, 0x01, 0x07, 0x0b, 0x02, 0x03, 0x74, 0x61, 0x62,
        0x01, 0x00, 0x01, 0x66, 0x00, 0x00, 0x0a, 0x17, 0x01, 0x15, 0x00,
        0x20, 0x00, 0x45, 0x04, 0x7f, 0x41, 0x2a, 0x05, 0x20, 0x00, 0x41,
        0x01, 0x6b, 0x41, 0x00, 0x13, 0x00, 0x00, 0x0b, 0x0b, 0x00, 0x0b,
        0x04, 0x6e, 0x61, 0x6d, 0x65, 0x04, 0x04, 0x01, 0x00, 0x01, 0x74};
    // (module
    //   (type $t (;0;) (func (param i32) (result i32)))
    //   (import "m" "f" (func $f (;0;) (type $t)))
    //   (import "m" "tab" (table (;0;) 1 funcref))
    //   (export "run" (func 2))
    //   (elem (;0;) declare func $g)
    //   (func $g (;1;) (type $t) (param i32) (result i32)
    //     local.get 0
    //     return_call $f
    //   )
    //   (func (;2;) (type $t) (param i32) (result i32)
    //     i32.const 0
    //     ref.func $g
    //     table.set 0
    //     local.get 0
    //     call $g
    //   )
    // )
    std::array<WasmEdge::Byte, 101> CallerWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01, 0x60,
        0x01, 0x7f, 0x01, 0x7f, 0x02, 0x11, 0x02, 0x01, 0x6d, 0x01, 0x66, 0x00,
        0x00, 0x01, 0x6d, 0x03, 0x74, 0x61, 0x62, 0x01, 0x70, 0x00, 0x01, 0x03,
        0x03, 0x02, 0x00, 0x00, 0x07, 0x07, 0x01, 0x03, 0x72, 0x75, 0x6e, 0x00,
        0x02, 0x09, 0x05, 0x01, 0x03, 0x00, 0x01, 0x01, 0x0a, 0x15, 0x02, 0x06,
        0x00, 0x20, 0x00, 0x12, 0x00, 0x0b, 0x0c, 0x00, 0x41, 0x00, 0xd2, 0x01,
        0x26, 0x00, 0x20, 0x00, 0x10, 0x01, 0x0b, 0x00, 0x14, 0x04, 0x6e, 0x61,
        0x6d, 0x65, 0x01, 0x07, 0x02, 0x00, 0x01, 0x66, 0x01, 0x01, 0x67, 0x04,
        0x04, 0x01, 0x00, 0x01, 0x74};
    const std::array<ValVariant, 1> Args{ValVariant(uint32_t(100000U))};
    const std::array<ValType, 1> ArgTypes{ValType(TypeCode::I32)};
    {
      Configure Conf;
      auto CalleeMod = compileToJIT(Conf, CalleeWasm);
      ASSERT_NE(CalleeMod, nullptr);
      auto CallerMod = compileToJIT(Conf, CallerWasm);
      ASSERT_NE(CallerMod, nullptr);

      Executor::Executor ExecEngine(Conf);
      Runtime::StoreManager Store;
      auto CalleeInstOrErr = ExecEngine.registerModule(Store, *CalleeMod, "m");
      ASSERT_TRUE(CalleeInstOrErr);
      auto CalleeInst = std::move(*CalleeInstOrErr);
      auto CallerInstOrErr = ExecEngine.instantiateModule(Store, *CallerMod);
      ASSERT_TRUE(CallerInstOrErr);
      auto CallerInst = std::move(*CallerInstOrErr);

      const auto *Run = CallerInst->findFuncExports("run");
      ASSERT_NE(Run, nullptr);
      ASSERT_TRUE(Run->isCompiledFunction());
      auto R = ExecEngine.invoke(Run, Args, ArgTypes);
      ASSERT_TRUE(R);
      ASSERT_EQ(R->size(), 1u);
      EXPECT_EQ((*R)[0].first.get<uint32_t>(), 42u);
    }
    // The lazy JIT resolves the imported callee through its own symbol cache.
    Subprocess::runWithPendingModules([&] {
      Configure Conf;
      Conf.getRuntimeConfigure().setRunMode(RunMode::LazyJIT);
      VM::VM VM(Conf);
      ASSERT_TRUE(VM.registerModule("m"sv, CalleeWasm));
      ASSERT_TRUE(VM.loadWasm(CallerWasm));
      ASSERT_TRUE(VM.validate());
      ASSERT_TRUE(VM.instantiate());
      auto R = VM.execute("run"sv, Args, ArgTypes);
      ASSERT_TRUE(R);
      ASSERT_EQ(R->size(), 1u);
      EXPECT_EQ((*R)[0].first.get<uint32_t>(), 42u);
    });
  }

  // Two instances of one compiled module, called through call_ref, must each
  // read their own global.
  {
    // (module
    //   (type (;0;) (func (result i32)))
    //   (global $g (;0;) (mut i32) i32.const 0)
    //   (export "g" (global $g))
    //   (export "read" (func $read))
    //   (func $read (;0;) (type 0) (result i32)
    //     global.get $g
    //   )
    // )
    std::array<WasmEdge::Byte, 71> SharedWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
        0x00, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x06, 0x06, 0x01, 0x7f, 0x01,
        0x41, 0x00, 0x0b, 0x07, 0x0c, 0x02, 0x01, 0x67, 0x03, 0x00, 0x04, 0x72,
        0x65, 0x61, 0x64, 0x00, 0x00, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x23, 0x00,
        0x0b, 0x00, 0x14, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x07, 0x01, 0x00,
        0x04, 0x72, 0x65, 0x61, 0x64, 0x07, 0x04, 0x01, 0x00, 0x01, 0x67};
    // (module
    //   (type $t (;0;) (func (result i32)))
    //   (import "inst_a" "read" (func $ra (;0;) (type $t)))
    //   (import "inst_b" "read" (func $rb (;1;) (type $t)))
    //   (export "run" (func $run))
    //   (elem (;0;) declare func $ra $rb)
    //   (func $run (;2;) (type $t) (result i32)
    //     ref.func $ra
    //     call_ref $t
    //     i32.const 1000
    //     i32.mul
    //     ref.func $rb
    //     call_ref $t
    //     i32.add
    //   )
    // )
    std::array<WasmEdge::Byte, 115> CallerWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
        0x00, 0x01, 0x7f, 0x02, 0x1d, 0x02, 0x06, 0x69, 0x6e, 0x73, 0x74, 0x5f,
        0x61, 0x04, 0x72, 0x65, 0x61, 0x64, 0x00, 0x00, 0x06, 0x69, 0x6e, 0x73,
        0x74, 0x5f, 0x62, 0x04, 0x72, 0x65, 0x61, 0x64, 0x00, 0x00, 0x03, 0x02,
        0x01, 0x00, 0x07, 0x07, 0x01, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x02, 0x09,
        0x06, 0x01, 0x03, 0x00, 0x02, 0x00, 0x01, 0x0a, 0x11, 0x01, 0x0f, 0x00,
        0xd2, 0x00, 0x14, 0x00, 0x41, 0xe8, 0x07, 0x6c, 0xd2, 0x01, 0x14, 0x00,
        0x6a, 0x0b, 0x00, 0x1b, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x0e, 0x03,
        0x00, 0x02, 0x72, 0x61, 0x01, 0x02, 0x72, 0x62, 0x02, 0x03, 0x72, 0x75,
        0x6e, 0x04, 0x04, 0x01, 0x00, 0x01, 0x74};

    Configure Conf;

    auto SharedMod = compileToJIT(Conf, SharedWasm);
    ASSERT_NE(SharedMod, nullptr);
    auto CallerMod = compileToJIT(Conf, CallerWasm);
    ASSERT_NE(CallerMod, nullptr);

    Executor::Executor ExecEngine(Conf);
    Runtime::StoreManager Store;

    auto InstAOrErr = ExecEngine.registerModule(Store, *SharedMod, "inst_a");
    ASSERT_TRUE(InstAOrErr);
    auto InstA = std::move(*InstAOrErr);
    auto InstBOrErr = ExecEngine.registerModule(Store, *SharedMod, "inst_b");
    ASSERT_TRUE(InstBOrErr);
    auto InstB = std::move(*InstBOrErr);
    ASSERT_NE(InstA.get(), InstB.get())
        << "registering the same compiled module twice must produce two "
           "distinct instances";

    auto *GlobalA = InstA->findGlobalExports("g");
    ASSERT_NE(GlobalA, nullptr);
    GlobalA->setValue(ValVariant(uint32_t(111U)));
    auto *GlobalB = InstB->findGlobalExports("g");
    ASSERT_NE(GlobalB, nullptr);
    GlobalB->setValue(ValVariant(uint32_t(222U)));

    auto CallerInstOrErr = ExecEngine.instantiateModule(Store, *CallerMod);
    ASSERT_TRUE(CallerInstOrErr);
    auto CallerInst = std::move(*CallerInstOrErr);

    const auto *Run = CallerInst->findFuncExports("run");
    ASSERT_NE(Run, nullptr);
    ASSERT_TRUE(Run->isCompiledFunction());
    auto R = ExecEngine.invoke(Run, {}, {});
    ASSERT_TRUE(R);
    ASSERT_EQ(R->size(), 1u);
    EXPECT_EQ((*R)[0].first.get<uint32_t>(), 111222u)
        << "the two instances of the identical compiled module did not keep "
           "their own global state apart";
  }

  // A host function called by a compiled cross-module callee must see the
  // callee's memory in its CallingFrame.
  {
    // (module
    //   (type $t (;0;) (func (result i32)))
    //   (import "host" "read0" (func $read0 (;0;) (type $t)))
    //   (memory (;0;) 1)
    //   (export "probe" (func $probe))
    //   (func $probe (;1;) (type $t) (result i32)
    //     call $read0
    //   )
    //   (data (;0;) (i32.const 0) "\22\22\22\00")
    // )
    std::array<WasmEdge::Byte, 101> CalleeWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
        0x00, 0x01, 0x7f, 0x02, 0x0e, 0x01, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x05,
        0x72, 0x65, 0x61, 0x64, 0x30, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x05,
        0x03, 0x01, 0x00, 0x01, 0x07, 0x09, 0x01, 0x05, 0x70, 0x72, 0x6f, 0x62,
        0x65, 0x00, 0x01, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x10, 0x00, 0x0b, 0x0b,
        0x0a, 0x01, 0x00, 0x41, 0x00, 0x0b, 0x04, 0x22, 0x22, 0x22, 0x00, 0x00,
        0x1c, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x0f, 0x02, 0x00, 0x05, 0x72,
        0x65, 0x61, 0x64, 0x30, 0x01, 0x05, 0x70, 0x72, 0x6f, 0x62, 0x65, 0x04,
        0x04, 0x01, 0x00, 0x01, 0x74};
    // (module
    //   (type $t (;0;) (func (result i32)))
    //   (import "callee" "probe" (func $probe (;0;) (type $t)))
    //   (memory (;0;) 1)
    //   (export "run" (func $run))
    //   (elem (;0;) declare func $probe)
    //   (func $run (;1;) (type $t) (result i32)
    //     ref.func $probe
    //     call_ref $t
    //   )
    //   (data (;0;) (i32.const 0) "\11\11\11\00")
    // )
    std::array<WasmEdge::Byte, 108> CallerWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
        0x00, 0x01, 0x7f, 0x02, 0x10, 0x01, 0x06, 0x63, 0x61, 0x6c, 0x6c, 0x65,
        0x65, 0x05, 0x70, 0x72, 0x6f, 0x62, 0x65, 0x00, 0x00, 0x03, 0x02, 0x01,
        0x00, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0x07, 0x01, 0x03, 0x72, 0x75,
        0x6e, 0x00, 0x01, 0x09, 0x05, 0x01, 0x03, 0x00, 0x01, 0x00, 0x0a, 0x08,
        0x01, 0x06, 0x00, 0xd2, 0x00, 0x14, 0x00, 0x0b, 0x0b, 0x0a, 0x01, 0x00,
        0x41, 0x00, 0x0b, 0x04, 0x11, 0x11, 0x11, 0x00, 0x00, 0x1a, 0x04, 0x6e,
        0x61, 0x6d, 0x65, 0x01, 0x0d, 0x02, 0x00, 0x05, 0x70, 0x72, 0x6f, 0x62,
        0x65, 0x01, 0x03, 0x72, 0x75, 0x6e, 0x04, 0x04, 0x01, 0x00, 0x01, 0x74};

    Configure Conf;

    auto CalleeMod = compileToJIT(Conf, CalleeWasm);
    ASSERT_NE(CalleeMod, nullptr);
    auto CallerMod = compileToJIT(Conf, CallerWasm);
    ASSERT_NE(CallerMod, nullptr);

    Executor::Executor ExecEngine(Conf);
    Runtime::StoreManager Store;

    CrossModuleHostModule HostMod;
    ASSERT_TRUE(ExecEngine.registerModule(Store, HostMod));

    auto CalleeInstOrErr =
        ExecEngine.registerModule(Store, *CalleeMod, "callee");
    ASSERT_TRUE(CalleeInstOrErr);
    auto CalleeInst = std::move(*CalleeInstOrErr);

    auto CallerInstOrErr = ExecEngine.instantiateModule(Store, *CallerMod);
    ASSERT_TRUE(CallerInstOrErr);
    auto CallerInst = std::move(*CallerInstOrErr);

    const auto *Run = CallerInst->findFuncExports("run");
    ASSERT_NE(Run, nullptr);
    ASSERT_TRUE(Run->isCompiledFunction());
    auto R = ExecEngine.invoke(Run, {}, {});
    ASSERT_TRUE(R);
    ASSERT_EQ(R->size(), 1u);
    EXPECT_EQ((*R)[0].first.get<uint32_t>(), 0x00222222U)
        << "the host function saw the caller's memory instead of the callee's";
  }

  // A cross-module struct.new_default must use the callee's type section, where
  // type 1 differs from the caller's.
  {
    // (module
    //   (type $T (;0;) (struct (field i32)))
    //   (type $S (;1;)
    //     (struct (field $tag (mut i32)) (field $next (ref null $T))))
    //   (type $MkTy (;2;) (func (result (ref $S))))
    //   (export "make" (func $make))
    //   (func $make (;0;) (type $MkTy) (result (ref $S))
    //     struct.new_default $S
    //   )
    // )
    std::array<WasmEdge::Byte, 97> CalleeWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x11, 0x03,
        0x5f, 0x01, 0x7f, 0x00, 0x5f, 0x02, 0x7f, 0x01, 0x63, 0x00, 0x00,
        0x60, 0x00, 0x01, 0x64, 0x01, 0x03, 0x02, 0x01, 0x02, 0x07, 0x08,
        0x01, 0x04, 0x6d, 0x61, 0x6b, 0x65, 0x00, 0x00, 0x0a, 0x07, 0x01,
        0x05, 0x00, 0xfb, 0x01, 0x01, 0x0b, 0x00, 0x2d, 0x04, 0x6e, 0x61,
        0x6d, 0x65, 0x01, 0x07, 0x01, 0x00, 0x04, 0x6d, 0x61, 0x6b, 0x65,
        0x04, 0x0d, 0x03, 0x00, 0x01, 0x54, 0x01, 0x01, 0x53, 0x02, 0x04,
        0x4d, 0x6b, 0x54, 0x79, 0x0a, 0x0e, 0x01, 0x01, 0x02, 0x00, 0x03,
        0x74, 0x61, 0x67, 0x01, 0x04, 0x6e, 0x65, 0x78, 0x74};
    // (module
    //   (type $AFiller (;0;) (func))
    //   (type $Collide (;1;) (struct (field (mut i32)) (field (mut i32))))
    //   (type $T_caller (;2;) (struct (field i32)))
    //   (type $S_caller (;3;)
    //     (struct (field (mut i32)) (field (ref null $T_caller))))
    //   (type $MkTy (;4;) (func (result (ref $S_caller))))
    //   (import "callee" "make" (func $make (;0;) (type $MkTy)))
    //   (table (;0;) 1 funcref)
    //   (export "run" (func $run))
    //   (elem (;0;) (i32.const 0) func $make)
    //   (func $run (;1;) (type $MkTy) (result (ref $S_caller))
    //     i32.const 0
    //     call_indirect (type $MkTy)
    //   )
    // )
    std::array<WasmEdge::Byte, 160> CallerWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x1a, 0x05, 0x60,
        0x00, 0x00, 0x5f, 0x02, 0x7f, 0x01, 0x7f, 0x01, 0x5f, 0x01, 0x7f, 0x00,
        0x5f, 0x02, 0x7f, 0x01, 0x63, 0x02, 0x00, 0x60, 0x00, 0x01, 0x64, 0x03,
        0x02, 0x0f, 0x01, 0x06, 0x63, 0x61, 0x6c, 0x6c, 0x65, 0x65, 0x04, 0x6d,
        0x61, 0x6b, 0x65, 0x00, 0x04, 0x03, 0x02, 0x01, 0x04, 0x04, 0x04, 0x01,
        0x70, 0x00, 0x01, 0x07, 0x07, 0x01, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x01,
        0x09, 0x07, 0x01, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x00, 0x0a, 0x09, 0x01,
        0x07, 0x00, 0x41, 0x00, 0x11, 0x04, 0x00, 0x0b, 0x00, 0x42, 0x04, 0x6e,
        0x61, 0x6d, 0x65, 0x01, 0x0c, 0x02, 0x00, 0x04, 0x6d, 0x61, 0x6b, 0x65,
        0x01, 0x03, 0x72, 0x75, 0x6e, 0x04, 0x2d, 0x05, 0x00, 0x07, 0x41, 0x46,
        0x69, 0x6c, 0x6c, 0x65, 0x72, 0x01, 0x07, 0x43, 0x6f, 0x6c, 0x6c, 0x69,
        0x64, 0x65, 0x02, 0x08, 0x54, 0x5f, 0x63, 0x61, 0x6c, 0x6c, 0x65, 0x72,
        0x03, 0x08, 0x53, 0x5f, 0x63, 0x61, 0x6c, 0x6c, 0x65, 0x72, 0x04, 0x04,
        0x4d, 0x6b, 0x54, 0x79};

    Configure Conf;

    auto CalleeMod = compileToJIT(Conf, CalleeWasm);
    ASSERT_NE(CalleeMod, nullptr);
    auto CallerMod = compileToJIT(Conf, CallerWasm);
    ASSERT_NE(CallerMod, nullptr);

    Executor::Executor ExecEngine(Conf);
    Runtime::StoreManager Store;

    auto CalleeInstOrErr =
        ExecEngine.registerModule(Store, *CalleeMod, "callee");
    ASSERT_TRUE(CalleeInstOrErr);
    auto CalleeInst = std::move(*CalleeInstOrErr);

    auto CallerInstOrErr = ExecEngine.instantiateModule(Store, *CallerMod);
    ASSERT_TRUE(CallerInstOrErr);
    auto CallerInst = std::move(*CallerInstOrErr);

    const auto *Run = CallerInst->findFuncExports("run");
    ASSERT_NE(Run, nullptr);
    ASSERT_TRUE(Run->isCompiledFunction());
    auto R = ExecEngine.invoke(Run, {}, {});
    ASSERT_TRUE(R);
    ASSERT_EQ(R->size(), 1u);

    const auto Ref = (*R)[0].first.get<RefVariant>();
    auto *Heap = Runtime::RefHeap::getGlobal();
    ASSERT_NE(Heap, nullptr);
    const uint64_t Off = Ref.getOffset();
    auto View = Heap->getDataView(Off, Runtime::HeapKind::Struct);
    ASSERT_TRUE(View);
    constexpr uint32_t FieldBase = sizeof(Runtime::HeapHeader);
    const auto *TagBytes = View->getSpan(FieldBase, sizeof(uint32_t));
    ASSERT_NE(TagBytes, nullptr);
    uint32_t Tag;
    std::memcpy(&Tag, TagBytes, sizeof(Tag));
    EXPECT_EQ(Tag, 0u);
    const auto *Header = Runtime::Matcher::getDataHeader(Ref);
    ASSERT_NE(Header, nullptr);
    const auto Layout =
        Runtime::CanonicalTypeTable::getGlobal().getStructLayout(
            Header->TypeId);
    ASSERT_EQ(Layout.FieldPositions.size(), 2u);
    const auto *NextBytes =
        View->getSpan(FieldBase + Layout.FieldPositions[1], sizeof(RefVariant));
    ASSERT_NE(NextBytes, nullptr);
    RefVariant Next;
    std::memcpy(&Next, NextBytes, sizeof(Next));
    EXPECT_TRUE(Next.isNull())
        << "the default-initialized concrete reference field is not null";

    // No module owns the struct.
    CallerInst.reset();
    CalleeInst.reset();
    EXPECT_TRUE(Heap->getDataView(Off, Runtime::HeapKind::Struct));
  }

  // A compiled throw must resolve its tag in the throwing module: tag 1 is $b1
  // in the callee but the caller's own $a1.
  {
    // (module
    //   (type $v (;0;) (func))
    //   (tag $b0 (;0;) (type $v))
    //   (tag $b1 (;1;) (type $v))
    //   (export "throw1" (func $throw1))
    //   (export "b1" (tag 1))
    //   (func $throw1 (;0;) (type $v)
    //     throw $b1
    //   )
    // )
    std::array<WasmEdge::Byte, 85> CalleeWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
        0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x0d, 0x05, 0x02, 0x00,
        0x00, 0x00, 0x00, 0x07, 0x0f, 0x02, 0x06, 0x74, 0x68, 0x72, 0x6f,
        0x77, 0x31, 0x00, 0x00, 0x02, 0x62, 0x31, 0x04, 0x01, 0x0a, 0x06,
        0x01, 0x04, 0x00, 0x08, 0x01, 0x0b, 0x00, 0x21, 0x04, 0x6e, 0x61,
        0x6d, 0x65, 0x01, 0x09, 0x01, 0x00, 0x06, 0x74, 0x68, 0x72, 0x6f,
        0x77, 0x31, 0x04, 0x04, 0x01, 0x00, 0x01, 0x76, 0x0b, 0x09, 0x02,
        0x00, 0x02, 0x62, 0x30, 0x01, 0x02, 0x62, 0x31};
    // (module
    //   (type $v (;0;) (func))
    //   (type (;1;) (func (result i32)))
    //   (import "callee" "b1" (tag $ib1 (;0;) (type $v)))
    //   (import "callee" "throw1" (func $throw1 (;0;) (type $v)))
    //   (tag $a1 (;1;) (type $v))
    //   (export "run" (func 1))
    //   (elem (;0;) declare func $throw1)
    //   (func (;1;) (type 1) (result i32)
    //     block $on_b1
    //       block $on_any
    //         try_table (catch $ib1 $on_b1) (catch_all $on_any) ;; label = @3
    //           ref.func $throw1
    //           call_ref $v
    //         end
    //         i32.const 0
    //         return
    //       end
    //       i32.const 2
    //       return
    //     end
    //     i32.const 1
    //   )
    // )
    std::array<WasmEdge::Byte, 164> CallerWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x60,
        0x00, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x02, 0x1e, 0x02, 0x06, 0x63, 0x61,
        0x6c, 0x6c, 0x65, 0x65, 0x02, 0x62, 0x31, 0x04, 0x00, 0x00, 0x06, 0x63,
        0x61, 0x6c, 0x6c, 0x65, 0x65, 0x06, 0x74, 0x68, 0x72, 0x6f, 0x77, 0x31,
        0x00, 0x00, 0x03, 0x02, 0x01, 0x01, 0x0d, 0x03, 0x01, 0x00, 0x00, 0x07,
        0x07, 0x01, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x01, 0x09, 0x05, 0x01, 0x03,
        0x00, 0x01, 0x00, 0x0a, 0x1f, 0x01, 0x1d, 0x00, 0x02, 0x40, 0x02, 0x40,
        0x1f, 0x40, 0x02, 0x00, 0x00, 0x01, 0x02, 0x00, 0xd2, 0x00, 0x14, 0x00,
        0x0b, 0x41, 0x00, 0x0f, 0x0b, 0x41, 0x02, 0x0f, 0x0b, 0x41, 0x01, 0x0b,
        0x00, 0x36, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x09, 0x01, 0x00, 0x06,
        0x74, 0x68, 0x72, 0x6f, 0x77, 0x31, 0x03, 0x12, 0x01, 0x01, 0x02, 0x00,
        0x05, 0x6f, 0x6e, 0x5f, 0x62, 0x31, 0x01, 0x06, 0x6f, 0x6e, 0x5f, 0x61,
        0x6e, 0x79, 0x04, 0x04, 0x01, 0x00, 0x01, 0x76, 0x0b, 0x0a, 0x02, 0x00,
        0x03, 0x69, 0x62, 0x31, 0x01, 0x02, 0x61, 0x31};

    Configure Conf;

    auto CalleeMod = compileToJIT(Conf, CalleeWasm);
    ASSERT_NE(CalleeMod, nullptr);
    auto CallerMod = compileToJIT(Conf, CallerWasm);
    ASSERT_NE(CallerMod, nullptr);

    Executor::Executor ExecEngine(Conf);
    Runtime::StoreManager Store;

    auto CalleeInstOrErr =
        ExecEngine.registerModule(Store, *CalleeMod, "callee");
    ASSERT_TRUE(CalleeInstOrErr);
    auto CalleeInst = std::move(*CalleeInstOrErr);

    auto CallerInstOrErr = ExecEngine.instantiateModule(Store, *CallerMod);
    ASSERT_TRUE(CallerInstOrErr);
    auto CallerInst = std::move(*CallerInstOrErr);

    const auto *Run = CallerInst->findFuncExports("run");
    ASSERT_NE(Run, nullptr);
    ASSERT_TRUE(Run->isCompiledFunction());
    auto R = ExecEngine.invoke(Run, {}, {});
    ASSERT_TRUE(R);
    ASSERT_EQ(R->size(), 1u);
    EXPECT_EQ((*R)[0].first.get<uint32_t>(), 1u)
        << "the callee's throw did not resolve its tag in the callee's module";
  }

  // The callee's instructions must charge the same gas budget as the caller's,
  // so a limit one below the measured total must fail.
  {
    Configure Conf;
    Conf.getStatisticsConfigure().setCostMeasuring(true);

    auto CalleeMod = compileToJIT(Conf, CrossModuleCalleeWasm);
    ASSERT_NE(CalleeMod, nullptr);
    auto CallerMod = compileToJIT(Conf, CrossModuleCallerWasm);
    ASSERT_NE(CallerMod, nullptr);

    uint64_t FullCost = 0;
    {
      Statistics::Statistics Stat;
      Executor::Executor ExecEngine(Conf, &Stat);
      Runtime::StoreManager Store;

      auto CalleeInstOrErr =
          ExecEngine.registerModule(Store, *CalleeMod, "callee");
      ASSERT_TRUE(CalleeInstOrErr);
      auto CalleeInst = std::move(*CalleeInstOrErr);
      auto CallerInstOrErr = ExecEngine.instantiateModule(Store, *CallerMod);
      ASSERT_TRUE(CallerInstOrErr);
      auto CallerInst = std::move(*CallerInstOrErr);

      const auto *RunDirect = CallerInst->findFuncExports("run_direct");
      ASSERT_NE(RunDirect, nullptr);
      auto R = ExecEngine.invoke(RunDirect, {}, {});
      ASSERT_TRUE(R);
      ASSERT_EQ(R->size(), 1u);
      EXPECT_EQ((*R)[0].first.get<uint32_t>(), 1871u);

      FullCost = Stat.getTotalCost();
      EXPECT_GT(FullCost, 0u)
          << "gas metering did not run across the cross-module call";
    }

    // Executor::Executor() re-seeds the cost limit from its Configure, so set
    // the second run's limit here rather than on the Statistics constructor.
    Conf.getStatisticsConfigure().setCostLimit(FullCost - 1);
    {
      Statistics::Statistics Stat;
      Executor::Executor ExecEngine(Conf, &Stat);
      Runtime::StoreManager Store;

      auto CalleeInstOrErr =
          ExecEngine.registerModule(Store, *CalleeMod, "callee");
      ASSERT_TRUE(CalleeInstOrErr);
      auto CalleeInst = std::move(*CalleeInstOrErr);
      auto CallerInstOrErr = ExecEngine.instantiateModule(Store, *CallerMod);
      ASSERT_TRUE(CallerInstOrErr);
      auto CallerInst = std::move(*CallerInstOrErr);

      const auto *RunDirect = CallerInst->findFuncExports("run_direct");
      ASSERT_NE(RunDirect, nullptr);
      auto R = ExecEngine.invoke(RunDirect, {}, {});
      ASSERT_FALSE(R) << "a cost limit one below the measured cross-module "
                         "total should have been enforced";
      EXPECT_EQ(R.error(), ErrCode::Value::CostLimitExceeded);
    }
  }

  // Cross-module recursion shares one stack budget: 300 round trips exceed
  // 256 KiB though each hop fits.
  {
    // (module
    //   (type $t (;0;) (func (param i64) (result i64)))
    //   (table (;0;) 1 funcref)
    //   (export "tab" (table 0))
    //   (export "g" (func 0))
    //   (func (;0;) (type $t) (param i64) (result i64)
    //     local.get 0
    //     i32.const 0
    //     call_indirect (type $t)
    //   )
    // )
    std::array<WasmEdge::Byte, 65> CalleeWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01,
        0x60, 0x01, 0x7e, 0x01, 0x7e, 0x03, 0x02, 0x01, 0x00, 0x04, 0x04,
        0x01, 0x70, 0x00, 0x01, 0x07, 0x0b, 0x02, 0x03, 0x74, 0x61, 0x62,
        0x01, 0x00, 0x01, 0x67, 0x00, 0x00, 0x0a, 0x0b, 0x01, 0x09, 0x00,
        0x20, 0x00, 0x41, 0x00, 0x11, 0x00, 0x00, 0x0b, 0x00, 0x0b, 0x04,
        0x6e, 0x61, 0x6d, 0x65, 0x04, 0x04, 0x01, 0x00, 0x01, 0x74};
    // (module
    //   (type $t (;0;) (func (param i64) (result i64)))
    //   (import "callee" "g" (func $g (;0;) (type $t)))
    //   (import "callee" "tab" (table (;0;) 1 funcref))
    //   (export "f" (func $f))
    //   (elem (;0;) (i32.const 0) func $f)
    //   (func $f (;1;) (type $t) (param i64) (result i64)
    //     local.get 0
    //     i64.eqz
    //     if (result i64) ;; label = @1
    //       i64.const 0
    //     else
    //       local.get 0
    //       i64.const 1
    //       i64.sub
    //       call $g
    //       i64.const 1
    //       i64.add
    //     end
    //   )
    // )
    std::array<WasmEdge::Byte, 112> CallerWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01, 0x60,
        0x01, 0x7e, 0x01, 0x7e, 0x02, 0x1b, 0x02, 0x06, 0x63, 0x61, 0x6c, 0x6c,
        0x65, 0x65, 0x01, 0x67, 0x00, 0x00, 0x06, 0x63, 0x61, 0x6c, 0x6c, 0x65,
        0x65, 0x03, 0x74, 0x61, 0x62, 0x01, 0x70, 0x00, 0x01, 0x03, 0x02, 0x01,
        0x00, 0x07, 0x05, 0x01, 0x01, 0x66, 0x00, 0x01, 0x09, 0x07, 0x01, 0x00,
        0x41, 0x00, 0x0b, 0x01, 0x01, 0x0a, 0x17, 0x01, 0x15, 0x00, 0x20, 0x00,
        0x50, 0x04, 0x7e, 0x42, 0x00, 0x05, 0x20, 0x00, 0x42, 0x01, 0x7d, 0x10,
        0x00, 0x42, 0x01, 0x7c, 0x0b, 0x0b, 0x00, 0x14, 0x04, 0x6e, 0x61, 0x6d,
        0x65, 0x01, 0x07, 0x02, 0x00, 0x01, 0x67, 0x01, 0x01, 0x66, 0x04, 0x04,
        0x01, 0x00, 0x01, 0x74};

    Configure Conf;
    Conf.getRuntimeConfigure().setMaxStackSize(UINT64_C(256) << 10);

    auto CalleeMod = compileToJIT(Conf, CalleeWasm);
    ASSERT_NE(CalleeMod, nullptr);
    auto CallerMod = compileToJIT(Conf, CallerWasm);
    ASSERT_NE(CallerMod, nullptr);

    Executor::Executor ExecEngine(Conf);
    Runtime::StoreManager Store;

    auto CalleeInstOrErr =
        ExecEngine.registerModule(Store, *CalleeMod, "callee");
    ASSERT_TRUE(CalleeInstOrErr);
    auto CalleeInst = std::move(*CalleeInstOrErr);

    auto CallerInstOrErr = ExecEngine.instantiateModule(Store, *CallerMod);
    ASSERT_TRUE(CallerInstOrErr);
    auto CallerInst = std::move(*CallerInstOrErr);

    const auto *F = CallerInst->findFuncExports("f");
    ASSERT_NE(F, nullptr);
    ASSERT_TRUE(F->isCompiledFunction());

    const std::array<ValType, 1> ArgTypes{ValType(TypeCode::I64)};
    const std::array<ValVariant, 1> ShallowArgs{ValVariant(UINT64_C(5))};
    auto Shallow = ExecEngine.invoke(F, ShallowArgs, ArgTypes);
    ASSERT_TRUE(Shallow);
    EXPECT_EQ((*Shallow)[0].first.get<uint64_t>(), UINT64_C(5));

    const std::array<ValVariant, 1> DeepArgs{ValVariant(UINT64_C(300))};
    auto Deep = ExecEngine.invoke(F, DeepArgs, ArgTypes);
    ASSERT_FALSE(Deep);
    EXPECT_EQ(Deep.error(), ErrCode::Value::CallStackExhausted);
  }

  // A cross-module interpreter stack trace must attribute each frame to its own
  // module, not to the top (callee) module.
  {
    // (module
    //   (type (;0;) (func (result i32)))
    //   (export "f" (func $f))
    //   (func $g (;0;) (type 0) (result i32)
    //     unreachable
    //   )
    //   (func $f (;1;) (type 0) (result i32)
    //     call $g
    //   )
    // )
    std::array<WasmEdge::Byte, 55> CalleeWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01,
        0x60, 0x00, 0x01, 0x7f, 0x03, 0x03, 0x02, 0x00, 0x00, 0x07, 0x05,
        0x01, 0x01, 0x66, 0x00, 0x01, 0x0a, 0x0a, 0x02, 0x03, 0x00, 0x00,
        0x0b, 0x04, 0x00, 0x10, 0x00, 0x0b, 0x00, 0x0e, 0x04, 0x6e, 0x61,
        0x6d, 0x65, 0x01, 0x07, 0x02, 0x00, 0x01, 0x67, 0x01, 0x01, 0x66};
    // (module
    //   (type (;0;) (func (result i32)))
    //   (import "trapper2" "f" (func $f (;0;) (type 0)))
    //   (export "run" (func 1))
    //   (func (;1;) (type 0) (result i32)
    //     call $f
    //   )
    // )
    std::array<WasmEdge::Byte, 65> CallerWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01,
        0x60, 0x00, 0x01, 0x7f, 0x02, 0x0e, 0x01, 0x08, 0x74, 0x72, 0x61,
        0x70, 0x70, 0x65, 0x72, 0x32, 0x01, 0x66, 0x00, 0x00, 0x03, 0x02,
        0x01, 0x00, 0x07, 0x07, 0x01, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x01,
        0x0a, 0x06, 0x01, 0x04, 0x00, 0x10, 0x00, 0x0b, 0x00, 0x0b, 0x04,
        0x6e, 0x61, 0x6d, 0x65, 0x01, 0x04, 0x01, 0x00, 0x01, 0x66};

    Configure Conf;

    // Parsed and validated without compiling, so both run interpreted.
    Loader::Loader LoaderEngine(Conf);
    Validator::Validator ValidatorEngine(Conf);
    auto CalleeModOrErr = LoaderEngine.parseModule(CalleeWasm);
    ASSERT_TRUE(CalleeModOrErr);
    std::shared_ptr<AST::Module> CalleeMod{std::move(*CalleeModOrErr)};
    ASSERT_TRUE(ValidatorEngine.validate(*CalleeMod));
    auto CallerModOrErr = LoaderEngine.parseModule(CallerWasm);
    ASSERT_TRUE(CallerModOrErr);
    std::shared_ptr<AST::Module> CallerMod{std::move(*CallerModOrErr)};
    ASSERT_TRUE(ValidatorEngine.validate(*CallerMod));

    Executor::Executor ExecEngine(Conf);
    Runtime::StoreManager Store;

    auto CalleeInstOrErr =
        ExecEngine.registerModule(Store, *CalleeMod, "trapper2");
    ASSERT_TRUE(CalleeInstOrErr);
    auto CalleeInst = std::move(*CalleeInstOrErr);

    auto CallerInstOrErr = ExecEngine.instantiateModule(Store, *CallerMod);
    ASSERT_TRUE(CallerInstOrErr);
    auto CallerInst = std::move(*CallerInstOrErr);

    const auto *Run = CallerInst->findFuncExports("run");
    ASSERT_NE(Run, nullptr);

    auto R = ExecEngine.invoke(Run, {}, {});
    ASSERT_FALSE(R);

    auto Trace = Executor::Executor::getRecordedStackTrace();
    bool SawCaller = false;
    bool SawCallee = false;
    for (const auto &E : Trace) {
      if (E.Module == CallerInst.get()) {
        SawCaller = true;
      }
      if (E.Module == CalleeInst.get()) {
        SawCallee = true;
      }
    }
    EXPECT_TRUE(SawCaller)
        << "cross-module interpreter frame was not attributed "
           "to the caller module";
    EXPECT_TRUE(SawCallee);
  }
}

// A trap in a frameless cross-module compiled callee has no shadow record. Its
// trace names no module that no executor frame keeps alive, so not the callee,
// and its program counter is not attributed to the caller.
TEST(LLVMRegressionTest, CrossModuleFramelessTrapAttribution) {
  // (module
  //   (type (;0;) (func (result i32)))
  //   (export "boom" (func 0))
  //   (func (;0;) (type 0) (result i32)
  //     unreachable
  //   )
  // )
  std::array<WasmEdge::Byte, 36> CalleeWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
      0x00, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x07, 0x08, 0x01, 0x04, 0x62,
      0x6f, 0x6f, 0x6d, 0x00, 0x00, 0x0a, 0x05, 0x01, 0x03, 0x00, 0x00, 0x0b};
  // (module
  //   (type $t (;0;) (func (result i32)))
  //   (import "trapper" "boom" (func $boom (;0;) (type $t)))
  //   (table (;0;) 1 funcref)
  //   (export "run" (func 1))
  //   (elem (;0;) (i32.const 0) func $boom)
  //   (func (;1;) (type $t) (result i32)
  //     i32.const 0
  //     call_indirect (type $t)
  //   )
  // )
  std::array<WasmEdge::Byte, 94> CallerWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
      0x00, 0x01, 0x7f, 0x02, 0x10, 0x01, 0x07, 0x74, 0x72, 0x61, 0x70, 0x70,
      0x65, 0x72, 0x04, 0x62, 0x6f, 0x6f, 0x6d, 0x00, 0x00, 0x03, 0x02, 0x01,
      0x00, 0x04, 0x04, 0x01, 0x70, 0x00, 0x01, 0x07, 0x07, 0x01, 0x03, 0x72,
      0x75, 0x6e, 0x00, 0x01, 0x09, 0x07, 0x01, 0x00, 0x41, 0x00, 0x0b, 0x01,
      0x00, 0x0a, 0x09, 0x01, 0x07, 0x00, 0x41, 0x00, 0x11, 0x00, 0x00, 0x0b,
      0x00, 0x14, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x07, 0x01, 0x00, 0x04,
      0x62, 0x6f, 0x6f, 0x6d, 0x04, 0x04, 0x01, 0x00, 0x01, 0x74};

  Configure Conf;

  auto CalleeMod = compileToJIT(Conf, CalleeWasm);
  ASSERT_NE(CalleeMod, nullptr);
  auto CallerMod = compileToJIT(Conf, CallerWasm);
  ASSERT_NE(CallerMod, nullptr);

  Executor::Executor ExecEngine(Conf);
  Runtime::StoreManager Store;

  auto CalleeInstOrErr =
      ExecEngine.registerModule(Store, *CalleeMod, "trapper");
  ASSERT_TRUE(CalleeInstOrErr);
  auto CalleeInst = std::move(*CalleeInstOrErr);
  const auto *Boom = CalleeInst->findFuncExports("boom");
  ASSERT_NE(Boom, nullptr);
  ASSERT_TRUE(Boom->isCompiledFunction());

  auto CallerInstOrErr = ExecEngine.instantiateModule(Store, *CallerMod);
  ASSERT_TRUE(CallerInstOrErr);
  auto CallerInst = std::move(*CallerInstOrErr);

  const auto *Run = CallerInst->findFuncExports("run");
  ASSERT_NE(Run, nullptr);
  ASSERT_TRUE(Run->isCompiledFunction());

  auto R = ExecEngine.invoke(Run, {}, {});
  ASSERT_FALSE(R);

  const auto &Diagnostics = getDispatch()->Diagnostics;
  if (Diagnostics.PC == 0) {
    // Walking a compiled frame needs unwind information that the generated
    // code registers only on some platforms.
    GTEST_SKIP() << "no compiled frame was walkable on this platform";
  }
  EXPECT_TRUE(Runtime::getSharedState().CodeRanges.contains(Diagnostics.PC));
  EXPECT_FALSE(Diagnostics.PCOnly);
  EXPECT_EQ(Diagnostics.Count, 0U);
  const auto Trace = Executor::Executor::getRecordedStackTrace();
  ASSERT_FALSE(Trace.empty());
  EXPECT_EQ(Trace[0].Module, nullptr);
  for (const auto &E : Trace) {
    EXPECT_NE(E.Module, CalleeInst.get());
  }
}

#if WASMEDGE_OS_LINUX || WASMEDGE_OS_MACOS
TEST(LLVMRegressionTest, StackTraceSkipsForeignFrames) {
  // Test the frames of a stack trace of compiled code.
  //
  //   1.  A return address in a function names the function.
  //   2.  An address in the C library or in a wrapper names no function.
  //   3.  A trap names no function that did not run.

  // (module
  //   (type (;0;) (func))
  //   (export "trap" (func 0))
  //   (export "idle" (func 1))
  //   (func (;0;) (type 0)
  //     unreachable
  //   )
  //   (func (;1;) (type 0))
  // )
  std::array<WasmEdge::Byte, 46> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
      0x00, 0x00, 0x03, 0x03, 0x02, 0x00, 0x00, 0x07, 0x0f, 0x02, 0x04, 0x74,
      0x72, 0x61, 0x70, 0x00, 0x00, 0x04, 0x69, 0x64, 0x6c, 0x65, 0x00, 0x01,
      0x0a, 0x08, 0x02, 0x03, 0x00, 0x00, 0x0b, 0x02, 0x00, 0x0b};

  Configure Conf;
  auto Mod = compileToJIT(Conf, Wasm);
  ASSERT_NE(Mod, nullptr);

  Executor::Executor ExecEngine(Conf);
  Runtime::StoreManager Store;
  auto InstOrErr = ExecEngine.instantiateModule(Store, *Mod);
  ASSERT_TRUE(InstOrErr);
  auto Inst = std::move(*InstOrErr);
  const auto *Trap = Inst->findFuncExports("trap");
  ASSERT_NE(Trap, nullptr);
  ASSERT_TRUE(Trap->isCompiledFunction());

  Runtime::StackManager Stack;
  Stack.pushFrame(Inst.get(), AST::Instruction());
  std::array<StackTraceEntry, 1> Buffer;
  const auto NameOf = [&](const void *Address, uintptr_t Offset = 0) {
    DiagnosticBuffer Diagnostics{};
    Diagnostics.PC = reinterpret_cast<uintptr_t>(Address) + Offset;
    const auto Trace = compiledStackTrace(Stack, Diagnostics, Buffer);
    EXPECT_EQ(Trace.size(), 1U);
    return Buffer[0];
  };

  // Return address in a function.
  {
    const auto Entry =
        NameOf(reinterpret_cast<const void *>(Trap->loadCompiled()), 1);
    EXPECT_EQ(Entry.Module, Inst.get());
    EXPECT_EQ(Entry.FuncIndex, 0U);
  }

  // Address in the C library, or in a wrapper of the compiled code.
  {
    const void *const Abort = dlsym(RTLD_DEFAULT, "abort");
    ASSERT_NE(Abort, nullptr);
    EXPECT_EQ(NameOf(Abort).Module, nullptr);
    const auto Wrapper = Trap->getFuncType().getSymbol().get();
    EXPECT_EQ(NameOf(reinterpret_cast<const void *>(Wrapper), 1).Module,
              nullptr);
  }

  // Trap in the function "trap".
  {
    ASSERT_FALSE(ExecEngine.invoke(Trap, {}, {}));
    for (const auto &Entry : Executor::Executor::getRecordedStackTrace()) {
      EXPECT_EQ(Entry.FuncIndex, 0U);
    }
  }
}
#endif

TEST(LLVMRegressionTest, TmpValuesLoopKeepsNativeStackFlat) {
  // Temporaries of runtime calls in a loop must not grow the native stack per
  // iteration (issue #4636); calls to the interpreted callee take the fallback.
  // (module
  //   (func (export "one") (result i32) (i32.const 1)))
  std::array<WasmEdge::Byte, 36> CalleeWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
      0x00, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x07, 0x07, 0x01, 0x03, 0x6f,
      0x6e, 0x65, 0x00, 0x00, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x41, 0x01, 0x0b};

  // (module
  //   (type $s (struct (field (mut i32)) (field (mut i64))))
  //   (type $a (array (mut i32)))
  //   (type $v (func (result i32)))
  //   (import "callee" "one" (func $one (type $v)))
  //   (table 1 funcref) (elem (i32.const 0) func $one) (elem declare func $one)
  //   (tag $e (param i32))
  //   (func (export "run") (param $n i32) (result i32)
  //     (local $i i32) (local $sum i32)
  //     (local $o (ref null $s)) (local $arr (ref null $a))
  //     (loop $l
  //       (local.set $o (struct.new $s (i32.const 0) (i64.const 0)))
  //       (struct.set $s 0 (local.get $o) (i32.const 1))
  //       (local.set $sum (i32.add (local.get $sum)
  //         (struct.get $s 0 (local.get $o))))
  //       (local.set $arr (array.new_fixed $a 2 (i32.const 0) (i32.const 0)))
  //       (array.set $a (local.get $arr) (i32.const 0) (i32.const 1))
  //       (array.fill $a (local.get $arr) (i32.const 1) (i32.const 1)
  //         (i32.const 1))
  //       (local.set $sum (i32.add (local.get $sum)
  //         (array.get $a (local.get $arr) (i32.const 1))))
  //       (drop (array.new $a (i32.const 0) (i32.const 1)))
  //       (local.set $sum (i32.add (local.get $sum)
  //         (block $h (result i32)
  //           (try_table (catch $e $h) (throw $e (i32.const 1)))
  //           (i32.const 0))))
  //       (local.set $sum (i32.add (local.get $sum)
  //         (call_indirect (type $v) (i32.const 0))))
  //       (local.set $sum (i32.add (local.get $sum)
  //         (call_ref $v (ref.func $one))))
  //       (br_if $l (i32.lt_u
  //         (local.tee $i (i32.add (local.get $i) (i32.const 1)))
  //         (local.get $n))))
  //     (local.get $sum)))
  std::array<WasmEdge::Byte, 237> CallerWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x17, 0x05, 0x5f,
      0x02, 0x7f, 0x01, 0x7e, 0x01, 0x5e, 0x7f, 0x01, 0x60, 0x00, 0x01, 0x7f,
      0x60, 0x01, 0x7f, 0x00, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x02, 0x0e, 0x01,
      0x06, 0x63, 0x61, 0x6c, 0x6c, 0x65, 0x65, 0x03, 0x6f, 0x6e, 0x65, 0x00,
      0x02, 0x03, 0x02, 0x01, 0x04, 0x04, 0x04, 0x01, 0x70, 0x00, 0x01, 0x0d,
      0x03, 0x01, 0x00, 0x03, 0x07, 0x07, 0x01, 0x03, 0x72, 0x75, 0x6e, 0x00,
      0x01, 0x09, 0x0b, 0x02, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x00, 0x03, 0x00,
      0x01, 0x00, 0x0a, 0x94, 0x01, 0x01, 0x91, 0x01, 0x03, 0x02, 0x7f, 0x01,
      0x63, 0x00, 0x01, 0x63, 0x01, 0x03, 0x40, 0x41, 0x00, 0x42, 0x00, 0xfb,
      0x00, 0x00, 0x21, 0x03, 0x20, 0x03, 0x41, 0x01, 0xfb, 0x05, 0x00, 0x00,
      0x20, 0x02, 0x20, 0x03, 0xfb, 0x02, 0x00, 0x00, 0x6a, 0x21, 0x02, 0x41,
      0x00, 0x41, 0x00, 0xfb, 0x08, 0x01, 0x02, 0x21, 0x04, 0x20, 0x04, 0x41,
      0x00, 0x41, 0x01, 0xfb, 0x0e, 0x01, 0x20, 0x04, 0x41, 0x01, 0x41, 0x01,
      0x41, 0x01, 0xfb, 0x10, 0x01, 0x20, 0x02, 0x20, 0x04, 0x41, 0x01, 0xfb,
      0x0b, 0x01, 0x6a, 0x21, 0x02, 0x41, 0x00, 0x41, 0x01, 0xfb, 0x06, 0x01,
      0x1a, 0x20, 0x02, 0x02, 0x7f, 0x1f, 0x40, 0x01, 0x00, 0x00, 0x00, 0x41,
      0x01, 0x08, 0x00, 0x0b, 0x41, 0x00, 0x0b, 0x6a, 0x21, 0x02, 0x20, 0x02,
      0x41, 0x00, 0x11, 0x02, 0x00, 0x6a, 0x21, 0x02, 0x20, 0x02, 0xd2, 0x00,
      0x14, 0x02, 0x6a, 0x21, 0x02, 0x20, 0x01, 0x41, 0x01, 0x6a, 0x22, 0x01,
      0x20, 0x00, 0x49, 0x0d, 0x00, 0x0b, 0x20, 0x02, 0x0b};

  Configure Conf;
  // The callee is parsed and validated without compiling, so it runs
  // interpreted.
  Loader::Loader LoaderEngine(Conf);
  Validator::Validator ValidatorEngine(Conf);
  auto CalleeModOrErr = LoaderEngine.parseModule(CalleeWasm);
  ASSERT_TRUE(CalleeModOrErr);
  std::shared_ptr<AST::Module> CalleeMod{std::move(*CalleeModOrErr)};
  ASSERT_TRUE(ValidatorEngine.validate(*CalleeMod));
  auto CallerMod = compileToJIT(Conf, CallerWasm);
  ASSERT_NE(CallerMod, nullptr);

  Executor::Executor ExecEngine(Conf);
  Runtime::StoreManager Store;
  auto CalleeInstOrErr = ExecEngine.registerModule(Store, *CalleeMod, "callee");
  ASSERT_TRUE(CalleeInstOrErr);
  auto CalleeInst = std::move(*CalleeInstOrErr);
  auto CallerInstOrErr = ExecEngine.instantiateModule(Store, *CallerMod);
  ASSERT_TRUE(CallerInstOrErr);
  auto CallerInst = std::move(*CallerInstOrErr);

  const auto *Run = CallerInst->findFuncExports("run");
  ASSERT_NE(Run, nullptr);
  ASSERT_TRUE(Run->isCompiledFunction());

  // A leak of 240 bytes per iteration would need 24 MB of stack.
  const std::array<ValVariant, 1> Args{ValVariant(uint32_t(100000U))};
  const std::array<ValType, 1> ArgTypes{ValType(TypeCode::I32)};
  auto R = ExecEngine.invoke(Run, Args, ArgTypes);
  ASSERT_TRUE(R);
  ASSERT_EQ(R->size(), 1u);
  EXPECT_EQ((*R)[0].first.get<uint32_t>(), 500000u);
}

TEST(LLVMRegressionTest, MultiValueTailCall) {
  // Test multi-value tail calls.
  //
  //   1. Tail calls and ordinary calls return nine values of each type.
  //   2. Indirect and reference calls preserve all three traps.
  //   3. Calls to compiled and interpreted imports return nine values.

  // (module
  //   (type $t
  //     (func (param i32)
  //       (result i64 i64 i64 i64 i64 i64 i64 i64 i64)))
  //   (table 2 funcref)
  //   (elem (i32.const 0) func $indirect)
  //   (elem declare func $ref)
  //   (func $base (type $t)
  //     (i64.const 1)
  //     (i64.const 2)
  //     (i64.const 3)
  //     (i64.const 4)
  //     (i64.const 5)
  //     (i64.const 6)
  //     (i64.const 7)
  //     (i64.const 8)
  //     (i64.const 9))
  //   (func $direct (export "tail_direct") (type $t)
  //     (if
  //       (result i64 i64 i64 i64 i64 i64 i64 i64 i64)
  //       (i32.eqz (local.get 0))
  //       (then (call $base (local.get 0)))
  //       (else
  //         (return_call $direct (i32.sub (local.get 0) (i32.const 1))))))
  //   (func $indirect (export "tail_indirect") (type $t)
  //     (if
  //       (result i64 i64 i64 i64 i64 i64 i64 i64 i64)
  //       (i32.eqz (local.get 0))
  //       (then (call $base (local.get 0)))
  //       (else
  //         (return_call_indirect (type $t)
  //           (i32.sub (local.get 0) (i32.const 1))
  //           (i32.const 0)))))
  //   (func $ref (export "tail_ref") (type $t)
  //     (if
  //       (result i64 i64 i64 i64 i64 i64 i64 i64 i64)
  //       (i32.eqz (local.get 0))
  //       (then (call $base (local.get 0)))
  //       (else
  //         (return_call_ref $t
  //           (i32.sub (local.get 0) (i32.const 1))
  //           (ref.func $ref)))))
  //   (func (export "run_direct") (type $t)
  //     (call $direct (local.get 0))
  //     drop
  //     (i64.const 99))
  //   (func (export "run_indirect") (type $t)
  //     (call_indirect (type $t) (local.get 0) (i32.const 0))
  //     drop
  //     (i64.const 99))
  //   (func (export "run_ref") (type $t)
  //     (call_ref $t (local.get 0) (ref.func $ref))
  //     drop
  //     (i64.const 99))
  //   (func (export "null_indirect") (type $t)
  //     (return_call_indirect (type $t)
  //       (local.get 0)
  //       (i32.const 1)))
  //   (func (export "oob") (type $t)
  //     (return_call_indirect (type $t)
  //       (local.get 0)
  //       (i32.const 2)))
  //   (func (export "null_ref") (type $t)
  //     (return_call_ref $t (local.get 0) (ref.null $t))))
  const std::array<Byte, 388> MultiValueI64Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x1a, 0x02, 0x60,
      0x01, 0x7f, 0x09, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e,
      0x60, 0x00, 0x09, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e,
      0x03, 0x0b, 0x0a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x04, 0x04, 0x01, 0x70, 0x00, 0x02, 0x07, 0x71, 0x09, 0x0b, 0x74,
      0x61, 0x69, 0x6c, 0x5f, 0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x00, 0x01,
      0x0d, 0x74, 0x61, 0x69, 0x6c, 0x5f, 0x69, 0x6e, 0x64, 0x69, 0x72, 0x65,
      0x63, 0x74, 0x00, 0x02, 0x08, 0x74, 0x61, 0x69, 0x6c, 0x5f, 0x72, 0x65,
      0x66, 0x00, 0x03, 0x0a, 0x72, 0x75, 0x6e, 0x5f, 0x64, 0x69, 0x72, 0x65,
      0x63, 0x74, 0x00, 0x04, 0x0c, 0x72, 0x75, 0x6e, 0x5f, 0x69, 0x6e, 0x64,
      0x69, 0x72, 0x65, 0x63, 0x74, 0x00, 0x05, 0x07, 0x72, 0x75, 0x6e, 0x5f,
      0x72, 0x65, 0x66, 0x00, 0x06, 0x0d, 0x6e, 0x75, 0x6c, 0x6c, 0x5f, 0x69,
      0x6e, 0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x00, 0x07, 0x03, 0x6f, 0x6f,
      0x62, 0x00, 0x08, 0x08, 0x6e, 0x75, 0x6c, 0x6c, 0x5f, 0x72, 0x65, 0x66,
      0x00, 0x09, 0x09, 0x0b, 0x02, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x02, 0x03,
      0x00, 0x01, 0x03, 0x0a, 0x9d, 0x01, 0x0a, 0x14, 0x00, 0x42, 0x01, 0x42,
      0x02, 0x42, 0x03, 0x42, 0x04, 0x42, 0x05, 0x42, 0x06, 0x42, 0x07, 0x42,
      0x08, 0x42, 0x09, 0x0b, 0x14, 0x00, 0x20, 0x00, 0x45, 0x04, 0x01, 0x20,
      0x00, 0x10, 0x00, 0x05, 0x20, 0x00, 0x41, 0x01, 0x6b, 0x12, 0x01, 0x0b,
      0x0b, 0x17, 0x00, 0x20, 0x00, 0x45, 0x04, 0x01, 0x20, 0x00, 0x10, 0x00,
      0x05, 0x20, 0x00, 0x41, 0x01, 0x6b, 0x41, 0x00, 0x13, 0x00, 0x00, 0x0b,
      0x0b, 0x16, 0x00, 0x20, 0x00, 0x45, 0x04, 0x01, 0x20, 0x00, 0x10, 0x00,
      0x05, 0x20, 0x00, 0x41, 0x01, 0x6b, 0xd2, 0x03, 0x15, 0x00, 0x0b, 0x0b,
      0x0a, 0x00, 0x20, 0x00, 0x10, 0x01, 0x1a, 0x42, 0xe3, 0x00, 0x0b, 0x0d,
      0x00, 0x20, 0x00, 0x41, 0x00, 0x11, 0x00, 0x00, 0x1a, 0x42, 0xe3, 0x00,
      0x0b, 0x0c, 0x00, 0x20, 0x00, 0xd2, 0x03, 0x14, 0x00, 0x1a, 0x42, 0xe3,
      0x00, 0x0b, 0x09, 0x00, 0x20, 0x00, 0x41, 0x01, 0x13, 0x00, 0x00, 0x0b,
      0x09, 0x00, 0x20, 0x00, 0x41, 0x02, 0x13, 0x00, 0x00, 0x0b, 0x08, 0x00,
      0x20, 0x00, 0xd0, 0x00, 0x15, 0x00, 0x0b, 0x00, 0x2b, 0x04, 0x6e, 0x61,
      0x6d, 0x65, 0x01, 0x1e, 0x04, 0x00, 0x04, 0x62, 0x61, 0x73, 0x65, 0x01,
      0x06, 0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x02, 0x08, 0x69, 0x6e, 0x64,
      0x69, 0x72, 0x65, 0x63, 0x74, 0x03, 0x03, 0x72, 0x65, 0x66, 0x04, 0x04,
      0x01, 0x00, 0x01, 0x74};

  // (module
  //   (type $t
  //     (func (param i32)
  //       (result f64 f64 f64 f64 f64 f64 f64 f64 f64)))
  //   (table 2 funcref)
  //   (elem (i32.const 0) func $indirect)
  //   (elem declare func $ref)
  //   (func $base (type $t)
  //     (f64.const 1)
  //     (f64.const 2)
  //     (f64.const 3)
  //     (f64.const 4)
  //     (f64.const 5)
  //     (f64.const 6)
  //     (f64.const 7)
  //     (f64.const 8)
  //     (f64.const 9))
  //   (func $direct (export "tail_direct") (type $t)
  //     (if
  //       (result f64 f64 f64 f64 f64 f64 f64 f64 f64)
  //       (i32.eqz (local.get 0))
  //       (then (call $base (local.get 0)))
  //       (else
  //         (return_call $direct (i32.sub (local.get 0) (i32.const 1))))))
  //   (func $indirect (export "tail_indirect") (type $t)
  //     (if
  //       (result f64 f64 f64 f64 f64 f64 f64 f64 f64)
  //       (i32.eqz (local.get 0))
  //       (then (call $base (local.get 0)))
  //       (else
  //         (return_call_indirect (type $t)
  //           (i32.sub (local.get 0) (i32.const 1))
  //           (i32.const 0)))))
  //   (func $ref (export "tail_ref") (type $t)
  //     (if
  //       (result f64 f64 f64 f64 f64 f64 f64 f64 f64)
  //       (i32.eqz (local.get 0))
  //       (then (call $base (local.get 0)))
  //       (else
  //         (return_call_ref $t
  //           (i32.sub (local.get 0) (i32.const 1))
  //           (ref.func $ref)))))
  //   (func (export "run_direct") (type $t)
  //     (call $direct (local.get 0))
  //     drop
  //     (f64.const 99))
  //   (func (export "run_indirect") (type $t)
  //     (call_indirect (type $t) (local.get 0) (i32.const 0))
  //     drop
  //     (f64.const 99))
  //   (func (export "run_ref") (type $t)
  //     (call_ref $t (local.get 0) (ref.func $ref))
  //     drop
  //     (f64.const 99))
  //   (func (export "null_indirect") (type $t)
  //     (return_call_indirect (type $t)
  //       (local.get 0)
  //       (i32.const 1)))
  //   (func (export "oob") (type $t)
  //     (return_call_indirect (type $t)
  //       (local.get 0)
  //       (i32.const 2)))
  //   (func (export "null_ref") (type $t)
  //     (return_call_ref $t (local.get 0) (ref.null $t))))
  const std::array<Byte, 469> MultiValueF64Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x1a, 0x02, 0x60,
      0x01, 0x7f, 0x09, 0x7c, 0x7c, 0x7c, 0x7c, 0x7c, 0x7c, 0x7c, 0x7c, 0x7c,
      0x60, 0x00, 0x09, 0x7c, 0x7c, 0x7c, 0x7c, 0x7c, 0x7c, 0x7c, 0x7c, 0x7c,
      0x03, 0x0b, 0x0a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x04, 0x04, 0x01, 0x70, 0x00, 0x02, 0x07, 0x71, 0x09, 0x0b, 0x74,
      0x61, 0x69, 0x6c, 0x5f, 0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x00, 0x01,
      0x0d, 0x74, 0x61, 0x69, 0x6c, 0x5f, 0x69, 0x6e, 0x64, 0x69, 0x72, 0x65,
      0x63, 0x74, 0x00, 0x02, 0x08, 0x74, 0x61, 0x69, 0x6c, 0x5f, 0x72, 0x65,
      0x66, 0x00, 0x03, 0x0a, 0x72, 0x75, 0x6e, 0x5f, 0x64, 0x69, 0x72, 0x65,
      0x63, 0x74, 0x00, 0x04, 0x0c, 0x72, 0x75, 0x6e, 0x5f, 0x69, 0x6e, 0x64,
      0x69, 0x72, 0x65, 0x63, 0x74, 0x00, 0x05, 0x07, 0x72, 0x75, 0x6e, 0x5f,
      0x72, 0x65, 0x66, 0x00, 0x06, 0x0d, 0x6e, 0x75, 0x6c, 0x6c, 0x5f, 0x69,
      0x6e, 0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x00, 0x07, 0x03, 0x6f, 0x6f,
      0x62, 0x00, 0x08, 0x08, 0x6e, 0x75, 0x6c, 0x6c, 0x5f, 0x72, 0x65, 0x66,
      0x00, 0x09, 0x09, 0x0b, 0x02, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x02, 0x03,
      0x00, 0x01, 0x03, 0x0a, 0xee, 0x01, 0x0a, 0x53, 0x00, 0x44, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0xf0, 0x3f, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x40, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x40,
      0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x40, 0x44, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x14, 0x40, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x18, 0x40, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1c, 0x40,
      0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x40, 0x44, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x22, 0x40, 0x0b, 0x14, 0x00, 0x20, 0x00, 0x45,
      0x04, 0x01, 0x20, 0x00, 0x10, 0x00, 0x05, 0x20, 0x00, 0x41, 0x01, 0x6b,
      0x12, 0x01, 0x0b, 0x0b, 0x17, 0x00, 0x20, 0x00, 0x45, 0x04, 0x01, 0x20,
      0x00, 0x10, 0x00, 0x05, 0x20, 0x00, 0x41, 0x01, 0x6b, 0x41, 0x00, 0x13,
      0x00, 0x00, 0x0b, 0x0b, 0x16, 0x00, 0x20, 0x00, 0x45, 0x04, 0x01, 0x20,
      0x00, 0x10, 0x00, 0x05, 0x20, 0x00, 0x41, 0x01, 0x6b, 0xd2, 0x03, 0x15,
      0x00, 0x0b, 0x0b, 0x10, 0x00, 0x20, 0x00, 0x10, 0x01, 0x1a, 0x44, 0x00,
      0x00, 0x00, 0x00, 0x00, 0xc0, 0x58, 0x40, 0x0b, 0x13, 0x00, 0x20, 0x00,
      0x41, 0x00, 0x11, 0x00, 0x00, 0x1a, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00,
      0xc0, 0x58, 0x40, 0x0b, 0x12, 0x00, 0x20, 0x00, 0xd2, 0x03, 0x14, 0x00,
      0x1a, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc0, 0x58, 0x40, 0x0b, 0x09,
      0x00, 0x20, 0x00, 0x41, 0x01, 0x13, 0x00, 0x00, 0x0b, 0x09, 0x00, 0x20,
      0x00, 0x41, 0x02, 0x13, 0x00, 0x00, 0x0b, 0x08, 0x00, 0x20, 0x00, 0xd0,
      0x00, 0x15, 0x00, 0x0b, 0x00, 0x2b, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x01,
      0x1e, 0x04, 0x00, 0x04, 0x62, 0x61, 0x73, 0x65, 0x01, 0x06, 0x64, 0x69,
      0x72, 0x65, 0x63, 0x74, 0x02, 0x08, 0x69, 0x6e, 0x64, 0x69, 0x72, 0x65,
      0x63, 0x74, 0x03, 0x03, 0x72, 0x65, 0x66, 0x04, 0x04, 0x01, 0x00, 0x01,
      0x74};

  // (module
  //   (type $t
  //     (func (param i32)
  //       (result v128 v128 v128 v128 v128 v128 v128 v128 v128)))
  //   (table 2 funcref)
  //   (elem (i32.const 0) func $indirect)
  //   (elem declare func $ref)
  //   (func $base (type $t)
  //     (v128.const i64x2 1 0)
  //     (v128.const i64x2 2 0)
  //     (v128.const i64x2 3 0)
  //     (v128.const i64x2 4 0)
  //     (v128.const i64x2 5 0)
  //     (v128.const i64x2 6 0)
  //     (v128.const i64x2 7 0)
  //     (v128.const i64x2 8 0)
  //     (v128.const i64x2 9 0))
  //   (func $direct (export "tail_direct") (type $t)
  //     (if
  //       (result v128 v128 v128 v128 v128 v128 v128 v128 v128)
  //       (i32.eqz (local.get 0))
  //       (then (call $base (local.get 0)))
  //       (else
  //         (return_call $direct (i32.sub (local.get 0) (i32.const 1))))))
  //   (func $indirect (export "tail_indirect") (type $t)
  //     (if
  //       (result v128 v128 v128 v128 v128 v128 v128 v128 v128)
  //       (i32.eqz (local.get 0))
  //       (then (call $base (local.get 0)))
  //       (else
  //         (return_call_indirect (type $t)
  //           (i32.sub (local.get 0) (i32.const 1))
  //           (i32.const 0)))))
  //   (func $ref (export "tail_ref") (type $t)
  //     (if
  //       (result v128 v128 v128 v128 v128 v128 v128 v128 v128)
  //       (i32.eqz (local.get 0))
  //       (then (call $base (local.get 0)))
  //       (else
  //         (return_call_ref $t
  //           (i32.sub (local.get 0) (i32.const 1))
  //           (ref.func $ref)))))
  //   (func (export "run_direct") (type $t)
  //     (call $direct (local.get 0))
  //     drop
  //     (v128.const i64x2 99 0))
  //   (func (export "run_indirect") (type $t)
  //     (call_indirect (type $t) (local.get 0) (i32.const 0))
  //     drop
  //     (v128.const i64x2 99 0))
  //   (func (export "run_ref") (type $t)
  //     (call_ref $t (local.get 0) (ref.func $ref))
  //     drop
  //     (v128.const i64x2 99 0))
  //   (func (export "null_indirect") (type $t)
  //     (return_call_indirect (type $t)
  //       (local.get 0)
  //       (i32.const 1)))
  //   (func (export "oob") (type $t)
  //     (return_call_indirect (type $t)
  //       (local.get 0)
  //       (i32.const 2)))
  //   (func (export "null_ref") (type $t)
  //     (return_call_ref $t (local.get 0) (ref.null $t))))
  const std::array<Byte, 578> MultiValueV128Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x1a, 0x02, 0x60,
      0x01, 0x7f, 0x09, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b,
      0x60, 0x00, 0x09, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b,
      0x03, 0x0b, 0x0a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x04, 0x04, 0x01, 0x70, 0x00, 0x02, 0x07, 0x71, 0x09, 0x0b, 0x74,
      0x61, 0x69, 0x6c, 0x5f, 0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x00, 0x01,
      0x0d, 0x74, 0x61, 0x69, 0x6c, 0x5f, 0x69, 0x6e, 0x64, 0x69, 0x72, 0x65,
      0x63, 0x74, 0x00, 0x02, 0x08, 0x74, 0x61, 0x69, 0x6c, 0x5f, 0x72, 0x65,
      0x66, 0x00, 0x03, 0x0a, 0x72, 0x75, 0x6e, 0x5f, 0x64, 0x69, 0x72, 0x65,
      0x63, 0x74, 0x00, 0x04, 0x0c, 0x72, 0x75, 0x6e, 0x5f, 0x69, 0x6e, 0x64,
      0x69, 0x72, 0x65, 0x63, 0x74, 0x00, 0x05, 0x07, 0x72, 0x75, 0x6e, 0x5f,
      0x72, 0x65, 0x66, 0x00, 0x06, 0x0d, 0x6e, 0x75, 0x6c, 0x6c, 0x5f, 0x69,
      0x6e, 0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x00, 0x07, 0x03, 0x6f, 0x6f,
      0x62, 0x00, 0x08, 0x08, 0x6e, 0x75, 0x6c, 0x6c, 0x5f, 0x72, 0x65, 0x66,
      0x00, 0x09, 0x09, 0x0b, 0x02, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x02, 0x03,
      0x00, 0x01, 0x03, 0x0a, 0xdb, 0x02, 0x0a, 0xa4, 0x01, 0x00, 0xfd, 0x0c,
      0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0xfd, 0x0c, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfd, 0x0c,
      0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0xfd, 0x0c, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfd, 0x0c,
      0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0xfd, 0x0c, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfd, 0x0c,
      0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0xfd, 0x0c, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfd, 0x0c,
      0x09, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x0b, 0x14, 0x00, 0x20, 0x00, 0x45, 0x04, 0x01,
      0x20, 0x00, 0x10, 0x00, 0x05, 0x20, 0x00, 0x41, 0x01, 0x6b, 0x12, 0x01,
      0x0b, 0x0b, 0x17, 0x00, 0x20, 0x00, 0x45, 0x04, 0x01, 0x20, 0x00, 0x10,
      0x00, 0x05, 0x20, 0x00, 0x41, 0x01, 0x6b, 0x41, 0x00, 0x13, 0x00, 0x00,
      0x0b, 0x0b, 0x16, 0x00, 0x20, 0x00, 0x45, 0x04, 0x01, 0x20, 0x00, 0x10,
      0x00, 0x05, 0x20, 0x00, 0x41, 0x01, 0x6b, 0xd2, 0x03, 0x15, 0x00, 0x0b,
      0x0b, 0x19, 0x00, 0x20, 0x00, 0x10, 0x01, 0x1a, 0xfd, 0x0c, 0x63, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x0b, 0x1c, 0x00, 0x20, 0x00, 0x41, 0x00, 0x11, 0x00, 0x00,
      0x1a, 0xfd, 0x0c, 0x63, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0b, 0x1b, 0x00, 0x20, 0x00,
      0xd2, 0x03, 0x14, 0x00, 0x1a, 0xfd, 0x0c, 0x63, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0b,
      0x09, 0x00, 0x20, 0x00, 0x41, 0x01, 0x13, 0x00, 0x00, 0x0b, 0x09, 0x00,
      0x20, 0x00, 0x41, 0x02, 0x13, 0x00, 0x00, 0x0b, 0x08, 0x00, 0x20, 0x00,
      0xd0, 0x00, 0x15, 0x00, 0x0b, 0x00, 0x2b, 0x04, 0x6e, 0x61, 0x6d, 0x65,
      0x01, 0x1e, 0x04, 0x00, 0x04, 0x62, 0x61, 0x73, 0x65, 0x01, 0x06, 0x64,
      0x69, 0x72, 0x65, 0x63, 0x74, 0x02, 0x08, 0x69, 0x6e, 0x64, 0x69, 0x72,
      0x65, 0x63, 0x74, 0x03, 0x03, 0x72, 0x65, 0x66, 0x04, 0x04, 0x01, 0x00,
      0x01, 0x74};

  // (module
  //   (type $t
  //     (func (param i32)
  //       (result funcref funcref funcref funcref funcref
  //               funcref funcref funcref funcref)))
  //   (table 2 funcref)
  //   (elem (i32.const 0) func $indirect)
  //   (elem declare func $base $direct $ref)
  //   (func $base (type $t)
  //     (ref.func $base)
  //     (ref.func $direct)
  //     (ref.func $ref)
  //     (ref.func $base)
  //     (ref.func $direct)
  //     (ref.func $ref)
  //     (ref.func $base)
  //     (ref.func $direct)
  //     (ref.func $ref))
  //   (func $direct (export "tail_direct") (type $t)
  //     (if
  //       (result funcref funcref funcref funcref funcref
  //               funcref funcref funcref funcref)
  //       (i32.eqz (local.get 0))
  //       (then (call $base (local.get 0)))
  //       (else
  //         (return_call $direct (i32.sub (local.get 0) (i32.const 1))))))
  //   (func $indirect (export "tail_indirect") (type $t)
  //     (if
  //       (result funcref funcref funcref funcref funcref
  //               funcref funcref funcref funcref)
  //       (i32.eqz (local.get 0))
  //       (then (call $base (local.get 0)))
  //       (else
  //         (return_call_indirect (type $t)
  //           (i32.sub (local.get 0) (i32.const 1))
  //           (i32.const 0)))))
  //   (func $ref (export "tail_ref") (type $t)
  //     (if
  //       (result funcref funcref funcref funcref funcref
  //               funcref funcref funcref funcref)
  //       (i32.eqz (local.get 0))
  //       (then (call $base (local.get 0)))
  //       (else
  //         (return_call_ref $t
  //           (i32.sub (local.get 0) (i32.const 1))
  //           (ref.func $ref)))))
  //   (func (export "run_direct") (type $t)
  //     (call $direct (local.get 0))
  //     drop
  //     (ref.null func))
  //   (func (export "run_indirect") (type $t)
  //     (call_indirect (type $t) (local.get 0) (i32.const 0))
  //     drop
  //     (ref.null func))
  //   (func (export "run_ref") (type $t)
  //     (call_ref $t (local.get 0) (ref.func $ref))
  //     drop
  //     (ref.null func))
  //   (func (export "null_indirect") (type $t)
  //     (return_call_indirect (type $t)
  //       (local.get 0)
  //       (i32.const 1)))
  //   (func (export "oob") (type $t)
  //     (return_call_indirect (type $t)
  //       (local.get 0)
  //       (i32.const 2)))
  //   (func (export "null_ref") (type $t)
  //     (return_call_ref $t (local.get 0) (ref.null $t))))
  const std::array<Byte, 387> MultiValueFuncRefWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x1a, 0x02, 0x60,
      0x01, 0x7f, 0x09, 0x70, 0x70, 0x70, 0x70, 0x70, 0x70, 0x70, 0x70, 0x70,
      0x60, 0x00, 0x09, 0x70, 0x70, 0x70, 0x70, 0x70, 0x70, 0x70, 0x70, 0x70,
      0x03, 0x0b, 0x0a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x04, 0x04, 0x01, 0x70, 0x00, 0x02, 0x07, 0x71, 0x09, 0x0b, 0x74,
      0x61, 0x69, 0x6c, 0x5f, 0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x00, 0x01,
      0x0d, 0x74, 0x61, 0x69, 0x6c, 0x5f, 0x69, 0x6e, 0x64, 0x69, 0x72, 0x65,
      0x63, 0x74, 0x00, 0x02, 0x08, 0x74, 0x61, 0x69, 0x6c, 0x5f, 0x72, 0x65,
      0x66, 0x00, 0x03, 0x0a, 0x72, 0x75, 0x6e, 0x5f, 0x64, 0x69, 0x72, 0x65,
      0x63, 0x74, 0x00, 0x04, 0x0c, 0x72, 0x75, 0x6e, 0x5f, 0x69, 0x6e, 0x64,
      0x69, 0x72, 0x65, 0x63, 0x74, 0x00, 0x05, 0x07, 0x72, 0x75, 0x6e, 0x5f,
      0x72, 0x65, 0x66, 0x00, 0x06, 0x0d, 0x6e, 0x75, 0x6c, 0x6c, 0x5f, 0x69,
      0x6e, 0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x00, 0x07, 0x03, 0x6f, 0x6f,
      0x62, 0x00, 0x08, 0x08, 0x6e, 0x75, 0x6c, 0x6c, 0x5f, 0x72, 0x65, 0x66,
      0x00, 0x09, 0x09, 0x0d, 0x02, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x02, 0x03,
      0x00, 0x03, 0x00, 0x01, 0x03, 0x0a, 0x9a, 0x01, 0x0a, 0x14, 0x00, 0xd2,
      0x00, 0xd2, 0x01, 0xd2, 0x03, 0xd2, 0x00, 0xd2, 0x01, 0xd2, 0x03, 0xd2,
      0x00, 0xd2, 0x01, 0xd2, 0x03, 0x0b, 0x14, 0x00, 0x20, 0x00, 0x45, 0x04,
      0x01, 0x20, 0x00, 0x10, 0x00, 0x05, 0x20, 0x00, 0x41, 0x01, 0x6b, 0x12,
      0x01, 0x0b, 0x0b, 0x17, 0x00, 0x20, 0x00, 0x45, 0x04, 0x01, 0x20, 0x00,
      0x10, 0x00, 0x05, 0x20, 0x00, 0x41, 0x01, 0x6b, 0x41, 0x00, 0x13, 0x00,
      0x00, 0x0b, 0x0b, 0x16, 0x00, 0x20, 0x00, 0x45, 0x04, 0x01, 0x20, 0x00,
      0x10, 0x00, 0x05, 0x20, 0x00, 0x41, 0x01, 0x6b, 0xd2, 0x03, 0x15, 0x00,
      0x0b, 0x0b, 0x09, 0x00, 0x20, 0x00, 0x10, 0x01, 0x1a, 0xd0, 0x70, 0x0b,
      0x0c, 0x00, 0x20, 0x00, 0x41, 0x00, 0x11, 0x00, 0x00, 0x1a, 0xd0, 0x70,
      0x0b, 0x0b, 0x00, 0x20, 0x00, 0xd2, 0x03, 0x14, 0x00, 0x1a, 0xd0, 0x70,
      0x0b, 0x09, 0x00, 0x20, 0x00, 0x41, 0x01, 0x13, 0x00, 0x00, 0x0b, 0x09,
      0x00, 0x20, 0x00, 0x41, 0x02, 0x13, 0x00, 0x00, 0x0b, 0x08, 0x00, 0x20,
      0x00, 0xd0, 0x00, 0x15, 0x00, 0x0b, 0x00, 0x2b, 0x04, 0x6e, 0x61, 0x6d,
      0x65, 0x01, 0x1e, 0x04, 0x00, 0x04, 0x62, 0x61, 0x73, 0x65, 0x01, 0x06,
      0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x02, 0x08, 0x69, 0x6e, 0x64, 0x69,
      0x72, 0x65, 0x63, 0x74, 0x03, 0x03, 0x72, 0x65, 0x66, 0x04, 0x04, 0x01,
      0x00, 0x01, 0x74};

  // (module
  //   (type $t
  //     (func (param i32)
  //       (result i64 i64 i64 i64 i64 i64 i64 i64 i64)))
  //   (import "callee" "tail_direct" (func $tail (type $t)))
  //   (table 1 funcref)
  //   (elem (i32.const 0) func $tail)
  //   (elem declare func $tail)
  //   (func (export "call") (type $t)
  //     (call $tail (local.get 0)))
  //   (func (export "return_call") (type $t)
  //     (return_call $tail (local.get 0)))
  //   (func (export "call_indirect") (type $t)
  //     (call_indirect (type $t) (local.get 0) (i32.const 0)))
  //   (func (export "return_call_indirect") (type $t)
  //     (return_call_indirect (type $t)
  //       (local.get 0)
  //       (i32.const 0)))
  //   (func (export "call_ref") (type $t)
  //     (call_ref $t (local.get 0) (ref.func $tail)))
  //   (func (export "return_call_ref") (type $t)
  //     (return_call_ref $t (local.get 0) (ref.func $tail))))
  const std::array<Byte, 245> MultiValueImportedWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0e, 0x01, 0x60,
      0x01, 0x7f, 0x09, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e,
      0x02, 0x16, 0x01, 0x06, 0x63, 0x61, 0x6c, 0x6c, 0x65, 0x65, 0x0b, 0x74,
      0x61, 0x69, 0x6c, 0x5f, 0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x00, 0x00,
      0x03, 0x07, 0x06, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x04, 0x01,
      0x70, 0x00, 0x01, 0x07, 0x5a, 0x06, 0x04, 0x63, 0x61, 0x6c, 0x6c, 0x00,
      0x01, 0x0b, 0x72, 0x65, 0x74, 0x75, 0x72, 0x6e, 0x5f, 0x63, 0x61, 0x6c,
      0x6c, 0x00, 0x02, 0x0d, 0x63, 0x61, 0x6c, 0x6c, 0x5f, 0x69, 0x6e, 0x64,
      0x69, 0x72, 0x65, 0x63, 0x74, 0x00, 0x03, 0x14, 0x72, 0x65, 0x74, 0x75,
      0x72, 0x6e, 0x5f, 0x63, 0x61, 0x6c, 0x6c, 0x5f, 0x69, 0x6e, 0x64, 0x69,
      0x72, 0x65, 0x63, 0x74, 0x00, 0x04, 0x08, 0x63, 0x61, 0x6c, 0x6c, 0x5f,
      0x72, 0x65, 0x66, 0x00, 0x05, 0x0f, 0x72, 0x65, 0x74, 0x75, 0x72, 0x6e,
      0x5f, 0x63, 0x61, 0x6c, 0x6c, 0x5f, 0x72, 0x65, 0x66, 0x00, 0x06, 0x09,
      0x0b, 0x02, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x00, 0x03, 0x00, 0x01, 0x00,
      0x0a, 0x35, 0x06, 0x06, 0x00, 0x20, 0x00, 0x10, 0x00, 0x0b, 0x06, 0x00,
      0x20, 0x00, 0x12, 0x00, 0x0b, 0x09, 0x00, 0x20, 0x00, 0x41, 0x00, 0x11,
      0x00, 0x00, 0x0b, 0x09, 0x00, 0x20, 0x00, 0x41, 0x00, 0x13, 0x00, 0x00,
      0x0b, 0x08, 0x00, 0x20, 0x00, 0xd2, 0x00, 0x14, 0x00, 0x0b, 0x08, 0x00,
      0x20, 0x00, 0xd2, 0x00, 0x15, 0x00, 0x0b, 0x00, 0x14, 0x04, 0x6e, 0x61,
      0x6d, 0x65, 0x01, 0x07, 0x01, 0x00, 0x04, 0x74, 0x61, 0x69, 0x6c, 0x04,
      0x04, 0x01, 0x00, 0x01, 0x74};

  Configure Conf;
  Conf.addProposal(Proposal::TailCall);
  Conf.addProposal(Proposal::ReferenceTypes);
  Conf.addProposal(Proposal::FunctionReferences);
  Conf.addProposal(Proposal::SIMD);

  constexpr uint32_t kNumResults = 9U;
  const std::array<std::pair<TypeCode, Span<const Byte>>, 4> Modules{{
      {TypeCode::I64, MultiValueI64Wasm},
      {TypeCode::F64, MultiValueF64Wasm},
      {TypeCode::V128, MultiValueV128Wasm},
      {TypeCode::FuncRef, MultiValueFuncRefWasm},
  }};
  const std::array<ValType, 1> ArgTypes{ValType(TypeCode::I32)};

  for (const auto &[Kind, Bytes] : Modules) {
    SCOPED_TRACE(static_cast<unsigned>(Kind));
    auto Mod = compileToJIT(Conf, Bytes);
    ASSERT_NE(Mod, nullptr);
    Executor::Executor ExecEngine(Conf);
    Runtime::StoreManager Store;
    auto InstOrErr = ExecEngine.instantiateModule(Store, *Mod);
    ASSERT_TRUE(InstOrErr);
    auto Inst = std::move(*InstOrErr);

    // Check i64, f64, v128, and funcref results for all six call forms.
    for (const auto Name : {"tail_direct"sv, "tail_indirect"sv, "tail_ref"sv,
                            "run_direct"sv, "run_indirect"sv, "run_ref"sv}) {
      SCOPED_TRACE(Name);
      const auto *Function = Inst->findFuncExports(Name);
      ASSERT_NE(Function, nullptr);
      ASSERT_TRUE(Function->isCompiledFunction());
      const bool IsTail = Name.substr(0, 5) == "tail_"sv;
      const std::array<ValVariant, 1> Args{
          ValVariant(uint32_t(IsTail ? 100000U : 7U))};
      auto Result = ExecEngine.invoke(Function, Args, ArgTypes);
      ASSERT_TRUE(Result);
      ASSERT_EQ(Result->size(), kNumResults);
      for (uint32_t I = 0; I < kNumResults; ++I) {
        const uint32_t Expected =
            !IsTail && I == kNumResults - 1 ? 99U : I + 1U;
        switch (Kind) {
        case TypeCode::I64:
          EXPECT_EQ((*Result)[I].first.get<uint64_t>(), Expected);
          break;
        case TypeCode::F64:
          EXPECT_DOUBLE_EQ((*Result)[I].first.get<double>(),
                           static_cast<double>(Expected));
          break;
        case TypeCode::V128:
          EXPECT_EQ(static_cast<uint64_t>((*Result)[I].first.get<uint128_t>()),
                    Expected);
          EXPECT_EQ(
              static_cast<uint64_t>((*Result)[I].first.get<uint128_t>() >> 64),
              0U);
          break;
        case TypeCode::FuncRef:
          EXPECT_EQ((*Result)[I].first.get<RefVariant>().isNull(),
                    Expected == 99U);
          break;
        default:
          FAIL();
        }
      }
    }

    // Check null table entries, out-of-bounds indices, and null references.
    {
      const std::array<ValVariant, 1> Args{ValVariant(uint32_t(1))};
      const std::array<std::pair<std::string_view, ErrCode::Value>, 3> Traps{{
          {"null_indirect"sv, ErrCode::Value::UninitializedElement},
          {"oob"sv, ErrCode::Value::UndefinedElement},
          {"null_ref"sv, ErrCode::Value::AccessNullFunc},
      }};
      for (const auto &[Name, Error] : Traps) {
        SCOPED_TRACE(Name);
        const auto *Function = Inst->findFuncExports(Name);
        ASSERT_NE(Function, nullptr);
        auto Result = ExecEngine.invoke(Function, Args, ArgTypes);
        ASSERT_FALSE(Result);
        EXPECT_EQ(Result.error(), Error);
      }
    }
  }

  // Call the same import with an interpreted callee and a compiled callee.
  {
    auto CallerMod = compileToJIT(Conf, MultiValueImportedWasm);
    ASSERT_NE(CallerMod, nullptr);
    for (const bool CompileCallee : {false, true}) {
      SCOPED_TRACE(CompileCallee ? "compiled callee" : "interpreted callee");
      std::shared_ptr<AST::Module> CalleeMod;
      if (CompileCallee) {
        CalleeMod = compileToJIT(Conf, MultiValueI64Wasm);
      } else {
        Loader::Loader LoaderEngine(Conf);
        Validator::Validator ValidatorEngine(Conf);
        auto Mod = LoaderEngine.parseModule(MultiValueI64Wasm);
        ASSERT_TRUE(Mod);
        CalleeMod = std::move(*Mod);
        ASSERT_TRUE(ValidatorEngine.validate(*CalleeMod));
      }
      ASSERT_NE(CalleeMod, nullptr);
      Executor::Executor ExecEngine(Conf);
      Runtime::StoreManager Store;
      auto CalleeInstOrErr =
          ExecEngine.registerModule(Store, *CalleeMod, "callee");
      ASSERT_TRUE(CalleeInstOrErr);
      auto CalleeInst = std::move(*CalleeInstOrErr);
      auto CallerInstOrErr = ExecEngine.instantiateModule(Store, *CallerMod);
      ASSERT_TRUE(CallerInstOrErr);
      auto CallerInst = std::move(*CallerInstOrErr);

      const std::array<ValVariant, 1> Args{ValVariant(uint32_t(7))};
      for (const auto Name :
           {"call", "return_call", "call_indirect", "return_call_indirect",
            "call_ref", "return_call_ref"}) {
        SCOPED_TRACE(Name);
        const auto *Function = CallerInst->findFuncExports(Name);
        ASSERT_NE(Function, nullptr);
        ASSERT_TRUE(Function->isCompiledFunction());
        auto Result = ExecEngine.invoke(Function, Args, ArgTypes);
        ASSERT_TRUE(Result);
        ASSERT_EQ(Result->size(), kNumResults);
        for (uint32_t I = 0; I < kNumResults; ++I) {
          EXPECT_EQ((*Result)[I].first.get<uint64_t>(), I + 1U);
        }
      }
    }
  }
}

/// Host function that runs `Body`.
class CallbackFunc : public Runtime::HostFunction<CallbackFunc> {
public:
  explicit CallbackFunc(std::function<void()> F) : Body(std::move(F)) {}
  Expect<void> body(const Runtime::CallingFrame &) {
    Body();
    return {};
  }

private:
  std::function<void()> Body;
};

TEST(LLVMRegressionTest, NestedExceptionInstruction) {
  // Compiled code throws and catches with the exception record of its own
  // invocation. A host call in the try_table runs nested invocations: one
  // catches its exception, and one fails with it. Neither reaches the outer
  // try_table, which catches the exception that comes later.
  // (module
  //   (import "host" "nest" (func $nest))
  //   (tag $e (param i32))
  //   (func $throw (param i32) (throw $e (local.get 0)))
  //   (func (export "catch") (param i32) (result i32)
  //     (block $h (result i32)
  //       (try_table (catch $e $h) (call $throw (local.get 0)))
  //       (i32.const 0)))
  //   (func (export "run") (param i32) (result i32)
  //     (block $h (result i32)
  //       (try_table (catch $e $h)
  //         (call $nest)
  //         (call $throw (local.get 0)))
  //       (i32.const 0)))
  //   (func (export "escape") (param i32) (call $throw (local.get 0))))
  std::array<WasmEdge::Byte, 133> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x03, 0x60,
      0x00, 0x00, 0x60, 0x01, 0x7f, 0x00, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x02,
      0x0d, 0x01, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x04, 0x6e, 0x65, 0x73, 0x74,
      0x00, 0x00, 0x03, 0x05, 0x04, 0x01, 0x02, 0x02, 0x01, 0x0d, 0x03, 0x01,
      0x00, 0x01, 0x07, 0x18, 0x03, 0x05, 0x63, 0x61, 0x74, 0x63, 0x68, 0x00,
      0x02, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x03, 0x06, 0x65, 0x73, 0x63, 0x61,
      0x70, 0x65, 0x00, 0x04, 0x0a, 0x37, 0x04, 0x06, 0x00, 0x20, 0x00, 0x08,
      0x00, 0x0b, 0x12, 0x00, 0x02, 0x7f, 0x1f, 0x40, 0x01, 0x00, 0x00, 0x00,
      0x20, 0x00, 0x10, 0x01, 0x0b, 0x41, 0x00, 0x0b, 0x0b, 0x14, 0x00, 0x02,
      0x7f, 0x1f, 0x40, 0x01, 0x00, 0x00, 0x00, 0x10, 0x00, 0x20, 0x00, 0x10,
      0x01, 0x0b, 0x41, 0x00, 0x0b, 0x0b, 0x06, 0x00, 0x20, 0x00, 0x10, 0x01,
      0x0b};

  Configure Conf;
  auto Mod = compileToJIT(Conf, Wasm);
  ASSERT_NE(Mod, nullptr);
  Executor::Executor ExecEngine(Conf);
  Runtime::StoreManager Store;
  const Runtime::Instance::ModuleInstance *Inst = nullptr;
  const auto Invoke = [&](std::string_view Name, uint32_t Arg) {
    const std::array<ValVariant, 1> Args{ValVariant(Arg)};
    const std::array<ValType, 1> ArgTypes{ValType(TypeCode::I32)};
    const auto *Func = Inst->findFuncExports(Name);
    EXPECT_TRUE(Func->isCompiledFunction());
    return ExecEngine.invoke(Func, Args, ArgTypes);
  };
  uint32_t Nests = 0;
  Runtime::Instance::ModuleInstance Host("host");
  Host.addHostFunc("nest", std::make_unique<CallbackFunc>([&] {
                     ++Nests;
                     const auto Caught = Invoke("catch", 7);
                     ASSERT_TRUE(Caught);
                     EXPECT_EQ((*Caught)[0].first.get<uint32_t>(), 7U);
                     const auto Escaped = Invoke("escape", 9);
                     ASSERT_FALSE(Escaped);
                     EXPECT_EQ(Escaped.error(),
                               ErrCode::Value::UncaughtException);
                   }));
  ASSERT_TRUE(ExecEngine.registerModule(Store, Host));
  auto InstOrErr = ExecEngine.instantiateModule(Store, *Mod);
  ASSERT_TRUE(InstOrErr);
  Inst = InstOrErr->get();

  for (const uint32_t Arg : {5U, 6U}) {
    const auto Res = Invoke("run", Arg);
    ASSERT_TRUE(Res);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), Arg);
  }
  EXPECT_EQ(Nests, 2U);
}

TEST(LLVMRegressionTest, ReferenceInstruction) {
  // Compiled code passes references to the runtime that keep their types: a
  // host reference, an externalized struct, and a function reference.
  // (module
  //   (type $s (struct (field i32)))
  //   (table (export "tab") 2 externref)
  //   (global (export "func") (mut funcref) (ref.null func))
  //   (func $wrap (export "wrap") (result externref)
  //     (extern.convert_any (struct.new $s (i32.const 42))))
  //   (func (export "unwrap") (param externref) (result i32)
  //     (struct.get $s 0
  //       (ref.cast (ref $s) (any.convert_extern (local.get 0)))))
  //   (func (export "test") (param i32) (result i32)
  //     (ref.test (ref extern) (table.get 0 (local.get 0))))
  //   (func (export "test_struct") (param i32) (result i32)
  //     (ref.test (ref $s) (any.convert_extern (table.get 0 (local.get 0)))))
  //   (func (export "set_func")
  //     (global.set 0 (ref.func $wrap)))
  //   (elem declare func $wrap))
  std::array<WasmEdge::Byte, 203> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x16, 0x05, 0x5f,
      0x01, 0x7f, 0x00, 0x60, 0x00, 0x01, 0x6f, 0x60, 0x01, 0x6f, 0x01, 0x7f,
      0x60, 0x01, 0x7f, 0x01, 0x7f, 0x60, 0x00, 0x00, 0x03, 0x06, 0x05, 0x01,
      0x02, 0x03, 0x03, 0x04, 0x04, 0x04, 0x01, 0x6f, 0x00, 0x02, 0x06, 0x06,
      0x01, 0x70, 0x01, 0xd0, 0x70, 0x0b, 0x07, 0x3e, 0x07, 0x03, 0x74, 0x61,
      0x62, 0x01, 0x00, 0x04, 0x66, 0x75, 0x6e, 0x63, 0x03, 0x00, 0x04, 0x77,
      0x72, 0x61, 0x70, 0x00, 0x00, 0x06, 0x75, 0x6e, 0x77, 0x72, 0x61, 0x70,
      0x00, 0x01, 0x04, 0x74, 0x65, 0x73, 0x74, 0x00, 0x02, 0x0b, 0x74, 0x65,
      0x73, 0x74, 0x5f, 0x73, 0x74, 0x72, 0x75, 0x63, 0x74, 0x00, 0x03, 0x08,
      0x73, 0x65, 0x74, 0x5f, 0x66, 0x75, 0x6e, 0x63, 0x00, 0x04, 0x09, 0x05,
      0x01, 0x03, 0x00, 0x01, 0x00, 0x0a, 0x36, 0x05, 0x09, 0x00, 0x41, 0x2a,
      0xfb, 0x00, 0x00, 0xfb, 0x1b, 0x0b, 0x0d, 0x00, 0x20, 0x00, 0xfb, 0x1a,
      0xfb, 0x16, 0x00, 0xfb, 0x02, 0x00, 0x00, 0x0b, 0x09, 0x00, 0x20, 0x00,
      0x25, 0x00, 0xfb, 0x14, 0x6f, 0x0b, 0x0b, 0x00, 0x20, 0x00, 0x25, 0x00,
      0xfb, 0x1a, 0xfb, 0x14, 0x00, 0x0b, 0x06, 0x00, 0xd2, 0x00, 0x24, 0x00,
      0x0b, 0x00, 0x14, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x07, 0x01, 0x00,
      0x04, 0x77, 0x72, 0x61, 0x70, 0x04, 0x04, 0x01, 0x00, 0x01, 0x73};

  const ScopedTempFile Artifact("AOTRefValueTest", WASMEDGE_LIB_EXTENSION);
  const auto &Path = Artifact.get();

  WasmEdge::Configure Conf;
  Conf.getCompilerConfigure().setOutputFormat(
      CompilerConfigure::OutputFormat::Native);
  Conf.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::AOT);

  WasmEdge::VM::VM VM(Conf);
  WasmEdge::Loader::Loader Loader(Conf);
  WasmEdge::Validator::Validator ValidatorEngine(Conf);
  WasmEdge::LLVM::Compiler Compiler(Conf);
  WasmEdge::LLVM::CodeGen CodeGen(Conf);

  auto Module = Loader.parseModule(Wasm);
  ASSERT_TRUE(Module);
  ASSERT_TRUE(ValidatorEngine.validate(**Module));
  auto Data = Compiler.compile(**Module, LLVM::Compiler::Consumer::CodeGen);
  ASSERT_TRUE(Data);
  ASSERT_TRUE(CodeGen.codegen(Wasm, std::move(*Data), Path));

  ASSERT_TRUE(VM.loadWasm(Path));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());

  const auto *ModInst = VM.getActiveModule();
  ASSERT_NE(ModInst, nullptr);
  const auto *WrapFn = ModInst->findFuncExports("wrap");
  ASSERT_NE(WrapFn, nullptr);
  ASSERT_TRUE(WrapFn->isCompiledFunction());
  auto *TabInst = ModInst->findTableExports("tab");
  ASSERT_NE(TabInst, nullptr);
  const std::vector<WasmEdge::ValType> I32{
      WasmEdge::ValType(WasmEdge::TypeCode::I32)};

  // A host reference is non-null by its value, unlike the null reference of
  // the other table entry, and internalizes to an any that is not the struct.
  int Object = 0;
  ASSERT_TRUE(
      TabInst->setRefAddr(0, WasmEdge::RefVariant::makeExtern(&Object)));
  auto Test = VM.execute("test", {WasmEdge::ValVariant(UINT32_C(0))}, I32);
  ASSERT_TRUE(Test);
  EXPECT_EQ((*Test)[0].first.get<uint32_t>(), 1U);
  Test = VM.execute("test", {WasmEdge::ValVariant(UINT32_C(1))}, I32);
  ASSERT_TRUE(Test);
  EXPECT_EQ((*Test)[0].first.get<uint32_t>(), 0U);
  Test = VM.execute("test_struct", {WasmEdge::ValVariant(UINT32_C(0))}, I32);
  ASSERT_TRUE(Test);
  EXPECT_EQ((*Test)[0].first.get<uint32_t>(), 0U);

  // An externalized struct is `(ref extern)` for the host, and unwraps to
  // itself when the host hands it back as an argument or a table entry.
  auto Wrapped = VM.execute("wrap");
  ASSERT_TRUE(Wrapped);
  ASSERT_EQ((*Wrapped).size(), 1U);
  EXPECT_EQ((*Wrapped)[0].second,
            WasmEdge::ValType(WasmEdge::TypeCode::Ref,
                              WasmEdge::TypeCode::ExternRef));
  auto Unwrapped =
      VM.execute("unwrap", {(*Wrapped)[0].first}, {(*Wrapped)[0].second});
  ASSERT_TRUE(Unwrapped);
  EXPECT_EQ((*Unwrapped)[0].first.get<uint32_t>(), 42U);
  ASSERT_TRUE(
      TabInst->setRefAddr(1, (*Wrapped)[0].first.get<WasmEdge::RefVariant>()));
  Test = VM.execute("test", {WasmEdge::ValVariant(UINT32_C(1))}, I32);
  ASSERT_TRUE(Test);
  EXPECT_EQ((*Test)[0].first.get<uint32_t>(), 1U);
  Test = VM.execute("test_struct", {WasmEdge::ValVariant(UINT32_C(1))}, I32);
  ASSERT_TRUE(Test);
  EXPECT_EQ((*Test)[0].first.get<uint32_t>(), 1U);

  // A function reference refers to its function.
  ASSERT_TRUE(VM.execute("set_func"));
  auto *GlobInst = ModInst->findGlobalExports("func");
  ASSERT_NE(GlobInst, nullptr);
  EXPECT_EQ(WasmEdge::retrieveFuncRef(
                GlobInst->getValue().get<WasmEdge::RefVariant>()),
            WrapFn);

  VM.cleanup();
}

/// Run `Test` on the module of `Wasm`, compiled with JIT and with AOT.
void testCompiledEscape(Span<const Byte> Wasm,
                        void (*Test)(const AST::Module &, bool)) {
  // JIT.
  {
    const auto Mod = compileToJIT(Configure(), Wasm);
    ASSERT_NE(Mod, nullptr);
    Test(*Mod, true);
  }

  // AOT.
  {
    const ScopedTempFile Artifact("AOTEscapeTest", WASMEDGE_LIB_EXTENSION);
    Configure Conf;
    Conf.getCompilerConfigure().setOutputFormat(
        CompilerConfigure::OutputFormat::Native);
    Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
    Loader::Loader Loader(Conf, &Executor::Executor::Intrinsics);
    Validator::Validator Validator(Conf);
    auto Source = Loader.parseModule(Wasm);
    ASSERT_TRUE(Source);
    ASSERT_TRUE(Validator.validate(**Source));
    auto Data = LLVM::Compiler(Conf).compile(**Source,
                                             LLVM::Compiler::Consumer::CodeGen);
    ASSERT_TRUE(Data);
    ASSERT_TRUE(
        LLVM::CodeGen(Conf).codegen(Wasm, std::move(*Data), Artifact.get()));
    auto Mod = Loader.parseModule(Artifact.get());
    ASSERT_TRUE(Mod);
    ASSERT_TRUE(Validator.validate(**Mod));
    Test(**Mod, true);
  }
}

TEST(LLVMRegressionTest, ContainerStoresEscape) {
  // Test the escape check of the reference stores in compiled code.
  //
  //   1.  JIT.
  //   2.  AOT.
  testCompiledEscape(EscapeTest::kWasm, EscapeTest::testContainerStoresEscape);
}

TEST(LLVMRegressionTest, ObjectWritesEscape) {
  // Test the escape check of object writes and exceptions in compiled code.
  //
  //   1.  JIT.
  //   2.  AOT.
  testCompiledEscape(EscapeTest::kObjectWasm,
                     EscapeTest::testObjectWritesEscape);
}

TEST(LLVMRegressionTest, FailedModuleKeepsCode) {
  // Test AOT code of a module whose instantiation fails after it wrote a
  // function in the table of another module. The code runs after the VM and the
  // AST of the failed module ended.
  //
  //   1.  A later segment is out of bounds.
  //   2.  The start function traps.
  Configure Conf;
  Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
  const auto Compile = [&Conf](Span<const Byte> Wasm, std::vector<Byte> &Code) {
    const ScopedTempFile Artifact("AOTFailedModuleTest", ".wasm"sv);
    const auto Mod = Loader::Loader(Conf).parseModule(Wasm);
    ASSERT_TRUE(Mod);
    ASSERT_TRUE(Validator::Validator(Conf).validate(**Mod));
    auto Data =
        LLVM::Compiler(Conf).compile(**Mod, LLVM::Compiler::Consumer::CodeGen);
    ASSERT_TRUE(Data);
    ASSERT_TRUE(
        LLVM::CodeGen(Conf).codegen(Wasm, std::move(*Data), Artifact.get()));
    const auto Loaded = Loader::Loader::loadFile(Artifact.get());
    ASSERT_TRUE(Loaded);
    Code = *Loaded;
  };
  const auto Test = [&](Span<const Byte> Failing, ErrCode::Value Err) {
    Subprocess::runWithPendingModules([&] {
      std::vector<Byte> TableCode;
      std::vector<Byte> FailingCode;
      ASSERT_NO_FATAL_FAILURE(Compile(EscapeTest::kTableWasm, TableCode));
      ASSERT_NO_FATAL_FAILURE(Compile(Failing, FailingCode));
      EscapeTest::testFailedModuleStaysCallable(Conf, TableCode, FailingCode,
                                                Err);
    });
  };

  // 1. A later segment is out of bounds.
  Test(EscapeTest::kBadSegmentWasm, ErrCode::Value::TableOutOfBounds);

  // 2. The start function traps.
  Test(EscapeTest::kBadStartWasm, ErrCode::Value::Unreachable);
}

TEST(LLVMRegressionTest, MemoryInstruction) {
  // A far out-of-bounds memory64 index escapes the guard page and must trap.
  // (module
  //   (memory $m1 (export "mem1") i64 1)
  //   (func (export "peek") (param i64) (result i64)
  //     (i64.load $m1 (local.get 0)))
  //   (func (export "poke") (param i64 i64)
  //     (i64.store $m1 (local.get 0) (local.get 1))))
  std::array<WasmEdge::Byte, 90> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0b, 0x02, 0x60,
      0x01, 0x7e, 0x01, 0x7e, 0x60, 0x02, 0x7e, 0x7e, 0x00, 0x03, 0x03, 0x02,
      0x00, 0x01, 0x05, 0x03, 0x01, 0x04, 0x01, 0x07, 0x16, 0x03, 0x04, 0x6d,
      0x65, 0x6d, 0x31, 0x02, 0x00, 0x04, 0x70, 0x65, 0x65, 0x6b, 0x00, 0x00,
      0x04, 0x70, 0x6f, 0x6b, 0x65, 0x00, 0x01, 0x0a, 0x13, 0x02, 0x07, 0x00,
      0x20, 0x00, 0x29, 0x03, 0x00, 0x0b, 0x09, 0x00, 0x20, 0x00, 0x20, 0x01,
      0x37, 0x03, 0x00, 0x0b, 0x00, 0x0c, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x06,
      0x05, 0x01, 0x00, 0x02, 0x6d, 0x31};

  WasmEdge::Configure Conf;
  Conf.getCompilerConfigure().setOutputFormat(
      CompilerConfigure::OutputFormat::Native);
  Conf.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::AOT);

  WasmEdge::VM::VM VM(Conf);
  WasmEdge::Loader::Loader Loader(Conf);
  WasmEdge::Validator::Validator ValidatorEngine(Conf);
  WasmEdge::LLVM::Compiler Compiler(Conf);
  WasmEdge::LLVM::CodeGen CodeGen(Conf);

  auto Path = std::filesystem::temp_directory_path() /
              u8path("AOTMemory64Test" WASMEDGE_LIB_EXTENSION);

  auto Module = *Loader.parseModule(Wasm);
  ASSERT_TRUE(ValidatorEngine.validate(*Module));
  auto Data = Compiler.compile(*Module, LLVM::Compiler::Consumer::CodeGen);
  ASSERT_TRUE(Data);
  ASSERT_TRUE(CodeGen.codegen(Wasm, std::move(*Data), Path));

  ASSERT_TRUE(VM.loadWasm(Path));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());

  const std::vector<WasmEdge::ValType> I64{
      WasmEdge::ValType(WasmEdge::TypeCode::I64)};
  const std::vector<WasmEdge::ValType> I64x2{
      WasmEdge::ValType(WasmEdge::TypeCode::I64),
      WasmEdge::ValType(WasmEdge::TypeCode::I64)};

  // In-bounds store then load round-trips.
  ASSERT_TRUE(VM.execute("poke",
                         {WasmEdge::ValVariant(UINT64_C(8)),
                          WasmEdge::ValVariant(UINT64_C(0x1234))},
                         I64x2));
  auto InBounds = VM.execute("peek", {WasmEdge::ValVariant(UINT64_C(8))}, I64);
  ASSERT_TRUE(InBounds);
  EXPECT_EQ((*InBounds)[0].first.get<uint64_t>(), UINT64_C(0x1234));

  // Aim the index at an in-process heap buffer: a fixed huge constant would
  // only fault into unmapped space, which proves nothing.
  const auto *ModInst = VM.getActiveModule();
  ASSERT_NE(ModInst, nullptr);
  auto *MemInst = ModInst->findMemoryExports("mem1");
  ASSERT_NE(MemInst, nullptr);
  const uint8_t *Base = MemInst->getDataPtr();
  auto Secret = std::make_unique<uint64_t>(UINT64_C(0xDEADBEEFCAFEBABE));
  const uint64_t Off =
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Secret.get()) -
                            reinterpret_cast<uintptr_t>(Base));
  auto OobLoad = VM.execute("peek", {WasmEdge::ValVariant(Off)}, I64);
  ASSERT_FALSE(OobLoad);
  EXPECT_EQ(OobLoad.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  EXPECT_EQ(*Secret, UINT64_C(0xDEADBEEFCAFEBABE));

  auto OobStore = VM.execute(
      "poke", {WasmEdge::ValVariant(Off), WasmEdge::ValVariant(UINT64_C(0))},
      I64x2);
  ASSERT_FALSE(OobStore);
  EXPECT_EQ(OobStore.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  EXPECT_EQ(*Secret, UINT64_C(0xDEADBEEFCAFEBABE));

  VM.cleanup();
  EXPECT_NO_THROW(std::filesystem::remove(Path));
}

// f32x4.max must return the RHS NaN when both operands are NaN (issue #4257).
TEST(LLVMRegressionTest, SIMDInstruction) {
  // (module
  //   (func (export "test_f32x4_max_nan") (result v128)
  //     ;; LHS: v128.const with NaN values (0x7fc00001 in each lane)
  //     v128.const i32x4 0x7fc00001 0x7fc00001 0x7fc00001 0x7fc00001
  //     ;; RHS: v128.const with NaN values (0x7fc00000 in each lane)
  //     v128.const i32x4 0x7fc00000 0x7fc00000 0x7fc00000 0x7fc00000
  //     ;; f32x4.max should return RHS NaN (0x7fc00000) per spec
  //     f32x4.max
  //   )
  // )
  std::array<WasmEdge::Byte, 88> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01,
      0x60, 0x00, 0x01, 0x7b, 0x03, 0x02, 0x01, 0x00, 0x07, 0x16, 0x01,
      0x12, 0x74, 0x65, 0x73, 0x74, 0x5f, 0x66, 0x33, 0x32, 0x78, 0x34,
      0x5f, 0x6d, 0x61, 0x78, 0x5f, 0x6e, 0x61, 0x6e, 0x00, 0x00, 0x0a,
      0x2b, 0x01, 0x29, 0x00, 0xfd, 0x0c, 0x01, 0x00, 0xc0, 0x7f, 0x01,
      0x00, 0xc0, 0x7f, 0x01, 0x00, 0xc0, 0x7f, 0x01, 0x00, 0xc0, 0x7f,
      0xfd, 0x0c, 0x00, 0x00, 0xc0, 0x7f, 0x00, 0x00, 0xc0, 0x7f, 0x00,
      0x00, 0xc0, 0x7f, 0x00, 0x00, 0xc0, 0x7f, 0xfd, 0xe9, 0x01, 0x0b};

  WasmEdge::Configure Conf;
  Conf.getCompilerConfigure().setOutputFormat(
      CompilerConfigure::OutputFormat::Native);
  Conf.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::AOT);

  WasmEdge::VM::VM VM(Conf);
  WasmEdge::Loader::Loader Loader(Conf);
  WasmEdge::Validator::Validator ValidatorEngine(Conf);
  WasmEdge::LLVM::Compiler Compiler(Conf);
  WasmEdge::LLVM::CodeGen CodeGen(Conf);

  auto Path = std::filesystem::temp_directory_path() /
              u8path("SIMDNaNTest" WASMEDGE_LIB_EXTENSION);

  auto Module = *Loader.parseModule(Wasm);
  ASSERT_TRUE(ValidatorEngine.validate(*Module));
  auto Data = Compiler.compile(*Module, LLVM::Compiler::Consumer::CodeGen);
  ASSERT_TRUE(Data);
  ASSERT_TRUE(CodeGen.codegen(Wasm, std::move(*Data), Path));

  ASSERT_TRUE(VM.loadWasm(Path));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());

  auto Result = VM.execute("test_f32x4_max_nan");
  ASSERT_TRUE(Result);
  ASSERT_EQ((*Result).size(), 1U);

  auto ResultVal = (*Result)[0].first.get<WasmEdge::uint128_t>();

  uint32_t Lanes[4];
  std::copy_n(reinterpret_cast<const uint32_t *>(&ResultVal), 4, Lanes);

  // Per SIMD spec, f32x4.max with two NaN inputs should return RHS NaN
  const uint32_t ExpectedNaN = 0x7fc00000;
  EXPECT_EQ(Lanes[0], ExpectedNaN)
      << "Lane 0: Expected RHS NaN (0x7fc00000), got 0x" << std::hex
      << Lanes[0];
  EXPECT_EQ(Lanes[1], ExpectedNaN)
      << "Lane 1: Expected RHS NaN (0x7fc00000), got 0x" << std::hex
      << Lanes[1];
  EXPECT_EQ(Lanes[2], ExpectedNaN)
      << "Lane 2: Expected RHS NaN (0x7fc00000), got 0x" << std::hex
      << Lanes[2];
  EXPECT_EQ(Lanes[3], ExpectedNaN)
      << "Lane 3: Expected RHS NaN (0x7fc00000), got 0x" << std::hex
      << Lanes[3];

  VM.cleanup();
  EXPECT_NO_THROW(std::filesystem::remove(Path));
}

TEST(LLVMRegressionTest, AtomicInstruction) {
  // Test atomic instructions.
  //
  //   1.  An atomic store pops its address and its value and pushes nothing.
  //   2.  An atomic RMW whose result is unused keeps its out-of-bounds trap.

  {
    // An atomic store consumes an address and a value and pushes nothing, so
    // the compiled code must pop the address too, or it stays behind (issue
    // #5559).
    // (module
    //   (memory 1 1 shared)
    //   (func (export "i32_store") (result i32)
    //     i32.const 10 i32.const 0 i32.const 1 i32.atomic.store i32.const 5
    //     i32.add)
    //   (func (export "i32_store8") (result i32)
    //     i32.const 20 i32.const 0 i32.const 2 i32.atomic.store8 i32.const 5
    //     i32.add)
    //   (func (export "i32_store16") (result i32)
    //     i32.const 30 i32.const 0 i32.const 3 i32.atomic.store16 i32.const 5
    //     i32.add)
    //   (func (export "i64_store") (result i64)
    //     i64.const 40 i32.const 0 i64.const 4 i64.atomic.store i64.const 5
    //     i64.add)
    //   (func (export "i64_store8") (result i64)
    //     i64.const 50 i32.const 0 i64.const 5 i64.atomic.store8 i64.const 5
    //     i64.add)
    //   (func (export "i64_store16") (result i64)
    //     i64.const 60 i32.const 0 i64.const 6 i64.atomic.store16 i64.const 5
    //     i64.add)
    //   (func (export "i64_store32") (result i64)
    //     i64.const 70 i32.const 0 i64.const 7 i64.atomic.store32 i64.const 5
    //     i64.add)
    //   (func (export "f32_store") (result f32)
    //     f32.const 2.5 i32.const 0 i32.const 8 i32.atomic.store f32.const 1
    //     f32.add))
    std::array<WasmEdge::Byte, 286> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x03, 0x60,
        0x00, 0x01, 0x7f, 0x60, 0x00, 0x01, 0x7e, 0x60, 0x00, 0x01, 0x7d, 0x03,
        0x09, 0x08, 0x00, 0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x02, 0x05, 0x04,
        0x01, 0x03, 0x01, 0x01, 0x07, 0x69, 0x08, 0x09, 0x69, 0x33, 0x32, 0x5f,
        0x73, 0x74, 0x6f, 0x72, 0x65, 0x00, 0x00, 0x0a, 0x69, 0x33, 0x32, 0x5f,
        0x73, 0x74, 0x6f, 0x72, 0x65, 0x38, 0x00, 0x01, 0x0b, 0x69, 0x33, 0x32,
        0x5f, 0x73, 0x74, 0x6f, 0x72, 0x65, 0x31, 0x36, 0x00, 0x02, 0x09, 0x69,
        0x36, 0x34, 0x5f, 0x73, 0x74, 0x6f, 0x72, 0x65, 0x00, 0x03, 0x0a, 0x69,
        0x36, 0x34, 0x5f, 0x73, 0x74, 0x6f, 0x72, 0x65, 0x38, 0x00, 0x04, 0x0b,
        0x69, 0x36, 0x34, 0x5f, 0x73, 0x74, 0x6f, 0x72, 0x65, 0x31, 0x36, 0x00,
        0x05, 0x0b, 0x69, 0x36, 0x34, 0x5f, 0x73, 0x74, 0x6f, 0x72, 0x65, 0x33,
        0x32, 0x00, 0x06, 0x09, 0x66, 0x33, 0x32, 0x5f, 0x73, 0x74, 0x6f, 0x72,
        0x65, 0x00, 0x07, 0x0a, 0x88, 0x01, 0x08, 0x0f, 0x00, 0x41, 0x0a, 0x41,
        0x00, 0x41, 0x01, 0xfe, 0x17, 0x02, 0x00, 0x41, 0x05, 0x6a, 0x0b, 0x0f,
        0x00, 0x41, 0x14, 0x41, 0x00, 0x41, 0x02, 0xfe, 0x19, 0x00, 0x00, 0x41,
        0x05, 0x6a, 0x0b, 0x0f, 0x00, 0x41, 0x1e, 0x41, 0x00, 0x41, 0x03, 0xfe,
        0x1a, 0x01, 0x00, 0x41, 0x05, 0x6a, 0x0b, 0x0f, 0x00, 0x42, 0x28, 0x41,
        0x00, 0x42, 0x04, 0xfe, 0x18, 0x03, 0x00, 0x42, 0x05, 0x7c, 0x0b, 0x0f,
        0x00, 0x42, 0x32, 0x41, 0x00, 0x42, 0x05, 0xfe, 0x1b, 0x00, 0x00, 0x42,
        0x05, 0x7c, 0x0b, 0x0f, 0x00, 0x42, 0x3c, 0x41, 0x00, 0x42, 0x06, 0xfe,
        0x1c, 0x01, 0x00, 0x42, 0x05, 0x7c, 0x0b, 0x10, 0x00, 0x42, 0xc6, 0x00,
        0x41, 0x00, 0x42, 0x07, 0xfe, 0x1d, 0x02, 0x00, 0x42, 0x05, 0x7c, 0x0b,
        0x15, 0x00, 0x43, 0x00, 0x00, 0x20, 0x40, 0x41, 0x00, 0x41, 0x08, 0xfe,
        0x17, 0x02, 0x00, 0x43, 0x00, 0x00, 0x80, 0x3f, 0x92, 0x0b};

    Configure Conf;
    Conf.addProposal(Proposal::Threads);

    {
      auto Mod = compileToJIT(Conf, Wasm);
      ASSERT_NE(Mod, nullptr);

      Executor::Executor ExecEngine(Conf);
      Runtime::StoreManager Store;
      auto InstOrErr = ExecEngine.instantiateModule(Store, *Mod);
      ASSERT_TRUE(InstOrErr);
      auto Inst = std::move(*InstOrErr);

      auto CheckFuncI32 = [&](std::string_view Name, uint32_t Expected) {
        const auto *Func = Inst->findFuncExports(Name);
        ASSERT_NE(Func, nullptr);
        ASSERT_TRUE(Func->isCompiledFunction());
        auto Res = ExecEngine.invoke(Func, {}, {});
        ASSERT_TRUE(Res);
        ASSERT_EQ(Res->size(), 1u);
        EXPECT_EQ((*Res)[0].first.get<uint32_t>(), Expected) << Name;
      };

      auto CheckFuncI64 = [&](std::string_view Name, uint64_t Expected) {
        const auto *Func = Inst->findFuncExports(Name);
        ASSERT_NE(Func, nullptr);
        ASSERT_TRUE(Func->isCompiledFunction());
        auto Res = ExecEngine.invoke(Func, {}, {});
        ASSERT_TRUE(Res);
        ASSERT_EQ(Res->size(), 1u);
        EXPECT_EQ((*Res)[0].first.get<uint64_t>(), Expected) << Name;
      };

      auto CheckFuncF32 = [&](std::string_view Name, float Expected) {
        const auto *Func = Inst->findFuncExports(Name);
        ASSERT_NE(Func, nullptr);
        ASSERT_TRUE(Func->isCompiledFunction());
        auto Res = ExecEngine.invoke(Func, {}, {});
        ASSERT_TRUE(Res);
        ASSERT_EQ(Res->size(), 1u);
        EXPECT_FLOAT_EQ((*Res)[0].first.get<float>(), Expected) << Name;
      };

      CheckFuncI32("i32_store", 15u);
      CheckFuncI32("i32_store8", 25u);
      CheckFuncI32("i32_store16", 35u);
      CheckFuncI64("i64_store", 45u);
      CheckFuncI64("i64_store8", 55u);
      CheckFuncI64("i64_store16", 65u);
      CheckFuncI64("i64_store32", 75u);
      CheckFuncF32("f32_store", 3.5f);
    }

    const ScopedTempFile Artifact("AOTAtomicStoreTest", WASMEDGE_LIB_EXTENSION);
    Conf.getCompilerConfigure().setOutputFormat(
        CompilerConfigure::OutputFormat::Native);
    Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
    {
      Loader::Loader LoaderEngine(Conf);
      Validator::Validator ValidatorEngine(Conf);
      LLVM::Compiler Compiler(Conf);
      LLVM::CodeGen CodeGen(Conf);

      auto Module = LoaderEngine.parseModule(Wasm);
      ASSERT_TRUE(Module);
      ASSERT_TRUE(ValidatorEngine.validate(**Module));
      auto Data = Compiler.compile(**Module, LLVM::Compiler::Consumer::CodeGen);
      ASSERT_TRUE(Data);
      ASSERT_TRUE(CodeGen.codegen(Wasm, std::move(*Data), Artifact.get()));
    }

    VM::VM VM(Conf);
    ASSERT_TRUE(VM.loadWasm(Artifact.get()));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());

    auto CheckAOTI32 = [&](std::string_view Name, uint32_t Expected) {
      auto Res = VM.execute(Name);
      ASSERT_TRUE(Res) << Name;
      ASSERT_EQ(Res->size(), 1u);
      EXPECT_EQ((*Res)[0].first.get<uint32_t>(), Expected) << Name;
    };
    auto CheckAOTI64 = [&](std::string_view Name, uint64_t Expected) {
      auto Res = VM.execute(Name);
      ASSERT_TRUE(Res) << Name;
      ASSERT_EQ(Res->size(), 1u);
      EXPECT_EQ((*Res)[0].first.get<uint64_t>(), Expected) << Name;
    };
    auto CheckAOTF32 = [&](std::string_view Name, float Expected) {
      auto Res = VM.execute(Name);
      ASSERT_TRUE(Res) << Name;
      ASSERT_EQ(Res->size(), 1u);
      EXPECT_FLOAT_EQ((*Res)[0].first.get<float>(), Expected) << Name;
    };

    CheckAOTI32("i32_store", 15u);
    CheckAOTI32("i32_store8", 25u);
    CheckAOTI32("i32_store16", 35u);
    CheckAOTI64("i64_store", 45u);
    CheckAOTI64("i64_store8", 55u);
    CheckAOTI64("i64_store16", 65u);
    CheckAOTI64("i64_store32", 75u);
    CheckAOTF32("f32_store", 3.5f);

    VM.cleanup();
  }

  // Compiled code on 32-bit ARM does not trap here.
#if !defined(__arm__)
  {
    // An atomic RMW that leaves memory unchanged and whose result is unused
    // must still trap on an out-of-bounds address in JIT and AOT (issue #5520).
    // (module
    //   (memory 1)
    //   (func (export "or16") (result i32)
    //     (drop
    //       (i32.atomic.rmw16.or_u offset=1 (i32.const 65535) (i32.const 0)))
    //     (i32.const 5))
    //   (func (export "add32") (result i32)
    //     (drop (i32.atomic.rmw.add offset=1 (i32.const 65535) (i32.const 0)))
    //     (i32.const 5))
    //   (func (export "sub8") (result i32)
    //     (drop
    //       (i32.atomic.rmw8.sub_u offset=1 (i32.const 65535) (i32.const 0)))
    //     (i32.const 5))
    //   (func (export "xor64") (result i32)
    //     (drop (i64.atomic.rmw.xor offset=1 (i32.const 65535) (i64.const 0)))
    //     (i32.const 5))
    //   (func (export "and32u") (result i32)
    //     (drop (i64.atomic.rmw32.and_u offset=1 (i32.const 65535)
    //       (i64.const -1)))
    //     (i32.const 5)))
    std::array<WasmEdge::Byte, 153> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
        0x00, 0x01, 0x7f, 0x03, 0x06, 0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x05,
        0x03, 0x01, 0x00, 0x01, 0x07, 0x28, 0x05, 0x04, 0x6f, 0x72, 0x31, 0x36,
        0x00, 0x00, 0x05, 0x61, 0x64, 0x64, 0x33, 0x32, 0x00, 0x01, 0x04, 0x73,
        0x75, 0x62, 0x38, 0x00, 0x02, 0x05, 0x78, 0x6f, 0x72, 0x36, 0x34, 0x00,
        0x03, 0x06, 0x61, 0x6e, 0x64, 0x33, 0x32, 0x75, 0x00, 0x04, 0x0a, 0x51,
        0x05, 0x0f, 0x00, 0x41, 0xff, 0xff, 0x03, 0x41, 0x00, 0xfe, 0x36, 0x01,
        0x01, 0x1a, 0x41, 0x05, 0x0b, 0x0f, 0x00, 0x41, 0xff, 0xff, 0x03, 0x41,
        0x00, 0xfe, 0x1e, 0x02, 0x01, 0x1a, 0x41, 0x05, 0x0b, 0x0f, 0x00, 0x41,
        0xff, 0xff, 0x03, 0x41, 0x00, 0xfe, 0x27, 0x00, 0x01, 0x1a, 0x41, 0x05,
        0x0b, 0x0f, 0x00, 0x41, 0xff, 0xff, 0x03, 0x42, 0x00, 0xfe, 0x3b, 0x03,
        0x01, 0x1a, 0x41, 0x05, 0x0b, 0x0f, 0x00, 0x41, 0xff, 0xff, 0x03, 0x42,
        0x7f, 0xfe, 0x32, 0x02, 0x01, 0x1a, 0x41, 0x05, 0x0b};
    const std::array<std::string_view, 5> Names{"or16"sv, "add32"sv, "sub8"sv,
                                                "xor64"sv, "and32u"sv};

    Configure Conf;
    Conf.addProposal(Proposal::Threads);

    {
      auto Mod = compileToJIT(Conf, Wasm);
      ASSERT_NE(Mod, nullptr);

      Executor::Executor ExecEngine(Conf);
      Runtime::StoreManager Store;
      auto InstOrErr = ExecEngine.instantiateModule(Store, *Mod);
      ASSERT_TRUE(InstOrErr);
      auto Inst = std::move(*InstOrErr);

      for (const auto Name : Names) {
        const auto *Func = Inst->findFuncExports(Name);
        ASSERT_NE(Func, nullptr);
        ASSERT_TRUE(Func->isCompiledFunction());
        auto Res = ExecEngine.invoke(Func, {}, {});
        ASSERT_FALSE(Res) << Name << " returned instead of trapping in JIT";
        EXPECT_EQ(Res.error(), ErrCode::Value::MemoryOutOfBounds) << Name;
      }
    }

    const ScopedTempFile Artifact("AOTAtomicRMWTest", WASMEDGE_LIB_EXTENSION);
    Conf.getCompilerConfigure().setOutputFormat(
        CompilerConfigure::OutputFormat::Native);
    Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
    {
      Loader::Loader LoaderEngine(Conf);
      Validator::Validator ValidatorEngine(Conf);
      LLVM::Compiler Compiler(Conf);
      LLVM::CodeGen CodeGen(Conf);

      auto Module = LoaderEngine.parseModule(Wasm);
      ASSERT_TRUE(Module);
      ASSERT_TRUE(ValidatorEngine.validate(**Module));
      auto Data = Compiler.compile(**Module, LLVM::Compiler::Consumer::CodeGen);
      ASSERT_TRUE(Data);
      ASSERT_TRUE(CodeGen.codegen(Wasm, std::move(*Data), Artifact.get()));
    }

    VM::VM VM(Conf);
    ASSERT_TRUE(VM.loadWasm(Artifact.get()));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());
    for (const auto Name : Names) {
      auto Res = VM.execute(Name);
      ASSERT_FALSE(Res) << Name << " returned instead of trapping in AOT";
      EXPECT_EQ(Res.error(), ErrCode::Value::MemoryOutOfBounds) << Name;
    }
    VM.cleanup();
  }
#endif
}

TEST(LLVMRegressionTest, CompileUnderThreadLimit) {
  // Test a compilation in a process that cannot start a thread. It succeeds and
  // does not try to start the collector. The code then runs. The linker of a
  // native output needs threads itself, so the test uses the JIT.
#if defined(__SANITIZE_ADDRESS__)
  GTEST_SKIP() << "the leak check at exit needs a thread";
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
  GTEST_SKIP() << "the leak check at exit needs a thread";
#endif
#endif
#if !WASMEDGE_OS_WINDOWS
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
        // (module
        //   (type (func (result i32)))
        //   (export "f" (func 0))
        //   (func (type 0) (i32.const 42)))
        const std::array<Byte, 34> Wasm{
            0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01,
            0x05, 0x01, 0x60, 0x00, 0x01, 0x7f, 0x03, 0x02, 0x01,
            0x00, 0x07, 0x05, 0x01, 0x01, 0x66, 0x00, 0x00, 0x0a,
            0x06, 0x01, 0x04, 0x00, 0x41, 0x2a, 0x0b};
        Configure Conf;
        Conf.getRuntimeConfigure().setRunMode(RunMode::JIT);
        {
          auto Module = Loader::Loader(Conf).parseModule(Wasm);
          EXPECT_TRUE(Module);
          EXPECT_TRUE(Validator::Validator(Conf).validate(**Module));
          EXPECT_TRUE(LLVM::Compiler(Conf).compile(
              **Module, LLVM::Compiler::Consumer::JIT));
        }
        auto &Ctrl = *Runtime::RefHeap::getGlobal()->getController();
        EXPECT_EQ(Ctrl.getWorkerState(), GC::WorkerState::NotStarted);

        VM::VM VM(Conf);
        const auto Got = VM.runWasmFile(Wasm, "f");
        EXPECT_TRUE(Got);
        if (Got) {
          EXPECT_EQ((*Got)[0].first.get<uint32_t>(), 42U);
        }
        EXPECT_EQ(Ctrl.getWorkerState(), GC::WorkerState::Failed);
        return 0;
      },
      60s, Limits);
  if (Res.ExitCode == kNoLimit) {
    GTEST_SKIP() << "this host or user has no thread limit for a process";
  }
  EXPECT_FALSE(Res.TimedOut);
  EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
#else
  GTEST_SKIP() << "the thread limit needs a POSIX host";
#endif
}

// The IR between the atomic stores of the constants `From` and `From` + 1. The
// names of the values and the blocks are numbers in the order of their first
// use, so they do not depend on the code around the fragment.
std::string getFragment(const std::string &IR, uint32_t From) {
  const auto FindStore = [&](uint32_t Value) {
    return IR.find("store atomic volatile i32 " + std::to_string(Value) + ",");
  };
  const auto Start = FindStore(From), End = FindStore(From + 1);
  if (Start == std::string::npos || End == std::string::npos || Start > End) {
    ADD_FAILURE() << "no fragment " << From;
    return {};
  }
  const auto First = IR.find('\n', Start) + 1;
  std::istringstream Lines(IR.substr(First, IR.rfind('\n', End) + 1 - First));
  static const std::regex Comment(" *;.*"), Label("^([-\\w.$]+):"),
      Number("([#!])\\d+"), Name("%[-\\w.$]+");
  std::map<std::string, size_t> Names;
  std::string Res, Line;
  while (std::getline(Lines, Line)) {
    Line = std::regex_replace(Line, Comment, "");
    Line = std::regex_replace(Line, Label, "%$1:");
    Line = std::regex_replace(Line, Number, "$1N");
    for (std::smatch Match; std::regex_search(Line, Match, Name);
         Line = Match.suffix()) {
      const auto Index = Names.emplace(Match.str(), Names.size()).first->second;
      Res += Match.prefix().str() + "%" + std::to_string(Index);
    }
    Res += Line + '\n';
  }
  return Res;
}

TEST(LLVMRegressionTest, NumericOpcodesKeepTheirIR) {
  // Test that the compiler emits the recorded IR for instructions that hold no
  // reference. The options of the compiler do not change it.
  //
  //   1.  A global.set.
  //   2.  An i32.load.
  //   3.  A direct call of a local function.
  //
  // Each file has the IR of one LLVM version on x86-64 Linux. To record the one
  // of the LLVM version in use, set WASMEDGE_UPDATE_IR=1.
#if defined(__x86_64__) && WASMEDGE_OS_LINUX
  // (module
  //   (memory 1 1 shared)
  //   (global $g (mut i32) (i32.const 0))
  //   (func $next (param i32) (result i32)
  //     (i32.add (local.get 0) (i32.const 1)))
  //   (func (export "f") (param i32)
  //     (i32.atomic.store (i32.const 0) (i32.const 0x5a5a0001))
  //     (global.set $g (local.get 0))
  //     (i32.atomic.store (i32.const 0) (i32.const 0x5a5a0002))
  //     (local.set 0 (i32.load offset=8 (local.get 0)))
  //     (i32.atomic.store (i32.const 0) (i32.const 0x5a5a0003))
  //     (local.set 0 (call $next (local.get 0)))
  //     (i32.atomic.store (i32.const 0) (i32.const 0x5a5a0004))))
  const std::array<Byte, 125> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0a, 0x02, 0x60,
      0x01, 0x7f, 0x01, 0x7f, 0x60, 0x01, 0x7f, 0x00, 0x03, 0x03, 0x02, 0x00,
      0x01, 0x05, 0x04, 0x01, 0x03, 0x01, 0x01, 0x06, 0x06, 0x01, 0x7f, 0x01,
      0x41, 0x00, 0x0b, 0x07, 0x05, 0x01, 0x01, 0x66, 0x00, 0x01, 0x0a, 0x4d,
      0x02, 0x07, 0x00, 0x20, 0x00, 0x41, 0x01, 0x6a, 0x0b, 0x43, 0x00, 0x41,
      0x00, 0x41, 0x81, 0x80, 0xe8, 0xd2, 0x05, 0xfe, 0x17, 0x02, 0x00, 0x20,
      0x00, 0x24, 0x00, 0x41, 0x00, 0x41, 0x82, 0x80, 0xe8, 0xd2, 0x05, 0xfe,
      0x17, 0x02, 0x00, 0x20, 0x00, 0x28, 0x02, 0x08, 0x21, 0x00, 0x41, 0x00,
      0x41, 0x83, 0x80, 0xe8, 0xd2, 0x05, 0xfe, 0x17, 0x02, 0x00, 0x20, 0x00,
      0x10, 0x00, 0x21, 0x00, 0x41, 0x00, 0x41, 0x84, 0x80, 0xe8, 0xd2, 0x05,
      0xfe, 0x17, 0x02, 0x00, 0x0b};
  const auto Compile = [&Wasm](bool IsInterruptible) {
    Configure Conf;
    Conf.addProposal(Proposal::Threads);
    Conf.getCompilerConfigure().setInterruptible(IsInterruptible);
    // The optimizer moves code across the markers.
    Conf.getCompilerConfigure().setOptimizationLevel(
        CompilerConfigure::OptimizationLevel::O0);
    const auto IR = compileToIR(Conf, Wasm);
    std::string Res;
    for (const auto &[Title, From] :
         {std::pair{"global.set", 0x5a5a0001U},
          std::pair{"i32.load", 0x5a5a0002U}, std::pair{"call", 0x5a5a0003U}}) {
      Res += "; "s + Title + '\n' + getFragment(IR, From);
    }
    return Res;
  };

  const auto Path = u8path(WASMEDGE_TEST_FIXTURE_DIR "/numeric-ir-llvm" +
                           std::to_string(WASMEDGE_TEST_LLVM_VERSION) + ".txt");
  if (std::getenv("WASMEDGE_UPDATE_IR") != nullptr) {
    std::ofstream(Path, std::ios::binary) << Compile(false);
  }
  std::ifstream In(Path, std::ios::binary);
  const std::string Recorded{std::istreambuf_iterator<char>(In),
                             std::istreambuf_iterator<char>()};
  if (!In.is_open()) {
    GTEST_SKIP() << "no file has the IR of this LLVM version";
  }
  EXPECT_EQ(Compile(false), Recorded);
  EXPECT_EQ(Compile(true), Recorded);
#else
  GTEST_SKIP() << "the IR is of x86-64 Linux";
#endif
}

// Name of a type of the table of the wire types in the IR.
template <typename T> std::string getWireName() {
  if constexpr (std::is_void_v<T>) {
    return "void";
  } else if constexpr (std::is_same_v<T, uint32_t>) {
    return "i32";
  } else if constexpr (std::is_same_v<T, uint64_t>) {
    return "i64";
  } else {
    static_assert(std::is_pointer_v<T>);
    return "ptr";
  }
}

template <typename RetT, typename... ArgsT>
std::string getWireTypes(RetT (*)(ArgsT...)) {
  std::string Res = getWireName<RetT>() + "(";
  ((Res += getWireName<ArgsT>() + ","), ...);
  return Res + ")";
}

// Types of each call of the intrinsic in code with no optimization, in the same
// form.
std::set<std::string> getCallTypes(const std::string &IR,
                                   Executable::Intrinsics Index) {
  const std::regex Call("i64 0, i64 " +
                        std::to_string(static_cast<uint32_t>(Index)) +
                        "\\n +(%[-\\w.$]+) = load ptr, [^\\n]*\\n"
                        "(?:[^\\n]*\\n){0,8}?"
                        "[^\\n]*call ([^\\n%]*) \\1\\(([^\\n]*)\\)");
  static const std::regex Arg(" ?(\\w+) [^,]*,?");
  std::set<std::string> Types;
  for (std::sregex_iterator It(IR.begin(), IR.end(), Call), End; It != End;
       ++It) {
    Types.insert((*It)[2].str() + "(" +
                 std::regex_replace((*It)[3].str(), Arg, "$1,") + ")");
  }
  return Types;
}

TEST(LLVMRegressionTest, EmittedIntrinsicWireTypes) {
  // Test that each emitted call of an intrinsic has the types of the table of
  // the wire types.
  //
  //   1.  The safepoint poll.
  //   2.  The coherent store of a global.set and a table.set.
  //   3.  The start of a catch, a catch_ref, and a catch_all_ref clause.
  // (module
  //   (func (export "leaf") (result i32) (i32.const 42))
  //   (func (export "nest") (param i32)
  //     (loop (loop (br_if 0 (local.get 0))) (br_if 0 (local.get 0)))))
  const std::array<Byte, 66> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x02,
      0x60, 0x00, 0x01, 0x7f, 0x60, 0x01, 0x7f, 0x00, 0x03, 0x03, 0x02,
      0x00, 0x01, 0x07, 0x0f, 0x02, 0x04, 0x6c, 0x65, 0x61, 0x66, 0x00,
      0x00, 0x04, 0x6e, 0x65, 0x73, 0x74, 0x00, 0x01, 0x0a, 0x17, 0x02,
      0x04, 0x00, 0x41, 0x2a, 0x0b, 0x10, 0x00, 0x03, 0x40, 0x03, 0x40,
      0x20, 0x00, 0x0d, 0x00, 0x0b, 0x20, 0x00, 0x0d, 0x00, 0x0b, 0x0b};
  Configure Conf;
  Conf.getCompilerConfigure().setOptimizationLevel(
      CompilerConfigure::OptimizationLevel::O0);
  const auto IR = compileToIR(Conf, Wasm);

  // 1.
  using Wire = LLVM::IntrinsicWire<Executable::Intrinsics::kGCSafepoint>::Type;
  EXPECT_EQ(getCallTypes(IR, Executable::Intrinsics::kGCSafepoint),
            std::set<std::string>{getWireTypes(static_cast<Wire *>(nullptr))});

  // 2.
  // (module
  //   (table $t 1 funcref)
  //   (global $g (mut funcref) (ref.null func))
  //   (func (export "f") (param i32)
  //     (global.set $g (ref.null func))
  //     (table.set $t (local.get 0) (ref.null func))))
  const std::array<Byte, 56> StoreWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
      0x01, 0x7f, 0x00, 0x03, 0x02, 0x01, 0x00, 0x04, 0x04, 0x01, 0x70, 0x00,
      0x01, 0x06, 0x06, 0x01, 0x70, 0x01, 0xd0, 0x70, 0x0b, 0x07, 0x05, 0x01,
      0x01, 0x66, 0x00, 0x00, 0x0a, 0x0e, 0x01, 0x0c, 0x00, 0xd0, 0x70, 0x24,
      0x00, 0x20, 0x00, 0xd0, 0x70, 0x26, 0x00, 0x0b};
  using StoreWire =
      LLVM::IntrinsicWire<Executable::Intrinsics::kCoherentRefStore>::Type;
  EXPECT_EQ(
      getCallTypes(compileToIR(Conf, StoreWasm),
                   Executable::Intrinsics::kCoherentRefStore),
      std::set<std::string>{getWireTypes(static_cast<StoreWire *>(nullptr))});

  // 3.
  // (module
  //   (tag $t (param i32))
  //   (func (export "f")
  //     (block $d (result exnref)
  //       (block $b (result i32 exnref)
  //         (block $a (result i32)
  //           (try_table (catch $t $a) (catch_ref $t $b) (catch_all_ref $d)
  //             (throw $t (i32.const 1)))
  //           (return))
  //         (return))
  //       (return))
  //     (drop)))
  const std::array<Byte, 74> CatchWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x03,
      0x60, 0x01, 0x7f, 0x00, 0x60, 0x00, 0x00, 0x60, 0x00, 0x02, 0x7f,
      0x69, 0x03, 0x02, 0x01, 0x01, 0x0d, 0x03, 0x01, 0x00, 0x00, 0x07,
      0x05, 0x01, 0x01, 0x66, 0x00, 0x00, 0x0a, 0x21, 0x01, 0x1f, 0x00,
      0x02, 0x69, 0x02, 0x02, 0x02, 0x7f, 0x1f, 0x40, 0x03, 0x00, 0x00,
      0x00, 0x01, 0x00, 0x01, 0x03, 0x02, 0x41, 0x01, 0x08, 0x00, 0x0b,
      0x0f, 0x0b, 0x0f, 0x0b, 0x0f, 0x0b, 0x1a, 0x0b};
  using CatchWire =
      LLVM::IntrinsicWire<Executable::Intrinsics::kCatchPop>::Type;
  EXPECT_EQ(
      getCallTypes(compileToIR(Conf, CatchWasm),
                   Executable::Intrinsics::kCatchPop),
      std::set<std::string>{getWireTypes(static_cast<CatchWire *>(nullptr))});
}

TEST(LLVMRegressionTest, InlinedPollKeepsItsAddress) {
  // Test that the polls at the entry, in a loop, and of an inlined callee in
  // the loop use one load of the address of the poll word. (module
  //   (func)
  //   (func (export "f") (param i32)
  //     (loop (call 0)
  //       (br_if 0 (local.tee 0 (i32.sub (local.get 0) (i32.const 1)))))))
  const std::array<Byte, 53> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02,
      0x60, 0x00, 0x00, 0x60, 0x01, 0x7f, 0x00, 0x03, 0x03, 0x02, 0x00,
      0x01, 0x07, 0x05, 0x01, 0x01, 0x66, 0x00, 0x01, 0x0a, 0x15, 0x02,
      0x02, 0x00, 0x0b, 0x10, 0x00, 0x03, 0x40, 0x10, 0x00, 0x20, 0x00,
      0x41, 0x01, 0x6b, 0x22, 0x00, 0x0d, 0x00, 0x0b, 0x0b};
  const auto IR = compileToIR(Configure(), Wasm);
  const auto Start = IR.find("@f1(");
  ASSERT_NE(Start, std::string::npos);
  const auto Code = IR.substr(Start, IR.find("\n}\n", Start) - Start);
  EXPECT_EQ(Code.find("@f0("), std::string::npos);
  // The code is not interruptible, so each such load is a poll.
  static const std::regex Poll("load atomic i32, ptr (%[-\\w.$]+) monotonic");
  std::vector<std::string> Addresses;
  for (std::sregex_iterator It(Code.begin(), Code.end(), Poll), End; It != End;
       ++It) {
    Addresses.push_back((*It)[1].str());
  }
  ASSERT_EQ(Addresses.size(), 3U);
#if WASMEDGE_TEST_LLVM_VERSION >= 23
  // LLVM 23 loads the address again for the inlined callee.
  Addresses.pop_back();
#endif
  EXPECT_EQ(Addresses,
            std::vector<std::string>(Addresses.size(), Addresses.front()));
}

// (module
//   (import "host" "run" (func $run))
//   (global $r (mut anyref) (ref.null any))
//   (global $v (mut v128) (v128.const i64x2 0 0))
//   (global $n (mut i32) (i32.const 0))
//   (func (export "mixed") (local i32 v128)
//     (global.get $r) (global.get $v) (global.get $n)
//     (call $run)
//     (global.set $n) (global.set $v) (global.set $r))
//   (func (export "numbers") (param i32 v128)
//     (global.get $v) (global.get $n)
//     (call $run)
//     (global.set $n) (global.set $v))
//   (func (export "many") (param anyref) (local anyref)
//     (local.set 1 (local.get 0))
//     (global.get $r)
//     (call $run)
//     (global.set $r)))
const std::array<Byte, 157> SpillWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x03, 0x60,
    0x00, 0x00, 0x60, 0x02, 0x7f, 0x7b, 0x00, 0x60, 0x01, 0x6e, 0x00, 0x02,
    0x0c, 0x01, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x03, 0x72, 0x75, 0x6e, 0x00,
    0x00, 0x03, 0x04, 0x03, 0x00, 0x01, 0x02, 0x06, 0x20, 0x03, 0x6e, 0x01,
    0xd0, 0x6e, 0x0b, 0x7b, 0x01, 0xfd, 0x0c, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0b,
    0x7f, 0x01, 0x41, 0x00, 0x0b, 0x07, 0x1a, 0x03, 0x05, 0x6d, 0x69, 0x78,
    0x65, 0x64, 0x00, 0x01, 0x07, 0x6e, 0x75, 0x6d, 0x62, 0x65, 0x72, 0x73,
    0x00, 0x02, 0x04, 0x6d, 0x61, 0x6e, 0x79, 0x00, 0x03, 0x0a, 0x32, 0x03,
    0x14, 0x02, 0x01, 0x7f, 0x01, 0x7b, 0x23, 0x00, 0x23, 0x01, 0x23, 0x02,
    0x10, 0x00, 0x24, 0x02, 0x24, 0x01, 0x24, 0x00, 0x0b, 0x0c, 0x00, 0x23,
    0x01, 0x23, 0x02, 0x10, 0x00, 0x24, 0x02, 0x24, 0x01, 0x0b, 0x0e, 0x01,
    0x01, 0x6e, 0x20, 0x00, 0x21, 0x01, 0x23, 0x00, 0x10, 0x00, 0x24, 0x00,
    0x0b};

// Code of the function `Name` of `SpillWasm` after the optimization, with its
// blocks.
std::string getSpillCode(CompilerConfigure::OptimizationLevel Level,
                         std::string_view Name) {
  Configure Conf;
  Conf.getCompilerConfigure().setOptimizationLevel(Level);
  const auto IR = compileToIR(Conf, SpillWasm);
  const auto Start = IR.find("@"s + std::string(Name) + "(");
  const auto End = IR.find("\n}\n", Start);
  if (Start == std::string::npos || End == std::string::npos) {
    ADD_FAILURE() << "no function " << Name;
    return {};
  }
  return IR.substr(Start, End - Start);
}

size_t countMatches(const std::string &Text, const std::string &Pattern) {
  const std::regex Re(Pattern);
  return static_cast<size_t>(
      std::distance(std::sregex_iterator(Text.begin(), Text.end(), Re),
                    std::sregex_iterator()));
}

// The first group of the only match.
std::string getMatch(const std::string &Text, const std::string &Pattern) {
  EXPECT_EQ(countMatches(Text, Pattern), 1U) << Pattern;
  std::smatch Match;
  std::regex_search(Text, Match, std::regex(Pattern));
  return Match.empty() ? "" : Match[1].str();
}

// Names in the IR of the frame and of its slots, which need `Count` words.
struct SpillNames {
  SpillNames(const std::string &Code, uint32_t Count)
      : Frame(getMatch(Code, "(%[-\\w.$]+) = alloca %ShadowFrame, align")),
        Slots(getMatch(Code, "(%[-\\w.$]+) = alloca " +
                                 (Count == 1 ? "i64"s
                                             : "\\[" + std::to_string(Count) +
                                                   " x i64\\]") +
                                 ", align 8")) {}
  std::string Frame, Slots;
};

constexpr std::array SpillLevels{CompilerConfigure::OptimizationLevel::O2,
                                 CompilerConfigure::OptimizationLevel::O3};

TEST(LLVMRegressionTest, ShadowFrameHoldsOnlyReferences) {
  // Test the frame around a call in optimized code.
  //
  //   1.  With a live reference, a live v128, and a live i32, the code stores
  //       the reference to the only slot, which has 64 bits.
  //   2.  With live numbers only, the code has no frame.
  for (const auto Level : SpillLevels) {
    SCOPED_TRACE(static_cast<uint32_t>(Level));
    // 1.
    const auto Mixed = getSpillCode(Level, "f1");
    const SpillNames Names(Mixed, 1);
    EXPECT_EQ(countMatches(Mixed, "store i64 %[-\\w.$]+, ptr " + Names.Slots +
                                      ", align 8"),
              1U);
    EXPECT_EQ(countMatches(Mixed, "store i32 1, ptr"), 1U);
    EXPECT_EQ(countMatches(Mixed, "store atomic ptr [^\\n]* release"), 2U);

    // 2.
    const auto Numbers = getSpillCode(Level, "f2");
    EXPECT_EQ(countMatches(Numbers, "ShadowFrame"), 0U);
    EXPECT_EQ(countMatches(Numbers, "alloca (i64|\\[\\d+ x i64\\])"), 0U);
    EXPECT_EQ(countMatches(Numbers, "store atomic"), 0U);
  }
}

TEST(LLVMRegressionTest, ShadowHeadIsPublishedLast) {
  // Test the order of the stores around a call in optimized code.
  //
  //   1.  The stores to the slots and to the header come before the release
  //       store of the frame to the head, and that one before the call. The
  //       function stores the address of the slots once, before the frames.
  //   2.  After the call, the first store is the release store of the previous
  //       frame to the head.
  for (const auto Level : SpillLevels) {
    SCOPED_TRACE(static_cast<uint32_t>(Level));
    const auto Code = getSpillCode(Level, "f3");
    const SpillNames Names(Code, 3);
    const std::regex Publish("store atomic ptr " + Names.Frame +
                             ", ptr (%[-\\w.$]+) release");
    std::vector<std::smatch> Pushes(
        std::sregex_iterator(Code.begin(), Code.end(), Publish),
        std::sregex_iterator());
    // One at the poll of the entry and one at the call.
    ASSERT_EQ(Pushes.size(), 2U);
    const std::string SetSlots = "store ptr " + Names.Slots + ", ptr %";
    EXPECT_EQ(countMatches(Code, SetSlots), 1U);
    EXPECT_LT(Code.find(SetSlots), static_cast<size_t>(Pushes[0].position()));
    for (const auto &Push : Pushes) {
      const auto At = static_cast<size_t>(Push.position());
      const auto Block = Code.rfind("\n\n", At);
      ASSERT_NE(Block, std::string::npos);
      const auto Before = Code.substr(Block, At - Block);
      const auto After = Code.substr(At + static_cast<size_t>(Push.length()),
                                     Code.find("\n\n", At) - At -
                                         static_cast<size_t>(Push.length()));

      // 1.
      const std::string Head = Push[1].str();
      const auto Prev = getMatch(Before, "store ptr (%[-\\w.$]+), ptr " +
                                             Names.Frame + ", align");
      EXPECT_EQ(countMatches(Code, Prev + " = load ptr, ptr " + Head + ","),
                1U);
      EXPECT_EQ(countMatches(Before, "store i32 [123], ptr %"), 1U);
      EXPECT_GE(countMatches(Before, "store (i64|<\\d x i64>) %"), 1U);

      // 2.
      const auto Call = After.rfind("call ");
      const auto Store = After.find("store ");
      ASSERT_NE(Call, std::string::npos);
      ASSERT_NE(Store, std::string::npos);
      EXPECT_LT(Call, Store);
      EXPECT_EQ(
          After.find("store atomic ptr " + Prev + ", ptr " + Head + " release"),
          Store);
    }
  }
}

// What a function of `getManyRefsWasm` has many of.
enum class ManyRefs {
  // Reference locals and calls.
  LocalsAndCalls,
  // References on the operand stack and calls.
  OperandsAndCalls,
  // References on the operand stack and loops.
  OperandsAndLoops,
  // Same, and each loop is in an arm of an if.
  OperandsAndArms,
  // References that each block takes and returns, and a call in each block.
  BlockValues,
  // References that each if takes and returns. The arm before the call puts
  // another value at the place of the first one.
  ElseValues,
  // References that each block takes and returns one place lower, by a br_if
  // and the end of the block. A call and a drop are in each block.
  BranchValues,
  // References that each block returns one place lower by a br after a call.
  LowerValues,
};

// A module with a function that has `Num` references and `Num` sites.
std::vector<Byte> getManyRefsWasm(ManyRefs Kind, uint32_t Num) {
  using Bytes = std::vector<Byte>;
  const auto Append = [](Bytes &To, const Bytes &From) {
    To.insert(To.end(), From.begin(), From.end());
  };
  const auto AppendNum = [](Bytes &To, uint64_t N) {
    do {
      To.push_back(static_cast<Byte>((N & 0x7F) | (N > 0x7F ? 0x80 : 0)));
      N >>= 7;
    } while (N > 0);
  };
  const auto AppendSection = [&](Bytes &To, Byte Id, const Bytes &Content) {
    To.push_back(Id);
    AppendNum(To, Content.size());
    Append(To, Content);
  };
  const bool HasLocals = Kind == ManyRefs::LocalsAndCalls;
  const bool IsLower =
      Kind == ManyRefs::BranchValues || Kind == ManyRefs::LowerValues;

  // (type (func)) (type (func (param anyref))), and three types with `Num` or
  // `Num` + 1 anyref parameters. They return `Num`, one, and `Num` anyref. Then
  // (type (func (param anyref i32))).
  Bytes Types{0x06, 0x60, 0x00, 0x00, 0x60, 0x01, 0x6e, 0x00};
  for (const auto &[NumParams, NumResults] :
       {std::pair{Num, Num}, {Num, 1U}, {Num + 1, Num}}) {
    Types.push_back(0x60);
    for (const uint32_t N : {NumParams, NumResults}) {
      AppendNum(Types, N);
      Types.insert(Types.end(), N, 0x6e);
    }
  }
  Append(Types, {0x60, 0x02, 0x6e, 0x7f, 0x00});

  // (func (type 1) (local anyref ...) ...), or (type 5) for a br_if
  Bytes Body;
  AppendNum(Body, HasLocals ? 1 : 0);
  if (HasLocals) {
    AppendNum(Body, Num);
    Body.push_back(0x6e);
  } else {
    for (uint32_t I = 0; I < (IsLower ? 2 * Num : Num); ++I) {
      Append(Body, {0x20, 0x00});
    }
  }
  for (uint32_t I = 0; I < Num; ++I) {
    switch (Kind) {
    case ManyRefs::LocalsAndCalls:
    case ManyRefs::OperandsAndCalls:
      // (call 0)
      Append(Body, {0x10, 0x00});
      break;
    case ManyRefs::OperandsAndLoops:
      // (loop)
      Append(Body, {0x03, 0x40, 0x0b});
      break;
    case ManyRefs::OperandsAndArms:
      // (if (ref.is_null (local.get 0)) (then (loop)))
      Append(Body, {0x20, 0x00, 0xd1, 0x04, 0x40, 0x03, 0x40, 0x0b, 0x0b});
      break;
    case ManyRefs::BlockValues:
      // (block (type 2) (call 0))
      Append(Body, {0x02, 0x02, 0x10, 0x00, 0x0b});
      break;
    case ManyRefs::ElseValues:
      // (if (type 2) (ref.is_null (local.get 0))
      //   (then (block (type 3) (br 0)) (drop) (unreachable))
      //   (else (call 0)))
      Append(Body, {0x20, 0x00, 0xd1, 0x04, 0x02, 0x02, 0x03, 0x0c, 0x00, 0x0b,
                    0x1a, 0x00, 0x05, 0x10, 0x00, 0x0b});
      break;
    case ManyRefs::BranchValues:
      // (block (type 4) (br_if 0 (local.get 1)) (call 0) (drop))
      Append(Body,
             {0x02, 0x04, 0x20, 0x01, 0x0d, 0x00, 0x10, 0x00, 0x1a, 0x0b});
      break;
    case ManyRefs::LowerValues:
      // (block (type 4) (call 0) (br 0))
      Append(Body, {0x02, 0x04, 0x10, 0x00, 0x0c, 0x00, 0x0b});
      break;
    }
  }
  if (!HasLocals) {
    Body.insert(Body.end(), Num, 0x1a);
  }
  Body.push_back(0x0b);

  Bytes Code{0x02, 0x02, 0x00, 0x0b};
  AppendNum(Code, Body.size());
  Append(Code, Body);
  Bytes Wasm{0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};
  AppendSection(Wasm, 0x01, Types);
  AppendSection(
      Wasm, 0x03,
      {0x02, 0x00, Kind == ManyRefs::BranchValues ? Byte{5} : Byte{1}});
  AppendSection(Wasm, 0x0a, Code);
  return Wasm;
}

TEST(LLVMRegressionTest, HomeSlotsStartAsNull) {
  // Test a function that keeps each reference in its own shadow slot.
  //
  //   1.  It sets each slot to zero at its entry.
  //   2.  It does so with no call to the C library, so each linker accepts the
  //       code in each format at O0 and O3.
  constexpr uint32_t Num = 300;

  // 1. The references are operands, because null locals store zero as well.
  {
    Configure Conf;
    Conf.getCompilerConfigure().setOptimizationLevel(
        CompilerConfigure::OptimizationLevel::O0);
    const auto IR =
        compileToIR(Conf, getManyRefsWasm(ManyRefs::OperandsAndCalls, Num));
    EXPECT_EQ(IR.find("@llvm.memset"), std::string::npos);
    std::smatch Array;
    ASSERT_TRUE(std::regex_search(
        IR, Array,
        std::regex("(%[\\w.]+) = alloca i64, i64 (\\d+), align 8\n")));
    const auto Slots = std::stoull(Array[2].str());
    EXPECT_GE(Slots, Num);
    // The code before the first poll.
    const auto Start = static_cast<size_t>(Array.position());
    const auto Poll = IR.find(" = load atomic i32, ptr ", Start);
    ASSERT_NE(Poll, std::string::npos);
    const auto Entry = IR.substr(Start, Poll - Start);
    const std::regex Address("(%[\\w.]+) = getelementptr [\\w ]*i8, ptr " +
                             Array[1].str() + ", i64 \\d+\n");
    size_t Count = 0;
    for (std::sregex_iterator It(Entry.begin(), Entry.end(), Address), End;
         It != End; ++It) {
      // The first store to the slot.
      const auto To = ", ptr " + (*It)[1].str() + ", align 8\n";
      const auto Zero = Entry.find("store i64 0" + To);
      ASSERT_NE(Zero, std::string::npos) << *It->begin();
      EXPECT_EQ(Zero + "store i64 0"sv.size(), Entry.find(To));
      ++Count;
    }
    EXPECT_EQ(Count, Slots);
  }

  // 2.
  const auto Wasm = getManyRefsWasm(ManyRefs::LocalsAndCalls, Num);
  for (const bool NativeLinker : {false, true}) {
    for (const auto Format : {CompilerConfigure::OutputFormat::Wasm,
                              CompilerConfigure::OutputFormat::Native}) {
      for (const auto Level : {CompilerConfigure::OptimizationLevel::O0,
                               CompilerConfigure::OptimizationLevel::O3}) {
        SCOPED_TRACE(NativeLinker ? "native linker" : "default linker");
        const bool IsWasm = Format == CompilerConfigure::OutputFormat::Wasm;
        Configure Conf;
        Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
        Conf.getCompilerConfigure().setNativeLinker(NativeLinker);
        Conf.getCompilerConfigure().setOutputFormat(Format);
        Conf.getCompilerConfigure().setOptimizationLevel(Level);
        const ScopedTempFile File("HomeSlotsTest",
                                  IsWasm ? ".wasm"sv : WASMEDGE_LIB_EXTENSION);
        Loader::Loader Load(Conf, &Executor::Executor::Intrinsics);
        auto Mod = Load.parseModule(Wasm);
        ASSERT_TRUE(Mod);
        ASSERT_TRUE(Validator::Validator(Conf).validate(**Mod));
        auto Data = LLVM::Compiler(Conf).compile(
            **Mod, LLVM::Compiler::Consumer::CodeGen);
        ASSERT_TRUE(Data);
        ASSERT_TRUE(
            LLVM::CodeGen(Conf).codegen(Wasm, std::move(*Data), File.get()));
        auto Compiled = Load.parseModule(File.get());
        ASSERT_TRUE(Compiled);
        for (const auto &Code : (*Compiled)->getCodeSection().getContent()) {
          EXPECT_TRUE(Code.getSymbol());
        }
      }
    }
  }
}

TEST(LLVMRegressionTest, ShadowStoresGrowLinearly) {
  // Test that the code of a function with many references and many calls or
  // loops grows with the size of the function, and not with the product.
  //
  //   1.  Twice the references and twice the sites give about twice the code.
  //   2.  The code computes the addresses of the fields of the frame once, and
  //       not at each site. The time of GVN grows with the square of the
  //       copies.
  //   3.  Twice the references and twice the sites give about twice the stores.
  //       This is also so where the PHIs of each block grow with the product,
  //       as they do for i32 values.
  Configure Conf;
  Conf.getCompilerConfigure().setOptimizationLevel(
      CompilerConfigure::OptimizationLevel::O0);
  const auto CountLines = [&Conf](ManyRefs Kind, uint32_t Num) {
    const auto IR = compileToIR(Conf, getManyRefsWasm(Kind, Num));
    // 2.
    const auto Field = "%ShadowFrame, ptr "sv;
    uint32_t Fields = 0;
    for (auto At = IR.find(Field); At != std::string::npos;
         At = IR.find(Field, At + 1)) {
      ++Fields;
    }
    EXPECT_EQ(Fields, 3U);
    // 3.
    const auto Store = "\n  store "sv;
    size_t Stores = 0;
    for (auto At = IR.find(Store); At != std::string::npos;
         At = IR.find(Store, At + 1)) {
      ++Stores;
    }
    return std::pair{std::count(IR.begin(), IR.end(), '\n'), Stores};
  };
  for (const auto Kind : {ManyRefs::LocalsAndCalls, ManyRefs::OperandsAndCalls,
                          ManyRefs::OperandsAndLoops, ManyRefs::OperandsAndArms,
                          ManyRefs::BlockValues, ManyRefs::ElseValues,
                          ManyRefs::BranchValues, ManyRefs::LowerValues}) {
    SCOPED_TRACE(static_cast<uint32_t>(Kind));
    const auto [SmallLines, SmallStores] = CountLines(Kind, 300);
    const auto [Lines, Stores] = CountLines(Kind, 600);
    // 1.
    EXPECT_GT(SmallLines, 300);
    if (Kind != ManyRefs::BranchValues) {
      EXPECT_LT(Lines, SmallLines * 5 / 2);
    }
    // 3.
    EXPECT_GT(SmallStores, 300U);
    EXPECT_LT(Stores, SmallStores * 5 / 2);
  }
}

// Each access in `Code` through the address of a reference slot, an
// entry of a table or a global, with its type and alignment, such as
// "load atomic i64 acquire align 8". The load of a table size for the check of
// an index is not one.
std::vector<std::string> getSlotAccesses(std::string Code) {
  static const std::regex Size("(%\\d+) = load i64, ptr %\\d+, align \\d+\\n"
                               "  %\\d+ = icmp ult i64 [%\\w]+, \\1\\n"),
      Slot("(%\\d+) = (?:getelementptr inbounds i64, ptr|"
           "load ptr, ptr [^\\n]*!invariant\\.group)"),
      Access("(load|store)( atomic)?( i\\d+)(?: [%\\w-]+)?, ptr (%\\d+)"
             "( \\w+)?,( align \\d+)");
  Code = std::regex_replace(Code, Size, "");
  std::set<std::string> Slots;
  for (std::sregex_iterator It(Code.begin(), Code.end(), Slot), End; It != End;
       ++It) {
    Slots.insert((*It)[1].str());
  }
  std::vector<std::string> Accesses;
  for (std::sregex_iterator It(Code.begin(), Code.end(), Access), End;
       It != End; ++It) {
    if (Slots.count((*It)[4].str()) != 0) {
      Accesses.push_back((*It)[1].str() + (*It)[2].str() + (*It)[3].str() +
                         (*It)[5].str() + (*It)[6].str());
    }
  }
  return Accesses;
}

// Number of the calls of the intrinsic in `Code`.
size_t countIntrinsicCalls(const std::string &Code,
                           Executable::Intrinsics Index) {
  return countMatches(Code, "x ptr\\], ptr %\\d+, i64 0, i64 " +
                                std::to_string(static_cast<uint32_t>(Index)) +
                                "\\n");
}

TEST(LLVMRegressionTest, ReferenceSlotsUseAtomics) {
  // Test the accesses of compiled code to the reference slots of tables and
  // globals.
  //
  //   1.  A global.get and a table.get read the slot with an atomic load.
  //   2.  A global.set and a table.set call the coherent store, and do not
  //       access the slot.
  //   3.  The fast path of a call_indirect reads the entry with an atomic load.
  //   4.  The native code calls no function of libatomic.
  // (module
  //   (type $v (func))
  //   (memory 1 1 shared)
  //   (table $t 2 funcref)
  //   (global $g (mut funcref) (ref.null func))
  //   (elem (i32.const 0) $leaf)
  //   (func $leaf)
  //   (func (export "f") (param i32)
  //     (i32.atomic.store (i32.const 0) (i32.const 0x5a5a0001))
  //     (drop (global.get $g))
  //     (i32.atomic.store (i32.const 0) (i32.const 0x5a5a0002))
  //     (global.set $g (ref.null func))
  //     (i32.atomic.store (i32.const 0) (i32.const 0x5a5a0003))
  //     (drop (table.get $t (local.get 0)))
  //     (i32.atomic.store (i32.const 0) (i32.const 0x5a5a0004))
  //     (table.set $t (local.get 0) (ref.null func))
  //     (i32.atomic.store (i32.const 0) (i32.const 0x5a5a0005))
  //     (call_indirect (type $v) (local.get 0))
  //     (i32.atomic.store (i32.const 0) (i32.const 0x5a5a0006))))
  const std::array<Byte, 163> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x60,
      0x00, 0x00, 0x60, 0x01, 0x7f, 0x00, 0x03, 0x03, 0x02, 0x00, 0x01, 0x04,
      0x04, 0x01, 0x70, 0x00, 0x02, 0x05, 0x04, 0x01, 0x03, 0x01, 0x01, 0x06,
      0x06, 0x01, 0x70, 0x01, 0xd0, 0x70, 0x0b, 0x07, 0x05, 0x01, 0x01, 0x66,
      0x00, 0x01, 0x09, 0x07, 0x01, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x00, 0x0a,
      0x66, 0x02, 0x02, 0x00, 0x0b, 0x61, 0x00, 0x41, 0x00, 0x41, 0x81, 0x80,
      0xe8, 0xd2, 0x05, 0xfe, 0x17, 0x02, 0x00, 0x23, 0x00, 0x1a, 0x41, 0x00,
      0x41, 0x82, 0x80, 0xe8, 0xd2, 0x05, 0xfe, 0x17, 0x02, 0x00, 0xd0, 0x70,
      0x24, 0x00, 0x41, 0x00, 0x41, 0x83, 0x80, 0xe8, 0xd2, 0x05, 0xfe, 0x17,
      0x02, 0x00, 0x20, 0x00, 0x25, 0x00, 0x1a, 0x41, 0x00, 0x41, 0x84, 0x80,
      0xe8, 0xd2, 0x05, 0xfe, 0x17, 0x02, 0x00, 0x20, 0x00, 0xd0, 0x70, 0x26,
      0x00, 0x41, 0x00, 0x41, 0x85, 0x80, 0xe8, 0xd2, 0x05, 0xfe, 0x17, 0x02,
      0x00, 0x20, 0x00, 0x11, 0x00, 0x00, 0x41, 0x00, 0x41, 0x86, 0x80, 0xe8,
      0xd2, 0x05, 0xfe, 0x17, 0x02, 0x00, 0x0b};
  Configure Conf;
  Conf.addProposal(Proposal::Threads);
  // The optimizer moves code across the markers.
  Conf.getCompilerConfigure().setOptimizationLevel(
      CompilerConfigure::OptimizationLevel::O0);
  const auto IR = compileToIR(Conf, Wasm);
  const std::vector<std::string> Atomic{"load atomic i64 acquire align 8"};
  constexpr auto Store = Executable::Intrinsics::kCoherentRefStore;

  // 1.
  const auto GlobalGet = getFragment(IR, 0x5a5a0001U);
  EXPECT_EQ(getSlotAccesses(GlobalGet), Atomic) << GlobalGet;
  const auto TableGet = getFragment(IR, 0x5a5a0003U);
  EXPECT_EQ(getSlotAccesses(TableGet), Atomic) << TableGet;

  // 2.
  const auto GlobalSet = getFragment(IR, 0x5a5a0002U);
  EXPECT_EQ(getSlotAccesses(GlobalSet), std::vector<std::string>{})
      << GlobalSet;
  EXPECT_EQ(countIntrinsicCalls(GlobalSet, Store), 1U) << GlobalSet;
  const auto TableSet = getFragment(IR, 0x5a5a0004U);
  EXPECT_EQ(getSlotAccesses(TableSet), std::vector<std::string>{}) << TableSet;
  EXPECT_EQ(countIntrinsicCalls(TableSet, Store), 1U) << TableSet;

  // 3.
  const auto Indirect = getFragment(IR, 0x5a5a0005U);
  EXPECT_EQ(getSlotAccesses(Indirect), Atomic) << Indirect;

  // 4.
  const ScopedTempFile Artifact("ReferenceSlotsUseAtomics",
                                WASMEDGE_LIB_EXTENSION);
  {
    Conf.getCompilerConfigure().setOutputFormat(
        CompilerConfigure::OutputFormat::Native);
    auto Mod = Loader::Loader(Conf).parseModule(Wasm);
    ASSERT_TRUE(Mod);
    ASSERT_TRUE(Validator::Validator(Conf).validate(**Mod));
    auto Data =
        LLVM::Compiler(Conf).compile(**Mod, LLVM::Compiler::Consumer::CodeGen);
    ASSERT_TRUE(Data);
    ASSERT_TRUE(
        LLVM::CodeGen(Conf).codegen(Wasm, std::move(*Data), Artifact.get()));
  }
  std::ifstream In(Artifact.get(), std::ios::binary);
  const std::string Native{std::istreambuf_iterator<char>(In),
                           std::istreambuf_iterator<char>()};
  EXPECT_FALSE(Native.empty());
  EXPECT_EQ(Native.find("__atomic_"), std::string::npos);
}

TEST(LLVMRegressionTest, IndirectFastPathHasNoNewCall) {
  // Test the fast path of a call_indirect of a numeric type in a module with no
  // return call.
  //
  //   1.  It reads the entry with one atomic load.
  //   2.  It pushes no shadow frame.
  //   3.  Its only call is the call of the callee.
  // (module
  //   (type $t (func (result i32)))
  //   (table 2 funcref)
  //   (elem (i32.const 0) $f)
  //   (func $f (type $t) (i32.const 42))
  //   (func (export "call") (param i32) (result i32)
  //     (call_indirect (type $t) (local.get 0))))
  const std::array<Byte, 66> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0a, 0x02,
      0x60, 0x00, 0x01, 0x7f, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x03, 0x03,
      0x02, 0x00, 0x01, 0x04, 0x04, 0x01, 0x70, 0x00, 0x02, 0x07, 0x08,
      0x01, 0x04, 0x63, 0x61, 0x6c, 0x6c, 0x00, 0x01, 0x09, 0x07, 0x01,
      0x00, 0x41, 0x00, 0x0b, 0x01, 0x00, 0x0a, 0x0e, 0x02, 0x04, 0x00,
      0x41, 0x2a, 0x0b, 0x07, 0x00, 0x20, 0x00, 0x11, 0x00, 0x00, 0x0b};
  Configure Conf;
  // The blocks keep their names in code with no optimization.
  Conf.getCompilerConfigure().setOptimizationLevel(
      CompilerConfigure::OptimizationLevel::O0);
  const auto IR = compileToIR(Conf, Wasm);
  std::string Fast;
  for (const auto Name :
       {"c_i.tryfast"sv, "c_i.in_part"sv, "c_i.live"sv, "c_i.fast"sv}) {
    const auto Start = IR.find("\n" + std::string(Name) + ":");
    ASSERT_NE(Start, std::string::npos) << Name;
    Fast += IR.substr(Start, IR.find("\n\n", Start + 1) - Start);
  }

  // 1.
  EXPECT_EQ(getSlotAccesses(Fast),
            std::vector<std::string>{"load atomic i64 acquire align 8"})
      << Fast;
  // 2.
  EXPECT_EQ(countMatches(Fast, "store atomic ptr"), 0U) << Fast;
  // 3.
  EXPECT_EQ(countMatches(Fast, "call [^@\\n]*%"), 1U) << Fast;
  EXPECT_EQ(countMatches(Fast, "@intrinsics"), 0U) << Fast;
}

// Compiles `Wasm` to a universal Wasm file at `Path`.
void compileUniversal(Span<const Byte> Wasm,
                      const std::filesystem::path &Path) {
  Configure Conf;
  Conf.getCompilerConfigure().setOutputFormat(
      CompilerConfigure::OutputFormat::Wasm);
  auto Mod = Loader::Loader(Conf).parseModule(Wasm);
  ASSERT_TRUE(Mod);
  ASSERT_TRUE(Validator::Validator(Conf).validate(**Mod));
  auto Data =
      LLVM::Compiler(Conf).compile(**Mod, LLVM::Compiler::Consumer::CodeGen);
  ASSERT_TRUE(Data);
  ASSERT_TRUE(LLVM::CodeGen(Conf).codegen(Wasm, std::move(*Data), Path));
}

TEST(LLVMRegressionTest, UnloadDuringTraps) {
  // Test the range table while one thread loads and unloads an AOT file and
  // another one traps in the compiled code of a second file.
  //
  //   1.  The trapping file has a range while it is loaded, and it traps.
  //   2.  A load of the other file adds a range, and the unload retires it.
  //   3.  Best-effort race: 1000 loads and unloads during traps. Every trap
  //       recovers, and the record count stays at its peak.
  //   4.  The unload of the trapping file retires its range.
  // (module
  //   (memory 1)
  //   (func (export "trap") (result i32)
  //     (i32.load (i32.const 65536))))
  const std::array<Byte, 47> TrapWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
      0x00, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x05, 0x03, 0x01, 0x00, 0x01,
      0x07, 0x08, 0x01, 0x04, 0x74, 0x72, 0x61, 0x70, 0x00, 0x00, 0x0a, 0x0b,
      0x01, 0x09, 0x00, 0x41, 0x80, 0x80, 0x04, 0x28, 0x02, 0x00, 0x0b};
  // (module (func (export "f") (result i32) (i32.const 42)))
  const std::array<Byte, 34> LoadWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
      0x00, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01, 0x66,
      0x00, 0x00, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x41, 0x2a, 0x0b};
  const ScopedTempFile TrapFile("UnloadDuringTrapsTrap", ".wasm"sv);
  const ScopedTempFile LoadFile("UnloadDuringTrapsLoad", ".wasm"sv);
  ASSERT_NO_FATAL_FAILURE(compileUniversal(TrapWasm, TrapFile.get()));
  ASSERT_NO_FATAL_FAILURE(compileUniversal(LoadWasm, LoadFile.get()));
  Configure Conf;
  Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
  const auto &Table = Runtime::getSharedState().CodeRanges;
  const uint32_t Live = Table.getLiveCount();
  const LogCapture Log;

  {
    // 1.
    VM::VM TrapVM(Conf);
    ASSERT_TRUE(TrapVM.loadWasm(TrapFile.get()));
    ASSERT_TRUE(TrapVM.validate());
    ASSERT_TRUE(TrapVM.instantiate());
    ASSERT_TRUE(TrapVM.getActiveModule()
                    ->findFuncExports("trap")
                    ->isCompiledFunction());
    const uint32_t TrapLive = Table.getLiveCount();
    EXPECT_GT(TrapLive, Live);
    auto Res = TrapVM.execute("trap");
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::MemoryOutOfBounds);

    // 2.
    Loader::Loader LoaderEngine(Conf, &Executor::Executor::Intrinsics);
    const auto IsCompiled = [&]() {
      auto Mod = LoaderEngine.parseModule(LoadFile.get());
      return Mod && (*Mod)->getCodeSection().getContent()[0].getSymbol() &&
             Table.getLiveCount() > TrapLive;
    };
    EXPECT_TRUE(IsCompiled());
    EXPECT_EQ(Table.getLiveCount(), TrapLive);
    const uint32_t Peak = Table.getRecordCount();

    // 3.
    std::atomic<bool> Done{false};
    uint32_t Failures = 0;
    std::thread Loading([&]() {
      for (int I = 0; I < 1000; ++I) {
        Failures += !IsCompiled();
      }
      Done.store(true, std::memory_order_release);
    });
    uint32_t Traps = 0;
    uint32_t Wrong = 0;
    do {
      Res = TrapVM.execute("trap");
      Wrong += Res || Res.error() != ErrCode::Value::MemoryOutOfBounds;
      ++Traps;
    } while (!Done.load(std::memory_order_acquire));
    Loading.join();
    EXPECT_EQ(Failures, 0U);
    EXPECT_GT(Traps, 0U);
    EXPECT_EQ(Wrong, 0U);
    EXPECT_EQ(Table.getRecordCount(), Peak);
    EXPECT_EQ(Table.getLiveCount(), TrapLive);
  }

  // 4.
  EXPECT_EQ(Table.getLiveCount(), Live);
}

TEST(LLVMRegressionTest, RefusedImageLeavesNoRange) {
  // Test the ranges of a universal Wasm file with and without the marker of
  // code that can join a collection.
  //
  //   1.  With the marker, the module has a range while it lives.
  //   2.  Without it, the module loads with no symbol and no range.
  //   3.  Without it, the module runs in the interpreter and leaves no range.
  // (module (func (export "f") (result i32) (i32.const 42)))
  const std::array<Byte, 34> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
      0x00, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01, 0x66,
      0x00, 0x00, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x41, 0x2a, 0x0b};
  const ScopedTempFile File("RefusedImageLeavesNoRange", ".wasm"sv);
  ASSERT_NO_FATAL_FAILURE(compileUniversal(Wasm, File.get()));
  Configure Conf;
  Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
  const auto &Table = Runtime::getSharedState().CodeRanges;
  const uint32_t Live = Table.getLiveCount();
  const LogCapture Log;

  // 1.
  {
    auto Mod = Loader::Loader(Conf, &Executor::Executor::Intrinsics)
                   .parseModule(File.get());
    ASSERT_TRUE(Mod);
    EXPECT_TRUE((*Mod)->getCodeSection().getContent()[0].getSymbol());
    EXPECT_GT(Table.getLiveCount(), Live);
  }
  EXPECT_EQ(Table.getLiveCount(), Live);

  // 2.
  {
    std::string Data;
    {
      std::ifstream In(File.get(), std::ios::binary);
      Data.assign(std::istreambuf_iterator<char>(In),
                  std::istreambuf_iterator<char>());
    }
    const auto Name = Data.rfind("\x08wasmedge"sv);
    ASSERT_NE(Name, std::string::npos);
    ASSERT_EQ(Data[Name + 12], 1);
    Data[Name + 12] = 0;
    std::ofstream(File.get(), std::ios::binary) << Data;
  }
  {
    auto Mod = Loader::Loader(Conf, &Executor::Executor::Intrinsics)
                   .parseModule(File.get());
    ASSERT_TRUE(Mod);
    EXPECT_FALSE((*Mod)->getSymbol());
    for (const auto &Seg : (*Mod)->getCodeSection().getContent()) {
      EXPECT_FALSE(Seg.getSymbol());
    }
    EXPECT_EQ(Table.getLiveCount(), Live);
  }

  // 3.
  {
    VM::VM VM(Conf);
    ASSERT_TRUE(VM.loadWasm(File.get()));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());
    EXPECT_FALSE(
        VM.getActiveModule()->findFuncExports("f")->isCompiledFunction());
    auto Res = VM.execute("f");
    ASSERT_TRUE(Res);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 42U);
    EXPECT_EQ(Table.getLiveCount(), Live);
  }
  EXPECT_EQ(Table.getLiveCount(), Live);
}

TEST(LLVMRegressionTest, CodelessLibraryLoads) {
  // Test a native library of a module without functions. It loads. It has no
  // executable segment and adds no range, but the text segment of a macOS
  // library always exists and is executable, and a Windows library always has
  // an entry point.
  // (module (memory (export "m") 1))
  const std::array<Byte, 20> Wasm{0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00,
                                  0x00, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07,
                                  0x05, 0x01, 0x01, 0x6d, 0x02, 0x00};
  const ScopedTempFile File("CodelessLibraryLoads", WASMEDGE_LIB_EXTENSION);
  Configure Conf;
  Conf.getCompilerConfigure().setOutputFormat(
      CompilerConfigure::OutputFormat::Native);
  Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
  {
    auto Mod = Loader::Loader(Conf).parseModule(Wasm);
    ASSERT_TRUE(Mod);
    ASSERT_TRUE(Validator::Validator(Conf).validate(**Mod));
    auto Data =
        LLVM::Compiler(Conf).compile(**Mod, LLVM::Compiler::Consumer::CodeGen);
    ASSERT_TRUE(Data);
    ASSERT_TRUE(
        LLVM::CodeGen(Conf).codegen(Wasm, std::move(*Data), File.get()));
  }
  const auto &Table = Runtime::getSharedState().CodeRanges;
  const uint32_t Live = Table.getLiveCount();
  auto Mod = Loader::Loader(Conf, &Executor::Executor::Intrinsics)
                 .parseModule(File.get());
  ASSERT_TRUE(Mod);
  EXPECT_TRUE((*Mod)->getSymbol());
#if WASMEDGE_OS_MACOS || WASMEDGE_OS_WINDOWS
  EXPECT_EQ(Table.getLiveCount(), Live + 1);
#else
  EXPECT_EQ(Table.getLiveCount(), Live);
#endif
  Mod->reset();
  EXPECT_EQ(Table.getLiveCount(), Live);
}

TEST(LLVMRegressionTest, JITCodeHasRange) {
  // Test the ranges of JIT code.
  //
  //   1.  Eager JIT code has a range that holds its function while the module
  //       lives, and the end of the JIT retires it.
  //   2.  Lazy JIT code gets a range that holds its function at the first
  //       call, and the end of the VM retires every range.
  // (module (func (export "f") (result i32) (i32.const 42)))
  const std::array<Byte, 34> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
      0x00, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01, 0x66,
      0x00, 0x00, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x41, 0x2a, 0x0b};
  const auto &Table = Runtime::getSharedState().CodeRanges;
  const uint32_t Live = Table.getLiveCount();

  // 1.
  {
    const auto Mod = compileToJIT(Configure(), Wasm);
    ASSERT_TRUE(Mod);
    const auto &Symbol = Mod->getCodeSection().getContent()[0].getSymbol();
    ASSERT_TRUE(Symbol);
    EXPECT_TRUE(Table.contains(reinterpret_cast<uintptr_t>(Symbol.get())));
    EXPECT_GT(Table.getLiveCount(), Live);
  }
  EXPECT_EQ(Table.getLiveCount(), Live);

  // 2.
  {
    Configure Conf;
    Conf.getRuntimeConfigure().setRunMode(RunMode::LazyJIT);
    VM::VM VM(Conf);
    ASSERT_TRUE(VM.loadWasm(Wasm));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());
    const uint32_t Prepared = Table.getLiveCount();
    EXPECT_GT(Prepared, Live);
    auto Res = VM.execute("f");
    ASSERT_TRUE(Res);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 42U);
    const auto *Code =
        VM.getActiveModule()->findFuncExports("f")->loadCompiled();
    ASSERT_NE(Code, nullptr);
    EXPECT_TRUE(Table.contains(reinterpret_cast<uintptr_t>(Code)));
    EXPECT_GT(Table.getLiveCount(), Prepared);
  }
  EXPECT_EQ(Table.getLiveCount(), Live);
}

} // namespace
