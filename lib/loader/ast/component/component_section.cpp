// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "loader/loader.h"

#include <algorithm>
#include <cstdint>

using namespace std::literals;

namespace WasmEdge {
namespace Loader {

// Load component core:module section. See "include/loader/loader.h".
Expect<void> Loader::loadSection(AST::Component::CoreModuleSection &Sec) {
  return loadSectionContent(Sec, [this, &Sec]() -> Expect<void> {
    auto ReportError = [](auto E) {
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_CoreMod));
      return E;
    };
    auto ExpectedSize = Sec.getContentSize();
    auto StartOffset = FMgr.getOffset();

    EXPECTED_TRY(auto Preamble, Loader::loadPreamble().map_error(ReportError));
    auto &[WasmMagic, Ver] = Preamble;
    if (unlikely(Ver != ModuleVersion)) {
      return logLoadError(ErrCode::Value::MalformedVersion,
                          FMgr.getLastOffset(), ASTNodeAttr::Comp_Sec_CoreMod);
    }
    AST::Module &CoreMod = Sec.getContent();
    CoreMod.getMagic() = WasmMagic;
    CoreMod.getVersion() = Ver;

    auto Offset = FMgr.getOffset();
    if (unlikely(ExpectedSize < Offset - StartOffset)) {
      return logLoadError(ErrCode::Value::UnexpectedEnd, FMgr.getLastOffset(),
                          ASTNodeAttr::Comp_Sec_CoreMod);
    }

    const uint64_t Bound = ExpectedSize - (Offset - StartOffset);

    // In the AOT run mode, a core module can hold an AOT section, as a
    // universal WASM does. The input type is that of this module only.
    const InputType OuterType = WASMType;
    const bool IsAOT = Conf.getRuntimeConfigure().getRunMode() == RunMode::AOT;
    if (IsAOT) {
      EXPECTED_TRY(loadModuleAOT(CoreMod.getAOTSection(), Bound));
      FMgr.seek(Offset);
    }
    auto Res = loadModule(CoreMod, Bound);
    if (Res && IsAOT && WASMType == InputType::WASM) {
      HasCoreModuleWithoutAOT = true;
    }
    if (Res && IsAOT && WASMType == InputType::UniversalWASM) {
      // The fallback reads the code section again, and the size check of this
      // section needs the offset that the module ends at.
      const uint64_t EndOffset = FMgr.getOffset();
      Res = loadUniversalWASM(CoreMod);
      FMgr.seek(EndOffset);
      if (CoreMod.getSymbol()) {
        // The executable holds the code, so the copies of the AST that the
        // instances make do not carry it.
        CoreMod.getAOTSection() = AST::AOTSection();
        auto &CustomSecs = CoreMod.getCustomSections();
        CustomSecs.erase(std::remove_if(CustomSecs.begin(), CustomSecs.end(),
                                        [](const AST::CustomSection &Custom) {
                                          return Custom.getName() ==
                                                 "wasmedge"sv;
                                        }),
                         CustomSecs.end());
      }
    }
    WASMType = OuterType;
    return Res.map_error(ReportError);
  });
}

// Load component core:instance section. See "include/loader/loader.h".
Expect<void> Loader::loadSection(AST::Component::CoreInstanceSection &Sec) {
  return loadSectionContent(Sec, [this, &Sec]() {
    return loadSectionContentVec(
        Sec, [this](AST::Component::CoreInstance &Instance) {
          return loadInstance(Instance);
        });
  });
}

// Load component core:type section. See "include/loader/loader.h".
Expect<void> Loader::loadSection(AST::Component::CoreTypeSection &Sec) {
  return loadSectionContent(Sec, [this, &Sec]() {
    return loadSectionContentVec(
        Sec, [this](AST::Component::CoreDefType &Ty) { return loadType(Ty); });
  });
}

// Load component nested-component section. See "include/loader/loader.h".
Expect<void> Loader::loadSection(AST::Component::ComponentSection &Sec) {
  return loadSectionContent(Sec, [this, &Sec]() -> Expect<void> {
    auto ReportError = [](auto E) {
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_Component));
      return E;
    };
    auto ExpectedSize = Sec.getContentSize();
    auto StartOffset = FMgr.getOffset();

    EXPECTED_TRY(auto Preamble, loadPreamble().map_error(ReportError));
    auto &[WasmMagic, Ver] = Preamble;
    if (unlikely(Ver != ComponentVersion)) {
      return logLoadError(ErrCode::Value::MalformedVersion,
                          FMgr.getLastOffset(),
                          ASTNodeAttr::Comp_Sec_Component);
    }
    auto NestedComp = std::make_unique<AST::Component::Component>();
    NestedComp->getMagic() = WasmMagic;
    NestedComp->getVersion() = {Ver[0], Ver[1]};
    NestedComp->getLayer() = {Ver[2], Ver[3]};

    auto Offset = FMgr.getOffset();
    if (unlikely(ExpectedSize < Offset - StartOffset)) {
      return logLoadError(ErrCode::Value::UnexpectedEnd, FMgr.getLastOffset(),
                          ASTNodeAttr::Component);
    }

    EXPECTED_TRY(
        loadComponent(*NestedComp, ExpectedSize - (Offset - StartOffset))
            .map_error(ReportError));
    Sec.getContent() = std::move(NestedComp);
    return {};
  });
}

// Load component instance section. See "include/loader/loader.h".
Expect<void> Loader::loadSection(AST::Component::InstanceSection &Sec) {
  return loadSectionContent(Sec, [this, &Sec]() {
    return loadSectionContentVec(Sec,
                                 [this](AST::Component::Instance &Instance) {
                                   return loadInstance(Instance);
                                 });
  });
}

// Load component alias section. See "include/loader/loader.h".
Expect<void> Loader::loadSection(AST::Component::AliasSection &Sec) {
  return loadSectionContent(Sec, [this, &Sec]() {
    return loadSectionContentVec(
        Sec, [this](AST::Component::Alias &Alias) { return loadAlias(Alias); });
  });
}

// Load component type section. See "include/loader/loader.h".
Expect<void> Loader::loadSection(AST::Component::TypeSection &Sec) {
  return loadSectionContent(Sec, [this, &Sec]() {
    return loadSectionContentVec(
        Sec, [this](AST::Component::DefType &Ty) { return loadType(Ty); });
  });
}

// Load component cannon section. See "include/loader/loader.h".
Expect<void> Loader::loadSection(AST::Component::CanonSection &Sec) {
  return loadSectionContent(Sec, [this, &Sec]() {
    return loadSectionContentVec(
        Sec, [this](AST::Component::Canonical &C) { return loadCanonical(C); });
  });
}

// Load component start section. See "include/loader/loader.h".
Expect<void> Loader::loadSection(AST::Component::StartSection &Sec) {
  return loadSectionContent(Sec, [this, &Sec]() -> Expect<void> {
    return loadStart(Sec.getContent()).map_error([](auto E) {
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Comp_Sec_Start));
      return E;
    });
  });
}

// Load component import section. See "include/loader/loader.h".
Expect<void> Loader::loadSection(AST::Component::ImportSection &Sec) {
  return loadSectionContent(Sec, [this, &Sec]() {
    return loadSectionContentVec(
        Sec, [this](AST::Component::Import &C) { return loadImport(C); });
  });
}

// Load component export section. See "include/loader/loader.h".
Expect<void> Loader::loadSection(AST::Component::ExportSection &Sec) {
  return loadSectionContent(Sec, [this, &Sec]() {
    return loadSectionContentVec(
        Sec, [this](AST::Component::Export &C) { return loadExport(C); });
  });
}

// Load component value section. See "include/loader/loader.h".
Expect<void> Loader::loadSection(AST::Component::ValueSection &Sec) {
  return loadSectionContent(Sec, [this, &Sec]() {
    return loadSectionContentVec(
        Sec, [this](AST::Component::Value &C) { return loadValue(C); });
  });
}

} // namespace Loader
} // namespace WasmEdge
