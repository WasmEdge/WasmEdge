// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/defines.h"
#include "common/errcode.h"
#include "common/filesystem.h"
#include "opencvmini_module.h"
#include "runtime/callingframe.h"
#include "runtime/instance/module.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <gtest/gtest.h>
#include <initializer_list>
#include <memory>
#include <string_view>
#include <type_traits>
#include <vector>

namespace {

template <typename T, typename U>
inline std::unique_ptr<T> dynamicPointerCast(std::unique_ptr<U> &&R) noexcept {
  static_assert(std::has_virtual_destructor_v<T>);
  T *P = dynamic_cast<T *>(R.get());
  if (P) {
    R.release();
  }
  return std::unique_ptr<T>(P);
}

std::unique_ptr<WasmEdge::Host::WasmEdgeOpenCVMiniModule> createModule() {
  using namespace std::literals::string_view_literals;
  WasmEdge::Plugin::Plugin::load(WasmEdge::u8path(
      "../../../plugins/wasmedge_opencvmini/" WASMEDGE_LIB_PREFIX
      "wasmedgePluginWasmEdgeOpenCVMini" WASMEDGE_LIB_EXTENSION));
  if (const auto *Plugin =
          WasmEdge::Plugin::Plugin::find("wasmedge_opencvmini"sv)) {
    if (const auto *Module = Plugin->findModule("wasmedge_opencvmini"sv)) {
      return dynamicPointerCast<WasmEdge::Host::WasmEdgeOpenCVMiniModule>(
          Module->create());
    }
  }
  return {};
}

// Test image: #FF0000 png file, 30x30 image size, 158 bytes.
constexpr std::array<uint8_t, 158> TestRedPNG = {
    0x89U, 0x50U, 0x4EU, 0x47U, 0x0DU, 0x0AU, 0x1AU, 0x0AU, 0x00U, 0x00U, 0x00U,
    0x0DU, 0x49U, 0x48U, 0x44U, 0x52U, 0x00U, 0x00U, 0x00U, 0x1EU, 0x00U, 0x00U,
    0x00U, 0x1EU, 0x08U, 0x06U, 0x00U, 0x00U, 0x00U, 0x3BU, 0x30U, 0xAEU, 0xA2U,
    0x00U, 0x00U, 0x00U, 0x01U, 0x73U, 0x52U, 0x47U, 0x42U, 0x00U, 0xAEU, 0xCEU,
    0x1CU, 0xE9U, 0x00U, 0x00U, 0x00U, 0x04U, 0x67U, 0x41U, 0x4DU, 0x41U, 0x00U,
    0x00U, 0xB1U, 0x8FU, 0x0BU, 0xFCU, 0x61U, 0x05U, 0x00U, 0x00U, 0x00U, 0x09U,
    0x70U, 0x48U, 0x59U, 0x73U, 0x00U, 0x00U, 0x16U, 0x25U, 0x00U, 0x00U, 0x16U,
    0x25U, 0x01U, 0x49U, 0x52U, 0x24U, 0xF0U, 0x00U, 0x00U, 0x00U, 0x33U, 0x49U,
    0x44U, 0x41U, 0x54U, 0x48U, 0x4BU, 0xEDU, 0xCDU, 0xA1U, 0x01U, 0x00U, 0x00U,
    0x0CU, 0x83U, 0xB0U, 0xFEU, 0xFFU, 0x74U, 0xE7U, 0x77U, 0x00U, 0x35U, 0x88U,
    0x18U, 0x0CU, 0x69U, 0xD2U, 0x85U, 0xFCU, 0x40U, 0x71U, 0x8CU, 0x71U, 0x8CU,
    0x71U, 0x8CU, 0x71U, 0x8CU, 0x71U, 0x8CU, 0x71U, 0x8CU, 0x71U, 0x8CU, 0x71U,
    0x8CU, 0x71U, 0x8CU, 0x99U, 0x8DU, 0x0FU, 0xD5U, 0x6CU, 0x01U, 0x62U, 0x5DU,
    0xE8U, 0xB5U, 0x3DU, 0x00U, 0x00U, 0x00U, 0x00U, 0x49U, 0x45U, 0x4EU, 0x44U,
    0xAEU, 0x42U, 0x60U, 0x82U};

// Test image: 30x30 png file, the left half #FF0000 and the right half
// #0000FF, 98 bytes. It decodes to the same matrix type as TestRedPNG.
constexpr std::array<uint8_t, 98> TestSplitPNG = {
    0x89U, 0x50U, 0x4EU, 0x47U, 0x0DU, 0x0AU, 0x1AU, 0x0AU, 0x00U, 0x00U, 0x00U,
    0x0DU, 0x49U, 0x48U, 0x44U, 0x52U, 0x00U, 0x00U, 0x00U, 0x1EU, 0x00U, 0x00U,
    0x00U, 0x1EU, 0x08U, 0x02U, 0x00U, 0x00U, 0x00U, 0xB4U, 0x52U, 0x39U, 0xF5U,
    0x00U, 0x00U, 0x00U, 0x29U, 0x49U, 0x44U, 0x41U, 0x54U, 0x78U, 0xDAU, 0xEDU,
    0xCCU, 0xB1U, 0x0DU, 0x00U, 0x00U, 0x08U, 0xC3U, 0xB0U, 0xFEU, 0xFFU, 0x74U,
    0x79U, 0x01U, 0x98U, 0x2DU, 0x65U, 0x8CU, 0x9CU, 0x26U, 0xFBU, 0x2EU, 0x6FU,
    0x83U, 0x46U, 0xA3U, 0xD1U, 0x68U, 0x34U, 0x1AU, 0x8DU, 0x46U, 0xFFU, 0xE9U,
    0x01U, 0x37U, 0xF9U, 0x80U, 0xAAU, 0x9CU, 0xDBU, 0xB6U, 0x6BU, 0x00U, 0x00U,
    0x00U, 0x00U, 0x49U, 0x45U, 0x4EU, 0x44U, 0xAEU, 0x42U, 0x60U, 0x82U};

} // namespace

TEST(WasmEdgeOpenCVMiniTest, Module) {
  // Create the wasmedge_opencvmini module instance.
  auto ImgMod = createModule();
  ASSERT_TRUE(ImgMod);
  EXPECT_EQ(ImgMod->getFuncExportNum(), 18U);
  EXPECT_NE(ImgMod->findFuncExports("wasmedge_opencvmini_imdecode"), nullptr);
  EXPECT_NE(ImgMod->findFuncExports("wasmedge_opencvmini_imencode"), nullptr);
  EXPECT_NE(ImgMod->findFuncExports("wasmedge_opencvmini_rectangle"), nullptr);
  EXPECT_NE(ImgMod->findFuncExports("wasmedge_opencvmini_cvt_color"), nullptr);
  EXPECT_NE(ImgMod->findFuncExports("wasmedge_opencvmini_release_mat"),
            nullptr);
  EXPECT_EQ(ImgMod->findFuncExports("wasmedge_opencvmini_imshow"), nullptr);
  EXPECT_EQ(ImgMod->findFuncExports("wasmedge_opencvmini_waitkey"), nullptr);
}

// Holds the module, a guest memory with the test PNGs and the ".png"
// extension, and helpers that call the host functions.
class WasmEdgeOpenCVMiniFuncTest : public ::testing::Test {
protected:
  void SetUp() override {
    ImgMod = createModule();
    ASSERT_TRUE(ImgMod);
    Mod.addHostMemory(
        "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                      WasmEdge::AST::MemoryType(1)));
    MemInst = Mod.findMemoryExports("memory");
    ASSERT_NE(MemInst, nullptr);
    std::copy(TestRedPNG.begin(), TestRedPNG.end(),
              MemInst->getPointer<uint8_t *>(InOffset));
    std::copy(TestSplitPNG.begin(), TestSplitPNG.end(),
              MemInst->getPointer<uint8_t *>(SplitOffset));
    std::copy(Ext.begin(), Ext.end(), MemInst->getPointer<char *>(ExtOffset));
  }

  static void expectHostFuncError(const WasmEdge::Expect<void> &Res) {
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::HostFuncError);
  }

  // Returns FuncNotFound when the export is missing or is not a host
  // function, and otherwise the result of the call.
  WasmEdge::Expect<void> run(std::string_view Name,
                             std::initializer_list<WasmEdge::ValVariant> Args,
                             WasmEdge::Span<WasmEdge::ValVariant> Rets) {
    auto *FuncInst = ImgMod->findFuncExports(Name);
    if (FuncInst == nullptr) {
      ADD_FAILURE() << "missing host function " << Name;
      return WasmEdge::Unexpect(WasmEdge::ErrCode::Value::FuncNotFound);
    }
    if (!FuncInst->isHostFunction()) {
      ADD_FAILURE() << Name << " is not a host function";
      return WasmEdge::Unexpect(WasmEdge::ErrCode::Value::FuncNotFound);
    }
    return FuncInst->getHostFunc().run(CallFrame, Args, Rets);
  }

  void decode(uint32_t &MatKey, uint32_t Offset = InOffset,
              uint32_t Size = static_cast<uint32_t>(TestRedPNG.size())) {
    std::array<WasmEdge::ValVariant, 1> Rets = {UINT32_C(0)};
    ASSERT_TRUE(run("wasmedge_opencvmini_imdecode", {Offset, Size}, Rets));
    MatKey = Rets[0].get<uint32_t>();
  }

  void decodeSplit(uint32_t &MatKey) {
    decode(MatKey, SplitOffset, static_cast<uint32_t>(TestSplitPNG.size()));
  }

  WasmEdge::Expect<void> encode(uint32_t MatKey) {
    return run("wasmedge_opencvmini_imencode",
               {ExtOffset, static_cast<uint32_t>(Ext.size()), MatKey, OutOffset,
                OutCap},
               {});
  }

  // Encodes the matrix as PNG, and returns the PNG stream up to the end of
  // its IEND chunk.
  std::vector<uint8_t> encoded(uint32_t MatKey) {
    if (!encode(MatKey)) {
      ADD_FAILURE() << "imencode failed for handle " << MatKey;
      return {};
    }
    auto Out = MemInst->getSpan<const uint8_t>(OutOffset, OutCap);
    constexpr std::array<uint8_t, 4> IEnd = {'I', 'E', 'N', 'D'};
    const auto It =
        std::search(Out.begin(), Out.end(), IEnd.begin(), IEnd.end());
    if (std::distance(It, Out.end()) < 8) {
      ADD_FAILURE() << "no IEND chunk for handle " << MatKey;
      return {};
    }
    return {Out.begin(), It + 8};
  }

  static constexpr uint32_t InOffset = 0;
  static constexpr uint32_t SplitOffset = 256;
  static constexpr uint32_t ExtOffset = 512;
  static constexpr uint32_t OutOffset = 1024;
  static constexpr uint32_t OutCap = 32768;
  static constexpr std::string_view Ext = ".png";

  std::unique_ptr<WasmEdge::Host::WasmEdgeOpenCVMiniModule> ImgMod;
  WasmEdge::Runtime::Instance::ModuleInstance Mod{""};
  WasmEdge::Runtime::Instance::MemoryInstance *MemInst = nullptr;
  WasmEdge::Runtime::CallingFrame CallFrame{nullptr, &Mod};
};

TEST_F(WasmEdgeOpenCVMiniFuncTest, ExecuteHostFunction) {
  // Decode the PNG payload into a matrix, and encode it back into guest
  // memory.
  uint32_t MatKey = 0;
  ASSERT_NO_FATAL_FAILURE(decode(MatKey));
  ASSERT_TRUE(encode(MatKey));

  // The output buffer must now hold a PNG stream.
  constexpr std::array<uint8_t, 8> PngMagic = {0x89U, 0x50U, 0x4EU, 0x47U,
                                               0x0DU, 0x0AU, 0x1AU, 0x0AU};
  auto OutSpan = MemInst->getSpan<const uint8_t>(OutOffset, PngMagic.size());
  ASSERT_EQ(OutSpan.size(), PngMagic.size());
  EXPECT_TRUE(std::equal(PngMagic.begin(), PngMagic.end(), OutSpan.begin()));
}

TEST_F(WasmEdgeOpenCVMiniFuncTest, MatrixHandles) {
  std::array<WasmEdge::ValVariant, 1> Rets = {UINT32_C(0)};

  // Two different images of the same matrix type and a filter result get
  // distinct handles, and the filter does not change its source.
  uint32_t First = 0;
  uint32_t Second = 0;
  ASSERT_NO_FATAL_FAILURE(decode(First));
  ASSERT_NO_FATAL_FAILURE(decodeSplit(Second));
  EXPECT_NE(First, Second);
  const auto FirstImage = encoded(First);
  const auto SecondImage = encoded(Second);
  EXPECT_NE(FirstImage, SecondImage);
  ASSERT_TRUE(run("wasmedge_opencvmini_blur",
                  {Second, UINT32_C(3), UINT32_C(3)}, Rets));
  const uint32_t Blurred = Rets[0].get<uint32_t>();
  EXPECT_NE(Blurred, First);
  EXPECT_NE(Blurred, Second);
  EXPECT_EQ(encoded(First), FirstImage);
  EXPECT_EQ(encoded(Second), SecondImage);
  EXPECT_NE(encoded(Blurred), SecondImage);

  // A released handle is rejected and is not given to a later matrix, and
  // the other handles stay usable.
  EXPECT_TRUE(run("wasmedge_opencvmini_release_mat", {First}, {}));
  expectHostFuncError(encode(First));
  expectHostFuncError(run("wasmedge_opencvmini_imwrite",
                          {ExtOffset, static_cast<uint32_t>(Ext.size()), First},
                          {}));
  expectHostFuncError(run("wasmedge_opencvmini_release_mat", {First}, {}));
  uint32_t Third = 0;
  ASSERT_NO_FATAL_FAILURE(decode(Third));
  EXPECT_NE(Third, First);
  expectHostFuncError(encode(First));
  EXPECT_EQ(encoded(Second), SecondImage);
  EXPECT_EQ(encoded(Third), FirstImage);
}

TEST_F(WasmEdgeOpenCVMiniFuncTest, UnknownHandles) {
  uint32_t Known = 0;
  ASSERT_NO_FATAL_FAILURE(decode(Known));
  std::array<WasmEdge::ValVariant, 1> Rets = {UINT32_C(0)};

  // Unknown source and kernel handles are rejected.
  const uint32_t Unknown = UINT32_C(0xFFFFFFFF);
  expectHostFuncError(run("wasmedge_opencvmini_blur",
                          {Unknown, UINT32_C(3), UINT32_C(3)}, Rets));
  expectHostFuncError(run("wasmedge_opencvmin_dilate", {Unknown, Known}, Rets));
  expectHostFuncError(run("wasmedge_opencvmin_dilate", {Known, Unknown}, Rets));
  expectHostFuncError(run("wasmedge_opencvmini_erode", {Unknown, Known}, Rets));
  expectHostFuncError(run("wasmedge_opencvmini_erode", {Known, Unknown}, Rets));
  expectHostFuncError(
      run("wasmedge_opencvmini_imwrite",
          {ExtOffset, static_cast<uint32_t>(Ext.size()), Unknown}, {}));
}

GTEST_API_ int main(int argc, char **argv) {
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
