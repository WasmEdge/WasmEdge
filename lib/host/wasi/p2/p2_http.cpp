// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "host/wasi/component/clocks.h"
#include "host/wasi/component/node.h"
#include "host/wasi/component/result.h"
#include "host/wasi/p2/http.h"
#include "host/wasi/p3/sockets.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <utility>

namespace WasmEdge {
namespace Host {
namespace WasiP2 {

namespace {

// The most the head of a response, a chunk-size line or a trailer section
// may take.
constexpr size_t MaxSectionSize = 65536;
// The bytes an outgoing body holds before its writer has to wait.
constexpr uint64_t BodyWindow = 65536;
// The time a client of a server may take no byte of its response.
constexpr std::chrono::seconds ResponseStall{30};
// The timeout of a step whose option is not set, in nanoseconds.
constexpr uint64_t DefaultTimeout = UINT64_C(600000000000);

std::string toLowerCase(std::string_view S) {
  std::string Out(S);
  for (auto &C : Out) {
    C = static_cast<char>(std::tolower(static_cast<unsigned char>(C)));
  }
  return Out;
}

template <typename T> HttpResult<T> fail(HttpError E) noexcept {
  return Unexpected<HttpError>(std::move(E));
}

HeaderStatus headerFail(HeaderError E) noexcept {
  return Unexpected<HeaderError>(E);
}

// The host and port of an authority; a missing port is the scheme's.
bool splitAuthority(std::string_view Authority, std::string &Host,
                    uint16_t &Port) {
  if (Authority.empty()) {
    return false;
  }
  std::string_view Rest = Authority;
  if (Rest.front() == '[') {
    const auto End = Rest.find(']');
    if (End == std::string_view::npos) {
      return false;
    }
    Host = std::string(Rest.substr(1, End - 1));
    Rest = Rest.substr(End + 1);
    if (Rest.empty()) {
      return true;
    }
    if (Rest.front() != ':') {
      return false;
    }
    Rest = Rest.substr(1);
  } else {
    const auto Colon = Rest.rfind(':');
    if (Colon == std::string_view::npos) {
      Host = std::string(Rest);
      return true;
    }
    Host = std::string(Rest.substr(0, Colon));
    Rest = Rest.substr(Colon + 1);
  }
  if (Rest.empty() || Rest.size() > 5) {
    return false;
  }
  uint32_t P = 0;
  for (char C : Rest) {
    if (!std::isdigit(static_cast<unsigned char>(C))) {
      return false;
    }
    P = P * 10 + static_cast<uint32_t>(C - '0');
  }
  if (P == 0 || P > 65535) {
    return false;
  }
  Port = static_cast<uint16_t>(P);
  return !Host.empty();
}

// The deadline of a step: its timeout from now, the default without one.
std::chrono::steady_clock::time_point
getDeadline(std::optional<uint64_t> Timeout) noexcept {
  return WasiComponent::getSteadyDeadline(Timeout.value_or(DefaultTimeout));
}

// The error of a transfer the connection did not complete.
HttpError getTransferError(__wasi_errno_t Errno) noexcept {
  return HttpError::of(Errno == __WASI_ERRNO_TIMEDOUT
                           ? HttpError::ConnectionReadTimeout
                           : HttpError::ConnectionTerminated);
}

// The errno an error of a body travels as inside an `error` of `wasi:io`.
__wasi_errno_t getErrno(const HttpError &E) noexcept {
  switch (E.Case) {
  case HttpError::ConnectionReadTimeout:
    return __WASI_ERRNO_TIMEDOUT;
  case HttpError::HttpResponseIncomplete:
    return __WASI_ERRNO_CONNABORTED;
  case HttpError::HttpProtocolError:
    return __WASI_ERRNO_PROTO;
  case HttpError::HttpResponseTrailerSectionSize:
    return __WASI_ERRNO_MSGSIZE;
  case HttpError::HttpRequestBodySize:
  case HttpError::HttpResponseBodySize:
    return __WASI_ERRNO_FBIG;
  default:
    return __WASI_ERRNO_CONNRESET;
  }
}

// A non-blocking connection to Host:Port made before Until, trying each
// resolved address.
Expect<HttpResult<std::shared_ptr<WASI::VINode>>>
connectTo(Runtime::Component::CallingFrame &Frame, const std::string &Host,
          uint16_t Port, std::chrono::steady_clock::time_point Until) {
  auto Addresses = resolveHttpAddresses(Host, Port);
  if (!Addresses) {
    return fail<std::shared_ptr<WASI::VINode>>(std::move(Addresses.error()));
  }
  std::optional<HttpError> First;
  for (const auto &Raw : *Addresses) {
    auto Node =
        WASI::VINode::sockOpen(Raw.Family, __WASI_SOCK_TYPE_SOCK_STREAM);
    if (Node) {
      if (auto Res = (*Node)->fdFdstatSetFlags(__WASI_FDFLAGS_NONBLOCK); !Res) {
        Node = WASI::WasiUnexpect(Res.error());
      }
    }
    if (!Node) {
      if (!First) {
        First = getConnectError(Node.error());
      }
      continue;
    }
    EXPECTED_TRY(auto Res,
                 WasiComponent::sockConnect(Frame, **Node, Raw.Family,
                                            Raw.bytes(), Raw.Port, Until));
    if (Res) {
      return HttpResult<std::shared_ptr<WASI::VINode>>(std::move(*Node));
    }
    if (!First) {
      First = getConnectError(Res.error());
    }
    // A cancelled or timed-out attempt ends the others too.
    if (Frame.isCancelled() || Res.error() == __WASI_ERRNO_TIMEDOUT) {
      break;
    }
  }
  return fail<std::shared_ptr<WASI::VINode>>(
      First ? *First : HttpError::of(HttpError::DestinationUnavailable));
}

// One field line into Out; false when the line is no field.
bool parseField(std::string_view Line, Fields &Out) {
  const auto Colon = Line.find(':');
  if (Colon == std::string_view::npos || Colon == 0) {
    return false;
  }
  std::string_view Name = Line.substr(0, Colon);
  std::string_view Value = Line.substr(Colon + 1);
  while (!Value.empty() && (Value.front() == ' ' || Value.front() == '\t')) {
    Value.remove_prefix(1);
  }
  while (!Value.empty() && (Value.back() == ' ' || Value.back() == '\t')) {
    Value.remove_suffix(1);
  }
  std::vector<uint8_t> Bytes(Value.begin(), Value.end());
  if (!Fields::isValidName(Name) || !Fields::isValidValue(Bytes)) {
    return false;
  }
  Out.Entries.emplace_back(toLowerCase(Name), std::move(Bytes));
  return true;
}

// The decimal value of a content-length, false on a non-digit or overflow.
bool parseContentLength(std::string_view Text, uint64_t &N) noexcept {
  N = 0;
  if (Text.empty()) {
    return false;
  }
  for (char C : Text) {
    if (!std::isdigit(static_cast<unsigned char>(C))) {
      return false;
    }
    const auto Digit = static_cast<uint64_t>(C - '0');
    if (N > (std::numeric_limits<uint64_t>::max() - Digit) / 10) {
      return false;
    }
    N = N * 10 + Digit;
  }
  return true;
}

// A pollable over the future FutureRep names, ready once it has a result.
class FutureResponseSource : public PollSource {
public:
  FutureResponseSource(HttpHost &H, uint64_t Rep) noexcept
      : Http(H), FutureRep(Rep) {}
  bool ready() noexcept override {
    const FutureIncomingResponse *Future = Http.FutureResponses.get(FutureRep);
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
  FutureTrailersSource(HttpHost &H, uint64_t Rep) noexcept
      : Http(H), FutureRep(Rep) {}
  bool ready() noexcept override {
    const FutureTrailers *Future = Http.Trailers.get(FutureRep);
    return Future == nullptr || !Future->Body || !Future->Body->Conn;
  }
  void addInterest(std::optional<std::chrono::steady_clock::time_point> &,
                   std::vector<PollEntry> &) noexcept override {}

private:
  HttpHost &Http;
  uint64_t FutureRep;
};

// The error of a TLS handshake that did not complete.
HttpError getTlsError(__wasi_errno_t Errno,
                      const WasiComponent::TlsFailure &Failure) noexcept {
  if (Errno == __WASI_ERRNO_TIMEDOUT) {
    return HttpError::of(HttpError::ConnectionTimeout);
  }
  if (Errno != __WASI_ERRNO_PROTO) {
    return HttpError::of(HttpError::ConnectionTerminated);
  }
  switch (Failure.Case) {
  case WasiComponent::TlsFailure::Certificate:
    return HttpError::of(HttpError::TlsCertificateError);
  case WasiComponent::TlsFailure::Alert: {
    HttpError Alert = HttpError::of(HttpError::TlsAlertReceived);
    Alert.Tls.AlertId = Failure.AlertId;
    return Alert;
  }
  default:
    return HttpError::of(HttpError::TlsProtocolError);
  }
}

} // namespace

HttpResult<std::vector<WasiP3::RawAddress>>
resolveHttpAddresses(const std::string &Host, uint16_t Port) {
  auto Addresses = WasiP3::resolveHostname(Host);
  if (!Addresses) {
    return HttpResult<std::vector<WasiP3::RawAddress>>(
        Unexpected<HttpError>(getResolveError(Addresses.error())));
  }
  if (Addresses->empty()) {
    return HttpResult<std::vector<WasiP3::RawAddress>>(
        Unexpected<HttpError>(getResolveError(__WASI_ERRNO_AINONAME)));
  }
  std::vector<WasiP3::RawAddress> Raws;
  for (const auto &A : *Addresses) {
    WasiP3::IpSocketAddress Addr;
    Addr.Family = A.Family;
    if (A.Family == WasiP3::IpAddressFamily::Ipv4) {
      Addr.V4 = WasiP3::Ipv4SocketAddress{Port, A.V4};
    } else {
      Addr.V6 = WasiP3::Ipv6SocketAddress{Port, 0, A.V6, 0};
    }
    Raws.push_back(Addr.raw());
  }
  return Raws;
}

HttpError getConnectError(__wasi_errno_t Errno) noexcept {
  switch (Errno) {
  case __WASI_ERRNO_CONNREFUSED:
    return HttpError::of(HttpError::ConnectionRefused);
  case __WASI_ERRNO_TIMEDOUT:
    return HttpError::of(HttpError::ConnectionTimeout);
  case __WASI_ERRNO_NETUNREACH:
  case __WASI_ERRNO_HOSTUNREACH:
    return HttpError::of(HttpError::DestinationIpUnroutable);
  case __WASI_ERRNO_NETDOWN:
    return HttpError::of(HttpError::DestinationUnavailable);
  case __WASI_ERRNO_ACCES:
  case __WASI_ERRNO_PERM:
    return HttpError::of(HttpError::DestinationIpProhibited);
  case __WASI_ERRNO_MFILE:
  case __WASI_ERRNO_NFILE:
    return HttpError::of(HttpError::ConnectionLimitReached);
  default:
    return HttpError::internal("connect failed");
  }
}

HttpError getResolveError(__wasi_errno_t Errno) noexcept {
  switch (Errno) {
  case __WASI_ERRNO_AIAGAIN:
    return HttpError::of(HttpError::DnsTimeout);
  case __WASI_ERRNO_AINONAME:
  case __WASI_ERRNO_AINODATA: {
    HttpError E = HttpError::of(HttpError::DnsError);
    E.Dns.Rcode = "NXDOMAIN";
    return E;
  }
  default:
    return HttpError::of(HttpError::DnsError);
  }
}

bool Scheme::isValidName(std::string_view Name) noexcept {
  if (Name.empty() || !std::isalpha(static_cast<unsigned char>(Name[0]))) {
    return false;
  }
  for (char C : Name) {
    if (!std::isalnum(static_cast<unsigned char>(C)) && C != '+' && C != '-' &&
        C != '.') {
      return false;
    }
  }
  return true;
}

bool Fields::isSameName(std::string_view A, std::string_view B) noexcept {
  if (A.size() != B.size()) {
    return false;
  }
  for (size_t I = 0; I < A.size(); ++I) {
    if (std::tolower(static_cast<unsigned char>(A[I])) !=
        std::tolower(static_cast<unsigned char>(B[I]))) {
      return false;
    }
  }
  return true;
}

bool Fields::isValidName(std::string_view Name) noexcept {
  if (Name.empty()) {
    return false;
  }
  for (char C : Name) {
    const auto U = static_cast<unsigned char>(C);
    if (U <= 0x20 || U >= 0x7F ||
        std::strchr("()<>@,;:\\\"/[]?={}", C) != nullptr) {
      return false;
    }
  }
  return true;
}

bool Fields::isValidValue(Span<const uint8_t> Value) noexcept {
  for (uint8_t B : Value) {
    if ((B < 0x20 && B != '\t') || B == 0x7F) {
      return false;
    }
  }
  return true;
}

bool Fields::isForbiddenName(std::string_view Name) noexcept {
  for (const char *F :
       {"connection", "keep-alive", "proxy-authenticate", "proxy-authorization",
        "proxy-connection", "te", "transfer-encoding", "upgrade",
        "http2-settings", "host"}) {
    if (Fields::isSameName(Name, F)) {
      return true;
    }
  }
  return false;
}

std::string Method::text() const {
  switch (Case) {
  case Method::Get:
    return "GET";
  case Method::Head:
    return "HEAD";
  case Method::Post:
    return "POST";
  case Method::Put:
    return "PUT";
  case Method::Delete:
    return "DELETE";
  case Method::Connect:
    return "CONNECT";
  case Method::Options:
    return "OPTIONS";
  case Method::Trace:
    return "TRACE";
  case Method::Patch:
    return "PATCH";
  case Method::Other:
    return Name;
  }
  return "GET";
}

Method Method::of(std::string_view Text) {
  Method M;
  for (const Kind K :
       {Get, Head, Post, Put, Delete, Connect, Options, Trace, Patch}) {
    M.Case = K;
    if (M.text() == Text) {
      return M;
    }
  }
  M.Case = Other;
  M.Name = std::string(Text);
  return M;
}

std::unique_ptr<Fields> Fields::immutableCopy(const Fields *From) {
  auto Out = std::make_unique<Fields>();
  if (From) {
    Out->Entries = From->Entries;
  }
  Out->Immutable = true;
  return Out;
}

std::vector<std::vector<uint8_t>> Fields::get(std::string_view Name) const {
  std::vector<std::vector<uint8_t>> Out;
  for (const auto &[N, V] : Entries) {
    if (Fields::isSameName(N, Name)) {
      Out.push_back(V);
    }
  }
  return Out;
}

bool Fields::has(std::string_view Name) const noexcept {
  for (const auto &[N, V] : Entries) {
    if (Fields::isSameName(N, Name)) {
      return true;
    }
  }
  return false;
}

std::optional<std::string> Fields::first(std::string_view Name) const {
  for (const auto &[N, V] : Entries) {
    if (Fields::isSameName(N, Name)) {
      return std::string(V.begin(), V.end());
    }
  }
  return std::nullopt;
}

HttpResult<std::optional<uint64_t>> Fields::getContentLength() const noexcept {
  std::optional<uint64_t> Length;
  for (const auto &[N, V] : Entries) {
    if (!Fields::isSameName(N, "content-length")) {
      continue;
    }
    uint64_t Value = 0;
    if (!parseContentLength(
            std::string_view(reinterpret_cast<const char *>(V.data()),
                             V.size()),
            Value) ||
        (Length && *Length != Value)) {
      return Unexpected<HttpError>(HttpError::of(HttpError::HttpProtocolError));
    }
    Length = Value;
  }
  return Length;
}

bool Fields::isSendable() const noexcept {
  for (const auto &[N, V] : Entries) {
    if (!Fields::isValidName(N) || !Fields::isValidValue(V) ||
        Fields::isForbiddenName(N)) {
      return false;
    }
  }
  return true;
}

void Fields::removeForbidden() noexcept {
  Entries.erase(std::remove_if(Entries.begin(), Entries.end(),
                               [](const auto &E) {
                                 return Fields::isForbiddenName(E.first);
                               }),
                Entries.end());
}

bool OutgoingRequest::isValidAuthority(std::string_view Authority) noexcept {
  for (char C : Authority) {
    const auto U = static_cast<unsigned char>(C);
    if (U <= 0x20 || U >= 0x7F) {
      return false;
    }
  }
  std::string Host;
  uint16_t Port = 0;
  return splitAuthority(Authority, Host, Port);
}

bool OutgoingRequest::isValidPathWithQuery(std::string_view Path) noexcept {
  for (char C : Path) {
    const auto U = static_cast<unsigned char>(C);
    if (U <= 0x20 || U >= 0x7F || C == '#') {
      return false;
    }
  }
  return true;
}

void IncomingBody::decode(Span<const uint8_t> Raw) noexcept {
  size_t Pos = 0;
  while (Pos < Raw.size() && !Failure && Status != IncomingBodyState::Ended) {
    switch (Status) {
    case IncomingBodyState::Close:
      Data.insert(Data.end(), Raw.begin() + static_cast<std::ptrdiff_t>(Pos),
                  Raw.end());
      Pos = Raw.size();
      break;
    case IncomingBodyState::Length:
    case IncomingBodyState::ChunkData: {
      const auto Count =
          static_cast<size_t>(std::min<uint64_t>(Remaining, Raw.size() - Pos));
      Data.insert(Data.end(), Raw.begin() + static_cast<std::ptrdiff_t>(Pos),
                  Raw.begin() + static_cast<std::ptrdiff_t>(Pos + Count));
      Pos += Count;
      Remaining -= Count;
      if (Remaining == 0) {
        Status = Status == IncomingBodyState::Length
                     ? IncomingBodyState::Ended
                     : IncomingBodyState::ChunkEnd;
      }
      break;
    }
    default: {
      // The other states read a line.
      const char C = static_cast<char>(Raw[Pos++]);
      if (Status == IncomingBodyState::Trailers &&
          ++Remaining > MaxSectionSize) {
        Failure = HttpError::of(HttpError::HttpResponseTrailerSectionSize);
        break;
      }
      if (C != '\n') {
        Line.push_back(C);
        if (Line.size() > MaxSectionSize) {
          Failure = HttpError::of(HttpError::HttpProtocolError);
        }
        break;
      }
      if (Line.empty() || Line.back() != '\r') {
        Failure = HttpError::of(HttpError::HttpProtocolError);
        break;
      }
      Line.pop_back();
      if (Status == IncomingBodyState::ChunkEnd) {
        if (!Line.empty()) {
          Failure = HttpError::of(HttpError::HttpProtocolError);
        }
        Status = IncomingBodyState::ChunkSize;
      } else if (Status == IncomingBodyState::ChunkSize) {
        const std::string_view Hex =
            std::string_view(Line).substr(0, Line.find(';'));
        uint64_t Size = 0;
        bool IsHex = !Hex.empty();
        for (char Digit : Hex) {
          const auto U = static_cast<unsigned char>(Digit);
          if (!std::isxdigit(U) || Size > (UINT64_MAX >> 4)) {
            IsHex = false;
            break;
          }
          Size = (Size << 4) |
                 static_cast<uint64_t>(std::isdigit(U)
                                           ? Digit - '0'
                                           : std::tolower(U) - 'a' + 10);
        }
        if (!IsHex) {
          Failure = HttpError::of(HttpError::HttpProtocolError);
        } else if (Size == 0) {
          Status = IncomingBodyState::Trailers;
        } else {
          Remaining = Size;
          Status = IncomingBodyState::ChunkData;
        }
      } else if (Line.empty()) {
        if (Trailers) {
          Trailers->removeForbidden();
          Trailers->Immutable = true;
        }
        Status = IncomingBodyState::Ended;
      } else {
        if (!Trailers) {
          Trailers.emplace();
        }
        if (!parseField(Line, *Trailers)) {
          Failure = HttpError::of(HttpError::HttpProtocolError);
        }
      }
      Line.clear();
      break;
    }
    }
  }
}

void IncomingBody::decodeEnd() noexcept {
  if (Status == IncomingBodyState::Close) {
    Status = IncomingBodyState::Ended;
  } else if (Status != IncomingBodyState::Ended && !Failure) {
    Failure = HttpError::of(HttpError::HttpResponseIncomplete);
  }
}

bool IncomingBody::receive() noexcept {
  while (Offset == Data.size() && Conn) {
    Data.clear();
    Offset = 0;
    if (Status == IncomingBodyState::Ended || Failure) {
      Conn.reset();
      break;
    }
    std::array<uint8_t, 16384> Buffer;
    if (auto Count = Conn->recv(Buffer); !Count) {
      if (WasiComponent::isPending(Count.error())) {
        if (std::chrono::steady_clock::now() < Deadline) {
          return false;
        }
        Failure = HttpError::of(HttpError::ConnectionReadTimeout);
      } else {
        Failure = HttpError::of(HttpError::ConnectionTerminated);
      }
    } else if (*Count == 0) {
      decodeEnd();
    } else {
      Deadline = std::chrono::steady_clock::now() + BetweenBytes;
      decode(Span<const uint8_t>(Buffer.data(), *Count));
    }
  }
  return true;
}

bool BodyOutputStream::ready() noexcept {
  const OutgoingBody *Body = Http.OutgoingBodies.get(BodyRep);
  return !Body || Body->Finished || Body->Closed ||
         Body->Data.size() < BodyWindow;
}

StreamResult<uint64_t> BodyOutputStream::checkWrite() noexcept {
  const OutgoingBody *Body = Http.OutgoingBodies.get(BodyRep);
  if (!Body || Body->Finished || Body->Closed) {
    return Unexpected<StreamError>(StreamError{true, {}});
  }
  return BodyWindow - std::min<uint64_t>(Body->Data.size(), BodyWindow);
}

StreamResult<Runtime::Component::WitUnit>
BodyOutputStream::write(Span<const uint8_t> Data) noexcept {
  OutgoingBody *Body = Http.OutgoingBodies.get(BodyRep);
  if (!Body || Body->Finished || Body->Closed) {
    return Unexpected<StreamError>(StreamError{true, {}});
  }
  if (Body->Length && Data.size() > *Body->Length - Body->Written) {
    return Unexpected<StreamError>(
        StreamError{false, IoError{__WASI_ERRNO_FBIG,
                                   "body longer than its content-length"}});
  }
  Body->Data.insert(Body->Data.end(), Data.begin(), Data.end());
  Body->Written += Data.size();
  return Runtime::Component::WitUnit{};
}

bool BodyInputStream::ready() noexcept {
  IncomingBody *Body = Http.IncomingBodies.get(BodyRep);
  return !Body || Body->receive();
}

void BodyInputStream::addInterest(
    std::optional<std::chrono::steady_clock::time_point> &Until,
    std::vector<PollEntry> &Entries) noexcept {
  const IncomingBody *Body = Http.IncomingBodies.get(BodyRep);
  if (!Body || !Body->Conn) {
    return;
  }
  if (auto Handle = Body->Conn->getNode().getNativeHandler()) {
    Entries.push_back(PollEntry{*Handle, Body->Conn->wantsWrite(), false});
  }
  Until = Until.has_value() ? std::min(*Until, Body->Deadline) : Body->Deadline;
}

StreamResult<std::vector<uint8_t>>
BodyInputStream::read(uint64_t Len) noexcept {
  IncomingBody *Body = Http.IncomingBodies.get(BodyRep);
  if (!Body) {
    return Unexpected<StreamError>(StreamError{true, {}});
  }
  if (!Body->receive()) {
    return std::vector<uint8_t>();
  }
  if (Body->Offset < Body->Data.size()) {
    const size_t N = static_cast<size_t>(
        std::min<uint64_t>(Len, Body->Data.size() - Body->Offset));
    std::vector<uint8_t> Out(
        Body->Data.begin() + static_cast<std::ptrdiff_t>(Body->Offset),
        Body->Data.begin() + static_cast<std::ptrdiff_t>(Body->Offset + N));
    Body->Offset += N;
    return Out;
  }
  if (Body->Failure) {
    return Unexpected<StreamError>(StreamError{
        false, IoError{getErrno(*Body->Failure), "the body did not arrive"}});
  }
  return Unexpected<StreamError>(StreamError{true, {}});
}

HttpResult<std::string> encodeHttp11(const OutgoingRequest &Request,
                                     std::optional<uint64_t> Length,
                                     std::string &Host, uint16_t &Port) {
  const bool IsTls = Request.S && Request.S->Case == Scheme::Https;
  if (IsTls && !WasiComponent::Connection::hasTls()) {
    return fail<std::string>(HttpError::internal("TLS is not supported"));
  }
  if (Request.S && Request.S->Case == Scheme::Other) {
    return fail<std::string>(HttpError::of(HttpError::HttpRequestUriInvalid));
  }
  if (!Request.Authority) {
    return fail<std::string>(HttpError::of(HttpError::HttpRequestUriInvalid));
  }
  Port = IsTls ? 443 : 80;
  if (!OutgoingRequest::isValidAuthority(*Request.Authority) ||
      !splitAuthority(*Request.Authority, Host, Port)) {
    return fail<std::string>(HttpError::of(HttpError::HttpRequestUriInvalid));
  }
  const std::string MethodName = Request.M.text();
  if (!Fields::isValidName(MethodName)) {
    return fail<std::string>(
        HttpError::of(HttpError::HttpRequestMethodInvalid));
  }
  // A tunnel is not a request this client can make.
  if (MethodName == "CONNECT") {
    return fail<std::string>(HttpError::of(HttpError::HttpRequestDenied));
  }
  std::string Target = Request.PathWithQuery.value_or("/");
  if (!OutgoingRequest::isValidPathWithQuery(Target)) {
    return fail<std::string>(HttpError::of(HttpError::HttpRequestUriInvalid));
  }
  if (Target.empty() || (Target.front() != '/' && Target != "*")) {
    Target.insert(Target.begin(), '/');
  }
  if (!Request.Headers.isSendable()) {
    return fail<std::string>(HttpError::of(HttpError::HttpRequestDenied));
  }

  std::string Head = MethodName + " " + Target + " HTTP/1.1\r\n";
  Head += "Host: " + *Request.Authority + "\r\n";
  Head += "Connection: close\r\n";
  for (const auto &[Name, Value] : Request.Headers.Entries) {
    Head += Name + ": " + std::string(Value.begin(), Value.end()) + "\r\n";
  }
  if (!Length) {
    Head += "Transfer-Encoding: chunked\r\n";
  } else if (!Request.Headers.has("content-length") &&
             (*Length != 0 || MethodName == "POST" || MethodName == "PUT" ||
              MethodName == "PATCH")) {
    Head += "Content-Length: " + std::to_string(*Length) + "\r\n";
  }
  Head += "\r\n";
  return Head;
}

std::vector<uint8_t> encodeChunk(Span<const uint8_t> Data) {
  char Hex[32];
  const int Size = std::snprintf(Hex, sizeof(Hex), "%zx\r\n", Data.size());
  std::vector<uint8_t> Chunk(Hex, Hex + Size);
  Chunk.insert(Chunk.end(), Data.begin(), Data.end());
  Chunk.push_back('\r');
  Chunk.push_back('\n');
  return Chunk;
}

HttpResult<std::string> encodeLastChunk(const std::optional<Fields> &Trailers) {
  std::string Tail = "0\r\n";
  if (Trailers) {
    if (!Trailers->isSendable()) {
      return fail<std::string>(HttpError::of(HttpError::HttpRequestDenied));
    }
    for (const auto &[Name, Value] : Trailers->Entries) {
      Tail += Name + ": " + std::string(Value.begin(), Value.end()) + "\r\n";
    }
  }
  Tail += "\r\n";
  return Tail;
}

HttpResult<std::unique_ptr<IncomingResponse>>
decodeHttp11(std::string_view Head, bool HeadRequest) {
  // "HTTP/1.x SP status [SP reason]"
  std::string_view Line = Head.substr(0, Head.find("\r\n"));
  Head.remove_prefix(std::min(Head.size(), Line.size() + 2));
  if (Line.size() < 12 || Line.substr(0, 7) != "HTTP/1." ||
      !std::isdigit(static_cast<unsigned char>(Line[7])) || Line[8] != ' ' ||
      (Line.size() > 12 && Line[12] != ' ')) {
    return fail<std::unique_ptr<IncomingResponse>>(
        HttpError::of(HttpError::HttpProtocolError));
  }
  uint32_t Status = 0;
  for (size_t I = 9; I < 12; ++I) {
    if (!std::isdigit(static_cast<unsigned char>(Line[I]))) {
      return fail<std::unique_ptr<IncomingResponse>>(
          HttpError::of(HttpError::HttpProtocolError));
    }
    Status = Status * 10 + static_cast<uint32_t>(Line[I] - '0');
  }
  if (Status < 100) {
    return fail<std::unique_ptr<IncomingResponse>>(
        HttpError::of(HttpError::HttpProtocolError));
  }
  auto Response = std::make_unique<IncomingResponse>();
  Response->Status = static_cast<uint16_t>(Status);
  while (!Head.empty()) {
    Line = Head.substr(0, Head.find("\r\n"));
    Head.remove_prefix(std::min(Head.size(), Line.size() + 2));
    if (Line.empty()) {
      break;
    }
    if (!parseField(Line, Response->Headers)) {
      return fail<std::unique_ptr<IncomingResponse>>(
          HttpError::of(HttpError::HttpProtocolError));
    }
  }
  Response->Body = std::make_unique<IncomingBody>();
  IncomingBody &Body = *Response->Body;
  const bool NoBody = HeadRequest || (Status >= 100 && Status < 200) ||
                      Status == 204 || Status == 304;
  if (!NoBody) {
    if (auto Coding = Response->Headers.first("transfer-encoding")) {
      if (!Fields::isSameName(*Coding, "chunked")) {
        HttpError E = HttpError::of(HttpError::HttpResponseTransferCoding);
        E.Text = *Coding;
        return fail<std::unique_ptr<IncomingResponse>>(std::move(E));
      }
      Body.Status = IncomingBodyState::ChunkSize;
    } else {
      auto Length = Response->Headers.getContentLength();
      if (!Length) {
        return fail<std::unique_ptr<IncomingResponse>>(
            std::move(Length.error()));
      }
      if (!*Length) {
        Body.Status = IncomingBodyState::Close;
      } else if (**Length != 0) {
        Body.Status = IncomingBodyState::Length;
        Body.Remaining = **Length;
      }
    }
  }
  // What frames the message is the host's: the guest gets the rest.
  Response->Headers.removeForbidden();
  Response->Headers.Immutable = true;
  return HttpResult<std::unique_ptr<IncomingResponse>>(std::move(Response));
}

HttpResult<std::unique_ptr<IncomingRequest>>
decodeHttp11Request(std::string_view Head, bool &IsWaiting) {
  auto Refuse = [](HttpError::Kind Why) {
    return fail<std::unique_ptr<IncomingRequest>>(HttpError::of(Why));
  };
  // The request line: a method, a target and the version.
  std::string_view Line = Head.substr(0, Head.find("\r\n"));
  Head.remove_prefix(std::min(Head.size(), Line.size() + 2));
  const auto MethodEnd = Line.find(' ');
  const auto TargetEnd = Line.rfind(' ');
  if (MethodEnd == std::string_view::npos || TargetEnd == MethodEnd) {
    return Refuse(HttpError::HttpProtocolError);
  }
  const std::string_view MethodName = Line.substr(0, MethodEnd);
  std::string_view Target =
      Line.substr(MethodEnd + 1, TargetEnd - MethodEnd - 1);
  const std::string_view Version = Line.substr(TargetEnd + 1);
  if (!Fields::isValidName(MethodName) ||
      (Version != "HTTP/1.1" && Version != "HTTP/1.0")) {
    return Refuse(HttpError::HttpProtocolError);
  }
  auto Request = std::make_unique<IncomingRequest>();
  Request->M = Method::of(MethodName);
  while (!Head.empty()) {
    Line = Head.substr(0, Head.find("\r\n"));
    Head.remove_prefix(std::min(Head.size(), Line.size() + 2));
    if (Line.empty()) {
      break;
    }
    if (!parseField(Line, Request->Headers)) {
      return Refuse(HttpError::HttpProtocolError);
    }
  }
  // The target names a path, the whole of an `http` URI, or, for OPTIONS,
  // the server itself.
  std::optional<std::string> Authority;
  if (Target.size() >= 7 && toLowerCase(Target.substr(0, 7)) == "http://") {
    Target.remove_prefix(7);
    const auto PathStart = std::min(Target.find_first_of("/?"), Target.size());
    Authority = std::string(Target.substr(0, PathStart));
    Target.remove_prefix(PathStart);
    Request->PathWithQuery =
        (Target.empty() || Target.front() == '?' ? "/" : "") +
        std::string(Target);
  } else if (!Target.empty() &&
             (Target.front() == '/' ||
              (Target == "*" && Request->M.Case == Method::Options))) {
    Request->PathWithQuery = std::string(Target);
  } else {
    return Refuse(HttpError::HttpRequestUriInvalid);
  }
  if (!OutgoingRequest::isValidPathWithQuery(*Request->PathWithQuery)) {
    return Refuse(HttpError::HttpRequestUriInvalid);
  }
  // One host is named: by the target, else by the one `Host` field.
  const auto Hosts = Request->Headers.get("host");
  if (Hosts.size() > 1 || (Hosts.empty() && Version == "HTTP/1.1")) {
    return Refuse(HttpError::HttpRequestUriInvalid);
  }
  if (!Authority && !Hosts.empty()) {
    Authority = std::string(Hosts[0].begin(), Hosts[0].end());
  }
  if (Authority && !OutgoingRequest::isValidAuthority(*Authority)) {
    return Refuse(HttpError::HttpRequestUriInvalid);
  }
  Request->Authority = std::move(Authority);
  Scheme Http;
  Http.Case = Scheme::Http;
  Request->S = std::move(Http);
  Request->Body = std::make_unique<IncomingBody>();
  IncomingBody &Body = *Request->Body;
  if (auto Coding = Request->Headers.first("transfer-encoding")) {
    if (!Fields::isSameName(*Coding, "chunked")) {
      return Refuse(HttpError::HttpProtocolError);
    }
    Body.Status = IncomingBodyState::ChunkSize;
  } else {
    auto Length = Request->Headers.getContentLength();
    if (!Length) {
      return fail<std::unique_ptr<IncomingRequest>>(std::move(Length.error()));
    }
    if (*Length && **Length != 0) {
      Body.Status = IncomingBodyState::Length;
      Body.Remaining = **Length;
    }
  }
  const auto Expectation = Request->Headers.first("expect");
  IsWaiting = Expectation && Fields::isSameName(*Expectation, "100-continue") &&
              Body.Status != IncomingBodyState::Ended;
  // What frames the message is the host's: the guest gets the rest.
  Request->Headers.removeForbidden();
  Request->Headers.Immutable = true;
  return HttpResult<std::unique_ptr<IncomingRequest>>(std::move(Request));
}

std::string encodeHttp11Response(const OutgoingResponse &Response,
                                 std::optional<uint64_t> Length,
                                 bool IsChunked) {
  // The reason of the statuses a client is most likely to show.
  std::string_view Reason;
  switch (Response.Status) {
  case 200:
    Reason = "OK";
    break;
  case 201:
    Reason = "Created";
    break;
  case 204:
    Reason = "No Content";
    break;
  case 301:
    Reason = "Moved Permanently";
    break;
  case 302:
    Reason = "Found";
    break;
  case 304:
    Reason = "Not Modified";
    break;
  case 400:
    Reason = "Bad Request";
    break;
  case 401:
    Reason = "Unauthorized";
    break;
  case 403:
    Reason = "Forbidden";
    break;
  case 404:
    Reason = "Not Found";
    break;
  case 500:
    Reason = "Internal Server Error";
    break;
  case 503:
    Reason = "Service Unavailable";
    break;
  default:
    break;
  }
  std::string Head = "HTTP/1.1 " + std::to_string(Response.Status) + " ";
  Head += Reason;
  Head += "\r\n";
  for (const auto &[Name, Value] : Response.Headers.Entries) {
    Head += Name;
    Head += ": ";
    Head.append(Value.begin(), Value.end());
    Head += "\r\n";
  }
  if (IsChunked) {
    Head += "transfer-encoding: chunked\r\n";
  } else if (Length) {
    Head += "content-length: " + std::to_string(*Length) + "\r\n";
  }
  Head += "connection: close\r\n\r\n";
  return Head;
}

Expect<HttpResult<std::shared_ptr<WasiComponent::Connection>>>
sendHttp11(Runtime::Component::CallingFrame &Frame,
           const OutgoingRequest &Request, std::optional<uint64_t> Length,
           const RequestOptions &Options,
           const WasiComponent::NetworkPolicy *Policy) {
  using Result = HttpResult<std::shared_ptr<WasiComponent::Connection>>;
  std::string Host;
  uint16_t Port = 80;
  auto Head = encodeHttp11(Request, Length, Host, Port);
  if (!Head) {
    return Result(Unexpected<HttpError>(std::move(Head.error())));
  }
  if (Policy != nullptr && !Policy->allowsName(Host)) {
    return Result(
        Unexpected<HttpError>(HttpError::of(HttpError::HttpRequestDenied)));
  }
  // The time to connect covers the handshake of a TLS session too.
  const auto Until = getDeadline(Options.ConnectTimeout);
  EXPECTED_TRY(auto Node, connectTo(Frame, Host, Port, Until));
  if (!Node) {
    return Result(Unexpected<HttpError>(std::move(Node.error())));
  }
  auto Conn = std::make_shared<WasiComponent::Connection>(std::move(*Node));
  if (Request.S && Request.S->Case == Scheme::Https) {
    if (!Conn->startTls(Host)) {
      HttpError Name = HttpError::of(HttpError::DnsError);
      Name.Dns.Rcode = "invalid dns name";
      return Result(Unexpected<HttpError>(std::move(Name)));
    }
    EXPECTED_TRY(auto Shaken,
                 WasiComponent::connHandshake(Frame, *Conn, Until));
    if (!Shaken) {
      return Result(Unexpected<HttpError>(
          getTlsError(Shaken.error(), Conn->getTlsFailure())));
    }
  }
  EXPECTED_TRY(
      auto Sent,
      WasiComponent::connSend(
          Frame, *Conn,
          Span<const uint8_t>(reinterpret_cast<const uint8_t *>(Head->data()),
                              Head->size())));
  if (!Sent) {
    return Result(
        Unexpected<HttpError>(HttpError::of(HttpError::ConnectionTerminated)));
  }
  return Result(std::move(Conn));
}

Expect<HttpResult<std::unique_ptr<IncomingResponse>>>
receiveHttp11(Runtime::Component::CallingFrame &Frame,
              std::shared_ptr<WasiComponent::Connection> Conn, bool HeadRequest,
              const RequestOptions &Options) {
  const auto FirstByte = getDeadline(Options.FirstByteTimeout);
  std::string Head;
  std::vector<uint8_t> Buffer(16384);
  while (true) {
    // The head ends at the first empty line.
    auto End = Head.find("\r\n\r\n");
    while (End == std::string::npos) {
      if (Head.size() > MaxSectionSize) {
        return fail<std::unique_ptr<IncomingResponse>>(
            HttpError::of(HttpError::HttpResponseHeaderSectionSize));
      }
      EXPECTED_TRY(auto Read,
                   WasiComponent::connRecv(Frame, *Conn, Buffer, FirstByte));
      if (!Read) {
        return fail<std::unique_ptr<IncomingResponse>>(
            getTransferError(Read.error()));
      }
      if (*Read == 0) {
        return fail<std::unique_ptr<IncomingResponse>>(
            HttpError::of(HttpError::HttpResponseIncomplete));
      }
      const size_t From = Head.size() < 3 ? 0 : Head.size() - 3;
      Head.append(reinterpret_cast<const char *>(Buffer.data()), *Read);
      End = Head.find("\r\n\r\n", From);
    }
    auto Response =
        decodeHttp11(std::string_view(Head).substr(0, End + 4), HeadRequest);
    if (!Response) {
      return Response;
    }
    Head.erase(0, End + 4);
    const uint16_t Status = (*Response)->Status;
    if (Status == 101) {
      return fail<std::unique_ptr<IncomingResponse>>(
          HttpError::of(HttpError::HttpUpgradeFailed));
    }
    // An interim response precedes the one the request gets.
    if (Status < 200) {
      continue;
    }
    IncomingBody &Body = *(*Response)->Body;
    Body.BetweenBytes = std::chrono::duration_cast<std::chrono::nanoseconds>(
        getDeadline(Options.BetweenBytesTimeout) -
        std::chrono::steady_clock::now());
    Body.Deadline = std::chrono::steady_clock::now() + Body.BetweenBytes;
    Body.decode(Span<const uint8_t>(
        reinterpret_cast<const uint8_t *>(Head.data()), Head.size()));
    if (Body.Status != IncomingBodyState::Ended && !Body.Failure) {
      Body.Conn = std::move(Conn);
    }
    return Response;
  }
}

Expect<void> HttpHost::runExchange(Runtime::Component::CallingFrame &Frame,
                                   uint64_t Rep) {
  FutureIncomingResponse *Future = FutureResponses.get(Rep);
  if (Future == nullptr) {
    return {};
  }
  // The future may be dropped while the exchange parks, and its body with it.
  const OutgoingRequest Request = Future->Request;
  const RequestOptions Timeouts = Future->Options;
  const uint64_t BodyRep = Request.BodyRep;
  auto SetResult =
      [this, Rep, BodyRep](HttpResult<std::unique_ptr<IncomingResponse>> Res) {
        if (OutgoingBody *Body = OutgoingBodies.get(BodyRep)) {
          Body->Closed = true;
          Body->Data.clear();
        }
        if (FutureIncomingResponse *Waiting = FutureResponses.get(Rep)) {
          Waiting->Result = std::move(Res);
        }
      };

  // A body with a known length goes out as it is, another one in chunks.
  auto Declared = Request.Headers.getContentLength();
  if (!Declared) {
    SetResult(
        fail<std::unique_ptr<IncomingResponse>>(std::move(Declared.error())));
    return {};
  }
  std::optional<uint64_t> Length = *Declared;
  if (const OutgoingBody *Body = OutgoingBodies.get(BodyRep); !Body) {
    Length = Length.value_or(0);
  } else if (!Length && Body->Finished && !Body->Trailers) {
    Length = Body->Written;
  }
  EXPECTED_TRY(auto Conn, sendHttp11(Frame, Request, Length, Timeouts, Policy));
  if (Frame.isCancelled()) {
    return {};
  }
  if (!Conn) {
    SetResult(fail<std::unique_ptr<IncomingResponse>>(std::move(Conn.error())));
    return {};
  }

  // The body goes out as the guest writes it.
  bool Sending = true;
  while (Sending && OutgoingBodies.get(BodyRep) != nullptr) {
    EXPECTED_TRY(Frame.waitUntil([this, BodyRep]() {
      const OutgoingBody *Body = OutgoingBodies.get(BodyRep);
      return Body == nullptr || !Body->Data.empty() || Body->Finished ||
             Body->Dropped;
    }));
    if (Frame.isCancelled()) {
      return {};
    }
    OutgoingBody *Body = OutgoingBodies.get(BodyRep);
    if (Body == nullptr) {
      return {};
    }
    std::vector<uint8_t> Piece;
    if (!Body->Data.empty()) {
      Piece.swap(Body->Data);
      if (!Length) {
        Piece = encodeChunk(Piece);
      }
    } else if (Body->Finished) {
      Sending = false;
      if (Length) {
        if (Body->Trailers) {
          SetResult(fail<std::unique_ptr<IncomingResponse>>(
              HttpError::of(HttpError::HttpProtocolError)));
          return {};
        }
        break;
      }
      auto Last = encodeLastChunk(Body->Trailers);
      if (!Last) {
        SetResult(
            fail<std::unique_ptr<IncomingResponse>>(std::move(Last.error())));
        return {};
      }
      Piece.assign(Last->begin(), Last->end());
    } else {
      // Dropped before it was finished: the body is not whole.
      SetResult(fail<std::unique_ptr<IncomingResponse>>(
          HttpError::internal("the request body was dropped")));
      return {};
    }
    EXPECTED_TRY(auto Sent, WasiComponent::connSend(Frame, **Conn, Piece));
    if (Frame.isCancelled()) {
      return {};
    }
    // A server may answer and stop reading: its response is read below.
    if (!Sent) {
      break;
    }
  }
  if (FutureResponses.get(Rep) == nullptr) {
    return {};
  }
  EXPECTED_TRY(auto Reply, receiveHttp11(Frame, std::move(*Conn),
                                         Request.M.text() == "HEAD", Timeouts));
  if (!Frame.isCancelled()) {
    SetResult(std::move(Reply));
  }
  return {};
}

Expect<void> HttpHost::runTrailers(Runtime::Component::CallingFrame &Frame,
                                   uint64_t Rep) {
  while (true) {
    // The future may be dropped while the task parks.
    FutureTrailers *Future = Trailers.get(Rep);
    if (Future == nullptr || !Future->Body) {
      return {};
    }
    IncomingBody &Body = *Future->Body;
    if (Body.receive()) {
      if (!Body.Conn) {
        return {};
      }
      // Nobody reads these bytes any more.
      Body.Offset = Body.Data.size();
      continue;
    }
    const std::shared_ptr<WasiComponent::Connection> Conn = Body.Conn;
    EXPECTED_TRY(WasiComponent::connWait(Frame, *Conn, Body.Deadline));
    if (Frame.isCancelled()) {
      return {};
    }
  }
}

HttpHost::ResponseWait HttpHost::sendResponse(uint64_t Rep) noexcept {
  using Stage = ResponseOutparam::Stage;
  ResponseOutparam *P = Outparams.get(Rep);
  if (P == nullptr || !P->Conn || !P->Response || !*P->Response ||
      P->At == Stage::Failed) {
    return ResponseWait::None;
  }
  const OutgoingResponse &R = **P->Response;
  OutgoingBody *Body = OutgoingBodies.get(R.BodyRep);
  const bool IsBare =
      P->IsHead || R.Status < 200 || R.Status == 204 || R.Status == 304;
  while (true) {
    // What the connection did not take yet goes first.
    size_t Done = 0;
    while (Done < P->Outbox.size()) {
      auto Sent = P->Conn->send(Span<const uint8_t>(P->Outbox).subspan(Done));
      if (!Sent && WasiComponent::isPending(Sent.error())) {
        P->Outbox.erase(P->Outbox.begin(),
                        P->Outbox.begin() + static_cast<std::ptrdiff_t>(Done));
        return ResponseWait::Socket;
      }
      if (!Sent || *Sent == 0) {
        P->At = Stage::Failed;
        return ResponseWait::None;
      }
      Done += *Sent;
    }
    P->Outbox.clear();
    switch (P->At) {
    case Stage::Head: {
      // A body that is whole has a length; another goes out in chunks.
      const bool IsDeclared = Body != nullptr && Body->Length.has_value();
      const bool IsWhole =
          Body == nullptr || (Body->Finished && !Body->Trailers);
      P->IsChunked = !IsBare && !IsDeclared && !IsWhole;
      std::optional<uint64_t> Length;
      if (!IsBare && !IsDeclared && IsWhole) {
        Length = Body != nullptr ? Body->Written : 0;
      }
      const std::string Head = encodeHttp11Response(R, Length, P->IsChunked);
      P->Outbox.assign(Head.begin(), Head.end());
      P->At = Stage::Body;
      break;
    }
    case Stage::Body:
      if (Body == nullptr) {
        P->At = Stage::Done;
      } else if (!Body->Data.empty()) {
        std::vector<uint8_t> Piece;
        Piece.swap(Body->Data);
        if (!IsBare) {
          P->Outbox = P->IsChunked ? encodeChunk(Piece) : std::move(Piece);
        }
      } else if (Body->Finished) {
        if (P->IsChunked) {
          if (auto Last = encodeLastChunk(Body->Trailers)) {
            P->Outbox.assign(Last->begin(), Last->end());
          } else {
            P->At = Stage::Failed;
            break;
          }
        }
        P->At = Stage::End;
      } else if (Body->Dropped) {
        // A body that was let go before its end is not whole.
        P->At = Stage::Failed;
      } else {
        return ResponseWait::Guest;
      }
      break;
    case Stage::End:
      P->At = Stage::Done;
      break;
    case Stage::Done:
    case Stage::Failed:
      return ResponseWait::None;
    }
  }
}

Expect<void> HttpHost::runResponse(Runtime::Component::CallingFrame &Frame,
                                   uint64_t Rep) {
  while (true) {
    switch (sendResponse(Rep)) {
    case ResponseWait::None:
      return {};
    case ResponseWait::Socket: {
      const std::shared_ptr<WasiComponent::Connection> Conn =
          Outparams.get(Rep)->Conn;
      const auto Until = std::chrono::steady_clock::now() + ResponseStall;
      EXPECTED_TRY(WasiComponent::connWait(Frame, *Conn, Until));
      if (std::chrono::steady_clock::now() >= Until) {
        failResponse(Rep);
        return {};
      }
      break;
    }
    case ResponseWait::Guest:
      EXPECTED_TRY(Frame.waitUntil([this, Rep]() {
        const ResponseOutparam *P = Outparams.get(Rep);
        if (P == nullptr || !P->Response || !*P->Response) {
          return true;
        }
        const OutgoingBody *Body = OutgoingBodies.get((**P->Response).BodyRep);
        return Body == nullptr || !Body->Data.empty() || Body->Finished ||
               Body->Dropped;
      }));
      break;
    }
    if (Frame.isCancelled()) {
      return {};
    }
  }
}

void HttpHost::failResponse(uint64_t Rep) noexcept {
  ResponseOutparam *P = Outparams.get(Rep);
  if (P == nullptr) {
    return;
  }
  P->At = ResponseOutparam::Stage::Failed;
  // The handler learns from its stream that nobody takes the body.
  if (P->Response && *P->Response) {
    if (OutgoingBody *Body = OutgoingBodies.get((**P->Response).BodyRep)) {
      Body->Closed = true;
    }
  }
}

bool HttpHost::finishResponse(uint64_t Rep) noexcept {
  while (true) {
    const auto Wait = sendResponse(Rep);
    const ResponseOutparam *P = Outparams.get(Rep);
    if (P == nullptr || !P->Conn) {
      return false;
    }
    if (Wait == ResponseWait::Socket) {
      auto Handle = P->Conn->getNode().getNativeHandler();
      if (!Handle) {
        return false;
      }
      const auto Until = std::chrono::steady_clock::now() + ResponseStall;
      std::array<PollEntry, 1> Entry{PollEntry{*Handle, true, false}};
      WasmEdge::Poll::wait(Entry, Until);
      if (std::chrono::steady_clock::now() >= Until) {
        failResponse(Rep);
        return false;
      }
      continue;
    }
    // A handler that returned writes no more.
    return P->At == ResponseOutparam::Stage::Done;
  }
}

void HttpHost::removeOutgoingRequest(uint64_t Rep) noexcept {
  if (auto Request = OutgoingRequests.remove(Rep)) {
    OutgoingBodies.remove(Request->BodyRep);
  }
}

void HttpHost::removeOutgoingResponse(uint64_t Rep) noexcept {
  if (auto Response = OutgoingResponses.remove(Rep)) {
    OutgoingBodies.remove(Response->BodyRep);
  }
}

void HttpHost::removeFutureResponse(uint64_t Rep) noexcept {
  if (auto Future = FutureResponses.remove(Rep)) {
    OutgoingBodies.remove(Future->Request.BodyRep);
  }
}

Expect<Runtime::Component::Own<Fields>>
FieldsNew::body(Runtime::Component::CallingFrame &) {
  return Runtime::Component::Own<Fields>{
      Http.FieldsTable.add(std::make_unique<Fields>())};
}

Expect<Expected<Runtime::Component::Own<Fields>, HeaderError>>
FieldsFromList::body(Runtime::Component::CallingFrame &,
                     std::vector<FieldEntry> Entries) {
  auto F = std::make_unique<Fields>();
  for (auto &[Name, Value] : Entries) {
    if (!Fields::isValidName(Name) || !Fields::isValidValue(Value)) {
      return Expected<Runtime::Component::Own<Fields>, HeaderError>(
          Unexpected<HeaderError>(HeaderError::InvalidSyntax));
    }
    if (Fields::isForbiddenName(Name)) {
      return Expected<Runtime::Component::Own<Fields>, HeaderError>(
          Unexpected<HeaderError>(HeaderError::Forbidden));
    }
    F->Entries.emplace_back(std::move(Name), std::move(Value));
  }
  return Expected<Runtime::Component::Own<Fields>, HeaderError>(
      Runtime::Component::Own<Fields>{Http.FieldsTable.add(std::move(F))});
}

Expect<std::vector<std::vector<uint8_t>>>
FieldsGet::body(Runtime::Component::CallingFrame &, FieldsBorrow Self,
                std::string Name) {
  auto F = Http.FieldsTable.get(Self.Rep);
  if (!F) {
    return std::vector<std::vector<uint8_t>>{};
  }
  return F->get(Name);
}

Expect<bool> FieldsHas::body(Runtime::Component::CallingFrame &,
                             FieldsBorrow Self, std::string Name) {
  auto F = Http.FieldsTable.get(Self.Rep);
  return F && F->has(Name);
}

Expect<HeaderStatus> FieldsSet::body(Runtime::Component::CallingFrame &,
                                     FieldsBorrow Self, std::string Name,
                                     std::vector<std::vector<uint8_t>> Values) {
  auto F = Http.FieldsTable.get(Self.Rep);
  if (!F || F->Immutable) {
    return headerFail(HeaderError::Immutable);
  }
  if (!Fields::isValidName(Name)) {
    return headerFail(HeaderError::InvalidSyntax);
  }
  for (const auto &V : Values) {
    if (!Fields::isValidValue(V)) {
      return headerFail(HeaderError::InvalidSyntax);
    }
  }
  if (Fields::isForbiddenName(Name)) {
    return headerFail(HeaderError::Forbidden);
  }
  F->Entries.erase(std::remove_if(F->Entries.begin(), F->Entries.end(),
                                  [&Name](const auto &E) {
                                    return Fields::isSameName(E.first, Name);
                                  }),
                   F->Entries.end());
  for (auto &V : Values) {
    F->Entries.emplace_back(Name, std::move(V));
  }
  return HeaderStatus(Runtime::Component::WitUnit{});
}

Expect<HeaderStatus> FieldsDelete::body(Runtime::Component::CallingFrame &,
                                        FieldsBorrow Self, std::string Name) {
  auto F = Http.FieldsTable.get(Self.Rep);
  if (!F || F->Immutable) {
    return headerFail(HeaderError::Immutable);
  }
  if (!Fields::isValidName(Name)) {
    return headerFail(HeaderError::InvalidSyntax);
  }
  if (Fields::isForbiddenName(Name)) {
    return headerFail(HeaderError::Forbidden);
  }
  F->Entries.erase(std::remove_if(F->Entries.begin(), F->Entries.end(),
                                  [&Name](const auto &E) {
                                    return Fields::isSameName(E.first, Name);
                                  }),
                   F->Entries.end());
  return HeaderStatus(Runtime::Component::WitUnit{});
}

Expect<HeaderStatus> FieldsAppend::body(Runtime::Component::CallingFrame &,
                                        FieldsBorrow Self, std::string Name,
                                        std::vector<uint8_t> Value) {
  auto F = Http.FieldsTable.get(Self.Rep);
  if (!F || F->Immutable) {
    return headerFail(HeaderError::Immutable);
  }
  if (!Fields::isValidName(Name) || !Fields::isValidValue(Value)) {
    return headerFail(HeaderError::InvalidSyntax);
  }
  if (Fields::isForbiddenName(Name)) {
    return headerFail(HeaderError::Forbidden);
  }
  F->Entries.emplace_back(std::move(Name), std::move(Value));
  return HeaderStatus(Runtime::Component::WitUnit{});
}

Expect<std::vector<FieldEntry>>
FieldsEntries::body(Runtime::Component::CallingFrame &, FieldsBorrow Self) {
  std::vector<FieldEntry> Out;
  if (auto F = Http.FieldsTable.get(Self.Rep)) {
    for (const auto &[Name, Value] : F->Entries) {
      Out.emplace_back(Name, Value);
    }
  }
  return Out;
}

Expect<Runtime::Component::Own<Fields>>
FieldsClone::body(Runtime::Component::CallingFrame &, FieldsBorrow Self) {
  auto Copy = std::make_unique<Fields>();
  if (auto F = Http.FieldsTable.get(Self.Rep)) {
    Copy->Entries = F->Entries;
  }
  return Runtime::Component::Own<Fields>{Http.FieldsTable.add(std::move(Copy))};
}

Expect<Method> IncomingRequestMethod::body(Runtime::Component::CallingFrame &,
                                           IncomingRequestBorrow Self) {
  auto R = Http.IncomingRequests.get(Self.Rep);
  return R ? R->M : Method{};
}

Expect<std::optional<std::string>>
IncomingRequestText::body(Runtime::Component::CallingFrame &,
                          IncomingRequestBorrow Self) {
  auto R = Http.IncomingRequests.get(Self.Rep);
  if (!R) {
    return std::optional<std::string>{};
  }
  return Authority ? R->Authority : R->PathWithQuery;
}

Expect<std::optional<Scheme>>
IncomingRequestScheme::body(Runtime::Component::CallingFrame &,
                            IncomingRequestBorrow Self) {
  auto R = Http.IncomingRequests.get(Self.Rep);
  return R ? R->S : std::optional<Scheme>{};
}

Expect<Runtime::Component::Own<Fields>>
IncomingRequestHeaders::body(Runtime::Component::CallingFrame &,
                             IncomingRequestBorrow Self) {
  auto R = Http.IncomingRequests.get(Self.Rep);
  return Runtime::Component::Own<Fields>{
      Http.FieldsTable.add(Fields::immutableCopy(R ? &R->Headers : nullptr))};
}

Expect<Expected<Runtime::Component::Own<IncomingBody>,
                Runtime::Component::WitUnit>>
IncomingRequestConsume::body(Runtime::Component::CallingFrame &,
                             IncomingRequestBorrow Self) {
  auto R = Http.IncomingRequests.get(Self.Rep);
  if (!R || !R->Body) {
    return WasiComponent::failUnit<Runtime::Component::Own<IncomingBody>>();
  }
  return Expected<Runtime::Component::Own<IncomingBody>,
                  Runtime::Component::WitUnit>(
      Runtime::Component::Own<IncomingBody>{
          Http.IncomingBodies.add(std::move(R->Body))});
}

Expect<Runtime::Component::Own<OutgoingRequest>>
OutgoingRequestNew::body(Runtime::Component::CallingFrame &,
                         Runtime::Component::Own<Fields> Headers) {
  auto R = std::make_unique<OutgoingRequest>();
  if (auto Taken = Http.FieldsTable.remove(Headers.Rep)) {
    R->Headers = std::move(*Taken);
  }
  R->Headers.Immutable = true;
  return Runtime::Component::Own<OutgoingRequest>{
      Http.OutgoingRequests.add(std::move(R))};
}

Expect<Expected<Runtime::Component::Own<OutgoingBody>,
                Runtime::Component::WitUnit>>
OutgoingRequestBody::body(Runtime::Component::CallingFrame &,
                          OutgoingRequestBorrow Self) {
  auto R = Http.OutgoingRequests.get(Self.Rep);
  if (!R || R->BodyRep != 0) {
    return WasiComponent::failUnit<Runtime::Component::Own<OutgoingBody>>();
  }
  auto Body = std::make_unique<OutgoingBody>();
  if (auto Length = R->Headers.getContentLength()) {
    Body->Length = *Length;
  }
  R->BodyRep = Http.OutgoingBodies.add(std::move(Body));
  return Expected<Runtime::Component::Own<OutgoingBody>,
                  Runtime::Component::WitUnit>(
      Runtime::Component::Own<OutgoingBody>{R->BodyRep});
}

Expect<Method> OutgoingRequestMethod::body(Runtime::Component::CallingFrame &,
                                           OutgoingRequestBorrow Self) {
  auto R = Http.OutgoingRequests.get(Self.Rep);
  return R ? R->M : Method{};
}

Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
OutgoingRequestSetMethod::body(Runtime::Component::CallingFrame &,
                               OutgoingRequestBorrow Self, Method M) {
  auto R = Http.OutgoingRequests.get(Self.Rep);
  if (!R || (M.Case == Method::Other && !Fields::isValidName(M.Name))) {
    return WasiComponent::failUnit<Runtime::Component::WitUnit>();
  }
  R->M = std::move(M);
  return Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>(
      Runtime::Component::WitUnit{});
}

Expect<std::optional<std::string>>
OutgoingRequestText::body(Runtime::Component::CallingFrame &,
                          OutgoingRequestBorrow Self) {
  auto R = Http.OutgoingRequests.get(Self.Rep);
  if (!R) {
    return std::optional<std::string>{};
  }
  return Authority ? R->Authority : R->PathWithQuery;
}

Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
OutgoingRequestSetPathWithQuery::body(
    Runtime::Component::CallingFrame &, OutgoingRequestBorrow Self,
    std::optional<std::string> PathWithQuery) {
  auto R = Http.OutgoingRequests.get(Self.Rep);
  if (!R) {
    return WasiComponent::failUnit<Runtime::Component::WitUnit>();
  }
  if (PathWithQuery && !OutgoingRequest::isValidPathWithQuery(*PathWithQuery)) {
    return WasiComponent::failUnit<Runtime::Component::WitUnit>();
  }
  R->PathWithQuery = std::move(PathWithQuery);
  return Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>(
      Runtime::Component::WitUnit{});
}

Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
OutgoingRequestSetAuthority::body(Runtime::Component::CallingFrame &,
                                  OutgoingRequestBorrow Self,
                                  std::optional<std::string> Authority) {
  auto R = Http.OutgoingRequests.get(Self.Rep);
  if (!R) {
    return WasiComponent::failUnit<Runtime::Component::WitUnit>();
  }
  if (Authority && !OutgoingRequest::isValidAuthority(*Authority)) {
    return WasiComponent::failUnit<Runtime::Component::WitUnit>();
  }
  R->Authority = std::move(Authority);
  return Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>(
      Runtime::Component::WitUnit{});
}

Expect<std::optional<Scheme>>
OutgoingRequestScheme::body(Runtime::Component::CallingFrame &,
                            OutgoingRequestBorrow Self) {
  auto R = Http.OutgoingRequests.get(Self.Rep);
  return R ? R->S : std::optional<Scheme>{};
}

Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
OutgoingRequestSetScheme::body(Runtime::Component::CallingFrame &,
                               OutgoingRequestBorrow Self,
                               std::optional<Scheme> S) {
  auto R = Http.OutgoingRequests.get(Self.Rep);
  if (!R) {
    return WasiComponent::failUnit<Runtime::Component::WitUnit>();
  }
  if (S && S->Case == Scheme::Other && !Scheme::isValidName(S->Name)) {
    return WasiComponent::failUnit<Runtime::Component::WitUnit>();
  }
  R->S = std::move(S);
  return Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>(
      Runtime::Component::WitUnit{});
}

Expect<Runtime::Component::Own<Fields>>
OutgoingRequestHeaders::body(Runtime::Component::CallingFrame &,
                             OutgoingRequestBorrow Self) {
  auto R = Http.OutgoingRequests.get(Self.Rep);
  return Runtime::Component::Own<Fields>{
      Http.FieldsTable.add(Fields::immutableCopy(R ? &R->Headers : nullptr))};
}

Expect<Runtime::Component::Own<RequestOptions>>
RequestOptionsNew::body(Runtime::Component::CallingFrame &) {
  return Runtime::Component::Own<RequestOptions>{
      Http.Options.add(std::make_unique<RequestOptions>())};
}

Expect<std::optional<uint64_t>>
RequestOptionsGet::body(Runtime::Component::CallingFrame &,
                        OptionsBorrow Self) {
  auto O = Http.Options.get(Self.Rep);
  if (!O) {
    return std::optional<uint64_t>{};
  }
  switch (W) {
  case Which::Connect:
    return O->ConnectTimeout;
  case Which::FirstByte:
    return O->FirstByteTimeout;
  case Which::BetweenBytes:
    return O->BetweenBytesTimeout;
  }
  return std::optional<uint64_t>{};
}

Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
RequestOptionsSet::body(Runtime::Component::CallingFrame &, OptionsBorrow Self,
                        std::optional<uint64_t> Duration) {
  auto O = Http.Options.get(Self.Rep);
  if (!O) {
    return WasiComponent::failUnit<Runtime::Component::WitUnit>();
  }
  switch (W) {
  case Which::Connect:
    O->ConnectTimeout = Duration;
    break;
  case Which::FirstByte:
    O->FirstByteTimeout = Duration;
    break;
  case Which::BetweenBytes:
    O->BetweenBytesTimeout = Duration;
    break;
  }
  return Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>(
      Runtime::Component::WitUnit{});
}

Expect<void> ResponseOutparamSet::body(
    Runtime::Component::CallingFrame &Frame,
    Runtime::Component::Own<ResponseOutparam> Param,
    HttpResult<Runtime::Component::Own<OutgoingResponse>> Response) {
  auto P = Http.Outparams.get(Param.Rep);
  if (P) {
    if (Response) {
      if (auto R = Http.OutgoingResponses.remove(Response->Rep)) {
        P->Response = HttpResult<OutgoingResponse>(std::move(*R));
      } else {
        P->Response =
            fail<OutgoingResponse>(HttpError::internal("no response"));
      }
    } else {
      P->Response = fail<OutgoingResponse>(std::move(Response.error()));
    }
    // A server sends the response while the handler writes its body.
    if (P->Conn && *P->Response) {
      Frame.spawn([&Host = Http,
                   Rep = Param.Rep](Runtime::Component::CallingFrame &Spawned) {
        return Host.runResponse(Spawned, Rep);
      });
    }
  }
  return {};
}

Expect<uint16_t>
IncomingResponseStatus::body(Runtime::Component::CallingFrame &,
                             IncomingResponseBorrow Self) {
  auto R = Http.IncomingResponses.get(Self.Rep);
  return R ? R->Status : uint16_t(0);
}

Expect<Runtime::Component::Own<Fields>>
IncomingResponseHeaders::body(Runtime::Component::CallingFrame &,
                              IncomingResponseBorrow Self) {
  auto R = Http.IncomingResponses.get(Self.Rep);
  return Runtime::Component::Own<Fields>{
      Http.FieldsTable.add(Fields::immutableCopy(R ? &R->Headers : nullptr))};
}

Expect<Expected<Runtime::Component::Own<IncomingBody>,
                Runtime::Component::WitUnit>>
IncomingResponseConsume::body(Runtime::Component::CallingFrame &,
                              IncomingResponseBorrow Self) {
  auto R = Http.IncomingResponses.get(Self.Rep);
  if (!R || !R->Body) {
    return WasiComponent::failUnit<Runtime::Component::Own<IncomingBody>>();
  }
  return Expected<Runtime::Component::Own<IncomingBody>,
                  Runtime::Component::WitUnit>(
      Runtime::Component::Own<IncomingBody>{
          Http.IncomingBodies.add(std::move(R->Body))});
}

Expect<
    Expected<Runtime::Component::Own<InputStream>, Runtime::Component::WitUnit>>
IncomingBodyStream::body(Runtime::Component::CallingFrame &,
                         IncomingBodyBorrow Self) {
  auto B = Http.IncomingBodies.get(Self.Rep);
  if (!B || B->StreamRep != 0) {
    return WasiComponent::failUnit<Runtime::Component::Own<InputStream>>();
  }
  B->StreamRep =
      Http.Io.inputs().add(std::make_unique<BodyInputStream>(Http, Self.Rep));
  return Expected<Runtime::Component::Own<InputStream>,
                  Runtime::Component::WitUnit>(
      Runtime::Component::Own<InputStream>{B->StreamRep});
}

Expect<Runtime::Component::Own<FutureTrailers>>
IncomingBodyFinish::body(Runtime::Component::CallingFrame &Frame,
                         Runtime::Component::Own<IncomingBody> This) {
  // The stream of the body must be gone before the body is.
  if (const IncomingBody *Body = Http.IncomingBodies.get(This.Rep);
      Body && Http.Io.inputs().get(Body->StreamRep) != nullptr) {
    return Unexpect(ErrCode::Value::HostFuncError);
  }
  auto F = std::make_unique<FutureTrailers>();
  F->Body = Http.IncomingBodies.remove(This.Rep);
  const bool Arriving = F->Body && F->Body->Conn;
  const uint64_t Rep = Http.Trailers.add(std::move(F));
  // The trailers follow the bytes nobody read.
  if (Arriving) {
    Frame.spawn([&Host = Http, Rep](Runtime::Component::CallingFrame &Spawned) {
      return Host.runTrailers(Spawned, Rep);
    });
  }
  return Runtime::Component::Own<FutureTrailers>{Rep};
}

Expect<Runtime::Component::Own<PollSource>>
FutureTrailersSubscribe::body(Runtime::Component::CallingFrame &,
                              TrailersBorrow Self) {
  return Runtime::Component::Own<PollSource>{Http.Io.pollables().add(
      std::make_unique<FutureTrailersSource>(Http, Self.Rep))};
}

Expect<FutureTrailersGet::Result>
FutureTrailersGet::body(Runtime::Component::CallingFrame &,
                        TrailersBorrow Self) {
  auto F = Http.Trailers.get(Self.Rep);
  if (!F) {
    return Result{};
  }
  if (F->Taken) {
    return Result{
        Expected<HttpResult<std::optional<Runtime::Component::Own<Fields>>>,
                 Runtime::Component::WitUnit>(
            Unexpected<Runtime::Component::WitUnit>(
                Runtime::Component::WitUnit{}))};
  }
  if (F->Body && F->Body->Conn) {
    return Result{};
  }
  F->Taken = true;
  if (F->Body && F->Body->Failure) {
    return Result{
        Expected<HttpResult<std::optional<Runtime::Component::Own<Fields>>>,
                 Runtime::Component::WitUnit>(
            HttpResult<std::optional<Runtime::Component::Own<Fields>>>(
                Unexpected<HttpError>(*F->Body->Failure)))};
  }
  std::optional<Runtime::Component::Own<Fields>> Trailers;
  if (F->Body && F->Body->Trailers) {
    Trailers = Runtime::Component::Own<Fields>{Http.FieldsTable.add(
        std::make_unique<Fields>(std::move(*F->Body->Trailers)))};
    F->Body->Trailers.reset();
  }
  return Result{
      Expected<HttpResult<std::optional<Runtime::Component::Own<Fields>>>,
               Runtime::Component::WitUnit>(
          HttpResult<std::optional<Runtime::Component::Own<Fields>>>(
              std::move(Trailers)))};
}

Expect<Runtime::Component::Own<OutgoingResponse>>
OutgoingResponseNew::body(Runtime::Component::CallingFrame &,
                          Runtime::Component::Own<Fields> Headers) {
  auto R = std::make_unique<OutgoingResponse>();
  if (auto Taken = Http.FieldsTable.remove(Headers.Rep)) {
    R->Headers = std::move(*Taken);
  }
  R->Headers.Immutable = true;
  return Runtime::Component::Own<OutgoingResponse>{
      Http.OutgoingResponses.add(std::move(R))};
}

Expect<uint16_t>
OutgoingResponseStatus::body(Runtime::Component::CallingFrame &,
                             OutgoingResponseBorrow Self) {
  auto R = Http.OutgoingResponses.get(Self.Rep);
  return R ? R->Status : uint16_t(0);
}

Expect<Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>>
OutgoingResponseSetStatus::body(Runtime::Component::CallingFrame &,
                                OutgoingResponseBorrow Self, uint16_t Status) {
  auto R = Http.OutgoingResponses.get(Self.Rep);
  if (!R || Status < 100 || Status > 599) {
    return WasiComponent::failUnit<Runtime::Component::WitUnit>();
  }
  R->Status = Status;
  return Expected<Runtime::Component::WitUnit, Runtime::Component::WitUnit>(
      Runtime::Component::WitUnit{});
}

Expect<Runtime::Component::Own<Fields>>
OutgoingResponseHeaders::body(Runtime::Component::CallingFrame &,
                              OutgoingResponseBorrow Self) {
  auto R = Http.OutgoingResponses.get(Self.Rep);
  return Runtime::Component::Own<Fields>{
      Http.FieldsTable.add(Fields::immutableCopy(R ? &R->Headers : nullptr))};
}

Expect<Expected<Runtime::Component::Own<OutgoingBody>,
                Runtime::Component::WitUnit>>
OutgoingResponseBody::body(Runtime::Component::CallingFrame &,
                           OutgoingResponseBorrow Self) {
  auto R = Http.OutgoingResponses.get(Self.Rep);
  if (!R || R->BodyRep != 0) {
    return WasiComponent::failUnit<Runtime::Component::Own<OutgoingBody>>();
  }
  auto Body = std::make_unique<OutgoingBody>();
  Body->OfResponse = true;
  if (auto Length = R->Headers.getContentLength()) {
    Body->Length = *Length;
  }
  R->BodyRep = Http.OutgoingBodies.add(std::move(Body));
  return Expected<Runtime::Component::Own<OutgoingBody>,
                  Runtime::Component::WitUnit>(
      Runtime::Component::Own<OutgoingBody>{R->BodyRep});
}

Expect<Expected<Runtime::Component::Own<OutputStream>,
                Runtime::Component::WitUnit>>
OutgoingBodyWrite::body(Runtime::Component::CallingFrame &,
                        OutgoingBodyBorrow Self) {
  auto B = Http.OutgoingBodies.get(Self.Rep);
  if (!B || B->StreamRep != 0 || B->Finished) {
    return WasiComponent::failUnit<Runtime::Component::Own<OutputStream>>();
  }
  B->StreamRep =
      Http.Io.outputs().add(std::make_unique<BodyOutputStream>(Http, Self.Rep));
  return Expected<Runtime::Component::Own<OutputStream>,
                  Runtime::Component::WitUnit>(
      Runtime::Component::Own<OutputStream>{B->StreamRep});
}

Expect<HttpStatus> OutgoingBodyFinish::body(
    Runtime::Component::CallingFrame &,
    Runtime::Component::Own<OutgoingBody> This,
    std::optional<Runtime::Component::Own<Fields>> Trailers) {
  auto B = Http.OutgoingBodies.get(This.Rep);
  std::optional<Fields> T;
  if (Trailers) {
    if (auto Taken = Http.FieldsTable.remove(Trailers->Rep)) {
      T = std::move(*Taken);
      T->Immutable = true;
    }
  }
  if (!B) {
    return HttpStatus(
        Unexpected<HttpError>(HttpError::internal("no such body")));
  }
  // The stream of the body must be gone before the body is finished.
  if (Http.Io.outputs().get(B->StreamRep) != nullptr) {
    return Unexpect(ErrCode::Value::HostFuncError);
  }
  if (B->Finished) {
    return HttpStatus(
        Unexpected<HttpError>(HttpError::internal("body already finished")));
  }
  // A body that misses its declared length is not whole.
  if (B->Length && B->Written != *B->Length) {
    B->Dropped = true;
    HttpError E = HttpError::of(B->OfResponse ? HttpError::HttpResponseBodySize
                                              : HttpError::HttpRequestBodySize);
    E.Size = B->Written;
    return HttpStatus(Unexpected<HttpError>(std::move(E)));
  }
  B->Finished = true;
  B->Trailers = std::move(T);
  return HttpStatus(Runtime::Component::WitUnit{});
}

Expect<Runtime::Component::Own<PollSource>>
FutureResponseSubscribe::body(Runtime::Component::CallingFrame &,
                              FutureResponseBorrow Self) {
  return Runtime::Component::Own<PollSource>{Http.Io.pollables().add(
      std::make_unique<FutureResponseSource>(Http, Self.Rep))};
}

Expect<FutureResponseGet::Result>
FutureResponseGet::body(Runtime::Component::CallingFrame &,
                        FutureResponseBorrow Self) {
  auto F = Http.FutureResponses.get(Self.Rep);
  if (!F) {
    return Result{};
  }
  if (F->Taken) {
    return Result{
        Expected<HttpResult<Runtime::Component::Own<IncomingResponse>>,
                 Runtime::Component::WitUnit>(
            Unexpected<Runtime::Component::WitUnit>(
                Runtime::Component::WitUnit{}))};
  }
  if (!F->Result.has_value()) {
    return Result{};
  }
  auto &Res = *F->Result;
  F->Taken = true;
  if (!Res) {
    return Result{
        Expected<HttpResult<Runtime::Component::Own<IncomingResponse>>,
                 Runtime::Component::WitUnit>(
            HttpResult<Runtime::Component::Own<IncomingResponse>>(
                Unexpected<HttpError>(Res.error())))};
  }
  return Result{Expected<HttpResult<Runtime::Component::Own<IncomingResponse>>,
                         Runtime::Component::WitUnit>(
      HttpResult<Runtime::Component::Own<IncomingResponse>>(
          Runtime::Component::Own<IncomingResponse>{
              Http.IncomingResponses.add(std::move(*Res))}))};
}

Expect<std::optional<HttpError>>
HttpErrorCode::body(Runtime::Component::CallingFrame &, ErrorBorrow Err) {
  auto E = Http.Io.errors().get(Err.Rep);
  if (!E) {
    return std::optional<HttpError>{};
  }
  switch (E->Errno) {
  case __WASI_ERRNO_CONNRESET:
  case __WASI_ERRNO_PIPE:
    return std::optional<HttpError>{
        HttpError::of(HttpError::ConnectionTerminated)};
  case __WASI_ERRNO_TIMEDOUT:
    return std::optional<HttpError>{
        HttpError::of(HttpError::ConnectionReadTimeout)};
  case __WASI_ERRNO_CONNABORTED:
    return std::optional<HttpError>{
        HttpError::of(HttpError::HttpResponseIncomplete)};
  case __WASI_ERRNO_PROTO:
    return std::optional<HttpError>{
        HttpError::of(HttpError::HttpProtocolError)};
  case __WASI_ERRNO_MSGSIZE:
    return std::optional<HttpError>{
        HttpError::of(HttpError::HttpResponseTrailerSectionSize)};
  case __WASI_ERRNO_FBIG:
    return std::optional<HttpError>{
        HttpError::of(HttpError::HttpRequestBodySize)};
  default:
    return std::optional<HttpError>{};
  }
}

Expect<HttpResult<Runtime::Component::Own<FutureIncomingResponse>>>
OutgoingHandle::body(
    Runtime::Component::CallingFrame &Frame,
    Runtime::Component::Own<OutgoingRequest> Request,
    std::optional<Runtime::Component::Own<RequestOptions>> Options) {
  auto R = Http.OutgoingRequests.remove(Request.Rep);
  RequestOptions O;
  if (Options) {
    if (auto Opt = Http.Options.remove(Options->Rep)) {
      O = *Opt;
    }
  }
  if (!R) {
    return HttpResult<Runtime::Component::Own<FutureIncomingResponse>>(
        fail<Runtime::Component::Own<FutureIncomingResponse>>(
            HttpError::internal("no such request")));
  }
  if (!R->Authority) {
    Http.OutgoingBodies.remove(R->BodyRep);
    return HttpResult<Runtime::Component::Own<FutureIncomingResponse>>(
        fail<Runtime::Component::Own<FutureIncomingResponse>>(
            HttpError::of(HttpError::HttpRequestUriInvalid)));
  }
  if (R->S && R->S->Case == Scheme::Https &&
      !WasiComponent::Connection::hasTls()) {
    Http.OutgoingBodies.remove(R->BodyRep);
    return HttpResult<Runtime::Component::Own<FutureIncomingResponse>>(
        fail<Runtime::Component::Own<FutureIncomingResponse>>(
            HttpError::internal("TLS is not supported")));
  }
  auto F = std::make_unique<FutureIncomingResponse>();
  F->Request = std::move(*R);
  F->Options = O;
  const uint64_t Rep = Http.FutureResponses.add(std::move(F));
  Frame.spawn([&Host = Http, Rep](Runtime::Component::CallingFrame &Spawned) {
    return Host.runExchange(Spawned, Rep);
  });
  return HttpResult<Runtime::Component::Own<FutureIncomingResponse>>(
      Runtime::Component::Own<FutureIncomingResponse>{Rep});
}

HttpTypesInstance::HttpTypesInstance(HttpHost &Http)
    : ComponentInstance("wasi:http/types@0.2.12") {
  const auto Mint = getTypeMinter();
  exportType("duration", Mint.primDefType(PrimValType::U64).getTypeIndex());
  exportType("input-stream",
             addSharedResourceType<InputStream>(Http.Io.InputType));
  exportType("output-stream",
             addSharedResourceType<OutputStream>(Http.Io.OutputType));
  exportType("io-error", addSharedResourceType<IoError>(Http.Io.ErrorType));
  exportType("pollable",
             addSharedResourceType<PollSource>(Http.Io.PollableType));
  exportType("method",
             Runtime::Component::Wit<Method>::type(Mint).getTypeIndex());
  exportType("scheme",
             Runtime::Component::Wit<Scheme>::type(Mint).getTypeIndex());
  exportType(
      "DNS-error-payload",
      Runtime::Component::Wit<DnsErrorPayload>::type(Mint).getTypeIndex());
  exportType("TLS-alert-received-payload",
             Runtime::Component::Wit<TlsAlertReceivedPayload>::type(Mint)
                 .getTypeIndex());
  exportType(
      "field-size-payload",
      Runtime::Component::Wit<FieldSizePayload>::type(Mint).getTypeIndex());
  exportType("error-code",
             Runtime::Component::Wit<HttpError>::type(Mint).getTypeIndex());
  exportType("header-error",
             Runtime::Component::Wit<HeaderError>::type(Mint).getTypeIndex());
  const uint32_t Str = Mint.primDefType(PrimValType::String).getTypeIndex();
  exportType("field-key", Str);
  exportType("field-name", Str);
  exportType(
      "field-value",
      Runtime::Component::Wit<std::vector<uint8_t>>::type(Mint).getTypeIndex());
  const uint32_t FieldsIdx = addHostResourceType<Fields>(
      [&Http](uint64_t Rep) { Http.FieldsTable.remove(Rep); });
  exportType("fields", FieldsIdx);
  exportType("headers", FieldsIdx);
  exportType("trailers", FieldsIdx);
  exportType("incoming-request",
             addHostResourceType<IncomingRequest>(
                 [&Http](uint64_t Rep) { Http.IncomingRequests.remove(Rep); }));
  const uint32_t OutReqIdx = addHostResourceType<OutgoingRequest>(
      [&Http](uint64_t Rep) { Http.removeOutgoingRequest(Rep); });
  exportType("outgoing-request", OutReqIdx);
  Http.OutgoingRequestType = *getTypeResource(OutReqIdx);
  const uint32_t OptIdx = addHostResourceType<RequestOptions>(
      [&Http](uint64_t Rep) { Http.Options.remove(Rep); });
  exportType("request-options", OptIdx);
  Http.OptionsType = *getTypeResource(OptIdx);
  exportType("response-outparam",
             addHostResourceType<ResponseOutparam>(
                 [&Http](uint64_t Rep) { Http.Outparams.remove(Rep); }));
  exportType("status-code", Mint.primDefType(PrimValType::U16).getTypeIndex());
  exportType("incoming-response",
             addHostResourceType<IncomingResponse>([&Http](uint64_t Rep) {
               Http.IncomingResponses.remove(Rep);
             }));
  exportType("incoming-body",
             addHostResourceType<IncomingBody>(
                 [&Http](uint64_t Rep) { Http.IncomingBodies.remove(Rep); }));
  exportType("future-trailers",
             addHostResourceType<FutureTrailers>(
                 [&Http](uint64_t Rep) { Http.Trailers.remove(Rep); }));
  exportType("outgoing-response",
             addHostResourceType<OutgoingResponse>(
                 [&Http](uint64_t Rep) { Http.removeOutgoingResponse(Rep); }));
  exportType("outgoing-body",
             addHostResourceType<OutgoingBody>([&Http](uint64_t Rep) {
               if (OutgoingBody *Body = Http.OutgoingBodies.get(Rep)) {
                 Body->Dropped = true;
               }
             }));
  const uint32_t FutureIdx = addHostResourceType<FutureIncomingResponse>(
      [&Http](uint64_t Rep) { Http.removeFutureResponse(Rep); });
  exportType("future-incoming-response", FutureIdx);
  Http.FutureResponseType = *getTypeResource(FutureIdx);

  addHostFunc("[constructor]fields", std::make_unique<FieldsNew>(Http));
  addHostFunc("[static]fields.from-list",
              std::make_unique<FieldsFromList>(Http));
  addHostFunc("[method]fields.get", std::make_unique<FieldsGet>(Http));
  addHostFunc("[method]fields.has", std::make_unique<FieldsHas>(Http));
  addHostFunc("[method]fields.set", std::make_unique<FieldsSet>(Http));
  addHostFunc("[method]fields.delete", std::make_unique<FieldsDelete>(Http));
  addHostFunc("[method]fields.append", std::make_unique<FieldsAppend>(Http));
  addHostFunc("[method]fields.entries", std::make_unique<FieldsEntries>(Http));
  addHostFunc("[method]fields.clone", std::make_unique<FieldsClone>(Http));
  addHostFunc("[method]incoming-request.method",
              std::make_unique<IncomingRequestMethod>(Http));
  addHostFunc("[method]incoming-request.path-with-query",
              std::make_unique<IncomingRequestText>(Http, false));
  addHostFunc("[method]incoming-request.scheme",
              std::make_unique<IncomingRequestScheme>(Http));
  addHostFunc("[method]incoming-request.authority",
              std::make_unique<IncomingRequestText>(Http, true));
  addHostFunc("[method]incoming-request.headers",
              std::make_unique<IncomingRequestHeaders>(Http));
  addHostFunc("[method]incoming-request.consume",
              std::make_unique<IncomingRequestConsume>(Http));
  addHostFunc("[constructor]outgoing-request",
              std::make_unique<OutgoingRequestNew>(Http));
  addHostFunc("[method]outgoing-request.body",
              std::make_unique<OutgoingRequestBody>(Http));
  addHostFunc("[method]outgoing-request.method",
              std::make_unique<OutgoingRequestMethod>(Http));
  addHostFunc("[method]outgoing-request.set-method",
              std::make_unique<OutgoingRequestSetMethod>(Http));
  addHostFunc("[method]outgoing-request.path-with-query",
              std::make_unique<OutgoingRequestText>(Http, false));
  addHostFunc("[method]outgoing-request.set-path-with-query",
              std::make_unique<OutgoingRequestSetPathWithQuery>(Http));
  addHostFunc("[method]outgoing-request.scheme",
              std::make_unique<OutgoingRequestScheme>(Http));
  addHostFunc("[method]outgoing-request.set-scheme",
              std::make_unique<OutgoingRequestSetScheme>(Http));
  addHostFunc("[method]outgoing-request.authority",
              std::make_unique<OutgoingRequestText>(Http, true));
  addHostFunc("[method]outgoing-request.set-authority",
              std::make_unique<OutgoingRequestSetAuthority>(Http));
  addHostFunc("[method]outgoing-request.headers",
              std::make_unique<OutgoingRequestHeaders>(Http));
  addHostFunc("[constructor]request-options",
              std::make_unique<RequestOptionsNew>(Http));
  addHostFunc("[method]request-options.connect-timeout",
              std::make_unique<RequestOptionsGet>(
                  Http, RequestOptionsGet::Which::Connect));
  addHostFunc("[method]request-options.set-connect-timeout",
              std::make_unique<RequestOptionsSet>(
                  Http, RequestOptionsGet::Which::Connect));
  addHostFunc("[method]request-options.first-byte-timeout",
              std::make_unique<RequestOptionsGet>(
                  Http, RequestOptionsGet::Which::FirstByte));
  addHostFunc("[method]request-options.set-first-byte-timeout",
              std::make_unique<RequestOptionsSet>(
                  Http, RequestOptionsGet::Which::FirstByte));
  addHostFunc("[method]request-options.between-bytes-timeout",
              std::make_unique<RequestOptionsGet>(
                  Http, RequestOptionsGet::Which::BetweenBytes));
  addHostFunc("[method]request-options.set-between-bytes-timeout",
              std::make_unique<RequestOptionsSet>(
                  Http, RequestOptionsGet::Which::BetweenBytes));
  addHostFunc("[static]response-outparam.set",
              std::make_unique<ResponseOutparamSet>(Http));
  addHostFunc("[method]incoming-response.status",
              std::make_unique<IncomingResponseStatus>(Http));
  addHostFunc("[method]incoming-response.headers",
              std::make_unique<IncomingResponseHeaders>(Http));
  addHostFunc("[method]incoming-response.consume",
              std::make_unique<IncomingResponseConsume>(Http));
  addHostFunc("[method]incoming-body.stream",
              std::make_unique<IncomingBodyStream>(Http));
  addHostFunc("[static]incoming-body.finish",
              std::make_unique<IncomingBodyFinish>(Http));
  addHostFunc("[method]future-trailers.subscribe",
              std::make_unique<FutureTrailersSubscribe>(Http));
  addHostFunc("[method]future-trailers.get",
              std::make_unique<FutureTrailersGet>(Http));
  addHostFunc("[constructor]outgoing-response",
              std::make_unique<OutgoingResponseNew>(Http));
  addHostFunc("[method]outgoing-response.status-code",
              std::make_unique<OutgoingResponseStatus>(Http));
  addHostFunc("[method]outgoing-response.set-status-code",
              std::make_unique<OutgoingResponseSetStatus>(Http));
  addHostFunc("[method]outgoing-response.headers",
              std::make_unique<OutgoingResponseHeaders>(Http));
  addHostFunc("[method]outgoing-response.body",
              std::make_unique<OutgoingResponseBody>(Http));
  addHostFunc("[method]outgoing-body.write",
              std::make_unique<OutgoingBodyWrite>(Http));
  addHostFunc("[static]outgoing-body.finish",
              std::make_unique<OutgoingBodyFinish>(Http));
  addHostFunc("[method]future-incoming-response.subscribe",
              std::make_unique<FutureResponseSubscribe>(Http));
  addHostFunc("[method]future-incoming-response.get",
              std::make_unique<FutureResponseGet>(Http));
  addHostFunc("http-error-code", std::make_unique<HttpErrorCode>(Http));
}

OutgoingHandlerInstance::OutgoingHandlerInstance(HttpHost &Http)
    : ComponentInstance("wasi:http/outgoing-handler@0.2.12") {
  exportType("outgoing-request",
             addSharedResourceType<OutgoingRequest>(Http.OutgoingRequestType));
  exportType("request-options",
             addSharedResourceType<RequestOptions>(Http.OptionsType));
  exportType(
      "future-incoming-response",
      addSharedResourceType<FutureIncomingResponse>(Http.FutureResponseType));
  exportType(
      "error-code",
      Runtime::Component::Wit<HttpError>::type(getTypeMinter()).getTypeIndex());
  addHostFunc("handle", std::make_unique<OutgoingHandle>(Http));
}

std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newHttpInstances(HttpHost &Http) {
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Insts;
  Insts.push_back(std::make_unique<HttpTypesInstance>(Http));
  Insts.push_back(std::make_unique<OutgoingHandlerInstance>(Http));
  return Insts;
}

} // namespace WasiP2
} // namespace Host
} // namespace WasmEdge
