// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#pragma once

#include "common/errcode.h"
#include "core/http.h"
#include "core/inference.h"
#include "core/models.h"
#include "core/net.h"
#include "core/provider.h"
#include "experimental/expected.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace WasmEdge {
namespace Agent {

/// One streamed chat call to a model provider.
class ChatCall {
public:
  ~ChatCall() noexcept;
  ChatCall(const ChatCall &) = delete;
  ChatCall &operator=(const ChatCall &) = delete;

  /// Prepares, sends, and returns after a 2xx head, or a RequestError.
  /// The deadline-ms of the request counts from CallStart.
  static cxx20::expected<std::unique_ptr<ChatCall>, RequestError>
  start(std::shared_ptr<const ModelHandle> Model, const ChatRequest &Request,
        IoWait &Wait, std::chrono::steady_clock::time_point CallStart,
        HttpTimeouts Timeouts = {});
  /// Blocks in Wait until chunks arrive, never empty, or std::nullopt once
  /// the outcome is ready.
  std::optional<std::vector<Chunk>> next(IoWait &Wait);
  /// Only after next() returned std::nullopt.
  cxx20::expected<Completion, GenerationError> outcome() const;
  /// Any thread. The owner wakes its own IoWait.
  void cancel() noexcept;
  /// The executor error when the wait was aborted.
  std::optional<ErrCode> abortCode() const noexcept;
  /// The freeform tools that the sent request offers as JSON tools, whose
  /// arguments hold the text as {"input":"..."}.
  const std::set<std::string> &wrappedTools() const noexcept;

private:
  /// A request that gave no 2xx head.
  struct Refusal {
    RequestError Error;
    /// The HTTP status, or 0 when no response arrived.
    uint16_t Status = 0;
    std::string Body;
    /// False when the body was cut off.
    bool Complete = false;
  };

  ChatCall() noexcept = default;

  /// Sends Request, prepared by Codec, and returns after a 2xx head.
  cxx20::expected<void, Refusal>
  send(PreparedRequest Request, IoWait &Wait, HttpTimeouts Timeouts,
       std::optional<std::chrono::steady_clock::time_point> Deadline);

  void end(cxx20::expected<Completion, GenerationError> Result) noexcept;
  void fail(const HttpFailure &Failure);

  std::shared_ptr<const ModelHandle> Model;
  std::unique_ptr<ProviderCodec> Codec;
  PreparedRequest Prepared;
  std::unique_ptr<StreamDecoder> Decoder;
  std::unique_ptr<HttpExchange> Exchange;
  SseParser Parser;
  bool SawEvent = false;
  std::optional<cxx20::expected<Completion, GenerationError>> Result;
  std::optional<ErrCode> Abort;
  std::atomic<bool> Cancel{false};
};

} // namespace Agent
} // namespace WasmEdge
