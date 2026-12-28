// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "experimental/expected.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Agent {

inline constexpr size_t MaxHeadBytes = 64 * 1024;
inline constexpr size_t MaxHeaderLines = 256;
inline constexpr size_t MaxChunkLineBytes = 1024;
inline constexpr size_t MaxSseEventBytes = 16 * 1024 * 1024;

struct Url {
  bool Tls = true;
  std::string Host;
  uint16_t Port = 443;
  std::string Path = "/";
};

cxx20::expected<Url, std::string> parseUrl(std::string_view Text);
bool isLoopbackHost(std::string_view Host) noexcept;

using HeaderList = std::vector<std::pair<std::string, std::string>>;

bool equalNoCase(std::string_view A, std::string_view B) noexcept;
/// Whether Text holds a control byte.
bool hasControl(std::string_view Text, bool AllowTab = false) noexcept;
/// Text without the spaces and tabs around it.
std::string_view trim(std::string_view Text) noexcept;
/// Parse digits only; false also when the value does not fit.
bool parseDecimal(std::string_view Text, uint64_t &Out) noexcept;
/// Parse hexadecimal digits only; false also when the value does not fit.
bool parseHex(std::string_view Text, uint64_t &Out) noexcept;
/// The value of the first header with this name.
std::optional<std::string_view> findHeader(const HeaderList &Headers,
                                           std::string_view Name) noexcept;

struct HttpRequest {
  std::string Method = "POST";
  Url Target;
  HeaderList Headers;
  std::string Body;
};

cxx20::expected<std::string, std::string>
encodeRequest(const HttpRequest &Request);

struct ResponseHead {
  uint16_t Status = 0;
  HeaderList Headers;

  std::optional<std::string_view> header(std::string_view Name) const noexcept;
};

class ResponseParser {
public:
  cxx20::expected<bool, std::string> feed(std::string_view In,
                                          std::string &BodyOut);
  bool hasHead() const noexcept { return HeadDone; }
  const ResponseHead &head() const noexcept { return Head; }
  cxx20::expected<void, std::string> finishAtClose(std::string &BodyOut);

private:
  enum class State {
    StatusLine,
    HeaderLines,
    ChunkSize,
    ChunkData,
    ChunkEnd,
    Trailers,
    LengthBody,
    CloseBody,
    Done
  };

  cxx20::expected<void, std::string> finishHead();
  cxx20::expected<void, std::string> parseStatus(std::string_view Line);
  cxx20::expected<void, std::string> parseHeader(std::string_view Line);

  State Cur = State::StatusLine;
  ResponseHead Head;
  bool HeadDone = false;
  std::string Line;
  size_t HeadBytes = 0;
  size_t HeaderCount = 0;
  uint64_t Remaining = 0;
};

struct SseEvent {
  std::string Event;
  std::string Data;
};

class SseParser {
public:
  cxx20::expected<void, std::string> feed(std::string_view In,
                                          std::vector<SseEvent> &Out);

private:
  cxx20::expected<void, std::string> onLine(std::vector<SseEvent> &Out);

  std::string Line;
  std::string Event;
  std::string Data;
  bool HasData = false;
  bool PrevCR = false;
  bool FirstLine = true;
};

} // namespace Agent
} // namespace WasmEdge
