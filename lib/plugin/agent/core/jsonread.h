// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "experimental/expected.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <simdjson.h>
#include <string>
#include <string_view>

namespace WasmEdge {
namespace Agent {

inline constexpr size_t MaxJsonBytes = 16 * 1024 * 1024;

class JsonDoc {
public:
  static cxx20::expected<JsonDoc, std::string> parse(std::string_view Json);

  JsonDoc(JsonDoc &&) noexcept = default;
  JsonDoc &operator=(JsonDoc &&) noexcept = default;
  JsonDoc(const JsonDoc &) = delete;
  JsonDoc &operator=(const JsonDoc &) = delete;
  ~JsonDoc() = default;

  simdjson::dom::element root() const { return Root; }

private:
  JsonDoc(std::unique_ptr<simdjson::dom::parser> P, simdjson::dom::element R)
      : Parser(std::move(P)), Root(R) {}

  std::unique_ptr<simdjson::dom::parser> Parser;
  simdjson::dom::element Root;
};

std::string minify(simdjson::dom::element E);
bool isJsonObject(std::string_view Json);

std::optional<std::string_view> getString(simdjson::dom::element E,
                                          std::string_view Key);
std::optional<uint32_t> getU32(simdjson::dom::element E, std::string_view Key);
std::optional<uint64_t> getU64(simdjson::dom::element E, std::string_view Key);
std::optional<bool> getBool(simdjson::dom::element E, std::string_view Key);
std::optional<simdjson::dom::object> getObject(simdjson::dom::element E,
                                               std::string_view Key);
std::optional<simdjson::dom::array> getArray(simdjson::dom::element E,
                                             std::string_view Key);

} // namespace Agent
} // namespace WasmEdge
