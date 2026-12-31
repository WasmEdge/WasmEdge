// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/component/result.h - Shared result helpers -----===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the result helpers of the 0.2 and 0.3 hosts.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/expected.h"
#include "runtime/component/wit.h"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

/// The error case of a `result<T>` whose error carries no payload.
template <typename T>
Expected<T, Runtime::Component::WitUnit> failUnit() noexcept {
  return Unexpected<Runtime::Component::WitUnit>(Runtime::Component::WitUnit{});
}

} // namespace WasiComponent
} // namespace Host

namespace Runtime {
namespace Component {

/// Wit<E> base for an enum class E over a WIT variant whose last case is
/// `other(option<string>)`, given without text. `Labels[]` lists the others.
template <typename E> struct WitEnumVariant {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    WitVariant::Cases Cases;
    for (const char *Label : Wit<E>::Labels) {
      Cases.emplace_back(Label, std::nullopt);
    }
    Cases.emplace_back("other", Wit<std::optional<std::string>>::type(Mint));
    return WitVariant::type(Mint, std::move(Cases));
  }
  static E from(const ComponentValVariant &Val) {
    return static_cast<E>(WitVariant::value(Val).Case);
  }
  static ComponentValVariant into(E Val) noexcept {
    if (Val == E::Other) {
      return WitVariant::into(static_cast<uint32_t>(Val),
                              Wit<std::optional<std::string>>::into({}));
    }
    return WitVariant::into(static_cast<uint32_t>(Val));
  }
};

} // namespace Component
} // namespace Runtime
} // namespace WasmEdge
