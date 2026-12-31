// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/runtime/ReferenceTest.cpp ---------------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Tests for references: their encoding and the objects they name.
///
//===----------------------------------------------------------------------===//

#include "runtime/matcher.h"
#include "runtime/refheap.h"
#include "runtime/refslot.h"
#include "runtime/typetable.h"
#include "vm/vm.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace {
using namespace std::literals;
using namespace WasmEdge;

class NopHost : public Runtime::HostFunction<NopHost> {
public:
  Expect<void> body(const Runtime::CallingFrame &) { return {}; }
};

static uint64_t refWord(const WasmEdge::RefVariant &Ref) noexcept {
  return Ref.getOffset();
}
class StaleSevenHost : public Runtime::HostFunction<StaleSevenHost> {
public:
  Expect<uint32_t> body(const Runtime::CallingFrame &) { return 7U; }
};

TEST(ReferenceTest, Factories) {
  // Test the RefVariant factories.
  //
  //   1.  Each factory makes a reference that names its object.

  using namespace WasmEdge;
  namespace Inst = Runtime::Instance;
  using Runtime::HeapKind;
  alignas(16) static std::array<std::byte, 64> Storage{};
  auto *Addr = Storage.data();
  auto *Heap = Runtime::RefHeap::getGlobal();
  ASSERT_NE(Heap, nullptr);
  auto Word = [](const RefVariant &Ref) { return refWord(Ref); };

  auto FuncObj = Inst::FunctionInstance::create(std::make_unique<NopHost>());
  ASSERT_TRUE(FuncObj);
  const auto *FuncPtr = FuncObj->get();
  const auto Func = RefVariant::makeFunc(FuncPtr);
  EXPECT_EQ(Word(Func), Heap->getOffset(FuncPtr));
  EXPECT_EQ(Func.getOffset(), FuncObj->getOffset());
  EXPECT_EQ(Func.getFuncInst(), FuncPtr);
  EXPECT_FALSE(Heap->getDataView(Func.getOffset(), HeapKind::Struct));
  EXPECT_EQ(Func.getExceptionInst(), nullptr);
  const auto FuncByOffset = RefVariant::makeFunc(FuncObj->getOffset());
  EXPECT_EQ(FuncByOffset.getFuncInst(), FuncPtr);

  auto StructObj = Heap->makeData(HeapKind::Struct, 0U, 0U, 16U);
  ASSERT_TRUE(StructObj);
  const auto Struct = RefVariant::makeStruct(StructObj->Slot.getOffset());
  EXPECT_EQ(Word(Struct), StructObj->Slot.getOffset());
  EXPECT_TRUE(Heap->getDataView(Struct.getOffset(), HeapKind::Struct));
  EXPECT_FALSE(Heap->getDataView(Struct.getOffset(), HeapKind::Array));
  EXPECT_EQ(Struct.getFuncInst(), nullptr);
  auto ArrayObj = Heap->makeData(HeapKind::Array, 0U, 1U, 16U);
  ASSERT_TRUE(ArrayObj);
  const auto Array = RefVariant::makeArray(ArrayObj->Slot.getOffset());
  EXPECT_EQ(Word(Array), ArrayObj->Slot.getOffset());
  EXPECT_TRUE(Heap->getDataView(Array.getOffset(), HeapKind::Array));
  EXPECT_FALSE(Heap->getDataView(Array.getOffset(), HeapKind::Struct));

  auto ExnObj = Inst::ExceptionInstance::create(
      reinterpret_cast<Inst::TagInstance *>(Addr), {}, {});
  ASSERT_TRUE(ExnObj);
  const auto Exn = RefVariant::makeException(ExnObj->get());
  EXPECT_EQ(Word(Exn), ExnObj->getOffset());
  EXPECT_EQ(Exn.getExceptionInst(), ExnObj->get());
  EXPECT_EQ(Exn.getFuncInst(), nullptr);

  EXPECT_TRUE(RefVariant::makeFunc(
                  reinterpret_cast<const Inst::FunctionInstance *>(Addr))
                  .isNull());

  const auto Extern = RefVariant::makeExtern(Addr + 8);
  EXPECT_EQ(Extern.getExternPtr<std::byte>(), Addr + 8);
  EXPECT_EQ(retrieveExternRef<std::byte>(Extern), Addr + 8);
  EXPECT_TRUE(Extern.isSameRef(RefVariant::makeExtern(Addr + 8)));
  EXPECT_FALSE(Extern.isSameRef(RefVariant::makeExtern(Addr + 9)));
  EXPECT_NE(Extern.getOffset() & Runtime::RefHeap::kTagObject, 0U);
  EXPECT_EQ(
      static_cast<const Runtime::ExternBox *>(
          Heap->decodeObject(Runtime::HeapKind::ExternBox, Extern.getOffset()))
          ->Host,
      Addr + 8);
  for (const auto &Null : {RefVariant::makeExtern(nullptr),
                           RefVariant::makeFunc(UINT64_C(0)), RefVariant()}) {
    EXPECT_TRUE(Null.isNull());
    EXPECT_EQ(Null.getFuncInst(), nullptr);
    EXPECT_EQ(Null.getExceptionInst(), nullptr);
    EXPECT_EQ(Null.getExternPtr<void>(), nullptr);
    EXPECT_EQ(retrieveExternRef<void>(Null), nullptr);
  }

  EXPECT_TRUE(Func.isSameRef(FuncByOffset));
  EXPECT_FALSE(Func.isSameRef(Struct));
  EXPECT_TRUE(RefVariant::makeI31(5).isSameRef(RefVariant::makeI31(5)));
  EXPECT_FALSE(RefVariant::makeI31(5).isSameRef(RefVariant::makeI31(6)));
  EXPECT_TRUE(RefVariant().isSameRef(RefVariant::makeExtern(nullptr)));
}

TEST(ReferenceTest, StaleReference) {
  // Test the references to freed objects.
  //
  //   1.  A reference to a freed function gives no instance.
  //   2.  A call through a stale table element traps.
  //   3.  A throw_ref of a stale exception traps.

  // A reference to a freed function gives no instance.
  {
    using namespace WasmEdge;
    auto FuncObj = Runtime::Instance::FunctionInstance::create(
        std::make_unique<NopHost>());
    ASSERT_TRUE(FuncObj);
    const auto Func = RefVariant::makeFunc(FuncObj->get());
    ASSERT_NE(Func.getFuncInst(), nullptr);
    FuncObj->reset();
    EXPECT_EQ(Func.getFuncInst(), nullptr);
  }

  // A call through a stale table element traps.
  {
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
    const auto Slot = Runtime::RefHeap::getSlotOffset(Host->getOffset());
    Host->reset();
    auto Stale = Run(1U);
    ASSERT_FALSE(Stale);
    EXPECT_EQ(Stale.error(), ErrCode::Value::UninitializedElement);

    // The next function takes the slot, but not the table element.
    Host = Runtime::Instance::FunctionInstance::create(
        std::make_unique<StaleSevenHost>());
    ASSERT_TRUE(Host);
    ASSERT_EQ(Runtime::RefHeap::getSlotOffset(Host->getOffset()), Slot);
    Stale = Run(1U);
    ASSERT_FALSE(Stale);
    EXPECT_EQ(Stale.error(), ErrCode::Value::UninitializedElement);
  }

  // A throw_ref of a stale exception traps.
  {
    // (module
    //   (func (export "rethrow") (param exnref) (throw_ref (local.get 0))))
    const std::array<WasmEdge::Byte, 41> StaleThrowRefWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01,
        0x60, 0x01, 0x69, 0x00, 0x03, 0x02, 0x01, 0x00, 0x07, 0x0b, 0x01,
        0x07, 0x72, 0x65, 0x74, 0x68, 0x72, 0x6f, 0x77, 0x00, 0x00, 0x0a,
        0x07, 0x01, 0x05, 0x00, 0x20, 0x00, 0x0a, 0x0b};

    WasmEdge::Configure Conf;
    Conf.addProposal(Proposal::ExceptionHandling);
    WasmEdge::VM::VM VM(Conf);
    ASSERT_TRUE(VM.loadWasm(StaleThrowRefWasm));
    ASSERT_TRUE(VM.validate());
    ASSERT_TRUE(VM.instantiate());
    alignas(16) static std::array<std::byte, 64> TagStorage{};
    auto ExnObj = Runtime::Instance::ExceptionInstance::create(
        reinterpret_cast<Runtime::Instance::TagInstance *>(TagStorage.data()),
        {}, {});
    ASSERT_TRUE(ExnObj);
    std::vector<ValVariant> Params = {RefVariant::makeException(ExnObj->get())};
    ExnObj->reset();
    auto R = VM.execute("rethrow"sv, Params,
                        std::vector<ValType>{ValType(TypeCode::ExnRef)});
    ASSERT_FALSE(R);
    EXPECT_EQ(R.error(), ErrCode::Value::AccessNullException);
  }
}

TEST(ReferenceTest, I31Encoding) {
  // Test the i31 references of the interpreter.
  //
  //   1.  An i31 reference keeps its payload above a tag bit.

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
  // The 31-bit payload sits above a set low bit.
  EXPECT_EQ(refWord(Mk(0U)), UINT32_C(1));
  EXPECT_FALSE(Mk(0U).isNull());
  EXPECT_EQ(refWord(Mk(0x40000000U)), UINT32_C(0x80000001));
  EXPECT_EQ(refWord(Mk(0xFFFFFFFFU)), UINT32_C(0xFFFFFFFF));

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

TEST(ReferenceTest, GCData) {
  // Test the structs and arrays of the interpreter.
  //
  //   1.  The array and struct instructions use heap data slots.

  // (module
  //   (type $b (array (mut i8)))
  //   (type $l (array (mut i64)))
  //   (type $e (struct))
  //   (func (export "len64") (param i32) (result i32)
  //     (array.len (array.new_default $l (local.get 0))))
  //   (func (export "get_s") (param i32) (result i32)
  //     (array.get_s $b
  //       (array.new $b (local.get 0) (i32.const 1)) (i32.const 0)))
  //   (func (export "get_u") (param i32) (result i32)
  //     (array.get_u $b
  //       (array.new $b (local.get 0) (i32.const 1)) (i32.const 0)))
  //   (func (export "empty") (result i32)
  //     (ref.test (ref $e) (struct.new $e))))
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

TEST(ReferenceTest, FieldAccessChecksType) {
  // Test the struct and array access through a reference of another type.
  //
  //   1.  An access to an object of an unrelated type traps.
  //   2.  An access to an object of the expected type passes.

  // (module
  //   (type $i (struct (field (mut i32))))
  //   (type $x (struct (field (mut externref))))
  //   (type $ai (array (mut i32)))
  //   (type $ax (array (mut externref)))
  //   (global $gs (export "gs") (mut (ref null $x)) (ref.null $x))
  //   (global $ga (export "ga") (mut (ref null $ax)) (ref.null $ax))
  //   (func (export "mks") (result (ref $i)) (struct.new $i (i32.const 7)))
  //   (func (export "mka") (result (ref $ai))
  //     (array.new $ai (i32.const 7) (i32.const 2)))
  //   (func (export "mkx") (result (ref $x)) (struct.new_default $x))
  //   (func (export "mkax") (result (ref $ax))
  //     (array.new_default $ax (i32.const 1)))
  //   (func (export "sget") (result externref)
  //     (struct.get $x 0 (global.get $gs)))
  //   (func (export "sset")
  //     (struct.set $x 0 (global.get $gs) (ref.null extern)))
  //   (func (export "aget") (result externref)
  //     (array.get $ax (global.get $ga) (i32.const 0)))
  //   (func (export "aset")
  //     (array.set $ax (global.get $ga) (i32.const 0) (ref.null extern)))
  //   (func (export "afill")
  //     (array.fill $ax (global.get $ga) (i32.const 0) (ref.null extern)
  //       (i32.const 1)))
  //   (func (export "acopy")
  //     (array.copy $ax $ax (array.new_default $ax (i32.const 1)) (i32.const 0)
  //       (global.get $ga) (i32.const 0) (i32.const 1))))
  std::array<WasmEdge::Byte, 308> FieldTypeWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x2a, 0x0a, 0x5f,
      0x01, 0x7f, 0x01, 0x5f, 0x01, 0x6f, 0x01, 0x5e, 0x7f, 0x01, 0x5e, 0x6f,
      0x01, 0x60, 0x00, 0x01, 0x64, 0x00, 0x60, 0x00, 0x01, 0x64, 0x02, 0x60,
      0x00, 0x01, 0x64, 0x01, 0x60, 0x00, 0x01, 0x64, 0x03, 0x60, 0x00, 0x01,
      0x6f, 0x60, 0x00, 0x00, 0x03, 0x0b, 0x0a, 0x04, 0x05, 0x06, 0x07, 0x08,
      0x09, 0x08, 0x09, 0x09, 0x09, 0x06, 0x0d, 0x02, 0x63, 0x01, 0x01, 0xd0,
      0x01, 0x0b, 0x63, 0x03, 0x01, 0xd0, 0x03, 0x0b, 0x07, 0x50, 0x0c, 0x02,
      0x67, 0x73, 0x03, 0x00, 0x02, 0x67, 0x61, 0x03, 0x01, 0x03, 0x6d, 0x6b,
      0x73, 0x00, 0x00, 0x03, 0x6d, 0x6b, 0x61, 0x00, 0x01, 0x03, 0x6d, 0x6b,
      0x78, 0x00, 0x02, 0x04, 0x6d, 0x6b, 0x61, 0x78, 0x00, 0x03, 0x04, 0x73,
      0x67, 0x65, 0x74, 0x00, 0x04, 0x04, 0x73, 0x73, 0x65, 0x74, 0x00, 0x05,
      0x04, 0x61, 0x67, 0x65, 0x74, 0x00, 0x06, 0x04, 0x61, 0x73, 0x65, 0x74,
      0x00, 0x07, 0x05, 0x61, 0x66, 0x69, 0x6c, 0x6c, 0x00, 0x08, 0x05, 0x61,
      0x63, 0x6f, 0x70, 0x79, 0x00, 0x09, 0x0a, 0x6d, 0x0a, 0x07, 0x00, 0x41,
      0x07, 0xfb, 0x00, 0x00, 0x0b, 0x09, 0x00, 0x41, 0x07, 0x41, 0x02, 0xfb,
      0x06, 0x02, 0x0b, 0x05, 0x00, 0xfb, 0x01, 0x01, 0x0b, 0x07, 0x00, 0x41,
      0x01, 0xfb, 0x07, 0x03, 0x0b, 0x08, 0x00, 0x23, 0x00, 0xfb, 0x02, 0x01,
      0x00, 0x0b, 0x0a, 0x00, 0x23, 0x00, 0xd0, 0x6f, 0xfb, 0x05, 0x01, 0x00,
      0x0b, 0x09, 0x00, 0x23, 0x01, 0x41, 0x00, 0xfb, 0x0b, 0x03, 0x0b, 0x0b,
      0x00, 0x23, 0x01, 0x41, 0x00, 0xd0, 0x6f, 0xfb, 0x0e, 0x03, 0x0b, 0x0d,
      0x00, 0x23, 0x01, 0x41, 0x00, 0xd0, 0x6f, 0x41, 0x01, 0xfb, 0x10, 0x03,
      0x0b, 0x13, 0x00, 0x41, 0x01, 0xfb, 0x07, 0x03, 0x41, 0x00, 0x23, 0x01,
      0x41, 0x00, 0x41, 0x01, 0xfb, 0x11, 0x03, 0x03, 0x0b, 0x00, 0x21, 0x04,
      0x6e, 0x61, 0x6d, 0x65, 0x04, 0x0f, 0x04, 0x00, 0x01, 0x69, 0x01, 0x01,
      0x78, 0x02, 0x02, 0x61, 0x69, 0x03, 0x02, 0x61, 0x78, 0x07, 0x09, 0x02,
      0x00, 0x02, 0x67, 0x73, 0x01, 0x02, 0x67, 0x61};

  WasmEdge::Configure Conf;
  Conf.addProposal(Proposal::GC);
  WasmEdge::VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(FieldTypeWasm));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  auto SetGlobal = [&](std::string_view Name, const RefVariant &Ref) {
    auto *Glob = VM.getActiveModule()->findGlobalExports(Name);
    ASSERT_NE(Glob, nullptr);
    Glob->setValue(Ref);
  };
  auto Make = [&](std::string_view Name) -> RefVariant {
    auto R = VM.execute(Name);
    EXPECT_TRUE(R);
    return R ? (*R)[0].first.get<RefVariant>() : RefVariant();
  };

  // An access to an object of an unrelated type traps.
  SetGlobal("gs"sv, Make("mks"sv));
  SetGlobal("ga"sv, Make("mka"sv));
  for (const auto Name :
       {"sget"sv, "sset"sv, "aget"sv, "aset"sv, "afill"sv, "acopy"sv}) {
    auto R = VM.execute(Name);
    ASSERT_FALSE(R) << Name;
    EXPECT_EQ(R.error(), ErrCode::Value::MemoryOutOfBounds) << Name;
  }

  // An access to an object of the expected type passes.
  SetGlobal("gs"sv, Make("mkx"sv));
  SetGlobal("ga"sv, Make("mkax"sv));
  for (const auto Name :
       {"sget"sv, "sset"sv, "aget"sv, "aset"sv, "afill"sv, "acopy"sv}) {
    EXPECT_TRUE(VM.execute(Name)) << Name;
  }
}

TEST(ReferenceTest, SlotExchangeReturnsOldValue) {
  // Test the reference slot functions.
  //
  //   1.  An exchange returns the old word, and a load gives the new one.
  //   2.  N threads exchange distinct words. Each word is returned once. This
  //       is a best-effort race.

  {
    // An exchange returns the old word, and a load gives the new one.
    constexpr uint64_t Word = UINT64_C(0x8765432100010000);
    RefVariant Ref = RefVariant::makeI31(5);
    uint64_t *Slot = Runtime::RefSlot::word(Ref);
    EXPECT_EQ(Runtime::RefSlot::exchange(Slot, Word), 11U);
    EXPECT_EQ(Runtime::RefSlot::loadAcquire(Slot), Word);
    EXPECT_EQ(Runtime::RefSlot::loadRelaxed(Slot), Word);
    EXPECT_EQ(Ref.getOffset(), Word);
    EXPECT_EQ(Runtime::RefSlot::exchange(Slot, 0U), Word);
    EXPECT_EQ(Runtime::RefSlot::loadAcquire(Slot), 0U);
    EXPECT_EQ(Runtime::RefSlot::loadRelaxed(Slot), 0U);
    EXPECT_TRUE(Ref.isNull());
    const RefVariant &ConstRef = Ref;
    EXPECT_EQ(Runtime::RefSlot::word(ConstRef), Slot);
  }
  {
    // Threads exchange distinct words, and no word is lost, doubled, or torn.
    constexpr uint32_t Threads = 4;
    constexpr uint32_t Count = 10000;
    // Both halves of a word have the same number.
    constexpr auto MakeWord = [](uint64_t N) { return (N << 32) | N; };
    RefVariant Ref = RefVariant::makeI31(5);
    uint64_t *Slot = Runtime::RefSlot::word(Ref);
    std::vector<std::vector<uint64_t>> Returned(Threads);
    std::vector<std::thread> Workers;
    for (uint32_t T = 0; T < Threads; ++T) {
      Workers.emplace_back([&, T] {
        for (uint32_t I = 0; I < Count; ++I) {
          Returned[T].push_back(
              Runtime::RefSlot::exchange(Slot, MakeWord(T * Count + I + 100U)));
        }
      });
    }
    for (auto &W : Workers) {
      W.join();
    }
    std::vector<uint64_t> Seen{Runtime::RefSlot::loadAcquire(Slot)};
    for (const auto &R : Returned) {
      Seen.insert(Seen.end(), R.begin(), R.end());
    }
    std::vector<uint64_t> Expected{11U};
    for (uint32_t V = 0; V < Threads * Count; ++V) {
      Expected.push_back(MakeWord(V + 100U));
    }
    std::sort(Seen.begin(), Seen.end());
    std::sort(Expected.begin(), Expected.end());
    EXPECT_EQ(Seen, Expected);
  }
}

} // namespace
