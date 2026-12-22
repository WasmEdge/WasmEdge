// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/defines.h"
#include "common/filesystem.h"
#include "plugin/plugin.h"
#include "runtime/instance/module.h"
#include "tensorflowlite_env.h"

#include <array>
#include <cstdint>
#include <gtest/gtest.h>
#include <string_view>

// TODO: add unit tests for every function.

TEST(WasmEdgeTensorflowLiteTest, Module) {
  using namespace std::literals::string_view_literals;
  ASSERT_TRUE(WasmEdge::Plugin::Plugin::load(WasmEdge::u8path(
      "../../../plugins/wasmedge_tensorflowlite/" WASMEDGE_LIB_PREFIX
      "wasmedgePluginWasmEdgeTensorflowLite" WASMEDGE_LIB_EXTENSION)));
  const auto *Plugin =
      WasmEdge::Plugin::Plugin::find("wasmedge_tensorflowlite"sv);
  ASSERT_NE(Plugin, nullptr);
  const auto *Module = Plugin->findModule("wasmedge_tensorflowlite"sv);
  ASSERT_NE(Module, nullptr);
  auto TFLiteMod = Module->create();
  ASSERT_TRUE(TFLiteMod);
  EXPECT_EQ(TFLiteMod->getFuncExportNum(), 7U);
  EXPECT_NE(TFLiteMod->findFuncExports("create_session"), nullptr);
  EXPECT_NE(TFLiteMod->findFuncExports("delete_session"), nullptr);
  EXPECT_NE(TFLiteMod->findFuncExports("run_session"), nullptr);
  EXPECT_NE(TFLiteMod->findFuncExports("get_output_tensor"), nullptr);
  EXPECT_NE(TFLiteMod->findFuncExports("get_tensor_len"), nullptr);
  EXPECT_NE(TFLiteMod->findFuncExports("get_tensor_data"), nullptr);
  EXPECT_NE(TFLiteMod->findFuncExports("append_input"), nullptr);
}

TEST(WasmEdgeTensorflowLiteTest, SessionTableGrowth) {
  WasmEdge::Host::WasmEdgeTensorflowLite::TFLiteEnv Env;

  // Existing sessions keep their address when the session table grows.
  constexpr uint32_t SessionCount = 40U;
  std::array<decltype(Env.getContext(0U)), SessionCount> Sessions;
  for (uint32_t I = 0; I < SessionCount; ++I) {
    EXPECT_EQ(Env.newContext(), I);
    Sessions[I] = Env.getContext(I);
    ASSERT_NE(Sessions[I], nullptr);
  }
  for (uint32_t I = 0; I < SessionCount; ++I) {
    EXPECT_EQ(Env.getContext(I), Sessions[I]);
  }
  EXPECT_EQ(Env.getContext(SessionCount), nullptr);

  // The deleted session ID is recycled.
  Env.deleteContext(3U);
  EXPECT_EQ(Env.getContext(3U), nullptr);
  EXPECT_EQ(Env.newContext(), 3U);
  EXPECT_NE(Env.getContext(3U), nullptr);
}

GTEST_API_ int main(int argc, char **argv) {
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
