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
#include "host/wasi/error.h"
#include "host/wasi/vinode.h"
#include "runtime/component/callingframe.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

struct BIO_;
struct OpenSSL;
struct SSL_;

/// A connection: its transfers never block, and report AGAIN for one that
/// waits for the socket.
class Connection {
public:
  explicit Connection(std::shared_ptr<WASI::VINode> SocketNode) noexcept;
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
  bool isWriteWanted() const noexcept { return IsWriteWanted; }
  /// Whether the session holds bytes the socket did not take yet.
  bool hasOutput() const noexcept { return !Outbox.empty(); }
  /// Whether the PROTO error of a transfer is the certificate of the peer.
  bool isCertificateRefused() const noexcept { return IsCertificateRefused; }
  /// The alert of the peer behind the PROTO error of a transfer, if any.
  std::optional<uint8_t> getTlsAlert() const noexcept { return TlsAlert; }
  WASI::VINode &getNode() const noexcept { return *Node; }
  /// Let go of the socket: every later transfer reports BADF.
  void close() noexcept;

private:
  /// Send what the session wrote and the socket did not take yet.
  WASI::WasiExpect<void> flush() noexcept;
  /// Hand the session what the socket received.
  WASI::WasiExpect<void> fill() noexcept;
  /// Run one operation of the session to its end, or to the socket; one that
  /// reads goes on whatever became of the bytes for the peer.
  template <typename T>
  WASI::WasiExpect<__wasi_size_t> run(T &&Operation, bool IsRead) noexcept;

  std::shared_ptr<WASI::VINode> Node;
  /// \name The TLS session: Ssl is null on a plain connection.
  /// @{
  const OpenSSL *Lib = nullptr;
  SSL_ *Ssl = nullptr;
  /// The bytes of the peer, and the bytes for it; the session owns both.
  BIO_ *In = nullptr;
  BIO_ *Out = nullptr;
  /// The bytes the socket did not take yet.
  std::vector<uint8_t> Outbox;
  bool HasPeerEnded = false;
  bool IsCertificateRefused = false;
  std::optional<uint8_t> TlsAlert;
  /// @}
  bool IsWriteWanted = false;
};

/// Park Frame until Conn can go on with the transfer that reported AGAIN,
/// Until passes or Stop() holds.
Expect<void> connWait(
    Runtime::Component::CallingFrame &Frame, const Connection &Conn,
    std::optional<std::chrono::steady_clock::time_point> Until = std::nullopt,
    std::function<bool()> Stop = nullptr) noexcept;

/// Receive into Buffer from Conn, parking until data or the end arrives; the
/// errno is TIMEDOUT once Until passes, CANCELED once Stop() holds.
Expect<WASI::WasiExpect<__wasi_size_t>>
connRecv(Runtime::Component::CallingFrame &Frame, Connection &Conn,
         Span<uint8_t> Buffer,
         std::optional<std::chrono::steady_clock::time_point> Until,
         const std::function<bool()> &Stop) noexcept;

/// Send all of Data through Conn; the errno is TIMEDOUT once Until passes,
/// CANCELED once Stop() holds.
Expect<WASI::WasiExpect<void>>
connSend(Runtime::Component::CallingFrame &Frame, Connection &Conn,
         Span<const uint8_t> Data,
         std::optional<std::chrono::steady_clock::time_point> Until,
         const std::function<bool()> &Stop) noexcept;

/// Send Data through Conn as above until Conn receives bytes, which Input
/// gets: the number of bytes of Data that went.
Expect<WASI::WasiExpect<__wasi_size_t>>
connSend(Runtime::Component::CallingFrame &Frame, Connection &Conn,
         Span<const uint8_t> Data, std::string &Input,
         std::optional<std::chrono::steady_clock::time_point> Until,
         const std::function<bool()> &Stop) noexcept;

/// Complete the handshake of the session of Conn before Until; the errno is
/// CANCELED once Stop() holds.
Expect<WASI::WasiExpect<void>>
connHandshake(Runtime::Component::CallingFrame &Frame, Connection &Conn,
              std::chrono::steady_clock::time_point Until,
              const std::function<bool()> &Stop) noexcept;

} // namespace WasiComponent
} // namespace Host
} // namespace WasmEdge
