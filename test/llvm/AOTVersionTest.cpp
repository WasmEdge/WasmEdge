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

#include "aot/version.h"
#include "common/defines.h"
#include "common/filesystem.h"
#include "executor/executor.h"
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
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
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

// Check the AOT version `Expected` of the universal wasm of `Wasm`, and that
// its export "f" runs compiled, and interpreted with a rejected version.
void checkUniversalVersion(Span<const WasmEdge::Byte> Wasm, uint32_t Expected,
                           bool NativeLinker) {
  SCOPED_TRACE(NativeLinker ? "native linker" : "default linker");
  Configure Conf;
  Conf.getCompilerConfigure().setNativeLinker(NativeLinker);
  Conf.addProposal(Proposal::GC);
  Conf.getCompilerConfigure().setOutputFormat(
      CompilerConfigure::OutputFormat::Wasm);
  Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
  Loader::Loader Loader(Conf);
  Validator::Validator Validator(Conf);
  LLVM::Compiler Compiler(Conf);
  LLVM::CodeGen CodeGen(Conf);
  auto Mod = Loader.parseModule(Wasm);
  ASSERT_TRUE(Mod);
  ASSERT_TRUE(Validator.validate(**Mod));
  auto Data = Compiler.compile(**Mod, LLVM::Compiler::Consumer::CodeGen);
  ASSERT_TRUE(Data);
  const ScopedTempFile Artifact("AOTVersionTest", ".wasm");
  const auto &Path = Artifact.get();
  ASSERT_TRUE(CodeGen.codegen(Wasm, std::move(*Data), Path));
  const auto Universal = readFile(Path);
  uint32_t Found = 0;
  setUniversalVersion(Universal, 0, &Found);
  EXPECT_EQ(Found, Expected) << std::hex << Found;

  auto RunsCompiled = [&](Span<const WasmEdge::Byte> Code) {
    writeFile(Path, Code);
    Loader::Loader L(Conf, &Executor::Executor::Intrinsics);
    auto M = L.parseModule(Path);
    EXPECT_TRUE(M);
    if (!M) {
      return false;
    }
    EXPECT_TRUE(Validator.validate(**M));
    Executor::Executor ExecEngine(Conf);
    Runtime::StoreManager Store;
    auto Inst = ExecEngine.instantiateModule(Store, **M);
    EXPECT_TRUE(Inst);
    if (!Inst) {
      return false;
    }
    const auto *Func = (*Inst)->findFuncExports("f");
    if (Func == nullptr) {
      ADD_FAILURE() << "the module has no export \"f\"";
      return false;
    }
    auto R = ExecEngine.invoke(Func, {}, {});
    EXPECT_TRUE(R);
    if (R) {
      EXPECT_EQ((*R)[0].first.get<uint32_t>(), 42U);
    }
    return Func->isCompiledFunction();
  };
  EXPECT_TRUE(RunsCompiled(Universal));
  for (const uint32_t Version : getRejectedVersions()) {
    EXPECT_FALSE(RunsCompiled(setUniversalVersion(Universal, Version)))
        << std::hex << Version;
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
  Configure Conf;
  Conf.getCompilerConfigure().setNativeLinker(NativeLinker);
  Conf.addProposal(Proposal::GC);
  Conf.getCompilerConfigure().setOutputFormat(
      CompilerConfigure::OutputFormat::Native);
  Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
  Loader::Loader Loader(Conf);
  Validator::Validator Validator(Conf);
  LLVM::Compiler Compiler(Conf);
  LLVM::CodeGen CodeGen(Conf);
  auto Mod = Loader.parseModule(Wasm);
  ASSERT_TRUE(Mod);
  ASSERT_TRUE(Validator.validate(**Mod));
  auto Data = Compiler.compile(**Mod, LLVM::Compiler::Consumer::CodeGen);
  ASSERT_TRUE(Data);
  const ScopedTempFile Original("AOTVersionTest", WASMEDGE_LIB_EXTENSION);
  ASSERT_TRUE(CodeGen.codegen(Wasm, std::move(*Data), Original.get()));
  const auto Library = readFile(Original.get());

  Loader::Loader Parser(Conf, &Executor::Executor::Intrinsics);
  auto Run = [&]() -> Expect<uint32_t> {
    EXPECTED_TRY(auto M, Parser.parseModule(Original.get()));
    EXPECTED_TRY(Validator.validate(*M));
    Executor::Executor ExecEngine(Conf);
    Runtime::StoreManager Store;
    EXPECTED_TRY(auto Inst, ExecEngine.instantiateModule(Store, *M));
    const auto *Func = Inst->findFuncExports("f");
    if (Func == nullptr) {
      return Unexpect(ErrCode::Value::FuncNotFound);
    }
    EXPECT_TRUE(Func->isCompiledFunction());
    EXPECTED_TRY(auto R, ExecEngine.invoke(Func, {}, {}));
    return R[0].first.get<uint32_t>();
  };
  auto Result = Run();
  ASSERT_TRUE(Result);
  EXPECT_EQ(*Result, 42U);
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
    auto R = Parser.parseModule(Modified.get());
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

} // namespace
