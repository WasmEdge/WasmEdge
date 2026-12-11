// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

// AgentScale patch (M1a): 在上游 allocator 基础上增加
//   1. resize 扩容路径: 进程级 ready 块池 mremap 快路径 + MADV_POPULATE_WRITE 慢路径
//      (环境变量 AGENTSCALE_POOL=1 / AGENTSCALE_POPULATE=1 分别启用; 默认保持上游惰性提交)
//   2. Allocator::poolPrefill 补池入口 (供宿主/控制平面调用)
// 收缩路径保持上游实现 (尾部 MAP_FIXED 重映射回 PROT_NONE, 物理页立释)。

#include "system/allocator.h"

#include "common/config.h"
#include "common/defines.h"
#include "common/errcode.h"

#if WASMEDGE_OS_WINDOWS
#include "system/winapi.h"
#else
#if defined(HAVE_MMAP)
#include <sys/mman.h>
#ifndef MADV_POPULATE_WRITE
#define MADV_POPULATE_WRITE 22
#endif
#endif
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <unordered_map>
#include <vector>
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

#if defined(HAVE_MMAP) && !WASMEDGE_OS_WINDOWS
// ---- AgentScale: 进程级 ready 块池 (设计 §7.1) ----
// ready = 已 MADV_POPULATE_WRITE 预填零的块; 扩容时 mremap 整体挪入实例窗口,
// 免逐页 fault; 池空时回退慢路径 (MAP_FIXED + 可选 POPULATE)。
static bool poolEnabled() {
  static const bool Enabled = std::getenv("AGENTSCALE_POOL") != nullptr;
  return Enabled;
}
static bool populateEnabled() {
  static const bool Enabled = std::getenv("AGENTSCALE_POPULATE") != nullptr;
  return Enabled;
}
struct ReadyBlockPool {
  std::mutex Mutex;
  std::unordered_map<uint64_t, std::vector<uint8_t *>> Ready;

  void put(uint8_t *P, uint64_t Sz) {
    std::lock_guard<std::mutex> Lock(Mutex);
    Ready[Sz].push_back(P);
  }
  uint8_t *take(uint64_t Sz) {
    std::lock_guard<std::mutex> Lock(Mutex);
    auto It = Ready.find(Sz);
    if (It == Ready.end() || It->second.empty()) {
      return nullptr;
    }
    auto *P = It->second.back();
    It->second.pop_back();
    return P;
  }
};
static ReadyBlockPool &getPool() {
  static ReadyBlockPool Pool;
  return Pool;
}

// 多档 buddy 分解 (与 agentscale-core 的 CLASSES 一致)
static const uint64_t kBlockClasses[] = {
    65536, 1ULL << 20, 4ULL << 20, 16ULL << 20, 64ULL << 20};
static std::vector<uint64_t> Decompose(uint64_t Len) {
  std::vector<uint64_t> Out;
  for (int I = 4; I >= 0; I--) {
    while (Len >= kBlockClasses[I]) {
      Out.push_back(kBlockClasses[I]);
      Len -= kBlockClasses[I];
    }
  }
  if (Len > 0) {
    Out.push_back(Len);
  }
  return Out;
}

// [P, P+Len) 是否已全部驻留 (宿主前瞻预留后, guest grow 应瞬时完成)
static bool RangeResident(uint8_t *P, size_t Len) {
  size_t Pages = (Len + 4095) / 4096;
  if (Pages == 0) {
    return true;
  }
  std::vector<unsigned char> Vec(Pages, 0);
  if (::mincore(P, Len, Vec.data()) != 0) {
    return false;
  }
  for (size_t I = 0; I < Pages; I++) {
    if ((Vec[I] & 1) == 0) {
      return false;
    }
  }
  return true;
}

// 池块或现场分配+脏化, mremap 接入窗口 [Target, +BlkLen)
static bool CommitBlockFromPool(uint8_t *Target, uint64_t BlkLen) {
  if (auto *Blk = getPool().take(BlkLen)) {
    if (mremap(Blk, BlkLen, BlkLen, MREMAP_MAYMOVE | MREMAP_FIXED, Target) ==
        Target) {
      return true;
    }
    getPool().put(Blk, BlkLen); // mremap 失败, 原块未动, 归还池
  }
  // 池空兜底: MAP_FIXED 提交 + memset 脏化 (慢路径)
  if (mmap(Target, BlkLen, PROT_READ | PROT_WRITE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
    return false;
  }
  if (populateEnabled()) {
    std::memset(Target, 0, BlkLen);
  }
  return true;
}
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
  // ---- AgentScale: 扩容路径 (设计 §7 表5) ----
  // ① 前瞻预留已提交 (宿主 PoolReserve) → guest grow 瞬时完成;
  // ② 池快路径: ready 块按档位分解 mremap 接入 (<1ms 契约);
  // ③ 慢路径兜底: MAP_FIXED 提交 + memset 脏化 (~10ms/64MB 契约);
  // ④ 默认: MAP_FIXED 提交, 保持上游惰性提交行为 (供对照)。
  const auto Len =
      static_cast<size_t>((NewPageCount - OldPageCount) * kPageSize);
  uint8_t *const Target = Pointer + OldPageCount * kPageSize;
  if (RangeResident(Target, Len)) {
    return Pointer;
  }
  if (poolEnabled()) {
    uint64_t Off = 0;
    for (auto B : Decompose(Len)) {
      uint8_t *T = Target + Off;
      if (RangeResident(T, B)) {
        Off += B; // 宿主已预留/此前已提交的子块, 跳过 (不 clobber 脏页)
        continue;
      }
      if (!CommitBlockFromPool(T, B)) {
        return nullptr;
      }
      Off += B;
    }
    return Pointer;
  }
  if (mmap(Target, Len, PROT_READ | PROT_WRITE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) {
    return nullptr;
  }
  if (populateEnabled()) {
    std::memset(Target, 0, Len);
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

#if defined(HAVE_MMAP) && !WASMEDGE_OS_WINDOWS
// AgentScale: 补池入口 —— 分配一块并 memset 脏化, 放入进程级 ready 池。
// 注意必须实写脏化: MADV_POPULATE_WRITE 的干净页经 mremap 搬运后首写会
// 再缺页一次 (实测), 破坏快路径的零缺页承诺。宿主/控制平面按 EWMA(grow
// 速率) 异步调用, 摊销在工具执行路径之外。
WASMEDGE_EXPORT bool Allocator::poolPrefill(uint64_t Size) noexcept {
  auto *P = reinterpret_cast<uint8_t *>(
      mmap(nullptr, Size, PROT_READ | PROT_WRITE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
  if (P == MAP_FAILED) {
    return false;
  }
  std::memset(P, 0, Size);
  getPool().put(P, Size);
  return true;
}

// AgentScale: 宿主前瞻预留 (等价 wasmtime PoolMemory::grow_now) ——
// 把 ready 块按档位分解 mremap 接入窗口 [Base+Offset, +Len);
// 已全部驻留则跳过; 池空走慢路径兜底。guest 后续 memory.grow 覆盖该区域
// 时经 resize 的 RangeResident 检查瞬时完成。
WASMEDGE_EXPORT bool Allocator::poolReserve(uint8_t *Base, uint64_t Offset,
                                            uint64_t Len) noexcept {
  uint64_t Off = Offset;
  for (auto B : Decompose(Len)) {
    uint8_t *T = Base + Off;
    if (RangeResident(T, B)) {
      Off += B; // 已驻留子块跳过 (与 resize 语义一致)
      continue;
    }
    if (!CommitBlockFromPool(T, B)) {
      return false;
    }
    Off += B;
  }
  return true;
}

// 注: C 包装名需以 WasmEdge 开头才能通过 libwasmedge.lds 的 `WasmEdge*` 导出规则
extern "C" WASMEDGE_EXPORT bool
WasmEdge_AllocatorPoolPrefill(uint64_t Size) noexcept {
  return Allocator::poolPrefill(Size);
}

extern "C" WASMEDGE_EXPORT bool WasmEdge_AllocatorPoolReserve(
    uint8_t *Base, uint64_t Offset, uint64_t Len) noexcept {
  return Allocator::poolReserve(Base, Offset, Len);
}
#endif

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

bool Allocator::set_chunk_executable(uint8_t *Pointer, uint64_t Size) noexcept {
#if WASMEDGE_OS_WINDOWS
  winapi::DWORD_ OldPerm;
  return winapi::VirtualProtect(Pointer, Size, winapi::PAGE_EXECUTE_READ_,
                                &OldPerm) != 0;
#elif defined(HAVE_MMAP)
  return mprotect(Pointer, Size, PROT_EXEC | PROT_READ) == 0;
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

} // namespace WasmEdge
