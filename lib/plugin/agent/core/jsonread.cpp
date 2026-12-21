// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/jsonread.h"

#include <limits>
#include <utility>

namespace WasmEdge {
namespace Agent {

cxx20::expected<JsonDoc, std::string> JsonDoc::parse(std::string_view Json) {
  if (Json.size() > MaxJsonBytes) {
    return cxx20::unexpected(std::string("JSON input is larger than 16 MiB"));
  }
  auto P = std::make_unique<simdjson::dom::parser>();
  simdjson::dom::element Root;
  if (auto Err = P->parse(Json.data(), Json.size()).get(Root); Err) {
    return cxx20::unexpected(std::string(simdjson::error_message(Err)));
  }
  return JsonDoc(std::move(P), Root);
}

std::string minify(simdjson::dom::element E) { return simdjson::minify(E); }

bool isJsonObject(std::string_view Json) {
  auto Doc = JsonDoc::parse(Json);
  return Doc && Doc->root().is_object();
}

namespace {

template <typename T>
std::optional<T> getAs(simdjson::dom::element E, std::string_view Key) {
  simdjson::dom::object Obj;
  if (E.get(Obj)) {
    return std::nullopt;
  }
  simdjson::dom::element Field;
  if (Obj[Key].get(Field)) {
    return std::nullopt;
  }
  T Value;
  if (Field.get(Value)) {
    return std::nullopt;
  }
  return Value;
}

} // namespace

std::optional<std::string_view> getString(simdjson::dom::element E,
                                          std::string_view Key) {
  return getAs<std::string_view>(E, Key);
}

std::optional<uint32_t> getU32(simdjson::dom::element E, std::string_view Key) {
  auto Value = getAs<uint64_t>(E, Key);
  if (!Value || *Value > std::numeric_limits<uint32_t>::max()) {
    return std::nullopt;
  }
  return static_cast<uint32_t>(*Value);
}

std::optional<uint64_t> getU64(simdjson::dom::element E, std::string_view Key) {
  return getAs<uint64_t>(E, Key);
}

std::optional<bool> getBool(simdjson::dom::element E, std::string_view Key) {
  return getAs<bool>(E, Key);
}

std::optional<simdjson::dom::object> getObject(simdjson::dom::element E,
                                               std::string_view Key) {
  return getAs<simdjson::dom::object>(E, Key);
}

std::optional<simdjson::dom::array> getArray(simdjson::dom::element E,
                                             std::string_view Key) {
  return getAs<simdjson::dom::array>(E, Key);
}

} // namespace Agent
} // namespace WasmEdge
