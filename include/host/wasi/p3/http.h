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
#include "host/wasi/p2/http.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/hostfunc.h"
#include "runtime/component/wit.h"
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

using WasiP2::FieldEntry;
using WasiP2::Fields;
using WasiP2::HttpError;
using WasiP2::HttpResult;
using WasiP2::HttpStatus;
using WasiP2::Method;
using WasiP2::Scheme;

/// `header-error` of 0.3: the 0.2 cases, `size-exceeded`, and `other`.
struct HeaderError {
  enum Kind : uint32_t {
    InvalidSyntax,
    Forbidden,
    Immutable,
    SizeExceeded,
    Other
  };
  Kind Case = Other;
  std::optional<std::string> Text;
};

/// `request-options-error`
struct RequestOptionsError {
  enum Kind : uint32_t { NotSupported, Immutable, Other };
  Kind Case = Other;
  std::optional<std::string> Text;
};

using HeaderStatus = Expected<Runtime::Component::WitUnit, HeaderError>;
using OptionsStatus =
    Expected<Runtime::Component::WitUnit, RequestOptionsError>;
/// The value of a trailers future: the trailers, none, or the error.
using TrailersResult =
    HttpResult<std::optional<Runtime::Component::Own<Fields>>>;

/// `request-options`, immutable once attached to a request.
struct RequestOptions {
  std::optional<uint64_t> ConnectTimeout;
  std::optional<uint64_t> FirstByteTimeout;
  std::optional<uint64_t> BetweenBytesTimeout;
  bool Immutable = false;
};

/// A message body; streams are indices in the stream table, 0 for none.
struct Body {
  uint32_t Contents = 0;
  uint32_t TrailersEnd = 0;
  /// The body of a message the host received, null for one a guest built.
  std::unique_ptr<WasiP2::IncomingBody> Incoming;
  bool Consumed = false;
  uint32_t Done = 0;
};

struct Request {
  Method ReqMethod;
  std::optional<std::string> PathWithQuery;
  std::optional<Scheme> ReqScheme;
  std::optional<std::string> Authority;
  std::optional<RequestOptions> Options;
  Fields Headers;
  Body Content;
};

struct Response {
  uint16_t Status = 200;
  Fields Headers;
  Body Content;
};

using BodyEnds = std::tuple<Runtime::Component::Stream<uint8_t>,
                            Runtime::Component::Future<TrailersResult>>;

/// The tables and the element types of the http resources.
struct HttpHost {
  /// The hosts an outgoing request may name; none when every host is allowed.
  const WasiComponent::NetworkPolicy *Policy = nullptr;
  Runtime::Component::ResourceTable<Fields> FieldsTable;
  Runtime::Component::ResourceTable<Request> Requests;
  Runtime::Component::ResourceTable<RequestOptions> Options;
  Runtime::Component::ResourceTable<Response> Responses;
  /// The received bodies a task streams to their consumers.
  Runtime::Component::ResourceTable<WasiP2::IncomingBody> Bodies;
  const Runtime::Instance::Component::ResourceTypeInstance *RequestType =
      nullptr;
  const Runtime::Instance::Component::ResourceTypeInstance *ResponseType =
      nullptr;
  /// The element types of the futures the types instance hands out.
  ComponentValType StatusType;
  ComponentValType TrailersType;
  const Runtime::Instance::ComponentInstance *TypesInstance = nullptr;

  /// The body a guest builds a request or response from.
  Body newBody(Runtime::Component::CallingFrame &Frame,
               std::optional<Runtime::Component::Stream<uint8_t>> &Contents,
               Runtime::Component::Future<TrailersResult> &Trailers,
               Runtime::Component::Future<HttpStatus> &Done);
  /// The streams a consumer reads a body through; Content may be null.
  /// A received body moves out of Content to the task that streams it.
  Expect<BodyEnds> consume(Runtime::Component::CallingFrame &Frame,
                           Body *Content,
                           Runtime::Component::Future<HttpStatus> &Res);
  /// Stream the received body at Rep into the stream Data as it arrives, then
  /// resolve the future Trailers.
  Expect<void> runBody(Runtime::Component::CallingFrame &Frame, uint64_t Rep,
                       uint32_t Data, uint32_t Trailers);
  /// Drop the ends of Content nobody reads or resolves any more.
  void releaseBody(Runtime::Component::CallingFrame &Frame,
                   Body &Content) noexcept;
};

using FieldsBorrow = Runtime::Component::Borrow<Fields>;
using RequestBorrow = Runtime::Component::Borrow<Request>;
using OptionsBorrow = Runtime::Component::Borrow<RequestOptions>;
using ResponseBorrow = Runtime::Component::Borrow<Response>;
} // namespace WasiP3
} // namespace Host

namespace Runtime {
namespace Component {

template <> struct Wit<Host::WasiP3::HeaderError> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitVariant::type(
        Mint, {{"invalid-syntax", std::nullopt},
               {"forbidden", std::nullopt},
               {"immutable", std::nullopt},
               {"size-exceeded", std::nullopt},
               {"other", Wit<std::optional<std::string>>::type(Mint)}});
  }
  static Host::WasiP3::HeaderError from(const ComponentValVariant &V) {
    const auto &Val = WitVariant::value(V);
    Host::WasiP3::HeaderError E;
    E.Case = static_cast<Host::WasiP3::HeaderError::Kind>(Val.Case);
    if (E.Case == Host::WasiP3::HeaderError::Other && Val.Payload) {
      E.Text = Wit<std::optional<std::string>>::from(*Val.Payload);
    }
    return E;
  }
  static ComponentValVariant into(Host::WasiP3::HeaderError &&E) noexcept {
    if (E.Case == Host::WasiP3::HeaderError::Other) {
      return WitVariant::into(
          E.Case, Wit<std::optional<std::string>>::into(std::move(E.Text)));
    }
    return WitVariant::into(E.Case);
  }
};

template <> struct Wit<Host::WasiP3::RequestOptionsError> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitVariant::type(
        Mint, {{"not-supported", std::nullopt},
               {"immutable", std::nullopt},
               {"other", Wit<std::optional<std::string>>::type(Mint)}});
  }
  static Host::WasiP3::RequestOptionsError from(const ComponentValVariant &V) {
    const auto &Val = WitVariant::value(V);
    Host::WasiP3::RequestOptionsError E;
    E.Case = static_cast<Host::WasiP3::RequestOptionsError::Kind>(Val.Case);
    if (E.Case == Host::WasiP3::RequestOptionsError::Other && Val.Payload) {
      E.Text = Wit<std::optional<std::string>>::from(*Val.Payload);
    }
    return E;
  }
  static ComponentValVariant
  into(Host::WasiP3::RequestOptionsError &&E) noexcept {
    if (E.Case == Host::WasiP3::RequestOptionsError::Other) {
      return WitVariant::into(
          E.Case, Wit<std::optional<std::string>>::into(std::move(E.Text)));
    }
    return WitVariant::into(E.Case);
  }
};

} // namespace Component
} // namespace Runtime

namespace Host {
namespace WasiP3 {

/// The base of the http functions: the tables they resolve in.
template <typename T>
class HttpFunction : public Runtime::Component::HostFunction<T> {
public:
  HttpFunction(HttpHost &H, bool Async = false) noexcept
      : Runtime::Component::HostFunction<T>(Async), Http(H) {}

protected:
  HttpHost &Http;
};

/// `[constructor]fields`
class FieldsNew : public HttpFunction<FieldsNew> {
public:
  using HttpFunction::HttpFunction;
  Expect<Runtime::Component::Own<Fields>>
  body(Runtime::Component::CallingFrame &);
};

/// `[static]fields.from-list`
class FieldsFromList : public HttpFunction<FieldsFromList> {
public:
  static constexpr const char *ParamNames[] = {"entries"};
  using HttpFunction::HttpFunction;
  Expect<Expected<Runtime::Component::Own<Fields>, HeaderError>>
  body(Runtime::Component::CallingFrame &, std::vector<FieldEntry> Entries);
};

/// `[method]fields.get`
class FieldsGet : public HttpFunction<FieldsGet> {
public:
  static constexpr const char *ParamNames[] = {"self", "name"};
  using HttpFunction::HttpFunction;
  Expect<std::vector<std::vector<uint8_t>>>
  body(Runtime::Component::CallingFrame &, FieldsBorrow Self, std::string Name);
};

/// `[method]fields.has`
class FieldsHas : public HttpFunction<FieldsHas> {
public:
  static constexpr const char *ParamNames[] = {"self", "name"};
  using HttpFunction::HttpFunction;
  Expect<bool> body(Runtime::Component::CallingFrame &, FieldsBorrow Self,
                    std::string Name);
};

/// `[method]fields.set`
class FieldsSet : public HttpFunction<FieldsSet> {
public:
  static constexpr const char *ParamNames[] = {"self", "name", "value"};
  using HttpFunction::HttpFunction;
  Expect<HeaderStatus> body(Runtime::Component::CallingFrame &,
                            FieldsBorrow Self, std::string Name,
                            std::vector<std::vector<uint8_t>> Values);
};

/// `[method]fields.delete`
class FieldsDelete : public HttpFunction<FieldsDelete> {
public:
  static constexpr const char *ParamNames[] = {"self", "name"};
  using HttpFunction::HttpFunction;
  Expect<HeaderStatus> body(Runtime::Component::CallingFrame &,
                            FieldsBorrow Self, std::string Name);
};

/// `[method]fields.get-and-delete`
class FieldsGetAndDelete : public HttpFunction<FieldsGetAndDelete> {
public:
  static constexpr const char *ParamNames[] = {"self", "name"};
  using HttpFunction::HttpFunction;
  Expect<Expected<std::vector<std::vector<uint8_t>>, HeaderError>>
  body(Runtime::Component::CallingFrame &, FieldsBorrow Self, std::string Name);
};

/// `[method]fields.append`
class FieldsAppend : public HttpFunction<FieldsAppend> {
public:
  static constexpr const char *ParamNames[] = {"self", "name", "value"};
  using HttpFunction::HttpFunction;
  Expect<HeaderStatus> body(Runtime::Component::CallingFrame &,
                            FieldsBorrow Self, std::string Name,
                            std::vector<uint8_t> Value);
};

/// `[method]fields.copy-all`
class FieldsCopyAll : public HttpFunction<FieldsCopyAll> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<std::vector<FieldEntry>> body(Runtime::Component::CallingFrame &,
                                       FieldsBorrow Self);
};

/// `[method]fields.clone`
class FieldsClone : public HttpFunction<FieldsClone> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<Runtime::Component::Own<Fields>>
  body(Runtime::Component::CallingFrame &, FieldsBorrow Self);
};

/// `[static]request.new`
class RequestNew : public HttpFunction<RequestNew> {
public:
  static constexpr const char *ParamNames[] = {"headers", "contents",
                                               "trailers", "options"};
  using HttpFunction::HttpFunction;
  Expect<std::tuple<Runtime::Component::Own<Request>,
                    Runtime::Component::Future<HttpStatus>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Own<Fields> Headers,
       std::optional<Runtime::Component::Stream<uint8_t>> Contents,
       Runtime::Component::Future<TrailersResult> Trailers,
       std::optional<Runtime::Component::Own<RequestOptions>> Options);
};

/// `[method]request.get-method`
class RequestGetMethod : public HttpFunction<RequestGetMethod> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<Method> body(Runtime::Component::CallingFrame &, RequestBorrow Self);
};

/// `[method]request.set-method`
class RequestSetMethod : public HttpFunction<RequestSetMethod> {
public:
  static constexpr const char *ParamNames[] = {"self", "method"};
  using HttpFunction::HttpFunction;
  Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &, RequestBorrow Self, Method M);
};

/// `[method]request.get-path-with-query` and `get-authority`
class RequestGetText : public HttpFunction<RequestGetText> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  RequestGetText(HttpHost &H, bool Authority) noexcept
      : HttpFunction(H), Authority(Authority) {}
  Expect<std::optional<std::string>> body(Runtime::Component::CallingFrame &,
                                          RequestBorrow Self);

private:
  bool Authority;
};

/// `[method]request.set-path-with-query`
class RequestSetPathWithQuery : public HttpFunction<RequestSetPathWithQuery> {
public:
  static constexpr const char *ParamNames[] = {"self", "path-with-query"};
  using HttpFunction::HttpFunction;
  Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &, RequestBorrow Self,
       std::optional<std::string> PathWithQuery);
};

/// `[method]request.set-authority`
class RequestSetAuthority : public HttpFunction<RequestSetAuthority> {
public:
  static constexpr const char *ParamNames[] = {"self", "authority"};
  using HttpFunction::HttpFunction;
  Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &, RequestBorrow Self,
       std::optional<std::string> Authority);
};

/// `[method]request.get-scheme`
class RequestGetScheme : public HttpFunction<RequestGetScheme> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<std::optional<Scheme>> body(Runtime::Component::CallingFrame &,
                                     RequestBorrow Self);
};

/// `[method]request.set-scheme`
class RequestSetScheme : public HttpFunction<RequestSetScheme> {
public:
  static constexpr const char *ParamNames[] = {"self", "scheme"};
  using HttpFunction::HttpFunction;
  Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &, RequestBorrow Self,
       std::optional<Scheme> S);
};

/// `[method]request.get-options`
class RequestGetOptions : public HttpFunction<RequestGetOptions> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<std::optional<Runtime::Component::Own<RequestOptions>>>
  body(Runtime::Component::CallingFrame &, RequestBorrow Self);
};

/// `[method]request.get-headers`
class RequestGetHeaders : public HttpFunction<RequestGetHeaders> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<Runtime::Component::Own<Fields>>
  body(Runtime::Component::CallingFrame &, RequestBorrow Self);
};

/// `[static]request.consume-body`
class RequestConsumeBody : public HttpFunction<RequestConsumeBody> {
public:
  static constexpr const char *ParamNames[] = {"this", "res"};
  using HttpFunction::HttpFunction;
  Expect<BodyEnds> body(Runtime::Component::CallingFrame &Frame,
                        Runtime::Component::Own<Request> This,
                        Runtime::Component::Future<HttpStatus> Res);
};

/// `[constructor]request-options`
class OptionsNew : public HttpFunction<OptionsNew> {
public:
  using HttpFunction::HttpFunction;
  Expect<Runtime::Component::Own<RequestOptions>>
  body(Runtime::Component::CallingFrame &);
};

/// The three timeout getters of `request-options`.
class OptionsGet : public HttpFunction<OptionsGet> {
public:
  enum class Which { Connect, FirstByte, BetweenBytes };
  static constexpr const char *ParamNames[] = {"self"};
  OptionsGet(HttpHost &H, Which W) noexcept : HttpFunction(H), W(W) {}
  Expect<std::optional<uint64_t>> body(Runtime::Component::CallingFrame &,
                                       OptionsBorrow Self);

private:
  Which W;
};

/// The three timeout setters of `request-options`.
class OptionsSet : public HttpFunction<OptionsSet> {
public:
  using Which = OptionsGet::Which;
  static constexpr const char *ParamNames[] = {"self", "duration"};
  OptionsSet(HttpHost &H, Which W) noexcept : HttpFunction(H), W(W) {}
  Expect<OptionsStatus> body(Runtime::Component::CallingFrame &,
                             OptionsBorrow Self,
                             std::optional<uint64_t> Duration);

private:
  Which W;
};

/// `[method]request-options.clone`
class OptionsClone : public HttpFunction<OptionsClone> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<Runtime::Component::Own<RequestOptions>>
  body(Runtime::Component::CallingFrame &, OptionsBorrow Self);
};

/// `[static]response.new`
class ResponseNew : public HttpFunction<ResponseNew> {
public:
  static constexpr const char *ParamNames[] = {"headers", "contents",
                                               "trailers"};
  using HttpFunction::HttpFunction;
  Expect<std::tuple<Runtime::Component::Own<Response>,
                    Runtime::Component::Future<HttpStatus>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Own<Fields> Headers,
       std::optional<Runtime::Component::Stream<uint8_t>> Contents,
       Runtime::Component::Future<TrailersResult> Trailers);
};

/// `[method]response.get-status-code`
class ResponseGetStatus : public HttpFunction<ResponseGetStatus> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<uint16_t> body(Runtime::Component::CallingFrame &,
                        ResponseBorrow Self);
};

/// `[method]response.set-status-code`
class ResponseSetStatus : public HttpFunction<ResponseSetStatus> {
public:
  static constexpr const char *ParamNames[] = {"self", "status-code"};
  using HttpFunction::HttpFunction;
  Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &, ResponseBorrow Self,
       uint16_t Status);
};

/// `[method]response.get-headers`
class ResponseGetHeaders : public HttpFunction<ResponseGetHeaders> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<Runtime::Component::Own<Fields>>
  body(Runtime::Component::CallingFrame &, ResponseBorrow Self);
};

/// `[static]response.consume-body`
class ResponseConsumeBody : public HttpFunction<ResponseConsumeBody> {
public:
  static constexpr const char *ParamNames[] = {"this", "res"};
  using HttpFunction::HttpFunction;
  Expect<BodyEnds> body(Runtime::Component::CallingFrame &Frame,
                        Runtime::Component::Own<Response> This,
                        Runtime::Component::Future<HttpStatus> Res);
};

/// `client.send`
class ClientSend : public HttpFunction<ClientSend> {
public:
  static constexpr const char *ParamNames[] = {"request"};
  ClientSend(HttpHost &H) noexcept : HttpFunction(H, true) {}
  Expect<HttpResult<Runtime::Component::Own<Response>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Own<Request> Req);
};

/// `wasi:http/types@0.3.3`
class HttpTypesInstance : public Runtime::Instance::ComponentInstance {
public:
  HttpTypesInstance(HttpHost &Http);
};

/// `wasi:http/client@0.3.3`
class ClientInstance : public Runtime::Instance::ComponentInstance {
public:
  ClientInstance(HttpHost &Http);
};

/// `wasi:http/handler@0.3.3`, the import of the middleware world: with no
/// downstream component, handling a request sends it like `client.send`.
class HandlerInstance : public Runtime::Instance::ComponentInstance {
public:
  HandlerInstance(HttpHost &Http);
};

/// The three instances of `wasi:http@0.3.3`, in order.
std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newHttpInstances(HttpHost &Http);

} // namespace WasiP3
} // namespace Host
} // namespace WasmEdge
