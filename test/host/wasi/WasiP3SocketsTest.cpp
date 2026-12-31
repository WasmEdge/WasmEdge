// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- test/host/wasi/WasiP3SocketsTest.cpp - wasi:sockets@0.3.3 host ----===//

#include "common/component_variant.h"
#include "common/defines.h"
#include "host/wasi/p3/sockets.h"
#include "hostcall.h"
#include "runtime/component/wit.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

namespace {

using namespace WasmEdge;
using namespace Host::WasiComponent;
using namespace Host::WasiP3;
using HostTest::call;

IpSocketAddress getLoopback(uint16_t Port) {
  IpSocketAddress A;
  A.Family = IpAddressFamily::Ipv4;
  A.V4 = Ipv4SocketAddress{Port, {127, 0, 0, 1}};
  return A;
}

class WasiP3SocketsTest : public testing::Test {
protected:
  void SetUp() override {
    Insts = newSocketsInstances();
    Types = static_cast<SocketsTypesInstance *>(Insts[0].get());
  }
  ComponentValVariant tcp(uint64_t Rep) {
    return Runtime::Component::Wit<Runtime::Component::Borrow<TcpSocket>>::into(
        Runtime::Component::Borrow<TcpSocket>{Rep});
  }
  ComponentValVariant udp(uint64_t Rep) {
    return Runtime::Component::Wit<Runtime::Component::Borrow<UdpSocket>>::into(
        Runtime::Component::Borrow<UdpSocket>{Rep});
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
  SockResult<Runtime::Component::WitUnit>
  status(std::string_view Name, std::vector<ComponentValVariant> Args) {
    auto Res = call(*Types, Name, std::move(Args));
    if (!Res) {
      return Unexpected<SocketError>(SocketError());
    }
    return Runtime::Component::Wit<
        SockResult<Runtime::Component::WitUnit>>::from((*Res)[0]);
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
  EXPECT_EQ(Local->V4.Address, (std::array<uint8_t, 4>{127, 0, 0, 1}));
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
  ASSERT_TRUE(Types->getTcpSockets().get(Listener)->Node->sockListen(4));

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
  EXPECT_EQ(Zero.error(), SocketError::InvalidArgument);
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

  auto Bad =
      status("[method]tcp-socket.bind",
             {tcp(999),
              Runtime::Component::Wit<IpSocketAddress>::into(getLoopback(0))});
  ASSERT_FALSE(Bad);
  EXPECT_EQ(Bad.error(), SocketError::InvalidState);
  EXPECT_EQ(Types->getTcpSockets().size(), 2u);
}

TEST_F(WasiP3SocketsTest, SocketStates) {
  // Test the states and the addresses a socket takes.
  //
  //   1.  A TCP socket binds once, to one host, and has no address before.
  //   2.  A TCP socket connects once, to one named host.
  //   3.  A connected TCP socket.
  //   4.  A UDP socket receives once it is bound.
  //   5.  An IPv6 socket takes no IPv4 traffic.
  auto Address = [](std::array<uint8_t, 4> Host, uint16_t Port) {
    IpSocketAddress A = getLoopback(Port);
    A.V4.Address = Host;
    return Runtime::Component::Wit<IpSocketAddress>::into(std::move(A));
  };

  // 1. A TCP socket binds once, to one host, and has no address before.
  {
    const uint64_t Sock = createTcp();
    auto Unbound =
        localAddress("[method]tcp-socket.get-local-address", tcp(Sock));
    ASSERT_FALSE(Unbound);
    EXPECT_EQ(Unbound.error(), SocketError::InvalidState);
    auto Many = status("[method]tcp-socket.bind",
                       {tcp(Sock), Address({224, 0, 0, 1}, 0)});
    ASSERT_FALSE(Many);
    EXPECT_EQ(Many.error(), SocketError::InvalidArgument);
    ASSERT_TRUE(status("[method]tcp-socket.bind",
                       {tcp(Sock), Address({127, 0, 0, 1}, 0)}));
    auto Again = status("[method]tcp-socket.bind",
                        {tcp(Sock), Address({127, 0, 0, 1}, 0)});
    ASSERT_FALSE(Again);
    EXPECT_EQ(Again.error(), SocketError::InvalidState);
    // The state is told before the address is looked at.
    auto Late = status("[method]tcp-socket.bind",
                       {tcp(Sock), Address({224, 0, 0, 1}, 0)});
    ASSERT_FALSE(Late);
    EXPECT_EQ(Late.error(), SocketError::InvalidState);
  }

  // 2. A TCP socket connects once, to one named host.
  {
    const uint64_t Sock = createTcp();
    for (const auto &Remote :
         {Address({127, 0, 0, 1}, 0), Address({0, 0, 0, 0}, 80),
          Address({255, 255, 255, 255}, 80)}) {
      auto Unnamed = status("[method]tcp-socket.connect", {tcp(Sock), Remote});
      ASSERT_FALSE(Unnamed);
      EXPECT_EQ(Unnamed.error(), SocketError::InvalidArgument);
    }
    auto Refused = status("[method]tcp-socket.connect",
                          {tcp(Sock), Address({127, 0, 0, 1}, 1)});
    ASSERT_FALSE(Refused);
    // Windows cannot report a refused connect yet.
#if !WASMEDGE_OS_WINDOWS
    EXPECT_EQ(Refused.error(), SocketError::ConnectionRefused);
#endif
    auto Closed = status("[method]tcp-socket.connect",
                         {tcp(Sock), Address({127, 0, 0, 1}, 1)});
    ASSERT_FALSE(Closed);
    EXPECT_EQ(Closed.error(), SocketError::InvalidState);
    auto NoPeer =
        localAddress("[method]tcp-socket.get-remote-address", tcp(Sock));
    ASSERT_FALSE(NoPeer);
    EXPECT_EQ(NoPeer.error(), SocketError::InvalidState);
    // A closed socket has no address, no option and no backlog.
    auto NoLocal =
        localAddress("[method]tcp-socket.get-local-address", tcp(Sock));
    ASSERT_FALSE(NoLocal);
    EXPECT_EQ(NoLocal.error(), SocketError::InvalidState);
    auto Option =
        call(*Types, "[method]tcp-socket.get-keep-alive-enabled", {tcp(Sock)});
    ASSERT_TRUE(Option);
    auto NoOption =
        Runtime::Component::Wit<SockResult<bool>>::from((*Option)[0]);
    ASSERT_FALSE(NoOption);
    EXPECT_EQ(NoOption.error(), SocketError::InvalidState);
    auto NoBacklog = status("[method]tcp-socket.set-listen-backlog-size",
                            {tcp(Sock), ComponentValVariant{uint64_t(4)}});
    ASSERT_FALSE(NoBacklog);
    EXPECT_EQ(NoBacklog.error(), SocketError::InvalidState);
  }

  // 3. A connected TCP socket.
  {
    const uint64_t Listener = createTcp();
    ASSERT_TRUE(status("[method]tcp-socket.bind",
                       {tcp(Listener), Address({127, 0, 0, 1}, 0)}));
    auto Local =
        localAddress("[method]tcp-socket.get-local-address", tcp(Listener));
    ASSERT_TRUE(Local);
    ASSERT_TRUE(Types->getTcpSockets().get(Listener)->Node->sockListen(4));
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
      EXPECT_EQ(Refused.error(), SocketError::InvalidState);
    }
  }

  // 4. A UDP socket receives once it is bound.
  {
    const uint64_t Sock = createUdp();
    auto Unbound =
        localAddress("[method]udp-socket.get-local-address", udp(Sock));
    ASSERT_FALSE(Unbound);
    EXPECT_EQ(Unbound.error(), SocketError::InvalidState);
    auto Early = call(*Types, "[method]udp-socket.receive", {udp(Sock)});
    ASSERT_TRUE(Early);
    auto NoData = Runtime::Component::Wit<SockResult<
        std::tuple<std::vector<uint8_t>, IpSocketAddress>>>::from((*Early)[0]);
    ASSERT_FALSE(NoData);
    EXPECT_EQ(NoData.error(), SocketError::InvalidState);
    auto Unnamed = status("[method]udp-socket.connect",
                          {udp(Sock), Address({127, 0, 0, 1}, 0)});
    ASSERT_FALSE(Unnamed);
    EXPECT_EQ(Unnamed.error(), SocketError::InvalidArgument);
    // Connecting binds the socket, and its peer may be named again.
    ASSERT_TRUE(status("[method]udp-socket.connect",
                       {udp(Sock), Address({127, 0, 0, 1}, 9)}));
    auto Bound =
        localAddress("[method]udp-socket.get-local-address", udp(Sock));
    ASSERT_TRUE(Bound);
    EXPECT_NE(Bound->V4.Port, 0u);
    // Its address is the one that leads to the peer.
    EXPECT_EQ(Bound->V4.Address, getLoopback(0).V4.Address);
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
    EXPECT_EQ(Other.error(), SocketError::InvalidArgument);
    // Without a peer the socket is at every address again.
    ASSERT_TRUE(status("[method]udp-socket.disconnect", {udp(Sock)}));
    auto Free = localAddress("[method]udp-socket.get-local-address", udp(Sock));
    ASSERT_TRUE(Free);
    EXPECT_TRUE(Free->isUnspecified());
    EXPECT_EQ(Free->V4.Port, Bound->V4.Port);
  }

  // 5. An IPv6 socket takes no IPv4 traffic: both wildcards bind one port.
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
        Inner.V6.Address = {0, 0, 0, 0, 0, Mark, 0x7F00, 0x0001};
        auto Embedded = status(
            "[method]tcp-socket.bind",
            {tcp(V6->Rep),
             Runtime::Component::Wit<IpSocketAddress>::into(std::move(Inner))});
        ASSERT_FALSE(Embedded);
        EXPECT_EQ(Embedded.error(), SocketError::InvalidArgument);
      }
      IpSocketAddress Any;
      Any.Family = IpAddressFamily::Ipv6;
      Any.V6.Port = Local->V4.Port;
      auto Both = status(
          "[method]tcp-socket.bind",
          {tcp(V6->Rep),
           Runtime::Component::Wit<IpSocketAddress>::into(std::move(Any))});
      if (!Both) {
        EXPECT_NE(Both.error(), SocketError::AddressInUse);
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
  EXPECT_EQ(NoRemote.error(), SocketError::InvalidState);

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
  EXPECT_EQ(Twice.error(), SocketError::InvalidState);
  // A first datagram the system refuses may have bound the socket: the
  // address and another bind then tell the same.
  const uint64_t Late = createUdp();
  auto Large =
      status("[method]udp-socket.send",
             {udp(Late),
              Runtime::Component::Wit<std::vector<uint8_t>>::into(
                  std::vector<uint8_t>(70000)),
              Runtime::Component::Wit<std::optional<IpSocketAddress>>::into(
                  std::optional<IpSocketAddress>(*ServerAddr))});
  ASSERT_FALSE(Large);
  EXPECT_EQ(Large.error(), SocketError::DatagramTooLarge);
  const bool IsBound = static_cast<bool>(
      localAddress("[method]udp-socket.get-local-address", udp(Late)));
  EXPECT_NE(IsBound,
            static_cast<bool>(status(
                "[method]udp-socket.bind",
                {udp(Late), Runtime::Component::Wit<IpSocketAddress>::into(
                                getLoopback(0))})));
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
         A.V4 == std::array<uint8_t, 4>{127, 0, 0, 1}) ||
        (A.Family == IpAddressFamily::Ipv6 &&
         A.V6 == std::array<uint16_t, 8>{0, 0, 0, 0, 0, 0, 0, 1})) {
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
  EXPECT_NE(None.error(), LookupError::Other);
  // A name is no URL, holds no space or port, and one ending in a number is
  // IPv4; a mapped address is IPv4, and an IPv6 one may come in brackets.
  for (const char *Name : {"", "local host", "http://localhost", "localhost:80",
                           "127.0.0.1:80", "[::]:80", "a.b<&>", "fe80::1%lo0",
                           "256.1.1.1", "host.1", "[127.0.0.1]"}) {
    auto Malformed = call(*Insts[1], "resolve-addresses",
                          {Runtime::Component::Wit<std::string>::into(Name)});
    ASSERT_TRUE(Malformed);
    auto Refused = Runtime::Component::Wit<
        Expected<std::vector<IpAddress>, LookupError>>::from((*Malformed)[0]);
    ASSERT_FALSE(Refused) << Name;
    EXPECT_EQ(Refused.error(), LookupError::InvalidArgument) << Name;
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
  EXPECT_EQ((*Plain)[0].V4, (std::array<uint8_t, 4>{127, 0, 0, 1}));
  for (const char *Name : {"::1", "[::1]"}) {
    auto Literal = call(*Insts[1], "resolve-addresses",
                        {Runtime::Component::Wit<std::string>::into(Name)});
    ASSERT_TRUE(Literal);
    auto Same = Runtime::Component::Wit<
        Expected<std::vector<IpAddress>, LookupError>>::from((*Literal)[0]);
    ASSERT_TRUE(Same) << Name;
    ASSERT_EQ(Same->size(), 1u) << Name;
    EXPECT_EQ((*Same)[0].V6, (std::array<uint16_t, 8>{0, 0, 0, 0, 0, 0, 0, 1}))
        << Name;
  }
  // A dot may end an address: it is parsed, not looked up.
  auto Dotted =
      call(*Insts[1], "resolve-addresses",
           {Runtime::Component::Wit<std::string>::into("127.0.0.1.")});
  ASSERT_TRUE(Dotted);
  auto Parsed = Runtime::Component::Wit<
      Expected<std::vector<IpAddress>, LookupError>>::from((*Dotted)[0]);
  ASSERT_TRUE(Parsed);
  ASSERT_EQ(Parsed->size(), 1u);
  EXPECT_EQ((*Parsed)[0].V4, (std::array<uint8_t, 4>{127, 0, 0, 1}));
}

} // namespace
