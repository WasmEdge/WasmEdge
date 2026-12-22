// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "core/inference.h"
#include "experimental/expected.hpp"
#include "options/options.h"
#include "wit/shape.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace WasmEdge {
namespace Agent {

class ToolStore;

/// A function of a typed tool that the model is offered.
struct TypedFunction {
  /// iface#func, as ComponentVM::execute takes it.
  std::string Export;
  /// The bare interface name, such as temperature.
  std::string Interface;
  /// The WIT name.
  std::string Function;
  FuncShape Shape;
  bool Freeform = false;
  /// The name, description and input.
  ToolDef Def;
};

/// A tool component, loaded and checked once.
struct LoadedTool {
  enum class Kind : uint8_t { Typed, Provider04, Provider05 };
  ToolSpec Spec;
  std::vector<uint8_t> Bytes;
  Kind Case = Kind::Typed;
  /// Typed only.
  std::vector<TypedFunction> Functions;
  /// Providers only.
  std::string ListExport, CallExport;
};

/// Called with the tool store before loadTool instantiates it, and with null
/// once the instantiation ends, so that another thread can stop it.
using StartWatch = std::function<void(ToolStore *)>;

/// Reads the tool of Spec and its docs, links it in a tool store once, and
/// lists the functions it offers.
cxx20::expected<LoadedTool, std::string> loadTool(const ToolSpec &Spec,
                                                  const StartWatch &Watch = {});
/// Sets each Def.Name, with the collision rules. Fails on a collision that
/// stays after the prefix.
cxx20::expected<void, std::string> nameTools(std::vector<LoadedTool> &Tools);

} // namespace Agent
} // namespace WasmEdge
