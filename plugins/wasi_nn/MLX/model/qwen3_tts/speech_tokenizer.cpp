// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "model/qwen3_tts/speech_tokenizer.h"
#include "mlx/activations.h"
#include "mlx/embedding.h"
#include "mlx/linear.h"
#include "mlx/normalization.h"
#include "model/qwen3_tts/talker.h"
#include "model/vlm_base.h"
#include <cmath>
#include <mlx/fast.h>
#include <mlx/ops.h>
#include <stdexcept>
#include <string>
#include <vector>

namespace WasmEdge::Host::WASINN::MLX {

namespace qwen3_tts {

ConvLayer::ConvLayer(int InChannels, int OutChannels, int KernelSize,
                     int Stride, int Dilation, int Groups, bool Bias)
    : Stride(Stride), Dilation(Dilation), Groups(Groups) {
  registerParameter("weight",
                    mx::zeros({OutChannels, KernelSize, InChannels / Groups}));
  if (Bias) {
    registerParameter("bias", mx::zeros({OutChannels}));
  }
}

mx::array ConvLayer::forward(const mx::array &X) {
  mx::array Y =
      mx::conv1d(X, Parameters.at("weight"), Stride, 0, Dilation, Groups);
  auto Bias = Parameters.find("bias");
  return Bias == Parameters.end() ? Y : Y + Bias->second;
}

CausalConv1d::CausalConv1d(int InChannels, int OutChannels, int KernelSize,
                           int Dilation, int Groups, bool Bias)
    : Padding((KernelSize - 1) * Dilation) {
  registerModule("conv", std::make_shared<ConvLayer>(InChannels, OutChannels,
                                                     KernelSize, 1, Dilation,
                                                     Groups, Bias));
}

mx::array CausalConv1d::forward(const mx::array &X) {
  mx::array In = X;
  if (Padding > 0) {
    In = mx::pad(X, {{0, 0}, {Padding, 0}, {0, 0}});
  }
  return std::dynamic_pointer_cast<ConvLayer>(Submodules.at("conv"))
      ->forward(In);
}

CausalTransposeConv1d::CausalTransposeConv1d(int InChannels, int OutChannels,
                                             int KernelSize, int Stride)
    : Stride(Stride), TrimRight(KernelSize - Stride) {
  auto Conv = std::make_shared<nn::Module>();
  Conv->registerParameter("weight",
                          mx::zeros({OutChannels, KernelSize, InChannels}));
  Conv->registerParameter("bias", mx::zeros({OutChannels}));
  registerModule("conv", Conv);
}

mx::array CausalTransposeConv1d::forward(const mx::array &X) {
  auto &P = Submodules.at("conv")->Parameters;
  mx::array Y =
      mx::conv_transpose1d(X, P.at("weight"), Stride, 0) + P.at("bias");
  if (TrimRight > 0) {
    Y = mx::slice(Y, {0, 0, 0},
                  {Y.shape(0), Y.shape(1) - TrimRight, Y.shape(2)});
  }
  return Y;
}

SnakeBeta::SnakeBeta(int Channels) {
  registerParameter("alpha", mx::zeros({Channels}));
  registerParameter("beta", mx::zeros({Channels}));
}

mx::array SnakeBeta::forward(const mx::array &X) {
  mx::array Alpha = mx::exp(Parameters.at("alpha"));
  mx::array Beta = mx::exp(Parameters.at("beta"));
  mx::array S = mx::sin(X * Alpha);
  return X + (1.0f / (Beta + 1e-9f)) * (S * S);
}

ConvNeXtBlock::ConvNeXtBlock(int Dim) {
  registerModule("dwconv", std::make_shared<CausalConv1d>(Dim, Dim, 7, 1, Dim));
  registerModule("norm", std::make_shared<nn::LayerNorm>(Dim, 1e-6f));
  registerModule("pwconv1", std::make_shared<nn::Linear>(Dim, 4 * Dim));
  registerModule("pwconv2", std::make_shared<nn::Linear>(4 * Dim, Dim));
  registerParameter("gamma", mx::ones({Dim}));
}

mx::array ConvNeXtBlock::forward(const mx::array &X) {
  mx::array H = std::dynamic_pointer_cast<CausalConv1d>(Submodules.at("dwconv"))
                    ->forward(X);
  H = std::dynamic_pointer_cast<nn::LayerNorm>(Submodules.at("norm"))
          ->forward(H);
  H = std::dynamic_pointer_cast<nn::Linear>(Submodules.at("pwconv1"))
          ->forward(H);
  H = mlx::core::gelu(H);
  H = std::dynamic_pointer_cast<nn::Linear>(Submodules.at("pwconv2"))
          ->forward(H);
  return X + Parameters.at("gamma") * H;
}

DecoderResidualUnit::DecoderResidualUnit(int Dim, int Dilation) {
  registerModule("act1", std::make_shared<SnakeBeta>(Dim));
  registerModule("conv1",
                 std::make_shared<CausalConv1d>(Dim, Dim, 7, Dilation));
  registerModule("act2", std::make_shared<SnakeBeta>(Dim));
  registerModule("conv2", std::make_shared<CausalConv1d>(Dim, Dim, 1));
}

mx::array DecoderResidualUnit::forward(const mx::array &X) {
  auto Snake = [this](const char *Name) {
    return std::dynamic_pointer_cast<SnakeBeta>(Submodules.at(Name));
  };
  auto Conv = [this](const char *Name) {
    return std::dynamic_pointer_cast<CausalConv1d>(Submodules.at(Name));
  };
  mx::array H = Conv("conv1")->forward(Snake("act1")->forward(X));
  H = Conv("conv2")->forward(Snake("act2")->forward(H));
  return X + H;
}

DecoderBlock::DecoderBlock(int InDim, int OutDim, int UpsampleRate) {
  registerModule("block.0", std::make_shared<SnakeBeta>(InDim));
  registerModule("block.1", std::make_shared<CausalTransposeConv1d>(
                                InDim, OutDim, 2 * UpsampleRate, UpsampleRate));
  const int Dilations[] = {1, 3, 9};
  for (int I = 0; I < 3; ++I) {
    registerModule("block." + std::to_string(I + 2),
                   std::make_shared<DecoderResidualUnit>(OutDim, Dilations[I]));
  }
}

mx::array DecoderBlock::forward(const mx::array &X) {
  mx::array H = std::dynamic_pointer_cast<SnakeBeta>(Submodules.at("block.0"))
                    ->forward(X);
  H = std::dynamic_pointer_cast<CausalTransposeConv1d>(Submodules.at("block.1"))
          ->forward(H);
  for (int I = 2; I < 5; ++I) {
    H = std::dynamic_pointer_cast<DecoderResidualUnit>(
            Submodules.at("block." + std::to_string(I)))
            ->forward(H);
  }
  return H;
}

namespace {

// Pre-transformer attention: plain multi-head attention with RoPE, no QK
// norm.
class DecoderAttention : public nn::Module {
public:
  explicit DecoderAttention(const DecoderConfig &C)
      : NumHeads(C.NumAttentionHeads), NumKVHeads(C.NumKeyValueHeads),
        HeadDim(C.HeadDim), RopeTheta(C.RopeTheta),
        Scale(1.0f / std::sqrt(static_cast<float>(C.HeadDim))) {
    registerModule("q_proj", std::make_shared<nn::Linear>(C.HiddenSize,
                                                          NumHeads * HeadDim,
                                                          C.AttentionBias));
    registerModule("k_proj", std::make_shared<nn::Linear>(C.HiddenSize,
                                                          NumKVHeads * HeadDim,
                                                          C.AttentionBias));
    registerModule("v_proj", std::make_shared<nn::Linear>(C.HiddenSize,
                                                          NumKVHeads * HeadDim,
                                                          C.AttentionBias));
    registerModule("o_proj",
                   std::make_shared<nn::Linear>(NumHeads * HeadDim,
                                                C.HiddenSize, C.AttentionBias));
  }

  mx::array forward(const mx::array &X, const std::optional<mx::array> &Mask) {
    const int B = X.shape(0);
    const int L = X.shape(1);
    auto Proj = [&](const char *Name, int Heads) {
      mx::array Y = std::dynamic_pointer_cast<nn::Linear>(Submodules.at(Name))
                        ->forward(X);
      return mx::transpose(mx::reshape(Y, {B, L, Heads, HeadDim}),
                           {0, 2, 1, 3});
    };
    mx::array Q = mx::fast::rope(Proj("q_proj", NumHeads), HeadDim, false,
                                 RopeTheta, 1.0f, 0);
    mx::array K = mx::fast::rope(Proj("k_proj", NumKVHeads), HeadDim, false,
                                 RopeTheta, 1.0f, 0);
    mx::array V = Proj("v_proj", NumKVHeads);
    mx::array Out = mx::fast::scaled_dot_product_attention(
        Q, K, V, Scale, -1, Mask ? "array" : "", Mask);
    Out = mx::reshape(mx::transpose(Out, {0, 2, 1, 3}), {B, L, -1});
    return std::dynamic_pointer_cast<nn::Linear>(Submodules.at("o_proj"))
        ->forward(Out);
  }

private:
  int NumHeads;
  int NumKVHeads;
  int HeadDim;
  float RopeTheta;
  float Scale;
};

class DecoderTransformerLayer : public nn::Module {
public:
  explicit DecoderTransformerLayer(const DecoderConfig &C) {
    registerModule("self_attn", std::make_shared<DecoderAttention>(C));
    registerModule("mlp",
                   std::make_shared<MLP>(C.HiddenSize, C.IntermediateSize));
    registerModule("input_layernorm",
                   std::make_shared<nn::RMSNorm>(C.HiddenSize, C.RmsNormEps));
    registerModule("post_attention_layernorm",
                   std::make_shared<nn::RMSNorm>(C.HiddenSize, C.RmsNormEps));
    auto AttnScale = std::make_shared<nn::Module>();
    AttnScale->registerParameter(
        "scale", mx::full({C.HiddenSize}, C.LayerScaleInitialScale));
    registerModule("self_attn_layer_scale", AttnScale);
    auto MlpScale = std::make_shared<nn::Module>();
    MlpScale->registerParameter(
        "scale", mx::full({C.HiddenSize}, C.LayerScaleInitialScale));
    registerModule("mlp_layer_scale", MlpScale);
  }

  mx::array forward(const mx::array &X, const std::optional<mx::array> &Mask) {
    auto Norm = [this](const char *Name) {
      return std::dynamic_pointer_cast<nn::RMSNorm>(Submodules.at(Name));
    };
    auto Scale = [this](const char *Name) {
      return Submodules.at(Name)->Parameters.at("scale");
    };
    mx::array H =
        std::dynamic_pointer_cast<DecoderAttention>(Submodules.at("self_attn"))
            ->forward(Norm("input_layernorm")->forward(X), Mask);
    mx::array Out = X + Scale("self_attn_layer_scale") * H;
    H = std::dynamic_pointer_cast<MLP>(Submodules.at("mlp"))
            ->forward(Norm("post_attention_layernorm")->forward(Out));
    return Out + Scale("mlp_layer_scale") * H;
  }
};

// Residual VQ whose codebooks are stored as embedding_sum / cluster_usage.
std::shared_ptr<nn::Module> makeResidualVQ(int NumLayers, int Dim,
                                           int CodebookSize, int OutDim) {
  auto Rvq = std::make_shared<nn::Module>();
  auto Vq = std::make_shared<nn::Module>();
  for (int I = 0; I < NumLayers; ++I) {
    auto Layer = std::make_shared<nn::Module>();
    auto Codebook = std::make_shared<nn::Module>();
    Codebook->registerModule(
        "embed", std::make_shared<nn::Embedding>(CodebookSize, Dim));
    Layer->registerModule("codebook", Codebook);
    Vq->registerModule("layers." + std::to_string(I), Layer);
  }
  Rvq->registerModule("vq", Vq);
  Rvq->registerModule("output_proj",
                      std::make_shared<ConvLayer>(Dim, OutDim, 1, 1, 1, 1,
                                                  /*Bias=*/false));
  return Rvq;
}

// Sum of codebook lookups, then the 1x1 output projection.
mx::array decodeResidualVQ(const std::shared_ptr<nn::Module> &Rvq,
                           const mx::array &Codes) {
  auto &Vq = Rvq->Submodules.at("vq");
  std::optional<mx::array> Sum;
  for (int I = 0; I < Codes.shape(1); ++I) {
    auto Embed = std::dynamic_pointer_cast<nn::Embedding>(
        Vq->Submodules.at("layers." + std::to_string(I))
            ->Submodules.at("codebook")
            ->Submodules.at("embed"));
    mx::array Ids = mx::squeeze(
        mx::slice(Codes, {0, I, 0}, {Codes.shape(0), I + 1, Codes.shape(2)}),
        1);
    mx::array E = Embed->forward(Ids);
    Sum = Sum ? *Sum + E : E;
  }
  return std::dynamic_pointer_cast<ConvLayer>(Rvq->Submodules.at("output_proj"))
      ->forward(*Sum);
}

} // namespace

DecoderTransformer::DecoderTransformer(const DecoderConfig &Config)
    : Config(Config) {
  registerModule("input_proj", std::make_shared<nn::Linear>(Config.LatentDim,
                                                            Config.HiddenSize));
  std::vector<std::shared_ptr<DecoderTransformerLayer>> Layers;
  for (int I = 0; I < Config.NumHiddenLayers; ++I) {
    Layers.push_back(std::make_shared<DecoderTransformerLayer>(Config));
  }
  registerLayer("layers", Layers);
  registerModule("norm", std::make_shared<nn::RMSNorm>(Config.HiddenSize,
                                                       Config.RmsNormEps));
  registerModule("output_proj", std::make_shared<nn::Linear>(Config.HiddenSize,
                                                             Config.LatentDim));
}

mx::array DecoderTransformer::forward(const mx::array &X) {
  mx::array H =
      std::dynamic_pointer_cast<nn::Linear>(Submodules.at("input_proj"))
          ->forward(X);
  const int L = H.shape(1);
  std::optional<mx::array> Mask;
  if (L > 1) {
    Mask = vlm::createCausalMask(L, 0, Config.SlidingWindow);
  }
  for (int I = 0; I < Config.NumHiddenLayers; ++I) {
    H = std::dynamic_pointer_cast<DecoderTransformerLayer>(
            Submodules.at("layers." + std::to_string(I)))
            ->forward(H, Mask);
  }
  H = std::dynamic_pointer_cast<nn::RMSNorm>(Submodules.at("norm"))->forward(H);
  return std::dynamic_pointer_cast<nn::Linear>(Submodules.at("output_proj"))
      ->forward(H);
}

Quantizer::Quantizer(const DecoderConfig &Config)
    : NumQuantizers(Config.NumQuantizers),
      NumSemantic(Config.NumSemanticQuantizers) {
  const int Dim = Config.CodebookDim / 2;
  registerModule("rvq_first",
                 makeResidualVQ(NumSemantic, Dim, Config.CodebookSize,
                                Config.CodebookDim));
  registerModule("rvq_rest",
                 makeResidualVQ(NumQuantizers - NumSemantic, Dim,
                                Config.CodebookSize, Config.CodebookDim));
}

mx::array Quantizer::decode(const mx::array &Codes) {
  const int B = Codes.shape(0);
  const int T = Codes.shape(2);
  mx::array Out =
      decodeResidualVQ(Submodules.at("rvq_first"),
                       mx::slice(Codes, {0, 0, 0}, {B, NumSemantic, T}));
  if (Codes.shape(1) > NumSemantic) {
    Out = Out + decodeResidualVQ(Submodules.at("rvq_rest"),
                                 mx::slice(Codes, {0, NumSemantic, 0},
                                           {B, Codes.shape(1), T}));
  }
  return Out;
}

SpeechDecoder::SpeechDecoder(const DecoderConfig &Config) : Config(Config) {
  TotalUpsample = 1;
  for (int R : Config.UpsampleRates) {
    TotalUpsample *= R;
  }
  for (int R : Config.UpsamplingRatios) {
    TotalUpsample *= R;
  }
  registerModule("pre_transformer",
                 std::make_shared<DecoderTransformer>(Config));
  registerModule("quantizer", std::make_shared<Quantizer>(Config));
  registerModule("pre_conv", std::make_shared<CausalConv1d>(
                                 Config.CodebookDim, Config.LatentDim, 3));
  for (size_t I = 0; I < Config.UpsamplingRatios.size(); ++I) {
    const int F = Config.UpsamplingRatios[I];
    const std::string Prefix = "upsample." + std::to_string(I);
    registerModule(Prefix + ".0",
                   std::make_shared<CausalTransposeConv1d>(
                       Config.LatentDim, Config.LatentDim, F, F));
    registerModule(Prefix + ".1",
                   std::make_shared<ConvNeXtBlock>(Config.LatentDim));
  }
  registerModule("decoder.0", std::make_shared<CausalConv1d>(
                                  Config.LatentDim, Config.DecoderDim, 7));
  const int NumBlocks = static_cast<int>(Config.UpsampleRates.size());
  for (int I = 0; I < NumBlocks; ++I) {
    registerModule("decoder." + std::to_string(I + 1),
                   std::make_shared<DecoderBlock>(Config.DecoderDim >> I,
                                                  Config.DecoderDim >> (I + 1),
                                                  Config.UpsampleRates[I]));
  }
  const int OutDim = Config.DecoderDim >> NumBlocks;
  registerModule("decoder." + std::to_string(NumBlocks + 1),
                 std::make_shared<SnakeBeta>(OutDim));
  registerModule("decoder." + std::to_string(NumBlocks + 2),
                 std::make_shared<CausalConv1d>(OutDim, 1, 7));
}

mx::array SpeechDecoder::forward(const mx::array &Codes) {
  mx::array H = std::dynamic_pointer_cast<Quantizer>(Submodules.at("quantizer"))
                    ->decode(Codes);
  H = std::dynamic_pointer_cast<CausalConv1d>(Submodules.at("pre_conv"))
          ->forward(H);
  H = std::dynamic_pointer_cast<DecoderTransformer>(
          Submodules.at("pre_transformer"))
          ->forward(H);
  for (size_t I = 0; I < Config.UpsamplingRatios.size(); ++I) {
    const std::string Prefix = "upsample." + std::to_string(I);
    H = std::dynamic_pointer_cast<CausalTransposeConv1d>(
            Submodules.at(Prefix + ".0"))
            ->forward(H);
    H = std::dynamic_pointer_cast<ConvNeXtBlock>(Submodules.at(Prefix + ".1"))
            ->forward(H);
  }
  const int NumBlocks = static_cast<int>(Config.UpsampleRates.size());
  H = std::dynamic_pointer_cast<CausalConv1d>(Submodules.at("decoder.0"))
          ->forward(H);
  for (int I = 1; I <= NumBlocks; ++I) {
    H = std::dynamic_pointer_cast<DecoderBlock>(
            Submodules.at("decoder." + std::to_string(I)))
            ->forward(H);
  }
  H = std::dynamic_pointer_cast<SnakeBeta>(
          Submodules.at("decoder." + std::to_string(NumBlocks + 1)))
          ->forward(H);
  H = std::dynamic_pointer_cast<CausalConv1d>(
          Submodules.at("decoder." + std::to_string(NumBlocks + 2)))
          ->forward(H);
  // (B, samples, 1) -> (B, samples)
  return mx::clip(mx::squeeze(H, 2), mx::array(-1.0f), mx::array(1.0f));
}

mx::array SpeechDecoder::chunkedDecode(const mx::array &Codes, int ChunkSize,
                                       int LeftContext) {
  const int T = Codes.shape(2);
  std::vector<mx::array> Wavs;
  for (int Start = 0; Start < T; Start += ChunkSize) {
    const int End = std::min(Start + ChunkSize, T);
    const int Context = Start - LeftContext > 0 ? LeftContext : Start;
    mx::array Chunk = mx::slice(Codes, {0, 0, Start - Context},
                                {Codes.shape(0), Codes.shape(1), End});
    mx::array Wav = forward(Chunk);
    Wavs.push_back(mx::slice(Wav, {0, Context * TotalUpsample},
                             {Wav.shape(0), Wav.shape(1)}));
    // Evaluate now so only one chunk's activations are alive at a time;
    // left lazy, every chunk's graph would be scheduled together at the
    // final concatenate.
    mx::eval(Wavs.back());
  }
  return mx::concatenate(Wavs, 1);
}

SpeechTokenizer::SpeechTokenizer(const SpeechTokenizerConfig &Config)
    : Config(Config) {
  registerModule("decoder", std::make_shared<SpeechDecoder>(Config.Decoder));
}

mx::array SpeechTokenizer::decode(const mx::array &Codes) {
  const DecoderConfig &D = Config.Decoder;
  if (Codes.ndim() != 2 || Codes.shape(1) != D.NumQuantizers ||
      !mx::issubdtype(Codes.dtype(), mx::integer)) {
    throw std::invalid_argument(
        "speech tokenizer: codes must be integers shaped (T, " +
        std::to_string(D.NumQuantizers) + ")");
  }
  // Out-of-range ids would index past the codebook embeddings. Compared as
  // tensors: item<int>() copies raw bytes, so it would misread int8 / int16 /
  // int64 ids instead of converting them.
  if (Codes.size() > 0 &&
      mx::any(
          mx::logical_or(mx::less(Codes, mx::array(0)),
                         mx::greater_equal(Codes, mx::array(D.CodebookSize))))
          .item<bool>()) {
    throw std::invalid_argument("speech tokenizer: code ids must be in [0, " +
                                std::to_string(D.CodebookSize) + ")");
  }
  // (T, Q) -> (1, Q, T)
  mx::array C = mx::expand_dims(mx::transpose(Codes, {1, 0}), 0);
  mx::array Wav =
      std::dynamic_pointer_cast<SpeechDecoder>(Submodules.at("decoder"))
          ->chunkedDecode(C);
  return mx::astype(mx::squeeze(Wav, 0), mx::float32);
}

} // namespace qwen3_tts
} // namespace WasmEdge::Host::WASINN::MLX
