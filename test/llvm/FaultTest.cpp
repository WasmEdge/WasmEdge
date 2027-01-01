// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/llvm/FaultTest.cpp - Faults of compiled code --------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the tests of the fault handlers and of the per-thread
/// dispatch record of compiled code.
///
//===----------------------------------------------------------------------===//

#include "system/fault.h"
#include "common/defines.h"
#include "common/filesystem.h"
#include "executor/executor.h"
#include "gc/controller.h"
#include "loader/loader.h"
#include "runtime/instance/module.h"
#include "runtime/instance/tag.h"
#include "system/dispatch.h"
#include "system/stacktrace.h"
#include "validator/validator.h"
#include "llvm/codegen.h"
#include "llvm/compiler.h"
#include "llvm/jit.h"

#include "../common/logcapture.h"
#include "../common/subprocess.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if WASMEDGE_OS_WINDOWS
#include "system/winapi.h"

#include <process.h>

extern "C" {
WASMEDGE_WINAPI_SYMBOL_IMPORT
WasmEdge::winapi::HANDLE_ WASMEDGE_WINAPI_WINAPI_CC
CreateThread(void *lpThreadAttributes, size_t dwStackSize,
             unsigned long(WASMEDGE_WINAPI_WINAPI_CC *lpStartAddress)(void *),
             void *lpParameter, unsigned long dwCreationFlags,
             unsigned long *lpThreadId);
}
#else
#include <csignal>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>
#if WASMEDGE_OS_LINUX
#include <ucontext.h>
#endif
#endif

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define FAULT_TEST_SANITIZER
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define FAULT_TEST_SANITIZER
#endif
#endif

#if !WASMEDGE_OS_WINDOWS
// The functions of sigactionwrap.cpp.
namespace WasmEdge::SigactionWrap {
bool isActive() noexcept;
void failNextInstall(int Signal) noexcept;
void interposeNextInstall(int Signal, const struct sigaction &Other) noexcept;
void *getInstalled(int Signal, size_t Index) noexcept;
size_t getInstalledCount(int Signal) noexcept;
void startCounting() noexcept;
uint32_t getHandlerAllocations() noexcept;
} // namespace WasmEdge::SigactionWrap
#endif

namespace {

using namespace WasmEdge;
using namespace std::literals;

// (module
//   (import "host" "touch" (func $touch (param i64)))
//   (import "host" "call" (func $call))
//   (memory (export "mem") 1)
//   (func $oob (export "oob") (result i32)
//     (i32.load (i32.const 0x7ffffff0)))
//   (func $recurse (export "recurse") (param i32) (result i32)
//     (i32.add (call $recurse (i32.add (local.get 0) (i32.const 1)))
//              (i32.const 1)))
//   (func (export "helper")
//     (memory.fill (i32.const 65530) (i32.const 0) (i32.const 100)))
//   (func (export "touch") (param i64)
//     (call $touch (local.get 0)))
//   (func (export "call")
//     (call $call))
//   (func (export "spin")
//     (call $call)
//     (loop $l (br $l)))
//   (func (export "base") (result i32)
//     (i32.const 7))
//   (func (export "hold") (param externref) (result externref)
//     (call $call)
//     (drop (call $oob))
//     (local.get 0))
//   (func (export "deep") (param externref) (result externref)
//     (drop (call $oob))
//     (local.get 0)))
const std::array<Byte, 242> FaultWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x16, 0x05, 0x60,
    0x01, 0x7e, 0x00, 0x60, 0x00, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x60, 0x01,
    0x7f, 0x01, 0x7f, 0x60, 0x01, 0x6f, 0x01, 0x6f, 0x02, 0x1a, 0x02, 0x04,
    0x68, 0x6f, 0x73, 0x74, 0x05, 0x74, 0x6f, 0x75, 0x63, 0x68, 0x00, 0x00,
    0x04, 0x68, 0x6f, 0x73, 0x74, 0x04, 0x63, 0x61, 0x6c, 0x6c, 0x00, 0x01,
    0x03, 0x0a, 0x09, 0x02, 0x03, 0x01, 0x00, 0x01, 0x01, 0x02, 0x04, 0x04,
    0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0x4b, 0x0a, 0x03, 0x6d, 0x65, 0x6d,
    0x02, 0x00, 0x03, 0x6f, 0x6f, 0x62, 0x00, 0x02, 0x07, 0x72, 0x65, 0x63,
    0x75, 0x72, 0x73, 0x65, 0x00, 0x03, 0x06, 0x68, 0x65, 0x6c, 0x70, 0x65,
    0x72, 0x00, 0x04, 0x05, 0x74, 0x6f, 0x75, 0x63, 0x68, 0x00, 0x05, 0x04,
    0x63, 0x61, 0x6c, 0x6c, 0x00, 0x06, 0x04, 0x73, 0x70, 0x69, 0x6e, 0x00,
    0x07, 0x04, 0x62, 0x61, 0x73, 0x65, 0x00, 0x08, 0x04, 0x68, 0x6f, 0x6c,
    0x64, 0x00, 0x09, 0x04, 0x64, 0x65, 0x65, 0x70, 0x00, 0x0a, 0x0a, 0x56,
    0x09, 0x0b, 0x00, 0x41, 0xf0, 0xff, 0xff, 0xff, 0x07, 0x28, 0x02, 0x00,
    0x0b, 0x0c, 0x00, 0x20, 0x00, 0x41, 0x01, 0x6a, 0x10, 0x03, 0x41, 0x01,
    0x6a, 0x0b, 0x0e, 0x00, 0x41, 0xfa, 0xff, 0x03, 0x41, 0x00, 0x41, 0xe4,
    0x00, 0xfc, 0x0b, 0x00, 0x0b, 0x06, 0x00, 0x20, 0x00, 0x10, 0x00, 0x0b,
    0x04, 0x00, 0x10, 0x01, 0x0b, 0x09, 0x00, 0x10, 0x01, 0x03, 0x40, 0x0c,
    0x00, 0x0b, 0x0b, 0x04, 0x00, 0x41, 0x07, 0x0b, 0x09, 0x00, 0x10, 0x01,
    0x10, 0x02, 0x1a, 0x20, 0x00, 0x0b, 0x07, 0x00, 0x10, 0x02, 0x1a, 0x20,
    0x00, 0x0b};

// The module of a universal file, which needs no imports.
// (module
//   (memory 1)
//   (func $oob (export "oob") (result i32)
//     (i32.load (i32.const 0x7ffffff0)))
//   (func (export "trap")
//     (unreachable))
//   (func (export "base") (result i32)
//     (i32.const 7))
//   (func (export "deep") (local externref)
//     (drop (call $oob))))
const std::array<Byte, 92> SmallWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x60,
    0x00, 0x01, 0x7f, 0x60, 0x00, 0x00, 0x03, 0x05, 0x04, 0x00, 0x01, 0x00,
    0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0x1c, 0x04, 0x03, 0x6f, 0x6f,
    0x62, 0x00, 0x00, 0x04, 0x74, 0x72, 0x61, 0x70, 0x00, 0x01, 0x04, 0x62,
    0x61, 0x73, 0x65, 0x00, 0x02, 0x04, 0x64, 0x65, 0x65, 0x70, 0x00, 0x03,
    0x0a, 0x1e, 0x04, 0x0b, 0x00, 0x41, 0xf0, 0xff, 0xff, 0xff, 0x07, 0x28,
    0x02, 0x00, 0x0b, 0x03, 0x00, 0x00, 0x0b, 0x04, 0x00, 0x41, 0x07, 0x0b,
    0x07, 0x01, 0x01, 0x6f, 0x10, 0x00, 0x1a, 0x0b};

constexpr ErrCode::Value kOutOfBounds = ErrCode::Value::MemoryOutOfBounds;
constexpr ErrCode::Value kExhausted = ErrCode::Value::CallStackExhausted;
constexpr ErrCode::Value kInitFailed = ErrCode::Value::RuntimeInitFailed;
constexpr ErrCode::Value kSuccess = ErrCode::Value::Success;

// The argument of "hold" and "deep".
std::vector<ValVariant> nullRef() { return {ValVariant(RefVariant())}; }

// The trace of the last fault on the thread.
DiagnosticBuffer lastTrace() { return getDispatch()->Diagnostics; }

// The recorded stack trace of the last error on the thread.
std::vector<StackTraceEntry> lastRecorded() {
  const auto Trace = Executor::Executor::getRecordedStackTrace();
  return {Trace.begin(), Trace.end()};
}

// Use about `Bytes` of the stack.
#if !defined(_MSC_VER) || defined(__clang__)
[[gnu::noinline]]
#endif
uint32_t useStack(uint32_t Bytes) {
  volatile uint8_t Frame[1024];
  Frame[0] = static_cast<uint8_t>(Bytes);
  if (Bytes <= sizeof(Frame)) {
    return Frame[0];
  }
  return useStack(Bytes - static_cast<uint32_t>(sizeof(Frame))) + Frame[0];
}

// Host function `(param i64)` that calls a function of the test.
class TouchFunc : public Runtime::HostFunction<TouchFunc> {
public:
  explicit TouchFunc(std::function<void(uint64_t)> &F) noexcept : Func(F) {}
  Expect<void> body(const Runtime::CallingFrame &, uint64_t Address) {
    if (Func) {
      Func(Address);
    }
    return {};
  }

private:
  std::function<void(uint64_t)> &Func;
};

// Host function that calls a function of the test.
class CallFunc : public Runtime::HostFunction<CallFunc> {
public:
  explicit CallFunc(std::function<void()> &F) noexcept : Func(F) {}
  Expect<void> body(const Runtime::CallingFrame &) {
    if (Func) {
      Func();
    }
    return {};
  }

private:
  std::function<void()> &Func;
};

Configure makeConfigure(uint64_t MaxStack, RunMode Mode) {
  Configure Conf;
  Conf.getRuntimeConfigure().setMaxStackSize(MaxStack);
  Conf.getRuntimeConfigure().setRunMode(Mode);
  Conf.getCompilerConfigure().setInterruptible(true);
  return Conf;
}

// Parse and validate `Bytes`, and compile them with the JIT unless `Mode` is
// the interpreter. A file is loaded from `Path` instead, if it is not empty.
std::shared_ptr<AST::Module> loadModule(const Configure &Conf,
                                        Span<const Byte> Bytes,
                                        const std::filesystem::path &Path) {
  Loader::Loader Load(Conf, &Executor::Executor::Intrinsics);
  auto Parsed = Path.empty() ? Load.parseModule(Bytes) : Load.parseModule(Path);
  if (!Parsed) {
    return nullptr;
  }
  std::shared_ptr<AST::Module> Mod{std::move(*Parsed)};
  if (!Validator::Validator(Conf).validate(*Mod)) {
    return nullptr;
  }
  if (!Path.empty() ||
      Conf.getRuntimeConfigure().getRunMode() == RunMode::Interpreter) {
    return Mod;
  }
  auto Data = LLVM::Compiler(Conf).compile(*Mod, LLVM::Compiler::Consumer::JIT);
  if (!Data) {
    return nullptr;
  }
  auto Exec = LLVM::JIT(Conf).load(std::move(*Data));
  if (!Exec || !Load.loadExecutable(*Mod, std::move(*Exec))) {
    return nullptr;
  }
  return Mod;
}

int getProcessId() {
#if WASMEDGE_OS_WINDOWS
  return ::_getpid();
#else
  return ::getpid();
#endif
}

// A universal file of `Bytes` in the temporary directory.
class UniversalFile {
public:
  explicit UniversalFile(Span<const Byte> Bytes)
      : Path(std::filesystem::temp_directory_path() /
             u8path("FaultTest-" + std::to_string(getProcessId()) + "-" +
                    std::to_string(Count++) + ".wasm")) {
    Configure Conf = makeConfigure(0, RunMode::AOT);
    Conf.getCompilerConfigure().setOutputFormat(
        CompilerConfigure::OutputFormat::Wasm);
    auto Mod = Loader::Loader(Conf).parseModule(Bytes);
    if (Mod && Validator::Validator(Conf).validate(**Mod)) {
      if (auto Data = LLVM::Compiler(Conf).compile(
              **Mod, LLVM::Compiler::Consumer::CodeGen)) {
        IsValid = LLVM::CodeGen(Conf)
                      .codegen(Bytes, std::move(*Data), Path)
                      .has_value();
      }
    }
  }
  ~UniversalFile() {
    std::error_code Error;
    std::filesystem::remove(Path, Error);
  }
  UniversalFile(const UniversalFile &) = delete;
  UniversalFile &operator=(const UniversalFile &) = delete;

  explicit operator bool() const noexcept { return IsValid; }
  const std::filesystem::path &get() const noexcept { return Path; }

  // Make the code of the file fail its admission: its AOT section names
  // version 0, so the module runs in the interpreter.
  void refuseCode() {
    std::ifstream In(Path, std::ios::binary);
    std::vector<char> Data{std::istreambuf_iterator<char>(In),
                           std::istreambuf_iterator<char>()};
    In.close();
    const std::string_view Name = "\x08wasmedge";
    const std::string_view View(Data.data(), Data.size());
    const auto Pos = View.find(Name);
    ASSERT_NE(Pos, std::string_view::npos);
    // The version follows the name. Keep its length.
    for (size_t I = Pos + Name.size(); I < Data.size(); ++I) {
      const bool IsLast = (Data[I] & 0x80) == 0;
      Data[I] = IsLast ? 0 : static_cast<char>(0x80);
      if (IsLast) {
        break;
      }
    }
    std::ofstream Out(Path, std::ios::binary | std::ios::trunc);
    Out.write(Data.data(), static_cast<std::streamsize>(Data.size()));
  }

private:
  static inline uint32_t Count = 0;
  std::filesystem::path Path;
  bool IsValid = false;
};

// An executor with an instance of `FaultWasm`, or of a file.
class Runner {
public:
  explicit Runner(uint64_t MaxStack = 0, RunMode Mode = RunMode::JIT,
                  const std::filesystem::path &Path = {})
      : Conf(makeConfigure(MaxStack, Mode)), Ex(Conf) {
    Host.addHostFunc("touch", std::make_unique<TouchFunc>(Touch));
    Host.addHostFunc("call", std::make_unique<CallFunc>(Call));
    Mod = Path.empty() ? loadModule(Conf, FaultWasm, Path)
                       : loadModule(Conf, SmallWasm, Path);
    if (Mod && Ex.registerModule(Store, Host)) {
      if (auto Res = Ex.instantiateModule(Store, *Mod)) {
        Inst = std::move(*Res);
        Mem = Inst->findMemoryExports("mem");
      }
    }
  }

  bool isValid() const noexcept { return Inst != nullptr; }

  // The error of a call of the export `Name`, or success. Sets `Result` to an
  // i32 result.
  ErrCode::Value run(std::string_view Name, std::vector<ValVariant> Args = {}) {
    const auto *Func = Inst->findFuncExports(Name);
    std::vector<ValType> Types;
    for (const auto &Type : Func->getFuncType().getParamTypes()) {
      Types.push_back(Type);
    }
    auto Res = Ex.invoke(Func, Args, Types);
    if (!Res) {
      return Res.error().getEnum();
    }
    if (!Res->empty()) {
      Result = (*Res)[0].first.get<uint32_t>();
    }
    return kSuccess;
  }

  bool isCompiled(std::string_view Name) const {
    return Inst->findFuncExports(Name)->isCompiledFunction();
  }

  uintptr_t getMemory() const {
    return reinterpret_cast<uintptr_t>(Mem->getDataPtr());
  }

  const Runtime::Instance::ModuleInstance *getInstance() const noexcept {
    return Inst.get();
  }
  Runtime::Instance::ModuleInstance &getHost() noexcept { return Host; }

  std::function<void(uint64_t)> Touch;
  std::function<void()> Call;
  uint32_t Result = 0;
  Configure Conf;
  Executor::Executor Ex;

private:
  Runtime::StoreManager Store;
  Runtime::Instance::ModuleInstance Host{"host"};
  std::shared_ptr<AST::Module> Mod;
  std::unique_ptr<Runtime::Instance::ModuleInstance> Inst;
  Runtime::Instance::MemoryInstance *Mem = nullptr;
};

#if !WASMEDGE_OS_WINDOWS

// Read a byte at `Address`.
[[gnu::noinline]] void readByte(uintptr_t Address) {
  const volatile uint8_t Value = *reinterpret_cast<volatile uint8_t *>(Address);
  static_cast<void>(Value);
}

// Call the export `Name` of `R`. Each call from one frame has the same stack
// pointer at the compiled entry.
[[gnu::noinline]] ErrCode::Value callAt(Runner &R, std::string_view Name,
                                        std::vector<ValVariant> Args = {}) {
  return R.run(Name, std::move(Args));
}

const size_t PageSize = static_cast<size_t>(::sysconf(_SC_PAGESIZE));

// The signal of an access to a page that the protection forbids.
#if WASMEDGE_OS_MACOS
constexpr int kPageSignal = SIGBUS;
#else
constexpr int kPageSignal = SIGSEGV;
#endif

// A page that faults at its first read, until the action of the test opens it.
uintptr_t makeClosedPage() {
  void *Page =
      ::mmap(nullptr, PageSize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  EXPECT_NE(Page, MAP_FAILED);
  return reinterpret_cast<uintptr_t>(Page);
}

std::atomic<uint32_t> TestFaults{0};
std::atomic<uintptr_t> TestAddress{0};

// The action of the test before the runtime: count the fault, and make its
// page readable, so that the access repeats and succeeds.
void openPage(int, siginfo_t *Info, void *) {
  TestFaults.fetch_add(1);
  const auto Address = reinterpret_cast<uintptr_t>(Info->si_addr);
  TestAddress = Address;
  ::mprotect(reinterpret_cast<void *>(Address & ~(PageSize - 1)), PageSize,
             PROT_READ);
}

// Install `F` for `Signal`. The tests install it after LLVM compiles code,
// because LLVM can install its own handler then, which puts back the actions
// before it at its first signal.
void setAction(int Signal, void (*F)(int, siginfo_t *, void *)) {
  struct sigaction Action{};
  Action.sa_sigaction = F;
  Action.sa_flags = SA_SIGINFO;
  sigemptyset(&Action.sa_mask);
  ASSERT_EQ(sigaction(Signal, &Action, nullptr), 0);
}

// Run `Body` in a new process, and expect it to end with `Code` before
// `Timeout`.
void expectChild(const std::function<void()> &Body, int Code = 0,
                 std::chrono::seconds Timeout = 120s) {
  const auto Res = Subprocess::runChild(
      [&Body] {
        Body();
        return 0;
      },
      Timeout);
  // In a child, the earlier calls run nothing.
  if (std::getenv(Subprocess::Detail::kChildVar) == nullptr) {
    EXPECT_FALSE(Res.TimedOut);
    EXPECT_EQ(Res.ExitCode, Code) << Res.Output;
  }
}

// Whether a test binary can wrap `sigaction` for the runtime.
bool canWrapSigaction() {
  struct sigaction Old{};
  sigaction(SIGURG, nullptr, &Old);
  return SigactionWrap::isActive();
}

// The signal mask of the calling thread.
sigset_t getMask() {
  sigset_t Mask;
  sigemptyset(&Mask);
  pthread_sigmask(SIG_BLOCK, nullptr, &Mask);
  return Mask;
}

// Whether `L` and `R` block the same signals.
bool isSameMask(const sigset_t &L, const sigset_t &R) {
  for (int Signal = 1; Signal < NSIG; ++Signal) {
    if (sigismember(&L, Signal) != sigismember(&R, Signal)) {
      return false;
    }
  }
  return true;
}

// The body of `runFaultSequence` on its thread. The stack limit of the
// entries is in the inaccessible page at `Guard`, so the exhaustion is a
// fault and not a trap of the limit check.
void faultSequence(const std::function<void()> &Check, uintptr_t Guard) {
  constexpr uint64_t kProbeBudget = 128 << 10;
  Runner Probe(kProbeBudget);
  ASSERT_TRUE(Probe.isValid());
  uintptr_t Limit = 0;
  Probe.Call = [&Limit] { Limit = getDispatch()->StackLimit; };
  ASSERT_EQ(callAt(Probe, "call"), kSuccess);
  const uintptr_t SP = Limit + kProbeBudget;
  Runner R(SP - (Guard + PageSize - 1024));
  ASSERT_TRUE(R.isValid());
  sigset_t Extra;
  sigemptyset(&Extra);
  sigaddset(&Extra, SIGUSR2);
  ASSERT_EQ(pthread_sigmask(SIG_BLOCK, &Extra, nullptr), 0);
  const sigset_t Before = getMask();

  // 1.
  EXPECT_EQ(callAt(R, "oob"), kOutOfBounds);
  EXPECT_TRUE(isSameMask(getMask(), Before));
  Check();
  // 2.
  EXPECT_EQ(callAt(R, "recurse", {ValVariant(uint32_t(0))}), kExhausted);
  EXPECT_TRUE(lastTrace().PCOnly);
  EXPECT_TRUE(isSameMask(getMask(), Before));
  Check();
  // 3.
  EXPECT_EQ(callAt(R, "oob"), kOutOfBounds);
  EXPECT_TRUE(isSameMask(getMask(), Before));
  Check();
}

// On a new thread, run three faults of compiled code: (1) a trap, (2) a stack
// exhaustion at an inaccessible page of the thread stack, (3) a trap. The
// thread blocks SIGUSR2 first. After each fault, expect the mask before the
// entries, and call `Check`.
void runFaultSequence(const std::function<void()> &Check) {
  constexpr size_t kSize = 2 << 20;
  constexpr size_t kGuardOffset = 256 << 10;
  auto *const Base =
      static_cast<char *>(::mmap(nullptr, kSize, PROT_READ | PROT_WRITE,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  ASSERT_NE(Base, MAP_FAILED);
  ASSERT_EQ(::mprotect(Base + kGuardOffset, PageSize, PROT_NONE), 0);
  struct Data {
    const std::function<void()> &Check;
    uintptr_t Guard;
  } Arg{Check, reinterpret_cast<uintptr_t>(Base + kGuardOffset)};
  pthread_attr_t Attr;
  ASSERT_EQ(pthread_attr_init(&Attr), 0);
  ASSERT_EQ(pthread_attr_setstack(&Attr, Base, kSize), 0);
  pthread_t Thread;
  ASSERT_EQ(pthread_create(
                &Thread, &Attr,
                [](void *P) -> void * {
                  const auto &D = *static_cast<Data *>(P);
                  faultSequence(D.Check, D.Guard);
                  return nullptr;
                },
                &Arg),
            0);
  pthread_join(Thread, nullptr);
  pthread_attr_destroy(&Attr);
  ::munmap(Base, kSize);
}

#endif

#if WASMEDGE_OS_LINUX && !defined(FAULT_TEST_SANITIZER)
#define FAULT_TEST_STACKS 1

// A stack of `kSize` bytes with an inaccessible guard of `kGuard` bytes below.
class GuardedStack {
public:
  static constexpr size_t kGuard = 64 << 10;
  static constexpr size_t kSize = 1 << 20;

  GuardedStack() {
    Base = ::mmap(nullptr, kGuard + kSize, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    EXPECT_NE(Base, MAP_FAILED);
    ::mprotect(Base, kGuard, PROT_NONE);
  }
  ~GuardedStack() { ::munmap(Base, kGuard + kSize); }
  GuardedStack(const GuardedStack &) = delete;
  GuardedStack &operator=(const GuardedStack &) = delete;

  // Lowest address of the stack, just above the guard.
  uintptr_t getLow() const noexcept {
    return reinterpret_cast<uintptr_t>(Base) + kGuard;
  }

  // Run `F` on this stack.
  void run(const std::function<void()> &F) {
    Func = &F;
    getcontext(&Callee);
    Callee.uc_stack.ss_sp = static_cast<char *>(Base) + kGuard;
    Callee.uc_stack.ss_size = kSize;
    Callee.uc_link = &Caller;
    Current = this;
    makecontext(&Callee, &entry, 0);
    swapcontext(&Caller, &Callee);
  }

private:
  static void entry() { (*Current->Func)(); }

  static inline thread_local GuardedStack *Current = nullptr;
  void *Base = nullptr;
  const std::function<void()> *Func = nullptr;
  ucontext_t Caller{}, Callee{};
};

// Run the export `Name` on `Stack`, with the stack limit of the compiled entry
// at `LimitOf` of its stack pointer.
ErrCode::Value runWithLimit(GuardedStack &Stack, std::string_view Name,
                            const std::function<uintptr_t(uintptr_t)> &LimitOf,
                            std::vector<ValVariant> Args = {}) {
  constexpr uint64_t kProbeBudget = 128 << 10;
  ErrCode::Value Code = kSuccess;
  Stack.run([&] {
    // The limit of a compiled entry off the thread stack is its stack pointer
    // minus the budget. A probe from the same frame finds the stack pointer.
    Runner Probe(kProbeBudget);
    uintptr_t Limit = 0;
    Probe.Call = [&Limit] { Limit = getDispatch()->StackLimit; };
    EXPECT_EQ(callAt(Probe, "call"), kSuccess);
    const uintptr_t SP = Limit + kProbeBudget;
    Runner R(SP - LimitOf(SP));
    Code = callAt(R, Name, std::move(Args));
  });
  return Code;
}

// Recurse on `Stack` until the frames reach its guard, which is above the
// stack limit of the entry.
ErrCode::Value overflow(GuardedStack &Stack) {
  const auto Low = Stack.getLow();
  return runWithLimit(Stack, "recurse", [Low](uintptr_t) { return Low - 4096; },
                      {ValVariant(uint32_t(0))});
}

#endif

#if defined(WASMEDGE_TEST_FAULT_COPY)
#define FAULT_TEST_COPY 1

// The library faultcopy.cpp, which has its own copy of the runtime.
class LibraryCopy {
public:
  LibraryCopy() : Handle(::dlopen(WASMEDGE_TEST_FAULT_COPY, RTLD_NOW)) {
    if (Handle != nullptr) {
      Run = reinterpret_cast<RunFn>(::dlsym(Handle, "runFaultCopy"));
    }
  }

  explicit operator bool() const noexcept { return Run != nullptr; }

  // The error of a call of the export `Name` of the universal file `Path`, or
  // success.
  ErrCode::Value run(const std::filesystem::path &Path, const char *Name) {
    return static_cast<ErrCode::Value>(Run(Path.string().c_str(), Name));
  }

  // The number of the shadow records of the last fault in the copy.
  uint32_t getRecords() const noexcept {
    const auto Get = reinterpret_cast<uint32_t (*)() noexcept>(
        ::dlsym(Handle, "getRecords"));
    return Get != nullptr ? Get() : UINT32_MAX;
  }

private:
  using RunFn = uint32_t (*)(const char *, const char *) noexcept;
  // The library stays loaded, because its runtime installed handlers.
  void *Handle;
  RunFn Run = nullptr;
};

#endif

TEST(FaultTest, FaultCodesPerCause) {
  // Test the code of each kind of fault in compiled code.
  //
  //   1.  An access out of the bounds of the memory: MemoryOutOfBounds.
  //   2.  A recursion that reaches the stack limit: CallStackExhausted.
  //   3.  An access out of bounds in a runtime helper: MemoryOutOfBounds.
  //   4.  After them, compiled code runs on the thread again.
  Runner R;
  ASSERT_TRUE(R.isValid());
  ASSERT_TRUE(R.isCompiled("oob"));

  // 1.
  EXPECT_EQ(R.run("oob"), kOutOfBounds);
  // 2.
  EXPECT_EQ(R.run("recurse", {ValVariant(uint32_t(0))}), kExhausted);
  // 3.
  EXPECT_EQ(R.run("helper"), kOutOfBounds);
  // 4.
  EXPECT_EQ(R.run("base"), kSuccess);
  EXPECT_EQ(R.Result, 7U);
}

#if !WASMEDGE_OS_WINDOWS

TEST(FaultTest, HostFaultForwards) {
  // Test a fault in a host callback of compiled code.
  //
  //   1.  A guest fault at an address out of the memory traps, and the action
  //       before the runtime does not see it.
  //   2.  A host callback faults at the same address while the compiled call
  //       is a target. The fault goes to the action before the runtime.
  expectChild([] {
    Runner R;
    ASSERT_TRUE(R.isValid());
    setAction(kPageSignal, openPage);
    const uintptr_t Address = R.getMemory() + 0x7ffffff0U;

    // 1.
    EXPECT_EQ(R.run("oob"), kOutOfBounds);
    EXPECT_EQ(TestFaults.load(), 0U);

    // 2.
    R.Touch = [](uint64_t A) { readByte(static_cast<uintptr_t>(A)); };
    EXPECT_EQ(R.run("touch", {ValVariant(uint64_t(Address))}), kSuccess);
    EXPECT_EQ(TestFaults.load(), 1U);
    EXPECT_EQ(TestAddress.load(), Address);
  });
}

#endif

TEST(FaultTest, StackLimitFault) {
  // Test a fault at the native stack limit of compiled code.
  //
  //   1.  The frames of a recursion reach the guard of the stack. The handler
  //       runs on the alternate stack, and the call traps with
  //       CallStackExhausted.
  //   2.  A guest memory fault at a stack pointer near the limit keeps the
  //       code MemoryOutOfBounds.
  //   3.  Compiled code runs on the stack again.
#ifndef FAULT_TEST_STACKS
  GTEST_SKIP() << "no guarded stack of the test on this host";
#else
  GuardedStack Stack;

  // 1.
  EXPECT_EQ(overflow(Stack), kExhausted);
  // 2.
  EXPECT_EQ(runWithLimit(Stack, "oob", [](uintptr_t SP) { return SP - 2048; }),
            kOutOfBounds);
  // 3.
  EXPECT_EQ(runWithLimit(Stack, "base", [](uintptr_t SP) { return SP - 4096; }),
            kSuccess);
#endif
}

TEST(FaultTest, HelperFaultTraps) {
  // Test a trap of a runtime helper of compiled code.
  //
  //   1.  memory.fill out of bounds traps in its helper with
  //       MemoryOutOfBounds.
  //   2.  The same trap in a nested entry ends only the nested call, and the
  //       outer compiled call goes on.
  Runner Outer, Inner;
  ASSERT_TRUE(Outer.isValid());
  ASSERT_TRUE(Inner.isValid());

  // 1.
  EXPECT_EQ(Outer.run("helper"), kOutOfBounds);

  // 2.
  ErrCode::Value InnerCode = kSuccess;
  Outer.Call = [&] { InnerCode = Inner.run("helper"); };
  EXPECT_EQ(Outer.run("call"), kSuccess);
  EXPECT_EQ(InnerCode, kOutOfBounds);
  EXPECT_EQ(Outer.run("base"), kSuccess);
}

TEST(FaultTest, FreshThreadStackOverflow) {
  // Test a stack overflow on a new thread.
  //
  //   1.  A thread without an alternate stack overflows in compiled code. The
  //       runtime gave it an alternate stack, which catches the fault.
  //   2.  A thread with its own alternate stack of the minimum size overflows.
  //       The runtime keeps that stack.
  //   3.  10000 threads call compiled code once and end. The address space
  //       does not keep their alternate stacks.
#ifndef FAULT_TEST_STACKS
  GTEST_SKIP() << "no guarded stack of the test on this host";
#else
  // 1.
  std::thread([] {
    stack_t Before{};
    ASSERT_EQ(sigaltstack(nullptr, &Before), 0);
    ASSERT_NE(Before.ss_flags & SS_DISABLE, 0);
    GuardedStack Stack;
    EXPECT_EQ(overflow(Stack), kExhausted);
    stack_t After{};
    ASSERT_EQ(sigaltstack(nullptr, &After), 0);
    EXPECT_EQ(After.ss_flags & SS_DISABLE, 0);
    EXPECT_GE(After.ss_size, kMinAltStack);
  }).join();

  // 2.
  std::thread([] {
    std::vector<char> Own(kMinEmbedderAltStack);
    stack_t Mine{};
    Mine.ss_sp = Own.data();
    Mine.ss_size = Own.size();
    ASSERT_EQ(sigaltstack(&Mine, nullptr), 0);
    GuardedStack Stack;
    EXPECT_EQ(overflow(Stack), kExhausted);
    stack_t After{};
    ASSERT_EQ(sigaltstack(nullptr, &After), 0);
    EXPECT_EQ(After.ss_sp, Own.data());
    stack_t Off{};
    Off.ss_flags = SS_DISABLE;
    sigaltstack(&Off, nullptr);
  }).join();

  // 3.
  Runner R;
  ASSERT_TRUE(R.isValid());
  const auto GetSize = [] {
    uint64_t Pages = 0;
    std::ifstream("/proc/self/statm") >> Pages;
    return Pages * PageSize;
  };
  EXPECT_EQ(R.run("base"), kSuccess);
  const uint64_t Before = GetSize();
  for (uint32_t I = 0; I < 10000; ++I) {
    std::thread([&R] { EXPECT_EQ(R.run("base"), kSuccess); }).join();
  }
  EXPECT_LT(GetSize(), Before + (UINT64_C(64) << 20));
#endif
}

TEST(FaultTest, EmbedderAltStackAtMinimum) {
  // Test a thread whose own alternate stack has the smallest size that the
  // runtime accepts, with an inaccessible page below it. Each fault recovers
  // with no second fault on that stack.
  //
  //   1.  A guest memory fault with a shadow record in its trace.
  //   2.  A stack exhaustion fault.
#if WASMEDGE_OS_WINDOWS
  GTEST_SKIP() << "no alternate signal stack on this host";
#else
#if defined(_SC_MINSIGSTKSZ)
  if (::sysconf(_SC_MINSIGSTKSZ) > static_cast<long>(kMinEmbedderAltStack)) {
    GTEST_SKIP() << "the platform needs a larger alternate stack";
  }
#endif
  // The platform refuses a smaller one.
#if WASMEDGE_OS_MACOS
  static constexpr size_t kSize =
      std::max<size_t>(kMinEmbedderAltStack, MINSIGSTKSZ);
#else
  static constexpr size_t kSize = kMinEmbedderAltStack;
#endif
  expectChild([] {
    Runner R;
    ASSERT_TRUE(R.isValid());
    std::thread([&R] {
      auto *const Base = static_cast<char *>(
          ::mmap(nullptr, PageSize + kSize, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
      ASSERT_NE(Base, MAP_FAILED);
      ASSERT_EQ(::mprotect(Base, PageSize, PROT_NONE), 0);
      stack_t Mine{};
      Mine.ss_sp = Base + PageSize;
      Mine.ss_size = kSize;
      ASSERT_EQ(sigaltstack(&Mine, nullptr), 0);

      // 1.
      EXPECT_EQ(R.run("hold", nullRef()), kOutOfBounds);
      EXPECT_FALSE(lastTrace().PCOnly);
      EXPECT_EQ(lastTrace().Count, 1U);

      // 2.
#ifdef FAULT_TEST_STACKS
      GuardedStack Stack;
      EXPECT_EQ(overflow(Stack), kExhausted);
#endif

      stack_t After{};
      ASSERT_EQ(sigaltstack(nullptr, &After), 0);
      EXPECT_EQ(After.ss_sp, Mine.ss_sp);
      stack_t Off{};
      Off.ss_flags = SS_DISABLE;
      sigaltstack(&Off, nullptr);
      ::munmap(Base, PageSize + kSize);
    }).join();
  });
#endif
}

TEST(FaultTest, TwoFaultsAfterOverflow) {
  // Test the faults after a stack overflow on one thread.
  //
  //   1.  The overflow traps.
  //   2.  Two guest faults on the thread then trap each.
#ifndef FAULT_TEST_STACKS
  GTEST_SKIP() << "no guarded stack of the test on this host";
#else
  std::thread([] {
    GuardedStack Stack;
    // 1.
    EXPECT_EQ(overflow(Stack), kExhausted);
    // 2.
    Stack.run([] {
      Runner R;
      EXPECT_EQ(R.run("oob"), kOutOfBounds);
      EXPECT_EQ(R.run("oob"), kOutOfBounds);
    });
  }).join();
#endif
}

#if !WASMEDGE_OS_WINDOWS

TEST(FaultTest, SignalMaskAfterFaults) {
  // Test the signal mask of a thread after faults of compiled code.
  //
  //   1.  After a trap, the mask is the mask before the entry.
  //   2.  After a stack exhaustion at an inaccessible page, the same.
  //   3.  A third fault still traps, and the mask is the same.
  expectChild([] { runFaultSequence([] {}); });
}

TEST(FaultTest, AltStackLeftAfterFaults) {
  // Test the alternate stack state of a thread after faults of compiled code
  // on macOS, where a jump out of a handler does not leave that stack.
  //
  //   1.  After a trap, the thread is off its alternate stack, and the mask
  //       is the mask before the entry.
  //   2.  After a stack exhaustion at an inaccessible page, the same.
  //   3.  A third fault still traps, and the same holds.
#if !WASMEDGE_OS_MACOS
  GTEST_SKIP() << "the alternate stack state of the test is a macOS feature";
#else
  expectChild([] {
    runFaultSequence([] {
      stack_t Current{};
      ASSERT_EQ(sigaltstack(nullptr, &Current), 0);
      EXPECT_EQ(Current.ss_flags & SS_ONSTACK, 0);
    });
  });
#endif
}

// Recurse until the stack runs out.
[[gnu::noinline]] uint64_t recurseHost(uint64_t Depth) {
  volatile uint8_t Frame[256];
  Frame[0] = static_cast<uint8_t>(Depth);
  if (Depth == UINT64_MAX) {
    return 0;
  }
  return recurseHost(Depth + 1) + Frame[0];
}

TEST(FaultTest, HostRecursionEndsProcess) {
  // Test a host function of compiled code that recurses until the stack runs
  // out. The fault goes to the default action, which ends the process.
  expectChild(
      [] {
        // The address sanitizer installs its own action.
        std::signal(SIGSEGV, SIG_DFL);
        Runner R;
        ASSERT_TRUE(R.isValid());
        R.Call = [] { recurseHost(0); };
        R.run("call");
      },
      -SIGSEGV);
}

enum class Sender : uint8_t { Raise, Kill, Queue };

// Run the export "spin" and send it SIGSEGV with `How`: `raise` in its host
// call, or another thread after the host call. Stops the loop after the signal.
ErrCode::Value sendToGuest(Sender How) {
  Runner R;
  EXPECT_TRUE(R.isValid());
  std::atomic<bool> InGuest{false};
  std::atomic<bool> Ended{false};
  pthread_t Guest{};
  R.Call = [&] {
    Guest = pthread_self();
    if (How == Sender::Raise) {
      raise(SIGSEGV);
    }
    InGuest = true;
  };
  std::thread Other([&] {
    while (!InGuest.load()) {
      if (Ended.load()) {
        return;
      }
      std::this_thread::yield();
    }
    // Best-effort race: the guest is in its loop in most runs.
    std::this_thread::sleep_for(10ms);
    if (How == Sender::Kill) {
      pthread_kill(Guest, SIGSEGV);
    } else if (How == Sender::Queue) {
#if WASMEDGE_OS_LINUX
      pthread_sigqueue(Guest, SIGSEGV, sigval{});
#elif WASMEDGE_OS_MACOS
      // This system has no sigqueue.
      ::kill(::getpid(), SIGSEGV);
#else
      sigqueue(::getpid(), SIGSEGV, sigval{});
#endif
    }
    std::this_thread::sleep_for(10ms);
    R.Ex.stop();
  });
  const auto Code = R.run("spin");
  Ended = true;
  Other.join();
  return Code;
}

std::atomic<uint32_t> PlainSignals{0};
void countPlain(int) { PlainSignals.fetch_add(1); }

TEST(FaultTest, SentSignalsAreForwarded) {
  // Test SIGSEGV that `raise`, `pthread_kill`, and `sigqueue` send to a thread
  // in guest code. None traps. Best-effort race: the program counter is in
  // guest code in most runs. On macOS a page fault just before the signal can
  // still give a trap.
  //
  //   1.  A prior default action ends the process.
  //   2.  A prior ignore ignores the signal.
  //   3.  A prior handler runs.
  // 1.
  for (const auto How : {Sender::Raise, Sender::Kill, Sender::Queue}) {
    expectChild(
        [How] {
          // The address sanitizer installs its own action.
          std::signal(SIGSEGV, SIG_DFL);
          sendToGuest(How);
        },
        -SIGSEGV);
  }

  // 2.
  expectChild([] {
    std::signal(SIGSEGV, SIG_IGN);
    EXPECT_EQ(sendToGuest(Sender::Raise), ErrCode::Value::Interrupted);
    EXPECT_EQ(sendToGuest(Sender::Kill), ErrCode::Value::Interrupted);
    EXPECT_EQ(sendToGuest(Sender::Queue), ErrCode::Value::Interrupted);
  });

  // 3.
  expectChild([] {
    std::signal(SIGSEGV, countPlain);
    EXPECT_EQ(sendToGuest(Sender::Raise), ErrCode::Value::Interrupted);
    EXPECT_EQ(sendToGuest(Sender::Kill), ErrCode::Value::Interrupted);
    EXPECT_EQ(sendToGuest(Sender::Queue), ErrCode::Value::Interrupted);
    EXPECT_EQ(PlainSignals.load(), 3U);
  });
}

// Set the prior action of `Signal` to `Handler` with the flag SA_SIGINFO.
void setSiginfoAction(int Signal, void (*Handler)(int)) {
  struct sigaction Action{};
  Action.sa_handler = Handler;
  Action.sa_flags = SA_SIGINFO;
  sigemptyset(&Action.sa_mask);
  ASSERT_EQ(sigaction(Signal, &Action, nullptr), 0);
}

TEST(FaultTest, SiginfoDefaultAndIgnore) {
  // Test prior actions of a signal that have the flag SA_SIGINFO and no
  // handler.
  //
  //   1.  A prior default action ends the process at a fault in a host
  //       callback of compiled code.
  //   2.  A prior ignore ignores a signal that `raise` sends to guest code.
  //   3.  A prior ignore ends the process at a null access in a host callback.
  //   4.  A prior ignore ignores many signals from one place.
  // 1.
  expectChild(
      [] {
        Runner R;
        ASSERT_TRUE(R.isValid());
        setSiginfoAction(kPageSignal, SIG_DFL);
        R.Touch = [](uint64_t A) { readByte(static_cast<uintptr_t>(A)); };
        R.run("touch", {ValVariant(uint64_t(makeClosedPage()))});
      },
      -kPageSignal, 30s);

  // 2.
  expectChild(
      [] {
        setSiginfoAction(SIGSEGV, SIG_IGN);
        EXPECT_EQ(sendToGuest(Sender::Raise), ErrCode::Value::Interrupted);
      },
      0, 30s);

  // 3.
  expectChild(
      [] {
        Runner R;
        ASSERT_TRUE(R.isValid());
        setSiginfoAction(SIGSEGV, SIG_IGN);
        R.Touch = [](uint64_t A) { readByte(static_cast<uintptr_t>(A)); };
        R.run("touch", {ValVariant(uint64_t(0))});
      },
      -SIGSEGV, 30s);

  // 4.
  expectChild(
      [] {
        Runner R;
        ASSERT_TRUE(R.isValid());
        setSiginfoAction(SIGSEGV, SIG_IGN);
        R.Touch = [](uint64_t) {
          for (int I = 0; I < 1000; ++I) {
            raise(SIGSEGV);
          }
        };
        EXPECT_EQ(R.run("touch", {ValVariant(uint64_t(0))}), kSuccess);
      },
      0, 30s);
}

std::atomic<uint32_t> EmbedderFaults{0};
struct sigaction Replaced{};

// A handler of the embedder that chains to the action that it replaced.
void chainEmbedder(int Signal, siginfo_t *Info, void *Context) {
  EmbedderFaults.fetch_add(1);
  if ((Replaced.sa_flags & SA_SIGINFO) != 0) {
    Replaced.sa_sigaction(Signal, Info, Context);
  }
}

TEST(FaultTest, ChainedHandlerKeepsTrap) {
  // Test a handler of the embedder that is installed after the runtime and
  // chains to it. Each guest fault still traps.
  expectChild([] {
    Runner R;
    ASSERT_TRUE(R.isValid());
    EXPECT_EQ(R.run("base"), kSuccess);
    struct sigaction Embedder{};
    Embedder.sa_sigaction = chainEmbedder;
    Embedder.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&Embedder.sa_mask);
    ASSERT_EQ(sigaction(SIGSEGV, &Embedder, &Replaced), 0);
    ASSERT_EQ(sigaction(SIGBUS, &Embedder, nullptr), 0);
    for (uint32_t I = 1; I <= 3; ++I) {
      EXPECT_EQ(R.run("oob"), kOutOfBounds);
      EXPECT_EQ(EmbedderFaults.load(), I);
    }
    EXPECT_EQ(R.run("base"), kSuccess);
  });
}

TEST(FaultTest, FileOutputKeepsHandlers) {
  // Test the output of a compiled file after the runtime installed its
  // handlers. LLVM installs handlers of its own at the first temporary file of
  // a process.
  //
  //   1.  The actions of the fault signals stay the same.
  //   2.  A guest fault still traps.
  expectChild([] {
    constexpr std::array<int, 3> Signals{SIGSEGV, SIGBUS, SIGFPE};
    Runner R;
    ASSERT_TRUE(R.isValid());
    EXPECT_EQ(R.run("base"), kSuccess);
    std::array<struct sigaction, 3> Before{};
    for (size_t I = 0; I < Signals.size(); ++I) {
      ASSERT_EQ(sigaction(Signals[I], nullptr, &Before[I]), 0);
    }
    const UniversalFile File(SmallWasm);
    ASSERT_TRUE(File);

    // 1.
    for (size_t I = 0; I < Signals.size(); ++I) {
      struct sigaction After{};
      ASSERT_EQ(sigaction(Signals[I], nullptr, &After), 0);
      EXPECT_EQ(After.sa_sigaction, Before[I].sa_sigaction) << Signals[I];
      EXPECT_EQ(After.sa_flags, Before[I].sa_flags) << Signals[I];
    }

    // 2.
    EXPECT_EQ(R.run("oob"), kOutOfBounds);
    EXPECT_EQ(R.run("base"), kSuccess);
  });
}

std::atomic<uint32_t> Interrupts{0};
void countInterrupt(int, siginfo_t *, void *) { Interrupts.fetch_add(1); }

TEST(FaultTest, InterruptKeepsHandlers) {
  // Test a process that writes a compiled file before its first compiled entry
  // and survives SIGINT. LLVM then puts back the actions of the fault signals
  // that it saved before the runtime installed its handlers.
  //
  //   1.  The interrupt removes the handler of the runtime.
  //   2.  The next compiled entry installs it again, and a guest fault traps.
  //   3.  A fault with no target reaches the action that the first install
  //       replaced, which the embedder set after the file output.
  //   4.  A later handler of the embedder that chains to the runtime stays the
  //       first one, and a guest fault traps.
  expectChild([] {
    setAction(SIGINT, countInterrupt);
    struct sigaction Old{};
    ASSERT_EQ(sigaction(kPageSignal, nullptr, &Old), 0);
    const UniversalFile File(SmallWasm);
    ASSERT_TRUE(File);
    setAction(kPageSignal, openPage);
    Runner R;
    ASSERT_TRUE(R.isValid());
    EXPECT_EQ(R.run("base"), kSuccess);
    constexpr std::array<int, 3> Signals{SIGSEGV, SIGBUS, SIGFPE};
    std::array<struct sigaction, 3> Installed{};
    for (size_t I = 0; I < Signals.size(); ++I) {
      ASSERT_EQ(sigaction(Signals[I], nullptr, &Installed[I]), 0);
    }

    // 1.
    ASSERT_EQ(raise(SIGINT), 0);
    EXPECT_EQ(Interrupts.load(), 1U);
    struct sigaction Current{};
    ASSERT_EQ(sigaction(kPageSignal, nullptr, &Current), 0);
    EXPECT_EQ(Current.sa_sigaction, Old.sa_sigaction);

    // 2.
    EXPECT_EQ(R.run("oob"), kOutOfBounds);
    for (size_t I = 0; I < Signals.size(); ++I) {
      ASSERT_EQ(sigaction(Signals[I], nullptr, &Current), 0);
      EXPECT_EQ(Current.sa_sigaction, Installed[I].sa_sigaction) << Signals[I];
    }

    // 3.
    readByte(makeClosedPage());
    EXPECT_EQ(TestFaults.load(), 1U);

    // 4.
    struct sigaction Embedder{};
    Embedder.sa_sigaction = chainEmbedder;
    Embedder.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&Embedder.sa_mask);
    ASSERT_EQ(sigaction(kPageSignal, &Embedder, &Replaced), 0);
    EXPECT_EQ(R.run("oob"), kOutOfBounds);
    EXPECT_EQ(EmbedderFaults.load(), 1U);
    ASSERT_EQ(sigaction(kPageSignal, nullptr, &Current), 0);
    EXPECT_EQ(Current.sa_sigaction, &chainEmbedder);
  });
}

TEST(FaultTest, EmbedderHandlerChains) {
  // Test the handlers of two independent runtime copies and of the embedder.
  //
  //   1.  The two copies run their first compiled entry in turn. A fault with
  //       no target reaches the action before the runtime.
  //   2.  A later handler of the embedder chains to the action that it
  //       replaced. A guest fault in each copy still traps.
  //   3.  A fault with no target reaches the handler of the embedder, and then
  //       the action before the runtime.
#ifndef FAULT_TEST_COPY
  GTEST_SKIP() << "no copy of the runtime in a library on this host";
#else
  expectChild([] {
    const UniversalFile File(SmallWasm);
    ASSERT_TRUE(File);
    LibraryCopy Copy;
    ASSERT_TRUE(Copy);
    Runner R;
    ASSERT_TRUE(R.isValid());
    setAction(SIGSEGV, openPage);

    // 1.
    EXPECT_EQ(R.run("base"), kSuccess);
    EXPECT_EQ(Copy.run(File.get(), "base"), kSuccess);
    readByte(makeClosedPage());
    EXPECT_EQ(TestFaults.load(), 1U);

    // 2.
    struct sigaction Embedder{};
    Embedder.sa_sigaction = chainEmbedder;
    Embedder.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&Embedder.sa_mask);
    ASSERT_EQ(sigaction(SIGSEGV, &Embedder, &Replaced), 0);
    EXPECT_EQ(R.run("oob"), kOutOfBounds);
    EXPECT_EQ(Copy.run(File.get(), "oob"), kOutOfBounds);
    EXPECT_EQ(EmbedderFaults.load(), 2U);
    EXPECT_EQ(TestFaults.load(), 1U);

    // 3.
    readByte(makeClosedPage());
    EXPECT_EQ(EmbedderFaults.load(), 3U);
    EXPECT_EQ(TestFaults.load(), 2U);
  });
#endif
}

TEST(FaultTest, FaultWithoutTarget) {
  // Test a fault on a thread with no target.
  //
  //   1.  The thread made a compiled entry before and runs no compiled code
  //       now. The fault goes to the action before the runtime.
  //   2.  A thread that made no compiled entry faults. The same.
  expectChild([] {
    Runner R;
    ASSERT_TRUE(R.isValid());
    setAction(kPageSignal, openPage);
    EXPECT_EQ(R.run("base"), kSuccess);

    // 1.
    readByte(makeClosedPage());
    EXPECT_EQ(TestFaults.load(), 1U);

    // 2.
    std::thread([] { readByte(makeClosedPage()); }).join();
    EXPECT_EQ(TestFaults.load(), 2U);
  });
}

TEST(FaultTest, FaultAfterNestedReturn) {
  // Test a host callback that makes a nested compiled call, which returns, and
  // then faults before it returns to guest code. The fault goes to the action
  // before the runtime, and no target claims it.
  expectChild([] {
    Runner Outer, Inner;
    ASSERT_TRUE(Outer.isValid());
    ASSERT_TRUE(Inner.isValid());
    setAction(kPageSignal, openPage);
    const uintptr_t Page = makeClosedPage();
    Outer.Call = [&] {
      EXPECT_EQ(Inner.run("base"), kSuccess);
      readByte(Page);
    };
    EXPECT_EQ(Outer.run("call"), kSuccess);
    EXPECT_EQ(TestFaults.load(), 1U);
    EXPECT_EQ(TestAddress.load(), Page);
  });
}

TEST(FaultTest, InstallFailureIsRetried) {
  // Test an install of the handlers that fails.
  //
  //   1.  The install of SIGBUS fails once. The first compiled entry fails.
  //   2.  The next entry installs it, and a guest fault traps. The handler of
  //       SIGBUS is the one of SIGSEGV.
  if (!canWrapSigaction()) {
    GTEST_SKIP() << "sigaction cannot be wrapped in this build";
  }
  expectChild([] {
    Runner R;
    ASSERT_TRUE(R.isValid());
    SigactionWrap::failNextInstall(SIGBUS);

    // 1.
    EXPECT_EQ(R.run("base"), kInitFailed);
    // 2.
    EXPECT_EQ(R.run("base"), kSuccess);
    EXPECT_EQ(R.run("oob"), kOutOfBounds);
    struct sigaction Segv{}, Bus{};
    ASSERT_EQ(sigaction(SIGSEGV, nullptr, &Segv), 0);
    ASSERT_EQ(sigaction(SIGBUS, nullptr, &Bus), 0);
    EXPECT_EQ(Bus.sa_sigaction, Segv.sa_sigaction);
    EXPECT_NE(Bus.sa_flags & SA_ONSTACK, 0);
  });
}

TEST(FaultTest, InterpreterSurvivesInstallFailure) {
  // Test the interpreter where compiled entries fail.
  //
  //   1.  The install of SIGBUS fails at the first compiled entry. An
  //       interpreted module and a universal file whose code failed admission
  //       then run on the thread.
  //   2.  On a second thread with an alternate stack below the minimum, a
  //       compiled entry fails, and an interpreted call runs.
  if (!canWrapSigaction()) {
    GTEST_SKIP() << "sigaction cannot be wrapped in this build";
  }
  expectChild([] {
    Runner Compiled;
    Runner Interpreted(0, RunMode::Interpreter);
    UniversalFile File(SmallWasm);
    ASSERT_TRUE(File);
    File.refuseCode();
    Runner Fallback(0, RunMode::AOT, File.get());
    ASSERT_TRUE(Compiled.isValid());
    ASSERT_TRUE(Interpreted.isValid());
    ASSERT_TRUE(Fallback.isValid());
    ASSERT_FALSE(Fallback.isCompiled("base"));
    SigactionWrap::failNextInstall(SIGBUS);

    // 1.
    EXPECT_EQ(Compiled.run("base"), kInitFailed);
    EXPECT_EQ(Interpreted.run("base"), kSuccess);
    EXPECT_EQ(Fallback.run("base"), kSuccess);
    EXPECT_EQ(Fallback.Result, 7U);

    // 2.
    std::thread([&] {
      std::vector<char> Small(kMinEmbedderAltStack / 2);
      stack_t Mine{};
      Mine.ss_sp = Small.data();
      Mine.ss_size = Small.size();
      ASSERT_EQ(sigaltstack(&Mine, nullptr), 0);
      EXPECT_EQ(Compiled.run("base"), kInitFailed);
      EXPECT_EQ(Interpreted.run("base"), kSuccess);
      stack_t Off{};
      Off.ss_flags = SS_DISABLE;
      sigaltstack(&Off, nullptr);
    }).join();
  });
}

std::atomic<uint32_t> WrapperFaults{0};
void countWrapper(int, siginfo_t *, void *) { WrapperFaults.fetch_add(1); }

TEST(FaultTest, LostInstallRaceIsLogged) {
  // Test another install between the read of the saved action and the install
  // of the runtime.
  //
  //   1.  The runtime logs the change, keeps its handler, and admits compiled
  //       code. A guest fault traps.
  //   2.  The handler of the runtime is the action of SIGSEGV.
  //   3.  A fault with no target reaches the action before the runtime, not
  //       the one of the other install.
  if (!canWrapSigaction()) {
    GTEST_SKIP() << "sigaction cannot be wrapped in this build";
  }
  expectChild([] {
    struct sigaction Other{};
    Other.sa_sigaction = countWrapper;
    Other.sa_flags = SA_SIGINFO;
    sigemptyset(&Other.sa_mask);
    Runner R;
    ASSERT_TRUE(R.isValid());
    setAction(SIGSEGV, openPage);
    SigactionWrap::interposeNextInstall(SIGSEGV, Other);

    // 1.
    {
      LogCapture Log;
      EXPECT_EQ(R.run("base"), kSuccess);
      EXPECT_NE(LogCapture::join(Log.Errors).find("changed during the install"),
                std::string::npos)
          << LogCapture::join(Log.Errors);
    }
    EXPECT_EQ(R.run("oob"), kOutOfBounds);

    // 2.
    struct sigaction Current{};
    ASSERT_EQ(sigaction(SIGSEGV, nullptr, &Current), 0);
    const size_t Count = SigactionWrap::getInstalledCount(SIGSEGV);
    ASSERT_GT(Count, 0U);
    EXPECT_EQ(reinterpret_cast<void *>(Current.sa_sigaction),
              SigactionWrap::getInstalled(SIGSEGV, Count - 1));
    EXPECT_NE(Current.sa_sigaction, &countWrapper);
    EXPECT_NE(Current.sa_sigaction, &openPage);

    // 3.
    readByte(makeClosedPage());
    EXPECT_EQ(TestFaults.load(), 1U);
    EXPECT_EQ(WrapperFaults.load(), 0U);
  });
}

#endif

TEST(FaultTest, SharedASTSurvivesOneVM) {
  // Test a universal file that two executors instantiate from one AST. After
  // one of them is gone, a guest memory fault in the other one still traps.
  const UniversalFile File(SmallWasm);
  ASSERT_TRUE(File);
  const Configure Conf = makeConfigure(0, RunMode::AOT);
  auto Mod = loadModule(Conf, {}, File.get());
  ASSERT_TRUE(Mod);
  auto First = std::make_unique<Executor::Executor>(Conf);
  auto FirstStore = std::make_unique<Runtime::StoreManager>();
  auto FirstInst = First->instantiateModule(*FirstStore, *Mod);
  ASSERT_TRUE(FirstInst);
  Executor::Executor Second(Conf);
  Runtime::StoreManager SecondStore;
  auto SecondInst = Second.instantiateModule(SecondStore, *Mod);
  ASSERT_TRUE(SecondInst);
  const auto *Oob = (*SecondInst)->findFuncExports("oob");
  ASSERT_TRUE(Oob->isCompiledFunction());

  FirstInst->reset();
  FirstStore.reset();
  First.reset();
  const auto Res = Second.invoke(Oob, {}, {});
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), kOutOfBounds);
}

TEST(FaultTest, SmallStackReserveFails) {
  // Test a thread whose stack reserve is smaller than the guarantee of the
  // runtime. Its compiled entry fails.
#if !WASMEDGE_OS_WINDOWS
  GTEST_SKIP() << "the stack guarantee is a Windows feature";
#else
  Runner R;
  ASSERT_TRUE(R.isValid());
  struct Call {
    Runner &R;
    ErrCode::Value Code;
  } Data{R, kSuccess};
  const auto Thread = ::CreateThread(
      nullptr, 64 << 10,
      [](void *P) -> unsigned long {
        auto &D = *static_cast<Call *>(P);
        D.Code = D.R.run("base");
        return 0;
      },
      &Data, 0x00010000 /* STACK_SIZE_PARAM_IS_A_RESERVATION */, nullptr);
  ASSERT_NE(Thread, nullptr);
  ::WaitForMultipleObjects(1, &Thread, true, 0xFFFFFFFF);
  ::CloseHandle(Thread);
  if (Data.Code == kSuccess) {
    GTEST_SKIP() << "the stack reserve does not make the guarantee fail";
  }
  EXPECT_EQ(Data.Code, kInitFailed);
#endif
}

TEST(FaultTest, HandlerAllocatesNothing) {
  // Test that the handlers allocate nothing, in a copy of the runtime that the
  // program loads at run time.
  //
  //   1.  A new thread that never entered that copy faults with no target. The
  //       fault goes to the action before the runtime.
  //   2.  Another new thread makes its first compiled entry in that copy, and
  //       a guest fault traps.
  //   3.  No allocation ran on an alternate signal stack on either thread.
#ifndef FAULT_TEST_COPY
  GTEST_SKIP() << "no copy of the runtime in a library on this host";
#else
  if (!canWrapSigaction()) {
    GTEST_SKIP() << "the allocator cannot be wrapped in this build";
  }
  expectChild([] {
    const UniversalFile File(SmallWasm);
    ASSERT_TRUE(File);
    LibraryCopy Copy;
    ASSERT_TRUE(Copy);
    setAction(SIGSEGV, openPage);
    // The handlers of the copy come before the action of the test.
    EXPECT_EQ(Copy.run(File.get(), "base"), kSuccess);
    SigactionWrap::startCounting();

    // 1.
    std::thread([] {
      std::vector<char> Own(kMinEmbedderAltStack);
      stack_t Mine{};
      Mine.ss_sp = Own.data();
      Mine.ss_size = Own.size();
      ASSERT_EQ(sigaltstack(&Mine, nullptr), 0);
      readByte(makeClosedPage());
      stack_t Off{};
      Off.ss_flags = SS_DISABLE;
      sigaltstack(&Off, nullptr);
    }).join();
    EXPECT_EQ(TestFaults.load(), 1U);

    // 2.
    std::thread([&] {
      EXPECT_EQ(Copy.run(File.get(), "oob"), kOutOfBounds);
    }).join();
    EXPECT_EQ(TestFaults.load(), 1U);

    // 3.
    EXPECT_EQ(SigactionWrap::getHandlerAllocations(), 0U);
  });
#endif
}

TEST(FaultTest, TraceComesFromShadowCopy) {
  // Test that the trace of a fault comes from the copy of the shadow chain.
  //
  //   1.  A fault with no shadow record: the trace has the function of the
  //       program counter only.
  //   2.  A fault in a runtime helper, in an entry nested in a call with a
  //       shadow record: the trace has that record, and no symbol for the
  //       program counter in the helper. Only the stack walk of Windows finds
  //       the function that called the helper. On ARM, the walk stops at the
  //       compiled code, which has no unwind table there.
  //   3.  A compiled callee of another module faults after a call_indirect
  //       with no live reference: the trace has no record, and its program
  //       counter names neither the callee, which no executor frame keeps
  //       alive, nor the caller.
  Runner R;
  ASSERT_TRUE(R.isValid());

  // 1.
  EXPECT_EQ(R.run("oob"), kOutOfBounds);
  {
    const auto Trace = lastTrace();
    EXPECT_EQ(Trace.Code, kOutOfBounds);
    EXPECT_FALSE(Trace.PCOnly);
    EXPECT_NE(Trace.PC, 0U);
    EXPECT_EQ(Trace.Count, 0U);
    const auto Recorded = lastRecorded();
    ASSERT_EQ(Recorded.size(), 1U);
    EXPECT_EQ(Recorded[0].Module, R.getInstance());
    EXPECT_EQ(Recorded[0].FuncIndex, 2U);
  }

  // 2.
  {
    Runner Inner;
    ASSERT_TRUE(Inner.isValid());
    ErrCode::Value InnerCode = kSuccess;
    DiagnosticBuffer Trace{};
    std::vector<StackTraceEntry> Recorded;
    R.Call = [&] {
      InnerCode = Inner.run("helper");
      Trace = lastTrace();
      Recorded = lastRecorded();
    };
    EXPECT_EQ(R.run("hold", nullRef()), kOutOfBounds);
    EXPECT_EQ(InnerCode, kOutOfBounds);
    EXPECT_FALSE(Trace.PCOnly);
    EXPECT_EQ(Trace.Count, 1U);
#if defined(__arm__)
    EXPECT_EQ(Trace.PC, 0U);
    ASSERT_EQ(Recorded.size(), 1U);
    EXPECT_EQ(Recorded[0].Module, nullptr);
#else
    ASSERT_EQ(Recorded.size(), 2U);
#if WASMEDGE_OS_WINDOWS
    EXPECT_EQ(Recorded[0].Module, Inner.getInstance());
    EXPECT_EQ(Recorded[0].FuncIndex, 4U);
#else
    EXPECT_EQ(Recorded[0].Module, nullptr);
#endif
    EXPECT_EQ(Recorded[1].Module, nullptr);
#endif
  }

  // 3.
  {
    // (module
    //   (memory 1)
    //   (func (export "boom") (result i32)
    //     (i32.load (i32.const 0x7ffffff0))))
    const std::array<Byte, 49> CalleeWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05,
        0x01, 0x60, 0x00, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x05,
        0x03, 0x01, 0x00, 0x01, 0x07, 0x08, 0x01, 0x04, 0x62, 0x6f,
        0x6f, 0x6d, 0x00, 0x00, 0x0a, 0x0d, 0x01, 0x0b, 0x00, 0x41,
        0xf0, 0xff, 0xff, 0xff, 0x07, 0x28, 0x02, 0x00, 0x0b};
    // (module
    //   (type $t (func (result i32)))
    //   (import "callee" "boom" (func $boom (type $t)))
    //   (table 1 funcref)
    //   (elem (i32.const 0) func $boom)
    //   (func (export "run") (result i32)
    //     (call_indirect (type $t) (i32.const 0))))
    const std::array<Byte, 71> CallerWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
        0x00, 0x01, 0x7f, 0x02, 0x0f, 0x01, 0x06, 0x63, 0x61, 0x6c, 0x6c, 0x65,
        0x65, 0x04, 0x62, 0x6f, 0x6f, 0x6d, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00,
        0x04, 0x04, 0x01, 0x70, 0x00, 0x01, 0x07, 0x07, 0x01, 0x03, 0x72, 0x75,
        0x6e, 0x00, 0x01, 0x09, 0x07, 0x01, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x00,
        0x0a, 0x09, 0x01, 0x07, 0x00, 0x41, 0x00, 0x11, 0x00, 0x00, 0x0b};
    const Configure Conf = makeConfigure(0, RunMode::JIT);
    auto CalleeMod = loadModule(Conf, CalleeWasm, {});
    auto CallerMod = loadModule(Conf, CallerWasm, {});
    ASSERT_NE(CalleeMod, nullptr);
    ASSERT_NE(CallerMod, nullptr);
    Executor::Executor Ex(Conf);
    Runtime::StoreManager Store;
    auto Callee = Ex.registerModule(Store, *CalleeMod, "callee");
    ASSERT_TRUE(Callee);
    auto Caller = Ex.instantiateModule(Store, *CallerMod);
    ASSERT_TRUE(Caller);
    const auto *Run = (*Caller)->findFuncExports("run");
    ASSERT_TRUE(Run->isCompiledFunction());
    EXPECT_FALSE(Ex.invoke(Run, {}, {}));
    const auto Trace = lastTrace();
    EXPECT_EQ(Trace.Code, kOutOfBounds);
    EXPECT_FALSE(Trace.PCOnly);
    EXPECT_NE(Trace.PC, 0U);
    EXPECT_EQ(Trace.Count, 0U);
    const auto Recorded = lastRecorded();
    ASSERT_FALSE(Recorded.empty());
    EXPECT_EQ(Recorded[0].Module, nullptr);
    for (const auto &Entry : Recorded) {
      EXPECT_NE(Entry.Module, Callee->get());
    }
  }
}

TEST(FaultTest, NestedRecoveryTraces) {
  // Test the traces of a recovery in a nested entry and of a later fault of
  // the outer entry, with deep stack use after each recovery.
  //
  //   1.  The nested entry faults with its own record and the record of the
  //       outer call on the chain. Its trace has both, and the function of its
  //       program counter.
  //   2.  The outer call then faults. Its trace has only its own record, the
  //       one at the end of the first trace, and its own function.
  Runner Outer, Inner;
  ASSERT_TRUE(Outer.isValid());
  ASSERT_TRUE(Inner.isValid());
  ErrCode::Value InnerCode = kSuccess;
  DiagnosticBuffer InnerTrace{};
  std::vector<StackTraceEntry> InnerRecorded;
  Outer.Call = [&] {
    InnerCode = Inner.run("deep", nullRef());
    useStack(256 << 10);
    InnerTrace = lastTrace();
    InnerRecorded = lastRecorded();
  };
  EXPECT_EQ(Outer.run("hold", nullRef()), kOutOfBounds);
  useStack(256 << 10);
  const auto OuterTrace = lastTrace();
  const auto OuterRecorded = lastRecorded();

  // 1.
  EXPECT_EQ(InnerCode, kOutOfBounds);
  EXPECT_FALSE(InnerTrace.PCOnly);
  ASSERT_EQ(InnerTrace.Count, 2U);
  ASSERT_EQ(InnerRecorded.size(), 3U);
  EXPECT_EQ(InnerRecorded[0].Module, Inner.getInstance());
  EXPECT_EQ(InnerRecorded[1].Module, nullptr);
  EXPECT_EQ(InnerRecorded[2].Module, nullptr);

  // 2.
  EXPECT_FALSE(OuterTrace.PCOnly);
  ASSERT_EQ(OuterTrace.Count, 1U);
  EXPECT_EQ(OuterTrace.Records[0].Address, InnerTrace.Records[1].Address);
  ASSERT_EQ(OuterRecorded.size(), 2U);
  EXPECT_EQ(OuterRecorded[0].Module, Outer.getInstance());
  EXPECT_EQ(OuterRecorded[1].Module, nullptr);
}

TEST(FaultTest, MixedChainTrace) {
  // Test the trace of a fault at the end of a chain of calls.
  //
  //   1.  Compiled code, the interpreter, and compiled code again: the trace
  //       has the records of both compiled calls.
  //   2.  Compiled code, then compiled code of another copy of the runtime:
  //       the trace in that copy has its own record, and a later fault of
  //       the outer call has the record of the outer call.
  Runner Outer, Inner;
  Runner Middle(0, RunMode::Interpreter);
  ASSERT_TRUE(Outer.isValid());
  ASSERT_TRUE(Inner.isValid());
  ASSERT_TRUE(Middle.isValid());
  ASSERT_FALSE(Middle.isCompiled("call"));

  // 1.
  ErrCode::Value InnerCode = kSuccess;
  DiagnosticBuffer Trace{};
  Middle.Call = [&] {
    InnerCode = Inner.run("deep", nullRef());
    Trace = lastTrace();
  };
  Outer.Call = [&] { EXPECT_EQ(Middle.run("call"), kSuccess); };
  EXPECT_EQ(Outer.run("hold", nullRef()), kOutOfBounds);
  EXPECT_EQ(InnerCode, kOutOfBounds);
  EXPECT_FALSE(Trace.PCOnly);
  EXPECT_EQ(Trace.Count, 2U);

  // 2.
#ifndef FAULT_TEST_COPY
  GTEST_SKIP() << "no copy of the runtime in a library on this host";
#else
  const UniversalFile File(SmallWasm);
  ASSERT_TRUE(File);
  LibraryCopy Copy;
  ASSERT_TRUE(Copy);
  ErrCode::Value CopyCode = kSuccess;
  uint32_t CopyRecords = 0;
  Outer.Call = [&] {
    CopyCode = Copy.run(File.get(), "deep");
    CopyRecords = Copy.getRecords();
  };
  EXPECT_EQ(Outer.run("hold", nullRef()), kOutOfBounds);
  EXPECT_EQ(CopyCode, kOutOfBounds);
  EXPECT_EQ(CopyRecords, 1U);
  EXPECT_FALSE(lastTrace().PCOnly);
  EXPECT_EQ(lastTrace().Count, 1U);
#endif
}

TEST(FaultTest, RecordArrayFollowsNesting) {
  // Test the record-allocation array of nested entries off the stack of the
  // thread.
  //
  //   1.  A nested entry returns, and then the outer call faults. Its trace
  //       has its record, and the array has the entry of the outer call only.
  //   2.  A nested entry faults and recovers, and then the outer call faults.
  //       Each trace has exactly the records that were live at its fault.
  //   3.  After the calls, the array is empty again.
#ifndef FAULT_TEST_STACKS
  GTEST_SKIP() << "no guarded stack of the test on this host";
#else
  GuardedStack Stack;
  Stack.run([] {
    auto *const D = getDispatch();
    const uint32_t Before = D != nullptr ? D->AllocationCount.load() : 0U;
    Runner R(64 << 10), Inner(64 << 10);
    ASSERT_TRUE(R.isValid());
    ASSERT_TRUE(Inner.isValid());

    // 1.
    uint32_t InCall = 0;
    R.Call = [&] {
      EXPECT_EQ(Inner.run("base"), kSuccess);
      InCall = getDispatch()->AllocationCount.load();
    };
    EXPECT_EQ(R.run("hold", nullRef()), kOutOfBounds);
    EXPECT_EQ(InCall, Before + 1);
    EXPECT_FALSE(lastTrace().PCOnly);
    EXPECT_EQ(lastTrace().Count, 1U);

    // 2.
    DiagnosticBuffer InnerTrace{};
    R.Call = [&] {
      EXPECT_EQ(Inner.run("deep", nullRef()), kOutOfBounds);
      InnerTrace = lastTrace();
      InCall = getDispatch()->AllocationCount.load();
    };
    EXPECT_EQ(R.run("hold", nullRef()), kOutOfBounds);
    EXPECT_EQ(InCall, Before + 1);
    EXPECT_FALSE(InnerTrace.PCOnly);
    EXPECT_EQ(InnerTrace.Count, 2U);
    const auto OuterTrace = lastTrace();
    EXPECT_FALSE(OuterTrace.PCOnly);
    ASSERT_EQ(OuterTrace.Count, 1U);
    EXPECT_EQ(OuterTrace.Records[0].Address, InnerTrace.Records[1].Address);

    // 3.
    EXPECT_EQ(getDispatch()->AllocationCount.load(), Before);
  });
#endif
}

TEST(FaultTest, ShadowRecordAtStackTop) {
  // Test a shadow record whose header ends past the top of the recorded
  // stack. The capture stops there and gives the program counter only.
  //
  //   1.  The recorded stack of the thread ends inside the header of the
  //       record of an outer call, and a nested entry faults.
  //   2.  With the recorded stack back, the outer call faults with its record
  //       in the trace.
  Runner R, Inner;
  ASSERT_TRUE(R.isValid());
  ASSERT_TRUE(Inner.isValid());
  ErrCode::Value InnerCode = kSuccess;
  DiagnosticBuffer Trace{};
  R.Call = [&] {
    auto *const D = getDispatch();
    ASSERT_NE(D->Shadow, nullptr);
    const auto Record = reinterpret_cast<uintptr_t>(D->Shadow->load());
    ASSERT_NE(Record, 0U);
    const uintptr_t Saved = D->StackHigh;
    ASSERT_LT(D->StackLow, Record);
    ASSERT_LT(Record, Saved);
    D->StackHigh = Record + sizeof(void *);
    InnerCode = Inner.run("oob");
    D->StackHigh = Saved;
    Trace = lastTrace();
  };

  // 1.
  EXPECT_EQ(R.run("hold", nullRef()), kOutOfBounds);
  EXPECT_EQ(InnerCode, kOutOfBounds);
  EXPECT_TRUE(Trace.PCOnly);
  EXPECT_EQ(Trace.Count, 0U);
  EXPECT_NE(Trace.PC, 0U);

  // 2.
  EXPECT_FALSE(lastTrace().PCOnly);
  EXPECT_EQ(lastTrace().Count, 1U);
}

TEST(FaultTest, TrapWhileStoreIsDestroyed) {
  // Test faults of compiled code while another thread links the imported
  // module into stores and destroys them. Each fault traps, and its trace
  // reads no store. Best-effort race: the faults and the stores interleave
  // in any order.
  Runner R;
  ASSERT_TRUE(R.isValid());
  std::atomic<bool> Done{false};
  std::thread Other([&] {
    Executor::Executor Ex(R.Conf);
    while (!Done.load()) {
      Runtime::StoreManager Store;
      EXPECT_TRUE(Ex.registerModule(Store, R.getHost()));
    }
  });
  for (uint32_t I = 0; I < 2000; ++I) {
    EXPECT_EQ(R.run("oob"), kOutOfBounds);
    EXPECT_EQ(lastTrace().Count, 0U);
  }
  Done = true;
  Other.join();
  EXPECT_EQ(R.run("base"), kSuccess);
}

TEST(FaultTest, NestedFaultKeepsOuterRecord) {
  // Test the unwind records of a fault in a nested entry, while the record of
  // the outer registration holds an exception.
  //
  //   1.  The nested call faults with an exception in its own record.
  //   2.  The record of the outer registration is the current one again, and
  //       the unwind record of the outer entry. It keeps its exception.
  Runner Outer, Inner;
  ASSERT_TRUE(Outer.isValid());
  ASSERT_TRUE(Inner.isValid());
  const AST::SubType Func(AST::FunctionType({}, {}));
  Runtime::Instance::TagInstance Tag(AST::TagType(0, &Func), &Func);
  ErrCode::Value InnerCode = kSuccess;
  GC::PendingExnRecord *OuterRecord = nullptr;
  GC::PendingExnRecord *AfterRecord = nullptr;
  GC::PendingExnRecord *AfterUnwind = nullptr;
  Runtime::Instance::TagInstance *OuterTag = nullptr;
  Inner.Call = [&] {
    GC::getThreadRecord().PendingExn->set(Tag, 0, {});
    Fault::emitFault(ErrCode::Value::MemoryOutOfBounds);
  };
  Outer.Call = [&] {
    OuterRecord = GC::getThreadRecord().PendingExn;
    OuterRecord->set(Tag, 0, {});
    InnerCode = Inner.run("call");
    AfterRecord = GC::getThreadRecord().PendingExn;
    AfterUnwind = getDispatch()->Unwind;
    OuterTag = OuterRecord->Tag;
    OuterRecord->clear();
  };
  EXPECT_EQ(Outer.run("call"), kSuccess);

  // 1.
  EXPECT_EQ(InnerCode, kOutOfBounds);
  // 2.
  EXPECT_EQ(AfterRecord, OuterRecord);
  EXPECT_EQ(AfterUnwind, OuterRecord);
  EXPECT_EQ(OuterTag, &Tag);
}

} // namespace
