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

#include "data.h"

#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/Program.h>

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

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

void expectCompiledExports(const VM::VM &VM) {
  const auto *Active = VM.getActiveModule();
  ASSERT_NE(Active, nullptr);
  Active->getFuncExports([](const auto &Exports) {
    for (const auto &[Name, Function] : Exports) {
      EXPECT_TRUE(Function->isCompiledFunction()) << Name;
    }
  });
}

template <typename T> uint64_t getBits(T Value) noexcept {
  uint64_t Bits = 0;
  std::memcpy(&Bits, &Value, sizeof(T));
  return Bits;
}

template <typename R, typename... Args>
R callExport(VM::VM &VM, std::string_view Name, Args... Arguments) {
  const std::array<ValVariant, sizeof...(Args)> Values{
      ValVariant(Arguments)...};
  const std::array<ValType, sizeof...(Args)> Types{
      ValType(std::is_same_v<Args, float> ? TypeCode::F32 : TypeCode::F64)...};
  auto Result = VM.execute(Name, Values, Types);
  EXPECT_TRUE(Result) << Name;
  if (!Result || Result->size() != 1U) {
    ADD_FAILURE() << Name << " returned no single value";
    return R{};
  }
  return (*Result)[0].first.template get<R>();
}

class GrowCallerMemory : public Runtime::HostFunction<GrowCallerMemory> {
public:
  Expect<void> body(const Runtime::CallingFrame &Frame) {
    auto *Memory = Frame.getMemoryByIndex(0);
    if (Memory == nullptr || !Memory->growPage(1)) {
      return Unexpect(ErrCode::Value::HostFuncError);
    }
    return {};
  }
};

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
    EXPECTED_TRY(auto Data,
                 Compiler.compile(*Module, LLVM::Compiler::Consumer::CodeGen));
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

  // Compile the module with each available linker to both output formats and
  // runs Check on an AOT instance of each artifact.
  void checkLibcallArtifacts(Span<const Byte> Wasm, bool GenericBinary,
                             const std::function<void(VM::VM &)> &Check) {
    std::vector<bool> Linkers{true};
#ifdef WASMEDGE_USE_LLD
    Linkers.push_back(false);
#endif
    for (const bool NativeLinker : Linkers) {
      for (const auto Format : {CompilerConfigure::OutputFormat::Native,
                                CompilerConfigure::OutputFormat::Wasm}) {
        SCOPED_TRACE(std::string(NativeLinker ? "native linker" : "lld") +
                     (Format == CompilerConfigure::OutputFormat::Native
                          ? " native output"
                          : " wasm output"));
        const auto Artifact =
            getOutputPath(NativeLinker ? "native" : "lld", Format);
        Configure Conf;
        Conf.getCompilerConfigure().setNativeLinker(NativeLinker);
        Conf.getCompilerConfigure().setOutputFormat(Format);
        Conf.getCompilerConfigure().setGenericBinary(GenericBinary);
        Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
        ASSERT_TRUE(codegen(Conf, Wasm, Artifact));
        VM::VM VM(Conf);
        ASSERT_TRUE(VM.loadWasm(Artifact));
        ASSERT_TRUE(VM.validate());
        ASSERT_TRUE(VM.instantiate());
        ASSERT_NO_FATAL_FAILURE(expectCompiledExports(VM));
        Check(VM);
        VM.cleanup();
      }
    }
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

TEST_F(CodeGenTest, InlinedMinMax) {
  // (module
  //   (func $max32 (param f32 f32) (result f32)
  //     (f32.max (local.get 0) (local.get 1)))
  //   (func $min32 ...) (func $max64 ...) (func $min64 ...)
  //   (func (export "max32") (param f32 f32) (result f32)
  //     (call $max32 (local.get 0) (local.get 1)))
  //   ... the same for "min32", "max64", and "min64")
  const std::array<Byte, 140> MinMaxWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x02, 0x60,
      0x02, 0x7d, 0x7d, 0x01, 0x7d, 0x60, 0x02, 0x7c, 0x7c, 0x01, 0x7c, 0x03,
      0x09, 0x08, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x01, 0x01, 0x07, 0x21,
      0x04, 0x05, 0x6d, 0x61, 0x78, 0x33, 0x32, 0x00, 0x04, 0x05, 0x6d, 0x69,
      0x6e, 0x33, 0x32, 0x00, 0x05, 0x05, 0x6d, 0x61, 0x78, 0x36, 0x34, 0x00,
      0x06, 0x05, 0x6d, 0x69, 0x6e, 0x36, 0x34, 0x00, 0x07, 0x0a, 0x45, 0x08,
      0x07, 0x00, 0x20, 0x00, 0x20, 0x01, 0x97, 0x0b, 0x07, 0x00, 0x20, 0x00,
      0x20, 0x01, 0x96, 0x0b, 0x07, 0x00, 0x20, 0x00, 0x20, 0x01, 0xa5, 0x0b,
      0x07, 0x00, 0x20, 0x00, 0x20, 0x01, 0xa4, 0x0b, 0x08, 0x00, 0x20, 0x00,
      0x20, 0x01, 0x10, 0x00, 0x0b, 0x08, 0x00, 0x20, 0x00, 0x20, 0x01, 0x10,
      0x01, 0x0b, 0x08, 0x00, 0x20, 0x00, 0x20, 0x01, 0x10, 0x02, 0x0b, 0x08,
      0x00, 0x20, 0x00, 0x20, 0x01, 0x10, 0x03, 0x0b};
  checkLibcallArtifacts(MinMaxWasm, false, [](VM::VM &VM) {
    EXPECT_EQ(callExport<float>(VM, "max32"sv, 1.5F, 2.5F), 2.5F);
    EXPECT_EQ(callExport<float>(VM, "min32"sv, 1.5F, 2.5F), 1.5F);
    EXPECT_EQ(callExport<double>(VM, "max64"sv, -1.5, -2.5), -1.5);
    EXPECT_EQ(callExport<double>(VM, "min64"sv, -1.5, -2.5), -2.5);
    EXPECT_EQ(getBits(callExport<double>(VM, "max64"sv, -0.0, 0.0)),
              getBits(0.0));
    EXPECT_EQ(getBits(callExport<float>(VM, "min32"sv, 0.0F, -0.0F)),
              getBits(-0.0F));
    EXPECT_TRUE(std::isnan(callExport<double>(
        VM, "min64"sv, std::numeric_limits<double>::quiet_NaN(), 1.0)));
  });
}

TEST_F(CodeGenTest, GenericBinaryRounding) {
  // (module
  //   (func (export "ceil") (param f64) (result f64) (f64.ceil (local.get 0)))
  //   ... "floor", "trunc", and "nearest" for f64
  //   (func (export "nearest32") (param f32) (result f32)
  //     (f32.nearest (local.get 0)))
  //   (func (export "convert") (param f64) (result i64)
  //     (i64.trunc_f64_s (local.get 0))))
  const std::array<Byte, 132> RoundingWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x10, 0x03, 0x60,
      0x01, 0x7c, 0x01, 0x7c, 0x60, 0x01, 0x7d, 0x01, 0x7d, 0x60, 0x01, 0x7c,
      0x01, 0x7e, 0x03, 0x07, 0x06, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x07,
      0x38, 0x06, 0x04, 0x63, 0x65, 0x69, 0x6c, 0x00, 0x00, 0x05, 0x66, 0x6c,
      0x6f, 0x6f, 0x72, 0x00, 0x01, 0x05, 0x74, 0x72, 0x75, 0x6e, 0x63, 0x00,
      0x02, 0x07, 0x6e, 0x65, 0x61, 0x72, 0x65, 0x73, 0x74, 0x00, 0x03, 0x09,
      0x6e, 0x65, 0x61, 0x72, 0x65, 0x73, 0x74, 0x33, 0x32, 0x00, 0x04, 0x07,
      0x63, 0x6f, 0x6e, 0x76, 0x65, 0x72, 0x74, 0x00, 0x05, 0x0a, 0x25, 0x06,
      0x05, 0x00, 0x20, 0x00, 0x9b, 0x0b, 0x05, 0x00, 0x20, 0x00, 0x9c, 0x0b,
      0x05, 0x00, 0x20, 0x00, 0x9d, 0x0b, 0x05, 0x00, 0x20, 0x00, 0x9e, 0x0b,
      0x05, 0x00, 0x20, 0x00, 0x90, 0x0b, 0x05, 0x00, 0x20, 0x00, 0xb0, 0x0b};
  checkLibcallArtifacts(RoundingWasm, true, [](VM::VM &VM) {
    EXPECT_EQ(callExport<double>(VM, "ceil"sv, -1.5), -1.0);
    EXPECT_EQ(getBits(callExport<double>(VM, "ceil"sv, -0.5)), getBits(-0.0));
    EXPECT_EQ(callExport<double>(VM, "floor"sv, -1.5), -2.0);
    EXPECT_EQ(callExport<double>(VM, "trunc"sv, -2.75), -2.0);
    EXPECT_EQ(callExport<double>(VM, "nearest"sv, 2.5), 2.0);
    EXPECT_EQ(callExport<double>(VM, "nearest"sv, 3.5), 4.0);
    EXPECT_EQ(callExport<double>(VM, "nearest"sv, 4503599627370495.5),
              4503599627370496.0);
    EXPECT_EQ(callExport<float>(VM, "nearest32"sv, -2.5F), -2.0F);
    EXPECT_EQ(callExport<int64_t>(VM, "convert"sv, -2.75), INT64_C(-2));
  });
}

TEST_F(CodeGenTest, GenericBinaryReferences) {
  // The compiled code and the runtime must pass references in the same
  // registers.
  // (module
  //   (table 0 funcref)
  //   (elem declare func $f)
  //   (func $f (export "func") (result i32)
  //     (ref.is_null
  //       (table.get 0 (table.grow 0 (ref.func $f) (i32.const 1)))))
  //   (func (export "null") (result i32)
  //     (ref.is_null
  //       (table.get 0 (table.grow 0 (ref.null func) (i32.const 1))))))
  const std::array<Byte, 79> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
      0x00, 0x01, 0x7f, 0x03, 0x03, 0x02, 0x00, 0x00, 0x04, 0x04, 0x01, 0x70,
      0x00, 0x00, 0x07, 0x0f, 0x02, 0x04, 0x66, 0x75, 0x6e, 0x63, 0x00, 0x00,
      0x04, 0x6e, 0x75, 0x6c, 0x6c, 0x00, 0x01, 0x09, 0x05, 0x01, 0x03, 0x00,
      0x01, 0x00, 0x0a, 0x1b, 0x02, 0x0c, 0x00, 0xd2, 0x00, 0x41, 0x01, 0xfc,
      0x0f, 0x00, 0x25, 0x00, 0xd1, 0x0b, 0x0c, 0x00, 0xd0, 0x70, 0x41, 0x01,
      0xfc, 0x0f, 0x00, 0x25, 0x00, 0xd1, 0x0b};
  checkLibcallArtifacts(Wasm, true, [](VM::VM &VM) {
    auto Result = VM.execute("func"sv);
    ASSERT_TRUE(Result);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), 0U);
    Result = VM.execute("null"sv);
    ASSERT_TRUE(Result);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), 1U);
  });
}

TEST_F(CodeGenTest, ManyZeroResults) {
  // The stores of the zero results must not become a call to the external
  // memset or bzero.
  // (module
  //   (func (export "zeros") (result v128 ...)  ;; 100 results
  //     (local v128)
  //     (local.get 0) ...))                     ;; 100 times
  const std::array<Byte, 339> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x68, 0x01, 0x60,
      0x00, 0x64, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b,
      0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b,
      0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b,
      0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b,
      0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b,
      0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b,
      0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b,
      0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b,
      0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x7b, 0x03, 0x02, 0x01, 0x00, 0x07, 0x09,
      0x01, 0x05, 0x7a, 0x65, 0x72, 0x6f, 0x73, 0x00, 0x00, 0x0a, 0xcf, 0x01,
      0x01, 0xcc, 0x01, 0x01, 0x01, 0x7b, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00,
      0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00,
      0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00,
      0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00,
      0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00,
      0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00,
      0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00,
      0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00,
      0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00,
      0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00,
      0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00,
      0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00,
      0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00,
      0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00,
      0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00,
      0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00,
      0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00,
      0x20, 0x00, 0x0b};
  checkLibcallArtifacts(Wasm, true, [](VM::VM &VM) {
    auto Result = VM.execute("zeros"sv);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 100U);
    for (const auto &[Value, Type] : *Result) {
      EXPECT_TRUE(Value.get<uint128_t>() == uint128_t(0U));
    }
  });
}

TEST_F(CodeGenTest, LeafFunction) {
  // On Windows, the image has no unwind data, and the data section has no bytes
  // in the file.
  // (module (func (export "f")))
  const std::array<Byte, 31> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
      0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01,
      0x66, 0x00, 0x00, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b};
  checkLibcallArtifacts(Wasm, false,
                        [](VM::VM &VM) { EXPECT_TRUE(VM.execute("f"sv)); });
}

TEST_F(CodeGenTest, MemorySizeOrdering) {
  // Test memory.size ordering.
  // 1. Imported and defined shared and non-shared memory32 and memory64.
  // 2. Unoptimized and optimized IR.
  // (module
  //   (import "m" "0" (memory 1 2))
  //   (import "m" "1" (memory i64 1 2 shared))
  //   (import "m" "2" (memory 1 2 shared))
  //   (import "m" "3" (memory i64 1 2))
  //   (memory i64 1 2 shared) (memory 1 2)
  //   (memory i64 1 2) (memory 1 2 shared)
  //   (func (export "s0") (result i32) (memory.size 0))
  //   (func (export "s1") (result i64) (memory.size 1))
  //   (func (export "s2") (result i32) (memory.size 2))
  //   (func (export "s3") (result i64) (memory.size 3))
  //   (func (export "s4") (result i64) (memory.size 4))
  //   (func (export "s5") (result i32) (memory.size 5))
  //   (func (export "s6") (result i64) (memory.size 6))
  //   (func (export "s7") (result i32) (memory.size 7)))
  const std::array<Byte, 166> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x02, 0x60,
      0x00, 0x01, 0x7f, 0x60, 0x00, 0x01, 0x7e, 0x02, 0x21, 0x04, 0x01, 0x6d,
      0x01, 0x30, 0x02, 0x01, 0x01, 0x02, 0x01, 0x6d, 0x01, 0x31, 0x02, 0x07,
      0x01, 0x02, 0x01, 0x6d, 0x01, 0x32, 0x02, 0x03, 0x01, 0x02, 0x01, 0x6d,
      0x01, 0x33, 0x02, 0x05, 0x01, 0x02, 0x03, 0x09, 0x08, 0x00, 0x01, 0x00,
      0x01, 0x01, 0x00, 0x01, 0x00, 0x05, 0x0d, 0x04, 0x07, 0x01, 0x02, 0x01,
      0x01, 0x02, 0x05, 0x01, 0x02, 0x03, 0x01, 0x02, 0x07, 0x29, 0x08, 0x02,
      0x73, 0x30, 0x00, 0x00, 0x02, 0x73, 0x31, 0x00, 0x01, 0x02, 0x73, 0x32,
      0x00, 0x02, 0x02, 0x73, 0x33, 0x00, 0x03, 0x02, 0x73, 0x34, 0x00, 0x04,
      0x02, 0x73, 0x35, 0x00, 0x05, 0x02, 0x73, 0x36, 0x00, 0x06, 0x02, 0x73,
      0x37, 0x00, 0x07, 0x0a, 0x29, 0x08, 0x04, 0x00, 0x3f, 0x00, 0x0b, 0x04,
      0x00, 0x3f, 0x01, 0x0b, 0x04, 0x00, 0x3f, 0x02, 0x0b, 0x04, 0x00, 0x3f,
      0x03, 0x0b, 0x04, 0x00, 0x3f, 0x04, 0x0b, 0x04, 0x00, 0x3f, 0x05, 0x0b,
      0x04, 0x00, 0x3f, 0x06, 0x0b, 0x04, 0x00, 0x3f, 0x07, 0x0b};
  const std::array<bool, 8> Shared{false, true,  true,  false,
                                   true,  false, false, true};
  for (const auto Level : {CompilerConfigure::OptimizationLevel::O0,
                           CompilerConfigure::OptimizationLevel::O3}) {
    Configure Conf;
    Conf.addProposal(Proposal::Threads);
    Conf.addProposal(Proposal::Memory64);
    Conf.addProposal(Proposal::MultiMemories);
    Conf.getCompilerConfigure().setOptimizationLevel(Level);
    Loader::Loader LoaderEngine(Conf);
    Validator::Validator ValidatorEngine(Conf);
    LLVM::Compiler Compiler(Conf);
    auto Module = LoaderEngine.parseModule(Wasm);
    ASSERT_TRUE(Module);
    ASSERT_TRUE(ValidatorEngine.validate(**Module));
    ASSERT_TRUE(Compiler.checkConfigure());
    auto Data = Compiler.compile(**Module, LLVM::Compiler::Consumer::CodeGen);
    ASSERT_TRUE(Data);
    for (size_t I = 0; I < Shared.size(); ++I) {
      SCOPED_TRACE(I);
      const auto *Function = llvm::unwrap(Data->extract().LLModule.unwrap())
                                 ->getFunction("f" + std::to_string(I));
      ASSERT_NE(Function, nullptr);
      unsigned Loads = 0;
      for (const auto &Block : *Function) {
        for (const auto &Instruction : Block) {
          const auto *Load = llvm::dyn_cast<llvm::LoadInst>(&Instruction);
          if (Load != nullptr && Load->isAtomic()) {
            ++Loads;
            EXPECT_EQ(Load->getOrdering(),
                      Shared[I] ? llvm::AtomicOrdering::SequentiallyConsistent
                                : llvm::AtomicOrdering::Unordered);
          }
        }
      }
      EXPECT_EQ(Loads, 1U);
    }
  }
}

TEST_F(CodeGenTest, MemorySizeAfterGrow) {
  // Test memory.size and memory64 bounds after growth.
  // 1. An imported non-shared memory grows in wasm and a host callback.
  // 2. Interpreter, JIT, and AOT observe both changes and the new page.
  // (module
  //   (import "host" "grow" (func $grow))
  //   (import "host" "mem" (memory i64 1 3))
  //   (func (export "run") (result i64) (local $old i64)
  //     (local.set $old (memory.size))
  //     (drop (memory.grow (i64.const 1)))
  //     (call $grow)
  //     (i64.add (i64.sub (memory.size) (local.get $old))
  //              (i64.load (i64.const 131072)))))
  const std::array<Byte, 91> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x60,
      0x00, 0x00, 0x60, 0x00, 0x01, 0x7e, 0x02, 0x1a, 0x02, 0x04, 0x68, 0x6f,
      0x73, 0x74, 0x04, 0x67, 0x72, 0x6f, 0x77, 0x00, 0x00, 0x04, 0x68, 0x6f,
      0x73, 0x74, 0x03, 0x6d, 0x65, 0x6d, 0x02, 0x05, 0x01, 0x03, 0x03, 0x02,
      0x01, 0x01, 0x07, 0x07, 0x01, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x01, 0x0a,
      0x1e, 0x01, 0x1c, 0x01, 0x01, 0x7e, 0x3f, 0x00, 0x21, 0x00, 0x42, 0x01,
      0x40, 0x00, 0x1a, 0x10, 0x00, 0x3f, 0x00, 0x20, 0x00, 0x7d, 0x42, 0x80,
      0x80, 0x08, 0x29, 0x03, 0x00, 0x7c, 0x0b};
  for (const auto Mode : {RunMode::Interpreter, RunMode::JIT, RunMode::AOT}) {
    SCOPED_TRACE(static_cast<unsigned>(Mode));
    Configure Conf;
    Conf.addProposal(Proposal::Memory64);
    Conf.getRuntimeConfigure().setRunMode(Mode);
    Conf.getCompilerConfigure().setOptimizationLevel(
        CompilerConfigure::OptimizationLevel::O3);
    Runtime::Instance::ModuleInstance Host("host");
    Host.addHostFunc("grow", std::make_unique<GrowCallerMemory>());
    ASSERT_TRUE(Host.addHostMemory(
        "mem", std::make_unique<Runtime::Instance::MemoryInstance>(
                   AST::MemoryType(AST::Limit(1, 3, true)))));
    VM::VM VM(Conf);
    ASSERT_TRUE(VM.registerModule(Host));
    if (Mode == RunMode::AOT) {
      const auto Artifact =
          getOutputPath("grow", CompilerConfigure::OutputFormat::Wasm);
      ASSERT_TRUE(codegen(Conf, Wasm, Artifact));
      ASSERT_TRUE(VM.loadWasm(Artifact));
    } else {
      ASSERT_TRUE(VM.loadWasm(Wasm));
    }
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());
    if (Mode != RunMode::Interpreter) {
      ASSERT_NO_FATAL_FAILURE(expectCompiledExports(VM));
    }
    EXPECT_EQ(callExport<uint64_t>(VM, "run"sv), 2U);
  }
}

TEST_F(CodeGenTest, NativeLinkerFollowsBuildAndConfigure) {
  Configure Conf;
#ifdef WASMEDGE_USE_LLD
  EXPECT_FALSE(LLVM::CodeGen::usesNativeLinker(Conf));
#else
  EXPECT_TRUE(LLVM::CodeGen::usesNativeLinker(Conf));
#endif
  Conf.getCompilerConfigure().setNativeLinker(true);
  EXPECT_TRUE(LLVM::CodeGen::usesNativeLinker(Conf));
}

} // namespace
