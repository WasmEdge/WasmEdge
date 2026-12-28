// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "core/http.h"
#include "experimental/expected.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace WasmEdge {
namespace Agent {

struct RequestHead {
  std::string Method;
  /// The path without the query.
  std::string Path;
  HeaderList Headers;

  std::optional<std::string_view> header(std::string_view Name) const noexcept;
};

/// A whole answer with a JSON body.
struct HttpReply {
  uint16_t Status = 200;
  HeaderList Headers;
  std::string Body;
};

HttpReply errorReply(uint16_t Status, std::string_view Code,
                     std::string_view Message,
                     std::optional<std::string_view> Param = std::nullopt);

/// Parses the one request of a connection.
class RequestParser {
public:
  /// Takes bytes; the error is a reply with 400, 413, 431 or 501 and ends the
  /// parser. Bytes after the request are dropped.
  cxx20::expected<void, HttpReply> feed(std::string_view In);
  /// Also true when feed failed after a well-formed head.
  bool hasHead() const noexcept { return HeadDone; }
  bool done() const noexcept { return Cur == State::Done; }
  /// Whether the client waits for 100 Continue before it sends the body.
  bool expectsContinue() const noexcept;
  const RequestHead &head() const noexcept { return Head; }
  std::string takeBody() noexcept;

private:
  enum class State : uint8_t {
    RequestLine,
    HeaderLines,
    ChunkSize,
    ChunkData,
    ChunkEnd,
    Trailers,
    LengthBody,
    Done
  };

  cxx20::expected<void, HttpReply> onHeadLine(std::string_view Text);
  cxx20::expected<void, HttpReply> onChunkLine(std::string_view Text);
  cxx20::expected<void, HttpReply> parseRequestLine(std::string_view Text);
  cxx20::expected<void, HttpReply> parseHeader(std::string_view Text);
  cxx20::expected<void, HttpReply> finishHead();

  State Cur = State::RequestLine;
  RequestHead Head;
  bool HeadDone = false;
  bool OldVersion = false;
  std::string Line;
  size_t HeadBytes = 0;
  size_t HeaderCount = 0;
  uint64_t Remaining = 0;
  std::string Body;
};

} // namespace Agent
} // namespace WasmEdge
