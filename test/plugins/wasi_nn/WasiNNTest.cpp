// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "wasinn_tempfile.h"
#include "wasinntypes.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WASINN {

TEST(WasiNNTest, DenseTensorSize) {
  // Test the dense tensor data size.
  //
  //   1.  Match a data size with the dimensions.
  //   2.  Check a tensor without dimensions.
  //   3.  Check a tensor with a zero dimension.
  //   4.  Reject dimensions whose element count overflows.
  //   5.  Get the element size of the tensor types.

  // 1. Match a data size with the dimensions.
  const std::vector<uint32_t> Dims{2, 3};
  EXPECT_TRUE(isDenseTensorSize(Dims, 4, 24));
  EXPECT_FALSE(isDenseTensorSize(Dims, 4, 20));
  EXPECT_FALSE(isDenseTensorSize(Dims, 4, 28));
  EXPECT_FALSE(isDenseTensorSize(Dims, 4, 26));

  // 2. Check a tensor without dimensions.
  EXPECT_TRUE(isDenseTensorSize({}, 4, 4));
  EXPECT_FALSE(isDenseTensorSize({}, 4, 0));

  // 3. Check a tensor with a zero dimension.
  const std::vector<uint32_t> Empty{0xFFFFFFFF, 0xFFFFFFFF, 0};
  EXPECT_TRUE(isDenseTensorSize(Empty, 4, 0));
  EXPECT_FALSE(isDenseTensorSize(Empty, 4, 4));

  // 4. Reject dimensions whose element count overflows.
  const std::vector<uint32_t> Huge{0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF};
  EXPECT_FALSE(isDenseTensorSize(Huge, 4, 4));

  // 5. Get the element size of the tensor types.
  EXPECT_EQ(tensorElementSize(TensorType::U8), 1U);
  EXPECT_EQ(tensorElementSize(TensorType::F16), 2U);
  EXPECT_EQ(tensorElementSize(TensorType::F32), 4U);
  EXPECT_EQ(tensorElementSize(TensorType::I64), 8U);
}

// The host file written for a load from guest bytes is unique per load and
// goes away with its owner; this runs in every build.
TEST(WasiNNTest, TempModelFileIsUniqueAndRemoved) {
  constexpr std::size_t Count = 64;
  const std::vector<uint8_t> Data{'m', 'o', 'd', 'e', 'l'};
  std::vector<std::string> Paths(Count);
  {
    std::vector<WasmEdge::Host::WASINN::TempModelFile> Files(Count);
    std::vector<std::thread> Workers;
    Workers.reserve(Count);
    for (std::size_t I = 0; I < Count; ++I) {
      Workers.emplace_back([&Files, &Paths, &Data, I]() {
        EXPECT_TRUE(Files[I].create(Data, ".safetensors"));
        Paths[I] = Files[I].path();
      });
    }
    for (auto &Worker : Workers) {
      Worker.join();
    }
    const std::set<std::string> Distinct(Paths.begin(), Paths.end());
    EXPECT_EQ(Distinct.size(), Count);
    for (const auto &Path : Paths) {
      std::ifstream File(Path, std::ios::binary);
      const std::vector<uint8_t> Content{std::istreambuf_iterator<char>(File),
                                         std::istreambuf_iterator<char>()};
      EXPECT_EQ(Content, Data);
    }
  }
  for (const auto &Path : Paths) {
    EXPECT_FALSE(std::filesystem::exists(Path));
  }
}

} // namespace WASINN
} // namespace Host
} // namespace WasmEdge
