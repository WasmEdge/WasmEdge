// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/defines.h"
#include "common/filesystem.h"
#include "common/types.h"
#include "plugin/plugin.h"
#include "runtime/callingframe.h"
#include "runtime/instance/module.h"
#include "tensorflowlite_env.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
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

TEST(WasmEdgeTensorflowLiteTest, GetTensorData) {
  // Test get_tensor_data.
  //
  //   1.  Missing memory export.
  //   2.  Invalid session ID.
  //   3.  Invalid tensor ID.
  //   4.  Buffer length mismatch leaves WrittenBytes at 0.
  //   5.  Successful copy sets WrittenBytes and copies tensor data.

  using namespace std::literals::string_view_literals;
  using ErrNo = WasmEdge::Host::WasmEdgeTensorflowLite::ErrNo;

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

  auto *CreateSessionFunc = TFLiteMod->findFuncExports("create_session");
  auto *DeleteSessionFunc = TFLiteMod->findFuncExports("delete_session");
  auto *RunSessionFunc = TFLiteMod->findFuncExports("run_session");
  auto *GetOutputTensorFunc = TFLiteMod->findFuncExports("get_output_tensor");
  auto *GetTensorLenFunc = TFLiteMod->findFuncExports("get_tensor_len");
  auto *GetTensorDataFunc = TFLiteMod->findFuncExports("get_tensor_data");
  auto *AppendInputFunc = TFLiteMod->findFuncExports("append_input");
  ASSERT_NE(CreateSessionFunc, nullptr);
  ASSERT_NE(DeleteSessionFunc, nullptr);
  ASSERT_NE(RunSessionFunc, nullptr);
  ASSERT_NE(GetOutputTensorFunc, nullptr);
  ASSERT_NE(GetTensorLenFunc, nullptr);
  ASSERT_NE(GetTensorDataFunc, nullptr);
  ASSERT_NE(AppendInputFunc, nullptr);

  auto &GetTensorDataHost = GetTensorDataFunc->getHostFunc();
  std::array<WasmEdge::ValVariant, 1> Res = {UINT32_C(0)};

  // Missing memory export.
  {
    WasmEdge::Runtime::Instance::ModuleInstance NoMemMod("");
    WasmEdge::Runtime::CallingFrame NoMemFrame(nullptr, &NoMemMod);
    EXPECT_TRUE(GetTensorDataHost.run(
        NoMemFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            UINT32_C(0), UINT32_C(0), UINT32_C(0), UINT32_C(4), UINT32_C(16)},
        Res));
    EXPECT_EQ(Res[0].get<uint32_t>(),
              static_cast<uint32_t>(ErrNo::MissingMemory));
  }

  WasmEdge::Runtime::Instance::ModuleInstance Mod("");
  Mod.addHostMemory(
      "other", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                   WasmEdge::AST::MemoryType(1)));
  Mod.addHostMemory(
      "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                    WasmEdge::AST::MemoryType(1)));
  auto *MemInst = Mod.findMemoryExports("memory");
  ASSERT_NE(MemInst, nullptr);
  WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

  // Minimal TFLite v3 model: out[1xf32] = add(in[1xf32], in[1xf32]).
  constexpr std::array<uint8_t, 300> ModelBytes = {
      0x18, 0x00, 0x00, 0x00, 0x54, 0x46, 0x4c, 0x33, 0x00, 0x00, 0x0e, 0x00,
      0x14, 0x00, 0x10, 0x00, 0x0c, 0x00, 0x08, 0x00, 0x00, 0x00, 0x04, 0x00,
      0x0e, 0x00, 0x00, 0x00, 0xe8, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00,
      0x30, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x10, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x14, 0x00, 0x10, 0x00, 0x0c, 0x00,
      0x08, 0x00, 0x04, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x2c, 0x00, 0x00, 0x00,
      0x60, 0x00, 0x00, 0x00, 0x64, 0x00, 0x00, 0x00, 0x68, 0x00, 0x00, 0x00,
      0x01, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0a, 0x00,
      0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x0a, 0x00, 0x00, 0x00,
      0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x0a, 0x00, 0x10, 0x00, 0x0c, 0x00, 0x08, 0x00, 0x04, 0x00,
      0x0a, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x34, 0x00, 0x00, 0x00,
      0x10, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x14, 0x00, 0x10, 0x00, 0x0f, 0x00,
      0x08, 0x00, 0x04, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x48, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x34, 0x00, 0x00, 0x00,
      0x0c, 0x00, 0x14, 0x00, 0x10, 0x00, 0x0f, 0x00, 0x08, 0x00, 0x04, 0x00,
      0x0c, 0x00, 0x00, 0x00, 0x30, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
      0x08, 0x00, 0x00, 0x00, 0x04, 0x00, 0x04, 0x00, 0x04, 0x00, 0x00, 0x00,
      0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00,
      0x6f, 0x75, 0x74, 0x00, 0x02, 0x00, 0x00, 0x00, 0x69, 0x6e, 0x00, 0x00};

  constexpr uint32_t ModelPtr = 0U;
  constexpr uint32_t SessionIdPtr = 512U;
  constexpr uint32_t InNamePtr = 528U;
  constexpr uint32_t InDataPtr = 544U;
  constexpr uint32_t OutNamePtr = 560U;
  constexpr uint32_t TensorIdPtr = 576U;
  constexpr uint32_t TensorLenPtr = 592U;
  constexpr uint32_t OutBufPtr = 608U;
  constexpr uint32_t WrittenBytesPtr = 624U;

  std::copy(ModelBytes.begin(), ModelBytes.end(),
            MemInst->getPointer<uint8_t *>(ModelPtr));
  constexpr std::string_view InName = "in"sv;
  std::copy(InName.begin(), InName.end(),
            MemInst->getPointer<char *>(InNamePtr));
  constexpr std::string_view OutName = "out"sv;
  std::copy(OutName.begin(), OutName.end(),
            MemInst->getPointer<char *>(OutNamePtr));
  const float InVal = 3.5F;
  std::memcpy(MemInst->getPointer<uint8_t *>(InDataPtr), &InVal, sizeof(InVal));

  // Invalid session ID.
  EXPECT_TRUE(GetTensorDataHost.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{
          UINT32_C(999), UINT32_C(0), OutBufPtr, UINT32_C(4), WrittenBytesPtr},
      Res));
  EXPECT_EQ(Res[0].get<uint32_t>(),
            static_cast<uint32_t>(ErrNo::InvalidArgument));

  // Create session, append input, run inference, query output tensor.
  EXPECT_TRUE(CreateSessionFunc->getHostFunc().run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{
          ModelPtr, static_cast<uint32_t>(ModelBytes.size()), SessionIdPtr},
      Res));
  ASSERT_EQ(Res[0].get<uint32_t>(), static_cast<uint32_t>(ErrNo::Success));
  const uint32_t SessionId = *MemInst->getPointer<uint32_t *>(SessionIdPtr);

  EXPECT_TRUE(AppendInputFunc->getHostFunc().run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{
          SessionId, InNamePtr, static_cast<uint32_t>(InName.size()), InDataPtr,
          static_cast<uint32_t>(sizeof(InVal))},
      Res));
  ASSERT_EQ(Res[0].get<uint32_t>(), static_cast<uint32_t>(ErrNo::Success));

  EXPECT_TRUE(RunSessionFunc->getHostFunc().run(
      CallFrame, std::initializer_list<WasmEdge::ValVariant>{SessionId}, Res));
  ASSERT_EQ(Res[0].get<uint32_t>(), static_cast<uint32_t>(ErrNo::Success));

  EXPECT_TRUE(GetOutputTensorFunc->getHostFunc().run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{
          SessionId, OutNamePtr, static_cast<uint32_t>(OutName.size()),
          TensorIdPtr},
      Res));
  ASSERT_EQ(Res[0].get<uint32_t>(), static_cast<uint32_t>(ErrNo::Success));
  const uint32_t TensorId = *MemInst->getPointer<uint32_t *>(TensorIdPtr);

  EXPECT_TRUE(GetTensorLenFunc->getHostFunc().run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{SessionId, TensorId,
                                                  TensorLenPtr},
      Res));
  ASSERT_EQ(Res[0].get<uint32_t>(), static_cast<uint32_t>(ErrNo::Success));
  const uint32_t TensorLen = *MemInst->getPointer<uint32_t *>(TensorLenPtr);
  ASSERT_EQ(TensorLen, 4U);

  // Invalid tensor ID.
  EXPECT_TRUE(GetTensorDataHost.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{
          SessionId, UINT32_C(99), OutBufPtr, TensorLen, WrittenBytesPtr},
      Res));
  EXPECT_EQ(Res[0].get<uint32_t>(),
            static_cast<uint32_t>(ErrNo::InvalidArgument));

  // Buffer length mismatch leaves WrittenBytes at 0.
  *MemInst->getPointer<uint32_t *>(WrittenBytesPtr) = 123U;
  EXPECT_TRUE(GetTensorDataHost.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{
          SessionId, TensorId, OutBufPtr, UINT32_C(2), WrittenBytesPtr},
      Res));
  EXPECT_EQ(Res[0].get<uint32_t>(),
            static_cast<uint32_t>(ErrNo::InvalidArgument));
  EXPECT_EQ(*MemInst->getPointer<uint32_t *>(WrittenBytesPtr), 0U);

  // Successful copy sets WrittenBytes and copies tensor data.
  *MemInst->getPointer<uint32_t *>(WrittenBytesPtr) = 0U;
  EXPECT_TRUE(GetTensorDataHost.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{
          SessionId, TensorId, OutBufPtr, TensorLen, WrittenBytesPtr},
      Res));
  EXPECT_EQ(Res[0].get<uint32_t>(), static_cast<uint32_t>(ErrNo::Success));
  EXPECT_EQ(*MemInst->getPointer<uint32_t *>(WrittenBytesPtr), TensorLen);
  float OutVal = 0.0F;
  std::memcpy(&OutVal, MemInst->getPointer<uint8_t *>(OutBufPtr),
              sizeof(OutVal));
  EXPECT_FLOAT_EQ(OutVal, 7.0F);

  EXPECT_TRUE(DeleteSessionFunc->getHostFunc().run(
      CallFrame, std::initializer_list<WasmEdge::ValVariant>{SessionId}, Res));
  EXPECT_EQ(Res[0].get<uint32_t>(), static_cast<uint32_t>(ErrNo::Success));
}

GTEST_API_ int main(int argc, char **argv) {
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
