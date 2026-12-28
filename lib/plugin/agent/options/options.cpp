// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "options/options.h"
#include "host/wasi/component/network.h"
#include "serve/httpserver.h"

#include <algorithm>
#include <charconv>
#include <fmt/format.h>

using namespace std::literals;

namespace WasmEdge {
namespace Agent {

namespace {

cxx20::unexpected<std::string> fail(std::string Message) {
  return cxx20::unexpected<std::string>(std::move(Message));
}

std::vector<std::string_view> split(std::string_view Text, char Sep) {
  std::vector<std::string_view> Parts;
  size_t Begin = 0;
  while (true) {
    const size_t End = Text.find(Sep, Begin);
    if (End == std::string_view::npos) {
      Parts.push_back(Text.substr(Begin));
      return Parts;
    }
    Parts.push_back(Text.substr(Begin, End - Begin));
    Begin = End + 1;
  }
}

bool startsWith(std::string_view Text, std::string_view Prefix) {
  return Text.substr(0, Prefix.size()) == Prefix;
}

cxx20::expected<uint32_t, std::string> parseU32(std::string_view Key,
                                                std::string_view Value) {
  uint32_t Result = 0;
  const char *End = Value.data() + Value.size();
  auto [Ptr, Ec] = std::from_chars(Value.data(), End, Result);
  if (Value.empty() || Ec != std::errc() || Ptr != End) {
    return fail(fmt::format("{} needs a 32-bit unsigned number, got '{}'"sv,
                            Key, Value));
  }
  return Result;
}

} // namespace

cxx20::expected<ModelBinding, std::string>
parseModelSpec(std::string_view Arg) {
  const size_t Eq = Arg.find('=');
  if (Eq == std::string_view::npos || Eq == 0) {
    return fail(
        fmt::format("--model needs ALIAS=PROVIDER:MODEL, got '{}'"sv, Arg));
  }
  ModelBinding Binding;
  Binding.Alias = std::string(Arg.substr(0, Eq));
  const std::string_view Spec = Arg.substr(Eq + 1);
  const size_t Colon = Spec.find(':');
  if (Colon == std::string_view::npos) {
    return fail(
        fmt::format("--model needs ALIAS=PROVIDER:MODEL, got '{}'"sv, Arg));
  }
  const std::string_view ProviderName = Spec.substr(0, Colon);
  if (ProviderName == "openai"sv) {
    Binding.Kind = Provider::OpenAI;
  } else if (ProviderName == "anthropic"sv) {
    Binding.Kind = Provider::Anthropic;
  } else {
    return fail(fmt::format(
        "unknown provider '{}' in --model, use openai or anthropic"sv,
        ProviderName));
  }
  std::string_view Rest = Spec.substr(Colon + 1);
  for (size_t At = Rest.rfind('@'); At != std::string_view::npos;
       At = At == 0 ? std::string_view::npos : Rest.rfind('@', At - 1)) {
    const std::string_view Tail = Rest.substr(At + 1);
    if (startsWith(Tail, "http://"sv) || startsWith(Tail, "https://"sv)) {
      Binding.Url = std::string(Tail);
      Rest = Rest.substr(0, At);
      break;
    }
  }
  if (Rest.empty()) {
    return fail(fmt::format("--model '{}' has an empty model name"sv, Arg));
  }
  Binding.Model = std::string(Rest);
  return Binding;
}

cxx20::expected<void, std::string> applyModelInfo(std::string_view Arg,
                                                  AgentOptions &Options) {
  const size_t Colon = Arg.find(':');
  const size_t Eq =
      Colon == std::string_view::npos ? Colon : Arg.find('=', Colon + 1);
  if (Colon == std::string_view::npos || Eq == std::string_view::npos) {
    return fail(
        fmt::format("--model-info needs ALIAS:KEY=VALUE, got '{}'"sv, Arg));
  }
  const std::string Alias(Arg.substr(0, Colon));
  const std::string_view Key = Arg.substr(Colon + 1, Eq - Colon - 1);
  const std::string_view Value = Arg.substr(Eq + 1);
  const auto Bound =
      std::find_if(Options.Models.begin(), Options.Models.end(),
                   [&](const auto &Model) { return Model.Alias == Alias; });
  if (Bound == Options.Models.end()) {
    return fail(
        fmt::format("--model-info names '{}', which has no --model"sv, Alias));
  }
  ModelInfo &Info = Options.Infos[Alias];
  auto Twice = [&]() {
    return fail(
        fmt::format("--model-info sets {} of '{}' twice"sv, Key, Alias));
  };
  if (Key == "context-length"sv || Key == "max-output"sv) {
    auto &Slot = Key == "max-output"sv ? Info.MaxOutput : Info.ContextLength;
    if (Slot) {
      return Twice();
    }
    auto Number = parseU32(Key, Value);
    if (!Number) {
      return fail(Number.error());
    }
    Slot = *Number;
  } else if (Key == "response-formats"sv) {
    if (Info.ResponseFormats) {
      return Twice();
    }
    uint8_t Bits = 0;
    if (!Value.empty()) {
      for (std::string_view Item : split(Value, ',')) {
        if (Item == "text"sv) {
          Bits |= static_cast<uint8_t>(ResponseFormat::Text);
        } else if (Item == "json-object"sv) {
          Bits |= static_cast<uint8_t>(ResponseFormat::JsonObject);
        } else if (Item == "json-schema"sv) {
          Bits |= static_cast<uint8_t>(ResponseFormat::JsonSchema);
        } else {
          return fail(fmt::format("unknown response format '{}'"sv, Item));
        }
      }
    }
    Info.ResponseFormats = Bits;
  } else if (Key == "reasoning"sv) {
    if (Info.Reasoning) {
      return Twice();
    }
    if (Value != "true"sv && Value != "false"sv) {
      return fail(
          fmt::format("reasoning needs true or false, got '{}'"sv, Value));
    }
    Info.Reasoning = Value == "true"sv;
  } else if (Key == "api"sv) {
    if (Bound->Kind != Provider::OpenAI) {
      return fail(fmt::format(
          "api is only for openai models, '{}' is not one"sv, Alias));
    }
    if (Info.Api) {
      return Twice();
    }
    if (Value == "auto"sv) {
      Info.Api = OpenAIApi::Auto;
    } else if (Value == "responses"sv) {
      Info.Api = OpenAIApi::Responses;
    } else if (Value == "chat"sv) {
      Info.Api = OpenAIApi::Chat;
    } else {
      return fail(
          fmt::format("api needs auto, responses or chat, got '{}'"sv, Value));
    }
  } else {
    return fail(fmt::format("unknown --model-info key '{}'"sv, Key));
  }
  return {};
}

cxx20::expected<ToolSpec, std::string> parseToolSpec(std::string_view Arg) {
  const auto Parts = split(Arg, ',');
  ToolSpec Tool;
  if (Parts.front().empty()) {
    return fail("--tool needs a path"s);
  }
  Tool.Path = std::string(Parts.front());
  for (size_t I = 1; I < Parts.size(); ++I) {
    const std::string_view Part = Parts[I];
    const size_t Eq = Part.find('=');
    if (Eq == std::string_view::npos) {
      return fail(fmt::format("--tool option '{}' needs KEY=VALUE"sv, Part));
    }
    const std::string_view Key = Part.substr(0, Eq);
    const std::string_view Value = Part.substr(Eq + 1);
    if (Key == "docs"sv) {
      if (Value.empty() || Tool.Docs) {
        return fail(Tool.Docs ? "--tool gives docs twice"s
                              : "--tool docs needs a path"s);
      }
      Tool.Docs = std::string(Value);
    } else if (Key == "allow-host"sv) {
      Host::WasiComponent::NetworkPolicy Policy;
      if (!Policy.allowOnly({std::string(Value)})) {
        return fail(fmt::format("--tool allow-host refuses '{}'"sv, Value));
      }
      Tool.AllowHosts.emplace_back(Value);
    } else if (Key == "dir"sv) {
      auto Fields = split(Value, ':');
      DirGrant Grant;
      if (Fields.back() == "ro"sv) {
        Grant.ReadOnly = true;
        Fields.pop_back();
      }
      if (Fields.empty() || Fields.size() > 2 || Fields.front().empty() ||
          (Fields.size() == 2 && Fields.back().empty())) {
        return fail(fmt::format(
            "--tool dir needs HOST_DIR[:GUEST_DIR][:ro], got '{}'"sv, Value));
      }
      Grant.HostDir = std::string(Fields.front());
      Grant.GuestDir = std::string(Fields.back());
      Tool.Dirs.push_back(std::move(Grant));
    } else {
      return fail(fmt::format("unknown --tool key '{}'"sv, Key));
    }
  }
  return Tool;
}

cxx20::expected<ServeAddress, std::string>
parseServeAddress(std::string_view Arg) {
  const auto Bad = [Arg]() {
    return fail(
        fmt::format("--serve needs HOST:PORT or [IPV6]:PORT, got '{}'"sv, Arg));
  };
  const size_t Colon = Arg.rfind(':');
  if (Colon == std::string_view::npos) {
    return Bad();
  }
  std::string_view Host = Arg.substr(0, Colon);
  const bool Bracketed =
      Host.size() > 2 && Host.front() == '[' && Host.back() == ']';
  if (Bracketed) {
    Host = Host.substr(1, Host.size() - 2);
  }
  if (Host.empty() || Host.find_first_of("[]"sv) != std::string_view::npos ||
      Bracketed != (Host.find(':') != std::string_view::npos)) {
    return Bad();
  }
  const std::string_view Digits = Arg.substr(Colon + 1);
  const char *End = Digits.data() + Digits.size();
  ServeAddress Address;
  Address.Host = std::string(Host);
  const auto [Ptr, Ec] = std::from_chars(Digits.data(), End, Address.Port);
  if (Ec != std::errc() || Ptr != End) {
    return Bad();
  }
  return Address;
}

bool isValidSessionName(std::string_view Name) noexcept {
  if (Name.empty() || Name.size() > 128 || Name == "."sv ||
      Name.find(".."sv) != std::string_view::npos) {
    return false;
  }
  for (const char C : Name) {
    const bool Ok = (C >= 'a' && C <= 'z') || (C >= 'A' && C <= 'Z') ||
                    (C >= '0' && C <= '9') || C == '.' || C == '_' || C == '-';
    if (!Ok) {
      return false;
    }
  }
  return true;
}

std::optional<std::filesystem::path>
defaultSessionDir(std::optional<std::string_view> XdgStateHome,
                  std::optional<std::string_view> Home) {
  if (XdgStateHome && !XdgStateHome->empty()) {
    std::filesystem::path Base(*XdgStateHome);
    if (Base.is_absolute()) {
      return Base / "wasmedge" / "agent";
    }
  }
  if (Home && !Home->empty()) {
    std::filesystem::path Base(*Home);
#if defined(__APPLE__)
    return Base / "Library" / "Application Support" / "wasmedge" / "agent";
#else
    return Base / ".local" / "state" / "wasmedge" / "agent";
#endif
  }
  return std::nullopt;
}

} // namespace Agent
} // namespace WasmEdge
