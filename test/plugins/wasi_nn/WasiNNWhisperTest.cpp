// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "helper.h"

#include "common/types.h"
#include "runtime/callingframe.h"
#include "runtime/instance/module.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <random>
#include <regex>
#include <string>
#include <string_view>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WASINN {
using namespace std::literals;

#ifdef WASMEDGE_PLUGIN_WASI_NN_BACKEND_WHISPER
namespace {
// Creates the wasi_nn module and a guest memory for the Whisper tests, and
// calls the host functions with that memory.
class WhisperHarness {
public:
  WhisperHarness() : NNMod(createModule()), Mod(""), CallFrame(nullptr, &Mod) {
    Mod.addHostMemory(
        "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                      WasmEdge::AST::MemoryType(60000)));
    MemInst = Mod.findMemoryExports("memory");
  }

  bool ready() const noexcept { return NNMod && MemInst != nullptr; }
  WasmEdge::Host::WasiNNModule &module() noexcept { return *NNMod; }
  WasmEdge::Runtime::Instance::MemoryInstance &memory() noexcept {
    return *MemInst;
  }
  const WasmEdge::Runtime::CallingFrame &frame() const noexcept {
    return CallFrame;
  }
  void wireWASIModule(const WasmEdge::Host::WasiModule &WasiMod) noexcept {
    Mod.wireWASIModule(&WasiMod);
  }

  bool load() {
    if (!ready()) {
      return false;
    }
    const auto Weight =
        readEntireFile("./wasinn_whisper_fixtures/ggml-tiny.bin");
    if (Weight.empty()) {
      return false;
    }
    const uint32_t WeightPtr = store(Weight);
    uint32_t BuilderPtr = alloc(8);
    const uint32_t BuildersPtr = BuilderPtr;
    writeFatPointer(*MemInst, WeightPtr, static_cast<uint32_t>(Weight.size()),
                    BuilderPtr);
    const uint32_t GraphIdPtr = alloc(4);
    if (call("load"sv,
             {BuildersPtr, UINT32_C(1), static_cast<uint32_t>(Backend::Whisper),
              static_cast<uint32_t>(Device::CPU), GraphIdPtr}) !=
        static_cast<int32_t>(ErrNo::Success)) {
      return false;
    }
    GraphId = *MemInst->getPointer<uint32_t *>(GraphIdPtr);
    return true;
  }

  bool initContext(uint32_t &ContextId) {
    const uint32_t ContextIdPtr = alloc(4);
    if (call("init_execution_context"sv, {GraphId, ContextIdPtr}) !=
        static_cast<int32_t>(ErrNo::Success)) {
      return false;
    }
    ContextId = *MemInst->getPointer<uint32_t *>(ContextIdPtr);
    return true;
  }

  int32_t setInput(uint32_t ContextId, uint32_t Index,
                   const std::vector<uint8_t> &Data) {
    const std::vector<uint32_t> Dim{1, static_cast<uint32_t>(Data.size())};
    const uint32_t DimPtr = alloc(static_cast<uint32_t>(Dim.size() * 4));
    writeBinaries<uint32_t>(*MemInst, Dim, DimPtr);
    const uint32_t DataPtr = store(Data);
    uint32_t TensorPtr = alloc(20);
    const uint32_t TensorEntryPtr = TensorPtr;
    writeFatPointer(*MemInst, DimPtr, static_cast<uint32_t>(Dim.size()),
                    TensorPtr);
    writeUInt32(*MemInst, static_cast<uint32_t>(TensorType::U8), TensorPtr);
    writeFatPointer(*MemInst, DataPtr, static_cast<uint32_t>(Data.size()),
                    TensorPtr);
    return call("set_input"sv, {ContextId, Index, TensorEntryPtr});
  }

  int32_t setMetadata(uint32_t ContextId, std::string_view Metadata) {
    return setInput(ContextId, 1,
                    std::vector<uint8_t>(Metadata.begin(), Metadata.end()));
  }

  int32_t compute(uint32_t ContextId) { return call("compute"sv, {ContextId}); }

  std::string getOutput(uint32_t ContextId) {
    const uint32_t OutSize = 65536;
    const uint32_t OutPtr = alloc(OutSize);
    const uint32_t BytesWrittenPtr = alloc(4);
    EXPECT_EQ(call("get_output"sv,
                   {ContextId, UINT32_C(0), OutPtr, OutSize, BytesWrittenPtr}),
              static_cast<int32_t>(ErrNo::Success));
    const uint32_t BytesWritten =
        *MemInst->getPointer<uint32_t *>(BytesWrittenPtr);
    const char *Out = MemInst->getPointer<const char *>(OutPtr);
    return std::string(Out, BytesWritten);
  }

private:
  int32_t call(std::string_view Name,
               std::initializer_list<WasmEdge::ValVariant> Args) {
    auto *FuncInst = NNMod->findFuncExports(Name);
    if (FuncInst == nullptr) {
      ADD_FAILURE() << "missing function " << Name;
      return -1;
    }
    std::array<WasmEdge::ValVariant, 1> Errno = {UINT32_C(0)};
    if (!FuncInst->getHostFunc().run(CallFrame, Args, Errno)) {
      ADD_FAILURE() << "host function " << Name << " trapped";
      return -1;
    }
    return Errno[0].get<int32_t>();
  }

  uint32_t alloc(uint32_t Size) {
    const uint32_t Ptr = NextPtr;
    NextPtr += (Size + 7) & ~UINT32_C(7);
    return Ptr;
  }

  uint32_t store(const std::vector<uint8_t> &Data) {
    const uint32_t Ptr = alloc(static_cast<uint32_t>(Data.size()));
    writeBinaries<uint8_t>(*MemInst, Data, Ptr);
    return Ptr;
  }

  std::unique_ptr<WasmEdge::Host::WasiNNModule> NNMod;
  WasiWiredModule Mod;
  WasmEdge::Runtime::CallingFrame CallFrame;
  WasmEdge::Runtime::Instance::MemoryInstance *MemInst = nullptr;
  uint32_t NextPtr = UINT32_C(65536);
  uint32_t GraphId = 0;
};

// RIFF stores integers in little-endian byte order.
uint32_t readLE32(const uint8_t *Bytes) {
  return static_cast<uint32_t>(Bytes[0]) |
         static_cast<uint32_t>(Bytes[1]) << 8 |
         static_cast<uint32_t>(Bytes[2]) << 16 |
         static_cast<uint32_t>(Bytes[3]) << 24;
}

std::vector<int16_t> readWAVSamples(const std::vector<uint8_t> &WAV) {
  size_t Pos = 12;
  while (Pos + 8 <= WAV.size()) {
    const uint32_t Size = readLE32(WAV.data() + Pos + 4);
    if (std::equal(WAV.data() + Pos, WAV.data() + Pos + 4, "data")) {
      const size_t Count = std::min<size_t>(Size, WAV.size() - Pos - 8) / 2;
      std::vector<int16_t> Samples(Count);
      const uint8_t *Data = WAV.data() + Pos + 8;
      for (size_t I = 0; I < Count; ++I) {
        Samples[I] =
            static_cast<int16_t>(static_cast<uint16_t>(Data[2 * I]) |
                                 static_cast<uint16_t>(Data[2 * I + 1]) << 8);
      }
      return Samples;
    }
    Pos += 8 + static_cast<size_t>(Size) + (Size & 1);
  }
  return {};
}

std::vector<uint8_t> makeWAV(uint16_t Channels,
                             const std::vector<int16_t> &Samples) {
  const uint32_t SampleRate = 16000;
  const uint32_t DataSize = static_cast<uint32_t>(Samples.size() * 2);
  std::vector<uint8_t> WAV;
  auto Put = [&WAV](const auto Value) {
    for (size_t I = 0; I < sizeof(Value); ++I) {
      WAV.push_back(
          static_cast<uint8_t>(static_cast<uint64_t>(Value) >> (8 * I)));
    }
  };
  auto PutTag = [&WAV](std::string_view Tag) {
    WAV.insert(WAV.end(), Tag.begin(), Tag.end());
  };
  PutTag("RIFF"sv);
  Put(static_cast<uint32_t>(36 + DataSize));
  PutTag("WAVE"sv);
  PutTag("fmt "sv);
  Put(UINT32_C(16));
  Put(static_cast<uint16_t>(1));
  Put(Channels);
  Put(SampleRate);
  Put(static_cast<uint32_t>(SampleRate * Channels * 2));
  Put(static_cast<uint16_t>(Channels * 2));
  Put(static_cast<uint16_t>(16));
  PutTag("data"sv);
  Put(DataSize);
  for (const int16_t Sample : Samples) {
    Put(static_cast<uint16_t>(Sample));
  }
  return WAV;
}

// A directory for the output files of one test, removed when the test ends.
// Its WASI module preopens it as /out, where the backend opens the files.
class ScopedTempDir {
public:
  ScopedTempDir() {
    std::random_device Random;
    const auto Base = std::filesystem::temp_directory_path();
    do {
      Path = Base / ("wasmedge-whisper-" + std::to_string(Random()));
    } while (!std::filesystem::create_directory(Path));
    WasiMod.init(std::vector<std::string>{"/out:" + Path.string()}, "test", {},
                 {});
  }
  ScopedTempDir(const ScopedTempDir &) = delete;
  ScopedTempDir &operator=(const ScopedTempDir &) = delete;
  ~ScopedTempDir() {
    std::error_code Error;
    std::filesystem::remove_all(Path, Error);
  }
  const WasmEdge::Host::WasiModule &wasi() const noexcept { return WasiMod; }
  /// Path of a file in the directory for the host.
  std::string file(std::string_view Name) const {
    return (Path / Name).string();
  }
  /// Path of a file in the directory for the guest.
  static std::string guestFile(std::string_view Name) {
    return "/out/" + std::string(Name);
  }

private:
  std::filesystem::path Path;
  WasmEdge::Host::WasiModule WasiMod;
};
} // namespace

TEST(WasiNNWhisperTest, Backend) {
  WhisperHarness H;
  ASSERT_TRUE(H.ready());
  auto *NNMod = &H.module();
  auto &MemInst = H.memory();
  const auto &CallFrame = H.frame();

  std::vector<uint8_t> TensorData =
      readEntireFile("./wasinn_whisper_fixtures/test.wav");
  std::vector<uint8_t> WeightRead =
      readEntireFile("./wasinn_whisper_fixtures/ggml-tiny.bin");
  std::vector<uint32_t> TensorDim{1, static_cast<uint32_t>(TensorData.size())};
  uint32_t BuilderPtr = UINT32_C(0);
  uint32_t LoadEntryPtr = UINT32_C(0);
  uint32_t SetInputEntryPtr = UINT32_C(0);
  uint32_t OutBoundPtr = UINT32_C(61000) * UINT32_C(65536);
  uint32_t StorePtr = UINT32_C(65536);

  // Return value.
  std::array<WasmEdge::ValVariant, 1> Errno = {UINT32_C(0)};

  // Get the function "load".
  auto *FuncInst = NNMod->findFuncExports("load");
  EXPECT_NE(FuncInst, nullptr);
  EXPECT_TRUE(FuncInst->isHostFunction());
  auto &HostFuncLoad = FuncInst->getHostFunc();
  // Get the function "init_execution_context".
  FuncInst = NNMod->findFuncExports("init_execution_context");
  EXPECT_NE(FuncInst, nullptr);
  EXPECT_TRUE(FuncInst->isHostFunction());
  auto &HostFuncInit = FuncInst->getHostFunc();
  // Get the function "set_input".
  FuncInst = NNMod->findFuncExports("set_input");
  EXPECT_NE(FuncInst, nullptr);
  EXPECT_TRUE(FuncInst->isHostFunction());
  auto &HostFuncSetInput = FuncInst->getHostFunc();
  // Get the function "get_output".
  FuncInst = NNMod->findFuncExports("get_output");
  EXPECT_NE(FuncInst, nullptr);
  EXPECT_TRUE(FuncInst->isHostFunction());
  auto &HostFuncGetOutput = FuncInst->getHostFunc();
  // Get the function "compute".
  FuncInst = NNMod->findFuncExports("compute");
  EXPECT_NE(FuncInst, nullptr);
  EXPECT_TRUE(FuncInst->isHostFunction());
  auto &HostFuncCompute = FuncInst->getHostFunc();

  // Whisper WASI-NN load tests.
  // Test: load -- meaningless binaries.
  {
    EXPECT_TRUE(HostFuncLoad.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            LoadEntryPtr, UINT32_C(1), static_cast<uint32_t>(Backend::Whisper),
            static_cast<uint32_t>(Device::CPU), BuilderPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(),
              static_cast<uint32_t>(ErrNo::InvalidArgument));
  }
  // Test: load -- graph id ptr out of bounds.
  {
    EXPECT_TRUE(HostFuncLoad.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            LoadEntryPtr, UINT32_C(1), static_cast<uint32_t>(Backend::Whisper),
            static_cast<uint32_t>(Device::CPU), OutBoundPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(),
              static_cast<uint32_t>(ErrNo::InvalidArgument));
  }
  // Test: load -- graph builder ptr out of bounds.
  {
    EXPECT_TRUE(HostFuncLoad.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            OutBoundPtr, UINT32_C(1), static_cast<uint32_t>(Backend::Whisper),
            static_cast<uint32_t>(Device::CPU), BuilderPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(),
              static_cast<uint32_t>(ErrNo::InvalidArgument));
  }
  // Test: load -- Whisper model bin ptr out of bounds.
  BuilderPtr = LoadEntryPtr;
  writeFatPointer(MemInst, OutBoundPtr,
                  static_cast<uint32_t>(WeightRead.size()), BuilderPtr);
  {
    EXPECT_TRUE(HostFuncLoad.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            LoadEntryPtr, UINT32_C(1), static_cast<uint32_t>(Backend::Whisper),
            static_cast<uint32_t>(Device::CPU), BuilderPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(),
              static_cast<uint32_t>(ErrNo::InvalidArgument));
  }
  // Test: load -- load successfully.
  BuilderPtr = LoadEntryPtr;
  writeFatPointer(MemInst, StorePtr, WeightRead.size(), BuilderPtr);
  writeBinaries<uint8_t>(MemInst, WeightRead, StorePtr);
  StorePtr += WeightRead.size();
  {
    EXPECT_TRUE(HostFuncLoad.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            LoadEntryPtr, UINT32_C(1), static_cast<uint32_t>(Backend::Whisper),
            static_cast<uint32_t>(Device::CPU), BuilderPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), static_cast<uint32_t>(ErrNo::Success));
    EXPECT_EQ(*MemInst.getPointer<uint32_t *>(BuilderPtr), 0);
    BuilderPtr += 4;
  }

  // Whisper WASI-NN init_execution_context tests.
  // Test: init_execution_context -- graph id invalid.
  {
    EXPECT_TRUE(HostFuncInit.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{UINT32_C(2), BuilderPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(),
              static_cast<uint32_t>(ErrNo::InvalidArgument));
  }

  // Test: init_execution_context -- initialize the second context.
  {
    EXPECT_TRUE(HostFuncInit.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), BuilderPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), static_cast<uint32_t>(ErrNo::Success));
    EXPECT_EQ(*MemInst.getPointer<uint32_t *>(BuilderPtr), 0);
    BuilderPtr += 4;
  }

  // Whisper WASI-NN set_input tests.
  SetInputEntryPtr = BuilderPtr;
  writeFatPointer(MemInst, StorePtr, TensorDim.size(), BuilderPtr);
  writeUInt32(MemInst, UINT32_C(1), BuilderPtr);
  writeFatPointer(MemInst, StorePtr + TensorDim.size() * 4, TensorData.size(),
                  BuilderPtr);
  writeBinaries<uint32_t>(MemInst, TensorDim, StorePtr);
  writeBinaries<uint8_t>(MemInst, TensorData, StorePtr + TensorDim.size() * 4);

  // Test: set_input -- context id exceeds.
  {
    EXPECT_TRUE(
        HostFuncSetInput.run(CallFrame,
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(3), UINT32_C(0), SetInputEntryPtr},
                             Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(),
              static_cast<uint32_t>(ErrNo::InvalidArgument));
  }
  // Test: set_input -- set input successfully.
  {
    EXPECT_TRUE(
        HostFuncSetInput.run(CallFrame,
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(0), UINT32_C(0), SetInputEntryPtr},
                             Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), static_cast<uint32_t>(ErrNo::Success));
  }
  StorePtr += (TensorDim.size() * 4 + TensorData.size());

  // Whisper WASI-NN compute tests.
  // Test: compute -- context id exceeds.
  {
    EXPECT_TRUE(HostFuncCompute.run(
        CallFrame, std::initializer_list<WasmEdge::ValVariant>{UINT32_C(3)},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(),
              static_cast<uint32_t>(ErrNo::InvalidArgument));
  }
  // Test: compute -- compute successfully.
  {
    EXPECT_TRUE(HostFuncCompute.run(
        CallFrame, std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0)},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), static_cast<uint32_t>(ErrNo::Success));
  }

  // Whisper WASI-NN get_output tests.
  // Test: get_output -- output bytes ptr out of bounds.
  {
    EXPECT_TRUE(HostFuncGetOutput.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            UINT32_C(0), UINT32_C(0), StorePtr, 65532, OutBoundPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(),
              static_cast<uint32_t>(ErrNo::InvalidArgument));
  }
  // Test: get_output -- output buffer ptr out of bounds.
  {
    EXPECT_TRUE(HostFuncGetOutput.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            UINT32_C(0), UINT32_C(0), OutBoundPtr, 65532, BuilderPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(),
              static_cast<uint32_t>(ErrNo::InvalidArgument));
  }
  // Test: get_output -- get output successfully.
  {
    EXPECT_TRUE(HostFuncGetOutput.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            UINT32_C(0), UINT32_C(0), StorePtr, 65532, BuilderPtr},
        Errno));
    ASSERT_EQ(Errno[0].get<int32_t>(), static_cast<uint32_t>(ErrNo::Success));
    const auto BytesWritten = *MemInst.getPointer<uint32_t *>(BuilderPtr);
    const auto Transcript = MemInst.getStringView(StorePtr, BytesWritten);
    EXPECT_NE(Transcript.find("This is a test record"), std::string_view::npos)
        << Transcript;
  }
}

TEST(WasiNNWhisperTest, BackendPreloadMarkerFromGuest) {
  // A builder of the guest is model data even when it begins with the marker
  // of the nn-preload option, and names no model path of the host.
  auto NNMod = createModule();
  ASSERT_TRUE(NNMod);

  WasmEdge::Runtime::Instance::ModuleInstance Mod("");
  Mod.addHostMemory(
      "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                    WasmEdge::AST::MemoryType(1)));
  auto *MemInstPtr = Mod.findMemoryExports("memory");
  ASSERT_TRUE(MemInstPtr != nullptr);
  auto &MemInst = *MemInstPtr;
  WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

  const std::string Marker = "preload:./wasinn_whisper_fixtures/ggml-tiny.bin";
  const std::vector<uint8_t> Builder(Marker.begin(), Marker.end());
  const uint32_t LoadEntryPtr = UINT32_C(0);
  const uint32_t GraphIdPtr = UINT32_C(8);
  const uint32_t StorePtr = UINT32_C(1024);
  std::array<WasmEdge::ValVariant, 1> Errno = {UINT32_C(0)};

  uint32_t BuilderPtr = LoadEntryPtr;
  writeFatPointer(MemInst, StorePtr, static_cast<uint32_t>(Builder.size()),
                  BuilderPtr);
  writeBinaries<uint8_t>(MemInst, Builder, StorePtr);

  auto *FuncInst = NNMod->findFuncExports("load");
  ASSERT_NE(FuncInst, nullptr);
  EXPECT_TRUE(FuncInst->getHostFunc().run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{
          LoadEntryPtr, UINT32_C(1), static_cast<uint32_t>(Backend::Whisper),
          static_cast<uint32_t>(Device::CPU), GraphIdPtr},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(),
            static_cast<uint32_t>(ErrNo::InvalidArgument));
}

TEST(WasiNNWhisperTest, BackendFailedMetadataKeepsConfig) {
  WhisperHarness H;
  ASSERT_TRUE(H.load());
  const auto Audio = readEntireFile("./wasinn_whisper_fixtures/test.wav");
  ASSERT_FALSE(Audio.empty());
  uint32_t Ctx = 0;
  ASSERT_TRUE(H.initContext(Ctx));

  EXPECT_EQ(
      H.setMetadata(Ctx, "{\"prompt\":\"" + std::string(100, 'a') + "\"}"),
      static_cast<int32_t>(ErrNo::Success));
  EXPECT_EQ(H.setMetadata(Ctx, "{\"prompt\":\"" + std::string(300, 'b') +
                                   "\",\"no-timestamps\":true,"
                                   "\"diarize\":\"x\"}"),
            static_cast<int32_t>(ErrNo::InvalidArgument));
  EXPECT_EQ(H.setInput(Ctx, 0, Audio), static_cast<int32_t>(ErrNo::Success));
  EXPECT_EQ(H.compute(Ctx), static_cast<int32_t>(ErrNo::Success));
  const auto Output = H.getOutput(Ctx);
  ASSERT_FALSE(Output.empty());
  EXPECT_EQ(Output.front(), '[') << Output;
}

TEST(WasiNNWhisperTest, BackendDiarizeFollowsChannels) {
  WhisperHarness H;
  ASSERT_TRUE(H.load());
  const auto Mono = readEntireFile("./wasinn_whisper_fixtures/test.wav");
  const auto Samples = readWAVSamples(Mono);
  ASSERT_FALSE(Samples.empty());
  std::vector<int16_t> StereoSamples;
  StereoSamples.reserve(Samples.size() * 2);
  for (const auto Sample : Samples) {
    StereoSamples.push_back(Sample);
    StereoSamples.push_back(Sample);
  }
  const auto Stereo = makeWAV(2, StereoSamples);
  uint32_t Ctx = 0;
  ASSERT_TRUE(H.initContext(Ctx));

  EXPECT_EQ(H.setInput(Ctx, 0, Stereo), static_cast<int32_t>(ErrNo::Success));
  EXPECT_EQ(H.setMetadata(Ctx, "{\"diarize\":true}"sv),
            static_cast<int32_t>(ErrNo::Success));
  EXPECT_EQ(H.compute(Ctx), static_cast<int32_t>(ErrNo::Success));
  const auto StereoOutput = H.getOutput(Ctx);
  EXPECT_NE(StereoOutput.find("(speaker"sv), std::string::npos) << StereoOutput;

  EXPECT_EQ(H.setInput(Ctx, 0, Mono), static_cast<int32_t>(ErrNo::Success));
  EXPECT_EQ(H.compute(Ctx), static_cast<int32_t>(ErrNo::Success));
  const auto MonoOutput = H.getOutput(Ctx);
  EXPECT_FALSE(MonoOutput.empty());
  EXPECT_EQ(MonoOutput.find("(speaker"sv), std::string::npos) << MonoOutput;
}

TEST(WasiNNWhisperTest, BackendOutputFilesFollowContext) {
  const ScopedTempDir Dir;
  WhisperHarness H;
  H.wireWASIModule(Dir.wasi());
  ASSERT_TRUE(H.load());
  const auto Speech = readEntireFile("./wasinn_whisper_fixtures/test.wav");
  ASSERT_FALSE(Speech.empty());
  const auto Silence = makeWAV(1, std::vector<int16_t>(16000 * 2, 0));
  const std::string FileName = ScopedTempDir::guestFile("output");
  const std::string SrtName = Dir.file("output.srt");
  uint32_t CtxA = 0;
  uint32_t CtxB = 0;
  ASSERT_TRUE(H.initContext(CtxA));
  ASSERT_TRUE(H.initContext(CtxB));

  EXPECT_EQ(H.setMetadata(CtxA, "{\"output-srt\":true,\"output-file\":\"" +
                                    FileName + "\"}"),
            static_cast<int32_t>(ErrNo::Success));
  EXPECT_EQ(H.setInput(CtxA, 0, Speech), static_cast<int32_t>(ErrNo::Success));
  EXPECT_EQ(H.compute(CtxA), static_cast<int32_t>(ErrNo::Success));
  const auto Srt = readEntireFile(SrtName);
  const std::string SrtText(Srt.begin(), Srt.end());
  ASSERT_FALSE(SrtText.empty());
  std::filesystem::remove(SrtName);
  EXPECT_EQ(H.setInput(CtxB, 0, Silence), static_cast<int32_t>(ErrNo::Success));
  EXPECT_EQ(H.compute(CtxB), static_cast<int32_t>(ErrNo::Success));

  const auto Output = H.getOutput(CtxA);
  EXPECT_FALSE(std::filesystem::exists(SrtName));
  const auto TextBegin = Output.find("] "sv);
  ASSERT_NE(TextBegin, std::string::npos) << Output;
  const auto TextEnd = Output.find('\n', TextBegin);
  const auto FirstSegment =
      Output.substr(TextBegin + 2, TextEnd - TextBegin - 2);
  ASSERT_FALSE(FirstSegment.empty()) << Output;
  EXPECT_NE(SrtText.find(FirstSegment), std::string::npos)
      << "srt: " << SrtText << "\noutput: " << Output;
}

TEST(WasiNNWhisperTest, BackendJsonWithoutSpeaker) {
  const ScopedTempDir Dir;
  WhisperHarness H;
  H.wireWASIModule(Dir.wasi());
  ASSERT_TRUE(H.load());
  const auto Speech = readEntireFile("./wasinn_whisper_fixtures/test.wav");
  ASSERT_FALSE(Speech.empty());
  const std::string FileName = ScopedTempDir::guestFile("output");
  uint32_t Ctx = 0;
  ASSERT_TRUE(H.initContext(Ctx));

  for (const auto Full : {"false"sv, "true"sv}) {
    SCOPED_TRACE(Full);
    EXPECT_EQ(H.setMetadata(Ctx, "{\"diarize\":true,\"output-json\":true,"
                                 "\"output-json-full\":" +
                                     std::string(Full) + ",\"output-file\":\"" +
                                     FileName + "\"}"),
              static_cast<int32_t>(ErrNo::Success));
    EXPECT_EQ(H.setInput(Ctx, 0, Speech), static_cast<int32_t>(ErrNo::Success));
    EXPECT_EQ(H.compute(Ctx), static_cast<int32_t>(ErrNo::Success));
    const auto Json = readEntireFile(Dir.file("output.json"));
    const std::string JsonText(Json.begin(), Json.end());
    ASSERT_NE(JsonText.find("\"text\""sv), std::string::npos) << JsonText;
    EXPECT_EQ(JsonText.find("\"speaker\""sv), std::string::npos) << JsonText;
    EXPECT_FALSE(std::regex_search(JsonText, std::regex(",\\s*[}\\]]")))
        << JsonText;
  }
}
#endif // WASMEDGE_PLUGIN_WASI_NN_BACKEND_WHISPER

} // namespace WASINN
} // namespace Host
} // namespace WasmEdge
