// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "common/defines.h"

#include <llvm/Config/llvm-config.h>
#include <llvm/Support/Error.h>

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace llvm::orc {
class LLJIT;
} // namespace llvm::orc

namespace WasmEdge::LLVM {

constexpr bool jitDebuggerSupported() noexcept {
  return !WASMEDGE_OS_WINDOWS &&
         !(WASMEDGE_OS_MACOS && LLVM_VERSION_MAJOR < 15);
}

llvm::Error enableJITDebugger(llvm::orc::LLJIT &J);

#if LLVM_VERSION_MAJOR < 11
void releaseJITDebugger(const llvm::orc::LLJIT &J);
#endif

#if LLVM_VERSION_MAJOR < 15 || WASMEDGE_OS_WINDOWS
#else
uint64_t reserveJITDebugEntry();

/// Skips an ID that was already removed.
void addJITDebugEntry(uint64_t Id, uint64_t Start, uint64_t Size);

/// Also cancels pending IDs.
void removeJITDebugEntries(const std::vector<uint64_t> &Ids);

/// Reserved IDs without a debug object.
size_t pendingJITDebugEntries();

#if LLVM_VERSION_MAJOR < 22
#else
size_t retainedJITDebugObjects();
#endif
#endif

size_t countJITDebugObjects() noexcept;

/// Entry IDs and debug objects by resource key.
class DebugObjectOwners {
public:
  void add(uintptr_t Key, const std::vector<uint64_t> &Ids);
  std::vector<uint64_t> take(uintptr_t Key);
  void transfer(uintptr_t DstKey, uintptr_t SrcKey);
  std::vector<uint64_t> takeAll();

private:
  std::mutex Mutex;
  std::unordered_map<uintptr_t, std::vector<uint64_t>> Owned;
};

} // namespace WasmEdge::LLVM
