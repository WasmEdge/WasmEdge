// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "model/qwen3_tts/qwen3_tts.h"
#include "model/qwen3_tts/tokenizer.h"
#include "model/utils.h"
#include "simdjson.h"
#include "spdlog/spdlog.h"
#include <algorithm>
#include <cctype>
#include <limits>
#include <mlx/ops.h>
#include <mlx/random.h>
#include <optional>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>

namespace WasmEdge::Host::WASINN::MLX {

namespace qwen3_tts {
namespace {

using WeightMap = std::unordered_map<std::string, mx::array>;

std::string toLower(std::string S) {
  std::transform(S.begin(), S.end(), S.begin(),
                 [](unsigned char C) { return std::tolower(C); });
  return S;
}

void collectTransposeConvKeys(const nn::Module &M, const std::string &Prefix,
                              std::unordered_set<std::string> &Keys) {
  for (const auto &[Name, Sub] : M.Submodules) {
    const std::string Path = Prefix + Name;
    if (dynamic_cast<const CausalTransposeConv1d *>(Sub.get())) {
      Keys.insert(Path + ".conv.weight");
    }
    collectTransposeConvKeys(*Sub, Path + ".", Keys);
  }
}

// Copies every parameter of M from Weights. PyTorch conv weights
// (out, in, k) and transposed-conv weights (in, out, k) are converted to the
// MLX layout (out, k, in); weights already in MLX layout are used as is.
// Unused entries in Weights are ignored.
bool loadInto(nn::Module &M, const WeightMap &Weights,
              const std::string &What) {
  std::unordered_set<std::string> TransposeConv;
  collectTransposeConvKeys(M, "", TransposeConv);
  bool Ok = true;
  for (const auto &[Key, Param] : M.getWeigts("")) {
    auto It = Weights.find(Key);
    if (It == Weights.end()) {
      spdlog::error(
          "[WASI-NN] MLX backend: qwen3_tts: {} is missing weight {}"sv, What,
          Key);
      Ok = false;
      continue;
    }
    mx::array W = It->second;
    if (W.shape() != Param.shape() && W.ndim() == 3) {
      W = TransposeConv.count(Key) ? mx::transpose(W, {1, 2, 0})
                                   : mx::transpose(W, {0, 2, 1});
    }
    if (W.shape() != Param.shape()) {
      spdlog::error(
          "[WASI-NN] MLX backend: qwen3_tts: {} weight {} has shape {}, expected {}"sv,
          What, Key, toString(W.shape()), toString(Param.shape()));
      Ok = false;
      continue;
    }
    M.apply(Key, W);
  }
  return Ok;
}

// Decoder codebooks are stored as running sums; the embedding is
// embedding_sum / cluster_usage.
WeightMap prepareSpeechTokenizerWeights(const WeightMap &Raw) {
  WeightMap Out;
  const std::string Usage = "._codebook.cluster_usage";
  const std::string Sum = "._codebook.embedding_sum";
  for (const auto &[Key, Value] : Raw) {
    if (!endsWith(Key, Sum)) {
      if (!endsWith(Key, Usage)) {
        Out.insert({Key, Value});
      }
      continue;
    }
    const std::string Base = Key.substr(0, Key.size() - Sum.size());
    auto UsageIt = Raw.find(Base + Usage);
    if (UsageIt == Raw.end()) {
      continue;
    }
    mx::array Count = mx::maximum(UsageIt->second, mx::array(1e-5f));
    Out.insert(
        {Base + ".codebook.embed.weight", Value / mx::expand_dims(Count, 1)});
  }
  return Out;
}

// Cross-field checks for values that are used as indices or loop bounds.
// Returns a description of the first problem found.
std::optional<std::string> checkConfig(const ModelConfig &M,
                                       const SpeechTokenizerConfig &T) {
  const TalkerConfig &C = M.Talker;
  const DecoderConfig &D = T.Decoder;
  auto InRange = [](int Id, int Size) { return Id >= 0 && Id < Size; };
  if (C.VocabSize <= 1024 || C.VocabSize - 1024 > D.CodebookSize) {
    return "talker vocab_size " + std::to_string(C.VocabSize) +
           " does not hold 1024 control ids after the codebook";
  }
  if (C.CodePredictor.VocabSize > D.CodebookSize) {
    return "code predictor vocab_size exceeds the decoder codebook size";
  }
  if (C.NumCodeGroups != D.NumQuantizers ||
      C.CodePredictor.NumCodeGroups != C.NumCodeGroups) {
    return "num_code_groups does not match the decoder num_quantizers";
  }
  if (!InRange(C.CodecEosTokenId, C.VocabSize) ||
      C.CodecEosTokenId < C.VocabSize - 1024) {
    return "codec_eos_token_id is outside the control id range";
  }
  for (int Id : {C.CodecThinkId, C.CodecNothinkId, C.CodecThinkBosId,
                 C.CodecThinkEosId, C.CodecPadId, C.CodecBosId}) {
    if (!InRange(Id, C.VocabSize)) {
      return "codec control id " + std::to_string(Id) + " is out of range";
    }
  }
  for (const auto *Ids : {&C.SpkId, &C.CodecLanguageId}) {
    for (const auto &[Name, Id] : *Ids) {
      if (!InRange(Id, C.VocabSize)) {
        return "id of \"" + Name + "\" is out of range";
      }
    }
  }
  for (int Id : {M.ImStartTokenId, M.ImEndTokenId, M.TtsPadTokenId,
                 M.TtsBosTokenId, M.TtsEosTokenId}) {
    if (!InRange(Id, C.TextVocabSize)) {
      return "text token id " + std::to_string(Id) + " is out of range";
    }
  }
  if (T.OutputSampleRate <= 0) {
    return "output_sample_rate must be positive";
  }
  // Each frame decodes to decode_upsample_rate samples, the product of the
  // upsampling factors of the decoder.
  int64_t Upsample = 1;
  for (const auto *Factors : {&D.UpsampleRates, &D.UpsamplingRatios}) {
    for (int Factor : *Factors) {
      if (Factor <= 0 || Upsample * Factor > T.DecodeUpsampleRate) {
        return "the upsampling factors do not multiply to "
               "decode_upsample_rate";
      }
      Upsample *= Factor;
    }
  }
  if (Upsample != T.DecodeUpsampleRate) {
    return "the upsampling factors do not multiply to decode_upsample_rate";
  }
  return std::nullopt;
}

// Returns (1, 1) int32 token ids sampled from Logits (1, V).
mx::array sampleToken(mx::array Logits, const SamplingOptions &Opt,
                      const std::vector<int> *History) {
  const int V = Logits.shape(-1);
  if (History && !History->empty() && Opt.RepetitionPenalty != 1.0f) {
    const size_t Start = History->size() > 64 ? History->size() - 64 : 0;
    std::set<int> Unique(History->begin() + Start, History->end());
    std::vector<int> Ids;
    for (int Id : Unique) {
      if (Id < V) {
        Ids.push_back(Id);
      }
    }
    if (!Ids.empty()) {
      mx::array Idx(Ids.data(), {1, static_cast<int>(Ids.size())}, mx::int32);
      mx::array Sel = mx::take_along_axis(Logits, Idx, -1);
      mx::array P = mx::array(Opt.RepetitionPenalty, Logits.dtype());
      Sel = mx::where(mx::less(Sel, mx::array(0.0f, Logits.dtype())), Sel * P,
                      Sel / P);
      Logits = mx::put_along_axis(Logits, Idx, Sel, -1);
    }
  }
  if (Opt.Temperature <= 0.0f) {
    return mx::astype(mx::argmax(Logits, -1, true), mx::int32);
  }
  Logits = Logits / mx::array(Opt.Temperature, Logits.dtype());
  const mx::array NegInf(-std::numeric_limits<float>::infinity(),
                         Logits.dtype());
  if (Opt.TopK > 0 && Opt.TopK < V) {
    mx::array Kth = mx::min(mx::topk(Logits, Opt.TopK, -1), -1, true);
    Logits = mx::where(mx::less(Logits, Kth), NegInf, Logits);
  }
  if (Opt.TopP > 0.0f && Opt.TopP < 1.0f) {
    // Ascending order, so the most likely token is the last column. It is
    // always kept: otherwise a tiny TopP (or bf16 rounding of the cumulative
    // sum) can mask every token, and categorical() over all -inf would pick
    // any id, including suppressed ones. The sum is taken in float32.
    mx::array Order = mx::argsort(Logits, -1);
    mx::array Sorted = mx::take_along_axis(Logits, Order, -1);
    mx::array Cum =
        mx::cumsum(mx::softmax(mx::astype(Sorted, mx::float32), -1, true), -1);
    mx::array Keep =
        mx::logical_or(mx::greater(Cum, mx::array(1.0f - Opt.TopP)),
                       mx::equal(mx::arange(V), mx::array(V - 1)));
    Sorted = mx::where(Keep, Sorted, NegInf);
    Logits = mx::put_along_axis(Logits, Order, Sorted, -1);
  }
  return mx::reshape(mx::astype(mx::random::categorical(Logits, -1), mx::int32),
                     {1, 1});
}

mx::array lastPosition(const mx::array &X) {
  const int L = X.shape(1);
  return mx::squeeze(mx::slice(X, {0, L - 1, 0}, {X.shape(0), L, X.shape(2)}),
                     1);
}

mx::array tokenArray(const std::vector<int> &Ids) {
  return mx::array(Ids.data(), {1, static_cast<int>(Ids.size())}, mx::int32);
}

} // namespace

std::shared_ptr<Qwen3TTS> Qwen3TTS::create(
    const ModelConfig &Config, const SpeechTokenizerConfig &TokenizerConfig,
    const GenerationConfig &Generation, WeightMap Weights,
    std::unique_ptr<tokenizers::Tokenizer> TextTokenizer) noexcept {
  // Module construction and weight conversion can throw (e.g. on
  // inconsistent shapes); the contract is a nullptr on failure.
  try {
    return build(Config, TokenizerConfig, Generation, std::move(Weights),
                 std::move(TextTokenizer));
  } catch (const std::exception &E) {
    spdlog::error("[WASI-NN] MLX backend: qwen3_tts: failed to load: {}"sv,
                  E.what());
    return nullptr;
  }
}

std::shared_ptr<Qwen3TTS>
Qwen3TTS::build(const ModelConfig &Config,
                const SpeechTokenizerConfig &TokenizerConfig,
                const GenerationConfig &Generation, WeightMap Weights,
                std::unique_ptr<tokenizers::Tokenizer> TextTokenizer) {
  if (Config.TtsModelType != "custom_voice") {
    spdlog::error("[WASI-NN] MLX backend: qwen3_tts: only CustomVoice "
                  "checkpoints are supported, got tts_model_type \"{}\""sv,
                  Config.TtsModelType);
    return nullptr;
  }
  if (auto Error = checkConfig(Config, TokenizerConfig)) {
    spdlog::error("[WASI-NN] MLX backend: qwen3_tts: invalid config: {}"sv,
                  *Error);
    return nullptr;
  }
  if (!TextTokenizer) {
    spdlog::error("[WASI-NN] MLX backend: qwen3_tts: no text tokenizer"sv);
    return nullptr;
  }
  // The prompt template is tokenized as text, so the tokenizer must give its
  // role markers the ids the model was trained with.
  for (const auto &[Token, Id] :
       {std::pair<const char *, int>{"<|im_start|>", Config.ImStartTokenId},
        std::pair<const char *, int>{"<|im_end|>", Config.ImEndTokenId}}) {
    if (TextTokenizer->TokenToId(Token) != Id) {
      spdlog::error("[WASI-NN] MLX backend: qwen3_tts: the tokenizer gives "
                    "{} the id {}, but the model expects {}"sv,
                    Token, TextTokenizer->TokenToId(Token), Id);
      return nullptr;
    }
  }
  auto Model = std::shared_ptr<Qwen3TTS>(new Qwen3TTS());
  Model->Config = Config;
  Model->Defaults = {Generation.Temperature, Generation.TopK, Generation.TopP,
                     Generation.RepetitionPenalty, Generation.MaxNewTokens};

  // The talker checkpoint prefixes its keys with "talker."; the speech
  // tokenizer checkpoint holds the "decoder." (and unused "encoder.") keys.
  WeightMap TalkerWeights;
  WeightMap TokenizerWeights;
  for (auto &[Key, Value] : Weights) {
    if (startsWith(Key, "talker.")) {
      TalkerWeights.insert({Key.substr(7), Value});
    } else {
      TokenizerWeights.insert({Key, Value});
    }
  }
  Weights.clear();

  Model->TalkerModule = std::make_shared<Talker>(Config.Talker);
  if (!loadInto(*Model->TalkerModule, TalkerWeights, "talker")) {
    return nullptr;
  }
  Model->Tokenizer = std::make_shared<SpeechTokenizer>(TokenizerConfig);
  if (!loadInto(*Model->Tokenizer,
                prepareSpeechTokenizerWeights(TokenizerWeights),
                "speech tokenizer")) {
    return nullptr;
  }
  Model->TextTokenizer = std::move(TextTokenizer);
  // Registered after loading: registration renames the submodules, which
  // would prefix their own weight keys.
  Model->registerModule("talker", Model->TalkerModule);
  Model->registerModule("speech_tokenizer", Model->Tokenizer);
  return Model;
}

std::vector<std::string> Qwen3TTS::speakers() const {
  std::vector<std::string> Names;
  for (const auto &[Name, _] : Config.Talker.SpkId) {
    Names.push_back(Name);
  }
  return Names;
}

std::vector<std::string> Qwen3TTS::languages() const {
  std::vector<std::string> Names = {"auto"};
  for (const auto &[Name, _] : Config.Talker.CodecLanguageId) {
    if (Name.find("dialect") == std::string::npos) {
      Names.push_back(Name);
    }
  }
  return Names;
}

std::vector<int> Qwen3TTS::encodeText(const std::string &Text) const {
  auto Ids = TextTokenizer->Encode(Text);
  return {Ids.begin(), Ids.end()};
}

std::optional<mx::array> Qwen3TTS::buildPrompt(const std::string &Text,
                                               const std::string &Speaker,
                                               const std::string &Language,
                                               const std::string &Instruct) {
  const TalkerConfig &C = Config.Talker;
  auto TalkerModel = TalkerModule->model();
  auto Slice = [](const mx::array &X, int Start, int End) {
    return mx::slice(X, {0, Start, 0}, {X.shape(0), End, X.shape(2)});
  };

  const std::string SpeakerKey = toLower(Speaker);
  auto Spk = C.SpkId.find(SpeakerKey);
  if (Spk == C.SpkId.end()) {
    spdlog::error("[WASI-NN] MLX backend: qwen3_tts: unknown speaker \"{}\""sv,
                  Speaker);
    return std::nullopt;
  }

  const std::string LanguageKey = toLower(Language);
  std::optional<int> LanguageId;
  if (LanguageKey != "auto") {
    auto It = C.CodecLanguageId.find(LanguageKey);
    if (It == C.CodecLanguageId.end()) {
      spdlog::error(
          "[WASI-NN] MLX backend: qwen3_tts: unknown language \"{}\""sv,
          Language);
      return std::nullopt;
    }
    LanguageId = It->second;
  }
  // Dialect speakers use their dialect for Chinese and auto.
  auto Dialect = C.SpkIsDialect.find(SpeakerKey);
  if ((LanguageKey == "chinese" || LanguageKey == "auto") &&
      Dialect != C.SpkIsDialect.end()) {
    auto It = C.CodecLanguageId.find(Dialect->second);
    if (It != C.CodecLanguageId.end()) {
      LanguageId = It->second;
    }
  }

  std::vector<int> Ids = encodeText("<|im_start|>assistant\n" + Text +
                                    "<|im_end|>\n<|im_start|>assistant\n");
  const int N = static_cast<int>(Ids.size());
  // 3 role tokens and 5 trailing template tokens surround the text.
  if (N < 8) {
    spdlog::error(
        "[WASI-NN] MLX backend: qwen3_tts: unexpected prompt tokenization"sv);
    return std::nullopt;
  }
  mx::array TextEmbed = TalkerModule->embedText(tokenArray(Ids));
  mx::array TtsEmbed = TalkerModule->embedText(tokenArray(
      {Config.TtsBosTokenId, Config.TtsEosTokenId, Config.TtsPadTokenId}));
  mx::array TtsBos = Slice(TtsEmbed, 0, 1);
  mx::array TtsEos = Slice(TtsEmbed, 1, 2);
  mx::array TtsPad = Slice(TtsEmbed, 2, 3);

  std::vector<int> Prefill;
  if (LanguageId) {
    Prefill = {C.CodecThinkId, C.CodecThinkBosId, *LanguageId,
               C.CodecThinkEosId};
  } else {
    Prefill = {C.CodecNothinkId, C.CodecThinkBosId, C.CodecThinkEosId};
  }
  Prefill.push_back(Spk->second);
  mx::array CodecSuffix =
      TalkerModel->embedCodec(tokenArray({C.CodecPadId, C.CodecBosId}));
  mx::array CodecEmbed = mx::concatenate(
      {TalkerModel->embedCodec(tokenArray(Prefill)), CodecSuffix}, 1);

  // Text side: tts_pad for each codec prefix position, then tts_bos, summed
  // with the codec prefix shifted by one.
  const int CodecLen = CodecEmbed.shape(1);
  const int Hidden = TtsPad.shape(2);
  mx::array Combined = mx::concatenate(
      {mx::broadcast_to(TtsPad, {1, CodecLen - 2, Hidden}), TtsBos}, 1);
  Combined = Combined + Slice(CodecEmbed, 0, CodecLen - 1);

  std::vector<mx::array> Parts;
  if (!Instruct.empty()) {
    if (Config.TtsModelSize == "0b6") {
      spdlog::warn(
          "[WASI-NN] MLX backend: qwen3_tts: the 0.6B model ignores instructions"sv);
    } else {
      Parts.push_back(TalkerModule->embedText(tokenArray(
          encodeText("<|im_start|>user\n" + Instruct + "<|im_end|>\n"))));
    }
  }
  Parts.push_back(Slice(TextEmbed, 0, 3));
  Parts.push_back(Combined);
  // The whole text is prefilled; generation then feeds tts_pad.
  mx::array FullText = mx::concatenate({Slice(TextEmbed, 3, N - 5), TtsEos}, 1);
  Parts.push_back(FullText + Slice(CodecSuffix, 0, 1));
  Parts.push_back(TtsPad + Slice(CodecSuffix, 1, 2));
  return mx::concatenate(Parts, 1);
}

mx::array
Qwen3TTS::generateCodes(const std::string &Text, const std::string &Speaker,
                        const std::string &Language,
                        const std::string &Instruct,
                        const std::optional<SamplingOptions> &Options) {
  const SamplingOptions Opt = Options.value_or(Defaults);
  auto Prompt = buildPrompt(Text, Speaker, Language, Instruct);
  if (!Prompt) {
    return mx::array({});
  }
  const TalkerConfig &C = Config.Talker;
  auto TalkerModel = TalkerModule->model();
  auto Predictor = TalkerModule->codePredictor();

  // Codebook 0 may only be an audio code (< vocab - 1024) or EOS, and EOS
  // only after MinFrames frames, as min_new_tokens of the reference
  // implementation.
  constexpr int MinFrames = 2;
  std::vector<float> Suppress(C.VocabSize, 0.0f);
  for (int I = C.VocabSize - 1024; I < C.VocabSize; ++I) {
    Suppress[I] = -std::numeric_limits<float>::infinity();
  }
  const mx::array EarlyMask(Suppress.data(), {1, C.VocabSize});
  Suppress[C.CodecEosTokenId] = 0.0f;
  const mx::array SuppressMask(Suppress.data(), {1, C.VocabSize});
  const mx::array TtsPad =
      TalkerModule->embedText(tokenArray({Config.TtsPadTokenId}));

  CacheList Cache = TalkerModule->model()->makeCache();
  std::vector<int> History;
  std::vector<mx::array> Frames;
  mx::array Input = *Prompt;
  for (int Step = 0; Step < Opt.MaxNewTokens; ++Step) {
    auto [Logits, Hidden] = TalkerModule->forward(Input, Cache);
    const mx::array &Mask = Step < MinFrames ? EarlyMask : SuppressMask;
    mx::array First = sampleToken(
        lastPosition(Logits) + mx::astype(Mask, Logits.dtype()), Opt, &History);
    mx::eval(First);
    const int FirstId = First.item<int>();
    if (FirstId == C.CodecEosTokenId) {
      break;
    }
    History.push_back(FirstId);

    std::vector<mx::array> Codes = {First};
    CacheList PredictorCache = Predictor->makeCache();
    mx::array FirstEmbed = TalkerModel->embedCodec(First);
    mx::array NextEmbed = FirstEmbed;
    mx::array CodeInput = mx::concatenate(
        {mx::expand_dims(lastPosition(Hidden), 1), FirstEmbed}, 1);
    for (int G = 0; G < C.NumCodeGroups - 1; ++G) {
      if (G > 0) {
        CodeInput = Predictor->model()->embedCodec(G - 1, Codes.back());
      }
      mx::array CodeLogits = Predictor->forward(CodeInput, PredictorCache, G);
      Codes.push_back(sampleToken(lastPosition(CodeLogits), Opt, nullptr));
      NextEmbed = NextEmbed + Predictor->model()->embedCodec(G, Codes.back());
    }
    Input = TtsPad + NextEmbed;
    Frames.push_back(mx::concatenate(Codes, 1));
    mx::eval(Input, Frames.back());
  }
  if (Frames.empty()) {
    return mx::zeros({0, C.NumCodeGroups}, mx::int32);
  }
  return mx::concatenate(Frames, 0);
}

mx::array Qwen3TTS::decode(const mx::array &Codes) {
  if (Codes.size() == 0) {
    return mx::zeros({0}, mx::float32);
  }
  try {
    return Tokenizer->decode(Codes);
  } catch (const std::invalid_argument &E) {
    spdlog::error("[WASI-NN] MLX backend: qwen3_tts: {}"sv, E.what());
    return mx::array({});
  }
}

bool Qwen3TTS::setDefaultVoice(Voice Default) {
  const TalkerConfig &C = Config.Talker;
  if (C.SpkId.find(toLower(Default.Speaker)) == C.SpkId.end()) {
    spdlog::error("[WASI-NN] MLX backend: qwen3_tts: unknown speaker \"{}\""sv,
                  Default.Speaker);
    return false;
  }
  if (toLower(Default.Language) != "auto" &&
      C.CodecLanguageId.find(toLower(Default.Language)) ==
          C.CodecLanguageId.end()) {
    spdlog::error("[WASI-NN] MLX backend: qwen3_tts: unknown language \"{}\""sv,
                  Default.Language);
    return false;
  }
  DefaultVoice = std::move(Default);
  return true;
}

mx::array Qwen3TTS::synthesize(const Request &Req) {
  return generate(Req.Text, Req.Speaker.value_or(DefaultVoice.Speaker),
                  Req.Language.value_or(DefaultVoice.Language),
                  Req.Instruct.value_or(DefaultVoice.Instruct));
}

mx::array Qwen3TTS::generate(const std::string &Text,
                             const std::string &Speaker,
                             const std::string &Language,
                             const std::string &Instruct,
                             const std::optional<SamplingOptions> &Options) {
  return decode(generateCodes(Text, Speaker, Language, Instruct, Options));
}

} // namespace qwen3_tts
} // namespace WasmEdge::Host::WASINN::MLX
