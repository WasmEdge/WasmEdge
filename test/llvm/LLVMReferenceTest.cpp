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
#include <cstring>
#include <iterator>
#include <memory>
#include <optional>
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
  const auto Raw = Ref.getRawData();
  std::array<uint64_t, 2> Words;
  std::memcpy(Words.data(), &Raw, sizeof(Words));
  return Words[1];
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

    // The 31-bit payload sits above a set low bit, and the upper half is zero.
    EXPECT_EQ(refWord(Jit.mk(0U)), UINT64_C(1));
    EXPECT_FALSE(Jit.mk(0U).isNull());
    EXPECT_EQ(refWord(Jit.mk(0x40000000U)), UINT64_C(0x80000001));
    EXPECT_EQ(refWord(Jit.mk(0xFFFFFFFFU)), UINT64_C(0xFFFFFFFF));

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

} // namespace
