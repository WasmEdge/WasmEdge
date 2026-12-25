// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/spec/vmcontext.h - VM contexts for spec tests -------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the SpecTest contexts that the runners on a VM share.
///
//===----------------------------------------------------------------------===//

#pragma once

#include "spectest.h"
#include "wast/vmcontext.h"

#include <optional>
#include <string>
#include <string_view>

namespace WasmEdge {

#ifdef WASMEDGE_USE_LLVM
/// The execution context on a VM that loads a module file through the AOT
/// compiler, in the output format of its configuration.
class SpecTestAOTContext : public WAST::VMContext {
public:
  SpecTestAOTContext(const Configure &Conf);

  Expect<SpecTest::WasmUnit> parse(std::string_view Source,
                                   WAST::ModuleType Type, const Configure &Conf,
                                   Span<const WAT::TextPlace> Places) override;

private:
  // Compile the module file of the type Type and load the result. The result
  // is std::nullopt if the loader or the validator rejects the file.
  Expect<std::optional<SpecTest::WasmUnit>> compile(const std::string &FileName,
                                                    WAST::ModuleType Type);

  const Configure CompileConf;
};
#endif

/// Set the callbacks of the spec test S to run on WAST::VMContext contexts
/// with the configuration Conf.
void setVMCallbacks(SpecTest &S, const Configure &Conf);

#ifdef WASMEDGE_USE_LLVM
/// Set the callbacks of the spec test S to run on SpecTestAOTContext contexts
/// with the configuration Conf.
void setAOTCallbacks(SpecTest &S, const Configure &Conf);
#endif

} // namespace WasmEdge
