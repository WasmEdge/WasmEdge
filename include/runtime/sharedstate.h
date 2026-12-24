// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/runtime/sharedstate.h - State that copies share ----------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the state that every copy of the runtime in a process
/// shares, and the attach of a copy to the state of another one.
///
/// A runtime copy is a separately linked copy of the runtime code, such as the
/// shared library or a static runtime in a plugin. Copies that exchange runtime
/// objects use one state. A copy makes its own state at its first use, unless
/// it attached to the state of another copy before.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/defines.h"
#include "common/types.h"
#include "runtime/typetable.h"
#include "system/coderange.h"
#include "system/dispatch.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>

#if defined(_MSC_VER)
#include <malloc.h>
#endif

#if !defined(_MSC_VER) && !defined(__cpp_sized_deallocation)
// The C++ runtime has both functions also if the compiler does not use them.
void operator delete(void *Ptr, std::size_t Size) noexcept;
void operator delete[](void *Ptr, std::size_t Size) noexcept;
#endif

namespace WasmEdge {

namespace GC {
struct ThreadRecord;
} // namespace GC

/// Stage of the layout of the shared state.
inline constexpr uint32_t SharedStateStage = 1;
/// Version of what the shared classes mean. It rises with a change that the
/// layout digest cannot see.
inline constexpr uint32_t SharedABIVersion = 1;

/// Addresses of the functions that allocate and free memory. Two copies that
/// resolve the same addresses can free the memory of each other. With the
/// Microsoft C++ runtime, only the functions of the C runtime count, because
/// each image has its own `operator new`. The other entries are then null.
struct AllocationDomain {
  const void *Address[12];
};
inline bool operator==(const AllocationDomain &L,
                       const AllocationDomain &R) noexcept {
  for (size_t I = 0; I < sizeof(L.Address) / sizeof(L.Address[0]); ++I) {
    if (L.Address[I] != R.Address[I]) {
      return false;
    }
  }
  return true;
}
inline bool operator!=(const AllocationDomain &L,
                       const AllocationDomain &R) noexcept {
  return !(L == R);
}

/// The allocation domain of the including code.
#if !defined(_MSC_VER)
[[gnu::visibility("hidden")]]
#endif
inline AllocationDomain getAllocationDomain() noexcept {
  const auto Get = [](auto *Function) noexcept {
    return reinterpret_cast<const void *>(Function);
  };
#if defined(_MSC_VER)
  return {{Get(&std::malloc), Get(&std::free), Get(&::_aligned_malloc),
           Get(&::_aligned_free)}};
#else
  using Size = std::size_t;
  using Align = std::align_val_t;
  return {{
      Get(&std::malloc),
      Get(&std::free),
      Get(static_cast<void *(*)(Size)>(&::operator new)),
      Get(static_cast<void *(*)(Size)>(&::operator new[])),
      Get(static_cast<void (*)(void *)>(&::operator delete)),
      Get(static_cast<void (*)(void *)>(&::operator delete[])),
      Get(static_cast<void *(*)(Size, Align)>(&::operator new)),
      Get(static_cast<void *(*)(Size, Align)>(&::operator new[])),
      Get(static_cast<void (*)(void *, Align)>(&::operator delete)),
      Get(static_cast<void (*)(void *, Align)>(&::operator delete[])),
      Get(static_cast<void (*)(void *, Size)>(&::operator delete)),
      Get(static_cast<void (*)(void *, Size)>(&::operator delete[])),
  }};
#endif
}

namespace Runtime {

class RefHeap;

/// Start of the shared state. The offset of the size and of the version is the
/// same in every release.
struct StatePrefix {
  /// Size in bytes of the state.
  uint32_t Size;
  uint32_t Version;
  /// ABI fingerprint of the code that made the state.
  uint64_t Fingerprint;
};

/// The state that runtime copies share. Its owner never destroys it. The prefix
/// and the fields up to the allocation domain do not change.
struct SharedState {
  SharedState(uint64_t Fingerprint, uint64_t Digest,
              const AllocationDomain &Alloc,
              GC::ThreadRecord &(*GetThread)() noexcept,
              ThreadDispatch *(*GetDispatch)() noexcept,
              ThreadDispatch *(*EnterCompiled)(uint32_t *) noexcept) noexcept
      : Prefix{static_cast<uint32_t>(sizeof(SharedState)), SharedABIVersion,
               Fingerprint},
        LayoutDigest(Digest), Domain(Alloc), GetThreadRecord(GetThread),
        GetDispatch(GetDispatch), EnterCompiled(EnterCompiled) {}

  StatePrefix Prefix;
  uint64_t LayoutDigest;
  AllocationDomain Domain;
  /// Get the record of the calling thread, which the owner of the state has.
  GC::ThreadRecord &(*GetThreadRecord)() noexcept;
  /// Get the dispatch record of the calling thread, which the owner of the
  /// state has, or null.
  ThreadDispatch *(*GetDispatch)() noexcept;
  /// Prepare the calling thread for a compiled entry with the fault handlers
  /// of the owner. Returns null and writes the error code on a failure.
  ThreadDispatch *(*EnterCompiled)(uint32_t *Error) noexcept;
  /// The intrinsics table that every copy writes into the executables that it
  /// admits, or null until the first copy binds its own.
  std::atomic<const void *> Intrinsics{nullptr};
  /// The heap with its controller, or null until `RefHeap::tryGetGlobal`
  /// creates both. Does not change afterwards.
  std::atomic<RefHeap *> Heap{nullptr};
  /// Last id of a load of plug-in modules.
  std::atomic<uint64_t> LastLoadId{0};
  CanonicalTypeTable Types;
  /// The ranges of guest code.
  CodeRangeTable CodeRanges;
};

/// How a runtime copy got its state.
enum class AttachState : uint8_t {
  /// It has no state yet. Only this state allows a first attach.
  Uninitialized,
  /// It makes its own state.
  Initializing,
  /// It uses its own state.
  Own,
  /// It uses the state of another copy.
  Attached,
};

/// Result of `wasmedge_plugin_runtime_attach_v1`.
enum class AttachResult : uint32_t {
  Success,
  /// A later attach of the same copy to the same state fails as well.
  Persistent,
  /// A later attach can succeed.
  Transient,
};

/// Address of the state that this runtime copy uses: its own state before an
/// attach, and that of the host after one. Creates and changes nothing.
WASMEDGE_EXPORT const void *getBoundState() noexcept;

/// The state of this runtime copy. The first call makes the copy use its own
/// state, if it did not attach before.
WASMEDGE_EXPORT SharedState &getSharedState() noexcept;

/// The intrinsics table of the state. Binds `Own` first if the state has none.
/// `Own` can be null.
WASMEDGE_EXPORT const void *bindIntrinsics(const void *Own) noexcept;

/// Keep the image of this runtime copy in the process until it exits. Returns
/// false if that is not possible.
#if !defined(_MSC_VER)
[[gnu::visibility("hidden")]]
#endif
bool keepOwnImage() noexcept;

} // namespace Runtime
} // namespace WasmEdge

// The C API header also declares this function.
#ifndef WASMEDGE_PLUGIN_RUNTIME_ATTACH_V1
#define WASMEDGE_PLUGIN_RUNTIME_ATTACH_V1
/// Make this runtime copy use the state of another one, the host.
///
/// `Envelope` comes from `WasmEdge_RuntimeGetAttachEnvelope` of the host. The
/// call succeeds if this copy has no state yet, or attached to the same host
/// before. Any earlier use of this copy gives it a state, also the registration
/// of a type. Both copies need the same fingerprint, the same layout of the
/// shared classes, and the same allocation functions. Returns an
/// `AttachResult`. A failure changes nothing in either copy.
///
/// An attach that gets past the check of the fingerprint keeps the library with
/// this copy in the process until it exits.
extern "C" WASMEDGE_EXPORT uint32_t
wasmedge_plugin_runtime_attach_v1(const void *Envelope) noexcept;
#endif
