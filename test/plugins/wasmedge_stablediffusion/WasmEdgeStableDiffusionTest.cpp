// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "sd_abi.h"
#include "test_support.h"

#include "common/types.h"
#include "runtime/callingframe.h"
#include "runtime/hostfunc.h"
#include "runtime/instance/function.h"
#include "runtime/instance/module.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace {

using namespace std::literals;
using WasmEdge::Host::StableDiffusion::loadPlugin;

TEST(WasmEdgeStableDiffusionTest, PluginLoadsAndReportsAbiVersion) {
  auto Mod = loadPlugin();
  ASSERT_TRUE(Mod);
  auto *Fn = Mod->findFuncExports("abi_version");
  ASSERT_NE(Fn, nullptr);
  WasmEdge::Runtime::Instance::ModuleInstance Caller("");
  WasmEdge::Runtime::CallingFrame Frame(nullptr, &Caller);
  std::array<WasmEdge::ValVariant, 1> Ret = {UINT32_C(0)};
  ASSERT_TRUE(Fn->getHostFunc().run(Frame, {}, Ret));
  EXPECT_EQ(Ret[0].get<uint32_t>(), 2U);
  EXPECT_EQ(Mod->findFuncExports("create_context"), nullptr);
  EXPECT_EQ(Mod->getFuncExportNum(), 6U);
  // A module without a backend would return RuntimeError.
  WasmEdge::Host::StableDiffusion::Guest G;
  EXPECT_EQ(G.call(*Mod, "session_open",
                   {G.put("{"sv), UINT32_C(1), G.put(std::string(4, '\0'))}),
            static_cast<uint32_t>(
                WasmEdge::Host::StableDiffusion::ErrNo::InvalidEncoding));
}

} // namespace
