// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/runtime/TypeTableTest.cpp ---------------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Tests for the canonical type table.
///
//===----------------------------------------------------------------------===//

#include "runtime/typetable.h"
#include "../common/subprocess.h"
#include "runtime/matcher.h"
#include "runtime/refheap.h"
#include "vm/vm.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <memory>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {
using namespace std::literals;
using namespace WasmEdge;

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

TEST(TypeTableTest, RegisterRecGroup) {
  // Test CanonicalTypeTable::registerRecGroup.
  //
  //   1.  Equal lone types get one id.
  //   2.  Different lone types get different ids.
  //   3.  Equal recursion groups get the same ids.
  //   4.  A reference out of the group compares by its id.
  //   5.  A reference to an unknown type fails and adds nothing.
  //   6.  A full table reports TypeTableFull but finds known types.

  // Equal lone types get one id.
  {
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

  // Different lone types get different ids.
  {
    Runtime::CanonicalTypeTable Table;
    auto IdA = registerLone(Table, makeFuncType({ValType(TypeCode::I32)}), 0U);
    auto IdB = registerLone(Table, makeFuncType({ValType(TypeCode::I64)}), 0U);
    ASSERT_TRUE(IdA);
    ASSERT_TRUE(IdB);
    EXPECT_NE(*IdA, *IdB);
    EXPECT_EQ(Table.size(), 2U);
  }

  // Equal recursion groups get the same ids.
  {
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

  // A reference out of the group compares by its id.
  {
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

  // A reference to an unknown type fails and adds nothing.
  {
    Runtime::CanonicalTypeTable Table;
    auto Id = registerLone(Table, makeStructType({ValType(TypeCode::Ref, 4U)}),
                           1U, Span<const uint32_t>{});
    ASSERT_FALSE(Id);
    EXPECT_EQ(Id.error(), ErrCode::Value::IncompatibleImportType);
    EXPECT_EQ(Table.size(), 0U);
  }

  // A full table reports TypeTableFull but finds known types.
  {
    Runtime::CanonicalTypeTable Table(2U);
    ASSERT_TRUE(
        registerLone(Table, makeFuncType({ValType(TypeCode::I32)}), 0U));
    ASSERT_TRUE(
        registerLone(Table, makeFuncType({ValType(TypeCode::I64)}), 0U));
    auto Full = registerLone(Table, makeFuncType({ValType(TypeCode::F32)}), 0U);
    ASSERT_FALSE(Full);
    EXPECT_EQ(Full.error(), ErrCode::Value::TypeTableFull);
    EXPECT_TRUE(
        registerLone(Table, makeFuncType({ValType(TypeCode::I64)}), 0U));
  }
}

TEST(TypeTableTest, SubTypes) {
  // Test CanonicalTypeTable::isSubType.
  //
  //   1.  A subtype matches its supertype and not the reverse.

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

TEST(TypeTableTest, FieldLayout) {
  // Test the struct field layout.
  //
  //   1.  The fields are aligned, and a subtype keeps the prefix.

  using Table = Runtime::CanonicalTypeTable;
  const ValType AnyRef(TypeCode::RefNull, TypeCode::AnyRef);
  EXPECT_EQ(Table::getFieldSize(ValType(TypeCode::I8)), 1U);
  EXPECT_EQ(Table::getFieldSize(ValType(TypeCode::I16)), 2U);
  EXPECT_EQ(Table::getFieldSize(ValType(TypeCode::I32)), 4U);
  EXPECT_EQ(Table::getFieldSize(ValType(TypeCode::F32)), 4U);
  EXPECT_EQ(Table::getFieldSize(ValType(TypeCode::I64)), 8U);
  EXPECT_EQ(Table::getFieldSize(ValType(TypeCode::F64)), 8U);
  EXPECT_EQ(Table::getFieldSize(ValType(TypeCode::V128)), 16U);
  EXPECT_EQ(Table::getFieldSize(AnyRef), 8U);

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

TEST(TypeTableTest, Modules) {
  // Test the canonical type ids of modules.
  //
  //   1.  Modules with equal types get equal canonical ids.

  // (module
  //   (rec
  //     (type $a (sub (struct (field (ref null $b)))))
  //     (type $b (sub (struct (field (ref null $a))))))
  //   (func (export "f") (param i32)))
  std::array<WasmEdge::Byte, 48> TypesWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x15, 0x02, 0x4e,
      0x02, 0x50, 0x00, 0x5f, 0x01, 0x63, 0x01, 0x00, 0x50, 0x00, 0x5f, 0x01,
      0x63, 0x00, 0x00, 0x60, 0x01, 0x7f, 0x00, 0x03, 0x02, 0x01, 0x02, 0x07,
      0x05, 0x01, 0x01, 0x66, 0x00, 0x00, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b};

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

TEST(TypeTableTest, FunctionReference) {
  // Test the match of a function reference to a type.
  //
  //   1.  A ref.test matches functions of other modules.
  //   2.  A function matches only the type of the function.
  //   3.  A standalone host function has its canonical id.

  // A ref.test matches functions of other modules.
  {
    // (module
    //   (func (export "f") (param i32) (result i32) (local.get 0)))
    std::array<WasmEdge::Byte, 35> RefTestAWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01, 0x60,
        0x01, 0x7f, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01,
        0x66, 0x00, 0x00, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x20, 0x00, 0x0b};

    // (module
    //   (type (struct))
    //   (type $f (func (param i32) (result i32)))
    //   (func (export "test") (param funcref) (result i32)
    //     (ref.test (ref $f) (local.get 0))))
    std::array<WasmEdge::Byte, 48> RefTestBWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x03, 0x5f,
        0x00, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x60, 0x01, 0x70, 0x01, 0x7f, 0x03,
        0x02, 0x01, 0x02, 0x07, 0x08, 0x01, 0x04, 0x74, 0x65, 0x73, 0x74, 0x00,
        0x00, 0x0a, 0x09, 0x01, 0x07, 0x00, 0x20, 0x00, 0xfb, 0x14, 0x01, 0x0b};

    Subprocess::runWithPendingModules([&] {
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

      auto Test =
          [&](const Runtime::Instance::FunctionInstance *F) -> uint32_t {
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
      auto Standalone = Runtime::Instance::FunctionInstance::create(
          std::make_unique<I32Echo>());
      ASSERT_TRUE(Standalone);
      EXPECT_EQ(Test(Standalone->get()), 1U);
    });
  }

  // A function matches only the type of the function.
  {
    Runtime::Instance::ModuleInstance Host("host"sv);
    ASSERT_TRUE(Host.addHostFunc("echo"sv, std::make_unique<I32Echo>()));
    ASSERT_TRUE(Host.addHostFunc("nop"sv, std::make_unique<I32Sink>()));
    const auto *Nop = Host.findFuncExports("nop"sv);
    ASSERT_NE(Nop, nullptr);
    ASSERT_EQ(Nop->getTypeIndex(), 1U);
    const auto Ref = RefVariant::makeFunc(Nop);
    EXPECT_FALSE(
        Runtime::Matcher::matchRef(&Host, ValType(TypeCode::Ref, 0U), Ref));
    EXPECT_TRUE(
        Runtime::Matcher::matchRef(&Host, ValType(TypeCode::Ref, 1U), Ref));
  }

  // A standalone host function has its canonical id.
  {
    // (module
    //   (func (export "test") (param funcref) (result i32)
    //     (ref.test (ref func) (local.get 0))))
    std::array<WasmEdge::Byte, 41> RefTestFuncWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01,
        0x60, 0x01, 0x70, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x07, 0x08,
        0x01, 0x04, 0x74, 0x65, 0x73, 0x74, 0x00, 0x00, 0x0a, 0x09, 0x01,
        0x07, 0x00, 0x20, 0x00, 0xfb, 0x14, 0x70, 0x0b};

    auto Standalone = Runtime::Instance::FunctionInstance::create(
        std::make_unique<I32Echo>());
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
}

} // namespace
