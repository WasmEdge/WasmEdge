// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "plugin/agent/command.h"
#include "common/spdlog.h"
#include "core/models.h"
#include "core/session.h"
#include "driver/runner.h"
#include "driver/stopsignals.h"
#include "options/options.h"
#include "po/argument_parser.h"
#include "serve/service.h"
#include "system/wake.h"
#include "tools/registry.h"

#include <spdlog/sinks/stdout_color_sinks.h>
#include <unistd.h>

#include <algorithm>
#include <csignal>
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

constexpr size_t MinTokenSize = 16;

/// Whether a request can carry Token as its bearer token.
bool isValidToken(std::string_view Token) noexcept {
  return Token.size() >= MinTokenSize &&
         std::all_of(Token.begin(), Token.end(),
                     [](char C) { return C >= 0x21 && C <= 0x7e; });
}

int serve(const AgentOptions &Options, ServeOptions Serve, ModelRegistry Models,
          SessionStore &Session) {
  const auto Stop = WakeSource::create();
  if (!Stop) {
    fmt::print(stderr, "wasmedge agent: cannot watch for signals: {}\n"sv,
               Stop.error());
    return EXIT_FAILURE;
  }
  // Until the server is ready there is no run to stop.
  const StopSignals Signals(*Stop, {SIGINT, SIGTERM}, StopSignals::EndAtOnce);
  Serve.Ready = [](const ServeAddress &Bound) {
    const bool IsV6 = Bound.Host.find(':') != std::string::npos;
    const std::string Host = IsV6 ? "[" + Bound.Host + "]" : Bound.Host;
    StopSignals::Count.store(0);
    // Unlike fmt::print, this does not throw when standard error is closed.
    std::fputs(
        fmt::format("Serving on http://{}:{}\n"sv, Host, Bound.Port).c_str(),
        stderr);
    std::fflush(stderr);
  };
  return serveAgent(Options, std::move(Serve), std::move(Models), Session,
                    *Stop);
}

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
  PO::List<std::string> ServeAddresses(
      PO::Description(
          "Serve the agent over HTTP at POST /v1/responses, in the format of "
          "the OpenAI Responses API. An IPv6 host needs brackets. Port 0 "
          "selects a free port. Each caller can use the tools and their "
          "grants. --max-steps, --max-total-tokens and --max-duration are "
          "ceilings for each caller. There is no TLS. "
          "WASMEDGE_AGENT_SERVE_TOKEN holds the bearer token of the callers, "
          "with 16 or more bytes of visible ASCII; an address that is not "
          "loopback needs it. Set it also behind a reverse proxy: without it, "
          "requests that a proxy forwarded are refused. A structured reply is "
          "checked for JSON only, not against its schema"sv),
      PO::MetaVar("HOST:PORT"sv));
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
      .add_option("serve"sv, ServeAddresses)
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

  std::optional<ServeOptions> Serve;
  if (const auto Arg = lastOf(ServeAddresses)) {
    auto Address = parseServeAddress(*Arg);
    if (!Address) {
      return usageError(Address.error());
    }
    const std::pair<bool, std::string_view> Refused[] = {
        {Options.Message.has_value(), "a message"sv},
        {!RunIds.value().empty(), "--run-id"sv},
        {Compact.value(), "--compact"sv},
        {JsonEvents.value(), "--json-events"sv},
        {ShowReasoning.value(), "--show-reasoning"sv}};
    for (const auto &[Given, Name] : Refused) {
      if (Given) {
        return usageError(fmt::format("--serve does not take {}"sv, Name));
      }
    }
    Serve.emplace();
    Serve->Address = std::move(*Address);
    Serve->Token = getEnv(TokenVariable);
    if (Serve->Token && !isValidToken(*Serve->Token)) {
      return usageError(
          fmt::format("--serve needs {} or more bytes of visible ASCII in {}"sv,
                      MinTokenSize, TokenVariable));
    }
    Options.DiscardOutput = true;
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
    Tool->DiscardOutput = Options.DiscardOutput;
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

  if (Serve && !Serve->Token) {
    const auto Loopback = isLoopback(Serve->Address);
    if (!Loopback) {
      fmt::print(stderr, "wasmedge agent: {}\n"sv, Loopback.error());
      return EXIT_FAILURE;
    }
    if (!*Loopback) {
      return usageError(
          fmt::format("--serve needs a token in {}, because {} is "
                      "not a loopback address"sv,
                      TokenVariable, Serve->Address.Host));
    }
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
  const size_t Detached = ToolRegistry::detachedWorkers();
  int Status = EXIT_FAILURE;
  if (Serve) {
    Status = serve(Options, std::move(*Serve), std::move(Registry), **Store);
  } else {
    RunnerIo Io;
    Io.Terminal = ::isatty(1) != 0;
    Status = runAgent(Options, std::move(Registry), **Store, Io);
  }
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
