// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "core/http.h"
#include "core/inference.h"
#include "experimental/expected.hpp"
#include "options/options.h"

#include <atomic>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace WasmEdge {
namespace Agent {

struct Credentials {
  std::optional<std::string> OpenAI, Anthropic;

  static Credentials fromEnvironment();
};

// How a model calls tools through the OpenAI chat completions API.
enum class ChatTools : uint8_t {
  // At every effort.
  Any,
  // Only with the effort none.
  NoEffort,
  // Not at all; the model needs the Responses API.
  Never
};

struct ModelTraits {
  bool ThinkingAdaptive = true;
  bool ThinkingOff = true;
  bool ThinkingOffAtHighOnly = false;
  bool ThinkingBudget = true;
  bool ForcedToolChoice = true;
  bool MidSystem = true;
  bool Sampling = true;
  ChatTools Tools = ChatTools::Any;
  // The efforts for chat completions, and for Anthropic.
  std::vector<std::string> Efforts;
  // OpenAI only.
  std::vector<std::string> ResponsesEfforts;
};

struct ModelHandle {
  ModelBinding Binding;
  Url Endpoint;
  // OpenAI only: the base path with /responses.
  Url ResponsesEndpoint;
  // OpenAI only: the host is not api.openai.com or a host under it.
  bool CustomServer = false;
  ModelDescription Description;
  ModelTraits Traits;
  std::optional<std::string> Key;
  // OpenAI only.
  OpenAIApi Api = OpenAIApi::Auto;
  // With Auto: later calls of the alias use Chat Completions. Shared by all
  // handles of the alias.
  std::shared_ptr<std::atomic<bool>> ChatOnly;

  // Whether the next call uses the Responses API.
  bool usesResponses() const noexcept;
};

class ModelRegistry {
public:
  ModelRegistry(std::vector<ModelBinding> Bindings,
                std::map<std::string, ModelInfo> Infos, Credentials Keys);

  cxx20::expected<std::shared_ptr<const ModelHandle>, OpenError>
  open(std::string_view Alias) const;
  cxx20::expected<ModelDescription, OpenError>
  describe(std::string_view Alias) const;

private:
  cxx20::expected<std::shared_ptr<ModelHandle>, OpenError>
  build(std::string_view Alias, bool NeedKey) const;

  std::vector<ModelBinding> Bindings;
  std::map<std::string, ModelInfo> Infos;
  Credentials Keys;
  // The ChatOnly flag of each alias. Copies of the registry share them.
  std::map<std::string, std::shared_ptr<std::atomic<bool>>> ChatOnly;
};

} // namespace Agent
} // namespace WasmEdge
