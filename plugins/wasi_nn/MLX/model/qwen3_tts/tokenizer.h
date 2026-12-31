// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "host/filesystem.h"

#include <memory>
#include <string>
#include <tokenizers_cpp.h>

namespace WasmEdge::Host::WASINN::MLX {

namespace qwen3_tts {

// Builds the Qwen2 tokenizer.json (as transformers' Qwen2Converter does)
// from the contents of vocab.json, merges.txt and tokenizer_config.json
// (for the added tokens), since the Qwen3-TTS checkpoints ship only those
// files. Throws std::runtime_error on missing or malformed input.
std::string buildQwen2TokenizerJson(const std::string &Vocab,
                                    const std::string &Merges,
                                    const std::string &TokenizerConfig);

// Creates the tokenizer from the contents of a tokenizer.json. Throws
// std::runtime_error if the JSON is empty or malformed.
std::unique_ptr<tokenizers::Tokenizer>
tokenizerFromJson(const std::string &TokenizerJson);

// Loads the text tokenizer from Path, read through FS: either a
// tokenizer.json file, or a checkpoint directory, using its tokenizer.json if
// present and otherwise vocab.json, merges.txt and tokenizer_config.json.
// Throws std::runtime_error on missing or malformed files.
std::unique_ptr<tokenizers::Tokenizer>
loadQwen2Tokenizer(const std::string &Path, const Host::FileSystem *FS);

} // namespace qwen3_tts
} // namespace WasmEdge::Host::WASINN::MLX
