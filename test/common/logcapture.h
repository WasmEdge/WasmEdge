// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/common/logcapture.h - Log of one scope --------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains a class that collects the warnings and the errors of one
/// scope in place of their output.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/spdlog.h"

#include <string>
#include <vector>

namespace WasmEdge {

class LogCapture {
public:
  LogCapture() : Level(spdlog::get_level()) {
    Log::setLoggingCallback([this](const spdlog::details::log_msg &Msg) {
      if (Msg.level == spdlog::level::warn) {
        Warnings.emplace_back(Msg.payload.data(), Msg.payload.size());
      } else if (Msg.level > spdlog::level::warn) {
        Errors.emplace_back(Msg.payload.data(), Msg.payload.size());
      }
    });
  }
  ~LogCapture() {
    Log::setLoggingCallback(nullptr);
    spdlog::set_level(Level);
  }
  LogCapture(const LogCapture &) = delete;
  LogCapture &operator=(const LogCapture &) = delete;

  /// All lines of `Lines` in one string.
  static std::string join(const std::vector<std::string> &Lines) {
    std::string Text;
    for (const auto &Line : Lines) {
      Text += Line + '\n';
    }
    return Text;
  }

  std::vector<std::string> Warnings, Errors;

private:
  spdlog::level::level_enum Level;
};

} // namespace WasmEdge
