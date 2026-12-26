// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/p3/http.h - wasi:http host ---------------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the host component instances of `wasi:http@0.3.3`.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "common/errcode.h"
#include "common/expected.h"
#include "host/wasi/component/http.h"
#include "host/wasi/component/result.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/hostfunc.h"
#include "runtime/component/wit.h"
#include "runtime/instance/component/component.h"
#include "runtime/instance/component/resource.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WasiP3 {

/// `header-error` of 0.3: the 0.2 cases, `size-exceeded`, and `other`.
enum class HeaderError : uint32_t {
  InvalidSyntax,
  Forbidden,
  Immutable,
  SizeExceeded,
  Other,
};

/// `request-options-error`
enum class RequestOptionsError : uint32_t { NotSupported, Immutable, Other };

/// A message body; its handles are indices in the stream table, 0 for none.
struct MessageBody {
  uint32_t ContentsIdx = 0;
  uint32_t TrailersIdx = 0;
  /// The body of a message the host received, null for one a guest built.
  std::unique_ptr<WasiComponent::IncomingBody> Incoming;
  /// The writable end of the future that tells how the transmit ended.
  uint32_t ResultIdx = 0;
};

/// `request`
struct Request : WasiComponent::RequestHead {
  std::optional<WasiComponent::RequestOptions> Options;
  MessageBody Body;
};

/// `response`
struct Response {
  uint16_t StatusCode = 200;
  WasiComponent::Fields Headers;
  MessageBody Body;
};

/// The tables and the element types of the http resources.
struct HttpHost {
  Runtime::Component::ResourceTable<WasiComponent::Fields> FieldsTable;
  Runtime::Component::ResourceTable<Request> Requests;
  Runtime::Component::ResourceTable<WasiComponent::RequestOptions>
      RequestOptionsTable;
  Runtime::Component::ResourceTable<Response> Responses;
  /// The received bodies a task streams to their consumers.
  Runtime::Component::ResourceTable<WasiComponent::IncomingBody> IncomingBodies;
  const Runtime::Instance::Component::ResourceTypeInstance *RequestType =
      nullptr;
  const Runtime::Instance::Component::ResourceTypeInstance *ResponseType =
      nullptr;
  /// The element types of the futures the types instance hands out.
  ComponentValType TransmitResultType;
  ComponentValType TrailersType;

  /// The body a guest builds a request or response from; TransmitResult gets
  /// the future the guest reads the result of the transmit from.
  MessageBody
  newBody(Runtime::Component::CallingFrame &Frame,
          std::optional<Runtime::Component::Stream<uint8_t>> &Contents,
          Runtime::Component::Future<WasiComponent::HttpResult<
              std::optional<Runtime::Component::Own<WasiComponent::Fields>>>>
              &Trailers,
          Runtime::Component::Future<
              WasiComponent::HttpResult<Runtime::Component::WitUnit>>
              &TransmitResult);
  /// The streams a consumer reads a body through; Body may be null.
  /// A received body moves out of Body to the task that streams it.
  Expect<std::tuple<
      Runtime::Component::Stream<uint8_t>,
      Runtime::Component::Future<WasiComponent::HttpResult<
          std::optional<Runtime::Component::Own<WasiComponent::Fields>>>>>>
  consume(Runtime::Component::CallingFrame &Frame, MessageBody *Body,
          Runtime::Component::Future<
              WasiComponent::HttpResult<Runtime::Component::WitUnit>> &Res);
  /// Stream the received body at Rep into the stream DataIdx as it arrives,
  /// then resolve the future TrailersIdx.
  Expect<void> runBody(Runtime::Component::CallingFrame &Frame, uint64_t Rep,
                       uint32_t DataIdx, uint32_t TrailersIdx);
  /// Drop the ends of Body nobody reads or resolves any more.
  void releaseBody(Runtime::Component::CallingFrame &Frame,
                   MessageBody &Body) noexcept;
};

} // namespace WasiP3
} // namespace Host

namespace Runtime {
namespace Component {

template <>
struct Wit<Host::WasiP3::HeaderError>
    : WitEnumVariant<Host::WasiP3::HeaderError> {
  static constexpr const char *Labels[] = {"invalid-syntax", "forbidden",
                                           "immutable", "size-exceeded"};
};

template <>
struct Wit<Host::WasiP3::RequestOptionsError>
    : WitEnumVariant<Host::WasiP3::RequestOptionsError> {
  static constexpr const char *Labels[] = {"not-supported", "immutable"};
};

} // namespace Component
} // namespace Runtime

namespace Host {
namespace WasiP3 {

/// The base of the http functions: the tables they resolve in.
template <typename T>
class HttpFunction : public Runtime::Component::HostFunction<T> {
public:
  HttpFunction(HttpHost &HostHttp, bool IsAsync = false) noexcept
      : Runtime::Component::HostFunction<T>(IsAsync), Http(HostHttp) {}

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
  Expect<Expected<Runtime::Component::Own<WasiComponent::Fields>, HeaderError>>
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
  Expect<Expected<Runtime::Component::WitUnit, HeaderError>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WasiComponent::Fields> Self, std::string Name,
       std::vector<std::vector<uint8_t>> Values);
};

/// `[method]fields.delete`
class FieldsDelete : public HttpFunction<FieldsDelete> {
public:
  static constexpr const char *ParamNames[] = {"self", "name"};
  FieldsDelete(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Expected<Runtime::Component::WitUnit, HeaderError>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WasiComponent::Fields> Self,
       std::string Name);
};

/// `[method]fields.get-and-delete`
class FieldsGetAndDelete : public HttpFunction<FieldsGetAndDelete> {
public:
  static constexpr const char *ParamNames[] = {"self", "name"};
  FieldsGetAndDelete(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Expected<std::vector<std::vector<uint8_t>>, HeaderError>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WasiComponent::Fields> Self,
       std::string Name);
};

/// `[method]fields.append`
class FieldsAppend : public HttpFunction<FieldsAppend> {
public:
  static constexpr const char *ParamNames[] = {"self", "name", "value"};
  FieldsAppend(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Expected<Runtime::Component::WitUnit, HeaderError>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WasiComponent::Fields> Self, std::string Name,
       std::vector<uint8_t> Value);
};

/// `[method]fields.copy-all`
class FieldsCopyAll : public HttpFunction<FieldsCopyAll> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  FieldsCopyAll(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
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

/// `[static]request.new`
class RequestNew : public HttpFunction<RequestNew> {
public:
  static constexpr const char *ParamNames[] = {"headers", "contents",
                                               "trailers", "options"};
  RequestNew(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<std::tuple<Runtime::Component::Own<Request>,
                    Runtime::Component::Future<WasiComponent::HttpResult<
                        Runtime::Component::WitUnit>>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Own<WasiComponent::Fields> Headers,
       std::optional<Runtime::Component::Stream<uint8_t>> Contents,
       Runtime::Component::Future<WasiComponent::HttpResult<
           std::optional<Runtime::Component::Own<WasiComponent::Fields>>>>
           Trailers,
       std::optional<Runtime::Component::Own<WasiComponent::RequestOptions>>
           Options);
};

/// `[method]request.get-method`
class RequestGetMethod : public HttpFunction<RequestGetMethod> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  RequestGetMethod(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<WasiComponent::Method> body(Runtime::Component::CallingFrame &Frame,
                                     Runtime::Component::Borrow<Request> Self);
};

/// `[method]request.set-method`
class RequestSetMethod : public HttpFunction<RequestSetMethod> {
public:
  static constexpr const char *ParamNames[] = {"self", "method"};
  RequestSetMethod(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<Request> Self,
       WasiComponent::Method NewMethod);
};

/// `[method]request.get-path-with-query`
class RequestGetPathWithQuery : public HttpFunction<RequestGetPathWithQuery> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  RequestGetPathWithQuery(HttpHost &HostHttp) noexcept
      : HttpFunction(HostHttp) {}
  Expect<std::optional<std::string>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<Request> Self);
};

/// `[method]request.set-path-with-query`
class RequestSetPathWithQuery : public HttpFunction<RequestSetPathWithQuery> {
public:
  static constexpr const char *ParamNames[] = {"self", "path-with-query"};
  RequestSetPathWithQuery(HttpHost &HostHttp) noexcept
      : HttpFunction(HostHttp) {}
  Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<Request> Self,
       std::optional<std::string> PathWithQuery);
};

/// `[method]request.get-scheme`
class RequestGetScheme : public HttpFunction<RequestGetScheme> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  RequestGetScheme(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<std::optional<WasiComponent::Scheme>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<Request> Self);
};

/// `[method]request.set-scheme`
class RequestSetScheme : public HttpFunction<RequestSetScheme> {
public:
  static constexpr const char *ParamNames[] = {"self", "scheme"};
  RequestSetScheme(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<Request> Self,
       std::optional<WasiComponent::Scheme> NewScheme);
};

/// `[method]request.get-authority`
class RequestGetAuthority : public HttpFunction<RequestGetAuthority> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  RequestGetAuthority(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<std::optional<std::string>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<Request> Self);
};

/// `[method]request.set-authority`
class RequestSetAuthority : public HttpFunction<RequestSetAuthority> {
public:
  static constexpr const char *ParamNames[] = {"self", "authority"};
  RequestSetAuthority(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<Request> Self,
       std::optional<std::string> Authority);
};

/// `[method]request.get-options`
class RequestGetOptions : public HttpFunction<RequestGetOptions> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  RequestGetOptions(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<std::optional<Runtime::Component::Own<WasiComponent::RequestOptions>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<Request> Self);
};

/// `[method]request.get-headers`
class RequestGetHeaders : public HttpFunction<RequestGetHeaders> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  RequestGetHeaders(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Runtime::Component::Own<WasiComponent::Fields>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<Request> Self);
};

/// `[static]request.consume-body`
class RequestConsumeBody : public HttpFunction<RequestConsumeBody> {
public:
  static constexpr const char *ParamNames[] = {"this", "res"};
  RequestConsumeBody(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<std::tuple<
      Runtime::Component::Stream<uint8_t>,
      Runtime::Component::Future<WasiComponent::HttpResult<
          std::optional<Runtime::Component::Own<WasiComponent::Fields>>>>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Own<Request> This,
       Runtime::Component::Future<
           WasiComponent::HttpResult<Runtime::Component::WitUnit>>
           Res);
};

/// `[constructor]request-options`
class RequestOptionsNew : public HttpFunction<RequestOptionsNew> {
public:
  RequestOptionsNew(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Runtime::Component::Own<WasiComponent::RequestOptions>>
  body(Runtime::Component::CallingFrame &Frame);
};

/// `[method]request-options.get-connect-timeout` and the other two getters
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
  Expect<Expected<Runtime::Component::WitUnit, RequestOptionsError>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WasiComponent::RequestOptions> Self,
       std::optional<uint64_t> Duration);

private:
  WasiComponent::TimeoutKind Kind;
};

/// `[method]request-options.clone`
class RequestOptionsClone : public HttpFunction<RequestOptionsClone> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  RequestOptionsClone(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Runtime::Component::Own<WasiComponent::RequestOptions>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<WasiComponent::RequestOptions> Self);
};

/// `[static]response.new`
class ResponseNew : public HttpFunction<ResponseNew> {
public:
  static constexpr const char *ParamNames[] = {"headers", "contents",
                                               "trailers"};
  ResponseNew(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<std::tuple<Runtime::Component::Own<Response>,
                    Runtime::Component::Future<WasiComponent::HttpResult<
                        Runtime::Component::WitUnit>>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Own<WasiComponent::Fields> Headers,
       std::optional<Runtime::Component::Stream<uint8_t>> Contents,
       Runtime::Component::Future<WasiComponent::HttpResult<
           std::optional<Runtime::Component::Own<WasiComponent::Fields>>>>
           Trailers);
};

/// `[method]response.get-status-code`
class ResponseGetStatusCode : public HttpFunction<ResponseGetStatusCode> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  ResponseGetStatusCode(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<uint16_t> body(Runtime::Component::CallingFrame &Frame,
                        Runtime::Component::Borrow<Response> Self);
};

/// `[method]response.set-status-code`
class ResponseSetStatusCode : public HttpFunction<ResponseSetStatusCode> {
public:
  static constexpr const char *ParamNames[] = {"self", "status-code"};
  ResponseSetStatusCode(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<Response> Self, uint16_t StatusCode);
};

/// `[method]response.get-headers`
class ResponseGetHeaders : public HttpFunction<ResponseGetHeaders> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  ResponseGetHeaders(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<Runtime::Component::Own<WasiComponent::Fields>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<Response> Self);
};

/// `[static]response.consume-body`
class ResponseConsumeBody : public HttpFunction<ResponseConsumeBody> {
public:
  static constexpr const char *ParamNames[] = {"this", "res"};
  ResponseConsumeBody(HttpHost &HostHttp) noexcept : HttpFunction(HostHttp) {}
  Expect<std::tuple<
      Runtime::Component::Stream<uint8_t>,
      Runtime::Component::Future<WasiComponent::HttpResult<
          std::optional<Runtime::Component::Own<WasiComponent::Fields>>>>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Own<Response> This,
       Runtime::Component::Future<
           WasiComponent::HttpResult<Runtime::Component::WitUnit>>
           Res);
};

/// `client.send`
class ClientSend : public HttpFunction<ClientSend> {
public:
  static constexpr const char *ParamNames[] = {"request"};
  ClientSend(HttpHost &HostHttp) noexcept
      : HttpFunction(HostHttp, /*IsAsync=*/true) {}
  Expect<WasiComponent::HttpResult<Runtime::Component::Own<Response>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Own<Request> Handle);
};

/// `wasi:http/types@0.3.3`
class HttpTypesInstance : public Runtime::Instance::ComponentInstance {
public:
  HttpTypesInstance(HttpHost &HostHttp);
};

/// `wasi:http/client@0.3.3`
class ClientInstance : public Runtime::Instance::ComponentInstance {
public:
  ClientInstance(HttpHost &HostHttp);
};

/// `wasi:http/handler@0.3.3`, the import of the middleware world: with no
/// downstream component, handling a request sends it like `client.send`.
class HandlerInstance : public Runtime::Instance::ComponentInstance {
public:
  HandlerInstance(HttpHost &HostHttp);
};

/// The three instances of `wasi:http@0.3.3`, in order.
std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newHttpInstances(HttpHost &HostHttp);

} // namespace WasiP3
} // namespace Host
} // namespace WasmEdge
