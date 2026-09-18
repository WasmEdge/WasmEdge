// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- test/host/wasi/WasiP2IoTest.cpp - wasi:io and wasi:clocks 0.2.12 --===//

#include "common/component_variant.h"
#include "common/defines.h"
#include "host/wasi/environ.h"
#include "host/wasi/p2/clocks.h"
#include "host/wasi/p2/io.h"
#include "hostcall.h"
#include "runtime/component/wit.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if !WASMEDGE_OS_WINDOWS
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

using namespace WasmEdge;
using namespace Host::WasiP2;
using namespace std::chrono_literals;
using HostTest::call;
using HostTest::getU64;

#if !WASMEDGE_OS_WINDOWS
// drop-later(): a task that drops the input stream Rep after 20 ms.
class DropLater : public Runtime::Component::HostFunction<DropLater> {
public:
  DropLater(IoHost &HostIo, uint64_t StreamRep) : Io(HostIo), Rep(StreamRep) {}
  Expect<void> body(const Runtime::Component::CallingFrame &Frame) {
    Frame.spawn(
        [this](Runtime::Component::CallingFrame &Spawned) -> Expect<void> {
          EXPECTED_TRY(Spawned.sleepFor(20ms));
          Io.removeInput(Rep);
          return {};
        });
    return {};
  }

private:
  IoHost &Io;
  uint64_t Rep;
};
#endif

class WasiP2IoTest : public testing::Test {
protected:
  void SetUp() override {
#if !WASMEDGE_OS_WINDOWS
    ASSERT_EQ(::pipe(In), 0);
    ASSERT_EQ(::pipe(Out), 0);
    ASSERT_TRUE(Env.initWithFds({}, "prog", {}, {}, In[0], Out[1], Out[1]));
#else
    Env.init({}, "prog", {}, {});
#endif
    Io = std::make_unique<IoHost>(Env);
    Insts = newIoInstances(*Io);
    // The interfaces of one host form one tree, as the VM builds them.
    for (auto &Inst : Insts) {
      Inst->setParent(Family);
    }
    Streams = Insts[2].get();
    Poll = Insts[1].get();
  }
  void TearDown() override {
#if !WASMEDGE_OS_WINDOWS
    for (int Fd : {In[0], In[1], Out[0], Out[1]}) {
      if (Fd >= 0) {
        ::close(Fd);
      }
    }
#endif
  }
  // One executor for the test, as the tasks of one host have.
  Expect<std::vector<ComponentValVariant>>
  call(Runtime::Instance::ComponentInstance &Inst, std::string_view Name,
       std::vector<ComponentValVariant> Args) {
    return HostTest::call(Exec, Inst, Name, std::move(Args));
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
  ComponentValVariant list(std::vector<uint8_t> Bytes) {
    return Runtime::Component::Wit<std::vector<uint8_t>>::into(
        std::move(Bytes));
  }
  IoResult<uint64_t> checkWrite(uint64_t Rep) {
    auto Res =
        call(*Streams, "[method]output-stream.check-write", {output(Rep)});
    EXPECT_TRUE(Res);
    return Runtime::Component::Wit<IoResult<uint64_t>>::from((*Res)[0]);
  }

  int In[2] = {-1, -1};
  int Out[2] = {-1, -1};
  Host::WASI::Environ Env;
  Runtime::Instance::ComponentInstance Family{"wasi"};
  std::unique_ptr<IoHost> Io;
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Insts;
  Runtime::Instance::ComponentInstance *Streams = nullptr;
  Runtime::Instance::ComponentInstance *Poll = nullptr;
  // Declared last: its tasks go before the hosts they name.
  Configure Conf;
  Executor::Executor Core{Conf};
  Executor::ComponentExecutor Exec{Core};
};

TEST_F(WasiP2IoTest, InstancesAndTypes) {
  EXPECT_EQ(Insts[0]->getComponentName(), "wasi:io/error@0.2.12");
  EXPECT_EQ(Insts[1]->getComponentName(), "wasi:io/poll@0.2.12");
  EXPECT_EQ(Insts[2]->getComponentName(), "wasi:io/streams@0.2.12");
  EXPECT_EQ(Io->ErrorType, Insts[0]->findTypeResource("error"));
  EXPECT_EQ(Io->PollableType, Insts[1]->findTypeResource("pollable"));
  EXPECT_EQ(Streams->findTypeResource("error"), Io->ErrorType);
  EXPECT_EQ(Streams->findTypeResource("pollable"), Io->PollableType);
  EXPECT_EQ(Streams->findTypeResource("input-stream"), Io->InputType);
  EXPECT_EQ(Streams->findTypeResource("output-stream"), Io->OutputType);
  const auto *Err = Streams->findType("stream-error");
  ASSERT_NE(Err, nullptr);
  ASSERT_TRUE(Err->getDefValType().isVariantTy());
  EXPECT_EQ(Err->getDefValType().getVariant().Cases[0].first,
            "last-operation-failed");
  EXPECT_EQ(Err->getDefValType().getVariant().Cases[1].first, "closed");
}

#if !WASMEDGE_OS_WINDOWS
TEST_F(WasiP2IoTest, StandardStreamsOverPipes) {
  auto Stdin =
      std::make_unique<NodeInputStream>(Env.getNodeOrNull(0), InputKind::Fd);
  const uint64_t InRep = Io->getInputs().add(std::move(Stdin));
  auto Stdout =
      std::make_unique<NodeOutputStream>(Env.getNodeOrNull(1), OutputKind::Fd);
  const uint64_t OutRep = Io->getOutputs().add(std::move(Stdout));

  // Nothing written yet: a non-blocking read is empty and the pollable is
  // not ready.
  auto Empty = call(*Streams, "[method]input-stream.read",
                    {input(InRep), ComponentValVariant{uint64_t(16)}});
  ASSERT_TRUE(Empty);
  auto Bytes = Runtime::Component::Wit<IoResult<std::vector<uint8_t>>>::from(
      (*Empty)[0]);
  ASSERT_TRUE(Bytes);
  EXPECT_TRUE(Bytes->empty());
  auto Sub = call(*Streams, "[method]input-stream.subscribe", {input(InRep)});
  ASSERT_TRUE(Sub);
  const uint64_t PollRep =
      Runtime::Component::Wit<Runtime::Component::Own<PollSource>>::from(
          (*Sub)[0])
          .Rep;
  auto NotReady = call(*Poll, "[method]pollable.ready", {pollable(PollRep)});
  ASSERT_TRUE(NotReady);
  EXPECT_FALSE(std::get<bool>((*NotReady)[0]));

  // A blocking read of no byte does not wait for one. A guard ends a read
  // that waits, so a regression fails instead of hanging.
  std::atomic<bool> Returned{false};
  std::atomic<bool> Late{false};
  std::thread Guard([this, &Returned, &Late]() {
    for (int I = 0; I < 200 && !Returned; ++I) {
      std::this_thread::sleep_for(10ms);
    }
    if (!Returned) {
      Late = true;
      EXPECT_EQ(::write(In[1], "x", 1), 1);
    }
  });
  auto None = call(*Streams, "[method]input-stream.blocking-read",
                   {input(InRep), ComponentValVariant{uint64_t(0)}});
  Returned = true;
  Guard.join();
  ASSERT_TRUE(None);
  ASSERT_FALSE(Late);
  auto NoBytes =
      Runtime::Component::Wit<IoResult<std::vector<uint8_t>>>::from((*None)[0]);
  ASSERT_TRUE(NoBytes);
  EXPECT_TRUE(NoBytes->empty());

  // A writer thread wakes the blocking read.
  std::thread Writer([this]() {
    std::this_thread::sleep_for(20ms);
    ASSERT_EQ(::write(In[1], "hello", 5), 5);
  });
  auto Got = call(*Streams, "[method]input-stream.blocking-read",
                  {input(InRep), ComponentValVariant{uint64_t(16)}});
  Writer.join();
  ASSERT_TRUE(Got);
  auto Hello =
      Runtime::Component::Wit<IoResult<std::vector<uint8_t>>>::from((*Got)[0]);
  ASSERT_TRUE(Hello);
  EXPECT_EQ(*Hello, (std::vector<uint8_t>{'h', 'e', 'l', 'l', 'o'}));

  // A stream another task drops wakes a poll on its pollable, which is ready
  // then. A guard ends a poll that sleeps on, so a regression fails.
  {
    const uint64_t SpareRep = Io->getInputs().add(
        std::make_unique<NodeInputStream>(Env.getNodeOrNull(0), InputKind::Fd));
    auto SpareSub =
        call(*Streams, "[method]input-stream.subscribe", {input(SpareRep)});
    ASSERT_TRUE(SpareSub);
    const uint64_t SparePoll =
        Runtime::Component::Wit<Runtime::Component::Own<PollSource>>::from(
            (*SpareSub)[0])
            .Rep;
    Family.addHostFunc("drop-later",
                       std::make_unique<DropLater>(*Io, SpareRep));
    ASSERT_TRUE(call(Family, "drop-later", {}));
    std::atomic<bool> Polled{false};
    std::atomic<bool> PollLate{false};
    std::thread PollGuard([this, &Polled, &PollLate]() {
      for (int I = 0; I < 200 && !Polled; ++I) {
        std::this_thread::sleep_for(10ms);
      }
      if (!Polled) {
        PollLate = true;
        EXPECT_EQ(::write(In[1], "x", 1), 1);
      }
    });
    auto Polls = call(
        *Poll, "poll",
        {Runtime::Component::
             Wit<std::vector<Runtime::Component::Borrow<PollSource>>>::into(
                 {Runtime::Component::Borrow<PollSource>{SparePoll}})});
    Polled = true;
    PollGuard.join();
    ASSERT_TRUE(Polls);
    EXPECT_FALSE(PollLate);
    EXPECT_EQ(Runtime::Component::Wit<std::vector<uint32_t>>::from((*Polls)[0]),
              (std::vector<uint32_t>{0}));
  }

  // Writing goes straight to the pipe.
  auto Written =
      call(*Streams, "[method]output-stream.blocking-write-and-flush",
           {output(OutRep), Runtime::Component::Wit<std::vector<uint8_t>>::into(
                                {'p', 'o', 'n', 'g'})});
  ASSERT_TRUE(Written);
  EXPECT_TRUE(
      Runtime::Component::Wit<IoResult<Runtime::Component::WitUnit>>::from(
          (*Written)[0]));
  char Buffer[8] = {};
  ASSERT_EQ(::read(Out[0], Buffer, 4), 4);
  EXPECT_EQ(std::string(Buffer, 4), "pong");

  // End of input: the read reports closed and the pollable is ready.
  ::close(In[1]);
  In[1] = -1;
  auto End = call(*Streams, "[method]input-stream.blocking-read",
                  {input(InRep), ComponentValVariant{uint64_t(16)}});
  ASSERT_TRUE(End);
  auto Closed =
      Runtime::Component::Wit<IoResult<std::vector<uint8_t>>>::from((*End)[0]);
  ASSERT_FALSE(Closed);
  EXPECT_TRUE(Closed.error().isClosed());
  auto Ready = call(*Poll, "[method]pollable.ready", {pollable(PollRep)});
  ASSERT_TRUE(Ready);
  EXPECT_TRUE(std::get<bool>((*Ready)[0]));
}
#endif

#if !WASMEDGE_OS_WINDOWS
TEST_F(WasiP2IoTest, OutputStream) {
  // Test the output stream.
  //
  //   1.  A stream over a pipe traps a write beyond its permit, or beyond 4096
  //       bytes in a blocking form, and passes one within.
  //   2.  A stream over a socket that takes no more holds what it took and
  //       sends it as the far end drains, also once dropped; a blocking write
  //       waits, a blocking flush too, and a reset fails the reads.

  // 1. The stdout and stdin pipes of the fixture.
  {
    auto Stdout = std::make_unique<NodeOutputStream>(Env.getNodeOrNull(1),
                                                     OutputKind::Fd);
    const uint64_t OutRep = Io->getOutputs().add(std::move(Stdout));
    auto Permit = checkWrite(OutRep);
    ASSERT_TRUE(Permit);
    ASSERT_GT(*Permit, 0u);

    // A write or a run of zeroes beyond the permit traps.
    EXPECT_FALSE(
        call(*Streams, "[method]output-stream.write",
             {output(OutRep),
              list(std::vector<uint8_t>(static_cast<size_t>(*Permit) + 1))}));
    EXPECT_FALSE(call(*Streams, "[method]output-stream.write-zeroes",
                      {output(OutRep), ComponentValVariant{*Permit + 1}}));
    // The blocking forms take 4096 bytes at most.
    EXPECT_FALSE(call(*Streams,
                      "[method]output-stream.blocking-write-and-flush",
                      {output(OutRep), list(std::vector<uint8_t>(4097))}));
    EXPECT_FALSE(call(*Streams,
                      "[method]output-stream.blocking-write-zeroes-and-flush",
                      {output(OutRep), ComponentValVariant{uint64_t(4097)}}));

    // Zeroes within the permit reach the pipe.
    auto Zeroes = call(*Streams, "[method]output-stream.write-zeroes",
                       {output(OutRep), ComponentValVariant{uint64_t(3)}});
    ASSERT_TRUE(Zeroes);
    EXPECT_TRUE(
        Runtime::Component::Wit<IoResult<Runtime::Component::WitUnit>>::from(
            (*Zeroes)[0]));
    char Buffer[8] = {1, 1, 1, 1, 1, 1, 1, 1};
    ASSERT_EQ(::read(Out[0], Buffer, 8), 3);
    EXPECT_EQ(std::string(Buffer, 3), std::string(3, '\0'));

    // A splice moves what the input has, within its length.
    auto Stdin =
        std::make_unique<NodeInputStream>(Env.getNodeOrNull(0), InputKind::Fd);
    const uint64_t InRep = Io->getInputs().add(std::move(Stdin));
    ASSERT_EQ(::write(In[1], "abcdef", 6), 6);
    auto Spliced =
        call(*Streams, "[method]output-stream.blocking-splice",
             {output(OutRep), input(InRep), ComponentValVariant{uint64_t(4)}});
    ASSERT_TRUE(Spliced);
    auto Moved =
        Runtime::Component::Wit<IoResult<uint64_t>>::from((*Spliced)[0]);
    ASSERT_TRUE(Moved);
    EXPECT_EQ(*Moved, 4u);
    ASSERT_EQ(::read(Out[0], Buffer, 8), 4);
    EXPECT_EQ(std::string(Buffer, 4), "abcd");
  }

  // 2. A loopback connection whose far end does not read yet.
  {
    const int Listener = ::socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_GE(Listener, 0);
    sockaddr_in Addr;
    std::memset(&Addr, 0, sizeof(Addr));
    Addr.sin_family = AF_INET;
    Addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(
        ::bind(Listener, reinterpret_cast<sockaddr *>(&Addr), sizeof(Addr)), 0);
    ASSERT_EQ(::listen(Listener, 1), 0);
    socklen_t AddrLen = sizeof(Addr);
    ASSERT_EQ(
        ::getsockname(Listener, reinterpret_cast<sockaddr *>(&Addr), &AddrLen),
        0);
    auto Node = Host::WASI::VINode::sockOpen(__WASI_ADDRESS_FAMILY_INET4,
                                             __WASI_SOCK_TYPE_SOCK_STREAM);
    ASSERT_TRUE(Node);
    ASSERT_TRUE((*Node)->fdFdstatSetFlags(__WASI_FDFLAGS_NONBLOCK));
    const std::array<uint8_t, 4> Loopback{127, 0, 0, 1};
    (*Node)->sockConnect(__WASI_ADDRESS_FAMILY_INET4, Loopback,
                         ntohs(Addr.sin_port));
    const int Peer = ::accept(Listener, nullptr, nullptr);
    ASSERT_GE(Peer, 0);
    pollfd Connected{static_cast<int>(*(*Node)->getNativeHandler()), POLLOUT,
                     0};
    ASSERT_EQ(::poll(&Connected, 1, 5000), 1);
    const uint64_t OutRep = Io->getOutputs().add(
        std::make_unique<NodeOutputStream>(*Node, OutputKind::Socket));

    // Writes within the permit succeed until the connection takes no more,
    // then the permit is zero and nothing fails.
    size_t Total = 0;
    auto Fill = [this, OutRep, &Total]() {
      for (uint32_t I = 0; I < 4096; ++I) {
        auto Permit = checkWrite(OutRep);
        ASSERT_TRUE(Permit);
        if (*Permit == 0) {
          break;
        }
        std::vector<uint8_t> Chunk(static_cast<size_t>(*Permit));
        for (size_t J = 0; J < Chunk.size(); ++J) {
          Chunk[J] = static_cast<uint8_t>((Total + J) % 251);
        }
        auto Res = call(*Streams, "[method]output-stream.write",
                        {output(OutRep), list(std::move(Chunk))});
        ASSERT_TRUE(Res);
        ASSERT_TRUE(Runtime::Component::Wit<
                    IoResult<Runtime::Component::WitUnit>>::from((*Res)[0]));
        Total += static_cast<size_t>(*Permit);
      }
    };
    Fill();
    auto Full = checkWrite(OutRep);
    ASSERT_TRUE(Full);
    ASSERT_EQ(*Full, 0u);

    // The far end drains. What the stream holds goes out although nobody
    // touches the stream, and a blocking write waits instead of failing.
    timeval Patience{5, 0};
    ASSERT_EQ(::setsockopt(Peer, SOL_SOCKET, SO_RCVTIMEO, &Patience,
                           sizeof(Patience)),
              0);
    std::atomic<size_t> Received{0};
    std::atomic<bool> InOrder{true};
    auto Read = [&](size_t Expected) {
      std::vector<uint8_t> Buffer(65536);
      while (Received < Expected) {
        const auto N = ::read(Peer, Buffer.data(), Buffer.size());
        if (N <= 0) {
          break;
        }
        for (size_t J = 0; J < static_cast<size_t>(N); ++J) {
          if (Buffer[J] != static_cast<uint8_t>((Received + J) % 251)) {
            InOrder = false;
          }
        }
        Received += static_cast<size_t>(N);
      }
    };
    std::thread Drainer(Read, Total);
    auto Clocks = newClocksInstances(*Io);
    for (auto &Inst : Clocks) {
      Inst->setParent(Family);
    }
    auto Timer = call(*Clocks[1], "subscribe-duration",
                      {ComponentValVariant{uint64_t(500000000)}});
    ASSERT_TRUE(Timer);
    ASSERT_TRUE(call(
        *Poll, "[method]pollable.block",
        {pollable(
            Runtime::Component::Wit<Runtime::Component::Own<PollSource>>::from(
                (*Timer)[0])
                .Rep)}));
    Drainer.join();
    EXPECT_EQ(Received, Total);

    const size_t Expected = Total + 4096;
    std::thread Reader(Read, Expected);
    std::vector<uint8_t> Last(4096);
    for (size_t J = 0; J < Last.size(); ++J) {
      Last[J] = static_cast<uint8_t>((Total + J) % 251);
    }
    auto Blocking =
        call(*Streams, "[method]output-stream.blocking-write-and-flush",
             {output(OutRep), list(std::move(Last))});
    ASSERT_TRUE(Blocking);
    EXPECT_TRUE(
        Runtime::Component::Wit<IoResult<Runtime::Component::WitUnit>>::from(
            (*Blocking)[0]));
    Reader.join();
    EXPECT_EQ(Received, Expected);
    EXPECT_TRUE(InOrder);

    // A blocking flush returns once the stream takes writes again.
    Total = Expected;
    Fill();
    std::thread Flusher(Read, Total);
    auto Flushed = call(*Streams, "[method]output-stream.blocking-flush",
                        {output(OutRep)});
    ASSERT_TRUE(Flushed);
    EXPECT_TRUE(
        Runtime::Component::Wit<IoResult<Runtime::Component::WitUnit>>::from(
            (*Flushed)[0]));
    auto Room = checkWrite(OutRep);
    ASSERT_TRUE(Room);
    EXPECT_GT(*Room, 0u);
    Flusher.join();
    EXPECT_EQ(Received, Total);

    // A dropped stream still sends what it took while the guest waits for
    // something else: the far end gets all of it.
    Fill();
    Io->OutputType->getHostDtor()(OutRep);
    std::thread Rest(Read, Total);
    auto Pause = call(*Clocks[1], "subscribe-duration",
                      {ComponentValVariant{uint64_t(500000000)}});
    ASSERT_TRUE(Pause);
    ASSERT_TRUE(call(
        *Poll, "[method]pollable.block",
        {pollable(
            Runtime::Component::Wit<Runtime::Component::Own<PollSource>>::from(
                (*Pause)[0])
                .Rep)}));
    Rest.join();
    EXPECT_EQ(Received, Total);
    EXPECT_TRUE(InOrder);

    // A connection the far end resets fails its reads: it did not just end.
    const uint64_t InRep = Io->getInputs().add(
        std::make_unique<NodeInputStream>(*Node, InputKind::Socket));
    linger Abort{1, 0};
    ASSERT_EQ(::setsockopt(Peer, SOL_SOCKET, SO_LINGER, &Abort, sizeof(Abort)),
              0);
    ::close(Peer);
    auto Reset = call(*Streams, "[method]input-stream.blocking-read",
                      {input(InRep), ComponentValVariant{uint64_t(16)}});
    ASSERT_TRUE(Reset);
    auto Failed = Runtime::Component::Wit<IoResult<std::vector<uint8_t>>>::from(
        (*Reset)[0]);
    ASSERT_FALSE(Failed);
    EXPECT_FALSE(Failed.error().isClosed());
    ::close(Listener);
  }
}
#endif

TEST_F(WasiP2IoTest, PollWaitsForEarliestDeadline) {
  auto Clocks = newClocksInstances(*Io);
  ASSERT_EQ(Clocks.size(), 2u);
  EXPECT_EQ(Clocks[0]->getComponentName(), "wasi:clocks/wall-clock@0.2.12");
  EXPECT_EQ(Clocks[1]->getComponentName(),
            "wasi:clocks/monotonic-clock@0.2.12");
  // The deadline counts from the instant read here, so the clock of the test
  // starts before it.
  const auto T0 = std::chrono::steady_clock::now();
  auto Now = call(*Clocks[1], "now", {});
  ASSERT_TRUE(Now);
  auto Later = call(*Clocks[1], "subscribe-duration",
                    {ComponentValVariant{uint64_t(500000000)}});
  auto Soon = call(*Clocks[1], "subscribe-instant",
                   {ComponentValVariant{getU64(Now) + 20000000}});
  ASSERT_TRUE(Later);
  ASSERT_TRUE(Soon);
  const uint64_t LaterRep =
      Runtime::Component::Wit<Runtime::Component::Own<PollSource>>::from(
          (*Later)[0])
          .Rep;
  const uint64_t SoonRep =
      Runtime::Component::Wit<Runtime::Component::Own<PollSource>>::from(
          (*Soon)[0])
          .Rep;
  auto Res =
      call(*Poll, "poll",
           {Runtime::Component::
                Wit<std::vector<Runtime::Component::Borrow<PollSource>>>::into(
                    {Runtime::Component::Borrow<PollSource>{LaterRep},
                     Runtime::Component::Borrow<PollSource>{SoonRep}})});
  const auto Elapsed = std::chrono::steady_clock::now() - T0;
  ASSERT_TRUE(Res);
  EXPECT_EQ(Runtime::Component::Wit<std::vector<uint32_t>>::from((*Res)[0]),
            (std::vector<uint32_t>{1}));
  EXPECT_GE(Elapsed, 20ms);
  EXPECT_LT(Elapsed, 400ms);
  auto Block = call(*Poll, "[method]pollable.block", {pollable(SoonRep)});
  ASSERT_TRUE(Block);

  // A deadline beyond the range of the clock is never reached.
  auto Never =
      call(*Clocks[1], "subscribe-duration", {ComponentValVariant{UINT64_MAX}});
  ASSERT_TRUE(Never);
  auto Reached = call(
      *Poll, "[method]pollable.ready",
      {pollable(
          Runtime::Component::Wit<Runtime::Component::Own<PollSource>>::from(
              (*Never)[0])
              .Rep)});
  ASSERT_TRUE(Reached);
  EXPECT_FALSE(std::get<bool>((*Reached)[0]));

  auto Wall = call(*Clocks[0], "now", {});
  ASSERT_TRUE(Wall);
  EXPECT_GT(Runtime::Component::Wit<Datetime>::from((*Wall)[0]).Seconds,
            1700000000u);
  auto Res2 = call(*Clocks[0], "resolution", {});
  ASSERT_TRUE(Res2);
  EXPECT_GT(Runtime::Component::Wit<Datetime>::from((*Res2)[0]).Nanoseconds +
                Runtime::Component::Wit<Datetime>::from((*Res2)[0]).Seconds,
            0u);
}

TEST_F(WasiP2IoTest, ErrorsCarryTheirMessage) {
  const uint64_t Rep = Io->getErrors().add(
      std::make_unique<IoError>(IoError{__WASI_ERRNO_IO, "boom"}));
  auto Res =
      call(*Insts[0], "[method]error.to-debug-string",
           {Runtime::Component::Wit<Runtime::Component::Borrow<IoError>>::into(
               Runtime::Component::Borrow<IoError>{Rep})});
  ASSERT_TRUE(Res);
  EXPECT_EQ(Runtime::Component::Wit<std::string>::from((*Res)[0]), "boom");
  auto Val = Io->newErrorValue(IoError{__WASI_ERRNO_ACCES, "x"});
  EXPECT_FALSE(Val.isClosed());
  EXPECT_EQ(Io->getErrors().get(*Val.ErrorRep)->Errno, __WASI_ERRNO_ACCES);
}

} // namespace
