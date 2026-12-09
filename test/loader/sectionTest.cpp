// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/loader/sectionTest.cpp - Load AST section unit tests ===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains unit tests for loading AST section nodes.
///
//===----------------------------------------------------------------------===//

#include "loader/aot_section.h"
#include "loader/loader.h"

#include <cstdint>
#include <gtest/gtest.h>
#include <string_view>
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

TEST(SectionTest, LoadBranchHintSection) {
  auto HintSec = [](const std::vector<uint8_t> &Payload) {
    std::string_view Name = "metadata.code.branch_hint";
    std::vector<uint8_t> Sec = {0x00U,
                                static_cast<uint8_t>(1 + Name.size() +
                                                     Payload.size()),
                                static_cast<uint8_t>(Name.size())};
    Sec.insert(Sec.end(), Name.begin(), Name.end());
    Sec.insert(Sec.end(), Payload.begin(), Payload.end());
    return Sec;
  };
  auto Concat = [](std::vector<uint8_t> A, const std::vector<uint8_t> &B) {
    A.insert(A.end(), B.begin(), B.end());
    return A;
  };
  const std::vector<uint8_t> Valid = {
      0x02U,                      // 2 functions
      0x00U, 0x02U,               // Function 0, 2 hints
      0x01U, 0x01U, 0x01U,        // Offset 1, size 1, likely
      0x05U, 0x01U, 0x00U,        // Offset 5, size 1, unlikely
      0x03U, 0x01U,               // Function 3, 1 hint
      0x02U, 0x01U, 0x01U         // Offset 2, size 1, likely
  };
  const std::vector<uint8_t> EmptyCodeSec = {0x0AU, 0x01U, 0x00U};

  // 1. Load the hints of a section before the code section.
  auto Mod = Ldr.parseModule(prefixedVec(Concat(HintSec(Valid), EmptyCodeSec)));
  ASSERT_TRUE(Mod);
  auto Funcs = (*Mod)->getBranchHintSection().getContent();
  ASSERT_EQ(Funcs.size(), 2U);
  EXPECT_EQ(Funcs[0].FuncIdx, 0U);
  ASSERT_EQ(Funcs[0].Hints.size(), 2U);
  EXPECT_EQ(Funcs[0].Hints[0].Offset, 1U);
  EXPECT_TRUE(Funcs[0].Hints[0].Likely);
  EXPECT_EQ(Funcs[0].Hints[1].Offset, 5U);
  EXPECT_FALSE(Funcs[0].Hints[1].Likely);
  EXPECT_EQ(Funcs[1].FuncIdx, 3U);
  ASSERT_EQ(Funcs[1].Hints.size(), 1U);
  EXPECT_EQ(Funcs[1].Hints[0].Offset, 2U);
  EXPECT_TRUE(Funcs[1].Hints[0].Likely);
  EXPECT_EQ((*Mod)->getCustomSections().size(), 1U);

  // 2. Ignore a misplaced or malformed section without failing the module.
  const std::vector<std::vector<uint8_t>> Ignored = {
      // After the code section.
      Concat(EmptyCodeSec, HintSec(Valid)),
      // Hint size is not 1.
      HintSec({0x01U, 0x00U, 0x01U, 0x01U, 0x02U, 0x01U}),
      // Hint value is not 0 or 1.
      HintSec({0x01U, 0x00U, 0x01U, 0x01U, 0x01U, 0x02U}),
      // Offsets are not increasing.
      HintSec({0x01U, 0x00U, 0x02U, 0x05U, 0x01U, 0x01U, 0x05U, 0x01U, 0x00U}),
      // Function indices are not increasing.
      HintSec({0x02U, 0x03U, 0x00U, 0x03U, 0x00U}),
      // Truncated hint.
      HintSec({0x01U, 0x00U, 0x01U, 0x01U, 0x01U}),
      // Trailing bytes.
      HintSec({0x00U, 0x00U}),
  };
  for (const auto &Vec : Ignored) {
    Mod = Ldr.parseModule(prefixedVec(Vec));
    ASSERT_TRUE(Mod);
    EXPECT_TRUE((*Mod)->getBranchHintSection().getContent().empty());
    EXPECT_EQ((*Mod)->getCustomSections().size(), 1U);
  }

  // 3. Keep the first section and ignore a duplicated one.
  Mod = Ldr.parseModule(
      prefixedVec(Concat(HintSec(Valid), HintSec({0x01U, 0x07U, 0x00U}))));
  ASSERT_TRUE(Mod);
  EXPECT_EQ((*Mod)->getBranchHintSection().getContent().size(), 2U);
  EXPECT_EQ((*Mod)->getCustomSections().size(), 2U);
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

TEST(SectionTest, LoadAOTSectionSymbolAddress) {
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

TEST(SectionTest, LoadAOTSectionFailureAfterEHFrame) {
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

#if WASMEDGE_OS_MACOS
TEST(SectionTest, LoadAOTSectionEHFrameRecordLength) {
  // On macOS the unwind section is walked record by record with the lengths
  // read from it, so a record which does not fit in the section ends the walk.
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
    EXPECT_TRUE(Exec.load(Sec));
  }

  // A CIE followed by a record longer than the rest of the section.
  {
    WasmEdge::AST::AOTSection Sec = CraftAOTSection(
        {0x0CU, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x00U,
         0x01U, 0x00U, 0x01U, 0x78U, 0x10U, 0x00U, 0x00U, 0x00U,
         0xFCU, 0xFFU, 0xFFU, 0xFFU, 0x00U, 0x00U, 0x00U, 0x00U});
    WasmEdge::Loader::AOTSection Exec;
    EXPECT_TRUE(Exec.load(Sec));
  }
}
#endif
} // namespace
