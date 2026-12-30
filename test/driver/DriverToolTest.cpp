// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/driver/DriverToolTest.cpp - Driver tool tests -------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Tests of the wasmedge driver subcommands: parse, encode, objdump, strip,
/// wast, validate, compile, instantiate, and run.
///
//===----------------------------------------------------------------------===//

#include "common/defines.h"
#include "common/filesystem.h"
#include "common/spdlog.h"
#include "driver/compiler.h"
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
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <regex>
#include <spdlog/sinks/ostream_sink.h>
#include <sstream>
#include <string>
#include <string_view>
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

std::string writeTextToFile(std::string_view Text,
                            const std::string &FileName) {
  return writeWasmToFile(reinterpret_cast<const uint8_t *>(Text.data()),
                         Text.size(), FileName);
}

std::string readFile(const std::string &Path) {
  std::ifstream Ifs(Path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(Ifs),
                     std::istreambuf_iterator<char>());
}

int callParse(std::initializer_list<const char *> Args) {
  return callTool(WasmEdge::Driver::ToolType::Parse, Args);
}

int callEncode(std::initializer_list<const char *> Args) {
  return callTool(WasmEdge::Driver::ToolType::Encode, Args);
}

int callObjdump(std::initializer_list<const char *> Args) {
  return callTool(WasmEdge::Driver::ToolType::Objdump, Args);
}

int callStrip(std::initializer_list<const char *> Args) {
  return callTool(WasmEdge::Driver::ToolType::Strip, Args);
}

int callWast(std::initializer_list<const char *> Args) {
  return callTool(WasmEdge::Driver::ToolType::Wast, Args);
}

int callValidate(std::initializer_list<const char *> Args) {
  return callTool(WasmEdge::Driver::ToolType::Validate, Args);
}

int callCompile(std::initializer_list<const char *> Args) {
  return callTool(WasmEdge::Driver::ToolType::Compiler, Args);
}

template <typename Fn> std::string loggedWarnings(Fn &&Call) {
  std::ostringstream Out;
  auto Sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(Out);
  Sink->set_level(spdlog::level::warn);
  auto Logger = spdlog::default_logger();
  const auto Level = Logger->level();
  Logger->set_level(std::min(Level, spdlog::level::warn));
  Logger->sinks().push_back(Sink);
  Call();
  Logger->sinks().pop_back();
  Logger->set_level(Level);
  return Out.str();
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

ToolResult callToolCaptureStdout(WasmEdge::Driver::ToolType Type,
                                 std::initializer_list<const char *> Args) {
  int Pipe[2];
  if (pipe(Pipe) != 0) {
    return {-1, {}};
  }
  fflush(stdout);
  int SavedStdout = dup(STDOUT_FILENO);
  dup2(Pipe[1], STDOUT_FILENO);
  close(Pipe[1]);
  int Ret = callTool(Type, Args);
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

ToolResult callParseCaptureStdout(std::initializer_list<const char *> Args) {
  return callToolCaptureStdout(WasmEdge::Driver::ToolType::Parse, Args);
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

// (module
//   (type (;0;) (func (param i32 i32) (result i32)))
//   (memory (;0;) 1)
//   (global $counter (;0;) (mut i32) i32.const 0)
//   (export "add" (func $add))
//   (export "sub" (func $sub))
//   (export "memory" (memory 0))
//   (export "counter" (global $counter))
//   (func $add (;0;) (type 0) (param i32 i32) (result i32)
//     local.get 0
//     local.get 1
//     i32.add
//   )
//   (func $sub (;1;) (type 0) (param i32 i32) (result i32)
//     local.get 0
//     local.get 1
//     i32.sub
//   )
// )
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

// (module
//   (type (;0;) (func (param i64 i64) (result i64)))
//   (type (;1;) (func (param f32 f64) (result f64)))
//   (export "add64" (func 0))
//   (export "addf" (func 1))
//   (func (;0;) (type 0) (param i64 i64) (result i64)
//     local.get 0
//     local.get 1
//     i64.add
//   )
//   (func (;1;) (type 1) (param f32 f64) (result f64)
//     local.get 0
//     f64.promote_f32
//     local.get 1
//     f64.add
//   )
// )
static const std::array<uint8_t, 66> NumericWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x02,
    0x60, 0x02, 0x7e, 0x7e, 0x01, 0x7e, 0x60, 0x02, 0x7d, 0x7c, 0x01,
    0x7c, 0x03, 0x03, 0x02, 0x00, 0x01, 0x07, 0x10, 0x02, 0x05, 0x61,
    0x64, 0x64, 0x36, 0x34, 0x00, 0x00, 0x04, 0x61, 0x64, 0x64, 0x66,
    0x00, 0x01, 0x0a, 0x12, 0x02, 0x07, 0x00, 0x20, 0x00, 0x20, 0x01,
    0x7c, 0x0b, 0x08, 0x00, 0x20, 0x00, 0xbb, 0x20, 0x01, 0xa0, 0x0b};

// (module
//   (type (;0;) (func (result i32)))
//   (func (;0;) (type 0) (result i32)
//     i32.const 1
//     i32.const 2
//   )
// )
static const std::array<uint8_t, 29> InvalidWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05,
    0x01, 0x60, 0x00, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x0a,
    0x08, 0x01, 0x06, 0x00, 0x41, 0x01, 0x41, 0x02, 0x0b};

// Truncated module: a valid preamble followed by garbage bytes.
static const std::array<uint8_t, 12> TruncatedWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff};

// ELF header bytes, not wasm at all.
static const std::array<uint8_t, 8> NotWasmBytes{0x7f, 0x45, 0x4c, 0x46,
                                                 0x00, 0x00, 0x00, 0x00};

// (module)
static const std::array<uint8_t, 8> MinimalWasm{0x00, 0x61, 0x73, 0x6d,
                                                0x01, 0x00, 0x00, 0x00};

// (module
//   (type $swap_type (;0;) (func (param i32 i32) (result i32 i32)))
//   (type (;1;) (func (param i32)))
//   (type (;2;) (func))
//   (type (;3;) (func (param i32 i32) (result i32)))
//   (import "env" "log" (func $imported_func (;0;) (type 1)))
//   (import "env" "memory" (memory (;0;) 1 10))
//   (import "env" "table" (table (;0;) 1 funcref))
//   (import "env" "g_mut" (global $imported_g_mut (;0;) (mut i32)))
//   (import "env" "g_const" (global $imported_g_const (;1;) i32))
//   (global $g_i32 (;2;) i32 i32.const 42)
//   (global $g_i64 (;3;) i64 i64.const 100)
//   (global $g_f32 (;4;) f32 f32.const 0x1.91eb86p+1 (;=3.14;))
//   (global $g_f64 (;5;) f64 f64.const 0x1.5be76c8b43958p+1 (;=2.718;))
//   (global $g_mut_local (;6;) (mut i32) i32.const 0)
//   (global $g_from_import (;7;) i32 global.get $imported_g_const)
//   (export "g_i32" (global $g_i32))
//   (export "g_i64" (global $g_i64))
//   (export "g_f32" (global $g_f32))
//   (export "g_f64" (global $g_f64))
//   (export "g_mut_local" (global $g_mut_local))
//   (export "nop_func" (func $nop_func))
//   (export "add_func" (func $add_func))
//   (export "swap_func" (func $swap_func))
//   (export "call_import" (func $call_import))
//   (export "memory" (memory 0))
//   (export "table" (table 0))
//   (export "g_from_import" (global $g_from_import))
//   (func $nop_func (;1;) (type 2)
//     nop
//   )
//   (func $add_func (;2;) (type 3) (param i32 i32) (result i32)
//     local.get 0
//     local.get 1
//     i32.add
//   )
//   (func $swap_func (;3;) (type $swap_type) (param i32 i32) (result i32 i32)
//     local.get 1
//     local.get 0
//   )
//   (func $call_import (;4;) (type 1) (param i32)
//     local.get 0
//     call $imported_func
//   )
// )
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

// (module
//   (type (;0;) (func))
//   (table (;0;) 2 3 funcref)
//   (memory (;0;) 1 2)
//   (start 0)
//   (elem (;0;) (i32.const 0) func 0)
//   (elem (;1;) func 0)
//   (func (;0;) (type 0))
//   (data (;0;) (i32.const 0) "ab")
//   (data (;1;) "cd")
// )
static const std::array<uint8_t, 70> SectionsTestWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
    0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x04, 0x05, 0x01, 0x70, 0x01, 0x02,
    0x03, 0x05, 0x04, 0x01, 0x01, 0x01, 0x02, 0x08, 0x01, 0x00, 0x09, 0x0b,
    0x02, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x00, 0x01, 0x00, 0x01, 0x00, 0x0c,
    0x01, 0x02, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b, 0x0b, 0x0c, 0x02, 0x00,
    0x41, 0x00, 0x0b, 0x02, 0x61, 0x62, 0x01, 0x02, 0x63, 0x64};

// (module
//   (type (;0;) (func (param i32)))
//   (import "env" "tag" (tag (;0;) (type 0) (param i32)))
// )
static const std::array<uint8_t, 29> TagImportTestWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05,
    0x01, 0x60, 0x01, 0x7f, 0x00, 0x02, 0x0c, 0x01, 0x03, 0x65,
    0x6e, 0x76, 0x03, 0x74, 0x61, 0x67, 0x04, 0x00, 0x00};

// (module
//   (type (;0;) (func (param i32)))
//   (tag (;0;) (type 0) (param i32))
// )
static const std::array<uint8_t, 20> TagSectionTestWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05,
    0x01, 0x60, 0x01, 0x7f, 0x00, 0x0d, 0x03, 0x01, 0x00, 0x00};

// (module $m
//   (@custom "first" (before first) "a")
//   (type (;0;) (func))
//   (@custom "dylink.0" (after type) "b")
//   (func (;0;) (type 0))
//   (@custom "component-type:x" (after code) "c")
//   (@custom "producers" (after code) "de")
// )
static const std::array<uint8_t, 90> CustomSectionsWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x00, 0x07, 0x05, 0x66,
    0x69, 0x72, 0x73, 0x74, 0x61, 0x01, 0x04, 0x01, 0x60, 0x00, 0x00, 0x00,
    0x0a, 0x08, 0x64, 0x79, 0x6c, 0x69, 0x6e, 0x6b, 0x2e, 0x30, 0x62, 0x03,
    0x02, 0x01, 0x00, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b, 0x00, 0x12, 0x10,
    0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x74, 0x79,
    0x70, 0x65, 0x3a, 0x78, 0x63, 0x00, 0x0c, 0x09, 0x70, 0x72, 0x6f, 0x64,
    0x75, 0x63, 0x65, 0x72, 0x73, 0x64, 0x65, 0x00, 0x09, 0x04, 0x6e, 0x61,
    0x6d, 0x65, 0x00, 0x02, 0x01, 0x6d};

// (module
//   (type (;0;) (func (param i32 i32) (result i32)))
//   (export "add" (func 0))
//   (func (;0;) (type 0) (param i32 i32) (result i32)
//     local.get 0
//     local.get 1
//     i32.add
//   )
// )
static const std::array<uint8_t, 41> ProviderWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x07, 0x01,
    0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x07,
    0x07, 0x01, 0x03, 0x61, 0x64, 0x64, 0x00, 0x00, 0x0a, 0x09, 0x01,
    0x07, 0x00, 0x20, 0x00, 0x20, 0x01, 0x6a, 0x0b};

// (module
//   (type (;0;) (func (param i32 i32) (result i32)))
//   (import "provider" "add" (func (;0;) (type 0)))
//   (export "add" (func 0))
// )
static const std::array<uint8_t, 44> ConsumerWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x07, 0x01,
    0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x02, 0x10, 0x01, 0x08, 0x70,
    0x72, 0x6f, 0x76, 0x69, 0x64, 0x65, 0x72, 0x03, 0x61, 0x64, 0x64,
    0x00, 0x00, 0x07, 0x07, 0x01, 0x03, 0x61, 0x64, 0x64, 0x00, 0x00};

// (module
//   (type (;0;) (func))
//   (memory (;0;) 1)
//   (export "mem" (memory 0))
//   (export "_start" (func 0))
//   (func (;0;) (type 0)
//     i32.const 1
//     i32.const 0
//     i32.div_s
//     drop
//   )
// )
static const std::array<uint8_t, 53> TrapWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
    0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x05, 0x03, 0x01, 0x00,
    0x01, 0x07, 0x10, 0x02, 0x03, 0x6d, 0x65, 0x6d, 0x02, 0x00, 0x06,
    0x5f, 0x73, 0x74, 0x61, 0x72, 0x74, 0x00, 0x00, 0x0a, 0x0a, 0x01,
    0x08, 0x00, 0x41, 0x01, 0x41, 0x00, 0x6d, 0x1a, 0x0b};

// (module
//   (type (;0;) (func (param i64 i64 i64 i64) (result i64 i64)))
//   (export "wide" (func 0))
//   (func (;0;) (type 0) (param i64 i64 i64 i64) (result i64 i64)
//     local.get 0
//     local.get 1
//     local.get 2
//     local.get 3
//     i64.add128
//   )
// )
static const std::array<uint8_t, 50> Add128Wasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0a,
    0x01, 0x60, 0x04, 0x7e, 0x7e, 0x7e, 0x7e, 0x02, 0x7e, 0x7e,
    0x03, 0x02, 0x01, 0x00, 0x07, 0x08, 0x01, 0x04, 0x77, 0x69,
    0x64, 0x65, 0x00, 0x00, 0x0a, 0x0e, 0x01, 0x0c, 0x00, 0x20,
    0x00, 0x20, 0x01, 0x20, 0x02, 0x20, 0x03, 0xfc, 0x13, 0x0b};

// (module
//   (type (;0;) (func (param i32)))
//   (import "wasi_snapshot_preview1" "proc_exit" (func (;0;) (type 0)))
//   (export "exit" (func 1))
//   (func (;1;) (type 0) (param i32)
//     local.get 0
//     call 0
//   )
// )
static const std::array<uint8_t, 77> ExitWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01,
    0x60, 0x01, 0x7f, 0x00, 0x02, 0x24, 0x01, 0x16, 0x77, 0x61, 0x73,
    0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f,
    0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31, 0x09, 0x70, 0x72,
    0x6f, 0x63, 0x5f, 0x65, 0x78, 0x69, 0x74, 0x00, 0x00, 0x03, 0x02,
    0x01, 0x00, 0x07, 0x08, 0x01, 0x04, 0x65, 0x78, 0x69, 0x74, 0x00,
    0x01, 0x0a, 0x08, 0x01, 0x06, 0x00, 0x20, 0x00, 0x10, 0x00, 0x0b};

// (module
//   (type (;0;) (func (param i32)))
//   (type (;1;) (func))
//   (import "wasi_snapshot_preview1" "proc_exit" (func (;0;) (type 0)))
//   (export "_initialize" (func 1))
//   (export "run" (func 2))
//   (func (;1;) (type 1)
//     i32.const 3
//     call 0
//   )
//   (func (;2;) (type 1))
// )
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

// (module
//   (type (;0;) (func (param i32 i32) (result i32)))
//   (type (;1;) (func))
//   (import "wasi_snapshot_preview1" "args_sizes_get" (func (;0;) (type 0)))
//   (import "wasi_snapshot_preview1" "environ_sizes_get" (func (;1;) (type 0)))
//   (import "wasi_snapshot_preview1" "fd_prestat_get" (func (;2;) (type 0)))
//   (memory (;0;) 1)
//   (export "memory" (memory 0))
//   (export "_start" (func 4))
//   (export "run" (func 4))
//   (start 3)
//   (func (;3;) (type 1)
//     (drop (call 0 (i32.const 0) (i32.const 4)))
//     (drop (call 1 (i32.const 8) (i32.const 12)))
//     (i32.ne (i32.load (i32.const 0)) (i32.const 2))
//     (i32.ne (i32.load (i32.const 8)) (i32.const 1))
//     i32.or
//     (call 2 (i32.const 3) (i32.const 16))
//     i32.or
//     if
//       unreachable
//     end
//   )
//   (func (;4;) (type 1))
// )
static const std::array<uint8_t, 237> StartWasiWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0a, 0x02, 0x60,
    0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x60, 0x00, 0x00, 0x02, 0x7c, 0x03, 0x16,
    0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f,
    0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31, 0x0e, 0x61,
    0x72, 0x67, 0x73, 0x5f, 0x73, 0x69, 0x7a, 0x65, 0x73, 0x5f, 0x67, 0x65,
    0x74, 0x00, 0x00, 0x16, 0x77, 0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61,
    0x70, 0x73, 0x68, 0x6f, 0x74, 0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65,
    0x77, 0x31, 0x11, 0x65, 0x6e, 0x76, 0x69, 0x72, 0x6f, 0x6e, 0x5f, 0x73,
    0x69, 0x7a, 0x65, 0x73, 0x5f, 0x67, 0x65, 0x74, 0x00, 0x00, 0x16, 0x77,
    0x61, 0x73, 0x69, 0x5f, 0x73, 0x6e, 0x61, 0x70, 0x73, 0x68, 0x6f, 0x74,
    0x5f, 0x70, 0x72, 0x65, 0x76, 0x69, 0x65, 0x77, 0x31, 0x0e, 0x66, 0x64,
    0x5f, 0x70, 0x72, 0x65, 0x73, 0x74, 0x61, 0x74, 0x5f, 0x67, 0x65, 0x74,
    0x00, 0x00, 0x03, 0x03, 0x02, 0x01, 0x01, 0x05, 0x03, 0x01, 0x00, 0x01,
    0x07, 0x19, 0x03, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00,
    0x06, 0x5f, 0x73, 0x74, 0x61, 0x72, 0x74, 0x00, 0x04, 0x03, 0x72, 0x75,
    0x6e, 0x00, 0x04, 0x08, 0x01, 0x03, 0x0a, 0x31, 0x02, 0x2c, 0x00, 0x41,
    0x00, 0x41, 0x04, 0x10, 0x00, 0x1a, 0x41, 0x08, 0x41, 0x0c, 0x10, 0x01,
    0x1a, 0x41, 0x00, 0x28, 0x02, 0x00, 0x41, 0x02, 0x47, 0x41, 0x08, 0x28,
    0x02, 0x00, 0x41, 0x01, 0x47, 0x72, 0x41, 0x03, 0x41, 0x10, 0x10, 0x02,
    0x72, 0x04, 0x40, 0x00, 0x0b, 0x0b, 0x02, 0x00, 0x0b};

// (component
//   (core module (;0;)
//     (type (;0;) (func))
//     (export "f" (func 0))
//     (func (;0;) (type 0))
//   )
//   (core instance (;0;) (instantiate 0))
// )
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
                        const std::string &Name,
                        const std::string &Prefix = "coredump.") {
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
    if (Entry.path().filename().string().rfind(Prefix, 0) == 0) {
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

std::string startWasiPath() {
  static std::string Path;
  if (Path.empty()) {
    Path = writeWasmToFile(StartWasiWasm.data(), StartWasiWasm.size(),
                           "start_wasi.wasm");
  }
  return Path;
}

// provider_component.wasm:
// (component
//   (core module (func (export "f")))
//   (core instance (instantiate 0))
//   (func (export "f") (canon lift (core func 0 "f"))))
static const std::array<uint8_t, 80> ProviderComponentWasm{
    0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x1f, 0x00, 0x61,
    0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60, 0x00, 0x00,
    0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01, 0x66, 0x00, 0x00, 0x0a,
    0x04, 0x01, 0x02, 0x00, 0x0b, 0x02, 0x04, 0x01, 0x00, 0x00, 0x00, 0x07,
    0x05, 0x01, 0x40, 0x00, 0x01, 0x00, 0x06, 0x07, 0x01, 0x00, 0x00, 0x01,
    0x00, 0x01, 0x66, 0x08, 0x06, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0b,
    0x07, 0x01, 0x00, 0x01, 0x66, 0x01, 0x00, 0x00};

std::string componentPath() {
  static std::string Path;
  if (Path.empty()) {
    Path = writeWasmToFile(ComponentWasm.data(), ComponentWasm.size(),
                           "component.wasm");
  }
  return Path;
}

std::string nonExistPath() { return TestDataPath + "/nonexist.wasm"; }

TEST(DriverToolTest, Parse) {
  // Test the parse subcommand.
  //
  //   1.  Error handling.
  //   2.  Valid modules.
  //   3.  Disable proposal flags.
  //   4.  Enable proposal flags.
  //   5.  Wasm standard flags.
  //   6.  Combined flags.
  //   7.  Forbidden plugin flag.
  //   8.  Extra section modules.
  //   9.  Malformed name section.
  //   10. Module limit flags.
  //   11. Output file.
  //   12. Output form flags.

  // Error handling.
  {
    EXPECT_NE(callParse({}), EXIT_SUCCESS);
    EXPECT_NE(callParse({""}), EXIT_SUCCESS);

    std::string NonExist = TestDataPath + "/nonexist.wasm";
    EXPECT_NE(callParse({NonExist.c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callParse({TestDataPath.c_str()}), EXIT_SUCCESS);

    std::string InvalidPath = writeWasmToFile(
        TruncatedWasm.data(), TruncatedWasm.size(), "trunc.wasm");
    EXPECT_NE(callParse({InvalidPath.c_str()}), EXIT_SUCCESS);
    std::filesystem::remove(InvalidPath.c_str());

    std::string ElfPath =
        writeWasmToFile(NotWasmBytes.data(), NotWasmBytes.size(), "elf.wasm");
    EXPECT_NE(callParse({ElfPath.c_str()}), EXIT_SUCCESS);
    std::filesystem::remove(ElfPath.c_str());

    EXPECT_NE(callParse({"--no-such-flag", parseTestPath().c_str()}),
              EXIT_SUCCESS);
    EXPECT_NE(callParse({parseTestPath().c_str(), "extra-arg"}), EXIT_SUCCESS);

    // An option after the module is an argument out of place, and the output
    // option takes the name of a file.
    EXPECT_NE(callParse({parseTestPath().c_str(), "--skeleton"}), EXIT_SUCCESS);
    EXPECT_NE(callParse({"-o", parseTestPath().c_str()}), EXIT_SUCCESS);
  }

  // Valid modules.
  {
    EXPECT_EQ(callParse({parseTestPath().c_str()}), EXIT_SUCCESS);

    std::string MinPath =
        writeWasmToFile(MinimalWasm.data(), MinimalWasm.size(), "minimal.wasm");
    EXPECT_EQ(callParse({MinPath.c_str()}), EXIT_SUCCESS);
    std::filesystem::remove(MinPath.c_str());

    // (module
    //   (import "env" "memory" (memory (;0;) 1))
    // )
    std::array<uint8_t, 25> MemNoMaxWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x02,
        0x0f, 0x01, 0x03, 0x65, 0x6e, 0x76, 0x06, 0x6d, 0x65,
        0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00, 0x01};
    std::string MemPath = writeWasmToFile(MemNoMaxWasm.data(),
                                          MemNoMaxWasm.size(), "memnomax.wasm");
    EXPECT_EQ(callParse({MemPath.c_str()}), EXIT_SUCCESS);
    std::filesystem::remove(MemPath.c_str());
  }

  // Disable proposal flags.
  {
    std::string PathStr = parseTestPath();
    const char *Path = PathStr.c_str();

    EXPECT_EQ(callParse({"--disable-simd", Path}), EXIT_SUCCESS);
    EXPECT_EQ(callParse({"--disable-bulk-memory", Path}), EXIT_SUCCESS);
    EXPECT_EQ(callParse({"--disable-reference-types", Path}), EXIT_SUCCESS);
    EXPECT_EQ(callParse({"--disable-multi-value", Path}), EXIT_SUCCESS);
    EXPECT_EQ(callParse({"--disable-non-trap-float-to-int", Path}),
              EXIT_SUCCESS);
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
    EXPECT_EQ(
        callParse({"--disable-import-export-mut-globals", MinPath.c_str()}),
        EXIT_SUCCESS);
    std::filesystem::remove(MinPath.c_str());

    EXPECT_NE(callParse({"--disable-import-export-mut-globals", Path}),
              EXIT_SUCCESS);
  }

  // Enable proposal flags.
  {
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

  // Wasm standard flags.
  {
    std::string PathStr = parseTestPath();
    const char *Path = PathStr.c_str();

    EXPECT_EQ(callParse({"--wasm-1", Path}), EXIT_SUCCESS);
    EXPECT_EQ(callParse({"--wasm-2", Path}), EXIT_SUCCESS);
    EXPECT_EQ(callParse({"--wasm-3", Path}), EXIT_SUCCESS);
  }

  // Combined flags.
  {
    std::string PathStr = parseTestPath();
    const char *Path = PathStr.c_str();

    EXPECT_EQ(callParse({"--disable-simd", "--disable-bulk-memory",
                         "--disable-multi-value", Path}),
              EXIT_SUCCESS);
    EXPECT_EQ(callParse({"--disable-simd", "--enable-threads", Path}),
              EXIT_SUCCESS);
    EXPECT_EQ(callParse({"--wasm-2", "--disable-simd", Path}), EXIT_SUCCESS);
  }

  // Forbidden plugin flag.
  {
    std::string PathStr = parseTestPath();
    const char *Path = PathStr.c_str();

    EXPECT_EQ(callParse({"--forbidden-plugin", "someplugin", Path}),
              EXIT_SUCCESS);
    EXPECT_EQ(callParse({"--forbidden-plugin", "plugA", "--forbidden-plugin",
                         "plugB", Path}),
              EXIT_SUCCESS);
  }

  // Extra section modules.
  EXPECT_EQ(callParse({sectionsTestPath().c_str()}), EXIT_SUCCESS);
  EXPECT_EQ(callParse({tagImportTestPath().c_str()}), EXIT_SUCCESS);
  EXPECT_EQ(callParse({tagSectionTestPath().c_str()}), EXIT_SUCCESS);

  {
    // (module) with a name section whose function name count is a 6-byte
    // LEB128.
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
    EXPECT_TRUE(containsAll(R.Stdout, {"(func $f (;0;) (type 0))"}));
#endif
    std::filesystem::remove(OversizedPath);

    // (module (func $f)) whose name section repeats index 0.
    std::array<uint8_t, 40> Repeated{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
        0x01, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x04,
        0x01, 0x02, 0x00, 0x0b, 0x00, 0x0e, 0x04, 0x6e, 0x61, 0x6d,
        0x65, 0x01, 0x07, 0x02, 0x00, 0x01, 0x61, 0x00, 0x01, 0x66};
    std::string RepeatedPath =
        writeWasmToFile(Repeated.data(), Repeated.size(), "name_repeated.wasm");
    EXPECT_EQ(callParse({RepeatedPath.c_str()}), EXIT_SUCCESS);
#if !WASMEDGE_OS_WINDOWS
    auto RepeatedResult = callParseCaptureStdout({RepeatedPath.c_str()});
    ASSERT_EQ(RepeatedResult.ExitCode, EXIT_SUCCESS);
    EXPECT_TRUE(
        containsAll(RepeatedResult.Stdout, {"(func $f (;0;) (type 0))"}));
#endif
    std::filesystem::remove(RepeatedPath);

    // (module (func $f)) with a byte after the last function name.
    std::array<uint8_t, 38> Trailing{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
        0x01, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x04,
        0x01, 0x02, 0x00, 0x0b, 0x00, 0x0c, 0x04, 0x6e, 0x61, 0x6d,
        0x65, 0x01, 0x05, 0x01, 0x00, 0x01, 0x66, 0x00};
    std::string TrailingPath =
        writeWasmToFile(Trailing.data(), Trailing.size(), "name_trailing.wasm");
    EXPECT_EQ(callParse({TrailingPath.c_str()}), EXIT_SUCCESS);
#if !WASMEDGE_OS_WINDOWS
    // The subsection with the byte is malformed, so its names are ignored.
    auto TrailingResult = callParseCaptureStdout({TrailingPath.c_str()});
    ASSERT_EQ(TrailingResult.ExitCode, EXIT_SUCCESS);
    EXPECT_TRUE(
        containsAll(TrailingResult.Stdout,
                    {"(func (;0;) (type 0))",
                     "Malformed name subsection 1; its names are ignored."}));
#endif
    std::filesystem::remove(TrailingPath);
  }

  // Module limit flags. The subcommand takes the names of the limits that the
  // loader and the printer check. The module has a type of 2 parameters.
  {
    std::string PathStr = simplePath();
    const char *Path = PathStr.c_str();

    EXPECT_EQ(callParse({"--module-limit", "func-param-count=2", Path}),
              EXIT_SUCCESS);
    EXPECT_NE(callParse({"--module-limit", "func-param-count=1", Path}),
              EXIT_SUCCESS);

    // The text has a token for each local, so the printer checks their limit.
    EXPECT_EQ(callParse({"--module-limit", "func-local-count=2", Path}),
              EXIT_SUCCESS);
    EXPECT_NE(callParse({"--module-limit", "func-local-count=1", Path}),
              EXIT_SUCCESS);
    EXPECT_EQ(
        callParse({"--skeleton", "--module-limit", "func-local-count=1", Path}),
        EXIT_SUCCESS);

    // A limit that the validator checks is not a name of the subcommand.
    EXPECT_NE(callParse({"--module-limit", "func-count=1000", Path}),
              EXIT_SUCCESS);
#if !WASMEDGE_OS_WINDOWS
    auto R =
        callParseCaptureStdout({"--module-limit", "func-count=1000", Path});
    EXPECT_NE(R.ExitCode, EXIT_SUCCESS);
    EXPECT_TRUE(containsAll(
        R.Stdout,
        {"unknown module limit: func-count. Valid names are: module-size, "
         "func-param-count, func-return-count, struct-field-count, "
         "func-local-count."}));
    auto Help = callParseCaptureStdout({"--help"});
    EXPECT_EQ(Help.ExitCode, EXIT_SUCCESS);
    EXPECT_TRUE(containsAll(Help.Stdout, {"module-size", "func-local-count"}));
    EXPECT_EQ(Help.Stdout.find("func-count"), std::string::npos);
#endif
  }

  // Output file.
  {
    std::string OutPath = TestDataPath + "/parse_out.wat";
    EXPECT_EQ(callParse({"-o", OutPath.c_str(), sectionsTestPath().c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(readFile(OutPath), "(module\n"
                                 "  (type (;0;) (func))\n"
                                 "  (table (;0;) 2 3 funcref)\n"
                                 "  (memory (;0;) 1 2)\n"
                                 "  (start 0)\n"
                                 "  (elem (;0;) (i32.const 0) func 0)\n"
                                 "  (elem (;1;) func 0)\n"
                                 "  (func (;0;) (type 0))\n"
                                 "  (data (;0;) (i32.const 0) \"ab\")\n"
                                 "  (data (;1;) \"cd\")\n"
                                 ")\n");
    std::filesystem::remove(OutPath);

    // The long name of the option, in both of its forms.
    EXPECT_EQ(
        callParse({"--output", OutPath.c_str(), sectionsTestPath().c_str()}),
        EXIT_SUCCESS);
    EXPECT_TRUE(std::filesystem::exists(OutPath));
    std::filesystem::remove(OutPath);
    const std::string OutOption = "--output=" + OutPath;
    EXPECT_EQ(callParse({OutOption.c_str(), sectionsTestPath().c_str()}),
              EXIT_SUCCESS);
    EXPECT_TRUE(std::filesystem::exists(OutPath));
    std::filesystem::remove(OutPath);

    std::string BadPath = TestDataPath + "/no_such_dir/parse_out.wat";
    EXPECT_NE(callParse({"-o", BadPath.c_str(), sectionsTestPath().c_str()}),
              EXIT_SUCCESS);

    // A module that does not print leaves the output file as it is.
    // (module (func (local i32 ... i32))) with 50001 locals.
    std::array<uint8_t, 28> LocalsWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
        0x01, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x08,
        0x01, 0x06, 0x01, 0xd1, 0x86, 0x03, 0x7f, 0x0b};
    std::string LocalsPath =
        writeWasmToFile(LocalsWasm.data(), LocalsWasm.size(), "locals.wasm");
    writeTextToFile("(module)\n", "parse_out.wat");
    EXPECT_NE(callParse({"-o", OutPath.c_str(), LocalsPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(readFile(OutPath), "(module)\n");
    EXPECT_EQ(
        callParse({"--skeleton", "-o", OutPath.c_str(), LocalsPath.c_str()}),
        EXIT_SUCCESS);
    EXPECT_NE(readFile(OutPath), "(module)\n");
    std::filesystem::remove(OutPath);
    std::filesystem::remove(LocalsPath);
  }

  // Output form flags.
  {
    std::string OutPath = TestDataPath + "/parse_form.wat";
    EXPECT_EQ(callParse({"--skeleton", "-o", OutPath.c_str(),
                         sectionsTestPath().c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(readFile(OutPath), "(module\n"
                                 "  (type (;0;) (func))\n"
                                 "  (table (;0;) 2 3 funcref)\n"
                                 "  (memory (;0;) 1 2)\n"
                                 "  (start 0)\n"
                                 "  (elem (;0;) (i32.const 0) ...)\n"
                                 "  (elem (;1;) ...)\n"
                                 "  (func (;0;) (type 0) ...)\n"
                                 "  (data (;0;) (i32.const 0) ...)\n"
                                 "  (data (;1;) ...)\n"
                                 ")\n");

    EXPECT_EQ(callParse({"--fold-instructions", "--name-unnamed", "-o",
                         OutPath.c_str(), providerPath().c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(readFile(OutPath),
              "(module\n"
              "  (type $#type0 (;0;) (func (param i32 i32) (result i32)))\n"
              "  (export \"add\" (func $#func0))\n"
              "  (func $#func0 (;0;) (type $#type0) (param $#local0 i32) "
              "(param $#local1 i32) (result i32)\n"
              "    (i32.add\n"
              "      (local.get $#local0)\n"
              "      (local.get $#local1))\n"
              "  )\n"
              ")\n");
    std::filesystem::remove(OutPath);
  }
}

#if !WASMEDGE_OS_WINDOWS
TEST(DriverToolTest, ParseOutput) {
  // Test the output of the parse subcommand.
  //
  //   1.  Module fields.
  //   2.  Identifiers of the name section.
  //   3.  Imports and exports.
  //   4.  Global init expressions.
  //   5.  Minimal module.
  //   6.  Table memory start element data.
  //   7.  Imported tag type.
  //   8.  Tag section.
  //   9.  Module that does not print.

  // Module fields.
  {
    auto R = callParseCaptureStdout({parseTestPath().c_str()});
    ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
    EXPECT_TRUE(containsAll(
        R.Stdout,
        {"(module\n",
         "  (type $swap_type (;0;) (func (param i32 i32) (result i32 i32)))\n",
         "  (type (;1;) (func (param i32)))\n", "  (type (;2;) (func))\n",
         "  (func $nop_func (;1;) (type 2)\n    nop\n  )\n",
         "  (func $add_func (;2;) (type 3) (param i32 i32) (result i32)\n"
         "    local.get 0\n    local.get 1\n    i32.add\n  )\n",
         "    call $imported_func\n  )\n)\n"}));
  }

  // Identifiers of the name section.
  {
    auto R = callParseCaptureStdout({parseTestPath().c_str()});
    ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
    EXPECT_TRUE(containsAll(
        R.Stdout, {"$imported_func", "$nop_func", "$add_func", "$swap_func",
                   "$call_import", "$imported_g_mut", "$imported_g_const",
                   "$g_i32", "$g_f64", "$g_mut_local", "$swap_type"}));
    EXPECT_TRUE(containsNone(R.Stdout, {"(@custom"}));
  }

  // Imports and exports.
  {
    auto R = callParseCaptureStdout({parseTestPath().c_str()});
    ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
    EXPECT_TRUE(containsAll(
        R.Stdout,
        {"(import \"env\" \"log\" (func $imported_func (;0;) (type 1)))",
         "(import \"env\" \"memory\" (memory (;0;) 1 10))",
         "(import \"env\" \"table\" (table (;0;) 1 funcref))",
         "(import \"env\" \"g_mut\" (global $imported_g_mut (;0;) (mut i32)))",
         "(import \"env\" \"g_const\" (global $imported_g_const (;1;) i32))",
         "(export \"nop_func\" (func $nop_func))",
         "(export \"add_func\" (func $add_func))",
         "(export \"swap_func\" (func $swap_func))",
         "(export \"call_import\" (func $call_import))",
         "(export \"memory\" (memory 0))", "(export \"table\" (table 0))",
         "(export \"g_i32\" (global $g_i32))"}));
  }

  // Global init expressions.
  {
    auto R = callParseCaptureStdout({parseTestPath().c_str()});
    ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
    EXPECT_TRUE(
        containsAll(R.Stdout, {"i32 i32.const 42)", "i64 i64.const 100)",
                               "f32 f32.const 0x1.91eb86p+1 (;=3.14;))",
                               "f64 f64.const 0x1.5be76c8b43958p+1 (;=2.718;))",
                               "i32 global.get $imported_g_const)"}));
  }

  // Minimal module.
  {
    std::string Path = writeWasmToFile(MinimalWasm.data(), MinimalWasm.size(),
                                       "minimal_out.wasm");
    auto R = callParseCaptureStdout({Path.c_str()});
    std::filesystem::remove(Path.c_str());
    ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
    EXPECT_EQ(R.Stdout, "(module)\n");
  }

  // Table memory start element data.
  {
    auto R = callParseCaptureStdout({sectionsTestPath().c_str()});
    ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
    EXPECT_TRUE(containsAll(
        R.Stdout,
        {"  (table (;0;) 2 3 funcref)\n", "  (memory (;0;) 1 2)\n",
         "  (start 0)\n", "  (elem (;0;) (i32.const 0) func 0)\n",
         "  (elem (;1;) func 0)\n", "  (func (;0;) (type 0))\n",
         "  (data (;0;) (i32.const 0) \"ab\")\n", "  (data (;1;) \"cd\")\n"}));
  }

  // Imported tag type.
  {
    auto R = callParseCaptureStdout({tagImportTestPath().c_str()});
    ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
    EXPECT_TRUE(containsAll(
        R.Stdout,
        {"  (import \"env\" \"tag\" (tag (;0;) (type 0) (param i32)))\n"}));
  }

  // Tag section.
  {
    auto R = callParseCaptureStdout({tagSectionTestPath().c_str()});
    ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
    EXPECT_TRUE(
        containsAll(R.Stdout, {"  (tag (;0;) (type 0) (param i32))\n"}));
    EXPECT_TRUE(containsNone(
        R.Stdout, {"(table", "(memory", "(start", "(elem", "(data"}));
  }

  // Module that does not print.
  {
    // (module (func) (func (local i32 ... i32))) with 50001 locals in the
    // second function.
    std::array<uint8_t, 32> LocalsWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
        0x60, 0x00, 0x00, 0x03, 0x03, 0x02, 0x00, 0x00, 0x0a, 0x0b, 0x02,
        0x02, 0x00, 0x0b, 0x06, 0x01, 0xd1, 0x86, 0x03, 0x7f, 0x0b};
    std::string Path = writeWasmToFile(LocalsWasm.data(), LocalsWasm.size(),
                                       "locals_out.wasm");
    auto R = callParseCaptureStdout({Path.c_str()});
    std::filesystem::remove(Path.c_str());
    EXPECT_NE(R.ExitCode, EXIT_SUCCESS);
    EXPECT_TRUE(containsNone(R.Stdout, {"(module"}));
  }
}
#endif

TEST(DriverToolTest, Encode) {
  // Test the encode subcommand.
  //
  //   1.  Error handling.
  //   2.  Text module.
  //   3.  Proposal flags.
  //   4.  Module limit flags.

  // (module
  //   (type (;0;) (func (param i32 i32) (result i32)))
  //   (export "add" (func 0))
  //   (func (;0;) (type 0) (param i32 i32) (result i32)
  //     local.get 0
  //     local.get 1
  //     i32.add
  //   )
  // )
  const std::string ProviderText =
      "(module\n"
      "  (type (;0;) (func (param i32 i32) (result i32)))\n"
      "  (export \"add\" (func 0))\n"
      "  (func (;0;) (type 0) (param i32 i32) (result i32)\n"
      "    local.get 0\n"
      "    local.get 1\n"
      "    i32.add\n"
      "  )\n"
      ")\n";
  const std::string WatPath = writeTextToFile(ProviderText, "provider.wat");
  const std::string OutPath = TestDataPath + "/encode_out.wasm";

#ifdef WASMEDGE_BUILD_WAT
  // Error handling.
  {
    EXPECT_NE(callEncode({}), EXIT_SUCCESS);
    EXPECT_NE(callEncode({WatPath.c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callEncode({"-o", OutPath.c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callEncode({"-o", OutPath.c_str(), ""}), EXIT_SUCCESS);
    EXPECT_NE(callEncode({"-o", "", WatPath.c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callEncode({"-o", OutPath.c_str(), nonExistPath().c_str()}),
              EXIT_SUCCESS);
    EXPECT_NE(callEncode({"-o", OutPath.c_str(), WatPath.c_str(), "extra-arg"}),
              EXIT_SUCCESS);
    EXPECT_NE(
        callEncode({"--no-such-flag", "-o", OutPath.c_str(), WatPath.c_str()}),
        EXIT_SUCCESS);
    // The output is the file of the option, not a second argument.
    EXPECT_NE(callEncode({WatPath.c_str(), OutPath.c_str()}), EXIT_SUCCESS);

    // A binary module and a text with an unclosed function are not text
    // modules.
    EXPECT_NE(callEncode({"-o", OutPath.c_str(), providerPath().c_str()}),
              EXIT_SUCCESS);
    std::string BadPath = writeTextToFile("(module (func", "unclosed.wat");
    EXPECT_NE(callEncode({"-o", OutPath.c_str(), BadPath.c_str()}),
              EXIT_SUCCESS);
    std::filesystem::remove(BadPath);

    std::string NoDirPath = TestDataPath + "/no_such_dir/encode_out.wasm";
    EXPECT_NE(callEncode({"-o", NoDirPath.c_str(), WatPath.c_str()}),
              EXIT_SUCCESS);
  }

  // Text module.
  {
    EXPECT_EQ(callEncode({"-o", OutPath.c_str(), WatPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(readFile(OutPath),
              std::string(ProviderWasm.begin(), ProviderWasm.end()));

    // The text of the binary is the text of its source.
    std::string TextPath = TestDataPath + "/encode_out.wat";
    EXPECT_EQ(callParse({"-o", TextPath.c_str(), OutPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(readFile(TextPath), ProviderText);
    std::filesystem::remove(TextPath);
    std::filesystem::remove(OutPath);

    // The long name of the option.
    EXPECT_EQ(callEncode({"--output", OutPath.c_str(), WatPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(readFile(OutPath),
              std::string(ProviderWasm.begin(), ProviderWasm.end()));
    std::filesystem::remove(OutPath);

    // The module is not validated.
    std::string InvalidPath = writeTextToFile(
        "(module (func (result i32) (i32.const 1) (i32.const 2)))",
        "invalid.wat");
    EXPECT_EQ(callEncode({"-o", OutPath.c_str(), InvalidPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(readFile(OutPath),
              std::string(InvalidWasm.begin(), InvalidWasm.end()));
    std::filesystem::remove(InvalidPath);
    std::filesystem::remove(OutPath);
  }

  // Proposal flags.
  {
    std::string WidePath = writeTextToFile(
        "(module (func (export \"wide\") (param i64 i64 i64 i64) "
        "(result i64 i64) (i64.add128 (local.get 0) (local.get 1) "
        "(local.get 2) (local.get 3))))",
        "wide_add128.wat");
    EXPECT_NE(callEncode({"-o", OutPath.c_str(), WidePath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(callEncode({"--enable-wide-arithmetic", "-o", OutPath.c_str(),
                          WidePath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(readFile(OutPath),
              std::string(Add128Wasm.begin(), Add128Wasm.end()));
    EXPECT_EQ(
        callEncode({"--enable-all", "-o", OutPath.c_str(), WidePath.c_str()}),
        EXIT_SUCCESS);
    EXPECT_EQ(callEncode({"--wasm-1", "-o", OutPath.c_str(), WatPath.c_str()}),
              EXIT_SUCCESS);
    std::filesystem::remove(WidePath);
    std::filesystem::remove(OutPath);
  }

  // Module limit flags. The subcommand takes the names of the limits that the
  // loader checks. The text has a function type of 2 parameters.
  {
    EXPECT_EQ(callEncode({"--module-limit", "func-param-count=2", "-o",
                          OutPath.c_str(), WatPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_NE(callEncode({"--module-limit", "func-param-count=1", "-o",
                          OutPath.c_str(), WatPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_NE(callEncode({"--module-limit", "no-such-limit=1", "-o",
                          OutPath.c_str(), WatPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_NE(callEncode({"--module-limit", "func-local-count=50000", "-o",
                          OutPath.c_str(), WatPath.c_str()}),
              EXIT_SUCCESS);
    std::filesystem::remove(OutPath);
  }
#else
  // A build without the WAT loader cannot read a text module.
  EXPECT_NE(callEncode({"-o", OutPath.c_str(), WatPath.c_str()}), EXIT_SUCCESS);
#endif
  std::filesystem::remove(WatPath);
}

TEST(DriverToolTest, Objdump) {
  // Test the objdump subcommand.
  //
  //   1.  Error handling.
  //   2.  Section headers.
  //   3.  Custom sections.

  const std::string CustomPath =
      writeWasmToFile(CustomSectionsWasm.data(), CustomSectionsWasm.size(),
                      "custom_sections.wasm");

  // Error handling.
  {
    EXPECT_NE(callObjdump({}), EXIT_SUCCESS);
    EXPECT_NE(callObjdump({""}), EXIT_SUCCESS);
    EXPECT_NE(callObjdump({nonExistPath().c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callObjdump({CustomPath.c_str(), "extra-arg"}), EXIT_SUCCESS);
    EXPECT_NE(callObjdump({"--no-such-flag", CustomPath.c_str()}),
              EXIT_SUCCESS);

    // A file of another format, and a module with a truncated section.
    std::string ElfPath =
        writeWasmToFile(NotWasmBytes.data(), NotWasmBytes.size(), "elf.wasm");
    EXPECT_NE(callObjdump({ElfPath.c_str()}), EXIT_SUCCESS);
    std::filesystem::remove(ElfPath);
    std::string TruncatedPath = writeWasmToFile(
        TruncatedWasm.data(), TruncatedWasm.size(), "trunc.wasm");
    EXPECT_NE(callObjdump({TruncatedPath.c_str()}), EXIT_SUCCESS);
    std::filesystem::remove(TruncatedPath);
  }

  EXPECT_EQ(callObjdump({sectionsTestPath().c_str()}), EXIT_SUCCESS);
  EXPECT_EQ(callObjdump({CustomPath.c_str()}), EXIT_SUCCESS);

#if !WASMEDGE_OS_WINDOWS
  // Section headers.
  {
    auto R = callToolCaptureStdout(WasmEdge::Driver::ToolType::Objdump,
                                   {sectionsTestPath().c_str()});
    ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
    EXPECT_EQ(
        R.Stdout,
        "sections_test.wasm:  file format wasm 0x1\n"
        "\n"
        "Sections:\n"
        "\n"
        "     Type start=0x0000000a end=0x0000000e (size=0x00000004) count: 1\n"
        " Function start=0x00000010 end=0x00000012 (size=0x00000002) count: 1\n"
        "    Table start=0x00000014 end=0x00000019 (size=0x00000005) count: 1\n"
        "   Memory start=0x0000001b end=0x0000001f (size=0x00000004) count: 1\n"
        "    Start start=0x00000021 end=0x00000022 (size=0x00000001) start: 0\n"
        "     Elem start=0x00000024 end=0x0000002f (size=0x0000000b) count: 2\n"
        "DataCount start=0x00000031 end=0x00000032 (size=0x00000001) count: 2\n"
        "     Code start=0x00000034 end=0x00000038 (size=0x00000004) count: 1\n"
        "     Data start=0x0000003a end=0x00000046 (size=0x0000000c) count: "
        "2\n");
  }

  // Custom sections.
  {
    auto R = callToolCaptureStdout(WasmEdge::Driver::ToolType::Objdump,
                                   {CustomPath.c_str()});
    ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
    EXPECT_TRUE(containsAll(
        R.Stdout,
        {"   Custom start=0x0000000a end=0x00000011 (size=0x00000007) "
         "\"first\"\n"
         "     Type start=0x00000013 end=0x00000017 (size=0x00000004) "
         "count: 1\n"
         "   Custom start=0x00000019 end=0x00000023 (size=0x0000000a) "
         "\"dylink.0\"\n",
         "   Custom start=0x0000002f end=0x00000041 (size=0x00000012) "
         "\"component-type:x\"\n"
         "   Custom start=0x00000043 end=0x0000004f (size=0x0000000c) "
         "\"producers\"\n"
         "   Custom start=0x00000051 end=0x0000005a (size=0x00000009) "
         "\"name\"\n"}));
  }
#endif
  std::filesystem::remove(CustomPath);
}

TEST(DriverToolTest, Strip) {
  // Test the strip subcommand.
  //
  //   1.  Error handling.
  //   2.  Default sections.
  //   3.  All flag.
  //   4.  Delete flag.
  //   5.  AOT section.

  // The module has "first" at [8, 17), type, "dylink.0" at [23, 35), function,
  // code, "component-type:x" at [45, 65), "producers", and "name" at [79, 90).
  const std::string Input(CustomSectionsWasm.begin(), CustomSectionsWasm.end());
  const std::string InPath = writeWasmToFile(
      CustomSectionsWasm.data(), CustomSectionsWasm.size(), "strip_in.wasm");
  const std::string OutPath = TestDataPath + "/strip_out.wasm";

  // Error handling.
  {
    EXPECT_NE(callStrip({}), EXIT_SUCCESS);
    EXPECT_NE(callStrip({InPath.c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callStrip({"-o", OutPath.c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callStrip({"-o", OutPath.c_str(), ""}), EXIT_SUCCESS);
    EXPECT_NE(callStrip({"-o", "", InPath.c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callStrip({"-o", OutPath.c_str(), nonExistPath().c_str()}),
              EXIT_SUCCESS);
    EXPECT_NE(callStrip({"-o", OutPath.c_str(), InPath.c_str(), "extra-arg"}),
              EXIT_SUCCESS);
    EXPECT_NE(
        callStrip({"--no-such-flag", "-o", OutPath.c_str(), InPath.c_str()}),
        EXIT_SUCCESS);
    // The output is the file of the option, not a second argument.
    EXPECT_NE(callStrip({InPath.c_str(), OutPath.c_str()}), EXIT_SUCCESS);

    // A file of another format, and a module with a truncated section.
    std::string ElfPath =
        writeWasmToFile(NotWasmBytes.data(), NotWasmBytes.size(), "elf.wasm");
    EXPECT_NE(callStrip({"-o", OutPath.c_str(), ElfPath.c_str()}),
              EXIT_SUCCESS);
    std::filesystem::remove(ElfPath);
    std::string TruncatedPath = writeWasmToFile(
        TruncatedWasm.data(), TruncatedWasm.size(), "trunc.wasm");
    EXPECT_NE(callStrip({"-o", OutPath.c_str(), TruncatedPath.c_str()}),
              EXIT_SUCCESS);
    std::filesystem::remove(TruncatedPath);

    std::string NoDirPath = TestDataPath + "/no_such_dir/strip_out.wasm";
    EXPECT_NE(callStrip({"-o", NoDirPath.c_str(), InPath.c_str()}),
              EXIT_SUCCESS);
  }

  // Default sections.
  {
    EXPECT_EQ(callStrip({"-o", OutPath.c_str(), InPath.c_str()}), EXIT_SUCCESS);
    EXPECT_EQ(readFile(OutPath),
              Input.substr(0, 8) + Input.substr(17, 48) + Input.substr(79));

    // A module without custom sections keeps its bytes.
    EXPECT_EQ(
        callStrip({"--output", OutPath.c_str(), sectionsTestPath().c_str()}),
        EXIT_SUCCESS);
    EXPECT_EQ(readFile(OutPath),
              std::string(SectionsTestWasm.begin(), SectionsTestWasm.end()));
  }

  // All flag.
  {
    EXPECT_EQ(callStrip({"--all", "-o", OutPath.c_str(), InPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(readFile(OutPath),
              Input.substr(0, 8) + Input.substr(17, 6) + Input.substr(35, 10));
  }

  // Delete flag.
  {
    EXPECT_EQ(callStrip({"--delete", "producers", "-o", OutPath.c_str(),
                         InPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(readFile(OutPath), Input.substr(0, 65) + Input.substr(79));
    EXPECT_EQ(callStrip({"--delete", "first", "--delete", "name", "-o",
                         OutPath.c_str(), InPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(readFile(OutPath), Input.substr(0, 8) + Input.substr(17, 62));
    EXPECT_EQ(callStrip({"--delete", "absent", "-o", OutPath.c_str(),
                         InPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(readFile(OutPath), Input);
  }

  // AOT section.
  {
    // (module) with the custom section "wasmedge" of one byte.
    std::array<uint8_t, 20> AOTWasm{0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00,
                                    0x00, 0x00, 0x0a, 0x08, 0x77, 0x61, 0x73,
                                    0x6d, 0x65, 0x64, 0x67, 0x65, 0x78};
    std::string AOTPath =
        writeWasmToFile(AOTWasm.data(), AOTWasm.size(), "strip_aot.wasm");
    EXPECT_EQ(callStrip({"-o", OutPath.c_str(), AOTPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(readFile(OutPath), std::string(AOTWasm.begin(), AOTWasm.end()));
    EXPECT_EQ(callStrip({"--all", "-o", OutPath.c_str(), AOTPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(readFile(OutPath),
              std::string(MinimalWasm.begin(), MinimalWasm.end()));
    std::filesystem::remove(AOTPath);
  }
  std::filesystem::remove(InPath);
  std::filesystem::remove(OutPath);
}

TEST(DriverToolTest, Wast) {
  // Test the wast subcommand.
  //
  //   1.  Error handling.
  //   2.  Passing script.
  //   3.  Failing scripts.
  //   4.  Script list.
  //   5.  Script directory.
  //   6.  Proposal flags.
  //   7.  Run mode flag.
  //   8.  Limit flags.
  //   9.  Forbidden plugin flag.
  //   10. Keep going flag.
  //   11. Run flag.
  //   12. Instance lifetime.
  //   13. Thread nesting.
  //   14. Shared modules of a thread.

  const std::string OutDir = TestDataPath + "/wast_run_out";
  std::error_code Error;
  std::filesystem::remove_all(OutDir, Error);
  // A script with a module, the assertions, and the registered modules.
  const std::string PassPath = writeTextToFile(
      "(module $m\n"
      "  (func (export \"add\") (param i32 i32) (result i32)\n"
      "    (i32.add (local.get 0) (local.get 1)))\n"
      "  (func (export \"trap\") unreachable))\n"
      "(assert_return (invoke \"add\" (i32.const 1) (i32.const 2))\n"
      "  (i32.const 3))\n"
      "(assert_trap (invoke \"trap\") \"unreachable\")\n"
      "(assert_invalid (module (func (result i32))) \"type mismatch\")\n"
      "(assert_malformed (module quote \"(typo)\") \"unexpected token\")\n"
      "(assert_unlinkable (module (import \"n\" \"f\" (func)))\n"
      "  \"unknown import\")\n"
      "(register \"m\" $m)\n"
      "(module\n"
      "  (import \"m\" \"add\" (func $add (param i32 i32) (result i32)))\n"
      "  (import \"spectest\" \"print_i32\" (func $print (param i32)))\n"
      "  (func (export \"run\") (result i32)\n"
      "    (call $print (i32.const 1))\n"
      "    (call $add (i32.const 3) (i32.const 4))))\n"
      "(assert_return (invoke \"run\") (i32.const 7))\n",
      "wast_pass.wast");
  const std::string FailPath = writeTextToFile(
      "(module (func (export \"one\") (result i32) (i32.const 1)))\n"
      "(assert_return (invoke \"one\") (i32.const 2))\n",
      "wast_fail.wast");

#ifdef WASMEDGE_BUILD_WAT
  // Error handling.
  {
    EXPECT_NE(callWast({}), EXIT_SUCCESS);
    EXPECT_NE(callWast({""}), EXIT_SUCCESS);
    EXPECT_NE(callWast({nonExistPath().c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callWast({"--no-such-flag", PassPath.c_str()}), EXIT_SUCCESS);

    // A script with an unclosed command does not run.
    std::string BadPath = writeTextToFile("(module (func)\n", "unclosed.wast");
    EXPECT_NE(callWast({BadPath.c_str()}), EXIT_SUCCESS);
    std::filesystem::remove(BadPath);

    // The output directory goes with a conversion, and a conversion needs it.
    EXPECT_NE(callWast({"-o", OutDir.c_str(), PassPath.c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callWast({"--to-wat", PassPath.c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callWast({"--to-json", PassPath.c_str()}), EXIT_SUCCESS);
  }

  // Passing script.
  EXPECT_EQ(callWast({PassPath.c_str()}), EXIT_SUCCESS);

  // Failing scripts.
  {
    EXPECT_NE(callWast({FailPath.c_str()}), EXIT_SUCCESS);

    // An assertion takes the error of its phase only.
    std::string PhasePath =
        writeTextToFile("(assert_trap (module (import \"n\" \"f\" (func))) "
                        "\"unknown import\")\n",
                        "wast_phase.wast");
    EXPECT_NE(callWast({PhasePath.c_str()}), EXIT_SUCCESS);
    std::filesystem::remove(PhasePath);
  }

  // Script list.
  {
    EXPECT_EQ(callWast({PassPath.c_str(), PassPath.c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callWast({PassPath.c_str(), FailPath.c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callWast({FailPath.c_str(), PassPath.c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callWast({nonExistPath().c_str(), PassPath.c_str()}),
              EXIT_SUCCESS);
  }

  // Script directory.
  {
    // A directory gives the scripts under it and no other file, and a
    // directory without a script is an error.
    const std::string InDir = TestDataPath + "/wast_run_in";
    std::filesystem::remove_all(InDir, Error);
    std::filesystem::create_directories(InDir + "/sub");
    EXPECT_NE(callWast({InDir.c_str()}), EXIT_SUCCESS);
    std::filesystem::copy_file(PassPath, InDir + "/pass.wast");
    std::filesystem::copy_file(PassPath, InDir + "/sub/pass.wast");
    writeTextToFile("(typo)\n", "wast_run_in/sub/skipped.txt");
    EXPECT_EQ(callWast({InDir.c_str()}), EXIT_SUCCESS);
    EXPECT_EQ(callWast({InDir.c_str(), PassPath.c_str()}), EXIT_SUCCESS);
    std::filesystem::copy_file(FailPath, InDir + "/sub/fail.wast");
    EXPECT_NE(callWast({InDir.c_str()}), EXIT_SUCCESS);
    std::filesystem::remove_all(InDir, Error);
  }

  // Proposal flags.
  {
    std::string WidePath = writeTextToFile(
        "(module (func (export \"wide\") (param i64 i64 i64 i64) "
        "(result i64 i64) (i64.add128 (local.get 0) (local.get 1) "
        "(local.get 2) (local.get 3))))\n"
        "(assert_return (invoke \"wide\" (i64.const 1) (i64.const 0) "
        "(i64.const 2) (i64.const 0)) (i64.const 3) (i64.const 0))\n",
        "wast_wide.wast");
    EXPECT_NE(callWast({WidePath.c_str()}), EXIT_SUCCESS);
    EXPECT_EQ(callWast({"--enable-wide-arithmetic", WidePath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(callWast({"--enable-all", WidePath.c_str()}), EXIT_SUCCESS);
    EXPECT_EQ(callWast({"--wasm-1", PassPath.c_str()}), EXIT_SUCCESS);
    std::filesystem::remove(WidePath);
  }

  // Run mode flag.
  {
    EXPECT_EQ(callWast({"--run-mode", "interpreter", PassPath.c_str()}),
              EXIT_SUCCESS);
#ifdef WASMEDGE_USE_LLVM
    EXPECT_EQ(callWast({"--run-mode", "jit", PassPath.c_str()}), EXIT_SUCCESS);
    EXPECT_EQ(callWast({"--run-mode=lazyjit", PassPath.c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callWast({"--run-mode", "jit", FailPath.c_str()}), EXIT_SUCCESS);
#else
    // A build without LLVM has no compiler to run the scripts with.
    EXPECT_NE(callWast({"--run-mode", "jit", PassPath.c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callWast({"--run-mode=lazyjit", PassPath.c_str()}), EXIT_SUCCESS);
#endif
    // A script has no compiled module for the AOT mode.
    EXPECT_NE(callWast({"--run-mode", "aot", PassPath.c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callWast({"--run-mode", "jti", PassPath.c_str()}), EXIT_SUCCESS);
  }

  // Limit flags.
  {
    // The growth of a memory or of a table over its limit gives -1.
    std::string GrowPath = writeTextToFile(
        "(module (memory 1) (table 1 funcref)\n"
        "  (func (export \"mem\") (result i32) (memory.grow (i32.const 1)))\n"
        "  (func (export \"tab\") (result i32)\n"
        "    (table.grow (ref.null func) (i32.const 1))))\n"
        "(assert_return (invoke \"mem\") (i32.const 1))\n"
        "(assert_return (invoke \"tab\") (i32.const 1))\n",
        "wast_grow.wast");
    EXPECT_EQ(callWast({GrowPath.c_str()}), EXIT_SUCCESS);
    EXPECT_EQ(callWast({"--memory-page-limit", "2", "--table-size-limit", "2",
                        GrowPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_NE(callWast({"--memory-page-limit", "1", GrowPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_NE(callWast({"--table-size-limit", "1", GrowPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(callWast({"--stack-size-limit", "1048576", PassPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_NE(callWast({"--memory-page-limit=-1", PassPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_NE(callWast({"--table-size-limit=-1", PassPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_NE(callWast({"--stack-size-limit=-1", PassPath.c_str()}),
              EXIT_SUCCESS);
    // The modules of the script have at most 2 parameters, which the loader
    // counts, and at most 3 functions, which the validator counts.
    EXPECT_EQ(callWast({"--module-limit", "func-param-count=2,func-count=3",
                        PassPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_NE(
        callWast({"--module-limit", "func-param-count=1", PassPath.c_str()}),
        EXIT_SUCCESS);
    EXPECT_NE(callWast({"--module-limit", "func-count=2", PassPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_NE(callWast({"--module-limit", "no-such-limit=1", PassPath.c_str()}),
              EXIT_SUCCESS);
    std::filesystem::remove(GrowPath);
  }

  // Forbidden plugin flag.
  {
    EXPECT_EQ(callWast({"--forbidden-plugin", "someplugin", PassPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(callUniToolAll({"--forbidden-plugin", "someplugin", "wast",
                              PassPath.c_str()}),
              EXIT_SUCCESS);
  }

  // Keep going flag.
  {
    // A script that does not parse is skipped, and a failed script still
    // fails.
    std::string BadPath = writeTextToFile("(module (func)\n", "unclosed.wast");
    EXPECT_NE(callWast({BadPath.c_str(), PassPath.c_str()}), EXIT_SUCCESS);
    EXPECT_EQ(callWast({"--keep-going", BadPath.c_str(), PassPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_NE(callWast({"--keep-going", BadPath.c_str(), FailPath.c_str()}),
              EXIT_SUCCESS);
    std::filesystem::remove(BadPath);
  }

  // Run flag.
  {
    EXPECT_EQ(callWast({"--run", PassPath.c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callWast({"--run", FailPath.c_str()}), EXIT_SUCCESS);

    // A conversion alone does not run the script, and the flag runs it too.
    EXPECT_EQ(callWast({"--to-wat", "-o", OutDir.c_str(), FailPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_TRUE(std::filesystem::exists(OutDir + "/wast_fail-000.wat"));
    std::filesystem::remove_all(OutDir, Error);
    EXPECT_NE(
        callWast({"--run", "--to-wat", "-o", OutDir.c_str(), FailPath.c_str()}),
        EXIT_SUCCESS);
    EXPECT_TRUE(std::filesystem::exists(OutDir + "/wast_fail-000.wat"));
  }

  // Instance lifetime.
  {
    // A table keeps the function of an anonymous module after the next
    // module.
    std::string TablePath = writeTextToFile(
        "(module $t\n"
        "  (type $f (func (result i32)))\n"
        "  (table (export \"tab\") 2 funcref)\n"
        "  (func (export \"call\") (param i32) (result i32)\n"
        "    (call_indirect (type $f) (local.get 0))))\n"
        "(register \"t\" $t)\n"
        "(module\n"
        "  (import \"t\" \"tab\" (table 2 funcref))\n"
        "  (func $f (result i32) (i32.const 42))\n"
        "  (elem (i32.const 0) func $f))\n"
        "(module)\n"
        "(assert_return (invoke $t \"call\" (i32.const 0)) (i32.const 42))\n",
        "wast_table.wast");
    EXPECT_EQ(callWast({TablePath.c_str()}), EXIT_SUCCESS);
    std::filesystem::remove(TablePath);
  }

  // Thread nesting.
  {
    // A script nests at most 100 thread commands, and a deeper one is an
    // error of the script and not a stack overflow.
    auto NestThreads = [](uint32_t Depth) {
      std::string Text;
      for (uint32_t I = 0; I < Depth; ++I) {
        Text += "(thread $t ";
      }
      Text += "(module)";
      Text.append(Depth, ')');
      return Text + "\n";
    };
    std::string DeepPath =
        writeTextToFile(NestThreads(100), "wast_thread_deep.wast");
    std::string TooDeepPath =
        writeTextToFile(NestThreads(101), "wast_thread_too_deep.wast");
    std::string HugePath =
        writeTextToFile(NestThreads(10000), "wast_thread_huge.wast");
    EXPECT_EQ(callWast({"--to-wat", "-o", OutDir.c_str(), DeepPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_NE(callWast({"--to-wat", "-o", OutDir.c_str(), TooDeepPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_NE(callWast({TooDeepPath.c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callWast({"--to-json", "-o", OutDir.c_str(), HugePath.c_str()}),
              EXIT_SUCCESS);
    std::filesystem::remove(DeepPath);
    std::filesystem::remove(TooDeepPath);
    std::filesystem::remove(HugePath);
    std::filesystem::remove_all(OutDir, Error);
  }

  // Shared modules of a thread.
  {
    // A thread gets only the shared memories of a shared module: the other
    // exports of the module do not link in the thread.
    std::string SharedPath = writeTextToFile(
        "(module $m\n"
        "  (memory (export \"shared\") 1 1 shared)\n"
        "  (memory (export \"plain\") 1)\n"
        "  (table (export \"tab\") 1 funcref)\n"
        "  (global (export \"glob\") (mut i32) (i32.const 0))\n"
        "  (func (export \"func\"))\n"
        "  (func (export \"load\") (result i32) (i32.load (i32.const 0))))\n"
        "(thread $th (shared (module $m))\n"
        "  (register \"m\" $m)\n"
        "  (module\n"
        "    (memory (import \"m\" \"shared\") 1 1 shared)\n"
        "    (func (export \"store\")\n"
        "      (i32.store (i32.const 0) (i32.const 42))))\n"
        "  (invoke \"store\")\n"
        "  (assert_unlinkable (module (import \"m\" \"plain\" (memory 1)))\n"
        "    \"unknown import\")\n"
        "  (assert_unlinkable\n"
        "    (module (import \"m\" \"tab\" (table 1 funcref)))\n"
        "    \"unknown import\")\n"
        "  (assert_unlinkable\n"
        "    (module (import \"m\" \"glob\" (global (mut i32))))\n"
        "    \"unknown import\")\n"
        "  (assert_unlinkable (module (import \"m\" \"func\" (func)))\n"
        "    \"unknown import\"))\n"
        "(wait $th)\n"
        "(assert_return (invoke $m \"load\") (i32.const 42))\n",
        "wast_shared.wast");
    EXPECT_EQ(callWast({"--enable-threads", SharedPath.c_str()}), EXIT_SUCCESS);
    std::filesystem::remove(SharedPath);
  }
#else
  // A build without the WAT loader cannot read a script.
  EXPECT_NE(callWast({PassPath.c_str()}), EXIT_SUCCESS);
#endif
  std::filesystem::remove(PassPath);
  std::filesystem::remove(FailPath);
  std::filesystem::remove_all(OutDir, Error);
}

TEST(DriverToolTest, WastToJson) {
  // Test the JSON conversion of the wast subcommand.
  //
  //   1.  Error handling.
  //   2.  Commands and module files.
  //   3.  Values.
  //   4.  Threads and module instances.
  //   5.  Commands without a JSON form.
  //   6.  Script directory.

  const std::string InDir = TestDataPath + "/json_in";
  const std::string OutDir = TestDataPath + "/json_out";
  std::error_code Error;
  std::filesystem::remove_all(InDir, Error);
  std::filesystem::remove_all(OutDir, Error);
  std::filesystem::create_directories(InDir + "/sub");
  // The text module is the one of the provider module.
  const std::string ScriptText =
      "(module $m\n"
      "  (type (;0;) (func (param i32 i32) (result i32)))\n"
      "  (export \"add\" (func 0))\n"
      "  (func (;0;) (type 0) (param i32 i32) (result i32)\n"
      "    local.get 0\n"
      "    local.get 1\n"
      "    i32.add))\n"
      "(register \"m\" $m)\n"
      "(assert_return (invoke $m \"add\" (i32.const 1) (i32.const -1))\n"
      "  (i32.const 0))\n"
      "(assert_trap (invoke \"add\" (i32.const 0) (i32.const 0)) \"a\\\"b\")\n"
      "(assert_malformed (module quote \"(typo)\") \"unexpected token\")\n"
      "(assert_invalid (module (func (result i32))) \"type mismatch\")\n"
      "(assert_invalid (module quote \"(func (result i32))\") \"mismatch\")\n"
      "(assert_trap (module (func unreachable) (start 0)) \"unreachable\")\n"
      "(module binary \"\\00asm\\01\\00\\00\\00\")\n"
      "(invoke \"add\" (i32.const 1) (i32.const 2))\n"
      "(get $m \"g\")\n";
  const std::string ScriptPath =
      writeTextToFile(ScriptText, "json_in/unit.wast");

#ifdef WASMEDGE_BUILD_WAT
  // Error handling.
  {
    EXPECT_NE(callWast({"--to-json"}), EXIT_SUCCESS);
    EXPECT_NE(callWast({"--to-json", ScriptPath.c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callWast({"--to-json", "-o", OutDir.c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callWast({"--to-json", "-o", "", ScriptPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_NE(callWast({"--to-json", "-o", OutDir.c_str(), ""}), EXIT_SUCCESS);
    EXPECT_NE(
        callWast({"--to-json", "-o", OutDir.c_str(), nonExistPath().c_str()}),
        EXIT_SUCCESS);

    std::string BadPath = writeTextToFile("(module (func)\n", "unclosed.wast");
    EXPECT_NE(callWast({"--to-json", "-o", OutDir.c_str(), BadPath.c_str()}),
              EXIT_SUCCESS);
    std::filesystem::remove(BadPath);

    // The output directory cannot be a file, and the file keeps its content.
    EXPECT_NE(
        callWast({"--to-json", "-o", ScriptPath.c_str(), ScriptPath.c_str()}),
        EXIT_SUCCESS);
    EXPECT_EQ(readFile(ScriptPath), ScriptText);
  }

  // Commands and module files.
  {
    EXPECT_EQ(callWast({"--to-json", "-o", OutDir.c_str(), ScriptPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(readFile(OutDir + "/unit.json"),
              "{\"source_filename\": \"unit.wast\",\n"
              " \"commands\": [\n"
              "  {\"type\": \"module\", \"line\": 1, \"name\": \"$m\", "
              "\"filename\": \"unit.0.wasm\", \"module_type\": \"binary\"},\n"
              "  {\"type\": \"register\", \"line\": 8, \"name\": \"$m\", "
              "\"as\": \"m\"},\n"
              "  {\"type\": \"assert_return\", \"line\": 9, \"action\": "
              "{\"type\": \"invoke\", \"module\": \"$m\", \"field\": \"add\", "
              "\"args\": [{\"type\": \"i32\", \"value\": \"1\"}, "
              "{\"type\": \"i32\", \"value\": \"4294967295\"}]}, "
              "\"expected\": [{\"type\": \"i32\", \"value\": \"0\"}]},\n"
              "  {\"type\": \"assert_trap\", \"line\": 11, \"action\": "
              "{\"type\": \"invoke\", \"field\": \"add\", "
              "\"args\": [{\"type\": \"i32\", \"value\": \"0\"}, "
              "{\"type\": \"i32\", \"value\": \"0\"}]}, "
              "\"text\": \"a\\\"b\"},\n"
              "  {\"type\": \"assert_malformed\", \"line\": 12, "
              "\"filename\": \"unit.1.wat\", \"module_type\": \"text\", "
              "\"text\": \"unexpected token\"},\n"
              "  {\"type\": \"assert_invalid\", \"line\": 13, "
              "\"filename\": \"unit.2.wasm\", \"module_type\": \"binary\", "
              "\"text\": \"type mismatch\"},\n"
              "  {\"type\": \"assert_invalid\", \"line\": 14, "
              "\"filename\": \"unit.3.wat\", \"module_type\": \"text\", "
              "\"text\": \"mismatch\"},\n"
              "  {\"type\": \"assert_uninstantiable\", \"line\": 15, "
              "\"filename\": \"unit.4.wasm\", \"module_type\": \"binary\", "
              "\"text\": \"unreachable\"},\n"
              "  {\"type\": \"module\", \"line\": 16, "
              "\"filename\": \"unit.5.wasm\", \"module_type\": \"binary\"},\n"
              "  {\"type\": \"action\", \"line\": 17, \"action\": "
              "{\"type\": \"invoke\", \"field\": \"add\", "
              "\"args\": [{\"type\": \"i32\", \"value\": \"1\"}, "
              "{\"type\": \"i32\", \"value\": \"2\"}]}},\n"
              "  {\"type\": \"action\", \"line\": 18, \"action\": "
              "{\"type\": \"get\", \"module\": \"$m\", \"field\": \"g\"}}]}\n");

    // A text module is a binary, also the invalid one of an assertion. The
    // text of an assert_malformed and a quoted text of an assert_invalid stay.
    EXPECT_EQ(readFile(OutDir + "/unit.0.wasm"),
              std::string(ProviderWasm.begin(), ProviderWasm.end()));
    EXPECT_EQ(readFile(OutDir + "/unit.1.wat"), "(typo)");
    EXPECT_TRUE(std::filesystem::exists(OutDir + "/unit.2.wasm"));
    EXPECT_EQ(readFile(OutDir + "/unit.3.wat"), "(func (result i32))");
    EXPECT_TRUE(std::filesystem::exists(OutDir + "/unit.4.wasm"));
    EXPECT_EQ(readFile(OutDir + "/unit.5.wasm"),
              std::string(MinimalWasm.begin(), MinimalWasm.end()));
    EXPECT_FALSE(std::filesystem::exists(OutDir + "/unit.6.wasm"));
  }

  // Values.
  {
    std::string ValuePath = writeTextToFile(
        "(assert_return (invoke \"f\" (i64.const -1) (f32.const 1) "
        "(f64.const -0) (v128.const i16x8 1 2 3 4 5 6 7 -1) (ref.null func) "
        "(ref.extern 7) (ref.host 8) (ref.null extern))\n"
        "  (f32.const nan:canonical) (f64.const nan:arithmetic)\n"
        "  (v128.const f64x2 nan:canonical 1) (v128.const i8x16 1 2 3 4 5 6 "
        "7 8 9 10 11 12 13 14 15 255)\n"
        "  (ref.null) (ref) (ref.func) (ref.extern 3) (ref.null any) "
        "(ref.struct))\n"
        "(assert_return (invoke \"g\") (either (i32.const 1) (i32.const 2)))\n",
        "json_in/value.wast");
    EXPECT_EQ(callWast({"--to-json", "-o", OutDir.c_str(), ValuePath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(readFile(OutDir + "/value.json"),
              "{\"source_filename\": \"value.wast\",\n"
              " \"commands\": [\n"
              "  {\"type\": \"assert_return\", \"line\": 1, \"action\": "
              "{\"type\": \"invoke\", \"field\": \"f\", \"args\": ["
              "{\"type\": \"i64\", \"value\": \"18446744073709551615\"}, "
              "{\"type\": \"f32\", \"value\": \"1065353216\"}, "
              "{\"type\": \"f64\", \"value\": \"9223372036854775808\"}, "
              "{\"type\": \"v128\", \"lane_type\": \"i16\", "
              "\"value\": [\"1\", \"2\", \"3\", \"4\", \"5\", \"6\", \"7\", "
              "\"65535\"]}, "
              "{\"type\": \"funcref\", \"value\": \"null\"}, "
              "{\"type\": \"externref\", \"value\": \"7\"}, "
              "{\"type\": \"anyref\", \"value\": \"8\"}, "
              "{\"type\": \"externref\", \"value\": \"null\"}]}, "
              "\"expected\": ["
              "{\"type\": \"f32\", \"value\": \"nan:canonical\"}, "
              "{\"type\": \"f64\", \"value\": \"nan:arithmetic\"}, "
              "{\"type\": \"v128\", \"lane_type\": \"f64\", "
              "\"value\": [\"nan:canonical\", \"4607182418800017408\"]}, "
              "{\"type\": \"v128\", \"lane_type\": \"i8\", "
              "\"value\": [\"1\", \"2\", \"3\", \"4\", \"5\", \"6\", \"7\", "
              "\"8\", \"9\", \"10\", \"11\", \"12\", \"13\", \"14\", \"15\", "
              "\"255\"]}, "
              "{\"type\": \"ref\", \"value\": \"null\"}, "
              "{\"type\": \"ref\"}, "
              "{\"type\": \"funcref\"}, "
              "{\"type\": \"externref\", \"value\": \"3\"}, "
              "{\"type\": \"anyref\", \"value\": \"null\"}, "
              "{\"type\": \"structref\"}]},\n"
              "  {\"type\": \"assert_return\", \"line\": 5, \"action\": "
              "{\"type\": \"invoke\", \"field\": \"g\", \"args\": []}, "
              "\"either\": [{\"type\": \"i32\", \"value\": \"1\"}, "
              "{\"type\": \"i32\", \"value\": \"2\"}]}]}\n");
    std::filesystem::remove(ValuePath);
  }

  // Threads and module instances.
  {
    std::string ThreadPath = writeTextToFile(
        "(module definition $d (memory 1))\n"
        "(module instance $i $d)\n"
        "(thread $t (shared (module $i))\n"
        "  (register \"i\" $i)\n"
        "  (assert_exception (invoke \"f\")))\n"
        "(wait $t)\n"
        "(assert_exhaustion (invoke \"f\") \"call stack exhausted\")\n",
        "json_in/thread.wast");
    EXPECT_EQ(callWast({"--to-json", "-o", OutDir.c_str(), ThreadPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(readFile(OutDir + "/thread.json"),
              "{\"source_filename\": \"thread.wast\",\n"
              " \"commands\": [\n"
              "  {\"type\": \"module_definition\", \"line\": 1, "
              "\"name\": \"$d\", \"filename\": \"thread.0.wasm\", "
              "\"module_type\": \"binary\"},\n"
              "  {\"type\": \"module_instance\", \"line\": 2, "
              "\"name\": \"$i\", \"definition\": \"$d\"},\n"
              "  {\"type\": \"thread\", \"line\": 3, \"name\": \"$t\", "
              "\"shared\": [{\"module\": \"$i\"}], \"commands\": ["
              "{\"type\": \"register\", \"line\": 4, \"name\": \"$i\", "
              "\"as\": \"i\"}, "
              "{\"type\": \"assert_exception\", \"line\": 5, \"action\": "
              "{\"type\": \"invoke\", \"field\": \"f\", \"args\": []}}]},\n"
              "  {\"type\": \"wait\", \"line\": 6, \"thread\": \"$t\"},\n"
              "  {\"type\": \"assert_exhaustion\", \"line\": 7, \"action\": "
              "{\"type\": \"invoke\", \"field\": \"f\", \"args\": []}, "
              "\"text\": \"call stack exhausted\"}]}\n");
    std::filesystem::remove(ThreadPath);
  }

  // Commands without a JSON form.
  {
    std::string EitherPath =
        writeTextToFile("(assert_return (invoke \"f\") (i32.const 0) "
                        "(either (i32.const 1) (i32.const 2)))\n",
                        "json_in/either.wast");
    EXPECT_NE(callWast({"--to-json", "-o", OutDir.c_str(), EitherPath.c_str()}),
              EXIT_SUCCESS);
    std::filesystem::remove(EitherPath);

    std::string InstancePath = writeTextToFile(
        "(module definition $d (import \"n\" \"f\" (func)))\n"
        "(assert_unlinkable (module instance $d) \"unknown import\")\n",
        "json_in/instance.wast");
    EXPECT_NE(
        callWast({"--to-json", "-o", OutDir.c_str(), InstancePath.c_str()}),
        EXIT_SUCCESS);
    std::filesystem::remove(InstancePath);

    // A text module that has no binary form is an error, and not a text file.
    for (const auto *Text :
         {"(module (func i32.cons))\n",
          "(assert_invalid (module (func i32.cons)) \"x\")\n",
          "(assert_trap (module (func i32.cons)) \"x\")\n"}) {
      std::string TextPath = writeTextToFile(Text, "json_in/text.wast");
      EXPECT_NE(callWast({"--to-json", "-o", OutDir.c_str(), TextPath.c_str()}),
                EXIT_SUCCESS);
      std::filesystem::remove(TextPath);
    }
  }

  // Script directory.
  {
    // The files of a script keep the path of the script under the directory.
    const std::string SubPath =
        writeTextToFile("(module (memory 1))\n", "json_in/sub/unit.wast");
    std::filesystem::remove_all(OutDir, Error);
    EXPECT_EQ(callWast({"--to-json", "-o", OutDir.c_str(), InDir.c_str()}),
              EXIT_SUCCESS);
    EXPECT_TRUE(std::filesystem::exists(OutDir + "/unit.json"));
    EXPECT_TRUE(std::filesystem::exists(OutDir + "/unit.0.wasm"));
    EXPECT_EQ(
        readFile(OutDir + "/sub/unit.json"),
        "{\"source_filename\": \"unit.wast\",\n"
        " \"commands\": [\n"
        "  {\"type\": \"module\", \"line\": 1, "
        "\"filename\": \"unit.0.wasm\", \"module_type\": \"binary\"}]}\n");
    EXPECT_TRUE(std::filesystem::exists(OutDir + "/sub/unit.0.wasm"));

    // Two scripts of one name do not write to one directory.
    EXPECT_NE(callWast({"--to-json", "-o", OutDir.c_str(), ScriptPath.c_str(),
                        SubPath.c_str()}),
              EXIT_SUCCESS);
  }
#else
  // A build without the WAT loader cannot read a script.
  EXPECT_NE(callWast({"--to-json", "-o", OutDir.c_str(), ScriptPath.c_str()}),
            EXIT_SUCCESS);
#endif
  std::filesystem::remove_all(InDir, Error);
  std::filesystem::remove_all(OutDir, Error);
}

TEST(DriverToolTest, WastToWat) {
  // Test the text module extraction of the wast subcommand.
  //
  //   1.  Error handling.
  //   2.  Script file.
  //   3.  Script directory.
  //   4.  Keep going flag.

  const std::string InDir = TestDataPath + "/wast_in";
  const std::string OutDir = TestDataPath + "/wast_out";
  std::error_code Error;
  std::filesystem::remove_all(InDir, Error);
  std::filesystem::remove_all(OutDir, Error);
  std::filesystem::create_directories(InDir + "/sub");
  // A text module, a quoted module, and a binary module, which has no text.
  const std::string ScriptPath = writeTextToFile(
      "(module $m (func (export \"f\")))\n"
      "(assert_malformed (module quote \"(func\" \" $f)\") \"msg\")\n"
      "(module binary \"\\00asm\\01\\00\\00\\00\")\n",
      "wast_in/unit.wast");
  const std::string SubPath =
      writeTextToFile("(module (memory 1))\n", "wast_in/sub/unit.wast");
  writeTextToFile("(module)\n", "wast_in/sub/skipped.txt");

#ifdef WASMEDGE_BUILD_WAT
  // Error handling.
  {
    EXPECT_NE(callWast({"--to-wat"}), EXIT_SUCCESS);
    EXPECT_NE(callWast({"--to-wat", InDir.c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callWast({"--to-wat", "-o", OutDir.c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callWast({"--to-wat", "-o", "", InDir.c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callWast({"--to-wat", "-o", OutDir.c_str(), ""}), EXIT_SUCCESS);
    EXPECT_NE(
        callWast({"--to-wat", "-o", OutDir.c_str(), nonExistPath().c_str()}),
        EXIT_SUCCESS);
    EXPECT_NE(callWast({"--no-such-flag", "--to-wat", "-o", OutDir.c_str(),
                        InDir.c_str()}),
              EXIT_SUCCESS);
    // The output directory cannot be under a file.
    EXPECT_NE(callWast({"--to-wat", "-o", (ScriptPath + "/out").c_str(),
                        ScriptPath.c_str()}),
              EXIT_SUCCESS);
  }

  // Script file.
  {
    EXPECT_EQ(callWast({"--to-wat", "-o", OutDir.c_str(), ScriptPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(readFile(OutDir + "/unit-000.wat"),
              "(module $m (func (export \"f\")))");
    EXPECT_EQ(readFile(OutDir + "/unit-001.wat"), "(func $f)");
    EXPECT_FALSE(std::filesystem::exists(OutDir + "/unit-002.wat"));
    std::filesystem::remove_all(OutDir, Error);

    // Two scripts of one name do not write to one directory.
    EXPECT_NE(callWast({"--to-wat", "-o", OutDir.c_str(), ScriptPath.c_str(),
                        SubPath.c_str()}),
              EXIT_SUCCESS);
    std::filesystem::remove_all(OutDir, Error);
  }

  // Script directory.
  {
    // A link to a script out of the directory writes at the place of the
    // link. The link is absent where the system does not permit it.
    const std::string LinkedPath =
        writeTextToFile("(module (table 1 funcref))\n", "linked.wast");
    std::error_code LinkError;
    std::filesystem::create_symlink(std::filesystem::absolute(LinkedPath),
                                    InDir + "/sub/link.wast", LinkError);

    EXPECT_EQ(callWast({"--to-wat", "-o", OutDir.c_str(), InDir.c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(readFile(OutDir + "/unit-000.wat"),
              "(module $m (func (export \"f\")))");
    EXPECT_EQ(readFile(OutDir + "/unit-001.wat"), "(func $f)");
    EXPECT_EQ(readFile(OutDir + "/sub/unit-000.wat"), "(module (memory 1))");
    EXPECT_FALSE(std::filesystem::exists(OutDir + "/sub/skipped-000.wat"));
    if (!LinkError) {
      EXPECT_EQ(readFile(OutDir + "/sub/link-000.wat"),
                "(module (table 1 funcref))");
    }
    EXPECT_FALSE(std::filesystem::exists(TestDataPath + "/linked-000.wat"));
    std::filesystem::remove(InDir + "/sub/link.wast", Error);
    std::filesystem::remove_all(OutDir, Error);

    // A directory and a script out of it, in one run.
    EXPECT_EQ(callWast({"--to-wat", "-o", OutDir.c_str(), InDir.c_str(),
                        LinkedPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_TRUE(std::filesystem::exists(OutDir + "/sub/unit-000.wat"));
    EXPECT_EQ(readFile(OutDir + "/linked-000.wat"),
              "(module (table 1 funcref))");
    std::filesystem::remove(LinkedPath, Error);
    std::filesystem::remove_all(OutDir, Error);
  }

  // Keep going flag.
  {
    const std::string BadPath =
        writeTextToFile("(module (func)\n", "wast_in/sub/unclosed.wast");
    EXPECT_NE(callWast({"--to-wat", "-o", OutDir.c_str(), BadPath.c_str()}),
              EXIT_SUCCESS);
    EXPECT_EQ(callWast({"--keep-going", "--to-wat", "-o", OutDir.c_str(),
                        BadPath.c_str()}),
              EXIT_SUCCESS);

    // The other scripts of the directory still give their modules.
    EXPECT_NE(callWast({"--to-wat", "-o", OutDir.c_str(), InDir.c_str()}),
              EXIT_SUCCESS);
    EXPECT_TRUE(std::filesystem::exists(OutDir + "/sub/unit-000.wat"));
    std::filesystem::remove_all(OutDir, Error);
    EXPECT_EQ(callWast({"--keep-going", "--to-wat", "-o", OutDir.c_str(),
                        InDir.c_str()}),
              EXIT_SUCCESS);
    EXPECT_TRUE(std::filesystem::exists(OutDir + "/unit-000.wat"));
    EXPECT_TRUE(std::filesystem::exists(OutDir + "/sub/unit-000.wat"));
    EXPECT_FALSE(std::filesystem::exists(OutDir + "/sub/unclosed-000.wat"));
  }
#else
  // A build without the WAT loader cannot read a script.
  EXPECT_NE(callWast({"--to-wat", "-o", OutDir.c_str(), InDir.c_str()}),
            EXIT_SUCCESS);
#endif
  std::filesystem::remove_all(InDir, Error);
  std::filesystem::remove_all(OutDir, Error);
}

TEST(DriverToolTest, Validate) {
  // Test the validate subcommand.
  //
  //   1.  Error handling.
  //   2.  Valid and invalid modules.
  //   3.  Components.
  //   4.  Disable proposal flags.
  //   5.  Proposal dependencies.
  //   6.  Enable proposal flags.
  //   7.  Wasm standard flags.
  //   8.  Combined flags.
  //   9.  Forbidden plugin flag.
  //   10. Module limit flags.

  // Error handling.
  {
    EXPECT_NE(callValidate({}), EXIT_SUCCESS);
    EXPECT_NE(callValidate({""}), EXIT_SUCCESS);
    EXPECT_NE(callValidate({nonExistPath().c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callValidate({TestDataPath.c_str()}), EXIT_SUCCESS);

    std::string TruncPath = writeWasmToFile(TruncatedWasm.data(),
                                            TruncatedWasm.size(), "trunc.wasm");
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

  // Valid and invalid modules.
  {
    EXPECT_EQ(callValidate({simplePath().c_str()}), EXIT_SUCCESS);
    EXPECT_EQ(callValidate({invalidPath().c_str()}), EXIT_FAILURE);

    std::string MinPath =
        writeWasmToFile(MinimalWasm.data(), MinimalWasm.size(), "minimal.wasm");
    EXPECT_EQ(callValidate({MinPath.c_str()}), EXIT_SUCCESS);
    std::filesystem::remove(MinPath.c_str());

    EXPECT_EQ(callValidate({parseTestPath().c_str()}), EXIT_SUCCESS);
  }

  // Components.
  {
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
        writeWasmToFile(InvalidComponentWasm.data(),
                        InvalidComponentWasm.size(), "invalid_component.wasm");
    EXPECT_EQ(callValidate({"--enable-component", InvalidPath.c_str()}),
              EXIT_FAILURE);
    std::filesystem::remove(InvalidPath.c_str());
  }

  // Disable proposal flags.
  {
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
    EXPECT_EQ(callValidate({"--disable-function-reference", Path}),
              EXIT_SUCCESS);
    EXPECT_EQ(callValidate({"--disable-exception-handling", Path}),
              EXIT_SUCCESS);

    EXPECT_NE(callValidate({"--disable-import-export-mut-globals", Path}),
              EXIT_SUCCESS);
    EXPECT_NE(callValidate({"--disable-import-export-mut-globals",
                            parseTestPath().c_str()}),
              EXIT_SUCCESS);
  }

  {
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
    const std::array<uint8_t, 25> GCWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01,
        0x05, 0x01, 0x60, 0x01, 0x6e, 0x00, 0x03, 0x02, 0x01,
        0x00, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b};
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
        writeWasmToFile(RefTypesWasm.data(), RefTypesWasm.size(),
                        "dep_ref.wasm"),
        writeWasmToFile(FuncRefWasm.data(), FuncRefWasm.size(),
                        "dep_func.wasm"),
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

  // Enable proposal flags.
  {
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

  // Wasm standard flags.
  {
    std::string PathStr = simplePath();
    const char *Path = PathStr.c_str();

    EXPECT_EQ(callValidate({"--wasm-1", Path}), EXIT_SUCCESS);
    EXPECT_EQ(callValidate({"--wasm-2", Path}), EXIT_SUCCESS);
    EXPECT_EQ(callValidate({"--wasm-3", Path}), EXIT_SUCCESS);
  }

  // Combined flags.
  {
    std::string PathStr = simplePath();
    const char *Path = PathStr.c_str();

    EXPECT_EQ(callValidate({"--disable-simd", "--disable-bulk-memory", Path}),
              EXIT_SUCCESS);
    EXPECT_EQ(callValidate({"--disable-simd", "--enable-threads", Path}),
              EXIT_SUCCESS);
    EXPECT_EQ(callValidate({"--wasm-2", "--disable-simd", Path}), EXIT_SUCCESS);
  }

  // Forbidden plugin flag.
  EXPECT_EQ(
      callValidate({"--forbidden-plugin", "someplugin", simplePath().c_str()}),
      EXIT_SUCCESS);

  // Module limit flags. The module has 127 bytes, 1 type of 2 parameters and 1
  // result, 2 functions of 7 bytes, 1 memory, 1 global, and 4 exports.
  {
    std::string PathStr = simplePath();
    const char *Path = PathStr.c_str();

    // Each limit at the number of the module, then one below it.
    auto Limit = [Path](const char *Item) {
      return callValidate({"--module-limit", Item, Path});
    };
    EXPECT_EQ(Limit("module-size=127"), EXIT_SUCCESS);
    EXPECT_EQ(Limit("module-size=126"), EXIT_FAILURE);
    EXPECT_EQ(Limit("type-count=1"), EXIT_SUCCESS);
    EXPECT_EQ(Limit("type-count=0"), EXIT_FAILURE);
    EXPECT_EQ(Limit("import-count=0"), EXIT_SUCCESS);
    EXPECT_EQ(Limit("func-count=2"), EXIT_SUCCESS);
    EXPECT_EQ(Limit("func-count=1"), EXIT_FAILURE);
    EXPECT_EQ(Limit("table-count=0"), EXIT_SUCCESS);
    EXPECT_EQ(Limit("memory-count=1"), EXIT_SUCCESS);
    EXPECT_EQ(Limit("memory-count=0"), EXIT_FAILURE);
    EXPECT_EQ(Limit("global-count=1"), EXIT_SUCCESS);
    EXPECT_EQ(Limit("global-count=0"), EXIT_FAILURE);
    EXPECT_EQ(Limit("tag-count=0"), EXIT_SUCCESS);
    EXPECT_EQ(Limit("export-count=4"), EXIT_SUCCESS);
    EXPECT_EQ(Limit("export-count=3"), EXIT_FAILURE);
    EXPECT_EQ(Limit("element-segment-count=0"), EXIT_SUCCESS);
    EXPECT_EQ(Limit("data-segment-count=0"), EXIT_SUCCESS);
    EXPECT_EQ(Limit("func-param-count=2"), EXIT_SUCCESS);
    EXPECT_EQ(Limit("func-param-count=1"), EXIT_FAILURE);
    EXPECT_EQ(Limit("func-return-count=1"), EXIT_SUCCESS);
    EXPECT_EQ(Limit("func-return-count=0"), EXIT_FAILURE);
    EXPECT_EQ(Limit("struct-field-count=0"), EXIT_SUCCESS);
    EXPECT_EQ(Limit("func-local-count=2"), EXIT_SUCCESS);
    EXPECT_EQ(Limit("func-local-count=1"), EXIT_FAILURE);
    EXPECT_EQ(Limit("func-size=7"), EXIT_SUCCESS);
    EXPECT_EQ(Limit("func-size=6"), EXIT_FAILURE);
    EXPECT_EQ(Limit("element-segment-length=0"), EXIT_SUCCESS);
    EXPECT_EQ(Limit("array-new-fixed-length=0"), EXIT_SUCCESS);

    // No limit, a value over 32 bits, and the last one of a repeated name.
    EXPECT_EQ(Limit("func-count=-1"), EXIT_SUCCESS);
    EXPECT_EQ(Limit("func-count=4294967296"), EXIT_SUCCESS);
    EXPECT_EQ(Limit("func-count=1,func-count=2"), EXIT_SUCCESS);
    EXPECT_EQ(Limit("func-count=2,type-count=0"), EXIT_FAILURE);
    EXPECT_EQ(callValidate({"--module-limit", "func-count=1", "--module-limit",
                            "func-count=2", Path}),
              EXIT_SUCCESS);

    // Malformed items, unknown names, and invalid values.
    EXPECT_EQ(Limit("func-count"), EXIT_FAILURE);
    EXPECT_EQ(Limit("func-count=2,"), EXIT_FAILURE);
    EXPECT_EQ(Limit("function-count=2"), EXIT_FAILURE);
    EXPECT_EQ(Limit("func-count=two"), EXIT_FAILURE);
    EXPECT_EQ(Limit("func-count=-2"), EXIT_FAILURE);
  }
}

TEST(DriverToolTest, CompileErrorHandling) {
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
TEST(DriverToolTest, Compile) {
  // Test the compile subcommand.
  //
  //   1.  Valid and invalid modules.
  //   2.  Proposal flags.
  //   3.  Compiler specific flags.
  //   4.  Output format.
  //   5.  Default optimization level.
  //   6.  Module limit flags.

  // Valid and invalid modules.
  {
    std::string Output = TestDataPath + "/simple_aot.wasm";
    EXPECT_EQ(callCompile({simplePath().c_str(), Output.c_str()}),
              EXIT_SUCCESS);
    std::filesystem::remove(Output.c_str());

    std::string BadOutput = TestDataPath + "/invalid_aot.wasm";
    EXPECT_NE(callCompile({invalidPath().c_str(), BadOutput.c_str()}),
              EXIT_SUCCESS);
    std::filesystem::remove(BadOutput.c_str());
  }

  // Proposal flags.
  {
    std::string Output = TestDataPath + "/proposal_out.wasm";
    std::string PathStr = simplePath();
    const char *Path = PathStr.c_str();

    EXPECT_EQ(callCompile({"--disable-simd", Path, Output.c_str()}),
              EXIT_SUCCESS);
    std::filesystem::remove(Output.c_str());

    EXPECT_EQ(callCompile({"--enable-all", Path, Output.c_str()}),
              EXIT_SUCCESS);
    std::filesystem::remove(Output.c_str());

    EXPECT_EQ(callCompile({"--wasm-2", Path, Output.c_str()}), EXIT_SUCCESS);
    std::filesystem::remove(Output.c_str());

    EXPECT_EQ(callCompile(
                  {"--disable-simd", "--enable-threads", Path, Output.c_str()}),
              EXIT_SUCCESS);
    std::filesystem::remove(Output.c_str());

    std::string WidePath = add128Path();
    EXPECT_NE(callCompile({WidePath.c_str(), Output.c_str()}), EXIT_SUCCESS);
    std::filesystem::remove(Output.c_str());
    EXPECT_EQ(callCompile({"--enable-wide-arithmetic", WidePath.c_str(),
                           Output.c_str()}),
              EXIT_SUCCESS);
    std::filesystem::remove(Output.c_str());
  }

  // Compiler specific flags.
  {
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

    using OL = WasmEdge::CompilerConfigure::OptimizationLevel;
    const std::array<std::pair<const char *, OL>, 7> Documented{
        {{"0", OL::O0},
         {"1", OL::O1},
         {"2", OL::O2},
         {"3", OL::O3},
         {"s", OL::Os},
         {"z", OL::Oz},
         {"g", OL::Og}}};
    EXPECT_EQ(WasmEdge::Driver::OptimizationLevels.size(), Documented.size());
    for (const auto &[Name, Want] : Documented) {
      const auto Level =
          std::find_if(WasmEdge::Driver::OptimizationLevels.begin(),
                       WasmEdge::Driver::OptimizationLevels.end(),
                       [Key = Name](const auto &L) { return L.first == Key; });
      ASSERT_NE(Level, WasmEdge::Driver::OptimizationLevels.end()) << Name;
      EXPECT_EQ(Level->second, Want) << Name;
      const auto Warnings = loggedWarnings([&, Key = Name]() {
        EXPECT_EQ(callCompile({"--optimize", Key, Path, Output.c_str()}),
                  EXIT_SUCCESS)
            << Key;
      });
      EXPECT_EQ(Warnings.find("Unknown --optimize value"), std::string::npos)
          << Name << ": " << Warnings;
      std::filesystem::remove(Output.c_str());
    }

#if GTEST_HAS_STREAM_REDIRECTION
    testing::internal::CaptureStdout();
    const int HelpResult = callCompile({"--help"});
    std::cout.flush();
    const std::string Help = testing::internal::GetCapturedStdout();
    EXPECT_EQ(HelpResult, EXIT_SUCCESS);
    const auto OptimizeAt = Help.find("--optimize");
    ASSERT_NE(OptimizeAt, std::string::npos);
    const std::string Optimize =
        Help.substr(OptimizeAt, Help.find("--", OptimizeAt + 2) - OptimizeAt);
    EXPECT_TRUE(std::regex_search(
        Optimize, std::regex("(^|[^[:alnum:]])g($|[^[:alnum:]])")))
        << Optimize;
#endif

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

    // (module
    //   (func (export "run") (param i32 i32) (result i32) (local i32)
    //     loop
    //       local.get 2
    //       local.get 0
    //       local.get 1
    //       i32.mul
    //       i32.xor
    //       local.set 2
    //       local.get 0
    //       i32.const 1
    //       i32.sub
    //       local.tee 0
    //       br_if 0
    //     end
    //     local.get 2))
    const std::array<uint8_t, 62> LoopWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x07, 0x01,
        0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x07,
        0x07, 0x01, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x00, 0x0a, 0x1e, 0x01,
        0x1c, 0x01, 0x01, 0x7f, 0x03, 0x40, 0x20, 0x02, 0x20, 0x00, 0x20,
        0x01, 0x6c, 0x73, 0x21, 0x02, 0x20, 0x00, 0x41, 0x01, 0x6b, 0x22,
        0x00, 0x0d, 0x00, 0x0b, 0x20, 0x02, 0x0b};
    const std::string LoopPath =
        writeWasmToFile(LoopWasm.data(), LoopWasm.size(), "loop.wasm");
    std::map<std::string, std::string> LoopIR;
    for (const char *Level : {"g", "1", "2"}) {
      EXPECT_EQ(callCompile({"--optimize", Level, "--dump", LoopPath.c_str(),
                             Output.c_str()}),
                EXIT_SUCCESS);
      std::filesystem::remove(Output.c_str());
      LoopIR[Level] = ReadOptimizedIR();
      RemoveDumpedIR();
    }
    EXPECT_FALSE(LoopIR["g"].empty());
    EXPECT_EQ(LoopIR["g"], LoopIR["1"]);
    EXPECT_NE(LoopIR["g"], LoopIR["2"]);
#endif

    const auto Warnings = loggedWarnings([&]() {
      EXPECT_EQ(callCompile({"--optimize", "invalid", Path, Output.c_str()}),
                EXIT_SUCCESS);
    });
    EXPECT_NE(Warnings.find("Unknown --optimize value: \"invalid\"; using 2"),
              std::string::npos)
        << Warnings;
    std::filesystem::remove(Output.c_str());
  }

  // Output format.
  {
    std::string PathStr = simplePath();
    const char *Path = PathStr.c_str();

    std::string WasmOutput = TestDataPath + "/fmt_out.wasm";
    EXPECT_EQ(callCompile({Path, WasmOutput.c_str()}), EXIT_SUCCESS);
    std::filesystem::remove(WasmOutput.c_str());

    std::string NativeOutput = TestDataPath + "/fmt_out" WASMEDGE_LIB_EXTENSION;
    EXPECT_EQ(callCompile({Path, NativeOutput.c_str()}), EXIT_SUCCESS);
    std::filesystem::remove(NativeOutput.c_str());
  }

  // Default optimization level.
  {
    WasmEdge::Driver::DriverCompilerOptions Opt;
    WasmEdge::PO::ArgumentParser Parser;
    Opt.addOptions(Parser);

    const char *Argv[] = {"wasmedgec", "in.wasm", "out.wasm"};
    EXPECT_TRUE(Parser.parse(stdout, 3, Argv));
    EXPECT_EQ(Opt.PropOptimizationLevel.value(), "2");
  }

  // Module limit flags. The module has 2 functions.
  {
    std::string Output = TestDataPath + "/limit_out.wasm";
    std::string PathStr = simplePath();
    const char *Path = PathStr.c_str();

    EXPECT_EQ(
        callCompile({"--module-limit", "func-count=2", Path, Output.c_str()}),
        EXIT_SUCCESS);
    std::filesystem::remove(Output.c_str());

    EXPECT_NE(
        callCompile({"--module-limit", "func-count=1", Path, Output.c_str()}),
        EXIT_SUCCESS);
    std::filesystem::remove(Output.c_str());
  }
}
#endif // WASMEDGE_USE_LLVM

TEST(DriverToolTest, RunMode) {
  // Test the run mode options.
  //
  //   1.  Flag parses.
  //   2.  Arg values.

  // Flag parses.
  {
    WasmEdge::Driver::DriverToolOptions Opt;
    WasmEdge::PO::ArgumentParser Parser;
    Opt.addOptions(Parser);

    const char *Argv[] = {"wasmedge", "--enable-jit", "--run-mode=jit",
                          "dummy.wasm"};
    EXPECT_TRUE(Parser.parse(stdout, 4, Argv));
    EXPECT_TRUE(Opt.ConfEnableJIT.value());
    EXPECT_EQ(Opt.ConfRunMode.value(), "jit");
  }

  // Arg values.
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

TEST(DriverToolTest, Instantiate) {
  // Test the instantiate subcommand.
  //
  //   1.  Error handling.
  //   2.  Valid and invalid modules.
  //   3.  Proposal flags.
  //   4.  Linker flags.
  //   5.  Linked modules.
  //   6.  Components.
  //   7.  Forbidden plugin flag.

  // Error handling.
  {
    EXPECT_NE(callInstantiate({}), EXIT_SUCCESS);
    EXPECT_NE(callInstantiate({""}), EXIT_SUCCESS);
    EXPECT_NE(callInstantiate({nonExistPath().c_str()}), EXIT_SUCCESS);
    EXPECT_NE(callInstantiate({TestDataPath.c_str()}), EXIT_SUCCESS);

    std::string TruncPath = writeWasmToFile(TruncatedWasm.data(),
                                            TruncatedWasm.size(), "trunc.wasm");
    EXPECT_NE(callInstantiate({TruncPath.c_str()}), EXIT_SUCCESS);
    std::filesystem::remove(TruncPath.c_str());

    std::string ElfPath =
        writeWasmToFile(NotWasmBytes.data(), NotWasmBytes.size(), "elf.wasm");
    EXPECT_NE(callInstantiate({ElfPath.c_str()}), EXIT_SUCCESS);
    std::filesystem::remove(ElfPath.c_str());

    EXPECT_NE(callInstantiate({"--no-such-flag", simplePath().c_str()}),
              EXIT_SUCCESS);
    EXPECT_NE(callInstantiate({simplePath().c_str(), "extra-arg"}),
              EXIT_SUCCESS);
  }

  // Valid and invalid modules.
  {
    EXPECT_EQ(callInstantiate({simplePath().c_str()}), EXIT_SUCCESS);
    EXPECT_EQ(callInstantiate({invalidPath().c_str()}), EXIT_FAILURE);

    std::string MinPath =
        writeWasmToFile(MinimalWasm.data(), MinimalWasm.size(), "minimal.wasm");
    EXPECT_EQ(callInstantiate({MinPath.c_str()}), EXIT_SUCCESS);
    std::filesystem::remove(MinPath.c_str());

    EXPECT_NE(callInstantiate({parseTestPath().c_str()}), EXIT_SUCCESS);
  }

  // Proposal flags.
  {
    std::string PathStr = simplePath();
    const char *Path = PathStr.c_str();

    EXPECT_EQ(callInstantiate({"--disable-simd", Path}), EXIT_SUCCESS);
    EXPECT_EQ(callInstantiate({"--enable-all", Path}), EXIT_SUCCESS);
    EXPECT_EQ(callInstantiate({"--wasm-2", Path}), EXIT_SUCCESS);
    EXPECT_EQ(callInstantiate({"--disable-simd", "--enable-threads", Path}),
              EXIT_SUCCESS);
  }

  // Linker flags.
  {
    std::string PathStr = simplePath();
    const char *Path = PathStr.c_str();

    EXPECT_EQ(callInstantiate({"--dir", ".:.", Path}), EXIT_SUCCESS);
    EXPECT_EQ(callInstantiate({"--env", "HOME=/tmp", Path}), EXIT_SUCCESS);
    EXPECT_EQ(callInstantiate({"--memory-page-limit", "256", Path}),
              EXIT_SUCCESS);
    EXPECT_EQ(callInstantiate({"--memory-page-limit", "-1", Path}),
              EXIT_FAILURE);
    EXPECT_EQ(callInstantiate({"--table-size-limit", "256", Path}),
              EXIT_SUCCESS);
    EXPECT_EQ(callInstantiate({"--table-size-limit", "-1", Path}),
              EXIT_FAILURE);
    EXPECT_EQ(callInstantiate({"--dir", ".:.", "--env", "HOME=/tmp",
                               "--memory-page-limit", "256", Path}),
              EXIT_SUCCESS);
  }

  // Linked modules.
  {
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
    EXPECT_EQ(callInstantiate(
                  {"--module", "provider:nonexist.wasm", ConsPath.c_str()}),
              EXIT_FAILURE);
    EXPECT_NE(callInstantiate({ConsPath.c_str()}), EXIT_SUCCESS);
  }

  // Components.
  {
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

    std::string ProvPath = writeWasmToFile(ProviderComponentWasm.data(),
                                           ProviderComponentWasm.size(),
                                           "provider_component.wasm");
    std::string ConsPath = writeWasmToFile(ConsumerComponentWasm.data(),
                                           ConsumerComponentWasm.size(),
                                           "consumer_component.wasm");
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

  // Forbidden plugin flag.
  EXPECT_EQ(callInstantiate(
                {"--forbidden-plugin", "someplugin", simplePath().c_str()}),
            EXIT_SUCCESS);
}

TEST(DriverToolTest, Run) {
  // Test the run subcommand.
  //
  //   1.  Error handling.
  //   2.  Reactor mode.
  //   3.  Proposal flags.
  //   4.  Specific flags.
  //   5.  Limit flag ranges.
  //   6.  Argument ranges.
  //   7.  Linked modules.
  //   8.  Coredump requires interpreter.
  //   9.  Global flags.
  //   10. Components.

  // Error handling.
  {
    EXPECT_NE(callRun({}), EXIT_SUCCESS);
    EXPECT_NE(callRun({""}), EXIT_SUCCESS);
    EXPECT_NE(callRun({nonExistPath().c_str()}), EXIT_SUCCESS);

    std::string TruncPath = writeWasmToFile(TruncatedWasm.data(),
                                            TruncatedWasm.size(), "trunc.wasm");
    EXPECT_NE(callRun({TruncPath.c_str()}), EXIT_SUCCESS);
    std::filesystem::remove(TruncPath.c_str());

    std::string ElfPath =
        writeWasmToFile(NotWasmBytes.data(), NotWasmBytes.size(), "elf.wasm");
    EXPECT_NE(callRun({ElfPath.c_str()}), EXIT_SUCCESS);
    std::filesystem::remove(ElfPath.c_str());

    EXPECT_NE(callRun({"--no-such-flag", simplePath().c_str()}), EXIT_SUCCESS);
  }

  // Reactor mode.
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

  // The WASI state is available to the start functions.
  {
    std::string PathStr = startWasiPath();
    const char *Path = PathStr.c_str();
    std::string ModArg = "linked:" + PathStr;

    EXPECT_EQ(callRun({"--env", "A=1", "--dir", ".:.", Path, "arg"}),
              EXIT_SUCCESS);
    EXPECT_EQ(
        callRun({"--reactor", "--env", "A=1", "--dir", ".:.", Path, "run"}),
        EXIT_SUCCESS);
    EXPECT_EQ(callRun({"--reactor", "--env", "A=1", "--dir", ".:.", "--module",
                       ModArg.c_str(), Path, "run"}),
              EXIT_SUCCESS);
  }

  // A trap still aborts.
  EXPECT_EQ(callRun({"--reactor", trapPath().c_str(), "_start"}),
            128 + SIGABRT);

  // Proposal flags.
  {
    std::string PathStr = simplePath();
    const char *Path = PathStr.c_str();

    EXPECT_EQ(callRun({"--reactor", "--disable-simd", Path, "add", "1", "2"}),
              EXIT_SUCCESS);
    EXPECT_EQ(callRun({"--reactor", "--enable-all", Path, "add", "1", "2"}),
              EXIT_SUCCESS);
    EXPECT_EQ(callRun({"--reactor", "--wasm-2", Path, "add", "1", "2"}),
              EXIT_SUCCESS);
  }

  // Specific flags.
  {
    std::string PathStr = simplePath();
    const char *Path = PathStr.c_str();

    EXPECT_EQ(callRun({"--reactor", "--enable-instruction-count", Path, "add",
                       "1", "2"}),
              EXIT_SUCCESS);
    EXPECT_EQ(
        callRun({"--reactor", "--enable-gas-measuring", Path, "add", "1", "2"}),
        EXIT_SUCCESS);
    EXPECT_EQ(callRun({"--reactor", "--enable-time-measuring", Path, "add", "1",
                       "2"}),
              EXIT_SUCCESS);
    EXPECT_EQ(callRun({"--reactor", "--enable-all-statistics", Path, "add", "1",
                       "2"}),
              EXIT_SUCCESS);
    EXPECT_EQ(
        callRun({"--reactor", "--force-interpreter", Path, "add", "1", "2"}),
        EXIT_SUCCESS);
    EXPECT_EQ(callRun({"--reactor", "--enable-jit", Path, "add", "1", "2"}),
              EXIT_SUCCESS);
    EXPECT_EQ(
        callRun({"--reactor", "--enable-coredump", Path, "add", "1", "2"}),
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
    EXPECT_EQ(
        callRun({"--reactor", "--env", "HOME=/tmp", Path, "add", "1", "2"}),
        EXIT_SUCCESS);
    EXPECT_EQ(callRun({"--reactor", "--memory-page-limit", "256", Path, "add",
                       "1", "2"}),
              EXIT_SUCCESS);
    EXPECT_EQ(callRun({"--reactor", "--memory-page-limit", "-1", Path, "add",
                       "1", "2"}),
              EXIT_FAILURE);
    EXPECT_EQ(callRun({"--reactor", "--table-size-limit", "256", Path, "add",
                       "1", "2"}),
              EXIT_SUCCESS);
    EXPECT_EQ(callRun({"--reactor", "--table-size-limit", "-1", Path, "add",
                       "1", "2"}),
              EXIT_FAILURE);
    EXPECT_EQ(callRun({"--reactor", "--stack-size-limit", "1048576", Path,
                       "add", "1", "2"}),
              EXIT_SUCCESS);
  }

  // Limit flag ranges.
  {
    std::string PathStr = simplePath();
    const char *Path = PathStr.c_str();

    EXPECT_EQ(callRun({"--reactor", "--gas-limit", "3000000000", Path, "add",
                       "1", "2"}),
              EXIT_SUCCESS);
    EXPECT_EQ(callRun({"--reactor", "--time-limit", "18446744073709551615",
                       Path, "add", "1", "2"}),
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

  // Argument ranges.
  {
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
    EXPECT_NE(callRun({"--reactor", NumPath, "addf", "1.5x", "1"}),
              EXIT_SUCCESS);
    EXPECT_NE(callRun({"--reactor", NumPath, "addf", "1e39", "1"}),
              EXIT_SUCCESS);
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

  // Linked modules.
  {
    std::string ProvPath = providerPath();
    std::string ConsPath = consumerPath();
    std::string ModArg = "provider:" + ProvPath;

    EXPECT_EQ(callRun({"--reactor", "--module", ModArg.c_str(),
                       ConsPath.c_str(), "add", "3", "5"}),
              EXIT_SUCCESS);
    EXPECT_EQ(callRun({"--reactor", "--module", "badformat", ConsPath.c_str(),
                       "add", "1", "2"}),
              EXIT_FAILURE);
    EXPECT_EQ(callRun({"--reactor", "--module", "provider:nonexist.wasm",
                       ConsPath.c_str(), "add", "1", "2"}),
              EXIT_FAILURE);
  }

  // Coredump requires interpreter.
  {
    std::string PathStr = trapPath();
    const char *Path = PathStr.c_str();

    // The interpreter is the default run mode, hence the coredump is generated.
    EXPECT_EQ(countCoredumpsOf({"--enable-coredump", Path}, "default"), 1U);
    EXPECT_EQ(countCoredumpsOf({"--coredump-for-wasmgdb", Path}, "wasmgdb"),
              1U);
    EXPECT_EQ(
        countCoredumpsOf({"--run-mode=interpreter", "--enable-coredump", Path},
                         "interpreter"),
        1U);

    // The coredump goes to the given path instead of the default name.
    EXPECT_EQ(countCoredumpsOf(
                  {"--enable-coredump", "--coredump-path", "state.core", Path},
                  "path"),
              0U);
    EXPECT_EQ(countCoredumpsOf(
                  {"--enable-coredump", "--coredump-path", "state.core", Path},
                  "path", "state.core"),
              1U);

    // The path alone does not enable the coredump.
    EXPECT_EQ(countCoredumpsOf({"--coredump-path", "state.core", Path},
                               "path-only", "state.core"),
              0U);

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
    EXPECT_EQ(
        countCoredumpsOf({"--force-interpreter", "--enable-coredump", Path},
                         "deprecated-interpreter"),
        1U);
  }

  // Global flags.
  {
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

  // Components.
  {
    // (component
    //   (core module
    //     (func (export "add") (param i32 i32) (result i32)
    //       (i32.add (local.get 0) (local.get 1)))
    //     (func (export "i64") (param i64) (result i64) (local.get 0))
    //     (func (export "f32") (param f32) (result f32) (local.get 0))
    //     (func (export "f64") (param f64) (result f64) (local.get 0))
    //     (func (export "not") (param i32) (result i32) (i32.eqz (local.get
    //     0))))
    //   (core instance (instantiate 0))
    //   (func (export "add-s32") (param "a" s32) (param "b" s32) (result s32)
    //     (canon lift (core func 0 "add")))
    //   (func (export "add-u32") (param "a" u32) (param "b" u32) (result u32)
    //     (canon lift (core func 0 "add")))
    //   (func (export "id-s64") (param "a" s64) (result s64)
    //     (canon lift (core func 0 "i64")))
    //   (func (export "id-u64") (param "a" u64) (result u64)
    //     (canon lift (core func 0 "i64")))
    //   (func (export "id-f32") (param "a" f32) (result f32)
    //     (canon lift (core func 0 "f32")))
    //   (func (export "id-f64") (param "a" f64) (result f64)
    //     (canon lift (core func 0 "f64")))
    //   (func (export "not") (param "a" bool) (result bool)
    //     (canon lift (core func 0 "not"))))
    const std::array<uint8_t, 414> NumericComponentWasm{
        0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x6e, 0x00, 0x61,
        0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x1b, 0x05, 0x60, 0x02, 0x7f,
        0x7f, 0x01, 0x7f, 0x60, 0x01, 0x7e, 0x01, 0x7e, 0x60, 0x01, 0x7d, 0x01,
        0x7d, 0x60, 0x01, 0x7c, 0x01, 0x7c, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x03,
        0x06, 0x05, 0x00, 0x01, 0x02, 0x03, 0x04, 0x07, 0x1f, 0x05, 0x03, 0x61,
        0x64, 0x64, 0x00, 0x00, 0x03, 0x69, 0x36, 0x34, 0x00, 0x01, 0x03, 0x66,
        0x33, 0x32, 0x00, 0x02, 0x03, 0x66, 0x36, 0x34, 0x00, 0x03, 0x03, 0x6e,
        0x6f, 0x74, 0x00, 0x04, 0x0a, 0x1e, 0x05, 0x07, 0x00, 0x20, 0x00, 0x20,
        0x01, 0x6a, 0x0b, 0x04, 0x00, 0x20, 0x00, 0x0b, 0x04, 0x00, 0x20, 0x00,
        0x0b, 0x04, 0x00, 0x20, 0x00, 0x0b, 0x05, 0x00, 0x20, 0x00, 0x45, 0x0b,
        0x02, 0x04, 0x01, 0x00, 0x00, 0x00, 0x07, 0x0b, 0x01, 0x40, 0x02, 0x01,
        0x61, 0x7a, 0x01, 0x62, 0x7a, 0x00, 0x7a, 0x06, 0x09, 0x01, 0x00, 0x00,
        0x01, 0x00, 0x03, 0x61, 0x64, 0x64, 0x08, 0x06, 0x01, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x07, 0x0b, 0x01, 0x40, 0x02, 0x01, 0x61, 0x79, 0x01, 0x62,
        0x79, 0x00, 0x79, 0x06, 0x09, 0x01, 0x00, 0x00, 0x01, 0x00, 0x03, 0x61,
        0x64, 0x64, 0x08, 0x06, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x07, 0x08,
        0x01, 0x40, 0x01, 0x01, 0x61, 0x78, 0x00, 0x78, 0x06, 0x09, 0x01, 0x00,
        0x00, 0x01, 0x00, 0x03, 0x69, 0x36, 0x34, 0x08, 0x06, 0x01, 0x00, 0x00,
        0x02, 0x00, 0x02, 0x07, 0x08, 0x01, 0x40, 0x01, 0x01, 0x61, 0x77, 0x00,
        0x77, 0x06, 0x09, 0x01, 0x00, 0x00, 0x01, 0x00, 0x03, 0x69, 0x36, 0x34,
        0x08, 0x06, 0x01, 0x00, 0x00, 0x03, 0x00, 0x03, 0x07, 0x08, 0x01, 0x40,
        0x01, 0x01, 0x61, 0x76, 0x00, 0x76, 0x06, 0x09, 0x01, 0x00, 0x00, 0x01,
        0x00, 0x03, 0x66, 0x33, 0x32, 0x08, 0x06, 0x01, 0x00, 0x00, 0x04, 0x00,
        0x04, 0x07, 0x08, 0x01, 0x40, 0x01, 0x01, 0x61, 0x75, 0x00, 0x75, 0x06,
        0x09, 0x01, 0x00, 0x00, 0x01, 0x00, 0x03, 0x66, 0x36, 0x34, 0x08, 0x06,
        0x01, 0x00, 0x00, 0x05, 0x00, 0x05, 0x07, 0x08, 0x01, 0x40, 0x01, 0x01,
        0x61, 0x7f, 0x00, 0x7f, 0x06, 0x09, 0x01, 0x00, 0x00, 0x01, 0x00, 0x03,
        0x6e, 0x6f, 0x74, 0x08, 0x06, 0x01, 0x00, 0x00, 0x06, 0x00, 0x06, 0x0b,
        0x4d, 0x07, 0x00, 0x07, 0x61, 0x64, 0x64, 0x2d, 0x73, 0x33, 0x32, 0x01,
        0x00, 0x00, 0x00, 0x07, 0x61, 0x64, 0x64, 0x2d, 0x75, 0x33, 0x32, 0x01,
        0x01, 0x00, 0x00, 0x06, 0x69, 0x64, 0x2d, 0x73, 0x36, 0x34, 0x01, 0x02,
        0x00, 0x00, 0x06, 0x69, 0x64, 0x2d, 0x75, 0x36, 0x34, 0x01, 0x03, 0x00,
        0x00, 0x06, 0x69, 0x64, 0x2d, 0x66, 0x33, 0x32, 0x01, 0x04, 0x00, 0x00,
        0x06, 0x69, 0x64, 0x2d, 0x66, 0x36, 0x34, 0x01, 0x05, 0x00, 0x00, 0x03,
        0x6e, 0x6f, 0x74, 0x01, 0x06, 0x00};

    std::string PathStr =
        writeWasmToFile(NumericComponentWasm.data(),
                        NumericComponentWasm.size(), "numeric_component.wasm");
    const char *Path = PathStr.c_str();

    // A function takes its arguments in the types of its parameters.
    EXPECT_EQ(callRun({"--enable-component", Path, "add-s32", "-3", "5"}),
              EXIT_SUCCESS);
    EXPECT_EQ(
        callRun({"--enable-component", Path, "add-u32", "4000000000", "5"}),
        EXIT_SUCCESS);
    EXPECT_EQ(callRun({"--enable-component", Path, "id-s64", "-9"}),
              EXIT_SUCCESS);
    EXPECT_EQ(
        callRun({"--enable-component", Path, "id-u64", "18446744073709551615"}),
        EXIT_SUCCESS);
    EXPECT_EQ(callRun({"--enable-component", Path, "id-f32", "1.5"}),
              EXIT_SUCCESS);
    EXPECT_EQ(callRun({"--enable-component", Path, "id-f64", "-2.25"}),
              EXIT_SUCCESS);

    // A wrong number of arguments, or an argument that is no value of its
    // parameter type.
    EXPECT_EQ(callRun({"--enable-component", Path, "add-s32", "1"}),
              EXIT_FAILURE);
    EXPECT_EQ(callRun({"--enable-component", Path, "add-s32", "x", "1"}),
              EXIT_FAILURE);
    EXPECT_EQ(
        callRun({"--enable-component", Path, "add-s32", "3000000000", "1"}),
        EXIT_FAILURE);
    EXPECT_EQ(callRun({"--enable-component", Path, "add-u32", "-1", "1"}),
              EXIT_FAILURE);
    EXPECT_EQ(callRun({"--enable-component", Path, "id-f32", "abc"}),
              EXIT_FAILURE);

    // A parameter type that the command line cannot spell, a function the
    // component does not export, and no function name.
    EXPECT_EQ(callRun({"--enable-component", Path, "not", "1"}), EXIT_FAILURE);
    EXPECT_EQ(callRun({"--enable-component", Path, "missing"}), EXIT_FAILURE);
    EXPECT_EQ(callRun({"--enable-component", Path}), EXIT_FAILURE);
    std::filesystem::remove(Path);
  }
}

TEST(DriverToolTest, DebugInfo) {
  // Test the warnings of the debug info option.
  //
  //   1.  A component ignores the options.
  //   2.  The option warns where it has no effect.
#ifndef WASMEDGE_USE_LLVM
  GTEST_SKIP() << "--debug-info needs a build with LLVM";
#else
  // A component ignores the options.
  {
    const std::string Path = writeWasmToFile(ProviderComponentWasm.data(),
                                             ProviderComponentWasm.size(),
                                             "provider_component.wasm");
    int Status = EXIT_FAILURE;
    const auto Warnings = loggedWarnings([&]() {
      Status = callRun({"--enable-component", "--run-mode=jit", "--debug-info",
                        Path.c_str(), "f"});
    });
    EXPECT_EQ(Status, EXIT_SUCCESS);
    EXPECT_NE(Warnings.find("--debug-info has no effect on a component"),
              std::string::npos)
        << Warnings;
    const auto OptimizeWarnings = loggedWarnings([&]() {
      Status = callRun({"--enable-component", "--run-mode=jit", "--optimize",
                        "3", Path.c_str(), "f"});
    });
    EXPECT_EQ(Status, EXIT_SUCCESS);
    EXPECT_NE(OptimizeWarnings.find("--optimize has no effect on a component"),
              std::string::npos)
        << OptimizeWarnings;
    const auto UnknownWarnings = loggedWarnings([&]() {
      Status = callRun({"--enable-component", "--run-mode=jit", "--optimize",
                        "bogus", Path.c_str(), "f"});
    });
    EXPECT_EQ(Status, EXIT_SUCCESS);
    EXPECT_NE(UnknownWarnings.find("--optimize has no effect on a component"),
              std::string::npos)
        << UnknownWarnings;
    EXPECT_EQ(UnknownWarnings.find("Unknown --optimize value"),
              std::string::npos)
        << UnknownWarnings;
  }

  // The option warns where it has no effect.
  {
    int Status = EXIT_FAILURE;
    const auto RunWarnings = loggedWarnings([&]() {
      Status = callRun({"--run-mode=interpreter", "--debug-info", "--reactor",
                        simplePath().c_str(), "add", "1", "2"});
    });
    EXPECT_EQ(Status, EXIT_SUCCESS);
    EXPECT_NE(RunWarnings.find("--debug-info has an effect only with"),
              std::string::npos)
        << RunWarnings;
    const std::string Output = TestDataPath + "/debug_info_universal.wasm";
    Status = EXIT_FAILURE;
    const auto CompileWarnings = loggedWarnings([&]() {
      Status =
          callCompile({"--debug-info", simplePath().c_str(), Output.c_str()});
    });
    EXPECT_EQ(Status, EXIT_SUCCESS);
    EXPECT_NE(
        CompileWarnings.find("universal wasm output gets no native debug"),
        std::string::npos)
        << CompileWarnings;
    std::filesystem::remove(Output);
    const std::string Library =
        TestDataPath + "/debug_info_native" WASMEDGE_LIB_EXTENSION;
    Status = EXIT_FAILURE;
    const auto LinkerWarnings = loggedWarnings([&]() {
      Status = callCompile({"--debug-info", "--enable-native-linker",
                            simplePath().c_str(), Library.c_str()});
    });
    EXPECT_EQ(Status, EXIT_SUCCESS);
    EXPECT_NE(
        LinkerWarnings.find("the native linker does not write debug info"),
        std::string::npos)
        << LinkerWarnings;
    std::filesystem::remove(Library);
  }
#endif
}

TEST(DriverToolTest, Optimize) {
  // Test the optimize option of the run command.
  //
  //   1.  Run with each level.
  //   2.  Select the level of the JIT.

  // Run with each level.
  {
    std::string PathStr = simplePath();
    const char *Path = PathStr.c_str();
    int Status = EXIT_FAILURE;

    auto Warnings = loggedWarnings([&]() {
      Status = callRun({"--run-mode=interpreter", "--optimize", "2",
                        "--reactor", Path, "add", "1", "2"});
    });
    EXPECT_EQ(Status, EXIT_SUCCESS);
    EXPECT_NE(Warnings.find("--optimize has an effect only with"),
              std::string::npos)
        << Warnings;
    Warnings = loggedWarnings([&]() {
      Status = callRun(
          {"--run-mode=interpreter", "--reactor", Path, "add", "1", "2"});
    });
    EXPECT_EQ(Status, EXIT_SUCCESS);
    EXPECT_EQ(Warnings.find("--optimize"), std::string::npos) << Warnings;

#ifdef WASMEDGE_USE_LLVM
    for (const char *Mode : {"--run-mode=jit", "--run-mode=lazyjit"}) {
      Warnings = loggedWarnings([&]() {
        Status = callRun({Mode, "--reactor", Path, "add", "1", "2"});
      });
      EXPECT_EQ(Status, EXIT_SUCCESS) << Mode;
      EXPECT_EQ(Warnings.find("--optimize"), std::string::npos)
          << Mode << ": " << Warnings;
    }
    for (const auto &[Name, Level] : WasmEdge::Driver::OptimizationLevels) {
      for (const char *Mode : {"--run-mode=jit", "--run-mode=lazyjit"}) {
        Warnings = loggedWarnings([&, Key = Name]() {
          Status = callRun({Mode, "--debug-info", "--optimize", Key.data(),
                            "--reactor", Path, "add", "1", "2"});
        });
        EXPECT_EQ(Status, EXIT_SUCCESS) << Mode << " " << Name;
        EXPECT_EQ(Warnings.find("--optimize"), std::string::npos)
            << Mode << " " << Name << ": " << Warnings;
      }
    }

    Warnings = loggedWarnings([&]() {
      Status = callRun({"--run-mode=jit", "--optimize", "invalid", "--reactor",
                        Path, "add", "1", "2"});
    });
    EXPECT_EQ(Status, EXIT_SUCCESS);
    EXPECT_NE(Warnings.find("Unknown --optimize value: \"invalid\"; using 1"),
              std::string::npos)
        << Warnings;
    Warnings = loggedWarnings([&]() {
      Status = callRun({"--run-mode=jit", "--debug-info", "--optimize",
                        "invalid", "--reactor", Path, "add", "1", "2"});
    });
    EXPECT_EQ(Status, EXIT_SUCCESS);
    EXPECT_NE(Warnings.find("Unknown --optimize value: \"invalid\"; using g"),
              std::string::npos)
        << Warnings;
    Warnings = loggedWarnings([&]() {
      Status = callRun({"--run-mode=jit", "--optimize=", "--reactor", Path,
                        "add", "1", "2"});
    });
    EXPECT_EQ(Status, EXIT_SUCCESS);
    EXPECT_NE(Warnings.find("Unknown --optimize value: \"\"; using 1"),
              std::string::npos)
        << Warnings;
#endif
  }

  // Select the level of the JIT.
  {
    using WasmEdge::CompilerConfigure;
    using WasmEdge::Driver::jitOptimizationLevel;
    for (const bool DebugInfo : {false, true}) {
      const auto Default = DebugInfo ? CompilerConfigure::OptimizationLevel::Og
                                     : CompilerConfigure::OptimizationLevel::O1;
      const std::string_view DefaultName = DebugInfo ? "g" : "1";
      const auto Absent = jitOptimizationLevel(DebugInfo, std::nullopt);
      EXPECT_EQ(Absent.Level, Default);
      EXPECT_EQ(Absent.Fallback, "");
      for (const char *Unknown : {"", "bogus"}) {
        const auto Result =
            jitOptimizationLevel(DebugInfo, std::string(Unknown));
        EXPECT_EQ(Result.Level, Default) << Unknown;
        EXPECT_EQ(Result.Fallback, DefaultName) << Unknown;
      }
      for (const auto &[Name, Level] : WasmEdge::Driver::OptimizationLevels) {
        const auto Result = jitOptimizationLevel(DebugInfo, std::string(Name));
        EXPECT_EQ(Result.Level, Level) << Name;
        EXPECT_EQ(Result.Fallback, "") << Name;
      }
    }
  }
}

TEST(DriverToolTest, UniTool) {
  // Test the options of the unified tool.
  //
  //   1.  Fallback to run.
  //   2.  Global flags before subcommand.
  //   3.  Invalid log level.

  // Fallback to run.
  EXPECT_EQ(
      callUniToolAll({"--reactor", simplePath().c_str(), "add", "3", "5"}),
      EXIT_SUCCESS);
  EXPECT_NE(callUniToolAll({nonExistPath().c_str()}), EXIT_SUCCESS);
  EXPECT_EQ(callUniToolAll({"--reactor", "--force-interpreter",
                            simplePath().c_str(), "add", "1", "2"}),
            EXIT_SUCCESS);

  // Global flags before subcommand.
  {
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
    // The module is not a text, so the two tools fail; only the level is
    // checked.
    callUniToolAll(
        {"--log-level", "error", "encode", "-o", OutPath.c_str(), Path});
    EXPECT_EQ(spdlog::get_level(), spdlog::level::err);
    callUniToolAll({"wast", "--log-level", "off", Path});
    EXPECT_EQ(spdlog::get_level(), spdlog::level::off);
    std::filesystem::remove(OutPath);
    spdlog::set_level(spdlog::level::info);
  }

  // Invalid log level.
  {
    std::string PathStr = simplePath();
    const char *Path = PathStr.c_str();

    spdlog::set_level(spdlog::level::err);
    EXPECT_EQ(callUniToolAll({"--log-level", "invalid", "--reactor", Path,
                              "add", "1", "2"}),
              EXIT_SUCCESS);
    EXPECT_EQ(spdlog::get_level(), spdlog::level::info);
    spdlog::set_level(spdlog::level::err);
    EXPECT_EQ(callUniToolAll({"--log-level", "invalid", "run", "--reactor",
                              Path, "add", "1", "2"}),
              EXIT_SUCCESS);
    EXPECT_EQ(spdlog::get_level(), spdlog::level::info);
    spdlog::set_level(spdlog::level::err);
    EXPECT_EQ(callUniToolAll({"--log-level", "invalid", "validate", Path}),
              EXIT_SUCCESS);
    EXPECT_EQ(spdlog::get_level(), spdlog::level::info);
  }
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
