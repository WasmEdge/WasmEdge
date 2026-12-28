// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "driver/runner.h"

#include "common/errcode.h"
#include "common/spdlog.h"
#include "core/run.h"
#include "core/text.h"
#include "driver/engine.h"
#include "driver/printer.h"
#include "driver/stopsignals.h"
#include "system/wake.h"
#include "tools/registry.h"

#include <poll.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

using namespace std::literals;

namespace WasmEdge {
namespace Agent {

namespace {

void say(std::FILE *Err, std::string_view Message) {
  fmt::print(Err, "wasmedge agent: {}\n"sv, Message);
  std::fflush(Err);
}

struct RunEnd {
  int Status = 0;
  /// The command ends after this run.
  bool Stop = false;
};

/// Prints what a run reports, and keeps what decides the exit status.
class TerminalSink final : public RunSink {
public:
  TerminalSink(const AgentOptions &Options, const RunnerIo &Io)
      : HasLimit(Options.MaxDurationSeconds.has_value()), Err(Io.Err),
        Path(sanitize(Options.AgentPath)),
        Printer(PrintOptions{Io.Terminal, Options.JsonEvents,
                             Options.ShowReasoning},
                Io.Out, Io.Err) {}

  void starting() override {}
  void accepted() override {}
  void refused(const StartError *Error) override {
    if (Error != nullptr) {
      Printer.startError(*Error);
    } else {
      Printer.endRun();
      say(Err, "the run did not start"sv);
    }
  }
  void event(const RunEvent &Event) override { Printer.event(Event); }
  void outcome(const RunOutcome &Outcome) override {
    Printer.outcome(Outcome);
    Status = Outcome.End.Case == Finish::Kind::Done ? 0 : 3;
  }
  void error(const RunError &Error) override { Printer.error(Error); }
  void droppedOutcome() override {
    Printer.droppedOutcome();
    say(Err, fmt::format("{} dropped the outcome of the run"sv, Path));
  }
  void failed(const EngineError &Error) override { say(Err, Error.Message); }
  void trapped(const ErrCode &Code) override {
    say(Err, fmt::format("{} trapped: {}"sv, Path, Code));
  }
  void woken() override { ByUser = true; }
  void deadlinePassed() override {
    ByDeadline = true;
    StopSignals::Count.store(1);
    ByDefaultLimit = !HasLimit && !ByUser;
  }
  void gaveUp() override { say(Err, "the agent did not stop"sv); }

  void beginRun() noexcept {
    Status = 1;
    ByUser = false;
    ByDeadline = false;
    ByDefaultLimit = false;
  }
  /// Usable is false when the engine can take no more runs.
  RunEnd endRun(bool Usable) {
    if (Usable && ByDeadline && !ByUser) {
      StopSignals::Count.store(0);
    }
    if (ByDefaultLimit) {
      say(Err, "the run reached the default limit of 30 minutes, pass "
               "--max-duration for a longer run"sv);
    }
    return Usable ? RunEnd{Status, ByUser} : RunEnd{1, true};
  }

private:
  bool HasLimit;
  std::FILE *Err;
  std::string Path;
  EventPrinter Printer;
  int Status = 1;
  bool ByUser = false;
  bool ByDeadline = false;
  /// The limit of a run without --max-duration cancelled it.
  bool ByDefaultLimit = false;
};

class Driver {
public:
  Driver(const AgentOptions &Options, RunnerIo Io, AgentEngine &Engine,
         const WakeSource &Wake)
      : Options(Options), Io(Io), Engine(Engine), Wake(Wake),
        Sink(Options, Io) {}

  int run() {
    if (Options.Compact || Options.Message) {
      return runOnce(Options.Message).Status;
    }
    int Status = 0;
    std::string Line;
    while (true) {
      const auto Read = readLine(Line);
      if (Read == LineRead::End) {
        break;
      }
      if (Read == LineRead::Interrupted) {
        say(Io.Err, "interrupted"sv);
        return 1;
      }
      if (Line.empty()) {
        continue;
      }
      const auto End = runOnce(Line);
      Status = End.Status;
      if (End.Stop) {
        break;
      }
    }
    return Status;
  }

private:
  enum class LineRead : uint8_t { Line, End, Interrupted };

  /// The next line of In, read while a Ctrl-C can end the wait.
  LineRead readLine(std::string &Line) {
    const int Fd = ::fileno(Io.In);
    std::array<char, 4096> Buffer;
    while (true) {
      if (StopSignals::Count.load() > 0) {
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
        if (Fds[1].revents != 0 && StopSignals::Count.load() == 0) {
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

  RunEnd runOnce(std::optional<std::string> Text) {
    if (StopSignals::Count.load() > 0) {
      say(Io.Err, "interrupted"sv);
      return {1, true};
    }
    RunSpec Spec;
    Spec.Text = std::move(Text);
    Spec.Compact = Options.Compact;
    Spec.Options.RunId = Options.RunId ? *Options.RunId : newRunId();
    Spec.Options.Instructions = Options.Instructions;
    Spec.Options.MaxSteps = Options.MaxSteps;
    Spec.Options.MaxTotalTokens = Options.MaxTotalTokens;
    Spec.Options.Effort = Options.Effort;
    Spec.Limit = Io.DefaultLimit;
    if (Options.MaxDurationSeconds) {
      Spec.Options.MaxDurationNs = *Options.MaxDurationSeconds * 1000000000U;
      Spec.Limit = std::chrono::seconds(*Options.MaxDurationSeconds) + Io.Grace;
    }
    Spec.Grace = Io.Grace;
    Sink.beginRun();
    return Sink.endRun(Engine.run(Spec, Sink) && Engine.settle(Sink));
  }

  const AgentOptions &Options;
  RunnerIo Io;
  AgentEngine &Engine;
  const WakeSource &Wake;
  TerminalSink Sink;
  std::string Pending;
  bool InputEnded = false;
};

} // namespace

int runAgent(const AgentOptions &Options, ModelRegistry Models,
             SessionStore &Session, RunnerIo Io) {
  PipeSignalScope PipeSignal;
  auto Wake = WakeSource::create();
  if (!Wake) {
    say(Io.Err, fmt::format("cannot watch for Ctrl-C: {}"sv, Wake.error()));
    return 1;
  }
  const StopSignals Interrupt(*Wake, {SIGINT});

  auto Engine = AgentEngine::create(Options, std::move(Models), Session, *Wake);
  if (!Engine) {
    say(Io.Err, Engine.error().Message);
    return Engine.error().Status;
  }
  std::shared_ptr<ToolRegistry> Tools;
  if (!Options.Tools.empty()) {
    auto Registry = ToolRegistry::build(Options.Tools, Wake->getHandle());
    if (!Registry) {
      say(Io.Err, Registry.error());
      return 1;
    }
    Tools = std::move(*Registry);
  }
  if (auto Res = (*Engine)->start(std::move(Tools)); !Res) {
    say(Io.Err, Res.error().Message);
    return Res.error().Status;
  }
  return Driver(Options, Io, **Engine, *Wake).run();
}

} // namespace Agent
} // namespace WasmEdge
