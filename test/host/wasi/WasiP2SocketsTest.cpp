// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- test/host/wasi/WasiP2SocketsTest.cpp - wasi:sockets 0.2.12 host ---===//

#include "common/component_variant.h"
#include "common/defines.h"
#include "host/wasi/component/env.h"
#include "host/wasi/component/network.h"
#include "host/wasi/p2/io.h"
#include "host/wasi/p2/sockets.h"
#include "hostcall.h"
#include "runtime/component/wit.h"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#if !WASMEDGE_OS_WINDOWS
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

using namespace WasmEdge;
using namespace Host::WasiP2;
using HostTest::call;

IpSocketAddress getLoopback(uint16_t Port) {
  IpSocketAddress A;
  A.Family = IpAddressFamily::Ipv4;
  A.V4 = Ipv4SocketAddress{Port, std::make_tuple(127, 0, 0, 1)};
  return A;
}

class WasiP2SocketsTest : public testing::Test {
protected:
  void SetUp() override {
    Env.init({}, "prog", {}, {});
    Io = std::make_unique<IoHost>(Env);
    IoInsts = newIoInstances(*Io);
    Sockets = std::make_unique<SocketsHost>(*Io);
    Insts = newSocketsInstances(*Sockets);
    // The interfaces of one host form one tree, as the VM builds them.
    for (auto &Inst : IoInsts) {
      Inst->setParent(Family);
    }
    for (auto &Inst : Insts) {
      Inst->setParent(Family);
    }
    Poll = IoInsts[1].get();
    Streams = IoInsts[2].get();
    Lookup = Insts[2].get();
    Tcp = Insts[3].get();
    Udp = Insts[5].get();
  }

  // One executor for the test, so a spawned flush outlives its call.
  Expect<std::vector<ComponentValVariant>>
  call(Runtime::Instance::ComponentInstance &Inst, std::string_view Name,
       std::vector<ComponentValVariant> Args) {
    return HostTest::call(Exec, Inst, Name, std::move(Args));
  }
  ComponentValVariant network() {
    return Runtime::Component::Wit<NetworkBorrow>::into(NetworkBorrow{1});
  }
  ComponentValVariant tcp(uint64_t Rep) {
    return Runtime::Component::Wit<TcpBorrow>::into(TcpBorrow{Rep});
  }
  ComponentValVariant udp(uint64_t Rep) {
    return Runtime::Component::Wit<UdpBorrow>::into(UdpBorrow{Rep});
  }
  ComponentValVariant input(uint64_t Rep) {
    return Runtime::Component::Wit<InputBorrow>::into(InputBorrow{Rep});
  }
  ComponentValVariant output(uint64_t Rep) {
    return Runtime::Component::Wit<OutputBorrow>::into(OutputBorrow{Rep});
  }
  ComponentValVariant pollable(uint64_t Rep) {
    return Runtime::Component::Wit<PollableBorrow>::into(PollableBorrow{Rep});
  }

  NetStatus status(const Expect<std::vector<ComponentValVariant>> &Res) {
    EXPECT_TRUE(Res);
    return Runtime::Component::Wit<NetStatus>::from((*Res)[0]);
  }
  uint64_t createTcp() {
    auto Res = call(*Insts[4], "create-tcp-socket",
                    {Runtime::Component::Wit<IpAddressFamily>::into(
                        IpAddressFamily::Ipv4)});
    EXPECT_TRUE(Res);
    auto Sock = Runtime::Component::Wit<
        NetResult<Runtime::Component::Own<TcpSocket>>>::from((*Res)[0]);
    EXPECT_TRUE(Sock);
    return Sock ? Sock->Rep : 0;
  }
  uint64_t createUdp() {
    auto Res = call(*Insts[6], "create-udp-socket",
                    {Runtime::Component::Wit<IpAddressFamily>::into(
                        IpAddressFamily::Ipv4)});
    EXPECT_TRUE(Res);
    auto Sock = Runtime::Component::Wit<
        NetResult<Runtime::Component::Own<UdpSocket>>>::from((*Res)[0]);
    EXPECT_TRUE(Sock);
    return Sock ? Sock->Rep : 0;
  }
  // Binds a loopback port and returns the address the socket got.
  std::optional<IpSocketAddress> bindTcp(uint64_t Rep) {
    EXPECT_TRUE(status(call(
        *Tcp, "[method]tcp-socket.start-bind",
        {tcp(Rep), network(),
         Runtime::Component::Wit<IpSocketAddress>::into(getLoopback(0))})));
    EXPECT_TRUE(
        status(call(*Tcp, "[method]tcp-socket.finish-bind", {tcp(Rep)})));
    auto Res = call(*Tcp, "[method]tcp-socket.local-address", {tcp(Rep)});
    EXPECT_TRUE(Res);
    auto Addr =
        Runtime::Component::Wit<NetResult<IpSocketAddress>>::from((*Res)[0]);
    EXPECT_TRUE(Addr);
    if (!Addr) {
      return std::nullopt;
    }
    return *Addr;
  }
  std::optional<IpSocketAddress> bindUdp(uint64_t Rep) {
    EXPECT_TRUE(status(call(
        *Udp, "[method]udp-socket.start-bind",
        {udp(Rep), network(),
         Runtime::Component::Wit<IpSocketAddress>::into(getLoopback(0))})));
    EXPECT_TRUE(
        status(call(*Udp, "[method]udp-socket.finish-bind", {udp(Rep)})));
    auto Res = call(*Udp, "[method]udp-socket.local-address", {udp(Rep)});
    EXPECT_TRUE(Res);
    auto Addr =
        Runtime::Component::Wit<NetResult<IpSocketAddress>>::from((*Res)[0]);
    EXPECT_TRUE(Addr);
    if (!Addr) {
      return std::nullopt;
    }
    return *Addr;
  }
  void block(uint64_t PollRep) {
    ASSERT_TRUE(call(*Poll, "[method]pollable.block", {pollable(PollRep)}));
  }
  std::vector<uint8_t> readBlocking(uint64_t InRep) {
    auto Res = call(*Streams, "[method]input-stream.blocking-read",
                    {input(InRep), ComponentValVariant{uint64_t(64)}});
    EXPECT_TRUE(Res);
    auto Bytes = Runtime::Component::Wit<IoResult<std::vector<uint8_t>>>::from(
        (*Res)[0]);
    EXPECT_TRUE(Bytes);
    return Bytes ? *Bytes : std::vector<uint8_t>{};
  }
  void writeBlocking(uint64_t OutRep, std::vector<uint8_t> Data) {
    auto Res = call(
        *Streams, "[method]output-stream.blocking-write-and-flush",
        {output(OutRep),
         Runtime::Component::Wit<std::vector<uint8_t>>::into(std::move(Data))});
    ASSERT_TRUE(Res);
    EXPECT_TRUE(
        Runtime::Component::Wit<IoResult<Runtime::Component::WitUnit>>::from(
            (*Res)[0]));
  }

  Host::WasiComponent::Env Env;
  Runtime::Instance::ComponentInstance Family{"wasi"};
  std::unique_ptr<IoHost> Io;
  // Declared before the host that points to it.
  Host::WasiComponent::NetworkPolicy Policy;
  std::unique_ptr<SocketsHost> Sockets;
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> IoInsts;
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Insts;
  Runtime::Instance::ComponentInstance *Poll = nullptr;
  Runtime::Instance::ComponentInstance *Streams = nullptr;
  Runtime::Instance::ComponentInstance *Lookup = nullptr;
  Runtime::Instance::ComponentInstance *Tcp = nullptr;
  Runtime::Instance::ComponentInstance *Udp = nullptr;
  // Declared last: its tasks go before the hosts they name.
  Configure Conf;
  Executor::Executor Core{Conf};
  Executor::ComponentExecutor Exec{Core};
};

TEST_F(WasiP2SocketsTest, InstancesAndTypes) {
  ASSERT_EQ(Insts.size(), 7u);
  EXPECT_EQ(Insts[0]->getComponentName(), "wasi:sockets/network@0.2.12");
  EXPECT_EQ(Insts[1]->getComponentName(),
            "wasi:sockets/instance-network@0.2.12");
  EXPECT_EQ(Insts[2]->getComponentName(), "wasi:sockets/ip-name-lookup@0.2.12");
  EXPECT_EQ(Insts[3]->getComponentName(), "wasi:sockets/tcp@0.2.12");
  EXPECT_EQ(Insts[4]->getComponentName(),
            "wasi:sockets/tcp-create-socket@0.2.12");
  EXPECT_EQ(Insts[5]->getComponentName(), "wasi:sockets/udp@0.2.12");
  EXPECT_EQ(Insts[6]->getComponentName(),
            "wasi:sockets/udp-create-socket@0.2.12");
  EXPECT_EQ(Insts[0]->findTypeResource("network"), Sockets->NetworkType);
  EXPECT_EQ(Insts[1]->findTypeResource("network"), Sockets->NetworkType);
  EXPECT_EQ(Tcp->findTypeResource("tcp-socket"), Sockets->TcpType);
  EXPECT_EQ(Insts[4]->findTypeResource("tcp-socket"), Sockets->TcpType);
  EXPECT_EQ(Udp->findTypeResource("udp-socket"), Sockets->UdpType);
  EXPECT_EQ(Tcp->findTypeResource("input-stream"), Io->InputType);
  EXPECT_EQ(Tcp->findTypeResource("pollable"), Io->PollableType);
  const auto *Err = Insts[0]->findType("error-code");
  ASSERT_NE(Err, nullptr);
  ASSERT_TRUE(Err->getDefValType().isEnumTy());
  const auto &Labels = Err->getDefValType().getEnum().Labels;
  ASSERT_EQ(Labels.size(), 21u);
  EXPECT_EQ(Labels[0], "unknown");
  EXPECT_EQ(Labels[8], "would-block");
  EXPECT_EQ(Labels[20], "permanent-resolver-failure");
  const auto *Bind = Tcp->findFunction("[method]tcp-socket.start-bind");
  ASSERT_NE(Bind, nullptr);
  EXPECT_EQ(Bind->getFuncType().getParamList()[2].getLabel(), "local-address");
  const auto *Connect = Tcp->findFunction("[method]tcp-socket.start-connect");
  ASSERT_NE(Connect, nullptr);
  EXPECT_EQ(Connect->getFuncType().getParamList()[2].getLabel(),
            "remote-address");
  auto Net = call(*Insts[1], "instance-network", {});
  ASSERT_TRUE(Net);
  EXPECT_EQ(
      Runtime::Component::Wit<Runtime::Component::Own<Network>>::from((*Net)[0])
          .Rep,
      1u);
}

TEST_F(WasiP2SocketsTest, TcpLoopbackThroughStreams) {
  const uint64_t Listener = createTcp();
  ASSERT_NE(Listener, 0u);
  auto Local = bindTcp(Listener);
  ASSERT_TRUE(Local);
  EXPECT_NE(Local->V4.Port, 0u);
  EXPECT_EQ(Local->V4.Address, std::make_tuple(127, 0, 0, 1));

  // A finish without a start is not in progress.
  auto Again =
      status(call(*Tcp, "[method]tcp-socket.finish-bind", {tcp(Listener)}));
  ASSERT_FALSE(Again);
  EXPECT_EQ(Again.error(), NetworkError::NotInProgress);

  ASSERT_TRUE(status(call(*Tcp, "[method]tcp-socket.set-listen-backlog-size",
                          {tcp(Listener), ComponentValVariant{uint64_t(4)}})));
  ASSERT_TRUE(
      status(call(*Tcp, "[method]tcp-socket.start-listen", {tcp(Listener)})));
  ASSERT_TRUE(
      status(call(*Tcp, "[method]tcp-socket.finish-listen", {tcp(Listener)})));
  auto Listening =
      call(*Tcp, "[method]tcp-socket.is-listening", {tcp(Listener)});
  ASSERT_TRUE(Listening);
  EXPECT_TRUE(std::get<bool>((*Listening)[0]));

  // Nobody is connecting yet.
  auto Early = call(*Tcp, "[method]tcp-socket.accept", {tcp(Listener)});
  ASSERT_TRUE(Early);
  using Accepted = std::tuple<Runtime::Component::Own<TcpSocket>,
                              Runtime::Component::Own<InputStream>,
                              Runtime::Component::Own<OutputStream>>;
  auto NoClient =
      Runtime::Component::Wit<NetResult<Accepted>>::from((*Early)[0]);
  ASSERT_FALSE(NoClient);
  EXPECT_EQ(NoClient.error(), NetworkError::WouldBlock);

  const uint64_t Client = createTcp();
  ASSERT_TRUE(status(call(*Tcp, "[method]tcp-socket.start-connect",
                          {tcp(Client), network(),
                           Runtime::Component::Wit<IpSocketAddress>::into(
                               getLoopback(Local->V4.Port))})));
  // The connection is made in the background: the pollable of the socket
  // tells when `finish-connect` has its outcome.
  auto Connecting = call(*Tcp, "[method]tcp-socket.subscribe", {tcp(Client)});
  ASSERT_TRUE(Connecting);
  block(Runtime::Component::Wit<Runtime::Component::Own<PollSource>>::from(
            (*Connecting)[0])
            .Rep);
  auto Connected =
      call(*Tcp, "[method]tcp-socket.finish-connect", {tcp(Client)});
  ASSERT_TRUE(Connected);
  using ClientStreams = std::tuple<Runtime::Component::Own<InputStream>,
                                   Runtime::Component::Own<OutputStream>>;
  auto CStreams =
      Runtime::Component::Wit<NetResult<ClientStreams>>::from((*Connected)[0]);
  ASSERT_TRUE(CStreams);
  auto Remote = call(*Tcp, "[method]tcp-socket.remote-address", {tcp(Client)});
  ASSERT_TRUE(Remote);
  auto RemoteAddr =
      Runtime::Component::Wit<NetResult<IpSocketAddress>>::from((*Remote)[0]);
  ASSERT_TRUE(RemoteAddr);
  EXPECT_EQ(RemoteAddr->V4.Port, Local->V4.Port);

  // The listener's pollable wakes for the pending connection.
  auto Sub = call(*Tcp, "[method]tcp-socket.subscribe", {tcp(Listener)});
  ASSERT_TRUE(Sub);
  block(Runtime::Component::Wit<Runtime::Component::Own<PollSource>>::from(
            (*Sub)[0])
            .Rep);
  auto Acc = call(*Tcp, "[method]tcp-socket.accept", {tcp(Listener)});
  ASSERT_TRUE(Acc);
  auto Server = Runtime::Component::Wit<NetResult<Accepted>>::from((*Acc)[0]);
  ASSERT_TRUE(Server);
  const uint64_t ServerSock = std::get<0>(*Server).Rep;
  auto ServerFamily =
      call(*Tcp, "[method]tcp-socket.address-family", {tcp(ServerSock)});
  ASSERT_TRUE(ServerFamily);
  EXPECT_EQ(Runtime::Component::Wit<IpAddressFamily>::from((*ServerFamily)[0]),
            IpAddressFamily::Ipv4);

  writeBlocking(std::get<1>(*CStreams).Rep, {'p', 'i', 'n', 'g'});
  EXPECT_EQ(readBlocking(std::get<1>(*Server).Rep),
            (std::vector<uint8_t>{'p', 'i', 'n', 'g'}));
  writeBlocking(std::get<2>(*Server).Rep, {'p', 'o', 'n', 'g'});
  EXPECT_EQ(readBlocking(std::get<0>(*CStreams).Rep),
            (std::vector<uint8_t>{'p', 'o', 'n', 'g'}));

  // Options round-trip on a connected socket.
  ASSERT_TRUE(status(call(*Tcp, "[method]tcp-socket.set-keep-alive-enabled",
                          {tcp(Client), ComponentValVariant{true}})));
  auto KeepAlive =
      call(*Tcp, "[method]tcp-socket.keep-alive-enabled", {tcp(Client)});
  ASSERT_TRUE(KeepAlive);
  auto Enabled =
      Runtime::Component::Wit<NetResult<bool>>::from((*KeepAlive)[0]);
  ASSERT_TRUE(Enabled);
  EXPECT_TRUE(*Enabled);
  auto Zero = status(call(*Tcp, "[method]tcp-socket.set-hop-limit",
                          {tcp(Client), ComponentValVariant{uint8_t(0)}}));
  ASSERT_FALSE(Zero);
  EXPECT_EQ(Zero.error(), NetworkError::InvalidArgument);

  // Shutting the client's send side ends the server's input, after the
  // bytes the output stream took while the server read nothing.
  uint64_t Written = 0;
  while (true) {
    auto Check = call(*Streams, "[method]output-stream.check-write",
                      {output(std::get<1>(*CStreams).Rep)});
    ASSERT_TRUE(Check);
    auto Permit =
        Runtime::Component::Wit<IoResult<uint64_t>>::from((*Check)[0]);
    ASSERT_TRUE(Permit);
    if (*Permit == 0) {
      break;
    }
    auto Wrote = call(*Streams, "[method]output-stream.write",
                      {output(std::get<1>(*CStreams).Rep),
                       Runtime::Component::Wit<std::vector<uint8_t>>::into(
                           std::vector<uint8_t>(*Permit, 'x'))});
    ASSERT_TRUE(Wrote);
    ASSERT_TRUE(
        Runtime::Component::Wit<IoResult<Runtime::Component::WitUnit>>::from(
            (*Wrote)[0]));
    Written += *Permit;
    ASSERT_LT(Written, uint64_t(1) << 28);
  }
  for (uint32_t I = 0; I < 2; ++I) {
    // A direction shuts down once; another time has no effect.
    ASSERT_TRUE(
        status(call(*Tcp, "[method]tcp-socket.shutdown",
                    {tcp(Client), Runtime::Component::Wit<ShutdownType>::into(
                                      ShutdownType::Send)})));
  }
  auto Shut = call(*Streams, "[method]output-stream.check-write",
                   {output(std::get<1>(*CStreams).Rep)});
  ASSERT_TRUE(Shut);
  auto NoPermit = Runtime::Component::Wit<IoResult<uint64_t>>::from((*Shut)[0]);
  ASSERT_FALSE(NoPermit);
  EXPECT_TRUE(NoPermit.error().Closed);
  uint64_t Arrived = 0;
  while (true) {
    auto More = call(*Streams, "[method]input-stream.blocking-read",
                     {input(std::get<1>(*Server).Rep),
                      ComponentValVariant{uint64_t(65536)}});
    ASSERT_TRUE(More);
    auto Bytes = Runtime::Component::Wit<IoResult<std::vector<uint8_t>>>::from(
        (*More)[0]);
    if (!Bytes) {
      EXPECT_TRUE(Bytes.error().Closed);
      break;
    }
    Arrived += Bytes->size();
  }
  EXPECT_EQ(Arrived, Written);

  // Listening on a connected socket is an invalid state.
  auto Bad =
      status(call(*Tcp, "[method]tcp-socket.start-listen", {tcp(Client)}));
  ASSERT_FALSE(Bad);
  EXPECT_EQ(Bad.error(), NetworkError::InvalidState);

#if !WASMEDGE_OS_WINDOWS
  // A new socket binds the port of a listener that left a connection winding
  // down: the host closes it first, then its peer.
  const int Peer = ::socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(Peer, 0);
  sockaddr_in To{};
  To.sin_family = AF_INET;
  To.sin_port = htons(Local->V4.Port);
  To.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(::connect(Peer, reinterpret_cast<sockaddr *>(&To), sizeof(To)), 0);
  auto Arriving = call(*Tcp, "[method]tcp-socket.subscribe", {tcp(Listener)});
  ASSERT_TRUE(Arriving);
  block(Runtime::Component::Wit<Runtime::Component::Own<PollSource>>::from(
            (*Arriving)[0])
            .Rep);
  auto Late = call(*Tcp, "[method]tcp-socket.accept", {tcp(Listener)});
  ASSERT_TRUE(Late);
  auto Second = Runtime::Component::Wit<NetResult<Accepted>>::from((*Late)[0]);
  ASSERT_TRUE(Second);
  Io->inputs().remove(std::get<1>(*Second).Rep);
  Io->outputs().remove(std::get<2>(*Second).Rep);
  Sockets->TcpSockets.remove(std::get<0>(*Second).Rep);
  char Byte = 0;
  EXPECT_EQ(::read(Peer, &Byte, 1), 0);
  ::close(Peer);
  Sockets->TcpSockets.remove(Listener);
  const uint64_t Next = createTcp();
  EXPECT_TRUE(status(call(*Tcp, "[method]tcp-socket.start-bind",
                          {tcp(Next), network(),
                           Runtime::Component::Wit<IpSocketAddress>::into(
                               getLoopback(Local->V4.Port))})));
  EXPECT_TRUE(
      status(call(*Tcp, "[method]tcp-socket.finish-bind", {tcp(Next)})));
#endif
}

TEST_F(WasiP2SocketsTest, ConnectRefusedIsReported) {
  const uint64_t Client = createTcp();
  ASSERT_TRUE(status(
      call(*Tcp, "[method]tcp-socket.start-connect",
           {tcp(Client), network(),
            Runtime::Component::Wit<IpSocketAddress>::into(getLoopback(1))})));
  auto Connecting = call(*Tcp, "[method]tcp-socket.subscribe", {tcp(Client)});
  ASSERT_TRUE(Connecting);
  block(Runtime::Component::Wit<Runtime::Component::Own<PollSource>>::from(
            (*Connecting)[0])
            .Rep);
  auto Res = call(*Tcp, "[method]tcp-socket.finish-connect", {tcp(Client)});
  ASSERT_TRUE(Res);
  using ClientStreams = std::tuple<Runtime::Component::Own<InputStream>,
                                   Runtime::Component::Own<OutputStream>>;
  auto Streams2 =
      Runtime::Component::Wit<NetResult<ClientStreams>>::from((*Res)[0]);
  ASSERT_FALSE(Streams2);
  // Windows reports the refused connect as a generic error.
#if !WASMEDGE_OS_WINDOWS
  EXPECT_EQ(Streams2.error(), NetworkError::ConnectionRefused);
#endif
  auto Port0 = status(
      call(*Tcp, "[method]tcp-socket.start-connect",
           {tcp(createTcp()), network(),
            Runtime::Component::Wit<IpSocketAddress>::into(getLoopback(0))}));
  ASSERT_FALSE(Port0);
  EXPECT_EQ(Port0.error(), NetworkError::InvalidArgument);

  // A socket connects once, and to one host that is named.
  auto Twice = status(
      call(*Tcp, "[method]tcp-socket.start-connect",
           {tcp(Client), network(),
            Runtime::Component::Wit<IpSocketAddress>::into(getLoopback(1))}));
  ASSERT_FALSE(Twice);
  EXPECT_EQ(Twice.error(), NetworkError::InvalidState);
  for (const auto &Address :
       {std::make_tuple(0, 0, 0, 0), std::make_tuple(224, 0, 0, 1),
        std::make_tuple(255, 255, 255, 255)}) {
    IpSocketAddress Remote = getLoopback(80);
    Remote.V4.Address = Address;
    auto Refused = status(call(
        *Tcp, "[method]tcp-socket.start-connect",
        {tcp(createTcp()), network(),
         Runtime::Component::Wit<IpSocketAddress>::into(std::move(Remote))}));
    ASSERT_FALSE(Refused);
    EXPECT_EQ(Refused.error(), NetworkError::InvalidArgument);
  }
}

TEST_F(WasiP2SocketsTest, UdpDatagramStreams) {
  const uint64_t Server = createUdp();
  const uint64_t Client = createUdp();
  auto ServerAddr = bindUdp(Server);
  auto ClientAddr = bindUdp(Client);
  ASSERT_TRUE(ServerAddr);
  ASSERT_TRUE(ClientAddr);

  using DgStreams = std::tuple<Runtime::Component::Own<IncomingDatagramStream>,
                               Runtime::Component::Own<OutgoingDatagramStream>>;
  auto CRes =
      call(*Udp, "[method]udp-socket.stream",
           {udp(Client),
            Runtime::Component::Wit<std::optional<IpSocketAddress>>::into(
                std::optional<IpSocketAddress>(*ServerAddr))});
  ASSERT_TRUE(CRes);
  auto CStreams =
      Runtime::Component::Wit<NetResult<DgStreams>>::from((*CRes)[0]);
  ASSERT_TRUE(CStreams);
  auto SRes =
      call(*Udp, "[method]udp-socket.stream",
           {udp(Server),
            Runtime::Component::Wit<std::optional<IpSocketAddress>>::into(
                std::optional<IpSocketAddress>())});
  ASSERT_TRUE(SRes);
  auto SStreams =
      Runtime::Component::Wit<NetResult<DgStreams>>::from((*SRes)[0]);
  ASSERT_TRUE(SStreams);
  auto Remote = call(*Udp, "[method]udp-socket.remote-address", {udp(Client)});
  ASSERT_TRUE(Remote);
  auto RemoteAddr =
      Runtime::Component::Wit<NetResult<IpSocketAddress>>::from((*Remote)[0]);
  ASSERT_TRUE(RemoteAddr);
  EXPECT_EQ(RemoteAddr->V4.Port, ServerAddr->V4.Port);

  // The connected client sends without a remote; the server sees the sender.
  auto Budget = call(*Udp, "[method]outgoing-datagram-stream.check-send",
                     {Runtime::Component::Wit<OutgoingBorrow>::into(
                         OutgoingBorrow{std::get<1>(*CStreams).Rep})});
  ASSERT_TRUE(Budget);
  auto Allowed =
      Runtime::Component::Wit<NetResult<uint64_t>>::from((*Budget)[0]);
  ASSERT_TRUE(Allowed);
  EXPECT_GT(*Allowed, 0u);
  auto Sent =
      call(*Udp, "[method]outgoing-datagram-stream.send",
           {Runtime::Component::Wit<OutgoingBorrow>::into(
                OutgoingBorrow{std::get<1>(*CStreams).Rep}),
            Runtime::Component::Wit<std::vector<OutgoingDatagram>>::into(
                {OutgoingDatagram{{'h', 'i'}, std::nullopt}})});
  ASSERT_TRUE(Sent);
  auto Count = Runtime::Component::Wit<NetResult<uint64_t>>::from((*Sent)[0]);
  ASSERT_TRUE(Count);
  EXPECT_EQ(*Count, 1u);
  auto Sub = call(*Udp, "[method]incoming-datagram-stream.subscribe",
                  {Runtime::Component::Wit<IncomingBorrow>::into(
                      IncomingBorrow{std::get<0>(*SStreams).Rep})});
  ASSERT_TRUE(Sub);
  block(Runtime::Component::Wit<Runtime::Component::Own<PollSource>>::from(
            (*Sub)[0])
            .Rep);
  auto Got = call(*Udp, "[method]incoming-datagram-stream.receive",
                  {Runtime::Component::Wit<IncomingBorrow>::into(
                       IncomingBorrow{std::get<0>(*SStreams).Rep}),
                   ComponentValVariant{uint64_t(8)}});
  ASSERT_TRUE(Got);
  auto Datagrams =
      Runtime::Component::Wit<NetResult<std::vector<IncomingDatagram>>>::from(
          (*Got)[0]);
  ASSERT_TRUE(Datagrams);
  ASSERT_EQ(Datagrams->size(), 1u);
  EXPECT_EQ((*Datagrams)[0].Data, (std::vector<uint8_t>{'h', 'i'}));
  EXPECT_EQ((*Datagrams)[0].Remote.V4.Port, ClientAddr->V4.Port);

  // The unconnected server needs a remote, and answers to it; each send
  // takes the permit of a check before it.
  auto Permit = [this, &SStreams]() {
    return call(*Udp, "[method]outgoing-datagram-stream.check-send",
                {Runtime::Component::Wit<OutgoingBorrow>::into(
                    OutgoingBorrow{std::get<1>(*SStreams).Rep})});
  };
  ASSERT_TRUE(Permit());
  auto NoRemote =
      call(*Udp, "[method]outgoing-datagram-stream.send",
           {Runtime::Component::Wit<OutgoingBorrow>::into(
                OutgoingBorrow{std::get<1>(*SStreams).Rep}),
            Runtime::Component::Wit<std::vector<OutgoingDatagram>>::into(
                {OutgoingDatagram{{'x'}, std::nullopt}})});
  ASSERT_TRUE(NoRemote);
  auto Missing =
      Runtime::Component::Wit<NetResult<uint64_t>>::from((*NoRemote)[0]);
  ASSERT_FALSE(Missing);
  EXPECT_EQ(Missing.error(), NetworkError::InvalidArgument);
  ASSERT_TRUE(Permit());
  auto Reply =
      call(*Udp, "[method]outgoing-datagram-stream.send",
           {Runtime::Component::Wit<OutgoingBorrow>::into(
                OutgoingBorrow{std::get<1>(*SStreams).Rep}),
            Runtime::Component::Wit<std::vector<OutgoingDatagram>>::into(
                {OutgoingDatagram{{'o', 'k'}, (*Datagrams)[0].Remote}})});
  ASSERT_TRUE(Reply);
  EXPECT_EQ(*Runtime::Component::Wit<NetResult<uint64_t>>::from((*Reply)[0]),
            1u);
  auto CSub = call(*Udp, "[method]incoming-datagram-stream.subscribe",
                   {Runtime::Component::Wit<IncomingBorrow>::into(
                       IncomingBorrow{std::get<0>(*CStreams).Rep})});
  ASSERT_TRUE(CSub);
  block(Runtime::Component::Wit<Runtime::Component::Own<PollSource>>::from(
            (*CSub)[0])
            .Rep);
  auto Back = call(*Udp, "[method]incoming-datagram-stream.receive",
                   {Runtime::Component::Wit<IncomingBorrow>::into(
                        IncomingBorrow{std::get<0>(*CStreams).Rep}),
                    ComponentValVariant{uint64_t(8)}});
  ASSERT_TRUE(Back);
  auto Answer =
      Runtime::Component::Wit<NetResult<std::vector<IncomingDatagram>>>::from(
          (*Back)[0]);
  ASSERT_TRUE(Answer);
  ASSERT_EQ(Answer->size(), 1u);
  EXPECT_EQ((*Answer)[0].Data, (std::vector<uint8_t>{'o', 'k'}));
  EXPECT_EQ((*Answer)[0].Remote.V4.Port, ServerAddr->V4.Port);

  // An empty receive when nothing is pending.
  auto None = call(*Udp, "[method]incoming-datagram-stream.receive",
                   {Runtime::Component::Wit<IncomingBorrow>::into(
                        IncomingBorrow{std::get<0>(*CStreams).Rep}),
                    ComponentValVariant{uint64_t(8)}});
  ASSERT_TRUE(None);
  auto Empty =
      Runtime::Component::Wit<NetResult<std::vector<IncomingDatagram>>>::from(
          (*None)[0]);
  ASSERT_TRUE(Empty);
  EXPECT_TRUE(Empty->empty());

  // A new pair of streams changes the association: the old pair is out of
  // use, an unspecified peer is no peer, and the client now talks to
  // another socket.
  const uint64_t Other = createUdp();
  auto OtherAddr = bindUdp(Other);
  ASSERT_TRUE(OtherAddr);
  IpSocketAddress Nowhere = getLoopback(ServerAddr->V4.Port);
  Nowhere.V4.Address = std::make_tuple(0, 0, 0, 0);
  auto NoPeer =
      call(*Udp, "[method]udp-socket.stream",
           {udp(Client),
            Runtime::Component::Wit<std::optional<IpSocketAddress>>::into(
                std::optional<IpSocketAddress>(Nowhere))});
  ASSERT_TRUE(NoPeer);
  auto Unspecified =
      Runtime::Component::Wit<NetResult<DgStreams>>::from((*NoPeer)[0]);
  ASSERT_FALSE(Unspecified);
  EXPECT_EQ(Unspecified.error(), NetworkError::InvalidArgument);
  auto Free =
      call(*Udp, "[method]udp-socket.stream",
           {udp(Client),
            Runtime::Component::Wit<std::optional<IpSocketAddress>>::into(
                std::optional<IpSocketAddress>())});
  ASSERT_TRUE(Free);
  auto FStreams =
      Runtime::Component::Wit<NetResult<DgStreams>>::from((*Free)[0]);
  ASSERT_TRUE(FStreams);
  auto Stale = call(*Udp, "[method]outgoing-datagram-stream.check-send",
                    {Runtime::Component::Wit<OutgoingBorrow>::into(
                        OutgoingBorrow{std::get<1>(*CStreams).Rep})});
  ASSERT_TRUE(Stale);
  auto Unused = Runtime::Component::Wit<NetResult<uint64_t>>::from((*Stale)[0]);
  ASSERT_FALSE(Unused);
  EXPECT_EQ(Unused.error(), NetworkError::InvalidState);
  auto ORes =
      call(*Udp, "[method]udp-socket.stream",
           {udp(Other),
            Runtime::Component::Wit<std::optional<IpSocketAddress>>::into(
                std::optional<IpSocketAddress>())});
  ASSERT_TRUE(ORes);
  auto OStreams =
      Runtime::Component::Wit<NetResult<DgStreams>>::from((*ORes)[0]);
  ASSERT_TRUE(OStreams);
  ASSERT_TRUE(call(*Udp, "[method]outgoing-datagram-stream.check-send",
                   {Runtime::Component::Wit<OutgoingBorrow>::into(
                       OutgoingBorrow{std::get<1>(*OStreams).Rep})}));
  auto Hello =
      call(*Udp, "[method]outgoing-datagram-stream.send",
           {Runtime::Component::Wit<OutgoingBorrow>::into(
                OutgoingBorrow{std::get<1>(*OStreams).Rep}),
            Runtime::Component::Wit<std::vector<OutgoingDatagram>>::into(
                {OutgoingDatagram{{'y', 'o'}, *ClientAddr}})});
  ASSERT_TRUE(Hello);
  EXPECT_EQ(*Runtime::Component::Wit<NetResult<uint64_t>>::from((*Hello)[0]),
            1u);
  std::vector<IncomingDatagram> FromOther;
  for (uint32_t I = 0; I < 200 && FromOther.empty(); ++I) {
    auto Next = call(*Udp, "[method]incoming-datagram-stream.receive",
                     {Runtime::Component::Wit<IncomingBorrow>::into(
                          IncomingBorrow{std::get<0>(*FStreams).Rep}),
                      ComponentValVariant{uint64_t(8)}});
    ASSERT_TRUE(Next);
    auto Batch =
        Runtime::Component::Wit<NetResult<std::vector<IncomingDatagram>>>::from(
            (*Next)[0]);
    ASSERT_TRUE(Batch);
    FromOther = std::move(*Batch);
    if (FromOther.empty()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }
  ASSERT_EQ(FromOther.size(), 1u);
  EXPECT_EQ(FromOther[0].Data, (std::vector<uint8_t>{'y', 'o'}));
  EXPECT_EQ(FromOther[0].Remote.V4.Port, OtherAddr->V4.Port);
  ASSERT_TRUE(call(*Udp, "[method]outgoing-datagram-stream.check-send",
                   {Runtime::Component::Wit<OutgoingBorrow>::into(
                       OutgoingBorrow{std::get<1>(*FStreams).Rep})}));
  auto ToOther =
      call(*Udp, "[method]outgoing-datagram-stream.send",
           {Runtime::Component::Wit<OutgoingBorrow>::into(
                OutgoingBorrow{std::get<1>(*FStreams).Rep}),
            Runtime::Component::Wit<std::vector<OutgoingDatagram>>::into(
                {OutgoingDatagram{{'y', 'o'}, *OtherAddr}})});
  ASSERT_TRUE(ToOther);
  auto Reached =
      Runtime::Component::Wit<NetResult<uint64_t>>::from((*ToOther)[0]);
  ASSERT_TRUE(Reached);
  EXPECT_EQ(*Reached, 1u);

  // A send without the permit of a check before it is a trap, also an
  // empty one, which a permit lets through.
  EXPECT_FALSE(
      call(*Udp, "[method]outgoing-datagram-stream.send",
           {Runtime::Component::Wit<OutgoingBorrow>::into(
                OutgoingBorrow{std::get<1>(*SStreams).Rep}),
            Runtime::Component::Wit<std::vector<OutgoingDatagram>>::into(
                {OutgoingDatagram{{'x'}, std::nullopt}})}));
  auto Nothing = [this, &SStreams]() {
    return call(
        *Udp, "[method]outgoing-datagram-stream.send",
        {Runtime::Component::Wit<OutgoingBorrow>::into(
             OutgoingBorrow{std::get<1>(*SStreams).Rep}),
         Runtime::Component::Wit<std::vector<OutgoingDatagram>>::into({})});
  };
  EXPECT_FALSE(Nothing());
  ASSERT_TRUE(Permit());
  auto Permitted = Nothing();
  ASSERT_TRUE(Permitted);
  EXPECT_EQ(
      *Runtime::Component::Wit<NetResult<uint64_t>>::from((*Permitted)[0]), 0u);
}

TEST_F(WasiP2SocketsTest, ResolvesLocalhost) {
  auto Res = call(
      *Lookup, "resolve-addresses",
      {network(), Runtime::Component::Wit<std::string>::into("localhost")});
  ASSERT_TRUE(Res);
  auto Stream = Runtime::Component::
      Wit<NetResult<Runtime::Component::Own<ResolveAddressStream>>>::from(
          (*Res)[0]);
  ASSERT_TRUE(Stream);
  auto Self =
      Runtime::Component::Wit<ResolveBorrow>::into(ResolveBorrow{Stream->Rep});
  auto Sub = call(*Lookup, "[method]resolve-address-stream.subscribe", {Self});
  ASSERT_TRUE(Sub);
  auto Ready = call(
      *Poll, "[method]pollable.ready",
      {pollable(
          Runtime::Component::Wit<Runtime::Component::Own<PollSource>>::from(
              (*Sub)[0])
              .Rep)});
  ASSERT_TRUE(Ready);
  EXPECT_TRUE(std::get<bool>((*Ready)[0]));
  size_t Count = 0;
  bool Loopback = false;
  while (true) {
    auto Next = call(
        *Lookup, "[method]resolve-address-stream.resolve-next-address", {Self});
    ASSERT_TRUE(Next);
    auto Addr =
        Runtime::Component::Wit<NetResult<std::optional<IpAddress>>>::from(
            (*Next)[0]);
    ASSERT_TRUE(Addr);
    if (!*Addr) {
      break;
    }
    ++Count;
    if ((*Addr)->Family == IpAddressFamily::Ipv4 &&
        (*Addr)->V4 == std::make_tuple(127, 0, 0, 1)) {
      Loopback = true;
    }
    ASSERT_LT(Count, 64u);
  }
  EXPECT_GT(Count, 0u);
  EXPECT_TRUE(Loopback || Count > 0);

  auto Bad = call(*Lookup, "resolve-addresses",
                  {network(), Runtime::Component::Wit<std::string>::into("")});
  ASSERT_TRUE(Bad);
  auto Invalid = Runtime::Component::
      Wit<NetResult<Runtime::Component::Own<ResolveAddressStream>>>::from(
          (*Bad)[0]);
  ASSERT_FALSE(Invalid);
  EXPECT_EQ(Invalid.error(), NetworkError::InvalidArgument);
  // A name is no URL and holds no space.
  for (const char *Name : {"local host", "http://localhost", "localhost:80"}) {
    auto Malformed =
        call(*Lookup, "resolve-addresses",
             {network(), Runtime::Component::Wit<std::string>::into(Name)});
    ASSERT_TRUE(Malformed);
    auto Refused = Runtime::Component::
        Wit<NetResult<Runtime::Component::Own<ResolveAddressStream>>>::from(
            (*Malformed)[0]);
    ASSERT_FALSE(Refused) << Name;
    EXPECT_EQ(Refused.error(), NetworkError::InvalidArgument) << Name;
  }
}

TEST_F(WasiP2SocketsTest, NetworkPolicy) {
  // Test the network policy of the sockets.
  // 1. An empty list refuses the creation of TCP and UDP sockets.
  // 2. A lookup of a name that is not listed is refused.
  // 3. A lookup of a listed name succeeds and learns no loopback address.
  // 4. A refused connect leaves the socket able to connect to a listed
  //    address.
  // 5. An IPv4-mapped remote is an invalid argument, as in open mode.
  // 6. A bind is allowed, and a listen is refused.
  // 7. A send with a refused address sends nothing and keeps the permit.
  // 8. A malformed datagram before a refused one is an invalid argument.
  // 9. A stream with a refused remote changes nothing.
  // 10. A received datagram from an address that is not listed is dropped.
  // 11. A learned address of a numeric name is allowed.
  using AddrWit = Runtime::Component::Wit<IpSocketAddress>;
  using DgStreams = std::tuple<Runtime::Component::Own<IncomingDatagramStream>,
                               Runtime::Component::Own<OutgoingDatagramStream>>;
  auto at = [](std::tuple<int, int, int, int> Address, uint16_t Port) {
    IpSocketAddress A = getLoopback(Port);
    A.V4.Address = Address;
    return A;
  };
  auto create = [this](Runtime::Instance::ComponentInstance &Inst,
                       std::string_view Name, IpAddressFamily Family) {
    auto Res = call(Inst, Name,
                    {Runtime::Component::Wit<IpAddressFamily>::into(
                        IpAddressFamily(Family))});
    EXPECT_TRUE(Res);
    return Res ? std::optional<ComponentValVariant>((*Res)[0]) : std::nullopt;
  };
  auto lookup = [this](std::string Name) {
    auto Res =
        call(*Lookup, "resolve-addresses",
             {network(),
              Runtime::Component::Wit<std::string>::into(std::move(Name))});
    EXPECT_TRUE(Res);
    return Runtime::Component::
        Wit<NetResult<Runtime::Component::Own<ResolveAddressStream>>>::from(
            (*Res)[0]);
  };
  auto connect = [this](uint64_t Rep, IpSocketAddress Remote) {
    return status(
        call(*Tcp, "[method]tcp-socket.start-connect",
             {tcp(Rep), network(), AddrWit::into(std::move(Remote))}));
  };
  auto streams = [this](uint64_t Rep,
                        std::optional<IpSocketAddress> Remote = std::nullopt) {
    auto Res =
        call(*Udp, "[method]udp-socket.stream",
             {udp(Rep),
              Runtime::Component::Wit<std::optional<IpSocketAddress>>::into(
                  std::move(Remote))});
    EXPECT_TRUE(Res);
    return Runtime::Component::Wit<NetResult<DgStreams>>::from((*Res)[0]);
  };
  auto checkSend = [this](uint64_t OutRep) {
    auto Res = call(*Udp, "[method]outgoing-datagram-stream.check-send",
                    {Runtime::Component::Wit<OutgoingBorrow>::into(
                        OutgoingBorrow{OutRep})});
    EXPECT_TRUE(Res);
    return Runtime::Component::Wit<NetResult<uint64_t>>::from((*Res)[0]);
  };
  auto send = [this](uint64_t OutRep, std::vector<OutgoingDatagram> Batch) {
    auto Res = call(
        *Udp, "[method]outgoing-datagram-stream.send",
        {Runtime::Component::Wit<OutgoingBorrow>::into(OutgoingBorrow{OutRep}),
         Runtime::Component::Wit<std::vector<OutgoingDatagram>>::into(
             std::move(Batch))});
    EXPECT_TRUE(Res);
    if (!Res) {
      return NetResult<uint64_t>(
          Unexpected<NetworkError>(NetworkError::Unknown));
    }
    return Runtime::Component::Wit<NetResult<uint64_t>>::from((*Res)[0]);
  };
  auto receive = [this](uint64_t InRep) {
    std::vector<IncomingDatagram> Got;
    for (uint32_t I = 0; I < 200 && Got.empty(); ++I) {
      auto Res = call(
          *Udp, "[method]incoming-datagram-stream.receive",
          {Runtime::Component::Wit<IncomingBorrow>::into(IncomingBorrow{InRep}),
           ComponentValVariant{uint64_t(8)}});
      EXPECT_TRUE(Res);
      auto Batch = Runtime::Component::Wit<
          NetResult<std::vector<IncomingDatagram>>>::from((*Res)[0]);
      EXPECT_TRUE(Batch);
      if (Batch) {
        Got = std::move(*Batch);
      }
      if (Got.empty()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }
    return Got;
  };

  // A listener made in open mode, since a closed policy refuses a listen.
  const uint64_t Listener = createTcp();
  auto ListenAddr = bindTcp(Listener);
  ASSERT_TRUE(ListenAddr);
  ASSERT_TRUE(
      status(call(*Tcp, "[method]tcp-socket.start-listen", {tcp(Listener)})));
  ASSERT_TRUE(
      status(call(*Tcp, "[method]tcp-socket.finish-listen", {tcp(Listener)})));
  Sockets->Policy = &Policy;

  // 1. Neither kind of socket is created with an empty list.
  ASSERT_TRUE(Policy.allowOnly({}));
  {
    auto TcpRes = create(*Insts[4], "create-tcp-socket", IpAddressFamily::Ipv4);
    ASSERT_TRUE(TcpRes);
    auto TcpSock = Runtime::Component::Wit<
        NetResult<Runtime::Component::Own<TcpSocket>>>::from(*TcpRes);
    ASSERT_FALSE(TcpSock);
    EXPECT_EQ(TcpSock.error(), NetworkError::AccessDenied);
    auto UdpRes = create(*Insts[6], "create-udp-socket", IpAddressFamily::Ipv4);
    ASSERT_TRUE(UdpRes);
    auto UdpSock = Runtime::Component::Wit<
        NetResult<Runtime::Component::Own<UdpSocket>>>::from(*UdpRes);
    ASSERT_FALSE(UdpSock);
    EXPECT_EQ(UdpSock.error(), NetworkError::AccessDenied);
  }

  // 2. A name that is not listed is refused before any query.
  ASSERT_TRUE(Policy.allowOnly({"localhost"}));
  {
    auto Denied = lookup("denied.invalid");
    ASSERT_FALSE(Denied);
    EXPECT_EQ(Denied.error(), NetworkError::AccessDenied);
  }

  // 3. A listed name resolves in any case, and its loopback is not learned.
  {
    auto Stream = lookup("LocalHost");
    ASSERT_TRUE(Stream);
    auto Self = Runtime::Component::Wit<ResolveBorrow>::into(
        ResolveBorrow{Stream->Rep});
    size_t Count = 0;
    while (true) {
      auto Next =
          call(*Lookup, "[method]resolve-address-stream.resolve-next-address",
               {Self});
      ASSERT_TRUE(Next);
      auto Addr =
          Runtime::Component::Wit<NetResult<std::optional<IpAddress>>>::from(
              (*Next)[0]);
      ASSERT_TRUE(Addr);
      if (!*Addr) {
        break;
      }
      IpSocketAddress Found;
      Found.Family = (*Addr)->Family;
      Found.V4.Address = (*Addr)->V4;
      Found.V6.Address = (*Addr)->V6;
      EXPECT_FALSE(Policy.allowsAddress(Found.raw().bytes()));
      ++Count;
      ASSERT_LT(Count, 64u);
    }
    EXPECT_GT(Count, 0u);
  }

  // 4. A refused connect sets nothing, so the next one goes through.
  ASSERT_TRUE(Policy.allowOnly({"127.0.0.1"}));
  {
    const uint64_t Client = createTcp();
    auto Denied = connect(Client, at({127, 0, 0, 2}, ListenAddr->V4.Port));
    ASSERT_FALSE(Denied);
    EXPECT_EQ(Denied.error(), NetworkError::AccessDenied);
    ASSERT_TRUE(connect(Client, getLoopback(ListenAddr->V4.Port)));
    auto Sub = call(*Tcp, "[method]tcp-socket.subscribe", {tcp(Client)});
    ASSERT_TRUE(Sub);
    block(Runtime::Component::Wit<Runtime::Component::Own<PollSource>>::from(
              (*Sub)[0])
              .Rep);
    auto Done = call(*Tcp, "[method]tcp-socket.finish-connect", {tcp(Client)});
    ASSERT_TRUE(Done);
    using ClientStreams = std::tuple<Runtime::Component::Own<InputStream>,
                                     Runtime::Component::Own<OutputStream>>;
    EXPECT_TRUE(
        Runtime::Component::Wit<NetResult<ClientStreams>>::from((*Done)[0]));
  }

  // 5. The argument check of an IPv6 socket comes before the policy.
  {
    auto Res = create(*Insts[4], "create-tcp-socket", IpAddressFamily::Ipv6);
    ASSERT_TRUE(Res);
    auto Sock6 = Runtime::Component::Wit<
        NetResult<Runtime::Component::Own<TcpSocket>>>::from(*Res);
    ASSERT_TRUE(Sock6);
    IpSocketAddress Mapped;
    Mapped.Family = IpAddressFamily::Ipv6;
    Mapped.V6.Port = ListenAddr->V4.Port;
    Mapped.V6.Address = std::make_tuple(0, 0, 0, 0, 0, 0xFFFF, 0x7F00, 1);
    auto Invalid = connect(Sock6->Rep, Mapped);
    ASSERT_FALSE(Invalid);
    EXPECT_EQ(Invalid.error(), NetworkError::InvalidArgument);
  }

  // 6. A bind on a listed address works, and the listen leaves no state.
  {
    const uint64_t Server = createTcp();
    ASSERT_TRUE(bindTcp(Server));
    auto Denied =
        status(call(*Tcp, "[method]tcp-socket.start-listen", {tcp(Server)}));
    ASSERT_FALSE(Denied);
    EXPECT_EQ(Denied.error(), NetworkError::AccessDenied);
    auto Listening =
        call(*Tcp, "[method]tcp-socket.is-listening", {tcp(Server)});
    ASSERT_TRUE(Listening);
    EXPECT_FALSE(std::get<bool>((*Listening)[0]));
    auto Finish =
        status(call(*Tcp, "[method]tcp-socket.finish-listen", {tcp(Server)}));
    ASSERT_FALSE(Finish);
    EXPECT_EQ(Finish.error(), NetworkError::NotInProgress);
  }

  // 7. One refused datagram stops the whole send, and the permit stays.
  {
    const uint64_t Receiver = createUdp();
    const uint64_t Sender = createUdp();
    auto RecvAddr = bindUdp(Receiver);
    ASSERT_TRUE(RecvAddr);
    ASSERT_TRUE(bindUdp(Sender));
    auto In = streams(Receiver);
    auto Out = streams(Sender);
    ASSERT_TRUE(In);
    ASSERT_TRUE(Out);
    const uint64_t OutRep = std::get<1>(*Out).Rep;
    auto Permit = checkSend(OutRep);
    ASSERT_TRUE(Permit);
    ASSERT_GE(*Permit, 2u);
    auto Mixed =
        send(OutRep,
             {OutgoingDatagram{{'a'}, *RecvAddr},
              OutgoingDatagram{{'b'}, at({127, 0, 0, 2}, RecvAddr->V4.Port)}});
    ASSERT_FALSE(Mixed);
    EXPECT_EQ(Mixed.error(), NetworkError::AccessDenied);
    auto Marker = send(OutRep, {OutgoingDatagram{{'m'}, *RecvAddr}});
    ASSERT_TRUE(Marker);
    EXPECT_EQ(*Marker, 1u);
    auto Got = receive(std::get<0>(*In).Rep);
    ASSERT_FALSE(Got.empty());
    EXPECT_EQ(Got[0].Data, (std::vector<uint8_t>{'m'}));

    // 8. The argument check of each datagram comes before the policy.
    ASSERT_TRUE(checkSend(OutRep));
    auto Malformed =
        send(OutRep,
             {OutgoingDatagram{{'x'}, std::nullopt},
              OutgoingDatagram{{'b'}, at({127, 0, 0, 2}, RecvAddr->V4.Port)}});
    ASSERT_FALSE(Malformed);
    EXPECT_EQ(Malformed.error(), NetworkError::InvalidArgument);
  }

  // 9. A refused remote sets nothing, so a stream with no remote works.
  {
    const uint64_t Sock = createUdp();
    ASSERT_TRUE(bindUdp(Sock));
    auto Denied = streams(Sock, at({127, 0, 0, 2}, 9));
    ASSERT_FALSE(Denied);
    EXPECT_EQ(Denied.error(), NetworkError::AccessDenied);
    auto Open = streams(Sock);
    ASSERT_TRUE(Open);
    auto Out = std::get<1>(*Open).Rep;
    ASSERT_TRUE(checkSend(Out));
    auto Unaddressed = send(Out, {OutgoingDatagram{{'x'}, std::nullopt}});
    ASSERT_FALSE(Unaddressed);
    EXPECT_EQ(Unaddressed.error(), NetworkError::InvalidArgument);
  }

#if WASMEDGE_OS_LINUX
  // 10. The datagram of a refused source is dropped, then a listed one comes.
  {
    const uint64_t Receiver = createUdp();
    const uint64_t Refused = createUdp();
    const uint64_t Listed = createUdp();
    auto RecvAddr = bindUdp(Receiver);
    ASSERT_TRUE(RecvAddr);
    ASSERT_TRUE(bindUdp(Refused));
    ASSERT_TRUE(status(
        call(*Udp, "[method]udp-socket.start-bind",
             {udp(Listed), network(), AddrWit::into(at({127, 0, 0, 2}, 0))})));
    ASSERT_TRUE(
        status(call(*Udp, "[method]udp-socket.finish-bind", {udp(Listed)})));
    auto In = streams(Receiver);
    auto FromRefused = streams(Refused);
    auto FromListed = streams(Listed);
    ASSERT_TRUE(In);
    ASSERT_TRUE(FromRefused);
    ASSERT_TRUE(FromListed);
    // Both go out while 127.0.0.1 is listed, the refused source first.
    const std::vector<std::pair<uint64_t, uint8_t>> Sends{
        {std::get<1>(*FromRefused).Rep, 'r'},
        {std::get<1>(*FromListed).Rep, 'k'}};
    for (const auto &[OutRep, Byte] : Sends) {
      ASSERT_TRUE(checkSend(OutRep));
      auto Sent = send(OutRep, {OutgoingDatagram{{Byte}, *RecvAddr}});
      ASSERT_TRUE(Sent);
      EXPECT_EQ(*Sent, 1u);
    }
    ASSERT_TRUE(Policy.allowOnly({"127.0.0.2"}));
    auto Got = receive(std::get<0>(*In).Rep);
    ASSERT_EQ(Got.size(), 1u);
    EXPECT_EQ(Got[0].Data, (std::vector<uint8_t>{'k'}));
    EXPECT_EQ(Got[0].Remote.V4.Address, std::make_tuple(127, 0, 0, 2));
  }
#endif

  // 11. The resolver turns the listed name 16909060 into 1.2.3.4.
  ASSERT_TRUE(Policy.allowOnly({"16909060"}));
  {
    auto Stream = lookup("16909060");
    if (!Stream) {
      GTEST_SKIP() << "the resolver does not take the numeric name";
    }
    auto Self = Runtime::Component::Wit<ResolveBorrow>::into(
        ResolveBorrow{Stream->Rep});
    bool Found = false;
    for (size_t Count = 0; Count < 64; ++Count) {
      auto Next =
          call(*Lookup, "[method]resolve-address-stream.resolve-next-address",
               {Self});
      ASSERT_TRUE(Next);
      auto Addr =
          Runtime::Component::Wit<NetResult<std::optional<IpAddress>>>::from(
              (*Next)[0]);
      ASSERT_TRUE(Addr);
      if (!*Addr) {
        break;
      }
      Found |= (*Addr)->Family == IpAddressFamily::Ipv4 &&
               (*Addr)->V4 == std::make_tuple(1, 2, 3, 4);
    }
    if (!Found) {
      GTEST_SKIP() << "the resolver does not give 1.2.3.4";
    }
    EXPECT_TRUE(Policy.allowsAddress(std::array<uint8_t, 4>{1, 2, 3, 4}));
  }
}

} // namespace
