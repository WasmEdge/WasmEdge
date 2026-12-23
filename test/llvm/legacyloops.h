// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/llvm/legacyloops.h - Loops for the legacy stop ------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Compiled loops with no host call, and the check that one stop of their
/// executor ends exactly one of them.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/async.h"
#include "executor/executor.h"
#include "runtime/instance/memory.h"
#include "runtime/instance/module.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace LegacyTest {

/// The module of the fixtures, which fixtures/make-fixtures.sh also has. The
/// call that "field" makes has another signature in older compilers.
// (module
//   (type $packed (struct (field i8)))
//   (table funcref (elem $forty_two))
//   (memory (export "memory") 1 1 shared)
//   (func (export "loop") (param $at i32) (local $n i32)
//     (loop
//       (local.set $n (i32.add (local.get $n) (i32.const 1)))
//       (i32.atomic.store (local.get $at) (local.get $n))
//       (br_if 0 (i32.eqz (i32.atomic.load offset=4 (local.get $at))))))
//   (func (export "answer") (result i32)
//     (call_indirect (result i32) (i32.const 0)))
//   (func (export "field") (result i32)
//     (struct.get_s $packed 0 (struct.new_default $packed)))
//   (func $forty_two (result i32) (i32.const 42))
//   (func (export "trap") unreachable))
inline constexpr std::array<Byte, 161> LegacyWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x10, 0x04, 0x5f,
    0x01, 0x78, 0x00, 0x60, 0x01, 0x7f, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x60,
    0x00, 0x00, 0x03, 0x06, 0x05, 0x01, 0x02, 0x02, 0x02, 0x03, 0x04, 0x05,
    0x01, 0x70, 0x01, 0x01, 0x01, 0x05, 0x04, 0x01, 0x03, 0x01, 0x01, 0x07,
    0x29, 0x05, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00, 0x04,
    0x6c, 0x6f, 0x6f, 0x70, 0x00, 0x00, 0x06, 0x61, 0x6e, 0x73, 0x77, 0x65,
    0x72, 0x00, 0x01, 0x05, 0x66, 0x69, 0x65, 0x6c, 0x64, 0x00, 0x02, 0x04,
    0x74, 0x72, 0x61, 0x70, 0x00, 0x04, 0x09, 0x07, 0x01, 0x00, 0x41, 0x00,
    0x0b, 0x01, 0x03, 0x0a, 0x3c, 0x05, 0x1f, 0x01, 0x01, 0x7f, 0x03, 0x40,
    0x20, 0x01, 0x41, 0x01, 0x6a, 0x21, 0x01, 0x20, 0x00, 0x20, 0x01, 0xfe,
    0x17, 0x02, 0x00, 0x20, 0x00, 0xfe, 0x10, 0x02, 0x04, 0x45, 0x0d, 0x00,
    0x0b, 0x0b, 0x07, 0x00, 0x41, 0x00, 0x11, 0x02, 0x00, 0x0b, 0x09, 0x00,
    0xfb, 0x01, 0x00, 0xfb, 0x03, 0x00, 0x00, 0x0b, 0x04, 0x00, 0x41, 0x2a,
    0x0b, 0x03, 0x00, 0x00, 0x0b};

/// Deleter for a module instance that an async call used. The worker can still
/// hold the module after the handle is ready.
struct TerminateModule {
  void operator()(Runtime::Instance::ModuleInstance *Mod) const noexcept {
    Mod->terminate();
  }
};
using ModulePtr =
    std::unique_ptr<Runtime::Instance::ModuleInstance, TerminateModule>;

/// An async call of the loop of `LegacyWasm`. The loop counts in the word at
/// `At` of the shared memory, and ends if the next word is not zero.
class LegacyLoop {
public:
  LegacyLoop(Executor::Executor &Ex,
             const Runtime::Instance::ModuleInstance &Mod, uint32_t At)
      : Count(getWord(Mod, At)), Exit(getWord(Mod, At + 4)) {
    const auto *Func = Mod.findFuncExports("loop");
    EXPECT_TRUE(Func->isCompiledFunction());
    Call = Ex.asyncInvoke(Func, std::array<ValVariant, 1>{At},
                          std::array<ValType, 1>{TypeCode::I32});
  }
  LegacyLoop(const LegacyLoop &) = delete;
  LegacyLoop &operator=(const LegacyLoop &) = delete;
  ~LegacyLoop() {
    release();
    if (!Call.waitFor(Limit)) {
      // The executor would wait for the loop with no bound.
      ADD_FAILURE() << "a released loop still runs";
      std::abort();
    }
  }

  /// Whether the loop passes one more check for a stop after this call starts.
  bool passesCheck() const {
    const uint32_t Start = Count.load();
    const auto Deadline = std::chrono::steady_clock::now() + Limit;
    while (Count.load() - Start < 2) {
      if (isDone() || std::chrono::steady_clock::now() > Deadline) {
        return false;
      }
      std::this_thread::yield();
    }
    return true;
  }
  bool isDone() const { return Call.waitFor(std::chrono::seconds(0)); }
  void release() { Exit.store(1); }
  /// Result of the call, which ended or is released.
  Expect<void> getResult() const {
    if (!Call.waitFor(Limit)) {
      ADD_FAILURE() << "a released loop still runs";
      std::abort();
    }
    EXPECTED_TRY(Call.get());
    return {};
  }

  static constexpr std::chrono::seconds Limit{10};

private:
  static std::atomic<uint32_t> &
  getWord(const Runtime::Instance::ModuleInstance &Mod, uint32_t At) {
    return *Mod.findMemoryExports("memory")
                ->getPointer<std::atomic<uint32_t> *>(At);
  }

  std::atomic<uint32_t> &Count;
  std::atomic<uint32_t> &Exit;
  Async<Expect<std::vector<std::pair<ValVariant, ValType>>>> Call;
};

/// Check that a stop of `Ex` ends exactly one of two compiled loops of `Mod`,
/// an instance of `LegacyWasm`. Which one takes the token is a race.
inline void
expectStopEndsOneLoop(Executor::Executor &Ex,
                      const Runtime::Instance::ModuleInstance &Mod) {
  LegacyLoop First(Ex, Mod, 0);
  LegacyLoop Second(Ex, Mod, 8);
  ASSERT_TRUE(First.passesCheck());
  ASSERT_TRUE(Second.passesCheck());

  Ex.stop();
  const auto Deadline = std::chrono::steady_clock::now() + LegacyLoop::Limit;
  while (!First.isDone() && !Second.isDone()) {
    ASSERT_LT(std::chrono::steady_clock::now(), Deadline)
        << "the stop ended no loop";
    std::this_thread::yield();
  }
  auto &Stopped = First.isDone() ? First : Second;
  auto &Other = First.isDone() ? Second : First;
  const auto Res = Stopped.getResult();
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::Interrupted);
  ASSERT_TRUE(Other.passesCheck()) << "the stop ended both loops";

  Other.release();
  EXPECT_TRUE(Other.getResult());
}

} // namespace LegacyTest
} // namespace WasmEdge
