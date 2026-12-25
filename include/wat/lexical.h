// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/wat/lexical.h - WAT lexical checks -----------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// The lexical checks of the WAT text format that the parse tree does not
/// show. The tree-sitter scanner finds the token boundaries. These checks find
/// the characters, the annotations, and the adjacent tokens that the rules do
/// not permit. The file also holds the character classes and the keyword
/// lookup. The WAT parser and the WAST parser share them.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/errcode.h"
#include "common/span.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace WAT {

/// Find the value of the keyword Key in Table, a small table of keyword and
/// value pairs. A table of this form needs no dynamic initialization, as a
/// hash map does.
template <typename T, size_t N>
constexpr std::optional<T>
lookupKeyword(const std::pair<std::string_view, T> (&Table)[N],
              std::string_view Key) noexcept {
  for (const auto &[Name, Value] : Table) {
    if (Name == Key) {
      return Value;
    }
  }
  return std::nullopt;
}

/// Return true if Text starts with a UTF-8 byte order mark (BOM). A text file
/// can start with one.
inline bool hasUTF8BOM(std::string_view Text) noexcept {
  return Text.substr(0, 3) == std::string_view("\xEF\xBB\xBF");
}

/// Return true if C is a control character, U+00 to U+1F or U+7F.
inline constexpr bool isControlChar(unsigned char C) noexcept {
  return C < 0x20 || C == 0x7F;
}

/// Return true if C is a WAT whitespace character.
inline constexpr bool isWatSpace(unsigned char C) noexcept {
  return C == ' ' || C == '\t' || C == '\n' || C == '\r';
}

/// Give the end of the line comment that starts at Pos. The end is the
/// position of the first newline character, U+0A or U+0D, or the size of Data
/// if the comment ends the text.
inline size_t lineCommentEnd(std::string_view Data, size_t Pos) noexcept {
  auto End = Data.find_first_of("\n\r", Pos);
  return End == std::string_view::npos ? Data.size() : End;
}

/// Give the position after the ";)" that closes the block comment whose "(;"
/// ends at Pos. A block comment can nest. The result is the size of Data if
/// the comment is not closed. If Closed is not null, the function sets it to
/// true if the comment is closed. A comment that closes at the end of Data
/// also gives the size of Data.
inline size_t blockCommentEnd(std::string_view Data, size_t Pos,
                              bool *Closed = nullptr) noexcept {
  for (size_t Depth = 1; Pos + 1 < Data.size();) {
    if (Data[Pos] == '(' && Data[Pos + 1] == ';') {
      ++Depth;
      Pos += 2;
    } else if (Data[Pos] == ';' && Data[Pos + 1] == ')') {
      Pos += 2;
      if (--Depth == 0) {
        if (Closed) {
          *Closed = true;
        }
        return Pos;
      }
    } else {
      ++Pos;
    }
  }
  if (Closed) {
    *Closed = false;
  }
  return Data.size();
}

/// Return true if C is an idchar of the text format. An idchar is a printable
/// ASCII character that is not a space, a quote, a comma, a semicolon, a
/// parenthesis, a bracket, or a brace.
inline constexpr bool isIdChar(unsigned char C) noexcept {
  if ((C >= '0' && C <= '9') || (C >= 'A' && C <= 'Z') ||
      (C >= 'a' && C <= 'z')) {
    return true;
  }
  switch (C) {
  case '!':
  case '#':
  case '$':
  case '%':
  case '&':
  case '\'':
  case '*':
  case '+':
  case '-':
  case '.':
  case '/':
  case ':':
  case '<':
  case '=':
  case '>':
  case '?':
  case '@':
  case '\\':
  case '^':
  case '_':
  case '`':
  case '|':
  case '~':
    return true;
  default:
    return false;
  }
}

/// Return true if C cannot be the first character of an annotation id. The
/// character is a parenthesis or whitespace.
inline constexpr bool isAnnotationIdEnd(unsigned char C) noexcept {
  return C == '(' || C == ')' || isWatSpace(C);
}

/// Scan the text Source for the characters that the lexical rules do not
/// permit. Outside a string and a comment, the text cannot hold the DEL
/// character, a non-ASCII character, or a control character other than
/// whitespace. A string and a comment can hold any character, but they must be
/// valid UTF-8. If AnnotationStarts is not null, the function appends to it the
/// position of each "(@" outside a string and a comment. If ErrOffset is not
/// null, a failed scan gives it the position of the error.
Expect<void> scanSourceCharacters(std::string_view Source,
                                  std::vector<size_t> *AnnotationStarts,
                                  size_t *ErrOffset = nullptr);

/// The place of a part of a text in the file that holds it: the bytes from
/// Offset on are at the line Line and the column Column of the file, from 1.
struct TextPlace {
  size_t Offset;
  uint32_t Line;
  uint32_t Column;
};

/// Give the line and the column, both from 1, of the byte offset Offset of
/// the text Source. A column counts bytes. Places, in the order of the
/// offsets, makes it the position in the file that holds the parts of Source.
std::pair<uint32_t, uint32_t>
getLineColumn(std::string_view Source, size_t Offset,
              Span<const TextPlace> Places = {}) noexcept;

/// Examine the annotation Text, which starts with "(@" and is the text of an
/// annotation node of the parse tree. The id must not be empty, and a quoted id
/// must be valid UTF-8. The strings and the quoted ids of nested annotations in
/// the payload follow the same rules.
Expect<void> checkAnnotation(std::string_view Text);

/// Examine two consecutive leaf tokens PrevText and CurrText with no gap
/// between them. Only a parenthesis can touch another token. Two strings such
/// as "a""b" also need whitespace between them.
Expect<void> checkAdjacentTokens(std::string_view PrevText,
                                 std::string_view CurrText);

} // namespace WAT
} // namespace WasmEdge
