// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/vm/ThreadTest.cpp - Multithread test ----------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains tests for running Executor in parallel.
///
//===----------------------------------------------------------------------===//

#include "common/defines.h"
#include "common/filesystem.h"
#include "common/spdlog.h"
#include "system/fault.h"
#include "vm/vm.h"

#ifdef WASMEDGE_USE_LLVM
#include "../llvm/ScopedTempDirectory.h"
#include "llvm/codegen.h"
#include "llvm/compiler.h"
#endif

#include "gtest/gtest.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::literals;

TEST(ThreadTest, AtomicWaitNotify) {
  // Test memory.atomic.wait and memory.atomic.notify.
  //
  //   1.  On a 32-bit memory.
  //   2.  On a 64-bit memory.

  // On a 32-bit memory.
  {
    // (module
    //   (memory (export "memory") 1 1 shared)
    //   (func (export "notify") (param i32 i32) (result i32)
    //     (memory.atomic.notify (local.get 0) (local.get 1)))
    //   (func (export "wait32") (param i32 i32 i64) (result i32)
    //     (memory.atomic.wait32 (local.get 0) (local.get 1) (local.get 2)))
    //   (func (export "wait64") (param i32 i64 i64) (result i32)
    //     (memory.atomic.wait64 (local.get 0) (local.get 1) (local.get 2))))
    std::array<WasmEdge::Byte, 122> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x15, 0x03, 0x60,
        0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x60, 0x03, 0x7f, 0x7f, 0x7e, 0x01, 0x7f,
        0x60, 0x03, 0x7f, 0x7e, 0x7e, 0x01, 0x7f, 0x03, 0x04, 0x03, 0x00, 0x01,
        0x02, 0x05, 0x04, 0x01, 0x03, 0x01, 0x01, 0x07, 0x25, 0x04, 0x06, 0x6d,
        0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00, 0x06, 0x6e, 0x6f, 0x74, 0x69,
        0x66, 0x79, 0x00, 0x00, 0x06, 0x77, 0x61, 0x69, 0x74, 0x33, 0x32, 0x00,
        0x01, 0x06, 0x77, 0x61, 0x69, 0x74, 0x36, 0x34, 0x00, 0x02, 0x0a, 0x26,
        0x03, 0x0a, 0x00, 0x20, 0x00, 0x20, 0x01, 0xfe, 0x00, 0x02, 0x00, 0x0b,
        0x0c, 0x00, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0xfe, 0x01, 0x02, 0x00,
        0x0b, 0x0c, 0x00, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0xfe, 0x02, 0x03,
        0x00, 0x0b};
    std::vector<WasmEdge::RunMode> Modes{WasmEdge::RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
    Modes.push_back(WasmEdge::RunMode::JIT);
#endif
    for (const auto Mode : Modes) {
      SCOPED_TRACE(static_cast<unsigned>(Mode));
      WasmEdge::Configure Conf;
      Conf.addProposal(WasmEdge::Proposal::Threads);
      Conf.getRuntimeConfigure().setRunMode(Mode);
      WasmEdge::VM::VM VM(Conf);
      ASSERT_TRUE(VM.loadWasm(Wasm));
      ASSERT_TRUE(VM.validate());
      ASSERT_TRUE(VM.instantiate());
      for (const auto Name : {"notify"sv, "wait32"sv, "wait64"sv}) {
        const auto *FuncInst = VM.getActiveModule()->findFuncExports(Name);
        ASSERT_NE(FuncInst, nullptr) << Name;
        EXPECT_EQ(FuncInst->isCompiledFunction(),
                  Mode == WasmEdge::RunMode::JIT)
            << Name;
      }
      {
        auto Result = VM.execute("notify",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT32_C(4), UINT32_C(1)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I32)});
        ASSERT_TRUE(Result);
        ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(0));
      }
      {
        auto Result = VM.execute("notify",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT32_C(65532), UINT32_C(1)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I32)});
        ASSERT_TRUE(Result);
        ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(0));
      }
      {
        auto Result = VM.execute("notify",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT32_C(65533), UINT32_C(1)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I32)});
        ASSERT_FALSE(Result);
        EXPECT_EQ(Result.error(),
                  WasmEdge::ErrCode::Value::UnalignedAtomicAccess);
      }
      {
        auto Result = VM.execute("notify",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT32_C(65536), UINT32_C(1)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I32)});
        ASSERT_FALSE(Result);
        EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
      }
      {
        auto Result = VM.execute("wait32",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT32_C(65532), UINT32_C(1), UINT64_C(0)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I32),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64)});
        ASSERT_TRUE(Result);
        ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(1));
      }
      {
        auto Result = VM.execute("wait32",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT32_C(0), UINT32_C(0), UINT64_C(0)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I32),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64)});
        ASSERT_TRUE(Result);
        ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(2));
      }
      {
        auto Result = VM.execute("wait32",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT32_C(65533), UINT32_C(1), UINT64_C(0)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I32),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64)});
        ASSERT_FALSE(Result);
        EXPECT_EQ(Result.error(),
                  WasmEdge::ErrCode::Value::UnalignedAtomicAccess);
      }
      {
        auto Result = VM.execute("wait32",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT32_C(65536), UINT32_C(1), UINT64_C(0)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I32),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64)});
        ASSERT_FALSE(Result);
        EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
      }
      {
        auto Result = VM.execute("wait64",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT32_C(65528), UINT64_C(1), UINT64_C(0)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64)});
        ASSERT_TRUE(Result);
        ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(1));
      }
      {
        auto Result = VM.execute("wait64",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT32_C(65532), UINT64_C(1), UINT64_C(0)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64)});
        ASSERT_FALSE(Result);
        EXPECT_EQ(Result.error(),
                  WasmEdge::ErrCode::Value::UnalignedAtomicAccess);
      }
      {
        auto Result = VM.execute("wait64",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT32_C(65536), UINT64_C(1), UINT64_C(0)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64)});
        ASSERT_FALSE(Result);
        EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
      }
    }
  }

  // On a 64-bit memory.
  {
    // (module
    //   (memory (export "memory") i64 1 1 shared)
    //   (func (export "notify") (param i64 i32) (result i32)
    //     (memory.atomic.notify (local.get 0) (local.get 1)))
    //   (func (export "notify-offset") (param i64 i32) (result i32)
    //     (memory.atomic.notify offset=4 (local.get 0) (local.get 1)))
    //   (func (export "notify-wrapped-count") (param i64) (result i32)
    //     (memory.atomic.notify (local.get 0)
    //       (i32.wrap_i64 (i64.const 8589934593))))
    //   (func (export "wait32") (param i64 i32 i64) (result i32)
    //     (memory.atomic.wait32 (local.get 0) (local.get 1) (local.get 2)))
    //   (func (export "wait32-offset") (param i64 i32 i64) (result i32)
    //     (memory.atomic.wait32 offset=4
    //       (local.get 0) (local.get 1) (local.get 2)))
    //   (func (export "wait64") (param i64 i64 i64) (result i32)
    //     (memory.atomic.wait64 (local.get 0) (local.get 1) (local.get 2)))
    //   (func (export "wait64-offset") (param i64 i64 i64) (result i32)
    //     (memory.atomic.wait64 offset=8
    //       (local.get 0) (local.get 1) (local.get 2))))
    std::array<WasmEdge::Byte, 255> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x1a, 0x04, 0x60,
        0x02, 0x7e, 0x7f, 0x01, 0x7f, 0x60, 0x01, 0x7e, 0x01, 0x7f, 0x60, 0x03,
        0x7e, 0x7f, 0x7e, 0x01, 0x7f, 0x60, 0x03, 0x7e, 0x7e, 0x7e, 0x01, 0x7f,
        0x03, 0x08, 0x07, 0x00, 0x00, 0x01, 0x02, 0x02, 0x03, 0x03, 0x05, 0x04,
        0x01, 0x07, 0x01, 0x01, 0x07, 0x6c, 0x08, 0x06, 0x6d, 0x65, 0x6d, 0x6f,
        0x72, 0x79, 0x02, 0x00, 0x06, 0x6e, 0x6f, 0x74, 0x69, 0x66, 0x79, 0x00,
        0x00, 0x0d, 0x6e, 0x6f, 0x74, 0x69, 0x66, 0x79, 0x2d, 0x6f, 0x66, 0x66,
        0x73, 0x65, 0x74, 0x00, 0x01, 0x14, 0x6e, 0x6f, 0x74, 0x69, 0x66, 0x79,
        0x2d, 0x77, 0x72, 0x61, 0x70, 0x70, 0x65, 0x64, 0x2d, 0x63, 0x6f, 0x75,
        0x6e, 0x74, 0x00, 0x02, 0x06, 0x77, 0x61, 0x69, 0x74, 0x33, 0x32, 0x00,
        0x03, 0x0d, 0x77, 0x61, 0x69, 0x74, 0x33, 0x32, 0x2d, 0x6f, 0x66, 0x66,
        0x73, 0x65, 0x74, 0x00, 0x04, 0x06, 0x77, 0x61, 0x69, 0x74, 0x36, 0x34,
        0x00, 0x05, 0x0d, 0x77, 0x61, 0x69, 0x74, 0x36, 0x34, 0x2d, 0x6f, 0x66,
        0x66, 0x73, 0x65, 0x74, 0x00, 0x06, 0x0a, 0x5b, 0x07, 0x0a, 0x00, 0x20,
        0x00, 0x20, 0x01, 0xfe, 0x00, 0x02, 0x00, 0x0b, 0x0a, 0x00, 0x20, 0x00,
        0x20, 0x01, 0xfe, 0x00, 0x02, 0x04, 0x0b, 0x0f, 0x00, 0x20, 0x00, 0x42,
        0x81, 0x80, 0x80, 0x80, 0x20, 0xa7, 0xfe, 0x00, 0x02, 0x00, 0x0b, 0x0c,
        0x00, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0xfe, 0x01, 0x02, 0x00, 0x0b,
        0x0c, 0x00, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0xfe, 0x01, 0x02, 0x04,
        0x0b, 0x0c, 0x00, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0xfe, 0x02, 0x03,
        0x00, 0x0b, 0x0c, 0x00, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0xfe, 0x02,
        0x03, 0x08, 0x0b};
    std::vector<WasmEdge::RunMode> Modes{WasmEdge::RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
    Modes.push_back(WasmEdge::RunMode::JIT);
#endif
    for (const auto Mode : Modes) {
      SCOPED_TRACE(static_cast<unsigned>(Mode));
      WasmEdge::Configure Conf;
      Conf.addProposal(WasmEdge::Proposal::Threads);
      Conf.getRuntimeConfigure().setRunMode(Mode);
      WasmEdge::VM::VM VM(Conf);
      ASSERT_TRUE(VM.loadWasm(Wasm));
      ASSERT_TRUE(VM.validate());
      ASSERT_TRUE(VM.instantiate());
      for (const auto Name :
           {"notify"sv, "notify-offset"sv, "wait32"sv, "wait32-offset"sv,
            "wait64"sv, "wait64-offset"sv}) {
        const auto *FuncInst = VM.getActiveModule()->findFuncExports(Name);
        ASSERT_NE(FuncInst, nullptr) << Name;
        EXPECT_EQ(FuncInst->isCompiledFunction(),
                  Mode == WasmEdge::RunMode::JIT)
            << Name;
      }
      {
        auto Result = VM.execute("notify",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT64_C(4), UINT32_C(1)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I32)});
        ASSERT_TRUE(Result);
        ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(0));
      }
      {
        auto Result = VM.execute("notify",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT64_C(65532), UINT32_C(1)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I32)});
        ASSERT_TRUE(Result);
        ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(0));
      }
      {
        auto Result = VM.execute("notify",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT64_C(65533), UINT32_C(1)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I32)});
        ASSERT_FALSE(Result);
        EXPECT_EQ(Result.error(),
                  WasmEdge::ErrCode::Value::UnalignedAtomicAccess);
      }
      {
        auto Result = VM.execute("notify",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT64_C(65536), UINT32_C(1)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I32)});
        ASSERT_FALSE(Result);
        EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
      }
      {
        auto Result = VM.execute("notify-offset",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT64_C(65528), UINT32_C(1)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I32)});
        ASSERT_TRUE(Result);
        ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(0));
      }
      {
        auto Result = VM.execute("notify-offset",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT64_C(65532), UINT32_C(1)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I32)});
        ASSERT_FALSE(Result);
        EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
      }
      {
        auto Result = VM.execute("notify-offset",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT64_C(0xFFFFFFFFFFFFFFFC), UINT32_C(1)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I32)});
        ASSERT_FALSE(Result);
        EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
      }
      {
        auto Result = VM.execute("wait32",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT64_C(65532), UINT32_C(1), UINT64_C(0)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I32),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64)});
        ASSERT_TRUE(Result);
        ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(1));
      }
      {
        auto Result = VM.execute("wait32",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT64_C(0), UINT32_C(0), UINT64_C(0)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I32),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64)});
        ASSERT_TRUE(Result);
        ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(2));
      }
      {
        auto Result = VM.execute("wait32",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT64_C(65533), UINT32_C(1), UINT64_C(0)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I32),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64)});
        ASSERT_FALSE(Result);
        EXPECT_EQ(Result.error(),
                  WasmEdge::ErrCode::Value::UnalignedAtomicAccess);
      }
      {
        auto Result = VM.execute("wait32",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT64_C(65536), UINT32_C(1), UINT64_C(0)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I32),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64)});
        ASSERT_FALSE(Result);
        EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
      }
      {
        auto Result = VM.execute("wait32-offset",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT64_C(65528), UINT32_C(1), UINT64_C(0)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I32),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64)});
        ASSERT_TRUE(Result);
        ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(1));
      }
      {
        auto Result = VM.execute("wait32-offset",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT64_C(65532), UINT32_C(1), UINT64_C(0)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I32),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64)});
        ASSERT_FALSE(Result);
        EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
      }
      {
        auto Result = VM.execute(
            "wait32-offset",
            std::initializer_list<WasmEdge::ValVariant>{
                UINT64_C(0xFFFFFFFFFFFFFFFC), UINT32_C(1), UINT64_C(0)},
            {WasmEdge::ValType(WasmEdge::TypeCode::I64),
             WasmEdge::ValType(WasmEdge::TypeCode::I32),
             WasmEdge::ValType(WasmEdge::TypeCode::I64)});
        ASSERT_FALSE(Result);
        EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
      }
      {
        auto Result = VM.execute("wait64",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT64_C(65528), UINT64_C(1), UINT64_C(0)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64)});
        ASSERT_TRUE(Result);
        ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(1));
      }
      {
        auto Result = VM.execute("wait64",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT64_C(65532), UINT64_C(1), UINT64_C(0)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64)});
        ASSERT_FALSE(Result);
        EXPECT_EQ(Result.error(),
                  WasmEdge::ErrCode::Value::UnalignedAtomicAccess);
      }
      {
        auto Result = VM.execute("wait64",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT64_C(65536), UINT64_C(1), UINT64_C(0)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64)});
        ASSERT_FALSE(Result);
        EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
      }
      {
        auto Result = VM.execute("wait64-offset",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT64_C(65520), UINT64_C(1), UINT64_C(0)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64)});
        ASSERT_TRUE(Result);
        ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(1));
      }
      {
        auto Result = VM.execute("wait64-offset",
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     UINT64_C(65528), UINT64_C(1), UINT64_C(0)},
                                 {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64),
                                  WasmEdge::ValType(WasmEdge::TypeCode::I64)});
        ASSERT_FALSE(Result);
        EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
      }
      {
        auto Result = VM.execute(
            "wait64-offset",
            std::initializer_list<WasmEdge::ValVariant>{
                UINT64_C(0xFFFFFFFFFFFFFFF8), UINT64_C(1), UINT64_C(0)},
            {WasmEdge::ValType(WasmEdge::TypeCode::I64),
             WasmEdge::ValType(WasmEdge::TypeCode::I64),
             WasmEdge::ValType(WasmEdge::TypeCode::I64)});
        ASSERT_FALSE(Result);
        EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
      }
      auto *MemInst = VM.getActiveModule()->findMemoryExports("memory");
      ASSERT_NE(MemInst, nullptr);
      {
        std::unique_lock<std::mutex> Locker(MemInst->getWaiterMapMutex());
        auto &WaiterMap = MemInst->getWaiterMap();
        WaiterMap.emplace(std::piecewise_construct,
                          std::forward_as_tuple(UINT64_C(8)),
                          std::forward_as_tuple());
        WaiterMap.emplace(std::piecewise_construct,
                          std::forward_as_tuple(UINT64_C(8)),
                          std::forward_as_tuple());
      }
      {
        auto Result =
            VM.execute("notify-wrapped-count",
                       std::initializer_list<WasmEdge::ValVariant>{UINT64_C(8)},
                       {WasmEdge::ValType(WasmEdge::TypeCode::I64)});
        ASSERT_TRUE(Result);
        ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
        EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(1));
      }
    }
  }
}

#ifdef WASMEDGE_USE_LLVM
TEST(ThreadTest, IndependentCompilersRunConcurrently) {
  // (module (func (export "value") (result i32) (i32.const 11)))
  // (module (func (export "value") (result i32) (i32.const 29)))
  const std::array<std::array<WasmEdge::Byte, 38>, 2> Modules{{
      {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05,
       0x01, 0x60, 0x00, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x07,
       0x09, 0x01, 0x05, 0x76, 0x61, 0x6c, 0x75, 0x65, 0x00, 0x00,
       0x0a, 0x06, 0x01, 0x04, 0x00, 0x41, 0x0b, 0x0b},
      {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05,
       0x01, 0x60, 0x00, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x07,
       0x09, 0x01, 0x05, 0x76, 0x61, 0x6c, 0x75, 0x65, 0x00, 0x00,
       0x0a, 0x06, 0x01, 0x04, 0x00, 0x41, 0x1d, 0x0b},
  }};
  constexpr std::array<uint32_t, 2> ExpectedValues{11, 29};
  constexpr size_t Iterations = 8;
  const WasmEdge::LLVM::Test::ScopedTempDirectory Root(
      "wasmedge-concurrent-compiler-");
  // A failed launch destroys Start first, which releases the launched workers.
  std::array<std::future<bool>, 2> Results;
  std::promise<void> Start;
  const auto Ready = Start.get_future().share();
  for (size_t Thread = 0; Thread < Results.size(); ++Thread) {
    Results[Thread] = std::async(std::launch::async, [&, Ready, Thread] {
      Ready.wait();
      for (size_t Iteration = 0; Iteration < Iterations; ++Iteration) {
        WasmEdge::Configure Conf;
        Conf.getCompilerConfigure().setOutputFormat(
            WasmEdge::CompilerConfigure::OutputFormat::Native);
        Conf.getCompilerConfigure().setOptimizationLevel(
            WasmEdge::CompilerConfigure::OptimizationLevel::O0);
        Conf.getCompilerConfigure().setNativeLinker(true);
        Conf.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::AOT);
        WasmEdge::Loader::Loader Loader(Conf);
        WasmEdge::Validator::Validator Validator(Conf);
        WasmEdge::LLVM::Compiler Compiler(Conf);
        WasmEdge::LLVM::CodeGen CodeGen(Conf);
        const auto Path = Root.getPath() /
                          ("output-" + std::to_string(Thread) + "-" +
                           std::to_string(Iteration) + WASMEDGE_LIB_EXTENSION);
        auto Module = Loader.parseModule(Modules[Thread]);
        if (!Module || !Validator.validate(**Module)) {
          return false;
        }
        auto Data = Compiler.compile(
            **Module, WasmEdge::LLVM::Compiler::Consumer::CodeGen);
        if (!Data ||
            !CodeGen.codegen(Modules[Thread], std::move(*Data), Path)) {
          return false;
        }
        WasmEdge::VM::VM VM(Conf);
        if (!VM.loadWasm(Path) || !VM.validate() || !VM.instantiate()) {
          return false;
        }
        auto Result = VM.execute("value");
        if (!Result || Result->size() != 1 ||
            (*Result)[0].first.get<uint32_t>() != ExpectedValues[Thread]) {
          return false;
        }
        VM.cleanup();
        std::error_code Error;
        if (!std::filesystem::remove(Path, Error) || Error) {
          return false;
        }
      }
      return true;
    });
  }
  Start.set_value();
  for (auto &Result : Results) {
    if (Result.wait_for(std::chrono::seconds(60)) !=
        std::future_status::ready) {
      std::cerr << "concurrent AOT compilation did not finish in 60 seconds\n";
      std::_Exit(EXIT_FAILURE);
    }
    EXPECT_TRUE(Result.get());
  }
}
#endif

// Concurrent asynchronous executions give the right answers with and without
// the statistics, in the interpreter and from an AOT-compiled library.
TEST(ThreadTest, AsyncExecute) {
  // Mersenne Twister 19937 module exporting "mt19937" (SIMD), see mt19937.c.
  std::array<WasmEdge::Byte, 1481> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x01, 0x60,
      0x03, 0x7f, 0x7e, 0x7e, 0x01, 0x7e, 0x03, 0x02, 0x01, 0x00, 0x05, 0x03,
      0x01, 0x00, 0x01, 0x07, 0x0b, 0x01, 0x07, 0x6d, 0x74, 0x31, 0x39, 0x39,
      0x33, 0x37, 0x00, 0x00, 0x0a, 0x9e, 0x0b, 0x01, 0x9b, 0x0b, 0x03, 0x02,
      0x7f, 0x03, 0x7e, 0x01, 0x7b, 0x20, 0x00, 0x20, 0x01, 0x37, 0x03, 0x00,
      0x20, 0x00, 0x41, 0x20, 0x6a, 0x21, 0x03, 0x42, 0x01, 0x21, 0x06, 0x42,
      0x04, 0x21, 0x05, 0x03, 0x7e, 0x20, 0x03, 0x41, 0x18, 0x6b, 0x20, 0x05,
      0x20, 0x01, 0x42, 0x3e, 0x88, 0x20, 0x01, 0x85, 0x42, 0xad, 0xfe, 0xd5,
      0xe4, 0xd4, 0x85, 0xfd, 0xa8, 0xd8, 0x00, 0x7e, 0x7c, 0x42, 0x03, 0x7d,
      0x22, 0x01, 0x37, 0x03, 0x00, 0x20, 0x03, 0x41, 0x10, 0x6b, 0x20, 0x05,
      0x20, 0x01, 0x42, 0x3e, 0x88, 0x20, 0x01, 0x85, 0x42, 0xad, 0xfe, 0xd5,
      0xe4, 0xd4, 0x85, 0xfd, 0xa8, 0xd8, 0x00, 0x7e, 0x7c, 0x42, 0x02, 0x7d,
      0x22, 0x01, 0x37, 0x03, 0x00, 0x20, 0x03, 0x41, 0x08, 0x6b, 0x20, 0x05,
      0x20, 0x01, 0x42, 0x3e, 0x88, 0x20, 0x01, 0x85, 0x42, 0xad, 0xfe, 0xd5,
      0xe4, 0xd4, 0x85, 0xfd, 0xa8, 0xd8, 0x00, 0x7e, 0x7c, 0x42, 0x01, 0x7d,
      0x22, 0x01, 0x37, 0x03, 0x00, 0x20, 0x05, 0x42, 0xb8, 0x02, 0x51, 0x04,
      0x7e, 0x20, 0x00, 0x42, 0xb8, 0x02, 0x37, 0x03, 0xc0, 0x13, 0x02, 0x40,
      0x20, 0x02, 0x50, 0x04, 0x40, 0x42, 0x00, 0x21, 0x02, 0x42, 0xb8, 0x02,
      0x21, 0x05, 0x0c, 0x01, 0x0b, 0x42, 0x00, 0x21, 0x01, 0x03, 0x40, 0x42,
      0x9c, 0x01, 0x21, 0x05, 0x20, 0x00, 0x21, 0x03, 0x03, 0x40, 0x20, 0x03,
      0x20, 0x03, 0xfd, 0x00, 0x03, 0x08, 0x22, 0x08, 0xfd, 0x0c, 0xfe, 0xff,
      0xff, 0x7f, 0x00, 0x00, 0x00, 0x00, 0xfe, 0xff, 0xff, 0x7f, 0x00, 0x00,
      0x00, 0x00, 0xfd, 0x4e, 0x20, 0x03, 0xfd, 0x00, 0x03, 0x00, 0xfd, 0x0c,
      0x00, 0x00, 0x00, 0x80, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x80,
      0xff, 0xff, 0xff, 0xff, 0xfd, 0x4e, 0xfd, 0x50, 0x41, 0x01, 0xfd, 0xcd,
      0x01, 0x20, 0x03, 0x41, 0xe0, 0x09, 0x6a, 0xfd, 0x00, 0x03, 0x00, 0xfd,
      0x51, 0xfd, 0x0c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfd, 0x0c, 0xe9, 0x19, 0x66,
      0xa9, 0x5a, 0x6f, 0x02, 0xb5, 0xe9, 0x19, 0x66, 0xa9, 0x5a, 0x6f, 0x02,
      0xb5, 0xfd, 0x0c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x08, 0xfd, 0x0c, 0x01,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0xfd, 0x4e, 0xfd, 0xd6, 0x01, 0xfd, 0x52, 0xfd, 0x51,
      0xfd, 0x0b, 0x03, 0x00, 0x20, 0x03, 0x41, 0x10, 0x6a, 0x21, 0x03, 0x20,
      0x05, 0x42, 0x02, 0x7d, 0x22, 0x05, 0x42, 0x00, 0x52, 0x0d, 0x00, 0x0b,
      0x42, 0x9a, 0x01, 0x21, 0x05, 0x20, 0x00, 0x21, 0x03, 0x03, 0x40, 0x20,
      0x03, 0x41, 0xe0, 0x09, 0x6a, 0x22, 0x04, 0x20, 0x03, 0x41, 0xe8, 0x09,
      0x6a, 0xfd, 0x00, 0x03, 0x00, 0x22, 0x08, 0xfd, 0x0c, 0xfe, 0xff, 0xff,
      0x7f, 0x00, 0x00, 0x00, 0x00, 0xfe, 0xff, 0xff, 0x7f, 0x00, 0x00, 0x00,
      0x00, 0xfd, 0x4e, 0x20, 0x04, 0xfd, 0x00, 0x03, 0x00, 0xfd, 0x0c, 0x00,
      0x00, 0x00, 0x80, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x80, 0xff,
      0xff, 0xff, 0xff, 0xfd, 0x4e, 0xfd, 0x50, 0x41, 0x01, 0xfd, 0xcd, 0x01,
      0x20, 0x03, 0xfd, 0x00, 0x03, 0x00, 0xfd, 0x51, 0xfd, 0x0c, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0xfd, 0x0c, 0xe9, 0x19, 0x66, 0xa9, 0x5a, 0x6f, 0x02, 0xb5,
      0xe9, 0x19, 0x66, 0xa9, 0x5a, 0x6f, 0x02, 0xb5, 0x20, 0x08, 0xfd, 0x0c,
      0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0xfd, 0x4e, 0xfd, 0x0c, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0xfd, 0xd6, 0x01, 0xfd, 0x52, 0xfd, 0x51, 0xfd, 0x0b, 0x03, 0x00, 0x20,
      0x03, 0x41, 0x10, 0x6a, 0x21, 0x03, 0x20, 0x05, 0x42, 0x02, 0x7d, 0x22,
      0x05, 0x42, 0x00, 0x52, 0x0d, 0x00, 0x0b, 0x42, 0x00, 0x21, 0x05, 0x20,
      0x00, 0x42, 0x00, 0x37, 0x03, 0xc0, 0x13, 0x20, 0x00, 0x42, 0x00, 0x20,
      0x00, 0x29, 0x03, 0xb8, 0x13, 0x22, 0x06, 0x42, 0x01, 0x83, 0x7d, 0x42,
      0xe9, 0xb3, 0x98, 0xcb, 0xaa, 0xeb, 0x9b, 0x81, 0xb5, 0x7f, 0x83, 0x20,
      0x00, 0x29, 0x03, 0xd0, 0x09, 0x20, 0x06, 0x42, 0xfe, 0xff, 0xff, 0xff,
      0x07, 0x83, 0x20, 0x00, 0x29, 0x03, 0xb0, 0x13, 0x42, 0x80, 0x80, 0x80,
      0x80, 0x78, 0x83, 0x84, 0x42, 0x01, 0x88, 0x85, 0x85, 0x37, 0x03, 0xb0,
      0x13, 0x20, 0x00, 0x42, 0x00, 0x20, 0x00, 0x29, 0x03, 0x00, 0x22, 0x07,
      0x42, 0x01, 0x83, 0x7d, 0x42, 0xe9, 0xb3, 0x98, 0xcb, 0xaa, 0xeb, 0x9b,
      0x81, 0xb5, 0x7f, 0x83, 0x20, 0x00, 0x29, 0x03, 0xd8, 0x09, 0x20, 0x07,
      0x42, 0xfe, 0xff, 0xff, 0xff, 0x07, 0x83, 0x20, 0x06, 0x42, 0x80, 0x80,
      0x80, 0x80, 0x78, 0x83, 0x84, 0x42, 0x01, 0x88, 0x85, 0x85, 0x37, 0x03,
      0xb8, 0x13, 0x20, 0x01, 0x20, 0x02, 0x7c, 0x21, 0x02, 0x42, 0xc8, 0x7d,
      0x21, 0x01, 0x20, 0x02, 0x42, 0xb8, 0x02, 0x56, 0x0d, 0x00, 0x0b, 0x0b,
      0x20, 0x00, 0x20, 0x02, 0x20, 0x05, 0x7c, 0x22, 0x05, 0x37, 0x03, 0xc0,
      0x13, 0x20, 0x05, 0x42, 0xb8, 0x02, 0x5a, 0x04, 0x40, 0x42, 0x9c, 0x01,
      0x21, 0x05, 0x20, 0x00, 0x21, 0x03, 0x03, 0x40, 0x20, 0x03, 0x20, 0x03,
      0xfd, 0x00, 0x03, 0x08, 0x22, 0x08, 0xfd, 0x0c, 0xfe, 0xff, 0xff, 0x7f,
      0x00, 0x00, 0x00, 0x00, 0xfe, 0xff, 0xff, 0x7f, 0x00, 0x00, 0x00, 0x00,
      0xfd, 0x4e, 0x20, 0x03, 0xfd, 0x00, 0x03, 0x00, 0xfd, 0x0c, 0x00, 0x00,
      0x00, 0x80, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x80, 0xff, 0xff,
      0xff, 0xff, 0xfd, 0x4e, 0xfd, 0x50, 0x41, 0x01, 0xfd, 0xcd, 0x01, 0x20,
      0x03, 0x41, 0xe0, 0x09, 0x6a, 0xfd, 0x00, 0x03, 0x00, 0xfd, 0x51, 0xfd,
      0x0c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0xfd, 0x0c, 0xe9, 0x19, 0x66, 0xa9, 0x5a,
      0x6f, 0x02, 0xb5, 0xe9, 0x19, 0x66, 0xa9, 0x5a, 0x6f, 0x02, 0xb5, 0xfd,
      0x0c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x08, 0xfd, 0x0c, 0x01, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0xfd, 0x4e, 0xfd, 0xd6, 0x01, 0xfd, 0x52, 0xfd, 0x51, 0xfd, 0x0b,
      0x03, 0x00, 0x20, 0x03, 0x41, 0x10, 0x6a, 0x21, 0x03, 0x20, 0x05, 0x42,
      0x02, 0x7d, 0x22, 0x05, 0x42, 0x00, 0x52, 0x0d, 0x00, 0x0b, 0x42, 0x9a,
      0x01, 0x21, 0x05, 0x20, 0x00, 0x21, 0x03, 0x03, 0x40, 0x20, 0x03, 0x41,
      0xe0, 0x09, 0x6a, 0x22, 0x04, 0x20, 0x03, 0x41, 0xe8, 0x09, 0x6a, 0xfd,
      0x00, 0x03, 0x00, 0x22, 0x08, 0xfd, 0x0c, 0xfe, 0xff, 0xff, 0x7f, 0x00,
      0x00, 0x00, 0x00, 0xfe, 0xff, 0xff, 0x7f, 0x00, 0x00, 0x00, 0x00, 0xfd,
      0x4e, 0x20, 0x04, 0xfd, 0x00, 0x03, 0x00, 0xfd, 0x0c, 0x00, 0x00, 0x00,
      0x80, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x80, 0xff, 0xff, 0xff,
      0xff, 0xfd, 0x4e, 0xfd, 0x50, 0x41, 0x01, 0xfd, 0xcd, 0x01, 0x20, 0x03,
      0xfd, 0x00, 0x03, 0x00, 0xfd, 0x51, 0xfd, 0x0c, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0xfd, 0x0c, 0xe9, 0x19, 0x66, 0xa9, 0x5a, 0x6f, 0x02, 0xb5, 0xe9, 0x19,
      0x66, 0xa9, 0x5a, 0x6f, 0x02, 0xb5, 0x20, 0x08, 0xfd, 0x0c, 0x01, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0xfd, 0x4e, 0xfd, 0x0c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfd, 0xd6,
      0x01, 0xfd, 0x52, 0xfd, 0x51, 0xfd, 0x0b, 0x03, 0x00, 0x20, 0x03, 0x41,
      0x10, 0x6a, 0x21, 0x03, 0x20, 0x05, 0x42, 0x02, 0x7d, 0x22, 0x05, 0x42,
      0x00, 0x52, 0x0d, 0x00, 0x0b, 0x20, 0x00, 0x42, 0x00, 0x20, 0x00, 0x29,
      0x03, 0xb8, 0x13, 0x22, 0x01, 0x42, 0x01, 0x83, 0x7d, 0x42, 0xe9, 0xb3,
      0x98, 0xcb, 0xaa, 0xeb, 0x9b, 0x81, 0xb5, 0x7f, 0x83, 0x20, 0x00, 0x29,
      0x03, 0xd0, 0x09, 0x20, 0x01, 0x42, 0xfe, 0xff, 0xff, 0xff, 0x07, 0x83,
      0x20, 0x00, 0x29, 0x03, 0xb0, 0x13, 0x42, 0x80, 0x80, 0x80, 0x80, 0x78,
      0x83, 0x84, 0x42, 0x01, 0x88, 0x85, 0x85, 0x37, 0x03, 0xb0, 0x13, 0x20,
      0x00, 0x42, 0x00, 0x20, 0x00, 0x29, 0x03, 0x00, 0x22, 0x02, 0x42, 0x01,
      0x83, 0x7d, 0x42, 0xe9, 0xb3, 0x98, 0xcb, 0xaa, 0xeb, 0x9b, 0x81, 0xb5,
      0x7f, 0x83, 0x20, 0x00, 0x29, 0x03, 0xd8, 0x09, 0x20, 0x02, 0x42, 0xfe,
      0xff, 0xff, 0xff, 0x07, 0x83, 0x20, 0x01, 0x42, 0x80, 0x80, 0x80, 0x80,
      0x78, 0x83, 0x84, 0x42, 0x01, 0x88, 0x85, 0x85, 0x37, 0x03, 0xb8, 0x13,
      0x42, 0x00, 0x21, 0x05, 0x0b, 0x20, 0x00, 0x20, 0x05, 0x42, 0x01, 0x7c,
      0x37, 0x03, 0xc0, 0x13, 0x20, 0x00, 0x20, 0x05, 0xa7, 0x41, 0x03, 0x74,
      0x6a, 0x29, 0x03, 0x00, 0x22, 0x01, 0x42, 0x1d, 0x88, 0x42, 0xd5, 0xaa,
      0xd5, 0xaa, 0xd5, 0x00, 0x83, 0x20, 0x01, 0x85, 0x22, 0x01, 0x42, 0x11,
      0x86, 0x42, 0x80, 0x80, 0x98, 0xed, 0xfe, 0xff, 0x9f, 0xeb, 0xf1, 0x00,
      0x83, 0x20, 0x01, 0x85, 0x22, 0x01, 0x42, 0x25, 0x86, 0x42, 0x80, 0x80,
      0x80, 0x80, 0x80, 0xdc, 0xfb, 0x7b, 0x83, 0x20, 0x01, 0x85, 0x22, 0x01,
      0x42, 0x2b, 0x88, 0x20, 0x01, 0x85, 0x05, 0x20, 0x06, 0x42, 0x03, 0x7c,
      0x21, 0x07, 0x20, 0x03, 0x20, 0x01, 0x42, 0x3e, 0x88, 0x20, 0x01, 0x85,
      0x42, 0xad, 0xfe, 0xd5, 0xe4, 0xd4, 0x85, 0xfd, 0xa8, 0xd8, 0x00, 0x7e,
      0x22, 0x01, 0x20, 0x05, 0x7c, 0x37, 0x03, 0x00, 0x20, 0x03, 0x41, 0x20,
      0x6a, 0x21, 0x03, 0x20, 0x05, 0x42, 0x04, 0x7c, 0x21, 0x05, 0x20, 0x06,
      0x42, 0x04, 0x7c, 0x21, 0x06, 0x20, 0x01, 0x20, 0x07, 0x7c, 0x21, 0x01,
      0x0c, 0x01, 0x0b, 0x0b, 0x0b};
  std::array<uint64_t, 4> Answers{
      UINT64_C(7605900683918645917),
      UINT64_C(9082641531226583590),
      UINT64_C(4446454406775736720),
      UINT64_C(9019442596657776185),
  };
  std::vector<WasmEdge::RunMode> Modes{WasmEdge::RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
  Modes.push_back(WasmEdge::RunMode::AOT);
#endif
  for (const auto Mode : Modes) {
    for (const bool Statistics : {false, true}) {
      SCOPED_TRACE(testing::Message() << "mode " << static_cast<unsigned>(Mode)
                                      << ", statistics " << Statistics);
      WasmEdge::Configure Conf;
      Conf.getStatisticsConfigure().setInstructionCounting(Statistics);
      Conf.getStatisticsConfigure().setCostMeasuring(Statistics);
      Conf.getStatisticsConfigure().setTimeMeasuring(Statistics);
      Conf.getRuntimeConfigure().setRunMode(Mode);
      std::filesystem::path Path;
#ifdef WASMEDGE_USE_LLVM
      if (Mode == WasmEdge::RunMode::AOT) {
        Conf.getCompilerConfigure().setInterruptible(true);
        Conf.getCompilerConfigure().setOutputFormat(
            WasmEdge::CompilerConfigure::OutputFormat::Native);
        Path = std::filesystem::temp_directory_path() /
               WasmEdge::u8path("ThreadTest" WASMEDGE_LIB_EXTENSION);
        WasmEdge::Loader::Loader Loader(Conf);
        WasmEdge::Validator::Validator ValidatorEngine(Conf);
        WasmEdge::LLVM::Compiler Compiler(Conf);
        WasmEdge::LLVM::CodeGen CodeGen(Conf);
        ASSERT_TRUE(Compiler.checkConfigure());
        auto Module = *Loader.parseModule(Wasm);
        ASSERT_TRUE(ValidatorEngine.validate(*Module));
        auto Data = Compiler.compile(
            *Module, WasmEdge::LLVM::Compiler::Consumer::CodeGen);
        ASSERT_TRUE(Data);
        ASSERT_TRUE(CodeGen.codegen(Wasm, std::move(*Data), Path));
      }
#endif
      WasmEdge::VM::VM VM(Conf);
      if (Mode == WasmEdge::RunMode::AOT) {
        ASSERT_TRUE(VM.loadWasm(Path));
      } else {
        ASSERT_TRUE(VM.loadWasm(Wasm));
      }
      ASSERT_TRUE(VM.validate());
      ASSERT_TRUE(VM.instantiate());
      std::array<WasmEdge::Async<WasmEdge::Expect<std::vector<
                     std::pair<WasmEdge::ValVariant, WasmEdge::ValType>>>>,
                 4>
          AsyncResults;
      for (uint64_t Index = 0; Index < Answers.size(); ++Index) {
        AsyncResults[Index] =
            VM.asyncExecute("mt19937",
                            std::initializer_list<WasmEdge::ValVariant>{
                                UINT32_C(2504) * static_cast<uint32_t>(Index),
                                UINT64_C(5489), UINT64_C(100000) + Index},
                            {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                             WasmEdge::ValType(WasmEdge::TypeCode::I64),
                             WasmEdge::ValType(WasmEdge::TypeCode::I64)});
      }
      for (uint64_t Index = 0; Index < Answers.size(); ++Index) {
        auto Result = AsyncResults[Index].get();
        ASSERT_TRUE(Result);
        ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I64);
        EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Answers[Index]);
      }
      if (Mode == WasmEdge::RunMode::AOT) {
        VM.cleanup();
        EXPECT_NO_THROW(std::filesystem::remove(Path));
      }
    }
  }
}

#if !WASMEDGE_OS_WINDOWS
// A trap leaves the alternate signal stack state of the thread unchanged,
// whatever the memory of the fault handler held before.
TEST(ThreadTest, FaultHandler) {
  alignas(WasmEdge::Fault) std::array<unsigned char, sizeof(WasmEdge::Fault)>
      Storage;
  Storage.fill(0xff);
  auto *FaultHandler = new (Storage.data()) WasmEdge::Fault;
  const uint32_t Code = PREPARE_FAULT(*FaultHandler);
  if (Code == 0) {
    WasmEdge::Fault::emitFault(WasmEdge::ErrCode::Value::Unreachable);
  }
  FaultHandler->~Fault();
  EXPECT_EQ(Code, static_cast<uint32_t>(WasmEdge::ErrCode::Value::Unreachable));
  stack_t Stack;
  ASSERT_EQ(sigaltstack(nullptr, &Stack), 0);
  EXPECT_EQ(Stack.ss_flags & SS_ONSTACK, 0);
}
#endif

TEST(ThreadTest, ConcurrentMemoryGrow) {
  // Test concurrent memory.grow and memory.size on a shared memory.
  //
  //   1.  Two growths return distinct old sizes and sum to the final size.
  //   2.  Two growths beyond the maximum succeed for exactly one caller.
  //   3.  Stores to newly grown pages are not lost across concurrent growths.
  //   4.  Multiple growers with concurrent memory.size and memory.grow(0).

  // (module
  //   (import "env" "memory" (memory 2 32 shared))
  //   (func (export "grow") (param i32) (result i32)
  //     (memory.grow (local.get 0)))
  //   (func (export "size") (result i32)
  //     (memory.size))
  //   (func (export "growStore") (param i32) (result i32)
  //     (local i32)
  //     (local.set 1 (memory.grow (i32.const 1)))
  //     (i32.store
  //       (i32.add (i32.shl (local.get 1) (i32.const 16))
  //                (i32.shl (local.get 0) (i32.const 2)))
  //       (i32.add (local.get 0) (i32.const 1)))
  //     (local.get 1))
  //   (func (export "load") (param i32) (result i32)
  //     (i32.load (local.get 0))))
  std::array<WasmEdge::Byte, 136> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0a, 0x02, 0x60,
      0x01, 0x7f, 0x01, 0x7f, 0x60, 0x00, 0x01, 0x7f, 0x02, 0x10, 0x01, 0x03,
      0x65, 0x6e, 0x76, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x03,
      0x02, 0x20, 0x03, 0x05, 0x04, 0x00, 0x01, 0x00, 0x00, 0x07, 0x22, 0x04,
      0x04, 0x67, 0x72, 0x6f, 0x77, 0x00, 0x00, 0x04, 0x73, 0x69, 0x7a, 0x65,
      0x00, 0x01, 0x09, 0x67, 0x72, 0x6f, 0x77, 0x53, 0x74, 0x6f, 0x72, 0x65,
      0x00, 0x02, 0x04, 0x6c, 0x6f, 0x61, 0x64, 0x00, 0x03, 0x0a, 0x35, 0x04,
      0x06, 0x00, 0x20, 0x00, 0x40, 0x00, 0x0b, 0x04, 0x00, 0x3f, 0x00, 0x0b,
      0x1f, 0x01, 0x01, 0x7f, 0x41, 0x01, 0x40, 0x00, 0x21, 0x01, 0x20, 0x01,
      0x41, 0x10, 0x74, 0x20, 0x00, 0x41, 0x02, 0x74, 0x6a, 0x20, 0x00, 0x41,
      0x01, 0x6a, 0x36, 0x02, 0x00, 0x20, 0x01, 0x0b, 0x07, 0x00, 0x20, 0x00,
      0x28, 0x02, 0x00, 0x0b};

  const WasmEdge::ValType I32(WasmEdge::TypeCode::I32);
  auto MakeEnv = [](uint32_t Min, uint32_t Max) {
    auto Env =
        std::make_unique<WasmEdge::Runtime::Instance::ModuleInstance>("env"sv);
    EXPECT_TRUE(Env->addHostMemory(
        "memory"sv,
        std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
            WasmEdge::AST::MemoryType(Min, Max, true))));
    return Env;
  };
  auto MakeVM = [&](WasmEdge::RunMode Mode,
                    WasmEdge::Runtime::Instance::ModuleInstance *Env) {
    WasmEdge::Configure Conf;
    Conf.addProposal(WasmEdge::Proposal::Threads);
    Conf.getRuntimeConfigure().setRunMode(Mode);
    auto VM = std::make_unique<WasmEdge::VM::VM>(Conf);
    EXPECT_TRUE(VM->registerModule(*Env));
    EXPECT_TRUE(VM->loadWasm(Wasm));
    EXPECT_TRUE(VM->validate());
    EXPECT_TRUE(VM->instantiate());
    return VM;
  };
  auto CallI32 = [&](WasmEdge::VM::VM &VM, std::string_view Name,
                     uint32_t Arg) -> int32_t {
    auto Res = VM.execute(Name, {WasmEdge::ValVariant(Arg)}, {I32});
    EXPECT_TRUE(Res);
    return static_cast<int32_t>((*Res)[0].first.get<uint32_t>());
  };
  auto CallSize = [&](WasmEdge::VM::VM &VM) -> int32_t {
    auto Res = VM.execute("size"sv);
    EXPECT_TRUE(Res);
    return static_cast<int32_t>((*Res)[0].first.get<uint32_t>());
  };
  auto RunBarrier = [](std::atomic<int> &Ready, int Count) {
    Ready.fetch_add(1, std::memory_order_acq_rel);
    while (Ready.load(std::memory_order_acquire) < Count) {
    }
  };

  std::vector<WasmEdge::RunMode> Modes{WasmEdge::RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
  Modes.push_back(WasmEdge::RunMode::JIT);
#endif
  for (const auto Mode : Modes) {
    SCOPED_TRACE(static_cast<unsigned>(Mode));

    // Two growths return distinct old sizes and sum to the final size.
    for (int Trial = 0; Trial < 100; ++Trial) {
      auto Env = MakeEnv(2, 16);
      auto VMA = MakeVM(Mode, Env.get());
      auto VMB = MakeVM(Mode, Env.get());
      std::atomic<int> Ready{0};
      int32_t ResA = 0, ResB = 0;
      std::thread ThreadA([&] {
        RunBarrier(Ready, 2);
        ResA = CallI32(*VMA, "grow"sv, 4);
      });
      std::thread ThreadB([&] {
        RunBarrier(Ready, 2);
        ResB = CallI32(*VMB, "grow"sv, 3);
      });
      ThreadA.join();
      ThreadB.join();
      EXPECT_EQ(CallSize(*VMA), 9);
      EXPECT_TRUE((ResA == 2 && ResB == 6) || (ResA == 5 && ResB == 2));
    }

    // Two growths beyond the maximum succeed for exactly one caller.
    for (int Trial = 0; Trial < 100; ++Trial) {
      auto Env = MakeEnv(2, 16);
      auto VMA = MakeVM(Mode, Env.get());
      auto VMB = MakeVM(Mode, Env.get());
      std::atomic<int> Ready{0};
      int32_t ResA = 0, ResB = 0;
      std::thread ThreadA([&] {
        RunBarrier(Ready, 2);
        ResA = CallI32(*VMA, "grow"sv, 8);
      });
      std::thread ThreadB([&] {
        RunBarrier(Ready, 2);
        ResB = CallI32(*VMB, "grow"sv, 8);
      });
      ThreadA.join();
      ThreadB.join();
      EXPECT_EQ(CallSize(*VMA), 10);
      EXPECT_TRUE((ResA == 2 && ResB == -1) || (ResA == -1 && ResB == 2));
    }

    // Stores to newly grown pages are not lost across concurrent growths.
    for (int Trial = 0; Trial < 100; ++Trial) {
      auto Env = MakeEnv(2, 16);
      auto VMA = MakeVM(Mode, Env.get());
      auto VMB = MakeVM(Mode, Env.get());
      std::atomic<int> Ready{0};
      int32_t OldA = -1, OldB = -1;
      std::thread ThreadA([&] {
        RunBarrier(Ready, 2);
        OldA = CallI32(*VMA, "growStore"sv, 0);
      });
      std::thread ThreadB([&] {
        RunBarrier(Ready, 2);
        OldB = CallI32(*VMB, "growStore"sv, 1);
      });
      ThreadA.join();
      ThreadB.join();
      ASSERT_TRUE((OldA == 2 && OldB == 3) || (OldA == 3 && OldB == 2));
      EXPECT_EQ(CallI32(*VMA, "load"sv, static_cast<uint32_t>(OldA) * 65536U),
                1);
      EXPECT_EQ(
          CallI32(*VMA, "load"sv, static_cast<uint32_t>(OldB) * 65536U + 4U),
          2);
    }

    // Multiple growers with concurrent memory.size and memory.grow(0).
    {
      constexpr int NumGrowers = 4;
      constexpr int StepsPerGrower = 4;
      constexpr int32_t InitPages = 2;
      constexpr int32_t FinalPages = InitPages + NumGrowers * StepsPerGrower;
      auto Env = MakeEnv(InitPages, FinalPages);
      std::vector<std::unique_ptr<WasmEdge::VM::VM>> VMs;
      for (int I = 0; I < NumGrowers + 1; ++I) {
        VMs.push_back(MakeVM(Mode, Env.get()));
      }
      std::atomic<int> Ready{0};
      std::atomic<bool> Done{false};
      std::array<std::array<int32_t, StepsPerGrower>, NumGrowers> OldSizes{};
      bool ReaderOk = true;
      std::vector<std::thread> Threads;
      for (int G = 0; G < NumGrowers; ++G) {
        Threads.emplace_back([&, G] {
          RunBarrier(Ready, NumGrowers + 1);
          for (int S = 0; S < StepsPerGrower; ++S) {
            OldSizes[G][S] = CallI32(*VMs[G], "grow"sv, 1);
          }
        });
      }
      Threads.emplace_back([&] {
        RunBarrier(Ready, NumGrowers + 1);
        int32_t Last = InitPages;
        while (!Done.load(std::memory_order_acquire)) {
          const int32_t Curr = CallSize(*VMs[NumGrowers]);
          const int32_t Zero = CallI32(*VMs[NumGrowers], "grow"sv, 0);
          if (Curr < Last || Curr > FinalPages || Zero < Curr ||
              Zero > FinalPages) {
            ReaderOk = false;
          }
          Last = Zero;
        }
      });
      for (int G = 0; G < NumGrowers; ++G) {
        Threads[G].join();
      }
      Done.store(true, std::memory_order_release);
      Threads.back().join();
      EXPECT_TRUE(ReaderOk);
      EXPECT_EQ(CallSize(*VMs[0]), FinalPages);
      std::vector<int32_t> AllOld;
      for (const auto &Row : OldSizes) {
        AllOld.insert(AllOld.end(), Row.begin(), Row.end());
      }
      std::sort(AllOld.begin(), AllOld.end());
      for (size_t I = 0; I < AllOld.size(); ++I) {
        EXPECT_EQ(AllOld[I], InitPages + static_cast<int32_t>(I));
      }
    }
  }
}

} // namespace
