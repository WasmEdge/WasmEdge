// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace WasmEdge {
namespace Agent {

/// Turns the streamed text of a wrapped freeform call, {"input":"..."},
/// into the raw text of the input, piece by piece.
class FreeformUnwrapper {
public:
  std::string feed(std::string_view Piece);
  /// The text that the end of the stream gives: U+FFFD for a partial UTF-8
  /// character or a high surrogate that waits for its low half.
  std::string finish();

private:
  enum class State : uint8_t {
    Open,
    KeyQuote,
    Key,
    Colon,
    ValueQuote,
    Value,
    Escape,
    Unicode,
    Done
  };

  void onValue(char C, std::string &Out);
  void onUnicode(char C, std::string &Out);
  void appendRaw(char C, std::string &Out);
  void appendCodePoint(uint32_t Code, std::string &Out);

  State At = State::Open;
  std::string Key;
  /// The hex digits of a \u escape so far.
  std::string Hex;
  /// A high surrogate that waits for its low half.
  uint32_t High = 0;
  /// The bytes of a raw UTF-8 character so far, and how many it needs.
  std::string Partial;
  size_t Need = 0;
};

} // namespace Agent
} // namespace WasmEdge
