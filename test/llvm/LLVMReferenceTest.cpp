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

#include "../executor/segmenthelpers.h"

#include "executor/executor.h"
#include "loader/loader.h"
#include "runtime/refheap.h"
#include "validator/validator.h"
#include "vm/vm.h"
#include "llvm/compiler.h"
#include "llvm/jit.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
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
  // Test a table element whose function is gone, in both run modes.
  //
  //   1.  It traps after another module takes the slot of the function.
  //   2.  It traps after a second late failure frees the first failed module.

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

    // It traps after another module takes the slot of the function.
    {
      VM::VM VM(Conf);
      ASSERT_TRUE(VM.registerModule("shared"sv, SharedWasm));
      ASSERT_TRUE(Instantiate(VM, WriterWasm));
      ExpectRead(VM, 42U);
      for (int I = 0; I < 3; ++I) {
        ASSERT_TRUE(Instantiate(VM, PrivateWasm));
        ExpectTrap(VM);
      }
    }

    // It traps after a second late failure frees the first failed module.
    {
      VM::VM VM(Conf);
      ASSERT_TRUE(VM.registerModule("shared"sv, SharedWasm));
      ASSERT_FALSE(Instantiate(VM, LateFailWasm));
      ExpectRead(VM, 42U);
      ASSERT_FALSE(Instantiate(VM, PrivateFailWasm));
      ExpectTrap(VM);
      for (int I = 0; I < 3; ++I) {
        ASSERT_TRUE(Instantiate(VM, PrivateWasm));
        ExpectTrap(VM);
      }
    }
  }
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

} // namespace
