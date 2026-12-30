// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/common/spdlog.h - Logging system -------------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the logging system linkage.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/fmt.h"
#include "common/int128.h"
#define SPDLOG_NO_EXCEPTIONS 1
#include "spdlog/spdlog.h"

namespace WasmEdge {
namespace Log {

void setLogOff();

void setTraceLoggingLevel();

void setDebugLoggingLevel();

void setInfoLoggingLevel();

void setWarnLoggingLevel();

void setErrorLoggingLevel();

void setCriticalLoggingLevel();

/// Set the logging level from a string.
/// Supported values: off, trace, debug, info, warning, error, fatal.
/// Returns true if level was set successfully, false if invalid.
bool setLoggingLevelFromString(std::string_view Level);

void setLoggingCallback(
    std::function<void(const spdlog::details::log_msg &)> Callback);

} // namespace Log
} // namespace WasmEdge
