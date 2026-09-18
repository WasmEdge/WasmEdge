// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/configure.h"
#include "common/filesystem.h"
#include "common/spdlog.h"
#include "common/utf8.h"
#include "driver/options.h"
#include "driver/tool.h"
#include "host/wasi/component/hosts.h"
#include "vm/component_vm.h"
#include "vm/vm.h"

#include <algorithm>
#include <csignal>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

using namespace std::literals;

namespace WasmEdge {
namespace Driver {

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

Configure createConfigure(const struct DriverToolOptions &Opt) noexcept {
  setLoggingLevel(Opt);

  Configure Conf = createProposalConfigure(Opt);

  if (Opt.PropComponent.value()) {
    Conf.addProposal(Proposal::Component);
  }
  if (Opt.PropAll.value()) {
    Conf.addProposal(Proposal::Component);
  }
  if (Conf.hasProposal(Proposal::Component)) {
    spdlog::warn("component model is enabled, this is experimental."sv);
  }
  if (Opt.EnableWAT.value()) {
    Conf.setEnableWAT(true);
#ifdef WASMEDGE_BUILD_WAT
    spdlog::warn("WAT text format input is enabled, this is experimental."sv);
#else
    spdlog::warn("WAT text format input is not in this build. The option "
                 "has no effect."sv);
#endif
  }

  for (const auto &Name : Opt.ForbiddenPlugins.value()) {
    Conf.addForbiddenPlugins(Name);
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

void setMemoryPageLimit(const struct DriverToolOptions &Opt,
                        Configure &Conf) noexcept {
  if (Opt.MemLim.value().size() > 0) {
    Conf.getRuntimeConfigure().setMaxMemoryPage(Opt.MemLim.value().back());
  }
}

void setTableSizeLimit(const struct DriverToolOptions &Opt,
                       Configure &Conf) noexcept {
  if (Opt.TabLim.value().size() > 0) {
    Conf.getRuntimeConfigure().setMaxTableSize(Opt.TabLim.value().back());
  }
}

bool registerLinkedModules(const struct DriverToolOptions &Opt,
                           VM::VM &VM) noexcept {
  for (const auto &ModEntry : Opt.LinkedModules.value()) {
    const auto Pos = ModEntry.find(':');
    if (Pos == std::string::npos || Pos == 0 || Pos + 1 == ModEntry.size()) {
      spdlog::error("Invalid --module format: \"{}\". Expected name:path."sv,
                    ModEntry);
      return false;
    }
    const auto Name = ModEntry.substr(0, Pos);
    const auto Path =
        getAbsolutePath(ModEntry.substr(Pos + 1), "module file"sv);
    if (!Path) {
      return false;
    }
    if (auto Result = VM.registerModule(Name, *Path); !Result) {
      spdlog::error("Failed to register module \"{}\" from: {}"sv, Name,
                    u8string(*Path));
      return false;
    }
  }
  return true;
}

bool registerLinkedModules(const struct DriverToolOptions &Opt,
                           VM::ComponentVM &VM) noexcept {
  for (const auto &ModEntry : Opt.LinkedModules.value()) {
    const auto Pos = ModEntry.find(':');
    if (Pos == std::string::npos || Pos == 0 || Pos + 1 == ModEntry.size()) {
      spdlog::error("Invalid --module format: \"{}\". Expected name:path."sv,
                    ModEntry);
      return false;
    }
    const auto Name = ModEntry.substr(0, Pos);
    const auto Path =
        getAbsolutePath(ModEntry.substr(Pos + 1), "component file"sv);
    if (!Path) {
      return false;
    }
    if (auto Result = VM.registerComponent(Name, *Path); !Result) {
      spdlog::error("Failed to register component \"{}\" from: {}"sv, Name,
                    u8string(*Path));
      return false;
    }
  }
  return true;
}

PipeSignalScope::PipeSignalScope() noexcept {
#ifdef SIGPIPE
  Saved = std::signal(SIGPIPE, SIG_IGN);
#endif
}

PipeSignalScope::~PipeSignalScope() noexcept {
#ifdef SIGPIPE
  std::signal(SIGPIPE, Saved);
#endif
}

Host::WasiComponent::WasiHosts *getWasiHosts(VM::ComponentVM &VM) noexcept {
  return dynamic_cast<Host::WasiComponent::WasiHosts *>(
      VM.getImportComponent(HostRegistration::Wasi));
}

bool initWasiHosts(const struct DriverToolOptions &Opt, VM::ComponentVM &VM,
                   const std::filesystem::path &InputPath,
                   Span<const std::string> Args) noexcept {
  auto *Hosts = getWasiHosts(VM);
  if (Hosts == nullptr) {
    return true;
  }
  const std::string ProgramName =
      u8string(InputPath.filename().replace_extension(u8path("wasm"sv)));
  auto &Env = Hosts->getEnv();
  Env.init(Opt.Dir.value(), ProgramName, Args, Opt.Env.value());
  // A component reads its arguments, its environment and the names of its
  // directories as strings.
  auto IsUTF8 = [](const std::string &Text) noexcept {
    return isValidUTF8(Text);
  };
  bool AreUTF8 = std::all_of(Env.getArguments().begin(),
                             Env.getArguments().end(), IsUTF8) &&
                 std::all_of(Env.getEnvironVariables().begin(),
                             Env.getEnvironVariables().end(), IsUTF8);
  for (__wasi_fd_t Fd = 3; AreUTF8; ++Fd) {
    auto Node = Env.getNodeOrNull(Fd);
    if (!Node) {
      break;
    }
    AreUTF8 = IsUTF8(Node->name());
  }
  if (!AreUTF8) {
    spdlog::error("The arguments, the environment variables and the "
                  "directory names of a component must be UTF-8."sv);
    return false;
  }
  return true;
}

} // namespace Driver
} // namespace WasmEdge
