// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/validator/ValidatorRegressionTest.cpp - Wasm test suites
//===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains regression tests for WasmEdge Validator.
///
//===----------------------------------------------------------------------===//

#include "ast/module.h"
#include "common/spdlog.h"
#include "vm/vm.h"

#include <gtest/gtest.h>
#include <vector>

namespace {

using namespace std::literals;
using namespace WasmEdge;

// Encodes an unsigned 32-bit integer as LEB128.
static std::vector<WasmEdge::Byte> encodeLEB128(uint32_t Value) {
  std::vector<WasmEdge::Byte> Leb;
  do {
    WasmEdge::Byte Byte = Value & 0x7FU;
    Value >>= 7;
    if (Value != 0) {
      Byte |= 0x80U;
    }
    Leb.push_back(Byte);
  } while (Value != 0);
  return Leb;
}

// Generates a module whose type k+1 subtypes type k, giving a subtype chain of
// depth NumTotalTypes - 1.
static std::vector<WasmEdge::Byte>
generateWasmWithSubtypeChain(int NumTotalTypes) {
  std::vector<WasmEdge::Byte> WasmBytes;
  WasmBytes.reserve(static_cast<size_t>(NumTotalTypes) * 12 + 100);

  // 1. Preamble(magic number, wasm v1)
  WasmBytes.insert(WasmBytes.end(),
                   {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00});

  // 2. Type Section (ID 0x01)
  WasmBytes.push_back(0x01);
  uint32_t const TypeSectionPayloadSize =
      static_cast<uint32_t>(6 * NumTotalTypes);
  std::vector<WasmEdge::Byte> TypeSectionSizeLeb =
      encodeLEB128(TypeSectionPayloadSize);
  WasmBytes.insert(WasmBytes.end(), TypeSectionSizeLeb.begin(),
                   TypeSectionSizeLeb.end());

  WasmBytes.push_back(static_cast<WasmEdge::Byte>(NumTotalTypes));

  // First type entry (index 0): (sub (final) (func))
  WasmBytes.insert(WasmBytes.end(), {0x50, 0x00, 0x60, 0x00, 0x00});

  // Type k+1: (sub k (func)).
  for (int K = 0; K < NumTotalTypes - 1; ++K) {
    WasmBytes.push_back(0x50);
    WasmBytes.push_back(0x01);
    WasmBytes.push_back(static_cast<WasmEdge::Byte>(K));
    WasmBytes.push_back(0x60);
    WasmBytes.push_back(0x00);
    WasmBytes.push_back(0x00);
  }

  // 3. Function Section (ID 0x03) - Fixed content
  WasmBytes.insert(WasmBytes.end(), {0x03, 0x02, 0x01, 0x00});

  // 4. Export Section (ID 0x07) - Fixed content
  WasmBytes.insert(WasmBytes.end(),
                   {0x07, 0x08, 0x01, 0x04, 'm', 'a', 'i', 'n', 0x00, 0x00});

  // 5. Code Section (ID 0x0a) - Fixed content
  WasmBytes.insert(WasmBytes.end(), {0x0a, 0x05, 0x01, 0x03, 0x00, 0x01, 0x0b});

  // 6. Custom "name" Section (ID 0x00)
  // Build the entire payload of the "name" section to determine its size.
  std::vector<WasmEdge::Byte> NameSectionPayloadContent;

  // 6.1. Name of custom section: "name" (vec(byte))
  NameSectionPayloadContent.push_back(0x04);
  NameSectionPayloadContent.push_back('n');
  NameSectionPayloadContent.push_back('a');
  NameSectionPayloadContent.push_back('m');
  NameSectionPayloadContent.push_back('e');

  // 6.2. Function Names Subsection (ID 0x01)
  std::vector<WasmEdge::Byte> FuncNamesSubsectionContent;
  FuncNamesSubsectionContent.push_back(0x01);
  FuncNamesSubsectionContent.push_back(0x00);
  FuncNamesSubsectionContent.push_back(0x04);
  FuncNamesSubsectionContent.push_back('m');
  FuncNamesSubsectionContent.push_back('a');
  FuncNamesSubsectionContent.push_back('i');
  FuncNamesSubsectionContent.push_back('n');

  NameSectionPayloadContent.push_back(0x01);
  std::vector<WasmEdge::Byte> FuncNamesSubSizeLeb =
      encodeLEB128(static_cast<uint32_t>(FuncNamesSubsectionContent.size()));
  NameSectionPayloadContent.insert(NameSectionPayloadContent.end(),
                                   FuncNamesSubSizeLeb.begin(),
                                   FuncNamesSubSizeLeb.end());
  NameSectionPayloadContent.insert(NameSectionPayloadContent.end(),
                                   FuncNamesSubsectionContent.begin(),
                                   FuncNamesSubsectionContent.end());

  // 6.3. Type Names Subsection (ID 0x04)
  std::vector<WasmEdge::Byte> TypeNamesSubsectionContent;
  TypeNamesSubsectionContent.push_back(
      static_cast<WasmEdge::Byte>(NumTotalTypes));
  for (int I = 0; I < NumTotalTypes; ++I) {
    TypeNamesSubsectionContent.push_back(static_cast<WasmEdge::Byte>(I));
    std::string TypeNameStr = "t" + std::to_string(I);
    TypeNamesSubsectionContent.push_back(
        static_cast<WasmEdge::Byte>(TypeNameStr.length()));
    for (char C : TypeNameStr) {
      TypeNamesSubsectionContent.push_back(static_cast<WasmEdge::Byte>(C));
    }
  }

  NameSectionPayloadContent.push_back(0x04);
  std::vector<WasmEdge::Byte> TypeNamesSubSizeLeb =
      encodeLEB128(static_cast<uint32_t>(TypeNamesSubsectionContent.size()));
  NameSectionPayloadContent.insert(NameSectionPayloadContent.end(),
                                   TypeNamesSubSizeLeb.begin(),
                                   TypeNamesSubSizeLeb.end());
  NameSectionPayloadContent.insert(NameSectionPayloadContent.end(),
                                   TypeNamesSubsectionContent.begin(),
                                   TypeNamesSubsectionContent.end());

  // Add the custom "name" section to WasmBytes
  WasmBytes.push_back(0x00);
  std::vector<WasmEdge::Byte> NameSectionTotalSizeLeb =
      encodeLEB128(static_cast<uint32_t>(NameSectionPayloadContent.size()));
  WasmBytes.insert(WasmBytes.end(), NameSectionTotalSizeLeb.begin(),
                   NameSectionTotalSizeLeb.end());
  WasmBytes.insert(WasmBytes.end(), NameSectionPayloadContent.begin(),
                   NameSectionPayloadContent.end());

  return WasmBytes;
}

// Generates a Wasm module with one section that holds Count copies of an
// entry.
static std::vector<WasmEdge::Byte>
generateWasmWithEntries(WasmEdge::Byte SectionId, uint32_t Count,
                        std::initializer_list<WasmEdge::Byte> Entry) {
  std::vector<WasmEdge::Byte> Content = encodeLEB128(Count);
  for (uint32_t I = 0; I < Count; ++I) {
    Content.insert(Content.end(), Entry);
  }
  std::vector<WasmEdge::Byte> WasmBytes = {0x00, 0x61, 0x73, 0x6d,
                                           0x01, 0x00, 0x00, 0x00};
  WasmBytes.push_back(SectionId);
  std::vector<WasmEdge::Byte> SizeLeb =
      encodeLEB128(static_cast<uint32_t>(Content.size()));
  WasmBytes.insert(WasmBytes.end(), SizeLeb.begin(), SizeLeb.end());
  WasmBytes.insert(WasmBytes.end(), Content.begin(), Content.end());
  return WasmBytes;
}

TEST(ValidatorRegressionTest, TypeSection) {
  // Test the type section.
  //
  //   1.  A subtype chain of 64 types is valid, and one of 65 exceeds the depth
  //       limit.
  //   2.  A supertype index outside the type section is an invalid type index.
  //   3.  Equal types take the canonical index of the first one.

  // The subtype depth is limited to 63, so a chain of 64 types is the maximum.
  {
    Configure Conf;
    Loader::Loader LoadEngine(Conf);
    Validator::Validator ValidEngine(Conf);
    auto MaxDepthWasm = generateWasmWithSubtypeChain(64);
    auto MaxDepth = LoadEngine.parseModule(MaxDepthWasm);
    ASSERT_TRUE(MaxDepth);
    EXPECT_TRUE(ValidEngine.validate(**MaxDepth));
    auto TooDeepWasm = generateWasmWithSubtypeChain(65);
    auto TooDeep = LoadEngine.parseModule(TooDeepWasm);
    ASSERT_TRUE(TooDeep);
    auto TooDeepRes = ValidEngine.validate(**TooDeep);
    ASSERT_FALSE(TooDeepRes);
    EXPECT_EQ(TooDeepRes.error(), ErrCode::Value::InvalidSubType);
  }

  // A supertype index outside the type section is an invalid type index.
  {
    Configure Conf;
    Loader::Loader LoadEngine(Conf);
    Validator::Validator ValidEngine(Conf);
    // (module (type (func)) (type (sub 4294967295 (func))))
    std::array<WasmEdge::Byte, 24> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0E, 0x02, 0x60,
        0x00, 0x00, 0x50, 0x01, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F, 0x60, 0x00, 0x00};
    auto Mod = LoadEngine.parseModule(Wasm);
    ASSERT_TRUE(Mod);
    auto Res = ValidEngine.validate(**Mod);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::InvalidTypeIdx);
  }

  // Equal types take the first one's canonical index; the non-final $i differs.
  {
    Configure Conf;
    Loader::Loader LoadEngine(Conf);
    Validator::Validator ValidEngine(Conf);
    // (module
    //   (type $a (func (param i32)))
    //   (type $b (func (param i32)))
    //   (type $c (struct (field (ref $a))))
    //   (type $d (struct (field (ref $b))))
    //   (rec (type $e (struct (field (ref $f)))) (type $f (struct)))
    //   (rec (type $g (struct (field (ref $h)))) (type $h (struct)))
    //   (type $i (sub (func (param i32)))))
    std::array<WasmEdge::Byte, 53> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x2b, 0x07,
        0x60, 0x01, 0x7f, 0x00, 0x60, 0x01, 0x7f, 0x00, 0x5f, 0x01, 0x64,
        0x00, 0x00, 0x5f, 0x01, 0x64, 0x01, 0x00, 0x4e, 0x02, 0x5f, 0x01,
        0x64, 0x05, 0x00, 0x5f, 0x00, 0x4e, 0x02, 0x5f, 0x01, 0x64, 0x07,
        0x00, 0x5f, 0x00, 0x50, 0x00, 0x60, 0x01, 0x7f, 0x00};
    auto Mod = LoadEngine.parseModule(Wasm);
    ASSERT_TRUE(Mod);
    ASSERT_TRUE(ValidEngine.validate(**Mod));
    const auto Types = (*Mod)->getTypeSection().getContent();
    const std::array<uint32_t, 9> Expected = {0, 0, 2, 2, 4, 5, 4, 5, 8};
    ASSERT_EQ(Types.size(), Expected.size());
    for (uint32_t I = 0; I < Types.size(); I++) {
      EXPECT_EQ(Types[I].getCanonicalIndex().value_or(UINT32_MAX), Expected[I])
          << "type " << I;
    }
  }
}

TEST(ValidatorRegressionTest, ImportSection) {
  // Test the import section.
  //
  //   1.  A function import needs a function type.
  //   2.  A tag import needs a type index inside the type section, and a
  //       function type.

  // A function import of a struct type is an invalid type index.
  {
    Configure Conf;
    Loader::Loader LoadEngine(Conf);
    Validator::Validator ValidEngine(Conf);
    // (module
    //   (type (struct))
    //   (import "env" "f" (func (type 0))))
    std::array<WasmEdge::Byte, 24> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x03, 0x01, 0x5f,
        0x00, 0x02, 0x09, 0x01, 0x03, 0x65, 0x6e, 0x76, 0x01, 0x66, 0x00, 0x00};
    auto Mod = LoadEngine.parseModule(Wasm);
    ASSERT_TRUE(Mod);
    auto Res = ValidEngine.validate(**Mod);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::InvalidTypeIdx);
  }

  // A tag import of a type index outside the type section, and of a struct
  // type, is an invalid tag index.
  {
    Configure Conf;
    Loader::Loader LoadEngine(Conf);
    Validator::Validator ValidEngine(Conf);
    // (module
    //   (type (func))
    //   (import "env" "t" (tag (type 5))))
    std::array<WasmEdge::Byte, 26> RangeWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01,
        0x04, 0x01, 0x60, 0x00, 0x00, 0x02, 0x0a, 0x01, 0x03,
        0x65, 0x6e, 0x76, 0x01, 0x74, 0x04, 0x00, 0x05};
    auto Range = LoadEngine.parseModule(RangeWasm);
    ASSERT_TRUE(Range);
    auto RangeRes = ValidEngine.validate(**Range);
    ASSERT_FALSE(RangeRes);
    EXPECT_EQ(RangeRes.error(), ErrCode::Value::InvalidTagIdx);

    // (module
    //   (type (struct))
    //   (import "env" "t" (tag (type 0))))
    std::array<WasmEdge::Byte, 25> NotFuncWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01,
        0x03, 0x01, 0x5f, 0x00, 0x02, 0x0a, 0x01, 0x03, 0x65,
        0x6e, 0x76, 0x01, 0x74, 0x04, 0x00, 0x00};
    auto NotFunc = LoadEngine.parseModule(NotFuncWasm);
    ASSERT_TRUE(NotFunc);
    auto NotFuncRes = ValidEngine.validate(**NotFunc);
    ASSERT_FALSE(NotFuncRes);
    EXPECT_EQ(NotFuncRes.error(), ErrCode::Value::InvalidTagIdx);
  }
}

// A function needs a function type.
TEST(ValidatorRegressionTest, FunctionSection) {
  Configure Conf;
  Loader::Loader LoadEngine(Conf);
  Validator::Validator ValidEngine(Conf);
  // (module
  //   (type (struct))
  //   (func (type 0)))
  std::array<WasmEdge::Byte, 23> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x03, 0x01, 0x5f,
      0x00, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b};
  auto Mod = LoadEngine.parseModule(Wasm);
  ASSERT_TRUE(Mod);
  auto Res = ValidEngine.validate(**Mod);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::InvalidTypeIdx);
}

// A module with more than 100 tables must be rejected.
TEST(ValidatorRegressionTest, TableSection) {
  Configure Conf;
  Loader::Loader LoadEngine(Conf);
  Validator::Validator ValidEngine(Conf);

  // (module (table 0 funcref) ...), with 100 and with 101 tables.
  auto Wasm = generateWasmWithEntries(0x04, 100, {0x70, 0x00, 0x00});
  auto Result = LoadEngine.parseModule(Wasm);
  ASSERT_TRUE(Result);
  EXPECT_TRUE(ValidEngine.validate(**Result));

  Wasm = generateWasmWithEntries(0x04, 101, {0x70, 0x00, 0x00});
  Result = LoadEngine.parseModule(Wasm);
  ASSERT_TRUE(Result);
  auto ValidationResult = ValidEngine.validate(**Result);
  ASSERT_FALSE(ValidationResult);
  EXPECT_EQ(ValidationResult.error(), WasmEdge::ErrCode::Value::TooManyTables);
}

// A module with more than 100 memories must be rejected.
TEST(ValidatorRegressionTest, MemorySection) {
  Configure Conf;
  Loader::Loader LoadEngine(Conf);
  Validator::Validator ValidEngine(Conf);

  // (module (memory 0) ...), with 100 and with 101 memories.
  auto Wasm = generateWasmWithEntries(0x05, 100, {0x00, 0x00});
  auto Result = LoadEngine.parseModule(Wasm);
  ASSERT_TRUE(Result);
  EXPECT_TRUE(ValidEngine.validate(**Result));

  Wasm = generateWasmWithEntries(0x05, 101, {0x00, 0x00});
  Result = LoadEngine.parseModule(Wasm);
  ASSERT_TRUE(Result);
  auto ValidationResult = ValidEngine.validate(**Result);
  ASSERT_FALSE(ValidationResult);
  EXPECT_EQ(ValidationResult.error(),
            WasmEdge::ErrCode::Value::TooManyMemories);
}

// A tag needs a type index inside the type section, and a function type.
TEST(ValidatorRegressionTest, TagSection) {
  Configure Conf;
  Loader::Loader LoadEngine(Conf);
  Validator::Validator ValidEngine(Conf);
  // (module
  //   (type (func))
  //   (tag (type 5)))
  std::array<WasmEdge::Byte, 19> RangeWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
      0x01, 0x60, 0x00, 0x00, 0x0d, 0x03, 0x01, 0x00, 0x05};
  auto Range = LoadEngine.parseModule(RangeWasm);
  ASSERT_TRUE(Range);
  auto RangeRes = ValidEngine.validate(**Range);
  ASSERT_FALSE(RangeRes);
  EXPECT_EQ(RangeRes.error(), ErrCode::Value::InvalidTagIdx);

  // (module
  //   (type (struct))
  //   (tag (type 0)))
  std::array<WasmEdge::Byte, 18> NotFuncWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01,
      0x03, 0x01, 0x5f, 0x00, 0x0d, 0x03, 0x01, 0x00, 0x00};
  auto NotFunc = LoadEngine.parseModule(NotFuncWasm);
  ASSERT_TRUE(NotFunc);
  auto NotFuncRes = ValidEngine.validate(**NotFunc);
  ASSERT_FALSE(NotFuncRes);
  EXPECT_EQ(NotFuncRes.error(), ErrCode::Value::InvalidTagIdx);
}

// A tag export needs an index inside the tags of the module.
TEST(ValidatorRegressionTest, ExportSection) {
  Configure Conf;
  Loader::Loader LoadEngine(Conf);
  Validator::Validator ValidEngine(Conf);
  // (module (export "t" (tag 0)))
  std::array<WasmEdge::Byte, 15> Wasm{0x00, 0x61, 0x73, 0x6d, 0x01,
                                      0x00, 0x00, 0x00, 0x07, 0x05,
                                      0x01, 0x01, 0x74, 0x04, 0x00};
  auto Mod = LoadEngine.parseModule(Wasm);
  ASSERT_TRUE(Mod);
  auto Res = ValidEngine.validate(**Mod);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::InvalidTagIdx);
}

// An active element segment type must match the table element type.
TEST(ValidatorRegressionTest, ElementSection) {
  Configure Conf;
  Loader::Loader LoadEngine(Conf);
  Validator::Validator ValidEngine(Conf);
  // The segment type (ref $t0) is a supertype, not a subtype, of the table
  // element type (ref null $t1).
  // (module
  //   (type $t0 (sub (func)))
  //   (type $t1 (sub final $t0 (func)))
  //   (import "env" "f" (func (type $t0)))
  //   (table 1 (ref null $t1))
  //   (elem (table 0) (i32.const 0) (ref $t0) (ref.func 0)))
  std::array<WasmEdge::Byte, 54> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0c, 0x02,
      0x50, 0x00, 0x60, 0x00, 0x00, 0x4f, 0x01, 0x00, 0x60, 0x00, 0x00,
      0x02, 0x09, 0x01, 0x03, 0x65, 0x6e, 0x76, 0x01, 0x66, 0x00, 0x00,
      0x04, 0x05, 0x01, 0x63, 0x01, 0x00, 0x01, 0x09, 0x0c, 0x01, 0x06,
      0x00, 0x41, 0x00, 0x0b, 0x64, 0x00, 0x01, 0xd2, 0x00, 0x0b};
  auto Mod = LoadEngine.parseModule(Wasm);
  ASSERT_TRUE(Mod);
  auto Res = ValidEngine.validate(**Mod);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::TypeMismatch);
}

// A local group with count 0 still names a type, which must be a valid index.
TEST(ValidatorRegressionTest, CodeSection) {
  Configure Conf;
  Loader::Loader LoadEngine(Conf);
  Validator::Validator ValidEngine(Conf);
  // The function body declares 0 locals of type (ref null 5).
  // (module
  //   (type (struct (field i32)))
  //   (type (func))
  //   (func (type 1)))
  std::array<WasmEdge::Byte, 31> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02,
      0x5f, 0x01, 0x7f, 0x00, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x01,
      0x0a, 0x07, 0x01, 0x05, 0x01, 0x00, 0x63, 0x05, 0x0b};

  auto Mod = LoadEngine.parseModule(Wasm);
  ASSERT_TRUE(Mod);
  auto Res = ValidEngine.validate(**Mod);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::InvalidTypeIdx);
}

TEST(ValidatorRegressionTest, ControlInstruction) {
  // Test control instructions.
  //
  //   1.  br_on_null rejects an operand that is not a reference.
  //   2.  br_on_non_null rejects a label whose last result is not a reference.
  //   3.  br_on_cast rejects a label without a result.

  // br_on_null needs a reference operand.
  {
    Configure Conf;
    Loader::Loader LoadEngine(Conf);
    Validator::Validator ValidEngine(Conf);
    // (module (func i32.const 0 br_on_null 0 drop))
    std::array<WasmEdge::Byte, 29> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
        0x01, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x09,
        0x01, 0x07, 0x00, 0x41, 0x00, 0xd5, 0x00, 0x1a, 0x0b};
    auto Mod = LoadEngine.parseModule(Wasm);
    ASSERT_TRUE(Mod);
    auto Res = ValidEngine.validate(**Mod);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::InvalidBrRefType);
  }

  // br_on_non_null needs a label whose last result type is a reference type.
  {
    Configure Conf;
    Loader::Loader LoadEngine(Conf);
    Validator::Validator ValidEngine(Conf);
    // (module (func ref.null func br_on_non_null 0))
    std::array<WasmEdge::Byte, 28> EmptyWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
        0x01, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x08,
        0x01, 0x06, 0x00, 0xd0, 0x70, 0xd6, 0x00, 0x0b};
    auto Empty = LoadEngine.parseModule(EmptyWasm);
    ASSERT_TRUE(Empty);
    auto EmptyRes = ValidEngine.validate(**Empty);
    ASSERT_FALSE(EmptyRes);
    EXPECT_EQ(EmptyRes.error(), ErrCode::Value::InvalidBrRefType);

    // (module
    //   (func (result i32) ref.null func br_on_non_null 0 i32.const 0))
    std::array<WasmEdge::Byte, 31> NumberWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x05, 0x01,
        0x60, 0x00, 0x01, 0x7f, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x0a, 0x01,
        0x08, 0x00, 0xd0, 0x70, 0xd6, 0x00, 0x41, 0x00, 0x0b};
    auto Number = LoadEngine.parseModule(NumberWasm);
    ASSERT_TRUE(Number);
    auto NumberRes = ValidEngine.validate(**Number);
    ASSERT_FALSE(NumberRes);
    EXPECT_EQ(NumberRes.error(), ErrCode::Value::InvalidBrRefType);
  }

  // br_on_cast needs a label with a result to carry the cast reference.
  {
    Configure Conf;
    Loader::Loader LoadEngine(Conf);
    Validator::Validator ValidEngine(Conf);
    // (module (func ref.null any br_on_cast 0 anyref i31ref drop))
    std::array<WasmEdge::Byte, 33> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
        0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x0d, 0x01, 0x0b,
        0x00, 0xd0, 0x6e, 0xfb, 0x18, 0x03, 0x00, 0x6e, 0x6c, 0x1a, 0x0b};
    auto Mod = LoadEngine.parseModule(Wasm);
    ASSERT_TRUE(Mod);
    auto Res = ValidEngine.validate(**Mod);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::InvalidBrRefType);
  }
}

TEST(ValidatorRegressionTest, ReferenceInstruction) {
  // Test reference instructions.
  //
  //   1.  ref.cast accepts the bottom type left by unreachable.
  //   2.  ref.func on an imported function is valid with a declarative element
  //       segment.
  //   3.  array.new_fixed with a huge operand count underflows the stack,
  //       passes after unreachable, and still checks the operands it can see.
  //   4.  struct.new_default and array.new_default reject a field type that is
  //       not defaultable.
  //   5.  ref.as_non_null rejects an operand that is not a reference.
  //   6.  struct.new rejects a type that is not a struct type.
  //   7.  struct.get and struct.set reject a field index outside the struct.
  //   8.  struct.get and array.get take an unpacked field, and their signed
  //       forms take a packed field.

  // ref.cast must accept the bottom type that unreachable leaves on the stack.
  {
    Configure Conf;
    Loader::Loader LoadEngine(Conf);
    Validator::Validator ValidEngine(Conf);
    // (module
    //   (type (func))
    //   (func (type 0) unreachable  ref.cast (ref null func)  drop))
    std::array<WasmEdge::Byte, 29> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
        0x01, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x09,
        0x01, 0x07, 0x00, 0x00, 0xfb, 0x17, 0x70, 0x1a, 0x0b};
    auto Mod = LoadEngine.parseModule(Wasm);
    ASSERT_TRUE(Mod);
    EXPECT_TRUE(ValidEngine.validate(**Mod));
  }

  // ref.func on an imported function declared by a declarative element segment.
  {
    Configure Conf;
    Loader::Loader LoadEngine(Conf);
    Validator::Validator ValidEngine(Conf);
    // (module
    //   (type (func))
    //   (import "env" "f" (func (type 0)))
    //   (elem declare func 0)
    //   (func (type 0) ref.func 0 drop))
    std::array<WasmEdge::Byte, 45> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
        0x00, 0x00, 0x02, 0x09, 0x01, 0x03, 0x65, 0x6e, 0x76, 0x01, 0x66, 0x00,
        0x00, 0x03, 0x02, 0x01, 0x00, 0x09, 0x05, 0x01, 0x03, 0x00, 0x01, 0x00,
        0x0a, 0x07, 0x01, 0x05, 0x00, 0xd2, 0x00, 0x1a, 0x0b};
    auto Mod = LoadEngine.parseModule(Wasm);
    ASSERT_TRUE(Mod);
    EXPECT_TRUE(ValidEngine.validate(**Mod));
  }

  // A huge array.new_fixed operand count must fail with a stack underflow, pass
  // after unreachable, and still check the operands it can see.
  {
    // Without the limit of the array length, the count gets to the operands.
    Configure Conf;
    Conf.getRuntimeConfigure().setMaxArrayNewFixedLength(UINT32_MAX);
    Loader::Loader LoadEngine(Conf);
    Validator::Validator ValidEngine(Conf);
    // (module
    //   (type (array i32))
    //   (type (func))
    //   (func (type 1) array.new_fixed 0 0xFFFFFFFF  drop))
    std::array<WasmEdge::Byte, 36> UnderflowWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x07, 0x02, 0x5e,
        0x7f, 0x00, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x01, 0x0a, 0x0d, 0x01,
        0x0b, 0x00, 0xfb, 0x08, 0x00, 0xff, 0xff, 0xff, 0xff, 0x0f, 0x1a, 0x0b};
    auto Underflow = LoadEngine.parseModule(UnderflowWasm);
    ASSERT_TRUE(Underflow);
    auto UnderflowRes = ValidEngine.validate(**Underflow);
    ASSERT_FALSE(UnderflowRes);
    EXPECT_EQ(UnderflowRes.error(), ErrCode::Value::TypeMismatch);

    // (module
    //   (type (array i32))
    //   (type (func))
    //   (func (type 1) unreachable  array.new_fixed 0 0xFFFFFFFF  drop))
    std::array<WasmEdge::Byte, 37> UnreachableWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x07,
        0x02, 0x5e, 0x7f, 0x00, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01,
        0x01, 0x0a, 0x0e, 0x01, 0x0c, 0x00, 0x00, 0xfb, 0x08, 0x00,
        0xff, 0xff, 0xff, 0xff, 0x0f, 0x1a, 0x0b};
    auto Unreachable = LoadEngine.parseModule(UnreachableWasm);
    ASSERT_TRUE(Unreachable);
    EXPECT_TRUE(ValidEngine.validate(**Unreachable));

    // (module
    //   (type (array i32))
    //   (type (func))
    //   (func (type 1)
    //     unreachable  i64.const 0  array.new_fixed 0 0xFFFFFFFF  drop))
    std::array<WasmEdge::Byte, 39> MismatchWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x07,
        0x02, 0x5e, 0x7f, 0x00, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01,
        0x01, 0x0a, 0x10, 0x01, 0x0e, 0x00, 0x00, 0x42, 0x00, 0xfb,
        0x08, 0x00, 0xff, 0xff, 0xff, 0xff, 0x0f, 0x1a, 0x0b};
    auto Mismatch = LoadEngine.parseModule(MismatchWasm);
    ASSERT_TRUE(Mismatch);
    auto MismatchRes = ValidEngine.validate(**Mismatch);
    ASSERT_FALSE(MismatchRes);
    EXPECT_EQ(MismatchRes.error(), ErrCode::Value::TypeMismatch);
  }

  // struct.new_default and array.new_default need a defaultable field type.
  {
    Configure Conf;
    Loader::Loader LoadEngine(Conf);
    Validator::Validator ValidEngine(Conf);
    // (module
    //   (type $s (struct (field (ref func))))
    //   (func (drop (struct.new_default $s))))
    std::array<WasmEdge::Byte, 33> StructNewWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x02,
        0x5f, 0x01, 0x64, 0x70, 0x00, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01,
        0x01, 0x0a, 0x08, 0x01, 0x06, 0x00, 0xfb, 0x01, 0x00, 0x1a, 0x0b};
    auto StructNew = LoadEngine.parseModule(StructNewWasm);
    ASSERT_TRUE(StructNew);
    auto StructNewRes = ValidEngine.validate(**StructNew);
    ASSERT_FALSE(StructNewRes);
    EXPECT_EQ(StructNewRes.error(), ErrCode::Value::InvalidNotDefaultableField);

    // (module
    //   (type $a (array (ref func)))
    //   (func (drop (array.new_default $a (i32.const 1)))))
    std::array<WasmEdge::Byte, 34> ArrayNewWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x5e,
        0x64, 0x70, 0x00, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x01, 0x0a, 0x0a,
        0x01, 0x08, 0x00, 0x41, 0x01, 0xfb, 0x07, 0x00, 0x1a, 0x0b};
    auto ArrayNew = LoadEngine.parseModule(ArrayNewWasm);
    ASSERT_TRUE(ArrayNew);
    auto ArrayNewRes = ValidEngine.validate(**ArrayNew);
    ASSERT_FALSE(ArrayNewRes);
    EXPECT_EQ(ArrayNewRes.error(), ErrCode::Value::InvalidNotDefaultableArray);
  }

  // ref.as_non_null needs a reference operand.
  {
    Configure Conf;
    Loader::Loader LoadEngine(Conf);
    Validator::Validator ValidEngine(Conf);
    // (module (func i32.const 0 ref.as_non_null drop))
    std::array<WasmEdge::Byte, 28> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
        0x01, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x08,
        0x01, 0x06, 0x00, 0x41, 0x00, 0xd4, 0x1a, 0x0b};
    auto Mod = LoadEngine.parseModule(Wasm);
    ASSERT_TRUE(Mod);
    auto Res = ValidEngine.validate(**Mod);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::TypeMismatch);
  }

  // struct.new needs a struct type.
  {
    Configure Conf;
    Loader::Loader LoadEngine(Conf);
    Validator::Validator ValidEngine(Conf);
    // (module
    //   (type (func))
    //   (func struct.new 0 drop))
    std::array<WasmEdge::Byte, 28> Wasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04,
        0x01, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x08,
        0x01, 0x06, 0x00, 0xfb, 0x00, 0x00, 0x1a, 0x0b};
    auto Mod = LoadEngine.parseModule(Wasm);
    ASSERT_TRUE(Mod);
    auto Res = ValidEngine.validate(**Mod);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), ErrCode::Value::TypeMismatch);
  }

  // struct.get and struct.set need a field index inside the struct.
  {
    Configure Conf;
    Loader::Loader LoadEngine(Conf);
    Validator::Validator ValidEngine(Conf);
    // (module
    //   (type (struct))
    //   (func ref.null 0 struct.get 0 5 drop))
    std::array<WasmEdge::Byte, 33> GetWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x02,
        0x5f, 0x00, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x01, 0x0a, 0x0b,
        0x01, 0x09, 0x00, 0xd0, 0x00, 0xfb, 0x02, 0x00, 0x05, 0x1a, 0x0b};
    auto Get = LoadEngine.parseModule(GetWasm);
    ASSERT_TRUE(Get);
    auto GetRes = ValidEngine.validate(**Get);
    ASSERT_FALSE(GetRes);
    EXPECT_EQ(GetRes.error(), ErrCode::Value::InvalidFieldIdx);

    // (module
    //   (type (struct))
    //   (func ref.null 0 i32.const 0 struct.set 0 5))
    std::array<WasmEdge::Byte, 34> SetWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x02, 0x5f,
        0x00, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x01, 0x0a, 0x0c, 0x01, 0x0a,
        0x00, 0xd0, 0x00, 0x41, 0x00, 0xfb, 0x05, 0x00, 0x05, 0x0b};
    auto Set = LoadEngine.parseModule(SetWasm);
    ASSERT_TRUE(Set);
    auto SetRes = ValidEngine.validate(**Set);
    ASSERT_FALSE(SetRes);
    EXPECT_EQ(SetRes.error(), ErrCode::Value::InvalidFieldIdx);
  }

  // struct.get and array.get need an unpacked field, and struct.get_s and
  // array.get_s need a packed field.
  {
    Configure Conf;
    Loader::Loader LoadEngine(Conf);
    Validator::Validator ValidEngine(Conf);
    // (module
    //   (type (struct (field i8)))
    //   (func ref.null 0 struct.get 0 0 drop))
    std::array<WasmEdge::Byte, 35> StructGetWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x5f,
        0x01, 0x78, 0x00, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x01, 0x0a, 0x0b,
        0x01, 0x09, 0x00, 0xd0, 0x00, 0xfb, 0x02, 0x00, 0x00, 0x1a, 0x0b};
    auto StructGet = LoadEngine.parseModule(StructGetWasm);
    ASSERT_TRUE(StructGet);
    auto StructGetRes = ValidEngine.validate(**StructGet);
    ASSERT_FALSE(StructGetRes);
    EXPECT_EQ(StructGetRes.error(), ErrCode::Value::InvalidPackedField);

    // (module
    //   (type (struct (field i32)))
    //   (func ref.null 0 struct.get_s 0 0 drop))
    std::array<WasmEdge::Byte, 35> StructGetSWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x5f,
        0x01, 0x7f, 0x00, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x01, 0x0a, 0x0b,
        0x01, 0x09, 0x00, 0xd0, 0x00, 0xfb, 0x03, 0x00, 0x00, 0x1a, 0x0b};
    auto StructGetS = LoadEngine.parseModule(StructGetSWasm);
    ASSERT_TRUE(StructGetS);
    auto StructGetSRes = ValidEngine.validate(**StructGetS);
    ASSERT_FALSE(StructGetSRes);
    EXPECT_EQ(StructGetSRes.error(), ErrCode::Value::InvalidUnpackedField);

    // (module
    //   (type (array i8))
    //   (func ref.null 0 i32.const 0 array.get 0 drop))
    std::array<WasmEdge::Byte, 35> ArrayGetWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x07, 0x02, 0x5e,
        0x78, 0x00, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x01, 0x0a, 0x0c, 0x01,
        0x0a, 0x00, 0xd0, 0x00, 0x41, 0x00, 0xfb, 0x0b, 0x00, 0x1a, 0x0b};
    auto ArrayGet = LoadEngine.parseModule(ArrayGetWasm);
    ASSERT_TRUE(ArrayGet);
    auto ArrayGetRes = ValidEngine.validate(**ArrayGet);
    ASSERT_FALSE(ArrayGetRes);
    EXPECT_EQ(ArrayGetRes.error(), ErrCode::Value::InvalidPackedArray);

    // (module
    //   (type (array i32))
    //   (func ref.null 0 i32.const 0 array.get_s 0 drop))
    std::array<WasmEdge::Byte, 35> ArrayGetSWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x07, 0x02, 0x5e,
        0x7f, 0x00, 0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x01, 0x0a, 0x0c, 0x01,
        0x0a, 0x00, 0xd0, 0x00, 0x41, 0x00, 0xfb, 0x0c, 0x00, 0x1a, 0x0b};
    auto ArrayGetS = LoadEngine.parseModule(ArrayGetSWasm);
    ASSERT_TRUE(ArrayGetS);
    auto ArrayGetSRes = ValidEngine.validate(**ArrayGetS);
    ASSERT_FALSE(ArrayGetSRes);
    EXPECT_EQ(ArrayGetSRes.error(), ErrCode::Value::InvalidUnpackedArray);
  }
}

TEST(ValidatorRegressionTest, NumericInstruction) {
  // Test numeric instructions.
  //
  //   1.  Wide arithmetic takes its i64 operands under any stack prefix and
  //       rejects a wrong operand type and a wrong result type.
  //   2.  Wide arithmetic after unreachable accepts bottom operands and still
  //       checks the operands it can see.

  // Wide arithmetic takes its i64 operands under any stack prefix and rejects a
  // wrong operand type and a wrong result type.
  {
    Configure Conf;
    Conf.addProposal(Proposal::WideArithmetic);
    Loader::Loader LoadEngine(Conf);
    Validator::Validator ValidEngine(Conf);
    // (module
    //   (func (param i32 i64 i64 i64 i64) (result i32 i64 i64)
    //     local.get 0 local.get 1 local.get 2 local.get 3 local.get 4
    //     i64.add128)
    //   (func (param i32 i64 i64) (result i32 i64 i64)
    //     local.get 0 local.get 1 local.get 2 i64.mul_wide_s))
    std::array<WasmEdge::Byte, 65> ValidWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x15, 0x02,
        0x60, 0x05, 0x7f, 0x7e, 0x7e, 0x7e, 0x7e, 0x03, 0x7f, 0x7e, 0x7e,
        0x60, 0x03, 0x7f, 0x7e, 0x7e, 0x03, 0x7f, 0x7e, 0x7e, 0x03, 0x03,
        0x02, 0x00, 0x01, 0x0a, 0x1b, 0x02, 0x0e, 0x00, 0x20, 0x00, 0x20,
        0x01, 0x20, 0x02, 0x20, 0x03, 0x20, 0x04, 0xfc, 0x13, 0x0b, 0x0a,
        0x00, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0xfc, 0x15, 0x0b};
    auto Valid = LoadEngine.parseModule(ValidWasm);
    ASSERT_TRUE(Valid);
    EXPECT_TRUE(ValidEngine.validate(**Valid));

    // (module
    //   (func (param i64 i64 i64 i32) (result i64 i64)
    //     local.get 0 local.get 1 local.get 2 local.get 3
    //     i64.add128))
    std::array<WasmEdge::Byte, 40> Add128OperandWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0a,
        0x01, 0x60, 0x04, 0x7e, 0x7e, 0x7e, 0x7f, 0x02, 0x7e, 0x7e,
        0x03, 0x02, 0x01, 0x00, 0x0a, 0x0e, 0x01, 0x0c, 0x00, 0x20,
        0x00, 0x20, 0x01, 0x20, 0x02, 0x20, 0x03, 0xfc, 0x13, 0x0b};
    auto Add128Operand = LoadEngine.parseModule(Add128OperandWasm);
    ASSERT_TRUE(Add128Operand);
    auto Add128OperandRes = ValidEngine.validate(**Add128Operand);
    ASSERT_FALSE(Add128OperandRes);
    EXPECT_EQ(Add128OperandRes.error(), ErrCode::Value::TypeMismatch);

    // (module
    //   (func (param f32 i64) (result i64 i64)
    //     local.get 0 local.get 1
    //     i64.mul_wide_u))
    std::array<WasmEdge::Byte, 34> MulWideUOperandWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x01, 0x60,
        0x02, 0x7d, 0x7e, 0x02, 0x7e, 0x7e, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x0a,
        0x01, 0x08, 0x00, 0x20, 0x00, 0x20, 0x01, 0xfc, 0x16, 0x0b};
    auto MulWideUOperand = LoadEngine.parseModule(MulWideUOperandWasm);
    ASSERT_TRUE(MulWideUOperand);
    auto MulWideUOperandRes = ValidEngine.validate(**MulWideUOperand);
    ASSERT_FALSE(MulWideUOperandRes);
    EXPECT_EQ(MulWideUOperandRes.error(), ErrCode::Value::TypeMismatch);

    // (module
    //   (func (param i64 i64 i64 i64) (result i32 i64)
    //     local.get 0 local.get 1 local.get 2 local.get 3
    //     i64.sub128))
    std::array<WasmEdge::Byte, 40> Sub128ResultWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0a,
        0x01, 0x60, 0x04, 0x7e, 0x7e, 0x7e, 0x7e, 0x02, 0x7f, 0x7e,
        0x03, 0x02, 0x01, 0x00, 0x0a, 0x0e, 0x01, 0x0c, 0x00, 0x20,
        0x00, 0x20, 0x01, 0x20, 0x02, 0x20, 0x03, 0xfc, 0x14, 0x0b};
    auto Sub128Result = LoadEngine.parseModule(Sub128ResultWasm);
    ASSERT_TRUE(Sub128Result);
    auto Sub128ResultRes = ValidEngine.validate(**Sub128Result);
    ASSERT_FALSE(Sub128ResultRes);
    EXPECT_EQ(Sub128ResultRes.error(), ErrCode::Value::TypeMismatch);

    // (module
    //   (func (param i64 i64) (result i64 f64)
    //     local.get 0 local.get 1
    //     i64.mul_wide_s))
    std::array<WasmEdge::Byte, 34> MulWideSResultWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x01, 0x60,
        0x02, 0x7e, 0x7e, 0x02, 0x7e, 0x7c, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x0a,
        0x01, 0x08, 0x00, 0x20, 0x00, 0x20, 0x01, 0xfc, 0x15, 0x0b};
    auto MulWideSResult = LoadEngine.parseModule(MulWideSResultWasm);
    ASSERT_TRUE(MulWideSResult);
    auto MulWideSResultRes = ValidEngine.validate(**MulWideSResult);
    ASSERT_FALSE(MulWideSResultRes);
    EXPECT_EQ(MulWideSResultRes.error(), ErrCode::Value::TypeMismatch);
  }

  // Wide arithmetic after unreachable accepts bottom operands but still checks
  // the operands it can see.
  {
    Configure Conf;
    Conf.addProposal(Proposal::WideArithmetic);
    Loader::Loader LoadEngine(Conf);
    Validator::Validator ValidEngine(Conf);
    // (module
    //   (func (result i64 i64) unreachable i64.add128)
    //   (func (result i64 i64) unreachable i64.mul_wide_u))
    std::array<WasmEdge::Byte, 36> BottomWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01, 0x60,
        0x00, 0x02, 0x7e, 0x7e, 0x03, 0x03, 0x02, 0x00, 0x00, 0x0a, 0x0d, 0x02,
        0x05, 0x00, 0x00, 0xfc, 0x13, 0x0b, 0x05, 0x00, 0x00, 0xfc, 0x16, 0x0b};
    auto Bottom = LoadEngine.parseModule(BottomWasm);
    ASSERT_TRUE(Bottom);
    EXPECT_TRUE(ValidEngine.validate(**Bottom));

    // (module
    //   (func (result i64 i64)
    //     unreachable i32.const 0 i64.sub128))
    std::array<WasmEdge::Byte, 31> Sub128MismatchWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01,
        0x60, 0x00, 0x02, 0x7e, 0x7e, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x09,
        0x01, 0x07, 0x00, 0x00, 0x41, 0x00, 0xfc, 0x14, 0x0b};
    auto Sub128Mismatch = LoadEngine.parseModule(Sub128MismatchWasm);
    ASSERT_TRUE(Sub128Mismatch);
    auto Sub128MismatchRes = ValidEngine.validate(**Sub128Mismatch);
    ASSERT_FALSE(Sub128MismatchRes);
    EXPECT_EQ(Sub128MismatchRes.error(), ErrCode::Value::TypeMismatch);

    // (module
    //   (func (result i64 i64)
    //     unreachable i32.const 0 i64.mul_wide_s))
    std::array<WasmEdge::Byte, 31> MulWideSMismatchWasm{
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x06, 0x01,
        0x60, 0x00, 0x02, 0x7e, 0x7e, 0x03, 0x02, 0x01, 0x00, 0x0a, 0x09,
        0x01, 0x07, 0x00, 0x00, 0x41, 0x00, 0xfc, 0x15, 0x0b};
    auto MulWideSMismatch = LoadEngine.parseModule(MulWideSMismatchWasm);
    ASSERT_TRUE(MulWideSMismatch);
    auto MulWideSMismatchRes = ValidEngine.validate(**MulWideSMismatch);
    ASSERT_FALSE(MulWideSMismatchRes);
    EXPECT_EQ(MulWideSMismatchRes.error(), ErrCode::Value::TypeMismatch);
  }
}

// A disabled proposal rejects the modules that need it, and no others.
TEST(ValidatorRegressionTest, DisabledProposals) {
  // Test disabled proposals.
  //
  //   1.  A mutable global export needs the ImportExportMutGlobals proposal.
  //   2.  A global.get of a defined global needs the ExtendedConst proposal.
  //   3.  An i32.add in a constant expression needs the ExtendedConst proposal.

  // (module (global (export "g") (mut i32) (i32.const 0)))
  std::array<WasmEdge::Byte, 23> MutGlobalWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x06, 0x06, 0x01, 0x7f,
      0x01, 0x41, 0x00, 0x0b, 0x07, 0x05, 0x01, 0x01, 0x67, 0x03, 0x00};
  // (module (global i32 (i32.const 1)) (global i32 (global.get 0)))
  std::array<WasmEdge::Byte, 21> GlobalGetWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x06, 0x0b, 0x02,
      0x7f, 0x00, 0x41, 0x01, 0x0b, 0x7f, 0x00, 0x23, 0x00, 0x0b};
  // (module (global i32 (i32.add (i32.const 1) (i32.const 2))))
  std::array<WasmEdge::Byte, 19> ConstAddWasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x06, 0x09,
      0x01, 0x7f, 0x00, 0x41, 0x01, 0x41, 0x02, 0x6a, 0x0b};

  auto Validate = [](Span<const Byte> Wasm, Proposal Disabled) -> Expect<void> {
    Configure Conf;
    Conf.removeProposal(Disabled);
    Loader::Loader LoadEngine(Conf);
    Validator::Validator ValidEngine(Conf);
    EXPECTED_TRY(auto Mod, LoadEngine.parseModule(Wasm));
    return ValidEngine.validate(*Mod);
  };

  // A mutable global export needs the ImportExportMutGlobals proposal.
  EXPECT_TRUE(Validate(MutGlobalWasm, Proposal::TailCall));
  auto Res = Validate(MutGlobalWasm, Proposal::ImportExportMutGlobals);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::MalformedMutability);

  // A global.get of a defined global needs the ExtendedConst proposal.
  EXPECT_TRUE(Validate(GlobalGetWasm, Proposal::FunctionReferences));
  Res = Validate(GlobalGetWasm, Proposal::ExtendedConst);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::InvalidGlobalIdx);

  // An i32.add in a constant expression needs the ExtendedConst proposal.
  EXPECT_TRUE(Validate(ConstAddWasm, Proposal::FunctionReferences));
  Res = Validate(ConstAddWasm, Proposal::ExtendedConst);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::ConstExprRequired);
}

// A module above a limit is rejected with the error of that limit.
TEST(ValidatorRegressionTest, ModuleLimits) {
  // Test the limits of a module.
  //
  //   1.  The module is valid when every limit equals its numbers.
  //   2.  One limit below the number of types, imports, functions, tables,
  //       memories, globals, tags, exports, element segments, data segments,
  //       items of an element segment, bytes of a function body, locals, or
  //       operands of array.new_fixed is the error of that limit.

  // (module
  //   (type (func (param i32 i32) (result i32 i32)))
  //   (type (func))
  //   (type (array i32))
  //   (import "e" "f" (func (type 0)))
  //   (import "e" "g" (global i32))
  //   (func (type 0) (local i32)
  //     (drop (array.new_fixed 2 2 (i32.const 0) (i32.const 0)))
  //     (local.get 0)
  //     (local.get 1))
  //   (table 0 funcref)
  //   (table 0 funcref)
  //   (memory 0)
  //   (memory 0)
  //   (global i32 (i32.const 0))
  //   (tag (type 1))
  //   (tag (type 1))
  //   (export "a" (func 0))
  //   (export "b" (func 1))
  //   (elem func 0 1)
  //   (elem func 1)
  //   (data "")
  //   (data ""))
  std::array<WasmEdge::Byte, 126> Wasm{
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0e, 0x03, 0x60,
      0x02, 0x7f, 0x7f, 0x02, 0x7f, 0x7f, 0x60, 0x00, 0x00, 0x5e, 0x7f, 0x00,
      0x02, 0x0e, 0x02, 0x01, 0x65, 0x01, 0x66, 0x00, 0x00, 0x01, 0x65, 0x01,
      0x67, 0x03, 0x7f, 0x00, 0x03, 0x02, 0x01, 0x00, 0x04, 0x07, 0x02, 0x70,
      0x00, 0x00, 0x70, 0x00, 0x00, 0x05, 0x05, 0x02, 0x00, 0x00, 0x00, 0x00,
      0x0d, 0x05, 0x02, 0x00, 0x01, 0x00, 0x01, 0x06, 0x06, 0x01, 0x7f, 0x00,
      0x41, 0x00, 0x0b, 0x07, 0x09, 0x02, 0x01, 0x61, 0x00, 0x00, 0x01, 0x62,
      0x00, 0x01, 0x09, 0x0a, 0x02, 0x01, 0x00, 0x02, 0x00, 0x01, 0x01, 0x00,
      0x01, 0x01, 0x0a, 0x13, 0x01, 0x11, 0x01, 0x01, 0x7f, 0x41, 0x00, 0x41,
      0x00, 0xfb, 0x08, 0x02, 0x02, 0x1a, 0x20, 0x00, 0x20, 0x01, 0x0b, 0x0b,
      0x05, 0x02, 0x01, 0x00, 0x01, 0x00};

  // The loader takes the module, and the validator checks these limits.
  auto Validate = [&Wasm](const Configure &Conf) -> Expect<void> {
    Loader::Loader LoadEngine(Conf);
    Validator::Validator ValidEngine(Conf);
    auto Mod = LoadEngine.parseModule(Wasm);
    EXPECT_TRUE(Mod);
    if (!Mod) {
      return Unexpect(Mod.error());
    }
    return ValidEngine.validate(**Mod);
  };

  // The module is valid when every limit equals its numbers.
  Configure Conf;
  auto &RuntimeConf = Conf.getRuntimeConfigure();
  RuntimeConf.setMaxTypeCount(3);
  RuntimeConf.setMaxImportCount(2);
  RuntimeConf.setMaxFuncCount(2);
  RuntimeConf.setMaxTableCount(2);
  RuntimeConf.setMaxMemoryCount(2);
  RuntimeConf.setMaxGlobalCount(2);
  RuntimeConf.setMaxTagCount(2);
  RuntimeConf.setMaxExportCount(2);
  RuntimeConf.setMaxElementSegmentCount(2);
  RuntimeConf.setMaxDataSegmentCount(2);
  RuntimeConf.setMaxElementSegmentLength(2);
  RuntimeConf.setMaxFuncSize(17);
  RuntimeConf.setMaxFuncLocalCount(3);
  RuntimeConf.setMaxArrayNewFixedLength(2);
  EXPECT_TRUE(Validate(Conf));

  // The module has 3 types.
  RuntimeConf.setMaxTypeCount(2);
  auto Res = Validate(Conf);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::TooManyTypes);
  RuntimeConf.setMaxTypeCount(3);

  // The module has 2 imports.
  RuntimeConf.setMaxImportCount(1);
  Res = Validate(Conf);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::TooManyImports);
  RuntimeConf.setMaxImportCount(2);

  // The module has 2 functions, one of them imported.
  RuntimeConf.setMaxFuncCount(1);
  Res = Validate(Conf);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::TooManyFuncs);
  RuntimeConf.setMaxFuncCount(2);

  // The module has 2 tables.
  RuntimeConf.setMaxTableCount(1);
  Res = Validate(Conf);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::TooManyTables);
  RuntimeConf.setMaxTableCount(2);

  // The module has 2 memories.
  RuntimeConf.setMaxMemoryCount(1);
  Res = Validate(Conf);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::TooManyMemories);
  RuntimeConf.setMaxMemoryCount(2);

  // The module has 2 globals, one of them imported.
  RuntimeConf.setMaxGlobalCount(1);
  Res = Validate(Conf);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::TooManyGlobals);
  RuntimeConf.setMaxGlobalCount(2);

  // The module has 2 tags.
  RuntimeConf.setMaxTagCount(1);
  Res = Validate(Conf);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::TooManyTags);
  RuntimeConf.setMaxTagCount(2);

  // The module has 2 exports.
  RuntimeConf.setMaxExportCount(1);
  Res = Validate(Conf);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::TooManyExports);
  RuntimeConf.setMaxExportCount(2);

  // The module has 2 element segments.
  RuntimeConf.setMaxElementSegmentCount(1);
  Res = Validate(Conf);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::TooManyElemSegs);
  RuntimeConf.setMaxElementSegmentCount(2);

  // The module has 2 data segments.
  RuntimeConf.setMaxDataSegmentCount(1);
  Res = Validate(Conf);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::TooManyDataSegs);
  RuntimeConf.setMaxDataSegmentCount(2);

  // The module has an element segment of 2 items.
  RuntimeConf.setMaxElementSegmentLength(1);
  Res = Validate(Conf);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::ElemSegTooLong);
  RuntimeConf.setMaxElementSegmentLength(2);

  // The module has a function body of 17 bytes.
  RuntimeConf.setMaxFuncSize(16);
  Res = Validate(Conf);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::FuncTooLarge);
  RuntimeConf.setMaxFuncSize(17);

  // The module has a function of 3 locals, 2 of them parameters.
  RuntimeConf.setMaxFuncLocalCount(2);
  Res = Validate(Conf);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::TooManyFuncLocals);
  RuntimeConf.setMaxFuncLocalCount(3);

  // The module has an array.new_fixed instruction of 2 operands.
  RuntimeConf.setMaxArrayNewFixedLength(1);
  Res = Validate(Conf);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), ErrCode::Value::FixedArrayTooLong);
  RuntimeConf.setMaxArrayNewFixedLength(2);
}

} // namespace

GTEST_API_ int main(int argc, char **argv) {
  WasmEdge::Log::setErrorLoggingLevel();
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
