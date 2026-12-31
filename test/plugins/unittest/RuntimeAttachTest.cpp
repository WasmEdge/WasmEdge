// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "runtimecopy.h"

#include "common/defines.h"
#include "common/filesystem.h"
#include "common/types.h"
#include "executor/executor.h"
#include "executor/producer.h"
#include "gc/allocator.h"
#include "gc/controller.h"
#include "loader/shared_library.h"
#include "runtime/instance/tag.h"
#include "runtime/refheap.h"
#include "runtime/sharedstate.h"
#include "system/dispatch.h"
#include "wasmedge/wasmedge.h"

#include "../../common/gcaccess.h"
#include "../../common/logcapture.h"
#include "../../common/subprocess.h"

#if WASMEDGE_OS_WINDOWS
#include "system/winapi.h"
#else
#include <csignal>
#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#if defined(__SANITIZE_ADDRESS__) && !defined(_MSC_VER)
#define ATTACH_TEST_LSAN
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define ATTACH_TEST_LSAN
#endif
#endif
#if defined(ATTACH_TEST_LSAN)
#include <sanitizer/lsan_interface.h>
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <future>
#include <gtest/gtest.h>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace {

using namespace WasmEdge;
using namespace std::literals;
using Runtime::AttachResult;
using Runtime::SharedState;
using RuntimeCopyTest::Callback;
using RuntimeCopyTest::Guest;
using RuntimeCopyTest::RuntimeOps;

constexpr uint32_t kSuccess = static_cast<uint32_t>(AttachResult::Success);
constexpr uint32_t kPersistent =
    static_cast<uint32_t>(AttachResult::Persistent);
constexpr uint32_t kTransient = static_cast<uint32_t>(AttachResult::Transient);

const char *const kCopyName =
    WASMEDGE_LIB_PREFIX "wasmedgePluginRuntimeCopy" WASMEDGE_LIB_EXTENSION;

/// A library with its own copy of the runtime. Each object loads another file,
/// so it has a state of its own.
class RuntimeCopy {
public:
  explicit RuntimeCopy(const char *Name = kCopyName)
      : Lib(std::make_shared<Loader::SharedLibrary>()) {
    static uint32_t Count = 0;
    const auto Time = std::chrono::steady_clock::now().time_since_epoch();
    File = u8path("./runtimecopy-" + std::to_string(Time.count()) + "-" +
                  std::to_string(Count++) + WASMEDGE_LIB_EXTENSION);
    std::error_code Error;
    if (std::filesystem::copy_file(u8path("./"s + Name), File, Error) &&
        Lib->load(File)) {
      if (auto Get = Lib->get<const RuntimeOps *()>("getRuntimeCopyOps")) {
        Ops = Get();
      }
    }
  }
  ~RuntimeCopy() {
    Ops = nullptr;
    Lib.reset();
    std::error_code Error;
    std::filesystem::remove(File, Error);
  }
  RuntimeCopy(const RuntimeCopy &) = delete;
  RuntimeCopy &operator=(const RuntimeCopy &) = delete;

  const RuntimeOps *operator->() const { return Ops; }
  const RuntimeOps &operator*() const { return *Ops; }
  explicit operator bool() const { return Ops != nullptr; }

  template <typename T> auto get(const char *Name) { return Lib->get<T>(Name); }

  /// Keep the library in the process, because its runtime has a heap.
  void keep() {
    static auto &Kept =
        *new std::vector<std::shared_ptr<Loader::SharedLibrary>>();
    Kept.push_back(Lib);
  }

  /// Drop the handle of the library. Returns whether the library is still in
  /// the process.
  bool staysAfterUnload() {
    Ops = nullptr;
    Lib->unload();
#if WASMEDGE_OS_WINDOWS
    winapi::HMODULE_ Handle = nullptr;
    return winapi::GetModuleHandleExW(
        winapi::GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT_,
        File.filename().c_str(), &Handle);
#else
    if (void *Handle = ::dlopen(File.c_str(), RTLD_LAZY | RTLD_NOLOAD)) {
      ::dlclose(Handle);
      return true;
    }
    return false;
#endif
  }

private:
  std::filesystem::path File;
  std::shared_ptr<Loader::SharedLibrary> Lib;
  const RuntimeOps *Ops = nullptr;
};

#define RUNTIME_COPY(Copy, ...)                                                \
  RuntimeCopy Copy{__VA_ARGS__};                                               \
  ASSERT_TRUE(Copy) << "the library cannot be loaded";                         \
  static_assert(true)

const RuntimeOps &Main = RuntimeCopyTest::getRuntimeOps();

const void *getEnvelope() {
  const void *Envelope = nullptr;
  EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_RuntimeGetAttachEnvelope(&Envelope)));
  return Envelope;
}

/// Another host state, which a runtime copy of this build accepts. It stays
/// until the process exits, because an attached copy uses it to the end.
SharedState *makeState(uint64_t Fingerprint = getABIFingerprint()) {
  static auto &States = *new std::vector<std::unique_ptr<SharedState>>;
  auto &State = States.emplace_back(std::make_unique<SharedState>(
      Fingerprint, getLayoutDigest(), getAllocationDomain(),
      &GC::getThreadRecord, &getDispatch,
      [](uint32_t *Error) noexcept -> ThreadDispatch * {
        auto Res = enterCompiled();
        if (!Res) {
          *Error = static_cast<uint32_t>(Res.error().getEnum());
          return nullptr;
        }
        return *Res;
      }));
  State->Heap.store(Runtime::RefHeap::getGlobal(), std::memory_order_release);
  return State.get();
}

using GuestPtr = std::unique_ptr<Guest, void (*)(Guest *)>;

/// `F` as a callback, which does not own it.
template <typename Fn> Callback makeCallback(Fn &F) {
  return {[](void *Data) { (*static_cast<Fn *>(Data))(); }, &F};
}

/// Span in which the leak check ignores the memory of the calling thread.
/// Frames that a fault skips leak theirs.
struct LeakScope {
  LeakScope() {
#if defined(ATTACH_TEST_LSAN)
    __lsan_disable();
#endif
  }
  ~LeakScope() {
#if defined(ATTACH_TEST_LSAN)
    __lsan_enable();
#endif
  }
};

/// Whether the system never unloads a library that has thread-local variables.
constexpr bool kNeverUnloads = WASMEDGE_OS_MACOS;

/// A copy refuses `Envelope` for good, keeps its own state, and still unloads
/// where the system can do that.
void checkRefused(const void *Envelope) {
  RUNTIME_COPY(Copy);
  const auto *Own = Copy->GetBoundState();
  EXPECT_EQ(Copy->Attach(Envelope), kPersistent);
  EXPECT_EQ(Copy->GetBoundState(), Own);
  EXPECT_EQ(Copy.staysAfterUnload(), kNeverUnloads);
}

} // namespace

TEST(RuntimeAttachTest, EnvelopeNamesBoundState) {
  // Test the C functions for the state of the host.
  //
  //   1.  The envelope is the state that the runtime uses.
  //   2.  A null argument is refused.

  // The envelope is the state that the runtime uses.
  {
    const auto *Envelope = getEnvelope();
    ASSERT_NE(Envelope, nullptr);
    EXPECT_EQ(getEnvelope(), Envelope);
    EXPECT_EQ(WasmEdge_RuntimeGetBoundState(), Envelope);
    EXPECT_EQ(Main.GetBoundState(), Envelope);
    Runtime::StatePrefix Prefix;
    std::memcpy(&Prefix, Envelope, sizeof(Prefix));
    EXPECT_EQ(Prefix.Size, sizeof(SharedState));
    EXPECT_EQ(Prefix.Version, SharedABIVersion);
    EXPECT_EQ(Prefix.Fingerprint, getABIFingerprint());
  }

  // A null argument is refused.
  {
    const auto Res = WasmEdge_RuntimeGetAttachEnvelope(nullptr);
    EXPECT_EQ(WasmEdge_ResultGetCode(Res),
              static_cast<uint32_t>(ErrCode::Value::WrongVMWorkflow));
  }
}

TEST(RuntimeAttachTest, EnvelopeCreatesHeap) {
  // Test the envelope of a runtime that has no heap. The call creates the heap.
  // If that fails, the call reports it, and a later call tries again.
#if !WASMEDGE_OS_WINDOWS
  Subprocess::ChildLimits Limits;
  if (Subprocess::hasAddressSpaceLimit()) {
    Limits.AddressSpace = UINT64_C(1) << 16;
  }
  const auto Res = Subprocess::runChild(
      [] {
        const void *Envelope = nullptr;
        if (Subprocess::hasAddressSpaceLimit()) {
          EXPECT_FALSE(
              WasmEdge_ResultOK(WasmEdge_RuntimeGetAttachEnvelope(&Envelope)));
          EXPECT_EQ(Envelope, nullptr);
          EXPECT_TRUE(Subprocess::raiseLimit(RLIMIT_AS));
        }
        Envelope = getEnvelope();
        if (Envelope == nullptr) {
          return 2;
        }
        EXPECT_NE(static_cast<const SharedState *>(Envelope)->Heap, nullptr);
        return 0;
      },
      std::chrono::seconds(60), Limits);
  EXPECT_FALSE(Res.TimedOut);
  EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
#else
  GTEST_SKIP() << "the child process needs a POSIX host";
#endif
}

TEST(RuntimeAttachTest, AttachedCopySharesStructs) {
  // Test a copy of the runtime that attaches to the state of the host.
  //
  //   1.  Before the attach, the copy has another state.
  //   2.  After it, both use the same global objects and thread record.
  //   3.  Each one reads the structs and the boxes of the other one.
  //   4.  The host sees a registered stack of the copy, and the copy sees a
  //       lock of the host.
  //   5.  A second attach succeeds, and the library stays in the process.
  const auto *Envelope = getEnvelope();
  RUNTIME_COPY(Copy);

  // Before the attach, the copy has another state.
  {
    const auto *Own = Copy->GetBoundState();
    EXPECT_NE(Own, nullptr);
    EXPECT_NE(Own, Envelope);
    EXPECT_EQ(Copy->GetBoundState(), Own);
    EXPECT_EQ(Copy->GetFingerprint(), Main.GetFingerprint());
  }

  // After it, both use the same global objects and thread record.
  {
    ASSERT_EQ(Copy->Attach(Envelope), kSuccess);
    EXPECT_EQ(Copy->GetBoundState(), Envelope);
    EXPECT_EQ(Copy->GetHeap(), Main.GetHeap());
    EXPECT_EQ(Copy->GetTypes(), Main.GetTypes());
    EXPECT_EQ(Copy->GetThread(), Main.GetThread());
    std::thread([&Copy] {
      EXPECT_EQ(Copy->GetThread(), Main.GetThread());
    }).join();
  }

  // Each one reads the structs and the boxes of the other one.
  {
    EXPECT_EQ(Copy->GetNodeType(), Main.GetNodeType());
    const uint64_t First = Main.NewNode(7, 0);
    const uint64_t Second = Copy->NewNode(8, First);
    ASSERT_NE(First, 0U);
    ASSERT_NE(Second, 0U);
    EXPECT_EQ(Copy->GetValue(First), 7U);
    EXPECT_EQ(Main.GetValue(Second), 8U);
    EXPECT_EQ(Main.GetNext(Second), First);
    int Host = 0;
    EXPECT_NE(Main.MakeExtern(&Host), 0U);
    EXPECT_EQ(Copy->MakeExtern(&Host), Main.MakeExtern(&Host));
  }

  // The host sees a registered stack of the copy, and the copy sees a lock of
  // the host.
  {
    auto &Ctrl = *Runtime::RefHeap::getGlobal()->getController();
    EXPECT_EQ(Ctrl.currentMutatorState(), std::nullopt);
    Copy->RunRegistered(
        [](void *Data) {
          EXPECT_EQ(static_cast<GC::Controller *>(Data)->currentMutatorState(),
                    GC::MutatorState::Running);
        },
        &Ctrl);
    EXPECT_EQ(Ctrl.currentMutatorState(), std::nullopt);

    EXPECT_EQ(Copy->GetLockDepth(), 0U);
    const GC::LockDepthScope Lock(&Copy);
    EXPECT_EQ(Copy->GetLockDepth(), 1U);
  }

  // A second attach succeeds, and the library stays in the process.
  {
    EXPECT_EQ(Copy->Attach(Envelope), kSuccess);
    EXPECT_EQ(Copy->GetBoundState(), Envelope);
    EXPECT_TRUE(Copy.staysAfterUnload());
  }
}

TEST(RuntimeAttachTest, AttachedCopySharesInvocations) {
  // Test the invocations of the host and of an attached copy on one thread. The
  // outer entry is one of the host and then one of the copy.
  //
  //   1.  An entry in an entry of the other runtime is on the same list.
  //   2.  A fault in one runtime that skips an entry of the other one ends the
  //       invocation of the entry. The skipped runtime has no other invocation.
  //   3.  The same fault inside of an outer entry of the skipped runtime. A
  //       cancel of the outer entry then still ends it.
  constexpr auto kInterrupted =
      static_cast<uint32_t>(ErrCode::Value::Interrupted);
  constexpr auto kOutOfBounds =
      static_cast<uint32_t>(ErrCode::Value::MemoryOutOfBounds);
  RUNTIME_COPY(Copy);
  ASSERT_EQ(Copy->Attach(getEnvelope()), kSuccess);
  const RuntimeOps &Attached = *Copy.operator->();
  const auto GetInnermost = [&Attached] {
    const auto *Head = Main.GetInvocation();
    EXPECT_EQ(Attached.GetInvocation(), Head);
    return Head;
  };

  for (const bool IsHostOuter : {true, false}) {
    SCOPED_TRACE(IsHostOuter);
    const RuntimeOps &Outer = IsHostOuter ? Main : Attached;
    const RuntimeOps &Inner = IsHostOuter ? Attached : Main;
    const GuestPtr OuterGuest(Outer.NewGuest(), Outer.DeleteGuest);
    const GuestPtr InnerGuest(Inner.NewGuest(), Inner.DeleteGuest);
    const GuestPtr SkippedGuest(Outer.NewGuest(), Outer.DeleteGuest);
    ASSERT_TRUE(OuterGuest && InnerGuest && SkippedGuest);

    // An entry in an entry of the other runtime is on the same list.
    {
      uint32_t Checks = 0;
      const Executor::Invocation *Head = nullptr;
      auto InInner = [&] {
        const auto *Nested = GetInnermost();
        ASSERT_NE(Nested, nullptr);
        EXPECT_EQ(Nested->Outer, Head);
        ++Checks;
      };
      auto InOuter = [&] {
        Head = GetInnermost();
        ASSERT_NE(Head, nullptr);
        EXPECT_EQ(Head->Outer, nullptr);
        EXPECT_EQ(Inner.RunGuest(InnerGuest.get(), makeCallback(InInner),
                                 makeCallback(InInner)),
                  0U);
        EXPECT_EQ(GetInnermost(), Head);
      };
      auto AfterInner = [&] { ++Checks; };
      EXPECT_EQ(Outer.RunGuest(OuterGuest.get(), makeCallback(InOuter),
                               makeCallback(AfterInner)),
                0U);
      EXPECT_EQ(Checks, 3U);
      EXPECT_EQ(GetInnermost(), nullptr);
    }

    // A fault in one runtime that skips an entry of the other one ends the
    // invocation of the entry. The skipped runtime has no other invocation.
    const LeakScope Leaks;
    uint32_t Skips = 0;
    auto InSkipped = [&] {
      ++Skips;
      Inner.EmitFault();
    };
    auto InCompiled = [&] {
      Outer.RunGuest(SkippedGuest.get(), makeCallback(InSkipped), {});
      ADD_FAILURE() << "the fault did not skip the entry";
    };
    {
      EXPECT_EQ(Inner.RunCompiled(InnerGuest.get(), makeCallback(InCompiled)),
                kOutOfBounds);
      EXPECT_EQ(Skips, 1U);
      EXPECT_EQ(GetInnermost(), nullptr);
      EXPECT_TRUE(Outer.OutlivesStop(SkippedGuest.get()));
      EXPECT_TRUE(Inner.OutlivesStop(InnerGuest.get()));
    }

    // The same fault inside of an outer entry of the skipped runtime. A cancel
    // of the outer entry then still ends it.
    {
      bool IsContinued = false;
      auto InOuter = [&] {
        const auto *Head = GetInnermost();
        EXPECT_EQ(Inner.RunCompiled(InnerGuest.get(), makeCallback(InCompiled)),
                  kOutOfBounds);
        EXPECT_EQ(GetInnermost(), Head);
        auto *const Stop = GCAccess::getCurrentStop();
        ASSERT_NE(Stop, nullptr);
        Stop->Flag = 1;
      };
      auto AfterCancel = [&] { IsContinued = true; };
      EXPECT_EQ(Outer.RunGuest(OuterGuest.get(), makeCallback(InOuter),
                               makeCallback(AfterCancel)),
                kInterrupted);
      EXPECT_EQ(Skips, 2U);
      EXPECT_FALSE(IsContinued);
      EXPECT_EQ(GetInnermost(), nullptr);
      EXPECT_TRUE(Outer.OutlivesStop(SkippedGuest.get()));
      EXPECT_TRUE(Outer.OutlivesStop(OuterGuest.get()));
    }
  }
}

TEST(RuntimeAttachTest, AttachedCopyRacesSlots) {
  // Test that two copies store and read the same reference field. Best-effort
  // race.
  constexpr uint32_t kRounds = 2000;
  RUNTIME_COPY(Copy);
  ASSERT_EQ(Copy->Attach(getEnvelope()), kSuccess);
  const uint64_t Node = Main.NewNode(0, 0);
  ASSERT_NE(Node, 0U);
  std::atomic<uint32_t> Wrong{0};
  std::vector<std::thread> Threads;
  for (uint32_t I = 0; I < 4; ++I) {
    Threads.emplace_back([&, I] {
      const auto &Ops = I % 2 == 0 ? Main : *Copy.operator->();
      Wrong += Ops.RaceField(Node, 1 + I % 2, 2 - I % 2, kRounds);
    });
  }
  for (auto &T : Threads) {
    T.join();
  }
  EXPECT_EQ(Wrong, 0U);
}

TEST(RuntimeAttachTest, AttachRefusesOtherStage) {
  // Test an attach to the state of another stage of the collector, and to the
  // state of another ABI version.
  auto *const Stage =
      makeState(makeABIFingerprint(SharedStateStage + 1, SharedABIVersion));
  ASSERT_NE(Stage->Prefix.Fingerprint, getABIFingerprint());
  checkRefused(Stage);

  auto *const Version = makeState();
  ++Version->Prefix.Version;
  checkRefused(Version);
}

TEST(RuntimeAttachTest, AttachRefusesOtherFingerprint) {
  // Test an attach to a state whose build differs.
  //
  //   1.  The fingerprint differs.
  //   2.  Only the layout digest differs.
  //   3.  A refused copy then makes its own state.

  // The fingerprint differs.
  {
    auto *const State = makeState(getABIFingerprint() + 1);
    checkRefused(State);
  }

  // Only the layout digest differs.
  {
    RUNTIME_COPY(Copy);
    auto *const State = makeState();
    ++State->LayoutDigest;
    EXPECT_EQ(Copy->Attach(State), kPersistent);
    EXPECT_NE(Copy->GetBoundState(), State);
  }

  // A refused copy then makes its own state.
  {
    RUNTIME_COPY(Copy);
    auto *const State = makeState(getABIFingerprint() + 1);
    const auto *Own = Copy->GetBoundState();
    EXPECT_EQ(Copy->Attach(State), kPersistent);
    EXPECT_NE(Copy->GetHeap(), nullptr);
    EXPECT_NE(Copy->GetHeap(), Main.GetHeap());
    EXPECT_NE(Copy->GetTypes(), Main.GetTypes());
    EXPECT_NE(Copy->GetThread(), Main.GetThread());
    EXPECT_EQ(Copy->GetBoundState(), Own);
    EXPECT_EQ(Copy->Attach(getEnvelope()), kPersistent);
    Copy.keep();
  }
}

TEST(RuntimeAttachTest, AttachRefusesStaticCxxRuntime) {
  // Test that a copy with its own C++ runtime is refused for its allocation
  // functions alone.
#if defined(WASMEDGE_TEST_STATIC_CXX_COPY)
  RUNTIME_COPY(Copy, WASMEDGE_LIB_PREFIX
               "wasmedgePluginRuntimeCopyStatic" WASMEDGE_LIB_EXTENSION);
  const auto *Envelope = getEnvelope();
  EXPECT_EQ(Copy->GetFingerprint(), Main.GetFingerprint());
  EXPECT_NE(Copy->GetDomain(), Main.GetDomain());
  EXPECT_EQ(Copy->Attach(Envelope), kPersistent);
  EXPECT_NE(Copy->GetBoundState(), Envelope);

  RUNTIME_COPY(Shared);
  EXPECT_EQ(Shared->GetDomain(), Main.GetDomain());
#else
  GTEST_SKIP() << "this host has no static C++ runtime";
#endif
}

TEST(RuntimeAttachTest, AttachIgnoresSizedDeallocation) {
  // Test a copy that is compiled without sized deallocation, as some compiler
  // versions do by default. It has the same allocation functions.
#if defined(WASMEDGE_TEST_UNSIZED_COPY)
  RUNTIME_COPY(Copy, WASMEDGE_LIB_PREFIX
               "wasmedgePluginRuntimeCopyUnsized" WASMEDGE_LIB_EXTENSION);
  EXPECT_EQ(Copy->GetFingerprint(), Main.GetFingerprint());
  EXPECT_EQ(Copy->GetDomain(), Main.GetDomain());
  const auto *Envelope = getEnvelope();
  EXPECT_EQ(Copy->Attach(Envelope), kSuccess);
  EXPECT_EQ(Copy->GetBoundState(), Envelope);
#else
  GTEST_SKIP() << "the compiler has no option for sized deallocation";
#endif
}

TEST(RuntimeAttachTest, AttachRacesFirstUse) {
  // Test that a first use of the copy races an attach. Exactly one of them
  // decides the state of the copy. Best-effort race.
  const auto *Envelope = getEnvelope();
  auto *const Other = makeState();
  for (uint32_t Round = 0; Round < 12; ++Round) {
    SCOPED_TRACE(Round);
    RUNTIME_COPY(Copy);
    const auto *Own = Copy->GetBoundState();
    const auto GetFirst = [Round](const RuntimeOps &Ops) {
      return std::array{Ops.GetHeap, Ops.GetTypes, Ops.GetThread}[Round % 3]();
    };
    std::atomic<uint32_t> Ready{0};
    const auto Meet = [&Ready] {
      ++Ready;
      while (Ready != 2) {
      }
    };
    const void *Used = nullptr;
    const void *HostUsed = nullptr;
    uint32_t Result = kTransient;
    // The attach pins the library first, so the use waits longer each round.
    const auto Delay = std::chrono::microseconds(Round * 3);
    std::thread User([&] {
      Meet();
      const auto Start = std::chrono::steady_clock::now();
      while (std::chrono::steady_clock::now() - Start < Delay) {
      }
      Used = GetFirst(*Copy.operator->());
      HostUsed = GetFirst(Main);
    });
    std::thread Attacher([&] {
      Meet();
      Result = Copy->Attach(Envelope);
    });
    User.join();
    Attacher.join();

    const bool Attached = Result == kSuccess;
    EXPECT_TRUE(Attached || Result == kPersistent);
    EXPECT_EQ(Copy->GetBoundState(), Attached ? Envelope : Own);
    EXPECT_NE(Used, nullptr);
    EXPECT_EQ(Used == HostUsed, Attached);
    EXPECT_EQ(Copy->GetHeap() == Main.GetHeap(), Attached);
    EXPECT_EQ(Copy->GetTypes() == Main.GetTypes(), Attached);
    EXPECT_EQ(Copy->GetThread() == Main.GetThread(), Attached);
    EXPECT_EQ(Copy->Attach(Envelope), Result);
    EXPECT_EQ(Copy->Attach(Other), kPersistent);
    EXPECT_EQ(Copy->GetBoundState(), Attached ? Envelope : Own);
    Copy.keep();
  }
}

TEST(RuntimeAttachTest, FailedRepeatKeepsAttached) {
  // Test that a copy stays attached if a repeated attach to the same host
  // fails.
  //
  //   1.  A host with no heap gives a transient failure first.
  //   2.  A repeat fails at a later check.
  auto *const State = makeState();
  RUNTIME_COPY(Copy);

  // A host with no heap gives a transient failure first.
  {
    auto *Heap = State->Heap.exchange(nullptr);
    EXPECT_EQ(Copy->Attach(State), kTransient);
    EXPECT_NE(Copy->GetBoundState(), State);
    State->Heap = Heap;
    EXPECT_EQ(Copy->Attach(State), kSuccess);
    EXPECT_EQ(Copy->GetBoundState(), State);
  }

  // A repeat fails at a later check.
  {
    auto &Address = State->Domain.Address[0];
    const auto *Saved = std::exchange(Address, &Address);
    EXPECT_EQ(Copy->Attach(State), kPersistent);
    EXPECT_EQ(Copy->GetBoundState(), State);
    Address = Saved;
    EXPECT_EQ(Copy->Attach(State), kSuccess);
    EXPECT_EQ(Copy->GetBoundState(), State);
  }
}

TEST(RuntimeAttachTest, ShortEnvelopeIsRefused) {
  // Test an envelope that is shorter than the state. The attach reads only what
  // the size covers.
  //
  //   1.  Only the size and the version.
  //   2.  Only the prefix, with the fingerprint of this build.
  //   3.  No envelope.

  // Only the size and the version.
  {
    const std::unique_ptr<uint32_t[]> Words(
        new uint32_t[2]{2 * sizeof(uint32_t), SharedABIVersion});
    checkRefused(Words.get());
  }

  // Only the prefix, with the fingerprint of this build.
  {
    const auto Prefix = std::make_unique<Runtime::StatePrefix>(
        Runtime::StatePrefix{sizeof(Runtime::StatePrefix), SharedABIVersion,
                             getABIFingerprint()});
    RUNTIME_COPY(Copy);
    EXPECT_EQ(Copy->Attach(Prefix.get()), kPersistent);
    EXPECT_NE(Copy->GetBoundState(), Prefix.get());
  }

  // No envelope.
  checkRefused(nullptr);
}

TEST(RuntimeAttachTest, HeapPinsLibrary) {
  // Test that the library of a runtime stays in the process from the first use
  // of its heap. Before that, it can go. The use is on a thread that ends. A
  // live thread that has thread-local objects of a library keeps the library.
  {
    RUNTIME_COPY(Copy);
    EXPECT_NE(Copy->GetBoundState(), nullptr);
    EXPECT_EQ(Copy.staysAfterUnload(), kNeverUnloads);
  }
  {
    RUNTIME_COPY(Copy);
    std::thread([&Copy] { EXPECT_NE(Copy->GetHeap(), nullptr); }).join();
    EXPECT_TRUE(Copy.staysAfterUnload());
  }
}

TEST(RuntimeAttachTest, AttachedCopyStartsHostWorkers) {
  // Test the workers of the collector that the host shares with an attached
  // copy.
  //
  //   1.  The host starts them with the C function, or the copy starts them.
  //       Both see them.
  //   2.  At the exit, each copy has a guard for the same controller. That of
  //       the copy runs first and stops the workers, also if one of them drives
  //       a cycle.
#if !WASMEDGE_OS_WINDOWS
  for (const bool FromCopy : {true, false}) {
    SCOPED_TRACE(FromCopy);
    const auto Res = Subprocess::runChild(
        [FromCopy] {
          // It exists before the runtime, so it ends after both guards.
          static bool IsSwept = false;
          static const struct AtEnd {
            ~AtEnd() {
              if (!IsSwept || Main.HasWorkers() || Main.StartWorkers()) {
                _exit(3);
              }
            }
          } Last;
          const auto *Envelope = getEnvelope();
          RuntimeCopy Copy;
          // This runs between the two guards.
          std::atexit([] {
            if (Main.StartWorkers()) {
              _exit(4);
            }
          });
          if (!Copy || Copy->Attach(Envelope) != kSuccess) {
            return 2;
          }
          Copy.keep();
          EXPECT_FALSE(Main.HasWorkers());
          EXPECT_FALSE(Copy->HasWorkers());
          if (FromCopy) {
            EXPECT_TRUE(Copy->StartWorkers());
          }
          EXPECT_TRUE(WasmEdge_ResultOK(WasmEdge_RuntimeStartCollector()));
          EXPECT_TRUE(Main.HasWorkers());
          EXPECT_TRUE(Copy->HasWorkers());

          auto &Ctrl = *Runtime::RefHeap::getGlobal()->getController();
          static std::atomic<bool> Held{false};
          GC::Allocator::Hooks Hooks;
          Hooks.SweepPause = [&Ctrl] {
            Held = true;
            while (!Ctrl.isShutDown()) {
              std::this_thread::yield();
            }
            std::this_thread::sleep_for(5ms);
            IsSwept = true;
          };
          Ctrl.getAllocator().setHooks(std::move(Hooks));
          GCAccess::runCycleOnWorker(Ctrl);
          while (!Held) {
            std::this_thread::yield();
          }
          return 0;
        },
        60s);
    EXPECT_FALSE(Res.TimedOut);
    EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
  }
#else
  GTEST_SKIP() << "the child process needs a POSIX host";
#endif
}

TEST(RuntimeAttachTest, OldHooksAreGone) {
  // Test that the attach hooks of the earlier releases do nothing.
  auto *Heap = Runtime::RefHeap::getGlobal();
  auto *Types = &Runtime::CanonicalTypeTable::getGlobal();
  EXPECT_FALSE(wasmedge_refheap_attach(Heap, Types));

  RUNTIME_COPY(Copy);
  auto Attach =
      Copy.get<decltype(wasmedge_refheap_attach)>("wasmedge_refheap_attach");
  ASSERT_TRUE(Attach);
  EXPECT_FALSE(Attach(Heap, Types));
  EXPECT_NE(Copy->GetBoundState(), Main.GetBoundState());
  EXPECT_EQ(Copy->Attach(getEnvelope()), kSuccess);

  const auto Plugin = std::make_shared<Loader::SharedLibrary>();
  ASSERT_TRUE(Plugin->load(
      u8path("./" WASMEDGE_LIB_PREFIX
             "wasmedgePluginTestModuleCPP" WASMEDGE_LIB_EXTENSION)));
  auto Hook = Plugin->get<decltype(wasmedge_refheap_attach)>(
      "wasmedge_plugin_refheap_attach");
  ASSERT_TRUE(Hook);
  EXPECT_FALSE(Hook(Heap, Types));
}

#if !WASMEDGE_OS_WINDOWS
// The functions of test/llvm/sigactionwrap.cpp.
namespace WasmEdge::SigactionWrap {
bool isActive() noexcept;
void failNextInstall(int Signal) noexcept;
void *getInstalled(int Signal, size_t Index) noexcept;
size_t getInstalledCount(int Signal) noexcept;
} // namespace WasmEdge::SigactionWrap
#endif

namespace {

using RuntimeCopyTest::FileGuest;

// (module
//   (import "host" "call" (func $call))
//   (memory 1)
//   (func (export "oob") (result i32)
//     (i32.load (i32.const 0x7ffffff0)))
//   (func (export "trap")
//     (unreachable))
//   (func (export "call")
//     (call $call))
//   (func (export "spin")
//     (call $call)
//     (loop $l (br $l)))
//   (func (export "base") (result i32)
//     (i32.const 7)))
const std::array<Byte, 122> FaultWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x60,
    0x00, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x02, 0x0d, 0x01, 0x04, 0x68, 0x6f,
    0x73, 0x74, 0x04, 0x63, 0x61, 0x6c, 0x6c, 0x00, 0x00, 0x03, 0x06, 0x05,
    0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0x23,
    0x05, 0x03, 0x6f, 0x6f, 0x62, 0x00, 0x01, 0x04, 0x74, 0x72, 0x61, 0x70,
    0x00, 0x02, 0x04, 0x63, 0x61, 0x6c, 0x6c, 0x00, 0x03, 0x04, 0x73, 0x70,
    0x69, 0x6e, 0x00, 0x04, 0x04, 0x62, 0x61, 0x73, 0x65, 0x00, 0x05, 0x0a,
    0x25, 0x05, 0x0b, 0x00, 0x41, 0xf0, 0xff, 0xff, 0xff, 0x07, 0x28, 0x02,
    0x00, 0x0b, 0x03, 0x00, 0x00, 0x0b, 0x04, 0x00, 0x10, 0x00, 0x0b, 0x09,
    0x00, 0x10, 0x00, 0x03, 0x40, 0x0c, 0x00, 0x0b, 0x0b, 0x04, 0x00, 0x41,
    0x07, 0x0b};

constexpr uint32_t kOutOfBounds =
    static_cast<uint32_t>(ErrCode::Value::MemoryOutOfBounds);
constexpr uint32_t kUnreachable =
    static_cast<uint32_t>(ErrCode::Value::Unreachable);
#if !WASMEDGE_OS_WINDOWS
constexpr uint32_t kRefused =
    static_cast<uint32_t>(ErrCode::Value::MalformedVersion);
constexpr uint32_t kInitFailed =
    static_cast<uint32_t>(ErrCode::Value::RuntimeInitFailed);
#endif
constexpr uint32_t kInterrupted =
    static_cast<uint32_t>(ErrCode::Value::Interrupted);

/// `FaultWasm` compiled to a file in the working directory.
class CompiledFile {
public:
  explicit CompiledFile(WasmEdge_CompilerOutputFormat Format) {
    static uint32_t Count = 0;
    const auto Time = std::chrono::steady_clock::now().time_since_epoch();
    const bool IsNative = Format == WasmEdge_CompilerOutputFormat_Native;
    Path = u8path("./faultfile-" + std::to_string(Time.count()) + "-" +
                  std::to_string(Count++) +
                  (IsNative ? WASMEDGE_LIB_EXTENSION : ".wasm"));
    auto *Conf = WasmEdge_ConfigureCreate();
    WasmEdge_ConfigureCompilerSetOutputFormat(Conf, Format);
    WasmEdge_ConfigureCompilerSetInterruptible(Conf, true);
    if (auto *Compiler = WasmEdge_CompilerCreate(Conf)) {
      IsValid = WasmEdge_ResultOK(WasmEdge_CompilerCompileFromBytes(
          Compiler,
          WasmEdge_BytesWrap(FaultWasm.data(),
                             static_cast<uint32_t>(FaultWasm.size())),
          Path.string().c_str()));
      WasmEdge_CompilerDelete(Compiler);
    }
    WasmEdge_ConfigureDelete(Conf);
  }
  ~CompiledFile() {
    std::error_code Error;
    std::filesystem::remove(Path, Error);
  }
  CompiledFile(const CompiledFile &) = delete;
  CompiledFile &operator=(const CompiledFile &) = delete;

  explicit operator bool() const noexcept { return IsValid; }
  std::string get() const { return Path.string(); }

private:
  std::filesystem::path Path;
  bool IsValid = false;
};

/// Whether this build compiles Wasm to native code.
bool hasCompiler() {
  auto *Conf = WasmEdge_ConfigureCreate();
  auto *Compiler = WasmEdge_CompilerCreate(Conf);
  WasmEdge_CompilerDelete(Compiler);
  WasmEdge_ConfigureDelete(Conf);
  return Compiler != nullptr;
}

using FilePtr = std::unique_ptr<FileGuest, void (*)(FileGuest *)>;

/// An instance of `File` in the copy of `Ops`. Sets `Error` to the error of the
/// load, or 0.
FilePtr newFile(const RuntimeOps &Ops, const CompiledFile &File,
                Callback Call = {}, uint32_t *Error = nullptr) {
  uint32_t Code = 0;
  auto *F = Ops.NewFileGuest(File.get().c_str(), Call, &Code);
  if (Error != nullptr) {
    *Error = Code;
  }
  return FilePtr(F, Ops.DeleteFileGuest);
}

/// The error of a call of the export `Name` of `F`, or 0.
uint32_t runIn(const RuntimeOps &Ops, FileGuest *F, const char *Name) {
  return Ops.InvokeFunc(F, Ops.FindFunc(F, Name));
}

#if !WASMEDGE_OS_WINDOWS

const size_t PageSize = static_cast<size_t>(::sysconf(_SC_PAGESIZE));

std::atomic<uint32_t> TestFaults{0};
std::atomic<uintptr_t> TestAddress{0};
int BusFile = -1;

// The action of the test before the runtime: count the fault, and make the
// access succeed by opening its page, or by growing its file if the signal is
// SIGBUS and the test has a file.
void openPage(int Signal, siginfo_t *Info, void *) {
  TestFaults.fetch_add(1);
  const auto Address = reinterpret_cast<uintptr_t>(Info->si_addr);
  TestAddress = Address;
  if (Signal == SIGBUS && BusFile != -1) {
    [[maybe_unused]] const int Res =
        ::ftruncate(BusFile, static_cast<off_t>(PageSize));
  } else {
    ::mprotect(reinterpret_cast<void *>(Address & ~(PageSize - 1)), PageSize,
               PROT_READ);
  }
}

// Install the action of the test after LLVM compiles code, because LLVM can
// install its own handler then, which puts back the actions before it.
void setAction(int Signal) {
  struct sigaction Action{};
  Action.sa_sigaction = openPage;
  Action.sa_flags = SA_SIGINFO;
  sigemptyset(&Action.sa_mask);
  ASSERT_EQ(sigaction(Signal, &Action, nullptr), 0);
}

// The signal of an access to a page that the protection forbids.
#if WASMEDGE_OS_MACOS
constexpr int kPageSignal = SIGBUS;
#else
constexpr int kPageSignal = SIGSEGV;
#endif

// A page that faults with kPageSignal at its first read.
uintptr_t makeClosedPage() {
  void *Page =
      ::mmap(nullptr, PageSize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  EXPECT_NE(Page, MAP_FAILED);
  return reinterpret_cast<uintptr_t>(Page);
}

// A page that faults with SIGBUS at its first read.
uintptr_t makeBusPage() {
  BusFile = fileno(std::tmpfile());
  void *Page = ::mmap(nullptr, PageSize, PROT_READ, MAP_SHARED, BusFile, 0);
  EXPECT_NE(Page, MAP_FAILED);
  return reinterpret_cast<uintptr_t>(Page);
}

[[gnu::noinline]] void readByte(uintptr_t Address) {
  const volatile uint8_t Value = *reinterpret_cast<volatile uint8_t *>(Address);
  static_cast<void>(Value);
}

// Run `Body` in a new process, and expect it to end with the code 0.
// Returns the output of the process.
std::string expectChild(const std::function<void()> &Body) {
  const auto Res = Subprocess::runChild(
      [&Body] {
        Body();
        return 0;
      },
      120s);
  // In a child, the earlier calls run nothing.
  if (std::getenv("WASMEDGE_TEST_CHILD") == nullptr) {
    EXPECT_FALSE(Res.TimedOut);
    EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
  }
  return Res.Output;
}

// Whether the test binary wraps `sigaction` for the runtime.
bool canWrapSigaction() {
  struct sigaction Old{};
  sigaction(SIGURG, nullptr, &Old);
  return SigactionWrap::isActive();
}

#endif

} // namespace

TEST(RuntimeAttachTest, CopyCallsForeignImage) {
  // Test copy B that calls compiled code that the attached copy A loaded, with
  // no frame of A on the thread.
  //
  //   1.  B traps in the code through an intrinsic.
  //   2.  B traps in the code by a native memory fault.
  //   3.  B runs the code to its end.
  const CompiledFile File(WasmEdge_CompilerOutputFormat_Wasm);
  if (!File) {
    GTEST_SKIP() << "this build has no compiler";
  }
  RUNTIME_COPY(B);
  ASSERT_EQ(B->Attach(getEnvelope()), kSuccess);
  B.keep();
  const auto OfA = newFile(Main, File);
  const auto OfB = newFile(*B, File);
  ASSERT_TRUE(OfA);
  ASSERT_TRUE(OfB);

  // 1.
  EXPECT_EQ(B->InvokeFunc(OfB.get(), Main.FindFunc(OfA.get(), "trap")),
            kUnreachable);
  // 2.
  EXPECT_EQ(B->InvokeFunc(OfB.get(), Main.FindFunc(OfA.get(), "oob")),
            kOutOfBounds);
  // 3.
  EXPECT_EQ(B->InvokeFunc(OfB.get(), Main.FindFunc(OfA.get(), "base")), 0U);
}

TEST(RuntimeAttachTest, IndependentCopiesFault) {
  // Test the faults of two independent copies.
  //
  //   1.  Copy A calls a host function that enters copy B on the same thread.
  //       A guest fault in B traps in B, and the call of A returns.
  //   2.  In the same chain, a host function of B faults. B forwards it to
  //       its saved action, A does not claim it, and it reaches the action
  //       before both copies.
  //   3.  Guest faults run on the two copies at once, and each traps.
  //       Best-effort race.
#if WASMEDGE_OS_WINDOWS
  GTEST_SKIP() << "the child process needs a POSIX host";
#else
  if (!hasCompiler()) {
    GTEST_SKIP() << "this build has no compiler";
  }
  // The child makes its own file, so that it removes the file at its end.
  expectChild([] {
    const CompiledFile File(WasmEdge_CompilerOutputFormat_Wasm);
    ASSERT_TRUE(File);
    RUNTIME_COPY(B);
    B.keep();
    const uintptr_t Page = makeClosedPage();
    auto FaultInB = [Page] { readByte(Page); };
    const auto OfB = newFile(*B, File, makeCallback(FaultInB));
    ASSERT_TRUE(OfB);
    const char *Inner = "oob";
    uint32_t InnerCode = 0;
    auto EnterB = [&] { InnerCode = runIn(*B, OfB.get(), Inner); };
    const auto OfA = newFile(Main, File, makeCallback(EnterB));
    ASSERT_TRUE(OfA);
    setAction(kPageSignal);
    EXPECT_EQ(runIn(Main, OfA.get(), "base"), 0U);
    EXPECT_EQ(runIn(*B, OfB.get(), "base"), 0U);

    // 1.
    EXPECT_EQ(runIn(Main, OfA.get(), "call"), 0U);
    EXPECT_EQ(InnerCode, kOutOfBounds);
    EXPECT_EQ(TestFaults.load(), 0U);

    // 2.
    Inner = "call";
    EXPECT_EQ(runIn(Main, OfA.get(), "call"), 0U);
    EXPECT_EQ(InnerCode, 0U);
    EXPECT_EQ(TestFaults.load(), 1U);
    EXPECT_EQ(TestAddress.load(), Page);

    // 3.
    std::atomic<bool> Start{false};
    const auto Loop = [&Start](const RuntimeOps &Ops, FileGuest *F) {
      while (!Start.load()) {
      }
      uint32_t Wrong = 0;
      for (uint32_t I = 0; I < 200; ++I) {
        Wrong += runIn(Ops, F, "oob") != kOutOfBounds;
      }
      return Wrong;
    };
    uint32_t WrongA = 0, WrongB = 0;
    std::thread First([&] { WrongA = Loop(Main, OfA.get()); });
    std::thread Second([&] { WrongB = Loop(*B, OfB.get()); });
    Start = true;
    First.join();
    Second.join();
    EXPECT_EQ(WrongA, 0U);
    EXPECT_EQ(WrongB, 0U);
    EXPECT_EQ(TestFaults.load(), 1U);
  });
#endif
}

TEST(RuntimeAttachTest, LibraryBindsToOneCopy) {
  // Test copy A, its attached copy B, and an independent copy C, which load
  // one native library at once on three threads. Best-effort race.
  //
  //   1.  Either A and B admit the code and C refuses it, or C admits it and
  //       A and B refuse it, with the error of the AOT version.
  //   2.  A call in each copy that admits the code traps through an
  //       intrinsic.
  //   3.  A universal file of the same module loads in all three.
  //   4.  The message of the refusal does not ask for a new compilation.
#if WASMEDGE_OS_WINDOWS
  GTEST_SKIP() << "the child process needs a POSIX host";
#else
  if (!hasCompiler()) {
    GTEST_SKIP() << "this build has no compiler";
  }
  // The child makes its own files, so that it removes them at its end.
  const auto Output = expectChild([] {
    const CompiledFile Native(WasmEdge_CompilerOutputFormat_Native);
    const CompiledFile Universal(WasmEdge_CompilerOutputFormat_Wasm);
    ASSERT_TRUE(Native);
    ASSERT_TRUE(Universal);
    RUNTIME_COPY(B);
    ASSERT_EQ(B->Attach(getEnvelope()), kSuccess);
    B.keep();
    RUNTIME_COPY(C);
    C.keep();
    const std::array<const RuntimeOps *, 3> Copies{&Main, &*B, &*C};
    std::array<uint32_t, 3> Errors{}, Traps{};
    // The instances keep the library loaded until all threads end.
    std::vector<FilePtr> Files;
    for (size_t I = 0; I < Copies.size(); ++I) {
      Files.emplace_back(nullptr, Copies[I]->DeleteFileGuest);
    }
    std::atomic<bool> Start{false};
    std::vector<std::thread> Threads;
    for (size_t I = 0; I < Copies.size(); ++I) {
      Threads.emplace_back([&, I] {
        while (!Start.load()) {
        }
        Files[I] = newFile(*Copies[I], Native, {}, &Errors[I]);
        if (Files[I]) {
          Traps[I] = runIn(*Copies[I], Files[I].get(), "trap");
        }
      });
    }
    Start = true;
    for (auto &T : Threads) {
      T.join();
    }

    // 1.
    const bool HostAdmits = Errors[0] == 0;
    EXPECT_EQ(Errors[1] == 0, HostAdmits);
    EXPECT_EQ(Errors[2] == 0, !HostAdmits);
    // 2.
    for (size_t I = 0; I < Copies.size(); ++I) {
      EXPECT_EQ(Errors[I] == 0 ? Traps[I] : Errors[I],
                Errors[I] == 0 ? kUnreachable : kRefused)
          << I;
    }
    // 3.
    for (const auto *Ops : Copies) {
      const auto F = newFile(*Ops, Universal);
      ASSERT_TRUE(F);
      EXPECT_EQ(runIn(*Ops, F.get(), "trap"), kUnreachable);
    }
  });
  if (std::getenv("WASMEDGE_TEST_CHILD") == nullptr) {
    // 4.
    EXPECT_NE(Output.find("Another runtime copy"), std::string::npos) << Output;
    EXPECT_EQ(Output.find("Compile the file again"), std::string::npos)
        << Output;
  }
#endif
}

TEST(RuntimeAttachTest, InstallRetriesInterleave) {
  // Test two independent copies A and B whose installs interleave. The test
  // binary wraps `sigaction`.
  //
  //   1.  The install of SIGBUS fails once, so the first compiled entry of A
  //       fails.
  //   2.  B installs both signals, and then A installs SIGBUS at its retry.
  //       A logs no change of the action.
  //   3.  A guest fault in each copy traps.
  //   4.  A fault with no target reaches the action before both copies, on
  //       both signals.
  //   5.  SIGSEGV has the handler of B, and SIGBUS that of A.
#if WASMEDGE_OS_WINDOWS
  GTEST_SKIP() << "the child process needs a POSIX host";
#else
  if (!canWrapSigaction()) {
    GTEST_SKIP() << "sigaction cannot be wrapped in this build";
  }
  if (!hasCompiler()) {
    GTEST_SKIP() << "this build has no compiler";
  }
  // The child makes its own file, so that it removes the file at its end.
  expectChild([] {
    const CompiledFile File(WasmEdge_CompilerOutputFormat_Wasm);
    ASSERT_TRUE(File);
    RUNTIME_COPY(B);
    B.keep();
    const auto OfA = newFile(Main, File);
    const auto OfB = newFile(*B, File);
    ASSERT_TRUE(OfA);
    ASSERT_TRUE(OfB);
    setAction(SIGSEGV);
    setAction(SIGBUS);
    const size_t SegvBase = SigactionWrap::getInstalledCount(SIGSEGV);
    const size_t BusBase = SigactionWrap::getInstalledCount(SIGBUS);
    SigactionWrap::failNextInstall(SIGBUS);

    // 1.
    EXPECT_EQ(runIn(Main, OfA.get(), "base"), kInitFailed);

    // 2.
    EXPECT_EQ(runIn(*B, OfB.get(), "base"), 0U);
    {
      LogCapture Log;
      EXPECT_EQ(runIn(Main, OfA.get(), "base"), 0U);
      EXPECT_EQ(LogCapture::join(Log.Errors), "");
    }

    // 3.
    EXPECT_EQ(runIn(Main, OfA.get(), "oob"), kOutOfBounds);
    EXPECT_EQ(runIn(*B, OfB.get(), "oob"), kOutOfBounds);

    // 4.
    readByte(makeClosedPage());
    EXPECT_EQ(TestFaults.load(), 1U);
    readByte(makeBusPage());
    EXPECT_EQ(TestFaults.load(), 2U);

    // 5.
    ASSERT_EQ(SigactionWrap::getInstalledCount(SIGSEGV), SegvBase + 2);
    ASSERT_EQ(SigactionWrap::getInstalledCount(SIGBUS), BusBase + 2);
    void *const OfAHandler = SigactionWrap::getInstalled(SIGSEGV, SegvBase);
    void *const OfBHandler = SigactionWrap::getInstalled(SIGSEGV, SegvBase + 1);
    EXPECT_NE(OfAHandler, OfBHandler);
    EXPECT_EQ(SigactionWrap::getInstalled(SIGBUS, BusBase), OfBHandler);
    EXPECT_EQ(SigactionWrap::getInstalled(SIGBUS, BusBase + 1), OfAHandler);
    struct sigaction Segv{}, Bus{};
    ASSERT_EQ(sigaction(SIGSEGV, nullptr, &Segv), 0);
    ASSERT_EQ(sigaction(SIGBUS, nullptr, &Bus), 0);
    EXPECT_EQ(reinterpret_cast<void *>(Segv.sa_sigaction), OfBHandler);
    EXPECT_EQ(reinterpret_cast<void *>(Bus.sa_sigaction), OfAHandler);
  });
#endif
}

TEST(RuntimeAttachTest, AttachedCopiesInstallAtOnce) {
  // Test copy A and its attached copy B, which run their first compiled entry
  // at once. Best-effort race: no seam at the install.
  //
  //   1.  A guest fault in each copy traps.
  //   2.  A fault with no target reaches the action before the runtime.
  //   3.  With the wrap of `sigaction`, the runtime installed SIGSEGV once.
#if WASMEDGE_OS_WINDOWS
  GTEST_SKIP() << "the child process needs a POSIX host";
#else
  if (!hasCompiler()) {
    GTEST_SKIP() << "this build has no compiler";
  }
  // The child makes its own file, so that it removes the file at its end.
  expectChild([] {
    const CompiledFile File(WasmEdge_CompilerOutputFormat_Wasm);
    ASSERT_TRUE(File);
    RUNTIME_COPY(B);
    ASSERT_EQ(B->Attach(getEnvelope()), kSuccess);
    B.keep();
    const auto OfA = newFile(Main, File);
    const auto OfB = newFile(*B, File);
    ASSERT_TRUE(OfA);
    ASSERT_TRUE(OfB);
    setAction(kPageSignal);
    const size_t Base = SigactionWrap::getInstalledCount(SIGSEGV);
    std::atomic<bool> Start{false};
    uint32_t CodeA = 0, CodeB = 0;
    std::thread First([&] {
      while (!Start.load()) {
      }
      CodeA = runIn(Main, OfA.get(), "oob");
    });
    std::thread Second([&] {
      while (!Start.load()) {
      }
      CodeB = runIn(*B, OfB.get(), "oob");
    });
    Start = true;
    First.join();
    Second.join();

    // 1.
    EXPECT_EQ(CodeA, kOutOfBounds);
    EXPECT_EQ(CodeB, kOutOfBounds);
    // 2.
    readByte(makeClosedPage());
    EXPECT_EQ(TestFaults.load(), 1U);
    // 3.
    if (canWrapSigaction()) {
      EXPECT_EQ(SigactionWrap::getInstalledCount(SIGSEGV), Base + 1);
    }
  });
#endif
}

TEST(RuntimeAttachTest, AttachedUnwindKeepsRecords) {
  // Test an outer and a nested compiled entry that unwind with exceptions,
  // in one copy and across the host and an attached copy. The nested entry
  // ends with its exception uncaught. Then the outer one sees its own unwind
  // record with its pending exception, its own stop state, and its own shadow
  // head.
  constexpr auto kUncaught =
      static_cast<uint32_t>(ErrCode::Value::UncaughtException);
  RUNTIME_COPY(Copy);
  ASSERT_EQ(Copy->Attach(getEnvelope()), kSuccess);
  Copy.keep();
  const RuntimeOps &Attached = *Copy.operator->();
  const AST::SubType Func(AST::FunctionType({}, {}));
  Runtime::Instance::TagInstance OuterTag(AST::TagType(0, &Func), &Func);
  Runtime::Instance::TagInstance InnerTag(AST::TagType(0, &Func), &Func);
  for (const auto *Inner : {&Main, &Attached}) {
    SCOPED_TRACE(Inner == &Main ? "one copy" : "two copies");
    const GuestPtr OuterGuest(Main.NewGuest(), Main.DeleteGuest);
    const GuestPtr InnerGuest(Inner->NewGuest(), Inner->DeleteGuest);
    ASSERT_TRUE(OuterGuest && InnerGuest);
    uint32_t Checks = 0;
    auto InInner = [&] {
      auto *D = getDispatch();
      ASSERT_NE(D, nullptr);
      ASSERT_NE(D->Unwind, nullptr);
      EXPECT_EQ(D->Unwind->Tag, nullptr);
      D->Unwind->set(InnerTag, 0, {});
      ++Checks;
    };
    auto InOuter = [&] {
      auto *D = getDispatch();
      ASSERT_NE(D, nullptr);
      auto *const Unwind = D->Unwind;
      auto *const Shadow = D->Shadow;
      auto *const Stop = GCAccess::getCurrentStop();
      ASSERT_NE(Unwind, nullptr);
      ASSERT_NE(Stop, nullptr);
      Unwind->set(OuterTag, 0, {});
      EXPECT_EQ(Inner->RunCompiled(InnerGuest.get(), makeCallback(InInner)),
                kUncaught);
      EXPECT_EQ(D->Unwind, Unwind);
      EXPECT_EQ(Unwind->Tag, &OuterTag);
      EXPECT_EQ(D->Shadow, Shadow);
      EXPECT_EQ(GCAccess::getCurrentStop(), Stop);
      Unwind->clear();
      ++Checks;
    };
    EXPECT_EQ(Main.RunCompiled(OuterGuest.get(), makeCallback(InOuter)), 0U);
    EXPECT_EQ(Checks, 2U);
  }
}

TEST(RuntimeAttachTest, NestedEntryAfterPreCycle) {
  // Test a host function in a NativeScope that waits until a cycle stops at
  // PreCycle, and lets the cycle go on to its first handshake. Then it returns
  // to running, makes a struct, and writes it as its result root. It runs a
  // nested entry of an attached copy, which waits for the handshake, and waits
  // for the end of the cycle. The struct reaches the caller.
  RUNTIME_COPY(Copy);
  ASSERT_EQ(Copy->Attach(getEnvelope()), kSuccess);
  Copy.keep();
  const GuestPtr Nested(Copy->NewGuest(), Copy->DeleteGuest);
  ASSERT_TRUE(Nested);
  auto &C = *Runtime::RefHeap::getGlobal()->getController();
  for (int Run = 0; Run < 20; ++Run) {
    std::atomic<bool> AtPreCycle{false}, Released{false};
    GC::Allocator::Hooks H;
    H.PreCycle = [&] {
      AtPreCycle.store(true);
      while (!Released.load()) {
        std::this_thread::yield();
      }
    };
    C.getAllocator().setHooks(std::move(H));
    std::thread Collector;
    uint32_t Value = 0, NestedCode = 1;
    auto First = [&] {
      Collector = std::thread([&C] { EXPECT_TRUE(C.collect()); });
      while (!AtPreCycle.load()) {
        std::this_thread::yield();
      }
      Released.store(true);
    };
    auto Second = [&] {
      NestedCode = Copy->RunGuest(Nested.get(), {}, {});
      Collector.join();
    };
    EXPECT_EQ(
        Main.RunResult(makeCallback(First), 5, makeCallback(Second), &Value),
        0U);
    C.getAllocator().setHooks({});
    EXPECT_EQ(NestedCode, 0U);
    EXPECT_EQ(Value, 5U);
  }
}

TEST(RuntimeAttachTest, NestedInvokeKeepsStop) {
  // Test copy A, which calls a host function that invokes compiled code of
  // its attached copy B. That code calls a host function, which makes a
  // nested invocation of B and then stops the executor of the outer call of
  // B. After the host call, the compiled code of B loops until it sees the
  // stop, and the call of A returns.
  if (!hasCompiler()) {
    GTEST_SKIP() << "this build has no compiler";
  }
  const CompiledFile File(WasmEdge_CompilerOutputFormat_Wasm);
  ASSERT_TRUE(File);
  RUNTIME_COPY(B);
  ASSERT_EQ(B->Attach(getEnvelope()), kSuccess);
  B.keep();
  FileGuest *Spinning = nullptr;
  const auto Nested = newFile(*B, File);
  ASSERT_TRUE(Nested);
  uint32_t NestedCode = 1;
  auto StopB = [&] {
    NestedCode = runIn(*B, Nested.get(), "base");
    B->StopFileGuest(Spinning);
  };
  const auto OfB = newFile(*B, File, makeCallback(StopB));
  ASSERT_TRUE(OfB);
  Spinning = OfB.get();
  uint32_t SpinCode = 0;
  auto EnterB = [&] { SpinCode = runIn(*B, OfB.get(), "spin"); };
  const auto OfA = newFile(Main, File, makeCallback(EnterB));
  ASSERT_TRUE(OfA);

  EXPECT_EQ(runIn(Main, OfA.get(), "call"), 0U);
  EXPECT_EQ(NestedCode, 0U);
  EXPECT_EQ(SpinCode, kInterrupted);
  EXPECT_EQ(runIn(*B, OfB.get(), "base"), 0U);
}

#if WASMEDGE_OS_WINDOWS
/// Run `Body` in a new process, and give its exit code, or -1 if it still runs
/// after 30 seconds. The process runs the current test again, which calls
/// `Body` in this call and passes its result to `std::exit`.
static int runWindowsChild(const std::function<int()> &Body) {
  constexpr const char *kVar = "WASMEDGE_TEST_WINDOWS_CHILD";
  if (const char *Value = std::getenv(kVar);
      Value != nullptr && Value[0] != '\0') {
    std::exit(Body());
  }
  const auto *Info = testing::UnitTest::GetInstance()->current_test_info();
  std::array<wchar_t, 32768> Image{};
  const auto Length = winapi::GetModuleFileNameW(
      nullptr, Image.data(), static_cast<winapi::DWORD_>(Image.size()));
  const std::string Filter =
      std::string(Info->test_suite_name()) + "." + Info->name();
  // The shell removes the outer quotes.
  const std::wstring Command =
      L"\"\"" + std::wstring(Image.data(), Length) + L"\" --gtest_filter=" +
      std::wstring(Filter.begin(), Filter.end()) + L"\"";
  _putenv_s(kVar, "1");
  auto Code = std::make_shared<std::promise<int>>();
  auto Result = Code->get_future();
  std::thread([Command, Code] {
    Code->set_value(_wsystem(Command.c_str()));
  }).detach();
  const bool Ended = Result.wait_for(30s) == std::future_status::ready;
  _putenv_s(kVar, "");
  return Ended ? Result.get() : -1;
}
#endif

TEST(RuntimeAttachTest, DllExitWaitsForNothing) {
  // Test an exit on Windows while a worker of a library copy holds a cycle
  // that never ends. The guard of the library does nothing, and the process
  // exits.
#if WASMEDGE_OS_WINDOWS
  EXPECT_EQ(runWindowsChild([] {
              RuntimeCopy Copy;
              if (!Copy) {
                return 2;
              }
              Copy.keep();
              return Copy->HoldCycle() ? 0 : 3;
            }),
            0);
#else
  GTEST_SKIP() << "only the guard of a Windows library does nothing at exit";
#endif
}

TEST(RuntimeAttachTest, ExecutableGuardWaits) {
  // Test an exit on Windows while a worker of the copy in the executable holds
  // a cycle, and an attached library copy was unloaded and stays. The guard of
  // the executable aborts the cycle and waits for it, so the worker writes a
  // file after the shutdown. The guard of the library finds the shutdown done.
#if WASMEDGE_OS_WINDOWS
  const auto Marker = u8path("./runtimeattach-exit.marker");
  std::error_code Error;
  std::filesystem::remove(Marker, Error);
  EXPECT_EQ(runWindowsChild([] {
              RuntimeCopy Copy;
              if (!Copy || Copy->Attach(getEnvelope()) != kSuccess ||
                  !Copy.staysAfterUnload()) {
                return 2;
              }
              auto &C = *Runtime::RefHeap::getGlobal()->getController();
              if (!C.tryStartWorkers(true)) {
                return 3;
              }
              static std::atomic<bool> Held{false};
              GC::Allocator::Hooks H;
              H.SweepPause = [] {
                Held = true;
                auto &Ctrl = *Runtime::RefHeap::getGlobal()->getController();
                while (!Ctrl.isShutDown()) {
                  std::this_thread::yield();
                }
                std::this_thread::sleep_for(50ms);
                if (std::FILE *File =
                        std::fopen("./runtimeattach-exit.marker", "w")) {
                  std::fclose(File);
                }
              };
              C.getAllocator().setHooks(std::move(H));
              GCAccess::runCycleOnWorker(C);
              while (!Held.load()) {
                std::this_thread::yield();
              }
              return 0;
            }),
            0);
  EXPECT_TRUE(std::filesystem::exists(Marker, Error));
  std::filesystem::remove(Marker, Error);
#else
  GTEST_SKIP() << "the guard of a Windows executable is a Windows feature";
#endif
}
