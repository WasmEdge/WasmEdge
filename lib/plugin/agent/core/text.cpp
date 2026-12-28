// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/text.h"
#include "core/json.h"

#include <algorithm>

namespace WasmEdge {
namespace Agent {

using namespace std::literals;

namespace {

constexpr std::string_view Replacement = "\xef\xbf\xbd"sv;

} // namespace

std::string sanitize(std::string_view Text) {
  std::string Result;
  Result.reserve(Text.size());
  while (!Text.empty()) {
    size_t Length = utf8SequenceLength(Text);
    if (Length == 0) {
      // One U+FFFD replaces the longest start of a sequence.
      Length = 1;
      while (Length < std::min<size_t>(Text.size(), 3)) {
        std::string Padded(Text.substr(0, Length + 1));
        Padded.append(3, '\x80');
        if (utf8SequenceLength(Padded) <= Length) {
          break;
        }
        ++Length;
      }
      Result += Replacement;
    } else {
      const auto Lead = static_cast<uint8_t>(Text[0]);
      const bool C0 = Lead < 0x20 && Lead != '\n' && Lead != '\t';
      const bool C1 = Lead == 0xC2 && static_cast<uint8_t>(Text[1]) < 0xA0;
      if (!C0 && Lead != 0x7F && !C1) {
        Result += Text.substr(0, Length);
      }
    }
    Text.remove_prefix(Length);
  }
  return Result;
}

size_t countChars(std::string_view Text) noexcept {
  return static_cast<size_t>(
      std::count_if(Text.begin(), Text.end(), startsChar));
}

} // namespace Agent
} // namespace WasmEdge
