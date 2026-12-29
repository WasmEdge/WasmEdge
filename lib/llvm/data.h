// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors
#pragma once

#include "llvm.h"
#include "llvm/data.h"

#include <memory>
#include <optional>

namespace WasmEdge::LLVM::DebugInfo {
class DwarfReader;
} // namespace WasmEdge::LLVM::DebugInfo

struct WasmEdge::LLVM::Data::DataContext {
#if LLVM_VERSION_MAJOR < 21
  LLVM::OrcThreadSafeContext TSContext;
  LLVM::Context getLLContext() noexcept { return TSContext.getContext(); }
  LLVM::OrcThreadSafeContext &getTSContext() noexcept { return TSContext; }
#else
  LLVM::Context LLContext = LLVM::Context::create();
  LLVM::OrcThreadSafeContext TSContext = LLVM::OrcThreadSafeContext(LLContext);
  LLVM::Context getLLContext() noexcept { return LLContext; }
  LLVM::OrcThreadSafeContext &getTSContext() noexcept { return TSContext; }
#endif
  LLVM::Module LLModule;
  LLVM::TargetMachine TM;
  bool NativeLinker = false;
  /// AOT binary version of the compiled code, for every output format.
  uint32_t Version = 0;
  std::optional<std::shared_ptr<DebugInfo::DwarfReader>> DebugReader;
  bool HasDebugInfo = false;
  DataContext() noexcept : LLModule(getLLContext(), "wasm") {}
  void resetModule() noexcept {
    LLModule = LLVM::Module(getLLContext(), "wasm");
  }
};
