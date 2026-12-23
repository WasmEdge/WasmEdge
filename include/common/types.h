// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/common/types.h - Types definition ------------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the enumerations of types used by the Wasm VM and type
/// recognition templates.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/enum_types.hpp"
#include "common/errcode.h"
#include "common/fmt.h"
#include "common/int128.h"
#include "common/variant.h"
#include "endian.h"
#include "experimental/bit.hpp"
#include "experimental/simd/vec.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <type_traits>

#if !defined(__GNUC__) && !defined(__clang__) && defined(_M_X64)
#include <emmintrin.h>
#endif

namespace WasmEdge {

// >>>>>>>> Type definitions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

struct LayoutDigest;

using Byte = uint8_t;

/// Round Value up to the next multiple of Alignment, a non-zero power of two.
inline constexpr uint64_t alignTo(uint64_t Value, uint32_t Alignment) noexcept {
  const uint64_t Mask = static_cast<uint64_t>(Alignment) - 1U;
  return (Value + Mask) & ~Mask;
}

/// SIMD types definition.
template <typename Ty, size_t TotalSize,
          std::enable_if_t<(TotalSize % sizeof(Ty) == 0), int> = 0>
using SIMDArray = cxx26::simd::vec<Ty, static_cast<cxx26::simd::simd_size_type>(
                                           TotalSize / sizeof(Ty))>;

using int64x2_t = SIMDArray<int64_t, 16>;
using uint64x2_t = SIMDArray<uint64_t, 16>;
using int32x4_t = SIMDArray<int32_t, 16>;
using uint32x4_t = SIMDArray<uint32_t, 16>;
using int16x8_t = SIMDArray<int16_t, 16>;
using uint16x8_t = SIMDArray<uint16_t, 16>;
using int8x16_t = SIMDArray<int8_t, 16>;
using uint8x16_t = SIMDArray<uint8_t, 16>;
using doublex2_t = SIMDArray<double, 16>;
using floatx4_t = SIMDArray<float, 16>;

/// 128-bit AOT boundary type, independent of the cxx26::simd backend.
#if defined(__GNUC__) || defined(__clang__)
// Matches the LLVM <2 x i64> return on x86-64, AArch64 and RV64 without V.
using RawV128 [[gnu::vector_size(16)]] = uint64_t;
#elif defined(_M_X64)
using RawV128 = __m128i;
#else
// The aggregate return can differ from the LLVM vector return.
using RawV128 = std::array<uint64_t, 2>;
#endif

namespace detail {
template <typename V> constexpr bool isV128Layout() noexcept {
  return sizeof(V) == 16 && alignof(V) == 16 &&
         std::is_trivially_copyable_v<V> &&
         std::is_trivially_default_constructible_v<V>;
}
template <typename... V> constexpr bool allV128Layout() noexcept {
  return (isV128Layout<V>() && ...);
}
} // namespace detail
static_assert(detail::allV128Layout<
              int64x2_t, uint64x2_t, int32x4_t, uint32x4_t, int16x8_t,
              uint16x8_t, int8x16_t, uint8x16_t, doublex2_t, floatx4_t>());
static_assert(sizeof(RawV128) == 16);

/// Address type enumeration class.
enum class AddressType : uint8_t { I32, I64 };

// The bit pattern of the value types:
// -----------------------------------------------------------------------------
//  byte | 0th  | 1st  |      2nd     |         3rd         |     4th ~ 7th
// ------|-------------|--------------|---------------------|-------------------
//       |             | ValTypeCode  |         For the HeapType use
//       |   0th:      | 0x7F, 0x7E,  | (Function references and GC proposal)
//       | Reserved    | 0x7D, 0x7C,  | HeapTypeCode        |
//       | (Zero)      |   (numtype)  | 0x00, 0x40,         |    Type index
//  code |             | 0x7B,        | 0x70, 0x6F,         |    (uint32_t)
//       |             |   (vectype)  | (func-ref proposal) |
//       |   1st:      | 0x78, 0x77,  | 0x73, 0x72, 0x71,   |
//       | Reserved    | (packedtype) | 0x6E, 0x6D, 0x6C,   |
//       | (Zero)      | 0x64, 0x63   | 0x6B, 0x6A,         |
//       |             |   (reftype)  |    (GC proposal)    |
//       |             |              | 0x69                |
//       |             |              | (Exception handling proposal)
// -----------------------------------------------------------------------------
// In order to compress the various value type definitions into uint64_t length,
// WasmEdge implements the ValType class for extending the value types.
// As the definitions in the typed function references and GC proposal, the
// `FuncRef` and `ExternRef` are reinterpreted as the `ref.null` types,
// respectively. Therefore, WasmEdge handles them as `ref null func` and
// `ref null extern` in the ValType classes.

/// ValType class definition.
class ValType {
public:
  // Note: The padding bytes are reserved and should not be written.
  ValType() noexcept = default;
  // General constructors for initializing data.
  ValType(TypeCode C, TypeCode HT, uint32_t I) noexcept {
    Inner.Data.Padding = 0;
    Inner.Data.Code = C;
    Inner.Data.HTCode = HT;
    Inner.Data.Idx = I;
  }
  ValType(const std::array<uint8_t, 8> R) noexcept {
    std::copy_n(R.cbegin(), 8, Inner.Raw);
  }
  // Constructor for the value type codes without heap type immediates.
  ValType(TypeCode C) noexcept {
    Inner.Data.Padding = 0;
    Inner.Data.Idx = 0;
    switch (C) {
    case TypeCode::I32:
    case TypeCode::I64:
    case TypeCode::F32:
    case TypeCode::F64:
      // Number type
    case TypeCode::V128:
      // Vector type
    case TypeCode::I8:
    case TypeCode::I16:
      // Packed type
      Inner.Data.Code = C;
      Inner.Data.HTCode = TypeCode::Epsilon;
      break;
    case TypeCode::NullExnRef:
    case TypeCode::NullFuncRef:
    case TypeCode::NullExternRef:
    case TypeCode::NullRef:
    case TypeCode::FuncRef:
    case TypeCode::ExternRef:
    case TypeCode::AnyRef:
    case TypeCode::EqRef:
    case TypeCode::I31Ref:
    case TypeCode::StructRef:
    case TypeCode::ArrayRef:
    case TypeCode::ExnRef:
      // Abstract heap type
      Inner.Data.Code = TypeCode::RefNull;
      Inner.Data.HTCode = C;
      break;
    case TypeCode::Ref:
    case TypeCode::RefNull:
      // Reference type with heap immediates should use the constructors below.
    default:
      assumingUnreachable();
    }
  }
  // Constructor for the value type with abs heap type in reference type.
  ValType(TypeCode C, TypeCode HT) noexcept {
    Inner.Data.Padding = 0;
    Inner.Data.Code = C;
    Inner.Data.HTCode = HT;
    Inner.Data.Idx = 0;
    assuming(isAbsHeapType());
  }
  // Constructor for the value type with type index in reference type.
  ValType(TypeCode C, uint32_t I) noexcept {
    Inner.Data.Padding = 0;
    Inner.Data.Code = C;
    Inner.Data.HTCode = TypeCode::TypeIndex;
    Inner.Data.Idx = I;
    assuming(isRefType());
  }

  friend bool operator==(const ValType &LHS, const ValType &RHS) noexcept {
    return (LHS.Inner.Data.Code == RHS.Inner.Data.Code) &&
           (LHS.Inner.Data.HTCode == RHS.Inner.Data.HTCode) &&
           (LHS.Inner.Data.Idx == RHS.Inner.Data.Idx);
  }
  friend bool operator!=(const ValType &LHS, const ValType &RHS) noexcept {
    return !(LHS == RHS);
  }

  TypeCode getCode() const noexcept { return Inner.Data.Code; }
  TypeCode getHeapTypeCode() const noexcept { return Inner.Data.HTCode; }
  uint32_t getTypeIndex() const noexcept { return Inner.Data.Idx; }
  const std::array<uint8_t, 8> getRawData() const noexcept {
    std::array<uint8_t, 8> R;
    std::copy_n(Inner.Raw, 8, R.begin());
    return R;
  }

  bool isDefaultable() const noexcept {
    return Inner.Data.Code != TypeCode::Ref;
  }

  bool isNumType() const noexcept {
    switch (Inner.Data.Code) {
    case TypeCode::I32:
    case TypeCode::I64:
    case TypeCode::F32:
    case TypeCode::F64:
    case TypeCode::V128:
      return true;
    default:
      return false;
    }
  }

  bool isRefType() const noexcept {
    switch (Inner.Data.Code) {
    case TypeCode::Ref:
    case TypeCode::RefNull:
      return true;
    default:
      return false;
    }
  }

  bool isPackType() const noexcept {
    switch (Inner.Data.Code) {
    case TypeCode::I8:
    case TypeCode::I16:
      return true;
    default:
      return false;
    }
  }

  // A type index counts as a function type: only the type list can tell.
  bool isFuncRefType() const noexcept {
    return (Inner.Data.HTCode == TypeCode::FuncRef) ||
           (Inner.Data.HTCode == TypeCode::NullFuncRef) ||
           (Inner.Data.HTCode == TypeCode::TypeIndex);
  }

  bool isExternRefType() const noexcept {
    return (Inner.Data.HTCode == TypeCode::ExternRef) ||
           (Inner.Data.HTCode == TypeCode::NullExternRef);
  }

  bool isNullableRefType() const noexcept {
    return (Inner.Data.Code == TypeCode::RefNull);
  }

  bool isAbsHeapType() const noexcept {
    if (isRefType()) {
      switch (Inner.Data.HTCode) {
      case TypeCode::NullExnRef:
      case TypeCode::NullFuncRef:
      case TypeCode::NullExternRef:
      case TypeCode::NullRef:
      case TypeCode::FuncRef:
      case TypeCode::ExternRef:
      case TypeCode::AnyRef:
      case TypeCode::EqRef:
      case TypeCode::I31Ref:
      case TypeCode::StructRef:
      case TypeCode::ArrayRef:
      case TypeCode::ExnRef:
        return true;
      default:
        return false;
      }
    }
    return false;
  }

  uint32_t getBitWidth() const noexcept {
    switch (Inner.Data.Code) {
    case TypeCode::I8:
      return 8U;
    case TypeCode::I16:
      return 16U;
    case TypeCode::I32:
    case TypeCode::F32:
      return 32U;
    case TypeCode::I64:
    case TypeCode::F64:
      return 64U;
    case TypeCode::V128:
      return 128U;
    default:
      // Bit width not available for reftypes.
      assumingUnreachable();
    }
  }

  ValType getNullableRef() const noexcept {
    assuming(isRefType());
    return ValType(TypeCode::RefNull, Inner.Data.HTCode, Inner.Data.Idx);
  }
  ValType &toNullableRef() noexcept {
    assuming(isRefType());
    Inner.Data.Code = TypeCode::RefNull;
    return *this;
  }
  ValType getNonNullableRef() const noexcept {
    assuming(isRefType());
    return ValType(TypeCode::Ref, Inner.Data.HTCode, Inner.Data.Idx);
  }
  ValType &toNonNullableRef() noexcept {
    assuming(isRefType());
    Inner.Data.Code = TypeCode::Ref;
    return *this;
  }

private:
  friend struct LayoutDigest;

  union {
    // Compiled code passes a ValType to the runtime as an i64, so both need the
    // same alignment.
    uint64_t Value;
    uint8_t Raw[8];
    struct {
      uint16_t Padding;
      TypeCode Code;
      TypeCode HTCode;
      uint32_t Idx;
    } Data;
  } Inner;
};

/// BlockType definition.
class BlockType {
public:
  // Note: The BlockType should be compressed into 8 bytes to reduce the
  // instruction class size.
  enum class TypeEnum : uint8_t {
    Empty,
    ValType,
    TypeIdx,
  };

  BlockType() noexcept = default;
  BlockType(const ValType &VType) noexcept { setData(VType); }
  BlockType(uint32_t Idx) noexcept { setData(Idx); }

  void setEmpty() noexcept { Inner.Data.TypeFlag = TypeEnum::Empty; }
  void setData(const ValType &VType) noexcept {
    Inner.Type = VType;
    Inner.Data.TypeFlag = TypeEnum::ValType;
  }
  void setData(uint32_t Idx) noexcept {
    Inner.Data.Idx = Idx;
    Inner.Data.TypeFlag = TypeEnum::TypeIdx;
  }
  bool isEmpty() const noexcept {
    return Inner.Data.TypeFlag == TypeEnum::Empty;
  }
  bool isValType() const noexcept {
    return Inner.Data.TypeFlag == TypeEnum::ValType;
  }
  ValType getValType() const noexcept { return Inner.Type; }
  uint32_t getTypeIndex() const noexcept { return Inner.Data.Idx; }

private:
  friend struct LayoutDigest;

  // The ValType has reserved the padding 2 bytes.
  // Therefore, use the first byte to store the flag.
  union {
    // The ValType has 8 bytes length.
    ValType Type;
    // The Data struct has 8 bytes length.
    struct {
      TypeEnum TypeFlag;
      uint8_t Paddings[3];
      uint32_t Idx;
    } Data;
  } Inner;
};

// <<<<<<<< Type definitions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> Value definitions >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

/// FuncRef definition.
namespace Runtime::Instance {
class CompositeBase;
class FunctionInstance;
class ExceptionInstance;
} // namespace Runtime::Instance

struct RefVariant;
namespace Runtime::RefSlot {
inline uint64_t *word(RefVariant &Ref) noexcept;
inline const uint64_t *word(const RefVariant &Ref) noexcept;
} // namespace Runtime::RefSlot

// API that put a host pointer in the box of an external reference. Only the
// same API gets the pointer back, because the other one cannot know its type.
enum class ExternTag : uint8_t { Default, WasmCAPI };
inline constexpr size_t kExternTagCount = 2;

/// RefType variant definition. A reference is one 64-bit word: a heap offset
/// with the generation of its object in the high half, or a tagged i31 value.
/// The type of a non-null reference comes from what the offset points to, and
/// the type of a null reference comes from where it is used.
struct RefVariant {
  // Constructors.
  RefVariant() noexcept = default;

  // Check whether it is null.
  bool isNull() const { return getOffset() == 0; }

  // Check whether both refer to the same instance or the same i31 value.
  bool isSameRef(const RefVariant &Other) const noexcept {
    return getOffset() == Other.getOffset();
  }

  // Make a function reference. The heap checks that `P` is a live function,
  // so a pointer that the API gives gives a null reference if it is not one.
  static RefVariant
  makeFunc(const Runtime::Instance::FunctionInstance *P) noexcept {
    return make(P);
  }
  // Make a function reference from its word `Off`.
  static RefVariant makeFunc(uint64_t Off) noexcept { return make(Off); }
  // Make a struct reference from its word `Off`.
  static RefVariant makeStruct(uint64_t Off) noexcept { return make(Off); }
  // Make an array reference from its word `Off`.
  static RefVariant makeArray(uint64_t Off) noexcept { return make(Off); }
  // Make an exception reference.
  static RefVariant
  makeException(const Runtime::Instance::ExceptionInstance *P) noexcept {
    return make(P);
  }
  // Make an exception reference from its word `Off`.
  static RefVariant makeException(uint64_t Off) noexcept { return make(Off); }
  // Make an external reference to a host object. The host pointer goes into
  // a box in the reference heap. A null pointer gives a null reference, and
  // RefHeapFull means that the heap cannot box a non-null pointer. Two tags
  // give two boxes of one pointer.
  WASMEDGE_EXPORT static Expect<RefVariant>
  tryMakeExtern(const void *P, ExternTag Tag = ExternTag::Default) noexcept;
  // Same as tryMakeExtern, but a full heap gives a null reference.
  WASMEDGE_EXPORT static RefVariant makeExtern(const void *P) noexcept;
  // Release the box of the host pointer with the tag `Tag`. Every external
  // reference to this box then decodes to null.
  WASMEDGE_EXPORT static void
  releaseExtern(const void *P, ExternTag Tag = ExternTag::Default) noexcept;

  // Getter for the heap offset with its generation, or the tagged i31 value.
  uint64_t getOffset() const noexcept { return Word; }

  // Getters for the referenced instance of each kind. A reference that does
  // not hold a live instance of the kind gives null.
  WASMEDGE_EXPORT const Runtime::Instance::FunctionInstance *
  getFuncInst() const noexcept;
  WASMEDGE_EXPORT const Runtime::Instance::ExceptionInstance *
  getExceptionInst() const noexcept;
  // Getter for the host object of an external reference, or null if the
  // reference does not hold a box with the tag `Tag`.
  WASMEDGE_EXPORT const void *
  getExternHost(ExternTag Tag = ExternTag::Default) const noexcept;
  template <typename T>
  T *getExternPtr(ExternTag Tag = ExternTag::Default) const noexcept {
    return static_cast<T *>(const_cast<void *>(getExternHost(Tag)));
  }

  // Tag bit of an i31 value in the pointer word.
  static constexpr uint32_t kI31Tag = 1U;

  // Make an i31 reference from the low 31 bits of the value.
  static RefVariant makeI31(uint32_t Value) noexcept {
    return make(static_cast<uint64_t>((Value << 1) | kI31Tag));
  }

  // Get the 31-bit payload of an i31 reference, or nothing for any other
  // reference.
  std::optional<uint32_t> getI31() const noexcept {
    const auto Off = getOffset();
    if ((Off & kI31Tag) == 0U) {
      return std::nullopt;
    }
    return static_cast<uint32_t>(Off) >> 1;
  }

private:
  friend struct LayoutDigest;
  friend uint64_t *Runtime::RefSlot::word(RefVariant &Ref) noexcept;
  friend const uint64_t *Runtime::RefSlot::word(const RefVariant &Ref) noexcept;

  // Heap offset of the object at `P`, or 0 if `P` is not a live heap object.
  WASMEDGE_EXPORT static uint64_t encode(const void *P) noexcept;

  // Helper function to make a reference to the object at `P`.
  template <typename T> static RefVariant make(const T *P) noexcept {
    return make(P != nullptr ? encode(P) : UINT64_C(0));
  }
  // Helper function to make a reference to the heap offset or tagged i31
  // value `Off`.
  static RefVariant make(uint64_t Off) noexcept {
    RefVariant Ref;
    Ref.Word = Off;
    return Ref;
  }

  // Member data.
  uint64_t Word = 0;
};
static_assert(sizeof(RefVariant) == 8 && alignof(RefVariant) == 8);
static_assert(std::is_trivially_copyable_v<RefVariant>);

/// ValVariant for all value types.
using ValVariant =
    Variant<uint32_t, int32_t, uint64_t, int64_t, float, double, uint128_t,
            int128_t, uint64x2_t, int64x2_t, uint32x4_t, int32x4_t, uint16x8_t,
            int16x8_t, uint8x16_t, int8x16_t, floatx4_t, doublex2_t,
            RefVariant>;
static_assert(alignof(ValVariant) == alignof(uint64x2_t));

// <<<<<<<< Value definitions <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> Const expressions for checking value types >>>>>>>>>>>>>>>>>>>>>>>>>

namespace {
/// Remove const, reference, and volatile.
template <typename T>
using RemoveCVRefT = std::remove_cv_t<std::remove_reference_t<T>>;
} // namespace

/// Return true if Wasm unsigned (uint32_t and uint64_t).
template <typename T>
struct IsWasmUnsign
    : std::bool_constant<std::is_same_v<RemoveCVRefT<T>, uint32_t> ||
                         std::is_same_v<RemoveCVRefT<T>, uint64_t> ||
                         std::is_same_v<RemoveCVRefT<T>, uint128_t> ||
                         std::is_same_v<RemoveCVRefT<T>, uint64x2_t> ||
                         std::is_same_v<RemoveCVRefT<T>, uint32x4_t> ||
                         std::is_same_v<RemoveCVRefT<T>, uint16x8_t> ||
                         std::is_same_v<RemoveCVRefT<T>, uint8x16_t>> {};
template <typename T>
inline constexpr const bool IsWasmUnsignV = IsWasmUnsign<T>::value;

/// Return true if Wasm signed (int32_t and int64_t).
template <typename T>
struct IsWasmSign
    : std::bool_constant<std::is_same_v<RemoveCVRefT<T>, int32_t> ||
                         std::is_same_v<RemoveCVRefT<T>, int64_t> ||
                         std::is_same_v<RemoveCVRefT<T>, int128_t> ||
                         std::is_same_v<RemoveCVRefT<T>, int64x2_t> ||
                         std::is_same_v<RemoveCVRefT<T>, int32x4_t> ||
                         std::is_same_v<RemoveCVRefT<T>, int16x8_t> ||
                         std::is_same_v<RemoveCVRefT<T>, int8x16_t>> {};
template <typename T>
inline constexpr const bool IsWasmSignV = IsWasmSign<T>::value;

/// Return true if Wasm float (float and double).
template <typename T>
struct IsWasmFloat
    : std::bool_constant<std::is_same_v<RemoveCVRefT<T>, float> ||
                         std::is_same_v<RemoveCVRefT<T>, double> ||
                         std::is_same_v<RemoveCVRefT<T>, floatx4_t> ||
                         std::is_same_v<RemoveCVRefT<T>, doublex2_t>> {};
template <typename T>
inline constexpr const bool IsWasmFloatV = IsWasmFloat<T>::value;

/// Return true if Wasm reference (funcref and externref).
template <typename T>
struct IsWasmRef : std::is_same<RemoveCVRefT<T>, RefVariant> {};
template <typename T>
inline constexpr const bool IsWasmRefV = IsWasmRef<T>::value;

/// Return true if Wasm int (int32_t, uint32_t, int64_t, uint64_t).
template <typename T>
struct IsWasmInt : std::bool_constant<IsWasmSignV<T> || IsWasmUnsignV<T>> {};
template <typename T>
inline constexpr const bool IsWasmIntV = IsWasmInt<T>::value;

/// Return true if Wasm int or Wasm float.
template <typename T>
struct IsWasmNum : std::bool_constant<IsWasmIntV<T> || IsWasmFloatV<T>> {};
template <typename T>
inline constexpr const bool IsWasmNumV = IsWasmNum<T>::value;

/// Return true if Wasm native num types (uint32_t, uint64_t, float, double).
template <typename T>
struct IsWasmNativeNum
    : std::bool_constant<IsWasmUnsignV<T> || IsWasmFloatV<T>> {};
template <typename T>
inline constexpr const bool IsWasmNativeNumV = IsWasmNativeNum<T>::value;

/// Return true if Wasm value types (num types and reference types).
template <typename T>
struct IsWasmVal : std::bool_constant<IsWasmNumV<T> || IsWasmRefV<T>> {};
template <typename T>
inline constexpr const bool IsWasmValV = IsWasmVal<T>::value;

/// Return signed type.
template <typename T>
using MakeWasmSignedT =
    typename std::conditional<IsWasmFloatV<T>, std::common_type<T>,
                              std::make_signed<T>>::type::type;

/// Return unsigned type.
template <typename T>
using MakeWasmUnsignedT =
    typename std::conditional<IsWasmFloatV<T>, std::common_type<T>,
                              std::make_unsigned<T>>::type::type;

/// Cast-to-signed function.
template <typename T>
typename std::enable_if_t<IsWasmNumV<T>, MakeWasmSignedT<T>> toSigned(T Val) {
  return static_cast<MakeWasmSignedT<T>>(Val);
}

/// Cast-to-unsigned function.
template <typename T>
typename std::enable_if_t<IsWasmNumV<T>, MakeWasmUnsignedT<T>>
toUnsigned(T Val) {
  return static_cast<MakeWasmUnsignedT<T>>(Val);
}

// <<<<<<<< Const expressions for checking value types <<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> Template to get value type from type >>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>

template <typename T> inline ValType ValTypeFromType() noexcept;

template <> inline ValType ValTypeFromType<uint32_t>() noexcept {
  return ValType(TypeCode::I32);
}
template <> inline ValType ValTypeFromType<int32_t>() noexcept {
  return ValType(TypeCode::I32);
}
template <> inline ValType ValTypeFromType<uint64_t>() noexcept {
  return ValType(TypeCode::I64);
}
template <> inline ValType ValTypeFromType<int64_t>() noexcept {
  return ValType(TypeCode::I64);
}
template <> inline ValType ValTypeFromType<uint128_t>() noexcept {
  return ValType(TypeCode::V128);
}
template <> inline ValType ValTypeFromType<int128_t>() noexcept {
  return ValType(TypeCode::V128);
}
template <> inline ValType ValTypeFromType<float>() noexcept {
  return ValType(TypeCode::F32);
}
template <> inline ValType ValTypeFromType<double>() noexcept {
  return ValType(TypeCode::F64);
}

// <<<<<<<< Template to get value type from type <<<<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> Const expression to generate value from value type >>>>>>>>>>>>>>>>>

inline ValVariant ValueFromType(ValType Type) noexcept {
  switch (Type.getCode()) {
  case TypeCode::I32:
    return uint32_t(0U);
  case TypeCode::I64:
    return uint64_t(0U);
  case TypeCode::F32:
    return float(0.0F);
  case TypeCode::F64:
    return double(0.0);
  case TypeCode::V128:
    return uint128_t(0U);
  case TypeCode::Ref:
  case TypeCode::RefNull:
    return RefVariant();
  default:
    assumingUnreachable();
  }
}

// <<<<<<<< Const expression to generate value from value type <<<<<<<<<<<<<<<<<

// >>>>>>>> Functions to retrieve reference inners >>>>>>>>>>>>>>>>>>>>>>>>>>>>>

inline const Runtime::Instance::FunctionInstance *
retrieveFuncRef(const RefVariant &Val) {
  return Val.getFuncInst();
}

template <typename T> inline T *retrieveExternRef(const RefVariant &Val) {
  return Val.getExternPtr<T>();
}

// <<<<<<<< Functions to retrieve reference inners <<<<<<<<<<<<<<<<<<<<<<<<<<<<<

// >>>>>>>> Functions to access address value from ValVariant >>>>>>>>>>>>>>>>>>

inline uint64_t extractAddr(const ValVariant &Val,
                            const AddressType AT) noexcept {
  switch (AT) {
  case AddressType::I32:
    return static_cast<uint64_t>(Val.get<uint32_t>());
  case AddressType::I64:
    return static_cast<uint64_t>(Val.get<uint64_t>());
  default:
    assumingUnreachable();
  }
}

inline uint64_t getMaxAddress(const AddressType AT) noexcept {
  switch (AT) {
  case AddressType::I32:
    return static_cast<uint64_t>(std::numeric_limits<uint32_t>::max());
  case AddressType::I64:
    return static_cast<uint64_t>(std::numeric_limits<uint64_t>::max());
  default:
    assumingUnreachable();
  }
}

inline ValType ValTypeFromAddressType(const AddressType AT) noexcept {
  switch (AT) {
  case AddressType::I32:
    return ValType(TypeCode::I32);
  case AddressType::I64:
    return ValType(TypeCode::I64);
  default:
    assumingUnreachable();
  }
}

// <<<<<<<< Functions to access address value from ValVariant <<<<<<<<<<<<<<<<<<

// >>>>>>>> Functions to clear the unused bytes of a ValVariant >>>>>>>>>>>>>>>>

/// Bytes that a value of `Type` uses, from the first byte of its ValVariant.
inline uint32_t getValWidth(const ValType &Type) noexcept {
  switch (Type.getCode()) {
  case TypeCode::I8:
  case TypeCode::I16:
  case TypeCode::I32:
  case TypeCode::F32:
    return 4U;
  case TypeCode::V128:
    return 16U;
  default:
    return 8U;
  }
}

/// Whether the bytes of `Val` after the first `Width` bytes are zero. `Width`
/// is 4, 8, or 16.
inline bool isZeroAbove(const ValVariant &Val, uint32_t Width) noexcept {
  std::array<uint32_t, sizeof(ValVariant) / sizeof(uint32_t)> Words;
  std::memcpy(Words.data(), &Val, sizeof(Val));
  uint32_t Above = 0;
  for (size_t I = Width / sizeof(uint32_t); I < Words.size(); ++I) {
    Above |= Words[I];
  }
  return Above == 0;
}

/// ValVariant that holds `Val`, with zero in the bytes after it.
template <typename T> inline ValVariant makeCleanVal(const T &Val) noexcept {
  static_assert(std::is_constructible_v<ValVariant, std::in_place_type_t<T>, T>,
                "the value needs the type of a ValVariant member");
  ValVariant Res(static_cast<uint128_t>(0U));
  std::memcpy(static_cast<void *>(&Res), &Val, sizeof(T));
  return Res;
}

/// Copy of `Val`, which holds a value of `Type`, with zero in the bytes after
/// the value.
inline ValVariant makeCleanVal(const ValVariant &Val,
                               const ValType &Type) noexcept {
  ValVariant Res(static_cast<uint128_t>(0U));
  std::memcpy(static_cast<void *>(&Res), &Val, getValWidth(Type));
  return Res;
}

// <<<<<<<< Functions to clear the unused bytes of a ValVariant <<<<<<<<<<<<<<<<

/// EndianValue definition.
template <typename T> class EndianValue {
public:
  constexpr EndianValue() noexcept = default;
  constexpr EndianValue(T Val) noexcept : Native(Val) {}
  constexpr EndianValue(T Val, Endian Endian) noexcept {
    if (Endian != Endian::little) {
      Native = Val;
    } else {
      Native = switchEndian(Val);
    }
  }
  constexpr EndianValue &operator=(T Val) noexcept {
    Native = Val;
    return *this;
  }

  constexpr const T le() const noexcept { return switchEndian(Native); }

  constexpr const T &raw() const noexcept { return Native; }
  constexpr T &raw() noexcept { return Native; }

private:
  T Native;

  constexpr T switchEndian(T Value) const noexcept {
    if constexpr (Endian::native == Endian::little) {
      return Value;
    } else if constexpr (sizeof(T) == 1) {
      return Value;
    } else if constexpr (std::is_same_v<T, uint128>) {
      return uint128(WasmEdge::byteswap(Value.high()),
                     WasmEdge::byteswap(Value.low()));
    } else if constexpr (std::is_same_v<T, int128>) {
      return int128(static_cast<int64_t>(WasmEdge::byteswap(
                        static_cast<uint64_t>(Value.high()))),
                    WasmEdge::byteswap(Value.low()));
    } else if constexpr (IsByteswapInteger<T>::value) {
      return WasmEdge::byteswap(Value);
    } else if constexpr (std::is_floating_point_v<T>) {
      uint64_t Tmp = 0U;
      std::memcpy(&Tmp, &Value, sizeof(T));
      Tmp = WasmEdge::byteswap(Tmp) << (64 - sizeof(T) * 8);
      std::memcpy(&Value, &Tmp, sizeof(T));
      return Value;
    } else if constexpr (std::is_enum_v<T>) {
      using UnderlyingType = std::underlying_type_t<T>;
      return static_cast<T>(
          WasmEdge::byteswap(static_cast<UnderlyingType>(Value)));
    }
    assumingUnreachable();
  }
};

} // namespace WasmEdge

template <>
struct fmt::formatter<WasmEdge::ValType> : fmt::formatter<std::string_view> {
  template <typename FmtCtx>
  auto format(const WasmEdge::ValType &Type,
              FmtCtx &Ctx) WASMEDGE_FMT_CONST noexcept -> decltype(Ctx.out()) {
    using namespace std::literals;
    // For the number types, print the type directly.
    if (!Type.isRefType()) {
      return formatter<std::string_view>::format(
          WasmEdge::TypeCodeStr[Type.getCode()], Ctx);
    }
    // For the reference types, print the details.
    fmt::memory_buffer Buffer;
    fmt::format_to(std::back_inserter(Buffer), "{} {}"sv,
                   WasmEdge::TypeCodeStr[Type.getCode()],
                   WasmEdge::TypeCodeStr[Type.getHeapTypeCode()]);
    if (Type.getHeapTypeCode() == WasmEdge::TypeCode::TypeIndex) {
      fmt::format_to(std::back_inserter(Buffer), "[{}]"sv, Type.getTypeIndex());
    }
    return formatter<std::string_view>::format(
        std::string_view(Buffer.data(), Buffer.size()), Ctx);
  }
};
