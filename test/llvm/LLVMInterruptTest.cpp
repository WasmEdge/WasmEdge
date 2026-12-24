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
#include "../common/workdir.h"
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
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string_view>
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
//   (memory (export "memory") 1 1 shared)
//   (func (export "loop") (call $run) (loop (br 0)))
//   (func (export "call-loop") (loop (call $run) (br 0)))
//   (func $recurse (return_call $recurse))
//   (func (export "recurse") (call $run) (return_call $recurse))
//   (func (export "call") (call $run))
//   (func (export "answer") (result i32) (i32.const 42))
//   (func (export "wait") (result i32)
//     (call $run)
//     (memory.atomic.wait32 (i32.const 0) (i32.const 0) (i64.const -1))))
const std::array<WasmEdge::Byte, 172> CallWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x60,
    0x00, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x02, 0x0c, 0x01, 0x04, 0x68, 0x6f,
    0x73, 0x74, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x00, 0x03, 0x08, 0x07, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x05, 0x04, 0x01, 0x03, 0x01, 0x01,
    0x07, 0x3e, 0x07, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00,
    0x04, 0x6c, 0x6f, 0x6f, 0x70, 0x00, 0x01, 0x09, 0x63, 0x61, 0x6c, 0x6c,
    0x2d, 0x6c, 0x6f, 0x6f, 0x70, 0x00, 0x02, 0x07, 0x72, 0x65, 0x63, 0x75,
    0x72, 0x73, 0x65, 0x00, 0x04, 0x04, 0x63, 0x61, 0x6c, 0x6c, 0x00, 0x05,
    0x06, 0x61, 0x6e, 0x73, 0x77, 0x65, 0x72, 0x00, 0x06, 0x04, 0x77, 0x61,
    0x69, 0x74, 0x00, 0x07, 0x0a, 0x3a, 0x07, 0x09, 0x00, 0x10, 0x00, 0x03,
    0x40, 0x0c, 0x00, 0x0b, 0x0b, 0x09, 0x00, 0x03, 0x40, 0x10, 0x00, 0x0c,
    0x00, 0x0b, 0x0b, 0x04, 0x00, 0x12, 0x03, 0x0b, 0x06, 0x00, 0x10, 0x00,
    0x12, 0x03, 0x0b, 0x04, 0x00, 0x10, 0x00, 0x0b, 0x04, 0x00, 0x41, 0x2a,
    0x0b, 0x0e, 0x00, 0x10, 0x00, 0x41, 0x00, 0x41, 0x00, 0x42, 0x7f, 0xfe,
    0x01, 0x02, 0x00, 0x0b};

// (module
//   (import "guest" "loop" (func $loop))
//   (func (export "call") (call $loop)))
const std::array<WasmEdge::Byte, 52> LinkWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
    0x60, 0x00, 0x00, 0x02, 0x0e, 0x01, 0x05, 0x67, 0x75, 0x65, 0x73,
    0x74, 0x04, 0x6c, 0x6f, 0x6f, 0x70, 0x00, 0x00, 0x03, 0x02, 0x01,
    0x00, 0x07, 0x08, 0x01, 0x04, 0x63, 0x61, 0x6c, 0x6c, 0x00, 0x01,
    0x0a, 0x06, 0x01, 0x04, 0x00, 0x10, 0x00, 0x0b};

// Host function that calls a function of the test.
class CallTest : public Runtime::HostFunction<CallTest> {
public:
  explicit CallTest(std::function<Expect<void>()> F) noexcept
      : Func(std::move(F)) {}
  Expect<void> body(const Runtime::CallingFrame &) { return Func(); }

private:
  std::function<Expect<void>()> Func;
};

enum class Mode { Interpreted, JIT, AOT };

std::unique_ptr<AST::Module> loadModule(Span<const Byte> Wasm, Mode M,
                                        bool IsInterruptible) {
  Configure Conf;
  Conf.addProposal(Proposal::Threads);
  Conf.getCompilerConfigure().setInterruptible(IsInterruptible);
  Conf.getCompilerConfigure().setOutputFormat(
      CompilerConfigure::OutputFormat::Wasm);
  if (M == Mode::AOT) {
    Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
  }
  Loader::Loader LoaderEngine(Conf, &Executor::Executor::Intrinsics);
  Validator::Validator ValidatorEngine(Conf);
  auto Mod = *LoaderEngine.parseModule(Wasm);
  EXPECT_TRUE(ValidatorEngine.validate(*Mod));
  if (M == Mode::Interpreted) {
    return Mod;
  }
  LLVM::Compiler Compiler(Conf);
  EXPECT_TRUE(Compiler.checkConfigure());
  auto Data = *Compiler.compile(*Mod, M == Mode::JIT
                                          ? LLVM::Compiler::Consumer::JIT
                                          : LLVM::Compiler::Consumer::CodeGen);
  if (M == Mode::JIT) {
    auto Exec = LLVM::JIT(Conf).load(std::move(Data));
    EXPECT_TRUE(LoaderEngine.loadExecutable(*Mod, std::move(*Exec)));
    return Mod;
  }
  const ScopedWorkDir Dir("LLVMInterruptTest-aot");
  const auto Path = Dir.get() / u8path("module.wasm");
  EXPECT_TRUE(LLVM::CodeGen(Conf).codegen(Wasm, std::move(Data), Path));
  Mod = *LoaderEngine.parseModule(Path);
  EXPECT_TRUE(ValidatorEngine.validate(*Mod));
  return Mod;
}

// An executor with an interpreted and a JIT-compiled instance of a module that
// exports "loop", and by default of `CallWasm`.
struct MixedRunner {
  explicit MixedRunner(Span<const Byte> Wasm = CallWasm,
                       const Configure &ExConf = Configure(),
                       bool IsInterruptible = true)
      : Ex(ExConf), IsInterruptible(IsInterruptible) {
    Host->addHostFunc("run",
                      std::make_unique<CallTest>([this] { return Run(); }));
    EXPECT_TRUE(Ex.registerModule(Store, *Host));
    Interpreted = &instantiate(Wasm, Mode::Interpreted);
    Compiled = &instantiate(Wasm, Mode::JIT);
    EXPECT_TRUE(Compiled->findFuncExports("loop")->isCompiledFunction());
  }

  // Make another instance, which the runner keeps.
  const Runtime::Instance::ModuleInstance &instantiate(Span<const Byte> Wasm,
                                                       Mode M) {
    const auto Mod = loadModule(Wasm, M, IsInterruptible);
    Modules.emplace_back((*Ex.instantiateModule(Store, *Mod)).release());
    return *Modules.back();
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
  const bool IsInterruptible;
  Runtime::StoreManager Store;
  // Body of the host function.
  std::function<Expect<void>()> Run = [] { return Expect<void>{}; };
  using ModulePtr = LegacyTest::ModulePtr;
  ModulePtr Host{new Runtime::Instance::ModuleInstance("host")};
  std::vector<ModulePtr> Modules;
  const Runtime::Instance::ModuleInstance *Interpreted, *Compiled;
};

using RunnerPtr = std::shared_ptr<MixedRunner>;
using CallHandle = Async<Expect<std::vector<std::pair<ValVariant, ValType>>>>;

// Start a call that takes no parameters.
CallHandle startCall(MixedRunner &Runner,
                     const Runtime::Instance::ModuleInstance &Mod,
                     std::string_view Name) {
  return Runner.Ex.asyncInvoke(Mod.findFuncExports(Name), {}, {});
}

// Whether the call runs on for some time.
bool isRunning(const CallHandle &Call) { return !Call.waitFor(50ms); }

template <typename CondT> bool waitUntil(const CondT &Cond) {
  const auto Deadline = std::chrono::steady_clock::now() + 10s;
  while (!Cond()) {
    if (std::chrono::steady_clock::now() > Deadline) {
      ADD_FAILURE() << "the condition does not hold";
      return false;
    }
    std::this_thread::yield();
  }
  return true;
}

// Check that a stopped call ends. If it does not, keep the runners that it uses
// for the rest of the process.
void expectInterrupted(const CallHandle &Call, std::vector<RunnerPtr> Runners) {
  if (!Call.waitFor(10s)) {
    static auto &Kept = *new std::vector<std::vector<RunnerPtr>>;
    Kept.push_back(std::move(Runners));
    FAIL() << "the call still runs";
  }
  const auto Res = Call.get();
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::Interrupted);
}

TEST(LLVMInterruptTest, EarlierStopSparesCompiledCall) {
  // Test a stop that ends an interpreted loop. The next compiled call on the
  // executor runs to its end.
  const auto Runner = std::make_shared<MixedRunner>();
  const auto Ready = std::make_shared<std::atomic<bool>>(false);
  Runner->Run = [Ready]() -> Expect<void> {
    *Ready = true;
    return {};
  };
  const auto Call = startCall(*Runner, *Runner->Interpreted, "loop");
  waitUntil([&] { return Ready->load(); });
  Runner->Ex.stop();
  expectInterrupted(Call, {Runner});
  if (!HasFailure()) {
    Runner->expectStopIsDropped();
  }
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

TEST(LLVMInterruptTest, CompiledStopEndsBothLoops) {
  // Test a stop of two compiled loops of one executor. Both end. A third one
  // that starts after the stop runs to its end.
  MixedRunner Runner(LegacyTest::LegacyWasm);
  LegacyTest::LegacyLoop First(Runner.Ex, *Runner.Compiled, 0);
  LegacyTest::LegacyLoop Second(Runner.Ex, *Runner.Compiled, 8);
  ASSERT_TRUE(First.passesCheck());
  ASSERT_TRUE(Second.passesCheck());

  Runner.Ex.stop();
  LegacyTest::LegacyLoop Third(Runner.Ex, *Runner.Compiled, 16);
  for (auto *Loop : {&First, &Second}) {
    ASSERT_TRUE(waitUntil([&] { return Loop->isDone(); }));
    const auto Res = Loop->getResult();
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::Interrupted);
  }
  EXPECT_TRUE(Third.passesCheck());
  Third.release();
  EXPECT_TRUE(Third.getResult());
}

TEST(LLVMInterruptTest, CancelStopsCompiledLoop) {
  // Test that a handle cancel ends only its own call, and that a stop of the
  // executor ends each call.
  //
  //   1.  Loops with and without a call, and a function that calls itself with
  //       no loop, in AOT and JIT code.
  //   2.  A wait on a memory in AOT and JIT code.
  //   3.  A loop in another module than its caller, with each mix of compiled
  //       and interpreted code.
  //   4.  A loop that a host function runs on the thread of a compiled loop, in
  //       the same and in another executor. A cancel of the inner call returns
  //       to the outer loop, which runs on. A cancel of the outer call ends the
  //       outer loop, but only after the inner one.
  struct Shared {
    std::atomic<uint32_t> Calls{0};
    std::atomic<Executor::StopState *> InnerStop{nullptr};
    std::atomic<bool> InnerDone{false};
  };
  const auto MakeRunner = [](const std::shared_ptr<Shared> &State) {
    auto Runner = std::make_shared<MixedRunner>();
    Runner->Run = [State]() -> Expect<void> {
      ++State->Calls;
      return {};
    };
    return Runner;
  };
  const auto ExpectStops = [](const RunnerPtr &Runner, Shared &State,
                              const Runtime::Instance::ModuleInstance &Mod,
                              std::string_view Name) {
    SCOPED_TRACE(Name);
    const uint32_t Before = State.Calls;
    auto First = startCall(*Runner, Mod, Name);
    waitUntil([&] { return State.Calls > Before; });
    const auto Second = startCall(*Runner, Mod, Name);
    EXPECT_TRUE(isRunning(First));
    First.cancel();
    expectInterrupted(First, {Runner});
    EXPECT_TRUE(isRunning(Second));
    Runner->Ex.stop();
    expectInterrupted(Second, {Runner});
  };

  // 1. and 2.
  for (const auto M : {Mode::AOT, Mode::JIT}) {
    SCOPED_TRACE(static_cast<int>(M));
    const auto State = std::make_shared<Shared>();
    const auto Runner = MakeRunner(State);
    const auto &Mod = Runner->instantiate(CallWasm, M);
    for (const auto Name : {"loop"sv, "call-loop"sv, "recurse"sv, "wait"sv}) {
      ASSERT_TRUE(Mod.findFuncExports(Name)->isCompiledFunction());
      ExpectStops(Runner, *State, Mod, Name);
      ASSERT_FALSE(HasFailure());
    }
  }

  // 3.
  for (const auto &[Caller, Callee] : {std::pair{Mode::AOT, Mode::Interpreted},
                                       std::pair{Mode::JIT, Mode::Interpreted},
                                       std::pair{Mode::Interpreted, Mode::JIT},
                                       std::pair{Mode::AOT, Mode::JIT}}) {
    SCOPED_TRACE(static_cast<int>(Caller) * 10 + static_cast<int>(Callee));
    const auto State = std::make_shared<Shared>();
    const auto Runner = MakeRunner(State);
    ASSERT_TRUE(Runner->Ex.registerModule(
        Runner->Store, Runner->instantiate(CallWasm, Callee), "guest"));
    ExpectStops(Runner, *State, Runner->instantiate(LinkWasm, Caller), "call");
    ASSERT_FALSE(HasFailure());
  }

  // 4.
  for (const bool IsSameExecutor : {true, false}) {
    for (const bool IsOuterFirst : {true, false}) {
      SCOPED_TRACE((IsSameExecutor ? 2 : 0) + (IsOuterFirst ? 1 : 0));
      const auto State = std::make_shared<Shared>();
      const auto Outer = std::make_shared<MixedRunner>();
      const auto Inner =
          IsSameExecutor ? Outer : std::make_shared<MixedRunner>();
      const auto OnInner = [State]() -> Expect<void> {
        State->InnerStop = GCAccess::getCurrentStop();
        return {};
      };
      Inner->Run = OnInner;
      Outer->Run = [State, OnInner, Runner = Inner.get()]() -> Expect<void> {
        const uint32_t Count = ++State->Calls;
        if (Count == 1) {
          const auto Res = Runner->Ex.invoke(
              Runner->Compiled->findFuncExports("loop"), {}, {});
          EXPECT_FALSE(Res);
          EXPECT_EQ(Res.error(), ErrCode::Value::Interrupted);
          State->InnerDone = true;
        } else if (!State->InnerDone) {
          return OnInner();
        }
        return {};
      };
      auto Call = startCall(*Outer, *Outer->Compiled, "call-loop");
      ASSERT_TRUE(waitUntil([&] { return State->InnerStop != nullptr; }));
      if (IsOuterFirst) {
        Call.cancel();
      }
      EXPECT_TRUE(isRunning(Call));
      EXPECT_FALSE(State->InnerDone);
      Inner->Ex.getProducer().cancel(*State->InnerStop);
      if (!IsOuterFirst) {
        EXPECT_TRUE(waitUntil([&] { return State->InnerDone.load(); }));
        const uint32_t Before = State->Calls;
        EXPECT_TRUE(waitUntil([&] { return State->Calls > Before + 3; }));
        EXPECT_TRUE(isRunning(Call));
        Call.cancel();
      }
      expectInterrupted(Call, {Outer, Inner});
      ASSERT_FALSE(HasFailure());
      EXPECT_TRUE(State->InnerDone);
    }
  }
}

TEST(LLVMInterruptTest, CompiledWaitRacesStop) {
  // Test a stop before, during, and after the registration of a waiter in
  // compiled code. The waiter always wakes. The waiter of another executor on
  // the same memory stays blocked. Best-effort race.
  const auto Ready = std::make_shared<std::atomic<uint32_t>>(0);
  const auto Runner = std::make_shared<MixedRunner>();
  const auto Other = std::make_shared<MixedRunner>();
  Runner->Run = [Ready]() -> Expect<void> {
    ++*Ready;
    return {};
  };
  auto &Mem = *Runner->Compiled->findMemoryExports("memory");
  const auto CountWaiters = [&Mem] {
    std::unique_lock Lock(Mem.getWaiterMapMutex());
    return Mem.getWaiterMap().size();
  };
  const auto Blocked = startCall(*Other, *Runner->Compiled, "wait");
  waitUntil([&] { return CountWaiters() == 1; });
  for (uint32_t I = 0; I < 400 && !HasFailure(); ++I) {
    const uint32_t Count = *Ready;
    const auto Call = startCall(*Runner, *Runner->Compiled, "wait");
    if (I % 4 != 0) {
      waitUntil([&] { return *Ready > Count; });
      const auto End = std::chrono::steady_clock::now() + I % 100 * 50ns;
      while (std::chrono::steady_clock::now() < End) {
      }
    }
    Runner->Ex.stop();
    expectInterrupted(Call, {Runner, Other});
  }
  EXPECT_TRUE(isRunning(Blocked));
  EXPECT_EQ(CountWaiters(), 1U);
  Other->Ex.stop();
  expectInterrupted(Blocked, {Runner, Other});
  EXPECT_EQ(CountWaiters(), 0U);
}

TEST(LLVMInterruptTest, WindowHoldsCompiledLoop) {
  // Test the safepoint poll of a compiled loop with no host call, in code that
  // is not interruptible.
  //
  //   1.  The loop stands still in an exclusive window, and then goes on.
  //   2.  The loop runs a requested cycle.
  MixedRunner Runner(LegacyTest::LegacyWasm, Configure(), false);
  LegacyTest::LegacyLoop Loop(Runner.Ex, *Runner.Compiled, 0);
  const auto &Count = *Runner.Compiled->findMemoryExports("memory")
                           ->getPointer<std::atomic<uint32_t> *>(0);
  ASSERT_TRUE(Loop.passesCheck());
  auto &Ctrl = *Runtime::RefHeap::getGlobal()->getController();

  // 1. The window cannot start while the loop does not poll.
  auto StandsStill = std::async(std::launch::async, [&] {
    const auto Window =
        GC::ExclusiveWindow::enter(Ctrl, GC::ExclusiveState::Stopping);
    EXPECT_TRUE(Window);
    const uint32_t Before = Count;
    std::this_thread::sleep_for(50ms);
    return Count == Before;
  });
  if (StandsStill.wait_for(10s) != std::future_status::ready) {
    Loop.release();
    FAIL() << "the loop does not poll";
  }
  EXPECT_TRUE(StandsStill.get());
  EXPECT_TRUE(Loop.passesCheck());

  // 2.
  GCAccess::requestCycle(Ctrl);
  EXPECT_TRUE(waitUntil([&] { return !Ctrl.isCycleRequested(); }));
  EXPECT_TRUE(Loop.passesCheck());

  Loop.release();
  EXPECT_TRUE(Loop.getResult());
}

TEST(LLVMInterruptTest, DumpStopsLegacyLoop) {
  // Test a trap with automatic coredumps on, while a compiled loop with no host
  // call runs on the same executor. The dump stops the loop at a poll for its
  // copy, and the loop goes on after it.
  const ScopedWorkDir Dir("LLVMInterruptTest-dump");
  Configure Conf;
  Conf.getRuntimeConfigure().setEnableCoredump(true);
  MixedRunner Runner(LegacyTest::LegacyWasm, Conf);
  LegacyTest::LegacyLoop Loop(Runner.Ex, *Runner.Compiled, 0);
  ASSERT_TRUE(Loop.passesCheck());

  const auto Trap = Runner.Ex.asyncInvoke(
      Runner.Interpreted->findFuncExports("trap"), {}, {});
  ASSERT_TRUE(Trap.waitFor(10s)) << "the loop does not poll";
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
