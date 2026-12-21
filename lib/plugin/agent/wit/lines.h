// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "core/inference.h"
#include "core/run.h"

#include <string>
#include <string_view>

namespace WasmEdge {
namespace Agent {

/// The cosmonic:agent 0.4 line, whose `effort` is an enum.
struct Line04 {
  static constexpr std::string_view Version = "0.4.7";
  static constexpr bool EffortIsEnum = true;
};
/// The cosmonic:agent 0.5 line, whose `effort` is a variant with `other`.
struct Line05 {
  static constexpr std::string_view Version = "0.5.0";
  static constexpr bool EffortIsEnum = false;
};

/// The WIT label of an effort level, or the text of `other`.
template <typename L> struct EffortOf {
  std::string Name;
};
template <typename L> struct ChatOptionsOf {
  ChatOptions Value;
};
template <typename L> struct RunOptionsOf {
  RunOptions Value;
};

/// The interface name of a line, for example "cosmonic:agent/chat@0.5.0".
template <typename L> std::string interfaceName(std::string_view Interface) {
  std::string Name = "cosmonic:agent/";
  Name.append(Interface);
  Name.push_back('@');
  Name.append(L::Version);
  return Name;
}

} // namespace Agent
} // namespace WasmEdge
