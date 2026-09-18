// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/p2/http.h - wasi:http host ---------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the host component instances of `wasi:http@0.2.12`.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "common/errcode.h"
#include "common/expected.h"
#include "host/wasi/component/connection.h"
#include "host/wasi/component/http.h"
#include "host/wasi/p2/io.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/hostfunc.h"
#include "runtime/component/wit.h"
#include "runtime/instance/component/component.h"
#include "runtime/instance/component/resource.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WasiP2 {

/// What `get` of a future answers: nothing yet, the outcome, or an error for
/// an outcome that was taken already.
template <typename T>
using FutureResult = std::optional<
    Expected<WasiComponent::HttpResult<T>, Runtime::Component::WitUnit>>;

/// A body the guest writes; its table entry lives as long as its parent.
struct OutgoingBody {
  /// The bytes written and not sent yet.
  std::vector<uint8_t> Data;
  /// The length the headers of the parent declare, and the bytes written.
  std::optional<uint64_t> Length;
  uint64_t Written = 0;
  /// The stream handed out, 0 for none.
  uint64_t StreamRep = 0;
  /// The outparam a server sends the body for, 0 for none.
  uint64_t ParamRep = 0;
  /// The body of a response; else of a request.
  bool IsResponse = false;
  bool IsFinished = false;
  /// The guest dropped the handle; the entry stays for its parent.
  bool IsDropped = false;
  /// Nobody takes more bytes.
  bool IsClosed = false;
  /// An exchange sends the body behind the response it got: the entry goes
  /// with it, not with the future.
  bool HasExchange = false;
  std::optional<WasiComponent::Fields> Trailers;
};

/// BodyRep names the entry of the outgoing body table, 0 for none.
struct OutgoingRequest : WasiComponent::RequestHead {
  uint64_t BodyRep = 0;
};

/// BodyRep names the entry of the outgoing body table, 0 for none.
struct OutgoingResponse {
  uint16_t StatusCode = 200;
  WasiComponent::Fields Headers;
  uint64_t BodyRep = 0;
};

/// How far the response of an outparam is on the connection of a server.
enum class ResponseOutparamState : uint8_t {
  Head,
  Body,
  /// The end of the body waits in the outbox.
  Queued,
  Done,
  Failed,
};

/// What an `incoming-handler` sets: the response or the error.
/// A set outparam stays in its table until the embedder removes it.
struct ResponseOutparam {
  std::optional<WasiComponent::HttpResult<OutgoingResponse>> Response;
  /// The connection a server answers on; without one the embedder takes the
  /// response from here.
  std::shared_ptr<WasiComponent::Connection> Conn;
  /// The time the client may take none of the bytes that wait, set with the
  /// connection, and when that time is over.
  uint64_t BetweenBytes = 0;
  std::optional<std::chrono::steady_clock::time_point> Deadline;
  ResponseOutparamState Status = ResponseOutparamState::Head;
  /// The request asked for the head alone.
  bool IsHead = false;
  bool IsChunked = false;
  /// The bytes the connection did not take yet.
  std::vector<uint8_t> Outbox;
};

/// The trailers of an incoming body, ready once the body reached its end.
struct FutureTrailers {
  std::unique_ptr<WasiComponent::IncomingBody> Body;
  bool IsTaken = false;
};

/// The response of `outgoing-handler.handle`, set once the exchange ends.
struct FutureIncomingResponse {
  OutgoingRequest Request;
  WasiComponent::RequestOptions Options;
  std::optional<WasiComponent::HttpResult<
      std::unique_ptr<WasiComponent::IncomingResponse>>>
      Result;
  bool IsTaken = false;
};

/// The tables of the http resources, shared by the instances of the package.
struct HttpHost {
  HttpHost(IoHost &HostIo) noexcept : Io(HostIo) {}
  IoHost &Io;
  Runtime::Component::ResourceTable<WasiComponent::Fields> FieldsTable;
  Runtime::Component::ResourceTable<WasiComponent::IncomingRequest>
      IncomingRequests;
  Runtime::Component::ResourceTable<OutgoingRequest> OutgoingRequests;
  Runtime::Component::ResourceTable<WasiComponent::RequestOptions>
      RequestOptionsTable;
  Runtime::Component::ResourceTable<ResponseOutparam> Outparams;
  Runtime::Component::ResourceTable<WasiComponent::IncomingResponse>
      IncomingResponses;
  Runtime::Component::ResourceTable<WasiComponent::IncomingBody> IncomingBodies;
  Runtime::Component::ResourceTable<FutureTrailers> FutureTrailersTable;
  Runtime::Component::ResourceTable<OutgoingResponse> OutgoingResponses;
  Runtime::Component::ResourceTable<OutgoingBody> OutgoingBodies;
  Runtime::Component::ResourceTable<FutureIncomingResponse>
      FutureIncomingResponses;
  const Runtime::Instance::Component::ResourceTypeInstance
      *OutgoingRequestType = nullptr;
  const Runtime::Instance::Component::ResourceTypeInstance *RequestOptionsType =
      nullptr;
  const Runtime::Instance::Component::ResourceTypeInstance
      *FutureIncomingResponseType = nullptr;

  /// Run the exchange of the future at Rep: the request leaves as its body is
  /// written, and the response is there once its head arrived.
  Expect<void> runExchange(Runtime::Component::CallingFrame &Frame,
                           uint64_t Rep);
  /// Send what there is of the response of the outparam at Rep, without
  /// blocking; false while the connection takes no more of what waits.
  bool sendResponse(uint64_t Rep) noexcept;
};

/// The base of the http functions: the tables they resolve in.
template <typename T>
class HttpFunction : public Runtime::Component::HostFunction<T> {
public:
  HttpFunction(HttpHost &HostHttp) noexcept : Http(HostHttp) {}

protected:
  HttpHost &Http;
};

/// `[constructor]fields`
class FieldsNew : public HttpFunction<FieldsNew> {
public:
  FieldsNew(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Runtime::Component::Own<WasiComponent::Fields>>
  body(Runtime::Component::CallingFrame &Frame);
};

/// `[static]fields.from-list`
class FieldsFromList : public HttpFunction<FieldsFromList> {
public:
  static constexpr const char *ParamNames[] = {"entries"};
  FieldsFromList(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Expected<Runtime::Component::Own<WasiComponent::Fields>,
                  WasiComponent::HeaderError>>
  body(Runtime::Component::CallingFrame &Frame,
       std::vector<std::tuple<std::string, std::vector<uint8_t>>> Entries);
};

/// `[method]fields.get`
class FieldsGet : public HttpFunction<FieldsGet> {
public:
  static constexpr const char *ParamNames[] = {"self", "name"};
  FieldsGet(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<std::vector<std::vector<uint8_t>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WasiComponent::Fields> Self,
       std::string Name);
};

/// `[method]fields.has`
class FieldsHas : public HttpFunction<FieldsHas> {
public:
  static constexpr const char *ParamNames[] = {"self", "name"};
  FieldsHas(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<bool> body(Runtime::Component::CallingFrame &Frame,
                    Runtime::Component::Borrow<WasiComponent::Fields> Self,
                    std::string Name);
};

/// `[method]fields.set`
class FieldsSet : public HttpFunction<FieldsSet> {
public:
  static constexpr const char *ParamNames[] = {"self", "name", "value"};
  FieldsSet(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Expected<Runtime::Component::WitUnit, WasiComponent::HeaderError>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WasiComponent::Fields> Self, std::string Name,
       std::vector<std::vector<uint8_t>> Values);
};

/// `[method]fields.delete`
class FieldsDelete : public HttpFunction<FieldsDelete> {
public:
  static constexpr const char *ParamNames[] = {"self", "name"};
  FieldsDelete(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Expected<Runtime::Component::WitUnit, WasiComponent::HeaderError>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WasiComponent::Fields> Self,
       std::string Name);
};

/// `[method]fields.append`
class FieldsAppend : public HttpFunction<FieldsAppend> {
public:
  static constexpr const char *ParamNames[] = {"self", "name", "value"};
  FieldsAppend(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Expected<Runtime::Component::WitUnit, WasiComponent::HeaderError>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WasiComponent::Fields> Self, std::string Name,
       std::vector<uint8_t> Value);
};

/// `[method]fields.entries`
class FieldsEntries : public HttpFunction<FieldsEntries> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  FieldsEntries(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<std::vector<std::tuple<std::string, std::vector<uint8_t>>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WasiComponent::Fields> Self);
};

/// `[method]fields.clone`
class FieldsClone : public HttpFunction<FieldsClone> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  FieldsClone(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Runtime::Component::Own<WasiComponent::Fields>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WasiComponent::Fields> Self);
};

/// `[method]incoming-request.method`
class IncomingRequestMethod : public HttpFunction<IncomingRequestMethod> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  IncomingRequestMethod(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<WasiComponent::Method>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WasiComponent::IncomingRequest> Self);
};

/// `[method]incoming-request.path-with-query`
class IncomingRequestPathWithQuery
    : public HttpFunction<IncomingRequestPathWithQuery> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  IncomingRequestPathWithQuery(HttpHost &HostHttp) noexcept
      : HttpFunction(HostHttp) {}
  Expect<std::optional<std::string>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WasiComponent::IncomingRequest> Self);
};

/// `[method]incoming-request.scheme`
class IncomingRequestScheme : public HttpFunction<IncomingRequestScheme> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  IncomingRequestScheme(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<std::optional<WasiComponent::Scheme>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WasiComponent::IncomingRequest> Self);
};

/// `[method]incoming-request.authority`
class IncomingRequestAuthority : public HttpFunction<IncomingRequestAuthority> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  IncomingRequestAuthority(HttpHost &HostHttp) noexcept
      : HttpFunction(HostHttp) {}
  Expect<std::optional<std::string>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WasiComponent::IncomingRequest> Self);
};

/// `[method]incoming-request.headers`
class IncomingRequestHeaders : public HttpFunction<IncomingRequestHeaders> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  IncomingRequestHeaders(HttpHost &HostHttp) noexcept
      : HttpFunction(HostHttp) {}
  Expect<Runtime::Component::Own<WasiComponent::Fields>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WasiComponent::IncomingRequest> Self);
};

/// `[method]incoming-request.consume`
class IncomingRequestConsume : public HttpFunction<IncomingRequestConsume> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  IncomingRequestConsume(HttpHost &HostHttp) noexcept
      : HttpFunction(HostHttp) {}
  Expect<Expected<Runtime::Component::Own<WasiComponent::IncomingBody>,
                  Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WasiComponent::IncomingRequest> Self);
};

/// `[constructor]outgoing-request`
class OutgoingRequestNew : public HttpFunction<OutgoingRequestNew> {
public:
  static constexpr const char *ParamNames[] = {"headers"};
  OutgoingRequestNew(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Runtime::Component::Own<OutgoingRequest>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Own<WasiComponent::Fields> Headers);
};

/// `[method]outgoing-request.body`
class OutgoingRequestBody : public HttpFunction<OutgoingRequestBody> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  OutgoingRequestBody(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Expected<Runtime::Component::Own<OutgoingBody>,
                  Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutgoingRequest> Self);
};

/// `[method]outgoing-request.method`
class OutgoingRequestMethod : public HttpFunction<OutgoingRequestMethod> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  OutgoingRequestMethod(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<WasiComponent::Method>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutgoingRequest> Self);
};

/// `[method]outgoing-request.set-method`
class OutgoingRequestSetMethod : public HttpFunction<OutgoingRequestSetMethod> {
public:
  static constexpr const char *ParamNames[] = {"self", "method"};
  OutgoingRequestSetMethod(HttpHost &HostHttp) noexcept
      : HttpFunction(HostHttp) {}
  Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutgoingRequest> Self,
       WasiComponent::Method NewMethod);
};

/// `[method]outgoing-request.path-with-query`
class OutgoingRequestPathWithQuery
    : public HttpFunction<OutgoingRequestPathWithQuery> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  OutgoingRequestPathWithQuery(HttpHost &HostHttp) noexcept
      : HttpFunction(HostHttp) {}
  Expect<std::optional<std::string>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutgoingRequest> Self);
};

/// `[method]outgoing-request.set-path-with-query`
class OutgoingRequestSetPathWithQuery
    : public HttpFunction<OutgoingRequestSetPathWithQuery> {
public:
  static constexpr const char *ParamNames[] = {"self", "path-with-query"};
  OutgoingRequestSetPathWithQuery(HttpHost &HostHttp) noexcept
      : HttpFunction(HostHttp) {}
  Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutgoingRequest> Self,
       std::optional<std::string> PathWithQuery);
};

/// `[method]outgoing-request.scheme`
class OutgoingRequestScheme : public HttpFunction<OutgoingRequestScheme> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  OutgoingRequestScheme(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<std::optional<WasiComponent::Scheme>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutgoingRequest> Self);
};

/// `[method]outgoing-request.set-scheme`
class OutgoingRequestSetScheme : public HttpFunction<OutgoingRequestSetScheme> {
public:
  static constexpr const char *ParamNames[] = {"self", "scheme"};
  OutgoingRequestSetScheme(HttpHost &HostHttp) noexcept
      : HttpFunction(HostHttp) {}
  Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutgoingRequest> Self,
       std::optional<WasiComponent::Scheme> NewScheme);
};

/// `[method]outgoing-request.authority`
class OutgoingRequestAuthority : public HttpFunction<OutgoingRequestAuthority> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  OutgoingRequestAuthority(HttpHost &HostHttp) noexcept
      : HttpFunction(HostHttp) {}
  Expect<std::optional<std::string>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutgoingRequest> Self);
};

/// `[method]outgoing-request.set-authority`
class OutgoingRequestSetAuthority
    : public HttpFunction<OutgoingRequestSetAuthority> {
public:
  static constexpr const char *ParamNames[] = {"self", "authority"};
  OutgoingRequestSetAuthority(HttpHost &HostHttp) noexcept
      : HttpFunction(HostHttp) {}
  Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutgoingRequest> Self,
       std::optional<std::string> Authority);
};

/// `[method]outgoing-request.headers`
class OutgoingRequestHeaders : public HttpFunction<OutgoingRequestHeaders> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  OutgoingRequestHeaders(HttpHost &HostHttp) noexcept
      : HttpFunction(HostHttp) {}
  Expect<Runtime::Component::Own<WasiComponent::Fields>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutgoingRequest> Self);
};

/// `[constructor]request-options`
class RequestOptionsNew : public HttpFunction<RequestOptionsNew> {
public:
  RequestOptionsNew(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Runtime::Component::Own<WasiComponent::RequestOptions>>
  body(Runtime::Component::CallingFrame &Frame);
};

/// `[method]request-options.connect-timeout` and the other two getters
class RequestOptionsGetTimeout : public HttpFunction<RequestOptionsGetTimeout> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  RequestOptionsGetTimeout(HttpHost &HostHttp,
                           WasiComponent::TimeoutKind TimeoutKind) noexcept
      : HttpFunction(HostHttp), Kind(TimeoutKind) {}
  Expect<std::optional<uint64_t>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WasiComponent::RequestOptions> Self);

private:
  WasiComponent::TimeoutKind Kind;
};

/// `[method]request-options.set-connect-timeout` and the other two setters
class RequestOptionsSetTimeout : public HttpFunction<RequestOptionsSetTimeout> {
public:
  static constexpr const char *ParamNames[] = {"self", "duration"};
  RequestOptionsSetTimeout(HttpHost &HostHttp,
                           WasiComponent::TimeoutKind TimeoutKind) noexcept
      : HttpFunction(HostHttp), Kind(TimeoutKind) {}
  Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WasiComponent::RequestOptions> Self,
       std::optional<uint64_t> Duration);

private:
  WasiComponent::TimeoutKind Kind;
};

/// `[static]response-outparam.set`
class ResponseOutparamSet : public HttpFunction<ResponseOutparamSet> {
public:
  static constexpr const char *ParamNames[] = {"param", "response"};
  ResponseOutparamSet(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<void>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Own<ResponseOutparam> Param,
       WasiComponent::HttpResult<Runtime::Component::Own<OutgoingResponse>>
           Response);
};

/// `[method]incoming-response.status`
class IncomingResponseStatus : public HttpFunction<IncomingResponseStatus> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  IncomingResponseStatus(HttpHost &HostHttp) noexcept
      : HttpFunction(HostHttp) {}
  Expect<uint16_t>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WasiComponent::IncomingResponse> Self);
};

/// `[method]incoming-response.headers`
class IncomingResponseHeaders : public HttpFunction<IncomingResponseHeaders> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  IncomingResponseHeaders(HttpHost &HostHttp) noexcept
      : HttpFunction(HostHttp) {}
  Expect<Runtime::Component::Own<WasiComponent::Fields>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WasiComponent::IncomingResponse> Self);
};

/// `[method]incoming-response.consume`
class IncomingResponseConsume : public HttpFunction<IncomingResponseConsume> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  IncomingResponseConsume(HttpHost &HostHttp) noexcept
      : HttpFunction(HostHttp) {}
  Expect<Expected<Runtime::Component::Own<WasiComponent::IncomingBody>,
                  Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WasiComponent::IncomingResponse> Self);
};

/// `[method]incoming-body.stream`
class IncomingBodyStream : public HttpFunction<IncomingBodyStream> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  IncomingBodyStream(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Expected<Runtime::Component::Own<InputStream>,
                  Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WasiComponent::IncomingBody> Self);
};

/// `[static]incoming-body.finish`
class IncomingBodyFinish : public HttpFunction<IncomingBodyFinish> {
public:
  static constexpr const char *ParamNames[] = {"this"};
  IncomingBodyFinish(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Runtime::Component::Own<FutureTrailers>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Own<WasiComponent::IncomingBody> This);
};

/// `[method]future-trailers.subscribe`
class FutureTrailersSubscribe : public HttpFunction<FutureTrailersSubscribe> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  FutureTrailersSubscribe(HttpHost &HostHttp) noexcept
      : HttpFunction(HostHttp) {}
  Expect<Runtime::Component::Own<PollSource>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<FutureTrailers> Self);
};

/// `[method]future-trailers.get`
class FutureTrailersGet : public HttpFunction<FutureTrailersGet> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  FutureTrailersGet(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<FutureResult<
      std::optional<Runtime::Component::Own<WasiComponent::Fields>>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<FutureTrailers> Self);
};

/// `[constructor]outgoing-response`
class OutgoingResponseNew : public HttpFunction<OutgoingResponseNew> {
public:
  static constexpr const char *ParamNames[] = {"headers"};
  OutgoingResponseNew(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Runtime::Component::Own<OutgoingResponse>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Own<WasiComponent::Fields> Headers);
};

/// `[method]outgoing-response.status-code`
class OutgoingResponseStatusCode
    : public HttpFunction<OutgoingResponseStatusCode> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  OutgoingResponseStatusCode(HttpHost &HostHttp) noexcept
      : HttpFunction(HostHttp) {}
  Expect<uint16_t> body(Runtime::Component::CallingFrame &Frame,
                        Runtime::Component::Borrow<OutgoingResponse> Self);
};

/// `[method]outgoing-response.set-status-code`
class OutgoingResponseSetStatusCode
    : public HttpFunction<OutgoingResponseSetStatusCode> {
public:
  static constexpr const char *ParamNames[] = {"self", "status-code"};
  OutgoingResponseSetStatusCode(HttpHost &HostHttp) noexcept
      : HttpFunction(HostHttp) {}
  Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutgoingResponse> Self, uint16_t StatusCode);
};

/// `[method]outgoing-response.headers`
class OutgoingResponseHeaders : public HttpFunction<OutgoingResponseHeaders> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  OutgoingResponseHeaders(HttpHost &HostHttp) noexcept
      : HttpFunction(HostHttp) {}
  Expect<Runtime::Component::Own<WasiComponent::Fields>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutgoingResponse> Self);
};

/// `[method]outgoing-response.body`
class OutgoingResponseBody : public HttpFunction<OutgoingResponseBody> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  OutgoingResponseBody(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Expected<Runtime::Component::Own<OutgoingBody>,
                  Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutgoingResponse> Self);
};

/// `[method]outgoing-body.write`
class OutgoingBodyWrite : public HttpFunction<OutgoingBodyWrite> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  OutgoingBodyWrite(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Expected<Runtime::Component::Own<OutputStream>,
                  Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutgoingBody> Self);
};

/// `[static]outgoing-body.finish`
class OutgoingBodyFinish : public HttpFunction<OutgoingBodyFinish> {
public:
  static constexpr const char *ParamNames[] = {"this", "trailers"};
  OutgoingBodyFinish(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<WasiComponent::HttpResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Own<OutgoingBody> This,
       std::optional<Runtime::Component::Own<WasiComponent::Fields>> Trailers);
};

/// `[method]future-incoming-response.subscribe`
class FutureIncomingResponseSubscribe
    : public HttpFunction<FutureIncomingResponseSubscribe> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  FutureIncomingResponseSubscribe(HttpHost &HostHttp) noexcept
      : HttpFunction(HostHttp) {}
  Expect<Runtime::Component::Own<PollSource>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<FutureIncomingResponse> Self);
};

/// `[method]future-incoming-response.get`
class FutureIncomingResponseGet
    : public HttpFunction<FutureIncomingResponseGet> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  FutureIncomingResponseGet(HttpHost &HostHttp) noexcept
      : HttpFunction(HostHttp) {}
  Expect<FutureResult<Runtime::Component::Own<WasiComponent::IncomingResponse>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<FutureIncomingResponse> Self);
};

/// `http-error-code: func(err: borrow<io-error>) -> option<error-code>`
class HttpErrorCode : public HttpFunction<HttpErrorCode> {
public:
  static constexpr const char *ParamNames[] = {"err"};
  HttpErrorCode(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<std::optional<WasiComponent::HttpError>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<IoError> Err);
};

/// `outgoing-handler.handle`
class OutgoingHandle : public HttpFunction<OutgoingHandle> {
public:
  static constexpr const char *ParamNames[] = {"request", "options"};
  OutgoingHandle(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<WasiComponent::HttpResult<
      Runtime::Component::Own<FutureIncomingResponse>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Own<OutgoingRequest> Request,
       std::optional<Runtime::Component::Own<WasiComponent::RequestOptions>>
           Options);
};

/// `wasi:http/types@0.2.12`
class HttpTypesInstance : public Runtime::Instance::ComponentInstance {
public:
  HttpTypesInstance(HttpHost &HostHttp);
};

/// `wasi:http/outgoing-handler@0.2.12`
class OutgoingHandlerInstance : public Runtime::Instance::ComponentInstance {
public:
  OutgoingHandlerInstance(HttpHost &HostHttp);
};

/// The two instances of `wasi:http@0.2.12`, in order.
std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newHttpInstances(HttpHost &HostHttp);

} // namespace WasiP2
} // namespace Host
} // namespace WasmEdge
