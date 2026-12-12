// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "common/errcode.h"
#include "wast.h"

#include <filesystem>

namespace WasmEdge {
namespace Wast {

// Parse the JSON file of wast2json. For a component script, CoreValues is
// false: the arguments and the expected values then stay component constants.
Expect<WastScript> parseJson(const std::filesystem::path &JsonPath,
                             bool CoreValues = true);

} // namespace Wast
} // namespace WasmEdge
