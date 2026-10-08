// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "debuginfo/debug_info.h"
#include "debuginfo/dwarf_die.h"
#include "debuginfo/type_translator.h"

#include <llvm/DebugInfo/DWARF/DWARFDebugLine.h>
#include <llvm/DebugInfo/DWARF/DWARFDie.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace WasmEdge::LLVM::DebugInfo {

class ModuleDebugInfoImpl;

class FunctionDebugInfoImpl final : public FunctionDebugInfo {
public:
  FunctionDebugInfoImpl(ModuleDebugInfoImpl &Parent, UnitState &S,
                        llvm::Function &Fn, llvm::DISubprogram *SP,
                        DWARFDie Die) noexcept;

  void setArtificialLocation(LLVMBuilderRef B) noexcept override {
    llvm::unwrap(B)->SetCurrentDebugLocation(
        llvm::DILocation::get(Fn.getContext(), 0, 0, SP));
  }

  void setLocation(LLVMBuilderRef B, uint64_t FileOffset) noexcept override;

private:
  void collectScopes(DWARFDie Node, DWARFDie Frame, uint32_t Depth) noexcept;

  llvm::DIFile *lineFile(uint64_t FileIndex) noexcept;

  ModuleDebugInfoImpl &Parent;
  UnitState &S;
  llvm::Function &Fn;
  llvm::DISubprogram *SP;
  DWARFDie Die;
  const llvm::DWARFDebugLine::LineTable *LineTable = nullptr;
  std::vector<uint64_t> ScopeBounds;
  ScopeIndex Scopes;
  uint64_t CachedLow = 1;
  uint64_t CachedHigh = 0;
  llvm::DIScope *CachedScope = nullptr;
  llvm::DILocation *CachedInlinedAt = nullptr;
  std::unordered_map<uint64_t, llvm::DIFile *> LineFiles;
};

} // namespace WasmEdge::LLVM::DebugInfo
