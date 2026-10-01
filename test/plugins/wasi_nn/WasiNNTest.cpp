// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "wasinn_tempfile.h"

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

// A load from the bytes of the guest writes the model to a file of the host
// for the backends which load by path. Concurrent loads must not share that
// file, and it goes away with its owner. This runs in every build.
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
