// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "model/qwen3_tts/config.h"

#include <cmath>
#include <limits>
#include <stdexcept>

namespace WasmEdge::Host::WASINN::MLX {

namespace qwen3_tts {
namespace {

// A key that is absent or null keeps its default. A present value of the
// wrong type, or one that does not fit the field, is an error: a silent
// default could change the voice or the playback rate.
[[noreturn]] void badField(const char *Key, const char *Expected) {
  throw std::invalid_argument(std::string("config field \"") + Key +
                              "\" must be " + Expected);
}

std::optional<simdjson::dom::element> field(const simdjson::dom::object &Obj,
                                            const char *Key) {
  auto R = Obj[Key];
  if (R.error() || R.value().is_null()) {
    return std::nullopt;
  }
  return R.value();
}

int toInt(simdjson::dom::element V, const char *Key) {
  auto R = V.get_int64();
  if (R.error() || R.value() < std::numeric_limits<int>::min() ||
      R.value() > std::numeric_limits<int>::max()) {
    badField(Key, "a 32-bit integer");
  }
  return static_cast<int>(R.value());
}

void readInt(const simdjson::dom::object &Obj, const char *Key, int &Out) {
  if (auto V = field(Obj, Key)) {
    Out = toInt(*V, Key);
  }
}

void readFloat(const simdjson::dom::object &Obj, const char *Key, float &Out) {
  if (auto V = field(Obj, Key)) {
    // JSON numbers such as 1000000 parse as integers.
    double D;
    if (auto R = V->get_double(); !R.error()) {
      D = R.value();
    } else if (auto I = V->get_int64(); !I.error()) {
      D = static_cast<double>(I.value());
    } else {
      badField(Key, "a number");
    }
    if (!(std::fabs(D) <= std::numeric_limits<float>::max())) {
      badField(Key, "a finite 32-bit float");
    }
    Out = static_cast<float>(D);
  }
}

void readBool(const simdjson::dom::object &Obj, const char *Key, bool &Out) {
  if (auto V = field(Obj, Key)) {
    auto R = V->get_bool();
    if (R.error()) {
      badField(Key, "a boolean");
    }
    Out = R.value();
  }
}

void readString(const simdjson::dom::object &Obj, const char *Key,
                std::string &Out) {
  if (auto V = field(Obj, Key)) {
    auto R = V->get_string();
    if (R.error()) {
      badField(Key, "a string");
    }
    Out = std::string(R.value());
  }
}

std::optional<simdjson::dom::object>
readObject(const simdjson::dom::object &Obj, const char *Key) {
  if (auto V = field(Obj, Key)) {
    auto R = V->get_object();
    if (R.error()) {
      badField(Key, "an object");
    }
    return R.value();
  }
  return std::nullopt;
}

void readIntList(const simdjson::dom::object &Obj, const char *Key,
                 std::vector<int> &Out) {
  if (auto V = field(Obj, Key)) {
    auto R = V->get_array();
    if (R.error()) {
      badField(Key, "an array of integers");
    }
    Out.clear();
    for (auto E : R.value()) {
      Out.push_back(toInt(E, Key));
    }
  }
}

void readIntMap(const simdjson::dom::object &Obj, const char *Key,
                std::map<std::string, int> &Out) {
  if (auto M = readObject(Obj, Key)) {
    for (auto Field : *M) {
      Out[std::string(Field.key)] = toInt(Field.value, Key);
    }
  }
}

} // namespace

CodePredictorConfig
CodePredictorConfig::fromDict(const simdjson::dom::object &Obj) {
  CodePredictorConfig C;
  readInt(Obj, "vocab_size", C.VocabSize);
  readInt(Obj, "hidden_size", C.HiddenSize);
  readInt(Obj, "intermediate_size", C.IntermediateSize);
  readInt(Obj, "num_hidden_layers", C.NumHiddenLayers);
  readInt(Obj, "num_attention_heads", C.NumAttentionHeads);
  readInt(Obj, "num_key_value_heads", C.NumKeyValueHeads);
  readInt(Obj, "head_dim", C.HeadDim);
  readFloat(Obj, "rms_norm_eps", C.RmsNormEps);
  readFloat(Obj, "rope_theta", C.RopeTheta);
  readBool(Obj, "attention_bias", C.AttentionBias);
  readInt(Obj, "num_code_groups", C.NumCodeGroups);
  return C;
}

TalkerConfig TalkerConfig::fromDict(const simdjson::dom::object &Obj) {
  TalkerConfig C;
  if (auto CP = readObject(Obj, "code_predictor_config")) {
    C.CodePredictor = CodePredictorConfig::fromDict(*CP);
  }
  readInt(Obj, "vocab_size", C.VocabSize);
  readInt(Obj, "hidden_size", C.HiddenSize);
  readInt(Obj, "intermediate_size", C.IntermediateSize);
  readInt(Obj, "num_hidden_layers", C.NumHiddenLayers);
  readInt(Obj, "num_attention_heads", C.NumAttentionHeads);
  readInt(Obj, "num_key_value_heads", C.NumKeyValueHeads);
  readInt(Obj, "head_dim", C.HeadDim);
  readFloat(Obj, "rms_norm_eps", C.RmsNormEps);
  readFloat(Obj, "rope_theta", C.RopeTheta);
  if (auto Rope = readObject(Obj, "rope_scaling")) {
    readIntList(*Rope, "mrope_section", C.MropeSection);
  }
  readBool(Obj, "attention_bias", C.AttentionBias);
  readInt(Obj, "num_code_groups", C.NumCodeGroups);
  readInt(Obj, "text_hidden_size", C.TextHiddenSize);
  readInt(Obj, "text_vocab_size", C.TextVocabSize);
  readInt(Obj, "codec_eos_token_id", C.CodecEosTokenId);
  readInt(Obj, "codec_think_id", C.CodecThinkId);
  readInt(Obj, "codec_nothink_id", C.CodecNothinkId);
  readInt(Obj, "codec_think_bos_id", C.CodecThinkBosId);
  readInt(Obj, "codec_think_eos_id", C.CodecThinkEosId);
  readInt(Obj, "codec_pad_id", C.CodecPadId);
  readInt(Obj, "codec_bos_id", C.CodecBosId);
  readIntMap(Obj, "codec_language_id", C.CodecLanguageId);
  readIntMap(Obj, "spk_id", C.SpkId);
  // A speaker maps to its dialect name, or to false.
  if (auto Dialect = readObject(Obj, "spk_is_dialect")) {
    for (auto Field : *Dialect) {
      if (auto S = Field.value.get_string(); !S.error()) {
        C.SpkIsDialect[std::string(Field.key)] = std::string(S.value());
      } else if (auto B = Field.value.get_bool(); B.error() || B.value()) {
        badField("spk_is_dialect", "an object of strings or false");
      }
    }
  }
  return C;
}

DecoderConfig DecoderConfig::fromDict(const simdjson::dom::object &Obj) {
  DecoderConfig C;
  readBool(Obj, "attention_bias", C.AttentionBias);
  readInt(Obj, "latent_dim", C.LatentDim);
  readInt(Obj, "codebook_dim", C.CodebookDim);
  readInt(Obj, "codebook_size", C.CodebookSize);
  readInt(Obj, "decoder_dim", C.DecoderDim);
  readInt(Obj, "hidden_size", C.HiddenSize);
  readInt(Obj, "intermediate_size", C.IntermediateSize);
  readFloat(Obj, "layer_scale_initial_scale", C.LayerScaleInitialScale);
  readInt(Obj, "head_dim", C.HeadDim);
  readInt(Obj, "num_attention_heads", C.NumAttentionHeads);
  readInt(Obj, "num_hidden_layers", C.NumHiddenLayers);
  readInt(Obj, "num_key_value_heads", C.NumKeyValueHeads);
  readInt(Obj, "num_quantizers", C.NumQuantizers);
  readInt(Obj, "num_semantic_quantizers", C.NumSemanticQuantizers);
  readFloat(Obj, "rms_norm_eps", C.RmsNormEps);
  readFloat(Obj, "rope_theta", C.RopeTheta);
  readInt(Obj, "sliding_window", C.SlidingWindow);
  readIntList(Obj, "upsample_rates", C.UpsampleRates);
  readIntList(Obj, "upsampling_ratios", C.UpsamplingRatios);
  return C;
}

SpeechTokenizerConfig
SpeechTokenizerConfig::fromDict(const simdjson::dom::object &Obj) {
  SpeechTokenizerConfig C;
  if (auto D = readObject(Obj, "decoder_config")) {
    C.Decoder = DecoderConfig::fromDict(*D);
  }
  readInt(Obj, "output_sample_rate", C.OutputSampleRate);
  readInt(Obj, "decode_upsample_rate", C.DecodeUpsampleRate);
  return C;
}

ModelConfig ModelConfig::fromDict(const simdjson::dom::object &Obj) {
  ModelConfig C;
  if (auto T = readObject(Obj, "talker_config")) {
    C.Talker = TalkerConfig::fromDict(*T);
  }
  readString(Obj, "tts_model_size", C.TtsModelSize);
  readString(Obj, "tts_model_type", C.TtsModelType);
  readInt(Obj, "im_start_token_id", C.ImStartTokenId);
  readInt(Obj, "im_end_token_id", C.ImEndTokenId);
  readInt(Obj, "tts_pad_token_id", C.TtsPadTokenId);
  readInt(Obj, "tts_bos_token_id", C.TtsBosTokenId);
  readInt(Obj, "tts_eos_token_id", C.TtsEosTokenId);
  return C;
}

GenerationConfig GenerationConfig::fromDict(const simdjson::dom::object &Obj) {
  GenerationConfig C;
  readFloat(Obj, "temperature", C.Temperature);
  readInt(Obj, "top_k", C.TopK);
  readFloat(Obj, "top_p", C.TopP);
  readFloat(Obj, "repetition_penalty", C.RepetitionPenalty);
  readInt(Obj, "max_new_tokens", C.MaxNewTokens);
  return C;
}

} // namespace qwen3_tts
} // namespace WasmEdge::Host::WASINN::MLX
