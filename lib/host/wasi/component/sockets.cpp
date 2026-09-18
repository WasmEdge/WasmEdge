// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "host/wasi/component/sockets.h"

#include "common/defines.h"
#include "host/wasi/component/node.h"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstring>
#include <string_view>

#if !WASMEDGE_OS_WINDOWS
#include <cerrno>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#endif

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

namespace {

__wasi_address_family_t getWasiFamily(IpAddressFamily Family) noexcept {
  return Family == IpAddressFamily::Ipv4 ? __WASI_ADDRESS_FAMILY_INET4
                                         : __WASI_ADDRESS_FAMILY_INET6;
}

// The host of Address in network byte order, written to Bytes.
Span<const uint8_t> getHostBytes(const IpSocketAddress &Address,
                                 std::array<uint8_t, 16> &Bytes) noexcept {
  if (Address.Family == IpAddressFamily::Ipv4) {
    std::copy(Address.V4.Address.begin(), Address.V4.Address.end(),
              Bytes.begin());
    return Span<const uint8_t>(Bytes.data(), 4);
  }
  for (size_t I = 0; I < 8; ++I) {
    Bytes[2 * I] = static_cast<uint8_t>(Address.V6.Address[I] >> 8);
    Bytes[2 * I + 1] = static_cast<uint8_t>(Address.V6.Address[I] & 0xFF);
  }
  return Bytes;
}

IpAddress getAddress(__wasi_address_family_t Family,
                     Span<const uint8_t> Bytes) noexcept {
  IpAddress Address;
  if (Family == __WASI_ADDRESS_FAMILY_INET6 && Bytes.size() >= 16) {
    Address.Family = IpAddressFamily::Ipv6;
    for (size_t I = 0; I < 8; ++I) {
      Address.V6[I] =
          static_cast<uint16_t>((Bytes[2 * I] << 8) | Bytes[2 * I + 1]);
    }
    return Address;
  }
  if (Bytes.size() >= 4) {
    std::copy_n(Bytes.begin(), 4, Address.V4.begin());
  }
  return Address;
}

IpSocketAddress getSocketAddress(__wasi_address_family_t Family,
                                 Span<const uint8_t> Bytes,
                                 uint16_t Port) noexcept {
  const IpAddress Named = getAddress(Family, Bytes);
  IpSocketAddress Address;
  Address.Family = Named.Family;
  if (Named.Family == IpAddressFamily::Ipv4) {
    Address.V4 = Ipv4SocketAddress{Port, Named.V4};
  } else {
    Address.V6 = Ipv6SocketAddress{Port, 0, Named.V6, 0};
  }
  return Address;
}

} // namespace

bool IpSocketAddress::isUnspecified() const noexcept {
  if (Family == IpAddressFamily::Ipv4) {
    return V4.Address == std::array<uint8_t, 4>{};
  }
  return V6.Address == std::array<uint16_t, 8>{};
}

bool IpSocketAddress::isUnicast() const noexcept {
  if (Family == IpAddressFamily::Ipv4) {
    return (V4.Address[0] & 0xF0) != 0xE0 &&
           V4.Address != std::array<uint8_t, 4>{255, 255, 255, 255};
  }
  return (V6.Address[0] & 0xFF00) != 0xFF00;
}

bool IpSocketAddress::isValidForFamily(
    IpAddressFamily SocketFamily) const noexcept {
  if (Family != SocketFamily) {
    return false;
  }
  if (Family == IpAddressFamily::Ipv4 ||
      std::any_of(V6.Address.begin(), V6.Address.begin() + 5,
                  [](uint16_t Segment) { return Segment != 0; })) {
    return true;
  }
  // The mapped form, and the compatible one apart from `::` and `::1`.
  if (V6.Address[5] == 0xFFFF) {
    return false;
  }
  return V6.Address[5] != 0 || (V6.Address[6] == 0 && V6.Address[7] <= 1);
}

bool IpSocketAddress::isValidRemote() const noexcept {
  return !isUnspecified() && getPort() != 0;
}

bool IpSocketAddress::isSameAddress(
    const IpSocketAddress &Other) const noexcept {
  if (Family != Other.Family || getPort() != Other.getPort()) {
    return false;
  }
  return Family == IpAddressFamily::Ipv4 ? V4.Address == Other.V4.Address
                                         : V6.Address == Other.V6.Address;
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

WASI::WasiExpect<void> sockBind(WASI::VINode &Node,
                                const IpSocketAddress &Local) noexcept {
  std::array<uint8_t, 16> Bytes{};
  return Node.sockBind(getWasiFamily(Local.Family), getHostBytes(Local, Bytes),
                       Local.getPort());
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
  return sockBind(Node, Local);
}

WASI::WasiExpect<void> sockConnect(WASI::VINode &Node,
                                   const IpSocketAddress &Remote) noexcept {
  std::array<uint8_t, 16> Bytes{};
  return Node.sockConnect(getWasiFamily(Remote.Family),
                          getHostBytes(Remote, Bytes), Remote.getPort());
}

Expect<WASI::WasiExpect<void>>
sockConnect(Runtime::Component::CallingFrame &Frame, WASI::VINode &Node,
            const IpSocketAddress &Remote,
            std::optional<std::chrono::steady_clock::time_point> Until,
            const std::function<bool()> &Stop) noexcept {
  auto Res = sockConnect(Node, Remote);
  if (Res || !isPending(Res.error())) {
    return Expect<WASI::WasiExpect<void>>(std::in_place, Res);
  }
  while (true) {
    EXPECTED_TRY(waitReady(Frame, Node, true, Until, Stop));
    if (Frame.isCancelled() || (Stop && Stop())) {
      return Expect<WASI::WasiExpect<void>>(
          std::in_place,
          WASI::WasiExpect<void>(WASI::WasiUnexpect(__WASI_ERRNO_CANCELED)));
    }
    if (!Until || isReady(Node, true)) {
      break;
    }
    if (std::chrono::steady_clock::now() >= *Until) {
      return Expect<WASI::WasiExpect<void>>(
          std::in_place,
          WASI::WasiExpect<void>(WASI::WasiUnexpect(__WASI_ERRNO_TIMEDOUT)));
    }
  }
  return Expect<WASI::WasiExpect<void>>(std::in_place, getConnectResult(Node));
}

WASI::WasiExpect<void> getConnectResult(WASI::VINode &Node) noexcept {
  int32_t Error = 0;
  Span<uint8_t> Flag(reinterpret_cast<uint8_t *>(&Error), sizeof(Error));
  EXPECTED_TRY(Node.sockGetOpt(__WASI_SOCK_OPT_LEVEL_SOL_SOCKET,
                               __WASI_SOCK_OPT_SO_ERROR, Flag));
  if (Error != 0) {
    return WASI::WasiUnexpect(static_cast<__wasi_errno_t>(Error));
  }
  return {};
}

Expect<WASI::WasiExpect<__wasi_size_t>>
sockRecv(Runtime::Component::CallingFrame &Frame, WASI::VINode &Node,
         Span<uint8_t> Buffer,
         std::optional<std::chrono::steady_clock::time_point> Until,
         const std::function<bool()> &Stop) noexcept {
  while (true) {
    std::array<Span<uint8_t>, 1> IOVs{Buffer};
    __wasi_size_t Count = 0;
    __wasi_roflags_t RoFlags = static_cast<__wasi_roflags_t>(0);
    auto Res =
        Node.sockRecv(IOVs, static_cast<__wasi_riflags_t>(0), Count, RoFlags);
    if (Res) {
      return Expect<WASI::WasiExpect<__wasi_size_t>>(
          std::in_place, WASI::WasiExpect<__wasi_size_t>(Count));
    }
    if (!isPending(Res.error())) {
      return Expect<WASI::WasiExpect<__wasi_size_t>>(
          std::in_place,
          WASI::WasiExpect<__wasi_size_t>(WASI::WasiUnexpect(Res.error())));
    }
    if (Until && std::chrono::steady_clock::now() >= *Until) {
      return Expect<WASI::WasiExpect<__wasi_size_t>>(
          std::in_place, WASI::WasiExpect<__wasi_size_t>(
                             WASI::WasiUnexpect(__WASI_ERRNO_TIMEDOUT)));
    }
    EXPECTED_TRY(waitReady(Frame, Node, false, Until, Stop));
    if (Frame.isCancelled() || (Stop && Stop())) {
      return Expect<WASI::WasiExpect<__wasi_size_t>>(
          std::in_place, WASI::WasiExpect<__wasi_size_t>(
                             WASI::WasiUnexpect(__WASI_ERRNO_CANCELED)));
    }
  }
}

Expect<WASI::WasiExpect<void>> sockSend(Runtime::Component::CallingFrame &Frame,
                                        WASI::VINode &Node,
                                        Span<const uint8_t> Data) noexcept {
  while (!Data.empty()) {
    std::array<Span<const uint8_t>, 1> IOVs{Data};
    __wasi_size_t Sent = 0;
    auto Res = Node.sockSend(IOVs, static_cast<__wasi_siflags_t>(0), Sent);
    if (!Res) {
      if (!isPending(Res.error())) {
        return Expect<WASI::WasiExpect<void>>(
            std::in_place,
            WASI::WasiExpect<void>(WASI::WasiUnexpect(Res.error())));
      }
      EXPECTED_TRY(waitReady(Frame, Node, true));
      if (Frame.isCancelled()) {
        return Expect<WASI::WasiExpect<void>>(
            std::in_place,
            WASI::WasiExpect<void>(WASI::WasiUnexpect(__WASI_ERRNO_CANCELED)));
      }
      continue;
    }
    if (Sent == 0) {
      return Expect<WASI::WasiExpect<void>>(
          std::in_place,
          WASI::WasiExpect<void>(WASI::WasiUnexpect(__WASI_ERRNO_PIPE)));
    }
    Data = Data.subspan(Sent);
  }
  return Expect<WASI::WasiExpect<void>>(std::in_place,
                                        WASI::WasiExpect<void>{});
}

Expect<WASI::WasiExpect<std::shared_ptr<WASI::VINode>>>
sockAccept(Runtime::Component::CallingFrame &Frame, WASI::VINode &Node,
           const std::function<bool()> &Stop) noexcept {
  while (true) {
    auto Res = Node.sockAccept(__WASI_FDFLAGS_NONBLOCK);
    if (Res || !isPending(Res.error())) {
      return Expect<WASI::WasiExpect<std::shared_ptr<WASI::VINode>>>(
          std::in_place, Res);
    }
    EXPECTED_TRY(waitReady(Frame, Node, false, std::nullopt, Stop));
    if (Frame.isCancelled() || (Stop && Stop())) {
      return Expect<WASI::WasiExpect<std::shared_ptr<WASI::VINode>>>(
          std::in_place, WASI::WasiExpect<std::shared_ptr<WASI::VINode>>(
                             WASI::WasiUnexpect(__WASI_ERRNO_CANCELED)));
    }
  }
}

WASI::WasiExpect<void> sockSendTo(WASI::VINode &Node, Span<const uint8_t> Data,
                                  const IpSocketAddress &Remote) noexcept {
  std::array<Span<const uint8_t>, 1> IOVs{Data};
  std::array<uint8_t, 16> Bytes{};
  __wasi_size_t Sent = 0;
  return Node.sockSendTo(IOVs, static_cast<__wasi_siflags_t>(0),
                         getWasiFamily(Remote.Family),
                         getHostBytes(Remote, Bytes), Remote.getPort(), Sent);
}

WASI::WasiExpect<__wasi_size_t> sockRecvFrom(WASI::VINode &Node,
                                             Span<uint8_t> Buffer,
                                             IpSocketAddress &From) noexcept {
  std::array<Span<uint8_t>, 1> IOVs{Buffer};
  __wasi_size_t Count = 0;
  __wasi_roflags_t RoFlags = static_cast<__wasi_roflags_t>(0);
  __wasi_address_family_t Family = __WASI_ADDRESS_FAMILY_UNSPEC;
  std::array<uint8_t, 16> Bytes{};
  uint16_t Port = 0;
  EXPECTED_TRY(Node.sockRecvFrom(IOVs, static_cast<__wasi_riflags_t>(0),
                                 &Family, Bytes, &Port, Count, RoFlags));
  // The preview-1 receive hands the port of the sender back as wire bytes.
  std::array<uint8_t, 2> Wire{};
  std::memcpy(Wire.data(), &Port, Wire.size());
  From = getSocketAddress(Family, Bytes,
                          static_cast<uint16_t>((Wire[0] << 8) | Wire[1]));
  return Count;
}

WASI::WasiExpect<IpSocketAddress> getNodeAddress(WASI::VINode &Node,
                                                 bool IsRemote) noexcept {
  __wasi_address_family_t Family = __WASI_ADDRESS_FAMILY_UNSPEC;
  std::array<uint8_t, 16> Bytes{};
  uint16_t Port = 0;
  EXPECTED_TRY(IsRemote ? Node.sockGetPeerAddr(&Family, Bytes, &Port)
                        : Node.sockGetLocalAddr(&Family, Bytes, &Port));
  if (Family == __WASI_ADDRESS_FAMILY_UNSPEC) {
    return WASI::WasiUnexpect(__WASI_ERRNO_NOTCONN);
  }
  return getSocketAddress(Family, Bytes, Port);
}

WASI::WasiExpect<std::optional<IpSocketAddress>>
getRouteAddress(WASI::VINode &Node, const IpSocketAddress &Remote) noexcept {
  EXPECTED_TRY(auto Bound, getNodeAddress(Node, false));
  if (!Bound.isUnspecified()) {
    return std::nullopt;
  }
  // A socket of the system that names the peer tells where the route starts.
  EXPECTED_TRY(auto Probe,
               newSocket(Remote.Family, __WASI_SOCK_TYPE_SOCK_DGRAM));
  EXPECTED_TRY(sockConnect(*Probe, Remote));
  EXPECTED_TRY(auto Route, getNodeAddress(*Probe, false));
  Route.V4.Port = Bound.V4.Port;
  Route.V6.Port = Bound.V6.Port;
  return Route;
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
#if WASMEDGE_OS_LINUX
    // Linux keeps twice the size that was set, and reports that.
    if (Option != SocketOption::KeepAliveEnabled) {
      Value /= 2;
    }
#endif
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
    return WASI::WasiUnexpect(errno == ENOPROTOOPT || errno == EOPNOTSUPP
                                  ? __WASI_ERRNO_NOTSUP
                                  : __WASI_ERRNO_INVAL);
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
  if (Value == 0 && Option != SocketOption::KeepAliveEnabled) {
    return WASI::WasiUnexpect(__WASI_ERRNO_INVAL);
  }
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
    // The kernel takes whole seconds, at most 32767; less than one is one.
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
    return WASI::WasiUnexpect(errno == ENOPROTOOPT || errno == EOPNOTSUPP
                                  ? __WASI_ERRNO_NOTSUP
                                  : __WASI_ERRNO_INVAL);
  }
  return {};
#endif
}

WASI::WasiExpect<std::vector<IpAddress>>
getHostAddresses(const std::string &Name) noexcept {
  // A name is an address or the labels of a domain: no space, control or URL
  // part, and a colon only in an IPv6 address, which may come in brackets.
  std::string_view HostName = Name;
  const bool IsBracketed =
      HostName.size() >= 2 && HostName.front() == '[' && HostName.back() == ']';
  if (IsBracketed) {
    HostName = HostName.substr(1, HostName.size() - 2);
  }
  const bool IsIpv6 =
      IsBracketed || HostName.find(':') != std::string_view::npos;
  const std::string_view Last = HostName.substr(HostName.rfind('.') + 1);
  const bool IsNumeric =
      IsIpv6 ||
      (!Last.empty() && std::all_of(Last.begin(), Last.end(), [](char Char) {
        return Char >= '0' && Char <= '9';
      }));
  if (HostName.empty() || HostName.size() > 253) {
    return WASI::WasiUnexpect(__WASI_ERRNO_INVAL);
  }
  for (char Char : HostName) {
    const auto Code = static_cast<unsigned char>(Char);
    if (Code <= 0x20 || Code == 0x7F ||
        (IsIpv6 ? !std::isxdigit(Code) && Char != ':' && Char != '.'
                : std::strchr("#%/<>?@[\\]^|", Char) != nullptr)) {
      return WASI::WasiUnexpect(__WASI_ERRNO_INVAL);
    }
  }
  // The preview-1 resolver fills caller-owned records.
  constexpr uint32_t Max = 16;
  std::array<__wasi_addrinfo_t, Max> AddrInfos{};
  std::array<__wasi_sockaddr_t, Max> SockAddrs{};
  std::array<std::array<char, 32>, Max> Data{};
  std::array<std::array<char, 256>, Max> Names{};
  std::array<__wasi_addrinfo_t *, Max> AddrInfoPtrs;
  std::array<__wasi_sockaddr_t *, Max> SockAddrPtrs;
  std::array<Span<char>, Max> DataSpans;
  std::array<Span<char>, Max> NameSpans;
  for (uint32_t I = 0; I < Max; ++I) {
    AddrInfoPtrs[I] = &AddrInfos[I];
    SockAddrPtrs[I] = &SockAddrs[I];
    DataSpans[I] = Data[I];
    NameSpans[I] = Names[I];
  }
  __wasi_addrinfo_t Hint;
  std::memset(&Hint, 0, sizeof(Hint));
  Hint.ai_family = __WASI_ADDRESS_FAMILY_UNSPEC;
  // Only the addresses matter: one socket type keeps the duplicates out.
  Hint.ai_socktype = __WASI_SOCK_TYPE_SOCK_STREAM;
  __wasi_size_t Count = 0;
  if (IsNumeric) {
    // Text with a colon, or that ends in a number, is an address or nothing.
    Hint.ai_flags = __WASI_AIFLAGS_AI_NUMERICHOST;
  }
  if (auto Res = WASI::VINode::getAddrinfo(std::string(HostName), "", Hint, Max,
                                           AddrInfoPtrs, SockAddrPtrs,
                                           DataSpans, NameSpans, Count);
      !Res) {
    return WASI::WasiUnexpect(IsNumeric ? __WASI_ERRNO_INVAL : Res.error());
  }
  std::vector<IpAddress> Addresses;
  for (uint32_t I = 0; I < Count; ++I) {
    const auto &SockAddr = SockAddrs[I];
    const auto *Bytes = reinterpret_cast<const uint8_t *>(Data[I].data());
    // sa_data holds the port, then the address (after the IPv6 flow info).
    IpAddress Address;
    if (SockAddr.sa_family == __WASI_ADDRESS_FAMILY_INET4 &&
        SockAddr.sa_data_len >= 6) {
      Address = getAddress(__WASI_ADDRESS_FAMILY_INET4,
                           Span<const uint8_t>(Bytes + 2, 4));
    } else if (SockAddr.sa_family == __WASI_ADDRESS_FAMILY_INET6 &&
               SockAddr.sa_data_len >= 22) {
      Address = getAddress(__WASI_ADDRESS_FAMILY_INET6,
                           Span<const uint8_t>(Bytes + 6, 16));
    } else {
      continue;
    }
    // An IPv4 address mapped into IPv6 is the IPv4 address.
    if (Address.Family == IpAddressFamily::Ipv6 &&
        std::all_of(Address.V6.begin(), Address.V6.begin() + 5,
                    [](uint16_t Segment) { return Segment == 0; }) &&
        Address.V6[5] == 0xFFFF) {
      Address.Family = IpAddressFamily::Ipv4;
      Address.V4 = {static_cast<uint8_t>(Address.V6[6] >> 8),
                    static_cast<uint8_t>(Address.V6[6] & 0xFF),
                    static_cast<uint8_t>(Address.V6[7] >> 8),
                    static_cast<uint8_t>(Address.V6[7] & 0xFF)};
      Address.V6 = {};
    }
    const bool IsKnown = std::any_of(
        Addresses.begin(), Addresses.end(), [&Address](const IpAddress &Known) {
          return Known.Family == Address.Family && Known.V4 == Address.V4 &&
                 Known.V6 == Address.V6;
        });
    if (!IsKnown) {
      Addresses.push_back(Address);
    }
  }
  return Addresses;
}

} // namespace WasiComponent
} // namespace Host
} // namespace WasmEdge
