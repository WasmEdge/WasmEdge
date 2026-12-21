// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/chat.h"
#include "common/spdlog.h"
#include "core/openai.h"
#include "core/responses.h"
#include "core/text.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>

using namespace std::literals;

namespace WasmEdge {
namespace Agent {

namespace {

using Clock = std::chrono::steady_clock;

inline constexpr size_t MaxErrorBodyBytes = 1024 * 1024;
inline constexpr std::chrono::seconds ErrorBodyTime{30};

// Stops the waits of an error body read once Cap passes.
class CappedWait final : public IoWait {
public:
  CappedWait(IoWait &Inner, Clock::time_point Cap) noexcept
      : Inner(Inner), Cap(Cap) {}

  WaitResult wait(uint64_t Handle, bool Write,
                  Clock::time_point Until) noexcept override {
    if (Clock::now() >= Cap) {
      Expired = true;
      return WaitResult::Cancelled;
    }
    const WaitResult Res = Inner.wait(Handle, Write, std::min(Until, Cap));
    if (Res == WaitResult::Ready && Clock::now() >= Cap) {
      Expired = true;
      return WaitResult::Cancelled;
    }
    return Res;
  }
  bool cancelled() const noexcept override { return Inner.cancelled(); }
  std::optional<ErrCode> abortCode() const noexcept override {
    return Inner.abortCode();
  }
  bool expired() const noexcept { return Expired; }

private:
  IoWait &Inner;
  Clock::time_point Cap;
  bool Expired = false;
};

RequestError cancelledError() {
  return requestError(RequestError::Kind::Cancelled, "the call was cancelled");
}

RequestError lateError() {
  return requestError(
      RequestError::Kind::TimedOut,
      "the deadline passed before the provider accepted the request");
}

// The alias of the handle, fit for a log line.
std::string logAlias(const ModelHandle &Model) {
  return sanitize(safeText(Model.Binding.Alias, Model.Key));
}

// Logs a fallback that later calls of the alias do not repeat.
void logFallbackOnce(const ModelHandle &Model, uint16_t Status) {
  spdlog::info("model '{}': using chat completions for this call only "
               "(HTTP {})"sv,
               logAlias(Model), Status);
}

// Makes later calls of the alias use Chat Completions, and logs the first
// time.
void rememberChatOnly(const ModelHandle &Model, uint16_t Status) {
  if (!Model.ChatOnly->exchange(true, std::memory_order_acq_rel)) {
    spdlog::info("model '{}': the server does not support this Responses API "
                 "request (HTTP {}), using chat completions"sv,
                 logAlias(Model), Status);
  }
}

RequestError startError(const HttpFailure &Failure,
                        const std::optional<std::string> &Key) {
  using Kind = HttpFailure::Kind;
  switch (Failure.Case) {
  case Kind::Cancelled:
  case Kind::Aborted:
    return cancelledError();
  case Kind::Deadline:
  case Kind::TooLong:
    return requestError(RequestError::Kind::TimedOut,
                        "the deadline passed before the provider answered");
  default:
    return requestError(RequestError::Kind::TemporarilyUnavailable,
                        safeText(Failure.Detail, Key));
  }
}

struct ErrorBody {
  std::string Text;
  // False when a limit, a failure or the deadline cut the body off.
  bool Complete = false;
};

// The body of an error response, at most 1 MiB and 30 s from the head; a
// failure or the deadline ends it early, a cancel or an abort fails it.
cxx20::expected<ErrorBody, HttpFailure> errorBody(HttpExchange &Exchange,
                                                  IoWait &Wait) {
  CappedWait Capped(Wait, Clock::now() + ErrorBodyTime);
  ErrorBody Body;
  while (Body.Text.size() < MaxErrorBodyBytes) {
    auto Res = Exchange.read(Capped);
    if (!Res) {
      const auto Case = Res.error().Case;
      if (!Capped.expired() && (Case == HttpFailure::Kind::Cancelled ||
                                Case == HttpFailure::Kind::Aborted)) {
        return cxx20::unexpected(std::move(Res.error()));
      }
      break;
    }
    if (!*Res) {
      Body.Complete = true;
      break;
    }
    Body.Text += **Res;
  }
  if (Body.Text.size() > MaxErrorBodyBytes) {
    Body.Text.resize(MaxErrorBodyBytes);
  }
  return Body;
}

} // namespace

ChatCall::~ChatCall() noexcept = default;

cxx20::expected<std::unique_ptr<ChatCall>, RequestError>
ChatCall::start(std::shared_ptr<const ModelHandle> Model,
                const ChatRequest &Request, IoWait &Wait,
                Clock::time_point CallStart, HttpTimeouts Timeouts) {
  if (!Model) {
    return cxx20::unexpected(
        requestError(RequestError::Kind::Other, "no model"));
  }
  std::unique_ptr<ChatCall> Call(new ChatCall());
  Call->Model = std::move(Model);
  const ModelHandle &Handle = *Call->Model;
  // Another call can set ChatOnly at any time, so it is read once.
  bool Responses = Handle.usesResponses();
  const bool Auto = Handle.Api == OpenAIApi::Auto;
  Call->Codec =
      Responses ? makeResponsesCodec(Call->Model) : makeCodec(Call->Model);
  auto Prepared = Call->Codec->prepare(Request);
  if (!Prepared && Responses && Auto &&
      Prepared.error().Case == RequestError::Kind::Unrepresentable) {
    auto Chat = makeOpenAICodec(Call->Model);
    if (auto Other = Chat->prepare(Request)) {
      Call->Codec = std::move(Chat);
      Prepared = std::move(Other);
      Responses = false;
    }
  }
  if (!Prepared) {
    return cxx20::unexpected(std::move(Prepared.error()));
  }
  std::optional<Clock::time_point> Deadline;
  if (const auto Ms = Request.Options.Meta.DeadlineMs) {
    Deadline = CallStart + std::chrono::milliseconds(*Ms);
  }

  auto Sent = Call->send(std::move(*Prepared), Wait, Timeouts, Deadline);
  if (Sent) {
    return Call;
  }
  const uint16_t Status = Sent.error().Status;
  const Fallback Next =
      Responses && Auto
          ? responsesFallback(Handle.CustomServer, Status, Sent.error().Body)
          : Fallback::No;
  if (Next == Fallback::No) {
    return cxx20::unexpected(std::move(Sent.error().Error));
  }
  if (Wait.cancelled() || Wait.abortCode()) {
    return cxx20::unexpected(cancelledError());
  }
  if (Deadline && Clock::now() >= *Deadline) {
    return cxx20::unexpected(lateError());
  }
  // A body that was cut off can hide the code model_not_found.
  if (Next == Fallback::Remember && Sent.error().Complete) {
    rememberChatOnly(Handle, Status);
  } else if (Next != Fallback::RememberIfWorks) {
    logFallbackOnce(Handle, Status);
  }
  Call->Codec = makeOpenAICodec(Call->Model);
  Prepared = Call->Codec->prepare(Request);
  std::optional<RequestError> Failed;
  if (!Prepared) {
    Failed = std::move(Prepared.error());
  } else if (Sent = Call->send(std::move(*Prepared), Wait, Timeouts, Deadline);
             !Sent) {
    Failed = std::move(Sent.error().Error);
  }
  if (Next == Fallback::RememberIfWorks) {
    if (Failed) {
      logFallbackOnce(Handle, Status);
    } else {
      rememberChatOnly(Handle, Status);
    }
  }
  if (Failed) {
    return cxx20::unexpected(std::move(*Failed));
  }
  return Call;
}

cxx20::expected<void, ChatCall::Refusal>
ChatCall::send(PreparedRequest Request, IoWait &Wait, HttpTimeouts Timeouts,
               std::optional<Clock::time_point> Deadline) {
  const auto Failed = [](RequestError Error) {
    return cxx20::unexpected(Refusal{std::move(Error), 0, {}, false});
  };
  Prepared = std::move(Request);
  const auto &Key = Model->Key;
  {
    const HttpRequest &Http = Prepared.Http;
    if (auto Encoded = encodeRequest(
            HttpRequest{Http.Method, Http.Target, Http.Headers, {}});
        !Encoded) {
      return Failed(requestError(RequestError::Kind::Other,
                                 safeText(Encoded.error(), Key)));
    }
  }
  if (Deadline && Clock::now() >= *Deadline) {
    return Failed(lateError());
  }

  auto Started = HttpExchange::start(Prepared.Http, Wait, Timeouts, Deadline);
  std::string().swap(Prepared.Http.Body);
  if (!Started) {
    return Failed(startError(Started.error(), Key));
  }
  const ResponseHead &Head = (*Started)->head();
  if (Head.Status < 200 || Head.Status > 299) {
    auto Body = errorBody(**Started, Wait);
    (*Started)->close();
    if (!Body) {
      return Failed(startError(Body.error(), Key));
    }
    auto Error = Codec->classify(Head, Body->Text);
    return cxx20::unexpected(Refusal{std::move(Error), Head.Status,
                                     std::move(Body->Text), Body->Complete});
  }
  Exchange = std::move(*Started);
  Decoder = Codec->decoder(Prepared);
  return {};
}

void ChatCall::end(
    cxx20::expected<Completion, GenerationError> Outcome) noexcept {
  if (Exchange) {
    Exchange->close();
  }
  if (!Result) {
    Result.emplace(std::move(Outcome));
  }
}

void ChatCall::fail(const HttpFailure &Failure) {
  using Kind = HttpFailure::Kind;
  switch (Failure.Case) {
  case Kind::Cancelled:
    end(cxx20::unexpected(generationError(GenerationError::Kind::Cancelled,
                                          "the call was cancelled")));
    return;
  case Kind::Aborted:
    Abort = Failure.Code;
    end(cxx20::unexpected(generationError(GenerationError::Kind::Cancelled,
                                          "the call was cancelled")));
    return;
  case Kind::Deadline:
  case Kind::TooLong:
    end(cxx20::unexpected(
        generationError(GenerationError::Kind::TimedOut,
                        safeText(Failure.Detail, Model->Key))));
    return;
  default:
    end(Decoder->finish(false));
    return;
  }
}

std::optional<std::vector<Chunk>> ChatCall::next(IoWait &Wait) {
  auto Cancelled = [this]() {
    end(cxx20::unexpected(generationError(GenerationError::Kind::Cancelled,
                                          "the call was cancelled")));
  };
  std::vector<Chunk> Out;
  while (!Result) {
    if (Cancel.load(std::memory_order_acquire)) {
      Cancelled();
      break;
    }
    auto Bytes = Exchange->read(Wait);
    if (Cancel.load(std::memory_order_acquire)) {
      Cancelled();
      break;
    }
    if (!Bytes) {
      fail(Bytes.error());
      break;
    }
    if (!*Bytes) {
      if (!SawEvent) {
        end(cxx20::unexpected(
            generationError(GenerationError::Kind::Other,
                            "the provider reply is not an event stream")));
      } else {
        end(Decoder->finish(true));
      }
      break;
    }
    std::vector<SseEvent> Events;
    if (auto Res = Parser.feed(**Bytes, Events); !Res) {
      end(cxx20::unexpected(generationError(
          GenerationError::Kind::Other, safeText(Res.error(), Model->Key))));
      break;
    }
    for (const auto &Event : Events) {
      SawEvent = true;
      if (auto Res = Decoder->onEvent(Event, Out); !Res) {
        end(cxx20::unexpected(std::move(Res.error())));
        break;
      }
      if (Decoder->done()) {
        end(Decoder->finish(true));
        break;
      }
    }
    if (!Out.empty()) {
      break;
    }
  }
  if (Out.empty()) {
    return std::nullopt;
  }
  if (!Prepared.Adaptations.empty()) {
    Out.front().Adaptations = std::move(Prepared.Adaptations);
    Prepared.Adaptations.clear();
  }
  return Out;
}

cxx20::expected<Completion, GenerationError> ChatCall::outcome() const {
  if (!Result) {
    return cxx20::unexpected(generationError(GenerationError::Kind::Other,
                                             "the reply has not finished yet"));
  }
  return *Result;
}

void ChatCall::cancel() noexcept {
  Cancel.store(true, std::memory_order_release);
}

std::optional<ErrCode> ChatCall::abortCode() const noexcept { return Abort; }

const std::set<std::string> &ChatCall::wrappedTools() const noexcept {
  return Prepared.FreeformTools;
}

} // namespace Agent
} // namespace WasmEdge
