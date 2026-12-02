// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "loader/aot_section.h"
#include "loader/loader.h"
#include "loader/shared_library.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace Loader {

namespace {
Expect<void> loadBranchHints(Span<const Byte> Content,
                             AST::BranchHintSection &Sec) {
  FileMgr VecMgr;
  VecMgr.setCode(Content);
  EXPECTED_TRY(uint32_t FuncCnt, VecMgr.readU32());
  for (uint32_t I = 0; I < FuncCnt; ++I) {
    EXPECTED_TRY(uint32_t FuncIdx, VecMgr.readU32());
    if (!Sec.getContent().empty() &&
        FuncIdx <= Sec.getContent().back().FuncIdx) {
      return Unexpect(ErrCode::Value::IllegalGrammar);
    }
    auto &Func = Sec.getContent().emplace_back();
    Func.FuncIdx = FuncIdx;
    EXPECTED_TRY(uint32_t HintCnt, VecMgr.readU32());
    for (uint32_t J = 0; J < HintCnt; ++J) {
      EXPECTED_TRY(uint32_t Offset, VecMgr.readU32());
      EXPECTED_TRY(uint32_t Size, VecMgr.readU32());
      EXPECTED_TRY(Byte Value, VecMgr.readByte());
      if ((!Func.Hints.empty() && Offset <= Func.Hints.back().Offset) ||
          Size != 1 || Value > 1) {
        return Unexpect(ErrCode::Value::IllegalGrammar);
      }
      Func.Hints.push_back({Offset, Value == 1});
    }
  }
  if (VecMgr.getRemainSize() != 0) {
    return Unexpect(ErrCode::Value::SectionSizeMismatch);
  }
  return {};
}
} // namespace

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
  bool HasBranchHintSection = false;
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
    case 0x00: {
      auto &Custom = Mod.getCustomSections().emplace_back();
      EXPECTED_TRY(loadSection(Custom).map_error(ReportError));
      if (Custom.getName() != "metadata.code.branch_hint"sv) {
        break;
      }
      // The branch hint section only gives hints, so a misplaced or malformed
      // one is ignored instead of failing the module.
      if (HasBranchHintSection) {
        spdlog::warn("Ignoring the duplicated branch hint section at offset "
                     "{}."sv,
                     Custom.getStartOffset());
      } else if (std::find(Secs.begin(), Secs.end(), 0x0AU) == Secs.end()) {
        spdlog::warn("Ignoring the branch hint section after the code section "
                     "at offset {}."sv,
                     Custom.getStartOffset());
      } else {
        AST::BranchHintSection Hints;
        if (auto Res = loadBranchHints(Custom.getContent(), Hints); !Res) {
          spdlog::warn("Ignoring the malformed branch hint section at offset "
                       "{}: {}"sv,
                       Custom.getStartOffset(), Res.error());
        } else {
          Mod.getBranchHintSection() = std::move(Hints);
        }
      }
      HasBranchHintSection = true;
      break;
    }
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

  setTagFunctionType(Mod.getTagSection(), Mod.getImportSection(),
                     Mod.getTypeSection());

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

// Setup symbols from loaded binary. See "include/loader/loader.h".
Expect<void> Loader::loadExecutable(AST::Module &Mod,
                                    std::shared_ptr<Executable> Exec) {
  auto &SubTypes = Mod.getTypeSection().getContent();
  const size_t Offset = Mod.getImportFuncCount();
  auto &CodeSegs = Mod.getCodeSection().getContent();

  // Check the symbols.
  auto FuncTypeSymbols = Exec->getTypes(SubTypes.size());
  auto CodeSymbols = Exec->getCodes(Offset, CodeSegs.size());
  auto IntrinsicsSymbol = Exec->getIntrinsics();
  if (unlikely(FuncTypeSymbols.size() != SubTypes.size())) {
    spdlog::error("    AOT section -- number of types not matching:{} {}, "
                  "use interpreter mode instead."sv,
                  FuncTypeSymbols.size(), SubTypes.size());
    return Unexpect(ErrCode::Value::IllegalGrammar);
  }
  if (unlikely(CodeSymbols.size() != CodeSegs.size())) {
    spdlog::error("    AOT section -- number of codes not matching:{} {}, "
                  "use interpreter mode instead."sv,
                  CodeSymbols.size(), CodeSegs.size());
    return Unexpect(ErrCode::Value::IllegalGrammar);
  }
  if (unlikely(!IntrinsicsSymbol)) {
    spdlog::error("    AOT section -- intrinsics table symbol not found, use "
                  "interpreter mode instead."sv);
    return Unexpect(ErrCode::Value::IllegalGrammar);
  }

  // Set the symbols in the module.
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
  // loadExecutable is reached only when native code is being prepared (AOT
  // load or JIT compile). Patch the intrinsics-table pointer embedded in
  // the produced executable so the native code can call back into the
  // runtime.
  if (auto &Symbol = Mod.getSymbol()) {
    *Symbol = IntrinsicsTable;
  }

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
      spdlog::warn("AOT was requested but linking the AOT executable failed, "
                   "falling back to interpreter."sv);
    }
  }

  // Fallback to the interpreter mode case: Re-read the code section.
  WASMType = InputType::WASM;
  FMgr.seek(Mod.getCodeSection().getStartOffset());
  return loadSection(Mod.getCodeSection()).map_error([](auto E) {
    spdlog::error(ErrInfo::InfoAST(ASTNodeAttr::Module));
    return E;
  });
}

Expect<void> Loader::loadModuleAOT(AST::AOTSection &AOTSection) {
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
        if (auto Res = loadSection(VecMgr, NewAOTSection)) {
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
          } else {
            spdlog::info(
                "    Load AOT section failed. Use interpreter mode instead."sv);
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
  return {};
}

} // namespace Loader
} // namespace WasmEdge
