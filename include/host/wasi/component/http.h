// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/component/http.h - HTTP of the wasi:http hosts -===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains what the 0.2 and 0.3 hosts of `wasi:http` share: the
/// values of their types, the HTTP/1.1 codec and the steps of an exchange.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "common/errcode.h"
#include "common/expected.h"
#include "common/span.h"
#include "host/wasi/component/connection.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/hostfunc.h"
#include "runtime/component/wit.h"
#include "system/poll.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

enum class MethodKind : uint32_t {
  Get,
  Head,
  Post,
  Put,
  Delete,
  Connect,
  Options,
  Trace,
  Patch,
  Other,
};

/// `method`: the standard methods and `other(string)`.
struct Method {
  MethodKind Kind = MethodKind::Get;
  std::string Name;

  /// The request line form of the method.
  std::string getText() const;
  /// The method a request line names.
  static Method parse(std::string_view Text);
  /// The syntax of a method: an HTTP token.
  static bool isValidName(std::string_view Name) noexcept;
};

enum class SchemeKind : uint32_t {
  Http,
  Https,
  Other,
};

/// `scheme`: `HTTP`, `HTTPS`, and `other(string)`.
struct Scheme {
  SchemeKind Kind = SchemeKind::Http;
  std::string Name;

  /// The scheme a name spells, in any casing.
  static Scheme parse(std::string_view Text);
  /// The syntax of a URI scheme.
  static bool isValidName(std::string_view Name) noexcept;
};

/// `header-error`: the cases of 0.2, then `size-exceeded`, which 0.3 adds
/// and 0.2 traps on.
enum class HeaderError : uint32_t {
  InvalidSyntax,
  Forbidden,
  Immutable,
  SizeExceeded,
};

enum class HttpErrorKind : uint32_t {
  DnsTimeout,
  DnsError,
  DestinationNotFound,
  DestinationUnavailable,
  DestinationIpProhibited,
  DestinationIpUnroutable,
  ConnectionRefused,
  ConnectionTerminated,
  ConnectionTimeout,
  ConnectionReadTimeout,
  ConnectionWriteTimeout,
  ConnectionLimitReached,
  TlsProtocolError,
  TlsCertificateError,
  TlsAlertReceived,
  HttpRequestDenied,
  HttpRequestLengthRequired,
  HttpRequestBodySize,
  HttpRequestMethodInvalid,
  HttpRequestUriInvalid,
  HttpRequestUriTooLong,
  HttpRequestHeaderSectionSize,
  HttpRequestHeaderSize,
  HttpRequestTrailerSectionSize,
  HttpRequestTrailerSize,
  HttpResponseIncomplete,
  HttpResponseHeaderSectionSize,
  HttpResponseHeaderSize,
  HttpResponseBodySize,
  HttpResponseTrailerSectionSize,
  HttpResponseTrailerSize,
  HttpResponseTransferCoding,
  HttpResponseContentCoding,
  HttpResponseTimeout,
  HttpUpgradeFailed,
  HttpProtocolError,
  LoopDetected,
  ConfigurationError,
  InternalError,
};

/// `error-code`: the case, and the text and the number its payload carries.
struct HttpError {
  HttpErrorKind Kind = HttpErrorKind::InternalError;
  /// A message, an rcode, a field name or a coding.
  std::optional<std::string> Text;
  /// A size, a count, an info code or an alert id.
  std::optional<uint64_t> Number;

  HttpError() noexcept = default;
  HttpError(HttpErrorKind ErrKind) noexcept : Kind(ErrKind) {}
  HttpError(HttpErrorKind ErrKind, std::string Message) noexcept
      : Kind(ErrKind), Text(std::move(Message)) {}
};

template <typename T> using HttpResult = Expected<T, HttpError>;

/// The result of a call that failed with Err.
template <typename T> HttpResult<T> fail(HttpError Err) noexcept {
  return Unexpected<HttpError>(std::move(Err));
}

/// `fields`: ordered name and value pairs, immutable once handed out.
struct Fields {
  std::vector<std::pair<std::string, std::vector<uint8_t>>> Entries;
  bool IsImmutable = false;

  /// The values of the fields named Name.
  std::vector<std::vector<uint8_t>> get(std::string_view Name) const;
  bool has(std::string_view Name) const noexcept;
  /// The first value of a field as text, if any.
  std::optional<std::string> getFirst(std::string_view Name) const;
  /// The length the content-length fields give, none without one; an error
  /// when one is no number or two differ.
  HttpResult<std::optional<uint64_t>> getContentLength() const noexcept;
  /// True when every field may go on the wire as it is.
  bool isSendable() const noexcept;
  /// The bytes the fields count against the limit of a guest: each name once
  /// and each value, with a fixed cost beside their bytes.
  size_t getSize() const;
  /// The case that keeps a guest from giving Name the values Values, in
  /// place of the ones it has when IsReplacing, if any.
  Expected<void, HeaderError> check(std::string_view Name,
                                    Span<const std::vector<uint8_t>> Values,
                                    bool IsReplacing) const;
  /// Add a field unchecked; a name that is here already keeps its spelling.
  void add(std::string Name, std::vector<uint8_t> Value);
  /// Replace the values of Name by Values, as far as a guest may.
  Expected<void, HeaderError> set(const std::string &Name,
                                  std::vector<std::vector<uint8_t>> Values);
  /// Remove every field named Name, as far as a guest may.
  Expected<void, HeaderError> remove(std::string_view Name);
  /// Add a field, as far as a guest may.
  Expected<void, HeaderError> append(std::string Name,
                                     std::vector<uint8_t> Value);
  /// Remove the fields the guest may not set.
  void removeForbidden() noexcept;

  /// An immutable copy of From, empty when From is null.
  static std::unique_ptr<Fields> newImmutableCopy(const Fields *From);
};

enum class TimeoutKind : uint8_t { Connect, FirstByte, BetweenBytes };

/// `request-options`; those of 0.3 are immutable once a request holds them.
struct RequestOptions {
  std::optional<uint64_t> ConnectTimeout;
  std::optional<uint64_t> FirstByteTimeout;
  std::optional<uint64_t> BetweenBytesTimeout;
  bool IsImmutable = false;

  /// The timeout Kind names.
  std::optional<uint64_t> &getTimeout(TimeoutKind Kind) noexcept;
};

/// What a request names before its body: method, target and headers.
struct RequestHead {
  Method ReqMethod;
  std::optional<std::string> PathWithQuery;
  std::optional<Scheme> ReqScheme;
  std::optional<std::string> Authority;
  Fields Headers;

  /// Whether the request is an `https` one: one that names no scheme is.
  bool isHttps() const noexcept;
  /// The syntax of an authority: a host and an optional port.
  static bool isValidAuthority(std::string_view Authority) noexcept;
  /// The syntax of a path with a query: empty, or from the root or the query.
  static bool isValidPathWithQuery(std::string_view Path) noexcept;
};

/// Where the decoding of an incoming body stands.
enum class IncomingBodyState : uint8_t {
  /// `Remaining` bytes of the body follow.
  Length,
  /// The body runs to the end of the connection.
  Close,
  /// A chunk-size line follows.
  ChunkSize,
  /// `Remaining` bytes of a chunk follow.
  ChunkData,
  /// The line break after a chunk follows.
  ChunkEnd,
  /// The trailer section follows.
  Trailers,
  /// The whole body was decoded.
  Ended,
};

/// A body the guest reads, decoded as its connection delivers it.
struct IncomingBody {
  std::vector<uint8_t> Data;
  size_t Offset = 0;
  /// The connection, null once no more bytes arrive.
  std::shared_ptr<Connection> Conn;
  IncomingBodyState Status = IncomingBodyState::Ended;
  /// The bytes left of the body or the chunk; those of the trailers so far.
  uint64_t Remaining = 0;
  /// The bytes of the line being received.
  std::string Line;
  /// Why the body did not arrive in full.
  std::optional<HttpError> Failure;
  /// The body of a request; else of a response.
  bool IsRequest = false;
  /// The time the connection may stay silent, and when that time is over.
  uint64_t BetweenBytes = 0;
  std::chrono::steady_clock::time_point Deadline;
  /// The stream of 0.2 handed out, 0 for none.
  uint64_t StreamRep = 0;
  std::optional<Fields> Trailers;

  /// Take the framing Headers give, and out of them a length that a transfer
  /// coding overrides; a response without a framing runs to the close.
  Expected<void, HttpError> setFraming(Fields &Headers,
                                       bool IsResponse) noexcept;
  /// Decode Raw, the bytes the connection delivered next.
  void decode(Span<const uint8_t> Raw) noexcept;
  /// The connection ended: a body that runs to it is whole, another is not.
  void decodeEnd() noexcept;
  /// Receive what the connection holds now; false while there is nothing to
  /// read: no bytes, no end and no failure.
  bool receive() noexcept;
  /// Receive and discard what is left of the body; false while its end has
  /// not come.
  bool drain() noexcept;
  /// Add what wakes a wait for the body: its connection and its deadline.
  void addInterest(std::optional<std::chrono::steady_clock::time_point> &Until,
                   std::vector<PollEntry> &Entries) const noexcept;
};

/// A request a server received; Body is null once consumed.
struct IncomingRequest : RequestHead {
  std::unique_ptr<IncomingBody> Body;
  /// The client speaks HTTP/1.0, which knows no transfer coding.
  bool IsHttp10 = false;
};

/// A response a client received; Body is null once consumed.
struct IncomingResponse {
  uint16_t StatusCode = 200;
  Fields Headers;
  std::unique_ptr<IncomingBody> Body;
};

/// The base of the http functions of both versions that use one table.
template <typename T, typename E>
class TableFunction : public Runtime::Component::HostFunction<T> {
public:
  TableFunction(Runtime::Component::ResourceTable<E> &HostTable) noexcept
      : Table(HostTable) {}

protected:
  Runtime::Component::ResourceTable<E> &Table;
};

/// `[constructor]fields`
class FieldsNew : public TableFunction<FieldsNew, Fields> {
public:
  FieldsNew(Runtime::Component::ResourceTable<Fields> &HostTable) noexcept
      : TableFunction(HostTable) {}
  Expect<Runtime::Component::Own<Fields>>
  body(const Runtime::Component::CallingFrame &Frame);
};

/// `[method]fields.get`
class FieldsGet : public TableFunction<FieldsGet, Fields> {
public:
  static constexpr const char *ParamNames[] = {"self", "name"};
  FieldsGet(Runtime::Component::ResourceTable<Fields> &HostTable) noexcept
      : TableFunction(HostTable) {}
  Expect<std::vector<std::vector<uint8_t>>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<Fields> Self, std::string Name);
};

/// `[method]fields.has`
class FieldsHas : public TableFunction<FieldsHas, Fields> {
public:
  static constexpr const char *ParamNames[] = {"self", "name"};
  FieldsHas(Runtime::Component::ResourceTable<Fields> &HostTable) noexcept
      : TableFunction(HostTable) {}
  Expect<bool> body(const Runtime::Component::CallingFrame &Frame,
                    Runtime::Component::Borrow<Fields> Self, std::string Name);
};

/// `[method]fields.entries` of 0.2, `[method]fields.copy-all` of 0.3
class FieldsEntries : public TableFunction<FieldsEntries, Fields> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  FieldsEntries(Runtime::Component::ResourceTable<Fields> &HostTable) noexcept
      : TableFunction(HostTable) {}
  Expect<std::vector<std::tuple<std::string, std::vector<uint8_t>>>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<Fields> Self);
};

/// `[method]fields.clone`
class FieldsClone : public TableFunction<FieldsClone, Fields> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  FieldsClone(Runtime::Component::ResourceTable<Fields> &HostTable) noexcept
      : TableFunction(HostTable) {}
  Expect<Runtime::Component::Own<Fields>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<Fields> Self);
};

/// `[constructor]request-options`
class RequestOptionsNew
    : public TableFunction<RequestOptionsNew, RequestOptions> {
public:
  RequestOptionsNew(
      Runtime::Component::ResourceTable<RequestOptions> &HostTable) noexcept
      : TableFunction(HostTable) {}
  Expect<Runtime::Component::Own<RequestOptions>>
  body(const Runtime::Component::CallingFrame &Frame);
};

/// The getter of one of the three timeouts of `request-options`.
class RequestOptionsGetTimeout
    : public TableFunction<RequestOptionsGetTimeout, RequestOptions> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  RequestOptionsGetTimeout(
      Runtime::Component::ResourceTable<RequestOptions> &HostTable,
      TimeoutKind Timeout) noexcept
      : TableFunction(HostTable), Kind(Timeout) {}
  Expect<std::optional<uint64_t>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<RequestOptions> Self);

private:
  TimeoutKind Kind;
};

/// The record types the payloads of `error-code` have.
ComponentValType
getDnsErrorPayloadType(const Runtime::Component::TypeMinter &Mint) noexcept;
ComponentValType getTlsAlertReceivedPayloadType(
    const Runtime::Component::TypeMinter &Mint) noexcept;
ComponentValType
getFieldSizePayloadType(const Runtime::Component::TypeMinter &Mint) noexcept;

/// The HTTP/1.1 head of Request for a body of Length bytes, a chunked one
/// without a length, and the host and port it goes to.
HttpResult<std::string> encodeHttp11Request(const RequestHead &Request,
                                            std::optional<uint64_t> Length,
                                            std::string &HostName,
                                            uint16_t &Port);

/// Data as one chunk of a chunked body.
std::vector<uint8_t> encodeChunk(Span<const uint8_t> Data);

/// The end of a chunked body with its trailers.
HttpResult<std::string> encodeLastChunk(const std::optional<Fields> &Trailers);

/// The response the head Head opens; its body decodes what follows the head.
HttpResult<std::unique_ptr<IncomingResponse>>
decodeHttp11Response(std::string_view Head, bool IsHeadRequest);

/// The request the head Head opens, as a server reads it; IsWaiting tells
/// whether the client waits for an interim response before it sends the body.
HttpResult<std::unique_ptr<IncomingRequest>>
decodeHttp11Request(std::string_view Head, bool &IsWaiting);

/// The head of a response for a body of Length bytes, a chunked one when
/// IsChunked, on a connection that closes after it.
std::string encodeHttp11Response(uint16_t StatusCode, const Fields &Headers,
                                 std::optional<uint64_t> Length,
                                 bool IsChunked);

/// When a step that starts now is due: its timeout from now, the default
/// without one.
std::chrono::steady_clock::time_point
getHttpDeadline(std::optional<uint64_t> Timeout) noexcept;

/// Connect to the server of Request and send the head of the request, parking
/// Frame until Stop() holds; Length as for `encodeHttp11Request`.
Expect<HttpResult<std::shared_ptr<Connection>>>
sendHttp11(Runtime::Component::CallingFrame &Frame, const RequestHead &Request,
           std::optional<uint64_t> Length, const RequestOptions &Options,
           const std::function<bool()> &Stop);

/// Receive the head of the response over Conn into Head before FirstByte,
/// parking Frame until Stop() holds; the body keeps the connection.
Expect<HttpResult<std::unique_ptr<IncomingResponse>>>
receiveHttp11(Runtime::Component::CallingFrame &Frame,
              std::shared_ptr<Connection> Conn, bool IsHeadRequest,
              const RequestOptions &Options,
              std::chrono::steady_clock::time_point FirstByte,
              const std::function<bool()> &Stop, std::string &Head);

} // namespace WasiComponent
} // namespace Host

namespace Runtime {
namespace Component {

template <> struct Wit<Host::WasiComponent::Method> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    WitVariant::Cases Cases;
    for (const char *Label : {"get", "head", "post", "put", "delete", "connect",
                              "options", "trace", "patch"}) {
      Cases.emplace_back(Label, std::nullopt);
    }
    Cases.emplace_back("other", Wit<std::string>::type(Mint));
    return WitVariant::type(Mint, std::move(Cases));
  }
  static Host::WasiComponent::Method from(const ComponentValVariant &Val) {
    const auto &Variant = WitVariant::value(Val);
    Host::WasiComponent::Method Res;
    Res.Kind = static_cast<Host::WasiComponent::MethodKind>(Variant.Case);
    if (Res.Kind == Host::WasiComponent::MethodKind::Other && Variant.Payload) {
      Res.Name = Wit<std::string>::from(*Variant.Payload);
    }
    return Res;
  }
  static ComponentValVariant into(Host::WasiComponent::Method &&Val) noexcept {
    if (Val.Kind == Host::WasiComponent::MethodKind::Other) {
      return WitVariant::into(static_cast<uint32_t>(Val.Kind),
                              Wit<std::string>::into(std::move(Val.Name)));
    }
    return WitVariant::into(static_cast<uint32_t>(Val.Kind));
  }
};

template <> struct Wit<Host::WasiComponent::Scheme> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitVariant::type(Mint, {{"HTTP", std::nullopt},
                                   {"HTTPS", std::nullopt},
                                   {"other", Wit<std::string>::type(Mint)}});
  }
  static Host::WasiComponent::Scheme from(const ComponentValVariant &Val) {
    const auto &Variant = WitVariant::value(Val);
    Host::WasiComponent::Scheme Res;
    Res.Kind = static_cast<Host::WasiComponent::SchemeKind>(Variant.Case);
    if (Res.Kind == Host::WasiComponent::SchemeKind::Other && Variant.Payload) {
      Res.Name = Wit<std::string>::from(*Variant.Payload);
    }
    return Res;
  }
  static ComponentValVariant into(Host::WasiComponent::Scheme &&Val) noexcept {
    if (Val.Kind == Host::WasiComponent::SchemeKind::Other) {
      return WitVariant::into(static_cast<uint32_t>(Val.Kind),
                              Wit<std::string>::into(std::move(Val.Name)));
    }
    return WitVariant::into(static_cast<uint32_t>(Val.Kind));
  }
};

template <> struct Wit<Host::WasiComponent::HeaderError> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitVariant::type(Mint, {{"invalid-syntax", std::nullopt},
                                   {"forbidden", std::nullopt},
                                   {"immutable", std::nullopt}});
  }
  static Host::WasiComponent::HeaderError from(const ComponentValVariant &Val) {
    return static_cast<Host::WasiComponent::HeaderError>(
        WitVariant::value(Val).Case);
  }
  static ComponentValVariant
  into(Host::WasiComponent::HeaderError Val) noexcept {
    return WitVariant::into(static_cast<uint32_t>(Val));
  }
};

template <> struct Wit<Host::WasiComponent::HttpError> {
  /// The label of the case Kind.
  static const char *getLabel(Host::WasiComponent::HttpErrorKind Kind) noexcept;
  static ComponentValType type(const TypeMinter &Mint) noexcept;
  static Host::WasiComponent::HttpError from(const ComponentValVariant &Val);
  static ComponentValVariant
  into(Host::WasiComponent::HttpError &&Val) noexcept;
};

} // namespace Component
} // namespace Runtime
} // namespace WasmEdge
