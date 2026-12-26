// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "system/allocator.h"

#include "common/config.h"
#include "common/defines.h"
#include "common/errcode.h"

#if WASMEDGE_OS_WINDOWS
#include "system/winapi.h"
#else
#if defined(HAVE_MMAP)
#include <sys/mman.h>
#endif
#include <cstdlib>
#include <cstring>
#include <limits>
#endif

#include <new>

#if !WASMEDGE_OS_WINDOWS && defined(HAVE_MMAP)
#include <unistd.h>
#endif

namespace WasmEdge {

namespace {
static inline constexpr const uint64_t kPageSize = UINT64_C(65536);

#if WASMEDGE_OS_WINDOWS ||                                                     \
    (defined(HAVE_MMAP) &&                                                     \
     (defined(__x86_64__) || defined(__aarch64__) ||                           \
      (defined(__riscv) && __riscv_xlen == 64) || defined(__s390x__)))
// Only define these two constants on the supported platform to avoid
// -Wunused-const-variable error when applying -Werror.
static inline constexpr const uint64_t k4G = UINT64_C(0x100000000);
static inline constexpr const uint64_t k12G = UINT64_C(0x300000000);
// The memory starts at the 4G offset of the reserved 12G region.
static inline constexpr const uint64_t kMaxPageCount = (k12G - k4G) / kPageSize;
#endif

} // namespace

WASMEDGE_EXPORT uint8_t *Allocator::allocate(uint64_t PageCount) noexcept {
#if WASMEDGE_OS_WINDOWS
  auto Reserved = reinterpret_cast<uint8_t *>(winapi::VirtualAlloc(
      nullptr, k12G, winapi::MEM_RESERVE_, winapi::PAGE_NOACCESS_));
  if (Reserved == nullptr) {
    return nullptr;
  }
  if (PageCount == 0) {
    return Reserved + k4G;
  }
  auto Pointer = resize(Reserved + k4G, 0, PageCount);
  if (Pointer == nullptr) {
    winapi::VirtualFree(Reserved, 0, winapi::MEM_RELEASE_);
    return nullptr;
  }
  return Pointer;
#elif defined(HAVE_MMAP) &&                                                    \
    (defined(__x86_64__) || defined(__aarch64__) ||                            \
     (defined(__riscv) && __riscv_xlen == 64) || defined(__s390x__))
  auto Reserved = reinterpret_cast<uint8_t *>(
      mmap(nullptr, k12G, PROT_NONE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
  if (Reserved == MAP_FAILED) {
    return nullptr;
  }
  if (PageCount == 0) {
    return Reserved + k4G;
  }
  auto Pointer = resize(Reserved + k4G, 0, PageCount);
  if (Pointer == nullptr) {
    munmap(Reserved, k12G);
    return nullptr;
  }
  return Pointer;
#else
  if (PageCount > std::numeric_limits<size_t>::max() / kPageSize) {
    return nullptr;
  }
  auto Result = reinterpret_cast<uint8_t *>(
      std::malloc(PageCount == 0 ? 1 : kPageSize * PageCount));
  if (Result == nullptr) {
    return nullptr;
  }
  std::memset(Result, 0, kPageSize * PageCount);
  return Result;
#endif
}

WASMEDGE_EXPORT uint8_t *Allocator::resize(uint8_t *Pointer,
                                           uint64_t OldPageCount,
                                           uint64_t NewPageCount) noexcept {
  assuming(NewPageCount > OldPageCount);
#if WASMEDGE_OS_WINDOWS
  if (Pointer == nullptr || NewPageCount > kMaxPageCount) {
    return nullptr;
  }
  if (winapi::VirtualAlloc(Pointer + OldPageCount * kPageSize,
                           (NewPageCount - OldPageCount) * kPageSize,
                           winapi::MEM_COMMIT_,
                           winapi::PAGE_READWRITE_) == nullptr) {
    return nullptr;
  }
  return Pointer;
#elif defined(HAVE_MMAP) &&                                                    \
    (defined(__x86_64__) || defined(__aarch64__) ||                            \
     (defined(__riscv) && __riscv_xlen == 64) || defined(__s390x__))
  if (Pointer == nullptr || NewPageCount > kMaxPageCount) {
    return nullptr;
  }
  if (mmap(Pointer + OldPageCount * kPageSize,
           (NewPageCount - OldPageCount) * kPageSize, PROT_READ | PROT_WRITE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
    return nullptr;
  }
  return Pointer;
#else
  if (NewPageCount > std::numeric_limits<size_t>::max() / kPageSize) {
    return nullptr;
  }
  auto Result = reinterpret_cast<uint8_t *>(
      std::realloc(Pointer, NewPageCount * kPageSize));
  if (Result == nullptr) {
    return nullptr;
  }
  std::memset(Result + OldPageCount * kPageSize, 0,
              (NewPageCount - OldPageCount) * kPageSize);
  return Result;
#endif
}

WASMEDGE_EXPORT uint8_t *Allocator::shrink(uint8_t *Pointer,
                                           uint64_t OldPageCount,
                                           uint64_t NewPageCount) noexcept {
  assuming(NewPageCount < OldPageCount);
#if WASMEDGE_OS_WINDOWS
  if (!winapi::VirtualFree(Pointer + NewPageCount * kPageSize,
                           (OldPageCount - NewPageCount) * kPageSize,
                           winapi::MEM_DECOMMIT_)) {
    return nullptr;
  }
  return Pointer;
#elif defined(HAVE_MMAP) &&                                                    \
    (defined(__x86_64__) || defined(__aarch64__) ||                            \
     (defined(__riscv) && __riscv_xlen == 64) || defined(__s390x__))
  if (mmap(Pointer + NewPageCount * kPageSize,
           (OldPageCount - NewPageCount) * kPageSize, PROT_NONE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1,
           0) == MAP_FAILED) {
    return nullptr;
  }
  return Pointer;
#else
  return reinterpret_cast<uint8_t *>(
      std::realloc(Pointer, NewPageCount == 0 ? 1 : NewPageCount * kPageSize));
#endif
}

WASMEDGE_EXPORT void Allocator::release(uint8_t *Pointer, uint64_t) noexcept {
#if WASMEDGE_OS_WINDOWS
  winapi::VirtualFree(Pointer - k4G, 0, winapi::MEM_RELEASE_);
#elif defined(HAVE_MMAP) &&                                                    \
    (defined(__x86_64__) || defined(__aarch64__) ||                            \
     (defined(__riscv) && __riscv_xlen == 64) || defined(__s390x__))
  if (Pointer == nullptr) {
    return;
  }
  munmap(Pointer - k4G, k12G);
#else
  return std::free(Pointer);
#endif
}

uint8_t *Allocator::allocate_chunk(uint64_t Size) noexcept {
#if WASMEDGE_OS_WINDOWS
  if (auto Pointer = winapi::VirtualAlloc(nullptr, Size, winapi::MEM_COMMIT_,
                                          winapi::PAGE_READWRITE_);
      unlikely(Pointer == nullptr)) {
    return nullptr;
  } else {
    return reinterpret_cast<uint8_t *>(Pointer);
  }
#elif defined(HAVE_MMAP)
  if (auto Pointer = mmap(nullptr, Size, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      unlikely(Pointer == MAP_FAILED)) {
    return nullptr;
  } else {
    return reinterpret_cast<uint8_t *>(Pointer);
  }
#else
  return std::malloc(Size);
#endif
}

void Allocator::release_chunk(uint8_t *Pointer,
                              uint64_t Size [[maybe_unused]]) noexcept {
#if WASMEDGE_OS_WINDOWS
  winapi::VirtualFree(Pointer, 0, winapi::MEM_RELEASE_);
#elif defined(HAVE_MMAP)
  munmap(Pointer, Size);
#else
  return std::free(Pointer);
#endif
}

uint64_t Allocator::chunk_page_size() noexcept {
#if !WASMEDGE_OS_WINDOWS && defined(HAVE_MMAP)
  if (const long Size = sysconf(_SC_PAGESIZE); Size > 0) {
    return static_cast<uint64_t>(Size);
  }
#endif
  return UINT64_C(4096);
}

bool Allocator::set_chunk_executable(uint8_t *Pointer, uint64_t Size) noexcept {
#if WASMEDGE_OS_WINDOWS
  winapi::DWORD_ OldPerm;
  return winapi::VirtualProtect(Pointer, Size, winapi::PAGE_EXECUTE_READ_,
                                &OldPerm) != 0 &&
         winapi::FlushInstructionCache(winapi::GetCurrentProcess(), Pointer,
                                       Size) != 0;
#elif defined(HAVE_MMAP)
  if (mprotect(Pointer, Size, PROT_EXEC | PROT_READ) != 0) {
    return false;
  }
  __builtin___clear_cache(reinterpret_cast<char *>(Pointer),
                          reinterpret_cast<char *>(Pointer + Size));
  return true;
#else
  return true;
#endif
}

bool Allocator::set_chunk_readable(uint8_t *Pointer, uint64_t Size) noexcept {
#if WASMEDGE_OS_WINDOWS
  winapi::DWORD_ OldPerm;
  return winapi::VirtualProtect(Pointer, Size, winapi::PAGE_READONLY_,
                                &OldPerm) != 0;
#elif defined(HAVE_MMAP)
  return mprotect(Pointer, Size, PROT_READ) == 0;
#else
  return true;
#endif
}

bool Allocator::set_chunk_readable_writable(uint8_t *Pointer,
                                            uint64_t Size) noexcept {
#if WASMEDGE_OS_WINDOWS
  winapi::DWORD_ OldPerm;
  return winapi::VirtualProtect(Pointer, Size, winapi::PAGE_READWRITE_,
                                &OldPerm) != 0;
#elif defined(HAVE_MMAP)
  return mprotect(Pointer, Size, PROT_READ | PROT_WRITE) == 0;
#else
  return true;
#endif
}

bool Allocator::set_chunk_no_access(uint8_t *Pointer, uint64_t Size) noexcept {
#if WASMEDGE_OS_WINDOWS
  winapi::DWORD_ OldPerm;
  return winapi::VirtualProtect(Pointer, Size, winapi::PAGE_NOACCESS_,
                                &OldPerm) != 0;
#elif defined(HAVE_MMAP)
  return mprotect(Pointer, Size, PROT_NONE) == 0;
#else
  return true;
#endif
}

Allocator::ResetResult Allocator::reset_chunk(uint8_t *Pointer [[maybe_unused]],
                                              uint64_t Size
                                              [[maybe_unused]]) noexcept {
#if WASMEDGE_OS_WINDOWS
  if (!winapi::VirtualFree(Pointer, Size, winapi::MEM_DECOMMIT_)) {
    return ResetResult::Unchanged;
  }
  return recommit_chunk(Pointer, Size) ? ResetResult::Zeroed
                                       : ResetResult::Decommitted;
#elif WASMEDGE_OS_LINUX && defined(HAVE_MMAP)
  if (madvise(Pointer, Size, MADV_DONTNEED) == 0) {
    return ResetResult::Zeroed;
  }
  return ResetResult::Unchanged;
#else
  return ResetResult::Unchanged;
#endif
}

bool Allocator::recommit_chunk(uint8_t *Pointer [[maybe_unused]],
                               uint64_t Size [[maybe_unused]]) noexcept {
#if WASMEDGE_OS_WINDOWS
  return winapi::VirtualAlloc(Pointer, Size, winapi::MEM_COMMIT_,
                              winapi::PAGE_READWRITE_) != nullptr;
#else
  return false;
#endif
}

bool Allocator::tryAllocate(void (*Fn)(void *), void *Data) noexcept {
  try {
    Fn(Data);
  } catch (const std::bad_alloc &) {
    return false;
  }
  return true;
}

} // namespace WasmEdge
