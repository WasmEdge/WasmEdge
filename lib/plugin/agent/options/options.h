// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "experimental/expected.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace WasmEdge {
namespace Agent {

struct ServeAddress;

enum class Provider { OpenAI, Anthropic };

struct ModelBinding {
  std::string Alias;
  Provider Kind;
  std::string Model;
  std::optional<std::string> Url;
};

enum class ResponseFormat : uint8_t {
  Text = 1,
  JsonObject = 2,
  JsonSchema = 4
};

// The API of an openai model. Auto is Responses first, then the fallback to
// Chat Completions.
enum class OpenAIApi : uint8_t { Auto, Responses, Chat };

struct ModelInfo {
  std::optional<uint32_t> ContextLength;
  std::optional<uint32_t> MaxOutput;
  std::optional<uint8_t> ResponseFormats; // bit set of ResponseFormat
  std::optional<bool> Reasoning;
  std::optional<OpenAIApi> Api;
};

struct DirGrant {
  std::string HostDir;
  std::string GuestDir;
  bool ReadOnly = false;
};

struct ToolSpec {
  std::string Path;
  std::optional<std::string> Docs;
  std::vector<std::string> AllowHosts;
  std::vector<DirGrant> Dirs;
  /// What the guest prints is thrown away.
  bool DiscardOutput = false;
};

struct AgentOptions {
  std::string AgentPath;
  std::optional<std::string> Message;
  std::vector<ModelBinding> Models;
  std::map<std::string, ModelInfo> Infos; // by alias
  std::vector<ToolSpec> Tools;
  std::string Session = "default";
  std::filesystem::path SessionDir;
  bool NewSession = false;
  std::optional<std::string> RunId;
  std::optional<std::string> Instructions;
  std::optional<uint32_t> MaxSteps;
  std::optional<uint64_t> MaxTotalTokens;
  std::optional<uint64_t> MaxDurationSeconds;
  std::optional<std::string> Effort;
  bool Compact = false;
  bool JsonEvents = false;
  bool ShowReasoning = false;
  /// What the guest prints is thrown away.
  bool DiscardOutput = false;
};

inline constexpr std::array<std::string_view, 6> KnownEfforts = {
    "minimal", "low", "medium", "high", "xhigh", "maximum"};

/// Parse one --model value: ALIAS=PROVIDER:MODEL[@URL].
cxx20::expected<ModelBinding, std::string> parseModelSpec(std::string_view Arg);

/// Apply one --model-info value: ALIAS:KEY=VALUE.
cxx20::expected<void, std::string> applyModelInfo(std::string_view Arg,
                                                  AgentOptions &Options);

/// Parse one --tool value: PATH[,KEY=VALUE]...
cxx20::expected<ToolSpec, std::string> parseToolSpec(std::string_view Arg);

/// Parse the --serve value: HOST:PORT or [IPV6]:PORT.
cxx20::expected<ServeAddress, std::string>
parseServeAddress(std::string_view Arg);

bool isValidSessionName(std::string_view Name) noexcept;

std::optional<std::filesystem::path>
defaultSessionDir(std::optional<std::string_view> XdgStateHome,
                  std::optional<std::string_view> Home);

} // namespace Agent
} // namespace WasmEdge
