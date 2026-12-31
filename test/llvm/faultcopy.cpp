// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/llvm/faultcopy.cpp - A copy of the runtime ----------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file is a shared library with its own static copy of the runtime. The
/// library exports only the functions of this file, so no symbol of its runtime
/// binds to the runtime of the program that loads it.
///
//===----------------------------------------------------------------------===//

#include "common/configure.h"
#include "common/defines.h"
#include "common/filesystem.h"
#include "executor/executor.h"
#include "loader/loader.h"
#include "runtime/storemgr.h"
#include "validator/validator.h"

#include <cstdint>

/// Load the universal file `Path` in AOT mode and call its export `Name`,
/// which has no parameters. Gives the error code, or 0.
extern "C" WASMEDGE_EXPORT uint32_t runFaultCopy(const char *Path,
                                                 const char *Name) noexcept {
  using namespace WasmEdge;
  Configure Conf;
  Conf.getRuntimeConfigure().setRunMode(RunMode::AOT);
  Loader::Loader Load(Conf, &Executor::Executor::Intrinsics);
  auto Mod = Load.parseModule(u8path(Path));
  if (!Mod) {
    return static_cast<uint32_t>(Mod.error().getEnum());
  }
  if (auto Res = Validator::Validator(Conf).validate(**Mod); !Res) {
    return static_cast<uint32_t>(Res.error().getEnum());
  }
  Executor::Executor Ex(Conf);
  Runtime::StoreManager Store;
  auto Inst = Ex.instantiateModule(Store, **Mod);
  if (!Inst) {
    return static_cast<uint32_t>(Inst.error().getEnum());
  }
  const auto *Func = (*Inst)->findFuncExports(Name);
  if (Func == nullptr) {
    return static_cast<uint32_t>(ErrCode::Value::FuncNotFound);
  }
  auto Res = Ex.invoke(Func, {}, {});
  return Res ? 0U : static_cast<uint32_t>(Res.error().getEnum());
}

/// The number of the shadow records of the last fault in this copy, on the
/// calling thread.
extern "C" WASMEDGE_EXPORT uint32_t getRecords() noexcept {
  const auto *D = WasmEdge::getDispatch();
  return D != nullptr ? D->Diagnostics.Count : UINT32_MAX;
}
