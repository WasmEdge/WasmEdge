// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/wast/runner.h - WAST script runner -----------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the Runner class, which runs the commands of a
/// WebAssembly script (.wast). The callbacks give the execution contexts, so
/// one runner serves the VM, the C API, and the AOT compiler.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "ast/component/component.h"
#include "ast/module.h"
#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "common/configure.h"
#include "common/errcode.h"
#include "common/span.h"
#include "common/types.h"
#include "wast/script.h"
#include "wat/lexical.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace WasmEdge {

namespace Runtime::Instance {
class ComponentFunctionInstance;
} // namespace Runtime::Instance

namespace WAST {

class Runner {
public:
  using WasmUnit = std::variant<std::unique_ptr<AST::Component::Component>,
                                std::unique_ptr<AST::Module>>;

  /// This is an opaque handle to an execution context, such as a VM or an
  /// Executor. Each harness defines the type behind the pointer.
  using ContextHandle = void *;

  /// Run the commands Commands of the script TestFile on a new root context,
  /// with the configuration Conf. IsComponent is for a component-model script.
  void runCommands(Span<const ScriptCommand> Commands, const Configure &Conf,
                   bool IsComponent, std::string TestFile);

  /// \name Callbacks for the life of an execution context
  /// @{
  /// Make an execution context. Parent is nullptr for the root context. Each
  /// pair is a module name in the parent store and its name in the new store.
  using InitCallback = ContextHandle(
      ContextHandle Parent,
      const std::vector<std::pair<std::string, std::string>> &SharedModules);
  std::function<InitCallback> OnInit;

  /// Destroy an execution context and free its resources.
  using FiniCallback = void(ContextHandle Ctx);
  std::function<FiniCallback> OnFini;
  /// @}

  /// \name Callbacks for the steps that a module and a component share
  /// @{
  /// Parse the source into a WasmUnit, in the format that Type gives: binary
  /// bytes, WAT text with its places in the script, or the path of a file.
  using ParseCallback = Expect<WasmUnit>(ContextHandle Ctx,
                                         std::string_view Source,
                                         ModuleType Type, const Configure &Conf,
                                         Span<const WAT::TextPlace> Places);
  std::function<ParseCallback> OnParse;

  /// Validate a WasmUnit that the parser made.
  using ValidateCallback = Expect<void>(ContextHandle Ctx, WasmUnit &Unit);
  std::function<ValidateCallback> OnValidate;

  /// Instantiate a WasmUnit. The caller can also register it under ModName.
  using InstantiateCallback = Expect<void>(ContextHandle Ctx,
                                           const std::string &ModName,
                                           WasmUnit &Unit);
  std::function<InstantiateCallback> OnInstantiate;
  /// @}

  /// \name Callbacks for the steps on a module instance
  /// @{
  /// Give the module instance ModName one more name, Alias, for the imports
  /// that come later. The instance keeps its owner.
  using RegisterCallback = Expect<void>(ContextHandle Ctx,
                                        const std::string &ModName,
                                        const std::string &Alias);
  std::function<RegisterCallback> OnRegister;

  /// Invoke a function. The empty module name is the active module.
  using InvokeCallback = Expect<std::vector<std::pair<ValVariant, ValType>>>(
      ContextHandle Ctx, const std::string &ModName, const std::string &Field,
      const std::vector<ValVariant> &Params,
      const std::vector<ValType> &ParamTypes);
  std::function<InvokeCallback> OnInvoke;

  /// Get the value of an exported global.
  using GetCallback = Expect<std::pair<ValVariant, ValType>>(
      ContextHandle Ctx, const std::string &ModName, const std::string &Field);
  std::function<GetCallback> OnGet;
  /// @}

  /// \name Callbacks for the steps on a component instance
  /// @{
  /// Invoke a component function with component values. The parameter types
  /// come from the type of the function.
  using CompInvokeCallback =
      Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>(
          ContextHandle Ctx, const std::string &ModName,
          const std::string &Field,
          const std::vector<ComponentValVariant> &Params);
  std::function<CompInvokeCallback> OnCompInvoke;

  /// Find the component function that an action names, or null. Its type
  /// places the fields, the cases, and the flags that a script names.
  using CompFunctionCallback =
      const Runtime::Instance::ComponentFunctionInstance *(
          ContextHandle Ctx, const std::string &ModName,
          const std::string &Field);
  std::function<CompFunctionCallback> OnCompFunction;
  /// @}

  /// \name Callback for the result of a script
  /// @{
  /// Report a failure of the command at the line Line of the script File. The
  /// runner calls it only on the thread that runs the script.
  using FailureCallback = void(std::string_view File, uint32_t Line,
                               std::string_view Message);
  std::function<FailureCallback> OnFailure;
  /// @}

  /// \name Compare functions for the results and the error messages
  /// @{
  bool compareResult(const Result &Expected,
                     const std::pair<ValVariant, ValType> &Got) const;
  bool
  compareResults(const std::vector<ResultOrEither> &Expected,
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
  /// @}

private:
  /// The failures of a thread: the line of each command and its message.
  using FailureList = std::vector<std::pair<uint32_t, std::string>>;

  /// The contexts of the threads of a script, in the order of their creation.
  /// They live until the script ends, as the instances of the script do.
  struct ThreadContexts {
    std::mutex Mutex;
    std::vector<ContextHandle> Handles;
  };

  /// Run the WAST commands or JSON commands of the parser on a context. A
  /// thread gives the ids of the modules that it shares and ThreadFailures,
  /// and its parent reports the failures after the join.
  void executeCommands(Span<const ScriptCommand> Commands,
                       const Configure &Conf, bool IsComponent,
                       ContextHandle RootCtx, std::string TestFile,
                       ThreadContexts &Threads,
                       Span<const std::string> SharedIds = {},
                       FailureList *ThreadFailures = nullptr);
};

} // namespace WAST
} // namespace WasmEdge
