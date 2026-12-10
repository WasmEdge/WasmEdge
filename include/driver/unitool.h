// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/driver/unitool.h - UniTool entry point ------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the entry point for the wasmedge unified tool executable.
///
//===----------------------------------------------------------------------===//
#pragma once

namespace WasmEdge {
namespace Driver {

enum class ToolType : char {
  All,
  Compiler,
  Tool,
  Parse,
  Encode,
  Objdump,
  Strip,
  Wast,
  Wast2Json,
  Wast2Wat,
  Validate,
  Instantiate
};

int UniTool(int Argc, const char *Argv[], const ToolType ToolSelect) noexcept;

} // namespace Driver
} // namespace WasmEdge
