// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/llvm/LLVMInterruptTest.cpp - Interrupt --------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains tests of interrupting the asynchronous AOT executions.
///
//===----------------------------------------------------------------------===//

#include "../common/gcaccess.h"
#include "legacyloops.h"

#include "common/defines.h"
#include "common/filesystem.h"
#include "common/spdlog.h"
#include "executor/executor.h"
#include "gc/controller.h"
#include "loader/loader.h"
#include "system/fault.h"
#include "validator/validator.h"
#include "vm/vm.h"
#include "llvm/codegen.h"
#include "llvm/compiler.h"
#include "llvm/jit.h"

#include <gtest/gtest.h>

#if defined(__SANITIZE_ADDRESS__)
#define INTERRUPT_TEST_ASAN
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define INTERRUPT_TEST_ASAN
#endif
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using namespace std::literals;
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

// Cancelling an asynchronous AOT run must interrupt it, for a native library
// and for a universal wasm artifact.
TEST(LLVMInterruptTest, AsyncRunWasmFile) {
  for (const auto Format : {CompilerConfigure::OutputFormat::Native,
                            CompilerConfigure::OutputFormat::Wasm}) {
    SCOPED_TRACE(static_cast<unsigned>(Format));
    Configure Conf;
    Conf.getCompilerConfigure().setInterruptible(true);
    Conf.getCompilerConfigure().setOutputFormat(Format);
    Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);

    VM::VM VM(Conf);
    Loader::Loader Loader(Conf);
    Validator::Validator ValidatorEngine(Conf);
    LLVM::Compiler Compiler(Conf);
    LLVM::CodeGen CodeGen(Conf);
    const auto Path = std::filesystem::temp_directory_path() /
                      u8path(Format == CompilerConfigure::OutputFormat::Native
                                 ? "AOTcoreTest" WASMEDGE_LIB_EXTENSION
                                 : "AOTcoreTest.aot.wasm");
    auto Module = *Loader.parseModule(AsyncWasm);
    ASSERT_TRUE(ValidatorEngine.validate(*Module));
    auto Data = Compiler.compile(*Module, LLVM::Compiler::Consumer::CodeGen);
    ASSERT_TRUE(Data);
    ASSERT_TRUE(CodeGen.codegen(AsyncWasm, std::move(*Data), Path));
    {
      auto Timeout =
          std::chrono::system_clock::now() + std::chrono::milliseconds(1);
      auto AsyncResult = VM.asyncRunWasmFile(Path, "_start");
      EXPECT_FALSE(AsyncResult.waitUntil(Timeout));
      AsyncResult.cancel();
      auto Result = AsyncResult.get();
      EXPECT_FALSE(Result);
      EXPECT_EQ(Result.error(), ErrCode::Value::Interrupted);
    }
    {
      auto Timeout = std::chrono::milliseconds(1);
      auto AsyncResult = VM.asyncRunWasmFile(Path, "_start");
      EXPECT_FALSE(AsyncResult.waitFor(Timeout));
      AsyncResult.cancel();
      auto Result = AsyncResult.get();
      EXPECT_FALSE(Result);
      EXPECT_EQ(Result.error(), ErrCode::Value::Interrupted);
    }
    VM.cleanup();
    EXPECT_NO_THROW(std::filesystem::remove(Path));
  }
}

TEST(LLVMInterruptTest, AsyncExecute) {
  for (const auto Format : {CompilerConfigure::OutputFormat::Native,
                            CompilerConfigure::OutputFormat::Wasm}) {
    SCOPED_TRACE(static_cast<unsigned>(Format));
    Configure Conf;
    Conf.getCompilerConfigure().setInterruptible(true);
    Conf.getCompilerConfigure().setOutputFormat(Format);
    Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);

    VM::VM VM(Conf);
    Loader::Loader Loader(Conf);
    Validator::Validator ValidatorEngine(Conf);
    LLVM::Compiler Compiler(Conf);
    LLVM::CodeGen CodeGen(Conf);
    const auto Path = std::filesystem::temp_directory_path() /
                      u8path(Format == CompilerConfigure::OutputFormat::Native
                                 ? "AOTcoreTest" WASMEDGE_LIB_EXTENSION
                                 : "AOTcoreTest.aot.wasm");
    auto Module = *Loader.parseModule(AsyncWasm);
    ASSERT_TRUE(ValidatorEngine.validate(*Module));
    auto Data = Compiler.compile(*Module, LLVM::Compiler::Consumer::CodeGen);
    ASSERT_TRUE(Data);
    ASSERT_TRUE(CodeGen.codegen(AsyncWasm, std::move(*Data), Path));
    ASSERT_TRUE(VM.loadWasm(Path));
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
      EXPECT_EQ(Result.error(), ErrCode::Value::Interrupted);
    }
    {
      auto Timeout = std::chrono::milliseconds(1);
      auto AsyncResult = VM.asyncExecute("_start");
      EXPECT_FALSE(AsyncResult.waitFor(Timeout));
      AsyncResult.cancel();
      auto Result = AsyncResult.get();
      EXPECT_FALSE(Result);
      EXPECT_EQ(Result.error(), ErrCode::Value::Interrupted);
    }
    VM.cleanup();
    EXPECT_NO_THROW(std::filesystem::remove(Path));
  }
}

// (module
//   (import "host" "run" (func $run))
//   (func (export "loop") (call $run) (loop (br 0)))
//   (func (export "call") (call $run))
//   (func (export "answer") (result i32)
//     (loop (result i32) (i32.const 42))))
const std::array<WasmEdge::Byte, 90> CallWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x60,
    0x00, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x02, 0x0c, 0x01, 0x04, 0x68, 0x6f,
    0x73, 0x74, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x00, 0x03, 0x04, 0x03, 0x00,
    0x00, 0x01, 0x07, 0x18, 0x03, 0x04, 0x6c, 0x6f, 0x6f, 0x70, 0x00, 0x01,
    0x04, 0x63, 0x61, 0x6c, 0x6c, 0x00, 0x02, 0x06, 0x61, 0x6e, 0x73, 0x77,
    0x65, 0x72, 0x00, 0x03, 0x0a, 0x18, 0x03, 0x09, 0x00, 0x10, 0x00, 0x03,
    0x40, 0x0c, 0x00, 0x0b, 0x0b, 0x04, 0x00, 0x10, 0x00, 0x0b, 0x07, 0x00,
    0x03, 0x7f, 0x41, 0x2a, 0x0b, 0x0b};

// Host function that calls a function of the test.
class CallTest : public Runtime::HostFunction<CallTest> {
public:
  explicit CallTest(std::function<Expect<void>()> F) noexcept
      : Func(std::move(F)) {}
  Expect<void> body(const Runtime::CallingFrame &) { return Func(); }

private:
  std::function<Expect<void>()> Func;
};

// An executor with an interpreted and a JIT-compiled instance of a module that
// exports "loop", and by default of `CallWasm`. Compiled code checks for a stop
// only at a block or a loop, so "answer" has one.
struct MixedRunner {
  explicit MixedRunner(Span<const Byte> Wasm = CallWasm,
                       const Configure &ExConf = Configure())
      : Ex(ExConf) {
    Host->addHostFunc("run",
                      std::make_unique<CallTest>([this] { return Run(); }));
    EXPECT_TRUE(Ex.registerModule(Store, *Host));
    Configure Conf;
    Conf.addProposal(Proposal::Threads);
    Conf.getCompilerConfigure().setInterruptible(true);
    Loader::Loader LoaderEngine(Conf, &Executor::Executor::Intrinsics);
    Validator::Validator ValidatorEngine(Conf);
    for (auto *Target : {&Interpreted, &Compiled}) {
      auto Mod = *LoaderEngine.parseModule(Wasm);
      EXPECT_TRUE(ValidatorEngine.validate(*Mod));
      if (Target == &Compiled) {
        LLVM::Compiler Compiler(Conf);
        EXPECT_TRUE(Compiler.checkConfigure());
        auto Exec = LLVM::JIT(Conf).load(
            *Compiler.compile(*Mod, LLVM::Compiler::Consumer::JIT));
        EXPECT_TRUE(LoaderEngine.loadExecutable(*Mod, std::move(*Exec)));
      }
      Target->reset((*Ex.instantiateModule(Store, *Mod)).release());
    }
    EXPECT_TRUE(Compiled->findFuncExports("loop")->isCompiledFunction());
  }

  // A stop with no invocation does not reach the compiled call after it.
  void expectStopIsDropped() {
    EXPECT_EQ(GCAccess::getCurrentStop(), nullptr);
    Ex.stop();
    const auto Res = Ex.invoke(Compiled->findFuncExports("answer"), {}, {});
    ASSERT_TRUE(Res);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 42U);
  }

  Executor::Executor Ex;
  Runtime::StoreManager Store;
  // Body of the host function.
  std::function<Expect<void>()> Run = [] { return Expect<void>{}; };
  using ModulePtr = LegacyTest::ModulePtr;
  ModulePtr Host{new Runtime::Instance::ModuleInstance("host")};
  ModulePtr Interpreted, Compiled;
};

TEST(LLVMInterruptTest, StaleTokenSparesCompiledCall) {
  // Test a stop that ends an interpreted loop, so no compiled code takes it.
  // The next compiled call on the executor runs to its end.
  const auto Runner = std::make_shared<MixedRunner>();
  const auto Ready = std::make_shared<std::atomic<bool>>(false);
  Runner->Run = [Ready]() -> Expect<void> {
    *Ready = true;
    return {};
  };
  const auto Call = Runner->Ex.asyncInvoke(
      Runner->Interpreted->findFuncExports("loop"), {}, {});
  const auto Deadline = std::chrono::steady_clock::now() + 10s;
  while (!*Ready && std::chrono::steady_clock::now() < Deadline) {
    std::this_thread::yield();
  }
  EXPECT_TRUE(*Ready);
  Runner->Ex.stop();
  if (!Call.waitFor(10s)) {
    // The worker uses the runner for the rest of the process.
    static auto &Kept = *new std::vector<std::shared_ptr<MixedRunner>>;
    Kept.push_back(Runner);
    FAIL() << "the call still runs";
  }
  const auto Res = Call.get();
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::Interrupted);
  const auto Answer =
      Runner->Ex.invoke(Runner->Compiled->findFuncExports("answer"), {}, {});
  ASSERT_TRUE(Answer);
  EXPECT_EQ((*Answer)[0].first.get<uint32_t>(), 42U);
}

TEST(LLVMInterruptTest, EveryExitEndsInvocation) {
  // Test that no way out of an invocation leaves it active.
  //
  //   1.  A return.
  //   2.  An error of a host function in the interpreter.
  //   3.  A C++ exception of a host function.
  //   4.  A trap in compiled code.
  //   5.  A fault that skips nested invocations of two executors in compiled
  //       code. The outer invocation stays the current one, and the thread is
  //       in no scope of the skipped frames. These frames leak memory, so this
  //       case does not run with the address sanitizer.
  MixedRunner Runner;
  const auto Invoke = [&](const auto &Module, std::string_view Name) {
    return Runner.Ex.invoke(Module->findFuncExports(Name), {}, {});
  };

  // 1.
  EXPECT_TRUE(Invoke(Runner.Interpreted, "call"));
  Runner.expectStopIsDropped();
  EXPECT_TRUE(Invoke(Runner.Compiled, "call"));
  Runner.expectStopIsDropped();

  // 2. and 4.
  Runner.Run = []() -> Expect<void> {
    return Unexpect(ErrCode::Value::HostFuncError);
  };
  for (const auto &Module : {&Runner.Interpreted, &Runner.Compiled}) {
    const auto Res = Invoke(*Module, "call");
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::HostFuncError);
    Runner.expectStopIsDropped();
  }

  // 3.
  Runner.Run = []() -> Expect<void> { throw std::runtime_error("host"); };
  EXPECT_THROW(Runner.Ex.invoke(Runner.Host->findFuncExports("run"), {}, {}),
               std::runtime_error);
  Runner.expectStopIsDropped();

#ifndef INTERRUPT_TEST_ASAN
  // 5.
  MixedRunner Other;
  Other.Run = [&]() -> Expect<void> {
    Invoke(Runner.Interpreted, "call");
    return {};
  };
  const void *const OtherKey = Other.Ex.getProducer().getKey();
  uint32_t Calls = 0;
  Runner.Run = [&]() -> Expect<void> {
    if (++Calls == 2) {
      const GC::LockDepthScope Locked;
      const GC::FinalizerScope Finalizing;
      EXPECT_TRUE(GC::Controller::isInInvocationOf(OtherKey));
      Fault::emitFault(ErrCode::Value::MemoryOutOfBounds);
    }
    Other.Ex.invoke(Other.Interpreted->findFuncExports("call"), {}, {});
    return {};
  };
  Runtime::Instance::ModuleInstance Outer("outer");
  Outer.addHostFunc("run", std::make_unique<CallTest>([&]() -> Expect<void> {
                      auto *const Stop = GCAccess::getCurrentStop();
                      const auto Res = Invoke(Runner.Compiled, "call");
                      EXPECT_FALSE(Res);
                      EXPECT_EQ(Res.error(), ErrCode::Value::MemoryOutOfBounds);
                      EXPECT_EQ(GCAccess::getCurrentStop(), Stop);
                      EXPECT_EQ(GC::Controller::getLockDepth(), 0U);
                      EXPECT_FALSE(GC::Controller::isFinalizing());
                      EXPECT_FALSE(GC::Controller::isInInvocationOf(OtherKey));
                      EXPECT_TRUE(GC::Controller::isInInvocationOf(
                          Runner.Ex.getProducer().getKey()));
                      return {};
                    }));
  EXPECT_TRUE(Runner.Ex.invoke(Outer.findFuncExports("run"), {}, {}));
  EXPECT_EQ(Calls, 2U);
  Runner.expectStopIsDropped();
  Other.expectStopIsDropped();
#endif
}

TEST(LLVMInterruptTest, LegacyStopEndsOneLoop) {
  // Test a stop of two compiled loops of one executor. Compiled code takes the
  // shared stop token, so one of them ends and the other one runs on.
  MixedRunner Runner(LegacyTest::LegacyWasm);
  LegacyTest::expectStopEndsOneLoop(Runner.Ex, *Runner.Compiled);
}

// Makes an empty working directory and goes back at the end of the scope. The
// automatic coredump goes into the working directory.
class ScopedWorkDir {
public:
  explicit ScopedWorkDir(std::string_view Stem)
      : Origin(std::filesystem::current_path()),
        Path(std::filesystem::temp_directory_path() /
             u8path(std::string(Stem) + "-" +
                    std::to_string(std::random_device{}()))) {
    std::filesystem::create_directory(Path);
    std::filesystem::current_path(Path);
  }
  ScopedWorkDir(const ScopedWorkDir &) = delete;
  ScopedWorkDir &operator=(const ScopedWorkDir &) = delete;
  ~ScopedWorkDir() noexcept {
    std::error_code EC;
    std::filesystem::current_path(Origin, EC);
    std::filesystem::remove_all(Path, EC);
  }

  const std::filesystem::path &get() const noexcept { return Path; }

private:
  std::filesystem::path Origin, Path;
};

TEST(LLVMInterruptTest, DumpDuringLegacyLoop) {
  // Test a trap with automatic coredumps on, while a compiled loop with no host
  // call runs on the same executor. The dump does not wait for the loop.
  const ScopedWorkDir Dir("LLVMInterruptTest-dump");
  Configure Conf;
  Conf.getRuntimeConfigure().setEnableCoredump(true);
  MixedRunner Runner(LegacyTest::LegacyWasm, Conf);
  LegacyTest::LegacyLoop Loop(Runner.Ex, *Runner.Compiled, 0);
  ASSERT_TRUE(Loop.passesCheck());

  const auto Trap = Runner.Ex.asyncInvoke(
      Runner.Interpreted->findFuncExports("trap"), {}, {});
  ASSERT_TRUE(Trap.waitFor(10s)) << "the dump waits for the loop";
  const auto Res = Trap.get();
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::Unreachable);
  std::vector<std::filesystem::path> Files;
  for (const auto &Entry : std::filesystem::directory_iterator(Dir.get())) {
    Files.push_back(Entry.path());
  }
  ASSERT_EQ(Files.size(), 1U);
  EXPECT_EQ(u8string(Files[0].filename()).rfind("coredump.", 0), 0U);
  EXPECT_GT(std::filesystem::file_size(Files[0]), 0U);
  EXPECT_TRUE(Loop.passesCheck());

  Loop.release();
  EXPECT_TRUE(Loop.getResult());
}

} // namespace

GTEST_API_ int main(int argc, char **argv) {
  WasmEdge::Log::setErrorLoggingLevel();
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
