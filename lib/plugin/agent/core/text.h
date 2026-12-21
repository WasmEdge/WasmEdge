// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include <string>
#include <string_view>

namespace WasmEdge {
namespace Agent {

/// Removes control characters except \n and \t, and replaces invalid UTF-8
/// with U+FFFD.
std::string sanitize(std::string_view Text);

} // namespace Agent
} // namespace WasmEdge
