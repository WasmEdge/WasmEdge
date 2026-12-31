// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "model/qwen3_tts/talker.h"
#include "mlx/activations.h"
#include "mlx/embedding.h"
#include "mlx/linear.h"
#include "mlx/normalization.h"
#include <cmath>
#include <mlx/fast.h>
#include <mlx/ops.h>
#include <string>

namespace WasmEdge::Host::WASINN::MLX {

namespace qwen3_tts {

Attention::Attention(const DecoderDims &Dims)
    : NumHeads(Dims.NumAttentionHeads), NumKVHeads(Dims.NumKeyValueHeads),
      HeadDim(Dims.HeadDim), RopeTheta(Dims.RopeTheta),
      Scale(1.0f / std::sqrt(static_cast<float>(Dims.HeadDim))) {
  registerModule("q_proj", std::make_shared<nn::Linear>(Dims.HiddenSize,
                                                        NumHeads * HeadDim,
                                                        Dims.AttentionBias));
  registerModule("k_proj", std::make_shared<nn::Linear>(Dims.HiddenSize,
                                                        NumKVHeads * HeadDim,
                                                        Dims.AttentionBias));
  registerModule("v_proj", std::make_shared<nn::Linear>(Dims.HiddenSize,
                                                        NumKVHeads * HeadDim,
                                                        Dims.AttentionBias));
  registerModule("o_proj", std::make_shared<nn::Linear>(NumHeads * HeadDim,
                                                        Dims.HiddenSize,
                                                        Dims.AttentionBias));
  registerModule("q_norm",
                 std::make_shared<nn::RMSNorm>(HeadDim, Dims.RmsNormEps));
  registerModule("k_norm",
                 std::make_shared<nn::RMSNorm>(HeadDim, Dims.RmsNormEps));
}

mx::array Attention::forward(const mx::array &X,
                             const std::shared_ptr<vlm::BaseCache> &Cache) {
  const int B = X.shape(0);
  const int L = X.shape(1);
  auto Linear = [this](const char *Name) {
    return std::dynamic_pointer_cast<nn::Linear>(Submodules.at(Name));
  };
  auto Norm = [this](const char *Name) {
    return std::dynamic_pointer_cast<nn::RMSNorm>(Submodules.at(Name));
  };
  mx::array Q =
      mx::reshape(Linear("q_proj")->forward(X), {B, L, NumHeads, HeadDim});
  mx::array K =
      mx::reshape(Linear("k_proj")->forward(X), {B, L, NumKVHeads, HeadDim});
  mx::array V =
      mx::reshape(Linear("v_proj")->forward(X), {B, L, NumKVHeads, HeadDim});
  Q = mx::transpose(Norm("q_norm")->forward(Q), {0, 2, 1, 3});
  K = mx::transpose(Norm("k_norm")->forward(K), {0, 2, 1, 3});
  V = mx::transpose(V, {0, 2, 1, 3});

  const int Offset = Cache ? Cache->Offset : 0;
  Q = mx::fast::rope(Q, HeadDim, false, RopeTheta, 1.0f, Offset);
  K = mx::fast::rope(K, HeadDim, false, RopeTheta, 1.0f, Offset);
  if (Cache) {
    std::tie(K, V) = Cache->updateAndFetch(K, V);
  }
  mx::array Out = mx::fast::scaled_dot_product_attention(Q, K, V, Scale, -1,
                                                         L > 1 ? "causal" : "");
  Out = mx::reshape(mx::transpose(Out, {0, 2, 1, 3}), {B, L, -1});
  return Linear("o_proj")->forward(Out);
}

MLP::MLP(int HiddenSize, int IntermediateSize) {
  registerModule("gate_proj", std::make_shared<nn::Linear>(
                                  HiddenSize, IntermediateSize, false));
  registerModule("up_proj", std::make_shared<nn::Linear>(
                                HiddenSize, IntermediateSize, false));
  registerModule("down_proj", std::make_shared<nn::Linear>(IntermediateSize,
                                                           HiddenSize, false));
}

mx::array MLP::forward(const mx::array &X) {
  auto Linear = [this](const char *Name) {
    return std::dynamic_pointer_cast<nn::Linear>(Submodules.at(Name));
  };
  return Linear("down_proj")
      ->forward(mlx::core::silu(Linear("gate_proj")->forward(X)) *
                Linear("up_proj")->forward(X));
}

DecoderLayer::DecoderLayer(const DecoderDims &Dims) {
  registerModule("self_attn", std::make_shared<Attention>(Dims));
  registerModule("mlp",
                 std::make_shared<MLP>(Dims.HiddenSize, Dims.IntermediateSize));
  registerModule("input_layernorm", std::make_shared<nn::RMSNorm>(
                                        Dims.HiddenSize, Dims.RmsNormEps));
  registerModule(
      "post_attention_layernorm",
      std::make_shared<nn::RMSNorm>(Dims.HiddenSize, Dims.RmsNormEps));
}

mx::array DecoderLayer::forward(const mx::array &X,
                                const std::shared_ptr<vlm::BaseCache> &Cache) {
  auto Norm = [this](const char *Name) {
    return std::dynamic_pointer_cast<nn::RMSNorm>(Submodules.at(Name));
  };
  mx::array H =
      X + std::dynamic_pointer_cast<Attention>(Submodules.at("self_attn"))
              ->forward(Norm("input_layernorm")->forward(X), Cache);
  return H + std::dynamic_pointer_cast<MLP>(Submodules.at("mlp"))
                 ->forward(Norm("post_attention_layernorm")->forward(H));
}

DecoderStack::DecoderStack(const DecoderDims &Dims) : Dims(Dims) {
  std::vector<std::shared_ptr<DecoderLayer>> Layers;
  for (int I = 0; I < Dims.NumHiddenLayers; ++I) {
    Layers.push_back(std::make_shared<DecoderLayer>(Dims));
  }
  registerLayer("layers", Layers);
  registerModule(
      "norm", std::make_shared<nn::RMSNorm>(Dims.HiddenSize, Dims.RmsNormEps));
}

mx::array DecoderStack::forward(const mx::array &InputsEmbeds,
                                const CacheList &Cache) {
  mx::array H = InputsEmbeds;
  for (int I = 0; I < Dims.NumHiddenLayers; ++I) {
    H = std::dynamic_pointer_cast<DecoderLayer>(
            Submodules.at("layers." + std::to_string(I)))
            ->forward(H, Cache.empty() ? nullptr : Cache[I]);
  }
  return std::dynamic_pointer_cast<nn::RMSNorm>(Submodules.at("norm"))
      ->forward(H);
}

CacheList DecoderStack::makeCache() const {
  CacheList Cache;
  for (int I = 0; I < Dims.NumHiddenLayers; ++I) {
    Cache.push_back(
        std::make_shared<vlm::KVCache>(Dims.HeadDim, Dims.NumKeyValueHeads));
  }
  return Cache;
}

namespace {
DecoderDims talkerDims(const TalkerConfig &C) {
  return {C.HiddenSize,        C.IntermediateSize, C.NumHiddenLayers,
          C.NumAttentionHeads, C.NumKeyValueHeads, C.HeadDim,
          C.RmsNormEps,        C.RopeTheta,        C.AttentionBias};
}
DecoderDims codePredictorDims(const CodePredictorConfig &C) {
  return {C.HiddenSize,        C.IntermediateSize, C.NumHiddenLayers,
          C.NumAttentionHeads, C.NumKeyValueHeads, C.HeadDim,
          C.RmsNormEps,        C.RopeTheta,        C.AttentionBias};
}
} // namespace

TalkerModel::TalkerModel(const TalkerConfig &Config)
    : DecoderStack(talkerDims(Config)) {
  registerModule("codec_embedding", std::make_shared<nn::Embedding>(
                                        Config.VocabSize, Config.HiddenSize));
  registerModule("text_embedding",
                 std::make_shared<nn::Embedding>(Config.TextVocabSize,
                                                 Config.TextHiddenSize));
}

mx::array TalkerModel::embedCodec(const mx::array &Ids) {
  return std::dynamic_pointer_cast<nn::Embedding>(
             Submodules.at("codec_embedding"))
      ->forward(Ids);
}

mx::array TalkerModel::embedText(const mx::array &Ids) {
  return std::dynamic_pointer_cast<nn::Embedding>(
             Submodules.at("text_embedding"))
      ->forward(Ids);
}

CodePredictorModel::CodePredictorModel(const CodePredictorConfig &Config,
                                       int TalkerHiddenSize)
    : DecoderStack(codePredictorDims(Config)) {
  std::vector<std::shared_ptr<nn::Embedding>> Embeddings;
  for (int I = 0; I < Config.NumCodeGroups - 1; ++I) {
    Embeddings.push_back(
        std::make_shared<nn::Embedding>(Config.VocabSize, TalkerHiddenSize));
  }
  registerLayer("codec_embedding", Embeddings);
}

mx::array CodePredictorModel::embedCodec(int Group, const mx::array &Ids) {
  return std::dynamic_pointer_cast<nn::Embedding>(
             Submodules.at("codec_embedding." + std::to_string(Group)))
      ->forward(Ids);
}

CodePredictor::CodePredictor(const CodePredictorConfig &Config,
                             int TalkerHiddenSize)
    : HasProjection(Config.HiddenSize != TalkerHiddenSize) {
  if (HasProjection) {
    registerModule("small_to_mtp_projection",
                   std::make_shared<nn::Linear>(TalkerHiddenSize,
                                                Config.HiddenSize, true));
  }
  registerModule(
      "model", std::make_shared<CodePredictorModel>(Config, TalkerHiddenSize));
  std::vector<std::shared_ptr<nn::Linear>> Heads;
  for (int I = 0; I < Config.NumCodeGroups - 1; ++I) {
    Heads.push_back(std::make_shared<nn::Linear>(Config.HiddenSize,
                                                 Config.VocabSize, false));
  }
  registerLayer("lm_head", Heads);
}

mx::array CodePredictor::forward(const mx::array &InputsEmbeds,
                                 const CacheList &Cache, int Step) {
  mx::array H = InputsEmbeds;
  if (HasProjection) {
    H = std::dynamic_pointer_cast<nn::Linear>(
            Submodules.at("small_to_mtp_projection"))
            ->forward(H);
  }
  H = model()->forward(H, Cache);
  return std::dynamic_pointer_cast<nn::Linear>(
             Submodules.at("lm_head." + std::to_string(Step)))
      ->forward(H);
}

CacheList CodePredictor::makeCache() const { return model()->makeCache(); }

std::shared_ptr<CodePredictorModel> CodePredictor::model() const {
  return std::dynamic_pointer_cast<CodePredictorModel>(Submodules.at("model"));
}

ResizeMLP::ResizeMLP(int InputSize, int IntermediateSize, int OutputSize) {
  registerModule("linear_fc1", std::make_shared<nn::Linear>(
                                   InputSize, IntermediateSize, true));
  registerModule("linear_fc2", std::make_shared<nn::Linear>(IntermediateSize,
                                                            OutputSize, true));
}

mx::array ResizeMLP::forward(const mx::array &X) {
  auto Linear = [this](const char *Name) {
    return std::dynamic_pointer_cast<nn::Linear>(Submodules.at(Name));
  };
  return Linear("linear_fc2")
      ->forward(mlx::core::silu(Linear("linear_fc1")->forward(X)));
}

Talker::Talker(const TalkerConfig &Config) : Config(Config) {
  registerModule("model", std::make_shared<TalkerModel>(Config));
  registerModule("text_projection",
                 std::make_shared<ResizeMLP>(Config.TextHiddenSize,
                                             Config.TextHiddenSize,
                                             Config.HiddenSize));
  registerModule("codec_head", std::make_shared<nn::Linear>(
                                   Config.HiddenSize, Config.VocabSize, false));
  registerModule(
      "code_predictor",
      std::make_shared<CodePredictor>(Config.CodePredictor, Config.HiddenSize));
}

std::pair<mx::array, mx::array> Talker::forward(const mx::array &InputsEmbeds,
                                                const CacheList &Cache) {
  mx::array Hidden = model()->forward(InputsEmbeds, Cache);
  mx::array Logits =
      std::dynamic_pointer_cast<nn::Linear>(Submodules.at("codec_head"))
          ->forward(Hidden);
  return {Logits, Hidden};
}

mx::array Talker::embedText(const mx::array &Ids) {
  return std::dynamic_pointer_cast<ResizeMLP>(Submodules.at("text_projection"))
      ->forward(model()->embedText(Ids));
}

std::shared_ptr<TalkerModel> Talker::model() const {
  return std::dynamic_pointer_cast<TalkerModel>(Submodules.at("model"));
}

std::shared_ptr<CodePredictor> Talker::codePredictor() const {
  return std::dynamic_pointer_cast<CodePredictor>(
      Submodules.at("code_predictor"));
}

} // namespace qwen3_tts
} // namespace WasmEdge::Host::WASINN::MLX
