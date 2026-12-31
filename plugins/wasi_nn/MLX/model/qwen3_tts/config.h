// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "simdjson.h"
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace WasmEdge::Host::WASINN::MLX {

namespace qwen3_tts {

// The fromDict functions throw std::invalid_argument when a present field
// has the wrong type or does not fit; absent and null fields keep defaults.

struct CodePredictorConfig {
  int VocabSize = 2048;
  int HiddenSize = 1024;
  int IntermediateSize = 3072;
  int NumHiddenLayers = 5;
  int NumAttentionHeads = 16;
  int NumKeyValueHeads = 8;
  int HeadDim = 128;
  float RmsNormEps = 1e-6f;
  float RopeTheta = 1000000.0f;
  bool AttentionBias = false;
  int NumCodeGroups = 16;
  static CodePredictorConfig fromDict(const simdjson::dom::object &Obj);
};

struct TalkerConfig {
  CodePredictorConfig CodePredictor;
  int VocabSize = 3072;
  int HiddenSize = 1024;
  int IntermediateSize = 3072;
  int NumHiddenLayers = 28;
  int NumAttentionHeads = 16;
  int NumKeyValueHeads = 8;
  int HeadDim = 128;
  float RmsNormEps = 1e-6f;
  float RopeTheta = 1000000.0f;
  std::vector<int> MropeSection = {24, 20, 20};
  bool AttentionBias = false;
  int NumCodeGroups = 16;
  int TextHiddenSize = 2048;
  int TextVocabSize = 151936;
  int CodecEosTokenId = 2150;
  int CodecThinkId = 2154;
  int CodecNothinkId = 2155;
  int CodecThinkBosId = 2156;
  int CodecThinkEosId = 2157;
  int CodecPadId = 2148;
  int CodecBosId = 2149;
  std::map<std::string, int> CodecLanguageId;
  std::map<std::string, int> SpkId;
  // Speaker name -> dialect language key; speakers without a dialect are
  // absent.
  std::map<std::string, std::string> SpkIsDialect;
  static TalkerConfig fromDict(const simdjson::dom::object &Obj);
};

struct DecoderConfig {
  bool AttentionBias = false;
  int LatentDim = 1024;
  int CodebookDim = 512;
  int CodebookSize = 2048;
  int DecoderDim = 1536;
  int HiddenSize = 512;
  int IntermediateSize = 1024;
  float LayerScaleInitialScale = 0.01f;
  int HeadDim = 64;
  int NumAttentionHeads = 16;
  int NumHiddenLayers = 8;
  int NumKeyValueHeads = 16;
  int NumQuantizers = 16;
  int NumSemanticQuantizers = 1;
  float RmsNormEps = 1e-5f;
  float RopeTheta = 10000.0f;
  int SlidingWindow = 72;
  std::vector<int> UpsampleRates = {8, 5, 4, 3};
  std::vector<int> UpsamplingRatios = {2, 2};
  static DecoderConfig fromDict(const simdjson::dom::object &Obj);
};

struct SpeechTokenizerConfig {
  DecoderConfig Decoder;
  int OutputSampleRate = 24000;
  int DecodeUpsampleRate = 1920;
  static SpeechTokenizerConfig fromDict(const simdjson::dom::object &Obj);
};

struct ModelConfig {
  TalkerConfig Talker;
  std::string TtsModelSize = "0b6";
  std::string TtsModelType = "custom_voice";
  int ImStartTokenId = 151644;
  int ImEndTokenId = 151645;
  int TtsPadTokenId = 151671;
  int TtsBosTokenId = 151672;
  int TtsEosTokenId = 151673;
  static ModelConfig fromDict(const simdjson::dom::object &Obj);
};

// Defaults from generation_config.json.
struct GenerationConfig {
  float Temperature = 0.9f;
  int TopK = 50;
  float TopP = 1.0f;
  float RepetitionPenalty = 1.05f;
  int MaxNewTokens = 8192;
  static GenerationConfig fromDict(const simdjson::dom::object &Obj);
};

} // namespace qwen3_tts
} // namespace WasmEdge::Host::WASINN::MLX
