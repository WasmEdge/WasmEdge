// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- test/host/wasi/WasiP2CliTest.cpp - wasi:cli and wasi:random -------===//

#include "common/component_variant.h"
#include "common/defines.h"
#include "host/wasi/environ.h"
#include "host/wasi/p2/cli.h"
#include "host/wasi/p2/io.h"
#include "host/wasi/p2/random.h"
#include "hostcall.h"
#include "runtime/component/wit.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#if !WASMEDGE_OS_WINDOWS
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#endif

namespace {

using namespace WasmEdge;
using namespace Host::WasiP2;
using HostTest::call;
using HostTest::getU64;

TEST(WasiP2CliTest, InstanceNamesAreInterfaceIds) {
  Host::WASI::Environ Env;
  Env.init({}, "prog", {}, {});
  IoHost Io(Env);
  auto IoInsts = newIoInstances(Io);
  auto Insts = newCliInstances(Env, Io);
  std::vector<std::string> Names;
  for (const auto &Inst : Insts) {
    Names.emplace_back(Inst->getComponentName());
  }
  EXPECT_EQ(Names, (std::vector<std::string>{
                       "wasi:cli/terminal-input@0.2.12",
                       "wasi:cli/terminal-output@0.2.12",
                       "wasi:cli/environment@0.2.12",
                       "wasi:cli/exit@0.2.12",
                       "wasi:cli/stdin@0.2.12",
                       "wasi:cli/stdout@0.2.12",
                       "wasi:cli/stderr@0.2.12",
                       "wasi:cli/terminal-stdin@0.2.12",
                       "wasi:cli/terminal-stdout@0.2.12",
                       "wasi:cli/terminal-stderr@0.2.12",
                   }));
  EXPECT_EQ(Insts[4]->findTypeResource("input-stream"), Io.InputType);
  EXPECT_EQ(Insts[5]->findTypeResource("output-stream"), Io.OutputType);
  auto Cwd = call(*Insts[2], "initial-cwd", {});
  ASSERT_TRUE(Cwd);
  EXPECT_FALSE(
      Runtime::Component::Wit<std::optional<std::string>>::from((*Cwd)[0]));
}

TEST(WasiP2CliTest, StandardStreams) {
  // Test the standard streams.
  //
  //   1.  An environment nobody initialized has no standard streams.
  //   2.  The streams reach the pipes of the environment, and stdin is no
  //       terminal.
  //   3.  A full pipe holds a write until a reader took the bytes.
  //   4.  A pipe nobody reads closes the stream of a process that takes no
  //       signal.

  // 1. Both directions report the stream closed.
  {
    Host::WASI::Environ Bare;
    IoHost Io(Bare);
    auto IoInsts = newIoInstances(Io);
    auto Insts = newCliInstances(Bare, Io);
    auto Stdout = call(*Insts[5], "get-stdout", {});
    ASSERT_TRUE(Stdout);
    auto Permit = call(
        *IoInsts[2], "[method]output-stream.check-write",
        {Runtime::Component::Wit<Runtime::Component::Borrow<OutputStream>>::
             into(Runtime::Component::Borrow<OutputStream>{
                 Runtime::Component::Wit<
                     Runtime::Component::Own<OutputStream>>::from((*Stdout)[0])
                     .Rep})});
    ASSERT_TRUE(Permit);
    auto Allowed =
        Runtime::Component::Wit<IoResult<uint64_t>>::from((*Permit)[0]);
    ASSERT_FALSE(Allowed);
    EXPECT_TRUE(Allowed.error().isClosed());
    auto Stdin = call(*Insts[4], "get-stdin", {});
    ASSERT_TRUE(Stdin);
    auto Read = call(
        *IoInsts[2], "[method]input-stream.read",
        {Runtime::Component::Wit<Runtime::Component::Borrow<InputStream>>::into(
             Runtime::Component::Borrow<InputStream>{
                 Runtime::Component::Wit<
                     Runtime::Component::Own<InputStream>>::from((*Stdin)[0])
                     .Rep}),
         ComponentValVariant{uint64_t(1)}});
    ASSERT_TRUE(Read);
    auto Bytes = Runtime::Component::Wit<IoResult<std::vector<uint8_t>>>::from(
        (*Read)[0]);
    ASSERT_FALSE(Bytes);
    EXPECT_TRUE(Bytes.error().isClosed());
  }

#if !WASMEDGE_OS_WINDOWS
  // The environment of cases 2 to 4 has pipes for its standard streams.
  int In[2];
  int Out[2];
  ASSERT_EQ(::pipe(In), 0);
  ASSERT_EQ(::pipe(Out), 0);
  Host::WASI::Environ Env;
  ASSERT_TRUE(Env.initWithFds({}, "prog", {}, {}, In[0], Out[1], Out[1]));
  IoHost Io(Env);
  auto IoInsts = newIoInstances(Io);
  auto Insts = newCliInstances(Env, Io);
  auto Stdout = call(*Insts[5], "get-stdout", {});
  ASSERT_TRUE(Stdout);
  const uint64_t OutRep =
      Runtime::Component::Wit<Runtime::Component::Own<OutputStream>>::from(
          (*Stdout)[0])
          .Rep;

  // 2. Three bytes in through stdin, two out through stdout.
  {
    ASSERT_EQ(::write(In[1], "abc", 3), 3);
    ::close(In[1]);
    auto Stdin = call(*Insts[4], "get-stdin", {});
    ASSERT_TRUE(Stdin);
    const uint64_t InRep =
        Runtime::Component::Wit<Runtime::Component::Own<InputStream>>::from(
            (*Stdin)[0])
            .Rep;
    auto Read = call(
        *IoInsts[2], "[method]input-stream.blocking-read",
        {Runtime::Component::Wit<Runtime::Component::Borrow<InputStream>>::into(
             Runtime::Component::Borrow<InputStream>{InRep}),
         ComponentValVariant{uint64_t(10)}});
    ASSERT_TRUE(Read);
    auto Bytes = Runtime::Component::Wit<IoResult<std::vector<uint8_t>>>::from(
        (*Read)[0]);
    ASSERT_TRUE(Bytes);
    EXPECT_EQ(*Bytes, (std::vector<uint8_t>{'a', 'b', 'c'}));
    auto Write = call(
        *IoInsts[2], "[method]output-stream.write",
        {Runtime::Component::Wit<Runtime::Component::Borrow<OutputStream>>::
             into(Runtime::Component::Borrow<OutputStream>{OutRep}),
         Runtime::Component::Wit<std::vector<uint8_t>>::into({'x', 'y'})});
    ASSERT_TRUE(Write);
    EXPECT_TRUE(
        Runtime::Component::Wit<IoResult<Runtime::Component::WitUnit>>::from(
            (*Write)[0]));
    char Buffer[4] = {};
    ASSERT_EQ(::read(Out[0], Buffer, 2), 2);
    EXPECT_EQ(std::string(Buffer, 2), "xy");
    auto Terminal = call(*Insts[7], "get-terminal-stdin", {});
    ASSERT_TRUE(Terminal);
    EXPECT_FALSE(getComponentVal<OptionVal>((*Terminal)[0]).Value.has_value());
  }

  // 3. A write of 4096 bytes into a pipe that takes no more.
  {
    ASSERT_EQ(::fcntl(Out[1], F_SETFL, ::fcntl(Out[1], F_GETFL) | O_NONBLOCK),
              0);
    size_t Filled = 0;
    const std::vector<char> Fill(4096, 'f');
    while (true) {
      const auto N = ::write(Out[1], Fill.data(), Fill.size());
      if (N <= 0) {
        break;
      }
      Filled += static_cast<size_t>(N);
    }
    std::atomic<size_t> Got{0};
    std::thread Reader([&Got, &Out, Filled]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      std::vector<char> Sink(4096);
      while (Got < Filled + 4096) {
        pollfd Entry{Out[0], POLLIN, 0};
        if (::poll(&Entry, 1, 2000) <= 0) {
          break;
        }
        const auto N = ::read(Out[0], Sink.data(), Sink.size());
        if (N <= 0) {
          break;
        }
        Got += static_cast<size_t>(N);
      }
    });
    auto Held = call(
        *IoInsts[2], "[method]output-stream.write",
        {Runtime::Component::Wit<Runtime::Component::Borrow<OutputStream>>::
             into(Runtime::Component::Borrow<OutputStream>{OutRep}),
         Runtime::Component::Wit<std::vector<uint8_t>>::into(
             std::vector<uint8_t>(4096, 'w'))});
    Reader.join();
    ASSERT_TRUE(Held);
    EXPECT_TRUE(
        Runtime::Component::Wit<IoResult<Runtime::Component::WitUnit>>::from(
            (*Held)[0]));
    EXPECT_EQ(Got, Filled + 4096);
  }

  // 4. A write after the reader is gone, with SIGPIPE ignored.
  {
    ::close(Out[0]);
    auto *Handler = std::signal(SIGPIPE, SIG_IGN);
    auto Broken = call(
        *IoInsts[2], "[method]output-stream.write",
        {Runtime::Component::Wit<Runtime::Component::Borrow<OutputStream>>::
             into(Runtime::Component::Borrow<OutputStream>{OutRep}),
         Runtime::Component::Wit<std::vector<uint8_t>>::into({'z'})});
    std::signal(SIGPIPE, Handler);
    ASSERT_TRUE(Broken);
    auto Closed =
        Runtime::Component::Wit<IoResult<Runtime::Component::WitUnit>>::from(
            (*Broken)[0]);
    ASSERT_FALSE(Closed);
    EXPECT_TRUE(Closed.error().isClosed());
  }
  ::close(In[0]);
  ::close(Out[1]);
#endif
}

TEST(WasiP2CliTest, Random) {
  // Test the wasi:random interfaces.
  //
  //   1.  There are three instances, named by their interface ids.
  //   2.  Two draws of random bytes differ, at the length asked for.
  //   3.  A long request is answered in full, and one beyond the bound is a
  //       trap.
  //   4.  Two insecure numbers differ.
  //   5.  The insecure seed is a pair of different numbers.
  auto Insts = newRandomInstances();

  // 1. The secure generator first, the seed last.
  ASSERT_EQ(Insts.size(), 3u);
  EXPECT_EQ(Insts[0]->getComponentName(), "wasi:random/random@0.2.12");
  EXPECT_EQ(Insts[2]->getComponentName(), "wasi:random/insecure-seed@0.2.12");

  // 2. Two draws of eight bytes.
  {
    auto A =
        call(*Insts[0], "get-random-bytes", {ComponentValVariant{uint64_t(8)}});
    auto B =
        call(*Insts[0], "get-random-bytes", {ComponentValVariant{uint64_t(8)}});
    ASSERT_TRUE(A);
    ASSERT_TRUE(B);
    EXPECT_EQ(
        Runtime::Component::Wit<std::vector<uint8_t>>::from((*A)[0]).size(),
        8u);
    EXPECT_NE(Runtime::Component::Wit<std::vector<uint8_t>>::from((*A)[0]),
              Runtime::Component::Wit<std::vector<uint8_t>>::from((*B)[0]));
  }

  // 3. Three MiB from both generators, and the bound of 64 MiB.
  {
    for (auto *Inst : {Insts[0].get(), Insts[1].get()}) {
      const char *Name = Inst == Insts[0].get() ? "get-random-bytes"
                                                : "get-insecure-random-bytes";
      auto Long = call(*Inst, Name, {ComponentValVariant{uint64_t(3) << 20}});
      ASSERT_TRUE(Long);
      EXPECT_EQ(Runtime::Component::Wit<std::vector<uint8_t>>::from((*Long)[0])
                    .size(),
                size_t(3) << 20);
      EXPECT_FALSE(
          call(*Inst, Name, {ComponentValVariant{(uint64_t(64) << 20) + 1}}));
    }
    auto Longest = call(*Insts[1], "get-insecure-random-bytes",
                        {ComponentValVariant{uint64_t(64) << 20}});
    ASSERT_TRUE(Longest);
    EXPECT_EQ(Runtime::Component::Wit<std::vector<uint8_t>>::from((*Longest)[0])
                  .size(),
              size_t(64) << 20);
  }

  // 4. Two numbers of the insecure generator.
  {
    auto U = call(*Insts[1], "get-insecure-random-u64", {});
    auto V = call(*Insts[1], "get-insecure-random-u64", {});
    ASSERT_TRUE(U);
    ASSERT_TRUE(V);
    EXPECT_NE(getU64(U), getU64(V));
  }

  // 5. The two halves of the seed.
  {
    auto Seed = call(*Insts[2], "insecure-seed", {});
    ASSERT_TRUE(Seed);
    auto Pair = Runtime::Component::Wit<std::tuple<uint64_t, uint64_t>>::from(
        (*Seed)[0]);
    EXPECT_NE(std::get<0>(Pair), std::get<1>(Pair));
  }
}

} // namespace
