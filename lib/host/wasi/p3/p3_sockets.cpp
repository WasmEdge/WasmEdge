// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "executor/component/executor.h"
#include "host/wasi/component/node.h"
#include "host/wasi/component/sockets.h"
#include "host/wasi/p3/future.h"
#include "host/wasi/p3/sockets.h"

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

namespace WasmEdge {
namespace Host {
namespace WasiP3 {

namespace {

SocketError getError(__wasi_errno_t Errno) noexcept {
  switch (Errno) {
  case __WASI_ERRNO_ACCES:
  case __WASI_ERRNO_PERM:
  case __WASI_ERRNO_NOTCAPABLE:
    return SocketError::AccessDenied;
  case __WASI_ERRNO_NOTSUP:
  case __WASI_ERRNO_AFNOSUPPORT:
  case __WASI_ERRNO_NOPROTOOPT:
  case __WASI_ERRNO_PROTONOSUPPORT:
  case __WASI_ERRNO_PROTOTYPE:
    return SocketError::NotSupported;
  case __WASI_ERRNO_INVAL:
  case __WASI_ERRNO_DOM:
    return SocketError::InvalidArgument;
  case __WASI_ERRNO_NOMEM:
  case __WASI_ERRNO_NOBUFS:
    return SocketError::OutOfMemory;
  case __WASI_ERRNO_TIMEDOUT:
    return SocketError::Timeout;
  case __WASI_ERRNO_ISCONN:
  case __WASI_ERRNO_NOTCONN:
  case __WASI_ERRNO_ALREADY:
  case __WASI_ERRNO_INPROGRESS:
  case __WASI_ERRNO_DESTADDRREQ:
    return SocketError::InvalidState;
  case __WASI_ERRNO_ADDRNOTAVAIL:
    return SocketError::AddressNotBindable;
  case __WASI_ERRNO_ADDRINUSE:
    return SocketError::AddressInUse;
  case __WASI_ERRNO_NETUNREACH:
  case __WASI_ERRNO_HOSTUNREACH:
  case __WASI_ERRNO_NETDOWN:
    return SocketError::RemoteUnreachable;
  case __WASI_ERRNO_CONNREFUSED:
    return SocketError::ConnectionRefused;
  case __WASI_ERRNO_PIPE:
    return SocketError::ConnectionBroken;
  case __WASI_ERRNO_CONNRESET:
  case __WASI_ERRNO_NETRESET:
    return SocketError::ConnectionReset;
  case __WASI_ERRNO_CONNABORTED:
    return SocketError::ConnectionAborted;
  case __WASI_ERRNO_MSGSIZE:
    return SocketError::DatagramTooLarge;
  default:
    return SocketError::Other;
  }
}

LookupError getLookupError(__wasi_errno_t Errno) noexcept {
  switch (Errno) {
  case __WASI_ERRNO_AIAGAIN:
    return LookupError::TemporaryResolverFailure;
  case __WASI_ERRNO_AINONAME:
  case __WASI_ERRNO_AINODATA:
  case __WASI_ERRNO_AIADDRFAMILY:
    return LookupError::NameUnresolvable;
  case __WASI_ERRNO_INVAL:
  case __WASI_ERRNO_AIBADFLAG:
  case __WASI_ERRNO_AIFAMILY:
  case __WASI_ERRNO_AISOCKTYPE:
  case __WASI_ERRNO_AISERVICE:
    return LookupError::InvalidArgument;
  case __WASI_ERRNO_ACCES:
  case __WASI_ERRNO_PERM:
    return LookupError::AccessDenied;
  default:
    return LookupError::PermanentResolverFailure;
  }
}

template <typename T> SockResult<T> fail(SocketError Err) noexcept {
  return Unexpected<SocketError>(Err);
}

SockResult<Runtime::Component::WitUnit>
getStatus(WASI::WasiExpect<void> Res) noexcept {
  if (!Res) {
    return Unexpected<SocketError>(getError(Res.error()));
  }
  return Runtime::Component::WitUnit{};
}

// The local address of the socket Node, or the one of its peer.
SockResult<WasiComponent::IpSocketAddress>
getAddressResult(WASI::VINode &Node, bool IsRemote) noexcept {
  auto Res = WasiComponent::getNodeAddress(Node, IsRemote);
  if (!Res) {
    return Unexpected<SocketError>(getError(Res.error()));
  }
  return *Res;
}

template <typename T>
SockResult<T> getOptionResult(WASI::WasiExpect<uint64_t> Res) noexcept {
  if (!Res) {
    return Unexpected<SocketError>(getError(Res.error()));
  }
  return static_cast<T>(*Res);
}

// The value of Option of the socket Sock, which may be none.
template <typename T>
SockResult<T> getSocketOption(const TcpSocket *Sock,
                              WasiComponent::SocketOption Option) noexcept {
  if (!Sock || Sock->Status == TcpSocketState::Connecting ||
      Sock->Status == TcpSocketState::Closed) {
    return fail<T>(SocketError::InvalidState);
  }
  return getOptionResult<T>(
      WasiComponent::getOption(*Sock->Node, Sock->Family, Option));
}
template <typename T>
SockResult<T> getSocketOption(const UdpSocket *Sock,
                              WasiComponent::SocketOption Option) noexcept {
  if (!Sock) {
    return fail<T>(SocketError::InvalidState);
  }
  return getOptionResult<T>(
      WasiComponent::getOption(*Sock->Node, Sock->Family, Option));
}

// Set Option of the socket Sock, which may be none, to Value.
SockResult<Runtime::Component::WitUnit>
setSocketOption(const TcpSocket *Sock, WasiComponent::SocketOption Option,
                uint64_t Value) noexcept {
  if (!Sock || Sock->Status == TcpSocketState::Connecting ||
      Sock->Status == TcpSocketState::Closed) {
    return fail<Runtime::Component::WitUnit>(SocketError::InvalidState);
  }
  return getStatus(
      WasiComponent::setOption(*Sock->Node, Sock->Family, Option, Value));
}
SockResult<Runtime::Component::WitUnit>
setSocketOption(const UdpSocket *Sock, WasiComponent::SocketOption Option,
                uint64_t Value) noexcept {
  if (!Sock) {
    return fail<Runtime::Component::WitUnit>(SocketError::InvalidState);
  }
  return getStatus(
      WasiComponent::setOption(*Sock->Node, Sock->Family, Option, Value));
}

} // namespace

Expect<SockResult<Runtime::Component::Own<TcpSocket>>>
TcpCreate::body(const Runtime::Component::CallingFrame &,
                WasiComponent::IpAddressFamily Family) {
  auto Node = WasiComponent::newSocket(Family, __WASI_SOCK_TYPE_SOCK_STREAM);
  if (!Node) {
    return fail<Runtime::Component::Own<TcpSocket>>(getError(Node.error()));
  }
  auto Sock = std::make_unique<TcpSocket>();
  Sock->Node = std::move(*Node);
  Sock->Family = Family;
  return SockResult<Runtime::Component::Own<TcpSocket>>(
      Runtime::Component::Own<TcpSocket>{
          Sockets.getTcpSockets().add(std::move(Sock))});
}

Expect<SockResult<Runtime::Component::WitUnit>>
TcpBind::body(const Runtime::Component::CallingFrame &,
              Runtime::Component::Borrow<TcpSocket> Self,
              WasiComponent::IpSocketAddress Local) {
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock || Sock->Status != TcpSocketState::Unbound) {
    return fail<Runtime::Component::WitUnit>(SocketError::InvalidState);
  }
  if (!Local.isValidForFamily(Sock->Family) || !Local.isUnicast()) {
    return fail<Runtime::Component::WitUnit>(SocketError::InvalidArgument);
  }
  auto Res = WasiComponent::bindTcp(*Sock->Node, Local);
  if (Res) {
    Sock->Status = TcpSocketState::Bound;
  }
  return getStatus(Res);
}

Expect<Runtime::Component::Later<SockResult<Runtime::Component::WitUnit>>>
TcpConnect::body(const Runtime::Component::CallingFrame &,
                 Runtime::Component::Borrow<TcpSocket> Self,
                 WasiComponent::IpSocketAddress Remote) {
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock || (Sock->Status != TcpSocketState::Unbound &&
                Sock->Status != TcpSocketState::Bound)) {
    return fail<Runtime::Component::WitUnit>(SocketError::InvalidState);
  }
  if (!Remote.isValidForFamily(Sock->Family) || !Remote.isUnicast() ||
      !Remote.isValidRemote()) {
    return fail<Runtime::Component::WitUnit>(SocketError::InvalidArgument);
  }
  // A socket connects once: a failed or cancelled attempt closes it.
  Sock->Status = TcpSocketState::Connecting;
  const std::shared_ptr<WASI::VINode> Node = Sock->Node;
  auto Finish = [this, Self](WASI::WasiExpect<void> Res) {
    if (TcpSocket *Connected = Sockets.getSocket(Self)) {
      Connected->Status =
          Res ? TcpSocketState::Connected : TcpSocketState::Closed;
    }
    return getStatus(Res);
  };
  auto Res = WasiComponent::sockConnect(*Node, Remote);
  if (Res || !WasiComponent::isPending(Res.error())) {
    return Finish(Res);
  }
  // The connection is made once the socket turns writable.
  Runtime::Component::HostWait First;
  WasiComponent::addInterest(First, *Node, true);
  return Runtime::Component::Later<SockResult<Runtime::Component::WitUnit>>(
      std::move(First),
      [Finish, Node](Executor::ComponentExecutor &,
                     Runtime::Component::HostWait &, bool IsCancelled)
          -> Expect<std::optional<SockResult<Runtime::Component::WitUnit>>> {
        if (IsCancelled) {
          return Finish(WASI::WasiUnexpect(__WASI_ERRNO_CANCELED));
        }
        return Finish(WasiComponent::getConnectResult(*Node));
      });
}

void TcpListen::declare(const Runtime::Component::TypeMinter &Mint) noexcept {
  HostFunction::declare(Mint);
  SocketType =
      Runtime::Component::Wit<Runtime::Component::Own<TcpSocket>>::type(Mint);
}

Expect<
    SockResult<Runtime::Component::Stream<Runtime::Component::Own<TcpSocket>>>>
TcpListen::body(const Runtime::Component::CallingFrame &Frame,
                Runtime::Component::Borrow<TcpSocket> Self) {
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock || (Sock->Status != TcpSocketState::Unbound &&
                Sock->Status != TcpSocketState::Bound)) {
    return fail<Runtime::Component::Stream<Runtime::Component::Own<TcpSocket>>>(
        SocketError::InvalidState);
  }
  // A socket nobody bound gets a port of every local address first.
  WASI::WasiExpect<void> Listened;
  if (Sock->Status == TcpSocketState::Unbound) {
    WasiComponent::IpSocketAddress Any;
    Any.Family = Sock->Family;
    Listened = WasiComponent::bindTcp(*Sock->Node, Any);
    if (Listened) {
      Sock->Status = TcpSocketState::Bound;
    }
  }
  if (Listened) {
    Listened = Sock->Node->sockListen(static_cast<int32_t>(Sock->Backlog));
  }
  if (!Listened) {
    return fail<Runtime::Component::Stream<Runtime::Component::Own<TcpSocket>>>(
        getError(Listened.error()));
  }
  Sock->Status = TcpSocketState::Listening;
  const auto Connections =
      Frame.getExecutor().newHostStream(Frame, false, SocketType);
  // A connection is accepted only for a read the guest waits in. The stream
  // keeps the listening socket: it outlives the handle of its socket.
  EXPECTED_TRY(Frame.getExecutor().setCopyBody(
      Frame, Connections.first,
      [Node = Sock->Node, Family = Sock->Family,
       Table = &Sockets.getTcpSockets()](
          Executor::ComponentExecutor &,
          Runtime::Instance::Component::StreamBuffer &Buffer,
          bool IsPeerGone) -> Expect<bool> {
        if (IsPeerGone) {
          return false;
        }
        // A read that only asks whether a connection waits accepts none.
        if (Buffer.Length == 0) {
          if (!WasiComponent::isReady(*Node, false)) {
            WasiComponent::addInterest(Buffer, *Node, false);
          }
          return true;
        }
        while (true) {
          auto Res = Node->sockAccept(__WASI_FDFLAGS_NONBLOCK);
          if (Res) {
            auto Connection = std::make_unique<TcpSocket>();
            Connection->Node = std::move(*Res);
            Connection->Family = Family;
            Connection->Status = TcpSocketState::Connected;
            if (auto Peer =
                    WasiComponent::getNodeAddress(*Connection->Node, true)) {
              Connection->Remote = std::move(*Peer);
            }
            Buffer.HostVals.push_back(
                Runtime::Component::Wit<Runtime::Component::Own<TcpSocket>>::
                    into(Runtime::Component::Own<TcpSocket>{
                        Table->add(std::move(Connection))}));
            return true;
          }
          // Only a listener that is unusable ends the stream: a connection
          // that failed on its way is skipped, and another error is waited out.
          switch (Res.error()) {
          case __WASI_ERRNO_AGAIN:
            WasiComponent::addInterest(Buffer, *Node, false);
            return true;
          case __WASI_ERRNO_BADF:
          case __WASI_ERRNO_INVAL:
          case __WASI_ERRNO_NOTSOCK:
          case __WASI_ERRNO_FAULT:
            return false;
          case __WASI_ERRNO_CONNABORTED:
          case __WASI_ERRNO_CONNRESET:
          case __WASI_ERRNO_NETRESET:
          case __WASI_ERRNO_INTR:
          case __WASI_ERRNO_PROTO:
          case __WASI_ERRNO_NOPROTOOPT:
          case __WASI_ERRNO_NOTSUP:
          case __WASI_ERRNO_NETDOWN:
          case __WASI_ERRNO_NETUNREACH:
          case __WASI_ERRNO_HOSTUNREACH:
          case __WASI_ERRNO_PERM:
          case __WASI_ERRNO_TIMEDOUT:
            continue;
          default:
            Buffer.Deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(50);
            return true;
          }
        }
      }));
  return SockResult<
      Runtime::Component::Stream<Runtime::Component::Own<TcpSocket>>>(
      Runtime::Component::Stream<Runtime::Component::Own<TcpSocket>>{
          Connections.second});
}

void TcpSend::declare(const Runtime::Component::TypeMinter &Mint) noexcept {
  HostFunction::declare(Mint);
  ResultType =
      Runtime::Component::Wit<SockResult<Runtime::Component::WitUnit>>::type(
          Mint);
}

Expect<Runtime::Component::Future<SockResult<Runtime::Component::WitUnit>>>
TcpSend::body(const Runtime::Component::CallingFrame &Frame,
              Runtime::Component::Borrow<TcpSocket> Self,
              Runtime::Component::Stream<uint8_t> Data) {
  const uint32_t DataIdx = Data.HandleIdx;
  const auto ResultEnds =
      Frame.getExecutor().newHostStream(Frame, true, ResultType);
  const uint32_t ResultIdx = ResultEnds.first;
  Runtime::Component::Future<SockResult<Runtime::Component::WitUnit>>
      ResultFuture{ResultEnds.second};
  // A connected socket sends once.
  TcpSocket *Sock = Sockets.getSocket(Self);
  if (!Sock || Sock->Status != TcpSocketState::Connected || Sock->IsSendTaken) {
    Frame.getExecutor().dropStreamHandle(Frame, DataIdx);
    EXPECTED_TRY((dropFutureHandle<SockResult<Runtime::Component::WitUnit>>(
        Frame, ResultIdx, Unexpected<SocketError>(SocketError::InvalidState))));
    return ResultFuture;
  }
  Sock->IsSendTaken = true;
  // The stream outlives the handle of its socket. A write of the guest
  // completes with the bytes the socket took.
  EXPECTED_TRY(Frame.getExecutor().setCopyBody(
      Frame, DataIdx,
      [Node = Sock->Node, Host = Frame.getInstance(),
       ResultIdx](Executor::ComponentExecutor &Exec,
                  Runtime::Instance::Component::StreamBuffer &Buffer,
                  bool IsPeerGone) mutable -> Expect<bool> {
        SockResult<Runtime::Component::WitUnit> Result{
            Runtime::Component::WitUnit{}};
        if (IsPeerGone) {
          // The end of the stream ends this direction of the connection.
          Node->sockShutdown(__WASI_SDFLAGS_WR);
        } else {
          // A write of no bytes asks whether the socket takes any.
          if (Buffer.Length == 0) {
            if (!WasiComponent::isReady(*Node, true)) {
              WasiComponent::addInterest(Buffer, *Node, true);
            }
            return true;
          }
          std::array<Span<const uint8_t>, 1> IOVs{
              Span<const uint8_t>(Buffer.HostBytes)};
          __wasi_size_t Sent = 0;
          auto Res =
              Node->sockSend(IOVs, static_cast<__wasi_siflags_t>(0), Sent);
          if (Res && Sent != 0) {
            Buffer.Progress = Sent;
            return true;
          }
          if (!Res && WasiComponent::isPending(Res.error())) {
            WasiComponent::addInterest(Buffer, *Node, true);
            return true;
          }
          Result = Unexpected<SocketError>(
              getError(Res ? __WASI_ERRNO_PIPE : Res.error()));
        }
        // The socket is let go before the result is left.
        Node.reset();
        EXPECTED_TRY((dropFutureHandle<SockResult<Runtime::Component::WitUnit>>(
            Exec, *Host, ResultIdx, std::move(Result))));
        return false;
      }));
  return ResultFuture;
}

void TcpReceive::declare(const Runtime::Component::TypeMinter &Mint) noexcept {
  HostFunction::declare(Mint);
  ResultType =
      Runtime::Component::Wit<SockResult<Runtime::Component::WitUnit>>::type(
          Mint);
}

Expect<std::tuple<
    Runtime::Component::Stream<uint8_t>,
    Runtime::Component::Future<SockResult<Runtime::Component::WitUnit>>>>
TcpReceive::body(const Runtime::Component::CallingFrame &Frame,
                 Runtime::Component::Borrow<TcpSocket> Self) {
  const auto DataEnds = Frame.getExecutor().newHostStream(
      Frame, false, ComponentValType(ComponentTypeCode::U8));
  const auto ResultEnds =
      Frame.getExecutor().newHostStream(Frame, true, ResultType);
  const uint32_t DataIdx = DataEnds.first;
  const uint32_t ResultIdx = ResultEnds.first;
  std::tuple<
      Runtime::Component::Stream<uint8_t>,
      Runtime::Component::Future<SockResult<Runtime::Component::WitUnit>>>
      Ends{Runtime::Component::Stream<uint8_t>{DataEnds.second},
           Runtime::Component::Future<SockResult<Runtime::Component::WitUnit>>{
               ResultEnds.second}};
  // A connected socket receives once.
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock || Sock->Status != TcpSocketState::Connected ||
      Sock->IsReceiveTaken) {
    Frame.getExecutor().dropStreamHandle(Frame, DataIdx);
    EXPECTED_TRY((dropFutureHandle<SockResult<Runtime::Component::WitUnit>>(
        Frame, ResultIdx, Unexpected<SocketError>(SocketError::InvalidState))));
    return Ends;
  }
  Sock->IsReceiveTaken = true;
  // Bytes are received only for a read the guest waits in, up to its room.
  EXPECTED_TRY(Frame.getExecutor().setCopyBody(
      Frame, DataIdx,
      [Node = Sock->Node, Host = Frame.getInstance(),
       ResultIdx](Executor::ComponentExecutor &Exec,
                  Runtime::Instance::Component::StreamBuffer &Buffer,
                  bool IsPeerGone) mutable -> Expect<bool> {
        SockResult<Runtime::Component::WitUnit> Result{
            Runtime::Component::WitUnit{}};
        if (IsPeerGone) {
          // The guest receives no more: what the peer still sends is
          // discarded.
          Node->sockShutdown(__WASI_SDFLAGS_RD);
        } else {
          // A read that only asks whether bytes are there takes none.
          if (Buffer.Length == 0) {
            if (!WasiComponent::isReady(*Node, false)) {
              WasiComponent::addInterest(Buffer, *Node, false);
            }
            return true;
          }
          Buffer.HostBytes.resize(std::min<uint32_t>(Buffer.Length, 65536));
          std::array<Span<uint8_t>, 1> IOVs{Span<uint8_t>(Buffer.HostBytes)};
          __wasi_size_t Count = 0;
          __wasi_roflags_t RoFlags = static_cast<__wasi_roflags_t>(0);
          auto Res = Node->sockRecv(IOVs, static_cast<__wasi_riflags_t>(0),
                                    Count, RoFlags);
          Buffer.HostBytes.resize(Res ? Count : 0);
          if (!Res && WasiComponent::isPending(Res.error())) {
            WasiComponent::addInterest(Buffer, *Node, false);
            return true;
          }
          if (!Res) {
            Result = Unexpected<SocketError>(getError(Res.error()));
          } else if (Count != 0) {
            return true;
          }
        }
        Node.reset();
        EXPECTED_TRY((dropFutureHandle<SockResult<Runtime::Component::WitUnit>>(
            Exec, *Host, ResultIdx, std::move(Result))));
        return false;
      }));
  return Ends;
}

Expect<SockResult<WasiComponent::IpSocketAddress>>
TcpGetAddress::body(const Runtime::Component::CallingFrame &,
                    Runtime::Component::Borrow<TcpSocket> Self) {
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock || (IsRemote ? Sock->Status != TcpSocketState::Connected
                         : Sock->Status == TcpSocketState::Unbound ||
                               Sock->Status == TcpSocketState::Closed)) {
    return fail<WasiComponent::IpSocketAddress>(SocketError::InvalidState);
  }
  if (IsRemote && Sock->Remote) {
    return SockResult<WasiComponent::IpSocketAddress>(*Sock->Remote);
  }
  auto Res = getAddressResult(*Sock->Node, IsRemote);
  if (IsRemote && Res) {
    Sock->Remote = *Res;
  }
  return Res;
}

Expect<bool>
TcpGetIsListening::body(const Runtime::Component::CallingFrame &,
                        Runtime::Component::Borrow<TcpSocket> Self) {
  auto *Sock = Sockets.getSocket(Self);
  return Sock && Sock->Status == TcpSocketState::Listening;
}

Expect<WasiComponent::IpAddressFamily>
TcpGetAddressFamily::body(const Runtime::Component::CallingFrame &,
                          Runtime::Component::Borrow<TcpSocket> Self) {
  auto *Sock = Sockets.getSocket(Self);
  return Sock ? Sock->Family : WasiComponent::IpAddressFamily::Ipv4;
}

Expect<SockResult<Runtime::Component::WitUnit>>
TcpSetListenBacklogSize::body(const Runtime::Component::CallingFrame &,
                              Runtime::Component::Borrow<TcpSocket> Self,
                              uint64_t Value) {
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock) {
    return fail<Runtime::Component::WitUnit>(SocketError::InvalidState);
  }
  if (Value == 0) {
    return fail<Runtime::Component::WitUnit>(SocketError::InvalidArgument);
  }
  if (Sock->Status == TcpSocketState::Connecting ||
      Sock->Status == TcpSocketState::Connected ||
      Sock->Status == TcpSocketState::Closed) {
    return fail<Runtime::Component::WitUnit>(SocketError::InvalidState);
  }
  Value = std::min<uint64_t>(Value, 4096);
  // A system that cannot change the backlog of a listener does not support it.
  if (Sock->Status == TcpSocketState::Listening &&
      !Sock->Node->sockListen(static_cast<int32_t>(Value))) {
    return fail<Runtime::Component::WitUnit>(SocketError::NotSupported);
  }
  Sock->Backlog = Value;
  return SockResult<Runtime::Component::WitUnit>(Runtime::Component::WitUnit{});
}

Expect<SockResult<bool>>
TcpGetBoolOption::body(const Runtime::Component::CallingFrame &,
                       Runtime::Component::Borrow<TcpSocket> Self) {
  return getSocketOption<bool>(Sockets.getSocket(Self), Option);
}

Expect<SockResult<Runtime::Component::WitUnit>>
TcpSetBoolOption::body(const Runtime::Component::CallingFrame &,
                       Runtime::Component::Borrow<TcpSocket> Self, bool Value) {
  return setSocketOption(Sockets.getSocket(Self), Option, Value ? 1 : 0);
}

Expect<SockResult<uint64_t>>
TcpGetU64Option::body(const Runtime::Component::CallingFrame &,
                      Runtime::Component::Borrow<TcpSocket> Self) {
  return getSocketOption<uint64_t>(Sockets.getSocket(Self), Option);
}

Expect<SockResult<Runtime::Component::WitUnit>>
TcpSetU64Option::body(const Runtime::Component::CallingFrame &,
                      Runtime::Component::Borrow<TcpSocket> Self,
                      uint64_t Value) {
  return setSocketOption(Sockets.getSocket(Self), Option, Value);
}

Expect<SockResult<uint32_t>>
TcpGetU32Option::body(const Runtime::Component::CallingFrame &,
                      Runtime::Component::Borrow<TcpSocket> Self) {
  return getSocketOption<uint32_t>(Sockets.getSocket(Self), Option);
}

Expect<SockResult<Runtime::Component::WitUnit>>
TcpSetU32Option::body(const Runtime::Component::CallingFrame &,
                      Runtime::Component::Borrow<TcpSocket> Self,
                      uint32_t Value) {
  return setSocketOption(Sockets.getSocket(Self), Option, Value);
}

Expect<SockResult<uint8_t>>
TcpGetU8Option::body(const Runtime::Component::CallingFrame &,
                     Runtime::Component::Borrow<TcpSocket> Self) {
  return getSocketOption<uint8_t>(Sockets.getSocket(Self), Option);
}

Expect<SockResult<Runtime::Component::WitUnit>>
TcpSetU8Option::body(const Runtime::Component::CallingFrame &,
                     Runtime::Component::Borrow<TcpSocket> Self,
                     uint8_t Value) {
  return setSocketOption(Sockets.getSocket(Self), Option, Value);
}

Expect<SockResult<Runtime::Component::Own<UdpSocket>>>
UdpCreate::body(const Runtime::Component::CallingFrame &,
                WasiComponent::IpAddressFamily Family) {
  auto Node = WasiComponent::newSocket(Family, __WASI_SOCK_TYPE_SOCK_DGRAM);
  if (!Node) {
    return fail<Runtime::Component::Own<UdpSocket>>(getError(Node.error()));
  }
  auto Sock = std::make_unique<UdpSocket>();
  Sock->Node = std::move(*Node);
  Sock->Family = Family;
  return SockResult<Runtime::Component::Own<UdpSocket>>(
      Runtime::Component::Own<UdpSocket>{
          Sockets.getUdpSockets().add(std::move(Sock))});
}

Expect<SockResult<Runtime::Component::WitUnit>>
UdpBind::body(const Runtime::Component::CallingFrame &,
              Runtime::Component::Borrow<UdpSocket> Self,
              WasiComponent::IpSocketAddress Local) {
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock || Sock->IsBound) {
    return fail<Runtime::Component::WitUnit>(SocketError::InvalidState);
  }
  if (!Local.isValidForFamily(Sock->Family)) {
    return fail<Runtime::Component::WitUnit>(SocketError::InvalidArgument);
  }
  auto Res = WasiComponent::sockBind(*Sock->Node, Local);
  Sock->IsBound = static_cast<bool>(Res);
  return getStatus(Res);
}

Expect<SockResult<Runtime::Component::WitUnit>>
UdpConnect::body(const Runtime::Component::CallingFrame &,
                 Runtime::Component::Borrow<UdpSocket> Self,
                 WasiComponent::IpSocketAddress Remote) {
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock) {
    return fail<Runtime::Component::WitUnit>(SocketError::InvalidState);
  }
  if (!Remote.isValidForFamily(Sock->Family) || !Remote.isValidRemote()) {
    return fail<Runtime::Component::WitUnit>(SocketError::InvalidArgument);
  }
  // A socket nobody bound gets a free port now.
  if (!Sock->IsBound) {
    WasiComponent::IpSocketAddress Any;
    Any.Family = Sock->Family;
    if (auto Res = WasiComponent::sockBind(*Sock->Node, Any); !Res) {
      return getStatus(Res);
    }
    Sock->IsBound = true;
  }
  auto Route = WasiComponent::getRouteAddress(*Sock->Node, Remote);
  if (!Route) {
    return fail<Runtime::Component::WitUnit>(getError(Route.error()));
  }
  Sock->Local = std::move(*Route);
  Sock->Remote = Remote;
  return SockResult<Runtime::Component::WitUnit>(Runtime::Component::WitUnit{});
}

Expect<SockResult<Runtime::Component::WitUnit>>
UdpDisconnect::body(const Runtime::Component::CallingFrame &,
                    Runtime::Component::Borrow<UdpSocket> Self) {
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock || !Sock->Remote.has_value()) {
    return fail<Runtime::Component::WitUnit>(SocketError::InvalidState);
  }
  Sock->Remote.reset();
  Sock->Local.reset();
  return SockResult<Runtime::Component::WitUnit>(Runtime::Component::WitUnit{});
}

Expect<Runtime::Component::Later<SockResult<Runtime::Component::WitUnit>>>
UdpSend::body(const Runtime::Component::CallingFrame &Frame,
              Runtime::Component::Borrow<UdpSocket> Self,
              std::vector<uint8_t> Data,
              std::optional<WasiComponent::IpSocketAddress> Remote) {
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock) {
    return fail<Runtime::Component::WitUnit>(SocketError::InvalidState);
  }
  // A connected socket sends to its peer only.
  if (!Remote.has_value()) {
    Remote = Sock->Remote;
  } else if (Sock->Remote.has_value() &&
             !Sock->Remote->isSameAddress(*Remote)) {
    return fail<Runtime::Component::WitUnit>(SocketError::InvalidArgument);
  }
  if (!Remote.has_value() || !Remote->isValidForFamily(Sock->Family) ||
      !Remote->isValidRemote()) {
    return fail<Runtime::Component::WitUnit>(SocketError::InvalidArgument);
  }
  // A datagram the socket cannot take yet goes once it turns writable.
  const std::shared_ptr<WASI::VINode> Node = Sock->Node;
  auto Send = [this, Self, Node, Bytes = std::move(Data), To = *Remote](
                  Executor::ComponentExecutor &,
                  Runtime::Component::HostWait &Wait, bool IsCancelled)
      -> Expect<std::optional<SockResult<Runtime::Component::WitUnit>>> {
    if (IsCancelled) {
      return SockResult<Runtime::Component::WitUnit>(
          Runtime::Component::WitUnit{});
    }
    auto Res = WasiComponent::sockSendTo(*Node, Bytes, To);
    if (!Res && WasiComponent::isPending(Res.error())) {
      WasiComponent::addInterest(Wait, *Node, true);
      return std::nullopt;
    }
    // The first datagram binds a socket nobody bound; so may one that the
    // system refuses after it gave the socket a port.
    if (UdpSocket *Now = Sockets.getSocket(Self);
        Now != nullptr && !Now->IsBound) {
      auto Local = WasiComponent::getNodeAddress(*Node, false);
      Now->IsBound = Res || (Local && Local->getPort() != 0);
    }
    return getStatus(Res);
  };
  Runtime::Component::HostWait First;
  EXPECTED_TRY(auto Sent, Send(Frame.getExecutor(), First, false));
  if (Sent) {
    return std::move(*Sent);
  }
  return Runtime::Component::Later<SockResult<Runtime::Component::WitUnit>>(
      std::move(First), std::move(Send));
}

Expect<Runtime::Component::Later<SockResult<
    std::tuple<std::vector<uint8_t>, WasiComponent::IpSocketAddress>>>>
UdpReceive::body(const Runtime::Component::CallingFrame &Frame,
                 Runtime::Component::Borrow<UdpSocket> Self) {
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock || !Sock->IsBound) {
    return fail<
        std::tuple<std::vector<uint8_t>, WasiComponent::IpSocketAddress>>(
        SocketError::InvalidState);
  }
  // A datagram from another sender than the peer is dropped; after 64 of
  // them the store is given back.
  auto Node = Sock->Node;
  auto Receive = [this, Self, Node](Executor::ComponentExecutor &,
                                    Runtime::Component::HostWait &Wait,
                                    bool IsCancelled)
      -> Expect<std::optional<SockResult<
          std::tuple<std::vector<uint8_t>, WasiComponent::IpSocketAddress>>>> {
    if (IsCancelled) {
      return fail<
          std::tuple<std::vector<uint8_t>, WasiComponent::IpSocketAddress>>(
          SocketError::InvalidState);
    }
    std::vector<uint8_t> Buffer;
    for (uint32_t Dropped = 0; Dropped < 64;) {
      Buffer.resize(65536);
      WasiComponent::IpSocketAddress From;
      auto Res = WasiComponent::sockRecvFrom(*Node, Buffer, From);
      if (!Res && WasiComponent::isPending(Res.error())) {
        WasiComponent::addInterest(Wait, *Node, false);
        return std::nullopt;
      }
      if (!Res) {
        return fail<
            std::tuple<std::vector<uint8_t>, WasiComponent::IpSocketAddress>>(
            getError(Res.error()));
      }
      const UdpSocket *Now = Sockets.getSocket(Self);
      if (Now == nullptr) {
        return fail<
            std::tuple<std::vector<uint8_t>, WasiComponent::IpSocketAddress>>(
            SocketError::InvalidState);
      }
      if (Now->Remote && !Now->Remote->isSameAddress(From)) {
        Dropped += 1;
        continue;
      }
      Buffer.resize(*Res);
      return SockResult<
          std::tuple<std::vector<uint8_t>, WasiComponent::IpSocketAddress>>(
          std::make_tuple(std::move(Buffer), From));
    }
    Wait.Deadline = std::chrono::steady_clock::now();
    return std::nullopt;
  };
  Runtime::Component::HostWait First;
  EXPECTED_TRY(auto Received, Receive(Frame.getExecutor(), First, false));
  if (Received) {
    return std::move(*Received);
  }
  return Runtime::Component::Later<SockResult<
      std::tuple<std::vector<uint8_t>, WasiComponent::IpSocketAddress>>>(
      std::move(First), std::move(Receive));
}

Expect<SockResult<WasiComponent::IpSocketAddress>>
UdpGetAddress::body(const Runtime::Component::CallingFrame &,
                    Runtime::Component::Borrow<UdpSocket> Self) {
  auto *Sock = Sockets.getSocket(Self);
  if (!Sock) {
    return fail<WasiComponent::IpSocketAddress>(SocketError::InvalidState);
  }
  if (IsRemote) {
    if (!Sock->Remote.has_value()) {
      return fail<WasiComponent::IpSocketAddress>(SocketError::InvalidState);
    }
    return SockResult<WasiComponent::IpSocketAddress>(*Sock->Remote);
  }
  if (!Sock->IsBound) {
    return fail<WasiComponent::IpSocketAddress>(SocketError::InvalidState);
  }
  if (Sock->Local) {
    return SockResult<WasiComponent::IpSocketAddress>(*Sock->Local);
  }
  return getAddressResult(*Sock->Node, false);
}

Expect<WasiComponent::IpAddressFamily>
UdpGetAddressFamily::body(const Runtime::Component::CallingFrame &,
                          Runtime::Component::Borrow<UdpSocket> Self) {
  auto *Sock = Sockets.getSocket(Self);
  return Sock ? Sock->Family : WasiComponent::IpAddressFamily::Ipv4;
}

Expect<SockResult<uint64_t>>
UdpGetU64Option::body(const Runtime::Component::CallingFrame &,
                      Runtime::Component::Borrow<UdpSocket> Self) {
  return getSocketOption<uint64_t>(Sockets.getSocket(Self), Option);
}

Expect<SockResult<Runtime::Component::WitUnit>>
UdpSetU64Option::body(const Runtime::Component::CallingFrame &,
                      Runtime::Component::Borrow<UdpSocket> Self,
                      uint64_t Value) {
  return setSocketOption(Sockets.getSocket(Self), Option, Value);
}

Expect<SockResult<uint8_t>>
UdpGetU8Option::body(const Runtime::Component::CallingFrame &,
                     Runtime::Component::Borrow<UdpSocket> Self) {
  return getSocketOption<uint8_t>(Sockets.getSocket(Self), Option);
}

Expect<SockResult<Runtime::Component::WitUnit>>
UdpSetU8Option::body(const Runtime::Component::CallingFrame &,
                     Runtime::Component::Borrow<UdpSocket> Self,
                     uint8_t Value) {
  return setSocketOption(Sockets.getSocket(Self), Option, Value);
}

Expect<Expected<std::vector<WasiComponent::IpAddress>, LookupError>>
ResolveAddresses::body(const Runtime::Component::CallingFrame &,
                       std::string Name) {
  auto Addresses = WasiComponent::getHostAddresses(Name);
  if (!Addresses) {
    return Expected<std::vector<WasiComponent::IpAddress>, LookupError>(
        Unexpected<LookupError>(getLookupError(Addresses.error())));
  }
  return Expected<std::vector<WasiComponent::IpAddress>, LookupError>(
      std::move(*Addresses));
}

SocketsTypesInstance::SocketsTypesInstance()
    : ComponentInstance("wasi:sockets/types@0.3.3") {
  exportType("tcp-socket", addHostResourceType<TcpSocket>([this](uint64_t Rep) {
               TcpSockets.remove(Rep);
             }));
  exportType("udp-socket", addHostResourceType<UdpSocket>([this](uint64_t Rep) {
               UdpSockets.remove(Rep);
             }));
  const auto Mint = getTypeMinter();
  exportType("duration", Mint.primDefType(PrimValType::U64).getTypeIndex());
  exportType("error-code",
             Runtime::Component::Wit<SocketError>::type(Mint).getTypeIndex());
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

  addHostFunc("[static]tcp-socket.create", std::make_unique<TcpCreate>(*this));
  addHostFunc("[method]tcp-socket.bind", std::make_unique<TcpBind>(*this));
  addHostFunc("[method]tcp-socket.connect",
              std::make_unique<TcpConnect>(*this));
  addHostFunc("[method]tcp-socket.listen", std::make_unique<TcpListen>(*this));
  addHostFunc("[method]tcp-socket.send", std::make_unique<TcpSend>(*this));
  addHostFunc("[method]tcp-socket.receive",
              std::make_unique<TcpReceive>(*this));
  addHostFunc("[method]tcp-socket.get-local-address",
              std::make_unique<TcpGetAddress>(*this, false));
  addHostFunc("[method]tcp-socket.get-remote-address",
              std::make_unique<TcpGetAddress>(*this, true));
  addHostFunc("[method]tcp-socket.get-is-listening",
              std::make_unique<TcpGetIsListening>(*this));
  addHostFunc("[method]tcp-socket.get-address-family",
              std::make_unique<TcpGetAddressFamily>(*this));
  addHostFunc("[method]tcp-socket.set-listen-backlog-size",
              std::make_unique<TcpSetListenBacklogSize>(*this));
  addHostFunc("[method]tcp-socket.get-keep-alive-enabled",
              std::make_unique<TcpGetBoolOption>(
                  *this, WasiComponent::SocketOption::KeepAliveEnabled));
  addHostFunc("[method]tcp-socket.set-keep-alive-enabled",
              std::make_unique<TcpSetBoolOption>(
                  *this, WasiComponent::SocketOption::KeepAliveEnabled));
  addHostFunc("[method]tcp-socket.get-keep-alive-idle-time",
              std::make_unique<TcpGetU64Option>(
                  *this, WasiComponent::SocketOption::KeepAliveIdleTime));
  addHostFunc("[method]tcp-socket.set-keep-alive-idle-time",
              std::make_unique<TcpSetU64Option>(
                  *this, WasiComponent::SocketOption::KeepAliveIdleTime));
  addHostFunc("[method]tcp-socket.get-keep-alive-interval",
              std::make_unique<TcpGetU64Option>(
                  *this, WasiComponent::SocketOption::KeepAliveInterval));
  addHostFunc("[method]tcp-socket.set-keep-alive-interval",
              std::make_unique<TcpSetU64Option>(
                  *this, WasiComponent::SocketOption::KeepAliveInterval));
  addHostFunc("[method]tcp-socket.get-keep-alive-count",
              std::make_unique<TcpGetU32Option>(
                  *this, WasiComponent::SocketOption::KeepAliveCount));
  addHostFunc("[method]tcp-socket.set-keep-alive-count",
              std::make_unique<TcpSetU32Option>(
                  *this, WasiComponent::SocketOption::KeepAliveCount));
  addHostFunc("[method]tcp-socket.get-hop-limit",
              std::make_unique<TcpGetU8Option>(
                  *this, WasiComponent::SocketOption::HopLimit));
  addHostFunc("[method]tcp-socket.set-hop-limit",
              std::make_unique<TcpSetU8Option>(
                  *this, WasiComponent::SocketOption::HopLimit));
  addHostFunc("[method]tcp-socket.get-receive-buffer-size",
              std::make_unique<TcpGetU64Option>(
                  *this, WasiComponent::SocketOption::ReceiveBufferSize));
  addHostFunc("[method]tcp-socket.set-receive-buffer-size",
              std::make_unique<TcpSetU64Option>(
                  *this, WasiComponent::SocketOption::ReceiveBufferSize));
  addHostFunc("[method]tcp-socket.get-send-buffer-size",
              std::make_unique<TcpGetU64Option>(
                  *this, WasiComponent::SocketOption::SendBufferSize));
  addHostFunc("[method]tcp-socket.set-send-buffer-size",
              std::make_unique<TcpSetU64Option>(
                  *this, WasiComponent::SocketOption::SendBufferSize));

  addHostFunc("[static]udp-socket.create", std::make_unique<UdpCreate>(*this));
  addHostFunc("[method]udp-socket.bind", std::make_unique<UdpBind>(*this));
  addHostFunc("[method]udp-socket.connect",
              std::make_unique<UdpConnect>(*this));
  addHostFunc("[method]udp-socket.disconnect",
              std::make_unique<UdpDisconnect>(*this));
  addHostFunc("[method]udp-socket.send", std::make_unique<UdpSend>(*this));
  addHostFunc("[method]udp-socket.receive",
              std::make_unique<UdpReceive>(*this));
  addHostFunc("[method]udp-socket.get-local-address",
              std::make_unique<UdpGetAddress>(*this, false));
  addHostFunc("[method]udp-socket.get-remote-address",
              std::make_unique<UdpGetAddress>(*this, true));
  addHostFunc("[method]udp-socket.get-address-family",
              std::make_unique<UdpGetAddressFamily>(*this));
  addHostFunc("[method]udp-socket.get-unicast-hop-limit",
              std::make_unique<UdpGetU8Option>(
                  *this, WasiComponent::SocketOption::HopLimit));
  addHostFunc("[method]udp-socket.set-unicast-hop-limit",
              std::make_unique<UdpSetU8Option>(
                  *this, WasiComponent::SocketOption::HopLimit));
  addHostFunc("[method]udp-socket.get-receive-buffer-size",
              std::make_unique<UdpGetU64Option>(
                  *this, WasiComponent::SocketOption::ReceiveBufferSize));
  addHostFunc("[method]udp-socket.set-receive-buffer-size",
              std::make_unique<UdpSetU64Option>(
                  *this, WasiComponent::SocketOption::ReceiveBufferSize));
  addHostFunc("[method]udp-socket.get-send-buffer-size",
              std::make_unique<UdpGetU64Option>(
                  *this, WasiComponent::SocketOption::SendBufferSize));
  addHostFunc("[method]udp-socket.set-send-buffer-size",
              std::make_unique<UdpSetU64Option>(
                  *this, WasiComponent::SocketOption::SendBufferSize));
}

IpNameLookupInstance::IpNameLookupInstance()
    : ComponentInstance("wasi:sockets/ip-name-lookup@0.3.3") {
  const auto Mint = getTypeMinter();
  exportType("ip-address",
             Runtime::Component::Wit<WasiComponent::IpAddress>::type(Mint)
                 .getTypeIndex());
  exportType("error-code",
             Runtime::Component::Wit<LookupError>::type(Mint).getTypeIndex());
  addHostFunc("resolve-addresses", std::make_unique<ResolveAddresses>());
}

std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newSocketsInstances() {
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Insts;
  Insts.push_back(std::make_unique<SocketsTypesInstance>());
  Insts.push_back(std::make_unique<IpNameLookupInstance>());
  return Insts;
}

} // namespace WasiP3
} // namespace Host
} // namespace WasmEdge
