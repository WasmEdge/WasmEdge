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

constexpr OutputKind hostNativeOutputKind() noexcept {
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

/// Write Output through Encode. A regular file is replaced by a temporary
/// sibling, and a Mach-O output is signed first. A hard-linked universal Wasm
/// file is overwritten in place after Encode succeeds into memory. Any other
/// existing file, such as a FIFO, receives the stream directly.
Expect<void>
writeOutputFile(const std::filesystem::path &Output, OutputKind Kind,
                llvm::function_ref<Expect<void>(Writer &)> Encode) noexcept;

/// Publish Linked, a finished file that another linker wrote beside Output,
/// with the policy of writeOutputFile. A regular destination in the same
/// directory is replaced by Linked itself, so the bytes are not copied. Any
/// other destination receives a copy. The caller still owns the Linked path
/// and removes it if it remains.
Expect<void> publishOutputFile(const std::filesystem::path &Linked,
                               const std::filesystem::path &Output,
                               OutputKind Kind) noexcept;

struct TempFile {
  std::filesystem::path Path;
  int File = -1;
};

/// Create a new file named ".wasmedge-" plus 16 random hex digits and Suffix
/// in the directory of Output. Only the random part changes between attempts.
Expect<TempFile> createUniqueSibling(const std::filesystem::path &Output,
                                     std::string_view Suffix = {},
                                     unsigned Mode = 0666);

/// Own a temporary file: close its descriptor and remove it unless published.
class TempGuard {
public:
  TempGuard(std::filesystem::path Value, int File) noexcept;
  TempGuard(const TempGuard &) = delete;
  TempGuard &operator=(const TempGuard &) = delete;
  ~TempGuard() noexcept;

  void publish() noexcept { Published = true; }
  const std::filesystem::path &path() const noexcept { return Path; }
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
