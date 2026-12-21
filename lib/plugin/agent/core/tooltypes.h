// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "core/inference.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace WasmEdge {
namespace Agent {

struct ToolAnnotations {
  std::optional<bool> ReadOnly, Destructive, Idempotent, OpenWorld;
};
struct SemverVersion {
  uint64_t Major = 0, Minor = 0, Patch = 0;
  std::optional<std::string> Pre, Build;
};
struct ToolVersion {
  enum class Kind : uint8_t { Semver, Hash, Other };
  Kind Case = Kind::Other;
  SemverVersion Semver;
  std::string Text;
};
struct OfferedTool {
  ToolDef Def;
  ToolAnnotations Annotations;
  std::optional<ToolVersion> Version;
};
struct ToolResponse {
  std::vector<ToolOutput> Output;
  std::optional<std::string> Structured;
  bool IsError = false;
};
struct DispatchError {
  enum class Kind : uint8_t {
    UnknownTool,
    InvalidArguments,
    Upstream,
    Denied,
    Cancelled,
    TimedOut,
    Other
  };
  Kind Case = Kind::Other;
  std::string Text;
};
struct OutcomeError {
  enum class Kind : uint8_t { Upstream, Cancelled, TimedOut, Other };
  Kind Case = Kind::Other;
  std::string Text;
};
struct CallError {
  bool Dispatched = false;
  DispatchError NotDispatched;
  OutcomeError Unknown;
};
struct ListError {
  enum class Kind : uint8_t { Unavailable, Denied, Other };
  Kind Case = Kind::Other;
  std::string Text;
};

} // namespace Agent
} // namespace WasmEdge
