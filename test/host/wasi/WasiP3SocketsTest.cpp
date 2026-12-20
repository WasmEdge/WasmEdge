// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- test/host/wasi/WasiP3SocketsTest.cpp - wasi:sockets@0.3.3 host ----===//

#include "common/component_variant.h"
#include "common/defines.h"
#include "host/wasi/component/network.h"
#include "host/wasi/p3/sockets.h"
#include "hostcall.h"
#include "runtime/component/wit.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace {

using namespace WasmEdge;
using namespace Host::WasiP3;
using HostTest::call;

IpSocketAddress getLoopback(uint16_t Port) {
  IpSocketAddress A;
  A.Family = IpAddressFamily::Ipv4;
  A.V4 = Ipv4SocketAddress{Port, std::make_tuple(127, 0, 0, 1)};
  return A;
}

class WasiP3SocketsTest : public testing::Test {
protected:
  void SetUp() override {
    Insts = newSocketsInstances();
    Types = static_cast<SocketsTypesInstance *>(Insts[0].get());
  }
  ComponentValVariant tcp(uint64_t Rep) {
    return Runtime::Component::Wit<TcpBorrow>::into(TcpBorrow{Rep});
  }
  ComponentValVariant udp(uint64_t Rep) {
    return Runtime::Component::Wit<UdpBorrow>::into(UdpBorrow{Rep});
  }
  uint64_t createTcp() {
    auto Res = call(*Types, "[static]tcp-socket.create",
                    {Runtime::Component::Wit<IpAddressFamily>::into(
                        IpAddressFamily::Ipv4)});
    EXPECT_TRUE(Res);
    auto Sock = Runtime::Component::Wit<
        SockResult<Runtime::Component::Own<TcpSocket>>>::from((*Res)[0]);
    EXPECT_TRUE(Sock);
    return Sock ? Sock->Rep : 0;
  }
  uint64_t createUdp() {
    auto Res = call(*Types, "[static]udp-socket.create",
                    {Runtime::Component::Wit<IpAddressFamily>::into(
                        IpAddressFamily::Ipv4)});
    EXPECT_TRUE(Res);
    auto Sock = Runtime::Component::Wit<
        SockResult<Runtime::Component::Own<UdpSocket>>>::from((*Res)[0]);
    EXPECT_TRUE(Sock);
    return Sock ? Sock->Rep : 0;
  }
  SockStatus status(std::string_view Name,
                    std::vector<ComponentValVariant> Args) {
    auto Res = call(*Types, Name, std::move(Args));
    if (!Res) {
      return Unexpected<SocketError>(SocketError());
    }
    return Runtime::Component::Wit<SockStatus>::from((*Res)[0]);
  }
  SockResult<IpSocketAddress> localAddress(std::string_view Name,
                                           ComponentValVariant Self) {
    auto Res = call(*Types, Name, {std::move(Self)});
    if (!Res) {
      return Unexpected<SocketError>(SocketError());
    }
    return Runtime::Component::Wit<SockResult<IpSocketAddress>>::from(
        (*Res)[0]);
  }

  Host::WasiComponent::NetworkPolicy Policy;
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Insts;
  SocketsTypesInstance *Types = nullptr;
};

TEST_F(WasiP3SocketsTest, InstancesAndTypes) {
  EXPECT_EQ(Insts[0]->getComponentName(), "wasi:sockets/types@0.3.3");
  EXPECT_EQ(Insts[1]->getComponentName(), "wasi:sockets/ip-name-lookup@0.3.3");
  EXPECT_NE(Types->findTypeResource("tcp-socket"), nullptr);
  EXPECT_NE(Types->findTypeResource("udp-socket"), nullptr);
  const auto *Err = Types->findType("error-code");
  ASSERT_NE(Err, nullptr);
  ASSERT_TRUE(Err->getDefValType().isVariantTy());
  EXPECT_EQ(Err->getDefValType().getVariant().Cases.size(), 15u);
  const auto *Addr = Types->findType("ip-socket-address");
  ASSERT_NE(Addr, nullptr);
  ASSERT_TRUE(Addr->getDefValType().isVariantTy());
  auto *Connect = Types->findFunction("[method]tcp-socket.connect");
  ASSERT_NE(Connect, nullptr);
  EXPECT_TRUE(Connect->getFuncType().isAsync());
  auto *Listen = Types->findFunction("[method]tcp-socket.listen");
  ASSERT_NE(Listen, nullptr);
  EXPECT_FALSE(Listen->getFuncType().isAsync());
  auto *Resolve = Insts[1]->findFunction("resolve-addresses");
  ASSERT_NE(Resolve, nullptr);
  EXPECT_TRUE(Resolve->getFuncType().isAsync());
}

TEST_F(WasiP3SocketsTest, TcpBindConnectAndOptions) {
  const uint64_t Listener = createTcp();
  ASSERT_NE(Listener, 0u);
  ASSERT_TRUE(
      status("[method]tcp-socket.bind",
             {tcp(Listener),
              Runtime::Component::Wit<IpSocketAddress>::into(getLoopback(0))}));
  auto Local =
      localAddress("[method]tcp-socket.get-local-address", tcp(Listener));
  ASSERT_TRUE(Local);
  EXPECT_EQ(Local->Family, IpAddressFamily::Ipv4);
  EXPECT_NE(Local->V4.Port, 0u);
  EXPECT_EQ(Local->V4.Address, std::make_tuple(127, 0, 0, 1));
  auto Listening =
      call(*Types, "[method]tcp-socket.get-is-listening", {tcp(Listener)});
  ASSERT_TRUE(Listening);
  EXPECT_FALSE(std::get<bool>((*Listening)[0]));
  auto Family =
      call(*Types, "[method]tcp-socket.get-address-family", {tcp(Listener)});
  ASSERT_TRUE(Family);
  EXPECT_EQ(Runtime::Component::Wit<IpAddressFamily>::from((*Family)[0]),
            IpAddressFamily::Ipv4);
  ASSERT_TRUE(status("[method]tcp-socket.set-listen-backlog-size",
                     {tcp(Listener), ComponentValVariant{uint64_t(4)}}));
  // Listen through the node itself: the stream form needs an executor.
  ASSERT_TRUE(Types->tcpSockets().get(Listener)->Node->sockListen(4));

  const uint64_t Client = createTcp();
  ASSERT_NE(Client, 0u);
  ASSERT_TRUE(
      status("[method]tcp-socket.connect",
             {tcp(Client), Runtime::Component::Wit<IpSocketAddress>::into(
                               getLoopback(Local->V4.Port))}));
  auto Remote =
      localAddress("[method]tcp-socket.get-remote-address", tcp(Client));
  ASSERT_TRUE(Remote);
  EXPECT_EQ(Remote->V4.Port, Local->V4.Port);

  ASSERT_TRUE(status("[method]tcp-socket.set-keep-alive-enabled",
                     {tcp(Client), ComponentValVariant{true}}));
  auto KeepAlive =
      call(*Types, "[method]tcp-socket.get-keep-alive-enabled", {tcp(Client)});
  ASSERT_TRUE(KeepAlive);
  auto Enabled =
      Runtime::Component::Wit<SockResult<bool>>::from((*KeepAlive)[0]);
  ASSERT_TRUE(Enabled);
  EXPECT_TRUE(*Enabled);
  ASSERT_TRUE(status("[method]tcp-socket.set-receive-buffer-size",
                     {tcp(Client), ComponentValVariant{uint64_t(65536)}}));
  auto Buffer =
      call(*Types, "[method]tcp-socket.get-receive-buffer-size", {tcp(Client)});
  ASSERT_TRUE(Buffer);
  auto Size = Runtime::Component::Wit<SockResult<uint64_t>>::from((*Buffer)[0]);
  ASSERT_TRUE(Size);
  EXPECT_GE(*Size, 65536u);
  auto Zero = status("[method]tcp-socket.set-hop-limit",
                     {tcp(Client), ComponentValVariant{uint8_t(0)}});
  ASSERT_FALSE(Zero);
  EXPECT_EQ(Zero.error().Case, SocketError::InvalidArgument);
  // Windows reports the hop limit and the keep-alive timing as not supported.
#if !WASMEDGE_OS_WINDOWS
  ASSERT_TRUE(status("[method]tcp-socket.set-hop-limit",
                     {tcp(Client), ComponentValVariant{uint8_t(33)}}));
  auto Hops = call(*Types, "[method]tcp-socket.get-hop-limit", {tcp(Client)});
  ASSERT_TRUE(Hops);
  auto Limit = Runtime::Component::Wit<SockResult<uint8_t>>::from((*Hops)[0]);
  ASSERT_TRUE(Limit);
  EXPECT_EQ(*Limit, 33u);
  ASSERT_TRUE(status("[method]tcp-socket.set-keep-alive-count",
                     {tcp(Client), ComponentValVariant{uint32_t(3)}}));
  ASSERT_TRUE(status("[method]tcp-socket.set-keep-alive-idle-time",
                     {tcp(Client), ComponentValVariant{uint64_t(2500000000)}}));
  auto Idle = call(*Types, "[method]tcp-socket.get-keep-alive-idle-time",
                   {tcp(Client)});
  ASSERT_TRUE(Idle);
  auto IdleTime =
      Runtime::Component::Wit<SockResult<uint64_t>>::from((*Idle)[0]);
  ASSERT_TRUE(IdleTime);
  EXPECT_EQ(*IdleTime, 3000000000u);
#endif

  const uint64_t Refusing = createTcp();
  // Windows cannot report a refused connect yet.
#if !WASMEDGE_OS_WINDOWS
  auto Refused =
      status("[method]tcp-socket.connect",
             {tcp(Refusing),
              Runtime::Component::Wit<IpSocketAddress>::into(getLoopback(1))});
  ASSERT_FALSE(Refused);
  EXPECT_EQ(Refused.error().Case, SocketError::ConnectionRefused);
#else
  static_cast<void>(Refusing);
#endif
  auto Bad =
      status("[method]tcp-socket.bind",
             {tcp(999),
              Runtime::Component::Wit<IpSocketAddress>::into(getLoopback(0))});
  ASSERT_FALSE(Bad);
  EXPECT_EQ(Bad.error().Case, SocketError::InvalidState);
  EXPECT_EQ(Types->tcpSockets().size(), 3u);
}

TEST_F(WasiP3SocketsTest, SocketStates) {
  // Test the states and the addresses a socket takes.
  //
  //   1.  A TCP socket binds once, to one host, and has no address before.
  //   2.  A TCP socket connects once, to one named host.
  //   3.  A connected TCP socket.
  //   4.  A UDP socket receives once it is bound.
  //   5.  An IPv6 socket takes no IPv4 traffic.
  auto Address = [](std::tuple<uint8_t, uint8_t, uint8_t, uint8_t> Host,
                    uint16_t Port) {
    IpSocketAddress A = getLoopback(Port);
    A.V4.Address = Host;
    return Runtime::Component::Wit<IpSocketAddress>::into(std::move(A));
  };

  // A TCP socket binds once, to one host, and has no address before.
  {
    const uint64_t Sock = createTcp();
    auto Unbound =
        localAddress("[method]tcp-socket.get-local-address", tcp(Sock));
    ASSERT_FALSE(Unbound);
    EXPECT_EQ(Unbound.error().Case, SocketError::InvalidState);
    auto Many = status("[method]tcp-socket.bind",
                       {tcp(Sock), Address({224, 0, 0, 1}, 0)});
    ASSERT_FALSE(Many);
    EXPECT_EQ(Many.error().Case, SocketError::InvalidArgument);
    ASSERT_TRUE(status("[method]tcp-socket.bind",
                       {tcp(Sock), Address({127, 0, 0, 1}, 0)}));
    auto Again = status("[method]tcp-socket.bind",
                        {tcp(Sock), Address({127, 0, 0, 1}, 0)});
    ASSERT_FALSE(Again);
    EXPECT_EQ(Again.error().Case, SocketError::InvalidState);
  }

  // A TCP socket connects once, to one named host.
  {
    const uint64_t Sock = createTcp();
    for (const auto &Remote :
         {Address({127, 0, 0, 1}, 0), Address({0, 0, 0, 0}, 80),
          Address({255, 255, 255, 255}, 80)}) {
      auto Unnamed = status("[method]tcp-socket.connect", {tcp(Sock), Remote});
      ASSERT_FALSE(Unnamed);
      EXPECT_EQ(Unnamed.error().Case, SocketError::InvalidArgument);
    }
    EXPECT_FALSE(status("[method]tcp-socket.connect",
                        {tcp(Sock), Address({127, 0, 0, 1}, 1)}));
    auto Closed = status("[method]tcp-socket.connect",
                         {tcp(Sock), Address({127, 0, 0, 1}, 1)});
    ASSERT_FALSE(Closed);
    EXPECT_EQ(Closed.error().Case, SocketError::InvalidState);
    auto NoPeer =
        localAddress("[method]tcp-socket.get-remote-address", tcp(Sock));
    ASSERT_FALSE(NoPeer);
    EXPECT_EQ(NoPeer.error().Case, SocketError::InvalidState);
  }

  // A connected TCP socket.
  {
    const uint64_t Listener = createTcp();
    ASSERT_TRUE(status("[method]tcp-socket.bind",
                       {tcp(Listener), Address({127, 0, 0, 1}, 0)}));
    auto Local =
        localAddress("[method]tcp-socket.get-local-address", tcp(Listener));
    ASSERT_TRUE(Local);
    ASSERT_TRUE(Types->tcpSockets().get(Listener)->Node->sockListen(4));
    const uint64_t Client = createTcp();
    ASSERT_TRUE(status("[method]tcp-socket.connect",
                       {tcp(Client), Address({127, 0, 0, 1}, Local->V4.Port)}));
    for (auto Refused :
         {status("[method]tcp-socket.connect",
                 {tcp(Client), Address({127, 0, 0, 1}, Local->V4.Port)}),
          status("[method]tcp-socket.bind",
                 {tcp(Client), Address({127, 0, 0, 1}, 0)}),
          status("[method]tcp-socket.set-listen-backlog-size",
                 {tcp(Client), ComponentValVariant{uint64_t(8)}})}) {
      ASSERT_FALSE(Refused);
      EXPECT_EQ(Refused.error().Case, SocketError::InvalidState);
    }
  }

  // A UDP socket receives once it is bound.
  {
    const uint64_t Sock = createUdp();
    auto Unbound =
        localAddress("[method]udp-socket.get-local-address", udp(Sock));
    ASSERT_FALSE(Unbound);
    EXPECT_EQ(Unbound.error().Case, SocketError::InvalidState);
    auto Early = call(*Types, "[method]udp-socket.receive", {udp(Sock)});
    ASSERT_TRUE(Early);
    auto NoData = Runtime::Component::Wit<SockResult<
        std::tuple<std::vector<uint8_t>, IpSocketAddress>>>::from((*Early)[0]);
    ASSERT_FALSE(NoData);
    EXPECT_EQ(NoData.error().Case, SocketError::InvalidState);
    auto Unnamed = status("[method]udp-socket.connect",
                          {udp(Sock), Address({127, 0, 0, 1}, 0)});
    ASSERT_FALSE(Unnamed);
    EXPECT_EQ(Unnamed.error().Case, SocketError::InvalidArgument);
    // Connecting binds the socket, and its peer may be named again.
    ASSERT_TRUE(status("[method]udp-socket.connect",
                       {udp(Sock), Address({127, 0, 0, 1}, 9)}));
    auto Bound =
        localAddress("[method]udp-socket.get-local-address", udp(Sock));
    ASSERT_TRUE(Bound);
    EXPECT_NE(Bound->V4.Port, 0u);
    auto Send = [this, Sock](uint16_t Port) {
      IpSocketAddress Remote = getLoopback(Port);
      return status(
          "[method]udp-socket.send",
          {udp(Sock), Runtime::Component::Wit<std::vector<uint8_t>>::into({1}),
           Runtime::Component::Wit<std::optional<IpSocketAddress>>::into(
               std::move(Remote))});
    };
    EXPECT_TRUE(Send(9));
    auto Other = Send(10);
    ASSERT_FALSE(Other);
    EXPECT_EQ(Other.error().Case, SocketError::InvalidArgument);
  }

  // An IPv6 socket takes no IPv4 traffic: both wildcards bind one port.
  {
    const uint64_t V4 = createTcp();
    ASSERT_TRUE(
        status("[method]tcp-socket.bind", {tcp(V4), Address({0, 0, 0, 0}, 0)}));
    auto Local = localAddress("[method]tcp-socket.get-local-address", tcp(V4));
    ASSERT_TRUE(Local);
    auto Made = call(*Types, "[static]tcp-socket.create",
                     {Runtime::Component::Wit<IpAddressFamily>::into(
                         IpAddressFamily::Ipv6)});
    ASSERT_TRUE(Made);
    auto V6 = Runtime::Component::Wit<
        SockResult<Runtime::Component::Own<TcpSocket>>>::from((*Made)[0]);
    // A host without IPv6 has nothing to tell apart.
    if (V6) {
      // An IPv4 address inside an IPv6 one, mapped or compatible, names no
      // host of this family.
      for (const uint16_t Mark : {uint16_t(0xFFFF), uint16_t(0)}) {
        IpSocketAddress Inner;
        Inner.Family = IpAddressFamily::Ipv6;
        Inner.V6.Address = Ipv6Address{0, 0, 0, 0, 0, Mark, 0x7F00, 0x0001};
        auto Embedded = status(
            "[method]tcp-socket.bind",
            {tcp(V6->Rep),
             Runtime::Component::Wit<IpSocketAddress>::into(std::move(Inner))});
        ASSERT_FALSE(Embedded);
        EXPECT_EQ(Embedded.error().Case, SocketError::InvalidArgument);
      }
      IpSocketAddress Any;
      Any.Family = IpAddressFamily::Ipv6;
      Any.V6.Port = Local->V4.Port;
      auto Both = status(
          "[method]tcp-socket.bind",
          {tcp(V6->Rep),
           Runtime::Component::Wit<IpSocketAddress>::into(std::move(Any))});
      if (!Both) {
        EXPECT_NE(Both.error().Case, SocketError::AddressInUse);
      }
    }
  }
}

TEST_F(WasiP3SocketsTest, UdpDatagramsRoundTrip) {
  const uint64_t Server = createUdp();
  const uint64_t Client = createUdp();
  ASSERT_TRUE(
      status("[method]udp-socket.bind",
             {udp(Server),
              Runtime::Component::Wit<IpSocketAddress>::into(getLoopback(0))}));
  auto ServerAddr =
      localAddress("[method]udp-socket.get-local-address", udp(Server));
  ASSERT_TRUE(ServerAddr);
  ASSERT_TRUE(
      status("[method]udp-socket.bind",
             {udp(Client),
              Runtime::Component::Wit<IpSocketAddress>::into(getLoopback(0))}));
  auto NoRemote =
      localAddress("[method]udp-socket.get-remote-address", udp(Client));
  ASSERT_FALSE(NoRemote);
  EXPECT_EQ(NoRemote.error().Case, SocketError::InvalidState);

  std::vector<uint8_t> Payload{'p', 'i', 'n', 'g'};
  ASSERT_TRUE(status(
      "[method]udp-socket.send",
      {udp(Client),
       Runtime::Component::Wit<std::vector<uint8_t>>::into(std::move(Payload)),
       Runtime::Component::Wit<std::optional<IpSocketAddress>>::into(
           std::optional<IpSocketAddress>(*ServerAddr))}));
  auto Got = call(*Types, "[method]udp-socket.receive", {udp(Server)});
  ASSERT_TRUE(Got);
  using Datagram = std::tuple<std::vector<uint8_t>, IpSocketAddress>;
  auto Received =
      Runtime::Component::Wit<SockResult<Datagram>>::from((*Got)[0]);
  ASSERT_TRUE(Received);
  EXPECT_EQ(std::get<0>(*Received), (std::vector<uint8_t>{'p', 'i', 'n', 'g'}));
  auto ClientAddr =
      localAddress("[method]udp-socket.get-local-address", udp(Client));
  ASSERT_TRUE(ClientAddr);
  EXPECT_EQ(std::get<1>(*Received).V4.Port, ClientAddr->V4.Port);

  // A connected socket answers without an explicit address.
  ASSERT_TRUE(
      status("[method]udp-socket.connect",
             {udp(Server), Runtime::Component::Wit<IpSocketAddress>::into(
                               IpSocketAddress(std::get<1>(*Received)))}));
  std::vector<uint8_t> Reply{'p', 'o', 'n', 'g'};
  ASSERT_TRUE(status(
      "[method]udp-socket.send",
      {udp(Server),
       Runtime::Component::Wit<std::vector<uint8_t>>::into(std::move(Reply)),
       Runtime::Component::Wit<std::optional<IpSocketAddress>>::into(
           std::optional<IpSocketAddress>())}));
  auto Back = call(*Types, "[method]udp-socket.receive", {udp(Client)});
  ASSERT_TRUE(Back);
  auto Answer = Runtime::Component::Wit<SockResult<Datagram>>::from((*Back)[0]);
  ASSERT_TRUE(Answer);
  EXPECT_EQ(std::get<0>(*Answer), (std::vector<uint8_t>{'p', 'o', 'n', 'g'}));
  auto Remote =
      localAddress("[method]udp-socket.get-remote-address", udp(Server));
  ASSERT_TRUE(Remote);
  EXPECT_EQ(Remote->V4.Port, ClientAddr->V4.Port);
  ASSERT_TRUE(status("[method]udp-socket.disconnect", {udp(Server)}));
  auto Twice = status("[method]udp-socket.disconnect", {udp(Server)});
  ASSERT_FALSE(Twice);
  EXPECT_EQ(Twice.error().Case, SocketError::InvalidState);
  // Windows reports the hop limit as not supported.
#if !WASMEDGE_OS_WINDOWS
  ASSERT_TRUE(status("[method]udp-socket.set-unicast-hop-limit",
                     {udp(Server), ComponentValVariant{uint8_t(7)}}));
  auto Hops =
      call(*Types, "[method]udp-socket.get-unicast-hop-limit", {udp(Server)});
  ASSERT_TRUE(Hops);
  auto Limit = Runtime::Component::Wit<SockResult<uint8_t>>::from((*Hops)[0]);
  ASSERT_TRUE(Limit);
  EXPECT_EQ(*Limit, 7u);
#endif
}

TEST_F(WasiP3SocketsTest, ResolvesLocalhost) {
  auto Res = call(*Insts[1], "resolve-addresses",
                  {Runtime::Component::Wit<std::string>::into("localhost")});
  ASSERT_TRUE(Res);
  auto Addrs = Runtime::Component::Wit<
      Expected<std::vector<IpAddress>, LookupError>>::from((*Res)[0]);
  ASSERT_TRUE(Addrs);
  ASSERT_FALSE(Addrs->empty());
  bool Loopback = false;
  for (const auto &A : *Addrs) {
    if ((A.Family == IpAddressFamily::Ipv4 &&
         A.V4 == std::make_tuple(127, 0, 0, 1)) ||
        (A.Family == IpAddressFamily::Ipv6 &&
         A.V6 == std::make_tuple(0, 0, 0, 0, 0, 0, 0, 1))) {
      Loopback = true;
    }
  }
  EXPECT_TRUE(Loopback);
  auto Bad = call(
      *Insts[1], "resolve-addresses",
      {Runtime::Component::Wit<std::string>::into("no-such-host.invalid")});
  ASSERT_TRUE(Bad);
  auto None = Runtime::Component::Wit<
      Expected<std::vector<IpAddress>, LookupError>>::from((*Bad)[0]);
  ASSERT_FALSE(None);
  EXPECT_NE(None.error().Case, LookupError::Other);
  // A name is no URL, holds no space and names no port; a mapped address is
  // an IPv4 one, and an IPv6 one may come in brackets.
  for (const char *Name :
       {"", "local host", "http://localhost", "localhost:80", "127.0.0.1:80",
        "[::]:80", "a.b<&>", "fe80::1%lo0"}) {
    auto Malformed = call(*Insts[1], "resolve-addresses",
                          {Runtime::Component::Wit<std::string>::into(Name)});
    ASSERT_TRUE(Malformed);
    auto Refused = Runtime::Component::Wit<
        Expected<std::vector<IpAddress>, LookupError>>::from((*Malformed)[0]);
    ASSERT_FALSE(Refused) << Name;
    EXPECT_EQ(Refused.error().Case, LookupError::InvalidArgument) << Name;
  }
  auto Mapped =
      call(*Insts[1], "resolve-addresses",
           {Runtime::Component::Wit<std::string>::into("::ffff:127.0.0.1")});
  ASSERT_TRUE(Mapped);
  auto Plain = Runtime::Component::Wit<
      Expected<std::vector<IpAddress>, LookupError>>::from((*Mapped)[0]);
  ASSERT_TRUE(Plain);
  ASSERT_EQ(Plain->size(), 1u);
  EXPECT_EQ((*Plain)[0].Family, IpAddressFamily::Ipv4);
  EXPECT_EQ((*Plain)[0].V4, std::make_tuple(127, 0, 0, 1));
  for (const char *Name : {"::1", "[::1]"}) {
    auto Literal = call(*Insts[1], "resolve-addresses",
                        {Runtime::Component::Wit<std::string>::into(Name)});
    ASSERT_TRUE(Literal);
    auto Same = Runtime::Component::Wit<
        Expected<std::vector<IpAddress>, LookupError>>::from((*Literal)[0]);
    ASSERT_TRUE(Same) << Name;
    ASSERT_EQ(Same->size(), 1u) << Name;
    EXPECT_EQ((*Same)[0].V6, std::make_tuple(0, 0, 0, 0, 0, 0, 0, 1)) << Name;
  }
}

TEST_F(WasiP3SocketsTest, NetworkPolicy) {
  // Test the network policy of the sockets.
  // 1. An empty list refuses the creation of TCP and UDP sockets.
  // 2. A lookup of a name that is not listed is refused.
  // 3. A lookup of a listed name succeeds in any case.
  // 4. A refused connect leaves the socket unbound and able to connect to a
  //    listed address.
  // 5. An IPv4-mapped remote is an invalid argument, as in open mode.
  // 6. A bind is allowed, and a listen is refused.
  // 7. A listen on an unbound socket is refused and binds nothing.
  // 8. A UDP connect and a send to a refused address are refused.
  // 9. A received datagram from an address that is not listed is dropped.
  // 10. A learned address of a numeric name is allowed.
  using AddrWit = Runtime::Component::Wit<IpSocketAddress>;
  using LookupResult = Expected<std::vector<IpAddress>, LookupError>;
  using Datagram = std::tuple<std::vector<uint8_t>, IpSocketAddress>;
  auto at = [](std::tuple<uint8_t, uint8_t, uint8_t, uint8_t> Address,
               uint16_t Port) {
    IpSocketAddress A = getLoopback(Port);
    A.V4.Address = Address;
    return A;
  };
  auto lookup = [this](std::string Name) {
    auto Res = call(*Insts[1], "resolve-addresses",
                    {Runtime::Component::Wit<std::string>::into(Name)});
    EXPECT_TRUE(Res);
    if (!Res) {
      return LookupResult(Unexpected<LookupError>(LookupError()));
    }
    return Runtime::Component::Wit<LookupResult>::from((*Res)[0]);
  };
  auto send = [this](uint64_t Rep, uint8_t Byte,
                     std::optional<IpSocketAddress> Remote) {
    return status(
        "[method]udp-socket.send",
        {udp(Rep), Runtime::Component::Wit<std::vector<uint8_t>>::into({Byte}),
         Runtime::Component::Wit<std::optional<IpSocketAddress>>::into(
             std::move(Remote))});
  };
  Insts = newSocketsInstances(&Policy);
  Types = static_cast<SocketsTypesInstance *>(Insts[0].get());

  // 1. Neither kind of socket is created with an empty list.
  ASSERT_TRUE(Policy.allowOnly({}));
  {
    auto TcpRes = call(*Types, "[static]tcp-socket.create",
                       {Runtime::Component::Wit<IpAddressFamily>::into(
                           IpAddressFamily::Ipv4)});
    ASSERT_TRUE(TcpRes);
    auto TcpSock = Runtime::Component::Wit<
        SockResult<Runtime::Component::Own<TcpSocket>>>::from((*TcpRes)[0]);
    ASSERT_FALSE(TcpSock);
    EXPECT_EQ(TcpSock.error().Case, SocketError::AccessDenied);
    auto UdpRes = call(*Types, "[static]udp-socket.create",
                       {Runtime::Component::Wit<IpAddressFamily>::into(
                           IpAddressFamily::Ipv4)});
    ASSERT_TRUE(UdpRes);
    auto UdpSock = Runtime::Component::Wit<
        SockResult<Runtime::Component::Own<UdpSocket>>>::from((*UdpRes)[0]);
    ASSERT_FALSE(UdpSock);
    EXPECT_EQ(UdpSock.error().Case, SocketError::AccessDenied);
  }

  // 2. A name that is not listed is refused before any query.
  ASSERT_TRUE(Policy.allowOnly({"localhost"}));
  {
    auto Denied = lookup("denied.invalid");
    ASSERT_FALSE(Denied);
    EXPECT_EQ(Denied.error().Case, LookupError::AccessDenied);
  }

  // 3. A listed name resolves in any case, and its loopback is not learned.
  {
    auto Addrs = lookup("LocalHost");
    ASSERT_TRUE(Addrs);
    ASSERT_FALSE(Addrs->empty());
    for (const IpAddress &Addr : *Addrs) {
      IpSocketAddress Found;
      Found.Family = Addr.Family;
      Found.V4.Address = Addr.V4;
      Found.V6.Address = Addr.V6;
      EXPECT_FALSE(Policy.allowsAddress(Found.raw().bytes()));
    }
  }

  // 4. A refused connect sets nothing, so the next one goes through.
  ASSERT_TRUE(Policy.allowOnly({"127.0.0.1"}));
  {
    const uint64_t Listener = createTcp();
    ASSERT_NE(Listener, 0u);
    ASSERT_TRUE(status("[method]tcp-socket.bind",
                       {tcp(Listener), AddrWit::into(getLoopback(0))}));
    auto Local =
        localAddress("[method]tcp-socket.get-local-address", tcp(Listener));
    ASSERT_TRUE(Local);
    ASSERT_TRUE(Types->tcpSockets().get(Listener)->Node->sockListen(4));
    const uint64_t Client = createTcp();
    ASSERT_NE(Client, 0u);
    auto Denied = status(
        "[method]tcp-socket.connect",
        {tcp(Client), AddrWit::into(at({127, 0, 0, 2}, Local->V4.Port))});
    ASSERT_FALSE(Denied);
    EXPECT_EQ(Denied.error().Case, SocketError::AccessDenied);
    EXPECT_EQ(Types->tcpSockets().get(Client)->Status, TcpSocketState::Unbound);
    ASSERT_TRUE(
        status("[method]tcp-socket.connect",
               {tcp(Client), AddrWit::into(getLoopback(Local->V4.Port))}));
    EXPECT_EQ(Types->tcpSockets().get(Client)->Status,
              TcpSocketState::Connected);
  }

  // 5. The argument check of an IPv6 socket comes before the policy.
  {
    auto Made = call(*Types, "[static]tcp-socket.create",
                     {Runtime::Component::Wit<IpAddressFamily>::into(
                         IpAddressFamily::Ipv6)});
    ASSERT_TRUE(Made);
    auto V6 = Runtime::Component::Wit<
        SockResult<Runtime::Component::Own<TcpSocket>>>::from((*Made)[0]);
    // A host without IPv6 has no such socket to try.
    if (V6) {
      IpSocketAddress Mapped;
      Mapped.Family = IpAddressFamily::Ipv6;
      Mapped.V6.Port = 80;
      Mapped.V6.Address = Ipv6Address{0, 0, 0, 0, 0, 0xFFFF, 0x7F00, 1};
      auto Invalid = status("[method]tcp-socket.connect",
                            {tcp(V6->Rep), AddrWit::into(std::move(Mapped))});
      ASSERT_FALSE(Invalid);
      EXPECT_EQ(Invalid.error().Case, SocketError::InvalidArgument);
    }
  }

  // 6. A bind on a listed address works, and the listen leaves no state.
  {
    const uint64_t Server = createTcp();
    ASSERT_NE(Server, 0u);
    ASSERT_TRUE(status("[method]tcp-socket.bind",
                       {tcp(Server), AddrWit::into(getLoopback(0))}));
    auto Res = call(*Types, "[method]tcp-socket.listen", {tcp(Server)});
    ASSERT_TRUE(Res);
    auto Denied = Runtime::Component::Wit<SockResult<Runtime::Component::Stream<
        Runtime::Component::Own<TcpSocket>>>>::from((*Res)[0]);
    ASSERT_FALSE(Denied);
    EXPECT_EQ(Denied.error().Case, SocketError::AccessDenied);
    auto Listening =
        call(*Types, "[method]tcp-socket.get-is-listening", {tcp(Server)});
    ASSERT_TRUE(Listening);
    EXPECT_FALSE(std::get<bool>((*Listening)[0]));
    EXPECT_EQ(Types->tcpSockets().get(Server)->Status, TcpSocketState::Bound);
  }

  // 7. A refused listen leaves an unbound socket unbound.
  {
    const uint64_t Server = createTcp();
    ASSERT_NE(Server, 0u);
    auto Res = call(*Types, "[method]tcp-socket.listen", {tcp(Server)});
    ASSERT_TRUE(Res);
    auto Denied = Runtime::Component::Wit<SockResult<Runtime::Component::Stream<
        Runtime::Component::Own<TcpSocket>>>>::from((*Res)[0]);
    ASSERT_FALSE(Denied);
    EXPECT_EQ(Denied.error().Case, SocketError::AccessDenied);
    EXPECT_EQ(Types->tcpSockets().get(Server)->Status, TcpSocketState::Unbound);
  }

  // 8. A refused UDP connect or send binds nothing and names no peer.
  {
    const uint64_t Sock = createUdp();
    ASSERT_NE(Sock, 0u);
    auto Connect = status("[method]udp-socket.connect",
                          {udp(Sock), AddrWit::into(at({127, 0, 0, 2}, 9))});
    ASSERT_FALSE(Connect);
    EXPECT_EQ(Connect.error().Case, SocketError::AccessDenied);
    auto Peer =
        localAddress("[method]udp-socket.get-remote-address", udp(Sock));
    ASSERT_FALSE(Peer);
    EXPECT_EQ(Peer.error().Case, SocketError::InvalidState);
    auto Send = send(Sock, 'x', at({127, 0, 0, 2}, 9));
    ASSERT_FALSE(Send);
    EXPECT_EQ(Send.error().Case, SocketError::AccessDenied);
    EXPECT_FALSE(Types->udpSockets().get(Sock)->Bound);
  }

  // Only macOS has no 127.0.0.2 by default.
#if !WASMEDGE_OS_MACOS
  // 9. The datagram of a refused source is dropped, then a listed one comes.
  {
    const uint64_t Receiver = createUdp();
    const uint64_t Refused = createUdp();
    const uint64_t Listed = createUdp();
    ASSERT_TRUE(status("[method]udp-socket.bind",
                       {udp(Receiver), AddrWit::into(getLoopback(0))}));
    auto RecvAddr =
        localAddress("[method]udp-socket.get-local-address", udp(Receiver));
    ASSERT_TRUE(RecvAddr);
    ASSERT_TRUE(status("[method]udp-socket.bind",
                       {udp(Refused), AddrWit::into(getLoopback(0))}));
    ASSERT_TRUE(status("[method]udp-socket.bind",
                       {udp(Listed), AddrWit::into(at({127, 0, 0, 2}, 0))}));
    // Both go out while 127.0.0.1 is listed, the refused source first.
    ASSERT_TRUE(send(Refused, 'r', *RecvAddr));
    ASSERT_TRUE(send(Listed, 'k', *RecvAddr));
    ASSERT_TRUE(Policy.allowOnly({"127.0.0.2"}));
    auto Res = call(*Types, "[method]udp-socket.receive", {udp(Receiver)});
    ASSERT_TRUE(Res);
    auto Got = Runtime::Component::Wit<SockResult<Datagram>>::from((*Res)[0]);
    ASSERT_TRUE(Got);
    EXPECT_EQ(std::get<0>(*Got), (std::vector<uint8_t>{'k'}));
    EXPECT_EQ(std::get<1>(*Got).V4.Address, std::make_tuple(127, 0, 0, 2));
  }
#endif

  // 10. The resolver turns the listed name 16909060 into 1.2.3.4.
  ASSERT_TRUE(Policy.allowOnly({"16909060"}));
  {
    auto Addrs = lookup("16909060");
    if (!Addrs) {
      GTEST_SKIP() << "the resolver does not take the numeric name";
    }
    const bool Found =
        std::any_of(Addrs->begin(), Addrs->end(), [](const IpAddress &Addr) {
          return Addr.Family == IpAddressFamily::Ipv4 &&
                 Addr.V4 == std::make_tuple(1, 2, 3, 4);
        });
    if (!Found) {
      GTEST_SKIP() << "the resolver does not give 1.2.3.4";
    }
    EXPECT_TRUE(Policy.allowsAddress(std::array<uint8_t, 4>{1, 2, 3, 4}));
  }
}

} // namespace
