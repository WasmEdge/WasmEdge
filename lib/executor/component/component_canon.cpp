// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "executor/component/executor.h"

#include "common/errinfo.h"
#include "common/spdlog.h"

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace Executor {

namespace Component {

// Run a canonical built-in. See "include/executor/component/canon.h".
Expect<void> CanonFunction::run(const Runtime::CallingFrame &,
                                Span<const ValVariant> Args,
                                Span<ValVariant> Rets) {
  auto Res = Exec.runCanon(*this, Args, Rets);
  // The thread can have another stop state after a park.
  Executor::reloadStop();
  return Res;
}

} // namespace Component

// Resolve the canonical options. See "include/executor/component/executor.h".
Expect<Runtime::Component::CanonOptions> ComponentExecutor::getCanonOptions(
    Runtime::Instance::ComponentInstance &CompInst,
    const AST::Component::Canonical &Canon) {
  Runtime::Component::CanonOptions Opts;
  Opts.Inst = &CompInst;
  for (const auto &Opt : Canon.getOptions()) {
    switch (Opt.getCode()) {
    case ComponentCanonOptCode::Encode_UTF8:
      Opts.Encoding = Runtime::Component::StringEncoding::UTF8;
      break;
    case ComponentCanonOptCode::Encode_UTF16:
      Opts.Encoding = Runtime::Component::StringEncoding::UTF16;
      break;
    case ComponentCanonOptCode::Encode_Latin1:
      Opts.Encoding = Runtime::Component::StringEncoding::Latin1UTF16;
      break;
    case ComponentCanonOptCode::Memory: {
      EXPECTED_TRY(Opts.Mem, CompInst.getCoreMemory(Opt.getIndex()));
      break;
    }
    case ComponentCanonOptCode::Realloc: {
      EXPECTED_TRY(Opts.Realloc, CompInst.getCoreFunction(Opt.getIndex()));
      break;
    }
    case ComponentCanonOptCode::PostReturn: {
      EXPECTED_TRY(Opts.PostReturn, CompInst.getCoreFunction(Opt.getIndex()));
      break;
    }
    case ComponentCanonOptCode::Async:
      Opts.Async = true;
      break;
    case ComponentCanonOptCode::Callback: {
      EXPECTED_TRY(Opts.Callback, CompInst.getCoreFunction(Opt.getIndex()));
      break;
    }
    default:
      spdlog::error(ErrCode::Value::ComponentInvalidCanonOption);
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_CanonOpt));
      return Unexpect(ErrCode::Value::ComponentInvalidCanonOption);
    }
  }
  // The canonical ABI calls realloc and the callback with these types.
  const ValType I32Type(TypeCode::I32);
  const ValType Ptr(Opts.isMemory64() ? TypeCode::I64 : TypeCode::I32);
  if (Opts.Realloc != nullptr) {
    EXPECTED_TRY(checkCoreFuncType(
        *Opts.Realloc, AST::FunctionType({Ptr, Ptr, Ptr, Ptr}, {Ptr})));
  }
  if (Opts.Callback != nullptr) {
    EXPECTED_TRY(checkCoreFuncType(
        *Opts.Callback,
        AST::FunctionType({I32Type, I32Type, I32Type}, {I32Type})));
  }
  return Opts;
}

// Flatten a function type. See "include/executor/component/executor.h".
Expect<AST::FunctionType> ComponentExecutor::flattenFuncType(
    const Runtime::Instance::ComponentInstance &TypeInst,
    const AST::Component::FuncType &FuncType,
    const Runtime::Component::CanonOptions &Opts, bool IsLift) {
  const bool IsMem64 = Opts.isMemory64();
  const ValType Ptr(IsMem64 ? TypeCode::I64 : TypeCode::I32);
  std::vector<ValType> Params, Results;
  // A lift lowers the parameters into the instance and lifts the result out
  // of it; a lower does the reverse.
  for (const auto &Param : FuncType.getParamList()) {
    EXPECTED_TRY(flattenType(TypeInst, Param.getValType(), IsMem64,
                             IsLift ? Opts.Inst : nullptr, Params));
  }
  if (const auto &Result = FuncType.getResult(); Result.has_value()) {
    EXPECTED_TRY(flattenType(TypeInst, *Result, IsMem64,
                             IsLift ? nullptr : Opts.Inst, Results));
  }
  if (IsLift) {
    if (Params.size() > MaxFlatParams) {
      Params.assign(1, Ptr);
    }
    if (Opts.Async) {
      // An async lift returns the packed callback code, or nothing.
      Results.clear();
      if (Opts.Callback != nullptr) {
        Results.emplace_back(TypeCode::I32);
      }
    } else if (Results.size() > MaxFlatResults) {
      Results.assign(1, Ptr);
    }
    return AST::FunctionType(Params, Results);
  }
  // Past the limit the parameters go through memory and a result pointer is
  // the last parameter; an async lower returns the packed subtask state.
  const bool ParamsIndirect =
      Params.size() > (Opts.Async ? MaxFlatAsyncParams : MaxFlatParams);
  const bool ResultsIndirect =
      Opts.Async ? !Results.empty() : Results.size() > MaxFlatResults;
  if (ParamsIndirect) {
    Params.assign(1, Ptr);
  }
  if (ResultsIndirect) {
    Params.push_back(Ptr);
    Results.clear();
  }
  if (Opts.Async) {
    Results.assign(1, ValType(TypeCode::I32));
  }
  return AST::FunctionType(Params, Results);
}

// Check the type of a core function. See
// "include/executor/component/executor.h".
Expect<void> ComponentExecutor::checkCoreFuncType(
    const Runtime::Instance::FunctionInstance &Func,
    const AST::FunctionType &Expected) {
  const auto &Got = Func.getFuncType();
  if (Got.getParamTypes() == Expected.getParamTypes() &&
      Got.getReturnTypes() == Expected.getReturnTypes()) {
    return {};
  }
  spdlog::error(ErrCode::Value::ComponentUnexpectedType);
  spdlog::error(
      ErrInfo::InfoMismatch(Expected.getParamTypes(), Expected.getReturnTypes(),
                            Got.getParamTypes(), Got.getReturnTypes()));
  return Unexpect(ErrCode::Value::ComponentUnexpectedType);
}

// Instantiate canon section. See "include/executor/component/executor.h".
Expect<void>
ComponentExecutor::instantiate(Runtime::Instance::ComponentInstance &CompInst,
                               const AST::Component::CanonSection &CanonSec) {
  const ValType I32Type(TypeCode::I32);
  auto ReportError = [](auto E) {
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Canonical));
    return E;
  };
  auto Fail = [](ErrCode::Value Code) -> Expect<void> {
    spdlog::error(Code);
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Canonical));
    return Unexpect(Code);
  };
  for (const auto &Canon : CanonSec.getContent()) {
    const auto Code = Canon.getOpCode();
    EXPECTED_TRY(auto Opts,
                 getCanonOptions(CompInst, Canon).map_error(ReportError));
    const bool IsMem64 = Opts.isMemory64();
    const ValType Ptr(IsMem64 ? TypeCode::I64 : TypeCode::I32);

    auto Builtin = [&](AST::FunctionType CoreType) {
      auto Func = std::make_unique<Component::CanonFunction>(
          *this, Code, Opts, std::move(CoreType));
      Func->setFlag(Canon.getFlagImmediate());
      Func->setConstVal(Canon.getConstVal());
      return Func;
    };
    auto SharedType = [&](const ValType &AddrType) {
      auto [Params, Results] =
          AST::Component::Canonical::getBuiltinCoreFuncType(Code, AddrType);
      return AST::FunctionType(Params, Results);
    };

    switch (Code) {
    case ComponentCanonOpCode::Lift: {
      EXPECTED_TRY(
          auto *CoreFunc,
          CompInst.getCoreFunction(Canon.getIndex()).map_error(ReportError));
      EXPECTED_TRY(const auto *TypeDef,
                   CompInst.getTypeDefinition(Canon.getTargetIndex())
                       .map_error(ReportError));
      if (TypeDef->Def == nullptr || !TypeDef->Def->isFuncType()) {
        return Fail(ErrCode::Value::ComponentUnexpectedType);
      }
      // The callee has the flattened type; post-return takes its results.
      EXPECTED_TRY(auto CoreType,
                   flattenFuncType(*TypeDef->Owner, TypeDef->Def->getFuncType(),
                                   Opts, true)
                       .map_error(ReportError));
      EXPECTED_TRY(
          checkCoreFuncType(*CoreFunc, CoreType).map_error(ReportError));
      if (Opts.PostReturn != nullptr) {
        EXPECTED_TRY(
            checkCoreFuncType(*Opts.PostReturn,
                              AST::FunctionType(CoreType.getReturnTypes(), {}))
                .map_error(ReportError));
      }
      CompInst.addFunction(
          std::make_unique<Runtime::Instance::ComponentFunctionInstance>(
              TypeDef->Def->getFuncType(), TypeDef->Owner, CoreFunc, Opts));
      break;
    }
    case ComponentCanonOpCode::Lower: {
      EXPECTED_TRY(
          auto *Callee,
          CompInst.getFunction(Canon.getIndex()).map_error(ReportError));
      EXPECTED_TRY(auto CoreType,
                   flattenFuncType(*Callee->getTypeInstance(),
                                   Callee->getFuncType(), Opts, false)
                       .map_error(ReportError));
      auto Func = Builtin(std::move(CoreType));
      Func->setCallee(Callee);
      EXPECTED_TRY(
          CompInst.addCoreHostFunction(std::move(Func)).map_error(ReportError));
      break;
    }
    case ComponentCanonOpCode::Resource__new:
    case ComponentCanonOpCode::Resource__rep:
    case ComponentCanonOpCode::Resource__drop: {
      EXPECTED_TRY(
          const auto *ResType,
          CompInst.getTypeResource(Canon.getIndex()).map_error(ReportError));
      if (ResType == nullptr) {
        return Fail(ErrCode::Value::ComponentUnexpectedType);
      }
      const ValType Rep = ResType->getRepType();
      AST::FunctionType CoreType;
      if (Code == ComponentCanonOpCode::Resource__new) {
        CoreType = AST::FunctionType({Rep}, {I32Type});
      } else if (Code == ComponentCanonOpCode::Resource__rep) {
        CoreType = AST::FunctionType({I32Type}, {Rep});
      } else {
        CoreType = AST::FunctionType({I32Type}, {});
      }
      auto Func = Builtin(std::move(CoreType));
      Func->setResource(ResType);
      EXPECTED_TRY(
          CompInst.addCoreHostFunction(std::move(Func)).map_error(ReportError));
      break;
    }
    case ComponentCanonOpCode::Task__return: {
      // The results lower as core parameters, through memory past the limit.
      std::vector<ValType> Params;
      std::vector<ComponentValType> ResultTypes;
      if (const auto &Result = Canon.getResult(); Result.has_value()) {
        EXPECTED_TRY(flattenType(CompInst, *Result, IsMem64, nullptr, Params)
                         .map_error(ReportError));
        ResultTypes.push_back(*Result);
      }
      if (Params.size() > MaxFlatParams) {
        Params.assign(1, Ptr);
      }
      auto Func = Builtin(AST::FunctionType(Params, {}));
      Func->setResultTypes(std::move(ResultTypes));
      EXPECTED_TRY(
          CompInst.addCoreHostFunction(std::move(Func)).map_error(ReportError));
      break;
    }
    case ComponentCanonOpCode::Context__get:
      EXPECTED_TRY(CompInst
                       .addCoreHostFunction(Builtin(
                           AST::FunctionType({}, {Canon.getContextType()})))
                       .map_error(ReportError));
      break;
    case ComponentCanonOpCode::Context__set:
      EXPECTED_TRY(CompInst
                       .addCoreHostFunction(Builtin(
                           AST::FunctionType({Canon.getContextType()}, {})))
                       .map_error(ReportError));
      break;
    case ComponentCanonOpCode::Stream__new:
    case ComponentCanonOpCode::Stream__read:
    case ComponentCanonOpCode::Stream__write:
    case ComponentCanonOpCode::Stream__cancel_read:
    case ComponentCanonOpCode::Stream__cancel_write:
    case ComponentCanonOpCode::Stream__drop_readable:
    case ComponentCanonOpCode::Stream__drop_writable:
    case ComponentCanonOpCode::Stream__forward:
    case ComponentCanonOpCode::Future__new:
    case ComponentCanonOpCode::Future__read:
    case ComponentCanonOpCode::Future__write:
    case ComponentCanonOpCode::Future__cancel_read:
    case ComponentCanonOpCode::Future__cancel_write:
    case ComponentCanonOpCode::Future__drop_readable:
    case ComponentCanonOpCode::Future__drop_writable:
    case ComponentCanonOpCode::Future__forward: {
      EXPECTED_TRY(
          const auto *TypeDef,
          CompInst.getTypeDefinition(Canon.getIndex()).map_error(ReportError));
      const auto *Def = TypeDef->Def;
      if (Def == nullptr || !Def->isDefValType() ||
          !(Def->getDefValType().isStreamTy() ||
            Def->getDefValType().isFutureTy())) {
        return Fail(ErrCode::Value::ComponentUnexpectedType);
      }
      auto Func = Builtin(SharedType(Ptr));
      Func->setValType(Def->getDefValType().isStreamTy()
                           ? Def->getDefValType().getStream().ValTy
                           : Def->getDefValType().getFuture().ValTy);
      Func->setTypeInstance(TypeDef->Owner);
      EXPECTED_TRY(
          CompInst.addCoreHostFunction(std::move(Func)).map_error(ReportError));
      break;
    }
    case ComponentCanonOpCode::Thread__new_indirect: {
      // The function index carries the address type of the table, and the
      // context the parameter type of the start type.
      EXPECTED_TRY(
          auto *Tab,
          CompInst.getCoreTable(Canon.getTargetIndex()).map_error(ReportError));
      const ValType TabAddr(Tab->getTableType().getLimit().is64()
                                ? TypeCode::I64
                                : TypeCode::I32);
      EXPECTED_TRY(
          const auto Start,
          CompInst.getCoreType(Canon.getIndex()).map_error(ReportError));
      const auto *StartType = std::get_if<const AST::SubType *>(&Start);
      assuming(StartType != nullptr);
      auto [Params, Results] =
          AST::Component::Canonical::getBuiltinCoreFuncType(
              Code, TabAddr,
              (*StartType)
                  ->getCompositeType()
                  .getFuncType()
                  .getParamTypes()[0]);
      auto Func = Builtin(AST::FunctionType(Params, Results));
      Func->setTable(Tab);
      EXPECTED_TRY(
          CompInst.addCoreHostFunction(std::move(Func)).map_error(ReportError));
      break;
    }
    case ComponentCanonOpCode::Waitable_set__wait:
    case ComponentCanonOpCode::Waitable_set__poll: {
      // The event payload goes to the memory of the index immediate, whose
      // address type the pointer argument carries.
      EXPECTED_TRY(
          Opts.Mem,
          CompInst.getCoreMemory(Canon.getIndex()).map_error(ReportError));
      const bool WaitMem64 = Opts.isMemory64();
      const ValType WaitPtr(WaitMem64 ? TypeCode::I64 : TypeCode::I32);
      auto Func = Builtin(SharedType(WaitPtr));
      EXPECTED_TRY(
          CompInst.addCoreHostFunction(std::move(Func)).map_error(ReportError));
      break;
    }
    case ComponentCanonOpCode::Backpressure__inc:
    case ComponentCanonOpCode::Backpressure__dec:
    case ComponentCanonOpCode::Task__cancel:
    case ComponentCanonOpCode::Thread__yield:
    case ComponentCanonOpCode::Subtask__cancel:
    case ComponentCanonOpCode::Subtask__drop:
    case ComponentCanonOpCode::Error_context__new:
    case ComponentCanonOpCode::Error_context__debug_message:
    case ComponentCanonOpCode::Error_context__drop:
    case ComponentCanonOpCode::Waitable_set__new:
    case ComponentCanonOpCode::Waitable_set__drop:
    case ComponentCanonOpCode::Waitable__join:
    case ComponentCanonOpCode::Thread__index:
    case ComponentCanonOpCode::Thread__resume_later:
    case ComponentCanonOpCode::Thread__suspend:
    case ComponentCanonOpCode::Thread__suspend_then_resume:
    case ComponentCanonOpCode::Thread__yield_then_resume:
    case ComponentCanonOpCode::Thread__suspend_then_promote:
    case ComponentCanonOpCode::Thread__yield_then_promote:
      EXPECTED_TRY(CompInst.addCoreHostFunction(Builtin(SharedType(Ptr)))
                       .map_error(ReportError));
      break;
    default:
      spdlog::error(ErrCode::Value::ComponentNotImplInstantiate);
      spdlog::error("    canonical built-in {} is not supported."sv,
                    ComponentCanonOpCodeStr[Code]);
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Canonical));
      return Unexpect(ErrCode::Value::ComponentNotImplInstantiate);
    }
  }
  return {};
}

// Dispatch a canonical built-in. See "include/executor/component/executor.h".
Expect<void> ComponentExecutor::runCanon(const Component::CanonFunction &Canon,
                                         Span<const ValVariant> Args,
                                         Span<ValVariant> Rets) {
  // A built-in that reaches outside the instance, all but the backpressure
  // and context ones, cannot run while the instance may not be left.
  switch (Canon.getOpCode()) {
  case ComponentCanonOpCode::Resource__rep:
  case ComponentCanonOpCode::Backpressure__inc:
  case ComponentCanonOpCode::Backpressure__dec:
  case ComponentCanonOpCode::Context__get:
  case ComponentCanonOpCode::Context__set:
    break;
  default:
    if (Canon.getInstance() != nullptr && !Canon.getInstance()->mayLeave()) {
      spdlog::error(ErrCode::Value::ComponentCannotLeave);
      return Unexpect(ErrCode::Value::ComponentCannotLeave);
    }
    break;
  }
  // A built-in is called by a thread of a task.
  if (getCurrentThread(*Canon.getInstance()) == nullptr) {
    spdlog::error(ErrCode::Value::ComponentTrap);
    spdlog::error("    a canonical built-in ran outside any task"sv);
    return Unexpect(ErrCode::Value::ComponentTrap);
  }
  switch (Canon.getOpCode()) {
  case ComponentCanonOpCode::Lower:
    return runCanonLower(Canon, Args, Rets);
  case ComponentCanonOpCode::Resource__new:
    return runCanonResourceNew(Canon, Args, Rets);
  case ComponentCanonOpCode::Resource__rep:
    return runCanonResourceRep(Canon, Args, Rets);
  case ComponentCanonOpCode::Resource__drop:
    return runCanonResourceDrop(Canon, Args);
  case ComponentCanonOpCode::Backpressure__inc:
    return runCanonBackpressure(Canon, true);
  case ComponentCanonOpCode::Backpressure__dec:
    return runCanonBackpressure(Canon, false);
  case ComponentCanonOpCode::Task__return:
    return runCanonTaskReturn(Canon, Args);
  case ComponentCanonOpCode::Task__cancel:
    return runCanonTaskCancel(Canon);
  case ComponentCanonOpCode::Context__get:
    return runCanonContextGet(Canon, Rets);
  case ComponentCanonOpCode::Context__set:
    return runCanonContextSet(Canon, Args);
  case ComponentCanonOpCode::Thread__yield:
    return runCanonYield(Canon, Rets);
  case ComponentCanonOpCode::Subtask__cancel:
    return runCanonSubtaskCancel(Canon, Args, Rets);
  case ComponentCanonOpCode::Subtask__drop:
    return runCanonSubtaskDrop(Canon, Args);
  case ComponentCanonOpCode::Stream__new:
    return runCanonStreamNew(Canon, Rets, true);
  case ComponentCanonOpCode::Future__new:
    return runCanonStreamNew(Canon, Rets, false);
  case ComponentCanonOpCode::Stream__read:
    return runCanonStreamCopy(Canon, Args, Rets, true, true);
  case ComponentCanonOpCode::Stream__write:
    return runCanonStreamCopy(Canon, Args, Rets, true, false);
  case ComponentCanonOpCode::Future__read:
    return runCanonStreamCopy(Canon, Args, Rets, false, true);
  case ComponentCanonOpCode::Future__write:
    return runCanonStreamCopy(Canon, Args, Rets, false, false);
  case ComponentCanonOpCode::Stream__cancel_read:
    return runCanonStreamCancel(Canon, Args, Rets, true, true);
  case ComponentCanonOpCode::Stream__cancel_write:
    return runCanonStreamCancel(Canon, Args, Rets, true, false);
  case ComponentCanonOpCode::Future__cancel_read:
    return runCanonStreamCancel(Canon, Args, Rets, false, true);
  case ComponentCanonOpCode::Future__cancel_write:
    return runCanonStreamCancel(Canon, Args, Rets, false, false);
  case ComponentCanonOpCode::Stream__drop_readable:
    return runCanonStreamDrop(Canon, Args, true, true);
  case ComponentCanonOpCode::Stream__drop_writable:
    return runCanonStreamDrop(Canon, Args, true, false);
  case ComponentCanonOpCode::Future__drop_readable:
    return runCanonStreamDrop(Canon, Args, false, true);
  case ComponentCanonOpCode::Future__drop_writable:
    return runCanonStreamDrop(Canon, Args, false, false);
  case ComponentCanonOpCode::Stream__forward:
    return runCanonStreamForward(Canon, Args, true);
  case ComponentCanonOpCode::Future__forward:
    return runCanonStreamForward(Canon, Args, false);
  case ComponentCanonOpCode::Error_context__new:
    return runCanonErrorContextNew(Canon, Args, Rets);
  case ComponentCanonOpCode::Error_context__debug_message:
    return runCanonErrorContextDebugMessage(Canon, Args);
  case ComponentCanonOpCode::Error_context__drop:
    return runCanonErrorContextDrop(Canon, Args);
  case ComponentCanonOpCode::Waitable_set__new:
    return runCanonWaitableSetNew(Canon, Rets);
  case ComponentCanonOpCode::Waitable_set__wait:
    return runCanonWaitableSetWait(Canon, Args, Rets, false);
  case ComponentCanonOpCode::Waitable_set__poll:
    return runCanonWaitableSetWait(Canon, Args, Rets, true);
  case ComponentCanonOpCode::Waitable_set__drop:
    return runCanonWaitableSetDrop(Canon, Args);
  case ComponentCanonOpCode::Waitable__join:
    return runCanonWaitableJoin(Canon, Args);
  case ComponentCanonOpCode::Thread__index:
    return runCanonThreadIndex(Canon, Rets);
  case ComponentCanonOpCode::Thread__new_indirect:
    return runCanonThreadNewIndirect(Canon, Args, Rets);
  case ComponentCanonOpCode::Thread__resume_later:
    return runCanonThreadResumeLater(Canon, Args);
  case ComponentCanonOpCode::Thread__suspend:
    return runCanonThreadSuspend(Canon, Rets);
  case ComponentCanonOpCode::Thread__suspend_then_resume:
    return runCanonThreadSwitch(Canon, Args, Rets, false, false);
  case ComponentCanonOpCode::Thread__yield_then_resume:
    return runCanonThreadSwitch(Canon, Args, Rets, true, false);
  case ComponentCanonOpCode::Thread__suspend_then_promote:
    return runCanonThreadSwitch(Canon, Args, Rets, false, true);
  case ComponentCanonOpCode::Thread__yield_then_promote:
    return runCanonThreadSwitch(Canon, Args, Rets, true, true);
  default:
    spdlog::error(ErrCode::Value::ComponentTrap);
    spdlog::error("    canonical built-in {} is not supported."sv,
                  ComponentCanonOpCodeStr[Canon.getOpCode()]);
    return Unexpect(ErrCode::Value::ComponentTrap);
  }
}

} // namespace Executor
} // namespace WasmEdge
