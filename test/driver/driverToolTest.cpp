// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/defines.h"
#include "common/filesystem.h"
#include "common/spdlog.h"
#include "driver/tool.h"
#include "driver/unitool.h"
#include "po/argument_parser.h"

#include <algorithm>
#include <array>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <iterator>
#include <string>
#if !WASMEDGE_OS_WINDOWS
#include <unistd.h>
#endif
#include <vector>

namespace {

std::string TestDataPath;

std::string writeWasmToFile(const uint8_t *Data, size_t Size,
                            const std::string &FileName) {
  std::string Path = TestDataPath + "/" + FileName;
  std::filesystem::create_directories(TestDataPath);
  std::ofstream Ofs(Path, std::ios::binary);
  Ofs.write(reinterpret_cast<const char *>(Data),
            static_cast<std::streamsize>(Size));
  Ofs.close();
  return Path;
}

int callTool(WasmEdge::Driver::ToolType Type,
             std::initializer_list<const char *> Args) {
  std::vector<const char *> Argv = {"wasmedge"};
  Argv.insert(Argv.end(), Args.begin(), Args.end());
  return WasmEdge::Driver::UniTool(static_cast<int>(Argv.size()), Argv.data(),
                                   Type);
}

int callParse(std::initializer_list<const char *> Args) {
  return callTool(WasmEdge::Driver::ToolType::Parse, Args);
}

int callValidate(std::initializer_list<const char *> Args) {
  return callTool(WasmEdge::Driver::ToolType::Validate, Args);
}

int callCompile(std::initializer_list<const char *> Args) {
  return callTool(WasmEdge::Driver::ToolType::Compiler, Args);
}

int callInstantiate(std::initializer_list<const char *> Args) {
  return callTool(WasmEdge::Driver::ToolType::Instantiate, Args);
}

int callRun(std::initializer_list<const char *> Args) {
  return callTool(WasmEdge::Driver::ToolType::Tool, Args);
}

int callUniToolAll(std::initializer_list<const char *> Args) {
  return callTool(WasmEdge::Driver::ToolType::All, Args);
}

#if !WASMEDGE_OS_WINDOWS
struct ToolResult {
  int ExitCode;
  std::string Stdout;
};

ToolResult callParseCaptureStdout(std::initializer_list<const char *> Args) {
  int Pipe[2];
  if (pipe(Pipe) != 0) {
    return {-1, {}};
  }
  int SavedStdout = dup(STDOUT_FILENO);
  dup2(Pipe[1], STDOUT_FILENO);
  close(Pipe[1]);
  int Ret = callParse(Args);
  fflush(stdout);
  dup2(SavedStdout, STDOUT_FILENO);
  close(SavedStdout);
  std::string Output;
  char Buf[4096];
  ssize_t N;
  while ((N = read(Pipe[0], Buf, sizeof(Buf))) > 0) {
    Output.append(Buf, static_cast<size_t>(N));
  }
  close(Pipe[0]);
  return {Ret, std::move(Output)};
}

::testing::AssertionResult
containsAll(const std::string &Output,
            std::initializer_list<const char *> Needles) {
  for (const char *Needle : Needles) {
    if (Output.find(Needle) == std::string::npos) {
      return ::testing::AssertionFailure()
             << "output missing substring: \"" << Needle << "\"\n"
             << "full output:\n"
             << Output;
    }
  }
  return ::testing::AssertionSuccess();
}

::testing::AssertionResult
containsNone(const std::string &Output,
             std::initializer_list<const char *> Needles) {
  for (const char *Needle : Needles) {
    if (Output.find(Needle) != std::string::npos) {
      return ::testing::AssertionFailure()
             << "output unexpectedly contains substring: \"" << Needle << "\"\n"
             << "full output:\n"
             << Output;
    }
  }
  return ::testing::AssertionSuccess();
}
#endif

// simple.wasm: self-contained module exporting add, sub, memory, counter.
// Has types, functions, memory, mutable global, name section.
static const std::array<uint8_t, 127> SimpleWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x07, 0x01, 0x60,
    0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x03, 0x03, 0x02, 0x00, 0x00, 0x05, 0x03,
    0x01, 0x00, 0x01, 0x06, 0x06, 0x01, 0x7f, 0x01, 0x41, 0x00, 0x0b, 0x07,
    0x20, 0x04, 0x03, 0x61, 0x64, 0x64, 0x00, 0x00, 0x03, 0x73, 0x75, 0x62,
    0x00, 0x01, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00, 0x07,
    0x63, 0x6f, 0x75, 0x6e, 0x74, 0x65, 0x72, 0x03, 0x00, 0x0a, 0x11, 0x02,
    0x07, 0x00, 0x20, 0x00, 0x20, 0x01, 0x6a, 0x0b, 0x07, 0x00, 0x20, 0x00,
    0x20, 0x01, 0x6b, 0x0b, 0x00, 0x25, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x01,
    0x0b, 0x02, 0x00, 0x03, 0x61, 0x64, 0x64, 0x01, 0x03, 0x73, 0x75, 0x62,
    0x02, 0x05, 0x02, 0x00, 0x00, 0x01, 0x00, 0x07, 0x0a, 0x01, 0x00, 0x07,
    0x63, 0x6f, 0x75, 0x6e, 0x74, 0x65, 0x72};

// numeric.wasm: exports add64 (param i64 i64) (result i64) and
// addf (param f32 f64) (result f64).
static const std::array<uint8_t, 66> NumericWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x02,
    0x60, 0x02, 0x7e, 0x7e, 0x01, 0x7e, 0x60, 0x02, 0x7d, 0x7c, 0x01,
    0x7c, 0x03, 0x03, 0x02, 0x00, 0x01, 0x07, 0x10, 0x02, 0x05, 0x61,
    0x64, 0x64, 0x36, 0x34, 0x00, 0x00, 0x04, 0x61, 0x64, 0x64, 0x66,
    0x00, 0x01, 0x0a, 0x12, 0x02, 0x07, 0x00, 0x20, 0x00, 0x20, 0x01,
    0x7c, 0x0b, 0x08, 0x00, 0x20, 0x00, 0xbb, 0x20, 0x01, 0xa0, 0x0b};

// invalid.wasm: declares (func (result i32)) but body pushes two i32 values
// without consuming the extra one, causing a type mismatch during validation.
static const std::array<uint8_t, 29> InvalidWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05,
    0x01, 0x60, 0x00, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x0a,
    0x08, 0x01, 0x06, 0x00, 0x41, 0x01, 0x41, 0x02, 0x0b};

// Truncated wasm: valid magic + version, then garbage bytes.
static const std::array<uint8_t, 12> TruncatedWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF};

// ELF header bytes, not wasm at all.
static const std::array<uint8_t, 8> NotWasmBytes{0x7f, 0x45, 0x4c, 0x46,
                                                 0x00, 0x00, 0x00, 0x00};

// Minimal valid wasm: just the magic number and version, no sections.
static const std::array<uint8_t, 8> MinimalWasm{0x00, 0x61, 0x73, 0x6d,
                                                0x01, 0x00, 0x00, 0x00};

// parse_test.wasm: compiled from parse_test.wat with --debug-names.
// Contains: 4 types, 5 imports (func, memory, table, 2 globals),
// 4 functions, 6 globals (various types + init exprs), 12 exports,
// name section with function and global names.
static const std::array<uint8_t, 502> ParseTestWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x15, 0x04, 0x60,
    0x02, 0x7f, 0x7f, 0x02, 0x7f, 0x7f, 0x60, 0x01, 0x7f, 0x00, 0x60, 0x00,
    0x00, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x02, 0x44, 0x05, 0x03, 0x65,
    0x6e, 0x76, 0x03, 0x6c, 0x6f, 0x67, 0x00, 0x01, 0x03, 0x65, 0x6e, 0x76,
    0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x01, 0x01, 0x0a, 0x03,
    0x65, 0x6e, 0x76, 0x05, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x01, 0x70, 0x00,
    0x01, 0x03, 0x65, 0x6e, 0x76, 0x05, 0x67, 0x5f, 0x6d, 0x75, 0x74, 0x03,
    0x7f, 0x01, 0x03, 0x65, 0x6e, 0x76, 0x07, 0x67, 0x5f, 0x63, 0x6f, 0x6e,
    0x73, 0x74, 0x03, 0x7f, 0x00, 0x03, 0x05, 0x04, 0x02, 0x03, 0x00, 0x01,
    0x06, 0x2a, 0x06, 0x7f, 0x00, 0x41, 0x2a, 0x0b, 0x7e, 0x00, 0x42, 0xe4,
    0x00, 0x0b, 0x7d, 0x00, 0x43, 0xc3, 0xf5, 0x48, 0x40, 0x0b, 0x7c, 0x00,
    0x44, 0x58, 0x39, 0xb4, 0xc8, 0x76, 0xbe, 0x05, 0x40, 0x0b, 0x7f, 0x01,
    0x41, 0x00, 0x0b, 0x7f, 0x00, 0x23, 0x01, 0x0b, 0x07, 0x80, 0x01, 0x0c,
    0x05, 0x67, 0x5f, 0x69, 0x33, 0x32, 0x03, 0x02, 0x05, 0x67, 0x5f, 0x69,
    0x36, 0x34, 0x03, 0x03, 0x05, 0x67, 0x5f, 0x66, 0x33, 0x32, 0x03, 0x04,
    0x05, 0x67, 0x5f, 0x66, 0x36, 0x34, 0x03, 0x05, 0x0b, 0x67, 0x5f, 0x6d,
    0x75, 0x74, 0x5f, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x03, 0x06, 0x08, 0x6e,
    0x6f, 0x70, 0x5f, 0x66, 0x75, 0x6e, 0x63, 0x00, 0x01, 0x08, 0x61, 0x64,
    0x64, 0x5f, 0x66, 0x75, 0x6e, 0x63, 0x00, 0x02, 0x09, 0x73, 0x77, 0x61,
    0x70, 0x5f, 0x66, 0x75, 0x6e, 0x63, 0x00, 0x03, 0x0b, 0x63, 0x61, 0x6c,
    0x6c, 0x5f, 0x69, 0x6d, 0x70, 0x6f, 0x72, 0x74, 0x00, 0x04, 0x06, 0x6d,
    0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00, 0x05, 0x74, 0x61, 0x62, 0x6c,
    0x65, 0x01, 0x00, 0x0d, 0x67, 0x5f, 0x66, 0x72, 0x6f, 0x6d, 0x5f, 0x69,
    0x6d, 0x70, 0x6f, 0x72, 0x74, 0x03, 0x07, 0x0a, 0x1b, 0x04, 0x03, 0x00,
    0x01, 0x0b, 0x07, 0x00, 0x20, 0x00, 0x20, 0x01, 0x6a, 0x0b, 0x06, 0x00,
    0x20, 0x01, 0x20, 0x00, 0x0b, 0x06, 0x00, 0x20, 0x00, 0x10, 0x00, 0x0b,
    0x00, 0xbb, 0x01, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x3c, 0x05, 0x00,
    0x0d, 0x69, 0x6d, 0x70, 0x6f, 0x72, 0x74, 0x65, 0x64, 0x5f, 0x66, 0x75,
    0x6e, 0x63, 0x01, 0x08, 0x6e, 0x6f, 0x70, 0x5f, 0x66, 0x75, 0x6e, 0x63,
    0x02, 0x08, 0x61, 0x64, 0x64, 0x5f, 0x66, 0x75, 0x6e, 0x63, 0x03, 0x09,
    0x73, 0x77, 0x61, 0x70, 0x5f, 0x66, 0x75, 0x6e, 0x63, 0x04, 0x0b, 0x63,
    0x61, 0x6c, 0x6c, 0x5f, 0x69, 0x6d, 0x70, 0x6f, 0x72, 0x74, 0x02, 0x0b,
    0x05, 0x00, 0x00, 0x01, 0x00, 0x02, 0x00, 0x03, 0x00, 0x04, 0x00, 0x04,
    0x0c, 0x01, 0x00, 0x09, 0x73, 0x77, 0x61, 0x70, 0x5f, 0x74, 0x79, 0x70,
    0x65, 0x07, 0x5b, 0x08, 0x00, 0x0e, 0x69, 0x6d, 0x70, 0x6f, 0x72, 0x74,
    0x65, 0x64, 0x5f, 0x67, 0x5f, 0x6d, 0x75, 0x74, 0x01, 0x10, 0x69, 0x6d,
    0x70, 0x6f, 0x72, 0x74, 0x65, 0x64, 0x5f, 0x67, 0x5f, 0x63, 0x6f, 0x6e,
    0x73, 0x74, 0x02, 0x05, 0x67, 0x5f, 0x69, 0x33, 0x32, 0x03, 0x05, 0x67,
    0x5f, 0x69, 0x36, 0x34, 0x04, 0x05, 0x67, 0x5f, 0x66, 0x33, 0x32, 0x05,
    0x05, 0x67, 0x5f, 0x66, 0x36, 0x34, 0x06, 0x0b, 0x67, 0x5f, 0x6d, 0x75,
    0x74, 0x5f, 0x6c, 0x6f, 0x63, 0x61, 0x6c, 0x07, 0x0d, 0x67, 0x5f, 0x66,
    0x72, 0x6f, 0x6d, 0x5f, 0x69, 0x6d, 0x70, 0x6f, 0x72, 0x74};

// mem_no_max.wasm: imports env.memory with min=1, no max limit.
static const std::array<uint8_t, 25> MemNoMaxWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x02,
    0x0f, 0x01, 0x03, 0x65, 0x6e, 0x76, 0x06, 0x6d, 0x65,
    0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00, 0x01};

// v128_init_test.wasm: compiled from v128_init_test.wat.
// Defines a v128 global initialized by v128.const i32x4 1 2 3 4.
static const std::array<uint8_t, 32> V128InitWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x06, 0x16, 0x01,
    0x7b, 0x00, 0xfd, 0x0c, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00,
    0x00, 0x03, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x0b};

// sections_test.wasm: compiled from sections_test.wat.
// Defines its own table (funcref, min=2 max=3), memory (min=1 max=2), a
// nullary start function, an active and a passive element segment (both
// referencing the start function), an active and a passive data segment.
static const std::array<uint8_t, 70> SectionsTestWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
    0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x04, 0x05, 0x01, 0x70, 0x01, 0x02,
    0x03, 0x05, 0x04, 0x01, 0x01, 0x01, 0x02, 0x08, 0x01, 0x00, 0x09, 0x0b,
    0x02, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x0c,
    0x01, 0x02, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b, 0x0b, 0x0c, 0x02, 0x00,
    0x41, 0x00, 0x0b, 0x02, 0x61, 0x62, 0x01, 0x02, 0x63, 0x64};

// tag_import_test.wasm: compiled from tag_import_test.wat.
// Imports a tag "env"."tag" whose signature is type[0] (func (param i32)).
static const std::array<uint8_t, 29> TagImportTestWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05,
    0x01, 0x60, 0x01, 0x7f, 0x00, 0x02, 0x0c, 0x01, 0x03, 0x65,
    0x6e, 0x76, 0x03, 0x74, 0x61, 0x67, 0x04, 0x00, 0x00};

// tag_section_test.wasm: compiled from tag_section_test.wat.
// Defines a tag whose signature is type[0] (func (param i32)).
static const std::array<uint8_t, 20> TagSectionTestWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05,
    0x01, 0x60, 0x01, 0x7f, 0x00, 0x0d, 0x03, 0x01, 0x00, 0x00};

// ref_null_init_test.wasm: hand-assembled from ref_null_init_test.wat.
// Defines a funcref, an externref and a (ref null 0) global, where type[0] is
// (func), all initialized by ref.null.
static const std::array<uint8_t, 33> RefNullInitWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
    0x60, 0x00, 0x00, 0x06, 0x11, 0x03, 0x70, 0x00, 0xd0, 0x70, 0x0b,
    0x6f, 0x00, 0xd0, 0x6f, 0x0b, 0x63, 0x00, 0x00, 0xd0, 0x00, 0x0b};

// elem_ref_null_test.wasm: compiled from elem_ref_null_test.wat.
// Defines an active funcref segment with entries (ref.null func) and
// (ref.func 0), and a passive externref segment with entry (ref.null extern).
static const std::array<uint8_t, 50> ElemRefNullWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
    0x01, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x04, 0x04,
    0x01, 0x70, 0x00, 0x02, 0x09, 0x12, 0x02, 0x04, 0x41, 0x00,
    0x0b, 0x02, 0xd0, 0x70, 0x0b, 0xd2, 0x00, 0x0b, 0x05, 0x6f,
    0x01, 0xd0, 0x6f, 0x0b, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b};

// nan_init_test.wasm: compiled from nan_init_test.wat.
// Defines f32 and f64 globals initialized by a NaN with a payload, a negative
// canonical NaN and a canonical NaN.
static const std::array<uint8_t, 71> NanInitWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x06, 0x3d, 0x06, 0x7d,
    0x00, 0x43, 0x00, 0x00, 0xa0, 0x7f, 0x0b, 0x7d, 0x00, 0x43, 0x00, 0x00,
    0xc0, 0xff, 0x0b, 0x7d, 0x00, 0x43, 0x00, 0x00, 0xc0, 0x7f, 0x0b, 0x7c,
    0x00, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf4, 0x7f, 0x0b, 0x7c,
    0x00, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf8, 0xff, 0x0b, 0x7c,
    0x00, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf8, 0x7f, 0x0b};

// provider.wasm: exports function "add" (i32, i32) -> i32.
static const std::array<uint8_t, 41> ProviderWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x07, 0x01,
    0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x07,
    0x07, 0x01, 0x03, 0x61, 0x64, 0x64, 0x00, 0x00, 0x0a, 0x09, 0x01,
    0x07, 0x00, 0x20, 0x00, 0x20, 0x01, 0x6a, 0x0b};

// consumer.wasm: imports "provider"."add" and re-exports it.
static const std::array<uint8_t, 44> ConsumerWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x07, 0x01,
    0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x02, 0x10, 0x01, 0x08, 0x70,
    0x72, 0x6f, 0x76, 0x69, 0x64, 0x65, 0x72, 0x03, 0x61, 0x64, 0x64,
    0x00, 0x00, 0x07, 0x07, 0x01, 0x03, 0x61, 0x64, 0x64, 0x00, 0x00};

// trap.wasm: exports "_start" which traps on an integer division by zero.
static const std::array<uint8_t, 53> TrapWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
    0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x05, 0x03, 0x01, 0x00,
    0x01, 0x07, 0x10, 0x02, 0x03, 0x6d, 0x65, 0x6d, 0x02, 0x00, 0x06,
    0x5f, 0x73, 0x74, 0x61, 0x72, 0x74, 0x00, 0x00, 0x0a, 0x0a, 0x01,
    0x08, 0x00, 0x41, 0x01, 0x41, 0x00, 0x6d, 0x1a, 0x0b};

// wide_add128.wasm: exports "wide" (i64, i64, i64, i64) -> (i64, i64).
// The body loads the four parameters and applies i64.add128.
static const std::array<uint8_t, 50> Add128Wasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0a,
    0x01, 0x60, 0x04, 0x7e, 0x7e, 0x7e, 0x7e, 0x02, 0x7e, 0x7e,
    0x03, 0x02, 0x01, 0x00, 0x07, 0x08, 0x01, 0x04, 0x77, 0x69,
    0x64, 0x65, 0x00, 0x00, 0x0a, 0x0e, 0x01, 0x0c, 0x00, 0x20,
    0x00, 0x20, 0x01, 0x20, 0x02, 0x20, 0x03, 0xfc, 0x13, 0x0b};

// exit.wasm: exports "exit" (i32) -> (), which calls proc_exit.
static const std::array<uint8_t, 77> ExitWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01,
    0x60, 0x01, 0x7f, 0x00, 0x02, 0x24, 0x01, 0x16, 0x77, 0x61, 0x73,
    0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f,
    0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31, 0x09, 0x70, 0x72,
    0x6f, 0x63, 0x5f, 0x65, 0x78, 0x69, 0x74, 0x00, 0x00, 0x03, 0x02,
    0x01, 0x00, 0x07, 0x08, 0x01, 0x04, 0x65, 0x78, 0x69, 0x74, 0x00,
    0x01, 0x0a, 0x08, 0x01, 0x06, 0x00, 0x20, 0x00, 0x10, 0x00, 0x0b};

// initialize_exit.wasm: exports "_initialize", which calls proc_exit(3), and
// "run", which does nothing.
static const std::array<uint8_t, 97> InitializeExitWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02,
    0x60, 0x01, 0x7f, 0x00, 0x60, 0x00, 0x00, 0x02, 0x24, 0x01, 0x16,
    0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68,
    0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31,
    0x09, 0x70, 0x72, 0x6f, 0x63, 0x5f, 0x65, 0x78, 0x69, 0x74, 0x00,
    0x00, 0x03, 0x03, 0x02, 0x01, 0x01, 0x07, 0x15, 0x02, 0x0b, 0x5f,
    0x69, 0x6e, 0x69, 0x74, 0x69, 0x61, 0x6c, 0x69, 0x7a, 0x65, 0x00,
    0x01, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x02, 0x0a, 0x0b, 0x02, 0x06,
    0x00, 0x41, 0x03, 0x10, 0x00, 0x0b, 0x02, 0x00, 0x0b};

// component.wasm: a component that instantiates a core module of its own.
static const std::array<uint8_t, 47> ComponentWasm{
    0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x1f, 0x00, 0x61,
    0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60, 0x00, 0x00,
    0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01, 0x66, 0x00, 0x00, 0x0a,
    0x04, 0x01, 0x02, 0x00, 0x0b, 0x02, 0x04, 0x01, 0x00, 0x00, 0x00};

std::string simplePath() {
  static std::string Path;
  if (Path.empty()) {
    Path = writeWasmToFile(SimpleWasm.data(), SimpleWasm.size(), "simple.wasm");
  }
  return Path;
}

std::string numericPath() {
  static std::string Path;
  if (Path.empty()) {
    Path =
        writeWasmToFile(NumericWasm.data(), NumericWasm.size(), "numeric.wasm");
  }
  return Path;
}

std::string invalidPath() {
  static std::string Path;
  if (Path.empty()) {
    Path =
        writeWasmToFile(InvalidWasm.data(), InvalidWasm.size(), "invalid.wasm");
  }
  return Path;
}

std::string parseTestPath() {
  static std::string Path;
  if (Path.empty()) {
    Path = writeWasmToFile(ParseTestWasm.data(), ParseTestWasm.size(),
                           "parse_test.wasm");
  }
  return Path;
}

std::string providerPath() {
  static std::string Path;
  if (Path.empty()) {
    Path = writeWasmToFile(ProviderWasm.data(), ProviderWasm.size(),
                           "provider.wasm");
  }
  return Path;
}

std::string consumerPath() {
  static std::string Path;
  if (Path.empty()) {
    Path = writeWasmToFile(ConsumerWasm.data(), ConsumerWasm.size(),
                           "consumer.wasm");
  }
  return Path;
}

std::string trapPath() {
  static std::string Path;
  if (Path.empty()) {
    // The coredump is written into the working directory, hence the tests
    // change it and the module must be addressed by an absolute path.
    Path = std::filesystem::absolute(
               writeWasmToFile(TrapWasm.data(), TrapWasm.size(), "trap.wasm"))
               .string();
  }
  return Path;
}

// Run in a dedicated directory and report the number of the generated
// coredumps, because the coredump is written into the working directory.
size_t countCoredumpsOf(std::initializer_list<const char *> Args,
                        const std::string &Name) {
  const auto TempDir = std::filesystem::temp_directory_path() /
                       WasmEdge::u8path("wasmedge-driver-coredump-" + Name);
  std::error_code Error;
  std::filesystem::remove_all(TempDir, Error);
  if (!std::filesystem::create_directories(TempDir, Error)) {
    return static_cast<size_t>(-1);
  }
  const auto Origin = std::filesystem::current_path();
  std::filesystem::current_path(TempDir);
  callRun(Args);
  std::filesystem::current_path(Origin, Error);

  size_t Count = 0;
  for (const auto &Entry : std::filesystem::directory_iterator(TempDir)) {
    if (Entry.path().filename().string().rfind("coredump.", 0) == 0) {
      Count++;
    }
  }
  std::filesystem::remove_all(TempDir, Error);
  return Count;
}

std::string sectionsTestPath() {
  static std::string Path;
  if (Path.empty()) {
    Path = writeWasmToFile(SectionsTestWasm.data(), SectionsTestWasm.size(),
                           "sections_test.wasm");
  }
  return Path;
}

std::string tagImportTestPath() {
  static std::string Path;
  if (Path.empty()) {
    Path = writeWasmToFile(TagImportTestWasm.data(), TagImportTestWasm.size(),
                           "tag_import_test.wasm");
  }
  return Path;
}

std::string tagSectionTestPath() {
  static std::string Path;
  if (Path.empty()) {
    Path = writeWasmToFile(TagSectionTestWasm.data(), TagSectionTestWasm.size(),
                           "tag_section_test.wasm");
  }
  return Path;
}

std::string add128Path() {
  static std::string Path;
  if (Path.empty()) {
    Path = writeWasmToFile(Add128Wasm.data(), Add128Wasm.size(),
                           "wide_add128.wasm");
  }
  return Path;
}

std::string exitPath() {
  static std::string Path;
  if (Path.empty()) {
    Path = writeWasmToFile(ExitWasm.data(), ExitWasm.size(), "exit.wasm");
  }
  return Path;
}

std::string initializeExitPath() {
  static std::string Path;
  if (Path.empty()) {
    Path = writeWasmToFile(InitializeExitWasm.data(), InitializeExitWasm.size(),
                           "initialize_exit.wasm");
  }
  return Path;
}

std::string componentPath() {
  static std::string Path;
  if (Path.empty()) {
    Path = writeWasmToFile(ComponentWasm.data(), ComponentWasm.size(),
                           "component.wasm");
  }
  return Path;
}

std::string nonExistPath() { return TestDataPath + "/nonexist.wasm"; }

// ---------------------------------------------------------------------------
// ParseSubcommand tests
// ---------------------------------------------------------------------------

TEST(ParseSubcommand, ErrorHandling) {
  EXPECT_NE(callParse({}), EXIT_SUCCESS);
  EXPECT_NE(callParse({""}), EXIT_SUCCESS);

  std::string NonExist = TestDataPath + "/nonexist.wasm";
  EXPECT_NE(callParse({NonExist.c_str()}), EXIT_SUCCESS);
  EXPECT_NE(callParse({TestDataPath.c_str()}), EXIT_SUCCESS);

  std::string InvalidPath =
      writeWasmToFile(TruncatedWasm.data(), TruncatedWasm.size(), "trunc.wasm");
  EXPECT_NE(callParse({InvalidPath.c_str()}), EXIT_SUCCESS);
  std::filesystem::remove(InvalidPath.c_str());

  std::string ElfPath =
      writeWasmToFile(NotWasmBytes.data(), NotWasmBytes.size(), "elf.wasm");
  EXPECT_NE(callParse({ElfPath.c_str()}), EXIT_SUCCESS);
  std::filesystem::remove(ElfPath.c_str());

  EXPECT_NE(callParse({"--no-such-flag", parseTestPath().c_str()}),
            EXIT_SUCCESS);
  EXPECT_NE(callParse({parseTestPath().c_str(), "extra-arg"}), EXIT_SUCCESS);
}

TEST(ParseSubcommand, ValidModules) {
  EXPECT_EQ(callParse({parseTestPath().c_str()}), EXIT_SUCCESS);

  std::string MinPath =
      writeWasmToFile(MinimalWasm.data(), MinimalWasm.size(), "minimal.wasm");
  EXPECT_EQ(callParse({MinPath.c_str()}), EXIT_SUCCESS);
  std::filesystem::remove(MinPath.c_str());

  std::string MemPath = writeWasmToFile(MemNoMaxWasm.data(),
                                        MemNoMaxWasm.size(), "memnomax.wasm");
  EXPECT_EQ(callParse({MemPath.c_str()}), EXIT_SUCCESS);
  std::filesystem::remove(MemPath.c_str());
}

TEST(ParseSubcommand, DisableProposalFlags) {
  std::string PathStr = parseTestPath();
  const char *Path = PathStr.c_str();

  EXPECT_EQ(callParse({"--disable-simd", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callParse({"--disable-bulk-memory", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callParse({"--disable-reference-types", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callParse({"--disable-multi-value", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callParse({"--disable-non-trap-float-to-int", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callParse({"--disable-sign-extension-operators", Path}),
            EXIT_SUCCESS);
  EXPECT_EQ(callParse({"--disable-tail-call", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callParse({"--disable-extended-const", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callParse({"--disable-multi-memory", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callParse({"--disable-relaxed-simd", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callParse({"--disable-memory64", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callParse({"--disable-gc", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callParse({"--disable-function-reference", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callParse({"--disable-exception-handling", Path}), EXIT_SUCCESS);

  std::string MinPath =
      writeWasmToFile(MinimalWasm.data(), MinimalWasm.size(), "min_mg.wasm");
  EXPECT_EQ(callParse({"--disable-import-export-mut-globals", MinPath.c_str()}),
            EXIT_SUCCESS);
  std::filesystem::remove(MinPath.c_str());

  EXPECT_NE(callParse({"--disable-import-export-mut-globals", Path}),
            EXIT_SUCCESS);
}

TEST(ParseSubcommand, EnableProposalFlags) {
  std::string PathStr = parseTestPath();
  const char *Path = PathStr.c_str();

  EXPECT_EQ(callParse({"--enable-all", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callParse({"--enable-threads", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callParse({"--enable-component", Path}), EXIT_SUCCESS);

  std::string WidePath = add128Path();
  EXPECT_NE(callParse({WidePath.c_str()}), EXIT_SUCCESS);
  EXPECT_EQ(callParse({"--enable-wide-arithmetic", WidePath.c_str()}),
            EXIT_SUCCESS);
}

TEST(ParseSubcommand, WasmStandardFlags) {
  std::string PathStr = parseTestPath();
  const char *Path = PathStr.c_str();

  EXPECT_EQ(callParse({"--wasm-1", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callParse({"--wasm-2", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callParse({"--wasm-3", Path}), EXIT_SUCCESS);
}

TEST(ParseSubcommand, CombinedFlags) {
  std::string PathStr = parseTestPath();
  const char *Path = PathStr.c_str();

  EXPECT_EQ(callParse({"--disable-simd", "--disable-bulk-memory",
                       "--disable-multi-value", Path}),
            EXIT_SUCCESS);
  EXPECT_EQ(callParse({"--disable-simd", "--enable-threads", Path}),
            EXIT_SUCCESS);
  EXPECT_EQ(callParse({"--wasm-2", "--disable-simd", Path}), EXIT_SUCCESS);
}

TEST(ParseSubcommand, ForbiddenPluginFlag) {
  std::string PathStr = parseTestPath();
  const char *Path = PathStr.c_str();

  EXPECT_EQ(callParse({"--forbidden-plugin", "someplugin", Path}),
            EXIT_SUCCESS);
  EXPECT_EQ(callParse({"--forbidden-plugin", "plugA", "--forbidden-plugin",
                       "plugB", Path}),
            EXIT_SUCCESS);
}

TEST(ParseSubcommand, ExtraSectionModules) {
  EXPECT_EQ(callParse({sectionsTestPath().c_str()}), EXIT_SUCCESS);
  EXPECT_EQ(callParse({tagImportTestPath().c_str()}), EXIT_SUCCESS);
  EXPECT_EQ(callParse({tagSectionTestPath().c_str()}), EXIT_SUCCESS);
}

TEST(ParseSubcommand, MalformedNameSection) {
  // (module) with a name section whose function name count is a 6-byte LEB128.
  std::array<uint8_t, 23> Overlong{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x0d, 0x04, 0x6e,
      0x61, 0x6d, 0x65, 0x01, 0x06, 0x80, 0x80, 0x80, 0x80, 0x80, 0x00};
  std::string OverlongPath =
      writeWasmToFile(Overlong.data(), Overlong.size(), "name_overlong.wasm");
  EXPECT_EQ(callParse({OverlongPath.c_str()}), EXIT_SUCCESS);
  std::filesystem::remove(OverlongPath);

  // (module) with a name section of 1000 function names whose first name
  // claims 50 bytes but has 2.
  std::array<uint8_t, 23> Truncated{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x0d, 0x04, 0x6e,
      0x61, 0x6d, 0x65, 0x01, 0x06, 0xe8, 0x07, 0x00, 0x32, 0x78, 0x79};
  std::string TruncatedPath = writeWasmToFile(
      Truncated.data(), Truncated.size(), "name_truncated.wasm");
  EXPECT_EQ(callParse({TruncatedPath.c_str()}), EXIT_SUCCESS);
  std::filesystem::remove(TruncatedPath);

  // (module (func $f)) with a name section whose global name subsection
  // claims 127 bytes after the function names.
  std::array<uint8_t, 39> Oversized{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
      0x01, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x04,
      0x01, 0x02, 0x00, 0x0b, 0x00, 0x0d, 0x04, 0x6e, 0x61, 0x6d,
      0x65, 0x01, 0x04, 0x01, 0x00, 0x01, 0x66, 0x07, 0x7f};
  std::string OversizedPath = writeWasmToFile(
      Oversized.data(), Oversized.size(), "name_oversized.wasm");
  EXPECT_EQ(callParse({OversizedPath.c_str()}), EXIT_SUCCESS);
#if !WASMEDGE_OS_WINDOWS
  auto R = callParseCaptureStdout({OversizedPath.c_str()});
  ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
  EXPECT_TRUE(containsAll(R.Stdout, {"func[0] size=2 <f>"}));
#endif
  std::filesystem::remove(OversizedPath);
}

#if !WASMEDGE_OS_WINDOWS
TEST(ParseSubcommand, OutputSectionHeaders) {
  auto R = callParseCaptureStdout({parseTestPath().c_str()});
  ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
  EXPECT_TRUE(containsAll(
      R.Stdout,
      {"file format wasm 0x1", "Section Details:", "Type[4]:", "Import[5]:",
       "Function[4]:", "Global[6]:", "Export[12]:", "Code[4]:", "Custom:"}));
}

TEST(ParseSubcommand, OutputNameAnnotations) {
  auto R = callParseCaptureStdout({parseTestPath().c_str()});
  ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
  EXPECT_TRUE(containsAll(
      R.Stdout, {"<imported_func>", "<nop_func>", "<add_func>", "<swap_func>",
                 "<call_import>", "<imported_g_mut>", "<imported_g_const>",
                 "<g_i32>", "<g_f64>", "<g_mut_local>", "- name: \"name\""}));
}

TEST(ParseSubcommand, OutputImportsAndExports) {
  auto R = callParseCaptureStdout({parseTestPath().c_str()});
  ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
  EXPECT_TRUE(containsAll(
      R.Stdout, {"<- env.log", "<- env.memory", "<- env.table", "<- env.g_mut",
                 "<- env.g_const", "-> \"nop_func\"", "-> \"add_func\"",
                 "-> \"swap_func\"", "-> \"call_import\"", "-> \"memory\"",
                 "-> \"table\"", "-> \"g_i32\""}));
}

TEST(ParseSubcommand, OutputGlobalInitExpressions) {
  auto R = callParseCaptureStdout({parseTestPath().c_str()});
  ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
  EXPECT_TRUE(containsAll(R.Stdout, {"init i32=42", "init i64=100", "init f32=",
                                     "init f64=", "init global.get 1"}));
}

TEST(ParseSubcommand, MinimalModuleEmptyCounts) {
  std::string Path = writeWasmToFile(MinimalWasm.data(), MinimalWasm.size(),
                                     "minimal_out.wasm");
  auto R = callParseCaptureStdout({Path.c_str()});
  std::filesystem::remove(Path.c_str());
  ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
  EXPECT_TRUE(
      containsAll(R.Stdout, {"file format wasm 0x1", "Section Details:"}));
  EXPECT_TRUE(containsNone(R.Stdout, {"Type[", "Import[", "Function[",
                                      "Global[", "Export[", "Code[", "Table[",
                                      "Memory[", "Start:", "Element[",
                                      "DataCount section", "Data[", "Tag["}));
}

TEST(ParseSubcommand, OutputV128InitExpression) {
  std::string Path = writeWasmToFile(V128InitWasm.data(), V128InitWasm.size(),
                                     "v128_init_out.wasm");
  auto R = callParseCaptureStdout({Path.c_str()});
  std::filesystem::remove(Path.c_str());
  ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
  EXPECT_TRUE(containsAll(R.Stdout,
                          {" - global[0] v128 mutable=0"
                           " - init v128=0x00000004000000030000000200000001"}));
}

TEST(ParseSubcommand, OutputTableMemoryStartElementData) {
  auto R = callParseCaptureStdout({sectionsTestPath().c_str()});
  ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
  EXPECT_TRUE(containsAll(
      R.Stdout, {"Table[1]:", " - table[0] type=ref_null func initial=2 max=3",
                 "Memory[1]:", " - memory[0] pages: initial=1 max=2",
                 "Start:", " - func[0]"}));
  EXPECT_TRUE(containsAll(
      R.Stdout, {"Element[2]:",
                 " - segment[0] flags=0 table=0 type=ref func count=1"
                 " - init i32=0",
                 "  - elem[0] = func[0]",
                 " - segment[1] flags=1 passive type=ref func count=1",
                 "DataCount section: 2"}));
  EXPECT_TRUE(containsAll(
      R.Stdout, {"Data[2]:", " - segment[0] memory=0 size=2 - init i32=0",
                 " - segment[1] passive size=2"}));
}

TEST(ParseSubcommand, OutputImportedTagType) {
  auto R = callParseCaptureStdout({tagImportTestPath().c_str()});
  ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
  EXPECT_TRUE(
      containsAll(R.Stdout, {"Import[1]:", " - tag[0] sig=0 <- env.tag"}));
}

TEST(ParseSubcommand, OutputTagSection) {
  auto R = callParseCaptureStdout({tagSectionTestPath().c_str()});
  ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
  EXPECT_TRUE(containsAll(R.Stdout, {"Tag[1]:", " - tag[0] sig=0"}));
  EXPECT_TRUE(containsNone(R.Stdout, {"Table[", "Memory[", "Start:", "Element[",
                                      "DataCount section", "Data["}));
}

TEST(ParseSubcommand, OutputRefNullInitExpression) {
  std::string Path = writeWasmToFile(
      RefNullInitWasm.data(), RefNullInitWasm.size(), "ref_null_init_out.wasm");
  auto R = callParseCaptureStdout({Path.c_str()});
  std::filesystem::remove(Path.c_str());
  ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
  EXPECT_TRUE(
      containsAll(R.Stdout, {" - global[0] ref_null func mutable=0"
                             " - init ref.null func",
                             " - global[1] ref_null extern mutable=0"
                             " - init ref.null extern",
                             " - global[2] ref_null type_index[0] mutable=0"
                             " - init ref.null type_index[0]"}));
}

TEST(ParseSubcommand, OutputElemRefNullEntries) {
  std::string Path = writeWasmToFile(
      ElemRefNullWasm.data(), ElemRefNullWasm.size(), "elem_ref_null_out.wasm");
  auto R = callParseCaptureStdout({Path.c_str()});
  std::filesystem::remove(Path.c_str());
  ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
  EXPECT_TRUE(containsAll(R.Stdout, {"  - elem[0] = ref.null func\n"
                                     "  - elem[1] = func[0]\n",
                                     "  - elem[0] = ref.null extern\n"}));
}

TEST(ParseSubcommand, OutputNanInitExpressions) {
  std::string Path = writeWasmToFile(NanInitWasm.data(), NanInitWasm.size(),
                                     "nan_init_out.wasm");
  auto R = callParseCaptureStdout({Path.c_str()});
  std::filesystem::remove(Path.c_str());
  ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
  EXPECT_TRUE(containsAll(
      R.Stdout, {" - global[0] f32 mutable=0 - init f32=nan:0x200000\n",
                 " - global[1] f32 mutable=0 - init f32=-nan\n",
                 " - global[2] f32 mutable=0 - init f32=nan\n",
                 " - global[3] f64 mutable=0 - init f64=nan:0x4000000000000\n",
                 " - global[4] f64 mutable=0 - init f64=-nan\n",
                 " - global[5] f64 mutable=0 - init f64=nan\n"}));
}
#endif

// ---------------------------------------------------------------------------
// ValidateSubcommand tests
// ---------------------------------------------------------------------------

TEST(ValidateSubcommand, ErrorHandling) {
  EXPECT_NE(callValidate({}), EXIT_SUCCESS);
  EXPECT_NE(callValidate({""}), EXIT_SUCCESS);
  EXPECT_NE(callValidate({nonExistPath().c_str()}), EXIT_SUCCESS);
  EXPECT_NE(callValidate({TestDataPath.c_str()}), EXIT_SUCCESS);

  std::string TruncPath =
      writeWasmToFile(TruncatedWasm.data(), TruncatedWasm.size(), "trunc.wasm");
  EXPECT_NE(callValidate({TruncPath.c_str()}), EXIT_SUCCESS);
  std::filesystem::remove(TruncPath.c_str());

  std::string ElfPath =
      writeWasmToFile(NotWasmBytes.data(), NotWasmBytes.size(), "elf.wasm");
  EXPECT_NE(callValidate({ElfPath.c_str()}), EXIT_SUCCESS);
  std::filesystem::remove(ElfPath.c_str());

  EXPECT_NE(callValidate({"--no-such-flag", simplePath().c_str()}),
            EXIT_SUCCESS);
  EXPECT_NE(callValidate({simplePath().c_str(), "extra-arg"}), EXIT_SUCCESS);
}

TEST(ValidateSubcommand, ValidAndInvalidModules) {
  EXPECT_EQ(callValidate({simplePath().c_str()}), EXIT_SUCCESS);
  EXPECT_EQ(callValidate({invalidPath().c_str()}), EXIT_FAILURE);

  std::string MinPath =
      writeWasmToFile(MinimalWasm.data(), MinimalWasm.size(), "minimal.wasm");
  EXPECT_EQ(callValidate({MinPath.c_str()}), EXIT_SUCCESS);
  std::filesystem::remove(MinPath.c_str());

  EXPECT_EQ(callValidate({parseTestPath().c_str()}), EXIT_SUCCESS);
}

TEST(ValidateSubcommand, Components) {
  // (component (core instance (instantiate 0)))
  const std::array<uint8_t, 14> InvalidComponentWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01,
      0x00, 0x02, 0x04, 0x01, 0x00, 0x00, 0x00};

  std::string PathStr = componentPath();
  const char *Path = PathStr.c_str();

  EXPECT_EQ(callValidate({"--enable-component", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callValidate({"--enable-all", Path}), EXIT_SUCCESS);
  EXPECT_NE(callValidate({Path}), EXIT_SUCCESS);

  std::string InvalidPath =
      writeWasmToFile(InvalidComponentWasm.data(), InvalidComponentWasm.size(),
                      "invalid_component.wasm");
  EXPECT_EQ(callValidate({"--enable-component", InvalidPath.c_str()}),
            EXIT_FAILURE);
  std::filesystem::remove(InvalidPath.c_str());
}

TEST(ValidateSubcommand, DisableProposalFlags) {
  std::string PathStr = simplePath();
  const char *Path = PathStr.c_str();

  EXPECT_EQ(callValidate({"--disable-simd", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callValidate({"--disable-bulk-memory", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callValidate({"--disable-reference-types", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callValidate({"--disable-multi-value", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callValidate({"--disable-non-trap-float-to-int", Path}),
            EXIT_SUCCESS);
  EXPECT_EQ(callValidate({"--disable-sign-extension-operators", Path}),
            EXIT_SUCCESS);
  EXPECT_EQ(callValidate({"--disable-tail-call", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callValidate({"--disable-extended-const", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callValidate({"--disable-multi-memory", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callValidate({"--disable-relaxed-simd", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callValidate({"--disable-memory64", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callValidate({"--disable-gc", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callValidate({"--disable-function-reference", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callValidate({"--disable-exception-handling", Path}), EXIT_SUCCESS);

  EXPECT_NE(callValidate({"--disable-import-export-mut-globals", Path}),
            EXIT_SUCCESS);
  EXPECT_NE(callValidate({"--disable-import-export-mut-globals",
                          parseTestPath().c_str()}),
            EXIT_SUCCESS);
}

TEST(ValidateSubcommand, ProposalDependencies) {
  // (module
  //   (memory 1)
  //   (func i32.const 0 i32.const 0 i32.const 0 memory.copy))
  const std::array<uint8_t, 39> BulkWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
      0x01, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x05, 0x03,
      0x01, 0x00, 0x01, 0x0a, 0x0e, 0x01, 0x0c, 0x00, 0x41, 0x00,
      0x41, 0x00, 0x41, 0x00, 0xfc, 0x0a, 0x00, 0x00, 0x0b};
  // (module (func (param externref)))
  const std::array<uint8_t, 25> RefTypesWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01,
      0x05, 0x01, 0x60, 0x01, 0x6f, 0x00, 0x03, 0x02, 0x01,
      0x00, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b};
  // (module (type (func)) (func (param (ref null 0))))
  const std::array<uint8_t, 29> FuncRefWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09,
      0x02, 0x60, 0x00, 0x00, 0x60, 0x01, 0x63, 0x00, 0x00, 0x03,
      0x02, 0x01, 0x01, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b};
  // (module (func (param anyref)))
  const std::array<uint8_t, 25> GCWasm{0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00,
                                       0x00, 0x01, 0x05, 0x01, 0x60, 0x01, 0x6e,
                                       0x00, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x04,
                                       0x01, 0x02, 0x00, 0x0b};
  // (module (func (param exnref)))
  const std::array<uint8_t, 25> ExceptionWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01,
      0x05, 0x01, 0x60, 0x01, 0x69, 0x00, 0x03, 0x02, 0x01,
      0x00, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b};
  // (module (func (param v128)))
  const std::array<uint8_t, 25> SIMDWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01,
      0x05, 0x01, 0x60, 0x01, 0x7b, 0x00, 0x03, 0x02, 0x01,
      0x00, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b};
  // (module (func unreachable i8x16.relaxed_swizzle drop))
  const std::array<uint8_t, 29> RelaxSIMDWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
      0x01, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x09,
      0x01, 0x07, 0x00, 0x00, 0xfd, 0x80, 0x02, 0x1a, 0x0b};

  const std::vector<std::string> Paths{
      writeWasmToFile(BulkWasm.data(), BulkWasm.size(), "dep_bulk.wasm"),
      writeWasmToFile(RefTypesWasm.data(), RefTypesWasm.size(), "dep_ref.wasm"),
      writeWasmToFile(FuncRefWasm.data(), FuncRefWasm.size(), "dep_func.wasm"),
      writeWasmToFile(GCWasm.data(), GCWasm.size(), "dep_gc.wasm"),
      writeWasmToFile(ExceptionWasm.data(), ExceptionWasm.size(),
                      "dep_exn.wasm"),
      writeWasmToFile(SIMDWasm.data(), SIMDWasm.size(), "dep_simd.wasm"),
      writeWasmToFile(RelaxSIMDWasm.data(), RelaxSIMDWasm.size(),
                      "dep_relax.wasm")};

  // Each flag rejects the modules, by index in Paths, of its proposal and of
  // the proposals depending on it.
  const std::vector<std::pair<const char *, std::vector<size_t>>> Cases{
      {"--disable-bulk-memory", {0, 1, 2, 3, 4}},
      {"--disable-reference-types", {1, 2, 3, 4}},
      {"--disable-function-reference", {2, 3}},
      {"--disable-gc", {3}},
      {"--disable-exception-handling", {4}},
      {"--disable-simd", {5, 6}},
      {"--disable-relaxed-simd", {6}}};

  for (const auto &Path : Paths) {
    EXPECT_EQ(callValidate({Path.c_str()}), EXIT_SUCCESS);
  }
  for (const auto &[Flag, Rejected] : Cases) {
    SCOPED_TRACE(Flag);
    for (size_t I = 0; I < Paths.size(); I++) {
      SCOPED_TRACE(Paths[I]);
      const bool IsRejected =
          std::find(Rejected.begin(), Rejected.end(), I) != Rejected.end();
      EXPECT_EQ(callValidate({Flag, Paths[I].c_str()}) != EXIT_SUCCESS,
                IsRejected);
      EXPECT_EQ(callValidate({"--enable-all", Flag, Paths[I].c_str()}) !=
                    EXIT_SUCCESS,
                IsRejected);
    }
  }
  for (const auto &Path : Paths) {
    std::filesystem::remove(Path);
  }
}

TEST(ValidateSubcommand, EnableProposalFlags) {
  std::string PathStr = simplePath();
  const char *Path = PathStr.c_str();

  EXPECT_EQ(callValidate({"--enable-all", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callValidate({"--enable-threads", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callValidate({"--enable-component", Path}), EXIT_SUCCESS);

  std::string WidePath = add128Path();
  EXPECT_NE(callValidate({WidePath.c_str()}), EXIT_SUCCESS);
  EXPECT_EQ(callValidate({"--enable-wide-arithmetic", WidePath.c_str()}),
            EXIT_SUCCESS);
  EXPECT_EQ(callValidate({"--enable-all", WidePath.c_str()}), EXIT_SUCCESS);
}

TEST(ValidateSubcommand, WasmStandardFlags) {
  std::string PathStr = simplePath();
  const char *Path = PathStr.c_str();

  EXPECT_EQ(callValidate({"--wasm-1", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callValidate({"--wasm-2", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callValidate({"--wasm-3", Path}), EXIT_SUCCESS);
}

TEST(ValidateSubcommand, CombinedFlags) {
  std::string PathStr = simplePath();
  const char *Path = PathStr.c_str();

  EXPECT_EQ(callValidate({"--disable-simd", "--disable-bulk-memory", Path}),
            EXIT_SUCCESS);
  EXPECT_EQ(callValidate({"--disable-simd", "--enable-threads", Path}),
            EXIT_SUCCESS);
  EXPECT_EQ(callValidate({"--wasm-2", "--disable-simd", Path}), EXIT_SUCCESS);
}

TEST(ValidateSubcommand, ForbiddenPluginFlag) {
  EXPECT_EQ(
      callValidate({"--forbidden-plugin", "someplugin", simplePath().c_str()}),
      EXIT_SUCCESS);
}

// ---------------------------------------------------------------------------
// CompileSubcommand tests
// ---------------------------------------------------------------------------

TEST(CompileSubcommand, ErrorHandling) {
  std::string Output = TestDataPath + "/err_out.wasm";

  EXPECT_NE(callCompile({}), EXIT_SUCCESS);
  EXPECT_NE(callCompile({simplePath().c_str()}), EXIT_SUCCESS);
  EXPECT_NE(callCompile({"", Output.c_str()}), EXIT_SUCCESS);
  EXPECT_NE(callCompile({simplePath().c_str(), ""}), EXIT_SUCCESS);
  EXPECT_NE(callCompile({nonExistPath().c_str(), Output.c_str()}),
            EXIT_SUCCESS);

  std::string TruncPath =
      writeWasmToFile(TruncatedWasm.data(), TruncatedWasm.size(), "trunc.wasm");
  EXPECT_NE(callCompile({TruncPath.c_str(), Output.c_str()}), EXIT_SUCCESS);
  std::filesystem::remove(TruncPath.c_str());

  std::string ElfPath =
      writeWasmToFile(NotWasmBytes.data(), NotWasmBytes.size(), "elf.wasm");
  EXPECT_NE(callCompile({ElfPath.c_str(), Output.c_str()}), EXIT_SUCCESS);
  std::filesystem::remove(ElfPath.c_str());

  EXPECT_NE(
      callCompile({"--no-such-flag", simplePath().c_str(), Output.c_str()}),
      EXIT_SUCCESS);

  std::filesystem::remove(Output.c_str());
}

#ifdef WASMEDGE_USE_LLVM
TEST(CompileSubcommand, ValidAndInvalidModules) {
  std::string Output = TestDataPath + "/simple_aot.wasm";
  EXPECT_EQ(callCompile({simplePath().c_str(), Output.c_str()}), EXIT_SUCCESS);
  std::filesystem::remove(Output.c_str());

  std::string BadOutput = TestDataPath + "/invalid_aot.wasm";
  EXPECT_NE(callCompile({invalidPath().c_str(), BadOutput.c_str()}),
            EXIT_SUCCESS);
  std::filesystem::remove(BadOutput.c_str());
}

TEST(CompileSubcommand, ProposalFlags) {
  std::string Output = TestDataPath + "/proposal_out.wasm";
  std::string PathStr = simplePath();
  const char *Path = PathStr.c_str();

  EXPECT_EQ(callCompile({"--disable-simd", Path, Output.c_str()}),
            EXIT_SUCCESS);
  std::filesystem::remove(Output.c_str());

  EXPECT_EQ(callCompile({"--enable-all", Path, Output.c_str()}), EXIT_SUCCESS);
  std::filesystem::remove(Output.c_str());

  EXPECT_EQ(callCompile({"--wasm-2", Path, Output.c_str()}), EXIT_SUCCESS);
  std::filesystem::remove(Output.c_str());

  EXPECT_EQ(
      callCompile({"--disable-simd", "--enable-threads", Path, Output.c_str()}),
      EXIT_SUCCESS);
  std::filesystem::remove(Output.c_str());

  std::string WidePath = add128Path();
  EXPECT_NE(callCompile({WidePath.c_str(), Output.c_str()}), EXIT_SUCCESS);
  std::filesystem::remove(Output.c_str());
  EXPECT_EQ(callCompile(
                {"--enable-wide-arithmetic", WidePath.c_str(), Output.c_str()}),
            EXIT_SUCCESS);
  std::filesystem::remove(Output.c_str());
}

TEST(CompileSubcommand, CompilerSpecificFlags) {
  std::string Output = TestDataPath + "/compiler_out.wasm";
  std::string PathStr = simplePath();
  const char *Path = PathStr.c_str();

  EXPECT_EQ(callCompile({"--generic-binary", Path, Output.c_str()}),
            EXIT_SUCCESS);
  std::filesystem::remove(Output.c_str());

  EXPECT_EQ(callCompile({"--interruptible", Path, Output.c_str()}),
            EXIT_SUCCESS);
  std::filesystem::remove(Output.c_str());

  EXPECT_EQ(callCompile({"--dump", Path, Output.c_str()}), EXIT_SUCCESS);
  std::filesystem::remove(Output.c_str());

  EXPECT_EQ(callCompile({"--enable-instruction-count", Path, Output.c_str()}),
            EXIT_SUCCESS);
  std::filesystem::remove(Output.c_str());

  EXPECT_EQ(callCompile({"--enable-gas-measuring", Path, Output.c_str()}),
            EXIT_SUCCESS);
  std::filesystem::remove(Output.c_str());

  EXPECT_EQ(callCompile({"--enable-time-measuring", Path, Output.c_str()}),
            EXIT_SUCCESS);
  std::filesystem::remove(Output.c_str());

  EXPECT_EQ(callCompile({"--enable-all-statistics", Path, Output.c_str()}),
            EXIT_SUCCESS);
  std::filesystem::remove(Output.c_str());

  EXPECT_EQ(callCompile({"--optimize", "0", Path, Output.c_str()}),
            EXIT_SUCCESS);
  std::filesystem::remove(Output.c_str());

  EXPECT_EQ(callCompile({"--optimize", "1", Path, Output.c_str()}),
            EXIT_SUCCESS);
  std::filesystem::remove(Output.c_str());

  EXPECT_EQ(callCompile({"--optimize", "2", Path, Output.c_str()}),
            EXIT_SUCCESS);
  std::filesystem::remove(Output.c_str());

  EXPECT_EQ(callCompile({"--optimize", "3", Path, Output.c_str()}),
            EXIT_SUCCESS);
  std::filesystem::remove(Output.c_str());

  EXPECT_EQ(callCompile({"--optimize", "s", Path, Output.c_str()}),
            EXIT_SUCCESS);
  std::filesystem::remove(Output.c_str());

  EXPECT_EQ(callCompile({"--optimize", "z", Path, Output.c_str()}),
            EXIT_SUCCESS);
  std::filesystem::remove(Output.c_str());

#if defined(WASMEDGE_LLVM_VERSION_MAJOR) && WASMEDGE_LLVM_VERSION_MAJOR >= 23
  auto ReadOptimizedIR = []() {
    std::ifstream Ifs("wasm-opt.ll");
    return std::string(std::istreambuf_iterator<char>(Ifs),
                       std::istreambuf_iterator<char>());
  };
  auto RemoveDumpedIR = []() {
    std::filesystem::remove("wasm.ll");
    std::filesystem::remove("wasm-opt.ll");
  };

  RemoveDumpedIR();
  EXPECT_EQ(callCompile({"--optimize", "s", "--dump", Path, Output.c_str()}),
            EXIT_SUCCESS);
  std::filesystem::remove(Output.c_str());
  const std::string IROptSize = ReadOptimizedIR();
  EXPECT_NE(IROptSize.find("optsize"), std::string::npos);
  EXPECT_EQ(IROptSize.find("minsize"), std::string::npos);
  RemoveDumpedIR();

  EXPECT_EQ(callCompile({"--optimize", "z", "--dump", Path, Output.c_str()}),
            EXIT_SUCCESS);
  std::filesystem::remove(Output.c_str());
  const std::string IRMinSize = ReadOptimizedIR();
  EXPECT_NE(IRMinSize.find("optsize"), std::string::npos);
  EXPECT_NE(IRMinSize.find("minsize"), std::string::npos);
  RemoveDumpedIR();
#endif

  EXPECT_EQ(callCompile({"--optimize", "invalid", Path, Output.c_str()}),
            EXIT_SUCCESS);
  std::filesystem::remove(Output.c_str());
}

TEST(CompileSubcommand, OutputFormat) {
  std::string PathStr = simplePath();
  const char *Path = PathStr.c_str();

  std::string WasmOutput = TestDataPath + "/fmt_out.wasm";
  EXPECT_EQ(callCompile({Path, WasmOutput.c_str()}), EXIT_SUCCESS);
  std::filesystem::remove(WasmOutput.c_str());

  std::string NativeOutput = TestDataPath + "/fmt_out" WASMEDGE_LIB_EXTENSION;
  EXPECT_EQ(callCompile({Path, NativeOutput.c_str()}), EXIT_SUCCESS);
  std::filesystem::remove(NativeOutput.c_str());
}
#endif // WASMEDGE_USE_LLVM

TEST(RunSubcommand, RunModeFlagParses) {
  WasmEdge::Driver::DriverToolOptions Opt;
  WasmEdge::PO::ArgumentParser Parser;
  Opt.addOptions(Parser);

  const char *Argv[] = {"wasmedge", "--enable-jit", "--run-mode=jit",
                        "dummy.wasm"};
  EXPECT_TRUE(Parser.parse(stdout, 4, Argv));
  EXPECT_TRUE(Opt.ConfEnableJIT.value());
  EXPECT_EQ(Opt.ConfRunMode.value(), "jit");
}

TEST(RunSubcommand, ParseRunModeArg) {
  EXPECT_EQ(WasmEdge::Driver::parseRunModeArg("interpreter"),
            WasmEdge::RunMode::Interpreter);
  EXPECT_EQ(WasmEdge::Driver::parseRunModeArg("jit"), WasmEdge::RunMode::JIT);
  EXPECT_EQ(WasmEdge::Driver::parseRunModeArg("aot"), WasmEdge::RunMode::AOT);
  EXPECT_EQ(WasmEdge::Driver::parseRunModeArg("lazyjit"),
            WasmEdge::RunMode::LazyJIT);
  EXPECT_EQ(WasmEdge::Driver::parseRunModeArg("JIT"), WasmEdge::RunMode::JIT);
  EXPECT_FALSE(WasmEdge::Driver::parseRunModeArg("jti").has_value());
  EXPECT_FALSE(WasmEdge::Driver::parseRunModeArg("").has_value());
}

// ---------------------------------------------------------------------------
// InstantiateSubcommand tests
// ---------------------------------------------------------------------------

TEST(InstantiateSubcommand, ErrorHandling) {
  EXPECT_NE(callInstantiate({}), EXIT_SUCCESS);
  EXPECT_NE(callInstantiate({""}), EXIT_SUCCESS);
  EXPECT_NE(callInstantiate({nonExistPath().c_str()}), EXIT_SUCCESS);
  EXPECT_NE(callInstantiate({TestDataPath.c_str()}), EXIT_SUCCESS);

  std::string TruncPath =
      writeWasmToFile(TruncatedWasm.data(), TruncatedWasm.size(), "trunc.wasm");
  EXPECT_NE(callInstantiate({TruncPath.c_str()}), EXIT_SUCCESS);
  std::filesystem::remove(TruncPath.c_str());

  std::string ElfPath =
      writeWasmToFile(NotWasmBytes.data(), NotWasmBytes.size(), "elf.wasm");
  EXPECT_NE(callInstantiate({ElfPath.c_str()}), EXIT_SUCCESS);
  std::filesystem::remove(ElfPath.c_str());

  EXPECT_NE(callInstantiate({"--no-such-flag", simplePath().c_str()}),
            EXIT_SUCCESS);
  EXPECT_NE(callInstantiate({simplePath().c_str(), "extra-arg"}), EXIT_SUCCESS);
}

TEST(InstantiateSubcommand, ValidAndInvalidModules) {
  EXPECT_EQ(callInstantiate({simplePath().c_str()}), EXIT_SUCCESS);
  EXPECT_EQ(callInstantiate({invalidPath().c_str()}), EXIT_FAILURE);

  std::string MinPath =
      writeWasmToFile(MinimalWasm.data(), MinimalWasm.size(), "minimal.wasm");
  EXPECT_EQ(callInstantiate({MinPath.c_str()}), EXIT_SUCCESS);
  std::filesystem::remove(MinPath.c_str());

  EXPECT_NE(callInstantiate({parseTestPath().c_str()}), EXIT_SUCCESS);
}

TEST(InstantiateSubcommand, ProposalFlags) {
  std::string PathStr = simplePath();
  const char *Path = PathStr.c_str();

  EXPECT_EQ(callInstantiate({"--disable-simd", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callInstantiate({"--enable-all", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callInstantiate({"--wasm-2", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callInstantiate({"--disable-simd", "--enable-threads", Path}),
            EXIT_SUCCESS);
}

TEST(InstantiateSubcommand, LinkerFlags) {
  std::string PathStr = simplePath();
  const char *Path = PathStr.c_str();

  EXPECT_EQ(callInstantiate({"--dir", ".:.", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callInstantiate({"--env", "HOME=/tmp", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callInstantiate({"--memory-page-limit", "256", Path}),
            EXIT_SUCCESS);
  EXPECT_EQ(callInstantiate({"--memory-page-limit", "-1", Path}), EXIT_FAILURE);
  EXPECT_EQ(callInstantiate({"--table-size-limit", "256", Path}), EXIT_SUCCESS);
  EXPECT_EQ(callInstantiate({"--table-size-limit", "-1", Path}), EXIT_FAILURE);
  EXPECT_EQ(callInstantiate({"--dir", ".:.", "--env", "HOME=/tmp",
                             "--memory-page-limit", "256", Path}),
            EXIT_SUCCESS);
}

TEST(InstantiateSubcommand, LinkedModules) {
  std::string ProvPath = providerPath();
  std::string ConsPath = consumerPath();
  std::string ModArg = "provider:" + ProvPath;

  EXPECT_EQ(callInstantiate({"--module", ModArg.c_str(), ConsPath.c_str()}),
            EXIT_SUCCESS);
  EXPECT_EQ(callInstantiate({"--module", "badformat", ConsPath.c_str()}),
            EXIT_FAILURE);
  EXPECT_EQ(callInstantiate({"--module", "provider:", ConsPath.c_str()}),
            EXIT_FAILURE);
  std::string NoName = ":" + ProvPath;
  EXPECT_EQ(callInstantiate({"--module", NoName.c_str(), ConsPath.c_str()}),
            EXIT_FAILURE);
  EXPECT_EQ(
      callInstantiate({"--module", "provider:nonexist.wasm", ConsPath.c_str()}),
      EXIT_FAILURE);
  EXPECT_NE(callInstantiate({ConsPath.c_str()}), EXIT_SUCCESS);
}

TEST(InstantiateSubcommand, Components) {
  // (component
  //   (core module (func (export "f")))
  //   (core instance (instantiate 0))
  //   (func (export "f") (canon lift (core func 0 "f"))))
  const std::array<uint8_t, 80> ProviderComponentWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x1f, 0x00, 0x61,
      0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60, 0x00, 0x00,
      0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01, 0x66, 0x00, 0x00, 0x0a,
      0x04, 0x01, 0x02, 0x00, 0x0b, 0x02, 0x04, 0x01, 0x00, 0x00, 0x00, 0x07,
      0x05, 0x01, 0x40, 0x00, 0x01, 0x00, 0x06, 0x07, 0x01, 0x00, 0x00, 0x01,
      0x00, 0x01, 0x66, 0x08, 0x06, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0b,
      0x07, 0x01, 0x00, 0x01, 0x66, 0x01, 0x00, 0x00};
  // (component (import "provider" (instance (export "f" (func)))))
  const std::array<uint8_t, 39> ConsumerComponentWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x0e,
      0x01, 0x42, 0x02, 0x01, 0x40, 0x00, 0x01, 0x00, 0x04, 0x00,
      0x01, 0x66, 0x01, 0x00, 0x0a, 0x0d, 0x01, 0x00, 0x08, 0x70,
      0x72, 0x6f, 0x76, 0x69, 0x64, 0x65, 0x72, 0x05, 0x00};

  std::string PathStr = componentPath();
  const char *Path = PathStr.c_str();

  EXPECT_EQ(callInstantiate({"--enable-component", Path}), EXIT_SUCCESS);
  EXPECT_NE(callInstantiate({Path}), EXIT_SUCCESS);

  std::string ProvPath =
      writeWasmToFile(ProviderComponentWasm.data(),
                      ProviderComponentWasm.size(), "provider_component.wasm");
  std::string ConsPath =
      writeWasmToFile(ConsumerComponentWasm.data(),
                      ConsumerComponentWasm.size(), "consumer_component.wasm");
  std::string ModArg = "provider:" + ProvPath;
  EXPECT_EQ(callInstantiate({"--enable-component", "--module", ModArg.c_str(),
                             ConsPath.c_str()}),
            EXIT_SUCCESS);
  EXPECT_EQ(callInstantiate({"--enable-component", ConsPath.c_str()}),
            EXIT_FAILURE);
  EXPECT_EQ(callInstantiate({"--enable-component", "--module", "badformat",
                             ConsPath.c_str()}),
            EXIT_FAILURE);
  EXPECT_EQ(callInstantiate({"--enable-component", "--module",
                             "provider:", ConsPath.c_str()}),
            EXIT_FAILURE);
  std::filesystem::remove(ProvPath.c_str());
  std::filesystem::remove(ConsPath.c_str());
}

TEST(InstantiateSubcommand, ForbiddenPluginFlag) {
  EXPECT_EQ(callInstantiate(
                {"--forbidden-plugin", "someplugin", simplePath().c_str()}),
            EXIT_SUCCESS);
}

// ---------------------------------------------------------------------------
// RunSubcommand tests
// ---------------------------------------------------------------------------

TEST(RunSubcommand, ErrorHandling) {
  EXPECT_NE(callRun({}), EXIT_SUCCESS);
  EXPECT_NE(callRun({""}), EXIT_SUCCESS);
  EXPECT_NE(callRun({nonExistPath().c_str()}), EXIT_SUCCESS);

  std::string TruncPath =
      writeWasmToFile(TruncatedWasm.data(), TruncatedWasm.size(), "trunc.wasm");
  EXPECT_NE(callRun({TruncPath.c_str()}), EXIT_SUCCESS);
  std::filesystem::remove(TruncPath.c_str());

  std::string ElfPath =
      writeWasmToFile(NotWasmBytes.data(), NotWasmBytes.size(), "elf.wasm");
  EXPECT_NE(callRun({ElfPath.c_str()}), EXIT_SUCCESS);
  std::filesystem::remove(ElfPath.c_str());

  EXPECT_NE(callRun({"--no-such-flag", simplePath().c_str()}), EXIT_SUCCESS);
}

TEST(RunSubcommand, ReactorMode) {
  EXPECT_EQ(callRun({"--reactor", simplePath().c_str(), "add", "3", "5"}),
            EXIT_SUCCESS);
  EXPECT_EQ(callRun({"--reactor", simplePath().c_str(), "sub", "10", "4"}),
            EXIT_SUCCESS);
  EXPECT_NE(callRun({"--reactor", simplePath().c_str(), "no_such_func"}),
            EXIT_SUCCESS);
  EXPECT_NE(callRun({"--reactor", simplePath().c_str()}), EXIT_SUCCESS);

  // The status passed to proc_exit becomes the exit code.
  EXPECT_EQ(callRun({"--reactor", exitPath().c_str(), "exit", "0"}),
            EXIT_SUCCESS);
  EXPECT_EQ(callRun({"--reactor", exitPath().c_str(), "exit", "7"}), 7);
  EXPECT_EQ(callRun({"--reactor", initializeExitPath().c_str(), "run"}), 3);
  EXPECT_EQ(callRun({"--reactor", initializeExitPath().c_str(), "_initialize"}),
            3);

  // A trap still aborts.
  EXPECT_EQ(callRun({"--reactor", trapPath().c_str(), "_start"}),
            128 + SIGABRT);
}

TEST(RunSubcommand, ProposalFlags) {
  std::string PathStr = simplePath();
  const char *Path = PathStr.c_str();

  EXPECT_EQ(callRun({"--reactor", "--disable-simd", Path, "add", "1", "2"}),
            EXIT_SUCCESS);
  EXPECT_EQ(callRun({"--reactor", "--enable-all", Path, "add", "1", "2"}),
            EXIT_SUCCESS);
  EXPECT_EQ(callRun({"--reactor", "--wasm-2", Path, "add", "1", "2"}),
            EXIT_SUCCESS);
}

TEST(RunSubcommand, RunSpecificFlags) {
  std::string PathStr = simplePath();
  const char *Path = PathStr.c_str();

  EXPECT_EQ(callRun({"--reactor", "--enable-instruction-count", Path, "add",
                     "1", "2"}),
            EXIT_SUCCESS);
  EXPECT_EQ(
      callRun({"--reactor", "--enable-gas-measuring", Path, "add", "1", "2"}),
      EXIT_SUCCESS);
  EXPECT_EQ(
      callRun({"--reactor", "--enable-time-measuring", Path, "add", "1", "2"}),
      EXIT_SUCCESS);
  EXPECT_EQ(
      callRun({"--reactor", "--enable-all-statistics", Path, "add", "1", "2"}),
      EXIT_SUCCESS);
  EXPECT_EQ(
      callRun({"--reactor", "--force-interpreter", Path, "add", "1", "2"}),
      EXIT_SUCCESS);
  EXPECT_EQ(callRun({"--reactor", "--enable-jit", Path, "add", "1", "2"}),
            EXIT_SUCCESS);
  EXPECT_EQ(callRun({"--reactor", "--enable-coredump", Path, "add", "1", "2"}),
            EXIT_SUCCESS);
  EXPECT_EQ(
      callRun({"--reactor", "--coredump-for-wasmgdb", Path, "add", "1", "2"}),
      EXIT_SUCCESS);
  EXPECT_EQ(callRun({"--reactor", "--allow-af-unix", Path, "add", "1", "2"}),
            EXIT_SUCCESS);
  EXPECT_EQ(
      callRun({"--reactor", "--time-limit", "5000", Path, "add", "1", "2"}),
      EXIT_SUCCESS);
  EXPECT_EQ(
      callRun({"--reactor", "--gas-limit", "100000", Path, "add", "1", "2"}),
      EXIT_SUCCESS);
  EXPECT_EQ(callRun({"--reactor", "--dir", ".:.", Path, "add", "1", "2"}),
            EXIT_SUCCESS);
  EXPECT_EQ(callRun({"--reactor", "--env", "HOME=/tmp", Path, "add", "1", "2"}),
            EXIT_SUCCESS);
  EXPECT_EQ(callRun({"--reactor", "--memory-page-limit", "256", Path, "add",
                     "1", "2"}),
            EXIT_SUCCESS);
  EXPECT_EQ(callRun({"--reactor", "--memory-page-limit", "-1", Path, "add", "1",
                     "2"}),
            EXIT_FAILURE);
  EXPECT_EQ(callRun({"--reactor", "--table-size-limit", "256", Path, "add", "1",
                     "2"}),
            EXIT_SUCCESS);
  EXPECT_EQ(
      callRun({"--reactor", "--table-size-limit", "-1", Path, "add", "1", "2"}),
      EXIT_FAILURE);
  EXPECT_EQ(callRun({"--reactor", "--stack-size-limit", "1048576", Path, "add",
                     "1", "2"}),
            EXIT_SUCCESS);
}

TEST(RunSubcommand, LimitFlagRanges) {
  std::string PathStr = simplePath();
  const char *Path = PathStr.c_str();

  EXPECT_EQ(callRun({"--reactor", "--gas-limit", "3000000000", Path, "add", "1",
                     "2"}),
            EXIT_SUCCESS);
  EXPECT_EQ(callRun({"--reactor", "--time-limit", "18446744073709551615", Path,
                     "add", "1", "2"}),
            EXIT_SUCCESS);
  EXPECT_NE(callRun({"--reactor", "--gas-limit=-1", Path, "add", "1", "2"}),
            EXIT_SUCCESS);
  EXPECT_NE(callRun({"--reactor", "--time-limit=-1", Path, "add", "1", "2"}),
            EXIT_SUCCESS);
  EXPECT_NE(
      callRun({"--reactor", "--memory-page-limit=-1", Path, "add", "1", "2"}),
      EXIT_SUCCESS);
  EXPECT_NE(
      callRun({"--reactor", "--table-size-limit=-1", Path, "add", "1", "2"}),
      EXIT_SUCCESS);
  EXPECT_NE(
      callRun({"--reactor", "--stack-size-limit=-1", Path, "add", "1", "2"}),
      EXIT_SUCCESS);
}

TEST(RunSubcommand, ArgumentRanges) {
  std::string PathStr = simplePath();
  const char *Path = PathStr.c_str();

  EXPECT_EQ(callRun({"--reactor", Path, "add", "-2147483648", "4294967295"}),
            EXIT_SUCCESS);
  EXPECT_NE(callRun({"--reactor", Path, "add", "4294967296", "1"}),
            EXIT_SUCCESS);
  EXPECT_NE(callRun({"--reactor", Path, "add", "-2147483649", "1"}),
            EXIT_SUCCESS);
  EXPECT_NE(callRun({"--reactor", Path, "add", "1.5", "1"}), EXIT_SUCCESS);
  EXPECT_NE(callRun({"--reactor", Path, "add", "1x", "1"}), EXIT_SUCCESS);

  std::string NumPathStr = numericPath();
  const char *NumPath = NumPathStr.c_str();
  EXPECT_EQ(callRun({"--reactor", NumPath, "add64", "-9223372036854775808",
                     "18446744073709551615"}),
            EXIT_SUCCESS);
  EXPECT_NE(
      callRun({"--reactor", NumPath, "add64", "18446744073709551616", "1"}),
      EXIT_SUCCESS);
  EXPECT_NE(
      callRun({"--reactor", NumPath, "add64", "-9223372036854775809", "1"}),
      EXIT_SUCCESS);
  EXPECT_EQ(callRun({"--reactor", NumPath, "addf", "1.5", "-2.5e3"}),
            EXIT_SUCCESS);
  EXPECT_NE(callRun({"--reactor", NumPath, "addf", "1.5x", "1"}), EXIT_SUCCESS);
  EXPECT_NE(callRun({"--reactor", NumPath, "addf", "1e39", "1"}), EXIT_SUCCESS);
  EXPECT_NE(callRun({"--reactor", NumPath, "addf", "-1e39", "1"}),
            EXIT_SUCCESS);
  EXPECT_NE(callRun({"--reactor", NumPath, "addf", "1", "1e309"}),
            EXIT_SUCCESS);
  EXPECT_NE(callRun({"--reactor", NumPath, "addf", "", "1"}), EXIT_SUCCESS);
  EXPECT_EQ(callRun({"--reactor", NumPath, "addf", "1e-40", "4.9e-324"}),
            EXIT_SUCCESS);
  EXPECT_EQ(callRun({"--reactor", NumPath, "addf", "1.4e-45", "-1e-310"}),
            EXIT_SUCCESS);
  EXPECT_EQ(callRun({"--reactor", NumPath, "addf", "1e-50", "1e-400"}),
            EXIT_SUCCESS);
}

TEST(RunSubcommand, LinkedModules) {
  std::string ProvPath = providerPath();
  std::string ConsPath = consumerPath();
  std::string ModArg = "provider:" + ProvPath;

  EXPECT_EQ(callRun({"--reactor", "--module", ModArg.c_str(), ConsPath.c_str(),
                     "add", "3", "5"}),
            EXIT_SUCCESS);
  EXPECT_EQ(callRun({"--reactor", "--module", "badformat", ConsPath.c_str(),
                     "add", "1", "2"}),
            EXIT_FAILURE);
  EXPECT_EQ(callRun({"--reactor", "--module", "provider:nonexist.wasm",
                     ConsPath.c_str(), "add", "1", "2"}),
            EXIT_FAILURE);
}

TEST(RunSubcommand, CoredumpRequiresInterpreter) {
  std::string PathStr = trapPath();
  const char *Path = PathStr.c_str();

  // The interpreter is the default run mode, hence the coredump is generated.
  EXPECT_EQ(countCoredumpsOf({"--enable-coredump", Path}, "default"), 1U);
  EXPECT_EQ(countCoredumpsOf({"--coredump-for-wasmgdb", Path}, "wasmgdb"), 1U);
  EXPECT_EQ(
      countCoredumpsOf({"--run-mode=interpreter", "--enable-coredump", Path},
                       "interpreter"),
      1U);

  // An explicitly requested run mode takes precedence over the coredump, so
  // no coredump is generated and the run mode is kept.
  EXPECT_EQ(
      countCoredumpsOf({"--run-mode=jit", "--enable-coredump", Path}, "jit"),
      0U);
  EXPECT_EQ(
      countCoredumpsOf({"--run-mode=aot", "--enable-coredump", Path}, "aot"),
      0U);
  EXPECT_EQ(
      countCoredumpsOf({"--run-mode=lazyjit", "--coredump-for-wasmgdb", Path},
                       "lazyjit"),
      0U);

  // The decision follows the requested run mode, not the effective one, hence
  // it is deterministic on the builds without LLVM as well.
  EXPECT_EQ(countCoredumpsOf({"--enable-jit", "--enable-coredump", Path},
                             "deprecated-jit"),
            0U);
  EXPECT_EQ(countCoredumpsOf({"--force-interpreter", "--enable-coredump", Path},
                             "deprecated-interpreter"),
            1U);
}

TEST(RunSubcommand, GlobalFlags) {
  std::string PathStr = simplePath();
  const char *Path = PathStr.c_str();

  EXPECT_EQ(
      callRun({"--reactor", "--log-level", "error", Path, "add", "1", "2"}),
      EXIT_SUCCESS);
  EXPECT_EQ(callRun({"--reactor", "--forbidden-plugin", "someplugin", Path,
                     "add", "1", "2"}),
            EXIT_SUCCESS);
  EXPECT_EQ(callRun({"--reactor", "--forbidden-plugin", "pA",
                     "--forbidden-plugin", "pB", Path, "add", "1", "2"}),
            EXIT_SUCCESS);
}

TEST(NoSubcommand, FallbackToRun) {
  EXPECT_EQ(
      callUniToolAll({"--reactor", simplePath().c_str(), "add", "3", "5"}),
      EXIT_SUCCESS);
  EXPECT_NE(callUniToolAll({nonExistPath().c_str()}), EXIT_SUCCESS);
  EXPECT_EQ(callUniToolAll({"--reactor", "--force-interpreter",
                            simplePath().c_str(), "add", "1", "2"}),
            EXIT_SUCCESS);
}

TEST(NoSubcommand, GlobalFlagsBeforeSubcommand) {
  std::string PathStr = simplePath();
  const char *Path = PathStr.c_str();
  std::string OutPath = TestDataPath + "/log_level.wasm";

  EXPECT_EQ(callUniToolAll({"--log-level", "error", "parse", Path}),
            EXIT_SUCCESS);
  EXPECT_EQ(spdlog::get_level(), spdlog::level::err);
  EXPECT_EQ(callUniToolAll({"--log-level", "debug", "validate", Path}),
            EXIT_SUCCESS);
  EXPECT_EQ(spdlog::get_level(), spdlog::level::debug);
  EXPECT_EQ(callUniToolAll({"--log-level", "off", "instantiate", Path}),
            EXIT_SUCCESS);
  EXPECT_EQ(spdlog::get_level(), spdlog::level::off);
  EXPECT_EQ(callUniToolAll({"--log-level", "error", "validate", "--log-level",
                            "debug", Path}),
            EXIT_SUCCESS);
  EXPECT_EQ(spdlog::get_level(), spdlog::level::debug);
  // The compile result depends on LLVM; only the level is checked.
  callUniToolAll({"--log-level", "error", "compile", Path, OutPath.c_str()});
  EXPECT_EQ(spdlog::get_level(), spdlog::level::err);
  callUniToolAll({"compile", "--log-level", "off", Path, OutPath.c_str()});
  EXPECT_EQ(spdlog::get_level(), spdlog::level::off);
  std::filesystem::remove(OutPath);
  spdlog::set_level(spdlog::level::info);
}

TEST(NoSubcommand, InvalidLogLevel) {
  std::string PathStr = simplePath();
  const char *Path = PathStr.c_str();

  spdlog::set_level(spdlog::level::err);
  EXPECT_EQ(callUniToolAll(
                {"--log-level", "invalid", "--reactor", Path, "add", "1", "2"}),
            EXIT_SUCCESS);
  EXPECT_EQ(spdlog::get_level(), spdlog::level::info);
  spdlog::set_level(spdlog::level::err);
  EXPECT_EQ(callUniToolAll({"--log-level", "invalid", "run", "--reactor", Path,
                            "add", "1", "2"}),
            EXIT_SUCCESS);
  EXPECT_EQ(spdlog::get_level(), spdlog::level::info);
  spdlog::set_level(spdlog::level::err);
  EXPECT_EQ(callUniToolAll({"--log-level", "invalid", "validate", Path}),
            EXIT_SUCCESS);
  EXPECT_EQ(spdlog::get_level(), spdlog::level::info);
}

} // namespace

GTEST_API_ int main(int Argc, char *Argv[]) {
  testing::InitGoogleTest(&Argc, Argv);
  TestDataPath = "driverTestData";
  if (Argc > 1) {
    TestDataPath = Argv[1];
  }
  return RUN_ALL_TESTS();
}
