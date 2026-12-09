// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/api/helper.cpp - Spec test helpers for C API --------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains tests of Wasm test suites extracted by wast2json.
/// Test Suites: https://github.com/WebAssembly/spec/tree/master/test/core
/// wast2json: https://webassembly.github.io/wabt/doc/wast2json.1.html
///
//===----------------------------------------------------------------------===//

#include "helper.h"

#include <algorithm>
#include <cstdint>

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
} // namespace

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
  WasmEdge_ConfigureSetEnableWAT(Cxt, Conf.isEnableWAT());
  return Cxt;
}

ErrCode convResult(WasmEdge_Result Res) {
  return static_cast<ErrCode::Value>(WasmEdge_ResultGetCode(Res));
}

std::pair<ValVariant, ValType> convToVal(const WasmEdge_Value &CVal) {
  std::array<uint8_t, 8> R;
  std::copy_n(CVal.Type.Data, 8, R.begin());
#if defined(__x86_64__) || defined(__aarch64__) || defined(__s390x__) || \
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
#if defined(__x86_64__) || defined(__aarch64__) || defined(__s390x__) || \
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

Expect<void> registerAlias(WasmEdge_ExecutorContext *ExecCxt,
                           WasmEdge_StoreContext *StoreCxt,
                           const std::string &ModName,
                           const std::string &Alias) {
  WasmEdge_String ModStr = WasmEdge_StringWrap(
      ModName.data(), static_cast<uint32_t>(ModName.length()));
  const WasmEdge_ModuleInstanceContext *ModCxt =
      WasmEdge_StoreFindModule(StoreCxt, ModStr);
  if (ModCxt == nullptr) {
    return Unexpect(ErrCode::Value::WrongInstanceAddress);
  }
  WasmEdge_String AliasStr =
      WasmEdge_StringWrap(Alias.data(), static_cast<uint32_t>(Alias.length()));
  WasmEdge_Result Res = WasmEdge_ExecutorRegisterImportWithAlias(
      ExecCxt, StoreCxt, ModCxt, AliasStr);
  if (!WasmEdge_ResultOK(Res)) {
    return Unexpect(convResult(Res));
  }
  return {};
}

} // namespace WasmEdge
