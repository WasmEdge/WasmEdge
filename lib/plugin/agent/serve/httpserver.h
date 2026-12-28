// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "experimental/expected.hpp"
#include "serve/httprequest.h"
#include "system/wake.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace WasmEdge {
namespace Agent {

/// The answer of one request: one reply, or a stream that finish ends. Safe
/// from any thread, also after the server is destroyed; each call wakes the
/// socket thread. A call after the end or after the client left does nothing.
class Responder {
public:
  Responder(const Responder &) = delete;
  Responder &operator=(const Responder &) = delete;

  void reply(HttpReply Reply);
  /// Send the head of a text/event-stream answer.
  void startStream();
  /// Queue whole events of the stream; never waits for the client. The server
  /// can put a comment line between two calls.
  void write(std::string Bytes);
  void finish();
  /// True once the client is gone or was dropped.
  bool gone() const noexcept;

private:
  friend class HttpServer;

  enum class Phase : uint8_t { Waiting, Streaming, Finished, Gone };

  Responder(std::shared_ptr<WakeSource> W, size_t Limit) noexcept
      : Wake(std::move(W)), MaxUnread(Limit) {}

  /// Give the queued bytes to Out if it is empty. Finished means that Out holds
  /// the end of the answer.
  Phase take(std::string &Out);
  /// Note the bytes that the socket thread still holds; true when it has to
  /// come back for more.
  bool hold(size_t Bytes) noexcept;
  /// Give up on the client; false when the answer was complete before.
  bool abandon() noexcept;

  const std::shared_ptr<WakeSource> Wake;
  const size_t MaxUnread;
  mutable std::mutex Mutex;
  Phase Cur = Phase::Waiting;
  std::string Queue;
  size_t Held = 0;
};

/// What the server serves. All calls come from the socket thread, without a
/// lock of the server.
class RequestHandler {
public:
  virtual ~RequestHandler() noexcept = default;
  /// After the head, before the body. A value refuses the request.
  virtual std::optional<HttpReply> onHead(const RequestHead &Head) = 0;
  virtual void onRequest(const RequestHead &Head, std::string Body,
                         std::shared_ptr<Responder> To) = 0;
  /// The client left before its answer was complete.
  virtual void onGone(const std::shared_ptr<Responder> &To) = 0;
  /// Called in each round; gives the time of the next call it needs.
  virtual std::optional<std::chrono::steady_clock::time_point>
  onTimer(std::chrono::steady_clock::time_point Now) = 0;
};

struct ServeAddress {
  /// A name or an IP address without brackets.
  std::string Host;
  uint16_t Port = 0;
};

struct ServerLimits {
  std::chrono::milliseconds Head{30000};
  /// The time without a new byte of the body.
  std::chrono::milliseconds Body{30000};
  /// The time in which the client takes no byte of the answer.
  std::chrono::milliseconds Stall{30000};
  /// The time after which a quiet stream gets a comment line.
  std::chrono::milliseconds Silence{15000};
  size_t Connections = 64;
  size_t Unread = 16 * 1024 * 1024;
};

/// Whether each address of the host is a loopback address, or why the host did
/// not resolve. HttpServer::listen checks the addresses that it binds itself.
cxx20::expected<bool, std::string> isLoopback(const ServeAddress &Address);

/// An HTTP/1.1 server with one request for each connection.
class HttpServer {
public:
  static cxx20::expected<std::unique_ptr<HttpServer>, std::string>
  listen(const ServeAddress &Address, bool LoopbackOnly, ServerLimits Limits);
  /// Closes at once, as close does.
  ~HttpServer() noexcept;
  HttpServer(const HttpServer &) = delete;
  HttpServer &operator=(const HttpServer &) = delete;

  /// The address that is bound. Its Host is an IP address, also when listen
  /// got a name.
  const ServeAddress &address() const noexcept;
  /// Start the socket thread, once. Handler has to live until close returns.
  void start(RequestHandler &Handler);
  /// Start a new round, and so a call of onTimer. Safe from any thread.
  void wake() const noexcept;
  /// Close the listening socket. Safe from any thread.
  void stopAccepting() noexcept;
  /// Send what is left for at most Until, then join the thread. An answer
  /// without an end is cut there, without onGone. Not for the socket thread,
  /// and not under a lock that the handler takes.
  void close(std::chrono::steady_clock::time_point Until) noexcept;

private:
  struct Impl;
  explicit HttpServer(std::unique_ptr<Impl> I) noexcept;

  std::unique_ptr<Impl> Self;
};

} // namespace Agent
} // namespace WasmEdge
