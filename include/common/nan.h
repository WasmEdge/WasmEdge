// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/common/nan.h - NaN helpers -------------------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains helpers for the NaN rules of the WebAssembly spec.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/enum_ast.hpp"
#include "experimental/math.hpp"

#include <cstdint>
#include <cstring>
#include <limits>
#include <type_traits>

namespace WasmEdge {

/// Unsigned integer with the same size as the floating-point type T.
template <typename T>
using FloatBits = std::conditional_t<sizeof(T) == 4, uint32_t, uint64_t>;

/// The most significant payload bit of T, which is set in a quiet NaN.
template <typename T>
inline constexpr FloatBits<T> QuietBit =
    FloatBits<T>{1} << (std::numeric_limits<T>::digits - 2);

/// Value with the most significant payload bit set when it is a NaN, which
/// makes it an arithmetic NaN. Non-NaN values are returned unchanged.
template <typename T> inline T quietNaN(T Value) noexcept {
  return cxx26::quiet_nan(Value);
}

/// The bits of the positive infinity of T: only the exponent bits are set.
template <typename T>
inline constexpr FloatBits<T> InfinityBits =
    ((FloatBits<T>{1} << (sizeof(T) * 8 - std::numeric_limits<T>::digits)) - 1)
    << (std::numeric_limits<T>::digits - 1);

/// The bits of the positive canonical NaN of T: the exponent bits and the most
/// significant payload bit are set.
template <typename T>
inline constexpr FloatBits<T> CanonicalNaNBits = InfinityBits<T> | QuietBit<T>;

/// The positive canonical NaN of T.
template <typename T> inline T canonicalNaN() noexcept {
  const FloatBits<T> Bits = CanonicalNaNBits<T>;
  T Value;
  std::memcpy(&Value, &Bits, sizeof(T));
  return Value;
}

/// The floating-point result of an instruction that generates NaNs.
enum class NaNResult : uint8_t { None, F32, F64, F32x4, F64x2 };

/// Get the result of the instructions that generate NaNs: the arithmetic,
/// rounding, promotion, and demotion instructions. The others give None.
inline constexpr NaNResult getNaNResult(OpCode Code) noexcept {
  switch (Code) {
  case OpCode::F32__add:
  case OpCode::F32__sub:
  case OpCode::F32__mul:
  case OpCode::F32__div:
  case OpCode::F32__min:
  case OpCode::F32__max:
  case OpCode::F32__sqrt:
  case OpCode::F32__ceil:
  case OpCode::F32__floor:
  case OpCode::F32__trunc:
  case OpCode::F32__nearest:
  case OpCode::F32__demote_f64:
    return NaNResult::F32;
  case OpCode::F64__add:
  case OpCode::F64__sub:
  case OpCode::F64__mul:
  case OpCode::F64__div:
  case OpCode::F64__min:
  case OpCode::F64__max:
  case OpCode::F64__sqrt:
  case OpCode::F64__ceil:
  case OpCode::F64__floor:
  case OpCode::F64__trunc:
  case OpCode::F64__nearest:
  case OpCode::F64__promote_f32:
    return NaNResult::F64;
  case OpCode::F32x4__add:
  case OpCode::F32x4__sub:
  case OpCode::F32x4__mul:
  case OpCode::F32x4__div:
  case OpCode::F32x4__min:
  case OpCode::F32x4__max:
  case OpCode::F32x4__sqrt:
  case OpCode::F32x4__ceil:
  case OpCode::F32x4__floor:
  case OpCode::F32x4__trunc:
  case OpCode::F32x4__nearest:
  case OpCode::F32x4__demote_f64x2_zero:
  case OpCode::F32x4__relaxed_madd:
  case OpCode::F32x4__relaxed_nmadd:
  case OpCode::F32x4__relaxed_min:
  case OpCode::F32x4__relaxed_max:
    return NaNResult::F32x4;
  case OpCode::F64x2__add:
  case OpCode::F64x2__sub:
  case OpCode::F64x2__mul:
  case OpCode::F64x2__div:
  case OpCode::F64x2__min:
  case OpCode::F64x2__max:
  case OpCode::F64x2__sqrt:
  case OpCode::F64x2__ceil:
  case OpCode::F64x2__floor:
  case OpCode::F64x2__trunc:
  case OpCode::F64x2__nearest:
  case OpCode::F64x2__promote_low_f32x4:
  case OpCode::F64x2__relaxed_madd:
  case OpCode::F64x2__relaxed_nmadd:
  case OpCode::F64x2__relaxed_min:
  case OpCode::F64x2__relaxed_max:
    return NaNResult::F64x2;
  default:
    return NaNResult::None;
  }
}

} // namespace WasmEdge
