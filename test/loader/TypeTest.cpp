// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/loader/TypeTest.cpp - Load AST type unit tests ------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains unit tests for loading AST type nodes.
///
//===----------------------------------------------------------------------===//

#include "loader/loader.h"

#include <cstdint>
#include <gtest/gtest.h>
#include <vector>

// AST::Limit tests are contained in AST::MemoryType.

namespace {

WasmEdge::Configure Conf;
WasmEdge::Loader::Loader Ldr(Conf);
std::vector<uint8_t> prefixedVec(const std::vector<uint8_t> &Vec) {
  std::vector<uint8_t> PrefixVec = {
      0x00U, 0x61U, 0x73U, 0x6DU, // Magic
      0x01U, 0x00U, 0x00U, 0x00U  // Version
  };
  PrefixVec.reserve(PrefixVec.size() + Vec.size());
  PrefixVec.insert(PrefixVec.end(), Vec.begin(), Vec.end());
  return PrefixVec;
}

TEST(TypeTest, LoadFunctionType) {
  std::vector<uint8_t> Vec;

  Conf.setWASMStandard(WasmEdge::Standard::WASM_1);
  WasmEdge::Loader::Loader LdrWASM1(Conf);

  // 1. Test load function type.
  //
  //   1.  Load invalid empty function type.
  //   2.  Load invalid types of function type.
  //   3.  Load void parameter and result function type.
  //   4.  Load non-void parameter function type.
  //   5.  Load non-void result function type.
  //   6.  Load function type with parameters and result.
  //   7.  Load invalid parameters with unexpected end.
  //   8.  Load invalid results with unexpected end.
  //   9.  Load invalid parameters with invalid value types.
  //   10. Load invalid results with invalid value types.
  //   11. Load invalid parameters with ExternRef without Ref-Types proposal.
  //   12. Load invalid results with ExternRef without Ref-Types proposal.
  //   13. Load invalid parameters with invalid value types without Ref-Types
  //       proposal.
  //   14. Load invalid results with invalid value types without Ref-Types
  //       proposal.
  //   15. Load invalid function type with multi-value returns without
  //       Multi-Value proposal.
  //   16. Load invalid function type with bare type index in parameter list.
  //   17. Load invalid function type with bare type index in result list.
  //   18. Load invalid function type with packed type in parameter list.

  Vec = {
      0x01U, // Type section
      0x01U, // Content size = 1
      0x01U  // Vector length = 1
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x01U, // Type section
      0x04U, // Content size = 4
      0x01U, // Vector length = 1
      0xFFU, // Invalid function type header
      0x00U, // Parameter length = 0
      0x00U  // Result length = 0
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x01U, // Type section
      0x04U, // Content size = 4
      0x01U, // Vector length = 1
      0x60U, // Function type header
      0x00U, // Parameter length = 0
      0x00U  // Result length = 0
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x01U,                      // Type section
      0x08U,                      // Content size = 8
      0x01U,                      // Vector length = 1
      0x60U,                      // Function type header
      0x04U,                      // Parameter length = 4
      0x7CU, 0x7DU, 0x7EU, 0x7FU, // Parameter list
      0x00U                       // Result length = 0
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x01U, // Type section
      0x05U, // Content size = 5
      0x01U, // Vector length = 1
      0x60U, // Function type header
      0x00U, // Parameter length = 0
      0x01U, // Result length = 1
      0x7CU  // Result list
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x01U,                      // Type section
      0x09U,                      // Content size = 9
      0x01U,                      // Vector length = 1
      0x60U,                      // Function type header
      0x04U,                      // Parameter length = 4
      0x7CU, 0x7DU, 0x7EU, 0x7FU, // Parameter list
      0x01U,                      // Result length = 1
      0x7CU                       // Result list
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x01U,       // Type section
      0x05U,       // Content size = 5
      0x01U,       // Vector length = 1
      0x60U,       // Function type header
      0x04U,       // Parameter length = 4
      0x7CU, 0x7DU // Parameter list only in 2
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x01U,                      // Type section
      0x08U,                      // Content size = 8
      0x01U,                      // Vector length = 1
      0x60U,                      // Function type header
      0x04U,                      // Parameter length = 4
      0x7CU, 0x7DU, 0x7EU, 0x7FU, // Parameter list
      0x02U,                      // Result length = 2
      0x7CU                       // Result list only in 1
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x01U,        // Type section
      0x07U,        // Content size = 7
      0x01U,        // Vector length = 1
      0x60U,        // Function type header
      0x02U,        // Parameter length = 2
      0x6DU, 0x6DU, // Parameter list with invalid value types
      0x01U,        // Result length = 2
      0x7CU, 0x7FU  // Result list
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x01U,        // Type section
      0x07U,        // Content size = 7
      0x01U,        // Vector length = 1
      0x60U,        // Function type header
      0x02U,        // Parameter length = 2
      0x7CU, 0x7FU, // Parameter list
      0x01U,        // Result length = 2
      0x6DU, 0x6DU  // Result list with invalid value types
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x01U,        // Type section
      0x07U,        // Content size = 7
      0x01U,        // Vector length = 1
      0x60U,        // Function type header
      0x02U,        // Parameter length = 2
      0x6FU, 0x6FU, // Parameter list with ExternRef
      0x01U,        // Result length = 2
      0x7CU, 0x7FU  // Result list
  };
  EXPECT_FALSE(LdrWASM1.parseModule(prefixedVec(Vec)));

  Vec = {
      0x01U,        // Type section
      0x07U,        // Content size = 7
      0x01U,        // Vector length = 1
      0x60U,        // Function type header
      0x02U,        // Parameter length = 2
      0x7CU, 0x7FU, // Parameter list
      0x01U,        // Result length = 2
      0x6FU, 0x6FU  // Result list with ExternRef
  };
  EXPECT_FALSE(LdrWASM1.parseModule(prefixedVec(Vec)));

  Vec = {
      0x01U,        // Type section
      0x07U,        // Content size = 7
      0x01U,        // Vector length = 1
      0x60U,        // Function type header
      0x02U,        // Parameter length = 2
      0x6DU, 0x6DU, // Parameter list with invalid value types
      0x01U,        // Result length = 2
      0x7CU, 0x7FU  // Result list
  };
  EXPECT_FALSE(LdrWASM1.parseModule(prefixedVec(Vec)));

  Vec = {
      0x01U,        // Type section
      0x07U,        // Content size = 7
      0x01U,        // Vector length = 1
      0x60U,        // Function type header
      0x02U,        // Parameter length = 2
      0x7CU, 0x7FU, // Parameter list
      0x01U,        // Result length = 2
      0x6DU, 0x6DU  // Result list with invalid value types
  };
  EXPECT_FALSE(LdrWASM1.parseModule(prefixedVec(Vec)));

  Vec = {
      0x01U,                      // Type section
      0x09U,                      // Content size = 9
      0x01U,                      // Vector length = 1
      0x60U,                      // Function type header
      0x04U,                      // Parameter length = 4
      0x7CU, 0x7DU, 0x7EU, 0x7FU, // Parameter list
      0x02U,                      // Result length = 2
      0x7CU, 0x7DU                // Result list
  };
  EXPECT_FALSE(LdrWASM1.parseModule(prefixedVec(Vec)));

  // Load invalid function type with bare type index in parameter list.
  Vec = {
      0x01U, // Type section
      0x05U, // Content size = 5
      0x01U, // Vector length = 1
      0x60U, // Function type header
      0x01U, // Parameter length = 1
      0x00U, // Bare type index (not a legal value type)
      0x00U  // Result length = 0
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  // Load invalid function type with bare type index in result list.
  Vec = {
      0x01U, // Type section
      0x05U, // Content size = 5
      0x01U, // Vector length = 1
      0x60U, // Function type header
      0x00U, // Parameter length = 0
      0x01U, // Result length = 1
      0x00U  // Bare type index (not a legal value type)
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  // Load invalid function type with packed type in parameter list.
  Vec = {
      0x01U, // Type section
      0x05U, // Content size = 5
      0x01U, // Vector length = 1
      0x60U, // Function type header
      0x01U, // Parameter length = 1
      0x78U, // Packed type I8 (not a legal value type)
      0x00U  // Result length = 0
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  // Load invalid parameters with FuncRef without Ref-Types proposal.
  Vec = {
      0x01U, // Type section
      0x05U, // Content size = 5
      0x01U, // Vector length = 1
      0x60U, // Function type header
      0x01U, // Parameter length = 1
      0x70U, // Parameter: FuncRef
      0x00U  // Result length = 0
  };
  EXPECT_FALSE(LdrWASM1.parseModule(prefixedVec(Vec)));
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));
}

TEST(TypeTest, LoadTableType) {
  std::vector<uint8_t> Vec;

  Conf.setWASMStandard(WasmEdge::Standard::WASM_1);
  WasmEdge::Loader::Loader LdrWASM1(Conf);

  // 3. Test load table type, which is reference type and limit.
  //
  //   1.  Load invalid empty table type.
  //   2.  Load invalid reference type.
  //   3.  Load invalid types of limit in table type.
  //   4.  Load limit with only min.
  //   5.  Load invalid limit that fails while loading max.
  //   6.  Load limit with min and max.
  //   7.  Load invalid ExternRef without Ref-Types proposal.
  //   8.  Load invalid reference type without Ref-Types proposal.
  //   9.  Load invalid shared limits (with min and max) in table type with
  //       Threads proposal.
  //   10. Load invalid shared limits (without max) in table type with Threads
  //       proposal.
  //   11. Load valid shared limit in memory type with Threads proposal.
  //   12. Load invalid table type with bare type index.

  Vec = {
      0x04U, // Table section
      0x01U, // Content size = 1
      0x01U  // Vector length = 1
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)))
      << "Expect one but get no element for table section";

  Vec = {
      0x04U, // Table section
      0x04U, // Content size = 4
      0x01U, // Vector length = 1
      0xFFU, // Unknown reference type
      0x00U, // Limit with only has min
      0x00U  // Min = 0
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x04U, // Table section
      0x04U, // Content size = 4
      0x01U, // Vector length = 1
      0x70U, // Reference type
      0x02U, // Unknown limit type
      0x00U  // Min = 0
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x04U,                            // Table section
      0x08U,                            // Content size = 8
      0x01U,                            // Vector length = 1
      0x70U,                            // Reference type
      0x00U,                            // Only has min
      0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x0FU // Min = 4294967295
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)))
      << "Only has min with value 4294967295 should be valid";

  Vec = {
      0x04U,                            // Table section
      0x08U,                            // Content size = 8
      0x01U,                            // Vector length = 1
      0x70U,                            // Reference type
      0x01U,                            // Has min and max
      0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x0FU // Min = 4294967295
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x04U,                             // Table section
      0x0DU,                             // Content size = 13
      0x01U,                             // Vector length = 1
      0x70U,                             // Reference type
      0x01U,                             // Has min and max
      0xF1U, 0xFFU, 0xFFU, 0xFFU, 0x0FU, // Min = 4294967281
      0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x0FU  // Max = 4294967295
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x04U, // Table section
      0x04U, // Content size = 4
      0x01U, // Vector length = 1
      0xFFU, // Unknown reference type
      0x00U, // Limit with only has min
      0x00U  // Min = 0
  };
  EXPECT_FALSE(LdrWASM1.parseModule(prefixedVec(Vec)));

  Vec = {
      0x04U, // Table section
      0x03U, // Content size = 3
      0x01U, // Vector length = 1
      0x6FU, // ExternRef without proposals
      0x00U, // Limit with only has min
      0x00U  // Min = 0
  };
  EXPECT_FALSE(LdrWASM1.parseModule(prefixedVec(Vec)));

  {
    WasmEdge::Configure ConfThreads;
    ConfThreads.addProposal(WasmEdge::Proposal::Threads);
    WasmEdge::Loader::Loader LdrThreads(ConfThreads);

    // Shared limits flag (0x03 - Shared with min and max) on table type should
    // be rejected even with the Threads proposal enabled.
    Vec = {
        0x04U, // Table section
        0x05U, // Content size = 5
        0x01U, // Vector length = 1
        0x70U, // Reference type (FuncRef)
        0x03U, // Shared with max
        0x01U, // Min = 1
        0x01U  // Max = 1
    };
    EXPECT_FALSE(LdrThreads.parseModule(prefixedVec(Vec)));

    // Shared limits flag (0x02 - Shared without max) on table type should
    // also be rejected even with the Threads proposal enabled.
    Vec = {
        0x04U, // Table section
        0x04U, // Content size = 4
        0x01U, // Vector length = 1
        0x70U, // Reference type (FuncRef)
        0x02U, // Shared without max
        0x01U  // Min = 1
    };
    EXPECT_FALSE(LdrThreads.parseModule(prefixedVec(Vec)));

    // Shared limits flag (0x03 - Shared with min and max) on memory type should
    // still load successfully with the Threads proposal enabled.
    Vec = {
        0x05U, // Memory section
        0x04U, // Content size = 4
        0x01U, // Vector length = 1
        0x03U, // Shared with max
        0x01U, // Min = 1
        0x01U  // Max = 1
    };
    EXPECT_TRUE(LdrThreads.parseModule(prefixedVec(Vec)));
  }

  // Load invalid table type with bare type index.
  Vec = {
      0x04U, // Table section
      0x04U, // Content size = 4
      0x01U, // Vector length = 1
      0x00U, // Bare type index (not a legal reference type)
      0x00U, // Limit with only has min
      0x00U  // Min = 0
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));
}

TEST(TypeTest, LoadMemoryType) {
  std::vector<uint8_t> Vec;

  Conf.setWASMStandard(WasmEdge::Standard::WASM_1);
  WasmEdge::Loader::Loader LdrWASM1(Conf);

  // 2. Test load memory type, which is limit.
  //
  //   1.  Load invalid empty limit.
  //   2.  Load invalid types of limit.
  //   3.  Load limit with only min.
  //   4.  Load invalid limit that fails while loading max.
  //   5.  Load limit with min and max.
  //   6.  Load invalid types of limit without Memory64 proposal.

  Vec = {
      0x05U, // Memory section
      0x01U, // Content size = 1
      0x01U  // Vector length = 1
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x05U, // Memory section
      0x03U, // Content size = 3
      0x01U, // Vector length = 1
      0x08U, // Unknown limit type
      0x00U  // Min = 0
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)))
      << "Unknown limit type should fail";

  Vec = {
      0x05U,                            // Memory section
      0x07U,                            // Content size = 7
      0x01U,                            // Vector length = 1
      0x00U,                            // Only has min
      0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x0FU // Min = 4294967295
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)))
      << "Only has min with value 4294967295 should be valid";

  Vec = {
      0x05U,                            // Memory section
      0x07U,                            // Content size = 7
      0x01U,                            // Vector length = 1
      0x01U,                            // Has min and max
      0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x0FU // Min = 4294967295
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x05U,                             // Memory section
      0x0CU,                             // Content size = 12
      0x01U,                             // Vector length = 1
      0x01U,                             // Has min and max
      0xF1U, 0xFFU, 0xFFU, 0xFFU, 0x0FU, // Min = 4294967281
      0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x0FU  // Max = 4294967295
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x05U, // Memory section
      0x03U, // Content size = 3
      0x01U, // Vector length = 1
      0x08U, // Unknown limit type
      0x00U  // Min = 0
  };
  EXPECT_FALSE(LdrWASM1.parseModule(prefixedVec(Vec)));
}

TEST(TypeTest, LoadGlobalType) {
  std::vector<uint8_t> Vec;

  Conf.setWASMStandard(WasmEdge::Standard::WASM_1);
  WasmEdge::Loader::Loader LdrWASM1(Conf);

  // 4. Test load global type.
  //
  //   1.  Load invalid empty global type.
  //   2.  Load invalid global type without mutation.
  //   3.  Load invalid value type of global type.
  //   4.  Load invalid mutation of global type.
  //   5.  Load valid global type.
  //   6.  Load invalid global type with ExternRef without Ref-Types proposal.

  Vec = {
      0x06U, // Global section
      0x01U, // Content size = 1
      0x01U  // Vector length = 1
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x06U, // Global section
      0x02U, // Content size = 2
      0x01U, // Vector length = 1
      0x7CU  // F64 number type
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x06U, // Global section
      0x04U, // Content size = 4
      0x01U, // Vector length = 1
      0x41U, // Unknown value type
      0x00U, // Const mutation
      0x0BU  // Expression
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x06U, // Global section
      0x04U, // Content size = 4
      0x01U, // Vector length = 1
      0x7CU, // F64 number type
      0xFFU, // Invalid mutation type
      0x0BU  // Expression
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x06U, // Global section
      0x04U, // Content size = 4
      0x01U, // Vector length = 1
      0x7CU, // F64 number type
      0x00U, // Const mutation
      0x0BU  // Expression
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x06U, // Global section
      0x04U, // Content size = 4
      0x01U, // Vector length = 1
      0x6FU, // ExternRef
      0x00U, // Const mutation
      0x0BU  // Expression
  };
  EXPECT_FALSE(LdrWASM1.parseModule(prefixedVec(Vec)));
}

TEST(TypeTest, LoadHeapType) {
  std::vector<uint8_t> Vec;

  Conf.setWASMStandard(WasmEdge::Standard::WASM_2);
  WasmEdge::Loader::Loader LdrWASM2(Conf);

  // 5. Test load heap type.
  //
  //   1.  Load invalid empty heap type.
  //   2.  Load invalid heap type with unknown heap type code.
  //   3.  Load invalid heap type with type index with/without typed function
  //       references proposal.
  //   4.  Load invalid abstract heap type encoded in multi-byte SLEB128.
  //   5.  Load invalid abbreviated reference type encoded in multi-byte
  //       SLEB128.
  //   6.  Load heap type with type index encoded in multi-byte SLEB128.

  Vec = {
      0x06U,        // Global section
      0x04U,        // Content size = 4
      0x01U,        // Vector length = 1
      0x7FU, 0x00U, // Global type
      0xD0U         // OpCode Ref__null
                    // Missing heap type
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x06U,        // Global section
      0x06U,        // Content size = 6
      0x01U,        // Vector length = 1
      0x7FU, 0x00U, // Global type
      0xD0U,        // OpCode Ref__null
      0x5CU,        // Invalid heap type code
      0x0BU         // Expression End
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x06U,        // Global section
      0x06U,        // Content size = 6
      0x01U,        // Vector length = 1
      0x7FU, 0x00U, // Global type
      0xD0U,        // OpCode Ref__null
      0x28U,        // Type index 40
      0x0BU         // Expression End
  };
  EXPECT_FALSE(LdrWASM2.parseModule(prefixedVec(Vec)));
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x06U,        // Global section
      0x07U,        // Content size = 7
      0x01U,        // Vector length = 1
      0x7FU, 0x00U, // Global type
      0xD0U,        // OpCode Ref__null
      0xEFU, 0x7FU, // ExternRef heap type code in 2 bytes
      0x0BU         // Expression End
  };
  auto Res = Ldr.parseModule(prefixedVec(Vec));
  ASSERT_FALSE(Res);
  EXPECT_EQ(WasmEdge::ErrCode::Value::IntegerTooLong, Res.error());

  Vec = {
      0x06U,               // Global section
      0x07U,               // Content size = 7
      0x01U,               // Vector length = 1
      0xF0U, 0x7FU, 0x00U, // Global type with FuncRef code in 2 bytes
      0xD0U, 0x70U,        // OpCode Ref__null with FuncRef
      0x0BU                // Expression End
  };
  Res = Ldr.parseModule(prefixedVec(Vec));
  ASSERT_FALSE(Res);
  EXPECT_EQ(WasmEdge::ErrCode::Value::IntegerTooLong, Res.error());

  Vec = {
      0x06U,        // Global section
      0x07U,        // Content size = 7
      0x01U,        // Vector length = 1
      0x7FU, 0x00U, // Global type
      0xD0U,        // OpCode Ref__null
      0xA8U, 0x00U, // Type index 40 in 2 bytes
      0x0BU         // Expression End
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));
}

TEST(TypeTest, LoadTagType) {
  std::vector<uint8_t> Vec;

  // 6. Test load tag type.
  //
  //   1.  Load invalid empty tag type.
  //   2.  Load invalid tag type with non-zero attribute.
  //   3.  Load invalid tag type without type index.
  //   4.  Load valid tag type.

  Vec = {
      0x0DU, // Tag section
      0x01U, // Content size = 1
      0x01U  // Vector length = 1
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x0DU, // Tag section
      0x03U, // Content size = 3
      0x01U, // Vector length = 1
      0x01U, // Invalid attribute
      0x00U  // Type index
  };
  auto Res = Ldr.parseModule(prefixedVec(Vec));
  ASSERT_FALSE(Res);
  EXPECT_EQ(WasmEdge::ErrCode::Value::ZeroByteExpected, Res.error());

  Vec = {
      0x0DU, // Tag section
      0x02U, // Content size = 2
      0x01U, // Vector length = 1
      0x00U  // Attribute
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x0DU, // Tag section
      0x03U, // Content size = 3
      0x01U, // Vector length = 1
      0x00U, // Attribute
      0x00U  // Type index
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));
}
} // namespace
