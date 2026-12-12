// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/spec/apicontext.h - C API contexts for spec tests ---===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the SpecTest contexts that run the spec test suites
/// through the C API.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "spectest.h"
#include "wasmedge/wasmedge.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace WasmEdge {

/// The steps that the execution contexts on the C API share. A derived
/// context sets the loader, the validator, the executor, and the store.
class SpecTestAPIContext {
public:
  virtual ~SpecTestAPIContext() = default;

  void shareModules(
      SpecTestAPIContext &Parent,
      const std::vector<std::pair<std::string, std::string>> &SharedModules);
  virtual Expect<SpecTest::WasmUnit>
  parse(std::string_view Source, Wast::ModuleType Type, const Configure &Conf);
  Expect<void> validate(SpecTest::WasmUnit &Unit);
  Expect<void> registerAlias(const std::string &ModName,
                             const std::string &Alias);
  Expect<std::pair<ValVariant, ValType>> get(const std::string &ModName,
                                             const std::string &Field);

protected:
  /// Register the module instance of another store under the name Alias.
  virtual void registerImport(WasmEdge_String Alias,
                              const WasmEdge_ModuleInstanceContext *ModCxt) = 0;
  /// Get the module instance that an action without a module name runs on.
  virtual const WasmEdge_ModuleInstanceContext *getActiveModule() const = 0;
  /// Find the module instance ModName. The empty name is the active module.
  const WasmEdge_ModuleInstanceContext *
  findModule(const std::string &ModName) const;

  WasmEdge_LoaderContext *LoadCxt = nullptr;
  WasmEdge_ValidatorContext *ValidCxt = nullptr;
  WasmEdge_ExecutorContext *ExecCxt = nullptr;
  WasmEdge_StoreContext *StoreCxt = nullptr;
  WasmEdge_ModuleInstanceContext *TestModCxt = nullptr;
};

/// The execution context on a VM of the C API.
class SpecTestAPIVMContext : public SpecTestAPIContext {
public:
  SpecTestAPIVMContext(const Configure &Conf);
  ~SpecTestAPIVMContext() override;

  Expect<void> instantiate(const std::string &ModName,
                           SpecTest::WasmUnit &Unit);
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  invoke(const std::string &ModName, const std::string &Field,
         const std::vector<ValVariant> &Params,
         const std::vector<ValType> &ParamTypes);

private:
  void registerImport(WasmEdge_String Alias,
                      const WasmEdge_ModuleInstanceContext *ModCxt) override;
  const WasmEdge_ModuleInstanceContext *getActiveModule() const override;

  WasmEdge_VMContext *VM;
};

/// The execution context on a VM of the C API that loads a module file
/// through the AOT compiler.
class SpecTestAPIAOTContext : public SpecTestAPIVMContext {
public:
  SpecTestAPIAOTContext(const Configure &Conf);
  ~SpecTestAPIAOTContext() override;

  Expect<SpecTest::WasmUnit> parse(std::string_view Source,
                                   Wast::ModuleType Type,
                                   const Configure &Conf) override;

private:
  // Compile the module file into a shared library, and give its path.
  Expect<std::string> compile(const std::string &FileName);

  WasmEdge_CompilerContext *CompilerCxt;
};

/// The execution context on the loader, the validator, the executor, and the
/// store of the C API, one step at a time.
class SpecTestAPIStepsContext : public SpecTestAPIContext {
public:
  SpecTestAPIStepsContext(const Configure &Conf);
  ~SpecTestAPIStepsContext() override;

  Expect<void> instantiate(const std::string &ModName,
                           SpecTest::WasmUnit &Unit);
  Expect<std::vector<std::pair<ValVariant, ValType>>>
  invoke(const std::string &ModName, const std::string &Field,
         const std::vector<ValVariant> &Params,
         const std::vector<ValType> &ParamTypes);

private:
  void registerImport(WasmEdge_String Alias,
                      const WasmEdge_ModuleInstanceContext *ModCxt) override;
  const WasmEdge_ModuleInstanceContext *getActiveModule() const override;

  WasmEdge_StatisticsContext *StatCxt;
  WasmEdge_ModuleInstanceContext *ActiveModCxt = nullptr;
  std::vector<WasmEdge_ModuleInstanceContext *> InstantiatedMod;
};

/// Set the callbacks of the spec test S to run on SpecTestAPIVMContext contexts
/// with the configuration Conf.
void setAPIVMCallbacks(SpecTest &S, const Configure &Conf);

/// Set the callbacks of the spec test S to run on SpecTestAPIAOTContext
/// contexts with the configuration Conf.
void setAPIAOTCallbacks(SpecTest &S, const Configure &Conf);

/// Set the callbacks of the spec test S to run on SpecTestAPIStepsContext
/// contexts with the configuration Conf.
void setAPIStepsCallbacks(SpecTest &S, const Configure &Conf);

} // namespace WasmEdge
