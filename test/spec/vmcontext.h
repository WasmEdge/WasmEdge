// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/spec/vmcontext.h - VM contexts for spec tests -------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the SpecTest contexts that the runners on a VM share.
///
//===----------------------------------------------------------------------===//

#pragma once

#include "hostfunc.h"
#include "spectest.h"
#include "vm/component_vm.h"
#include "vm/vm.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace WasmEdge {

/// The execution context on a VM, in the run mode of its configuration. A
/// core module runs on the VM, and a component runs on the component VM.
class SpecTestVMContext {
public:
  SpecTestVMContext(const Configure &Conf);
  virtual ~SpecTestVMContext() = default;

  void shareModules(
      SpecTestVMContext &Parent,
      const std::vector<std::pair<std::string, std::string>> &SharedModules);
  virtual Expect<SpecTest::WasmUnit>
  parse(std::string_view Source, Wast::ModuleType Type, const Configure &Conf);
  Expect<void> validate(SpecTest::WasmUnit &Unit);
  Expect<void> instantiate(const std::string &ModName,
                           SpecTest::WasmUnit &Unit);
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
  // The name in the store of the component instance that an action calls.
  const std::string &getCompName(const std::string &ModName) const;

  struct Terminate {
    void operator()(WasmEdge::SpecTestModule *Mod) const noexcept {
      Mod->terminate();
    }
  };

  // An escaped module of the VM can outlive the VM, and it still imports this
  // module. So this module ends through `terminate`.
  std::unique_ptr<WasmEdge::SpecTestModule, Terminate> SpecTestMod;
  WasmEdge::VM::VM VM;
  // A component runs on the component VM, over a core executor of its own.
  WasmEdge::VM::ComponentVM CompVM;
  // The store name of the latest anonymous component, and the count of them.
  std::string ActiveCompName;
  uint32_t ActiveCompCount = 0;
};

#ifdef WASMEDGE_USE_LLVM
/// The execution context on a VM that loads a module file through the AOT
/// compiler, in the output format of its configuration.
class SpecTestAOTContext : public SpecTestVMContext {
public:
  SpecTestAOTContext(const Configure &Conf);

  Expect<SpecTest::WasmUnit> parse(std::string_view Source,
                                   Wast::ModuleType Type,
                                   const Configure &Conf) override;

private:
  // Compile the module file and load the result. The result is std::nullopt
  // if the loader or the validator rejects the file.
  Expect<std::optional<SpecTest::WasmUnit>>
  compile(const std::string &FileName);

  const Configure CompileConf;
};
#endif

/// Set the callbacks of the spec test S to run on SpecTestVMContext contexts
/// with the configuration Conf.
void setVMCallbacks(SpecTest &S, const Configure &Conf);

#ifdef WASMEDGE_USE_LLVM
/// Set the callbacks of the spec test S to run on SpecTestAOTContext contexts
/// with the configuration Conf.
void setAOTCallbacks(SpecTest &S, const Configure &Conf);
#endif

} // namespace WasmEdge
