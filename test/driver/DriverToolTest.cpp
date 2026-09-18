// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/driver/DriverToolTest.cpp - Driver tool tests -------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Tests of the wasmedge driver subcommands: parse, validate, compile,
/// instantiate, and run.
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
#include <thread>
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
//   (import "wasi:cli/environment@0.2.0" (instance $env
//     (export "get-arguments" (func (result (list string))))))
//   (core module $Memory
//     (memory (export "mem") 1)
//     (global $next (mut i32) (i32.const 1024))
//     (func (export "realloc") (param i32 i32 i32 i32) (result i32)
//       (local $p i32)
//       (local.set $p (global.get $next))
//       (global.set $next (i32.add (global.get $next)
//         (i32.and (i32.add (local.get 3) (i32.const 7)) (i32.const -8))))
//       (local.get $p)))
//   (core instance $memory (instantiate $Memory))
//   (alias core export $memory "mem" (core memory $mem))
//   (alias core export $memory "realloc" (core func $realloc))
//   (core func $args (canon lower (func $env "get-arguments")
//     (memory $mem) (realloc $realloc)))
//   (core module $M
//     (import "" "mem" (memory 1))
//     (import "" "args" (func $args (param i32)))
//     ;; Trap when the instance starts with no argument to read.
//     (func $start
//       (call $args (i32.const 0))
//       (if (i32.eqz (i32.load (i32.const 4)))
//         (then (unreachable))))
//     (start $start))
//   (core instance $m (instantiate $M (with "" (instance
//     (export "mem" (memory $mem))
//     (export "args" (func $args)))))))
static const std::array<uint8_t, 452> LinkedStartWasm{
    0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x1d, 0x01, 0x42,
    0x03, 0x01, 0x70, 0x73, 0x01, 0x40, 0x00, 0x00, 0x00, 0x04, 0x00, 0x0d,
    0x67, 0x65, 0x74, 0x2d, 0x61, 0x72, 0x67, 0x75, 0x6d, 0x65, 0x6e, 0x74,
    0x73, 0x01, 0x01, 0x0a, 0x1f, 0x01, 0x00, 0x1a, 0x77, 0x61, 0x73, 0x69,
    0x3a, 0x63, 0x6c, 0x69, 0x2f, 0x65, 0x6e, 0x76, 0x69, 0x72, 0x6f, 0x6e,
    0x6d, 0x65, 0x6e, 0x74, 0x40, 0x30, 0x2e, 0x32, 0x2e, 0x30, 0x05, 0x00,
    0x01, 0x74, 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09,
    0x01, 0x60, 0x04, 0x7f, 0x7f, 0x7f, 0x7f, 0x01, 0x7f, 0x03, 0x02, 0x01,
    0x00, 0x05, 0x03, 0x01, 0x00, 0x01, 0x06, 0x07, 0x01, 0x7f, 0x01, 0x41,
    0x80, 0x08, 0x0b, 0x07, 0x11, 0x02, 0x03, 0x6d, 0x65, 0x6d, 0x02, 0x00,
    0x07, 0x72, 0x65, 0x61, 0x6c, 0x6c, 0x6f, 0x63, 0x00, 0x00, 0x0a, 0x19,
    0x01, 0x17, 0x01, 0x01, 0x7f, 0x23, 0x00, 0x21, 0x04, 0x23, 0x00, 0x20,
    0x03, 0x41, 0x07, 0x6a, 0x41, 0x78, 0x71, 0x6a, 0x24, 0x00, 0x20, 0x04,
    0x0b, 0x00, 0x1f, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x07, 0x06, 0x4d,
    0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x06, 0x01, 0x00, 0x01, 0x04, 0x01,
    0x70, 0x07, 0x07, 0x01, 0x00, 0x04, 0x6e, 0x65, 0x78, 0x74, 0x02, 0x04,
    0x01, 0x00, 0x00, 0x00, 0x06, 0x26, 0x03, 0x00, 0x02, 0x01, 0x00, 0x03,
    0x6d, 0x65, 0x6d, 0x00, 0x00, 0x01, 0x00, 0x07, 0x72, 0x65, 0x61, 0x6c,
    0x6c, 0x6f, 0x63, 0x01, 0x00, 0x00, 0x0d, 0x67, 0x65, 0x74, 0x2d, 0x61,
    0x72, 0x67, 0x75, 0x6d, 0x65, 0x6e, 0x74, 0x73, 0x08, 0x09, 0x01, 0x01,
    0x00, 0x00, 0x02, 0x03, 0x00, 0x04, 0x00, 0x01, 0x5b, 0x00, 0x61, 0x73,
    0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x60, 0x01, 0x7f, 0x00,
    0x60, 0x00, 0x00, 0x02, 0x11, 0x02, 0x00, 0x03, 0x6d, 0x65, 0x6d, 0x02,
    0x00, 0x01, 0x00, 0x04, 0x61, 0x72, 0x67, 0x73, 0x00, 0x00, 0x03, 0x02,
    0x01, 0x01, 0x08, 0x01, 0x01, 0x0a, 0x12, 0x01, 0x10, 0x00, 0x41, 0x00,
    0x10, 0x00, 0x41, 0x04, 0x28, 0x02, 0x00, 0x45, 0x04, 0x40, 0x00, 0x0b,
    0x0b, 0x00, 0x19, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02, 0x01, 0x4d,
    0x01, 0x0e, 0x02, 0x00, 0x04, 0x61, 0x72, 0x67, 0x73, 0x01, 0x05, 0x73,
    0x74, 0x61, 0x72, 0x74, 0x02, 0x16, 0x02, 0x01, 0x02, 0x03, 0x6d, 0x65,
    0x6d, 0x02, 0x00, 0x04, 0x61, 0x72, 0x67, 0x73, 0x00, 0x01, 0x00, 0x01,
    0x01, 0x00, 0x12, 0x01, 0x00, 0x56, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f,
    0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x12, 0x00,
    0x00, 0x02, 0x00, 0x07, 0x72, 0x65, 0x61, 0x6c, 0x6c, 0x6f, 0x63, 0x01,
    0x04, 0x61, 0x72, 0x67, 0x73, 0x01, 0x08, 0x00, 0x02, 0x01, 0x00, 0x03,
    0x6d, 0x65, 0x6d, 0x01, 0x0e, 0x00, 0x11, 0x02, 0x00, 0x06, 0x4d, 0x65,
    0x6d, 0x6f, 0x72, 0x79, 0x01, 0x01, 0x4d, 0x01, 0x0e, 0x00, 0x12, 0x02,
    0x00, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x01, 0x6d, 0x01,
    0x07, 0x05, 0x01, 0x00, 0x03, 0x65, 0x6e, 0x76};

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

std::string startWasiPath() {
  static std::string Path;
  if (Path.empty()) {
    Path = writeWasmToFile(StartWasiWasm.data(), StartWasiWasm.size(),
                           "start_wasi.wasm");
  }
  return Path;
}

std::string linkedStartPath() {
  static std::string Path;
  if (Path.empty()) {
    Path = writeWasmToFile(LinkedStartWasm.data(), LinkedStartWasm.size(),
                           "linked_start.wasm");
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
    EXPECT_TRUE(containsAll(R.Stdout, {"func[0] size=2 <f>"}));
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
    EXPECT_TRUE(containsAll(RepeatedResult.Stdout, {"func[0] size=2 <f>"}));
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
    auto TrailingResult = callParseCaptureStdout({TrailingPath.c_str()});
    ASSERT_EQ(TrailingResult.ExitCode, EXIT_SUCCESS);
    EXPECT_TRUE(containsAll(TrailingResult.Stdout, {"func[0] size=2"}));
    EXPECT_EQ(TrailingResult.Stdout.find("<f>"), std::string::npos);
#endif
    std::filesystem::remove(TrailingPath);
  }
}

#if !WASMEDGE_OS_WINDOWS
TEST(DriverToolTest, ParseOutput) {
  // Test the output of the parse subcommand.
  //
  //   1.  Section headers.
  //   2.  Name annotations.
  //   3.  Imports and exports.
  //   4.  Global init expressions.
  //   5.  Minimal module empty counts.
  //   6.  Table memory start element data.
  //   7.  Imported tag type.
  //   8.  Tag section.

  // Section headers.
  {
    auto R = callParseCaptureStdout({parseTestPath().c_str()});
    ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
    EXPECT_TRUE(containsAll(
        R.Stdout,
        {"file format wasm 0x1", "Section Details:", "Type[4]:", "Import[5]:",
         "Function[4]:", "Global[6]:", "Export[12]:", "Code[4]:", "Custom:"}));
  }

  // Name annotations.
  {
    auto R = callParseCaptureStdout({parseTestPath().c_str()});
    ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
    EXPECT_TRUE(containsAll(
        R.Stdout, {"<imported_func>", "<nop_func>", "<add_func>", "<swap_func>",
                   "<call_import>", "<imported_g_mut>", "<imported_g_const>",
                   "<g_i32>", "<g_f64>", "<g_mut_local>", "- name: \"name\""}));
  }

  // Imports and exports.
  {
    auto R = callParseCaptureStdout({parseTestPath().c_str()});
    ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
    EXPECT_TRUE(containsAll(
        R.Stdout, {"<- env.log", "<- env.memory", "<- env.table",
                   "<- env.g_mut", "<- env.g_const", "-> \"nop_func\"",
                   "-> \"add_func\"", "-> \"swap_func\"", "-> \"call_import\"",
                   "-> \"memory\"", "-> \"table\"", "-> \"g_i32\""}));
  }

  // Global init expressions.
  {
    auto R = callParseCaptureStdout({parseTestPath().c_str()});
    ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
    EXPECT_TRUE(
        containsAll(R.Stdout, {"init i32=42", "init i64=100",
                               "init f32=", "init f64=", "init global.get 1"}));
  }

  // Minimal module empty counts.
  {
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

  // Table memory start element data.
  {
    auto R = callParseCaptureStdout({sectionsTestPath().c_str()});
    ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
    EXPECT_TRUE(containsAll(
        R.Stdout,
        {"Table[1]:", " - table[0] type=ref_null func initial=2 max=3",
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

  // Imported tag type.
  {
    auto R = callParseCaptureStdout({tagImportTestPath().c_str()});
    ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
    EXPECT_TRUE(
        containsAll(R.Stdout, {"Import[1]:", " - tag[0] sig=0 <- env.tag"}));
  }

  // Tag section.
  {
    auto R = callParseCaptureStdout({tagSectionTestPath().c_str()});
    ASSERT_EQ(R.ExitCode, EXIT_SUCCESS);
    EXPECT_TRUE(containsAll(R.Stdout, {"Tag[1]:", " - tag[0] sig=0"}));
    EXPECT_TRUE(
        containsNone(R.Stdout, {"Table[", "Memory[", "Start:", "Element[",
                                "DataCount section", "Data["}));
  }
}
#endif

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
  //   11. Component commands.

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

  // Component commands.
  {
    // (component
    //   (core module (;0;)
    //     (type (;0;) (func (result i32)))
    //     (export "run" (func 0))
    //     (func (;0;) (type 0) (result i32)
    //       i32.const 0
    //     )
    //   )
    //   (core instance (;0;) (instantiate 0))
    //   (type (;0;) (result))
    //   (type (;1;) (func (result 0)))
    //   (alias core export 0 "run" (core func (;0;)))
    //   (func (;0;) (type 1) (canon lift (core func 0)))
    //   (instance (;0;)
    //     (export "run" (func 0))
    //   )
    //   (export (;1;) "wasi:cli/run@0.2.0" (instance 0))
    // )
    const std::array<uint8_t, 119> CommandWasm{
        0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x01, 0x24, 0x00, 0x61,
        0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60, 0x00, 0x01,
        0x7f, 0x03, 0x02, 0x01, 0x00, 0x07, 0x07, 0x01, 0x03, 0x72, 0x75, 0x6e,
        0x00, 0x00, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x41, 0x00, 0x0b, 0x02, 0x04,
        0x01, 0x00, 0x00, 0x00, 0x07, 0x08, 0x02, 0x6a, 0x00, 0x00, 0x40, 0x00,
        0x00, 0x00, 0x06, 0x09, 0x01, 0x00, 0x00, 0x01, 0x00, 0x03, 0x72, 0x75,
        0x6e, 0x08, 0x06, 0x01, 0x00, 0x00, 0x00, 0x00, 0x01, 0x05, 0x0a, 0x01,
        0x01, 0x01, 0x00, 0x03, 0x72, 0x75, 0x6e, 0x01, 0x00, 0x0b, 0x18, 0x01,
        0x00, 0x12, 0x77, 0x61, 0x73, 0x69, 0x3a, 0x63, 0x6c, 0x69, 0x2f, 0x72,
        0x75, 0x6e, 0x40, 0x30, 0x2e, 0x32, 0x2e, 0x30, 0x05, 0x00, 0x00};

    std::string PathStr =
        writeWasmToFile(CommandWasm.data(), CommandWasm.size(), "command.wasm");
    const char *Path = PathStr.c_str();

    EXPECT_EQ(callRun({"--enable-component", Path, "arg"}), EXIT_SUCCESS);
    EXPECT_EQ(callRun({"--enable-component", "--env", "A=b", Path}),
              EXIT_SUCCESS);
    // A component reads its arguments and its environment as strings.
    EXPECT_NE(callRun({"--enable-component", Path, "\xff"}), EXIT_SUCCESS);
    EXPECT_NE(callRun({"--enable-component", "--env", "A=\xff", Path}),
              EXIT_SUCCESS);
    EXPECT_NE(callRun({"--enable-component", "--dir", "\xff:.", Path}),
              EXIT_SUCCESS);
    std::filesystem::remove(Path);

    // A component whose core start function reads its arguments:
    // (component
    //   (type (;0;)
    //     (instance
    //       (type (;0;) (list string))
    //       (type (;1;) (func (result 0)))
    //       (export (;0;) "get-arguments" (func (type 1)))
    //     )
    //   )
    //   (import "wasi:cli/environment@0.2.0" (instance (;0;) (type 0)))
    //   (core module (;0;)
    //     (type (;0;) (func (param i32 i32 i32 i32) (result i32)))
    //     (memory (;0;) 1)
    //     (global (;0;) (mut i32) i32.const 1024)
    //     (export "mem" (memory 0))
    //     (export "realloc" (func 0))
    //     (func (;0;) (type 0) (param i32 i32 i32 i32) (result i32)
    //       (local i32)
    //       global.get 0
    //       local.set 4
    //       global.get 0
    //       local.get 3
    //       i32.add
    //       global.set 0
    //       local.get 4
    //     )
    //   )
    //   (core instance (;0;) (instantiate 0))
    //   (alias export 0 "get-arguments" (func (;0;)))
    //   (alias core export 0 "mem" (core memory (;0;)))
    //   (alias core export 0 "realloc" (core func (;0;)))
    //   (core func (;1;) (canon lower (func 0) (memory 0) (realloc 0)))
    //   (core module (;1;)
    //     (type (;0;) (func (param i32)))
    //     (type (;1;) (func))
    //     (type (;2;) (func (result i32)))
    //     (import "" "mem" (memory (;0;) 1))
    //     (import "" "args" (func (;0;) (type 0) (param i32)))
    //     (global (;0;) (mut i32) i32.const 0)
    //     (export "run" (func 2))
    //     (start 1)
    //     (func (;1;) (type 1)
    //       i32.const 0
    //       call 0
    //       i32.const 4
    //       i32.load
    //       global.set 0
    //     )
    //     (func (;2;) (type 2) (result i32)
    //       global.get 0
    //       i32.eqz
    //     )
    //   )
    //   (alias core export 0 "mem" (core memory (;1;)))
    //   (core instance (;1;)
    //     (export "mem" (memory 1))
    //     (export "args" (func 1))
    //   )
    //   (core instance (;2;) (instantiate 1
    //       (with "" (instance 1))
    //     )
    //   )
    //   (type (;1;) (result))
    //   (type (;2;) (func (result 1)))
    //   (alias core export 2 "run" (core func (;2;)))
    //   (func (;1;) (type 2) (canon lift (core func 2)))
    //   (instance (;1;)
    //     (export "run" (func 1))
    //   )
    //   (export (;2;) "wasi:cli/run@0.2.0" (instance 1))
    // )
    const std::array<uint8_t, 401> StartWasm{
        0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x1d, 0x01, 0x42,
        0x03, 0x01, 0x70, 0x73, 0x01, 0x40, 0x00, 0x00, 0x00, 0x04, 0x00, 0x0d,
        0x67, 0x65, 0x74, 0x2d, 0x61, 0x72, 0x67, 0x75, 0x6d, 0x65, 0x6e, 0x74,
        0x73, 0x01, 0x01, 0x0a, 0x1f, 0x01, 0x00, 0x1a, 0x77, 0x61, 0x73, 0x69,
        0x3a, 0x63, 0x6c, 0x69, 0x2f, 0x65, 0x6e, 0x76, 0x69, 0x72, 0x6f, 0x6e,
        0x6d, 0x65, 0x6e, 0x74, 0x40, 0x30, 0x2e, 0x32, 0x2e, 0x30, 0x05, 0x00,
        0x01, 0x4d, 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09,
        0x01, 0x60, 0x04, 0x7f, 0x7f, 0x7f, 0x7f, 0x01, 0x7f, 0x03, 0x02, 0x01,
        0x00, 0x05, 0x03, 0x01, 0x00, 0x01, 0x06, 0x07, 0x01, 0x7f, 0x01, 0x41,
        0x80, 0x08, 0x0b, 0x07, 0x11, 0x02, 0x03, 0x6d, 0x65, 0x6d, 0x02, 0x00,
        0x07, 0x72, 0x65, 0x61, 0x6c, 0x6c, 0x6f, 0x63, 0x00, 0x00, 0x0a, 0x13,
        0x01, 0x11, 0x01, 0x01, 0x7f, 0x23, 0x00, 0x21, 0x04, 0x23, 0x00, 0x20,
        0x03, 0x6a, 0x24, 0x00, 0x20, 0x04, 0x0b, 0x02, 0x04, 0x01, 0x00, 0x00,
        0x00, 0x06, 0x26, 0x03, 0x01, 0x00, 0x00, 0x0d, 0x67, 0x65, 0x74, 0x2d,
        0x61, 0x72, 0x67, 0x75, 0x6d, 0x65, 0x6e, 0x74, 0x73, 0x00, 0x02, 0x01,
        0x00, 0x03, 0x6d, 0x65, 0x6d, 0x00, 0x00, 0x01, 0x00, 0x07, 0x72, 0x65,
        0x61, 0x6c, 0x6c, 0x6f, 0x63, 0x08, 0x09, 0x01, 0x01, 0x00, 0x00, 0x02,
        0x03, 0x00, 0x04, 0x00, 0x01, 0x59, 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00,
        0x00, 0x00, 0x01, 0x0c, 0x03, 0x60, 0x01, 0x7f, 0x00, 0x60, 0x00, 0x00,
        0x60, 0x00, 0x01, 0x7f, 0x02, 0x11, 0x02, 0x00, 0x03, 0x6d, 0x65, 0x6d,
        0x02, 0x00, 0x01, 0x00, 0x04, 0x61, 0x72, 0x67, 0x73, 0x00, 0x00, 0x03,
        0x03, 0x02, 0x01, 0x02, 0x06, 0x06, 0x01, 0x7f, 0x01, 0x41, 0x00, 0x0b,
        0x07, 0x07, 0x01, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x02, 0x08, 0x01, 0x01,
        0x0a, 0x15, 0x02, 0x0d, 0x00, 0x41, 0x00, 0x10, 0x00, 0x41, 0x04, 0x28,
        0x02, 0x00, 0x24, 0x00, 0x0b, 0x05, 0x00, 0x23, 0x00, 0x45, 0x0b, 0x06,
        0x09, 0x01, 0x00, 0x02, 0x01, 0x00, 0x03, 0x6d, 0x65, 0x6d, 0x02, 0x16,
        0x02, 0x01, 0x02, 0x03, 0x6d, 0x65, 0x6d, 0x02, 0x01, 0x04, 0x61, 0x72,
        0x67, 0x73, 0x00, 0x01, 0x00, 0x01, 0x01, 0x00, 0x12, 0x01, 0x07, 0x08,
        0x02, 0x6a, 0x00, 0x00, 0x40, 0x00, 0x00, 0x01, 0x06, 0x09, 0x01, 0x00,
        0x00, 0x01, 0x02, 0x03, 0x72, 0x75, 0x6e, 0x08, 0x06, 0x01, 0x00, 0x00,
        0x02, 0x00, 0x02, 0x05, 0x0a, 0x01, 0x01, 0x01, 0x00, 0x03, 0x72, 0x75,
        0x6e, 0x01, 0x01, 0x0b, 0x18, 0x01, 0x00, 0x12, 0x77, 0x61, 0x73, 0x69,
        0x3a, 0x63, 0x6c, 0x69, 0x2f, 0x72, 0x75, 0x6e, 0x40, 0x30, 0x2e, 0x32,
        0x2e, 0x30, 0x05, 0x01, 0x00};

    std::string StartStr =
        writeWasmToFile(StartWasm.data(), StartWasm.size(), "start.wasm");
    // The environment is there before the component is instantiated.
    EXPECT_EQ(callRun({"--enable-component", StartStr.c_str(), "arg"}),
              EXIT_SUCCESS);
    // A linked component finds the WASI state as it starts, too.
    const std::string LinkedArg = "linked:" + linkedStartPath();
    EXPECT_EQ(callRun({"--enable-component", "--module", LinkedArg.c_str(),
                       StartStr.c_str(), "arg"}),
              EXIT_SUCCESS);
    std::filesystem::remove(StartStr);

    // A component that writes to the standard output until that fails:
    // (component
    //   (import "wasi:io/streams@0.2.0" (instance $streams
    //     (export "error" (type $e (sub resource)))
    //     (export "output-stream" (type $os (sub resource)))
    //     (type $se0 (variant (case "last-operation-failed" (own $e))
    //       (case "closed")))
    //     (export "stream-error" (type $se (eq $se0)))
    //     (export "[method]output-stream.blocking-write-and-flush"
    //       (func (param "self" (borrow $os)) (param "contents" (list u8))
    //         (result (result (error $se)))))))
    //   (alias export $streams "output-stream" (type $os))
    //   (import "wasi:cli/stdout@0.2.0" (instance $stdout
    //     (alias outer 1 $os (type $o))
    //     (export "get-stdout" (func (result (own $o))))))
    //   (core module $Memory (memory (export "mem") 1))
    //   (core instance $memory (instantiate $Memory))
    //   (alias core export $memory "mem" (core memory $mem))
    //   (core func $get-stdout (canon lower (func $stdout "get-stdout")))
    //   (core func $write (canon lower
    //     (func $streams "[method]output-stream.blocking-write-and-flush")
    //     (memory $mem)))
    //   (core module $M
    //     (import "" "mem" (memory 1))
    //     (import "" "get-stdout" (func $get-stdout (result i32)))
    //     (import "" "write" (func $write (param i32 i32 i32 i32)))
    //     ;; Write to the standard output until it fails: succeed when the
    //     ;; stream reports that it is closed.
    //     (func (export "run") (result i32)
    //       (local $out i32)
    //       (local.set $out (call $get-stdout))
    //       (loop $again
    //         (call $write (local.get $out) (i32.const 0) (i32.const 1)
    //           (i32.const 16))
    //         (br_if $again (i32.eqz (i32.load8_u (i32.const 16)))))
    //       (i32.ne (i32.load8_u (i32.const 20)) (i32.const 1)))
    //     (data (i32.const 0) "~"))
    //   (core instance $m (instantiate $M (with "" (instance
    //     (export "mem" (memory $mem))
    //     (export "get-stdout" (func $get-stdout))
    //     (export "write" (func $write))))))
    //   (type $r (result))
    //   (func $run (result $r) (canon lift (core func $m "run")))
    //   (instance $run-inst (export "run" (func $run)))
    //   (export "wasi:cli/run@0.2.0" (instance $run-inst)))
    const std::array<uint8_t, 849> ClosedWasm{
        0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0xac, 0x01, 0x01,
        0x42, 0x0a, 0x04, 0x00, 0x05, 0x65, 0x72, 0x72, 0x6f, 0x72, 0x03, 0x01,
        0x04, 0x00, 0x0d, 0x6f, 0x75, 0x74, 0x70, 0x75, 0x74, 0x2d, 0x73, 0x74,
        0x72, 0x65, 0x61, 0x6d, 0x03, 0x01, 0x01, 0x69, 0x00, 0x01, 0x71, 0x02,
        0x15, 0x6c, 0x61, 0x73, 0x74, 0x2d, 0x6f, 0x70, 0x65, 0x72, 0x61, 0x74,
        0x69, 0x6f, 0x6e, 0x2d, 0x66, 0x61, 0x69, 0x6c, 0x65, 0x64, 0x01, 0x02,
        0x00, 0x06, 0x63, 0x6c, 0x6f, 0x73, 0x65, 0x64, 0x00, 0x00, 0x04, 0x00,
        0x0c, 0x73, 0x74, 0x72, 0x65, 0x61, 0x6d, 0x2d, 0x65, 0x72, 0x72, 0x6f,
        0x72, 0x03, 0x00, 0x03, 0x01, 0x68, 0x01, 0x01, 0x70, 0x7d, 0x01, 0x6a,
        0x00, 0x01, 0x04, 0x01, 0x40, 0x02, 0x04, 0x73, 0x65, 0x6c, 0x66, 0x05,
        0x08, 0x63, 0x6f, 0x6e, 0x74, 0x65, 0x6e, 0x74, 0x73, 0x06, 0x00, 0x07,
        0x04, 0x00, 0x2e, 0x5b, 0x6d, 0x65, 0x74, 0x68, 0x6f, 0x64, 0x5d, 0x6f,
        0x75, 0x74, 0x70, 0x75, 0x74, 0x2d, 0x73, 0x74, 0x72, 0x65, 0x61, 0x6d,
        0x2e, 0x62, 0x6c, 0x6f, 0x63, 0x6b, 0x69, 0x6e, 0x67, 0x2d, 0x77, 0x72,
        0x69, 0x74, 0x65, 0x2d, 0x61, 0x6e, 0x64, 0x2d, 0x66, 0x6c, 0x75, 0x73,
        0x68, 0x01, 0x08, 0x0a, 0x1a, 0x01, 0x00, 0x15, 0x77, 0x61, 0x73, 0x69,
        0x3a, 0x69, 0x6f, 0x2f, 0x73, 0x74, 0x72, 0x65, 0x61, 0x6d, 0x73, 0x40,
        0x30, 0x2e, 0x32, 0x2e, 0x30, 0x05, 0x00, 0x06, 0x12, 0x01, 0x03, 0x00,
        0x00, 0x0d, 0x6f, 0x75, 0x74, 0x70, 0x75, 0x74, 0x2d, 0x73, 0x74, 0x72,
        0x65, 0x61, 0x6d, 0x07, 0x1f, 0x01, 0x42, 0x04, 0x02, 0x03, 0x02, 0x01,
        0x01, 0x01, 0x69, 0x00, 0x01, 0x40, 0x00, 0x00, 0x01, 0x04, 0x00, 0x0a,
        0x67, 0x65, 0x74, 0x2d, 0x73, 0x74, 0x64, 0x6f, 0x75, 0x74, 0x01, 0x02,
        0x0a, 0x1a, 0x01, 0x00, 0x15, 0x77, 0x61, 0x73, 0x69, 0x3a, 0x63, 0x6c,
        0x69, 0x2f, 0x73, 0x74, 0x64, 0x6f, 0x75, 0x74, 0x40, 0x30, 0x2e, 0x32,
        0x2e, 0x30, 0x05, 0x02, 0x01, 0x26, 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00,
        0x00, 0x00, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0x07, 0x01, 0x03, 0x6d,
        0x65, 0x6d, 0x02, 0x00, 0x00, 0x0e, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x00,
        0x07, 0x06, 0x4d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x04, 0x01, 0x00,
        0x00, 0x00, 0x06, 0x17, 0x02, 0x00, 0x02, 0x01, 0x00, 0x03, 0x6d, 0x65,
        0x6d, 0x01, 0x00, 0x01, 0x0a, 0x67, 0x65, 0x74, 0x2d, 0x73, 0x74, 0x64,
        0x6f, 0x75, 0x74, 0x08, 0x05, 0x01, 0x01, 0x00, 0x00, 0x00, 0x06, 0x33,
        0x01, 0x01, 0x00, 0x00, 0x2e, 0x5b, 0x6d, 0x65, 0x74, 0x68, 0x6f, 0x64,
        0x5d, 0x6f, 0x75, 0x74, 0x70, 0x75, 0x74, 0x2d, 0x73, 0x74, 0x72, 0x65,
        0x61, 0x6d, 0x2e, 0x62, 0x6c, 0x6f, 0x63, 0x6b, 0x69, 0x6e, 0x67, 0x2d,
        0x77, 0x72, 0x69, 0x74, 0x65, 0x2d, 0x61, 0x6e, 0x64, 0x2d, 0x66, 0x6c,
        0x75, 0x73, 0x68, 0x08, 0x07, 0x01, 0x01, 0x00, 0x01, 0x01, 0x03, 0x00,
        0x01, 0xae, 0x01, 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01,
        0x0c, 0x02, 0x60, 0x00, 0x01, 0x7f, 0x60, 0x04, 0x7f, 0x7f, 0x7f, 0x7f,
        0x00, 0x02, 0x20, 0x03, 0x00, 0x03, 0x6d, 0x65, 0x6d, 0x02, 0x00, 0x01,
        0x00, 0x0a, 0x67, 0x65, 0x74, 0x2d, 0x73, 0x74, 0x64, 0x6f, 0x75, 0x74,
        0x00, 0x00, 0x00, 0x05, 0x77, 0x72, 0x69, 0x74, 0x65, 0x00, 0x01, 0x03,
        0x02, 0x01, 0x00, 0x07, 0x07, 0x01, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x02,
        0x0a, 0x27, 0x01, 0x25, 0x01, 0x01, 0x7f, 0x10, 0x00, 0x21, 0x00, 0x03,
        0x40, 0x20, 0x00, 0x41, 0x00, 0x41, 0x01, 0x41, 0x10, 0x10, 0x01, 0x41,
        0x10, 0x2d, 0x00, 0x00, 0x45, 0x0d, 0x00, 0x0b, 0x41, 0x14, 0x2d, 0x00,
        0x00, 0x41, 0x01, 0x47, 0x0b, 0x0b, 0x07, 0x01, 0x00, 0x41, 0x00, 0x0b,
        0x01, 0x7e, 0x00, 0x35, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02, 0x01,
        0x4d, 0x01, 0x14, 0x02, 0x00, 0x0a, 0x67, 0x65, 0x74, 0x2d, 0x73, 0x74,
        0x64, 0x6f, 0x75, 0x74, 0x01, 0x05, 0x77, 0x72, 0x69, 0x74, 0x65, 0x02,
        0x08, 0x01, 0x02, 0x01, 0x00, 0x03, 0x6f, 0x75, 0x74, 0x03, 0x0a, 0x01,
        0x02, 0x01, 0x00, 0x05, 0x61, 0x67, 0x61, 0x69, 0x6e, 0x02, 0x24, 0x02,
        0x01, 0x03, 0x03, 0x6d, 0x65, 0x6d, 0x02, 0x00, 0x0a, 0x67, 0x65, 0x74,
        0x2d, 0x73, 0x74, 0x64, 0x6f, 0x75, 0x74, 0x00, 0x00, 0x05, 0x77, 0x72,
        0x69, 0x74, 0x65, 0x00, 0x01, 0x00, 0x01, 0x01, 0x00, 0x12, 0x01, 0x07,
        0x08, 0x02, 0x6a, 0x00, 0x00, 0x40, 0x00, 0x00, 0x03, 0x06, 0x09, 0x01,
        0x00, 0x00, 0x01, 0x02, 0x03, 0x72, 0x75, 0x6e, 0x08, 0x06, 0x01, 0x00,
        0x00, 0x02, 0x00, 0x04, 0x05, 0x0a, 0x01, 0x01, 0x01, 0x00, 0x03, 0x72,
        0x75, 0x6e, 0x01, 0x02, 0x0b, 0x18, 0x01, 0x00, 0x12, 0x77, 0x61, 0x73,
        0x69, 0x3a, 0x63, 0x6c, 0x69, 0x2f, 0x72, 0x75, 0x6e, 0x40, 0x30, 0x2e,
        0x32, 0x2e, 0x30, 0x05, 0x02, 0x00, 0x00, 0x84, 0x01, 0x0e, 0x63, 0x6f,
        0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65,
        0x01, 0x16, 0x00, 0x00, 0x02, 0x00, 0x0a, 0x67, 0x65, 0x74, 0x2d, 0x73,
        0x74, 0x64, 0x6f, 0x75, 0x74, 0x01, 0x05, 0x77, 0x72, 0x69, 0x74, 0x65,
        0x01, 0x08, 0x00, 0x02, 0x01, 0x00, 0x03, 0x6d, 0x65, 0x6d, 0x01, 0x0e,
        0x00, 0x11, 0x02, 0x00, 0x06, 0x4d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x01,
        0x01, 0x4d, 0x01, 0x0e, 0x00, 0x12, 0x02, 0x00, 0x06, 0x6d, 0x65, 0x6d,
        0x6f, 0x72, 0x79, 0x02, 0x01, 0x6d, 0x01, 0x07, 0x01, 0x01, 0x02, 0x03,
        0x72, 0x75, 0x6e, 0x01, 0x09, 0x03, 0x02, 0x01, 0x02, 0x6f, 0x73, 0x03,
        0x01, 0x72, 0x01, 0x1d, 0x05, 0x03, 0x00, 0x07, 0x73, 0x74, 0x72, 0x65,
        0x61, 0x6d, 0x73, 0x01, 0x06, 0x73, 0x74, 0x64, 0x6f, 0x75, 0x74, 0x02,
        0x08, 0x72, 0x75, 0x6e, 0x2d, 0x69, 0x6e, 0x73, 0x74};

    std::string ClosedStr =
        writeWasmToFile(ClosedWasm.data(), ClosedWasm.size(), "closed.wasm");
#if !WASMEDGE_OS_WINDOWS
    // The reader of the standard output leaves while the component writes.
    {
      int Pipe[2];
      ASSERT_EQ(pipe(Pipe), 0);
      fflush(stdout);
      int SavedStdout = dup(STDOUT_FILENO);
      dup2(Pipe[1], STDOUT_FILENO);
      close(Pipe[1]);
      std::thread Reader([&Pipe]() {
        char Byte = 0;
        while (read(Pipe[0], &Byte, 1) == 1 && Byte != '~') {
        }
        close(Pipe[0]);
      });
      const int Ret = callRun({"--enable-component", ClosedStr.c_str()});
      dup2(SavedStdout, STDOUT_FILENO);
      close(SavedStdout);
      Reader.join();
      EXPECT_EQ(Ret, EXIT_SUCCESS);
    }
#endif
    std::filesystem::remove(ClosedStr);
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
