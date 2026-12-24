// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/loader/SectionTest.cpp - Load AST section unit tests ===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains unit tests for loading AST section nodes.
///
//===----------------------------------------------------------------------===//

#include "aot/version.h"
#include "loader/aot_section.h"
#include "loader/loader.h"

#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>
#include <iterator>
#include <limits>
#include <utility>
#include <vector>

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

TEST(SectionTest, LoadCustomSection) {
  std::vector<uint8_t> Vec;

  // 1. Test load custom section.
  //
  //   1.  Load invalid empty section.
  //   2.  Load invalid custom section without contents.
  //   3.  Load custom section with 0-length name.
  //   4.  Load custom section with contents.

  Vec = {0x00U};
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x00U, // Custom section
      0x00U  // Content size = 0
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x00U, // Custom section
      0x01U, // Content size = 1
      0x00U  // Name length = 0
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x00U,                                   // Custom section
      0x07U,                                   // Content size = 7
      0x00U,                                   // Name length = 0
      0xFFU, 0xEEU, 0xDDU, 0xCCU, 0xBBU, 0xAAU // Content
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));
}

TEST(SectionTest, LoadTypeSection) {
  std::vector<uint8_t> Vec;

  // 2. Test load type section.
  //
  //   1.  Load invalid empty section.
  //   2.  Load type section without contents.
  //   3.  Load type section with zero vector length.
  //   4.  Load type section with contents.

  Vec = {0x01U};
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x01U, // Type section
      0x00U  // Content size = 0
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x01U, // Type section
      0x01U, // Content size = 1
      0x00U  // Vector length = 0
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x01U,                                    // Type section
      0x13U,                                    // Content size = 19
      0x03U,                                    // Vector length = 3
      0x60U, 0x02U, 0x7CU, 0x7DU, 0x01U, 0x7CU, // vec[0]
      0x60U, 0x02U, 0x7DU, 0x7EU, 0x01U, 0x7DU, // vec[1]
      0x60U, 0x02U, 0x7EU, 0x7FU, 0x01U, 0x7EU  // vec[2]
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));
}

TEST(SectionTest, LoadImportSection) {
  std::vector<uint8_t> Vec;

  // 3. Test load import section.
  //
  //   1.  Load invalid empty section.
  //   2.  Load import section without contents.
  //   3.  Load import section with zero vector length.
  //   4.  Load import section with contents.

  Vec = {0x02U};
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x02U, // Import section
      0x00U  // Content size = 0
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x02U, // Import section
      0x01U, // Content size = 1
      0x00U  // Vector length = 0
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x02U, // Import section
      0x2EU, // Content size = 46
      0x03U, // Vector length = 3
      // vec[0]
      0x04U, 0x74U, 0x65U, 0x73U, 0x74U,               // ModName: "test"
      0x06U, 0x4CU, 0x6FU, 0x61U, 0x64U, 0x65U, 0x72U, // ExtName: "Loader"
      0x00U, 0x00U,                                    // function type
      // vec[1]
      0x04U, 0x74U, 0x65U, 0x73U, 0x74U,               // ModName: "test"
      0x06U, 0x4CU, 0x6FU, 0x61U, 0x64U, 0x65U, 0x72U, // ExtName: "Loader"
      0x02U, 0x01U, 0x00U, 0x0FU,                      // Memory type
      // vec[2]
      0x04U, 0x74U, 0x65U, 0x73U, 0x74U,               // ModName: "test"
      0x06U, 0x4CU, 0x6FU, 0x61U, 0x64U, 0x65U, 0x72U, // ExtName: "Loader"
      0x03U, 0x7CU, 0x00U                              // Global type
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));
}

TEST(SectionTest, LoadFunctionSection) {
  std::vector<uint8_t> Vec;

  // 4. Test load function section.
  //
  //   1.  Load invalid empty section.
  //   2.  Load function section without contents.
  //   3.  Load function section with zero vector length.
  //   4.  Load function section with contents.
  //   5.  Load function section with contents that do not match section size.

  Vec = {0x03U};
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x03U, // Function section
      0x00U  // Content size = 0
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x03U, // Function section
      0x01U, // Content size = 1
      0x00U  // Vector length = 0
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x03U,                             // Function section
      0x09U,                             // Content size = 9
      0x03U,                             // Vector length = 3
      0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x0FU, // vec[0]
      0x00U,                             // vec[1]
      0xB9U, 0x60U,                      // vec[2]
      0x0AU,                             // Code section
      0x1FU,                             // Content size = 31
      0x03U,                             // Vector length = 3
      0x09U,                             // Code segment size = 9
      0x02U, 0x01U, 0x7CU, 0x02U, 0x7DU, // Local vec(2)
      0x45U, 0x46U, 0x47U, 0x0BU,        // Expression
      0x09U,                             // Code segment size = 9
      0x02U, 0x03U, 0x7CU, 0x04U, 0x7DU, // Local vec(2)
      0x45U, 0x46U, 0x47U, 0x0BU,        // Expression
      0x09U,                             // Code segment size = 9
      0x02U, 0x05U, 0x7CU, 0x06U, 0x7DU, // Local vec(2)
      0x45U, 0x46U, 0x47U, 0x0BU         // Expression
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x03U,                             // Function section
      0x09U,                             // Content size = 9
      0x02U,                             // Vector length = 2
      0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x0FU, // vec[0]
      0x00U,                             // vec[1]
      0xB9U, 0x60U                       // redundant vec[2]
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));
}

TEST(SectionTest, LoadTableSection) {
  std::vector<uint8_t> Vec;

  // 5. Test load table section.
  //
  //   1.  Load invalid empty section.
  //   2.  Load table section without contents.
  //   3.  Load table section with zero vector length.
  //   4.  Load table section with contents.

  Vec = {0x04U};
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x04U, // Table section
      0x00U  // Content size = 0
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x04U, // Table section
      0x01U, // Content size = 1
      0x00U  // Vector length = 0
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x04U,                      // Table section
      0x0DU,                      // Content size = 13
      0x03U,                      // Vector length = 3
      0x70U, 0x01U, 0x00U, 0x0FU, // vec[0]
      0x70U, 0x01U, 0x00U, 0x0EU, // vec[1]
      0x70U, 0x01U, 0x00U, 0x0DU  // vec[2]
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));
}

TEST(SectionTest, LoadMemorySection) {
  std::vector<uint8_t> Vec;

  // 6. Test load memory section.
  //
  //   1.  Load invalid empty section.
  //   2.  Load memory section without contents.
  //   3.  Load memory section with zero vector length.
  //   4.  Load memory section with contents.

  Vec = {0x05U};
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x05U, // Memory section
      0x00U  // Content size = 0
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x05U, // Memory section
      0x01U, // Content size = 1
      0x00U  // Vector length = 0
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x05U,               // Memory section
      0x0AU,               // Content size = 10
      0x03U,               // Vector length = 3
      0x01U, 0x00U, 0x0FU, // vec[0]
      0x01U, 0x00U, 0x0EU, // vec[1]
      0x01U, 0x00U, 0x0DU  // vec[2]
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));
}

TEST(SectionTest, LoadGlobalSection) {
  std::vector<uint8_t> Vec;

  // 7. Test load global section.
  //
  //   1.  Load invalid empty section.
  //   2.  Load global section without contents.
  //   3.  Load global section with zero vector length.
  //   4.  Load global section with contents.

  Vec = {0x06U};
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x06U, // Global section
      0x00U  // Content size = 0
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x06U, // Global section
      0x01U, // Content size = 1
      0x00U  // Vector length = 0
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x06U,                            // Global section
      0x0DU,                            // Content size = 13
      0x03U,                            // Vector length = 3
      0x7CU, 0x00U, 0x0BU,              // vec[0]
      0x7DU, 0x00U, 0x45U, 0x0BU,       // vec[1]
      0x7EU, 0x01U, 0x46U, 0x47U, 0x0BU // vec[2]
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));
}

TEST(SectionTest, LoadExportSection) {
  std::vector<uint8_t> Vec;

  // 8. Test load export section.
  //
  //   1.  Load invalid empty section.
  //   2.  Load export section without contents.
  //   3.  Load export section with zero vector length.
  //   4.  Load export section with contents.

  Vec = {0x07U};
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x07U, // Export section
      0x00U  // Content size = 0
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x07U, // Export section
      0x01U, // Content size = 1
      0x00U  // Vector length = 0
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x07U, // Export section
      0x28U, // Content size = 40
      0x03U, // Vector length = 3
      // vec[0]
      0x06U, 0x4CU, 0x6FU, 0x61U, 0x64U, 0x65U, 0x72U, // ExtName: Loader
      0x00U, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x0FU,        // function type and idx
      // vec[1]
      0x06U, 0x4CU, 0x6FU, 0x61U, 0x64U, 0x65U, 0x72U, // ExtName: Loader
      0x01U, 0xFDU, 0xFFU, 0xFFU, 0xFFU, 0x0FU,        // Table type and idx
      // vec[2]
      0x06U, 0x4CU, 0x6FU, 0x61U, 0x64U, 0x65U, 0x72U, // ExtName: Loader
      0x02U, 0xFBU, 0xFFU, 0xFFU, 0xFFU, 0x0FU         // Memory type and idx
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));
}

TEST(SectionTest, LoadStartSection) {
  std::vector<uint8_t> Vec;

  // 9. Test load start section.
  //
  //   1.  Load invalid empty section.
  //   2.  Load start section without contents.
  //   3.  Load start section with contents.
  //   4.  Load start section with contents that do not match section size.

  Vec = {0x08U};
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x08U, // Start section
      0x00U  // Content size = 0
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x08U,                            // Start section
      0x05U,                            // Content size = 5
      0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x0FU // Content
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x08U,              // Start section
      0x05U,              // Content size = 5
      0xFFU, 0xFFU, 0x0FU // Content
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));
}

TEST(SectionTest, LoadElementSection) {
  std::vector<uint8_t> Vec;

  // 10. Test load element section.
  //
  //   1.  Load invalid empty section.
  //   2.  Load element section without contents.
  //   3.  Load element section with zero vector length.
  //   4.  Load element section with contents.

  Vec = {0x09U};
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x09U, // Element section
      0x00U  // Content size = 0
  };

  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x09U, // Element section
      0x01U, // Content size = 1
      0x00U  // Vector length = 0
  };

  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x09U, // Element section
      0x1CU, // Content size = 28
      0x03U, // Vector length = 3
      // vec[0]
      0x00U,                      // Prefix 0x00
      0x45U, 0x46U, 0x47U, 0x0BU, // Expression
      0x03U, 0x00U, 0x0AU, 0x0FU, // Vec(3)
      // vec[1]
      0x00U,                      // Prefix 0x00
      0x45U, 0x46U, 0x47U, 0x0BU, // Expression
      0x03U, 0x0AU, 0x0BU, 0x0CU, // Vec(3)
      // vec[2]
      0x00U,                      // Prefix 0x00
      0x45U, 0x46U, 0x47U, 0x0BU, // Expression
      0x03U, 0x03U, 0x06U, 0x09U  // Vec(3)
  };

  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));
}

TEST(SectionTest, LoadCodeSection) {
  std::vector<uint8_t> Vec;

  // 11. Test load code section.
  //
  //   1.  Load invalid empty section.
  //   2.  Load code section without contents.
  //   3.  Load code section with zero vector length.
  //   4.  Load code section with contents.
  //   5.  Record the offsets of the section, the segment, and the body.
  //   6.  Record the body offset after a padded segment size.

  Vec = {0x0AU};
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x0AU, // Code section
      0x00U  // Content size = 0
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x0AU, // Code section
      0x01U, // Content size = 1
      0x00U  // Vector length = 0
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x03U,                             // Function section
      0x09U,                             // Content size = 9
      0x03U,                             // Vector length = 3
      0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x0FU, // vec[0]
      0x00U,                             // vec[1]
      0xB9U, 0x60U,                      // vec[2]
      0x0AU,                             // Code section
      0x1FU,                             // Content size = 31
      0x03U,                             // Vector length = 3
      // vec[0]
      0x09U,                             // Code segment size = 9
      0x02U, 0x01U, 0x7CU, 0x02U, 0x7DU, // Local vec(2)
      0x45U, 0x46U, 0x47U, 0x0BU,        // Expression
      // vec[1]
      0x09U,                             // Code segment size = 9
      0x02U, 0x03U, 0x7CU, 0x04U, 0x7DU, // Local vec(2)
      0x45U, 0x46U, 0x47U, 0x0BU,        // Expression
      // vec[2]
      0x09U,                             // Code segment size = 9
      0x02U, 0x05U, 0x7CU, 0x06U, 0x7DU, // Local vec(2)
      0x45U, 0x46U, 0x47U, 0x0BU         // Expression
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x01U, 0x04U, 0x01U, 0x60U, 0x00U, 0x00U, // Type section: () -> ()
      0x03U, 0x02U, 0x01U, 0x00U,               // Function section
      0x0AU, 0x04U, 0x01U,                      // Code section, 1 segment
      0x02U, 0x00U, 0x0BU                       // Size 2, 0 locals, end
  };
  auto Mod = Ldr.parseModule(prefixedVec(Vec));
  ASSERT_TRUE(Mod);
  const auto &CodeSec = (*Mod)->getCodeSection();
  EXPECT_EQ(CodeSec.getContentOffset(), 20U);
  ASSERT_EQ(CodeSec.getContent().size(), 1U);
  EXPECT_EQ(CodeSec.getContent()[0].getSegOffset(), 21U);
  EXPECT_EQ(CodeSec.getContent()[0].getBodyOffset(), 22U);
  EXPECT_EQ(CodeSec.getContent()[0].getExpr().getInstrs().back().getOffset(),
            23U);

  Vec = {
      0x01U, 0x04U, 0x01U, 0x60U, 0x00U, 0x00U, // Type section: () -> ()
      0x03U, 0x02U, 0x01U, 0x00U,               // Function section
      0x0AU, 0x05U, 0x01U,                      // Code section, 1 segment
      0x82U, 0x00U, 0x00U, 0x0BU                // Padded size 2, 0 locals, end
  };
  auto PaddedMod = Ldr.parseModule(prefixedVec(Vec));
  ASSERT_TRUE(PaddedMod);
  const auto &PaddedSeg = (*PaddedMod)->getCodeSection().getContent()[0];
  EXPECT_EQ(PaddedSeg.getSegOffset(), 21U);
  EXPECT_EQ(PaddedSeg.getBodyOffset(), 23U);
}

TEST(SectionTest, LoadDataSection) {
  std::vector<uint8_t> Vec;

  // 12. Test load data section.
  //
  //   1.  Load invalid empty section.
  //   2.  Load data section without contents.
  //   3.  Load data section with zero vector length.
  //   4.  Load data section with contents.

  Vec = {0x0BU};
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x0BU, // Data section
      0x00U  // Content size = 0
  };

  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x0BU, // Data section
      0x01U, // Content size = 1
      0x00U  // Vector length = 0
  };

  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x0BU, // Data section
      0x20U, // Content size = 32
      0x03U, // Vector length = 3
      // vec[0]
      0x00U,                             // Prefix 0x00
      0x45U, 0x46U, 0x47U, 0x0BU,        // Expression
      0x04U, 0x74U, 0x65U, 0x73U, 0x74U, // Vector length = 4, "test"
      // vec[1]
      0x01U,                             // Prefix 0x01
      0x04U, 0x74U, 0x65U, 0x73U, 0x74U, // Vector length = 4, "test"
      // vec[2]
      0x02U,                             // Prefix 0x02
      0xF0U, 0xFFU, 0xFFU, 0xFFU, 0x0FU, // Memory index
      0x45U, 0x46U, 0x47U, 0x0BU,        // Expression
      0x04U, 0x74U, 0x65U, 0x73U, 0x74U  // Vector length = 4, "test"
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));
}

TEST(SectionTest, LoadDataCountSection) {
  std::vector<uint8_t> Vec;

  Conf.setWASMStandard(WasmEdge::Standard::WASM_1);
  WasmEdge::Loader::Loader LdrWASM1(Conf);

  // 13. Test load datacount section.
  //
  //   1.  Load invalid empty section.
  //   2.  Load datacount section without contents.
  //   3.  Load datacount section with contents.
  //   4.  Load datacount section with contents that do not match section size.
  //   5.  Load datacount section without Ref-Types proposal.

  Vec = {0x0CU};
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x0CU, // Datacount section
      0x00U  // Content size = 0
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x0CU,                            // Datacount section
      0x01U,                            // Content size = 1
      0x01U,                            // Content
      0x0BU,                            // Data section
      0x0BU,                            // Content size = 11
      0x01U,                            // Vector length = 1
      0x00U,                            // Prefix 0x00
      0x45U, 0x46U, 0x47U, 0x0BU,       // Expression
      0x04U, 0x74U, 0x65U, 0x73U, 0x74U // Vector length = 4, "test"
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x0CU,              // Datacount section
      0x05U,              // Content size = 5
      0xFFU, 0xFFU, 0x0FU // Content
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x0CU, // Datacount section
      0x00U, // Content size = 0
  };
  EXPECT_FALSE(LdrWASM1.parseModule(prefixedVec(Vec)));
}

TEST(SectionTest, LoadTagSection) {
  std::vector<uint8_t> Vec;

  Conf.setWASMStandard(WasmEdge::Standard::WASM_1);
  WasmEdge::Loader::Loader LdrWASM1(Conf);

  // 14. Test load tag section.
  //
  //   1.  Load invalid empty section.
  //   2.  Load tag section without contents.
  //   3.  Load tag section with zero vector length.
  //   4.  Load tag section with contents.
  //   5.  Load tag section without Exception-Handling proposal.

  Vec = {0x0DU};
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x0DU, // Tag section
      0x00U  // Content size = 0
  };
  EXPECT_FALSE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x0DU, // Tag section
      0x01U, // Content size = 1
      0x00U  // Vector length = 0
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x0DU,        // Tag section
      0x05U,        // Content size = 5
      0x02U,        // Vector length = 2
      0x00U, 0x00U, // vec[0]
      0x00U, 0x01U  // vec[1]
  };
  EXPECT_TRUE(Ldr.parseModule(prefixedVec(Vec)));

  Vec = {
      0x0DU, // Tag section
      0x01U, // Content size = 1
      0x00U  // Vector length = 0
  };
  EXPECT_FALSE(LdrWASM1.parseModule(prefixedVec(Vec)));
}

TEST(SectionTest, LoadAOTSection) {
  // Test loading the AOT section.
  //
  //   1.  Symbol address.
  //   2.  Failure after EH frame.
  //   3.  Rejected section content.
  //   4.  Section beyond the host address space.
  //   5.  Section that cannot be loaded.

  {
    // The AOT symbol addresses are offsets into the code chunk about to be
    // mapped, and are turned into pointers without any bound check. Loading an
    // out-of-range one gives an arbitrary write at load time, so they must be
    // rejected.
    auto CraftAOTSection = []() {
      WasmEdge::AST::AOTSection Sec;
      Sec.setIntrinsicsAddress(0);
      Sec.getSections().emplace_back(UINT8_C(2), UINT64_C(0), UINT64_C(16),
                                     std::vector<WasmEdge::Byte>(16, 0x00U));
      return Sec;
    };

    // In-range addresses are accepted.
    {
      WasmEdge::AST::AOTSection Sec = CraftAOTSection();
      Sec.getTypesAddress() = {0};
      Sec.getCodesAddress() = {0};
      WasmEdge::Loader::AOTSection Exec;
      EXPECT_TRUE(Exec.load(Sec));
    }

    // Out-of-range intrinsics address.
    {
      WasmEdge::AST::AOTSection Sec = CraftAOTSection();
      Sec.setIntrinsicsAddress(UINT64_C(0xFFFFFFFF00000000));
      WasmEdge::Loader::AOTSection Exec;
      EXPECT_FALSE(Exec.load(Sec));
    }

    // Intrinsics address whose end wraps around back into range.
    {
      WasmEdge::AST::AOTSection Sec = CraftAOTSection();
      Sec.setIntrinsicsAddress(UINT64_MAX - 3);
      WasmEdge::Loader::AOTSection Exec;
      EXPECT_FALSE(Exec.load(Sec));
    }

    // Out-of-range type address.
    {
      WasmEdge::AST::AOTSection Sec = CraftAOTSection();
      Sec.getTypesAddress() = {0, static_cast<uintptr_t>(UINT64_MAX)};
      WasmEdge::Loader::AOTSection Exec;
      EXPECT_FALSE(Exec.load(Sec));
    }

    // Out-of-range code address.
    {
      WasmEdge::AST::AOTSection Sec = CraftAOTSection();
      Sec.getCodesAddress() = {0, static_cast<uintptr_t>(UINT64_MAX)};
      WasmEdge::Loader::AOTSection Exec;
      EXPECT_FALSE(Exec.load(Sec));
    }
  }

  {
    // A load that fails after it has seen the unwind section must not leave the
    // section marked as registered, and the object must stay reusable.
    WasmEdge::AST::AOTSection Bad;
    Bad.setIntrinsicsAddress(0);
    Bad.getSections().emplace_back(UINT8_C(4), UINT64_C(0), UINT64_C(16),
                                   std::vector<WasmEdge::Byte>(16, 0xFFU));
    Bad.getSections().emplace_back(UINT8_C(9), UINT64_C(16), UINT64_C(16),
                                   std::vector<WasmEdge::Byte>(16, 0x00U));
    WasmEdge::AST::AOTSection Good;
    Good.setIntrinsicsAddress(0);
#if WASMEDGE_OS_WINDOWS
    Good.getSections().emplace_back(UINT8_C(2), UINT64_C(0), UINT64_C(20),
                                    std::vector<WasmEdge::Byte>(20, 0x00U));
#else
    // An unwind section with one CIE, no FDE, and the terminator.
    Good.getSections().emplace_back(
        UINT8_C(4), UINT64_C(0), UINT64_C(20),
        std::vector<WasmEdge::Byte>{0x0CU, 0x00U, 0x00U, 0x00U, 0x00U,
                                    0x00U, 0x00U, 0x00U, 0x01U, 0x00U,
                                    0x01U, 0x78U, 0x10U, 0x00U, 0x00U,
                                    0x00U, 0x00U, 0x00U, 0x00U, 0x00U});
#endif

    {
      WasmEdge::Loader::AOTSection Exec;
      EXPECT_FALSE(Exec.load(Bad));
    }
    {
      WasmEdge::Loader::AOTSection Exec;
      EXPECT_FALSE(Exec.load(Bad));
      EXPECT_TRUE(Exec.load(Good));
      EXPECT_TRUE(Exec.load(Good));
    }
  }

  {
    // In AOT mode, a custom section named "wasmedge" that the AOT section
    // parser rejects is skipped, and the module still loads.
    WasmEdge::Configure AOTConf;
    AOTConf.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::AOT);
    WasmEdge::Loader::Loader LdrAOT(AOTConf);
    const auto LoadWithSection =
        [&LdrAOT](const std::vector<uint8_t> &Content) {
          // The custom section ID and size, then the name "wasmedge".
          std::vector<uint8_t> Vec = {0x00U, 0x00U, 0x08U, 0x77U, 0x61U, 0x73U,
                                      0x6DU, 0x65U, 0x64U, 0x67U, 0x65U};
          Vec[1] = static_cast<uint8_t>(Content.size() + 9U);
          Vec.insert(Vec.end(), Content.begin(), Content.end());
          return LdrAOT.parseModule(prefixedVec(Vec)).has_value();
        };
    const auto Version = static_cast<uint8_t>(WasmEdge::AOT::kBinaryVersion);

    // Unmatched version.
    EXPECT_TRUE(LoadWithSection({static_cast<uint8_t>(Version + 1U)}));

    // The host matches at most one pair of OS and architecture codes. After a
    // matching pair, the section ends or has a size that is larger than the
    // rest.
    for (uint8_t OS = 1; OS <= 3; OS++) {
      for (uint8_t Arch = 1; Arch <= 5; Arch++) {
        // No marker after the architecture.
        EXPECT_TRUE(LoadWithSection({Version, OS, Arch}));
        // Types size.
        EXPECT_TRUE(
            LoadWithSection({Version, OS, Arch, 0x01U, 0x00U, 0x00U, 0x7FU}));
        // Codes size.
        EXPECT_TRUE(LoadWithSection(
            {Version, OS, Arch, 0x01U, 0x00U, 0x00U, 0x00U, 0x7FU}));
        // Section count.
        EXPECT_TRUE(LoadWithSection(
            {Version, OS, Arch, 0x01U, 0x00U, 0x00U, 0x00U, 0x00U, 0x7FU}));
        // Section data size larger than the content.
        EXPECT_TRUE(
            LoadWithSection({Version, OS, Arch, 0x01U, 0x00U, 0x00U, 0x00U,
                             0x00U, 0x01U, 0x01U, 0x00U, 0x00U, 0x7FU}));
        // Section data size larger than the section size.
        EXPECT_TRUE(
            LoadWithSection({Version, OS, Arch, 0x01U, 0x00U, 0x00U, 0x00U,
                             0x00U, 0x01U, 0x01U, 0x00U, 0x00U, 0x01U, 0x00U}));
      }
    }
  }

  {
    // A section whose page-rounded end does not fit in size_t is rejected.
    WasmEdge::AST::AOTSection Sec;
    Sec.setIntrinsicsAddress(0);
    Sec.getSections().emplace_back(
        UINT8_C(2),
        static_cast<uint64_t>(std::numeric_limits<size_t>::max()) - 0x0FFFU,
        UINT64_C(0x2000), std::vector<WasmEdge::Byte>(0x2000, 0x00U));
    WasmEdge::Loader::AOTSection Exec;
    EXPECT_FALSE(Exec.load(Sec));
  }

  {
    // In AOT mode, a section that the parser accepts but that cannot be loaded
    // is skipped, and the module loads with its function bodies.
    WasmEdge::Configure AOTConf;
    AOTConf.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::AOT);
    WasmEdge::Loader::Loader LdrAOT(AOTConf);
    const auto Version = static_cast<uint8_t>(WasmEdge::AOT::kBinaryVersion);
    std::vector<uint8_t> Vec;

    // The host matches at most one pair of OS and architecture codes.
    for (uint8_t OS = 1; OS <= 3; OS++) {
      for (uint8_t Arch = 1; Arch <= 5; Arch++) {
        // Module without a code section.
        Vec = {
            0x00U, 0x12U, // Custom section
            // Name: "wasmedge"
            0x08U, 0x77U, 0x61U, 0x73U, 0x6DU, 0x65U, 0x64U, 0x67U, 0x65U,
            Version, OS, Arch, 0x01U, // Version, OS, architecture, GC marker
            0x00U, 0x00U, 0x00U, 0x00U, 0x00U // Addresses, sizes, section count
        };
        EXPECT_TRUE(LdrAOT.parseModule(prefixedVec(Vec)));

        // Module with one function.
        Vec = {
            0x01U, 0x04U, 0x01U, 0x60U, 0x00U, 0x00U, // Type section
            0x03U, 0x02U, 0x01U, 0x00U,               // Function section
            0x0AU, 0x04U, 0x01U, 0x02U, 0x00U, 0x0BU, // Code section
            0x00U, 0x12U,                             // Custom section
            // Name: "wasmedge"
            0x08U, 0x77U, 0x61U, 0x73U, 0x6DU, 0x65U, 0x64U, 0x67U, 0x65U,
            Version, OS, Arch, 0x01U, // Version, OS, architecture, GC marker
            0x00U, 0x00U, 0x00U, 0x00U, 0x00U // Addresses, sizes, section count
        };
        auto Res = LdrAOT.parseModule(prefixedVec(Vec));
        ASSERT_TRUE(Res);
        const auto &Codes = (*Res)->getCodeSection().getContent();
        ASSERT_EQ(Codes.size(), 1U);
        const auto &Instrs = Codes[0].getExpr().getInstrs();
        EXPECT_EQ(std::distance(Instrs.begin(), Instrs.end()), 1);
      }
    }
  }
}

#if WASMEDGE_OS_MACOS
TEST(SectionTest, LoadAOTSectionEHFrameRecordLength) {
  // On macOS the loader rejects an unwind section with a record which does
  // not fit in the section.
  auto CraftAOTSection = [](std::vector<WasmEdge::Byte> EHFrame) {
    WasmEdge::AST::AOTSection Sec;
    Sec.setIntrinsicsAddress(0);
    const uint64_t Size = EHFrame.size();
    Sec.getSections().emplace_back(UINT8_C(4), UINT64_C(0), Size,
                                   std::move(EHFrame));
    return Sec;
  };

  // A record length which wraps the 32-bit advance to zero.
  {
    WasmEdge::AST::AOTSection Sec = CraftAOTSection(
        {0xFCU, 0xFFU, 0xFFU, 0xFFU, 0x00U, 0x00U, 0x00U, 0x00U});
    WasmEdge::Loader::AOTSection Exec;
    EXPECT_FALSE(Exec.load(Sec));
  }

  // A CIE followed by a record longer than the rest of the section.
  {
    WasmEdge::AST::AOTSection Sec = CraftAOTSection(
        {0x0CU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U,
         0x01U, 0x00U, 0x01U, 0x78U, 0x10U, 0x00U, 0x00U, 0x00U,
         0xFCU, 0xFFU, 0xFFU, 0xFFU, 0x00U, 0x00U, 0x00U, 0x00U});
    WasmEdge::Loader::AOTSection Exec;
    EXPECT_FALSE(Exec.load(Sec));
  }
}
#endif

TEST(SectionTest, FindsBoundedEHFrameRecords) {
  using WasmEdge::Loader::findEHFrameFDEs;
  using Bytes = std::vector<uint8_t>;
  auto Words = [](std::initializer_list<uint32_t> Values) {
    Bytes Result(Values.size() * sizeof(uint32_t));
    std::memcpy(Result.data(), Values.begin(), Result.size());
    return Result;
  };
  const Bytes CIE = Words({8, 0, 1});
  const Bytes FDE = Words({8, 0x10, 0});
  const Bytes SecondFDE = Words({8, 0x1C, 0});
  const Bytes Terminator = Words({0});
  auto Join = [](std::initializer_list<Bytes> Parts) {
    Bytes Result;
    for (const auto &Part : Parts) {
      Result.insert(Result.end(), Part.begin(), Part.end());
    }
    return Result;
  };

  const Bytes Valid = Join({CIE, FDE, SecondFDE, Terminator, {0x00U, 0x00U}});
  const auto Records = findEHFrameFDEs(Valid);
  ASSERT_TRUE(Records);
  EXPECT_EQ(*Records, (std::vector<size_t>{12, 24}));
  EXPECT_EQ(findEHFrameFDEs(Join({CIE, FDE})), (std::vector<size_t>{12}));
  EXPECT_EQ(findEHFrameFDEs(Bytes{}), std::vector<size_t>{});
  EXPECT_EQ(findEHFrameFDEs(Bytes{0x00U, 0x00U}), std::vector<size_t>{});

  Bytes Truncated = Join({CIE, FDE});
  Truncated.pop_back();
  EXPECT_FALSE(findEHFrameFDEs(Truncated));
  EXPECT_FALSE(findEHFrameFDEs(Join({CIE, Words({2})})));
  EXPECT_FALSE(findEHFrameFDEs(Join({CIE, {0x08U, 0x00U, 0x08U}})));
  EXPECT_FALSE(findEHFrameFDEs(Join({CIE, FDE, FDE})));
  EXPECT_FALSE(findEHFrameFDEs(Join({CIE, Words({8, 0x20, 0})})));
  EXPECT_FALSE(
      findEHFrameFDEs(Join({{0xFFU, 0xFFU, 0xFFU, 0xFFU}, Bytes(12, 0x00U)})));
  EXPECT_FALSE(findEHFrameFDEs(Join({CIE, Terminator, {0x00U, 0x01U}})));
}

TEST(SectionTest, MergesOverlappingAndAdjacentPageRanges) {
  using Ranges = std::vector<std::pair<uint64_t, uint64_t>>;
  using WasmEdge::Loader::mergePageRanges;
  EXPECT_EQ(mergePageRanges({}), Ranges{});
  EXPECT_EQ(mergePageRanges({{0x3000, 0x1000},
                             {0x0000, 0x1000},
                             {0x0000, 0x2000},
                             {0x2000, 0x1000},
                             {0x6000, 0x1000},
                             {0x5000, 0x3000}}),
            (Ranges{{0x0000, 0x4000}, {0x5000, 0x3000}}));
  EXPECT_EQ(mergePageRanges({{0x1000, 0x1000}, {0x3000, 0x1000}}),
            (Ranges{{0x1000, 0x1000}, {0x3000, 0x1000}}));
}
} // namespace
