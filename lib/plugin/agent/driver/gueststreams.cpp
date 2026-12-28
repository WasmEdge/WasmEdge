// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "driver/gueststreams.h"

#include "common/spdlog.h"
#include "core/text.h"

#include <fcntl.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

using namespace std::literals;

namespace WasmEdge {
namespace Agent {

namespace {

constexpr size_t MaxLine = 65536;

/// The length of the first piece of Text, which is longer than MaxLine: at
/// most MaxLine, and not inside a UTF-8 character.
size_t pieceLength(std::string_view Text) noexcept {
  for (size_t Length = MaxLine; Length > MaxLine - 4; --Length) {
    if ((static_cast<uint8_t>(Text[Length]) & 0xC0) != 0x80) {
      return Length;
    }
  }
  return MaxLine;
}

bool closeOnExec(int Fd) noexcept {
  return ::fcntl(Fd, F_SETFD, FD_CLOEXEC) == 0;
}

} // namespace

GuestStreams::~GuestStreams() noexcept {
  closeFd(WriteFd);
  if (Reader.joinable()) {
    Reader.join();
  }
  closeFd(ReadFd);
  closeFd(NullFd);
}

bool GuestStreams::open(bool DiscardOutput) noexcept {
  NullFd = ::open("/dev/null", O_RDONLY);
  if (NullFd < 0 || !closeOnExec(NullFd)) {
    return false;
  }
  std::array<int, 2> Fds;
  if (::pipe(Fds.data()) != 0) {
    return false;
  }
  ReadFd = Fds[0];
  WriteFd = Fds[1];
  if (!closeOnExec(ReadFd) || !closeOnExec(WriteFd)) {
    return false;
  }
  Reader = std::thread([Fd = ReadFd, DiscardOutput, this]() {
    logLines(Fd, Label, DiscardOutput);
  });
  return true;
}

void GuestStreams::closeFd(int &Fd) noexcept {
  if (Fd >= 0) {
    ::close(Fd);
    Fd = -1;
  }
}

void GuestStreams::logLines(int Fd, const std::string &Prefix,
                            bool DiscardOutput) {
  std::string Pending;
  std::array<char, 4096> Buffer;
  while (true) {
    const auto Got = ::read(Fd, Buffer.data(), Buffer.size());
    if (Got < 0 && errno == EINTR) {
      continue;
    }
    if (Got <= 0) {
      break;
    }
    if (DiscardOutput) {
      continue;
    }
    Pending.append(Buffer.data(), static_cast<size_t>(Got));
    while (true) {
      const auto End = Pending.find('\n');
      const bool IsLine = End != std::string::npos && End <= MaxLine;
      if (!IsLine && Pending.size() <= MaxLine) {
        break;
      }
      const size_t Length = IsLine ? End : pieceLength(Pending);
      spdlog::debug("{}: {}"sv, Prefix, sanitize(Pending.substr(0, Length)));
      Pending.erase(0, IsLine ? Length + 1 : Length);
    }
  }
  if (!Pending.empty()) {
    spdlog::debug("{}: {}"sv, Prefix, sanitize(Pending));
  }
}

} // namespace Agent
} // namespace WasmEdge
