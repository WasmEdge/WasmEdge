// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/spec/vmcontext.cpp - VM contexts for spec tests -----===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the SpecTest contexts that the runners on a VM share.
///
//===----------------------------------------------------------------------===//

#include "vmcontext.h"

#include "ast/type.h"
#include "common/defines.h"
#include "common/filesystem.h"
#include "loader/loader.h"
#include "validator/validator.h"

#ifdef WASMEDGE_USE_LLVM
#include "executor/executor.h"
#include "llvm/codegen.h"
#include "llvm/compiler.h"
#endif

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace WasmEdge {

namespace {

// Set the callbacks of the spec test S to make contexts of the type ContextT
// with the configuration Conf, and to run the steps on them.
template <typename ContextT>
void setCallbacks(SpecTest &S, const Configure &Conf) {
  S.onInit = [Conf](SpecTest::ContextHandle Parent,
                    const std::vector<std::pair<std::string, std::string>>
                        &SharedModules) -> SpecTest::ContextHandle {
    auto *Ctx = new ContextT(Conf);
    if (Parent != nullptr) {
      Ctx->shareModules(*static_cast<ContextT *>(Parent), SharedModules);
    }
    return Ctx;
  };
  S.onFini = [](SpecTest::ContextHandle Ctx) {
    delete static_cast<ContextT *>(Ctx);
  };
  S.onParse = [](SpecTest::ContextHandle Ctx, std::string_view Source,
                 Wast::ModuleType Type, const Configure &ParseConf) {
    return static_cast<ContextT *>(Ctx)->parse(Source, Type, ParseConf);
  };
  S.onValidate = [](SpecTest::ContextHandle Ctx, SpecTest::WasmUnit &Unit) {
    return static_cast<ContextT *>(Ctx)->validate(Unit);
  };
  S.onInstantiate = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                       SpecTest::WasmUnit &Unit) {
    return static_cast<ContextT *>(Ctx)->instantiate(ModName, Unit);
  };
  S.onRegister = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                    const std::string &Alias) {
    return static_cast<ContextT *>(Ctx)->registerAlias(ModName, Alias);
  };
  S.onInvoke = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                  const std::string &Field,
                  const std::vector<ValVariant> &Params,
                  const std::vector<ValType> &ParamTypes) {
    return static_cast<ContextT *>(Ctx)->invoke(ModName, Field, Params,
                                                ParamTypes);
  };
  S.onGet = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
               const std::string &Field) {
    return static_cast<ContextT *>(Ctx)->get(ModName, Field);
  };
  S.onCompInvoke = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                      const std::string &Field,
                      const std::vector<ComponentValVariant> &Params) {
    return static_cast<ContextT *>(Ctx)->invokeComponent(ModName, Field,
                                                         Params);
  };
  S.onCompFunction = [](SpecTest::ContextHandle Ctx, const std::string &ModName,
                        const std::string &Field) {
    return static_cast<ContextT *>(Ctx)->findComponentFunction(ModName, Field);
  };
}

} // namespace

// Always create VM with own Store to avoid module name conflicts
// from built-in host modules being re-registered in a shared Store.
SpecTestVMContext::SpecTestVMContext(const Configure &Conf)
    : VM(Conf), CompVM(Conf) {
  VM.registerModule(SpecTestMod);
}

// A thread imports each shared module of the parent VM by its alias name.
void SpecTestVMContext::shareModules(
    SpecTestVMContext &Parent,
    const std::vector<std::pair<std::string, std::string>> &SharedModules) {
  for (const auto &[ParentName, AliasName] : SharedModules) {
    if (const auto *ModInst =
            Parent.VM.getStoreManager().findModule(ParentName)) {
      VM.registerModule(AliasName, *ModInst);
    }
  }
}

// For a file type, Source is the UTF-8 path of the file. Otherwise, Source
// holds the bytes of a binary module or of a text module.
Expect<SpecTest::WasmUnit> SpecTestVMContext::parse(std::string_view Source,
                                                    Wast::ModuleType Type,
                                                    const Configure &Conf) {
  Loader::Loader Ld(Conf);
  if (Type == Wast::ModuleType::BinaryFile ||
      Type == Wast::ModuleType::TextFile) {
    return Ld.parseWasmUnit(u8path(Source));
  }
  EXPECTED_TRY(
      auto ModPtr,
      Ld.parseModule(Span<const uint8_t>(
          reinterpret_cast<const uint8_t *>(Source.data()), Source.size())));
  return SpecTest::WasmUnit(std::move(ModPtr));
}

// Validate a module or a component with the configuration of the VM.
Expect<void> SpecTestVMContext::validate(SpecTest::WasmUnit &Unit) {
  Validator::Validator Valid(VM.getExecutor().getConfigure());
  if (std::holds_alternative<std::unique_ptr<AST::Module>>(Unit)) {
    return Valid.validate(*std::get<std::unique_ptr<AST::Module>>(Unit));
  }
  return Valid.validate(
      *std::get<std::unique_ptr<AST::Component::Component>>(Unit));
}

Expect<void> SpecTestVMContext::instantiate(const std::string &ModName,
                                            SpecTest::WasmUnit &Unit) {
  using namespace std::literals;
  // A named module is registered in the store, and an anonymous module
  // becomes the active module of the VM.
  if (std::holds_alternative<std::unique_ptr<AST::Module>>(Unit)) {
    const auto &Mod = *std::get<std::unique_ptr<AST::Module>>(Unit);
    if (!ModName.empty()) {
      return VM.registerModule(ModName, Mod);
    }
    return VM.loadWasm(Mod)
        .and_then([this]() { return VM.validate(); })
        .and_then([this]() { return VM.instantiate(); });
  }
  // The component VM instantiates a parsed component only under a name. An
  // anonymous one replaces the latest one only after it instantiates.
  const auto &Comp =
      *std::get<std::unique_ptr<AST::Component::Component>>(Unit);
  if (!ModName.empty()) {
    EXPECTED_TRY(CompVM.registerComponent(ModName, Comp));
    checkComponentCompiled(ModName);
    return {};
  }
  std::string CompName = "\xFF*"s + std::to_string(ActiveCompCount++);
  EXPECTED_TRY(CompVM.registerComponent(CompName, Comp));
  checkComponentCompiled(CompName);
  if (!ActiveCompName.empty()) {
    EXPECTED_TRY(CompVM.unregisterComponent(ActiveCompName));
  }
  ActiveCompName = std::move(CompName);
  return {};
}

Expect<void> SpecTestVMContext::registerAlias(const std::string &ModName,
                                              const std::string &Alias) {
  auto &StoreMgr = VM.getStoreManager();
  const Runtime::Instance::ModuleInstance *ModInst =
      StoreMgr.findModule(ModName);
  if (ModInst == nullptr) {
    return Unexpect(ErrCode::Value::WrongInstanceAddress);
  }
  // A register replaces an earlier one of the same name. Only the old name
  // leaves the store, so the old instance keeps the imports that use it.
  if (StoreMgr.findModule(Alias) != nullptr) {
    EXPECTED_TRY(StoreMgr.unregisterModule(Alias));
  }
  // The executor adds the name, because VM::registerModule resets the stage
  // of the VM, and the active module must stay usable.
  return VM.getExecutor().registerModule(StoreMgr, *ModInst, Alias);
}

// A named module is registered in the store manager, and an anonymous module
// is the active module of the VM.
Expect<std::vector<std::pair<ValVariant, ValType>>>
SpecTestVMContext::invoke(const std::string &ModName, const std::string &Field,
                          const std::vector<ValVariant> &Params,
                          const std::vector<ValType> &ParamTypes) {
  if (!ModName.empty()) {
    return VM.execute(ModName, Field, Params, ParamTypes);
  }
  return VM.execute(Field, Params, ParamTypes);
}

Expect<std::pair<ValVariant, ValType>>
SpecTestVMContext::get(const std::string &ModName, const std::string &Field) {
  const Runtime::Instance::ModuleInstance *ModInst =
      ModName.empty() ? VM.getActiveModule()
                      : VM.getStoreManager().findModule(ModName);
  if (ModInst == nullptr) {
    return Unexpect(ErrCode::Value::WrongInstanceAddress);
  }
  Runtime::Instance::GlobalInstance *GlobInst =
      ModInst->findGlobalExports(Field);
  if (unlikely(GlobInst == nullptr)) {
    return Unexpect(ErrCode::Value::WrongInstanceAddress);
  }
  const auto &Value = GlobInst->getValue();
  const auto &Type = GlobInst->getGlobalType().getValType();
  // A null reference has the bottom type of the declared type, as an invoke
  // reports it.
  if (Type.isRefType() && Value.get<RefVariant>().isNull()) {
    return std::make_pair(
        Value, ValType(TypeCode::RefNull, AST::TypeMatcher::getBottomHeapType(
                                              ModInst->getTypeList(), Type)));
  }
  return std::make_pair(Value, Type);
}

Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>
SpecTestVMContext::invokeComponent(
    const std::string &ModName, const std::string &Field,
    const std::vector<ComponentValVariant> &Params) {
  return CompVM.execute(getCompName(ModName), Field, Params);
}

const Runtime::Instance::ComponentFunctionInstance *
SpecTestVMContext::findComponentFunction(const std::string &ModName,
                                         const std::string &Field) {
  const auto *CompInst =
      CompVM.getStoreManager().findInstance(getCompName(ModName));
  return CompInst != nullptr ? CompInst->findExportedFunction(Field) : nullptr;
}

const std::string &
SpecTestVMContext::getCompName(const std::string &ModName) const {
  return ModName.empty() ? ActiveCompName : ModName;
}

void SpecTestVMContext::checkComponentCompiled(const std::string &CompName) {
  const auto Mode =
      VM.getExecutor().getConfigure().getRuntimeConfigure().getRunMode();
  if (Mode != RunMode::JIT && Mode != RunMode::AOT) {
    return;
  }
  // A fallback to the interpreter gives the same results, so only the
  // compiled code on the core modules tells the two apart.
  std::vector<const Runtime::Instance::ComponentInstance *> Insts = {
      CompVM.getStoreManager().findInstance(CompName)};
  while (!Insts.empty()) {
    const auto *Inst = Insts.back();
    Insts.pop_back();
    if (Inst == nullptr) {
      continue;
    }
    for (uint32_t I = 0; auto Mod = Inst->getModule(I); ++I) {
      const auto CodeSegs = (*Mod)->getCodeSection().getContent();
      if (!CodeSegs.empty() && !CodeSegs[0].getSymbol()) {
        ADD_FAILURE() << "a core module of the component is not compiled";
      }
    }
    for (uint32_t I = 0; auto Nested = Inst->getComponentInstance(I); ++I) {
      Insts.push_back(*Nested);
    }
  }
}

#ifdef WASMEDGE_USE_LLVM
SpecTestAOTContext::SpecTestAOTContext(const Configure &Conf)
    : SpecTestVMContext(Conf), CompileConf(Conf) {}

Expect<SpecTest::WasmUnit> SpecTestAOTContext::parse(std::string_view Source,
                                                     Wast::ModuleType Type,
                                                     const Configure &Conf) {
  // A buffer or an inline text has no compilation step.
  if (Type != Wast::ModuleType::BinaryFile &&
      Type != Wast::ModuleType::TextFile) {
    return SpecTestVMContext::parse(Source, Type, Conf);
  }
  EXPECTED_TRY(auto Unit, compile(std::string(Source)));
  if (Unit) {
    return std::move(*Unit);
  }
  // Parse a file that the loader or the validator rejects again, so that the
  // error comes in its phase.
  return SpecTestVMContext::parse(Source, Type, Conf);
}

Expect<std::optional<SpecTest::WasmUnit>>
SpecTestAOTContext::compile(const std::string &FileName) {
  using namespace std::literals;
  WasmEdge::Loader::Loader Loader(CompileConf);
  WasmEdge::Validator::Validator ValidatorEngine(CompileConf);
  auto Data = Loader.loadFile(u8path(FileName));
  if (!Data) {
    return std::nullopt;
  }
  auto Input = Loader.parseCompileInput(*Data);
  if (!Input) {
    return std::nullopt;
  }
  WasmEdge::LLVM::Compiler Compiler(CompileConf);
  WasmEdge::LLVM::CodeGen CodeGen(CompileConf);
  const bool IsNative = CompileConf.getCompilerConfigure().getOutputFormat() ==
                        CompilerConfigure::OutputFormat::Native;
  auto Path = u8path(FileName);
  Path.replace_extension(u8path(
      IsNative ? std::string_view(WASMEDGE_LIB_EXTENSION) : ".aot.wasm"sv));
  WasmEdge::Loader::Loader Ld(CompileConf,
                              &WasmEdge::Executor::Executor::Intrinsics);
  if (Input->Component) {
    // The core modules of the component are compiled.
    if (!ValidatorEngine.validate(*Input->Component)) {
      return std::nullopt;
    }
    EXPECTED_TRY(auto Compiled, Compiler.compile(*Input->Component));
    EXPECTED_TRY(
        CodeGen.codegen(*Data, *Input->Component, std::move(Compiled), Path));
    EXPECTED_TRY(auto ASTComp, Ld.parseComponent(Path));
    return SpecTest::WasmUnit(std::move(ASTComp));
  }
  auto &Module = Input->Module;
  if (!ValidatorEngine.validate(*Module)) {
    return std::nullopt;
  }
  // The code generator embeds the binary format of the module.
  EXPECTED_TRY(auto Code, Loader.compileBinary(*Input));
  EXPECTED_TRY(
      auto Compiled,
      Compiler.compile(*Module, WasmEdge::LLVM::Compiler::Consumer::CodeGen));
  EXPECTED_TRY(CodeGen.codegen(Code, std::move(Compiled), Path));
  EXPECTED_TRY(auto ASTMod, Ld.parseModule(Path));
  const auto &Codes = ASTMod->getCodeSection().getContent();
  EXPECT_TRUE(Codes.empty() || Codes.front().getSymbol() != false)
      << FileName << " did not load as compiled code";
  return SpecTest::WasmUnit(std::move(ASTMod));
}
#endif

void setVMCallbacks(SpecTest &S, const Configure &Conf) {
  setCallbacks<SpecTestVMContext>(S, Conf);
}

#ifdef WASMEDGE_USE_LLVM
void setAOTCallbacks(SpecTest &S, const Configure &Conf) {
  setCallbacks<SpecTestAOTContext>(S, Conf);
}
#endif

} // namespace WasmEdge
