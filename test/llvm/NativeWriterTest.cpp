// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4244)
#endif
#include <llvm/Support/JSON.h>
#ifdef _MSC_VER
#pragma warning(pop)
#endif

#include "LinkerTestUtils.h"
#include "linker/compact_unwind.h"
#include "linker/eh_frame.h"
#include "linker/elf_writer.h"
#include "linker/macho_writer.h"
#include "linker/native_linker.h"
#include "linker/pe_writer.h"
#include "linker/relocation.h"
#include "linker/universal_wasm_writer.h"
#include "linker/writer.h"

#include "common/filesystem.h"
#include "common/spdlog.h"

#include <gtest/gtest.h>

#include <llvm/BinaryFormat/COFF.h>
#include <llvm/BinaryFormat/ELF.h>
#include <llvm/BinaryFormat/MachO.h>
#include <llvm/Object/COFF.h>
#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/FileSystem.h>
#if LLVM_VERSION_MAJOR < 12
#include <llvm/Support/MemoryBuffer.h>
#else
#include <llvm/Support/MemoryBufferRef.h>
#endif
#include <llvm/Support/Process.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>
#if WASMEDGE_OS_WINDOWS
#include <io.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

using namespace WasmEdge::LLVM::Linker;
using namespace WasmEdge::LLVM::Test;

static_assert(!std::is_move_constructible_v<Writer>);

class ScopedLoggingCallback {
public:
  explicit ScopedLoggingCallback(std::vector<std::string> &Logs)
      : Logger(spdlog::default_logger()), Level(spdlog::get_level()) {
    WasmEdge::Log::setLoggingCallback(
        [&](const spdlog::details::log_msg &Value) {
          Logs.emplace_back(Value.payload.data(), Value.payload.size());
        });
    WasmEdge::Log::setWarnLoggingLevel();
  }

  ~ScopedLoggingCallback() {
    spdlog::set_default_logger(Logger);
    spdlog::set_level(Level);
  }

private:
  std::shared_ptr<spdlog::logger> Logger;
  spdlog::level::level_enum Level;
};

#if WASMEDGE_OS_WINDOWS
class ScopedInvalidParameterHandler {
public:
  ScopedInvalidParameterHandler()
      : Previous(_set_thread_local_invalid_parameter_handler(ignore)) {}

  ~ScopedInvalidParameterHandler() {
    _set_thread_local_invalid_parameter_handler(Previous);
  }

private:
  static void ignore(const wchar_t *, const wchar_t *, const wchar_t *,
                     unsigned int, uintptr_t) {}

  _invalid_parameter_handler Previous;
};
#endif

TEST(NativeWriterTest, OwnsDescriptorUntilClose) {
  llvm::SmallString<128> Path;
  int File = -1;
  ASSERT_FALSE(
      llvm::sys::fs::createUniqueFile("wasmedge-writer-%%%%%%", File, Path));
  struct Cleanup {
    llvm::SmallString<128> Path;
    ~Cleanup() { llvm::sys::fs::remove(Path); }
  } CleanupGuard{Path};
  const std::array<WasmEdge::Byte, 4> Bytes{0x00, 0x7F, 0x80, 0xFF};

  {
    Writer Output(File);
    ASSERT_TRUE(Output.write(Bytes));
    ASSERT_TRUE(Output.close());
    EXPECT_TRUE(Output.close());
  }

#if WASMEDGE_OS_WINDOWS
  const ScopedInvalidParameterHandler InvalidParameterHandler;
  errno = 0;
  const int Duplicate = ::_dup(File);
  const int Error = errno;
  if (Duplicate != -1)
    EXPECT_EQ(::_close(Duplicate), 0);
  EXPECT_EQ(Duplicate, -1);
  EXPECT_EQ(Error, EBADF);
#else
  EXPECT_EQ(::close(File), -1);
#endif
  std::ifstream Input(WasmEdge::u8path(Path.str().str()),
                      std::ios_base::binary);
  const std::vector<WasmEdge::Byte> Actual{
      std::istreambuf_iterator<char>(Input), std::istreambuf_iterator<char>()};
  EXPECT_EQ(Actual, std::vector<WasmEdge::Byte>(Bytes.begin(), Bytes.end()));
}

TEST(NativeWriterTest, CounterStopsAtMaximum) {
  uint64_t Count = 1;
  Writer Output(Count);
  ASSERT_TRUE(Output.writeZeros(std::numeric_limits<uint64_t>::max() - 2));
  ASSERT_TRUE(Output.writeByte(0));
  EXPECT_EQ(Count, std::numeric_limits<uint64_t>::max());
  EXPECT_FALSE(Output.writeByte(0));
  EXPECT_FALSE(Output.writeZeros(1));
  EXPECT_EQ(Count, std::numeric_limits<uint64_t>::max());
  EXPECT_TRUE(Output.writeZeros(0));
  ASSERT_TRUE(Output.close());
  EXPECT_FALSE(Output.writeByte(0));
  EXPECT_FALSE(Output.writeZeros(1));
  EXPECT_EQ(Count, std::numeric_limits<uint64_t>::max());
}

TEST(NativeWriterTest, BufferCloseIsIdempotentAndRejectsWrites) {
  std::vector<WasmEdge::Byte> Bytes;
  Writer Output(Bytes);
  ASSERT_TRUE(Output.writeByte(0x7F));
  ASSERT_TRUE(Output.close());
  EXPECT_TRUE(Output.close());
  EXPECT_FALSE(Output.writeByte(0x80));
  EXPECT_EQ(Bytes, (std::vector<WasmEdge::Byte>{0x7F}));
}

#if WASMEDGE_OS_LINUX
TEST(NativeWriterTest, DescriptorRejectsWritesAfterClose) {
  EXPECT_EXIT(
      {
        llvm::SmallString<128> Path;
        int File = -1;
        if (llvm::sys::fs::createUniqueFile("wasmedge-writer-%%%%%%", File,
                                            Path))
          _exit(2);
        llvm::sys::fs::remove(Path);
        Writer Output(File);
        if (!Output.close())
          _exit(3);
        if (Output.writeByte(0xFF))
          _exit(4);
        _exit(0);
      },
      testing::ExitedWithCode(0), "");
}

TEST(NativeWriterTest, CloseReportsBufferedWriteFailure) {
  EXPECT_EXIT(
      {
        const int File = ::open("/dev/full", O_WRONLY);
        if (File == -1)
          _exit(2);
        Writer Output(File);
        if (!Output.writeByte(0xFF))
          _exit(3);
        if (Output.close())
          _exit(4);
        if (!Output.close())
          _exit(5);
        _exit(0);
      },
      testing::ExitedWithCode(0), "");
}

TEST(NativeWriterTest, ELFWriterClassifiesOutputFailureAsIO) {
  LinkGraph Graph(Target::X86_64, Endianness::Little);
  ASSERT_TRUE(Graph.beginInput("io.o"));
  ASSERT_TRUE(Graph.addSection(
      Section{".text", SectionKind::Text, 16, 1, 0, 0, {0xC3}}));
  ASSERT_TRUE(ELFWriter::layout(Graph));
  ASSERT_TRUE(applyRelocations(Graph));
  const int File = ::open("/dev/full", O_WRONLY);
  ASSERT_NE(File, -1);
  Writer Output(File);
  auto Result = ELFWriter::write(Graph, Output);
  ASSERT_FALSE(Result);
  EXPECT_NE(Result.error().Message.find("ELF output"), std::string::npos);
  EXPECT_EQ(Result.error().Kind, DiagnosticKind::IO);
}

TEST(NativeWriterTest, PEWriterClassifiesOutputFailureAsIO) {
  LinkGraph Graph(Target::X86_64, Endianness::Little, ObjectFormat::COFF);
  ASSERT_TRUE(Graph.beginInput("io.obj"));
  ASSERT_TRUE(Graph.addSection(
      Section{".text", SectionKind::Text, 16, 1, 0, 0, {0xC3}}));
  ASSERT_TRUE(PEWriter::layout(Graph));
  ASSERT_TRUE(applyRelocations(Graph));
  const int File = ::open("/dev/full", O_WRONLY);
  ASSERT_NE(File, -1);
  Writer Output(File);
  auto Result = PEWriter::write(Graph, "io.dll", Output);
  ASSERT_FALSE(Result);
  EXPECT_NE(Result.error().Message.find("PE output"), std::string::npos);
  EXPECT_EQ(Result.error().Kind, DiagnosticKind::IO);
}

TEST(NativeWriterTest, BufferedWriteFailureDoesNotAbortOnDestruction) {
  EXPECT_EXIT(
      {
        const int File = ::open("/dev/full", O_WRONLY);
        if (File == -1)
          _exit(2);
        {
          Writer Output(File);
          if (!Output.writeByte(0xFF))
            _exit(3);
        }
        _exit(0);
      },
      testing::ExitedWithCode(0), "");
}
#endif

#if !WASMEDGE_OS_WINDOWS
TEST(NativeWriterTest, PublishFailurePreservesDestination) {
  llvm::SmallString<128> UniqueRoot;
  ASSERT_FALSE(llvm::sys::fs::createUniqueDirectory("wasmedge-publish-failure",
                                                    UniqueRoot));
  const auto Root = WasmEdge::u8path(UniqueRoot.str().str());
  struct Cleanup {
    std::filesystem::path Root;
    ~Cleanup() {
      std::error_code Error;
      std::filesystem::remove_all(Root, Error);
    }
  } CleanupGuard{Root};
  const auto Destination = Root / "library.so";
  const auto Existing = Destination / "existing";
  const auto Temporary = Root / "library.so.tmp-test";
  ASSERT_TRUE(std::filesystem::create_directory(Destination));
  {
    std::ofstream File(Existing, std::ios_base::binary);
    File.put(1);
  }
  {
    std::ofstream File(Temporary, std::ios_base::binary);
    File.put(2);
  }

  EXPECT_FALSE(Internal::publishAtomically(Temporary, Destination));
  EXPECT_TRUE(std::filesystem::is_directory(Destination));
  EXPECT_TRUE(std::filesystem::is_regular_file(Existing));
  EXPECT_FALSE(std::filesystem::exists(Temporary));
  size_t Entries = 0;
  for (const auto &Entry : std::filesystem::directory_iterator(Root)) {
    static_cast<void>(Entry);
    ++Entries;
  }
  EXPECT_EQ(Entries, 1U);
}

TEST(MachOWriterTest, PublishesUnsignedWhenSigningFails) {
  llvm::SmallString<128> UniqueRoot;
  ASSERT_FALSE(
      llvm::sys::fs::createUniqueDirectory("wasmedge-macho-sign", UniqueRoot));
  const auto Root = WasmEdge::u8path(UniqueRoot.str().str());
  struct Cleanup {
    std::filesystem::path Root;
    ~Cleanup() {
      std::error_code Error;
      std::filesystem::remove_all(Root, Error);
    }
  } CleanupGuard{Root};
  const auto Log = Root / "order.log";
  auto MakeHelper = [&](std::string_view Name, std::string_view Action) {
    const auto Path = Root / Name;
    std::ofstream Script(Path);
    Script << "#!/bin/sh\n"
              "printf '%s\\n' \"$@\" >> \""
           << Log.string() << "\"\n"
           << Action << "\n";
    Script.close();
    EXPECT_TRUE(Script);
    EXPECT_EQ(::chmod(Path.c_str(), 0700), 0);
    return Path;
  };
  const auto Success = MakeHelper(
      "success helper", "for Image; do :; done; chmod 0753 \"$Image\"");
  const auto Signaled = MakeHelper("signal helper", "kill -TERM $$");
  const auto Failed = MakeHelper("failure helper", "exit 7");
  const auto Mutates = MakeHelper(
      "mutating helper", "for Image; do :; done; : > \"$Image\"; exit 7");
  const auto Rejects = MakeHelper("status helper", "exit 1");

  const auto Destination = Root / "library.dylib";
  const std::vector<WasmEdge::Byte> Existing{1, 2, 3};
  const std::vector<WasmEdge::Byte> Replacement{4, 5, 6};
  constexpr mode_t TemporaryMode = 04753;
  auto Write = [](const std::filesystem::path &Path,
                  const std::vector<WasmEdge::Byte> &Bytes) {
    std::ofstream File(Path, std::ios_base::binary);
    File.write(reinterpret_cast<const char *>(Bytes.data()),
               static_cast<std::streamsize>(Bytes.size()));
  };
  auto Read = [](const std::filesystem::path &Path) {
    std::ifstream File(Path, std::ios_base::binary);
    return std::vector<WasmEdge::Byte>(std::istreambuf_iterator<char>(File),
                                       std::istreambuf_iterator<char>());
  };
  Write(Destination, Existing);

  std::vector<std::string> Logs;
  ScopedLoggingCallback Capture(Logs);

  const std::array<std::filesystem::path, 5> Failures{
      Root / "missing", Signaled, Failed, Mutates, Rejects};
  const std::array<std::string, 5> Reasons{
      (Root / "missing").string() + ": ", Signaled.string() + ": ",
      Failed.string() + " exited with status 7",
      Mutates.string() + " exited with status 7",
      Rejects.string() + " exited with status 1"};
  for (size_t I = 0; I < Failures.size(); ++I) {
    const auto Temporary = Root / ("temporary-" + std::to_string(I));
    Write(Destination, Existing);
    Write(Temporary, Replacement);
    ASSERT_EQ(::chmod(Temporary.c_str(), TemporaryMode), 0);
    std::filesystem::remove(Log);
    Logs.clear();
    EXPECT_FALSE(
        Internal::publishMachO(Temporary, Destination, Failures[I], false));
    EXPECT_EQ(Read(Destination), Existing);
    EXPECT_FALSE(std::filesystem::exists(Temporary));
    EXPECT_EQ(Logs.size(), 1U);
    if (Logs.size() == 1U) {
      EXPECT_EQ(Logs[0], "native linker: Mach-O signing failed");
    }

    Write(Temporary, Replacement);
    ASSERT_EQ(::chmod(Temporary.c_str(), TemporaryMode), 0);
    std::filesystem::remove(Log);
    Logs.clear();
    EXPECT_TRUE(
        Internal::publishMachO(Temporary, Destination, Failures[I], true));
    EXPECT_EQ(Read(Destination), Replacement);
    struct stat DestinationStat{};
    ASSERT_EQ(::stat(Destination.c_str(), &DestinationStat), 0);
    EXPECT_EQ(DestinationStat.st_mode & 07777, TemporaryMode);
    EXPECT_FALSE(std::filesystem::exists(Temporary));
    size_t TemporaryEntries = 0;
    for (const auto &Entry : std::filesystem::directory_iterator(Root)) {
      if (const auto Name = Entry.path().filename().string();
          Name.find("temporary-") == 0 || Name.find(".wasmedge-") == 0)
        ++TemporaryEntries;
    }
    EXPECT_EQ(TemporaryEntries, 0U);
    EXPECT_EQ(Logs.size(), 1U);
    if (Logs.size() == 1U) {
      const std::string Prefix = "native linker: Mach-O signing failed (";
      const std::string Suffix = "); publishing unsigned output";
      EXPECT_EQ(Logs[0].rfind(Prefix + Reasons[I], 0), 0U) << Logs[0];
      EXPECT_TRUE(Logs[0].size() > Suffix.size() &&
                  Logs[0].compare(Logs[0].size() - Suffix.size(), Suffix.size(),
                                  Suffix) == 0)
          << Logs[0];
    }
    std::string LogValue;
    if (std::filesystem::exists(Log)) {
      const auto LogBytes = Read(Log);
      LogValue.assign(LogBytes.begin(), LogBytes.end());
    }
    const auto ExpectedPrefix =
        "--force\n--sign\n-\n--identifier\nlibwasmedge-aot\n" +
        (Root / ".wasmedge-").string();
    if (I == 0) {
      EXPECT_TRUE(LogValue.empty());
    } else {
      EXPECT_EQ(LogValue.find(ExpectedPrefix), 0U);
      ASSERT_FALSE(LogValue.empty());
      EXPECT_EQ(LogValue.back(), '\n');
    }
  }

  {
    const auto InPlace = Root / "temporary-in-place";
    Write(Destination, Existing);
    Write(InPlace, Replacement);
    ASSERT_EQ(::chmod(InPlace.c_str(), TemporaryMode), 0);
    std::filesystem::remove(Log);
    Logs.clear();
    EXPECT_TRUE(Internal::publishMachO(InPlace, Destination, Success, false));
    EXPECT_EQ(Read(Destination), Replacement);
    struct stat InPlaceStat{};
    ASSERT_EQ(::stat(Destination.c_str(), &InPlaceStat), 0);
    EXPECT_EQ(InPlaceStat.st_mode & 07777, TemporaryMode);
    EXPECT_FALSE(std::filesystem::exists(InPlace));
    EXPECT_TRUE(Logs.empty());
    const auto InPlaceLog = Read(Log);
    EXPECT_EQ(std::string(InPlaceLog.begin(), InPlaceLog.end()),
              "--force\n--sign\n-\n--identifier\nlibwasmedge-aot\n" +
                  InPlace.string() + "\n");
  }

  const auto Temporary = Root / "temporary-success";
  Write(Destination, Existing);
  Write(Temporary, Replacement);
  ASSERT_EQ(::chmod(Temporary.c_str(), TemporaryMode), 0);
  std::filesystem::remove(Log);
  Logs.clear();
  EXPECT_TRUE(Internal::publishMachO(Temporary, Destination, Success, true));
  EXPECT_EQ(Read(Destination), Replacement);
  struct stat DestinationStat{};
  ASSERT_EQ(::stat(Destination.c_str(), &DestinationStat), 0);
  EXPECT_EQ(DestinationStat.st_mode & 07777, TemporaryMode);
  EXPECT_FALSE(std::filesystem::exists(Temporary));
  size_t TemporaryEntries = 0;
  for (const auto &Entry : std::filesystem::directory_iterator(Root)) {
    if (const auto Name = Entry.path().filename().string();
        Name.find("temporary-") == 0 || Name.find(".wasmedge-") == 0)
      ++TemporaryEntries;
  }
  EXPECT_EQ(TemporaryEntries, 0U);
  EXPECT_TRUE(Logs.empty());
  const auto LogBytes = Read(Log);
  const std::string LogValue(LogBytes.begin(), LogBytes.end());
  EXPECT_EQ(
      LogValue.find("--force\n--sign\n-\n--identifier\nlibwasmedge-aot\n" +
                    (Root / ".wasmedge-").string()),
      0U);
  ASSERT_FALSE(LogValue.empty());
  EXPECT_EQ(LogValue.back(), '\n');
}

TEST(MachOWriterTest, PublicationFailureCleansSigningTemporaries) {
  llvm::SmallString<128> UniqueRoot;
  ASSERT_FALSE(llvm::sys::fs::createUniqueDirectory(
      "wasmedge-macho-publish-failure", UniqueRoot));
  const auto Root = WasmEdge::u8path(UniqueRoot.str().str());
  struct Cleanup {
    std::filesystem::path Root;
    ~Cleanup() {
      std::error_code Error;
      std::filesystem::remove_all(Root, Error);
    }
  } CleanupGuard{Root};
  const auto Success = Root / "success helper";
  {
    std::ofstream Script(Success);
    Script << "#!/bin/sh\nexit 0\n";
    Script.close();
    ASSERT_TRUE(Script);
  }
  ASSERT_EQ(::chmod(Success.c_str(), 0700), 0);
  const auto Destination = Root / "library.dylib";
  ASSERT_TRUE(std::filesystem::create_directory(Destination));
  const auto Sentinel = Destination / "sentinel";
  {
    std::ofstream File(Sentinel);
    File << "existing";
  }
  const std::array<std::filesystem::path, 2> Signers{Root / "missing", Success};
  for (size_t I = 0; I < Signers.size() * 2; ++I) {
    const auto Temporary = Root / ("temporary-" + std::to_string(I));
    {
      std::ofstream File(Temporary, std::ios_base::binary);
      File << "replacement";
    }
    EXPECT_FALSE(Internal::publishMachO(Temporary, Destination, Signers[I / 2],
                                        I % 2 == 0));
    EXPECT_TRUE(std::filesystem::is_directory(Destination));
    EXPECT_TRUE(std::filesystem::exists(Sentinel));
    EXPECT_FALSE(std::filesystem::exists(Temporary));
    size_t TemporaryEntries = 0;
    for (const auto &Entry : std::filesystem::directory_iterator(Root)) {
      if (const auto Name = Entry.path().filename().string();
          Name.find("temporary-") == 0 || Name.find(".wasmedge-") == 0)
        ++TemporaryEntries;
    }
    EXPECT_EQ(TemporaryEntries, 0U);
  }
}
#endif

} // namespace
