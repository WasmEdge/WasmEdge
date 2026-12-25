// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/spec/spectest.h - Wasm test suites ------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file parses and runs the Wasm test suites. The suites come from the
/// JSON that wast2json extracts, or directly from the .wast scripts through
/// the WAST parser of tree-sitter.
/// Test Suites: https://github.com/WebAssembly/spec/tree/master/test/core
/// wast2json: https://webassembly.github.io/wabt/doc/wast2json.1.html
///
//===----------------------------------------------------------------------===//

#pragma once

#include "common/configure.h"
#include "wast/runner.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace WasmEdge {

// The script runner of the library runs the commands, and reports a failure
// of a script as a failure of the test.
class SpecTest : public WAST::Runner {
public:
  enum class TestMode : uint8_t {
    Interpreter = 0x01U,
    AOT = 0x02U,
    AOT_Interpreter = 0x03U,
    JIT = 0x04U,
    JIT_Interpreter = 0x05U,
    JIT_AOT = 0x06U,
    All = 0x07U,
  };

  enum class ParserMode { Json, Wast };

  // The parser mode selects the test files that enumerate() lists. A static
  // SpecTest enumerates at the static initialization, before any test body.
  explicit SpecTest(std::filesystem::path Root,
                    ParserMode ParseMode = ParserMode::Json);

  std::vector<std::string> enumerate(const TestMode Modes,
                                     bool IncludeComponent = true) const;
  std::tuple<std::string_view, WasmEdge::Configure, std::string>
  resolve(std::string_view Params) const;
  void run(std::string_view Proposal, std::string_view UnitName);
  // Run the script at Path with the configuration Conf. The parser mode
  // selects the WAST parser or the JSON parser.
  void runFile(const std::filesystem::path &Path, const Configure &Conf,
               bool IsComp = false);

  const ParserMode Mode;

private:
  std::filesystem::path TestsuiteRoot;
};

} // namespace WasmEdge
