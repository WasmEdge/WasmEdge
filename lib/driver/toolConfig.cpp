// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/configure.h"
#include "common/filesystem.h"
#include "common/spdlog.h"
#include "driver/options.h"
#include "driver/tool.h"
#include "loader/filemgr.h"
#include "vm/component_vm.h"
#include "vm/vm.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace Driver {

namespace {

// Names of the module limits with the setters of the runtime configuration,
// the defaults of the help message, and the smallest scopes that check them.
struct ModuleLimitName {
  std::string_view Name;
  void (RuntimeConfigure::*Set)(const uint64_t) noexcept;
  std::string_view Default;
  ModuleLimitScope Scope;
};
constexpr ModuleLimitName ModuleLimitNames[] = {
    {"module-size"sv, &RuntimeConfigure::setMaxModuleSize,
     "no limitation (in bytes)"sv, ModuleLimitScope::Loader},
    {"type-count"sv, &RuntimeConfigure::setMaxTypeCount, "1000000"sv,
     ModuleLimitScope::All},
    {"import-count"sv, &RuntimeConfigure::setMaxImportCount, "1000000"sv,
     ModuleLimitScope::All},
    {"func-count"sv, &RuntimeConfigure::setMaxFuncCount, "1000000"sv,
     ModuleLimitScope::All},
    {"table-count"sv, &RuntimeConfigure::setMaxTableCount, "100"sv,
     ModuleLimitScope::All},
    {"memory-count"sv, &RuntimeConfigure::setMaxMemoryCount, "100"sv,
     ModuleLimitScope::All},
    {"global-count"sv, &RuntimeConfigure::setMaxGlobalCount, "1000000"sv,
     ModuleLimitScope::All},
    {"tag-count"sv, &RuntimeConfigure::setMaxTagCount, "1000000"sv,
     ModuleLimitScope::All},
    {"export-count"sv, &RuntimeConfigure::setMaxExportCount, "1000000"sv,
     ModuleLimitScope::All},
    {"element-segment-count"sv, &RuntimeConfigure::setMaxElementSegmentCount,
     "100000"sv, ModuleLimitScope::All},
    {"data-segment-count"sv, &RuntimeConfigure::setMaxDataSegmentCount,
     "100000"sv, ModuleLimitScope::All},
    {"func-param-count"sv, &RuntimeConfigure::setMaxFuncParamCount, "1000"sv,
     ModuleLimitScope::Loader},
    {"func-return-count"sv, &RuntimeConfigure::setMaxFuncReturnCount, "1000"sv,
     ModuleLimitScope::Loader},
    {"struct-field-count"sv, &RuntimeConfigure::setMaxStructFieldCount,
     "10000"sv, ModuleLimitScope::Loader},
    {"func-local-count"sv, &RuntimeConfigure::setMaxFuncLocalCount, "50000"sv,
     ModuleLimitScope::Printer},
    {"func-size"sv, &RuntimeConfigure::setMaxFuncSize,
     "7654321 (in bytes of a binary module)"sv, ModuleLimitScope::All},
    {"element-segment-length"sv, &RuntimeConfigure::setMaxElementSegmentLength,
     "10000000"sv, ModuleLimitScope::All},
    {"array-new-fixed-length"sv, &RuntimeConfigure::setMaxArrayNewFixedLength,
     "10000"sv, ModuleLimitScope::All},
};

// Give the description of the module limit option with the names of Scope.
std::string makeModuleLimitHelp(ModuleLimitScope Scope) {
  std::string Help =
      "Limitations of a module. Each limitation can be specified as "
      "--module-limit `NAME=VALUE`, where `VALUE` is the upper bound or -1 "
      "for no limitation, and several ones can be joined by commas. The names "
      "with the default values are:"s;
  for (const auto &Entry : ModuleLimitNames) {
    if (Entry.Scope <= Scope) {
      Help += fmt::format("\n  {:<24}{}"sv, Entry.Name, Entry.Default);
    }
  }
  switch (Scope) {
  case ModuleLimitScope::Loader:
    break;
  case ModuleLimitScope::Printer:
    Help += "\nThe locals count the parameters."sv;
    break;
  case ModuleLimitScope::All:
    Help += "\nThe functions, tables, memories, globals, and tags count the "
            "imports, and the locals count the parameters."sv;
    break;
  }
  return Help;
}

} // namespace

std::string_view moduleLimitHelp(ModuleLimitScope Scope) noexcept {
  static const std::string Loader =
      makeModuleLimitHelp(ModuleLimitScope::Loader);
  static const std::string Printer =
      makeModuleLimitHelp(ModuleLimitScope::Printer);
  static const std::string All = makeModuleLimitHelp(ModuleLimitScope::All);
  switch (Scope) {
  case ModuleLimitScope::Loader:
    return Loader;
  case ModuleLimitScope::Printer:
    return Printer;
  case ModuleLimitScope::All:
    break;
  }
  return All;
}

Configure
createProposalConfigure(const struct DriverProposalOptions &Opt) noexcept {
  Configure Conf;
  // The WASM standard and the enable-all options set the base proposals.
  if (Opt.PropWASM1.value()) {
    Conf.setWASMStandard(Standard::WASM_1);
  }
  if (Opt.PropWASM2.value()) {
    Conf.setWASMStandard(Standard::WASM_2);
  }
  if (Opt.PropWASM3.value()) {
    Conf.setWASMStandard(Standard::WASM_3);
  }
  if (Opt.PropAll.value()) {
    Conf.setWASMStandard(Standard::WASM_3);
    Conf.addProposal(Proposal::Threads);
    Conf.addProposal(Proposal::WideArithmetic);
  }

  // Proposals adjustment.
  if (Opt.PropMutGlobals.value()) {
    Conf.removeProposal(Proposal::ImportExportMutGlobals);
  }
  if (Opt.PropNonTrapF2IConvs.value()) {
    Conf.removeProposal(Proposal::NonTrapFloatToIntConversions);
  }
  if (Opt.PropSignExtendOps.value()) {
    Conf.removeProposal(Proposal::SignExtensionOperators);
  }
  if (Opt.PropMultiValue.value()) {
    Conf.removeProposal(Proposal::MultiValue);
  }
  if (Opt.PropTailCall.value()) {
    Conf.removeProposal(Proposal::TailCall);
  }
  if (Opt.PropExtendConst.value()) {
    Conf.removeProposal(Proposal::ExtendedConst);
  }
  if (Opt.PropMultiMem.value()) {
    Conf.removeProposal(Proposal::MultiMemories);
  }
  if (Opt.PropMemory64.value()) {
    Conf.removeProposal(Proposal::Memory64);
  }

  // Handle the proposal removal which has dependency. The dependent proposals
  // go first, to warn only about the proposals removed implicitly.
  auto RemoveProposal = [&Conf](const Proposal Prop) noexcept {
    const auto Removed = Conf.removeProposal(Prop);
    for (size_t I = 0; I < Removed.size(); I++) {
      if (Removed.test(I)) {
        spdlog::warn(
            "Disabling the {} proposal also disables the {} proposal."sv,
            ProposalStr[Prop], ProposalStr[static_cast<Proposal>(I)]);
      }
    }
  };
  if (Opt.PropRelaxedSIMD.value()) {
    RemoveProposal(Proposal::RelaxSIMD);
  }
  if (Opt.PropSIMD.value()) {
    RemoveProposal(Proposal::SIMD);
  }
  if (Opt.PropGC.value()) {
    RemoveProposal(Proposal::GC);
  }
  if (Opt.PropFunctionReference.value()) {
    RemoveProposal(Proposal::FunctionReferences);
  }
  if (Opt.PropExceptionHandling.value()) {
    RemoveProposal(Proposal::ExceptionHandling);
  }
  if (Opt.PropRefTypes.value()) {
    RemoveProposal(Proposal::ReferenceTypes);
  }
  if (Opt.PropBulkMemOps.value()) {
    RemoveProposal(Proposal::BulkMemoryOperations);
  }

  if (Opt.PropThreads.value()) {
    Conf.addProposal(Proposal::Threads);
  }
  if (Opt.PropWideArithmetic.value()) {
    Conf.addProposal(Proposal::WideArithmetic);
  }

  return Conf;
}

cxx20::expected<std::vector<ModuleLimit>, PO::Error>
ModuleLimitParser::parse(std::string Value) noexcept {
  std::vector<ModuleLimit> Limits;
  std::string_view Rest = Value;
  while (true) {
    const auto Comma = Rest.find(',');
    const std::string_view Item = Rest.substr(0, Comma);
    const auto Equal = Item.find('=');
    if (Equal == std::string_view::npos) {
      return cxx20::unexpected<PO::Error>(
          std::in_place, PO::ErrCode::InvalidArgument,
          fmt::format("invalid module limit: {}. Expected name=value."sv,
                      Item));
    }
    uint64_t Limit = std::numeric_limits<uint64_t>::max();
    if (std::string Number(Item.substr(Equal + 1)); Number != "-1"sv) {
      auto Res = PO::Parser<uint64_t>::parse(std::move(Number));
      if (!Res) {
        return cxx20::unexpected(Res.error());
      }
      Limit = *Res;
    }
    Limits.push_back({std::string(Item.substr(0, Equal)), Limit});
    if (Comma == std::string_view::npos) {
      break;
    }
    Rest.remove_prefix(Comma + 1);
  }
  return Limits;
}

bool setLimitConfigure(const struct DriverLimitOptions &Opt,
                       Configure &Conf) noexcept {
  // A tool takes the names of the limits that its scope checks.
  auto IsValid = [&Opt](const ModuleLimitName &Entry) {
    return Entry.Scope <= Opt.ModuleLimScope;
  };
  for (const auto &Limits : Opt.ModuleLim.value()) {
    for (const auto &Limit : Limits) {
      const auto *Entry = std::find_if(
          std::begin(ModuleLimitNames), std::end(ModuleLimitNames),
          [&](const auto &E) { return E.Name == Limit.Name && IsValid(E); });
      if (Entry == std::end(ModuleLimitNames)) {
        std::string Names;
        for (const auto &E : ModuleLimitNames) {
          if (IsValid(E)) {
            Names += Names.empty() ? ""sv : ", "sv;
            Names += E.Name;
          }
        }
        spdlog::error("unknown module limit: {}. Valid names are: {}."sv,
                      Limit.Name, Names);
        return false;
      }
      (Conf.getRuntimeConfigure().*Entry->Set)(Limit.Value);
    }
  }
  // An option that the tool does not add keeps the default of its limit.
  if (Opt.MemLim.value().size() > 0) {
    Conf.getRuntimeConfigure().setMaxMemoryPage(Opt.MemLim.value().back());
  }
  if (Opt.TabLim.value().size() > 0) {
    Conf.getRuntimeConfigure().setMaxTableSize(Opt.TabLim.value().back());
  }
  Conf.getRuntimeConfigure().setMaxStackSize(Opt.StackLim.value());
  return true;
}

void setStatisticsConfigure(const struct DriverStatisticsOptions &Opt,
                            Configure &Conf) noexcept {
  if (Opt.ConfEnableAllStatistics.value()) {
    Conf.getStatisticsConfigure().setInstructionCounting(true);
    Conf.getStatisticsConfigure().setCostMeasuring(true);
    Conf.getStatisticsConfigure().setTimeMeasuring(true);
  } else {
    if (Opt.ConfEnableInstructionCounting.value()) {
      Conf.getStatisticsConfigure().setInstructionCounting(true);
    }
    if (Opt.ConfEnableGasMeasuring.value()) {
      Conf.getStatisticsConfigure().setCostMeasuring(true);
    }
    if (Opt.ConfEnableTimeMeasuring.value()) {
      Conf.getStatisticsConfigure().setTimeMeasuring(true);
    }
  }
}

void setLoggingLevel(const struct DriverLoggingOptions &Opt) noexcept {
  const std::string &Level =
      Opt.LogLevel.value().empty() ? "info" : Opt.LogLevel.value();
  if (!Log::setLoggingLevelFromString(Level)) {
    spdlog::warn("Invalid log level: {}. Valid values are: off, trace, debug, "
                 "info, warning, error, fatal. Falling back to info level."sv,
                 Level);
    Log::setInfoLoggingLevel();
  }
}

void setForbiddenPlugins(const struct DriverGlobalOptions &Opt,
                         Configure &Conf) noexcept {
  for (const auto &Name : Opt.ForbiddenPlugins.value()) {
    Conf.addForbiddenPlugins(Name);
  }
}

void enableWATInput(Configure &Conf) noexcept {
  Conf.setEnableWAT(true);
#ifdef WASMEDGE_BUILD_WAT
  spdlog::warn("WAT text format input is enabled, this is experimental."sv);
#else
  spdlog::warn("WAT text format input is not in this build. The option "
               "has no effect."sv);
#endif
}

std::optional<Configure>
createConfigure(const struct DriverToolOptions &Opt) noexcept {
  setLoggingLevel(Opt);

  Configure Conf = createProposalConfigure(Opt);
  if (!setLimitConfigure(Opt, Conf)) {
    return std::nullopt;
  }
  setForbiddenPlugins(Opt, Conf);

  if (Opt.PropComponent.value() || Opt.PropAll.value()) {
    Conf.addProposal(Proposal::Component);
  }
  if (Conf.hasProposal(Proposal::Component)) {
    spdlog::warn("component model is enabled, this is experimental."sv);
  }
  if (Opt.EnableWAT.value()) {
    enableWATInput(Conf);
  }

  return Conf;
}

std::optional<std::filesystem::path>
getAbsolutePath(const std::string &Name, std::string_view Kind) noexcept {
  // std::filesystem::absolute throws on an empty path on some standard
  // libraries; reject it here and take the error code for the other failures.
  if (Name.empty()) {
    spdlog::error("No {} provided."sv, Kind);
    return std::nullopt;
  }
  std::error_code Err;
  auto Path = std::filesystem::absolute(u8path(Name), Err);
  if (Err) {
    spdlog::error("Invalid {} path \"{}\": {}"sv, Kind, Name, Err.message());
    return std::nullopt;
  }
  return Path;
}

std::optional<std::filesystem::path>
getInputPath(const struct DriverToolOptions &Opt) noexcept {
  return getAbsolutePath(Opt.SoName.value(), "input wasm file"sv);
}

namespace {

// Register the entries of the --module option with Register: each entry is
// the name and the path of a file of the kind Kind.
template <typename FuncT>
bool registerLinked(const struct DriverToolOptions &Opt, std::string_view Kind,
                    FuncT &&Register) noexcept {
  for (const auto &ModEntry : Opt.LinkedModules.value()) {
    const auto Pos = ModEntry.find(':');
    if (Pos == std::string::npos || Pos == 0 || Pos + 1 == ModEntry.size()) {
      spdlog::error("Invalid --module format: \"{}\". Expected name:path."sv,
                    ModEntry);
      return false;
    }
    const auto Name = ModEntry.substr(0, Pos);
    const auto Path = getAbsolutePath(ModEntry.substr(Pos + 1),
                                      fmt::format("{} file"sv, Kind));
    if (!Path) {
      return false;
    }
    if (!Register(Name, *Path)) {
      spdlog::error("Failed to register {} \"{}\" from: {}"sv, Kind, Name,
                    u8string(*Path));
      return false;
    }
  }
  return true;
}

} // namespace

bool registerLinkedModules(const struct DriverToolOptions &Opt,
                           VM::VM &VM) noexcept {
  return registerLinked(
      Opt, "module"sv, [&VM](const auto &Name, const auto &Path) {
        return static_cast<bool>(VM.registerModule(Name, Path));
      });
}

bool registerLinkedModules(const struct DriverToolOptions &Opt,
                           VM::ComponentVM &VM) noexcept {
  return registerLinked(
      Opt, "component"sv, [&VM](const auto &Name, const auto &Path) {
        return static_cast<bool>(VM.registerComponent(Name, Path));
      });
}

std::optional<std::vector<BinarySection>>
scanSections(Span<const Byte> Data) noexcept {
  // The binary of a module starts with the magic and the version 1.
  static constexpr std::array<Byte, 8> Preamble = {0x00U, 0x61U, 0x73U, 0x6DU,
                                                   0x01U, 0x00U, 0x00U, 0x00U};
  FileMgr Mgr;
  if (Data.size() < Preamble.size() ||
      !std::equal(Preamble.begin(), Preamble.end(), Data.begin()) ||
      !Mgr.setCode(Data)) {
    spdlog::error("The file is not the binary of a WASM module."sv);
    return std::nullopt;
  }
  Mgr.seek(Preamble.size());

  // A section is its id, the size of its content, and the content.
  std::vector<BinarySection> Sections;
  while (Mgr.getRemainSize() > 0) {
    const uint64_t Offset = Mgr.getOffset();
    const auto Id = Mgr.readByte();
    const auto Size = Mgr.readU32();
    if (!Id || !Size || *Size > Mgr.getRemainSize()) {
      spdlog::error("Malformed section at offset {}."sv, Offset);
      return std::nullopt;
    }
    Sections.push_back({*Id, Offset, Mgr.getOffset(), *Size});
    Mgr.seek(Mgr.getOffset() + *Size);
  }
  return Sections;
}

} // namespace Driver
} // namespace WasmEdge
