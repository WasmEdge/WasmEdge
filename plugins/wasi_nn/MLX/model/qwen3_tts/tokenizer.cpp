// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "model/qwen3_tts/tokenizer.h"
#include "model/utils.h"
#include "simdjson.h"
#include "spdlog/spdlog.h"
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace WasmEdge::Host::WASINN::MLX {

namespace qwen3_tts {
namespace {

std::string jsonEscape(std::string_view S) {
  std::string Out;
  Out.reserve(S.size() + 2);
  Out.push_back('"');
  for (char Ch : S) {
    const auto U = static_cast<unsigned char>(Ch);
    if (Ch == '"' || Ch == '\\') {
      Out.push_back('\\');
      Out.push_back(Ch);
    } else if (U < 0x20) {
      char Buf[8];
      std::snprintf(Buf, sizeof(Buf), "\\u%04x", U);
      Out += Buf;
    } else {
      Out.push_back(Ch);
    }
  }
  Out.push_back('"');
  return Out;
}

const char *boolStr(bool B) { return B ? "true" : "false"; }

// Qwen2 pre-tokenizer split pattern, JSON-escaped.
constexpr const char *Qwen2Pattern =
    R"RE((?i:'s|'t|'re|'ve|'m|'ll|'d)|[^\\r\\n\\p{L}\\p{N}]?\\p{L}+|\\p{N}| ?[^\\s\\p{L}\\p{N}]+[\\r\\n]*|\\s*[\\r\\n]+|\\s+(?!\\S)|\\s+)RE";

constexpr const char *ByteLevel =
    R"({"type":"ByteLevel","add_prefix_space":false,"trim_offsets":false,"use_regex":false})";

} // namespace

std::string buildQwen2TokenizerJson(const std::string &Vocab,
                                    const std::string &Merges,
                                    const std::string &TokenizerConfig) {
  // Both files are required: an empty vocab is invalid JSON for the Rust
  // tokenizer (which aborts instead of reporting it), and without merges
  // BPE silently splits every word into bytes.
  if (Vocab.empty() || Merges.empty()) {
    throw std::runtime_error(
        "qwen3_tts: vocab.json and merges.txt are required when there is no "
        "tokenizer.json");
  }

  simdjson::dom::parser Parser;
  simdjson::dom::element Config;
  if (Parser.parse(TokenizerConfig).get(Config)) {
    throw std::runtime_error(
        "qwen3_tts: could not parse tokenizer_config.json");
  }

  // The Rust tokenizer ignores the ids of added tokens and numbers them in
  // order after the vocabulary, so they are written sorted by id;
  // tokenizerFromJson() rejects ids that this numbering cannot give.
  std::vector<std::pair<uint32_t, std::string>> AddedTokens;
  auto Added = Config["added_tokens_decoder"].get_object();
  if (!Added.error()) {
    for (auto Field : Added.value()) {
      uint32_t Id = 0;
      const std::string_view Key = Field.key;
      const auto [End, Ec] =
          std::from_chars(Key.data(), Key.data() + Key.size(), Id);
      simdjson::dom::object Tok;
      std::string_view Content;
      if (Ec != std::errc() || End != Key.data() + Key.size() ||
          Field.value.get_object().get(Tok) ||
          Tok["content"].get_string().get(Content)) {
        throw std::runtime_error(
            "qwen3_tts: invalid added_tokens_decoder entry in "
            "tokenizer_config.json");
      }
      auto Flag = [&](const char *Name) {
        auto R = Tok[Name].get_bool();
        return !R.error() && R.value();
      };
      std::ostringstream Entry;
      Entry << R"({"id":)" << Id << R"(,"content":)" << jsonEscape(Content)
            << R"(,"single_word":)" << boolStr(Flag("single_word"))
            << R"(,"lstrip":)" << boolStr(Flag("lstrip")) << R"(,"rstrip":)"
            << boolStr(Flag("rstrip")) << R"(,"normalized":)"
            << boolStr(Flag("normalized")) << R"(,"special":)"
            << boolStr(Flag("special")) << "}";
      AddedTokens.emplace_back(Id, Entry.str());
    }
  }
  std::sort(AddedTokens.begin(), AddedTokens.end());

  std::ostringstream Out;
  Out << R"({"version":"1.0","truncation":null,"padding":null,"added_tokens":[)";
  for (size_t I = 0; I < AddedTokens.size(); ++I) {
    Out << (I ? "," : "") << AddedTokens[I].second;
  }
  Out << R"(],"normalizer":{"type":"NFC"},)"
      << R"("pre_tokenizer":{"type":"Sequence","pretokenizers":[)"
      << R"({"type":"Split","pattern":{"Regex":")" << Qwen2Pattern
      << R"("},"behavior":"Isolated","invert":false},)" << ByteLevel << "]},"
      << R"("post_processor":)" << ByteLevel << R"(,"decoder":)" << ByteLevel
      << R"(,"model":{"type":"BPE","dropout":null,"unk_token":null,)"
      << R"("continuing_subword_prefix":"","end_of_word_suffix":"",)"
      << R"("fuse_unk":false,"byte_fallback":false,"vocab":)" << Vocab
      << R"(,"merges":[)";
  std::istringstream Lines(Merges);
  std::string Line;
  bool First = true;
  while (std::getline(Lines, Line)) {
    if (!Line.empty() && Line.back() == '\r') {
      Line.pop_back();
    }
    if (Line.empty() || Line.rfind("#version", 0) == 0) {
      continue;
    }
    Out << (First ? "" : ",") << jsonEscape(Line);
    First = false;
  }
  Out << "]}}";
  return Out.str();
}

// tokenizers-cpp unwraps its JSON parse in Rust and aborts the process on
// failure, so obviously broken input (an empty or truncated file, a Git LFS
// pointer) is rejected here first. Field-level errors still reach Rust; that
// needs a fallible constructor in tokenizers-cpp.
std::unique_ptr<tokenizers::Tokenizer>
tokenizerFromJson(const std::string &TokenizerJson) {
  simdjson::dom::parser Parser;
  simdjson::dom::element Doc;
  if (TokenizerJson.empty() || Parser.parse(TokenizerJson).get(Doc) ||
      !Doc.is_object() || !Doc["model"].is_object()) {
    throw std::runtime_error(
        "qwen3_tts: the tokenizer is not a valid tokenizer definition");
  }
  auto Tokenizer = tokenizers::Tokenizer::FromBlobJSON(TokenizerJson);
  // The prompt embeds the special tokens by the ids of the model, but the
  // Rust tokenizer numbers added tokens by itself: check that they agree.
  simdjson::dom::array Added;
  if (!Doc["added_tokens"].get_array().get(Added)) {
    for (auto Entry : Added) {
      int64_t Id = 0;
      std::string_view Content;
      if (Entry["id"].get_int64().get(Id) ||
          Entry["content"].get_string().get(Content)) {
        throw std::runtime_error(
            "qwen3_tts: the tokenizer has an invalid added token");
      }
      if (Tokenizer->TokenToId(std::string(Content)) != Id) {
        throw std::runtime_error(
            "qwen3_tts: added token " + std::string(Content) + " has id " +
            std::to_string(Tokenizer->TokenToId(std::string(Content))) +
            " in the tokenizer instead of " + std::to_string(Id) +
            "; the added token ids must follow the vocabulary without gaps");
      }
    }
  }
  return Tokenizer;
}

namespace {

// Whether the guest can open the file at Path.
bool canOpen(const std::string &Path, const Host::FileSystem *FS) noexcept {
  return FS != nullptr &&
         FS->open(Path, static_cast<__wasi_oflags_t>(0), __WASI_RIGHTS_FD_READ,
                  static_cast<__wasi_fdflags_t>(0))
             .has_value();
}

} // namespace

std::unique_ptr<tokenizers::Tokenizer>
loadQwen2Tokenizer(const std::string &Path, const Host::FileSystem *FS) {
  // A directory is recognized by the files in it, not by its name (it may
  // well be named "*.json"), nor by opening it: a preopened directory itself,
  // such as "/model" of --dir /model:<host path>, cannot be opened. Below a
  // file, these paths do not open.
  const std::string Dir = endsWith(Path, "/") ? Path : Path + "/";
  if (canOpen(Dir + "tokenizer.json", FS)) {
    return tokenizerFromJson(loadBytesFromFile(Dir + "tokenizer.json", FS));
  }
  if (canOpen(Dir + "vocab.json", FS)) {
    return tokenizerFromJson(buildQwen2TokenizerJson(
        loadBytesFromFile(Dir + "vocab.json", FS),
        loadBytesFromFile(Dir + "merges.txt", FS),
        loadBytesFromFile(Dir + "tokenizer_config.json", FS)));
  }
  return tokenizerFromJson(loadBytesFromFile(Path, FS));
}

} // namespace qwen3_tts
} // namespace WasmEdge::Host::WASINN::MLX
