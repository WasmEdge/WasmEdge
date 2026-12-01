#pragma once

#include "plugin/plugin.h"
#include "wasinntypes.h"
#include <string>

#ifdef WASMEDGE_PLUGIN_WASI_NN_BACKEND_BITNET
#include "wasinn_llama_log.h"
#include "wasinn_tempfile.h"
#include <common.h>
#include <llama.h>
#include <memory>
#include <sampling.h>
#endif

namespace WasmEdge::Host::WASINN {
struct WasiNNEnvironment;
class Graph;
class Context;
} // namespace WasmEdge::Host::WASINN

namespace WasmEdge::Host::WASINN::BitNet {

#ifdef WASMEDGE_PLUGIN_WASI_NN_BACKEND_BITNET

struct LlamaModelDeleter {
  void operator()(llama_model *Ptr) const {
    if (Ptr) {
      llama_free_model(Ptr);
    }
  }
};
struct LlamaContextDeleter {
  void operator()(llama_context *Ptr) const {
    if (Ptr) {
      llama_free(Ptr);
    }
  }
};
struct CommonSamplerDeleter {
  void operator()(common_sampler *Ptr) const {
    if (Ptr) {
      common_sampler_free(Ptr);
    }
  }
};

using LlamaModelPtr = std::unique_ptr<llama_model, LlamaModelDeleter>;
using LlamaContextPtr = std::unique_ptr<llama_context, LlamaContextDeleter>;
using CommonSamplerPtr = std::unique_ptr<common_sampler, CommonSamplerDeleter>;

enum class EmbdNormalizeType : int32_t {
  // From: https://github.com/ggerganov/llama.cpp/blob/master/common/common.h
  None = -1,
  MaxAbsolute = 0,
  Taxicab = 1,
  Euclidean = 2,
  PNorm = 3,
};

struct LocalConfig {
  int64_t NPredict = -1;
  bool StreamStdout = false;
  std::string ReversePrompt;
  EmbdNormalizeType EmbdNormalize = EmbdNormalizeType::Euclidean;
};

struct Graph {
  bool EnableLog = false;
  bool EnableDebugLog = false;
  // This graph's unit in the shared llama log gate.
  LlamaLogToken LlamaLog;
  common_params Params;
  // The file holding a model loaded from the bytes of the guest. Declared
  // before the model, which may keep the file mapped until it is freed.
  TempModelFile TempModel;
  LlamaModelPtr LlamaModel = nullptr;
  LlamaContextPtr LlamaContext = nullptr;
  // Incremented on every model reload; a context whose sampler was built for
  // an older generation must rebuild it before use.
  uint64_t ModelGeneration = 0;
  // Incremented when a context takes the KV cache and the logits of the llama
  // context, and when the llama context is replaced. A started stream whose
  // generation differs must decode its tokens again.
  uint64_t DecodeGeneration = 0;
  LocalConfig Conf;
};

struct Context {
public:
  Context(uint32_t GId, Graph &G) noexcept
      : GraphId(GId), Conf(G.Conf), SamplerParams(G.Params.sparams) {}
  Context(const Context &) = delete;
  Context &operator=(const Context &) = delete;
  ~Context() noexcept {
    llama_batch_free(LlamaBatch);
    llama_batch_free(OutputBatch);
  }

  uint32_t GraphId;
  bool ComputeSingleStarted = false;

  llama_pos NPos = 0;
  std::vector<llama_token> LlamaInputs;
  uint64_t LlamaNInputs = 0;
  std::vector<llama_token> LlamaOutputTokens;
  std::vector<uint8_t> LlamaOutputs;
  CommonSamplerPtr LlamaSampler = nullptr;
  uint64_t SamplerGeneration = 0;
  uint64_t DecodeGeneration = 0;
  int64_t PromptBatchCapacity = 0;
  struct llama_batch LlamaBatch{};
  struct llama_batch OutputBatch{};

  LocalConfig Conf;
  // The sampler settings of this context. The graph keeps the settings of the
  // last metadata, which can come from another context.
  common_sampler_params SamplerParams;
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

Expect<WASINN::ErrNo> getOutputSingle(WASINN::WasiNNEnvironment &Env,
                                      WASINN::Graph &G, WASINN::Context &C,
                                      uint32_t Index, Span<uint8_t> OutBuffer,
                                      uint32_t &BytesWritten) noexcept;

Expect<WASINN::ErrNo> computeSingle(WASINN::WasiNNEnvironment &Env,
                                    WASINN::Graph &G,
                                    WASINN::Context &C) noexcept;

Expect<WASINN::ErrNo> finiSingle(WASINN::WasiNNEnvironment &Env,
                                 WASINN::Graph &G, WASINN::Context &C) noexcept;

} // namespace WasmEdge::Host::WASINN::BitNet
