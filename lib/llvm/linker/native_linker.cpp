// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "linker/native_linker.h"

#include "common/defines.h"
#include "common/filesystem.h"
#include "common/spdlog.h"
#include "linker/architecture.h"
#include "linker/compact_unwind.h"
#include "linker/eh_frame.h"
#include "linker/elf_writer.h"
#include "linker/layout.h"
#include "linker/macho_writer.h"
#include "linker/object_reader.h"
#include "linker/output_file.h"
#include "linker/pe_writer.h"
#include "linker/relocation.h"
#include "linker/thunks.h"
#include "linker/universal_wasm_writer.h"
#include "linker/writer.h"

#include <llvm/BinaryFormat/ELF.h>
#include <llvm/Config/llvm-config.h>

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace WasmEdge {
namespace LLVM {
namespace Linker {

namespace {

using namespace std::literals;

Expect<void> linkError() noexcept {
  return Unexpect(ErrCode::Value::IllegalPath);
}

Unexpected<ErrCode> makeStageError(std::string_view Stage) noexcept {
  spdlog::error("native linker: {} failed"sv, Stage);
  return Unexpect(ErrCode::Value::IllegalPath);
}

template <typename T>
Expect<T> logStage(Expect<T> Result, std::string_view Stage) noexcept {
  if (!Result) {
    spdlog::error("native linker: {} failed"sv, Stage);
  }
  return Result;
}

ErrCode reportDiagnostic(const Diagnostic &Value) {
  std::string Message = fmt::format("native linker: {}"sv, Value.Message);
  if (Value.Section) {
    Message += fmt::format("; section={}"sv, *Value.Section);
  }
  if (Value.Symbol) {
    Message += fmt::format("; symbol={}"sv, *Value.Symbol);
  }
  if (Value.RelocationType) {
    Message += fmt::format("; relocation={}"sv, *Value.RelocationType);
  }
  if (Value.Offset) {
    Message += fmt::format("; offset={}"sv, *Value.Offset);
  }
  if (!Value.SectionName.empty()) {
    Message += fmt::format("; section name='{}'"sv, Value.SectionName);
  }
  if (!Value.SymbolName.empty()) {
    Message += fmt::format("; symbol name='{}'"sv, Value.SymbolName);
  }
  spdlog::error("{}"sv, Message);
  switch (Value.Kind) {
  case DiagnosticKind::Malformed:
    return ErrCode::Value::MalformedSection;
  case DiagnosticKind::Unsupported:
    return ErrCode::Value::AOTNotImpl;
  case DiagnosticKind::IO:
    return ErrCode::Value::IllegalPath;
  }
  assumingUnreachable();
}

template <typename T> Expect<T> report(LinkExpect<T> Result) {
  if (Result) {
    if constexpr (std::is_void_v<T>) {
      return {};
    } else {
      return std::move(*Result);
    }
  }
  return Unexpect(reportDiagnostic(Result.error()));
}

std::optional<Target> getHostTarget() noexcept {
  return Internal::getTarget(AOT::kHostArchitecture);
}

ObjectFormat getHostFormat() noexcept {
#if WASMEDGE_OS_LINUX
  return ObjectFormat::ELF;
#elif WASMEDGE_OS_MACOS
  return ObjectFormat::MachO;
#elif WASMEDGE_OS_WINDOWS
  return ObjectFormat::COFF;
#else
#error Unsupported host object format
#endif
}

} // namespace

bool Internal::isARMFloatABICompatible(ObjectFormat Format, Target TargetValue,
                                       uint32_t Flags,
                                       bool HardFloatHost) noexcept {
  if (Format != ObjectFormat::ELF || TargetValue != Target::ARM) {
    return true;
  }
  constexpr uint32_t Mask =
      llvm::ELF::EF_ARM_ABI_FLOAT_SOFT | llvm::ELF::EF_ARM_ABI_FLOAT_HARD;
  const uint32_t Expected = HardFloatHost ? llvm::ELF::EF_ARM_ABI_FLOAT_HARD
                                          : llvm::ELF::EF_ARM_ABI_FLOAT_SOFT;
  return (Flags & Mask) == Expected;
}

namespace {

Expect<void> validateOutputKind(const std::filesystem::path &Output,
                                OutputKind Kind, ObjectFormat Format) noexcept {
  if (Output.empty()) {
    return makeStageError("output path validation"sv);
  }
  const bool Matches =
      Kind == OutputKind::UniversalWasm ||
      (Kind == OutputKind::ELF && Format == ObjectFormat::ELF) ||
      (Kind == OutputKind::MachO && Format == ObjectFormat::MachO) ||
      (Kind == OutputKind::PE && Format == ObjectFormat::COFF);
  if (!Matches) {
    return makeStageError("output kind validation"sv);
  }
  return {};
}

Expect<void> prepareLayout(LinkGraph &Graph, OutputKind Kind) {
  if (Kind == OutputKind::MachO && !Graph.getCompactUnwind().empty()) {
    EXPECTED_TRY(report(Graph.pruneUnreferencedMachOEHFrame()));
    EXPECTED_TRY(
        logStage(reserveMachOUnwindInfo(Graph), "unwind info reservation"sv));
  }
  if (Kind == OutputKind::ELF) {
    EXPECTED_TRY(report(addARMExidxBoundaries(Graph)));
  }
  if (Kind == OutputKind::UniversalWasm &&
      Graph.getFormat() == ObjectFormat::MachO) {
    EXPECTED_TRY(logStage(convertCompactUnwindToEHFrame(Graph),
                          "compact unwind conversion"sv));
  }
  return {};
}

Expect<void> placeSections(LinkGraph &Graph, OutputKind Kind) {
  switch (Kind) {
  case OutputKind::ELF:
    return report(ELFWriter::layout(Graph));
  case OutputKind::MachO:
    return report(MachOWriter::layout(Graph));
  case OutputKind::PE:
    return report(PEWriter::layout(Graph));
  case OutputKind::UniversalWasm: {
    const uint64_t ImageBase =
        Graph.getFormat() == ObjectFormat::COFF ? PEImageBase : 0;
    return report(layout(
        Graph, ImageBase,
        Internal::getMaximumPageSize(Graph.getFormat(), Graph.getTarget())));
  }
  }
  assumingUnreachable();
}

Expect<void> checkLoaderExports(const LinkGraph &Graph) {
  constexpr std::array<std::string_view, 4> Required{
      "version"sv, "intrinsics"sv, "wasm.code"sv, "wasm.size"sv};
  std::array<bool, Required.size()> Found{};
  for (const auto &Value : Graph.getSymbols()) {
    if (!Value.Exported) {
      continue;
    }
    const auto Name = Internal::getSemanticSymbolName(Graph, Value);
    if (!Name) {
      continue;
    }
    for (size_t I = 0; I < Required.size(); ++I) {
      Found[I] |= *Name == Required[I];
    }
  }
  for (size_t I = 0; I < Required.size(); ++I) {
    if (!Found[I]) {
      spdlog::error("native linker: object does not export {}"sv, Required[I]);
      return Unexpect(ErrCode::Value::IllegalPath);
    }
  }
  return {};
}

Expect<void> placeWithThunks(LinkGraph &Graph, OutputKind Kind) {
  constexpr unsigned MaxThunkPasses = 4;
  EXPECTED_TRY(placeSections(Graph, Kind));
  for (unsigned Pass = 0; Pass < MaxThunkPasses; ++Pass) {
    EXPECTED_TRY(const bool Inserted, report(insertBranchThunks(Graph)));
    if (!Inserted) {
      return {};
    }
    EXPECTED_TRY(placeSections(Graph, Kind));
  }
  EXPECTED_TRY(const bool Inserted, report(insertBranchThunks(Graph)));
  if (Inserted) {
    return makeStageError("branch thunk placement"sv);
  }
  return {};
}

Expect<void> layoutForOutput(LinkGraph &Graph, OutputKind Kind) {
  EXPECTED_TRY(prepareLayout(Graph, Kind));
  EXPECTED_TRY(report(splitTextSections(Graph, AArch64TextPieceSize)));
  EXPECTED_TRY(placeWithThunks(Graph, Kind));
  if (Graph.getMachOUnwindInfoState() == MachOUnwindInfoState::Reserved) {
    // __unwind_info follows the text, so fitting it keeps the text addresses
    // and the page plan.
    EXPECTED_TRY(logStage(fitMachOUnwindInfo(Graph), "unwind info fitting"sv));
    EXPECTED_TRY(placeWithThunks(Graph, Kind));
  }
  return {};
}

Expect<void> prepareGraph(LinkGraph &Graph, OutputKind Kind,
                          ObjectFormat Format) {
  if (Graph.getFormat() != Format) {
    return makeStageError("object format validation"sv);
  }
#if defined(__arm__)
#if defined(__ARM_PCS_VFP)
  constexpr bool HardFloatHost = true;
#else
  constexpr bool HardFloatHost = false;
#endif
  if (!Internal::isARMFloatABICompatible(Graph.getFormat(), Graph.getTarget(),
                                         Graph.getELFFlags(), HardFloatHost)) {
    spdlog::error("native linker: incompatible ARM float ABI"sv);
    return Unexpect(ErrCode::Value::AOTNotImpl);
  }
#endif
  EXPECTED_TRY(layoutForOutput(Graph, Kind));
  if (Graph.getFormat() == ObjectFormat::MachO) {
    EXPECTED_TRY(
        logStage(normalizeMachOEHFrame(Graph), "EH frame normalization"sv));
    EXPECTED_TRY(logStage(validateMachOEHFrameCoverage(Graph),
                          "EH frame coverage validation"sv));
  }
  EXPECTED_TRY(report(applyRelocations(Graph)));
  if (Kind == OutputKind::MachO && !Graph.getCompactUnwind().empty()) {
    EXPECTED_TRY(
        logStage(populateMachOUnwindInfo(Graph), "unwind info population"sv));
  }
  return {};
}

Expect<void> writeGraph(const LinkGraph &Graph, Span<const Byte> Wasm,
                        std::string_view DLLName, OutputKind Kind,
                        uint32_t BinaryVersion, Writer &OutputWriter) {
  switch (Kind) {
  case OutputKind::ELF:
    return report(ELFWriter::write(Graph, OutputWriter));
  case OutputKind::MachO:
    return report(MachOWriter::write(Graph, OutputWriter));
  case OutputKind::PE:
    return report(PEWriter::write(Graph, DLLName, OutputWriter));
  case OutputKind::UniversalWasm:
    return report(
        UniversalWasmWriter::write(Graph, Wasm, OutputWriter, BinaryVersion));
  }
  assumingUnreachable();
}

} // namespace

Expect<void> Internal::linkForTarget(Span<const Byte> Object,
                                     Span<const Byte> Wasm,
                                     const std::filesystem::path &Output,
                                     OutputKind Kind, Target TargetValue,
                                     ObjectFormat Format,
                                     uint32_t BinaryVersion) noexcept {
  try {
    EXPECTED_TRY(validateOutputKind(Output, Kind, Format));
    if (Kind == OutputKind::UniversalWasm &&
        (Format != getHostFormat() || getHostTarget() != TargetValue)) {
      return makeStageError("universal Wasm host validation"sv);
    }
    const auto InputPolicy = Internal::getNativeObjectInputPolicy(Format);
    EXPECTED_TRY(auto Graph,
                 report(ObjectReader::read(Object, TargetValue, InputPolicy)));
    if (Kind != OutputKind::UniversalWasm) {
      EXPECTED_TRY(checkLoaderExports(Graph));
    }
    EXPECTED_TRY(prepareGraph(Graph, Kind, Format));
    const auto Name = u8string(Output.filename());
    return writeOutputFile(Output, Kind, [&](Writer &OutputWriter) {
      return writeGraph(Graph, Wasm, Name, Kind, BinaryVersion, OutputWriter);
    });
  } catch (...) {
    return linkError();
  }
}

Expect<void> NativeLinker::link(Span<const Byte> Object, Span<const Byte> Wasm,
                                const std::filesystem::path &Output,
                                OutputKind Kind,
                                uint32_t BinaryVersion) noexcept {
  if (Kind != OutputKind::UniversalWasm && Kind != getHostNativeOutputKind()) {
    return makeStageError("output kind validation"sv);
  }
  const auto TargetValue = getHostTarget();
  if (!TargetValue) {
    spdlog::error("native linker: unsupported host architecture"sv);
    return Unexpect(ErrCode::Value::AOTNotImpl);
  }
  return Internal::linkForTarget(Object, Wasm, Output, Kind, *TargetValue,
                                 getHostFormat(), BinaryVersion);
}

} // namespace Linker
} // namespace LLVM
} // namespace WasmEdge
