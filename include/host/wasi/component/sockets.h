// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/host/wasi/component/sockets.h - wasi:sockets shared ------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains what the `wasi:sockets` hosts of 0.2 and 0.3 share: the
/// address types and the socket calls over the preview-1 layer.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/component_valtype.h"
#include "common/component_variant.h"
#include "common/errcode.h"
#include "common/span.h"
#include "host/wasi/error.h"
#include "host/wasi/vinode.h"
#include "runtime/component/callingframe.h"
#include "runtime/component/wit.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace WasmEdge {
namespace Host {
namespace WasiComponent {

/// `ip-address-family`
enum class IpAddressFamily : uint32_t { Ipv4, Ipv6 };

/// `ip-address`: an `ipv4-address` or an `ipv6-address`.
struct IpAddress {
  IpAddressFamily Family = IpAddressFamily::Ipv4;
  std::array<uint8_t, 4> V4{};
  std::array<uint16_t, 8> V6{};
};

/// `ipv4-socket-address`
struct Ipv4SocketAddress {
  uint16_t Port = 0;
  std::array<uint8_t, 4> Address{};
};

/// `ipv6-socket-address`
struct Ipv6SocketAddress {
  uint16_t Port = 0;
  uint32_t FlowInfo = 0;
  std::array<uint16_t, 8> Address{};
  uint32_t ScopeId = 0;
};

/// `ip-socket-address`: one of the two families.
struct IpSocketAddress {
  IpAddressFamily Family = IpAddressFamily::Ipv4;
  Ipv4SocketAddress V4;
  Ipv6SocketAddress V6;

  /// The port of the address.
  uint16_t getPort() const noexcept {
    return Family == IpAddressFamily::Ipv4 ? V4.Port : V6.Port;
  }
  /// True for `0.0.0.0` and `::`.
  bool isUnspecified() const noexcept;
  /// True for the address of one host: no multicast one, nor the broadcast.
  bool isUnicast() const noexcept;
  /// True for an address of the family SocketFamily that embeds no IPv4 one.
  bool isValidForFamily(IpAddressFamily SocketFamily) const noexcept;
  /// True for an address a peer can have: a host and a port.
  bool isValidRemote() const noexcept;
  /// True when Other names the same family, host and port.
  bool isSameAddress(const IpSocketAddress &Other) const noexcept;
};

/// The socket options the get and set functions pair up on.
enum class SocketOption {
  KeepAliveEnabled,
  KeepAliveIdleTime,
  KeepAliveInterval,
  KeepAliveCount,
  HopLimit,
  ReceiveBufferSize,
  SendBufferSize,
};

/// A new non-blocking socket; one of IPv6 takes no IPv4 traffic.
WASI::WasiExpect<std::shared_ptr<WASI::VINode>>
newSocket(IpAddressFamily Family, __wasi_sock_type_t Type) noexcept;

/// Bind the socket Node to Local.
WASI::WasiExpect<void> sockBind(WASI::VINode &Node,
                                const IpSocketAddress &Local) noexcept;

/// Bind the TCP socket Node to Local, also while old connections linger on it.
WASI::WasiExpect<void> bindTcp(WASI::VINode &Node,
                               const IpSocketAddress &Local) noexcept;

/// Start to connect the non-blocking socket Node to Remote.
WASI::WasiExpect<void> sockConnect(WASI::VINode &Node,
                                   const IpSocketAddress &Remote) noexcept;

/// Connect the non-blocking socket Node to Remote, parking until it completes;
/// the errno is TIMEDOUT once Until passes, CANCELED once Stop() holds.
Expect<WASI::WasiExpect<void>> sockConnect(
    Runtime::Component::CallingFrame &Frame, WASI::VINode &Node,
    const IpSocketAddress &Remote,
    std::optional<std::chrono::steady_clock::time_point> Until = std::nullopt,
    const std::function<bool()> &Stop = nullptr) noexcept;

/// The outcome of a connect of Node that ended: the socket is writable.
WASI::WasiExpect<void> getConnectResult(WASI::VINode &Node) noexcept;

/// Receive into Buffer from the non-blocking socket Node, parking for data;
/// the errno is TIMEDOUT once Until passes, CANCELED once Stop() holds.
Expect<WASI::WasiExpect<__wasi_size_t>> sockRecv(
    Runtime::Component::CallingFrame &Frame, WASI::VINode &Node,
    Span<uint8_t> Buffer,
    std::optional<std::chrono::steady_clock::time_point> Until = std::nullopt,
    const std::function<bool()> &Stop = nullptr) noexcept;

/// Send all of Data through the non-blocking socket Node.
Expect<WASI::WasiExpect<void>> sockSend(Runtime::Component::CallingFrame &Frame,
                                        WASI::VINode &Node,
                                        Span<const uint8_t> Data) noexcept;

/// Accept a non-blocking connection on the listening socket Node, parking
/// for one; the errno is CANCELED once Stop() holds.
Expect<WASI::WasiExpect<std::shared_ptr<WASI::VINode>>>
sockAccept(Runtime::Component::CallingFrame &Frame, WASI::VINode &Node,
           const std::function<bool()> &Stop = nullptr) noexcept;

/// Send the datagram Data through the socket Node to Remote.
WASI::WasiExpect<void> sockSendTo(WASI::VINode &Node, Span<const uint8_t> Data,
                                  const IpSocketAddress &Remote) noexcept;

/// Receive one datagram of Node into Buffer: its size, and its sender in From.
WASI::WasiExpect<__wasi_size_t> sockRecvFrom(WASI::VINode &Node,
                                             Span<uint8_t> Buffer,
                                             IpSocketAddress &From) noexcept;

/// The local address of the socket Node, or the one of its peer.
WASI::WasiExpect<IpSocketAddress> getNodeAddress(WASI::VINode &Node,
                                                 bool IsRemote) noexcept;

/// Where the datagram socket Node is for the peer Remote: none when it has an
/// address of its own, else the one the system routes to that peer from.
WASI::WasiExpect<std::optional<IpSocketAddress>>
getRouteAddress(WASI::VINode &Node, const IpSocketAddress &Remote) noexcept;

/// The value of Option of the socket Node.
WASI::WasiExpect<uint64_t> getOption(WASI::VINode &Node, IpAddressFamily Family,
                                     SocketOption Option) noexcept;

/// Set Option of the socket Node to Value; only KeepAliveEnabled takes 0.
WASI::WasiExpect<void> setOption(WASI::VINode &Node, IpAddressFamily Family,
                                 SocketOption Option, uint64_t Value) noexcept;

/// The addresses the name Name stands for, by the preview-1 resolver.
WASI::WasiExpect<std::vector<IpAddress>>
getHostAddresses(const std::string &Name) noexcept;

} // namespace WasiComponent
} // namespace Host

namespace Runtime {
namespace Component {

/// tuple<T, ..., T> of N elements
template <typename T, std::size_t N> struct Wit<std::array<T, N>> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    AST::Component::TupleTy Tuple;
    Tuple.Types.assign(N, Wit<T>::type(Mint));
    AST::Component::DefValType DefValTy;
    DefValTy.setTuple(std::move(Tuple));
    return Mint.defValType(std::move(DefValTy));
  }
  static std::array<T, N> from(const ComponentValVariant &Val) {
    const auto &Tuple = getComponentVal<TupleVal>(Val);
    std::array<T, N> Elems;
    for (std::size_t I = 0; I < N; ++I) {
      Elems[I] = Wit<T>::from(Tuple.Values[I]);
    }
    return Elems;
  }
  static ComponentValVariant into(std::array<T, N> &&Elems) noexcept {
    TupleVal Tuple;
    Tuple.Values.reserve(N);
    for (auto &Elem : Elems) {
      Tuple.Values.push_back(Wit<T>::into(std::move(Elem)));
    }
    return makeComponentVal(std::move(Tuple));
  }
};

template <>
struct Wit<Host::WasiComponent::IpAddressFamily>
    : WitEnum<Host::WasiComponent::IpAddressFamily> {
  static constexpr const char *Labels[] = {"ipv4", "ipv6"};
};

template <> struct Wit<Host::WasiComponent::IpAddress> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitVariant::type(
        Mint, {{"ipv4", Wit<std::array<uint8_t, 4>>::type(Mint)},
               {"ipv6", Wit<std::array<uint16_t, 8>>::type(Mint)}});
  }
  static Host::WasiComponent::IpAddress from(const ComponentValVariant &Val) {
    const auto &Value = WitVariant::value(Val);
    Host::WasiComponent::IpAddress Address;
    Address.Family =
        static_cast<Host::WasiComponent::IpAddressFamily>(Value.Case);
    if (Address.Family == Host::WasiComponent::IpAddressFamily::Ipv4) {
      Address.V4 = Wit<std::array<uint8_t, 4>>::from(*Value.Payload);
    } else {
      Address.V6 = Wit<std::array<uint16_t, 8>>::from(*Value.Payload);
    }
    return Address;
  }
  static ComponentValVariant
  into(Host::WasiComponent::IpAddress &&Address) noexcept {
    if (Address.Family == Host::WasiComponent::IpAddressFamily::Ipv4) {
      return WitVariant::into(
          0, Wit<std::array<uint8_t, 4>>::into(std::move(Address.V4)));
    }
    return WitVariant::into(
        1, Wit<std::array<uint16_t, 8>>::into(std::move(Address.V6)));
  }
};

template <> struct Wit<Host::WasiComponent::Ipv4SocketAddress> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitRecord::type(
        Mint, {{"port", Wit<uint16_t>::type(Mint)},
               {"address", Wit<std::array<uint8_t, 4>>::type(Mint)}});
  }
  static Host::WasiComponent::Ipv4SocketAddress
  from(const ComponentValVariant &Val) {
    auto Fields = WitRecord::fields(Val);
    return {Wit<uint16_t>::from(Fields[0]),
            Wit<std::array<uint8_t, 4>>::from(Fields[1])};
  }
  static ComponentValVariant
  into(Host::WasiComponent::Ipv4SocketAddress &&Address) noexcept {
    return WitRecord::into(
        {Wit<uint16_t>::into(Address.Port),
         Wit<std::array<uint8_t, 4>>::into(std::move(Address.Address))});
  }
};

template <> struct Wit<Host::WasiComponent::Ipv6SocketAddress> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitRecord::type(
        Mint, {{"port", Wit<uint16_t>::type(Mint)},
               {"flow-info", Wit<uint32_t>::type(Mint)},
               {"address", Wit<std::array<uint16_t, 8>>::type(Mint)},
               {"scope-id", Wit<uint32_t>::type(Mint)}});
  }
  static Host::WasiComponent::Ipv6SocketAddress
  from(const ComponentValVariant &Val) {
    auto Fields = WitRecord::fields(Val);
    return {Wit<uint16_t>::from(Fields[0]), Wit<uint32_t>::from(Fields[1]),
            Wit<std::array<uint16_t, 8>>::from(Fields[2]),
            Wit<uint32_t>::from(Fields[3])};
  }
  static ComponentValVariant
  into(Host::WasiComponent::Ipv6SocketAddress &&Address) noexcept {
    return WitRecord::into(
        {Wit<uint16_t>::into(Address.Port),
         Wit<uint32_t>::into(Address.FlowInfo),
         Wit<std::array<uint16_t, 8>>::into(std::move(Address.Address)),
         Wit<uint32_t>::into(Address.ScopeId)});
  }
};

template <> struct Wit<Host::WasiComponent::IpSocketAddress> {
  static ComponentValType type(const TypeMinter &Mint) noexcept {
    return WitVariant::type(
        Mint,
        {{"ipv4", Wit<Host::WasiComponent::Ipv4SocketAddress>::type(Mint)},
         {"ipv6", Wit<Host::WasiComponent::Ipv6SocketAddress>::type(Mint)}});
  }
  static Host::WasiComponent::IpSocketAddress
  from(const ComponentValVariant &Val) {
    const auto &Value = WitVariant::value(Val);
    Host::WasiComponent::IpSocketAddress Address;
    Address.Family =
        static_cast<Host::WasiComponent::IpAddressFamily>(Value.Case);
    if (Address.Family == Host::WasiComponent::IpAddressFamily::Ipv4) {
      Address.V4 =
          Wit<Host::WasiComponent::Ipv4SocketAddress>::from(*Value.Payload);
    } else {
      Address.V6 =
          Wit<Host::WasiComponent::Ipv6SocketAddress>::from(*Value.Payload);
    }
    return Address;
  }
  static ComponentValVariant
  into(Host::WasiComponent::IpSocketAddress &&Address) noexcept {
    if (Address.Family == Host::WasiComponent::IpAddressFamily::Ipv4) {
      return WitVariant::into(0,
                              Wit<Host::WasiComponent::Ipv4SocketAddress>::into(
                                  std::move(Address.V4)));
    }
    return WitVariant::into(1,
                            Wit<Host::WasiComponent::Ipv6SocketAddress>::into(
                                std::move(Address.V6)));
  }
};

} // namespace Component
} // namespace Runtime
} // namespace WasmEdge
