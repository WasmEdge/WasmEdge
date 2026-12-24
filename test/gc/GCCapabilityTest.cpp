// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/gc/GCCapabilityTest.cpp - GC capability tests -------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains tests for the admission of compiled code: the runtime
/// installs only code with the marker that it can join a collection.
///
//===----------------------------------------------------------------------===//

#ifdef WASMEDGE_USE_LLVM

#include "../common/irdump.h"
#include "../common/logcapture.h"

#include "aot/version.h"
#include "common/defines.h"
#include "common/filesystem.h"
#include "executor/executor.h"
#include "loader/loader.h"
#include "loader/shared_library.h"
#include "validator/validator.h"
#include "vm/vm.h"
#include "llvm/codegen.h"
#include "llvm/compiler.h"
#include "llvm/jit.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <random>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

using namespace std::literals;
using namespace WasmEdge;
using OutputFormat = CompilerConfigure::OutputFormat;

// (module (func (export "answer") (result i32) (i32.const 42)))
constexpr std::array<Byte, 39> AnswerWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05,
    0x01, 0x60, 0x00, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x07,
    0x0a, 0x01, 0x06, 0x61, 0x6e, 0x73, 0x77, 0x65, 0x72, 0x00,
    0x00, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x41, 0x2a, 0x0b};

constexpr std::string_view Advice = "Compile the file again"sv;

Configure getConfigure(bool HasGC, OutputFormat Format = OutputFormat::Wasm,
                       bool NativeLinker = false) {
  Configure Conf;
  Conf.getCompilerConfigure().setNativeLinker(NativeLinker);
  if (!HasGC) {
    Conf.removeProposal(Proposal::GC);
  }
  Conf.getCompilerConfigure().setOutputFormat(Format);
  Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
  return Conf;
}

/// A compiled file of `AnswerWasm`, which goes away at the end of the scope.
class Artifact {
public:
  Artifact(bool HasGC, OutputFormat Format, bool NativeLinker = false)
      : Path(std::filesystem::temp_directory_path() /
             u8path("GCCapabilityTest-" +
                    std::to_string(std::random_device{}()) +
                    (Format == OutputFormat::Wasm ? ".wasm"
                                                  : WASMEDGE_LIB_EXTENSION))) {
    const Configure Conf = getConfigure(HasGC, Format, NativeLinker);
    auto Mod = *Loader::Loader(Conf).parseModule(AnswerWasm);
    EXPECT_TRUE(Validator::Validator(Conf).validate(*Mod));
    auto Data =
        LLVM::Compiler(Conf).compile(*Mod, LLVM::Compiler::Consumer::CodeGen);
    EXPECT_TRUE(Data);
    EXPECT_TRUE(
        LLVM::CodeGen(Conf).codegen(AnswerWasm, std::move(*Data), Path));
  }
  Artifact(const Artifact &) = delete;
  Artifact &operator=(const Artifact &) = delete;
  ~Artifact() noexcept {
    std::error_code EC;
    std::filesystem::remove(Path, EC);
  }

  std::string read() const {
    std::ifstream In(Path, std::ios::binary);
    return {std::istreambuf_iterator<char>(In),
            std::istreambuf_iterator<char>()};
  }
  void write(std::string_view Data) const {
    std::ofstream(Path, std::ios::binary) << Data;
  }
  /// Change the byte at `Offset` from the version in the AOT section to `To`.
  /// Checks that the byte is `From`, if it is known.
  void patchSection(size_t Offset, std::optional<uint32_t> From,
                    uint32_t To) const {
    auto Data = read();
    const auto Name = Data.rfind("\x08wasmedge"sv);
    ASSERT_NE(Name, std::string::npos);
    auto &Target = Data[Name + 9 + Offset];
    ASSERT_EQ(static_cast<Byte>(Target),
              From.value_or(static_cast<Byte>(Target)));
    Target = static_cast<char>(To);
    write(Data);
  }

  const std::filesystem::path Path;
};

/// Run the file in the AOT mode. Gives whether "answer" ran compiled.
Expect<bool> runsCompiled(const std::filesystem::path &Path, bool HasGC) {
  VM::VM VM(getConfigure(HasGC));
  EXPECTED_TRY(VM.loadWasm(Path));
  EXPECTED_TRY(VM.validate());
  EXPECTED_TRY(VM.instantiate());
  EXPECTED_TRY(auto Returns, VM.execute("answer"));
  EXPECT_EQ(Returns[0].first.get<uint32_t>(), 42U);
  return VM.getActiveModule()->findFuncExports("answer")->isCompiledFunction();
}

TEST(GCCapabilityTest, UnmarkedFileRunsInterpreted) {
  // Test a file whose compiled code cannot join a collection, with the GC
  // proposal on and off and with each linker.
  //
  //   1.  A universal Wasm file with no marker.
  //   2.  A universal Wasm file of an older AOT version.
  //   3.  A universal Wasm file for another system or architecture. A new
  //       compilation with the same options does not help.
  //   4.  A native library with no marker does not load.
  const auto ExpectInterpreted = [](const Artifact &File, bool HasGC,
                                    std::string_view Cause, bool HasAdvice) {
    {
      const LogCapture Log;
      const auto Mod =
          Loader::Loader(getConfigure(HasGC), &Executor::Executor::Intrinsics)
              .parseModule(File.Path);
      ASSERT_TRUE(Mod);
      EXPECT_EQ(LogCapture::join(Log.Errors), "");
      ASSERT_EQ(Log.Warnings.size(), 1U) << LogCapture::join(Log.Warnings);
      EXPECT_NE(Log.Warnings[0].find(Cause), std::string::npos)
          << Log.Warnings[0];
      EXPECT_EQ(Log.Warnings[0].find(Advice) != std::string::npos, HasAdvice)
          << Log.Warnings[0];
      EXPECT_FALSE((*Mod)->getSymbol());
      EXPECT_FALSE((*Mod)
                       ->getTypeSection()
                       .getContent()[0]
                       .getCompositeType()
                       .getFuncType()
                       .getSymbol());
      ASSERT_EQ((*Mod)->getCodeSection().getContent().size(), 1U);
      for (const auto &Seg : (*Mod)->getCodeSection().getContent()) {
        EXPECT_FALSE(Seg.getSymbol());
      }
    }
    EXPECT_EQ(runsCompiled(File.Path, HasGC), false);
  };
  for (const auto &[HasGC, NativeLinker] :
       {std::pair{true, true}, {true, false}, {false, true}, {false, false}}) {
    SCOPED_TRACE(HasGC ? "with the GC proposal" : "without the GC proposal");
    SCOPED_TRACE(NativeLinker ? "native linker" : "default linker");

    // 1. The marker follows the version, the system, and the architecture.
    {
      const Artifact File(HasGC, OutputFormat::Wasm, NativeLinker);
      ASSERT_NO_FATAL_FAILURE(File.patchSection(3, 1, 0));
      ExpectInterpreted(File, HasGC, "marker"sv, true);
    }

    // 2.
    {
      const Artifact File(HasGC, OutputFormat::Wasm, NativeLinker);
      ASSERT_NO_FATAL_FAILURE(
          File.patchSection(0, AOT::kBinaryVersion, AOT::kBinaryVersion - 1));
      ExpectInterpreted(File, HasGC, "AOT version"sv, true);
    }

    // 3.
    for (const auto &[Offset, Cause] :
         {std::pair{size_t{1}, "operating system"sv},
          std::pair{size_t{2}, "architecture"sv}}) {
      const Artifact File(HasGC, OutputFormat::Wasm, NativeLinker);
      ASSERT_NO_FATAL_FAILURE(File.patchSection(Offset, std::nullopt, 0x7F));
      ExpectInterpreted(File, HasGC, Cause, false);
    }

#if WASMEDGE_OS_LINUX
    // 4. With another name in the symbol table, no lookup finds the marker.
    {
      const Artifact File(HasGC, OutputFormat::Native, NativeLinker);
      auto Data = File.read();
      size_t Pos = Data.find("gc.capable"sv);
      ASSERT_NE(Pos, std::string::npos);
      for (; Pos != std::string::npos; Pos = Data.find("gc.capable"sv, Pos)) {
        Data[Pos] = 'x';
      }
      File.write(Data);
      const LogCapture Log;
      const auto Res = runsCompiled(File.Path, HasGC);
      const auto Errors = LogCapture::join(Log.Errors);
      EXPECT_EQ(Errors.find("AOT section"sv), std::string::npos) << Errors;
      EXPECT_NE(Errors.find("shared library"sv), std::string::npos) << Errors;
      EXPECT_NE(Errors.find("marker"sv), std::string::npos) << Errors;
      EXPECT_NE(Errors.find(Advice), std::string::npos) << Errors;
      ASSERT_FALSE(Res);
      EXPECT_EQ(Res.error(), ErrCode::Value::MalformedVersion);
    }
#endif
  }
}

TEST(GCCapabilityTest, CurrentSectionWins) {
  // Test a file with the AOT sections of an old and of the current compiler.
  // In each order, the code runs compiled with no warning and no error.
  const Artifact File(true, OutputFormat::Wasm);
  const auto Current = File.read();
  ASSERT_NO_FATAL_FAILURE(
      File.patchSection(0, AOT::kBinaryVersion, AOT::kBinaryVersion - 1));
  const auto Old = File.read();
  // The section is behind the module.
  for (const auto &Data : {Old + Current.substr(AnswerWasm.size()),
                           Current + Old.substr(AnswerWasm.size())}) {
    File.write(Data);
    const LogCapture Log;
    const auto Res = runsCompiled(File.Path, true);
    EXPECT_EQ(LogCapture::join(Log.Warnings), "");
    EXPECT_EQ(LogCapture::join(Log.Errors), "");
    EXPECT_EQ(Res, true);
  }
}

TEST(GCCapabilityTest, MarkerSurvivesRoundTrip) {
  // Test that all compiled code has the marker, whatever the GC proposal flag
  // and the linker.
  //
  //   1.  A universal Wasm file.
  //   2.  A native library.
  //   3.  JIT code, also of a lazy JIT with no function body yet.
  for (const auto &[HasGC, NativeLinker] :
       {std::pair{true, true}, {true, false}, {false, true}, {false, false}}) {
    SCOPED_TRACE(HasGC ? "with the GC proposal" : "without the GC proposal");
    SCOPED_TRACE(NativeLinker ? "native linker" : "default linker");

    // 1.
    {
      const Artifact File(HasGC, OutputFormat::Wasm, NativeLinker);
      const auto Mod =
          Loader::Loader(getConfigure(HasGC), &Executor::Executor::Intrinsics)
              .parseModule(File.Path);
      ASSERT_TRUE(Mod);
      EXPECT_TRUE((*Mod)->getAOTSection().getGCCapable());
      EXPECT_TRUE((*Mod)->getCodeSection().getContent()[0].getSymbol());
      EXPECT_EQ(runsCompiled(File.Path, HasGC), true);
    }

    // 2.
    {
      const Artifact File(HasGC, OutputFormat::Native, NativeLinker);
      const auto Library = std::make_shared<Loader::SharedLibrary>();
      ASSERT_TRUE(Library->load(File.Path));
      EXPECT_TRUE(Library->isGCCapable());
      EXPECT_EQ(runsCompiled(File.Path, HasGC), true);
    }

    // 3.
    {
      const Configure Conf = getConfigure(HasGC);
      const auto Mod = *Loader::Loader(Conf).parseModule(AnswerWasm);
      ASSERT_TRUE(Validator::Validator(Conf).validate(*Mod));
      const auto Eager = LLVM::JIT(Conf).load(
          *LLVM::Compiler(Conf).compile(*Mod, LLVM::Compiler::Consumer::JIT));
      ASSERT_TRUE(Eager);
      EXPECT_TRUE((*Eager)->isGCCapable());
      auto Data = LLVM::Compiler(Conf).compileInfrastructure(*Mod);
      ASSERT_TRUE(Data);
      const auto Lazy = LLVM::JIT(Conf).loadLazy(*Data);
      ASSERT_TRUE(Lazy);
      EXPECT_TRUE((*Lazy)->isGCCapable());
    }
  }
}

TEST(GCCapabilityTest, PrologueHasSafepointPoll) {
  // Test the number of the safepoint polls in compiled code, with the GC
  // proposal on and off, for code that is interruptible and code that is not.
  //
  //   1.  A function with no loop has one at its entry.
  //   2.  A function with two nested loops has one more after the label of each
  //       loop.
  // (module
  //   (func (export "leaf") (result i32) (i32.const 42))
  //   (func (export "nest") (param i32)
  //     (loop (loop (br_if 0 (local.get 0))) (br_if 0 (local.get 0)))))
  const std::array<Byte, 66> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x02,
      0x60, 0x00, 0x01, 0x7f, 0x60, 0x01, 0x7f, 0x00, 0x03, 0x03, 0x02,
      0x00, 0x01, 0x07, 0x0f, 0x02, 0x04, 0x6c, 0x65, 0x61, 0x66, 0x00,
      0x00, 0x04, 0x6e, 0x65, 0x73, 0x74, 0x00, 0x01, 0x0a, 0x17, 0x02,
      0x04, 0x00, 0x41, 0x2a, 0x0b, 0x10, 0x00, 0x03, 0x40, 0x03, 0x40,
      0x20, 0x00, 0x0d, 0x00, 0x0b, 0x20, 0x00, 0x0d, 0x00, 0x0b, 0x0b};
  for (const bool HasGC : {true, false}) {
    for (const bool IsInterruptible : {true, false}) {
      SCOPED_TRACE((HasGC ? 2 : 0) + (IsInterruptible ? 1 : 0));
      auto Conf = getConfigure(HasGC);
      Conf.getCompilerConfigure().setInterruptible(IsInterruptible);
      // The optimizer copies and merges blocks.
      Conf.getCompilerConfigure().setOptimizationLevel(
          CompilerConfigure::OptimizationLevel::O0);
      const auto IR = compileToIR(Conf, Wasm);
      // Number of polls at the entry and after the label of each loop.
      const auto CountPolls = [&IR](std::string_view Func) {
        const auto Start = IR.find(Func);
        EXPECT_NE(Start, std::string::npos);
        std::istringstream Code(
            IR.substr(Start, IR.find("\n}\n", Start) - Start));
        static const std::regex LoopLabel("^loop\\d*:.*");
        std::vector<uint32_t> Counts{0};
        for (std::string Line; std::getline(Code, Line);) {
          if (std::regex_match(Line, LoopLabel)) {
            Counts.push_back(0);
          } else if (Line.rfind("gcsp.park"sv, 0) == 0) {
            ++Counts.back();
          }
        }
        return Counts;
      };
      EXPECT_EQ(CountPolls("@f0("sv), (std::vector<uint32_t>{1}));
      EXPECT_EQ(CountPolls("@f1("sv), (std::vector<uint32_t>{1, 1, 1}));
    }
  }
}

} // namespace

#endif // WASMEDGE_USE_LLVM
