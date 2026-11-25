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

#include "common/filesystem.h"
#include "common/spdlog.h"
#include "vm/vm.h"

#ifdef WASMEDGE_USE_LLVM
#include "llvm/codegen.h"
#include "llvm/compiler.h"
#endif

#include "gtest/gtest.h"

#include <chrono>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace std::literals;

// (module
//   (memory (export "memory") 1 1 shared)
//   (func (export "notify") (param i32 i32) (result i32)
//     (memory.atomic.notify (local.get 0) (local.get 1)))
//   (func (export "wait32") (param i32 i32 i64) (result i32)
//     (memory.atomic.wait32 (local.get 0) (local.get 1) (local.get 2)))
//   (func (export "wait64") (param i32 i64 i64) (result i32)
//     (memory.atomic.wait64 (local.get 0) (local.get 1) (local.get 2))))
std::array<WasmEdge::Byte, 122> AtomicWasm32{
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

TEST(ThreadTest, AtomicWaitNotify) {
  // Test memory.atomic.wait and memory.atomic.notify.
  //
  //   1.  On a 32-bit memory.
  //   2.  On a 64-bit memory.

  // On a 32-bit memory.
  {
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
      ASSERT_TRUE(VM.loadWasm(AtomicWasm32));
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
        auto &Queue = MemInst->getWaiterMap()[UINT64_C(8)];
        Queue.emplace_back();
        Queue.emplace_back();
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

// A waiter leaves the waiter map when it returns, also after the map moved
// it to a new bucket array.
TEST(ThreadTest, RehashWhileWaiting) {
  WasmEdge::Configure Conf;
  Conf.addProposal(WasmEdge::Proposal::Threads);
  WasmEdge::VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(AtomicWasm32));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  auto &MemInst = *VM.getActiveModule()->findMemoryExports("memory"sv);
  auto &Mutex = MemInst.getWaiterMapMutex();
  auto &WaiterMap = MemInst.getWaiterMap();
  constexpr auto Bound = 20s;
  const auto Timeout = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(Bound).count());

  auto Waiter = VM.asyncExecute("wait32"sv,
                                std::initializer_list<WasmEdge::ValVariant>{
                                    UINT32_C(0), UINT32_C(0), Timeout},
                                {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                                 WasmEdge::ValType(WasmEdge::TypeCode::I32),
                                 WasmEdge::ValType(WasmEdge::TypeCode::I64)});
  struct Join {
    WasmEdge::VM::VM &VM;
    decltype(Waiter) &Worker;
    ~Join() {
      VM.stop();
      Worker.wait();
    }
  } Joined{VM, Waiter};
  bool Registered = false;
  const auto Deadline = std::chrono::steady_clock::now() + Bound;
  while (!Registered && std::chrono::steady_clock::now() < Deadline) {
    {
      std::unique_lock<std::mutex> Locker(Mutex);
      if (!WaiterMap.empty()) {
        WaiterMap.rehash(WaiterMap.bucket_count() * 64);
        Registered = true;
      }
    }
    std::this_thread::sleep_for(1ms);
  }
  EXPECT_TRUE(Registered);

  auto Notified = VM.execute(
      "notify"sv,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(1)},
      {WasmEdge::ValType(WasmEdge::TypeCode::I32),
       WasmEdge::ValType(WasmEdge::TypeCode::I32)});
  ASSERT_TRUE(Notified);
  EXPECT_EQ((*Notified)[0].first.get<uint32_t>(), UINT32_C(1));
  ASSERT_TRUE(Waiter.waitFor(Bound));
  auto Result = Waiter.get();
  ASSERT_TRUE(Result);
  EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(0));
  std::unique_lock<std::mutex> Locker(Mutex);
  EXPECT_TRUE(WaiterMap.empty());
}

// A waiter stays in the queue until its thread returns, so a notify skips a
// waiter that is already woken, timed out, or stopped.
TEST(ThreadTest, NotifyCountsOnlyWokenWaiters) {
  using WaitState =
      WasmEdge::Runtime::Instance::MemoryInstance::Waiter::WaitState;
  const auto Ended = {WaitState::TimedOut, WaitState::Interrupted,
                      WaitState::Notified};
  WasmEdge::Configure Conf;
  Conf.addProposal(WasmEdge::Proposal::Threads);
  WasmEdge::VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(AtomicWasm32));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  auto &MemInst = *VM.getActiveModule()->findMemoryExports("memory"sv);
  {
    std::unique_lock<std::mutex> Locker(MemInst.getWaiterMapMutex());
    auto &Queue = MemInst.getWaiterMap()[UINT64_C(0)];
    for (const auto State : Ended) {
      Queue.emplace_back().State = State;
    }
    Queue.emplace_back();
    Queue.emplace_back();
  }
  for (const uint32_t Woken : {1U, 1U, 0U}) {
    auto Notified = VM.execute(
        "notify"sv,
        std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(1)},
        {WasmEdge::ValType(WasmEdge::TypeCode::I32),
         WasmEdge::ValType(WasmEdge::TypeCode::I32)});
    ASSERT_TRUE(Notified);
    EXPECT_EQ((*Notified)[0].first.get<uint32_t>(), Woken);
  }
  std::unique_lock<std::mutex> Locker(MemInst.getWaiterMapMutex());
  auto Waiter = MemInst.getWaiterMap()[UINT64_C(0)].begin();
  for (const auto State : Ended) {
    EXPECT_EQ((Waiter++)->State, State);
  }
}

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
        auto Data = Compiler.compile(*Module);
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

} // namespace
