// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include <string>
#include <string_view>
#include <thread>

namespace WasmEdge {
namespace Agent {

/// The standard streams of the guest: stdin reads /dev/null, and stdout and
/// stderr go to a pipe whose lines a thread logs at debug level after a label.
/// A line longer than 64 KiB is logged in pieces, each after the label. With
/// DiscardOutput the thread reads the pipe and logs nothing.
class GuestStreams {
public:
  explicit GuestStreams(std::string_view Name) : Label(Name) {}
  GuestStreams(const GuestStreams &) = delete;
  GuestStreams &operator=(const GuestStreams &) = delete;
  ~GuestStreams() noexcept;

  bool open(bool DiscardOutput) noexcept;

  int in() const noexcept { return NullFd; }
  int out() const noexcept { return WriteFd; }

private:
  static void closeFd(int &Fd) noexcept;
  static void logLines(int Fd, const std::string &Prefix, bool DiscardOutput);

  std::string Label;
  int NullFd = -1;
  int ReadFd = -1;
  int WriteFd = -1;
  std::thread Reader;
};

} // namespace Agent
} // namespace WasmEdge
