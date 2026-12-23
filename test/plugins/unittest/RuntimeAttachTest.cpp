// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "runtimecopy.h"

#include "common/defines.h"
#include "common/filesystem.h"
#include "common/types.h"
#include "executor/executor.h"
#include "executor/producer.h"
#include "gc/controller.h"
#include "loader/shared_library.h"
#include "runtime/refheap.h"
#include "runtime/sharedstate.h"
#include "wasmedge/wasmedge.h"

#include "../../common/gcaccess.h"
#include "../../common/subprocess.h"

#if WASMEDGE_OS_WINDOWS
#include "system/winapi.h"
#else
#include <dlfcn.h>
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
#include <cstdlib>
#include <cstring>
#include <filesystem>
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
      &GC::getThreadRecord));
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

/// A copy refuses `Envelope` for good, keeps its own state, and still unloads.
void checkRefused(const void *Envelope) {
  RUNTIME_COPY(Copy);
  const auto *Own = Copy->GetBoundState();
  EXPECT_EQ(Copy->Attach(Envelope), kPersistent);
  EXPECT_EQ(Copy->GetBoundState(), Own);
  EXPECT_FALSE(Copy.staysAfterUnload());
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
      EXPECT_TRUE(Outer.IsIdle(SkippedGuest.get()));
      EXPECT_TRUE(Inner.IsIdle(InnerGuest.get()));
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
      EXPECT_TRUE(Outer.IsIdle(SkippedGuest.get()));
      EXPECT_TRUE(Outer.IsIdle(OuterGuest.get()));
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
    EXPECT_FALSE(Copy.staysAfterUnload());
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
