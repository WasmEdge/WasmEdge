// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "driver/engine.h"

#include "ast/component/component.h"
#include "ast/component/section.h"
#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "common/configure.h"
#include "common/spdlog.h"
#include "core/inference.h"
#include "core/text.h"
#include "driver/gueststreams.h"
#include "executor/component/executor.h"
#include "host/host.h"
#include "host/wasi/component/hosts.h"
#include "plugin/plugin.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/hostfunc.h"
#include "tools/registry.h"
#include "vm/component_vm.h"
#include "wit/lines.h"
#include "wit/types.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <random>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace Agent {

namespace {

using CopyResult = Runtime::Instance::Component::StreamInstance::CopyResult;
using Executor::Component::EmbedderStatus;
using Executor::Component::EmbedderWait;
using Clock = std::chrono::steady_clock;

constexpr std::string_view RunPrefix = "cosmonic:agent/run@"sv;
constexpr std::string_view CompactPrefix = "cosmonic:agent/compact@"sv;
constexpr uint32_t EventsPerRead = 64;

using EngineResult = cxx20::expected<void, EngineError>;

cxx20::unexpected<EngineError> fail(std::string_view Message, int Status = 1) {
  return cxx20::unexpected(EngineError{std::string(Message), Status});
}

/// The top-level export names of a component.
std::vector<std::string> exportNames(const AST::Component::Component &Comp) {
  std::vector<std::string> Names;
  for (const auto &Sec : Comp.getSections()) {
    if (const auto *Exports =
            std::get_if<AST::Component::ExportSection>(&Sec)) {
      for (const auto &Export : Exports->getContent()) {
        Names.emplace_back(Export.getName());
      }
    }
  }
  return Names;
}

std::optional<std::string> findExport(const std::vector<std::string> &Names,
                                      std::string_view Prefix) {
  for (const auto &Name : Names) {
    if (Name.compare(0, Prefix.size(), Prefix) == 0) {
      return Name;
    }
  }
  return std::nullopt;
}

using StartedRun =
    std::tuple<Runtime::Component::Stream<RunEvent>,
               Runtime::Component::Future<Expected<RunOutcome, RunError>>>;

/// The type of `run` of the line L. The driver never calls it.
template <typename L>
class RunShape : public Runtime::Component::HostFunction<RunShape<L>> {
public:
  static constexpr const char *ParamNames[] = {"message", "options"};
  RunShape() noexcept : Runtime::Component::HostFunction<RunShape<L>>(true) {}
  Expect<Expected<StartedRun, StartError>>
  body(Runtime::Component::CallingFrame &, UserMessage, RunOptionsOf<L>) {
    return Unexpect(ErrCode::Value::HostFuncError);
  }
};

/// The type of `compact` of the line L. The driver never calls it.
template <typename L>
class CompactShape : public Runtime::Component::HostFunction<CompactShape<L>> {
public:
  static constexpr const char *ParamNames[] = {"focus", "options"};
  CompactShape() noexcept
      : Runtime::Component::HostFunction<CompactShape<L>>(true) {}
  Expect<Expected<StartedRun, StartError>>
  body(Runtime::Component::CallingFrame &, std::optional<std::string>,
       RunOptionsOf<L>) {
    return Unexpect(ErrCode::Value::HostFuncError);
  }
};

/// The functions whose types the exports of an agent of the line L must have.
template <typename L>
class ShapeInstance : public Runtime::Instance::ComponentInstance {
public:
  ShapeInstance() : ComponentInstance("cosmonic:agent shapes") {
    addHostFunc("run", std::make_unique<RunShape<L>>());
    addHostFunc("compact", std::make_unique<CompactShape<L>>());
  }
};

} // namespace

/// The host, its instances and the VM. The host outlives the VM, because
/// tasks of the VM hold it by reference.
struct AgentEngine::State {
  State(const AgentOptions &Options, ModelRegistry Models,
        SessionStore &Session, const WakeSource &Wake)
      : Options(Options), Wake(Wake), Path(sanitize(Options.AgentPath)),
        Host(std::move(Models), Session,
             std::filesystem::path(Options.AgentPath).stem().string() + "/" +
                 Options.Session,
             Options.DiscardOutput) {}
  ~State() noexcept {
    VM.reset();
    for (auto &Inst : Insts) {
      Inst.release()->terminate();
    }
  }

  EngineResult load();
  EngineResult start();
  bool settle(RunSink &Sink, std::chrono::milliseconds Time);

  const AgentOptions &Options;
  const WakeSource &Wake;
  std::string Path;
  AgentHost Host;
  GuestStreams Streams{"agent output"};
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Insts;
  std::unique_ptr<VM::ComponentVM> VM;
  Host::WasiComponent::WasiHosts *Hosts = nullptr;
  /// runLine of the line that the agent exports.
  bool (State::*RunLine)(const RunSpec &, RunSink &) = nullptr;
  /// Set by stopGuest, which then signals StopWake.
  std::atomic<bool> Stopped{false};
  std::optional<WakeSource> StopWake;

private:
  std::string cannotInstantiate(const ErrCode &Code) const {
    return fmt::format("cannot instantiate {}: {}"sv, Path, Code);
  }
  template <typename L> EngineResult startLine(const std::string &Run);
  template <typename L> bool runLine(const RunSpec &Spec, RunSink &Sink);
  bool follow(uint32_t Events, uint32_t Outcome, Clock::time_point Begin,
              const RunSpec &Spec, RunSink &Sink);

  std::vector<std::string> Names;
  std::string RunName;
  std::string CompactName;
  /// The instance of the export type test, which the first run uses.
  bool Fresh = false;
};

EngineResult AgentEngine::State::load() {
  if (!Streams.open(Options.DiscardOutput)) {
    return fail("cannot open the standard streams of the agent"sv);
  }
  if (auto Made = WakeSource::create(); Made) {
    StopWake.emplace(std::move(*Made));
  } else {
    return fail("cannot open a wake source for the agent"sv);
  }
  Insts = Host.newInstances();
  Configure Conf;
  Conf.addProposal(Proposal::Component);
  Conf.addHostRegistration(HostRegistration::Wasi);
  for (const auto &Plugin : Plugin::Plugin::plugins()) {
    Conf.addForbiddenPlugins(Plugin.name());
  }
  VM = std::make_unique<VM::ComponentVM>(Conf);
  Hosts = static_cast<Host::WasiComponent::WasiHosts *>(
      VM->getImportComponent(HostRegistration::Wasi));
  if (Hosts == nullptr) {
    return fail("the agent store has no WASI host"sv);
  }
  Hosts->getNetwork().allowOnly({});
  for (auto &Inst : Insts) {
    if (auto Res = VM->registerComponent(*Inst); !Res) {
      return fail(fmt::format("cannot register {}: {}"sv,
                              Inst->getComponentName(), Res.error()));
    }
  }
  if (!Hosts->getEnv().initWithFds({}, {}, {}, {}, Streams.in(), Streams.out(),
                                   Streams.out())) {
    return fail("cannot set up the WASI environment of the agent"sv);
  }

  auto Comp = VM->getLoader().parseComponent(Options.AgentPath);
  if (!Comp) {
    return fail(fmt::format("cannot load {}: {}"sv, Path, Comp.error()));
  }
  Names = exportNames(**Comp);
  if (auto Res = VM->loadWasm(std::move(*Comp)); !Res) {
    return fail(fmt::format("cannot load {}: {}"sv, Path, Res.error()));
  }
  if (auto Res = VM->validate(); !Res) {
    return fail(fmt::format("{} is not valid: {}"sv, Path, Res.error()));
  }
  return {};
}

EngineResult AgentEngine::State::start() {
  const auto Run = findExport(Names, RunPrefix);
  std::string_view Version;
  if (Run) {
    Version = std::string_view(*Run).substr(RunPrefix.size());
  }
  if (Version.substr(0, 4) == "0.4."sv) {
    return startLine<Line04>(*Run);
  }
  if (Version.substr(0, 4) == "0.5."sv) {
    return startLine<Line05>(*Run);
  }
  std::string Exported;
  if (Run) {
    Exported = *Run + "#run";
  } else if (Names.empty()) {
    Exported = "nothing";
  } else {
    for (const auto &Name : Names) {
      if (!Exported.empty()) {
        Exported += ", ";
      }
      Exported += Name;
    }
  }
  return fail(
      fmt::format("{} exports {}, and this host serves cosmonic:agent 0.4 "
                  "and 0.5"sv,
                  Path, sanitize(Exported)));
}

template <typename L>
EngineResult AgentEngine::State::startLine(const std::string &Run) {
  RunName = Run + "#run";
  if (Options.Compact) {
    const auto Compact = findExport(Names, CompactPrefix);
    if (!Compact) {
      return fail(fmt::format("{} does not export compact"sv, Path));
    }
    CompactName = *Compact + "#compact";
  }
  if constexpr (L::EffortIsEnum) {
    if (Options.Effort && std::find(KnownEfforts.begin(), KnownEfforts.end(),
                                    *Options.Effort) == KnownEfforts.end()) {
      return fail(
          fmt::format("--effort {} is not a level of cosmonic:agent 0.4, "
                      "use one of minimal, low, medium, high, xhigh, "
                      "maximum"sv,
                      sanitize(*Options.Effort)),
          2);
    }
  }

  Hosts->getNetwork().allowOnly({});
  if (auto Res = VM->instantiate(); !Res) {
    if (Res.error() == ErrCode::Value::ComponentUnknownImport ||
        Res.error() == ErrCode::Value::ComponentIncompatibleImportType) {
      return fail(fmt::format("{} exports {}, but its imports do not match "
                              "cosmonic:agent {}"sv,
                              Path, sanitize(RunName), L::Version));
    }
    return fail(cannotInstantiate(Res.error()));
  }
  spdlog::debug("agent instantiated: {}"sv, Path);
  Fresh = true;
  ShapeInstance<L> Shapes;
  auto Shaped = [&](const std::string &Name, std::string_view Want) {
    const auto *Active = VM->getActiveComponent();
    const auto *Got =
        Active != nullptr ? Active->findExportedFunction(Name) : nullptr;
    const auto *Shape = Shapes.findFunction(Want);
    if (Got == nullptr || Shape == nullptr) {
      return false;
    }
    auto Same = VM->getExecutor().matchFunctionTypes(*Shape, *Got);
    return Same && *Same;
  };
  if (!Shaped(RunName, "run"sv)) {
    return fail(fmt::format("{} exports {}, but its shape does not match "
                            "cosmonic:agent {}"sv,
                            Path, sanitize(RunName), L::Version));
  }
  if (Options.Compact) {
    if (!Shaped(CompactName, "compact"sv)) {
      return fail(fmt::format("{} exports {}, but its shape does not match "
                              "cosmonic:agent {}"sv,
                              Path, sanitize(CompactName), L::Version));
    }
  }
  RunLine = &State::runLine<L>;
  return {};
}

template <typename L>
bool AgentEngine::State::runLine(const RunSpec &Spec, RunSink &Sink) {
  Host.beginRun();
  Sink.starting();
  Hosts->getNetwork().allowOnly({});
  if (Fresh) {
    Fresh = false;
  } else if (auto Res = VM->instantiate(); !Res) {
    Sink.failed(EngineError{cannotInstantiate(Res.error())});
    return false;
  } else {
    spdlog::debug("agent instantiated: {}"sv, Path);
  }

  RunOptionsOf<L> RunOpts;
  RunOpts.Value = Spec.Options;
  std::array<ComponentValVariant, 2> Params;
  if (Spec.Compact) {
    Params[0] = Runtime::Component::Wit<std::optional<std::string>>::into(
        std::optional<std::string>(Spec.Text));
  } else {
    UserMessage Message;
    Message.Content.emplace_back(TextContent{*Spec.Text});
    Params[0] = Runtime::Component::Wit<UserMessage>::into(std::move(Message));
  }
  Params[1] =
      Runtime::Component::Wit<RunOptionsOf<L>>::into(std::move(RunOpts));

  const auto Begin = Clock::now();
  auto Started = VM->execute(Spec.Compact ? CompactName : RunName, Params);
  if (!Started) {
    Sink.trapped(Started.error());
    return false;
  }
  const auto &Result = getComponentVal<ResultVal>(Started->at(0).first);
  if (!Result.IsOk || !Result.Payload) {
    if (Result.Payload) {
      const auto Error =
          Runtime::Component::Wit<StartError>::from(*Result.Payload);
      Sink.refused(&Error);
    } else {
      Sink.refused(nullptr);
    }
    Host.endRun();
    return true;
  }
  Sink.accepted();
  const auto &Ends = getComponentVal<TupleVal>(*Result.Payload).Values;
  const uint32_t Events = getComponentVal<StreamFutureVal>(Ends[0]).HandleIdx;
  const uint32_t Outcome = getComponentVal<StreamFutureVal>(Ends[1]).HandleIdx;
  return follow(Events, Outcome, Begin, Spec, Sink);
}

bool AgentEngine::State::follow(uint32_t Events, uint32_t Outcome,
                                Clock::time_point Begin, const RunSpec &Spec,
                                RunSink &Sink) {
  Clock::time_point Deadline = Begin + Spec.Limit;
  bool EventsOpen = true;
  bool ByDeadline = false;
  auto Wait = [&]() {
    EmbedderWait W;
    W.Deadline = Deadline;
    W.WakeHandles.push_back(Wake.getHandle());
    W.WakeHandles.push_back(StopWake->getHandle());
    return W;
  };
  auto Cancel = [&]() {
    if (EventsOpen) {
      VM->dropStream(Events);
      EventsOpen = false;
    }
    Host.cancelCalls();
  };
  // False when the engine gives up on the run.
  auto CutShort = [&](EmbedderStatus Status) {
    if (Status == EmbedderStatus::Woken) {
      if (Stopped.load(std::memory_order_acquire)) {
        Sink.gaveUp();
        return false;
      }
      Wake.drain();
      Sink.woken();
      Cancel();
      return true;
    }
    if (!ByDeadline) {
      ByDeadline = true;
      Sink.deadlinePassed();
      Deadline += Spec.Grace;
      Cancel();
      return true;
    }
    Sink.gaveUp();
    return false;
  };

  std::vector<ComponentValVariant> Vals;
  while (EventsOpen) {
    auto Read = VM->readStream(Events, Vals, EventsPerRead, Wait());
    if (!Read) {
      Sink.trapped(Read.error());
      return false;
    }
    for (const auto &Val : Vals) {
      Sink.event(Runtime::Component::Wit<RunEvent>::from(Val));
    }
    if (Read->Status != EmbedderStatus::Done) {
      if (!CutShort(Read->Status)) {
        return false;
      }
    } else if (Read->Result != CopyResult::Completed) {
      VM->dropStream(Events);
      EventsOpen = false;
    }
  }

  while (true) {
    auto Read = VM->readStream(Outcome, Vals, 1, Wait());
    if (!Read) {
      Sink.trapped(Read.error());
      return false;
    }
    if (Read->Status != EmbedderStatus::Done) {
      if (!CutShort(Read->Status)) {
        return false;
      }
      continue;
    }
    if (Read->Result == CopyResult::Completed && !Vals.empty()) {
      auto End = Runtime::Component::Wit<Expected<RunOutcome, RunError>>::from(
          Vals[0]);
      if (End) {
        Sink.outcome(*End);
      } else {
        Sink.error(End.error());
      }
    } else {
      Sink.droppedOutcome();
    }
    break;
  }
  VM->dropStream(Outcome);
  Host.endRun();
  return true;
}

bool AgentEngine::State::settle(RunSink &Sink, std::chrono::milliseconds Time) {
  EmbedderWait Wait;
  Wait.Deadline = Clock::now() + Time;
  Wait.WakeHandles.push_back(StopWake->getHandle());
  auto Settled = VM->settle(Wait);
  if (!Settled) {
    Sink.trapped(Settled.error());
    return false;
  }
  if (*Settled == EmbedderStatus::TimedOut) {
    spdlog::debug("the agent did not settle in time"sv);
  }
  return *Settled != EmbedderStatus::Woken;
}

AgentEngine::AgentEngine(std::unique_ptr<State> S) noexcept : S(std::move(S)) {}

AgentEngine::~AgentEngine() noexcept = default;

cxx20::expected<std::unique_ptr<AgentEngine>, EngineError>
AgentEngine::create(const AgentOptions &Options, ModelRegistry Models,
                    SessionStore &Session, const WakeSource &Wake) {
  auto S = std::make_unique<State>(Options, std::move(Models), Session, Wake);
  if (auto Res = S->load(); !Res) {
    return cxx20::unexpected(std::move(Res.error()));
  }
  return std::unique_ptr<AgentEngine>(new AgentEngine(std::move(S)));
}

cxx20::expected<void, EngineError>
AgentEngine::start(std::shared_ptr<ToolRegistry> Tools) {
  S->Host.setTools(std::move(Tools));
  return S->start();
}

bool AgentEngine::run(const RunSpec &Spec, RunSink &Sink) {
  assuming(S->RunLine != nullptr);
  assuming(Spec.Compact ? S->Options.Compact : Spec.Text.has_value());
  return (S.get()->*S->RunLine)(Spec, Sink);
}

bool AgentEngine::settle(RunSink &Sink, std::chrono::milliseconds Time) {
  return S->settle(Sink, Time);
}

void AgentEngine::cancelCalls() noexcept { S->Host.cancelCalls(); }

void AgentEngine::stopGuest() noexcept {
  S->Stopped.store(true, std::memory_order_release);
  S->VM->stop();
  S->StopWake->signal();
}

std::string newRunId() {
  std::random_device Device;
  std::uniform_int_distribution<uint32_t> Dist;
  std::array<uint8_t, 16> Bytes;
  for (size_t I = 0; I < Bytes.size(); I += 4) {
    const uint32_t Word = Dist(Device);
    for (size_t J = 0; J < 4; ++J) {
      Bytes[I + J] = static_cast<uint8_t>(Word >> (J * 8));
    }
  }
  Bytes[6] = static_cast<uint8_t>((Bytes[6] & 0x0f) | 0x40);
  Bytes[8] = static_cast<uint8_t>((Bytes[8] & 0x3f) | 0x80);
  std::string Id;
  for (size_t I = 0; I < Bytes.size(); ++I) {
    if (I == 4 || I == 6 || I == 8 || I == 10) {
      Id.push_back('-');
    }
    Id += fmt::format("{:02x}"sv, Bytes[I]);
  }
  return Id;
}

} // namespace Agent
} // namespace WasmEdge
