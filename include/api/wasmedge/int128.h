// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/int128.h - WasmEdge C API --------------------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the int128 definitions of the WasmEdge C API.
///
//===----------------------------------------------------------------------===//

#ifndef WASMEDGE_C_API_INT128_H
#define WASMEDGE_C_API_INT128_H

// The compilers on Windows do not share a 128-bit integer type, so the structs
// with the size and the alignment of that type are used there.
#if !defined(_WIN64) &&                                                        \
    (defined(__x86_64__) || defined(__aarch64__) ||                            \
     (defined(__riscv) && __riscv_xlen == 64) || defined(__s390x__))
typedef unsigned __int128 uint128_t;
typedef __int128 int128_t;
#else
#if defined(_WIN64) && defined(_MSC_VER)
#define WASMEDGE_CAPI_INT128_ALIGN __declspec(align(16))
#elif defined(_WIN64)
#define WASMEDGE_CAPI_INT128_ALIGN __attribute__((aligned(16)))
#else
#define WASMEDGE_CAPI_INT128_ALIGN
#endif
typedef struct WASMEDGE_CAPI_INT128_ALIGN uint128_t {
  uint64_t Low;
  uint64_t High;
} uint128_t;

typedef struct WASMEDGE_CAPI_INT128_ALIGN int128_t {
  uint64_t Low;
  int64_t High;
} int128_t;
#undef WASMEDGE_CAPI_INT128_ALIGN
#endif

#endif /// WASMEDGE_C_API_INT128_H
