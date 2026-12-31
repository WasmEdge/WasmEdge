// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "helper.h"

#include "common/types.h"
#include "runtime/callingframe.h"
#include "runtime/instance/module.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WASINN {

#ifdef WASMEDGE_PLUGIN_WASI_NN_BACKEND_MLX
namespace {

// Builds a safetensors file of random weights, so a model test can load a
// tiny checkpoint of the model instead of downloading the real one. The file
// is a little-endian 64-bit header size, a JSON header, then the tensor data.
// The values come from mt19937, whose output is the same on every platform,
// and are stored as BF16 like the released checkpoints.
class TinyCheckpoint {
public:
  // Uniform values in [-Scale, Scale], or the constant set for Name.
  void random(const std::string &Name, const std::vector<int> &Shape,
              float Scale) {
    if (auto It = Constants.find(Name); It != Constants.end()) {
      fill(Name, Shape, It->second);
      return;
    }
    std::vector<float> Values(count(Shape));
    for (auto &Value : Values) {
      Value = (static_cast<float>(Rng()) / 4294967295.0f * 2.0f - 1.0f) * Scale;
    }
    add(Name, Shape, Values);
  }
  void fill(const std::string &Name, const std::vector<int> &Shape,
            float Value) {
    add(Name, Shape, std::vector<float>(count(Shape), Value));
  }
  void add(const std::string &Name, const std::vector<int> &Shape,
           const std::vector<float> &Values) {
    std::vector<uint8_t> Data;
    Data.reserve(Values.size() * 2);
    for (float Value : Values) {
      uint32_t Bits;
      std::memcpy(&Bits, &Value, sizeof(Bits));
      Data.push_back(static_cast<uint8_t>((Bits >> 16) & 0xFF));
      Data.push_back(static_cast<uint8_t>(Bits >> 24));
    }
    Tensors.push_back({Name, Shape, std::move(Data)});
  }
  // Makes random() fill Name with Value instead, to give a test a known
  // output without spelling out the whole checkpoint again.
  void setConstant(const std::string &Name, float Value) {
    Constants[Name] = Value;
  }
  std::vector<uint8_t> bytes() const {
    std::string Header = "{";
    size_t Offset = 0;
    for (const auto &T : Tensors) {
      Header += (Header.size() > 1 ? ",\"" : "\"") + T.Name +
                R"(":{"dtype":"BF16","shape":[)";
      for (size_t I = 0; I < T.Shape.size(); ++I) {
        Header += (I ? "," : "") + std::to_string(T.Shape[I]);
      }
      Header += R"(],"data_offsets":[)" + std::to_string(Offset) + "," +
                std::to_string(Offset + T.Data.size()) + "]}";
      Offset += T.Data.size();
    }
    Header += "}";
    Header.append((8 - Header.size() % 8) % 8, ' ');
    std::vector<uint8_t> Out;
    for (int Shift = 0; Shift < 64; Shift += 8) {
      Out.push_back(static_cast<uint8_t>((Header.size() >> Shift) & 0xFF));
    }
    Out.insert(Out.end(), Header.begin(), Header.end());
    for (const auto &T : Tensors) {
      Out.insert(Out.end(), T.Data.begin(), T.Data.end());
    }
    return Out;
  }

private:
  struct Tensor {
    std::string Name;
    std::vector<int> Shape;
    std::vector<uint8_t> Data;
  };
  static size_t count(const std::vector<int> &Shape) {
    size_t N = 1;
    for (int Dim : Shape) {
      N *= static_cast<size_t>(Dim);
    }
    return N;
  }
  std::vector<Tensor> Tensors;
  std::map<std::string, float> Constants;
  std::mt19937 Rng{42};
};

} // namespace

TEST(WasiNNMLXTest, Backend) {
  // Create the wasi_nn module instance.
  auto NNMod = createModule();
  ASSERT_TRUE(NNMod != nullptr);

  // Create the calling frame with memory instance.
  WasiWiredModule Mod("");
  Mod.addHostMemory(
      "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                    WasmEdge::AST::MemoryType(60000)));
  auto *MemInstPtr = Mod.findMemoryExports("memory");
  ASSERT_TRUE(MemInstPtr != nullptr);
  auto &MemInst = *MemInstPtr;
  WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

  // The backend opens its files with the filesystem of the calling module.
  WasmEdge::Host::WasiModule WasiMod;
  WasiMod.init(std::vector<std::string>{".:."}, "test", {}, {});
  Mod.wireWASIModule(&WasiMod);

  // Load the files.
  std::string Prompt = "How are you?";
  std::string Tokenizer = "./wasinn_mlx_fixtures/tokenizer.json";
  std::vector<uint8_t> TensorData(Prompt.begin(), Prompt.end());
  std::vector<uint8_t> WeightRead =
      readEntireFile("./wasinn_mlx_fixtures/model.safetensors");

  std::vector<uint32_t> TensorDim{1};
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

  // MLX WASI-NN load tests.
  // Test: load -- meaningless binaries.
  {
    EXPECT_TRUE(HostFuncLoad.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            LoadEntryPtr, UINT32_C(1), static_cast<uint32_t>(Backend::MLX),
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
            LoadEntryPtr, UINT32_C(1), static_cast<uint32_t>(Backend::MLX),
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
            OutBoundPtr, UINT32_C(1), static_cast<uint32_t>(Backend::MLX),
            static_cast<uint32_t>(Device::CPU), BuilderPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(),
              static_cast<uint32_t>(ErrNo::InvalidArgument));
  }

  // Test: load -- MLX model bin ptr out of bounds.
  BuilderPtr = LoadEntryPtr;
  writeFatPointer(MemInst, OutBoundPtr,
                  static_cast<uint32_t>(WeightRead.size()), BuilderPtr);
  {
    EXPECT_TRUE(HostFuncLoad.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            LoadEntryPtr, UINT32_C(1), static_cast<uint32_t>(Backend::MLX),
            static_cast<uint32_t>(Device::CPU), BuilderPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(),
              static_cast<uint32_t>(ErrNo::InvalidArgument));
  }
  // Test: load -- quantization needs both group_size and bits of its own:
  // the top-level group_size does not count.
  for (const char *Quantization :
       {R"("group_size":64,"quantization":{"bits":4})",
        R"("quantization":{"group_size":64})"}) {
    const std::string BadConfig =
        R"({"model_type":"tiny_llama_1.1B_chat_v1.0","tokenizer":")" +
        Tokenizer + "\"," + Quantization + "}";
    const std::vector<uint8_t> BadConfigData(BadConfig.begin(),
                                             BadConfig.end());
    BuilderPtr = LoadEntryPtr;
    writeFatPointer(MemInst, StorePtr, WeightRead.size(), BuilderPtr);
    writeFatPointer(MemInst, StorePtr + WeightRead.size(), BadConfigData.size(),
                    BuilderPtr);
    writeBinaries<uint8_t>(MemInst, WeightRead, StorePtr);
    writeBinaries<uint8_t>(MemInst, BadConfigData,
                           StorePtr + WeightRead.size());
    EXPECT_TRUE(HostFuncLoad.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            LoadEntryPtr, UINT32_C(2), static_cast<uint32_t>(Backend::MLX),
            static_cast<uint32_t>(Device::CPU), BuilderPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(),
              static_cast<uint32_t>(ErrNo::InvalidArgument))
        << Quantization;
  }
  // Test: load -- load successfully.
  std::string Config = "{\"model_type\":\"tiny_llama_1.1B_chat_v1.0\", "
                       "\"tokenizer\":\"" +
                       Tokenizer +
                       "\", \"q_bits\": 4, \"group_size\": 64, "
                       "\"is_quantized\": true, \"max_token\": 64}";
  std::vector<uint8_t> ConfigData(Config.begin(), Config.end());
  BuilderPtr = LoadEntryPtr;
  writeFatPointer(MemInst, StorePtr, WeightRead.size(), BuilderPtr);
  writeFatPointer(MemInst, StorePtr + WeightRead.size(), ConfigData.size(),
                  BuilderPtr);
  writeBinaries<uint8_t>(MemInst, WeightRead, StorePtr);
  writeBinaries<uint8_t>(MemInst, ConfigData, StorePtr + WeightRead.size());
  StorePtr += WeightRead.size() + ConfigData.size();
  {
    EXPECT_TRUE(HostFuncLoad.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            LoadEntryPtr, UINT32_C(2), static_cast<uint32_t>(Backend::MLX),
            static_cast<uint32_t>(Device::CPU), BuilderPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), static_cast<uint32_t>(ErrNo::Success));
    EXPECT_EQ(*MemInst.getPointer<uint32_t *>(BuilderPtr), 0);
    BuilderPtr += 4;
  }

  // MLX WASI-NN init_execution_context tests.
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

  // MLX WASI-NN set_input tests.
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
  // Test: set_input -- a prompt that is not UTF-8.
  {
    const std::vector<uint8_t> BadText{0x48, 0xE4, 0xBD};
    uint32_t BadPtr = SetInputEntryPtr + 64;
    uint32_t Ptr = BadPtr;
    writeFatPointer(MemInst, StorePtr, TensorDim.size(), Ptr);
    writeUInt32(MemInst, UINT32_C(1), Ptr);
    writeFatPointer(MemInst, StorePtr + 1024, BadText.size(), Ptr);
    writeBinaries<uint8_t>(MemInst, BadText, StorePtr + 1024);
    EXPECT_TRUE(
        HostFuncSetInput.run(CallFrame,
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(0), UINT32_C(0), BadPtr},
                             Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(),
              static_cast<uint32_t>(ErrNo::InvalidEncoding));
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

  // MLX WASI-NN compute tests.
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

  // MLX WASI-NN get_output tests.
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
    EXPECT_EQ(Errno[0].get<int32_t>(), static_cast<uint32_t>(ErrNo::Success));
    // Should output more than 50 bytes.
    auto BytesWritten = *MemInst.getPointer<uint32_t *>(BuilderPtr);
    EXPECT_GE(BytesWritten, 50);
  }
}
namespace {

// A Qwen3-TTS CustomVoice model small enough to build in the test. The ids
// keep the layout of the released config: the talker vocabulary is the 16
// audio codes followed by 1024 control ids.
constexpr int TinyHidden = 8;
// Three codebooks, so the code predictor runs more than one step.
constexpr int TinyCodeGroups = 3;
constexpr int TinyAudioCodes = 16;
constexpr int TinyTalkerVocab = TinyAudioCodes + 1024;
constexpr int TinyCodecEos = 1028;
constexpr int TinyTextVocab = 272;
// The speech decoder upsamples each frame by 2 * 2 * 2 samples.
constexpr uint32_t TinySamplesPerFrame = 8;
constexpr uint32_t TinySampleRate = 16000;

constexpr std::string_view TinyConfig =
    R"({"model_type":"qwen3_tts","tts_model_type":"custom_voice",)"
    R"("tts_model_size":"0b6","im_start_token_id":264,"im_end_token_id":265,)"
    R"("tts_pad_token_id":266,"tts_bos_token_id":267,"tts_eos_token_id":268,)"
    R"("talker_config":{"vocab_size":1040,"hidden_size":8,)"
    R"("intermediate_size":16,"num_hidden_layers":1,"num_attention_heads":2,)"
    R"("num_key_value_heads":1,"head_dim":4,"num_code_groups":3,)"
    R"("text_hidden_size":8,"text_vocab_size":272,"codec_pad_id":1026,)"
    R"("codec_bos_id":1027,"codec_eos_token_id":1028,"codec_think_id":1029,)"
    R"("codec_nothink_id":1030,"codec_think_bos_id":1031,)"
    R"("codec_think_eos_id":1032,"codec_language_id":{"english":1033,)"
    R"("chinese":1034,"beijing_dialect":1035},"spk_id":{"alice":1024,)"
    R"("bob":1025},"spk_is_dialect":{"bob":"beijing_dialect"},)"
    R"("code_predictor_config":{"vocab_size":16,"hidden_size":4,)"
    R"("intermediate_size":8,"num_hidden_layers":1,"num_attention_heads":2,)"
    R"("num_key_value_heads":1,"head_dim":4,"num_code_groups":3}}})";

constexpr std::string_view TinySpeechTokenizerConfig =
    R"({"output_sample_rate":16000,"decode_upsample_rate":8,)"
    R"("decoder_config":{"latent_dim":8,"codebook_dim":8,"codebook_size":16,)"
    R"("decoder_dim":8,"hidden_size":8,"intermediate_size":16,"head_dim":4,)"
    R"("num_attention_heads":2,"num_key_value_heads":2,"num_hidden_layers":1,)"
    R"("num_quantizers":3,"num_semantic_quantizers":1,"sliding_window":4,)"
    R"("upsample_rates":[2,2],"upsampling_ratios":[2]}})";

void linear(TinyCheckpoint &C, const std::string &Prefix, int In, int Out,
            bool Bias) {
  const float Scale = 1.0f / std::sqrt(static_cast<float>(In));
  C.random(Prefix + ".weight", {Out, In}, Scale);
  if (Bias) {
    C.random(Prefix + ".bias", {Out}, Scale);
  }
}

// A Qwen3 decoder layer. The talker layers normalize Q and K; the speech
// decoder layers scale their residual branches instead.
void decoderLayer(TinyCheckpoint &C, const std::string &Prefix, int Hidden,
                  int Intermediate, int Heads, int KVHeads, int HeadDim,
                  bool SpeechDecoder) {
  linear(C, Prefix + ".self_attn.q_proj", Hidden, Heads * HeadDim, false);
  linear(C, Prefix + ".self_attn.k_proj", Hidden, KVHeads * HeadDim, false);
  linear(C, Prefix + ".self_attn.v_proj", Hidden, KVHeads * HeadDim, false);
  linear(C, Prefix + ".self_attn.o_proj", Heads * HeadDim, Hidden, false);
  if (!SpeechDecoder) {
    C.fill(Prefix + ".self_attn.q_norm.weight", {HeadDim}, 1.0f);
    C.fill(Prefix + ".self_attn.k_norm.weight", {HeadDim}, 1.0f);
  }
  linear(C, Prefix + ".mlp.gate_proj", Hidden, Intermediate, false);
  linear(C, Prefix + ".mlp.up_proj", Hidden, Intermediate, false);
  linear(C, Prefix + ".mlp.down_proj", Intermediate, Hidden, false);
  C.fill(Prefix + ".input_layernorm.weight", {Hidden}, 1.0f);
  C.fill(Prefix + ".post_attention_layernorm.weight", {Hidden}, 1.0f);
  if (SpeechDecoder) {
    C.fill(Prefix + ".self_attn_layer_scale.scale", {Hidden}, 0.1f);
    C.fill(Prefix + ".mlp_layer_scale.scale", {Hidden}, 0.1f);
  }
}

// The talker checkpoint. WrongShape gives codec_head one column too many.
// EosFirst makes EOS the best code from the first frame: every input
// embedding is all ones (the text projection keeps only its bias, the codec
// embeddings are zero) and the layer adds nothing, so the hidden state is
// all ones, and the EOS row of codec_head scores 30 against at most 20.
enum class TalkerVariant { Normal, WrongShape, EosFirst };
std::vector<uint8_t> tinyTalker(TalkerVariant Variant = TalkerVariant::Normal) {
  TinyCheckpoint C;
  const bool EosFirst = Variant == TalkerVariant::EosFirst;
  if (EosFirst) {
    for (const char *Name :
         {"talker.model.codec_embedding.weight",
          "talker.text_projection.linear_fc2.weight",
          "talker.model.layers.0.self_attn.o_proj.weight",
          "talker.model.layers.0.mlp.down_proj.weight",
          "talker.code_predictor.model.codec_embedding.0.weight",
          "talker.code_predictor.model.codec_embedding.1.weight"}) {
      C.setConstant(Name, 0.0f);
    }
    C.setConstant("talker.text_projection.linear_fc2.bias", 1.0f);
  }
  C.random("talker.model.codec_embedding.weight", {TinyTalkerVocab, TinyHidden},
           1.0f);
  C.random("talker.model.text_embedding.weight", {TinyTextVocab, TinyHidden},
           1.0f);
  decoderLayer(C, "talker.model.layers.0", TinyHidden, 16, 2, 1, 4, false);
  C.fill("talker.model.norm.weight", {TinyHidden}, 1.0f);
  linear(C, "talker.text_projection.linear_fc1", TinyHidden, TinyHidden, true);
  linear(C, "talker.text_projection.linear_fc2", TinyHidden, TinyHidden, true);
  // The final norm makes the hidden state h satisfy |h|^2 = 8, so one of
  // the rows +-20 e_k scores at least 20 while EOS scores 0: generation runs
  // for exactly max_token frames.
  const int Columns =
      TinyHidden + (Variant == TalkerVariant::WrongShape ? 1 : 0);
  std::vector<float> Head(static_cast<size_t>(TinyTalkerVocab) * Columns, 0.0f);
  for (int K = 0; K < TinyHidden; ++K) {
    Head[(2 * K) * Columns + K] = 20.0f;
    Head[(2 * K + 1) * Columns + K] = -20.0f;
  }
  if (EosFirst) {
    Head[static_cast<size_t>(TinyCodecEos) * Columns] = 30.0f;
  }
  C.add("talker.codec_head.weight", {TinyTalkerVocab, Columns}, Head);
  // The code predictor is narrower than the talker, so it has the input
  // projection.
  linear(C, "talker.code_predictor.small_to_mtp_projection", TinyHidden, 4,
         true);
  decoderLayer(C, "talker.code_predictor.model.layers.0", 4, 8, 2, 1, 4, false);
  C.fill("talker.code_predictor.model.norm.weight", {4}, 1.0f);
  for (int Group = 0; Group < TinyCodeGroups - 1; ++Group) {
    const std::string Index = std::to_string(Group);
    C.random("talker.code_predictor.model.codec_embedding." + Index + ".weight",
             {TinyAudioCodes, TinyHidden}, 1.0f);
    linear(C, "talker.code_predictor.lm_head." + Index, 4, TinyAudioCodes,
           false);
  }
  return C.bytes();
}

// PyTorch layouts: (out, in / groups, kernel) for a convolution and
// (in, out, kernel) for a transposed one. The loader converts both.
void conv(TinyCheckpoint &C, const std::string &Prefix, int In, int Out,
          int Kernel, int Groups = 1) {
  C.random(Prefix + ".conv.weight", {Out, In / Groups, Kernel},
           1.0f / std::sqrt(static_cast<float>(In / Groups * Kernel)));
  C.random(Prefix + ".conv.bias", {Out}, 0.1f);
}
void transposeConv(TinyCheckpoint &C, const std::string &Prefix, int In,
                   int Out, int Kernel) {
  C.random(Prefix + ".conv.weight", {In, Out, Kernel},
           1.0f / std::sqrt(static_cast<float>(In * Kernel)));
  C.random(Prefix + ".conv.bias", {Out}, 0.1f);
}
void snake(TinyCheckpoint &C, const std::string &Prefix, int Dim) {
  C.random(Prefix + ".alpha", {Dim}, 0.1f);
  C.random(Prefix + ".beta", {Dim}, 0.1f);
}

// The speech tokenizer checkpoint, with its codebooks stored as
// embedding_sum and cluster_usage.
std::vector<uint8_t> tinySpeechTokenizer() {
  TinyCheckpoint C;
  linear(C, "decoder.pre_transformer.input_proj", 8, 8, true);
  decoderLayer(C, "decoder.pre_transformer.layers.0", 8, 16, 2, 2, 4, true);
  C.fill("decoder.pre_transformer.norm.weight", {8}, 1.0f);
  linear(C, "decoder.pre_transformer.output_proj", 8, 8, true);
  // One semantic codebook, then the rest.
  for (const auto &[Rvq, Layers] :
       {std::pair{"rvq_first", 1}, std::pair{"rvq_rest", TinyCodeGroups - 1}}) {
    const std::string Prefix = std::string("decoder.quantizer.") + Rvq;
    for (int Layer = 0; Layer < Layers; ++Layer) {
      const std::string Codebook =
          Prefix + ".vq.layers." + std::to_string(Layer) + "._codebook.";
      C.random(Codebook + "embedding_sum", {TinyAudioCodes, 4}, 1.0f);
      C.fill(Codebook + "cluster_usage", {TinyAudioCodes}, 2.0f);
    }
    C.random(Prefix + ".output_proj.weight", {8, 4, 1}, 0.5f);
  }
  conv(C, "decoder.pre_conv", 8, 8, 3);
  transposeConv(C, "decoder.upsample.0.0", 8, 8, 2);
  conv(C, "decoder.upsample.0.1.dwconv", 8, 8, 7, 8);
  C.fill("decoder.upsample.0.1.norm.weight", {8}, 1.0f);
  C.fill("decoder.upsample.0.1.norm.bias", {8}, 0.0f);
  linear(C, "decoder.upsample.0.1.pwconv1", 8, 32, true);
  linear(C, "decoder.upsample.0.1.pwconv2", 32, 8, true);
  C.fill("decoder.upsample.0.1.gamma", {8}, 0.1f);
  conv(C, "decoder.decoder.0", 8, 8, 7);
  int Dim = 8;
  for (int Block = 1; Block <= 2; ++Block, Dim /= 2) {
    const std::string Prefix = "decoder.decoder." + std::to_string(Block);
    snake(C, Prefix + ".block.0", Dim);
    transposeConv(C, Prefix + ".block.1", Dim, Dim / 2, 4);
    for (int Unit = 2; Unit <= 4; ++Unit) {
      const std::string Res = Prefix + ".block." + std::to_string(Unit);
      snake(C, Res + ".act1", Dim / 2);
      conv(C, Res + ".conv1", Dim / 2, Dim / 2, 7);
      snake(C, Res + ".act2", Dim / 2);
      conv(C, Res + ".conv2", Dim / 2, Dim / 2, 1);
    }
  }
  snake(C, "decoder.decoder.3", Dim);
  conv(C, "decoder.decoder.4", Dim, 1, 7);
  return C.bytes();
}

std::string utf8(uint32_t CodePoint) {
  if (CodePoint < 0x80) {
    return std::string(1, static_cast<char>(CodePoint));
  }
  return {static_cast<char>(0xC0 | (CodePoint >> 6)),
          static_cast<char>(0x80 | (CodePoint & 0x3F))};
}

// Writes vocab.json, merges.txt and tokenizer_config.json of a byte-level
// BPE tokenizer: the 256 byte symbols of GPT-2 (id = byte), merges that make
// "assistant" one token as the prompt template expects, and the chat special
// tokens. AddedTokens is the added_tokens_decoder of tokenizer_config.json.
constexpr std::string_view TinyAddedTokens =
    R"({"264":{"content":"<|im_start|>","special":true},)"
    R"("265":{"content":"<|im_end|>","special":true}})";
void writeTinyTokenizer(const std::filesystem::path &Dir,
                        std::string_view AddedTokens = TinyAddedTokens) {
  std::filesystem::create_directories(Dir);
  std::string Vocab = "{";
  uint32_t Unprintable = 0;
  for (uint32_t Byte = 0; Byte < 256; ++Byte) {
    const bool Printable = (Byte >= '!' && Byte <= '~') ||
                           (Byte >= 0xA1 && Byte <= 0xAC) ||
                           (Byte >= 0xAE && Byte <= 0xFF);
    std::string Symbol = utf8(Printable ? Byte : 256 + Unprintable++);
    if (Symbol == "\"" || Symbol == "\\") {
      Symbol.insert(0, "\\");
    }
    Vocab += (Byte ? ",\"" : "\"") + Symbol + "\":" + std::to_string(Byte);
  }
  std::string Merges = "#version: 0.2\n";
  const std::string Word = "assistant";
  for (size_t I = 1; I < Word.size(); ++I) {
    Merges += Word.substr(0, I) + " " + Word[I] + "\n";
    Vocab += ",\"" + Word.substr(0, I + 1) + "\":" + std::to_string(255 + I);
  }
  Vocab += "}";
  const std::string TokenizerConfig =
      R"({"added_tokens_decoder":)" + std::string(AddedTokens) + "}";
  std::ofstream(Dir / "vocab.json") << Vocab;
  std::ofstream(Dir / "merges.txt") << Merges;
  std::ofstream(Dir / "tokenizer_config.json") << TokenizerConfig;
}

// Removes a directory when the test ends, also on a fatal failure.
struct RemoveOnExit {
  std::filesystem::path Path;
  ~RemoveOnExit() {
    std::error_code Error;
    std::filesystem::remove_all(Path, Error);
  }
};

} // namespace

TEST(WasiNNMLXTest, Qwen3TTS) {
  auto NNMod = createModule();
  ASSERT_TRUE(NNMod != nullptr);

  WasiWiredModule Mod("");
  Mod.addHostMemory(
      "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                    WasmEdge::AST::MemoryType(256)));
  auto *MemInstPtr = Mod.findMemoryExports("memory");
  ASSERT_TRUE(MemInstPtr != nullptr);
  auto &MemInst = *MemInstPtr;
  WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);
  // The tokenizer directory is also preopened as "/tokenizer", like a
  // checkpoint given with --dir /model:<host path>.
  const std::string TokenizerDir = "./wasinn_mlx_qwen3_tts_tokenizer";
  std::filesystem::remove_all(TokenizerDir);
  const RemoveOnExit Cleanup{TokenizerDir};
  writeTinyTokenizer(TokenizerDir);
  // The same tokens listed out of order, and with a gap in their ids.
  writeTinyTokenizer(TokenizerDir + "/reversed",
                     R"({"265":{"content":"<|im_end|>","special":true},)"
                     R"("264":{"content":"<|im_start|>","special":true}})");
  writeTinyTokenizer(TokenizerDir + "/gap",
                     R"({"264":{"content":"<|im_start|>","special":true},)"
                     R"("266":{"content":"<|im_end|>","special":true}})");
  // Consistent ids, but swapped against the im_start and im_end ids of the
  // model.
  writeTinyTokenizer(TokenizerDir + "/swapped",
                     R"({"264":{"content":"<|im_end|>","special":true},)"
                     R"("265":{"content":"<|im_start|>","special":true}})");
  WasmEdge::Host::WasiModule WasiMod;
  WasiMod.init(std::vector<std::string>{".:.", "/tokenizer:" + TokenizerDir},
               "test", {}, {});
  Mod.wireWASIModule(&WasiMod);

  auto &HostFuncLoad = NNMod->findFuncExports("load")->getHostFunc();
  auto &HostFuncInit =
      NNMod->findFuncExports("init_execution_context")->getHostFunc();
  auto &HostFuncSetInput = NNMod->findFuncExports("set_input")->getHostFunc();
  auto &HostFuncCompute = NNMod->findFuncExports("compute")->getHostFunc();
  auto &HostFuncGetOutput = NNMod->findFuncExports("get_output")->getHostFunc();
  std::array<WasmEdge::ValVariant, 1> Errno = {UINT32_C(0)};

  // The first page holds the argument structures; the data follows it.
  const uint32_t ArgPtr = UINT32_C(0);
  uint32_t StorePtr = UINT32_C(65536);
  auto Store = [&](const std::vector<uint8_t> &Data) {
    const uint32_t Ptr = StorePtr;
    writeBinaries<uint8_t>(MemInst, Data, Ptr);
    StorePtr += static_cast<uint32_t>(Data.size());
    return Ptr;
  };
  auto Bytes = [](std::string_view Text) {
    return std::vector<uint8_t>(Text.begin(), Text.end());
  };
  // Returns the error number and the graph id.
  auto Load = [&](const std::vector<std::vector<uint8_t>> &Builders) {
    const uint32_t Mark = StorePtr;
    std::vector<std::pair<uint32_t, uint32_t>> Spans;
    for (const auto &Builder : Builders) {
      Spans.emplace_back(Store(Builder), static_cast<uint32_t>(Builder.size()));
    }
    uint32_t Ptr = ArgPtr;
    for (const auto &[Data, Size] : Spans) {
      writeFatPointer(MemInst, Data, Size, Ptr);
    }
    const uint32_t GraphIdPtr = Ptr;
    EXPECT_TRUE(
        HostFuncLoad.run(CallFrame,
                         std::initializer_list<WasmEdge::ValVariant>{
                             ArgPtr, static_cast<uint32_t>(Builders.size()),
                             static_cast<uint32_t>(Backend::MLX),
                             static_cast<uint32_t>(Device::CPU), GraphIdPtr},
                         Errno));
    // The guest copies are no longer needed once the graph is loaded.
    StorePtr = Mark;
    return std::make_pair(Errno[0].get<int32_t>(),
                          *MemInst.getPointer<uint32_t *>(GraphIdPtr));
  };
  auto Init = [&](uint32_t GraphId) {
    EXPECT_TRUE(HostFuncInit.run(
        CallFrame, std::initializer_list<WasmEdge::ValVariant>{GraphId, ArgPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), static_cast<int32_t>(ErrNo::Success));
    return *MemInst.getPointer<uint32_t *>(ArgPtr);
  };
  auto SetInput = [&](uint32_t ContextId, uint32_t Index,
                      const std::vector<uint8_t> &Data) {
    const std::vector<uint32_t> Dims{static_cast<uint32_t>(Data.size())};
    StorePtr = (StorePtr + 3) & ~UINT32_C(3);
    const uint32_t DimsPtr = StorePtr;
    writeBinaries<uint32_t>(MemInst, Dims, DimsPtr);
    StorePtr += 4;
    const uint32_t DataPtr = Store(Data);
    uint32_t Ptr = ArgPtr;
    writeFatPointer(MemInst, DimsPtr, 1, Ptr);
    writeUInt32(MemInst, UINT32_C(3), Ptr); // U8
    writeFatPointer(MemInst, DataPtr, static_cast<uint32_t>(Data.size()), Ptr);
    EXPECT_TRUE(HostFuncSetInput.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{ContextId, Index, ArgPtr},
        Errno));
    return Errno[0].get<int32_t>();
  };
  auto Compute = [&](uint32_t ContextId) {
    EXPECT_TRUE(HostFuncCompute.run(
        CallFrame, std::initializer_list<WasmEdge::ValVariant>{ContextId},
        Errno));
    return Errno[0].get<int32_t>();
  };
  // Returns the error number and the output.
  auto GetOutput = [&](uint32_t ContextId, uint32_t MaxSize) {
    const uint32_t OutPtr = StorePtr;
    EXPECT_TRUE(HostFuncGetOutput.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{ContextId, UINT32_C(0),
                                                    OutPtr, MaxSize, ArgPtr},
        Errno));
    std::vector<uint8_t> Output;
    if (Errno[0].get<int32_t>() == static_cast<int32_t>(ErrNo::Success)) {
      const uint32_t Size = *MemInst.getPointer<uint32_t *>(ArgPtr);
      const auto *Data = MemInst.getPointer<const uint8_t *>(OutPtr);
      Output.assign(Data, Data + Size);
    }
    return std::make_pair(Errno[0].get<int32_t>(), Output);
  };
  auto ReadU32 = [](const std::vector<uint8_t> &Data, size_t Offset) {
    uint32_t Value;
    std::memcpy(&Value, Data.data() + Offset, sizeof(Value));
    return Value;
  };

  // A model with random weights: the test checks the plumbing, the errors
  // and the output format, not the speech.
  const std::vector<uint8_t> Talker = tinyTalker();
  const std::vector<uint8_t> SpeechTokenizer = tinySpeechTokenizer();
  // The metadata is config.json with the options of the backend added. The
  // default speaker of the backend is not in the tiny model, so every graph
  // names one.
  // An empty TokenizerConfig leaves speech_tokenizer_config out.
  auto Metadata = [&](std::string_view Options,
                      std::string_view TokenizerConfig =
                          TinySpeechTokenizerConfig,
                      std::string_view Tokenizer = "") {
    std::string Json(TinyConfig);
    Json.pop_back();
    if (!TokenizerConfig.empty()) {
      Json += R"(,"speech_tokenizer_config":)" + std::string(TokenizerConfig);
    }
    Json += R"(,"tokenizer":")" +
            (Tokenizer.empty() ? TokenizerDir : std::string(Tokenizer)) + "\"";
    if (!Options.empty()) {
      Json += "," + std::string(Options);
    }
    return Bytes(Json + "}");
  };
  const std::string Speaker = R"("speaker":"alice")";
  constexpr uint32_t MaxToken = 5;
  const std::string Greedy =
      Speaker + R"(,"temperature":0,"max_token":)" + std::to_string(MaxToken);

  // Test: load -- metadata that is not JSON.
  EXPECT_EQ(Load({Talker, SpeechTokenizer, Bytes(R"({"model_type":)")}).first,
            static_cast<int32_t>(ErrNo::InvalidEncoding));
  // Test: load -- metadata that is not a JSON object.
  EXPECT_EQ(Load({Talker, SpeechTokenizer, Bytes("[1, 2]")}).first,
            static_cast<int32_t>(ErrNo::InvalidArgument));
  // Test: load -- an option of the wrong type.
  EXPECT_EQ(Load({Talker, SpeechTokenizer,
                  Metadata(Speaker + R"(,"max_token":"64")")})
                .first,
            static_cast<int32_t>(ErrNo::InvalidArgument));
  // Test: load -- qwen3_tts does not take quantization options, also not an
  // incomplete set of them.
  for (const char *Options : {R"("quantization":{"group_size":64,"bits":4})",
                              R"("is_quantized":true)", R"("q_bits":4)"}) {
    EXPECT_EQ(Load({Talker, SpeechTokenizer, Metadata(Speaker + "," + Options)})
                  .first,
              static_cast<int32_t>(ErrNo::InvalidArgument))
        << Options;
  }
  // Test: load -- qwen3_tts without speech_tokenizer_config.
  EXPECT_EQ(Load({Talker, SpeechTokenizer, Metadata(Speaker, "")}).first,
            static_cast<int32_t>(ErrNo::InvalidArgument));
  // Test: load -- sampling options out of range or of the wrong type, at the
  // top level or in generation_config.
  for (const char *Options :
       {R"("repetition_penalty":0)", R"("temperature":-1)", R"("top_p":2)",
        R"("top_k":0.5)", R"("top_k":2147483648)",
        R"("generation_config":{"top_p":2})",
        R"("generation_config":{"repetition_penalty":0})",
        R"("generation_config":{"max_new_tokens":0})",
        R"("generation_config":{"temperature":"0"})",
        R"("generation_config":{"top_k":0.5})",
        R"("generation_config":{"max_new_tokens":4294967297})",
        R"("generation_config":[])"}) {
    EXPECT_EQ(Load({Talker, SpeechTokenizer, Metadata(Speaker + "," + Options)})
                  .first,
              static_cast<int32_t>(ErrNo::InvalidArgument))
        << Options;
  }
  // Test: load -- an unknown output type.
  EXPECT_EQ(Load({Talker, SpeechTokenizer,
                  Metadata(Speaker + R"(,"output_type":"mp3")")})
                .first,
            static_cast<int32_t>(ErrNo::InvalidArgument));
  // Test: load -- an unknown default speaker.
  EXPECT_EQ(
      Load({Talker, SpeechTokenizer, Metadata(R"("speaker":"nobody")")}).first,
      static_cast<int32_t>(ErrNo::InvalidArgument));
  // Test: load -- a tokenizer that does not exist.
  EXPECT_EQ(
      Load({Talker, SpeechTokenizer,
            Metadata(Speaker, TinySpeechTokenizerConfig, "./no_tokenizer")})
          .first,
      static_cast<int32_t>(ErrNo::InvalidArgument));
  // Test: load -- max_token overrides the max_new_tokens of
  // generation_config before the options are checked.
  EXPECT_EQ(
      Load({Talker, SpeechTokenizer,
            Metadata(Speaker +
                     R"(,"generation_config":{"max_new_tokens":0},"max_token":5)")})
          .first,
      static_cast<int32_t>(ErrNo::Success));
  // Test: load -- speech tokenizer configs that disagree with the talker on
  // the number of codebooks (two decoder codebooks leave the third of the
  // checkpoint unused, so only the check rejects it), or with themselves on
  // the samples per frame, or have no sample rate, or give it with a type
  // that would fall back to the default.
  for (const auto &[Key, Value] :
       {std::pair{R"("num_quantizers":3)", R"("num_quantizers":2)"},
        std::pair{R"("decode_upsample_rate":8)",
                  R"("decode_upsample_rate":16)"},
        std::pair{R"("output_sample_rate":16000)",
                  R"("output_sample_rate":0)"},
        std::pair{R"("output_sample_rate":16000)",
                  R"("output_sample_rate":16000.0)"},
        std::pair{R"("output_sample_rate":16000)",
                  R"("output_sample_rate":"16000")"},
        std::pair{R"("upsample_rates":[2,2])", R"("upsample_rates":[2,"2"])"},
        std::pair{R"("decoder_config":{)", R"("decoder_config":[],"x":{)"}}) {
    std::string Config(TinySpeechTokenizerConfig);
    const std::string_view Old = Key;
    Config.replace(Config.find(Old), Old.size(), Value);
    EXPECT_EQ(Load({Talker, SpeechTokenizer, Metadata(Speaker, Config)}).first,
              static_cast<int32_t>(ErrNo::InvalidArgument))
        << Value;
  }
  // Test: load -- weights of another model.
  {
    TinyCheckpoint Other;
    Other.random("model.embed_tokens.weight", {4, 4}, 1.0f);
    EXPECT_EQ(Load({Other.bytes(), Metadata(Speaker)}).first,
              static_cast<int32_t>(ErrNo::InvalidArgument));
  }
  // Test: load -- a checkpoint that MLX cannot read is an error, not an
  // exception through the noexcept load.
  EXPECT_EQ(Load({Bytes("not a safetensors file"), SpeechTokenizer,
                  Metadata(Speaker)})
                .first,
            static_cast<int32_t>(ErrNo::InvalidArgument));
  // Test: load -- the speech tokenizer checkpoint is missing.
  EXPECT_EQ(Load({Talker, Metadata(Speaker)}).first,
            static_cast<int32_t>(ErrNo::InvalidArgument));
  // Test: load -- a weight with the wrong shape.
  EXPECT_EQ(Load({tinyTalker(TalkerVariant::WrongShape), SpeechTokenizer,
                  Metadata(Speaker)})
                .first,
            static_cast<int32_t>(ErrNo::InvalidArgument));

  // Test: load -- the tokenizer in a preopened directory itself.
  EXPECT_EQ(Load({Talker, SpeechTokenizer,
                  Metadata(Speaker, TinySpeechTokenizerConfig, "/tokenizer")})
                .first,
            static_cast<int32_t>(ErrNo::Success));
  // Test: load -- added tokens listed out of order get the ids of the
  // config.
  EXPECT_EQ(Load({Talker, SpeechTokenizer,
                  Metadata(Speaker, TinySpeechTokenizerConfig,
                           TokenizerDir + "/reversed")})
                .first,
            static_cast<int32_t>(ErrNo::Success));
  // Test: load -- added token ids that the tokenizer cannot give.
  EXPECT_EQ(Load({Talker, SpeechTokenizer,
                  Metadata(Speaker, TinySpeechTokenizerConfig,
                           TokenizerDir + "/gap")})
                .first,
            static_cast<int32_t>(ErrNo::InvalidArgument));
  // Test: load -- a tokenizer whose role markers have other ids than the
  // model expects.
  EXPECT_EQ(Load({Talker, SpeechTokenizer,
                  Metadata(Speaker, TinySpeechTokenizerConfig,
                           TokenizerDir + "/swapped")})
                .first,
            static_cast<int32_t>(ErrNo::InvalidArgument));
  // Test: load -- the tokenizer given as a file of the directory.
  EXPECT_EQ(Load({Talker, SpeechTokenizer,
                  Metadata(Speaker, TinySpeechTokenizerConfig,
                           "/tokenizer/vocab.json")})
                .first,
            static_cast<int32_t>(ErrNo::InvalidArgument));

  // Test: load -- load successfully, the checkpoints in either order.
  uint32_t GraphId;
  {
    auto [Err, Id] = Load({SpeechTokenizer, Talker, Metadata(Greedy)});
    ASSERT_EQ(Err, static_cast<int32_t>(ErrNo::Success));
    GraphId = Id;
  }
  // Test: init_execution_context -- initialize the context.
  const uint32_t ContextId = Init(GraphId);

  // Test: set_input -- text that is not UTF-8.
  EXPECT_EQ(SetInput(ContextId, 0, {0x48, 0xE4, 0xBD}),
            static_cast<int32_t>(ErrNo::InvalidEncoding));
  // Test: set_input -- options that are not a JSON object.
  EXPECT_EQ(SetInput(ContextId, 1, Bytes("speaker=bob")),
            static_cast<int32_t>(ErrNo::InvalidEncoding));
  // Test: set_input -- options that are JSON but not an object.
  EXPECT_EQ(SetInput(ContextId, 1, Bytes("[]")),
            static_cast<int32_t>(ErrNo::InvalidArgument));
  // Test: set_input -- index out of range.
  EXPECT_EQ(SetInput(ContextId, 2, Bytes("{}")),
            static_cast<int32_t>(ErrNo::InvalidArgument));
  // Test: compute -- no text.
  EXPECT_EQ(Compute(ContextId), static_cast<int32_t>(ErrNo::InvalidArgument));
  // Test: compute -- unknown speaker.
  EXPECT_EQ(SetInput(ContextId, 0, Bytes("Hello from WasmEdge.")),
            static_cast<int32_t>(ErrNo::Success));
  EXPECT_EQ(SetInput(ContextId, 1, Bytes(R"({"speaker":"nobody"})")),
            static_cast<int32_t>(ErrNo::Success));
  EXPECT_EQ(Compute(ContextId), static_cast<int32_t>(ErrNo::InvalidArgument));
  // Test: compute -- unknown language.
  EXPECT_EQ(SetInput(ContextId, 1, Bytes(R"({"language":"klingon"})")),
            static_cast<int32_t>(ErrNo::Success));
  EXPECT_EQ(Compute(ContextId), static_cast<int32_t>(ErrNo::InvalidArgument));

  // Test: compute -- compute successfully.
  EXPECT_EQ(SetInput(ContextId, 1,
                     Bytes(R"({"speaker":"alice","language":"english"})")),
            static_cast<int32_t>(ErrNo::Success));
  ASSERT_EQ(Compute(ContextId), static_cast<int32_t>(ErrNo::Success));
  // Test: get_output -- output buffer too small.
  EXPECT_EQ(GetOutput(ContextId, 16).first,
            static_cast<int32_t>(ErrNo::TooLarge));
  // Test: get_output -- a WAV file of exactly max_token frames.
  const uint32_t DataSize = MaxToken * TinySamplesPerFrame * 2;
  std::vector<uint8_t> Wav;
  {
    auto [Err, Output] = GetOutput(ContextId, 65536);
    ASSERT_EQ(Err, static_cast<int32_t>(ErrNo::Success));
    ASSERT_EQ(Output.size(), 44 + DataSize);
    EXPECT_EQ(std::string(Output.begin(), Output.begin() + 4), "RIFF");
    EXPECT_EQ(ReadU32(Output, 4), 36 + DataSize);
    EXPECT_EQ(std::string(Output.begin() + 8, Output.begin() + 16), "WAVEfmt ");
    EXPECT_EQ(ReadU32(Output, 24), TinySampleRate);
    EXPECT_EQ(ReadU32(Output, 28), TinySampleRate * 2);
    EXPECT_EQ(std::string(Output.begin() + 36, Output.begin() + 40), "data");
    EXPECT_EQ(ReadU32(Output, 40), DataSize);
    Wav = std::move(Output);
  }
  // Test: compute -- greedy decoding gives the same audio again.
  ASSERT_EQ(Compute(ContextId), static_cast<int32_t>(ErrNo::Success));
  EXPECT_EQ(GetOutput(ContextId, 65536).second, Wav);
  // Test: get_output -- a failed compute leaves no output behind.
  EXPECT_EQ(SetInput(ContextId, 1, Bytes(R"({"speaker":"nobody"})")),
            static_cast<int32_t>(ErrNo::Success));
  EXPECT_EQ(Compute(ContextId), static_cast<int32_t>(ErrNo::InvalidArgument));
  EXPECT_EQ(GetOutput(ContextId, 65536).first,
            static_cast<int32_t>(ErrNo::InvalidArgument));
  // Test: compute -- a dialect speaker and non-ASCII text.
  EXPECT_EQ(SetInput(ContextId, 0, Bytes("你好，WasmEdge。")),
            static_cast<int32_t>(ErrNo::Success));
  EXPECT_EQ(SetInput(ContextId, 1, Bytes(R"({"speaker":"bob"})")),
            static_cast<int32_t>(ErrNo::Success));
  ASSERT_EQ(Compute(ContextId), static_cast<int32_t>(ErrNo::Success));
  EXPECT_EQ(GetOutput(ContextId, 65536).second.size(), 44 + DataSize);

  // Test: compute -- raw output is the data of the WAV file.
  {
    auto [Err, RawGraph] = Load({Talker, SpeechTokenizer,
                                 Metadata(Greedy + R"(,"output_type":"raw")")});
    ASSERT_EQ(Err, static_cast<int32_t>(ErrNo::Success));
    const uint32_t Context = Init(RawGraph);
    EXPECT_EQ(SetInput(Context, 0, Bytes("Hello from WasmEdge.")),
              static_cast<int32_t>(ErrNo::Success));
    EXPECT_EQ(SetInput(Context, 1, Bytes(R"({"language":"english"})")),
              static_cast<int32_t>(ErrNo::Success));
    ASSERT_EQ(Compute(Context), static_cast<int32_t>(ErrNo::Success));
    EXPECT_EQ(GetOutput(Context, 65536).second,
              std::vector<uint8_t>(Wav.begin() + 44, Wav.end()));
  }
  // Test: compute -- EOS is not taken before two frames, even when it is the
  // best code from the start.
  {
    auto [Err, EosGraph] =
        Load({tinyTalker(TalkerVariant::EosFirst), SpeechTokenizer,
              Metadata(Greedy)});
    ASSERT_EQ(Err, static_cast<int32_t>(ErrNo::Success));
    const uint32_t Context = Init(EosGraph);
    EXPECT_EQ(SetInput(Context, 0, Bytes("Hello from WasmEdge.")),
              static_cast<int32_t>(ErrNo::Success));
    ASSERT_EQ(Compute(Context), static_cast<int32_t>(ErrNo::Success));
    EXPECT_EQ(GetOutput(Context, 65536).second.size(),
              44 + 2 * TinySamplesPerFrame * 2);
  }
  // Test: compute -- sampling with a seed is reproducible.
  {
    auto [Err, SampledGraph] =
        Load({Talker, SpeechTokenizer,
              Metadata(Speaker + R"(,"temperature":1,"seed":7,"max_token":)" +
                       std::to_string(MaxToken))});
    ASSERT_EQ(Err, static_cast<int32_t>(ErrNo::Success));
    const uint32_t Context = Init(SampledGraph);
    EXPECT_EQ(SetInput(Context, 0, Bytes("Hello from WasmEdge.")),
              static_cast<int32_t>(ErrNo::Success));
    ASSERT_EQ(Compute(Context), static_cast<int32_t>(ErrNo::Success));
    const auto First = GetOutput(Context, 65536).second;
    EXPECT_EQ(First.size(), 44 + DataSize);
    ASSERT_EQ(Compute(Context), static_cast<int32_t>(ErrNo::Success));
    EXPECT_EQ(GetOutput(Context, 65536).second, First);
  }
}
#endif // WASMEDGE_PLUGIN_WASI_NN_BACKEND_MLX

} // namespace WASINN
} // namespace Host
} // namespace WasmEdge
