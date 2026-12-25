// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/wast/vmcontext.h - VM context of the script runner -------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the execution context that runs the commands of a
/// WebAssembly script on a VM, and the callbacks that bind it to a Runner.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "vm/component_vm.h"
#include "vm/vm.h"
#include "wast/runner.h"
#include "wast/spectestmodule.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace WAST {

/// The execution context on a VM, in the run mode of its configuration. A
/// core module runs on the VM, and a component runs on the component VM.
class VMContext {
public:
  VMContext(const Configure &Conf);
  virtual ~VMContext() = default;

  void shareModules(
      VMContext &Parent,
      const std::vector<std::pair<std::string, std::string>> &SharedModules);
  virtual Expect<Runner::WasmUnit> parse(std::string_view Source,
                                         ModuleType Type, const Configure &Conf,
                                         Span<const WAT::TextPlace> Places);
  Expect<void> validate(Runner::WasmUnit &Unit);
  Expect<void> instantiate(const std::string &ModName, Runner::WasmUnit &Unit);
  Expect<void> registerAlias(const std::string &ModName,
                             const std::string &Alias);
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  invoke(const std::string &ModName, const std::string &Field,
         const std::vector<ValVariant> &Params,
         const std::vector<ValType> &ParamTypes);
  Expect<std::pair<ValVariant, ValType>> get(const std::string &ModName,
                                             const std::string &Field);
  Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>
  invokeComponent(const std::string &ModName, const std::string &Field,
                  const std::vector<ComponentValVariant> &Params);
  const Runtime::Instance::ComponentFunctionInstance *
  findComponentFunction(const std::string &ModName, const std::string &Field);

private:
  /// The name in the store of the module instance that an action calls.
  const std::string &getModName(const std::string &ModName) const;
  /// The name in the store of the component instance that an action calls.
  const std::string &getCompName(const std::string &ModName) const;

  SpecTestModule SpecTestMod;
  /// The modules that a thread context shares with the context that made it.
  std::vector<std::unique_ptr<Runtime::Instance::ModuleInstance>> SharedMods;
  WasmEdge::VM::VM VM;
  /// A component runs on the component VM, over a core executor of its own.
  WasmEdge::VM::ComponentVM CompVM;
  /// The store name of the latest anonymous module, and the count of them.
  std::string ActiveModName;
  uint32_t ActiveModCount = 0;
  /// The store name of the latest anonymous component, and the count of them.
  std::string ActiveCompName;
  uint32_t ActiveCompCount = 0;
};

/// Set the callbacks of the runner R to make contexts of the type ContextT
/// with the configuration Conf, and to run the steps on them.
template <typename ContextT>
void setCallbacks(Runner &R, const Configure &Conf) {
  R.OnInit = [Conf](Runner::ContextHandle Parent,
                    const std::vector<std::pair<std::string, std::string>>
                        &SharedModules) -> Runner::ContextHandle {
    auto *Ctx = new ContextT(Conf);
    if (Parent != nullptr) {
      Ctx->shareModules(*static_cast<ContextT *>(Parent), SharedModules);
    }
    return Ctx;
  };
  R.OnFini = [](Runner::ContextHandle Ctx) {
    delete static_cast<ContextT *>(Ctx);
  };
  R.OnParse = [](Runner::ContextHandle Ctx, std::string_view Source,
                 ModuleType Type, const Configure &ParseConf,
                 Span<const WAT::TextPlace> Places) {
    return static_cast<ContextT *>(Ctx)->parse(Source, Type, ParseConf, Places);
  };
  R.OnValidate = [](Runner::ContextHandle Ctx, Runner::WasmUnit &Unit) {
    return static_cast<ContextT *>(Ctx)->validate(Unit);
  };
  R.OnInstantiate = [](Runner::ContextHandle Ctx, const std::string &ModName,
                       Runner::WasmUnit &Unit) {
    return static_cast<ContextT *>(Ctx)->instantiate(ModName, Unit);
  };
  R.OnRegister = [](Runner::ContextHandle Ctx, const std::string &ModName,
                    const std::string &Alias) {
    return static_cast<ContextT *>(Ctx)->registerAlias(ModName, Alias);
  };
  R.OnInvoke = [](Runner::ContextHandle Ctx, const std::string &ModName,
                  const std::string &Field,
                  const std::vector<ValVariant> &Params,
                  const std::vector<ValType> &ParamTypes) {
    return static_cast<ContextT *>(Ctx)->invoke(ModName, Field, Params,
                                                ParamTypes);
  };
  R.OnGet = [](Runner::ContextHandle Ctx, const std::string &ModName,
               const std::string &Field) {
    return static_cast<ContextT *>(Ctx)->get(ModName, Field);
  };
  R.OnCompInvoke = [](Runner::ContextHandle Ctx, const std::string &ModName,
                      const std::string &Field,
                      const std::vector<ComponentValVariant> &Params) {
    return static_cast<ContextT *>(Ctx)->invokeComponent(ModName, Field,
                                                         Params);
  };
  R.OnCompFunction = [](Runner::ContextHandle Ctx, const std::string &ModName,
                        const std::string &Field) {
    return static_cast<ContextT *>(Ctx)->findComponentFunction(ModName, Field);
  };
}

} // namespace WAST
} // namespace WasmEdge
