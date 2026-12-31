// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "wasinn_mlx.h"
#include "wasinnenv.h"

#ifdef WASMEDGE_PLUGIN_WASI_NN_BACKEND_MLX

#include "MLX/mlx/base.h"
#include "MLX/model/converter.h"
#include "MLX/model/gemma3/gemma3.h"
#include "MLX/model/llm/registry.h"
#include "MLX/model/llm/transformer.h"
#include "MLX/model/qwen3_tts/qwen3_tts.h"
#include "MLX/model/qwen3_tts/tokenizer.h"
#include "MLX/model/utils.h"
#include "MLX/model/whisper/whisper.h"
#include "MLX/model/whisper_transcribe.h"
#include "MLX/prompt/prompt.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <mlx/array.h>
#include <mlx/random.h>
#include <optional>
#include <string_view>
#include <type_traits>

#include <simdjson.h>

#include "common/utf8.h"
#include "host/filesystem.h"
#endif

namespace WasmEdge::Host::WASINN::MLX {
#ifdef WASMEDGE_PLUGIN_WASI_NN_BACKEND_MLX

mx::array fromBytes(const Span<uint8_t> &Bytes) {
  if (Bytes.size() < 9) {
    spdlog::error(
        "[WASI-NN] MLX backend: Tensor data must be at least 9 bytes long, current size: {}."sv,
        Bytes.size());
    return mx::array({0.0f});
  }

  size_t Offset = 0;

  uint8_t RtypeValue = Bytes[Offset];
  Offset += 1;

  uint32_t DimBufLen;
  std::memcpy(&DimBufLen, &Bytes[Offset], 4);
  Offset += 4;

  // Each dimension is four bytes; the dimension block plus the following
  // four-byte data-length field must lie within the input.
  if (DimBufLen % 4 != 0 ||
      Offset + static_cast<size_t>(DimBufLen) + sizeof(uint32_t) >
          Bytes.size()) {
    spdlog::error(
        "[WASI-NN] MLX backend: Tensor dimension length {} is out of range."sv,
        DimBufLen);
    return mx::array({0.0f});
  }

  mx::Shape Shape;
  uint64_t ElemCnt = 1;
  for (size_t I = 0; I < DimBufLen; I += 4) {
    uint32_t Dim;
    std::memcpy(&Dim, &Bytes[Offset + I], 4);
    // Shape is a vector of int; a dimension past INT32_MAX would narrow to a
    // negative value.
    if (Dim > static_cast<uint32_t>(INT32_MAX)) {
      spdlog::error(
          "[WASI-NN] MLX backend: Tensor dimension {} is out of range."sv, Dim);
      return mx::array({0.0f});
    }
    Shape.push_back(static_cast<int>(Dim));
    ElemCnt =
        (Dim != 0 && ElemCnt > UINT64_MAX / Dim) ? UINT64_MAX : ElemCnt * Dim;
  }
  Offset += DimBufLen;

  uint32_t DataBufLen;
  std::memcpy(&DataBufLen, &Bytes[Offset], 4);
  Offset += 4;

  // The declared data section must lie within the input.
  if (DataBufLen > Bytes.size() - Offset) {
    spdlog::error(
        "[WASI-NN] MLX backend: Tensor data length {} is out of range."sv,
        DataBufLen);
    return mx::array({0.0f});
  }

  // Bytes consumed per element of the declared type.
  size_t ElemSize;
  switch (RtypeValue) {
  case 0:
    ElemSize = 2; // F16
    break;
  case 1:
    ElemSize = 4; // F32
    break;
  case 2:
    ElemSize = 8; // F64
    break;
  case 3:
    ElemSize = 1; // U8
    break;
  case 4:
    ElemSize = 4; // I32
    break;
  case 5:
    ElemSize = 8; // I64
    break;
  default:
    spdlog::error("[WASI-NN] MLX backend: Unsupported rtype: {}"sv, RtypeValue);
    return mx::array({0.0f});
  }

  // The element data described by the shape must fit in the declared data
  // section, which in turn lies within the input.
  if (ElemCnt > DataBufLen / ElemSize) {
    spdlog::error(
        "[WASI-NN] MLX backend: Tensor data of {} elements does not fit the {}-byte data section."sv,
        ElemCnt, DataBufLen);
    return mx::array({0.0f});
  }

  const void *DataPtr = &Bytes[Offset];
  switch (RtypeValue) {
  case 0: { // F16
    return mx::array(static_cast<const uint16_t *>(DataPtr), Shape,
                     mx::float16);
  }
  case 1: { // F32
    return mx::array(static_cast<const float *>(DataPtr), Shape, mx::float32);
  }
  case 2: { // F64
    return mx::array(static_cast<const double *>(DataPtr), Shape, mx::float64);
  }
  case 3: { // U8
    return mx::array(static_cast<const uint8_t *>(DataPtr), Shape, mx::uint8);
  }
  case 4: { // I32
    return mx::array(static_cast<const int32_t *>(DataPtr), Shape, mx::int32);
  }
  case 5: { // I64
    return mx::array(static_cast<const int64_t *>(DataPtr), Shape, mx::int64);
  }
  default:
    spdlog::error("[WASI-NN] MLX backend: Unsupported rtype: {}"sv, RtypeValue);
    return mx::array({0.0f});
  }
}

std::vector<uint8_t> toBytes(const mx::array &Arr) {
  std::vector<uint8_t> Result;

  uint8_t RtypeValue;
  switch (Arr.dtype()) {
  case mx::float16:
    RtypeValue = 0;
    break;
  case mx::float32:
    RtypeValue = 1;
    break;
  case mx::float64:
    RtypeValue = 2;
    break;
  case mx::uint8:
    RtypeValue = 3;
    break;
  case mx::int32:
    RtypeValue = 4;
    break;
  case mx::int64:
    RtypeValue = 5;
    break;
  default:
    spdlog::error(
        "[WASI-NN] MLX backend: Unsupported dtype to convert to Processor Tensor"sv);
    return Result;
  }
  Result.push_back(RtypeValue);

  std::vector<uint8_t> DimBuf;
  auto Shape = Arr.shape();
  for (int Dim : Shape) {
    uint32_t DimData = static_cast<uint32_t>(Dim);
    const uint8_t *DimBytes = reinterpret_cast<const uint8_t *>(&DimData);
    DimBuf.insert(DimBuf.end(), DimBytes, DimBytes + 4);
  }

  uint32_t DimBufLen = static_cast<uint32_t>(DimBuf.size());
  const uint8_t *DimLenBytes = reinterpret_cast<const uint8_t *>(&DimBufLen);
  Result.insert(Result.end(), DimLenBytes, DimLenBytes + 4);

  Result.insert(Result.end(), DimBuf.begin(), DimBuf.end());

  std::vector<uint8_t> DataBuf;
  mx::eval(Arr);

  switch (Arr.dtype()) {
  case mx::float16: {
    auto *Data = Arr.data<uint16_t>();
    size_t ByteSize = Arr.nbytes();
    const uint8_t *DataBytes = reinterpret_cast<const uint8_t *>(Data);
    DataBuf.insert(DataBuf.end(), DataBytes, DataBytes + ByteSize);
    break;
  }
  case mx::float32: {
    auto *Data = Arr.data<float>();
    size_t ByteSize = Arr.nbytes();
    const uint8_t *DataBytes = reinterpret_cast<const uint8_t *>(Data);
    DataBuf.insert(DataBuf.end(), DataBytes, DataBytes + ByteSize);
    break;
  }
  case mx::float64: {
    auto *Data = Arr.data<double>();
    size_t ByteSize = Arr.nbytes();
    const uint8_t *DataBytes = reinterpret_cast<const uint8_t *>(Data);
    DataBuf.insert(DataBuf.end(), DataBytes, DataBytes + ByteSize);
    break;
  }
  case mx::uint8: {
    auto *Data = Arr.data<uint8_t>();
    size_t ByteSize = Arr.nbytes();
    DataBuf.insert(DataBuf.end(), Data, Data + ByteSize);
    break;
  }
  case mx::int32: {
    auto *Data = Arr.data<int32_t>();
    size_t ByteSize = Arr.nbytes();
    const uint8_t *DataBytes = reinterpret_cast<const uint8_t *>(Data);
    DataBuf.insert(DataBuf.end(), DataBytes, DataBytes + ByteSize);
    break;
  }
  case mx::int64: {
    auto *Data = Arr.data<int64_t>();
    size_t ByteSize = Arr.nbytes();
    const uint8_t *DataBytes = reinterpret_cast<const uint8_t *>(Data);
    DataBuf.insert(DataBuf.end(), DataBytes, DataBytes + ByteSize);
    break;
  }
  default:
    spdlog::error("[WASI-NN] MLX backend: Unsupported MLX dtype for conversion "
                  "to Rust Tensor"sv);
    break;
  }

  uint32_t DataBufLen = static_cast<uint32_t>(DataBuf.size());
  const uint8_t *DataLenBytes = reinterpret_cast<const uint8_t *>(&DataBufLen);
  Result.insert(Result.end(), DataLenBytes, DataLenBytes + 4);
  Result.insert(Result.end(), DataBuf.begin(), DataBuf.end());

  return Result;
}

namespace {

// Reads the optional member Key of Obj into Value. Returns false, after
// logging the reason, if the member is present with another type.
template <typename T>
bool getOption(const simdjson::dom::object &Obj, std::string_view Key,
               std::optional<T> &Value) noexcept {
  simdjson::dom::element Element;
  if (Obj.at_key(Key).get(Element)) {
    return true;
  }
  if constexpr (std::is_same_v<T, std::string>) {
    std::string_view View;
    if (!Element.get<std::string_view>().get(View)) {
      Value = std::string(View);
      return true;
    }
  } else {
    T Result;
    if (!Element.get<T>().get(Result)) {
      Value = std::move(Result);
      return true;
    }
  }
  spdlog::error("[WASI-NN] MLX backend: Unable to retrieve the {} option."sv,
                Key);
  return false;
}

constexpr uint32_t WavHeaderSize = 44;

// Encodes mono float samples in [-1, 1] as 16-bit PCM, inside a WAV file
// unless Wav is false. Returns an empty vector if the audio exceeds what a
// WAV file can describe.
std::vector<uint8_t> encodePcm16(const std::vector<float> &Samples,
                                 uint32_t SampleRate, bool Wav) {
  std::vector<uint8_t> Out;
  constexpr size_t MaxSamples =
      (std::numeric_limits<uint32_t>::max() - WavHeaderSize) / sizeof(int16_t);
  if (Samples.size() > MaxSamples) {
    return Out;
  }
  const auto DataSize = static_cast<uint32_t>(Samples.size() * sizeof(int16_t));
  auto PushU32 = [&Out](uint32_t Val) {
    for (int Shift = 0; Shift < 32; Shift += 8) {
      Out.push_back(static_cast<uint8_t>((Val >> Shift) & 0xFF));
    }
  };
  auto PushU16 = [&Out](uint16_t Val) {
    Out.push_back(static_cast<uint8_t>(Val & 0xFF));
    Out.push_back(static_cast<uint8_t>((Val >> 8) & 0xFF));
  };
  auto PushTag = [&Out](std::string_view Tag) {
    Out.insert(Out.end(), Tag.begin(), Tag.end());
  };
  Out.reserve((Wav ? WavHeaderSize : 0) + DataSize);
  if (Wav) {
    PushTag("RIFF"sv);
    PushU32(WavHeaderSize - 8 + DataSize);
    PushTag("WAVE"sv);
    PushTag("fmt "sv);
    PushU32(16);             // fmt chunk size
    PushU16(1);              // PCM
    PushU16(1);              // mono
    PushU32(SampleRate);     // sample rate
    PushU32(SampleRate * 2); // byte rate
    PushU16(2);              // block align
    PushU16(16);             // bits per sample
    PushTag("data"sv);
    PushU32(DataSize);
  }
  for (float Sample : Samples) {
    const float Clamped =
        std::isfinite(Sample) ? std::clamp(Sample, -1.0f, 1.0f) : 0.0f;
    const auto Value = static_cast<int16_t>(std::nearbyint(Clamped * 32767.0f));
    PushU16(static_cast<uint16_t>(Value));
  }
  return Out;
}

// Reads the text-to-speech options of the metadata: the sampling options
// (generation_config, overridden by the top-level temperature, top_k, top_p,
// repetition_penalty and max_token), the default voice (speaker, language
// and instruct), output_type and seed.
bool parseTTSOptions(const simdjson::dom::object &Obj, Graph &GraphRef,
                     qwen3_tts::GenerationConfig &Generation,
                     qwen3_tts::Voice &Voice) noexcept {
  std::optional<simdjson::dom::object> GenerationObj;
  if (!getOption(Obj, "generation_config"sv, GenerationObj)) {
    return false;
  }
  if (GenerationObj) {
    try {
      Generation = qwen3_tts::GenerationConfig::fromDict(*GenerationObj);
    } catch (const std::exception &E) {
      spdlog::error("[WASI-NN] MLX backend: generation_config: {}"sv, E.what());
      return false;
    }
  }
  // The top-level options override generation_config; the result is checked
  // as a whole, so a bad value is rejected wherever it comes from.
  std::optional<double> Temperature, TopP, RepetitionPenalty;
  std::optional<uint64_t> TopK;
  if (!getOption(Obj, "temperature"sv, Temperature) ||
      !getOption(Obj, "top_k"sv, TopK) || !getOption(Obj, "top_p"sv, TopP) ||
      !getOption(Obj, "repetition_penalty"sv, RepetitionPenalty)) {
    return false;
  }
  if (Temperature) {
    Generation.Temperature = static_cast<float>(*Temperature);
  }
  if (TopK) {
    if (*TopK > static_cast<uint64_t>(std::numeric_limits<int>::max())) {
      spdlog::error(
          "[WASI-NN] MLX backend: The top_k option is out of range."sv);
      return false;
    }
    Generation.TopK = static_cast<int>(*TopK);
  }
  if (TopP) {
    Generation.TopP = static_cast<float>(*TopP);
  }
  if (RepetitionPenalty) {
    Generation.RepetitionPenalty = static_cast<float>(*RepetitionPenalty);
  }
  // max_token is the number of generated 80 ms frames.
  if (Obj.at_key("max_token").error() == simdjson::SUCCESS) {
    if (GraphRef.MaxToken == 0 ||
        GraphRef.MaxToken > static_cast<uint64_t>(INT32_MAX)) {
      spdlog::error(
          "[WASI-NN] MLX backend: The max_token option is out of range."sv);
      return false;
    }
    Generation.MaxNewTokens = static_cast<int>(GraphRef.MaxToken);
  }
  // The repetition penalty divides the scores, so it must be positive.
  const struct {
    std::string_view Key;
    bool Valid;
  } Checks[] = {
      {"temperature"sv,
       Generation.Temperature >= 0.0f && Generation.Temperature <= 100.0f},
      {"top_k"sv, Generation.TopK >= 0},
      {"top_p"sv, Generation.TopP >= 0.0f && Generation.TopP <= 1.0f},
      {"repetition_penalty"sv, Generation.RepetitionPenalty > 0.0f &&
                                   Generation.RepetitionPenalty <= 100.0f},
      {"max_new_tokens"sv, Generation.MaxNewTokens > 0},
  };
  for (const auto &Check : Checks) {
    if (!Check.Valid) {
      spdlog::error("[WASI-NN] MLX backend: The {} option is out of range."sv,
                    Check.Key);
      return false;
    }
  }

  std::optional<std::string> Speaker, Language, Instruct, OutputType;
  if (!getOption(Obj, "speaker"sv, Speaker) ||
      !getOption(Obj, "language"sv, Language) ||
      !getOption(Obj, "instruct"sv, Instruct) ||
      !getOption(Obj, "output_type"sv, OutputType) ||
      !getOption(Obj, "seed"sv, GraphRef.Seed)) {
    return false;
  }
  Voice.Speaker = Speaker.value_or(Voice.Speaker);
  Voice.Language = Language.value_or(Voice.Language);
  Voice.Instruct = Instruct.value_or(Voice.Instruct);
  if (OutputType && *OutputType != "wav"sv && *OutputType != "raw"sv) {
    spdlog::error(
        "[WASI-NN] MLX backend: The output_type option has an unknown value {}."sv,
        *OutputType);
    return false;
  }
  GraphRef.RawAudio = OutputType && *OutputType == "raw"sv;
  return true;
}

// Reads the voice options of one text-to-speech request, a JSON object with
// the optional string members speaker, language and instruct.
ErrNo parseVoiceOptions(std::string_view Json,
                        qwen3_tts::Request &Req) noexcept {
  simdjson::dom::parser Parser;
  simdjson::dom::element Doc;
  if (Parser.parse(std::string(Json)).get(Doc)) {
    spdlog::error(
        "[WASI-NN] MLX backend: The voice options are not valid JSON."sv);
    return ErrNo::InvalidEncoding;
  }
  simdjson::dom::object Obj;
  if (Doc.get_object().get(Obj)) {
    spdlog::error(
        "[WASI-NN] MLX backend: The voice options must be a JSON object."sv);
    return ErrNo::InvalidArgument;
  }
  qwen3_tts::Request Options;
  if (!getOption(Obj, "speaker"sv, Options.Speaker) ||
      !getOption(Obj, "language"sv, Options.Language) ||
      !getOption(Obj, "instruct"sv, Options.Instruct)) {
    return ErrNo::InvalidArgument;
  }
  Req.Speaker = std::move(Options.Speaker);
  Req.Language = std::move(Options.Language);
  Req.Instruct = std::move(Options.Instruct);
  return ErrNo::Success;
}

} // namespace

enum AnswerSataus {
  STOP,
  WAIT,
  GO,
};

AnswerSataus answerSataus(std::string Text, std::string End) {
  if (endsWith(Text, End)) {
    return STOP;
  }
  for (int Idx = 1; Idx < static_cast<int>(End.size()); Idx++) {
    if (endsWith(Text, End.substr(0, Idx))) {
      return WAIT;
    }
  }
  return GO;
}

namespace {
// The steps of load. MLX, the tokenizers and the model code report errors
// such as an unreadable checkpoint or a weight of the wrong shape with
// exceptions, which load turns into an error number.
Expect<WASINN::ErrNo> loadGraph(WASINN::WasiNNEnvironment &Env,
                                WASINN::Graph &G,
                                Span<const Span<uint8_t>> Builders) {
  auto &GraphRef = G.get<Graph>();
  if (GraphRef.EnableDebugLog) {
    spdlog::info("[WASI-NN] MLX backend: Load."sv);
  }
  std::string TokenizerPath;
  // Parse metadata.
  if (Builders.size() <= 1) {
    spdlog::error(
        "[WASI-NN] MLX backend: Lack model weight or required metadata (model_type)."sv);
    return ErrNo::InvalidArgument;
  }
  const std::string Metadata = std::string(
      reinterpret_cast<char *>(Builders.back().data()), Builders.back().size());
  simdjson::dom::parser Parser;
  simdjson::dom::element Doc;
  auto ParseError = Parser.parse(Metadata).get(Doc);
  if (ParseError) {
    spdlog::error("[WASI-NN] MLX backend: Parse metadata error"sv);
    return ErrNo::InvalidEncoding;
  }
  simdjson::dom::object Root;
  if (Doc.get_object().get(Root)) {
    spdlog::error(
        "[WASI-NN] MLX backend: The metadata must be a JSON object."sv);
    return ErrNo::InvalidArgument;
  }
  std::optional<std::string> ModelType, Tokenizer;
  std::optional<bool> EnableDebugLog, IsQuantized;
  std::optional<uint64_t> MaxToken, QBits, GroupSize;
  std::optional<simdjson::dom::object> Quantization;
  if (!getOption(Root, "model_type"sv, ModelType) ||
      !getOption(Root, "enable_debug_log"sv, EnableDebugLog) ||
      !getOption(Root, "tokenizer"sv, Tokenizer) ||
      !getOption(Root, "max_token"sv, MaxToken) ||
      !getOption(Root, "q_bits"sv, QBits) ||
      !getOption(Root, "group_size"sv, GroupSize) ||
      !getOption(Root, "is_quantized"sv, IsQuantized) ||
      !getOption(Root, "quantization"sv, Quantization)) {
    return ErrNo::InvalidArgument;
  }
  if (!ModelType) {
    spdlog::error(
        "[WASI-NN] MLX backend: Unable to retrieve the model_type option."sv);
    return ErrNo::InvalidArgument;
  }
  GraphRef.ModelType = *ModelType;
  GraphRef.EnableDebugLog = EnableDebugLog.value_or(GraphRef.EnableDebugLog);
  TokenizerPath = Tokenizer.value_or(TokenizerPath);
  GraphRef.MaxToken = MaxToken.value_or(GraphRef.MaxToken);
  if (QBits && GroupSize && IsQuantized) {
    GraphRef.IsQuantized = *IsQuantized;
    GraphRef.QBits = *QBits;
    GraphRef.GroupSize = *GroupSize;
  }
  if (Quantization) {
    // Not the top-level group_size: quantization needs its own.
    std::optional<uint64_t> QuantGroupSize, Bits;
    if (!getOption(*Quantization, "group_size"sv, QuantGroupSize) ||
        !getOption(*Quantization, "bits"sv, Bits) || !QuantGroupSize || !Bits) {
      spdlog::error(
          "[WASI-NN] MLX backend: The quantization option needs group_size and bits."sv);
      return ErrNo::InvalidArgument;
    }
    GraphRef.GroupSize = *QuantGroupSize;
    GraphRef.QBits = *Bits;
    GraphRef.IsQuantized = true;
  }

  std::unordered_map<std::string, mx::array> Weights;
  // Handle the model path.
  for (size_t Idx = 0; Idx < Builders.size() - 1; Idx++) {
    auto WeightData = Builders[Idx];
    const std::string BinModel(reinterpret_cast<char *>(WeightData.data()),
                               WeightData.size());
    spdlog::info("[WASI-NN] MLX BinModel: {}"sv, BinModel.size());
    if (BinModel.size() == 0) {
      return ErrNo::InvalidArgument;
    }
    std::string ModelFilePath;
    if (Env.isPreloaded(WeightData) && BinModel.substr(0, 8) == "preload:"sv) {
      ModelFilePath = BinModel.substr(8);
    } else {
      if (GraphRef.EnableDebugLog) {
        spdlog::info(
            "[WASI-NN][Debug] MLX backend: Model path not found in nn-preload, "
            "write model into a tmpfile."sv);
      }
      // Write model to file.
      // TODO: handle different model format.
      auto &TempModel = GraphRef.TempModels.emplace_back();
      if (!TempModel.create(WeightData, ".safetensors"sv)) {
        spdlog::error(
            "[WASI-NN] MLX backend: Failed to create the temporary file. "sv);
        return ErrNo::InvalidArgument;
      }
      ModelFilePath = TempModel.path();
      if (GraphRef.EnableDebugLog) {
        spdlog::info(
            "[WASI-NN][Debug] MLX backend: Write model into a tmpfile...Done"sv);
      }
    }

    if (GraphRef.ModelType == "tiny_llama_1.1B_chat_v1.0") {
      auto Weight = llamaToMlxllm(ModelFilePath);
      Weights.insert(Weight.begin(), Weight.end());
    } else if (GraphRef.ModelType == "llama_3_8b") {
      auto Weight = llamaToMlxllm(ModelFilePath);
      Weights.insert(Weight.begin(), Weight.end());
    } else if (GraphRef.ModelType == "llama_2_7b_chat_hf") {
      auto Weight = llamaToMlxllm(ModelFilePath);
      Weights.insert(Weight.begin(), Weight.end());
    } else if (GraphRef.ModelType == "gemma3") {
      auto Weight = mx::load_safetensors(ModelFilePath);
      Weights.insert(Weight.first.begin(), Weight.first.end());
    } else if (GraphRef.ModelType == "whisper") {
      auto Weight = mx::load_safetensors(ModelFilePath);
      Weights.insert(Weight.first.begin(), Weight.first.end());
    } else if (GraphRef.ModelType == "qwen3_tts") {
      auto Weight = mx::load_safetensors(ModelFilePath);
      Weights.insert(Weight.first.begin(), Weight.first.end());
    } else {
      spdlog::error("[WASI-NN] MLX backend: Model type {} not supported."sv,
                    GraphRef.ModelType);
      return ErrNo::InvalidArgument;
    }
  }
  // Create Model.
  if (GraphRef.ModelType == "tiny_llama_1.1B_chat_v1.0") {
    GraphRef.Model = llm::tinyLlama11BChatV10();
    GraphRef.Prmopt = TinyLLaMAPrompt();
    GraphRef.ModelArch = "llm";
  } else if (GraphRef.ModelType == "llama_3_8b") {
    GraphRef.Model = llm::llama38b();
    GraphRef.Prmopt = LLaMA3Prompt();
    GraphRef.ModelArch = "llm";
  } else if (GraphRef.ModelType == "llama_2_7b_chat_hf") {
    GraphRef.Model = llm::llama27bChat();
    GraphRef.Prmopt = LLaMA2Prompt();
    GraphRef.ModelArch = "llm";
  } else if (GraphRef.ModelType == "gemma3") {
    std::optional<simdjson::dom::object> VisionConfig, TextConfig;
    if (!getOption(Root, "vision_config"sv, VisionConfig) ||
        !getOption(Root, "text_config"sv, TextConfig)) {
      return ErrNo::InvalidArgument;
    }
    gemma3::ModelConfig ModelConfigObj = gemma3::ModelConfig::fromDict(Root);
    ModelConfigObj.VisionConfig =
        VisionConfig ? gemma3::VisionConfig::fromDict(*VisionConfig)
                     : gemma3::VisionConfig();
    ModelConfigObj.TextConfig = TextConfig
                                    ? gemma3::TextConfig::fromDict(*TextConfig)
                                    : gemma3::TextConfig();
    GraphRef.Model = std::dynamic_pointer_cast<nn::Module>(
        std::make_shared<gemma3::Model>(gemma3::Model(ModelConfigObj)));
    Weights = std::dynamic_pointer_cast<gemma3::Model>(GraphRef.Model)
                  ->sanitize(Weights);
    Weights =
        gemma3::VisionModel(ModelConfigObj.VisionConfig).sanitize(Weights);
    GraphRef.ModelArch = "vlm";
  } else if (GraphRef.ModelType == "whisper") {
    whisper::ModelDimensions DefaultDims =
        whisper::ModelDimensions::fromDict(Root);
    GraphRef.Model = std::dynamic_pointer_cast<nn::Module>(
        std::make_shared<whisper::Whisper>(DefaultDims));
    GraphRef.ModelArch = "whisper";
  } else if (GraphRef.ModelType == "qwen3_tts") {
    // The model takes its weights and tokenizer in one step, so it skips the
    // shared steps below.
    // Any quantization option, even an incomplete one, is rejected.
    if (GraphRef.IsQuantized || GraphRef.QBits != 0 || QBits || GroupSize ||
        IsQuantized.value_or(false)) {
      spdlog::error(
          "[WASI-NN] MLX backend: Quantization is not supported for qwen3_tts."sv);
      return ErrNo::InvalidArgument;
    }
    std::optional<simdjson::dom::object> TokenizerConfig;
    if (!getOption(Root, "speech_tokenizer_config"sv, TokenizerConfig)) {
      return ErrNo::InvalidArgument;
    }
    if (!TokenizerConfig || TokenizerPath.empty()) {
      spdlog::error(
          "[WASI-NN] MLX backend: qwen3_tts needs the speech_tokenizer_config "
          "(speech_tokenizer/config.json) and tokenizer options."sv);
      return ErrNo::InvalidArgument;
    }
    qwen3_tts::GenerationConfig Generation;
    qwen3_tts::Voice Voice;
    if (!parseTTSOptions(Root, GraphRef, Generation, Voice)) {
      return ErrNo::InvalidArgument;
    }
    std::shared_ptr<qwen3_tts::Qwen3TTS> Model;
    try {
      Model = qwen3_tts::Qwen3TTS::create(
          qwen3_tts::ModelConfig::fromDict(Root),
          qwen3_tts::SpeechTokenizerConfig::fromDict(*TokenizerConfig),
          Generation, std::move(Weights),
          qwen3_tts::loadQwen2Tokenizer(TokenizerPath, Env.getFileSystem()));
    } catch (const std::exception &E) {
      spdlog::error("[WASI-NN] MLX backend: Load qwen3_tts failed: {}"sv,
                    E.what());
      return ErrNo::InvalidArgument;
    }
    if (!Model || !Model->setDefaultVoice(std::move(Voice))) {
      return ErrNo::InvalidArgument;
    }
    GraphRef.Model = std::move(Model);
    GraphRef.ModelArch = "tts";
    return ErrNo::Success;
  } else {
    spdlog::error("[WASI-NN] MLX backend: Model type {} not supported."sv,
                  GraphRef.ModelType);
    return ErrNo::InvalidArgument;
  }

  // Load tokenizer.
  if (!TokenizerPath.empty()) {
    auto Bytes = loadBytesFromFile(TokenizerPath, Env.getFileSystem());
    if (Bytes.empty()) {
      spdlog::error("[WASI-NN] MLX backend: Load tokenizer failed."sv);
      return ErrNo::InvalidArgument;
    }
    GraphRef.Tok = tokenizers::Tokenizer::FromBlobJSON(Bytes);
  } else if (GraphRef.ModelArch == "llm") {
    spdlog::error("[WASI-NN] MLX backend: Tokenizer path not found."sv);
    return ErrNo::InvalidArgument;
  }

  if (GraphRef.QBits != 0 && GraphRef.GroupSize != 0 && GraphRef.IsQuantized) {
    spdlog::info(
        "[WASI-NN] MLX backend: load Quantized model with q_bits: {} and group_size: {}"sv,
        GraphRef.QBits, GraphRef.GroupSize);
    GraphRef.Model->toQuantized(GraphRef.GroupSize, GraphRef.QBits, "",
                                Weights);
  }

  // Load weight.
  if (GraphRef.ModelType == "tiny_llama_1.1B_chat_v1.0") {
    GraphRef.Model->update(Weights);
  } else if (GraphRef.ModelType == "llama_3_8b") {
    GraphRef.Model->update(Weights);
  } else if (GraphRef.ModelType == "llama_2_7b_chat_hf") {
    GraphRef.Model->update(Weights);
  } else if (GraphRef.ModelType == "gemma3") {
    GraphRef.Model->update(Weights);
  } else if (GraphRef.ModelType == "whisper") {
    GraphRef.Model->update(Weights);
  } else {
    spdlog::error("[WASI-NN] MLX backend: Model type {} not supported."sv,
                  GraphRef.ModelType);
    return ErrNo::InvalidArgument;
  }

  if (GraphRef.QBits != 0 && GraphRef.GroupSize != 0 && !GraphRef.IsQuantized) {
    spdlog::info(
        "[WASI-NN] MLX backend: Quantize model with q_bits: {} and group_size: {}"sv,
        GraphRef.QBits, GraphRef.GroupSize);
    GraphRef.Model->toQuantized(GraphRef.GroupSize, GraphRef.QBits);
  }

  return WASINN::ErrNo::Success;
}
} // namespace

Expect<WASINN::ErrNo> load(WASINN::WasiNNEnvironment &Env, WASINN::Graph &G,
                           Span<const Span<uint8_t>> Builders,
                           WASINN::Device) noexcept {
  try {
    return loadGraph(Env, G, Builders);
  } catch (const std::exception &E) {
    spdlog::error("[WASI-NN] MLX backend: Load failed: {}"sv, E.what());
    return ErrNo::InvalidArgument;
  }
}

Expect<WASINN::ErrNo> initExecCtx(WasiNNEnvironment &, WASINN::Graph &G,
                                  WASINN::Context &C) noexcept {
  auto &GraphRef = G.get<Graph>();
  auto &CxtRef = C.get<Context>();
  if (GraphRef.ModelArch == "llm") {
    CxtRef.Inputs = LLMInput();
  } else if (GraphRef.ModelArch == "vlm") {
    CxtRef.Inputs = VLMInput();
  } else if (GraphRef.ModelArch == "whisper") {
    CxtRef.Inputs = WhisperInput();
  } else if (GraphRef.ModelArch == "tts") {
    CxtRef.Inputs = qwen3_tts::Request();
  } else {
    spdlog::error(
        "[WASI-NN] MLX backend: Model architecture {} not supported."sv,
        GraphRef.ModelArch);
    return ErrNo::InvalidArgument;
  }
  return ErrNo::Success;
}

Expect<WASINN::ErrNo> setInput(WasiNNEnvironment &, WASINN::Graph &G,
                               WASINN::Context &C, uint32_t Index,
                               const TensorData &Tensor) noexcept {
  auto &CxtRef = C.get<Context>();
  auto &GraphRef = G.get<Graph>();
  if (GraphRef.EnableDebugLog) {
    spdlog::info("[WASI-NN] MLX backend: setInput"sv);
  }

  const std::string_view Text(
      reinterpret_cast<const char *>(Tensor.Tensor.data()),
      Tensor.Tensor.size());
  // The tokenizers abort the process on malformed UTF-8, so text from the
  // guest is checked before it reaches them.
  if ((GraphRef.ModelArch == "llm" || GraphRef.ModelArch == "tts") &&
      !WasmEdge::isValidUTF8(Text)) {
    spdlog::error("[WASI-NN] MLX backend: Input {} is not valid UTF-8."sv,
                  Index);
    return ErrNo::InvalidEncoding;
  }
  if (GraphRef.ModelArch == "llm") {
    std::get<LLMInput>(CxtRef.Inputs).Prompt = std::string(Text);
  } else if (GraphRef.ModelArch == "vlm") {
    if (Index == 0) {
      std::get<VLMInput>(CxtRef.Inputs).Prompt = fromBytes(Tensor.Tensor);
    } else if (Index == 1) {
      std::get<VLMInput>(CxtRef.Inputs).Pixel = fromBytes(Tensor.Tensor);
    } else if (Index == 2) {
      std::get<VLMInput>(CxtRef.Inputs).Mask = fromBytes(Tensor.Tensor);
    } else {
      spdlog::error("[WASI-NN] MLX backend: Index out of range."sv);
      return ErrNo::InvalidArgument;
    }
  } else if (GraphRef.ModelArch == "whisper") {
    if (Tensor.RType != TensorType::F32 || Tensor.Tensor.empty() ||
        Tensor.Tensor.size() % sizeof(float) != 0) {
      spdlog::error("[WASI-NN] MLX backend: Whisper input must be non-empty "
                    "FP32 PCM samples."sv);
      return ErrNo::InvalidArgument;
    }
    std::vector<float> Samples(Tensor.Tensor.size() / sizeof(float));
    std::memcpy(Samples.data(), Tensor.Tensor.data(), Tensor.Tensor.size());
    std::get<WhisperInput>(CxtRef.Inputs).Audio = mx::array(
        Samples.data(), {static_cast<int>(Samples.size())}, mx::float32);
  } else if (GraphRef.ModelArch == "tts") {
    auto &Input = std::get<qwen3_tts::Request>(CxtRef.Inputs);
    if (Index == 0) {
      // The text to read.
      Input.Text = Text;
    } else if (Index == 1) {
      // Optional JSON object overriding speaker, language and instruct.
      return parseVoiceOptions(Text, Input);
    } else {
      spdlog::error("[WASI-NN] MLX backend: Index out of range."sv);
      return ErrNo::InvalidArgument;
    }
  } else {
    spdlog::error(
        "[WASI-NN] MLX backend: Model architecture {} not supported."sv,
        GraphRef.ModelArch);
    return ErrNo::InvalidArgument;
  }
  return WASINN::ErrNo::Success;
}

Expect<WASINN::ErrNo> getOutput(WasiNNEnvironment &, WASINN::Graph &G,
                                WASINN::Context &C, uint32_t,
                                Span<uint8_t> OutBuffer,
                                uint32_t &BytesWritten) noexcept {
  auto &CxtRef = C.get<Context>();
  auto &GraphRef = G.get<Graph>();
  if (GraphRef.EnableDebugLog) {
    spdlog::info("[WASI-NN] MLX backend: getOutput"sv);
  }
  if (GraphRef.ModelArch == "llm") {
    auto *Output = std::get_if<LLMOutput>(&CxtRef.Outputs);
    if (Output != nullptr) {
      BytesWritten = static_cast<uint32_t>(Output->Answer.length());
      if (OutBuffer.size() < Output->Answer.length()) {
        spdlog::error("[WASI-NN] MLX backend: output buffer too small, "
                      "need {} bytes but got {}."sv,
                      Output->Answer.length(), OutBuffer.size());
        return ErrNo::TooLarge;
      }
      std::copy_n(Output->Answer.data(), Output->Answer.length(),
                  OutBuffer.data());
    } else {
      spdlog::error("[WASI-NN] MLX backend: No output found."sv);
      return ErrNo::InvalidArgument;
    }
  } else if (GraphRef.ModelArch == "vlm") {
    auto *Output = std::get_if<VLMOutput>(&CxtRef.Outputs);
    if (Output != nullptr) {
      auto OutputBytes = toBytes(Output->Answer);
      BytesWritten = static_cast<uint32_t>(OutputBytes.size());
      if (OutBuffer.size() < OutputBytes.size()) {
        spdlog::error("[WASI-NN] MLX backend: output buffer too small, "
                      "need {} bytes but got {}."sv,
                      OutputBytes.size(), OutBuffer.size());
        return ErrNo::TooLarge;
      }
      std::copy_n(OutputBytes.data(), OutputBytes.size(), OutBuffer.data());
    } else {
      spdlog::error("[WASI-NN] MLX backend: No output found."sv);
      return ErrNo::InvalidArgument;
    }
  } else if (GraphRef.ModelArch == "whisper") {
    auto *Output = std::get_if<whisper::TranscribeResult>(&CxtRef.Outputs);
    if (Output != nullptr) {
      std::string Text = Output->Text;
      BytesWritten = static_cast<uint32_t>(Text.length());
      if (OutBuffer.size() < Text.length()) {
        spdlog::error("[WASI-NN] MLX backend: output buffer too small, "
                      "need {} bytes but got {}."sv,
                      Text.length(), OutBuffer.size());
        return ErrNo::TooLarge;
      }
      std::copy_n(Text.data(), Text.length(), OutBuffer.data());
    } else {
      spdlog::error("[WASI-NN] MLX backend: No output found."sv);
      return ErrNo::InvalidArgument;
    }
  } else if (GraphRef.ModelArch == "tts") {
    auto *Output = std::get_if<AudioOutput>(&CxtRef.Outputs);
    if (Output == nullptr) {
      spdlog::error("[WASI-NN] MLX backend: No output found."sv);
      return ErrNo::InvalidArgument;
    }
    BytesWritten = static_cast<uint32_t>(Output->Audio.size());
    if (OutBuffer.size() < Output->Audio.size()) {
      spdlog::error("[WASI-NN] MLX backend: output buffer too small, "
                    "need {} bytes but got {}."sv,
                    Output->Audio.size(), OutBuffer.size());
      return ErrNo::TooLarge;
    }
    std::copy_n(Output->Audio.data(), Output->Audio.size(), OutBuffer.data());
  } else {
    spdlog::error(
        "[WASI-NN] MLX backend: Model architecture {} not supported."sv,
        GraphRef.ModelArch);
    return ErrNo::InvalidArgument;
  }
  return WASINN::ErrNo::Success;
}

Expect<WASINN::ErrNo> compute(WasiNNEnvironment &, WASINN::Graph &G,
                              WASINN::Context &C) noexcept {
  auto &CxtRef = C.get<Context>();
  auto &GraphRef = G.get<Graph>();

  const auto Start{std::chrono::steady_clock::now()};
  size_t TokenListSize = 0;

  if (GraphRef.ModelArch == "llm" && GraphRef.Tok == nullptr) {
    spdlog::error("[WASI-NN] MLX backend: Tokenizer not loaded."sv);
    return ErrNo::InvalidArgument;
  }
  if (GraphRef.EnableDebugLog) {
    spdlog::info("[WASI-NN] MLX backend: compute"sv);
  }
  if (GraphRef.ModelArch == "llm") {
    auto Result =
        std::dynamic_pointer_cast<llm::Transformer>(GraphRef.Model)
            ->generate(std::get<LLMInput>(CxtRef.Inputs).Prompt,
                       GraphRef.Prmopt, GraphRef.MaxToken, false, GraphRef.Tok);
    CxtRef.Outputs = LLMOutput({Result.Answer});
    TokenListSize = Result.TokenList.size();
  } else if (GraphRef.ModelArch == "vlm") {
    auto &Input = std::get<VLMInput>(CxtRef.Inputs);
    if (Input.Mask.size() > 0 &&
        !mx::any(mx::not_equal(Input.Mask, mx::array(0))).item<bool>()) {
      spdlog::error(
          "[WASI-NN] MLX backend: The attention mask has no unmasked tokens."sv);
      return ErrNo::InvalidArgument;
    }
    std::map<std::string, std::variant<mx::array, int, float, std::string>>
        Kwargs;
    Kwargs.insert({"input_ids", Input.Prompt});
    Kwargs.insert({"pixel_values", Input.Pixel});
    Kwargs.insert({"mask", Input.Mask});
    auto TokenList = std::dynamic_pointer_cast<gemma3::Model>(GraphRef.Model)
                         ->generate({}, std::nullopt, false, Kwargs);
    auto TokenArray =
        mx::array(TokenList.data(), {static_cast<int>(TokenList.size())});
    CxtRef.Outputs = VLMOutput({TokenArray});
    TokenListSize = TokenList.size();
  } else if (GraphRef.ModelArch == "whisper") {
    CxtRef.Outputs = whisper::transcribe(
        std::get<WhisperInput>(CxtRef.Inputs).Audio,
        std::dynamic_pointer_cast<whisper::Whisper>(GraphRef.Model), false);
  } else if (GraphRef.ModelArch == "tts") {
    // A failed compute must not leave the audio of the previous one.
    CxtRef.Outputs = std::monostate{};
    auto Model = std::dynamic_pointer_cast<qwen3_tts::Qwen3TTS>(GraphRef.Model);
    const auto &Input = std::get<qwen3_tts::Request>(CxtRef.Inputs);
    if (Input.Text.empty()) {
      spdlog::error("[WASI-NN] MLX backend: The input text is empty."sv);
      return ErrNo::InvalidArgument;
    }
    std::vector<float> Samples;
    try {
      if (GraphRef.Seed) {
        mx::random::seed(*GraphRef.Seed);
      }
      mx::array Wave = Model->synthesize(Input);
      mx::eval(Wave);
      if (Wave.ndim() != 1 || Wave.size() == 0) {
        // synthesize() has logged the reason.
        return ErrNo::InvalidArgument;
      }
      Wave = mx::contiguous(mx::astype(Wave, mx::float32));
      mx::eval(Wave);
      Samples.assign(Wave.data<float>(), Wave.data<float>() + Wave.size());
    } catch (const std::exception &E) {
      spdlog::error("[WASI-NN] MLX backend: Speech generation failed: {}"sv,
                    E.what());
      return ErrNo::RuntimeError;
    }
    AudioOutput Output;
    Output.Audio =
        encodePcm16(Samples, static_cast<uint32_t>(Model->sampleRate()),
                    !GraphRef.RawAudio);
    if (Output.Audio.empty()) {
      spdlog::error("[WASI-NN] MLX backend: The generated audio exceeds the "
                    "maximum output size."sv);
      return ErrNo::TooLarge;
    }
    if (GraphRef.EnableDebugLog) {
      spdlog::info("[WASI-NN] MLX backend: Generated {} s of audio."sv,
                   static_cast<double>(Samples.size()) / Model->sampleRate());
    }
    CxtRef.Outputs = std::move(Output);
  } else {
    spdlog::error(
        "[WASI-NN] MLX backend: Model architecture {} not supported."sv,
        GraphRef.ModelArch);
    return ErrNo::InvalidArgument;
  }
  const auto End{std::chrono::steady_clock::now()};
  const std::chrono::duration<double> ElapsedSeconds{End - Start};
  // Text-to-speech reports the generated audio length instead of tokens.
  if (GraphRef.EnableDebugLog && GraphRef.ModelArch != "tts") {
    spdlog::info("[WASI-NN] MLX backend: Generate {} tokens."sv, TokenListSize);
    spdlog::info("Elapsed time: {} s. TPS: {}."sv, ElapsedSeconds.count(),
                 TokenListSize / ElapsedSeconds.count());
  }
  return WASINN::ErrNo::Success;
}
#else
namespace {
Expect<WASINN::ErrNo> reportBackendNotSupported() noexcept {
  spdlog::error("[WASI-NN] MLX backend is not built. use "
                "-WASMEDGE_PLUGIN_WASI_NN_BACKEND=\"MLX\" to build it."sv);
  return WASINN::ErrNo::InvalidArgument;
}
} // namespace

Expect<WASINN::ErrNo> load(WASINN::WasiNNEnvironment &, WASINN::Graph &,
                           Span<const Span<uint8_t>>, WASINN::Device) noexcept {
  return reportBackendNotSupported();
}
Expect<WASINN::ErrNo> initExecCtx(WASINN::WasiNNEnvironment &, WASINN::Graph &,
                                  WASINN::Context &) noexcept {
  return reportBackendNotSupported();
}
Expect<WASINN::ErrNo> setInput(WASINN::WasiNNEnvironment &, WASINN::Graph &,
                               WASINN::Context &, uint32_t,
                               const TensorData &) noexcept {
  return reportBackendNotSupported();
}
Expect<WASINN::ErrNo> getOutput(WASINN::WasiNNEnvironment &, WASINN::Graph &,
                                WASINN::Context &, uint32_t, Span<uint8_t>,
                                uint32_t &) noexcept {
  return reportBackendNotSupported();
}
Expect<WASINN::ErrNo> compute(WASINN::WasiNNEnvironment &, WASINN::Graph &,
                              WASINN::Context &) noexcept {
  return reportBackendNotSupported();
}
#endif

} // namespace WasmEdge::Host::WASINN::MLX
