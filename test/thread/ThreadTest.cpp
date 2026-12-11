// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/thread/ThreadTest.cpp - Multithread test ------------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains tests for running Executor in parallel.
///
//===----------------------------------------------------------------------===//

#include "common/filesystem.h"
#include "common/spdlog.h"
#include "system/fault.h"
#include "vm/vm.h"

#ifdef WASMEDGE_USE_LLVM
#include "llvm/codegen.h"
#include "llvm/compiler.h"
#endif

#include "gtest/gtest.h"

#include <atomic>
#include <csignal>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(SA_SIGINFO)
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace {

#if defined(SA_SIGINFO)
TEST(ThreadTest, FaultHandlerForwarding) {
  EXPECT_EXIT(
      {
        void *Page =
            mmap(nullptr, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (Page == MAP_FAILED) {
          std::_Exit(2);
        }
        std::signal(SIGSEGV, SIG_IGN);
        {
          WasmEdge::Fault F;
        }
        alarm(3);
        (void)*static_cast<volatile char *>(Page);
        std::_Exit(3);
      },
      ::testing::KilledBySignal(SIGSEGV), "");

  EXPECT_EXIT(
      {
        std::signal(SIGSEGV, SIG_IGN);
        {
          WasmEdge::Fault F;
        }
        std::raise(SIGSEGV);
        std::_Exit(0);
      },
      ::testing::ExitedWithCode(0), "");

  EXPECT_EXIT(
      {
        static int SawMask = 0;
        static int SawNodefer = 0;
        static int Called = 0;
        struct sigaction Host {};
        Host.sa_flags = SA_SIGINFO | SA_NODEFER;
        sigemptyset(&Host.sa_mask);
        sigaddset(&Host.sa_mask, SIGUSR1);
        Host.sa_sigaction = [](int, siginfo_t *, void *) {
          Called = 1;
          sigset_t Cur;
          sigprocmask(SIG_SETMASK, nullptr, &Cur);
          SawMask = sigismember(&Cur, SIGUSR1);
          SawNodefer = (sigismember(&Cur, SIGSEGV) == 0) ? 1 : 0;
        };
        sigaction(SIGSEGV, &Host, nullptr);
        {
          WasmEdge::Fault F;
        }
        std::raise(SIGSEGV);
        std::_Exit((Called && SawMask && SawNodefer) ? 0 : 1);
      },
      ::testing::ExitedWithCode(0), "");

  EXPECT_EXIT(
      {
        struct sigaction Host {};
        Host.sa_flags = SA_SIGINFO;
        Host.sa_handler = SIG_IGN;
        sigaction(SIGSEGV, &Host, nullptr);
        {
          WasmEdge::Fault F;
        }
        std::raise(SIGSEGV);
        std::_Exit(0);
      },
      ::testing::ExitedWithCode(0), "");

  EXPECT_EXIT(
      {
        void *Page =
            mmap(nullptr, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (Page == MAP_FAILED) {
          std::_Exit(2);
        }
        struct sigaction Host {};
        Host.sa_flags = SA_SIGINFO;
        Host.sa_handler = SIG_DFL;
        sigaction(SIGSEGV, &Host, nullptr);
        {
          WasmEdge::Fault F;
        }
        alarm(3);
        (void)*static_cast<volatile char *>(Page);
        std::_Exit(3);
      },
      ::testing::KilledBySignal(SIGSEGV), "");
}
#endif

// See mt19937.c for source of this webassembly data.
std::array<WasmEdge::Byte, 1481> MersenneTwister19937{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x01, 0x60,
    0x03, 0x7f, 0x7e, 0x7e, 0x01, 0x7e, 0x03, 0x02, 0x01, 0x00, 0x05, 0x03,
    0x01, 0x00, 0x01, 0x07, 0x0b, 0x01, 0x07, 0x6d, 0x74, 0x31, 0x39, 0x39,
    0x33, 0x37, 0x00, 0x00, 0x0a, 0x9e, 0x0b, 0x01, 0x9b, 0x0b, 0x03, 0x02,
    0x7f, 0x03, 0x7e, 0x01, 0x7b, 0x20, 0x00, 0x20, 0x01, 0x37, 0x03, 0x00,
    0x20, 0x00, 0x41, 0x20, 0x6a, 0x21, 0x03, 0x42, 0x01, 0x21, 0x06, 0x42,
    0x04, 0x21, 0x05, 0x03, 0x7e, 0x20, 0x03, 0x41, 0x18, 0x6b, 0x20, 0x05,
    0x20, 0x01, 0x42, 0x3e, 0x88, 0x20, 0x01, 0x85, 0x42, 0xad, 0xfe, 0xd5,
    0xe4, 0xd4, 0x85, 0xfd, 0xa8, 0xd8, 0x00, 0x7e, 0x7c, 0x42, 0x03, 0x7d,
    0x22, 0x01, 0x37, 0x03, 0x00, 0x20, 0x03, 0x41, 0x10, 0x6b, 0x20, 0x05,
    0x20, 0x01, 0x42, 0x3e, 0x88, 0x20, 0x01, 0x85, 0x42, 0xad, 0xfe, 0xd5,
    0xe4, 0xd4, 0x85, 0xfd, 0xa8, 0xd8, 0x00, 0x7e, 0x7c, 0x42, 0x02, 0x7d,
    0x22, 0x01, 0x37, 0x03, 0x00, 0x20, 0x03, 0x41, 0x08, 0x6b, 0x20, 0x05,
    0x20, 0x01, 0x42, 0x3e, 0x88, 0x20, 0x01, 0x85, 0x42, 0xad, 0xfe, 0xd5,
    0xe4, 0xd4, 0x85, 0xfd, 0xa8, 0xd8, 0x00, 0x7e, 0x7c, 0x42, 0x01, 0x7d,
    0x22, 0x01, 0x37, 0x03, 0x00, 0x20, 0x05, 0x42, 0xb8, 0x02, 0x51, 0x04,
    0x7e, 0x20, 0x00, 0x42, 0xb8, 0x02, 0x37, 0x03, 0xc0, 0x13, 0x02, 0x40,
    0x20, 0x02, 0x50, 0x04, 0x40, 0x42, 0x00, 0x21, 0x02, 0x42, 0xb8, 0x02,
    0x21, 0x05, 0x0c, 0x01, 0x0b, 0x42, 0x00, 0x21, 0x01, 0x03, 0x40, 0x42,
    0x9c, 0x01, 0x21, 0x05, 0x20, 0x00, 0x21, 0x03, 0x03, 0x40, 0x20, 0x03,
    0x20, 0x03, 0xfd, 0x00, 0x03, 0x08, 0x22, 0x08, 0xfd, 0x0c, 0xfe, 0xff,
    0xff, 0x7f, 0x00, 0x00, 0x00, 0x00, 0xfe, 0xff, 0xff, 0x7f, 0x00, 0x00,
    0x00, 0x00, 0xfd, 0x4e, 0x20, 0x03, 0xfd, 0x00, 0x03, 0x00, 0xfd, 0x0c,
    0x00, 0x00, 0x00, 0x80, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x80,
    0xff, 0xff, 0xff, 0xff, 0xfd, 0x4e, 0xfd, 0x50, 0x41, 0x01, 0xfd, 0xcd,
    0x01, 0x20, 0x03, 0x41, 0xe0, 0x09, 0x6a, 0xfd, 0x00, 0x03, 0x00, 0xfd,
    0x51, 0xfd, 0x0c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfd, 0x0c, 0xe9, 0x19, 0x66,
    0xa9, 0x5a, 0x6f, 0x02, 0xb5, 0xe9, 0x19, 0x66, 0xa9, 0x5a, 0x6f, 0x02,
    0xb5, 0xfd, 0x0c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x08, 0xfd, 0x0c, 0x01,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0xfd, 0x4e, 0xfd, 0xd6, 0x01, 0xfd, 0x52, 0xfd, 0x51,
    0xfd, 0x0b, 0x03, 0x00, 0x20, 0x03, 0x41, 0x10, 0x6a, 0x21, 0x03, 0x20,
    0x05, 0x42, 0x02, 0x7d, 0x22, 0x05, 0x42, 0x00, 0x52, 0x0d, 0x00, 0x0b,
    0x42, 0x9a, 0x01, 0x21, 0x05, 0x20, 0x00, 0x21, 0x03, 0x03, 0x40, 0x20,
    0x03, 0x41, 0xe0, 0x09, 0x6a, 0x22, 0x04, 0x20, 0x03, 0x41, 0xe8, 0x09,
    0x6a, 0xfd, 0x00, 0x03, 0x00, 0x22, 0x08, 0xfd, 0x0c, 0xfe, 0xff, 0xff,
    0x7f, 0x00, 0x00, 0x00, 0x00, 0xfe, 0xff, 0xff, 0x7f, 0x00, 0x00, 0x00,
    0x00, 0xfd, 0x4e, 0x20, 0x04, 0xfd, 0x00, 0x03, 0x00, 0xfd, 0x0c, 0x00,
    0x00, 0x00, 0x80, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x80, 0xff,
    0xff, 0xff, 0xff, 0xfd, 0x4e, 0xfd, 0x50, 0x41, 0x01, 0xfd, 0xcd, 0x01,
    0x20, 0x03, 0xfd, 0x00, 0x03, 0x00, 0xfd, 0x51, 0xfd, 0x0c, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0xfd, 0x0c, 0xe9, 0x19, 0x66, 0xa9, 0x5a, 0x6f, 0x02, 0xb5,
    0xe9, 0x19, 0x66, 0xa9, 0x5a, 0x6f, 0x02, 0xb5, 0x20, 0x08, 0xfd, 0x0c,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0xfd, 0x4e, 0xfd, 0x0c, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xfd, 0xd6, 0x01, 0xfd, 0x52, 0xfd, 0x51, 0xfd, 0x0b, 0x03, 0x00, 0x20,
    0x03, 0x41, 0x10, 0x6a, 0x21, 0x03, 0x20, 0x05, 0x42, 0x02, 0x7d, 0x22,
    0x05, 0x42, 0x00, 0x52, 0x0d, 0x00, 0x0b, 0x42, 0x00, 0x21, 0x05, 0x20,
    0x00, 0x42, 0x00, 0x37, 0x03, 0xc0, 0x13, 0x20, 0x00, 0x42, 0x00, 0x20,
    0x00, 0x29, 0x03, 0xb8, 0x13, 0x22, 0x06, 0x42, 0x01, 0x83, 0x7d, 0x42,
    0xe9, 0xb3, 0x98, 0xcb, 0xaa, 0xeb, 0x9b, 0x81, 0xb5, 0x7f, 0x83, 0x20,
    0x00, 0x29, 0x03, 0xd0, 0x09, 0x20, 0x06, 0x42, 0xfe, 0xff, 0xff, 0xff,
    0x07, 0x83, 0x20, 0x00, 0x29, 0x03, 0xb0, 0x13, 0x42, 0x80, 0x80, 0x80,
    0x80, 0x78, 0x83, 0x84, 0x42, 0x01, 0x88, 0x85, 0x85, 0x37, 0x03, 0xb0,
    0x13, 0x20, 0x00, 0x42, 0x00, 0x20, 0x00, 0x29, 0x03, 0x00, 0x22, 0x07,
    0x42, 0x01, 0x83, 0x7d, 0x42, 0xe9, 0xb3, 0x98, 0xcb, 0xaa, 0xeb, 0x9b,
    0x81, 0xb5, 0x7f, 0x83, 0x20, 0x00, 0x29, 0x03, 0xd8, 0x09, 0x20, 0x07,
    0x42, 0xfe, 0xff, 0xff, 0xff, 0x07, 0x83, 0x20, 0x06, 0x42, 0x80, 0x80,
    0x80, 0x80, 0x78, 0x83, 0x84, 0x42, 0x01, 0x88, 0x85, 0x85, 0x37, 0x03,
    0xb8, 0x13, 0x20, 0x01, 0x20, 0x02, 0x7c, 0x21, 0x02, 0x42, 0xc8, 0x7d,
    0x21, 0x01, 0x20, 0x02, 0x42, 0xb8, 0x02, 0x56, 0x0d, 0x00, 0x0b, 0x0b,
    0x20, 0x00, 0x20, 0x02, 0x20, 0x05, 0x7c, 0x22, 0x05, 0x37, 0x03, 0xc0,
    0x13, 0x20, 0x05, 0x42, 0xb8, 0x02, 0x5a, 0x04, 0x40, 0x42, 0x9c, 0x01,
    0x21, 0x05, 0x20, 0x00, 0x21, 0x03, 0x03, 0x40, 0x20, 0x03, 0x20, 0x03,
    0xfd, 0x00, 0x03, 0x08, 0x22, 0x08, 0xfd, 0x0c, 0xfe, 0xff, 0xff, 0x7f,
    0x00, 0x00, 0x00, 0x00, 0xfe, 0xff, 0xff, 0x7f, 0x00, 0x00, 0x00, 0x00,
    0xfd, 0x4e, 0x20, 0x03, 0xfd, 0x00, 0x03, 0x00, 0xfd, 0x0c, 0x00, 0x00,
    0x00, 0x80, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x80, 0xff, 0xff,
    0xff, 0xff, 0xfd, 0x4e, 0xfd, 0x50, 0x41, 0x01, 0xfd, 0xcd, 0x01, 0x20,
    0x03, 0x41, 0xe0, 0x09, 0x6a, 0xfd, 0x00, 0x03, 0x00, 0xfd, 0x51, 0xfd,
    0x0c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0xfd, 0x0c, 0xe9, 0x19, 0x66, 0xa9, 0x5a,
    0x6f, 0x02, 0xb5, 0xe9, 0x19, 0x66, 0xa9, 0x5a, 0x6f, 0x02, 0xb5, 0xfd,
    0x0c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x08, 0xfd, 0x0c, 0x01, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0xfd, 0x4e, 0xfd, 0xd6, 0x01, 0xfd, 0x52, 0xfd, 0x51, 0xfd, 0x0b,
    0x03, 0x00, 0x20, 0x03, 0x41, 0x10, 0x6a, 0x21, 0x03, 0x20, 0x05, 0x42,
    0x02, 0x7d, 0x22, 0x05, 0x42, 0x00, 0x52, 0x0d, 0x00, 0x0b, 0x42, 0x9a,
    0x01, 0x21, 0x05, 0x20, 0x00, 0x21, 0x03, 0x03, 0x40, 0x20, 0x03, 0x41,
    0xe0, 0x09, 0x6a, 0x22, 0x04, 0x20, 0x03, 0x41, 0xe8, 0x09, 0x6a, 0xfd,
    0x00, 0x03, 0x00, 0x22, 0x08, 0xfd, 0x0c, 0xfe, 0xff, 0xff, 0x7f, 0x00,
    0x00, 0x00, 0x00, 0xfe, 0xff, 0xff, 0x7f, 0x00, 0x00, 0x00, 0x00, 0xfd,
    0x4e, 0x20, 0x04, 0xfd, 0x00, 0x03, 0x00, 0xfd, 0x0c, 0x00, 0x00, 0x00,
    0x80, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x80, 0xff, 0xff, 0xff,
    0xff, 0xfd, 0x4e, 0xfd, 0x50, 0x41, 0x01, 0xfd, 0xcd, 0x01, 0x20, 0x03,
    0xfd, 0x00, 0x03, 0x00, 0xfd, 0x51, 0xfd, 0x0c, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xfd, 0x0c, 0xe9, 0x19, 0x66, 0xa9, 0x5a, 0x6f, 0x02, 0xb5, 0xe9, 0x19,
    0x66, 0xa9, 0x5a, 0x6f, 0x02, 0xb5, 0x20, 0x08, 0xfd, 0x0c, 0x01, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0xfd, 0x4e, 0xfd, 0x0c, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfd, 0xd6,
    0x01, 0xfd, 0x52, 0xfd, 0x51, 0xfd, 0x0b, 0x03, 0x00, 0x20, 0x03, 0x41,
    0x10, 0x6a, 0x21, 0x03, 0x20, 0x05, 0x42, 0x02, 0x7d, 0x22, 0x05, 0x42,
    0x00, 0x52, 0x0d, 0x00, 0x0b, 0x20, 0x00, 0x42, 0x00, 0x20, 0x00, 0x29,
    0x03, 0xb8, 0x13, 0x22, 0x01, 0x42, 0x01, 0x83, 0x7d, 0x42, 0xe9, 0xb3,
    0x98, 0xcb, 0xaa, 0xeb, 0x9b, 0x81, 0xb5, 0x7f, 0x83, 0x20, 0x00, 0x29,
    0x03, 0xd0, 0x09, 0x20, 0x01, 0x42, 0xfe, 0xff, 0xff, 0xff, 0x07, 0x83,
    0x20, 0x00, 0x29, 0x03, 0xb0, 0x13, 0x42, 0x80, 0x80, 0x80, 0x80, 0x78,
    0x83, 0x84, 0x42, 0x01, 0x88, 0x85, 0x85, 0x37, 0x03, 0xb0, 0x13, 0x20,
    0x00, 0x42, 0x00, 0x20, 0x00, 0x29, 0x03, 0x00, 0x22, 0x02, 0x42, 0x01,
    0x83, 0x7d, 0x42, 0xe9, 0xb3, 0x98, 0xcb, 0xaa, 0xeb, 0x9b, 0x81, 0xb5,
    0x7f, 0x83, 0x20, 0x00, 0x29, 0x03, 0xd8, 0x09, 0x20, 0x02, 0x42, 0xfe,
    0xff, 0xff, 0xff, 0x07, 0x83, 0x20, 0x01, 0x42, 0x80, 0x80, 0x80, 0x80,
    0x78, 0x83, 0x84, 0x42, 0x01, 0x88, 0x85, 0x85, 0x37, 0x03, 0xb8, 0x13,
    0x42, 0x00, 0x21, 0x05, 0x0b, 0x20, 0x00, 0x20, 0x05, 0x42, 0x01, 0x7c,
    0x37, 0x03, 0xc0, 0x13, 0x20, 0x00, 0x20, 0x05, 0xa7, 0x41, 0x03, 0x74,
    0x6a, 0x29, 0x03, 0x00, 0x22, 0x01, 0x42, 0x1d, 0x88, 0x42, 0xd5, 0xaa,
    0xd5, 0xaa, 0xd5, 0x00, 0x83, 0x20, 0x01, 0x85, 0x22, 0x01, 0x42, 0x11,
    0x86, 0x42, 0x80, 0x80, 0x98, 0xed, 0xfe, 0xff, 0x9f, 0xeb, 0xf1, 0x00,
    0x83, 0x20, 0x01, 0x85, 0x22, 0x01, 0x42, 0x25, 0x86, 0x42, 0x80, 0x80,
    0x80, 0x80, 0x80, 0xdc, 0xfb, 0x7b, 0x83, 0x20, 0x01, 0x85, 0x22, 0x01,
    0x42, 0x2b, 0x88, 0x20, 0x01, 0x85, 0x05, 0x20, 0x06, 0x42, 0x03, 0x7c,
    0x21, 0x07, 0x20, 0x03, 0x20, 0x01, 0x42, 0x3e, 0x88, 0x20, 0x01, 0x85,
    0x42, 0xad, 0xfe, 0xd5, 0xe4, 0xd4, 0x85, 0xfd, 0xa8, 0xd8, 0x00, 0x7e,
    0x22, 0x01, 0x20, 0x05, 0x7c, 0x37, 0x03, 0x00, 0x20, 0x03, 0x41, 0x20,
    0x6a, 0x21, 0x03, 0x20, 0x05, 0x42, 0x04, 0x7c, 0x21, 0x05, 0x20, 0x06,
    0x42, 0x04, 0x7c, 0x21, 0x06, 0x20, 0x01, 0x20, 0x07, 0x7c, 0x21, 0x01,
    0x0c, 0x01, 0x0b, 0x0b, 0x0b,
};
std::array<uint64_t, 4> Answers{
    UINT64_C(7605900683918645917),
    UINT64_C(9082641531226583590),
    UINT64_C(4446454406775736720),
    UINT64_C(9019442596657776185),
};
std::array<WasmEdge::Byte, 122> AtomicThreads32{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x15, 0x03, 0x60,
    0x02, 0x7f, 0x7f, 0x01, 0x7f, 0x60, 0x03, 0x7f, 0x7f, 0x7e, 0x01, 0x7f,
    0x60, 0x03, 0x7f, 0x7e, 0x7e, 0x01, 0x7f, 0x03, 0x04, 0x03, 0x00, 0x01,
    0x02, 0x05, 0x04, 0x01, 0x03, 0x01, 0x01, 0x07, 0x25, 0x04, 0x06, 0x6d,
    0x65, 0x6d, 0x6f, 0x72, 0x79, 0x02, 0x00, 0x06, 0x6e, 0x6f, 0x74, 0x69,
    0x66, 0x79, 0x00, 0x00, 0x06, 0x77, 0x61, 0x69, 0x74, 0x33, 0x32, 0x00,
    0x01, 0x06, 0x77, 0x61, 0x69, 0x74, 0x36, 0x34, 0x00, 0x02, 0x0a, 0x26,
    0x03, 0x0a, 0x00, 0x20, 0x00, 0x20, 0x01, 0xfe, 0x00, 0x02, 0x00, 0x0b,
    0x0c, 0x00, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0xfe, 0x01, 0x02, 0x00,
    0x0b, 0x0c, 0x00, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0xfe, 0x02, 0x03,
    0x00, 0x0b,
};
std::array<WasmEdge::Byte, 255> AtomicThreads64{
    0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x1a, 0x04, 0x60,
    0x02, 0x7e, 0x7f, 0x01, 0x7f, 0x60, 0x01, 0x7e, 0x01, 0x7f, 0x60, 0x03,
    0x7e, 0x7f, 0x7e, 0x01, 0x7f, 0x60, 0x03, 0x7e, 0x7e, 0x7e, 0x01, 0x7f,
    0x03, 0x08, 0x07, 0x00, 0x00, 0x01, 0x02, 0x02, 0x03, 0x03, 0x05, 0x04,
    0x01, 0x07, 0x01, 0x01, 0x07, 0x6c, 0x08, 0x06, 0x6d, 0x65, 0x6d, 0x6f,
    0x72, 0x79, 0x02, 0x00, 0x06, 0x6e, 0x6f, 0x74, 0x69, 0x66, 0x79, 0x00,
    0x00, 0x0d, 0x6e, 0x6f, 0x74, 0x69, 0x66, 0x79, 0x2d, 0x6f, 0x66, 0x66,
    0x73, 0x65, 0x74, 0x00, 0x01, 0x14, 0x6e, 0x6f, 0x74, 0x69, 0x66, 0x79,
    0x2d, 0x77, 0x72, 0x61, 0x70, 0x70, 0x65, 0x64, 0x2d, 0x63, 0x6f, 0x75,
    0x6e, 0x74, 0x00, 0x02, 0x06, 0x77, 0x61, 0x69, 0x74, 0x33, 0x32, 0x00,
    0x03, 0x0d, 0x77, 0x61, 0x69, 0x74, 0x33, 0x32, 0x2d, 0x6f, 0x66, 0x66,
    0x73, 0x65, 0x74, 0x00, 0x04, 0x06, 0x77, 0x61, 0x69, 0x74, 0x36, 0x34,
    0x00, 0x05, 0x0d, 0x77, 0x61, 0x69, 0x74, 0x36, 0x34, 0x2d, 0x6f, 0x66,
    0x66, 0x73, 0x65, 0x74, 0x00, 0x06, 0x0a, 0x5b, 0x07, 0x0a, 0x00, 0x20,
    0x00, 0x20, 0x01, 0xfe, 0x00, 0x02, 0x00, 0x0b, 0x0a, 0x00, 0x20, 0x00,
    0x20, 0x01, 0xfe, 0x00, 0x02, 0x04, 0x0b, 0x0f, 0x00, 0x20, 0x00, 0x42,
    0x81, 0x80, 0x80, 0x80, 0x20, 0xa7, 0xfe, 0x00, 0x02, 0x00, 0x0b, 0x0c,
    0x00, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0xfe, 0x01, 0x02, 0x00, 0x0b,
    0x0c, 0x00, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0xfe, 0x01, 0x02, 0x04,
    0x0b, 0x0c, 0x00, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0xfe, 0x02, 0x03,
    0x00, 0x0b, 0x0c, 0x00, 0x20, 0x00, 0x20, 0x01, 0x20, 0x02, 0xfe, 0x02,
    0x03, 0x08, 0x0b,
};

using namespace std::literals;

TEST(AtomicWaitNotify, Memory32) {
  WasmEdge::Configure Conf;
  Conf.addProposal(WasmEdge::Proposal::Threads);
  WasmEdge::VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(AtomicThreads32));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  {
    auto Result = VM.execute(
        "notify",
        std::initializer_list<WasmEdge::ValVariant>{UINT32_C(4), UINT32_C(1)},
        {WasmEdge::ValType(WasmEdge::TypeCode::I32),
         WasmEdge::ValType(WasmEdge::TypeCode::I32)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(0));
  }
  {
    auto Result = VM.execute("notify",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(65532), UINT32_C(1)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(0));
  }
  {
    auto Result = VM.execute("notify",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(65533), UINT32_C(1)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);
  }
  {
    auto Result = VM.execute("notify",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(65536), UINT32_C(1)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }
  {
    auto Result = VM.execute("wait32",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(65532), UINT32_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(1));
  }
  {
    auto Result = VM.execute("wait32",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(0), UINT32_C(0), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(2));
  }
  {
    auto Result = VM.execute("wait32",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(65533), UINT32_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);
  }
  {
    auto Result = VM.execute("wait32",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(65536), UINT32_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }
  {
    auto Result = VM.execute("wait64",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(65528), UINT64_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(1));
  }
  {
    auto Result = VM.execute("wait64",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(65532), UINT64_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);
  }
  {
    auto Result = VM.execute("wait64",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(65536), UINT64_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }
}

TEST(AtomicWaitNotify, Memory64) {
  WasmEdge::Configure Conf;
  Conf.addProposal(WasmEdge::Proposal::Threads);
  WasmEdge::VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(AtomicThreads64));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  {
    auto Result = VM.execute(
        "notify",
        std::initializer_list<WasmEdge::ValVariant>{UINT64_C(4), UINT32_C(1)},
        {WasmEdge::ValType(WasmEdge::TypeCode::I64),
         WasmEdge::ValType(WasmEdge::TypeCode::I32)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(0));
  }
  {
    auto Result = VM.execute("notify",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65532), UINT32_C(1)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(0));
  }
  {
    auto Result = VM.execute("notify",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65533), UINT32_C(1)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);
  }
  {
    auto Result = VM.execute("notify",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65536), UINT32_C(1)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }
  {
    auto Result = VM.execute("notify-offset",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65528), UINT32_C(1)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(0));
  }
  {
    auto Result = VM.execute("notify-offset",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65532), UINT32_C(1)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }
  {
    auto Result = VM.execute("notify-offset",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(0xFFFFFFFFFFFFFFFC), UINT32_C(1)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }
  {
    auto Result = VM.execute("wait32",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65532), UINT32_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(1));
  }
  {
    auto Result = VM.execute("wait32",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(0), UINT32_C(0), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(2));
  }
  {
    auto Result = VM.execute("wait32",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65533), UINT32_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);
  }
  {
    auto Result = VM.execute("wait32",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65536), UINT32_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }
  {
    auto Result = VM.execute("wait32-offset",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65528), UINT32_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(1));
  }
  {
    auto Result = VM.execute("wait32-offset",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65532), UINT32_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }
  {
    auto Result =
        VM.execute("wait32-offset",
                   std::initializer_list<WasmEdge::ValVariant>{
                       UINT64_C(0xFFFFFFFFFFFFFFFC), UINT32_C(1), UINT64_C(0)},
                   {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                    WasmEdge::ValType(WasmEdge::TypeCode::I32),
                    WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }
  {
    auto Result = VM.execute("wait64",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65528), UINT64_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(1));
  }
  {
    auto Result = VM.execute("wait64",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65532), UINT64_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);
  }
  {
    auto Result = VM.execute("wait64",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65536), UINT64_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }
  {
    auto Result = VM.execute("wait64-offset",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65520), UINT64_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(1));
  }
  {
    auto Result = VM.execute("wait64-offset",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65528), UINT64_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }
  {
    auto Result =
        VM.execute("wait64-offset",
                   std::initializer_list<WasmEdge::ValVariant>{
                       UINT64_C(0xFFFFFFFFFFFFFFF8), UINT64_C(1), UINT64_C(0)},
                   {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                    WasmEdge::ValType(WasmEdge::TypeCode::I64),
                    WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }
  auto *MemInst = VM.getActiveModule()->findMemoryExports("memory");
  ASSERT_NE(MemInst, nullptr);
  {
    std::unique_lock<std::mutex> Locker(MemInst->getWaiterMapMutex());
    auto &WaiterMap = MemInst->getWaiterMap();
    WaiterMap.emplace(std::piecewise_construct,
                      std::forward_as_tuple(UINT64_C(8)),
                      std::forward_as_tuple());
    WaiterMap.emplace(std::piecewise_construct,
                      std::forward_as_tuple(UINT64_C(8)),
                      std::forward_as_tuple());
  }
  {
    auto Result =
        VM.execute("notify-wrapped-count",
                   std::initializer_list<WasmEdge::ValVariant>{UINT64_C(8)},
                   {WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(1));
  }
}

TEST(AsyncExecute, ThreadTest) {
  WasmEdge::Configure Conf;
  WasmEdge::VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(MersenneTwister19937));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  {
    std::array<WasmEdge::Async<WasmEdge::Expect<std::vector<
                   std::pair<WasmEdge::ValVariant, WasmEdge::ValType>>>>,
               4>
        AsyncResults;
    for (uint64_t Index = 0; Index < Answers.size(); ++Index) {
      AsyncResults[Index] =
          VM.asyncExecute("mt19937",
                          std::initializer_list<WasmEdge::ValVariant>{
                              UINT32_C(2504) * static_cast<uint32_t>(Index),
                              UINT64_C(5489), UINT64_C(100000) + Index},
                          {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                           WasmEdge::ValType(WasmEdge::TypeCode::I64),
                           WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    }
    for (uint64_t Index = 0; Index < Answers.size(); ++Index) {
      auto Result = AsyncResults[Index].get();
      ASSERT_TRUE(Result);
      ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I64);
      EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Answers[Index]);
    }
  }
}

TEST(AsyncExecute, GasThreadTest) {
  WasmEdge::Configure Conf;
  Conf.getStatisticsConfigure().setInstructionCounting(true);
  Conf.getStatisticsConfigure().setCostMeasuring(true);
  Conf.getStatisticsConfigure().setTimeMeasuring(true);
  WasmEdge::VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(MersenneTwister19937));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  {
    std::array<WasmEdge::Async<WasmEdge::Expect<std::vector<
                   std::pair<WasmEdge::ValVariant, WasmEdge::ValType>>>>,
               4>
        AsyncResults;
    for (uint64_t Index = 0; Index < Answers.size(); ++Index) {
      AsyncResults[Index] =
          VM.asyncExecute("mt19937",
                          std::initializer_list<WasmEdge::ValVariant>{
                              UINT32_C(2504) * static_cast<uint32_t>(Index),
                              UINT64_C(5489), UINT64_C(100000) + Index},
                          {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                           WasmEdge::ValType(WasmEdge::TypeCode::I64),
                           WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    }
    for (uint64_t Index = 0; Index < Answers.size(); ++Index) {
      auto Result = AsyncResults[Index].get();
      ASSERT_TRUE(Result);
      ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I64);
      EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Answers[Index]);
    }
  }
}

#ifdef WASMEDGE_USE_LLVM

TEST(AtomicWaitNotifyJIT, Memory32) {
  WasmEdge::Configure Conf;
  Conf.addProposal(WasmEdge::Proposal::Threads);
  Conf.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::JIT);
  WasmEdge::VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(AtomicThreads32));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  {
    const auto *FuncInst = VM.getActiveModule()->findFuncExports("notify");
    ASSERT_NE(FuncInst, nullptr);
    EXPECT_TRUE(FuncInst->isCompiledFunction());
  }
  {
    const auto *FuncInst = VM.getActiveModule()->findFuncExports("wait32");
    ASSERT_NE(FuncInst, nullptr);
    EXPECT_TRUE(FuncInst->isCompiledFunction());
  }
  {
    const auto *FuncInst = VM.getActiveModule()->findFuncExports("wait64");
    ASSERT_NE(FuncInst, nullptr);
    EXPECT_TRUE(FuncInst->isCompiledFunction());
  }
  {
    auto Result = VM.execute(
        "notify",
        std::initializer_list<WasmEdge::ValVariant>{UINT32_C(4), UINT32_C(1)},
        {WasmEdge::ValType(WasmEdge::TypeCode::I32),
         WasmEdge::ValType(WasmEdge::TypeCode::I32)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(0));
  }
  {
    auto Result = VM.execute("notify",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(65532), UINT32_C(1)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(0));
  }
  {
    auto Result = VM.execute("notify",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(65533), UINT32_C(1)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);
  }
  {
    auto Result = VM.execute("notify",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(65536), UINT32_C(1)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }
  {
    auto Result = VM.execute("wait32",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(65532), UINT32_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(1));
  }
  {
    auto Result = VM.execute("wait32",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(0), UINT32_C(0), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(2));
  }
  {
    auto Result = VM.execute("wait32",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(65533), UINT32_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);
  }
  {
    auto Result = VM.execute("wait32",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(65536), UINT32_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }
  {
    auto Result = VM.execute("wait64",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(65528), UINT64_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(1));
  }
  {
    auto Result = VM.execute("wait64",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(65532), UINT64_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);
  }
  {
    auto Result = VM.execute("wait64",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT32_C(65536), UINT64_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }
}

TEST(AtomicWaitNotifyJIT, Memory64) {
  WasmEdge::Configure Conf;
  Conf.addProposal(WasmEdge::Proposal::Threads);
  Conf.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::JIT);
  WasmEdge::VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(AtomicThreads64));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  {
    const auto *FuncInst = VM.getActiveModule()->findFuncExports("notify");
    ASSERT_NE(FuncInst, nullptr);
    EXPECT_TRUE(FuncInst->isCompiledFunction());
  }
  {
    const auto *FuncInst =
        VM.getActiveModule()->findFuncExports("notify-offset");
    ASSERT_NE(FuncInst, nullptr);
    EXPECT_TRUE(FuncInst->isCompiledFunction());
  }
  {
    const auto *FuncInst = VM.getActiveModule()->findFuncExports("wait32");
    ASSERT_NE(FuncInst, nullptr);
    EXPECT_TRUE(FuncInst->isCompiledFunction());
  }
  {
    const auto *FuncInst =
        VM.getActiveModule()->findFuncExports("wait32-offset");
    ASSERT_NE(FuncInst, nullptr);
    EXPECT_TRUE(FuncInst->isCompiledFunction());
  }
  {
    const auto *FuncInst = VM.getActiveModule()->findFuncExports("wait64");
    ASSERT_NE(FuncInst, nullptr);
    EXPECT_TRUE(FuncInst->isCompiledFunction());
  }
  {
    const auto *FuncInst =
        VM.getActiveModule()->findFuncExports("wait64-offset");
    ASSERT_NE(FuncInst, nullptr);
    EXPECT_TRUE(FuncInst->isCompiledFunction());
  }
  {
    auto Result = VM.execute(
        "notify",
        std::initializer_list<WasmEdge::ValVariant>{UINT64_C(4), UINT32_C(1)},
        {WasmEdge::ValType(WasmEdge::TypeCode::I64),
         WasmEdge::ValType(WasmEdge::TypeCode::I32)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(0));
  }
  {
    auto Result = VM.execute("notify",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65532), UINT32_C(1)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(0));
  }
  {
    auto Result = VM.execute("notify",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65533), UINT32_C(1)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);
  }
  {
    auto Result = VM.execute("notify",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65536), UINT32_C(1)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }
  {
    auto Result = VM.execute("notify-offset",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65528), UINT32_C(1)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(0));
  }
  {
    auto Result = VM.execute("notify-offset",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65532), UINT32_C(1)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }
  {
    auto Result = VM.execute("notify-offset",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(0xFFFFFFFFFFFFFFFC), UINT32_C(1)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }
  {
    auto Result = VM.execute("wait32",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65532), UINT32_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(1));
  }
  {
    auto Result = VM.execute("wait32",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(0), UINT32_C(0), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(2));
  }
  {
    auto Result = VM.execute("wait32",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65533), UINT32_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);
  }
  {
    auto Result = VM.execute("wait32",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65536), UINT32_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }
  {
    auto Result = VM.execute("wait32-offset",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65528), UINT32_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(1));
  }
  {
    auto Result = VM.execute("wait32-offset",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65532), UINT32_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I32),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }
  {
    auto Result =
        VM.execute("wait32-offset",
                   std::initializer_list<WasmEdge::ValVariant>{
                       UINT64_C(0xFFFFFFFFFFFFFFFC), UINT32_C(1), UINT64_C(0)},
                   {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                    WasmEdge::ValType(WasmEdge::TypeCode::I32),
                    WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }
  {
    auto Result = VM.execute("wait64",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65528), UINT64_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(1));
  }
  {
    auto Result = VM.execute("wait64",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65532), UINT64_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);
  }
  {
    auto Result = VM.execute("wait64",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65536), UINT64_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }
  {
    auto Result = VM.execute("wait64-offset",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65520), UINT64_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(1));
  }
  {
    auto Result = VM.execute("wait64-offset",
                             std::initializer_list<WasmEdge::ValVariant>{
                                 UINT64_C(65528), UINT64_C(1), UINT64_C(0)},
                             {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64),
                              WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }
  {
    auto Result =
        VM.execute("wait64-offset",
                   std::initializer_list<WasmEdge::ValVariant>{
                       UINT64_C(0xFFFFFFFFFFFFFFF8), UINT64_C(1), UINT64_C(0)},
                   {WasmEdge::ValType(WasmEdge::TypeCode::I64),
                    WasmEdge::ValType(WasmEdge::TypeCode::I64),
                    WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_FALSE(Result);
    EXPECT_EQ(Result.error(), WasmEdge::ErrCode::Value::MemoryOutOfBounds);
  }
  auto *MemInst = VM.getActiveModule()->findMemoryExports("memory");
  ASSERT_NE(MemInst, nullptr);
  {
    std::unique_lock<std::mutex> Locker(MemInst->getWaiterMapMutex());
    auto &WaiterMap = MemInst->getWaiterMap();
    WaiterMap.emplace(std::piecewise_construct,
                      std::forward_as_tuple(UINT64_C(8)),
                      std::forward_as_tuple());
    WaiterMap.emplace(std::piecewise_construct,
                      std::forward_as_tuple(UINT64_C(8)),
                      std::forward_as_tuple());
  }
  {
    auto Result =
        VM.execute("notify-wrapped-count",
                   std::initializer_list<WasmEdge::ValVariant>{UINT64_C(8)},
                   {WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    ASSERT_TRUE(Result);
    ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I32);
    EXPECT_EQ((*Result)[0].first.get<uint32_t>(), UINT32_C(1));
  }
}

TEST(AOTAsyncExecute, ThreadTest) {
  WasmEdge::Configure Conf;
  Conf.getCompilerConfigure().setInterruptible(true);
  Conf.getCompilerConfigure().setOutputFormat(
      WasmEdge::CompilerConfigure::OutputFormat::Native);
  Conf.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::AOT);
  const auto Path = std::filesystem::temp_directory_path() /
                    WasmEdge::u8path("ThreadTest" WASMEDGE_LIB_EXTENSION);
  {
    WasmEdge::Loader::Loader Loader(Conf);
    WasmEdge::Validator::Validator ValidatorEngine(Conf);
    WasmEdge::LLVM::Compiler Compiler(Conf);
    WasmEdge::LLVM::CodeGen CodeGen(Conf);
    ASSERT_TRUE(Compiler.checkConfigure());
    auto Module = *Loader.parseModule(MersenneTwister19937);
    ASSERT_TRUE(ValidatorEngine.validate(*Module));
    auto Data = Compiler.compile(*Module);
    ASSERT_TRUE(Data);
    ASSERT_TRUE(CodeGen.codegen(MersenneTwister19937, std::move(*Data), Path));
  }

  WasmEdge::VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(Path));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  {
    std::array<WasmEdge::Async<WasmEdge::Expect<std::vector<
                   std::pair<WasmEdge::ValVariant, WasmEdge::ValType>>>>,
               4>
        AsyncResults;
    for (uint64_t Index = 0; Index < Answers.size(); ++Index) {
      AsyncResults[Index] =
          VM.asyncExecute("mt19937",
                          std::initializer_list<WasmEdge::ValVariant>{
                              UINT32_C(2504) * static_cast<uint32_t>(Index),
                              UINT64_C(5489), UINT64_C(100000) + Index},
                          {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                           WasmEdge::ValType(WasmEdge::TypeCode::I64),
                           WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    }
    for (uint64_t Index = 0; Index < Answers.size(); ++Index) {
      auto Result = AsyncResults[Index].get();
      ASSERT_TRUE(Result);
      ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I64);
      EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Answers[Index]);
    }
  }
  VM.cleanup();
  EXPECT_NO_THROW(std::filesystem::remove(Path));
}

TEST(AOTAsyncExecute, GasThreadTest) {
  WasmEdge::Configure Conf;
  Conf.getCompilerConfigure().setInterruptible(true);
  Conf.getStatisticsConfigure().setInstructionCounting(true);
  Conf.getStatisticsConfigure().setCostMeasuring(true);
  Conf.getStatisticsConfigure().setTimeMeasuring(true);
  Conf.getCompilerConfigure().setOutputFormat(
      WasmEdge::CompilerConfigure::OutputFormat::Native);
  Conf.getRuntimeConfigure().setRunMode(WasmEdge::RunMode::AOT);
  auto Path = std::filesystem::temp_directory_path() /
              WasmEdge::u8path("AOTGasTest" WASMEDGE_LIB_EXTENSION);

  {
    WasmEdge::Loader::Loader Loader(Conf);
    WasmEdge::Validator::Validator ValidatorEngine(Conf);
    WasmEdge::LLVM::Compiler Compiler(Conf);
    WasmEdge::LLVM::CodeGen CodeGen(Conf);
    ASSERT_TRUE(Compiler.checkConfigure());
    auto Module = *Loader.parseModule(MersenneTwister19937);
    ASSERT_TRUE(ValidatorEngine.validate(*Module));
    auto Data = Compiler.compile(*Module);
    ASSERT_TRUE(Data);
    ASSERT_TRUE(CodeGen.codegen(MersenneTwister19937, std::move(*Data), Path));
  }

  WasmEdge::VM::VM VM(Conf);
  ASSERT_TRUE(VM.loadWasm(Path));
  ASSERT_TRUE(VM.validate());
  ASSERT_TRUE(VM.instantiate());
  {
    std::array<WasmEdge::Async<WasmEdge::Expect<std::vector<
                   std::pair<WasmEdge::ValVariant, WasmEdge::ValType>>>>,
               4>
        AsyncResults;
    for (uint64_t Index = 0; Index < Answers.size(); ++Index) {
      AsyncResults[Index] =
          VM.asyncExecute("mt19937",
                          std::initializer_list<WasmEdge::ValVariant>{
                              UINT32_C(2504) * static_cast<uint32_t>(Index),
                              UINT64_C(5489), UINT64_C(100000) + Index},
                          {WasmEdge::ValType(WasmEdge::TypeCode::I32),
                           WasmEdge::ValType(WasmEdge::TypeCode::I64),
                           WasmEdge::ValType(WasmEdge::TypeCode::I64)});
    }
    for (uint64_t Index = 0; Index < Answers.size(); ++Index) {
      auto Result = AsyncResults[Index].get();
      ASSERT_TRUE(Result);
      ASSERT_EQ((*Result)[0].second.getCode(), WasmEdge::TypeCode::I64);
      EXPECT_EQ((*Result)[0].first.get<uint64_t>(), Answers[Index]);
    }
  }
  VM.cleanup();
  EXPECT_NO_THROW(std::filesystem::remove(Path));
}

#endif

#if defined(SA_SIGINFO)
TEST(ThreadTest, FaultHandlerRace) {
  void *GuardPage =
      mmap(nullptr, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  ASSERT_NE(GuardPage, MAP_FAILED);

  std::atomic<bool> Stop{false};
  std::thread Caller([&]() {
    while (!Stop.load(std::memory_order_relaxed)) {
      WasmEdge::Fault F;
    }
  });
  struct CleanupGuard {
    std::atomic<bool> &StopFlag;
    std::thread &T;
    void *Page;
    ~CleanupGuard() {
      StopFlag.store(true, std::memory_order_relaxed);
      if (T.joinable()) {
        T.join();
      }
      munmap(Page, 4096);
    }
  } Guard{Stop, Caller, GuardPage};

  for (int I = 0; I < 10000; ++I) {
    WasmEdge::Fault F;
    int Code = setjmp(F.buffer());
    if (Code == 0) {
      (void)*static_cast<volatile char *>(GuardPage);
      FAIL() << "SIGSEGV was not caught by Fault handler";
    }
    EXPECT_EQ(static_cast<uint32_t>(Code),
              static_cast<uint32_t>(WasmEdge::ErrCode::Value::MemoryOutOfBounds));
  }
}
#endif

} // namespace

GTEST_API_ int main(int argc, char **argv) {
  WasmEdge::Log::setErrorLoggingLevel();
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
