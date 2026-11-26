// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/executor/ExecutorTest.cpp - Wasm test suites --------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains tests of Wasm test suites extracted by wast2json.
/// Test Suites: https://github.com/WebAssembly/spec/tree/master/test/core
/// wast2json: https://webassembly.github.io/wabt/doc/wast2json.1.html
/// The WastCoreTest suite runs the same tests directly from the .wast files.
///
//===----------------------------------------------------------------------===//

#include "common/filesystem.h"
#include "common/spdlog.h"
#include "executor/coredump.h"
#include "executor/restore.h"
#include "loader/loader.h"
#include "loader/serialize.h"
#include "runtime/matcher.h"
#include "runtime/refheap.h"
#include "runtime/typetable.h"
#include "validator/validator.h"
#include "vm/component_vm.h"
#include "vm/vm.h"

#include "../spec/hostfunc.h"
#include "../spec/spectest.h"
#include "../spec/vmcallback.h"

#include <gtest/gtest-spi.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace std::literals;
using namespace WasmEdge;
static SpecTest T(u8path("../spec/testSuites"sv));

// Set the callbacks of the spec test S for a VM with the configuration
// ConfRef. The JSON suite and the WAST suite share these callbacks. The
// configuration must live until the run ends.
void setVMCallbacks(SpecTest &S, const WasmEdge::Configure &ConfRef) {
  // Define context structure
  struct TestContext {
    WasmEdge::SpecTestModule SpecTestMod;
    WasmEdge::VM::VM VM;
    // A component-model unit runs on the component VM, over a core executor
    // of its own.
    WasmEdge::VM::ComponentVM CompVM;
    // An anonymous component takes a name of the context in the store. These
    // are the name of the latest one and the count of the names.
    std::string ActiveCompName;
    uint32_t ActiveCompCount = 0;
    // The name in the store of the component instance that an action calls.
    const std::string &getCompName(const std::string &ModName) const {
      return ModName.empty() ? ActiveCompName : ModName;
    }
    TestContext(const WasmEdge::Configure &C) : VM(C), CompVM(C) {
      VM.registerModule(SpecTestMod);
    }
  };

  S.onInit = [&ConfRef](SpecTest::ContextHandle Parent,
                        const std::vector<std::pair<std::string, std::string>>
                            &SharedModules) -> SpecTest::ContextHandle {
    // Always create VM with own Store to avoid module name conflicts
    // from built-in host modules being re-registered in a shared Store.
    auto *Ctx = new TestContext(ConfRef);
    if (Parent != nullptr) {
      SpecTestVM::shareModules(Ctx->VM, static_cast<TestContext *>(Parent)->VM,
                               SharedModules);
    }
    return Ctx;
  };

  S.onFini = [](SpecTest::ContextHandle Ctx) {
    delete static_cast<TestContext *>(Ctx);
  };

  S.onParse = [](SpecTest::ContextHandle, std::string_view Source,
                 Wast::ModuleType Type, const WasmEdge::Configure &Conf) {
    return SpecTestVM::parse(Source, Type, Conf);
  };

  S.onValidate = [](SpecTest::ContextHandle Ctx,
                    SpecTest::WasmUnit &Unit) -> Expect<void> {
    return SpecTestVM::validate(static_cast<TestContext *>(Ctx)->VM, Unit);
  };

  S.onInstantiate = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                       SpecTest::WasmUnit &Unit) -> Expect<void> {
    auto *TC = static_cast<TestContext *>(Ctx);
    if (std::holds_alternative<std::unique_ptr<AST::Module>>(Unit)) {
      return SpecTestVM::instantiate(
          TC->VM, ModName, *std::get<std::unique_ptr<AST::Module>>(Unit));
    }
    // The component VM instantiates a parsed component only under a name. An
    // anonymous one replaces the latest one only after it instantiates.
    auto &CompVM = TC->CompVM;
    const auto &Comp =
        *std::get<std::unique_ptr<AST::Component::Component>>(Unit);
    if (!ModName.empty()) {
      return CompVM.registerComponent(ModName, Comp);
    }
    std::string CompName = "\xFF*"s + std::to_string(TC->ActiveCompCount++);
    EXPECTED_TRY(CompVM.registerComponent(CompName, Comp));
    if (!TC->ActiveCompName.empty()) {
      EXPECTED_TRY(CompVM.unregisterComponent(TC->ActiveCompName));
    }
    TC->ActiveCompName = std::move(CompName);
    return {};
  };
  S.onInvoke = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                  const std::string &Field,
                  const std::vector<ValVariant> &Params,
                  const std::vector<ValType> &ParamTypes) {
    return SpecTestVM::invoke(static_cast<TestContext *>(Ctx)->VM, ModName,
                              Field, Params, ParamTypes);
  };
  S.onCompInvoke = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                      const std::string &Field,
                      const std::vector<ComponentValVariant> &Params) {
    auto *TC = static_cast<TestContext *>(Ctx);
    return TC->CompVM.execute(TC->getCompName(ModName), Field, Params);
  };
  S.onCompFunction = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                        const std::string &Field)
      -> const Runtime::Instance::ComponentFunctionInstance * {
    auto *TC = static_cast<TestContext *>(Ctx);
    const auto *CompInst =
        TC->CompVM.getStoreManager().findInstance(TC->getCompName(ModName));
    return CompInst != nullptr ? CompInst->findExportedFunction(Field)
                               : nullptr;
  };
  S.onRegister = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                    const std::string &Alias) {
    return SpecTestVM::registerAlias(static_cast<TestContext *>(Ctx)->VM,
                                     ModName, Alias);
  };
  S.onGet = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
               const std::string &Field) {
    return SpecTestVM::get(static_cast<TestContext *>(Ctx)->VM, ModName, Field);
  };
}

// Parameterized testing class.
class CoreTest : public testing::TestWithParam<std::string> {};

TEST_P(CoreTest, TestSuites) {
  const auto [Proposal, Config, UnitName] = T.resolve(GetParam());
  setVMCallbacks(T, Config);
  T.run(Proposal, UnitName);
}

// Initiate test suite.
INSTANTIATE_TEST_SUITE_P(
    TestUnit, CoreTest,
    testing::ValuesIn(T.enumerate(SpecTest::TestMode::Interpreter)));

TEST(WideArithmetic, Add128) {
  // (module
  //   (func (export "wide") (param i64 i64 i64 i64)
  //         (result i64 i64 i64)
  //     i64.const 0x9e3779b97f4a7c15
  //     local.get 0
  //     local.get 1
  //     local.get 2
  //     local.get 3
  //     i64.add128))
  std::array<WasmEdge::Byte, 62> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0b, 0x01,
      0x60, 0x04, 0x7e, 0x7e, 0x7e, 0x7e, 0x03, 0x7e, 0x7e, 0x7e, 0x03,
      0x02, 0x01, 0x00, 0x07, 0x08, 0x01, 0x04, 0x77, 0x69, 0x64, 0x65,
      0x00, 0x00, 0x0a, 0x19, 0x01, 0x17, 0x00, 0x42, 0x95, 0xf8, 0xa9,
      0xfa, 0x97, 0xb7, 0xde, 0x9b, 0x9e, 0x7f, 0x20, 0x00, 0x20, 0x01,
      0x20, 0x02, 0x20, 0x03, 0xfc, 0x13, 0x0b};
  WasmEdge::Configure Conf;
  Conf.addProposal(Proposal::WideArithmetic);
  WasmEdge::VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(Wasm));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  std::vector<ValType> ParamTypes = {
      ValType(TypeCode::I64), ValType(TypeCode::I64), ValType(TypeCode::I64),
      ValType(TypeCode::I64)};
  // Operands are lhs low/high followed by rhs low/high. The function returns
  // the preceding stack value and the result low/high.
  constexpr uint64_t Sentinel = UINT64_C(0x9e3779b97f4a7c15);

  // Carry from the low half.
  {
    std::vector<ValVariant> Params = {UINT64_MAX, UINT64_C(0), UINT64_C(1),
                                      UINT64_C(0)};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), 0U);
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), 1U);
  }
  // Carry wraps the full 128-bit result.
  {
    std::vector<ValVariant> Params = {UINT64_MAX, UINT64_MAX, UINT64_C(1),
                                      UINT64_C(0)};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), 0U);
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), 0U);
  }
  // Add both halves without a carry.
  {
    std::vector<ValVariant> Params = {UINT64_C(2), UINT64_C(3), UINT64_C(5),
                                      UINT64_C(7)};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), 7U);
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), 10U);
  }
  // Adding the carry to the rhs high half also wraps.
  {
    std::vector<ValVariant> Params = {UINT64_MAX, UINT64_MAX, UINT64_MAX,
                                      UINT64_MAX};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), UINT64_MAX - 1U);
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), UINT64_MAX);
  }
  // The high half wraps without a low-half carry.
  {
    std::vector<ValVariant> Params = {UINT64_C(0), UINT64_MAX, UINT64_C(0),
                                      UINT64_C(1)};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), 0U);
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), 0U);
  }
  // Crossing bit 63 does not carry into the high half.
  {
    std::vector<ValVariant> Params = {UINT64_C(0x7fffffffffffffff), UINT64_C(3),
                                      UINT64_C(1), UINT64_C(7)};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), UINT64_C(0x8000000000000000));
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), 10U);
  }
}

TEST(WideArithmetic, Sub128) {
  // (module
  //   (func (export "wide") (param i64 i64 i64 i64)
  //         (result i64 i64 i64)
  //     i64.const 0x9e3779b97f4a7c15
  //     local.get 0
  //     local.get 1
  //     local.get 2
  //     local.get 3
  //     i64.sub128))
  std::array<WasmEdge::Byte, 62> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0b, 0x01,
      0x60, 0x04, 0x7e, 0x7e, 0x7e, 0x7e, 0x03, 0x7e, 0x7e, 0x7e, 0x03,
      0x02, 0x01, 0x00, 0x07, 0x08, 0x01, 0x04, 0x77, 0x69, 0x64, 0x65,
      0x00, 0x00, 0x0a, 0x19, 0x01, 0x17, 0x00, 0x42, 0x95, 0xf8, 0xa9,
      0xfa, 0x97, 0xb7, 0xde, 0x9b, 0x9e, 0x7f, 0x20, 0x00, 0x20, 0x01,
      0x20, 0x02, 0x20, 0x03, 0xfc, 0x14, 0x0b};
  WasmEdge::Configure Conf;
  Conf.addProposal(Proposal::WideArithmetic);
  WasmEdge::VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(Wasm));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  std::vector<ValType> ParamTypes = {
      ValType(TypeCode::I64), ValType(TypeCode::I64), ValType(TypeCode::I64),
      ValType(TypeCode::I64)};
  // Operands are lhs low/high followed by rhs low/high. The function returns
  // the preceding stack value and the result low/high.
  constexpr uint64_t Sentinel = UINT64_C(0x9e3779b97f4a7c15);

  // Borrow from the high half.
  {
    std::vector<ValVariant> Params = {UINT64_C(0), UINT64_C(1), UINT64_C(1),
                                      UINT64_C(0)};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), UINT64_MAX);
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), 0U);
  }
  // Borrow wraps the full 128-bit result.
  {
    std::vector<ValVariant> Params = {UINT64_C(0), UINT64_C(0), UINT64_C(1),
                                      UINT64_C(0)};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), UINT64_MAX);
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), UINT64_MAX);
  }
  // Subtract both halves without a borrow.
  {
    std::vector<ValVariant> Params = {UINT64_C(9), UINT64_C(7), UINT64_C(2),
                                      UINT64_C(3)};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), 7U);
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), 4U);
  }
  // Adding the borrow to the rhs high half also wraps.
  {
    std::vector<ValVariant> Params = {UINT64_C(0), UINT64_C(0), UINT64_MAX,
                                      UINT64_MAX};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), 1U);
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), 0U);
  }
  // The high half wraps without a low-half borrow.
  {
    std::vector<ValVariant> Params = {UINT64_MAX, UINT64_C(0), UINT64_MAX,
                                      UINT64_C(1)};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), 0U);
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), UINT64_MAX);
  }
  // Crossing bit 63 does not borrow from the high half.
  {
    std::vector<ValVariant> Params = {UINT64_C(0x8000000000000000), UINT64_C(7),
                                      UINT64_C(1), UINT64_C(3)};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), UINT64_C(0x7fffffffffffffff));
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), 4U);
  }
}

TEST(WideArithmetic, MulWideS) {
  // (module
  //   (func (export "wide") (param i64 i64)
  //         (result i64 i64 i64)
  //     i64.const 0x9e3779b97f4a7c15
  //     local.get 0
  //     local.get 1
  //     i64.mul_wide_s))
  std::array<WasmEdge::Byte, 56> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x01, 0x60,
      0x02, 0x7e, 0x7e, 0x03, 0x7e, 0x7e, 0x7e, 0x03, 0x02, 0x01, 0x00, 0x07,
      0x08, 0x01, 0x04, 0x77, 0x69, 0x64, 0x65, 0x00, 0x00, 0x0a, 0x15, 0x01,
      0x13, 0x00, 0x42, 0x95, 0xf8, 0xa9, 0xfa, 0x97, 0xb7, 0xde, 0x9b, 0x9e,
      0x7f, 0x20, 0x00, 0x20, 0x01, 0xfc, 0x15, 0x0b};
  WasmEdge::Configure Conf;
  Conf.addProposal(Proposal::WideArithmetic);
  WasmEdge::VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(Wasm));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  std::vector<ValType> ParamTypes = {ValType(TypeCode::I64),
                                     ValType(TypeCode::I64)};
  // The function returns the preceding stack value and the result low/high.
  constexpr uint64_t Sentinel = UINT64_C(0x9e3779b97f4a7c15);

  // Multiplying minus one by two preserves the negative high half.
  {
    std::vector<ValVariant> Params = {UINT64_MAX, UINT64_C(2)};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), UINT64_MAX - 1U);
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), UINT64_MAX);
  }
  // Multiplying two negative operands produces a positive result.
  {
    std::vector<ValVariant> Params = {UINT64_MAX, UINT64_MAX};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), 1U);
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), 0U);
  }
  // Negating the minimum signed value produces a zero high half.
  {
    std::vector<ValVariant> Params = {UINT64_C(0x8000000000000000), UINT64_MAX};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), UINT64_C(0x8000000000000000));
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), 0U);
  }
  // Multiplying two minimum signed values produces a positive high half.
  {
    std::vector<ValVariant> Params = {UINT64_C(0x8000000000000000),
                                      UINT64_C(0x8000000000000000)};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), 0U);
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), UINT64_C(0x4000000000000000));
  }
  // Zero times a negative operand produces zero.
  {
    std::vector<ValVariant> Params = {UINT64_C(0),
                                      UINT64_C(0x8000000000000000)};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), 0U);
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), 0U);
  }
  // The left negative operand is sign-extended.
  {
    std::vector<ValVariant> Params = {UINT64_C(0x8000000000000000),
                                      UINT64_C(1)};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), UINT64_C(0x8000000000000000));
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), UINT64_MAX);
  }
  // The right negative operand is sign-extended.
  {
    std::vector<ValVariant> Params = {UINT64_C(1),
                                      UINT64_C(0x8000000000000000)};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), UINT64_C(0x8000000000000000));
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), UINT64_MAX);
  }
  // Doubling the minimum signed value clears the low half.
  {
    std::vector<ValVariant> Params = {UINT64_C(0x8000000000000000),
                                      UINT64_C(2)};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), 0U);
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), UINT64_MAX);
  }
  // Multiplying two maximum signed values fills both result halves.
  {
    std::vector<ValVariant> Params = {UINT64_C(0x7fffffffffffffff),
                                      UINT64_C(0x7fffffffffffffff)};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), 1U);
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), UINT64_C(0x3fffffffffffffff));
  }
  // Multiplying opposite signed extremes produces a negative result.
  {
    std::vector<ValVariant> Params = {UINT64_C(0x7fffffffffffffff),
                                      UINT64_C(0x8000000000000000)};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), UINT64_C(0x8000000000000000));
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), UINT64_C(0xc000000000000000));
  }
}

TEST(WideArithmetic, MulWideU) {
  // (module
  //   (func (export "wide") (param i64 i64)
  //         (result i64 i64 i64)
  //     i64.const 0x9e3779b97f4a7c15
  //     local.get 0
  //     local.get 1
  //     i64.mul_wide_u))
  std::array<WasmEdge::Byte, 56> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x01, 0x60,
      0x02, 0x7e, 0x7e, 0x03, 0x7e, 0x7e, 0x7e, 0x03, 0x02, 0x01, 0x00, 0x07,
      0x08, 0x01, 0x04, 0x77, 0x69, 0x64, 0x65, 0x00, 0x00, 0x0a, 0x15, 0x01,
      0x13, 0x00, 0x42, 0x95, 0xf8, 0xa9, 0xfa, 0x97, 0xb7, 0xde, 0x9b, 0x9e,
      0x7f, 0x20, 0x00, 0x20, 0x01, 0xfc, 0x16, 0x0b};
  WasmEdge::Configure Conf;
  Conf.addProposal(Proposal::WideArithmetic);
  WasmEdge::VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(Wasm));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  std::vector<ValType> ParamTypes = {ValType(TypeCode::I64),
                                     ValType(TypeCode::I64)};
  // The function returns the preceding stack value and the result low/high.
  constexpr uint64_t Sentinel = UINT64_C(0x9e3779b97f4a7c15);

  // Multiplying the maximum unsigned value by two carries into the high half.
  {
    std::vector<ValVariant> Params = {UINT64_MAX, UINT64_C(2)};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), UINT64_MAX - 1U);
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), 1U);
  }
  // Multiplying two maximum unsigned values fills both result halves.
  {
    std::vector<ValVariant> Params = {UINT64_MAX, UINT64_MAX};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), 1U);
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), UINT64_MAX - 1U);
  }
  // Bit 63 is part of each unsigned operand's magnitude.
  {
    std::vector<ValVariant> Params = {UINT64_C(0x8000000000000000),
                                      UINT64_C(0x8000000000000000)};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), 0U);
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), UINT64_C(0x4000000000000000));
  }
  // Zero times the maximum unsigned value produces zero.
  {
    std::vector<ValVariant> Params = {UINT64_C(0), UINT64_MAX};
    auto Result = VM.execute("wide", Params, ParamTypes);
    ASSERT_TRUE(Result);
    ASSERT_EQ(Result->size(), 3U);
    EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Sentinel);
    EXPECT_EQ((*Result)[1].first.get<uint64_t>(), 0U);
    EXPECT_EQ((*Result)[2].first.get<uint64_t>(), 0U);
  }
}

#ifdef WASMEDGE_BUILD_WAT
// This suite runs the same spec tests directly from the .wast files. It uses
// the WAST parser of tree-sitter, and the interpreter of the VM.
static SpecTest TWast(u8path("../spec/testSuites"sv),
                      SpecTest::ParserMode::Wast);

class WastCoreTest : public testing::TestWithParam<std::string> {};

TEST_P(WastCoreTest, TestSuites) {
  const auto [Proposal, Config, UnitName] = TWast.resolve(GetParam());
  setVMCallbacks(TWast, Config);
  TWast.run(Proposal, UnitName);
}

INSTANTIATE_TEST_SUITE_P(
    TestUnit, WastCoreTest,
    testing::ValuesIn(TWast.enumerate(SpecTest::TestMode::Interpreter, false)));

// A directory with a unique name in the temporary directory. Two test runs at
// the same time get different directories, so the files in it can have fixed
// names. The destructor removes the directory and its content, also when the
// test fails or throws. If no directory can be made, path() is empty.
class ScratchDir {
public:
  explicit ScratchDir(std::string_view Prefix) {
    std::error_code EC;
    const auto Base = std::filesystem::temp_directory_path(EC);
    if (EC) {
      return;
    }
    std::random_device Device;
    for (int Try = 0; Try < 16; ++Try) {
      auto Candidate =
          Base / (std::string(Prefix) + '-' + std::to_string(Device()) + '-' +
                  std::to_string(Device()));
      if (std::filesystem::create_directory(Candidate, EC)) {
        Path = std::move(Candidate);
        return;
      }
    }
  }
  ~ScratchDir() {
    if (!Path.empty()) {
      std::error_code EC;
      std::filesystem::remove_all(Path, EC);
    }
  }
  ScratchDir(const ScratchDir &) = delete;
  ScratchDir &operator=(const ScratchDir &) = delete;
  const std::filesystem::path &path() const noexcept { return Path; }

private:
  std::filesystem::path Path;
};

// Run the WAST script Script through the WAST runner of the interpreter. The
// script goes to the file Name.wast in a new scratch directory.
void runWastScript(std::string_view Name, std::string_view Script) {
  ScratchDir Dir("wasmedgeWast");
  ASSERT_FALSE(Dir.path().empty());
  const auto Path = Dir.path() / (std::string(Name) + ".wast");
  {
    std::ofstream Fout(Path, std::ios::out | std::ios::binary);
    ASSERT_TRUE(Fout);
    Fout << Script;
  }
  WasmEdge::Configure Conf;
  Conf.setEnableWAT(true);
  setVMCallbacks(TWast, Conf);
  TWast.runFile(Path, Conf);
}

// A register command adds its name when it runs. A module can take more than
// one name, an anonymous module can take a name, and an import before the
// register command does not see the name.
TEST(WastRunnerTest, RegisterNames) {
  runWastScript(
      "wasmedgeWastRegisterNames",
      R"wast((module $m (func (export "f") (result i32) (i32.const 7)))
(register "a" $m)
(register "b" $m)
(module
  (import "a" "f" (func $a (result i32)))
  (import "b" "f" (func $b (result i32)))
  (func (export "g") (result i32) (i32.add (call $a) (call $b))))
(assert_return (invoke "g") (i32.const 14))
(module $n (func (export "h")))
(assert_unlinkable (module (import "n" "h" (func))) "unknown import")
(register "n" $n)
(module (import "n" "h" (func)))
(module (func (export "k") (result i32) (i32.const 9)))
(register "c")
(register "d")
(module
  (import "c" "k" (func $c (result i32)))
  (import "d" "k" (func $d (result i32)))
  (func (export "g") (result i32) (i32.add (call $c) (call $d))))
(assert_return (invoke "g") (i32.const 18))
)wast");
}

// Two anonymous modules on one line are two modules. A register name that
// looks like a script id does not reach the module with that id.
TEST(WastRunnerTest, RegisterNameIdentity) {
  runWastScript(
      "wasmedgeWastRegisterIdentity",
      R"wast((module (func (export "f") (result i32) (i32.const 1))) (register "a") (module (func (export "f") (result i32) (i32.const 2))) (register "b")
(module
  (import "a" "f" (func $a (result i32)))
  (import "b" "f" (func $b (result i32)))
  (func (export "g") (result i32) (i32.sub (call $b) (call $a))))
(assert_return (invoke "g") (i32.const 1))
(module $n (func (export "h")))
(register "$n" $n)
(register "n" $n)
(module (import "$n" "h" (func)) (import "n" "h" (func)))
)wast");
}

// A register command with a name that is already registered replaces the
// registration, as in the reference interpreter. A new import sees the new
// instance, and an instance that already imports the name keeps its imports.
TEST(WastRunnerTest, RegisterNameRebinding) {
  runWastScript(
      "wasmedgeWastRegisterNameRebinding",
      R"wast((module $a (func (export "f") (result i32) (i32.const 1)))
(register "alias" $a)
(module $u
  (import "alias" "f" (func $f (result i32)))
  (func (export "g") (result i32) (call $f)))
(module $b (func (export "f") (result i32) (i32.const 2)))
(register "alias" $b)
(module $v
  (import "alias" "f" (func $f (result i32)))
  (func (export "g") (result i32) (call $f)))
(assert_return (invoke $u "g") (i32.const 1))
(assert_return (invoke $v "g") (i32.const 2))
)wast");
}

// A module with an id that is already bound binds the id again. A register
// name stays on the instance that it named, also after its id binds again.
TEST(WastRunnerTest, ModuleIdRebinding) {
  runWastScript(
      "wasmedgeWastModuleIdRebinding",
      R"wast((module $m (func (export "run") (result i32) (i32.const 1)))
(assert_return (invoke $m "run") (i32.const 1))
(register "a" $m)
(module $m (func (export "run") (result i32) (i32.const 2)))
(assert_return (invoke $m "run") (i32.const 2))
(module
  (import "a" "run" (func $a (result i32)))
  (func (export "g") (result i32) (call $a)))
(assert_return (invoke "g") (i32.const 1))
(module definition $d (func (export "run") (result i32) (i32.const 3)))
(module instance $m $d)
(assert_return (invoke $m "run") (i32.const 3))
)wast");
}

// The runner parses a module in the format that the script declares. Binary
// bytes that look like text are not WAT, and text that looks like a binary is
// not a binary.
TEST(WastRunnerTest, DeclaredModuleFormat) {
  runWastScript(
      "wasmedgeWastDeclaredFormat",
      R"wast((assert_malformed (module binary "(module)") "magic header not detected")
(assert_malformed (module binary " (module)") "magic header not detected")
(assert_malformed (module quote "\00asm\01\00\00\00") "illegal character")
(module binary "\00asm\01\00\00\00")
(module quote "")
)wast");
}

// A module instance takes the instance id and the definition id, only the
// definition id, or no id for the latest definition. A plain module with an id
// is also a definition with that id.
TEST(WastRunnerTest, ModuleInstanceForms) {
  runWastScript(
      "wasmedgeWastModuleInstance",
      R"wast((module definition (func (export "f") (result i32) (i32.const 1)))
(module instance)
(assert_return (invoke "f") (i32.const 1))
(module definition $d (func (export "f") (result i32) (i32.const 2)))
(module definition (func (export "f") (result i32) (i32.const 4)))
(module instance $d)
(assert_return (invoke "f") (i32.const 2))
(module instance)
(assert_return (invoke "f") (i32.const 4))
(module $m (func (export "f") (result i32) (i32.const 3)))
(module instance $new $m)
(assert_return (invoke $new "f") (i32.const 3))
(module instance)
(assert_return (invoke "f") (i32.const 3))
)wast");
}

// A get reads a global, so it never satisfies a trap assertion, also when a
// function with the same name traps.
TEST(WastRunnerTest, GetIsNotAnInvoke) {
  EXPECT_NONFATAL_FAILURE(
      runWastScript("wasmedgeWastGetTrap",
                    R"wast((module (func (export "f") unreachable))
(assert_trap (get "f") "unreachable")
)wast"),
      "get failed");
}

// The header of the module in an assertion is a part of the script. A damaged
// header fails the script, and it does not reach the loader. Only an assertion
// that instantiates a module takes a module instance, and it cannot take a
// module definition.
TEST(WastRunnerTest, DamagedModuleHeader) {
  EXPECT_NONFATAL_FAILURE(
      runWastScript(
          "wasmedgeWastBinaryHeader",
          R"wast((assert_malformed (module binary garbage "\00\00\00\00") "magic header not detected")
)wast"),
      "Failed to parse WAST");
  EXPECT_NONFATAL_FAILURE(runWastScript("wasmedgeWastInstanceHeader",
                                        R"wast((module definition (func))
(assert_invalid (module instance) "type mismatch")
)wast"),
                          "Failed to parse WAST");
  EXPECT_NONFATAL_FAILURE(
      runWastScript(
          "wasmedgeWastDefinitionOperand",
          R"wast((assert_unlinkable (module definition (import "x" "f" (func))) "unknown import")
)wast"),
      "Failed to parse WAST");
}

// The source of a script must be valid UTF-8, also in a comment outside a
// module. An escape in a binary string can give any byte.
TEST(WastRunnerTest, SourceEncoding) {
  EXPECT_NONFATAL_FAILURE(
      runWastScript("wasmedgeWastRawByte", ";; \xFF\n(module)\n"),
      "Failed to parse WAST");
  runWastScript("wasmedgeWastEscapedByte",
                R"wast((module binary "\00asm\01\00\00\00" "\00\03\01a\ff")
)wast");
}

// The text between the commands follows the lexical rules of WAT. A form feed
// is not whitespace, an annotation needs an id, and two strings need
// whitespace between them. The text of a quoted module is a string, so it can
// be malformed.
TEST(WastRunnerTest, TextBetweenCommands) {
  EXPECT_NONFATAL_FAILURE(
      runWastScript("wasmedgeWastFormFeed", "(module (func))\f(module)\n"),
      "Failed to parse WAST");
  EXPECT_NONFATAL_FAILURE(
      runWastScript("wasmedgeWastEmptyAnnotation", "(module)\n(@)\n(module)\n"),
      "Failed to parse WAST");
  EXPECT_NONFATAL_FAILURE(runWastScript("wasmedgeWastEmptyQuotedAnnotation",
                                        "(module)\n(@\"\" x)\n(module)\n"),
                          "Failed to parse WAST");
  EXPECT_NONFATAL_FAILURE(runWastScript("wasmedgeWastAdjacentStrings",
                                        "(module quote \"(mod\"\"ule)\")\n"),
                          "Failed to parse WAST");
  runWastScript("wasmedgeWastSpacedStrings",
                "(module quote \"(mod\" \"ule)\")\n");
  runWastScript(
      "wasmedgeWastLexicalSeparators",
      "(module)\t(@a \"s\" (@b))\r\n(module)\n"
      "(assert_malformed (module quote \"(@)\") \"empty annotation id\")\n");
}

// An assert_unlinkable and the module form of an assert_trap can instantiate a
// definition by its id, or the latest definition.
TEST(WastRunnerTest, InstanceOperand) {
  runWastScript("wasmedgeWastInstanceOperand",
                R"wast((module definition $d (import "x" "f" (func)))
(module definition (func unreachable) (start 0))
(assert_unlinkable (module instance $d) "unknown import")
(assert_unlinkable (module instance $i $d) "unknown import")
(assert_trap (module instance) "unreachable")
)wast");
}

// The inline module of an instantiation assertion is also the latest
// definition, as in the script grammar of the spec. It does not change the
// latest instance of the unnamed actions.
TEST(WastRunnerTest, InlineAssertionDefinition) {
  runWastScript("wasmedgeWastInlineAssertionDefinition",
                R"wast((module (func (export "f") (result i32) (i32.const 7)))
(assert_trap (module (func $start unreachable) (start $start)) "unreachable")
(assert_trap (module instance) "unreachable")
(assert_unlinkable (module (import "x" "f" (func))) "unknown import")
(assert_unlinkable (module instance) "unknown import")
(assert_return (invoke "f") (i32.const 7))
)wast");
}

// A canonical NaN has the canonical bits apart from the sign. An arithmetic NaN
// has the top payload bit, so a quiet NaN with any other payload matches it,
// but a signaling NaN does not. The same rules apply to the lanes of a vector.
TEST(WastRunnerTest, NaNPatterns) {
  const std::string Module = R"wast((module
  (func (export "f32") (param i32) (result f32) (f32.reinterpret_i32 (local.get 0)))
  (func (export "f64") (param i64) (result f64) (f64.reinterpret_i64 (local.get 0)))
  (func (export "v32") (param i32) (result v128)
    (i32x4.splat (local.get 0)))
  (func (export "v64") (param i64) (result v128)
    (i64x2.splat (local.get 0))))
)wast";
  runWastScript("wasmedgeWastNaNPatterns", Module + R"wast(
(assert_return (invoke "f32" (i32.const 0x7fc00000)) (f32.const nan:canonical))
(assert_return (invoke "f32" (i32.const 0xffc00000)) (f32.const nan:canonical))
(assert_return (invoke "f32" (i32.const 0x7fc00000)) (f32.const nan:arithmetic))
(assert_return (invoke "f32" (i32.const 0xffc00001)) (f32.const nan:arithmetic))
(assert_return (invoke "f64" (i64.const 0x7ff8000000000000)) (f64.const nan:canonical))
(assert_return (invoke "f64" (i64.const 0x7ff8000000000001)) (f64.const nan:arithmetic))
(assert_return (invoke "v32" (i32.const 0x7fc00001))
  (v128.const f32x4 nan:arithmetic nan:arithmetic nan:arithmetic nan:arithmetic))
(assert_return (invoke "v64" (i64.const 0x7ff8000000000000))
  (v128.const f64x2 nan:canonical nan:canonical))
)wast");
  const std::pair<const char *, const char *> Bad[] = {
      {"wasmedgeWastNaNSignalingF32",
       R"((assert_return (invoke "f32" (i32.const 0x7f800001)) (f32.const nan:arithmetic)))"},
      {"wasmedgeWastNaNPayloadF32",
       R"((assert_return (invoke "f32" (i32.const 0x7fc00001)) (f32.const nan:canonical)))"},
      {"wasmedgeWastNaNSignalingF64",
       R"((assert_return (invoke "f64" (i64.const 0x7ff0000000000001)) (f64.const nan:arithmetic)))"},
      {"wasmedgeWastNaNPayloadF64",
       R"((assert_return (invoke "f64" (i64.const 0x7ff8000000000001)) (f64.const nan:canonical)))"},
      {"wasmedgeWastNaNSignalingF32x4",
       R"((assert_return (invoke "v32" (i32.const 0x7f800001)) (v128.const f32x4 nan:arithmetic nan:arithmetic nan:arithmetic nan:arithmetic)))"},
      {"wasmedgeWastNaNPayloadF64x2",
       R"((assert_return (invoke "v64" (i64.const 0x7ff8000000000001)) (v128.const f64x2 nan:canonical nan:canonical)))"},
  };
  for (const auto &[Name, Command] : Bad) {
    EXPECT_NONFATAL_FAILURE(runWastScript(Name, Module + Command + "\n"),
                            "compareResults");
  }
}

// Each assertion that instantiates a module takes the errors of one phase. A
// link error does not satisfy a trap assertion, and a trap does not satisfy
// assert_unlinkable, also when the message matches.
TEST(WastRunnerTest, InstantiationPhases) {
  EXPECT_NONFATAL_FAILURE(
      runWastScript(
          "wasmedgeWastLinkErrorAsTrap",
          R"wast((assert_trap (module (import "x" "f" (func))) "unknown import")
)wast"),
      "wrong phase");
  EXPECT_NONFATAL_FAILURE(
      runWastScript(
          "wasmedgeWastTrapAsLinkError",
          R"wast((assert_unlinkable (module (func unreachable) (start 0)) "unreachable")
)wast"),
      "wrong phase");
}

// A bare (ref) matches a reference of the any hierarchy that is not null. A
// function or an external reference does not match it.
TEST(WastRunnerTest, BareRefResult) {
  runWastScript("wasmedgeWastBareRef",
                R"wast((module
  (type $s (struct))
  (func $f)
  (elem declare func $f)
  (func (export "i31") (result anyref) (ref.i31 (i32.const 1)))
  (func (export "struct") (result (ref $s)) (struct.new $s))
  (func (export "func") (result funcref) (ref.func $f))
  (func (export "extern") (param externref) (result externref) (local.get 0)))
(assert_return (invoke "i31") (ref))
(assert_return (invoke "struct") (ref))
(assert_return (invoke "func") (either (ref) (ref.func)))
(assert_return (invoke "extern" (ref.extern 1)) (either (ref) (ref.extern)))
)wast");
  EXPECT_NONFATAL_FAILURE(
      runWastScript("wasmedgeWastBareRefFunc",
                    R"wast((module (func $f) (elem declare func $f)
  (func (export "f") (result funcref) (ref.func $f)))
(assert_return (invoke "f") (ref))
)wast"),
      "compareResults");
  EXPECT_NONFATAL_FAILURE(
      runWastScript("wasmedgeWastBareRefTypedFunc",
                    R"wast((module (type $t (func)) (func $f (type $t))
  (elem declare func $f)
  (func (export "f") (result (ref $t)) (ref.func $f)))
(assert_return (invoke "f") (ref))
)wast"),
      "compareResults");
  EXPECT_NONFATAL_FAILURE(runWastScript("wasmedgeWastBareRefExtern",
                                        R"wast((module
  (func (export "f") (param externref) (result externref) (local.get 0)))
(assert_return (invoke "f" (ref.extern 1)) (ref))
)wast"),
                          "compareResults");
}

// A reference result matches by the hierarchy and the runtime heap type of the
// value, for get and for invoke. The declared type of an indexed global or
// result does not decide the kind. A null matches a null of its own hierarchy
// only.
TEST(WastRunnerTest, RefKindResult) {
  const std::string Module = R"wast((module
  (type $s (struct))
  (type $a (array i8))
  (type $t (func))
  (func $f (type $t))
  (elem declare func $f)
  (global (export "struct") (ref $s) (struct.new $s))
  (global (export "array") (ref $a) (array.new_default $a (i32.const 1)))
  (global (export "func") (ref $t) (ref.func $f))
  (global (export "null-struct") (ref null $s) (ref.null $s))
  (global (export "null-func") (ref null $t) (ref.null $t))
  (func (export "make-struct") (result (ref $s)) (struct.new $s))
  (func (export "make-func") (result (ref $t)) (ref.func $f))
  (func (export "make-i31") (result anyref) (ref.i31 (i32.const 1))))
)wast";
  runWastScript("wasmedgeWastRefKind", Module + R"wast(
(assert_return (get "struct") (ref.struct))
(assert_return (get "struct") (ref.eq))
(assert_return (get "struct") (ref))
(assert_return (get "array") (ref.array))
(assert_return (get "func") (ref.func))
(assert_return (get "null-struct") (ref.null any))
(assert_return (get "null-struct") (ref.null struct))
(assert_return (get "null-func") (ref.null func))
(assert_return (invoke "make-struct") (ref.struct))
(assert_return (invoke "make-func") (ref.func))
(assert_return (invoke "make-i31") (ref.i31))
)wast");
  const std::pair<const char *, const char *> Bad[] = {
      {"wasmedgeWastRefKindStructAsFunc",
       R"((assert_return (get "struct") (ref.func)))"},
      {"wasmedgeWastRefKindStructAsArray",
       R"((assert_return (get "struct") (ref.array)))"},
      {"wasmedgeWastRefKindFuncAsStruct",
       R"((assert_return (get "func") (ref.struct)))"},
      {"wasmedgeWastRefKindInvokeStructAsFunc",
       R"((assert_return (invoke "make-struct") (ref.func)))"},
      {"wasmedgeWastRefKindInvokeFuncAsStruct",
       R"((assert_return (invoke "make-func") (ref.struct)))"},
      {"wasmedgeWastRefKindI31AsStruct",
       R"((assert_return (invoke "make-i31") (ref.struct)))"},
      {"wasmedgeWastRefKindNullFuncAsAny",
       R"((assert_return (get "null-func") (ref.null any)))"},
      {"wasmedgeWastRefKindNullStructAsFunc",
       R"((assert_return (get "null-struct") (ref.null func)))"},
      {"wasmedgeWastRefKindNullStructAsExtern",
       R"((assert_return (get "null-struct") (ref.null extern)))"},
  };
  for (const auto &[Name, Command] : Bad) {
    EXPECT_NONFATAL_FAILURE(runWastScript(Name, Module + Command + "\n"),
                            "compareResults");
  }
}

// A ref.null argument needs an abstract heap type, and a bare ref.null is only
// a result. A ref.null with an indexed heap type and a reference result with
// an extra operand fail the script.
TEST(WastRunnerTest, RefOperands) {
  runWastScript("wasmedgeWastRefNull",
                R"wast((module
  (func (export "f") (param funcref) (result funcref) (local.get 0)))
(assert_return (invoke "f" (ref.null func)) (ref.null))
(assert_return (invoke "f" (ref.null func)) (ref.null func))
)wast");
  const std::pair<const char *, const char *> Bad[] = {
      {"wasmedgeWastRefNullArg", R"((invoke "f" (ref.null)))"},
      {"wasmedgeWastRefNullIndexArg", R"((invoke "f" (ref.null 0)))"},
      {"wasmedgeWastRefNullIdArg", R"((invoke "f" (ref.null $t)))"},
      {"wasmedgeWastRefNullIndexResult",
       R"((assert_return (invoke "f" (ref.null func)) (ref.null 0)))"},
      {"wasmedgeWastRefNullExtraResult",
       R"((assert_return (invoke "f" (ref.null func)) (ref.null func 0)))"},
      {"wasmedgeWastRefFuncExtraResult",
       R"((assert_return (invoke "f" (ref.null func)) (ref.func ignored)))"},
      {"wasmedgeWastRefStructExtraResult",
       R"((assert_return (invoke "f" (ref.null func)) (ref.struct 0)))"},
      {"wasmedgeWastRefExtraResult",
       R"((assert_return (invoke "f" (ref.null func)) (ref 0)))"},
  };
  for (const auto &[Name, Command] : Bad) {
    EXPECT_NONFATAL_FAILURE(
        runWastScript(
            Name, std::string("(module (func (export \"f\") (param funcref) "
                              "(result funcref) (local.get 0)))\n") +
                      Command + "\n"),
        "Failed to parse WAST");
  }
}

// The operand of an assertion is a module, an invoke, or a get. Any other
// sexpr fails the script, also when the loader gives the expected message for
// it. The same text in a quoted module reaches the loader.
TEST(WastRunnerTest, AssertionOperand) {
  EXPECT_NONFATAL_FAILURE(
      runWastScript("wasmedgeWastBadOperand",
                    R"wast((assert_malformed (typo) "unexpected token")
)wast"),
      "Failed to parse WAST");
  runWastScript(
      "wasmedgeWastQuotedOperand",
      R"wast((assert_malformed (module quote "(typo)") "unexpected token")
)wast");
}

// A text fixture that the harness cannot read is an error of the fixture, and
// not an empty module. A fixture of zero bytes that is present is an empty
// module.
TEST(JsonRunnerTest, TextFixtureFiles) {
  ScratchDir Scratch("wasmedgeJsonFixtures");
  ASSERT_FALSE(Scratch.path().empty());
  const auto &Dir = Scratch.path();
  const auto Present = Dir / "present.json";
  const auto Missing = Dir / "missing.json";
  const auto Commented = Dir / "commented.json";
  const auto TextBytes = Dir / "text-bytes.json";
  const auto MissingMalformed = Dir / "missing-malformed.json";
  const auto Utf8Name = Dir / "utf8-name.json";
  static WasmEdge::Configure Conf;
  const auto WriteFile = [](const std::filesystem::path &Path,
                            std::string_view Bytes) {
    std::ofstream Fout(Path, std::ios::out | std::ios::binary);
    Fout << Bytes;
    return static_cast<bool>(Fout);
  };
  ASSERT_TRUE(WriteFile(Dir / "empty.wat", ""));
  ASSERT_TRUE(WriteFile(Dir / "commented.wat", ";; text\n(module)\n"));
  ASSERT_TRUE(WriteFile(Dir / "text.wasm", "(module)"));
  ASSERT_TRUE(WriteFile(Dir / u8path("\xC3\xA9t\xC3\xA9.wat"), "(module)"));
  const auto WriteScript = [](const std::filesystem::path &Path,
                              std::string_view Command) {
    std::ofstream Fout(Path, std::ios::out | std::ios::binary);
    Fout << R"({"source_filename": "fixture.wast", "commands": [)" << Command
         << "]}";
  };
  WriteScript(Present, R"({"type": "module", "line": 1, )"
                       R"("filename": "empty.wat", "module_type": "text"})");
  WriteScript(Missing, R"({"type": "module", "line": 1, )"
                       R"("filename": "missing.wat", "module_type": "text"})");
  WriteScript(Commented,
              R"({"type": "module", "line": 1, )"
              R"("filename": "commented.wat", "module_type": "text"})");
  WriteScript(TextBytes, R"({"type": "assert_malformed", "line": 1, )"
                         R"("filename": "text.wasm", "module_type": "binary", )"
                         R"("text": "magic header not detected"})");
  WriteScript(Utf8Name, R"({"type": "module", "line": 1, )"
                        "\"filename\": \"\xC3\xA9t\xC3\xA9.wat\", "
                        R"("module_type": "text"})");
  WriteScript(MissingMalformed,
              R"({"type": "assert_malformed", "line": 1, )"
              R"("filename": "missing.wasm", "module_type": "binary", )"
              R"("text": ""})");
  Conf.setEnableWAT(true);
  setVMCallbacks(T, Conf);
  T.runFile(Present, Conf);
  EXPECT_NONFATAL_FAILURE(T.runFile(Missing, Conf), "invalid path");
  T.runFile(Commented, Conf);
  T.runFile(TextBytes, Conf);
  T.runFile(Utf8Name, Conf);
  EXPECT_NONFATAL_FAILURE(T.runFile(MissingMalformed, Conf),
                          "cannot read its module fixture");
}
#endif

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

std::array<WasmEdge::Byte, 122> GCDataWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x12, 0x05, 0x5e,
    0x78, 0x01, 0x5e, 0x7e, 0x01, 0x5f, 0x00, 0x60, 0x01, 0x7f, 0x01, 0x7f,
    0x60, 0x00, 0x01, 0x7f, 0x03, 0x05, 0x04, 0x03, 0x03, 0x03, 0x04, 0x07,
    0x21, 0x04, 0x05, 0x6c, 0x65, 0x6e, 0x36, 0x34, 0x00, 0x00, 0x05, 0x67,
    0x65, 0x74, 0x5f, 0x73, 0x00, 0x01, 0x05, 0x67, 0x65, 0x74, 0x5f, 0x75,
    0x00, 0x02, 0x05, 0x65, 0x6d, 0x70, 0x74, 0x79, 0x00, 0x03, 0x0a, 0x32,
    0x04, 0x09, 0x00, 0x20, 0x00, 0xfb, 0x07, 0x01, 0xfb, 0x0f, 0x0b, 0x0e,
    0x00, 0x20, 0x00, 0x41, 0x01, 0xfb, 0x06, 0x00, 0x41, 0x00, 0xfb, 0x0c,
    0x00, 0x0b, 0x0e, 0x00, 0x20, 0x00, 0x41, 0x01, 0xfb, 0x06, 0x00, 0x41,
    0x00, 0xfb, 0x0d, 0x00, 0x0b, 0x08, 0x00, 0xfb, 0x00, 0x02, 0xfb, 0x14,
    0x02, 0x0b};

class NopHost : public Runtime::HostFunction<NopHost> {
public:
  Expect<void> body(const Runtime::CallingFrame &) { return {}; }
};

static uint64_t refWord(const WasmEdge::RefVariant &Ref) noexcept {
  const auto Raw = Ref.getRawData();
  std::array<uint64_t, 2> Words;
  std::memcpy(Words.data(), &Raw, sizeof(Words));
  return Words[1];
}

TEST(RefVariant, Factories) {
  using namespace WasmEdge;
  namespace Inst = Runtime::Instance;
  using Runtime::HeapKind;
  alignas(16) static std::array<std::byte, 64> Storage{};
  auto *Addr = Storage.data();
  const ValType Def(TypeCode::Ref, 3);
  auto *Heap = Runtime::RefHeap::getGlobal();
  ASSERT_NE(Heap, nullptr);
  auto Word = [](const RefVariant &Ref) { return refWord(Ref); };

  auto FuncObj = Inst::FunctionInstance::create(std::make_unique<NopHost>());
  ASSERT_TRUE(FuncObj);
  const auto *FuncPtr = FuncObj->get();
  const auto Func = RefVariant::makeFunc(FuncPtr);
  EXPECT_EQ(Func.getType(), ValType(TypeCode::RefNull, TypeCode::FuncRef));
  EXPECT_EQ(Word(Func), static_cast<uint64_t>(Heap->getOffset(FuncPtr)));
  EXPECT_EQ(Func.getOffset(), FuncObj->getOffset());
  EXPECT_EQ(Func.getFuncInst(), FuncPtr);
  EXPECT_FALSE(Heap->getDataView(Func.getOffset(), HeapKind::Struct));
  EXPECT_EQ(Func.getExceptionInst(), nullptr);
  const auto TypedFunc = RefVariant::makeFunc(Def, FuncPtr);
  EXPECT_EQ(TypedFunc.getType(), Def);
  EXPECT_EQ(TypedFunc.getFuncInst(), FuncPtr);

  auto StructObj = Heap->makeData(HeapKind::Struct, 0U, 0U, 16U);
  ASSERT_TRUE(StructObj);
  const auto Struct = RefVariant::makeStruct(Def, StructObj->Slot.getOffset());
  EXPECT_EQ(Struct.getType(), Def);
  EXPECT_EQ(Word(Struct), static_cast<uint64_t>(StructObj->Slot.getOffset()));
  EXPECT_TRUE(Heap->getDataView(Struct.getOffset(), HeapKind::Struct));
  EXPECT_FALSE(Heap->getDataView(Struct.getOffset(), HeapKind::Array));
  EXPECT_EQ(Struct.getFuncInst(), nullptr);
  auto ArrayObj = Heap->makeData(HeapKind::Array, 0U, 1U, 16U);
  ASSERT_TRUE(ArrayObj);
  const auto Array = RefVariant::makeArray(Def, ArrayObj->Slot.getOffset());
  EXPECT_EQ(Array.getType(), Def);
  EXPECT_EQ(Word(Array), static_cast<uint64_t>(ArrayObj->Slot.getOffset()));
  EXPECT_TRUE(Heap->getDataView(Array.getOffset(), HeapKind::Array));
  EXPECT_FALSE(Heap->getDataView(Array.getOffset(), HeapKind::Struct));

  auto ExnObj = Inst::ExceptionInstance::create(
      reinterpret_cast<Inst::TagInstance *>(Addr), {});
  ASSERT_TRUE(ExnObj);
  const auto Exn = RefVariant::makeException(ExnObj->get());
  EXPECT_EQ(Exn.getType(), ValType(TypeCode::Ref, TypeCode::ExnRef));
  EXPECT_EQ(Word(Exn), static_cast<uint64_t>(ExnObj->getOffset()));
  EXPECT_EQ(Exn.getExceptionInst(), ExnObj->get());
  EXPECT_EQ(Exn.getFuncInst(), nullptr);

  EXPECT_TRUE(RefVariant::makeFunc(
                  reinterpret_cast<const Inst::FunctionInstance *>(Addr))
                  .isNull());

  const auto Extern = RefVariant::makeExtern(Addr + 8);
  EXPECT_EQ(Extern.getType(), ValType(TypeCode::RefNull, TypeCode::ExternRef));
  EXPECT_EQ(Extern.getExternPtr<std::byte>(), Addr + 8);
  EXPECT_EQ(retrieveExternRef<std::byte>(Extern), Addr + 8);
  EXPECT_TRUE(Extern.isSameRef(RefVariant::makeExtern(Addr + 8)));
  EXPECT_FALSE(Extern.isSameRef(RefVariant::makeExtern(Addr + 9)));
  EXPECT_NE(Extern.getOffset() & Runtime::RefHeap::kTagObject, 0U);
  EXPECT_EQ(Word(Extern) >> 32, 0U);
  EXPECT_EQ(
      static_cast<const Runtime::ExternBox *>(
          Heap->decodeObject(Runtime::HeapKind::ExternBox, Extern.getOffset()))
          ->Host,
      Addr + 8);
  {
    const ValType ExternVT(TypeCode::RefNull, TypeCode::ExternRef);
    EXPECT_EQ(RefVariant(ExternVT, Func).getExternPtr<void>(), nullptr);
    EXPECT_EQ(RefVariant(ExternVT, RefVariant::makeI31(5)).getExternPtr<void>(),
              nullptr);
    auto Host = Runtime::Instance::FunctionInstance::create(
        std::make_unique<NopHost>());
    ASSERT_TRUE(Host);
    EXPECT_EQ(RefVariant(ExternVT, RefVariant::makeFunc(Host->get()))
                  .getExternPtr<void>(),
              nullptr);
  }

  for (const auto &Null :
       {RefVariant::makeExtern(nullptr),
        RefVariant(ValType(TypeCode::RefNull, 0)), RefVariant()}) {
    EXPECT_TRUE(Null.isNull());
    EXPECT_EQ(Null.getFuncInst(), nullptr);
    EXPECT_EQ(Null.getExceptionInst(), nullptr);
    EXPECT_EQ(Null.getExternPtr<void>(), nullptr);
    EXPECT_EQ(retrieveExternRef<void>(Null), nullptr);
  }

  EXPECT_TRUE(Func.isSameRef(TypedFunc));
  EXPECT_FALSE(Func.isSameRef(Struct));
  EXPECT_TRUE(RefVariant::makeI31(5).isSameRef(RefVariant::makeI31(5)));
  EXPECT_FALSE(RefVariant::makeI31(5).isSameRef(RefVariant::makeI31(6)));
  EXPECT_TRUE(
      RefVariant().isSameRef(RefVariant(ValType(TypeCode::RefNull, 0))));
}

TEST(RefVariant, StaleFunction) {
  using namespace WasmEdge;
  auto FuncObj =
      Runtime::Instance::FunctionInstance::create(std::make_unique<NopHost>());
  ASSERT_TRUE(FuncObj);
  const auto Func = RefVariant::makeFunc(FuncObj->get());
  ASSERT_NE(Func.getFuncInst(), nullptr);
  FuncObj->reset();
  EXPECT_EQ(Func.getFuncInst(), nullptr);
}

const std::array<WasmEdge::Byte, 72> StaleTableWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0a, 0x02, 0x60,
    0x00, 0x01, 0x7f, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x03, 0x03, 0x02, 0x00,
    0x01, 0x04, 0x04, 0x01, 0x70, 0x00, 0x02, 0x07, 0x0e, 0x02, 0x03, 0x74,
    0x61, 0x62, 0x01, 0x00, 0x04, 0x63, 0x61, 0x6c, 0x6c, 0x00, 0x01, 0x09,
    0x07, 0x01, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x00, 0x0a, 0x0e, 0x02, 0x04,
    0x00, 0x41, 0x2a, 0x0b, 0x07, 0x00, 0x20, 0x00, 0x11, 0x00, 0x00, 0x0b};
class StaleSevenHost : public Runtime::HostFunction<StaleSevenHost> {
public:
  Expect<uint32_t> body(const Runtime::CallingFrame &) { return 7U; }
};

TEST(RefVariant, StaleTableElement) {
  WasmEdge::Configure Conf;
  WasmEdge::VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(StaleTableWasm));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  auto *Tab = VM.getActiveModule()->findTableExports("tab");
  ASSERT_NE(Tab, nullptr);
  auto Host = Runtime::Instance::FunctionInstance::create(
      std::make_unique<StaleSevenHost>());
  ASSERT_TRUE(Host);
  ASSERT_TRUE(Tab->setRefAddr(1, RefVariant::makeFunc(Host->get())));
  auto Run = [&](uint32_t I) -> Expect<uint32_t> {
    std::vector<ValVariant> Params = {I};
    EXPECTED_TRY(auto R,
                 VM.execute("call", Params,
                            std::vector<ValType>{ValType(TypeCode::I32)}));
    return R[0].first.get<uint32_t>();
  };
  auto Live = Run(0U);
  ASSERT_TRUE(Live);
  EXPECT_EQ(*Live, 42U);
  auto HostCall = Run(1U);
  ASSERT_TRUE(HostCall);
  EXPECT_EQ(*HostCall, 7U);
  Host->reset();
  auto Stale = Run(1U);
  ASSERT_FALSE(Stale);
  EXPECT_EQ(Stale.error(), ErrCode::Value::UninitializedElement);
}

const std::array<WasmEdge::Byte, 41> StaleThrowRefWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01,
    0x60, 0x01, 0x69, 0x00, 0x03, 0x02, 0x01, 0x00, 0x07, 0x0b, 0x01,
    0x07, 0x72, 0x65, 0x74, 0x68, 0x72, 0x6f, 0x77, 0x00, 0x00, 0x0a,
    0x07, 0x01, 0x05, 0x00, 0x20, 0x00, 0x0a, 0x0b};

TEST(RefVariant, StaleException) {
  WasmEdge::Configure Conf;
  Conf.addProposal(Proposal::ExceptionHandling);
  WasmEdge::VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(StaleThrowRefWasm));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  alignas(16) static std::array<std::byte, 64> TagStorage{};
  auto ExnObj = Runtime::Instance::ExceptionInstance::create(
      reinterpret_cast<Runtime::Instance::TagInstance *>(TagStorage.data()),
      {});
  ASSERT_TRUE(ExnObj);
  std::vector<ValVariant> Params = {RefVariant::makeException(ExnObj->get())};
  ExnObj->reset();
  auto R = VM.execute("rethrow"sv, Params,
                      std::vector<ValType>{ValType(TypeCode::ExnRef)});
  ASSERT_FALSE(R);
  EXPECT_EQ(R.error(), ErrCode::Value::AccessNullException);
}

TEST(I31Encoding, Interpreter) {
  WasmEdge::Configure Conf;
  Conf.addProposal(Proposal::GC);
  WasmEdge::VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(I31Wasm));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  const ValType I32(TypeCode::I32);
  const ValType I31Null(TypeCode::RefNull, TypeCode::I31Ref);

  auto Mk = [&](uint32_t V) -> RefVariant {
    std::vector<ValVariant> Params = {V};
    auto R = VM.execute("mk", Params, std::vector<ValType>{I32});
    EXPECT_TRUE(R);
    if (!R) {
      return RefVariant();
    }
    return (*R)[0].first.get<RefVariant>();
  };
  // The 31-bit payload sits above a set low bit, and the upper half is zero.
  EXPECT_EQ(refWord(Mk(0U)), UINT64_C(1));
  EXPECT_FALSE(Mk(0U).isNull());
  EXPECT_EQ(refWord(Mk(0x40000000U)), UINT64_C(0x80000001));
  EXPECT_EQ(refWord(Mk(0xFFFFFFFFU)), UINT64_C(0xFFFFFFFF));

  auto Get = [&](std::string_view Name, uint32_t V) -> uint32_t {
    std::vector<ValVariant> Params = {Mk(V)};
    auto R = VM.execute(Name, Params, std::vector<ValType>{I31Null});
    EXPECT_TRUE(R);
    if (!R) {
      return 0U;
    }
    return (*R)[0].first.get<uint32_t>();
  };
  EXPECT_EQ(Get("get_s"sv, 0x40000000U), 0xC0000000U);
  EXPECT_EQ(Get("get_u"sv, 0x40000000U), 0x40000000U);
  EXPECT_EQ(Get("get_s"sv, 0x3FFFFFFFU), 0x3FFFFFFFU);
  EXPECT_EQ(Get("get_u"sv, 0xFFFFFFFFU), 0x7FFFFFFFU);

  auto Null = VM.execute("null_s");
  ASSERT_FALSE(Null);
  EXPECT_EQ(Null.error(), ErrCode::Value::AccessNullI31);

  std::vector<ValVariant> EqParams = {5U, 0x80000005U};
  auto Eq = VM.execute("eq", EqParams, std::vector<ValType>{I32, I32});
  ASSERT_TRUE(Eq);
  EXPECT_EQ((*Eq)[0].first.get<uint32_t>(), 1U);
}

TEST(GCData, Interpreter) {
  WasmEdge::Configure Conf;
  Conf.addProposal(Proposal::GC);
  WasmEdge::VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(GCDataWasm));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  const ValType I32(TypeCode::I32);

  auto Run = [&](std::string_view Name, uint32_t V) -> Expect<uint32_t> {
    std::vector<ValVariant> Params = {V};
    EXPECTED_TRY(auto R, VM.execute(Name, Params, std::vector<ValType>{I32}));
    return R[0].first.get<uint32_t>();
  };
  auto Len = Run("len64"sv, 3U);
  ASSERT_TRUE(Len);
  EXPECT_EQ(*Len, 3U);
  auto Big = Run("len64"sv, 0xFFFFFFFFU);
  ASSERT_FALSE(Big);
  EXPECT_EQ(Big.error(), ErrCode::Value::RefHeapFull);

  auto S = Run("get_s"sv, 0x80U);
  ASSERT_TRUE(S);
  EXPECT_EQ(*S, 0xFFFFFF80U);
  auto U = Run("get_u"sv, 0x1FFU);
  ASSERT_TRUE(U);
  EXPECT_EQ(*U, 0xFFU);

  auto Empty = VM.execute("empty");
  ASSERT_TRUE(Empty);
  EXPECT_EQ((*Empty)[0].first.get<uint32_t>(), 1U);
}

AST::SubType makeFuncType(std::vector<ValType> Params) {
  return AST::SubType(AST::FunctionType(Params, {}));
}

AST::SubType makeStructType(std::vector<ValType> Fields,
                            std::vector<uint32_t> Supers = {},
                            bool Final = true) {
  std::vector<AST::FieldType> FTypes;
  for (const auto &Field : Fields) {
    FTypes.emplace_back(Field, ValMut::Const);
  }
  AST::SubType Type;
  Type.getCompositeType().setStructType(std::move(FTypes));
  Type.getSuperTypeIndices() = std::move(Supers);
  Type.setFinal(Final);
  return Type;
}

Expect<uint32_t> registerLone(Runtime::CanonicalTypeTable &Table,
                              const AST::SubType &Type, uint32_t Start,
                              Span<const uint32_t> ModuleIds = {}) {
  const AST::SubType *Group[] = {&Type};
  return Table.registerRecGroup(Group, Start, ModuleIds);
}

TEST(CanonicalTypeTable, EqualLoneTypes) {
  Runtime::CanonicalTypeTable Table;
  const auto A = makeFuncType({ValType(TypeCode::I32)});
  const auto B = makeFuncType({ValType(TypeCode::I32)});
  auto IdA = registerLone(Table, A, 0U);
  auto IdB = registerLone(Table, B, 3U);
  ASSERT_TRUE(IdA);
  ASSERT_TRUE(IdB);
  EXPECT_EQ(*IdA, *IdB);
  EXPECT_EQ(Table.size(), 1U);
}

TEST(CanonicalTypeTable, DistinctTypes) {
  Runtime::CanonicalTypeTable Table;
  auto IdA = registerLone(Table, makeFuncType({ValType(TypeCode::I32)}), 0U);
  auto IdB = registerLone(Table, makeFuncType({ValType(TypeCode::I64)}), 0U);
  ASSERT_TRUE(IdA);
  ASSERT_TRUE(IdB);
  EXPECT_NE(*IdA, *IdB);
  EXPECT_EQ(Table.size(), 2U);
}

TEST(CanonicalTypeTable, RecGroups) {
  Runtime::CanonicalTypeTable Table;
  auto MakeGroup = [](uint32_t Start, uint32_t Second) {
    std::array<AST::SubType, 2> Group = {
        makeStructType({ValType(TypeCode::RefNull, Start + 1U)}),
        makeStructType({ValType(TypeCode::RefNull, Second)})};
    Group[0].setRecursiveInfo(0U, 2U);
    Group[1].setRecursiveInfo(1U, 2U);
    return Group;
  };
  const auto First = MakeGroup(0U, 0U);
  const auto Second = MakeGroup(5U, 5U);
  const AST::SubType *FirstPtrs[] = {&First[0], &First[1]};
  const AST::SubType *SecondPtrs[] = {&Second[0], &Second[1]};
  const uint32_t Outer[] = {0U, 0U, 0U, 0U, 0U};
  auto IdA = Table.registerRecGroup(FirstPtrs, 0U, {});
  auto IdB = Table.registerRecGroup(SecondPtrs, 5U, Outer);
  ASSERT_TRUE(IdA);
  ASSERT_TRUE(IdB);
  EXPECT_EQ(*IdA, *IdB);
  EXPECT_EQ(Table.size(), 2U);

  const auto Other = MakeGroup(5U, 0U);
  const AST::SubType *OtherPtrs[] = {&Other[0], &Other[1]};
  auto IdC = Table.registerRecGroup(OtherPtrs, 5U, Outer);
  ASSERT_TRUE(IdC);
  EXPECT_NE(*IdC, *IdA);
  EXPECT_EQ(Table.size(), 4U);
}

TEST(CanonicalTypeTable, OuterReference) {
  Runtime::CanonicalTypeTable Table;
  auto FuncId = registerLone(Table, makeFuncType({}), 0U);
  ASSERT_TRUE(FuncId);
  const uint32_t ModA[] = {*FuncId};
  const uint32_t ModB[] = {*FuncId + 7U, *FuncId + 9U, *FuncId};
  const auto A = makeStructType({ValType(TypeCode::Ref, 0U)});
  const auto B = makeStructType({ValType(TypeCode::Ref, 2U)});
  auto IdA = registerLone(Table, A, 1U, ModA);
  auto IdB = registerLone(Table, B, 3U, ModB);
  ASSERT_TRUE(IdA);
  ASSERT_TRUE(IdB);
  EXPECT_EQ(*IdA, *IdB);
  const auto &Stored = Table.getType(*IdA);
  ASSERT_EQ(Stored.getCompositeType().getFieldTypes().size(), 1U);
  EXPECT_EQ(Stored.getCompositeType()
                .getFieldTypes()[0]
                .getStorageType()
                .getTypeIndex(),
            *FuncId);
}

TEST(CanonicalTypeTable, SubTypes) {
  Runtime::CanonicalTypeTable Table;
  auto IdA = registerLone(Table, makeStructType({}, {}, false), 0U);
  ASSERT_TRUE(IdA);
  const uint32_t Mod[] = {*IdA};
  auto IdB = registerLone(
      Table, makeStructType({ValType(TypeCode::I32)}, {0U}, true), 1U, Mod);
  ASSERT_TRUE(IdB);
  EXPECT_TRUE(Table.isSubType(*IdA, *IdB));
  EXPECT_FALSE(Table.isSubType(*IdB, *IdA));
  EXPECT_TRUE(Table.isSubType(*IdA, *IdA));
}

TEST(CanonicalTypeTable, FieldLayout) {
  using Table = Runtime::CanonicalTypeTable;
  const ValType AnyRef(TypeCode::RefNull, TypeCode::AnyRef);
  EXPECT_EQ(Table::getFieldSize(ValType(TypeCode::I8)), 1U);
  EXPECT_EQ(Table::getFieldSize(ValType(TypeCode::I16)), 2U);
  EXPECT_EQ(Table::getFieldSize(ValType(TypeCode::I32)), 4U);
  EXPECT_EQ(Table::getFieldSize(ValType(TypeCode::F32)), 4U);
  EXPECT_EQ(Table::getFieldSize(ValType(TypeCode::I64)), 8U);
  EXPECT_EQ(Table::getFieldSize(ValType(TypeCode::F64)), 8U);
  EXPECT_EQ(Table::getFieldSize(ValType(TypeCode::V128)), 16U);
  EXPECT_EQ(Table::getFieldSize(AnyRef), 16U);

  Table Types;
  auto MixId = registerLone(
      Types,
      makeStructType({ValType(TypeCode::I8), ValType(TypeCode::I32),
                      ValType(TypeCode::I8), AnyRef, ValType(TypeCode::V128),
                      ValType(TypeCode::I16)}),
      0U);
  ASSERT_TRUE(MixId);
  const auto Mixed = Types.getStructLayout(*MixId);
  EXPECT_EQ(std::vector<uint32_t>(Mixed.FieldPositions.begin(),
                                  Mixed.FieldPositions.end()),
            (std::vector<uint32_t>{0U, 4U, 8U, 16U, 32U, 48U}));
  EXPECT_EQ(Mixed.PayloadSize, 50U);

  auto EmptyId = registerLone(Types, makeStructType({}), 1U);
  ASSERT_TRUE(EmptyId);
  const auto Empty = Types.getStructLayout(*EmptyId);
  EXPECT_TRUE(Empty.FieldPositions.empty());
  EXPECT_EQ(Empty.PayloadSize, 0U);

  auto SuperId = registerLone(
      Types,
      makeStructType({ValType(TypeCode::I8), ValType(TypeCode::I32)}, {},
                     false),
      2U);
  ASSERT_TRUE(SuperId);
  const uint32_t Mod[] = {*MixId, *EmptyId, *SuperId};
  auto SubId = registerLone(
      Types,
      makeStructType({ValType(TypeCode::I8), ValType(TypeCode::I32),
                      ValType(TypeCode::I64)},
                     {2U}),
      3U, Mod);
  ASSERT_TRUE(SubId);
  const auto Super = Types.getStructLayout(*SuperId);
  const auto Sub = Types.getStructLayout(*SubId);
  EXPECT_EQ(std::vector<uint32_t>(Sub.FieldPositions.begin(),
                                  Sub.FieldPositions.end()),
            (std::vector<uint32_t>{0U, 4U, 8U}));
  EXPECT_EQ(Sub.PayloadSize, 16U);
  EXPECT_EQ(std::vector<uint32_t>(Super.FieldPositions.begin(),
                                  Super.FieldPositions.end()),
            (std::vector<uint32_t>{0U, 4U}));
  EXPECT_EQ(Super.PayloadSize, 8U);

  AST::SubType Arr;
  Arr.getCompositeType().setArrayType(
      AST::FieldType(ValType(TypeCode::I64), ValMut::Var));
  auto ArrId = registerLone(Types, Arr, 4U);
  ASSERT_TRUE(ArrId);
  EXPECT_TRUE(Types.getStructLayout(*ArrId).FieldPositions.empty());
  auto FuncId = registerLone(Types, makeFuncType({ValType(TypeCode::I32)}), 5U);
  ASSERT_TRUE(FuncId);
  EXPECT_TRUE(Types.getStructLayout(*FuncId).FieldPositions.empty());
}

TEST(CanonicalTypeTable, BadReference) {
  Runtime::CanonicalTypeTable Table;
  auto Id = registerLone(Table, makeStructType({ValType(TypeCode::Ref, 4U)}),
                         1U, Span<const uint32_t>{});
  ASSERT_FALSE(Id);
  EXPECT_EQ(Id.error(), ErrCode::Value::IncompatibleImportType);
  EXPECT_EQ(Table.size(), 0U);
}

TEST(CanonicalTypeTable, Cap) {
  Runtime::CanonicalTypeTable Table(2U);
  ASSERT_TRUE(registerLone(Table, makeFuncType({ValType(TypeCode::I32)}), 0U));
  ASSERT_TRUE(registerLone(Table, makeFuncType({ValType(TypeCode::I64)}), 0U));
  auto Full = registerLone(Table, makeFuncType({ValType(TypeCode::F32)}), 0U);
  ASSERT_FALSE(Full);
  EXPECT_EQ(Full.error(), ErrCode::Value::TypeTableFull);
  EXPECT_TRUE(registerLone(Table, makeFuncType({ValType(TypeCode::I64)}), 0U));
}

std::array<WasmEdge::Byte, 48> TypesWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x15, 0x02, 0x4e,
    0x02, 0x50, 0x00, 0x5f, 0x01, 0x63, 0x01, 0x00, 0x50, 0x00, 0x5f, 0x01,
    0x63, 0x00, 0x00, 0x60, 0x01, 0x7f, 0x00, 0x03, 0x02, 0x01, 0x02, 0x07,
    0x05, 0x01, 0x01, 0x66, 0x00, 0x00, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b};

std::array<WasmEdge::Byte, 35> RefTestAWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01, 0x60,
    0x01, 0x7f, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01,
    0x66, 0x00, 0x00, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x20, 0x00, 0x0b};

std::array<WasmEdge::Byte, 48> RefTestBWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x03, 0x5f,
    0x00, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x60, 0x01, 0x70, 0x01, 0x7f, 0x03,
    0x02, 0x01, 0x02, 0x07, 0x08, 0x01, 0x04, 0x74, 0x65, 0x73, 0x74, 0x00,
    0x00, 0x0a, 0x09, 0x01, 0x07, 0x00, 0x20, 0x00, 0xfb, 0x14, 0x01, 0x0b};

class I32Sink : public Runtime::HostFunction<I32Sink> {
public:
  Expect<void> body(const Runtime::CallingFrame &, uint32_t) { return {}; }
};

class I32Echo : public Runtime::HostFunction<I32Echo> {
public:
  Expect<uint32_t> body(const Runtime::CallingFrame &, uint32_t Value) {
    return Value;
  }
};

TEST(CanonicalTypeTable, Modules) {
  WasmEdge::Configure Conf;
  Conf.addProposal(Proposal::GC);
  WasmEdge::VM::VM VM1(Conf);
  WasmEdge::VM::VM VM2(Conf);
  for (auto *VM : {&VM1, &VM2}) {
    ASSERT_TRUE(VM->loadWasm(TypesWasm));
    ASSERT_TRUE(VM->validate());
    ASSERT_TRUE(VM->instantiate());
  }
  const auto *Mod1 = VM1.getActiveModule();
  const auto *Mod2 = VM2.getActiveModule();
  ASSERT_NE(Mod1, nullptr);
  ASSERT_NE(Mod2, nullptr);
  for (uint32_t I = 0; I < 3; ++I) {
    EXPECT_EQ(Mod1->getCanonicalTypeId(I), Mod2->getCanonicalTypeId(I));
  }
  EXPECT_EQ(Mod1->getCanonicalTypeId(1), Mod1->getCanonicalTypeId(0) + 1U);

  Runtime::Instance::ModuleInstance Host("host"sv);
  ASSERT_TRUE(Host.addHostFunc("sink"sv, std::make_unique<I32Sink>()));
  EXPECT_EQ(Host.getCanonicalTypeId(0), Mod1->getCanonicalTypeId(2));
}

TEST(CanonicalTypeTable, RefTest) {
  WasmEdge::Configure Conf;
  Conf.addProposal(Proposal::GC);
  WasmEdge::VM::VM VM(Conf);
  ASSERT_TRUE(VM.registerModule("a"sv, Span<const Byte>(RefTestAWasm)));
  ASSERT_TRUE(VM.loadWasm(RefTestBWasm));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  const auto *ModA = VM.getStoreManager().findModule("a"sv);
  ASSERT_NE(ModA, nullptr);
  const auto *Func = ModA->findFuncExports("f"sv);
  ASSERT_NE(Func, nullptr);

  auto Test = [&](const Runtime::Instance::FunctionInstance *F) -> uint32_t {
    std::vector<ValVariant> Params = {RefVariant::makeFunc(F)};
    auto R = VM.execute("test"sv, Params,
                        std::vector<ValType>{ValType(TypeCode::FuncRef)});
    EXPECT_TRUE(R);
    if (!R) {
      return 0U;
    }
    return (*R)[0].first.get<uint32_t>();
  };
  EXPECT_EQ(Test(Func), 1U);
  auto Standalone =
      Runtime::Instance::FunctionInstance::create(std::make_unique<I32Echo>());
  ASSERT_TRUE(Standalone);
  EXPECT_EQ(Test(Standalone->get()), 1U);
}

TEST(RefVariant, FunctionMatchesOwnType) {
  Runtime::Instance::ModuleInstance Host("host"sv);
  ASSERT_TRUE(Host.addHostFunc("echo"sv, std::make_unique<I32Echo>()));
  ASSERT_TRUE(Host.addHostFunc("nop"sv, std::make_unique<NopHost>()));
  const auto *Nop = Host.findFuncExports("nop"sv);
  ASSERT_NE(Nop, nullptr);
  ASSERT_EQ(Nop->getTypeIndex(), 1U);
  const auto Forged = RefVariant::makeFunc(ValType(TypeCode::Ref, 0U), Nop);
  EXPECT_FALSE(
      Runtime::Matcher::matchRef(&Host, ValType(TypeCode::Ref, 0U), Forged));
  EXPECT_TRUE(
      Runtime::Matcher::matchRef(&Host, ValType(TypeCode::Ref, 1U), Forged));
}

std::array<WasmEdge::Byte, 41> RefTestFuncWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01,
    0x60, 0x01, 0x70, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x07, 0x08,
    0x01, 0x04, 0x74, 0x65, 0x73, 0x74, 0x00, 0x00, 0x0a, 0x09, 0x01,
    0x07, 0x00, 0x20, 0x00, 0xfb, 0x14, 0x70, 0x0b};

class TypedRefHost : public Runtime::HostFunctionBase {
public:
  TypedRefHost() : Runtime::HostFunctionBase(0) {
    DefType.getCompositeType().getFuncType().getParamTypes().push_back(
        ValType(TypeCode::Ref, 5U));
  }
  Expect<void> run(const Runtime::CallingFrame &, Span<const ValVariant>,
                   Span<ValVariant>) override {
    return {};
  }
};

TEST(CanonicalTypeTable, StandaloneHostFunction) {
  auto Standalone =
      Runtime::Instance::FunctionInstance::create(std::make_unique<I32Echo>());
  ASSERT_TRUE(Standalone);
  const auto Id = (*Standalone)->getHostCanonicalTypeId();
  ASSERT_TRUE(Id.has_value());
  Runtime::Instance::ModuleInstance Host("host"sv);
  ASSERT_TRUE(Host.addHostFunc("echo"sv, std::make_unique<I32Echo>()));
  EXPECT_EQ(*Id, Host.getCanonicalTypeId(0));

  auto Typed = Runtime::Instance::FunctionInstance::create(
      std::make_unique<TypedRefHost>());
  ASSERT_TRUE(Typed);
  EXPECT_FALSE((*Typed)->getHostCanonicalTypeId().has_value());
  WasmEdge::Configure Conf;
  Conf.addProposal(Proposal::GC);
  WasmEdge::VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(RefTestFuncWasm));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  std::vector<ValVariant> Params = {RefVariant::makeFunc(Typed->get())};
  auto R = VM.execute("test"sv, Params,
                      std::vector<ValType>{ValType(TypeCode::FuncRef)});
  ASSERT_TRUE(R);
  EXPECT_EQ((*R)[0].first.get<uint32_t>(), 1U);
}

std::array<WasmEdge::Byte, 46> AsyncWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
    0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07,
    0x0a, 0x01, 0x06, 0x5f, 0x73, 0x74, 0x61, 0x72, 0x74, 0x00, 0x00, 0x0a,
    0x09, 0x01, 0x07, 0x00, 0x03, 0x40, 0x0c, 0x00, 0x0b, 0x0b};

TEST(AsyncRunWsmFile, InterruptTest) {
  WasmEdge::Configure Conf;
  WasmEdge::VM::VM VM(Conf);
  {
    auto Timeout =
        std::chrono::system_clock::now() + std::chrono::milliseconds(1);
    auto AsyncResult = VM.asyncRunWasmFile(AsyncWasm, "_start");
    EXPECT_FALSE(AsyncResult.waitUntil(Timeout));
    AsyncResult.cancel();
    auto Result = AsyncResult.get();
    EXPECT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::Interrupted);
  }
  {
    auto Timeout = std::chrono::milliseconds(1);
    auto AsyncResult = VM.asyncRunWasmFile(AsyncWasm, "_start");
    EXPECT_FALSE(AsyncResult.waitFor(Timeout));
    AsyncResult.cancel();
    auto Result = AsyncResult.get();
    EXPECT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::Interrupted);
  }
}

TEST(AsyncExecute, InterruptTest) {
  WasmEdge::Configure Conf;
  WasmEdge::VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(AsyncWasm));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  {
    auto Timeout =
        std::chrono::system_clock::now() + std::chrono::milliseconds(1);
    auto AsyncResult = VM.asyncExecute("_start");
    EXPECT_FALSE(AsyncResult.waitUntil(Timeout));
    AsyncResult.cancel();
    auto Result = AsyncResult.get();
    EXPECT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::Interrupted);
  }
  {
    auto Timeout = std::chrono::milliseconds(1);
    auto AsyncResult = VM.asyncExecute("_start");
    EXPECT_FALSE(AsyncResult.waitFor(Timeout));
    AsyncResult.cancel();
    auto Result = AsyncResult.get();
    EXPECT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::Interrupted);
  }
}

TEST(AsyncInvoke, InterruptTest) {
  WasmEdge::Configure Conf;
  WasmEdge::Loader::Loader LoadEngine(Conf);
  WasmEdge::Validator::Validator ValidEngine(Conf);
  WasmEdge::Executor::Executor ExecEngine(Conf);
  WasmEdge::Runtime::StoreManager Store;

  auto AST = LoadEngine.parseModule(AsyncWasm);
  ASSERT_TRUE(AST);
  ASSERT_TRUE(ValidEngine.validate(**AST));
  auto Module = ExecEngine.instantiateModule(Store, **AST);
  ASSERT_TRUE(Module);
  auto FuncInst = (*Module)->findFuncExports("_start");
  ASSERT_NE(FuncInst, nullptr);
  {
    auto Timeout =
        std::chrono::system_clock::now() + std::chrono::milliseconds(1);
    auto AsyncResult = ExecEngine.asyncInvoke(FuncInst, {}, {});
    EXPECT_FALSE(AsyncResult.waitUntil(Timeout));
    AsyncResult.cancel();
    auto Result = AsyncResult.get();
    EXPECT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::Interrupted);
  }
  {
    auto Timeout = std::chrono::milliseconds(1);
    auto AsyncResult = ExecEngine.asyncInvoke(FuncInst, {}, {});
    EXPECT_FALSE(AsyncResult.waitFor(Timeout));
    AsyncResult.cancel();
    auto Result = AsyncResult.get();
    EXPECT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::Interrupted);
  }
}

TEST(VM, MultipleVM) {
  WasmEdge::Configure Conf;
  WasmEdge::VM::VM VM1(Conf);
  WasmEdge::VM::VM VM2(Conf);
  std::array<WasmEdge::Byte, 36> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
      0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x07, 0x0a, 0x01, 0x06, 0x5f, 0x73,
      0x74, 0x61, 0x72, 0x74, 0x00, 0x00, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b};
  ASSERT_TRUE(VM1.loadWasm(Wasm));
  ASSERT_TRUE(VM1.validate());
  ASSERT_TRUE(VM1.instantiate());
  ASSERT_TRUE(VM2.loadWasm(Wasm));
  ASSERT_TRUE(VM2.validate());
  ASSERT_TRUE(VM2.instantiate());
  auto Result1 = VM1.execute("_start");
  auto Result2 = VM2.execute("_start");
  EXPECT_TRUE(Result1);
  EXPECT_TRUE(Result2);
}

// Reader of the coredump custom section content.
class CoredumpReader {
public:
  CoredumpReader(WasmEdge::Span<const WasmEdge::Byte> C) noexcept
      : Content(C) {}

  uint8_t readByte() noexcept {
    if (Pos >= Content.size()) {
      Failed = true;
      return 0;
    }
    return Content[Pos++];
  }

  uint32_t readU32() noexcept {
    uint32_t Result = 0;
    uint32_t Shift = 0;
    while (Pos < Content.size()) {
      const uint8_t B = Content[Pos++];
      Result |= static_cast<uint32_t>(B & 0x7FU) << Shift;
      if ((B & 0x80U) == 0) {
        return Result;
      }
      Shift += 7;
    }
    Failed = true;
    return 0;
  }

  uint64_t readU64() noexcept {
    uint64_t Result = 0;
    for (uint32_t Shift = 0; Shift < 64; Shift += 7) {
      const auto B = readByte();
      if (Failed || (Shift == 63 && B > 1)) {
        Failed = true;
        return 0;
      }
      Result |= static_cast<uint64_t>(B & 0x7FU) << Shift;
      if ((B & 0x80U) == 0) {
        return Result;
      }
    }
    Failed = true;
    return 0;
  }

  template <typename T> void expectType(const T &Type) {
    std::vector<Byte> Bytes;
    Loader::Serializer().serializeType(Type, Bytes);
    for (const auto B : Bytes) {
      EXPECT_EQ(readByte(), B);
    }
  }

  std::array<uint32_t, 3> readRef() noexcept {
    const auto Tag = readByte();
    if (Tag == 1) {
      const auto Instance = readU32();
      return {Tag, Instance, readU32()};
    }
    if (Tag > 2) {
      Failed = true;
    }
    return {Tag, 0, 0};
  }

  const Runtime::Instance::FunctionInstance *readFunction(
      Span<const Runtime::Instance::ModuleInstance *const> Modules) noexcept {
    const auto Ref = readRef();
    if (Ref[0] == 0) {
      return nullptr;
    }
    if (Ref[0] != 1 || Ref[1] >= Modules.size()) {
      Failed = true;
      return nullptr;
    }
    const auto Functions = Modules[Ref[1]]->getFunctionInstances();
    if (Ref[2] >= Functions.size()) {
      Failed = true;
      return nullptr;
    }
    return Functions[Ref[2]];
  }

  std::string readName() noexcept {
    const uint32_t Size = readU32();
    if (Pos + Size > Content.size()) {
      Failed = true;
      return {};
    }
    std::string Result(reinterpret_cast<const char *>(&Content[Pos]), Size);
    Pos += Size;
    return Result;
  }

  // Read a fixed width little endian integer of the wasmgdb dialect.
  template <typename T> T readFixed() noexcept {
    static_assert(std::is_integral_v<T>);
    if (Pos + sizeof(T) > Content.size()) {
      Failed = true;
      return 0;
    }
    T Result = 0;
    std::memcpy(&Result, &Content[Pos], sizeof(Result));
    Pos += sizeof(T);
    return Result;
  }

  int64_t readS64() noexcept {
    int64_t Result = 0;
    uint32_t Shift = 0;
    while (Pos < Content.size()) {
      const uint8_t B = Content[Pos++];
      Result |= static_cast<int64_t>(B & 0x7FU) << Shift;
      Shift += 7;
      if ((B & 0x80U) == 0) {
        if (Shift < 64 && (B & 0x40U) != 0) {
          Result |= -(INT64_C(1) << Shift);
        }
        return Result;
      }
    }
    Failed = true;
    return 0;
  }

  // Read one `value` and return its type tag. The canonical encoding of the
  // format uses LEB128 integers, wasmgdb expects fixed width integers.
  uint8_t readValue(bool ForWasmgdb, int64_t &Out) noexcept {
    const uint8_t Type = readByte();
    switch (Type) {
    case 0x01:
      Out = 0;
      return Type;
    case 0x7F:
      Out = ForWasmgdb ? readFixed<int32_t>() : readS64();
      return Type;
    case 0x7E:
      Out = ForWasmgdb ? readFixed<int64_t>() : readS64();
      return Type;
    case 0x7D:
      readFixed<int32_t>();
      Out = 0;
      return Type;
    case 0x7C:
      readFixed<int64_t>();
      Out = 0;
      return Type;
    default:
      Failed = true;
      return Type;
    }
  }

  bool isFailed() const noexcept { return Failed; }
  bool isEnd() const noexcept { return Pos == Content.size(); }

private:
  WasmEdge::Span<const WasmEdge::Byte> Content;
  size_t Pos = 0;
  bool Failed = false;
};

const AST::CustomSection *findCustomSection(const AST::Module &Mod,
                                            std::string_view Name) noexcept {
  for (const auto &Sec : Mod.getCustomSections()) {
    if (Sec.getName() == Name) {
      return &Sec;
    }
  }
  return nullptr;
}

// Restore the working directory when leaving the scope.
class ScopedWorkingDirectory {
public:
  ScopedWorkingDirectory(const std::filesystem::path &Path)
      : Origin(std::filesystem::current_path()) {
    std::filesystem::current_path(Path);
  }
  ~ScopedWorkingDirectory() {
    std::error_code Error;
    std::filesystem::current_path(Origin, Error);
  }

private:
  std::filesystem::path Origin;
};

// (module
//   (memory (export "mem") 1)
//   (global $g (mut i32) (i32.const 42))
//   (global $h f64 (f64.const 3.5))
//   (func $inner (param i32) (result i32)
//     (local i64)
//     i32.const 7
//     local.get 0
//     i32.const 0
//     i32.store
//     drop
//     local.get 0)
//   (func (export "access_out_of_bounds") (result i32)
//     i32.const 16
//     i32.const 0xcafe
//     i32.store
//     i32.const 0x4522f0
//     call $inner))
std::array<WasmEdge::Byte, 147> CoredumpWasm{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0a, 0x02, 0x60,
    0x01, 0x7f, 0x01, 0x7f, 0x60, 0x00, 0x01, 0x7f, 0x03, 0x03, 0x02, 0x00,
    0x01, 0x05, 0x03, 0x01, 0x00, 0x01, 0x06, 0x12, 0x02, 0x7f, 0x01, 0x41,
    0x2a, 0x0b, 0x7c, 0x00, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0c,
    0x40, 0x0b, 0x07, 0x1e, 0x02, 0x03, 0x6d, 0x65, 0x6d, 0x02, 0x00, 0x14,
    0x61, 0x63, 0x63, 0x65, 0x73, 0x73, 0x5f, 0x6f, 0x75, 0x74, 0x5f, 0x6f,
    0x66, 0x5f, 0x62, 0x6f, 0x75, 0x6e, 0x64, 0x73, 0x00, 0x01, 0x0a, 0x25,
    0x02, 0x10, 0x01, 0x01, 0x7e, 0x41, 0x07, 0x20, 0x00, 0x41, 0x00, 0x36,
    0x02, 0x00, 0x1a, 0x20, 0x00, 0x0b, 0x12, 0x00, 0x41, 0x10, 0x41, 0xfe,
    0x95, 0x03, 0x36, 0x02, 0x00, 0x41, 0xf0, 0xc5, 0x94, 0x02, 0x10, 0x00,
    0x0b, 0x00, 0x18, 0x04, 0x6e, 0x61, 0x6d, 0x65, 0x01, 0x08, 0x01, 0x00,
    0x05, 0x69, 0x6e, 0x6e, 0x65, 0x72, 0x07, 0x07, 0x02, 0x00, 0x01, 0x67,
    0x01, 0x01, 0x68};

// Trap the module in an empty directory and parse the generated coredump.
void runCoredump(bool ForWasmgdb, AST::Module &Output) {
  const auto TempDir =
      std::filesystem::temp_directory_path() /
      u8path("wasmedge-coredump-"s + std::to_string(ForWasmgdb));
  std::error_code Error;
  std::filesystem::remove_all(TempDir, Error);
  ASSERT_TRUE(std::filesystem::create_directories(TempDir, Error));

  {
    ScopedWorkingDirectory Guard(TempDir);
    WasmEdge::Configure Conf;
    Conf.getRuntimeConfigure().setEnableCoredump(true);
    Conf.getRuntimeConfigure().setCoredumpWasmgdb(ForWasmgdb);
    WasmEdge::VM::VM VM(Conf);
    ASSERT_TRUE(VM.loadWasm(CoredumpWasm));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());
    const auto Result = VM.execute("access_out_of_bounds"sv);
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }

  std::vector<std::filesystem::path> Dumps;
  for (const auto &Entry : std::filesystem::directory_iterator(TempDir)) {
    if (Entry.path().filename().string().rfind("coredump."s, 0) == 0) {
      Dumps.push_back(Entry.path());
    }
  }
  ASSERT_EQ(Dumps.size(), 1U);

  // The coredump must be a well-formed WASM module.
  WasmEdge::Configure LoadConf;
  WasmEdge::Loader::Loader LoadEngine(LoadConf);
  auto Mod = LoadEngine.parseModule(u8string(Dumps[0]));
  ASSERT_TRUE(Mod);
  Output = std::move(**Mod);
  std::filesystem::remove_all(TempDir, Error);
}

TEST(Coredump, Sections) {
  AST::Module Mod;
  ASSERT_NO_FATAL_FAILURE(runCoredump(false, Mod));

  ASSERT_EQ(Mod.getCustomSections().size(), 7U);
  for (const auto Name : {"wasmedge.tables"sv, "wasmedge.globals"sv}) {
    const auto *Section = findCustomSection(Mod, Name);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Reader(Section->getContent());
    EXPECT_EQ(Reader.readU32(), 1U);
    EXPECT_EQ(Reader.readU32(), 0U);
    EXPECT_FALSE(Reader.isFailed());
    EXPECT_TRUE(Reader.isEnd());
  }
  const auto *Extensions = findCustomSection(Mod, "wasmedge.instances"sv);
  ASSERT_NE(Extensions, nullptr);
  CoredumpReader ExtensionReader(Extensions->getContent());
  EXPECT_EQ(ExtensionReader.readU32(), 1U);
  EXPECT_EQ(ExtensionReader.readU32(), 1U);
  for (unsigned I = 0; I < 3; ++I) {
    EXPECT_EQ(ExtensionReader.readU32(), 0U);
  }
  EXPECT_FALSE(ExtensionReader.isFailed());
  EXPECT_TRUE(ExtensionReader.isEnd());

  ASSERT_EQ(Mod.getMemorySection().getContent().size(), 1U);
  EXPECT_EQ(Mod.getMemorySection().getContent()[0].getLimit().getMin(), 1U);

  // The runs of zeros of the linear memory are skipped, only the marker
  // written by the module is dumped.
  ASSERT_EQ(Mod.getDataSection().getContent().size(), 1U);
  const auto &Seg = Mod.getDataSection().getContent()[0];
  EXPECT_EQ(Seg.getMode(), AST::DataSegment::DataMode::Active);
  EXPECT_EQ(Seg.getIdx(), 0U);
  ASSERT_EQ(Seg.getExpr().getInstrs().size(), 2U);
  EXPECT_EQ(Seg.getExpr().getInstrs()[0].getOpCode(), OpCode::I32__const);
  EXPECT_EQ(Seg.getExpr().getInstrs()[0].getNum().get<int32_t>(), 16);
  ASSERT_EQ(Seg.getData().size(), 2U);
  EXPECT_EQ(Seg.getData()[0], 0xFE);
  EXPECT_EQ(Seg.getData()[1], 0xCA);

  // The globals are dumped as constant globals holding their current values.
  ASSERT_EQ(Mod.getGlobalSection().getContent().size(), 2U);
  const auto &GlobI32 = Mod.getGlobalSection().getContent()[0];
  EXPECT_EQ(GlobI32.getGlobalType().getValMut(), ValMut::Const);
  EXPECT_EQ(GlobI32.getGlobalType().getValType().getCode(), TypeCode::I32);
  ASSERT_EQ(GlobI32.getExpr().getInstrs().size(), 2U);
  EXPECT_EQ(GlobI32.getExpr().getInstrs()[0].getOpCode(), OpCode::I32__const);
  EXPECT_EQ(GlobI32.getExpr().getInstrs()[0].getNum().get<int32_t>(), 42);
  const auto &GlobF64 = Mod.getGlobalSection().getContent()[1];
  EXPECT_EQ(GlobF64.getGlobalType().getValMut(), ValMut::Const);
  ASSERT_EQ(GlobF64.getExpr().getInstrs().size(), 2U);
  EXPECT_EQ(GlobF64.getExpr().getInstrs()[0].getOpCode(), OpCode::F64__const);
  EXPECT_DOUBLE_EQ(GlobF64.getExpr().getInstrs()[0].getNum().get<double>(),
                   3.5);

  // core ::= customsec(0x0 executable-name:name)
  const auto *Core = findCustomSection(Mod, "core"sv);
  ASSERT_NE(Core, nullptr);
  CoredumpReader CoreReader(Core->getContent());
  EXPECT_EQ(CoreReader.readByte(), 0x00);
  CoreReader.readName();
  EXPECT_FALSE(CoreReader.isFailed());
  EXPECT_TRUE(CoreReader.isEnd());

  // coremodules ::= customsec(vec(0x0 module-name:name))
  const auto *CoreModules = findCustomSection(Mod, "coremodules"sv);
  ASSERT_NE(CoreModules, nullptr);
  CoredumpReader ModuleReader(CoreModules->getContent());
  ASSERT_EQ(ModuleReader.readU32(), 1U);
  EXPECT_EQ(ModuleReader.readByte(), 0x00);
  ModuleReader.readName();
  EXPECT_FALSE(ModuleReader.isFailed());
  EXPECT_TRUE(ModuleReader.isEnd());

  // coreinstances ::= customsec(vec(0x0 moduleidx memories:vec globals:vec))
  const auto *CoreInstances = findCustomSection(Mod, "coreinstances"sv);
  ASSERT_NE(CoreInstances, nullptr);
  CoredumpReader InstanceReader(CoreInstances->getContent());
  ASSERT_EQ(InstanceReader.readU32(), 1U);
  EXPECT_EQ(InstanceReader.readByte(), 0x00);
  EXPECT_EQ(InstanceReader.readU32(), 0U);
  ASSERT_EQ(InstanceReader.readU32(), 1U);
  EXPECT_EQ(InstanceReader.readU32(), 0U);
  ASSERT_EQ(InstanceReader.readU32(), 2U);
  EXPECT_EQ(InstanceReader.readU32(), 0U);
  EXPECT_EQ(InstanceReader.readU32(), 1U);
  EXPECT_FALSE(InstanceReader.isFailed());
  EXPECT_TRUE(InstanceReader.isEnd());
}

TEST(Coredump, StackFrames) {
  AST::Module Mod;
  ASSERT_NO_FATAL_FAILURE(runCoredump(false, Mod));

  const auto *CoreStack = findCustomSection(Mod, "corestack"sv);
  ASSERT_NE(CoreStack, nullptr);
  CoredumpReader Reader(CoreStack->getContent());
  EXPECT_EQ(Reader.readByte(), 0x00);
  EXPECT_EQ(Reader.readName(), "main"s);

  // The frames are listed from the youngest one to the oldest one, therefore
  // the trapping `$inner` comes before its caller.
  ASSERT_EQ(Reader.readU32(), 2U);

  int64_t Value = 0;
  EXPECT_EQ(Reader.readByte(), 0x00);
  EXPECT_EQ(Reader.readU32(), 0U);
  EXPECT_EQ(Reader.readU32(), 0U);
  // The code offset is relative to the first instruction of the function body,
  // the trapping `i32.store` of `$inner` follows three 2 byte instructions.
  EXPECT_EQ(Reader.readU32(), 6U);
  // `$inner` has one i32 parameter and one i64 local.
  ASSERT_EQ(Reader.readU32(), 2U);
  EXPECT_EQ(Reader.readValue(false, Value), 0x7F);
  EXPECT_EQ(Value, INT64_C(0x4522f0));
  EXPECT_EQ(Reader.readValue(false, Value), 0x7E);
  EXPECT_EQ(Value, INT64_C(0));
  // The operand stack values are untyped in the interpreter, hence they are
  // dumped as missing values.
  ASSERT_EQ(Reader.readU32(), 1U);
  EXPECT_EQ(Reader.readValue(false, Value), 0x01);

  EXPECT_EQ(Reader.readByte(), 0x00);
  EXPECT_EQ(Reader.readU32(), 0U);
  EXPECT_EQ(Reader.readU32(), 1U);
  // The `call` of the caller follows a 2 byte, a 4 byte, a 3 byte and a 5 byte
  // instruction.
  EXPECT_EQ(Reader.readU32(), 14U);
  EXPECT_EQ(Reader.readU32(), 0U);
  EXPECT_EQ(Reader.readU32(), 0U);

  EXPECT_FALSE(Reader.isFailed());
  EXPECT_TRUE(Reader.isEnd());
}

TEST(Coredump, Wasmgdb) {
  AST::Module Mod;
  ASSERT_NO_FATAL_FAILURE(runCoredump(true, Mod));
  EXPECT_TRUE(Mod.getTableSection().getContent().empty());
  for (const auto &Section : Mod.getCustomSections()) {
    EXPECT_NE(Section.getName().find("wasmedge."sv), 0U);
  }

  // The wasmgdb parser only reads the first data segment and pads it with the
  // offset, hence the whole memory must be dumped as a single segment.
  ASSERT_EQ(Mod.getDataSection().getContent().size(), 1U);
  const auto &Seg = Mod.getDataSection().getContent()[0];
  EXPECT_EQ(Seg.getExpr().getInstrs()[0].getNum().get<int32_t>(), 0);
  ASSERT_EQ(Seg.getData().size(), UINT32_C(65536));
  EXPECT_EQ(Seg.getData()[16], 0xFE);
  EXPECT_EQ(Seg.getData()[17], 0xCA);

  const auto *CoreStack = findCustomSection(Mod, "corestack"sv);
  ASSERT_NE(CoreStack, nullptr);
  CoredumpReader Reader(CoreStack->getContent());
  EXPECT_EQ(Reader.readByte(), 0x00);
  EXPECT_EQ(Reader.readName(), "main"s);
  ASSERT_EQ(Reader.readU32(), 2U);

  // The wasmgdb parser expects both vector sizes before the values and never
  // reads the operand stack, hence the operand stack must be empty.
  int64_t Value = 0;
  EXPECT_EQ(Reader.readByte(), 0x00);
  EXPECT_EQ(Reader.readU32(), 0U);
  EXPECT_EQ(Reader.readU32(), 0U);
  EXPECT_EQ(Reader.readU32(), 6U);
  ASSERT_EQ(Reader.readU32(), 2U);
  EXPECT_EQ(Reader.readU32(), 0U);
  EXPECT_EQ(Reader.readValue(true, Value), 0x7F);
  EXPECT_EQ(Value, INT64_C(0x4522f0));
  EXPECT_EQ(Reader.readValue(true, Value), 0x7E);
  EXPECT_EQ(Value, INT64_C(0));

  EXPECT_EQ(Reader.readByte(), 0x00);
  EXPECT_EQ(Reader.readU32(), 0U);
  EXPECT_EQ(Reader.readU32(), 1U);
  EXPECT_EQ(Reader.readU32(), 14U);
  EXPECT_EQ(Reader.readU32(), 0U);
  EXPECT_EQ(Reader.readU32(), 0U);

  EXPECT_FALSE(Reader.isFailed());
  EXPECT_TRUE(Reader.isEnd());
}

const std::array<Byte, 31> CoredumpModuleB{
    0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00, 0x05, 0x03, 0x01,
    0x00, 0x01, 0x06, 0x07, 0x01, 0x7F, 0x01, 0x41, 0xB4, 0x24, 0x0B,
    0x0B, 0x07, 0x01, 0x00, 0x41, 0x00, 0x0B, 0x01, 0x42};

// (module
//   (table 2 10 funcref) (memory 1)
//   (func $f0) (func $f1) (func $f2)
//   (elem (i32.const 0) $f0)
//   (elem funcref (ref.func $f1) (ref.func $f2))
//   (elem funcref (ref.func $f0))
//   (data "ab") (data "cd")
//   (func (export "setup")
//     (table.set (i32.const 1) (ref.func $f2))
//     (drop (table.grow (ref.null func) (i32.const 2)))
//     (table.init 1 (i32.const 2) (i32.const 0) (i32.const 2))
//     (elem.drop 2) (data.drop 1)))
const Byte CoredumpTablesWasm[]{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
    0x00, 0x00, 0x03, 0x05, 0x04, 0x00, 0x00, 0x00, 0x00, 0x04, 0x05, 0x01,
    0x70, 0x01, 0x02, 0x0a, 0x05, 0x03, 0x01, 0x00, 0x01, 0x07, 0x09, 0x01,
    0x05, 0x73, 0x65, 0x74, 0x75, 0x70, 0x00, 0x03, 0x09, 0x16, 0x03, 0x00,
    0x41, 0x00, 0x0b, 0x01, 0x00, 0x05, 0x70, 0x02, 0xd2, 0x01, 0x0b, 0xd2,
    0x02, 0x0b, 0x05, 0x70, 0x01, 0xd2, 0x00, 0x0b, 0x0c, 0x01, 0x02, 0x0a,
    0x2b, 0x04, 0x02, 0x00, 0x0b, 0x02, 0x00, 0x0b, 0x02, 0x00, 0x0b, 0x20,
    0x00, 0x41, 0x01, 0xd2, 0x02, 0x26, 0x00, 0xd0, 0x70, 0x41, 0x02, 0xfc,
    0x0f, 0x00, 0x1a, 0x41, 0x02, 0x41, 0x00, 0x41, 0x02, 0xfc, 0x0c, 0x01,
    0x00, 0xfc, 0x0d, 0x02, 0xfc, 0x09, 0x01, 0x0b, 0x0b, 0x09, 0x02, 0x01,
    0x02, 0x61, 0x62, 0x01, 0x02, 0x63, 0x64};

// (module
//   (table 2 10 funcref) (memory 1)
//   (global (mut funcref) (ref.null func)) (global i32 (i32.const 7))
//   (func $f0) (func $f1) (func $f2)
//   (elem (i32.const 0) $f0)
//   (elem funcref (ref.func $f1) (ref.func $f2))
//   (elem funcref (ref.func $f0))
//   (data "ab") (data "cd")
//   (func (export "setup")
//     (table.set (i32.const 1) (ref.func $f2))
//     (drop (table.grow (ref.null func) (i32.const 2)))
//     (table.init 1 (i32.const 2) (i32.const 0) (i32.const 2))
//     (elem.drop 2) (data.drop 1)
//     (i32.store (i32.const 1024) (i32.const 0xCAFE))
//     (global.set 0 (ref.func $f0))))
const Byte CoredumpReadBackWasm[]{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
    0x00, 0x00, 0x03, 0x05, 0x04, 0x00, 0x00, 0x00, 0x00, 0x04, 0x05, 0x01,
    0x70, 0x01, 0x02, 0x0a, 0x05, 0x03, 0x01, 0x00, 0x01, 0x06, 0x0b, 0x02,
    0x70, 0x01, 0xd0, 0x70, 0x0b, 0x7f, 0x00, 0x41, 0x07, 0x0b, 0x07, 0x09,
    0x01, 0x05, 0x73, 0x65, 0x74, 0x75, 0x70, 0x00, 0x03, 0x09, 0x16, 0x03,
    0x00, 0x41, 0x00, 0x0b, 0x01, 0x00, 0x05, 0x70, 0x02, 0xd2, 0x01, 0x0b,
    0xd2, 0x02, 0x0b, 0x05, 0x70, 0x01, 0xd2, 0x00, 0x0b, 0x0c, 0x01, 0x02,
    0x0a, 0x39, 0x04, 0x02, 0x00, 0x0b, 0x02, 0x00, 0x0b, 0x02, 0x00, 0x0b,
    0x2e, 0x00, 0x41, 0x01, 0xd2, 0x02, 0x26, 0x00, 0xd0, 0x70, 0x41, 0x02,
    0xfc, 0x0f, 0x00, 0x1a, 0x41, 0x02, 0x41, 0x00, 0x41, 0x02, 0xfc, 0x0c,
    0x01, 0x00, 0xfc, 0x0d, 0x02, 0xfc, 0x09, 0x01, 0x41, 0x80, 0x08, 0x41,
    0xfe, 0x95, 0x03, 0x36, 0x02, 0x00, 0xd2, 0x00, 0x24, 0x00, 0x0b, 0x0b,
    0x09, 0x02, 0x01, 0x02, 0x61, 0x62, 0x01, 0x02, 0x63, 0x64};

// (module
//   (type $f (func))
//   (func $f0)
//   (table (export "t") 1 (ref null $f))
//   (global (export "g") (mut (ref null $f)) (ref.null $f))
//   (elem declare func $f0)
//   (func (export "setup")
//     (table.set 0 (i32.const 0) (ref.func $f0))
//     (global.set 0 (ref.func $f0))))
const Byte CoredumpTypeOwnerWasm[]{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
    0x00, 0x00, 0x03, 0x03, 0x02, 0x00, 0x00, 0x04, 0x05, 0x01, 0x63, 0x00,
    0x00, 0x01, 0x06, 0x07, 0x01, 0x63, 0x00, 0x01, 0xd0, 0x00, 0x0b, 0x07,
    0x11, 0x03, 0x01, 0x74, 0x01, 0x00, 0x01, 0x67, 0x03, 0x00, 0x05, 0x73,
    0x65, 0x74, 0x75, 0x70, 0x00, 0x01, 0x09, 0x05, 0x01, 0x03, 0x00, 0x01,
    0x00, 0x0a, 0x11, 0x02, 0x02, 0x00, 0x0b, 0x0c, 0x00, 0x41, 0x00, 0xd2,
    0x00, 0x26, 0x00, 0xd2, 0x00, 0x24, 0x00, 0x0b};

// (module
//   (type $s (struct))
//   (type $f (func))
//   (import "owner" "t" (table 1 (ref null $f)))
//   (import "owner" "g" (global (mut (ref null $f)))))
const Byte CoredumpTypeImporterWasm[]{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x02,
    0x5f, 0x00, 0x60, 0x00, 0x00, 0x02, 0x1a, 0x02, 0x05, 0x6f, 0x77,
    0x6e, 0x65, 0x72, 0x01, 0x74, 0x01, 0x63, 0x01, 0x00, 0x01, 0x05,
    0x6f, 0x77, 0x6e, 0x65, 0x72, 0x01, 0x67, 0x03, 0x63, 0x01, 0x01};

class CoredumpState : public testing::Test {
protected:
  void SetUp() override {
    TempDir =
        std::filesystem::temp_directory_path() /
        u8path("wasmedge-coredump-state-"s +
               testing::UnitTest::GetInstance()->current_test_info()->name());
    std::error_code Error;
    std::filesystem::remove_all(TempDir, Error);
    ASSERT_TRUE(std::filesystem::create_directories(TempDir, Error));
    Path = TempDir / "state.core";
    Conf.addHostRegistration(HostRegistration::Wasi);
    Conf.getRuntimeConfigure().setEnableCoredump(true);
    VM = std::make_unique<WasmEdge::VM::VM>(Conf);
    ASSERT_TRUE(VM->registerModule("B"sv, CoredumpModuleB));
    ASSERT_TRUE(VM->loadWasm(CoredumpWasm));
  }

  void TearDown() override {
    std::error_code Error;
    std::filesystem::remove_all(TempDir, Error);
  }

  void instantiate() {
    ASSERT_TRUE(VM->validate());
    ASSERT_TRUE(VM->instantiate());
  }

  void generate(Coredump::Request Req, AST::Module &Output) {
    // The loader keeps the previous dump mapped, and Windows refuses to rewrite
    // a mapped file, so every dump gets its own name.
    Path = TempDir / ("state-"s + std::to_string(++Generated) + ".core");
    Req.Path = Path;
    const auto Result = Coredump::generate(Req);
    ASSERT_TRUE(Result);
    EXPECT_EQ(*Result, Path);
    EXPECT_TRUE(std::filesystem::exists(Path));
    auto Mod = VM->getLoader().parseModule(Path);
    ASSERT_TRUE(Mod);
    ASSERT_TRUE(VM->getValidator().validate(**Mod));
    Output = std::move(**Mod);
  }

  Configure Conf;
  std::unique_ptr<SpecTestModule> SpectestHost;
  std::unique_ptr<WasmEdge::VM::VM> VM;
  std::filesystem::path TempDir;
  std::filesystem::path Path;
  unsigned Generated = 0;
};

TEST_F(CoredumpState, RestorePreflight) {
  ASSERT_TRUE(VM->loadWasm(CoredumpReadBackWasm));
  ASSERT_NO_FATAL_FAILURE(instantiate());
  ASSERT_TRUE(VM->execute("setup"sv));
  auto *Active =
      const_cast<Runtime::Instance::ModuleInstance *>(VM->getActiveModule());
  const std::array Modules{Active};
  Coredump::Request Req;
  const std::array<const Runtime::Instance::ModuleInstance *, 1> Sources{
      Active};
  Req.Modules = Sources;
  AST::Module Dump;
  ASSERT_NO_FATAL_FAILURE(generate(Req, Dump));
  const auto Plan = Coredump::Detail::preflight({Modules, Path});
  ASSERT_TRUE(Plan);
  ASSERT_EQ(Plan->Memories.size(), 1U);
  EXPECT_EQ(Plan->Memories[0].Instance, Active->getMemoryInstances()[0]);
  EXPECT_EQ(Plan->Memories[0].Pages, 1U);
  ASSERT_EQ(Plan->Memories[0].Segments.size(), 1U);
  EXPECT_EQ(Plan->Memories[0].Segments[0].first, 1024U);
  ASSERT_EQ(Plan->Tables.size(), 1U);
  EXPECT_EQ(Plan->Tables[0].Refs.size(), 4U);
  EXPECT_EQ(Plan->Globals.size(), 2U);
  EXPECT_TRUE(Plan->DataDrops.empty());
  EXPECT_TRUE(Plan->ElemDrops.empty());
  const auto WrongCount = Coredump::Detail::preflight({{}, Path});
  ASSERT_FALSE(WrongCount);
  EXPECT_EQ(WrongCount.error(), ErrCode::Value::CoredumpMismatch);
  Req.ForWasmgdb = true;
  ASSERT_NO_FATAL_FAILURE(generate(Req, Dump));
  const auto Wasmgdb = Coredump::Detail::preflight({Modules, Path});
  ASSERT_FALSE(Wasmgdb);
  EXPECT_EQ(Wasmgdb.error(), ErrCode::Value::CoredumpMalformed);
}

TEST_F(CoredumpState, RestoreRoundTrip) {
  ASSERT_TRUE(VM->loadWasm(CoredumpReadBackWasm));
  ASSERT_NO_FATAL_FAILURE(instantiate());
  ASSERT_TRUE(VM->execute("setup"sv));
  auto *Active =
      const_cast<Runtime::Instance::ModuleInstance *>(VM->getActiveModule());
  const std::array Modules{Active};
  const std::array<const Runtime::Instance::ModuleInstance *, 1> Sources{
      Active};
  Coredump::Request Req;
  Req.Modules = Sources;
  AST::Module Dump;
  ASSERT_NO_FATAL_FAILURE(generate(Req, Dump));
  const auto Saved = Loader::Loader::loadFile(Path);
  ASSERT_TRUE(Saved);
  const auto SavedPath = Path;
  auto &Mem = *Active->getMemoryInstances()[0];
  auto &Table = *Active->getTableInstances()[0];
  for (const bool Grow : {true, false}) {
    if (Grow) {
      ASSERT_TRUE(Mem.growPage(2));
      ASSERT_TRUE(Table.growTable(2));
    } else {
      ASSERT_TRUE(Mem.shrinkPage(1));
      ASSERT_TRUE(Table.shrinkTable(3));
    }
    ASSERT_TRUE(Mem.fillBytes(0xA5, 0, Mem.getSize()));
    ASSERT_TRUE(
        Table.fillRefs(RefVariant(TypeCode::FuncRef), 0, Table.getSize()));
    Active->getGlobalInstances()[0]->setValue(RefVariant(TypeCode::FuncRef));
    Active->getGlobalInstances()[1]->setValue(uint32_t(99));
    ASSERT_TRUE(Coredump::restore({Modules, SavedPath}));
    ASSERT_NO_FATAL_FAILURE(generate(Req, Dump));
    const auto Restored = Loader::Loader::loadFile(Path);
    ASSERT_TRUE(Restored);
    EXPECT_EQ(*Saved, *Restored);
  }
  ASSERT_TRUE(Mem.growPage(2));
  const auto Bytes = Mem.getBytes(Mem.kPageSize, 2 * Mem.kPageSize);
  ASSERT_TRUE(Bytes);
  EXPECT_TRUE(
      std::all_of(Bytes->begin(), Bytes->end(), [](Byte B) { return B == 0; }));
}

TEST_F(CoredumpState, RestoreRejections) {
  ASSERT_TRUE(VM->loadWasm(CoredumpReadBackWasm));
  ASSERT_NO_FATAL_FAILURE(instantiate());
  ASSERT_TRUE(VM->execute("setup"sv));
  auto *Active =
      const_cast<Runtime::Instance::ModuleInstance *>(VM->getActiveModule());
  const std::array Modules{Active};
  const std::array<const Runtime::Instance::ModuleInstance *, 1> Sources{
      Active};
  Coredump::Request Req;
  Req.Modules = Sources;
  AST::Module Original;
  ASSERT_NO_FATAL_FAILURE(generate(Req, Original));
  auto &Memory = *Active->getMemoryInstances()[0];
  ASSERT_TRUE(Memory.fillBytes(0xA5, 0, Memory.getSize()));
  Active->getGlobalInstances()[1]->setValue(uint32_t(99));
  AST::Module Before;
  ASSERT_NO_FATAL_FAILURE(generate(Req, Before));
  const auto BeforeBytes = Loader::Loader::loadFile(Path);
  ASSERT_TRUE(BeforeBytes);
  using Edit = std::function<void(AST::Module &)>;
  const auto Custom = [](AST::Module &Dump,
                         std::string_view Name) -> std::vector<Byte> & {
    for (auto &Section : Dump.getCustomSections()) {
      if (Section.getName() == Name)
        return Section.getContent();
    }
    std::abort();
  };
  const std::vector<std::pair<ErrCode::Value, Edit>> Cases{
      {ErrCode::Value::CoredumpMalformed,
       [&](auto &D) { Custom(D, "wasmedge.tables")[0] = 2; }},
      {ErrCode::Value::CoredumpMalformed,
       [&](auto &D) { Custom(D, "wasmedge.instances")[0] = 2; }},
      {ErrCode::Value::CoredumpMalformed,
       [&](auto &D) { Custom(D, "wasmedge.globals")[0] = 2; }},
      {ErrCode::Value::CoredumpMalformed,
       [](auto &D) { D.getCustomSections().pop_back(); }},
      {ErrCode::Value::CoredumpMalformed,
       [](auto &D) {
         D.getCustomSections().push_back(D.getCustomSections().back());
       }},
      {ErrCode::Value::CoredumpMalformed,
       [&](auto &D) { Custom(D, "wasmedge.tables").pop_back(); }},
      {ErrCode::Value::CoredumpMalformed,
       [&](auto &D) { Custom(D, "wasmedge.instances").push_back(0); }},
      {ErrCode::Value::CoredumpMalformed,
       [&](auto &D) { Custom(D, "coreinstances")[4] = 9; }},
      {ErrCode::Value::CoredumpMalformed,
       [&](auto &D) { Custom(D, "wasmedge.globals").back() = 99; }},
      {ErrCode::Value::CoredumpMalformed,
       [](auto &D) {
         D.getDataSection().getContent()[0].getExpr().getInstrs()[0].setNum(
             uint32_t(65536));
       }},
      {ErrCode::Value::CoredumpMalformed,
       [](auto &D) {
         auto Seg = D.getDataSection().getContent()[0];
         D.getDataSection().getContent().push_back(Seg);
       }},
      {ErrCode::Value::CoredumpMismatch,
       [](auto &D) {
         D.getGlobalSection().getContent()[1].getGlobalType().setValType(
             TypeCode::I64);
       }},
      {ErrCode::Value::CoredumpMismatch,
       [&](auto &D) { Custom(D, "wasmedge.tables")[2] = 0x6F; }},
      {ErrCode::Value::CoredumpMismatch,
       [](auto &D) {
         D.getMemorySection().getContent()[0].getLimit().setMin(65537);
       }},
      {ErrCode::Value::CoredumpUnsupported,
       [&](auto &D) {
         auto &B = Custom(D, "wasmedge.globals");
         B.resize(6);
         B[5] = Coredump::kRefMissing;
       }},
      {ErrCode::Value::CoredumpUnsupported, [](auto &D) {
         D.getMemorySection().getContent()[0] =
             AST::MemoryType(AST::Limit(1, 3, false, true));
       }}};
  unsigned Case = 0;
  for (const auto &[Expected, Mutate] : Cases) {
    SCOPED_TRACE(Case++);
    auto Dump = Original;
    Mutate(Dump);
    const auto Bytes = Loader::Serializer().serializeModule(Dump);
    ASSERT_TRUE(Bytes);
    const auto InputPath = TempDir / "invalid.core";
    {
      std::ofstream Output(InputPath, std::ios::binary);
      Output.write(reinterpret_cast<const char *>(Bytes->data()),
                   static_cast<std::streamsize>(Bytes->size()));
      ASSERT_TRUE(Output.good());
    }
    const auto Result = Coredump::restore({Modules, InputPath});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), Expected);
    AST::Module After;
    ASSERT_NO_FATAL_FAILURE(generate(Req, After));
    const auto AfterBytes = Loader::Loader::loadFile(Path);
    ASSERT_TRUE(AfterBytes);
    EXPECT_EQ(*BeforeBytes, *AfterBytes);
  }
}

TEST_F(CoredumpState, RestoreDroppedSegments) {
  ASSERT_TRUE(VM->loadWasm(CoredumpReadBackWasm));
  ASSERT_NO_FATAL_FAILURE(instantiate());
  auto *Active =
      const_cast<Runtime::Instance::ModuleInstance *>(VM->getActiveModule());
  const std::array Modules{Active};
  const std::array<const Runtime::Instance::ModuleInstance *, 1> Sources{
      Active};
  Coredump::Request Req;
  Req.Modules = Sources;
  AST::Module Dump;
  ASSERT_NO_FATAL_FAILURE(generate(Req, Dump));
  const auto BeforeDrop = Path;
  ASSERT_TRUE(VM->execute("setup"sv));
  ASSERT_NO_FATAL_FAILURE(generate(Req, Dump));
  const auto DroppedPath = Path;
  const auto Saved = Loader::Loader::loadFile(Path);
  ASSERT_TRUE(Saved);
  const auto Result = Coredump::restore({Modules, BeforeDrop});
  ASSERT_FALSE(Result);
  EXPECT_EQ(Result.error(), ErrCode::Value::CoredumpUnsupported);
  ASSERT_NO_FATAL_FAILURE(generate(Req, Dump));
  const auto After = Loader::Loader::loadFile(Path);
  ASSERT_TRUE(After);
  EXPECT_EQ(*Saved, *After);
  WasmEdge::VM::VM Fresh(Conf);
  ASSERT_TRUE(Fresh.loadWasm(CoredumpReadBackWasm));
  ASSERT_TRUE(Fresh.validate());
  ASSERT_TRUE(Fresh.instantiate());
  auto *Target =
      const_cast<Runtime::Instance::ModuleInstance *>(Fresh.getActiveModule());
  const std::array Targets{Target};
  ASSERT_FALSE(Target->getOwnedDataInstances()[1]->isDropped());
  ASSERT_FALSE(Target->getElemInstances()[2]->isDropped());
  ASSERT_TRUE(Coredump::restore({Targets, DroppedPath}));
  EXPECT_TRUE(Target->getOwnedDataInstances()[1]->isDropped());
  EXPECT_TRUE(Target->getElemInstances()[2]->isDropped());
  EXPECT_FALSE(Target->getOwnedDataInstances()[0]->isDropped());
  EXPECT_FALSE(Target->getElemInstances()[1]->isDropped());
}

TEST_F(CoredumpState, RestoreMemoryGrowAndLimits) {
  Runtime::Instance::ModuleInstance Source("source");
  Runtime::Instance::ModuleInstance Target("different-name");
  ASSERT_TRUE(Source.addHostMemory(
      "m", std::make_unique<Runtime::Instance::MemoryInstance>(
               AST::MemoryType(3, 3))));
  ASSERT_TRUE(Target.addHostMemory(
      "m", std::make_unique<Runtime::Instance::MemoryInstance>(
               AST::MemoryType(1, 3))));
  auto &Memory = *Source.getMemoryInstances()[0];
  ASSERT_TRUE(Memory.fillBytes(0xA5, Memory.kPageSize * 2, Memory.kPageSize));
  Coredump::Request Req;
  const std::array<const Runtime::Instance::ModuleInstance *, 1> Sources{
      &Source};
  Req.Modules = Sources;
  AST::Module Dump;
  ASSERT_NO_FATAL_FAILURE(generate(Req, Dump));
  const std::array Targets{&Target};
  ASSERT_TRUE(Coredump::restore({Targets, Path}));
  EXPECT_EQ(Target.getMemoryInstances()[0]->getPageSize(), 3U);
  const auto Bytes = Target.getMemoryInstances()[0]->getBytes(
      Memory.kPageSize * 2, Memory.kPageSize);
  ASSERT_TRUE(Bytes);
  EXPECT_TRUE(std::all_of(Bytes->begin(), Bytes->end(),
                          [](Byte B) { return B == 0xA5; }));
  for (const bool ConfigLimit : {false, true}) {
    Runtime::Instance::ModuleInstance Limited("limited");
    ASSERT_TRUE(Limited.addHostMemory(
        "m",
        std::make_unique<Runtime::Instance::MemoryInstance>(
            AST::MemoryType(1, ConfigLimit ? 3 : 2), ConfigLimit ? 2 : 3)));
    const std::array LimitedModules{&Limited};
    const auto Result = Coredump::restore({LimitedModules, Path});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), ErrCode::Value::CoredumpMismatch);
    EXPECT_EQ(Limited.getMemoryInstances()[0]->getPageSize(), 1U);
  }
}

TEST_F(CoredumpState, RestoreTableGrowAndLimits) {
  Runtime::Instance::ModuleInstance Source("source");
  Runtime::Instance::ModuleInstance Target("different-name");
  ASSERT_TRUE(Source.addHostTable(
      "t", std::make_unique<Runtime::Instance::TableInstance>(
               AST::TableType(TypeCode::FuncRef, 3, 3))));
  ASSERT_TRUE(Target.addHostTable(
      "t", std::make_unique<Runtime::Instance::TableInstance>(
               AST::TableType(TypeCode::FuncRef, 1, 3))));
  Coredump::Request Req;
  const std::array<const Runtime::Instance::ModuleInstance *, 1> Sources{
      &Source};
  Req.Modules = Sources;
  AST::Module Dump;
  ASSERT_NO_FATAL_FAILURE(generate(Req, Dump));
  const std::array Targets{&Target};
  ASSERT_TRUE(Coredump::restore({Targets, Path}));
  EXPECT_EQ(Target.getTableInstances()[0]->getSize(), 3U);
  Runtime::Instance::ModuleInstance Limited("limited");
  ASSERT_TRUE(Limited.addHostTable(
      "t", std::make_unique<Runtime::Instance::TableInstance>(
               AST::TableType(TypeCode::FuncRef, 1, 3), 2)));
  const std::array LimitedModules{&Limited};
  const auto Result = Coredump::restore({LimitedModules, Path});
  ASSERT_FALSE(Result);
  EXPECT_EQ(Result.error(), ErrCode::Value::CoredumpMismatch);
  EXPECT_EQ(Limited.getTableInstances()[0]->getSize(), 1U);
}

TEST_F(CoredumpState, RestoreSharedInstances) {
  const Byte Imports[]{0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x02,
                       0x23, 0x02, 0x05, 0x6f, 0x77, 0x6e, 0x65, 0x72, 0x06,
                       0x6d, 0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x01, 0x01,
                       0x03, 0x05, 0x6f, 0x77, 0x6e, 0x65, 0x72, 0x05, 0x74,
                       0x61, 0x62, 0x6c, 0x65, 0x01, 0x70, 0x01, 0x01, 0x04};
  Runtime::Instance::ModuleInstance Owner("owner");
  ASSERT_TRUE(Owner.addHostMemory(
      "memory", std::make_unique<Runtime::Instance::MemoryInstance>(
                    AST::MemoryType(1, 3))));
  ASSERT_TRUE(Owner.addHostTable(
      "table", std::make_unique<Runtime::Instance::TableInstance>(
                   AST::TableType(TypeCode::FuncRef, 1, 4))));
  WasmEdge::VM::VM First(Conf), Second(Conf);
  for (auto *Instance : {&First, &Second}) {
    ASSERT_TRUE(Instance->registerModule(Owner));
    ASSERT_TRUE(Instance->loadWasm(Imports));
    ASSERT_TRUE(Instance->validate());
    ASSERT_TRUE(Instance->instantiate());
  }
  auto *A =
      const_cast<Runtime::Instance::ModuleInstance *>(First.getActiveModule());
  auto *B =
      const_cast<Runtime::Instance::ModuleInstance *>(Second.getActiveModule());
  const std::array Modules{A, B};
  const std::array<const Runtime::Instance::ModuleInstance *, 2> Sources{A, B};
  Coredump::Request Req;
  Req.Modules = Sources;
  AST::Module Dump;
  auto &Mem = *Owner.getMemoryInstances()[0];
  ASSERT_TRUE(Mem.fillBytes(42, 0, 1));
  ASSERT_NO_FATAL_FAILURE(generate(Req, Dump));
  ASSERT_TRUE(Mem.fillBytes(99, 0, 1));
  ASSERT_TRUE(Owner.getTableInstances()[0]->growTable(2));
  ASSERT_TRUE(Coredump::restore({Modules, Path}));
  EXPECT_EQ(A->getMemoryInstances()[0], B->getMemoryInstances()[0]);
  EXPECT_EQ(A->getTableInstances()[0], B->getTableInstances()[0]);
  EXPECT_EQ(Mem.getBytes(0, 1)->front(), 42);
  EXPECT_EQ(Owner.getTableInstances()[0]->getSize(), 1U);
  Runtime::Instance::ModuleInstance Independent("independent");
  ASSERT_TRUE(Independent.addHostMemory(
      "memory", std::make_unique<Runtime::Instance::MemoryInstance>(
                    AST::MemoryType(1, 3))));
  ASSERT_TRUE(Independent.addHostTable(
      "table", std::make_unique<Runtime::Instance::TableInstance>(
                   AST::TableType(TypeCode::FuncRef, 1, 4))));
  const std::array WrongModules{A, &Independent};
  const auto Result = Coredump::restore({WrongModules, Path});
  ASSERT_FALSE(Result);
  EXPECT_EQ(Result.error(), ErrCode::Value::CoredumpMismatch);
  EXPECT_EQ(Mem.getBytes(0, 1)->front(), 42);
  const std::array<const Runtime::Instance::ModuleInstance *, 2> Separate{
      A, &Independent};
  Req.Modules = Separate;
  ASSERT_NO_FATAL_FAILURE(generate(Req, Dump));
  const auto Reverse = Coredump::restore({Modules, Path});
  ASSERT_FALSE(Reverse);
  EXPECT_EQ(Reverse.error(), ErrCode::Value::CoredumpMismatch);
}

TEST_F(CoredumpState, RestoreExternReferences) {
  Runtime::Instance::ModuleInstance Host("host");
  ASSERT_TRUE(Host.addHostTable(
      "table", std::make_unique<Runtime::Instance::TableInstance>(
                   AST::TableType(TypeCode::ExternRef, 1, 2))));
  ASSERT_TRUE(Host.addHostGlobal(
      "global", std::make_unique<Runtime::Instance::GlobalInstance>(
                    AST::GlobalType(TypeCode::ExternRef, ValMut::Var),
                    RefVariant(TypeCode::ExternRef))));
  const std::array Modules{&Host};
  const std::array<const Runtime::Instance::ModuleInstance *, 1> Sources{&Host};
  Coredump::Request Req;
  Req.Modules = Sources;
  AST::Module Dump;
  ASSERT_NO_FATAL_FAILURE(generate(Req, Dump));
  int Value = 42;
  ASSERT_TRUE(Host.getTableInstances()[0]->setRefAddr(
      0, RefVariant::makeExtern(&Value)));
  Host.getGlobalInstances()[0]->setValue(RefVariant::makeExtern(&Value));
  ASSERT_TRUE(Coredump::restore({Modules, Path}));
  EXPECT_TRUE(Host.getTableInstances()[0]->getRefAddr(0)->isNull());
  EXPECT_TRUE(
      Host.getGlobalInstances()[0]->getValue().get<RefVariant>().isNull());
  for (const bool Table : {false, true}) {
    if (Table) {
      ASSERT_TRUE(Host.getTableInstances()[0]->setRefAddr(
          0, RefVariant::makeExtern(&Value)));
      Host.getGlobalInstances()[0]->setValue(RefVariant(TypeCode::ExternRef));
    } else {
      Host.getGlobalInstances()[0]->setValue(RefVariant::makeExtern(&Value));
    }
    ASSERT_NO_FATAL_FAILURE(generate(Req, Dump));
    const auto Result = Coredump::restore({Modules, Path});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), ErrCode::Value::CoredumpUnsupported);
  }
}

TEST_F(CoredumpState, ImportedTypeOwner) {
  Conf.addProposal(Proposal::GC);
  Conf.addProposal(Proposal::FunctionReferences);
  VM = std::make_unique<WasmEdge::VM::VM>(Conf);
  ASSERT_TRUE(VM->registerModule("owner", CoredumpTypeOwnerWasm));
  ASSERT_TRUE(VM->loadWasm(CoredumpTypeImporterWasm));
  ASSERT_NO_FATAL_FAILURE(instantiate());
  ASSERT_TRUE(VM->snapshot(Path));
  const auto Dump = VM->getLoader().parseModule(Path);
  ASSERT_TRUE(Dump);
  const auto &Tables = (*Dump)->getTableSection().getContent();
  ASSERT_EQ(Tables.size(), 1U);
  EXPECT_EQ(Tables[0].getTableType().getRefType(), ValType(TypeCode::FuncRef));
  const auto &Globals = (*Dump)->getGlobalSection().getContent();
  ASSERT_EQ(Globals.size(), 1U);
  EXPECT_EQ(Globals[0].getGlobalType().getValType(),
            ValType(TypeCode::FuncRef));
}

TEST_F(CoredumpState, RestoreImportedTypeContext) {
  Conf.addProposal(Proposal::GC);
  Conf.addProposal(Proposal::FunctionReferences);
  VM = std::make_unique<WasmEdge::VM::VM>(Conf);
  ASSERT_TRUE(VM->registerModule("owner", CoredumpTypeOwnerWasm));
  ASSERT_TRUE(VM->loadWasm(CoredumpTypeImporterWasm));
  ASSERT_NO_FATAL_FAILURE(instantiate());
  const auto NullPath = TempDir / "null.core";
  ASSERT_TRUE(VM->snapshot(NullPath));
  ASSERT_TRUE(VM->execute("owner", "setup"));
  ASSERT_TRUE(VM->snapshot(Path));
  ASSERT_TRUE(VM->restore(NullPath));
  EXPECT_TRUE(VM->getActiveModule()
                  ->getGlobalInstances()[0]
                  ->getValue()
                  .get<RefVariant>()
                  .isNull());
  ASSERT_TRUE(VM->restore(Path));
  const auto Ref = VM->getActiveModule()->getTableInstances()[0]->getRefAddr(0);
  ASSERT_TRUE(Ref);
  EXPECT_FALSE(Ref->isNull());
  EXPECT_TRUE(Ref->isSameRef(VM->getActiveModule()
                                 ->getGlobalInstances()[0]
                                 ->getValue()
                                 .get<RefVariant>()));
}

TEST_F(CoredumpState, ModulesOnly) {
  ASSERT_NO_FATAL_FAILURE(instantiate());
  const auto *Active = VM->getActiveModule();
  ASSERT_NE(Active, nullptr);
  const std::array Modules{Active};
  for (const bool ForWasmgdb : {false, true}) {
    SCOPED_TRACE(ForWasmgdb);
    Coredump::Request Req;
    Req.Modules = Modules;
    Req.ForWasmgdb = ForWasmgdb;
    AST::Module Mod;
    ASSERT_NO_FATAL_FAILURE(generate(Req, Mod));
    ASSERT_EQ(Mod.getCustomSections().size(), ForWasmgdb ? 4U : 7U);
    for (const auto Name :
         {"core"sv, "coremodules"sv, "coreinstances"sv, "corestack"sv}) {
      ASSERT_NE(findCustomSection(Mod, Name), nullptr);
    }
    CoredumpReader Reader(findCustomSection(Mod, "corestack"sv)->getContent());
    EXPECT_EQ(Reader.readByte(), 0U);
    EXPECT_EQ(Reader.readName(), "main"s);
    EXPECT_EQ(Reader.readU32(), 0U);
    EXPECT_FALSE(Reader.isFailed());
    EXPECT_TRUE(Reader.isEnd());
    ASSERT_EQ(Mod.getMemorySection().getContent().size(), 1U);
    EXPECT_EQ(Mod.getMemorySection().getContent()[0].getLimit().getMin(), 1U);
    const auto Memories = Active->getMemoryInstances();
    ASSERT_EQ(Memories.size(), 1U);
    const auto Memory = Memories[0]->getBytes(0, Memories[0]->getSize());
    ASSERT_TRUE(Memory);
    std::vector<Byte> Restored(Memory->size(), 0);
    const auto &Segments = Mod.getDataSection().getContent();
    EXPECT_EQ(Segments.size(), ForWasmgdb ? 1U : 0U);
    for (const auto &Seg : Segments) {
      EXPECT_EQ(Seg.getIdx(), 0U);
      const auto Offset = Seg.getExpr().getInstrs()[0].getNum().get<uint32_t>();
      ASSERT_LE(Offset + Seg.getData().size(), Restored.size());
      std::copy(Seg.getData().begin(), Seg.getData().end(),
                Restored.begin() + Offset);
    }
    EXPECT_EQ(Restored, (std::vector<Byte>(Memory->begin(), Memory->end())));
    const auto Globals = Active->getGlobalInstances();
    const auto &DumpGlobals = Mod.getGlobalSection().getContent();
    ASSERT_EQ(DumpGlobals.size(), Globals.size());
    ASSERT_EQ(DumpGlobals.size(), 2U);
    EXPECT_EQ(DumpGlobals[0].getExpr().getInstrs()[0].getNum().get<int32_t>(),
              Globals[0]->getValue().get<int32_t>());
    EXPECT_DOUBLE_EQ(
        DumpGlobals[1].getExpr().getInstrs()[0].getNum().get<double>(),
        Globals[1]->getValue().get<double>());
  }
}

TEST_F(CoredumpState, RegisteredModule) {
  ASSERT_NO_FATAL_FAILURE(instantiate());
  const auto *Active = VM->getActiveModule();
  const auto *B = VM->getStoreManager().findModule("B"sv);
  ASSERT_NE(Active, nullptr);
  ASSERT_NE(B, nullptr);
  const std::array Modules{Active, B};
  Coredump::Request Req;
  Req.Modules = Modules;
  AST::Module Mod;
  ASSERT_NO_FATAL_FAILURE(generate(Req, Mod));
  const auto *CoreModules = findCustomSection(Mod, "coremodules"sv);
  ASSERT_NE(CoreModules, nullptr);
  CoredumpReader Reader(CoreModules->getContent());
  ASSERT_EQ(Reader.readU32(), 2U);
  for (const auto *Module : Modules) {
    EXPECT_EQ(Reader.readByte(), 0U);
    EXPECT_EQ(Reader.readName(), Module->getModuleName());
  }
  EXPECT_FALSE(Reader.isFailed());
  EXPECT_TRUE(Reader.isEnd());
  const auto *Instances = findCustomSection(Mod, "coreinstances"sv);
  ASSERT_NE(Instances, nullptr);
  CoredumpReader InstanceReader(Instances->getContent());
  ASSERT_EQ(InstanceReader.readU32(), 2U);
  for (uint32_t I = 0; I < 2; ++I) {
    EXPECT_EQ(InstanceReader.readByte(), 0U);
    EXPECT_EQ(InstanceReader.readU32(), I);
    ASSERT_EQ(InstanceReader.readU32(), 1U);
    EXPECT_EQ(InstanceReader.readU32(), I);
    ASSERT_EQ(InstanceReader.readU32(), I == 0 ? 2U : 1U);
    EXPECT_EQ(InstanceReader.readU32(), I == 0 ? 0U : 2U);
    if (I == 0) {
      EXPECT_EQ(InstanceReader.readU32(), 1U);
    }
  }
  EXPECT_FALSE(InstanceReader.isFailed());
  EXPECT_TRUE(InstanceReader.isEnd());
  ASSERT_EQ(Mod.getGlobalSection().getContent().size(), 3U);
  const auto &Global = Mod.getGlobalSection().getContent()[2];
  EXPECT_EQ(Global.getExpr().getInstrs()[0].getNum().get<int32_t>(), 0x1234);
  ASSERT_EQ(Mod.getMemorySection().getContent().size(), 2U);
  ASSERT_EQ(Mod.getDataSection().getContent().size(), 1U);
  const auto &Seg = Mod.getDataSection().getContent()[0];
  EXPECT_EQ(Seg.getIdx(), 1U);
  EXPECT_EQ(Seg.getExpr().getInstrs()[0].getNum().get<int32_t>(), 0);
  ASSERT_EQ(Seg.getData().size(), 1U);
  EXPECT_EQ(Seg.getData()[0], 0x42);

  ScopedWorkingDirectory Guard(TempDir);
  const auto Result = VM->execute("access_out_of_bounds"sv);
  ASSERT_FALSE(Result);
  EXPECT_EQ(Result.error(), ErrCode::Value::MemoryOutOfBounds);
  size_t Dumps = 0;
  for (const auto &Entry : std::filesystem::directory_iterator(TempDir)) {
    if (Entry.path().filename().string().rfind("coredump."s, 0) != 0) {
      continue;
    }
    ++Dumps;
    auto Trap = VM->getLoader().parseModule(Entry.path());
    ASSERT_TRUE(Trap);
    const auto *Section = findCustomSection(**Trap, "coremodules"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader TrapReader(Section->getContent());
    EXPECT_EQ(TrapReader.readU32(), 1U);
    EXPECT_EQ(TrapReader.readByte(), 0U);
    EXPECT_EQ(TrapReader.readName(), Active->getModuleName());
    EXPECT_FALSE(TrapReader.isFailed());
    EXPECT_TRUE(TrapReader.isEnd());
  }
  EXPECT_EQ(Dumps, 1U);
}

TEST_F(CoredumpState, EmptyAndDuplicateModules) {
  Coredump::Request Req;
  Req.Path = Path;
  auto Result = Coredump::generate(Req);
  ASSERT_FALSE(Result);
  EXPECT_EQ(Result.error(), ErrCode::Value::IllegalPath);
  EXPECT_FALSE(std::filesystem::exists(Path));
  const std::array<const Runtime::Instance::ModuleInstance *, 1> NullModules{
      nullptr};
  Req.Modules = NullModules;
  Result = Coredump::generate(Req);
  ASSERT_FALSE(Result);
  EXPECT_EQ(Result.error(), ErrCode::Value::IllegalPath);
  EXPECT_FALSE(std::filesystem::exists(Path));

  ASSERT_NO_FATAL_FAILURE(instantiate());
  const auto *Active = VM->getActiveModule();
  const std::array<const Runtime::Instance::ModuleInstance *, 3> Modules{
      nullptr, Active, Active};
  Req.Modules = Modules;
  AST::Module Mod;
  ASSERT_NO_FATAL_FAILURE(generate(Req, Mod));
  const auto *Section = findCustomSection(Mod, "coremodules"sv);
  ASSERT_NE(Section, nullptr);
  CoredumpReader Reader(Section->getContent());
  EXPECT_EQ(Reader.readU32(), 1U);
  EXPECT_EQ(Reader.readByte(), 0U);
  EXPECT_EQ(Reader.readName(), Active->getModuleName());
  EXPECT_FALSE(Reader.isFailed());
  EXPECT_TRUE(Reader.isEnd());
  ASSERT_EQ(Mod.getMemorySection().getContent().size(), 1U);
  ASSERT_EQ(Mod.getGlobalSection().getContent().size(), 2U);
}

TEST_F(CoredumpState, InvalidPath) {
  ASSERT_NO_FATAL_FAILURE(instantiate());
  const std::array Modules{VM->getActiveModule()};
  Coredump::Request Req;
  Req.Modules = Modules;
  const auto MissingPath = TempDir / "missing" / "state.core";
  Req.Path = MissingPath;
  const auto Result = Coredump::generate(Req);
  ASSERT_FALSE(Result);
  EXPECT_EQ(Result.error(), ErrCode::Value::IllegalPath);
  EXPECT_TRUE(std::filesystem::is_empty(TempDir));
}

TEST_F(CoredumpState, StackModulesAppended) {
  ASSERT_NO_FATAL_FAILURE(instantiate());
  const auto *Active = VM->getActiveModule();
  const auto *B = VM->getStoreManager().findModule("B"sv);
  const std::array Modules{B};
  Runtime::StackManager Stack;
  Stack.pushFrame(Active, nullptr);
  Coredump::Request Req;
  Req.Modules = Modules;
  Req.Stack = &Stack;
  AST::Module Mod;
  ASSERT_NO_FATAL_FAILURE(generate(Req, Mod));
  const auto *Section = findCustomSection(Mod, "coremodules"sv);
  ASSERT_NE(Section, nullptr);
  CoredumpReader Reader(Section->getContent());
  EXPECT_EQ(Reader.readU32(), 2U);
  EXPECT_EQ(Reader.readByte(), 0U);
  EXPECT_EQ(Reader.readName(), "B"s);
  EXPECT_EQ(Reader.readByte(), 0U);
  EXPECT_EQ(Reader.readName(), Active->getModuleName());
  EXPECT_FALSE(Reader.isFailed());
  EXPECT_TRUE(Reader.isEnd());
  const auto *Core = findCustomSection(Mod, "core"sv);
  ASSERT_NE(Core, nullptr);
  CoredumpReader CoreReader(Core->getContent());
  EXPECT_EQ(CoreReader.readByte(), 0U);
  EXPECT_EQ(CoreReader.readName(), "B"s);
  EXPECT_FALSE(CoreReader.isFailed());
  EXPECT_TRUE(CoreReader.isEnd());
  const auto *Frames = findCustomSection(Mod, "corestack"sv);
  ASSERT_NE(Frames, nullptr);
  CoredumpReader FrameReader(Frames->getContent());
  EXPECT_EQ(FrameReader.readByte(), 0U);
  EXPECT_EQ(FrameReader.readName(), "main"s);
  EXPECT_EQ(FrameReader.readU32(), 1U);
  EXPECT_EQ(FrameReader.readByte(), 0U);
  EXPECT_EQ(FrameReader.readU32(), 1U);
  for (unsigned I = 0; I < 4; ++I) {
    EXPECT_EQ(FrameReader.readU32(), 0U);
  }
  EXPECT_FALSE(FrameReader.isFailed());
  EXPECT_TRUE(FrameReader.isEnd());
}

TEST_F(CoredumpState, RegisteredAndBuiltInModules) {
  const auto *B = VM->getStoreManager().findModule("B"sv);
  const Runtime::Instance::ModuleInstance *Wasi =
      VM->getImportModule(HostRegistration::Wasi);
  ASSERT_NE(B, nullptr);
  ASSERT_NE(Wasi, nullptr);
  ASSERT_EQ(VM->getActiveModule(), nullptr);
  std::vector<const Runtime::Instance::ModuleInstance *> Modules{B, Wasi};
  for (const bool Instantiate : {false, true}) {
    SCOPED_TRACE(Instantiate);
    if (Instantiate) {
      ASSERT_NO_FATAL_FAILURE(instantiate());
      Modules.insert(Modules.begin(), VM->getActiveModule());
    }
    Coredump::Request Req;
    Req.Modules = Modules;
    AST::Module Mod;
    ASSERT_NO_FATAL_FAILURE(generate(Req, Mod));
    const auto *Section = findCustomSection(Mod, "coremodules"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Reader(Section->getContent());
    EXPECT_EQ(Reader.readU32(), Modules.size());
    for (const auto *Module : Modules) {
      EXPECT_EQ(Reader.readByte(), 0U);
      EXPECT_EQ(Reader.readName(), Module->getModuleName());
    }
    EXPECT_FALSE(Reader.isFailed());
    EXPECT_TRUE(Reader.isEnd());
  }
}

TEST_F(CoredumpState, TablesAndSegments) {
  ASSERT_TRUE(VM->loadWasm(CoredumpTablesWasm));
  ASSERT_NO_FATAL_FAILURE(instantiate());
  ASSERT_TRUE(VM->execute("setup"sv));
  const std::array Modules{VM->getActiveModule()};
  Coredump::Request Req;
  Req.Modules = Modules;
  AST::Module Mod;
  ASSERT_NO_FATAL_FAILURE(generate(Req, Mod));
  ASSERT_EQ(Mod.getTableSection().getContent().size(), 1U);
  const auto &Type = Mod.getTableSection().getContent()[0].getTableType();
  EXPECT_EQ(Type.getRefType(), ValType(TypeCode::FuncRef));
  EXPECT_EQ(Type.getLimit().getMin(), 4U);
  ASSERT_TRUE(Type.getLimit().hasMax());
  EXPECT_EQ(Type.getLimit().getMax(), 10U);
  const auto *Section = findCustomSection(Mod, "wasmedge.tables"sv);
  ASSERT_NE(Section, nullptr);
  CoredumpReader Tables(Section->getContent());
  EXPECT_EQ(Tables.readU32(), 1U);
  EXPECT_EQ(Tables.readU32(), 1U);
  Tables.expectType(Modules[0]->getTableInstances()[0]->getTableType());
  EXPECT_EQ(Tables.readU64(), 4U);
  EXPECT_EQ(Tables.readU32(), 4U);
  for (const uint32_t Idx : {0U, 2U, 1U, 2U}) {
    EXPECT_EQ(Tables.readRef(), (std::array<uint32_t, 3>{1, 0, Idx}));
  }
  EXPECT_FALSE(Tables.isFailed());
  EXPECT_TRUE(Tables.isEnd());
  Section = findCustomSection(Mod, "wasmedge.instances"sv);
  ASSERT_NE(Section, nullptr);
  CoredumpReader Instances(Section->getContent());
  EXPECT_EQ(Instances.readU32(), 1U);
  EXPECT_EQ(Instances.readU32(), 1U);
  EXPECT_EQ(Instances.readU32(), 1U);
  EXPECT_EQ(Instances.readU32(), 0U);
  EXPECT_EQ(Instances.readU32(), 2U);
  EXPECT_EQ(Instances.readByte(), 0U);
  EXPECT_EQ(Instances.readByte(), 1U);
  EXPECT_EQ(Instances.readU32(), 3U);
  for (const uint32_t Flag : {1U, 0U, 1U}) {
    EXPECT_EQ(Instances.readByte(), Flag);
  }
  EXPECT_FALSE(Instances.isFailed());
  EXPECT_TRUE(Instances.isEnd());
  Section = findCustomSection(Mod, "wasmedge.globals"sv);
  ASSERT_NE(Section, nullptr);
  CoredumpReader Globals(Section->getContent());
  EXPECT_EQ(Globals.readU32(), 1U);
  EXPECT_EQ(Globals.readU32(), 0U);
  EXPECT_FALSE(Globals.isFailed());
  EXPECT_TRUE(Globals.isEnd());
  Req.ForWasmgdb = true;
  ASSERT_NO_FATAL_FAILURE(generate(Req, Mod));
  EXPECT_TRUE(Mod.getTableSection().getContent().empty());
  for (const auto &Sec : Mod.getCustomSections()) {
    EXPECT_NE(Sec.getName().find("wasmedge."sv), 0U);
  }
}

TEST_F(CoredumpState, SharedTable) {
  // (module (table (export "table") 1 funcref))
  const Byte B[]{0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x04,
                 0x04, 0x01, 0x70, 0x00, 0x01, 0x07, 0x09, 0x01, 0x05,
                 0x74, 0x61, 0x62, 0x6c, 0x65, 0x01, 0x00};
  // (module
  //   (import "tables" "table" (table 1 funcref))
  //   (func $f) (elem declare func $f)
  //   (func (export "setup") (table.set (i32.const 0) (ref.func $f))))
  const Byte A[]{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
      0x00, 0x00, 0x02, 0x12, 0x01, 0x06, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x73,
      0x05, 0x74, 0x61, 0x62, 0x6c, 0x65, 0x01, 0x70, 0x00, 0x01, 0x03, 0x03,
      0x02, 0x00, 0x00, 0x07, 0x09, 0x01, 0x05, 0x73, 0x65, 0x74, 0x75, 0x70,
      0x00, 0x01, 0x09, 0x05, 0x01, 0x03, 0x00, 0x01, 0x00, 0x0a, 0x0d, 0x02,
      0x02, 0x00, 0x0b, 0x08, 0x00, 0x41, 0x00, 0xd2, 0x00, 0x26, 0x00, 0x0b};
  ASSERT_TRUE(VM->registerModule("tables"sv, B));
  ASSERT_TRUE(VM->loadWasm(A));
  ASSERT_NO_FATAL_FAILURE(instantiate());
  ASSERT_TRUE(VM->execute("setup"sv));
  const std::array Modules{VM->getActiveModule(),
                           VM->getStoreManager().findModule("tables"sv)};
  ASSERT_EQ(Modules[0]->getTableInstances()[0],
            Modules[1]->getTableInstances()[0]);
  Coredump::Request Req;
  Req.Modules = Modules;
  AST::Module Mod;
  ASSERT_NO_FATAL_FAILURE(generate(Req, Mod));
  ASSERT_EQ(Mod.getTableSection().getContent().size(), 1U);
  const auto *Section = findCustomSection(Mod, "wasmedge.tables"sv);
  ASSERT_NE(Section, nullptr);
  CoredumpReader Tables(Section->getContent());
  EXPECT_EQ(Tables.readU32(), 1U);
  EXPECT_EQ(Tables.readU32(), 1U);
  Tables.expectType(Modules[0]->getTableInstances()[0]->getTableType());
  EXPECT_EQ(Tables.readU64(), 1U);
  EXPECT_EQ(Tables.readU32(), 1U);
  EXPECT_EQ(Tables.readRef(), (std::array<uint32_t, 3>{1, 0, 0}));
  EXPECT_FALSE(Tables.isFailed());
  EXPECT_TRUE(Tables.isEnd());
  Section = findCustomSection(Mod, "wasmedge.instances"sv);
  ASSERT_NE(Section, nullptr);
  CoredumpReader Instances(Section->getContent());
  EXPECT_EQ(Instances.readU32(), 1U);
  EXPECT_EQ(Instances.readU32(), 2U);
  for (unsigned I = 0; I < 2; ++I) {
    EXPECT_EQ(Instances.readU32(), 1U);
    EXPECT_EQ(Instances.readU32(), 0U);
    EXPECT_EQ(Instances.readU32(), 0U);
    EXPECT_EQ(Instances.readU32(), I == 0 ? 1U : 0U);
    if (I == 0) {
      EXPECT_EQ(Instances.readByte(), 1U);
    }
  }
  EXPECT_FALSE(Instances.isFailed());
  EXPECT_TRUE(Instances.isEnd());
}

TEST_F(CoredumpState, ExternRefTable) {
  Runtime::Instance::ModuleInstance Host("host"sv);
  auto Table = std::make_unique<Runtime::Instance::TableInstance>(
      AST::TableType(ValType(TypeCode::ExternRef), AST::Limit(2)));
  int Value = 42;
  ASSERT_TRUE(Table->setRefAddr(0, RefVariant::makeExtern(&Value)));
  ASSERT_TRUE(Host.addHostTable("table"sv, std::move(Table)));
  const std::array<const Runtime::Instance::ModuleInstance *, 1> Modules{&Host};
  Coredump::Request Req;
  Req.Modules = Modules;
  AST::Module Mod;
  ASSERT_NO_FATAL_FAILURE(generate(Req, Mod));
  const auto *Section = findCustomSection(Mod, "wasmedge.tables"sv);
  ASSERT_NE(Section, nullptr);
  CoredumpReader Tables(Section->getContent());
  EXPECT_EQ(Tables.readU32(), 1U);
  EXPECT_EQ(Tables.readU32(), 1U);
  Tables.expectType(Host.getTableInstances()[0]->getTableType());
  EXPECT_EQ(Tables.readU64(), 2U);
  EXPECT_EQ(Tables.readU32(), 2U);
  EXPECT_EQ(Tables.readRef(), (std::array<uint32_t, 3>{2, 0, 0}));
  EXPECT_EQ(Tables.readRef(), (std::array<uint32_t, 3>{0, 0, 0}));
  EXPECT_FALSE(Tables.isFailed());
  EXPECT_TRUE(Tables.isEnd());
}

TEST_F(CoredumpState, ForeignFunction) {
  // (module
  //   (import "spectest" "print" (func $print)) (table 1 funcref)
  //   (elem declare func $print)
  //   (func (export "setup") (table.set (i32.const 0) (ref.func $print))))
  const Byte Wasm[]{0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
                    0x01, 0x60, 0x00, 0x00, 0x02, 0x12, 0x01, 0x08, 0x73, 0x70,
                    0x65, 0x63, 0x74, 0x65, 0x73, 0x74, 0x05, 0x70, 0x72, 0x69,
                    0x6e, 0x74, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x04, 0x04,
                    0x01, 0x70, 0x00, 0x01, 0x07, 0x09, 0x01, 0x05, 0x73, 0x65,
                    0x74, 0x75, 0x70, 0x00, 0x01, 0x09, 0x05, 0x01, 0x03, 0x00,
                    0x01, 0x00, 0x0a, 0x0a, 0x01, 0x08, 0x00, 0x41, 0x00, 0xd2,
                    0x00, 0x26, 0x00, 0x0b};
  Conf.addProposal(Proposal::Threads);
  Conf.addProposal(Proposal::Memory64);
  VM = std::make_unique<WasmEdge::VM::VM>(Conf);
  SpectestHost = std::make_unique<SpecTestModule>();
  auto &Spectest = *SpectestHost;
  ASSERT_TRUE(VM->registerModule(Spectest));
  ASSERT_TRUE(VM->loadWasm(Wasm));
  ASSERT_NO_FATAL_FAILURE(instantiate());
  ASSERT_TRUE(VM->execute("setup"sv));
  const auto *Active = VM->getActiveModule();
  const auto Functions = Spectest.getFunctionInstances();
  const auto *Print = Spectest.findFuncExports("print"sv);
  const auto It = std::find(Functions.begin(), Functions.end(), Print);
  ASSERT_NE(It, Functions.end());
  const auto PrintIdx = static_cast<uint32_t>(It - Functions.begin());
  Runtime::Instance::ModuleInstance Holder("holder"sv);
  auto Table = std::make_unique<Runtime::Instance::TableInstance>(
      AST::TableType(ValType(TypeCode::FuncRef), AST::Limit(1)));
  const auto Ref = Active->getTableInstances()[0]->getRefAddr(0);
  ASSERT_TRUE(Ref);
  ASSERT_TRUE(Table->setRefAddr(0, *Ref));
  ASSERT_TRUE(Holder.addHostTable("table"sv, std::move(Table)));
  for (unsigned Case = 0; Case < 3; ++Case) {
    SCOPED_TRACE(Case);
    std::vector<const Runtime::Instance::ModuleInstance *> Modules{Active};
    std::array<uint32_t, 3> Expected{1, 0, 0};
    if (Case == 1) {
      Modules.push_back(&Spectest);
      Expected = {1, 1, PrintIdx};
    } else if (Case == 2) {
      Modules = {&Holder};
      Expected = {2, 0, 0};
    }
    Coredump::Request Req;
    Req.Modules = Modules;
    AST::Module Mod;
    ASSERT_NO_FATAL_FAILURE(generate(Req, Mod));
    const auto *Section = findCustomSection(Mod, "wasmedge.tables"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Reader(Section->getContent());
    EXPECT_EQ(Reader.readU32(), 1U);
    EXPECT_EQ(Reader.readU32(), Case == 1 ? 3U : 1U);
    Reader.expectType(Active->getTableInstances()[0]->getTableType());
    EXPECT_EQ(Reader.readU64(), 1U);
    EXPECT_EQ(Reader.readU32(), 1U);
    EXPECT_EQ(Reader.readRef(), Expected);
    if (Case == 1) {
      for (unsigned I = 0; I < 2; ++I) {
        Reader.expectType(Spectest.getTableInstances()[I]->getTableType());
        EXPECT_EQ(Reader.readU64(), 10U);
        EXPECT_EQ(Reader.readU32(), 10U);
        for (unsigned J = 0; J < 10; ++J) {
          EXPECT_EQ(Reader.readRef(), (std::array<uint32_t, 3>{0, 0, 0}));
        }
      }
    }
    EXPECT_FALSE(Reader.isFailed());
    EXPECT_TRUE(Reader.isEnd());
  }
}

TEST_F(CoredumpState, FuncRefGlobal) {
  // (module
  //   (global (mut funcref) (ref.null func)) (global i32 (i32.const 7))
  //   (func $f0) (elem declare func $f0)
  //   (func (export "setup") (global.set 0 (ref.func $f0))))
  const Byte Wasm[]{0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01,
                    0x04, 0x01, 0x60, 0x00, 0x00, 0x03, 0x03, 0x02, 0x00,
                    0x00, 0x06, 0x0b, 0x02, 0x70, 0x01, 0xd0, 0x70, 0x0b,
                    0x7f, 0x00, 0x41, 0x07, 0x0b, 0x07, 0x09, 0x01, 0x05,
                    0x73, 0x65, 0x74, 0x75, 0x70, 0x00, 0x01, 0x09, 0x05,
                    0x01, 0x03, 0x00, 0x01, 0x00, 0x0a, 0x0b, 0x02, 0x02,
                    0x00, 0x0b, 0x06, 0x00, 0xd2, 0x00, 0x24, 0x00, 0x0b};
  ASSERT_TRUE(VM->loadWasm(Wasm));
  ASSERT_NO_FATAL_FAILURE(instantiate());
  const std::array Modules{VM->getActiveModule()};
  for (const bool Setup : {false, true}) {
    if (Setup) {
      ASSERT_TRUE(VM->execute("setup"sv));
    }
    Coredump::Request Req;
    Req.Modules = Modules;
    AST::Module Mod;
    ASSERT_NO_FATAL_FAILURE(generate(Req, Mod));
    ASSERT_EQ(Mod.getGlobalSection().getContent().size(), 2U);
    const auto &Init =
        Mod.getGlobalSection().getContent()[0].getExpr().getInstrs()[0];
    EXPECT_EQ(Init.getOpCode(), OpCode::Ref__null);
    EXPECT_EQ(Init.getValType(), ValType(TypeCode::FuncRef));
    const auto *Section = findCustomSection(Mod, "wasmedge.globals"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Reader(Section->getContent());
    EXPECT_EQ(Reader.readU32(), 1U);
    EXPECT_EQ(Reader.readU32(), 1U);
    EXPECT_EQ(Reader.readU32(), 0U);
    Reader.expectType(Modules[0]->getGlobalInstances()[0]->getGlobalType());
    EXPECT_EQ(Reader.readRef(),
              (std::array<uint32_t, 3>{Setup ? 1U : 0U, 0, 0}));
    EXPECT_FALSE(Reader.isFailed());
    EXPECT_TRUE(Reader.isEnd());
  }
}

TEST_F(CoredumpState, ReadBack) {
  ASSERT_TRUE(VM->loadWasm(CoredumpReadBackWasm));
  ASSERT_NO_FATAL_FAILURE(instantiate());
  const auto *Active = VM->getActiveModule();
  const std::array Modules{Active};
  for (const bool Setup : {false, true}) {
    SCOPED_TRACE(Setup);
    if (Setup) {
      ASSERT_TRUE(VM->execute("setup"sv));
    }
    Coredump::Request Req;
    Req.Modules = Modules;
    AST::Module Mod;
    ASSERT_NO_FATAL_FAILURE(generate(Req, Mod));
    const auto *Section = findCustomSection(Mod, "coreinstances"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Core(Section->getContent());
    ASSERT_EQ(Core.readU32(), 1U);
    EXPECT_EQ(Core.readByte(), 0U);
    EXPECT_EQ(Core.readU32(), 0U);
    ASSERT_EQ(Core.readU32(), 1U);
    const auto MemoryIdx = Core.readU32();
    ASSERT_LT(MemoryIdx, Mod.getMemorySection().getContent().size());
    ASSERT_EQ(Core.readU32(), 2U);
    const auto RefGlobalIdx = Core.readU32();
    const auto NumGlobalIdx = Core.readU32();
    EXPECT_FALSE(Core.isFailed());
    EXPECT_TRUE(Core.isEnd());
    const auto *Memory = Active->getMemoryInstances()[0];
    EXPECT_EQ(
        Mod.getMemorySection().getContent()[MemoryIdx].getLimit().getMin(),
        Memory->getPageSize());
    std::vector<Byte> Bytes(Memory->getSize(), 0);
    for (const auto &Seg : Mod.getDataSection().getContent()) {
      EXPECT_EQ(Seg.getIdx(), MemoryIdx);
      const auto Offset = Seg.getExpr().getInstrs()[0].getNum().get<uint32_t>();
      ASSERT_LE(Offset + Seg.getData().size(), Bytes.size());
      std::copy(Seg.getData().begin(), Seg.getData().end(),
                Bytes.begin() + Offset);
    }
    const auto LiveBytes = Memory->getBytes(0, Memory->getSize());
    ASSERT_TRUE(LiveBytes);
    EXPECT_EQ(Bytes, (std::vector<Byte>(LiveBytes->begin(), LiveBytes->end())));
    EXPECT_EQ(Bytes[1024], Setup ? 0xFE : 0);
    EXPECT_EQ(Bytes[1025], Setup ? 0xCA : 0);
    const auto &Globals = Mod.getGlobalSection().getContent();
    ASSERT_LT(NumGlobalIdx, Globals.size());
    EXPECT_EQ(
        Globals[NumGlobalIdx].getExpr().getInstrs()[0].getNum().get<int32_t>(),
        Active->getGlobalInstances()[1]->getValue().get<int32_t>());
    Section = findCustomSection(Mod, "wasmedge.globals"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader GlobalReader(Section->getContent());
    EXPECT_EQ(GlobalReader.readU32(), 1U);
    ASSERT_EQ(GlobalReader.readU32(), 1U);
    EXPECT_EQ(GlobalReader.readU32(), RefGlobalIdx);
    GlobalReader.expectType(Active->getGlobalInstances()[0]->getGlobalType());
    const auto *GlobalFunc = GlobalReader.readFunction(Modules);
    EXPECT_EQ(GlobalFunc, Active->getGlobalInstances()[0]
                              ->getValue()
                              .get<RefVariant>()
                              .getFuncInst());
    EXPECT_EQ(GlobalFunc, Setup ? Active->getFunctionInstances()[0] : nullptr);
    EXPECT_FALSE(GlobalReader.isFailed());
    EXPECT_TRUE(GlobalReader.isEnd());

    Section = findCustomSection(Mod, "wasmedge.tables"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Tables(Section->getContent());
    EXPECT_EQ(Tables.readU32(), 1U);
    ASSERT_EQ(Tables.readU32(), 1U);
    const auto *Table = Active->getTableInstances()[0];
    Tables.expectType(Table->getTableType());
    const auto Size = Tables.readU64();
    ASSERT_EQ(Size, Table->getSize());
    EXPECT_EQ(Size, Setup ? 4U : 2U);
    ASSERT_EQ(Mod.getTableSection().getContent().size(), 1U);
    EXPECT_EQ(Mod.getTableSection()
                  .getContent()[0]
                  .getTableType()
                  .getLimit()
                  .getMin(),
              Size);
    ASSERT_EQ(Tables.readU32(), Size);
    const auto Refs = Table->getRefs(0, Size);
    ASSERT_TRUE(Refs);
    for (const auto &Ref : *Refs) {
      EXPECT_EQ(Tables.readFunction(Modules), Ref.getFuncInst());
    }
    if (!Setup) {
      EXPECT_TRUE((*Refs)[1].isNull());
    }
    EXPECT_FALSE(Tables.isFailed());
    EXPECT_TRUE(Tables.isEnd());

    Section = findCustomSection(Mod, "wasmedge.instances"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Instances(Section->getContent());
    EXPECT_EQ(Instances.readU32(), 1U);
    ASSERT_EQ(Instances.readU32(), Modules.size());
    const std::array DumpTables{Table};
    ASSERT_EQ(Instances.readU32(), Active->getTableInstances().size());
    const auto TableIdx = Instances.readU32();
    ASSERT_LT(TableIdx, DumpTables.size());
    EXPECT_EQ(DumpTables[TableIdx], Active->getTableInstances()[0]);
    const auto Data = Active->getOwnedDataInstances();
    ASSERT_EQ(Instances.readU32(), Data.size());
    for (size_t I = 0; I < Data.size(); ++I) {
      const auto Flag = Instances.readByte();
      EXPECT_EQ(Flag, Data[I]->isDropped());
      EXPECT_EQ(Flag, Setup && I == 1);
    }
    const auto Elems = Active->getElemInstances();
    ASSERT_EQ(Instances.readU32(), Elems.size());
    for (size_t I = 0; I < Elems.size(); ++I) {
      const auto Flag = Instances.readByte();
      EXPECT_EQ(Flag, Elems[I]->isDropped());
      EXPECT_EQ(Flag, I == 0 || (Setup && I == 2));
    }
    EXPECT_FALSE(Instances.isFailed());
    EXPECT_TRUE(Instances.isEnd());
  }
}

TEST_F(CoredumpState, TypedReferences) {
  // (module
  //   (type $s (struct (field i32))) (type $f (func))
  //   (func $f0 (type $f))
  //   (table 1 (ref null $s))
  //   (table 1 (ref $f) (ref.func $f0))
  //   (table 1 (ref func) (ref.func $f0))
  //   (global (mut (ref null $s)) (ref.null $s))
  //   (global (ref $f) (ref.func $f0))
  //   (global (mut funcref) (ref.null func)))
  const Byte Wasm[]{0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08,
                    0x02, 0x5f, 0x01, 0x7f, 0x00, 0x60, 0x00, 0x00, 0x03, 0x02,
                    0x01, 0x01, 0x04, 0x17, 0x03, 0x63, 0x00, 0x00, 0x01, 0x40,
                    0x00, 0x64, 0x01, 0x00, 0x01, 0xd2, 0x00, 0x0b, 0x40, 0x00,
                    0x64, 0x70, 0x00, 0x01, 0xd2, 0x00, 0x0b, 0x06, 0x12, 0x03,
                    0x63, 0x00, 0x01, 0xd0, 0x00, 0x0b, 0x64, 0x01, 0x00, 0xd2,
                    0x00, 0x0b, 0x70, 0x01, 0xd0, 0x70, 0x0b, 0x0a, 0x04, 0x01,
                    0x02, 0x00, 0x0b};
  // (module (type $f (func)) (table 1 (ref null $f)))
  const Byte B[]{0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00,
                 0x00, 0x01, 0x04, 0x01, 0x60, 0x00, 0x00,
                 0x04, 0x05, 0x01, 0x63, 0x00, 0x00, 0x01};
  ASSERT_TRUE(VM->registerModule("typed-b"sv, B));
  ASSERT_TRUE(VM->loadWasm(Wasm));
  ASSERT_NO_FATAL_FAILURE(instantiate());
  const auto *Active = VM->getActiveModule();
  const auto *Other = VM->getStoreManager().findModule("typed-b"sv);
  ASSERT_NE(Other, nullptr);
  for (const bool Multiple : {false, true}) {
    SCOPED_TRACE(Multiple);
    std::vector<const Runtime::Instance::ModuleInstance *> Modules{Active};
    if (Multiple) {
      Modules.push_back(Other);
    }
    Coredump::Request Req;
    Req.Modules = Modules;
    AST::Module Mod;
    ASSERT_NO_FATAL_FAILURE(generate(Req, Mod));
    const auto &Tables = Mod.getTableSection().getContent();
    ASSERT_EQ(Tables.size(), Multiple ? 4U : 3U);
    const auto *Section = findCustomSection(Mod, "wasmedge.tables"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader TableReader(Section->getContent());
    EXPECT_EQ(TableReader.readU32(), 1U);
    EXPECT_EQ(TableReader.readU32(), Tables.size());
    for (size_t I = 0; I < Tables.size(); ++I) {
      EXPECT_EQ(Tables[I].getTableType().getRefType(),
                ValType(I == 0 ? TypeCode::AnyRef : TypeCode::FuncRef));
      const auto *Table = I < 3 ? Active->getTableInstances()[I]
                                : Other->getTableInstances()[0];
      TableReader.expectType(Table->getTableType());
      EXPECT_EQ(TableReader.readU64(), 1U);
      EXPECT_EQ(TableReader.readU32(), 1U);
      EXPECT_EQ(TableReader.readRef(),
                (std::array<uint32_t, 3>{I == 1 || I == 2 ? 1U : 0U, 0, 0}));
    }
    EXPECT_FALSE(TableReader.isFailed());
    EXPECT_TRUE(TableReader.isEnd());
    const auto &Globals = Mod.getGlobalSection().getContent();
    ASSERT_EQ(Globals.size(), 3U);
    Section = findCustomSection(Mod, "wasmedge.globals"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader GlobalReader(Section->getContent());
    EXPECT_EQ(GlobalReader.readU32(), 1U);
    EXPECT_EQ(GlobalReader.readU32(), 3U);
    for (uint32_t I = 0; I < 3; ++I) {
      const ValType Top(I == 0 ? TypeCode::AnyRef : TypeCode::FuncRef);
      EXPECT_EQ(Globals[I].getGlobalType().getValType(), Top);
      EXPECT_EQ(Globals[I].getGlobalType().getValMut(), ValMut::Const);
      const auto Instrs = Globals[I].getExpr().getInstrs();
      const auto &Init = Instrs[0];
      EXPECT_EQ(Init.getOpCode(), OpCode::Ref__null);
      EXPECT_EQ(Init.getValType(), Top);
      EXPECT_EQ(GlobalReader.readU32(), I);
      GlobalReader.expectType(Active->getGlobalInstances()[I]->getGlobalType());
      EXPECT_EQ(GlobalReader.readRef(),
                (std::array<uint32_t, 3>{I == 1 ? 1U : 0U, 0, 0}));
    }
    EXPECT_FALSE(GlobalReader.isFailed());
    EXPECT_TRUE(GlobalReader.isEnd());
    Section = findCustomSection(Mod, "wasmedge.instances"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Instances(Section->getContent());
    EXPECT_EQ(Instances.readU32(), 1U);
    EXPECT_EQ(Instances.readU32(), Modules.size());
    EXPECT_EQ(Instances.readU32(), 3U);
    for (uint32_t I = 0; I < 3; ++I) {
      EXPECT_EQ(Instances.readU32(), I);
    }
    EXPECT_EQ(Instances.readU32(), 0U);
    EXPECT_EQ(Instances.readU32(), 0U);
    if (Multiple) {
      EXPECT_EQ(Instances.readU32(), 1U);
      EXPECT_EQ(Instances.readU32(), 3U);
      EXPECT_EQ(Instances.readU32(), 0U);
      EXPECT_EQ(Instances.readU32(), 0U);
    }
    EXPECT_FALSE(Instances.isFailed());
    EXPECT_TRUE(Instances.isEnd());
  }
}

TEST_F(CoredumpState, EmptySegments) {
  // (module
  //   (memory 1) (data "") (data (i32.const 0) "")
  //   (elem funcref) (elem declare funcref)
  //   (func (export "setup") (data.drop 0) (elem.drop 0)))
  const Byte Wasm[]{0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
                    0x01, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x05, 0x03,
                    0x01, 0x00, 0x01, 0x07, 0x09, 0x01, 0x05, 0x73, 0x65, 0x74,
                    0x75, 0x70, 0x00, 0x00, 0x09, 0x07, 0x02, 0x05, 0x70, 0x00,
                    0x07, 0x70, 0x00, 0x0c, 0x01, 0x02, 0x0a, 0x0a, 0x01, 0x08,
                    0x00, 0xfc, 0x09, 0x00, 0xfc, 0x0d, 0x00, 0x0b, 0x0b, 0x08,
                    0x02, 0x01, 0x00, 0x00, 0x41, 0x00, 0x0b, 0x00};
  ASSERT_TRUE(VM->loadWasm(Wasm));
  ASSERT_NO_FATAL_FAILURE(instantiate());
  const std::array Modules{VM->getActiveModule()};
  for (const bool Setup : {false, true}) {
    if (Setup) {
      ASSERT_TRUE(VM->execute("setup"sv));
    }
    Coredump::Request Req;
    Req.Modules = Modules;
    AST::Module Mod;
    ASSERT_NO_FATAL_FAILURE(generate(Req, Mod));
    const auto *Section = findCustomSection(Mod, "wasmedge.instances"sv);
    ASSERT_NE(Section, nullptr);
    CoredumpReader Reader(Section->getContent());
    EXPECT_EQ(Reader.readU32(), 1U);
    EXPECT_EQ(Reader.readU32(), 1U);
    EXPECT_EQ(Reader.readU32(), 0U);
    for (unsigned I = 0; I < 2; ++I) {
      EXPECT_EQ(Reader.readU32(), 2U);
      EXPECT_EQ(Reader.readByte(), Setup);
      EXPECT_EQ(Reader.readByte(), 1U);
    }
    EXPECT_FALSE(Reader.isFailed());
    EXPECT_TRUE(Reader.isEnd());
  }
}

TEST_F(CoredumpState, ReferenceHierarchies) {
  Conf.addProposal(Proposal::ExceptionHandling);
  VM = std::make_unique<WasmEdge::VM::VM>(Conf);
  const std::array Types{ValType(TypeCode::NullFuncRef),
                         ValType(TypeCode::NullExternRef),
                         ValType(TypeCode::EqRef),
                         ValType(TypeCode::I31Ref),
                         ValType(TypeCode::StructRef),
                         ValType(TypeCode::ArrayRef),
                         ValType(TypeCode::NullRef),
                         ValType(TypeCode::ExnRef),
                         ValType(TypeCode::NullExnRef),
                         ValType(TypeCode::RefNull, uint32_t(999))};
  const std::array Tops{TypeCode::FuncRef, TypeCode::ExternRef,
                        TypeCode::AnyRef,  TypeCode::AnyRef,
                        TypeCode::AnyRef,  TypeCode::AnyRef,
                        TypeCode::AnyRef,  TypeCode::ExnRef,
                        TypeCode::ExnRef,  TypeCode::AnyRef};
  Runtime::Instance::ModuleInstance Host("hierarchies"sv);
  for (size_t I = 0; I < Types.size(); ++I) {
    ASSERT_TRUE(Host.addHostTable(
        std::to_string(I),
        std::make_unique<Runtime::Instance::TableInstance>(
            AST::TableType(Types[I], AST::Limit(130)), RefVariant(Types[I]))));
    ASSERT_TRUE(Host.addHostGlobal(
        std::to_string(I),
        std::make_unique<Runtime::Instance::GlobalInstance>(
            AST::GlobalType(Types[I], ValMut::Var), RefVariant(Types[I]))));
  }
  const std::array<const Runtime::Instance::ModuleInstance *, 1> Modules{&Host};
  Coredump::Request Req;
  Req.Modules = Modules;
  AST::Module Mod;
  ASSERT_NO_FATAL_FAILURE(generate(Req, Mod));
  ASSERT_EQ(Mod.getTableSection().getContent().size(), Types.size());
  ASSERT_EQ(Mod.getGlobalSection().getContent().size(), Types.size());
  const auto *Section = findCustomSection(Mod, "wasmedge.tables"sv);
  ASSERT_NE(Section, nullptr);
  CoredumpReader Tables(Section->getContent());
  EXPECT_EQ(Tables.readU32(), 1U);
  EXPECT_EQ(Tables.readU32(), Types.size());
  Section = findCustomSection(Mod, "wasmedge.globals"sv);
  ASSERT_NE(Section, nullptr);
  CoredumpReader Globals(Section->getContent());
  EXPECT_EQ(Globals.readU32(), 1U);
  EXPECT_EQ(Globals.readU32(), Types.size());
  for (size_t I = 0; I < Types.size(); ++I) {
    SCOPED_TRACE(I);
    EXPECT_EQ(Mod.getTableSection().getContent()[I].getTableType().getRefType(),
              ValType(Tops[I]));
    EXPECT_EQ(
        Mod.getGlobalSection().getContent()[I].getGlobalType().getValType(),
        ValType(Tops[I]));
    Tables.expectType(Host.getTableInstances()[I]->getTableType());
    EXPECT_EQ(Tables.readU64(), 130U);
    EXPECT_EQ(Tables.readU32(), 130U);
    for (unsigned J = 0; J < 130; ++J) {
      EXPECT_EQ(Tables.readRef(), (std::array<uint32_t, 3>{0, 0, 0}));
    }
    EXPECT_EQ(Globals.readU32(), I);
    Globals.expectType(Host.getGlobalInstances()[I]->getGlobalType());
    EXPECT_EQ(Globals.readRef(), (std::array<uint32_t, 3>{0, 0, 0}));
  }
  EXPECT_FALSE(Tables.isFailed());
  EXPECT_TRUE(Tables.isEnd());
  EXPECT_FALSE(Globals.isFailed());
  EXPECT_TRUE(Globals.isEnd());
}

TEST_F(CoredumpState, MissingGCReferences) {
  // (module
  //   (type $s (struct (field i32)))
  //   (table 1 (ref null $s))
  //   (global (mut (ref null $s)) (ref.null $s))
  //   (func (export "setup")
  //     (global.set 0 (struct.new $s (i32.const 7)))
  //     (table.set (i32.const 0) (global.get 0))))
  const Byte Wasm[]{0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08,
                    0x02, 0x5f, 0x01, 0x7f, 0x00, 0x60, 0x00, 0x00, 0x03, 0x02,
                    0x01, 0x01, 0x04, 0x05, 0x01, 0x63, 0x00, 0x00, 0x01, 0x06,
                    0x07, 0x01, 0x63, 0x00, 0x01, 0xd0, 0x00, 0x0b, 0x07, 0x09,
                    0x01, 0x05, 0x73, 0x65, 0x74, 0x75, 0x70, 0x00, 0x00, 0x0a,
                    0x11, 0x01, 0x0f, 0x00, 0x41, 0x07, 0xfb, 0x00, 0x00, 0x24,
                    0x00, 0x41, 0x00, 0x23, 0x00, 0x26, 0x00, 0x0b};
  ASSERT_TRUE(VM->loadWasm(Wasm));
  ASSERT_NO_FATAL_FAILURE(instantiate());
  ASSERT_TRUE(VM->execute("setup"sv));
  const auto *Active = VM->getActiveModule();
  const std::array Modules{Active};
  Coredump::Request Req;
  Req.Modules = Modules;
  AST::Module Mod;
  ASSERT_NO_FATAL_FAILURE(generate(Req, Mod));
  const auto *Section = findCustomSection(Mod, "wasmedge.tables"sv);
  ASSERT_NE(Section, nullptr);
  CoredumpReader Tables(Section->getContent());
  EXPECT_EQ(Tables.readU32(), 1U);
  EXPECT_EQ(Tables.readU32(), 1U);
  Tables.expectType(Active->getTableInstances()[0]->getTableType());
  EXPECT_EQ(Tables.readU64(), 1U);
  EXPECT_EQ(Tables.readU32(), 1U);
  EXPECT_EQ(Tables.readRef(), (std::array<uint32_t, 3>{2, 0, 0}));
  EXPECT_FALSE(Tables.isFailed());
  EXPECT_TRUE(Tables.isEnd());
  Section = findCustomSection(Mod, "wasmedge.globals"sv);
  ASSERT_NE(Section, nullptr);
  CoredumpReader Globals(Section->getContent());
  EXPECT_EQ(Globals.readU32(), 1U);
  EXPECT_EQ(Globals.readU32(), 1U);
  EXPECT_EQ(Globals.readU32(), 0U);
  Globals.expectType(Active->getGlobalInstances()[0]->getGlobalType());
  EXPECT_EQ(Globals.readRef(), (std::array<uint32_t, 3>{2, 0, 0}));
  EXPECT_FALSE(Globals.isFailed());
  EXPECT_TRUE(Globals.isEnd());
}

TEST_F(CoredumpState, WasmgdbReferenceGlobal) {
  Runtime::Instance::ModuleInstance Host("host"sv);
  ASSERT_TRUE(Host.addHostGlobal(
      "ref"sv, std::make_unique<Runtime::Instance::GlobalInstance>(
                   AST::GlobalType(TypeCode::StructRef, ValMut::Var),
                   RefVariant(TypeCode::StructRef))));
  const std::array<const Runtime::Instance::ModuleInstance *, 1> Modules{&Host};
  Coredump::Request Req;
  Req.Modules = Modules;
  for (const bool ForWasmgdb : {false, true}) {
    Req.ForWasmgdb = ForWasmgdb;
    AST::Module Mod;
    ASSERT_NO_FATAL_FAILURE(generate(Req, Mod));
    ASSERT_EQ(Mod.getGlobalSection().getContent().size(), 1U);
    const auto &Global = Mod.getGlobalSection().getContent()[0];
    const ValType Expected(ForWasmgdb ? TypeCode::StructRef : TypeCode::AnyRef);
    EXPECT_EQ(Global.getGlobalType().getValType(), Expected);
    const auto Instrs = Global.getExpr().getInstrs();
    EXPECT_EQ(Instrs[0].getOpCode(), OpCode::Ref__null);
    EXPECT_EQ(Instrs[0].getValType(), Expected);
    EXPECT_EQ(Mod.getCustomSections().size(), ForWasmgdb ? 4U : 7U);
  }
}

} // namespace

GTEST_API_ int main(int argc, char **argv) {
  WasmEdge::Log::setErrorLoggingLevel();
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
