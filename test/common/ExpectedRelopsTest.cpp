// SPDX-License-Identifier: CC0-1.0
#include <experimental/expected.hpp>
#include <gtest/gtest.h>

using cxx20::expected;
using cxx20::unexpect;

TEST(ExpectedRelopsTest, RelationOperators) {
  // Test the relational operators of expected.
  //
  //   1.  Compare expected with expected.
  //   2.  Compare expected<void, E> with expected<void, E>.
  //   3.  Compare expected with a plain value.
  //   4.  Compare expected with unexpected.

  // Compare expected with expected of the same and of another value type.
  {
    expected<int, int> o1 = 42;
    const expected<int, int> o2 = 42;
    expected<long, int> o3 = 42;
    expected<int, int> o4{unexpect, 0};
    expected<int, int> o5{unexpect, 0};
    expected<int, int> o6{unexpect, 1};

    EXPECT_TRUE(o1 == o2);
    EXPECT_FALSE(o1 != o2);
    EXPECT_TRUE(o1 == o3);
    EXPECT_FALSE(o1 != o3);
    EXPECT_FALSE(o1 == o4);
    EXPECT_TRUE(o1 != o4);
    EXPECT_TRUE(o4 == o5);
    EXPECT_FALSE(o4 != o5);
    EXPECT_FALSE(o4 == o6);
    EXPECT_TRUE(o4 != o6);
  }

  // Compare expected<void, E> with expected<void, E>.
  {
    expected<void, int> o1;
    expected<void, int> o2;
    expected<void, int> o3{unexpect, 0};

    EXPECT_TRUE(o1 == o2);
    EXPECT_FALSE(o1 != o2);
    EXPECT_FALSE(o1 == o3);
    EXPECT_TRUE(o1 != o3);
  }

  // Compare expected with a plain value of the same and of another type.
  {
    expected<int, int> o1 = 42;
    expected<int, int> o2{unexpect, 42};

    EXPECT_TRUE(o1 == 42);
    EXPECT_TRUE(o1 == 42L);
    EXPECT_FALSE(o1 != 42);
    EXPECT_TRUE(o1 != 0);
    EXPECT_FALSE(o2 == 42);
    EXPECT_TRUE(o2 != 42);
    EXPECT_TRUE(42 != o2);
  }

  // Compare expected with unexpected.
  {
    expected<int, int> o1 = 42;
    expected<int, int> o2{unexpect, 42};

    EXPECT_TRUE(o2 == cxx20::unexpected(42));
    EXPECT_FALSE(o2 != cxx20::unexpected(42));
    EXPECT_TRUE(o2 != cxx20::unexpected(0));
    EXPECT_FALSE(o1 == cxx20::unexpected(42));
    EXPECT_TRUE(o1 != cxx20::unexpected(42));
    EXPECT_TRUE(cxx20::unexpected(42) != o1);
  }
}
