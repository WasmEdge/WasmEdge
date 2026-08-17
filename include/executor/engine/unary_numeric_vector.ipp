// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/endian.h"
#include "executor/engine/simd_ops.h"
#include "executor/engine/vector_helper.h"
#include "executor/executor.h"

namespace WasmEdge {
namespace Executor {

template <typename TIn, typename TOut>
Expect<void> Executor::runExtractLaneOp(Runtime::StackManager &StackMgr,
                                        const uint8_t Index) const noexcept {
  const auto V = StackMgr.peekTop<detail::Vec<TIn>>();
  StackMgr.emplaceTop<TOut>(V[detail::lane<TIn>(Index)]);
  return {};
}

template <typename TIn, typename TOut>
Expect<void>
Executor::runSplatOp(Runtime::StackManager &StackMgr) const noexcept {
  const TOut Part = static_cast<TOut>(StackMgr.peekTop<TIn>());
  StackMgr.emplaceTop<detail::Vec<TOut>>(Part);
  return {};
}

template <typename TIn, typename TOut>
Expect<void>
Executor::runVectorExtendLowOp(Runtime::StackManager &StackMgr) const noexcept {
  static_assert(sizeof(TIn) * 2 == sizeof(TOut));
  using VTOut = detail::Vec<TOut>;
  using HVTIn = detail::Vec<TIn, VTOut::size>;
  const auto V = StackMgr.peekTop<detail::Vec<TIn>>();
  StackMgr.emplaceTop<VTOut>(VTOut(detail::lowHalf<HVTIn>(V)));
  return {};
}

template <typename TIn, typename TOut>
Expect<void> Executor::runVectorExtendHighOp(
    Runtime::StackManager &StackMgr) const noexcept {
  static_assert(sizeof(TIn) * 2 == sizeof(TOut));
  using VTOut = detail::Vec<TOut>;
  using HVTIn = detail::Vec<TIn, VTOut::size>;
  const auto V = StackMgr.peekTop<detail::Vec<TIn>>();
  StackMgr.emplaceTop<VTOut>(VTOut(detail::highHalf<HVTIn>(V)));
  return {};
}

template <typename TIn, typename TOut>
Expect<void> Executor::runVectorExtAddPairwiseOp(
    Runtime::StackManager &StackMgr) const noexcept {
  static_assert(sizeof(TIn) * 2 == sizeof(TOut));
  using VTOut = detail::Vec<TOut>;
  const int Size = static_cast<int>(sizeof(TIn) * 8);
  const auto V = StackMgr.peekTop<VTOut>();
  const auto L = V >> Size;
  const auto R = (V << Size) >> Size;
  StackMgr.emplaceTop<VTOut>(L + R);
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorAbsOp(Runtime::StackManager &StackMgr) const noexcept {
  StackMgr.emplaceTop(
      simdOps::vectorAbs<T>(StackMgr.peekTop<detail::Vec<T>>()));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorNegOp(Runtime::StackManager &StackMgr) const noexcept {
  StackMgr.emplaceTop(
      simdOps::vectorNeg<T>(StackMgr.peekTop<detail::Vec<T>>()));
  return {};
}

inline Expect<void>
Executor::runVectorPopcntOp(Runtime::StackManager &StackMgr) const noexcept {
  StackMgr.emplaceTop(simdOps::vectorPopcnt(StackMgr.peekTop<uint8x16_t>()));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorSqrtOp(Runtime::StackManager &StackMgr) const noexcept {
  StackMgr.emplaceTop(
      simdOps::vectorSqrt<T>(StackMgr.peekTop<detail::Vec<T>>()));
  return {};
}

template <typename TIn, typename TOut>
Expect<void>
Executor::runVectorTruncSatOp(Runtime::StackManager &StackMgr) const noexcept {
  static_assert((sizeof(TIn) == 4 || sizeof(TIn) == 8) && sizeof(TOut) == 4);
  using VTIn = detail::Vec<TIn>;
  using VTOut = detail::Vec<TOut>;
  const VTIn FMin(static_cast<TIn>(std::numeric_limits<TOut>::min()));
  const VTIn FMax(static_cast<TIn>(std::numeric_limits<TOut>::max()));
  const VTIn X = trunc(StackMgr.peekTop<VTIn>());
  if constexpr (sizeof(TIn) == sizeof(TOut)) {
    const VTOut IMin(std::numeric_limits<TOut>::min());
    const VTOut IMax(std::numeric_limits<TOut>::max());
    // Only lanes inside the range convert. NaN and out-of-range lanes become
    // zero first, because their float-to-integer conversion is undefined.
    VTOut Y(select((X > FMin) & (X < FMax), X, VTIn()));
    Y = select(X <= FMin, IMin, Y);
    Y = select(X >= FMax, IMax, Y);
    StackMgr.emplaceTop<VTOut>(std::move(Y));
  } else {
    using TWide = std::conditional_t<std::is_signed_v<TOut>, int64_t, uint64_t>;
    using VTWide = detail::Vec<TWide>;
    // NOLINTNEXTLINE(misc-redundant-expression): IEEE NaN check
    VTIn C = select(X == X, X, VTIn());
    C = select(C <= FMin, FMin, C);
    C = select(C >= FMax, FMax, C);
    const auto Narrow = detail::Vec<TOut, 2>(VTWide(C));
    const detail::Vec<TOut, 2> Zero{};
    StackMgr.emplaceTop<VTOut>(detail::catLowHigh(Narrow, Zero));
  }
  return {};
}

template <typename TIn, typename TOut>
Expect<void>
Executor::runVectorConvertOp(Runtime::StackManager &StackMgr) const noexcept {
  static_assert((sizeof(TIn) == 4 && (sizeof(TOut) == 4 || sizeof(TOut) == 8)));
  using VTIn = detail::Vec<TIn>;
  using VTOut = detail::Vec<TOut>;
  const auto V = StackMgr.peekTop<VTIn>();
  if constexpr (sizeof(TIn) == sizeof(TOut)) {
    StackMgr.emplaceTop<VTOut>(VTOut(V));
  } else {
    StackMgr.emplaceTop<VTOut>(VTOut(detail::lowHalf<detail::Vec<TIn, 2>>(V)));
  }
  return {};
}

inline Expect<void>
Executor::runVectorDemoteOp(Runtime::StackManager &StackMgr) const noexcept {
  using HVT = detail::Vec<float, 2>;
  StackMgr.emplaceTop<floatx4_t>(
      detail::catLowHigh(HVT(StackMgr.peekTop<doublex2_t>()), HVT{}));
  return {};
}

inline Expect<void>
Executor::runVectorPromoteOp(Runtime::StackManager &StackMgr) const noexcept {
  StackMgr.emplaceTop<doublex2_t>(doublex2_t(
      detail::lowHalf<detail::Vec<float, 2>>(StackMgr.peekTop<floatx4_t>())));
  return {};
}

inline Expect<void>
Executor::runVectorAnyTrueOp(Runtime::StackManager &StackMgr) const noexcept {
  const uint128_t Zero = 0U;
  StackMgr.emplaceTop<uint32_t>(StackMgr.peekTop<uint128_t>() != Zero);
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorAllTrueOp(Runtime::StackManager &StackMgr) const noexcept {
  using VT = detail::Vec<T>;
  StackMgr.emplaceTop<uint32_t>(all_of(StackMgr.peekTop<VT>() != VT()));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorBitMaskOp(Runtime::StackManager &StackMgr) const noexcept {
  using SVT = detail::Vec<std::make_signed_t<T>>;
  SVT V = StackMgr.peekTop<SVT>();
  if constexpr (Endian::native == Endian::big) {
    V = permute(V, [](auto I) { return SVT::size - 1 - I; });
  }
  StackMgr.emplaceTop<uint32_t>(static_cast<uint32_t>((V < SVT()).to_ullong()));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorCeilOp(Runtime::StackManager &StackMgr) const noexcept {
  StackMgr.emplaceTop(
      simdOps::vectorCeil<T>(StackMgr.peekTop<detail::Vec<T>>()));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorFloorOp(Runtime::StackManager &StackMgr) const noexcept {
  StackMgr.emplaceTop(
      simdOps::vectorFloor<T>(StackMgr.peekTop<detail::Vec<T>>()));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorTruncOp(Runtime::StackManager &StackMgr) const noexcept {
  StackMgr.emplaceTop(
      simdOps::vectorTrunc<T>(StackMgr.peekTop<detail::Vec<T>>()));
  return {};
}

template <typename T>
Expect<void>
Executor::runVectorNearestOp(Runtime::StackManager &StackMgr) const noexcept {
  StackMgr.emplaceTop(
      simdOps::vectorNearest<T>(StackMgr.peekTop<detail::Vec<T>>()));
  return {};
}

} // namespace Executor
} // namespace WasmEdge
