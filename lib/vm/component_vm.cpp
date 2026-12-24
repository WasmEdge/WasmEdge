// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "vm/component_vm.h"

#include "common/errinfo.h"
#include "common/spdlog.h"
#include "executor/launch.h"
#include "plugin/plugin.h"

#include <algorithm>
#include <memory>
#include <shared_mutex>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace VM {

namespace {

using CallResult =
    Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>;

/// Payload of an async call. `Run` has the inputs and makes the call.
template <typename RunT> struct CallPayload : Executor::LaunchPayload {
  explicit CallPayload(RunT &&R) noexcept : Run(std::move(R)) {}
  CallResult run(Executor::AsyncCall &Call) { return Run(Call); }

  RunT Run;
};

/// Launch an async call of `Prod`. `MakeRun` copies the inputs into the
/// function that the worker runs, which takes `Mutex`.
template <typename MakeRunT>
Async<CallResult> launchCall(Executor::Producer &Prod,
                             const std::shared_mutex &Mutex,
                             MakeRunT &&MakeRun) noexcept {
  using PayloadT = CallPayload<std::invoke_result_t<MakeRunT &>>;
  return Executor::launch<CallResult>(
      Prod, [&]() -> Expect<PayloadT> { return PayloadT(MakeRun()); }, &Mutex);
}

} // namespace

ComponentVM::ComponentVM(const Configure &Conf)
    : Conf(Conf), Stage(VMStage::Inited), LoaderEngine(Conf),
      ValidatorEngine(Conf), CoreExecutorEngine(Conf, &Stat),
      Store(std::make_unique<Runtime::Component::StoreManager>()),
      StoreRef(*Store), ExecutorEngine(CoreExecutorEngine) {
  unsafeInitVM();
}

ComponentVM::ComponentVM(const Configure &Conf,
                         Runtime::Component::StoreManager &S)
    : Conf(Conf), Stage(VMStage::Inited), LoaderEngine(Conf),
      ValidatorEngine(Conf), CoreExecutorEngine(Conf, &Stat), StoreRef(S),
      ExecutorEngine(CoreExecutorEngine) {
  unsafeInitVM();
}

ComponentVM::~ComponentVM() {
  Prod.beginTeardown();
  // The importers go before the hosts they import from.
  if (auto *CompInst = ActiveCompInst.release()) {
    CompInst->terminate();
  }
  cleanupCompInstContainer(RegCompInsts);
  cleanupCompInstContainer(PlugInCompInsts);
}

void ComponentVM::unsafeInitVM() {
  unsafeLoadPlugInHosts(PlugInCompInsts);
  unsafeRegisterPlugInHosts();
}

void ComponentVM::unsafeLoadPlugInHosts(ComponentList &PlugIn) const {
  const Plugin::LoadScope Load;
  for (const auto *Plugin : Plugin::Plugin::getPlugins()) {
    if (Conf.isForbiddenPlugins(Plugin->name())) {
      continue;
    }
    for (const auto &Component : Plugin->components()) {
      // The list has the room first, so it always takes the component.
      PlugIn.emplace_back();
      PlugIn.back() = Component.create();
      if (!PlugIn.back()) {
        PlugIn.pop_back();
      }
    }
  }
}

void ComponentVM::unsafeRegisterPlugInHosts() {
  for (auto &It : PlugInCompInsts) {
    ExecutorEngine.registerComponent(StoreRef, *It);
  }
}

Expect<void>
ComponentVM::unsafeRegisterComponent(std::string_view Name,
                                     const std::filesystem::path &Path) {
  EXPECTED_TRY(auto CompAST, LoaderEngine.parseComponent(Path));
  return unsafeRegisterComponent(Name, *CompAST);
}

Expect<void> ComponentVM::unsafeRegisterComponent(std::string_view Name,
                                                  Span<const Byte> Code) {
  EXPECTED_TRY(auto CompAST, LoaderEngine.parseComponent(Code));
  return unsafeRegisterComponent(Name, *CompAST);
}

Expect<void>
ComponentVM::unsafeRegisterComponent(std::string_view Name,
                                     const AST::Component::Component &CompAST) {
  EXPECTED_TRY(ValidatorEngine.validate(CompAST));
  Executor::StopState Stop;
  Prod.initStopState(Stop);
  EXPECTED_TRY(auto CompInst, ExecutorEngine.registerComponent(
                                  StoreRef, CompAST, Name, &Stop));
  RegCompInsts.push_back(std::move(CompInst));
  return {};
}

Expect<void> ComponentVM::unsafeRegisterComponent(
    const Runtime::Instance::ComponentInstance &CompInst) {
  return ExecutorEngine.registerComponent(StoreRef, CompInst);
}

Expect<void> ComponentVM::unsafeUnregisterComponent(std::string_view Name) {
  EXPECTED_TRY(StoreRef.unregisterInstance(Name));
  auto Iter = std::find_if(
      RegCompInsts.begin(), RegCompInsts.end(),
      [Name](const std::unique_ptr<Runtime::Instance::ComponentInstance>
                 &CompInst) {
        return CompInst && CompInst->getComponentName() == Name;
      });
  // An instance its user owns was only named in the store.
  if (Iter != RegCompInsts.end()) {
    auto *CompInst = Iter->release();
    RegCompInsts.erase(Iter);
    CompInst->terminate();
  }
  return {};
}

Expect<void> ComponentVM::unsafeLoadWasm(const std::filesystem::path &Path) {
  EXPECTED_TRY(auto CompAST, LoaderEngine.parseComponent(Path));
  return unsafeLoadWasm(std::move(CompAST));
}

Expect<void> ComponentVM::unsafeLoadWasm(Span<const Byte> Code) {
  EXPECTED_TRY(auto CompAST, LoaderEngine.parseComponent(Code));
  return unsafeLoadWasm(std::move(CompAST));
}

Expect<void> ComponentVM::unsafeLoadWasm(
    std::unique_ptr<AST::Component::Component> CompAST) {
  Comp = std::move(CompAST);
  Stage = VMStage::Loaded;
  return {};
}

Expect<void> ComponentVM::unsafeValidate() {
  if (Stage < VMStage::Loaded || Comp == nullptr) {
    spdlog::error(ErrCode::Value::WrongVMWorkflow);
    return Unexpect(ErrCode::Value::WrongVMWorkflow);
  }
  EXPECTED_TRY(ValidatorEngine.validate(*Comp));
  Stage = VMStage::Validated;
  return {};
}

Expect<void> ComponentVM::unsafeInstantiate() {
  if (Stage < VMStage::Validated || Comp == nullptr) {
    spdlog::error(ErrCode::Value::WrongVMWorkflow);
    return Unexpect(ErrCode::Value::WrongVMWorkflow);
  }
  // Release the old instance only after the instantiation succeeds, so a
  // failed re-instantiation keeps it active.
  Executor::StopState Stop;
  Prod.initStopState(Stop);
  EXPECTED_TRY(auto NewCompInst,
               ExecutorEngine.instantiateComponent(StoreRef, *Comp, &Stop));
  if (auto *CompInst = ActiveCompInst.release()) {
    CompInst->terminate();
  }
  ActiveCompInst = std::move(NewCompInst);
  Stage = VMStage::Instantiated;
  return {};
}

Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>
ComponentVM::unsafeExecute(std::string_view Func,
                           Span<const ComponentValVariant> Params,
                           Span<const ComponentValType> ParamTypes,
                           Executor::StopState *Stop) {
  if (unlikely(!ActiveCompInst)) {
    spdlog::error(ErrCode::Value::WrongInstanceAddress);
    spdlog::error(ErrInfo::InfoExecuting("When invoking"sv, Func));
    return Unexpect(ErrCode::Value::WrongInstanceAddress);
  }
  return unsafeExecute(ActiveCompInst.get(), Func, Params, ParamTypes, Stop);
}

Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>
ComponentVM::unsafeExecute(std::string_view CompName, std::string_view Func,
                           Span<const ComponentValVariant> Params,
                           Span<const ComponentValType> ParamTypes,
                           Executor::StopState *Stop) {
  const auto *CompInst = StoreRef.findInstance(CompName);
  if (unlikely(CompInst == nullptr)) {
    spdlog::error(ErrCode::Value::WrongInstanceAddress);
    spdlog::error(ErrInfo::InfoExecuting(CompName, Func));
    return Unexpect(ErrCode::Value::WrongInstanceAddress);
  }
  return unsafeExecute(CompInst, Func, Params, ParamTypes, Stop);
}

Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>
ComponentVM::unsafeExecute(const Runtime::Instance::ComponentInstance *CompInst,
                           std::string_view Func,
                           Span<const ComponentValVariant> Params,
                           Span<const ComponentValType> ParamTypes,
                           Executor::StopState *Stop) {
  const auto *FuncInst = CompInst->findExportedFunction(Func);
  if (unlikely(FuncInst == nullptr)) {
    spdlog::error(ErrCode::Value::FuncNotFound);
    spdlog::error(ErrInfo::InfoExecuting(CompInst->getComponentName(), Func));
    return Unexpect(ErrCode::Value::FuncNotFound);
  }
  Executor::StopState Own;
  if (Stop == nullptr) {
    Prod.initStopState(Own);
    Stop = &Own;
  }
  return ExecutorEngine.invoke(FuncInst, Params, ParamTypes, Stop)
      .map_error([CompInst, Func](auto E) {
        if (E != ErrCode::Value::Terminated) {
          spdlog::error(
              ErrInfo::InfoExecuting(CompInst->getComponentName(), Func));
        }
        return E;
      });
}

Async<CallResult>
ComponentVM::asyncExecute(std::string_view Func,
                          Span<const ComponentValVariant> Params,
                          Span<const ComponentValType> ParamTypes) {
  return launchCall(Prod, Mutex, [&]() {
    return [this, OwnFunc = std::string(Func),
            OwnParams = std::vector(Params.begin(), Params.end()),
            OwnTypes = std::vector(ParamTypes.begin(), ParamTypes.end())](
               Executor::AsyncCall &Call) {
      const ReadLock Lock(Mutex);
      return unsafeExecute(OwnFunc, OwnParams, OwnTypes, &Call.Stop);
    };
  });
}

Async<CallResult>
ComponentVM::asyncExecute(std::string_view CompName, std::string_view Func,
                          Span<const ComponentValVariant> Params,
                          Span<const ComponentValType> ParamTypes) {
  return launchCall(Prod, Mutex, [&]() {
    return [this, OwnName = std::string(CompName), OwnFunc = std::string(Func),
            OwnParams = std::vector(Params.begin(), Params.end()),
            OwnTypes = std::vector(ParamTypes.begin(), ParamTypes.end())](
               Executor::AsyncCall &Call) {
      const ReadLock Lock(Mutex);
      return unsafeExecute(OwnName, OwnFunc, OwnParams, OwnTypes, &Call.Stop);
    };
  });
}

void ComponentVM::cleanup() {
  // Its end is the last step, also after an exception. The destructors of the
  // components can use the VM.
  RetiredComponents Retired;
  const auto Gate = Prod.beginCleanup();
  if (unlikely(!Gate)) {
    return;
  }
  const WriteLock Lock(Mutex);
  unsafeCleanup(Retired);
}

void ComponentVM::unsafeCleanup(RetiredComponents &Retired) {
  unsafeLoadPlugInHosts(Retired.PlugIn);

  // No step up to the registrations can fail.
  std::swap(ActiveCompInst, Retired.Active);
  std::swap(RegCompInsts, Retired.Registered);
  std::swap(PlugInCompInsts, Retired.PlugIn);
  Comp.reset();
  Stage = VMStage::Inited;
  StoreRef.reset();
  Stat.clear();
  LoaderEngine.reset();

  unsafeRegisterPlugInHosts();
}

std::vector<std::pair<std::string, const AST::Component::FuncType &>>
ComponentVM::unsafeGetFunctionList() const {
  std::vector<std::pair<std::string, const AST::Component::FuncType &>> Map;
  if (ActiveCompInst) {
    ActiveCompInst->getFuncExports([&](const auto &FuncExports) {
      Map.reserve(FuncExports.size());
      for (const auto &[Name, Func] : FuncExports) {
        Map.emplace_back(Name, Func->getFuncType());
      }
    });
    // The functions of an exported instance list under `instance#func`.
    ActiveCompInst->getComponentInstanceExports([&](const auto &InstExports) {
      for (const auto &[InstName, Inst] : InstExports) {
        const std::string Prefix = InstName + "#";
        Inst->getFuncExports([&Map, &Prefix](const auto &FuncExports) {
          for (const auto &[Name, Func] : FuncExports) {
            Map.emplace_back(Prefix + Name, Func->getFuncType());
          }
        });
      }
    });
  }
  return Map;
}

const Runtime::Instance::ComponentInstance *
ComponentVM::unsafeGetActiveComponent() const {
  return ActiveCompInst.get();
}

} // namespace VM
} // namespace WasmEdge
