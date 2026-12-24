// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/gc/bench/GCBench.cpp - Benchmarks of the collector --===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the benchmarks of the merge evidence of the collector.
/// It is a tool, and ctest does not run it. test/gc/bench/run.py builds it
/// against the baseline and the head, and runs it.
///
/// Without GC_BENCH_HEAD, the tool uses only the C API of the baseline
/// e4284a28a. With GC_BENCH_HEAD, it also measures what needs a call that only
/// the head has. With GC_BENCH_INTERNAL, which the wasmedgeGCBench target of
/// the head sets, it also gives the reports that need the internal API. These
/// two parts report absolute values only.
///
/// Each result is one line: `result <name> <value> <unit>`. With the
/// environment variable GC_BENCH_INTERRUPTIBLE=1, the compiled code of both
/// builds has the interruptible option, so it also checks for a stop.
///
//===----------------------------------------------------------------------===//

#include <wasmedge/wasmedge.h>

#ifdef GC_BENCH_INTERNAL
#include "common/configure.h"
#include "gc/allocator.h"
#include "gc/controller.h"
#include "runtime/refheap.h"
#include "system/coderange.h"
#include "vm/vm.h"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <sys/resource.h>
#endif

namespace {

// (module
//   (type $ii (func (param i32) (result i32)))
//   (import "b" "inc" (func $ext (type $ii)))
//   (memory 1)
//   (table 1 funcref)
//   (elem (i32.const 0) $inc)
//   (func $inc (type $ii) (i32.add (local.get 0) (i32.const 1)))
//   (func $fib (type $ii)
//     (if (result i32) (i32.lt_u (local.get 0) (i32.const 2))
//       (then (local.get 0))
//       (else (i32.add (call $fib (i32.sub (local.get 0) (i32.const 1)))
//                      (call $fib (i32.sub (local.get 0) (i32.const 2)))))))
//   (func $tail (type $ii) (return_call $ext (local.get 0)))
//   (func (export "numeric") (param $n i32) (result i32) (local $a i32)
//     (loop $l
//       (local.set $a
//         (i32.add (i32.mul (local.get $a) (i32.const 3)) (local.get $n)))
//       (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
//     (local.get $a))
//   (func (export "memory") (param $n i32) (result i32) (local $a i32)
//     (loop $l
//       (i32.store
//         (i32.and (i32.shl (local.get $n) (i32.const 2)) (i32.const 0xfffc))
//         (i32.add (local.get $a) (local.get $n)))
//       (local.set $a (i32.add (local.get $a)
//         (i32.load
//           (i32.and (i32.shl (local.get $n) (i32.const 3))
//                    (i32.const 0xfffc)))))
//       (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
//     (local.get $a))
//   (func (export "direct") (param $n i32) (result i32)
//     (call $fib (local.get $n)))
//   (func (export "cross") (param $n i32) (result i32) (local $a i32)
//     (loop $l
//       (local.set $a (call $ext (local.get $a)))
//       (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
//     (local.get $a))
//   (func (export "indirect") (param $n i32) (result i32) (local $a i32)
//     (loop $l
//       (local.set $a (call_indirect (type $ii) (local.get $a) (i32.const 0)))
//       (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
//     (local.get $a))
//   (func (export "tail") (param $n i32) (result i32) (local $a i32)
//     (loop $l
//       (local.set $a (call $tail (local.get $a)))
//       (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
//     (local.get $a))
//   (func (export "refs") (param $n i32) (result i32) (local $a i32)
//     (loop $l
//       (local.set $a (i32.add (local.get $a) (ref.is_null (ref.null extern))))
//       (drop (ref.null func))
//       (local.set $a (i32.add (local.get $a) (i32.const 1)))
//       (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
//     (local.get $a)))
const std::array<uint8_t, 378> BenchWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01, 0x60,
    0x01, 0x7f, 0x01, 0x7f, 0x02, 0x09, 0x01, 0x01, 0x62, 0x03, 0x69, 0x6e,
    0x63, 0x00, 0x00, 0x03, 0x0b, 0x0a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x04, 0x04, 0x01, 0x70, 0x00, 0x01, 0x05, 0x03,
    0x01, 0x00, 0x01, 0x07, 0x3e, 0x07, 0x07, 0x6e, 0x75, 0x6d, 0x65, 0x72,
    0x69, 0x63, 0x00, 0x04, 0x06, 0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x00,
    0x05, 0x06, 0x64, 0x69, 0x72, 0x65, 0x63, 0x74, 0x00, 0x06, 0x05, 0x63,
    0x72, 0x6f, 0x73, 0x73, 0x00, 0x07, 0x08, 0x69, 0x6e, 0x64, 0x69, 0x72,
    0x65, 0x63, 0x74, 0x00, 0x08, 0x04, 0x74, 0x61, 0x69, 0x6c, 0x00, 0x09,
    0x04, 0x72, 0x65, 0x66, 0x73, 0x00, 0x0a, 0x09, 0x07, 0x01, 0x00, 0x41,
    0x00, 0x0b, 0x01, 0x01, 0x0a, 0xfb, 0x01, 0x0a, 0x07, 0x00, 0x20, 0x00,
    0x41, 0x01, 0x6a, 0x0b, 0x1c, 0x00, 0x20, 0x00, 0x41, 0x02, 0x49, 0x04,
    0x7f, 0x20, 0x00, 0x05, 0x20, 0x00, 0x41, 0x01, 0x6b, 0x10, 0x02, 0x20,
    0x00, 0x41, 0x02, 0x6b, 0x10, 0x02, 0x6a, 0x0b, 0x0b, 0x06, 0x00, 0x20,
    0x00, 0x12, 0x00, 0x0b, 0x1c, 0x01, 0x01, 0x7f, 0x03, 0x40, 0x20, 0x01,
    0x41, 0x03, 0x6c, 0x20, 0x00, 0x6a, 0x21, 0x01, 0x20, 0x00, 0x41, 0x01,
    0x6b, 0x22, 0x00, 0x0d, 0x00, 0x0b, 0x20, 0x01, 0x0b, 0x36, 0x01, 0x01,
    0x7f, 0x03, 0x40, 0x20, 0x00, 0x41, 0x02, 0x74, 0x41, 0xfc, 0xff, 0x03,
    0x71, 0x20, 0x01, 0x20, 0x00, 0x6a, 0x36, 0x02, 0x00, 0x20, 0x01, 0x20,
    0x00, 0x41, 0x03, 0x74, 0x41, 0xfc, 0xff, 0x03, 0x71, 0x28, 0x02, 0x00,
    0x6a, 0x21, 0x01, 0x20, 0x00, 0x41, 0x01, 0x6b, 0x22, 0x00, 0x0d, 0x00,
    0x0b, 0x20, 0x01, 0x0b, 0x06, 0x00, 0x20, 0x00, 0x10, 0x02, 0x0b, 0x18,
    0x01, 0x01, 0x7f, 0x03, 0x40, 0x20, 0x01, 0x10, 0x00, 0x21, 0x01, 0x20,
    0x00, 0x41, 0x01, 0x6b, 0x22, 0x00, 0x0d, 0x00, 0x0b, 0x20, 0x01, 0x0b,
    0x1b, 0x01, 0x01, 0x7f, 0x03, 0x40, 0x20, 0x01, 0x41, 0x00, 0x11, 0x00,
    0x00, 0x21, 0x01, 0x20, 0x00, 0x41, 0x01, 0x6b, 0x22, 0x00, 0x0d, 0x00,
    0x0b, 0x20, 0x01, 0x0b, 0x18, 0x01, 0x01, 0x7f, 0x03, 0x40, 0x20, 0x01,
    0x10, 0x03, 0x21, 0x01, 0x20, 0x00, 0x41, 0x01, 0x6b, 0x22, 0x00, 0x0d,
    0x00, 0x0b, 0x20, 0x01, 0x0b, 0x24, 0x01, 0x01, 0x7f, 0x03, 0x40, 0x20,
    0x01, 0xd0, 0x6f, 0xd1, 0x6a, 0x21, 0x01, 0xd0, 0x70, 0x1a, 0x20, 0x01,
    0x41, 0x01, 0x6a, 0x21, 0x01, 0x20, 0x00, 0x41, 0x01, 0x6b, 0x22, 0x00,
    0x0d, 0x00, 0x0b, 0x20, 0x01, 0x0b};

// (module
//   (func (export "inc") (param i32) (result i32)
//     (i32.add (local.get 0) (i32.const 1))))
const std::array<uint8_t, 40> IncWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06,
    0x01, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00,
    0x07, 0x07, 0x01, 0x03, 0x69, 0x6e, 0x63, 0x00, 0x00, 0x0a,
    0x09, 0x01, 0x07, 0x00, 0x20, 0x00, 0x41, 0x01, 0x6a, 0x0b};

// (module
//   (import "env" "tick" (func $tick))
//   (func (export "spin") (param i32)
//     (loop
//       (call $tick)
//       (br_if 0 (local.tee 0 (i32.sub (local.get 0) (i32.const 1))))))
//   (func (export "work") (param $n i32) (result i32) (local $a i32)
//     (loop $l
//       (local.set $a
//         (i32.add (i32.mul (local.get $a) (i32.const 3)) (local.get $n)))
//       (if (i32.eqz (i32.and (local.get $n) (i32.const 63)))
//         (then (call $tick)))
//       (br_if $l (local.tee $n (i32.sub (local.get $n) (i32.const 1)))))
//     (local.get $a))
//   (func (export "nop")))
const std::array<uint8_t, 129> TickWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x03, 0x60,
    0x00, 0x00, 0x60, 0x01, 0x7f, 0x00, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x02,
    0x0c, 0x01, 0x03, 0x65, 0x6e, 0x76, 0x04, 0x74, 0x69, 0x63, 0x6b, 0x00,
    0x00, 0x03, 0x04, 0x03, 0x01, 0x02, 0x00, 0x07, 0x15, 0x03, 0x04, 0x73,
    0x70, 0x69, 0x6e, 0x00, 0x01, 0x04, 0x77, 0x6f, 0x72, 0x6b, 0x00, 0x02,
    0x03, 0x6e, 0x6f, 0x70, 0x00, 0x03, 0x0a, 0x3d, 0x03, 0x10, 0x00, 0x03,
    0x40, 0x10, 0x00, 0x20, 0x00, 0x41, 0x01, 0x6b, 0x22, 0x00, 0x0d, 0x00,
    0x0b, 0x0b, 0x27, 0x01, 0x01, 0x7f, 0x03, 0x40, 0x20, 0x01, 0x41, 0x03,
    0x6c, 0x20, 0x00, 0x6a, 0x21, 0x01, 0x20, 0x00, 0x41, 0x3f, 0x71, 0x45,
    0x04, 0x40, 0x10, 0x00, 0x0b, 0x20, 0x00, 0x41, 0x01, 0x6b, 0x22, 0x00,
    0x0d, 0x00, 0x0b, 0x20, 0x01, 0x0b, 0x02, 0x00, 0x0b};

// (module
//   (type $S (struct (field i32)))
//   (table $t (export "t") 0 anyref)
//   (global $g (export "g") (mut anyref) (ref.null any))
//   (func (export "fill") (param $n i32)
//     (drop (table.grow $t (ref.null any) (local.get $n)))
//     (loop $l
//       (local.set $n (i32.sub (local.get $n) (i32.const 1)))
//       (table.set $t (local.get $n) (struct.new $S (local.get $n)))
//       (br_if $l (local.get $n))))
//   (func (export "init")
//     (global.set $g (struct.new $S (i32.const 7)))))
const std::array<uint8_t, 113> HeapWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0c, 0x03, 0x5f,
    0x01, 0x7f, 0x00, 0x60, 0x01, 0x7f, 0x00, 0x60, 0x00, 0x00, 0x03, 0x03,
    0x02, 0x01, 0x02, 0x04, 0x04, 0x01, 0x6e, 0x00, 0x00, 0x06, 0x06, 0x01,
    0x6e, 0x01, 0xd0, 0x6e, 0x0b, 0x07, 0x17, 0x04, 0x01, 0x74, 0x01, 0x00,
    0x01, 0x67, 0x03, 0x00, 0x04, 0x66, 0x69, 0x6c, 0x6c, 0x00, 0x00, 0x04,
    0x69, 0x6e, 0x69, 0x74, 0x00, 0x01, 0x0a, 0x2d, 0x02, 0x21, 0x00, 0xd0,
    0x6e, 0x20, 0x00, 0xfc, 0x0f, 0x00, 0x1a, 0x03, 0x40, 0x20, 0x00, 0x41,
    0x01, 0x6b, 0x21, 0x00, 0x20, 0x00, 0x20, 0x00, 0xfb, 0x00, 0x00, 0x26,
    0x00, 0x20, 0x00, 0x0d, 0x00, 0x0b, 0x0b, 0x09, 0x00, 0x41, 0x07, 0xfb,
    0x00, 0x00, 0x24, 0x00, 0x0b};

#ifdef GC_BENCH_INTERNAL
// (module
//   (memory 16384 16384)
//   (func (export "fill")
//     (memory.fill (i32.const 0) (i32.const 1) (i32.const 1073741824)))
//   (func (export "trap") unreachable))
const std::array<uint8_t, 69> DumpWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
    0x00, 0x00, 0x03, 0x03, 0x02, 0x00, 0x00, 0x05, 0x08, 0x01, 0x01, 0x80,
    0x80, 0x01, 0x80, 0x80, 0x01, 0x07, 0x0f, 0x02, 0x04, 0x66, 0x69, 0x6c,
    0x6c, 0x00, 0x00, 0x04, 0x74, 0x72, 0x61, 0x70, 0x00, 0x01, 0x0a, 0x15,
    0x02, 0x0f, 0x00, 0x41, 0x00, 0x41, 0x01, 0x41, 0x80, 0x80, 0x80, 0x80,
    0x04, 0xfc, 0x0b, 0x00, 0x0b, 0x03, 0x00, 0x00, 0x0b};

#endif

enum class Mode { Interpreter, AOT, JIT };

const char *getModeName(Mode M) {
  switch (M) {
  case Mode::AOT:
    return "aot";
  case Mode::JIT:
    return "jit";
  default:
    return "interp";
  }
}

bool parseMode(std::string_view S, Mode &M) {
  if (S == "interp") {
    M = Mode::Interpreter;
  } else if (S == "aot") {
    M = Mode::AOT;
  } else if (S == "jit") {
    M = Mode::JIT;
  } else {
    return false;
  }
  return true;
}

int64_t nowNanos() {
  timespec T;
  clock_gettime(CLOCK_MONOTONIC, &T);
  return static_cast<int64_t>(T.tv_sec) * 1000000000 + T.tv_nsec;
}

void report(const std::string &Name, double Value, const char *Unit) {
  std::printf("result %s %.4f %s\n", Name.c_str(), Value, Unit);
  std::fflush(stdout);
}

[[noreturn]] void fail(const std::string &What) {
  std::fprintf(stderr, "GCBench: %s\n", What.c_str());
  std::exit(1);
}

void check(WasmEdge_Result Res, const std::string &What) {
  if (!WasmEdge_ResultOK(Res)) {
    fail(What + ": " + WasmEdge_ResultGetMessage(Res));
  }
}

template <size_t N>
void writeFile(const std::filesystem::path &Path,
               const std::array<uint8_t, N> &Bytes) {
  std::ofstream File(Path, std::ios::binary);
  File.write(reinterpret_cast<const char *>(Bytes.data()), N);
  if (!File) {
    fail("cannot write " + Path.string());
  }
}

/// Lower the thread limit of the process to one, so that no thread can start.
/// Returns false if the limit does not stop a thread here.
bool limitThreads() {
#if defined(__linux__)
  rlimit L;
  if (getrlimit(RLIMIT_NPROC, &L) != 0) {
    return false;
  }
  L.rlim_cur = 1;
  if (setrlimit(RLIMIT_NPROC, &L) != 0) {
    return false;
  }
  try {
    std::thread T([] {});
    T.join();
    return false;
  } catch (const std::system_error &) {
    return true;
  }
#else
  return false;
#endif
}

WasmEdge_ConfigureContext *makeConf(Mode M) {
  WasmEdge_ConfigureContext *Conf = WasmEdge_ConfigureCreate();
  if (const char *Value = std::getenv("GC_BENCH_INTERRUPTIBLE");
      Value && std::string_view(Value) == "1") {
    WasmEdge_ConfigureCompilerSetInterruptible(Conf, true);
  }
  WasmEdge_ConfigureAddProposal(Conf, WasmEdge_Proposal_TailCall);
  WasmEdge_ConfigureAddProposal(Conf, WasmEdge_Proposal_GC);
  switch (M) {
  case Mode::AOT:
    WasmEdge_ConfigureSetRunMode(Conf, WasmEdge_RunMode_AOT);
    break;
  case Mode::JIT:
    WasmEdge_ConfigureSetRunMode(Conf, WasmEdge_RunMode_JIT);
    break;
  default:
    WasmEdge_ConfigureSetRunMode(Conf, WasmEdge_RunMode_Interpreter);
    break;
  }
  return Conf;
}

/// Name of the file of module `Name` in `Dir` for the mode `M`.
std::string getModulePath(const std::filesystem::path &Dir, const char *Name,
                          Mode M) {
  return (Dir / (std::string(Name) + (M == Mode::AOT ? ".so" : ".wasm")))
      .string();
}

/// A VM and the configure that made it.
class Runner {
public:
  explicit Runner(Mode M) : Conf(makeConf(M)) {
    VM = WasmEdge_VMCreate(Conf, nullptr);
    if (VM == nullptr) {
      fail("cannot create a VM");
    }
  }
  ~Runner() {
    WasmEdge_VMDelete(VM);
    WasmEdge_ConfigureDelete(Conf);
    for (auto *M : Hosts) {
      WasmEdge_ModuleInstanceDelete(M);
    }
  }
  Runner(const Runner &) = delete;
  Runner &operator=(const Runner &) = delete;

  void registerFile(const char *Name, const std::string &Path) {
    WasmEdge_String S = WasmEdge_StringCreateByCString(Name);
    const WasmEdge_Result Res =
        WasmEdge_VMRegisterModuleFromFile(VM, S, Path.c_str());
    WasmEdge_StringDelete(S);
    check(Res, "register " + Path);
  }
  void registerHost(WasmEdge_ModuleInstanceContext *M) {
    Hosts.push_back(M);
    check(WasmEdge_VMRegisterModuleFromImport(VM, M), "register a host module");
  }
  void instantiate(const std::string &Path) {
    check(WasmEdge_VMLoadWasmFromFile(VM, Path.c_str()), "load " + Path);
    check(WasmEdge_VMValidate(VM), "validate " + Path);
    check(WasmEdge_VMInstantiate(VM), "instantiate " + Path);
  }
  WasmEdge_Result call(const char *Func, const std::vector<int32_t> &Args,
                       WasmEdge_Value *Ret = nullptr, uint32_t RetLen = 0) {
    std::vector<WasmEdge_Value> Params;
    for (const int32_t A : Args) {
      Params.push_back(WasmEdge_ValueGenI32(A));
    }
    WasmEdge_String S = WasmEdge_StringCreateByCString(Func);
    const WasmEdge_Result Res =
        WasmEdge_VMExecute(VM, S, Params.data(),
                           static_cast<uint32_t>(Params.size()), Ret, RetLen);
    WasmEdge_StringDelete(S);
    return Res;
  }
  /// Run `Func` and give its time in nanoseconds.
  int64_t time(const char *Func, int32_t Arg) {
    WasmEdge_Value Ret;
    const int64_t Start = nowNanos();
    const WasmEdge_Result Res = call(Func, {Arg}, &Ret, 1);
    const int64_t End = nowNanos();
    check(Res, std::string("execute ") + Func);
    return End - Start;
  }
  WasmEdge_VMContext *get() const noexcept { return VM; }

private:
  WasmEdge_ConfigureContext *Conf;
  WasmEdge_VMContext *VM;
  std::vector<WasmEdge_ModuleInstanceContext *> Hosts;
};

/// Records the gaps between two calls of the host function `env.tick` of a
/// thread. A gap longer than the threshold is a stop of the thread.
struct Ticker {
  explicit Ticker(int64_t ThresholdNs, const std::atomic<bool> *S = nullptr)
      : Threshold(ThresholdNs), Stop(S) {
    Gaps.reserve(1 << 20);
  }
  void reset() noexcept { Last = 0; }

  std::vector<std::pair<int64_t, int64_t>> Gaps;
  int64_t Last = 0;
  const int64_t Threshold;
  const std::atomic<bool> *Stop;
};

WasmEdge_Result tick(void *Data, const WasmEdge_CallingFrameContext *,
                     const WasmEdge_Value *, WasmEdge_Value *) {
  auto &T = *static_cast<Ticker *>(Data);
  const int64_t Now = nowNanos();
  if (T.Last != 0 && Now - T.Last > T.Threshold &&
      T.Gaps.size() < T.Gaps.capacity()) {
    T.Gaps.emplace_back(T.Last, Now);
  }
  T.Last = Now;
  if (T.Stop != nullptr && T.Stop->load(std::memory_order_relaxed)) {
    return WasmEdge_Result_Terminate;
  }
  return WasmEdge_Result_Success;
}

WasmEdge_ModuleInstanceContext *makeTickModule(Ticker &T) {
  WasmEdge_String Name = WasmEdge_StringCreateByCString("env");
  WasmEdge_ModuleInstanceContext *M = WasmEdge_ModuleInstanceCreate(Name);
  WasmEdge_StringDelete(Name);
  WasmEdge_FunctionTypeContext *Type =
      WasmEdge_FunctionTypeCreate(nullptr, 0, nullptr, 0);
  WasmEdge_FunctionInstanceContext *F =
      WasmEdge_FunctionInstanceCreate(Type, tick, &T, 0);
  WasmEdge_FunctionTypeDelete(Type);
  Name = WasmEdge_StringCreateByCString("tick");
  WasmEdge_ModuleInstanceAddFunction(M, Name, F);
  WasmEdge_StringDelete(Name);
  return M;
}

/// Median, 99th percentile, and maximum of `V`, under `Name`.
void reportSpread(const std::string &Name, std::vector<double> V,
                  const char *Unit) {
  if (V.empty()) {
    report(Name + ".count", 0, "samples");
    return;
  }
  std::sort(V.begin(), V.end());
  report(Name + ".count", static_cast<double>(V.size()), "samples");
  report(Name + ".median", V[V.size() / 2], Unit);
  report(Name + ".p99", V[std::min(V.size() - 1, V.size() * 99 / 100)], Unit);
  report(Name + ".max", V.back(), Unit);
}

int prepare(const std::filesystem::path &Dir) {
  std::filesystem::create_directories(Dir);
  writeFile(Dir / "bench.wasm", BenchWasm);
  writeFile(Dir / "inc.wasm", IncWasm);
  writeFile(Dir / "tick.wasm", TickWasm);
  writeFile(Dir / "heap.wasm", HeapWasm);
  WasmEdge_ConfigureContext *Conf = makeConf(Mode::AOT);
  WasmEdge_ConfigureCompilerSetOutputFormat(
      Conf, WasmEdge_CompilerOutputFormat_Native);
  WasmEdge_CompilerContext *Compiler = WasmEdge_CompilerCreate(Conf);
  for (const char *Name : {"bench", "inc", "tick"}) {
    const std::string In = getModulePath(Dir, Name, Mode::Interpreter);
    const std::string Out = getModulePath(Dir, Name, Mode::AOT);
    check(WasmEdge_CompilerCompile(Compiler, In.c_str(), Out.c_str()),
          "compile " + In);
  }
  WasmEdge_CompilerDelete(Compiler);
  WasmEdge_ConfigureDelete(Conf);
  return 0;
}

/// Number of calls of `fib(N)`.
double getFibCalls(int32_t N) {
  double A = 0, B = 1;
  for (int32_t I = 0; I < N + 1; ++I) {
    const double C = A + B;
    A = B;
    B = C;
  }
  return 2 * A - 1;
}

struct Case {
  const char *Name;
  int32_t Interpreted;
  int32_t Compiled;
  bool InterpreterOnly;
};

/// The numeric loop, the memory loop, direct calls (a recursive function),
/// calls between modules, a same-module `call_indirect`, the `tail`
/// fallback (a `return_call` of an import), and the interpreter loop of
/// reference operators.
constexpr std::array<Case, 7> Cases{{
    {"numeric", 10000000, 300000000, false},
    {"memory", 5000000, 300000000, false},
    {"direct", 28, 36, false},
    {"cross", 2000000, 5000000, false},
    {"indirect", 3000000, 100000000, false},
    {"tail", 2000000, 10000000, false},
    {"refs", 5000000, 0, true},
}};

void startCollector() {
#ifdef GC_BENCH_HEAD
  check(WasmEdge_RuntimeStartCollector(), "start the collector");
  report("workers.started", 1, "bool");
#endif
}

int run(Mode M, const std::filesystem::path &Dir, bool NoWorker) {
  if (NoWorker) {
    if (!limitThreads()) {
      std::fprintf(stderr, "GCBench: no thread limit here\n");
      return 3;
    }
  }
  WasmEdge_LogSetErrorLevel();
  Runner R(M);
  R.registerFile("b", getModulePath(Dir, "inc", M));
  R.instantiate(getModulePath(Dir, "bench", M));
  if (!NoWorker) {
    startCollector();
  }
  for (const Case &C : Cases) {
    if (C.InterpreterOnly && M != Mode::Interpreter) {
      continue;
    }
    const int32_t N = M == Mode::Interpreter ? C.Interpreted : C.Compiled;
    const bool IsFib = std::string_view(C.Name) == "direct";
    R.time(C.Name, IsFib ? 15 : 1000);
    const double Ns = static_cast<double>(R.time(C.Name, N));
    const double Ops = IsFib ? getFibCalls(N) : N;
    report(std::string(C.Name) + "." + getModeName(M), Ns / Ops, "ns");
  }
  return 0;
}

int startup(Mode M, const std::filesystem::path &Dir, int64_t SpawnNs,
            bool NoWorker) {
  if (NoWorker && !limitThreads()) {
    std::fprintf(stderr, "GCBench: no thread limit here\n");
    return 3;
  }
  WasmEdge_LogSetErrorLevel();
  Runner R(M);
  R.registerFile("b", getModulePath(Dir, "inc", M));
  R.instantiate(getModulePath(Dir, "bench", M));
  WasmEdge_Value Ret;
  check(R.call("numeric", {1}, &Ret, 1), "execute numeric");
  const int64_t End = nowNanos();
  report(std::string("startup.") + getModeName(M),
         static_cast<double>(End - SpawnNs) / 1e6, "ms");
  return 0;
}

#ifdef GC_BENCH_INTERNAL
WasmEdge::GC::Controller &getController() {
  return *WasmEdge::Runtime::RefHeap::getGlobal()->getController();
}
#endif

/// The small workload: one VM runs a numeric loop of about one millisecond
/// again and again, and a second VM keeps 100 structs and makes the collect
/// step every ten milliseconds. The baseline has no collect step. The head
/// with the internal API asks the controller for a cycle.
int workload(const std::filesystem::path &Dir, double Seconds,
             int32_t Iterations) {
  WasmEdge_LogSetErrorLevel();
  startCollector();
  std::atomic<bool> Stop{false};
  std::atomic<bool> Ready{false};
  std::vector<double> Latency, Steps;
  Latency.reserve(1 << 16);
  Steps.reserve(1 << 16);
  Ticker T(20000);
#ifdef GC_BENCH_INTERNAL
  std::atomic<uint32_t> Cycles{0};
  {
    WasmEdge::GC::Allocator::Hooks H;
    H.PreCycle = [&Cycles] { Cycles.fetch_add(1, std::memory_order_relaxed); };
    getController().getAllocator().setHooks(std::move(H));
  }
#endif
  std::thread Keeper([&] {
    Runner R(Mode::Interpreter);
    R.instantiate(getModulePath(Dir, "heap", Mode::Interpreter));
    check(R.call("fill", {100}), "fill");
    Ready.store(true);
    while (!Stop.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      const int64_t Start = nowNanos();
#ifdef GC_BENCH_INTERNAL
      getController().requestCycle();
#endif
      Steps.push_back(static_cast<double>(nowNanos() - Start) / 1e3);
    }
  });
  while (!Ready.load()) {
    std::this_thread::yield();
  }
  {
    Runner R(Mode::Interpreter);
    R.registerHost(makeTickModule(T));
    R.instantiate(getModulePath(Dir, "tick", Mode::Interpreter));
    const int64_t End = nowNanos() + static_cast<int64_t>(Seconds * 1e9);
    while (nowNanos() < End) {
      T.reset();
      Latency.push_back(static_cast<double>(R.time("work", Iterations)) / 1e3);
    }
  }
  Stop.store(true);
  Keeper.join();
  reportSpread("workload.execute", Latency, "us");
  std::vector<double> Stops;
  for (const auto &[From, To] : T.Gaps) {
    Stops.push_back(static_cast<double>(To - From) / 1e3);
  }
  reportSpread("workload.stop", Stops, "us");
  reportSpread("workload.collect", Steps, "us");
#ifdef GC_BENCH_INTERNAL
  report("workload.cycles", Cycles.load(), "cycles");
  getController().getAllocator().setHooks({});
#endif
  return 0;
}

#ifdef GC_BENCH_HEAD
/// Two VMs on two threads take and release a retained root of a struct in a
/// loop. Also one thread alone.
int roots(const std::filesystem::path &Dir) {
  WasmEdge_LogSetErrorLevel();
  startCollector();
  constexpr uint32_t Rounds = 1000000;
  const auto Loop = [&Dir]() -> double {
    Runner R(Mode::Interpreter);
    R.instantiate(getModulePath(Dir, "heap", Mode::Interpreter));
    check(R.call("init", {}), "init");
    WasmEdge_String Name = WasmEdge_StringCreateByCString("g");
    const WasmEdge_GlobalInstanceContext *G = WasmEdge_ModuleInstanceFindGlobal(
        WasmEdge_VMGetActiveModule(R.get()), Name);
    WasmEdge_StringDelete(Name);
    WasmEdge_ExecutorContext *Exec = WasmEdge_VMGetExecutorContext(R.get());
    if (G == nullptr || Exec == nullptr) {
      fail("no global or executor");
    }
    const int64_t Start = nowNanos();
    for (uint32_t I = 0; I < Rounds; ++I) {
      WasmEdge_Value V;
      check(WasmEdge_GlobalInstanceGetValueRetained(Exec, G, &V), "retain");
      if (!WasmEdge_ExecutorReleaseRef(Exec, V)) {
        fail("release");
      }
    }
    return static_cast<double>(nowNanos() - Start) / Rounds;
  };
  report("roots.one-thread", Loop(), "ns");
  double A = 0, B = 0;
  std::thread T1([&] { A = Loop(); });
  std::thread T2([&] { B = Loop(); });
  T1.join();
  T2.join();
  report("roots.two-threads", (A + B) / 2, "ns");
  return 0;
}
#endif

#ifdef GC_BENCH_INTERNAL
/// A gap of the ticker thread `Thread`.
struct Gap {
  int64_t Start;
  int64_t End;
  uint32_t Thread;
};

/// Ticker threads that run `spin` until the stop.
class TickerThreads {
public:
  TickerThreads(const std::filesystem::path &Dir, uint32_t N) {
    for (uint32_t I = 0; I < N; ++I) {
      Tickers.push_back(std::make_unique<Ticker>(20000, &Stop));
    }
    for (uint32_t I = 0; I < N; ++I) {
      Threads.emplace_back([this, &Dir, I] {
        Runner R(Mode::Interpreter);
        R.registerHost(makeTickModule(*Tickers[I]));
        R.instantiate(getModulePath(Dir, "tick", Mode::Interpreter));
        Started.fetch_add(1);
        R.call("spin", {INT32_MAX});
      });
    }
    while (Started.load() < N) {
      std::this_thread::yield();
    }
  }
  void stop() {
    Stop.store(true);
    for (auto &T : Threads) {
      T.join();
    }
    Threads.clear();
  }
  ~TickerThreads() { stop(); }
  /// All gaps of all threads, by start, with the index of the thread.
  std::vector<Gap> getGaps() const {
    std::vector<Gap> All;
    for (uint32_t I = 0; I < Tickers.size(); ++I) {
      for (const auto &[Start, End] : Tickers[I]->Gaps) {
        All.push_back({Start, End, I});
      }
    }
    std::sort(All.begin(), All.end(),
              [](const Gap &A, const Gap &B) { return A.Start < B.Start; });
    return All;
  }
  uint32_t size() const noexcept {
    return static_cast<uint32_t>(Tickers.size());
  }

private:
  std::atomic<bool> Stop{false};
  std::atomic<uint32_t> Started{0};
  std::vector<std::unique_ptr<Ticker>> Tickers;
  std::vector<std::thread> Threads;
};

/// The stops in [From, To]: each group of overlapping gaps that has a gap of
/// each of the `Threads` threads, so that all of them were parked at once.
/// Gives the longest gap of each stop.
std::vector<double> getStops(const std::vector<Gap> &Gaps, uint32_t Threads,
                             int64_t From, int64_t To) {
  std::vector<double> Stops;
  int64_t End = -1;
  double Longest = 0;
  std::vector<bool> Seen(Threads, false);
  const auto Close = [&] {
    if (End >= 0 &&
        std::all_of(Seen.begin(), Seen.end(), [](bool B) { return B; })) {
      Stops.push_back(Longest);
    }
    std::fill(Seen.begin(), Seen.end(), false);
    Longest = 0;
  };
  for (const Gap &G : Gaps) {
    if (G.End < From || G.Start > To) {
      continue;
    }
    if (G.Start > End) {
      Close();
    }
    Seen[G.Thread] = true;
    Longest = std::max(Longest, static_cast<double>(G.End - G.Start) / 1e3);
    End = std::max(End, G.End);
  }
  Close();
  return Stops;
}

/// The pause report: a shared table of a million structs, four executor
/// loops, a thread that starts and ends executions, and 20 cycles. A stop is
/// a time in which each loop was parked.
int pause(const std::filesystem::path &Dir) {
  WasmEdge_LogSetErrorLevel();
  startCollector();
  Runner Holder(Mode::Interpreter);
  Holder.instantiate(getModulePath(Dir, "heap", Mode::Interpreter));
  check(Holder.call("fill", {1000000}), "fill");
  TickerThreads Tickers(Dir, 4);
  std::atomic<bool> Stop{false};
  std::atomic<uint64_t> Entries{0};
  std::thread Churn([&] {
    Runner R(Mode::Interpreter);
    Ticker T(INT64_MAX);
    R.registerHost(makeTickModule(T));
    R.instantiate(getModulePath(Dir, "tick", Mode::Interpreter));
    while (!Stop.load()) {
      check(R.call("nop", {}), "nop");
      Entries.fetch_add(1, std::memory_order_relaxed);
    }
  });
  std::vector<std::pair<int64_t, int64_t>> Windows;
  std::vector<double> CycleTimes;
  for (uint32_t I = 0; I < 20; ++I) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const int64_t Start = nowNanos();
    if (!getController().collect()) {
      fail("collect");
    }
    const int64_t End = nowNanos();
    Windows.emplace_back(Start, End);
    CycleTimes.push_back(static_cast<double>(End - Start) / 1e3);
  }
  Stop.store(true);
  Churn.join();
  Tickers.stop();
  const auto Gaps = Tickers.getGaps();
  std::vector<double> Stops, PerCycle;
  for (const auto &[From, To] : Windows) {
    const auto S = getStops(Gaps, Tickers.size(), From, To);
    PerCycle.push_back(static_cast<double>(S.size()));
    Stops.insert(Stops.end(), S.begin(), S.end());
  }
  reportSpread("pause.cycle", CycleTimes, "us");
  reportSpread("pause.stop", Stops, "us");
  reportSpread("pause.stops-per-cycle", PerCycle, "stops");
  report("pause.churn-entries", static_cast<double>(Entries.load()), "calls");
  return 0;
}

/// The lookup time of the range table: the last record of 10000, one live
/// record after 10000 retired ones, and a miss in one table of 10000 records
/// then a hit in another, as a fault that one copy forwards to another.
int ranges() {
  constexpr uint32_t Records = 10000;
  constexpr uint32_t Rounds = 1000000;
  const auto Range = [](uintptr_t Base, uint32_t I) {
    return std::make_pair(
        reinterpret_cast<const void *>(Base + I * 0x1000),
        reinterpret_cast<const void *>(Base + I * 0x1000 + 0x800));
  };
  const auto Time = [](auto &&F) {
    bool All = true;
    const int64_t Start = nowNanos();
    for (uint32_t I = 0; I < Rounds; ++I) {
      All &= F();
    }
    const int64_t End = nowNanos();
    if (!All) {
      fail("a lookup missed its range");
    }
    return static_cast<double>(End - Start) / Rounds;
  };
  constexpr uintptr_t BaseA = 0x10000000, BaseB = 0x40000000;
  {
    WasmEdge::CodeRangeTable Table;
    for (uint32_t I = 0; I < Records; ++I) {
      const auto [S, E] = Range(BaseA, I);
      if (!Table.add(S, E)) {
        fail("add");
      }
    }
    const uintptr_t PC = BaseA + (Records - 1) * 0x1000 + 0x10;
    report("ranges.last-of-10000", Time([&] { return Table.contains(PC); }),
           "ns");
  }
  {
    WasmEdge::CodeRangeTable Table;
    std::vector<uint32_t> Ids;
    for (uint32_t I = 0; I <= Records; ++I) {
      const auto [S, E] = Range(BaseA, I);
      auto Id = Table.add(S, E);
      if (!Id) {
        fail("add");
      }
      Ids.push_back(*Id);
    }
    for (uint32_t I = 0; I < Records; ++I) {
      Table.retire(Ids[I]);
    }
    const uintptr_t PC = BaseA + Records * 0x1000 + 0x10;
    report("ranges.live-after-10000-retired",
           Time([&] { return Table.contains(PC); }), "ns");
  }
  {
    WasmEdge::CodeRangeTable A, B;
    for (uint32_t I = 0; I < Records; ++I) {
      const auto [SA, EA] = Range(BaseA, I);
      const auto [SB, EB] = Range(BaseB, I);
      if (!A.add(SA, EA) || !B.add(SB, EB)) {
        fail("add");
      }
    }
    const uintptr_t PC = BaseB + (Records - 1) * 0x1000 + 0x10;
    report("ranges.forward-between-two-tables",
           Time([&] { return !A.contains(PC) && B.contains(PC); }), "ns");
  }
  return 0;
}

/// The pause of an automatic dump with a 1 GiB memory, as another executor
/// sees it.
int dump(const std::filesystem::path &Dir) {
  WasmEdge_LogSetErrorLevel();
  startCollector();
  const std::filesystem::path Work = Dir / "dump";
  std::filesystem::create_directories(Work);
  writeFile(Work / "dump.wasm", DumpWasm);
  WasmEdge::Configure Conf;
  Conf.getRuntimeConfigure().setEnableCoredump(true);
  WasmEdge::VM::VM VM(Conf);
  if (!VM.loadWasm(Work / "dump.wasm") || !VM.validate() || !VM.instantiate() ||
      !VM.execute("fill")) {
    fail("prepare the 1 GiB memory");
  }
  TickerThreads Tickers(Dir, 2);
  const auto Old = std::filesystem::current_path();
  std::filesystem::current_path(Work);
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  const int64_t Start = nowNanos();
  const bool Trapped = !VM.execute("trap");
  const int64_t End = nowNanos();
  std::filesystem::current_path(Old);
  Tickers.stop();
  uintmax_t Bytes = 0;
  for (const auto &E : std::filesystem::directory_iterator(Work)) {
    if (E.path().filename().string().rfind("coredump.", 0) == 0) {
      Bytes += E.file_size();
    }
  }
  std::filesystem::remove_all(Work);
  if (!Trapped) {
    fail("no trap");
  }
  report("dump.trap", static_cast<double>(End - Start) / 1e6, "ms");
  report("dump.file", static_cast<double>(Bytes) / (1 << 20), "MiB");
  std::vector<double> Stops;
  for (const double S :
       getStops(Tickers.getGaps(), Tickers.size(), Start, End)) {
    Stops.push_back(S / 1e3);
  }
  reportSpread("dump.stop", Stops, "ms");
  return 0;
}
#endif

int usage() {
  std::fprintf(stderr,
               "usage: GCBench prepare DIR\n"
               "       GCBench run interp|aot|jit DIR [no-worker]\n"
               "       GCBench startup interp|aot DIR SPAWN_NS [no-worker]\n"
               "       GCBench workload DIR SECONDS ITERATIONS\n"
#ifdef GC_BENCH_HEAD
               "       GCBench roots DIR\n"
#endif
#ifdef GC_BENCH_INTERNAL
               "       GCBench pause DIR\n"
               "       GCBench ranges\n"
               "       GCBench dump DIR\n"
#endif
  );
  return 2;
}

} // namespace

int main(int Argc, char **Argv) {
  if (Argc < 2) {
    return usage();
  }
  const std::string_view Cmd = Argv[1];
  Mode M;
  if (Cmd == "prepare" && Argc == 3) {
    return prepare(Argv[2]);
  }
  if (Cmd == "run" && (Argc == 4 || Argc == 5) && parseMode(Argv[2], M)) {
    return run(M, Argv[3], Argc == 5);
  }
  if (Cmd == "startup" && (Argc == 5 || Argc == 6) && parseMode(Argv[2], M)) {
    return startup(M, Argv[3], std::strtoll(Argv[4], nullptr, 10), Argc == 6);
  }
  if (Cmd == "workload" && Argc == 5) {
    return workload(Argv[2], std::strtod(Argv[3], nullptr),
                    static_cast<int32_t>(std::strtol(Argv[4], nullptr, 10)));
  }
#ifdef GC_BENCH_HEAD
  if (Cmd == "roots" && Argc == 3) {
    return roots(Argv[2]);
  }
#endif
#ifdef GC_BENCH_INTERNAL
  if (Cmd == "pause" && Argc == 3) {
    return pause(Argv[2]);
  }
  if (Cmd == "ranges" && Argc == 2) {
    return ranges();
  }
  if (Cmd == "dump" && Argc == 3) {
    return dump(Argv[2]);
  }
#endif
  return usage();
}
