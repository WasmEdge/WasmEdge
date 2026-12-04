// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "linker/output_file.h"

#include "common/defines.h"
#include "common/filesystem.h"
#include "common/spdlog.h"
#include "linker/writer.h"

#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Process.h>
#include <llvm/Support/Signals.h>

#include <array>
#include <cstdio>
#include <string>
#include <system_error>
#include <utility>
#include <vector>
#if !WASMEDGE_OS_WINDOWS
#include <cerrno>
#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

namespace WasmEdge {
namespace LLVM {
namespace Linker {

using namespace std::literals;

Expect<TempFile> createUniqueSibling(const std::filesystem::path &Output,
                                     std::string_view Suffix, unsigned Mode) {
  constexpr unsigned Attempts = 128;
  const auto Directory = Output.parent_path();
  std::error_code Error;
  for (unsigned Attempt = 0; Attempt < Attempts; ++Attempt) {
    std::array<char, 17> Random{};
    std::snprintf(Random.data(), Random.size(), "%08x%08x",
                  llvm::sys::Process::GetRandomNumber(),
                  llvm::sys::Process::GetRandomNumber());
    const std::string Path =
        u8string(Directory / u8path(".wasmedge-" + std::string(Random.data()) +
                                    std::string(Suffix)));
    int File = -1;
    Error = llvm::sys::fs::openFileForWrite(
        Path, File, llvm::sys::fs::CD_CreateNew, llvm::sys::fs::OF_None, Mode);
    if (Error == std::errc::file_exists)
      continue;
    if (Error) {
      spdlog::error("cannot create a temporary file in {}: {}"sv,
                    u8string(Directory), Error.message());
      return Unexpect(ErrCode::Value::IllegalPath);
    }
    llvm::sys::RemoveFileOnSignal(Path);
    return TempFile{u8path(Path), File};
  }
  spdlog::error("cannot create a temporary file in {}: {}"sv,
                u8string(Directory), Error.message());
  return Unexpect(ErrCode::Value::IllegalPath);
}

namespace {

Expect<void> linkError() noexcept {
  return Unexpect(ErrCode::Value::IllegalPath);
}

#if !WASMEDGE_OS_WINDOWS
constexpr mode_t PermissionBits = 07777;
#endif

Unexpected<ErrCode> stageError(std::string_view Stage) noexcept {
  spdlog::error("native linker: {} failed"sv, Stage);
  return Unexpect(ErrCode::Value::IllegalPath);
}

template <typename T>
Expect<T> logStage(Expect<T> Result, std::string_view Stage) noexcept {
  if (!Result)
    spdlog::error("native linker: {} failed"sv, Stage);
  return Result;
}

Expect<uint32_t> prepareSigningCopy(const std::filesystem::path &Source,
                                    int Destination) noexcept {
#if WASMEDGE_OS_WINDOWS
  static_cast<void>(Source);
  static_cast<void>(Destination);
  return Unexpect(ErrCode::Value::IllegalPath);
#else
  const int SourceFile = ::open(Source.c_str(), O_RDONLY);
  if (SourceFile == -1)
    return Unexpect(ErrCode::Value::IllegalPath);
  struct Guard {
    int File;
    ~Guard() { llvm::sys::Process::SafelyCloseFileDescriptor(File); }
  } SourceGuard{SourceFile};
  struct stat SourceStat{};
  if (::fstat(SourceFile, &SourceStat) != 0 ||
      ::ftruncate(Destination, 0) != 0 || ::lseek(Destination, 0, SEEK_SET) < 0)
    return Unexpect(ErrCode::Value::IllegalPath);
  std::array<char, 16384> Buffer;
  while (true) {
    ssize_t Read = -1;
    do {
      Read = ::read(SourceFile, Buffer.data(), Buffer.size());
    } while (Read == -1 && errno == EINTR);
    if (Read == 0) {
      if (::fchmod(Destination, SourceStat.st_mode & PermissionBits) != 0)
        return Unexpect(ErrCode::Value::IllegalPath);
      return static_cast<uint32_t>(SourceStat.st_mode & PermissionBits);
    }
    if (Read < 0)
      return Unexpect(ErrCode::Value::IllegalPath);
    ssize_t Written = 0;
    while (Written < Read) {
      ssize_t Result = -1;
      do {
        Result = ::write(Destination, Buffer.data() + Written,
                         static_cast<size_t>(Read - Written));
      } while (Result == -1 && errno == EINTR);
      if (Result <= 0)
        return Unexpect(ErrCode::Value::IllegalPath);
      Written += Result;
    }
  }
#endif
}

Expect<uint32_t> signingMode(const std::filesystem::path &Path) noexcept {
#if WASMEDGE_OS_WINDOWS
  static_cast<void>(Path);
  return Unexpect(ErrCode::Value::IllegalPath);
#else
  struct stat Status{};
  if (::stat(Path.c_str(), &Status) != 0)
    return Unexpect(ErrCode::Value::IllegalPath);
  return static_cast<uint32_t>(Status.st_mode & PermissionBits);
#endif
}

Expect<void> restoreSigningMode(const std::filesystem::path &Path,
                                uint32_t Mode) noexcept {
#if WASMEDGE_OS_WINDOWS
  static_cast<void>(Path);
  static_cast<void>(Mode);
  return linkError();
#else
  if (::chmod(Path.c_str(), static_cast<mode_t>(Mode)) != 0)
    return linkError();
  return {};
#endif
}

Expect<void> signMachO(const std::filesystem::path &Path,
                       const std::filesystem::path &SignExecutable) noexcept {
  try {
    const std::array<std::string, 6> Arguments{
        "--force"s,      "--sign"s,          "-"s,
        "--identifier"s, "libwasmedge-aot"s, Path.string()};
    return runProcess(SignExecutable.string(), Arguments);
  } catch (...) {
    return linkError();
  }
}

std::optional<Expect<void>>
trySignAndPublish(const std::filesystem::path &Temporary,
                  const std::filesystem::path &Output,
                  const std::filesystem::path &SignExecutable) {
  auto SignTemp = createUniqueSibling(Temporary);
  if (!SignTemp)
    return std::nullopt;
  TempGuard SignGuard(std::move(SignTemp->Path), SignTemp->File);
  const auto Prepared = prepareSigningCopy(Temporary, SignTemp->File);
  if (!Prepared)
    return std::nullopt;
  if (llvm::sys::Process::SafelyCloseFileDescriptor(SignGuard.release()))
    return std::nullopt;
  if (!signMachO(SignGuard.path(), SignExecutable) ||
      !restoreSigningMode(SignGuard.path(), *Prepared))
    return std::nullopt;
  std::error_code Error;
  std::filesystem::remove(Temporary, Error);
  if (Error)
    return std::nullopt;
  auto Published = Internal::publishAtomically(SignGuard.path(), Output);
  if (Published)
    SignGuard.publish();
  return Published;
}

} // namespace

Expect<void>
Internal::publishAtomically(const std::filesystem::path &Temporary,
                            const std::filesystem::path &Output) noexcept {
  try {
    TempGuard Cleanup(Temporary, -1);
#if WASMEDGE_OS_WINDOWS
    if (llvm::sys::fs::rename(u8string(Temporary), u8string(Output)))
      return linkError();
#else
    std::error_code Error;
    std::filesystem::rename(Temporary, Output, Error);
    if (Error)
      return linkError();
#endif
    Cleanup.publish();
    return {};
  } catch (...) {
    return linkError();
  }
}

Expect<void> Internal::publishMachO(const std::filesystem::path &Temporary,
                                    const std::filesystem::path &Output,
                                    const std::filesystem::path &SignExecutable,
                                    bool PublishUnsigned) noexcept {
  try {
    if (!PublishUnsigned) {
      TempGuard Cleanup(Temporary, -1);
      const auto Mode = signingMode(Temporary);
      if (!Mode || !signMachO(Temporary, SignExecutable) ||
          !restoreSigningMode(Temporary, *Mode))
        return stageError("Mach-O signing"sv);
      Cleanup.publish();
      return publishAtomically(Temporary, Output);
    }
    if (auto Signed = trySignAndPublish(Temporary, Output, SignExecutable))
      return *Signed;
    spdlog::warn(
        "native linker: Mach-O signing failed; publishing unsigned output"sv);
    return publishAtomically(Temporary, Output);
  } catch (...) {
    return linkError();
  }
}

namespace {

enum class OutputMode : uint8_t { Replace, Stream, Overwrite };

struct OutputTarget {
  std::filesystem::path Path;
  OutputMode Mode = OutputMode::Replace;
};

Expect<OutputTarget> resolveOutput(const std::filesystem::path &Output,
                                   OutputKind Kind) {
  constexpr unsigned SymlinkHopLimit = 40;
  std::error_code Error;
  OutputTarget Result{Output};
  for (unsigned Hops = 0;; ++Hops) {
    const auto LinkStatus = std::filesystem::symlink_status(Result.Path, Error);
    if (!std::filesystem::is_symlink(LinkStatus))
      break;
    if (Hops == SymlinkHopLimit)
      return stageError("output symlink resolution"sv);
    auto Link = std::filesystem::read_symlink(Result.Path, Error);
    if (Error)
      return stageError("output symlink resolution"sv);
    Result.Path =
        Link.is_absolute() ? std::move(Link) : Result.Path.parent_path() / Link;
  }
  const auto Status = std::filesystem::status(Result.Path, Error);
  if (Status.type() == std::filesystem::file_type::not_found)
    return Result;
  if (Error)
    return stageError("output status"sv);
  if (llvm::sys::fs::access(u8string(Result.Path),
                            llvm::sys::fs::AccessMode::Write))
    return stageError("output write permission check"sv);
  if (!std::filesystem::is_regular_file(Status)) {
    if (Kind == OutputKind::MachO) {
      spdlog::error(
          "native linker: cannot sign Mach-O output to a non-regular file"sv);
      return Unexpect(ErrCode::Value::IllegalPath);
    }
    Result.Mode = OutputMode::Stream;
  } else if (Kind == OutputKind::UniversalWasm) {
    const auto Links = std::filesystem::hard_link_count(Result.Path, Error);
    if (Error)
      return stageError("output status"sv);
    if (Links > 1)
      Result.Mode = OutputMode::Overwrite;
  }
  return Result;
}

Expect<void> writeInPlace(const OutputTarget &Target,
                          llvm::function_ref<Expect<void>(Writer &)> Encode) {
  std::vector<Byte> Encoded;
  if (Target.Mode == OutputMode::Overwrite) {
    Writer BufferWriter(Encoded);
    EXPECTED_TRY(Encode(BufferWriter));
  }
  int File = -1;
  if (llvm::sys::fs::openFileForWrite(u8string(Target.Path), File,
                                      Target.Mode == OutputMode::Overwrite
                                          ? llvm::sys::fs::CD_CreateAlways
                                          : llvm::sys::fs::CD_OpenExisting,
                                      llvm::sys::fs::OF_None))
    return stageError("output open"sv);
  Writer OutputWriter(File);
  if (Target.Mode == OutputMode::Overwrite) {
    EXPECTED_TRY(logStage(OutputWriter.write(Encoded), "output write"sv));
  } else {
    EXPECTED_TRY(Encode(OutputWriter));
  }
  return logStage(OutputWriter.close(), "output close"sv);
}

Expect<void>
writeOutputFileImpl(const std::filesystem::path &Output, OutputKind Kind,
                    llvm::function_ref<Expect<void>(Writer &)> Encode) {
  EXPECTED_TRY(const auto Target, resolveOutput(Output, Kind));
  if (Target.Mode != OutputMode::Replace)
    return writeInPlace(Target, Encode);
  const unsigned Mode = Kind == OutputKind::UniversalWasm ? 0666 : 0777;
  EXPECTED_TRY(auto Temp, logStage(createUniqueSibling(Target.Path, {}, Mode),
                                   "temporary output creation"sv));
  TempGuard Guard(std::move(Temp.Path), Temp.File);
#if !WASMEDGE_OS_WINDOWS
  struct stat DestinationStat{};
  if (::stat(Target.Path.c_str(), &DestinationStat) == 0 &&
      ::fchmod(Temp.File, DestinationStat.st_mode & PermissionBits) != 0)
    return stageError("output permission copy"sv);
#endif
  {
    Writer OutputWriter(Guard.release());
    EXPECTED_TRY(Encode(OutputWriter));
    EXPECTED_TRY(logStage(OutputWriter.close(), "output close"sv));
  }
#if WASMEDGE_OS_MACOS
  if (Kind == OutputKind::MachO) {
    EXPECTED_TRY(logStage(
        Internal::publishMachO(Guard.path(), Target.Path, "/usr/bin/codesign"),
        "Mach-O signing and publication"sv));
    Guard.publish();
    return {};
  }
#endif
  EXPECTED_TRY(logStage(Internal::publishAtomically(Guard.path(), Target.Path),
                        "output publication"sv));
  Guard.publish();
  return {};
}

Expect<void> publishOutputFileImpl(const std::filesystem::path &Linked,
                                   const std::filesystem::path &Output,
                                   OutputKind Kind) {
  EXPECTED_TRY(const auto Target, resolveOutput(Output, Kind));
  if (Target.Mode != OutputMode::Replace ||
      Linked.parent_path() != Target.Path.parent_path()) {
    auto Bytes = llvm::MemoryBuffer::getFile(u8string(Linked));
    if (!Bytes)
      return stageError("linked output read"sv);
    const Span<const Byte> Content(
        reinterpret_cast<const Byte *>((*Bytes)->getBufferStart()),
        (*Bytes)->getBufferSize());
    return writeOutputFileImpl(Output, Kind, [&](Writer &OutputWriter) {
      return OutputWriter.write(Content);
    });
  }
#if !WASMEDGE_OS_WINDOWS
  struct stat DestinationStat{};
  if (::stat(Target.Path.c_str(), &DestinationStat) == 0 &&
      ::chmod(Linked.c_str(), DestinationStat.st_mode & PermissionBits) != 0)
    return stageError("output permission copy"sv);
#endif
#if WASMEDGE_OS_MACOS
  if (Kind == OutputKind::MachO)
    return logStage(
        Internal::publishMachO(Linked, Target.Path, "/usr/bin/codesign"),
        "Mach-O signing and publication"sv);
#endif
  return logStage(Internal::publishAtomically(Linked, Target.Path),
                  "output publication"sv);
}

} // namespace

Expect<void> publishOutputFile(const std::filesystem::path &Linked,
                               const std::filesystem::path &Output,
                               OutputKind Kind) noexcept {
  try {
    return publishOutputFileImpl(Linked, Output, Kind);
  } catch (...) {
    return linkError();
  }
}

Expect<void>
writeOutputFile(const std::filesystem::path &Output, OutputKind Kind,
                llvm::function_ref<Expect<void>(Writer &)> Encode) noexcept {
  try {
    return writeOutputFileImpl(Output, Kind, Encode);
  } catch (...) {
    return linkError();
  }
}

TempGuard::TempGuard(std::filesystem::path Value, int File) noexcept
    : Path(std::move(Value)), File(File) {}

TempGuard::~TempGuard() noexcept {
  if (File != -1)
    llvm::sys::Process::SafelyCloseFileDescriptor(File);
  if (!Published) {
    std::error_code Error;
    std::filesystem::remove(Path, Error);
  }
  llvm::sys::DontRemoveFileOnSignal(u8string(Path));
}

Expect<void> runProcess(const std::string &Program,
                        Span<const std::string> Arguments) noexcept {
#if WASMEDGE_OS_WINDOWS
  static_cast<void>(Program);
  static_cast<void>(Arguments);
  return Unexpect(ErrCode::Value::IllegalPath);
#else
  try {
    std::vector<const char *> Argv;
    Argv.reserve(Arguments.size() + 2);
    Argv.push_back(Program.c_str());
    for (const auto &Argument : Arguments)
      Argv.push_back(Argument.c_str());
    Argv.push_back(nullptr);
    pid_t Child = -1;
    if (::posix_spawn(&Child, Program.c_str(), nullptr, nullptr,
                      const_cast<char *const *>(Argv.data()), environ) != 0)
      return Unexpect(ErrCode::Value::IllegalPath);
    int Status = 0;
    while (::waitpid(Child, &Status, 0) == -1) {
      if (errno != EINTR)
        return Unexpect(ErrCode::Value::IllegalPath);
    }
    if (!WIFEXITED(Status) || WEXITSTATUS(Status) != 0)
      return Unexpect(ErrCode::Value::IllegalPath);
    return {};
  } catch (...) {
    return Unexpect(ErrCode::Value::IllegalPath);
  }
#endif
}

} // namespace Linker
} // namespace LLVM
} // namespace WasmEdge
