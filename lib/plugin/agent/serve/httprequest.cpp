// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "serve/httprequest.h"

#include "core/json.h"
#include "core/jsonread.h"

#include <algorithm>
#include <utility>

namespace WasmEdge {
namespace Agent {

namespace {

// The longest digit count that always fits in 64 bits.
constexpr size_t MaxLengthDigits = 19;

cxx20::unexpected<HttpReply> malformed(std::string_view Message) {
  return cxx20::unexpected(errorReply(400, "malformed_request", Message));
}

cxx20::unexpected<HttpReply> tooLarge() {
  return cxx20::unexpected(errorReply(
      413, "request_too_large", "the request body is larger than 16 MiB"));
}

bool isToken(std::string_view Text) noexcept {
  return !Text.empty() && std::all_of(Text.begin(), Text.end(), [](char C) {
    return (C >= '0' && C <= '9') || (C >= 'a' && C <= 'z') ||
           (C >= 'A' && C <= 'Z') ||
           (C != '\0' && std::string_view("!#$%&'*+-.^_`|~").find(C) !=
                             std::string_view::npos);
  });
}

// Append bytes of In up to and including the next LF to Line, but consume at
// most Cap bytes. Return true when the line is complete.
bool takeLine(std::string_view &In, std::string &Line, size_t Cap) {
  const std::string_view Window = In.substr(0, Cap);
  const size_t Nl = Window.find('\n');
  const bool Complete = Nl != std::string_view::npos;
  const size_t Count = Complete ? Nl + 1 : Window.size();
  Line.append(Window.data(), Count);
  In.remove_prefix(Count);
  return Complete;
}

} // namespace

std::optional<std::string_view>
RequestHead::header(std::string_view Name) const noexcept {
  return findHeader(Headers, Name);
}

HttpReply errorReply(uint16_t Status, std::string_view Code,
                     std::string_view Message,
                     std::optional<std::string_view> Param) {
  JsonWriter Json;
  Json.beginObject().key("error").beginObject();
  Json.key("message").string(Message);
  Json.key("type").string(Status < 500 ? "invalid_request_error"
                                       : "server_error");
  Json.key("param");
  if (Param) {
    Json.string(*Param);
  } else {
    Json.null();
  }
  Json.key("code").string(Code);
  Json.endObject().endObject();
  HttpReply Reply;
  Reply.Status = Status;
  Reply.Headers.emplace_back("x-should-retry", "false");
  Reply.Body = Json.take();
  return Reply;
}

bool RequestParser::expectsContinue() const noexcept {
  const auto Expect = Head.header("expect");
  return HeadDone && !OldVersion && Expect &&
         equalNoCase(*Expect, "100-continue");
}

std::string RequestParser::takeBody() noexcept {
  return std::exchange(Body, std::string());
}

cxx20::expected<void, HttpReply>
RequestParser::parseRequestLine(std::string_view Text) {
  const size_t First = Text.find(' ');
  const size_t Last = Text.rfind(' ');
  if (First == std::string_view::npos || First == Last) {
    return malformed("the request line is not valid");
  }
  const std::string_view Method = Text.substr(0, First);
  const std::string_view Target = Text.substr(First + 1, Last - First - 1);
  const std::string_view Version = Text.substr(Last + 1);
  if (!isToken(Method)) {
    return malformed("the request method is not valid");
  }
  if (Target.empty() || Target.front() != '/' || hasControl(Target) ||
      Target.find(' ') != std::string_view::npos) {
    return malformed("the request target is not a path");
  }
  if (Version != "HTTP/1.1" && Version != "HTTP/1.0") {
    return malformed("the HTTP version is not 1.0 or 1.1");
  }
  OldVersion = Version == "HTTP/1.0";
  Head.Method = std::string(Method);
  Head.Path = std::string(Target.substr(0, Target.find('?')));
  return {};
}

cxx20::expected<void, HttpReply>
RequestParser::parseHeader(std::string_view Text) {
  if (++HeaderCount > MaxHeaderLines) {
    return cxx20::unexpected(errorReply(
        431, "head_too_large", "the request holds too many header lines"));
  }
  const size_t Colon = Text.find(':');
  if (Colon == std::string_view::npos || !isToken(Text.substr(0, Colon))) {
    return malformed("a header line is not valid");
  }
  const std::string_view Value = trim(Text.substr(Colon + 1));
  if (hasControl(Value, true)) {
    return malformed("a header value holds a control byte");
  }
  if (Cur == State::HeaderLines) {
    Head.Headers.emplace_back(std::string(Text.substr(0, Colon)),
                              std::string(Value));
  }
  return {};
}

cxx20::expected<void, HttpReply> RequestParser::finishHead() {
  size_t Hosts = 0;
  bool HasCoding = false;
  bool KnownCoding = true;
  std::optional<uint64_t> Length;
  for (const auto &[Name, Value] : Head.Headers) {
    if (equalNoCase(Name, "host")) {
      ++Hosts;
    } else if (equalNoCase(Name, "transfer-encoding")) {
      KnownCoding = !HasCoding && equalNoCase(Value, "chunked");
      HasCoding = true;
    } else if (equalNoCase(Name, "content-length")) {
      uint64_t Parsed = 0;
      if (Value.size() > MaxLengthDigits || !parseDecimal(Value, Parsed)) {
        return malformed("the Content-Length is not valid");
      }
      if (Length && *Length != Parsed) {
        return malformed("the request has two lengths");
      }
      Length = Parsed;
    }
  }
  if (Hosts > 1 || (Hosts == 0 && !OldVersion)) {
    return malformed("the request needs one Host header");
  }
  if (HasCoding && (Length || OldVersion)) {
    return malformed("the form of the request body is not clear");
  }
  HeadDone = true;
  if (HasCoding) {
    if (!KnownCoding) {
      return cxx20::unexpected(errorReply(
          501, "not_implemented", "the only known transfer coding is chunked"));
    }
    Cur = State::ChunkSize;
    return {};
  }
  Remaining = Length.value_or(0);
  if (Remaining > MaxJsonBytes) {
    return tooLarge();
  }
  Cur = Remaining == 0 ? State::Done : State::LengthBody;
  return {};
}

cxx20::expected<void, HttpReply>
RequestParser::onHeadLine(std::string_view Text) {
  if (Cur == State::RequestLine) {
    if (auto Res = parseRequestLine(Text); !Res) {
      return Res;
    }
    Cur = State::HeaderLines;
    return {};
  }
  if (!Text.empty()) {
    return parseHeader(Text);
  }
  if (Cur == State::HeaderLines) {
    return finishHead();
  }
  Cur = State::Done;
  return {};
}

cxx20::expected<void, HttpReply>
RequestParser::onChunkLine(std::string_view Text) {
  if (Cur == State::ChunkEnd) {
    if (!Text.empty()) {
      return malformed("a chunk is not followed by a line end");
    }
    Cur = State::ChunkSize;
    return {};
  }
  std::string_view Digits = Text.substr(0, Text.find(';'));
  while (!Digits.empty() && (Digits.back() == ' ' || Digits.back() == '\t')) {
    Digits.remove_suffix(1);
  }
  uint64_t Size = 0;
  if (hasControl(Text, true) || !parseHex(Digits, Size)) {
    return malformed("a chunk size is not valid");
  }
  if (Size > MaxJsonBytes - Body.size()) {
    return tooLarge();
  }
  Remaining = Size;
  Cur = Size == 0 ? State::Trailers : State::ChunkData;
  if (Cur == State::Trailers) {
    HeadBytes = 0;
    HeaderCount = 0;
  }
  return {};
}

cxx20::expected<void, HttpReply> RequestParser::feed(std::string_view In) {
  while (Cur != State::Done && !In.empty()) {
    if (Cur == State::ChunkData || Cur == State::LengthBody) {
      const std::string_view Piece = In.substr(
          0, static_cast<size_t>(std::min<uint64_t>(Remaining, In.size())));
      Body += Piece;
      In.remove_prefix(Piece.size());
      Remaining -= Piece.size();
      if (Remaining == 0) {
        Cur = Cur == State::ChunkData ? State::ChunkEnd : State::Done;
      }
      continue;
    }
    const bool InChunk = Cur == State::ChunkSize || Cur == State::ChunkEnd;
    const size_t Used = InChunk ? Line.size() : HeadBytes;
    const size_t Limit = InChunk ? MaxChunkLineBytes : MaxHeadBytes;
    const size_t Before = In.size();
    const bool Complete = takeLine(In, Line, Limit - Used + 1);
    const size_t Total = Used + (Before - In.size());
    if (Total > Limit) {
      if (InChunk) {
        return malformed("a chunk line is too long");
      }
      return cxx20::unexpected(errorReply(
          431, "head_too_large", "the request head is larger than 64 KiB"));
    }
    if (!InChunk) {
      HeadBytes = Total;
    }
    if (!Complete) {
      break;
    }
    const std::string Text = std::exchange(Line, std::string());
    if (Text.size() < 2 || Text[Text.size() - 2] != '\r') {
      return malformed("a line does not end with CR and LF");
    }
    const auto Bare = std::string_view(Text).substr(0, Text.size() - 2);
    if (auto Res = InChunk ? onChunkLine(Bare) : onHeadLine(Bare); !Res) {
      return Res;
    }
  }
  return {};
}

} // namespace Agent
} // namespace WasmEdge
