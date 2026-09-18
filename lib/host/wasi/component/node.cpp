// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "host/wasi/component/node.h"

#include "common/defines.h"
#include "system/poll.h"

#include <array>
#include <cstring>

#if WASMEDGE_OS_WINDOWS
#include "system/winapi.h"
#else
#include <unistd.h>
#endif

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

namespace {

// The OS handle a wait on Node names: none without one, and on Windows, whose
// waits take sockets only, none for another node.
WASI::WasiExpect<uint64_t> getPollHandle(const WASI::VINode &Node) noexcept {
#if WASMEDGE_OS_WINDOWS
  __wasi_fdstat_t Stat;
  if (!Node.fdFdstatGet(Stat) ||
      (Stat.fs_filetype != __WASI_FILETYPE_SOCKET_STREAM &&
       Stat.fs_filetype != __WASI_FILETYPE_SOCKET_DGRAM)) {
    return WASI::WasiUnexpect(__WASI_ERRNO_NOTSUP);
  }
#endif
  return Node.getNativeHandler();
}

// Name a wait on Node: its handle, or a short while without one.
template <typename W>
void addWait(W &Wait, const WASI::VINode &Node, bool IsWrite) noexcept {
  if (auto Handle = getPollHandle(Node)) {
    Wait.Interests.push_back(PollEntry{*Handle, IsWrite, false});
  } else {
    Wait.Deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(10);
  }
}

} // namespace

WASI::WasiExpect<__wasi_filestat_t> getFdFilestat(WASI::VINode &Node) noexcept {
  __wasi_filestat_t Stat;
  std::memset(&Stat, 0, sizeof(Stat));
  EXPECTED_TRY(Node.fdFilestatGet(Stat));
  return Stat;
}

WASI::WasiExpect<__wasi_filestat_t>
getPathFilestat(std::shared_ptr<WASI::VINode> Node,
                __wasi_lookupflags_t LookupFlags,
                std::string_view Path) noexcept {
  __wasi_filestat_t Stat;
  std::memset(&Stat, 0, sizeof(Stat));
  EXPECTED_TRY(
      WASI::VINode::pathFilestatGet(std::move(Node), Path, LookupFlags, Stat));
  return Stat;
}

bool isReady(const WASI::VINode &Node, bool IsWrite) noexcept {
  auto Handle = getPollHandle(Node);
  if (!Handle) {
    return true;
  }
  std::array<PollEntry, 1> Entry{PollEntry{*Handle, IsWrite, false}};
  Poll::wait(Entry, std::chrono::steady_clock::now());
  return Entry[0].Ready;
}

Expect<void>
waitReady(Runtime::Component::CallingFrame &Frame, const WASI::VINode &Node,
          bool IsWrite,
          std::optional<std::chrono::steady_clock::time_point> Until,
          std::function<bool()> Ready) noexcept {
  auto Handle = getPollHandle(Node);
  if (!Handle) {
    return {};
  }
  return Frame.waitAny(std::move(Ready), Until,
                       {PollEntry{*Handle, IsWrite, false}});
}

void addInterest(Runtime::Instance::Component::StreamBuffer &Buffer,
                 const WASI::VINode &Node, bool IsWrite) noexcept {
  addWait(Buffer, Node, IsWrite);
}

void addInterest(Runtime::Component::HostWait &Wait, const WASI::VINode &Node,
                 bool IsWrite) noexcept {
  addWait(Wait, Node, IsWrite);
}

bool isPending(__wasi_errno_t Errno) noexcept {
  return Errno == __WASI_ERRNO_AGAIN || Errno == __WASI_ERRNO_INPROGRESS;
}

WASI::WasiExpect<void> writeAll(WASI::VINode &Node,
                                Span<const uint8_t> Data) noexcept {
  while (!Data.empty()) {
    std::array<Span<const uint8_t>, 1> IOVs{Data};
    __wasi_size_t Written = 0;
    if (auto Res = Node.fdWrite(IOVs, Written); !Res) {
      auto Handle = Node.getNativeHandler();
      if (!isPending(Res.error()) || !Handle) {
        return WASI::WasiUnexpect(Res.error());
      }
      std::array<PollEntry, 1> Entry{PollEntry{*Handle, true, false}};
      Poll::wait(Entry, std::nullopt);
      continue;
    }
    if (Written == 0) {
      return WASI::WasiUnexpect(__WASI_ERRNO_IO);
    }
    Data = Data.subspan(Written);
  }
  return {};
}

bool isTerminal(const WASI::VINode &Node) noexcept {
  auto Handle = Node.getNativeHandler();
  if (!Handle) {
    return false;
  }
#if WASMEDGE_OS_WINDOWS
  winapi::DWORD_ Mode = 0;
  return winapi::GetConsoleMode(
             reinterpret_cast<winapi::HANDLE_>(static_cast<uintptr_t>(*Handle)),
             &Mode) != 0;
#else
  return ::isatty(static_cast<int>(*Handle)) == 1;
#endif
}

} // namespace WasiComponent
} // namespace Host
} // namespace WasmEdge
