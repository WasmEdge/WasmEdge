// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/http.h"

#include <algorithm>
#include <arpa/inet.h>
#include <limits>

namespace WasmEdge {
namespace Agent {

namespace {

using Err = cxx20::unexpected<std::string>;

Err fail(std::string_view Text) { return Err(std::string(Text)); }

char lower(char C) noexcept {
  return (C >= 'A' && C <= 'Z') ? static_cast<char>(C - 'A' + 'a') : C;
}

bool isControl(char C) noexcept {
  const auto U = static_cast<unsigned char>(C);
  return U < 0x20 || U == 0x7F;
}

// Append bytes of In from Pos up to and including the next LF to Line, but
// consume at most Cap bytes. Return true when the line is complete; the line
// end is then removed from Line.
bool takeLine(std::string_view In, size_t &Pos, std::string &Line, size_t Cap) {
  const size_t Window = std::min(In.size() - Pos, Cap);
  const size_t Nl = In.substr(Pos, Window).find('\n');
  const size_t End = Nl == std::string_view::npos ? Pos + Window : Pos + Nl;
  Line.append(In.data() + Pos, End - Pos);
  if (Nl == std::string_view::npos) {
    Pos += Window;
    return false;
  }
  Pos = End + 1;
  if (!Line.empty() && Line.back() == '\r') {
    Line.pop_back();
  }
  return true;
}

} // namespace

bool equalNoCase(std::string_view A, std::string_view B) noexcept {
  if (A.size() != B.size()) {
    return false;
  }
  for (size_t I = 0; I < A.size(); ++I) {
    if (lower(A[I]) != lower(B[I])) {
      return false;
    }
  }
  return true;
}

bool hasControl(std::string_view Text, bool AllowTab) noexcept {
  return std::any_of(Text.begin(), Text.end(), [AllowTab](char C) {
    return isControl(C) && !(AllowTab && C == '\t');
  });
}

std::string_view trim(std::string_view Text) noexcept {
  while (!Text.empty() && (Text.front() == ' ' || Text.front() == '\t')) {
    Text.remove_prefix(1);
  }
  while (!Text.empty() && (Text.back() == ' ' || Text.back() == '\t')) {
    Text.remove_suffix(1);
  }
  return Text;
}

bool parseDecimal(std::string_view Text, uint64_t &Out) noexcept {
  if (Text.empty()) {
    return false;
  }
  uint64_t Value = 0;
  for (char C : Text) {
    if (C < '0' || C > '9') {
      return false;
    }
    const auto Digit = static_cast<uint64_t>(C - '0');
    if (Value > (std::numeric_limits<uint64_t>::max() - Digit) / 10) {
      return false;
    }
    Value = Value * 10 + Digit;
  }
  Out = Value;
  return true;
}

bool parseHex(std::string_view Text, uint64_t &Out) noexcept {
  if (Text.empty()) {
    return false;
  }
  uint64_t Value = 0;
  for (const char C : Text) {
    unsigned Digit = 0;
    if (C >= '0' && C <= '9') {
      Digit = static_cast<unsigned>(C - '0');
    } else if (lower(C) >= 'a' && lower(C) <= 'f') {
      Digit = static_cast<unsigned>(lower(C) - 'a') + 10;
    } else {
      return false;
    }
    if (Value > (std::numeric_limits<uint64_t>::max() >> 4)) {
      return false;
    }
    Value = (Value << 4) | Digit;
  }
  Out = Value;
  return true;
}

std::optional<std::string_view> findHeader(const HeaderList &Headers,
                                           std::string_view Name) noexcept {
  for (const auto &[Key, Value] : Headers) {
    if (equalNoCase(Key, Name)) {
      return std::string_view(Value);
    }
  }
  return std::nullopt;
}

cxx20::expected<Url, std::string> parseUrl(std::string_view Text) {
  Url Out;
  if (Text.substr(0, 8) == "https://") {
    Out.Tls = true;
    Out.Port = 443;
    Text.remove_prefix(8);
  } else if (Text.substr(0, 7) == "http://") {
    Out.Tls = false;
    Out.Port = 80;
    Text.remove_prefix(7);
  } else {
    return fail("the URL scheme must be http or https");
  }
  for (char C : Text) {
    if (static_cast<unsigned char>(C) < 0x21 || C == 0x7F) {
      return fail("the URL holds a control or space byte");
    }
    if (C == '#') {
      return fail("the URL holds a fragment");
    }
  }
  const size_t AuthEnd = Text.find_first_of("/?");
  std::string_view Auth = Text.substr(0, AuthEnd);
  if (AuthEnd == std::string_view::npos) {
    Out.Path = "/";
  } else if (Text[AuthEnd] == '?') {
    Out.Path = "/" + std::string(Text.substr(AuthEnd));
  } else {
    Out.Path = std::string(Text.substr(AuthEnd));
  }
  if (Auth.find('@') != std::string_view::npos) {
    return fail("the URL holds user info");
  }
  std::string_view PortText;
  bool HasPort = false;
  if (!Auth.empty() && Auth.front() == '[') {
    const size_t Close = Auth.find(']');
    if (Close == std::string_view::npos) {
      return fail("the URL holds an unclosed IPv6 literal");
    }
    Out.Host = std::string(Auth.substr(1, Close - 1));
    in6_addr Addr;
    if (inet_pton(AF_INET6, Out.Host.c_str(), &Addr) != 1) {
      return fail("the URL holds a bad IPv6 literal");
    }
    Auth.remove_prefix(Close + 1);
    if (!Auth.empty()) {
      if (Auth.front() != ':') {
        return fail("the URL holds bytes after the IPv6 literal");
      }
      HasPort = true;
      PortText = Auth.substr(1);
    }
  } else {
    const size_t Colon = Auth.find(':');
    Out.Host = std::string(Auth.substr(0, Colon));
    if (Colon != std::string_view::npos) {
      HasPort = true;
      PortText = Auth.substr(Colon + 1);
    }
  }
  if (Out.Host.empty()) {
    return fail("the URL has an empty host");
  }
  if (Out.Host.find_first_of("[]") != std::string::npos) {
    return fail("the URL holds a bad host");
  }
  if (HasPort) {
    uint64_t Port = 0;
    if (!parseDecimal(PortText, Port) || Port == 0 || Port > 65535) {
      return fail("the URL holds a bad port");
    }
    Out.Port = static_cast<uint16_t>(Port);
  }
  return Out;
}

bool isLoopbackHost(std::string_view Host) noexcept {
  if (equalNoCase(Host, "localhost")) {
    return true;
  }
  if (Host.empty() || Host.size() > 64) {
    return false;
  }
  const std::string Text(Host);
  in_addr V4;
  if (inet_pton(AF_INET, Text.c_str(), &V4) == 1) {
    return (ntohl(V4.s_addr) >> 24) == 127;
  }
  in6_addr V6;
  if (inet_pton(AF_INET6, Text.c_str(), &V6) == 1) {
    const auto *B = V6.s6_addr;
    bool ZeroPrefix = true;
    for (int I = 0; I < 10; ++I) {
      ZeroPrefix = ZeroPrefix && B[I] == 0;
    }
    if (!ZeroPrefix) {
      return false;
    }
    if (B[10] == 0 && B[11] == 0) {
      bool ZeroMid = B[12] == 0 && B[13] == 0 && B[14] == 0;
      return ZeroMid && B[15] == 1;
    }
    return B[10] == 0xFF && B[11] == 0xFF && B[12] == 127;
  }
  return false;
}

cxx20::expected<std::string, std::string>
encodeRequest(const HttpRequest &Request) {
  const Url &T = Request.Target;
  if (Request.Method.empty() || hasControl(Request.Method) ||
      Request.Method.find(' ') != std::string::npos) {
    return fail("the request method is not valid");
  }
  if (T.Host.empty() || hasControl(T.Host) ||
      T.Host.find_first_of(" /?#@[]") != std::string::npos) {
    return fail("the request host is not valid");
  }
  const std::string &Path = T.Path;
  if (Path.empty() || Path.front() != '/' || hasControl(Path) ||
      Path.find(' ') != std::string::npos) {
    return fail("the request path is not valid");
  }
  for (const auto &[Name, Value] : Request.Headers) {
    if (Name.empty() || hasControl(Name) ||
        Name.find_first_of(": ") != std::string::npos) {
      return fail("a request header name is not valid");
    }
    if (hasControl(Value, true)) {
      return fail("a request header value is not valid");
    }
  }
  std::string Out;
  Out += Request.Method + " " + Path + " HTTP/1.1\r\n";
  Out += "Host: ";
  if (T.Host.find(':') != std::string::npos) {
    Out += "[" + T.Host + "]";
  } else {
    Out += T.Host;
  }
  if (T.Port != (T.Tls ? 443 : 80)) {
    Out += ":" + std::to_string(T.Port);
  }
  Out += "\r\n";
  Out += "Content-Length: " + std::to_string(Request.Body.size()) + "\r\n";
  Out += "Connection: close\r\nUser-Agent: wasmedge-agent\r\n";
  for (const auto &[Name, Value] : Request.Headers) {
    Out += Name + ": " + Value + "\r\n";
  }
  Out += "\r\n";
  Out += Request.Body;
  return Out;
}

std::optional<std::string_view>
ResponseHead::header(std::string_view Name) const noexcept {
  return findHeader(Headers, Name);
}

cxx20::expected<void, std::string>
ResponseParser::parseStatus(std::string_view Text) {
  if ((Text.substr(0, 8) != "HTTP/1.0" && Text.substr(0, 8) != "HTTP/1.1") ||
      Text.size() < 12 || Text[8] != ' ') {
    return fail("the response status line is not valid");
  }
  uint64_t Status = 0;
  if (!parseDecimal(Text.substr(9, 3), Status) || Status < 100 ||
      Status > 599 || (Text.size() > 12 && Text[12] != ' ')) {
    return fail("the response status code is not valid");
  }
  Head = ResponseHead();
  Head.Status = static_cast<uint16_t>(Status);
  HeaderCount = 0;
  return {};
}

cxx20::expected<void, std::string>
ResponseParser::parseHeader(std::string_view Text) {
  if (++HeaderCount > MaxHeaderLines) {
    return fail("the response holds too many header lines");
  }
  const size_t Colon = Text.find(':');
  if (Colon == std::string_view::npos || Colon == 0) {
    return fail("a response header line is not valid");
  }
  const std::string_view Name = Text.substr(0, Colon);
  if (Name.find_first_of(" \t") != std::string_view::npos) {
    return fail("a response header name is not valid");
  }
  Head.Headers.emplace_back(std::string(Name),
                            std::string(trim(Text.substr(Colon + 1))));
  return {};
}

cxx20::expected<void, std::string> ResponseParser::finishHead() {
  if (Head.Status >= 100 && Head.Status < 200) {
    Cur = State::StatusLine;
    return {};
  }
  HeadDone = true;
  if (Head.Status == 204 || Head.Status == 304) {
    Cur = State::Done;
    return {};
  }
  if (auto TE = Head.header("transfer-encoding")) {
    std::string_view Last = *TE;
    const size_t Comma = Last.rfind(',');
    if (Comma != std::string_view::npos) {
      Last.remove_prefix(Comma + 1);
    }
    if (equalNoCase(trim(Last), "chunked")) {
      Cur = State::ChunkSize;
      return {};
    }
  }
  std::optional<uint64_t> Length;
  for (const auto &[Key, Value] : Head.Headers) {
    if (!equalNoCase(Key, "content-length")) {
      continue;
    }
    uint64_t Parsed = 0;
    if (!parseDecimal(Value, Parsed) || (Length && *Length != Parsed)) {
      return fail("the response Content-Length is not valid");
    }
    Length = Parsed;
  }
  if (Length) {
    Remaining = *Length;
    Cur = Remaining == 0 ? State::Done : State::LengthBody;
  } else {
    Cur = State::CloseBody;
  }
  return {};
}

cxx20::expected<bool, std::string> ResponseParser::feed(std::string_view In,
                                                        std::string &BodyOut) {
  size_t Pos = 0;
  while (Cur != State::Done && Pos < In.size()) {
    switch (Cur) {
    case State::StatusLine:
    case State::HeaderLines:
    case State::Trailers: {
      const size_t Start = Pos;
      const bool Complete =
          takeLine(In, Pos, Line, MaxHeadBytes - HeadBytes + 1);
      HeadBytes += Pos - Start;
      if (HeadBytes > MaxHeadBytes) {
        return fail("the response head is too large");
      }
      if (!Complete) {
        break;
      }
      const std::string Text = std::move(Line);
      Line.clear();
      if (Cur == State::StatusLine) {
        if (auto Res = parseStatus(Text); !Res) {
          return cxx20::unexpected(Res.error());
        }
        Cur = State::HeaderLines;
      } else if (Cur == State::HeaderLines) {
        if (Text.empty()) {
          if (auto Res = finishHead(); !Res) {
            return cxx20::unexpected(Res.error());
          }
        } else if (auto Res = parseHeader(Text); !Res) {
          return cxx20::unexpected(Res.error());
        }
      } else if (Text.empty()) {
        Cur = State::Done;
      }
      break;
    }
    case State::ChunkSize:
    case State::ChunkEnd: {
      const bool Complete =
          takeLine(In, Pos, Line, MaxChunkLineBytes + 1 - Line.size());
      if (Line.size() > MaxChunkLineBytes) {
        return fail("a chunk line is too long");
      }
      if (!Complete) {
        break;
      }
      const std::string Text = std::move(Line);
      Line.clear();
      if (Cur == State::ChunkEnd) {
        if (!Text.empty()) {
          return fail("a chunk is not followed by a line end");
        }
        Cur = State::ChunkSize;
        break;
      }
      const std::string_view Digits = Text;
      if (!parseHex(trim(Digits.substr(0, Digits.find(';'))), Remaining)) {
        return fail("a chunk size is not valid");
      }
      Cur = Remaining == 0 ? State::Trailers : State::ChunkData;
      break;
    }
    case State::ChunkData:
    case State::LengthBody: {
      const size_t Avail = In.size() - Pos;
      const size_t N =
          Remaining < Avail ? static_cast<size_t>(Remaining) : Avail;
      BodyOut.append(In.data() + Pos, N);
      Pos += N;
      Remaining -= N;
      if (Remaining == 0) {
        Cur = Cur == State::ChunkData ? State::ChunkEnd : State::Done;
      }
      break;
    }
    case State::CloseBody:
      BodyOut.append(In.data() + Pos, In.size() - Pos);
      Pos = In.size();
      break;
    case State::Done:
      break;
    }
  }
  return Cur == State::Done;
}

cxx20::expected<void, std::string>
ResponseParser::finishAtClose(std::string &) {
  if (Cur == State::Done) {
    return {};
  }
  if (Cur == State::CloseBody) {
    Cur = State::Done;
    return {};
  }
  return fail("the connection closed before the response ended");
}

cxx20::expected<void, std::string>
SseParser::onLine(std::vector<SseEvent> &Out) {
  std::string_view Text = Line;
  if (FirstLine) {
    FirstLine = false;
    if (Text.substr(0, 3) == "\xEF\xBB\xBF") {
      Text.remove_prefix(3);
    }
  }
  if (Text.empty()) {
    if (HasData) {
      Out.push_back(
          {Event.empty() ? "message" : std::move(Event), std::move(Data)});
    }
    Event.clear();
    Data.clear();
    HasData = false;
  } else if (Text.front() != ':') {
    const size_t Colon = Text.find(':');
    const std::string_view Field = Text.substr(0, Colon);
    std::string_view Value;
    if (Colon != std::string_view::npos) {
      Value = Text.substr(Colon + 1);
      if (!Value.empty() && Value.front() == ' ') {
        Value.remove_prefix(1);
      }
    }
    if (Field == "event") {
      Event = std::string(Value);
    } else if (Field == "data") {
      if (HasData) {
        Data += '\n';
      }
      Data += Value;
      HasData = true;
    }
  }
  Line.clear();
  if (Event.size() + Data.size() > MaxSseEventBytes) {
    return fail("an event is larger than 16 MiB");
  }
  return {};
}

cxx20::expected<void, std::string> SseParser::feed(std::string_view In,
                                                   std::vector<SseEvent> &Out) {
  for (char C : In) {
    if (PrevCR) {
      PrevCR = false;
      if (C == '\n') {
        continue;
      }
    }
    if (C == '\r' || C == '\n') {
      PrevCR = C == '\r';
      if (auto Res = onLine(Out); !Res) {
        return Res;
      }
    } else {
      Line += C;
      if (Line.size() + Event.size() + Data.size() > MaxSseEventBytes) {
        return fail("an event is larger than 16 MiB");
      }
    }
  }
  return {};
}

} // namespace Agent
} // namespace WasmEdge
