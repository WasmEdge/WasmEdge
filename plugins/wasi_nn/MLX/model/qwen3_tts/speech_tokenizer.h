// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "mlx/base.h"
#include "model/qwen3_tts/config.h"
#include <memory>

namespace WasmEdge::Host::WASINN::MLX {

namespace nn = mlx::core::nn;

namespace qwen3_tts {

// Conv1d with MLX weight layout (out, kernel, in / groups). NLC data.
class ConvLayer : public nn::Module {
public:
  ConvLayer(int InChannels, int OutChannels, int KernelSize, int Stride = 1,
            int Dilation = 1, int Groups = 1, bool Bias = true);
  mx::array forward(const mx::array &X);

private:
  int Stride;
  int Dilation;
  int Groups;
};

// Left-padded Conv1d; the weights live under ".conv".
class CausalConv1d : public nn::Module {
public:
  CausalConv1d(int InChannels, int OutChannels, int KernelSize,
               int Dilation = 1, int Groups = 1, bool Bias = true);
  mx::array forward(const mx::array &X);

private:
  int Padding;
};

// ConvTranspose1d (weight (out, kernel, in)) with the right side trimmed so
// the output length is input length * stride. Weights live under ".conv".
class CausalTransposeConv1d : public nn::Module {
public:
  CausalTransposeConv1d(int InChannels, int OutChannels, int KernelSize,
                        int Stride);
  mx::array forward(const mx::array &X);

private:
  int Stride;
  int TrimRight;
};

// x + 1 / exp(beta) * sin(x * exp(alpha))^2
class SnakeBeta : public nn::Module {
public:
  explicit SnakeBeta(int Channels);
  mx::array forward(const mx::array &X);
};

class ConvNeXtBlock : public nn::Module {
public:
  explicit ConvNeXtBlock(int Dim);
  mx::array forward(const mx::array &X);
};

class DecoderResidualUnit : public nn::Module {
public:
  DecoderResidualUnit(int Dim, int Dilation);
  mx::array forward(const mx::array &X);
};

// Snake, upsampling transpose conv, then three dilated residual units.
class DecoderBlock : public nn::Module {
public:
  DecoderBlock(int InDim, int OutDim, int UpsampleRate);
  mx::array forward(const mx::array &X);
};

class DecoderTransformer : public nn::Module {
public:
  explicit DecoderTransformer(const DecoderConfig &Config);
  mx::array forward(const mx::array &X);

private:
  DecoderConfig Config;
};

// Split residual vector quantizer: one semantic codebook, the rest acoustic.
class Quantizer : public nn::Module {
public:
  explicit Quantizer(const DecoderConfig &Config);
  // Codes: (B, NumQuantizers, T) -> (B, T, CodebookDim).
  mx::array decode(const mx::array &Codes);

private:
  int NumQuantizers;
  int NumSemantic;
};

// speech_tokenizer "decoder": codes (B, 16, T) -> waveform (B, T * 1920).
class SpeechDecoder : public nn::Module {
public:
  explicit SpeechDecoder(const DecoderConfig &Config);
  mx::array forward(const mx::array &Codes);
  // Decodes in chunks with left context, as the reference does, to bound
  // memory on long outputs.
  mx::array chunkedDecode(const mx::array &Codes, int ChunkSize = 300,
                          int LeftContext = 25);
  int totalUpsample() const { return TotalUpsample; }

private:
  DecoderConfig Config;
  int TotalUpsample;
};

class SpeechTokenizer : public nn::Module {
public:
  explicit SpeechTokenizer(const SpeechTokenizerConfig &Config);
  // Codes: (T, NumQuantizers) for one utterance -> float32 waveform.
  mx::array decode(const mx::array &Codes);
  const SpeechTokenizerConfig &config() const { return Config; }

private:
  SpeechTokenizerConfig Config;
};

} // namespace qwen3_tts
} // namespace WasmEdge::Host::WASINN::MLX
