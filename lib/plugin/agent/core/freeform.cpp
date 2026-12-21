// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/freeform.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace WasmEdge {
namespace Agent {

namespace {

bool isSpace(char C) noexcept {
  return C == ' ' || C == '\t' || C == '\n' || C == '\r';
}

int hexValue(char C) noexcept {
  if (C >= '0' && C <= '9') {
    return C - '0';
  }
  if (C >= 'a' && C <= 'f') {
    return C - 'a' + 10;
  }
  if (C >= 'A' && C <= 'F') {
    return C - 'A' + 10;
  }
  return -1;
}

constexpr uint32_t Replacement = 0xFFFD;
constexpr size_t MaxKey = 5;

} // namespace

std::string FreeformUnwrapper::feed(std::string_view Piece) {
  std::string Out;
  for (const char C : Piece) {
    switch (At) {
    case State::Open:
      if (C == '{') {
        At = State::KeyQuote;
      } else if (!isSpace(C)) {
        At = State::Done;
      }
      break;
    case State::KeyQuote:
      if (C == '"') {
        At = State::Key;
      } else if (!isSpace(C)) {
        At = State::Done;
      }
      break;
    case State::Key:
      if (C == '"') {
        At = Key == "input" ? State::Colon : State::Done;
      } else if (C == '\\' || Key.size() == MaxKey) {
        At = State::Done;
      } else {
        Key.push_back(C);
      }
      break;
    case State::Colon:
      if (C == ':') {
        At = State::ValueQuote;
      } else if (!isSpace(C)) {
        At = State::Done;
      }
      break;
    case State::ValueQuote:
      if (C == '"') {
        At = State::Value;
      } else if (!isSpace(C)) {
        At = State::Done;
      }
      break;
    case State::Value:
      onValue(C, Out);
      break;
    case State::Escape:
      At = State::Value;
      if (High != 0 && C != 'u') {
        High = 0;
        appendCodePoint(Replacement, Out);
      }
      switch (C) {
      case '"':
      case '\\':
      case '/':
        appendCodePoint(static_cast<unsigned char>(C), Out);
        break;
      case 'b':
        appendCodePoint('\b', Out);
        break;
      case 'f':
        appendCodePoint('\f', Out);
        break;
      case 'n':
        appendCodePoint('\n', Out);
        break;
      case 'r':
        appendCodePoint('\r', Out);
        break;
      case 't':
        appendCodePoint('\t', Out);
        break;
      case 'u':
        Hex.clear();
        At = State::Unicode;
        break;
      default:
        At = State::Done;
        break;
      }
      break;
    case State::Unicode:
      onUnicode(C, Out);
      break;
    case State::Done:
      return Out;
    }
  }
  return Out;
}

std::string FreeformUnwrapper::finish() {
  std::string Out;
  if (Need != 0) {
    Need = 0;
    Partial.clear();
    appendCodePoint(Replacement, Out);
  }
  if (High != 0) {
    High = 0;
    appendCodePoint(Replacement, Out);
  }
  At = State::Done;
  return Out;
}

void FreeformUnwrapper::onValue(char C, std::string &Out) {
  if (High != 0 && C != '\\') {
    High = 0;
    appendCodePoint(Replacement, Out);
  }
  if (C == '"') {
    if (Need != 0) {
      Need = 0;
      Partial.clear();
      appendCodePoint(Replacement, Out);
    }
    At = State::Done;
  } else if (C == '\\') {
    At = State::Escape;
  } else {
    appendRaw(C, Out);
  }
}

void FreeformUnwrapper::onUnicode(char C, std::string &Out) {
  if (hexValue(C) < 0) {
    At = State::Done;
    return;
  }
  Hex.push_back(C);
  if (Hex.size() < 4) {
    return;
  }
  uint32_t Code = 0;
  for (const char D : Hex) {
    Code = Code * 16 + static_cast<uint32_t>(hexValue(D));
  }
  At = State::Value;
  if (Code >= 0xD800 && Code <= 0xDBFF) {
    if (High != 0) {
      appendCodePoint(Replacement, Out);
    }
    High = Code;
    return;
  }
  if (Code >= 0xDC00 && Code <= 0xDFFF) {
    if (High == 0) {
      appendCodePoint(Replacement, Out);
      return;
    }
    Code = 0x10000 + ((High - 0xD800) << 10) + (Code - 0xDC00);
    High = 0;
    appendCodePoint(Code, Out);
    return;
  }
  if (High != 0) {
    High = 0;
    appendCodePoint(Replacement, Out);
  }
  appendCodePoint(Code, Out);
}

void FreeformUnwrapper::appendRaw(char C, std::string &Out) {
  const auto Byte = static_cast<unsigned char>(C);
  if (Need != 0) {
    if ((Byte & 0xC0) == 0x80) {
      Partial.push_back(C);
      if (--Need == 0) {
        Out += Partial;
        Partial.clear();
      }
      return;
    }
    Need = 0;
    Partial.clear();
    appendCodePoint(Replacement, Out);
  }
  if (Byte < 0x80) {
    Out.push_back(C);
  } else if ((Byte & 0xE0) == 0xC0) {
    Partial.assign(1, C);
    Need = 1;
  } else if ((Byte & 0xF0) == 0xE0) {
    Partial.assign(1, C);
    Need = 2;
  } else if ((Byte & 0xF8) == 0xF0) {
    Partial.assign(1, C);
    Need = 3;
  } else {
    appendCodePoint(Replacement, Out);
  }
}

void FreeformUnwrapper::appendCodePoint(uint32_t Code, std::string &Out) {
  if (Need != 0) {
    Need = 0;
    Partial.clear();
    Out += "\xEF\xBF\xBD";
  }
  if (Code < 0x80) {
    Out.push_back(static_cast<char>(Code));
  } else if (Code < 0x800) {
    Out.push_back(static_cast<char>(0xC0 | (Code >> 6)));
    Out.push_back(static_cast<char>(0x80 | (Code & 0x3F)));
  } else if (Code < 0x10000) {
    Out.push_back(static_cast<char>(0xE0 | (Code >> 12)));
    Out.push_back(static_cast<char>(0x80 | ((Code >> 6) & 0x3F)));
    Out.push_back(static_cast<char>(0x80 | (Code & 0x3F)));
  } else {
    Out.push_back(static_cast<char>(0xF0 | (Code >> 18)));
    Out.push_back(static_cast<char>(0x80 | ((Code >> 12) & 0x3F)));
    Out.push_back(static_cast<char>(0x80 | ((Code >> 6) & 0x3F)));
    Out.push_back(static_cast<char>(0x80 | (Code & 0x3F)));
  }
}

} // namespace Agent
} // namespace WasmEdge
