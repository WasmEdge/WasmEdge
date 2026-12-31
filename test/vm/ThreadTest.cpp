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
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <initializer_list>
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

TEST(ThreadTest, AtomicNotifyCount) {
  // Test that memory.atomic.notify counts only the waiters that it wakes.
  //
  //   1.  With one waiter, only the first notify wakes it.
  //   2.  With two waiters, each notify wakes one of them.
  //   3.  A waiter that has timed out is not counted, even if still queued.

  // (module
  //   (memory (export "memory") 1 1 shared)
  //   (func (export "wait") (param i64) (result i32)
  //     (memory.atomic.wait32 (i32.const 0) (i32.const 0) (local.get 0)))
  //   (func (export "notify-twice") (result i32)
  //     (i32.add
  //       (memory.atomic.notify (i32.const 0) (i32.const 1))
  //       (memory.atomic.notify (i32.const 0) (i32.const 1)))))
  std::array<WasmEdge::Byte, 101> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0a, 0x02, 0x60,
      0x01, 0x7e, 0x01, 0x7f, 0x60, 0x00, 0x01, 0x7f, 0x03, 0x03, 0x02, 0x00,
      0x01, 0x05, 0x04, 0x01, 0x03, 0x01, 0x01, 0x07, 0x20, 0x03, 0x06, 0x6d,
      0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00, 0x04, 0x77, 0x61, 0x69, 0x74,
      0x00, 0x00, 0x0c, 0x6e, 0x6f, 0x74, 0x69, 0x66, 0x79, 0x2d, 0x74, 0x77,
      0x69, 0x63, 0x65, 0x00, 0x01, 0x0a, 0x22, 0x02, 0x0c, 0x00, 0x41, 0x00,
      0x41, 0x00, 0x20, 0x00, 0xfe, 0x01, 0x02, 0x00, 0x0b, 0x13, 0x00, 0x41,
      0x00, 0x41, 0x01, 0xfe, 0x00, 0x02, 0x00, 0x41, 0x00, 0x41, 0x01, 0xfe,
      0x00, 0x02, 0x00, 0x6a, 0x0b};
  constexpr uint32_t Rounds = 10;
  constexpr auto Deadline = 10s;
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
    auto *MemInst = VM.getActiveModule()->findMemoryExports("memory");
    ASSERT_NE(MemInst, nullptr);

    // Yields until all waiters are queued. Returns false at the deadline.
    auto HasWaiters = [&](size_t Count) {
      const auto Until = std::chrono::steady_clock::now() + Deadline;
      while (std::chrono::steady_clock::now() < Until) {
        {
          std::unique_lock<std::mutex> Lock(MemInst->getWaiterMapMutex());
          if (MemInst->getWaiterMap().size() == Count) {
            return true;
          }
        }
        std::this_thread::yield();
      }
      return false;
    };

    auto StartWait = [&](std::chrono::nanoseconds Timeout) {
      return VM.asyncExecute("wait",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 static_cast<int64_t>(Timeout.count())},
                             std::initializer_list<WasmEdge::ValType>{
                                 WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    };

    // The second notify races with the first waiter leaving, so repeat.
    for (const uint32_t Count : {UINT32_C(1), UINT32_C(2)}) {
      SCOPED_TRACE(Count);
      bool IsPassed = true;
      for (uint32_t Round = 0; Round < Rounds && IsPassed; ++Round) {
        std::vector<decltype(VM.asyncExecute("wait"))> Waiters;
        for (uint32_t I = 0; I < Count; ++I) {
          Waiters.push_back(StartWait(Deadline));
        }
        EXPECT_TRUE(HasWaiters(Count));
        auto Result = VM.execute("notify-twice");
        const uint32_t Total = Result ? (*Result)[0].first.get<uint32_t>() : 0;
        uint32_t Woken = 0;
        for (auto &Waiter : Waiters) {
          auto WaitResult = Waiter.get();
          if (WaitResult && (*WaitResult)[0].first.get<uint32_t>() == 0) {
            ++Woken;
          }
        }
        EXPECT_EQ(Total, Count);
        EXPECT_EQ(Woken, Count);
        IsPassed = Total == Count && Woken == Count;
      }
    }

    // A waiter needs the map lock to leave, so holding it keeps the waiter
    // queued after its timeout. Retry if it left before the lock was taken.
    bool IsMarked = false;
    const auto Until = std::chrono::steady_clock::now() + Deadline;
    while (!IsMarked && std::chrono::steady_clock::now() < Until) {
      auto Waiter = StartWait(10ms);
      while (!IsMarked && !Waiter.waitFor(0ms)) {
        std::unique_lock<std::mutex> Lock(MemInst->getWaiterMapMutex());
        auto &WaiterMap = MemInst->getWaiterMap();
        while (!WaiterMap.empty() && !IsMarked &&
               std::chrono::steady_clock::now() < Until) {
          std::this_thread::yield();
          auto &Entry = WaiterMap.begin()->second;
          std::unique_lock<std::mutex> EntryLock(Entry.Mutex);
          IsMarked = Entry.Notified;
        }
        Lock.unlock();
        std::this_thread::yield();
      }
      auto Result = VM.execute("notify-twice");
      ASSERT_TRUE(Result);
      EXPECT_EQ((*Result)[0].first.get<uint32_t>(), 0U);
      auto WaitResult = Waiter.get();
      ASSERT_TRUE(WaitResult);
      EXPECT_EQ((*WaitResult)[0].first.get<uint32_t>(), 2U);
    }
    EXPECT_TRUE(IsMarked);
  }
}

TEST(ThreadTest, CancelAtomicWait) {
  // Test that a cancel ends the waiting threads of its own VM only.
  //
  //   1.  Another thread of the same VM is running Wasm code.
  //   2.  A thread of another VM is waiting on the same memory.
  //   3.  A cancelled waiter that is still queued does not take a notify.

  // (module
  //   (memory (import "env" "memory") 1 1 shared)
  //   (func (export "wait") (param i64) (result i32)
  //     (memory.atomic.wait32 (i32.const 0) (i32.const 0) (local.get 0)))
  //   (func (export "notify") (result i32)
  //     (memory.atomic.notify (i32.const 0) (i32.const 1)))
  //   (func (export "spin")
  //     (i32.atomic.store (i32.const 8) (i32.const 1))
  //     (loop (br_if 0 (i32.eqz (i32.atomic.load (i32.const 12)))))))
  std::array<WasmEdge::Byte, 123> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x03, 0x60,
      0x01, 0x7e, 0x01, 0x7f, 0x60, 0x00, 0x01, 0x7f, 0x60, 0x00, 0x00, 0x02,
      0x10, 0x01, 0x03, 0x65, 0x6e, 0x76, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72,
      0x79, 0x02, 0x03, 0x01, 0x01, 0x03, 0x04, 0x03, 0x00, 0x01, 0x02, 0x07,
      0x18, 0x03, 0x04, 0x77, 0x61, 0x69, 0x74, 0x00, 0x00, 0x06, 0x6e, 0x6f,
      0x74, 0x69, 0x66, 0x79, 0x00, 0x01, 0x04, 0x73, 0x70, 0x69, 0x6e, 0x00,
      0x02, 0x0a, 0x30, 0x03, 0x0c, 0x00, 0x41, 0x00, 0x41, 0x00, 0x20, 0x00,
      0xfe, 0x01, 0x02, 0x00, 0x0b, 0x0a, 0x00, 0x41, 0x00, 0x41, 0x01, 0xfe,
      0x00, 0x02, 0x00, 0x0b, 0x16, 0x00, 0x41, 0x08, 0x41, 0x01, 0xfe, 0x17,
      0x02, 0x00, 0x03, 0x40, 0x41, 0x0c, 0xfe, 0x10, 0x02, 0x00, 0x45, 0x0d,
      0x00, 0x0b, 0x0b};
  // The waits time out by themselves, so a failed check never leaves a thread
  // behind.
  constexpr auto Deadline = 5s;
  constexpr std::chrono::nanoseconds WaitTimeout = 2 * Deadline;
  std::vector<WasmEdge::RunMode> Modes{WasmEdge::RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
  Modes.push_back(WasmEdge::RunMode::JIT);
#endif
  for (const auto Mode : Modes) {
    SCOPED_TRACE(static_cast<unsigned>(Mode));
    WasmEdge::Configure Conf;
    Conf.addProposal(WasmEdge::Proposal::Threads);
    Conf.getRuntimeConfigure().setRunMode(Mode);
    Conf.getCompilerConfigure().setInterruptible(true);
    WasmEdge::Runtime::Instance::ModuleInstance Env("env");
    Env.addHostMemory(
        "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                      WasmEdge::AST::MemoryType(1, 1, true)));
    auto *MemInst = Env.findMemoryExports("memory");
    ASSERT_NE(MemInst, nullptr);
    auto Instantiate = [&](WasmEdge::VM::VM &VM) {
      return VM.registerModule(Env) && VM.loadWasm(Wasm) && VM.validate() &&
             VM.instantiate();
    };

    // Yields until the condition holds. Returns false at the deadline.
    auto WaitUntil = [&](auto &&Condition) {
      const auto Until = std::chrono::steady_clock::now() + Deadline;
      while (!Condition()) {
        if (std::chrono::steady_clock::now() >= Until) {
          return false;
        }
        std::this_thread::yield();
      }
      return true;
    };
    auto HasWaiters = [&](size_t Count) {
      return WaitUntil([&]() {
        std::unique_lock<std::mutex> Lock(MemInst->getWaiterMapMutex());
        return MemInst->getWaiterMap().size() == Count;
      });
    };
    auto StartWait = [&](WasmEdge::VM::VM &VM) {
      return VM.asyncExecute("wait",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 static_cast<int64_t>(WaitTimeout.count())},
                             std::initializer_list<WasmEdge::ValType>{
                                 WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    };
    auto ExpectInterrupted = [](auto &AsyncResult) {
      auto Result = AsyncResult.get();
      EXPECT_FALSE(Result);
      if (!Result) {
        EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::Interrupted);
      }
    };
    auto ExpectNotified = [](auto &AsyncResult) {
      auto Result = AsyncResult.get();
      EXPECT_TRUE(Result);
      if (Result) {
        EXPECT_EQ((*Result)[0].first.template get<uint32_t>(), 0U);
      }
    };

    // Another thread of the same VM is running Wasm code.
    {
      WasmEdge::VM::VM VM(Conf);
      ASSERT_TRUE(Instantiate(VM));
      auto *Flag = MemInst->getPointer<std::atomic<uint32_t> *>(8);
      auto *Leave = MemInst->getPointer<std::atomic<uint32_t> *>(12);
      auto Running = VM.asyncExecute("spin");
      EXPECT_TRUE(WaitUntil([&]() { return Flag->load() != 0; }));
      auto Waiting = StartWait(VM);
      EXPECT_TRUE(HasWaiters(1));
      Waiting.cancel();
      ExpectInterrupted(Waiting);
      EXPECT_TRUE(WaitUntil([&]() { return Running.waitFor(0ms); }));
      Leave->store(1);
      ExpectInterrupted(Running);
    }

    // A thread of another VM is waiting on the same memory.
    {
      WasmEdge::VM::VM VM(Conf), OtherVM(Conf);
      ASSERT_TRUE(Instantiate(VM));
      ASSERT_TRUE(Instantiate(OtherVM));
      auto Waiting = StartWait(VM);
      auto OtherWaiting = StartWait(OtherVM);
      EXPECT_TRUE(HasWaiters(2));
      Waiting.cancel();
      ExpectInterrupted(Waiting);
      EXPECT_FALSE(OtherWaiting.waitFor(20ms));
      EXPECT_TRUE(OtherVM.execute("notify"));
      ExpectNotified(OtherWaiting);
    }

    // A waiter needs the map lock to leave, so holding it keeps the cancelled
    // waiter queued.
    {
      WasmEdge::VM::VM VM(Conf), OtherVM(Conf);
      ASSERT_TRUE(Instantiate(VM));
      ASSERT_TRUE(Instantiate(OtherVM));
      auto Waiting = StartWait(VM);
      EXPECT_TRUE(HasWaiters(1));
      auto OtherWaiting = StartWait(OtherVM);
      EXPECT_TRUE(HasWaiters(2));
      std::unique_lock<std::mutex> Lock(MemInst->getWaiterMapMutex());
      std::thread Canceller([&]() { Waiting.cancel(); });
      EXPECT_TRUE(WaitUntil([&]() {
        auto &WaiterMap = MemInst->getWaiterMap();
        return std::any_of(WaiterMap.begin(), WaiterMap.end(), [](auto &Entry) {
          std::unique_lock<std::mutex> EntryLock(Entry.second.Mutex);
          return Entry.second.Notified;
        });
      }));
      Lock.unlock();
      auto Count = OtherVM.execute("notify");
      Canceller.join();
      EXPECT_TRUE(Count);
      if (Count) {
        EXPECT_EQ((*Count)[0].first.get<uint32_t>(), 1U);
      }
      ExpectNotified(OtherWaiting);
      ExpectInterrupted(Waiting);
    }
  }
}

// Runs another execution on the thread of a Wasm call.
class Nest : public WasmEdge::Runtime::HostFunction<Nest> {
public:
  using Callback = std::function<WasmEdge::Expect<void>(
      const WasmEdge::Runtime::CallingFrame &)>;
  Nest(const Callback &F) : Func(F) {}
  WasmEdge::Expect<void> body(const WasmEdge::Runtime::CallingFrame &Frame) {
    return Func(Frame);
  }

private:
  const Callback &Func;
};

TEST(ThreadTest, CallAfterCancelledAtomicWait) {
  // Test that a cancel taken by a waiter does not interrupt the next call.
  //
  //   1.  The wait and the next call are a normal or an asynchronous call.
  //   2.  Another call trapped while the thread was waiting.
  //   3.  An asynchronous call is cancelled before it starts.
  //   4.  A host function called the same VM or another VM.
  //   5.  A cancel without any execution still interrupts the next call.

  // (module
  //   (import "env" "nest" (func $nest))
  //   (memory (import "env" "memory") 1 1 shared)
  //   (func (export "wait") (param i64) (result i32)
  //     (memory.atomic.wait32 (i32.const 0) (i32.const 0) (local.get 0)))
  //   (func (export "notify") (result i32)
  //     (memory.atomic.notify (i32.const 0) (i32.const 1)))
  //   (func (export "spin")
  //     (i32.atomic.store (i32.const 8) (i32.const 1))
  //     (loop (br_if 0 (i32.eqz (i32.atomic.load (i32.const 12))))))
  //   (func (export "trap") (unreachable))
  //   (func (export "nest") (call $nest)))
  std::array<WasmEdge::Byte, 159> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x03, 0x60,
      0x00, 0x00, 0x60, 0x01, 0x7e, 0x01, 0x7f, 0x60, 0x00, 0x01, 0x7f, 0x02,
      0x1b, 0x02, 0x03, 0x65, 0x6e, 0x76, 0x04, 0x6e, 0x65, 0x73, 0x74, 0x00,
      0x00, 0x03, 0x65, 0x6e, 0x76, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79,
      0x02, 0x03, 0x01, 0x01, 0x03, 0x06, 0x05, 0x01, 0x02, 0x00, 0x00, 0x00,
      0x07, 0x26, 0x05, 0x04, 0x77, 0x61, 0x69, 0x74, 0x00, 0x01, 0x06, 0x6e,
      0x6f, 0x74, 0x69, 0x66, 0x79, 0x00, 0x02, 0x04, 0x73, 0x70, 0x69, 0x6e,
      0x00, 0x03, 0x04, 0x74, 0x72, 0x61, 0x70, 0x00, 0x04, 0x04, 0x6e, 0x65,
      0x73, 0x74, 0x00, 0x05, 0x0a, 0x39, 0x05, 0x0c, 0x00, 0x41, 0x00, 0x41,
      0x00, 0x20, 0x00, 0xfe, 0x01, 0x02, 0x00, 0x0b, 0x0a, 0x00, 0x41, 0x00,
      0x41, 0x01, 0xfe, 0x00, 0x02, 0x00, 0x0b, 0x16, 0x00, 0x41, 0x08, 0x41,
      0x01, 0xfe, 0x17, 0x02, 0x00, 0x03, 0x40, 0x41, 0x0c, 0xfe, 0x10, 0x02,
      0x00, 0x45, 0x0d, 0x00, 0x0b, 0x0b, 0x03, 0x00, 0x00, 0x0b, 0x04, 0x00,
      0x10, 0x00, 0x0b};
  // The waits time out by themselves, so a failed check never leaves a thread
  // behind.
  constexpr auto Deadline = 5s;
  constexpr std::chrono::nanoseconds WaitTimeout = 2 * Deadline;
  const std::array<WasmEdge::ValVariant, 1> WaitParams{
      static_cast<int64_t>(WaitTimeout.count())};
  const std::array<WasmEdge::ValType, 1> WaitTypes{
      WasmEdge::ValType(WasmEdge::TypeCode::I64)};
  std::vector<WasmEdge::RunMode> Modes{WasmEdge::RunMode::Interpreter};
#ifdef WASMEDGE_USE_LLVM
  Modes.push_back(WasmEdge::RunMode::JIT);
#endif
  for (const auto Mode : Modes) {
    SCOPED_TRACE(static_cast<unsigned>(Mode));
    WasmEdge::Configure Conf;
    Conf.addProposal(WasmEdge::Proposal::Threads);
    Conf.getRuntimeConfigure().setRunMode(Mode);
    Conf.getCompilerConfigure().setInterruptible(true);
    WasmEdge::Runtime::Instance::ModuleInstance Env("env");
    Env.addHostMemory(
        "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                      WasmEdge::AST::MemoryType(1, 1, true)));
    Nest::Callback NestFunc;
    Env.addHostFunc("nest", std::make_unique<Nest>(NestFunc));
    auto *MemInst = Env.findMemoryExports("memory");
    ASSERT_NE(MemInst, nullptr);
    auto Instantiate = [&](WasmEdge::VM::VM &VM) {
      return VM.registerModule(Env) && VM.loadWasm(Wasm) && VM.validate() &&
             VM.instantiate();
    };

    // Yields until the condition holds. Returns false at the deadline.
    auto WaitUntil = [&](auto &&Condition) {
      const auto Until = std::chrono::steady_clock::now() + Deadline;
      while (!Condition()) {
        if (std::chrono::steady_clock::now() >= Until) {
          return false;
        }
        std::this_thread::yield();
      }
      return true;
    };
    auto HasWaiters = [&](size_t Count) {
      return WaitUntil([&]() {
        std::unique_lock<std::mutex> Lock(MemInst->getWaiterMapMutex());
        return MemInst->getWaiterMap().size() == Count;
      });
    };
    auto StartWait = [&](WasmEdge::VM::VM &VM) {
      return VM.asyncExecute("wait", WaitParams, WaitTypes);
    };
    auto ExpectInterrupted = [](auto &AsyncResult) {
      auto Result = AsyncResult.get();
      EXPECT_FALSE(Result);
      if (!Result) {
        EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::Interrupted);
      }
    };
    auto ExpectCallable = [](WasmEdge::VM::VM &VM) {
      EXPECT_TRUE(VM.execute("notify"));
    };
    auto *Flag = MemInst->getPointer<std::atomic<uint32_t> *>(8);
    auto *Leave = MemInst->getPointer<std::atomic<uint32_t> *>(12);

    // The wait and the next call are a normal or an asynchronous call.
    for (const bool IsAsyncWait : {false, true}) {
      for (const bool IsAsyncNext : {false, true}) {
        SCOPED_TRACE(IsAsyncWait);
        SCOPED_TRACE(IsAsyncNext);
        WasmEdge::VM::VM VM(Conf);
        ASSERT_TRUE(Instantiate(VM));
        if (IsAsyncWait) {
          auto Waiting = StartWait(VM);
          EXPECT_TRUE(HasWaiters(1));
          Waiting.cancel();
          ExpectInterrupted(Waiting);
        } else {
          auto Waiting = std::async(std::launch::async, [&]() {
            return VM.execute("wait", WaitParams, WaitTypes);
          });
          EXPECT_TRUE(HasWaiters(1));
          VM.stop();
          ExpectInterrupted(Waiting);
        }
        if (IsAsyncNext) {
          EXPECT_TRUE(VM.asyncExecute("notify").get());
        } else {
          ExpectCallable(VM);
        }
      }
    }

    // Another call trapped while the thread was waiting.
    {
      WasmEdge::VM::VM VM(Conf);
      ASSERT_TRUE(Instantiate(VM));
      auto Waiting = StartWait(VM);
      EXPECT_TRUE(HasWaiters(1));
      EXPECT_FALSE(VM.execute("trap"));
      EXPECT_FALSE(VM.asyncExecute("trap").get());
      EXPECT_FALSE(VM.asyncExecute("no such function").get());
      Waiting.cancel();
      ExpectInterrupted(Waiting);
      ExpectCallable(VM);
    }

    // An asynchronous call is cancelled before it starts.
    {
      WasmEdge::VM::VM VM(Conf);
      ASSERT_TRUE(Instantiate(VM));
      auto Waiting = StartWait(VM);
      EXPECT_TRUE(HasWaiters(1));
      auto Running = VM.asyncExecute("spin");
      Running.cancel();
      EXPECT_TRUE(WaitUntil([&]() { return Running.waitFor(0ms); }));
      Leave->store(1);
      ExpectInterrupted(Running);
      ExpectInterrupted(Waiting);
      ExpectCallable(VM);
      Leave->store(0);
    }

    // A host function called the same VM, which counts once.
    {
      WasmEdge::VM::VM VM(Conf);
      ASSERT_TRUE(Instantiate(VM));
      NestFunc = [&](const WasmEdge::Runtime::CallingFrame &Frame)
          -> WasmEdge::Expect<void> {
        EXPECTED_TRY(Frame.getExecutor()->invoke(
            Frame.getModule()->findFuncExports("wait"), WaitParams, WaitTypes));
        return {};
      };
      auto Outer = VM.asyncExecute("nest");
      EXPECT_TRUE(HasWaiters(1));
      Outer.cancel();
      ExpectInterrupted(Outer);
      ExpectCallable(VM);
    }

    // A host function called another VM, which counts for that VM too.
    {
      WasmEdge::VM::VM VM(Conf), OtherVM(Conf);
      ASSERT_TRUE(Instantiate(VM));
      ASSERT_TRUE(Instantiate(OtherVM));
      WasmEdge::ErrCode NestedError;
      NestFunc = [&](const WasmEdge::Runtime::CallingFrame &)
          -> WasmEdge::Expect<void> {
        if (auto Result = OtherVM.execute("wait", WaitParams, WaitTypes);
            !Result) {
          NestedError = Result.error();
        }
        return {};
      };
      auto Outer = VM.asyncExecute("nest");
      EXPECT_TRUE(HasWaiters(1));
      OtherVM.stop();
      EXPECT_TRUE(Outer.get());
      EXPECT_EQ(NestedError, WasmEdge::ErrCode::Value::Interrupted);
      ExpectCallable(OtherVM);
      ExpectCallable(VM);

      NestedError = WasmEdge::ErrCode::Value::Success;
      NestFunc = [&](const WasmEdge::Runtime::CallingFrame &)
          -> WasmEdge::Expect<void> {
        if (auto Result = OtherVM.execute("spin"); !Result) {
          NestedError = Result.error();
        }
        return {};
      };
      Flag->store(0);
      Outer = VM.asyncExecute("nest");
      EXPECT_TRUE(WaitUntil([&]() { return Flag->load() != 0; }));
      auto Waiting = StartWait(OtherVM);
      EXPECT_TRUE(HasWaiters(1));
      Waiting.cancel();
      EXPECT_TRUE(WaitUntil([&]() { return Outer.waitFor(0ms); }));
      Leave->store(1);
      EXPECT_TRUE(Outer.get());
      EXPECT_EQ(NestedError, WasmEdge::ErrCode::Value::Interrupted);
      ExpectInterrupted(Waiting);
      ExpectCallable(OtherVM);
      ExpectCallable(VM);
      Leave->store(0);
    }

    // A cancel without any execution still interrupts the next call.
    {
      WasmEdge::VM::VM VM(Conf);
      ASSERT_TRUE(Instantiate(VM));
      VM.stop();
      auto Result = VM.execute("notify");
      EXPECT_FALSE(Result);
      if (!Result) {
        EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::Interrupted);
      }
      ExpectCallable(VM);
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

} // namespace
