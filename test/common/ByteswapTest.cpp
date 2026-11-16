// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/endian.h"
#include "common/types.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <numeric>

namespace {

TEST(ByteswapTest, Byteswap) {
  // Test byteswap.
  //
  //   1.  Known values.
  //   2.  Is involution.
  //   3.  Signed integers.

  // Known values.
  EXPECT_EQ(WasmEdge::byteswap<uint16_t>(0x0102),
            static_cast<uint16_t>(0x0201));
  EXPECT_EQ(WasmEdge::byteswap<uint32_t>(0x01020304U), 0x04030201U);
  EXPECT_EQ(WasmEdge::byteswap<uint64_t>(0x0102030405060708ULL),
            0x0807060504030201ULL);

  // Is involution.
  {
    for (uint16_t V :
         {static_cast<uint16_t>(0x0000), static_cast<uint16_t>(0x0001),
          static_cast<uint16_t>(0xabcd), static_cast<uint16_t>(0xffff)}) {
      EXPECT_EQ(WasmEdge::byteswap(WasmEdge::byteswap(V)), V);
    }
    for (uint32_t V : {0x00000000U, 0x00000001U, 0xdeadbeefU, 0x12345678U}) {
      EXPECT_EQ(WasmEdge::byteswap(WasmEdge::byteswap(V)), V);
    }
    for (uint64_t V : {0x0000000000000000ULL, 0x0000000000000001ULL,
                       0x0123456789abcdefULL, 0xfedcba9876543210ULL}) {
      EXPECT_EQ(WasmEdge::byteswap(WasmEdge::byteswap(V)), V);
    }
  }

  // Signed integers.
  {
    const int16_t Known16 = static_cast<int16_t>(0x0102);
    EXPECT_EQ(WasmEdge::byteswap(Known16), static_cast<int16_t>(0x0201));

    const int32_t Known32 = static_cast<int32_t>(0x01020304);
    EXPECT_EQ(WasmEdge::byteswap(Known32), static_cast<int32_t>(0x04030201));

    EXPECT_EQ(WasmEdge::byteswap<int16_t>(static_cast<int16_t>(-1)),
              static_cast<int16_t>(-1));
    EXPECT_EQ(WasmEdge::byteswap<int32_t>(static_cast<int32_t>(-1)),
              static_cast<int32_t>(-1));
    EXPECT_EQ(WasmEdge::byteswap<int64_t>(static_cast<int64_t>(-1)),
              static_cast<int64_t>(-1));

    const int16_t Negative16 = static_cast<int16_t>(-123);
    EXPECT_EQ(WasmEdge::byteswap(WasmEdge::byteswap(Negative16)), Negative16);

    const int32_t Negative32 = static_cast<int32_t>(-12345);
    EXPECT_EQ(WasmEdge::byteswap(WasmEdge::byteswap(Negative32)), Negative32);

    const int64_t Negative64 = static_cast<int64_t>(-123456789);
    EXPECT_EQ(WasmEdge::byteswap(WasmEdge::byteswap(Negative64)), Negative64);
  }
}

TEST(ByteswapTest, Native128) {
#if defined(__SIZEOF_INT128__)
  const unsigned __int128 Value =
      (static_cast<unsigned __int128>(0x0102030405060708ULL) << 64) |
      0x090a0b0c0d0e0f10ULL;
  const unsigned __int128 Swapped =
      (static_cast<unsigned __int128>(0x100f0e0d0c0b0a09ULL) << 64) |
      0x0807060504030201ULL;
  EXPECT_TRUE(WasmEdge::byteswap(Value) == Swapped);
  EXPECT_TRUE(WasmEdge::byteswap(Swapped) == Value);
#else
  GTEST_SKIP() << "no native 128-bit integer";
#endif
}

TEST(ByteswapTest, Emulated128) {
  const WasmEdge::uint128 Value(0x0102030405060708ULL, 0x090a0b0c0d0e0f10ULL);
  const WasmEdge::uint128 Swapped(0x100f0e0d0c0b0a09ULL, 0x0807060504030201ULL);
  EXPECT_TRUE(WasmEdge::byteswap(Value) == Swapped);
  EXPECT_TRUE(WasmEdge::byteswap(Swapped) == Value);

  const WasmEdge::int128 Signed(INT64_C(-2), 0x0102030405060708ULL);
  const WasmEdge::int128 SignedSwapped(INT64_C(0x0807060504030201),
                                       0xfeffffffffffffffULL);
  const WasmEdge::int128 SignedResult = WasmEdge::byteswap(Signed);
  EXPECT_EQ(SignedResult.high(), SignedSwapped.high());
  EXPECT_EQ(SignedResult.low(), SignedSwapped.low());
  const WasmEdge::int128 SignedBack = WasmEdge::byteswap(SignedResult);
  EXPECT_EQ(SignedBack.high(), Signed.high());
  EXPECT_EQ(SignedBack.low(), Signed.low());
}

TEST(ByteswapTest, EndianValue128) {
  static_assert(WasmEdge::IsByteswapInteger<WasmEdge::uint128_t>::value);
  static_assert(WasmEdge::IsByteswapInteger<WasmEdge::int128_t>::value);
  static_assert(WasmEdge::IsByteswapInteger<WasmEdge::uint128>::value);
  static_assert(WasmEdge::IsByteswapInteger<WasmEdge::int128>::value);

  const WasmEdge::uint128_t Value =
      (static_cast<WasmEdge::uint128_t>(0x0102030405060708ULL) << 64) |
      static_cast<WasmEdge::uint128_t>(0x090a0b0c0d0e0f10ULL);
  const WasmEdge::EndianValue<WasmEdge::uint128_t> Little(
      Value, WasmEdge::Endian::little);
  EXPECT_TRUE(Little.le() == Value);
  const WasmEdge::EndianValue<WasmEdge::uint128> Emulated(
      WasmEdge::uint128(0x0102030405060708ULL, 0x090a0b0c0d0e0f10ULL),
      WasmEdge::Endian::little);
  EXPECT_TRUE(Emulated.le() ==
              WasmEdge::uint128(0x0102030405060708ULL, 0x090a0b0c0d0e0f10ULL));
}

template <typename T> bool sameValue(const T &LHS, const T &RHS) {
  return LHS == RHS;
}

bool sameValue(const WasmEdge::int128 &LHS, const WasmEdge::int128 &RHS) {
  return LHS.high() == RHS.high() && LHS.low() == RHS.low();
}

template <typename T> void checkLittleEndianBytes(const T &Value) {
  std::array<uint8_t, 16> Bytes;
  std::iota(Bytes.begin(), Bytes.end(), uint8_t(0));
  WasmEdge::EndianValue<T> Loaded;
  std::memcpy(&Loaded.raw(), Bytes.data(), Bytes.size());
  EXPECT_TRUE(sameValue(Loaded.le(), Value));

  const WasmEdge::EndianValue<T> Stored(Value, WasmEdge::Endian::little);
  std::array<uint8_t, 16> Out;
  std::memcpy(Out.data(), &Stored.raw(), Out.size());
  EXPECT_EQ(Out, Bytes);
}

TEST(ByteswapTest, EndianValue128Bytes) {
  static_assert(sizeof(WasmEdge::uint128) == 16);
  static_assert(sizeof(WasmEdge::int128) == 16);
  checkLittleEndianBytes(
      WasmEdge::uint128(0x0f0e0d0c0b0a0908ULL, 0x0706050403020100ULL));
  checkLittleEndianBytes(
      WasmEdge::int128(INT64_C(0x0f0e0d0c0b0a0908), 0x0706050403020100ULL));
  checkLittleEndianBytes(
      (static_cast<WasmEdge::uint128_t>(0x0f0e0d0c0b0a0908ULL) << 64) |
      static_cast<WasmEdge::uint128_t>(0x0706050403020100ULL));
}

} // namespace
