// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/wast/parser.h - WAST script parser -----------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// The WAST parser API. This API parses a WebAssembly script (.wast) into its
/// commands.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/errcode.h"
#include "common/filesystem.h"
#include "wast/script.h"

namespace WasmEdge {
namespace WAST {

/// Parse the WAST script file at Path into a WastScript.
///
/// \param Path The path of the script file.
/// \returns The WastScript on success, or an error code on failure.
Expect<WastScript> parseWast(const std::filesystem::path &Path);

} // namespace WAST
} // namespace WasmEdge
