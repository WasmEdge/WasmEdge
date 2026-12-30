// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/spec/apicontext.cpp - C API contexts for spec tests -===//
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

#include "apicontext.h"

#include "common/defines.h"
#include "common/filesystem.h"
#include "common/int128.h"
#include "hostfunc_c.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <variant>

namespace WasmEdge {

namespace {
Proposal ProposalList[] = {
    // Should be in reversed order due to the proposal dependencies.
    Proposal::WideArithmetic,
    Proposal::Memory64,
    Proposal::ExceptionHandling,
    Proposal::Threads,
    Proposal::Annotations,
    Proposal::RelaxSIMD,
    Proposal::MultiMemories,
    Proposal::GC,
    Proposal::FunctionReferences,
    Proposal::ExtendedConst,
    Proposal::TailCall,
    Proposal::SIMD,
    Proposal::ReferenceTypes,
    Proposal::BulkMemoryOperations,
    Proposal::MultiValue,
    Proposal::SignExtensionOperators,
    Proposal::NonTrapFloatToIntConversions,
    Proposal::ImportExportMutGlobals};

WasmEdge_ConfigureContext *createConf(const Configure &Conf) {
  auto *Cxt = WasmEdge_ConfigureCreate();
  for (auto &I : ProposalList) {
    if (!Conf.hasProposal(I)) {
      WasmEdge_ConfigureRemoveProposal(Cxt, static_cast<WasmEdge_Proposal>(I));
    } else {
      WasmEdge_ConfigureAddProposal(Cxt, static_cast<WasmEdge_Proposal>(I));
    }
  }
  WasmEdge_ConfigureSetRunMode(
      Cxt,
      static_cast<WasmEdge_RunMode>(Conf.getRuntimeConfigure().getRunMode()));
  WasmEdge_ConfigureSetFlag(Cxt, WasmEdge_ConfigureFlag_WAT,
                            Conf.isEnableWAT());
  return Cxt;
}

// Convert a result of the C API into the result of a step.
Expect<void> convResult(WasmEdge_Result Res) {
  if (!WasmEdge_ResultOK(Res)) {
    return Unexpect(static_cast<ErrCode::Value>(WasmEdge_ResultGetCode(Res)));
  }
  return {};
}

// Wrap a string without a copy. The string must outlive the result.
WasmEdge_String wrapString(const std::string &Str) {
  return WasmEdge_StringWrap(Str.data(), static_cast<uint32_t>(Str.length()));
}

// The C handle of an AST module is the pointer of the internal AST::Module.
const WasmEdge_ASTModuleContext *getASTModCxt(const SpecTest::WasmUnit &Unit) {
  return reinterpret_cast<const WasmEdge_ASTModuleContext *>(
      std::get<std::unique_ptr<AST::Module>>(Unit).get());
}

std::pair<ValVariant, ValType> convToVal(const WasmEdge_Value &CVal) {
  std::array<uint8_t, 8> R;
  std::copy_n(CVal.Type.Data, 8, R.begin());
#if defined(__x86_64__) || defined(__aarch64__) || defined(__s390x__) ||       \
    (defined(__riscv) && __riscv_xlen == 64)
#if defined(_WIN64)
  return std::make_pair(
      ValVariant((static_cast<WasmEdge::uint128_t>(CVal.Value.High) << 64) |
                 CVal.Value.Low),
      ValType(R));
#else
  return std::make_pair(ValVariant(CVal.Value), ValType(R));
#endif
#else
  return std::make_pair(
      ValVariant(WasmEdge::uint128_t(CVal.Value.High, CVal.Value.Low)),
      ValType(R));
#endif
}

WasmEdge_Value convFromVal(const ValVariant &Val, const ValType &Type) {
  WasmEdge_Value CVal;
  std::copy_n(Type.getRawData().cbegin(), 8, CVal.Type.Data);
#if defined(__x86_64__) || defined(__aarch64__) || defined(__s390x__) ||       \
    (defined(__riscv) && __riscv_xlen == 64)
#if defined(_WIN64)
  WasmEdge::uint128_t U128 = Val.get<WasmEdge::uint128_t>();
  CVal.Value.Low = static_cast<uint64_t>(U128);
  CVal.Value.High = static_cast<uint64_t>(U128 >> 64);
#else
  CVal.Value = Val.get<WasmEdge::uint128_t>();
#endif
#else
  WasmEdge::uint128_t U128 = Val.get<WasmEdge::uint128_t>();
  CVal.Value.Low = U128.low();
  CVal.Value.High = static_cast<uint64_t>(U128.high());
#endif
  return CVal;
}

std::vector<std::pair<ValVariant, ValType>>
convToValVec(const std::vector<WasmEdge_Value> &CVals) {
  std::vector<std::pair<ValVariant, ValType>> Vals(CVals.size());
  std::transform(CVals.cbegin(), CVals.cend(), Vals.begin(),
                 [](const WasmEdge_Value &Val) { return convToVal(Val); });
  return Vals;
}

std::vector<WasmEdge_Value> convFromValVec(const std::vector<ValVariant> &Vals,
                                           const std::vector<ValType> &Types) {
  std::vector<WasmEdge_Value> CVals(Vals.size());
  for (uint32_t I = 0; I < Vals.size(); I++) {
    CVals[I] = convFromVal(Vals[I], Types[I]);
  }
  return CVals;
}

// Set the callbacks of the spec test S to make contexts of the type ContextT
// with the configuration Conf, and to run the steps on them.
template <typename ContextT>
void setCallbacks(SpecTest &S, const Configure &Conf) {
  S.OnInit = [Conf](SpecTest::ContextHandle Parent,
                    const std::vector<std::pair<std::string, std::string>>
                        &SharedModules) -> SpecTest::ContextHandle {
    auto *Ctx = new ContextT(Conf);
    if (Parent != nullptr) {
      Ctx->shareModules(*static_cast<ContextT *>(Parent), SharedModules);
    }
    return Ctx;
  };
  S.OnFini = [](SpecTest::ContextHandle Ctx) {
    delete static_cast<ContextT *>(Ctx);
  };
  // The C API has no entry for the places of a text, so they are not used.
  S.OnParse = [](SpecTest::ContextHandle Ctx, std::string_view Source,
                 WAST::ModuleType Type, const Configure &ParseConf,
                 Span<const WAT::TextPlace>) {
    return static_cast<ContextT *>(Ctx)->parse(Source, Type, ParseConf);
  };
  S.OnValidate = [](SpecTest::ContextHandle Ctx, SpecTest::WasmUnit &Unit) {
    return static_cast<ContextT *>(Ctx)->validate(Unit);
  };
  S.OnInstantiate = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                       SpecTest::WasmUnit &Unit) {
    return static_cast<ContextT *>(Ctx)->instantiate(ModName, Unit);
  };
  S.OnRegister = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                    const std::string &Alias) {
    return static_cast<ContextT *>(Ctx)->registerAlias(ModName, Alias);
  };
  S.OnInvoke = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                  const std::string &Field,
                  const std::vector<ValVariant> &Params,
                  const std::vector<ValType> &ParamTypes) {
    return static_cast<ContextT *>(Ctx)->invoke(ModName, Field, Params,
                                                ParamTypes);
  };
  S.OnGet = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
               const std::string &Field) {
    return static_cast<ContextT *>(Ctx)->get(ModName, Field);
  };
}

} // namespace

// The C API has no entry to share only the memories of a module, so a thread
// gets the whole instance. The test suites share only shared memories.
void SpecTestAPIContext::shareModules(
    SpecTestAPIContext &Parent,
    const std::vector<std::pair<std::string, std::string>> &SharedModules) {
  for (const auto &[ParentName, AliasName] : SharedModules) {
    if (const WasmEdge_ModuleInstanceContext *ModCxt =
            WasmEdge_StoreFindModule(Parent.StoreCxt, wrapString(ParentName))) {
      registerImport(wrapString(AliasName), ModCxt);
    }
  }
}

// The C API has no entry for a format, so its loader finds a text from the
// bytes of the source, whatever the type of the script is.
Expect<SpecTest::WasmUnit> SpecTestAPIContext::parse(std::string_view Source,
                                                     WAST::ModuleType Type,
                                                     const Configure &) {
  WasmEdge_ASTModuleContext *ASTMod = nullptr;
  WasmEdge_Result Res;
  if (Type == WAST::ModuleType::BinaryFile ||
      Type == WAST::ModuleType::TextFile) {
    Res = WasmEdge_LoaderParseFromFile(LoadCxt, &ASTMod,
                                       std::string(Source).c_str());
  } else {
    Res = WasmEdge_LoaderParseFromBuffer(
        LoadCxt, &ASTMod, reinterpret_cast<const uint8_t *>(Source.data()),
        static_cast<uint32_t>(Source.size()));
  }
  EXPECTED_TRY(convResult(Res));
  // Take the ownership. Reinterpret the C handle as the internal
  // AST::Module.
  return SpecTest::WasmUnit(
      std::unique_ptr<AST::Module>(reinterpret_cast<AST::Module *>(ASTMod)));
}

Expect<void> SpecTestAPIContext::validate(SpecTest::WasmUnit &Unit) {
  return convResult(WasmEdge_ValidatorValidate(ValidCxt, getASTModCxt(Unit)));
}

// The executor adds the name, and the instance keeps its owner.
Expect<void> SpecTestAPIContext::registerAlias(const std::string &ModName,
                                               const std::string &Alias) {
  const WasmEdge_ModuleInstanceContext *ModCxt =
      WasmEdge_StoreFindModule(StoreCxt, wrapString(ModName));
  if (ModCxt == nullptr) {
    return Unexpect(ErrCode::Value::WrongInstanceAddress);
  }
  return convResult(WasmEdge_ExecutorRegisterImportWithAlias(
      ExecCxt, StoreCxt, ModCxt, wrapString(Alias)));
}

Expect<std::pair<ValVariant, ValType>>
SpecTestAPIContext::get(const std::string &ModName, const std::string &Field) {
  const WasmEdge_ModuleInstanceContext *ModCxt = findModule(ModName);
  if (ModCxt == nullptr) {
    return Unexpect(ErrCode::Value::WrongInstanceAddress);
  }
  WasmEdge_GlobalInstanceContext *GlobCxt =
      WasmEdge_ModuleInstanceFindGlobal(ModCxt, wrapString(Field));
  if (GlobCxt == nullptr) {
    return Unexpect(ErrCode::Value::WrongInstanceAddress);
  }
  return convToVal(WasmEdge_GlobalInstanceGetValue(GlobCxt));
}

const WasmEdge_ModuleInstanceContext *
SpecTestAPIContext::findModule(const std::string &ModName) const {
  if (ModName.empty()) {
    return getActiveModule();
  }
  return WasmEdge_StoreFindModule(StoreCxt, wrapString(ModName));
}

SpecTestAPIVMContext::SpecTestAPIVMContext(const Configure &Conf) {
  WasmEdge_ConfigureContext *ConfCxt = createConf(Conf);
  VM = WasmEdge_VMCreate(ConfCxt, nullptr);
  WasmEdge_ConfigureDelete(ConfCxt);
  LoadCxt = WasmEdge_VMGetLoaderContext(VM);
  ValidCxt = WasmEdge_VMGetValidatorContext(VM);
  ExecCxt = WasmEdge_VMGetExecutorContext(VM);
  StoreCxt = WasmEdge_VMGetStoreContext(VM);
  TestModCxt = createSpecTestModule();
  WasmEdge_VMRegisterModuleFromImport(VM, TestModCxt);
}

SpecTestAPIVMContext::~SpecTestAPIVMContext() {
  WasmEdge_VMDelete(VM);
  WasmEdge_ModuleInstanceDelete(TestModCxt);
}

// A named module is registered in the store, and an anonymous module
// becomes the active module of the VM.
Expect<void> SpecTestAPIVMContext::instantiate(const std::string &ModName,
                                               SpecTest::WasmUnit &Unit) {
  const WasmEdge_ASTModuleContext *ASTModCxt = getASTModCxt(Unit);
  if (!ModName.empty()) {
    return convResult(WasmEdge_VMRegisterModuleFromASTModule(
        VM, wrapString(ModName), ASTModCxt));
  }
  EXPECTED_TRY(convResult(WasmEdge_VMLoadWasmFromASTModule(VM, ASTModCxt)));
  EXPECTED_TRY(convResult(WasmEdge_VMValidate(VM)));
  return convResult(WasmEdge_VMInstantiate(VM));
}

Expect<std::vector<std::pair<ValVariant, ValType>>>
SpecTestAPIVMContext::invoke(const std::string &ModName,
                             const std::string &Field,
                             const std::vector<ValVariant> &Params,
                             const std::vector<ValType> &ParamTypes) {
  const bool IsNamed = !ModName.empty();
  const WasmEdge_String ModStr = wrapString(ModName);
  const WasmEdge_String FieldStr = wrapString(Field);
  // The function type gives the count of the returns.
  const WasmEdge_FunctionTypeContext *FuncType =
      IsNamed ? WasmEdge_VMGetFunctionTypeRegistered(VM, ModStr, FieldStr)
              : WasmEdge_VMGetFunctionType(VM, FieldStr);
  if (FuncType == nullptr) {
    return Unexpect(ErrCode::Value::FuncNotFound);
  }
  std::vector<WasmEdge_Value> CParams = convFromValVec(Params, ParamTypes);
  std::vector<WasmEdge_Value> CReturns(
      WasmEdge_FunctionTypeGetReturnsLength(FuncType));
  const uint32_t ParamLen = static_cast<uint32_t>(CParams.size());
  const uint32_t ReturnLen = static_cast<uint32_t>(CReturns.size());
  const WasmEdge_Result Res =
      IsNamed
          ? WasmEdge_VMExecuteRegistered(VM, ModStr, FieldStr, CParams.data(),
                                         ParamLen, CReturns.data(), ReturnLen)
          : WasmEdge_VMExecute(VM, FieldStr, CParams.data(), ParamLen,
                               CReturns.data(), ReturnLen);
  EXPECTED_TRY(convResult(Res));
  return convToValVec(CReturns);
}

void SpecTestAPIVMContext::registerImport(
    WasmEdge_String Alias, const WasmEdge_ModuleInstanceContext *ModCxt) {
  WasmEdge_VMRegisterModuleFromImportWithAlias(VM, Alias, ModCxt);
}

const WasmEdge_ModuleInstanceContext *
SpecTestAPIVMContext::getActiveModule() const {
  return WasmEdge_VMGetActiveModule(VM);
}

SpecTestAPIAOTContext::SpecTestAPIAOTContext(const Configure &Conf)
    : SpecTestAPIVMContext(Conf) {
  WasmEdge_ConfigureContext *ConfCxt = createConf(Conf);
  WasmEdge_ConfigureCompilerSetOptimizationLevel(
      ConfCxt, WasmEdge_CompilerOptimizationLevel_O0);
  WasmEdge_ConfigureCompilerSetOutputFormat(
      ConfCxt, WasmEdge_CompilerOutputFormat_Native);
  CompilerCxt = WasmEdge_CompilerCreate(ConfCxt);
  WasmEdge_ConfigureDelete(ConfCxt);
}

SpecTestAPIAOTContext::~SpecTestAPIAOTContext() {
  WasmEdge_CompilerDelete(CompilerCxt);
}

Expect<SpecTest::WasmUnit> SpecTestAPIAOTContext::parse(std::string_view Source,
                                                        WAST::ModuleType Type,
                                                        const Configure &Conf) {
  // A buffer or an inline text has no compilation step.
  if (Type != WAST::ModuleType::BinaryFile &&
      Type != WAST::ModuleType::TextFile) {
    return SpecTestAPIVMContext::parse(Source, Type, Conf);
  }
  // Parse and validate the file first, so that those errors come in their
  // phase. Then compile a valid file, and parse the shared library.
  EXPECTED_TRY(auto Unit, SpecTestAPIVMContext::parse(Source, Type, Conf));
  std::string LoadPath(Source);
  if (validate(Unit)) {
    EXPECTED_TRY(LoadPath, compile(LoadPath));
  }
  return SpecTestAPIVMContext::parse(LoadPath, Type, Conf);
}

Expect<std::string>
SpecTestAPIAOTContext::compile(const std::string &FileName) {
  auto Path = u8path(FileName);
  Path.replace_extension(u8path(WASMEDGE_LIB_EXTENSION));
  const auto SOPath = u8string(Path);
  EXPECTED_TRY(convResult(
      WasmEdge_CompilerCompile(CompilerCxt, FileName.c_str(), SOPath.c_str())));
  return SOPath;
}

SpecTestAPIStepsContext::SpecTestAPIStepsContext(const Configure &Conf) {
  WasmEdge_ConfigureContext *ConfCxt = createConf(Conf);
  StoreCxt = WasmEdge_StoreCreate();
  StatCxt = WasmEdge_StatisticsCreate();
  LoadCxt = WasmEdge_LoaderCreate(ConfCxt);
  ValidCxt = WasmEdge_ValidatorCreate(ConfCxt);
  ExecCxt = WasmEdge_ExecutorCreate(ConfCxt, StatCxt);
  WasmEdge_ConfigureDelete(ConfCxt);
  TestModCxt = createSpecTestModule();
  WasmEdge_ExecutorRegisterImport(ExecCxt, StoreCxt, TestModCxt);
}

SpecTestAPIStepsContext::~SpecTestAPIStepsContext() {
  WasmEdge_LoaderDelete(LoadCxt);
  WasmEdge_ValidatorDelete(ValidCxt);
  WasmEdge_ExecutorDelete(ExecCxt);
  WasmEdge_StoreDelete(StoreCxt);
  WasmEdge_StatisticsDelete(StatCxt);
  WasmEdge_ModuleInstanceDelete(TestModCxt);
  for (auto &&ModCxt : InstantiatedMod) {
    WasmEdge_ModuleInstanceDelete(ModCxt);
  }
  InstantiatedMod.clear();
}

// A named module is registered in the store, and an anonymous module
// becomes the active module of the context.
Expect<void> SpecTestAPIStepsContext::instantiate(const std::string &ModName,
                                                  SpecTest::WasmUnit &Unit) {
  const WasmEdge_ASTModuleContext *ASTModCxt = getASTModCxt(Unit);
  WasmEdge_ModuleInstanceContext *ModCxt = nullptr;
  if (ModName.empty()) {
    EXPECTED_TRY(convResult(
        WasmEdge_ExecutorInstantiate(ExecCxt, &ModCxt, StoreCxt, ASTModCxt)));
    ActiveModCxt = ModCxt;
  } else {
    EXPECTED_TRY(convResult(WasmEdge_ExecutorRegister(
        ExecCxt, &ModCxt, StoreCxt, ASTModCxt, wrapString(ModName))));
  }
  InstantiatedMod.push_back(ModCxt);
  return {};
}

Expect<std::vector<std::pair<ValVariant, ValType>>>
SpecTestAPIStepsContext::invoke(const std::string &ModName,
                                const std::string &Field,
                                const std::vector<ValVariant> &Params,
                                const std::vector<ValType> &ParamTypes) {
  WasmEdge_FunctionInstanceContext *FuncCxt =
      WasmEdge_ModuleInstanceFindFunction(findModule(ModName),
                                          wrapString(Field));
  if (FuncCxt == nullptr) {
    return Unexpect(ErrCode::Value::FuncNotFound);
  }
  // The function type gives the count of the returns.
  const WasmEdge_FunctionTypeContext *FuncType =
      WasmEdge_FunctionInstanceGetFunctionType(FuncCxt);
  std::vector<WasmEdge_Value> CParams = convFromValVec(Params, ParamTypes);
  std::vector<WasmEdge_Value> CReturns(
      WasmEdge_FunctionTypeGetReturnsLength(FuncType));
  EXPECTED_TRY(convResult(WasmEdge_ExecutorInvoke(
      ExecCxt, FuncCxt, CParams.data(), static_cast<uint32_t>(CParams.size()),
      CReturns.data(), static_cast<uint32_t>(CReturns.size()))));
  return convToValVec(CReturns);
}

void SpecTestAPIStepsContext::registerImport(
    WasmEdge_String Alias, const WasmEdge_ModuleInstanceContext *ModCxt) {
  WasmEdge_ExecutorRegisterImportWithAlias(ExecCxt, StoreCxt, ModCxt, Alias);
}

const WasmEdge_ModuleInstanceContext *
SpecTestAPIStepsContext::getActiveModule() const {
  return ActiveModCxt;
}

void setAPIVMCallbacks(SpecTest &S, const Configure &Conf) {
  setCallbacks<SpecTestAPIVMContext>(S, Conf);
}

void setAPIAOTCallbacks(SpecTest &S, const Configure &Conf) {
  setCallbacks<SpecTestAPIAOTContext>(S, Conf);
}

void setAPIStepsCallbacks(SpecTest &S, const Configure &Conf) {
  setCallbacks<SpecTestAPIStepsContext>(S, Conf);
}

} // namespace WasmEdge
