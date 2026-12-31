// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/p2/sockets.h - wasi:sockets host ---------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the host component instances of `wasi:sockets@0.2.12`.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "common/errcode.h"
#include "common/expected.h"
#include "host/wasi/component/sockets.h"
#include "host/wasi/p2/io.h"
#include "host/wasi/vinode.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/hostfunc.h"
#include "runtime/component/wit.h"
#include "runtime/instance/component/component.h"
#include "runtime/instance/component/resource.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WasiP2 {

/// `wasi:sockets/network@0.2.12` `error-code`.
enum class NetworkError : uint32_t {
  Unknown,
  AccessDenied,
  NotSupported,
  InvalidArgument,
  OutOfMemory,
  Timeout,
  ConcurrencyConflict,
  NotInProgress,
  WouldBlock,
  InvalidState,
  NewSocketLimit,
  AddressNotBindable,
  AddressInUse,
  RemoteUnreachable,
  ConnectionRefused,
  ConnectionReset,
  ConnectionAborted,
  DatagramTooLarge,
  NameUnresolvable,
  TemporaryResolverFailure,
  PermanentResolverFailure,
};

/// `shutdown-type`
enum class ShutdownType : uint32_t { Receive, Send, Both };

/// The `network` resource carries no state.
struct Network {};

/// The addresses a name resolved to, handed out one at a time.
struct ResolveAddressStream {
  std::vector<WasiComponent::IpAddress> Addresses;
  size_t Next = 0;
  /// Why the lookup failed: the answer of every `resolve-next-address`.
  std::optional<NetworkError> Failure;
};

/// Where a `tcp-socket` stands; a failed connect or listen closes it.
enum class TcpSocketState : uint8_t {
  Unbound,
  BindInProgress,
  Bound,
  ListenInProgress,
  Listening,
  ConnectInProgress,
  Connected,
  Closed
};

/// The state behind a `tcp-socket` handle.
struct TcpSocket {
  /// True between a `start-` call and its `finish-`.
  bool isInProgress() const noexcept {
    return Status == TcpSocketState::BindInProgress ||
           Status == TcpSocketState::ListenInProgress ||
           Status == TcpSocketState::ConnectInProgress;
  }
  /// True from `start-listen` on.
  bool isListening() const noexcept {
    return Status == TcpSocketState::ListenInProgress ||
           Status == TcpSocketState::Listening;
  }

  std::shared_ptr<WASI::VINode> Node;
  WasiComponent::IpAddressFamily Family = WasiComponent::IpAddressFamily::Ipv4;
  TcpSocketState Status = TcpSocketState::Unbound;
  /// The outcome of a connect that failed at its start, for `finish-connect`.
  std::optional<NetworkError> ConnectError;
  uint64_t Backlog = 128;
  /// The streams of the connection, which a shutdown ends.
  uint64_t InputRep = 0;
  uint64_t OutputRep = 0;
  /// The directions that are shut down.
  bool IsReceiveShut = false;
  bool IsSendShut = false;
  /// The peer, kept from the first answer: a reset connection has none.
  std::optional<WasiComponent::IpSocketAddress> Remote;
};

/// Where a `udp-socket` stands.
enum class UdpSocketState : uint8_t { Unbound, BindInProgress, Bound };

/// The state behind a `udp-socket` handle and its datagram streams.
struct UdpSocket {
  std::shared_ptr<WASI::VINode> Node;
  WasiComponent::IpAddressFamily Family = WasiComponent::IpAddressFamily::Ipv4;
  UdpSocketState Status = UdpSocketState::Unbound;
  std::optional<WasiComponent::IpSocketAddress> Remote;
  /// Where a socket bound to every address is for its peer.
  std::optional<WasiComponent::IpSocketAddress> Local;
  /// The pair of datagram streams in use: each `stream` starts a new one.
  uint64_t StreamGeneration = 0;
};

/// `incoming-datagram`
struct IncomingDatagram {
  std::vector<uint8_t> Data;
  WasiComponent::IpSocketAddress Remote;
};

/// `outgoing-datagram`
struct OutgoingDatagram {
  std::vector<uint8_t> Data;
  std::optional<WasiComponent::IpSocketAddress> Remote;
};

/// The datagram streams of a socket name it by its representation.
struct IncomingDatagramStream {
  uint64_t SocketRep = 0;
  uint64_t Generation = 0;
};
struct OutgoingDatagramStream {
  uint64_t SocketRep = 0;
  uint64_t Generation = 0;
  /// The datagrams `check-send` permitted for the next `send`, if it ran.
  std::optional<uint64_t> Permit;
};

template <typename T> using NetResult = Expected<T, NetworkError>;

/// The tables of the sockets, shared by the instances of the package.
struct SocketsHost {
  SocketsHost(IoHost &HostIo) noexcept : Io(HostIo) {}

  /// The socket behind a handle, null when there is none.
  TcpSocket *getSocket(Runtime::Component::Borrow<TcpSocket> Self) noexcept {
    return TcpSockets.get(Self.Rep);
  }
  UdpSocket *getSocket(Runtime::Component::Borrow<UdpSocket> Self) noexcept {
    return UdpSockets.get(Self.Rep);
  }
  /// The socket behind a datagram stream, null once either is gone or the
  /// socket handed out a newer pair of streams.
  UdpSocket *
  getSocket(Runtime::Component::Borrow<IncomingDatagramStream> Self) noexcept {
    const IncomingDatagramStream *Stream =
        IncomingDatagramStreams.get(Self.Rep);
    UdpSocket *Sock = Stream ? UdpSockets.get(Stream->SocketRep) : nullptr;
    return Sock && Stream->Generation == Sock->StreamGeneration ? Sock
                                                                : nullptr;
  }
  UdpSocket *
  getSocket(Runtime::Component::Borrow<OutgoingDatagramStream> Self) noexcept {
    const OutgoingDatagramStream *Stream =
        OutgoingDatagramStreams.get(Self.Rep);
    UdpSocket *Sock = Stream ? UdpSockets.get(Stream->SocketRep) : nullptr;
    return Sock && Stream->Generation == Sock->StreamGeneration ? Sock
                                                                : nullptr;
  }

  IoHost &Io;
  Runtime::Component::ResourceTable<ResolveAddressStream> ResolveAddressStreams;
  Runtime::Component::ResourceTable<TcpSocket> TcpSockets;
  Runtime::Component::ResourceTable<UdpSocket> UdpSockets;
  Runtime::Component::ResourceTable<IncomingDatagramStream>
      IncomingDatagramStreams;
  Runtime::Component::ResourceTable<OutgoingDatagramStream>
      OutgoingDatagramStreams;
  const Runtime::Instance::Component::ResourceTypeInstance *NetworkType =
      nullptr;
  const Runtime::Instance::Component::ResourceTypeInstance *TcpType = nullptr;
  const Runtime::Instance::Component::ResourceTypeInstance *UdpType = nullptr;
};

} // namespace WasiP2
} // namespace Host

namespace Runtime {
namespace Component {

template <>
struct Wit<Host::WasiP2::NetworkError> : WitEnum<Host::WasiP2::NetworkError> {
  static constexpr const char *Labels[] = {"unknown",
                                           "access-denied",
                                           "not-supported",
                                           "invalid-argument",
                                           "out-of-memory",
                                           "timeout",
                                           "concurrency-conflict",
                                           "not-in-progress",
                                           "would-block",
                                           "invalid-state",
                                           "new-socket-limit",
                                           "address-not-bindable",
                                           "address-in-use",
                                           "remote-unreachable",
                                           "connection-refused",
                                           "connection-reset",
                                           "connection-aborted",
                                           "datagram-too-large",
                                           "name-unresolvable",
                                           "temporary-resolver-failure",
                                           "permanent-resolver-failure"};
};

template <>
struct Wit<Host::WasiP2::ShutdownType> : WitEnum<Host::WasiP2::ShutdownType> {
  static constexpr const char *Labels[] = {"receive", "send", "both"};
};

template <> struct Wit<Host::WasiP2::IncomingDatagram> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitRecord::type(
        Mint, {{"data", Wit<std::vector<uint8_t>>::type(Mint)},
               {"remote-address",
                Wit<Host::WasiComponent::IpSocketAddress>::type(Mint)}});
  }
  static Host::WasiP2::IncomingDatagram from(const ComponentValVariant &Val) {
    auto Fields = WitRecord::fields(Val);
    return {Wit<std::vector<uint8_t>>::from(Fields[0]),
            Wit<Host::WasiComponent::IpSocketAddress>::from(Fields[1])};
  }
  static ComponentValVariant
  into(Host::WasiP2::IncomingDatagram &&Datagram) noexcept {
    return WitRecord::into(
        {Wit<std::vector<uint8_t>>::into(std::move(Datagram.Data)),
         Wit<Host::WasiComponent::IpSocketAddress>::into(
             std::move(Datagram.Remote))});
  }
};

template <> struct Wit<Host::WasiP2::OutgoingDatagram> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitRecord::type(
        Mint, {{"data", Wit<std::vector<uint8_t>>::type(Mint)},
               {"remote-address",
                Wit<std::optional<Host::WasiComponent::IpSocketAddress>>::type(
                    Mint)}});
  }
  static Host::WasiP2::OutgoingDatagram from(const ComponentValVariant &Val) {
    auto Fields = WitRecord::fields(Val);
    return {Wit<std::vector<uint8_t>>::from(Fields[0]),
            Wit<std::optional<Host::WasiComponent::IpSocketAddress>>::from(
                Fields[1])};
  }
  static ComponentValVariant
  into(Host::WasiP2::OutgoingDatagram &&Datagram) noexcept {
    return WitRecord::into(
        {Wit<std::vector<uint8_t>>::into(std::move(Datagram.Data)),
         Wit<std::optional<Host::WasiComponent::IpSocketAddress>>::into(
             std::move(Datagram.Remote))});
  }
};

} // namespace Component
} // namespace Runtime

namespace Host {
namespace WasiP2 {

/// The base of the socket functions: the tables they resolve in.
template <typename T>
class SocketFunction : public Runtime::Component::HostFunction<T> {
public:
  SocketFunction(SocketsHost &HostSockets) noexcept : Sockets(HostSockets) {}

protected:
  SocketsHost &Sockets;
};

/// `instance-network.instance-network: func() -> network`
class InstanceNetwork : public SocketFunction<InstanceNetwork> {
public:
  InstanceNetwork(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<Runtime::Component::Own<Network>>
  body(const Runtime::Component::CallingFrame &Frame);
};

/// `ip-name-lookup.resolve-addresses`
class ResolveAddresses : public SocketFunction<ResolveAddresses> {
public:
  static constexpr const char *ParamNames[] = {"network", "name"};
  ResolveAddresses(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<NetResult<Runtime::Component::Own<ResolveAddressStream>>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<Network> NetworkHandle, std::string Name);
};

/// `[method]resolve-address-stream.resolve-next-address`
class ResolveNextAddress : public SocketFunction<ResolveNextAddress> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  ResolveNextAddress(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<NetResult<std::optional<WasiComponent::IpAddress>>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<ResolveAddressStream> Self);
};

/// `[method]resolve-address-stream.subscribe: func() -> pollable`
class ResolveAddressStreamSubscribe
    : public SocketFunction<ResolveAddressStreamSubscribe> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  ResolveAddressStreamSubscribe(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<Runtime::Component::Own<PollSource>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<ResolveAddressStream> Self);
};

/// `tcp-create-socket.create-tcp-socket`
class CreateTcpSocket : public SocketFunction<CreateTcpSocket> {
public:
  static constexpr const char *ParamNames[] = {"address-family"};
  CreateTcpSocket(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<NetResult<Runtime::Component::Own<TcpSocket>>>
  body(const Runtime::Component::CallingFrame &Frame,
       WasiComponent::IpAddressFamily Family);
};

/// `[method]tcp-socket.start-bind`
class TcpStartBind : public SocketFunction<TcpStartBind> {
public:
  static constexpr const char *ParamNames[] = {"self", "network",
                                               "local-address"};
  TcpStartBind(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<NetResult<Runtime::Component::WitUnit>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self,
       Runtime::Component::Borrow<Network> NetworkHandle,
       WasiComponent::IpSocketAddress Local);
};

/// `[method]tcp-socket.finish-bind: func() -> result<_, error-code>`
class TcpFinishBind : public SocketFunction<TcpFinishBind> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  TcpFinishBind(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<NetResult<Runtime::Component::WitUnit>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self);
};

/// `[method]tcp-socket.start-connect`
class TcpStartConnect : public SocketFunction<TcpStartConnect> {
public:
  static constexpr const char *ParamNames[] = {"self", "network",
                                               "remote-address"};
  TcpStartConnect(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<NetResult<Runtime::Component::WitUnit>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self,
       Runtime::Component::Borrow<Network> NetworkHandle,
       WasiComponent::IpSocketAddress Remote);
};

/// `[method]tcp-socket.finish-connect`
class TcpFinishConnect : public SocketFunction<TcpFinishConnect> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  TcpFinishConnect(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<NetResult<std::tuple<Runtime::Component::Own<InputStream>,
                              Runtime::Component::Own<OutputStream>>>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self);
};

/// `[method]tcp-socket.start-listen: func() -> result<_, error-code>`
class TcpStartListen : public SocketFunction<TcpStartListen> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  TcpStartListen(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<NetResult<Runtime::Component::WitUnit>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self);
};

/// `[method]tcp-socket.finish-listen: func() -> result<_, error-code>`
class TcpFinishListen : public SocketFunction<TcpFinishListen> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  TcpFinishListen(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<NetResult<Runtime::Component::WitUnit>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self);
};

/// `[method]tcp-socket.accept`
class TcpAccept : public SocketFunction<TcpAccept> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  TcpAccept(SocketsHost &HostSockets) noexcept : SocketFunction(HostSockets) {}
  Expect<NetResult<std::tuple<Runtime::Component::Own<TcpSocket>,
                              Runtime::Component::Own<InputStream>,
                              Runtime::Component::Own<OutputStream>>>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self);
};

/// `[method]tcp-socket.local-address` and `remote-address`
class TcpAddress : public SocketFunction<TcpAddress> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  TcpAddress(SocketsHost &HostSockets, bool IsRemote) noexcept
      : SocketFunction(HostSockets), IsRemote(IsRemote) {}
  Expect<NetResult<WasiComponent::IpSocketAddress>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self);

private:
  bool IsRemote;
};

/// `[method]tcp-socket.is-listening: func() -> bool`
class TcpIsListening : public SocketFunction<TcpIsListening> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  TcpIsListening(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<bool> body(const Runtime::Component::CallingFrame &Frame,
                    Runtime::Component::Borrow<TcpSocket> Self);
};

/// `[method]tcp-socket.address-family: func() -> ip-address-family`
class TcpAddressFamily : public SocketFunction<TcpAddressFamily> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  TcpAddressFamily(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<WasiComponent::IpAddressFamily>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self);
};

/// `[method]tcp-socket.set-listen-backlog-size`
class TcpSetListenBacklogSize : public SocketFunction<TcpSetListenBacklogSize> {
public:
  static constexpr const char *ParamNames[] = {"self", "value"};
  TcpSetListenBacklogSize(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<NetResult<Runtime::Component::WitUnit>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self, uint64_t Value);
};

/// `[method]tcp-socket.keep-alive-enabled: func() -> result<bool, error-code>`
class TcpGetBoolOption : public SocketFunction<TcpGetBoolOption> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  TcpGetBoolOption(SocketsHost &HostSockets,
                   WasiComponent::SocketOption Option) noexcept
      : SocketFunction(HostSockets), Option(Option) {}
  Expect<NetResult<bool>> body(const Runtime::Component::CallingFrame &Frame,
                               Runtime::Component::Borrow<TcpSocket> Self);

private:
  WasiComponent::SocketOption Option;
};

/// `[method]tcp-socket.set-keep-alive-enabled`
class TcpSetBoolOption : public SocketFunction<TcpSetBoolOption> {
public:
  static constexpr const char *ParamNames[] = {"self", "value"};
  TcpSetBoolOption(SocketsHost &HostSockets,
                   WasiComponent::SocketOption Option) noexcept
      : SocketFunction(HostSockets), Option(Option) {}
  Expect<NetResult<Runtime::Component::WitUnit>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self, bool Value);

private:
  WasiComponent::SocketOption Option;
};

/// The getters of the `u64` and `duration` options of `tcp-socket`.
class TcpGetU64Option : public SocketFunction<TcpGetU64Option> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  TcpGetU64Option(SocketsHost &HostSockets,
                  WasiComponent::SocketOption Option) noexcept
      : SocketFunction(HostSockets), Option(Option) {}
  Expect<NetResult<uint64_t>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self);

private:
  WasiComponent::SocketOption Option;
};

/// The setters of the `u64` and `duration` options of `tcp-socket`.
class TcpSetU64Option : public SocketFunction<TcpSetU64Option> {
public:
  static constexpr const char *ParamNames[] = {"self", "value"};
  TcpSetU64Option(SocketsHost &HostSockets,
                  WasiComponent::SocketOption Option) noexcept
      : SocketFunction(HostSockets), Option(Option) {}
  Expect<NetResult<Runtime::Component::WitUnit>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self, uint64_t Value);

private:
  WasiComponent::SocketOption Option;
};

/// `[method]tcp-socket.keep-alive-count: func() -> result<u32, error-code>`
class TcpGetU32Option : public SocketFunction<TcpGetU32Option> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  TcpGetU32Option(SocketsHost &HostSockets,
                  WasiComponent::SocketOption Option) noexcept
      : SocketFunction(HostSockets), Option(Option) {}
  Expect<NetResult<uint32_t>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self);

private:
  WasiComponent::SocketOption Option;
};

/// `[method]tcp-socket.set-keep-alive-count`
class TcpSetU32Option : public SocketFunction<TcpSetU32Option> {
public:
  static constexpr const char *ParamNames[] = {"self", "value"};
  TcpSetU32Option(SocketsHost &HostSockets,
                  WasiComponent::SocketOption Option) noexcept
      : SocketFunction(HostSockets), Option(Option) {}
  Expect<NetResult<Runtime::Component::WitUnit>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self, uint32_t Value);

private:
  WasiComponent::SocketOption Option;
};

/// `[method]tcp-socket.hop-limit: func() -> result<u8, error-code>`
class TcpGetU8Option : public SocketFunction<TcpGetU8Option> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  TcpGetU8Option(SocketsHost &HostSockets,
                 WasiComponent::SocketOption Option) noexcept
      : SocketFunction(HostSockets), Option(Option) {}
  Expect<NetResult<uint8_t>> body(const Runtime::Component::CallingFrame &Frame,
                                  Runtime::Component::Borrow<TcpSocket> Self);

private:
  WasiComponent::SocketOption Option;
};

/// `[method]tcp-socket.set-hop-limit: func(value: u8) -> result<_, error-code>`
class TcpSetU8Option : public SocketFunction<TcpSetU8Option> {
public:
  static constexpr const char *ParamNames[] = {"self", "value"};
  TcpSetU8Option(SocketsHost &HostSockets,
                 WasiComponent::SocketOption Option) noexcept
      : SocketFunction(HostSockets), Option(Option) {}
  Expect<NetResult<Runtime::Component::WitUnit>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self, uint8_t Value);

private:
  WasiComponent::SocketOption Option;
};

/// `[method]tcp-socket.subscribe: func() -> pollable`
class TcpSubscribe : public SocketFunction<TcpSubscribe> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  TcpSubscribe(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<Runtime::Component::Own<PollSource>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self);
};

/// `[method]tcp-socket.shutdown`
class TcpShutdown : public SocketFunction<TcpShutdown> {
public:
  static constexpr const char *ParamNames[] = {"self", "shutdown-type"};
  TcpShutdown(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<NetResult<Runtime::Component::WitUnit>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<TcpSocket> Self, ShutdownType Type);
};

/// `udp-create-socket.create-udp-socket`
class CreateUdpSocket : public SocketFunction<CreateUdpSocket> {
public:
  static constexpr const char *ParamNames[] = {"address-family"};
  CreateUdpSocket(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<NetResult<Runtime::Component::Own<UdpSocket>>>
  body(const Runtime::Component::CallingFrame &Frame,
       WasiComponent::IpAddressFamily Family);
};

/// `[method]udp-socket.start-bind`
class UdpStartBind : public SocketFunction<UdpStartBind> {
public:
  static constexpr const char *ParamNames[] = {"self", "network",
                                               "local-address"};
  UdpStartBind(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<NetResult<Runtime::Component::WitUnit>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<UdpSocket> Self,
       Runtime::Component::Borrow<Network> NetworkHandle,
       WasiComponent::IpSocketAddress Local);
};

/// `[method]udp-socket.finish-bind: func() -> result<_, error-code>`
class UdpFinishBind : public SocketFunction<UdpFinishBind> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  UdpFinishBind(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<NetResult<Runtime::Component::WitUnit>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<UdpSocket> Self);
};

/// `[method]udp-socket.stream`
class UdpStream : public SocketFunction<UdpStream> {
public:
  static constexpr const char *ParamNames[] = {"self", "remote-address"};
  UdpStream(SocketsHost &HostSockets) noexcept : SocketFunction(HostSockets) {}
  Expect<NetResult<std::tuple<Runtime::Component::Own<IncomingDatagramStream>,
                              Runtime::Component::Own<OutgoingDatagramStream>>>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<UdpSocket> Self,
       std::optional<WasiComponent::IpSocketAddress> Remote);
};

/// `[method]udp-socket.local-address` and `remote-address`
class UdpAddress : public SocketFunction<UdpAddress> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  UdpAddress(SocketsHost &HostSockets, bool IsRemote) noexcept
      : SocketFunction(HostSockets), IsRemote(IsRemote) {}
  Expect<NetResult<WasiComponent::IpSocketAddress>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<UdpSocket> Self);

private:
  bool IsRemote;
};

/// `[method]udp-socket.address-family: func() -> ip-address-family`
class UdpAddressFamily : public SocketFunction<UdpAddressFamily> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  UdpAddressFamily(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<WasiComponent::IpAddressFamily>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<UdpSocket> Self);
};

/// The getters of the buffer sizes of `udp-socket`.
class UdpGetU64Option : public SocketFunction<UdpGetU64Option> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  UdpGetU64Option(SocketsHost &HostSockets,
                  WasiComponent::SocketOption Option) noexcept
      : SocketFunction(HostSockets), Option(Option) {}
  Expect<NetResult<uint64_t>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<UdpSocket> Self);

private:
  WasiComponent::SocketOption Option;
};

/// The setters of the buffer sizes of `udp-socket`.
class UdpSetU64Option : public SocketFunction<UdpSetU64Option> {
public:
  static constexpr const char *ParamNames[] = {"self", "value"};
  UdpSetU64Option(SocketsHost &HostSockets,
                  WasiComponent::SocketOption Option) noexcept
      : SocketFunction(HostSockets), Option(Option) {}
  Expect<NetResult<Runtime::Component::WitUnit>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<UdpSocket> Self, uint64_t Value);

private:
  WasiComponent::SocketOption Option;
};

/// `[method]udp-socket.unicast-hop-limit: func() -> result<u8, error-code>`
class UdpGetU8Option : public SocketFunction<UdpGetU8Option> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  UdpGetU8Option(SocketsHost &HostSockets,
                 WasiComponent::SocketOption Option) noexcept
      : SocketFunction(HostSockets), Option(Option) {}
  Expect<NetResult<uint8_t>> body(const Runtime::Component::CallingFrame &Frame,
                                  Runtime::Component::Borrow<UdpSocket> Self);

private:
  WasiComponent::SocketOption Option;
};

/// `[method]udp-socket.set-unicast-hop-limit`
class UdpSetU8Option : public SocketFunction<UdpSetU8Option> {
public:
  static constexpr const char *ParamNames[] = {"self", "value"};
  UdpSetU8Option(SocketsHost &HostSockets,
                 WasiComponent::SocketOption Option) noexcept
      : SocketFunction(HostSockets), Option(Option) {}
  Expect<NetResult<Runtime::Component::WitUnit>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<UdpSocket> Self, uint8_t Value);

private:
  WasiComponent::SocketOption Option;
};

/// `[method]udp-socket.subscribe: func() -> pollable`
class UdpSubscribe : public SocketFunction<UdpSubscribe> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  UdpSubscribe(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<Runtime::Component::Own<PollSource>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<UdpSocket> Self);
};

/// `[method]incoming-datagram-stream.receive`
class IncomingDatagramStreamReceive
    : public SocketFunction<IncomingDatagramStreamReceive> {
public:
  static constexpr const char *ParamNames[] = {"self", "max-results"};
  IncomingDatagramStreamReceive(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<NetResult<std::vector<IncomingDatagram>>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<IncomingDatagramStream> Self,
       uint64_t MaxResults);
};

/// `[method]incoming-datagram-stream.subscribe: func() -> pollable`
class IncomingDatagramStreamSubscribe
    : public SocketFunction<IncomingDatagramStreamSubscribe> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  IncomingDatagramStreamSubscribe(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<Runtime::Component::Own<PollSource>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<IncomingDatagramStream> Self);
};

/// `[method]outgoing-datagram-stream.check-send`
class OutgoingDatagramStreamCheckSend
    : public SocketFunction<OutgoingDatagramStreamCheckSend> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  OutgoingDatagramStreamCheckSend(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<NetResult<uint64_t>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutgoingDatagramStream> Self);
};

/// `[method]outgoing-datagram-stream.send`
class OutgoingDatagramStreamSend
    : public SocketFunction<OutgoingDatagramStreamSend> {
public:
  static constexpr const char *ParamNames[] = {"self", "datagrams"};
  OutgoingDatagramStreamSend(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<NetResult<uint64_t>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutgoingDatagramStream> Self,
       std::vector<OutgoingDatagram> Datagrams);
};

/// `[method]outgoing-datagram-stream.subscribe: func() -> pollable`
class OutgoingDatagramStreamSubscribe
    : public SocketFunction<OutgoingDatagramStreamSubscribe> {
public:
  static constexpr const char *ParamNames[] = {"self"};
  OutgoingDatagramStreamSubscribe(SocketsHost &HostSockets) noexcept
      : SocketFunction(HostSockets) {}
  Expect<Runtime::Component::Own<PollSource>>
  body(const Runtime::Component::CallingFrame &Frame,
       Runtime::Component::Borrow<OutgoingDatagramStream> Self);
};

/// `wasi:sockets/network@0.2.12`
class NetworkInstance : public Runtime::Instance::ComponentInstance {
public:
  NetworkInstance(SocketsHost &HostSockets);
};

/// `wasi:sockets/instance-network@0.2.12`
class InstanceNetworkInstance : public Runtime::Instance::ComponentInstance {
public:
  InstanceNetworkInstance(SocketsHost &HostSockets);
};

/// `wasi:sockets/ip-name-lookup@0.2.12`
class IpNameLookupInstance : public Runtime::Instance::ComponentInstance {
public:
  IpNameLookupInstance(SocketsHost &HostSockets);
};

/// `wasi:sockets/tcp@0.2.12`
class TcpInstance : public Runtime::Instance::ComponentInstance {
public:
  TcpInstance(SocketsHost &HostSockets);
};

/// `wasi:sockets/tcp-create-socket@0.2.12`
class TcpCreateSocketInstance : public Runtime::Instance::ComponentInstance {
public:
  TcpCreateSocketInstance(SocketsHost &HostSockets);
};

/// `wasi:sockets/udp@0.2.12`
class UdpInstance : public Runtime::Instance::ComponentInstance {
public:
  UdpInstance(SocketsHost &HostSockets);
};

/// `wasi:sockets/udp-create-socket@0.2.12`
class UdpCreateSocketInstance : public Runtime::Instance::ComponentInstance {
public:
  UdpCreateSocketInstance(SocketsHost &HostSockets);
};

/// The seven instances of `wasi:sockets@0.2.12`, in order.
std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newSocketsInstances(SocketsHost &HostSockets);

} // namespace WasiP2
} // namespace Host
} // namespace WasmEdge
