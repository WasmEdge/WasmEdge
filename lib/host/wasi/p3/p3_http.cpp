// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "host/wasi/p3/http.h"

#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "executor/component/executor.h"
#include "host/wasi/component/result.h"
#include "host/wasi/p3/future.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <utility>

namespace WasmEdge {
namespace Host {
namespace WasiP3 {

namespace {

// The 0.3 case of a failed change of fields: the shared cases come first.
template <typename T>
Expected<T, HeaderError> fail(WasiComponent::HeaderError Err) noexcept {
  return Unexpected<HeaderError>(static_cast<HeaderError>(Err));
}

} // namespace

MessageBody HttpHost::newBody(
    const Runtime::Component::CallingFrame &Frame,
    std::optional<Runtime::Component::Stream<uint8_t>> &Contents,
    Runtime::Component::Future<WasiComponent::HttpResult<
        std::optional<Runtime::Component::Own<WasiComponent::Fields>>>>
        &Trailers,
    Runtime::Component::Future<
        WasiComponent::HttpResult<Runtime::Component::WitUnit>>
        &TransmitResult) {
  MessageBody Body;
  if (Contents) {
    Body.ContentsIdx = Contents->HandleIdx;
  }
  Body.TrailersIdx = Trailers.HandleIdx;
  const auto ResultEnds =
      Frame.getExecutor().newHostStream(Frame, true, TransmitResultType);
  Body.ResultIdx = ResultEnds.first;
  TransmitResult = Runtime::Component::Future<
      WasiComponent::HttpResult<Runtime::Component::WitUnit>>{
      ResultEnds.second};
  return Body;
}

Expect<std::tuple<
    Runtime::Component::Stream<uint8_t>,
    Runtime::Component::Future<WasiComponent::HttpResult<
        std::optional<Runtime::Component::Own<WasiComponent::Fields>>>>>>
HttpHost::consume(
    const Runtime::Component::CallingFrame &Frame, MessageBody *Body,
    Runtime::Component::Future<
        WasiComponent::HttpResult<Runtime::Component::WitUnit>> &Res) {
  auto &Exec = Frame.getExecutor();
  if (!Body) {
    // No body is left: its consumer reports to nobody, and the trailers fail.
    Exec.dropStreamHandle(Frame, Res.HandleIdx);
    const auto DataEnds = Exec.newHostStream(
        Frame, false, ComponentValType(ComponentTypeCode::U8));
    const auto TrailersEnds = Exec.newHostStream(Frame, true, TrailersType);
    Exec.dropStreamHandle(Frame, DataEnds.first);
    EXPECTED_TRY(
        (dropFutureHandle<WasiComponent::HttpResult<
             std::optional<Runtime::Component::Own<WasiComponent::Fields>>>>(
            Frame, TrailersEnds.first,
            Unexpected<WasiComponent::HttpError>(WasiComponent::HttpError(
                WasiComponent::HttpErrorKind::InternalError, "consumed")))));
    return std::tuple<
        Runtime::Component::Stream<uint8_t>,
        Runtime::Component::Future<WasiComponent::HttpResult<
            std::optional<Runtime::Component::Own<WasiComponent::Fields>>>>>{
        Runtime::Component::Stream<uint8_t>{DataEnds.second},
        Runtime::Component::Future<WasiComponent::HttpResult<
            std::optional<Runtime::Component::Own<WasiComponent::Fields>>>>{
            TrailersEnds.second}};
  }
  if (!Body->Incoming) {
    // The result the consumer reports resolves the producer's future.
    if (Body->ResultIdx == 0) {
      Exec.dropStreamHandle(Frame, Res.HandleIdx);
    } else {
      EXPECTED_TRY(Exec.setCopyBody(
          Frame, Res.HandleIdx,
          [Host = Frame.getInstance(), ResultIdx = Body->ResultIdx](
              Executor::ComponentExecutor &HostExec,
              Runtime::Instance::Component::StreamBuffer &Buffer,
              bool) -> Expect<bool> {
            if (Buffer.HostVals.empty()) {
              HostExec.dropStreamHandle(*Host, ResultIdx);
            } else {
              EXPECTED_TRY(HostExec.dropStreamHandle(
                  *Host, ResultIdx, std::move(Buffer.HostVals[0])));
            }
            return false;
          }));
    }
    Runtime::Component::Stream<uint8_t> Data;
    if (Body->ContentsIdx != 0) {
      Data.HandleIdx = Body->ContentsIdx;
    } else {
      const auto EmptyEnds = Exec.newHostStream(
          Frame, false, ComponentValType(ComponentTypeCode::U8));
      Data.HandleIdx = EmptyEnds.second;
      Exec.dropStreamHandle(Frame, EmptyEnds.first);
    }
    return std::tuple<
        Runtime::Component::Stream<uint8_t>,
        Runtime::Component::Future<WasiComponent::HttpResult<
            std::optional<Runtime::Component::Own<WasiComponent::Fields>>>>>{
        std::move(Data),
        Runtime::Component::Future<WasiComponent::HttpResult<
            std::optional<Runtime::Component::Own<WasiComponent::Fields>>>>{
            Body->TrailersIdx}};
  }
  // What the consumer of a host body reports is taken, and nobody waits for
  // it.
  EXPECTED_TRY(Exec.setCopyBody(Frame, Res.HandleIdx,
                                [](Executor::ComponentExecutor &,
                                   Runtime::Instance::Component::StreamBuffer &,
                                   bool) -> Expect<bool> { return false; }));
  const auto DataEnds =
      Exec.newHostStream(Frame, false, ComponentValType(ComponentTypeCode::U8));
  const auto TrailersEnds = Exec.newHostStream(Frame, true, TrailersType);
  // The body is received only for a read the guest waits in. The reader may
  // drop its end: then the rest of the body is not wanted.
  EXPECTED_TRY(Exec.setCopyBody(
      Frame, DataEnds.first,
      [this, Rep = IncomingBodies.add(std::move(Body->Incoming)),
       Host = Frame.getInstance(), TrailersIdx = TrailersEnds.first](
          Executor::ComponentExecutor &HostExec,
          Runtime::Instance::Component::StreamBuffer &Buffer,
          bool IsPeerGone) -> Expect<bool> {
        WasiComponent::IncomingBody *Incoming = IncomingBodies.get(Rep);
        if (Incoming != nullptr && !IsPeerGone) {
          if (!Incoming->receive()) {
            Incoming->addInterest(Buffer.Deadline, Buffer.Interests);
            return true;
          }
          if (Incoming->Offset != Incoming->Data.size()) {
            const size_t Count = std::min<size_t>(
                Buffer.Length, Incoming->Data.size() - Incoming->Offset);
            const auto First = Incoming->Data.begin() +
                               static_cast<std::ptrdiff_t>(Incoming->Offset);
            Buffer.HostBytes.assign(First,
                                    First + static_cast<std::ptrdiff_t>(Count));
            Incoming->Offset += Count;
            return true;
          }
        }
        // The body and its connection go before the trailers are left.
        WasiComponent::HttpResult<
            std::optional<Runtime::Component::Own<WasiComponent::Fields>>>
            Trailers;
        if (auto Ended = IncomingBodies.remove(Rep); Ended && Ended->Failure) {
          Trailers = Unexpected<WasiComponent::HttpError>(*Ended->Failure);
        } else if (Ended && !IsPeerGone && Ended->Trailers) {
          Trailers = Runtime::Component::Own<WasiComponent::Fields>{
              FieldsTable.add(std::make_unique<WasiComponent::Fields>(
                  std::move(*Ended->Trailers)))};
        }
        EXPECTED_TRY((
            dropFutureHandle<WasiComponent::HttpResult<
                std::optional<Runtime::Component::Own<WasiComponent::Fields>>>>(
                HostExec, *Host, TrailersIdx, std::move(Trailers))));
        return false;
      }));
  return std::tuple<
      Runtime::Component::Stream<uint8_t>,
      Runtime::Component::Future<WasiComponent::HttpResult<
          std::optional<Runtime::Component::Own<WasiComponent::Fields>>>>>{
      Runtime::Component::Stream<uint8_t>{DataEnds.second},
      Runtime::Component::Future<WasiComponent::HttpResult<
          std::optional<Runtime::Component::Own<WasiComponent::Fields>>>>{
          TrailersEnds.second}};
}

void HttpHost::releaseBody(const Runtime::Component::CallingFrame &Frame,
                           MessageBody &Body) noexcept {
  for (uint32_t *HandleIdx :
       {&Body.ContentsIdx, &Body.TrailersIdx, &Body.ResultIdx}) {
    if (*HandleIdx != 0) {
      Frame.getExecutor().dropStreamHandle(Frame, *HandleIdx);
      *HandleIdx = 0;
    }
  }
}

Expect<Expected<Runtime::Component::Own<WasiComponent::Fields>, HeaderError>>
FieldsFromList::body(
    const Runtime::Component::CallingFrame &,
    std::vector<std::tuple<std::string, std::vector<uint8_t>>> Entries) {
  auto Fields = std::make_unique<WasiComponent::Fields>();
  for (auto &[Name, Value] : Entries) {
    if (auto Res = Fields->append(std::move(Name), std::move(Value)); !Res) {
      return fail<Runtime::Component::Own<WasiComponent::Fields>>(Res.error());
    }
  }
  return Expected<Runtime::Component::Own<WasiComponent::Fields>, HeaderError>(
      Runtime::Component::Own<WasiComponent::Fields>{
          Http.FieldsTable.add(std::move(Fields))});
}

Expect<Expected<Runtime::Component::WitUnit, HeaderError>>
FieldsSet::body(const Runtime::Component::CallingFrame &,
                Runtime::Component::Borrow<WasiComponent::Fields> Self,
                std::string Name, std::vector<std::vector<uint8_t>> Values) {
  auto *Fields = Http.FieldsTable.get(Self.Rep);
  if (!Fields) {
    return fail<Runtime::Component::WitUnit>(
        WasiComponent::HeaderError::Immutable);
  }
  if (auto Res = Fields->set(Name, std::move(Values)); !Res) {
    return fail<Runtime::Component::WitUnit>(Res.error());
  }
  return Expected<Runtime::Component::WitUnit, HeaderError>(
      Runtime::Component::WitUnit{});
}

Expect<Expected<Runtime::Component::WitUnit, HeaderError>>
FieldsDelete::body(const Runtime::Component::CallingFrame &,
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
  return Expected<Runtime::Component::WitUnit, HeaderError>(
      Runtime::Component::WitUnit{});
}

Expect<Expected<std::vector<std::vector<uint8_t>>, HeaderError>>
FieldsGetAndDelete::body(const Runtime::Component::CallingFrame &,
                         Runtime::Component::Borrow<WasiComponent::Fields> Self,
                         std::string Name) {
  auto *Fields = Http.FieldsTable.get(Self.Rep);
  if (!Fields) {
    return fail<std::vector<std::vector<uint8_t>>>(
        WasiComponent::HeaderError::Immutable);
  }
  auto Values = Fields->get(Name);
  if (auto Res = Fields->remove(Name); !Res) {
    return fail<std::vector<std::vector<uint8_t>>>(Res.error());
  }
  return Expected<std::vector<std::vector<uint8_t>>, HeaderError>(
      std::move(Values));
}

Expect<Expected<Runtime::Component::WitUnit, HeaderError>>
FieldsAppend::body(const Runtime::Component::CallingFrame &,
                   Runtime::Component::Borrow<WasiComponent::Fields> Self,
                   std::string Name, std::vector<uint8_t> Value) {
  auto *Fields = Http.FieldsTable.get(Self.Rep);
  if (!Fields) {
    return fail<Runtime::Component::WitUnit>(
        WasiComponent::HeaderError::Immutable);
  }
  if (auto Res = Fields->append(std::move(Name), std::move(Value)); !Res) {
    return fail<Runtime::Component::WitUnit>(Res.error());
  }
  return Expected<Runtime::Component::WitUnit, HeaderError>(
      Runtime::Component::WitUnit{});
}

Expect<std::tuple<Runtime::Component::Own<Request>,
                  Runtime::Component::Future<
                      WasiComponent::HttpResult<Runtime::Component::WitUnit>>>>
RequestNew::body(
    const Runtime::Component::CallingFrame &Frame,
    Runtime::Component::Own<WasiComponent::Fields> Headers,
    std::optional<Runtime::Component::Stream<uint8_t>> Contents,
    Runtime::Component::Future<WasiComponent::HttpResult<
        std::optional<Runtime::Component::Own<WasiComponent::Fields>>>>
        Trailers,
    std::optional<Runtime::Component::Own<WasiComponent::RequestOptions>>
        Options) {
  auto Req = std::make_unique<Request>();
  if (auto Taken = Http.FieldsTable.remove(Headers.Rep)) {
    Req->Headers = std::move(*Taken);
  }
  Req->Headers.IsImmutable = true;
  if (Options) {
    if (auto Taken = Http.RequestOptionsTable.remove(Options->Rep)) {
      Req->Options = *Taken;
      Req->Options->IsImmutable = true;
    }
  }
  Runtime::Component::Future<
      WasiComponent::HttpResult<Runtime::Component::WitUnit>>
      TransmitResult;
  Req->Body = Http.newBody(Frame, Contents, Trailers, TransmitResult);
  return std::tuple<Runtime::Component::Own<Request>,
                    Runtime::Component::Future<WasiComponent::HttpResult<
                        Runtime::Component::WitUnit>>>{
      Runtime::Component::Own<Request>{Http.Requests.add(std::move(Req))},
      std::move(TransmitResult)};
}

Expect<WasiComponent::Method>
RequestGetMethod::body(const Runtime::Component::CallingFrame &,
                       Runtime::Component::Borrow<Request> Self) {
  auto *Req = Http.Requests.get(Self.Rep);
  return Req ? Req->ReqMethod : WasiComponent::Method{};
}

Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
RequestSetMethod::body(const Runtime::Component::CallingFrame &,
                       Runtime::Component::Borrow<Request> Self,
                       WasiComponent::Method NewMethod) {
  auto *Req = Http.Requests.get(Self.Rep);
  if (!Req || (NewMethod.Kind == WasiComponent::MethodKind::Other &&
               !WasiComponent::Method::isValidName(NewMethod.Name))) {
    return WasiComponent::failUnit<Runtime::Component::WitUnit>();
  }
  // A standard method under its own name is that method.
  Req->ReqMethod = NewMethod.Kind == WasiComponent::MethodKind::Other
                       ? WasiComponent::Method::parse(NewMethod.Name)
                       : std::move(NewMethod);
  return Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>(
      Runtime::Component::WitUnit{});
}

Expect<std::optional<std::string>>
RequestGetPathWithQuery::body(const Runtime::Component::CallingFrame &,
                              Runtime::Component::Borrow<Request> Self) {
  auto *Req = Http.Requests.get(Self.Rep);
  return Req ? Req->PathWithQuery : std::optional<std::string>{};
}

Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
RequestSetPathWithQuery::body(const Runtime::Component::CallingFrame &,
                              Runtime::Component::Borrow<Request> Self,
                              std::optional<std::string> PathWithQuery) {
  auto *Req = Http.Requests.get(Self.Rep);
  if (!Req ||
      (PathWithQuery &&
       !WasiComponent::RequestHead::isValidPathWithQuery(*PathWithQuery))) {
    return WasiComponent::failUnit<Runtime::Component::WitUnit>();
  }
  // An empty target is the root.
  if (PathWithQuery && PathWithQuery->empty()) {
    PathWithQuery = "/";
  }
  Req->PathWithQuery = std::move(PathWithQuery);
  return Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>(
      Runtime::Component::WitUnit{});
}

Expect<std::optional<WasiComponent::Scheme>>
RequestGetScheme::body(const Runtime::Component::CallingFrame &,
                       Runtime::Component::Borrow<Request> Self) {
  auto *Req = Http.Requests.get(Self.Rep);
  return Req ? Req->ReqScheme : std::optional<WasiComponent::Scheme>{};
}

Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
RequestSetScheme::body(const Runtime::Component::CallingFrame &,
                       Runtime::Component::Borrow<Request> Self,
                       std::optional<WasiComponent::Scheme> NewScheme) {
  auto *Req = Http.Requests.get(Self.Rep);
  if (!Req) {
    return WasiComponent::failUnit<Runtime::Component::WitUnit>();
  }
  if (NewScheme && NewScheme->Kind == WasiComponent::SchemeKind::Other &&
      !WasiComponent::Scheme::isValidName(NewScheme->Name)) {
    return WasiComponent::failUnit<Runtime::Component::WitUnit>();
  }
  // `http` and `https` under their own names are those schemes.
  if (NewScheme && NewScheme->Kind == WasiComponent::SchemeKind::Other) {
    NewScheme = WasiComponent::Scheme::parse(NewScheme->Name);
  }
  Req->ReqScheme = std::move(NewScheme);
  return Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>(
      Runtime::Component::WitUnit{});
}

Expect<std::optional<std::string>>
RequestGetAuthority::body(const Runtime::Component::CallingFrame &,
                          Runtime::Component::Borrow<Request> Self) {
  auto *Req = Http.Requests.get(Self.Rep);
  return Req ? Req->Authority : std::optional<std::string>{};
}

Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
RequestSetAuthority::body(const Runtime::Component::CallingFrame &,
                          Runtime::Component::Borrow<Request> Self,
                          std::optional<std::string> Authority) {
  auto *Req = Http.Requests.get(Self.Rep);
  if (!Req || (Authority &&
               !WasiComponent::RequestHead::isValidAuthority(*Authority))) {
    return WasiComponent::failUnit<Runtime::Component::WitUnit>();
  }
  Req->Authority = std::move(Authority);
  return Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>(
      Runtime::Component::WitUnit{});
}

Expect<std::optional<Runtime::Component::Own<WasiComponent::RequestOptions>>>
RequestGetOptions::body(const Runtime::Component::CallingFrame &,
                        Runtime::Component::Borrow<Request> Self) {
  auto *Req = Http.Requests.get(Self.Rep);
  if (!Req || !Req->Options) {
    return std::optional<
        Runtime::Component::Own<WasiComponent::RequestOptions>>{};
  }
  return std::optional<Runtime::Component::Own<WasiComponent::RequestOptions>>{
      Runtime::Component::Own<WasiComponent::RequestOptions>{
          Http.RequestOptionsTable.add(
              std::make_unique<WasiComponent::RequestOptions>(*Req->Options))}};
}

Expect<Runtime::Component::Own<WasiComponent::Fields>>
RequestGetHeaders::body(const Runtime::Component::CallingFrame &,
                        Runtime::Component::Borrow<Request> Self) {
  auto *Req = Http.Requests.get(Self.Rep);
  return Runtime::Component::Own<WasiComponent::Fields>{Http.FieldsTable.add(
      WasiComponent::Fields::newImmutableCopy(Req ? &Req->Headers : nullptr))};
}

Expect<std::tuple<
    Runtime::Component::Stream<uint8_t>,
    Runtime::Component::Future<WasiComponent::HttpResult<
        std::optional<Runtime::Component::Own<WasiComponent::Fields>>>>>>
RequestConsumeBody::body(
    const Runtime::Component::CallingFrame &Frame,
    Runtime::Component::Own<Request> This,
    Runtime::Component::Future<
        WasiComponent::HttpResult<Runtime::Component::WitUnit>>
        Res) {
  auto Req = Http.Requests.remove(This.Rep);
  return Http.consume(Frame, Req ? &Req->Body : nullptr, Res);
}

Expect<Expected<Runtime::Component::WitUnit, RequestOptionsError>>
RequestOptionsSetTimeout::body(
    const Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<WasiComponent::RequestOptions> Self,
    std::optional<uint64_t> Duration) {
  auto *Options = Http.RequestOptionsTable.get(Self.Rep);
  if (!Options) {
    return Expected<Runtime::Component::WitUnit, RequestOptionsError>(
        Unexpected<RequestOptionsError>(RequestOptionsError::Other));
  }
  if (Options->IsImmutable) {
    return Expected<Runtime::Component::WitUnit, RequestOptionsError>(
        Unexpected<RequestOptionsError>(RequestOptionsError::Immutable));
  }
  Options->getTimeout(Kind) = Duration;
  return Expected<Runtime::Component::WitUnit, RequestOptionsError>(
      Runtime::Component::WitUnit{});
}

Expect<Runtime::Component::Own<WasiComponent::RequestOptions>>
RequestOptionsClone::body(
    const Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<WasiComponent::RequestOptions> Self) {
  auto Copy = std::make_unique<WasiComponent::RequestOptions>();
  if (auto *Options = Http.RequestOptionsTable.get(Self.Rep)) {
    *Copy = *Options;
    Copy->IsImmutable = false;
  }
  return Runtime::Component::Own<WasiComponent::RequestOptions>{
      Http.RequestOptionsTable.add(std::move(Copy))};
}

Expect<std::tuple<Runtime::Component::Own<Response>,
                  Runtime::Component::Future<
                      WasiComponent::HttpResult<Runtime::Component::WitUnit>>>>
ResponseNew::body(
    const Runtime::Component::CallingFrame &Frame,
    Runtime::Component::Own<WasiComponent::Fields> Headers,
    std::optional<Runtime::Component::Stream<uint8_t>> Contents,
    Runtime::Component::Future<WasiComponent::HttpResult<
        std::optional<Runtime::Component::Own<WasiComponent::Fields>>>>
        Trailers) {
  auto Resp = std::make_unique<Response>();
  if (auto Taken = Http.FieldsTable.remove(Headers.Rep)) {
    Resp->Headers = std::move(*Taken);
  }
  Resp->Headers.IsImmutable = true;
  Runtime::Component::Future<
      WasiComponent::HttpResult<Runtime::Component::WitUnit>>
      TransmitResult;
  Resp->Body = Http.newBody(Frame, Contents, Trailers, TransmitResult);
  return std::tuple<Runtime::Component::Own<Response>,
                    Runtime::Component::Future<WasiComponent::HttpResult<
                        Runtime::Component::WitUnit>>>{
      Runtime::Component::Own<Response>{Http.Responses.add(std::move(Resp))},
      std::move(TransmitResult)};
}

Expect<uint16_t>
ResponseGetStatusCode::body(const Runtime::Component::CallingFrame &,
                            Runtime::Component::Borrow<Response> Self) {
  auto *Resp = Http.Responses.get(Self.Rep);
  return Resp ? Resp->StatusCode : uint16_t(0);
}

Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
ResponseSetStatusCode::body(const Runtime::Component::CallingFrame &,
                            Runtime::Component::Borrow<Response> Self,
                            uint16_t StatusCode) {
  auto *Resp = Http.Responses.get(Self.Rep);
  if (!Resp || StatusCode < 100 || StatusCode > 599) {
    return WasiComponent::failUnit<Runtime::Component::WitUnit>();
  }
  Resp->StatusCode = StatusCode;
  return Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>(
      Runtime::Component::WitUnit{});
}

Expect<Runtime::Component::Own<WasiComponent::Fields>>
ResponseGetHeaders::body(const Runtime::Component::CallingFrame &,
                         Runtime::Component::Borrow<Response> Self) {
  auto *Resp = Http.Responses.get(Self.Rep);
  return Runtime::Component::Own<WasiComponent::Fields>{
      Http.FieldsTable.add(WasiComponent::Fields::newImmutableCopy(
          Resp ? &Resp->Headers : nullptr))};
}

Expect<std::tuple<
    Runtime::Component::Stream<uint8_t>,
    Runtime::Component::Future<WasiComponent::HttpResult<
        std::optional<Runtime::Component::Own<WasiComponent::Fields>>>>>>
ResponseConsumeBody::body(
    const Runtime::Component::CallingFrame &Frame,
    Runtime::Component::Own<Response> This,
    Runtime::Component::Future<
        WasiComponent::HttpResult<Runtime::Component::WitUnit>>
        Res) {
  auto Resp = Http.Responses.remove(This.Rep);
  return Http.consume(Frame, Resp ? &Resp->Body : nullptr, Res);
}

Expect<WasiComponent::HttpResult<Runtime::Component::Own<Response>>>
ClientSend::body(Runtime::Component::CallingFrame &Frame,
                 Runtime::Component::Own<Request> Handle) {
  auto Req = Http.Requests.remove(Handle.Rep);
  if (!Req) {
    return WasiComponent::fail<Runtime::Component::Own<Response>>(
        WasiComponent::HttpError(WasiComponent::HttpErrorKind::InternalError,
                                 "no such request"));
  }
  MessageBody &Body = Req->Body;
  // The result of the transmit resolves the producer's future, and the ends
  // nobody reads any more go.
  auto EndTransmit =
      [this, &Frame,
       &Body](WasiComponent::HttpResult<Runtime::Component::WitUnit> Result)
      -> Expect<void> {
    if (Body.ResultIdx != 0) {
      EXPECTED_TRY((dropFutureHandle<
                    WasiComponent::HttpResult<Runtime::Component::WitUnit>>(
          Frame, Body.ResultIdx, std::move(Result))));
      Body.ResultIdx = 0;
    }
    Http.releaseBody(Frame, Body);
    return {};
  };
  auto Fail = [&EndTransmit](WasiComponent::HttpError Err)
      -> Expect<WasiComponent::HttpResult<Runtime::Component::Own<Response>>> {
    EXPECTED_TRY(EndTransmit(Unexpected<WasiComponent::HttpError>(Err)));
    return WasiComponent::fail<Runtime::Component::Own<Response>>(
        std::move(Err));
  };
  const WasiComponent::RequestOptions Options =
      Req->Options.value_or(WasiComponent::RequestOptions());
  auto Declared = Req->Headers.getContentLength();
  if (!Declared) {
    return Fail(std::move(Declared.error()));
  }
  std::optional<uint64_t> Length = *Declared;
  // What is wrong with the request itself is told before anything is awaited.
  std::string HostName;
  uint16_t Port = 0;
  if (auto Head =
          WasiComponent::encodeHttp11Request(*Req, Length, HostName, Port);
      !Head) {
    return Fail(std::move(Head.error()));
  }

  // The trailers the guest resolves once its contents ended.
  std::optional<WasiComponent::Fields> Trailers;
  auto TakeTrailers =
      [this, &Frame, &Body,
       &Trailers]() -> Expect<std::optional<WasiComponent::HttpError>> {
    if (Body.TrailersIdx == 0) {
      return std::optional<WasiComponent::HttpError>{};
    }
    const uint32_t TrailersIdx = Body.TrailersIdx;
    Body.TrailersIdx = 0;
    std::vector<ComponentValVariant> Vals;
    auto Read = Frame.getExecutor().readStream(Frame, TrailersIdx, Vals, 1);
    Frame.getExecutor().dropStreamHandle(Frame, TrailersIdx);
    EXPECTED_TRY(Read);
    if (Frame.isCancelled()) {
      return std::optional<WasiComponent::HttpError>{WasiComponent::HttpError(
          WasiComponent::HttpErrorKind::InternalError, "cancelled")};
    }
    if (!Vals.empty()) {
      auto Resolved =
          Runtime::Component::Wit<WasiComponent::HttpResult<std::optional<
              Runtime::Component::Own<WasiComponent::Fields>>>>::from(Vals[0]);
      if (!Resolved) {
        return std::optional<WasiComponent::HttpError>{Resolved.error()};
      }
      if (*Resolved) {
        if (auto Taken = Http.FieldsTable.remove((*Resolved)->Rep)) {
          Trailers = std::move(*Taken);
        }
      }
    }
    return std::optional<WasiComponent::HttpError>{};
  };
  // Without contents the trailers tell an empty body from none. A GET or a
  // HEAD without a length has no body, and waits for no trailers.
  const std::string MethodName = Req->ReqMethod.getText();
  if (!Body.Incoming && Body.ContentsIdx == 0 && !Length &&
      (MethodName == "GET" || MethodName == "HEAD")) {
    Frame.getExecutor().dropStreamHandle(Frame,
                                         std::exchange(Body.TrailersIdx, 0));
    Length = 0;
  } else if (!Body.Incoming && Body.ContentsIdx == 0) {
    EXPECTED_TRY(auto Failed, TakeTrailers());
    if (Failed) {
      return Fail(std::move(*Failed));
    }
    if (!Trailers) {
      Length = Length.value_or(0);
    }
  }

  EXPECTED_TRY(auto Conn, WasiComponent::sendHttp11(Frame, *Req, Length,
                                                    Options, nullptr));
  if (Frame.isCancelled()) {
    return Fail(WasiComponent::HttpError(
        WasiComponent::HttpErrorKind::InternalError, "cancelled"));
  }
  if (!Conn) {
    return Fail(std::move(Conn.error()));
  }
  // The body goes out as it is produced; a server may stop taking it. The
  // time for the first byte of the response runs from here.
  const auto FirstByte =
      WasiComponent::getHttpDeadline(Options.FirstByteTimeout);
  uint64_t Written = 0;
  bool IsSending = true;
  // A piece goes out in a chunk without a length; nothing goes beyond the
  // length, or to a server that takes no more.
  auto Send = [&Frame, &Conn, &Length, &FirstByte, &Written,
               &IsSending](Span<const uint8_t> Piece) -> Expect<void> {
    Written += Piece.size();
    if (Piece.empty() || !IsSending || (Length && Written > *Length)) {
      return {};
    }
    std::vector<uint8_t> Chunk;
    if (!Length) {
      Chunk = WasiComponent::encodeChunk(Piece);
      Piece = Chunk;
    }
    EXPECTED_TRY(auto Sent, WasiComponent::connSend(Frame, **Conn, Piece,
                                                    FirstByte, nullptr));
    IsSending = static_cast<bool>(Sent);
    return {};
  };
  if (Body.Incoming) {
    // A body the host received goes on as it arrives, and its trailers too.
    WasiComponent::IncomingBody &Incoming = *Body.Incoming;
    while (IsSending && (!Length || Written <= *Length)) {
      if (!Incoming.receive()) {
        EXPECTED_TRY(
            WasiComponent::connWait(Frame, *Incoming.Conn, Incoming.Deadline));
      } else if (Incoming.Offset == Incoming.Data.size()) {
        break;
      } else {
        const Span<const uint8_t> Piece(Incoming.Data);
        EXPECTED_TRY(Send(Piece.subspan(Incoming.Offset)));
        Incoming.Offset = Incoming.Data.size();
      }
      if (Frame.isCancelled()) {
        return Fail(WasiComponent::HttpError(
            WasiComponent::HttpErrorKind::InternalError, "cancelled"));
      }
    }
    if (Incoming.Failure) {
      return Fail(*Incoming.Failure);
    }
    Trailers = std::move(Incoming.Trailers);
  } else if (Body.ContentsIdx != 0) {
    const uint32_t ContentsIdx = Body.ContentsIdx;
    Body.ContentsIdx = 0;
    std::vector<uint8_t> Piece;
    // Nothing is read beyond the length, or for a server that takes no more.
    while (IsSending && (!Length || Written <= *Length)) {
      auto Got =
          Frame.getExecutor().readStream(Frame, ContentsIdx, Piece, 65536);
      if (Got) {
        Got = Send(Piece).map([&Got]() { return *Got; });
      }
      if (!Got) {
        Frame.getExecutor().dropStreamHandle(Frame, ContentsIdx);
        return Unexpect(Got.error());
      }
      if (*Got != Runtime::Instance::Component::StreamInstance::CopyResult::
                      Completed ||
          Frame.isCancelled()) {
        break;
      }
    }
    Frame.getExecutor().dropStreamHandle(Frame, ContentsIdx);
    if (Frame.isCancelled()) {
      return Fail(WasiComponent::HttpError(
          WasiComponent::HttpErrorKind::InternalError, "cancelled"));
    }
  }
  // A body that misses its length fails before its trailers are awaited.
  if (IsSending && Length && Written != *Length) {
    WasiComponent::HttpError Err(
        WasiComponent::HttpErrorKind::HttpRequestBodySize);
    Err.Number = Written;
    return Fail(std::move(Err));
  }
  if (IsSending) {
    EXPECTED_TRY(auto Failed, TakeTrailers());
    if (Failed) {
      return Fail(std::move(*Failed));
    }
  }
  if (Length) {
    if (IsSending && Trailers) {
      return Fail(WasiComponent::HttpErrorKind::HttpProtocolError);
    }
  } else if (IsSending) {
    auto Last = WasiComponent::encodeLastChunk(Trailers);
    if (!Last) {
      return Fail(std::move(Last.error()));
    }
    EXPECTED_TRY(
        auto Sent,
        WasiComponent::connSend(
            Frame, **Conn,
            Span<const uint8_t>(reinterpret_cast<const uint8_t *>(Last->data()),
                                Last->size()),
            FirstByte, nullptr));
    IsSending = static_cast<bool>(Sent);
  }
  if (Frame.isCancelled()) {
    return Fail(WasiComponent::HttpError(
        WasiComponent::HttpErrorKind::InternalError, "cancelled"));
  }
  if (IsSending) {
    EXPECTED_TRY(EndTransmit(Runtime::Component::WitUnit{}));
  } else {
    EXPECTED_TRY(EndTransmit(Unexpected<WasiComponent::HttpError>(
        WasiComponent::HttpErrorKind::ConnectionTerminated)));
  }

  std::string Head;
  EXPECTED_TRY(auto Reply, WasiComponent::receiveHttp11(
                               Frame, std::move(*Conn), MethodName == "HEAD",
                               Options, FirstByte, nullptr, Head));
  if (Frame.isCancelled()) {
    return WasiComponent::fail<Runtime::Component::Own<Response>>(
        WasiComponent::HttpError(WasiComponent::HttpErrorKind::InternalError,
                                 "cancelled"));
  }
  if (!Reply) {
    return WasiComponent::fail<Runtime::Component::Own<Response>>(
        std::move(Reply.error()));
  }
  auto Resp = std::make_unique<Response>();
  Resp->StatusCode = (*Reply)->StatusCode;
  Resp->Headers = std::move((*Reply)->Headers);
  Resp->Body.Incoming = std::move((*Reply)->Body);
  return WasiComponent::HttpResult<Runtime::Component::Own<Response>>(
      Runtime::Component::Own<Response>{Http.Responses.add(std::move(Resp))});
}

HttpTypesInstance::HttpTypesInstance(HttpHost &HostHttp)
    : ComponentInstance("wasi:http/types@0.3.3") {
  const auto Mint = getTypeMinter();
  exportType("duration", Mint.primDefType(PrimValType::U64).getTypeIndex());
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
             Runtime::Component::Wit<HeaderError>::type(Mint).getTypeIndex());
  exportType(
      "request-options-error",
      Runtime::Component::Wit<RequestOptionsError>::type(Mint).getTypeIndex());
  exportType("field-name",
             Mint.primDefType(PrimValType::String).getTypeIndex());
  exportType(
      "field-value",
      Runtime::Component::Wit<std::vector<uint8_t>>::type(Mint).getTypeIndex());
  const uint32_t FieldsIdx = addHostResourceType<WasiComponent::Fields>(
      [&HostHttp](uint64_t Rep) { HostHttp.FieldsTable.remove(Rep); });
  exportType("fields", FieldsIdx);
  exportType("headers", FieldsIdx);
  exportType("trailers", FieldsIdx);
  // A message that goes unsent lets go of the ends of its body.
  auto DropBody = [this](MessageBody &Body) {
    for (const uint32_t HandleIdx :
         {Body.ContentsIdx, Body.TrailersIdx, Body.ResultIdx}) {
      dropHostStreamHandle(HandleIdx);
    }
  };
  const uint32_t RequestIdx =
      addHostResourceType<Request>([&HostHttp, DropBody](uint64_t Rep) {
        if (auto Unsent = HostHttp.Requests.remove(Rep)) {
          DropBody(Unsent->Body);
        }
      });
  exportType("request", RequestIdx);
  HostHttp.RequestType = *getTypeResource(RequestIdx);
  exportType("request-options",
             addHostResourceType<WasiComponent::RequestOptions>(
                 [&HostHttp](uint64_t Rep) {
                   HostHttp.RequestOptionsTable.remove(Rep);
                 }));
  exportType("status-code", Mint.primDefType(PrimValType::U16).getTypeIndex());
  const uint32_t ResponseIdx =
      addHostResourceType<Response>([&HostHttp, DropBody](uint64_t Rep) {
        if (auto Unsent = HostHttp.Responses.remove(Rep)) {
          DropBody(Unsent->Body);
        }
      });
  exportType("response", ResponseIdx);
  HostHttp.ResponseType = *getTypeResource(ResponseIdx);
  HostHttp.TransmitResultType = Runtime::Component::Wit<
      WasiComponent::HttpResult<Runtime::Component::WitUnit>>::type(Mint);
  HostHttp.TrailersType =
      Runtime::Component::Wit<WasiComponent::HttpResult<std::optional<
          Runtime::Component::Own<WasiComponent::Fields>>>>::type(Mint);

  addHostFunc("[constructor]fields",
              std::make_unique<WasiComponent::FieldsNew>(HostHttp.FieldsTable));
  addHostFunc("[static]fields.from-list",
              std::make_unique<FieldsFromList>(HostHttp));
  addHostFunc("[method]fields.get",
              std::make_unique<WasiComponent::FieldsGet>(HostHttp.FieldsTable));
  addHostFunc("[method]fields.has",
              std::make_unique<WasiComponent::FieldsHas>(HostHttp.FieldsTable));
  addHostFunc("[method]fields.set", std::make_unique<FieldsSet>(HostHttp));
  addHostFunc("[method]fields.delete",
              std::make_unique<FieldsDelete>(HostHttp));
  addHostFunc("[method]fields.get-and-delete",
              std::make_unique<FieldsGetAndDelete>(HostHttp));
  addHostFunc("[method]fields.append",
              std::make_unique<FieldsAppend>(HostHttp));
  addHostFunc(
      "[method]fields.copy-all",
      std::make_unique<WasiComponent::FieldsEntries>(HostHttp.FieldsTable));
  addHostFunc(
      "[method]fields.clone",
      std::make_unique<WasiComponent::FieldsClone>(HostHttp.FieldsTable));
  addHostFunc("[static]request.new", std::make_unique<RequestNew>(HostHttp));
  addHostFunc("[method]request.get-method",
              std::make_unique<RequestGetMethod>(HostHttp));
  addHostFunc("[method]request.set-method",
              std::make_unique<RequestSetMethod>(HostHttp));
  addHostFunc("[method]request.get-path-with-query",
              std::make_unique<RequestGetPathWithQuery>(HostHttp));
  addHostFunc("[method]request.set-path-with-query",
              std::make_unique<RequestSetPathWithQuery>(HostHttp));
  addHostFunc("[method]request.get-scheme",
              std::make_unique<RequestGetScheme>(HostHttp));
  addHostFunc("[method]request.set-scheme",
              std::make_unique<RequestSetScheme>(HostHttp));
  addHostFunc("[method]request.get-authority",
              std::make_unique<RequestGetAuthority>(HostHttp));
  addHostFunc("[method]request.set-authority",
              std::make_unique<RequestSetAuthority>(HostHttp));
  addHostFunc("[method]request.get-options",
              std::make_unique<RequestGetOptions>(HostHttp));
  addHostFunc("[method]request.get-headers",
              std::make_unique<RequestGetHeaders>(HostHttp));
  addHostFunc("[static]request.consume-body",
              std::make_unique<RequestConsumeBody>(HostHttp));
  addHostFunc("[constructor]request-options",
              std::make_unique<WasiComponent::RequestOptionsNew>(
                  HostHttp.RequestOptionsTable));
  addHostFunc(
      "[method]request-options.get-connect-timeout",
      std::make_unique<WasiComponent::RequestOptionsGetTimeout>(
          HostHttp.RequestOptionsTable, WasiComponent::TimeoutKind::Connect));
  addHostFunc("[method]request-options.set-connect-timeout",
              std::make_unique<RequestOptionsSetTimeout>(
                  HostHttp, WasiComponent::TimeoutKind::Connect));
  addHostFunc(
      "[method]request-options.get-first-byte-timeout",
      std::make_unique<WasiComponent::RequestOptionsGetTimeout>(
          HostHttp.RequestOptionsTable, WasiComponent::TimeoutKind::FirstByte));
  addHostFunc("[method]request-options.set-first-byte-timeout",
              std::make_unique<RequestOptionsSetTimeout>(
                  HostHttp, WasiComponent::TimeoutKind::FirstByte));
  addHostFunc("[method]request-options.get-between-bytes-timeout",
              std::make_unique<WasiComponent::RequestOptionsGetTimeout>(
                  HostHttp.RequestOptionsTable,
                  WasiComponent::TimeoutKind::BetweenBytes));
  addHostFunc("[method]request-options.set-between-bytes-timeout",
              std::make_unique<RequestOptionsSetTimeout>(
                  HostHttp, WasiComponent::TimeoutKind::BetweenBytes));
  addHostFunc("[method]request-options.clone",
              std::make_unique<RequestOptionsClone>(HostHttp));
  addHostFunc("[static]response.new", std::make_unique<ResponseNew>(HostHttp));
  addHostFunc("[method]response.get-status-code",
              std::make_unique<ResponseGetStatusCode>(HostHttp));
  addHostFunc("[method]response.set-status-code",
              std::make_unique<ResponseSetStatusCode>(HostHttp));
  addHostFunc("[method]response.get-headers",
              std::make_unique<ResponseGetHeaders>(HostHttp));
  addHostFunc("[static]response.consume-body",
              std::make_unique<ResponseConsumeBody>(HostHttp));
}

ClientInstance::ClientInstance(HttpHost &HostHttp)
    : ComponentInstance("wasi:http/client@0.3.3") {
  exportType("request", addSharedResourceType<Request>(HostHttp.RequestType));
  exportType("response",
             addSharedResourceType<Response>(HostHttp.ResponseType));
  exportType(
      "error-code",
      Runtime::Component::Wit<WasiComponent::HttpError>::type(getTypeMinter())
          .getTypeIndex());
  addHostFunc("send", std::make_unique<ClientSend>(HostHttp));
}

HandlerInstance::HandlerInstance(HttpHost &HostHttp)
    : ComponentInstance("wasi:http/handler@0.3.3") {
  exportType("request", addSharedResourceType<Request>(HostHttp.RequestType));
  exportType("response",
             addSharedResourceType<Response>(HostHttp.ResponseType));
  exportType(
      "error-code",
      Runtime::Component::Wit<WasiComponent::HttpError>::type(getTypeMinter())
          .getTypeIndex());
  addHostFunc("handle", std::make_unique<ClientSend>(HostHttp));
}

std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newHttpInstances(HttpHost &HostHttp) {
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Insts;
  Insts.push_back(std::make_unique<HttpTypesInstance>(HostHttp));
  Insts.push_back(std::make_unique<ClientInstance>(HostHttp));
  Insts.push_back(std::make_unique<HandlerInstance>(HostHttp));
  return Insts;
}

} // namespace WasiP3
} // namespace Host
} // namespace WasmEdge
