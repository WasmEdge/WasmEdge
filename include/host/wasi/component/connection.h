// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/component/connection.h - HTTP connections ------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the connections of the 0.2 and 0.3 HTTP hosts: a
/// non-blocking socket, under TLS for `https` when the system has OpenSSL.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/span.h"
#include "host/wasi/component/node.h"
#include "host/wasi/error.h"
#include "host/wasi/vinode.h"
#include "runtime/component/callingframe.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

/// Why the TLS session of a connection failed.
struct TlsFailure {
  enum Kind : uint8_t { None, Certificate, Alert, Protocol };
  Kind Case = None;
  /// The alert the peer sent.
  uint8_t AlertId = 0;
};

/// A connection: its transfers never block, and report AGAIN for one that
/// waits for the socket.
class Connection {
public:
  explicit Connection(std::shared_ptr<WASI::VINode> N) noexcept;
  ~Connection() noexcept;
  Connection(const Connection &) = delete;
  Connection &operator=(const Connection &) = delete;

  /// Whether TLS is at hand: the OpenSSL of the system serves it.
  static bool hasTls() noexcept;
  /// Become the client of a TLS session with the server ServerName, a host
  /// name or an address; false for a name no certificate can carry.
  bool startTls(const std::string &ServerName) noexcept;
  /// Go on with the handshake of the session.
  WASI::WasiExpect<void> handshake() noexcept;
  /// Receive into Buffer: the bytes, none at the end of the connection.
  WASI::WasiExpect<__wasi_size_t> recv(Span<uint8_t> Buffer) noexcept;
  /// Send from Data: the bytes taken.
  WASI::WasiExpect<__wasi_size_t> send(Span<const uint8_t> Data) noexcept;
  /// Whether the transfer that reported AGAIN waits to write, not to read.
  bool wantsWrite() const noexcept { return WantsWrite; }
  /// What went wrong in the session behind the PROTO error of a transfer.
  const TlsFailure &getTlsFailure() const noexcept { return Failure; }
  WASI::VINode &getNode() const noexcept { return *Node; }
  /// Let go of the socket: every later transfer reports BADF.
  void close() noexcept;

private:
  struct Tls;
  /// Send what the session wrote and the socket did not take yet.
  WASI::WasiExpect<void> flush() noexcept;
  /// Hand the session what the socket received.
  WASI::WasiExpect<void> fill() noexcept;
  /// Run one operation of the session to its end, or to the socket.
  template <typename Op> WASI::WasiExpect<__wasi_size_t> run(Op &&Do) noexcept;

  std::shared_ptr<WASI::VINode> Node;
  std::unique_ptr<Tls> Session;
  bool WantsWrite = false;
  TlsFailure Failure;
};

/// Park Frame until Conn can go on with the transfer that reported AGAIN, or
/// Until passes.
inline Expect<void>
connWait(Runtime::Component::CallingFrame &Frame, const Connection &Conn,
         std::optional<std::chrono::steady_clock::time_point> Until =
             std::nullopt) noexcept {
  return waitReady(Frame, Conn.getNode(), Conn.wantsWrite(), Until);
}

/// Receive into Buffer from Conn, parking until data or the end arrives; the
/// errno is TIMEDOUT once Until passes.
inline Expect<WASI::WasiExpect<__wasi_size_t>>
connRecv(Runtime::Component::CallingFrame &Frame, Connection &Conn,
         Span<uint8_t> Buffer,
         std::optional<std::chrono::steady_clock::time_point> Until =
             std::nullopt) noexcept {
  while (true) {
    auto Res = Conn.recv(Buffer);
    if (Res || !isPending(Res.error())) {
      return Expect<WASI::WasiExpect<__wasi_size_t>>(std::in_place,
                                                     std::move(Res));
    }
    if (Until && std::chrono::steady_clock::now() >= *Until) {
      return Expect<WASI::WasiExpect<__wasi_size_t>>(
          std::in_place, WASI::WasiExpect<__wasi_size_t>(
                             WASI::WasiUnexpect(__WASI_ERRNO_TIMEDOUT)));
    }
    EXPECTED_TRY(connWait(Frame, Conn, Until));
    if (Frame.isCancelled()) {
      return Expect<WASI::WasiExpect<__wasi_size_t>>(
          std::in_place, WASI::WasiExpect<__wasi_size_t>(
                             WASI::WasiUnexpect(__WASI_ERRNO_CANCELED)));
    }
  }
}

/// Send all of Data through Conn; the errno is TIMEDOUT once Until passes.
inline Expect<WASI::WasiExpect<void>>
connSend(Runtime::Component::CallingFrame &Frame, Connection &Conn,
         Span<const uint8_t> Data,
         std::optional<std::chrono::steady_clock::time_point> Until =
             std::nullopt) noexcept {
  auto Fail = [](__wasi_errno_t Errno) {
    return Expect<WASI::WasiExpect<void>>(
        std::in_place, WASI::WasiExpect<void>(WASI::WasiUnexpect(Errno)));
  };
  while (!Data.empty()) {
    auto Sent = Conn.send(Data);
    if (Sent) {
      if (*Sent == 0) {
        return Fail(__WASI_ERRNO_PIPE);
      }
      Data = Data.subspan(*Sent);
      continue;
    }
    if (!isPending(Sent.error())) {
      return Fail(Sent.error());
    }
    if (Until && std::chrono::steady_clock::now() >= *Until) {
      return Fail(__WASI_ERRNO_TIMEDOUT);
    }
    EXPECTED_TRY(connWait(Frame, Conn, Until));
    if (Frame.isCancelled()) {
      return Fail(__WASI_ERRNO_CANCELED);
    }
  }
  return Expect<WASI::WasiExpect<void>>(std::in_place,
                                        WASI::WasiExpect<void>{});
}

/// Complete the handshake of the session of Conn before Until.
inline Expect<WASI::WasiExpect<void>>
connHandshake(Runtime::Component::CallingFrame &Frame, Connection &Conn,
              std::chrono::steady_clock::time_point Until) noexcept {
  while (true) {
    auto Res = Conn.handshake();
    if (Res || !isPending(Res.error())) {
      return Expect<WASI::WasiExpect<void>>(std::in_place, std::move(Res));
    }
    if (std::chrono::steady_clock::now() >= Until) {
      return Expect<WASI::WasiExpect<void>>(
          std::in_place,
          WASI::WasiExpect<void>(WASI::WasiUnexpect(__WASI_ERRNO_TIMEDOUT)));
    }
    EXPECTED_TRY(connWait(Frame, Conn, Until));
    if (Frame.isCancelled()) {
      return Expect<WASI::WasiExpect<void>>(
          std::in_place,
          WASI::WasiExpect<void>(WASI::WasiUnexpect(__WASI_ERRNO_CANCELED)));
    }
  }
}

} // namespace WasiComponent
} // namespace Host
} // namespace WasmEdge
