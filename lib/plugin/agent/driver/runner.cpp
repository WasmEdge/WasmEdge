// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "driver/runner.h"

#include "ast/component/component.h"
#include "ast/component/section.h"
#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "common/configure.h"
#include "common/errcode.h"
#include "common/span.h"
#include "common/spdlog.h"
#include "core/inference.h"
#include "core/run.h"
#include "core/text.h"
#include "driver/printer.h"
#include "executor/component/executor.h"
#include "host/host.h"
#include "host/wasi/component/hosts.h"
#include "plugin/plugin.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/hostfunc.h"
#include "system/wake.h"
#include "vm/component_vm.h"
#include "wit/lines.h"
#include "wit/types.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <thread>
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
constexpr auto SettleTime = std::chrono::seconds(10);

std::atomic<const WakeSource *> InterruptWake{nullptr};
std::atomic<int> Interrupts{0};

void onInterrupt(int) {
  if (Interrupts.fetch_add(1) > 0) {
    ::_exit(130);
  }
  if (const auto *Wake = InterruptWake.load()) {
    Wake->signal();
  }
}

/// The SIGINT handler while the command runs.
class InterruptScope {
public:
  explicit InterruptScope(const WakeSource &Wake) noexcept {
    Interrupts.store(0);
    InterruptWake.store(&Wake);
    struct sigaction Action = {};
    Action.sa_handler = onInterrupt;
    sigemptyset(&Action.sa_mask);
    Action.sa_flags = SA_RESTART;
    Installed = ::sigaction(SIGINT, &Action, &Saved) == 0;
  }
  ~InterruptScope() noexcept {
    if (Installed) {
      ::sigaction(SIGINT, &Saved, nullptr);
    }
    InterruptWake.store(nullptr);
  }
  InterruptScope(const InterruptScope &) = delete;
  InterruptScope &operator=(const InterruptScope &) = delete;

private:
  struct sigaction Saved = {};
  bool Installed = false;
};

struct PipeSignalScope {
  void (*Saved)(int) = std::signal(SIGPIPE, SIG_IGN);
  ~PipeSignalScope() noexcept { std::signal(SIGPIPE, Saved); }
};

bool closeOnExec(int Fd) noexcept {
  return ::fcntl(Fd, F_SETFD, FD_CLOEXEC) == 0;
}

/// The standard streams of the guest: stdin reads /dev/null, and stdout and
/// stderr go to a pipe whose lines a thread logs at debug level.
class GuestStreams {
public:
  ~GuestStreams() noexcept {
    closeFd(WriteFd);
    if (Reader.joinable()) {
      Reader.join();
    }
    closeFd(ReadFd);
    closeFd(NullFd);
  }

  bool open() noexcept {
    NullFd = ::open("/dev/null", O_RDONLY);
    if (NullFd < 0 || !closeOnExec(NullFd)) {
      return false;
    }
    std::array<int, 2> Fds;
    if (::pipe(Fds.data()) != 0) {
      return false;
    }
    ReadFd = Fds[0];
    WriteFd = Fds[1];
    if (!closeOnExec(ReadFd) || !closeOnExec(WriteFd)) {
      return false;
    }
    Reader = std::thread([Fd = ReadFd]() { logLines(Fd); });
    return true;
  }

  int in() const noexcept { return NullFd; }
  int out() const noexcept { return WriteFd; }

private:
  static void closeFd(int &Fd) noexcept {
    if (Fd >= 0) {
      ::close(Fd);
      Fd = -1;
    }
  }

  static void logLines(int Fd) {
    std::string Pending;
    std::array<char, 4096> Buffer;
    while (true) {
      const auto Got = ::read(Fd, Buffer.data(), Buffer.size());
      if (Got < 0 && errno == EINTR) {
        continue;
      }
      if (Got <= 0) {
        break;
      }
      Pending.append(Buffer.data(), static_cast<size_t>(Got));
      for (auto End = Pending.find('\n'); End != std::string::npos;
           End = Pending.find('\n')) {
        spdlog::debug("agent output: {}"sv, sanitize(Pending.substr(0, End)));
        Pending.erase(0, End + 1);
      }
    }
    if (!Pending.empty()) {
      spdlog::debug("agent output: {}"sv, sanitize(Pending));
    }
  }

  int NullFd = -1;
  int ReadFd = -1;
  int WriteFd = -1;
  std::thread Reader;
};

/// The host, its instances and the VM. The host outlives the VM, because
/// tasks of the VM hold it by reference.
struct Stage {
  Stage(ModelRegistry Models, SessionStore &Session, std::string CacheScope)
      : Host(std::move(Models), Session, std::move(CacheScope)) {}
  ~Stage() noexcept {
    VM.reset();
    for (auto &Inst : Insts) {
      Inst.release()->terminate();
    }
  }

  AgentHost Host;
  GuestStreams Streams;
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Insts;
  std::unique_ptr<VM::ComponentVM> VM;
};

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

struct RunEnd {
  int Status = 0;
  /// The command ends after this run.
  bool Stop = false;
};

class Driver {
public:
  Driver(const AgentOptions &Options, RunnerIo Io, Stage &S,
         const WakeSource &Wake)
      : Options(Options), Io(Io), S(S), Wake(Wake),
        Path(sanitize(Options.AgentPath)),
        Printer(PrintOptions{Io.Terminal, Options.JsonEvents,
                             Options.ShowReasoning},
                Io.Out, Io.Err) {}

  int start(Host::WasiComponent::WasiHosts &Hosts,
            const AST::Component::Component &Comp) {
    const auto Names = exportNames(Comp);
    const auto Run = findExport(Names, RunPrefix);
    std::string_view Version;
    if (Run) {
      Version = std::string_view(*Run).substr(RunPrefix.size());
    }
    if (Version.substr(0, 4) == "0.4."sv) {
      return startLine<Line04>(Hosts, Names, *Run);
    }
    if (Version.substr(0, 4) == "0.5."sv) {
      return startLine<Line05>(Hosts, Names, *Run);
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
    say(fmt::format("{} exports {}, and this host serves cosmonic:agent 0.4 "
                    "and 0.5"sv,
                    Path, sanitize(Exported)));
    return 1;
  }

private:
  template <typename L>
  int startLine(Host::WasiComponent::WasiHosts &Hosts,
                const std::vector<std::string> &Names, const std::string &Run) {
    const std::string RunName = Run + "#run";
    std::string CompactName;
    if (Options.Compact) {
      const auto Compact = findExport(Names, CompactPrefix);
      if (!Compact) {
        say(fmt::format("{} does not export compact"sv, Path));
        return 1;
      }
      CompactName = *Compact + "#compact";
    }
    if constexpr (L::EffortIsEnum) {
      if (Options.Effort && std::find(KnownEfforts.begin(), KnownEfforts.end(),
                                      *Options.Effort) == KnownEfforts.end()) {
        say(fmt::format("--effort {} is not a level of cosmonic:agent 0.4, "
                        "use one of minimal, low, medium, high, xhigh, "
                        "maximum"sv,
                        sanitize(*Options.Effort)));
        return 2;
      }
    }

    Hosts.getNetwork().allowOnly({});
    if (auto Res = S.VM->instantiate(); !Res) {
      if (Res.error() == ErrCode::Value::ComponentUnknownImport ||
          Res.error() == ErrCode::Value::ComponentIncompatibleImportType) {
        say(fmt::format("{} exports {}, but its imports do not match "
                        "cosmonic:agent {}"sv,
                        Path, sanitize(RunName), L::Version));
      } else {
        say(fmt::format("cannot instantiate {}: {}"sv, Path, Res.error()));
      }
      return 1;
    }
    spdlog::debug("agent instantiated: {}"sv, Path);
    Fresh = true;
    ShapeInstance<L> Shapes;
    auto Shaped = [&](const std::string &Name, std::string_view Want) {
      const auto *Active = S.VM->getActiveComponent();
      const auto *Got =
          Active != nullptr ? Active->findExportedFunction(Name) : nullptr;
      const auto *Shape = Shapes.findFunction(Want);
      if (Got == nullptr || Shape == nullptr) {
        return false;
      }
      auto Same = S.VM->getExecutor().matchFunctionTypes(*Shape, *Got);
      return Same && *Same;
    };
    if (!Shaped(RunName, "run"sv)) {
      say(fmt::format("{} exports {}, but its shape does not match "
                      "cosmonic:agent {}"sv,
                      Path, sanitize(RunName), L::Version));
      return 1;
    }
    if (Options.Compact) {
      if (!Shaped(CompactName, "compact"sv)) {
        say(fmt::format("{} exports {}, but its shape does not match "
                        "cosmonic:agent {}"sv,
                        Path, sanitize(CompactName), L::Version));
        return 1;
      }
      return runOnce<L>(Hosts, CompactName, Options.Message, true).Status;
    }
    if (Options.Message) {
      return runOnce<L>(Hosts, RunName, Options.Message, false).Status;
    }

    int Status = 0;
    std::string Line;
    while (true) {
      const auto Read = readLine(Line);
      if (Read == LineRead::End) {
        break;
      }
      if (Read == LineRead::Interrupted) {
        say("interrupted"sv);
        return 1;
      }
      if (Line.empty()) {
        continue;
      }
      const auto End = runOnce<L>(Hosts, RunName, Line, false);
      Status = End.Status;
      if (End.Stop) {
        break;
      }
    }
    return Status;
  }

  enum class LineRead : uint8_t { Line, End, Interrupted };

  /// The next line of In, read while a Ctrl-C can end the wait.
  LineRead readLine(std::string &Line) {
    const int Fd = ::fileno(Io.In);
    std::array<char, 4096> Buffer;
    while (true) {
      if (Interrupts.load() > 0) {
        return LineRead::Interrupted;
      }
      if (const auto End = Pending.find('\n'); End != std::string::npos) {
        Line = Pending.substr(0, End);
        Pending.erase(0, End + 1);
      } else if (InputEnded && !Pending.empty()) {
        Line = std::move(Pending);
        Pending.clear();
      } else if (InputEnded) {
        return LineRead::End;
      } else {
        std::array<pollfd, 2> Fds = {
            pollfd{Fd, POLLIN, 0},
            pollfd{static_cast<int>(Wake.getHandle()), POLLIN, 0}};
        if (::poll(Fds.data(), Fds.size(), -1) < 0) {
          InputEnded = errno != EINTR;
          continue;
        }
        if (Fds[1].revents != 0 && Interrupts.load() == 0) {
          Wake.drain();
        }
        if (Fds[0].revents == 0) {
          continue;
        }
        const auto Got = ::read(Fd, Buffer.data(), Buffer.size());
        if (Got > 0) {
          Pending.append(Buffer.data(), static_cast<size_t>(Got));
        } else if (Got == 0 || errno != EINTR) {
          InputEnded = true;
        }
        continue;
      }
      if (!Line.empty() && Line.back() == '\r') {
        Line.pop_back();
      }
      return LineRead::Line;
    }
  }

  template <typename L>
  RunEnd runOnce(Host::WasiComponent::WasiHosts &Hosts, const std::string &Func,
                 std::optional<std::string> Text, bool Compact) {
    if (Interrupts.load() > 0) {
      say("interrupted"sv);
      return {1, true};
    }
    S.Host.beginRun();
    Hosts.getNetwork().allowOnly({});
    if (Fresh) {
      Fresh = false;
    } else if (auto Res = S.VM->instantiate(); !Res) {
      say(fmt::format("cannot instantiate {}: {}"sv, Path, Res.error()));
      return {1, true};
    } else {
      spdlog::debug("agent instantiated: {}"sv, Path);
    }

    RunOptionsOf<L> RunOpts;
    RunOpts.Value.RunId = Options.RunId ? *Options.RunId : newRunId();
    RunOpts.Value.Instructions = Options.Instructions;
    RunOpts.Value.MaxSteps = Options.MaxSteps;
    RunOpts.Value.MaxTotalTokens = Options.MaxTotalTokens;
    if (Options.MaxDurationSeconds) {
      RunOpts.Value.MaxDurationNs = *Options.MaxDurationSeconds * 1000000000U;
    }
    RunOpts.Value.Effort = Options.Effort;
    std::array<ComponentValVariant, 2> Params;
    if (Compact) {
      Params[0] = Runtime::Component::Wit<std::optional<std::string>>::into(
          std::move(Text));
    } else {
      UserMessage Message;
      Message.Content.emplace_back(TextContent{std::move(*Text)});
      Params[0] =
          Runtime::Component::Wit<UserMessage>::into(std::move(Message));
    }
    Params[1] =
        Runtime::Component::Wit<RunOptionsOf<L>>::into(std::move(RunOpts));

    const auto Begin = Clock::now();
    auto Started = S.VM->execute(Func, Params);
    if (!Started) {
      return trapped(Started.error());
    }
    const auto &Result = getComponentVal<ResultVal>(Started->at(0).first);
    if (!Result.IsOk || !Result.Payload) {
      if (Result.Payload) {
        Printer.startError(
            Runtime::Component::Wit<StartError>::from(*Result.Payload));
      } else {
        Printer.endRun();
        say("the run did not start"sv);
      }
      S.Host.endRun();
      return settle() ? RunEnd{1, false} : RunEnd{1, true};
    }
    const auto &Ends = getComponentVal<TupleVal>(*Result.Payload).Values;
    const uint32_t Events = getComponentVal<StreamFutureVal>(Ends[0]).HandleIdx;
    const uint32_t Outcome =
        getComponentVal<StreamFutureVal>(Ends[1]).HandleIdx;
    bool ByDefaultLimit = false;
    const auto End = follow(Events, Outcome, Begin, ByDefaultLimit);
    if (ByDefaultLimit) {
      say("the run reached the default limit of 30 minutes, pass "
          "--max-duration for a longer run"sv);
    }
    return End;
  }

  /// Reads the events and the outcome. Sets ByDefaultLimit when the limit of a
  /// run without --max-duration cancels it.
  RunEnd follow(uint32_t Events, uint32_t Outcome, Clock::time_point Begin,
                bool &ByDefaultLimit) {
    Clock::time_point Deadline = Begin + Io.DefaultLimit;
    if (Options.MaxDurationSeconds) {
      Deadline =
          Begin + std::chrono::seconds(*Options.MaxDurationSeconds) + Io.Grace;
    }
    bool EventsOpen = true;
    bool ByUser = false;
    bool ByDeadline = false;
    auto Wait = [&]() {
      EmbedderWait W;
      W.Deadline = Deadline;
      W.WakeHandles.push_back(Wake.getHandle());
      return W;
    };
    auto Cancel = [&]() {
      if (EventsOpen) {
        S.VM->dropStream(Events);
        EventsOpen = false;
      }
      S.Host.cancelCalls();
    };
    // False when the driver gives up on the run.
    auto CutShort = [&](EmbedderStatus Status) {
      if (Status == EmbedderStatus::Woken) {
        Wake.drain();
        ByUser = true;
        Cancel();
        return true;
      }
      if (!ByDeadline) {
        ByDeadline = true;
        Interrupts.store(1);
        ByDefaultLimit = !Options.MaxDurationSeconds && !ByUser;
        Deadline += Io.Grace;
        Cancel();
        return true;
      }
      say("the agent did not stop"sv);
      return false;
    };

    std::vector<ComponentValVariant> Vals;
    while (EventsOpen) {
      auto Read = S.VM->readStream(Events, Vals, EventsPerRead, Wait());
      if (!Read) {
        return trapped(Read.error());
      }
      for (const auto &Val : Vals) {
        Printer.event(Runtime::Component::Wit<RunEvent>::from(Val));
      }
      if (Read->Status != EmbedderStatus::Done) {
        if (!CutShort(Read->Status)) {
          return {1, true};
        }
      } else if (Read->Result != CopyResult::Completed) {
        S.VM->dropStream(Events);
        EventsOpen = false;
      }
    }

    int Status = 1;
    while (true) {
      auto Read = S.VM->readStream(Outcome, Vals, 1, Wait());
      if (!Read) {
        return trapped(Read.error());
      }
      if (Read->Status != EmbedderStatus::Done) {
        if (!CutShort(Read->Status)) {
          return {1, true};
        }
        continue;
      }
      if (Read->Result == CopyResult::Completed && !Vals.empty()) {
        auto End =
            Runtime::Component::Wit<Expected<RunOutcome, RunError>>::from(
                Vals[0]);
        if (End) {
          Printer.outcome(*End);
          Status = End->End.Case == Finish::Kind::Done ? 0 : 3;
        } else {
          Printer.error(End.error());
        }
      } else {
        Printer.droppedOutcome();
        say(fmt::format("{} dropped the outcome of the run"sv, Path));
      }
      break;
    }
    S.VM->dropStream(Outcome);
    S.Host.endRun();
    if (!settle()) {
      return {1, true};
    }
    if (ByDeadline && !ByUser) {
      Interrupts.store(0);
    }
    return {Status, ByUser};
  }

  /// False after a trap.
  bool settle() {
    EmbedderWait Wait;
    Wait.Deadline = Clock::now() + SettleTime;
    auto Settled = S.VM->settle(Wait);
    if (!Settled) {
      trapped(Settled.error());
      return false;
    }
    if (*Settled == EmbedderStatus::TimedOut) {
      spdlog::debug("the agent did not settle within 10 s"sv);
    }
    return true;
  }

  RunEnd trapped(const ErrCode &Code) {
    say(fmt::format("{} trapped: {}"sv, Path, Code));
    return {1, true};
  }

  void say(std::string_view Message) {
    fmt::print(Io.Err, "wasmedge agent: {}\n"sv, Message);
    std::fflush(Io.Err);
  }

  const AgentOptions &Options;
  RunnerIo Io;
  Stage &S;
  const WakeSource &Wake;
  std::string Path;
  EventPrinter Printer;
  std::string Pending;
  bool InputEnded = false;
  /// The instance of the export type test, which the first run uses.
  bool Fresh = false;
};

} // namespace

int runAgent(const AgentOptions &Options, ModelRegistry Models,
             SessionStore &Session, RunnerIo Io) {
  PipeSignalScope PipeSignal;
  auto Say = [&Io](std::string_view Message) {
    fmt::print(Io.Err, "wasmedge agent: {}\n"sv, Message);
    std::fflush(Io.Err);
  };
  auto Wake = WakeSource::create();
  if (!Wake) {
    Say(fmt::format("cannot watch for Ctrl-C: {}"sv, Wake.error()));
    return 1;
  }
  InterruptScope Interrupt(*Wake);

  const std::filesystem::path AgentPath(Options.AgentPath);
  Stage S(std::move(Models), Session,
          AgentPath.stem().string() + "/" + Options.Session);
  if (!S.Streams.open()) {
    Say("cannot open the standard streams of the agent"sv);
    return 1;
  }
  S.Insts = S.Host.newInstances();
  Configure Conf;
  Conf.addProposal(Proposal::Component);
  Conf.addHostRegistration(HostRegistration::Wasi);
  for (const auto &Plugin : Plugin::Plugin::plugins()) {
    Conf.addForbiddenPlugins(Plugin.name());
  }
  S.VM = std::make_unique<VM::ComponentVM>(Conf);
  auto *Hosts = static_cast<Host::WasiComponent::WasiHosts *>(
      S.VM->getImportComponent(HostRegistration::Wasi));
  if (Hosts == nullptr) {
    Say("the agent store has no WASI host"sv);
    return 1;
  }
  Hosts->getNetwork().allowOnly({});
  for (auto &Inst : S.Insts) {
    if (auto Res = S.VM->registerComponent(*Inst); !Res) {
      Say(fmt::format("cannot register {}: {}"sv, Inst->getComponentName(),
                      Res.error()));
      return 1;
    }
  }
  if (!Hosts->getEnv().initWithFds({}, {}, {}, {}, S.Streams.in(),
                                   S.Streams.out(), S.Streams.out())) {
    Say("cannot set up the WASI environment of the agent"sv);
    return 1;
  }

  const std::string Path = sanitize(Options.AgentPath);
  auto Comp = S.VM->getLoader().parseComponent(AgentPath);
  if (!Comp) {
    Say(fmt::format("cannot load {}: {}"sv, Path, Comp.error()));
    return 1;
  }
  const AST::Component::Component &Ast = **Comp;
  if (auto Res = S.VM->loadWasm(std::move(*Comp)); !Res) {
    Say(fmt::format("cannot load {}: {}"sv, Path, Res.error()));
    return 1;
  }
  if (auto Res = S.VM->validate(); !Res) {
    Say(fmt::format("{} is not valid: {}"sv, Path, Res.error()));
    return 1;
  }
  Driver Run(Options, Io, S, *Wake);
  return Run.start(*Hosts, Ast);
}

} // namespace Agent
} // namespace WasmEdge
