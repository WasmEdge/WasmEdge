// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "plugin/agent/command.h"
#include "common/spdlog.h"
#include "core/models.h"
#include "core/session.h"
#include "driver/runner.h"
#include "options/options.h"
#include "po/argument_parser.h"
#include "tools/registry.h"

#include <spdlog/sinks/stdout_color_sinks.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace Agent {

namespace {

int usageError(std::string_view Message) noexcept {
  fmt::print(stderr, "wasmedge agent: {}\n"sv, Message);
  return 2;
}

std::optional<std::string> getEnv(const char *Name) {
  if (const char *Value = std::getenv(Name)) {
    return std::string(Value);
  }
  return std::nullopt;
}

template <typename T> std::optional<T> lastOf(const PO::List<T> &List) {
  if (List.value().empty()) {
    return std::nullopt;
  }
  return List.value().back();
}

/// Sends the lines of the default logger to stderr while it lives, with the
/// level of the logger and the pattern that spdlog::set_pattern set.
class StderrLogScope {
public:
  StderrLogScope() : Logger(spdlog::default_logger()), Saved(Logger->sinks()) {
    const auto Name = "wasmedge-agent-stderr"s;
    auto Sink = std::make_shared<spdlog::sinks::stderr_color_sink_mt>();
    spdlog::initialize_logger(std::make_shared<spdlog::logger>(Name, Sink));
    spdlog::drop(Name);
    Logger->sinks() = {std::move(Sink)};
  }
  StderrLogScope(const StderrLogScope &) = delete;
  StderrLogScope &operator=(const StderrLogScope &) = delete;
  ~StderrLogScope() noexcept { Logger->sinks() = std::move(Saved); }

private:
  std::shared_ptr<spdlog::logger> Logger;
  std::vector<spdlog::sink_ptr> Saved;
};

} // namespace

int command(int Argc, const char *Argv[]) noexcept {
  PO::ArgumentParser Parser;
  PO::List<std::string> Positional(PO::Description("Agent and message"sv),
                                   PO::MetaVar("AGENT [MESSAGE]"sv));
  PO::List<std::string> Models(
      PO::Description("Bind a model alias, PROVIDER is openai or anthropic. A "
                      "custom @URL receives the API key of PROVIDER"sv),
      PO::MetaVar("ALIAS=PROVIDER:MODEL[@URL]"sv));
  PO::List<std::string> ModelInfos(
      PO::Description("Override what describe reports: context-length, "
                      "max-output, response-formats or reasoning. For an "
                      "openai model, api=auto, responses or chat selects the "
                      "API (default: auto, which is the Responses API, or "
                      "Chat Completions if the server does not support it)"sv),
      PO::MetaVar("ALIAS:KEY=VALUE"sv));
  PO::List<std::string> Tools(
      PO::Description("Offer a tool component with its docs and grants. "
                      "allow-host takes no port: it grants every port of HOST. "
                      "Through wasi:http the tool can reach any address that "
                      "HOST resolves to, including private ones"sv),
      PO::MetaVar("PATH[,docs=WIT.wasm][,allow-host=HOST]"
                  "[,dir=HOST_DIR[:GUEST_DIR][:ro]]"sv));
  PO::Option<std::string> Session(
      PO::Description("The session to use (default: default)"sv),
      PO::MetaVar("NAME"sv), PO::DefaultValue<std::string>("default"s));
  PO::List<std::string> SessionDirs(
      PO::Description("Where sessions live (default: the XDG state "
                      "directory of wasmedge/agent)"sv),
      PO::MetaVar("DIR"sv));
  PO::Option<PO::Toggle> NewSession(
      PO::Description("Start the session again, moving the old one aside"sv));
  PO::List<std::string> RunIds(
      PO::Description("The run id (default: a random UUID per run)"sv),
      PO::MetaVar("ID"sv));
  PO::List<std::string> Instructions(
      PO::Description("Instructions copied into the run options"sv),
      PO::MetaVar("TEXT"sv));
  PO::List<uint64_t> MaxSteps(PO::Description("Limit the steps of a run"sv),
                              PO::MetaVar("N"sv));
  PO::List<uint64_t> MaxTokens(
      PO::Description("Limit the total tokens of a run"sv), PO::MetaVar("N"sv));
  PO::List<uint64_t> MaxDuration(
      PO::Description("Limit the duration of a run in seconds (default: 1800, "
                      "which the agent is not told)"sv),
      PO::MetaVar("SECONDS"sv));
  PO::List<std::string> Efforts(
      PO::Description("The reasoning effort copied into the run options"sv),
      PO::MetaVar("LEVEL"sv));
  PO::Option<PO::Toggle> Compact(
      PO::Description("Call the compact export of the agent instead of run"sv));
  PO::Option<PO::Toggle> JsonEvents(
      PO::Description("Print events as JSON lines"sv));
  PO::Option<PO::Toggle> ShowReasoning(
      PO::Description("Print reasoning deltas"sv));

  Parser.add_option(Positional)
      .add_option("model"sv, Models)
      .add_option("model-info"sv, ModelInfos)
      .add_option("tool"sv, Tools)
      .add_option("session"sv, Session)
      .add_option("session-dir"sv, SessionDirs)
      .add_option("new-session"sv, NewSession)
      .add_option("run-id"sv, RunIds)
      .add_option("instructions"sv, Instructions)
      .add_option("max-steps"sv, MaxSteps)
      .add_option("max-total-tokens"sv, MaxTokens)
      .add_option("max-duration"sv, MaxDuration)
      .add_option("effort"sv, Efforts)
      .add_option("compact"sv, Compact)
      .add_option("json-events"sv, JsonEvents)
      .add_option("show-reasoning"sv, ShowReasoning);

  if (!Parser.parse(stdout, Argc, Argv)) {
    return 2;
  }
  if (Parser.isHelp()) {
    return EXIT_SUCCESS;
  }

  const StderrLogScope LogScope;
  AgentOptions Options;
  const auto &Args = Positional.value();
  if (Args.empty() || Args.size() > 2) {
    return usageError("needs an agent and at most one message"sv);
  }
  Options.AgentPath = Args[0];
  if (Args.size() == 2) {
    Options.Message = Args[1];
  }

  for (const auto &Arg : Models.value()) {
    auto Binding = parseModelSpec(Arg);
    if (!Binding) {
      return usageError(Binding.error());
    }
    for (const auto &Other : Options.Models) {
      if (Other.Alias == Binding->Alias) {
        return usageError(
            fmt::format("--model binds '{}' twice"sv, Binding->Alias));
      }
    }
    Options.Models.push_back(std::move(*Binding));
  }
  for (const auto &Arg : ModelInfos.value()) {
    if (auto Res = applyModelInfo(Arg, Options); !Res) {
      return usageError(Res.error());
    }
  }
  for (const auto &Arg : Tools.value()) {
    auto Tool = parseToolSpec(Arg);
    if (!Tool) {
      return usageError(Tool.error());
    }
    Options.Tools.push_back(std::move(*Tool));
  }

  Options.Session = Session.value();
  if (!isValidSessionName(Options.Session)) {
    return usageError(fmt::format(
        "--session '{}' is not a valid session name"sv, Options.Session));
  }
  Options.NewSession = NewSession.value();

  Options.RunId = lastOf(RunIds);
  if (Options.RunId) {
    if (Options.RunId->empty()) {
      return usageError("--run-id needs an id"sv);
    }
    if (!Options.Message) {
      return usageError("--run-id needs a message on the command line"sv);
    }
  }
  Options.Instructions = lastOf(Instructions);
  if (auto Steps = lastOf(MaxSteps)) {
    if (*Steps > std::numeric_limits<uint32_t>::max()) {
      return usageError("--max-steps does not fit in 32 bits"sv);
    }
    Options.MaxSteps = static_cast<uint32_t>(*Steps);
  }
  Options.MaxTotalTokens = lastOf(MaxTokens);
  if (auto Seconds = lastOf(MaxDuration)) {
    if (*Seconds < 1 ||
        *Seconds > std::numeric_limits<uint64_t>::max() / 1000000000U) {
      return usageError("--max-duration needs 1 or more seconds, and "
                        "its nanoseconds must fit in 64 bits"sv);
    }
    Options.MaxDurationSeconds = *Seconds;
  }
  Options.Effort = lastOf(Efforts);
  if (Options.Effort && Options.Effort->empty()) {
    return usageError("--effort needs a level"sv);
  }
  Options.Compact = Compact.value();
  Options.JsonEvents = JsonEvents.value();
  Options.ShowReasoning = ShowReasoning.value();

  if (auto Dir = lastOf(SessionDirs)) {
    Options.SessionDir = *Dir;
  } else {
    const auto Xdg = getEnv("XDG_STATE_HOME");
    const auto Home = getEnv("HOME");
    auto Default = defaultSessionDir(Xdg, Home);
    if (!Default) {
      return usageError("cannot find a session directory, use --session-dir"sv);
    }
    Options.SessionDir = std::move(*Default);
  }

  const auto Author = std::filesystem::path(Options.AgentPath).stem().string();
  auto Store = SessionStore::open(Options.SessionDir, Options.Session, Author,
                                  Options.NewSession);
  if (!Store) {
    fmt::print(stderr, "wasmedge agent: {}\n"sv, Store.error());
    return EXIT_FAILURE;
  }

  ModelRegistry Registry(Options.Models, Options.Infos,
                         Credentials::fromEnvironment());
  RunnerIo Io;
  Io.Terminal = ::isatty(1) != 0;
  const size_t Detached = ToolRegistry::detachedWorkers();
  const int Status = runAgent(Options, std::move(Registry), **Store, Io);
  if (ToolRegistry::detachedWorkers() != Detached) {
    Store->reset();
    spdlog::default_logger()->flush();
    std::fflush(stdout);
    std::fflush(stderr);
    ::_exit(Status);
  }
  return Status;
}

} // namespace Agent
} // namespace WasmEdge
