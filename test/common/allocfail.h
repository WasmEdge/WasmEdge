// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/common/allocfail.h - Failing allocations of tests ---===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file replaces the global `operator new` of a test binary by one that a
/// test can make fail. Only one source file of a binary can include it with the
/// operators. Each other one defines `WASMEDGE_TEST_ALLOC_FAIL_NO_OPERATORS`
/// before it includes the file.
///
//===----------------------------------------------------------------------===//
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>

// ThreadSanitizer defines these operators itself, so a program that defines
// them again does not link.
#if defined(__SANITIZE_THREAD__)
#define WASMEDGE_TEST_HAS_ALLOC_FAIL 0
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define WASMEDGE_TEST_HAS_ALLOC_FAIL 0
#endif
#endif
#ifndef WASMEDGE_TEST_HAS_ALLOC_FAIL
#define WASMEDGE_TEST_HAS_ALLOC_FAIL 1
#endif

namespace WasmEdge::AllocFail {

/// Allocations of this thread that succeed before one fails, or a negative
/// number. It is negative again after the failure.
inline thread_local int64_t Allowed = -1;
/// Size of the next allocation that fails on any thread, or 0.
inline std::atomic<std::size_t> Size{0};

} // namespace WasmEdge::AllocFail

#if WASMEDGE_TEST_HAS_ALLOC_FAIL &&                                            \
    !defined(WASMEDGE_TEST_ALLOC_FAIL_NO_OPERATORS)
#if defined(__GNUC__) && !defined(__clang__)
#define WASMEDGE_TEST_NOINLINE __attribute__((noinline))
#else
#define WASMEDGE_TEST_NOINLINE
#endif

WASMEDGE_TEST_NOINLINE void *operator new(std::size_t Size) {
  using namespace WasmEdge;
  std::size_t Wanted = Size;
  if ((AllocFail::Allowed >= 0 && AllocFail::Allowed-- == 0) ||
      (Size != 0 && AllocFail::Size.compare_exchange_strong(Wanted, 0))) {
    throw std::bad_alloc();
  }
  if (void *P = std::malloc(Size == 0 ? 1 : Size)) {
    return P;
  }
  throw std::bad_alloc();
}
WASMEDGE_TEST_NOINLINE void operator delete(void *P) noexcept { std::free(P); }
WASMEDGE_TEST_NOINLINE void operator delete(void *P, std::size_t) noexcept {
  std::free(P);
}
WASMEDGE_TEST_NOINLINE void *operator new(std::size_t Size,
                                          const std::nothrow_t &) noexcept {
  try {
    return ::operator new(Size);
  } catch (const std::bad_alloc &) {
    return nullptr;
  }
}
WASMEDGE_TEST_NOINLINE void *operator new[](std::size_t Size) {
  return ::operator new(Size);
}
WASMEDGE_TEST_NOINLINE void *
operator new[](std::size_t Size, const std::nothrow_t &Tag) noexcept {
  return ::operator new(Size, Tag);
}
WASMEDGE_TEST_NOINLINE void operator delete[](void *P) noexcept {
  std::free(P);
}
WASMEDGE_TEST_NOINLINE void operator delete[](void *P, std::size_t) noexcept {
  std::free(P);
}
#endif
