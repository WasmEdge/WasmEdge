// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "host/wasi/component/http.h"

#include "host/wasi/component/clocks.h"
#include "host/wasi/component/node.h"
#include "host/wasi/component/sockets.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <limits>

using namespace std::literals;

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

namespace {

// The most the head of a response, a chunk-size line or a trailer section
// may take.
constexpr size_t MaxSectionSize = 65536;
// The most interim responses a request takes before its answer.
constexpr uint32_t MaxInterimResponses = 16;
// The timeout of a step whose option is not set, in nanoseconds.
constexpr uint64_t DefaultTimeout = UINT64_C(600000000000);
// The most a fields a guest builds may count, and what a name and a value
// count beside their bytes.
constexpr size_t MaxFieldsSize = 131072;
constexpr size_t FieldNameCost = 32;
constexpr size_t FieldValueCost = 40;
// What an `https` request is told on a host without TLS.
constexpr std::string_view NoTlsText =
    "TLS is not supported: the host has no OpenSSL 1.1.1 or later loaded";

std::string toLowerCase(std::string_view Text) {
  std::string Lower(Text);
  for (auto &C : Lower) {
    C = static_cast<char>(std::tolower(static_cast<unsigned char>(C)));
  }
  return Lower;
}

// Case-insensitive equality of two tokens: field names and codings.
bool isSameToken(std::string_view Left, std::string_view Right) noexcept {
  if (Left.size() != Right.size()) {
    return false;
  }
  for (size_t I = 0; I < Left.size(); ++I) {
    if (std::tolower(static_cast<unsigned char>(Left[I])) !=
        std::tolower(static_cast<unsigned char>(Right[I]))) {
      return false;
    }
  }
  return true;
}

// The syntax of an HTTP token: a field name or a method.
bool isToken(std::string_view Text) noexcept {
  if (Text.empty()) {
    return false;
  }
  for (char C : Text) {
    const auto Byte = static_cast<unsigned char>(C);
    if (Byte <= 0x20 || Byte >= 0x7F ||
        std::strchr("()<>@,;:\\\"/[]?={}", C) != nullptr) {
      return false;
    }
  }
  return true;
}

// A field value: visible bytes, spaces and tabs.
bool isValidValue(Span<const uint8_t> Value) noexcept {
  for (uint8_t Byte : Value) {
    if ((Byte < 0x20 && Byte != '\t') || Byte == 0x7F) {
      return false;
    }
  }
  return true;
}

// The headers a guest may not set: the connection is the host's.
bool isForbiddenName(std::string_view Name) noexcept {
  for (const char *Forbidden :
       {"connection", "keep-alive", "proxy-authenticate", "proxy-authorization",
        "proxy-connection", "transfer-encoding", "upgrade", "http2-settings",
        "host"}) {
    if (isSameToken(Name, Forbidden)) {
      return true;
    }
  }
  return false;
}

// The host and port of an authority; a missing port is the scheme's.
bool splitAuthority(std::string_view Authority, std::string &HostName,
                    uint16_t &Port) {
  for (char C : Authority) {
    const auto Byte = static_cast<unsigned char>(C);
    if (Byte <= 0x20 || Byte >= 0x7F) {
      return false;
    }
  }
  // The characters of a registered name; those of a user add the colon and
  // the escape.
  const auto IsNamed = [](std::string_view Text, bool IsUser) noexcept {
    for (char C : Text) {
      if (!std::isalnum(static_cast<unsigned char>(C)) &&
          "-._~!$&'()*+,;="sv.find(C) == std::string_view::npos &&
          !(IsUser && (C == ':' || C == '%'))) {
        return false;
      }
    }
    return true;
  };
  std::string_view Rest = Authority;
  // What stands before the `@` names a user, and is not part of the host.
  if (const auto UserEnd = Rest.find('@'); UserEnd != std::string_view::npos) {
    if (!IsNamed(Rest.substr(0, UserEnd), true)) {
      return false;
    }
    Rest = Rest.substr(UserEnd + 1);
  }
  if (Rest.empty()) {
    return false;
  }
  if (Rest.front() == '[') {
    const auto End = Rest.find(']');
    if (End == std::string_view::npos) {
      return false;
    }
    // Brackets hold an IPv6 address.
    HostName = std::string(Rest.substr(1, End - 1));
    if (HostName.find(':') == std::string::npos) {
      return false;
    }
    if (const auto Found =
            getHostAddresses(std::string(Rest.substr(0, End + 1)));
        !Found || Found->empty()) {
      return false;
    }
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
    HostName = std::string(Rest.substr(0, Colon));
    if (!IsNamed(HostName, false)) {
      return false;
    }
    if (Colon == std::string_view::npos) {
      return !HostName.empty();
    }
    Rest = Rest.substr(Colon + 1);
  }
  if (Rest.empty() || Rest.size() > 5) {
    return false;
  }
  uint32_t Number = 0;
  for (char C : Rest) {
    if (!std::isdigit(static_cast<unsigned char>(C))) {
      return false;
    }
    Number = Number * 10 + static_cast<uint32_t>(C - '0');
  }
  if (Number == 0 || Number > 65535) {
    return false;
  }
  Port = static_cast<uint16_t>(Number);
  return !HostName.empty();
}

// The error of a transfer the connection did not complete.
HttpError getTransferError(__wasi_errno_t Errno) noexcept {
  return HttpError(Errno == __WASI_ERRNO_TIMEDOUT
                       ? HttpErrorKind::ConnectionReadTimeout
                       : HttpErrorKind::ConnectionTerminated);
}

// The error of a failed connection.
HttpError getConnectError(__wasi_errno_t Errno) noexcept {
  switch (Errno) {
  case __WASI_ERRNO_CONNREFUSED:
    return HttpError(HttpErrorKind::ConnectionRefused);
  case __WASI_ERRNO_TIMEDOUT:
    return HttpError(HttpErrorKind::ConnectionTimeout);
  case __WASI_ERRNO_NETUNREACH:
  case __WASI_ERRNO_HOSTUNREACH:
    return HttpError(HttpErrorKind::DestinationIpUnroutable);
  case __WASI_ERRNO_NETDOWN:
  case __WASI_ERRNO_AFNOSUPPORT:
    return HttpError(HttpErrorKind::DestinationUnavailable);
  case __WASI_ERRNO_CONNRESET:
  case __WASI_ERRNO_CONNABORTED:
    return HttpError(HttpErrorKind::ConnectionTerminated);
  case __WASI_ERRNO_ACCES:
  case __WASI_ERRNO_PERM:
    return HttpError(HttpErrorKind::DestinationIpProhibited);
  case __WASI_ERRNO_MFILE:
  case __WASI_ERRNO_NFILE:
    return HttpError(HttpErrorKind::ConnectionLimitReached);
  default:
    return HttpError(HttpErrorKind::ConnectionRefused);
  }
}

// The error of a failed name resolution.
HttpError getResolveError(__wasi_errno_t Errno) noexcept {
  switch (Errno) {
  case __WASI_ERRNO_AIAGAIN:
    return HttpError(HttpErrorKind::DnsTimeout);
  case __WASI_ERRNO_AINONAME:
  case __WASI_ERRNO_AINODATA:
    return HttpError(HttpErrorKind::DnsError, "NXDOMAIN");
  default:
    return HttpError(HttpErrorKind::DnsError);
  }
}

// The error of the TLS handshake of Conn that did not complete.
HttpError getTlsError(__wasi_errno_t Errno, const Connection &Conn) noexcept {
  if (Errno == __WASI_ERRNO_TIMEDOUT) {
    return HttpError(HttpErrorKind::ConnectionTimeout);
  }
  if (Errno != __WASI_ERRNO_PROTO) {
    return HttpError(HttpErrorKind::ConnectionTerminated);
  }
  if (Conn.isCertificateRefused()) {
    return HttpError(HttpErrorKind::TlsCertificateError);
  }
  if (const auto AlertId = Conn.getTlsAlert()) {
    HttpError Alert(HttpErrorKind::TlsAlertReceived);
    Alert.Number = *AlertId;
    return Alert;
  }
  return HttpError(HttpErrorKind::TlsProtocolError);
}

// The addresses of HostName at Port, resolved now.
HttpResult<std::vector<IpSocketAddress>>
getHttpAddresses(const std::string &HostName, uint16_t Port) {
  auto Found = getHostAddresses(HostName);
  if (!Found) {
    return fail<std::vector<IpSocketAddress>>(getResolveError(Found.error()));
  }
  if (Found->empty()) {
    return fail<std::vector<IpSocketAddress>>(
        getResolveError(__WASI_ERRNO_AINONAME));
  }
  std::vector<IpSocketAddress> Addresses;
  for (const auto &Named : *Found) {
    IpSocketAddress Address;
    Address.Family = Named.Family;
    if (Named.Family == IpAddressFamily::Ipv4) {
      Address.V4 = Ipv4SocketAddress{Port, Named.V4};
    } else {
      Address.V6 = Ipv6SocketAddress{Port, 0, Named.V6, 0};
    }
    Addresses.push_back(Address);
  }
  return Addresses;
}

// A non-blocking connection to HostName:Port made before Until, trying each
// resolved address until Stop() holds.
Expect<HttpResult<std::shared_ptr<WASI::VINode>>>
connectTo(Runtime::Component::CallingFrame &Frame, const std::string &HostName,
          uint16_t Port, std::chrono::steady_clock::time_point Until,
          const std::function<bool()> &Stop) {
  auto Addresses = getHttpAddresses(HostName, Port);
  if (!Addresses) {
    return fail<std::shared_ptr<WASI::VINode>>(std::move(Addresses.error()));
  }
  std::optional<HttpError> Last;
  for (const auto &Address : *Addresses) {
    auto Node = WASI::VINode::sockOpen(Address.Family == IpAddressFamily::Ipv4
                                           ? __WASI_ADDRESS_FAMILY_INET4
                                           : __WASI_ADDRESS_FAMILY_INET6,
                                       __WASI_SOCK_TYPE_SOCK_STREAM);
    if (Node) {
      if (auto Res = (*Node)->fdFdstatSetFlags(__WASI_FDFLAGS_NONBLOCK); !Res) {
        Node = WASI::WasiUnexpect(Res.error());
      }
    }
    if (!Node) {
      Last = getConnectError(Node.error());
      continue;
    }
    EXPECTED_TRY(auto Res, sockConnect(Frame, **Node, Address, Until, Stop));
    if (Res) {
      return HttpResult<std::shared_ptr<WASI::VINode>>(std::move(*Node));
    }
    Last = getConnectError(Res.error());
    // A cancelled attempt, or one that used up the time, ends the others too.
    if (Res.error() == __WASI_ERRNO_CANCELED ||
        std::chrono::steady_clock::now() >= Until) {
      break;
    }
  }
  return fail<std::shared_ptr<WASI::VINode>>(
      Last ? *Last : HttpError(HttpErrorKind::DestinationUnavailable));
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
  if (!isToken(Name) || !isValidValue(Bytes)) {
    return false;
  }
  Out.Entries.emplace_back(toLowerCase(Name), std::move(Bytes));
  return true;
}

// The field lines Section starts with into Out, up to its empty line; false
// when a line is no field.
bool parseFields(std::string_view Section, Fields &Out) {
  while (!Section.empty()) {
    const std::string_view Line = Section.substr(0, Section.find("\r\n"));
    Section.remove_prefix(std::min(Section.size(), Line.size() + 2));
    if (Line.empty()) {
      break;
    }
    if (!parseField(Line, Out)) {
      return false;
    }
  }
  return true;
}

// The decimal value of a content-length, false on a non-digit or overflow.
bool parseContentLength(std::string_view Text, uint64_t &Length) noexcept {
  Length = 0;
  if (Text.empty()) {
    return false;
  }
  for (char C : Text) {
    if (!std::isdigit(static_cast<unsigned char>(C))) {
      return false;
    }
    const auto Digit = static_cast<uint64_t>(C - '0');
    if (Length > (std::numeric_limits<uint64_t>::max() - Digit) / 10) {
      return false;
    }
    Length = Length * 10 + Digit;
  }
  return true;
}

} // namespace

std::string Method::getText() const {
  switch (Kind) {
  case MethodKind::Get:
    return "GET";
  case MethodKind::Head:
    return "HEAD";
  case MethodKind::Post:
    return "POST";
  case MethodKind::Put:
    return "PUT";
  case MethodKind::Delete:
    return "DELETE";
  case MethodKind::Connect:
    return "CONNECT";
  case MethodKind::Options:
    return "OPTIONS";
  case MethodKind::Trace:
    return "TRACE";
  case MethodKind::Patch:
    return "PATCH";
  case MethodKind::Other:
    return Name;
  }
  return "GET";
}

Method Method::parse(std::string_view Text) {
  Method Parsed;
  for (const MethodKind Standard :
       {MethodKind::Get, MethodKind::Head, MethodKind::Post, MethodKind::Put,
        MethodKind::Delete, MethodKind::Connect, MethodKind::Options,
        MethodKind::Trace, MethodKind::Patch}) {
    Parsed.Kind = Standard;
    if (Parsed.getText() == Text) {
      return Parsed;
    }
  }
  Parsed.Kind = MethodKind::Other;
  Parsed.Name = std::string(Text);
  return Parsed;
}

bool Method::isValidName(std::string_view Name) noexcept {
  return isToken(Name);
}

Scheme Scheme::parse(std::string_view Text) {
  Scheme Parsed;
  const std::string Lower = toLowerCase(Text);
  if (Lower == "http") {
    Parsed.Kind = SchemeKind::Http;
  } else if (Lower == "https") {
    Parsed.Kind = SchemeKind::Https;
  } else {
    Parsed.Kind = SchemeKind::Other;
    Parsed.Name = std::string(Text);
  }
  return Parsed;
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

std::vector<std::vector<uint8_t>> Fields::get(std::string_view Name) const {
  std::vector<std::vector<uint8_t>> Values;
  for (const auto &[EntryName, Value] : Entries) {
    if (isSameToken(EntryName, Name)) {
      Values.push_back(Value);
    }
  }
  return Values;
}

bool Fields::has(std::string_view Name) const noexcept {
  for (const auto &Entry : Entries) {
    if (isSameToken(Entry.first, Name)) {
      return true;
    }
  }
  return false;
}

std::optional<std::string> Fields::getFirst(std::string_view Name) const {
  for (const auto &[EntryName, Value] : Entries) {
    if (isSameToken(EntryName, Name)) {
      return std::string(Value.begin(), Value.end());
    }
  }
  return std::nullopt;
}

HttpResult<std::optional<uint64_t>> Fields::getContentLength() const noexcept {
  std::optional<uint64_t> Length;
  for (const auto &[EntryName, Value] : Entries) {
    if (!isSameToken(EntryName, "content-length")) {
      continue;
    }
    uint64_t Parsed = 0;
    if (!parseContentLength(
            std::string_view(reinterpret_cast<const char *>(Value.data()),
                             Value.size()),
            Parsed) ||
        (Length && *Length != Parsed)) {
      return Unexpected<HttpError>(HttpError(HttpErrorKind::HttpProtocolError));
    }
    Length = Parsed;
  }
  return Length;
}

bool Fields::isSendable() const noexcept {
  for (const auto &Entry : Entries) {
    if (!isToken(Entry.first) || !isValidValue(Entry.second) ||
        isForbiddenName(Entry.first)) {
      return false;
    }
  }
  return true;
}

size_t Fields::getSize() const {
  size_t Size = 0;
  std::vector<std::string_view> Names;
  Names.reserve(Entries.size());
  for (const auto &[Name, Value] : Entries) {
    Names.push_back(Name);
    Size += Value.size() + FieldValueCost;
  }
  // The fields of one name share its spelling.
  std::sort(Names.begin(), Names.end());
  Names.erase(std::unique(Names.begin(), Names.end()), Names.end());
  for (const std::string_view Name : Names) {
    Size += Name.size() + FieldNameCost;
  }
  return Size;
}

Expected<void, HeaderError>
Fields::check(std::string_view Name, Span<const std::vector<uint8_t>> Values,
              bool IsReplacing) const {
  if (IsImmutable) {
    return Unexpected<HeaderError>(HeaderError::Immutable);
  }
  if (!isToken(Name)) {
    return Unexpected<HeaderError>(HeaderError::InvalidSyntax);
  }
  if (isForbiddenName(Name)) {
    return Unexpected<HeaderError>(HeaderError::Forbidden);
  }
  // A content-length is one decimal number.
  const bool IsLength = isSameToken(Name, "content-length");
  for (const auto &Value : Values) {
    uint64_t Length = 0;
    if (!isValidValue(Value) ||
        (IsLength &&
         !parseContentLength(
             std::string_view(reinterpret_cast<const char *>(Value.data()),
                              Value.size()),
             Length))) {
      return Unexpected<HeaderError>(HeaderError::InvalidSyntax);
    }
  }
  if (IsLength && (IsReplacing ? Values.size() > 1 : has(Name))) {
    return Unexpected<HeaderError>(HeaderError::InvalidSyntax);
  }
  if (Values.empty()) {
    return {};
  }
  size_t Size = getSize();
  bool IsNamed = false;
  for (const auto &[EntryName, Value] : Entries) {
    if (isSameToken(EntryName, Name)) {
      IsNamed = true;
      if (IsReplacing) {
        Size -= Value.size() + FieldValueCost;
      }
    }
  }
  if (!IsNamed) {
    Size += Name.size() + FieldNameCost;
  }
  for (const auto &Value : Values) {
    Size += Value.size() + FieldValueCost;
  }
  if (Size > MaxFieldsSize) {
    return Unexpected<HeaderError>(HeaderError::SizeExceeded);
  }
  return {};
}

void Fields::add(std::string Name, std::vector<uint8_t> Value) {
  for (const auto &Entry : Entries) {
    if (isSameToken(Entry.first, Name)) {
      Name = Entry.first;
      break;
    }
  }
  Entries.emplace_back(std::move(Name), std::move(Value));
}

Expected<void, HeaderError>
Fields::set(const std::string &Name, std::vector<std::vector<uint8_t>> Values) {
  EXPECTED_TRY(check(Name, Values, true));
  Entries.erase(std::remove_if(Entries.begin(), Entries.end(),
                               [&Name](const auto &Entry) {
                                 return isSameToken(Entry.first, Name);
                               }),
                Entries.end());
  for (auto &Value : Values) {
    add(Name, std::move(Value));
  }
  return {};
}

Expected<void, HeaderError> Fields::remove(std::string_view Name) {
  EXPECTED_TRY(check(Name, {}, true));
  Entries.erase(std::remove_if(Entries.begin(), Entries.end(),
                               [Name](const auto &Entry) {
                                 return isSameToken(Entry.first, Name);
                               }),
                Entries.end());
  return {};
}

Expected<void, HeaderError> Fields::append(std::string Name,
                                           std::vector<uint8_t> Value) {
  EXPECTED_TRY(check(Name, Span<const std::vector<uint8_t>>(&Value, 1), false));
  add(std::move(Name), std::move(Value));
  return {};
}

void Fields::removeForbidden() noexcept {
  Entries.erase(std::remove_if(Entries.begin(), Entries.end(),
                               [](const auto &Entry) {
                                 return isForbiddenName(Entry.first);
                               }),
                Entries.end());
}

std::unique_ptr<Fields> Fields::newImmutableCopy(const Fields *From) {
  auto Copy = std::make_unique<Fields>();
  if (From) {
    Copy->Entries = From->Entries;
  }
  Copy->IsImmutable = true;
  return Copy;
}

std::optional<uint64_t> &RequestOptions::getTimeout(TimeoutKind Kind) noexcept {
  switch (Kind) {
  case TimeoutKind::Connect:
    return ConnectTimeout;
  case TimeoutKind::FirstByte:
    return FirstByteTimeout;
  case TimeoutKind::BetweenBytes:
    break;
  }
  return BetweenBytesTimeout;
}

bool RequestHead::isHttps() const noexcept {
  return !ReqScheme || ReqScheme->Kind == SchemeKind::Https ||
         (ReqScheme->Kind == SchemeKind::Other && ReqScheme->Name == "https");
}

bool RequestHead::isValidAuthority(std::string_view Authority) noexcept {
  std::string HostName;
  uint16_t Port = 0;
  return splitAuthority(Authority, HostName, Port);
}

bool RequestHead::isValidPathWithQuery(std::string_view Path) noexcept {
  if (!Path.empty() && Path.front() != '/' && Path.front() != '?') {
    return false;
  }
  // Bytes above ASCII pass as they are: a target may hold UTF-8.
  for (char C : Path) {
    const auto Byte = static_cast<unsigned char>(C);
    if (Byte <= 0x20 || Byte == 0x7F || C == '#' || C == '<' || C == '>' ||
        C == '`') {
      return false;
    }
  }
  return true;
}

Expected<void, HttpError> IncomingBody::setFraming(Fields &Headers,
                                                   bool IsResponse) noexcept {
  IsRequest = !IsResponse;
  if (auto Coding = Headers.getFirst("transfer-encoding")) {
    if (!isSameToken(*Coding, "chunked")) {
      if (IsResponse) {
        return Unexpected<HttpError>(HttpError(
            HttpErrorKind::HttpResponseTransferCoding, std::move(*Coding)));
      }
      return Unexpected<HttpError>(HttpError(HttpErrorKind::HttpProtocolError));
    }
    // A length beside the coding does not describe the body: nobody the
    // message is passed on to may read it.
    static_cast<void>(Headers.remove("content-length"));
    Status = IncomingBodyState::ChunkSize;
    return {};
  }
  EXPECTED_TRY(const auto Length, Headers.getContentLength());
  if (!Length) {
    if (IsResponse) {
      Status = IncomingBodyState::Close;
    }
  } else if (*Length != 0) {
    Status = IncomingBodyState::Length;
    Remaining = *Length;
  }
  return {};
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
        Failure = HttpError(
            IsRequest ? HttpErrorKind::HttpRequestTrailerSectionSize
                      : HttpErrorKind::HttpResponseTrailerSectionSize);
        break;
      }
      if (C != '\n') {
        Line.push_back(C);
        if (Line.size() > MaxSectionSize) {
          Failure = HttpError(HttpErrorKind::HttpProtocolError);
        }
        break;
      }
      if (Line.empty() || Line.back() != '\r') {
        Failure = HttpError(HttpErrorKind::HttpProtocolError);
        break;
      }
      Line.pop_back();
      if (Status == IncomingBodyState::ChunkEnd) {
        if (!Line.empty()) {
          Failure = HttpError(HttpErrorKind::HttpProtocolError);
        }
        Status = IncomingBodyState::ChunkSize;
      } else if (Status == IncomingBodyState::ChunkSize) {
        // The size ends at an extension; blanks may follow it.
        std::string_view Hex = std::string_view(Line).substr(0, Line.find(';'));
        while (!Hex.empty() && (Hex.back() == ' ' || Hex.back() == '\t')) {
          Hex.remove_suffix(1);
        }
        uint64_t Size = 0;
        bool IsHex = !Hex.empty();
        for (char Digit : Hex) {
          const auto Byte = static_cast<unsigned char>(Digit);
          if (!std::isxdigit(Byte) || Size > (UINT64_MAX >> 4)) {
            IsHex = false;
            break;
          }
          Size = (Size << 4) |
                 static_cast<uint64_t>(std::isdigit(Byte)
                                           ? Digit - '0'
                                           : std::tolower(Byte) - 'a' + 10);
        }
        if (!IsHex) {
          Failure = HttpError(HttpErrorKind::HttpProtocolError);
        } else if (Size == 0) {
          Status = IncomingBodyState::Trailers;
        } else {
          Remaining = Size;
          Status = IncomingBodyState::ChunkData;
        }
      } else if (Line.empty()) {
        if (Trailers) {
          Trailers->removeForbidden();
          Trailers->IsImmutable = true;
        }
        Status = IncomingBodyState::Ended;
      } else {
        if (!Trailers) {
          Trailers.emplace();
        }
        if (!parseField(Line, *Trailers)) {
          Failure = HttpError(HttpErrorKind::HttpProtocolError);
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
    Failure = HttpError(IsRequest ? HttpErrorKind::HttpProtocolError
                                  : HttpErrorKind::HttpResponseIncomplete);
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
      if (isPending(Count.error())) {
        if (std::chrono::steady_clock::now() < Deadline) {
          return false;
        }
        Failure = HttpError(HttpErrorKind::ConnectionReadTimeout);
      } else {
        Failure = HttpError(HttpErrorKind::ConnectionTerminated);
      }
    } else if (*Count == 0) {
      decodeEnd();
    } else {
      Deadline = getSteadyDeadline(BetweenBytes);
      decode(Span<const uint8_t>(Buffer.data(), *Count));
    }
  }
  return true;
}

bool IncomingBody::drain() noexcept {
  // A bounded run of steps leaves room for the other tasks.
  for (uint32_t Steps = 0; Steps < 16 && Conn && receive(); ++Steps) {
    Offset = Data.size();
  }
  return !Conn;
}

void IncomingBody::addInterest(
    std::optional<std::chrono::steady_clock::time_point> &Until,
    std::vector<PollEntry> &Entries) const noexcept {
  if (!Conn) {
    return;
  }
  if (auto Handle = Conn->getNode().getNativeHandler()) {
    Entries.push_back(PollEntry{*Handle, Conn->isWriteWanted(), false});
  }
  Until = Until.has_value() ? std::min(*Until, Deadline) : Deadline;
}

Expect<Runtime::Component::Own<Fields>>
FieldsNew::body(const Runtime::Component::CallingFrame &) {
  return Runtime::Component::Own<Fields>{Table.add(std::make_unique<Fields>())};
}

Expect<std::vector<std::vector<uint8_t>>>
FieldsGet::body(const Runtime::Component::CallingFrame &,
                Runtime::Component::Borrow<Fields> Self, std::string Name) {
  auto *Found = Table.get(Self.Rep);
  if (!Found) {
    return std::vector<std::vector<uint8_t>>{};
  }
  return Found->get(Name);
}

Expect<bool> FieldsHas::body(const Runtime::Component::CallingFrame &,
                             Runtime::Component::Borrow<Fields> Self,
                             std::string Name) {
  auto *Found = Table.get(Self.Rep);
  return Found && Found->has(Name);
}

Expect<std::vector<std::tuple<std::string, std::vector<uint8_t>>>>
FieldsEntries::body(const Runtime::Component::CallingFrame &,
                    Runtime::Component::Borrow<Fields> Self) {
  std::vector<std::tuple<std::string, std::vector<uint8_t>>> Entries;
  if (auto *Found = Table.get(Self.Rep)) {
    for (const auto &[Name, Value] : Found->Entries) {
      Entries.emplace_back(Name, Value);
    }
  }
  return Entries;
}

Expect<Runtime::Component::Own<Fields>>
FieldsClone::body(const Runtime::Component::CallingFrame &,
                  Runtime::Component::Borrow<Fields> Self) {
  auto Copy = std::make_unique<Fields>();
  if (auto *Found = Table.get(Self.Rep)) {
    Copy->Entries = Found->Entries;
  }
  return Runtime::Component::Own<Fields>{Table.add(std::move(Copy))};
}

Expect<Runtime::Component::Own<RequestOptions>>
RequestOptionsNew::body(const Runtime::Component::CallingFrame &) {
  return Runtime::Component::Own<RequestOptions>{
      Table.add(std::make_unique<RequestOptions>())};
}

Expect<std::optional<uint64_t>> RequestOptionsGetTimeout::body(
    const Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<RequestOptions> Self) {
  auto *Options = Table.get(Self.Rep);
  return Options ? Options->getTimeout(Kind) : std::optional<uint64_t>{};
}

ComponentValType
getDnsErrorPayloadType(const Runtime::Component::TypeMinter &Mint) noexcept {
  return Runtime::Component::WitRecord::type(
      Mint, {{"rcode",
              Runtime::Component::Wit<std::optional<std::string>>::type(Mint)},
             {"info-code",
              Runtime::Component::Wit<std::optional<uint16_t>>::type(Mint)}});
}

ComponentValType getTlsAlertReceivedPayloadType(
    const Runtime::Component::TypeMinter &Mint) noexcept {
  return Runtime::Component::WitRecord::type(
      Mint,
      {{"alert-id",
        Runtime::Component::Wit<std::optional<uint8_t>>::type(Mint)},
       {"alert-message",
        Runtime::Component::Wit<std::optional<std::string>>::type(Mint)}});
}

ComponentValType
getFieldSizePayloadType(const Runtime::Component::TypeMinter &Mint) noexcept {
  return Runtime::Component::WitRecord::type(
      Mint, {{"field-name",
              Runtime::Component::Wit<std::optional<std::string>>::type(Mint)},
             {"field-size",
              Runtime::Component::Wit<std::optional<uint32_t>>::type(Mint)}});
}

HttpResult<std::string> encodeHttp11Request(const RequestHead &Request,
                                            std::optional<uint64_t> Length,
                                            std::string &HostName,
                                            uint16_t &Port) {
  if (Request.isHttps() && !Connection::hasTls()) {
    return fail<std::string>(
        HttpError(HttpErrorKind::InternalError, std::string(NoTlsText)));
  }
  if (Request.ReqScheme && Request.ReqScheme->Kind == SchemeKind::Other &&
      Request.ReqScheme->Name != "http" && Request.ReqScheme->Name != "https") {
    return fail<std::string>(HttpErrorKind::HttpProtocolError);
  }
  if (!Request.Authority) {
    return fail<std::string>(HttpErrorKind::HttpRequestUriInvalid);
  }
  Port = Request.isHttps() ? 443 : 80;
  if (!splitAuthority(*Request.Authority, HostName, Port)) {
    return fail<std::string>(HttpErrorKind::HttpRequestUriInvalid);
  }
  const std::string MethodName = Request.ReqMethod.getText();
  if (!isToken(MethodName)) {
    return fail<std::string>(HttpErrorKind::HttpRequestMethodInvalid);
  }
  // A tunnel is not a request this client can make.
  if (MethodName == "CONNECT") {
    return fail<std::string>(HttpErrorKind::HttpRequestDenied);
  }
  std::string Target = Request.PathWithQuery.value_or("/");
  if (!RequestHead::isValidPathWithQuery(Target)) {
    return fail<std::string>(HttpErrorKind::HttpRequestUriInvalid);
  }
  if (Target.empty() || Target.front() != '/') {
    Target.insert(Target.begin(), '/');
  }
  if (!Request.Headers.isSendable()) {
    return fail<std::string>(HttpErrorKind::HttpRequestDenied);
  }

  std::string Head = MethodName + " " + Target + " HTTP/1.1\r\n";
  // The name of a user is not for the wire.
  Head +=
      "Host: " + Request.Authority->substr(Request.Authority->find('@') + 1) +
      "\r\n";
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
      return fail<std::string>(HttpErrorKind::HttpRequestDenied);
    }
    for (const auto &[Name, Value] : Trailers->Entries) {
      Tail += Name + ": " + std::string(Value.begin(), Value.end()) + "\r\n";
    }
  }
  Tail += "\r\n";
  return Tail;
}

HttpResult<std::unique_ptr<IncomingResponse>>
decodeHttp11Response(std::string_view Head, bool IsHeadRequest) {
  // "HTTP/1.x SP status [SP reason]"
  const std::string_view Line = Head.substr(0, Head.find("\r\n"));
  Head.remove_prefix(std::min(Head.size(), Line.size() + 2));
  if (Line.size() < 12 || Line.substr(0, 7) != "HTTP/1." ||
      !std::isdigit(static_cast<unsigned char>(Line[7])) || Line[8] != ' ' ||
      (Line.size() > 12 && Line[12] != ' ')) {
    return fail<std::unique_ptr<IncomingResponse>>(
        HttpErrorKind::HttpProtocolError);
  }
  uint32_t StatusCode = 0;
  for (size_t I = 9; I < 12; ++I) {
    if (!std::isdigit(static_cast<unsigned char>(Line[I]))) {
      return fail<std::unique_ptr<IncomingResponse>>(
          HttpErrorKind::HttpProtocolError);
    }
    StatusCode = StatusCode * 10 + static_cast<uint32_t>(Line[I] - '0');
  }
  if (StatusCode < 100) {
    return fail<std::unique_ptr<IncomingResponse>>(
        HttpErrorKind::HttpProtocolError);
  }
  auto Response = std::make_unique<IncomingResponse>();
  Response->StatusCode = static_cast<uint16_t>(StatusCode);
  if (!parseFields(Head, Response->Headers)) {
    return fail<std::unique_ptr<IncomingResponse>>(
        HttpErrorKind::HttpProtocolError);
  }
  Response->Body = std::make_unique<IncomingBody>();
  const bool HasBody = !IsHeadRequest && StatusCode >= 200 &&
                       StatusCode != 204 && StatusCode != 304;
  if (HasBody) {
    if (auto Framed = Response->Body->setFraming(Response->Headers, true);
        !Framed) {
      return fail<std::unique_ptr<IncomingResponse>>(std::move(Framed.error()));
    }
  }
  // What frames the message is the host's: the guest gets the rest.
  Response->Headers.removeForbidden();
  Response->Headers.IsImmutable = true;
  return HttpResult<std::unique_ptr<IncomingResponse>>(std::move(Response));
}

HttpResult<std::unique_ptr<IncomingRequest>>
decodeHttp11Request(std::string_view Head, bool &IsWaiting) {
  // The request line: a method, a target and the version.
  const std::string_view Line = Head.substr(0, Head.find("\r\n"));
  Head.remove_prefix(std::min(Head.size(), Line.size() + 2));
  const auto MethodEnd = Line.find(' ');
  const auto TargetEnd = Line.rfind(' ');
  if (MethodEnd == std::string_view::npos || TargetEnd == MethodEnd) {
    return fail<std::unique_ptr<IncomingRequest>>(
        HttpErrorKind::HttpProtocolError);
  }
  const std::string_view MethodName = Line.substr(0, MethodEnd);
  std::string_view Target =
      Line.substr(MethodEnd + 1, TargetEnd - MethodEnd - 1);
  const std::string_view Version = Line.substr(TargetEnd + 1);
  if (!isToken(MethodName) ||
      (Version != "HTTP/1.1" && Version != "HTTP/1.0")) {
    return fail<std::unique_ptr<IncomingRequest>>(
        HttpErrorKind::HttpProtocolError);
  }
  auto Request = std::make_unique<IncomingRequest>();
  Request->ReqMethod = Method::parse(MethodName);
  Request->IsHttp10 = Version == "HTTP/1.0";
  if (!parseFields(Head, Request->Headers)) {
    return fail<std::unique_ptr<IncomingRequest>>(
        HttpErrorKind::HttpProtocolError);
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
  } else if (!Target.empty() && (Target.front() == '/' ||
                                 (Target == "*" && Request->ReqMethod.Kind ==
                                                       MethodKind::Options))) {
    Request->PathWithQuery = std::string(Target);
  } else {
    return fail<std::unique_ptr<IncomingRequest>>(
        HttpErrorKind::HttpRequestUriInvalid);
  }
  if (Target != "*" &&
      !RequestHead::isValidPathWithQuery(*Request->PathWithQuery)) {
    return fail<std::unique_ptr<IncomingRequest>>(
        HttpErrorKind::HttpRequestUriInvalid);
  }
  // One `Host` field names the host, unless the target does; neither names
  // a user.
  const auto Hosts = Request->Headers.get("host");
  if (Hosts.size() != 1) {
    return fail<std::unique_ptr<IncomingRequest>>(
        HttpErrorKind::HttpRequestUriInvalid);
  }
  const std::string HostField(Hosts[0].begin(), Hosts[0].end());
  for (const std::string *Named :
       {&HostField, Authority ? &*Authority : &HostField}) {
    if (Named->find('@') != std::string::npos ||
        !RequestHead::isValidAuthority(*Named)) {
      return fail<std::unique_ptr<IncomingRequest>>(
          HttpErrorKind::HttpRequestUriInvalid);
    }
  }
  if (!Authority) {
    Authority = HostField;
  }
  Request->Authority = std::move(Authority);
  Request->ReqScheme.emplace();
  Request->Body = std::make_unique<IncomingBody>();
  if (auto Framed = Request->Body->setFraming(Request->Headers, false);
      !Framed) {
    return fail<std::unique_ptr<IncomingRequest>>(std::move(Framed.error()));
  }
  const auto Expectation = Request->Headers.getFirst("expect");
  IsWaiting = Expectation && isSameToken(*Expectation, "100-continue") &&
              Request->Body->Status != IncomingBodyState::Ended;
  // What frames the message is the host's: the guest gets the rest.
  Request->Headers.removeForbidden();
  Request->Headers.IsImmutable = true;
  return HttpResult<std::unique_ptr<IncomingRequest>>(std::move(Request));
}

std::string encodeHttp11Response(uint16_t StatusCode, const Fields &Headers,
                                 std::optional<uint64_t> Length,
                                 bool IsChunked) {
  // The reason of the statuses a client is most likely to show.
  std::string_view Reason;
  switch (StatusCode) {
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
  std::string Head = "HTTP/1.1 " + std::to_string(StatusCode) + " ";
  Head += Reason;
  Head += "\r\n";
  // Length fields that agree say one thing: one of them goes out.
  bool HasLength = false;
  for (const auto &[Name, Value] : Headers.Entries) {
    if (isSameToken(Name, "content-length")) {
      if (HasLength) {
        continue;
      }
      HasLength = true;
    }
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

std::chrono::steady_clock::time_point
getHttpDeadline(std::optional<uint64_t> Timeout) noexcept {
  return getSteadyDeadline(Timeout.value_or(DefaultTimeout));
}

Expect<HttpResult<std::shared_ptr<Connection>>>
sendHttp11(Runtime::Component::CallingFrame &Frame, const RequestHead &Request,
           std::optional<uint64_t> Length, const RequestOptions &Options,
           const std::function<bool()> &Stop) {
  std::string HostName;
  uint16_t Port = 80;
  auto Head = encodeHttp11Request(Request, Length, HostName, Port);
  if (!Head) {
    return fail<std::shared_ptr<Connection>>(std::move(Head.error()));
  }
  // The time to connect covers the handshake of a TLS session and the head.
  const auto Until = getHttpDeadline(Options.ConnectTimeout);
  EXPECTED_TRY(auto Node, connectTo(Frame, HostName, Port, Until, Stop));
  if (!Node) {
    return fail<std::shared_ptr<Connection>>(std::move(Node.error()));
  }
  auto Conn = std::make_shared<Connection>(std::move(*Node));
  if (Request.isHttps()) {
    if (!Conn->startTls(HostName)) {
      return fail<std::shared_ptr<Connection>>(
          HttpError(HttpErrorKind::DnsError, "invalid dns name"));
    }
    EXPECTED_TRY(auto Shaken, connHandshake(Frame, *Conn, Until, Stop));
    if (!Shaken) {
      return fail<std::shared_ptr<Connection>>(
          getTlsError(Shaken.error(), *Conn));
    }
  }
  EXPECTED_TRY(auto Sent,
               connSend(Frame, *Conn,
                        Span<const uint8_t>(
                            reinterpret_cast<const uint8_t *>(Head->data()),
                            Head->size()),
                        Until, Stop));
  if (!Sent) {
    return fail<std::shared_ptr<Connection>>(
        Sent.error() == __WASI_ERRNO_TIMEDOUT
            ? HttpErrorKind::ConnectionTimeout
            : HttpErrorKind::ConnectionTerminated);
  }
  return HttpResult<std::shared_ptr<Connection>>(std::move(Conn));
}

Expect<HttpResult<std::unique_ptr<IncomingResponse>>>
receiveHttp11(Runtime::Component::CallingFrame &Frame,
              std::shared_ptr<Connection> Conn, bool IsHeadRequest,
              const RequestOptions &Options,
              std::chrono::steady_clock::time_point FirstByte,
              const std::function<bool()> &Stop, std::string &Head) {
  std::vector<uint8_t> Buffer(16384);
  uint32_t NumInterim = 0;
  while (true) {
    // The head ends at the first empty line.
    auto End = Head.find("\r\n\r\n");
    while (End == std::string::npos) {
      if (Head.size() > MaxSectionSize) {
        return fail<std::unique_ptr<IncomingResponse>>(
            HttpErrorKind::HttpResponseHeaderSectionSize);
      }
      // The time for the first byte ends whatever arrived meanwhile.
      if (std::chrono::steady_clock::now() >= FirstByte) {
        return fail<std::unique_ptr<IncomingResponse>>(
            HttpErrorKind::ConnectionReadTimeout);
      }
      EXPECTED_TRY(auto Read, connRecv(Frame, *Conn, Buffer, FirstByte, Stop));
      if (!Read) {
        return fail<std::unique_ptr<IncomingResponse>>(
            getTransferError(Read.error()));
      }
      if (*Read == 0) {
        return fail<std::unique_ptr<IncomingResponse>>(
            HttpErrorKind::HttpResponseIncomplete);
      }
      const size_t From = Head.size() < 3 ? 0 : Head.size() - 3;
      Head.append(reinterpret_cast<const char *>(Buffer.data()), *Read);
      End = Head.find("\r\n\r\n", From);
    }
    auto Response = decodeHttp11Response(
        std::string_view(Head).substr(0, End + 4), IsHeadRequest);
    if (!Response) {
      return Response;
    }
    Head.erase(0, End + 4);
    const uint16_t StatusCode = (*Response)->StatusCode;
    if (StatusCode == 101) {
      return fail<std::unique_ptr<IncomingResponse>>(
          HttpErrorKind::HttpUpgradeFailed);
    }
    // An interim response precedes the one the request gets.
    if (StatusCode < 200) {
      if (++NumInterim > MaxInterimResponses) {
        return fail<std::unique_ptr<IncomingResponse>>(
            HttpErrorKind::HttpProtocolError);
      }
      continue;
    }
    IncomingBody &Body = *(*Response)->Body;
    Body.BetweenBytes = Options.BetweenBytesTimeout.value_or(DefaultTimeout);
    Body.Deadline = getSteadyDeadline(Body.BetweenBytes);
    Body.decode(Span<const uint8_t>(
        reinterpret_cast<const uint8_t *>(Head.data()), Head.size()));
    if (Body.Status != IncomingBodyState::Ended && !Body.Failure) {
      Body.Conn = std::move(Conn);
    }
    return Response;
  }
}

} // namespace WasiComponent
} // namespace Host

namespace Runtime {
namespace Component {

namespace {

// The form of the payload of a case of `error-code`.
enum class PayloadKind : uint8_t {
  None,
  DnsError,
  TlsAlertReceived,
  OptionU64,
  OptionU32,
  OptionFieldSize,
  FieldSize,
  OptionString,
};

// The label and the payload of each case of `error-code`, in order.
constexpr std::pair<const char *, PayloadKind> ErrorCases[] = {
    {"DNS-timeout", PayloadKind::None},
    {"DNS-error", PayloadKind::DnsError},
    {"destination-not-found", PayloadKind::None},
    {"destination-unavailable", PayloadKind::None},
    {"destination-IP-prohibited", PayloadKind::None},
    {"destination-IP-unroutable", PayloadKind::None},
    {"connection-refused", PayloadKind::None},
    {"connection-terminated", PayloadKind::None},
    {"connection-timeout", PayloadKind::None},
    {"connection-read-timeout", PayloadKind::None},
    {"connection-write-timeout", PayloadKind::None},
    {"connection-limit-reached", PayloadKind::None},
    {"TLS-protocol-error", PayloadKind::None},
    {"TLS-certificate-error", PayloadKind::None},
    {"TLS-alert-received", PayloadKind::TlsAlertReceived},
    {"HTTP-request-denied", PayloadKind::None},
    {"HTTP-request-length-required", PayloadKind::None},
    {"HTTP-request-body-size", PayloadKind::OptionU64},
    {"HTTP-request-method-invalid", PayloadKind::None},
    {"HTTP-request-URI-invalid", PayloadKind::None},
    {"HTTP-request-URI-too-long", PayloadKind::None},
    {"HTTP-request-header-section-size", PayloadKind::OptionU32},
    {"HTTP-request-header-size", PayloadKind::OptionFieldSize},
    {"HTTP-request-trailer-section-size", PayloadKind::OptionU32},
    {"HTTP-request-trailer-size", PayloadKind::FieldSize},
    {"HTTP-response-incomplete", PayloadKind::None},
    {"HTTP-response-header-section-size", PayloadKind::OptionU32},
    {"HTTP-response-header-size", PayloadKind::FieldSize},
    {"HTTP-response-body-size", PayloadKind::OptionU64},
    {"HTTP-response-trailer-section-size", PayloadKind::OptionU32},
    {"HTTP-response-trailer-size", PayloadKind::FieldSize},
    {"HTTP-response-transfer-coding", PayloadKind::OptionString},
    {"HTTP-response-content-coding", PayloadKind::OptionString},
    {"HTTP-response-timeout", PayloadKind::None},
    {"HTTP-upgrade-failed", PayloadKind::None},
    {"HTTP-protocol-error", PayloadKind::None},
    {"loop-detected", PayloadKind::None},
    {"configuration-error", PayloadKind::None},
    {"internal-error", PayloadKind::OptionString},
};

// The number of a payload in the width its field has.
template <typename T>
std::optional<T> getNumber(const std::optional<uint64_t> &Number) noexcept {
  if (!Number) {
    return std::nullopt;
  }
  return static_cast<T>(*Number);
}

} // namespace

const char *Wit<Host::WasiComponent::HttpError>::getLabel(
    Host::WasiComponent::HttpErrorKind Kind) noexcept {
  return ErrorCases[static_cast<size_t>(Kind)].first;
}

ComponentValType
Wit<Host::WasiComponent::HttpError>::type(const TypeMinter &Mint) noexcept {
  WitVariant::Cases Cases;
  for (const auto &[Label, Kind] : ErrorCases) {
    std::optional<ComponentValType> Payload;
    switch (Kind) {
    case PayloadKind::None:
      break;
    case PayloadKind::DnsError:
      Payload = Host::WasiComponent::getDnsErrorPayloadType(Mint);
      break;
    case PayloadKind::TlsAlertReceived:
      Payload = Host::WasiComponent::getTlsAlertReceivedPayloadType(Mint);
      break;
    case PayloadKind::OptionU64:
      Payload = Wit<std::optional<uint64_t>>::type(Mint);
      break;
    case PayloadKind::OptionU32:
      Payload = Wit<std::optional<uint32_t>>::type(Mint);
      break;
    case PayloadKind::OptionFieldSize: {
      AST::Component::DefValType DefValTy;
      DefValTy.setOption(AST::Component::OptionTy{
          Host::WasiComponent::getFieldSizePayloadType(Mint)});
      Payload = Mint.defValType(std::move(DefValTy));
      break;
    }
    case PayloadKind::FieldSize:
      Payload = Host::WasiComponent::getFieldSizePayloadType(Mint);
      break;
    case PayloadKind::OptionString:
      Payload = Wit<std::optional<std::string>>::type(Mint);
      break;
    }
    Cases.emplace_back(Label, Payload);
  }
  return WitVariant::type(Mint, std::move(Cases));
}

Host::WasiComponent::HttpError
Wit<Host::WasiComponent::HttpError>::from(const ComponentValVariant &Val) {
  const auto &Variant = WitVariant::value(Val);
  Host::WasiComponent::HttpError Res(
      static_cast<Host::WasiComponent::HttpErrorKind>(Variant.Case));
  if (!Variant.Payload) {
    return Res;
  }
  auto TakeFieldSize = [&Res](const ComponentValVariant &Record) {
    const auto Parts = WitRecord::fields(Record);
    Res.Text = Wit<std::optional<std::string>>::from(Parts[0]);
    Res.Number = Wit<std::optional<uint32_t>>::from(Parts[1]);
  };
  switch (ErrorCases[Variant.Case].second) {
  case PayloadKind::None:
    break;
  case PayloadKind::DnsError: {
    const auto Parts = WitRecord::fields(*Variant.Payload);
    Res.Text = Wit<std::optional<std::string>>::from(Parts[0]);
    Res.Number = Wit<std::optional<uint16_t>>::from(Parts[1]);
    break;
  }
  case PayloadKind::TlsAlertReceived: {
    const auto Parts = WitRecord::fields(*Variant.Payload);
    Res.Number = Wit<std::optional<uint8_t>>::from(Parts[0]);
    Res.Text = Wit<std::optional<std::string>>::from(Parts[1]);
    break;
  }
  case PayloadKind::OptionU64:
    Res.Number = Wit<std::optional<uint64_t>>::from(*Variant.Payload);
    break;
  case PayloadKind::OptionU32:
    Res.Number = Wit<std::optional<uint32_t>>::from(*Variant.Payload);
    break;
  case PayloadKind::OptionFieldSize:
    if (const auto &Option = getComponentVal<OptionVal>(*Variant.Payload);
        Option.Value.has_value()) {
      TakeFieldSize(*Option.Value);
    }
    break;
  case PayloadKind::FieldSize:
    TakeFieldSize(*Variant.Payload);
    break;
  case PayloadKind::OptionString:
    Res.Text = Wit<std::optional<std::string>>::from(*Variant.Payload);
    break;
  }
  return Res;
}

ComponentValVariant Wit<Host::WasiComponent::HttpError>::into(
    Host::WasiComponent::HttpError &&Val) noexcept {
  const auto Case = static_cast<uint32_t>(Val.Kind);
  auto NewFieldSize = [&Val]() {
    return WitRecord::into(
        {Wit<std::optional<std::string>>::into(std::move(Val.Text)),
         Wit<std::optional<uint32_t>>::into(getNumber<uint32_t>(Val.Number))});
  };
  switch (ErrorCases[Case].second) {
  case PayloadKind::None:
    break;
  case PayloadKind::DnsError:
    return WitVariant::into(
        Case, WitRecord::into(
                  {Wit<std::optional<std::string>>::into(std::move(Val.Text)),
                   Wit<std::optional<uint16_t>>::into(
                       getNumber<uint16_t>(Val.Number))}));
  case PayloadKind::TlsAlertReceived:
    return WitVariant::into(
        Case,
        WitRecord::into(
            {Wit<std::optional<uint8_t>>::into(getNumber<uint8_t>(Val.Number)),
             Wit<std::optional<std::string>>::into(std::move(Val.Text))}));
  case PayloadKind::OptionU64:
    return WitVariant::into(
        Case, Wit<std::optional<uint64_t>>::into(std::move(Val.Number)));
  case PayloadKind::OptionU32:
    return WitVariant::into(Case, Wit<std::optional<uint32_t>>::into(
                                      getNumber<uint32_t>(Val.Number)));
  case PayloadKind::OptionFieldSize: {
    // A payload without a name and a size is given as none.
    OptionVal Option;
    if (Val.Text || Val.Number) {
      Option.Value = NewFieldSize();
    }
    return WitVariant::into(Case, makeComponentVal(std::move(Option)));
  }
  case PayloadKind::FieldSize:
    return WitVariant::into(Case, NewFieldSize());
  case PayloadKind::OptionString:
    return WitVariant::into(
        Case, Wit<std::optional<std::string>>::into(std::move(Val.Text)));
  }
  return WitVariant::into(Case);
}

} // namespace Component
} // namespace Runtime
} // namespace WasmEdge
