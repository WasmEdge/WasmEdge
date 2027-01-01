// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- wasmedge/test/common/subprocess.h - Child processes of tests ------===//
//
// Part of the WasmEdge Project.
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains a helper that runs a part of a test in a new process.
/// Only a POSIX host has it. On Windows the tests that use it skip. The helper
/// for the tests that leave pending modules is on each host.
///
//===----------------------------------------------------------------------===//
#pragma once

#include "common/defines.h"

#include <gtest/gtest.h>

#include <chrono>

#if !WASMEDGE_OS_WINDOWS

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <spawn.h>
#if WASMEDGE_OS_LINUX
#include <sys/prctl.h>
#endif
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

extern "C" char **environ;

namespace WasmEdge::Subprocess {

/// Soft limits that a child gets right before its body runs. The hard limits
/// stay, so the body can raise a limit again with `raiseLimit`.
struct ChildLimits {
  /// Value of RLIMIT_NPROC. The system counts every thread of the user and not
  /// only those of the child, so only the value 1 has the same effect on each
  /// host: the child cannot start a thread. The system gives a privileged user
  /// no limit, so a child of root first becomes an unprivileged user. If that
  /// is not possible, the limit has no effect.
  std::optional<uint64_t> Threads;
  /// Bytes of address space that the child can map in addition to what it uses
  /// when its body starts. Check `hasAddressSpaceLimit` first.
  std::optional<uint64_t> AddressSpace;
};

struct ChildResult {
  /// Exit code, or the negative number of the signal that ended the child, or
  /// `kNotStarted`.
  int ExitCode;
  bool TimedOut;
  /// Standard output and standard error of the child.
  std::string Output;
};

/// Exit code of a child whose body never ran.
inline constexpr int kNotStarted = -1000;

/// Whether a limit of the address space works here. The runtime of a sanitizer
/// maps far more memory than such a limit leaves.
constexpr bool hasAddressSpaceLimit() noexcept {
#if !WASMEDGE_OS_LINUX || defined(__SANITIZE_THREAD__) ||                      \
    defined(__SANITIZE_ADDRESS__)
  return false;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer) ||     \
    __has_feature(memory_sanitizer)
  return false;
#else
  return true;
#endif
#else
  return true;
#endif
}

/// Set the soft limit of `Resource` to its hard limit.
inline bool raiseLimit(decltype(RLIMIT_AS) Resource) noexcept {
  rlimit Limit{};
  if (getrlimit(Resource, &Limit) != 0) {
    return false;
  }
  Limit.rlim_cur = Limit.rlim_max;
  return setrlimit(Resource, &Limit) == 0;
}

namespace Detail {

/// Environment variable of a child: the number of its call in the test, and the
/// file descriptor that tells the parent that the body runs.
inline constexpr const char kChildVar[] = "WASMEDGE_TEST_CHILD";

/// Environment variable with the path of the emulator that runs this binary.
/// A host that cannot start the binary itself sets it.
inline constexpr const char kEmulatorVar[] = "WASMEDGE_TEST_EMULATOR";

inline bool lowerLimit(decltype(RLIMIT_AS) Resource, uint64_t Value) noexcept {
  rlimit Limit{};
  if (getrlimit(Resource, &Limit) != 0) {
    return false;
  }
  Limit.rlim_cur = std::min(static_cast<rlim_t>(Value), Limit.rlim_max);
  return setrlimit(Resource, &Limit) == 0;
}

/// Turn root into a user with no rights, as far as the host permits it.
inline void dropRoot() noexcept {
  constexpr unsigned Nobody = 65534;
  if (geteuid() != 0 || setgroups(0, nullptr) != 0 || setgid(Nobody) != 0 ||
      setuid(Nobody) != 0) {
    return;
  }
#if WASMEDGE_OS_LINUX
  // The change takes away the access to some files of the own process in
  // procfs, which a leak check needs.
  prctl(PR_SET_DUMPABLE, 1, 0, 0, 0);
#endif
}

inline bool applyLimits(const ChildLimits &Limits) noexcept {
  if (Limits.Threads) {
    dropRoot();
  }
  if (Limits.Threads && !lowerLimit(RLIMIT_NPROC, *Limits.Threads)) {
    return false;
  }
  if (Limits.AddressSpace) {
    unsigned long Pages = 0;
    std::FILE *Statm = std::fopen("/proc/self/statm", "r");
    if (Statm == nullptr) {
      return false;
    }
    const int Count = std::fscanf(Statm, "%lu", &Pages);
    std::fclose(Statm);
    if (Count != 1) {
      return false;
    }
    const uint64_t Used =
        uint64_t(Pages) * static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
    return lowerLimit(RLIMIT_AS, Used + *Limits.AddressSpace);
  }
  return true;
}

/// Run the body in the child and end the process.
[[noreturn]] inline void runBody(const std::function<int()> &Body, int Started,
                                 const ChildLimits &Limits) {
  const char Mark = 1;
  if (!applyLimits(Limits) || write(Started, &Mark, 1) != 1) {
    _exit(1);
  }
  close(Started);
  int Code = Body();
  if (Code == 0 && testing::Test::HasFailure()) {
    Code = 1;
  }
  std::exit(Code);
}

/// Number of earlier calls in this run of the current test.
inline int nextCall(const testing::TestInfo *Info) {
  static const testing::TestInfo *Last = nullptr;
  static testing::TimeInMillis Start = 0;
  static int Calls = 0;
  if (Last != Info || Start != Info->result()->start_timestamp()) {
    Last = Info;
    Start = Info->result()->start_timestamp();
    Calls = 0;
  }
  return Calls++;
}

struct Pipe {
  Pipe() {
    if (pipe(Ends) == 0) {
      fcntl(Ends[0], F_SETFD, FD_CLOEXEC);
      fcntl(Ends[0], F_SETFL, O_NONBLOCK);
    }
  }
  ~Pipe() {
    closeEnd(0);
    closeEnd(1);
  }
  Pipe(const Pipe &) = delete;
  Pipe &operator=(const Pipe &) = delete;
  void closeEnd(int I) {
    if (Ends[I] >= 0) {
      close(Ends[I]);
      Ends[I] = -1;
    }
  }
  /// Append what the pipe holds to `Out`.
  void drain(std::string &Out) const {
    char Buf[4096];
    for (;;) {
      const ssize_t N = read(Ends[0], Buf, sizeof(Buf));
      if (N > 0) {
        Out.append(Buf, static_cast<size_t>(N));
      } else if (N == 0 || errno != EINTR) {
        return;
      }
    }
  }
  int Ends[2] = {-1, -1};
};

} // namespace Detail

/// Run `Body` in a new process and wait for it. The child starts a new image of
/// the test binary, so no thread and no heap of this process is in it. It runs
/// the current test again up to this call, and then the body in place of the
/// rest. A child that still runs after `Limit` is killed.
///
/// The exit code is the result of the body. It is 1 if the body gives 0 and a
/// check of it failed. In the child, the calls before this one do nothing and
/// give the exit code 0. So the test must make its calls in the same order each
/// time, on its main thread.
inline ChildResult runChild(const std::function<int()> &Body,
                            std::chrono::seconds Limit,
                            const ChildLimits &Limits = {}) {
  using Clock = std::chrono::steady_clock;
  const auto *Info = testing::UnitTest::GetInstance()->current_test_info();
  const int Call = Detail::nextCall(Info);
  if (const char *Var = std::getenv(Detail::kChildVar)) {
    int Wanted = 0;
    int Started = 0;
    if (std::sscanf(Var, "%d:%d", &Wanted, &Started) != 2) {
      _exit(1);
    }
    if (Wanted == Call) {
      Detail::runBody(Body, Started, Limits);
    }
    return {0, false, {}};
  }

  ChildResult Res{kNotStarted, false, {}};
  Detail::Pipe Out;
  Detail::Pipe Started;
  if (Out.Ends[1] < 0 || Started.Ends[1] < 0) {
    return Res;
  }
  fcntl(Out.Ends[1], F_SETFD, FD_CLOEXEC);

  std::vector<std::string> Args;
#if WASMEDGE_OS_LINUX
  std::string Image = "/proc/self/exe";
  if (const char *Emulator = std::getenv(Detail::kEmulatorVar)) {
    // For the emulator, the link names the emulator and not this binary.
    std::error_code Code;
    const auto Binary = std::filesystem::read_symlink(Image, Code);
    if (Code) {
      Res.Output = Code.message();
      return Res;
    }
    Image = Emulator;
    Args = {Image, Binary.string()};
  } else {
    Args = {Image};
  }
#else
  std::string Image = testing::internal::GetArgvs().front();
  Args = {Image};
#endif
  Args.insert(Args.end(),
              {"--gtest_filter=" + std::string(Info->test_suite_name()) + "." +
                   Info->name(),
               "--gtest_also_run_disabled_tests", "--gtest_repeat=1",
               "--gtest_output=", "--gtest_color=no"});
  std::vector<std::string> Vars;
  for (char **Var = environ; *Var != nullptr; ++Var) {
    const std::string_view Entry = *Var;
    if (Entry.rfind("GTEST_TOTAL_SHARDS=", 0) != 0 &&
        Entry.rfind("GTEST_SHARD_", 0) != 0) {
      Vars.emplace_back(Entry);
    }
  }
  Vars.push_back(std::string(Detail::kChildVar) + "=" + std::to_string(Call) +
                 ":" + std::to_string(Started.Ends[1]));
  const auto Pointers = [](std::vector<std::string> &Strings) {
    std::vector<char *> List;
    for (auto &S : Strings) {
      List.push_back(S.data());
    }
    List.push_back(nullptr);
    return List;
  };

  posix_spawn_file_actions_t Actions;
  posix_spawn_file_actions_init(&Actions);
  posix_spawn_file_actions_adddup2(&Actions, Out.Ends[1], STDOUT_FILENO);
  posix_spawn_file_actions_adddup2(&Actions, Out.Ends[1], STDERR_FILENO);
  pid_t Pid = 0;
  const int Err = posix_spawn(&Pid, Image.c_str(), &Actions, nullptr,
                              Pointers(Args).data(), Pointers(Vars).data());
  posix_spawn_file_actions_destroy(&Actions);
  if (Err != 0) {
    Res.Output = std::strerror(Err);
    return Res;
  }
  Out.closeEnd(1);
  Started.closeEnd(1);

  const auto Deadline = Clock::now() + Limit;
  int Status = 0;
  for (;;) {
    pollfd Fd{Out.Ends[0], POLLIN, 0};
    if (poll(&Fd, 1, 5) > 0 && (Fd.revents & POLLIN) == 0) {
      // The child closed its output and still runs.
      usleep(5000);
    }
    Out.drain(Res.Output);
    if (waitpid(Pid, &Status, WNOHANG) == Pid) {
      break;
    }
    if (Clock::now() >= Deadline) {
      Res.TimedOut = true;
      kill(Pid, SIGKILL);
      waitpid(Pid, &Status, 0);
      break;
    }
  }
  Out.drain(Res.Output);
  std::string Mark;
  Started.drain(Mark);
  if (!Mark.empty()) {
    Res.ExitCode = WIFEXITED(Status) ? WEXITSTATUS(Status) : -WTERMSIG(Status);
  }
  return Res;
}

} // namespace WasmEdge::Subprocess

#endif

namespace WasmEdge::Subprocess {

/// Run the part `Body` of a test, which leaves modules pending. No collection
/// frees them yet, so they are a leak. The body runs in a child that ends with
/// no leak check. Windows has no such check, so there it runs in this process.
/// A child that still runs after `Limit` is killed.
///
/// The child ends with `_exit`, which also skips the coverage data. So the body
/// does not count in the coverage job until module collections run.
template <typename Fn>
void runWithPendingModules(
    Fn &&Body,
    [[maybe_unused]] std::chrono::seconds Limit = std::chrono::seconds(300)) {
#if WASMEDGE_OS_WINDOWS
  Body();
#else
  const auto Res = runChild(
      [&Body]() -> int {
        Body();
        std::fflush(nullptr);
        _exit(testing::Test::HasFailure() ? 1 : 0);
      },
      Limit);
  EXPECT_FALSE(Res.TimedOut);
  EXPECT_EQ(Res.ExitCode, 0) << Res.Output;
  // The early end skips the exit code of ThreadSanitizer.
  EXPECT_EQ(Res.Output.find("WARNING: ThreadSanitizer"), std::string::npos)
      << Res.Output;
#endif
}

} // namespace WasmEdge::Subprocess
