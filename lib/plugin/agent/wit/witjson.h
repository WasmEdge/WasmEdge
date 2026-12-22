// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "common/component_variant.h"
#include "core/tooltypes.h"
#include "experimental/expected.hpp"
#include "wit/shape.h"

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace WasmEdge {
namespace Agent {

/// The descriptions taken from the docs package.
struct ShapeDocs {
  std::optional<std::string> Function;
  /// By WIT parameter name.
  std::map<std::string, std::string> Params;
  /// For a record, variant, enum or flags, keyed by its sorted label list.
  std::map<std::vector<std::string>, std::map<std::string, std::string>> Items;
};

/// The JSON Schema of the argument object of a function.
std::string inputSchema(const FuncShape &Func, const ShapeDocs &Docs);
/// The parameter values of a function from its argument object. An error
/// names the path of the bad value, such as `args.to`.
cxx20::expected<std::vector<ComponentValVariant>, std::string>
argumentsFromJson(const FuncShape &Func, std::string_view Json);
/// The compact JSON of a value.
std::string valueToJson(const WitShape &Shape,
                        const ComponentValVariant &Value);
/// The tool response of the result of a function.
ToolResponse responseOf(const FuncShape &Func,
                        const std::optional<ComponentValVariant> &Result);

} // namespace Agent
} // namespace WasmEdge
