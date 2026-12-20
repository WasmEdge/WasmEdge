// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace WasmEdge {
namespace Agent {

/// Returns the length of the valid UTF-8 sequence at the start, or 0.
size_t utf8SequenceLength(std::string_view Text);

class JsonWriter {
public:
  JsonWriter &beginObject();
  JsonWriter &endObject();
  JsonWriter &beginArray();
  JsonWriter &endArray();
  JsonWriter &key(std::string_view Key);
  JsonWriter &string(std::string_view Value);
  JsonWriter &number(int64_t Value);
  JsonWriter &number(uint64_t Value);
  JsonWriter &number(double Value);
  JsonWriter &boolean(bool Value);
  JsonWriter &null();
  JsonWriter &raw(std::string_view Json);
  std::string take();

private:
  enum class Scope : uint8_t { Object, Array };
  struct Level {
    Scope Kind;
    bool HasElement;
    bool AfterKey;
  };

  void beforeValue();
  void escape(std::string_view Value);

  std::string Out;
  std::vector<Level> Stack;
};

} // namespace Agent
} // namespace WasmEdge
