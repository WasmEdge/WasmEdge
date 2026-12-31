// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "model/qwen3_tts/config.h"
#include "model/vlm_base.h"
#include <memory>
#include <vector>

namespace WasmEdge::Host::WASINN::MLX {

namespace nn = mlx::core::nn;

namespace qwen3_tts {

using CacheList = std::vector<std::shared_ptr<vlm::BaseCache>>;

struct DecoderDims {
  int HiddenSize;
  int IntermediateSize;
  int NumHiddenLayers;
  int NumAttentionHeads;
  int NumKeyValueHeads;
  int HeadDim;
  float RmsNormEps;
  float RopeTheta;
  bool AttentionBias;
};

// Qwen3 attention with per-head QK RMSNorm.
class Attention : public nn::Module {
public:
  explicit Attention(const DecoderDims &Dims);
  mx::array forward(const mx::array &X,
                    const std::shared_ptr<vlm::BaseCache> &Cache);

private:
  int NumHeads;
  int NumKVHeads;
  int HeadDim;
  float RopeTheta;
  float Scale;
};

class MLP : public nn::Module {
public:
  MLP(int HiddenSize, int IntermediateSize);
  mx::array forward(const mx::array &X);
};

class DecoderLayer : public nn::Module {
public:
  explicit DecoderLayer(const DecoderDims &Dims);
  mx::array forward(const mx::array &X,
                    const std::shared_ptr<vlm::BaseCache> &Cache);
};

// Decoder-only transformer body shared by the talker and the code predictor.
class DecoderStack : public nn::Module {
public:
  explicit DecoderStack(const DecoderDims &Dims);
  mx::array forward(const mx::array &InputsEmbeds, const CacheList &Cache);
  CacheList makeCache() const;

protected:
  DecoderDims Dims;
};

// talker.model: the 28-layer talker with codec and text embeddings.
//
// The talker uses interleaved MRoPE, but for text-only prompts the temporal,
// height, and width position ids are identical, so it reduces to standard
// RoPE.
class TalkerModel : public DecoderStack {
public:
  explicit TalkerModel(const TalkerConfig &Config);
  mx::array embedCodec(const mx::array &Ids);
  mx::array embedText(const mx::array &Ids);
};

// talker.code_predictor.model: predicts codebooks 1..15 of one frame.
class CodePredictorModel : public DecoderStack {
public:
  CodePredictorModel(const CodePredictorConfig &Config, int TalkerHiddenSize);
  // Embedding for codebook Group + 1.
  mx::array embedCodec(int Group, const mx::array &Ids);
};

class CodePredictor : public nn::Module {
public:
  CodePredictor(const CodePredictorConfig &Config, int TalkerHiddenSize);
  // Logits for codebook Step + 1.
  mx::array forward(const mx::array &InputsEmbeds, const CacheList &Cache,
                    int Step);
  CacheList makeCache() const;
  std::shared_ptr<CodePredictorModel> model() const;

private:
  bool HasProjection;
};

// Two-layer MLP projecting text embeddings to the talker hidden size.
class ResizeMLP : public nn::Module {
public:
  ResizeMLP(int InputSize, int IntermediateSize, int OutputSize);
  mx::array forward(const mx::array &X);
};

// The "talker" weight prefix.
class Talker : public nn::Module {
public:
  explicit Talker(const TalkerConfig &Config);
  // Returns (codebook 0 logits, last hidden states).
  std::pair<mx::array, mx::array> forward(const mx::array &InputsEmbeds,
                                          const CacheList &Cache);
  // text_projection(text_embedding(Ids)).
  mx::array embedText(const mx::array &Ids);
  std::shared_ptr<TalkerModel> model() const;
  std::shared_ptr<CodePredictor> codePredictor() const;

private:
  TalkerConfig Config;
};

} // namespace qwen3_tts
} // namespace WasmEdge::Host::WASINN::MLX
