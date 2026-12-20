// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/json.h"
#include "common/errcode.h"

#include <cmath>
#include <fmt/format.h>

namespace WasmEdge {
namespace Agent {

namespace {

constexpr std::string_view Replacement = "\xef\xbf\xbd";

} // namespace

size_t utf8SequenceLength(std::string_view Text) {
  const auto At = [&](size_t Index) {
    return static_cast<uint8_t>(Text[Index]);
  };
  if (Text.empty()) {
    return 0;
  }
  const uint8_t Lead = At(0);
  if (Lead < 0x80) {
    return 1;
  }
  uint8_t Low = 0x80;
  uint8_t High = 0xBF;
  size_t Length = 0;
  if (Lead >= 0xC2 && Lead <= 0xDF) {
    Length = 2;
  } else if (Lead >= 0xE0 && Lead <= 0xEF) {
    Length = 3;
    if (Lead == 0xE0) {
      Low = 0xA0;
    } else if (Lead == 0xED) {
      High = 0x9F;
    }
  } else if (Lead >= 0xF0 && Lead <= 0xF4) {
    Length = 4;
    if (Lead == 0xF0) {
      Low = 0x90;
    } else if (Lead == 0xF4) {
      High = 0x8F;
    }
  } else {
    return 0;
  }
  if (Text.size() < Length || At(1) < Low || At(1) > High) {
    return 0;
  }
  for (size_t I = 2; I < Length; ++I) {
    if ((At(I) & 0xC0) != 0x80) {
      return 0;
    }
  }
  return Length;
}

void JsonWriter::beforeValue() {
  if (Stack.empty()) {
    return;
  }
  Level &Top = Stack.back();
  if (Top.Kind == Scope::Object) {
    assuming(Top.AfterKey);
    Top.AfterKey = false;
  } else {
    if (Top.HasElement) {
      Out += ',';
    }
    Top.HasElement = true;
  }
}

void JsonWriter::escape(std::string_view Value) {
  Out += '"';
  while (!Value.empty()) {
    const auto Byte = static_cast<uint8_t>(Value.front());
    if (Byte < 0x80) {
      switch (Byte) {
      case '"':
        Out += "\\\"";
        break;
      case '\\':
        Out += "\\\\";
        break;
      case '\b':
        Out += "\\b";
        break;
      case '\f':
        Out += "\\f";
        break;
      case '\n':
        Out += "\\n";
        break;
      case '\r':
        Out += "\\r";
        break;
      case '\t':
        Out += "\\t";
        break;
      default:
        if (Byte < 0x20) {
          Out += fmt::format("\\u{:04x}", Byte);
        } else {
          Out += static_cast<char>(Byte);
        }
        break;
      }
      Value.remove_prefix(1);
      continue;
    }
    const size_t Length = utf8SequenceLength(Value);
    if (Length == 0) {
      Out += Replacement;
      Value.remove_prefix(1);
    } else {
      Out += Value.substr(0, Length);
      Value.remove_prefix(Length);
    }
  }
  Out += '"';
}

JsonWriter &JsonWriter::beginObject() {
  beforeValue();
  Out += '{';
  Stack.push_back({Scope::Object, false, false});
  return *this;
}

JsonWriter &JsonWriter::endObject() {
  assuming(!Stack.empty() && Stack.back().Kind == Scope::Object &&
           !Stack.back().AfterKey);
  Stack.pop_back();
  Out += '}';
  return *this;
}

JsonWriter &JsonWriter::beginArray() {
  beforeValue();
  Out += '[';
  Stack.push_back({Scope::Array, false, false});
  return *this;
}

JsonWriter &JsonWriter::endArray() {
  assuming(!Stack.empty() && Stack.back().Kind == Scope::Array);
  Stack.pop_back();
  Out += ']';
  return *this;
}

JsonWriter &JsonWriter::key(std::string_view Key) {
  assuming(!Stack.empty() && Stack.back().Kind == Scope::Object &&
           !Stack.back().AfterKey);
  Level &Top = Stack.back();
  if (Top.HasElement) {
    Out += ',';
  }
  Top.HasElement = true;
  Top.AfterKey = true;
  escape(Key);
  Out += ':';
  return *this;
}

JsonWriter &JsonWriter::string(std::string_view Value) {
  beforeValue();
  escape(Value);
  return *this;
}

JsonWriter &JsonWriter::number(int64_t Value) {
  beforeValue();
  Out += fmt::format("{}", Value);
  return *this;
}

JsonWriter &JsonWriter::number(uint64_t Value) {
  beforeValue();
  Out += fmt::format("{}", Value);
  return *this;
}

JsonWriter &JsonWriter::number(double Value) {
  beforeValue();
  if (std::isfinite(Value)) {
    Out += fmt::format("{}", Value);
  } else {
    Out += "null";
  }
  return *this;
}

JsonWriter &JsonWriter::boolean(bool Value) {
  beforeValue();
  Out += Value ? "true" : "false";
  return *this;
}

JsonWriter &JsonWriter::null() {
  beforeValue();
  Out += "null";
  return *this;
}

JsonWriter &JsonWriter::raw(std::string_view Json) {
  beforeValue();
  Out += Json;
  return *this;
}

std::string JsonWriter::take() {
  assuming(Stack.empty());
  std::string Result = std::move(Out);
  Out.clear();
  return Result;
}

} // namespace Agent
} // namespace WasmEdge
