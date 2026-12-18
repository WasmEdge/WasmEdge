// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/spec/spectest.cpp - Wasm test suites ----------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file parses and runs the Wasm test suites. The suites come from the
/// JSON that wast2json extracts, or directly from the .wast scripts through
/// the WAST parser of tree-sitter.
/// Test Suites: https://github.com/WebAssembly/testsuite
/// wast2json: https://webassembly.github.io/wabt/doc/wast2json.1.html
///
//===----------------------------------------------------------------------===//

#include "spectest.h"
#include "common/errcode.h"
#include "common/filesystem.h"
#include "json_parser.h"
#ifdef WASMEDGE_BUILD_WAT
#include "wast/parser.h"
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <string>
#include <utility>

namespace {

using namespace std::literals;
using namespace WasmEdge;

struct TestsuiteProposal {
  TestsuiteProposal(
      std::string_view P,
      const WasmEdge::Standard Std = WasmEdge::Standard::WASM_3,
      const std::vector<WasmEdge::Proposal> &EnableProps = {},
      const std::vector<WasmEdge::Proposal> &DisableProps = {},
      WasmEdge::SpecTest::TestMode M = WasmEdge::SpecTest::TestMode::All)
      : Path(P), Mode(M) {
    Conf.setWASMStandard(Std);
    for (const auto &Prop : EnableProps) {
      Conf.addProposal(Prop);
    }
    for (const auto &Prop : DisableProps) {
      Conf.removeProposal(Prop);
    }
    // Every runner loads the text modules of the suite through the loader,
    // so the experimental text format input is on for every folder.
    Conf.setEnableWAT(true);
  }

  std::string_view Path;
  WasmEdge::Configure Conf;
  WasmEdge::SpecTest::TestMode Mode = WasmEdge::SpecTest::TestMode::All;
};

static const TestsuiteProposal TestsuiteProposals[] = {
    // {folder, standard, proposals to turn on, proposals to turn off, modes}.
    // The defaults are WASM 3.0, no proposal change, and all the modes.
    {"wasm-1.0"sv, WasmEdge::Standard::WASM_1},
    {"wasm-2.0"sv, WasmEdge::Standard::WASM_2},
    {"wasm-3.0"sv, WasmEdge::Standard::WASM_3},
    {"wasm-3.0-bulk-memory"sv, WasmEdge::Standard::WASM_3},
    {"wasm-3.0-exceptions"sv, WasmEdge::Standard::WASM_3},
    {"wasm-3.0-gc"sv, WasmEdge::Standard::WASM_3},
    {"wasm-3.0-memory64"sv, WasmEdge::Standard::WASM_3},
    {"wasm-3.0-multi-memory"sv, WasmEdge::Standard::WASM_3},
    {"wasm-3.0-relaxed-simd"sv, WasmEdge::Standard::WASM_3},
    {"wasm-3.0-simd"sv, WasmEdge::Standard::WASM_3},
    {"threads"sv, WasmEdge::Standard::WASM_2, {Proposal::Threads}},
    {"wide-arithmetic"sv,
     WasmEdge::Standard::WASM_3,
     {Proposal::WideArithmetic}},
    // Currently, the component model supports only interpreter mode.
    {"component-model-async"sv,
     WasmEdge::Standard::WASM_3,
     {Proposal::Component, Proposal::Threads},
     {},
     WasmEdge::SpecTest::TestMode::Interpreter},
    {"component-model-binary"sv,
     WasmEdge::Standard::WASM_3,
     {Proposal::Component, Proposal::Threads},
     {},
     WasmEdge::SpecTest::TestMode::Interpreter},
    {"component-model-linking"sv,
     WasmEdge::Standard::WASM_3,
     {Proposal::Component, Proposal::Threads},
     {},
     WasmEdge::SpecTest::TestMode::Interpreter},
    {"component-model-resources"sv,
     WasmEdge::Standard::WASM_3,
     {Proposal::Component, Proposal::Threads},
     {},
     WasmEdge::SpecTest::TestMode::Interpreter},
    {"component-model-validation"sv,
     WasmEdge::Standard::WASM_3,
     {Proposal::Component, Proposal::Threads},
     {},
     WasmEdge::SpecTest::TestMode::Interpreter},
    {"component-model-values"sv,
     WasmEdge::Standard::WASM_3,
     {Proposal::Component, Proposal::Threads},
     {},
     WasmEdge::SpecTest::TestMode::Interpreter},
};

// The folder-name prefix of the component-model suites.
constexpr std::string_view ComponentModelPrefix = "component-model-"sv;

// Whether the folder holds component-model suites.
bool isComponentModel(std::string_view Proposal) {
  return Proposal.substr(0, ComponentModelPrefix.size()) ==
         ComponentModelPrefix;
}

} // namespace

namespace WasmEdge {

SpecTest::SpecTest(std::filesystem::path Root, ParserMode ParseMode)
    : Mode(ParseMode), TestsuiteRoot(std::move(Root)) {
  // A failure of a script is a failure of the test, at the line of the script.
  OnFailure = [](std::string_view File, uint32_t Line,
                 std::string_view Message) {
    ADD_FAILURE_AT(std::string(File).c_str(), static_cast<int>(Line))
        << Message;
  };
}

std::vector<std::string> SpecTest::enumerate(const SpecTest::TestMode Modes,
                                             bool IncludeComponent) const {
  std::vector<std::string> Cases;
  std::string Ext = (this->Mode == ParserMode::Wast) ? ".wast"s : ".json"s;
  for (const auto &Proposal : TestsuiteProposals) {
    if (!(static_cast<uint8_t>(Proposal.Mode) & static_cast<uint8_t>(Modes))) {
      continue;
    }
    if (!IncludeComponent && isComponentModel(Proposal.Path)) {
      continue;
    }
    // The WAST mode does not support the component-model tests.
    if (this->Mode == ParserMode::Wast && isComponentModel(Proposal.Path)) {
      continue;
    }
    const std::filesystem::path ProposalRoot = TestsuiteRoot / Proposal.Path;
    for (const auto &Subdir :
         std::filesystem::directory_iterator(ProposalRoot)) {
      const auto SubdirPath = Subdir.path();
      const auto UnitName = u8string(SubdirPath.filename());
      const auto UnitFile = UnitName + Ext;
      if (std::filesystem::is_regular_file(SubdirPath / UnitFile)) {
        Cases.push_back(std::string(Proposal.Path) + ' ' + UnitName);
      }
    }
  }
  std::sort(Cases.begin(), Cases.end());
  return Cases;
}

std::tuple<std::string_view, WasmEdge::Configure, std::string>
SpecTest::resolve(std::string_view Params) const {
  const auto Pos = Params.find_last_of(' ');
  const std::string_view ProposalPath = Params.substr(0, Pos);
  const auto &MatchedProposal = *std::find_if(
      std::begin(TestsuiteProposals), std::end(TestsuiteProposals),
      [&ProposalPath](const auto &Proposal) {
        return Proposal.Path == ProposalPath;
      });
  return std::tuple<std::string_view, WasmEdge::Configure, std::string>{
      MatchedProposal.Path, MatchedProposal.Conf, Params.substr(Pos + 1)};
}

void SpecTest::run(std::string_view Proposal, std::string_view UnitName) {
  const auto [ProposalPath, Conf, UName] =
      resolve(std::string(Proposal) + " " + std::string(UnitName));
  const bool IsWast = Mode == ParserMode::Wast;
  runFile(TestsuiteRoot / ProposalPath / UName /
              (std::string(UName) + (IsWast ? ".wast"s : ".json"s)),
          Conf, isComponentModel(ProposalPath));
}

void SpecTest::runFile(const std::filesystem::path &Path, const Configure &Conf,
                       bool IsComp) {
  const bool IsWast = Mode == ParserMode::Wast;

  // A script that does not parse is a failure, and not a skip. A skip hides
  // a corrupt test unit behind a green result.
#ifdef WASMEDGE_BUILD_WAT
  const auto Script = IsWast ? WAST::Parser().parseScript(Path)
                             : WAST::parseJson(Path, !IsComp);
#else
  // The WAST parser uses the WAT parser, so a build without the WAT loader
  // runs only the JSON scripts.
  const auto Script =
      IsWast ? Expect<WAST::Script>(Unexpect(ErrCode::Value::IllegalPath))
             : WAST::parseJson(Path, !IsComp);
#endif
  if (Script && Script->Commands.empty()) {
    ADD_FAILURE_AT(u8string(Path).c_str(), 1)
        << "The script has no command: " << u8string(Path);
  } else if (Script) {
    runCommands(Script->Commands, Conf, IsComp, u8string(Path));
  } else {
    ADD_FAILURE_AT(u8string(Path).c_str(), 1)
        << "Failed to parse " << (IsWast ? "WAST" : "JSON") << ": "
        << u8string(Path);
  }
}

} // namespace WasmEdge
