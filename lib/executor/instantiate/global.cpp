// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "executor/executor.h"

#include <cstdint>

namespace WasmEdge {
namespace Executor {

// Instantiate global instance. See "include/executor/executor.h".
Expect<void> Executor::instantiate(Runtime::StackManager &StackMgr,
                                   Runtime::Instance::ModuleInstance &ModInst,
                                   const AST::GlobalSection &GlobSec) {
  // A frame with the temporary module is pushed onto the stack by the caller.

  // Prepare pointers for compiled functions.
  ModInst.GlobalPtrs.resize(ModInst.getGlobalNum() +
                            GlobSec.getContent().size());

  // Set the global pointers of imported globals.
  for (uint32_t I = 0; I < ModInst.getGlobalNum(); ++I) {
    ModInst.GlobalPtrs[I] = (*ModInst.getGlobal(I))->getValueAddr();
  }

  // Iterate through the global segments to instantiate and initialize global
  // instances.
  for (const auto &GlobSeg : GlobSec.getContent()) {
    // Run the initialization expression.
    EXPECTED_TRY(runExpression(StackMgr, GlobSeg.getExpr().getInstrs())
                     .map_error([](auto E) {
                       spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Expression));
                       return E;
                     }));

    // Pop result from the stack.
    ValVariant InitValue = StackMgr.pop<ValVariant>();

    // Create and add the global instance to the module instance.
    ModInst.addGlobal(GlobSeg.getGlobalType(), InitValue);
    const auto Index = ModInst.getGlobalNum() - 1;
    Runtime::Instance::GlobalInstance *GlobInst = *ModInst.getGlobal(Index);

    // Set the global pointers of instantiated globals.
    ModInst.GlobalPtrs[Index] = GlobInst->getValueAddr();
  }
  return {};
}

} // namespace Executor
} // namespace WasmEdge
