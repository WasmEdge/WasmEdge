// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "fixtures.h"

#include "common/configure.h"
#include "fixtures/agentwat.h"
#include "fixtures/providerwat.h"
#include "fixtures/toolswat.h"
#include "loader/serialize.h"
#include "wat/parser.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace WasmEdge {
namespace Agent {
namespace AgentTest {

namespace {

#include "fixtures/agentfixtures.inc"

using namespace std::literals;

void replaceAll(std::string &Text, std::string_view From, std::string_view To) {
  for (size_t At = Text.find(From); At != std::string::npos;
       At = Text.find(From, At + To.size())) {
    Text.replace(At, From.size(), To);
  }
}

void appendU32(std::vector<Byte> &Out, size_t Value) {
  for (; Value >= 0x80; Value >>= 7) {
    Out.push_back(static_cast<Byte>(Value | 0x80));
  }
  Out.push_back(static_cast<Byte>(Value));
}

// Puts the core module Wat into Shell, in place of its empty core module.
std::vector<Byte> fill(Span<const Byte> Shell, std::string_view Wat) {
  constexpr std::array<Byte, 10> Empty{0x01, 0x08, 0x00, 0x61, 0x73,
                                       0x6d, 0x01, 0x00, 0x00, 0x00};
  const auto At =
      std::search(Shell.begin(), Shell.end(), Empty.begin(), Empty.end());
  if (At == Shell.end()) {
    ADD_FAILURE() << "the shell has no empty core module";
    return {};
  }
  auto Module = WAT::parseWat(Wat, Configure());
  if (!Module) {
    ADD_FAILURE() << "the WAT does not parse: " << Module.error();
    return {};
  }
  auto Core = Loader::Serializer().serializeModule(*Module);
  if (!Core) {
    ADD_FAILURE() << "the module does not serialize: " << Core.error();
    return {};
  }
  std::vector<Byte> Out(Shell.begin(), At);
  Out.push_back(0x01);
  appendU32(Out, Core->size());
  Out.insert(Out.end(), Core->begin(), Core->end());
  Out.insert(Out.end(), At + Empty.size(), Shell.end());
  return Out;
}

// Where option<effort> is in the parameters of run.
struct EffortLayout {
  std::string_view Variant;
  std::string_view Option;
  std::string_view Case;
  std::string_view Text;
  std::string_view TextLength;
};

std::vector<Byte> makeAgent(Span<const Byte> Shell, std::string_view Version,
                            const EffortLayout &Effort,
                            std::string Wat = std::string(AgentWat)) {
  replaceAll(Wat, "@VERSION@"sv, Version);
  replaceAll(Wat, "@EFFORT_VARIANT@"sv, Effort.Variant);
  replaceAll(Wat, "@EFFORT_OPT@"sv, Effort.Option);
  replaceAll(Wat, "@EFFORT_CASE@"sv, Effort.Case);
  replaceAll(Wat, "@EFFORT_TEXT@"sv, Effort.Text);
  replaceAll(Wat, "@EFFORT_TEXT_LEN@"sv, Effort.TextLength);
  return fill(Shell, Wat);
}

std::vector<Byte> makeProvider(Span<const Byte> Shell, std::string_view Version,
                               std::string Wat = std::string(ProviderWat)) {
  replaceAll(Wat, "@VERSION@"sv, Version);
  return fill(Shell, Wat);
}

} // namespace

// On 0.4 effort is an enum with its case at 97.
Span<const Byte> agentFixture04() {
  static const auto Wasm =
      makeAgent(AgentShell04, "0.4.7"sv, {"0"sv, "96"sv, "97"sv, "0"sv, "0"sv});
  return Wasm;
}

// On 0.5 effort is a variant with its case at 100, and the string of other at
// 104.
Span<const Byte> agentFixture05() {
  static const auto Wasm = makeAgent(
      AgentShell05, "0.5.0"sv, {"1"sv, "96"sv, "100"sv, "104"sv, "108"sv});
  return Wasm;
}

Span<const Byte> loopingAgent() {
  constexpr auto Memory = R"((memory (export "memory") 1))"sv;
  static const auto Wasm = [&]() {
    std::string Wat(AgentWat);
    replaceAll(Wat, Memory,
               std::string(Memory) +
                   " (func $spin (loop $l (br $l))) (start $spin)");
    return makeAgent(AgentShell05, "0.5.0"sv,
                     {"1"sv, "96"sv, "100"sv, "104"sv, "108"sv}, Wat);
  }();
  return Wasm;
}

// The labels of the chat-options are a list at 2264 on 0.4. It gets the one
// label at 2900, whose strings are at 2916.
Span<const Byte> labellingAgent() {
  constexpr auto Memory = R"((memory (export "memory") 1))"sv;
  static const auto Wasm = [&]() {
    std::string Wat(AgentWat);
    replaceAll(Wat, Memory, std::string(Memory) + R"(
  (data (i32.const 2264) "\54\0b\00\00\01\00\00\00")
  (data (i32.const 2900) "\64\0b\00\00\06\00\00\00\64\0b\00\00\06\00\00\00")
  (data (i32.const 2916) "SECRET"))");
    return makeAgent(AgentShell04, "0.4.7"sv,
                     {"0"sv, "96"sv, "97"sv, "0"sv, "0"sv}, Wat);
  }();
  return Wasm;
}

Span<const Byte> tooNewAgent() { return TooNewAgent; }

Span<const Byte> wrongCompact() { return WrongCompact; }

Span<const Byte> provider04() {
  static const auto Wasm = makeProvider(ProviderShell04, "0.4.7"sv);
  return Wasm;
}

Span<const Byte> provider05() {
  static const auto Wasm = makeProvider(ProviderShell05, "0.5.0"sv);
  return Wasm;
}

Span<const Byte> failingProvider() {
  constexpr auto Memory = R"((memory (export "memory") 1))"sv;
  constexpr auto Listed = R"((call $list-return (i32.const 0) (i32.const 1024))"
                          R"( (i32.const 2)
      (i32.const 0)))"sv;
  static const auto Wasm = [&]() {
    std::string Wat(ProviderWat);
    replaceAll(Wat, Memory,
               std::string(Memory) + R"( (data (i32.const 96) "SECRET"))");
    replaceAll(Wat, Listed,
               "(call $list-return (i32.const 1) (i32.const 2) (i32.const 96) "
               "(i32.const 6))"sv);
    return makeProvider(ProviderShell04, "0.4.7"sv, Wat);
  }();
  return Wasm;
}

Span<const Byte> toolsKit() {
  static const auto Wasm = fill(ToolsShell, ToolsWat);
  return Wasm;
}

Span<const Byte> toolsDocs() { return ToolsDocs; }

} // namespace AgentTest
} // namespace Agent
} // namespace WasmEdge
