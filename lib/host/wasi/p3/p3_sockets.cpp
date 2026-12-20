// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "common/defines.h"
#include "executor/component/executor.h"
#include "host/wasi/component/node.h"
#include "host/wasi/p3/future.h"
#include "host/wasi/p3/sockets.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <climits>
#include <cstring>
#include <memory>
#include <utility>

#if !WASMEDGE_OS_WINDOWS
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#endif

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

} // namespace

__wasi_address_family_t getWasiFamily(IpAddressFamily Family) noexcept {
  return Family == IpAddressFamily::Ipv4 ? __WASI_ADDRESS_FAMILY_INET4
                                         : __WASI_ADDRESS_FAMILY_INET6;
}

WASI::WasiExpect<std::shared_ptr<WASI::VINode>>
newSocket(IpAddressFamily Family, __wasi_sock_type_t Type) noexcept {
  EXPECTED_TRY(auto Node, WASI::VINode::sockOpen(getWasiFamily(Family), Type));
  EXPECTED_TRY(Node->fdFdstatSetFlags(__WASI_FDFLAGS_NONBLOCK));
#if !WASMEDGE_OS_WINDOWS
  if (Family == IpAddressFamily::Ipv6) {
    const int32_t On = 1;
    EXPECTED_TRY(auto Handle, Node->getNativeHandler());
    if (::setsockopt(static_cast<int>(Handle), IPPROTO_IPV6, IPV6_V6ONLY, &On,
                     sizeof(On)) != 0) {
      return WASI::WasiUnexpect(__WASI_ERRNO_NOTSUP);
    }
  }
#endif
  return Node;
}

WASI::WasiExpect<void> bindTcp(WASI::VINode &Node,
                               const IpSocketAddress &Local) noexcept {
#if !WASMEDGE_OS_WINDOWS
  // The option belongs to the bind, and means something else on Windows.
  const int32_t On = 1;
  static_cast<void>(Node.sockSetOpt(
      __WASI_SOCK_OPT_LEVEL_SOL_SOCKET, __WASI_SOCK_OPT_SO_REUSEADDR,
      Span<const uint8_t>(reinterpret_cast<const uint8_t *>(&On), sizeof(On))));
#endif
  const auto Raw = Local.raw();
  return Node.sockBind(Raw.Family, Raw.bytes(), Raw.Port);
}

RawAddress IpSocketAddress::raw() const noexcept {
  RawAddress R;
  if (Family == IpAddressFamily::Ipv4) {
    R.Family = __WASI_ADDRESS_FAMILY_INET4;
    R.Length = 4;
    R.Port = V4.Port;
    R.Bytes[0] = std::get<0>(V4.Address);
    R.Bytes[1] = std::get<1>(V4.Address);
    R.Bytes[2] = std::get<2>(V4.Address);
    R.Bytes[3] = std::get<3>(V4.Address);
    return R;
  }
  R.Family = __WASI_ADDRESS_FAMILY_INET6;
  R.Length = 16;
  R.Port = V6.Port;
  const std::array<uint16_t, 8> Segments{
      std::get<0>(V6.Address), std::get<1>(V6.Address), std::get<2>(V6.Address),
      std::get<3>(V6.Address), std::get<4>(V6.Address), std::get<5>(V6.Address),
      std::get<6>(V6.Address), std::get<7>(V6.Address)};
  for (size_t I = 0; I < 8; ++I) {
    R.Bytes[2 * I] = static_cast<uint8_t>(Segments[I] >> 8);
    R.Bytes[2 * I + 1] = static_cast<uint8_t>(Segments[I] & 0xFF);
  }
  return R;
}

bool IpSocketAddress::isUnspecified() const noexcept {
  if (Family == IpAddressFamily::Ipv4) {
    return V4.Address == Ipv4Address{0, 0, 0, 0};
  }
  return V6.Address == Ipv6Address{0, 0, 0, 0, 0, 0, 0, 0};
}

bool IpSocketAddress::isMulticast() const noexcept {
  if (Family == IpAddressFamily::Ipv4) {
    return (std::get<0>(V4.Address) & 0xF0) == 0xE0 ||
           V4.Address == Ipv4Address{255, 255, 255, 255};
  }
  return (std::get<0>(V6.Address) & 0xFF00) == 0xFF00;
}

bool IpSocketAddress::isIpv4Embedded() const noexcept {
  if (Family != IpAddressFamily::Ipv6 || std::get<0>(V6.Address) != 0 ||
      std::get<1>(V6.Address) != 0 || std::get<2>(V6.Address) != 0 ||
      std::get<3>(V6.Address) != 0 || std::get<4>(V6.Address) != 0) {
    return false;
  }
  if (std::get<5>(V6.Address) == 0xFFFF) {
    return true;
  }
  return std::get<5>(V6.Address) == 0 &&
         (std::get<6>(V6.Address) != 0 || std::get<7>(V6.Address) > 1);
}

IpAddress getAddress(__wasi_address_family_t Family,
                     Span<const uint8_t> Bytes) noexcept {
  IpAddress A;
  if (Family == __WASI_ADDRESS_FAMILY_INET6 && Bytes.size() >= 16) {
    A.Family = IpAddressFamily::Ipv6;
    auto Seg = [&Bytes](size_t I) {
      return static_cast<uint16_t>((Bytes[2 * I] << 8) | Bytes[2 * I + 1]);
    };
    A.V6 = std::make_tuple(Seg(0), Seg(1), Seg(2), Seg(3), Seg(4), Seg(5),
                           Seg(6), Seg(7));
    return A;
  }
  A.Family = IpAddressFamily::Ipv4;
  if (Bytes.size() >= 4) {
    A.V4 = std::make_tuple(Bytes[0], Bytes[1], Bytes[2], Bytes[3]);
  }
  return A;
}

uint16_t getPort(uint16_t Wire) noexcept {
  uint8_t Bytes[2];
  std::memcpy(Bytes, &Wire, sizeof(Bytes));
  return static_cast<uint16_t>((Bytes[0] << 8) | Bytes[1]);
}

IpSocketAddress getSocketAddress(__wasi_address_family_t Family,
                                 Span<const uint8_t> Bytes,
                                 uint16_t Port) noexcept {
  const IpAddress Addr = getAddress(Family, Bytes);
  IpSocketAddress S;
  S.Family = Addr.Family;
  if (Addr.Family == IpAddressFamily::Ipv4) {
    S.V4 = Ipv4SocketAddress{Port, Addr.V4};
  } else {
    S.V6 = Ipv6SocketAddress{Port, 0, Addr.V6, 0};
  }
  return S;
}

WASI::WasiExpect<IpSocketAddress> nodeAddress(WASI::VINode &Node,
                                              bool Remote) noexcept {
  __wasi_address_family_t Family = __WASI_ADDRESS_FAMILY_UNSPEC;
  std::array<uint8_t, 16> Bytes{};
  uint16_t Port = 0;
  EXPECTED_TRY(Remote ? Node.sockGetPeerAddr(&Family, Bytes, &Port)
                      : Node.sockGetLocalAddr(&Family, Bytes, &Port));
  if (Family == __WASI_ADDRESS_FAMILY_UNSPEC) {
    return WASI::WasiUnexpect(__WASI_ERRNO_NOTCONN);
  }
  return getSocketAddress(Family, Bytes, Port);
}

WASI::WasiExpect<uint64_t> getOption(WASI::VINode &Node, IpAddressFamily Family,
                                     SocketOption Option) noexcept {
  int32_t Value = 0;
  switch (Option) {
  case SocketOption::KeepAliveEnabled:
  case SocketOption::ReceiveBufferSize:
  case SocketOption::SendBufferSize: {
    const auto Name =
        Option == SocketOption::KeepAliveEnabled ? __WASI_SOCK_OPT_SO_KEEPALIVE
        : Option == SocketOption::ReceiveBufferSize ? __WASI_SOCK_OPT_SO_RCVBUF
                                                    : __WASI_SOCK_OPT_SO_SNDBUF;
    Span<uint8_t> Flag(reinterpret_cast<uint8_t *>(&Value), sizeof(Value));
    EXPECTED_TRY(Node.sockGetOpt(__WASI_SOCK_OPT_LEVEL_SOL_SOCKET, Name, Flag));
    return static_cast<uint64_t>(Value);
  }
  default:
    break;
  }
#if WASMEDGE_OS_WINDOWS
  (void)Family;
  return WASI::WasiUnexpect(__WASI_ERRNO_NOTSUP);
#else
  EXPECTED_TRY(auto Handle, Node.getNativeHandler());
  const int Fd = static_cast<int>(Handle);
  int Level = IPPROTO_TCP;
  int Name = 0;
  switch (Option) {
  case SocketOption::KeepAliveIdleTime:
#if WASMEDGE_OS_MACOS
    Name = TCP_KEEPALIVE;
#else
    Name = TCP_KEEPIDLE;
#endif
    break;
  case SocketOption::KeepAliveInterval:
    Name = TCP_KEEPINTVL;
    break;
  case SocketOption::KeepAliveCount:
    Name = TCP_KEEPCNT;
    break;
  case SocketOption::HopLimit:
    Level = Family == IpAddressFamily::Ipv4 ? IPPROTO_IP : IPPROTO_IPV6;
    Name = Family == IpAddressFamily::Ipv4 ? IP_TTL : IPV6_UNICAST_HOPS;
    break;
  default:
    return WASI::WasiUnexpect(__WASI_ERRNO_NOTSUP);
  }
  socklen_t Size = sizeof(Value);
  if (::getsockopt(Fd, Level, Name, &Value, &Size) != 0) {
    return WASI::WasiUnexpect(__WASI_ERRNO_INVAL);
  }
  if (Option == SocketOption::KeepAliveIdleTime ||
      Option == SocketOption::KeepAliveInterval) {
    return static_cast<uint64_t>(Value) * 1000000000U;
  }
  return static_cast<uint64_t>(Value);
#endif
}

WASI::WasiExpect<void> setOption(WASI::VINode &Node, IpAddressFamily Family,
                                 SocketOption Option, uint64_t Value) noexcept {
  // A value beyond what the option takes is clamped, not refused.
  int32_t Native = static_cast<int32_t>(std::min<uint64_t>(Value, INT32_MAX));
  switch (Option) {
  case SocketOption::KeepAliveEnabled:
  case SocketOption::ReceiveBufferSize:
  case SocketOption::SendBufferSize: {
    const auto Name =
        Option == SocketOption::KeepAliveEnabled ? __WASI_SOCK_OPT_SO_KEEPALIVE
        : Option == SocketOption::ReceiveBufferSize ? __WASI_SOCK_OPT_SO_RCVBUF
                                                    : __WASI_SOCK_OPT_SO_SNDBUF;
    auto Res = Node.sockSetOpt(
        __WASI_SOCK_OPT_LEVEL_SOL_SOCKET, Name,
        Span<const uint8_t>(reinterpret_cast<const uint8_t *>(&Native),
                            sizeof(Native)));
    // The system caps a buffer size its own way.
    if (!Res && Option != SocketOption::KeepAliveEnabled &&
        (Res.error() == __WASI_ERRNO_NOBUFS ||
         Res.error() == __WASI_ERRNO_INVAL)) {
      return {};
    }
    return Res;
  }
  default:
    break;
  }
#if WASMEDGE_OS_WINDOWS
  (void)Family;
  return WASI::WasiUnexpect(__WASI_ERRNO_NOTSUP);
#else
  EXPECTED_TRY(auto Handle, Node.getNativeHandler());
  const int Fd = static_cast<int>(Handle);
  int Level = IPPROTO_TCP;
  int Name = 0;
  switch (Option) {
  case SocketOption::KeepAliveIdleTime:
  case SocketOption::KeepAliveInterval:
    // The kernel takes whole seconds, at most 32767; a shorter time rounds
    // up to one.
    Native = static_cast<int32_t>(std::clamp<uint64_t>(
        Value / 1000000000U + (Value % 1000000000U != 0 ? 1 : 0), 1, 32767));
#if WASMEDGE_OS_MACOS
    Name = Option == SocketOption::KeepAliveIdleTime ? TCP_KEEPALIVE
                                                     : TCP_KEEPINTVL;
#else
    Name = Option == SocketOption::KeepAliveIdleTime ? TCP_KEEPIDLE
                                                     : TCP_KEEPINTVL;
#endif
    break;
  case SocketOption::KeepAliveCount:
    Native = std::clamp<int32_t>(Native, 1, 127);
    Name = TCP_KEEPCNT;
    break;
  case SocketOption::HopLimit:
    Level = Family == IpAddressFamily::Ipv4 ? IPPROTO_IP : IPPROTO_IPV6;
    Name = Family == IpAddressFamily::Ipv4 ? IP_TTL : IPV6_UNICAST_HOPS;
    break;
  default:
    return WASI::WasiUnexpect(__WASI_ERRNO_NOTSUP);
  }
  if (::setsockopt(Fd, Level, Name, &Native, sizeof(Native)) != 0) {
    return WASI::WasiUnexpect(__WASI_ERRNO_INVAL);
  }
  return {};
#endif
}

namespace {

// The local or peer address of a socket node.
SockResult<IpSocketAddress> queryAddress(WASI::VINode &Node,
                                         bool Remote) noexcept {
  auto Res = nodeAddress(Node, Remote);
  if (!Res) {
    return Unexpected<SocketError>(getError(Res.error()));
  }
  return *Res;
}

template <typename T>
SockResult<T> optionResult(WASI::WasiExpect<uint64_t> Res) noexcept {
  if (!Res) {
    return Unexpected<SocketError>(getError(Res.error()));
  }
  return static_cast<T>(*Res);
}

SockStatus getStatus(WASI::WasiExpect<void> Res) noexcept {
  if (!Res) {
    return Unexpected<SocketError>(getError(Res.error()));
  }
  return Runtime::Component::WitUnit{};
}

// Whether the network policy lets the guest reach an address.
bool allowsAddress(const WasiComponent::NetworkPolicy *Policy,
                   const IpSocketAddress &Addr) noexcept {
  return !Policy || Policy->allowsAddress(Addr.raw().bytes());
}

} // namespace

Expect<SockResult<Runtime::Component::Own<TcpSocket>>>
TcpCreate::body(Runtime::Component::CallingFrame &, IpAddressFamily Family) {
  if (Policy && !Policy->allowsSockets()) {
    return SockResult<Runtime::Component::Own<TcpSocket>>(
        Unexpected<SocketError>(SocketError::AccessDenied));
  }
  auto Node = newSocket(Family, __WASI_SOCK_TYPE_SOCK_STREAM);
  if (!Node) {
    return SockResult<Runtime::Component::Own<TcpSocket>>(
        Unexpected<SocketError>(getError(Node.error())));
  }
  auto Sock = std::make_unique<TcpSocket>();
  Sock->Node = std::move(*Node);
  Sock->Family = Family;
  return SockResult<Runtime::Component::Own<TcpSocket>>(
      Runtime::Component::Own<TcpSocket>{Table.add(std::move(Sock))});
}

Expect<SockStatus> TcpBind::body(Runtime::Component::CallingFrame &,
                                 TcpBorrow Self, IpSocketAddress Local) {
  auto Sock = Table.get(Self.Rep);
  if (!Sock) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidState));
  }
  if (Local.Family != Sock->Family || Local.isMulticast() ||
      Local.isIpv4Embedded()) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidArgument));
  }
  if (Sock->Status != TcpSocketState::Unbound) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidState));
  }
  auto Res = bindTcp(*Sock->Node, Local);
  if (Res) {
    Sock->Status = TcpSocketState::Bound;
  }
  return getStatus(Res);
}

Expect<SockStatus> TcpConnect::body(Runtime::Component::CallingFrame &Frame,
                                    TcpBorrow Self, IpSocketAddress Remote) {
  auto Sock = Table.get(Self.Rep);
  if (!Sock) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidState));
  }
  const auto Raw = Remote.raw();
  if (Remote.Family != Sock->Family || Remote.isMulticast() ||
      Remote.isIpv4Embedded() || Remote.isUnspecified() || Raw.Port == 0) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidArgument));
  }
  if (Sock->Status != TcpSocketState::Unbound &&
      Sock->Status != TcpSocketState::Bound) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidState));
  }
  if (!allowsAddress(Policy, Remote)) {
    return SockStatus(Unexpected<SocketError>(SocketError::AccessDenied));
  }
  // A socket connects once: a failed attempt closes it.
  Sock->Status = TcpSocketState::Connecting;
  const std::shared_ptr<WASI::VINode> Node = Sock->Node;
  EXPECTED_TRY(auto Res, WasiComponent::sockConnect(Frame, *Node, Raw.Family,
                                                    Raw.bytes(), Raw.Port));
  if (TcpSocket *Connected = Table.get(Self.Rep)) {
    Connected->Status = Res && !Frame.isCancelled() ? TcpSocketState::Connected
                                                    : TcpSocketState::Closed;
  }
  if (Frame.isCancelled()) {
    return SockStatus(Runtime::Component::WitUnit{});
  }
  return getStatus(Res);
}

void TcpListen::declare(const Runtime::Component::TypeMinter &Mint) noexcept {
  HostFunction::declare(Mint);
  SocketType =
      Runtime::Component::Wit<Runtime::Component::Own<TcpSocket>>::type(Mint);
}

Expect<
    SockResult<Runtime::Component::Stream<Runtime::Component::Own<TcpSocket>>>>
TcpListen::body(Runtime::Component::CallingFrame &Frame, TcpBorrow Self) {
  auto Sock = Table.get(Self.Rep);
  if (!Sock) {
    return SockResult<
        Runtime::Component::Stream<Runtime::Component::Own<TcpSocket>>>(
        Unexpected<SocketError>(SocketError::InvalidState));
  }
  if (Sock->Status != TcpSocketState::Unbound &&
      Sock->Status != TcpSocketState::Bound) {
    return SockResult<
        Runtime::Component::Stream<Runtime::Component::Own<TcpSocket>>>(
        Unexpected<SocketError>(SocketError::InvalidState));
  }
  if (Policy && !Policy->allowsListen()) {
    return SockResult<
        Runtime::Component::Stream<Runtime::Component::Own<TcpSocket>>>(
        Unexpected<SocketError>(SocketError::AccessDenied));
  }
  // A socket nobody bound gets a port of every local address first.
  WASI::WasiExpect<void> Listened;
  if (Sock->Status == TcpSocketState::Unbound) {
    IpSocketAddress Any;
    Any.Family = Sock->Family;
    Listened = bindTcp(*Sock->Node, Any);
  }
  if (Listened) {
    Listened = Sock->Node->sockListen(static_cast<int32_t>(Sock->Backlog));
  }
  if (!Listened) {
    return SockResult<
        Runtime::Component::Stream<Runtime::Component::Own<TcpSocket>>>(
        Unexpected<SocketError>(getError(Listened.error())));
  }
  Sock->Status = TcpSocketState::Listening;
  auto Data = Frame.getExecutor().newHostStream(Frame, false, SocketType);
  Runtime::Component::Stream<Runtime::Component::Own<TcpSocket>> Accepted{
      Data.second};
  auto Node = Sock->Node;
  const IpAddressFamily Family = Sock->Family;
  TcpTable *Sockets = &Table;
  Frame.spawn([Node, Data, Family, Sockets](
                  Runtime::Component::CallingFrame &Spawned) -> Expect<void> {
    const auto Gone = [&Spawned, End = Data.first]() {
      return isPeerGone(Spawned, End);
    };
    while (true) {
      // Bound, not copied: GCC 13 takes a copy for maybe uninitialized.
      EXPECTED_TRY(auto &&Res, WasiComponent::sockAccept(Spawned, *Node, Gone));
      // Nobody takes another connection: the listener is let go.
      if (Gone()) {
        break;
      }
      if (!Res) {
        // A connection that failed on its way, or a table that is full for
        // now, leaves the listener at work.
        switch (Res.error()) {
        case __WASI_ERRNO_MFILE:
        case __WASI_ERRNO_NFILE:
        case __WASI_ERRNO_NOBUFS:
        case __WASI_ERRNO_NOMEM:
          EXPECTED_TRY(Spawned.sleepFor(std::chrono::milliseconds(50)));
          [[fallthrough]];
        case __WASI_ERRNO_CONNABORTED:
        case __WASI_ERRNO_INTR:
        case __WASI_ERRNO_PROTO:
        case __WASI_ERRNO_NETDOWN:
        case __WASI_ERRNO_NETUNREACH:
        case __WASI_ERRNO_HOSTUNREACH:
          if (!Spawned.isCancelled()) {
            continue;
          }
          break;
        default:
          break;
        }
        break;
      }
      auto Conn = std::make_unique<TcpSocket>();
      Conn->Node = std::move(*Res);
      Conn->Family = Family;
      Conn->Status = TcpSocketState::Connected;
      const uint64_t Rep = Sockets->add(std::move(Conn));
      std::vector<ComponentValVariant> One{
          Runtime::Component::Wit<Runtime::Component::Own<TcpSocket>>::into(
              Runtime::Component::Own<TcpSocket>{Rep})};
      EXPECTED_TRY(auto Outcome, Spawned.getExecutor().writeStream(
                                     Spawned, Data.first, std::move(One)));
      if (Outcome !=
          Runtime::Instance::Component::StreamInstance::CopyResult::Completed) {
        // Nobody took the connection: its socket goes with it.
        Sockets->remove(Rep);
        break;
      }
    }
    Spawned.getExecutor().dropStreamHandle(Spawned, Data.first);
    return {};
  });
  return SockResult<
      Runtime::Component::Stream<Runtime::Component::Own<TcpSocket>>>(
      std::move(Accepted));
}

void TcpSend::declare(const Runtime::Component::TypeMinter &Mint) noexcept {
  HostFunction::declare(Mint);
  ResultType = Runtime::Component::Wit<SockStatus>::type(Mint);
}

Expect<Runtime::Component::Future<SockStatus>>
TcpSend::body(Runtime::Component::CallingFrame &Frame, TcpBorrow Self,
              Runtime::Component::Stream<uint8_t> Data) {
  const uint32_t In = Data.HandleIdx;
  auto Done = Frame.getExecutor().newHostStream(Frame, true, ResultType);
  Runtime::Component::Future<SockStatus> DoneFuture{Done.second};
  // A connected socket sends once.
  TcpSocket *Sock = Table.get(Self.Rep);
  if (!Sock || Sock->Status != TcpSocketState::Connected || Sock->Sending) {
    Frame.getExecutor().dropStreamHandle(Frame, In);
    resolveLater<SockStatus>(
        Frame, Done.first,
        Unexpected<SocketError>(SocketError(SocketError::InvalidState)));
    return DoneFuture;
  }
  Sock->Sending = true;
  // The stream outlives the handle of its socket.
  auto Node = Sock->Node;
  Frame.spawn([Node, In, Done](
                  Runtime::Component::CallingFrame &Spawned) -> Expect<void> {
    auto &Exec = Spawned.getExecutor();
    std::vector<uint8_t> Chunk;
    SockStatus Status{Runtime::Component::WitUnit{}};
    while (true) {
      EXPECTED_TRY(auto Outcome, Exec.readStream(Spawned, In, Chunk, 65536));
      if (!Chunk.empty()) {
        EXPECTED_TRY(auto Sent, WasiComponent::sockSend(Spawned, *Node, Chunk));
        if (!Sent) {
          Status = Unexpected<SocketError>(getError(Sent.error()));
          break;
        }
      }
      if (Outcome ==
          Runtime::Instance::Component::StreamInstance::CopyResult::Dropped) {
        // The end of the stream ends this direction of the connection.
        Node->sockShutdown(__WASI_SDFLAGS_WR);
        break;
      }
      if (Outcome == Runtime::Instance::Component::StreamInstance::CopyResult::
                         Cancelled ||
          Spawned.isCancelled()) {
        Status = Unexpected<SocketError>(SocketError::InvalidState);
        break;
      }
    }
    Exec.dropStreamHandle(Spawned, In);
    resolveLater<SockStatus>(Spawned, Done.first, std::move(Status));
    return {};
  });
  return DoneFuture;
}

void TcpReceive::declare(const Runtime::Component::TypeMinter &Mint) noexcept {
  HostFunction::declare(Mint);
  ResultType = Runtime::Component::Wit<SockStatus>::type(Mint);
}

Expect<std::tuple<Runtime::Component::Stream<uint8_t>,
                  Runtime::Component::Future<SockStatus>>>
TcpReceive::body(Runtime::Component::CallingFrame &Frame, TcpBorrow Self) {
  auto Data = Frame.getExecutor().newHostStream(
      Frame, false, ComponentValType(ComponentTypeCode::U8));
  auto Done = Frame.getExecutor().newHostStream(Frame, true, ResultType);
  std::tuple<Runtime::Component::Stream<uint8_t>,
             Runtime::Component::Future<SockStatus>>
      Ends{Runtime::Component::Stream<uint8_t>{Data.second},
           Runtime::Component::Future<SockStatus>{Done.second}};
  auto Sock = Table.get(Self.Rep);
  if (!Sock || Sock->Status != TcpSocketState::Connected || Sock->Receiving) {
    Frame.getExecutor().dropStreamHandle(Frame, Data.first);
    resolveLater<SockStatus>(
        Frame, Done.first,
        Unexpected<SocketError>(SocketError(SocketError::InvalidState)));
    return Ends;
  }
  Sock->Receiving = true;
  auto Node = Sock->Node;
  Frame.spawn([Node, Data, Done](
                  Runtime::Component::CallingFrame &Spawned) -> Expect<void> {
    std::vector<uint8_t> Buffer(65536);
    SockStatus Status{Runtime::Component::WitUnit{}};
    const auto Gone = [&Spawned, End = Data.first]() {
      return isPeerGone(Spawned, End);
    };
    while (true) {
      EXPECTED_TRY(auto Read, WasiComponent::sockRecv(Spawned, *Node, Buffer,
                                                      std::nullopt, Gone));
      // The guest receives no more: what the peer still sends is discarded.
      if (Gone()) {
        Node->sockShutdown(__WASI_SDFLAGS_RD);
        break;
      }
      if (!Read) {
        Status = Unexpected<SocketError>(getError(Read.error()));
        break;
      }
      if (*Read == 0) {
        break;
      }
      EXPECTED_TRY(
          auto Outcome,
          Spawned.getExecutor().writeStream(
              Spawned, Data.first, Span<const uint8_t>(Buffer.data(), *Read)));
      if (Outcome !=
          Runtime::Instance::Component::StreamInstance::CopyResult::Completed) {
        break;
      }
    }
    Spawned.getExecutor().dropStreamHandle(Spawned, Data.first);
    resolveLater<SockStatus>(Spawned, Done.first, std::move(Status));
    return {};
  });
  return Ends;
}

Expect<SockResult<IpSocketAddress>>
TcpGetAddress::body(Runtime::Component::CallingFrame &, TcpBorrow Self) {
  auto Sock = Table.get(Self.Rep);
  if (!Sock || (Remote ? Sock->Status != TcpSocketState::Connected
                       : Sock->Status == TcpSocketState::Unbound)) {
    return SockResult<IpSocketAddress>(
        Unexpected<SocketError>(SocketError::InvalidState));
  }
  return queryAddress(*Sock->Node, Remote);
}

Expect<bool> TcpGetIsListening::body(Runtime::Component::CallingFrame &,
                                     TcpBorrow Self) {
  auto Sock = Table.get(Self.Rep);
  return Sock && Sock->Status == TcpSocketState::Listening;
}

Expect<IpAddressFamily>
TcpGetAddressFamily::body(Runtime::Component::CallingFrame &, TcpBorrow Self) {
  auto Sock = Table.get(Self.Rep);
  return Sock ? Sock->Family : IpAddressFamily::Ipv4;
}

Expect<SockStatus>
TcpSetListenBacklogSize::body(Runtime::Component::CallingFrame &,
                              TcpBorrow Self, uint64_t Value) {
  auto Sock = Table.get(Self.Rep);
  if (!Sock) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidState));
  }
  if (Value == 0) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidArgument));
  }
  if (Sock->Status == TcpSocketState::Connecting ||
      Sock->Status == TcpSocketState::Connected) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidState));
  }
  Sock->Backlog = Value > 4096 ? 4096 : Value;
  if (Sock->Status == TcpSocketState::Listening) {
    return getStatus(
        Sock->Node->sockListen(static_cast<int32_t>(Sock->Backlog)));
  }
  return SockStatus(Runtime::Component::WitUnit{});
}

Expect<SockResult<bool>>
TcpGetBoolOption::body(Runtime::Component::CallingFrame &, TcpBorrow Self) {
  auto Sock = Table.get(Self.Rep);
  if (!Sock) {
    return SockResult<bool>(Unexpected<SocketError>(SocketError::InvalidState));
  }
  return optionResult<bool>(getOption(*Sock->Node, Sock->Family, Option));
}

Expect<SockStatus> TcpSetBoolOption::body(Runtime::Component::CallingFrame &,
                                          TcpBorrow Self, bool Value) {
  auto Sock = Table.get(Self.Rep);
  if (!Sock) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidState));
  }
  return getStatus(setOption(*Sock->Node, Sock->Family, Option, Value ? 1 : 0));
}

Expect<SockResult<uint64_t>>
TcpGetU64Option::body(Runtime::Component::CallingFrame &, TcpBorrow Self) {
  auto Sock = Table.get(Self.Rep);
  if (!Sock) {
    return SockResult<uint64_t>(
        Unexpected<SocketError>(SocketError::InvalidState));
  }
  return optionResult<uint64_t>(getOption(*Sock->Node, Sock->Family, Option));
}

Expect<SockStatus> TcpSetU64Option::body(Runtime::Component::CallingFrame &,
                                         TcpBorrow Self, uint64_t Value) {
  auto Sock = Table.get(Self.Rep);
  if (!Sock) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidState));
  }
  if (Value == 0) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidArgument));
  }
  return getStatus(setOption(*Sock->Node, Sock->Family, Option, Value));
}

Expect<SockResult<uint32_t>>
TcpGetU32Option::body(Runtime::Component::CallingFrame &, TcpBorrow Self) {
  auto Sock = Table.get(Self.Rep);
  if (!Sock) {
    return SockResult<uint32_t>(
        Unexpected<SocketError>(SocketError::InvalidState));
  }
  return optionResult<uint32_t>(getOption(*Sock->Node, Sock->Family, Option));
}

Expect<SockStatus> TcpSetU32Option::body(Runtime::Component::CallingFrame &,
                                         TcpBorrow Self, uint32_t Value) {
  auto Sock = Table.get(Self.Rep);
  if (!Sock) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidState));
  }
  if (Value == 0) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidArgument));
  }
  return getStatus(setOption(*Sock->Node, Sock->Family, Option, Value));
}

Expect<SockResult<uint8_t>>
TcpGetU8Option::body(Runtime::Component::CallingFrame &, TcpBorrow Self) {
  auto Sock = Table.get(Self.Rep);
  if (!Sock) {
    return SockResult<uint8_t>(
        Unexpected<SocketError>(SocketError::InvalidState));
  }
  return optionResult<uint8_t>(getOption(*Sock->Node, Sock->Family, Option));
}

Expect<SockStatus> TcpSetU8Option::body(Runtime::Component::CallingFrame &,
                                        TcpBorrow Self, uint8_t Value) {
  auto Sock = Table.get(Self.Rep);
  if (!Sock) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidState));
  }
  if (Value == 0) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidArgument));
  }
  return getStatus(setOption(*Sock->Node, Sock->Family, Option, Value));
}

Expect<SockResult<Runtime::Component::Own<UdpSocket>>>
UdpCreate::body(Runtime::Component::CallingFrame &, IpAddressFamily Family) {
  if (Policy && !Policy->allowsSockets()) {
    return SockResult<Runtime::Component::Own<UdpSocket>>(
        Unexpected<SocketError>(SocketError::AccessDenied));
  }
  auto Node = newSocket(Family, __WASI_SOCK_TYPE_SOCK_DGRAM);
  if (!Node) {
    return SockResult<Runtime::Component::Own<UdpSocket>>(
        Unexpected<SocketError>(getError(Node.error())));
  }
  auto Sock = std::make_unique<UdpSocket>();
  Sock->Node = std::move(*Node);
  Sock->Family = Family;
  return SockResult<Runtime::Component::Own<UdpSocket>>(
      Runtime::Component::Own<UdpSocket>{Table.add(std::move(Sock))});
}

Expect<SockStatus> UdpBind::body(Runtime::Component::CallingFrame &,
                                 UdpBorrow Self, IpSocketAddress Local) {
  auto Sock = Table.get(Self.Rep);
  if (!Sock) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidState));
  }
  if (Local.Family != Sock->Family || Local.isIpv4Embedded()) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidArgument));
  }
  if (Sock->Bound) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidState));
  }
  const auto Raw = Local.raw();
  auto Res = Sock->Node->sockBind(Raw.Family, Raw.bytes(), Raw.Port);
  Sock->Bound = static_cast<bool>(Res);
  return getStatus(Res);
}

Expect<SockStatus> UdpConnect::body(Runtime::Component::CallingFrame &,
                                    UdpBorrow Self, IpSocketAddress Remote) {
  auto Sock = Table.get(Self.Rep);
  if (!Sock) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidState));
  }
  if (Remote.Family != Sock->Family || Remote.isIpv4Embedded() ||
      Remote.isUnspecified() || Remote.raw().Port == 0) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidArgument));
  }
  if (!allowsAddress(Policy, Remote)) {
    return SockStatus(Unexpected<SocketError>(SocketError::AccessDenied));
  }
  // A socket nobody bound gets a free port now.
  if (!Sock->Bound) {
    IpSocketAddress Any;
    Any.Family = Sock->Family;
    const auto Raw = Any.raw();
    if (auto Res = Sock->Node->sockBind(Raw.Family, Raw.bytes(), Raw.Port);
        !Res) {
      return getStatus(Res);
    }
    Sock->Bound = true;
  }
  Sock->Remote = Remote;
  return SockStatus(Runtime::Component::WitUnit{});
}

Expect<SockStatus> UdpDisconnect::body(Runtime::Component::CallingFrame &,
                                       UdpBorrow Self) {
  auto Sock = Table.get(Self.Rep);
  if (!Sock) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidState));
  }
  if (!Sock->Remote.has_value()) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidState));
  }
  Sock->Remote.reset();
  return SockStatus(Runtime::Component::WitUnit{});
}

Expect<SockStatus> UdpSend::body(Runtime::Component::CallingFrame &Frame,
                                 UdpBorrow Self, std::vector<uint8_t> Data,
                                 std::optional<IpSocketAddress> Remote) {
  auto Sock = Table.get(Self.Rep);
  if (!Sock) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidState));
  }
  // A connected socket sends to its peer only.
  if (!Remote.has_value()) {
    Remote = Sock->Remote;
  } else if (Sock->Remote.has_value() && Sock->Remote->raw() != Remote->raw()) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidArgument));
  }
  if (!Remote.has_value() || Remote->Family != Sock->Family ||
      Remote->isIpv4Embedded() || Remote->isUnspecified() ||
      Remote->raw().Port == 0) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidArgument));
  }
  if (!allowsAddress(Policy, *Remote)) {
    return SockStatus(Unexpected<SocketError>(SocketError::AccessDenied));
  }
  const auto Raw = Remote->raw();
  while (true) {
    std::array<Span<const uint8_t>, 1> IOVs{Span<const uint8_t>(Data)};
    __wasi_size_t Sent = 0;
    auto Res = Sock->Node->sockSendTo(IOVs, static_cast<__wasi_siflags_t>(0),
                                      Raw.Family, Raw.bytes(), Raw.Port, Sent);
    if (Res || !WasiComponent::isPending(Res.error())) {
      // The first datagram binds a socket nobody bound.
      Sock->Bound = Sock->Bound || static_cast<bool>(Res);
      return getStatus(Res);
    }
    EXPECTED_TRY(WasiComponent::waitReady(Frame, *Sock->Node, true));
    if (Frame.isCancelled()) {
      return SockStatus(Runtime::Component::WitUnit{});
    }
  }
}

Expect<SockResult<std::tuple<std::vector<uint8_t>, IpSocketAddress>>>
UdpReceive::body(Runtime::Component::CallingFrame &Frame, UdpBorrow Self) {
  auto Sock = Table.get(Self.Rep);
  if (!Sock || !Sock->Bound) {
    return SockResult<std::tuple<std::vector<uint8_t>, IpSocketAddress>>(
        Unexpected<SocketError>(SocketError::InvalidState));
  }
  auto Node = Sock->Node;
  // A datagram from another sender than the connected one is dropped.
  const auto Wanted = Sock->Remote;
  while (true) {
    std::vector<uint8_t> Buffer(65536);
    std::array<Span<uint8_t>, 1> IOVs{Span<uint8_t>(Buffer)};
    __wasi_size_t Count = 0;
    __wasi_roflags_t RoFlags = static_cast<__wasi_roflags_t>(0);
    __wasi_address_family_t Family = __WASI_ADDRESS_FAMILY_UNSPEC;
    std::array<uint8_t, 16> Bytes{};
    uint16_t Port = 0;
    auto Res = Node->sockRecvFrom(IOVs, static_cast<__wasi_riflags_t>(0),
                                  &Family, Bytes, &Port, Count, RoFlags);
    if (!Res && WasiComponent::isPending(Res.error())) {
      EXPECTED_TRY(WasiComponent::waitReady(Frame, *Node, false));
      if (Frame.isCancelled()) {
        return SockResult<std::tuple<std::vector<uint8_t>, IpSocketAddress>>(
            Unexpected<SocketError>(SocketError::InvalidState));
      }
      continue;
    }
    if (!Res) {
      return SockResult<std::tuple<std::vector<uint8_t>, IpSocketAddress>>(
          Unexpected<SocketError>(getError(Res.error())));
    }
    IpSocketAddress From = getSocketAddress(Family, Bytes, getPort(Port));
    if ((Wanted.has_value() && Wanted->raw() != From.raw()) ||
        !allowsAddress(Policy, From)) {
      continue;
    }
    Buffer.resize(Count);
    return SockResult<std::tuple<std::vector<uint8_t>, IpSocketAddress>>(
        std::make_tuple(std::move(Buffer), From));
  }
}

Expect<SockResult<IpSocketAddress>>
UdpGetAddress::body(Runtime::Component::CallingFrame &, UdpBorrow Self) {
  auto Sock = Table.get(Self.Rep);
  if (!Sock) {
    return SockResult<IpSocketAddress>(
        Unexpected<SocketError>(SocketError::InvalidState));
  }
  if (Remote) {
    if (!Sock->Remote.has_value()) {
      return SockResult<IpSocketAddress>(
          Unexpected<SocketError>(SocketError::InvalidState));
    }
    return SockResult<IpSocketAddress>(*Sock->Remote);
  }
  if (!Sock->Bound) {
    return SockResult<IpSocketAddress>(
        Unexpected<SocketError>(SocketError::InvalidState));
  }
  return queryAddress(*Sock->Node, false);
}

Expect<IpAddressFamily>
UdpGetAddressFamily::body(Runtime::Component::CallingFrame &, UdpBorrow Self) {
  auto Sock = Table.get(Self.Rep);
  return Sock ? Sock->Family : IpAddressFamily::Ipv4;
}

Expect<SockResult<uint64_t>>
UdpGetU64Option::body(Runtime::Component::CallingFrame &, UdpBorrow Self) {
  auto Sock = Table.get(Self.Rep);
  if (!Sock) {
    return SockResult<uint64_t>(
        Unexpected<SocketError>(SocketError::InvalidState));
  }
  return optionResult<uint64_t>(getOption(*Sock->Node, Sock->Family, Option));
}

Expect<SockStatus> UdpSetU64Option::body(Runtime::Component::CallingFrame &,
                                         UdpBorrow Self, uint64_t Value) {
  auto Sock = Table.get(Self.Rep);
  if (!Sock) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidState));
  }
  if (Value == 0) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidArgument));
  }
  return getStatus(setOption(*Sock->Node, Sock->Family, Option, Value));
}

Expect<SockResult<uint8_t>>
UdpGetU8Option::body(Runtime::Component::CallingFrame &, UdpBorrow Self) {
  auto Sock = Table.get(Self.Rep);
  if (!Sock) {
    return SockResult<uint8_t>(
        Unexpected<SocketError>(SocketError::InvalidState));
  }
  return optionResult<uint8_t>(getOption(*Sock->Node, Sock->Family, Option));
}

Expect<SockStatus> UdpSetU8Option::body(Runtime::Component::CallingFrame &,
                                        UdpBorrow Self, uint8_t Value) {
  auto Sock = Table.get(Self.Rep);
  if (!Sock) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidState));
  }
  if (Value == 0) {
    return SockStatus(Unexpected<SocketError>(SocketError::InvalidArgument));
  }
  return getStatus(setOption(*Sock->Node, Sock->Family, Option, Value));
}

WASI::WasiExpect<std::vector<IpAddress>>
resolveHostname(const std::string &Name) noexcept {
  // A name is an address or the labels of a domain: it holds no space, no
  // control and no part of a URL, and a colon only inside an IPv6 address,
  // which may come in brackets.
  std::string_view Host = Name;
  const bool IsBracketed =
      Host.size() >= 2 && Host.front() == '[' && Host.back() == ']';
  if (IsBracketed) {
    Host = Host.substr(1, Host.size() - 2);
  }
  const bool IsIpv6 = IsBracketed || Host.find(':') != std::string_view::npos;
  if (Host.empty() || Host.size() > 253) {
    return WASI::WasiUnexpect(__WASI_ERRNO_INVAL);
  }
  for (char C : Host) {
    const auto U = static_cast<unsigned char>(C);
    if (U <= 0x20 || U == 0x7F ||
        (IsIpv6 ? !std::isxdigit(U) && C != ':' && C != '.'
                : std::strchr("#%/<>?@[\\]^|", C) != nullptr)) {
      return WASI::WasiUnexpect(__WASI_ERRNO_INVAL);
    }
  }
  // The preview-1 resolver fills caller-owned records.
  constexpr uint32_t Max = 16;
  std::array<__wasi_addrinfo_t, Max> Infos{};
  std::array<__wasi_sockaddr_t, Max> Addrs{};
  std::array<std::array<char, 32>, Max> Data{};
  std::array<std::array<char, 256>, Max> Names{};
  std::array<__wasi_addrinfo_t *, Max> InfoPtrs;
  std::array<__wasi_sockaddr_t *, Max> AddrPtrs;
  std::array<Span<char>, Max> DataSpans;
  std::array<Span<char>, Max> NameSpans;
  for (uint32_t I = 0; I < Max; ++I) {
    InfoPtrs[I] = &Infos[I];
    AddrPtrs[I] = &Addrs[I];
    DataSpans[I] = Data[I];
    NameSpans[I] = Names[I];
  }
  __wasi_addrinfo_t Hint;
  std::memset(&Hint, 0, sizeof(Hint));
  Hint.ai_family = __WASI_ADDRESS_FAMILY_UNSPEC;
  // Only the addresses matter: one socket type keeps the duplicates out.
  Hint.ai_socktype = __WASI_SOCK_TYPE_SOCK_STREAM;
  __wasi_size_t Count = 0;
  if (IsIpv6) {
    // Text with a colon is an address or nothing: no resolver is asked.
    Hint.ai_flags = __WASI_AIFLAGS_AI_NUMERICHOST;
  }
  if (auto Res =
          WASI::VINode::getAddrinfo(std::string(Host), "", Hint, Max, InfoPtrs,
                                    AddrPtrs, DataSpans, NameSpans, Count);
      !Res) {
    return WASI::WasiUnexpect(IsIpv6 ? __WASI_ERRNO_INVAL : Res.error());
  }
  std::vector<IpAddress> Addresses;
  for (uint32_t I = 0; I < Count; ++I) {
    const auto &Addr = Addrs[I];
    const auto *Bytes = reinterpret_cast<const uint8_t *>(Data[I].data());
    // sa_data holds the port, then the address (after the IPv6 flow info).
    IpAddress A;
    if (Addr.sa_family == __WASI_ADDRESS_FAMILY_INET4 &&
        Addr.sa_data_len >= 6) {
      A = getAddress(__WASI_ADDRESS_FAMILY_INET4,
                     Span<const uint8_t>(Bytes + 2, 4));
    } else if (Addr.sa_family == __WASI_ADDRESS_FAMILY_INET6 &&
               Addr.sa_data_len >= 22) {
      A = getAddress(__WASI_ADDRESS_FAMILY_INET6,
                     Span<const uint8_t>(Bytes + 6, 16));
    } else {
      continue;
    }
    // An IPv4 address mapped into IPv6 is the IPv4 address.
    if (A.Family == IpAddressFamily::Ipv6 && std::get<0>(A.V6) == 0 &&
        std::get<1>(A.V6) == 0 && std::get<2>(A.V6) == 0 &&
        std::get<3>(A.V6) == 0 && std::get<4>(A.V6) == 0 &&
        std::get<5>(A.V6) == 0xFFFF) {
      A.Family = IpAddressFamily::Ipv4;
      A.V4 = Ipv4Address{static_cast<uint8_t>(std::get<6>(A.V6) >> 8),
                         static_cast<uint8_t>(std::get<6>(A.V6) & 0xFF),
                         static_cast<uint8_t>(std::get<7>(A.V6) >> 8),
                         static_cast<uint8_t>(std::get<7>(A.V6) & 0xFF)};
      A.V6 = Ipv6Address{};
    }
    bool Seen = false;
    for (const auto &Known : Addresses) {
      if (Known.Family == A.Family && Known.V4 == A.V4 && Known.V6 == A.V6) {
        Seen = true;
        break;
      }
    }
    if (!Seen) {
      Addresses.push_back(A);
    }
  }
  return Addresses;
}

Expect<Expected<std::vector<IpAddress>, LookupError>>
ResolveAddresses::body(Runtime::Component::CallingFrame &, std::string Name) {
  if (Policy && !Policy->allowsName(Name)) {
    return Expected<std::vector<IpAddress>, LookupError>(
        Unexpected<LookupError>(LookupError::AccessDenied));
  }
  auto Result = resolveHostname(Name);
  if (!Result) {
    return Expected<std::vector<IpAddress>, LookupError>(
        Unexpected<LookupError>(getLookupError(Result.error())));
  }
  if (Policy) {
    for (const IpAddress &Addr : *Result) {
      IpSocketAddress Found;
      Found.Family = Addr.Family;
      Found.V4.Address = Addr.V4;
      Found.V6.Address = Addr.V6;
      Policy->learn(Found.raw().bytes());
    }
  }
  return Expected<std::vector<IpAddress>, LookupError>(std::move(*Result));
}

SocketsTypesInstance::SocketsTypesInstance(WasiComponent::NetworkPolicy *Policy)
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
  exportType(
      "ip-address-family",
      Runtime::Component::Wit<IpAddressFamily>::type(Mint).getTypeIndex());
  exportType("ipv4-address",
             Runtime::Component::Wit<Ipv4Address>::type(Mint).getTypeIndex());
  exportType("ipv6-address",
             Runtime::Component::Wit<Ipv6Address>::type(Mint).getTypeIndex());
  exportType("ip-address",
             Runtime::Component::Wit<IpAddress>::type(Mint).getTypeIndex());
  exportType(
      "ipv4-socket-address",
      Runtime::Component::Wit<Ipv4SocketAddress>::type(Mint).getTypeIndex());
  exportType(
      "ipv6-socket-address",
      Runtime::Component::Wit<Ipv6SocketAddress>::type(Mint).getTypeIndex());
  exportType(
      "ip-socket-address",
      Runtime::Component::Wit<IpSocketAddress>::type(Mint).getTypeIndex());

  auto &Tcp = TcpSockets;
  addHostFunc("[static]tcp-socket.create",
              std::make_unique<TcpCreate>(Tcp, Policy));
  addHostFunc("[method]tcp-socket.bind", std::make_unique<TcpBind>(Tcp));
  addHostFunc("[method]tcp-socket.connect",
              std::make_unique<TcpConnect>(Tcp, Policy));
  addHostFunc("[method]tcp-socket.listen",
              std::make_unique<TcpListen>(Tcp, Policy));
  addHostFunc("[method]tcp-socket.send", std::make_unique<TcpSend>(Tcp));
  addHostFunc("[method]tcp-socket.receive", std::make_unique<TcpReceive>(Tcp));
  addHostFunc("[method]tcp-socket.get-local-address",
              std::make_unique<TcpGetAddress>(Tcp, false));
  addHostFunc("[method]tcp-socket.get-remote-address",
              std::make_unique<TcpGetAddress>(Tcp, true));
  addHostFunc("[method]tcp-socket.get-is-listening",
              std::make_unique<TcpGetIsListening>(Tcp));
  addHostFunc("[method]tcp-socket.get-address-family",
              std::make_unique<TcpGetAddressFamily>(Tcp));
  addHostFunc("[method]tcp-socket.set-listen-backlog-size",
              std::make_unique<TcpSetListenBacklogSize>(Tcp));
  addHostFunc(
      "[method]tcp-socket.get-keep-alive-enabled",
      std::make_unique<TcpGetBoolOption>(Tcp, SocketOption::KeepAliveEnabled));
  addHostFunc(
      "[method]tcp-socket.set-keep-alive-enabled",
      std::make_unique<TcpSetBoolOption>(Tcp, SocketOption::KeepAliveEnabled));
  addHostFunc(
      "[method]tcp-socket.get-keep-alive-idle-time",
      std::make_unique<TcpGetU64Option>(Tcp, SocketOption::KeepAliveIdleTime));
  addHostFunc(
      "[method]tcp-socket.set-keep-alive-idle-time",
      std::make_unique<TcpSetU64Option>(Tcp, SocketOption::KeepAliveIdleTime));
  addHostFunc(
      "[method]tcp-socket.get-keep-alive-interval",
      std::make_unique<TcpGetU64Option>(Tcp, SocketOption::KeepAliveInterval));
  addHostFunc(
      "[method]tcp-socket.set-keep-alive-interval",
      std::make_unique<TcpSetU64Option>(Tcp, SocketOption::KeepAliveInterval));
  addHostFunc(
      "[method]tcp-socket.get-keep-alive-count",
      std::make_unique<TcpGetU32Option>(Tcp, SocketOption::KeepAliveCount));
  addHostFunc(
      "[method]tcp-socket.set-keep-alive-count",
      std::make_unique<TcpSetU32Option>(Tcp, SocketOption::KeepAliveCount));
  addHostFunc("[method]tcp-socket.get-hop-limit",
              std::make_unique<TcpGetU8Option>(Tcp, SocketOption::HopLimit));
  addHostFunc("[method]tcp-socket.set-hop-limit",
              std::make_unique<TcpSetU8Option>(Tcp, SocketOption::HopLimit));
  addHostFunc(
      "[method]tcp-socket.get-receive-buffer-size",
      std::make_unique<TcpGetU64Option>(Tcp, SocketOption::ReceiveBufferSize));
  addHostFunc(
      "[method]tcp-socket.set-receive-buffer-size",
      std::make_unique<TcpSetU64Option>(Tcp, SocketOption::ReceiveBufferSize));
  addHostFunc(
      "[method]tcp-socket.get-send-buffer-size",
      std::make_unique<TcpGetU64Option>(Tcp, SocketOption::SendBufferSize));
  addHostFunc(
      "[method]tcp-socket.set-send-buffer-size",
      std::make_unique<TcpSetU64Option>(Tcp, SocketOption::SendBufferSize));

  auto &Udp = UdpSockets;
  addHostFunc("[static]udp-socket.create",
              std::make_unique<UdpCreate>(Udp, Policy));
  addHostFunc("[method]udp-socket.bind", std::make_unique<UdpBind>(Udp));
  addHostFunc("[method]udp-socket.connect",
              std::make_unique<UdpConnect>(Udp, Policy));
  addHostFunc("[method]udp-socket.disconnect",
              std::make_unique<UdpDisconnect>(Udp));
  addHostFunc("[method]udp-socket.send",
              std::make_unique<UdpSend>(Udp, Policy));
  addHostFunc("[method]udp-socket.receive",
              std::make_unique<UdpReceive>(Udp, Policy));
  addHostFunc("[method]udp-socket.get-local-address",
              std::make_unique<UdpGetAddress>(Udp, false));
  addHostFunc("[method]udp-socket.get-remote-address",
              std::make_unique<UdpGetAddress>(Udp, true));
  addHostFunc("[method]udp-socket.get-address-family",
              std::make_unique<UdpGetAddressFamily>(Udp));
  addHostFunc("[method]udp-socket.get-unicast-hop-limit",
              std::make_unique<UdpGetU8Option>(Udp, SocketOption::HopLimit));
  addHostFunc("[method]udp-socket.set-unicast-hop-limit",
              std::make_unique<UdpSetU8Option>(Udp, SocketOption::HopLimit));
  addHostFunc(
      "[method]udp-socket.get-receive-buffer-size",
      std::make_unique<UdpGetU64Option>(Udp, SocketOption::ReceiveBufferSize));
  addHostFunc(
      "[method]udp-socket.set-receive-buffer-size",
      std::make_unique<UdpSetU64Option>(Udp, SocketOption::ReceiveBufferSize));
  addHostFunc(
      "[method]udp-socket.get-send-buffer-size",
      std::make_unique<UdpGetU64Option>(Udp, SocketOption::SendBufferSize));
  addHostFunc(
      "[method]udp-socket.set-send-buffer-size",
      std::make_unique<UdpSetU64Option>(Udp, SocketOption::SendBufferSize));
}

IpNameLookupInstance::IpNameLookupInstance(WasiComponent::NetworkPolicy *Policy)
    : ComponentInstance("wasi:sockets/ip-name-lookup@0.3.3") {
  const auto Mint = getTypeMinter();
  exportType("ip-address",
             Runtime::Component::Wit<IpAddress>::type(Mint).getTypeIndex());
  exportType("error-code",
             Runtime::Component::Wit<LookupError>::type(Mint).getTypeIndex());
  addHostFunc("resolve-addresses", std::make_unique<ResolveAddresses>(Policy));
}

std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>>
newSocketsInstances(WasiComponent::NetworkPolicy *Policy) {
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Out;
  Out.push_back(std::make_unique<SocketsTypesInstance>(Policy));
  Out.push_back(std::make_unique<IpNameLookupInstance>(Policy));
  return Out;
}

} // namespace WasiP3
} // namespace Host
} // namespace WasmEdge
