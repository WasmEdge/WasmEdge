// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "host/wasi/p2/http.h"

#include "common/spdlog.h"
#include "host/wasi/component/clocks.h"
#include "host/wasi/component/node.h"
#include "host/wasi/component/result.h"

#include <algorithm>
#include <chrono>
#include <memory>
#include <string>
#include <utility>

using namespace std::literals;

namespace WasmEdge {
namespace Host {
namespace WasiP2 {

namespace {

// The bytes an outgoing body holds before its writer has to wait.
constexpr uint64_t BodyWindow = 65536;

template <typename T>
WasiComponent::HttpResult<T> fail(WasiComponent::HttpError Err) noexcept {
  return Unexpected<WasiComponent::HttpError>(std::move(Err));
}

template <typename T>
Expected<T, WasiComponent::HeaderError>
fail(WasiComponent::HeaderError Err) noexcept {
  return Unexpected<WasiComponent::HeaderError>(Err);
}

// The `error` of `wasi:io` a body fails with for Err.
IoError getBodyError(const WasiComponent::HttpError &Err, std::string Message) {
  IoError Error{__WASI_ERRNO_IO, std::move(Message)};
  Error.HttpKind = Err.Kind;
  Error.HttpNumber = Err.Number;
  return Error;
}

// Go on with the response of a server that Body belongs to, once it started;
// false while its connection takes no more of what waits.
bool sendStarted(HttpHost &Http, const OutgoingBody &Body) noexcept {
  const ResponseOutparam *Param = Http.Outparams.get(Body.ParamRep);
  return Param == nullptr || Param->Status == ResponseOutparamState::Head ||
         Http.sendResponse(Body.ParamRep);
}

// An output stream that appends to the outgoing body BodyRep names.
class BodyOutputStream : public OutputStream {
public:
  BodyOutputStream(HttpHost &HostHttp, uint64_t Rep) noexcept
      : Http(HostHttp), BodyRep(Rep) {}
  bool isReady() noexcept override {
    const OutgoingBody *Body = Http.OutgoingBodies.get(BodyRep);
    return !Body || Body->IsFinished || Body->IsClosed ||
           Body->Data.size() < BodyWindow;
  }
  void addInterest(std::optional<std::chrono::steady_clock::time_point> &Until,
                   std::vector<PollEntry> &Entries) noexcept override {
    // The body of a response waits for its client; a request has its task.
    const OutgoingBody *Body = Http.OutgoingBodies.get(BodyRep);
    const ResponseOutparam *Param =
        Body != nullptr ? Http.Outparams.get(Body->ParamRep) : nullptr;
    if (Param == nullptr || !Param->Conn || !Param->Deadline) {
      return;
    }
    if (auto Handle = Param->Conn->getNode().getNativeHandler()) {
      Entries.push_back(
          PollEntry{*Handle, Param->Conn->isWriteWanted(), false});
    }
    Until = Until.has_value() ? std::min(*Until, *Param->Deadline)
                              : *Param->Deadline;
  }
  StreamResult<uint64_t> checkWrite() noexcept override {
    const OutgoingBody *Body = Http.OutgoingBodies.get(BodyRep);
    if (!Body || Body->IsFinished || Body->IsClosed) {
      return Unexpected<std::optional<IoError>>(std::nullopt);
    }
    return BodyWindow - std::min<uint64_t>(Body->Data.size(), BodyWindow);
  }
  StreamResult<Runtime::Component::WitUnit>
  write(Span<const uint8_t> Data) noexcept override {
    OutgoingBody *Body = Http.OutgoingBodies.get(BodyRep);
    if (!Body || Body->IsFinished || Body->IsClosed) {
      return Unexpected<std::optional<IoError>>(std::nullopt);
    }
    Body->Written += Data.size();
    // Bytes beyond the declared length count and do not leave: the stream is
    // closed after them, and the body cannot finish.
    if (Body->Length && Body->Written > *Body->Length) {
      Body->IsClosed = true;
      WasiComponent::HttpError Err(
          Body->IsResponse ? WasiComponent::HttpErrorKind::HttpResponseBodySize
                           : WasiComponent::HttpErrorKind::HttpRequestBodySize);
      Err.Number = Body->Written;
      return Unexpected<std::optional<IoError>>(
          getBodyError(Err, "body longer than its content-length"));
    }
    Body->Data.insert(Body->Data.end(), Data.begin(), Data.end());
    return Runtime::Component::WitUnit{};
  }
  StreamResult<Runtime::Component::WitUnit> flush() noexcept override {
    const OutgoingBody *Body = Http.OutgoingBodies.get(BodyRep);
    if (!Body || Body->IsFinished || Body->IsClosed) {
      return Unexpected<std::optional<IoError>>(std::nullopt);
    }
    return Runtime::Component::WitUnit{};
  }
  bool drain() noexcept override {
    const OutgoingBody *Body = Http.OutgoingBodies.get(BodyRep);
    return Body != nullptr && !sendStarted(Http, *Body);
  }

private:
  HttpHost &Http;
  uint64_t BodyRep;
};

// An input stream over the incoming body BodyRep names, closed at its end.
class BodyInputStream : public InputStream {
public:
  BodyInputStream(HttpHost &HostHttp, uint64_t Rep) noexcept
      : Http(HostHttp), BodyRep(Rep) {}
  bool isReady() noexcept override {
    WasiComponent::IncomingBody *Body = Http.IncomingBodies.get(BodyRep);
    return !Body || Body->receive();
  }
  void addInterest(std::optional<std::chrono::steady_clock::time_point> &Until,
                   std::vector<PollEntry> &Entries) noexcept override {
    if (const WasiComponent::IncomingBody *Body =
            Http.IncomingBodies.get(BodyRep)) {
      Body->addInterest(Until, Entries);
    }
  }
  StreamResult<std::vector<uint8_t>> read(uint64_t Len) noexcept override {
    WasiComponent::IncomingBody *Body = Http.IncomingBodies.get(BodyRep);
    if (!Body) {
      return Unexpected<std::optional<IoError>>(std::nullopt);
    }
    if (!Body->receive()) {
      return std::vector<uint8_t>();
    }
    if (Body->Offset < Body->Data.size()) {
      const size_t Count = static_cast<size_t>(
          std::min<uint64_t>(Len, Body->Data.size() - Body->Offset));
      std::vector<uint8_t> Bytes(
          Body->Data.begin() + static_cast<std::ptrdiff_t>(Body->Offset),
          Body->Data.begin() +
              static_cast<std::ptrdiff_t>(Body->Offset + Count));
      Body->Offset += Count;
      return Bytes;
    }
    // A failure is told once; the stream is closed after it.
    if (Body->Failure && !IsFailureTold) {
      IsFailureTold = true;
      return Unexpected<std::optional<IoError>>(
          getBodyError(*Body->Failure, "the body did not arrive"));
    }
    return Unexpected<std::optional<IoError>>(std::nullopt);
  }

private:
  HttpHost &Http;
  uint64_t BodyRep;
  bool IsFailureTold = false;
};

// A pollable over the future FutureRep names, ready once it has a result.
class FutureIncomingResponseSource : public PollSource {
public:
  FutureIncomingResponseSource(HttpHost &HostHttp, uint64_t Rep) noexcept
      : Http(HostHttp), FutureRep(Rep) {}
  bool isReady() noexcept override {
    const FutureIncomingResponse *Future =
        Http.FutureIncomingResponses.get(FutureRep);
    return Future == nullptr || Future->Result.has_value();
  }
  void addInterest(std::optional<std::chrono::steady_clock::time_point> &,
                   std::vector<PollEntry> &) noexcept override {}

private:
  HttpHost &Http;
  uint64_t FutureRep;
};

// A pollable over the future trailers FutureRep names, ready once the body
// reached its end.
class FutureTrailersSource : public PollSource {
public:
  FutureTrailersSource(HttpHost &HostHttp, uint64_t Rep) noexcept
      : Http(HostHttp), FutureRep(Rep) {}
  bool isReady() noexcept override {
    FutureTrailers *Future = Http.FutureTrailersTable.get(FutureRep);
    return Future == nullptr || !Future->Body || Future->Body->drain();
  }
  void addInterest(std::optional<std::chrono::steady_clock::time_point> &Until,
                   std::vector<PollEntry> &Entries) noexcept override {
    if (const FutureTrailers *Future = Http.FutureTrailersTable.get(FutureRep);
        Future != nullptr && Future->Body) {
      Future->Body->addInterest(Until, Entries);
    }
  }

private:
  HttpHost &Http;
  uint64_t FutureRep;
};

} // namespace

Expect<void> HttpHost::runExchange(Runtime::Component::CallingFrame &Frame,
                                   uint64_t Rep) {
  FutureIncomingResponse *Future = FutureIncomingResponses.get(Rep);
  if (Future == nullptr) {
    return {};
  }
  // The future may be dropped while the exchange parks, and its body with it.
  const OutgoingRequest Request = Future->Request;
  const WasiComponent::RequestOptions Timeouts = Future->Options;
  const uint64_t BodyRep = Request.BodyRep;
  auto SetResult = [this, Rep,
                    BodyRep](WasiComponent::HttpResult<
                             std::unique_ptr<WasiComponent::IncomingResponse>>
                                 Res) {
    if (OutgoingBody *Body = OutgoingBodies.get(BodyRep)) {
      Body->IsClosed = true;
      Body->Data.clear();
    }
    if (FutureIncomingResponse *Waiting = FutureIncomingResponses.get(Rep)) {
      Waiting->Result = std::move(Res);
    }
  };

  // The exchange is given up once the guest dropped its future.
  const std::function<bool()> IsDropped = [this, Rep]() {
    return FutureIncomingResponses.get(Rep) == nullptr;
  };

  // A body with a known length goes out as it is, another one in chunks.
  auto Declared = Request.Headers.getContentLength();
  if (!Declared) {
    SetResult(fail<std::unique_ptr<WasiComponent::IncomingResponse>>(
        std::move(Declared.error())));
    return {};
  }
  std::optional<uint64_t> Length = *Declared;
  if (const OutgoingBody *Body = OutgoingBodies.get(BodyRep); !Body) {
    Length = Length.value_or(0);
  } else if (!Length && Body->IsFinished && !Body->Trailers) {
    Length = Body->Written;
  }
  EXPECTED_TRY(auto Conn, WasiComponent::sendHttp11(Frame, Request, Length,
                                                    Timeouts, IsDropped));
  if (Frame.isCancelled() || IsDropped()) {
    return {};
  }
  if (!Conn) {
    SetResult(fail<std::unique_ptr<WasiComponent::IncomingResponse>>(
        std::move(Conn.error())));
    return {};
  }

  // The body goes out as the guest writes it, also behind a response that
  // came first; the time for the first byte of the response runs from here.
  const auto FirstByte =
      WasiComponent::getHttpDeadline(Timeouts.FirstByteTimeout);
  const bool IsHeadRequest = Request.ReqMethod.getText() == "HEAD";
  const std::function<bool()> HasEvent = [this, BodyRep]() {
    const OutgoingBody *Body = OutgoingBodies.get(BodyRep);
    return Body == nullptr || !Body->Data.empty() || Body->IsFinished ||
           Body->IsDropped;
  };
  std::string Head;
  bool HasReply = false;
  bool IsSending = true;
  while (IsSending && OutgoingBodies.get(BodyRep) != nullptr) {
    OutgoingBody *Body = OutgoingBodies.get(BodyRep);
    std::vector<uint8_t> Piece;
    if (!Body->Data.empty()) {
      Piece.swap(Body->Data);
      if (!Length) {
        Piece = WasiComponent::encodeChunk(Piece);
      }
    } else if (Body->IsFinished) {
      IsSending = false;
      if (Length) {
        if (Body->Trailers && !HasReply) {
          SetResult(fail<std::unique_ptr<WasiComponent::IncomingResponse>>(
              WasiComponent::HttpErrorKind::HttpProtocolError));
          return {};
        }
        break;
      }
      auto Last = WasiComponent::encodeLastChunk(Body->Trailers);
      if (!Last) {
        if (!HasReply) {
          SetResult(fail<std::unique_ptr<WasiComponent::IncomingResponse>>(
              std::move(Last.error())));
          return {};
        }
        break;
      }
      Piece.assign(Last->begin(), Last->end());
    } else if (Body->IsDropped) {
      // Dropped before it was finished: the body is not whole.
      if (!HasReply) {
        SetResult(fail<std::unique_ptr<WasiComponent::IncomingResponse>>(
            WasiComponent::HttpError(
                WasiComponent::HttpErrorKind::InternalError,
                "the request body was dropped")));
        return {};
      }
      break;
    } else if (HasReply) {
      EXPECTED_TRY(Frame.waitUntil(HasEvent));
      if (Frame.isCancelled()) {
        return {};
      }
      continue;
    } else {
      // Nothing to send: the response may come before the body ends.
      EXPECTED_TRY(
          auto Reply,
          WasiComponent::receiveHttp11(
              Frame, *Conn, IsHeadRequest, Timeouts, FirstByte,
              [&IsDropped, &HasEvent]() { return IsDropped() || HasEvent(); },
              Head));
      if (Frame.isCancelled() || IsDropped()) {
        return {};
      }
      if (!Reply && HasEvent()) {
        continue;
      }
      if (!Reply) {
        SetResult(std::move(Reply));
        return {};
      }
      // The body stays open behind the response, and goes with the exchange.
      FutureIncomingResponses.get(Rep)->Result = std::move(Reply);
      if (OutgoingBody *Open = OutgoingBodies.get(BodyRep)) {
        Open->HasExchange = true;
      }
      HasReply = true;
      continue;
    }
    EXPECTED_TRY(auto Sent,
                 WasiComponent::connSend(Frame, **Conn, Piece,
                                         HasReply ? std::nullopt
                                                  : std::optional(FirstByte),
                                         HasReply ? nullptr : IsDropped));
    if (Frame.isCancelled() || (!HasReply && IsDropped())) {
      return {};
    }
    // A server may answer and stop reading: its response is read below.
    if (!Sent) {
      if (Sent.error() == __WASI_ERRNO_TIMEDOUT) {
        SetResult(fail<std::unique_ptr<WasiComponent::IncomingResponse>>(
            WasiComponent::HttpErrorKind::ConnectionReadTimeout));
        return {};
      }
      break;
    }
  }
  if (HasReply) {
    // The body ends with the exchange, and goes once its future is gone.
    if (FutureIncomingResponses.get(Rep) == nullptr) {
      OutgoingBodies.remove(BodyRep);
    } else if (OutgoingBody *Body = OutgoingBodies.get(BodyRep)) {
      Body->HasExchange = false;
      Body->IsClosed = true;
      Body->Data.clear();
    }
    return {};
  }
  if (IsDropped()) {
    return {};
  }
  EXPECTED_TRY(auto Reply, WasiComponent::receiveHttp11(
                               Frame, std::move(*Conn), IsHeadRequest, Timeouts,
                               FirstByte, IsDropped, Head));
  if (!Frame.isCancelled()) {
    SetResult(std::move(Reply));
  }
  return {};
}

bool HttpHost::sendResponse(uint64_t Rep) noexcept {
  ResponseOutparam *Param = Outparams.get(Rep);
  if (Param == nullptr || !Param->Conn || !Param->Response ||
      !*Param->Response || Param->Status == ResponseOutparamState::Failed) {
    return true;
  }
  const OutgoingResponse &Response = **Param->Response;
  OutgoingBody *Body = OutgoingBodies.get(Response.BodyRep);
  const bool IsBare = Param->IsHead || Response.StatusCode < 200 ||
                      Response.StatusCode == 204 || Response.StatusCode == 304;
  while (true) {
    // What the connection did not take yet goes first.
    size_t Offset = 0;
    while (Offset < Param->Outbox.size()) {
      auto Sent =
          Param->Conn->send(Span<const uint8_t>(Param->Outbox).subspan(Offset));
      if (Sent && *Sent > 0) {
        Offset += *Sent;
        continue;
      }
      if (!Sent && WasiComponent::isPending(Sent.error())) {
        // The client is given up once it took nothing for its time.
        if (Offset > 0 || !Param->Deadline) {
          Param->Deadline =
              WasiComponent::getSteadyDeadline(Param->BetweenBytes);
        }
        if (std::chrono::steady_clock::now() < *Param->Deadline) {
          Param->Outbox.erase(Param->Outbox.begin(),
                              Param->Outbox.begin() +
                                  static_cast<std::ptrdiff_t>(Offset));
          return false;
        }
      }
      Param->Status = ResponseOutparamState::Failed;
      break;
    }
    Param->Outbox.clear();
    Param->Deadline.reset();
    switch (Param->Status) {
    case ResponseOutparamState::Head: {
      // Length fields that disagree, or a length no body will meet, make no
      // response: nothing goes out, and the server answers for itself.
      const auto Declared = Response.Headers.getContentLength();
      if (!Declared ||
          (!IsBare && Declared->value_or(0) != 0 &&
           (Body == nullptr || (Body->IsDropped && !Body->IsFinished)))) {
        if (Body != nullptr) {
          Body->IsClosed = true;
        }
        return true;
      }
      // A body that is whole has a length; another goes out in chunks.
      const bool IsDeclared = Declared->has_value();
      const bool IsWhole =
          Body == nullptr || (Body->IsFinished && !Body->Trailers);
      Param->IsChunked = !IsBare && !IsDeclared && !IsWhole;
      std::optional<uint64_t> Length;
      if (!IsBare && !IsDeclared && IsWhole) {
        Length = Body != nullptr ? Body->Written : 0;
      }
      const std::string Head = WasiComponent::encodeHttp11Response(
          Response.StatusCode, Response.Headers, Length, Param->IsChunked);
      Param->Outbox.assign(Head.begin(), Head.end());
      Param->Status = ResponseOutparamState::Body;
      break;
    }
    case ResponseOutparamState::Body:
      if (Body == nullptr) {
        Param->Status = ResponseOutparamState::Done;
      } else if (!Body->Data.empty()) {
        std::vector<uint8_t> Piece;
        Piece.swap(Body->Data);
        if (!IsBare) {
          Param->Outbox = Param->IsChunked ? WasiComponent::encodeChunk(Piece)
                                           : std::move(Piece);
        }
      } else if (Body->IsFinished) {
        if (Param->IsChunked) {
          if (auto Last = WasiComponent::encodeLastChunk(Body->Trailers)) {
            Param->Outbox.assign(Last->begin(), Last->end());
          } else {
            Param->Status = ResponseOutparamState::Failed;
            break;
          }
        }
        Param->Status = ResponseOutparamState::Queued;
      } else if (Body->IsDropped) {
        // A body that was let go before its end is not whole.
        Param->Status = ResponseOutparamState::Failed;
      } else {
        return true;
      }
      break;
    case ResponseOutparamState::Queued:
      Param->Status = ResponseOutparamState::Done;
      break;
    case ResponseOutparamState::Done:
      return true;
    case ResponseOutparamState::Failed:
      // The handler learns from its stream that nobody takes the body.
      if (Body != nullptr) {
        Body->IsClosed = true;
      }
      return true;
    }
  }
}

Expect<Runtime::Component::Own<WasiComponent::Fields>>
FieldsNew::body(Runtime::Component::CallingFrame &) {
  return Runtime::Component::Own<WasiComponent::Fields>{
      Http.FieldsTable.add(std::make_unique<WasiComponent::Fields>())};
}

Expect<Expected<Runtime::Component::Own<WasiComponent::Fields>,
                WasiComponent::HeaderError>>
FieldsFromList::body(
    Runtime::Component::CallingFrame &,
    std::vector<std::tuple<std::string, std::vector<uint8_t>>> Entries) {
  auto Fields = std::make_unique<WasiComponent::Fields>();
  for (auto &[Name, Value] : Entries) {
    if (auto Res = Fields->append(std::move(Name), std::move(Value)); !Res) {
      if (Res.error() == WasiComponent::HeaderError::SizeExceeded) {
        spdlog::error(ErrCode::Value::HostFuncError);
        spdlog::error("    a fields grows beyond its size limit"sv);
        return Unexpect(ErrCode::Value::HostFuncError);
      }
      return fail<Runtime::Component::Own<WasiComponent::Fields>>(Res.error());
    }
  }
  return Expected<Runtime::Component::Own<WasiComponent::Fields>,
                  WasiComponent::HeaderError>(
      Runtime::Component::Own<WasiComponent::Fields>{
          Http.FieldsTable.add(std::move(Fields))});
}

Expect<std::vector<std::vector<uint8_t>>>
FieldsGet::body(Runtime::Component::CallingFrame &,
                Runtime::Component::Borrow<WasiComponent::Fields> Self,
                std::string Name) {
  auto *Fields = Http.FieldsTable.get(Self.Rep);
  if (!Fields) {
    return std::vector<std::vector<uint8_t>>{};
  }
  return Fields->get(Name);
}

Expect<bool>
FieldsHas::body(Runtime::Component::CallingFrame &,
                Runtime::Component::Borrow<WasiComponent::Fields> Self,
                std::string Name) {
  auto *Fields = Http.FieldsTable.get(Self.Rep);
  return Fields && Fields->has(Name);
}

Expect<Expected<Runtime::Component::WitUnit, WasiComponent::HeaderError>>
FieldsSet::body(Runtime::Component::CallingFrame &,
                Runtime::Component::Borrow<WasiComponent::Fields> Self,
                std::string Name, std::vector<std::vector<uint8_t>> Values) {
  auto *Fields = Http.FieldsTable.get(Self.Rep);
  if (!Fields) {
    return fail<Runtime::Component::WitUnit>(
        WasiComponent::HeaderError::Immutable);
  }
  if (auto Res = Fields->set(Name, std::move(Values)); !Res) {
    if (Res.error() == WasiComponent::HeaderError::SizeExceeded) {
      spdlog::error(ErrCode::Value::HostFuncError);
      spdlog::error("    a fields grows beyond its size limit"sv);
      return Unexpect(ErrCode::Value::HostFuncError);
    }
    return fail<Runtime::Component::WitUnit>(Res.error());
  }
  return Expected<Runtime::Component::WitUnit, WasiComponent::HeaderError>(
      Runtime::Component::WitUnit{});
}

Expect<Expected<Runtime::Component::WitUnit, WasiComponent::HeaderError>>
FieldsDelete::body(Runtime::Component::CallingFrame &,
                   Runtime::Component::Borrow<WasiComponent::Fields> Self,
                   std::string Name) {
  auto *Fields = Http.FieldsTable.get(Self.Rep);
  if (!Fields) {
    return fail<Runtime::Component::WitUnit>(
        WasiComponent::HeaderError::Immutable);
  }
  if (auto Res = Fields->remove(Name); !Res) {
    return fail<Runtime::Component::WitUnit>(Res.error());
  }
  return Expected<Runtime::Component::WitUnit, WasiComponent::HeaderError>(
      Runtime::Component::WitUnit{});
}

Expect<Expected<Runtime::Component::WitUnit, WasiComponent::HeaderError>>
FieldsAppend::body(Runtime::Component::CallingFrame &,
                   Runtime::Component::Borrow<WasiComponent::Fields> Self,
                   std::string Name, std::vector<uint8_t> Value) {
  auto *Fields = Http.FieldsTable.get(Self.Rep);
  if (!Fields) {
    return fail<Runtime::Component::WitUnit>(
        WasiComponent::HeaderError::Immutable);
  }
  if (auto Res = Fields->append(std::move(Name), std::move(Value)); !Res) {
    if (Res.error() == WasiComponent::HeaderError::SizeExceeded) {
      spdlog::error(ErrCode::Value::HostFuncError);
      spdlog::error("    a fields grows beyond its size limit"sv);
      return Unexpect(ErrCode::Value::HostFuncError);
    }
    return fail<Runtime::Component::WitUnit>(Res.error());
  }
  return Expected<Runtime::Component::WitUnit, WasiComponent::HeaderError>(
      Runtime::Component::WitUnit{});
}

Expect<std::vector<std::tuple<std::string, std::vector<uint8_t>>>>
FieldsEntries::body(Runtime::Component::CallingFrame &,
                    Runtime::Component::Borrow<WasiComponent::Fields> Self) {
  std::vector<std::tuple<std::string, std::vector<uint8_t>>> Entries;
  if (auto *Fields = Http.FieldsTable.get(Self.Rep)) {
    for (const auto &[Name, Value] : Fields->Entries) {
      Entries.emplace_back(Name, Value);
    }
  }
  return Entries;
}

Expect<Runtime::Component::Own<WasiComponent::Fields>>
FieldsClone::body(Runtime::Component::CallingFrame &,
                  Runtime::Component::Borrow<WasiComponent::Fields> Self) {
  auto Copy = std::make_unique<WasiComponent::Fields>();
  if (auto *Fields = Http.FieldsTable.get(Self.Rep)) {
    Copy->Entries = Fields->Entries;
  }
  return Runtime::Component::Own<WasiComponent::Fields>{
      Http.FieldsTable.add(std::move(Copy))};
}

Expect<WasiComponent::Method> IncomingRequestMethod::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<WasiComponent::IncomingRequest> Self) {
  auto *Request = Http.IncomingRequests.get(Self.Rep);
  return Request ? Request->ReqMethod : WasiComponent::Method{};
}

Expect<std::optional<std::string>> IncomingRequestPathWithQuery::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<WasiComponent::IncomingRequest> Self) {
  auto *Request = Http.IncomingRequests.get(Self.Rep);
  return Request ? Request->PathWithQuery : std::optional<std::string>{};
}

Expect<std::optional<WasiComponent::Scheme>> IncomingRequestScheme::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<WasiComponent::IncomingRequest> Self) {
  auto *Request = Http.IncomingRequests.get(Self.Rep);
  return Request ? Request->ReqScheme : std::optional<WasiComponent::Scheme>{};
}

Expect<std::optional<std::string>> IncomingRequestAuthority::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<WasiComponent::IncomingRequest> Self) {
  auto *Request = Http.IncomingRequests.get(Self.Rep);
  return Request ? Request->Authority : std::optional<std::string>{};
}

Expect<Runtime::Component::Own<WasiComponent::Fields>>
IncomingRequestHeaders::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<WasiComponent::IncomingRequest> Self) {
  auto *Request = Http.IncomingRequests.get(Self.Rep);
  return Runtime::Component::Own<WasiComponent::Fields>{
      Http.FieldsTable.add(WasiComponent::Fields::newImmutableCopy(
          Request ? &Request->Headers : nullptr))};
}

Expect<Expected<Runtime::Component::Own<WasiComponent::IncomingBody>,
                Runtime::Component::WitUnit>>
IncomingRequestConsume::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<WasiComponent::IncomingRequest> Self) {
  auto *Request = Http.IncomingRequests.get(Self.Rep);
  if (!Request || !Request->Body) {
    return WasiComponent::failUnit<
        Runtime::Component::Own<WasiComponent::IncomingBody>>();
  }
  return Expected<Runtime::Component::Own<WasiComponent::IncomingBody>,
                  Runtime::Component::WitUnit>(
      Runtime::Component::Own<WasiComponent::IncomingBody>{
          Http.IncomingBodies.add(std::move(Request->Body))});
}

Expect<Runtime::Component::Own<OutgoingRequest>> OutgoingRequestNew::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Own<WasiComponent::Fields> Headers) {
  auto Request = std::make_unique<OutgoingRequest>();
  if (auto Taken = Http.FieldsTable.remove(Headers.Rep)) {
    Request->Headers = std::move(*Taken);
  }
  Request->Headers.IsImmutable = true;
  return Runtime::Component::Own<OutgoingRequest>{
      Http.OutgoingRequests.add(std::move(Request))};
}

Expect<Expected<Runtime::Component::Own<OutgoingBody>,
                Runtime::Component::WitUnit>>
OutgoingRequestBody::body(Runtime::Component::CallingFrame &,
                          Runtime::Component::Borrow<OutgoingRequest> Self) {
  auto *Request = Http.OutgoingRequests.get(Self.Rep);
  if (!Request || Request->BodyRep != 0) {
    return WasiComponent::failUnit<Runtime::Component::Own<OutgoingBody>>();
  }
  auto Body = std::make_unique<OutgoingBody>();
  if (auto Length = Request->Headers.getContentLength()) {
    Body->Length = *Length;
  }
  Request->BodyRep = Http.OutgoingBodies.add(std::move(Body));
  return Expected<Runtime::Component::Own<OutgoingBody>,
                  Runtime::Component::WitUnit>(
      Runtime::Component::Own<OutgoingBody>{Request->BodyRep});
}

Expect<WasiComponent::Method>
OutgoingRequestMethod::body(Runtime::Component::CallingFrame &,
                            Runtime::Component::Borrow<OutgoingRequest> Self) {
  auto *Request = Http.OutgoingRequests.get(Self.Rep);
  return Request ? Request->ReqMethod : WasiComponent::Method{};
}

Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
OutgoingRequestSetMethod::body(Runtime::Component::CallingFrame &,
                               Runtime::Component::Borrow<OutgoingRequest> Self,
                               WasiComponent::Method NewMethod) {
  auto *Request = Http.OutgoingRequests.get(Self.Rep);
  if (!Request || (NewMethod.Kind == WasiComponent::MethodKind::Other &&
                   !WasiComponent::Method::isValidName(NewMethod.Name))) {
    return WasiComponent::failUnit<Runtime::Component::WitUnit>();
  }
  Request->ReqMethod = std::move(NewMethod);
  return Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>(
      Runtime::Component::WitUnit{});
}

Expect<std::optional<std::string>> OutgoingRequestPathWithQuery::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<OutgoingRequest> Self) {
  auto *Request = Http.OutgoingRequests.get(Self.Rep);
  return Request ? Request->PathWithQuery : std::optional<std::string>{};
}

Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
OutgoingRequestSetPathWithQuery::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<OutgoingRequest> Self,
    std::optional<std::string> PathWithQuery) {
  auto *Request = Http.OutgoingRequests.get(Self.Rep);
  if (!Request) {
    return WasiComponent::failUnit<Runtime::Component::WitUnit>();
  }
  if (PathWithQuery &&
      !WasiComponent::RequestHead::isValidPathWithQuery(*PathWithQuery)) {
    return WasiComponent::failUnit<Runtime::Component::WitUnit>();
  }
  Request->PathWithQuery = std::move(PathWithQuery);
  return Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>(
      Runtime::Component::WitUnit{});
}

Expect<std::optional<WasiComponent::Scheme>>
OutgoingRequestScheme::body(Runtime::Component::CallingFrame &,
                            Runtime::Component::Borrow<OutgoingRequest> Self) {
  auto *Request = Http.OutgoingRequests.get(Self.Rep);
  return Request ? Request->ReqScheme : std::optional<WasiComponent::Scheme>{};
}

Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
OutgoingRequestSetScheme::body(Runtime::Component::CallingFrame &,
                               Runtime::Component::Borrow<OutgoingRequest> Self,
                               std::optional<WasiComponent::Scheme> NewScheme) {
  auto *Request = Http.OutgoingRequests.get(Self.Rep);
  if (!Request) {
    return WasiComponent::failUnit<Runtime::Component::WitUnit>();
  }
  if (NewScheme && NewScheme->Kind == WasiComponent::SchemeKind::Other &&
      !WasiComponent::Scheme::isValidName(NewScheme->Name)) {
    return WasiComponent::failUnit<Runtime::Component::WitUnit>();
  }
  Request->ReqScheme = std::move(NewScheme);
  return Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>(
      Runtime::Component::WitUnit{});
}

Expect<std::optional<std::string>> OutgoingRequestAuthority::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<OutgoingRequest> Self) {
  auto *Request = Http.OutgoingRequests.get(Self.Rep);
  return Request ? Request->Authority : std::optional<std::string>{};
}

Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
OutgoingRequestSetAuthority::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<OutgoingRequest> Self,
    std::optional<std::string> Authority) {
  auto *Request = Http.OutgoingRequests.get(Self.Rep);
  if (!Request) {
    return WasiComponent::failUnit<Runtime::Component::WitUnit>();
  }
  if (Authority && !WasiComponent::RequestHead::isValidAuthority(*Authority)) {
    return WasiComponent::failUnit<Runtime::Component::WitUnit>();
  }
  Request->Authority = std::move(Authority);
  return Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>(
      Runtime::Component::WitUnit{});
}

Expect<Runtime::Component::Own<WasiComponent::Fields>>
OutgoingRequestHeaders::body(Runtime::Component::CallingFrame &,
                             Runtime::Component::Borrow<OutgoingRequest> Self) {
  auto *Request = Http.OutgoingRequests.get(Self.Rep);
  return Runtime::Component::Own<WasiComponent::Fields>{
      Http.FieldsTable.add(WasiComponent::Fields::newImmutableCopy(
          Request ? &Request->Headers : nullptr))};
}

Expect<Runtime::Component::Own<WasiComponent::RequestOptions>>
RequestOptionsNew::body(Runtime::Component::CallingFrame &) {
  return Runtime::Component::Own<WasiComponent::RequestOptions>{
      Http.RequestOptionsTable.add(
          std::make_unique<WasiComponent::RequestOptions>())};
}

Expect<std::optional<uint64_t>> RequestOptionsGetTimeout::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<WasiComponent::RequestOptions> Self) {
  auto *Options = Http.RequestOptionsTable.get(Self.Rep);
  return Options ? Options->getTimeout(Kind) : std::optional<uint64_t>{};
}

Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
RequestOptionsSetTimeout::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<WasiComponent::RequestOptions> Self,
    std::optional<uint64_t> Duration) {
  auto *Options = Http.RequestOptionsTable.get(Self.Rep);
  if (!Options) {
    return WasiComponent::failUnit<Runtime::Component::WitUnit>();
  }
  Options->getTimeout(Kind) = Duration;
  return Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>(
      Runtime::Component::WitUnit{});
}

Expect<void> ResponseOutparamSet::body(
    Runtime::Component::CallingFrame &Frame,
    Runtime::Component::Own<ResponseOutparam> Param,
    WasiComponent::HttpResult<Runtime::Component::Own<OutgoingResponse>>
        Response) {
  auto *Outparam = Http.Outparams.get(Param.Rep);
  if (!Outparam) {
    return {};
  }
  if (!Response) {
    Outparam->Response = fail<OutgoingResponse>(std::move(Response.error()));
  } else if (auto Taken = Http.OutgoingResponses.remove(Response->Rep)) {
    Outparam->Response =
        WasiComponent::HttpResult<OutgoingResponse>(std::move(*Taken));
  } else {
    Outparam->Response = fail<OutgoingResponse>(WasiComponent::HttpError(
        WasiComponent::HttpErrorKind::InternalError, "no response"));
  }
  // A server starts the response once the handler first waits or returns: a
  // body that is whole by then goes with its length.
  if (Outparam->Conn && *Outparam->Response) {
    if (OutgoingBody *Body =
            Http.OutgoingBodies.get((**Outparam->Response).BodyRep)) {
      Body->ParamRep = Param.Rep;
    }
    Frame.spawn([&HostHttp = Http, Rep = Param.Rep](
                    Runtime::Component::CallingFrame &) -> Expect<void> {
      HostHttp.sendResponse(Rep);
      return {};
    });
  }
  return {};
}

Expect<uint16_t> IncomingResponseStatus::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<WasiComponent::IncomingResponse> Self) {
  auto *Response = Http.IncomingResponses.get(Self.Rep);
  return Response ? Response->StatusCode : uint16_t(0);
}

Expect<Runtime::Component::Own<WasiComponent::Fields>>
IncomingResponseHeaders::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<WasiComponent::IncomingResponse> Self) {
  auto *Response = Http.IncomingResponses.get(Self.Rep);
  return Runtime::Component::Own<WasiComponent::Fields>{
      Http.FieldsTable.add(WasiComponent::Fields::newImmutableCopy(
          Response ? &Response->Headers : nullptr))};
}

Expect<Expected<Runtime::Component::Own<WasiComponent::IncomingBody>,
                Runtime::Component::WitUnit>>
IncomingResponseConsume::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<WasiComponent::IncomingResponse> Self) {
  auto *Response = Http.IncomingResponses.get(Self.Rep);
  if (!Response || !Response->Body) {
    return WasiComponent::failUnit<
        Runtime::Component::Own<WasiComponent::IncomingBody>>();
  }
  return Expected<Runtime::Component::Own<WasiComponent::IncomingBody>,
                  Runtime::Component::WitUnit>(
      Runtime::Component::Own<WasiComponent::IncomingBody>{
          Http.IncomingBodies.add(std::move(Response->Body))});
}

Expect<
    Expected<Runtime::Component::Own<InputStream>, Runtime::Component::WitUnit>>
IncomingBodyStream::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<WasiComponent::IncomingBody> Self) {
  auto *Body = Http.IncomingBodies.get(Self.Rep);
  if (!Body || Body->StreamRep != 0) {
    return WasiComponent::failUnit<Runtime::Component::Own<InputStream>>();
  }
  Body->StreamRep = Http.Io.getInputs().add(
      std::make_unique<BodyInputStream>(Http, Self.Rep));
  return Expected<Runtime::Component::Own<InputStream>,
                  Runtime::Component::WitUnit>(
      Runtime::Component::Own<InputStream>{Body->StreamRep});
}

Expect<Runtime::Component::Own<FutureTrailers>> IncomingBodyFinish::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Own<WasiComponent::IncomingBody> This) {
  // The stream of the body must be gone before the body is.
  if (const WasiComponent::IncomingBody *Body =
          Http.IncomingBodies.get(This.Rep);
      Body && Http.Io.getInputs().get(Body->StreamRep) != nullptr) {
    spdlog::error(ErrCode::Value::HostFuncError);
    spdlog::error(
        "    an incoming body finished before its stream is dropped"sv);
    return Unexpect(ErrCode::Value::HostFuncError);
  }
  // The trailers follow the bytes nobody read: the future goes through them
  // as it is asked.
  auto Future = std::make_unique<FutureTrailers>();
  Future->Body = Http.IncomingBodies.remove(This.Rep);
  return Runtime::Component::Own<FutureTrailers>{
      Http.FutureTrailersTable.add(std::move(Future))};
}

Expect<Runtime::Component::Own<PollSource>>
FutureTrailersSubscribe::body(Runtime::Component::CallingFrame &,
                              Runtime::Component::Borrow<FutureTrailers> Self) {
  return Runtime::Component::Own<PollSource>{Http.Io.getPollables().add(
      std::make_unique<FutureTrailersSource>(Http, Self.Rep))};
}

Expect<
    FutureResult<std::optional<Runtime::Component::Own<WasiComponent::Fields>>>>
FutureTrailersGet::body(Runtime::Component::CallingFrame &,
                        Runtime::Component::Borrow<FutureTrailers> Self) {
  auto *Future = Http.FutureTrailersTable.get(Self.Rep);
  if (!Future) {
    return FutureResult<
        std::optional<Runtime::Component::Own<WasiComponent::Fields>>>{};
  }
  if (Future->IsTaken) {
    return FutureResult<
        std::optional<Runtime::Component::Own<WasiComponent::Fields>>>{
        Unexpected<Runtime::Component::WitUnit>(Runtime::Component::WitUnit{})};
  }
  if (Future->Body && !Future->Body->drain()) {
    return FutureResult<
        std::optional<Runtime::Component::Own<WasiComponent::Fields>>>{};
  }
  Future->IsTaken = true;
  WasiComponent::HttpResult<
      std::optional<Runtime::Component::Own<WasiComponent::Fields>>>
      Trailers;
  if (Future->Body && Future->Body->Failure) {
    Trailers = Unexpected<WasiComponent::HttpError>(*Future->Body->Failure);
  } else if (Future->Body && Future->Body->Trailers) {
    Trailers = Runtime::Component::Own<WasiComponent::Fields>{
        Http.FieldsTable.add(std::make_unique<WasiComponent::Fields>(
            std::move(*Future->Body->Trailers)))};
    Future->Body->Trailers.reset();
  }
  return FutureResult<
      std::optional<Runtime::Component::Own<WasiComponent::Fields>>>{
      std::move(Trailers)};
}

Expect<Runtime::Component::Own<OutgoingResponse>> OutgoingResponseNew::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Own<WasiComponent::Fields> Headers) {
  auto Response = std::make_unique<OutgoingResponse>();
  if (auto Taken = Http.FieldsTable.remove(Headers.Rep)) {
    Response->Headers = std::move(*Taken);
  }
  Response->Headers.IsImmutable = true;
  return Runtime::Component::Own<OutgoingResponse>{
      Http.OutgoingResponses.add(std::move(Response))};
}

Expect<uint16_t> OutgoingResponseStatusCode::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<OutgoingResponse> Self) {
  auto *Response = Http.OutgoingResponses.get(Self.Rep);
  return Response ? Response->StatusCode : uint16_t(0);
}

Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
OutgoingResponseSetStatusCode::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<OutgoingResponse> Self, uint16_t StatusCode) {
  auto *Response = Http.OutgoingResponses.get(Self.Rep);
  if (!Response || StatusCode < 100 || StatusCode > 599) {
    return WasiComponent::failUnit<Runtime::Component::WitUnit>();
  }
  Response->StatusCode = StatusCode;
  return Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>(
      Runtime::Component::WitUnit{});
}

Expect<Runtime::Component::Own<WasiComponent::Fields>>
OutgoingResponseHeaders::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<OutgoingResponse> Self) {
  auto *Response = Http.OutgoingResponses.get(Self.Rep);
  return Runtime::Component::Own<WasiComponent::Fields>{
      Http.FieldsTable.add(WasiComponent::Fields::newImmutableCopy(
          Response ? &Response->Headers : nullptr))};
}

Expect<Expected<Runtime::Component::Own<OutgoingBody>,
                Runtime::Component::WitUnit>>
OutgoingResponseBody::body(Runtime::Component::CallingFrame &,
                           Runtime::Component::Borrow<OutgoingResponse> Self) {
  auto *Response = Http.OutgoingResponses.get(Self.Rep);
  if (!Response || Response->BodyRep != 0) {
    return WasiComponent::failUnit<Runtime::Component::Own<OutgoingBody>>();
  }
  auto Body = std::make_unique<OutgoingBody>();
  Body->IsResponse = true;
  if (auto Length = Response->Headers.getContentLength()) {
    Body->Length = *Length;
  }
  Response->BodyRep = Http.OutgoingBodies.add(std::move(Body));
  return Expected<Runtime::Component::Own<OutgoingBody>,
                  Runtime::Component::WitUnit>(
      Runtime::Component::Own<OutgoingBody>{Response->BodyRep});
}

Expect<Expected<Runtime::Component::Own<OutputStream>,
                Runtime::Component::WitUnit>>
OutgoingBodyWrite::body(Runtime::Component::CallingFrame &,
                        Runtime::Component::Borrow<OutgoingBody> Self) {
  auto *Body = Http.OutgoingBodies.get(Self.Rep);
  if (!Body || Body->StreamRep != 0 || Body->IsFinished) {
    return WasiComponent::failUnit<Runtime::Component::Own<OutputStream>>();
  }
  Body->StreamRep = Http.Io.getOutputs().add(
      std::make_unique<BodyOutputStream>(Http, Self.Rep));
  return Expected<Runtime::Component::Own<OutputStream>,
                  Runtime::Component::WitUnit>(
      Runtime::Component::Own<OutputStream>{Body->StreamRep});
}

Expect<WasiComponent::HttpResult<Runtime::Component::WitUnit>>
OutgoingBodyFinish::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Own<OutgoingBody> This,
    std::optional<Runtime::Component::Own<WasiComponent::Fields>> Trailers) {
  auto *Body = Http.OutgoingBodies.get(This.Rep);
  std::optional<WasiComponent::Fields> Taken;
  if (Trailers) {
    if (auto Fields = Http.FieldsTable.remove(Trailers->Rep)) {
      Taken = std::move(*Fields);
      Taken->IsImmutable = true;
    }
  }
  if (!Body) {
    return fail<Runtime::Component::WitUnit>(WasiComponent::HttpError(
        WasiComponent::HttpErrorKind::InternalError, "no such body"));
  }
  // The stream of the body must be gone before the body is finished.
  if (Http.Io.getOutputs().get(Body->StreamRep) != nullptr) {
    spdlog::error(ErrCode::Value::HostFuncError);
    spdlog::error(
        "    an outgoing body finished before its stream is dropped"sv);
    return Unexpect(ErrCode::Value::HostFuncError);
  }
  if (Body->IsFinished) {
    return fail<Runtime::Component::WitUnit>(WasiComponent::HttpError(
        WasiComponent::HttpErrorKind::InternalError, "body already finished"));
  }
  // A body that misses its declared length is not whole.
  if (Body->Length && Body->Written != *Body->Length) {
    Body->IsDropped = true;
    sendStarted(Http, *Body);
    WasiComponent::HttpError Err(
        Body->IsResponse ? WasiComponent::HttpErrorKind::HttpResponseBodySize
                         : WasiComponent::HttpErrorKind::HttpRequestBodySize);
    Err.Number = Body->Written;
    return fail<Runtime::Component::WitUnit>(std::move(Err));
  }
  Body->IsFinished = true;
  Body->Trailers = std::move(Taken);
  sendStarted(Http, *Body);
  return WasiComponent::HttpResult<Runtime::Component::WitUnit>(
      Runtime::Component::WitUnit{});
}

Expect<Runtime::Component::Own<PollSource>>
FutureIncomingResponseSubscribe::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<FutureIncomingResponse> Self) {
  return Runtime::Component::Own<PollSource>{Http.Io.getPollables().add(
      std::make_unique<FutureIncomingResponseSource>(Http, Self.Rep))};
}

Expect<FutureResult<Runtime::Component::Own<WasiComponent::IncomingResponse>>>
FutureIncomingResponseGet::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<FutureIncomingResponse> Self) {
  auto *Future = Http.FutureIncomingResponses.get(Self.Rep);
  if (!Future) {
    return FutureResult<
        Runtime::Component::Own<WasiComponent::IncomingResponse>>{};
  }
  if (Future->IsTaken) {
    return FutureResult<
        Runtime::Component::Own<WasiComponent::IncomingResponse>>{
        Unexpected<Runtime::Component::WitUnit>(Runtime::Component::WitUnit{})};
  }
  if (!Future->Result.has_value()) {
    return FutureResult<
        Runtime::Component::Own<WasiComponent::IncomingResponse>>{};
  }
  Future->IsTaken = true;
  WasiComponent::HttpResult<
      Runtime::Component::Own<WasiComponent::IncomingResponse>>
      Response;
  if (auto &Result = *Future->Result; Result) {
    Response = Runtime::Component::Own<WasiComponent::IncomingResponse>{
        Http.IncomingResponses.add(std::move(*Result))};
  } else {
    Response = Unexpected<WasiComponent::HttpError>(Result.error());
  }
  return FutureResult<Runtime::Component::Own<WasiComponent::IncomingResponse>>{
      std::move(Response)};
}

Expect<std::optional<WasiComponent::HttpError>>
HttpErrorCode::body(Runtime::Component::CallingFrame &,
                    Runtime::Component::Borrow<IoError> Err) {
  auto *Error = Http.Io.getErrors().get(Err.Rep);
  if (!Error || !Error->HttpKind) {
    return std::optional<WasiComponent::HttpError>{};
  }
  WasiComponent::HttpError Code(*Error->HttpKind);
  Code.Number = Error->HttpNumber;
  return std::optional<WasiComponent::HttpError>{std::move(Code)};
}

Expect<
    WasiComponent::HttpResult<Runtime::Component::Own<FutureIncomingResponse>>>
OutgoingHandle::body(
    Runtime::Component::CallingFrame &Frame,
    Runtime::Component::Own<OutgoingRequest> Request,
    std::optional<Runtime::Component::Own<WasiComponent::RequestOptions>>
        Options) {
  auto Taken = Http.OutgoingRequests.remove(Request.Rep);
  WasiComponent::RequestOptions Timeouts;
  if (Options) {
    if (auto TakenOptions = Http.RequestOptionsTable.remove(Options->Rep)) {
      Timeouts = *TakenOptions;
    }
  }
  if (!Taken) {
    return fail<Runtime::Component::Own<FutureIncomingResponse>>(
        WasiComponent::HttpError(WasiComponent::HttpErrorKind::InternalError,
                                 "no such request"));
  }
  if (!Taken->Authority) {
    Http.OutgoingBodies.remove(Taken->BodyRep);
    return fail<Runtime::Component::Own<FutureIncomingResponse>>(
        WasiComponent::HttpErrorKind::HttpRequestUriInvalid);
  }
  // What is wrong with the request itself is told here, before a task
  // starts: a body that was never taken has no bytes for a declared length.
  auto Declared = Taken->Headers.getContentLength();
  std::optional<WasiComponent::HttpError> Invalid;
  if (!Declared) {
    Invalid = std::move(Declared.error());
  } else if (Taken->BodyRep == 0 && Declared->value_or(0) != 0) {
    Invalid = WasiComponent::HttpErrorKind::HttpRequestBodySize;
    Invalid->Number = 0;
  } else {
    std::string HostName;
    uint16_t Port = 0;
    if (auto Head = WasiComponent::encodeHttp11Request(*Taken, *Declared,
                                                       HostName, Port);
        !Head) {
      Invalid = std::move(Head.error());
    }
  }
  if (Invalid) {
    Http.OutgoingBodies.remove(Taken->BodyRep);
    return fail<Runtime::Component::Own<FutureIncomingResponse>>(
        std::move(*Invalid));
  }
  auto Future = std::make_unique<FutureIncomingResponse>();
  Future->Request = std::move(*Taken);
  Future->Options = Timeouts;
  const uint64_t Rep = Http.FutureIncomingResponses.add(std::move(Future));
  Frame.spawn(
      [&HostHttp = Http, Rep](Runtime::Component::CallingFrame &Spawned) {
        return HostHttp.runExchange(Spawned, Rep);
      });
  return WasiComponent::HttpResult<
      Runtime::Component::Own<FutureIncomingResponse>>(
      Runtime::Component::Own<FutureIncomingResponse>{Rep});
}

HttpTypesInstance::HttpTypesInstance(HttpHost &HostHttp)
    : ComponentInstance("wasi:http/types@0.2.12") {
  const auto Mint = getTypeMinter();
  exportType("duration", Mint.primDefType(PrimValType::U64).getTypeIndex());
  exportType("input-stream",
             addSharedResourceType<InputStream>(HostHttp.Io.InputType));
  exportType("output-stream",
             addSharedResourceType<OutputStream>(HostHttp.Io.OutputType));
  exportType("io-error", addSharedResourceType<IoError>(HostHttp.Io.ErrorType));
  exportType("pollable",
             addSharedResourceType<PollSource>(HostHttp.Io.PollableType));
  exportType("method",
             Runtime::Component::Wit<WasiComponent::Method>::type(Mint)
                 .getTypeIndex());
  exportType("scheme",
             Runtime::Component::Wit<WasiComponent::Scheme>::type(Mint)
                 .getTypeIndex());
  exportType("DNS-error-payload",
             WasiComponent::getDnsErrorPayloadType(Mint).getTypeIndex());
  exportType(
      "TLS-alert-received-payload",
      WasiComponent::getTlsAlertReceivedPayloadType(Mint).getTypeIndex());
  exportType("field-size-payload",
             WasiComponent::getFieldSizePayloadType(Mint).getTypeIndex());
  exportType("error-code",
             Runtime::Component::Wit<WasiComponent::HttpError>::type(Mint)
                 .getTypeIndex());
  exportType("header-error",
             Runtime::Component::Wit<WasiComponent::HeaderError>::type(Mint)
                 .getTypeIndex());
  const uint32_t StringIdx =
      Mint.primDefType(PrimValType::String).getTypeIndex();
  exportType("field-key", StringIdx);
  exportType("field-name", StringIdx);
  exportType(
      "field-value",
      Runtime::Component::Wit<std::vector<uint8_t>>::type(Mint).getTypeIndex());
  const uint32_t FieldsIdx = addHostResourceType<WasiComponent::Fields>(
      [&HostHttp](uint64_t Rep) { HostHttp.FieldsTable.remove(Rep); });
  exportType("fields", FieldsIdx);
  exportType("headers", FieldsIdx);
  exportType("trailers", FieldsIdx);
  exportType("incoming-request",
             addHostResourceType<WasiComponent::IncomingRequest>(
                 [&HostHttp](uint64_t Rep) {
                   HostHttp.IncomingRequests.remove(Rep);
                 }));
  // A parent of an outgoing body goes together with the body it names.
  const uint32_t OutgoingRequestIdx =
      addHostResourceType<OutgoingRequest>([&HostHttp](uint64_t Rep) {
        if (auto Request = HostHttp.OutgoingRequests.remove(Rep)) {
          HostHttp.OutgoingBodies.remove(Request->BodyRep);
        }
      });
  exportType("outgoing-request", OutgoingRequestIdx);
  HostHttp.OutgoingRequestType = *getTypeResource(OutgoingRequestIdx);
  const uint32_t RequestOptionsIdx =
      addHostResourceType<WasiComponent::RequestOptions>(
          [&HostHttp](uint64_t Rep) {
            HostHttp.RequestOptionsTable.remove(Rep);
          });
  exportType("request-options", RequestOptionsIdx);
  HostHttp.RequestOptionsType = *getTypeResource(RequestOptionsIdx);
  exportType("response-outparam",
             addHostResourceType<ResponseOutparam>([&HostHttp](uint64_t Rep) {
               HostHttp.Outparams.remove(Rep);
             }));
  exportType("status-code", Mint.primDefType(PrimValType::U16).getTypeIndex());
  exportType("incoming-response",
             addHostResourceType<WasiComponent::IncomingResponse>(
                 [&HostHttp](uint64_t Rep) {
                   HostHttp.IncomingResponses.remove(Rep);
                 }));
  exportType("incoming-body", addHostResourceType<WasiComponent::IncomingBody>(
                                  [&HostHttp](uint64_t Rep) {
                                    HostHttp.IncomingBodies.remove(Rep);
                                  }));
  exportType("future-trailers",
             addHostResourceType<FutureTrailers>([&HostHttp](uint64_t Rep) {
               HostHttp.FutureTrailersTable.remove(Rep);
             }));
  exportType("outgoing-response",
             addHostResourceType<OutgoingResponse>([&HostHttp](uint64_t Rep) {
               if (auto Response = HostHttp.OutgoingResponses.remove(Rep)) {
                 HostHttp.OutgoingBodies.remove(Response->BodyRep);
               }
             }));
  exportType("outgoing-body",
             addHostResourceType<OutgoingBody>([&HostHttp](uint64_t Rep) {
               if (OutgoingBody *Body = HostHttp.OutgoingBodies.get(Rep)) {
                 Body->IsDropped = true;
               }
             }));
  // A body that follows the response it got goes with its exchange.
  const uint32_t FutureIdx =
      addHostResourceType<FutureIncomingResponse>([&HostHttp](uint64_t Rep) {
        if (auto Future = HostHttp.FutureIncomingResponses.remove(Rep)) {
          const OutgoingBody *Body =
              HostHttp.OutgoingBodies.get(Future->Request.BodyRep);
          if (Body != nullptr && !Body->HasExchange) {
            HostHttp.OutgoingBodies.remove(Future->Request.BodyRep);
          }
        }
      });
  exportType("future-incoming-response", FutureIdx);
  HostHttp.FutureIncomingResponseType = *getTypeResource(FutureIdx);

  addHostFunc("[constructor]fields", std::make_unique<FieldsNew>(HostHttp));
  addHostFunc("[static]fields.from-list",
              std::make_unique<FieldsFromList>(HostHttp));
  addHostFunc("[method]fields.get", std::make_unique<FieldsGet>(HostHttp));
  addHostFunc("[method]fields.has", std::make_unique<FieldsHas>(HostHttp));
  addHostFunc("[method]fields.set", std::make_unique<FieldsSet>(HostHttp));
  addHostFunc("[method]fields.delete",
              std::make_unique<FieldsDelete>(HostHttp));
  addHostFunc("[method]fields.append",
              std::make_unique<FieldsAppend>(HostHttp));
  addHostFunc("[method]fields.entries",
              std::make_unique<FieldsEntries>(HostHttp));
  addHostFunc("[method]fields.clone", std::make_unique<FieldsClone>(HostHttp));
  addHostFunc("[method]incoming-request.method",
              std::make_unique<IncomingRequestMethod>(HostHttp));
  addHostFunc("[method]incoming-request.path-with-query",
              std::make_unique<IncomingRequestPathWithQuery>(HostHttp));
  addHostFunc("[method]incoming-request.scheme",
              std::make_unique<IncomingRequestScheme>(HostHttp));
  addHostFunc("[method]incoming-request.authority",
              std::make_unique<IncomingRequestAuthority>(HostHttp));
  addHostFunc("[method]incoming-request.headers",
              std::make_unique<IncomingRequestHeaders>(HostHttp));
  addHostFunc("[method]incoming-request.consume",
              std::make_unique<IncomingRequestConsume>(HostHttp));
  addHostFunc("[constructor]outgoing-request",
              std::make_unique<OutgoingRequestNew>(HostHttp));
  addHostFunc("[method]outgoing-request.body",
              std::make_unique<OutgoingRequestBody>(HostHttp));
  addHostFunc("[method]outgoing-request.method",
              std::make_unique<OutgoingRequestMethod>(HostHttp));
  addHostFunc("[method]outgoing-request.set-method",
              std::make_unique<OutgoingRequestSetMethod>(HostHttp));
  addHostFunc("[method]outgoing-request.path-with-query",
              std::make_unique<OutgoingRequestPathWithQuery>(HostHttp));
  addHostFunc("[method]outgoing-request.set-path-with-query",
              std::make_unique<OutgoingRequestSetPathWithQuery>(HostHttp));
  addHostFunc("[method]outgoing-request.scheme",
              std::make_unique<OutgoingRequestScheme>(HostHttp));
  addHostFunc("[method]outgoing-request.set-scheme",
              std::make_unique<OutgoingRequestSetScheme>(HostHttp));
  addHostFunc("[method]outgoing-request.authority",
              std::make_unique<OutgoingRequestAuthority>(HostHttp));
  addHostFunc("[method]outgoing-request.set-authority",
              std::make_unique<OutgoingRequestSetAuthority>(HostHttp));
  addHostFunc("[method]outgoing-request.headers",
              std::make_unique<OutgoingRequestHeaders>(HostHttp));
  addHostFunc("[constructor]request-options",
              std::make_unique<RequestOptionsNew>(HostHttp));
  addHostFunc("[method]request-options.connect-timeout",
              std::make_unique<RequestOptionsGetTimeout>(
                  HostHttp, WasiComponent::TimeoutKind::Connect));
  addHostFunc("[method]request-options.set-connect-timeout",
              std::make_unique<RequestOptionsSetTimeout>(
                  HostHttp, WasiComponent::TimeoutKind::Connect));
  addHostFunc("[method]request-options.first-byte-timeout",
              std::make_unique<RequestOptionsGetTimeout>(
                  HostHttp, WasiComponent::TimeoutKind::FirstByte));
  addHostFunc("[method]request-options.set-first-byte-timeout",
              std::make_unique<RequestOptionsSetTimeout>(
                  HostHttp, WasiComponent::TimeoutKind::FirstByte));
  addHostFunc("[method]request-options.between-bytes-timeout",
              std::make_unique<RequestOptionsGetTimeout>(
                  HostHttp, WasiComponent::TimeoutKind::BetweenBytes));
  addHostFunc("[method]request-options.set-between-bytes-timeout",
              std::make_unique<RequestOptionsSetTimeout>(
                  HostHttp, WasiComponent::TimeoutKind::BetweenBytes));
  addHostFunc("[static]response-outparam.set",
              std::make_unique<ResponseOutparamSet>(HostHttp));
  addHostFunc("[method]incoming-response.status",
              std::make_unique<IncomingResponseStatus>(HostHttp));
  addHostFunc("[method]incoming-response.headers",
              std::make_unique<IncomingResponseHeaders>(HostHttp));
  addHostFunc("[method]incoming-response.consume",
              std::make_unique<IncomingResponseConsume>(HostHttp));
  addHostFunc("[method]incoming-body.stream",
              std::make_unique<IncomingBodyStream>(HostHttp));
  addHostFunc("[static]incoming-body.finish",
              std::make_unique<IncomingBodyFinish>(HostHttp));
  addHostFunc("[method]future-trailers.subscribe",
              std::make_unique<FutureTrailersSubscribe>(HostHttp));
  addHostFunc("[method]future-trailers.get",
              std::make_unique<FutureTrailersGet>(HostHttp));
  addHostFunc("[constructor]outgoing-response",
              std::make_unique<OutgoingResponseNew>(HostHttp));
  addHostFunc("[method]outgoing-response.status-code",
              std::make_unique<OutgoingResponseStatusCode>(HostHttp));
  addHostFunc("[method]outgoing-response.set-status-code",
              std::make_unique<OutgoingResponseSetStatusCode>(HostHttp));
  addHostFunc("[method]outgoing-response.headers",
              std::make_unique<OutgoingResponseHeaders>(HostHttp));
  addHostFunc("[method]outgoing-response.body",
              std::make_unique<OutgoingResponseBody>(HostHttp));
  addHostFunc("[method]outgoing-body.write",
              std::make_unique<OutgoingBodyWrite>(HostHttp));
  addHostFunc("[static]outgoing-body.finish",
              std::make_unique<OutgoingBodyFinish>(HostHttp));
  addHostFunc("[method]future-incoming-response.subscribe",
              std::make_unique<FutureIncomingResponseSubscribe>(HostHttp));
  addHostFunc("[method]future-incoming-response.get",
              std::make_unique<FutureIncomingResponseGet>(HostHttp));
  addHostFunc("http-error-code", std::make_unique<HttpErrorCode>(HostHttp));
}

OutgoingHandlerInstance::OutgoingHandlerInstance(HttpHost &HostHttp)
    : ComponentInstance("wasi:http/outgoing-handler@0.2.12") {
  exportType("outgoing-request", addSharedResourceType<OutgoingRequest>(
                                     HostHttp.OutgoingRequestType));
  exportType("request-options",
             addSharedResourceType<WasiComponent::RequestOptions>(
                 HostHttp.RequestOptionsType));
  exportType("future-incoming-response",
             addSharedResourceType<FutureIncomingResponse>(
                 HostHttp.FutureIncomingResponseType));
  exportType(
      "error-code",
      Runtime::Component::Wit<WasiComponent::HttpError>::type(getTypeMinter())
          .getTypeIndex());
  addHostFunc("handle", std::make_unique<OutgoingHandle>(HostHttp));
}

std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newHttpInstances(HttpHost &HostHttp) {
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Insts;
  Insts.push_back(std::make_unique<HttpTypesInstance>(HostHttp));
  Insts.push_back(std::make_unique<OutgoingHandlerInstance>(HostHttp));
  return Insts;
}

} // namespace WasiP2
} // namespace Host
} // namespace WasmEdge
