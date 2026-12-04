// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

// BUILTIN-PLUGIN: Temporarily move the wasi-logging plugin sources here until
// the new plugin architecture is ready in 0.15.0.

#include "plugin/wasi_logging/func.h"

#include "common/span.h"
#include "common/types.h"
#include "host/wasi/environ.h"
#include "host/wasi/wasimodule.h"

#include <spdlog/pattern_formatter.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WASILogging {

using namespace std::literals;

namespace {

/// Get the WASI environment of the caller, or null if it imports no WASI.
WASI::Environ *getEnviron(const Runtime::CallingFrame &Frame) noexcept {
  const auto *WasiMod = dynamic_cast<const WasiModule *>(Frame.getWASIModule());
  if (WasiMod == nullptr) {
    return nullptr;
  }
  return const_cast<WASI::Environ *>(WasiMod->getEnv());
}

/// Drop the leading "/" and "./" of a guest path, as the WASI libc does.
std::string_view stripPath(std::string_view Name) noexcept {
  while (true) {
    if (!Name.empty() && Name[0] == '/') {
      Name.remove_prefix(1);
    } else if (Name.size() >= 2 && Name[0] == '.' && Name[1] == '/') {
      Name.remove_prefix(2);
    } else if (Name == "."sv) {
      Name.remove_prefix(1);
    } else {
      return Name;
    }
  }
}

/// Find the preopened directory with the longest name containing the path, the
/// lowest file descriptor among the equal names, and make the path relative to
/// it.
WASI::WasiExpect<__wasi_fd_t> findPreopen(const WASI::Environ &WasiEnv,
                                          std::string_view &Path) noexcept {
  Path = stripPath(Path);
  bool Found = false;
  __wasi_fd_t DirFd = 0;
  std::size_t DirLen = 0;
  std::vector<uint8_t> Buffer;
  // The preopened directories take the file descriptors from 3.
  for (__wasi_fd_t Fd = 3; Fd != 0; ++Fd) {
    __wasi_prestat_t PreStat;
    if (auto Res = WasiEnv.fdPrestatGet(Fd, PreStat); !Res) {
      if (Res.error() == __WASI_ERRNO_BADF) {
        break;
      }
      continue;
    }
    Buffer.resize(EndianValue(PreStat.u.dir.pr_name_len).le());
    if (!WasiEnv.fdPrestatDirName(Fd, Buffer)) {
      continue;
    }
    const auto Name = stripPath(std::string_view(
        reinterpret_cast<const char *>(Buffer.data()), Buffer.size()));
    if (Found && Name.size() <= DirLen) {
      continue;
    }
    if (Name.empty() ||
        (Path.size() >= Name.size() && Path.substr(0, Name.size()) == Name &&
         (Path.size() == Name.size() || Path[Name.size()] == '/'))) {
      Found = true;
      DirFd = Fd;
      DirLen = Name.size();
    }
  }
  if (!Found) {
    return WASI::WasiUnexpect(__WASI_ERRNO_NOTCAPABLE);
  }
  Path = stripPath(Path.substr(DirLen));
  return DirFd;
}

/// Append the line to the file of the guest path with the rights of the caller,
/// creating the directories of the path if missing.
WASI::WasiExpect<void> appendFile(WASI::Environ *WasiEnv, std::string_view Path,
                                  std::string_view Line) noexcept {
  if (WasiEnv == nullptr) {
    return WASI::WasiUnexpect(__WASI_ERRNO_NOTCAPABLE);
  }
  EXPECTED_TRY(auto DirFd, findPreopen(*WasiEnv, Path));
  if (Path.empty()) {
    return WASI::WasiUnexpect(__WASI_ERRNO_ISDIR);
  }
  auto Open = [&]() noexcept {
    return WasiEnv->pathOpen(DirFd, Path, __WASI_LOOKUPFLAGS_SYMLINK_FOLLOW,
                             __WASI_OFLAGS_CREAT, __WASI_RIGHTS_FD_WRITE,
                             static_cast<__wasi_rights_t>(0),
                             __WASI_FDFLAGS_APPEND);
  };
  auto Fd = Open();
  if (!Fd && Fd.error() == __WASI_ERRNO_NOENT) {
    // Go up to the deepest directory of the path which exists or can be
    // created, then create the ones below it.
    const auto End = Path.rfind('/');
    auto Pos = End;
    while (Pos != std::string_view::npos) {
      auto Res = WasiEnv->pathCreateDirectory(DirFd, Path.substr(0, Pos));
      if (Res || Res.error() == __WASI_ERRNO_EXIST) {
        break;
      }
      if (Res.error() != __WASI_ERRNO_NOENT || Pos == 0) {
        return WASI::WasiUnexpect(Res);
      }
      Pos = Path.rfind('/', Pos - 1);
    }
    while (Pos != std::string_view::npos && Pos < End) {
      Pos = Path.find('/', Pos + 1);
      if (auto Res = WasiEnv->pathCreateDirectory(DirFd, Path.substr(0, Pos));
          !Res && Res.error() != __WASI_ERRNO_EXIST) {
        return WASI::WasiUnexpect(Res);
      }
    }
    Fd = Open();
  }
  if (!Fd) {
    return WASI::WasiUnexpect(Fd);
  }
  // Write the whole line, then give the file descriptor back.
  auto Write = [&]() noexcept -> WASI::WasiExpect<void> {
    Span<const uint8_t> Buffer(reinterpret_cast<const uint8_t *>(Line.data()),
                               Line.size());
    while (!Buffer.empty()) {
      __wasi_size_t NWritten = 0;
      EXPECTED_TRY(WasiEnv->fdWrite(*Fd, Span<Span<const uint8_t>>(&Buffer, 1),
                                    NWritten));
      if (NWritten == 0) {
        return WASI::WasiUnexpect(__WASI_ERRNO_IO);
      }
      Buffer = Buffer.subspan(NWritten);
    }
    return {};
  };
  auto Res = Write();
  WasiEnv->fdClose(*Fd);
  return Res;
}

} // namespace

Expect<void> Log::body(const Runtime::CallingFrame &Frame, uint32_t Level,
                       uint32_t CxtPtr, uint32_t CxtLen, uint32_t MsgPtr,
                       uint32_t MsgLen) {
  // Check memory instance from module.
  auto *MemInst = Frame.getMemoryByIndex(0);
  if (MemInst == nullptr) {
    return Unexpect(ErrCode::Value::HostFuncError);
  }

  // Get Context and Message string_view with full-extent bounds check.
  auto CxtSV = MemInst->getStringView(CxtPtr, CxtLen);
  auto MsgSV = MemInst->getStringView(MsgPtr, MsgLen);
  if (CxtSV.data() == nullptr || MsgSV.data() == nullptr) {
    return Unexpect(ErrCode::Value::HostFuncError);
  }

  // Get the spdlog level of the Logging Level
  spdlog::level::level_enum SpdlogLevel = spdlog::level::off;
  switch (static_cast<LogLevel>(Level)) {
  case LogLevel::Trace:
    SpdlogLevel = spdlog::level::trace;
    break;
  case LogLevel::Debug:
    SpdlogLevel = spdlog::level::debug;
    break;
  case LogLevel::Info:
    SpdlogLevel = spdlog::level::info;
    break;
  case LogLevel::Warn:
    SpdlogLevel = spdlog::level::warn;
    break;
  case LogLevel::Error:
    SpdlogLevel = spdlog::level::err;
    break;
  case LogLevel::Critical:
    SpdlogLevel = spdlog::level::critical;
    break;
  default:
    spdlog::error("[WasiLogging] Unrecognized Logging Level: {}"sv, Level);
    spdlog::error("[WasiLogging] Trace Level = {}"sv,
                  static_cast<uint32_t>(LogLevel::Trace));
    spdlog::error("[WasiLogging] Debug Level = {}"sv,
                  static_cast<uint32_t>(LogLevel::Debug));
    spdlog::error("[WasiLogging] Info Level = {}"sv,
                  static_cast<uint32_t>(LogLevel::Info));
    spdlog::error("[WasiLogging] Warn Level = {}"sv,
                  static_cast<uint32_t>(LogLevel::Warn));
    spdlog::error("[WasiLogging] Error Level = {}"sv,
                  static_cast<uint32_t>(LogLevel::Error));
    spdlog::error("[WasiLogging] Critical Level = {}"sv,
                  static_cast<uint32_t>(LogLevel::Critical));
    return Unexpect(ErrCode::Value::HostFuncError);
  }

  // Print Message to Stdout or Stderr
  if (CxtSV == "stdout"sv || CxtSV == ""sv) {
    Env.StdoutLogger->log(SpdlogLevel, MsgSV);
    return {};
  }
  if (CxtSV == "stderr"sv) {
    Env.StderrLogger->log(SpdlogLevel, MsgSV);
    return {};
  }

  // Any other context names a file in the WASI filesystem of the caller, which
  // is appended with the line formatted as on the console.
  spdlog::memory_buf_t Line;
  spdlog::pattern_formatter(Env.DefFormat)
      .format(spdlog::details::log_msg(
                  spdlog::string_view_t(), SpdlogLevel,
                  spdlog::string_view_t(MsgSV.data(), MsgSV.size())),
              Line);
  if (auto Res = appendFile(getEnviron(Frame), CxtSV,
                            std::string_view(Line.data(), Line.size()));
      !Res) {
    // Without the right to the file, the context is a label of the message.
    if (!Env.FileWarned.exchange(true)) {
      spdlog::warn("[WasiLogging] Cannot log into file {}: {} The file must be "
                   "under a writable directory preopened for the module. "
                   "Print the message to stdout instead."sv,
                   CxtSV, Res.error());
    }
    Env.StdoutLogger->log(SpdlogLevel, "[{}] {}"sv, CxtSV, MsgSV);
  }
  return {};
}

} // namespace WASILogging
} // namespace Host
} // namespace WasmEdge
