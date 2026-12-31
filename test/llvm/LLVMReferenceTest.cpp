// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/llvm/LLVMReferenceTest.cpp --------------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Tests for references and GC objects in compiled code.
///
//===----------------------------------------------------------------------===//

#include "../common/allocfail.h"
#include "../common/gcaccess.h"
#include "../common/irdump.h"
#include "../common/subprocess.h"
#include "../executor/segmenthelpers.h"

#include "executor/executor.h"
#include "loader/loader.h"
#include "runtime/refheap.h"
#include "validator/validator.h"
#include "vm/vm.h"
#include "llvm/codegen.h"
#include "llvm/compiler.h"
#include "llvm/jit.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <regex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace std::literals;
using namespace WasmEdge;

std::shared_ptr<AST::Module> compileToJIT(const Configure &Conf,
                                          Span<const Byte> Bytes) {
  Loader::Loader LoaderEngine(Conf, &Executor::Executor::Intrinsics);
  Validator::Validator ValidatorEngine(Conf);
  auto ModOrErr = LoaderEngine.parseModule(Bytes);
  if (!ModOrErr) {
    return nullptr;
  }
  std::shared_ptr<AST::Module> Mod{std::move(*ModOrErr)};
  if (!ValidatorEngine.validate(*Mod)) {
    return nullptr;
  }
  LLVM::Compiler Compiler(Conf);
  if (!Compiler.checkConfigure()) {
    return nullptr;
  }
  auto Data = Compiler.compile(*Mod, LLVM::Compiler::Consumer::JIT);
  if (!Data) {
    return nullptr;
  }
  LLVM::JIT JIT(Conf);
  auto Exec = JIT.load(std::move(*Data));
  if (!Exec) {
    return nullptr;
  }
  if (!LoaderEngine.loadExecutable(*Mod, std::move(*Exec))) {
    return nullptr;
  }
  return Mod;
}

// Compile a module to the native library `Path` and load that library, so that
// its functions run as AOT code.
std::shared_ptr<AST::Module> compileToAOT(const Configure &Conf,
                                          Span<const Byte> Bytes,
                                          const std::filesystem::path &Path) {
  Configure Native(Conf);
  Native.getCompilerConfigure().setOutputFormat(
      CompilerConfigure::OutputFormat::Native);
  Native.getRuntimeConfigure().setRunMode(RunMode::AOT);
  Loader::Loader LoaderEngine(Native, &Executor::Executor::Intrinsics);
  Validator::Validator ValidatorEngine(Native);
  auto ModOrErr = LoaderEngine.parseModule(Bytes);
  if (!ModOrErr || !ValidatorEngine.validate(**ModOrErr)) {
    return nullptr;
  }
  LLVM::Compiler Compiler(Native);
  auto Data = Compiler.compile(**ModOrErr, LLVM::Compiler::Consumer::CodeGen);
  if (!Data) {
    return nullptr;
  }
  LLVM::CodeGen CodeGen(Native);
  if (!CodeGen.codegen(Bytes, std::move(*Data), Path)) {
    return nullptr;
  }
  auto Loaded = LoaderEngine.parseModule(Path);
  if (!Loaded || !ValidatorEngine.validate(**Loaded)) {
    return nullptr;
  }
  return std::shared_ptr<AST::Module>{std::move(*Loaded)};
}

// Parse and validate a module without compiling it, so that its functions
// run in the interpreter.
std::shared_ptr<AST::Module> loadModule(const Configure &Conf,
                                        Span<const Byte> Bytes) {
  Loader::Loader LoaderEngine(Conf);
  Validator::Validator ValidatorEngine(Conf);
  auto ModOrErr = LoaderEngine.parseModule(Bytes);
  if (!ModOrErr) {
    return nullptr;
  }
  std::shared_ptr<AST::Module> Mod{std::move(*ModOrErr)};
  if (!ValidatorEngine.validate(*Mod)) {
    return nullptr;
  }
  return Mod;
}
class SevenHost : public Runtime::HostFunction<SevenHost> {
public:
  Expect<uint32_t> body(const Runtime::CallingFrame &) { return 7U; }
};

// Counts the calls that compiled code makes to find the callee of a
// call_indirect in the runtime.
struct ModuleContextAccess : Runtime::Instance::ModuleInstance {
  using ModuleInstance::ModuleContext;
};
using ModuleContext = ModuleContextAccess::ModuleContext;

thread_local uint32_t TableGetFuncSymbolCalls = 0;
void *countTableGetFuncSymbol(const Runtime::Instance::ModuleInstance *ModInst,
                              uint32_t TableIdx, uint32_t TypeIdx, uint64_t Idx,
                              ModuleContext **CalleeCtx) {
  ++TableGetFuncSymbolCalls;
  auto *Proxy = reinterpret_cast<decltype(&countTableGetFuncSymbol)>(
      Executor::Executor::Intrinsics[static_cast<uint32_t>(
          Executable::Intrinsics::kTableGetFuncSymbol)]);
  return Proxy(ModInst, TableIdx, TypeIdx, Idx, CalleeCtx);
}

// (module
//   (func (export "mk") (param i32) (result i31ref) local.get 0 ref.i31)
//   (func (export "get_s") (param i31ref) (result i32) local.get 0 i31.get_s)
//   (func (export "get_u") (param i31ref) (result i32) local.get 0 i31.get_u)
//   (func (export "null_s") (result i32) ref.null i31 i31.get_s)
//   (func (export "eq") (param i32 i32) (result i32)
//     local.get 0 ref.i31 local.get 1 ref.i31 ref.eq))
std::array<WasmEdge::Byte, 120> I31Wasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x15, 0x04, 0x60,
    0x01, 0x7f, 0x01, 0x6c, 0x60, 0x01, 0x6c, 0x01, 0x7f, 0x60, 0x00, 0x01,
    0x7f, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x03, 0x06, 0x05, 0x00, 0x01,
    0x01, 0x02, 0x03, 0x07, 0x24, 0x05, 0x02, 0x6d, 0x6b, 0x00, 0x00, 0x05,
    0x67, 0x65, 0x74, 0x5f, 0x73, 0x00, 0x01, 0x05, 0x67, 0x65, 0x74, 0x5f,
    0x75, 0x00, 0x02, 0x06, 0x6e, 0x75, 0x6c, 0x6c, 0x5f, 0x73, 0x00, 0x03,
    0x02, 0x65, 0x71, 0x00, 0x04, 0x0a, 0x29, 0x05, 0x06, 0x00, 0x20, 0x00,
    0xfb, 0x1c, 0x0b, 0x06, 0x00, 0x20, 0x00, 0xfb, 0x1d, 0x0b, 0x06, 0x00,
    0x20, 0x00, 0xfb, 0x1e, 0x0b, 0x06, 0x00, 0xd0, 0x6c, 0xfb, 0x1d, 0x0b,
    0x0b, 0x00, 0x20, 0x00, 0xfb, 0x1c, 0x20, 0x01, 0xfb, 0x1c, 0xd3, 0x0b};

// Calls the exports of one instance of I31Wasm.
class I31Calls {
public:
  I31Calls(Executor::Executor &E, const Runtime::Instance::ModuleInstance &M)
      : Exec(E), Mod(M) {}

  RefVariant mk(uint32_t V) {
    std::vector<ValVariant> Params = {V};
    auto R = call("mk"sv, Params, {ValType(TypeCode::I32)});
    return R ? (*R)[0].first.get<RefVariant>() : RefVariant();
  }
  uint32_t get(std::string_view Name, RefVariant Ref) {
    std::vector<ValVariant> Params = {Ref};
    auto R = call(Name, Params, {ValType(TypeCode::RefNull, TypeCode::I31Ref)});
    return R ? (*R)[0].first.get<uint32_t>() : 0U;
  }
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  call(std::string_view Name, Span<const ValVariant> Params,
       std::vector<ValType> Types) {
    const auto *Func = Mod.findFuncExports(Name);
    EXPECT_NE(Func, nullptr);
    auto R = Exec.invoke(Func, Params, Types);
    return R;
  }

private:
  Executor::Executor &Exec;
  const Runtime::Instance::ModuleInstance &Mod;
};

static uint64_t refWord(const WasmEdge::RefVariant &Ref) noexcept {
  return Ref.getOffset();
}

TEST(LLVMReferenceTest, GCFieldAccess) {
  // Test the struct and array fields in compiled code.
  //
  //   1.  Compiled code reads and writes the fields.

  // (module
  //   (type $S (struct (field (mut i8)) (field (mut i32)) (field (mut i64))
  //     (field (mut f32)) (field (mut f64)) (field (mut i16))
  //     (field (mut anyref))))
  //   (type $A (array (mut i16)))
  //   (func (export "s8") (param i32) (result i32) (local $s (ref null $S))
  //     (local.set $s (struct.new_default $S))
  //     (struct.set $S 0 (local.get $s) (local.get 0))
  //     (struct.get_s $S 0 (local.get $s)))
  //   (func (export "s16u") (param i32) (result i32) (local $s (ref null $S))
  //     (local.set $s (struct.new_default $S))
  //     (struct.set $S 5 (local.get $s) (local.get 0))
  //     (struct.get_u $S 5 (local.get $s)))
  //   (func (export "s64") (param i64) (result i64) (local $s (ref null $S))
  //     (local.set $s (struct.new_default $S))
  //     (struct.set $S 2 (local.get $s) (local.get 0))
  //     (struct.get $S 2 (local.get $s)))
  //   (func (export "sf64") (param f64) (result f64) (local $s (ref null $S))
  //     (local.set $s (struct.new_default $S))
  //     (struct.set $S 4 (local.get $s) (local.get 0))
  //     (struct.get $S 4 (local.get $s)))
  //   (func (export "sref") (result i32) (local $s (ref null $S))
  //     (local.set $s (struct.new_default $S))
  //     (struct.set $S 6 (local.get $s) (ref.i31 (i32.const 9)))
  //     (i31.get_u (ref.cast (ref i31) (struct.get $S 6 (local.get $s)))))
  //   (func (export "snull") (result i32)
  //     (struct.get $S 1 (ref.null $S)))
  //   (func (export "aget") (param i32 i32) (result i32)
  //     (array.get_s $A
  //       (array.new $A (local.get 0) (i32.const 4)) (local.get 1)))
  //   (func (export "aset") (param i32 i32) (result i32)
  //     (local $a (ref null $A))
  //     (local.set $a (array.new_default $A (i32.const 4)))
  //     (array.set $A (local.get $a) (local.get 1) (local.get 0))
  //     (array.get_u $A (local.get $a) (local.get 1)))
  //   (func (export "alen") (param i32) (result i32)
  //     (array.len (array.new_default $A (local.get 0))))
  //   (func (export "anull") (result i32)
  //     (array.len (ref.null $A))))
  const std::array<WasmEdge::Byte, 346> GCFieldWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x2d, 0x07, 0x5f,
      0x07, 0x78, 0x01, 0x7f, 0x01, 0x7e, 0x01, 0x7d, 0x01, 0x7c, 0x01, 0x77,
      0x01, 0x6e, 0x01, 0x5e, 0x77, 0x01, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x60,
      0x01, 0x7e, 0x01, 0x7e, 0x60, 0x01, 0x7c, 0x01, 0x7c, 0x60, 0x00, 0x01,
      0x7f, 0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x03, 0x0b, 0x0a, 0x02, 0x02,
      0x03, 0x04, 0x05, 0x05, 0x06, 0x06, 0x02, 0x05, 0x07, 0x46, 0x0a, 0x02,
      0x73, 0x38, 0x00, 0x00, 0x04, 0x73, 0x31, 0x36, 0x75, 0x00, 0x01, 0x03,
      0x73, 0x36, 0x34, 0x00, 0x02, 0x04, 0x73, 0x66, 0x36, 0x34, 0x00, 0x03,
      0x04, 0x73, 0x72, 0x65, 0x66, 0x00, 0x04, 0x05, 0x73, 0x6e, 0x75, 0x6c,
      0x6c, 0x00, 0x05, 0x04, 0x61, 0x67, 0x65, 0x74, 0x00, 0x06, 0x04, 0x61,
      0x73, 0x65, 0x74, 0x00, 0x07, 0x04, 0x61, 0x6c, 0x65, 0x6e, 0x00, 0x08,
      0x05, 0x61, 0x6e, 0x75, 0x6c, 0x6c, 0x00, 0x09, 0x0a, 0xcb, 0x01, 0x0a,
      0x18, 0x01, 0x01, 0x63, 0x00, 0xfb, 0x01, 0x00, 0x21, 0x01, 0x20, 0x01,
      0x20, 0x00, 0xfb, 0x05, 0x00, 0x00, 0x20, 0x01, 0xfb, 0x03, 0x00, 0x00,
      0x0b, 0x18, 0x01, 0x01, 0x63, 0x00, 0xfb, 0x01, 0x00, 0x21, 0x01, 0x20,
      0x01, 0x20, 0x00, 0xfb, 0x05, 0x00, 0x05, 0x20, 0x01, 0xfb, 0x04, 0x00,
      0x05, 0x0b, 0x18, 0x01, 0x01, 0x63, 0x00, 0xfb, 0x01, 0x00, 0x21, 0x01,
      0x20, 0x01, 0x20, 0x00, 0xfb, 0x05, 0x00, 0x02, 0x20, 0x01, 0xfb, 0x02,
      0x00, 0x02, 0x0b, 0x18, 0x01, 0x01, 0x63, 0x00, 0xfb, 0x01, 0x00, 0x21,
      0x01, 0x20, 0x01, 0x20, 0x00, 0xfb, 0x05, 0x00, 0x04, 0x20, 0x01, 0xfb,
      0x02, 0x00, 0x04, 0x0b, 0x1f, 0x01, 0x01, 0x63, 0x00, 0xfb, 0x01, 0x00,
      0x21, 0x00, 0x20, 0x00, 0x41, 0x09, 0xfb, 0x1c, 0xfb, 0x05, 0x00, 0x06,
      0x20, 0x00, 0xfb, 0x02, 0x00, 0x06, 0xfb, 0x16, 0x6c, 0xfb, 0x1e, 0x0b,
      0x08, 0x00, 0xd0, 0x00, 0xfb, 0x02, 0x00, 0x01, 0x0b, 0x0e, 0x00, 0x20,
      0x00, 0x41, 0x04, 0xfb, 0x06, 0x01, 0x20, 0x01, 0xfb, 0x0c, 0x01, 0x0b,
      0x1c, 0x01, 0x01, 0x63, 0x01, 0x41, 0x04, 0xfb, 0x07, 0x01, 0x21, 0x02,
      0x20, 0x02, 0x20, 0x01, 0x20, 0x00, 0xfb, 0x0e, 0x01, 0x20, 0x02, 0x20,
      0x01, 0xfb, 0x0d, 0x01, 0x0b, 0x09, 0x00, 0x20, 0x00, 0xfb, 0x07, 0x01,
      0xfb, 0x0f, 0x0b, 0x06, 0x00, 0xd0, 0x01, 0xfb, 0x0f, 0x0b};

  Configure Conf;
  Conf.addProposal(Proposal::GC);
  auto Mod = compileToJIT(Conf, GCFieldWasm);
  ASSERT_NE(Mod, nullptr);
  Executor::Executor ExecEngine(Conf);
  Runtime::StoreManager Store;
  auto InstOrErr = ExecEngine.instantiateModule(Store, *Mod);
  ASSERT_TRUE(InstOrErr);
  auto Inst = std::move(*InstOrErr);
  auto Run = [&](std::string_view Name, std::vector<ValVariant> Params,
                 std::vector<ValType> Types) -> Expect<ValVariant> {
    const auto *Func = Inst->findFuncExports(Name);
    EXPECT_NE(Func, nullptr);
    if (Func == nullptr) {
      return Unexpect(ErrCode::Value::FuncNotFound);
    }
    EXPECT_TRUE(Func->isCompiledFunction());
    EXPECTED_TRY(auto R, ExecEngine.invoke(Func, Params, Types));
    return R[0].first;
  };
  const ValType I32(TypeCode::I32);

  auto S8 = Run("s8"sv, {0x1F0U}, {I32});
  ASSERT_TRUE(S8);
  EXPECT_EQ(S8->get<uint32_t>(), 0xFFFFFFF0U);
  auto S16 = Run("s16u"sv, {0x18765U}, {I32});
  ASSERT_TRUE(S16);
  EXPECT_EQ(S16->get<uint32_t>(), 0x8765U);
  auto S64 =
      Run("s64"sv, {UINT64_C(0x123456789ABCDEF0)}, {ValType(TypeCode::I64)});
  ASSERT_TRUE(S64);
  EXPECT_EQ(S64->get<uint64_t>(), UINT64_C(0x123456789ABCDEF0));
  auto SF64 = Run("sf64"sv, {2.5}, {ValType(TypeCode::F64)});
  ASSERT_TRUE(SF64);
  EXPECT_EQ(SF64->get<double>(), 2.5);
  auto SRef = Run("sref"sv, {}, {});
  ASSERT_TRUE(SRef);
  EXPECT_EQ(SRef->get<uint32_t>(), 9U);
  auto SNull = Run("snull"sv, {}, {});
  ASSERT_FALSE(SNull);
  EXPECT_EQ(SNull.error(), ErrCode::Value::AccessNullStruct);

  auto AGet = Run("aget"sv, {0x8001U, 3U}, {I32, I32});
  ASSERT_TRUE(AGet);
  EXPECT_EQ(AGet->get<uint32_t>(), 0xFFFF8001U);
  auto AGetOOB = Run("aget"sv, {1U, 4U}, {I32, I32});
  ASSERT_FALSE(AGetOOB);
  EXPECT_EQ(AGetOOB.error(), ErrCode::Value::ArrayOutOfBounds);
  auto ASet = Run("aset"sv, {0x1FFFFU, 2U}, {I32, I32});
  ASSERT_TRUE(ASet);
  EXPECT_EQ(ASet->get<uint32_t>(), 0xFFFFU);
  auto ASetOOB = Run("aset"sv, {1U, 0xFFFFFFFFU}, {I32, I32});
  ASSERT_FALSE(ASetOOB);
  EXPECT_EQ(ASetOOB.error(), ErrCode::Value::ArrayOutOfBounds);
  auto ALen = Run("alen"sv, {7U}, {I32});
  ASSERT_TRUE(ALen);
  EXPECT_EQ(ALen->get<uint32_t>(), 7U);
  auto ANull = Run("anull"sv, {}, {});
  ASSERT_FALSE(ANull);
  EXPECT_EQ(ANull.error(), ErrCode::Value::AccessNullArray);
}

TEST(LLVMReferenceTest, StaleDataReference) {
  // Test the stale struct and array references.
  //
  //   1.  Compiled and interpreted code agree on stale references.

  // (module
  //   (type $S (struct (field (mut i32))))
  //   (type $A (array (mut i32)))
  //   (type $B (struct (field i64) ... 12 fields))
  //   (global $s (export "s") (mut (ref null $S)) (ref.null $S))
  //   (global $a (export "a") (mut (ref null $A)) (ref.null $A))
  //   (global $b (mut (ref null $B)) (ref.null $B))
  //   (func (export "make")
  //     (global.set $s (struct.new_default $S))
  //     (global.set $a (array.new_default $A (i32.const 4))))
  //   (func (export "big") (param i64)
  //     (global.set $b (struct.new $B (local.get 0) ... 12 times)))
  //   (func (export "sget") (result i32) (struct.get $S 0 (global.get $s)))
  //   (func (export "sset") (struct.set $S 0 (global.get $s) (i32.const 5)))
  //   (func (export "alen") (result i32) (array.len (global.get $a)))
  //   (func (export "aget") (result i32)
  //     (array.get $A (global.get $a) (i32.const 0)))
  //   (func (export "aset")
  //     (array.set $A (global.get $a) (i32.const 0) (i32.const 5))))
  const std::array<WasmEdge::Byte, 244> StaleDataWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x2d, 0x06, 0x5f,
      0x01, 0x7f, 0x01, 0x5e, 0x7f, 0x01, 0x5f, 0x0c, 0x7e, 0x00, 0x7e, 0x00,
      0x7e, 0x00, 0x7e, 0x00, 0x7e, 0x00, 0x7e, 0x00, 0x7e, 0x00, 0x7e, 0x00,
      0x7e, 0x00, 0x7e, 0x00, 0x7e, 0x00, 0x7e, 0x00, 0x60, 0x00, 0x00, 0x60,
      0x01, 0x7e, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x03, 0x08, 0x07, 0x03, 0x04,
      0x05, 0x03, 0x05, 0x05, 0x03, 0x06, 0x13, 0x03, 0x63, 0x00, 0x01, 0xd0,
      0x00, 0x0b, 0x63, 0x01, 0x01, 0xd0, 0x01, 0x0b, 0x63, 0x02, 0x01, 0xd0,
      0x02, 0x0b, 0x07, 0x39, 0x09, 0x01, 0x73, 0x03, 0x00, 0x01, 0x61, 0x03,
      0x01, 0x04, 0x6d, 0x61, 0x6b, 0x65, 0x00, 0x00, 0x03, 0x62, 0x69, 0x67,
      0x00, 0x01, 0x04, 0x73, 0x67, 0x65, 0x74, 0x00, 0x02, 0x04, 0x73, 0x73,
      0x65, 0x74, 0x00, 0x03, 0x04, 0x61, 0x6c, 0x65, 0x6e, 0x00, 0x04, 0x04,
      0x61, 0x67, 0x65, 0x74, 0x00, 0x05, 0x04, 0x61, 0x73, 0x65, 0x74, 0x00,
      0x06, 0x0a, 0x61, 0x07, 0x0e, 0x00, 0xfb, 0x01, 0x00, 0x24, 0x00, 0x41,
      0x04, 0xfb, 0x07, 0x01, 0x24, 0x01, 0x0b, 0x1f, 0x00, 0x20, 0x00, 0x20,
      0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20,
      0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0x20, 0x00, 0xfb, 0x00, 0x02,
      0x24, 0x02, 0x0b, 0x08, 0x00, 0x23, 0x00, 0xfb, 0x02, 0x00, 0x00, 0x0b,
      0x0a, 0x00, 0x23, 0x00, 0x41, 0x05, 0xfb, 0x05, 0x00, 0x00, 0x0b, 0x06,
      0x00, 0x23, 0x01, 0xfb, 0x0f, 0x0b, 0x09, 0x00, 0x23, 0x01, 0x41, 0x00,
      0xfb, 0x0b, 0x01, 0x0b, 0x0b, 0x00, 0x23, 0x01, 0x41, 0x00, 0x41, 0x05,
      0xfb, 0x0e, 0x01, 0x0b};

  Configure Conf;
  Conf.addProposal(Proposal::GC);
  auto Mod = compileToJIT(Conf, StaleDataWasm);
  ASSERT_NE(Mod, nullptr);
  auto InterpMod = loadModule(Conf, StaleDataWasm);
  ASSERT_NE(InterpMod, nullptr);
  Executor::Executor ExecEngine(Conf);
  Runtime::StoreManager Store;
  auto UserOrErr = ExecEngine.instantiateModule(Store, *Mod);
  ASSERT_TRUE(UserOrErr);
  auto User = std::move(*UserOrErr);
  auto InterpUserOrErr = ExecEngine.instantiateModule(Store, *InterpMod);
  ASSERT_TRUE(InterpUserOrErr);
  auto InterpUser = std::move(*InterpUserOrErr);

  // The test owns the struct and the array, so it can free them.
  auto *Heap = Runtime::RefHeap::getGlobal();
  ASSERT_NE(Heap, nullptr);
  auto Struct = Heap->makeData(Runtime::HeapKind::Struct,
                               User->getCanonicalTypeId(0), 0, 4);
  ASSERT_TRUE(Struct);
  auto Array = Heap->makeData(Runtime::HeapKind::Array,
                              User->getCanonicalTypeId(1), 4, 16);
  ASSERT_TRUE(Array);
  for (auto *Inst : {User.get(), InterpUser.get()}) {
    Inst->findGlobalExports("s"sv)->setValue(
        RefVariant::makeStruct(Struct->Slot.getOffset()));
    Inst->findGlobalExports("a"sv)->setValue(
        RefVariant::makeArray(Array->Slot.getOffset()));
  }
  auto Run = [&](Runtime::Instance::ModuleInstance &Inst,
                 std::string_view Name) {
    const auto *Func = Inst.findFuncExports(Name);
    EXPECT_NE(Func, nullptr);
    EXPECT_EQ(Func->isCompiledFunction(), &Inst != InterpUser.get());
    return ExecEngine.invoke(Func, {}, {});
  };
  const auto Ops = {"sget"sv, "sset"sv, "alen"sv, "aget"sv, "aset"sv};
  for (const auto Name : Ops) {
    EXPECT_TRUE(Run(*User, Name)) << Name;
  }

  // A stale reference traps in both run modes, also after a new object takes
  // the slot.
  auto CheckTraps = [&]() {
    for (auto *Inst : {User.get(), InterpUser.get()}) {
      for (const auto Name : Ops) {
        auto R = Run(*Inst, Name);
        ASSERT_FALSE(R) << Name;
        EXPECT_EQ(R.error(), ErrCode::Value::MemoryOutOfBounds) << Name;
      }
    }
  };
  auto SlotOf = [](Runtime::Instance::ModuleInstance &Inst,
                   std::string_view Name) {
    return Runtime::RefHeap::getSlotOffset(
        Inst.findGlobalExports(Name)->getValue().get<RefVariant>().getOffset());
  };
  Struct->Slot.reset();
  Array->Slot.reset();
  CheckTraps();

  std::vector<std::unique_ptr<Runtime::Instance::ModuleInstance>> Reusers;
  for (uint32_t I = 0; I < 4; ++I) {
    auto ReuserOrErr = ExecEngine.instantiateModule(Store, *Mod);
    ASSERT_TRUE(ReuserOrErr);
    Reusers.push_back(std::move(*ReuserOrErr));
    ASSERT_TRUE(
        ExecEngine.invoke(Reusers.back()->findFuncExports("make"), {}, {}));
  }
  for (const auto Name : {"s"sv, "a"sv}) {
    EXPECT_TRUE(std::any_of(Reusers.begin(), Reusers.end(), [&](auto &Reuser) {
      return SlotOf(*Reuser, Name) == SlotOf(*User, Name);
    })) << Name;
  }
  CheckTraps();
  Reusers.clear();
  for (uint32_t I = 0; I < 4; ++I) {
    auto ReuserOrErr = ExecEngine.instantiateModule(Store, *Mod);
    ASSERT_TRUE(ReuserOrErr);
    Reusers.push_back(std::move(*ReuserOrErr));
    const std::vector<ValVariant> Params{UINT64_C(0x0000000400010010)};
    const std::vector<ValType> Types{ValType(TypeCode::I64)};
    ASSERT_TRUE(ExecEngine.invoke(Reusers.back()->findFuncExports("big"),
                                  Params, Types));
  }
  CheckTraps();
}

TEST(LLVMReferenceTest, RethrownExceptionKeepsReference) {
  // Test an exception that another function throws again. The caller catches it
  // with a reference that is good for one more throw_ref. Each of the functions
  // is interpreted or compiled.

  // (module
  //   (tag (export "t") (param i32))
  //   (func (export "rethrow") (param exnref) (throw_ref (local.get 0))))
  const std::array<WasmEdge::Byte, 54> LibWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x02,
      0x60, 0x01, 0x7f, 0x00, 0x60, 0x01, 0x69, 0x00, 0x03, 0x02, 0x01,
      0x01, 0x0d, 0x03, 0x01, 0x00, 0x00, 0x07, 0x0f, 0x02, 0x01, 0x74,
      0x04, 0x00, 0x07, 0x72, 0x65, 0x74, 0x68, 0x72, 0x6f, 0x77, 0x00,
      0x00, 0x0a, 0x07, 0x01, 0x05, 0x00, 0x20, 0x00, 0x0a, 0x0b};
  // (module
  //   (import "lib" "t" (tag $t (param i32)))
  //   (import "lib" "rethrow" (func $rethrow (param exnref)))
  //   (func (export "run") (result i32) (local $exn exnref)
  //     (block $value (result i32)
  //       (local.set $exn
  //         (block $again (result exnref)
  //           (try_table (catch_all_ref $again)
  //             (call $rethrow
  //               (block $first (result exnref)
  //                 (try_table (catch_all_ref $first)
  //                   (throw $t (i32.const 7)))
  //                 (unreachable))))
  //           (unreachable)))
  //       (try_table (catch $t $value) (throw_ref (local.get $exn)))
  //       (unreachable))))
  const std::array<WasmEdge::Byte, 112> UserWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x03, 0x60,
      0x01, 0x7f, 0x00, 0x60, 0x01, 0x69, 0x00, 0x60, 0x00, 0x01, 0x7f, 0x02,
      0x18, 0x02, 0x03, 0x6c, 0x69, 0x62, 0x01, 0x74, 0x04, 0x00, 0x00, 0x03,
      0x6c, 0x69, 0x62, 0x07, 0x72, 0x65, 0x74, 0x68, 0x72, 0x6f, 0x77, 0x00,
      0x01, 0x03, 0x02, 0x01, 0x02, 0x07, 0x07, 0x01, 0x03, 0x72, 0x75, 0x6e,
      0x00, 0x01, 0x0a, 0x30, 0x01, 0x2e, 0x01, 0x01, 0x69, 0x02, 0x7f, 0x02,
      0x69, 0x1f, 0x40, 0x01, 0x03, 0x00, 0x02, 0x69, 0x1f, 0x40, 0x01, 0x03,
      0x00, 0x41, 0x07, 0x08, 0x00, 0x0b, 0x00, 0x0b, 0x10, 0x00, 0x0b, 0x00,
      0x0b, 0x21, 0x00, 0x1f, 0x40, 0x01, 0x00, 0x00, 0x00, 0x20, 0x00, 0x0a,
      0x0b, 0x00, 0x0b, 0x0b};

  Configure Conf;
  for (const bool CompiledUser : {false, true}) {
    for (const bool CompiledLib : {false, true}) {
      SCOPED_TRACE(CompiledUser ? "compiled caller" : "interpreted caller");
      SCOPED_TRACE(CompiledLib ? "compiled callee" : "interpreted callee");
      const auto Lib =
          CompiledLib ? compileToJIT(Conf, LibWasm) : loadModule(Conf, LibWasm);
      const auto User = CompiledUser ? compileToJIT(Conf, UserWasm)
                                     : loadModule(Conf, UserWasm);
      ASSERT_TRUE(Lib && User);
      Executor::Executor Exec(Conf);
      Runtime::StoreManager Store;
      const auto LibInst = Exec.registerModule(Store, *Lib, "lib");
      ASSERT_TRUE(LibInst);
      const auto UserInst = Exec.instantiateModule(Store, *User);
      ASSERT_TRUE(UserInst);
      const auto Res = Exec.invoke((*UserInst)->findFuncExports("run"), {}, {});
      ASSERT_TRUE(Res);
      EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 7U);
    }
  }
}

TEST(LLVMReferenceTest, CallIndirectDecodesOffset) {
  // Test the call_indirect of compiled code.
  //
  //   1.  Compiled code decodes the heap offset inline.

  // (module
  //   (type $t (func (result i32)))
  //   (table (export "tab") 2 funcref)
  //   (elem (i32.const 0) $f)
  //   (func $f (type $t) (i32.const 42))
  //   (func (export "call") (param i32) (result i32)
  //     (call_indirect (type $t) (local.get 0))))
  const std::array<WasmEdge::Byte, 72> StaleTableWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0a, 0x02, 0x60,
      0x00, 0x01, 0x7f, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x03, 0x03, 0x02, 0x00,
      0x01, 0x04, 0x04, 0x01, 0x70, 0x00, 0x02, 0x07, 0x0e, 0x02, 0x03, 0x74,
      0x61, 0x62, 0x01, 0x00, 0x04, 0x63, 0x61, 0x6c, 0x6c, 0x00, 0x01, 0x09,
      0x07, 0x01, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x00, 0x0a, 0x0e, 0x02, 0x04,
      0x00, 0x41, 0x2a, 0x0b, 0x07, 0x00, 0x20, 0x00, 0x11, 0x00, 0x00, 0x0b};

  Executable::IntrinsicsTable Table;
  std::copy(std::begin(Executor::Executor::Intrinsics),
            std::end(Executor::Executor::Intrinsics), std::begin(Table));
  Table[static_cast<uint32_t>(Executable::Intrinsics::kTableGetFuncSymbol)] =
      reinterpret_cast<void *>(&countTableGetFuncSymbol);
  Configure Conf;
  auto Mod = compileToJIT(Conf, StaleTableWasm);
  ASSERT_NE(Mod, nullptr);
  ASSERT_TRUE(Mod->getSymbol());
  *Mod->getSymbol() = &Table;
  TableGetFuncSymbolCalls = 0;
  Executor::Executor ExecEngine(Conf);
  Runtime::StoreManager Store;
  auto InstOrErr = ExecEngine.instantiateModule(Store, *Mod);
  ASSERT_TRUE(InstOrErr);
  auto Inst = std::move(*InstOrErr);
  const auto *Call = Inst->findFuncExports("call");
  ASSERT_NE(Call, nullptr);
  ASSERT_TRUE(Call->isCompiledFunction());
  auto *Tab = Inst->findTableExports("tab");
  ASSERT_NE(Tab, nullptr);
  auto Host = Runtime::Instance::FunctionInstance::create(
      std::make_unique<SevenHost>());
  ASSERT_TRUE(Host);
  ASSERT_TRUE(Tab->setRefAddr(1, RefVariant::makeFunc(Host->get())));
  auto Run = [&](uint32_t I) -> Expect<uint32_t> {
    std::vector<ValVariant> Params = {I};
    EXPECTED_TRY(auto R, ExecEngine.invoke(
                             Call, Params,
                             std::vector<ValType>{ValType(TypeCode::I32)}));
    return R[0].first.get<uint32_t>();
  };
  auto Live = Run(0U);
  ASSERT_TRUE(Live);
  EXPECT_EQ(*Live, 42U);
  // The inline decoder finds a compiled callee of the same module.
  EXPECT_EQ(TableGetFuncSymbolCalls, 0U);
  auto HostCall = Run(1U);
  ASSERT_TRUE(HostCall);
  EXPECT_EQ(*HostCall, 7U);
  EXPECT_EQ(TableGetFuncSymbolCalls, 1U);
  Host->reset();
  // No allocation took the freed slot, so the call finds no live function.
  // A slot that a later allocation takes gives the new function instead.
  auto Stale = Run(1U);
  ASSERT_FALSE(Stale);
  EXPECT_EQ(Stale.error(), ErrCode::Value::UninitializedElement);
}

TEST(LLVMReferenceTest, Table64StoreKeepsWideOffset) {
  // Test a table.set on a table64 table in compiled code.
  //
  //   1.  The coherent store takes the offset as an i64.
  //   2.  An offset of 2^32 + 1 traps, and entry 1 keeps its value.
  //   3.  An offset of 1 clears entry 1.

  // (module
  //   (table $t (export "tab") i64 2 funcref)
  //   (elem (table $t) (i64.const 1) func $f)
  //   (func $f)
  //   (func (export "clear") (param i64)
  //     (table.set $t (local.get 0) (ref.null func)))
  //   (func (export "isnull") (param i64) (result i32)
  //     (ref.is_null (table.get $t (local.get 0)))))
  const std::array<WasmEdge::Byte, 93> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x03, 0x60,
      0x00, 0x00, 0x60, 0x01, 0x7e, 0x00, 0x60, 0x01, 0x7e, 0x01, 0x7f, 0x03,
      0x04, 0x03, 0x00, 0x01, 0x02, 0x04, 0x04, 0x01, 0x70, 0x04, 0x02, 0x07,
      0x18, 0x03, 0x03, 0x74, 0x61, 0x62, 0x01, 0x00, 0x05, 0x63, 0x6c, 0x65,
      0x61, 0x72, 0x00, 0x01, 0x06, 0x69, 0x73, 0x6e, 0x75, 0x6c, 0x6c, 0x00,
      0x02, 0x09, 0x07, 0x01, 0x00, 0x42, 0x01, 0x0b, 0x01, 0x00, 0x0a, 0x15,
      0x03, 0x02, 0x00, 0x0b, 0x08, 0x00, 0x20, 0x00, 0xd0, 0x70, 0x26, 0x00,
      0x0b, 0x07, 0x00, 0x20, 0x00, 0x25, 0x00, 0xd1, 0x0b};
  Configure Conf;
  Conf.addProposal(Proposal::Memory64);
  Conf.getCompilerConfigure().setOptimizationLevel(
      CompilerConfigure::OptimizationLevel::O0);

  // 1.
  const auto IR = compileToIR(Conf, Wasm);
  const std::regex Call(
      "x ptr\\], ptr %[-\\w.$]+, i64 0, i64 " +
      std::to_string(
          static_cast<uint32_t>(Executable::Intrinsics::kCoherentRefStore)) +
      "\\n +(%[-\\w.$]+) = load ptr, [^\\n]*\\n(?:[^\\n]*\\n){0,8}?"
      "[^\\n]*call void \\1\\(ptr [^,]+, i32 1, i32 0, i64 [^,]+, i64 0\\)");
  EXPECT_TRUE(std::regex_search(IR, Call)) << IR;

  auto Mod = compileToJIT(Conf, Wasm);
  ASSERT_NE(Mod, nullptr);
  Executor::Executor ExecEngine(Conf);
  Runtime::StoreManager Store;
  auto InstOrErr = ExecEngine.instantiateModule(Store, *Mod);
  ASSERT_TRUE(InstOrErr);
  auto Inst = std::move(*InstOrErr);
  const auto *Clear = Inst->findFuncExports("clear");
  ASSERT_NE(Clear, nullptr);
  ASSERT_TRUE(Clear->isCompiledFunction());
  const auto IsNull = [&](uint64_t Off) -> uint32_t {
    std::vector<ValVariant> Params{Off};
    auto Res = ExecEngine.invoke(Inst->findFuncExports("isnull"), Params,
                                 std::vector<ValType>{ValType(TypeCode::I64)});
    EXPECT_TRUE(Res);
    return Res ? (*Res)[0].first.get<uint32_t>() : 2U;
  };
  ASSERT_EQ(IsNull(1), 0U);

  // 2.
  std::vector<ValVariant> Params{(UINT64_C(1) << 32) + 1};
  const std::vector<ValType> Types{ValType(TypeCode::I64)};
  auto Res = ExecEngine.invoke(Clear, Params, Types);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::TableOutOfBounds);
  EXPECT_EQ(IsNull(1), 0U);

  // 3.
  Params = {UINT64_C(1)};
  EXPECT_TRUE(ExecEngine.invoke(Clear, Params, Types));
  EXPECT_EQ(IsNull(1), 1U);
}

TEST(LLVMReferenceTest, IndirectCallRacesTableSet) {
  // Test the fast path of a call_indirect while another thread sets the entry.
  // This is a best-effort race: the orders differ from run to run.
  //
  //   1.  Each call takes the fast path and runs one of the two functions that
  //       the entry can hold.
  //   2.  After the race, a call runs the function in the entry.

  // (module
  //   (type $t (func (result i32)))
  //   (table (export "tab") 1 funcref)
  //   (elem (i32.const 0) $a)
  //   (func $a (export "a") (type $t) (i32.const 42))
  //   (func $b (export "b") (type $t) (i32.const 43))
  //   (func (export "call") (result i32)
  //     (call_indirect (type $t) (i32.const 0))))
  const std::array<WasmEdge::Byte, 81> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01, 0x60,
      0x00, 0x01, 0x7f, 0x03, 0x04, 0x03, 0x00, 0x00, 0x00, 0x04, 0x04, 0x01,
      0x70, 0x00, 0x01, 0x07, 0x16, 0x04, 0x03, 0x74, 0x61, 0x62, 0x01, 0x00,
      0x01, 0x61, 0x00, 0x00, 0x01, 0x62, 0x00, 0x01, 0x04, 0x63, 0x61, 0x6c,
      0x6c, 0x00, 0x02, 0x09, 0x07, 0x01, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x00,
      0x0a, 0x13, 0x03, 0x04, 0x00, 0x41, 0x2a, 0x0b, 0x04, 0x00, 0x41, 0x2b,
      0x0b, 0x07, 0x00, 0x41, 0x00, 0x11, 0x00, 0x00, 0x0b};
  Executable::IntrinsicsTable Table;
  std::copy(std::begin(Executor::Executor::Intrinsics),
            std::end(Executor::Executor::Intrinsics), std::begin(Table));
  Table[static_cast<uint32_t>(Executable::Intrinsics::kTableGetFuncSymbol)] =
      reinterpret_cast<void *>(&countTableGetFuncSymbol);
  Configure Conf;
  auto Mod = compileToJIT(Conf, Wasm);
  ASSERT_NE(Mod, nullptr);
  ASSERT_TRUE(Mod->getSymbol());
  *Mod->getSymbol() = &Table;
  TableGetFuncSymbolCalls = 0;
  Executor::Executor ExecEngine(Conf);
  Runtime::StoreManager Store;
  auto InstOrErr = ExecEngine.instantiateModule(Store, *Mod);
  ASSERT_TRUE(InstOrErr);
  auto Inst = std::move(*InstOrErr);
  const auto *Call = Inst->findFuncExports("call");
  ASSERT_NE(Call, nullptr);
  ASSERT_TRUE(Call->isCompiledFunction());
  auto *Tab = Inst->findTableExports("tab");
  ASSERT_NE(Tab, nullptr);
  const std::array Refs{RefVariant::makeFunc(Inst->findFuncExports("a")),
                        RefVariant::makeFunc(Inst->findFuncExports("b"))};

  constexpr uint32_t Rounds = 20000;
  std::atomic<bool> Done{false};
  std::thread Setter([&] {
    for (uint32_t I = 0; !Done.load(std::memory_order_relaxed); ++I) {
      EXPECT_TRUE(Tab->setRefAddr(0, Refs[I % 2]));
    }
  });
  // 1.
  std::array<uint32_t, 2> Seen{};
  for (uint32_t I = 0; I < Rounds; ++I) {
    auto Res = ExecEngine.invoke(Call, {}, {});
    if (!Res) {
      ADD_FAILURE() << Res.error();
      break;
    }
    const auto Value = (*Res)[0].first.get<uint32_t>();
    if (Value != 42U && Value != 43U) {
      ADD_FAILURE() << Value;
      break;
    }
    ++Seen[Value - 42U];
  }
  Done.store(true, std::memory_order_relaxed);
  Setter.join();
  EXPECT_EQ(Seen[0] + Seen[1], Rounds);
  EXPECT_EQ(TableGetFuncSymbolCalls, 0U);

  // 2.
  for (uint32_t I = 0; I < 2; ++I) {
    ASSERT_TRUE(Tab->setRefAddr(0, Refs[I]));
    auto Res = ExecEngine.invoke(Call, {}, {});
    ASSERT_TRUE(Res);
    EXPECT_EQ((*Res)[0].first.get<uint32_t>(), 42U + I);
  }
}

TEST(LLVMReferenceTest, I31Encoding) {
  // Test the i31 references of compiled code.
  //
  //   1.  Compiled code keeps the payload above a tag bit.
  //   2.  Compiled and interpreted code read the same values.

  // Compiled code keeps the payload above a tag bit.
  {
    Configure Conf;
    Conf.addProposal(Proposal::GC);
    auto Mod = compileToJIT(Conf, I31Wasm);
    ASSERT_NE(Mod, nullptr);
    Executor::Executor ExecEngine(Conf);
    Runtime::StoreManager Store;
    auto InstOrErr = ExecEngine.registerModule(Store, *Mod, "jit");
    ASSERT_TRUE(InstOrErr);
    auto Inst = std::move(*InstOrErr);
    const auto *MkFn = Inst->findFuncExports("mk");
    ASSERT_NE(MkFn, nullptr);
    ASSERT_TRUE(MkFn->isCompiledFunction());
    I31Calls Jit(ExecEngine, *Inst);

    // The 31-bit payload sits above a set low bit.
    EXPECT_EQ(refWord(Jit.mk(0U)), UINT32_C(1));
    EXPECT_FALSE(Jit.mk(0U).isNull());
    EXPECT_EQ(refWord(Jit.mk(0x40000000U)), UINT32_C(0x80000001));
    EXPECT_EQ(refWord(Jit.mk(0xFFFFFFFFU)), UINT32_C(0xFFFFFFFF));

    EXPECT_EQ(Jit.get("get_s"sv, Jit.mk(0x40000000U)), 0xC0000000U);
    EXPECT_EQ(Jit.get("get_u"sv, Jit.mk(0x40000000U)), 0x40000000U);
    EXPECT_EQ(Jit.get("get_s"sv, Jit.mk(0x3FFFFFFFU)), 0x3FFFFFFFU);
    EXPECT_EQ(Jit.get("get_u"sv, Jit.mk(0xFFFFFFFFU)), 0x7FFFFFFFU);

    auto Null = Jit.call("null_s"sv, {}, {});
    ASSERT_FALSE(Null);
    EXPECT_EQ(Null.error(), ErrCode::Value::AccessNullI31);

    std::vector<ValVariant> EqParams = {5U, 0x80000005U};
    auto Eq = Jit.call("eq"sv, EqParams,
                       {ValType(TypeCode::I32), ValType(TypeCode::I32)});
    ASSERT_TRUE(Eq);
    EXPECT_EQ((*Eq)[0].first.get<uint32_t>(), 1U);
  }

  // Compiled and interpreted code read the same values.
  {
    Configure Conf;
    Conf.addProposal(Proposal::GC);
    auto JitMod = compileToJIT(Conf, I31Wasm);
    ASSERT_NE(JitMod, nullptr);
    auto InterpMod = loadModule(Conf, I31Wasm);
    ASSERT_NE(InterpMod, nullptr);
    Executor::Executor ExecEngine(Conf);
    Runtime::StoreManager Store;
    auto JitInstOrErr = ExecEngine.registerModule(Store, *JitMod, "jit");
    ASSERT_TRUE(JitInstOrErr);
    auto JitInst = std::move(*JitInstOrErr);
    auto InterpInstOrErr =
        ExecEngine.registerModule(Store, *InterpMod, "interp");
    ASSERT_TRUE(InterpInstOrErr);
    auto InterpInst = std::move(*InterpInstOrErr);
    ASSERT_TRUE(JitInst->findFuncExports("mk")->isCompiledFunction());
    ASSERT_FALSE(InterpInst->findFuncExports("mk")->isCompiledFunction());
    I31Calls Jit(ExecEngine, *JitInst);
    I31Calls Interp(ExecEngine, *InterpInst);

    constexpr uint32_t V = 0x40000000U;
    EXPECT_EQ(Interp.get("get_s"sv, Jit.mk(V)), 0xC0000000U);
    EXPECT_EQ(Interp.get("get_u"sv, Jit.mk(V)), 0x40000000U);
    EXPECT_EQ(Jit.get("get_s"sv, Interp.mk(V)), 0xC0000000U);
    EXPECT_EQ(Jit.get("get_u"sv, Interp.mk(V)), 0x40000000U);
  }
}

TEST(LLVMReferenceTest, StaleTableElement) {
  // Test a table element whose module is released, in both run modes. The table
  // is in another module, so the module of the function escaped.
  //
  //   1.  It keeps its function after the VM replaces the module.
  //   2.  It keeps its function after a second late failure releases the first
  //       failed module.
  //   3.  It traps after a plain delete of the module, also after another
  //       module takes the slot of the function.

  // (module
  //   (type $t (func (result i32)))
  //   (table (export "tab") 1 funcref)
  //   (func (export "read") (result i32)
  //     (call_indirect (type $t) (i32.const 0))))
  const std::array<WasmEdge::Byte, 52> SharedWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01,
      0x60, 0x00, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x04, 0x04, 0x01,
      0x70, 0x00, 0x01, 0x07, 0x0e, 0x02, 0x03, 0x74, 0x61, 0x62, 0x01,
      0x00, 0x04, 0x72, 0x65, 0x61, 0x64, 0x00, 0x00, 0x0a, 0x09, 0x01,
      0x07, 0x00, 0x41, 0x00, 0x11, 0x00, 0x00, 0x0b};
  // (module
  //   (type $t (func (result i32)))
  //   (import "shared" "tab" (table 1 funcref))
  //   (func $f (type $t) (i32.const 42))
  //   (elem (i32.const 0) func $f))
  const std::array<WasmEdge::Byte, 54> WriterWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01,
      0x60, 0x00, 0x01, 0x7f, 0x02, 0x10, 0x01, 0x06, 0x73, 0x68, 0x61,
      0x72, 0x65, 0x64, 0x03, 0x74, 0x61, 0x62, 0x01, 0x70, 0x00, 0x01,
      0x03, 0x02, 0x01, 0x00, 0x09, 0x07, 0x01, 0x00, 0x41, 0x00, 0x0b,
      0x01, 0x00, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x41, 0x2a, 0x0b};
  // (module
  //   (type $t (func (result i32)))
  //   (import "shared" "tab" (table 1 funcref))
  //   (func $f (type $t) (i32.const 42))
  //   (elem (i32.const 0) func $f)
  //   (func $start (unreachable))
  //   (start $start))
  const std::array<WasmEdge::Byte, 65> LateFailWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02,
      0x60, 0x00, 0x01, 0x7f, 0x60, 0x00, 0x00, 0x02, 0x10, 0x01, 0x06,
      0x73, 0x68, 0x61, 0x72, 0x65, 0x64, 0x03, 0x74, 0x61, 0x62, 0x01,
      0x70, 0x00, 0x01, 0x03, 0x03, 0x02, 0x00, 0x01, 0x08, 0x01, 0x01,
      0x09, 0x07, 0x01, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x00, 0x0a, 0x0a,
      0x02, 0x04, 0x00, 0x41, 0x2a, 0x0b, 0x03, 0x00, 0x00, 0x0b};
  // (module
  //   (type $t (func (result i32)))
  //   (func $private (type $t) (i32.const 7)))
  const std::array<WasmEdge::Byte, 27> PrivateWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01,
      0x05, 0x01, 0x60, 0x00, 0x01, 0x7f, 0x03, 0x02, 0x01,
      0x00, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x41, 0x07, 0x0b};
  // (module
  //   (type $t (func (result i32)))
  //   (func $private (type $t) (i32.const 7))
  //   (func $start (unreachable))
  //   (start $start))
  const std::array<WasmEdge::Byte, 38> PrivateFailWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08,
      0x02, 0x60, 0x00, 0x01, 0x7f, 0x60, 0x00, 0x00, 0x03, 0x03,
      0x02, 0x00, 0x01, 0x08, 0x01, 0x01, 0x0a, 0x0a, 0x02, 0x04,
      0x00, 0x41, 0x07, 0x0b, 0x03, 0x00, 0x00, 0x0b};

  Subprocess::runWithPendingModules([&] {
    for (const auto Mode : {RunMode::Interpreter, RunMode::JIT}) {
      SCOPED_TRACE(static_cast<uint32_t>(Mode));
      Configure Conf;
      Conf.getRuntimeConfigure().setRunMode(Mode);
      auto Instantiate = [](VM::VM &VM, Span<const Byte> Wasm) {
        EXPECT_TRUE(VM.loadWasm(Wasm));
        EXPECT_TRUE(VM.validate());
        return static_cast<bool>(VM.instantiate());
      };
      auto ExpectRead = [](VM::VM &VM, uint32_t Value) {
        auto R = VM.execute("shared"sv, "read"sv);
        ASSERT_TRUE(R);
        EXPECT_EQ((*R)[0].first.get<uint32_t>(), Value);
      };
      auto ExpectTrap = [](VM::VM &VM) {
        auto R = VM.execute("shared"sv, "read"sv);
        ASSERT_FALSE(R);
        EXPECT_EQ(R.error(), ErrCode::Value::UninitializedElement);
      };

      // It keeps its function after the VM replaces the module.
      {
        VM::VM VM(Conf);
        ASSERT_TRUE(VM.registerModule("shared"sv, SharedWasm));
        ASSERT_TRUE(Instantiate(VM, WriterWasm));
        ExpectRead(VM, 42U);
        for (int I = 0; I < 3; ++I) {
          ASSERT_TRUE(Instantiate(VM, PrivateWasm));
          ExpectRead(VM, 42U);
        }
      }

      // It keeps its function after a second late failure.
      {
        VM::VM VM(Conf);
        ASSERT_TRUE(VM.registerModule("shared"sv, SharedWasm));
        ASSERT_FALSE(Instantiate(VM, LateFailWasm));
        ExpectRead(VM, 42U);
        ASSERT_FALSE(Instantiate(VM, PrivateFailWasm));
        ExpectRead(VM, 42U);
        for (int I = 0; I < 3; ++I) {
          ASSERT_TRUE(Instantiate(VM, PrivateWasm));
          ExpectRead(VM, 42U);
        }
      }

      // It traps after a plain delete of the module.
      {
        std::shared_ptr<AST::Module> Mod;
        if (Mode == RunMode::JIT) {
          Mod = compileToJIT(Conf, WriterWasm);
        } else {
          auto Parsed = Loader::Loader(Conf).parseModule(WriterWasm);
          ASSERT_TRUE(Parsed);
          ASSERT_TRUE(Validator::Validator(Conf).validate(**Parsed));
          Mod = std::move(*Parsed);
        }
        ASSERT_NE(Mod, nullptr);
        VM::VM VM(Conf);
        ASSERT_TRUE(VM.registerModule("shared"sv, SharedWasm));
        auto Writer =
            VM.getExecutor().instantiateModule(VM.getStoreManager(), *Mod);
        ASSERT_TRUE(Writer);
        ExpectRead(VM, 42U);
        Writer->reset();
        ExpectTrap(VM);
        for (int I = 0; I < 3; ++I) {
          ASSERT_TRUE(Instantiate(VM, PrivateWasm));
          ExpectTrap(VM);
        }
      }
    }
  });
}

TEST(LLVMReferenceTest, DroppedSegmentZeroLength) {
  const auto Mod = compileToJIT(Configure(), SegmentTest::kWasm);
  ASSERT_NE(Mod, nullptr);
  SegmentTest::testDroppedSegmentZeroLength(*Mod);
}

TEST(LLVMReferenceTest, SegmentTrapBeforeAllocation) {
  const auto Mod = compileToJIT(Configure(), SegmentTest::kWasm);
  ASSERT_NE(Mod, nullptr);
  SegmentTest::testSegmentTrapBeforeAllocation(*Mod);
}

TEST(LLVMReferenceTest, SegmentReadersRaceDrop) {
  const auto Mod = compileToJIT(Configure(), SegmentTest::kWasm);
  ASSERT_NE(Mod, nullptr);
  SegmentTest::testSegmentReadersRaceDrop(*Mod);
}

TEST(LLVMReferenceTest, SegmentDropDuringAllocation) {
  const auto Mod = compileToJIT(Configure(), SegmentTest::kWasm);
  ASSERT_NE(Mod, nullptr);
  SegmentTest::testSegmentDropDuringAllocation(*Mod);
}

// (module
//   (type $s (struct (field i32)))
//   (tag (export "e") (param i32 (ref null $s) i64 (ref null $s))))
const std::array<WasmEdge::Byte, 36> TagLibWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0e, 0x02, 0x5f,
    0x01, 0x7f, 0x00, 0x60, 0x04, 0x7f, 0x63, 0x00, 0x7e, 0x63, 0x00, 0x00,
    0x0d, 0x03, 0x01, 0x00, 0x01, 0x07, 0x05, 0x01, 0x01, 0x65, 0x04, 0x00};

// (module
//   (type $s (struct (field i32)))
//   (import "lib" "e" (tag $e (param i32 (ref null $s) i64 (ref null $s))))
//   (import "host" "seen" (func $seen (param structref structref)))
//   (import "host" "exn" (func $exn (param exnref)))
//   (tag $t (param i32))
//   (func $throw (param i32)
//     (throw $e (local.get 0) (struct.new $s (i32.const 11)) (i64.const 7)
//       (struct.new $s (i32.const 22))))
//   (func $sum (param $a i32) (param $s1 (ref null $s)) (param $b i64)
//     (param $s2 (ref null $s)) (result i32)
//     (call $seen (local.get $s1) (local.get $s2))
//     (i32.add (i32.add (local.get $a) (i32.wrap_i64 (local.get $b)))
//       (i32.add (struct.get $s 0 (local.get $s1))
//         (struct.get $s 0 (local.get $s2)))))
//   (func (export "typed") (result i32)
//     (block $h (result i32 (ref null $s) i64 (ref null $s))
//       (try_table (catch $e $h) (call $throw (i32.const 3)))
//       (unreachable))
//     (call $sum))
//   (func (export "all") (result i32) (local $x exnref)
//     (block $h (result exnref)
//       (try_table (catch_all_ref $h) (call $throw (i32.const 4)))
//       (unreachable))
//     (local.set $x)
//     (call $exn (local.get $x))
//     (block $h2 (result i32 (ref null $s) i64 (ref null $s))
//       (try_table (catch $e $h2) (throw_ref (local.get $x)))
//       (unreachable))
//     (call $sum))
//   (func (export "rethrow") (result i32) (local $x exnref)
//     (block $o (result i32 exnref)
//       (try_table (catch_ref $t $o)
//         (block $i (result i32 exnref)
//           (try_table (catch_ref $t $i) (throw $t (i32.const 5)))
//           (unreachable))
//         (local.set $x) (drop)
//         (call $exn (local.get $x))
//         (throw_ref (local.get $x)))
//       (unreachable))
//     (call $exn))
//   (func (export "failed") (result i32)
//     (block $o
//       (try_table (catch_all $o)
//         (block $i (result i32 exnref)
//           (try_table (catch_ref $t $i) (throw $t (i32.const 5)))
//           (unreachable))
//         (drop) (return)))
//     (i32.const 99)))
const std::array<WasmEdge::Byte, 338> CatchWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x37, 0x09, 0x5f,
    0x01, 0x7f, 0x00, 0x60, 0x04, 0x7f, 0x63, 0x00, 0x7e, 0x63, 0x00, 0x00,
    0x60, 0x02, 0x6b, 0x6b, 0x00, 0x60, 0x01, 0x69, 0x00, 0x60, 0x01, 0x7f,
    0x00, 0x60, 0x04, 0x7f, 0x63, 0x00, 0x7e, 0x63, 0x00, 0x01, 0x7f, 0x60,
    0x00, 0x01, 0x7f, 0x60, 0x00, 0x04, 0x7f, 0x63, 0x00, 0x7e, 0x63, 0x00,
    0x60, 0x00, 0x02, 0x7f, 0x69, 0x02, 0x21, 0x03, 0x03, 0x6c, 0x69, 0x62,
    0x01, 0x65, 0x04, 0x00, 0x01, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x04, 0x73,
    0x65, 0x65, 0x6e, 0x00, 0x02, 0x04, 0x68, 0x6f, 0x73, 0x74, 0x03, 0x65,
    0x78, 0x6e, 0x00, 0x03, 0x03, 0x07, 0x06, 0x04, 0x05, 0x06, 0x06, 0x06,
    0x06, 0x0d, 0x03, 0x01, 0x00, 0x04, 0x07, 0x22, 0x04, 0x05, 0x74, 0x79,
    0x70, 0x65, 0x64, 0x00, 0x04, 0x03, 0x61, 0x6c, 0x6c, 0x00, 0x05, 0x07,
    0x72, 0x65, 0x74, 0x68, 0x72, 0x6f, 0x77, 0x00, 0x06, 0x06, 0x66, 0x61,
    0x69, 0x6c, 0x65, 0x64, 0x00, 0x07, 0x0a, 0xb9, 0x01, 0x06, 0x12, 0x00,
    0x20, 0x00, 0x41, 0x0b, 0xfb, 0x00, 0x00, 0x42, 0x07, 0x41, 0x16, 0xfb,
    0x00, 0x00, 0x08, 0x00, 0x0b, 0x1c, 0x00, 0x20, 0x01, 0x20, 0x03, 0x10,
    0x00, 0x20, 0x00, 0x20, 0x02, 0xa7, 0x6a, 0x20, 0x01, 0xfb, 0x02, 0x00,
    0x00, 0x20, 0x03, 0xfb, 0x02, 0x00, 0x00, 0x6a, 0x6a, 0x0b, 0x13, 0x00,
    0x02, 0x07, 0x1f, 0x40, 0x01, 0x00, 0x00, 0x00, 0x41, 0x03, 0x10, 0x02,
    0x0b, 0x00, 0x0b, 0x10, 0x03, 0x0b, 0x28, 0x01, 0x01, 0x69, 0x02, 0x69,
    0x1f, 0x40, 0x01, 0x03, 0x00, 0x41, 0x04, 0x10, 0x02, 0x0b, 0x00, 0x0b,
    0x21, 0x00, 0x20, 0x00, 0x10, 0x01, 0x02, 0x07, 0x1f, 0x40, 0x01, 0x00,
    0x00, 0x00, 0x20, 0x00, 0x0a, 0x0b, 0x00, 0x0b, 0x10, 0x03, 0x0b, 0x2a,
    0x01, 0x01, 0x69, 0x02, 0x08, 0x1f, 0x40, 0x01, 0x01, 0x01, 0x00, 0x02,
    0x08, 0x1f, 0x40, 0x01, 0x01, 0x01, 0x00, 0x41, 0x05, 0x08, 0x01, 0x0b,
    0x00, 0x0b, 0x21, 0x00, 0x1a, 0x20, 0x00, 0x10, 0x01, 0x20, 0x00, 0x0a,
    0x0b, 0x00, 0x0b, 0x10, 0x01, 0x0b, 0x1f, 0x00, 0x02, 0x40, 0x1f, 0x40,
    0x01, 0x02, 0x00, 0x02, 0x08, 0x1f, 0x40, 0x01, 0x01, 0x01, 0x00, 0x41,
    0x05, 0x08, 0x01, 0x0b, 0x00, 0x0b, 0x1a, 0x0f, 0x0b, 0x0b, 0x41, 0xe3,
    0x00, 0x0b};

// Host function that gives its arguments to a function of the test.
class ArgsHost : public Runtime::HostFunctionBase {
public:
  ArgsHost(std::vector<ValType> Params,
           std::function<void(Span<const ValVariant>)> F)
      : HostFunctionBase(0), Func(std::move(F)) {
    DefType.getCompositeType().getFuncType().getParamTypes() =
        std::move(Params);
  }
  Expect<void> run(const Runtime::CallingFrame &, Span<const ValVariant> Args,
                   Span<ValVariant>) override {
    Func(Args);
    return {};
  }

private:
  std::function<void(Span<const ValVariant>)> Func;
};

GC::Controller &getController() {
  return *Runtime::RefHeap::getGlobal()->getController();
}

// What the test does around each call of the runtime function that starts a
// catch clause of compiled code.
struct CatchCut {
  // Allocations that the call can make before one fails, by the number of the
  // call, or a negative number.
  std::vector<int64_t> Allowed;
  // Allocations that were left when the call returned, by the number of the
  // call.
  std::vector<int64_t> Left;
  // Run a cycle after the call wrote the caught values.
  bool Collect = false;
};
thread_local CatchCut Cut;

void catchPopAtCut(const Runtime::Instance::ModuleInstance *ModInst,
                   ValVariant *Out, uint32_t PopPayload, uint32_t NeedRef,
                   uint64_t *RefBuffer) {
  auto *Proxy = reinterpret_cast<decltype(&catchPopAtCut)>(
      Executor::Executor::Intrinsics[static_cast<uint32_t>(
          Executable::Intrinsics::kCatchPop)]);
  const size_t Call = Cut.Left.size();
  AllocFail::Allowed = Call < Cut.Allowed.size() ? Cut.Allowed[Call] : -1;
  Proxy(ModInst, Out, PopPayload, NeedRef, RefBuffer);
  Cut.Left.push_back(std::exchange(AllocFail::Allowed, -1));
  if (Cut.Collect) {
    EXPECT_TRUE(GCAccess::runCycle(getController()));
  }
}

// An executor with a compiled instance of `CatchWasm`, whose catch clauses
// start at the cut. The instance is JIT code, or AOT code in the native
// library `Native` if it is given.
class CatchRunner {
public:
  explicit CatchRunner(const std::filesystem::path *Native = nullptr) {
    std::copy(std::begin(Executor::Executor::Intrinsics),
              std::end(Executor::Executor::Intrinsics), std::begin(Table));
    Table[static_cast<uint32_t>(Executable::Intrinsics::kCatchPop)] =
        reinterpret_cast<void *>(&catchPopAtCut);
    Configure Conf;
    Lib = loadModule(Conf, TagLibWasm);
    Mod = Native ? compileToAOT(Conf, CatchWasm, *Native)
                 : compileToJIT(Conf, CatchWasm);
    EXPECT_NE(Lib, nullptr);
    EXPECT_NE(Mod, nullptr);
    *Mod->getSymbol() = &Table;
    const ValType StructRef(TypeCode::RefNull, TypeCode::StructRef);
    Host.addHostFunc("seen", std::make_unique<ArgsHost>(
                                 std::vector<ValType>{StructRef, StructRef},
                                 [this](Span<const ValVariant> Args) {
                                   for (const auto &Arg : Args) {
                                     const auto Ref = Arg.get<RefVariant>();
                                     Seen.push_back(Ref.getOffset());
                                     EXPECT_TRUE(isLive(Ref.getOffset()));
                                   }
                                 }));
    Host.addHostFunc(
        "exn",
        std::make_unique<ArgsHost>(
            std::vector<ValType>{ValType(TypeCode::RefNull, TypeCode::ExnRef)},
            [this](Span<const ValVariant> Args) {
              Exns.push_back(Args[0].get<RefVariant>().getOffset());
            }));
    EXPECT_TRUE(Ex.registerModule(Store, Host));
    LibInst = *Ex.registerModule(Store, *Lib, "lib");
    Inst = *Ex.instantiateModule(Store, *Mod);
  }
  ~CatchRunner() { Cut = CatchCut(); }

  Expect<uint32_t> run(std::string_view Name) {
    const auto *Func = Inst->findFuncExports(Name);
    EXPECT_TRUE(Func->isCompiledFunction());
    EXPECTED_TRY(auto Res, Ex.invoke(Func, {}, {}));
    return Res[0].first.get<uint32_t>();
  }
  static bool isLive(uint64_t Word) {
    return Runtime::RefHeap::getGlobal()->isLiveObject(Word);
  }
  void dropInstance() { Inst.reset(); }

  std::vector<uint64_t> Seen, Exns;

private:
  Executable::IntrinsicsTable Table;
  Executor::Executor Ex{Configure()};
  Runtime::StoreManager Store;
  std::shared_ptr<AST::Module> Lib, Mod;
  Runtime::Instance::ModuleInstance Host{"host"};
  std::unique_ptr<Runtime::Instance::ModuleInstance> LibInst, Inst;
};

TEST(LLVMReferenceTest, CompiledRethrowKeepsIdentity) {
  // Test a compiled catch_ref, a throw_ref of its exception, and an outer
  // catch_ref of the same exception, with a cycle after each catch.
  //
  //   1.  The first catch makes a new exception. The outer catch gets the same
  //       exception, and a host function sees the same offset both times.
  //   2.  The outer catch allocates nothing.
  CatchRunner R;
  Cut.Allowed = {-1, 0};
  Cut.Collect = true;
  const auto Res = R.run("rethrow");
  Cut.Collect = false;
  ASSERT_TRUE(Res);
  EXPECT_EQ(*Res, 5U);

  // 1.
  ASSERT_EQ(R.Exns.size(), 2U);
  EXPECT_NE(R.Exns[0], 0U);
  EXPECT_EQ(R.Exns[1], R.Exns[0]);
  EXPECT_NE(RefVariant::makeException(R.Exns[0]).getExceptionInst(), nullptr);

  // 2.
  EXPECT_EQ(Cut.Left, (std::vector<int64_t>{-1, 0}));
}

TEST(LLVMReferenceTest, AOTRethrowKeepsIdentity) {
  // Test the compiled catches of a native library, as in
  // CompiledRethrowKeepsIdentity.
  //
  //   1.  Each catch runs the runtime function that starts it, from AOT code.
  //   2.  The outer catch gets the same exception as the first one.
  const auto Path = std::filesystem::temp_directory_path() /
                    ("LLVMReferenceTest-catch"s + WASMEDGE_LIB_EXTENSION);
  {
    CatchRunner R(&Path);
    Cut.Allowed = {-1, 0};
    Cut.Collect = true;
    const auto Res = R.run("rethrow");
    Cut.Collect = false;
    ASSERT_TRUE(Res);
    EXPECT_EQ(*Res, 5U);

    // 1.
    EXPECT_EQ(Cut.Left, (std::vector<int64_t>{-1, 0}));

    // 2.
    ASSERT_EQ(R.Exns.size(), 2U);
    EXPECT_NE(R.Exns[0], 0U);
    EXPECT_EQ(R.Exns[1], R.Exns[0]);
  }
  std::error_code EC;
  std::filesystem::remove(Path, EC);
}

TEST(LLVMReferenceTest, CatchUnderAllocationFailure) {
  // Test the references of a compiled catch at a cycle after the runtime wrote
  // them, and with each allocation of the catch failing in turn.
  //
  //   1.  A typed catch of a mixed numeric and reference payload. The payload
  //       survives the cycle, and is freed after the call.
  //   2.  A catch_all_ref of an exception of an imported tag, and a typed
  //       catch of a throw_ref of it. The exception keeps its payload until
  //       its module is deleted.
  //   3.  Each failed allocation of the exception traps, and the run after the
  //       last failure gives the same values.
#if WASMEDGE_TEST_HAS_ALLOC_FAIL
  // 1.
  {
    CatchRunner R;
    Cut.Collect = true;
    const auto Res = R.run("typed");
    ASSERT_TRUE(Res);
    EXPECT_EQ(*Res, 3U + 7U + 11U + 22U);
    ASSERT_EQ(R.Seen.size(), 2U);
    Cut.Collect = false;
    EXPECT_TRUE(GCAccess::runCycle(getController()));
    EXPECT_FALSE(R.isLive(R.Seen[0]));
    EXPECT_FALSE(R.isLive(R.Seen[1]));
  }

  // 2.
  {
    CatchRunner R;
    Cut.Collect = true;
    const auto Res = R.run("all");
    ASSERT_TRUE(Res);
    EXPECT_EQ(*Res, 4U + 7U + 11U + 22U);
    ASSERT_EQ(R.Exns.size(), 1U);
    EXPECT_NE(R.Exns[0], 0U);
    ASSERT_EQ(R.Seen.size(), 2U);
    Cut.Collect = false;
    EXPECT_TRUE(GCAccess::runCycle(getController()));
    EXPECT_TRUE(R.isLive(R.Seen[0]));
    EXPECT_TRUE(R.isLive(R.Seen[1]));
    R.dropInstance();
    EXPECT_TRUE(GCAccess::runCycle(getController()));
    EXPECT_FALSE(R.isLive(R.Seen[0]));
    EXPECT_FALSE(R.isLive(R.Seen[1]));
  }

  // 3.
  {
    CatchRunner R;
    Cut.Collect = true;
    std::set<ErrCode::Value> Errors;
    Expect<uint32_t> Res;
    for (int64_t Allowed = 0;; ++Allowed) {
      Cut.Allowed = {Allowed};
      Cut.Left.clear();
      R.Seen.clear();
      Res = R.run("all");
      if (Res) {
        break;
      }
      Errors.insert(Res.error().getEnum());
      EXPECT_TRUE(R.Seen.empty());
    }
    EXPECT_EQ(Errors, (std::set{ErrCode::Value::RefHeapFull,
                                ErrCode::Value::AllocationFailed}));
    EXPECT_EQ(*Res, 4U + 7U + 11U + 22U);
    ASSERT_EQ(R.Seen.size(), 2U);
    EXPECT_TRUE(R.isLive(R.Seen[0]));
    EXPECT_TRUE(R.isLive(R.Seen[1]));
  }
#else
  GTEST_SKIP() << "the sanitizer replaces operator new";
#endif
}

TEST(LLVMReferenceTest, FailedCatchIsATrap) {
  // Test a compiled catch_ref whose exception cannot be allocated.
  //
  //   1.  It traps with the error of the allocation, and the outer catch_all
  //       does not catch it.
  //   2.  No exception is pending after the trap, so the next call runs.
#if WASMEDGE_TEST_HAS_ALLOC_FAIL
  CatchRunner R;
  // 1.
  Cut.Allowed = {0};
  const auto Failed = R.run("failed");
  ASSERT_FALSE(Failed);
  EXPECT_EQ(Failed.error(), ErrCode::Value::RefHeapFull);

  // 2.
  Cut.Allowed.clear();
  const auto Res = R.run("failed");
  ASSERT_TRUE(Res);
  EXPECT_EQ(*Res, 5U);
#else
  GTEST_SKIP() << "the sanitizer replaces operator new";
#endif
}

} // namespace
