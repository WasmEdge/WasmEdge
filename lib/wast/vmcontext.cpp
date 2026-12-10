// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "wast/vmcontext.h"

#include "common/errcode.h"
#include "common/filesystem.h"
#include "loader/loader.h"
#include "validator/validator.h"

#include <memory>
#include <variant>

namespace WasmEdge {
namespace WAST {

// Always create VM with own Store to avoid module name conflicts
// from built-in host modules being re-registered in a shared Store.
VMContext::VMContext(const Configure &Conf) : VM(Conf), CompVM(Conf) {
  VM.registerModule(SpecTestMod);
}

// A thread imports each shared module of the parent VM by its alias name.
void VMContext::shareModules(
    VMContext &Parent,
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
Expect<Runner::WasmUnit> VMContext::parse(std::string_view Source,
                                          ModuleType Type,
                                          const Configure &Conf) {
  Loader::Loader Ld(Conf);
  if (Type == ModuleType::BinaryFile || Type == ModuleType::TextFile) {
    return Ld.parseWasmUnit(u8path(Source));
  }
  EXPECTED_TRY(
      auto ModPtr,
      Ld.parseModule(Span<const uint8_t>(
          reinterpret_cast<const uint8_t *>(Source.data()), Source.size())));
  return Runner::WasmUnit(std::move(ModPtr));
}

// Validate a module or a component with the configuration of the VM.
Expect<void> VMContext::validate(Runner::WasmUnit &Unit) {
  Validator::Validator Valid(VM.getExecutor().getConfigure());
  if (std::holds_alternative<std::unique_ptr<AST::Module>>(Unit)) {
    return Valid.validate(*std::get<std::unique_ptr<AST::Module>>(Unit));
  }
  return Valid.validate(
      *std::get<std::unique_ptr<AST::Component::Component>>(Unit));
}

Expect<void> VMContext::instantiate(const std::string &ModName,
                                    Runner::WasmUnit &Unit) {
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
    return CompVM.registerComponent(ModName, Comp);
  }
  std::string CompName = "\xFF*"s + std::to_string(ActiveCompCount++);
  EXPECTED_TRY(CompVM.registerComponent(CompName, Comp));
  if (!ActiveCompName.empty()) {
    EXPECTED_TRY(CompVM.unregisterComponent(ActiveCompName));
  }
  ActiveCompName = std::move(CompName);
  return {};
}

Expect<void> VMContext::registerAlias(const std::string &ModName,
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
VMContext::invoke(const std::string &ModName, const std::string &Field,
                  const std::vector<ValVariant> &Params,
                  const std::vector<ValType> &ParamTypes) {
  if (!ModName.empty()) {
    return VM.execute(ModName, Field, Params, ParamTypes);
  }
  return VM.execute(Field, Params, ParamTypes);
}

Expect<std::pair<ValVariant, ValType>>
VMContext::get(const std::string &ModName, const std::string &Field) {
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
  return std::make_pair(GlobInst->getValue(),
                        GlobInst->getGlobalType().getValType());
}

Expect<std::vector<std::pair<ComponentValVariant, ComponentValType>>>
VMContext::invokeComponent(const std::string &ModName, const std::string &Field,
                           const std::vector<ComponentValVariant> &Params) {
  return CompVM.execute(getCompName(ModName), Field, Params);
}

const Runtime::Instance::ComponentFunctionInstance *
VMContext::findComponentFunction(const std::string &ModName,
                                 const std::string &Field) {
  const auto *CompInst =
      CompVM.getStoreManager().findInstance(getCompName(ModName));
  return CompInst != nullptr ? CompInst->findExportedFunction(Field) : nullptr;
}

const std::string &VMContext::getCompName(const std::string &ModName) const {
  return ModName.empty() ? ActiveCompName : ModName;
}

} // namespace WAST
} // namespace WasmEdge
