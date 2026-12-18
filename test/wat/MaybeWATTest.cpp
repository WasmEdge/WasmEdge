// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "wat/parser.h"

#include "common/span.h"

#include <cstddef>
#include <gtest/gtest.h>

namespace {

// Make a Span<const uint8_t> from a string literal, for example
// "\xC3\xA9"_bytes.
WasmEdge::Span<const uint8_t> operator""_bytes(const char *Str,
                                               std::size_t Len) {
  return WasmEdge::Span<const uint8_t>(reinterpret_cast<const uint8_t *>(Str),
                                       Len);
}

TEST(MaybeWATTest, MaybeWAT) {
  // Test maybeWAT.
  //
  //   1.  A minimal module.
  //   2.  A module after whitespace.
  //   3.  A module with a body.
  //   4.  Just a parenthesis.
  //   5.  An empty input.
  //   6.  No parenthesis.
  //   7.  A single byte.
  //   8.  A null byte.
  //   9.  The wasm magic.
  //   10. A UTF-8 BOM.
  //   11. A leading line comment.
  //   12. A line comment that ends at a carriage return.
  //   13. A BOM, then a line comment.
  //   14. A leading block comment.
  //   15. Only a line comment.
  //   16. Only whitespace.
  //   17. Only a BOM.

  // --- These inputs are WAT. The first byte that is not whitespace is '(' ---

  // A minimal module.
  EXPECT_TRUE(WasmEdge::WAT::Parser::maybeWAT("(module)"_bytes));

  // A module after whitespace.
  EXPECT_TRUE(WasmEdge::WAT::Parser::maybeWAT("  (module)"_bytes));
  EXPECT_TRUE(WasmEdge::WAT::Parser::maybeWAT("\n(module)"_bytes));
  EXPECT_TRUE(WasmEdge::WAT::Parser::maybeWAT("\t(module)"_bytes));
  EXPECT_TRUE(WasmEdge::WAT::Parser::maybeWAT("\r\n(module)"_bytes));
  EXPECT_TRUE(WasmEdge::WAT::Parser::maybeWAT("    (module)"_bytes));

  // A module with a body.
  EXPECT_TRUE(WasmEdge::WAT::Parser::maybeWAT(
      "(module (func (export \"f\") (nop)))"_bytes));

  // Just a parenthesis.
  EXPECT_TRUE(WasmEdge::WAT::Parser::maybeWAT("("_bytes));

  // --- These inputs are not WAT ---

  // An empty input.
  EXPECT_FALSE(WasmEdge::WAT::Parser::maybeWAT(""_bytes));

  // No parenthesis.
  EXPECT_FALSE(WasmEdge::WAT::Parser::maybeWAT("module  !"_bytes));
  EXPECT_FALSE(WasmEdge::WAT::Parser::maybeWAT(" module"_bytes));

  // A single byte.
  EXPECT_FALSE(WasmEdge::WAT::Parser::maybeWAT("\x01"_bytes));

  // A null byte.
  EXPECT_FALSE(WasmEdge::WAT::Parser::maybeWAT("\x00"_bytes));

  // The wasm magic.
  EXPECT_FALSE(
      WasmEdge::WAT::Parser::maybeWAT("\x00asm\x01\x00\x00\x00"_bytes));

  // --- These inputs are WAT. A UTF-8 BOM or a comment comes before the '(' ---
  // A real .wat or .wast file often starts with a ';;' header or with a BOM.

  // A UTF-8 BOM.
  EXPECT_TRUE(WasmEdge::WAT::Parser::maybeWAT("\xEF\xBB\xBF(module)"_bytes));
  EXPECT_TRUE(WasmEdge::WAT::Parser::maybeWAT("\xEF\xBB\xBF  (module)"_bytes));

  // A leading line comment.
  EXPECT_TRUE(
      WasmEdge::WAT::Parser::maybeWAT(";; license header\n(module)"_bytes));
  EXPECT_TRUE(
      WasmEdge::WAT::Parser::maybeWAT(";; first\n;; second\n  (module)"_bytes));

  // A line comment that ends at a carriage return.
  EXPECT_TRUE(WasmEdge::WAT::Parser::maybeWAT(";; c\r(module)"_bytes));
  EXPECT_TRUE(WasmEdge::WAT::Parser::maybeWAT(";; c\r\n(module)"_bytes));

  // A BOM, then a line comment.
  EXPECT_TRUE(
      WasmEdge::WAT::Parser::maybeWAT("\xEF\xBB\xBF;; c\n(module)"_bytes));

  // A '(;' block comment starts with '(', so the function accepts it here.
  EXPECT_TRUE(WasmEdge::WAT::Parser::maybeWAT("(; c ;)(module)"_bytes));

  // --- These inputs are WAT: only whitespace and line comments, which is an
  // empty module, as the module abbreviation of the spec permits ---

  // Only a line comment.
  EXPECT_TRUE(WasmEdge::WAT::Parser::maybeWAT(";; just a comment\n"_bytes));
  EXPECT_TRUE(WasmEdge::WAT::Parser::maybeWAT(";; no newline"_bytes));
  EXPECT_TRUE(WasmEdge::WAT::Parser::maybeWAT("\xEF\xBB\xBF  ;; c\n  "_bytes));

  // Only whitespace.
  EXPECT_TRUE(WasmEdge::WAT::Parser::maybeWAT("   "_bytes));
  EXPECT_TRUE(WasmEdge::WAT::Parser::maybeWAT("\n"_bytes));

  // A BOM goes to the WAT parser, which rejects it, as for any WAT text with a
  // BOM.
  EXPECT_TRUE(WasmEdge::WAT::Parser::maybeWAT("\xEF\xBB\xBF"_bytes));
}

} // namespace
