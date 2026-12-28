// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace WasmEdge {
namespace Agent {

/// Removes control characters except \n and \t, and replaces invalid UTF-8
/// with U+FFFD.
std::string sanitize(std::string_view Text);

/// Whether C starts a character of valid UTF-8.
constexpr bool startsChar(char C) noexcept {
  return (static_cast<uint8_t>(C) & 0xC0) != 0x80;
}

/// The characters of valid UTF-8.
size_t countChars(std::string_view Text) noexcept;

} // namespace Agent
} // namespace WasmEdge
