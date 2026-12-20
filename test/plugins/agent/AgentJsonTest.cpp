// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/json.h"

#include <cstdint>
#include <gtest/gtest.h>
#include <limits>
#include <string>

namespace {

using namespace WasmEdge::Agent;
using namespace std::literals;

std::string stringOf(std::string_view Value) {
  JsonWriter Writer;
  return Writer.string(Value).take();
}

// Test JsonWriter.
// 1. An object with a number and an array.
// 2. Escapes of quote, backslash and control characters.
// 3. Bytes that are not valid UTF-8 become U+FFFD.
// 4. Valid UTF-8 and 0x7F stay as they are.
// 5. Numbers, including a double that is not finite.
// 6. A raw value inside an array.
// 7. An empty object and an empty array.
// 8. Take leaves the writer empty for the next value.
TEST(AgentJsonTest, Writer) {
  // 1. An object with a number and an array.
  {
    JsonWriter Writer;
    Writer.beginObject()
        .key("a")
        .number(int64_t{1})
        .key("b")
        .beginArray()
        .boolean(true)
        .null()
        .endArray()
        .endObject();
    EXPECT_EQ(Writer.take(), R"({"a":1,"b":[true,null]})");
  }

  // 2. Escapes of quote, backslash and control characters.
  EXPECT_EQ(stringOf("q\"\\\n\t\x01"sv), "\"q\\\"\\\\\\n\\t\\u0001\"");
  EXPECT_EQ(stringOf("\b\f\r\x1f"sv), "\"\\b\\f\\r\\u001f\"");

  // 3. Bytes that are not valid UTF-8 become U+FFFD.
  EXPECT_EQ(stringOf("\xff"
                     "a\xc3"sv),
            "\"\xef\xbf\xbd"
            "a\xef\xbf\xbd\"");
  // An overlong 2-byte form is two bad bytes.
  EXPECT_EQ(stringOf("\xc0\x80"sv), "\"\xef\xbf\xbd\xef\xbf\xbd\"");
  // An encoded surrogate is three bad bytes.
  EXPECT_EQ(stringOf("\xed\xa0\x80"sv),
            "\"\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\"");
  // A value above U+10FFFF is four bad bytes.
  EXPECT_EQ(stringOf("\xf4\x90\x80\x80"sv),
            "\"\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\"");
  // A truncated sequence stops at the next byte that starts a character.
  EXPECT_EQ(stringOf("\xe2\x82"
                     "a"sv),
            "\"\xef\xbf\xbd\xef\xbf\xbd"
            "a\"");

  // 4. Valid UTF-8 and 0x7F stay as they are.
  EXPECT_EQ(stringOf("é😀\x7f"sv), "\"é😀\x7f\"");

  // 5. Numbers, including a double that is not finite.
  {
    JsonWriter Writer;
    Writer.beginArray()
        .number(0.1)
        .number(std::numeric_limits<double>::infinity())
        .number(std::numeric_limits<uint64_t>::max())
        .number(int64_t{-5})
        .endArray();
    EXPECT_EQ(Writer.take(), "[0.1,null,18446744073709551615,-5]");
  }

  // 6. A raw value inside an array.
  {
    JsonWriter Writer;
    Writer.beginArray().raw("{\"x\":1}").string("y").endArray();
    EXPECT_EQ(Writer.take(), R"([{"x":1},"y"])");
  }

  // 7. An empty object and an empty array.
  {
    JsonWriter Writer;
    Writer.beginObject().endObject();
    EXPECT_EQ(Writer.take(), "{}");
  }
  {
    JsonWriter Writer;
    Writer.beginArray().endArray();
    EXPECT_EQ(Writer.take(), "[]");
  }

  // 8. Take leaves the writer empty for the next value.
  {
    JsonWriter Writer;
    EXPECT_EQ(Writer.string("first").take(), "\"first\"");
    EXPECT_EQ(Writer.take(), "");
    EXPECT_EQ(Writer.number(int64_t{2}).take(), "2");
  }
}

} // namespace
