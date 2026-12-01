// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "executor/engine/simd_ops.h"
#include "executor/engine/vector_helper.h"
#include "executor/executor.h"
#include "experimental/bit.hpp"
#include "experimental/simd/ext.hpp"

namespace WasmEdge {
namespace Executor {

template <typename TIn, typename TOut>
Expect<void> Executor::runReplaceLaneOp(Runtime::StackManager &StackMgr,
                                        const uint8_t Index) const noexcept {
  using VTOut = detail::Vec<TOut>;
  auto [Val2, Result] = StackMgr.popsPeekTop<TIn, VTOut>();
  cxx26::simd_ext::replace_lane(Result, detail::lane<TOut>(Index),
                                static_cast<TOut>(Val2));
  StackMgr.emplaceTop(std::move(Result));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorEqOp(Runtime::StackManager &StackMgr) const noexcept {
  using VT = detail::Vec<T>;
  const auto [V2, V1] = StackMgr.popsPeekTop<VT, VT>();
  StackMgr.emplaceTop(detail::maskToVec<VT>(V1 == V2));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorNeOp(Runtime::StackManager &StackMgr) const noexcept {
  using VT = detail::Vec<T>;
  const auto [V2, V1] = StackMgr.popsPeekTop<VT, VT>();
  StackMgr.emplaceTop(detail::maskToVec<VT>(V1 != V2));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorLtOp(Runtime::StackManager &StackMgr) const noexcept {
  using VT = detail::Vec<T>;
  const auto [V2, V1] = StackMgr.popsPeekTop<VT, VT>();
  StackMgr.emplaceTop(detail::maskToVec<VT>(V1 < V2));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorGtOp(Runtime::StackManager &StackMgr) const noexcept {
  using VT = detail::Vec<T>;
  const auto [V2, V1] = StackMgr.popsPeekTop<VT, VT>();
  StackMgr.emplaceTop(detail::maskToVec<VT>(V1 > V2));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorLeOp(Runtime::StackManager &StackMgr) const noexcept {
  using VT = detail::Vec<T>;
  const auto [V2, V1] = StackMgr.popsPeekTop<VT, VT>();
  StackMgr.emplaceTop(detail::maskToVec<VT>(V1 <= V2));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorGeOp(Runtime::StackManager &StackMgr) const noexcept {
  using VT = detail::Vec<T>;
  const auto [V2, V1] = StackMgr.popsPeekTop<VT, VT>();
  StackMgr.emplaceTop(detail::maskToVec<VT>(V1 >= V2));
  return {};
}

template <typename TIn, typename TOut>
Expect<void>
Executor::runVectorNarrowOp(Runtime::StackManager &StackMgr) const noexcept {
  static_assert(sizeof(TOut) * 2 == sizeof(TIn));
  static_assert(sizeof(TOut) == 1 || sizeof(TOut) == 2);
  using VTIn = detail::Vec<TIn>;
  using HVTOut = detail::Vec<TOut, VTIn::size>;

  const VTIn Min(static_cast<TIn>(std::numeric_limits<TOut>::min()));
  const VTIn Max(static_cast<TIn>(std::numeric_limits<TOut>::max()));
  const auto [V2, V1] = StackMgr.popsPeekTop<VTIn, VTIn>();
  const HVTOut HV1(detail::clamp(V1, Min, Max));
  const HVTOut HV2(detail::clamp(V2, Min, Max));
  StackMgr.emplaceTop<detail::Vec<TOut>>(detail::catLowHigh(HV1, HV2));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorShlOp(Runtime::StackManager &StackMgr) const noexcept {
  using VT = detail::Vec<T>;
  const uint32_t Mask = static_cast<uint32_t>(sizeof(T) * 8 - 1);
  const auto [Val2, V1] = StackMgr.popsPeekTop<uint32_t, VT>();
  StackMgr.emplaceTop(V1 << static_cast<int>(Val2 & Mask));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorShrOp(Runtime::StackManager &StackMgr) const noexcept {
  using VT = detail::Vec<T>;
  const uint32_t Mask = static_cast<uint32_t>(sizeof(T) * 8 - 1);
  const auto [Val2, V1] = StackMgr.popsPeekTop<uint32_t, VT>();
  StackMgr.emplaceTop(V1 >> static_cast<int>(Val2 & Mask));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorAddOp(Runtime::StackManager &StackMgr) const noexcept {
  using VT = detail::Vec<T>;
  const auto [V2, V1] = StackMgr.popsPeekTop<VT, VT>();
  StackMgr.emplaceTop(simdOps::vectorAdd<T>(V1, V2));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorAddSatOp(Runtime::StackManager &StackMgr) const noexcept {
  using U = std::make_unsigned_t<T>;
  using VT = detail::Vec<T>;
  using UVT = detail::Vec<U>;
  const auto [V2, V1] = StackMgr.popsPeekTop<UVT, UVT>();
  const UVT Result = V1 + V2;

  if constexpr (std::is_signed_v<T>) {
    const UVT Limit = (V1 >> static_cast<int>(sizeof(T) * 8 - 1)) +
                      UVT(static_cast<U>(std::numeric_limits<T>::max()));
    const VT Over = cxx20::bit_cast<VT>((V1 ^ V2) | ~(V2 ^ Result));
    StackMgr.emplaceTop<UVT>(select(Over >= VT(), Limit, Result));
  } else {
    StackMgr.emplaceTop<UVT>(Result | detail::maskToVec<UVT>(Result < V1));
  }
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorSubOp(Runtime::StackManager &StackMgr) const noexcept {
  using VT = detail::Vec<T>;
  const auto [V2, V1] = StackMgr.popsPeekTop<VT, VT>();
  StackMgr.emplaceTop(simdOps::vectorSub<T>(V1, V2));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorSubSatOp(Runtime::StackManager &StackMgr) const noexcept {
  using U = std::make_unsigned_t<T>;
  using VT = detail::Vec<T>;
  using UVT = detail::Vec<U>;
  const auto [V2, V1] = StackMgr.popsPeekTop<UVT, UVT>();
  const UVT Result = V1 - V2;

  if constexpr (std::is_signed_v<T>) {
    const UVT Limit = (V1 >> static_cast<int>(sizeof(T) * 8 - 1)) +
                      UVT(static_cast<U>(std::numeric_limits<T>::max()));
    const VT Under = cxx20::bit_cast<VT>((V1 ^ V2) & (V1 ^ Result));
    StackMgr.emplaceTop<UVT>(select(Under < VT(), Limit, Result));
  } else {
    StackMgr.emplaceTop<UVT>(Result & detail::maskToVec<UVT>(Result <= V1));
  }
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorMulOp(Runtime::StackManager &StackMgr) const noexcept {
  using VT = detail::Vec<T>;
  const auto [V2, V1] = StackMgr.popsPeekTop<VT, VT>();
  StackMgr.emplaceTop(simdOps::vectorMul<T>(V1, V2));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorDivOp(Runtime::StackManager &StackMgr) const noexcept {
  using VT = detail::Vec<T>;
  const auto [V2, V1] = StackMgr.popsPeekTop<VT, VT>();
  StackMgr.emplaceTop(simdOps::vectorDiv<T>(V1, V2));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorMAddOp(Runtime::StackManager &StackMgr) const noexcept {
  using VT = detail::Vec<T>;
  const auto [V3, V2, V1] = StackMgr.popsPeekTop<VT, VT, VT>();
  StackMgr.emplaceTop(simdOps::vectorAdd<T>(simdOps::vectorMul<T>(V1, V2), V3));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorNMAddOp(Runtime::StackManager &StackMgr) const noexcept {
  using VT = detail::Vec<T>;
  const auto [V3, V2, V1] = StackMgr.popsPeekTop<VT, VT, VT>();
  StackMgr.emplaceTop(simdOps::vectorAdd<T>(
      simdOps::vectorMul<T>(simdOps::vectorNeg<T>(V1), V2), V3));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorMinOp(Runtime::StackManager &StackMgr) const noexcept {
  using VT = detail::Vec<T>;
  const auto [V2, V1] = StackMgr.popsPeekTop<VT, VT>();
  StackMgr.emplaceTop(simdOps::vectorMin<T>(V1, V2));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorMaxOp(Runtime::StackManager &StackMgr) const noexcept {
  using VT = detail::Vec<T>;
  const auto [V2, V1] = StackMgr.popsPeekTop<VT, VT>();
  StackMgr.emplaceTop(simdOps::vectorMax<T>(V1, V2));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorFMinOp(Runtime::StackManager &StackMgr) const noexcept {
  using VT = detail::Vec<T>;
  const auto [V2, V1] = StackMgr.popsPeekTop<VT, VT>();
  StackMgr.emplaceTop(simdOps::vectorFMin<T>(V1, V2));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorFMaxOp(Runtime::StackManager &StackMgr) const noexcept {
  using VT = detail::Vec<T>;
  const auto [V2, V1] = StackMgr.popsPeekTop<VT, VT>();
  StackMgr.emplaceTop(simdOps::vectorFMax<T>(V1, V2));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorAvgrOp(Runtime::StackManager &StackMgr) const noexcept {
  static_assert(std::is_unsigned_v<T>);
  using VT = detail::Vec<T>;
  const auto [V2, V1] = StackMgr.popsPeekTop<VT, VT>();
  // Equals (A + B + 1) / 2 without overflowing the lane type.
  StackMgr.emplaceTop<VT>((V1 | V2) - ((V1 ^ V2) >> 1));
  return {};
}

template <typename TIn, typename TOut>
Expect<void>
Executor::runVectorExtMulLowOp(Runtime::StackManager &StackMgr) const noexcept {
  static_assert(sizeof(TIn) * 2 == sizeof(TOut));
  using VTIn = detail::Vec<TIn>;
  using HVTIn = detail::Vec<TIn, detail::Vec<TOut>::size>;
  using VTOut = detail::Vec<TOut>;
  const auto [V2, V1] = StackMgr.popsPeekTop<VTIn, VTIn>();
  const VTOut E1(detail::lowHalf<HVTIn>(V1));
  const VTOut E2(detail::lowHalf<HVTIn>(V2));
  StackMgr.emplaceTop<VTOut>(E1 * E2);
  return {};
}

template <typename TIn, typename TOut>
Expect<void> Executor::runVectorExtMulHighOp(
    Runtime::StackManager &StackMgr) const noexcept {
  static_assert(sizeof(TIn) * 2 == sizeof(TOut));
  using VTIn = detail::Vec<TIn>;
  using HVTIn = detail::Vec<TIn, detail::Vec<TOut>::size>;
  using VTOut = detail::Vec<TOut>;
  const auto [V2, V1] = StackMgr.popsPeekTop<VTIn, VTIn>();
  const VTOut E1(detail::highHalf<HVTIn>(V1));
  const VTOut E2(detail::highHalf<HVTIn>(V2));
  StackMgr.emplaceTop<VTOut>(E1 * E2);
  return {};
}

inline Expect<void>
Executor::runVectorQ15MulSatOp(Runtime::StackManager &StackMgr) const noexcept {
  using int32x8_t = detail::Vec<int32_t, 8>;
  const auto [V2, V1] = StackMgr.popsPeekTop<int16x8_t, int16x8_t>();
  const int32x8_t EV1(V1);
  const int32x8_t EV2(V2);
  const auto ER = (EV1 * EV2 + INT32_C(0x4000)) >> 15;
  const int32x8_t Cap(INT32_C(0x7fff));
  StackMgr.emplaceTop<int16x8_t>(int16x8_t(select(ER > Cap, Cap, ER)));
  return {};
}

template <typename T>
Expect<void> Executor::runVectorRelaxedLaneselectOp(
    Runtime::StackManager &StackMgr) const noexcept {
  using VT = detail::Vec<T>;
  const auto [C, V2, V1] = StackMgr.popsPeekTop<VT, VT, VT>();
  StackMgr.emplaceTop<VT>((V1 & C) | (V2 & ~C));
  return {};
}

inline Expect<void> Executor::runVectorRelaxedIntegerDotProductOp(
    Runtime::StackManager &StackMgr) const noexcept {
  const auto [V2, V1] = StackMgr.popsPeekTop<int16x8_t, int16x8_t>();
  const int Size = 8;

  const auto V1L = V1 >> Size;
  const auto V1R = (V1 << Size) >> Size;
  const auto V2L = V2 >> Size;
  const auto V2R = (V2 << Size) >> Size;

  StackMgr.emplaceTop<int16x8_t>(V1L * V2L + V1R * V2R);
  return {};
}

inline Expect<void> Executor::runVectorRelaxedIntegerDotProductOpAdd(
    Runtime::StackManager &StackMgr) const noexcept {
  const auto [VC, V2, V1] =
      StackMgr.popsPeekTop<int32x4_t, int16x8_t, int16x8_t>();
  const int Size = 8;

  const auto V1L = V1 >> Size;
  const auto V1R = (V1 << Size) >> Size;
  const auto V2L = V2 >> Size;
  const auto V2R = (V2 << Size) >> Size;

  const auto IM = cxx20::bit_cast<int32x4_t>(V1L * V2L + V1R * V2R);
  const int IMSize = 16;
  const auto IML = IM >> IMSize;
  const auto IMR = (IM << IMSize) >> IMSize;

  StackMgr.emplaceTop<int32x4_t>(IML + IMR + VC);
  return {};
}

} // namespace Executor
} // namespace WasmEdge
