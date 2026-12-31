// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- test/host/wasi/WasiP2SocketsTest.cpp - wasi:sockets 0.2.12 host ---===//

#include "common/component_variant.h"
#include "common/defines.h"
#include "host/wasi/environ.h"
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
using namespace Host::WasiComponent;
using namespace Host::WasiP2;
using HostTest::call;

IpSocketAddress getLoopback(uint16_t Port) {
  IpSocketAddress A;
  A.Family = IpAddressFamily::Ipv4;
  A.V4 = Ipv4SocketAddress{Port, {127, 0, 0, 1}};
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

  // One executor for the test, as the tasks of one host have.
  Expect<std::vector<ComponentValVariant>>
  call(Runtime::Instance::ComponentInstance &Inst, std::string_view Name,
       std::vector<ComponentValVariant> Args) {
    return HostTest::call(Exec, Inst, Name, std::move(Args));
  }
  ComponentValVariant network() {
    return Runtime::Component::Wit<Runtime::Component::Borrow<Network>>::into(
        Runtime::Component::Borrow<Network>{1});
  }
  ComponentValVariant tcp(uint64_t Rep) {
    return Runtime::Component::Wit<Runtime::Component::Borrow<TcpSocket>>::into(
        Runtime::Component::Borrow<TcpSocket>{Rep});
  }
  ComponentValVariant udp(uint64_t Rep) {
    return Runtime::Component::Wit<Runtime::Component::Borrow<UdpSocket>>::into(
        Runtime::Component::Borrow<UdpSocket>{Rep});
  }
  ComponentValVariant input(uint64_t Rep) {
    return Runtime::Component::Wit<Runtime::Component::Borrow<InputStream>>::
        into(Runtime::Component::Borrow<InputStream>{Rep});
  }
  ComponentValVariant output(uint64_t Rep) {
    return Runtime::Component::Wit<Runtime::Component::Borrow<OutputStream>>::
        into(Runtime::Component::Borrow<OutputStream>{Rep});
  }
  ComponentValVariant pollable(uint64_t Rep) {
    return Runtime::Component::Wit<Runtime::Component::Borrow<PollSource>>::
        into(Runtime::Component::Borrow<PollSource>{Rep});
  }

  NetResult<Runtime::Component::WitUnit>
  status(const Expect<std::vector<ComponentValVariant>> &Res) {
    EXPECT_TRUE(Res);
    return Runtime::Component::Wit<
        NetResult<Runtime::Component::WitUnit>>::from((*Res)[0]);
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

  Host::WASI::Environ Env;
  Runtime::Instance::ComponentInstance Family{"wasi"};
  std::unique_ptr<IoHost> Io;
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
  auto Net = call(*Insts[1], "instance-network", {});
  ASSERT_TRUE(Net);
  EXPECT_EQ(
      Runtime::Component::Wit<Runtime::Component::Own<Network>>::from((*Net)[0])
          .Rep,
      1u);
}

TEST_F(WasiP2SocketsTest, TcpLoopbackThroughStreams) {
  // Test TCP sockets over the loopback interface.
  //
  //   1.  A listener binds and listens once, accepts a client, and the
  //       streams of the connection carry bytes until a shutdown ends them.
  //   2.  A refused connect is reported and closes the socket, and a socket
  //       connects once, to one named host and a nonzero port.
  //   3.  A client that resets before it is accepted keeps its address.

  // 1. A listener on a port of its own, and a client that connects to it.
  {
    const uint64_t Listener = createTcp();
    ASSERT_NE(Listener, 0u);
    auto Local = bindTcp(Listener);
    ASSERT_TRUE(Local);
    EXPECT_NE(Local->V4.Port, 0u);
    EXPECT_EQ(Local->V4.Address, (std::array<uint8_t, 4>{127, 0, 0, 1}));

    // A finish without a start is not in progress.
    auto Again =
        status(call(*Tcp, "[method]tcp-socket.finish-bind", {tcp(Listener)}));
    ASSERT_FALSE(Again);
    EXPECT_EQ(Again.error(), NetworkError::NotInProgress);

    // A bound socket binds no more, whatever the address is.
    IpSocketAddress Multicast = getLoopback(0);
    Multicast.V4.Address = {224, 0, 0, 1};
    auto Rebound = status(call(*Tcp, "[method]tcp-socket.start-bind",
                               {tcp(Listener), network(),
                                Runtime::Component::Wit<IpSocketAddress>::into(
                                    std::move(Multicast))}));
    ASSERT_FALSE(Rebound);
    EXPECT_EQ(Rebound.error(), NetworkError::InvalidState);

    ASSERT_TRUE(
        status(call(*Tcp, "[method]tcp-socket.set-listen-backlog-size",
                    {tcp(Listener), ComponentValVariant{uint64_t(4)}})));
    ASSERT_TRUE(
        status(call(*Tcp, "[method]tcp-socket.start-listen", {tcp(Listener)})));
    // Another start conflicts with the listen that is in progress.
    auto Conflict =
        status(call(*Tcp, "[method]tcp-socket.start-listen", {tcp(Listener)}));
    ASSERT_FALSE(Conflict);
    EXPECT_EQ(Conflict.error(), NetworkError::ConcurrencyConflict);
    // The listen is over when it starts: its pollable waits for no client.
    auto Started = call(*Tcp, "[method]tcp-socket.subscribe", {tcp(Listener)});
    ASSERT_TRUE(Started);
    auto IsOver = call(
        *Poll, "[method]pollable.ready",
        {pollable(
            Runtime::Component::Wit<Runtime::Component::Own<PollSource>>::from(
                (*Started)[0])
                .Rep)});
    ASSERT_TRUE(IsOver);
    EXPECT_TRUE(std::get<bool>((*IsOver)[0]));
    ASSERT_TRUE(status(
        call(*Tcp, "[method]tcp-socket.finish-listen", {tcp(Listener)})));

    // A bind that fails says so when it starts, and nothing is in progress.
    const uint64_t Spare = createTcp();
    auto Taken = status(call(*Tcp, "[method]tcp-socket.start-bind",
                             {tcp(Spare), network(),
                              Runtime::Component::Wit<IpSocketAddress>::into(
                                  getLoopback(Local->V4.Port))}));
    ASSERT_FALSE(Taken);
    EXPECT_EQ(Taken.error(), NetworkError::AddressInUse);
    auto NotBinding =
        status(call(*Tcp, "[method]tcp-socket.finish-bind", {tcp(Spare)}));
    ASSERT_FALSE(NotBinding);
    EXPECT_EQ(NotBinding.error(), NetworkError::NotInProgress);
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
    // A socket that connects takes no backlog.
    auto NoBacklog =
        status(call(*Tcp, "[method]tcp-socket.set-listen-backlog-size",
                    {tcp(Client), ComponentValVariant{uint64_t(4)}}));
    ASSERT_FALSE(NoBacklog);
    EXPECT_EQ(NoBacklog.error(), NetworkError::InvalidState);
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
    auto CStreams = Runtime::Component::Wit<NetResult<ClientStreams>>::from(
        (*Connected)[0]);
    ASSERT_TRUE(CStreams);
    auto Remote =
        call(*Tcp, "[method]tcp-socket.remote-address", {tcp(Client)});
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
    EXPECT_EQ(
        Runtime::Component::Wit<IpAddressFamily>::from((*ServerFamily)[0]),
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
    auto Fill = [this](uint64_t OutRep) {
      uint64_t Written = 0;
      while (true) {
        auto Check = call(*Streams, "[method]output-stream.check-write",
                          {output(OutRep)});
        EXPECT_TRUE(Check);
        auto Permit =
            Runtime::Component::Wit<IoResult<uint64_t>>::from((*Check)[0]);
        EXPECT_TRUE(Permit);
        if (!Permit || *Permit == 0 || Written >= uint64_t(1) << 28) {
          return Written;
        }
        auto Wrote = call(*Streams, "[method]output-stream.write",
                          {output(OutRep),
                           Runtime::Component::Wit<std::vector<uint8_t>>::into(
                               std::vector<uint8_t>(*Permit, 'x'))});
        EXPECT_TRUE(Wrote);
        EXPECT_TRUE(Runtime::Component::Wit<
                    IoResult<Runtime::Component::WitUnit>>::from((*Wrote)[0]));
        Written += *Permit;
      }
    };
    // What a stream hands out until it is closed.
    auto Drain = [this](uint64_t InRep) {
      uint64_t Arrived = 0;
      while (true) {
        auto More = call(*Streams, "[method]input-stream.blocking-read",
                         {input(InRep), ComponentValVariant{uint64_t(65536)}});
        EXPECT_TRUE(More);
        auto Bytes =
            Runtime::Component::Wit<IoResult<std::vector<uint8_t>>>::from(
                (*More)[0]);
        if (!Bytes) {
          EXPECT_TRUE(Bytes.error().isClosed());
          return Arrived;
        }
        Arrived += Bytes->size();
      }
    };
    const uint64_t Written = Fill(std::get<1>(*CStreams).Rep);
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
    auto NoPermit =
        Runtime::Component::Wit<IoResult<uint64_t>>::from((*Shut)[0]);
    ASSERT_FALSE(NoPermit);
    EXPECT_TRUE(NoPermit.error().isClosed());
    EXPECT_EQ(Drain(std::get<1>(*Server).Rep), Written);

    // The same the other way, for a stream that was dropped with bytes still
    // to send: the end the shutdown sends follows them.
    const uint64_t Back = Fill(std::get<2>(*Server).Rep);
    Io->OutputType->getHostDtor()(std::get<2>(*Server).Rep);
    ASSERT_TRUE(status(call(
        *Tcp, "[method]tcp-socket.shutdown",
        {tcp(ServerSock),
         Runtime::Component::Wit<ShutdownType>::into(ShutdownType::Send)})));
    EXPECT_EQ(Drain(std::get<0>(*CStreams).Rep), Back);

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
    ASSERT_EQ(::connect(Peer, reinterpret_cast<sockaddr *>(&To), sizeof(To)),
              0);
    auto Arriving = call(*Tcp, "[method]tcp-socket.subscribe", {tcp(Listener)});
    ASSERT_TRUE(Arriving);
    block(Runtime::Component::Wit<Runtime::Component::Own<PollSource>>::from(
              (*Arriving)[0])
              .Rep);
    auto Late = call(*Tcp, "[method]tcp-socket.accept", {tcp(Listener)});
    ASSERT_TRUE(Late);
    auto Second =
        Runtime::Component::Wit<NetResult<Accepted>>::from((*Late)[0]);
    ASSERT_TRUE(Second);
    Io->getInputs().remove(std::get<1>(*Second).Rep);
    Io->getOutputs().remove(std::get<2>(*Second).Rep);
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

  // 2. A connect to port 1 of loopback, where nobody listens.
  {
    const uint64_t Client = createTcp();
    ASSERT_TRUE(status(call(
        *Tcp, "[method]tcp-socket.start-connect",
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
    // A closed socket has no option and no address left.
    auto Option =
        call(*Tcp, "[method]tcp-socket.keep-alive-enabled", {tcp(Client)});
    ASSERT_TRUE(Option);
    auto NoOption =
        Runtime::Component::Wit<NetResult<bool>>::from((*Option)[0]);
    ASSERT_FALSE(NoOption);
    EXPECT_EQ(NoOption.error(), NetworkError::InvalidState);
    auto Where = call(*Tcp, "[method]tcp-socket.local-address", {tcp(Client)});
    ASSERT_TRUE(Where);
    auto NoAddress =
        Runtime::Component::Wit<NetResult<IpSocketAddress>>::from((*Where)[0]);
    ASSERT_FALSE(NoAddress);
    EXPECT_EQ(NoAddress.error(), NetworkError::InvalidState);
    for (const auto &Address : {std::array<uint8_t, 4>{0, 0, 0, 0},
                                std::array<uint8_t, 4>{224, 0, 0, 1},
                                std::array<uint8_t, 4>{255, 255, 255, 255}}) {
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

#if WASMEDGE_OS_LINUX
  // 3. Linux hands out a connection its client reset while it waited.
  {
    const uint64_t Listener = createTcp();
    auto Local = bindTcp(Listener);
    ASSERT_TRUE(Local);
    ASSERT_TRUE(
        status(call(*Tcp, "[method]tcp-socket.start-listen", {tcp(Listener)})));
    ASSERT_TRUE(status(
        call(*Tcp, "[method]tcp-socket.finish-listen", {tcp(Listener)})));
    const int Peer = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(Peer, 0);
    sockaddr_in Addr{};
    Addr.sin_family = AF_INET;
    Addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    Addr.sin_port = htons(Local->V4.Port);
    ASSERT_EQ(
        ::connect(Peer, reinterpret_cast<sockaddr *>(&Addr), sizeof(Addr)), 0);
    linger Abort{1, 0};
    ASSERT_EQ(::setsockopt(Peer, SOL_SOCKET, SO_LINGER, &Abort, sizeof(Abort)),
              0);
    ::close(Peer);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    auto Res = call(*Tcp, "[method]tcp-socket.accept", {tcp(Listener)});
    ASSERT_TRUE(Res);
    auto Client = Runtime::Component::Wit<NetResult<
        std::tuple<Runtime::Component::Own<TcpSocket>,
                   Runtime::Component::Own<InputStream>,
                   Runtime::Component::Own<OutputStream>>>>::from((*Res)[0]);
    ASSERT_TRUE(Client);
    auto Where = call(*Tcp, "[method]tcp-socket.remote-address",
                      {tcp(std::get<0>(*Client).Rep)});
    ASSERT_TRUE(Where);
    auto Remote =
        Runtime::Component::Wit<NetResult<IpSocketAddress>>::from((*Where)[0]);
    ASSERT_TRUE(Remote);
    EXPECT_EQ(Remote->V4.Address, (std::array<uint8_t, 4>{127, 0, 0, 1}));
  }
#endif
}

TEST_F(WasiP2SocketsTest, UdpDatagramStreams) {
  const uint64_t Server = createUdp();
  const uint64_t Client = createUdp();
  auto ServerAddr = bindUdp(Server);
  auto ClientAddr = bindUdp(Client);
  ASSERT_TRUE(ServerAddr);
  ASSERT_TRUE(ClientAddr);

  // No operation of the socket itself waits: its pollable is ready although
  // no datagram came.
  auto Idle = call(*Udp, "[method]udp-socket.subscribe", {udp(Server)});
  ASSERT_TRUE(Idle);
  auto IsIdleReady = call(
      *Poll, "[method]pollable.ready",
      {pollable(
          Runtime::Component::Wit<Runtime::Component::Own<PollSource>>::from(
              (*Idle)[0])
              .Rep)});
  ASSERT_TRUE(IsIdleReady);
  EXPECT_TRUE(std::get<bool>((*IsIdleReady)[0]));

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
  auto Budget =
      call(*Udp, "[method]outgoing-datagram-stream.check-send",
           {Runtime::Component::
                Wit<Runtime::Component::Borrow<OutgoingDatagramStream>>::into(
                    Runtime::Component::Borrow<OutgoingDatagramStream>{
                        std::get<1>(*CStreams).Rep})});
  ASSERT_TRUE(Budget);
  auto Allowed =
      Runtime::Component::Wit<NetResult<uint64_t>>::from((*Budget)[0]);
  ASSERT_TRUE(Allowed);
  EXPECT_GT(*Allowed, 0u);
  auto Sent =
      call(*Udp, "[method]outgoing-datagram-stream.send",
           {Runtime::Component::
                Wit<Runtime::Component::Borrow<OutgoingDatagramStream>>::into(
                    Runtime::Component::Borrow<OutgoingDatagramStream>{
                        std::get<1>(*CStreams).Rep}),
            Runtime::Component::Wit<std::vector<OutgoingDatagram>>::into(
                {OutgoingDatagram{{'h', 'i'}, std::nullopt}})});
  ASSERT_TRUE(Sent);
  auto Count = Runtime::Component::Wit<NetResult<uint64_t>>::from((*Sent)[0]);
  ASSERT_TRUE(Count);
  EXPECT_EQ(*Count, 1u);
  auto Sub =
      call(*Udp, "[method]incoming-datagram-stream.subscribe",
           {Runtime::Component::
                Wit<Runtime::Component::Borrow<IncomingDatagramStream>>::into(
                    Runtime::Component::Borrow<IncomingDatagramStream>{
                        std::get<0>(*SStreams).Rep})});
  ASSERT_TRUE(Sub);
  block(Runtime::Component::Wit<Runtime::Component::Own<PollSource>>::from(
            (*Sub)[0])
            .Rep);
  auto Got =
      call(*Udp, "[method]incoming-datagram-stream.receive",
           {Runtime::Component::
                Wit<Runtime::Component::Borrow<IncomingDatagramStream>>::into(
                    Runtime::Component::Borrow<IncomingDatagramStream>{
                        std::get<0>(*SStreams).Rep}),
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
    return call(
        *Udp, "[method]outgoing-datagram-stream.check-send",
        {Runtime::Component::
             Wit<Runtime::Component::Borrow<OutgoingDatagramStream>>::into(
                 Runtime::Component::Borrow<OutgoingDatagramStream>{
                     std::get<1>(*SStreams).Rep})});
  };
  ASSERT_TRUE(Permit());
  auto NoRemote =
      call(*Udp, "[method]outgoing-datagram-stream.send",
           {Runtime::Component::
                Wit<Runtime::Component::Borrow<OutgoingDatagramStream>>::into(
                    Runtime::Component::Borrow<OutgoingDatagramStream>{
                        std::get<1>(*SStreams).Rep}),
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
           {Runtime::Component::
                Wit<Runtime::Component::Borrow<OutgoingDatagramStream>>::into(
                    Runtime::Component::Borrow<OutgoingDatagramStream>{
                        std::get<1>(*SStreams).Rep}),
            Runtime::Component::Wit<std::vector<OutgoingDatagram>>::into(
                {OutgoingDatagram{{'o', 'k'}, (*Datagrams)[0].Remote}})});
  ASSERT_TRUE(Reply);
  EXPECT_EQ(*Runtime::Component::Wit<NetResult<uint64_t>>::from((*Reply)[0]),
            1u);
  auto CSub =
      call(*Udp, "[method]incoming-datagram-stream.subscribe",
           {Runtime::Component::
                Wit<Runtime::Component::Borrow<IncomingDatagramStream>>::into(
                    Runtime::Component::Borrow<IncomingDatagramStream>{
                        std::get<0>(*CStreams).Rep})});
  ASSERT_TRUE(CSub);
  block(Runtime::Component::Wit<Runtime::Component::Own<PollSource>>::from(
            (*CSub)[0])
            .Rep);
  auto Back =
      call(*Udp, "[method]incoming-datagram-stream.receive",
           {Runtime::Component::
                Wit<Runtime::Component::Borrow<IncomingDatagramStream>>::into(
                    Runtime::Component::Borrow<IncomingDatagramStream>{
                        std::get<0>(*CStreams).Rep}),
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
  auto None =
      call(*Udp, "[method]incoming-datagram-stream.receive",
           {Runtime::Component::
                Wit<Runtime::Component::Borrow<IncomingDatagramStream>>::into(
                    Runtime::Component::Borrow<IncomingDatagramStream>{
                        std::get<0>(*CStreams).Rep}),
            ComponentValVariant{uint64_t(8)}});
  ASSERT_TRUE(None);
  auto Empty =
      Runtime::Component::Wit<NetResult<std::vector<IncomingDatagram>>>::from(
          (*None)[0]);
  ASSERT_TRUE(Empty);
  EXPECT_TRUE(Empty->empty());

  // A new pair of streams changes the association: the old pair is out of use,
  // an unspecified peer is none, and the client talks to another socket.
  const uint64_t Other = createUdp();
  auto OtherAddr = bindUdp(Other);
  ASSERT_TRUE(OtherAddr);
  IpSocketAddress Nowhere = getLoopback(ServerAddr->V4.Port);
  Nowhere.V4.Address = {0, 0, 0, 0};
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
  auto Stale =
      call(*Udp, "[method]outgoing-datagram-stream.check-send",
           {Runtime::Component::
                Wit<Runtime::Component::Borrow<OutgoingDatagramStream>>::into(
                    Runtime::Component::Borrow<OutgoingDatagramStream>{
                        std::get<1>(*CStreams).Rep})});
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
  ASSERT_TRUE(
      call(*Udp, "[method]outgoing-datagram-stream.check-send",
           {Runtime::Component::
                Wit<Runtime::Component::Borrow<OutgoingDatagramStream>>::into(
                    Runtime::Component::Borrow<OutgoingDatagramStream>{
                        std::get<1>(*OStreams).Rep})}));
  auto Hello =
      call(*Udp, "[method]outgoing-datagram-stream.send",
           {Runtime::Component::
                Wit<Runtime::Component::Borrow<OutgoingDatagramStream>>::into(
                    Runtime::Component::Borrow<OutgoingDatagramStream>{
                        std::get<1>(*OStreams).Rep}),
            Runtime::Component::Wit<std::vector<OutgoingDatagram>>::into(
                {OutgoingDatagram{{'y', 'o'}, *ClientAddr}})});
  ASSERT_TRUE(Hello);
  EXPECT_EQ(*Runtime::Component::Wit<NetResult<uint64_t>>::from((*Hello)[0]),
            1u);
  std::vector<IncomingDatagram> FromOther;
  for (uint32_t I = 0; I < 200 && FromOther.empty(); ++I) {
    auto Next =
        call(*Udp, "[method]incoming-datagram-stream.receive",
             {Runtime::Component::
                  Wit<Runtime::Component::Borrow<IncomingDatagramStream>>::into(
                      Runtime::Component::Borrow<IncomingDatagramStream>{
                          std::get<0>(*FStreams).Rep}),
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
  ASSERT_TRUE(
      call(*Udp, "[method]outgoing-datagram-stream.check-send",
           {Runtime::Component::
                Wit<Runtime::Component::Borrow<OutgoingDatagramStream>>::into(
                    Runtime::Component::Borrow<OutgoingDatagramStream>{
                        std::get<1>(*FStreams).Rep})}));
  auto ToOther =
      call(*Udp, "[method]outgoing-datagram-stream.send",
           {Runtime::Component::
                Wit<Runtime::Component::Borrow<OutgoingDatagramStream>>::into(
                    Runtime::Component::Borrow<OutgoingDatagramStream>{
                        std::get<1>(*FStreams).Rep}),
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
           {Runtime::Component::
                Wit<Runtime::Component::Borrow<OutgoingDatagramStream>>::into(
                    Runtime::Component::Borrow<OutgoingDatagramStream>{
                        std::get<1>(*SStreams).Rep}),
            Runtime::Component::Wit<std::vector<OutgoingDatagram>>::into(
                {OutgoingDatagram{{'x'}, std::nullopt}})}));
  auto Nothing = [this, &SStreams]() {
    return call(
        *Udp, "[method]outgoing-datagram-stream.send",
        {Runtime::Component::
             Wit<Runtime::Component::Borrow<OutgoingDatagramStream>>::into(
                 Runtime::Component::Borrow<OutgoingDatagramStream>{
                     std::get<1>(*SStreams).Rep}),
         Runtime::Component::Wit<std::vector<OutgoingDatagram>>::into({})});
  };
  EXPECT_FALSE(Nothing());
  ASSERT_TRUE(Permit());
  auto Permitted = Nothing();
  ASSERT_TRUE(Permitted);
  EXPECT_EQ(
      *Runtime::Component::Wit<NetResult<uint64_t>>::from((*Permitted)[0]), 0u);

  // A socket at every address leaves from the one that leads to its peer.
  const uint64_t Wide = createUdp();
  IpSocketAddress Any = getLoopback(0);
  Any.V4.Address = {0, 0, 0, 0};
  ASSERT_TRUE(status(
      call(*Udp, "[method]udp-socket.start-bind",
           {udp(Wide), network(),
            Runtime::Component::Wit<IpSocketAddress>::into(std::move(Any))})));
  ASSERT_TRUE(
      status(call(*Udp, "[method]udp-socket.finish-bind", {udp(Wide)})));
  auto Local = [this, Wide]() {
    auto Res = call(*Udp, "[method]udp-socket.local-address", {udp(Wide)});
    EXPECT_TRUE(Res);
    return Runtime::Component::Wit<NetResult<IpSocketAddress>>::from((*Res)[0]);
  };
  for (const bool HasPeer : {true, false}) {
    ASSERT_TRUE(
        call(*Udp, "[method]udp-socket.stream",
             {udp(Wide),
              Runtime::Component::Wit<std::optional<IpSocketAddress>>::into(
                  HasPeer ? std::optional<IpSocketAddress>(*ServerAddr)
                          : std::optional<IpSocketAddress>())}));
    auto At = Local();
    ASSERT_TRUE(At);
    EXPECT_EQ(At->isUnspecified(), !HasPeer);
    EXPECT_EQ(At->V4.Address == ServerAddr->V4.Address, HasPeer);
  }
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
  auto Self = Runtime::Component::
      Wit<Runtime::Component::Borrow<ResolveAddressStream>>::into(
          Runtime::Component::Borrow<ResolveAddressStream>{Stream->Rep});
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
    ASSERT_LT(Count, 64u);
  }
  EXPECT_GT(Count, 0u);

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

  // A well-formed name nobody answers for fails in its stream, not in the
  // call: a label of 64 bytes resolves nowhere.
  auto Lost = call(*Lookup, "resolve-addresses",
                   {network(), Runtime::Component::Wit<std::string>::into(
                                   std::string(64, 'a') + ".invalid")});
  ASSERT_TRUE(Lost);
  auto LostStream = Runtime::Component::
      Wit<NetResult<Runtime::Component::Own<ResolveAddressStream>>>::from(
          (*Lost)[0]);
  ASSERT_TRUE(LostStream);
  auto None =
      call(*Lookup, "[method]resolve-address-stream.resolve-next-address",
           {Runtime::Component::
                Wit<Runtime::Component::Borrow<ResolveAddressStream>>::into(
                    Runtime::Component::Borrow<ResolveAddressStream>{
                        LostStream->Rep})});
  ASSERT_TRUE(None);
  auto NoAddr =
      Runtime::Component::Wit<NetResult<std::optional<IpAddress>>>::from(
          (*None)[0]);
  ASSERT_FALSE(NoAddr);
  EXPECT_NE(NoAddr.error(), NetworkError::InvalidArgument);
}

} // namespace
