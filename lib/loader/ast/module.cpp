// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "loader/aot_section.h"
#include "loader/loader.h"
#include "loader/shared_library.h"
#include "runtime/sharedstate.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif

using namespace std::literals;

namespace WasmEdge {
namespace Loader {

// Load binary to construct Module node. See "include/loader/loader.h".
Expect<void> Loader::loadModule(AST::Module &Mod,
                                std::optional<uint64_t> Bound) {
  uint64_t StartOffset = FMgr.getOffset();
  auto ReportError = [](auto E) {
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
    return E;
  };

  // Variables to record the loaded section types.
  HasDataSection = false;
  std::vector<uint8_t> Secs = {0x0BU, 0x0AU, 0x0CU, 0x09U, 0x08U, 0x07U, 0x06U,
                               0x0DU, 0x05U, 0x04U, 0x03U, 0x02U, 0x01U};
  uint64_t Offset = FMgr.getOffset();

  // Read Section index and create Section nodes.
  while (!Bound.has_value() || Bound.value() > Offset - StartOffset) {
    uint8_t NewSectionId = 0x00;
    // If not read section ID, seems the end of file and break.
    if (auto Res = FMgr.readByte()) {
      NewSectionId = *Res;
    } else {
      if (Res.error() == ErrCode::Value::UnexpectedEnd) {
        break;
      } else {
        return logLoadError(Res.error(), FMgr.getLastOffset(),
                            ASTNodeAttr::Module);
      }
    }

    // Sections except the custom section should be unique and in order.
    if (NewSectionId > 0x00U && NewSectionId < 0x0EU) {
      while (Secs.size() > 0 && Secs.back() != NewSectionId) {
        Secs.pop_back();
      }
      if (Secs.empty()) {
        return logLoadError(ErrCode::Value::JunkSection, FMgr.getLastOffset(),
                            ASTNodeAttr::Module);
      }
      Secs.pop_back();
    }

    switch (NewSectionId) {
    case 0x00:
      Mod.getCustomSections().emplace_back();
      EXPECTED_TRY(
          loadSection(Mod.getCustomSections().back()).map_error(ReportError));
      break;
    case 0x01:
      EXPECTED_TRY(loadSection(Mod.getTypeSection()).map_error(ReportError));
      break;
    case 0x02:
      EXPECTED_TRY(loadSection(Mod.getImportSection()).map_error(ReportError));
      break;
    case 0x03:
      EXPECTED_TRY(
          loadSection(Mod.getFunctionSection()).map_error(ReportError));
      break;
    case 0x04:
      EXPECTED_TRY(loadSection(Mod.getTableSection()).map_error(ReportError));
      break;
    case 0x05:
      EXPECTED_TRY(loadSection(Mod.getMemorySection()).map_error(ReportError));
      break;
    case 0x06:
      EXPECTED_TRY(loadSection(Mod.getGlobalSection()).map_error(ReportError));
      break;
    case 0x07:
      EXPECTED_TRY(loadSection(Mod.getExportSection()).map_error(ReportError));
      break;
    case 0x08:
      EXPECTED_TRY(loadSection(Mod.getStartSection()).map_error(ReportError));
      break;
    case 0x09:
      EXPECTED_TRY(loadSection(Mod.getElementSection()).map_error(ReportError));
      break;
    case 0x0A:
      EXPECTED_TRY(loadSection(Mod.getCodeSection()).map_error(ReportError));
      break;
    case 0x0B:
      EXPECTED_TRY(loadSection(Mod.getDataSection()).map_error(ReportError));
      break;
    case 0x0C:
      // This section is for BulkMemoryOperations proposal.
      if (!Conf.hasProposal(Proposal::BulkMemoryOperations)) {
        return logNeedProposal(ErrCode::Value::MalformedSection,
                               Proposal::BulkMemoryOperations,
                               FMgr.getLastOffset(), ASTNodeAttr::Module);
      }
      EXPECTED_TRY(
          loadSection(Mod.getDataCountSection()).map_error(ReportError));
      HasDataSection = true;
      break;
    case 0x0D:
      // This section is for ExceptionHandling proposal.
      if (!Conf.hasProposal(Proposal::ExceptionHandling)) {
        return logNeedProposal(ErrCode::Value::MalformedSection,
                               Proposal::ExceptionHandling,
                               FMgr.getLastOffset(), ASTNodeAttr::Module);
      }
      EXPECTED_TRY(loadSection(Mod.getTagSection()).map_error(ReportError));
      break;
    default:
      return logLoadError(ErrCode::Value::MalformedSection,
                          FMgr.getLastOffset(), ASTNodeAttr::Module);
    }

    Offset = FMgr.getOffset();
  }

  AST::linkTagTypes(Mod);

  // Verify that the function section and code section match.
  if (Mod.getFunctionSection().getContent().size() !=
      Mod.getCodeSection().getContent().size()) {
    spdlog::error(ErrCode::Value::IncompatibleFuncCode);
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
    return Unexpect(ErrCode::Value::IncompatibleFuncCode);
  }

  // Verify that the data count section and data segments match.
  if (Mod.getDataCountSection().getContent()) {
    if (Mod.getDataSection().getContent().size() !=
        *(Mod.getDataCountSection().getContent())) {
      spdlog::error(ErrCode::Value::IncompatibleDataCount);
      spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
      return Unexpect(ErrCode::Value::IncompatibleDataCount);
    }
  }

  return {};
}

// Check that compiled code can run here. See "include/loader/loader.h".
Expect<Symbol<const Executable::IntrinsicsTable *>>
Loader::admitExecutable(Executable &Exec) {
  auto IntrinsicsSymbol = Exec.getIntrinsics();
  if (unlikely(!IntrinsicsSymbol)) {
    logRefusedCode("The symbol of the intrinsics table is missing."sv);
    return Unexpect(ErrCode::Value::MalformedVersion);
  }
  if (unlikely(!Exec.isGCCapable())) {
    logRefusedCode("The marker of code that can join a collection is "
                   "missing."sv);
    return Unexpect(ErrCode::Value::MalformedVersion);
  }
  // Bind the image to the intrinsics table of the state. An image that another
  // runtime copy bound stays with it.
  const auto *const Table = static_cast<const Executable::IntrinsicsTable *>(
      Runtime::bindIntrinsics(IntrinsicsTable));
  const Executable::IntrinsicsTable *Found = nullptr;
  auto *const Slot = IntrinsicsSymbol.get();
#if defined(_MSC_VER) && !defined(__clang__)
  Found = static_cast<const Executable::IntrinsicsTable *>(
      _InterlockedCompareExchangePointer(
          reinterpret_cast<void *volatile *>(
              const_cast<void *>(static_cast<const volatile void *>(Slot))),
          const_cast<void *>(static_cast<const void *>(Table)), nullptr));
#else
  __atomic_compare_exchange_n(Slot, &Found, Table, false, __ATOMIC_ACQ_REL,
                              __ATOMIC_ACQUIRE);
#endif
  if (unlikely(Found != nullptr && Found != Table)) {
    logRefusedCode("Another runtime copy in the process uses the code."sv,
                   false);
    return Unexpect(ErrCode::Value::MalformedVersion);
  }
  return IntrinsicsSymbol;
}

// Setup symbols from loaded binary. See "include/loader/loader.h".
Expect<void> Loader::loadExecutable(AST::Module &Mod,
                                    std::shared_ptr<Executable> Exec) {
  auto &SubTypes = Mod.getTypeSection().getContent();
  const size_t Offset = Mod.getImportFuncCount();
  auto &CodeSegs = Mod.getCodeSection().getContent();

  // Check the symbols.
  auto FuncTypeSymbols = Exec->getTypes(SubTypes.size());
  auto CodeSymbols = Exec->getCodes(Offset, CodeSegs.size());
  if (unlikely(FuncTypeSymbols.size() != SubTypes.size())) {
    logRefusedCode(fmt::format("The code has {} of {} types."sv,
                               FuncTypeSymbols.size(), SubTypes.size()));
    return Unexpect(ErrCode::Value::MalformedVersion);
  }
  if (unlikely(CodeSymbols.size() != CodeSegs.size())) {
    logRefusedCode(fmt::format("The code has {} of {} functions."sv,
                               CodeSymbols.size(), CodeSegs.size()));
    return Unexpect(ErrCode::Value::MalformedVersion);
  }
  EXPECTED_TRY(auto IntrinsicsSymbol, admitExecutable(*Exec));

  // Set the symbols in the module. No step from here on can fail.
  uint32_t FuncTypeIdx = 0;
  for (auto &SubType : SubTypes) {
    if (SubType.getCompositeType().isFunc()) {
      SubType.getCompositeType().getFuncType().setSymbol(
          std::move(FuncTypeSymbols[FuncTypeIdx]));
    }
    FuncTypeIdx++;
  }
  for (size_t I = 0; I < CodeSegs.size(); ++I) {
    CodeSegs[I].setSymbol(std::move(CodeSymbols[I]));
  }
  Mod.setSymbol(std::move(IntrinsicsSymbol));

  return {};
}

Expect<void> Loader::loadUniversalWASM(AST::Module &Mod) {
  if (Conf.getRuntimeConfigure().getRunMode() == RunMode::AOT) {
    auto Exec = std::make_shared<AOTSection>();
    if (auto Res = Exec->load(Mod.getAOTSection()); unlikely(!Res)) {
      spdlog::warn("AOT was requested but loading the AOT section failed: "
                   "{}, falling back to interpreter."sv,
                   Res.error());
    } else {
      if (loadExecutable(Mod, Exec)) {
        return {};
      }
    }
  }

  // Fallback to the interpreter mode case: Re-read the code section, if any.
  WASMType = InputType::WASM;
  if (Mod.getCodeSection().getContent().empty()) {
    return {};
  }
  FMgr.seek(Mod.getCodeSection().getStartOffset());
  return loadSection(Mod.getCodeSection()).map_error([](auto E) {
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
    return E;
  });
}

Expect<std::string> Loader::loadModuleAOT(AST::AOTSection &AOTSection) {
  std::string Refusal;
  // Find and read the AOT custom section first. Jump over the others.
  // This loop checks whether the input is a universal WASM.
  // Therefore, if the configuration is set to force interpreter mode, skip
  // this.
  while (WASMType != InputType::SharedLibrary) {
    // This loop only scans custom sections and reads the AOT section.
    // For other general errors, break and handle them in the sequential
    // parsing below.
    uint8_t NewSectionId = 0x00;
    if (auto Res = FMgr.readByte()) {
      NewSectionId = *Res;
    } else {
      break;
    }

    if (NewSectionId == 0x00U) {
      // Load the section size.
      uint32_t ContentSize = 0;
      if (auto Res = FMgr.readU32()) {
        ContentSize = *Res;
      } else {
        break;
      }
      if (ContentSize > FMgr.getRemainSize()) {
        break;
      }

      // Load the section name.
      auto StartOffset = FMgr.getOffset();
      std::string Name;
      if (auto Res = FMgr.readName()) {
        // The UTF-8 failure case will be ignored here.
        Name = std::move(*Res);
      }

      auto ReadSize = FMgr.getOffset() - StartOffset;
      if (ContentSize < ReadSize) {
        // Syntax error caused by overread. Jump to the next section.
        FMgr.seek(StartOffset + ContentSize);
        continue;
      }

      if (Name == "wasmedge") {
        // Found the AOT section in universal WASM. Load the AOT code.
        Refusal = fmt::format("The section is malformed.{}"sv, CompileAgain);
        // Read the content.
        std::vector<uint8_t> Content;
        if (auto Res = FMgr.readBytes(ContentSize - ReadSize)) {
          Content = std::move(*Res);
        } else {
          break;
        }

        // Load the AOT section.
        FileMgr VecMgr;
        AST::AOTSection NewAOTSection;
        VecMgr.setCode(Content);
        if (loadSection(VecMgr, NewAOTSection, Refusal)) {
          Refusal.clear();
          // Also handle the duplicated AOT sections case.
          // If the new AOT section discovered, use the new one.
          WASMType = InputType::UniversalWASM;
          AOTSection = std::move(NewAOTSection);
        } else {
          // If the new AOT section load failed, use the old one or the
          // interpreter mode.
          if (WASMType == InputType::UniversalWASM) {
            spdlog::info(
                "    Load AOT section failed. Use the previous succeeded one."sv);
          }
        }
      } else {
        // Found other custom sections. Jump to the next section.
        FMgr.seek(StartOffset + ContentSize);
        continue;
      }
    } else {
      if (auto Res = FMgr.jumpContent(); unlikely(!Res)) {
        break;
      }
    }
  }
  return Refusal;
}

} // namespace Loader
} // namespace WasmEdge
