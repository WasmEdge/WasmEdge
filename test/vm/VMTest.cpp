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
#include "gc/controller.h"
#include "host/filesystem.h"
#include "host/wasi/wasimodule.h"
#include "plugin/plugin.h"
#include "runtime/callingframe.h"
#include "runtime/refheap.h"
#include "runtime/storemgr.h"
#ifdef WASMEDGE_USE_LLVM
#include "llvm/codegen.h"
#include "llvm/compiler.h"
#include "llvm/jit.h"
#endif

#include "../common/allocfail.h"
#include "../common/subprocess.h"
#include "../common/workdir.h"
#include "../executor/escapehelpers.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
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

// (module
//   (type $s (struct (field i32)))
//   (import "host" "run" (func $run))
//   (func (export "call") (call $run))
//   (func (export "loop") (call $run) (loop (br 0)))
//   (func (export "f") (result i32) (i32.const 7))
//   (func (export "make") (param i32) (result anyref)
//     (struct.new $s (local.get 0)))
//   (func (export "id") (param anyref) (result anyref)
//     (call $run)
//     (local.get 0)))
const std::array<WasmEdge::Byte, 125> CallWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x16, 0x05, 0x5f,
    0x01, 0x7f, 0x00, 0x60, 0x00, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x60, 0x01,
    0x7f, 0x01, 0x6e, 0x60, 0x01, 0x6e, 0x01, 0x6e, 0x02, 0x0c, 0x01, 0x04,
    0x68, 0x6f, 0x73, 0x74, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x01, 0x03, 0x06,
    0x05, 0x01, 0x01, 0x02, 0x03, 0x04, 0x07, 0x1f, 0x05, 0x04, 0x63, 0x61,
    0x6c, 0x6c, 0x00, 0x01, 0x04, 0x6c, 0x6f, 0x6f, 0x70, 0x00, 0x02, 0x01,
    0x66, 0x00, 0x03, 0x04, 0x6d, 0x61, 0x6b, 0x65, 0x00, 0x04, 0x02, 0x69,
    0x64, 0x00, 0x05, 0x0a, 0x24, 0x05, 0x04, 0x00, 0x10, 0x00, 0x0b, 0x09,
    0x00, 0x10, 0x00, 0x03, 0x40, 0x0c, 0x00, 0x0b, 0x0b, 0x04, 0x00, 0x41,
    0x07, 0x0b, 0x07, 0x00, 0x20, 0x00, 0xfb, 0x00, 0x00, 0x0b, 0x06, 0x00,
    0x10, 0x00, 0x20, 0x00, 0x0b};

// (module
//   (import "host" "run" (func $run))
//   (func (export "f") (result i32) (i32.const 9))
//   (start $run))
const std::array<WasmEdge::Byte, 54> StartWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02,
    0x60, 0x00, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x02, 0x0c, 0x01, 0x04,
    0x68, 0x6f, 0x73, 0x74, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x00, 0x03,
    0x02, 0x01, 0x01, 0x07, 0x05, 0x01, 0x01, 0x66, 0x00, 0x01, 0x08,
    0x01, 0x00, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x41, 0x09, 0x0b};

// (module
//   (import "host" "run" (func $run))
//   (func (export "f") (result i32) (call $run) (i32.const 7))
//   (func (export "trap") (call $run) (unreachable)))
const std::array<WasmEdge::Byte, 67> NamedWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x60,
    0x00, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x02, 0x0c, 0x01, 0x04, 0x68, 0x6f,
    0x73, 0x74, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x00, 0x03, 0x03, 0x02, 0x01,
    0x00, 0x07, 0x0c, 0x02, 0x01, 0x66, 0x00, 0x01, 0x04, 0x74, 0x72, 0x61,
    0x70, 0x00, 0x02, 0x0a, 0x0e, 0x02, 0x06, 0x00, 0x10, 0x00, 0x41, 0x07,
    0x0b, 0x05, 0x00, 0x10, 0x00, 0x00, 0x0b};

constexpr std::chrono::seconds Limit{10};

// Host function that calls a function of the test.
class CallTest : public Runtime::HostFunction<CallTest> {
public:
  explicit CallTest(std::function<void()> F) noexcept : Func(std::move(F)) {}
  Expect<void> body(const Runtime::CallingFrame &) {
    Func();
    return {};
  }

private:
  std::function<void()> Func;
};

// Event that a thread waits for, but not forever.
class Event {
public:
  void set() {
    std::unique_lock Lock(Mutex);
    IsSet = true;
    Cond.notify_all();
  }
  bool wait(std::chrono::milliseconds Time = Limit) {
    std::unique_lock Lock(Mutex);
    return Cond.wait_for(Lock, Time, [this] { return IsSet; });
  }

private:
  std::mutex Mutex;
  std::condition_variable Cond;
  bool IsSet = false;
};

// Function that runs on a thread of its own. It owns what it uses, because the
// thread goes on after a wait that failed.
class Task {
public:
  explicit Task(std::function<void()> F) {
    std::thread([Body = std::move(F), End = Ended]() mutable {
      Body();
      Body = nullptr;
      End->set();
    }).detach();
  }
  // Wait for the end of the function and of what it owns.
  bool waitForEnd() const {
    const bool Res = Ended->wait();
    EXPECT_TRUE(Res) << "the thread still runs";
    return Res;
  }
  // Best-effort: also true if the thread is only slow.
  bool isBlocked() const { return !Ended->wait(std::chrono::milliseconds(50)); }

private:
  const std::shared_ptr<Event> Ended = std::make_shared<Event>();
};

// Sees a stop of a VM. It can outlive the VM, so it also sees the stop that the
// destructor of the VM makes.
class StopProbe {
public:
  explicit StopProbe(VM::VM &TestVM)
      : Prod(TestVM.getExecutor().getProducer()) {
    Prod.initStopState(State);
  }
  bool waitForStop() const {
    const auto Deadline = std::chrono::steady_clock::now() + Limit;
    while (!State.isStopped()) {
      if (std::chrono::steady_clock::now() > Deadline) {
        return false;
      }
      std::this_thread::yield();
    }
    return true;
  }

private:
  Executor::Producer Prod;
  Executor::StopState State;
};

// Address of the private mutex of a VM, through an explicit instantiation.
struct VMMutexTag {
  using Type = std::shared_mutex VM::VM::*;
  friend Type getMember(VMMutexTag) noexcept;
};
template <VMMutexTag::Type Member> struct VMMutexAccess {
  friend VMMutexTag::Type getMember(VMMutexTag) noexcept { return Member; }
};
template struct VMMutexAccess<&VM::VM::Mutex>;

// Wait until the worker of an async call has the lock of the VM. It looked for
// a stop before that, and looks again only after it entered the executor. No
// other thread uses the VM.
bool waitForWorkerLock(VM::VM &TestVM) {
  auto &Mutex = TestVM.*getMember(VMMutexTag());
  const auto Deadline = std::chrono::steady_clock::now() + Limit;
  while (std::unique_lock(Mutex, std::try_to_lock).owns_lock()) {
    if (std::chrono::steady_clock::now() > Deadline) {
      return false;
    }
    std::this_thread::yield();
  }
  return true;
}

// Check that `Body` aborts its process with `Message` in the output.
void expectAbort([[maybe_unused]] std::string_view Message,
                 [[maybe_unused]] const std::function<void()> &Body) {
#if !WASMEDGE_OS_WINDOWS
  const auto Res = Subprocess::runChild(
      [&Body] {
        Body();
        return 0;
      },
      std::chrono::seconds(60));
  EXPECT_FALSE(Res.TimedOut);
  EXPECT_EQ(Res.ExitCode, -SIGABRT) << Res.Output;
  EXPECT_NE(Res.Output.find(Message), std::string::npos) << Res.Output;
#endif
}

using CallHandle = Async<Expect<std::vector<std::pair<ValVariant, ValType>>>>;

// A VM with an instance of `CallWasm`, whose import runs `OnRun`. The function
// owns what it uses, because a call that never ends keeps the rig for the rest
// of the process.
struct AsyncRig : std::enable_shared_from_this<AsyncRig> {
  explicit AsyncRig(const Configure &Conf = Configure()) : TestVM(Conf) {
    Host->addHostFunc("run", std::make_unique<CallTest>([this] { OnRun(); }));
    EXPECT_TRUE(TestVM.registerModule(*Host));
    EXPECT_TRUE(TestVM.loadWasm(CallWasm));
    EXPECT_TRUE(TestVM.validate());
    EXPECT_TRUE(TestVM.instantiate());
  }

  // Make a struct. It stays alive, because no cycle runs.
  std::pair<ValVariant, ValType> makeStruct(uint32_t Value) {
    const ValVariant Param(Value);
    const ValType Type(TypeCode::I32);
    return (*TestVM.execute("make", {&Param, 1}, {&Type, 1}))[0];
  }

  // Wait for the end of a call. If it does not end, stops it. If that does not
  // help, keeps the rig and returns false.
  bool waitForEnd(const CallHandle &Call) {
    if (!Call.waitFor(Limit)) {
      ADD_FAILURE() << "the call still runs";
      TestVM.stop();
      if (!Call.waitFor(Limit)) {
        static auto &Kept = *new std::vector<std::shared_ptr<AsyncRig>>;
        Kept.push_back(shared_from_this());
        return false;
      }
    }
    return true;
  }

  void expectError(const CallHandle &Call, ErrCode::Value Err) {
    if (waitForEnd(Call)) {
      const auto Res = Call.get();
      ASSERT_FALSE(Res);
      EXPECT_EQ(Res.error(), Err);
    }
  }

  void expectI32(const CallHandle &Call, uint32_t Value) {
    if (waitForEnd(Call)) {
      const auto Res = Call.get();
      ASSERT_TRUE(Res);
      EXPECT_EQ((*Res)[0].first.get<uint32_t>(), Value);
    }
  }

  // Number of the roots that the async calls of the VM hold.
  size_t countRoots() {
    auto &Alloc =
        Runtime::RefHeap::getGlobal()->getController()->getAllocator();
    return Alloc.getRootCount(GC::RootKind::Scoped, &TestVM.getExecutor()) +
           Alloc.getRootCount(GC::RootKind::AsyncResult, &TestVM.getExecutor());
  }

  // Wait until no async call holds a root. The worker drops its roots after its
  // handle is ready.
  void expectNoRoots() {
    const auto Deadline = std::chrono::steady_clock::now() + Limit;
    while (countRoots() != 0) {
      ASSERT_LT(std::chrono::steady_clock::now(), Deadline);
      std::this_thread::yield();
    }
  }

  // Wait until a cleanup of the VM waits for the async calls. Only for a host
  // function that the VM runs, where a launch does not wait for the cleanup.
  bool waitForCleanup() {
    const auto Deadline = std::chrono::steady_clock::now() + Limit;
    // A launch without a function always fails, so it starts no thread.
    while (TestVM.getExecutor().asyncInvoke(nullptr, {}, {}).get().error() !=
           ErrCode::Value::WrongVMWorkflow) {
      if (std::chrono::steady_clock::now() > Deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
  }

  std::function<void()> OnRun = [] {};
  // Runs in the finalizer of the host module.
  std::function<void()> OnFree = [] {};
  // Set when the host module is gone, and so each module that imports it.
  std::shared_ptr<std::atomic<bool>> HostFreed =
      std::make_shared<std::atomic<bool>>(false);
  // An async call can still hold an importer after the end of the VM.
  struct TerminateModule {
    void operator()(Runtime::Instance::ModuleInstance *Mod) const {
      Mod->terminate();
    }
  };
  std::unique_ptr<Runtime::Instance::ModuleInstance, TerminateModule> Host{
      new Runtime::Instance::ModuleInstance("host", nullptr,
                                            [this, Freed = HostFreed](void *) {
                                              OnFree();
                                              *Freed = true;
                                            })};
  VM::VM TestVM;
};

// A cleanup of a VM that waits for an async call, whose host function waits for
// `release`.
class HeldCleanup {
public:
  // `OnPending` runs in the host function when the cleanup waits.
  explicit HeldCleanup(
      std::shared_ptr<AsyncRig> R, std::function<void()> OnPending = [] {})
      : Rig(std::move(R)) {
    Rig->OnRun = [Body = std::move(OnPending), IsPending = Pending,
                  MayLeave = Leave, &On = *Rig] {
      EXPECT_TRUE(On.waitForCleanup());
      Body();
      IsPending->set();
      EXPECT_TRUE(MayLeave->wait());
    };
    Rig->TestVM.asyncExecute("call");
    Cleanup.emplace([Owner = Rig] { Owner->TestVM.cleanup(); });
    EXPECT_TRUE(Pending->wait());
  }
  ~HeldCleanup() { Leave->set(); }

  bool isBlocked() const { return Cleanup->isBlocked(); }
  // Let the call end, and wait for the end of the cleanup.
  bool release() {
    Leave->set();
    return Cleanup->waitForEnd();
  }

private:
  const std::shared_ptr<AsyncRig> Rig;
  const std::shared_ptr<Event> Pending = std::make_shared<Event>();
  const std::shared_ptr<Event> Leave = std::make_shared<Event>();
  std::optional<Task> Cleanup;
};

// An instance of `CallWasm` for an executor. `Freed` is set at its deletion.
struct PinnedModule {
  explicit PinnedModule(Executor::Executor &Ex) {
    auto *const Host = new Runtime::Instance::ModuleInstance(
        "host", Freed.get(), [Keep = Freed](void *) { *Keep = true; });
    Host->addHostFunc("run", std::make_unique<CallTest>([] {}));
    Configure Conf;
    auto Mod = *Loader::Loader(Conf).parseModule(CallWasm);
    EXPECT_TRUE(Validator::Validator(Conf).validate(*Mod));
    Runtime::StoreManager Store;
    EXPECT_TRUE(Ex.registerModule(Store, *Host));
    Inst = (*Ex.instantiateModule(Store, *Mod)).release();
    // The instance keeps its provider.
    Host->terminate();
  }
  const Runtime::Instance::FunctionInstance *find(std::string_view Name) const {
    return Inst->findFuncExports(Name);
  }

  std::shared_ptr<std::atomic<bool>> Freed =
      std::make_shared<std::atomic<bool>>(false);
  Runtime::Instance::ModuleInstance *Inst = nullptr;
};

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
  //   4.  Unregister unknown name fails.
  //   5.  Unregister of a built-in host keeps the module until the cleanup.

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

  // Unregister unknown name fails.
  {
    Configure Conf;
    VM::VM TestVM(Conf);
    auto Res = TestVM.unregisterModule("no-such-module");
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::WrongVMWorkflow);
  }

  // Unregister of a built-in host keeps the module until the cleanup.
  {
    const std::string_view Name = "wasi_snapshot_preview1";
    Configure Conf;
    Conf.addHostRegistration(HostRegistration::Wasi);
    VM::VM TestVM(Conf);
    const auto &Store = TestVM.getStoreManager();
    const auto *WasiMod = TestVM.getImportModule(HostRegistration::Wasi);
    ASSERT_NE(WasiMod, nullptr);
    ASSERT_TRUE(TestVM.unregisterModule(Name));
    EXPECT_EQ(Store.findModule(Name), nullptr);
    EXPECT_EQ(TestVM.getImportModule(HostRegistration::Wasi), WasiMod);
    EXPECT_EQ(WasiMod->getModuleName(), Name);
    EXPECT_FALSE(TestVM.unregisterModule(Name));
    TestVM.cleanup();
    EXPECT_NE(Store.findModule(Name), nullptr);
    EXPECT_EQ(Store.findModule(Name),
              TestVM.getImportModule(HostRegistration::Wasi));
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

/// A host module "host" with a table "t" of two function references, a
/// shared memory "m" of one page, and a function "wait" that calls `OnWait`.
struct SegmentHost {
  SegmentHost() : Mod(*new Runtime::Instance::ModuleInstance("host")) {
    EXPECT_TRUE(Mod.addHostTable(
        "t", std::make_unique<Runtime::Instance::TableInstance>(
                 AST::TableType(TypeCode::FuncRef, 2))));
    EXPECT_TRUE(Mod.addHostMemory(
        "m", std::make_unique<Runtime::Instance::MemoryInstance>(
                 AST::MemoryType(1, 1, true))));
    EXPECT_TRUE(Mod.addHostFunc("wait", std::make_unique<Wait>(OnWait)));
  }
  ~SegmentHost() { Mod.terminate(); }
  SegmentHost(const SegmentHost &) = delete;
  SegmentHost &operator=(const SegmentHost &) = delete;

  /// The function of the entry `Idx`, after a store gives one.
  const Runtime::Instance::FunctionInstance *waitForFunc(uint32_t Idx) {
    const auto Deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (std::chrono::steady_clock::now() < Deadline) {
      const auto Ref = Mod.findTableExports("t")->loadRef(Idx);
      if (Ref && !Ref->isNull()) {
        return Ref->getFuncInst();
      }
      std::this_thread::yield();
    }
    return nullptr;
  }

  class Wait : public Runtime::HostFunction<Wait> {
  public:
    explicit Wait(const std::function<void()> &F) noexcept : Func(F) {}
    Expect<void> body(const Runtime::CallingFrame &) {
      Func();
      return {};
    }

  private:
    const std::function<void()> &Func;
  };

  std::function<void()> OnWait = [] {};
  Runtime::Instance::ModuleInstance &Mod;
};

TEST(VMTest, EarlyCallOfActiveSegment) {
  // Test a function that an early active segment puts into an imported table,
  // and that another thread calls while a later segment fails. The function
  // waits in a host function until the failed instantiation returned. It reads
  // the global that the module set before the segments, and returns.
  // (module
  //   (import "host" "t" (table 2 funcref))
  //   (import "host" "wait" (func $wait))
  //   (memory 1)
  //   (global $g (mut i32) (i32.const 42))
  //   (func $f (result i32) (call $wait) (global.get $g))
  //   (elem (i32.const 0) func $f)
  //   (data (i32.const 65536) "x"))
  const std::array<Byte, 94> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x60,
      0x00, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x02, 0x18, 0x02, 0x04, 0x68, 0x6f,
      0x73, 0x74, 0x01, 0x74, 0x01, 0x70, 0x00, 0x02, 0x04, 0x68, 0x6f, 0x73,
      0x74, 0x04, 0x77, 0x61, 0x69, 0x74, 0x00, 0x00, 0x03, 0x02, 0x01, 0x01,
      0x05, 0x03, 0x01, 0x00, 0x01, 0x06, 0x06, 0x01, 0x7f, 0x01, 0x41, 0x2a,
      0x0b, 0x09, 0x07, 0x01, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x01, 0x0c, 0x01,
      0x01, 0x0a, 0x08, 0x01, 0x06, 0x00, 0x10, 0x00, 0x23, 0x00, 0x0b, 0x0b,
      0x09, 0x01, 0x00, 0x41, 0x80, 0x80, 0x04, 0x0b, 0x01, 0x78};
  Subprocess::runWithPendingModules([&] {
    SegmentHost Host;
    std::atomic<bool> Entered{false}, Go{false};
    Host.OnWait = [&] {
      Entered.store(true);
      while (!Go.load()) {
        std::this_thread::yield();
      }
    };
    VM::VM Machine(Configure{});
    ASSERT_TRUE(Machine.registerModule(Host.Mod));
    ASSERT_TRUE(Machine.loadWasm(Wasm));
    ASSERT_TRUE(Machine.validate());
    std::thread Caller([&] {
      const auto *Func = Host.waitForFunc(0);
      ASSERT_NE(Func, nullptr);
      Executor::Executor Ex(Configure{});
      const auto Res = Ex.invoke(Func, {}, {});
      ASSERT_TRUE(Res);
      EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 42U);
    });
    EXPECT_FALSE(Machine.instantiate());
    while (!Entered.load()) {
      std::this_thread::yield();
    }
    Go.store(true);
    Caller.join();
  });
}

TEST(VMTest, EarlyCallThroughTable) {
  // Test a function that the later of two active segments puts into an
  // imported table, called from another thread as soon as it is there, in the
  // interpreter and in compiled code. It calls through the entry that the
  // earlier segment wrote and gets the result of that function. Best-effort
  // race: no seam is between the store and the call.
  // (module
  //   (import "host" "t" (table 2 funcref))
  //   (type $r (func (result i32)))
  //   (func $a (result i32) (i32.const 11))
  //   (func $b (result i32) (call_indirect (type $r) (i32.const 0)))
  //   (elem (i32.const 0) func $a)
  //   (elem (i32.const 1) func $b))
  const std::array<Byte, 65> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01,
      0x60, 0x00, 0x01, 0x7f, 0x02, 0x0c, 0x01, 0x04, 0x68, 0x6f, 0x73,
      0x74, 0x01, 0x74, 0x01, 0x70, 0x00, 0x02, 0x03, 0x03, 0x02, 0x00,
      0x00, 0x09, 0x0d, 0x02, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x00, 0x00,
      0x41, 0x01, 0x0b, 0x01, 0x01, 0x0a, 0x0e, 0x02, 0x04, 0x00, 0x41,
      0x0b, 0x0b, 0x07, 0x00, 0x41, 0x00, 0x11, 0x00, 0x00, 0x0b};
  Subprocess::runWithPendingModules([&] {
    std::vector<RunMode> Modes{RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
    Modes.push_back(RunMode::JIT);
#endif
    for (const auto Mode : Modes) {
      SCOPED_TRACE(Mode == RunMode::JIT ? "JIT" : "interpreter");
      for (int Run = 0; Run < 20; ++Run) {
        SegmentHost Host;
        Configure Conf;
        Conf.getRuntimeConfigure().setRunMode(Mode);
        VM::VM Machine(Conf);
        ASSERT_TRUE(Machine.registerModule(Host.Mod));
        ASSERT_TRUE(Machine.loadWasm(Wasm));
        ASSERT_TRUE(Machine.validate());
        std::thread Caller([&] {
          const auto *Func = Host.waitForFunc(1);
          ASSERT_NE(Func, nullptr);
          Executor::Executor Ex(Conf);
          const auto Res = Ex.invoke(Func, {}, {});
          ASSERT_TRUE(Res);
          EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 11U);
        });
        EXPECT_TRUE(Machine.instantiate());
        Caller.join();
      }
    }
  });
}

TEST(VMTest, FailedSegmentBytesAreVisible) {
  // Test two active segments of a shared memory, of which the second fails its
  // bounds check. Another thread waits on a mutex that the test releases after
  // the failed instantiation, and then reads the bytes of the first segment.
  // (module
  //   (import "host" "m" (memory 1 1 shared))
  //   (data (i32.const 0)
  //   "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef") (data
  //   (i32.const 65536) "x"))
  const std::array<Byte, 105> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x02, 0x0c, 0x01, 0x04,
      0x68, 0x6f, 0x73, 0x74, 0x01, 0x6d, 0x02, 0x03, 0x01, 0x01, 0x0c, 0x01,
      0x02, 0x0b, 0x4e, 0x02, 0x00, 0x41, 0x00, 0x0b, 0x40, 0x30, 0x31, 0x32,
      0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x61, 0x62, 0x63, 0x64, 0x65,
      0x66, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x61,
      0x62, 0x63, 0x64, 0x65, 0x66, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36,
      0x37, 0x38, 0x39, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x30, 0x31, 0x32,
      0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x61, 0x62, 0x63, 0x64, 0x65,
      0x66, 0x00, 0x41, 0x80, 0x80, 0x04, 0x0b, 0x01, 0x78};
  SegmentHost Host;
  Configure Conf;
  Conf.addProposal(Proposal::Threads);
  VM::VM Machine(Conf);
  ASSERT_TRUE(Machine.registerModule(Host.Mod));
  ASSERT_TRUE(Machine.loadWasm(Wasm));
  ASSERT_TRUE(Machine.validate());
  std::mutex Mtx;
  std::unique_lock Lock(Mtx);
  std::thread Reader([&] {
    const std::lock_guard Guard(Mtx);
    const auto Bytes = Host.Mod.findMemoryExports("m")->getBytes(0, 64);
    ASSERT_TRUE(Bytes);
    const std::string_view Expected = "0123456789abcdef";
    for (uint32_t I = 0; I < 64; ++I) {
      EXPECT_EQ(static_cast<char>((*Bytes)[I]), Expected[I % 16]) << I;
    }
  });
  EXPECT_FALSE(Machine.instantiate());
  Lock.unlock();
  Reader.join();
}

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

// (module
//   (type $f (;0;) (func (result i32)))
//   (type $s (;1;) (struct (field (ref null $f))))
//   (type (;2;) (func (result anyref)))
//   (type (;3;) (func (param anyref)))
//   (global $g (mut anyref) (ref.null none))
//   (func $old (export "f") (type $f) (i32.const 1))
//   (func (export "make") (result anyref)
//     (struct.new $s (ref.func $old)))
//   (func (export "keep") (param anyref) (global.set $g (local.get 0)))
//   (func (export "call") (result i32)
//     (call_ref $f (struct.get $s 0 (ref.cast (ref $s) (global.get $g))))))
const std::array<WasmEdge::Byte, 108> StructCallWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x12, 0x04, 0x60,
    0x00, 0x01, 0x7f, 0x5f, 0x01, 0x63, 0x00, 0x00, 0x60, 0x00, 0x01, 0x6e,
    0x60, 0x01, 0x6e, 0x00, 0x03, 0x05, 0x04, 0x00, 0x02, 0x03, 0x00, 0x06,
    0x06, 0x01, 0x6e, 0x01, 0xd0, 0x71, 0x0b, 0x07, 0x1a, 0x04, 0x01, 0x66,
    0x00, 0x00, 0x04, 0x6d, 0x61, 0x6b, 0x65, 0x00, 0x01, 0x04, 0x6b, 0x65,
    0x65, 0x70, 0x00, 0x02, 0x04, 0x63, 0x61, 0x6c, 0x6c, 0x00, 0x03, 0x0a,
    0x23, 0x04, 0x04, 0x00, 0x41, 0x01, 0x0b, 0x07, 0x00, 0xd2, 0x00, 0xfb,
    0x00, 0x01, 0x0b, 0x06, 0x00, 0x20, 0x00, 0x24, 0x00, 0x0b, 0x0d, 0x00,
    0x23, 0x00, 0xfb, 0x16, 0x01, 0xfb, 0x02, 0x01, 0x00, 0x14, 0x00, 0x0b};

TEST(VMTest, StaleFunctionTraps) {
  // Test a struct field with a function of a deleted module. A call of it
  // traps, in the interpreter, in AOT code, and in JIT code.
  //
  //   1.  While the module is there, the call gives the result.
  //   2.  After a plain delete of the module, which escaped.
  //   3.  After a function of the same type of another module took the slot.
  std::vector<RunMode> Modes{RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
  Modes.push_back(RunMode::AOT);
  Modes.push_back(RunMode::JIT);
#endif
  for (const auto Mode : Modes) {
    SCOPED_TRACE(static_cast<uint32_t>(Mode));
    Configure Conf;
    Conf.getRuntimeConfigure().setRunMode(Mode);
    VM::VM TestVM(Conf);
    std::vector<Byte> Code(StructCallWasm.begin(), StructCallWasm.end());
#ifdef WASMEDGE_USE_LLVM
    if (Mode == RunMode::AOT) {
      const ScopedWorkDir Dir("wasmedge-vm-stale-function");
      const auto Path = Dir.get() / "stale.wasm";
      auto Module = TestVM.getLoader().parseModule(Code);
      ASSERT_TRUE(Module);
      ASSERT_TRUE(TestVM.getValidator().validate(**Module));
      auto Data = LLVM::Compiler(Conf).compile(
          **Module, LLVM::Compiler::Consumer::CodeGen);
      ASSERT_TRUE(Data);
      ASSERT_TRUE(LLVM::CodeGen(Conf).codegen(Code, std::move(*Data), Path));
      const auto Compiled = Loader::Loader::loadFile(Path);
      ASSERT_TRUE(Compiled);
      Code = *Compiled;
    }
#endif
    const auto GetWord = [&TestVM](std::string_view Module,
                                   std::string_view Name) {
      return TestVM.getStoreManager()
          .findModule(Module)
          ->findFuncExports(Name)
          ->getHeapOffset();
    };
    const auto ExpectTrap = [&TestVM] {
      const auto Res = TestVM.execute("keeper", "call");
      ASSERT_FALSE(Res);
      EXPECT_EQ(Res.error(), ErrCode::Value::AccessNullFunc);
    };
    ASSERT_TRUE(TestVM.registerModule("keeper", Code));
    // The test owns "old", so that it can delete a module that escaped.
    auto OldAST = TestVM.getLoader().parseModule(Code);
    ASSERT_TRUE(OldAST);
    ASSERT_TRUE(TestVM.getValidator().validate(**OldAST));
#ifdef WASMEDGE_USE_LLVM
    if (Mode == RunMode::JIT) {
      auto Data =
          LLVM::Compiler(Conf).compile(**OldAST, LLVM::Compiler::Consumer::JIT);
      ASSERT_TRUE(Data);
      auto JITCode = LLVM::JIT(Conf).load(std::move(*Data));
      ASSERT_TRUE(JITCode);
      ASSERT_TRUE(
          TestVM.getLoader().loadExecutable(**OldAST, std::move(*JITCode)));
    }
#endif
    auto OldInst = TestVM.getExecutor().registerModule(TestVM.getStoreManager(),
                                                       **OldAST, "old");
    ASSERT_TRUE(OldInst);
    EXPECT_EQ((*OldInst)->findFuncExports("f")->isCompiledFunction(),
              Mode != RunMode::Interpreter);
    const uint64_t Old = GetWord("old", "f");
    const auto Struct = TestVM.execute("old", "make");
    ASSERT_TRUE(Struct);
    ASSERT_TRUE(TestVM.execute("keeper", "keep",
                               std::array<ValVariant, 1>{(*Struct)[0].first},
                               std::array<ValType, 1>{(*Struct)[0].second}));

    EXPECT_EQ(TestVM.getStoreManager()
                  .findModule("keeper")
                  ->findFuncExports("call")
                  ->isCompiledFunction(),
              Mode != RunMode::Interpreter);

    // 1.
    const auto Res = TestVM.execute("keeper", "call");
    ASSERT_TRUE(Res);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 1U);

    // 2.
    OldInst->reset();
    ExpectTrap();

    // 3.
    ASSERT_TRUE(TestVM.registerModule("new", Code));
    const auto HasSlot = [&](std::string_view Name) {
      const uint64_t Word = GetWord("new", Name);
      EXPECT_NE(Word, Old);
      return Runtime::RefHeap::getSlotOffset(Word) ==
             Runtime::RefHeap::getSlotOffset(Old);
    };
    EXPECT_NE(HasSlot("f"), HasSlot("call"));
    ExpectTrap();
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

TEST(VMTest, InlineErrorHandle) {
  // Test a handle that has no control block.
  //
  //   1.  Each function of a handle that holds an error.
  //   2.  An empty handle.
  //   3.  A launch without memory for the control block. Only if the test
  //       binary can make an allocation fail.
  const auto ExpectError = [](const CallHandle &Call) {
    EXPECT_TRUE(Call.valid());
    Call.wait();
    EXPECT_TRUE(Call.waitFor(std::chrono::seconds(0)));
    EXPECT_TRUE(Call.waitUntil(std::chrono::steady_clock::now()));
    for (int I = 0; I < 2; ++I) {
      const auto Res = Call.get();
      ASSERT_FALSE(Res);
      EXPECT_EQ(Res.error(), ErrCode::Value::AllocationFailed);
    }
  };

  // 1.
  {
    auto Call = CallHandle::makeError(ErrCode::Value::AllocationFailed);
    ExpectError(Call);
    Call.cancel();
    ExpectError(Call);
    CallHandle Moved(std::move(Call));
    EXPECT_FALSE(Call.valid());
    ExpectError(Moved);
    Call = std::move(Moved);
    EXPECT_FALSE(Moved.valid());
    ExpectError(Call);
  }

  // 2.
  {
    CallHandle Call;
    EXPECT_FALSE(Call.valid());
    Call.cancel();
    CallHandle Moved(std::move(Call));
    EXPECT_FALSE(Moved.valid());
  }

  // 3.
#if WASMEDGE_TEST_HAS_ALLOC_FAIL
  {
    const auto Rig = std::make_shared<AsyncRig>();
    AllocFail::Allowed = 0;
    auto Call = Rig->TestVM.asyncExecute("f");
    AllocFail::Allowed = -1;
    EXPECT_TRUE(Call.hasInlineError());
    ExpectError(Call);
    Call.cancel();
  }
#endif
}

TEST(VMTest, LaunchFailsAtEachStep) {
  // Test launches that fail. Each one gives a ready handle with the error, and
  // keeps no root and no module.
  //
  //   1.  A function that does not exist.
  //   2.  Each allocation of a launch of a VM. This case and the next one run
  //       only if the test binary can make an allocation fail.
  //   3.  Each allocation of a launch of an executor, which include the
  //       reservation of the results after the pin of the module.
  const auto Rig = std::make_shared<AsyncRig>();
  const auto Runs = std::make_shared<std::atomic<uint32_t>>(0);
  Rig->OnRun = [Runs] { ++*Runs; };
  auto &Ex = Rig->TestVM.getExecutor();

  // 1.
  {
    const auto Call = Ex.asyncInvoke(nullptr, {}, {});
    ASSERT_TRUE(Call.waitFor(std::chrono::seconds(0)));
    EXPECT_FALSE(Call.hasInlineError());
    Rig->expectError(Call, ErrCode::Value::FuncNotFound);
    Rig->expectError(Rig->TestVM.asyncExecute("none"),
                     ErrCode::Value::FuncNotFound);
  }

#if WASMEDGE_TEST_HAS_ALLOC_FAIL
  const auto Arg = Rig->makeStruct(5);
  const auto &Param = Arg.first;
  const auto &Type = Arg.second;
  const auto FailEach = [&](const auto &Launch) {
    for (int64_t I = 0; I < 100; ++I) {
      SCOPED_TRACE(I);
      const uint32_t Before = *Runs;
      AllocFail::Allowed = I;
      const CallHandle Call = Launch(Span<const ValVariant>(&Param, 1),
                                     Span<const ValType>(&Type, 1));
      const bool Failed = AllocFail::Allowed < 0;
      AllocFail::Allowed = -1;
      if (!Failed) {
        // The launch makes the block, the payload, and the thread at least.
        EXPECT_GE(I, 4);
        ASSERT_TRUE(Rig->waitForEnd(Call));
        const auto Res = Call.get();
        ASSERT_TRUE(Res);
        EXPECT_TRUE((*Res)[0].first.get<RefVariant>().isSameRef(
            Param.get<RefVariant>()));
        EXPECT_EQ(*Runs, Before + 1);
        return;
      }
      ASSERT_TRUE(Call.waitFor(std::chrono::seconds(0)));
      EXPECT_EQ(Call.hasInlineError(), I == 0);
      const auto Res = Call.get();
      ASSERT_FALSE(Res);
      EXPECT_EQ(Res.error(), ErrCode::Value::AllocationFailed);
      EXPECT_EQ(Rig->countRoots(), 0U);
      EXPECT_EQ(*Runs, Before);
    }
    ADD_FAILURE() << "each launch fails";
  };

  // 2.
  FailEach([&](auto Params, auto Types) {
    return Rig->TestVM.asyncExecute("id", Params, Types);
  });
  Rig->expectNoRoots();

  // 3.
  {
    auto *const Func = Rig->TestVM.getActiveModule()->findFuncExports("id");
    FailEach([&](auto Params, auto Types) {
      return Ex.asyncInvoke(Func, Params, Types);
    });
    Rig->expectNoRoots();
    for (int64_t I = 0; I < 100; ++I) {
      SCOPED_TRACE(I);
      const PinnedModule Module(Ex);
      const auto *const Pinned = Module.find("id");
      AllocFail::Allowed = I;
      const auto Call = Ex.asyncInvoke(Pinned, {&Param, 1}, {&Type, 1});
      const bool Failed = AllocFail::Allowed < 0;
      AllocFail::Allowed = -1;
      ASSERT_TRUE(Rig->waitForEnd(Call));
      Module.Inst->terminate();
      if (!Failed) {
        break;
      }
      EXPECT_TRUE(*Module.Freed);
    }
  }
#endif
}

TEST(VMTest, LaunchUnderThreadLimit) {
  // Test a launch whose thread cannot start. It keeps no root and no module,
  // and the destructor of the VM returns.
#if !WASMEDGE_OS_WINDOWS
  constexpr int NoLimit = 77;
  Subprocess::ChildLimits Limits;
  Limits.Threads = 1;
  const auto Res = Subprocess::runChild(
      [] {
        try {
          std::thread([] {}).join();
          return NoLimit;
        } catch (const std::system_error &) {
        }
        auto Rig = std::make_shared<AsyncRig>();
        const auto [Param, Type] = Rig->makeStruct(5);
        auto &Ex = Rig->TestVM.getExecutor();
        const PinnedModule Module(Ex);
        for (const auto &Call :
             {Rig->TestVM.asyncExecute("id", {&Param, 1}, {&Type, 1}),
              Rig->TestVM.asyncRunWasmFile(CallWasm, "f"),
              Ex.asyncInvoke(Module.find("id"), {&Param, 1}, {&Type, 1})}) {
          EXPECT_TRUE(Call.waitFor(std::chrono::seconds(0)));
          EXPECT_FALSE(Call.hasInlineError());
          Rig->expectError(Call, ErrCode::Value::RuntimeInitFailed);
        }
        EXPECT_EQ(Rig->countRoots(), 0U);
        Module.Inst->terminate();
        EXPECT_TRUE(*Module.Freed);
        Rig.reset();
        // The leak check of a sanitizer needs a thread.
        EXPECT_TRUE(Subprocess::raiseLimit(RLIMIT_NPROC));
        return 0;
      },
      std::chrono::seconds(60), Limits);
  if (Res.ExitCode == NoLimit) {
    GTEST_SKIP() << "this host or user has no thread limit for a process";
  }
  EXPECT_FALSE(Res.TimedOut);
  EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
#else
  GTEST_SKIP() << "the thread limit needs a POSIX host";
#endif
}

TEST(VMTest, CompletedCancelIsIgnored) {
  // Test a cancel of a call that ended. It does not stop a later call.
  //
  //   1.  The handle is ready. Best-effort: a late stop is not seen.
  //   2.  The cancel races the end of its call. Best-effort race.
  const auto Rig = std::make_shared<AsyncRig>();
  const auto Ready = std::make_shared<Event>();
  Rig->OnRun = [Ready] { Ready->set(); };

  // 1.
  {
    auto Old = Rig->TestVM.asyncExecute("f");
    Rig->expectI32(Old, 7);
    auto Loop = Rig->TestVM.asyncExecute("loop");
    EXPECT_TRUE(Ready->wait());
    Old.cancel();
    EXPECT_FALSE(Loop.waitFor(std::chrono::milliseconds(50)));
    Loop.cancel();
    Rig->expectError(Loop, ErrCode::Value::Interrupted);
    Rig->expectI32(Old, 7);
  }

  // 2.
  for (int I = 0; I < 200 && !HasFailure(); ++I) {
    auto Old = Rig->TestVM.asyncExecute("f");
    Old.waitFor(std::chrono::microseconds(I));
    Old.cancel();
    const auto Res = Rig->TestVM.execute("f");
    ASSERT_TRUE(Res);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 7U);
    ASSERT_TRUE(Rig->waitForEnd(Old));
    if (const auto OldRes = Old.get(); !OldRes) {
      EXPECT_EQ(OldRes.error(), ErrCode::Value::Interrupted);
    }
  }
}

TEST(VMTest, CancelRacesProducerEnd) {
  // Test cancels of a ready handle while its VM ends. Best-effort race.
  for (int I = 0; I < 50 && !HasFailure(); ++I) {
    auto TestVM = std::make_unique<VM::VM>(Configure());
    auto Call = TestVM->asyncRunWasmFile(ConstFuncWasm, "f");
    ASSERT_TRUE(Call.get());
    std::atomic<bool> Started{false};
    std::atomic<bool> Ended{false};
    std::thread Canceller([&] {
      do {
        Call.cancel();
        Started = true;
      } while (!Ended);
    });
    while (!Started) {
      std::this_thread::yield();
    }
    TestVM.reset();
    Ended = true;
    Canceller.join();
    const auto Res = Call.get();
    ASSERT_TRUE(Res);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 7U);
  }
}

TEST(VMTest, CancelRacesLaunchRollback) {
  // Test cancels of a ready handle while another launch of its VM fails after
  // the admission, and while the VM ends then. Best-effort race.
  for (int I = 0; I < 50 && !HasFailure(); ++I) {
    auto TestVM = std::make_unique<VM::VM>(Configure());
    auto Old = TestVM->asyncRunWasmFile(ConstFuncWasm, "f");
    ASSERT_TRUE(Old.get());
    std::atomic<bool> Started{false};
    std::atomic<bool> Ended{false};
    std::thread Canceller([&] {
      do {
        Old.cancel();
        Started = true;
      } while (!Ended);
    });
    while (!Started) {
      std::this_thread::yield();
    }
    auto Failed = TestVM->getExecutor().asyncInvoke(nullptr, {}, {});
    TestVM.reset();
    Failed.cancel();
    Ended = true;
    Canceller.join();
    EXPECT_TRUE(Old.get());
    const auto Res = Failed.get();
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::FuncNotFound);
  }
}

TEST(VMTest, ResultReservationFailsOnWorker) {
  // Test an async call without memory for the roots of its results. The
  // function does not run, and the next call succeeds.
#if WASMEDGE_TEST_HAS_ALLOC_FAIL
  // (module
  //   (import "host" "run" (func $run))
  //   (func (export "many") (result anyref anyref ... 37 times in total)
  //     (call $run)
  //     (ref.null any) (ref.null any) ... 37 times in total))
  std::array<WasmEdge::Byte, 164> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x2c, 0x02, 0x60,
      0x00, 0x00, 0x60, 0x00, 0x25, 0x6e, 0x6e, 0x6e, 0x6e, 0x6e, 0x6e, 0x6e,
      0x6e, 0x6e, 0x6e, 0x6e, 0x6e, 0x6e, 0x6e, 0x6e, 0x6e, 0x6e, 0x6e, 0x6e,
      0x6e, 0x6e, 0x6e, 0x6e, 0x6e, 0x6e, 0x6e, 0x6e, 0x6e, 0x6e, 0x6e, 0x6e,
      0x6e, 0x6e, 0x6e, 0x6e, 0x6e, 0x6e, 0x02, 0x0c, 0x01, 0x04, 0x68, 0x6f,
      0x73, 0x74, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x00, 0x03, 0x02, 0x01, 0x01,
      0x07, 0x08, 0x01, 0x04, 0x6d, 0x61, 0x6e, 0x79, 0x00, 0x01, 0x0a, 0x50,
      0x01, 0x4e, 0x00, 0x10, 0x00, 0xd0, 0x6e, 0xd0, 0x6e, 0xd0, 0x6e, 0xd0,
      0x6e, 0xd0, 0x6e, 0xd0, 0x6e, 0xd0, 0x6e, 0xd0, 0x6e, 0xd0, 0x6e, 0xd0,
      0x6e, 0xd0, 0x6e, 0xd0, 0x6e, 0xd0, 0x6e, 0xd0, 0x6e, 0xd0, 0x6e, 0xd0,
      0x6e, 0xd0, 0x6e, 0xd0, 0x6e, 0xd0, 0x6e, 0xd0, 0x6e, 0xd0, 0x6e, 0xd0,
      0x6e, 0xd0, 0x6e, 0xd0, 0x6e, 0xd0, 0x6e, 0xd0, 0x6e, 0xd0, 0x6e, 0xd0,
      0x6e, 0xd0, 0x6e, 0xd0, 0x6e, 0xd0, 0x6e, 0xd0, 0x6e, 0xd0, 0x6e, 0xd0,
      0x6e, 0xd0, 0x6e, 0xd0, 0x6e, 0xd0, 0x6e, 0x0b};

  const auto Rig = std::make_shared<AsyncRig>();
  const auto Runs = std::make_shared<std::atomic<uint32_t>>(0);
  Rig->OnRun = [Runs] { ++*Runs; };
  ASSERT_TRUE(Rig->TestVM.registerModule("many", Wasm));
  // The size of the array of the roots. No other allocation has it.
  AllocFail::Size = 37 * sizeof(uint64_t);
  Rig->expectError(Rig->TestVM.asyncExecute("many", "many"),
                   ErrCode::Value::AllocationFailed);
  EXPECT_EQ(AllocFail::Size.exchange(0), 0U);
  EXPECT_EQ(*Runs, 0U);
  Rig->expectNoRoots();

  const auto Call = Rig->TestVM.asyncExecute("many", "many");
  ASSERT_TRUE(Rig->waitForEnd(Call));
  const auto Res = Call.get();
  ASSERT_TRUE(Res);
  EXPECT_EQ(Res->size(), 37U);
  EXPECT_EQ(*Runs, 1U);
#else
  GTEST_SKIP() << "the test binary cannot make an allocation fail";
#endif
}

TEST(VMTest, QueuedWorkerSeesNewModule) {
  // Test a worker that starts its call after a change of the modules.
  //
  //   1.  The worker of a VM calls the function of the new active module.
  //   2.  The launch of an executor keeps the module of its function.

  // 1.
  {
    const auto Rig = std::make_shared<AsyncRig>();
    const auto Call = std::make_shared<CallHandle>();
    // The run holds the lock of the VM, so the worker waits for its end.
    Rig->OnRun = [Call, &TestVM = Rig->TestVM] {
      *Call = TestVM.asyncExecute("f");
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    };
    EXPECT_TRUE(Rig->TestVM.runWasmFile(StartWasm, "f"));
    ASSERT_TRUE(Call->valid());
    Rig->expectI32(*Call, 9);
  }

  // 2.
  {
    const auto Rig = std::make_shared<AsyncRig>();
    auto &Ex = Rig->TestVM.getExecutor();
    const PinnedModule Module(Ex);
    CallHandle Call;
    {
      // The worker cannot enter the executor before the end of the window.
      const auto Window = GC::ExclusiveWindow::enter(
          *Runtime::RefHeap::getGlobal()->getController(),
          GC::ExclusiveState::Stopping);
      ASSERT_TRUE(Window);
      Call = Ex.asyncInvoke(Module.find("f"), {}, {});
      Module.Inst->terminate();
      EXPECT_FALSE(Call.waitFor(std::chrono::milliseconds(50)));
      EXPECT_FALSE(*Module.Freed);
    }
    Rig->expectI32(Call, 7);
    const auto Deadline = std::chrono::steady_clock::now() + Limit;
    while (!*Module.Freed) {
      ASSERT_LT(std::chrono::steady_clock::now(), Deadline);
      std::this_thread::yield();
    }
  }
}

TEST(VMTest, ReplacedModuleOutlivesCall) {
  // Test a change of the active module while an async launch of the executor
  // runs a function of the old one. The old module stays until the end of the
  // worker, and goes then.
  //
  //   1.  An instantiation replaces the module.
  //   2.  A one-shot run replaces the module.
  for (const bool OneShot : {false, true}) {
    SCOPED_TRACE(OneShot ? "one-shot run" : "instantiation");
    auto Rig = std::make_shared<AsyncRig>();
    const auto Freed = Rig->HostFreed;
    const auto Ready = std::make_shared<Event>();
    const auto Replaced = std::make_shared<Event>();
    Rig->OnRun = [Ready, Replaced] {
      Ready->set();
      EXPECT_TRUE(Replaced->wait());
    };
    const auto Arg = Rig->makeStruct(5);
    auto &TestVM = Rig->TestVM;
    const auto Call = TestVM.getExecutor().asyncInvoke(
        TestVM.getActiveModule()->findFuncExports("id"), {&Arg.first, 1},
        {&Arg.second, 1});
    EXPECT_TRUE(Ready->wait());
    if (OneShot) {
      EXPECT_TRUE(TestVM.runWasmFile(ConstFuncWasm, "f"));
    } else {
      EXPECT_TRUE(TestVM.instantiate());
    }
    Replaced->set();
    ASSERT_TRUE(Rig->waitForEnd(Call));
    const auto Res = Call.get();
    ASSERT_TRUE(Res);
    EXPECT_TRUE((*Res)[0].first.get<RefVariant>().isSameRef(
        Arg.first.get<RefVariant>()));

    Rig.reset();
    const auto Deadline = std::chrono::steady_clock::now() + Limit;
    while (!*Freed) {
      ASSERT_LT(std::chrono::steady_clock::now(), Deadline);
      std::this_thread::yield();
    }
  }
}

TEST(VMTest, OneShotOwnsItsBytes) {
  // Test a run whose caller frees the bytecode before the worker reads it. The
  // handle outlives the VM.
  auto Rig = std::make_shared<AsyncRig>();
  const auto Call = std::make_shared<CallHandle>();
  // The call holds the lock of the VM, so the worker waits for its end.
  Rig->OnRun = [Call, &TestVM = Rig->TestVM] {
    std::vector<Byte> Bytes(ConstFuncWasm.begin(), ConstFuncWasm.end());
    *Call = TestVM.asyncRunWasmFile(Span<const Byte>(Bytes), "f");
    std::fill(Bytes.begin(), Bytes.end(), Byte{0});
  };
  ASSERT_TRUE(Rig->TestVM.execute("call"));
  Rig->expectI32(*Call, 7);
  Rig.reset();
  Call->cancel();
  const auto Res = Call->get();
  ASSERT_TRUE(Res);
  EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 7U);
}

TEST(VMTest, OneShotCancelBetweenPhases) {
  // Test a cancel of a run outside of its function. The run ends with the stop
  // error.
  //
  //   1.  Before the load, which would fail. The active module stays.
  //   2.  In a start function that never ends. The active module stays.
  //   3.  In a start function that ends. Its effects stay.
  const auto Rig = std::make_shared<AsyncRig>();

  // 1.
  {
    const auto Call = std::make_shared<CallHandle>();
    // The call holds the lock of the VM, so the load cannot start before the
    // cancel. The delay lets the worker pass its first check, so that the check
    // before the load has to see the cancel.
    Rig->OnRun = [Call, &TestVM = Rig->TestVM] {
      *Call = TestVM.asyncRunWasmFile(std::array<Byte, 1>{0x01}, "f");
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      Call->cancel();
    };
    ASSERT_TRUE(Rig->TestVM.execute("call"));
    Rig->expectError(*Call, ErrCode::Value::Interrupted);
    Rig->expectI32(Rig->TestVM.asyncExecute("f"), 7);
  }

  // 2.
  {
    // (module
    //   (import "host" "run" (func $run))
    //   (func (export "f") (result i32) (i32.const 9))
    //   (func $start (call $run) (loop (br 0)))
    //   (start $start))
    std::array<WasmEdge::Byte, 65> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02,
        0x60, 0x00, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x02, 0x0c, 0x01, 0x04,
        0x68, 0x6f, 0x73, 0x74, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x00, 0x03,
        0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01, 0x66, 0x00, 0x01,
        0x08, 0x01, 0x02, 0x0a, 0x10, 0x02, 0x04, 0x00, 0x41, 0x09, 0x0b,
        0x09, 0x00, 0x10, 0x00, 0x03, 0x40, 0x0c, 0x00, 0x0b, 0x0b};
    const auto Ready = std::make_shared<Event>();
    Rig->OnRun = [Ready] { Ready->set(); };
    auto Call = Rig->TestVM.asyncRunWasmFile(Wasm, "f");
    EXPECT_TRUE(Ready->wait());
    Call.cancel();
    Rig->expectError(Call, ErrCode::Value::Interrupted);
    Rig->expectI32(Rig->TestVM.asyncExecute("f"), 7);
  }

  // 3.
  {
    const auto Ready = std::make_shared<Event>();
    const auto Cancelled = std::make_shared<Event>();
    Rig->OnRun = [Ready, Cancelled] {
      Ready->set();
      EXPECT_TRUE(Cancelled->wait());
    };
    auto Call = Rig->TestVM.asyncRunWasmFile(StartWasm, "f");
    EXPECT_TRUE(Ready->wait());
    Call.cancel();
    Cancelled->set();
    Rig->expectError(Call, ErrCode::Value::Interrupted);
    Rig->expectI32(Rig->TestVM.asyncExecute("f"), 9);
  }
}

TEST(VMTest, HandleCancelStopsLoop) {
  // Test that a cancel stops the loop of its call, and no other call of the VM.
  // Best-effort: a late stop of the other call is not seen.
  const auto Rig = std::make_shared<AsyncRig>();
  const auto Ready = std::make_shared<std::array<Event, 2>>();
  const auto Calls = std::make_shared<std::atomic<size_t>>(0);
  Rig->OnRun = [Ready, Calls] { (*Ready)[(*Calls)++].set(); };
  auto First = Rig->TestVM.asyncExecute("loop");
  EXPECT_TRUE((*Ready)[0].wait());
  auto Second = Rig->TestVM.asyncExecute("loop");
  EXPECT_TRUE((*Ready)[1].wait());
  First.cancel();
  Rig->expectError(First, ErrCode::Value::Interrupted);
  EXPECT_FALSE(Second.waitFor(std::chrono::milliseconds(50)));
  EXPECT_TRUE(Rig->TestVM.execute("f"));
  Second.cancel();
  Rig->expectError(Second, ErrCode::Value::Interrupted);
}

TEST(VMTest, LaunchOnClosingProducer) {
  // Test launches on a VM that is about to end. Each one gives a ready handle
  // with the stop error, and keeps no root and no module.
  //
  //   1.  In a call of the VM, while the destructor waits for it.
  //   2.  In a finalizer that the destructor runs.
  using Handles = std::array<CallHandle, 3>;
  for (const bool InFinalizer : {false, true}) {
    SCOPED_TRACE(InFinalizer ? "finalizer" : "call");
    auto Rig = std::make_shared<AsyncRig>();
    const auto Calls = std::make_shared<Handles>();
    const auto Arg = Rig->makeStruct(5);
    const PinnedModule Module(Rig->TestVM.getExecutor());
    const auto Launch = [Calls, Arg, Module, &On = *Rig] {
      const auto &[Param, Type] = Arg;
      *Calls = {On.TestVM.asyncExecute("id", {&Param, 1}, {&Type, 1}),
                On.TestVM.asyncRunWasmFile(CallWasm, "f"),
                On.TestVM.getExecutor().asyncInvoke(Module.find("id"),
                                                    {&Param, 1}, {&Type, 1})};
      EXPECT_EQ(On.countRoots(), 0U);
      Module.Inst->terminate();
      EXPECT_TRUE(*Module.Freed);
    };
    const auto Ready = std::make_shared<Event>();
    if (InFinalizer) {
      Rig->OnFree = Launch;
      Rig->Host.reset();
    } else {
      const auto Probe = std::make_shared<StopProbe>(Rig->TestVM);
      Rig->OnRun = [Launch, Ready, Probe] {
        Ready->set();
        EXPECT_TRUE(Probe->waitForStop());
        Launch();
      };
      Rig->TestVM.asyncExecute("call");
      EXPECT_TRUE(Ready->wait());
    }
    const auto Freed = Rig->HostFreed;
    Task End([Owner = std::move(Rig)]() mutable { Owner.reset(); });
    ASSERT_TRUE(End.waitForEnd());
    EXPECT_TRUE(*Freed);
    for (const auto &Call : *Calls) {
      ASSERT_TRUE(Call.valid());
      EXPECT_FALSE(Call.hasInlineError());
      ASSERT_TRUE(Call.waitFor(std::chrono::seconds(0)));
      const auto Res = Call.get();
      ASSERT_FALSE(Res);
      EXPECT_EQ(Res.error(), ErrCode::Value::Interrupted);
    }
  }
}

TEST(VMTest, DestroyVMWithParkedWorker) {
  // Test the end of a VM that has an async call. The call gives the stop error,
  // and the destructor waits for its worker.
  //
  //   1.  The worker waits on a shared memory with no time limit. A waiter of
  //       another VM on that memory stays. Best-effort: a late
  //       wake is not seen.
  //   2.  The worker waits at the closed entry of the executor. The function
  //       does not run.

  // 1.
  {
    // (module
    //   (import "host" "mem" (memory 1 1 shared))
    //   (func (export "wait") (result i32)
    //     (memory.atomic.wait32 (i32.const 0) (i32.const 0) (i64.const -1)))
    //   (func (export "notify") (result i32)
    //     (memory.atomic.notify (i32.const 0) (i32.const 1))))
    const std::array<WasmEdge::Byte, 82> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
        0x00, 0x01, 0x7f, 0x02, 0x0e, 0x01, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x03,
        0x6d, 0x65, 0x6d, 0x02, 0x03, 0x01, 0x01, 0x03, 0x03, 0x02, 0x00, 0x00,
        0x07, 0x11, 0x02, 0x04, 0x77, 0x61, 0x69, 0x74, 0x00, 0x00, 0x06, 0x6e,
        0x6f, 0x74, 0x69, 0x66, 0x79, 0x00, 0x01, 0x0a, 0x19, 0x02, 0x0c, 0x00,
        0x41, 0x00, 0x41, 0x00, 0x42, 0x7f, 0xfe, 0x01, 0x02, 0x00, 0x0b, 0x0a,
        0x00, 0x41, 0x00, 0x41, 0x01, 0xfe, 0x00, 0x02, 0x00, 0x0b};
    auto *const Host = new Runtime::Instance::ModuleInstance("host");
    Host->addHostMemory("mem",
                        std::make_unique<Runtime::Instance::MemoryInstance>(
                            AST::MemoryType(1, 1, true)));
    auto *const Mem = Host->findMemoryExports("mem");
    const auto CountWaiters = [Mem] {
      std::unique_lock Lock(Mem->getWaiterMapMutex());
      return Mem->getWaiterMap().size();
    };
    Configure Conf;
    Conf.addProposal(Proposal::Threads);
    std::array<std::shared_ptr<VM::VM>, 2> VMs;
    std::array<CallHandle, 2> Calls;
    for (size_t I = 0; I < 2; ++I) {
      VMs[I] = std::make_shared<VM::VM>(Conf);
      ASSERT_TRUE(VMs[I]->registerModule(*Host));
      ASSERT_TRUE(VMs[I]->loadWasm(Wasm));
      ASSERT_TRUE(VMs[I]->validate());
      ASSERT_TRUE(VMs[I]->instantiate());
      Calls[I] = VMs[I]->asyncExecute("wait");
    }
    // The modules of the VMs keep it.
    Host->terminate();
    const auto Deadline = std::chrono::steady_clock::now() + Limit;
    while (CountWaiters() != 2) {
      ASSERT_LT(std::chrono::steady_clock::now(), Deadline);
      std::this_thread::yield();
    }

    Task End([First = std::move(VMs[0])]() mutable { First.reset(); });
    ASSERT_TRUE(End.waitForEnd());
    ASSERT_TRUE(Calls[0].waitFor(std::chrono::seconds(0)));
    const auto Stopped = Calls[0].get();
    ASSERT_FALSE(Stopped);
    EXPECT_EQ(Stopped.error(), ErrCode::Value::Interrupted);
    EXPECT_EQ(CountWaiters(), 1U);
    EXPECT_FALSE(Calls[1].waitFor(std::chrono::milliseconds(50)));
    const auto Notified = VMs[1]->execute("notify");
    ASSERT_TRUE(Notified);
    EXPECT_EQ((*Notified)[0].first.get<uint32_t>(), 1U);
    ASSERT_TRUE(Calls[1].waitFor(Limit));
    const auto Woken = Calls[1].get();
    ASSERT_TRUE(Woken);
    EXPECT_EQ((*Woken)[0].first.get<uint32_t>(), 0U);
  }

  // 2.
  {
    auto Rig = std::make_shared<AsyncRig>();
    const auto Runs = std::make_shared<std::atomic<uint32_t>>(0);
    Rig->OnRun = [Runs] { ++*Runs; };
    const auto Entered = std::make_shared<Event>();
    const auto Leave = std::make_shared<Event>();
    // The worker cannot enter the executor before the end of the window.
    Task Window([Entered, Leave] {
      const auto Held = GC::ExclusiveWindow::enter(
          *Runtime::RefHeap::getGlobal()->getController(),
          GC::ExclusiveState::Stopping);
      EXPECT_TRUE(Held);
      Entered->set();
      Leave->wait();
    });
    EXPECT_TRUE(Entered->wait());
    StopProbe Probe(Rig->TestVM);
    const auto Call = Rig->TestVM.asyncExecute("call");
    EXPECT_TRUE(waitForWorkerLock(Rig->TestVM));
    Task End([Owner = std::move(Rig)]() mutable { Owner.reset(); });
    EXPECT_TRUE(Probe.waitForStop());
    EXPECT_TRUE(End.isBlocked());
    Leave->set();
    ASSERT_TRUE(End.waitForEnd());
    ASSERT_TRUE(Window.waitForEnd());
    ASSERT_TRUE(Call.waitFor(std::chrono::seconds(0)));
    const auto Res = Call.get();
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::Interrupted);
    EXPECT_EQ(*Runs, 0U);
  }
}

TEST(VMTest, DestroyRacesWorkerStart) {
  // Test the end of a producer right after the launch of a call that never ends
  // by itself. The call gives the stop error, and nothing of it is left when
  // the destructor returns. Best-effort race.
  //
  //   1.  A VM.
  //   2.  An executor.
  const auto ExpectStopped = [](const CallHandle &Call) {
    ASSERT_TRUE(Call.waitFor(std::chrono::seconds(0)));
    const auto Res = Call.get();
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::Interrupted);
  };
  for (int I = 0; I < 50 && !HasFailure(); ++I) {
    SCOPED_TRACE(I);
    // 1.
    {
      auto Rig = std::make_shared<AsyncRig>();
      const auto Freed = Rig->HostFreed;
      const auto Call = Rig->TestVM.asyncExecute("loop");
      Call.waitFor(std::chrono::microseconds(I));
      Task End([Owner = std::move(Rig)]() mutable { Owner.reset(); });
      ASSERT_TRUE(End.waitForEnd());
      ExpectStopped(Call);
      EXPECT_TRUE(*Freed);
    }

    // 2.
    {
      auto Ex = std::make_shared<Executor::Executor>(Configure());
      const PinnedModule Module(*Ex);
      const auto Call = Ex->asyncInvoke(Module.find("loop"), {}, {});
      Module.Inst->terminate();
      Call.waitFor(std::chrono::microseconds(I));
      Task End([Owner = std::move(Ex)]() mutable { Owner.reset(); });
      ASSERT_TRUE(End.waitForEnd());
      ExpectStopped(Call);
      EXPECT_TRUE(*Module.Freed);
    }
  }
}

TEST(VMTest, LaunchWaitsForCleanup) {
  // Test a launch while a cleanup waits for an older call. The launch waits for
  // the end of the cleanup. Its argument is a root meanwhile, so another thread
  // can release the root that the caller had.
  // (module
  //   (func (export "id") (param anyref) (result anyref) (local.get 0)))
  const std::array<WasmEdge::Byte, 36> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01, 0x60,
      0x01, 0x6e, 0x01, 0x6e, 0x03, 0x02, 0x01, 0x00, 0x07, 0x06, 0x01, 0x02,
      0x69, 0x64, 0x00, 0x00, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x20, 0x00, 0x0b};
  const auto Maker = std::make_shared<AsyncRig>();
  const auto Arg = Maker->makeStruct(5);
  const auto Ref = Arg.first.get<RefVariant>();
  auto &Alloc = Runtime::RefHeap::getGlobal()->getController()->getAllocator();
  const int Owner = 0;
  auto Root = GC::RootReservation::make(Alloc, GC::RootKind::Host, &Owner, 1);
  ASSERT_TRUE(Root);
  Root->set(0, Ref);
  Root->commit();

  const auto Rig = std::make_shared<AsyncRig>();
  HeldCleanup Cleanup(Rig);
  const auto Call = std::make_shared<CallHandle>();
  Task Launch([Rig, Call, Arg, Wasm] {
    *Call = Rig->TestVM.asyncRunWasmFile(Wasm, "id", {&Arg.first, 1},
                                         {&Arg.second, 1});
  });
  EXPECT_TRUE(Launch.isBlocked());
  EXPECT_EQ(Rig->countRoots(), 1U);
  EXPECT_TRUE(Alloc.releaseRef(&Owner, Ref));
  EXPECT_TRUE(Launch.isBlocked());
  ASSERT_TRUE(Cleanup.release());
  ASSERT_TRUE(Launch.waitForEnd());
  ASSERT_TRUE(Rig->waitForEnd(*Call));
  const auto Res = Call->get();
  ASSERT_TRUE(Res);
  EXPECT_TRUE((*Res)[0].first.get<RefVariant>().isSameRef(Ref));
}

TEST(VMTest, FinalizerLaunchDuringCleanup) {
  // Test a finalizer that launches a call on a VM during a cleanup of the VM.
  //
  //   1.  The cleanup runs the finalizer, after it took away the modules. The
  //       call runs.
  //   2.  The finalizer runs on another thread while the cleanup waits. The
  //       launch fails at once.

  // 1.
  {
    const auto Rig = std::make_shared<AsyncRig>();
    const auto Call = std::make_shared<CallHandle>();
    Rig->OnFree = [Call, &TestVM = Rig->TestVM] {
      EXPECT_FALSE(TestVM.holdsModule());
      *Call = TestVM.asyncRunWasmFile(ConstFuncWasm, "f");
    };
    Rig->Host.reset();
    EXPECT_FALSE(*Rig->HostFreed);
    Task Cleanup([Rig] { Rig->TestVM.cleanup(); });
    ASSERT_TRUE(Cleanup.waitForEnd());
    EXPECT_TRUE(*Rig->HostFreed);
    ASSERT_TRUE(Call->valid());
    Rig->expectI32(*Call, 7);
  }

  // 2.
  {
    const auto Rig = std::make_shared<AsyncRig>();
    HeldCleanup Cleanup(Rig);
    const auto Call = std::make_shared<CallHandle>();
    Task Finalize([Rig, Call] {
      auto *const Mod = new Runtime::Instance::ModuleInstance(
          "other", nullptr, [Call, &TestVM = Rig->TestVM](void *) {
            *Call = TestVM.asyncRunWasmFile(ConstFuncWasm, "f");
          });
      Mod->terminate();
    });
    ASSERT_TRUE(Finalize.waitForEnd());
    EXPECT_TRUE(Cleanup.isBlocked());
    EXPECT_TRUE(Call->waitFor(std::chrono::seconds(0)));
    Rig->expectError(*Call, ErrCode::Value::WrongVMWorkflow);
    ASSERT_TRUE(Cleanup.release());
  }
}

TEST(VMTest, StoppedLaunchDuringCleanup) {
  // Test a stop of a call whose worker waits for the lock of the VM while a
  // cleanup waits for the worker. The function does not run, and the cleanup
  // ends. Best-effort: a wait that ends late is not seen.
  const auto Rig = std::make_shared<AsyncRig>();
  const auto Entered = std::make_shared<Event>();
  const auto Pending = std::make_shared<Event>();
  const auto Leave = std::make_shared<Event>();
  Rig->OnRun = [Entered, Pending, Leave, &On = *Rig] {
    Entered->set();
    EXPECT_TRUE(On.waitForCleanup());
    Pending->set();
    EXPECT_TRUE(Leave->wait());
  };
  // The run holds the lock until the host function returns.
  Task Run([Rig] { Rig->TestVM.runWasmFile(StartWasm, "f"); });
  EXPECT_TRUE(Entered->wait());
  const auto Call = Rig->TestVM.asyncExecute("f");
  Task Cleanup([Rig] { Rig->TestVM.cleanup(); });
  EXPECT_TRUE(Pending->wait());
  EXPECT_FALSE(Call.waitFor(std::chrono::milliseconds(50)));
  Rig->TestVM.stop();
  EXPECT_TRUE(Cleanup.isBlocked());
  Leave->set();
  ASSERT_TRUE(Run.waitForEnd());
  ASSERT_TRUE(Cleanup.waitForEnd());
  ASSERT_TRUE(Call.waitFor(std::chrono::seconds(0)));
  Rig->expectError(Call, ErrCode::Value::Interrupted);
  EXPECT_FALSE(Rig->TestVM.holdsModule());
}

TEST(VMTest, CleanupFromForeignCallback) {
  // Test a cleanup of a VM in a host function that another VM runs, while a
  // worker of the first VM waits for the lock of the other one. The cleanup
  // does nothing. A debug build asserts. Best-effort: a delay lets the worker
  // reach the lock.
#ifdef NDEBUG
  const auto Outer = std::make_shared<AsyncRig>();
  const auto Inner = std::make_shared<AsyncRig>();
  const auto Entered = std::make_shared<Event>();
  const auto Waiting = std::make_shared<Event>();
  Outer->OnRun = [Entered, Waiting, &TestVM = Inner->TestVM] {
    Entered->set();
    EXPECT_TRUE(Waiting->wait());
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    TestVM.cleanup();
  };
  Inner->OnRun = [Waiting, &TestVM = Outer->TestVM] {
    Waiting->set();
    EXPECT_TRUE(TestVM.loadWasm(ConstFuncWasm));
  };
  Task Run([Outer, Inner] { EXPECT_TRUE(Outer->TestVM.execute("call")); });
  EXPECT_TRUE(Entered->wait());
  const auto Call = Inner->TestVM.asyncExecute("call");
  ASSERT_TRUE(Run.waitForEnd());
  ASSERT_TRUE(Inner->waitForEnd(Call));
  EXPECT_TRUE(Call.get());
  Inner->expectI32(Inner->TestVM.asyncExecute("f"), 7);
#else
  expectAbort("cleanup on a thread", [] {
    const auto Outer = std::make_shared<AsyncRig>();
    VM::VM Inner{Configure()};
    Outer->OnRun = [&Inner] { Inner.cleanup(); };
    Outer->TestVM.execute("call");
  });
#endif
}

TEST(VMTest, LaunchUnderForeignMutexFails) {
  // Test a launch on a VM in a host function that another VM runs, while a
  // cleanup of the first VM waits for a worker that waits for the lock of the
  // other one. The launch fails at once. Best-effort: a delay lets the worker
  // reach the lock.
  const auto Outer = std::make_shared<AsyncRig>();
  const auto Inner = std::make_shared<AsyncRig>();
  const auto Entered = std::make_shared<Event>();
  const auto Waiting = std::make_shared<Event>();
  const auto Call = std::make_shared<CallHandle>();
  Outer->OnRun = [Entered, Waiting, Call, &TestVM = Inner->TestVM] {
    Entered->set();
    EXPECT_TRUE(Waiting->wait());
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    *Call = TestVM.asyncRunWasmFile(ConstFuncWasm, "f");
  };
  Inner->OnRun = [Waiting, &On = *Inner, &TestVM = Outer->TestVM] {
    EXPECT_TRUE(On.waitForCleanup());
    Waiting->set();
    EXPECT_TRUE(TestVM.loadWasm(ConstFuncWasm));
  };
  Task Run([Outer, Inner] { EXPECT_TRUE(Outer->TestVM.execute("call")); });
  EXPECT_TRUE(Entered->wait());
  Inner->TestVM.asyncExecute("call");
  Task Cleanup([Inner, Outer] { Inner->TestVM.cleanup(); });
  ASSERT_TRUE(Run.waitForEnd());
  ASSERT_TRUE(Cleanup.waitForEnd());
  ASSERT_TRUE(Call->valid());
  EXPECT_TRUE(Call->waitFor(std::chrono::seconds(0)));
  Inner->expectError(*Call, ErrCode::Value::WrongVMWorkflow);
  EXPECT_FALSE(Inner->TestVM.holdsModule());
}

TEST(VMTest, CleanupFromHostCallback) {
  // Test a cleanup of a VM in a host function that the VM runs. The cleanup
  // does nothing, and the call goes on. A debug build asserts.
  //
  //   1.  In a synchronous call.
  //   2.  On a worker.
  //   3.  In a call that another VM made in a host function of the first VM.
#ifdef NDEBUG
  const auto Rig = std::make_shared<AsyncRig>();
  const auto Other = std::make_shared<AsyncRig>();
  const auto Expect = [&] { Rig->expectI32(Rig->TestVM.asyncExecute("f"), 7); };

  // 1.
  Rig->OnRun = [&TestVM = Rig->TestVM] { TestVM.cleanup(); };
  Task Run([Rig] { EXPECT_TRUE(Rig->TestVM.execute("call")); });
  ASSERT_TRUE(Run.waitForEnd());
  Expect();

  // 2.
  const auto Call = Rig->TestVM.asyncExecute("call");
  ASSERT_TRUE(Rig->waitForEnd(Call));
  EXPECT_TRUE(Call.get());
  Expect();

  // 3.
  Other->OnRun = [&TestVM = Rig->TestVM] { TestVM.cleanup(); };
  Rig->OnRun = [&TestVM = Other->TestVM] {
    EXPECT_TRUE(TestVM.execute("call"));
  };
  Task Nested([Rig, Other] { EXPECT_TRUE(Rig->TestVM.execute("call")); });
  ASSERT_TRUE(Nested.waitForEnd());
  Expect();
#else
  for (const bool OnWorker : {false, true}) {
    SCOPED_TRACE(OnWorker ? "worker" : "synchronous call");
    expectAbort("cleanup on a thread", [OnWorker] {
      const auto Rig = std::make_shared<AsyncRig>();
      Rig->OnRun = [&TestVM = Rig->TestVM] { TestVM.cleanup(); };
      if (OnWorker) {
        Rig->waitForEnd(Rig->TestVM.asyncExecute("call"));
      } else {
        Rig->TestVM.execute("call");
      }
    });
  }
#endif
}

TEST(VMTest, FinalizerInvokesAndLaunches) {
  // Test a finalizer that uses a VM while another thread uses the VM too.
  //
  //   1.  A call and a launch succeed.
  //   2.  A wait for a handle returns at once with an error, except for a
  //       handle without a control block.
  //   3.  The thread can wait again after the finalizer.
  const auto Rig = std::make_shared<AsyncRig>();
  const auto Call = std::make_shared<CallHandle>();
  const auto Entered = std::make_shared<Event>();
  const auto Leave = std::make_shared<Event>();
  const auto Runs = std::make_shared<std::atomic<uint32_t>>(0);
  Rig->OnRun = [Runs] { ++*Runs; };
  Task Finalize([Rig, Call, Entered, Leave] {
    auto *const Mod = new Runtime::Instance::ModuleInstance(
        "other", nullptr, [=, &TestVM = Rig->TestVM](void *) {
          // 1.
          const auto Res = TestVM.execute("f");
          EXPECT_TRUE(Res);
          TestVM.asyncExecute("call");
          *Call = TestVM.asyncExecute("f");

          // 2.
          Call->wait();
          EXPECT_FALSE(Call->waitFor(Limit));
          EXPECT_FALSE(
              Call->waitUntil(std::chrono::steady_clock::now() + Limit));
          const auto Waited = Call->get();
          EXPECT_FALSE(Waited);
          if (!Waited) {
            EXPECT_EQ(Waited.error(), ErrCode::Value::WrongVMWorkflow);
          }
          const auto Inline =
              CallHandle::makeError(ErrCode::Value::AllocationFailed);
          EXPECT_TRUE(Inline.waitFor(std::chrono::seconds(0)));
          const auto InlineRes = Inline.get();
          EXPECT_FALSE(InlineRes);
          if (!InlineRes) {
            EXPECT_EQ(InlineRes.error(), ErrCode::Value::AllocationFailed);
          }
          Entered->set();
          EXPECT_TRUE(Leave->wait());
        });
    Mod->terminate();

    // 3.
    Rig->expectI32(*Call, 7);
  });
  EXPECT_TRUE(Entered->wait());
  EXPECT_TRUE(Rig->TestVM.execute("f"));
  Rig->expectI32(*Call, 7);
  EXPECT_TRUE(Finalize.isBlocked());
  Leave->set();
  ASSERT_TRUE(Finalize.waitForEnd());
  // The cleanup waits for the call whose handle is gone.
  Task Cleanup([Rig] { Rig->TestVM.cleanup(); });
  ASSERT_TRUE(Cleanup.waitForEnd());
  EXPECT_EQ(*Runs, 1U);
}

TEST(VMTest, LaunchFromWorkerCallback) {
  // Test launches in a host function that a worker runs, while a cleanup waits
  // for this worker. They fail at once, and the cleanup ends.
  const auto Rig = std::make_shared<AsyncRig>();
  const auto Calls = std::make_shared<std::array<CallHandle, 2>>();
  HeldCleanup Cleanup(Rig, [Calls, &TestVM = Rig->TestVM] {
    *Calls = {TestVM.asyncExecute("f"),
              TestVM.asyncRunWasmFile(ConstFuncWasm, "f")};
  });
  for (const auto &Call : *Calls) {
    EXPECT_TRUE(Call.waitFor(std::chrono::seconds(0)));
    Rig->expectError(Call, ErrCode::Value::WrongVMWorkflow);
  }
  EXPECT_TRUE(Cleanup.isBlocked());
  ASSERT_TRUE(Cleanup.release());
  EXPECT_FALSE(Rig->TestVM.holdsModule());
  Rig->expectI32(Rig->TestVM.asyncRunWasmFile(ConstFuncWasm, "f"), 7);
}

TEST(VMTest, CleanupsWithConcurrentLaunch) {
  // Test two cleanups and a launch that wait at the same time. All of them end,
  // and the call runs. Best-effort race.
  for (int I = 0; I < 20 && !HasFailure(); ++I) {
    SCOPED_TRACE(I);
    const auto Rig = std::make_shared<AsyncRig>();
    HeldCleanup First(Rig);
    const auto Call = std::make_shared<CallHandle>();
    Task Second([Rig] { Rig->TestVM.cleanup(); });
    Task Launch([Rig, Call] {
      *Call = Rig->TestVM.asyncRunWasmFile(ConstFuncWasm, "f");
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(I % 5));
    ASSERT_TRUE(First.release());
    ASSERT_TRUE(Second.waitForEnd());
    ASSERT_TRUE(Launch.waitForEnd());
    Rig->expectI32(*Call, 7);
  }
}

TEST(VMTest, CleanupKeepsWorkerStatistics) {
  // Test the statistics of a VM while a cleanup waits for a worker. They stay
  // until the worker ended. Best-effort: a delay lets the cleanup reach its
  // wait.
  Configure Conf;
  Conf.getStatisticsConfigure().setInstructionCounting(true);
  Conf.getStatisticsConfigure().setCostMeasuring(true);
  Conf.getStatisticsConfigure().setTimeMeasuring(true);
  const auto Rig = std::make_shared<AsyncRig>(Conf);
  const auto &Stat = Rig->TestVM.getStatistics();
  HeldCleanup Cleanup(Rig, [&Stat] {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    EXPECT_GT(Stat.getInstrCount(), 0U);
    EXPECT_GT(Stat.getTotalCost(), 0U);
    EXPECT_GT(Stat.getTotalExecTime().count(), 0);
  });
  EXPECT_GT(Stat.getInstrCount(), 0U);
  ASSERT_TRUE(Cleanup.release());
  EXPECT_EQ(Stat.getInstrCount(), 0U);
  EXPECT_EQ(Stat.getTotalCost(), 0U);
  EXPECT_EQ(Stat.getTotalExecTime().count(), 0);
}

// An in-process plug-in. It stays for the rest of the process, so it has its
// modules only while a test sets `HasCounted`. It counts the modules that did
// not end, and records the load of the newest module of each kind.
bool HasCounted = false;
uint32_t AliveCounted = 0;
extern Plugin::PluginModule::ModuleDescriptor CountedModuleDesc[2];
std::array<uint64_t, 2> CountedLoads{};

Runtime::Instance::ModuleInstance *
createCounted(const Plugin::PluginModule::ModuleDescriptor *Desc) noexcept {
  if (!HasCounted) {
    return nullptr;
  }
  CountedLoads[static_cast<size_t>(Desc - CountedModuleDesc)] =
      Plugin::LoadScope::getId();
  try {
    auto *const Mod =
        new Runtime::Instance::ModuleInstance(Desc->Name, nullptr, [](void *) {
          EXPECT_EQ(GC::Controller::getLockDepth(), 0U);
          --AliveCounted;
        });
    ++AliveCounted;
    return Mod;
  } catch (const std::bad_alloc &) {
    return nullptr;
  }
}

Plugin::PluginModule::ModuleDescriptor CountedModuleDesc[2]{
    {
        /* Name */ "counted",
        /* Description */ "",
        /* Create */ createCounted,
    },
    {
        /* Name */ "counted_too",
        /* Description */ "",
        /* Create */ createCounted,
    },
};

Plugin::Plugin::PluginDescriptor CountedPluginDesc{
    /* Name */ "wasmedge_test_counted",
    /* Description */ "",
    /* APIVersion */ Plugin::Plugin::CurrentAPIVersion,
    /* Version */ {0, 1, 0, 0},
    /* ModuleCount */ 2,
    /* ModuleDescriptions */ CountedModuleDesc,
    /* ComponentCount */ 0,
    /* ComponentDescriptions */ nullptr,
    /* AddOptions */ nullptr,
};

TEST(VMTest, PluginLoadIds) {
  // Test the id that a plug-in sees when it makes a module.
  //
  //   1.  All modules of a VM have one id, and a cleanup gives a new one.
  //   2.  A module that the host makes has the id 0.
  //   3.  The end of a scope restores the outer id, also by an exception.
  Plugin::Plugin::registerPlugin(&CountedPluginDesc);
  HasCounted = true;
  const auto TakeLoad = [] {
    EXPECT_EQ(Plugin::LoadScope::getId(), 0U);
    EXPECT_EQ(CountedLoads[0], CountedLoads[1]);
    return std::exchange(CountedLoads, {})[0];
  };

  // 1.
  VM::VM TestVM{Configure()};
  const uint64_t First = TakeLoad();
  TestVM.cleanup();
  const uint64_t Second = TakeLoad();
  {
    const VM::VM Other{Configure()};
  }
  const uint64_t Third = TakeLoad();
  EXPECT_EQ(std::set<uint64_t>({0, First, Second, Third}).size(), 4U);

  // 2.
  const auto *const Plug = Plugin::Plugin::find("wasmedge_test_counted");
  ASSERT_NE(Plug, nullptr);
  CountedLoads = {1, 1};
  for (const auto &Module : Plug->modules()) {
    EXPECT_NE(Module.create(), nullptr);
  }
  EXPECT_EQ(TakeLoad(), 0U);

  // 3.
  {
    const Plugin::LoadScope Outer;
    const uint64_t Id = Plugin::LoadScope::getId();
    EXPECT_GT(Id, Third);
    try {
      const Plugin::LoadScope Inner;
      EXPECT_GT(Plugin::LoadScope::getId(), Id);
      throw std::bad_alloc();
    } catch (const std::bad_alloc &) {
    }
    EXPECT_EQ(Plugin::LoadScope::getId(), Id);
    std::thread([] { EXPECT_EQ(Plugin::LoadScope::getId(), 0U); }).join();
  }
  EXPECT_EQ(Plugin::LoadScope::getId(), 0U);
  HasCounted = false;
}

TEST(VMTest, RegistrationWithoutMemory) {
  // Test a registration of a host module when one of its allocations fails, for
  // each of them.
  //
  //   1.  A failure leaves no entry in the store, no record in the VM, and no
  //       link of the module, and freezes no export.
  //   2.  The registration without a failure makes all three.
#if WASMEDGE_TEST_HAS_ALLOC_FAIL
  struct LinkedModule : Runtime::Instance::ModuleInstance {
    using ModuleInstance::ModuleInstance;
    std::size_t getLinkNum() const { return LinkedStore.size(); }
  };
  // Too long for a string without an allocation.
  const std::string Name(100, 'n');
  LinkedModule Host("host");
  Runtime::StoreManager Store;
  VM::VM TestVM{Configure(), Store};
  const auto Size = Store.getModuleListSize();
  uint32_t Failures = 0;
  bool Failed = true;
  for (int64_t I = 0; Failed && !HasFailure(); ++I) {
    SCOPED_TRACE(I);
    Expect<void> Res;
    AllocFail::Allowed = I;
    try {
      Res = TestVM.registerModule(Name, Host);
    } catch (const std::bad_alloc &) {
    }
    Failed = AllocFail::Allowed < 0;
    AllocFail::Allowed = -1;
    if (Failed) {
      // 1.
      ++Failures;
      EXPECT_EQ(Store.getModuleListSize(), Size);
      EXPECT_EQ(Store.findModule(Name), nullptr);
      EXPECT_FALSE(TestVM.unregisterModule(Name));
      EXPECT_EQ(Host.getLinkNum(), 0U);
      EXPECT_FALSE(Host.isInstantiateFinalized());
      EXPECT_TRUE(Host.addHostFunc("f" + std::to_string(I),
                                   std::make_unique<CallTest>([] {})));
    } else {
      // 2.
      EXPECT_TRUE(Res);
      EXPECT_EQ(Store.findModule(Name), &Host);
      EXPECT_EQ(Host.getLinkNum(), 1U);
      EXPECT_TRUE(Host.isInstantiateFinalized());
    }
  }
  // The entry and the link, their names, and the name of the record.
  EXPECT_GE(Failures, 5U);
#else
  GTEST_SKIP() << "the test binary cannot make an allocation fail";
#endif
}

TEST(VMTest, CleanupWithoutMemory) {
  // Test a cleanup when one of its allocations fails, for each of them. The VM
  // has an importer and its provider. Each module ends once, with no lock of
  // the VM held, and the VM can go on.
  //
  //   1.  A later cleanup succeeds and gives a clean VM.
  //   2.  The VM ends right after the failure. A store of the embedder keeps no
  //       module of it.
#if WASMEDGE_TEST_HAS_ALLOC_FAIL
  // (module
  //   (import "p" "f" (func $f (result i32)))
  //   (import "host" "run" (func))
  //   (func (export "f") (result i32) (call $f)))
  const std::array<WasmEdge::Byte, 57> ImporterWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x60,
      0x00, 0x01, 0x7f, 0x60, 0x00, 0x00, 0x02, 0x12, 0x02, 0x01, 0x70, 0x01,
      0x66, 0x00, 0x00, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x03, 0x72, 0x75, 0x6e,
      0x00, 0x01, 0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01, 0x66, 0x00,
      0x02, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x10, 0x00, 0x0b};
  Plugin::Plugin::registerPlugin(&CountedPluginDesc);
  HasCounted = true;
  Configure Conf;
  Conf.addHostRegistration(HostRegistration::Wasi);
  const std::string_view WasiName = "wasi_snapshot_preview1";
  for (const bool Again : {true, false}) {
    bool Failed = true;
    // Failures that left the VM as it was, and the ones after the swap.
    uint32_t Early = 0;
    uint32_t Late = 0;
    for (int64_t I = 0; Failed && !HasFailure(); ++I) {
      SCOPED_TRACE(I);
      const uint32_t Alive = AliveCounted;
      Runtime::StoreManager Store;
      // Number of the ends of the host modules, which end with the provider and
      // with the two importers.
      std::array<uint32_t, 2> Ends{};
      std::vector<CallHandle> Calls;
      auto TestVM = std::make_unique<VM::VM>(Conf, Store);
      const auto Register = [&](std::string_view Name, Span<const Byte> Wasm,
                                uint32_t &End) {
        auto *const Host = new Runtime::Instance::ModuleInstance(
            "host", &End, [&TestVM, &Calls](void *Data) {
              const auto Allowed = std::exchange(AllocFail::Allowed, -1);
              ++*static_cast<uint32_t *>(Data);
              EXPECT_EQ(GC::Controller::getLockDepth(), 0U);
              if (TestVM) {
                Calls.push_back(TestVM->asyncExecute("none", "f"));
              }
              AllocFail::Allowed = Allowed;
            });
        Host->addHostFunc("run", std::make_unique<CallTest>([] {}));
        EXPECT_TRUE(TestVM->registerModule(*Host));
        EXPECT_TRUE(TestVM->registerModule(Name, Wasm));
        if (Name != "p") {
          EXPECT_TRUE(TestVM->loadWasm(Wasm));
          EXPECT_TRUE(TestVM->validate());
          EXPECT_TRUE(TestVM->instantiate());
        }
        // The modules that import it keep it.
        Host->terminate();
      };
      Register("p", StartWasm, Ends[0]);
      Register("c", ImporterWasm, Ends[1]);

      AllocFail::Allowed = I;
      try {
        TestVM->cleanup();
      } catch (const std::bad_alloc &) {
      }
      Failed = AllocFail::Allowed < 0;
      AllocFail::Allowed = -1;
      EXPECT_EQ(Plugin::LoadScope::getId(), 0U);
      EXPECT_EQ(Ends[0], Ends[1]);
      if (!Failed) {
        EXPECT_EQ(Ends[0], 1U);
      }
      if (Ends[0] == 0) {
        // Nothing changed.
        ++Early;
        const auto Res = TestVM->execute("c", "f");
        ASSERT_TRUE(Res);
        EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 9U);
        EXPECT_TRUE(TestVM->execute("f"));
      } else if (Failed) {
        ++Late;
        EXPECT_FALSE(TestVM->validate());
        EXPECT_FALSE(TestVM->instantiate());
        EXPECT_FALSE(TestVM->execute("f"));
      }

      if (Again) {
        TestVM->cleanup();
        EXPECT_EQ(Ends[0], 1U);
        EXPECT_EQ(Ends[1], 1U);
        EXPECT_EQ(AliveCounted, Alive + 2);
        EXPECT_FALSE(TestVM->holdsModule());
        EXPECT_EQ(Store.findModule("c"), nullptr);
        EXPECT_NE(Store.findModule("counted"), nullptr);
        const auto *const Wasi =
            TestVM->getImportModule(HostRegistration::Wasi);
        EXPECT_NE(Wasi, nullptr);
        EXPECT_EQ(Store.findModule(WasiName), Wasi);
        EXPECT_FALSE(TestVM->validate());
        const auto Res = TestVM->runWasmFile(ConstFuncWasm, "f");
        ASSERT_TRUE(Res);
        EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 7U);
      }
      for (const auto &Call : Calls) {
        // A launch during a cleanup gives another error.
        ASSERT_TRUE(Call.waitFor(Limit));
        EXPECT_EQ(Call.get().error(), ErrCode::Value::WrongInstanceAddress);
      }
      TestVM.reset();
      EXPECT_EQ(Ends[0], 1U);
      EXPECT_EQ(Ends[1], 1U);
      EXPECT_EQ(AliveCounted, Alive);
      EXPECT_EQ(Store.findModule(WasiName), nullptr);
      EXPECT_EQ(Store.findModule("counted"), nullptr);
    }
    EXPECT_GT(Early, 0U);
    EXPECT_GT(Late, 0U);
  }
  HasCounted = false;
#else
  GTEST_SKIP() << "the test binary cannot make an allocation fail";
#endif
}

TEST(VMTest, UnsupportedEndAborts) {
  // Test the end of a producer on a thread that cannot wait for it. The process
  // aborts in every build, except in the last case.
  //
  //   1.  A VM in a finalizer.
  //   2.  An executor in a finalizer.
  //   3.  A VM in a host function that it runs, also through another VM.
  //   4.  A VM with an async call, under the lock of another VM. Only a debug
  //       build asserts. Without an async call this is allowed.

  // 1.
  expectAbort("ends in one of its own calls", [] {
    auto *const TestVM = new VM::VM(Configure());
    auto *const Mod = new Runtime::Instance::ModuleInstance(
        "other", nullptr, [TestVM](void *) { delete TestVM; });
    Mod->terminate();
  });

  // 2.
  expectAbort("ends in one of its own calls", [] {
    auto *const Ex = new Executor::Executor(Configure());
    auto *const Mod = new Runtime::Instance::ModuleInstance(
        "other", nullptr, [Ex](void *) { delete Ex; });
    Mod->terminate();
  });

  // 3.
  for (const bool Nested : {false, true}) {
    SCOPED_TRACE(Nested ? "through another VM" : "own host function");
    expectAbort("ends in one of its own calls", [Nested] {
      const auto Other = std::make_shared<AsyncRig>();
      auto *const TestVM = new VM::VM(Configure());
      Other->OnRun = [TestVM] { delete TestVM; };
      auto *const Host = new Runtime::Instance::ModuleInstance("host");
      Host->addHostFunc("run", std::make_unique<CallTest>([&] {
                          if (Nested) {
                            Other->TestVM.execute("call");
                          } else {
                            Other->OnRun();
                          }
                        }));
      EXPECT_TRUE(TestVM->registerModule(*Host));
      TestVM->runWasmFile(CallWasm, "call");
    });
  }

  // 4.
#ifndef NDEBUG
  expectAbort("end of a producer with async calls", [] {
    auto Inner = std::make_shared<AsyncRig>();
    const auto Ready = std::make_shared<Event>();
    Inner->OnRun = [Ready] { Ready->set(); };
    const auto Outer = std::make_shared<AsyncRig>();
    Outer->OnRun = [&Inner, Ready] {
      Inner->TestVM.asyncExecute("loop");
      EXPECT_TRUE(Ready->wait());
      Inner.reset();
    };
    Outer->TestVM.execute("call");
  });
#endif
  const auto Outer = std::make_shared<AsyncRig>();
  Outer->OnRun = [] {
    VM::VM Inner{Configure()};
    EXPECT_TRUE(Inner.runWasmFile(ConstFuncWasm, "f"));
  };
  EXPECT_TRUE(Outer->TestVM.execute("call"));
}

TEST(VMTest, WaitUnderVMLock) {
  // Test a wait for a handle in a host function that a VM runs.
  //
  //   1.  A call of another VM, and a call of the executor. The wait ends.
  //   2.  A call of the same VM, which needs the lock of the VM. A debug build
  //       asserts.

  // 1.
  {
    const auto Rig = std::make_shared<AsyncRig>();
    const auto Other = std::make_shared<AsyncRig>();
    Rig->OnRun = [&On = *Rig, &TestVM = Other->TestVM] {
      const auto Call = TestVM.asyncExecute("f");
      EXPECT_TRUE(Call.waitFor(Limit));
      const auto OwnCall = On.TestVM.getExecutor().asyncInvoke(
          On.TestVM.getActiveModule()->findFuncExports("f"), {}, {});
      EXPECT_TRUE(OwnCall.waitFor(Limit));
    };
    EXPECT_TRUE(Rig->TestVM.execute("call"));
  }

  // 2.
#ifndef NDEBUG
  expectAbort("wait for an async call of a VM", [] {
    const auto Rig = std::make_shared<AsyncRig>();
    Rig->OnRun = [&TestVM = Rig->TestVM] {
      TestVM.asyncExecute("f").waitFor(Limit);
    };
    // The run holds the lock alone, so the worker cannot end.
    Rig->TestVM.runWasmFile(StartWasm, "f");
  });
#endif
}

// Lifetime word of the module that a store lists as `Name`.
const auto &getWord(const Runtime::StoreManager &Store, std::string_view Name) {
  return Store.findModule(Name)->getNode()->Word;
}

TEST(VMTest, NamedCallPinsModule) {
  // Test a call by name while another VM with the same store unregisters the
  // module. The call ends as usual, and the module and its providers stay. They
  // are pending, which is a leak, so each case runs in a process that ends with
  // no leak check.
  //
  //   1.  The call names the module that defines the function.
  //   2.  The call names a module that exports an import. The defining module
  //       is unregistered too.
  //   3.  The host function of the call makes another call by name and
  //       unregisters the module.
#if !WASMEDGE_OS_WINDOWS
  // (module
  //   (import "m" "f" (func $f (result i32)))
  //   (export "f" (func $f)))
  const std::array<WasmEdge::Byte, 31> ReexportWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01,
      0x60, 0x00, 0x01, 0x7f, 0x02, 0x07, 0x01, 0x01, 0x6d, 0x01, 0x66,
      0x00, 0x00, 0x07, 0x05, 0x01, 0x01, 0x66, 0x00, 0x00};
  for (const int Case : {1, 2, 3}) {
    SCOPED_TRACE(Case);
    const auto Res = Subprocess::runChild(
        [Case, &ReexportWasm] {
          const Configure Conf;
          Runtime::StoreManager Store;
          VM::VM Caller(Conf, Store);
          VM::VM Owner(Conf, Store);
          const auto &Modules = Runtime::RefHeap::getGlobal()
                                    ->getController()
                                    ->getAllocator()
                                    .getModules();
          std::atomic<bool> HostFreed{false};
          std::function<void()> OnRun;
          auto *const Host = new Runtime::Instance::ModuleInstance(
              "host", nullptr, [&HostFreed](void *) { HostFreed = true; });
          EXPECT_TRUE(Host->addHostFunc(
              "run", std::make_unique<CallTest>([&OnRun] { OnRun(); })));
          EXPECT_TRUE(Owner.registerModule(*Host));
          EXPECT_TRUE(Owner.registerModule("m", NamedWasm));
          EXPECT_TRUE(Owner.registerModule("r", ReexportWasm));
          Host->terminate();
          const std::string_view Name = Case == 2 ? "r" : "m";
          if (Case != 2) {
            EXPECT_TRUE(Owner.unregisterModule("r"));
          }
          // Only the host module is pending.
          EXPECT_EQ(Modules.getPendingCount(), 1U);
          const auto &Word = getWord(Store, Name);
          const auto Unregister = [&] {
            EXPECT_EQ(Word.load().AsyncPins, 1U);
            EXPECT_TRUE(Owner.unregisterModule("m"));
            if (Case == 2) {
              EXPECT_TRUE(Owner.unregisterModule("r"));
            }
            EXPECT_EQ(Store.findModule(Name), nullptr);
            EXPECT_TRUE(Word.load().Pending);
            EXPECT_EQ(Word.load().AsyncPins, 1U);
          };
          const auto Call = [&] {
            const auto Got = Caller.execute(Name, "f");
            ASSERT_TRUE(Got);
            EXPECT_EQ((*Got)[0].first.get<uint32_t>(), 7U);
          };

          if (Case == 3) {
            uint32_t Depth = 0;
            OnRun = [&] {
              if (++Depth == 1) {
                const auto Inner = Caller.execute(Name, "trap");
                EXPECT_FALSE(Inner);
                EXPECT_EQ(Inner.error(), ErrCode::Value::Unreachable);
                Unregister();
                const auto Late = Caller.execute(Name, "f");
                EXPECT_FALSE(Late);
                EXPECT_EQ(Late.error(), ErrCode::Value::WrongInstanceAddress);
              } else {
                EXPECT_EQ(Word.load().AsyncPins, 2U);
              }
            };
            Call();
            EXPECT_EQ(Depth, 2U);
          } else {
            Event Entered;
            Event Leave;
            OnRun = [&] {
              Entered.set();
              EXPECT_TRUE(Leave.wait());
            };
            std::thread Thread(Call);
            EXPECT_TRUE(Entered.wait());
            Unregister();
            Leave.set();
            Thread.join();
          }

          EXPECT_FALSE(HostFreed);
          EXPECT_TRUE(Word.load().Pending);
          EXPECT_EQ(Word.load().AsyncPins, 0U);
          EXPECT_EQ(Modules.getPendingCount(), Case == 2 ? 3U : 2U);
          std::fflush(nullptr);
          _exit(HasFailure() ? 1 : 0);
          return 0;
        },
        std::chrono::seconds(60));
    EXPECT_FALSE(Res.TimedOut);
    EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
  }
#else
  GTEST_SKIP() << "the child process needs a POSIX host";
#endif
}

TEST(VMTest, NamedCallReleasesItsPin) {
  // Test that a call by name holds one async pin until its end, so that an
  // unregister after it deletes the module at once.
  //
  //   1.  A call that succeeds.
  //   2.  A call that traps.
  //   3.  A call of an unknown export.
  //   4.  An async call that succeeds.
  VM::VM TestVM{Configure()};
  auto &Store = TestVM.getStoreManager();
  std::atomic<bool> HostFreed{false};
  std::atomic<uint32_t> Runs{0};
  auto *const Host = new Runtime::Instance::ModuleInstance(
      "host", nullptr, [&HostFreed](void *) { HostFreed = true; });
  ASSERT_TRUE(Host->addHostFunc("run", std::make_unique<CallTest>([&] {
                                  ++Runs;
                                  EXPECT_EQ(
                                      getWord(Store, "m").load().AsyncPins, 1U);
                                })));
  ASSERT_TRUE(TestVM.registerModule(*Host));
  ASSERT_TRUE(TestVM.registerModule("m", NamedWasm));
  Host->terminate();
  const auto &Word = getWord(Store, "m");

  // 1. A call that succeeds.
  EXPECT_TRUE(TestVM.execute("m", "f"));
  EXPECT_EQ(Word.load().AsyncPins, 0U);

  // 2. A call that traps.
  {
    const auto Res = TestVM.execute("m", "trap");
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::Unreachable);
    EXPECT_EQ(Word.load().AsyncPins, 0U);
  }

  // 3. A call of an unknown export.
  {
    const auto Res = TestVM.execute("m", "none");
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::FuncNotFound);
    EXPECT_EQ(Word.load().AsyncPins, 0U);
  }

  // 4. An async call that succeeds.
  EXPECT_TRUE(TestVM.asyncExecute("m", "f").get());
  EXPECT_EQ(Word.load().AsyncPins, 0U);

  EXPECT_EQ(Runs, 3U);
  EXPECT_FALSE(HostFreed);
  EXPECT_TRUE(TestVM.unregisterModule("m"));
  EXPECT_TRUE(HostFreed);
}

TEST(VMTest, ExactDeletionInSharedStore) {
  // Test that a VM unregisters only what it registered. Two VMs share a store.
  //
  //   1.  Another party unregistered the module of the first VM, and the second
  //       VM uses the name now.
  //   2.  Only the second VM registered the name.
  //   3.  The first VM registered the name again. The newest one goes first.
  //   4.  The same with a module of the embedder. No old record stays.
  //   5.  A module of the embedder with two names.
  const Configure Conf;
  Runtime::StoreManager Store;
  VM::VM First(Conf, Store);
  VM::VM Second(Conf, Store);
  // ConstFuncWasm with the result 8.
  auto OtherWasm = ConstFuncWasm;
  OtherWasm[32] = 0x08;
  const auto ExpectNoRecord = [&First](std::string_view Name) {
    const auto Res = First.unregisterModule(Name);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::WrongVMWorkflow);
  };
  const auto ExpectResult = [&First](std::string_view Name, uint32_t Value) {
    const auto Res = First.execute(Name, "f");
    ASSERT_TRUE(Res);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), Value);
  };

  // 1.
  ASSERT_TRUE(First.registerModule("n", ConstFuncWasm));
  ASSERT_TRUE(Store.unregisterModule("n"));
  ASSERT_TRUE(Second.registerModule("n", OtherWasm));
  EXPECT_TRUE(First.unregisterModule("n"));
  ExpectResult("n", 8);

  // 2.
  ExpectNoRecord("n");
  ExpectResult("n", 8);
  EXPECT_TRUE(Second.unregisterModule("n"));
  EXPECT_EQ(Store.findModule("n"), nullptr);

  // 3.
  ASSERT_TRUE(First.registerModule("n", ConstFuncWasm));
  ASSERT_TRUE(Store.unregisterModule("n"));
  ASSERT_TRUE(First.registerModule("n", OtherWasm));
  ExpectResult("n", 8);
  EXPECT_TRUE(First.unregisterModule("n"));
  EXPECT_EQ(Store.findModule("n"), nullptr);
  // The VM still owns the first module.
  EXPECT_TRUE(First.unregisterModule("n"));
  ExpectNoRecord("n");

  // 4.
  {
    const Runtime::Instance::ModuleInstance Host("host");
    for (int I = 0; I < 3; ++I) {
      ASSERT_TRUE(First.registerModule("n", Host));
      ASSERT_TRUE(Store.unregisterModule("n"));
    }
    ASSERT_TRUE(First.registerModule("n", Host));
    EXPECT_TRUE(First.unregisterModule("n"));
    EXPECT_EQ(Store.findModule("n"), nullptr);
    ExpectNoRecord("n");
  }

  // 5.
  {
    const Runtime::Instance::ModuleInstance Host("host");
    ASSERT_TRUE(First.registerModule(Host));
    ASSERT_TRUE(First.registerModule("alias", Host));
    EXPECT_TRUE(First.unregisterModule("alias"));
    EXPECT_EQ(Store.findModule("alias"), nullptr);
    EXPECT_EQ(Store.findModule("host"), &Host);
    EXPECT_TRUE(First.unregisterModule("host"));
    EXPECT_EQ(Store.findModule("host"), nullptr);
  }
}

TEST(VMTest, RecordOutlivesEmbedderModule) {
  // Test the record of a module that the embedder deletes before it unregisters
  // the name. The VM does not read the module, which only a sanitizer proves.
  //
  //   1.  The unregister succeeds, and a second one fails.
  //   2.  The name can be registered again, before and after the unregister.
  VM::VM TestVM{Configure()};
  const auto &Store = TestVM.getStoreManager();
  const auto Register = [&TestVM] {
    auto *const Host = new Runtime::Instance::ModuleInstance("host");
    EXPECT_TRUE(TestVM.registerModule("n", *Host));
    return Host;
  };

  // 1.
  Register()->terminate();
  EXPECT_EQ(Store.findModule("n"), nullptr);
  EXPECT_TRUE(TestVM.unregisterModule("n"));
  const auto Res = TestVM.unregisterModule("n");
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::WrongVMWorkflow);

  // 2.
  Register()->terminate();
  auto *const Host = Register();
  EXPECT_EQ(Store.findModule("n"), Host);
  EXPECT_TRUE(TestVM.unregisterModule("n"));
  EXPECT_EQ(Store.findModule("n"), nullptr);
  Host->terminate();
  EXPECT_FALSE(TestVM.unregisterModule("n"));
}

TEST(VMTest, FailedRegistrationLeavesNoRecord) {
  // Test an unregister after a failed registration of the name.
  //
  //   1.  The start function trapped, and there is no earlier record.
  //   2.  The start function trapped. The unregister acts on the earlier
  //       record.
  //   3.  The name was a duplicate. The unregister acts on the first module.
  // (module
  //   (func $f unreachable)
  //   (start $f))
  const std::array<WasmEdge::Byte, 28> TrapWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
      0x01, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x08, 0x01,
      0x00, 0x0a, 0x05, 0x01, 0x03, 0x00, 0x00, 0x0b};
  VM::VM TestVM{Configure()};
  auto &Store = TestVM.getStoreManager();
  const auto ExpectNoRecord = [&TestVM] {
    const auto Res = TestVM.unregisterModule("n");
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::WrongVMWorkflow);
  };
  const auto ExpectTrap = [&] {
    const auto Res = TestVM.registerModule("n", TrapWasm);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::Unreachable);
  };

  // 1.
  ExpectTrap();
  ExpectNoRecord();

  // 2.
  ASSERT_TRUE(TestVM.registerModule("n", ConstFuncWasm));
  ASSERT_TRUE(Store.unregisterModule("n"));
  ExpectTrap();
  EXPECT_TRUE(TestVM.unregisterModule("n"));
  ExpectNoRecord();

  // 3.
  const Runtime::Instance::ModuleInstance Host("n");
  ASSERT_TRUE(TestVM.registerModule("n", ConstFuncWasm));
  const auto Module = TestVM.getLoader().parseModule(ConstFuncWasm);
  ASSERT_TRUE(Module);
  for (const auto &Res :
       {TestVM.registerModule("n", ConstFuncWasm),
        TestVM.registerModule("n", **Module), TestVM.registerModule(Host),
        TestVM.registerModule("n", Host)}) {
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::ModuleNameConflict);
  }
  EXPECT_NE(Store.findModule("n"), &Host);
  EXPECT_TRUE(TestVM.execute("n", "f"));
  EXPECT_TRUE(TestVM.unregisterModule("n"));
  EXPECT_EQ(Store.findModule("n"), nullptr);
  ExpectNoRecord();
}

TEST(VMTest, CleanupKeepsPeerRegistrations) {
  // Test a cleanup of a VM while another VM with the same store runs a call.
  //
  //   1.  The names of the VM are gone, and its new WASI module is registered.
  //   2.  The modules of the other VM stay, also under a name that the VM still
  //       has a record of, and a new call works.
  //   3.  The held call ends as usual.
  //   4.  The VM runs a WASI call and calls a newly registered module.
  // (module
  //   (import "wasi_snapshot_preview1" "sched_yield" (func (result i32)))
  //   (func (export "f") (result i32) (call 0)))
  const std::array<WasmEdge::Byte, 74> YieldWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01,
      0x60, 0x00, 0x01, 0x7f, 0x02, 0x26, 0x01, 0x16, 0x77, 0x61, 0x73,
      0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f,
      0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31, 0x0b, 0x73, 0x63,
      0x68, 0x65, 0x64, 0x5f, 0x79, 0x69, 0x65, 0x6c, 0x64, 0x00, 0x00,
      0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01, 0x66, 0x00, 0x01,
      0x0a, 0x06, 0x01, 0x04, 0x00, 0x10, 0x00, 0x0b};
  Configure Conf;
  Conf.addHostRegistration(HostRegistration::Wasi);
  Event Entered;
  Event Leave;
  std::atomic<uint32_t> Runs{0};
  Runtime::Instance::ModuleInstance Host("host");
  ASSERT_TRUE(Host.addHostFunc("run", std::make_unique<CallTest>([&] {
                                 if (++Runs == 1) {
                                   Entered.set();
                                   EXPECT_TRUE(Leave.wait());
                                 }
                               })));
  Runtime::Instance::ModuleInstance Own("own");
  Runtime::StoreManager Store;
  VM::VM TestVM(Conf, Store);
  VM::VM Peer(Configure(), Store);
  ASSERT_TRUE(TestVM.registerModule("mine", ConstFuncWasm));
  ASSERT_TRUE(TestVM.registerModule(Own));
  ASSERT_TRUE(Peer.registerModule(Host));
  ASSERT_TRUE(Peer.registerModule("peer", NamedWasm));
  const auto *const PeerMod = Store.findModule("peer");
  // The record of the VM is stale when the peer takes the name.
  ASSERT_TRUE(TestVM.registerModule("stale", ConstFuncWasm));
  ASSERT_TRUE(Store.unregisterModule("stale"));
  ASSERT_TRUE(Peer.registerModule("stale", ConstFuncWasm));
  const auto *const StaleMod = Store.findModule("stale");
  const auto Call = [&Peer] {
    const auto Res = Peer.execute("peer", "f");
    ASSERT_TRUE(Res);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 7U);
  };
  std::thread Thread(Call);
  EXPECT_TRUE(Entered.wait());
  TestVM.cleanup();

  // 1.
  EXPECT_EQ(Store.findModule("mine"), nullptr);
  EXPECT_EQ(Store.findModule("own"), nullptr);
  EXPECT_NE(TestVM.getImportModule(HostRegistration::Wasi), nullptr);
  EXPECT_EQ(Store.findModule("wasi_snapshot_preview1"),
            TestVM.getImportModule(HostRegistration::Wasi));

  // 2.
  EXPECT_EQ(Store.findModule("host"), &Host);
  EXPECT_EQ(Store.findModule("peer"), PeerMod);
  EXPECT_EQ(Store.findModule("stale"), StaleMod);
  Call();

  // 3.
  Leave.set();
  Thread.join();
  EXPECT_EQ(Runs, 2U);

  // 4.
  const auto Yield = TestVM.runWasmFile(YieldWasm, "f");
  ASSERT_TRUE(Yield);
  EXPECT_EQ((*Yield)[0].first.get<uint32_t>(), 0U);
  ASSERT_TRUE(TestVM.registerModule("mine", ConstFuncWasm));
  const auto Named = TestVM.execute("mine", "f");
  ASSERT_TRUE(Named);
  EXPECT_EQ((*Named)[0].first.get<uint32_t>(), 7U);
  EXPECT_TRUE(TestVM.unregisterModule("mine"));
  EXPECT_FALSE(TestVM.unregisterModule("own"));
}

TEST(VMTest, FailedModuleStaysCallable) {
  // Test a module whose instantiation fails after it wrote a function in the
  // table of another module. A call through the table works after the VM, the
  // store, and the AST of the failed module ended. Each case runs in the
  // interpreter and, in a build with LLVM, in JIT code.
  //
  //   1.  A later segment is out of bounds.
  //   2.  The start function traps.
  std::vector<RunMode> Modes{RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
  Modes.push_back(RunMode::JIT);
#endif
  for (const auto Mode : Modes) {
    SCOPED_TRACE(static_cast<uint32_t>(Mode));
    Configure Conf;
    Conf.getRuntimeConfigure().setRunMode(Mode);

    // 1. A later segment is out of bounds.
    Subprocess::runWithPendingModules([&Conf] {
      EscapeTest::testFailedModuleStaysCallable(
          Conf, EscapeTest::kTableWasm, EscapeTest::kBadSegmentWasm,
          ErrCode::Value::TableOutOfBounds);
    });

    // 2. The start function traps.
    Subprocess::runWithPendingModules([&Conf] {
      EscapeTest::testFailedModuleStaysCallable(Conf, EscapeTest::kTableWasm,
                                                EscapeTest::kBadStartWasm,
                                                ErrCode::Value::Unreachable);
    });
  }
}

TEST(VMTest, UnregisteredModuleStaysCallable) {
  // Test a struct field with a function of a module that the VM unregisters.
  // The module escaped, so a call through the struct still works.
  Subprocess::runWithPendingModules([] {
    VM::VM TestVM{Configure()};
    ASSERT_TRUE(TestVM.registerModule("keeper", StructCallWasm));
    ASSERT_TRUE(TestVM.registerModule("old", StructCallWasm));
    const auto Struct = TestVM.execute("old", "make");
    ASSERT_TRUE(Struct);
    ASSERT_TRUE(TestVM.execute("keeper", "keep",
                               std::array<ValVariant, 1>{(*Struct)[0].first},
                               std::array<ValType, 1>{(*Struct)[0].second}));
    ASSERT_TRUE(TestVM.unregisterModule("old"));
    const auto Res = TestVM.execute("keeper", "call");
    ASSERT_TRUE(Res);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 1U);
  });
}

TEST(VMTest, StructOutlivesModule) {
  // Test a struct that a module makes in its start function and stores in a
  // global of another module. The struct outlives the delete of its module,
  // and a cycle after the global drops it frees it.
  // (module
  //   (type $S (struct (field i32)))
  //   (global (export "g") (mut anyref) (ref.null any))
  //   (func (export "get") (result i32)
  //     (struct.get $S 0 (ref.cast (ref $S) (global.get 0))))
  //   (func (export "clear") (global.set 0 (ref.null any))))
  const std::array<Byte, 78> HolderWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0c, 0x03, 0x5f,
      0x01, 0x7f, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x60, 0x00, 0x00, 0x03, 0x03,
      0x02, 0x01, 0x02, 0x06, 0x06, 0x01, 0x6e, 0x01, 0xd0, 0x6e, 0x0b, 0x07,
      0x13, 0x03, 0x01, 0x67, 0x03, 0x00, 0x03, 0x67, 0x65, 0x74, 0x00, 0x00,
      0x05, 0x63, 0x6c, 0x65, 0x61, 0x72, 0x00, 0x01, 0x0a, 0x14, 0x02, 0x0b,
      0x00, 0x23, 0x00, 0xfb, 0x16, 0x00, 0xfb, 0x02, 0x00, 0x00, 0x0b, 0x06,
      0x00, 0xd0, 0x6e, 0x24, 0x00, 0x0b};
  // (module
  //   (type $S (struct (field i32)))
  //   (import "B" "g" (global (mut anyref)))
  //   (start $s)
  //   (func $s (global.set 0 (struct.new $S (i32.const 42)))))
  const std::array<Byte, 48> MakerWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x5f,
      0x01, 0x7f, 0x00, 0x60, 0x00, 0x00, 0x02, 0x08, 0x01, 0x01, 0x42, 0x01,
      0x67, 0x03, 0x6e, 0x01, 0x03, 0x02, 0x01, 0x01, 0x08, 0x01, 0x00, 0x0a,
      0x0b, 0x01, 0x09, 0x00, 0x41, 0x2a, 0xfb, 0x00, 0x00, 0x24, 0x00, 0x0b};
  VM::VM Machine(Configure{});
  ASSERT_TRUE(Machine.registerModule("B", HolderWasm));
  ASSERT_TRUE(Machine.registerModule("A", MakerWasm));
  const auto *Holder = Machine.getStoreManager().findModule("B");
  ASSERT_NE(Holder, nullptr);
  const auto *Global = Holder->findGlobalExports("g");
  ASSERT_NE(Global, nullptr);
  const uint64_t Offset = Global->getValue().get<RefVariant>().getOffset();
  ASSERT_NE(Offset, 0U);
  ASSERT_TRUE(Machine.unregisterModule("A"));

  auto &Heap = *Runtime::RefHeap::getGlobal();
  auto &Ctrl = *Heap.getController();
  EXPECT_TRUE(Ctrl.collect());
  EXPECT_TRUE(Ctrl.collect());
  EXPECT_TRUE(Heap.isLiveObject(Offset));
  const auto Got = Machine.execute("B", "get");
  ASSERT_TRUE(Got);
  EXPECT_EQ((*Got)[0].first.get<uint32_t>(), 42U);

  ASSERT_TRUE(Machine.execute("B", "clear"));
  EXPECT_TRUE(Ctrl.collect());
  EXPECT_TRUE(Ctrl.collect());
  EXPECT_FALSE(Heap.isLiveObject(Offset));
}

TEST(VMTest, SnapshotRacesTableGrow) {
  // Test snapshots while another VM grows a table of the snapshots and writes
  // its entries. Each snapshot file has one size of the table, and each entry
  // is null or a function that the snapshot cannot name. Best-effort race: no
  // seam holds the grow in a snapshot, and a snapshot that outgrows its
  // reservations fails with no file, so only some snapshots need a file.
  // (module
  //   (import "env" "table" (table $t 1 100000 funcref))
  //   (elem declare func $f)
  //   (func $f)
  //   (func (export "grow") (param $n i32)
  //     (loop $l
  //       (drop (table.grow $t (ref.func $f) (i32.const 1)))
  //       (table.set $t (i32.const 0) (ref.null func))
  //       (table.set $t (i32.const 0) (ref.func $f))
  //       (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))))
  const std::array<WasmEdge::Byte, 101> GrowWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x60,
      0x00, 0x00, 0x60, 0x01, 0x7f, 0x00, 0x02, 0x12, 0x01, 0x03, 0x65, 0x6e,
      0x76, 0x05, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x01, 0x70, 0x01, 0x01, 0xa0,
      0x8d, 0x06, 0x03, 0x03, 0x02, 0x00, 0x01, 0x07, 0x08, 0x01, 0x04, 0x67,
      0x72, 0x6f, 0x77, 0x00, 0x01, 0x09, 0x05, 0x01, 0x03, 0x00, 0x01, 0x00,
      0x0a, 0x27, 0x02, 0x02, 0x00, 0x0b, 0x22, 0x00, 0x03, 0x40, 0xd2, 0x00,
      0x41, 0x01, 0xfc, 0x0f, 0x00, 0x1a, 0x41, 0x00, 0xd0, 0x70, 0x26, 0x00,
      0x41, 0x00, 0xd2, 0x00, 0x26, 0x00, 0x20, 0x00, 0x41, 0x01, 0x6b, 0x22,
      0x00, 0x0d, 0x00, 0x0b, 0x0b};
  Subprocess::runWithPendingModules([&] {
    const std::unique_ptr<Runtime::Instance::ModuleInstance,
                          void (*)(Runtime::Instance::ModuleInstance *)>
        HostOwner(
            new Runtime::Instance::ModuleInstance("env"),
            [](Runtime::Instance::ModuleInstance *Mod) { Mod->terminate(); });
    auto &Host = *HostOwner;
    ASSERT_TRUE(Host.addHostTable(
        "table", std::make_unique<Runtime::Instance::TableInstance>(
                     AST::TableType(TypeCode::FuncRef, 1, 100000))));
    auto &Table = *Host.getTableInstances()[0];
    VM::VM Snapped{Configure{}}, Grower{Configure{}};
    for (auto *Machine : {&Snapped, &Grower}) {
      ASSERT_TRUE(Machine->registerModule(Host));
      ASSERT_TRUE(Machine->loadWasm(GrowWasm));
      ASSERT_TRUE(Machine->validate());
      ASSERT_TRUE(Machine->instantiate());
    }
    const auto Dir = std::filesystem::temp_directory_path() /
                     "wasmedge-vmtest-snapshot-race";
    std::error_code Error;
    std::filesystem::remove_all(Dir, Error);
    ASSERT_TRUE(std::filesystem::create_directories(Dir, Error));
    auto Grow = std::async(std::launch::async, [&] {
      const std::array<ValVariant, 1> Args{uint32_t(2000)};
      const std::array<ValType, 1> Types{ValType(TypeCode::I32)};
      return Grower.execute("grow", Args, Types).has_value();
    });
    int Written = 0, Missed = 0;
    for (int I = 0;
         I < 50 && (I < 5 || Grow.wait_for(std::chrono::seconds(0)) !=
                                 std::future_status::ready);
         ++I) {
      const auto Path = Dir / ("snapshot-" + std::to_string(I) + ".core");
      if (const auto Res = Snapped.snapshot(Path); !Res) {
        EXPECT_EQ(Res.error(), ErrCode::Value::CoredumpAllocationFailed);
        EXPECT_FALSE(std::filesystem::exists(Path));
        ++Missed;
        continue;
      }
      ++Written;
      const auto Dump = Loader::Loader(Configure{}).parseModule(Path);
      ASSERT_TRUE(Dump);
      const auto &Tables = (*Dump)->getTableSection().getContent();
      ASSERT_EQ(Tables.size(), 1U);
      const uint64_t Size = Tables[0].getTableType().getLimit().getMin();
      EXPECT_GE(Size, 1U);
      EXPECT_LE(Size, 2001U);
      for (const auto &Section : (*Dump)->getCustomSections()) {
        if (Section.getName() != "wasmedge.tables") {
          continue;
        }
        // The entries are the last bytes: a null is 0, and a missing one is 2.
        const auto &Content = Section.getContent();
        ASSERT_GE(Content.size(), Size);
        EXPECT_TRUE(std::all_of(Content.end() - static_cast<ptrdiff_t>(Size),
                                Content.end(),
                                [](Byte B) { return B == 0 || B == 2; }));
      }
    }
    EXPECT_TRUE(Grow.get());
    EXPECT_EQ(Table.getSize(), 2001U);
    EXPECT_GT(Written, 0);
    std::cout << "[          ] " << Missed << " of " << Written + Missed
              << " snapshots wrote no file\n";
    std::filesystem::remove_all(Dir, Error);
  });
}
} // namespace

GTEST_API_ int main(int argc, char **argv) {
  WasmEdge::Log::setErrorLoggingLevel();
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
