// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "serve/service.h"

#include "common/errcode.h"
#include "common/spdlog.h"
#include "core/http.h"
#include "core/json.h"
#include "core/jsonread.h"
#include "core/run.h"
#include "core/text.h"
#include "driver/engine.h"
#include "driver/printer.h"
#include "driver/stopsignals.h"
#include "serve/httprequest.h"
#include "serve/response.h"
#include "serve/runrequest.h"
#include "system/poll.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <openssl/crypto.h>
#include <openssl/sha.h>
#include <unistd.h>

using namespace std::literals;

namespace WasmEdge {
namespace Agent {

namespace {

using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;

constexpr std::string_view RunPath = "/v1/responses"sv;
constexpr std::string_view CancelSuffix = "/cancel"sv;
constexpr std::string_view StopAllPath = "/v1/session/stop-all"sv;
constexpr std::string_view StatusPath = "/v1/session/status"sv;

constexpr std::string_view AgentFailed = "agent_failed"sv;
constexpr std::string_view DeadlineCode = "deadline"sv;
constexpr std::string_view Unavailable = "unavailable"sv;

/// The headers that a reverse proxy adds.
constexpr std::array ProxyHeaders = {
    "Forwarded"sv,         "X-Forwarded-For"sv, "X-Forwarded-Host"sv,
    "X-Forwarded-Proto"sv, "X-Real-IP"sv,       "Via"sv};

/// How long the answers that are left can take when the server ends.
constexpr auto CloseTime = 5s;
/// The time for the last answers before the process ends by force.
constexpr auto ExitPause = 200ms;

enum class Endpoint : uint8_t { Run, Cancel, StopAll, Status };

std::optional<Endpoint> endpointOf(std::string_view Path) noexcept {
  if (Path == RunPath) {
    return Endpoint::Run;
  }
  if (Path == StopAllPath) {
    return Endpoint::StopAll;
  }
  if (Path == StatusPath) {
    return Endpoint::Status;
  }
  // The path of cancel is RunPath, a slash, the id and CancelSuffix.
  if (Path.size() > RunPath.size() + 1 + CancelSuffix.size() &&
      Path.substr(0, RunPath.size()) == RunPath &&
      Path[RunPath.size()] == '/' &&
      Path.substr(Path.size() - CancelSuffix.size()) == CancelSuffix) {
    return Endpoint::Cancel;
  }
  return std::nullopt;
}

std::string_view cancelId(std::string_view Path) noexcept {
  Path.remove_prefix(RunPath.size() + 1);
  Path.remove_suffix(CancelSuffix.size());
  return Path;
}

/// The host of a Host header, without the port and the brackets.
std::string_view hostOf(std::string_view Value) noexcept {
  Value = trim(Value);
  if (!Value.empty() && Value.front() == '[') {
    const auto End = Value.find(']');
    if (End == std::string_view::npos ||
        (End + 1 != Value.size() && Value[End + 1] != ':')) {
      return {};
    }
    return Value.substr(1, End - 1);
  }
  return Value.substr(0, Value.find(':'));
}

bool isJsonType(std::string_view Value) noexcept {
  return equalNoCase(trim(Value.substr(0, Value.find(';'))),
                     "application/json"sv);
}

using Digest = std::array<unsigned char, SHA256_DIGEST_LENGTH>;

Digest digestOf(std::string_view Text) noexcept {
  Digest Out;
  ::SHA256(reinterpret_cast<const unsigned char *>(Text.data()), Text.size(),
           Out.data());
  return Out;
}

HttpReply jsonReply(std::string Body) {
  HttpReply Reply;
  Reply.Body = std::move(Body);
  return Reply;
}

HttpReply stoppedReply() {
  JsonWriter W;
  W.beginObject().key("stopped"sv).boolean(true).endObject();
  return jsonReply(W.take());
}

HttpReply busyReply() {
  return errorReply(409, "busy"sv, "another run is in progress"sv);
}

HttpReply endingReply() {
  return errorReply(503, Unavailable, "the server is stopping"sv);
}

HttpReply notStartedReply() {
  return errorReply(503, Unavailable,
                    "the run was stopped before the agent accepted it"sv);
}

HttpReply refusalReply(const StartError *Error) {
  using K = StartError::Kind;
  constexpr auto NoReason = "the agent did not start the run"sv;
  if (Error == nullptr) {
    return errorReply(500, AgentFailed, NoReason);
  }
  const auto Text = [Error](std::string_view Default) {
    return Error->Text.empty() ? Default : std::string_view(Error->Text);
  };
  switch (Error->Case) {
  case K::Busy:
    return errorReply(409, "busy"sv, "the agent is busy with another run"sv);
  case K::Duplicate:
    return errorReply(409, "duplicate_run"sv,
                      "the agent already had a run with this id"sv);
  case K::InvalidInput:
    return errorReply(400, "invalid_input"sv,
                      Text("the agent refused the input"sv));
  case K::Unavailable:
    return errorReply(503, Unavailable, Text("the agent is not available"sv));
  case K::Other:
    break;
  }
  return errorReply(500, AgentFailed, Text(NoReason));
}

/// The state between the socket thread, which calls the RequestHandler, and
/// the main thread, which drives the engine and is the only caller of the
/// RunSink. Lock order: Mutex, then the lock of a responder. The server and
/// the engine hold no lock of theirs while they call in here.
class Service final : public RequestHandler, public RunSink {
public:
  Service(const AgentOptions &O, ServeOptions S, ModelRegistry M,
          SessionStore &Store, WakeSource Wake)
      : Options(O), Serve(std::move(S)), Models(std::move(M)), Session(Store),
        EngineWake(std::move(Wake)) {
    if (Serve.Token) {
      TokenDigest = digestOf(*Serve.Token);
    }
  }

  /// Everything that has to work before the server listens. A value is the
  /// exit status of a failure.
  std::optional<int> prepare(const WakeSource &Stop);
  int run(const WakeSource &Stop, const WakeSource &Quit);

  // The socket thread calls these.
  std::optional<HttpReply> onHead(const RequestHead &Head) override;
  void onRequest(const RequestHead &Head, std::string Body,
                 std::shared_ptr<Responder> To) override;
  void onGone(const std::shared_ptr<Responder> &To) override;
  std::optional<Time> onTimer(Time Now) override;

  // The engine calls these on the main thread.
  void starting() override;
  void accepted() override;
  void refused(const StartError *Error) override;
  void event(const RunEvent &Event) override;
  void outcome(const RunOutcome &Outcome) override;
  void error(const RunError &Error) override;
  void droppedOutcome() override;
  void failed(const EngineError &Error) override;
  void trapped(const ErrCode &Code) override;
  void woken() override {}
  void deadlinePassed() override;
  void gaveUp() override;

private:
  enum class Phase : uint8_t {
    Idle,
    /// The run waits for the main thread or for the agent to accept it.
    Starting,
    Running,
    /// The run has its answer. The agent settles, or the engine is replaced.
    Settling
  };
  enum class StopReason : uint8_t { Caller, Gone, Shutdown, Deadline };

  struct Post {
    RunRequest Request;
    std::shared_ptr<Responder> To;
  };
  struct StopWaiter {
    std::shared_ptr<Responder> To;
    /// Whether the answer is the response object.
    bool WantsObject = false;
    Time Until;
  };
  struct Run {
    Post From;
    /// The time limit, also before the agent accepts the run.
    Time Deadline;
    /// The first reason to stop, and its time.
    std::optional<StopReason> Why;
    Time StoppedAt;
    std::string ResponseId;
    /// Set once the agent accepted the run.
    std::optional<ResponseBuilder> Response;
    std::vector<StopWaiter> Waiters;
  };
  struct RunEnd {
    std::string_view Type;
    /// Only for replied.
    std::string_view Finish;
  };

  void postRun(std::string_view Body, std::shared_ptr<Responder> To);
  void postCancel(std::string_view Id, std::shared_ptr<Responder> To);
  void postStopAll(std::string_view Body, std::shared_ptr<Responder> To);

  // These need Mutex.
  bool active() const noexcept {
    return Cur == Phase::Starting || Cur == Phase::Running;
  }
  void begin(Post From);
  /// The first reason of a run stays. False when there is nothing to stop.
  bool noteStop(StopReason Why) noexcept;
  void stopRun(StopReason Why) noexcept;
  void stopFor(std::shared_ptr<Responder> To, bool WantsObject);
  void dropKept(const HttpReply &Reply);
  /// Take no more runs, and let the main thread leave its loop.
  void beginEnding();
  /// Answer the stop requests and leave the run.
  void finish();
  void finishEarly(HttpReply Reply);
  void finishResponse();
  /// When agent code that starts now outside of a run has to end.
  Time guestLimit(std::chrono::milliseconds For) const noexcept {
    return Clock::now() + (Ending ? std::min(For, Serve.StopGrace) : For);
  }
  /// End the run, if there is one, without a result. The reason of a stop
  /// decides; Code and Message count when nobody stopped the run.
  void fail(std::string_view Code, std::string_view Message);
  std::string statusJson() const;

  // The main thread calls these without Mutex.
  /// Make an engine for Engine, which is null.
  bool buildEngine();
  /// Agent code ended. Drop an engine that is not Usable or that was stopped
  /// by force; false then.
  bool keepEngine(bool Usable);
  /// Run the current run to its end, then let the agent settle.
  void drive();
  /// Get ready for the next run. A value is the exit status of the server.
  std::optional<int> next();

  const AgentOptions &Options;
  const ServeOptions Serve;
  const ModelRegistry Models;
  SessionStore &Session;
  Digest TokenDigest{};
  std::shared_ptr<ToolRegistry> Tools;
  /// Signalled only with Mutex, and drained with it before each run.
  const WakeSource EngineWake;
  std::unique_ptr<HttpServer> Server;
  std::atomic<bool> StopSeen{false};

  std::mutex Mutex;
  std::condition_variable Changed;
  Phase Cur = Phase::Idle;
  /// The engine reads the request without Mutex, so it stays until begin.
  Run Current;
  /// The post that came while the phase was Settling.
  std::optional<Post> Kept;
  std::optional<RunEnd> LastEnd;
  /// Only the main thread sets it, so that thread reads it without Mutex.
  std::unique_ptr<AgentEngine> Engine;
  /// When agent code outside of a run has to end.
  std::optional<Time> GuestUntil;
  /// When Engine was stopped by force. It takes no more runs.
  std::optional<Time> ForcedAt;
  /// No more runs start.
  bool Ending = false;
  /// When the process ends, because the agent did not.
  std::optional<Time> ExitAt;
};

std::optional<int> Service::prepare(const WakeSource &Stop) {
  auto Made = AgentEngine::create(Options, Models, Session, EngineWake);
  if (!Made) {
    spdlog::error("{}"sv, Made.error().Message);
    return Made.error().Status;
  }
  Engine = std::move(*Made);
  if (!Options.Tools.empty()) {
    auto Built = ToolRegistry::build(Options.Tools, Stop.getHandle());
    if (!Built) {
      spdlog::error("{}"sv, Built.error());
      return 1;
    }
    Tools = std::move(*Built);
    Tools->setDeadline(Serve.ToolDeadline);
  }
  if (auto Res = Engine->start(Tools); !Res) {
    spdlog::error("{}"sv, Res.error().Message);
    return Res.error().Status;
  }
  for (const auto &Binding : Options.Models) {
    if (auto Opened = Models.open(Binding.Alias); !Opened) {
      spdlog::error("cannot open the model {}: {}"sv, sanitize(Binding.Alias),
                    sanitize(Opened.error().Text));
      return 1;
    }
  }
  auto Listening =
      HttpServer::listen(Serve.Address, !Serve.Token, Serve.Limits);
  if (!Listening) {
    spdlog::error("{}"sv, sanitize(Listening.error()));
    return 1;
  }
  Server = std::move(*Listening);
  return std::nullopt;
}

int Service::run(const WakeSource &Stop, const WakeSource &Quit) {
  Server->start(*this);
  std::thread Watcher([this, &Stop, &Quit]() {
    std::array<PollEntry, 2> Entries{PollEntry{Stop.getHandle(), false, false},
                                     PollEntry{Quit.getHandle(), false, false}};
    while (!Entries[0].Ready && !Entries[1].Ready) {
      Poll::wait(Entries, std::nullopt);
    }
    if (Entries[0].Ready) {
      StopSeen.store(true, std::memory_order_release);
      Server->wake();
    }
  });
  if (Serve.Ready) {
    Serve.Ready(Server->address());
  }

  std::optional<int> Status;
  while (!Status) {
    std::unique_lock Lock(Mutex);
    Changed.wait(Lock, [this]() { return Cur == Phase::Starting || Ending; });
    const bool HasRun = Cur == Phase::Starting;
    Lock.unlock();
    if (HasRun) {
      drive();
      Status = next();
    } else {
      Status = 0;
    }
  }

  Quit.signal();
  Watcher.join();
  Server->close(Clock::now() + CloseTime);
  return *Status;
}

std::optional<HttpReply> Service::onHead(const RequestHead &Head) {
  if (Serve.Token) {
    const auto Value = trim(Head.header("Authorization"sv).value_or(""sv));
    const auto Space = std::min(Value.find(' '), Value.size());
    const auto Given = digestOf(trim(Value.substr(Space)));
    const bool Same = ::CRYPTO_memcmp(Given.data(), TokenDigest.data(),
                                      TokenDigest.size()) == 0;
    if (!Same || !equalNoCase(Value.substr(0, Space), "Bearer"sv)) {
      auto Reply = errorReply(401, "unauthorized"sv,
                              "the request needs the bearer token"sv);
      Reply.Headers.emplace_back("WWW-Authenticate", "Bearer");
      return Reply;
    }
  } else {
    // Behind a proxy on this machine, a loopback address protects nothing.
    if (std::any_of(
            ProxyHeaders.begin(), ProxyHeaders.end(),
            [&Head](auto Name) { return Head.header(Name).has_value(); })) {
      return errorReply(403, "forbidden"sv,
                        fmt::format("requests through a proxy need a server "
                                    "with a token in {}"sv,
                                    TokenVariable));
    }
    if (Head.header("Origin"sv)) {
      return errorReply(403, "forbidden"sv,
                        "requests from web pages are not allowed"sv);
    }
    const auto Host = hostOf(Head.header("Host"sv).value_or(""sv));
    if (!isLoopbackHost(Host) && !equalNoCase(Host, Serve.Address.Host)) {
      return errorReply(403, "forbidden"sv,
                        "the Host header does not name this server"sv);
    }
  }
  const auto Target = endpointOf(Head.Path);
  if (!Target) {
    return errorReply(404, "not_found"sv, "there is nothing at this path"sv);
  }
  const std::string_view Method =
      *Target == Endpoint::Status ? "GET"sv : "POST"sv;
  if (Head.Method != Method) {
    auto Reply = errorReply(405, "method_not_allowed"sv,
                            fmt::format("this path takes only {}"sv, Method));
    Reply.Headers.emplace_back("Allow", Method);
    return Reply;
  }
  if (*Target == Endpoint::Run &&
      !isJsonType(Head.header("Content-Type"sv).value_or(""sv))) {
    return errorReply(415, "unsupported_media_type"sv,
                      "the content type must be application/json"sv);
  }
  return std::nullopt;
}

void Service::onRequest(const RequestHead &Head, std::string Body,
                        std::shared_ptr<Responder> To) {
  switch (endpointOf(Head.Path).value_or(Endpoint::Status)) {
  case Endpoint::Run:
    postRun(Body, std::move(To));
    break;
  case Endpoint::Cancel:
    postCancel(cancelId(Head.Path), std::move(To));
    break;
  case Endpoint::StopAll:
    postStopAll(Body, std::move(To));
    break;
  case Endpoint::Status: {
    std::unique_lock Lock(Mutex);
    To->reply(jsonReply(statusJson()));
    break;
  }
  }
}

void Service::postRun(std::string_view Body, std::shared_ptr<Responder> To) {
  auto Request =
      parseRunRequest(Body, Options, Serve.DefaultLimit, Serve.StopGrace);
  if (!Request) {
    To->reply(std::move(Request.error()));
    return;
  }
  std::unique_lock Lock(Mutex);
  if (Ending || ExitAt) {
    To->reply(endingReply());
  } else if (Cur == Phase::Idle) {
    begin({std::move(*Request), std::move(To)});
  } else if (Cur == Phase::Settling && !Kept) {
    Kept.emplace(Post{std::move(*Request), std::move(To)});
  } else {
    To->reply(busyReply());
  }
}

void Service::postCancel(std::string_view Id, std::shared_ptr<Responder> To) {
  std::unique_lock Lock(Mutex);
  if (Cur == Phase::Running && Current.ResponseId == Id) {
    stopFor(std::move(To), true);
  } else {
    To->reply(errorReply(404, "not_found"sv,
                         "no run in progress has this response id"sv));
  }
}

void Service::postStopAll(std::string_view Body,
                          std::shared_ptr<Responder> To) {
  if (!trim(Body).empty()) {
    const auto Doc = JsonDoc::parse(Body);
    simdjson::dom::object Fields;
    if (!Doc || Doc->root().get(Fields) || Fields.size() != 0) {
      To->reply(errorReply(400, "invalid_value"sv,
                           "stop-all takes no body and cannot name a run"sv));
      return;
    }
  }
  std::unique_lock Lock(Mutex);
  if (active()) {
    stopFor(std::move(To), false);
  } else if (Kept) {
    dropKept(notStartedReply());
    To->reply(stoppedReply());
  } else {
    To->reply(errorReply(404, "not_found"sv, "no run is in progress"sv));
  }
}

void Service::onGone(const std::shared_ptr<Responder> &To) {
  std::unique_lock Lock(Mutex);
  if (Kept && Kept->To == To) {
    Kept.reset();
  } else if (active() && Current.From.To == To) {
    stopRun(StopReason::Gone);
  } else {
    auto &Waiters = Current.Waiters;
    Waiters.erase(
        std::remove_if(Waiters.begin(), Waiters.end(),
                       [&To](const StopWaiter &W) { return W.To == To; }),
        Waiters.end());
  }
}

std::optional<Time> Service::onTimer(Time Now) {
  std::unique_lock Lock(Mutex);
  if (ExitAt) {
    if (Now >= *ExitAt) {
      spdlog::error("the agent did not stop, so the server ends"sv);
      spdlog::default_logger()->flush();
      std::fflush(stdout);
      std::fflush(stderr);
      ::_exit(1);
    }
    return ExitAt;
  }
  std::optional<Time> Next;
  const auto IsDue = [&Next, Now](Time At) {
    if (Now >= At) {
      return true;
    }
    Next = Next ? std::min(*Next, At) : At;
    return false;
  };

  if (!Ending && StopSeen.load(std::memory_order_acquire)) {
    beginEnding();
    stopRun(StopReason::Shutdown);
  }
  if (active() && !Current.Why && IsDue(Current.Deadline)) {
    stopRun(StopReason::Deadline);
  }
  if (Engine && !ForcedAt) {
    auto Until = GuestUntil;
    if (active() && Current.Why) {
      Until = Current.StoppedAt + Serve.StopGrace;
    }
    if (Until && IsDue(*Until)) {
      Engine->stopGuest();
      ForcedAt = Now;
    }
  }
  // While the phase is Idle, no agent code runs that could be stuck.
  if (ForcedAt && Cur != Phase::Idle && IsDue(*ForcedAt + Serve.ExitGrace)) {
    ExitAt = Now + ExitPause;
    fail(AgentFailed, "the agent did not stop"sv);
    dropKept(endingReply());
    return ExitAt;
  }
  auto &Waiters = Current.Waiters;
  for (auto It = Waiters.begin(); It != Waiters.end();) {
    if (IsDue(It->Until)) {
      It->To->reply(
          errorReply(503, Unavailable, "the run did not stop in time"sv));
      It = Waiters.erase(It);
    } else {
      ++It;
    }
  }
  return Next;
}

void Service::begin(Post From) {
  Current = Run{};
  Current.Deadline = Clock::now() + From.Request.Spec.Limit;
  Current.From = std::move(From);
  EngineWake.drain();
  Cur = Phase::Starting;
  Changed.notify_all();
}

bool Service::noteStop(StopReason Why) noexcept {
  if (!active() || Current.Why) {
    return false;
  }
  Current.Why = Why;
  Current.StoppedAt = Clock::now();
  return true;
}

void Service::stopRun(StopReason Why) noexcept {
  if (!noteStop(Why)) {
    return;
  }
  if (Engine) {
    Engine->cancelCalls();
  }
  EngineWake.signal();
}

void Service::stopFor(std::shared_ptr<Responder> To, bool WantsObject) {
  Current.Waiters.push_back(
      {std::move(To), WantsObject, Clock::now() + Serve.StopWait});
  stopRun(StopReason::Caller);
}

void Service::dropKept(const HttpReply &Reply) {
  if (Kept) {
    Kept->To->reply(Reply);
    Kept.reset();
  }
}

void Service::beginEnding() {
  Ending = true;
  if (GuestUntil) {
    GuestUntil = std::min(*GuestUntil, guestLimit(Serve.StopGrace));
  }
  dropKept(endingReply());
  Server->stopAccepting();
  Changed.notify_all();
}

void Service::finish() {
  for (const auto &Waiter : Current.Waiters) {
    Waiter.To->reply(Waiter.WantsObject ? jsonReply(Current.Response->object())
                                        : stoppedReply());
  }
  Current.Waiters.clear();
  Cur = Phase::Settling;
}

void Service::finishEarly(HttpReply Reply) {
  Current.From.To->reply(std::move(Reply));
  finish();
}

void Service::finishResponse() {
  if (Current.From.Request.Stream) {
    Current.From.To->finish();
  } else {
    Current.From.To->reply(jsonReply(Current.Response->object()));
  }
  finish();
}

void Service::fail(std::string_view Code, std::string_view Message) {
  if (!active()) {
    return;
  }
  const bool Late = Current.Why == StopReason::Deadline;
  const bool Stopped = Current.Why && !Late;
  LastEnd = RunEnd{Stopped ? "cancelled"sv : "failed"sv, {}};
  if (Cur == Phase::Starting) {
    if (Stopped) {
      finishEarly(notStartedReply());
    } else if (Late) {
      finishEarly(errorReply(
          504, DeadlineCode,
          "the time limit passed before the agent accepted the run"sv));
    } else {
      finishEarly(errorReply(500, Code, Message));
    }
    return;
  }
  if (Stopped) {
    Current.Response->cancelled();
  } else if (Late) {
    Current.Response->failed(DeadlineCode, "the time limit passed"sv);
  } else {
    Current.Response->failed(Code, Message);
  }
  finishResponse();
}

std::string Service::statusJson() const {
  JsonWriter W;
  W.beginObject().key("activity"sv).beginObject().key("type"sv);
  const Post *Active = active() ? &Current.From : Kept ? &*Kept : nullptr;
  if (Active != nullptr) {
    W.string("running"sv).key("run_id"sv);
    W.string(Active->Request.Spec.Options.RunId);
  } else {
    W.string("idle"sv);
  }
  W.endObject().key("needs_input"sv).null().key("last_run"sv);
  if (LastEnd) {
    W.beginObject().key("type"sv).string(LastEnd->Type);
    if (!LastEnd->Finish.empty()) {
      W.key("finish"sv).string(LastEnd->Finish);
    }
    W.endObject();
  } else {
    W.null();
  }
  W.endObject();
  return W.take();
}

void Service::starting() {
  std::unique_lock Lock(Mutex);
  if (Current.Why) {
    Engine->cancelCalls();
  }
}

void Service::accepted() {
  std::unique_lock Lock(Mutex);
  if (Cur != Phase::Starting) {
    return;
  }
  const auto &To = Current.From.To;
  const auto &Request = Current.From.Request;
  ResponseMeta Meta;
  Meta.Id = Current.ResponseId = newResponseId();
  Meta.CreatedAt = std::chrono::duration_cast<std::chrono::seconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count();
  if (!Options.Models.empty()) {
    Meta.Model = Options.Models.front().Model;
  }
  Meta.Metadata = Request.Metadata;
  Meta.Format = Request.Format;
  ResponseBuilder::Emit Emit;
  if (Request.Stream) {
    To->startStream();
    Emit = [To](std::string Frame) { To->write(std::move(Frame)); };
  }
  Current.Response.emplace(std::move(Meta), std::move(Emit));
  Cur = Phase::Running;
  Current.Response->accepted();
}

void Service::refused(const StartError *Error) {
  std::unique_lock Lock(Mutex);
  if (Cur != Phase::Starting) {
    return;
  }
  if (Current.Why) {
    fail({}, {});
  } else {
    finishEarly(refusalReply(Error));
  }
}

void Service::event(const RunEvent &Event) {
  std::unique_lock Lock(Mutex);
  if (Cur == Phase::Running) {
    Current.Response->event(Event);
  }
}

void Service::outcome(const RunOutcome &Outcome) {
  std::unique_lock Lock(Mutex);
  if (Cur != Phase::Running) {
    return;
  }
  LastEnd = RunEnd{"replied"sv, finishName(Outcome.End.Case)};
  Current.Response->outcome(Outcome);
  finishResponse();
}

void Service::error(const RunError &Error) {
  std::unique_lock Lock(Mutex);
  if (Cur != Phase::Running) {
    return;
  }
  // The stop cancels the calls of the agent, so any error can come from it.
  if (Current.Why) {
    fail({}, {});
    return;
  }
  LastEnd = RunEnd{"failed"sv, {}};
  Current.Response->error(Error);
  finishResponse();
}

void Service::droppedOutcome() {
  std::unique_lock Lock(Mutex);
  fail(AgentFailed, "the agent dropped the outcome of the run"sv);
}

void Service::failed(const EngineError &Error) {
  spdlog::error("{}"sv, Error.Message);
  std::unique_lock Lock(Mutex);
  fail(AgentFailed, "the agent could not start"sv);
}

void Service::trapped(const ErrCode &Code) {
  spdlog::error("{} trapped: {}"sv, sanitize(Options.AgentPath), Code);
  std::unique_lock Lock(Mutex);
  fail(AgentFailed, "the agent trapped"sv);
}

void Service::deadlinePassed() {
  {
    std::unique_lock Lock(Mutex);
    noteStop(StopReason::Deadline);
  }
  Server->wake();
}

void Service::gaveUp() {
  std::unique_lock Lock(Mutex);
  fail(AgentFailed, "the agent did not stop"sv);
}

bool Service::buildEngine() {
  auto Made = AgentEngine::create(Options, Models, Session, EngineWake);
  if (!Made) {
    spdlog::error("{}"sv, Made.error().Message);
    return false;
  }
  {
    // A stop from here on reaches the engine, also while its start code runs.
    std::unique_lock Lock(Mutex);
    if (Ending || (active() && Current.Why)) {
      return false;
    }
    Engine = std::move(*Made);
    if (!active()) {
      GuestUntil = guestLimit(ToolRegistry::Deadline);
    }
  }
  Server->wake();
  const auto Started = Engine->start(Tools);
  if (!Started) {
    spdlog::error("{}"sv, Started.error().Message);
  }
  return keepEngine(Started.has_value());
}

bool Service::keepEngine(bool Usable) {
  // Outlives the lock, because its destructor can take long.
  std::unique_ptr<AgentEngine> Dead;
  std::unique_lock Lock(Mutex);
  GuestUntil.reset();
  if (Usable && !ForcedAt) {
    return true;
  }
  ForcedAt.reset();
  ExitAt.reset();
  Dead = std::move(Engine);
  return false;
}

void Service::drive() {
  if (!Engine && !buildEngine()) {
    std::unique_lock Lock(Mutex);
    fail(AgentFailed, "the agent could not start"sv);
    return;
  }
  std::unique_lock Lock(Mutex);
  const bool Stopped = Current.Why.has_value();
  if (Stopped) {
    fail({}, {});
  }
  Lock.unlock();
  if (Stopped) {
    keepEngine(true);
    return;
  }
  bool Usable = Engine->run(Current.From.Request.Spec, *this);
  Lock.lock();
  fail(AgentFailed, "the agent gave no result"sv);
  Usable = Usable && !ForcedAt;
  if (Usable) {
    GuestUntil = guestLimit(Serve.SettleTime + Serve.StopGrace);
  }
  Lock.unlock();
  Server->wake();
  keepEngine(Usable && Engine->settle(*this, Serve.SettleTime));
}

std::optional<int> Service::next() {
  std::unique_lock Lock(Mutex);
  if (Ending) {
    Cur = Phase::Idle;
    return std::nullopt;
  }
  const size_t Overdue = Tools ? Tools->overdueWorkers() : 0;
  if (Overdue != 0 && Overdue >= Serve.MaxOverdueWorkers) {
    spdlog::error("{} tool calls still run after their deadline, so the "
                  "server ends"sv,
                  Overdue);
    beginEnding();
    return 1;
  }
  if (!Engine) {
    Lock.unlock();
    // The next run tries again when this fails.
    buildEngine();
    Lock.lock();
  }
  if (Kept) {
    begin(std::move(*Kept));
    Kept.reset();
    Server->wake();
  } else {
    Cur = Phase::Idle;
  }
  return std::nullopt;
}

} // namespace

int serveAgent(const AgentOptions &Options, ServeOptions Serve,
               ModelRegistry Models, SessionStore &Session,
               const WakeSource &Stop) {
  PipeSignalScope PipeSignal;
  auto EngineWake = WakeSource::create();
  auto Quit = WakeSource::create();
  if (!EngineWake || !Quit) {
    spdlog::error("the wake sources of the server could not open"sv);
    return 1;
  }
  Service Self(Options, std::move(Serve), std::move(Models), Session,
               std::move(*EngineWake));
  if (const auto Status = Self.prepare(Stop)) {
    return *Status;
  }
  return Self.run(Stop, *Quit);
}

} // namespace Agent
} // namespace WasmEdge
