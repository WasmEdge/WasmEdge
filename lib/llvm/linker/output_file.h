// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "common/defines.h"
#include "common/errcode.h"
#include "common/span.h"

#include <llvm/ADT/STLExtras.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace WasmEdge {
namespace LLVM {
namespace Linker {

class Writer;

enum class OutputKind : uint8_t { UniversalWasm, ELF, MachO, PE };

constexpr OutputKind getHostNativeOutputKind() noexcept {
#if WASMEDGE_OS_LINUX
  return OutputKind::ELF;
#elif WASMEDGE_OS_MACOS
  return OutputKind::MachO;
#elif WASMEDGE_OS_WINDOWS
  return OutputKind::PE;
#else
#error Unsupported operating system!
#endif
}

namespace Internal {
Expect<void> publishAtomically(const std::filesystem::path &Temporary,
                               const std::filesystem::path &Output) noexcept;
constexpr bool hostPublishesUnsignedMachO() noexcept {
#if WASMEDGE_OS_MACOS && defined(__aarch64__)
  return false;
#else
  return true;
#endif
}
Expect<void>
publishMachO(const std::filesystem::path &Temporary,
             const std::filesystem::path &Output,
             const std::filesystem::path &SignExecutable,
             bool PublishUnsigned = hostPublishesUnsignedMachO()) noexcept;
} // namespace Internal

/// Write Output through Encode, through a temporary sibling for a regular file.
/// A hard-linked universal Wasm file and a FIFO are written in place.
Expect<void>
writeOutputFile(const std::filesystem::path &Output, OutputKind Kind,
                llvm::function_ref<Expect<void>(Writer &)> Encode) noexcept;

/// Publish Linked, a file that another linker wrote beside Output, as
/// writeOutputFile does. The caller removes Linked if it remains.
Expect<void> publishOutputFile(const std::filesystem::path &Linked,
                               const std::filesystem::path &Output,
                               OutputKind Kind) noexcept;

struct TempFile {
  std::filesystem::path Path;
  int File = -1;
};

/// Create a new file named Prefix plus 16 random hex digits and Suffix in the
/// directory of Output. Only the random part changes between attempts.
Expect<TempFile> createUniqueSibling(const std::filesystem::path &Output,
                                     std::string_view Suffix = {},
                                     unsigned Mode = 0666,
                                     std::string_view Prefix = ".wasmedge-");

/// Own a temporary file: close its descriptor and remove it unless published.
class TempGuard {
public:
  TempGuard(std::filesystem::path Value, int File) noexcept;
  TempGuard(const TempGuard &) = delete;
  TempGuard &operator=(const TempGuard &) = delete;
  ~TempGuard() noexcept;

  void publish() noexcept { Published = true; }
  const std::filesystem::path &getPath() const noexcept { return Path; }
  int release() noexcept {
    const int Result = File;
    File = -1;
    return Result;
  }

private:
  std::filesystem::path Path;
  int File;
  bool Published = false;
};

/// Run Program with Arguments and wait for it. Fail unless it exits with 0.
/// On failure, Reason receives the launch error or the exit status.
Expect<void> runProcess(const std::string &Program,
                        Span<const std::string> Arguments,
                        std::string *Reason = nullptr) noexcept;

} // namespace Linker
} // namespace LLVM
} // namespace WasmEdge
