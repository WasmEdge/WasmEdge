// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "host/wasi/component/network.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

namespace {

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

std::optional<std::array<uint8_t, 4>>
parseDottedQuad(std::string_view Text) noexcept {
  std::array<uint8_t, 4> Out{};
  size_t Index = 0;
  size_t Pos = 0;
  while (true) {
    size_t End = Pos;
    unsigned Value = 0;
    while (End < Text.size() && Text[End] >= '0' && Text[End] <= '9') {
      Value = Value * 10 + static_cast<unsigned>(Text[End] - '0');
      ++End;
      if (End - Pos > 3) {
        return std::nullopt;
      }
    }
    const size_t Len = End - Pos;
    if (Len == 0 || (Len > 1 && Text[Pos] == '0') || Value > 255) {
      return std::nullopt;
    }
    Out[Index++] = static_cast<uint8_t>(Value);
    if (Index == 4) {
      return End == Text.size() ? std::optional(Out) : std::nullopt;
    }
    if (End >= Text.size() || Text[End] != '.') {
      return std::nullopt;
    }
    Pos = End + 1;
  }
}

// Parse colon-separated groups. The last group can be a dotted quad when
// \p AllowQuad is set. An empty text has no groups.
bool parseGroups(std::string_view Text, bool AllowQuad,
                 std::vector<uint16_t> &Groups) {
  if (Text.empty()) {
    return true;
  }
  while (true) {
    const size_t Colon = Text.find(':');
    const std::string_view Part = Text.substr(0, Colon);
    if (Part.empty()) {
      return false;
    }
    if (Colon == std::string_view::npos && AllowQuad &&
        Part.find('.') != std::string_view::npos) {
      auto Quad = parseDottedQuad(Part);
      if (!Quad) {
        return false;
      }
      Groups.push_back(static_cast<uint16_t>(((*Quad)[0] << 8) | (*Quad)[1]));
      Groups.push_back(static_cast<uint16_t>(((*Quad)[2] << 8) | (*Quad)[3]));
      return true;
    }
    if (Part.size() > 4) {
      return false;
    }
    unsigned Value = 0;
    for (char C : Part) {
      const int H = hexValue(C);
      if (H < 0) {
        return false;
      }
      Value = Value * 16 + static_cast<unsigned>(H);
    }
    Groups.push_back(static_cast<uint16_t>(Value));
    if (Colon == std::string_view::npos) {
      return true;
    }
    Text.remove_prefix(Colon + 1);
    if (Text.empty()) {
      return false;
    }
  }
}

std::optional<std::vector<uint8_t>> parseIpv6(std::string_view Text) {
  std::vector<uint16_t> Head;
  std::vector<uint16_t> Tail;
  const size_t Gap = Text.find("::");
  bool Ok;
  if (Gap == std::string_view::npos) {
    Ok = parseGroups(Text, true, Head) && Head.size() == 8;
  } else {
    const std::string_view Rest = Text.substr(Gap + 2);
    if (Rest.find("::") != std::string_view::npos) {
      return std::nullopt;
    }
    Ok = parseGroups(Text.substr(0, Gap), false, Head) &&
         parseGroups(Rest, true, Tail) && Head.size() + Tail.size() <= 7;
  }
  if (!Ok) {
    return std::nullopt;
  }
  std::array<uint16_t, 8> Words{};
  std::copy(Head.begin(), Head.end(), Words.begin());
  std::copy(Tail.begin(), Tail.end(), Words.end() - Tail.size());
  std::vector<uint8_t> Out(16);
  for (size_t I = 0; I < 8; ++I) {
    Out[I * 2] = static_cast<uint8_t>(Words[I] >> 8);
    Out[I * 2 + 1] = static_cast<uint8_t>(Words[I]);
  }
  return Out;
}

bool isMapped(Span<const uint8_t> Bytes) noexcept {
  static constexpr std::array<uint8_t, 12> Prefix{0, 0, 0, 0, 0,    0,
                                                  0, 0, 0, 0, 0xff, 0xff};
  return Bytes.size() == 16 &&
         std::equal(Prefix.begin(), Prefix.end(), Bytes.begin());
}

std::vector<uint8_t> normalize(Span<const uint8_t> Bytes) {
  if (isMapped(Bytes)) {
    return std::vector<uint8_t>(Bytes.begin() + 12, Bytes.end());
  }
  return std::vector<uint8_t>(Bytes.begin(), Bytes.end());
}

bool isAllZero(const std::vector<uint8_t> &Bytes) noexcept {
  return std::all_of(Bytes.begin(), Bytes.end(),
                     [](uint8_t B) { return B == 0; });
}

bool isSpecialV4(const uint8_t *B) noexcept {
  return B[0] == 0 || B[0] == 10 || B[0] == 127 ||
         (B[0] == 100 && (B[1] & 0xc0) == 64) || (B[0] == 169 && B[1] == 254) ||
         (B[0] == 172 && (B[1] & 0xf0) == 16) || (B[0] == 192 && B[1] == 168) ||
         (B[0] == 198 && (B[1] & 0xfe) == 18) || B[0] >= 224;
}

bool isSpecial(const std::vector<uint8_t> &B) noexcept {
  if (B.size() == 4) {
    return isSpecialV4(B.data());
  }
  static constexpr std::array<uint8_t, 12> Nat64{0, 0x64, 0xff, 0x9b, 0, 0,
                                                 0, 0,    0,    0,    0, 0};
  if (std::equal(Nat64.begin(), Nat64.end(), B.begin())) {
    return isSpecialV4(B.data() + 12);
  }
  if (B[0] == 0x20 && B[1] == 0x02) {
    return isSpecialV4(B.data() + 2);
  }
  const bool LoopbackV6 = std::all_of(B.begin(), B.begin() + 15,
                                      [](uint8_t X) { return X == 0; }) &&
                          B[15] <= 1;
  return LoopbackV6 || (B[0] == 0xfe && (B[1] & 0x80) == 0x80) ||
         (B[0] & 0xfe) == 0xfc || B[0] == 0xff;
}

std::string foldName(std::string_view Name) {
  if (!Name.empty() && Name.back() == '.') {
    Name.remove_suffix(1);
  }
  std::string Out(Name);
  for (char &C : Out) {
    if (C >= 'A' && C <= 'Z') {
      C = static_cast<char>(C - 'A' + 'a');
    }
  }
  return Out;
}

bool isValidName(std::string_view Name) noexcept {
  if (Name.empty() || Name.size() > 253) {
    return false;
  }
  for (char C : Name) {
    const auto U = static_cast<unsigned char>(C);
    if (U <= 0x20 || U == 0x7F || C == ':' || C == '*' ||
        std::strchr("#%/<>?@[\\]^|", C) != nullptr) {
      return false;
    }
  }
  return true;
}

} // namespace

std::optional<std::vector<uint8_t>> parseIpLiteral(std::string_view Text) {
  if (Text.size() >= 2 && Text.front() == '[' && Text.back() == ']') {
    Text = Text.substr(1, Text.size() - 2);
  }
  if (Text.find(':') == std::string_view::npos) {
    auto Quad = parseDottedQuad(Text);
    if (!Quad) {
      return std::nullopt;
    }
    return std::vector<uint8_t>(Quad->begin(), Quad->end());
  }
  auto V6 = parseIpv6(Text);
  if (!V6) {
    return std::nullopt;
  }
  return normalize(*V6);
}

void NetworkPolicy::allowAll() noexcept {
  Open = true;
  Empty = false;
  Names.clear();
  Listed.clear();
  Learned.clear();
  LearnedOrder.clear();
}

bool NetworkPolicy::allowOnly(std::vector<std::string> Hosts) {
  allowAll();
  Open = false;
  Empty = true;
  std::set<std::string> NewNames;
  std::set<std::vector<uint8_t>> NewListed;
  for (const std::string &Host : Hosts) {
    if (auto Ip = parseIpLiteral(Host)) {
      if (isAllZero(*Ip)) {
        return false;
      }
      NewListed.insert(std::move(*Ip));
      continue;
    }
    std::string Folded = foldName(Host);
    if (!isValidName(Folded)) {
      return false;
    }
    NewNames.insert(std::move(Folded));
  }
  Empty = NewNames.empty() && NewListed.empty();
  Names = std::move(NewNames);
  Listed = std::move(NewListed);
  return true;
}

bool NetworkPolicy::allowsName(std::string_view Name) const {
  if (Open) {
    return true;
  }
  if (auto Ip = parseIpLiteral(Name)) {
    return allowsAddress(*Ip);
  }
  return Names.count(foldName(Name)) != 0;
}

bool NetworkPolicy::allowsAddress(Span<const uint8_t> Bytes) const {
  if (Open) {
    return true;
  }
  if (Bytes.size() != 4 && Bytes.size() != 16) {
    return false;
  }
  const auto Key = normalize(Bytes);
  return Listed.count(Key) != 0 || Learned.count(Key) != 0;
}

void NetworkPolicy::learn(Span<const uint8_t> Bytes) {
  if (Open || (Bytes.size() != 4 && Bytes.size() != 16)) {
    return;
  }
  auto Key = normalize(Bytes);
  if (isSpecial(Key) || Learned.count(Key) != 0) {
    return;
  }
  if (LearnedOrder.size() >= MaxLearned) {
    Learned.erase(LearnedOrder.front());
    LearnedOrder.pop_front();
  }
  Learned.insert(Key);
  LearnedOrder.push_back(std::move(Key));
}

} // namespace WasiComponent
} // namespace Host
} // namespace WasmEdge
