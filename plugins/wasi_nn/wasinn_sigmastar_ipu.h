// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors
// SigmaStar IPU backend for WasmEdge WASI-NN (Phase 1 minimal).
// Adapts WASI-NN ABI to sgsmz::Model (sgs_transformers) on D3 (mhera) MI_IPU.
#pragma once

#include "plugin/plugin.h"
#include "wasinntypes.h"

#ifdef WASMEDGE_PLUGIN_WASI_NN_BACKEND_SIGMASTAR_IPU
#include "wasinn_sigmastar_ipu_utils.h"

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <unistd.h>
#include <vector>

// sgs_transformers C++ API
#include "auto_tokenizer.h"
#include "model.h"
#include "streamer.h"
#endif

namespace WasmEdge::Host::WASINN {
struct WasiNNEnvironment;
class Graph;
class Context;
}

namespace WasmEdge::Host::WASINN::SigmaStarIPU {

#ifdef WASMEDGE_PLUGIN_WASI_NN_BACKEND_SIGMASTAR_IPU

// Model-level state, filled into the dispatch-layer WASINN::Graph variant.
struct Graph {
  std::filesystem::path ModelDir;         // unpacked temp model directory
  std::filesystem::path ModelPath;        // model dir (borrowed or owned)
  // SDK reads use this descriptor-bound path (/proc/self/fd/N) instead of the
  // original pathname, so a guest with a writable preopen cannot redirect
  // model/tokenizer reads by replacing the staging directory.
  std::string ModelFdPath;
  int StagingFd = -1;                     // pinned directory descriptor
  bool StagingSealed = false;             // owned staging made 0500/0400
  std::unique_ptr<sgsmz::Model> Model;    // from_pretrained() result
  int MaxNewTokens = 32;                  // graph-level default
  bool UseChatTemplate = true;            // graph-level load-time default

  // Phase 4 text-input path: lazy-created tokenizer (only when a text tensor
  // or textual output is used), so token-id-only callers pay no cost.
  std::unique_ptr<sgsmz::AutoTokenizer> Tokenizer;

  // Defined inline so every translation unit that instantiates the
  // WASINN::Graph variant (notably wasiNNTests) can destroy the payload
  // without an out-of-line symbol from the plugin library. The SDK setup
  // helper supplies the headers and libraries needed by ~sgsmz::Model.
  ~Graph() noexcept {
    if (StagingFd >= 0) {
      ::close(StagingFd);
      StagingFd = -1;
    }
    if (!ModelDir.empty()) {
      std::error_code EC;
      if (StagingSealed) {
        SigmaStarIPUDetail::restoreTreeWritable(ModelDir);
        StagingSealed = false;
      }
      std::filesystem::remove_all(ModelDir, EC);
    }
  }
};

// BaseStreamer that collects generated tokens into a vector.
// sgs Model::generate() calls put(input_ids,false) once for the prompt, then
// put({token},false) per generated token, then end(). We skip the prompt batch
// (first put) so the collector holds only generated tokens.
class TokenCollector final : public sgsmz::BaseStreamer {
public:
  using Clock = std::chrono::steady_clock;

  // Phase 3 perf: start timing just before generate() is called.
  void start() noexcept {
    Start_ = Clock::now();
    FirstToken_ = Clock::time_point{};
    End_ = Clock::time_point{};
    Generated_.clear();
    SkippedPrompt_ = false;
  }

  void put(const std::vector<int> &Ids, bool IsEnd) override {
    (void)IsEnd;
    if (SkippedPrompt_) {
      if (FirstToken_ == Clock::time_point{})
        FirstToken_ = Clock::now();  // first generated token -> TTFT
      Generated_.insert(Generated_.end(), Ids.begin(), Ids.end());
    } else {
      SkippedPrompt_ = true; // first put is the prompt; ignore it
    }
  }
  void end() override { End_ = Clock::now(); }
  const std::vector<int> &generated() const noexcept { return Generated_; }
  void clear() noexcept { Generated_.clear(); SkippedPrompt_ = false; }

  // Milliseconds from start() to first generated token / end().
  double ttftMs() const noexcept {
    return FirstToken_ == Clock::time_point{}
        ? 0.0
        : std::chrono::duration<double, std::milli>(FirstToken_ - Start_).count();
  }
  double totalMs() const noexcept {
    return End_ == Clock::time_point{}
        ? 0.0
        : std::chrono::duration<double, std::milli>(End_ - Start_).count();
  }

private:
  bool SkippedPrompt_ = false;
  std::vector<int> Generated_;
  Clock::time_point Start_{};
  Clock::time_point FirstToken_{};
  Clock::time_point End_{};
};

// Per-inference state, filled into the dispatch-layer WASINN::Context variant.
struct Context {
  Context(uint32_t, Graph &) noexcept {}  // dispatch-layer emplace signature
  std::vector<int> InputIds;              // setInput: I32 token ids
  std::vector<int> OutputIds;             // compute: generated token ids
  bool HasInput = false;
  bool HasOutput = false;
  bool InputIsText = false;               // setInput used U8 text tensor
  bool UseChatTemplate = true;            // effective setting for this context
  int MaxNewTokens = 32;                  // per-context generation limit
  // Raw UTF-8 prompt is retained after tokenization so a later chat-template
  // change invalidates InputIds and retokenizes from the original text.
  SigmaStarIPUDetail::TextPromptState Prompt;

  // Phase 2 single-token streaming state.
  bool ComputeSingleStarted = false;      // compute_single has begun
  size_t NextTokenIndex = 0;              // next token to emit via get_output_single

  // U8 text-mode streaming: decode each token once and accumulate the decoded
  // prefix incrementally, emitting only newly completed UTF-8 bytes. This is
  // O(total bytes) rather than O(N^2) full-prefix decode calls.
  size_t StreamTextBytesEmitted = 0;      // bytes of decoded prefix already returned
  size_t StreamDecodedThrough = 0;        // token count in StreamDecodedPrefix
  std::string StreamDecodedPrefix;        // decode of tokens [0 .. Through-1]
  size_t StreamTextFragmentIndex = 0;     // token index the cached fragment belongs to
  std::string StreamTextFragment;         // cached fragment for repeatable reads
  bool StreamTextFragmentValid = false;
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
                                  WASINN::Graph &G, WASINN::Context &C) noexcept;
Expect<WASINN::ErrNo> setInput(WASINN::WasiNNEnvironment &Env, WASINN::Graph &G,
                               WASINN::Context &C, uint32_t Index,
                               const TensorData &Tensor) noexcept;
Expect<WASINN::ErrNo> getOutput(WASINN::WasiNNEnvironment &Env, WASINN::Graph &G,
                                WASINN::Context &C, uint32_t Index,
                                Span<uint8_t> OutBuffer,
                                uint32_t &BytesWritten) noexcept;
Expect<WASINN::ErrNo> compute(WASINN::WasiNNEnvironment &Env, WASINN::Graph &G,
                              WASINN::Context &C) noexcept;

// Phase 2 streaming (ABI-compatible). Note: sgs Model::generate() is a
// one-shot blocking call; these functions stage all tokens on first
// compute_single and emit them one by one via get_output_single.
Expect<WASINN::ErrNo> computeSingle(WASINN::WasiNNEnvironment &Env,
                                    WASINN::Graph &G,
                                    WASINN::Context &C) noexcept;
Expect<WASINN::ErrNo> getOutputSingle(WASINN::WasiNNEnvironment &Env,
                                      WASINN::Graph &G, WASINN::Context &C,
                                      uint32_t Index, WasmEdge::Span<uint8_t> OutBuffer,
                                      uint32_t &BytesWritten) noexcept;
Expect<WASINN::ErrNo> finiSingle(WASINN::WasiNNEnvironment &Env,
                                 WASINN::Graph &G,
                                 WASINN::Context &C) noexcept;

} // namespace WasmEdge::Host::WASINN::SigmaStarIPU
