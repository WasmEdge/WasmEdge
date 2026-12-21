// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "common/errcode.h"
#include "core/http.h"
#include "experimental/expected.hpp"
#include "system/wake.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace WasmEdge {
namespace Agent {

enum class WaitResult : uint8_t { Ready, Cancelled, Aborted };

/// How an exchange parks its caller until a socket is ready.
class IoWait {
public:
  virtual ~IoWait() noexcept = default;
  /// Park until Handle is ready, Until passes, a cancel, or an abort of the
  /// caller; Ready also covers Until passing.
  virtual WaitResult
  wait(uint64_t Handle, bool Write,
       std::chrono::steady_clock::time_point Until) noexcept = 0;
  /// Sticky: true from the first cancel on.
  virtual bool cancelled() const noexcept = 0;
  virtual std::optional<ErrCode> abortCode() const noexcept {
    return std::nullopt;
  }
};

/// The waiter of tests and plain threads: a poll on the handle and a wake.
class PollWait final : public IoWait {
public:
  static cxx20::expected<std::unique_ptr<PollWait>, std::string> create();

  WaitResult
  wait(uint64_t Handle, bool Write,
       std::chrono::steady_clock::time_point Until) noexcept override;
  bool cancelled() const noexcept override;
  /// Safe from any thread.
  void cancel() noexcept;

private:
  explicit PollWait(WakeSource W) noexcept : Wake(std::move(W)) {}

  WakeSource Wake;
  std::atomic<bool> Cancel{false};
};

struct HttpTimeouts {
  std::chrono::milliseconds Connect{10000};
  std::chrono::milliseconds Idle{120000};
  /// One whole exchange.
  std::chrono::milliseconds Total{3600000};
};

struct HttpFailure {
  enum class Kind : uint8_t {
    Resolve,
    Connect,
    Tls,
    Idle,
    TooLong,
    Deadline,
    Cancelled,
    Aborted,
    Closed,
    Protocol
  };
  Kind Case = Kind::Protocol;
  std::string Detail;
  /// Only for Aborted.
  std::optional<ErrCode> Code;
};

inline constexpr size_t MaxBodyBytes = 128 * 1024 * 1024;

/// One HTTP request and its response over a connection of its own.
class HttpExchange {
public:
  ~HttpExchange() noexcept;
  HttpExchange(const HttpExchange &) = delete;
  HttpExchange &operator=(const HttpExchange &) = delete;

  /// Connect, send Request, and return once the response head arrived.
  static cxx20::expected<std::unique_ptr<HttpExchange>, HttpFailure>
  start(const HttpRequest &Request, IoWait &Wait, HttpTimeouts Timeouts,
        std::optional<std::chrono::steady_clock::time_point> Deadline);

  const ResponseHead &head() const noexcept;
  /// The next body bytes, or std::nullopt at the end of the body.
  cxx20::expected<std::optional<std::string>, HttpFailure> read(IoWait &Wait);
  /// Idempotent; the destructor calls it.
  void close() noexcept;

private:
  struct State;
  explicit HttpExchange(std::unique_ptr<State> S) noexcept;

  std::unique_ptr<State> Impl;
};

} // namespace Agent
} // namespace WasmEdge
