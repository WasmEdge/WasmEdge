// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/spdlog.h"
#include "host/wasi/component/node.h"
#include "host/wasi/component/sockets.h"
#include "host/wasi/p2/sockets.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace std::literals;

namespace WasmEdge {
namespace Host {
namespace WasiP2 {

namespace {

// The datagrams one `send` or `receive` handles at most.
constexpr uint64_t MaxDatagrams = 64;

NetworkError getError(__wasi_errno_t Errno) noexcept {
  switch (Errno) {
  case __WASI_ERRNO_ACCES:
  case __WASI_ERRNO_PERM:
  case __WASI_ERRNO_NOTCAPABLE:
    return NetworkError::AccessDenied;
  case __WASI_ERRNO_NOTSUP:
  case __WASI_ERRNO_AFNOSUPPORT:
  case __WASI_ERRNO_PROTONOSUPPORT:
  case __WASI_ERRNO_PROTOTYPE:
    return NetworkError::NotSupported;
  case __WASI_ERRNO_INVAL:
  case __WASI_ERRNO_DOM:
    return NetworkError::InvalidArgument;
  case __WASI_ERRNO_NOMEM:
  case __WASI_ERRNO_NOBUFS:
  case __WASI_ERRNO_AIMEMORY:
    return NetworkError::OutOfMemory;
  case __WASI_ERRNO_TIMEDOUT:
    return NetworkError::Timeout;
  case __WASI_ERRNO_AGAIN:
    return NetworkError::WouldBlock;
  case __WASI_ERRNO_ALREADY:
    return NetworkError::ConcurrencyConflict;
  case __WASI_ERRNO_ISCONN:
  case __WASI_ERRNO_NOTCONN:
  case __WASI_ERRNO_INPROGRESS:
  case __WASI_ERRNO_DESTADDRREQ:
    return NetworkError::InvalidState;
  case __WASI_ERRNO_MFILE:
  case __WASI_ERRNO_NFILE:
    return NetworkError::NewSocketLimit;
  case __WASI_ERRNO_ADDRNOTAVAIL:
    return NetworkError::AddressNotBindable;
  case __WASI_ERRNO_ADDRINUSE:
    return NetworkError::AddressInUse;
  case __WASI_ERRNO_NETUNREACH:
  case __WASI_ERRNO_HOSTUNREACH:
  case __WASI_ERRNO_NETDOWN:
    return NetworkError::RemoteUnreachable;
  case __WASI_ERRNO_CONNREFUSED:
    return NetworkError::ConnectionRefused;
  case __WASI_ERRNO_CONNRESET:
  case __WASI_ERRNO_NETRESET:
    return NetworkError::ConnectionReset;
  case __WASI_ERRNO_CONNABORTED:
    return NetworkError::ConnectionAborted;
  case __WASI_ERRNO_MSGSIZE:
    return NetworkError::DatagramTooLarge;
  case __WASI_ERRNO_AIAGAIN:
    return NetworkError::TemporaryResolverFailure;
  case __WASI_ERRNO_AINONAME:
  case __WASI_ERRNO_AINODATA:
  case __WASI_ERRNO_AIADDRFAMILY:
    return NetworkError::NameUnresolvable;
  case __WASI_ERRNO_AIBADFLAG:
  case __WASI_ERRNO_AIFAMILY:
  case __WASI_ERRNO_AISOCKTYPE:
  case __WASI_ERRNO_AISERVICE:
    return NetworkError::InvalidArgument;
  case __WASI_ERRNO_AIFAIL:
  case __WASI_ERRNO_AISYSTEM:
    return NetworkError::PermanentResolverFailure;
  default:
    return NetworkError::Unknown;
  }
}

// The error of a failed datagram call: a reset tells an unreachable remote.
NetworkError getDatagramError(__wasi_errno_t Errno) noexcept {
  if (Errno == __WASI_ERRNO_CONNRESET || Errno == __WASI_ERRNO_NETRESET) {
    return NetworkError::RemoteUnreachable;
  }
  return getError(Errno);
}

template <typename T> NetResult<T> fail(NetworkError Err) noexcept {
  return Unexpected<NetworkError>(Err);
}

NetResult<Runtime::Component::WitUnit>
getStatus(WASI::WasiExpect<void> Res) noexcept {
  if (!Res) {
    return Unexpected<NetworkError>(getError(Res.error()));
  }
  return Runtime::Component::WitUnit{};
}

// The result of reading an option of a socket.
template <typename T>
NetResult<T> getOptionResult(WASI::WasiExpect<uint64_t> Res) noexcept {
  if (!Res) {
    return fail<T>(getError(Res.error()));
  }
  return static_cast<T>(*Res);
}

// The value of Option of the socket Sock, which may be none.
template <typename T>
NetResult<T> getSocketOption(const TcpSocket *Sock,
                             WasiComponent::SocketOption Option) noexcept {
  if (!Sock || Sock->Status == TcpSocketState::ConnectInProgress ||
      Sock->Status == TcpSocketState::Closed) {
    return fail<T>(NetworkError::InvalidState);
  }
  return getOptionResult<T>(
      WasiComponent::getOption(*Sock->Node, Sock->Family, Option));
}
template <typename T>
NetResult<T> getSocketOption(const UdpSocket *Sock,
                             WasiComponent::SocketOption Option) noexcept {
  if (!Sock) {
    return fail<T>(NetworkError::InvalidState);
  }
  return getOptionResult<T>(
      WasiComponent::getOption(*Sock->Node, Sock->Family, Option));
}

// Set Option of the socket Sock, which may be none, to Value.
NetResult<Runtime::Component::WitUnit>
setSocketOption(const TcpSocket *Sock, WasiComponent::SocketOption Option,
                uint64_t Value) noexcept {
  if (!Sock || Sock->Status == TcpSocketState::ConnectInProgress ||
      Sock->Status == TcpSocketState::Closed) {
    return fail<Runtime::Component::WitUnit>(NetworkError::InvalidState);
  }
  return getStatus(
      WasiComponent::setOption(*Sock->Node, Sock->Family, Option, Value));
}
NetResult<Runtime::Component::WitUnit>
setSocketOption(const UdpSocket *Sock, WasiComponent::SocketOption Option,
                uint64_t Value) noexcept {
  if (!Sock) {
    return fail<Runtime::Component::WitUnit>(NetworkError::InvalidState);
  }
  return getStatus(
      WasiComponent::setOption(*Sock->Node, Sock->Family, Option, Value));
}

// A pollable over the TCP socket Rep names: a connect waits for its outcome,
// a listener for a client, and any other socket is ready.
class TcpReadySource : public PollSource {
public:
  TcpReadySource(SocketsHost &HostSockets, uint64_t SocketRep) noexcept
      : Sockets(HostSockets), Rep(SocketRep) {}
  bool isReady() noexcept override {
    const TcpSocket *Sock = getWaitingSocket();
    return !Sock ||
           WasiComponent::isReady(
               *Sock->Node, Sock->Status == TcpSocketState::ConnectInProgress);
  }
  void addInterest(std::optional<std::chrono::steady_clock::time_point> &,
                   std::vector<PollEntry> &Entries) noexcept override {
    const TcpSocket *Sock = getWaitingSocket();
    if (!Sock) {
      return;
    }
    if (auto Handle = Sock->Node->getNativeHandler()) {
      Entries.push_back(PollEntry{
          *Handle, Sock->Status == TcpSocketState::ConnectInProgress, false});
    }
  }

private:
  // The socket while it waits for the system: a listener, or a connect whose
  // outcome is not known yet.
  const TcpSocket *getWaitingSocket() const noexcept {
    const TcpSocket *Sock = Sockets.TcpSockets.get(Rep);
    if (!Sock || (Sock->Status != TcpSocketState::Listening &&
                  (Sock->Status != TcpSocketState::ConnectInProgress ||
                   Sock->ConnectError))) {
      return nullptr;
    }
    return Sock;
  }
  SocketsHost &Sockets;
  uint64_t Rep;
};

// A pollable over the socket of the datagram stream Rep names: ready when the
// socket can receive or send, and once the stream is out of use.
class DatagramReadySource : public PollSource {
public:
  DatagramReadySource(SocketsHost &HostSockets, uint64_t StreamRep,
                      bool IsOutgoing) noexcept
      : Sockets(HostSockets), Rep(StreamRep), IsOutgoing(IsOutgoing) {}
  bool isReady() noexcept override {
    const UdpSocket *Sock = getSocket();
    return !Sock || WasiComponent::isReady(*Sock->Node, IsOutgoing);
  }
  void addInterest(std::optional<std::chrono::steady_clock::time_point> &,
                   std::vector<PollEntry> &Entries) noexcept override {
    const UdpSocket *Sock = getSocket();
    if (!Sock) {
      return;
    }
    if (auto Handle = Sock->Node->getNativeHandler()) {
      Entries.push_back(PollEntry{*Handle, IsOutgoing, false});
    }
  }

private:
  const UdpSocket *getSocket() const noexcept {
    return IsOutgoing
               ? Sockets.getSocket(
                     Runtime::Component::Borrow<OutgoingDatagramStream>{Rep})
               : Sockets.getSocket(
                     Runtime::Component::Borrow<IncomingDatagramStream>{Rep});
  }
  SocketsHost &Sockets;
  uint64_t Rep;
  bool IsOutgoing;
};

} // namespace

Expect<Runtime::Component::Own<Network>>
InstanceNetwork::body(const Runtime::Component::CallingFrame &) {
  return Runtime::Component::Own<Network>{1};
}

Expect<NetResult<Runtime::Component::Own<ResolveAddressStream>>>
ResolveAddresses::body(const Runtime::Component::CallingFrame &,
                       Runtime::Component::Borrow<Network>, std::string Name) {
  auto Res = WasiComponent::getHostAddresses(Name);
  if (!Res && Res.error() == __WASI_ERRNO_INVAL) {
    return fail<Runtime::Component::Own<ResolveAddressStream>>(
        NetworkError::InvalidArgument);
  }
  // A lookup that failed is told by the stream, not by the call.
  auto Stream = std::make_unique<ResolveAddressStream>();
  if (Res) {
    Stream->Addresses = std::move(*Res);
  } else {
    Stream->Failure = getError(Res.error());
  }
  return NetResult<Runtime::Component::Own<ResolveAddressStream>>(
      Runtime::Component::Own<ResolveAddressStream>{
          Sockets.ResolveAddressStreams.add(std::move(Stream))});
}

Expect<NetResult<std::optional<WasiComponent::IpAddress>>>
ResolveNextAddress::body(
    const Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<ResolveAddressStream> Self) {
  auto *Stream = Sockets.ResolveAddressStreams.get(Self.Rep);
  if (!Stream) {
    return fail<std::optional<WasiComponent::IpAddress>>(
        NetworkError::InvalidState);
  }
  if (Stream->Failure) {
    return fail<std::optional<WasiComponent::IpAddress>>(*Stream->Failure);
  }
  if (Stream->Next >= Stream->Addresses.size()) {
    return NetResult<std::optional<WasiComponent::IpAddress>>(std::nullopt);
  }
  return NetResult<std::optional<WasiComponent::IpAddress>>(
      Stream->Addresses[Stream->Next++]);
}

Expect<Runtime::Component::Own<PollSource>> ResolveAddressStreamSubscribe::body(
    const Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<ResolveAddressStream>) {
  return Runtime::Component::Own<PollSource>{
      Sockets.Io.getPollables().add(std::make_unique<DeadlineSource>(0))};
}

Expect<NetResult<Runtime::Component::Own<TcpSocket>>>
CreateTcpSocket::body(const Runtime::Component::CallingFrame &,
                      WasiComponent::IpAddressFamily Family) {
  auto Node = WasiComponent::newSocket(Family, __WASI_SOCK_TYPE_SOCK_STREAM);
  if (!Node) {
    return fail<Runtime::Component::Own<TcpSocket>>(getError(Node.error()));
  }
  auto Sock = std::make_unique<TcpSocket>();
  Sock->Node = std::move(*Node);
  Sock->Family = Family;
  return NetResult<Runtime::Component::Own<TcpSocket>>(
      Runtime::Component::Own<TcpSocket>{
          Sockets.TcpSockets.add(std::move(Sock))});
}

Expect<NetResult<Runtime::Component::WitUnit>>
TcpStartBind::body(const Runtime::Component::CallingFrame &,
                   Runtime::Component::Borrow<TcpSocket> Self,
                   Runtime::Component::Borrow<Network>,
                   WasiComponent::IpSocketAddress Local) {
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock) {
    return fail<Runtime::Component::WitUnit>(NetworkError::InvalidState);
  }
  if (Sock->isInProgress()) {
    return fail<Runtime::Component::WitUnit>(NetworkError::ConcurrencyConflict);
  }
  if (Sock->Status != TcpSocketState::Unbound) {
    return fail<Runtime::Component::WitUnit>(NetworkError::InvalidState);
  }
  if (!Local.isValidForFamily(Sock->Family) || !Local.isUnicast()) {
    return fail<Runtime::Component::WitUnit>(NetworkError::InvalidArgument);
  }
  // A bind that fails says so at once, and nothing is in progress.
  if (auto Res = WasiComponent::bindTcp(*Sock->Node, Local); !Res) {
    return getStatus(Res);
  }
  Sock->Status = TcpSocketState::BindInProgress;
  return NetResult<Runtime::Component::WitUnit>(Runtime::Component::WitUnit{});
}

Expect<NetResult<Runtime::Component::WitUnit>>
TcpFinishBind::body(const Runtime::Component::CallingFrame &,
                    Runtime::Component::Borrow<TcpSocket> Self) {
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock) {
    return fail<Runtime::Component::WitUnit>(NetworkError::InvalidState);
  }
  if (Sock->Status != TcpSocketState::BindInProgress) {
    return fail<Runtime::Component::WitUnit>(NetworkError::NotInProgress);
  }
  Sock->Status = TcpSocketState::Bound;
  return NetResult<Runtime::Component::WitUnit>(Runtime::Component::WitUnit{});
}

Expect<NetResult<Runtime::Component::WitUnit>>
TcpStartConnect::body(const Runtime::Component::CallingFrame &,
                      Runtime::Component::Borrow<TcpSocket> Self,
                      Runtime::Component::Borrow<Network>,
                      WasiComponent::IpSocketAddress Remote) {
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock) {
    return fail<Runtime::Component::WitUnit>(NetworkError::InvalidState);
  }
  if (Sock->isInProgress()) {
    return fail<Runtime::Component::WitUnit>(NetworkError::ConcurrencyConflict);
  }
  if (Sock->Status != TcpSocketState::Unbound &&
      Sock->Status != TcpSocketState::Bound) {
    return fail<Runtime::Component::WitUnit>(NetworkError::InvalidState);
  }
  if (!Remote.isValidForFamily(Sock->Family) || !Remote.isUnicast() ||
      !Remote.isValidRemote()) {
    return fail<Runtime::Component::WitUnit>(NetworkError::InvalidArgument);
  }
  // The connection is made while the guest goes on: `finish-connect` tells.
  auto Res = WasiComponent::sockConnect(*Sock->Node, Remote);
  Sock->Status = TcpSocketState::ConnectInProgress;
  Sock->ConnectError.reset();
  if (!Res && !WasiComponent::isPending(Res.error())) {
    Sock->ConnectError = getError(Res.error());
  }
  return NetResult<Runtime::Component::WitUnit>(Runtime::Component::WitUnit{});
}

Expect<NetResult<std::tuple<Runtime::Component::Own<InputStream>,
                            Runtime::Component::Own<OutputStream>>>>
TcpFinishConnect::body(const Runtime::Component::CallingFrame &,
                       Runtime::Component::Borrow<TcpSocket> Self) {
  auto Fail = [](NetworkError Err) {
    return NetResult<std::tuple<Runtime::Component::Own<InputStream>,
                                Runtime::Component::Own<OutputStream>>>(
        Unexpected<NetworkError>(Err));
  };
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock) {
    return Fail(NetworkError::InvalidState);
  }
  if (Sock->Status != TcpSocketState::ConnectInProgress) {
    return Fail(NetworkError::NotInProgress);
  }
  if (!Sock->ConnectError) {
    if (!WasiComponent::isReady(*Sock->Node, true)) {
      return Fail(NetworkError::WouldBlock);
    }
    // The socket is writable: the attempt ended, well or with an error.
    if (auto Res = WasiComponent::getConnectResult(*Sock->Node); !Res) {
      Sock->ConnectError = getError(Res.error());
    }
  }
  if (Sock->ConnectError) {
    const NetworkError Err = *Sock->ConnectError;
    Sock->ConnectError.reset();
    Sock->Status = TcpSocketState::Closed;
    return Fail(Err);
  }
  Sock->Status = TcpSocketState::Connected;
  auto Streams = Sockets.Io.newSocketStreams(Sock->Node);
  Sock->InputRep = std::get<0>(Streams).Rep;
  Sock->OutputRep = std::get<1>(Streams).Rep;
  return NetResult<std::tuple<Runtime::Component::Own<InputStream>,
                              Runtime::Component::Own<OutputStream>>>(
      std::move(Streams));
}

Expect<NetResult<Runtime::Component::WitUnit>>
TcpStartListen::body(const Runtime::Component::CallingFrame &,
                     Runtime::Component::Borrow<TcpSocket> Self) {
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock) {
    return fail<Runtime::Component::WitUnit>(NetworkError::InvalidState);
  }
  if (Sock->isInProgress()) {
    return fail<Runtime::Component::WitUnit>(NetworkError::ConcurrencyConflict);
  }
  if (Sock->Status != TcpSocketState::Bound) {
    return fail<Runtime::Component::WitUnit>(NetworkError::InvalidState);
  }
  // A socket that cannot listen says so at once, and is of no more use.
  if (auto Res = Sock->Node->sockListen(static_cast<int32_t>(Sock->Backlog));
      !Res) {
    Sock->Status = TcpSocketState::Closed;
    return getStatus(Res);
  }
  Sock->Status = TcpSocketState::ListenInProgress;
  return NetResult<Runtime::Component::WitUnit>(Runtime::Component::WitUnit{});
}

Expect<NetResult<Runtime::Component::WitUnit>>
TcpFinishListen::body(const Runtime::Component::CallingFrame &,
                      Runtime::Component::Borrow<TcpSocket> Self) {
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock) {
    return fail<Runtime::Component::WitUnit>(NetworkError::InvalidState);
  }
  if (Sock->Status != TcpSocketState::ListenInProgress) {
    return fail<Runtime::Component::WitUnit>(NetworkError::NotInProgress);
  }
  Sock->Status = TcpSocketState::Listening;
  return NetResult<Runtime::Component::WitUnit>(Runtime::Component::WitUnit{});
}

Expect<NetResult<std::tuple<Runtime::Component::Own<TcpSocket>,
                            Runtime::Component::Own<InputStream>,
                            Runtime::Component::Own<OutputStream>>>>
TcpAccept::body(const Runtime::Component::CallingFrame &,
                Runtime::Component::Borrow<TcpSocket> Self) {
  auto Fail = [](NetworkError Err) {
    return NetResult<std::tuple<Runtime::Component::Own<TcpSocket>,
                                Runtime::Component::Own<InputStream>,
                                Runtime::Component::Own<OutputStream>>>(
        Unexpected<NetworkError>(Err));
  };
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock || !Sock->isListening()) {
    return Fail(NetworkError::InvalidState);
  }
  auto Node = Sock->Node->sockAccept(__WASI_FDFLAGS_NONBLOCK);
  if (!Node) {
    if (WasiComponent::isPending(Node.error())) {
      return Fail(NetworkError::WouldBlock);
    }
    // Linux answers with the error a client left behind: its connection is
    // the one that failed, not the listener.
    switch (Node.error()) {
    case __WASI_ERRNO_CONNRESET:
    case __WASI_ERRNO_NETRESET:
    case __WASI_ERRNO_HOSTUNREACH:
    case __WASI_ERRNO_NETDOWN:
    case __WASI_ERRNO_NETUNREACH:
    case __WASI_ERRNO_PROTO:
    case __WASI_ERRNO_NOPROTOOPT:
    case __WASI_ERRNO_NOTSUP:
      return Fail(NetworkError::ConnectionAborted);
    default:
      return Fail(getError(Node.error()));
    }
  }
  auto Client = std::make_unique<TcpSocket>();
  Client->Node = std::move(*Node);
  Client->Family = Sock->Family;
  Client->Status = TcpSocketState::Connected;
  if (auto Peer = WasiComponent::getNodeAddress(*Client->Node, true)) {
    Client->Remote = std::move(*Peer);
  }
  auto Streams = Sockets.Io.newSocketStreams(Client->Node);
  Client->InputRep = std::get<0>(Streams).Rep;
  Client->OutputRep = std::get<1>(Streams).Rep;
  const Runtime::Component::Own<TcpSocket> Handle{
      Sockets.TcpSockets.add(std::move(Client))};
  return NetResult<std::tuple<Runtime::Component::Own<TcpSocket>,
                              Runtime::Component::Own<InputStream>,
                              Runtime::Component::Own<OutputStream>>>(
      std::make_tuple(Handle, std::get<0>(Streams), std::get<1>(Streams)));
}

Expect<NetResult<WasiComponent::IpSocketAddress>>
TcpAddress::body(const Runtime::Component::CallingFrame &,
                 Runtime::Component::Borrow<TcpSocket> Self) {
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock || (IsRemote ? Sock->Status != TcpSocketState::Connected
                         : Sock->Status == TcpSocketState::Unbound ||
                               Sock->Status == TcpSocketState::Closed)) {
    return fail<WasiComponent::IpSocketAddress>(NetworkError::InvalidState);
  }
  if (IsRemote && Sock->Remote) {
    return NetResult<WasiComponent::IpSocketAddress>(*Sock->Remote);
  }
  auto Res = WasiComponent::getNodeAddress(*Sock->Node, IsRemote);
  if (!Res) {
    return fail<WasiComponent::IpSocketAddress>(getError(Res.error()));
  }
  if (IsRemote) {
    Sock->Remote = *Res;
  }
  return NetResult<WasiComponent::IpSocketAddress>(std::move(*Res));
}

Expect<bool> TcpIsListening::body(const Runtime::Component::CallingFrame &,
                                  Runtime::Component::Borrow<TcpSocket> Self) {
  auto *Sock = Sockets.getSocket(Self);
  return Sock && Sock->isListening();
}

Expect<WasiComponent::IpAddressFamily>
TcpAddressFamily::body(const Runtime::Component::CallingFrame &,
                       Runtime::Component::Borrow<TcpSocket> Self) {
  auto *Sock = Sockets.getSocket(Self);
  return Sock ? Sock->Family : WasiComponent::IpAddressFamily::Ipv4;
}

Expect<NetResult<Runtime::Component::WitUnit>>
TcpSetListenBacklogSize::body(const Runtime::Component::CallingFrame &,
                              Runtime::Component::Borrow<TcpSocket> Self,
                              uint64_t Value) {
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock) {
    return fail<Runtime::Component::WitUnit>(NetworkError::InvalidState);
  }
  if (Value == 0) {
    return fail<Runtime::Component::WitUnit>(NetworkError::InvalidArgument);
  }
  if (Sock->Status == TcpSocketState::ConnectInProgress ||
      Sock->Status == TcpSocketState::Connected ||
      Sock->Status == TcpSocketState::Closed) {
    return fail<Runtime::Component::WitUnit>(NetworkError::InvalidState);
  }
  Sock->Backlog = std::min<uint64_t>(Value, 4096);
  // A system that cannot change the backlog of a listener does not support it.
  if (Sock->isListening() &&
      !Sock->Node->sockListen(static_cast<int32_t>(Sock->Backlog))) {
    return fail<Runtime::Component::WitUnit>(NetworkError::NotSupported);
  }
  return NetResult<Runtime::Component::WitUnit>(Runtime::Component::WitUnit{});
}

Expect<NetResult<bool>>
TcpGetBoolOption::body(const Runtime::Component::CallingFrame &,
                       Runtime::Component::Borrow<TcpSocket> Self) {
  return getSocketOption<bool>(Sockets.getSocket(Self), Option);
}

Expect<NetResult<Runtime::Component::WitUnit>>
TcpSetBoolOption::body(const Runtime::Component::CallingFrame &,
                       Runtime::Component::Borrow<TcpSocket> Self, bool Value) {
  return setSocketOption(Sockets.getSocket(Self), Option, Value ? 1 : 0);
}

Expect<NetResult<uint64_t>>
TcpGetU64Option::body(const Runtime::Component::CallingFrame &,
                      Runtime::Component::Borrow<TcpSocket> Self) {
  return getSocketOption<uint64_t>(Sockets.getSocket(Self), Option);
}

Expect<NetResult<Runtime::Component::WitUnit>>
TcpSetU64Option::body(const Runtime::Component::CallingFrame &,
                      Runtime::Component::Borrow<TcpSocket> Self,
                      uint64_t Value) {
  return setSocketOption(Sockets.getSocket(Self), Option, Value);
}

Expect<NetResult<uint32_t>>
TcpGetU32Option::body(const Runtime::Component::CallingFrame &,
                      Runtime::Component::Borrow<TcpSocket> Self) {
  return getSocketOption<uint32_t>(Sockets.getSocket(Self), Option);
}

Expect<NetResult<Runtime::Component::WitUnit>>
TcpSetU32Option::body(const Runtime::Component::CallingFrame &,
                      Runtime::Component::Borrow<TcpSocket> Self,
                      uint32_t Value) {
  return setSocketOption(Sockets.getSocket(Self), Option, Value);
}

Expect<NetResult<uint8_t>>
TcpGetU8Option::body(const Runtime::Component::CallingFrame &,
                     Runtime::Component::Borrow<TcpSocket> Self) {
  return getSocketOption<uint8_t>(Sockets.getSocket(Self), Option);
}

Expect<NetResult<Runtime::Component::WitUnit>>
TcpSetU8Option::body(const Runtime::Component::CallingFrame &,
                     Runtime::Component::Borrow<TcpSocket> Self,
                     uint8_t Value) {
  return setSocketOption(Sockets.getSocket(Self), Option, Value);
}

Expect<Runtime::Component::Own<PollSource>>
TcpSubscribe::body(const Runtime::Component::CallingFrame &,
                   Runtime::Component::Borrow<TcpSocket> Self) {
  return Runtime::Component::Own<PollSource>{Sockets.Io.getPollables().add(
      std::make_unique<TcpReadySource>(Sockets, Self.Rep))};
}

Expect<NetResult<Runtime::Component::WitUnit>>
TcpShutdown::body(const Runtime::Component::CallingFrame &,
                  Runtime::Component::Borrow<TcpSocket> Self,
                  ShutdownType Type) {
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock || Sock->Status != TcpSocketState::Connected) {
    return fail<Runtime::Component::WitUnit>(NetworkError::InvalidState);
  }
  // A direction shuts down once, and its stream ends with it: the input
  // reads no more, and the output sends its FIN after the bytes it holds.
  if (Type != ShutdownType::Send && !Sock->IsReceiveShut) {
    Sock->IsReceiveShut = true;
    if (auto *Input = Sockets.Io.getInputs().get(Sock->InputRep)) {
      Input->close();
    }
    Sock->Node->sockShutdown(__WASI_SDFLAGS_RD);
  }
  if (Type != ShutdownType::Receive && !Sock->IsSendShut) {
    Sock->IsSendShut = true;
    // A stream that still holds bytes, dropped or not, sends the FIN itself.
    if (!Sockets.Io.closeOutput(Sock->OutputRep)) {
      Sock->Node->sockShutdown(__WASI_SDFLAGS_WR);
    }
  }
  return NetResult<Runtime::Component::WitUnit>(Runtime::Component::WitUnit{});
}

Expect<NetResult<Runtime::Component::Own<UdpSocket>>>
CreateUdpSocket::body(const Runtime::Component::CallingFrame &,
                      WasiComponent::IpAddressFamily Family) {
  auto Node = WasiComponent::newSocket(Family, __WASI_SOCK_TYPE_SOCK_DGRAM);
  if (!Node) {
    return fail<Runtime::Component::Own<UdpSocket>>(getError(Node.error()));
  }
  auto Sock = std::make_unique<UdpSocket>();
  Sock->Node = std::move(*Node);
  Sock->Family = Family;
  return NetResult<Runtime::Component::Own<UdpSocket>>(
      Runtime::Component::Own<UdpSocket>{
          Sockets.UdpSockets.add(std::move(Sock))});
}

Expect<NetResult<Runtime::Component::WitUnit>>
UdpStartBind::body(const Runtime::Component::CallingFrame &,
                   Runtime::Component::Borrow<UdpSocket> Self,
                   Runtime::Component::Borrow<Network>,
                   WasiComponent::IpSocketAddress Local) {
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock) {
    return fail<Runtime::Component::WitUnit>(NetworkError::InvalidState);
  }
  if (Sock->Status == UdpSocketState::BindInProgress) {
    return fail<Runtime::Component::WitUnit>(NetworkError::ConcurrencyConflict);
  }
  if (Sock->Status != UdpSocketState::Unbound) {
    return fail<Runtime::Component::WitUnit>(NetworkError::InvalidState);
  }
  if (!Local.isValidForFamily(Sock->Family)) {
    return fail<Runtime::Component::WitUnit>(NetworkError::InvalidArgument);
  }
  if (auto Res = WasiComponent::sockBind(*Sock->Node, Local); !Res) {
    return getStatus(Res);
  }
  Sock->Status = UdpSocketState::BindInProgress;
  return NetResult<Runtime::Component::WitUnit>(Runtime::Component::WitUnit{});
}

Expect<NetResult<Runtime::Component::WitUnit>>
UdpFinishBind::body(const Runtime::Component::CallingFrame &,
                    Runtime::Component::Borrow<UdpSocket> Self) {
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock) {
    return fail<Runtime::Component::WitUnit>(NetworkError::InvalidState);
  }
  if (Sock->Status != UdpSocketState::BindInProgress) {
    return fail<Runtime::Component::WitUnit>(NetworkError::NotInProgress);
  }
  Sock->Status = UdpSocketState::Bound;
  return NetResult<Runtime::Component::WitUnit>(Runtime::Component::WitUnit{});
}

Expect<NetResult<std::tuple<Runtime::Component::Own<IncomingDatagramStream>,
                            Runtime::Component::Own<OutgoingDatagramStream>>>>
UdpStream::body(const Runtime::Component::CallingFrame &,
                Runtime::Component::Borrow<UdpSocket> Self,
                std::optional<WasiComponent::IpSocketAddress> Remote) {
  auto Fail = [](NetworkError Err) {
    return NetResult<
        std::tuple<Runtime::Component::Own<IncomingDatagramStream>,
                   Runtime::Component::Own<OutgoingDatagramStream>>>(
        Unexpected<NetworkError>(Err));
  };
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock || Sock->Status == UdpSocketState::Unbound) {
    return Fail(NetworkError::InvalidState);
  }
  if (Remote &&
      (!Remote->isValidForFamily(Sock->Family) || !Remote->isValidRemote())) {
    return Fail(NetworkError::InvalidArgument);
  }
  std::optional<WasiComponent::IpSocketAddress> Local;
  if (Remote) {
    auto Route = WasiComponent::getRouteAddress(*Sock->Node, *Remote);
    if (!Route) {
      return Fail(getDatagramError(Route.error()));
    }
    Local = std::move(*Route);
  }
  // The streams keep to the peer themselves, with no connection of the
  // system to dissolve; the pair handed out before is out of use.
  Sock->Remote = std::move(Remote);
  Sock->Local = std::move(Local);
  ++Sock->StreamGeneration;
  auto Incoming = std::make_unique<IncomingDatagramStream>();
  Incoming->SocketRep = Self.Rep;
  Incoming->Generation = Sock->StreamGeneration;
  auto Outgoing = std::make_unique<OutgoingDatagramStream>();
  Outgoing->SocketRep = Self.Rep;
  Outgoing->Generation = Sock->StreamGeneration;
  return NetResult<std::tuple<Runtime::Component::Own<IncomingDatagramStream>,
                              Runtime::Component::Own<OutgoingDatagramStream>>>(
      std::make_tuple(
          Runtime::Component::Own<IncomingDatagramStream>{
              Sockets.IncomingDatagramStreams.add(std::move(Incoming))},
          Runtime::Component::Own<OutgoingDatagramStream>{
              Sockets.OutgoingDatagramStreams.add(std::move(Outgoing))}));
}

Expect<NetResult<WasiComponent::IpSocketAddress>>
UdpAddress::body(const Runtime::Component::CallingFrame &,
                 Runtime::Component::Borrow<UdpSocket> Self) {
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock) {
    return fail<WasiComponent::IpSocketAddress>(NetworkError::InvalidState);
  }
  if (IsRemote) {
    if (!Sock->Remote) {
      return fail<WasiComponent::IpSocketAddress>(NetworkError::InvalidState);
    }
    return NetResult<WasiComponent::IpSocketAddress>(*Sock->Remote);
  }
  if (Sock->Status == UdpSocketState::Unbound) {
    return fail<WasiComponent::IpSocketAddress>(NetworkError::InvalidState);
  }
  if (Sock->Local) {
    return NetResult<WasiComponent::IpSocketAddress>(*Sock->Local);
  }
  auto Res = WasiComponent::getNodeAddress(*Sock->Node, false);
  if (!Res) {
    return fail<WasiComponent::IpSocketAddress>(getError(Res.error()));
  }
  return NetResult<WasiComponent::IpSocketAddress>(std::move(*Res));
}

Expect<WasiComponent::IpAddressFamily>
UdpAddressFamily::body(const Runtime::Component::CallingFrame &,
                       Runtime::Component::Borrow<UdpSocket> Self) {
  auto *Sock = Sockets.getSocket(Self);
  return Sock ? Sock->Family : WasiComponent::IpAddressFamily::Ipv4;
}

Expect<NetResult<uint64_t>>
UdpGetU64Option::body(const Runtime::Component::CallingFrame &,
                      Runtime::Component::Borrow<UdpSocket> Self) {
  return getSocketOption<uint64_t>(Sockets.getSocket(Self), Option);
}

Expect<NetResult<Runtime::Component::WitUnit>>
UdpSetU64Option::body(const Runtime::Component::CallingFrame &,
                      Runtime::Component::Borrow<UdpSocket> Self,
                      uint64_t Value) {
  return setSocketOption(Sockets.getSocket(Self), Option, Value);
}

Expect<NetResult<uint8_t>>
UdpGetU8Option::body(const Runtime::Component::CallingFrame &,
                     Runtime::Component::Borrow<UdpSocket> Self) {
  return getSocketOption<uint8_t>(Sockets.getSocket(Self), Option);
}

Expect<NetResult<Runtime::Component::WitUnit>>
UdpSetU8Option::body(const Runtime::Component::CallingFrame &,
                     Runtime::Component::Borrow<UdpSocket> Self,
                     uint8_t Value) {
  return setSocketOption(Sockets.getSocket(Self), Option, Value);
}

Expect<Runtime::Component::Own<PollSource>>
UdpSubscribe::body(const Runtime::Component::CallingFrame &,
                   Runtime::Component::Borrow<UdpSocket>) {
  // No operation of the socket itself waits for the system.
  return Runtime::Component::Own<PollSource>{
      Sockets.Io.getPollables().add(std::make_unique<DeadlineSource>(0))};
}

Expect<NetResult<std::vector<IncomingDatagram>>>
IncomingDatagramStreamReceive::body(
    const Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<IncomingDatagramStream> Self,
    uint64_t MaxResults) {
  UdpSocket *Sock = Sockets.getSocket(Self);
  if (!Sock) {
    return fail<std::vector<IncomingDatagram>>(NetworkError::InvalidState);
  }
  std::vector<IncomingDatagram> Datagrams;
  std::vector<uint8_t> Buffer(65536);
  // One call hands out a bounded batch, however many are waiting.
  const uint64_t Limit = std::min(MaxResults, MaxDatagrams);
  for (uint64_t Seen = 0; Seen < MaxDatagrams && Datagrams.size() < Limit;
       ++Seen) {
    WasiComponent::IpSocketAddress From;
    auto Res = WasiComponent::sockRecvFrom(*Sock->Node, Buffer, From);
    if (!Res) {
      if (Res.error() == __WASI_ERRNO_AGAIN) {
        break;
      }
      if (Datagrams.empty()) {
        return fail<std::vector<IncomingDatagram>>(
            getDatagramError(Res.error()));
      }
      break;
    }
    if (Sock->Remote && !From.isSameAddress(*Sock->Remote)) {
      continue;
    }
    Datagrams.push_back(IncomingDatagram{
        std::vector<uint8_t>(Buffer.begin(), Buffer.begin() + *Res),
        std::move(From)});
  }
  return NetResult<std::vector<IncomingDatagram>>(std::move(Datagrams));
}

Expect<Runtime::Component::Own<PollSource>>
IncomingDatagramStreamSubscribe::body(
    const Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<IncomingDatagramStream> Self) {
  return Runtime::Component::Own<PollSource>{Sockets.Io.getPollables().add(
      std::make_unique<DatagramReadySource>(Sockets, Self.Rep, false))};
}

Expect<NetResult<uint64_t>> OutgoingDatagramStreamCheckSend::body(
    const Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<OutgoingDatagramStream> Self) {
  UdpSocket *Sock = Sockets.getSocket(Self);
  OutgoingDatagramStream *Stream =
      Sockets.OutgoingDatagramStreams.get(Self.Rep);
  if (!Sock || !Stream) {
    return fail<uint64_t>(NetworkError::InvalidState);
  }
  Stream->Permit = WasiComponent::isReady(*Sock->Node, true) ? MaxDatagrams : 0;
  return NetResult<uint64_t>(*Stream->Permit);
}

Expect<NetResult<uint64_t>> OutgoingDatagramStreamSend::body(
    const Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<OutgoingDatagramStream> Self,
    std::vector<OutgoingDatagram> Datagrams) {
  UdpSocket *Sock = Sockets.getSocket(Self);
  OutgoingDatagramStream *Stream =
      Sockets.OutgoingDatagramStreams.get(Self.Rep);
  if (!Sock || !Stream) {
    return fail<uint64_t>(NetworkError::InvalidState);
  }
  // A send takes what the `check-send` before it permitted, once.
  if (!Stream->Permit || Datagrams.size() > *Stream->Permit) {
    spdlog::error(ErrCode::Value::HostFuncError);
    spdlog::error("    {} datagrams sent over the permit of {}"sv,
                  Datagrams.size(), Stream->Permit.value_or(0));
    return Unexpect(ErrCode::Value::HostFuncError);
  }
  Stream->Permit.reset();
  uint64_t Sent = 0;
  for (const auto &Datagram : Datagrams) {
    // A datagram goes to the peer of the stream, or where it says itself.
    const WasiComponent::IpSocketAddress *To = nullptr;
    if (!Datagram.Remote) {
      To = Sock->Remote ? &*Sock->Remote : nullptr;
    } else if (!Sock->Remote || Datagram.Remote->isSameAddress(*Sock->Remote)) {
      To = &*Datagram.Remote;
    }
    // An error counts only while no datagram of the call went out.
    if (!To || !To->isValidForFamily(Sock->Family) || !To->isValidRemote()) {
      if (Sent == 0) {
        return fail<uint64_t>(NetworkError::InvalidArgument);
      }
      break;
    }
    auto Res = WasiComponent::sockSendTo(*Sock->Node, Datagram.Data, *To);
    if (!Res) {
      if (Res.error() == __WASI_ERRNO_AGAIN) {
        break;
      }
      if (Sent == 0) {
        return fail<uint64_t>(getDatagramError(Res.error()));
      }
      break;
    }
    ++Sent;
  }
  return NetResult<uint64_t>(Sent);
}

Expect<Runtime::Component::Own<PollSource>>
OutgoingDatagramStreamSubscribe::body(
    const Runtime::Component::CallingFrame &,
    Runtime::Component::Borrow<OutgoingDatagramStream> Self) {
  return Runtime::Component::Own<PollSource>{Sockets.Io.getPollables().add(
      std::make_unique<DatagramReadySource>(Sockets, Self.Rep, true))};
}

NetworkInstance::NetworkInstance(SocketsHost &HostSockets)
    : ComponentInstance("wasi:sockets/network@0.2.12") {
  const uint32_t NetIdx = addHostResourceType<Network>([](uint64_t) {});
  exportType("network", NetIdx);
  HostSockets.NetworkType = *getTypeResource(NetIdx);
  const auto Mint = getTypeMinter();
  exportType("error-code",
             Runtime::Component::Wit<NetworkError>::type(Mint).getTypeIndex());
  exportType("ip-address-family",
             Runtime::Component::Wit<WasiComponent::IpAddressFamily>::type(Mint)
                 .getTypeIndex());
  exportType("ipv4-address",
             Runtime::Component::Wit<std::array<uint8_t, 4>>::type(Mint)
                 .getTypeIndex());
  exportType("ipv6-address",
             Runtime::Component::Wit<std::array<uint16_t, 8>>::type(Mint)
                 .getTypeIndex());
  exportType("ip-address",
             Runtime::Component::Wit<WasiComponent::IpAddress>::type(Mint)
                 .getTypeIndex());
  exportType(
      "ipv4-socket-address",
      Runtime::Component::Wit<WasiComponent::Ipv4SocketAddress>::type(Mint)
          .getTypeIndex());
  exportType(
      "ipv6-socket-address",
      Runtime::Component::Wit<WasiComponent::Ipv6SocketAddress>::type(Mint)
          .getTypeIndex());
  exportType("ip-socket-address",
             Runtime::Component::Wit<WasiComponent::IpSocketAddress>::type(Mint)
                 .getTypeIndex());
}

InstanceNetworkInstance::InstanceNetworkInstance(SocketsHost &HostSockets)
    : ComponentInstance("wasi:sockets/instance-network@0.2.12") {
  exportType("network",
             addSharedResourceType<Network>(HostSockets.NetworkType));
  addHostFunc("instance-network",
              std::make_unique<InstanceNetwork>(HostSockets));
}

IpNameLookupInstance::IpNameLookupInstance(SocketsHost &HostSockets)
    : ComponentInstance("wasi:sockets/ip-name-lookup@0.2.12") {
  exportType("pollable",
             addSharedResourceType<PollSource>(HostSockets.Io.PollableType));
  exportType("network",
             addSharedResourceType<Network>(HostSockets.NetworkType));
  const auto Mint = getTypeMinter();
  exportType("error-code",
             Runtime::Component::Wit<NetworkError>::type(Mint).getTypeIndex());
  exportType("ip-address",
             Runtime::Component::Wit<WasiComponent::IpAddress>::type(Mint)
                 .getTypeIndex());
  exportType(
      "resolve-address-stream",
      addHostResourceType<ResolveAddressStream>([&HostSockets](uint64_t Rep) {
        HostSockets.ResolveAddressStreams.remove(Rep);
      }));
  addHostFunc("resolve-addresses",
              std::make_unique<ResolveAddresses>(HostSockets));
  addHostFunc("[method]resolve-address-stream.resolve-next-address",
              std::make_unique<ResolveNextAddress>(HostSockets));
  addHostFunc("[method]resolve-address-stream.subscribe",
              std::make_unique<ResolveAddressStreamSubscribe>(HostSockets));
}

TcpInstance::TcpInstance(SocketsHost &HostSockets)
    : ComponentInstance("wasi:sockets/tcp@0.2.12") {
  exportType("input-stream",
             addSharedResourceType<InputStream>(HostSockets.Io.InputType));
  exportType("output-stream",
             addSharedResourceType<OutputStream>(HostSockets.Io.OutputType));
  exportType("pollable",
             addSharedResourceType<PollSource>(HostSockets.Io.PollableType));
  const auto Mint = getTypeMinter();
  exportType("duration", Mint.primDefType(PrimValType::U64).getTypeIndex());
  exportType("network",
             addSharedResourceType<Network>(HostSockets.NetworkType));
  exportType("error-code",
             Runtime::Component::Wit<NetworkError>::type(Mint).getTypeIndex());
  exportType("ip-socket-address",
             Runtime::Component::Wit<WasiComponent::IpSocketAddress>::type(Mint)
                 .getTypeIndex());
  exportType("ip-address-family",
             Runtime::Component::Wit<WasiComponent::IpAddressFamily>::type(Mint)
                 .getTypeIndex());
  exportType("shutdown-type",
             Runtime::Component::Wit<ShutdownType>::type(Mint).getTypeIndex());
  const uint32_t TcpIdx =
      addHostResourceType<TcpSocket>([&HostSockets](uint64_t Rep) {
        HostSockets.TcpSockets.remove(Rep);
        HostSockets.Io.countDrop();
      });
  exportType("tcp-socket", TcpIdx);
  HostSockets.TcpType = *getTypeResource(TcpIdx);
  addHostFunc("[method]tcp-socket.start-bind",
              std::make_unique<TcpStartBind>(HostSockets));
  addHostFunc("[method]tcp-socket.finish-bind",
              std::make_unique<TcpFinishBind>(HostSockets));
  addHostFunc("[method]tcp-socket.start-connect",
              std::make_unique<TcpStartConnect>(HostSockets));
  addHostFunc("[method]tcp-socket.finish-connect",
              std::make_unique<TcpFinishConnect>(HostSockets));
  addHostFunc("[method]tcp-socket.start-listen",
              std::make_unique<TcpStartListen>(HostSockets));
  addHostFunc("[method]tcp-socket.finish-listen",
              std::make_unique<TcpFinishListen>(HostSockets));
  addHostFunc("[method]tcp-socket.accept",
              std::make_unique<TcpAccept>(HostSockets));
  addHostFunc("[method]tcp-socket.local-address",
              std::make_unique<TcpAddress>(HostSockets, false));
  addHostFunc("[method]tcp-socket.remote-address",
              std::make_unique<TcpAddress>(HostSockets, true));
  addHostFunc("[method]tcp-socket.is-listening",
              std::make_unique<TcpIsListening>(HostSockets));
  addHostFunc("[method]tcp-socket.address-family",
              std::make_unique<TcpAddressFamily>(HostSockets));
  addHostFunc("[method]tcp-socket.set-listen-backlog-size",
              std::make_unique<TcpSetListenBacklogSize>(HostSockets));
  addHostFunc("[method]tcp-socket.keep-alive-enabled",
              std::make_unique<TcpGetBoolOption>(
                  HostSockets, WasiComponent::SocketOption::KeepAliveEnabled));
  addHostFunc("[method]tcp-socket.set-keep-alive-enabled",
              std::make_unique<TcpSetBoolOption>(
                  HostSockets, WasiComponent::SocketOption::KeepAliveEnabled));
  addHostFunc("[method]tcp-socket.keep-alive-idle-time",
              std::make_unique<TcpGetU64Option>(
                  HostSockets, WasiComponent::SocketOption::KeepAliveIdleTime));
  addHostFunc("[method]tcp-socket.set-keep-alive-idle-time",
              std::make_unique<TcpSetU64Option>(
                  HostSockets, WasiComponent::SocketOption::KeepAliveIdleTime));
  addHostFunc("[method]tcp-socket.keep-alive-interval",
              std::make_unique<TcpGetU64Option>(
                  HostSockets, WasiComponent::SocketOption::KeepAliveInterval));
  addHostFunc("[method]tcp-socket.set-keep-alive-interval",
              std::make_unique<TcpSetU64Option>(
                  HostSockets, WasiComponent::SocketOption::KeepAliveInterval));
  addHostFunc("[method]tcp-socket.keep-alive-count",
              std::make_unique<TcpGetU32Option>(
                  HostSockets, WasiComponent::SocketOption::KeepAliveCount));
  addHostFunc("[method]tcp-socket.set-keep-alive-count",
              std::make_unique<TcpSetU32Option>(
                  HostSockets, WasiComponent::SocketOption::KeepAliveCount));
  addHostFunc("[method]tcp-socket.hop-limit",
              std::make_unique<TcpGetU8Option>(
                  HostSockets, WasiComponent::SocketOption::HopLimit));
  addHostFunc("[method]tcp-socket.set-hop-limit",
              std::make_unique<TcpSetU8Option>(
                  HostSockets, WasiComponent::SocketOption::HopLimit));
  addHostFunc("[method]tcp-socket.receive-buffer-size",
              std::make_unique<TcpGetU64Option>(
                  HostSockets, WasiComponent::SocketOption::ReceiveBufferSize));
  addHostFunc("[method]tcp-socket.set-receive-buffer-size",
              std::make_unique<TcpSetU64Option>(
                  HostSockets, WasiComponent::SocketOption::ReceiveBufferSize));
  addHostFunc("[method]tcp-socket.send-buffer-size",
              std::make_unique<TcpGetU64Option>(
                  HostSockets, WasiComponent::SocketOption::SendBufferSize));
  addHostFunc("[method]tcp-socket.set-send-buffer-size",
              std::make_unique<TcpSetU64Option>(
                  HostSockets, WasiComponent::SocketOption::SendBufferSize));
  addHostFunc("[method]tcp-socket.subscribe",
              std::make_unique<TcpSubscribe>(HostSockets));
  addHostFunc("[method]tcp-socket.shutdown",
              std::make_unique<TcpShutdown>(HostSockets));
}

TcpCreateSocketInstance::TcpCreateSocketInstance(SocketsHost &HostSockets)
    : ComponentInstance("wasi:sockets/tcp-create-socket@0.2.12") {
  exportType("network",
             addSharedResourceType<Network>(HostSockets.NetworkType));
  const auto Mint = getTypeMinter();
  exportType("error-code",
             Runtime::Component::Wit<NetworkError>::type(Mint).getTypeIndex());
  exportType("ip-address-family",
             Runtime::Component::Wit<WasiComponent::IpAddressFamily>::type(Mint)
                 .getTypeIndex());
  exportType("tcp-socket",
             addSharedResourceType<TcpSocket>(HostSockets.TcpType));
  addHostFunc("create-tcp-socket",
              std::make_unique<CreateTcpSocket>(HostSockets));
}

UdpInstance::UdpInstance(SocketsHost &HostSockets)
    : ComponentInstance("wasi:sockets/udp@0.2.12") {
  exportType("pollable",
             addSharedResourceType<PollSource>(HostSockets.Io.PollableType));
  exportType("network",
             addSharedResourceType<Network>(HostSockets.NetworkType));
  const auto Mint = getTypeMinter();
  exportType("error-code",
             Runtime::Component::Wit<NetworkError>::type(Mint).getTypeIndex());
  exportType("ip-socket-address",
             Runtime::Component::Wit<WasiComponent::IpSocketAddress>::type(Mint)
                 .getTypeIndex());
  exportType("ip-address-family",
             Runtime::Component::Wit<WasiComponent::IpAddressFamily>::type(Mint)
                 .getTypeIndex());
  exportType(
      "incoming-datagram",
      Runtime::Component::Wit<IncomingDatagram>::type(Mint).getTypeIndex());
  exportType(
      "outgoing-datagram",
      Runtime::Component::Wit<OutgoingDatagram>::type(Mint).getTypeIndex());
  const uint32_t UdpIdx =
      addHostResourceType<UdpSocket>([&HostSockets](uint64_t Rep) {
        HostSockets.UdpSockets.remove(Rep);
        HostSockets.Io.countDrop();
      });
  exportType("udp-socket", UdpIdx);
  HostSockets.UdpType = *getTypeResource(UdpIdx);
  exportType(
      "incoming-datagram-stream",
      addHostResourceType<IncomingDatagramStream>([&HostSockets](uint64_t Rep) {
        HostSockets.IncomingDatagramStreams.remove(Rep);
        HostSockets.Io.countDrop();
      }));
  exportType(
      "outgoing-datagram-stream",
      addHostResourceType<OutgoingDatagramStream>([&HostSockets](uint64_t Rep) {
        HostSockets.OutgoingDatagramStreams.remove(Rep);
        HostSockets.Io.countDrop();
      }));
  addHostFunc("[method]udp-socket.start-bind",
              std::make_unique<UdpStartBind>(HostSockets));
  addHostFunc("[method]udp-socket.finish-bind",
              std::make_unique<UdpFinishBind>(HostSockets));
  addHostFunc("[method]udp-socket.stream",
              std::make_unique<UdpStream>(HostSockets));
  addHostFunc("[method]udp-socket.local-address",
              std::make_unique<UdpAddress>(HostSockets, false));
  addHostFunc("[method]udp-socket.remote-address",
              std::make_unique<UdpAddress>(HostSockets, true));
  addHostFunc("[method]udp-socket.address-family",
              std::make_unique<UdpAddressFamily>(HostSockets));
  addHostFunc("[method]udp-socket.unicast-hop-limit",
              std::make_unique<UdpGetU8Option>(
                  HostSockets, WasiComponent::SocketOption::HopLimit));
  addHostFunc("[method]udp-socket.set-unicast-hop-limit",
              std::make_unique<UdpSetU8Option>(
                  HostSockets, WasiComponent::SocketOption::HopLimit));
  addHostFunc("[method]udp-socket.receive-buffer-size",
              std::make_unique<UdpGetU64Option>(
                  HostSockets, WasiComponent::SocketOption::ReceiveBufferSize));
  addHostFunc("[method]udp-socket.set-receive-buffer-size",
              std::make_unique<UdpSetU64Option>(
                  HostSockets, WasiComponent::SocketOption::ReceiveBufferSize));
  addHostFunc("[method]udp-socket.send-buffer-size",
              std::make_unique<UdpGetU64Option>(
                  HostSockets, WasiComponent::SocketOption::SendBufferSize));
  addHostFunc("[method]udp-socket.set-send-buffer-size",
              std::make_unique<UdpSetU64Option>(
                  HostSockets, WasiComponent::SocketOption::SendBufferSize));
  addHostFunc("[method]udp-socket.subscribe",
              std::make_unique<UdpSubscribe>(HostSockets));
  addHostFunc("[method]incoming-datagram-stream.receive",
              std::make_unique<IncomingDatagramStreamReceive>(HostSockets));
  addHostFunc("[method]incoming-datagram-stream.subscribe",
              std::make_unique<IncomingDatagramStreamSubscribe>(HostSockets));
  addHostFunc("[method]outgoing-datagram-stream.check-send",
              std::make_unique<OutgoingDatagramStreamCheckSend>(HostSockets));
  addHostFunc("[method]outgoing-datagram-stream.send",
              std::make_unique<OutgoingDatagramStreamSend>(HostSockets));
  addHostFunc("[method]outgoing-datagram-stream.subscribe",
              std::make_unique<OutgoingDatagramStreamSubscribe>(HostSockets));
}

UdpCreateSocketInstance::UdpCreateSocketInstance(SocketsHost &HostSockets)
    : ComponentInstance("wasi:sockets/udp-create-socket@0.2.12") {
  exportType("network",
             addSharedResourceType<Network>(HostSockets.NetworkType));
  const auto Mint = getTypeMinter();
  exportType("error-code",
             Runtime::Component::Wit<NetworkError>::type(Mint).getTypeIndex());
  exportType("ip-address-family",
             Runtime::Component::Wit<WasiComponent::IpAddressFamily>::type(Mint)
                 .getTypeIndex());
  exportType("udp-socket",
             addSharedResourceType<UdpSocket>(HostSockets.UdpType));
  addHostFunc("create-udp-socket",
              std::make_unique<CreateUdpSocket>(HostSockets));
}

std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newSocketsInstances(SocketsHost &HostSockets) {
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Insts;
  Insts.push_back(std::make_unique<NetworkInstance>(HostSockets));
  Insts.push_back(std::make_unique<InstanceNetworkInstance>(HostSockets));
  Insts.push_back(std::make_unique<IpNameLookupInstance>(HostSockets));
  Insts.push_back(std::make_unique<TcpInstance>(HostSockets));
  Insts.push_back(std::make_unique<TcpCreateSocketInstance>(HostSockets));
  Insts.push_back(std::make_unique<UdpInstance>(HostSockets));
  Insts.push_back(std::make_unique<UdpCreateSocketInstance>(HostSockets));
  return Insts;
}

} // namespace WasiP2
} // namespace Host
} // namespace WasmEdge
