// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/po/helper.h - Helper for Initializing Options ------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
#pragma once

#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace WasmEdge {
namespace PO {

struct Description {
  Description(std::string_view Value) noexcept : Value(std::move(Value)) {}
  std::string_view Value;
};

struct MetaVar {
  MetaVar(std::string_view Value) noexcept : Value(std::move(Value)) {}
  std::string_view Value;
};

template <typename T> struct DefaultValue {
  DefaultValue(T Value) noexcept : Value(std::move(Value)) {}
  T Value;
};

struct ZeroOrMore {};
struct OneOrMore {};

struct Hidden {};

} // namespace PO
} // namespace WasmEdge
