// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "common/span.h"
#include "experimental/expected.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <string>

namespace WasmEdge {
namespace Agent {

/// The docs of a WIT package, from its `package-docs` custom section.
struct PackageDocs {
  struct Type {
    std::map<std::string, std::string> Items;
  };
  struct Interface {
    std::optional<std::string> Docs;
    /// By WIT function name.
    std::map<std::string, std::string> Funcs;
    /// By WIT type name.
    std::map<std::string, Type> Types;
  };
  /// By bare interface name.
  std::map<std::string, Interface> Interfaces;
};

/// The docs of the `package-docs` section of a component or module.
cxx20::expected<PackageDocs, std::string>
readPackageDocs(Span<const uint8_t> Wasm);

} // namespace Agent
} // namespace WasmEdge
