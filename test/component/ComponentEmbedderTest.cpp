// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- test/component/ComponentEmbedderTest.cpp --------------------------===//
//
// The embedder drives async exports: it reads the streams and futures they
// return.
//
//===----------------------------------------------------------------------===//

#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "common/configure.h"
#include "common/defines.h"
#include "executor/component/executor.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/hostfunc.h"
#include "runtime/instance/component/component.h"
#include "runtime/instance/component/stream.h"
#include "system/wake.h"
#include "vm/component_vm.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace WasmEdge;
using CopyResult = Runtime::Instance::Component::StreamInstance::CopyResult;
using EmbedderStatus = Executor::Component::EmbedderStatus;
using EmbedderWait = Executor::Component::EmbedderWait;

// done(delivered: u32)
class Done : public Runtime::Component::HostFunction<Done> {
public:
  static constexpr const char *ParamNames[] = {"delivered"};
  Done(std::atomic<uint32_t> &D, std::atomic<bool> &C)
      : Delivered(D), Called(C) {}
  Expect<void> body(Runtime::Component::CallingFrame &, uint32_t N) {
    Delivered.store(N);
    Called.store(true);
    return {};
  }

private:
  std::atomic<uint32_t> &Delivered;
  std::atomic<bool> &Called;
};

// The progress of the watcher of a stream that the host writes.
struct DropSignals {
  bool Before = true;
  bool Unknown = false;
  bool Parked = false;
  bool Seen = false;
};

// watch: async func() -> stream<u32>: a detached task waits for the drop.
class Watch : public Runtime::Component::HostFunction<Watch> {
public:
  explicit Watch(DropSignals &S) : HostFunction(true), Sig(S) {}
  Expect<Runtime::Component::Stream<uint32_t>>
  body(Runtime::Component::CallingFrame &Frame) {
    const auto Ends = Frame.getExecutor().newHostStream(
        Frame, false, ComponentValType(ComponentTypeCode::U32));
    const uint32_t Writer = Ends.first;
    Sig.Before = Frame.getExecutor().isStreamPeerDropped(Frame, Writer);
    Sig.Unknown = Frame.getExecutor().isStreamPeerDropped(Frame, UINT32_MAX);
    Frame.spawn([this, Writer](
                    Runtime::Component::CallingFrame &Spawned) -> Expect<void> {
      Sig.Parked = true;
      EXPECTED_TRY(Spawned.waitAny(
          [&Spawned, Writer]() {
            return Spawned.getExecutor().isStreamPeerDropped(Spawned, Writer);
          },
          std::nullopt, {}));
      Sig.Seen = true;
      Spawned.getExecutor().dropStreamHandle(Spawned, Writer);
      return {};
    });
    EXPECTED_TRY(Frame.waitUntil([this]() { return Sig.Parked; }));
    return Runtime::Component::Stream<uint32_t>{Ends.second};
  }

private:
  DropSignals &Sig;
};

// seen: async func() -> u32: returns once the watcher woke.
class Seen : public Runtime::Component::HostFunction<Seen> {
public:
  explicit Seen(DropSignals &S) : HostFunction(true), Sig(S) {}
  Expect<uint32_t> body(Runtime::Component::CallingFrame &Frame) {
    EXPECTED_TRY(Frame.waitUntil([this]() { return Sig.Seen; }));
    return 1U;
  }

private:
  DropSignals &Sig;
};

// The progress of a host write that no reader takes.
struct StopSignals {
  bool Asked = false;
  bool Stop = false;
  bool Done = false;
  uint32_t Result = UINT32_MAX;
};

// feed: async func() -> stream<u32>: a detached task writes 7 until Stop.
class Feed : public Runtime::Component::HostFunction<Feed> {
public:
  explicit Feed(StopSignals &S) : HostFunction(true), Sig(S) {}
  Expect<Runtime::Component::Stream<uint32_t>>
  body(Runtime::Component::CallingFrame &Frame) {
    const auto Ends = Frame.getExecutor().newHostStream(
        Frame, false, ComponentValType(ComponentTypeCode::U32));
    Frame.spawn([this, Writer = Ends.first](
                    Runtime::Component::CallingFrame &Spawned) -> Expect<void> {
      auto &Exec = Spawned.getExecutor();
      auto Res = Exec.writeStream(Spawned, Writer,
                                  {ComponentValVariant{uint32_t(7)}}, [this]() {
                                    Sig.Asked = true;
                                    return Sig.Stop;
                                  });
      Sig.Result = Res ? static_cast<uint32_t>(*Res) : UINT32_MAX;
      Sig.Done = true;
      Exec.dropStreamHandle(Spawned, Writer);
      return {};
    });
    return Runtime::Component::Stream<uint32_t>{Ends.second};
  }

private:
  StopSignals &Sig;
};

// stop: async func() -> u32: lets the write park, stops it, and returns its
// result.
class StopFeed : public Runtime::Component::HostFunction<StopFeed> {
public:
  explicit StopFeed(StopSignals &S) : HostFunction(true), Sig(S) {}
  Expect<uint32_t> body(Runtime::Component::CallingFrame &Frame) {
    EXPECTED_TRY(Frame.sleepFor(std::chrono::milliseconds(10)));
    Sig.Stop = true;
    EXPECTED_TRY(Frame.waitUntil([this]() { return Sig.Done; }));
    return Sig.Result;
  }

private:
  StopSignals &Sig;
};

// Load, validate, and instantiate Wasm against the "host" instance.
void loadWithHost(VM::ComponentVM &VM,
                  const Runtime::Instance::ComponentInstance &Host,
                  Span<const uint8_t> Wasm) {
  VM.getStoreManager().registerInstance(&Host);
  ASSERT_TRUE(VM.loadWasm(Wasm));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
}

Configure componentConf() {
  Configure Conf;
  Conf.addProposal(Proposal::Component);
  return Conf;
}

// The agent-shaped guest: `run` streams events and settles a future,
// `run-and-trap` traps after one event, and `consume` sums a stream.
// (component
//   (import "host" (instance $h
//     (export "done" (func (param "delivered" u32)))))
//   (type $body' (variant (case "text" string) (case "nums" (list u32))))
//   (export $body "body" (type $body'))
//   (type $ev' (record (field "seq" u32) (field "body" $body)))
//   (export $ev "ev" (type $ev'))
//   (type $st (stream $ev))
//   (type $ft (future (result u32 (error string))))
//   (type $su (stream u32))
//   (type $fu (future u32))
//   (core module $Mem
//     (memory (export "mem") 1)
//     ;; The events: seq, case, then the pointer and length of the payload.
//     (data (i32.const 1024)
//       "\00\00\00\00\00\00\00\00\00\08\00\00\05\00\00\00"
//       "\01\00\00\00\01\00\00\00\10\08\00\00\03\00\00\00"
//       "\02\00\00\00\00\00\00\00\20\08\00\00\03\00\00\00")
//     ;; ok(3) at 1088 and err("dropped") at 1104.
//     (data (i32.const 1088) "\00\00\00\00\03\00\00\00\00\00\00\00")
//     (data (i32.const 1104) "\01\00\00\00\30\08\00\00\07\00\00\00")
//     (data (i32.const 2048) "hello")
//     (data (i32.const 2064) "\01\00\00\00\02\00\00\00\03\00\00\00")
//     (data (i32.const 2080) "bye")
//     (data (i32.const 2096) "dropped"))
//   (core instance $mem (instantiate $Mem))
//   (alias core export $mem "mem" (core memory $memory))
//   (canon lower (func $h "done") (core func $done))
//   (canon stream.new $st (core func $snew))
//   (canon stream.write $st (memory $memory) (core func $swrite))
//   (canon stream.drop-writable $st (core func $sdropw))
//   (canon future.new $ft (core func $fnew))
//   (canon future.write $ft (memory $memory) (core func $fwrite))
//   (canon future.drop-writable $ft (core func $fdropw))
//   (canon task.return (result (tuple $st $ft)) (core func $return))
//   (canon stream.read $su (memory $memory) (core func $uread))
//   (canon stream.drop-readable $su (core func $udropr))
//   (canon future.new $fu (core func $unew))
//   (canon future.write $fu (memory $memory) (core func $uwrite))
//   (canon future.drop-writable $fu (core func $udropw))
//   (canon task.return (result $fu) (core func $ureturn))
//   (core module $M
//     (import "" "done" (func $done (param i32)))
//     (import "" "snew" (func $snew (result i64)))
//     (import "" "swrite" (func $swrite (param i32 i32 i32) (result i32)))
//     (import "" "sdropw" (func $sdropw (param i32)))
//     (import "" "fnew" (func $fnew (result i64)))
//     (import "" "fwrite" (func $fwrite (param i32 i32) (result i32)))
//     (import "" "fdropw" (func $fdropw (param i32)))
//     (import "" "return" (func $return (param i32 i32)))
//     (import "" "uread" (func $uread (param i32 i32 i32) (result i32)))
//     (import "" "udropr" (func $udropr (param i32)))
//     (import "" "unew" (func $unew (result i64)))
//     (import "" "uwrite" (func $uwrite (param i32 i32) (result i32)))
//     (import "" "udropw" (func $udropw (param i32)))
//     (import "" "ureturn" (func $ureturn (param i32)))
//     (import "" "mem" (memory 1))
//     ;; Return both readable ends; the writable ends go to the locals.
//     (func $start (result i64)
//       (local $sp i64) (local $fp i64)
//       (local.set $sp (call $snew))
//       (local.set $fp (call $fnew))
//       (call $return (i32.wrap_i64 (local.get $sp))
//         (i32.wrap_i64 (local.get $fp)))
//       (i64.or (i64.shr_u (local.get $sp) (i64.const 32))
//         (i64.and (local.get $fp) (i64.const 0xffffffff00000000))))
//     ;; Write the three events, then the outcome to the future.
//     (func (export "run") (local $ends i64) (local $sw i32) (local $fw i32)
//       (local $n i32) (local $r i32)
//       (local.set $ends (call $start))
//       (local.set $sw (i32.wrap_i64 (local.get $ends)))
//       (local.set $fw (i32.wrap_i64 (i64.shr_u (local.get $ends)
//         (i64.const 32))))
//       (block $stop
//         (loop $next
//           (br_if $stop (i32.eq (local.get $n) (i32.const 3)))
//           (local.set $r (call $swrite (local.get $sw)
//             (i32.add (i32.const 1024) (i32.shl (local.get $n) (i32.const 4)))
//             (i32.const 1)))
//           (br_if $stop (i32.eq (i32.and (local.get $r) (i32.const 0xf))
//             (i32.const 1)))
//           (local.set $n (i32.add (local.get $n) (i32.const 1)))
//           (br $next)))
//       (call $sdropw (local.get $sw))
//       (drop (call $fwrite (local.get $fw)
//         (select (i32.const 1088) (i32.const 1104)
//           (i32.eq (local.get $n) (i32.const 3)))))
//       (call $fdropw (local.get $fw))
//       (call $done (local.get $n)))
//     ;; Write event 0, then trap.
//     (func (export "run-and-trap") (local $ends i64)
//       (local.set $ends (call $start))
//       (drop (call $swrite (i32.wrap_i64 (local.get $ends)) (i32.const 1024)
//         (i32.const 1)))
//       unreachable)
//     ;; Sum the stream one element at a time, then write the sum.
//     (func (export "consume") (param $s i32) (local $fp i64) (local $fw i32)
//       (local $sum i32) (local $r i32)
//       (local.set $fp (call $unew))
//       (local.set $fw (i32.wrap_i64 (i64.shr_u (local.get $fp)
//         (i64.const 32))))
//       (call $ureturn (i32.wrap_i64 (local.get $fp)))
//       (block $stop
//         (loop $next
//           (local.set $r (call $uread (local.get $s) (i32.const 3072)
//             (i32.const 1)))
//           (if (i32.ge_u (local.get $r) (i32.const 0x10))
//             (then (local.set $sum (i32.add (local.get $sum)
//               (i32.load (i32.const 3072))))))
//           (br_if $stop (i32.eq (i32.and (local.get $r) (i32.const 0xf))
//             (i32.const 1)))
//           (br $next)))
//       (call $udropr (local.get $s))
//       (i32.store (i32.const 3072) (local.get $sum))
//       (drop (call $uwrite (local.get $fw) (i32.const 3072)))
//       (call $udropw (local.get $fw))))
//   (core instance $m (instantiate $M (with "" (instance
//     (export "done" (func $done))
//     (export "snew" (func $snew))
//     (export "swrite" (func $swrite))
//     (export "sdropw" (func $sdropw))
//     (export "fnew" (func $fnew))
//     (export "fwrite" (func $fwrite))
//     (export "fdropw" (func $fdropw))
//     (export "return" (func $return))
//     (export "uread" (func $uread))
//     (export "udropr" (func $udropr))
//     (export "unew" (func $unew))
//     (export "uwrite" (func $uwrite))
//     (export "udropw" (func $udropw))
//     (export "ureturn" (func $ureturn))
//     (export "mem" (memory $memory))))))
//   (func (export "run") async (result (tuple $st $ft))
//     (canon lift (core func $m "run") async))
//   (func (export "run-and-trap") async (result (tuple $st $ft))
//     (canon lift (core func $m "run-and-trap") async))
//   (func (export "consume") async (param "s" $su) (result $fu)
//     (canon lift (core func $m "consume") async)))
const std::array<WasmEdge::Byte, 1601> EmbedderWasm{
    0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x1c, 0x01, 0x42,
    0x02, 0x01, 0x40, 0x01, 0x09, 0x64, 0x65, 0x6c, 0x69, 0x76, 0x65, 0x72,
    0x65, 0x64, 0x79, 0x01, 0x00, 0x04, 0x00, 0x04, 0x64, 0x6f, 0x6e, 0x65,
    0x01, 0x00, 0x0a, 0x09, 0x01, 0x00, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x05,
    0x00, 0x07, 0x15, 0x02, 0x70, 0x79, 0x71, 0x02, 0x04, 0x74, 0x65, 0x78,
    0x74, 0x01, 0x73, 0x00, 0x04, 0x6e, 0x75, 0x6d, 0x73, 0x01, 0x01, 0x00,
    0x0b, 0x0a, 0x01, 0x00, 0x04, 0x62, 0x6f, 0x64, 0x79, 0x03, 0x02, 0x00,
    0x07, 0x0e, 0x01, 0x72, 0x02, 0x03, 0x73, 0x65, 0x71, 0x79, 0x04, 0x62,
    0x6f, 0x64, 0x79, 0x03, 0x0b, 0x08, 0x01, 0x00, 0x02, 0x65, 0x76, 0x03,
    0x04, 0x00, 0x07, 0x12, 0x05, 0x66, 0x01, 0x05, 0x6a, 0x01, 0x79, 0x01,
    0x73, 0x65, 0x01, 0x07, 0x66, 0x01, 0x79, 0x65, 0x01, 0x79, 0x01, 0xb4,
    0x01, 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x05, 0x03, 0x01,
    0x00, 0x01, 0x07, 0x07, 0x01, 0x03, 0x6d, 0x65, 0x6d, 0x02, 0x00, 0x0b,
    0x8e, 0x01, 0x07, 0x00, 0x41, 0x80, 0x08, 0x0b, 0x30, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x05, 0x00, 0x00,
    0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x10, 0x08, 0x00,
    0x00, 0x03, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x20, 0x08, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x41, 0xc0,
    0x08, 0x0b, 0x0c, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x41, 0xd0, 0x08, 0x0b, 0x0c, 0x01, 0x00, 0x00,
    0x00, 0x30, 0x08, 0x00, 0x00, 0x07, 0x00, 0x00, 0x00, 0x00, 0x41, 0x80,
    0x10, 0x0b, 0x05, 0x68, 0x65, 0x6c, 0x6c, 0x6f, 0x00, 0x41, 0x90, 0x10,
    0x0b, 0x0c, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x03, 0x00,
    0x00, 0x00, 0x00, 0x41, 0xa0, 0x10, 0x0b, 0x03, 0x62, 0x79, 0x65, 0x00,
    0x41, 0xb0, 0x10, 0x0b, 0x07, 0x64, 0x72, 0x6f, 0x70, 0x70, 0x65, 0x64,
    0x00, 0x0b, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x04, 0x03, 0x4d, 0x65,
    0x6d, 0x02, 0x04, 0x01, 0x00, 0x00, 0x00, 0x06, 0x11, 0x02, 0x00, 0x02,
    0x01, 0x00, 0x03, 0x6d, 0x65, 0x6d, 0x01, 0x00, 0x00, 0x04, 0x64, 0x6f,
    0x6e, 0x65, 0x08, 0x17, 0x07, 0x01, 0x00, 0x00, 0x00, 0x0e, 0x06, 0x10,
    0x06, 0x01, 0x03, 0x00, 0x14, 0x06, 0x15, 0x08, 0x17, 0x08, 0x01, 0x03,
    0x00, 0x1b, 0x08, 0x07, 0x05, 0x01, 0x6f, 0x02, 0x06, 0x08, 0x08, 0x19,
    0x07, 0x09, 0x00, 0x0b, 0x00, 0x0f, 0x09, 0x01, 0x03, 0x00, 0x13, 0x09,
    0x15, 0x0a, 0x17, 0x0a, 0x01, 0x03, 0x00, 0x1b, 0x0a, 0x09, 0x00, 0x0a,
    0x00, 0x01, 0xc1, 0x05, 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    0x01, 0x1e, 0x06, 0x60, 0x01, 0x7f, 0x00, 0x60, 0x00, 0x01, 0x7e, 0x60,
    0x03, 0x7f, 0x7f, 0x7f, 0x01, 0x7f, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f,
    0x60, 0x02, 0x7f, 0x7f, 0x00, 0x60, 0x00, 0x00, 0x02, 0x8d, 0x01, 0x0f,
    0x00, 0x04, 0x64, 0x6f, 0x6e, 0x65, 0x00, 0x00, 0x00, 0x04, 0x73, 0x6e,
    0x65, 0x77, 0x00, 0x01, 0x00, 0x06, 0x73, 0x77, 0x72, 0x69, 0x74, 0x65,
    0x00, 0x02, 0x00, 0x06, 0x73, 0x64, 0x72, 0x6f, 0x70, 0x77, 0x00, 0x00,
    0x00, 0x04, 0x66, 0x6e, 0x65, 0x77, 0x00, 0x01, 0x00, 0x06, 0x66, 0x77,
    0x72, 0x69, 0x74, 0x65, 0x00, 0x03, 0x00, 0x06, 0x66, 0x64, 0x72, 0x6f,
    0x70, 0x77, 0x00, 0x00, 0x00, 0x06, 0x72, 0x65, 0x74, 0x75, 0x72, 0x6e,
    0x00, 0x04, 0x00, 0x05, 0x75, 0x72, 0x65, 0x61, 0x64, 0x00, 0x02, 0x00,
    0x06, 0x75, 0x64, 0x72, 0x6f, 0x70, 0x72, 0x00, 0x00, 0x00, 0x04, 0x75,
    0x6e, 0x65, 0x77, 0x00, 0x01, 0x00, 0x06, 0x75, 0x77, 0x72, 0x69, 0x74,
    0x65, 0x00, 0x03, 0x00, 0x06, 0x75, 0x64, 0x72, 0x6f, 0x70, 0x77, 0x00,
    0x00, 0x00, 0x07, 0x75, 0x72, 0x65, 0x74, 0x75, 0x72, 0x6e, 0x00, 0x00,
    0x00, 0x03, 0x6d, 0x65, 0x6d, 0x02, 0x00, 0x01, 0x03, 0x05, 0x04, 0x01,
    0x05, 0x05, 0x00, 0x07, 0x20, 0x03, 0x03, 0x72, 0x75, 0x6e, 0x00, 0x0f,
    0x0c, 0x72, 0x75, 0x6e, 0x2d, 0x61, 0x6e, 0x64, 0x2d, 0x74, 0x72, 0x61,
    0x70, 0x00, 0x10, 0x07, 0x63, 0x6f, 0x6e, 0x73, 0x75, 0x6d, 0x65, 0x00,
    0x11, 0x0a, 0x80, 0x02, 0x04, 0x23, 0x01, 0x02, 0x7e, 0x10, 0x01, 0x21,
    0x00, 0x10, 0x04, 0x21, 0x01, 0x20, 0x00, 0xa7, 0x20, 0x01, 0xa7, 0x10,
    0x07, 0x20, 0x00, 0x42, 0x20, 0x88, 0x20, 0x01, 0x42, 0x80, 0x80, 0x80,
    0x80, 0x70, 0x83, 0x84, 0x0b, 0x65, 0x02, 0x01, 0x7e, 0x04, 0x7f, 0x10,
    0x0e, 0x21, 0x00, 0x20, 0x00, 0xa7, 0x21, 0x01, 0x20, 0x00, 0x42, 0x20,
    0x88, 0xa7, 0x21, 0x02, 0x02, 0x40, 0x03, 0x40, 0x20, 0x03, 0x41, 0x03,
    0x46, 0x0d, 0x01, 0x20, 0x01, 0x41, 0x80, 0x08, 0x20, 0x03, 0x41, 0x04,
    0x74, 0x6a, 0x41, 0x01, 0x10, 0x02, 0x21, 0x04, 0x20, 0x04, 0x41, 0x0f,
    0x71, 0x41, 0x01, 0x46, 0x0d, 0x01, 0x20, 0x03, 0x41, 0x01, 0x6a, 0x21,
    0x03, 0x0c, 0x00, 0x0b, 0x0b, 0x20, 0x01, 0x10, 0x03, 0x20, 0x02, 0x41,
    0xc0, 0x08, 0x41, 0xd0, 0x08, 0x20, 0x03, 0x41, 0x03, 0x46, 0x1b, 0x10,
    0x05, 0x1a, 0x20, 0x02, 0x10, 0x06, 0x20, 0x03, 0x10, 0x00, 0x0b, 0x14,
    0x01, 0x01, 0x7e, 0x10, 0x0e, 0x21, 0x00, 0x20, 0x00, 0xa7, 0x41, 0x80,
    0x08, 0x41, 0x01, 0x10, 0x02, 0x1a, 0x00, 0x0b, 0x5f, 0x02, 0x01, 0x7e,
    0x03, 0x7f, 0x10, 0x0a, 0x21, 0x01, 0x20, 0x01, 0x42, 0x20, 0x88, 0xa7,
    0x21, 0x02, 0x20, 0x01, 0xa7, 0x10, 0x0d, 0x02, 0x40, 0x03, 0x40, 0x20,
    0x00, 0x41, 0x80, 0x18, 0x41, 0x01, 0x10, 0x08, 0x21, 0x04, 0x20, 0x04,
    0x41, 0x10, 0x4f, 0x04, 0x40, 0x20, 0x03, 0x41, 0x80, 0x18, 0x28, 0x02,
    0x00, 0x6a, 0x21, 0x03, 0x0b, 0x20, 0x04, 0x41, 0x0f, 0x71, 0x41, 0x01,
    0x46, 0x0d, 0x01, 0x0c, 0x00, 0x0b, 0x0b, 0x20, 0x00, 0x10, 0x09, 0x41,
    0x80, 0x18, 0x20, 0x03, 0x36, 0x02, 0x00, 0x20, 0x02, 0x41, 0x80, 0x18,
    0x10, 0x0b, 0x1a, 0x20, 0x02, 0x10, 0x0c, 0x0b, 0x00, 0xda, 0x01, 0x04,
    0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02, 0x01, 0x4d, 0x01, 0x70, 0x0f, 0x00,
    0x04, 0x64, 0x6f, 0x6e, 0x65, 0x01, 0x04, 0x73, 0x6e, 0x65, 0x77, 0x02,
    0x06, 0x73, 0x77, 0x72, 0x69, 0x74, 0x65, 0x03, 0x06, 0x73, 0x64, 0x72,
    0x6f, 0x70, 0x77, 0x04, 0x04, 0x66, 0x6e, 0x65, 0x77, 0x05, 0x06, 0x66,
    0x77, 0x72, 0x69, 0x74, 0x65, 0x06, 0x06, 0x66, 0x64, 0x72, 0x6f, 0x70,
    0x77, 0x07, 0x06, 0x72, 0x65, 0x74, 0x75, 0x72, 0x6e, 0x08, 0x05, 0x75,
    0x72, 0x65, 0x61, 0x64, 0x09, 0x06, 0x75, 0x64, 0x72, 0x6f, 0x70, 0x72,
    0x0a, 0x04, 0x75, 0x6e, 0x65, 0x77, 0x0b, 0x06, 0x75, 0x77, 0x72, 0x69,
    0x74, 0x65, 0x0c, 0x06, 0x75, 0x64, 0x72, 0x6f, 0x70, 0x77, 0x0d, 0x07,
    0x75, 0x72, 0x65, 0x74, 0x75, 0x72, 0x6e, 0x0e, 0x05, 0x73, 0x74, 0x61,
    0x72, 0x74, 0x02, 0x3e, 0x04, 0x0e, 0x02, 0x00, 0x02, 0x73, 0x70, 0x01,
    0x02, 0x66, 0x70, 0x0f, 0x05, 0x00, 0x04, 0x65, 0x6e, 0x64, 0x73, 0x01,
    0x02, 0x73, 0x77, 0x02, 0x02, 0x66, 0x77, 0x03, 0x01, 0x6e, 0x04, 0x01,
    0x72, 0x10, 0x01, 0x00, 0x04, 0x65, 0x6e, 0x64, 0x73, 0x11, 0x05, 0x00,
    0x01, 0x73, 0x01, 0x02, 0x66, 0x70, 0x02, 0x02, 0x66, 0x77, 0x03, 0x03,
    0x73, 0x75, 0x6d, 0x04, 0x01, 0x72, 0x03, 0x1d, 0x02, 0x0f, 0x02, 0x00,
    0x04, 0x73, 0x74, 0x6f, 0x70, 0x01, 0x04, 0x6e, 0x65, 0x78, 0x74, 0x11,
    0x02, 0x00, 0x04, 0x73, 0x74, 0x6f, 0x70, 0x01, 0x04, 0x6e, 0x65, 0x78,
    0x74, 0x02, 0x85, 0x01, 0x02, 0x01, 0x0f, 0x04, 0x64, 0x6f, 0x6e, 0x65,
    0x00, 0x00, 0x04, 0x73, 0x6e, 0x65, 0x77, 0x00, 0x01, 0x06, 0x73, 0x77,
    0x72, 0x69, 0x74, 0x65, 0x00, 0x02, 0x06, 0x73, 0x64, 0x72, 0x6f, 0x70,
    0x77, 0x00, 0x03, 0x04, 0x66, 0x6e, 0x65, 0x77, 0x00, 0x04, 0x06, 0x66,
    0x77, 0x72, 0x69, 0x74, 0x65, 0x00, 0x05, 0x06, 0x66, 0x64, 0x72, 0x6f,
    0x70, 0x77, 0x00, 0x06, 0x06, 0x72, 0x65, 0x74, 0x75, 0x72, 0x6e, 0x00,
    0x07, 0x05, 0x75, 0x72, 0x65, 0x61, 0x64, 0x00, 0x08, 0x06, 0x75, 0x64,
    0x72, 0x6f, 0x70, 0x72, 0x00, 0x09, 0x04, 0x75, 0x6e, 0x65, 0x77, 0x00,
    0x0a, 0x06, 0x75, 0x77, 0x72, 0x69, 0x74, 0x65, 0x00, 0x0b, 0x06, 0x75,
    0x64, 0x72, 0x6f, 0x70, 0x77, 0x00, 0x0c, 0x07, 0x75, 0x72, 0x65, 0x74,
    0x75, 0x72, 0x6e, 0x00, 0x0d, 0x03, 0x6d, 0x65, 0x6d, 0x02, 0x00, 0x00,
    0x01, 0x01, 0x00, 0x12, 0x01, 0x07, 0x09, 0x02, 0x6f, 0x02, 0x06, 0x08,
    0x43, 0x00, 0x00, 0x0c, 0x06, 0x09, 0x01, 0x00, 0x00, 0x01, 0x02, 0x03,
    0x72, 0x75, 0x6e, 0x08, 0x07, 0x01, 0x00, 0x00, 0x0e, 0x01, 0x06, 0x0d,
    0x07, 0x09, 0x02, 0x6f, 0x02, 0x06, 0x08, 0x43, 0x00, 0x00, 0x0e, 0x06,
    0x12, 0x01, 0x00, 0x00, 0x01, 0x02, 0x0c, 0x72, 0x75, 0x6e, 0x2d, 0x61,
    0x6e, 0x64, 0x2d, 0x74, 0x72, 0x61, 0x70, 0x08, 0x07, 0x01, 0x00, 0x00,
    0x0f, 0x01, 0x06, 0x0f, 0x07, 0x08, 0x01, 0x43, 0x01, 0x01, 0x73, 0x09,
    0x00, 0x0a, 0x06, 0x0d, 0x01, 0x00, 0x00, 0x01, 0x02, 0x07, 0x63, 0x6f,
    0x6e, 0x73, 0x75, 0x6d, 0x65, 0x08, 0x07, 0x01, 0x00, 0x00, 0x10, 0x01,
    0x06, 0x10, 0x0b, 0x26, 0x03, 0x00, 0x03, 0x72, 0x75, 0x6e, 0x01, 0x01,
    0x00, 0x00, 0x0c, 0x72, 0x75, 0x6e, 0x2d, 0x61, 0x6e, 0x64, 0x2d, 0x74,
    0x72, 0x61, 0x70, 0x01, 0x02, 0x00, 0x00, 0x07, 0x63, 0x6f, 0x6e, 0x73,
    0x75, 0x6d, 0x65, 0x01, 0x03, 0x00, 0x00, 0xd4, 0x01, 0x0e, 0x63, 0x6f,
    0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65,
    0x01, 0x6b, 0x00, 0x00, 0x0e, 0x00, 0x04, 0x64, 0x6f, 0x6e, 0x65, 0x01,
    0x04, 0x73, 0x6e, 0x65, 0x77, 0x02, 0x06, 0x73, 0x77, 0x72, 0x69, 0x74,
    0x65, 0x03, 0x06, 0x73, 0x64, 0x72, 0x6f, 0x70, 0x77, 0x04, 0x04, 0x66,
    0x6e, 0x65, 0x77, 0x05, 0x06, 0x66, 0x77, 0x72, 0x69, 0x74, 0x65, 0x06,
    0x06, 0x66, 0x64, 0x72, 0x6f, 0x70, 0x77, 0x07, 0x06, 0x72, 0x65, 0x74,
    0x75, 0x72, 0x6e, 0x08, 0x05, 0x75, 0x72, 0x65, 0x61, 0x64, 0x09, 0x06,
    0x75, 0x64, 0x72, 0x6f, 0x70, 0x72, 0x0a, 0x04, 0x75, 0x6e, 0x65, 0x77,
    0x0b, 0x06, 0x75, 0x77, 0x72, 0x69, 0x74, 0x65, 0x0c, 0x06, 0x75, 0x64,
    0x72, 0x6f, 0x70, 0x77, 0x0d, 0x07, 0x75, 0x72, 0x65, 0x74, 0x75, 0x72,
    0x6e, 0x01, 0x0b, 0x00, 0x02, 0x01, 0x00, 0x06, 0x6d, 0x65, 0x6d, 0x6f,
    0x72, 0x79, 0x01, 0x0b, 0x00, 0x11, 0x02, 0x00, 0x03, 0x4d, 0x65, 0x6d,
    0x01, 0x01, 0x4d, 0x01, 0x0b, 0x00, 0x12, 0x02, 0x00, 0x03, 0x6d, 0x65,
    0x6d, 0x02, 0x01, 0x6d, 0x01, 0x28, 0x03, 0x08, 0x02, 0x05, 0x62, 0x6f,
    0x64, 0x79, 0x27, 0x03, 0x04, 0x62, 0x6f, 0x64, 0x79, 0x04, 0x03, 0x65,
    0x76, 0x27, 0x05, 0x02, 0x65, 0x76, 0x06, 0x02, 0x73, 0x74, 0x08, 0x02,
    0x66, 0x74, 0x09, 0x02, 0x73, 0x75, 0x0a, 0x02, 0x66, 0x75, 0x01, 0x05,
    0x05, 0x01, 0x00, 0x01, 0x68};

// The record of one event read from the stream of `run`.
struct Event {
  uint32_t Seq;
  uint32_t Case;
  ComponentValVariant Payload;
};

Event toEvent(const ComponentValVariant &Val) {
  const auto &Record = getComponentVal<RecordVal>(Val);
  const auto &Body = getComponentVal<VariantVal>(Record.Fields[1]);
  return {std::get<uint32_t>(Record.Fields[0]), Body.Case, *Body.Payload};
}

TEST(ComponentEmbedderTest, ReadTypedStreamAndFuture) {
  // Test embedder reads.
  // 1. run returns a stream handle and a future handle.
  // 2. Three reads give the events in order, with records, variants and
  //    lists intact; the guest runs between reads.
  // 3. A read after the writer dropped gives Dropped and 0, twice; the
  //    drop then succeeds, and a second drop fails.
  // 4. The future read gives ok(3), and settle then runs the guest to its
  //    end.
  // 5. A read on a writable or unknown handle fails and the next read works.
  // 6. A VM without an active instance refuses the read.
  // 7. A read of 0 or of too many values fails, and the next read works on
  //    the same OS thread.
  // 8. A future read that nothing can end returns a deadlock, and the
  //    instance stays usable.
  std::atomic<uint32_t> Delivered{0};
  std::atomic<bool> Called{false};
  Runtime::Instance::ComponentInstance Host("host");
  Host.addHostFunc("done", std::make_unique<Done>(Delivered, Called));
  VM::ComponentVM VM(componentConf());
  loadWithHost(VM, Host, EmbedderWasm);

  // run returns a stream handle and a future handle.
  auto Run = VM.execute("run");
  ASSERT_TRUE(Run);
  ASSERT_EQ(Run->size(), 1U);
  const auto &Ends = getComponentVal<TupleVal>((*Run)[0].first).Values;
  ASSERT_EQ(Ends.size(), 2U);
  ASSERT_TRUE(isComponentVal<StreamFutureVal>(Ends[0]));
  ASSERT_TRUE(isComponentVal<StreamFutureVal>(Ends[1]));
  const uint32_t StreamIdx =
      getComponentVal<StreamFutureVal>(Ends[0]).HandleIdx;
  const uint32_t FutureIdx =
      getComponentVal<StreamFutureVal>(Ends[1]).HandleIdx;
  EXPECT_NE(StreamIdx, 0U);
  EXPECT_NE(FutureIdx, 0U);
  std::vector<ComponentValVariant> Out;

  // A read on an unknown handle fails.
  {
    auto Unknown = VM.readStream(StreamIdx + 1000, Out, 1);
    ASSERT_FALSE(Unknown);
    EXPECT_EQ(Unknown.error(), ErrCode::Value::ComponentUnknownHandle);
  }

  // A read of 0 or of too many values fails.
  {
    Out.assign(1, ComponentValVariant{});
    auto Zero = VM.readStream(StreamIdx, Out, 0);
    ASSERT_FALSE(Zero);
    EXPECT_EQ(Zero.error(), ErrCode::Value::FuncSigMismatch);
    EXPECT_TRUE(Out.empty());
    auto Huge = VM.readStream(StreamIdx, Out, UINT32_MAX);
    ASSERT_FALSE(Huge);
    EXPECT_EQ(Huge.error(), ErrCode::Value::ComponentStreamCountTooLarge);
  }

  // A future read that nothing can end returns a deadlock.
  {
    auto Stuck = VM.readStream(FutureIdx, Out, 1);
    ASSERT_FALSE(Stuck);
    EXPECT_EQ(Stuck.error(), ErrCode::Value::ComponentAsyncDeadlock);
    EXPECT_TRUE(Out.empty());
  }

  // Three reads give the events in order.
  {
    auto Read = VM.readStream(StreamIdx, Out, 1);
    ASSERT_TRUE(Read);
    EXPECT_EQ(Read->Status, EmbedderStatus::Done);
    EXPECT_EQ(Read->Result, CopyResult::Completed);
    EXPECT_EQ(Read->Moved, 1U);
    ASSERT_EQ(Out.size(), 1U);
    const Event Ev = toEvent(Out[0]);
    EXPECT_EQ(Ev.Seq, 0U);
    EXPECT_EQ(Ev.Case, 0U);
    EXPECT_EQ(std::get<std::string>(Ev.Payload), "hello");
  }
  {
    auto Read = VM.readStream(StreamIdx, Out, 1);
    ASSERT_TRUE(Read);
    EXPECT_EQ(Read->Result, CopyResult::Completed);
    EXPECT_EQ(Read->Moved, 1U);
    ASSERT_EQ(Out.size(), 1U);
    const Event Ev = toEvent(Out[0]);
    EXPECT_EQ(Ev.Seq, 1U);
    EXPECT_EQ(Ev.Case, 1U);
    const auto &Nums = getComponentVal<ListVal>(Ev.Payload).Elements;
    ASSERT_EQ(Nums.size(), 3U);
    EXPECT_EQ(std::get<uint32_t>(Nums[0]), 1U);
    EXPECT_EQ(std::get<uint32_t>(Nums[1]), 2U);
    EXPECT_EQ(std::get<uint32_t>(Nums[2]), 3U);
  }
  {
    auto Read = VM.readStream(StreamIdx, Out, 1);
    ASSERT_TRUE(Read);
    EXPECT_EQ(Read->Result, CopyResult::Completed);
    ASSERT_EQ(Out.size(), 1U);
    const Event Ev = toEvent(Out[0]);
    EXPECT_EQ(Ev.Seq, 2U);
    EXPECT_EQ(Ev.Case, 0U);
    EXPECT_EQ(std::get<std::string>(Ev.Payload), "bye");
  }

  // A read after the writer dropped gives Dropped and 0, twice.
  for (int I = 0; I < 2; ++I) {
    auto Read = VM.readStream(StreamIdx, Out, 1);
    ASSERT_TRUE(Read);
    EXPECT_EQ(Read->Status, EmbedderStatus::Done);
    EXPECT_EQ(Read->Result, CopyResult::Dropped);
    EXPECT_EQ(Read->Moved, 0U);
    EXPECT_TRUE(Out.empty());
  }

  // The drop of the stream handle succeeds, and a second drop fails.
  {
    ASSERT_TRUE(VM.dropStream(StreamIdx));
    auto Again = VM.dropStream(StreamIdx);
    ASSERT_FALSE(Again);
    EXPECT_EQ(Again.error(), ErrCode::Value::ComponentUnknownHandle);
  }

  // The future read gives ok(3).
  {
    auto Read = VM.readStream(FutureIdx, Out, 1);
    ASSERT_TRUE(Read);
    EXPECT_EQ(Read->Result, CopyResult::Completed);
    ASSERT_EQ(Out.size(), 1U);
    const auto &Outcome = getComponentVal<ResultVal>(Out[0]);
    EXPECT_TRUE(Outcome.IsOk);
    ASSERT_TRUE(Outcome.Payload.has_value());
    EXPECT_EQ(std::get<uint32_t>(*Outcome.Payload), 3U);
  }
  {
    EmbedderWait Wait;
    Wait.Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    auto Settled = VM.settle(Wait);
    ASSERT_TRUE(Settled);
    EXPECT_EQ(*Settled, EmbedderStatus::Done);
    EXPECT_TRUE(Called.load());
    EXPECT_EQ(Delivered.load(), 3U);
  }

  // A VM without an active instance refuses the read.
  {
    VM::ComponentVM Empty(componentConf());
    auto Read = Empty.readStream(1, Out, 1);
    ASSERT_FALSE(Read);
    EXPECT_EQ(Read.error(), ErrCode::Value::WrongInstanceAddress);
  }
}

TEST(ComponentEmbedderTest, DropAndSettle) {
  // Test the embedder leaving a run early.
  // 1. A drop of the readable end reaches the guest as a drop.
  // 2. After both ends are dropped, settle runs the guest to its end.
  // 3. A settle with nothing left returns at once.
  // 4. A settle that nothing can end returns a deadlock, and after both
  //    drops a settle runs the guest to its end.
  using Clock = std::chrono::steady_clock;
  std::atomic<uint32_t> Delivered{0};
  std::atomic<bool> Called{false};
  Runtime::Instance::ComponentInstance Host("host");
  Host.addHostFunc("done", std::make_unique<Done>(Delivered, Called));
  VM::ComponentVM VM(componentConf());
  loadWithHost(VM, Host, EmbedderWasm);
  std::vector<ComponentValVariant> Out;

  // A drop of the readable end reaches the guest as a drop.
  {
    auto Run = VM.execute("run");
    ASSERT_TRUE(Run);
    const auto &Ends = getComponentVal<TupleVal>((*Run)[0].first).Values;
    ASSERT_EQ(Ends.size(), 2U);
    const uint32_t StreamIdx =
        getComponentVal<StreamFutureVal>(Ends[0]).HandleIdx;
    const uint32_t FutureIdx =
        getComponentVal<StreamFutureVal>(Ends[1]).HandleIdx;
    auto Read = VM.readStream(StreamIdx, Out, 1);
    ASSERT_TRUE(Read);
    EXPECT_EQ(Read->Moved, 1U);
    ASSERT_TRUE(VM.dropStream(StreamIdx));
    auto Fut = VM.readStream(FutureIdx, Out, 1);
    ASSERT_TRUE(Fut);
    EXPECT_EQ(Fut->Result, CopyResult::Completed);
    ASSERT_EQ(Out.size(), 1U);
    const auto &Outcome = getComponentVal<ResultVal>(Out[0]);
    EXPECT_FALSE(Outcome.IsOk);
    ASSERT_TRUE(Outcome.Payload.has_value());
    EXPECT_EQ(std::get<std::string>(*Outcome.Payload), "dropped");
  }

  // After both ends are dropped, settle runs the guest to its end.
  {
    Delivered.store(99);
    Called.store(false);
    auto Run = VM.execute("run");
    ASSERT_TRUE(Run);
    const auto &Ends = getComponentVal<TupleVal>((*Run)[0].first).Values;
    ASSERT_EQ(Ends.size(), 2U);
    const uint32_t StreamIdx =
        getComponentVal<StreamFutureVal>(Ends[0]).HandleIdx;
    const uint32_t FutureIdx =
        getComponentVal<StreamFutureVal>(Ends[1]).HandleIdx;
    ASSERT_TRUE(VM.readStream(StreamIdx, Out, 1));
    // One turn for the guest to collect its write before the drop.
    {
      EmbedderWait Turn;
      Turn.Deadline = Clock::now() - std::chrono::seconds(1);
      auto Ran = VM.settle(Turn);
      ASSERT_TRUE(Ran);
      EXPECT_EQ(*Ran, EmbedderStatus::TimedOut);
    }
    ASSERT_TRUE(VM.dropStream(StreamIdx));
    ASSERT_TRUE(VM.dropStream(FutureIdx));
    EmbedderWait Wait;
    Wait.Deadline = Clock::now() + std::chrono::seconds(5);
    auto Settled = VM.settle(Wait);
    ASSERT_TRUE(Settled);
    EXPECT_EQ(*Settled, EmbedderStatus::Done);
    EXPECT_TRUE(Called.load());
    EXPECT_EQ(Delivered.load(), 1U);
  }

  // A settle with nothing left returns at once.
  {
    const auto Start = Clock::now();
    EmbedderWait Wait;
    Wait.Deadline = Start + std::chrono::seconds(1);
    auto Settled = VM.settle(Wait);
    ASSERT_TRUE(Settled);
    EXPECT_EQ(*Settled, EmbedderStatus::Done);
    EXPECT_LT(Clock::now() - Start, std::chrono::milliseconds(500));
  }

  // A settle that nothing can end returns a deadlock.
  {
    Delivered.store(99);
    Called.store(false);
    auto Run = VM.execute("run");
    ASSERT_TRUE(Run);
    const auto &Ends = getComponentVal<TupleVal>((*Run)[0].first).Values;
    ASSERT_EQ(Ends.size(), 2U);
    const uint32_t StreamIdx =
        getComponentVal<StreamFutureVal>(Ends[0]).HandleIdx;
    const uint32_t FutureIdx =
        getComponentVal<StreamFutureVal>(Ends[1]).HandleIdx;
    auto Read = VM.readStream(StreamIdx, Out, 1);
    ASSERT_TRUE(Read);
    EXPECT_EQ(Read->Moved, 1U);
    auto Stuck = VM.settle();
    ASSERT_FALSE(Stuck);
    EXPECT_EQ(Stuck.error(), ErrCode::Value::ComponentAsyncDeadlock);
    ASSERT_TRUE(VM.dropStream(StreamIdx));
    ASSERT_TRUE(VM.dropStream(FutureIdx));
    EmbedderWait Wait;
    Wait.Deadline = Clock::now() + std::chrono::seconds(5);
    auto Settled = VM.settle(Wait);
    ASSERT_TRUE(Settled);
    EXPECT_EQ(*Settled, EmbedderStatus::Done);
    EXPECT_TRUE(Called.load());
    EXPECT_EQ(Delivered.load(), 1U);
  }
}

TEST(ComponentEmbedderTest, WriteStreamPassedIn) {
  // Test an embedder writer.
  // 1. The guest reads what the embedder writes, and the drop ends it.
  // 2. The readable end that went to the guest is no embedder handle.
  // 3. A read on the writable end fails.
  // 4. A write whose second value is invalid fails and moves nothing.
  std::atomic<uint32_t> Delivered{0};
  std::atomic<bool> Called{false};
  Runtime::Instance::ComponentInstance Host("host");
  Host.addHostFunc("done", std::make_unique<Done>(Delivered, Called));
  VM::ComponentVM VM(componentConf());
  loadWithHost(VM, Host, EmbedderWasm);
  std::vector<ComponentValVariant> Out;
  auto Ends = VM.newStream(false, ComponentValType(ComponentTypeCode::U32));
  ASSERT_TRUE(Ends);
  const auto [W, R] = *Ends;

  // The guest reads what the embedder writes, and the drop ends it.
  {
    StreamFutureVal End;
    End.HandleIdx = R;
    End.IsStream = true;
    std::vector<ComponentValVariant> Params{makeComponentVal(End)};
    std::vector<ComponentValType> PTypes{ComponentValType(/*TypeIndex=*/9u)};
    auto Consume = VM.execute("consume", Params, PTypes);
    ASSERT_TRUE(Consume);
    ASSERT_EQ(Consume->size(), 1U);
    const uint32_t FutureIdx =
        getComponentVal<StreamFutureVal>((*Consume)[0].first).HandleIdx;
    // A write with an invalid second value fails and moves nothing.
    {
      auto Bad = VM.writeStream(W, {1U, std::string("x")});
      ASSERT_FALSE(Bad);
      EXPECT_EQ(Bad.error(), ErrCode::Value::FuncSigMismatch);
    }
    auto Written = VM.writeStream(W, {1U, 2U, 3U});
    ASSERT_TRUE(Written);
    EXPECT_EQ(Written->Status, EmbedderStatus::Done);
    EXPECT_EQ(Written->Result, CopyResult::Completed);
    EXPECT_EQ(Written->Moved, 3U);
    ASSERT_TRUE(VM.dropStream(W));
    auto Sum = VM.readStream(FutureIdx, Out, 1);
    ASSERT_TRUE(Sum);
    EXPECT_EQ(Sum->Result, CopyResult::Completed);
    ASSERT_EQ(Out.size(), 1U);
    EXPECT_EQ(std::get<uint32_t>(Out[0]), 6U);
  }

  // The readable end that went to the guest is no embedder handle.
  {
    auto Written = VM.writeStream(R, {4U});
    ASSERT_FALSE(Written);
    EXPECT_EQ(Written.error(), ErrCode::Value::ComponentUnknownHandle);
  }

  // A read on the writable end fails.
  {
    auto Read = VM.readStream(W, Out, 1);
    ASSERT_FALSE(Read);
    EXPECT_EQ(Read.error(), ErrCode::Value::ComponentUnknownHandle);
  }
}

TEST(ComponentEmbedderTest, TrapDuringRead) {
  // Test a trap while the embedder reads.
  // 1. A read returns the trap at once.
  // 2. Every later operation on the instance is refused.
  // 3. A new instantiate ends the old handles.
  using Clock = std::chrono::steady_clock;
  std::atomic<uint32_t> Delivered{0};
  std::atomic<bool> Called{false};
  Runtime::Instance::ComponentInstance Host("host");
  Host.addHostFunc("done", std::make_unique<Done>(Delivered, Called));
  VM::ComponentVM VM(componentConf());
  loadWithHost(VM, Host, EmbedderWasm);
  auto Run = VM.execute("run-and-trap");
  ASSERT_TRUE(Run);
  ASSERT_EQ(Run->size(), 1U);
  const auto &Ends = getComponentVal<TupleVal>((*Run)[0].first).Values;
  ASSERT_EQ(Ends.size(), 2U);
  const uint32_t StreamIdx =
      getComponentVal<StreamFutureVal>(Ends[0]).HandleIdx;
  const uint32_t FutureIdx =
      getComponentVal<StreamFutureVal>(Ends[1]).HandleIdx;
  std::vector<ComponentValVariant> Out;
  EmbedderWait Wait;
  Wait.Deadline = Clock::now() + std::chrono::seconds(5);

  // The first read gives event 0.
  {
    auto Read = VM.readStream(StreamIdx, Out, 1, Wait);
    ASSERT_TRUE(Read);
    EXPECT_EQ(Read->Moved, 1U);
    ASSERT_EQ(Out.size(), 1U);
    EXPECT_EQ(toEvent(Out[0]).Seq, 0U);
  }

  // The second read returns the trap at once.
  {
    const auto Start = Clock::now();
    auto Read = VM.readStream(StreamIdx, Out, 1, Wait);
    const auto Elapsed = Clock::now() - Start;
    ASSERT_FALSE(Read);
    EXPECT_EQ(Read.error(), ErrCode::Value::Unreachable);
    EXPECT_LT(Elapsed, std::chrono::seconds(1));
  }

  // Every later operation is refused.
  {
    auto Read = VM.readStream(FutureIdx, Out, 1);
    ASSERT_FALSE(Read);
    EXPECT_EQ(Read.error(), ErrCode::Value::ComponentCannotEnter);
  }
  {
    auto Drop = VM.dropStream(StreamIdx);
    ASSERT_FALSE(Drop);
    EXPECT_EQ(Drop.error(), ErrCode::Value::ComponentCannotEnter);
  }
  {
    Wait.Deadline = Clock::now() + std::chrono::seconds(5);
    auto Settled = VM.settle(Wait);
    ASSERT_FALSE(Settled);
    EXPECT_EQ(Settled.error(), ErrCode::Value::ComponentCannotEnter);
  }

  // A new instantiate ends the old handles.
  {
    ASSERT_TRUE(VM.instantiate());
    auto Read = VM.readStream(StreamIdx, Out, 1);
    ASSERT_FALSE(Read);
    EXPECT_EQ(Read.error(), ErrCode::Value::ComponentUnknownHandle);
  }
}

#if WASMEDGE_OS_LINUX || WASMEDGE_OS_MACOS
TEST(ComponentEmbedderTest, ReadDeadlineAndWake) {
  // Test the ends of an embedder wait.
  // 1. A read with nothing to come times out at its deadline.
  // 2. A read wakes early when another OS thread signals.
  // 3. A ready copy finishes even with a past deadline or a pending wake.
  // 4. A past deadline with nothing ready returns at once.
  using Clock = std::chrono::steady_clock;
  using namespace std::chrono_literals;
  std::atomic<uint32_t> Delivered{0};
  std::atomic<bool> Called{false};
  Runtime::Instance::ComponentInstance Host("host");
  Host.addHostFunc("done", std::make_unique<Done>(Delivered, Called));
  VM::ComponentVM VM(componentConf());
  loadWithHost(VM, Host, EmbedderWasm);

  auto Run = VM.execute("run");
  ASSERT_TRUE(Run);
  ASSERT_EQ(Run->size(), 1U);
  const auto &Ends = getComponentVal<TupleVal>((*Run)[0].first).Values;
  ASSERT_EQ(Ends.size(), 2U);
  const uint32_t StreamIdx =
      getComponentVal<StreamFutureVal>(Ends[0]).HandleIdx;
  const uint32_t FutureIdx =
      getComponentVal<StreamFutureVal>(Ends[1]).HandleIdx;
  auto Wake = WakeSource::create();
  ASSERT_TRUE(Wake);
  std::vector<ComponentValVariant> Out;

  // A read with nothing to come times out at its deadline.
  {
    const auto Start = Clock::now();
    EmbedderWait Wait;
    Wait.Deadline = Start + 50ms;
    auto Read = VM.readStream(FutureIdx, Out, 1, Wait);
    const auto Elapsed = Clock::now() - Start;
    ASSERT_TRUE(Read);
    EXPECT_EQ(Read->Status, EmbedderStatus::TimedOut);
    EXPECT_EQ(Read->Result, CopyResult::Cancelled);
    EXPECT_EQ(Read->Moved, 0U);
    EXPECT_GE(Elapsed, 50ms);
    EXPECT_LT(Elapsed, 1s);
  }

  // A read wakes early when another OS thread signals.
  {
    const auto Start = Clock::now();
    EmbedderWait Wait;
    Wait.WakeHandles = {Wake->getHandle()};
    std::thread Signaller([&Wake]() {
      std::this_thread::sleep_for(20ms);
      Wake->signal();
    });
    auto Read = VM.readStream(FutureIdx, Out, 1, Wait);
    const auto Elapsed = Clock::now() - Start;
    Signaller.join();
    ASSERT_TRUE(Read);
    EXPECT_EQ(Read->Status, EmbedderStatus::Woken);
    EXPECT_EQ(Read->Result, CopyResult::Cancelled);
    EXPECT_EQ(Read->Moved, 0U);
    EXPECT_GE(Elapsed, 20ms);
    EXPECT_TRUE(Wake->drain());
  }

  // A ready copy finishes even with a past deadline or a pending wake.
  {
    Wake->signal();
    EmbedderWait Wait;
    Wait.Deadline = Clock::now() - 1s;
    Wait.WakeHandles = {Wake->getHandle()};
    auto Read = VM.readStream(StreamIdx, Out, 1, Wait);
    ASSERT_TRUE(Read);
    EXPECT_EQ(Read->Status, EmbedderStatus::Done);
    EXPECT_EQ(Read->Moved, 1U);
    EXPECT_TRUE(Wake->drain());
  }

  // A past deadline with nothing ready returns at once.
  {
    const auto Start = Clock::now();
    EmbedderWait Wait;
    Wait.Deadline = Start - 1s;
    auto Read = VM.readStream(FutureIdx, Out, 1, Wait);
    const auto Elapsed = Clock::now() - Start;
    ASSERT_TRUE(Read);
    EXPECT_EQ(Read->Status, EmbedderStatus::TimedOut);
    EXPECT_LT(Elapsed, 100ms);
  }

  // The rest of the stream and the future are still readable.
  for (uint32_t Seq = 1; Seq < 3; ++Seq) {
    auto Read = VM.readStream(StreamIdx, Out, 1);
    ASSERT_TRUE(Read);
    EXPECT_EQ(Read->Status, EmbedderStatus::Done);
    EXPECT_EQ(Read->Moved, 1U);
    ASSERT_EQ(Out.size(), 1U);
    EXPECT_EQ(toEvent(Out[0]).Seq, Seq);
  }
  {
    auto Read = VM.readStream(FutureIdx, Out, 1);
    ASSERT_TRUE(Read);
    EXPECT_EQ(Read->Result, CopyResult::Completed);
    ASSERT_EQ(Out.size(), 1U);
    const auto &Outcome = getComponentVal<ResultVal>(Out[0]);
    EXPECT_TRUE(Outcome.IsOk);
    ASSERT_TRUE(Outcome.Payload.has_value());
    EXPECT_EQ(std::get<uint32_t>(*Outcome.Payload), 3U);
  }
}
#endif

TEST(ComponentEmbedderTest, PeerDropWakesHost) {
  // Test a host task that watches for the drop of the stream it writes.
  // 1. A task parked on the drop wakes with no OS handle and no deadline.
  // 2. The peer is not dropped while the reader is alive.
  // 3. A handle that is not in the host table counts as dropped.
  // (component
  //   (import "host" (instance $h
  //     (type $su (stream u32))
  //     (export "watch" (func async (result $su)))
  //     (export "seen" (func async (result u32)))))
  //   (type $st (stream u32))
  //   (canon lower (func $h "watch") (core func $watch))
  //   (canon lower (func $h "seen") (core func $seen))
  //   (canon stream.drop-readable $st (core func $drop))
  //   (canon task.return (result u32) (core func $return))
  //   (core module $M
  //     (import "" "watch" (func $watch (result i32)))
  //     (import "" "seen" (func $seen (result i32)))
  //     (import "" "drop" (func $drop (param i32)))
  //     (import "" "return" (func $return (param i32)))
  //     (func (export "go")
  //       (call $drop (call $watch))
  //       (call $return (call $seen))))
  //   (core instance $m (instantiate $M (with "" (instance
  //     (export "watch" (func $watch))
  //     (export "seen" (func $seen))
  //     (export "drop" (func $drop))
  //     (export "return" (func $return))))))
  //   (func (export "go") async (result u32)
  //     (canon lift (core func $m "go") async)))
  const std::array<WasmEdge::Byte, 393> PeerDropWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x24, 0x01, 0x42,
      0x05, 0x01, 0x66, 0x01, 0x79, 0x01, 0x43, 0x00, 0x00, 0x00, 0x04, 0x00,
      0x05, 0x77, 0x61, 0x74, 0x63, 0x68, 0x01, 0x01, 0x01, 0x43, 0x00, 0x00,
      0x79, 0x04, 0x00, 0x04, 0x73, 0x65, 0x65, 0x6e, 0x01, 0x02, 0x0a, 0x09,
      0x01, 0x00, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x05, 0x00, 0x07, 0x04, 0x01,
      0x66, 0x01, 0x79, 0x06, 0x0a, 0x01, 0x01, 0x00, 0x00, 0x05, 0x77, 0x61,
      0x74, 0x63, 0x68, 0x08, 0x05, 0x01, 0x01, 0x00, 0x00, 0x00, 0x06, 0x09,
      0x01, 0x01, 0x00, 0x00, 0x04, 0x73, 0x65, 0x65, 0x6e, 0x08, 0x0b, 0x03,
      0x01, 0x00, 0x01, 0x00, 0x13, 0x01, 0x09, 0x00, 0x79, 0x00, 0x01, 0x7f,
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0c, 0x03, 0x60,
      0x00, 0x01, 0x7f, 0x60, 0x01, 0x7f, 0x00, 0x60, 0x00, 0x00, 0x02, 0x24,
      0x04, 0x00, 0x05, 0x77, 0x61, 0x74, 0x63, 0x68, 0x00, 0x00, 0x00, 0x04,
      0x73, 0x65, 0x65, 0x6e, 0x00, 0x00, 0x00, 0x04, 0x64, 0x72, 0x6f, 0x70,
      0x00, 0x01, 0x00, 0x06, 0x72, 0x65, 0x74, 0x75, 0x72, 0x6e, 0x00, 0x01,
      0x03, 0x02, 0x01, 0x02, 0x07, 0x06, 0x01, 0x02, 0x67, 0x6f, 0x00, 0x04,
      0x0a, 0x0c, 0x01, 0x0a, 0x00, 0x10, 0x00, 0x10, 0x02, 0x10, 0x01, 0x10,
      0x03, 0x0b, 0x00, 0x27, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02, 0x01,
      0x4d, 0x01, 0x1c, 0x04, 0x00, 0x05, 0x77, 0x61, 0x74, 0x63, 0x68, 0x01,
      0x04, 0x73, 0x65, 0x65, 0x6e, 0x02, 0x04, 0x64, 0x72, 0x6f, 0x70, 0x03,
      0x06, 0x72, 0x65, 0x74, 0x75, 0x72, 0x6e, 0x02, 0x28, 0x02, 0x01, 0x04,
      0x05, 0x77, 0x61, 0x74, 0x63, 0x68, 0x00, 0x00, 0x04, 0x73, 0x65, 0x65,
      0x6e, 0x00, 0x01, 0x04, 0x64, 0x72, 0x6f, 0x70, 0x00, 0x02, 0x06, 0x72,
      0x65, 0x74, 0x75, 0x72, 0x6e, 0x00, 0x03, 0x00, 0x00, 0x01, 0x00, 0x12,
      0x00, 0x07, 0x05, 0x01, 0x43, 0x00, 0x00, 0x79, 0x06, 0x08, 0x01, 0x00,
      0x00, 0x01, 0x01, 0x02, 0x67, 0x6f, 0x08, 0x07, 0x01, 0x00, 0x00, 0x04,
      0x01, 0x06, 0x02, 0x0b, 0x08, 0x01, 0x00, 0x02, 0x67, 0x6f, 0x01, 0x02,
      0x00, 0x00, 0x4e, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e,
      0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x1e, 0x00, 0x00, 0x04, 0x00,
      0x05, 0x77, 0x61, 0x74, 0x63, 0x68, 0x01, 0x04, 0x73, 0x65, 0x65, 0x6e,
      0x02, 0x04, 0x64, 0x72, 0x6f, 0x70, 0x03, 0x06, 0x72, 0x65, 0x74, 0x75,
      0x72, 0x6e, 0x01, 0x06, 0x00, 0x11, 0x01, 0x00, 0x01, 0x4d, 0x01, 0x06,
      0x00, 0x12, 0x01, 0x01, 0x01, 0x6d, 0x01, 0x06, 0x03, 0x01, 0x01, 0x02,
      0x73, 0x74, 0x01, 0x05, 0x05, 0x01, 0x00, 0x01, 0x68};
  DropSignals Sig;
  Runtime::Instance::ComponentInstance Host("host");
  Host.addHostFunc("watch", std::make_unique<Watch>(Sig));
  Host.addHostFunc("seen", std::make_unique<Seen>(Sig));
  VM::ComponentVM VM(componentConf());
  loadWithHost(VM, Host, PeerDropWasm);

  // A task parked on the drop wakes with no OS handle and no deadline.
  auto Go = VM.execute("go");
  ASSERT_TRUE(Go);
  ASSERT_EQ(Go->size(), 1U);
  EXPECT_EQ(std::get<uint32_t>((*Go)[0].first), 1U);

  // The peer is not dropped while the reader is alive.
  EXPECT_FALSE(Sig.Before);

  // A handle that is not in the host table counts as dropped.
  EXPECT_TRUE(Sig.Unknown);
}

TEST(ComponentEmbedderTest, StopEndsHostWrite) {
  // Test a host write whose Stop holds before a reader comes.
  // 1. The write parks, asks Stop, and ends with Cancelled once it holds.
  // 2. Stop was asked before it held.
  // (component
  //   (import "host" (instance $h
  //     (type $su (stream u32))
  //     (export "feed" (func async (result $su)))
  //     (export "stop" (func async (result u32)))))
  //   (canon lower (func $h "feed") (core func $feed))
  //   (canon lower (func $h "stop") (core func $stop))
  //   (canon task.return (result u32) (core func $return))
  //   (core module $M
  //     (import "" "feed" (func $feed (result i32)))
  //     (import "" "stop" (func $stop (result i32)))
  //     (import "" "return" (func $return (param i32)))
  //     (func (export "go")
  //       (drop (call $feed))
  //       (call $return (call $stop))))
  //   (core instance $m (instantiate $M (with "" (instance
  //     (export "feed" (func $feed))
  //     (export "stop" (func $stop))
  //     (export "return" (func $return))))))
  //   (func (export "go") async (result u32)
  //     (canon lift (core func $m "go") async)))
  const std::array<WasmEdge::Byte, 343> StopWasm{
      0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x23, 0x01, 0x42,
      0x05, 0x01, 0x66, 0x01, 0x79, 0x01, 0x43, 0x00, 0x00, 0x00, 0x04, 0x00,
      0x04, 0x66, 0x65, 0x65, 0x64, 0x01, 0x01, 0x01, 0x43, 0x00, 0x00, 0x79,
      0x04, 0x00, 0x04, 0x73, 0x74, 0x6f, 0x70, 0x01, 0x02, 0x0a, 0x09, 0x01,
      0x00, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x05, 0x00, 0x06, 0x09, 0x01, 0x01,
      0x00, 0x00, 0x04, 0x66, 0x65, 0x65, 0x64, 0x08, 0x05, 0x01, 0x01, 0x00,
      0x00, 0x00, 0x06, 0x09, 0x01, 0x01, 0x00, 0x00, 0x04, 0x73, 0x74, 0x6f,
      0x70, 0x08, 0x09, 0x02, 0x01, 0x00, 0x01, 0x00, 0x09, 0x00, 0x79, 0x00,
      0x01, 0x6e, 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0c,
      0x03, 0x60, 0x00, 0x01, 0x7f, 0x60, 0x01, 0x7f, 0x00, 0x60, 0x00, 0x00,
      0x02, 0x1b, 0x03, 0x00, 0x04, 0x66, 0x65, 0x65, 0x64, 0x00, 0x00, 0x00,
      0x04, 0x73, 0x74, 0x6f, 0x70, 0x00, 0x00, 0x00, 0x06, 0x72, 0x65, 0x74,
      0x75, 0x72, 0x6e, 0x00, 0x01, 0x03, 0x02, 0x01, 0x02, 0x07, 0x06, 0x01,
      0x02, 0x67, 0x6f, 0x00, 0x03, 0x0a, 0x0b, 0x01, 0x09, 0x00, 0x10, 0x00,
      0x1a, 0x10, 0x01, 0x10, 0x02, 0x0b, 0x00, 0x20, 0x04, 0x6e, 0x61, 0x6d,
      0x65, 0x00, 0x02, 0x01, 0x4d, 0x01, 0x15, 0x03, 0x00, 0x04, 0x66, 0x65,
      0x65, 0x64, 0x01, 0x04, 0x73, 0x74, 0x6f, 0x70, 0x02, 0x06, 0x72, 0x65,
      0x74, 0x75, 0x72, 0x6e, 0x02, 0x20, 0x02, 0x01, 0x03, 0x04, 0x66, 0x65,
      0x65, 0x64, 0x00, 0x00, 0x04, 0x73, 0x74, 0x6f, 0x70, 0x00, 0x01, 0x06,
      0x72, 0x65, 0x74, 0x75, 0x72, 0x6e, 0x00, 0x02, 0x00, 0x00, 0x01, 0x00,
      0x12, 0x00, 0x07, 0x05, 0x01, 0x43, 0x00, 0x00, 0x79, 0x06, 0x08, 0x01,
      0x00, 0x00, 0x01, 0x01, 0x02, 0x67, 0x6f, 0x08, 0x07, 0x01, 0x00, 0x00,
      0x03, 0x01, 0x06, 0x01, 0x0b, 0x08, 0x01, 0x00, 0x02, 0x67, 0x6f, 0x01,
      0x02, 0x00, 0x00, 0x3f, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65,
      0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x17, 0x00, 0x00, 0x03,
      0x00, 0x04, 0x66, 0x65, 0x65, 0x64, 0x01, 0x04, 0x73, 0x74, 0x6f, 0x70,
      0x02, 0x06, 0x72, 0x65, 0x74, 0x75, 0x72, 0x6e, 0x01, 0x06, 0x00, 0x11,
      0x01, 0x00, 0x01, 0x4d, 0x01, 0x06, 0x00, 0x12, 0x01, 0x01, 0x01, 0x6d,
      0x01, 0x05, 0x05, 0x01, 0x00, 0x01, 0x68};
  StopSignals Sig;
  Runtime::Instance::ComponentInstance Host("host");
  Host.addHostFunc("feed", std::make_unique<Feed>(Sig));
  Host.addHostFunc("stop", std::make_unique<StopFeed>(Sig));
  VM::ComponentVM VM(componentConf());
  loadWithHost(VM, Host, StopWasm);

  // 1. The write of an unread stream ends with Cancelled.
  auto Go = VM.execute("go");
  ASSERT_TRUE(Go);
  ASSERT_EQ(Go->size(), 1U);
  EXPECT_EQ(
      std::get<uint32_t>((*Go)[0].first),
      static_cast<uint32_t>(
          Runtime::Instance::Component::StreamInstance::CopyResult::Cancelled));

  // 2. The parked write asked Stop.
  EXPECT_TRUE(Sig.Asked);
}

} // namespace
