// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/p3/sockets.h - wasi:sockets host ---------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the host component instances of `wasi:sockets@0.3.3`.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "common/errcode.h"
#include "common/expected.h"
#include "host/wasi/component/result.h"
#include "host/wasi/component/sockets.h"
#include "host/wasi/vinode.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/hostfunc.h"
#include "runtime/component/wit.h"
#include "runtime/instance/component/component.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WasiP3 {

/// `wasi:sockets/types@0.3.3` `error-code`; `other` carries no text.
enum class SocketError : uint32_t {
  AccessDenied,
  NotSupported,
  InvalidArgument,
  OutOfMemory,
  Timeout,
  InvalidState,
  AddressNotBindable,
  AddressInUse,
  RemoteUnreachable,
  ConnectionRefused,
  ConnectionBroken,
  ConnectionReset,
  ConnectionAborted,
  DatagramTooLarge,
  Other,
};

/// `wasi:sockets/ip-name-lookup@0.3.3` `error-code`; `other` carries no text.
enum class LookupError : uint32_t {
  AccessDenied,
  InvalidArgument,
  NameUnresolvable,
  TemporaryResolverFailure,
  PermanentResolverFailure,
  Other,
};

/// Where a `tcp-socket` stands; a failed connect closes it.
enum class TcpSocketState : uint8_t {
  Unbound,
  Bound,
  Listening,
  Connecting,
  Connected,
  Closed
};

/// The state behind a `tcp-socket` handle.
struct TcpSocket {
  std::shared_ptr<WASI::VINode> Node;
  WasiComponent::IpAddressFamily Family = WasiComponent::IpAddressFamily::Ipv4;
  TcpSocketState Status = TcpSocketState::Unbound;
  /// `send` and `receive` are each taken once.
  bool IsSendTaken = false;
  bool IsReceiveTaken = false;
  uint64_t Backlog = 128;
  /// The host end of the stream of connections; 0 while no task accepts.
  uint32_t ConnectionsIdx = 0;
  /// The handle is gone, and the stream of connections is still read.
  bool IsDropped = false;
  /// The peer, kept from the first answer: a reset connection has none.
  std::optional<WasiComponent::IpSocketAddress> Remote;
};

/// The state behind a `udp-socket` handle.
struct UdpSocket {
  std::shared_ptr<WASI::VINode> Node;
  WasiComponent::IpAddressFamily Family = WasiComponent::IpAddressFamily::Ipv4;
  bool IsBound = false;
  std::optional<WasiComponent::IpSocketAddress> Remote;
  /// Where a socket bound to every address is for its peer.
  std::optional<WasiComponent::IpSocketAddress> Local;
};

template <typename T> using SockResult = Expected<T, SocketError>;

} // namespace WasiP3
} // namespace Host

namespace Runtime {
namespace Component {

template <>
struct Wit<Host::WasiP3::SocketError>
    : WitEnumVariant<Host::WasiP3::SocketError> {
  static constexpr const char *Labels[] = {
      "access-denied",        "not-supported",     "invalid-argument",
      "out-of-memory",        "timeout",           "invalid-state",
      "address-not-bindable", "address-in-use",    "remote-unreachable",
      "connection-refused",   "connection-broken", "connection-reset",
      "connection-aborted",   "datagram-too-large"};
};

template <>
struct Wit<Host::WasiP3::LookupError>
    : WitEnumVariant<Host::WasiP3::LookupError> {
  static constexpr const char *Labels[] = {
      "access-denied", "invalid-argument", "name-unresolvable",
      "temporary-resolver-failure", "permanent-resolver-failure"};
};

} // namespace Component
} // namespace Runtime

namespace Host {
namespace WasiP3 {

class SocketsTypesInstance;

/// The base of the socket functions: the instance that holds their tables.
template <typename T>
class SocketFunction : public Runtime::Component::HostFunction<T> {
public:
  SocketFunction(SocketsTypesInstance &HostSockets,
                 bool IsAsync = false) noexcept
      : Runtime::Component::HostFunction<T>(IsAsync), Sockets(HostSockets) {}

protected:
  SocketsTypesInstance &Sockets;
};

/// `[static]tcp-socket.create`
class TcpCreate : public SocketFunction<TcpCreate> {
public:
  static constexpr const char *ParamNames[] = {"address-family"};
  TcpCreate(SocketsTypesInstance &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<SockResult<Runtime::Component::Own<TcpSocket>>>
  body(Runtime::Component::CallingFrame &Frame,
       WasiComponent::IpAddressFamily Family);
};

/// `[method]tcp-socket.bind`
class TcpBind : public SocketFunction<TcpBind> {
public:
  static constexpr const char *ParamNames[] = {"self", "local-address"};
  TcpBind(SocketsTypesInstance &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<SockResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self,
       WasiComponent::IpSocketAddress Local);
};

/// `[method]tcp-socket.connect`
class TcpConnect : public SocketFunction<TcpConnect> {
public:
  static constexpr const char *ParamNames[] = {"self", "remote-address"};
  TcpConnect(SocketsTypesInstance &HostSockets) noexcept
      : SocketFunction(HostSockets, /*IsAsync=*/true) {}
  Expect<SockResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self,
       WasiComponent::IpSocketAddress Remote);
};

/// `[method]tcp-socket.listen`
class TcpListen : public SocketFunction<TcpListen> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  TcpListen(SocketsTypesInstance &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  void declare(const Runtime::Component::TypeMinter &Mint) noexcept override;
  Expect<SockResult<
      Runtime::Component::Stream<Runtime::Component::Own<TcpSocket>>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self);

private:
  ComponentValType SocketType;
};

/// `[method]tcp-socket.send`
class TcpSend : public SocketFunction<TcpSend> {
public:
  static constexpr const char *ParamNames[] = {"self", "data"};
  TcpSend(SocketsTypesInstance &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  void declare(const Runtime::Component::TypeMinter &Mint) noexcept override;
  Expect<Runtime::Component::Future<SockResult<Runtime::Component::WitUnit>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self,
       Runtime::Component::Stream<uint8_t> Data);

private:
  ComponentValType ResultType;
};

/// `[method]tcp-socket.receive`
class TcpReceive : public SocketFunction<TcpReceive> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  TcpReceive(SocketsTypesInstance &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  void declare(const Runtime::Component::TypeMinter &Mint) noexcept override;
  Expect<std::tuple<
      Runtime::Component::Stream<uint8_t>,
      Runtime::Component::Future<SockResult<Runtime::Component::WitUnit>>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self);

private:
  ComponentValType ResultType;
};

/// `[method]tcp-socket.get-local-address` and `get-remote-address`
class TcpGetAddress : public SocketFunction<TcpGetAddress> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  TcpGetAddress(SocketsTypesInstance &HostSockets, bool IsRemote) noexcept
      : SocketFunction(HostSockets), IsRemote(IsRemote) {}
  Expect<SockResult<WasiComponent::IpSocketAddress>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self);

private:
  bool IsRemote;
};

/// `[method]tcp-socket.get-is-listening: func() -> bool`
class TcpGetIsListening : public SocketFunction<TcpGetIsListening> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  TcpGetIsListening(SocketsTypesInstance &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<bool> body(Runtime::Component::CallingFrame &Frame,
                    Runtime::Component::Borrow<TcpSocket> Self);
};

/// `[method]tcp-socket.get-address-family: func() -> ip-address-family`
class TcpGetAddressFamily : public SocketFunction<TcpGetAddressFamily> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  TcpGetAddressFamily(SocketsTypesInstance &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<WasiComponent::IpAddressFamily>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self);
};

/// `[method]tcp-socket.set-listen-backlog-size`
class TcpSetListenBacklogSize : public SocketFunction<TcpSetListenBacklogSize> {
public:
  static constexpr const char *ParamNames[] = {"self", "value"};
  TcpSetListenBacklogSize(SocketsTypesInstance &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<SockResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self, uint64_t Value);
};

/// `[method]tcp-socket.get-keep-alive-enabled`
class TcpGetBoolOption : public SocketFunction<TcpGetBoolOption> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  TcpGetBoolOption(SocketsTypesInstance &HostSockets,
                   WasiComponent::SocketOption Option) noexcept
      : SocketFunction(HostSockets), Option(Option) {}
  Expect<SockResult<bool>> body(Runtime::Component::CallingFrame &Frame,
                                Runtime::Component::Borrow<TcpSocket> Self);

private:
  WasiComponent::SocketOption Option;
};

/// `[method]tcp-socket.set-keep-alive-enabled`
class TcpSetBoolOption : public SocketFunction<TcpSetBoolOption> {
public:
  static constexpr const char *ParamNames[] = {"self", "value"};
  TcpSetBoolOption(SocketsTypesInstance &HostSockets,
                   WasiComponent::SocketOption Option) noexcept
      : SocketFunction(HostSockets), Option(Option) {}
  Expect<SockResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self, bool Value);

private:
  WasiComponent::SocketOption Option;
};

/// The getters of the `u64` and `duration` options of `tcp-socket`.
class TcpGetU64Option : public SocketFunction<TcpGetU64Option> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  TcpGetU64Option(SocketsTypesInstance &HostSockets,
                  WasiComponent::SocketOption Option) noexcept
      : SocketFunction(HostSockets), Option(Option) {}
  Expect<SockResult<uint64_t>> body(Runtime::Component::CallingFrame &Frame,
                                    Runtime::Component::Borrow<TcpSocket> Self);

private:
  WasiComponent::SocketOption Option;
};

/// The setters of the `u64` and `duration` options of `tcp-socket`.
class TcpSetU64Option : public SocketFunction<TcpSetU64Option> {
public:
  static constexpr const char *ParamNames[] = {"self", "value"};
  TcpSetU64Option(SocketsTypesInstance &HostSockets,
                  WasiComponent::SocketOption Option) noexcept
      : SocketFunction(HostSockets), Option(Option) {}
  Expect<SockResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self, uint64_t Value);

private:
  WasiComponent::SocketOption Option;
};

/// `[method]tcp-socket.get-keep-alive-count: func() -> result<u32, error-code>`
class TcpGetU32Option : public SocketFunction<TcpGetU32Option> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  TcpGetU32Option(SocketsTypesInstance &HostSockets,
                  WasiComponent::SocketOption Option) noexcept
      : SocketFunction(HostSockets), Option(Option) {}
  Expect<SockResult<uint32_t>> body(Runtime::Component::CallingFrame &Frame,
                                    Runtime::Component::Borrow<TcpSocket> Self);

private:
  WasiComponent::SocketOption Option;
};

/// `[method]tcp-socket.set-keep-alive-count`
class TcpSetU32Option : public SocketFunction<TcpSetU32Option> {
public:
  static constexpr const char *ParamNames[] = {"self", "value"};
  TcpSetU32Option(SocketsTypesInstance &HostSockets,
                  WasiComponent::SocketOption Option) noexcept
      : SocketFunction(HostSockets), Option(Option) {}
  Expect<SockResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self, uint32_t Value);

private:
  WasiComponent::SocketOption Option;
};

/// `[method]tcp-socket.get-hop-limit: func() -> result<u8, error-code>`
class TcpGetU8Option : public SocketFunction<TcpGetU8Option> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  TcpGetU8Option(SocketsTypesInstance &HostSockets,
                 WasiComponent::SocketOption Option) noexcept
      : SocketFunction(HostSockets), Option(Option) {}
  Expect<SockResult<uint8_t>> body(Runtime::Component::CallingFrame &Frame,
                                   Runtime::Component::Borrow<TcpSocket> Self);

private:
  WasiComponent::SocketOption Option;
};

/// `[method]tcp-socket.set-hop-limit: func(value: u8) -> result<_, error-code>`
class TcpSetU8Option : public SocketFunction<TcpSetU8Option> {
public:
  static constexpr const char *ParamNames[] = {"self", "value"};
  TcpSetU8Option(SocketsTypesInstance &HostSockets,
                 WasiComponent::SocketOption Option) noexcept
      : SocketFunction(HostSockets), Option(Option) {}
  Expect<SockResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self, uint8_t Value);

private:
  WasiComponent::SocketOption Option;
};

/// `[static]udp-socket.create`
class UdpCreate : public SocketFunction<UdpCreate> {
public:
  static constexpr const char *ParamNames[] = {"address-family"};
  UdpCreate(SocketsTypesInstance &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<SockResult<Runtime::Component::Own<UdpSocket>>>
  body(Runtime::Component::CallingFrame &Frame,
       WasiComponent::IpAddressFamily Family);
};

/// `[method]udp-socket.bind`
class UdpBind : public SocketFunction<UdpBind> {
public:
  static constexpr const char *ParamNames[] = {"self", "local-address"};
  UdpBind(SocketsTypesInstance &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<SockResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<UdpSocket> Self,
       WasiComponent::IpSocketAddress Local);
};

/// `[method]udp-socket.connect`
class UdpConnect : public SocketFunction<UdpConnect> {
public:
  static constexpr const char *ParamNames[] = {"self", "remote-address"};
  UdpConnect(SocketsTypesInstance &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<SockResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<UdpSocket> Self,
       WasiComponent::IpSocketAddress Remote);
};

/// `[method]udp-socket.disconnect: func() -> result<_, error-code>`
class UdpDisconnect : public SocketFunction<UdpDisconnect> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  UdpDisconnect(SocketsTypesInstance &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<SockResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<UdpSocket> Self);
};

/// `[method]udp-socket.send`
class UdpSend : public SocketFunction<UdpSend> {
public:
  static constexpr const char *ParamNames[] = {"self", "data",
                                               "remote-address"};
  UdpSend(SocketsTypesInstance &HostSockets) noexcept
      : SocketFunction(HostSockets, /*IsAsync=*/true) {}
  Expect<SockResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<UdpSocket> Self, std::vector<uint8_t> Data,
       std::optional<WasiComponent::IpSocketAddress> Remote);
};

/// `[method]udp-socket.receive`
class UdpReceive : public SocketFunction<UdpReceive> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  UdpReceive(SocketsTypesInstance &HostSockets) noexcept
      : SocketFunction(HostSockets, /*IsAsync=*/true) {}
  Expect<SockResult<
      std::tuple<std::vector<uint8_t>, WasiComponent::IpSocketAddress>>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<UdpSocket> Self);
};

/// `[method]udp-socket.get-local-address` and `get-remote-address`
class UdpGetAddress : public SocketFunction<UdpGetAddress> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  UdpGetAddress(SocketsTypesInstance &HostSockets, bool IsRemote) noexcept
      : SocketFunction(HostSockets), IsRemote(IsRemote) {}
  Expect<SockResult<WasiComponent::IpSocketAddress>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<UdpSocket> Self);

private:
  bool IsRemote;
};

/// `[method]udp-socket.get-address-family: func() -> ip-address-family`
class UdpGetAddressFamily : public SocketFunction<UdpGetAddressFamily> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  UdpGetAddressFamily(SocketsTypesInstance &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<WasiComponent::IpAddressFamily>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<UdpSocket> Self);
};

/// The getters of the buffer sizes of `udp-socket`.
class UdpGetU64Option : public SocketFunction<UdpGetU64Option> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  UdpGetU64Option(SocketsTypesInstance &HostSockets,
                  WasiComponent::SocketOption Option) noexcept
      : SocketFunction(HostSockets), Option(Option) {}
  Expect<SockResult<uint64_t>> body(Runtime::Component::CallingFrame &Frame,
                                    Runtime::Component::Borrow<UdpSocket> Self);

private:
  WasiComponent::SocketOption Option;
};

/// The setters of the buffer sizes of `udp-socket`.
class UdpSetU64Option : public SocketFunction<UdpSetU64Option> {
public:
  static constexpr const char *ParamNames[] = {"self", "value"};
  UdpSetU64Option(SocketsTypesInstance &HostSockets,
                  WasiComponent::SocketOption Option) noexcept
      : SocketFunction(HostSockets), Option(Option) {}
  Expect<SockResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<UdpSocket> Self, uint64_t Value);

private:
  WasiComponent::SocketOption Option;
};

/// `[method]udp-socket.get-unicast-hop-limit: func() -> result<u8, error-code>`
class UdpGetU8Option : public SocketFunction<UdpGetU8Option> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  UdpGetU8Option(SocketsTypesInstance &HostSockets,
                 WasiComponent::SocketOption Option) noexcept
      : SocketFunction(HostSockets), Option(Option) {}
  Expect<SockResult<uint8_t>> body(Runtime::Component::CallingFrame &Frame,
                                   Runtime::Component::Borrow<UdpSocket> Self);

private:
  WasiComponent::SocketOption Option;
};

/// `[method]udp-socket.set-unicast-hop-limit`
class UdpSetU8Option : public SocketFunction<UdpSetU8Option> {
public:
  static constexpr const char *ParamNames[] = {"self", "value"};
  UdpSetU8Option(SocketsTypesInstance &HostSockets,
                 WasiComponent::SocketOption Option) noexcept
      : SocketFunction(HostSockets), Option(Option) {}
  Expect<SockResult<Runtime::Component::WitUnit>>
  body(Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<UdpSocket> Self, uint8_t Value);

private:
  WasiComponent::SocketOption Option;
};

/// `ip-name-lookup.resolve-addresses`
class ResolveAddresses
    : public Runtime::Component::HostFunction<ResolveAddresses> {
public:
  static constexpr const char *ParamNames[] = {"name"};
  ResolveAddresses() noexcept : HostFunction(/*Async=*/true) {}
  Expect<Expected<std::vector<WasiComponent::IpAddress>, LookupError>>
  body(Runtime::Component::CallingFrame &Frame, std::string Name);
};

/// `wasi:sockets/types@0.3.3`
class SocketsTypesInstance : public Runtime::Instance::ComponentInstance {
public:
  SocketsTypesInstance();

  /// The socket behind a handle, null when there is none.
  TcpSocket *
  getSocket(Runtime::Component::Borrow<TcpSocket> Self) const noexcept {
    return TcpSockets.get(Self.Rep);
  }
  UdpSocket *
  getSocket(Runtime::Component::Borrow<UdpSocket> Self) const noexcept {
    return UdpSockets.get(Self.Rep);
  }
  Runtime::Component::ResourceTable<TcpSocket> &getTcpSockets() noexcept {
    return TcpSockets;
  }
  Runtime::Component::ResourceTable<UdpSocket> &getUdpSockets() noexcept {
    return UdpSockets;
  }

private:
  Runtime::Component::ResourceTable<TcpSocket> TcpSockets;
  Runtime::Component::ResourceTable<UdpSocket> UdpSockets;
};

/// `wasi:sockets/ip-name-lookup@0.3.3`
class IpNameLookupInstance : public Runtime::Instance::ComponentInstance {
public:
  IpNameLookupInstance();
};

/// The two instances of `wasi:sockets@0.3.3`, `types` first.
std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newSocketsInstances();

} // namespace WasiP3
} // namespace Host
} // namespace WasmEdge
