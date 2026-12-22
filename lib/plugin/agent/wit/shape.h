// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "common/component_valtype.h"
#include "runtime/instance/component/component.h"
#include "runtime/instance/component/function.h"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Agent {

/// The structure of a WIT value type, as the JSON translation needs it.
struct WitShape {
  enum class Kind : uint8_t {
    Bool,
    S8,
    U8,
    S16,
    U16,
    S32,
    U32,
    S64,
    U64,
    F32,
    F64,
    Char,
    String,
    List,
    Tuple,
    Record,
    Variant,
    Enum,
    Flags,
    Option,
    Result,
    Unsupported
  };
  Kind Case = Kind::Unsupported;
  /// The fields of a record, the cases of a variant or an enum, or the flags.
  std::vector<std::string> Labels;
  /// The fields, the tuple items, the case payloads, the list or option
  /// element at [0], or the result ok at [0] and err at [1].
  std::vector<std::optional<WitShape>> Items;
  /// The length of a fixed-length list.
  std::optional<uint32_t> FixedLength;
  /// The reason, for an unsupported shape.
  std::string Why;
};

struct FuncShape {
  std::vector<std::pair<std::string, WitShape>> Params;
  std::optional<WitShape> Result;
  bool Async = false;
};

WitShape shapeOf(const Runtime::Instance::ComponentInstance &TypeInst,
                 const ComponentValType &Type);
FuncShape shapeOf(const Runtime::Instance::ComponentFunctionInstance &Func);
/// Empty when every shape is offered, else the reason.
std::optional<std::string> unsupportedPart(const FuncShape &Func);

} // namespace Agent
} // namespace WasmEdge
