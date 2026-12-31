// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "executor/executor.h"

#include "common/errinfo.h"
#include "common/spdlog.h"
#include "executor/launch.h"
#include "gc/allocator.h"
#include "gc/controller.h"
#include "runtime/escape.h"
#include "runtime/instance/module.h"
#include "runtime/matcher.h"
#include "runtime/refheap.h"
#include "system/stacktrace.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace Executor {

namespace {

/// Whether `Ref` refers to a live struct, array, exception, or function,
/// whatever its type is.
bool isRetainable(const RefVariant &Ref) noexcept {
  const uint64_t Off = Ref.getOffset();
  const auto *Heap = Runtime::RefHeap::getGlobal();
  return Heap != nullptr && Heap->getHeader(Off) != nullptr &&
         Runtime::RefHeap::getObjectKind(Off) != Runtime::HeapKind::ExternBox;
}

/// Room for `Count` host roots of `Producer`.
Expect<GC::RootReservation> reserveHostRoots(const void *Producer,
                                             uint32_t Count) noexcept {
  EXPECTED_TRY(auto *Heap, Runtime::RefHeap::tryGetGlobal());
  return GC::RootReservation::make(Heap->getController()->getAllocator(),
                                   GC::RootKind::Host, Producer, Count)
      .map_error([](auto E) {
        spdlog::error(E);
        return E;
      });
}

/// Render a recorded stack trace as "module:index" frames. Modules without a
/// registered name are numbered by their order of appearance in the trace. A
/// frame of compiled code with no symbol is "compiled".
void dumpStackTrace(Span<const StackTraceEntry> Stack) noexcept {
  std::vector<const Runtime::Instance::ModuleInstance *> Anonymous;
  std::string Out;
  for (size_t I = 0; I < Stack.size(); ++I) {
    if (I != 0) {
      Out += ", "sv;
    }
    const auto *Module = Stack[I].Module;
    if (Module == nullptr) {
      Out += "compiled"sv;
      continue;
    }
    const std::string_view Name = Module->getModuleName();
    if (!Name.empty()) {
      Out += fmt::format("{}:{}"sv, Name, Stack[I].FuncIndex);
    } else {
      auto Iter = std::find(Anonymous.begin(), Anonymous.end(), Module);
      size_t Ordinal;
      if (Iter == Anonymous.end()) {
        Ordinal = Anonymous.size();
        Anonymous.push_back(Module);
      } else {
        Ordinal = static_cast<size_t>(Iter - Anonymous.begin());
      }
      Out += fmt::format("module[{}]:{}"sv, Ordinal, Stack[I].FuncIndex);
    }
  }
  spdlog::error("calling stack:{}"sv, Out);
}

} // namespace

/// Instantiate a WASM Module. See "include/executor/executor.h".
Expect<std::unique_ptr<Runtime::Instance::ModuleInstance>>
Executor::instantiateModule(Runtime::StoreManager &StoreMgr,
                            const AST::Module &Mod, StopState *Stop) {
  return instantiate(StoreMgr, Mod, std::nullopt, Stop)
      .map_error([this](auto E) {
        // If statistics are enabled, dump them here.
        // When an error occurs, subsequent execution will not run.
        if (Stat) {
          Stat->dumpToLog(Conf);
        }
        return E;
      });
}

/// Register a named WASM module. See "include/executor/executor.h".
Expect<std::unique_ptr<Runtime::Instance::ModuleInstance>>
Executor::registerModule(Runtime::StoreManager &StoreMgr,
                         const AST::Module &Mod, std::string_view Name,
                         Runtime::RegistrationId *Id) {
  return instantiate(StoreMgr, Mod, Name, nullptr, Id)
      .map_error([this](auto E) {
        // If statistics are enabled, dump them here.
        // When an error occurs, subsequent execution will not run.
        if (Stat) {
          Stat->dumpToLog(Conf);
        }
        return E;
      });
}

/// Register an instantiated module. See "include/executor/executor.h".
Expect<void>
Executor::registerModule(Runtime::StoreManager &StoreMgr,
                         const Runtime::Instance::ModuleInstance &ModInst,
                         Runtime::RegistrationId *Id) {
  return registerModule(StoreMgr, ModInst, ModInst.getModuleName(), Id);
}

/// Register an instantiated module under an alias name.
Expect<void>
Executor::registerModule(Runtime::StoreManager &StoreMgr,
                         const Runtime::Instance::ModuleInstance &ModInst,
                         std::string_view Name, Runtime::RegistrationId *Id) {
  EXPECTED_TRY(const auto NewId,
               StoreMgr.addRegistration(&ModInst, Name).map_error([](auto E) {
                 spdlog::error(E);
                 spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
                 return E;
               }));
  if (Id != nullptr) {
    *Id = NewId;
  }
  return {};
}

/// Register a host function which will be invoked before calling a
/// host function.
Expect<void> Executor::registerPreHostFunction(
    void *HostData = nullptr, std::function<void(void *)> HostFunc = nullptr) {
  HostFuncHelper.setPreHost(HostData, std::move(HostFunc));
  return {};
}

/// Register a host function which will be invoked after calling a
/// host function.
Expect<void> Executor::registerPostHostFunction(
    void *HostData = nullptr, std::function<void(void *)> HostFunc = nullptr) {
  HostFuncHelper.setPostHost(HostData, std::move(HostFunc));
  return {};
}

/// Invoke function. See "include/executor/executor.h".
Expect<std::vector<std::pair<ValVariant, ValType>>>
Executor::invoke(const Runtime::Instance::FunctionInstance *FuncInst,
                 Span<const ValVariant> Params, Span<const ValType> ParamTypes,
                 AsyncCall *Call, const Runtime::Component::Thread *Task,
                 uint32_t MaxResults) {
  if (unlikely(FuncInst == nullptr)) {
    spdlog::error(ErrCode::Value::FuncNotFound);
    return Unexpect(ErrCode::Value::FuncNotFound);
  }

  EXPECTED_TRY(auto *Heap,
               Runtime::RefHeap::tryGetGlobal().map_error([](auto E) {
                 spdlog::error(E);
                 return E;
               }));
  GC::Controller::startWorkersAtEntry();

  // Matching arguments and function type.
  const auto &FuncType = FuncInst->getFuncType();
  const auto &PTypes = FuncType.getParamTypes();
  const auto &RTypes = FuncType.getReturnTypes();
  // A number matches by its type, and a reference by its value as it is seen
  // by the type passed with it. The null references are checked below.
  bool IsMatched =
      Params.size() == PTypes.size() && ParamTypes.size() == PTypes.size();
  for (uint32_t I = 0; IsMatched && I < PTypes.size(); ++I) {
    if (!PTypes[I].isRefType()) {
      IsMatched = ParamTypes[I].getCode() == PTypes[I].getCode();
    } else {
      const auto &Ref = Params[I].get<RefVariant>();
      IsMatched = ParamTypes[I].isRefType() &&
                  (Ref.isNull() ||
                   Runtime::Matcher::matchRef(FuncInst->getModule(), PTypes[I],
                                              Ref, ParamTypes[I]));
    }
  }
  if (!IsMatched) {
    spdlog::error(ErrCode::Value::FuncSigMismatch);
    spdlog::error(ErrInfo::InfoMismatch(
        PTypes, RTypes, std::vector(ParamTypes.begin(), ParamTypes.end()),
        RTypes));
    return Unexpect(ErrCode::Value::FuncSigMismatch);
  }

  // Check the reference value validation.
  for (uint32_t I = 0; I < PTypes.size(); ++I) {
    if (PTypes[I].isRefType() && (!PTypes[I].isNullableRefType() &&
                                  Params[I].get<RefVariant>().isNull())) {
      spdlog::error(ErrCode::Value::NonNullRequired);
      spdlog::error("    Cannot pass a null reference as argument of {}."sv,
                    PTypes[I]);
      return Unexpect(ErrCode::Value::NonNullRequired);
    }
  }

  Runtime::StackManager StackMgr(*Heap->getController(),
                                 &GC::getThreadRecord().PendingExn);
  InvocationScope Scope;
  EXPECTED_TRY(
      Scope.start(StackMgr, Prod, Call != nullptr ? &Call->Stop : nullptr, Task)
          .map_error([](auto E) {
            spdlog::error(E);
            return E;
          }));

  // Room for the roots of the results that the caller takes.
  const uint32_t Count =
      std::min(MaxResults, static_cast<uint32_t>(RTypes.size()));
  std::optional<GC::RootReservation> Retained;
  if (Call == nullptr &&
      std::any_of(RTypes.begin(), RTypes.begin() + Count,
                  [](const ValType &Type) { return Type.isRefType(); })) {
    EXPECTED_TRY(auto Reserved, reserveHostRoots(this, Count));
    Retained.emplace(std::move(Reserved));
  }

  // The host passes the references to the callee.
  for (uint32_t I = 0; I < PTypes.size(); ++I) {
    if (PTypes[I].isRefType()) {
      Runtime::markEscaped(Params[I].get<RefVariant>(), nullptr);
    }
  }

  // Call runFunction.
  EXPECTED_TRY(runFunction(StackMgr, *FuncInst, Params).map_error([](auto E) {
    // An unwinding component thread is not a failure of the call.
    if (E != ErrCode::Value::Terminated &&
        E != ErrCode::Value::ComponentAsyncAborted) {
      dumpStackTrace(
          Span<const StackTraceEntry>{StackTrace}.first(StackTraceSize));
    }
    return E;
  }));

  // Get return values.
  std::vector<std::pair<ValVariant, ValType>> Returns(Count);
  for (uint32_t I = 0; I < RTypes.size(); ++I) {
    auto Val = StackMgr.pop<ValVariant>();
    if (RTypes.size() - I > Count) {
      continue;
    }
    const uint32_t Index = static_cast<uint32_t>(RTypes.size()) - I - 1;
    const auto &RType = RTypes[Index];
    if (RType.isRefType()) {
      // For the reference type cases of the return values, the types should be
      // transformed into abstract heap types due to the opaque of type indices.
      const auto &Ref = Val.get<RefVariant>();
      Runtime::markEscaped(Ref, nullptr);
      // No safepoint comes between the pop and the root.
      if (Call != nullptr) {
        Call->Results->set(Index, Ref);
      } else if (isRetainable(Ref)) {
        Retained->set(Index, Ref);
      }
      ValType RefType;
      if (Ref.isNull()) {
        // A null reference has the bottom type of the declared type.
        RefType = ValType(TypeCode::RefNull,
                          toBottomType(FuncInst->getModule(), RType));
      } else if (RType.isExternRefType()) {
        // The declared type tells that the reference is seen from outside.
        RefType = ValType(TypeCode::Ref, TypeCode::ExternRef);
      } else if (const auto Code = Runtime::Matcher::getHeapTypeCode(Ref)) {
        RefType = ValType(TypeCode::Ref, *Code);
      } else {
        Span<const AST::SubType *const> TypeList;
        if (const auto *ModInst = FuncInst->getModule()) {
          TypeList = ModInst->getTypeList();
        }
        RefType = ValType(TypeCode::Ref,
                          AST::TypeMatcher::getTopHeapType(TypeList, RType));
      }
      Returns[RTypes.size() - I - 1] = std::make_pair(Val, RefType);
    } else {
      Returns[RTypes.size() - I - 1] = std::make_pair(Val, RType);
    }
  }

  if (Retained) {
    Retained->commit();
  }

  // After execution, the value stack size should be 0.
  assuming(StackMgr.size() == 0);
  return Returns;
}

bool Executor::releaseRef(const RefVariant &Ref) noexcept {
  auto *Heap = Runtime::RefHeap::getGlobal();
  return Heap != nullptr &&
         Heap->getController()->getAllocator().releaseRef(this, Ref);
}

uint32_t Executor::releaseRefs(Span<const RefVariant> Refs) noexcept {
  return static_cast<uint32_t>(
      std::count_if(Refs.begin(), Refs.end(),
                    [this](const RefVariant &Ref) { return releaseRef(Ref); }));
}

void Executor::releaseAllRefs() noexcept {
  if (auto *Heap = Runtime::RefHeap::getGlobal()) {
    Heap->getController()->getAllocator().releaseAllRefs(this);
  }
}

namespace {
/// Return the result of `Load`, which is a value with a reference, and retain
/// the reference. Its module escapes. `Load` runs on a running mutator.
template <typename T, typename Fn>
Expect<T> loadRetained(const void *Producer, Fn &&Load) noexcept {
  EXPECTED_TRY(auto *Heap, Runtime::RefHeap::tryGetGlobal());
  EXPECTED_TRY(auto Roots, reserveHostRoots(Producer, 1));
  std::vector<ValVariant> Stack;
  const auto Reg = Heap->getController()->registerStack(Stack);
  EXPECTED_TRY(const T Val, Load());
  const auto Ref = ValVariant(Val).template get<RefVariant>();
  Runtime::markEscaped(Ref, nullptr);
  if (isRetainable(Ref)) {
    Roots.set(0, Ref);
  }
  Roots.commit();
  return Val;
}
} // namespace

Expect<ValVariant> Executor::getValueRetained(
    const Runtime::Instance::GlobalInstance &Glob) noexcept {
  if (!Glob.getGlobalType().getValType().isRefType()) {
    return Glob.getValue();
  }
  return loadRetained<ValVariant>(
      this, [&]() -> Expect<ValVariant> { return Glob.getValue(); });
}

Expect<RefVariant>
Executor::getRefRetained(const Runtime::Instance::TableInstance &Tab,
                         uint64_t Idx) noexcept {
  return loadRetained<RefVariant>(this, [&] { return Tab.loadRef(Idx); });
}

Expect<void> Executor::retainRefs(Span<const RefVariant> Refs) noexcept {
  EXPECTED_TRY(auto Roots,
               reserveHostRoots(this, static_cast<uint32_t>(Refs.size())));
  for (uint32_t I = 0; I < Refs.size(); ++I) {
    Runtime::markEscaped(Refs[I], nullptr);
    if (isRetainable(Refs[I])) {
      Roots.set(I, Refs[I]);
    }
  }
  Roots.commit();
  return {};
}

/// Async invoke function. See "include/executor/executor.h".
Async<Expect<std::vector<std::pair<ValVariant, ValType>>>>
Executor::asyncInvoke(const Runtime::Instance::FunctionInstance *FuncInst,
                      Span<const ValVariant> Params,
                      Span<const ValType> ParamTypes) {
  using Result = Expect<std::vector<std::pair<ValVariant, ValType>>>;
  struct Payload : LaunchPayload {
    Payload(Executor &Ex, const Runtime::Instance::FunctionInstance *F,
            LaunchArgs &&A) noexcept
        : Ex(Ex), Func(F), Args(std::move(A)) {}

    Expect<void> resolve(AsyncCall &Call) noexcept {
      if (unlikely(Func == nullptr)) {
        return Unexpect(ErrCode::Value::FuncNotFound);
      }
      // A host function can have no module.
      if (const auto *Mod = Func->getModule()) {
        auto &Held = const_cast<Runtime::Instance::ModuleInstance &>(*Mod);
        EXPECTED_TRY(Held.addHolder());
        Holder.reset(&Held);
      }
      return Call.reserveResults(&Ex, Func->getFuncType().getReturnTypes());
    }
    Result run(AsyncCall &Call) {
      return Ex.invoke(Func, Args.Params, Args.ParamTypes, &Call);
    }

    struct ReleaseHolder {
      void operator()(Runtime::Instance::ModuleInstance *Mod) const noexcept {
        Mod->releaseHolder();
      }
    };
    std::unique_ptr<Runtime::Instance::ModuleInstance, ReleaseHolder> Holder;
    Executor &Ex;
    const Runtime::Instance::FunctionInstance *Func;
    LaunchArgs Args;
  };
  return launch<Result>(Prod, [&]() -> Expect<Payload> {
    EXPECTED_TRY(auto Args, LaunchArgs::make(this, Params, ParamTypes));
    return Payload(*this, FuncInst, std::move(Args));
  });
}

} // namespace Executor
} // namespace WasmEdge
