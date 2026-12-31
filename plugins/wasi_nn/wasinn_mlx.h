// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "wasinntypes.h"

#include "plugin/plugin.h"

#include <cstdint>
#include <memory>
#include <string>

#ifdef WASMEDGE_PLUGIN_WASI_NN_BACKEND_MLX
#include "MLX/mlx/base.h"
#include "MLX/mlx/transformer.h"
#include "MLX/model/llm/transformer.h"
#include "MLX/model/qwen3_tts/qwen3_tts.h"
#include "MLX/prompt/prompt.h"
#include "wasinn_tempfile.h"
#include <model/whisper_transcribe.h>

#include <list>
#include <mlx/mlx.h>
#include <optional>
#include <tokenizers_cpp.h>
#include <variant>
#endif

namespace WasmEdge::Host::WASINN {
struct WasiNNEnvironment;
class Graph;
class Context;
} // namespace WasmEdge::Host::WASINN

namespace WasmEdge::Host::WASINN::MLX {

#ifdef WASMEDGE_PLUGIN_WASI_NN_BACKEND_MLX
struct LLMInput {
  std::string Prompt = {};
};
struct LLMOutput {
  std::string Answer = {};
};
struct VLMInput {
  mx::array Prompt = mx::array({});
  mx::array Pixel = mx::array({});
  mx::array Mask = mx::array({});
};
struct VLMOutput {
  mx::array Answer = mx::array({});
};
struct WhisperInput {
  mx::array Audio = mx::array({});
};
struct AudioOutput {
  // An encoded audio file, such as WAV.
  std::vector<uint8_t> Audio = {};
};
struct Graph {
  // The files holding a model loaded from the bytes of the guest, one for each
  // builder. Declared before the model, which may read them lazily.
  std::list<TempModelFile> TempModels;
  std::string ModelType;
  std::string ModelArch;
  std::unique_ptr<tokenizers::Tokenizer> Tok = nullptr;
  std::shared_ptr<nn::Module> Model;
  double Temp = 0.0;
  bool EnableDebugLog = false;
  bool IsQuantized = false;
  uint64_t MaxToken = 1024;
  uint64_t QBits = 0;
  uint64_t GroupSize = 0;
  // Seeds the sampling of each compute when set.
  std::optional<uint64_t> Seed;
  // Audio outputs are bare 16-bit PCM samples instead of a WAV file.
  bool RawAudio = false;
  BasePrompt Prmopt;
};
struct Context {
  Context(uint32_t Gid, Graph &) noexcept : GraphId(Gid) {}
  uint32_t GraphId;
  std::variant<LLMInput, VLMInput, WhisperInput, qwen3_tts::Request> Inputs;
  // std::monostate: no output, after a failed text-to-speech compute.
  std::variant<LLMOutput, VLMOutput, whisper::TranscribeResult, AudioOutput,
               std::monostate>
      Outputs;
};
#else
struct Graph {};
struct Context {
  Context(uint32_t, Graph &) noexcept {}
};
#endif

struct Environ {};

Expect<WASINN::ErrNo> load(WASINN::WasiNNEnvironment &Env, WASINN::Graph &G,
                           Span<const Span<uint8_t>> Builders,
                           WASINN::Device Device) noexcept;
Expect<WASINN::ErrNo> initExecCtx(WASINN::WasiNNEnvironment &Env,
                                  WASINN::Graph &G,
                                  WASINN::Context &C) noexcept;
Expect<WASINN::ErrNo> setInput(WASINN::WasiNNEnvironment &Env, WASINN::Graph &G,
                               WASINN::Context &C, uint32_t Index,
                               const TensorData &Tensor) noexcept;
Expect<WASINN::ErrNo> getOutput(WASINN::WasiNNEnvironment &Env,
                                WASINN::Graph &G, WASINN::Context &C,
                                uint32_t Index, Span<uint8_t> OutBuffer,
                                uint32_t &BytesWritten) noexcept;
Expect<WASINN::ErrNo> compute(WASINN::WasiNNEnvironment &Env, WASINN::Graph &G,
                              WASINN::Context &C) noexcept;
} // namespace WasmEdge::Host::WASINN::MLX
