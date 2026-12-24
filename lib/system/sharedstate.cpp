// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "runtime/sharedstate.h"

#include "common/abi_fingerprint.h"
#include "common/errcode.h"
#include "common/spdlog.h"
#include "gc/controller.h"
#include "runtime/refheap.h"
#include "runtime/typetable.h"

#if WASMEDGE_OS_WINDOWS
#include "system/winapi.h"
#else
#include <dlfcn.h>
#include <sys/types.h>
#include <unistd.h>
#if WASMEDGE_OS_MACOS
#include <mach-o/loader.h>
#else
#include <link.h>
#if WASMEDGE_OS_LINUX
#include <sys/auxv.h>
#endif
#endif
#endif

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>

// A program can have a second copy of the runtime, whose exported functions
// replace those of this one. So all code that names the variables below is in
// this file, and no caller can have an inline copy of the exported functions.
#if defined(_MSC_VER) && !defined(__clang__)
#define WASMEDGE_NOINLINE __declspec(noinline)
#else
#define WASMEDGE_NOINLINE [[gnu::noinline]]
#endif

namespace WasmEdge {
namespace Runtime {

namespace {

struct alignas(SharedState) StateStorage {
  unsigned char Bytes[sizeof(SharedState)];
};
StateStorage OwnStorage;

/// The state in use, or null in the state `Uninitialized`.
std::atomic<SharedState *> Bound{nullptr};
/// Guards `State`, the stores of `Bound`, and the creation of the heap.
std::mutex InitMutex;
AttachState State = AttachState::Uninitialized;

thread_local GC::ThreadRecord OwnThreadRecord;

GC::ThreadRecord &getOwnThreadRecord() noexcept { return OwnThreadRecord; }

WASMEDGE_NOINLINE SharedState &makeOwnState() noexcept {
  const std::lock_guard Lock(InitMutex);
  if (State == AttachState::Uninitialized) {
    State = AttachState::Initializing;
    auto *Own = new (OwnStorage.Bytes) SharedState(
        getABIFingerprint(), getLayoutDigest(), getAllocationDomain(),
        &getOwnThreadRecord, &Dispatch::getOwn, &Dispatch::enterOwn);
    Bound.store(Own, std::memory_order_release);
    State = AttachState::Own;
  }
  return *Bound.load(std::memory_order_relaxed);
}

/// The state in use. Makes the own state at the first use.
SharedState &getState() noexcept {
  auto *Current = Bound.load(std::memory_order_acquire);
  return likely(Current != nullptr) ? *Current : makeOwnState();
}

/// Image of this copy after the try to keep it in the process.
enum class Image : uint8_t {
  /// The library can still go.
  Unpinned,
  /// A library that stays until the process exits.
  Library,
  /// The executable, which needs no pin.
  Executable,
};

#if WASMEDGE_OS_WINDOWS
Image pinOwnLibrary() noexcept {
  winapi::HMODULE_ Handle = nullptr;
  if (!winapi::GetModuleHandleExW(
          winapi::GET_MODULE_HANDLE_EX_FLAG_PIN_ |
              winapi::GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS_,
          reinterpret_cast<winapi::LPCWSTR_>(&getOwnThreadRecord), &Handle)) {
    return Image::Unpinned;
  }
  return Handle == winapi::GetModuleHandleW(nullptr) ? Image::Executable
                                                     : Image::Library;
}
#else
/// Keep the library at `Path`, which is loaded, until the process exits.
Image pinLibrary(const char *Path) noexcept {
  return ::dlopen(Path, RTLD_LAZY | RTLD_NOLOAD | RTLD_NODELETE) != nullptr
             ? Image::Library
             : Image::Unpinned;
}

#if WASMEDGE_OS_MACOS
Image pinOwnLibrary() noexcept {
  Dl_info Info;
  if (::dladdr(reinterpret_cast<const void *>(&getOwnThreadRecord), &Info) ==
      0) {
    return Image::Unpinned;
  }
  return static_cast<const mach_header *>(Info.dli_fbase)->filetype ==
                 MH_EXECUTE
             ? Image::Executable
             : pinLibrary(Info.dli_fname);
}
#else
struct ImageSearch {
  uintptr_t Address;
  bool IsFound;
  /// Copy of the name of a library, or null for the executable.
  char *Name;
};

int findImage(dl_phdr_info *Info, size_t, void *Data) noexcept {
  auto &Search = *static_cast<ImageSearch *>(Data);
  for (size_t I = 0; I < Info->dlpi_phnum; ++I) {
    const auto &Segment = Info->dlpi_phdr[I];
    if (Segment.p_type == PT_LOAD &&
        Search.Address - (Info->dlpi_addr + Segment.p_vaddr) <
            Segment.p_memsz) {
      bool IsLibrary = Info->dlpi_name != nullptr && Info->dlpi_name[0] != '\0';
#if WASMEDGE_OS_LINUX
      // Some systems give the executable a name.
      IsLibrary = IsLibrary && reinterpret_cast<uintptr_t>(Info->dlpi_phdr) !=
                                   ::getauxval(AT_PHDR);
#endif
      Search.Name = IsLibrary ? ::strdup(Info->dlpi_name) : nullptr;
      Search.IsFound = !IsLibrary || Search.Name != nullptr;
      return 1;
    }
  }
  return 0;
}

Image pinOwnLibrary() noexcept {
  // The search holds a lock of the loader, so the pin comes after it.
  ImageSearch Search{reinterpret_cast<uintptr_t>(&getOwnThreadRecord), false,
                     nullptr};
  ::dl_iterate_phdr(findImage, &Search);
  if (Search.Name == nullptr) {
    return Search.IsFound ? Image::Executable : Image::Unpinned;
  }
  const auto Pinned = pinLibrary(Search.Name);
  std::free(Search.Name);
  return Pinned;
}
#endif
#endif

/// Shuts the collector of this copy down at the exit of the process.
class ShutdownGuard {
public:
  ShutdownGuard(GC::Controller &C, [[maybe_unused]] Image Own) noexcept
      : Ctrl(C)
#if WASMEDGE_OS_WINDOWS
        ,
        IsExecutable(Own == Image::Executable)
#else
        ,
        Process(::getpid())
#endif
  {
  }
  ~ShutdownGuard() noexcept {
    if (hasThreads()) {
      Ctrl.shutdown();
    }
  }
  ShutdownGuard(const ShutdownGuard &) = delete;
  ShutdownGuard &operator=(const ShutdownGuard &) = delete;

private:
  /// Whether the other threads of the process still exist. If not, one of them
  /// can have left a lock or a count behind.
  bool hasThreads() const noexcept {
#if WASMEDGE_OS_WINDOWS
    // A pinned library gets here only after the process ended its threads.
    return IsExecutable;
#else
    // A child after a `fork` has only one thread.
    return Process == ::getpid();
#endif
  }

  GC::Controller &Ctrl;
#if WASMEDGE_OS_WINDOWS
  const bool IsExecutable;
#else
  const pid_t Process;
#endif
};

/// Shut the collector of `Heap` down before the static objects that it uses
/// end. This copy is in the image `Own`, which stays in the process.
void armShutdownGuard(RefHeap &Heap, Image Own) noexcept {
  // The heap, its controller, and the types never end. The logger ends after
  // the guard, because it exists before.
  static_cast<void>(spdlog::default_logger_raw());
  static const ShutdownGuard Guard(*Heap.getController(), Own);
}

AttachResult attach(const void *Envelope) noexcept {
  const auto Read = [Envelope](size_t Offset, auto Value) noexcept {
    std::memcpy(&Value, static_cast<const unsigned char *>(Envelope) + Offset,
                sizeof(Value));
    return Value;
  };
  if (Envelope == nullptr ||
      Read(offsetof(StatePrefix, Size), uint32_t()) < sizeof(StatePrefix) ||
      Read(offsetof(StatePrefix, Version), uint32_t()) != SharedABIVersion ||
      Read(offsetof(StatePrefix, Fingerprint), uint64_t()) !=
          getABIFingerprint()) {
    return AttachResult::Persistent;
  }

  // The lock of the loader comes before the init mutex.
  const auto Own = pinOwnLibrary();

  const std::lock_guard Lock(InitMutex);
  const bool IsRepeated = State == AttachState::Attached &&
                          Bound.load(std::memory_order_relaxed) == Envelope;
  if (State != AttachState::Uninitialized && !IsRepeated) {
    return AttachResult::Persistent;
  }
  if (Read(offsetof(StatePrefix, Size), uint32_t()) < sizeof(SharedState)) {
    return AttachResult::Persistent;
  }
  auto *Host = static_cast<SharedState *>(const_cast<void *>(Envelope));
  if (Host->Prefix.Fingerprint != getABIFingerprint() ||
      Host->LayoutDigest != getLayoutDigest() ||
      Host->Domain != getAllocationDomain()) {
    return AttachResult::Persistent;
  }
  auto *const Heap = Host->Heap.load(std::memory_order_acquire);
  if (Own == Image::Unpinned || Heap == nullptr) {
    return AttachResult::Transient;
  }
  armShutdownGuard(*Heap, Own);
  Bound.store(Host, std::memory_order_release);
  State = AttachState::Attached;
  return AttachResult::Success;
}

} // namespace

WASMEDGE_NOINLINE const void *getBoundState() noexcept {
  const void *Current = Bound.load(std::memory_order_acquire);
  return Current != nullptr ? Current : &OwnStorage;
}

WASMEDGE_NOINLINE SharedState &getSharedState() noexcept { return getState(); }

WASMEDGE_NOINLINE const void *bindIntrinsics(const void *Own) noexcept {
  auto &Table = getState().Intrinsics;
  const void *Found = nullptr;
  if (Own != nullptr &&
      Table.compare_exchange_strong(Found, Own, std::memory_order_acq_rel,
                                    std::memory_order_acquire)) {
    return Own;
  }
  return Own != nullptr ? Found : Table.load(std::memory_order_acquire);
}

bool keepOwnImage() noexcept { return pinOwnLibrary() != Image::Unpinned; }

WASMEDGE_NOINLINE CanonicalTypeTable &CanonicalTypeTable::getGlobal() noexcept {
  return getState().Types;
}

WASMEDGE_NOINLINE RefHeap *RefHeap::getGlobal() noexcept {
  auto *Heap = getState().Heap.load(std::memory_order_acquire);
  return likely(Heap != nullptr) ? Heap : tryGetGlobal().value_or(nullptr);
}

WASMEDGE_NOINLINE Expect<RefHeap *> RefHeap::tryGetGlobal() noexcept {
  auto &Shared = getState();
  if (auto *Heap = Shared.Heap.load(std::memory_order_acquire);
      likely(Heap != nullptr)) {
    return Heap;
  }
  // The lock of the loader comes before the init mutex.
  const auto Own = pinOwnLibrary();

  const std::lock_guard Lock(InitMutex);
  if (auto *Heap = Shared.Heap.load(std::memory_order_relaxed)) {
    return Heap;
  }
  if (State != AttachState::Own || Own == Image::Unpinned) {
    return Unexpect(ErrCode::Value::RuntimeInitFailed);
  }
  EXPECTED_TRY(auto *Heap, createGlobal());
  armShutdownGuard(*Heap, Own);
  Shared.Heap.store(Heap, std::memory_order_release);
  return Heap;
}

} // namespace Runtime

WASMEDGE_NOINLINE GC::ThreadRecord &GC::getThreadRecord() noexcept {
  auto &Shared = Runtime::getState();
  return likely(Shared.GetThreadRecord == &Runtime::getOwnThreadRecord)
             ? Runtime::OwnThreadRecord
             : Shared.GetThreadRecord();
}

WASMEDGE_NOINLINE ThreadDispatch *getDispatch() noexcept {
  const auto *Shared = Runtime::Bound.load(std::memory_order_acquire);
  return likely(Shared == nullptr || Shared->GetDispatch == &Dispatch::getOwn)
             ? Dispatch::getOwn()
             : Shared->GetDispatch();
}

WASMEDGE_NOINLINE Expect<ThreadDispatch *> enterCompiled() noexcept {
  uint32_t Error = 0;
  if (auto *D = Runtime::getState().EnterCompiled(&Error); likely(D)) {
    return D;
  }
  return Unexpect(static_cast<ErrCode::Value>(Error));
}

} // namespace WasmEdge

WASMEDGE_NOINLINE uint32_t
wasmedge_plugin_runtime_attach_v1(const void *Envelope) noexcept {
  return static_cast<uint32_t>(WasmEdge::Runtime::attach(Envelope));
}
