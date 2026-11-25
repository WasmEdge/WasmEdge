// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/llvm/CodeGenTest.cpp - AOT code generation tests ----===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains tests of the AOT code generator with each linker.
///
//===----------------------------------------------------------------------===//

#include "LinkerCommonTestHelpers.h"

#include "common/defines.h"
#include "loader/loader.h"
#include "validator/validator.h"
#include "vm/vm.h"
#include "llvm/codegen.h"
#include "llvm/compiler.h"

#include <llvm/Support/Program.h>

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace {

using namespace std::literals;
using namespace WasmEdge;
using WasmEdge::LLVM::Test::ScopedCurrentPath;
using WasmEdge::LLVM::Test::ScopedTempDirectory;

// (module
//   (global $g (mut i32) (i32.const 187))
//   (func (export "read") (result i32)
//     (global.get $g)))
const std::array<Byte, 46> ReadWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
    0x00, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x06, 0x07, 0x01, 0x7f, 0x01,
    0x41, 0xbb, 0x01, 0x0b, 0x07, 0x08, 0x01, 0x04, 0x72, 0x65, 0x61, 0x64,
    0x00, 0x00, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x23, 0x00, 0x0b};

class CodeGenTest : public testing::Test {
protected:
  void SetUp() override {
    TempDirectory.emplace("WasmEdgeCodeGen-");
    Path = TempDirectory->getPath();
  }

  void TearDown() override { TempDirectory.reset(); }

  static Expect<void> codegen(const Configure &Conf, Span<const Byte> Wasm,
                              const std::filesystem::path &OutputPath) {
    Loader::Loader LoaderEngine(Conf);
    Validator::Validator ValidatorEngine(Conf);
    LLVM::Compiler Compiler(Conf);
    LLVM::CodeGen CodeGen(Conf);
    EXPECTED_TRY(auto Module, LoaderEngine.parseModule(Wasm));
    EXPECTED_TRY(ValidatorEngine.validate(*Module));
    EXPECTED_TRY(Compiler.checkConfigure());
    EXPECTED_TRY(auto Data, Compiler.compile(*Module));
    return CodeGen.codegen(Wasm, std::move(Data), OutputPath);
  }

  std::filesystem::path getOutputPath(std::string_view Stem,
                                      CompilerConfigure::OutputFormat Format) {
    auto Result = Path / Stem;
    Result.replace_extension(Format == CompilerConfigure::OutputFormat::Native
                                 ? std::string_view(WASMEDGE_LIB_EXTENSION)
                                 : ".wasm"sv);
    return Result;
  }

  void compileAndRun(bool NativeLinker, CompilerConfigure::OutputFormat Format,
                     bool StripDebug = false) {
    Configure Conf;
    Conf.getCompilerConfigure().setNativeLinker(NativeLinker);
    Conf.getCompilerConfigure().setOutputFormat(Format);
    Conf.getCompilerConfigure().setOptimizationLevel(
        CompilerConfigure::OptimizationLevel::O0);
    Conf.getRuntimeConfigure().setRunMode(RunMode::Interpreter);

    auto OutputPath = getOutputPath("linker", Format);
    ASSERT_TRUE(codegen(Conf, ReadWasm, OutputPath));
    if (StripDebug) {
      auto ObjCopy = llvm::sys::findProgramByName("objcopy");
      if (!ObjCopy) {
        GTEST_SKIP() << "objcopy is not installed";
      }
      std::string Error;
      // Copy one section of this test binary to see if objcopy knows the
      // format of the host.
      const std::string Self =
          std::filesystem::read_symlink("/proc/self/exe").u8string();
      const std::string Probe = (Path / "probe").u8string();
      const llvm::StringRef ProbeArgs[] = {*ObjCopy, "-j", ".interp", Self,
                                           Probe};
      if (llvm::sys::ExecuteAndWait(*ObjCopy, ProbeArgs, {}, {}, 0, 0,
                                    &Error) != 0) {
        GTEST_SKIP() << *ObjCopy << " does not support the host format";
      }
      auto Stripped = getOutputPath("stripped", Format);
      const std::string Input = OutputPath.u8string();
      const std::string Output = Stripped.u8string();
      const llvm::StringRef Args[] = {*ObjCopy, "--strip-debug", Input, Output};
      ASSERT_EQ(llvm::sys::ExecuteAndWait(*ObjCopy, Args, {}, {}, 0, 0, &Error),
                0)
          << Error;
      OutputPath = Stripped;
    }

    Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
    VM::VM VM(Conf);
    ASSERT_TRUE(VM.loadWasm(OutputPath));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());
    const auto *Active = VM.getActiveModule();
    ASSERT_NE(Active, nullptr);
    const auto *Function = Active->findFuncExports("read"sv);
    ASSERT_NE(Function, nullptr);
    ASSERT_TRUE(Function->isCompiledFunction());
    auto Result = VM.execute("read"sv);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 1U);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(187));
  }

  Expect<void> dump() {
    Configure Conf;
    Conf.getCompilerConfigure().setDumpIR(true);
    Conf.getCompilerConfigure().setOutputFormat(
        CompilerConfigure::OutputFormat::Native);
    ScopedCurrentPath CurrentPath(Path);
    return codegen(
        Conf, ReadWasm,
        getOutputPath("output", CompilerConfigure::OutputFormat::Native));
  }

  std::optional<ScopedTempDirectory> TempDirectory;
  std::filesystem::path Path;
};

TEST_F(CodeGenTest, NativeLinkerNativeOutput) {
  compileAndRun(true, CompilerConfigure::OutputFormat::Native);
}

TEST_F(CodeGenTest, NativeLinkerWasmOutput) {
  compileAndRun(true, CompilerConfigure::OutputFormat::Wasm);
}

#if WASMEDGE_OS_LINUX
TEST_F(CodeGenTest, NativeLinkerOutputSurvivesObjcopy) {
  compileAndRun(true, CompilerConfigure::OutputFormat::Native, true);
}
#endif

TEST_F(CodeGenTest, DefaultLinkerNativeOutput) {
  compileAndRun(false, CompilerConfigure::OutputFormat::Native);
}

TEST_F(CodeGenTest, DefaultLinkerWasmOutput) {
  compileAndRun(false, CompilerConfigure::OutputFormat::Wasm);
}

TEST_F(CodeGenTest, DumpWritesObjectFile) {
  ASSERT_TRUE(dump());
  const auto ObjectPath = Path / "wasm.o";
  ASSERT_TRUE(std::filesystem::is_regular_file(ObjectPath));
  EXPECT_GT(std::filesystem::file_size(ObjectPath), 4U);

  std::ifstream Object(ObjectPath, std::ios_base::binary);
  std::array<char, 4> Magic{};
  ASSERT_TRUE(Object.read(Magic.data(), Magic.size()));
#if WASMEDGE_OS_LINUX
  EXPECT_EQ(Magic, (std::array<char, 4>{0x7F, 'E', 'L', 'F'}));
#endif
}

TEST_F(CodeGenTest, DumpPropagatesOpenFailure) {
  std::filesystem::create_directory(Path / "wasm.o");
  auto Result = dump();
  ASSERT_FALSE(Result);
  EXPECT_EQ(Result.error(), ErrCode::Value::IllegalPath);
}

#if WASMEDGE_OS_LINUX
TEST_F(CodeGenTest, DumpPropagatesWriteFailure) {
  std::filesystem::create_symlink("/dev/full", Path / "wasm.o");
  auto Result = dump();
  ASSERT_FALSE(Result);
  EXPECT_EQ(Result.error(), ErrCode::Value::IllegalPath);
}
#endif

} // namespace
