// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/executor/engine/simd_ops.h - SIMD op free templates ------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Free-function template implementations of SIMD operations. Each op returns
/// its result and does not change the values of the caller.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/nan.h"
#include "common/types.h"
#include "executor/engine/vector_helper.h"
#include "experimental/bit.hpp"
#include "experimental/simd/ext.hpp"

#include <cstdint>
#include <type_traits>

namespace WasmEdge {
namespace Executor {
namespace simdOps {

using cxx20::bit_cast;
using detail::Vec;

// ---------------------------------------------------------------------------
// Lane-wise binary arithmetic.  T is the lane element type
// (e.g. uint32_t, float, double).
// ---------------------------------------------------------------------------

template <typename T>
inline Vec<T> vectorAdd(const Vec<T> &V1, const Vec<T> &V2) noexcept {
  return V1 + V2;
}

template <typename T>
inline Vec<T> vectorSub(const Vec<T> &V1, const Vec<T> &V2) noexcept {
  return V1 - V2;
}

template <typename T>
inline Vec<T> vectorMul(const Vec<T> &V1, const Vec<T> &V2) noexcept {
  return V1 * V2;
}

template <typename T>
inline Vec<T> vectorDiv(const Vec<T> &V1, const Vec<T> &V2) noexcept {
  return V1 / V2;
}

// ---------------------------------------------------------------------------
// Lane-wise integer min/max.  Use signed T for _s ops, unsigned T for _u ops.
// ---------------------------------------------------------------------------

template <typename T>
inline Vec<T> vectorMin(const Vec<T> &V1, const Vec<T> &V2) noexcept {
  return select(V1 > V2, V2, V1);
}

template <typename T>
inline Vec<T> vectorMax(const Vec<T> &V1, const Vec<T> &V2) noexcept {
  return select(V2 > V1, V2, V1);
}

// ---------------------------------------------------------------------------
// Float min/max with NaN propagation.
//
//   fmin:  R = bits(A) | bits(B)    // merge NaN payloads
//          if A < B: R = A
//          if A > B: R = B
//          if A is NaN: R = A with the quiet bit set
//          if B is NaN: R = B with the quiet bit set
//   fmax:  same but & instead of |, and reversed comparisons.
// ---------------------------------------------------------------------------

/// V with the most significant payload bit set, so a NaN lane becomes an
/// arithmetic NaN.
template <typename T> inline Vec<T> setQuietBit(const Vec<T> &V) noexcept {
  using UV = Vec<FloatBits<T>>;
  return bit_cast<Vec<T>>(bit_cast<UV>(V) | UV(QuietBit<T>));
}

template <typename T>
inline Vec<T> vectorFMin(const Vec<T> &A, const Vec<T> &B) noexcept {
  static_assert(std::is_floating_point_v<T>);
  using UV = Vec<FloatBits<T>>;
  auto R = bit_cast<Vec<T>>(bit_cast<UV>(A) | bit_cast<UV>(B));
  R = select(A < B, A, R);
  R = select(A > B, B, R);
  // NOLINTBEGIN(misc-redundant-expression): IEEE NaN checks on vector lanes
  R = select(A == A, R, setQuietBit<T>(A));
  R = select(B == B, R, setQuietBit<T>(B));
  // NOLINTEND(misc-redundant-expression)
  return R;
}

template <typename T>
inline Vec<T> vectorFMax(const Vec<T> &A, const Vec<T> &B) noexcept {
  static_assert(std::is_floating_point_v<T>);
  using UV = Vec<FloatBits<T>>;
  auto R = bit_cast<Vec<T>>(bit_cast<UV>(A) & bit_cast<UV>(B));
  R = select(A < B, B, R);
  R = select(A > B, A, R);
  // NOLINTBEGIN(misc-redundant-expression): IEEE NaN checks on vector lanes
  R = select(A == A, R, setQuietBit<T>(A));
  R = select(B == B, R, setQuietBit<T>(B));
  // NOLINTEND(misc-redundant-expression)
  return R;
}

// ---------------------------------------------------------------------------
// Lane-wise unary operations.
// ---------------------------------------------------------------------------

template <typename T> inline Vec<T> vectorNeg(const Vec<T> &V) noexcept {
  return -V;
}

/// Integer and float abs.
/// Float: clears sign bit via integer mask.
/// Integer: select(x > 0, x, -x) — wraps at INT_MIN per Wasm spec.
template <typename T> inline Vec<T> vectorAbs(const Vec<T> &V) noexcept {
  if constexpr (std::is_floating_point_v<T>) {
    using U = FloatBits<T>;
    const Vec<U> Mask(static_cast<U>(~(U(1) << (sizeof(U) * 8 - 1))));
    return bit_cast<Vec<T>>(bit_cast<Vec<U>>(V) & Mask);
  } else {
    return select(V > Vec<T>(), V, -V);
  }
}

template <typename T> inline Vec<T> vectorSqrt(const Vec<T> &V) noexcept {
  static_assert(std::is_floating_point_v<T>);
  return sqrt(V);
}

template <typename T> inline Vec<T> vectorCeil(const Vec<T> &V) noexcept {
  static_assert(std::is_floating_point_v<T>);
  return ceil(V);
}

template <typename T> inline Vec<T> vectorFloor(const Vec<T> &V) noexcept {
  static_assert(std::is_floating_point_v<T>);
  return floor(V);
}

template <typename T> inline Vec<T> vectorTrunc(const Vec<T> &V) noexcept {
  static_assert(std::is_floating_point_v<T>);
  return trunc(V);
}

/// Per-lane roundeven (ties-to-even rounding).
template <typename T> inline Vec<T> vectorNearest(const Vec<T> &V) noexcept {
  static_assert(std::is_floating_point_v<T>);
  return cxx26::simd_ext::roundeven(V);
}

/// i8x16.swizzle — an index of 16 or more selects zero.
inline Vec<uint8_t> vectorSwizzle(const Vec<uint8_t> &Vector,
                                  Vec<uint8_t> Index) noexcept {
  using V = Vec<uint8_t>;
  if constexpr (Endian::native == Endian::big) {
    Index = uint8_t{15} - Index;
  }
  return select(Index >= uint8_t{16}, V(),
                permute(Vector, Index & uint8_t{15}));
}

/// i8x16.popcnt — per-byte Hamming weight via SWAR.
inline Vec<uint8_t> vectorPopcnt(Vec<uint8_t> Result) noexcept {
  Result -= (Result >> 1) & uint8_t{0x55};
  Result = (Result & uint8_t{0x33}) + ((Result >> 2) & uint8_t{0x33});
  Result += Result >> 4;
  Result &= uint8_t{0x0f};
  return Result;
}

} // namespace simdOps
} // namespace Executor
} // namespace WasmEdge
