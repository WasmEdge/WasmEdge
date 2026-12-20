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
#include "host/wasi/component/network.h"
#include "host/wasi/p2/io.h"
#include "host/wasi/p3/sockets.h"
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
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WasiP2 {

/// `method`: the standard methods and `other(string)`.
struct Method {
  enum Kind : uint32_t {
    Get,
    Head,
    Post,
    Put,
    Delete,
    Connect,
    Options,
    Trace,
    Patch,
    Other
  };
  Kind Case = Get;
  std::string Name;
  /// The request line form of the method.
  std::string text() const;
  /// The method a request line names.
  static Method of(std::string_view Text);
};

/// `scheme`: `HTTP`, `HTTPS`, and `other(string)`.
struct Scheme {
  enum Kind : uint32_t { Http, Https, Other };
  Kind Case = Http;
  std::string Name;
  /// The syntax of a URI scheme.
  static bool isValidName(std::string_view Name) noexcept;
};

/// `header-error`
enum class HeaderError : uint32_t { InvalidSyntax, Forbidden, Immutable };

struct DnsErrorPayload {
  std::optional<std::string> Rcode;
  std::optional<uint16_t> InfoCode;
};

struct TlsAlertReceivedPayload {
  std::optional<uint8_t> AlertId;
  std::optional<std::string> AlertMessage;
};

struct FieldSizePayload {
  std::optional<std::string> FieldName;
  std::optional<uint32_t> FieldSize;
};

/// `error-code`: the case and the payload the case carries, if any.
struct HttpError {
  enum Kind : uint32_t {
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
    InternalError
  };
  Kind Case = InternalError;
  /// The optional-string cases.
  std::optional<std::string> Text;
  /// The body size cases.
  std::optional<uint64_t> Size;
  /// The section size cases.
  std::optional<uint32_t> Count;
  /// The field size cases.
  std::optional<FieldSizePayload> Field;
  DnsErrorPayload Dns;
  TlsAlertReceivedPayload Tls;

  static HttpError of(Kind K) noexcept {
    HttpError E;
    E.Case = K;
    return E;
  }
  static HttpError internal(std::string Message) noexcept {
    HttpError E;
    E.Text = std::move(Message);
    return E;
  }
};

template <typename T> using HttpResult = Expected<T, HttpError>;
using HttpStatus = Expected<Runtime::Component::WitUnit, HttpError>;
using HeaderStatus = Expected<Runtime::Component::WitUnit, HeaderError>;

/// `fields`: ordered name and value pairs, immutable once handed out.
struct Fields {
  std::vector<std::pair<std::string, std::vector<uint8_t>>> Entries;
  bool Immutable = false;
  std::vector<std::vector<uint8_t>> get(std::string_view Name) const;
  bool has(std::string_view Name) const noexcept;
  /// The first value of a header as text, if any.
  std::optional<std::string> first(std::string_view Name) const;
  /// The length the content-length fields give, none without one; an error
  /// when one is no number or two differ.
  HttpResult<std::optional<uint64_t>> getContentLength() const noexcept;
  /// True when every field may go on the wire as it is.
  bool isSendable() const noexcept;
  /// Remove the fields the guest may not set.
  void removeForbidden() noexcept;

  /// An immutable copy of From, empty when From is null.
  static std::unique_ptr<Fields> immutableCopy(const Fields *From);
  /// Case-insensitive equality of two field names.
  static bool isSameName(std::string_view A, std::string_view B) noexcept;
  /// The syntax of a field name: an HTTP token.
  static bool isValidName(std::string_view Name) noexcept;
  /// A field value: visible bytes, spaces and tabs.
  static bool isValidValue(Span<const uint8_t> Value) noexcept;
  /// The headers a guest may not set: the connection is the host's.
  static bool isForbiddenName(std::string_view Name) noexcept;
};

/// `request-options`
struct RequestOptions {
  std::optional<uint64_t> ConnectTimeout;
  std::optional<uint64_t> FirstByteTimeout;
  std::optional<uint64_t> BetweenBytesTimeout;
};

/// A body the guest writes; its table entry lives as long as its parent.
struct OutgoingBody {
  /// The bytes written and not sent yet.
  std::vector<uint8_t> Data;
  /// The length the headers of the parent declare, and the bytes written.
  std::optional<uint64_t> Length;
  uint64_t Written = 0;
  /// The stream handed out, 0 for none.
  uint64_t StreamRep = 0;
  /// The body of a response; else of a request.
  bool OfResponse = false;
  bool Finished = false;
  /// The guest dropped the handle; the entry stays for its parent.
  bool Dropped = false;
  /// Nobody takes more bytes.
  bool Closed = false;
  std::optional<Fields> Trailers;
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
  Ended
};

/// A body the guest reads: the decoded bytes not read yet, the connection the
/// rest arrives on, and the trailers once the end was decoded.
struct IncomingBody {
  std::vector<uint8_t> Data;
  size_t Offset = 0;
  /// The connection, null once no more bytes arrive.
  std::shared_ptr<WasiComponent::Connection> Conn;
  IncomingBodyState Status = IncomingBodyState::Ended;
  /// The bytes left of the body or the chunk; in the trailer section, the
  /// bytes of it so far.
  uint64_t Remaining = 0;
  /// The bytes of the line being received.
  std::string Line;
  /// Why the body did not arrive in full.
  std::optional<HttpError> Failure;
  /// The time the connection may stay silent, and when that time is over.
  std::chrono::nanoseconds BetweenBytes{0};
  std::chrono::steady_clock::time_point Deadline;
  /// The stream handed out, 0 for none.
  uint64_t StreamRep = 0;
  std::optional<Fields> Trailers;

  /// Decode Raw, the bytes the connection delivered next.
  void decode(Span<const uint8_t> Raw) noexcept;
  /// The connection ended: a body that runs to it is whole, another is not.
  void decodeEnd() noexcept;
  /// Receive what the connection holds now; false while there is nothing to
  /// read: no bytes, no end and no failure.
  bool receive() noexcept;
};

/// BodyRep names the entry of the outgoing body table, 0 for none.
struct OutgoingRequest {
  Method M;
  std::optional<std::string> PathWithQuery;
  std::optional<Scheme> S;
  std::optional<std::string> Authority;
  Fields Headers;
  uint64_t BodyRep = 0;
  /// The syntax of an authority: a host and an optional port.
  static bool isValidAuthority(std::string_view Authority) noexcept;
  /// The syntax of a path with a query.
  static bool isValidPathWithQuery(std::string_view Path) noexcept;
};

/// Body is null once consumed.
struct IncomingRequest {
  Method M;
  std::optional<std::string> PathWithQuery;
  std::optional<Scheme> S;
  std::optional<std::string> Authority;
  Fields Headers;
  std::unique_ptr<IncomingBody> Body;
};

/// BodyRep names the entry of the outgoing body table, 0 for none.
struct OutgoingResponse {
  uint16_t Status = 200;
  Fields Headers;
  uint64_t BodyRep = 0;
};

/// Body is null once consumed.
struct IncomingResponse {
  uint16_t Status = 200;
  Fields Headers;
  std::unique_ptr<IncomingBody> Body;
};

/// What an `incoming-handler` sets: the response or the error.
/// A set outparam stays in its table until the embedder removes it.
struct ResponseOutparam {
  /// How far the response is on the connection of a server.
  enum class Stage : uint8_t { Head, Body, End, Done, Failed };
  std::optional<HttpResult<OutgoingResponse>> Response;
  /// The connection a server answers on; without one the embedder takes the
  /// response from here.
  std::shared_ptr<WasiComponent::Connection> Conn;
  Stage At = Stage::Head;
  /// The request asked for the head alone.
  bool IsHead = false;
  bool IsChunked = false;
  /// The bytes the connection did not take yet.
  std::vector<uint8_t> Outbox;
};

/// The trailers of an incoming body, ready once the body reached its end.
struct FutureTrailers {
  std::unique_ptr<IncomingBody> Body;
  bool Taken = false;
};

/// The response of `outgoing-handler.handle`, set once the exchange ends.
struct FutureIncomingResponse {
  OutgoingRequest Request;
  RequestOptions Options;
  std::optional<HttpResult<std::unique_ptr<IncomingResponse>>> Result;
  bool Taken = false;
};

struct HttpHost;

/// An output stream that appends to the outgoing body BodyRep names.
class BodyOutputStream : public OutputStream {
public:
  BodyOutputStream(HttpHost &H, uint64_t Rep) noexcept
      : Http(H), BodyRep(Rep) {}
  bool ready() noexcept override;
  void addInterest(std::optional<std::chrono::steady_clock::time_point> &,
                   std::vector<PollEntry> &) noexcept override {}
  StreamResult<uint64_t> checkWrite() noexcept override;
  StreamResult<Runtime::Component::WitUnit>
  write(Span<const uint8_t> Data) noexcept override;
  StreamResult<Runtime::Component::WitUnit> flush() noexcept override {
    return Runtime::Component::WitUnit{};
  }

private:
  HttpHost &Http;
  uint64_t BodyRep;
};

/// An input stream over the incoming body BodyRep names, closed at its end.
class BodyInputStream : public InputStream {
public:
  BodyInputStream(HttpHost &H, uint64_t Rep) noexcept : Http(H), BodyRep(Rep) {}
  bool ready() noexcept override;
  void addInterest(std::optional<std::chrono::steady_clock::time_point> &Until,
                   std::vector<PollEntry> &Entries) noexcept override;
  StreamResult<std::vector<uint8_t>> read(uint64_t Len) noexcept override;

private:
  HttpHost &Http;
  uint64_t BodyRep;
};

/// The tables of the http resources, shared by the instances of the package.
struct HttpHost {
  HttpHost(IoHost &H) noexcept : Io(H) {}
  IoHost &Io;
  /// The hosts an outgoing request may name; none when every host is allowed.
  const WasiComponent::NetworkPolicy *Policy = nullptr;
  Runtime::Component::ResourceTable<Fields> FieldsTable;
  Runtime::Component::ResourceTable<IncomingRequest> IncomingRequests;
  Runtime::Component::ResourceTable<OutgoingRequest> OutgoingRequests;
  Runtime::Component::ResourceTable<RequestOptions> Options;
  Runtime::Component::ResourceTable<ResponseOutparam> Outparams;
  Runtime::Component::ResourceTable<IncomingResponse> IncomingResponses;
  Runtime::Component::ResourceTable<IncomingBody> IncomingBodies;
  Runtime::Component::ResourceTable<FutureTrailers> Trailers;
  Runtime::Component::ResourceTable<OutgoingResponse> OutgoingResponses;
  Runtime::Component::ResourceTable<OutgoingBody> OutgoingBodies;
  Runtime::Component::ResourceTable<FutureIncomingResponse> FutureResponses;
  const Runtime::Instance::Component::ResourceTypeInstance
      *OutgoingRequestType = nullptr;
  const Runtime::Instance::Component::ResourceTypeInstance *OptionsType =
      nullptr;
  const Runtime::Instance::Component::ResourceTypeInstance *FutureResponseType =
      nullptr;

  /// Run the exchange of the future at Rep: the request goes out as its body
  /// is written, and the response is there once its head arrived.
  Expect<void> runExchange(Runtime::Component::CallingFrame &Frame,
                           uint64_t Rep);
  /// Receive the rest of the body of the future trailers at Rep.
  Expect<void> runTrailers(Runtime::Component::CallingFrame &Frame,
                           uint64_t Rep);
  /// What the response of a server waits for before more of it goes out.
  enum class ResponseWait : uint8_t { None, Socket, Guest };
  /// Send what there is of the response of the outparam at Rep, without
  /// blocking.
  ResponseWait sendResponse(uint64_t Rep) noexcept;
  /// Send the response of the outparam at Rep as its body is written.
  Expect<void> runResponse(Runtime::Component::CallingFrame &Frame,
                           uint64_t Rep);
  /// Send the rest of that response once its handler returned, holding the
  /// thread; false when the handler set none or left it unfinished.
  bool finishResponse(uint64_t Rep) noexcept;
  /// Give up the response of a client that takes no more of it.
  void failResponse(uint64_t Rep) noexcept;
  /// Remove a parent of an outgoing body together with the body it names.
  void removeOutgoingRequest(uint64_t Rep) noexcept;
  void removeOutgoingResponse(uint64_t Rep) noexcept;
  void removeFutureResponse(uint64_t Rep) noexcept;
};

/// The addresses of Host at Port, resolved now.
HttpResult<std::vector<WasiP3::RawAddress>>
resolveHttpAddresses(const std::string &Host, uint16_t Port);

/// The error of a failed connection or a failed name resolution.
HttpError getConnectError(__wasi_errno_t Errno) noexcept;
HttpError getResolveError(__wasi_errno_t Errno) noexcept;

/// The HTTP/1.1 head of Request for a body of Length bytes, a chunked one
/// without a length, and the host and port it goes to.
HttpResult<std::string> encodeHttp11(const OutgoingRequest &Request,
                                     std::optional<uint64_t> Length,
                                     std::string &Host, uint16_t &Port);

/// Data as one chunk of a chunked body.
std::vector<uint8_t> encodeChunk(Span<const uint8_t> Data);

/// The end of a chunked body with its trailers.
HttpResult<std::string> encodeLastChunk(const std::optional<Fields> &Trailers);

/// The response the head Head of an HTTP/1.1 reply opens; its body decodes
/// what follows the head.
HttpResult<std::unique_ptr<IncomingResponse>>
decodeHttp11(std::string_view Head, bool HeadRequest);

/// The request the head Head of an HTTP/1.1 request opens, as a server reads
/// it; its body decodes what follows the head. IsWaiting tells whether the
/// client waits for an interim response before it sends the body.
HttpResult<std::unique_ptr<IncomingRequest>>
decodeHttp11Request(std::string_view Head, bool &IsWaiting);

/// The head of Response for a body of Length bytes, a chunked one without a
/// length, on a connection that closes after it.
std::string encodeHttp11Response(const OutgoingResponse &Response,
                                 std::optional<uint64_t> Length,
                                 bool IsChunked);

/// Connect to the server of Request and send the head of the request, parking
/// Frame while the socket is not ready; Length as for `encodeHttp11`. A Policy
/// that does not allow the host of the request refuses it.
Expect<HttpResult<std::shared_ptr<WasiComponent::Connection>>>
sendHttp11(Runtime::Component::CallingFrame &Frame,
           const OutgoingRequest &Request, std::optional<uint64_t> Length,
           const RequestOptions &Options,
           const WasiComponent::NetworkPolicy *Policy);

/// Receive the head of the response over Conn, parking Frame; the body of the
/// response keeps the connection.
Expect<HttpResult<std::unique_ptr<IncomingResponse>>>
receiveHttp11(Runtime::Component::CallingFrame &Frame,
              std::shared_ptr<WasiComponent::Connection> Conn, bool HeadRequest,
              const RequestOptions &Options);

using FieldsBorrow = Runtime::Component::Borrow<Fields>;
using IncomingRequestBorrow = Runtime::Component::Borrow<IncomingRequest>;
using OutgoingRequestBorrow = Runtime::Component::Borrow<OutgoingRequest>;
using OptionsBorrow = Runtime::Component::Borrow<RequestOptions>;
using IncomingResponseBorrow = Runtime::Component::Borrow<IncomingResponse>;
using IncomingBodyBorrow = Runtime::Component::Borrow<IncomingBody>;
using TrailersBorrow = Runtime::Component::Borrow<FutureTrailers>;
using OutgoingResponseBorrow = Runtime::Component::Borrow<OutgoingResponse>;
using OutgoingBodyBorrow = Runtime::Component::Borrow<OutgoingBody>;
using FutureResponseBorrow = Runtime::Component::Borrow<FutureIncomingResponse>;
using FieldEntry = std::tuple<std::string, std::vector<uint8_t>>;

} // namespace WasiP2
} // namespace Host

namespace Runtime {
namespace Component {

template <> struct Wit<Host::WasiP2::Method> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    WitVariant::Cases Cases;
    for (const char *Label : {"get", "head", "post", "put", "delete", "connect",
                              "options", "trace", "patch"}) {
      Cases.emplace_back(Label, std::nullopt);
    }
    Cases.emplace_back("other", Wit<std::string>::type(Mint));
    return WitVariant::type(Mint, std::move(Cases));
  }
  static Host::WasiP2::Method from(const ComponentValVariant &V) {
    const auto &Val = WitVariant::value(V);
    Host::WasiP2::Method M;
    M.Case = static_cast<Host::WasiP2::Method::Kind>(Val.Case);
    if (M.Case == Host::WasiP2::Method::Other && Val.Payload) {
      M.Name = Wit<std::string>::from(*Val.Payload);
    }
    return M;
  }
  static ComponentValVariant into(Host::WasiP2::Method &&M) noexcept {
    if (M.Case == Host::WasiP2::Method::Other) {
      return WitVariant::into(M.Case,
                              Wit<std::string>::into(std::move(M.Name)));
    }
    return WitVariant::into(M.Case);
  }
};

template <> struct Wit<Host::WasiP2::Scheme> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitVariant::type(Mint, {{"HTTP", std::nullopt},
                                   {"HTTPS", std::nullopt},
                                   {"other", Wit<std::string>::type(Mint)}});
  }
  static Host::WasiP2::Scheme from(const ComponentValVariant &V) {
    const auto &Val = WitVariant::value(V);
    Host::WasiP2::Scheme S;
    S.Case = static_cast<Host::WasiP2::Scheme::Kind>(Val.Case);
    if (S.Case == Host::WasiP2::Scheme::Other && Val.Payload) {
      S.Name = Wit<std::string>::from(*Val.Payload);
    }
    return S;
  }
  static ComponentValVariant into(Host::WasiP2::Scheme &&S) noexcept {
    if (S.Case == Host::WasiP2::Scheme::Other) {
      return WitVariant::into(S.Case,
                              Wit<std::string>::into(std::move(S.Name)));
    }
    return WitVariant::into(S.Case);
  }
};

template <> struct Wit<Host::WasiP2::HeaderError> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitVariant::type(Mint, {{"invalid-syntax", std::nullopt},
                                   {"forbidden", std::nullopt},
                                   {"immutable", std::nullopt}});
  }
  static Host::WasiP2::HeaderError from(const ComponentValVariant &V) {
    return static_cast<Host::WasiP2::HeaderError>(WitVariant::value(V).Case);
  }
  static ComponentValVariant into(Host::WasiP2::HeaderError E) noexcept {
    return WitVariant::into(static_cast<uint32_t>(E));
  }
};

template <> struct Wit<Host::WasiP2::DnsErrorPayload> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitRecord::type(
        Mint, {{"rcode", Wit<std::optional<std::string>>::type(Mint)},
               {"info-code", Wit<std::optional<uint16_t>>::type(Mint)}});
  }
  static Host::WasiP2::DnsErrorPayload from(const ComponentValVariant &V) {
    auto F = WitRecord::fields(V);
    return {Wit<std::optional<std::string>>::from(F[0]),
            Wit<std::optional<uint16_t>>::from(F[1])};
  }
  static ComponentValVariant into(Host::WasiP2::DnsErrorPayload &&P) noexcept {
    return WitRecord::into(
        {Wit<std::optional<std::string>>::into(std::move(P.Rcode)),
         Wit<std::optional<uint16_t>>::into(std::move(P.InfoCode))});
  }
};

template <> struct Wit<Host::WasiP2::TlsAlertReceivedPayload> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitRecord::type(
        Mint, {{"alert-id", Wit<std::optional<uint8_t>>::type(Mint)},
               {"alert-message", Wit<std::optional<std::string>>::type(Mint)}});
  }
  static Host::WasiP2::TlsAlertReceivedPayload
  from(const ComponentValVariant &V) {
    auto F = WitRecord::fields(V);
    return {Wit<std::optional<uint8_t>>::from(F[0]),
            Wit<std::optional<std::string>>::from(F[1])};
  }
  static ComponentValVariant
  into(Host::WasiP2::TlsAlertReceivedPayload &&P) noexcept {
    return WitRecord::into(
        {Wit<std::optional<uint8_t>>::into(std::move(P.AlertId)),
         Wit<std::optional<std::string>>::into(std::move(P.AlertMessage))});
  }
};

template <> struct Wit<Host::WasiP2::FieldSizePayload> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitRecord::type(
        Mint, {{"field-name", Wit<std::optional<std::string>>::type(Mint)},
               {"field-size", Wit<std::optional<uint32_t>>::type(Mint)}});
  }
  static Host::WasiP2::FieldSizePayload from(const ComponentValVariant &V) {
    auto F = WitRecord::fields(V);
    return {Wit<std::optional<std::string>>::from(F[0]),
            Wit<std::optional<uint32_t>>::from(F[1])};
  }
  static ComponentValVariant into(Host::WasiP2::FieldSizePayload &&P) noexcept {
    return WitRecord::into(
        {Wit<std::optional<std::string>>::into(std::move(P.FieldName)),
         Wit<std::optional<uint32_t>>::into(std::move(P.FieldSize))});
  }
};

template <> struct Wit<Host::WasiP2::HttpError> {
  /// The payload shape of each case.
  enum class Payload {
    None,
    Dns,
    Tls,
    OptU64,
    OptU32,
    OptField,
    Field,
    OptStr
  };
  static constexpr Payload Shapes[] = {
      Payload::None,   Payload::Dns,    Payload::None,     Payload::None,
      Payload::None,   Payload::None,   Payload::None,     Payload::None,
      Payload::None,   Payload::None,   Payload::None,     Payload::None,
      Payload::None,   Payload::None,   Payload::Tls,      Payload::None,
      Payload::None,   Payload::OptU64, Payload::None,     Payload::None,
      Payload::None,   Payload::OptU32, Payload::OptField, Payload::OptU32,
      Payload::Field,  Payload::None,   Payload::OptU32,   Payload::Field,
      Payload::OptU64, Payload::OptU32, Payload::Field,    Payload::OptStr,
      Payload::OptStr, Payload::None,   Payload::None,     Payload::None,
      Payload::None,   Payload::None,   Payload::OptStr};
  static constexpr const char *Labels[] = {"DNS-timeout",
                                           "DNS-error",
                                           "destination-not-found",
                                           "destination-unavailable",
                                           "destination-IP-prohibited",
                                           "destination-IP-unroutable",
                                           "connection-refused",
                                           "connection-terminated",
                                           "connection-timeout",
                                           "connection-read-timeout",
                                           "connection-write-timeout",
                                           "connection-limit-reached",
                                           "TLS-protocol-error",
                                           "TLS-certificate-error",
                                           "TLS-alert-received",
                                           "HTTP-request-denied",
                                           "HTTP-request-length-required",
                                           "HTTP-request-body-size",
                                           "HTTP-request-method-invalid",
                                           "HTTP-request-URI-invalid",
                                           "HTTP-request-URI-too-long",
                                           "HTTP-request-header-section-size",
                                           "HTTP-request-header-size",
                                           "HTTP-request-trailer-section-size",
                                           "HTTP-request-trailer-size",
                                           "HTTP-response-incomplete",
                                           "HTTP-response-header-section-size",
                                           "HTTP-response-header-size",
                                           "HTTP-response-body-size",
                                           "HTTP-response-trailer-section-size",
                                           "HTTP-response-trailer-size",
                                           "HTTP-response-transfer-coding",
                                           "HTTP-response-content-coding",
                                           "HTTP-response-timeout",
                                           "HTTP-upgrade-failed",
                                           "HTTP-protocol-error",
                                           "loop-detected",
                                           "configuration-error",
                                           "internal-error"};
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    WitVariant::Cases Cases;
    for (size_t I = 0; I < 39; ++I) {
      std::optional<ComponentValType> P;
      switch (Shapes[I]) {
      case Payload::None:
        break;
      case Payload::Dns:
        P = Wit<Host::WasiP2::DnsErrorPayload>::type(Mint);
        break;
      case Payload::Tls:
        P = Wit<Host::WasiP2::TlsAlertReceivedPayload>::type(Mint);
        break;
      case Payload::OptU64:
        P = Wit<std::optional<uint64_t>>::type(Mint);
        break;
      case Payload::OptU32:
        P = Wit<std::optional<uint32_t>>::type(Mint);
        break;
      case Payload::OptField:
        P = Wit<std::optional<Host::WasiP2::FieldSizePayload>>::type(Mint);
        break;
      case Payload::Field:
        P = Wit<Host::WasiP2::FieldSizePayload>::type(Mint);
        break;
      case Payload::OptStr:
        P = Wit<std::optional<std::string>>::type(Mint);
        break;
      }
      Cases.emplace_back(Labels[I], P);
    }
    return WitVariant::type(Mint, std::move(Cases));
  }
  static Host::WasiP2::HttpError from(const ComponentValVariant &V) {
    const auto &Val = WitVariant::value(V);
    Host::WasiP2::HttpError Err;
    Err.Case = static_cast<Host::WasiP2::HttpError::Kind>(Val.Case);
    if (!Val.Payload) {
      return Err;
    }
    switch (Shapes[Val.Case]) {
    case Payload::None:
      break;
    case Payload::Dns:
      Err.Dns = Wit<Host::WasiP2::DnsErrorPayload>::from(*Val.Payload);
      break;
    case Payload::Tls:
      Err.Tls = Wit<Host::WasiP2::TlsAlertReceivedPayload>::from(*Val.Payload);
      break;
    case Payload::OptU64:
      Err.Size = Wit<std::optional<uint64_t>>::from(*Val.Payload);
      break;
    case Payload::OptU32:
      Err.Count = Wit<std::optional<uint32_t>>::from(*Val.Payload);
      break;
    case Payload::OptField:
      Err.Field = Wit<std::optional<Host::WasiP2::FieldSizePayload>>::from(
          *Val.Payload);
      break;
    case Payload::Field:
      Err.Field = Wit<Host::WasiP2::FieldSizePayload>::from(*Val.Payload);
      break;
    case Payload::OptStr:
      Err.Text = Wit<std::optional<std::string>>::from(*Val.Payload);
      break;
    }
    return Err;
  }
  static ComponentValVariant into(Host::WasiP2::HttpError &&Err) noexcept {
    switch (Shapes[Err.Case]) {
    case Payload::None:
      return WitVariant::into(Err.Case);
    case Payload::Dns:
      return WitVariant::into(
          Err.Case,
          Wit<Host::WasiP2::DnsErrorPayload>::into(std::move(Err.Dns)));
    case Payload::Tls:
      return WitVariant::into(
          Err.Case,
          Wit<Host::WasiP2::TlsAlertReceivedPayload>::into(std::move(Err.Tls)));
    case Payload::OptU64:
      return WitVariant::into(
          Err.Case, Wit<std::optional<uint64_t>>::into(std::move(Err.Size)));
    case Payload::OptU32:
      return WitVariant::into(
          Err.Case, Wit<std::optional<uint32_t>>::into(std::move(Err.Count)));
    case Payload::OptField:
      return WitVariant::into(
          Err.Case, Wit<std::optional<Host::WasiP2::FieldSizePayload>>::into(
                        std::move(Err.Field)));
    case Payload::Field:
      return WitVariant::into(
          Err.Case, Wit<Host::WasiP2::FieldSizePayload>::into(
                        Err.Field ? std::move(*Err.Field)
                                  : Host::WasiP2::FieldSizePayload{}));
    case Payload::OptStr:
      return WitVariant::into(
          Err.Case, Wit<std::optional<std::string>>::into(std::move(Err.Text)));
    }
    return WitVariant::into(Err.Case);
  }
};

} // namespace Component
} // namespace Runtime

namespace Host {
namespace WasiP2 {

/// The base of the http functions: the tables they resolve in.
template <typename T>
class HttpFunction : public Runtime::Component::HostFunction<T> {
public:
  HttpFunction(HttpHost &H) noexcept : Http(H) {}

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

/// `[method]fields.append`
class FieldsAppend : public HttpFunction<FieldsAppend> {
public:
  static constexpr const char *ParamNames[] = {"self", "name", "value"};
  using HttpFunction::HttpFunction;
  Expect<HeaderStatus> body(Runtime::Component::CallingFrame &,
                            FieldsBorrow Self, std::string Name,
                            std::vector<uint8_t> Value);
};

/// `[method]fields.entries`
class FieldsEntries : public HttpFunction<FieldsEntries> {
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

/// `[method]incoming-request.method`
class IncomingRequestMethod : public HttpFunction<IncomingRequestMethod> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<Method> body(Runtime::Component::CallingFrame &,
                      IncomingRequestBorrow Self);
};

/// `[method]incoming-request.path-with-query` and `authority`
class IncomingRequestText : public HttpFunction<IncomingRequestText> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  IncomingRequestText(HttpHost &H, bool Authority) noexcept
      : HttpFunction(H), Authority(Authority) {}
  Expect<std::optional<std::string>> body(Runtime::Component::CallingFrame &,
                                          IncomingRequestBorrow Self);

private:
  bool Authority;
};

/// `[method]incoming-request.scheme`
class IncomingRequestScheme : public HttpFunction<IncomingRequestScheme> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<std::optional<Scheme>> body(Runtime::Component::CallingFrame &,
                                     IncomingRequestBorrow Self);
};

/// `[method]incoming-request.headers`
class IncomingRequestHeaders : public HttpFunction<IncomingRequestHeaders> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<Runtime::Component::Own<Fields>>
  body(Runtime::Component::CallingFrame &, IncomingRequestBorrow Self);
};

/// `[method]incoming-request.consume`
class IncomingRequestConsume : public HttpFunction<IncomingRequestConsume> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<Expected<Runtime::Component::Own<IncomingBody>,
                  Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &, IncomingRequestBorrow Self);
};

/// `[constructor]outgoing-request`
class OutgoingRequestNew : public HttpFunction<OutgoingRequestNew> {
public:
  static constexpr const char *ParamNames[] = {"headers"};
  using HttpFunction::HttpFunction;
  Expect<Runtime::Component::Own<OutgoingRequest>>
  body(Runtime::Component::CallingFrame &,
       Runtime::Component::Own<Fields> Headers);
};

/// `[method]outgoing-request.body`
class OutgoingRequestBody : public HttpFunction<OutgoingRequestBody> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<Expected<Runtime::Component::Own<OutgoingBody>,
                  Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &, OutgoingRequestBorrow Self);
};

/// `[method]outgoing-request.method`
class OutgoingRequestMethod : public HttpFunction<OutgoingRequestMethod> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<Method> body(Runtime::Component::CallingFrame &,
                      OutgoingRequestBorrow Self);
};

/// `[method]outgoing-request.set-method`
class OutgoingRequestSetMethod : public HttpFunction<OutgoingRequestSetMethod> {
public:
  static constexpr const char *ParamNames[] = {"self", "method"};
  using HttpFunction::HttpFunction;
  Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &, OutgoingRequestBorrow Self,
       Method M);
};

/// `[method]outgoing-request.path-with-query` and `authority`
class OutgoingRequestText : public HttpFunction<OutgoingRequestText> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  OutgoingRequestText(HttpHost &H, bool Authority) noexcept
      : HttpFunction(H), Authority(Authority) {}
  Expect<std::optional<std::string>> body(Runtime::Component::CallingFrame &,
                                          OutgoingRequestBorrow Self);

private:
  bool Authority;
};

/// `[method]outgoing-request.set-path-with-query`
class OutgoingRequestSetPathWithQuery
    : public HttpFunction<OutgoingRequestSetPathWithQuery> {
public:
  static constexpr const char *ParamNames[] = {"self", "path-with-query"};
  using HttpFunction::HttpFunction;
  Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &, OutgoingRequestBorrow Self,
       std::optional<std::string> PathWithQuery);
};

/// `[method]outgoing-request.set-authority`
class OutgoingRequestSetAuthority
    : public HttpFunction<OutgoingRequestSetAuthority> {
public:
  static constexpr const char *ParamNames[] = {"self", "authority"};
  using HttpFunction::HttpFunction;
  Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &, OutgoingRequestBorrow Self,
       std::optional<std::string> Authority);
};

/// `[method]outgoing-request.scheme`
class OutgoingRequestScheme : public HttpFunction<OutgoingRequestScheme> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<std::optional<Scheme>> body(Runtime::Component::CallingFrame &,
                                     OutgoingRequestBorrow Self);
};

/// `[method]outgoing-request.set-scheme`
class OutgoingRequestSetScheme : public HttpFunction<OutgoingRequestSetScheme> {
public:
  static constexpr const char *ParamNames[] = {"self", "scheme"};
  using HttpFunction::HttpFunction;
  Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &, OutgoingRequestBorrow Self,
       std::optional<Scheme> S);
};

/// `[method]outgoing-request.headers`
class OutgoingRequestHeaders : public HttpFunction<OutgoingRequestHeaders> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<Runtime::Component::Own<Fields>>
  body(Runtime::Component::CallingFrame &, OutgoingRequestBorrow Self);
};

/// `[constructor]request-options`
class RequestOptionsNew : public HttpFunction<RequestOptionsNew> {
public:
  using HttpFunction::HttpFunction;
  Expect<Runtime::Component::Own<RequestOptions>>
  body(Runtime::Component::CallingFrame &);
};

/// The three timeout getters of `request-options`.
class RequestOptionsGet : public HttpFunction<RequestOptionsGet> {
public:
  enum class Which { Connect, FirstByte, BetweenBytes };
  static constexpr const char *ParamNames[] = {"self"};
  RequestOptionsGet(HttpHost &H, Which W) noexcept : HttpFunction(H), W(W) {}
  Expect<std::optional<uint64_t>> body(Runtime::Component::CallingFrame &,
                                       OptionsBorrow Self);

private:
  Which W;
};

/// The three timeout setters of `request-options`.
class RequestOptionsSet : public HttpFunction<RequestOptionsSet> {
public:
  using Which = RequestOptionsGet::Which;
  static constexpr const char *ParamNames[] = {"self", "duration"};
  RequestOptionsSet(HttpHost &H, Which W) noexcept : HttpFunction(H), W(W) {}
  Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &, OptionsBorrow Self,
       std::optional<uint64_t> Duration);

private:
  Which W;
};

/// `[static]response-outparam.set`
class ResponseOutparamSet : public HttpFunction<ResponseOutparamSet> {
public:
  static constexpr const char *ParamNames[] = {"param", "response"};
  using HttpFunction::HttpFunction;
  Expect<void>
  body(Runtime::Component::CallingFrame &,
       Runtime::Component::Own<ResponseOutparam> Param,
       HttpResult<Runtime::Component::Own<OutgoingResponse>> Response);
};

/// `[method]incoming-response.status`
class IncomingResponseStatus : public HttpFunction<IncomingResponseStatus> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<uint16_t> body(Runtime::Component::CallingFrame &,
                        IncomingResponseBorrow Self);
};

/// `[method]incoming-response.headers`
class IncomingResponseHeaders : public HttpFunction<IncomingResponseHeaders> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<Runtime::Component::Own<Fields>>
  body(Runtime::Component::CallingFrame &, IncomingResponseBorrow Self);
};

/// `[method]incoming-response.consume`
class IncomingResponseConsume : public HttpFunction<IncomingResponseConsume> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<Expected<Runtime::Component::Own<IncomingBody>,
                  Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &, IncomingResponseBorrow Self);
};

/// `[method]incoming-body.stream`
class IncomingBodyStream : public HttpFunction<IncomingBodyStream> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<Expected<Runtime::Component::Own<InputStream>,
                  Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &, IncomingBodyBorrow Self);
};

/// `[static]incoming-body.finish`
class IncomingBodyFinish : public HttpFunction<IncomingBodyFinish> {
public:
  static constexpr const char *ParamNames[] = {"this"};
  using HttpFunction::HttpFunction;
  Expect<Runtime::Component::Own<FutureTrailers>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Own<IncomingBody> This);
};

/// `[method]future-trailers.subscribe`
class FutureTrailersSubscribe : public HttpFunction<FutureTrailersSubscribe> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<Runtime::Component::Own<PollSource>>
  body(Runtime::Component::CallingFrame &, TrailersBorrow Self);
};

/// `[method]future-trailers.get`
class FutureTrailersGet : public HttpFunction<FutureTrailersGet> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  using Result = std::optional<
      Expected<HttpResult<std::optional<Runtime::Component::Own<Fields>>>,
               Runtime::Component::WitUnit>>;
  Expect<Result> body(Runtime::Component::CallingFrame &, TrailersBorrow Self);
};

/// `[constructor]outgoing-response`
class OutgoingResponseNew : public HttpFunction<OutgoingResponseNew> {
public:
  static constexpr const char *ParamNames[] = {"headers"};
  using HttpFunction::HttpFunction;
  Expect<Runtime::Component::Own<OutgoingResponse>>
  body(Runtime::Component::CallingFrame &,
       Runtime::Component::Own<Fields> Headers);
};

/// `[method]outgoing-response.status-code`
class OutgoingResponseStatus : public HttpFunction<OutgoingResponseStatus> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<uint16_t> body(Runtime::Component::CallingFrame &,
                        OutgoingResponseBorrow Self);
};

/// `[method]outgoing-response.set-status-code`
class OutgoingResponseSetStatus
    : public HttpFunction<OutgoingResponseSetStatus> {
public:
  static constexpr const char *ParamNames[] = {"self", "status-code"};
  using HttpFunction::HttpFunction;
  Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &, OutgoingResponseBorrow Self,
       uint16_t Status);
};

/// `[method]outgoing-response.headers`
class OutgoingResponseHeaders : public HttpFunction<OutgoingResponseHeaders> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<Runtime::Component::Own<Fields>>
  body(Runtime::Component::CallingFrame &, OutgoingResponseBorrow Self);
};

/// `[method]outgoing-response.body`
class OutgoingResponseBody : public HttpFunction<OutgoingResponseBody> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<Expected<Runtime::Component::Own<OutgoingBody>,
                  Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &, OutgoingResponseBorrow Self);
};

/// `[method]outgoing-body.write`
class OutgoingBodyWrite : public HttpFunction<OutgoingBodyWrite> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<Expected<Runtime::Component::Own<OutputStream>,
                  Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &, OutgoingBodyBorrow Self);
};

/// `[static]outgoing-body.finish`
class OutgoingBodyFinish : public HttpFunction<OutgoingBodyFinish> {
public:
  static constexpr const char *ParamNames[] = {"this", "trailers"};
  using HttpFunction::HttpFunction;
  Expect<HttpStatus>
  body(Runtime::Component::CallingFrame &,
       Runtime::Component::Own<OutgoingBody> This,
       std::optional<Runtime::Component::Own<Fields>> Trailers);
};

/// `[method]future-incoming-response.subscribe`
class FutureResponseSubscribe : public HttpFunction<FutureResponseSubscribe> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  Expect<Runtime::Component::Own<PollSource>>
  body(Runtime::Component::CallingFrame &, FutureResponseBorrow Self);
};

/// `[method]future-incoming-response.get`
class FutureResponseGet : public HttpFunction<FutureResponseGet> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  using HttpFunction::HttpFunction;
  using Result = std::optional<
      Expected<HttpResult<Runtime::Component::Own<IncomingResponse>>,
               Runtime::Component::WitUnit>>;
  Expect<Result> body(Runtime::Component::CallingFrame &,
                      FutureResponseBorrow Self);
};

/// `http-error-code: func(err: borrow<io-error>) -> option<error-code>`
class HttpErrorCode : public HttpFunction<HttpErrorCode> {
public:
  static constexpr const char *ParamNames[] = {"err"};
  using HttpFunction::HttpFunction;
  Expect<std::optional<HttpError>> body(Runtime::Component::CallingFrame &,
                                        ErrorBorrow Err);
};

/// `outgoing-handler.handle`
class OutgoingHandle : public HttpFunction<OutgoingHandle> {
public:
  static constexpr const char *ParamNames[] = {"request", "options"};
  using HttpFunction::HttpFunction;
  Expect<HttpResult<Runtime::Component::Own<FutureIncomingResponse>>>
  body(Runtime::Component::CallingFrame &,
       Runtime::Component::Own<OutgoingRequest> Request,
       std::optional<Runtime::Component::Own<RequestOptions>> Options);
};

/// `wasi:http/types@0.2.12`
class HttpTypesInstance : public Runtime::Instance::ComponentInstance {
public:
  HttpTypesInstance(HttpHost &Http);
};

/// `wasi:http/outgoing-handler@0.2.12`
class OutgoingHandlerInstance : public Runtime::Instance::ComponentInstance {
public:
  OutgoingHandlerInstance(HttpHost &Http);
};

/// The two instances of `wasi:http@0.2.12`, in order.
std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newHttpInstances(HttpHost &Http);

} // namespace WasiP2
} // namespace Host
} // namespace WasmEdge
