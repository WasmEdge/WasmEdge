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
#include "runtime/component/wit.h"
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
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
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

// What the host saw of the streams and futures it copies.
struct CopySignals {
  std::vector<ComponentValVariant> Collected;
  std::vector<uint32_t> Taken;
  Expect<CopyResult> Offered = CopyResult::Completed;
  Expect<CopyResult> Repeated = CopyResult::Completed;
  Expect<CopyResult> Written = CopyResult::Completed;
  bool IsRepeatedDropped = false;
  bool IsUnmovedDropped = false;
};

// bytes: async func() -> stream<u8>: a detached task writes hello as bytes.
class WriteBytes : public Runtime::Component::HostFunction<WriteBytes> {
public:
  WriteBytes() : HostFunction(true) {}
  Expect<Runtime::Component::Stream<uint8_t>>
  body(Runtime::Component::CallingFrame &Frame) {
    const auto Ends = Frame.getExecutor().newHostStream(
        Frame, false, ComponentValType(ComponentTypeCode::U8));
    Frame.spawn([Writer = Ends.first](
                    Runtime::Component::CallingFrame &Spawned) -> Expect<void> {
      const std::array<uint8_t, 5> Data{'h', 'e', 'l', 'l', 'o'};
      auto Res = Spawned.getExecutor().writeStream(Spawned, Writer, Data);
      Spawned.getExecutor().dropStreamHandle(Spawned, Writer);
      EXPECTED_TRY(Res);
      return {};
    });
    return Runtime::Component::Stream<uint8_t>{Ends.second};
  }
};

// collect: async func(s: stream<u8>): a detached task reads the stream, three
// values at a time.
class CollectBytes : public Runtime::Component::HostFunction<CollectBytes> {
public:
  static constexpr const char *ParamNames[] = {"s"};
  explicit CollectBytes(CopySignals &S) : HostFunction(true), Sig(S) {}
  Expect<void> body(Runtime::Component::CallingFrame &Frame,
                    Runtime::Component::Stream<uint8_t> S) {
    Frame.spawn([this, Reader = S.HandleIdx](
                    Runtime::Component::CallingFrame &Spawned) -> Expect<void> {
      auto &Exec = Spawned.getExecutor();
      std::vector<ComponentValVariant> Vals;
      CopyResult Res = CopyResult::Completed;
      while (Res == CopyResult::Completed) {
        EXPECTED_TRY(Res, Exec.readStream(Spawned, Reader, Vals, 3));
        Sig.Collected.insert(Sig.Collected.end(), Vals.begin(), Vals.end());
      }
      Exec.dropStreamHandle(Spawned, Reader);
      return {};
    });
    return {};
  }

private:
  CopySignals &Sig;
};

// offer: async func() -> future<u32>: a detached task writes two values.
class OfferTwo : public Runtime::Component::HostFunction<OfferTwo> {
public:
  explicit OfferTwo(CopySignals &S) : HostFunction(true), Sig(S) {}
  Expect<Runtime::Component::Future<uint32_t>>
  body(Runtime::Component::CallingFrame &Frame) {
    const auto Ends = Frame.getExecutor().newHostStream(
        Frame, true, ComponentValType(ComponentTypeCode::U32));
    Frame.spawn([this, Writer = Ends.first](
                    Runtime::Component::CallingFrame &Spawned) -> Expect<void> {
      Sig.Offered = Spawned.getExecutor().writeStream(
          Spawned, Writer,
          std::vector<ComponentValVariant>{uint32_t(1), uint32_t(2)});
      Spawned.getExecutor().dropStreamHandle(Spawned, Writer);
      return {};
    });
    return Runtime::Component::Future<uint32_t>{Ends.second};
  }

private:
  CopySignals &Sig;
};

// take: async func(f: future<u32>): a detached task reads the value
// and keeps the end.
class TakeValue : public Runtime::Component::HostFunction<TakeValue> {
public:
  static constexpr const char *ParamNames[] = {"f"};
  explicit TakeValue(CopySignals &S) : HostFunction(true), Sig(S) {}
  Expect<void> body(Runtime::Component::CallingFrame &Frame,
                    Runtime::Component::Future<uint32_t> F) {
    Frame.spawn([this, Reader = F.HandleIdx](
                    Runtime::Component::CallingFrame &Spawned) -> Expect<void> {
      std::vector<ComponentValVariant> Vals;
      EXPECTED_TRY(Spawned.getExecutor().readStream(Spawned, Reader, Vals, 1U));
      for (const auto &Val : Vals) {
        Sig.Taken.push_back(std::get<uint32_t>(Val));
      }
      return {};
    });
    return {};
  }

private:
  CopySignals &Sig;
};

// pair: async func() -> stream<stream<u8>>: a detached task writes one stream
// twice in one write, then two streams.
class WritePair : public Runtime::Component::HostFunction<WritePair> {
public:
  explicit WritePair(CopySignals &S) : HostFunction(true), Sig(S) {}
  void declare(const Runtime::Component::TypeMinter &Mint) noexcept override {
    HostFunction::declare(Mint);
    ElemType =
        Runtime::Component::Wit<Runtime::Component::Stream<uint8_t>>::type(
            Mint);
  }
  Expect<Runtime::Component::Stream<Runtime::Component::Stream<uint8_t>>>
  body(Runtime::Component::CallingFrame &Frame) {
    const auto Ends = Frame.getExecutor().newHostStream(Frame, false, ElemType);
    Frame.spawn([this, Writer = Ends.first](
                    Runtime::Component::CallingFrame &Spawned) -> Expect<void> {
      auto &Exec = Spawned.getExecutor();
      const ComponentValType Byte(ComponentTypeCode::U8);
      const auto Twice = Exec.newHostStream(Spawned, false, Byte);
      const auto First = Exec.newHostStream(Spawned, false, Byte);
      const auto Second = Exec.newHostStream(Spawned, false, Byte);
      Sig.Repeated = Exec.writeStream(
          Spawned, Writer,
          std::vector<ComponentValVariant>{getEnd(Twice), getEnd(Twice)});
      Sig.IsRepeatedDropped = Exec.isStreamPeerDropped(Spawned, Twice.first);
      Sig.Written = Exec.writeStream(
          Spawned, Writer,
          std::vector<ComponentValVariant>{getEnd(First), getEnd(Second)});
      Sig.IsUnmovedDropped = Exec.isStreamPeerDropped(Spawned, Second.first);
      for (const uint32_t Idx :
           {Twice.first, First.first, Second.first, Writer}) {
        Exec.dropStreamHandle(Spawned, Idx);
      }
      return {};
    });
    return Runtime::Component::Stream<Runtime::Component::Stream<uint8_t>>{
        Ends.second};
  }

private:
  static ComponentValVariant getEnd(std::pair<uint32_t, uint32_t> Ends) {
    return makeComponentVal(StreamFutureVal{nullptr, Ends.second, true});
  }
  ComponentValType ElemType;
  CopySignals &Sig;
};

// nested: async func(s: stream<stream<u8>>): a detached task reads one stream
// and drops both.
class ReadNested : public Runtime::Component::HostFunction<ReadNested> {
public:
  static constexpr const char *ParamNames[] = {"s"};
  ReadNested() : HostFunction(true) {}
  Expect<void>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Stream<Runtime::Component::Stream<uint8_t>> S) {
    Frame.spawn([Reader = S.HandleIdx](
                    Runtime::Component::CallingFrame &Spawned) -> Expect<void> {
      auto &Exec = Spawned.getExecutor();
      std::vector<ComponentValVariant> Vals;
      auto Res = Exec.readStream(Spawned, Reader, Vals, uint32_t(1));
      for (const auto &Val : Vals) {
        Exec.dropStreamHandle(Spawned,
                              getComponentVal<StreamFutureVal>(Val).HandleIdx);
      }
      Exec.dropStreamHandle(Spawned, Reader);
      EXPECTED_TRY(Res);
      return {};
    });
    return {};
  }
};

// Register the host functions of the copy component.
void addCopyFuncs(Runtime::Instance::ComponentInstance &Host,
                  CopySignals &Sig) {
  Host.addHostFunc("bytes", std::make_unique<WriteBytes>());
  Host.addHostFunc("collect", std::make_unique<CollectBytes>(Sig));
  Host.addHostFunc("offer", std::make_unique<OfferTwo>(Sig));
  Host.addHostFunc("take", std::make_unique<TakeValue>(Sig));
  Host.addHostFunc("pair", std::make_unique<WritePair>(Sig));
  Host.addHostFunc("nested", std::make_unique<ReadNested>());
}

// The value that names the end HandleIdx.
ComponentValVariant makeEnd(uint32_t HandleIdx, bool IsStream) {
  return makeComponentVal(StreamFutureVal{nullptr, HandleIdx, IsStream});
}

// The handle of the end that the export Name returns.
uint32_t getReturnedEnd(VM::ComponentVM &VM, std::string_view Name) {
  auto Res = VM.execute(Name);
  EXPECT_TRUE(Res);
  if (!Res || Res->size() != 1) {
    return UINT32_MAX;
  }
  return getComponentVal<StreamFutureVal>((*Res)[0].first).HandleIdx;
}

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

// The guest of the copies: it passes the calls on to the host, and has `hello`,
// which writes a stream of bytes, and `bad`, which writes a string past the end
// of its memory.
// (component
//   (type $sb (stream u8))
//   (import "host" (instance $h
//     (type $s (stream u8))
//     (type $ss (stream $s))
//     (type $f (future u32))
//     (export "bytes" (func async (result $s)))
//     (export "collect" (func async (param "s" $s)))
//     (export "offer" (func async (result $f)))
//     (export "take" (func async (param "f" $f)))
//     (export "pair" (func async (result $ss)))
//     (export "nested" (func async (param "s" $ss)))))
//   (type $sn (stream $sb))
//   (type $st (stream string))
//   (type $fu (future u32))
//   (core module $Mem
//     (memory (export "mem") 1)
//     ;; A string past the end of the memory, at 16.
//     (data (i32.const 16) "\f0\ff\ff\ff\10\00\00\00")
//     (data (i32.const 32) "hello"))
//   (core instance $mem (instantiate $Mem))
//   (alias core export $mem "mem" (core memory $memory))
//   (canon stream.new $sb (core func $bnew))
//   (canon stream.write $sb (memory $memory) (core func $bwrite))
//   (canon stream.drop-writable $sb (core func $bdrop))
//   (canon task.return (result $sb) (core func $breturn))
//   (canon stream.new $st (core func $snew))
//   (canon stream.write $st (memory $memory) (core func $swrite))
//   (canon task.return (result $st) (core func $sreturn))
//   (canon lower (func $h "bytes") (core func $bytes))
//   (canon lower (func $h "collect") (core func $collect))
//   (canon lower (func $h "offer") (core func $offer))
//   (canon lower (func $h "take") (core func $take))
//   (canon lower (func $h "pair") (core func $pair))
//   (canon lower (func $h "nested") (core func $nested))
//   (canon task.return (result $fu) (core func $freturn))
//   (canon task.return (result $sn) (core func $nreturn))
//   (canon task.return (core func $return))
//   (core module $M
//     (import "" "bnew" (func $bnew (result i64)))
//     (import "" "bwrite" (func $bwrite (param i32 i32 i32) (result i32)))
//     (import "" "bdrop" (func $bdrop (param i32)))
//     (import "" "breturn" (func $breturn (param i32)))
//     (import "" "snew" (func $snew (result i64)))
//     (import "" "swrite" (func $swrite (param i32 i32 i32) (result i32)))
//     (import "" "sreturn" (func $sreturn (param i32)))
//     (import "" "bytes" (func $bytes (result i32)))
//     (import "" "collect" (func $collect (param i32)))
//     (import "" "offer" (func $offer (result i32)))
//     (import "" "take" (func $take (param i32)))
//     (import "" "pair" (func $pair (result i32)))
//     (import "" "nested" (func $nested (param i32)))
//     (import "" "freturn" (func $freturn (param i32)))
//     (import "" "nreturn" (func $nreturn (param i32)))
//     (import "" "return" (func $return))
//     ;; Pass the calls on to the host.
//     (func (export "bytes") (call $breturn (call $bytes)))
//     (func (export "collect") (param i32)
//       (call $collect (local.get 0))
//       (call $return))
//     (func (export "offer") (call $freturn (call $offer)))
//     (func (export "take") (param i32)
//       (call $take (local.get 0))
//       (call $return))
//     (func (export "pair") (call $nreturn (call $pair)))
//     (func (export "nested") (param i32)
//       (call $nested (local.get 0))
//       (call $return))
//     ;; Return a stream, write hello to it, and drop it.
//     (func (export "hello") (local $ends i64) (local $w i32)
//       (local $at i32) (local $r i32)
//       (local.set $ends (call $bnew))
//       (local.set $w (i32.wrap_i64 (i64.shr_u (local.get $ends)
//         (i64.const 32))))
//       (call $breturn (i32.wrap_i64 (local.get $ends)))
//       (loop $next
//         (local.set $r (call $bwrite (local.get $w)
//           (i32.add (i32.const 32) (local.get $at))
//           (i32.sub (i32.const 5) (local.get $at))))
//         (local.set $at (i32.add (local.get $at)
//           (i32.shr_u (local.get $r) (i32.const 4))))
//         (br_if $next (i32.and (i32.lt_u (local.get $at) (i32.const 5))
//           (i32.eqz (i32.and (local.get $r) (i32.const 0xf))))))
//       (call $bdrop (local.get $w)))
//     ;; Return a stream and write the bad string to it.
//     (func (export "bad") (local $ends i64)
//       (local.set $ends (call $snew))
//       (call $sreturn (i32.wrap_i64 (local.get $ends)))
//       (drop (call $swrite (i32.wrap_i64 (i64.shr_u (local.get $ends)
//         (i64.const 32))) (i32.const 16) (i32.const 1)))))
//   (core instance $m (instantiate $M (with "" (instance
//     (export "bnew" (func $bnew))
//     (export "bwrite" (func $bwrite))
//     (export "bdrop" (func $bdrop))
//     (export "breturn" (func $breturn))
//     (export "snew" (func $snew))
//     (export "swrite" (func $swrite))
//     (export "bytes" (func $bytes))
//     (export "collect" (func $collect))
//     (export "offer" (func $offer))
//     (export "take" (func $take))
//     (export "pair" (func $pair))
//     (export "nested" (func $nested))
//     (export "freturn" (func $freturn))
//     (export "nreturn" (func $nreturn))
//     (export "return" (func $return))
//     (export "sreturn" (func $sreturn))))))
//   (func (export "hello") async (result $sb)
//     (canon lift (core func $m "hello") async))
//   (func (export "bad") async (result $st)
//     (canon lift (core func $m "bad") async))
//   (func (export "bytes") async (result $sb)
//     (canon lift (core func $m "bytes") async))
//   (func (export "collect") async (param "s" $sb)
//     (canon lift (core func $m "collect") async))
//   (func (export "offer") async (result $fu)
//     (canon lift (core func $m "offer") async))
//   (func (export "take") async (param "f" $fu)
//     (canon lift (core func $m "take") async))
//   (func (export "pair") async (result $sn)
//     (canon lift (core func $m "pair") async))
//   (func (export "nested") async (param "s" $sn)
//     (canon lift (core func $m "nested") async)))
const std::array<WasmEdge::Byte, 1666> CopyWasm{
    0x00, 0x61, 0x73, 0x6d, 0x0d, 0x00, 0x01, 0x00, 0x07, 0x76, 0x02, 0x66,
    0x01, 0x7d, 0x42, 0x0f, 0x01, 0x66, 0x01, 0x7d, 0x01, 0x66, 0x01, 0x00,
    0x01, 0x65, 0x01, 0x79, 0x01, 0x43, 0x00, 0x00, 0x00, 0x04, 0x00, 0x05,
    0x62, 0x79, 0x74, 0x65, 0x73, 0x01, 0x03, 0x01, 0x43, 0x01, 0x01, 0x73,
    0x00, 0x01, 0x00, 0x04, 0x00, 0x07, 0x63, 0x6f, 0x6c, 0x6c, 0x65, 0x63,
    0x74, 0x01, 0x04, 0x01, 0x43, 0x00, 0x00, 0x02, 0x04, 0x00, 0x05, 0x6f,
    0x66, 0x66, 0x65, 0x72, 0x01, 0x05, 0x01, 0x43, 0x01, 0x01, 0x66, 0x02,
    0x01, 0x00, 0x04, 0x00, 0x04, 0x74, 0x61, 0x6b, 0x65, 0x01, 0x06, 0x01,
    0x43, 0x00, 0x00, 0x01, 0x04, 0x00, 0x04, 0x70, 0x61, 0x69, 0x72, 0x01,
    0x07, 0x01, 0x43, 0x01, 0x01, 0x73, 0x01, 0x01, 0x00, 0x04, 0x00, 0x06,
    0x6e, 0x65, 0x73, 0x74, 0x65, 0x64, 0x01, 0x08, 0x0a, 0x09, 0x01, 0x00,
    0x04, 0x68, 0x6f, 0x73, 0x74, 0x05, 0x01, 0x07, 0x0a, 0x03, 0x66, 0x01,
    0x00, 0x66, 0x01, 0x73, 0x65, 0x01, 0x79, 0x01, 0x3d, 0x00, 0x61, 0x73,
    0x6d, 0x01, 0x00, 0x00, 0x00, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0x07,
    0x01, 0x03, 0x6d, 0x65, 0x6d, 0x02, 0x00, 0x0b, 0x18, 0x02, 0x00, 0x41,
    0x10, 0x0b, 0x08, 0xf0, 0xff, 0xff, 0xff, 0x10, 0x00, 0x00, 0x00, 0x00,
    0x41, 0x20, 0x0b, 0x05, 0x68, 0x65, 0x6c, 0x6c, 0x6f, 0x00, 0x0b, 0x04,
    0x6e, 0x61, 0x6d, 0x65, 0x00, 0x04, 0x03, 0x4d, 0x65, 0x6d, 0x02, 0x04,
    0x01, 0x00, 0x00, 0x00, 0x06, 0x09, 0x01, 0x00, 0x02, 0x01, 0x00, 0x03,
    0x6d, 0x65, 0x6d, 0x08, 0x19, 0x07, 0x0e, 0x00, 0x10, 0x00, 0x01, 0x03,
    0x00, 0x14, 0x00, 0x09, 0x00, 0x00, 0x00, 0x0e, 0x03, 0x10, 0x03, 0x01,
    0x03, 0x00, 0x09, 0x00, 0x03, 0x00, 0x06, 0x0a, 0x01, 0x01, 0x00, 0x00,
    0x05, 0x62, 0x79, 0x74, 0x65, 0x73, 0x08, 0x05, 0x01, 0x01, 0x00, 0x00,
    0x00, 0x06, 0x0c, 0x01, 0x01, 0x00, 0x00, 0x07, 0x63, 0x6f, 0x6c, 0x6c,
    0x65, 0x63, 0x74, 0x08, 0x05, 0x01, 0x01, 0x00, 0x01, 0x00, 0x06, 0x0a,
    0x01, 0x01, 0x00, 0x00, 0x05, 0x6f, 0x66, 0x66, 0x65, 0x72, 0x08, 0x05,
    0x01, 0x01, 0x00, 0x02, 0x00, 0x06, 0x09, 0x01, 0x01, 0x00, 0x00, 0x04,
    0x74, 0x61, 0x6b, 0x65, 0x08, 0x05, 0x01, 0x01, 0x00, 0x03, 0x00, 0x06,
    0x09, 0x01, 0x01, 0x00, 0x00, 0x04, 0x70, 0x61, 0x69, 0x72, 0x08, 0x05,
    0x01, 0x01, 0x00, 0x04, 0x00, 0x06, 0x0b, 0x01, 0x01, 0x00, 0x00, 0x06,
    0x6e, 0x65, 0x73, 0x74, 0x65, 0x64, 0x08, 0x11, 0x04, 0x01, 0x00, 0x05,
    0x00, 0x09, 0x00, 0x04, 0x00, 0x09, 0x00, 0x02, 0x00, 0x09, 0x01, 0x00,
    0x00, 0x01, 0xd3, 0x04, 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
    0x01, 0x17, 0x05, 0x60, 0x00, 0x01, 0x7e, 0x60, 0x03, 0x7f, 0x7f, 0x7f,
    0x01, 0x7f, 0x60, 0x01, 0x7f, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x60, 0x00,
    0x00, 0x02, 0x9b, 0x01, 0x10, 0x00, 0x04, 0x62, 0x6e, 0x65, 0x77, 0x00,
    0x00, 0x00, 0x06, 0x62, 0x77, 0x72, 0x69, 0x74, 0x65, 0x00, 0x01, 0x00,
    0x05, 0x62, 0x64, 0x72, 0x6f, 0x70, 0x00, 0x02, 0x00, 0x07, 0x62, 0x72,
    0x65, 0x74, 0x75, 0x72, 0x6e, 0x00, 0x02, 0x00, 0x04, 0x73, 0x6e, 0x65,
    0x77, 0x00, 0x00, 0x00, 0x06, 0x73, 0x77, 0x72, 0x69, 0x74, 0x65, 0x00,
    0x01, 0x00, 0x07, 0x73, 0x72, 0x65, 0x74, 0x75, 0x72, 0x6e, 0x00, 0x02,
    0x00, 0x05, 0x62, 0x79, 0x74, 0x65, 0x73, 0x00, 0x03, 0x00, 0x07, 0x63,
    0x6f, 0x6c, 0x6c, 0x65, 0x63, 0x74, 0x00, 0x02, 0x00, 0x05, 0x6f, 0x66,
    0x66, 0x65, 0x72, 0x00, 0x03, 0x00, 0x04, 0x74, 0x61, 0x6b, 0x65, 0x00,
    0x02, 0x00, 0x04, 0x70, 0x61, 0x69, 0x72, 0x00, 0x03, 0x00, 0x06, 0x6e,
    0x65, 0x73, 0x74, 0x65, 0x64, 0x00, 0x02, 0x00, 0x07, 0x66, 0x72, 0x65,
    0x74, 0x75, 0x72, 0x6e, 0x00, 0x02, 0x00, 0x07, 0x6e, 0x72, 0x65, 0x74,
    0x75, 0x72, 0x6e, 0x00, 0x02, 0x00, 0x06, 0x72, 0x65, 0x74, 0x75, 0x72,
    0x6e, 0x00, 0x04, 0x03, 0x09, 0x08, 0x04, 0x02, 0x04, 0x02, 0x04, 0x02,
    0x04, 0x04, 0x07, 0x40, 0x08, 0x05, 0x62, 0x79, 0x74, 0x65, 0x73, 0x00,
    0x10, 0x07, 0x63, 0x6f, 0x6c, 0x6c, 0x65, 0x63, 0x74, 0x00, 0x11, 0x05,
    0x6f, 0x66, 0x66, 0x65, 0x72, 0x00, 0x12, 0x04, 0x74, 0x61, 0x6b, 0x65,
    0x00, 0x13, 0x04, 0x70, 0x61, 0x69, 0x72, 0x00, 0x14, 0x06, 0x6e, 0x65,
    0x73, 0x74, 0x65, 0x64, 0x00, 0x15, 0x05, 0x68, 0x65, 0x6c, 0x6c, 0x6f,
    0x00, 0x16, 0x03, 0x62, 0x61, 0x64, 0x00, 0x17, 0x0a, 0x93, 0x01, 0x08,
    0x06, 0x00, 0x10, 0x07, 0x10, 0x03, 0x0b, 0x08, 0x00, 0x20, 0x00, 0x10,
    0x08, 0x10, 0x0f, 0x0b, 0x06, 0x00, 0x10, 0x09, 0x10, 0x0d, 0x0b, 0x08,
    0x00, 0x20, 0x00, 0x10, 0x0a, 0x10, 0x0f, 0x0b, 0x06, 0x00, 0x10, 0x0b,
    0x10, 0x0e, 0x0b, 0x08, 0x00, 0x20, 0x00, 0x10, 0x0c, 0x10, 0x0f, 0x0b,
    0x46, 0x02, 0x01, 0x7e, 0x03, 0x7f, 0x10, 0x00, 0x21, 0x00, 0x20, 0x00,
    0x42, 0x20, 0x88, 0xa7, 0x21, 0x01, 0x20, 0x00, 0xa7, 0x10, 0x03, 0x03,
    0x40, 0x20, 0x01, 0x41, 0x20, 0x20, 0x02, 0x6a, 0x41, 0x05, 0x20, 0x02,
    0x6b, 0x10, 0x01, 0x21, 0x03, 0x20, 0x02, 0x20, 0x03, 0x41, 0x04, 0x76,
    0x6a, 0x21, 0x02, 0x20, 0x02, 0x41, 0x05, 0x49, 0x20, 0x03, 0x41, 0x0f,
    0x71, 0x45, 0x71, 0x0d, 0x00, 0x0b, 0x20, 0x01, 0x10, 0x02, 0x0b, 0x1a,
    0x01, 0x01, 0x7e, 0x10, 0x04, 0x21, 0x00, 0x20, 0x00, 0xa7, 0x10, 0x06,
    0x20, 0x00, 0x42, 0x20, 0x88, 0xa7, 0x41, 0x10, 0x41, 0x01, 0x10, 0x05,
    0x1a, 0x0b, 0x00, 0xae, 0x01, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x00, 0x02,
    0x01, 0x4d, 0x01, 0x7b, 0x10, 0x00, 0x04, 0x62, 0x6e, 0x65, 0x77, 0x01,
    0x06, 0x62, 0x77, 0x72, 0x69, 0x74, 0x65, 0x02, 0x05, 0x62, 0x64, 0x72,
    0x6f, 0x70, 0x03, 0x07, 0x62, 0x72, 0x65, 0x74, 0x75, 0x72, 0x6e, 0x04,
    0x04, 0x73, 0x6e, 0x65, 0x77, 0x05, 0x06, 0x73, 0x77, 0x72, 0x69, 0x74,
    0x65, 0x06, 0x07, 0x73, 0x72, 0x65, 0x74, 0x75, 0x72, 0x6e, 0x07, 0x05,
    0x62, 0x79, 0x74, 0x65, 0x73, 0x08, 0x07, 0x63, 0x6f, 0x6c, 0x6c, 0x65,
    0x63, 0x74, 0x09, 0x05, 0x6f, 0x66, 0x66, 0x65, 0x72, 0x0a, 0x04, 0x74,
    0x61, 0x6b, 0x65, 0x0b, 0x04, 0x70, 0x61, 0x69, 0x72, 0x0c, 0x06, 0x6e,
    0x65, 0x73, 0x74, 0x65, 0x64, 0x0d, 0x07, 0x66, 0x72, 0x65, 0x74, 0x75,
    0x72, 0x6e, 0x0e, 0x07, 0x6e, 0x72, 0x65, 0x74, 0x75, 0x72, 0x6e, 0x0f,
    0x06, 0x72, 0x65, 0x74, 0x75, 0x72, 0x6e, 0x02, 0x1b, 0x02, 0x16, 0x04,
    0x00, 0x04, 0x65, 0x6e, 0x64, 0x73, 0x01, 0x01, 0x77, 0x02, 0x02, 0x61,
    0x74, 0x03, 0x01, 0x72, 0x17, 0x01, 0x00, 0x04, 0x65, 0x6e, 0x64, 0x73,
    0x03, 0x09, 0x01, 0x16, 0x01, 0x00, 0x04, 0x6e, 0x65, 0x78, 0x74, 0x02,
    0x93, 0x01, 0x02, 0x01, 0x10, 0x04, 0x62, 0x6e, 0x65, 0x77, 0x00, 0x00,
    0x06, 0x62, 0x77, 0x72, 0x69, 0x74, 0x65, 0x00, 0x01, 0x05, 0x62, 0x64,
    0x72, 0x6f, 0x70, 0x00, 0x02, 0x07, 0x62, 0x72, 0x65, 0x74, 0x75, 0x72,
    0x6e, 0x00, 0x03, 0x04, 0x73, 0x6e, 0x65, 0x77, 0x00, 0x04, 0x06, 0x73,
    0x77, 0x72, 0x69, 0x74, 0x65, 0x00, 0x05, 0x05, 0x62, 0x79, 0x74, 0x65,
    0x73, 0x00, 0x07, 0x07, 0x63, 0x6f, 0x6c, 0x6c, 0x65, 0x63, 0x74, 0x00,
    0x08, 0x05, 0x6f, 0x66, 0x66, 0x65, 0x72, 0x00, 0x09, 0x04, 0x74, 0x61,
    0x6b, 0x65, 0x00, 0x0a, 0x04, 0x70, 0x61, 0x69, 0x72, 0x00, 0x0b, 0x06,
    0x6e, 0x65, 0x73, 0x74, 0x65, 0x64, 0x00, 0x0c, 0x07, 0x66, 0x72, 0x65,
    0x74, 0x75, 0x72, 0x6e, 0x00, 0x0d, 0x07, 0x6e, 0x72, 0x65, 0x74, 0x75,
    0x72, 0x6e, 0x00, 0x0e, 0x06, 0x72, 0x65, 0x74, 0x75, 0x72, 0x6e, 0x00,
    0x0f, 0x07, 0x73, 0x72, 0x65, 0x74, 0x75, 0x72, 0x6e, 0x00, 0x06, 0x00,
    0x01, 0x01, 0x00, 0x12, 0x01, 0x07, 0x05, 0x01, 0x43, 0x00, 0x00, 0x00,
    0x06, 0x0b, 0x01, 0x00, 0x00, 0x01, 0x02, 0x05, 0x68, 0x65, 0x6c, 0x6c,
    0x6f, 0x08, 0x07, 0x01, 0x00, 0x00, 0x10, 0x01, 0x06, 0x05, 0x07, 0x05,
    0x01, 0x43, 0x00, 0x00, 0x03, 0x06, 0x09, 0x01, 0x00, 0x00, 0x01, 0x02,
    0x03, 0x62, 0x61, 0x64, 0x08, 0x07, 0x01, 0x00, 0x00, 0x11, 0x01, 0x06,
    0x06, 0x07, 0x05, 0x01, 0x43, 0x00, 0x00, 0x00, 0x06, 0x0b, 0x01, 0x00,
    0x00, 0x01, 0x02, 0x05, 0x62, 0x79, 0x74, 0x65, 0x73, 0x08, 0x07, 0x01,
    0x00, 0x00, 0x12, 0x01, 0x06, 0x07, 0x07, 0x08, 0x01, 0x43, 0x01, 0x01,
    0x73, 0x00, 0x01, 0x00, 0x06, 0x0d, 0x01, 0x00, 0x00, 0x01, 0x02, 0x07,
    0x63, 0x6f, 0x6c, 0x6c, 0x65, 0x63, 0x74, 0x08, 0x07, 0x01, 0x00, 0x00,
    0x13, 0x01, 0x06, 0x08, 0x07, 0x05, 0x01, 0x43, 0x00, 0x00, 0x04, 0x06,
    0x0b, 0x01, 0x00, 0x00, 0x01, 0x02, 0x05, 0x6f, 0x66, 0x66, 0x65, 0x72,
    0x08, 0x07, 0x01, 0x00, 0x00, 0x14, 0x01, 0x06, 0x09, 0x07, 0x08, 0x01,
    0x43, 0x01, 0x01, 0x66, 0x04, 0x01, 0x00, 0x06, 0x0a, 0x01, 0x00, 0x00,
    0x01, 0x02, 0x04, 0x74, 0x61, 0x6b, 0x65, 0x08, 0x07, 0x01, 0x00, 0x00,
    0x15, 0x01, 0x06, 0x0a, 0x07, 0x05, 0x01, 0x43, 0x00, 0x00, 0x02, 0x06,
    0x0a, 0x01, 0x00, 0x00, 0x01, 0x02, 0x04, 0x70, 0x61, 0x69, 0x72, 0x08,
    0x07, 0x01, 0x00, 0x00, 0x16, 0x01, 0x06, 0x0b, 0x07, 0x08, 0x01, 0x43,
    0x01, 0x01, 0x73, 0x02, 0x01, 0x00, 0x06, 0x0c, 0x01, 0x00, 0x00, 0x01,
    0x02, 0x06, 0x6e, 0x65, 0x73, 0x74, 0x65, 0x64, 0x08, 0x07, 0x01, 0x00,
    0x00, 0x17, 0x01, 0x06, 0x0c, 0x0b, 0x50, 0x08, 0x00, 0x05, 0x68, 0x65,
    0x6c, 0x6c, 0x6f, 0x01, 0x06, 0x00, 0x00, 0x03, 0x62, 0x61, 0x64, 0x01,
    0x07, 0x00, 0x00, 0x05, 0x62, 0x79, 0x74, 0x65, 0x73, 0x01, 0x08, 0x00,
    0x00, 0x07, 0x63, 0x6f, 0x6c, 0x6c, 0x65, 0x63, 0x74, 0x01, 0x09, 0x00,
    0x00, 0x05, 0x6f, 0x66, 0x66, 0x65, 0x72, 0x01, 0x0a, 0x00, 0x00, 0x04,
    0x74, 0x61, 0x6b, 0x65, 0x01, 0x0b, 0x00, 0x00, 0x04, 0x70, 0x61, 0x69,
    0x72, 0x01, 0x0c, 0x00, 0x00, 0x06, 0x6e, 0x65, 0x73, 0x74, 0x65, 0x64,
    0x01, 0x0d, 0x00, 0x00, 0xd0, 0x01, 0x0e, 0x63, 0x6f, 0x6d, 0x70, 0x6f,
    0x6e, 0x65, 0x6e, 0x74, 0x2d, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x7d, 0x00,
    0x00, 0x10, 0x00, 0x04, 0x62, 0x6e, 0x65, 0x77, 0x01, 0x06, 0x62, 0x77,
    0x72, 0x69, 0x74, 0x65, 0x02, 0x05, 0x62, 0x64, 0x72, 0x6f, 0x70, 0x03,
    0x07, 0x62, 0x72, 0x65, 0x74, 0x75, 0x72, 0x6e, 0x04, 0x04, 0x73, 0x6e,
    0x65, 0x77, 0x05, 0x06, 0x73, 0x77, 0x72, 0x69, 0x74, 0x65, 0x06, 0x07,
    0x73, 0x72, 0x65, 0x74, 0x75, 0x72, 0x6e, 0x07, 0x05, 0x62, 0x79, 0x74,
    0x65, 0x73, 0x08, 0x07, 0x63, 0x6f, 0x6c, 0x6c, 0x65, 0x63, 0x74, 0x09,
    0x05, 0x6f, 0x66, 0x66, 0x65, 0x72, 0x0a, 0x04, 0x74, 0x61, 0x6b, 0x65,
    0x0b, 0x04, 0x70, 0x61, 0x69, 0x72, 0x0c, 0x06, 0x6e, 0x65, 0x73, 0x74,
    0x65, 0x64, 0x0d, 0x07, 0x66, 0x72, 0x65, 0x74, 0x75, 0x72, 0x6e, 0x0e,
    0x07, 0x6e, 0x72, 0x65, 0x74, 0x75, 0x72, 0x6e, 0x0f, 0x06, 0x72, 0x65,
    0x74, 0x75, 0x72, 0x6e, 0x01, 0x0b, 0x00, 0x02, 0x01, 0x00, 0x06, 0x6d,
    0x65, 0x6d, 0x6f, 0x72, 0x79, 0x01, 0x0b, 0x00, 0x11, 0x02, 0x00, 0x03,
    0x4d, 0x65, 0x6d, 0x01, 0x01, 0x4d, 0x01, 0x0b, 0x00, 0x12, 0x02, 0x00,
    0x03, 0x6d, 0x65, 0x6d, 0x02, 0x01, 0x6d, 0x01, 0x12, 0x03, 0x04, 0x00,
    0x02, 0x73, 0x62, 0x02, 0x02, 0x73, 0x6e, 0x03, 0x02, 0x73, 0x74, 0x04,
    0x02, 0x66, 0x75, 0x01, 0x05, 0x05, 0x01, 0x00, 0x01, 0x68};

TEST(ComponentEmbedderTest, ReadBytesAsValues) {
  // Test a stream of bytes that the reader takes as values.
  // 1. The embedder reads what a guest writes.
  // 2. The embedder reads what a host writes as bytes.
  // 3. A host reads what a guest, a host and the embedder write.
  CopySignals Sig;
  Runtime::Instance::ComponentInstance Host("host");
  addCopyFuncs(Host, Sig);
  VM::ComponentVM VM(componentConf());
  loadWithHost(VM, Host, CopyWasm);

  // 1. and 2. A partial read, then the rest.
  for (const auto *Name : {"hello", "bytes"}) {
    SCOPED_TRACE(Name);
    const uint32_t Idx = getReturnedEnd(VM, Name);
    std::vector<ComponentValVariant> Out;
    auto Read = VM.readStream(Idx, Out, 2);
    ASSERT_TRUE(Read);
    EXPECT_EQ(Read->Moved, 2U);
    EXPECT_EQ(Out,
              (std::vector<ComponentValVariant>{uint8_t('h'), uint8_t('e')}));
    Read = VM.readStream(Idx, Out, 8);
    ASSERT_TRUE(Read);
    EXPECT_EQ(Read->Moved, 3U);
    EXPECT_EQ(Out, (std::vector<ComponentValVariant>{uint8_t('l'), uint8_t('l'),
                                                     uint8_t('o')}));
    EXPECT_TRUE(VM.dropStream(Idx));
  }

  // 3. A host reads, three values at a time.
  const std::vector<ComponentValVariant> Hello{
      uint8_t('h'), uint8_t('e'), uint8_t('l'), uint8_t('l'), uint8_t('o')};
  for (const auto *Name : {"hello", "bytes", "embedder"}) {
    SCOPED_TRACE(Name);
    Sig.Collected.clear();
    if (std::string_view(Name) == "embedder") {
      auto Ends = VM.newStream(false, ComponentValType(ComponentTypeCode::U8));
      ASSERT_TRUE(Ends);
      std::vector<ComponentValVariant> Params{makeEnd(Ends->second, true)};
      ASSERT_TRUE(VM.execute("collect", Params));
      auto Written = VM.writeStream(Ends->first, Hello);
      ASSERT_TRUE(Written);
      EXPECT_EQ(Written->Moved, 5U);
      EXPECT_TRUE(VM.dropStream(Ends->first));
    } else {
      std::vector<ComponentValVariant> Params{
          makeEnd(getReturnedEnd(VM, Name), true)};
      ASSERT_TRUE(VM.execute("collect", Params));
    }
    ASSERT_TRUE(VM.settle());
    EXPECT_EQ(Sig.Collected, Hello);
  }
}

TEST(ComponentEmbedderTest, FutureTakesOneValue) {
  // Test the count of values in a write to a future.
  // 1. An embedder write of two values or none fails, and one value still
  // moves.
  // 2. A host write of two values fails, and the reader sees the drop.
  CopySignals Sig;
  Runtime::Instance::ComponentInstance Host("host");
  addCopyFuncs(Host, Sig);
  VM::ComponentVM VM(componentConf());
  loadWithHost(VM, Host, CopyWasm);

  // 1. The embedder writes.
  {
    auto Ends = VM.newStream(true, ComponentValType(ComponentTypeCode::U32));
    ASSERT_TRUE(Ends);
    std::vector<ComponentValVariant> Params{makeEnd(Ends->second, false)};
    ASSERT_TRUE(VM.execute("take", Params));
    for (const auto &Vals :
         {std::vector<ComponentValVariant>{uint32_t(1), uint32_t(2)},
          std::vector<ComponentValVariant>{}}) {
      auto Written = VM.writeStream(Ends->first, Vals);
      ASSERT_FALSE(Written);
      EXPECT_EQ(Written.error(), ErrCode::Value::FuncSigMismatch);
    }
    auto Written = VM.writeStream(Ends->first, {uint32_t(3)});
    ASSERT_TRUE(Written);
    EXPECT_EQ(Written->Result, CopyResult::Completed);
    EXPECT_EQ(Written->Moved, 1U);
    EXPECT_TRUE(VM.dropStream(Ends->first));
    ASSERT_TRUE(VM.settle());
    EXPECT_EQ(Sig.Taken, std::vector<uint32_t>{3U});
  }

  // 2. A host writes.
  {
    const uint32_t Idx = getReturnedEnd(VM, "offer");
    std::vector<ComponentValVariant> Out;
    auto Read = VM.readStream(Idx, Out, 1);
    ASSERT_TRUE(Read);
    EXPECT_EQ(Read->Result, CopyResult::Dropped);
    EXPECT_TRUE(Out.empty());
    ASSERT_FALSE(Sig.Offered);
    EXPECT_EQ(Sig.Offered.error(), ErrCode::Value::FuncSigMismatch);
    EXPECT_TRUE(VM.dropStream(Idx));
  }
}

TEST(ComponentEmbedderTest, ShortWriteDropsEnds) {
  // Test the ends in the values that a write does not move.
  // 1. The reader takes one of two values: the end in the other one drops.
  // 2. The reader is gone: the end in a further write drops too.
  // 3. The wait of the write ends first: the end drops.
  // 4. A host write drops its ends when it fails or falls short.
  CopySignals Sig;
  Runtime::Instance::ComponentInstance Host("host");
  addCopyFuncs(Host, Sig);
  VM::ComponentVM VM(componentConf());
  loadWithHost(VM, Host, CopyWasm);
  const ComponentValType Byte(ComponentTypeCode::U8);
  const ComponentValType Bytes(/*TypeIndex=*/0u);

  // 1. and 2. The host reads one value.
  {
    auto Outer = VM.newStream(false, Bytes);
    auto First = VM.newStream(false, Byte);
    auto Second = VM.newStream(false, Byte);
    auto Third = VM.newStream(false, Byte);
    ASSERT_TRUE(Outer && First && Second && Third);
    std::vector<ComponentValVariant> Params{makeEnd(Outer->second, true)};
    ASSERT_TRUE(VM.execute("nested", Params));
    auto Written =
        VM.writeStream(Outer->first, {makeEnd(First->second, true),
                                      makeEnd(Second->second, true)});
    ASSERT_TRUE(Written);
    EXPECT_EQ(Written->Result, CopyResult::Dropped);
    EXPECT_EQ(Written->Moved, 1U);
    auto Inner = VM.writeStream(Second->first, {uint8_t(1)});
    ASSERT_TRUE(Inner);
    EXPECT_EQ(Inner->Result, CopyResult::Dropped);

    Written = VM.writeStream(Outer->first, {makeEnd(Third->second, true)});
    ASSERT_TRUE(Written);
    EXPECT_EQ(Written->Result, CopyResult::Dropped);
    EXPECT_EQ(Written->Moved, 0U);
    Inner = VM.writeStream(Third->first, {uint8_t(1)});
    ASSERT_TRUE(Inner);
    EXPECT_EQ(Inner->Result, CopyResult::Dropped);
  }

  // 3. A deadline in the past, then a wait that nothing can end.
  {
    EmbedderWait Past;
    Past.Deadline = std::chrono::steady_clock::now();
    auto Outer = VM.newStream(false, Bytes);
    auto First = VM.newStream(false, Byte);
    auto Second = VM.newStream(false, Byte);
    ASSERT_TRUE(Outer && First && Second);
    auto Written =
        VM.writeStream(Outer->first, {makeEnd(First->second, true)}, Past);
    ASSERT_TRUE(Written);
    EXPECT_EQ(Written->Status, EmbedderStatus::TimedOut);
    Written = VM.writeStream(Outer->first, {makeEnd(Second->second, true)});
    ASSERT_FALSE(Written);
    EXPECT_EQ(Written.error(), ErrCode::Value::ComponentAsyncDeadlock);
    for (const uint32_t Idx : {First->first, Second->first}) {
      auto Inner = VM.writeStream(Idx, {uint8_t(1)});
      ASSERT_TRUE(Inner);
      EXPECT_EQ(Inner->Result, CopyResult::Dropped);
    }
  }

  // 4. The embedder reads one of the two streams a host writes.
  {
    const uint32_t Idx = getReturnedEnd(VM, "pair");
    std::vector<ComponentValVariant> Out;
    auto Read = VM.readStream(Idx, Out, 1);
    ASSERT_TRUE(Read);
    EXPECT_EQ(Read->Moved, 1U);
    EXPECT_TRUE(VM.dropStream(Idx));
    ASSERT_TRUE(VM.settle());
    ASSERT_FALSE(Sig.Repeated);
    EXPECT_EQ(Sig.Repeated.error(), ErrCode::Value::FuncSigMismatch);
    EXPECT_TRUE(Sig.IsRepeatedDropped);
    ASSERT_TRUE(Sig.Written);
    EXPECT_EQ(*Sig.Written, CopyResult::Dropped);
    EXPECT_TRUE(Sig.IsUnmovedDropped);
  }
}

TEST(ComponentEmbedderTest, FailedCopyTraps) {
  // Test a guest string out of bounds, which only the copy finds.
  // 1. The embedder read returns the error.
  // 2. The instance is trapped: it takes no further call.
  CopySignals Sig;
  Runtime::Instance::ComponentInstance Host("host");
  addCopyFuncs(Host, Sig);
  VM::ComponentVM VM(componentConf());
  loadWithHost(VM, Host, CopyWasm);
  const uint32_t Idx = getReturnedEnd(VM, "bad");

  // 1. The read fails.
  std::vector<ComponentValVariant> Out;
  auto Read = VM.readStream(Idx, Out, 1);
  ASSERT_FALSE(Read);
  EXPECT_EQ(Read.error(), ErrCode::Value::ComponentStringPointerOutOfBounds);

  // 2. The instance takes no further call.
  Read = VM.readStream(Idx, Out, 1);
  ASSERT_FALSE(Read);
  EXPECT_EQ(Read.error(), ErrCode::Value::ComponentCannotEnter);
  auto Res = VM.execute("hello");
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::ComponentCannotEnter);
}

} // namespace
