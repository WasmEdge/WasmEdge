// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/llvm/AOTVersionTest.cpp -----------------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Tests for the AOT version check of the loader.
///
//===----------------------------------------------------------------------===//

#include "../common/logcapture.h"
#include "../common/subprocess.h"

#include "aot/version.h"
#include "common/defines.h"
#include "common/filesystem.h"
#include "executor/executor.h"
#include "experimental/scope.hpp"
#include "loader/loader.h"
#include "runtime/refheap.h"
#include "validator/validator.h"
#include "vm/vm.h"
#include "llvm/codegen.h"
#include "llvm/compiler.h"
#include "llvm/jit.h"

#include <gtest/gtest.h>

#if WASMEDGE_OS_LINUX
#include <elf.h>
#endif

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace {
using namespace std::literals;
using namespace WasmEdge;

//   (type $S (struct (field (mut i32))))
//   (func (export "f") (result i32)
//     (struct.get $S 0 (struct.new $S (i32.const 42))))
const std::array<WasmEdge::Byte, 45> VersionWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x02, 0x5f,
    0x01, 0x7f, 0x01, 0x60, 0x00, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x01, 0x07,
    0x05, 0x01, 0x01, 0x66, 0x00, 0x00, 0x0a, 0x0d, 0x01, 0x0b, 0x00, 0x41,
    0x2a, 0xfb, 0x00, 0x00, 0xfb, 0x02, 0x00, 0x00, 0x0b};

//   (type $t (func (result i32)))
//   (table 1 funcref)
//   (elem (i32.const 0) $g)
//   (func $g (type $t) (i32.const 42))
//   (func (export "f") (result i32) (call_indirect (type $t) (i32.const 0)))
const std::array<WasmEdge::Byte, 58> CallIndirectVersionWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
    0x00, 0x01, 0x7f, 0x03, 0x03, 0x02, 0x00, 0x00, 0x04, 0x04, 0x01, 0x70,
    0x00, 0x01, 0x07, 0x05, 0x01, 0x01, 0x66, 0x00, 0x01, 0x09, 0x07, 0x01,
    0x00, 0x41, 0x00, 0x0b, 0x01, 0x00, 0x0a, 0x0e, 0x02, 0x04, 0x00, 0x41,
    0x2a, 0x0b, 0x07, 0x00, 0x41, 0x00, 0x11, 0x00, 0x00, 0x0b};

// AOT version words that this runtime must reject: the word of the other heap
// address mode, and the word of the previous AOT binary version.
std::array<uint32_t, 2> getRejectedVersions() noexcept {
  const auto Mode = *Runtime::RefHeap::getGlobalMode();
  const auto Other = Mode == Runtime::HeapMode::Flat ? Runtime::HeapMode::Chunk
                                                     : Runtime::HeapMode::Flat;
  return {AOT::getBinaryVersion(Other), AOT::kBinaryVersion - 1};
}

// Owns a file with a unique name under the system temporary directory, and
// removes it when the scope exits, also on an early return of an assertion.
class ScopedTempFile {
public:
  explicit ScopedTempFile(std::string_view Stem,
                          std::string_view Extension = ""sv)
      : Path(std::filesystem::temp_directory_path() /
             u8path(std::string(Stem) + "-" +
                    std::to_string(std::random_device{}()) + "-" +
                    std::to_string(std::hash<std::thread::id>{}(
                        std::this_thread::get_id())) +
                    std::string(Extension))) {}
  ScopedTempFile(const ScopedTempFile &) = delete;
  ScopedTempFile &operator=(const ScopedTempFile &) = delete;
  ~ScopedTempFile() noexcept {
    std::error_code EC;
    std::filesystem::remove(Path, EC);
  }

  const std::filesystem::path &get() const noexcept { return Path; }

private:
  std::filesystem::path Path;
};

std::vector<WasmEdge::Byte> readFile(const std::filesystem::path &Path) {
  std::ifstream File(Path, std::ios::binary);
  return {std::istreambuf_iterator<char>(File),
          std::istreambuf_iterator<char>()};
}

void writeFile(const std::filesystem::path &Path,
               Span<const WasmEdge::Byte> Data) {
  std::ofstream File(Path, std::ios::binary | std::ios::trunc);
  File.write(reinterpret_cast<const char *>(Data.data()),
             static_cast<std::streamsize>(Data.size()));
}

// Copy of the universal wasm `In` whose AOT section holds `Version`. Sets
// `Old` to the version that the section held.
std::vector<WasmEdge::Byte> setUniversalVersion(Span<const WasmEdge::Byte> In,
                                                uint32_t Version,
                                                uint32_t *Old = nullptr) {
  auto ReadU32 = [&In](size_t &Pos) {
    uint32_t Value = 0;
    uint32_t Shift = 0;
    WasmEdge::Byte B;
    do {
      B = In[Pos++];
      Value |= static_cast<uint32_t>(B & 0x7FU) << Shift;
      Shift += 7;
    } while ((B & 0x80U) != 0);
    return Value;
  };
  auto WriteU32 = [](std::vector<WasmEdge::Byte> &Out, uint32_t Value) {
    do {
      auto B = static_cast<WasmEdge::Byte>(Value & 0x7FU);
      Value >>= 7;
      if (Value != 0) {
        B |= 0x80U;
      }
      Out.push_back(B);
    } while (Value != 0);
  };
  std::vector<WasmEdge::Byte> Out(In.begin(), In.begin() + 8);
  size_t Pos = 8;
  while (Pos < In.size()) {
    const WasmEdge::Byte Id = In[Pos++];
    const uint32_t Size = ReadU32(Pos);
    const size_t End = Pos + Size;
    std::vector<WasmEdge::Byte> Payload(In.begin() + Pos, In.begin() + End);
    if (Id == 0) {
      size_t NamePos = Pos;
      const uint32_t NameSize = ReadU32(NamePos);
      const std::string_view Name(
          reinterpret_cast<const char *>(In.data() + NamePos), NameSize);
      size_t VersionPos = NamePos + NameSize;
      if (Name == "wasmedge"sv) {
        Payload.assign(In.begin() + Pos, In.begin() + VersionPos);
        const uint32_t Found = ReadU32(VersionPos);
        if (Old) {
          *Old = Found;
        }
        WriteU32(Payload, Version);
        Payload.insert(Payload.end(), In.begin() + VersionPos,
                       In.begin() + End);
      }
    }
    Out.push_back(Id);
    WriteU32(Out, static_cast<uint32_t>(Payload.size()));
    Out.insert(Out.end(), Payload.begin(), Payload.end());
    Pos = End;
  }
  return Out;
}

Configure getConfigure(CompilerConfigure::OutputFormat Format) {
  Configure Conf;
  Conf.addProposal(Proposal::GC);
  Conf.getCompilerConfigure().setOutputFormat(Format);
  Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
  return Conf;
}

// Compile `Wasm` to the file `Path`.
Expect<void> compileFile(Span<const WasmEdge::Byte> Wasm,
                         CompilerConfigure::OutputFormat Format,
                         const std::filesystem::path &Path,
                         bool NativeLinker = false) {
  Configure Conf = getConfigure(Format);
  Conf.getCompilerConfigure().setNativeLinker(NativeLinker);
  EXPECTED_TRY(auto Mod, Loader::Loader(Conf).parseModule(Wasm));
  EXPECTED_TRY(Validator::Validator(Conf).validate(*Mod));
  EXPECTED_TRY(auto Data, LLVM::Compiler(Conf).compile(
                              *Mod, LLVM::Compiler::Consumer::CodeGen));
  return LLVM::CodeGen(Conf).codegen(Wasm, std::move(Data), Path);
}

// Load `Path` and check that its export "f" gives 42. Gives whether the code
// ran compiled, or the error of the load.
Expect<bool> runsCompiled(const std::filesystem::path &Path) {
  const Configure Conf = getConfigure(CompilerConfigure::OutputFormat::Wasm);
  Loader::Loader Loader(Conf, &Executor::Executor::Intrinsics);
  EXPECTED_TRY(auto Mod, Loader.parseModule(Path));
  EXPECTED_TRY(Validator::Validator(Conf).validate(*Mod));
  Executor::Executor ExecEngine(Conf);
  Runtime::StoreManager Store;
  EXPECTED_TRY(auto Inst, ExecEngine.instantiateModule(Store, *Mod));
  const auto *Func = Inst->findFuncExports("f");
  if (Func == nullptr) {
    return Unexpect(ErrCode::Value::FuncNotFound);
  }
  EXPECTED_TRY(auto Returns, ExecEngine.invoke(Func, {}, {}));
  EXPECT_EQ(Returns[0].first.get<uint32_t>(), 42U);
  return Func->isCompiledFunction();
}

// Check the AOT version `Expected` of the universal wasm of `Wasm`, and that
// its export "f" runs compiled, and interpreted with a rejected version.
void checkUniversalVersion(Span<const WasmEdge::Byte> Wasm, uint32_t Expected,
                           bool NativeLinker) {
  SCOPED_TRACE(NativeLinker ? "native linker" : "default linker");
  const ScopedTempFile Artifact("AOTVersionTest", ".wasm");
  const auto &Path = Artifact.get();
  ASSERT_TRUE(compileFile(Wasm, CompilerConfigure::OutputFormat::Wasm, Path,
                          NativeLinker));
  const auto Universal = readFile(Path);
  uint32_t Found = 0;
  setUniversalVersion(Universal, 0, &Found);
  EXPECT_EQ(Found, Expected) << std::hex << Found;

  EXPECT_EQ(runsCompiled(Path), true);
  for (const uint32_t Version : getRejectedVersions()) {
    writeFile(Path, setUniversalVersion(Universal, Version));
    EXPECT_EQ(runsCompiled(Path), false) << std::hex << Version;
  }
}

TEST(AOTVersionTest, UniversalWasm) {
  // Test the AOT version of a universal wasm.
  //
  //   1.  A module with a struct names no heap mode.
  //   2.  A module with only scalars names no heap mode.
  //   3.  A module with call_indirect names the heap mode.
  //
  // Each case uses the default linker and the native linker.

  // A module with a struct names no heap mode.
  for (const bool NativeLinker : {false, true}) {
    checkUniversalVersion(VersionWasm, AOT::kBinaryVersion, NativeLinker);
  }

  // A module with only scalars names no heap mode.
  {
    //   (func (export "f") (result i32) (i32.add (i32.const 40) (i32.const 2)))
    const std::array<WasmEdge::Byte, 37> ScalarVersionWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05,
        0x01, 0x60, 0x00, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x07,
        0x05, 0x01, 0x01, 0x66, 0x00, 0x00, 0x0a, 0x09, 0x01, 0x07,
        0x00, 0x41, 0x28, 0x41, 0x02, 0x6a, 0x0b};

    for (const bool NativeLinker : {false, true}) {
      checkUniversalVersion(ScalarVersionWasm, AOT::kBinaryVersion,
                            NativeLinker);
    }
  }

  // A module with call_indirect names the heap mode.
  for (const bool NativeLinker : {false, true}) {
    checkUniversalVersion(
        CallIndirectVersionWasm,
        AOT::getBinaryVersion(*Runtime::RefHeap::getGlobalMode()),
        NativeLinker);
  }
}

#if WASMEDGE_OS_LINUX && defined(__LP64__)
// Position of the value of the `version` symbol in the ELF64 shared library
// `Data`, if the library has the symbol and its tables fit in `Data`.
std::optional<size_t> findNativeVersion(Span<const WasmEdge::Byte> Data) {
  auto Fits = [&](uint64_t Offset, uint64_t Size) {
    return Offset <= Data.size() && Size <= Data.size() - Offset;
  };
  Elf64_Ehdr Header;
  if (!Fits(0, sizeof(Header))) {
    return std::nullopt;
  }
  std::memcpy(&Header, Data.data(), sizeof(Header));
  if (!Fits(Header.e_shoff, 0)) {
    return std::nullopt;
  }
  auto GetSection = [&](uint64_t Idx) -> std::optional<Elf64_Shdr> {
    Elf64_Shdr Section;
    const uint64_t Offset = Header.e_shoff + Idx * sizeof(Section);
    if (Idx >= Header.e_shnum || !Fits(Offset, sizeof(Section))) {
      return std::nullopt;
    }
    std::memcpy(&Section, Data.data() + Offset, sizeof(Section));
    return Section;
  };
  for (uint32_t I = 0; I < Header.e_shnum; ++I) {
    const auto SymTab = GetSection(I);
    if (!SymTab || SymTab->sh_type != SHT_DYNSYM ||
        !Fits(SymTab->sh_offset, SymTab->sh_size)) {
      continue;
    }
    const auto StrTab = GetSection(SymTab->sh_link);
    if (!StrTab || !Fits(StrTab->sh_offset, StrTab->sh_size)) {
      continue;
    }
    const std::string_view Strings(
        reinterpret_cast<const char *>(Data.data() + StrTab->sh_offset),
        StrTab->sh_size);
    for (uint64_t Off = 0; Off + sizeof(Elf64_Sym) <= SymTab->sh_size;
         Off += sizeof(Elf64_Sym)) {
      Elf64_Sym Sym;
      std::memcpy(&Sym, Data.data() + SymTab->sh_offset + Off, sizeof(Sym));
      if (Sym.st_name >= Strings.size() || Sym.st_shndx == SHN_UNDEF) {
        continue;
      }
      const auto Name = Strings.substr(Sym.st_name);
      if (Name.substr(0, Name.find('\0')) != "version"sv) {
        continue;
      }
      const auto Target = GetSection(Sym.st_shndx);
      if (!Target || !Fits(Target->sh_offset, Target->sh_size) ||
          Sym.st_value < Target->sh_addr) {
        return std::nullopt;
      }
      const uint64_t Delta = Sym.st_value - Target->sh_addr;
      if (Target->sh_size < sizeof(uint32_t) ||
          Delta > Target->sh_size - sizeof(uint32_t)) {
        return std::nullopt;
      }
      return static_cast<size_t>(Target->sh_offset + Delta);
    }
  }
  return std::nullopt;
}

// Replace the value of the `version` symbol in the ELF64 shared library
// `Data`. Fails if the symbol is not found.
bool setNativeVersion(std::vector<WasmEdge::Byte> &Data, uint32_t Version) {
  const auto Pos = findNativeVersion(Data);
  if (!Pos) {
    return false;
  }
  std::memcpy(Data.data() + *Pos, &Version, sizeof(Version));
  return true;
}

// Check that the native library of `Wasm` has version `Expected`, that "f"
// gives 42, and that the loader rejects the other mode and the old version.
void checkNativeVersion(Span<const WasmEdge::Byte> Wasm, uint32_t Expected,
                        bool NativeLinker) {
  SCOPED_TRACE(NativeLinker ? "native linker" : "default linker");
  const ScopedTempFile Original("AOTVersionTest", WASMEDGE_LIB_EXTENSION);
  ASSERT_TRUE(compileFile(Wasm, CompilerConfigure::OutputFormat::Native,
                          Original.get(), NativeLinker));
  const auto Library = readFile(Original.get());
  EXPECT_EQ(runsCompiled(Original.get()), true);
  const auto Pos = findNativeVersion(Library);
  ASSERT_TRUE(Pos);
  uint32_t Found = 0;
  std::memcpy(&Found, Library.data() + *Pos, sizeof(Found));
  EXPECT_EQ(Found, Expected) << std::hex << Found;
  for (const uint32_t Version : getRejectedVersions()) {
    auto Copy = Library;
    ASSERT_TRUE(setNativeVersion(Copy, Version));
    const ScopedTempFile Modified("AOTVersionTest", WASMEDGE_LIB_EXTENSION);
    writeFile(Modified.get(), Copy);
    auto R = runsCompiled(Modified.get());
    ASSERT_FALSE(R) << std::hex << Version;
    EXPECT_EQ(R.error(), ErrCode::Value::MalformedVersion)
        << std::hex << Version;
  }
}

TEST(AOTVersionTest, NativeLibrary) {
  // Test the AOT version of a native library.
  //
  //   1.  A module with a struct names no heap mode.
  //   2.  A module with call_indirect names the heap mode.
  //
  // Each case uses the default linker and the native linker.

  // A module with a struct names no heap mode.
  for (const bool NativeLinker : {false, true}) {
    checkNativeVersion(VersionWasm, AOT::kBinaryVersion, NativeLinker);
  }

  // A module with call_indirect names the heap mode.
  for (const bool NativeLinker : {false, true}) {
    checkNativeVersion(
        CallIndirectVersionWasm,
        AOT::getBinaryVersion(*Runtime::RefHeap::getGlobalMode()),
        NativeLinker);
  }
}
#endif

#if WASMEDGE_OS_LINUX
TEST(AOTVersionTest, HeapModeNeedsDecode) {
  // Test files that a process in chunk mode compiled. The process has little
  // address space, so its heap falls back to that mode.
  //
  //   1.  All of them run compiled in chunk mode.
  //   2.  In flat mode, a file with no call_indirect runs compiled.
  //   3.  In flat mode, a file with call_indirect does not. The universal wasm
  //       runs interpreted, and the native library does not load.
  using OutputFormat = CompilerConfigure::OutputFormat;
  if (Runtime::RefHeap::getDefaultMode() != Runtime::HeapMode::Flat ||
      !Subprocess::hasAddressSpaceLimit()) {
    GTEST_SKIP() << "this host cannot use both heap modes";
  }
  // The child gets the directory of its parent from the environment.
  constexpr const char *Variable = "WASMEDGE_TEST_AOT_DIR";
  if (std::getenv(Variable) == nullptr) {
    const auto Unique =
        std::filesystem::temp_directory_path() /
        u8path("AOTVersionTest-" + std::to_string(std::random_device{}()));
    ASSERT_TRUE(std::filesystem::create_directory(Unique));
    ASSERT_EQ(setenv(Variable, u8string(Unique).c_str(), 1), 0);
  }
  const auto Dir = u8path(std::getenv(Variable));
  cxx20::scope_exit Cleanup([&Dir]() noexcept {
    std::error_code EC;
    std::filesystem::remove_all(Dir, EC);
    unsetenv(Variable);
  });

  // 1.
  const auto Child = Subprocess::runChild(
      [&Dir] {
        EXPECT_EQ(Runtime::RefHeap::getGlobalMode(), Runtime::HeapMode::Chunk);
        for (const auto &[File, Wasm, Format] :
             std::initializer_list<std::tuple<
                 const char *, Span<const WasmEdge::Byte>, OutputFormat>>{
                 {"struct.wasm", VersionWasm, OutputFormat::Wasm},
                 {"struct.so", VersionWasm, OutputFormat::Native},
                 {"call.wasm", CallIndirectVersionWasm, OutputFormat::Wasm},
                 {"call.so", CallIndirectVersionWasm, OutputFormat::Native}}) {
          EXPECT_TRUE(compileFile(Wasm, Format, Dir / File)) << File;
          EXPECT_EQ(runsCompiled(Dir / File), true) << File;
        }
        return 0;
      },
      120s, {std::nullopt, UINT64_C(4) << 30});
  ASSERT_EQ(Child.ExitCode, 0) << Child.Output;

  // 2.
  ASSERT_EQ(Runtime::RefHeap::getGlobalMode(), Runtime::HeapMode::Flat);
  EXPECT_EQ(runsCompiled(Dir / "struct.wasm"), true);
  EXPECT_EQ(runsCompiled(Dir / "struct.so"), true);

  // 3.
  // The message names the mode, and does not ask for a new compilation.
  const auto ExpectCause = [](const std::vector<std::string> &Lines) {
    const auto Text = LogCapture::join(Lines);
    EXPECT_NE(Text.find("chunk mode"sv), std::string::npos) << Text;
    EXPECT_EQ(Text.find("Compile the file again"sv), std::string::npos) << Text;
  };
  {
    const LogCapture Log;
    EXPECT_EQ(runsCompiled(Dir / "call.wasm"), false);
    EXPECT_EQ(LogCapture::join(Log.Errors), "");
    EXPECT_EQ(Log.Warnings.size(), 1U);
    ExpectCause(Log.Warnings);
  }
  const LogCapture Log;
  const auto Native = runsCompiled(Dir / "call.so");
  ExpectCause(Log.Errors);
  ASSERT_FALSE(Native);
  EXPECT_EQ(Native.error(), ErrCode::Value::MalformedVersion);
}
#endif

} // namespace
