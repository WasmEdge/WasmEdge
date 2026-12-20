// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "system/wake.h"

#include "common/defines.h"

#include <utility>

#if WASMEDGE_OS_LINUX || WASMEDGE_OS_MACOS
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace WasmEdge {

#if WASMEDGE_OS_LINUX || WASMEDGE_OS_MACOS

namespace {
bool setNonBlockingCloexec(int Fd) noexcept {
  const int Flags = ::fcntl(Fd, F_GETFL);
  if (Flags < 0 || ::fcntl(Fd, F_SETFL, Flags | O_NONBLOCK) < 0) {
    return false;
  }
  const int FdFlags = ::fcntl(Fd, F_GETFD);
  return FdFlags >= 0 && ::fcntl(Fd, F_SETFD, FdFlags | FD_CLOEXEC) >= 0;
}
} // namespace

Expect<WakeSource> WakeSource::create() noexcept {
  int Fds[2];
  if (::pipe(Fds) != 0) {
    return Unexpect(ErrCode::Value::HostFuncError);
  }
  if (!setNonBlockingCloexec(Fds[0]) || !setNonBlockingCloexec(Fds[1])) {
    ::close(Fds[0]);
    ::close(Fds[1]);
    return Unexpect(ErrCode::Value::HostFuncError);
  }
  return WakeSource(Fds[0], Fds[1]);
}

void WakeSource::close() noexcept {
  if (ReadFd >= 0) {
    ::close(ReadFd);
  }
  if (WriteFd >= 0) {
    ::close(WriteFd);
  }
  ReadFd = -1;
  WriteFd = -1;
}

void WakeSource::signal() const noexcept {
  if (WriteFd < 0) {
    return;
  }
  const int SavedErrno = errno;
  const char Byte = 1;
  ssize_t Res;
  do {
    Res = ::write(WriteFd, &Byte, 1);
  } while (Res < 0 && errno == EINTR);
  errno = SavedErrno;
}

bool WakeSource::drain() const noexcept {
  if (ReadFd < 0) {
    return false;
  }
  bool Pending = false;
  char Buf[64];
  while (true) {
    const ssize_t Res = ::read(ReadFd, Buf, sizeof(Buf));
    if (Res > 0) {
      Pending = true;
    } else if (Res < 0 && errno == EINTR) {
      continue;
    } else {
      break;
    }
  }
  return Pending;
}

uint64_t WakeSource::getHandle() const noexcept {
  return static_cast<uint64_t>(ReadFd);
}

#else

Expect<WakeSource> WakeSource::create() noexcept {
  return Unexpect(ErrCode::Value::HostFuncError);
}

void WakeSource::close() noexcept {}

void WakeSource::signal() const noexcept {}

bool WakeSource::drain() const noexcept { return false; }

uint64_t WakeSource::getHandle() const noexcept {
  return static_cast<uint64_t>(ReadFd);
}

#endif

WakeSource::WakeSource(WakeSource &&Other) noexcept
    : ReadFd(std::exchange(Other.ReadFd, -1)),
      WriteFd(std::exchange(Other.WriteFd, -1)) {}

WakeSource &WakeSource::operator=(WakeSource &&Other) noexcept {
  if (this != &Other) {
    close();
    ReadFd = std::exchange(Other.ReadFd, -1);
    WriteFd = std::exchange(Other.WriteFd, -1);
  }
  return *this;
}

WakeSource::~WakeSource() noexcept { close(); }

} // namespace WasmEdge
