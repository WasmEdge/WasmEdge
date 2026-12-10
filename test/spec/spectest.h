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

#include "ast/component/component.h"
#include "ast/module.h"
#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "common/configure.h"
#include "common/errcode.h"
#include "common/filesystem.h"
#include "common/span.h"
#include "common/types.h"
#include "wast/script.h"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace WasmEdge {

namespace Runtime::Instance {
class ComponentFunctionInstance;
} // namespace Runtime::Instance

class SpecTest {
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

  using WasmUnit = std::variant<std::unique_ptr<AST::Component::Component>,
                                std::unique_ptr<AST::Module>>;

  // This is an opaque handle to an execution context, such as a VM or an
  // Executor. Each test harness defines the type behind the pointer.
  using ContextHandle = void *;

  // The parser mode selects the test files that enumerate() lists. A static
  // SpecTest enumerates at the static initialization, before any test body.
  explicit SpecTest(std::filesystem::path Root,
                    ParserMode ParseMode = ParserMode::Json)
      : Mode(ParseMode), TestsuiteRoot(std::move(Root)) {}

  std::vector<std::string> enumerate(const TestMode Modes,
                                     bool IncludeComponent = true) const;
  std::tuple<std::string_view, WasmEdge::Configure, std::string>
  resolve(std::string_view Params) const;
  void run(std::string_view Proposal, std::string_view UnitName);
  // Run the script at Path with the configuration Conf. The parser mode
  // selects the WAST parser or the JSON parser.
  void runFile(const std::filesystem::path &Path, const Configure &Conf,
               bool IsComp = false);

  // The callbacks for the life of an execution context.

  // Make an execution context. Parent is nullptr for the root context. Each
  // pair is a module name in the parent store and its name in the new store.
  using InitCallback = ContextHandle(
      ContextHandle Parent,
      const std::vector<std::pair<std::string, std::string>> &SharedModules);
  std::function<InitCallback> onInit;

  // Destroy an execution context and free its resources.
  using FiniCallback = void(ContextHandle Ctx);
  std::function<FiniCallback> onFini;

  // The callbacks for the steps that a module and a component share.

  // Parse the source into a WasmUnit. The source is WAT text, binary bytes, or
  // a file path.
  using ParseCallback = Expect<WasmUnit>(ContextHandle Ctx,
                                         std::string_view Source,
                                         WAST::ModuleType Type,
                                         const Configure &Conf);
  std::function<ParseCallback> onParse;

  // Validate a WasmUnit that the parser made.
  using ValidateCallback = Expect<void>(ContextHandle Ctx, WasmUnit &Unit);
  std::function<ValidateCallback> onValidate;

  // Instantiate a WasmUnit. The caller can also register it under ModName.
  using InstantiateCallback = Expect<void>(ContextHandle Ctx,
                                           const std::string &ModName,
                                           WasmUnit &Unit);
  std::function<InstantiateCallback> onInstantiate;

  // The callbacks for the steps on a module instance.

  // Give the module instance ModName one more name, Alias, for the imports
  // that come later. The instance keeps its owner.
  using RegisterCallback = Expect<void>(ContextHandle Ctx,
                                        const std::string &ModName,
                                        const std::string &Alias);
  std::function<RegisterCallback> onRegister;

  // Invoke a function. The empty module name is the active module.
  using InvokeCallback = Expect<std::vector<std::pair<ValVariant, ValType>>>(
      ContextHandle Ctx, const std::string &ModName, const std::string &Field,
      const std::vector<ValVariant> &Params,
      const std::vector<ValType> &ParamTypes);
  std::function<InvokeCallback> onInvoke;

  // Get the value of an exported global.
  using GetCallback = Expect<std::pair<ValVariant, ValType>>(
      ContextHandle Ctx, const std::string &ModName, const std::string &Field);
  std::function<GetCallback> onGet;

  // The callbacks for the steps on a component instance.

  // Invoke a component function with component values. The parameter types
  // come from the type of the function.
  using CompInvokeCallback =
      Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>(
          ContextHandle Ctx, const std::string &ModName,
          const std::string &Field,
          const std::vector<ComponentValVariant> &Params);
  std::function<CompInvokeCallback> onCompInvoke;

  // Find the component function that an action names, or null. Its type
  // places the fields, the cases, and the flags that a script names.
  using CompFunctionCallback =
      const Runtime::Instance::ComponentFunctionInstance *(
          ContextHandle Ctx, const std::string &ModName,
          const std::string &Field);
  std::function<CompFunctionCallback> onCompFunction;

  // The comparison of the results and of the error messages.
  bool compareResult(const WAST::Result &Expected,
                     const std::pair<ValVariant, ValType> &Got) const;
  bool
  compareResults(const std::vector<WAST::ResultOrEither> &Expected,
                 const std::vector<std::pair<ValVariant, ValType>> &Got) const;
  bool compareResult(const ComponentValVariant &Expected,
                     const ComponentValVariant &Got) const;
  bool compareResults(const std::vector<ComponentValVariant> &Expected,
                      const std::vector<ComponentValVariant> &Got) const;
  bool compareResults(
      const std::vector<ComponentValVariant> &Expected,
      const std::vector<std::pair<ComponentValVariant, ComponentValType>> &Got)
      const;
  bool stringContains(std::string_view Expected, std::string_view Got) const;

  const ParserMode Mode;

private:
  // Run the WAST commands or JSON commands of the parser on a context.
  void executeCommands(Span<const WAST::ScriptCommand> Commands,
                       const Configure &Conf, bool IsComponent,
                       ContextHandle RootCtx, std::string TestFile);

  std::filesystem::path TestsuiteRoot;
};

} // namespace WasmEdge
