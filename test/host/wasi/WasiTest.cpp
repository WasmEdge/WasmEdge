// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "common/defines.h"
#include "common/filesystem.h"
#include "common/types.h"
#include "host/wasi/wasibase.h"
#include "host/wasi/wasifunc.h"
#include "runtime/instance/module.h"
#include "system/winapi.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <future>
#include <gtest/gtest.h>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>
#if !WASMEDGE_OS_WINDOWS
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#endif
#if WASMEDGE_OS_LINUX
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#endif

using namespace std::literals;

namespace {

void writeDummyMemoryContent(
    WasmEdge::Runtime::Instance::MemoryInstance &MemInst) noexcept {
  std::fill_n(MemInst.getPointer<uint8_t *>(0), 64, UINT8_C(0xa5));
}

void writeString(WasmEdge::Runtime::Instance::MemoryInstance &MemInst,
                 std::string_view String, uint32_t Ptr) noexcept {
  std::copy(String.begin(), String.end(), MemInst.getPointer<uint8_t *>(Ptr));
}

void writeAddress(WasmEdge::Runtime::Instance::MemoryInstance &MemInst,
                  WasmEdge::Span<const uint8_t> Address, uint32_t Ptr) {
  const uint32_t BufPtr = Ptr + sizeof(__wasi_address_t);
  std::copy(Address.begin(), Address.end(),
            MemInst.getPointer<uint8_t *>(BufPtr));

  __wasi_address_t WasiAddress;
  WasiAddress.buf = WasmEdge::EndianValue(BufPtr).le();
  WasiAddress.buf_len =
      WasmEdge::EndianValue(static_cast<__wasi_size_t>(Address.size())).le();

  std::memcpy(MemInst.getPointer<__wasi_address_t *>(Ptr), &WasiAddress,
              sizeof(__wasi_address_t));
}

#if !WASMEDGE_OS_WINDOWS
__wasi_errno_t convertErrno(int SysErrno) noexcept {
  switch (SysErrno) {
  case 0:
    return __WASI_ERRNO_SUCCESS;
  case E2BIG:
    return __WASI_ERRNO_2BIG;
  case EACCES:
    return __WASI_ERRNO_ACCES;
  case EADDRINUSE:
    return __WASI_ERRNO_ADDRINUSE;
  case EADDRNOTAVAIL:
    return __WASI_ERRNO_ADDRNOTAVAIL;
  case EAFNOSUPPORT:
    return __WASI_ERRNO_AFNOSUPPORT;
  case EAGAIN:
    return __WASI_ERRNO_AGAIN;
  case EALREADY:
    return __WASI_ERRNO_ALREADY;
  case EBADF:
    return __WASI_ERRNO_BADF;
  case EBADMSG:
    return __WASI_ERRNO_BADMSG;
  case EBUSY:
    return __WASI_ERRNO_BUSY;
  case ECANCELED:
    return __WASI_ERRNO_CANCELED;
  case ECHILD:
    return __WASI_ERRNO_CHILD;
  case ECONNABORTED:
    return __WASI_ERRNO_CONNABORTED;
  case ECONNREFUSED:
    return __WASI_ERRNO_CONNREFUSED;
  case ECONNRESET:
    return __WASI_ERRNO_CONNRESET;
  case EDEADLK:
    return __WASI_ERRNO_DEADLK;
  case EDESTADDRREQ:
    return __WASI_ERRNO_DESTADDRREQ;
  case EDOM:
    return __WASI_ERRNO_DOM;
  case EDQUOT:
    return __WASI_ERRNO_DQUOT;
  case EEXIST:
    return __WASI_ERRNO_EXIST;
  case EFAULT:
    return __WASI_ERRNO_FAULT;
  case EFBIG:
    return __WASI_ERRNO_FBIG;
  case EHOSTUNREACH:
    return __WASI_ERRNO_HOSTUNREACH;
  case EIDRM:
    return __WASI_ERRNO_IDRM;
  case EILSEQ:
    return __WASI_ERRNO_ILSEQ;
  case EINPROGRESS:
    return __WASI_ERRNO_INPROGRESS;
  case EINTR:
    return __WASI_ERRNO_INTR;
  case EINVAL:
    return __WASI_ERRNO_INVAL;
  case EIO:
    return __WASI_ERRNO_IO;
  case EISCONN:
    return __WASI_ERRNO_ISCONN;
  case EISDIR:
    return __WASI_ERRNO_ISDIR;
  case ELOOP:
    return __WASI_ERRNO_LOOP;
  case EMFILE:
    return __WASI_ERRNO_MFILE;
  case EMLINK:
    return __WASI_ERRNO_MLINK;
  case EMSGSIZE:
    return __WASI_ERRNO_MSGSIZE;
  case EMULTIHOP:
    return __WASI_ERRNO_MULTIHOP;
  case ENAMETOOLONG:
    return __WASI_ERRNO_NAMETOOLONG;
  case ENETDOWN:
    return __WASI_ERRNO_NETDOWN;
  case ENETRESET:
    return __WASI_ERRNO_NETRESET;
  case ENETUNREACH:
    return __WASI_ERRNO_NETUNREACH;
  case ENFILE:
    return __WASI_ERRNO_NFILE;
  case ENOBUFS:
    return __WASI_ERRNO_NOBUFS;
  case ENODEV:
    return __WASI_ERRNO_NODEV;
  case ENOENT:
    return __WASI_ERRNO_NOENT;
  case ENOEXEC:
    return __WASI_ERRNO_NOEXEC;
  case ENOLCK:
    return __WASI_ERRNO_NOLCK;
  case ENOLINK:
    return __WASI_ERRNO_NOLINK;
  case ENOMEM:
    return __WASI_ERRNO_NOMEM;
  case ENOMSG:
    return __WASI_ERRNO_NOMSG;
  case ENOPROTOOPT:
    return __WASI_ERRNO_NOPROTOOPT;
  case ENOSPC:
    return __WASI_ERRNO_NOSPC;
  case ENOSYS:
    return __WASI_ERRNO_NOSYS;
  case ENOTCONN:
    return __WASI_ERRNO_NOTCONN;
  case ENOTDIR:
    return __WASI_ERRNO_NOTDIR;
  case ENOTEMPTY:
    return __WASI_ERRNO_NOTEMPTY;
  case ENOTRECOVERABLE:
    return __WASI_ERRNO_NOTRECOVERABLE;
  case ENOTSOCK:
    return __WASI_ERRNO_NOTSOCK;
  case ENOTSUP:
    return __WASI_ERRNO_NOTSUP;
  case ENOTTY:
    return __WASI_ERRNO_NOTTY;
  case ENXIO:
    return __WASI_ERRNO_NXIO;
  case EOVERFLOW:
    return __WASI_ERRNO_OVERFLOW;
  case EOWNERDEAD:
    return __WASI_ERRNO_OWNERDEAD;
  case EPERM:
    return __WASI_ERRNO_PERM;
  case EPIPE:
    return __WASI_ERRNO_PIPE;
  case EPROTO:
    return __WASI_ERRNO_PROTO;
  case EPROTONOSUPPORT:
    return __WASI_ERRNO_PROTONOSUPPORT;
  case EPROTOTYPE:
    return __WASI_ERRNO_PROTOTYPE;
  case ERANGE:
    return __WASI_ERRNO_RANGE;
  case EROFS:
    return __WASI_ERRNO_ROFS;
  case ESPIPE:
    return __WASI_ERRNO_SPIPE;
  case ESRCH:
    return __WASI_ERRNO_SRCH;
  case ESTALE:
    return __WASI_ERRNO_STALE;
  case ETIMEDOUT:
    return __WASI_ERRNO_TIMEDOUT;
  case ETXTBSY:
    return __WASI_ERRNO_TXTBSY;
  case EXDEV:
    return __WASI_ERRNO_XDEV;
  default:
    assumingUnreachable();
  }
}

__wasi_timestamp_t convertTimespec(const timespec &Timespec) noexcept {
  std::chrono::nanoseconds Time = std::chrono::seconds(Timespec.tv_sec);
  Time += std::chrono::nanoseconds(Timespec.tv_nsec);
  return static_cast<__wasi_timestamp_t>(Time.count());
}
#else

__wasi_timestamp_t
convertFiletime(WasmEdge::winapi::FILETIME_ FileTime) noexcept {
  using std::chrono::duration_cast;
  using std::chrono::nanoseconds;
  using FiletimeDuration = std::chrono::duration<
      uint64_t, std::ratio_multiply<std::ratio<100, 1>,
                                    std::chrono::nanoseconds::period>>;
  // from 1601-01-01 to 1970-01-01, 134774 days
  constexpr const FiletimeDuration NTToUnixEpoch =
      std::chrono::seconds{134774LL * 86400LL};
  WasmEdge::winapi::ULARGE_INTEGER_ Temp = {
      /* LowPart */ FileTime.dwLowDateTime,
      /* HighPart */ FileTime.dwHighDateTime};
  auto Duration = duration_cast<nanoseconds>(FiletimeDuration{Temp.QuadPart} -
                                             NTToUnixEpoch);
  return static_cast<__wasi_timestamp_t>(Duration.count());
}
#endif

// PollOneoff may miss a read event right after the server sends data on macOS
// and Windows, so give the data time to arrive.
void sleepForMacWin() noexcept {
#if WASMEDGE_OS_MACOS || WASMEDGE_OS_WINDOWS
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
#endif
}

enum class ServerAction {
  None,
  Stop,
  Start,
  Send,
  Recv,
};

// Change the flags under the mutex. Otherwise the other thread can miss the
// notification between its check of the flag and its sleep.
void postAction(std::atomic<ServerAction> &Action, ServerAction Act,
                std::condition_variable &ActionRequested,
                std::mutex &Mutex) noexcept {
  {
    std::lock_guard<std::mutex> Lock(Mutex);
    Action.store(Act);
  }
  ActionRequested.notify_one();
}

void postDone(std::mutex &Mutex, std::condition_variable &ActionProcessed,
              std::atomic_bool &ActionDone) noexcept {
  {
    std::lock_guard<std::mutex> Lock(Mutex);
    ActionDone.store(true);
  }
  ActionProcessed.notify_one();
}

void requestAction(std::atomic<ServerAction> &Action, ServerAction Act,
                   std::condition_variable &ActionRequested, std::mutex &Mutex,
                   std::condition_variable &ActionProcessed,
                   std::atomic_bool &ActionDone) noexcept {
  postAction(Action, Act, ActionRequested, Mutex);
  {
    std::unique_lock<std::mutex> Lock(Mutex);
    ActionProcessed.wait(Lock, [&]() { return ActionDone.exchange(false); });
  }
}

template <typename SockSendT>
void writeUntilFull(WasmEdge::Runtime::Instance::MemoryInstance &MemInst,
                    WasmEdge::Runtime::CallingFrame &CallFrame,
                    SockSendT &WasiSockSend, int32_t Fd) {
  using namespace std::literals;
  std::array<WasmEdge::ValVariant, 1> Errno;
  while (true) {
    const uint32_t IOVecSize = 1;
    const uint32_t NWrittenPtr = 0;
    const uint32_t RoFlagsPtr = NWrittenPtr + sizeof(__wasi_size_t);
    const uint32_t IOVecPtr = RoFlagsPtr + sizeof(__wasi_size_t);
    const uint32_t DataPtr = IOVecPtr + sizeof(__wasi_iovec_t) * IOVecSize;
    const uint32_t SiFlags = 0;
    const auto Data = "somedata"sv;
    writeString(MemInst, Data, DataPtr);
    auto IOVec = MemInst.getSpan<__wasi_ciovec_t>(IOVecPtr, IOVecSize);
    IOVec[0].buf = WasmEdge::EndianValue(DataPtr).le();
    IOVec[0].buf_len =
        WasmEdge::EndianValue(static_cast<__wasi_size_t>(Data.size())).le();
    EXPECT_TRUE(
        WasiSockSend.run(CallFrame,
                         std::initializer_list<WasmEdge::ValVariant>{
                             Fd, IOVecPtr, IOVecSize, SiFlags, NWrittenPtr},
                         Errno));
    if (Errno[0].get<int32_t>() != __WASI_ERRNO_SUCCESS) {
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_AGAIN);
      break;
    }
  }
}

} // namespace

TEST(WasiTest, Args) {
  WasmEdge::Host::WASI::Environ Env;
  WasmEdge::Runtime::Instance::ModuleInstance Mod("");
  Mod.addHostMemory(
      "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                    WasmEdge::AST::MemoryType(1)));
  auto *MemInstPtr = Mod.findMemoryExports("memory");
  ASSERT_TRUE(MemInstPtr != nullptr);
  auto &MemInst = *MemInstPtr;
  WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

  WasmEdge::Host::WasiArgsSizesGet WasiArgsSizesGet(Env);
  WasmEdge::Host::WasiArgsGet WasiArgsGet(Env);
  std::array<WasmEdge::ValVariant, 1> Errno;

  // args: test\0
  Env.init({}, "test"s, {}, {});
  writeDummyMemoryContent(MemInst);
  EXPECT_TRUE(WasiArgsSizesGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(4)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(0)).le(),
      UINT32_C(1));
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(4)).le(),
      UINT32_C(5));

  EXPECT_TRUE(WasiArgsGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(4)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(0)).le(),
      UINT32_C(4));
  EXPECT_STREQ(MemInst.getPointer<const char *>(4), "test");
  Env.fini();

  // args: test\0 abc\0
  Env.init({}, "test"s, {"abc"s}, {});
  writeDummyMemoryContent(MemInst);
  EXPECT_TRUE(WasiArgsSizesGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(4)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(0)).le(),
      UINT32_C(2));
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(4)).le(),
      UINT32_C(9));

  EXPECT_TRUE(WasiArgsGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(8)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(0)).le(),
      UINT32_C(8));
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(4)).le(),
      UINT32_C(13));
  EXPECT_STREQ(MemInst.getPointer<const char *>(8), "test");
  EXPECT_STREQ(MemInst.getPointer<const char *>(13), "abc");
  Env.fini();

  // args: test\0 \0
  Env.init({}, "test"s, {""s}, {});
  writeDummyMemoryContent(MemInst);
  EXPECT_TRUE(WasiArgsSizesGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(4)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(0)).le(),
      UINT32_C(2));
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(4)).le(),
      UINT32_C(6));

  EXPECT_TRUE(WasiArgsGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(8)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(0)).le(),
      UINT32_C(8));
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(4)).le(),
      UINT32_C(13));
  EXPECT_STREQ(MemInst.getPointer<const char *>(8), "test");
  EXPECT_STREQ(MemInst.getPointer<const char *>(13), "");
  Env.fini();

  // invalid pointer
  Env.init({}, "test"s, {}, {});
  writeDummyMemoryContent(MemInst);
  EXPECT_TRUE(WasiArgsSizesGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(65536), UINT32_C(4)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_FAULT);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(4)).le(),
      UINT32_C(0xa5a5a5a5));
  EXPECT_TRUE(WasiArgsSizesGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(65536)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_FAULT);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(0)).le(),
      UINT32_C(0xa5a5a5a5));

  EXPECT_TRUE(WasiArgsGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(65536), UINT32_C(8)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_FAULT);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(8)).le(),
      UINT32_C(0xa5a5a5a5));
  EXPECT_TRUE(WasiArgsGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(65536)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_FAULT);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(0)).le(),
      UINT32_C(0xa5a5a5a5));
  Env.fini();
}

TEST(WasiTest, Envs) {
  WasmEdge::Host::WASI::Environ Env;
  WasmEdge::Runtime::Instance::ModuleInstance Mod("");
  Mod.addHostMemory(
      "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                    WasmEdge::AST::MemoryType(1)));
  auto *MemInstPtr = Mod.findMemoryExports("memory");
  ASSERT_TRUE(MemInstPtr != nullptr);
  auto &MemInst = *MemInstPtr;
  WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

  WasmEdge::Host::WasiEnvironSizesGet WasiEnvironSizesGet(Env);
  WasmEdge::Host::WasiEnvironGet WasiEnvironGet(Env);
  std::array<WasmEdge::ValVariant, 1> Errno;

  // envs:
  Env.init({}, "test"s, {}, {});
  writeDummyMemoryContent(MemInst);
  EXPECT_TRUE(WasiEnvironSizesGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(4)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(0)).le(),
      UINT32_C(0));
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(4)).le(),
      UINT32_C(0));

  MemInst.storeValue(UINT32_C(0xdeadbeef), 0);
  EXPECT_TRUE(WasiEnvironGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(0)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(0)).le(),
      UINT32_C(0xdeadbeef));
  Env.fini();

  // envs: a=b\0
  Env.init({}, "test"s, {}, {"a=b"s});
  writeDummyMemoryContent(MemInst);
  EXPECT_TRUE(WasiEnvironSizesGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(4)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(0)).le(),
      UINT32_C(1));
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(4)).le(),
      UINT32_C(4));

  EXPECT_TRUE(WasiEnvironGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(4)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(0)).le(),
      UINT32_C(4));
  EXPECT_STREQ(MemInst.getPointer<const char *>(4), "a=b");
  Env.fini();

  // envs: a=b\0 TEST=TEST=Test\0
  Env.init({}, "test"s, {}, {"a=b"s, "TEST=TEST=TEST"s});
  writeDummyMemoryContent(MemInst);
  EXPECT_TRUE(WasiEnvironSizesGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(4)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(0)).le(),
      UINT32_C(2));
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(4)).le(),
      UINT32_C(19));

  EXPECT_TRUE(WasiEnvironGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(12)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(0)).le(),
      UINT32_C(12));
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(4)).le(),
      UINT32_C(16));
  EXPECT_STREQ(MemInst.getPointer<const char *>(12), "a=b");
  EXPECT_STREQ(MemInst.getPointer<const char *>(16), "TEST=TEST=TEST");
  Env.fini();

  // invalid pointer
  Env.init({}, "test"s, {}, {});
  writeDummyMemoryContent(MemInst);
  EXPECT_TRUE(WasiEnvironSizesGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(65536), UINT32_C(4)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_FAULT);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(4)).le(),
      UINT32_C(0xa5a5a5a5));
  EXPECT_TRUE(WasiEnvironSizesGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(65536)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_FAULT);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(0)).le(),
      UINT32_C(0xa5a5a5a5));

  EXPECT_TRUE(WasiEnvironGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(65536), UINT32_C(8)},
      Errno));
  // success on zero-size write
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(8)).le(),
      UINT32_C(0xa5a5a5a5));
  EXPECT_TRUE(WasiEnvironGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(65536)},
      Errno));
  // success on zero-size write
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(0)).le(),
      UINT32_C(0xa5a5a5a5));
  Env.fini();

  Env.init({}, "test"s, {}, {"a=b"s});
  writeDummyMemoryContent(MemInst);
  EXPECT_TRUE(WasiEnvironSizesGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(65536), UINT32_C(4)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_FAULT);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(4)).le(),
      UINT32_C(0xa5a5a5a5));
  EXPECT_TRUE(WasiEnvironSizesGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(65536)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_FAULT);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(0)).le(),
      UINT32_C(0xa5a5a5a5));

  EXPECT_TRUE(WasiEnvironGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(65536), UINT32_C(8)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_FAULT);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(8)).le(),
      UINT32_C(0xa5a5a5a5));
  EXPECT_TRUE(WasiEnvironGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(65536)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_FAULT);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(0)).le(),
      UINT32_C(0xa5a5a5a5));
  Env.fini();
}

TEST(WasiTest, PollOneoffSocket) {
  // Test poll_oneoff on sockets.
  //
  //   1.  Sockets of the V1 API.
  //   2.  Sockets of the V1 API, polled for read and write.
  //   3.  Sockets of the V2 API.
  //   4.  Sockets of the V2 API, polled for read and write.

  // Sockets of the V1 API.
  {
    std::atomic<ServerAction> Action(ServerAction::Start);
    std::atomic_bool ActionDone(false);
    std::mutex Mutex;
    std::condition_variable ActionRequested;
    std::condition_variable ActionProcessed;
    const std::array<uint8_t, 4> Address{127, 0, 0, 1};
    const uint32_t Port = 18001;

    std::thread Server([&]() {
      WasmEdge::Host::WASI::Environ Env;
      WasmEdge::Runtime::Instance::ModuleInstance Mod("");
      Mod.addHostMemory(
          "memory",
          std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
              WasmEdge::AST::MemoryType(1)));
      auto *MemInstPtr = Mod.findMemoryExports("memory");
      ASSERT_TRUE(MemInstPtr != nullptr);
      auto &MemInst = *MemInstPtr;
      WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

      WasmEdge::Host::WasiFdClose WasiFdClose(Env);
      WasmEdge::Host::WasiFdFdstatSetFlags WasiFdFdstatSetFlags(Env);
      WasmEdge::Host::WasiSockAcceptV1 WasiSockAccept(Env);
      WasmEdge::Host::WasiSockBindV1 WasiSockBind(Env);
      WasmEdge::Host::WasiSockListenV1 WasiSockListen(Env);
      WasmEdge::Host::WasiSockOpenV1 WasiSockOpen(Env);
      WasmEdge::Host::WasiSockRecvV1 WasiSockRecv(Env);
      WasmEdge::Host::WasiSockSendV1 WasiSockSend(Env);
      WasmEdge::Host::WasiSockSetOpt WasiSockSetOpt(Env);

      std::array<WasmEdge::ValVariant, 1> Errno;
      const uint32_t FdPtr = 0;
      const uint32_t AddressPtr = 4;
      const int32_t Backlog = 1;
      int32_t ConnectionFd = -1;

      Env.init({}, "test"s, {}, {});
      while (true) {
        {
          std::unique_lock<std::mutex> Lock(Mutex);
          ActionRequested.wait(Lock,
                               [&]() { return Action != ServerAction::None; });
        }
        switch (
            Action.exchange(ServerAction::None, std::memory_order_acquire)) {
        case ServerAction::None: {
          continue;
        }
        case ServerAction::Stop: {
          // close socket
          EXPECT_TRUE(WasiFdClose.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{ConnectionFd},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          Env.fini();
          return;
        }
        case ServerAction::Start: {
          int32_t ServerFd = -1;
          // open socket
          EXPECT_TRUE(WasiSockOpen.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{
                  static_cast<uint32_t>(__WASI_ADDRESS_FAMILY_INET4),
                  static_cast<uint32_t>(__WASI_SOCK_TYPE_SOCK_STREAM), FdPtr},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
          EXPECT_TRUE((MemInst.loadValue(ServerFd, FdPtr)));

          // set socket options
          const uint32_t SockOptionsPtr = 0;
          const uint32_t One = 1;
          MemInst.storeValue(One, SockOptionsPtr);
          EXPECT_TRUE(WasiSockSetOpt.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{
                  ServerFd,
                  static_cast<uint32_t>(__WASI_SOCK_OPT_LEVEL_SOL_SOCKET),
                  static_cast<uint32_t>(__WASI_SOCK_OPT_SO_REUSEADDR),
                  static_cast<uint32_t>(SockOptionsPtr),
                  static_cast<uint32_t>(sizeof(One))},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          // bind port
          writeAddress(MemInst, Address, AddressPtr);
          EXPECT_TRUE(
              WasiSockBind.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   ServerFd, AddressPtr, Port},
                               Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          // listen port
          EXPECT_TRUE(WasiSockListen.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{ServerFd, Backlog},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          postDone(Mutex, ActionProcessed, ActionDone);

          // accept port
          EXPECT_TRUE(WasiSockAccept.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{ServerFd, FdPtr},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
          EXPECT_TRUE((MemInst.loadValue(ConnectionFd, FdPtr)));

          // close socket
          EXPECT_TRUE(WasiFdClose.run(
              CallFrame, std::initializer_list<WasmEdge::ValVariant>{ServerFd},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          // set nonblock flag
          EXPECT_TRUE(WasiFdFdstatSetFlags.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{
                  ConnectionFd, static_cast<uint32_t>(__WASI_FDFLAGS_NONBLOCK)},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          continue;
        }
        case ServerAction::Send: {
          const uint32_t IOVecSize = 1;
          const uint32_t NWrittenPtr = 0;
          const uint32_t IOVecPtr = NWrittenPtr + sizeof(__wasi_size_t);
          const uint32_t DataPtr =
              IOVecPtr + sizeof(__wasi_ciovec_t) * IOVecSize;
          const uint32_t SiFlags = 0;
          const auto Data = "server"sv;
          writeString(MemInst, Data, DataPtr);
          auto IOVec = MemInst.getSpan<__wasi_ciovec_t>(IOVecPtr, IOVecSize);
          IOVec[0].buf = WasmEdge::EndianValue(DataPtr).le();
          IOVec[0].buf_len =
              WasmEdge::EndianValue(static_cast<__wasi_size_t>(Data.size()))
                  .le();
          EXPECT_TRUE(WasiSockSend.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{
                  ConnectionFd, IOVecPtr, IOVecSize, SiFlags, NWrittenPtr},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
          __wasi_size_t NWritten;
          EXPECT_TRUE((MemInst.loadValue(NWritten, NWrittenPtr)));
          EXPECT_EQ(NWritten, Data.size());

          postDone(Mutex, ActionProcessed, ActionDone);
          continue;
        }
        case ServerAction::Recv: {
          // read data until buffer empty
          while (true) {
            const uint32_t IOVecSize = 1;
            const uint32_t NReadPtr = 0;
            const uint32_t RoFlagsPtr = NReadPtr + sizeof(__wasi_size_t);
            const uint32_t IOVecPtr = RoFlagsPtr + sizeof(__wasi_size_t);
            const uint32_t DataPtr =
                IOVecPtr + sizeof(__wasi_iovec_t) * IOVecSize;
            const uint32_t RiFlags = 0;
            auto IOVec = MemInst.getSpan<__wasi_ciovec_t>(IOVecPtr, IOVecSize);
            IOVec[0].buf = WasmEdge::EndianValue(DataPtr).le();
            IOVec[0].buf_len = WasmEdge::EndianValue(32768).le();
            EXPECT_TRUE(
                WasiSockRecv.run(CallFrame,
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     ConnectionFd, IOVecPtr, IOVecSize, RiFlags,
                                     NReadPtr, RoFlagsPtr},
                                 Errno));
            if (Errno[0].get<int32_t>() != __WASI_ERRNO_SUCCESS) {
              EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_AGAIN);
              break;
            }
          }

          postDone(Mutex, ActionProcessed, ActionDone);
          continue;
        }
        }
      }
    });

    WasmEdge::Host::WASI::Environ Env;
    WasmEdge::Runtime::Instance::ModuleInstance Mod("");
    Mod.addHostMemory(
        "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                      WasmEdge::AST::MemoryType(1)));
    auto *MemInstPtr = Mod.findMemoryExports("memory");
    ASSERT_TRUE(MemInstPtr != nullptr);
    auto &MemInst = *MemInstPtr;
    WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

    WasmEdge::Host::WasiFdClose WasiFdClose(Env);
    WasmEdge::Host::WasiFdFdstatSetFlags WasiFdFdstatSetFlags(Env);
    WasmEdge::Host::WasiPollOneoff<WasmEdge::Host::WASI::TriggerType::Level>
        WasiPollOneoff(Env);
    WasmEdge::Host::WasiSockConnectV1 WasiSockConnect(Env);
    WasmEdge::Host::WasiSockOpenV1 WasiSockOpen(Env);
    WasmEdge::Host::WasiSockRecvV1 WasiSockRecv(Env);
    WasmEdge::Host::WasiSockSendV1 WasiSockSend(Env);

    std::array<WasmEdge::ValVariant, 1> Errno;
    const uint32_t FdPtr = 0;
    const uint32_t AddressPtr = 4;

    {
      Env.init({}, "test"s, {}, {});

      // open socket
      EXPECT_TRUE(WasiSockOpen.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_ADDRESS_FAMILY_INET4),
              static_cast<uint32_t>(__WASI_SOCK_TYPE_SOCK_STREAM), FdPtr},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
      int32_t Fd;
      EXPECT_TRUE((MemInst.loadValue(Fd, FdPtr)));

      {
        std::unique_lock<std::mutex> Lock(Mutex);
        ActionProcessed.wait(Lock,
                             [&]() { return ActionDone.exchange(false); });
      }

      // connect server
      writeAddress(MemInst, Address, AddressPtr);
      EXPECT_TRUE(WasiSockConnect.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{Fd, AddressPtr, Port},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

      auto PollReadTimeout = [&]() {
        const uint32_t Count = 2;
        const uint32_t NEventsPtr = 0;
        const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
        const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
        auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
        Subscriptions[0].userdata =
            WasmEdge::EndianValue<__wasi_userdata_t>(0x1010101010101010).le();
        Subscriptions[0].u.tag = __WASI_EVENTTYPE_FD_READ;
        Subscriptions[0].u.u.fd_read.file_descriptor =
            WasmEdge::EndianValue<__wasi_fd_t>(Fd).le();
        Subscriptions[1].userdata =
            WasmEdge::EndianValue(0x2020202020202020).le();
        Subscriptions[1].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
        Subscriptions[1].u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscriptions[1].u.u.clock.timeout =
            WasmEdge::EndianValue(
                std::chrono::nanoseconds(std::chrono::milliseconds(100))
                    .count())
                .le();
        Subscriptions[1].u.u.clock.precision = WasmEdge::EndianValue(1).le();
        Subscriptions[1].u.u.clock.flags =
            WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
        EXPECT_TRUE(
            WasiPollOneoff.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   InPtr, OutPtr, Count, NEventsPtr},
                               Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NEvents;
        EXPECT_TRUE((MemInst.loadValue(NEvents, NEventsPtr)));
        EXPECT_EQ(NEvents, 1);
        auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
        EXPECT_EQ(Events[0].type, __WASI_EVENTTYPE_CLOCK);
        EXPECT_EQ(Events[0].userdata,
                  WasmEdge::EndianValue(0x2020202020202020).le());
      };
      auto PollRead = [&]() {
        const uint32_t Count = 2;
        const uint32_t NEventsPtr = 0;
        const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
        const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
        auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
        Subscriptions[0].userdata =
            WasmEdge::EndianValue(0x1010101010101010).le();
        Subscriptions[0].u.tag = __WASI_EVENTTYPE_FD_READ;
        Subscriptions[0].u.u.fd_read.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[1].userdata =
            WasmEdge::EndianValue(0x2020202020202020).le();
        Subscriptions[1].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
        Subscriptions[1].u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscriptions[1].u.u.clock.timeout =
            WasmEdge::EndianValue(
                std::chrono::nanoseconds(std::chrono::milliseconds(100))
                    .count())
                .le();
        Subscriptions[1].u.u.clock.precision = WasmEdge::EndianValue(1).le();
        Subscriptions[1].u.u.clock.flags =
            WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
        EXPECT_TRUE(
            WasiPollOneoff.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   InPtr, OutPtr, Count, NEventsPtr},
                               Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NEvents;
        EXPECT_TRUE((MemInst.loadValue(NEvents, NEventsPtr)));
        EXPECT_EQ(NEvents, 1);
        auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
        EXPECT_EQ(Events[0].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le());
        EXPECT_EQ(Events[0].userdata,
                  WasmEdge::EndianValue(0x1010101010101010).le());
        EXPECT_EQ(
            Events[0].fd_readwrite.nbytes,
            WasmEdge::EndianValue<__wasi_filesize_t>("server"sv.size()).le());
        EXPECT_EQ(Events[0].fd_readwrite.flags, 0);
      };
      auto PollWriteTimeout = [&]() {
        const uint32_t Count = 2;
        const uint32_t NEventsPtr = 0;
        const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
        const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
        auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
        Subscriptions[0].userdata =
            WasmEdge::EndianValue(0x1010101010101010).le();
        Subscriptions[0].u.tag = __WASI_EVENTTYPE_FD_WRITE;
        Subscriptions[0].u.u.fd_write.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[1].userdata =
            WasmEdge::EndianValue(0x2020202020202020).le();
        Subscriptions[1].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
        Subscriptions[1].u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscriptions[1].u.u.clock.timeout =
            WasmEdge::EndianValue(
                std::chrono::nanoseconds(std::chrono::milliseconds(100))
                    .count())
                .le();
        Subscriptions[1].u.u.clock.precision = WasmEdge::EndianValue(1).le();
        Subscriptions[1].u.u.clock.flags =
            WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
        EXPECT_TRUE(
            WasiPollOneoff.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   InPtr, OutPtr, Count, NEventsPtr},
                               Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NEvents;
        EXPECT_TRUE((MemInst.loadValue(NEvents, NEventsPtr)));
        EXPECT_EQ(NEvents, 1);
        auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
        EXPECT_EQ(Events[0].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le());
        EXPECT_EQ(Events[0].userdata,
                  WasmEdge::EndianValue(0x2020202020202020).le());
      };
      auto PollWrite = [&]() {
        const uint32_t Count = 2;
        const uint32_t NEventsPtr = 0;
        const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
        const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
        auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
        Subscriptions[0].userdata =
            WasmEdge::EndianValue(0x1010101010101010).le();
        Subscriptions[0].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le();
        Subscriptions[0].u.u.fd_write.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[1].userdata =
            WasmEdge::EndianValue(0x2020202020202020).le();
        Subscriptions[1].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
        Subscriptions[1].u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscriptions[1].u.u.clock.timeout =
            WasmEdge::EndianValue(
                std::chrono::nanoseconds(std::chrono::milliseconds(100))
                    .count())
                .le();
        Subscriptions[1].u.u.clock.precision = WasmEdge::EndianValue(1).le();
        Subscriptions[1].u.u.clock.flags =
            WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
        EXPECT_TRUE(
            WasiPollOneoff.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   InPtr, OutPtr, Count, NEventsPtr},
                               Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NEvents;
        EXPECT_TRUE(MemInst.loadValue(NEvents, NEventsPtr));
        EXPECT_EQ(NEvents, 1);
        auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
        EXPECT_EQ(Events[0].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le());
        EXPECT_EQ(Events[0].userdata,
                  WasmEdge::EndianValue(0x1010101010101010).le());
      };
      // poll read and 100 milliseconds, expect timeout
      PollReadTimeout();

      // request server to send data
      requestAction(Action, ServerAction::Send, ActionRequested, Mutex,
                    ActionProcessed, ActionDone);

      // poll read and 100 milliseconds, expect read event
      PollRead();

      // read data
      {
        const uint32_t IOVecSize = 1;
        const uint32_t NReadPtr = 0;
        const uint32_t RoFlagsPtr = NReadPtr + sizeof(__wasi_size_t);
        const uint32_t IOVecPtr = RoFlagsPtr + sizeof(__wasi_size_t);
        const uint32_t DataPtr = IOVecPtr + sizeof(__wasi_iovec_t) * IOVecSize;
        const uint32_t RiFlags = 0;
        auto IOVec = MemInst.getSpan<__wasi_ciovec_t>(IOVecPtr, IOVecSize);
        IOVec[0].buf = WasmEdge::EndianValue(DataPtr).le();
        IOVec[0].buf_len = WasmEdge::EndianValue(256).le();
        EXPECT_TRUE(WasiSockRecv.run(
            CallFrame,
            std::initializer_list<WasmEdge::ValVariant>{
                Fd, IOVecPtr, IOVecSize, RiFlags, NReadPtr, RoFlagsPtr},
            Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NRead;
        EXPECT_TRUE(MemInst.loadValue(NRead, NReadPtr));
        EXPECT_EQ(NRead, "server"sv.size());
      }

      // poll read and 100 milliseconds, expect timeout
      PollReadTimeout();

      // set nonblock flag
      EXPECT_TRUE(WasiFdFdstatSetFlags.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              Fd, static_cast<uint32_t>(__WASI_FDFLAGS_NONBLOCK)},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

      // write data until buffer full
      writeUntilFull(MemInst, CallFrame, WasiSockSend, Fd);

      // poll write and 100 milliseconds, expect timeout
      PollWriteTimeout();

      // request server to recv data
      requestAction(Action, ServerAction::Recv, ActionRequested, Mutex,
                    ActionProcessed, ActionDone);

      // poll write and 100 milliseconds, expect write
      PollWrite();

      // close socket
      EXPECT_TRUE(WasiFdClose.run(
          CallFrame, std::initializer_list<WasmEdge::ValVariant>{Fd}, Errno));
      Env.fini();
    }

    postAction(Action, ServerAction::Stop, ActionRequested, Mutex);
    Server.join();
  }

  // Sockets of the V1 API, polled for read and write.
  {
    std::atomic<ServerAction> Action(ServerAction::Start);
    std::atomic_bool ActionDone(false);
    std::mutex Mutex;
    std::condition_variable ActionRequested;
    std::condition_variable ActionProcessed;
    const std::array<uint8_t, 4> Address{127, 0, 0, 1};
    const uint32_t Port = 18004;

    std::thread Server([&]() {
      WasmEdge::Host::WASI::Environ Env;
      WasmEdge::Runtime::Instance::ModuleInstance Mod("");
      Mod.addHostMemory(
          "memory",
          std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
              WasmEdge::AST::MemoryType(1)));
      auto *MemInstPtr = Mod.findMemoryExports("memory");
      ASSERT_TRUE(MemInstPtr != nullptr);
      auto &MemInst = *MemInstPtr;
      WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

      WasmEdge::Host::WasiFdClose WasiFdClose(Env);
      WasmEdge::Host::WasiFdFdstatSetFlags WasiFdFdstatSetFlags(Env);
      WasmEdge::Host::WasiSockAcceptV1 WasiSockAccept(Env);
      WasmEdge::Host::WasiSockBindV1 WasiSockBind(Env);
      WasmEdge::Host::WasiSockListenV1 WasiSockListen(Env);
      WasmEdge::Host::WasiSockOpenV1 WasiSockOpen(Env);
      WasmEdge::Host::WasiSockRecvV1 WasiSockRecv(Env);
      WasmEdge::Host::WasiSockSendV1 WasiSockSend(Env);
      WasmEdge::Host::WasiSockSetOpt WasiSockSetOpt(Env);

      std::array<WasmEdge::ValVariant, 1> Errno;
      const uint32_t FdPtr = 0;
      const uint32_t AddressPtr = 4;
      const int32_t Backlog = 1;
      int32_t ConnectionFd = -1;

      Env.init({}, "test"s, {}, {});
      while (true) {
        {
          std::unique_lock<std::mutex> Lock(Mutex);
          ActionRequested.wait(Lock,
                               [&]() { return Action != ServerAction::None; });
        }
        switch (
            Action.exchange(ServerAction::None, std::memory_order_acquire)) {
        case ServerAction::None: {
          continue;
        }
        case ServerAction::Stop: {
          // close socket
          EXPECT_TRUE(WasiFdClose.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{ConnectionFd},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          Env.fini();
          return;
        }
        case ServerAction::Start: {
          int32_t ServerFd = -1;
          // open socket
          EXPECT_TRUE(WasiSockOpen.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{
                  static_cast<uint32_t>(__WASI_ADDRESS_FAMILY_INET4),
                  static_cast<uint32_t>(__WASI_SOCK_TYPE_SOCK_STREAM), FdPtr},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
          EXPECT_TRUE((MemInst.loadValue(ServerFd, FdPtr)));

          // set socket options
          const uint32_t SockOptionsPtr = 0;
          const uint32_t One = 1;
          MemInst.storeValue(One, SockOptionsPtr);
          EXPECT_TRUE(WasiSockSetOpt.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{
                  ServerFd,
                  static_cast<uint32_t>(__WASI_SOCK_OPT_LEVEL_SOL_SOCKET),
                  static_cast<uint32_t>(__WASI_SOCK_OPT_SO_REUSEADDR),
                  static_cast<uint32_t>(SockOptionsPtr),
                  static_cast<uint32_t>(sizeof(One))},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          // bind port
          writeAddress(MemInst, Address, AddressPtr);
          EXPECT_TRUE(
              WasiSockBind.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   ServerFd, AddressPtr, Port},
                               Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          // listen port
          EXPECT_TRUE(WasiSockListen.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{ServerFd, Backlog},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          postDone(Mutex, ActionProcessed, ActionDone);

          // accept port
          EXPECT_TRUE(WasiSockAccept.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{ServerFd, FdPtr},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
          EXPECT_TRUE((MemInst.loadValue(ConnectionFd, FdPtr)));

          // close socket
          EXPECT_TRUE(WasiFdClose.run(
              CallFrame, std::initializer_list<WasmEdge::ValVariant>{ServerFd},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          // set nonblock flag
          EXPECT_TRUE(WasiFdFdstatSetFlags.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{
                  ConnectionFd, static_cast<uint32_t>(__WASI_FDFLAGS_NONBLOCK)},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          continue;
        }
        case ServerAction::Send: {
          const uint32_t IOVecSize = 1;
          const uint32_t NWrittenPtr = 0;
          const uint32_t IOVecPtr = NWrittenPtr + sizeof(__wasi_size_t);
          const uint32_t DataPtr =
              IOVecPtr + sizeof(__wasi_ciovec_t) * IOVecSize;
          const uint32_t SiFlags = 0;
          const auto Data = "server"sv;
          writeString(MemInst, Data, DataPtr);
          auto IOVec = MemInst.getSpan<__wasi_ciovec_t>(IOVecPtr, IOVecSize);
          IOVec[0].buf = WasmEdge::EndianValue(DataPtr).le();
          IOVec[0].buf_len =
              WasmEdge::EndianValue(static_cast<__wasi_size_t>(Data.size()))
                  .le();
          EXPECT_TRUE(WasiSockSend.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{
                  ConnectionFd, IOVecPtr, IOVecSize, SiFlags, NWrittenPtr},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
          __wasi_size_t NWritten;
          EXPECT_TRUE((MemInst.loadValue(NWritten, NWrittenPtr)));
          EXPECT_EQ(NWritten, Data.size());

          postDone(Mutex, ActionProcessed, ActionDone);
          continue;
        }
        case ServerAction::Recv: {
          // read data until buffer empty
          while (true) {
            const uint32_t IOVecSize = 1;
            const uint32_t NReadPtr = 0;
            const uint32_t RoFlagsPtr = NReadPtr + sizeof(__wasi_size_t);
            const uint32_t IOVecPtr = RoFlagsPtr + sizeof(__wasi_size_t);
            const uint32_t DataPtr =
                IOVecPtr + sizeof(__wasi_iovec_t) * IOVecSize;
            const uint32_t RiFlags = 0;
            auto IOVec = MemInst.getSpan<__wasi_ciovec_t>(IOVecPtr, IOVecSize);
            IOVec[0].buf = WasmEdge::EndianValue(DataPtr).le();
            IOVec[0].buf_len = WasmEdge::EndianValue(32768).le();
            EXPECT_TRUE(
                WasiSockRecv.run(CallFrame,
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     ConnectionFd, IOVecPtr, IOVecSize, RiFlags,
                                     NReadPtr, RoFlagsPtr},
                                 Errno));
            if (Errno[0].get<int32_t>() != __WASI_ERRNO_SUCCESS) {
              EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_AGAIN);
              break;
            }
          }

          postDone(Mutex, ActionProcessed, ActionDone);
          continue;
        }
        }
      }
    });

    WasmEdge::Host::WASI::Environ Env;
    WasmEdge::Runtime::Instance::ModuleInstance Mod("");
    Mod.addHostMemory(
        "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                      WasmEdge::AST::MemoryType(1)));
    auto *MemInstPtr = Mod.findMemoryExports("memory");
    ASSERT_TRUE(MemInstPtr != nullptr);
    auto &MemInst = *MemInstPtr;
    WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

    WasmEdge::Host::WasiFdClose WasiFdClose(Env);
    WasmEdge::Host::WasiFdFdstatSetFlags WasiFdFdstatSetFlags(Env);
    WasmEdge::Host::WasiPollOneoff<WasmEdge::Host::WASI::TriggerType::Level>
        WasiPollOneoff(Env);
    WasmEdge::Host::WasiSockConnectV1 WasiSockConnect(Env);
    WasmEdge::Host::WasiSockOpenV1 WasiSockOpen(Env);
    WasmEdge::Host::WasiSockRecvV1 WasiSockRecv(Env);
    WasmEdge::Host::WasiSockSendV1 WasiSockSend(Env);

    std::array<WasmEdge::ValVariant, 1> Errno;
    const uint32_t FdPtr = 0;
    const uint32_t AddressPtr = 4;

    {
      Env.init({}, "test"s, {}, {});

      // open socket
      EXPECT_TRUE(WasiSockOpen.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_ADDRESS_FAMILY_INET4),
              static_cast<uint32_t>(__WASI_SOCK_TYPE_SOCK_STREAM), FdPtr},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
      int32_t Fd;
      EXPECT_TRUE((MemInst.loadValue(Fd, FdPtr)));

      {
        std::unique_lock<std::mutex> Lock(Mutex);
        ActionProcessed.wait(Lock,
                             [&]() { return ActionDone.exchange(false); });
      }

      // connect server
      writeAddress(MemInst, Address, AddressPtr);
      EXPECT_TRUE(WasiSockConnect.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{Fd, AddressPtr, Port},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

      auto PollWrite = [&]() {
        const uint32_t Count = 2;
        const uint32_t NEventsPtr = 0;
        const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
        const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
        auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
        Subscriptions[0].userdata =
            WasmEdge::EndianValue(0x1010101010101010).le();
        Subscriptions[0].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le();
        Subscriptions[0].u.u.fd_write.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[1].userdata =
            WasmEdge::EndianValue(0x2020202020202020).le();
        Subscriptions[1].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
        Subscriptions[1].u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscriptions[1].u.u.clock.timeout =
            WasmEdge::EndianValue(
                std::chrono::nanoseconds(std::chrono::milliseconds(100))
                    .count())
                .le();
        Subscriptions[1].u.u.clock.precision = WasmEdge::EndianValue(1).le();
        Subscriptions[1].u.u.clock.flags =
            WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
        EXPECT_TRUE(
            WasiPollOneoff.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   InPtr, OutPtr, Count, NEventsPtr},
                               Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NEvents;
        EXPECT_TRUE(MemInst.loadValue(NEvents, NEventsPtr));
        EXPECT_EQ(NEvents, 1);
        auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
        EXPECT_EQ(Events[0].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le());
        EXPECT_EQ(Events[0].userdata,
                  WasmEdge::EndianValue(0x1010101010101010).le());
      };
      auto PollReadWriteTimeout = [&]() {
        const uint32_t Count = 3;
        const uint32_t NEventsPtr = 0;
        const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
        const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
        auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
        Subscriptions[0].userdata =
            WasmEdge::EndianValue(0x1010101010101010).le();
        Subscriptions[0].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le();
        Subscriptions[0].u.u.fd_read.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[1].userdata =
            WasmEdge::EndianValue(0x2020202020202020).le();
        Subscriptions[1].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le();
        Subscriptions[1].u.u.fd_write.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[2].userdata =
            WasmEdge::EndianValue(0x3030303030303030).le();
        Subscriptions[2].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
        Subscriptions[2].u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscriptions[2].u.u.clock.timeout =
            WasmEdge::EndianValue(
                std::chrono::nanoseconds(std::chrono::milliseconds(100))
                    .count())
                .le();
        Subscriptions[2].u.u.clock.precision = WasmEdge::EndianValue(1).le();
        Subscriptions[2].u.u.clock.flags =
            WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
        EXPECT_TRUE(
            WasiPollOneoff.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   InPtr, OutPtr, Count, NEventsPtr},
                               Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NEvents;
        EXPECT_TRUE(MemInst.loadValue(NEvents, NEventsPtr));
        EXPECT_EQ(NEvents, 1);
        auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
        EXPECT_EQ(Events[0].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le());
        EXPECT_EQ(Events[0].userdata,
                  WasmEdge::EndianValue(0x3030303030303030).le());
      };
      auto PollReadWriteWrite = [&]() {
        const uint32_t Count = 3;
        const uint32_t NEventsPtr = 0;
        const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
        const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
        auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
        Subscriptions[0].userdata =
            WasmEdge::EndianValue(0x1010101010101010).le();
        Subscriptions[0].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le();
        Subscriptions[0].u.u.fd_read.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[1].userdata =
            WasmEdge::EndianValue(0x2020202020202020).le();
        Subscriptions[1].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le();
        Subscriptions[1].u.u.fd_write.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[2].userdata =
            WasmEdge::EndianValue(0x3030303030303030).le();
        Subscriptions[2].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
        Subscriptions[2].u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscriptions[2].u.u.clock.timeout =
            WasmEdge::EndianValue(
                std::chrono::nanoseconds(std::chrono::milliseconds(100))
                    .count())
                .le();
        Subscriptions[2].u.u.clock.precision = WasmEdge::EndianValue(1).le();
        Subscriptions[2].u.u.clock.flags =
            WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
        EXPECT_TRUE(
            WasiPollOneoff.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   InPtr, OutPtr, Count, NEventsPtr},
                               Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NEvents;
        EXPECT_TRUE(MemInst.loadValue(NEvents, NEventsPtr));
        EXPECT_EQ(NEvents, 1);
        auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
        EXPECT_EQ(Events[0].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le());
        EXPECT_EQ(Events[0].userdata,
                  WasmEdge::EndianValue(0x2020202020202020).le());
      };
      auto PollReadWriteReadWrite = [&]() {
        const uint32_t Count = 3;
        const uint32_t NEventsPtr = 0;
        const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
        const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
        auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
        Subscriptions[0].userdata =
            WasmEdge::EndianValue(0x1010101010101010).le();
        Subscriptions[0].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le();
        Subscriptions[0].u.u.fd_read.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[1].userdata =
            WasmEdge::EndianValue(0x2020202020202020).le();
        Subscriptions[1].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le();
        Subscriptions[1].u.u.fd_write.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[2].userdata =
            WasmEdge::EndianValue(0x3030303030303030).le();
        Subscriptions[2].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
        Subscriptions[2].u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscriptions[2].u.u.clock.timeout =
            WasmEdge::EndianValue(
                std::chrono::nanoseconds(std::chrono::milliseconds(100))
                    .count())
                .le();
        Subscriptions[2].u.u.clock.precision = WasmEdge::EndianValue(1).le();
        Subscriptions[2].u.u.clock.flags =
            WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
        EXPECT_TRUE(
            WasiPollOneoff.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   InPtr, OutPtr, Count, NEventsPtr},
                               Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NEvents;
        EXPECT_TRUE(MemInst.loadValue(NEvents, NEventsPtr));
        EXPECT_EQ(NEvents, 2);
        auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
        EXPECT_EQ(Events[0].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le());
        EXPECT_EQ(Events[0].userdata,
                  WasmEdge::EndianValue(0x1010101010101010).le());
        EXPECT_EQ(
            Events[0].fd_readwrite.nbytes,
            WasmEdge::EndianValue<__wasi_filesize_t>("server"sv.size()).le());
        EXPECT_EQ(Events[1].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le());
        EXPECT_EQ(Events[1].userdata,
                  WasmEdge::EndianValue(0x2020202020202020).le());
      };

      // set nonblock flag
      EXPECT_TRUE(WasiFdFdstatSetFlags.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              Fd, static_cast<uint32_t>(__WASI_FDFLAGS_NONBLOCK)},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

      // write data until buffer full
      writeUntilFull(MemInst, CallFrame, WasiSockSend, Fd);

      // poll read, write and 100 milliseconds, expect timeout
      PollReadWriteTimeout();

      // request server to recv data
      requestAction(Action, ServerAction::Recv, ActionRequested, Mutex,
                    ActionProcessed, ActionDone);

      // poll write and 100 milliseconds, expect write
      PollWrite();

      // poll read, write and 100 milliseconds, expect write
      PollReadWriteWrite();

      // request server to send data
      requestAction(Action, ServerAction::Send, ActionRequested, Mutex,
                    ActionProcessed, ActionDone);

      sleepForMacWin();

      // poll read, write and 100 milliseconds, expect read and write
      PollReadWriteReadWrite();

      // close socket
      EXPECT_TRUE(WasiFdClose.run(
          CallFrame, std::initializer_list<WasmEdge::ValVariant>{Fd}, Errno));
      Env.fini();
    }

    postAction(Action, ServerAction::Stop, ActionRequested, Mutex);
    Server.join();
  }

  // Sockets of the V2 API.
  {
    std::atomic<ServerAction> Action(ServerAction::Start);
    std::atomic_bool ActionDone(false);
    std::mutex Mutex;
    std::condition_variable ActionRequested;
    std::condition_variable ActionProcessed;
    const std::array<uint8_t, 128> Address{1, 0, 127, 0, 0, 1};
    const uint32_t Port = 18002;

    std::thread Server([&]() {
      WasmEdge::Host::WASI::Environ Env;
      WasmEdge::Runtime::Instance::ModuleInstance Mod("");
      Mod.addHostMemory(
          "memory",
          std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
              WasmEdge::AST::MemoryType(1)));
      auto *MemInstPtr = Mod.findMemoryExports("memory");
      ASSERT_TRUE(MemInstPtr != nullptr);
      auto &MemInst = *MemInstPtr;
      WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

      WasmEdge::Host::WasiFdClose WasiFdClose(Env);
      WasmEdge::Host::WasiFdFdstatSetFlags WasiFdFdstatSetFlags(Env);
      WasmEdge::Host::WasiSockAcceptV2 WasiSockAccept(Env);
      WasmEdge::Host::WasiSockBindV2 WasiSockBind(Env);
      WasmEdge::Host::WasiSockListenV2 WasiSockListen(Env);
      WasmEdge::Host::WasiSockOpenV2 WasiSockOpen(Env);
      WasmEdge::Host::WasiSockRecvV2 WasiSockRecv(Env);
      WasmEdge::Host::WasiSockSendV2 WasiSockSend(Env);
      WasmEdge::Host::WasiSockSetOpt WasiSockSetOpt(Env);

      std::array<WasmEdge::ValVariant, 1> Errno;
      const uint32_t FdPtr = 0;
      const uint32_t AddressPtr = 4;
      const int32_t Backlog = 1;
      int32_t ConnectionFd = -1;

      Env.init({}, "test"s, {}, {});
      while (true) {
        {
          std::unique_lock<std::mutex> Lock(Mutex);
          ActionRequested.wait(Lock,
                               [&]() { return Action != ServerAction::None; });
        }
        switch (
            Action.exchange(ServerAction::None, std::memory_order_acquire)) {
        case ServerAction::None: {
          continue;
        }
        case ServerAction::Stop: {
          // close socket
          EXPECT_TRUE(WasiFdClose.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{ConnectionFd},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          Env.fini();
          return;
        }
        case ServerAction::Start: {
          int32_t ServerFd = -1;
          // open socket
          EXPECT_TRUE(WasiSockOpen.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{
                  static_cast<uint32_t>(__WASI_ADDRESS_FAMILY_INET4),
                  static_cast<uint32_t>(__WASI_SOCK_TYPE_SOCK_STREAM), FdPtr},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
          EXPECT_TRUE((MemInst.loadValue(ServerFd, FdPtr)));

          // set socket options
          const uint32_t SockOptionsPtr = 0;
          const uint32_t One = 1;
          MemInst.storeValue(One, SockOptionsPtr);
          EXPECT_TRUE(WasiSockSetOpt.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{
                  ServerFd,
                  static_cast<uint32_t>(__WASI_SOCK_OPT_LEVEL_SOL_SOCKET),
                  static_cast<uint32_t>(__WASI_SOCK_OPT_SO_REUSEADDR),
                  static_cast<uint32_t>(SockOptionsPtr),
                  static_cast<uint32_t>(sizeof(One))},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          // bind port
          writeAddress(MemInst, Address, AddressPtr);
          EXPECT_TRUE(
              WasiSockBind.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   ServerFd, AddressPtr, Port},
                               Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          // listen port
          EXPECT_TRUE(WasiSockListen.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{ServerFd, Backlog},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          postDone(Mutex, ActionProcessed, ActionDone);

          // accept port
          EXPECT_TRUE(
              WasiSockAccept.run(CallFrame,
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     ServerFd, UINT32_C(0), FdPtr},
                                 Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
          EXPECT_TRUE((MemInst.loadValue(ConnectionFd, FdPtr)));

          // close socket
          EXPECT_TRUE(WasiFdClose.run(
              CallFrame, std::initializer_list<WasmEdge::ValVariant>{ServerFd},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          // set nonblock flag
          EXPECT_TRUE(WasiFdFdstatSetFlags.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{
                  ConnectionFd, static_cast<uint32_t>(__WASI_FDFLAGS_NONBLOCK)},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          continue;
        }
        case ServerAction::Send: {
          const uint32_t IOVecSize = 1;
          const uint32_t NWrittenPtr = 0;
          const uint32_t IOVecPtr = NWrittenPtr + sizeof(__wasi_size_t);
          const uint32_t DataPtr =
              IOVecPtr + sizeof(__wasi_ciovec_t) * IOVecSize;
          const uint32_t SiFlags = 0;
          const auto Data = "server"sv;
          writeString(MemInst, Data, DataPtr);
          auto IOVec = MemInst.getSpan<__wasi_ciovec_t>(IOVecPtr, IOVecSize);
          IOVec[0].buf = WasmEdge::EndianValue(DataPtr).le();
          IOVec[0].buf_len =
              WasmEdge::EndianValue(static_cast<__wasi_size_t>(Data.size()))
                  .le();
          EXPECT_TRUE(WasiSockSend.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{
                  ConnectionFd, IOVecPtr, IOVecSize, SiFlags, NWrittenPtr},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
          __wasi_size_t NWritten;
          EXPECT_TRUE((MemInst.loadValue(NWritten, NWrittenPtr)));
          EXPECT_EQ(NWritten, Data.size());

          postDone(Mutex, ActionProcessed, ActionDone);
          continue;
        }
        case ServerAction::Recv: {
          // read data until buffer empty
          while (true) {
            const uint32_t IOVecSize = 1;
            const uint32_t NReadPtr = 0;
            const uint32_t RoFlagsPtr = NReadPtr + sizeof(__wasi_size_t);
            const uint32_t IOVecPtr = RoFlagsPtr + sizeof(__wasi_size_t);
            const uint32_t DataPtr =
                IOVecPtr + sizeof(__wasi_iovec_t) * IOVecSize;
            const uint32_t RiFlags = 0;
            auto IOVec = MemInst.getSpan<__wasi_ciovec_t>(IOVecPtr, IOVecSize);
            IOVec[0].buf = WasmEdge::EndianValue(DataPtr).le();
            IOVec[0].buf_len = WasmEdge::EndianValue(32768).le();
            EXPECT_TRUE(
                WasiSockRecv.run(CallFrame,
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     ConnectionFd, IOVecPtr, IOVecSize, RiFlags,
                                     NReadPtr, RoFlagsPtr},
                                 Errno));
            if (Errno[0].get<int32_t>() != __WASI_ERRNO_SUCCESS) {
              EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_AGAIN);
              break;
            }
          }

          postDone(Mutex, ActionProcessed, ActionDone);
          continue;
        }
        }
      }
    });

    WasmEdge::Host::WASI::Environ Env;
    WasmEdge::Runtime::Instance::ModuleInstance Mod("");
    Mod.addHostMemory(
        "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                      WasmEdge::AST::MemoryType(1)));
    auto *MemInstPtr = Mod.findMemoryExports("memory");
    ASSERT_TRUE(MemInstPtr != nullptr);
    auto &MemInst = *MemInstPtr;
    WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

    WasmEdge::Host::WasiFdClose WasiFdClose(Env);
    WasmEdge::Host::WasiFdFdstatSetFlags WasiFdFdstatSetFlags(Env);
    WasmEdge::Host::WasiPollOneoff<WasmEdge::Host::WASI::TriggerType::Level>
        WasiPollOneoff(Env);
    WasmEdge::Host::WasiSockConnectV2 WasiSockConnect(Env);
    WasmEdge::Host::WasiSockOpenV2 WasiSockOpen(Env);
    WasmEdge::Host::WasiSockRecvV2 WasiSockRecv(Env);
    WasmEdge::Host::WasiSockSendV2 WasiSockSend(Env);

    std::array<WasmEdge::ValVariant, 1> Errno;
    const uint32_t FdPtr = 0;
    const uint32_t AddressPtr = 4;

    {
      Env.init({}, "test"s, {}, {});

      // open socket
      EXPECT_TRUE(WasiSockOpen.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_ADDRESS_FAMILY_INET4),
              static_cast<uint32_t>(__WASI_SOCK_TYPE_SOCK_STREAM), FdPtr},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
      int32_t Fd;
      EXPECT_TRUE((MemInst.loadValue(Fd, FdPtr)));

      {
        std::unique_lock<std::mutex> Lock(Mutex);
        ActionProcessed.wait(Lock,
                             [&]() { return ActionDone.exchange(false); });
      }

      // connect server
      writeAddress(MemInst, Address, AddressPtr);
      EXPECT_TRUE(WasiSockConnect.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{Fd, AddressPtr, Port},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

      auto PollReadTimeout = [&]() {
        const uint32_t Count = 2;
        const uint32_t NEventsPtr = 0;
        const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
        const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
        auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
        Subscriptions[0].userdata =
            WasmEdge::EndianValue(0x1010101010101010).le();
        Subscriptions[0].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le();
        Subscriptions[0].u.u.fd_read.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[1].userdata =
            WasmEdge::EndianValue(0x2020202020202020).le();
        Subscriptions[1].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
        Subscriptions[1].u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscriptions[1].u.u.clock.timeout =
            WasmEdge::EndianValue(
                std::chrono::nanoseconds(std::chrono::milliseconds(100))
                    .count())
                .le();
        Subscriptions[1].u.u.clock.precision = WasmEdge::EndianValue(1).le();
        Subscriptions[1].u.u.clock.flags =
            WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
        EXPECT_TRUE(
            WasiPollOneoff.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   InPtr, OutPtr, Count, NEventsPtr},
                               Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NEvents;
        EXPECT_TRUE((MemInst.loadValue(NEvents, NEventsPtr)));
        EXPECT_EQ(NEvents, 1);
        auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
        EXPECT_EQ(Events[0].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le());
        EXPECT_EQ(Events[0].userdata,
                  WasmEdge::EndianValue(0x2020202020202020).le());
      };
      auto PollRead = [&]() {
        const uint32_t Count = 2;
        const uint32_t NEventsPtr = 0;
        const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
        const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
        auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
        Subscriptions[0].userdata =
            WasmEdge::EndianValue(0x1010101010101010).le();
        Subscriptions[0].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le();
        Subscriptions[0].u.u.fd_read.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[1].userdata =
            WasmEdge::EndianValue(0x2020202020202020).le();
        Subscriptions[1].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
        Subscriptions[1].u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscriptions[1].u.u.clock.timeout =
            WasmEdge::EndianValue(
                std::chrono::nanoseconds(std::chrono::milliseconds(100))
                    .count())
                .le();
        Subscriptions[1].u.u.clock.precision = WasmEdge::EndianValue(1).le();
        Subscriptions[1].u.u.clock.flags =
            WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
        EXPECT_TRUE(
            WasiPollOneoff.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   InPtr, OutPtr, Count, NEventsPtr},
                               Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NEvents;
        EXPECT_TRUE((MemInst.loadValue(NEvents, NEventsPtr)));
        EXPECT_EQ(NEvents, 1);
        auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
        EXPECT_EQ(Events[0].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le());
        EXPECT_EQ(Events[0].userdata,
                  WasmEdge::EndianValue(0x1010101010101010).le());
        EXPECT_EQ(
            Events[0].fd_readwrite.nbytes,
            WasmEdge::EndianValue<__wasi_filesize_t>("server"sv.size()).le());
        EXPECT_EQ(Events[0].fd_readwrite.flags, WasmEdge::EndianValue(0).le());
      };
      auto PollWriteTimeout = [&]() {
        const uint32_t Count = 2;
        const uint32_t NEventsPtr = 0;
        const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
        const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
        auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
        Subscriptions[0].userdata =
            WasmEdge::EndianValue(0x1010101010101010).le();
        Subscriptions[0].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le();
        Subscriptions[0].u.u.fd_write.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[1].userdata =
            WasmEdge::EndianValue(0x2020202020202020).le();
        Subscriptions[1].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
        Subscriptions[1].u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscriptions[1].u.u.clock.timeout =
            WasmEdge::EndianValue(
                std::chrono::nanoseconds(std::chrono::milliseconds(100))
                    .count())
                .le();
        Subscriptions[1].u.u.clock.precision = WasmEdge::EndianValue(1).le();
        Subscriptions[1].u.u.clock.flags =
            WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
        EXPECT_TRUE(
            WasiPollOneoff.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   InPtr, OutPtr, Count, NEventsPtr},
                               Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NEvents;
        EXPECT_TRUE((MemInst.loadValue(NEvents, NEventsPtr)));
        EXPECT_EQ(NEvents, 1);
        auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
        EXPECT_EQ(Events[0].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le());
        EXPECT_EQ(Events[0].userdata,
                  WasmEdge::EndianValue(0x2020202020202020).le());
      };
      auto PollWrite = [&]() {
        const uint32_t Count = 2;
        const uint32_t NEventsPtr = 0;
        const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
        const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
        auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
        Subscriptions[0].userdata =
            WasmEdge::EndianValue(0x1010101010101010).le();
        Subscriptions[0].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le();
        Subscriptions[0].u.u.fd_write.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[1].userdata =
            WasmEdge::EndianValue(0x2020202020202020).le();
        Subscriptions[1].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
        Subscriptions[1].u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscriptions[1].u.u.clock.timeout =
            WasmEdge::EndianValue(
                std::chrono::nanoseconds(std::chrono::milliseconds(100))
                    .count())
                .le();
        Subscriptions[1].u.u.clock.precision = WasmEdge::EndianValue(1).le();
        Subscriptions[1].u.u.clock.flags =
            WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
        EXPECT_TRUE(
            WasiPollOneoff.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   InPtr, OutPtr, Count, NEventsPtr},
                               Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NEvents;
        EXPECT_TRUE(MemInst.loadValue(NEvents, NEventsPtr));
        EXPECT_EQ(NEvents, 1);
        auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
        EXPECT_EQ(Events[0].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le());
        EXPECT_EQ(Events[0].userdata,
                  WasmEdge::EndianValue(0x1010101010101010).le());
      };
      // poll read and 100 milliseconds, expect timeout
      PollReadTimeout();

      // request server to send data
      requestAction(Action, ServerAction::Send, ActionRequested, Mutex,
                    ActionProcessed, ActionDone);

      // poll read and 100 milliseconds, expect read event
      PollRead();

      // read data
      {
        const uint32_t IOVecSize = 1;
        const uint32_t NReadPtr = 0;
        const uint32_t RoFlagsPtr = NReadPtr + sizeof(__wasi_size_t);
        const uint32_t IOVecPtr = RoFlagsPtr + sizeof(__wasi_size_t);
        const uint32_t DataPtr = IOVecPtr + sizeof(__wasi_iovec_t) * IOVecSize;
        const uint32_t RiFlags = 0;
        auto IOVec = MemInst.getSpan<__wasi_ciovec_t>(IOVecPtr, IOVecSize);
        IOVec[0].buf = WasmEdge::EndianValue(DataPtr).le();
        IOVec[0].buf_len = WasmEdge::EndianValue(256).le();
        EXPECT_TRUE(WasiSockRecv.run(
            CallFrame,
            std::initializer_list<WasmEdge::ValVariant>{
                Fd, IOVecPtr, IOVecSize, RiFlags, NReadPtr, RoFlagsPtr},
            Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NRead;
        EXPECT_TRUE(MemInst.loadValue(NRead, NReadPtr));
        EXPECT_EQ(NRead, "server"sv.size());
      }

      // poll read and 100 milliseconds, expect timeout
      PollReadTimeout();

      // set nonblock flag
      EXPECT_TRUE(WasiFdFdstatSetFlags.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              Fd, static_cast<uint32_t>(__WASI_FDFLAGS_NONBLOCK)},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

      // write data until buffer full
      writeUntilFull(MemInst, CallFrame, WasiSockSend, Fd);

      // poll write and 100 milliseconds, expect timeout
      PollWriteTimeout();

      // request server to recv data
      requestAction(Action, ServerAction::Recv, ActionRequested, Mutex,
                    ActionProcessed, ActionDone);

      // poll write and 100 milliseconds, expect write
      PollWrite();

      // close socket
      EXPECT_TRUE(WasiFdClose.run(
          CallFrame, std::initializer_list<WasmEdge::ValVariant>{Fd}, Errno));
      Env.fini();
    }

    postAction(Action, ServerAction::Stop, ActionRequested, Mutex);
    Server.join();
  }

  // Sockets of the V2 API, polled for read and write.
  {
    std::atomic<ServerAction> Action(ServerAction::Start);
    std::atomic_bool ActionDone(false);
    std::mutex Mutex;
    std::condition_variable ActionRequested;
    std::condition_variable ActionProcessed;
    const std::array<uint8_t, 128> Address{1, 0, 127, 0, 0, 1};
    const uint32_t Port = 18005;

    std::thread Server([&]() {
      WasmEdge::Host::WASI::Environ Env;
      WasmEdge::Runtime::Instance::ModuleInstance Mod("");
      Mod.addHostMemory(
          "memory",
          std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
              WasmEdge::AST::MemoryType(1)));
      auto *MemInstPtr = Mod.findMemoryExports("memory");
      ASSERT_TRUE(MemInstPtr != nullptr);
      auto &MemInst = *MemInstPtr;
      WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

      WasmEdge::Host::WasiFdClose WasiFdClose(Env);
      WasmEdge::Host::WasiFdFdstatSetFlags WasiFdFdstatSetFlags(Env);
      WasmEdge::Host::WasiSockAcceptV2 WasiSockAccept(Env);
      WasmEdge::Host::WasiSockBindV2 WasiSockBind(Env);
      WasmEdge::Host::WasiSockListenV2 WasiSockListen(Env);
      WasmEdge::Host::WasiSockOpenV2 WasiSockOpen(Env);
      WasmEdge::Host::WasiSockRecvV2 WasiSockRecv(Env);
      WasmEdge::Host::WasiSockSendV2 WasiSockSend(Env);
      WasmEdge::Host::WasiSockSetOpt WasiSockSetOpt(Env);

      std::array<WasmEdge::ValVariant, 1> Errno;
      const uint32_t FdPtr = 0;
      const uint32_t AddressPtr = 4;
      const int32_t Backlog = 1;
      int32_t ConnectionFd = -1;

      Env.init({}, "test"s, {}, {});
      while (true) {
        {
          std::unique_lock<std::mutex> Lock(Mutex);
          ActionRequested.wait(Lock,
                               [&]() { return Action != ServerAction::None; });
        }
        switch (
            Action.exchange(ServerAction::None, std::memory_order_acquire)) {
        case ServerAction::None: {
          continue;
        }
        case ServerAction::Stop: {
          // close socket
          EXPECT_TRUE(WasiFdClose.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{ConnectionFd},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          Env.fini();
          return;
        }
        case ServerAction::Start: {
          int32_t ServerFd = -1;
          // open socket
          EXPECT_TRUE(WasiSockOpen.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{
                  static_cast<uint32_t>(__WASI_ADDRESS_FAMILY_INET4),
                  static_cast<uint32_t>(__WASI_SOCK_TYPE_SOCK_STREAM), FdPtr},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
          EXPECT_TRUE((MemInst.loadValue(ServerFd, FdPtr)));

          // set socket options
          const uint32_t SockOptionsPtr = 0;
          const uint32_t One = 1;
          MemInst.storeValue(One, SockOptionsPtr);
          EXPECT_TRUE(WasiSockSetOpt.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{
                  ServerFd,
                  static_cast<uint32_t>(__WASI_SOCK_OPT_LEVEL_SOL_SOCKET),
                  static_cast<uint32_t>(__WASI_SOCK_OPT_SO_REUSEADDR),
                  static_cast<uint32_t>(SockOptionsPtr),
                  static_cast<uint32_t>(sizeof(One))},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          // bind port
          writeAddress(MemInst, Address, AddressPtr);
          EXPECT_TRUE(
              WasiSockBind.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   ServerFd, AddressPtr, Port},
                               Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          // listen port
          EXPECT_TRUE(WasiSockListen.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{ServerFd, Backlog},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          postDone(Mutex, ActionProcessed, ActionDone);

          // accept port
          EXPECT_TRUE(
              WasiSockAccept.run(CallFrame,
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     ServerFd, UINT32_C(0), FdPtr},
                                 Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
          EXPECT_TRUE((MemInst.loadValue(ConnectionFd, FdPtr)));

          // close socket
          EXPECT_TRUE(WasiFdClose.run(
              CallFrame, std::initializer_list<WasmEdge::ValVariant>{ServerFd},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          // set nonblock flag
          EXPECT_TRUE(WasiFdFdstatSetFlags.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{
                  ConnectionFd, static_cast<uint32_t>(__WASI_FDFLAGS_NONBLOCK)},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          continue;
        }
        case ServerAction::Send: {
          const uint32_t IOVecSize = 1;
          const uint32_t NWrittenPtr = 0;
          const uint32_t IOVecPtr = NWrittenPtr + sizeof(__wasi_size_t);
          const uint32_t DataPtr =
              IOVecPtr + sizeof(__wasi_ciovec_t) * IOVecSize;
          const uint32_t SiFlags = 0;
          const auto Data = "server"sv;
          writeString(MemInst, Data, DataPtr);
          auto IOVec = MemInst.getSpan<__wasi_ciovec_t>(IOVecPtr, IOVecSize);
          IOVec[0].buf = WasmEdge::EndianValue(DataPtr).le();
          IOVec[0].buf_len =
              WasmEdge::EndianValue(static_cast<__wasi_size_t>(Data.size()))
                  .le();
          EXPECT_TRUE(WasiSockSend.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{
                  ConnectionFd, IOVecPtr, IOVecSize, SiFlags, NWrittenPtr},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
          __wasi_size_t NWritten;
          EXPECT_TRUE((MemInst.loadValue(NWritten, NWrittenPtr)));
          EXPECT_EQ(NWritten, Data.size());

          postDone(Mutex, ActionProcessed, ActionDone);
          continue;
        }
        case ServerAction::Recv: {
          // read data until buffer empty
          while (true) {
            const uint32_t IOVecSize = 1;
            const uint32_t NReadPtr = 0;
            const uint32_t RoFlagsPtr = NReadPtr + sizeof(__wasi_size_t);
            const uint32_t IOVecPtr = RoFlagsPtr + sizeof(__wasi_size_t);
            const uint32_t DataPtr =
                IOVecPtr + sizeof(__wasi_iovec_t) * IOVecSize;
            const uint32_t RiFlags = 0;
            auto IOVec = MemInst.getSpan<__wasi_ciovec_t>(IOVecPtr, IOVecSize);
            IOVec[0].buf = WasmEdge::EndianValue(DataPtr).le();
            IOVec[0].buf_len = WasmEdge::EndianValue(32768).le();
            EXPECT_TRUE(
                WasiSockRecv.run(CallFrame,
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     ConnectionFd, IOVecPtr, IOVecSize, RiFlags,
                                     NReadPtr, RoFlagsPtr},
                                 Errno));
            if (Errno[0].get<int32_t>() != __WASI_ERRNO_SUCCESS) {
              EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_AGAIN);
              break;
            }
          }

          postDone(Mutex, ActionProcessed, ActionDone);
          continue;
        }
        }
      }
    });

    WasmEdge::Host::WASI::Environ Env;
    WasmEdge::Runtime::Instance::ModuleInstance Mod("");
    Mod.addHostMemory(
        "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                      WasmEdge::AST::MemoryType(1)));
    auto *MemInstPtr = Mod.findMemoryExports("memory");
    ASSERT_TRUE(MemInstPtr != nullptr);
    auto &MemInst = *MemInstPtr;
    WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

    WasmEdge::Host::WasiFdClose WasiFdClose(Env);
    WasmEdge::Host::WasiFdFdstatSetFlags WasiFdFdstatSetFlags(Env);
    WasmEdge::Host::WasiPollOneoff<WasmEdge::Host::WASI::TriggerType::Level>
        WasiPollOneoff(Env);
    WasmEdge::Host::WasiSockConnectV2 WasiSockConnect(Env);
    WasmEdge::Host::WasiSockOpenV2 WasiSockOpen(Env);
    WasmEdge::Host::WasiSockRecvV2 WasiSockRecv(Env);
    WasmEdge::Host::WasiSockSendV2 WasiSockSend(Env);

    std::array<WasmEdge::ValVariant, 1> Errno;
    const uint32_t FdPtr = 0;
    const uint32_t AddressPtr = 4;

    {
      Env.init({}, "test"s, {}, {});

      // open socket
      EXPECT_TRUE(WasiSockOpen.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_ADDRESS_FAMILY_INET4),
              static_cast<uint32_t>(__WASI_SOCK_TYPE_SOCK_STREAM), FdPtr},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
      int32_t Fd;
      EXPECT_TRUE((MemInst.loadValue(Fd, FdPtr)));

      {
        std::unique_lock<std::mutex> Lock(Mutex);
        ActionProcessed.wait(Lock,
                             [&]() { return ActionDone.exchange(false); });
      }

      // connect server
      writeAddress(MemInst, Address, AddressPtr);
      EXPECT_TRUE(WasiSockConnect.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{Fd, AddressPtr, Port},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

      auto PollWrite = [&]() {
        const uint32_t Count = 2;
        const uint32_t NEventsPtr = 0;
        const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
        const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
        auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
        Subscriptions[0].userdata =
            WasmEdge::EndianValue(0x1010101010101010).le();
        Subscriptions[0].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le();
        Subscriptions[0].u.u.fd_write.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[1].userdata =
            WasmEdge::EndianValue(0x2020202020202020).le();
        Subscriptions[1].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
        Subscriptions[1].u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscriptions[1].u.u.clock.timeout =
            WasmEdge::EndianValue(
                std::chrono::nanoseconds(std::chrono::milliseconds(100))
                    .count())
                .le();
        Subscriptions[1].u.u.clock.precision = WasmEdge::EndianValue(1).le();
        Subscriptions[1].u.u.clock.flags =
            WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
        EXPECT_TRUE(
            WasiPollOneoff.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   InPtr, OutPtr, Count, NEventsPtr},
                               Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NEvents;
        EXPECT_TRUE(MemInst.loadValue(NEvents, NEventsPtr));
        EXPECT_EQ(NEvents, 1);
        auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
        EXPECT_EQ(Events[0].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le());
        EXPECT_EQ(Events[0].userdata,
                  WasmEdge::EndianValue(0x1010101010101010).le());
      };
      auto PollReadWriteTimeout = [&]() {
        const uint32_t Count = 3;
        const uint32_t NEventsPtr = 0;
        const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
        const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
        auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
        Subscriptions[0].userdata =
            WasmEdge::EndianValue(0x1010101010101010).le();
        Subscriptions[0].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le();
        Subscriptions[0].u.u.fd_read.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[1].userdata =
            WasmEdge::EndianValue(0x2020202020202020).le();
        Subscriptions[1].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le();
        Subscriptions[1].u.u.fd_write.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[2].userdata =
            WasmEdge::EndianValue(0x3030303030303030).le();
        Subscriptions[2].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
        Subscriptions[2].u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscriptions[2].u.u.clock.timeout =
            WasmEdge::EndianValue(
                std::chrono::nanoseconds(std::chrono::milliseconds(100))
                    .count())
                .le();
        Subscriptions[2].u.u.clock.precision = WasmEdge::EndianValue(1).le();
        Subscriptions[2].u.u.clock.flags =
            WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
        EXPECT_TRUE(
            WasiPollOneoff.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   InPtr, OutPtr, Count, NEventsPtr},
                               Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NEvents;
        EXPECT_TRUE(MemInst.loadValue(NEvents, NEventsPtr));
        EXPECT_EQ(NEvents, 1);
        auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
        EXPECT_EQ(Events[0].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le());
        EXPECT_EQ(Events[0].userdata,
                  WasmEdge::EndianValue(0x3030303030303030).le());
      };
      auto PollReadWriteWrite = [&]() {
        const uint32_t Count = 3;
        const uint32_t NEventsPtr = 0;
        const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
        const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
        auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
        Subscriptions[0].userdata =
            WasmEdge::EndianValue(0x1010101010101010).le();
        Subscriptions[0].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le();
        Subscriptions[0].u.u.fd_read.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[1].userdata =
            WasmEdge::EndianValue(0x2020202020202020).le();
        Subscriptions[1].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le();
        Subscriptions[1].u.u.fd_write.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[2].userdata =
            WasmEdge::EndianValue(0x3030303030303030).le();
        Subscriptions[2].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
        Subscriptions[2].u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscriptions[2].u.u.clock.timeout =
            WasmEdge::EndianValue(
                std::chrono::nanoseconds(std::chrono::milliseconds(100))
                    .count())
                .le();
        Subscriptions[2].u.u.clock.precision = WasmEdge::EndianValue(1).le();
        Subscriptions[2].u.u.clock.flags =
            WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
        EXPECT_TRUE(
            WasiPollOneoff.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   InPtr, OutPtr, Count, NEventsPtr},
                               Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NEvents;
        EXPECT_TRUE(MemInst.loadValue(NEvents, NEventsPtr));
        EXPECT_EQ(NEvents, 1);
        auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
        EXPECT_EQ(Events[0].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le());
        EXPECT_EQ(Events[0].userdata,
                  WasmEdge::EndianValue(0x2020202020202020).le());
      };
      auto PollReadWriteReadWrite = [&]() {
        const uint32_t Count = 3;
        const uint32_t NEventsPtr = 0;
        const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
        const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
        auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
        Subscriptions[0].userdata =
            WasmEdge::EndianValue(0x1010101010101010).le();
        Subscriptions[0].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le();
        Subscriptions[0].u.u.fd_read.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[1].userdata =
            WasmEdge::EndianValue(0x2020202020202020).le();
        Subscriptions[1].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le();
        Subscriptions[1].u.u.fd_write.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[2].userdata =
            WasmEdge::EndianValue(0x3030303030303030).le();
        Subscriptions[2].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
        Subscriptions[2].u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscriptions[2].u.u.clock.timeout =
            WasmEdge::EndianValue(
                std::chrono::nanoseconds(std::chrono::milliseconds(100))
                    .count())
                .le();
        Subscriptions[2].u.u.clock.precision = WasmEdge::EndianValue(1).le();
        Subscriptions[2].u.u.clock.flags =
            WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
        EXPECT_TRUE(
            WasiPollOneoff.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   InPtr, OutPtr, Count, NEventsPtr},
                               Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NEvents;
        EXPECT_TRUE(MemInst.loadValue(NEvents, NEventsPtr));
        EXPECT_EQ(NEvents, 2);
        auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
        EXPECT_EQ(Events[0].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le());
        EXPECT_EQ(Events[0].userdata,
                  WasmEdge::EndianValue(0x1010101010101010).le());
        EXPECT_EQ(
            Events[0].fd_readwrite.nbytes,
            WasmEdge::EndianValue<__wasi_filesize_t>("server"sv.size()).le());
        EXPECT_EQ(Events[1].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le());
        EXPECT_EQ(Events[1].userdata,
                  WasmEdge::EndianValue(0x2020202020202020).le());
      };

      // set nonblock flag
      EXPECT_TRUE(WasiFdFdstatSetFlags.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              Fd, static_cast<uint32_t>(__WASI_FDFLAGS_NONBLOCK)},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

      // write data until buffer full
      writeUntilFull(MemInst, CallFrame, WasiSockSend, Fd);

      // poll read, write and 100 milliseconds, expect timeout
      PollReadWriteTimeout();

      // request server to recv data
      requestAction(Action, ServerAction::Recv, ActionRequested, Mutex,
                    ActionProcessed, ActionDone);

      // poll write and 100 milliseconds, expect write
      PollWrite();

      // poll read, write and 100 milliseconds, expect write
      PollReadWriteWrite();

      // request server to send data
      requestAction(Action, ServerAction::Send, ActionRequested, Mutex,
                    ActionProcessed, ActionDone);

      sleepForMacWin();

      // poll read, write and 100 milliseconds, expect read and write
      PollReadWriteReadWrite();

      // close socket
      EXPECT_TRUE(WasiFdClose.run(
          CallFrame, std::initializer_list<WasmEdge::ValVariant>{Fd}, Errno));
      Env.fini();
    }

    postAction(Action, ServerAction::Stop, ActionRequested, Mutex);
    Server.join();
  }
}

#if !WASMEDGE_OS_WINDOWS
TEST(WasiTest, EpollOneoffSocket) {
  // Test epoll_oneoff on sockets.
  //
  //   1.  Sockets of the V1 API.
  //   2.  Sockets of the V1 API, polled for read and write.

  // Sockets of the V1 API.
  {
    std::atomic<ServerAction> Action(ServerAction::Start);
    std::atomic_bool ActionDone(false);
    std::mutex Mutex;
    std::condition_variable ActionRequested;
    std::condition_variable ActionProcessed;
    const std::array<uint8_t, 4> Address{127, 0, 0, 1};
    const uint32_t Port = 18003;

    std::thread Server([&]() {
      WasmEdge::Host::WASI::Environ Env;
      WasmEdge::Runtime::Instance::ModuleInstance Mod("");
      Mod.addHostMemory(
          "memory",
          std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
              WasmEdge::AST::MemoryType(1)));
      auto *MemInstPtr = Mod.findMemoryExports("memory");
      ASSERT_TRUE(MemInstPtr != nullptr);
      auto &MemInst = *MemInstPtr;
      WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

      WasmEdge::Host::WasiFdClose WasiFdClose(Env);
      WasmEdge::Host::WasiFdFdstatSetFlags WasiFdFdstatSetFlags(Env);
      WasmEdge::Host::WasiSockAcceptV1 WasiSockAccept(Env);
      WasmEdge::Host::WasiSockBindV1 WasiSockBind(Env);
      WasmEdge::Host::WasiSockListenV1 WasiSockListen(Env);
      WasmEdge::Host::WasiSockOpenV1 WasiSockOpen(Env);
      WasmEdge::Host::WasiSockRecvV1 WasiSockRecv(Env);
      WasmEdge::Host::WasiSockSendV1 WasiSockSend(Env);
      WasmEdge::Host::WasiSockSetOpt WasiSockSetOpt(Env);

      std::array<WasmEdge::ValVariant, 1> Errno;
      const uint32_t FdPtr = 0;
      const uint32_t AddressPtr = 4;
      const int32_t Backlog = 1;
      int32_t ConnectionFd = -1;

      Env.init({}, "test"s, {}, {});
      while (true) {
        {
          std::unique_lock<std::mutex> Lock(Mutex);
          ActionRequested.wait(Lock,
                               [&]() { return Action != ServerAction::None; });
        }
        switch (
            Action.exchange(ServerAction::None, std::memory_order_acquire)) {
        case ServerAction::None: {
          continue;
        }
        case ServerAction::Stop: {
          // close socket
          EXPECT_TRUE(WasiFdClose.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{ConnectionFd},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          Env.fini();
          return;
        }
        case ServerAction::Start: {
          int32_t ServerFd = -1;
          // open socket
          EXPECT_TRUE(WasiSockOpen.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{
                  static_cast<uint32_t>(__WASI_ADDRESS_FAMILY_INET4),
                  static_cast<uint32_t>(__WASI_SOCK_TYPE_SOCK_STREAM), FdPtr},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
          EXPECT_TRUE((MemInst.loadValue(ServerFd, FdPtr)));

          // set socket options
          const uint32_t SockOptionsPtr = 0;
          const uint32_t One = 1;
          MemInst.storeValue(One, SockOptionsPtr);
          EXPECT_TRUE(WasiSockSetOpt.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{
                  ServerFd,
                  static_cast<uint32_t>(__WASI_SOCK_OPT_LEVEL_SOL_SOCKET),
                  static_cast<uint32_t>(__WASI_SOCK_OPT_SO_REUSEADDR),
                  static_cast<uint32_t>(SockOptionsPtr),
                  static_cast<uint32_t>(sizeof(One))},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          // bind port
          writeAddress(MemInst, Address, AddressPtr);
          EXPECT_TRUE(
              WasiSockBind.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   ServerFd, AddressPtr, Port},
                               Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          // listen port
          EXPECT_TRUE(WasiSockListen.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{ServerFd, Backlog},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          postDone(Mutex, ActionProcessed, ActionDone);

          // accept port
          EXPECT_TRUE(WasiSockAccept.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{ServerFd, FdPtr},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
          EXPECT_TRUE((MemInst.loadValue(ConnectionFd, FdPtr)));

          // close socket
          EXPECT_TRUE(WasiFdClose.run(
              CallFrame, std::initializer_list<WasmEdge::ValVariant>{ServerFd},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          // set nonblock flag
          EXPECT_TRUE(WasiFdFdstatSetFlags.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{
                  ConnectionFd, static_cast<uint32_t>(__WASI_FDFLAGS_NONBLOCK)},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          continue;
        }
        case ServerAction::Send: {
          const uint32_t IOVecSize = 1;
          const uint32_t NWrittenPtr = 0;
          const uint32_t IOVecPtr = NWrittenPtr + sizeof(__wasi_size_t);
          const uint32_t DataPtr =
              IOVecPtr + sizeof(__wasi_ciovec_t) * IOVecSize;
          const uint32_t SiFlags = 0;
          const auto Data = "server"sv;
          writeString(MemInst, Data, DataPtr);
          auto IOVec = MemInst.getSpan<__wasi_ciovec_t>(IOVecPtr, IOVecSize);
          IOVec[0].buf = WasmEdge::EndianValue(DataPtr).le();
          IOVec[0].buf_len =
              WasmEdge::EndianValue(static_cast<__wasi_size_t>(Data.size()))
                  .le();
          EXPECT_TRUE(WasiSockSend.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{
                  ConnectionFd, IOVecPtr, IOVecSize, SiFlags, NWrittenPtr},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
          __wasi_size_t NWritten;
          EXPECT_TRUE((MemInst.loadValue(NWritten, NWrittenPtr)));
          EXPECT_EQ(NWritten, Data.size());

          postDone(Mutex, ActionProcessed, ActionDone);
          continue;
        }
        case ServerAction::Recv: {
          // read data until buffer empty
          while (true) {
            const uint32_t IOVecSize = 1;
            const uint32_t NReadPtr = 0;
            const uint32_t RoFlagsPtr = NReadPtr + sizeof(__wasi_size_t);
            const uint32_t IOVecPtr = RoFlagsPtr + sizeof(__wasi_size_t);
            const uint32_t DataPtr =
                IOVecPtr + sizeof(__wasi_iovec_t) * IOVecSize;
            const uint32_t RiFlags = 0;
            auto IOVec = MemInst.getSpan<__wasi_ciovec_t>(IOVecPtr, IOVecSize);
            IOVec[0].buf = WasmEdge::EndianValue(DataPtr).le();
            IOVec[0].buf_len = WasmEdge::EndianValue(32768).le();
            EXPECT_TRUE(
                WasiSockRecv.run(CallFrame,
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     ConnectionFd, IOVecPtr, IOVecSize, RiFlags,
                                     NReadPtr, RoFlagsPtr},
                                 Errno));
            if (Errno[0].get<int32_t>() != __WASI_ERRNO_SUCCESS) {
              EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_AGAIN);
              break;
            }
          }

          postDone(Mutex, ActionProcessed, ActionDone);
          continue;
        }
        }
      }
    });

    WasmEdge::Host::WASI::Environ Env;
    WasmEdge::Runtime::Instance::ModuleInstance Mod("");
    Mod.addHostMemory(
        "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                      WasmEdge::AST::MemoryType(1)));
    auto *MemInstPtr = Mod.findMemoryExports("memory");
    ASSERT_TRUE(MemInstPtr != nullptr);
    auto &MemInst = *MemInstPtr;
    WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

    WasmEdge::Host::WasiFdClose WasiFdClose(Env);
    WasmEdge::Host::WasiFdFdstatSetFlags WasiFdFdstatSetFlags(Env);
    WasmEdge::Host::WasiPollOneoff<WasmEdge::Host::WASI::TriggerType::Edge>
        WasiPollOneoff(Env);
    WasmEdge::Host::WasiSockConnectV1 WasiSockConnect(Env);
    WasmEdge::Host::WasiSockOpenV1 WasiSockOpen(Env);
    WasmEdge::Host::WasiSockRecvV1 WasiSockRecv(Env);
    WasmEdge::Host::WasiSockSendV1 WasiSockSend(Env);

    std::array<WasmEdge::ValVariant, 1> Errno;
    const uint32_t FdPtr = 0;
    const uint32_t AddressPtr = 4;

    {
      Env.init({}, "test"s, {}, {});

      // open socket
      EXPECT_TRUE(WasiSockOpen.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_ADDRESS_FAMILY_INET4),
              static_cast<uint32_t>(__WASI_SOCK_TYPE_SOCK_STREAM), FdPtr},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
      int32_t Fd;
      EXPECT_TRUE((MemInst.loadValue(Fd, FdPtr)));

      {
        std::unique_lock<std::mutex> Lock(Mutex);
        ActionProcessed.wait(Lock,
                             [&]() { return ActionDone.exchange(false); });
      }

      // connect server
      writeAddress(MemInst, Address, AddressPtr);
      EXPECT_TRUE(WasiSockConnect.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{Fd, AddressPtr, Port},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

      auto PollReadTimeout = [&]() {
        const uint32_t Count = 2;
        const uint32_t NEventsPtr = 0;
        const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
        const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
        auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
        Subscriptions[0].userdata =
            WasmEdge::EndianValue(0x1010101010101010).le();
        Subscriptions[0].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le();
        Subscriptions[0].u.u.fd_read.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[1].userdata =
            WasmEdge::EndianValue(0x2020202020202020).le();
        Subscriptions[1].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
        Subscriptions[1].u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscriptions[1].u.u.clock.timeout =
            WasmEdge::EndianValue(
                std::chrono::nanoseconds(std::chrono::milliseconds(100))
                    .count())
                .le();
        Subscriptions[1].u.u.clock.precision = WasmEdge::EndianValue(1).le();
        Subscriptions[1].u.u.clock.flags =
            WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
        EXPECT_TRUE(
            WasiPollOneoff.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   InPtr, OutPtr, Count, NEventsPtr},
                               Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NEvents;
        EXPECT_TRUE((MemInst.loadValue(NEvents, NEventsPtr)));
        EXPECT_EQ(NEvents, 1);
        auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
        EXPECT_EQ(Events[0].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le());
        EXPECT_EQ(Events[0].userdata,
                  WasmEdge::EndianValue(0x2020202020202020).le());
      };
      auto PollRead = [&]() {
        const uint32_t Count = 2;
        const uint32_t NEventsPtr = 0;
        const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
        const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
        auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
        Subscriptions[0].userdata =
            WasmEdge::EndianValue(0x1010101010101010).le();
        Subscriptions[0].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le();
        Subscriptions[0].u.u.fd_read.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[1].userdata =
            WasmEdge::EndianValue(0x2020202020202020).le();
        Subscriptions[1].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
        Subscriptions[1].u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscriptions[1].u.u.clock.timeout =
            WasmEdge::EndianValue(
                std::chrono::nanoseconds(std::chrono::milliseconds(100))
                    .count())
                .le();
        Subscriptions[1].u.u.clock.precision = WasmEdge::EndianValue(1).le();
        Subscriptions[1].u.u.clock.flags =
            WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
        EXPECT_TRUE(
            WasiPollOneoff.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   InPtr, OutPtr, Count, NEventsPtr},
                               Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NEvents;
        EXPECT_TRUE((MemInst.loadValue(NEvents, NEventsPtr)));
        EXPECT_EQ(NEvents, 1);
        auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
        EXPECT_EQ(Events[0].userdata,
                  WasmEdge::EndianValue(0x1010101010101010).le());
        EXPECT_EQ(Events[0].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le());
        EXPECT_EQ(
            Events[0].fd_readwrite.nbytes,
            WasmEdge::EndianValue<__wasi_filesize_t>("server"sv.size()).le());
        EXPECT_EQ(Events[0].fd_readwrite.flags, WasmEdge::EndianValue(0).le());
      };
      auto PollWriteTimeout = [&]() {
        const uint32_t Count = 2;
        const uint32_t NEventsPtr = 0;
        const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
        const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
        auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
        Subscriptions[0].userdata =
            WasmEdge::EndianValue(0x1010101010101010).le();
        Subscriptions[0].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le();
        Subscriptions[0].u.u.fd_write.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[1].userdata =
            WasmEdge::EndianValue(0x2020202020202020).le();
        Subscriptions[1].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
        Subscriptions[1].u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscriptions[1].u.u.clock.timeout =
            WasmEdge::EndianValue(
                std::chrono::nanoseconds(std::chrono::milliseconds(100))
                    .count())
                .le();
        Subscriptions[1].u.u.clock.precision = WasmEdge::EndianValue(1).le();
        Subscriptions[1].u.u.clock.flags =
            WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
        EXPECT_TRUE(
            WasiPollOneoff.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   InPtr, OutPtr, Count, NEventsPtr},
                               Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NEvents;
        EXPECT_TRUE((MemInst.loadValue(NEvents, NEventsPtr)));
        EXPECT_EQ(NEvents, 1);
        auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
        EXPECT_EQ(Events[0].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le());
        EXPECT_EQ(Events[0].userdata,
                  WasmEdge::EndianValue(0x2020202020202020).le());
      };
      auto PollWrite = [&]() {
        const uint32_t Count = 2;
        const uint32_t NEventsPtr = 0;
        const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
        const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
        auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
        Subscriptions[0].userdata =
            WasmEdge::EndianValue(0x1010101010101010).le();
        Subscriptions[0].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le();
        Subscriptions[0].u.u.fd_write.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[1].userdata =
            WasmEdge::EndianValue(0x2020202020202020).le();
        Subscriptions[1].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
        Subscriptions[1].u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscriptions[1].u.u.clock.timeout =
            WasmEdge::EndianValue(
                std::chrono::nanoseconds(std::chrono::milliseconds(100))
                    .count())
                .le();
        Subscriptions[1].u.u.clock.precision = WasmEdge::EndianValue(1).le();
        Subscriptions[1].u.u.clock.flags =
            WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
        EXPECT_TRUE(
            WasiPollOneoff.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   InPtr, OutPtr, Count, NEventsPtr},
                               Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NEvents;
        EXPECT_TRUE(MemInst.loadValue(NEvents, NEventsPtr));
        EXPECT_EQ(NEvents, 1);
        auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
        EXPECT_EQ(Events[0].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le());
        EXPECT_EQ(Events[0].userdata,
                  WasmEdge::EndianValue(0x1010101010101010).le());
      };
      // poll read and 100 milliseconds, expect timeout
      PollReadTimeout();

      // request server to send data
      requestAction(Action, ServerAction::Send, ActionRequested, Mutex,
                    ActionProcessed, ActionDone);

      // poll read and 100 milliseconds, expect read event
      PollRead();

      // read data
      {
        const uint32_t IOVecSize = 1;
        const uint32_t NReadPtr = 0;
        const uint32_t RoFlagsPtr = NReadPtr + sizeof(__wasi_size_t);
        const uint32_t IOVecPtr = RoFlagsPtr + sizeof(__wasi_size_t);
        const uint32_t DataPtr = IOVecPtr + sizeof(__wasi_iovec_t) * IOVecSize;
        const uint32_t RiFlags = 0;
        auto IOVec = MemInst.getSpan<__wasi_ciovec_t>(IOVecPtr, IOVecSize);
        IOVec[0].buf = WasmEdge::EndianValue(DataPtr).le();
        IOVec[0].buf_len = WasmEdge::EndianValue(256).le();
        EXPECT_TRUE(WasiSockRecv.run(
            CallFrame,
            std::initializer_list<WasmEdge::ValVariant>{
                Fd, IOVecPtr, IOVecSize, RiFlags, NReadPtr, RoFlagsPtr},
            Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NRead;
        EXPECT_TRUE(MemInst.loadValue(NRead, NReadPtr));
        EXPECT_EQ(NRead, "server"sv.size());
      }

      // poll read and 100 milliseconds, expect timeout
      PollReadTimeout();

      // set nonblock flag
      EXPECT_TRUE(WasiFdFdstatSetFlags.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              Fd, static_cast<uint32_t>(__WASI_FDFLAGS_NONBLOCK)},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

      // write data until buffer full
      writeUntilFull(MemInst, CallFrame, WasiSockSend, Fd);

      // poll write and 100 milliseconds, expect timeout
      PollWriteTimeout();

      // request server to recv data
      requestAction(Action, ServerAction::Recv, ActionRequested, Mutex,
                    ActionProcessed, ActionDone);

      // poll write and 100 milliseconds, expect write
      PollWrite();

      // close socket
      EXPECT_TRUE(WasiFdClose.run(
          CallFrame, std::initializer_list<WasmEdge::ValVariant>{Fd}, Errno));
      Env.fini();
    }

    postAction(Action, ServerAction::Stop, ActionRequested, Mutex);
    Server.join();
  }

  // Sockets of the V1 API, polled for read and write.
  {
    std::atomic<ServerAction> Action(ServerAction::Start);
    std::atomic_bool ActionDone(false);
    std::mutex Mutex;
    std::condition_variable ActionRequested;
    std::condition_variable ActionProcessed;
    const std::array<uint8_t, 4> Address{127, 0, 0, 1};
    const uint32_t Port = 18006;

    std::thread Server([&]() {
      WasmEdge::Host::WASI::Environ Env;
      WasmEdge::Runtime::Instance::ModuleInstance Mod("");
      Mod.addHostMemory(
          "memory",
          std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
              WasmEdge::AST::MemoryType(1)));
      auto *MemInstPtr = Mod.findMemoryExports("memory");
      ASSERT_TRUE(MemInstPtr != nullptr);
      auto &MemInst = *MemInstPtr;
      WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

      WasmEdge::Host::WasiFdClose WasiFdClose(Env);
      WasmEdge::Host::WasiFdFdstatSetFlags WasiFdFdstatSetFlags(Env);
      WasmEdge::Host::WasiSockAcceptV1 WasiSockAccept(Env);
      WasmEdge::Host::WasiSockBindV1 WasiSockBind(Env);
      WasmEdge::Host::WasiSockListenV1 WasiSockListen(Env);
      WasmEdge::Host::WasiSockOpenV1 WasiSockOpen(Env);
      WasmEdge::Host::WasiSockRecvV1 WasiSockRecv(Env);
      WasmEdge::Host::WasiSockSendV1 WasiSockSend(Env);
      WasmEdge::Host::WasiSockSetOpt WasiSockSetOpt(Env);

      std::array<WasmEdge::ValVariant, 1> Errno;
      const uint32_t FdPtr = 0;
      const uint32_t AddressPtr = 4;
      const int32_t Backlog = 1;
      int32_t ConnectionFd = -1;

      Env.init({}, "test"s, {}, {});
      while (true) {
        {
          std::unique_lock<std::mutex> Lock(Mutex);
          ActionRequested.wait(Lock,
                               [&]() { return Action != ServerAction::None; });
        }
        switch (
            Action.exchange(ServerAction::None, std::memory_order_acquire)) {
        case ServerAction::None: {
          continue;
        }
        case ServerAction::Stop: {
          // close socket
          EXPECT_TRUE(WasiFdClose.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{ConnectionFd},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          Env.fini();
          return;
        }
        case ServerAction::Start: {
          int32_t ServerFd = -1;
          // open socket
          EXPECT_TRUE(WasiSockOpen.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{
                  static_cast<uint32_t>(__WASI_ADDRESS_FAMILY_INET4),
                  static_cast<uint32_t>(__WASI_SOCK_TYPE_SOCK_STREAM), FdPtr},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
          EXPECT_TRUE((MemInst.loadValue(ServerFd, FdPtr)));

          // set socket options
          const uint32_t SockOptionsPtr = 0;
          const uint32_t One = 1;
          MemInst.storeValue(One, SockOptionsPtr);
          EXPECT_TRUE(WasiSockSetOpt.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{
                  ServerFd,
                  static_cast<uint32_t>(__WASI_SOCK_OPT_LEVEL_SOL_SOCKET),
                  static_cast<uint32_t>(__WASI_SOCK_OPT_SO_REUSEADDR),
                  static_cast<uint32_t>(SockOptionsPtr),
                  static_cast<uint32_t>(sizeof(One))},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          // bind port
          writeAddress(MemInst, Address, AddressPtr);
          EXPECT_TRUE(
              WasiSockBind.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   ServerFd, AddressPtr, Port},
                               Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          // listen port
          EXPECT_TRUE(WasiSockListen.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{ServerFd, Backlog},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          postDone(Mutex, ActionProcessed, ActionDone);

          // accept port
          EXPECT_TRUE(WasiSockAccept.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{ServerFd, FdPtr},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
          EXPECT_TRUE((MemInst.loadValue(ConnectionFd, FdPtr)));

          // close socket
          EXPECT_TRUE(WasiFdClose.run(
              CallFrame, std::initializer_list<WasmEdge::ValVariant>{ServerFd},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          // set nonblock flag
          EXPECT_TRUE(WasiFdFdstatSetFlags.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{
                  ConnectionFd, static_cast<uint32_t>(__WASI_FDFLAGS_NONBLOCK)},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

          continue;
        }
        case ServerAction::Send: {
          const uint32_t IOVecSize = 1;
          const uint32_t NWrittenPtr = 0;
          const uint32_t IOVecPtr = NWrittenPtr + sizeof(__wasi_size_t);
          const uint32_t DataPtr =
              IOVecPtr + sizeof(__wasi_ciovec_t) * IOVecSize;
          const uint32_t SiFlags = 0;
          const auto Data = "server"sv;
          writeString(MemInst, Data, DataPtr);
          auto IOVec = MemInst.getSpan<__wasi_ciovec_t>(IOVecPtr, IOVecSize);
          IOVec[0].buf = WasmEdge::EndianValue(DataPtr).le();
          IOVec[0].buf_len =
              WasmEdge::EndianValue(static_cast<__wasi_size_t>(Data.size()))
                  .le();
          EXPECT_TRUE(WasiSockSend.run(
              CallFrame,
              std::initializer_list<WasmEdge::ValVariant>{
                  ConnectionFd, IOVecPtr, IOVecSize, SiFlags, NWrittenPtr},
              Errno));
          EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
          __wasi_size_t NWritten;
          EXPECT_TRUE((MemInst.loadValue(NWritten, NWrittenPtr)));
          EXPECT_EQ(NWritten, Data.size());

          postDone(Mutex, ActionProcessed, ActionDone);
          continue;
        }
        case ServerAction::Recv: {
          // read data until buffer empty
          while (true) {
            const uint32_t IOVecSize = 1;
            const uint32_t NReadPtr = 0;
            const uint32_t RoFlagsPtr = NReadPtr + sizeof(__wasi_size_t);
            const uint32_t IOVecPtr = RoFlagsPtr + sizeof(__wasi_size_t);
            const uint32_t DataPtr =
                IOVecPtr + sizeof(__wasi_iovec_t) * IOVecSize;
            const uint32_t RiFlags = 0;
            auto IOVec = MemInst.getSpan<__wasi_ciovec_t>(IOVecPtr, IOVecSize);
            IOVec[0].buf = WasmEdge::EndianValue(DataPtr).le();
            IOVec[0].buf_len = WasmEdge::EndianValue(32768).le();
            EXPECT_TRUE(
                WasiSockRecv.run(CallFrame,
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     ConnectionFd, IOVecPtr, IOVecSize, RiFlags,
                                     NReadPtr, RoFlagsPtr},
                                 Errno));
            if (Errno[0].get<int32_t>() != __WASI_ERRNO_SUCCESS) {
              EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_AGAIN);
              break;
            }
          }

          postDone(Mutex, ActionProcessed, ActionDone);
          continue;
        }
        }
      }
    });

    WasmEdge::Host::WASI::Environ Env;
    WasmEdge::Runtime::Instance::ModuleInstance Mod("");
    Mod.addHostMemory(
        "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                      WasmEdge::AST::MemoryType(1)));
    auto *MemInstPtr = Mod.findMemoryExports("memory");
    ASSERT_TRUE(MemInstPtr != nullptr);
    auto &MemInst = *MemInstPtr;
    WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

    WasmEdge::Host::WasiFdClose WasiFdClose(Env);
    WasmEdge::Host::WasiFdFdstatSetFlags WasiFdFdstatSetFlags(Env);
    WasmEdge::Host::WasiPollOneoff<WasmEdge::Host::WASI::TriggerType::Edge>
        WasiPollOneoff(Env);
    WasmEdge::Host::WasiSockConnectV1 WasiSockConnect(Env);
    WasmEdge::Host::WasiSockOpenV1 WasiSockOpen(Env);
    WasmEdge::Host::WasiSockRecvV1 WasiSockRecv(Env);
    WasmEdge::Host::WasiSockSendV1 WasiSockSend(Env);

    std::array<WasmEdge::ValVariant, 1> Errno;
    const uint32_t FdPtr = 0;
    const uint32_t AddressPtr = 4;

    {
      Env.init({}, "test"s, {}, {});

      // open socket
      EXPECT_TRUE(WasiSockOpen.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_ADDRESS_FAMILY_INET4),
              static_cast<uint32_t>(__WASI_SOCK_TYPE_SOCK_STREAM), FdPtr},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
      int32_t Fd;
      EXPECT_TRUE((MemInst.loadValue(Fd, FdPtr)));

      {
        std::unique_lock<std::mutex> Lock(Mutex);
        ActionProcessed.wait(Lock,
                             [&]() { return ActionDone.exchange(false); });
      }

      // connect server
      writeAddress(MemInst, Address, AddressPtr);
      EXPECT_TRUE(WasiSockConnect.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{Fd, AddressPtr, Port},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

      auto PollWrite = [&]() {
        const uint32_t Count = 2;
        const uint32_t NEventsPtr = 0;
        const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
        const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
        auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
        Subscriptions[0].userdata =
            WasmEdge::EndianValue(0x1010101010101010).le();
        Subscriptions[0].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le();
        Subscriptions[0].u.u.fd_write.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[1].userdata =
            WasmEdge::EndianValue(0x2020202020202020).le();
        Subscriptions[1].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
        Subscriptions[1].u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscriptions[1].u.u.clock.timeout =
            WasmEdge::EndianValue(
                std::chrono::nanoseconds(std::chrono::milliseconds(100))
                    .count())
                .le();
        Subscriptions[1].u.u.clock.precision = WasmEdge::EndianValue(1).le();
        Subscriptions[1].u.u.clock.flags =
            WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
        EXPECT_TRUE(
            WasiPollOneoff.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   InPtr, OutPtr, Count, NEventsPtr},
                               Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NEvents;
        EXPECT_TRUE(MemInst.loadValue(NEvents, NEventsPtr));
        EXPECT_EQ(NEvents, 1);
        auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
        EXPECT_EQ(Events[0].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le());
        EXPECT_EQ(Events[0].userdata,
                  WasmEdge::EndianValue(0x1010101010101010).le());
      };
      auto PollReadWriteTimeout = [&]() {
        const uint32_t Count = 3;
        const uint32_t NEventsPtr = 0;
        const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
        const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
        auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
        Subscriptions[0].userdata =
            WasmEdge::EndianValue(0x1010101010101010).le();
        Subscriptions[0].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le();
        Subscriptions[0].u.u.fd_read.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[1].userdata =
            WasmEdge::EndianValue(0x2020202020202020).le();
        Subscriptions[1].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le();
        Subscriptions[1].u.u.fd_write.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[2].userdata =
            WasmEdge::EndianValue(0x3030303030303030).le();
        Subscriptions[2].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
        Subscriptions[2].u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscriptions[2].u.u.clock.timeout =
            WasmEdge::EndianValue(
                std::chrono::nanoseconds(std::chrono::milliseconds(100))
                    .count())
                .le();
        Subscriptions[2].u.u.clock.precision = WasmEdge::EndianValue(1).le();
        Subscriptions[2].u.u.clock.flags =
            WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
        EXPECT_TRUE(
            WasiPollOneoff.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   InPtr, OutPtr, Count, NEventsPtr},
                               Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NEvents;
        EXPECT_TRUE(MemInst.loadValue(NEvents, NEventsPtr));
        EXPECT_EQ(NEvents, 1);
        auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
        EXPECT_EQ(Events[0].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le());
        EXPECT_EQ(Events[0].userdata,
                  WasmEdge::EndianValue(0x3030303030303030).le());
      };
      auto PollReadWriteWrite = [&]() {
        const uint32_t Count = 3;
        const uint32_t NEventsPtr = 0;
        const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
        const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
        auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
        Subscriptions[0].userdata =
            WasmEdge::EndianValue(0x1010101010101010).le();
        Subscriptions[0].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le();
        Subscriptions[0].u.u.fd_read.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[1].userdata =
            WasmEdge::EndianValue(0x2020202020202020).le();
        Subscriptions[1].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le();
        Subscriptions[1].u.u.fd_write.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[2].userdata =
            WasmEdge::EndianValue(0x3030303030303030).le();
        Subscriptions[2].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
        Subscriptions[2].u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscriptions[2].u.u.clock.timeout =
            WasmEdge::EndianValue(
                std::chrono::nanoseconds(std::chrono::milliseconds(100))
                    .count())
                .le();
        Subscriptions[2].u.u.clock.precision = WasmEdge::EndianValue(1).le();
        Subscriptions[2].u.u.clock.flags =
            WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
        EXPECT_TRUE(
            WasiPollOneoff.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   InPtr, OutPtr, Count, NEventsPtr},
                               Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NEvents;
        EXPECT_TRUE(MemInst.loadValue(NEvents, NEventsPtr));
        EXPECT_EQ(NEvents, 1);
        auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
        EXPECT_EQ(Events[0].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le());
        EXPECT_EQ(Events[0].userdata,
                  WasmEdge::EndianValue(0x2020202020202020).le());
      };
      auto PollReadWriteReadWrite = [&]() {
        const uint32_t Count = 3;
        const uint32_t NEventsPtr = 0;
        const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
        const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
        auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
        Subscriptions[0].userdata =
            WasmEdge::EndianValue(0x1010101010101010).le();
        Subscriptions[0].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le();
        Subscriptions[0].u.u.fd_read.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[1].userdata =
            WasmEdge::EndianValue(0x2020202020202020).le();
        Subscriptions[1].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le();
        Subscriptions[1].u.u.fd_write.file_descriptor =
            WasmEdge::EndianValue(Fd).le();
        Subscriptions[2].userdata =
            WasmEdge::EndianValue(0x3030303030303030).le();
        Subscriptions[2].u.tag =
            WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
        Subscriptions[2].u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscriptions[2].u.u.clock.timeout =
            WasmEdge::EndianValue(
                std::chrono::nanoseconds(std::chrono::milliseconds(100))
                    .count())
                .le();
        Subscriptions[2].u.u.clock.precision = WasmEdge::EndianValue(1).le();
        Subscriptions[2].u.u.clock.flags =
            WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
        EXPECT_TRUE(
            WasiPollOneoff.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   InPtr, OutPtr, Count, NEventsPtr},
                               Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        __wasi_size_t NEvents;
        EXPECT_TRUE(MemInst.loadValue(NEvents, NEventsPtr));
        EXPECT_EQ(NEvents, 2);
        auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
        EXPECT_EQ(Events[0].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le());
        EXPECT_EQ(Events[0].userdata,
                  WasmEdge::EndianValue(0x1010101010101010).le());
        EXPECT_EQ(
            Events[0].fd_readwrite.nbytes,
            WasmEdge::EndianValue<__wasi_filesize_t>("server"sv.size()).le());
        EXPECT_EQ(Events[1].type,
                  WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le());
        EXPECT_EQ(Events[1].userdata,
                  WasmEdge::EndianValue(0x2020202020202020).le());
      };

      // set nonblock flag
      EXPECT_TRUE(WasiFdFdstatSetFlags.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              Fd, static_cast<uint32_t>(__WASI_FDFLAGS_NONBLOCK)},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

      // write data until buffer full
      writeUntilFull(MemInst, CallFrame, WasiSockSend, Fd);

      // poll read, write and 100 milliseconds, expect timeout
      PollReadWriteTimeout();

      // request server to recv data
      requestAction(Action, ServerAction::Recv, ActionRequested, Mutex,
                    ActionProcessed, ActionDone);

      // poll write and 100 milliseconds, expect write
      PollWrite();

      // poll read, write and 100 milliseconds, expect write
      PollReadWriteWrite();

      // request server to send data
      requestAction(Action, ServerAction::Send, ActionRequested, Mutex,
                    ActionProcessed, ActionDone);

      sleepForMacWin();

      // poll read, write and 100 milliseconds, expect read and write
      PollReadWriteReadWrite();

      // close socket
      EXPECT_TRUE(WasiFdClose.run(
          CallFrame, std::initializer_list<WasmEdge::ValVariant>{Fd}, Errno));
      Env.fini();
    }

    postAction(Action, ServerAction::Stop, ActionRequested, Mutex);
    Server.join();
  }
}

TEST(WasiTest, PollOneoffPipeReadNBytes) {
  int PipeFds[2] = {-1, -1};
  ASSERT_EQ(pipe(PipeFds), 0);

  const std::string Payload(128, 'a');
  ASSERT_EQ(write(PipeFds[1], Payload.data(), Payload.size()),
            static_cast<ssize_t>(Payload.size()));

  WasmEdge::Host::WASI::Environ Env;
  WasmEdge::Runtime::Instance::ModuleInstance Mod("");
  Mod.addHostMemory(
      "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                    WasmEdge::AST::MemoryType(1)));
  auto *MemInstPtr = Mod.findMemoryExports("memory");
  ASSERT_TRUE(MemInstPtr != nullptr);
  auto &MemInst = *MemInstPtr;
  WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

  auto InitResult = Env.initWithFds({}, "test"s, {}, {}, PipeFds[0], 1, 2);
  ASSERT_TRUE(InitResult.has_value());

  WasmEdge::Host::WasiPollOneoff<WasmEdge::Host::WASI::TriggerType::Level>
      WasiPollOneoff(Env);

  std::array<WasmEdge::ValVariant, 1> Errno;
  const uint32_t Count = 2;
  const uint32_t NEventsPtr = 0;
  const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
  const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * Count;
  auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
  Subscriptions[0].userdata = WasmEdge::EndianValue(0x1010101010101010).le();
  Subscriptions[0].u.tag = WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le();
  Subscriptions[0].u.u.fd_read.file_descriptor =
      WasmEdge::EndianValue(UINT32_C(0)).le();
  Subscriptions[1].userdata = WasmEdge::EndianValue(0x2020202020202020).le();
  Subscriptions[1].u.tag = WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
  Subscriptions[1].u.u.clock.id =
      WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
  Subscriptions[1].u.u.clock.timeout =
      WasmEdge::EndianValue(
          std::chrono::nanoseconds(std::chrono::milliseconds(100)).count())
          .le();
  Subscriptions[1].u.u.clock.precision = WasmEdge::EndianValue(1).le();
  Subscriptions[1].u.u.clock.flags =
      WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();

  EXPECT_TRUE(WasiPollOneoff.run(CallFrame,
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     InPtr, OutPtr, Count, NEventsPtr},
                                 Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
  __wasi_size_t NEvents;
  EXPECT_TRUE(MemInst.loadValue(NEvents, NEventsPtr));
  EXPECT_EQ(NEvents, 1);
  auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
  EXPECT_EQ(Events[0].type,
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le());
  EXPECT_EQ(Events[0].userdata, WasmEdge::EndianValue(0x1010101010101010).le());
  EXPECT_EQ(Events[0].fd_readwrite.nbytes,
            WasmEdge::EndianValue<__wasi_filesize_t>(Payload.size()).le());
  EXPECT_EQ(Events[0].fd_readwrite.flags, WasmEdge::EndianValue(0).le());

  Env.fini();
  close(PipeFds[0]);
  close(PipeFds[1]);
}
#endif

TEST(WasiTest, Clock) {
  // Test the clock functions.
  //
  //   1.  clock_res_get.
  //   2.  clock_time_get.

  // clock_res_get.
  {
    WasmEdge::Host::WASI::Environ Env;
    WasmEdge::Runtime::Instance::ModuleInstance Mod("");
    Mod.addHostMemory(
        "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                      WasmEdge::AST::MemoryType(1)));
    auto *MemInstPtr = Mod.findMemoryExports("memory");
    ASSERT_TRUE(MemInstPtr != nullptr);
    auto &MemInst = *MemInstPtr;
    WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

    WasmEdge::Host::WasiClockResGet WasiClockResGet(Env);
    std::array<WasmEdge::ValVariant, 1> Errno;

    Env.init({}, "test"s, {}, {});
#if !WASMEDGE_OS_WINDOWS
    // realtime clock
    {
      timespec Timespec;
      int SysErrno = 0;
      if (clock_getres(CLOCK_REALTIME, &Timespec) != 0) {
        SysErrno = errno;
      }

      writeDummyMemoryContent(MemInst);
      EXPECT_TRUE(WasiClockResGet.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_CLOCKID_REALTIME), UINT32_C(0)},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), convertErrno(SysErrno));
      if (SysErrno == 0) {
        const uint64_t Res = convertTimespec(Timespec);
        EXPECT_EQ(
            WasmEdge::EndianValue(*MemInst.getPointer<const uint64_t *>(0))
                .le(),
            Res);
      }
    }

    // monotonic clock
    {
      timespec Timespec;
      int SysErrno = 0;
      if (clock_getres(CLOCK_MONOTONIC, &Timespec) != 0) {
        SysErrno = errno;
      }

      writeDummyMemoryContent(MemInst);
      EXPECT_TRUE(WasiClockResGet.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_CLOCKID_MONOTONIC), UINT32_C(0)},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), convertErrno(SysErrno));
      if (SysErrno == 0) {
        const uint64_t Res = convertTimespec(Timespec);
        EXPECT_EQ(
            WasmEdge::EndianValue(*MemInst.getPointer<const uint64_t *>(0))
                .le(),
            Res);
      }
    }

    // process cputime clock
    {
      timespec Timespec;
      int SysErrno = 0;
      if (clock_getres(CLOCK_PROCESS_CPUTIME_ID, &Timespec) != 0) {
        SysErrno = errno;
      }

      writeDummyMemoryContent(MemInst);
      EXPECT_TRUE(WasiClockResGet.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_CLOCKID_PROCESS_CPUTIME_ID),
              UINT32_C(0)},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), convertErrno(SysErrno));
      if (SysErrno == 0) {
        const uint64_t Res = convertTimespec(Timespec);
        EXPECT_EQ(
            WasmEdge::EndianValue(*MemInst.getPointer<const uint64_t *>(0))
                .le(),
            Res);
      }
    }

    // thread cputime clock
    {
      timespec Timespec;
      int SysErrno = 0;
      if (clock_getres(CLOCK_THREAD_CPUTIME_ID, &Timespec) != 0) {
        SysErrno = errno;
      }

      writeDummyMemoryContent(MemInst);
      EXPECT_TRUE(WasiClockResGet.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_CLOCKID_THREAD_CPUTIME_ID),
              UINT32_C(0)},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), convertErrno(SysErrno));
      if (SysErrno == 0) {
        const uint64_t Res = convertTimespec(Timespec);
        EXPECT_EQ(
            WasmEdge::EndianValue(*MemInst.getPointer<const uint64_t *>(0))
                .le(),
            Res);
      }
    }
#else
    // monotonic clock
    {
      WasmEdge::winapi::LARGE_INTEGER_ Frequency;
      WasmEdge::winapi::QueryPerformanceFrequency(&Frequency);
      const std::chrono::nanoseconds Result =
          std::chrono::nanoseconds(std::chrono::seconds{1}) /
          static_cast<uint64_t>(Frequency.QuadPart);
      const uint64_t Resolution = static_cast<uint64_t>(Result.count());

      writeDummyMemoryContent(MemInst);
      EXPECT_TRUE(WasiClockResGet.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_CLOCKID_MONOTONIC), UINT32_C(0)},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

      EXPECT_EQ(*MemInst.getPointer<const uint64_t *>(0), Resolution);
    }

    // other clock
    {
      using FiletimeDuration = std::chrono::duration<
          uint64_t, std::ratio_multiply<std::ratio<100, 1>,
                                        std::chrono::nanoseconds::period>>;
      WasmEdge::winapi::ULONG_ MinimumResolution;
      WasmEdge::winapi::ULONG_ MaximumResolution;
      WasmEdge::winapi::ULONG_ CurrentResolution;
      EXPECT_TRUE(WasmEdge::winapi::NT_SUCCESS_(
          WasmEdge::winapi::NtQueryTimerResolution(
              &MinimumResolution, &MaximumResolution, &CurrentResolution)));
      const std::chrono::nanoseconds Result =
          FiletimeDuration{CurrentResolution};
      const uint64_t Resolution = static_cast<uint64_t>(Result.count());
      for (const auto ClockId :
           {__WASI_CLOCKID_REALTIME, __WASI_CLOCKID_PROCESS_CPUTIME_ID,
            __WASI_CLOCKID_THREAD_CPUTIME_ID}) {
        writeDummyMemoryContent(MemInst);
        EXPECT_TRUE(WasiClockResGet.run(
            CallFrame,
            std::initializer_list<WasmEdge::ValVariant>{
                static_cast<uint32_t>(ClockId), UINT32_C(0)},
            Errno));
        EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
        EXPECT_EQ(*MemInst.getPointer<const uint64_t *>(0), Resolution);
      }
    }
#endif

    // invalid clockid
    {
      writeDummyMemoryContent(MemInst);
      EXPECT_TRUE(WasiClockResGet.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{UINT32_C(4), UINT32_C(0)},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_INVAL);
    }

    // invalid pointer
    {
      writeDummyMemoryContent(MemInst);
      EXPECT_TRUE(WasiClockResGet.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_CLOCKID_REALTIME), UINT32_C(65536)},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_FAULT);
    }

    Env.fini();
  }

  // clock_time_get.
  {
    WasmEdge::Host::WASI::Environ Env;
    WasmEdge::Runtime::Instance::ModuleInstance Mod("");
    Mod.addHostMemory(
        "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                      WasmEdge::AST::MemoryType(1)));
    auto *MemInstPtr = Mod.findMemoryExports("memory");
    ASSERT_TRUE(MemInstPtr != nullptr);
    auto &MemInst = *MemInstPtr;
    WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

    WasmEdge::Host::WasiClockTimeGet WasiClockTimeGet(Env);
    std::array<WasmEdge::ValVariant, 1> Errno;

    Env.init({}, "test"s, {}, {});

    // realtime clock
#if !WASMEDGE_OS_WINDOWS
    {
      timespec Timespec;
      int SysErrno = 0;
      if (clock_gettime(CLOCK_REALTIME, &Timespec) != 0) {
        SysErrno = errno;
      }

      writeDummyMemoryContent(MemInst);
      EXPECT_TRUE(WasiClockTimeGet.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_CLOCKID_REALTIME), UINT64_C(0),
              UINT32_C(0)},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), convertErrno(SysErrno));
      if (SysErrno == 0) {
        const uint64_t Time = convertTimespec(Timespec);
        const uint64_t WasiTime =
            WasmEdge::EndianValue(*MemInst.getPointer<const uint64_t *>(0))
                .le();
        EXPECT_NEAR(WasiTime, Time, 1000000);
      }
    }
#else
    {
      WasmEdge::winapi::FILETIME_ SysNow;
#if NTDDI_VERSION >= NTDDI_WIN8
      WasmEdge::winapi::GetSystemTimePreciseAsFileTime(&SysNow);
#else
      WasmEdge::winapi::GetSystemTimeAsFileTime(&SysNow);
#endif

      writeDummyMemoryContent(MemInst);
      EXPECT_TRUE(WasiClockTimeGet.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_CLOCKID_REALTIME), UINT64_C(0),
              UINT32_C(0)},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
      const uint64_t Time = convertFiletime(SysNow);
      EXPECT_NEAR(static_cast<double>(*MemInst.getPointer<const uint64_t *>(0)),
                  static_cast<double>(Time), 1000000.0);
    }
#endif

#if !WASMEDGE_OS_WINDOWS
    // monotonic clock
    {
      timespec Timespec;
      int SysErrno = 0;
      if (clock_gettime(CLOCK_MONOTONIC, &Timespec) != 0) {
        SysErrno = errno;
      }

      writeDummyMemoryContent(MemInst);
      EXPECT_TRUE(WasiClockTimeGet.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_CLOCKID_MONOTONIC), UINT64_C(0),
              UINT32_C(0)},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), convertErrno(SysErrno));
      if (SysErrno == 0) {
        const uint64_t Time = convertTimespec(Timespec);
        const uint64_t WasiTime =
            WasmEdge::EndianValue(*MemInst.getPointer<const uint64_t *>(0))
                .le();
        EXPECT_NEAR(WasiTime, Time, 1000000);
      }
    }
#else
// TODO: implement
#endif

#if !WASMEDGE_OS_WINDOWS
    // process cputime clock
    {
      timespec Timespec;
      int SysErrno = 0;
      if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &Timespec) != 0) {
        SysErrno = errno;
      }

      writeDummyMemoryContent(MemInst);
      EXPECT_TRUE(WasiClockTimeGet.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_CLOCKID_PROCESS_CPUTIME_ID),
              UINT64_C(0), UINT32_C(0)},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), convertErrno(SysErrno));
      if (SysErrno == 0) {
        const uint64_t Time = convertTimespec(Timespec);
        const uint64_t WasiTime =
            WasmEdge::EndianValue(*MemInst.getPointer<const uint64_t *>(0))
                .le();
        EXPECT_NEAR(WasiTime, Time, 1000000);
      }
    }
#else
// TODO: implement
#endif

#if !WASMEDGE_OS_WINDOWS
    // thread cputime clock
    {
      timespec Timespec;
      int SysErrno = 0;
      if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &Timespec) != 0) {
        SysErrno = errno;
      }

      writeDummyMemoryContent(MemInst);
      EXPECT_TRUE(WasiClockTimeGet.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_CLOCKID_THREAD_CPUTIME_ID),
              UINT64_C(0), UINT32_C(0)},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), convertErrno(SysErrno));
      if (SysErrno == 0) {
        const uint64_t Time = convertTimespec(Timespec);
        const uint64_t WasiTime =
            WasmEdge::EndianValue(*MemInst.getPointer<const uint64_t *>(0))
                .le();
        EXPECT_NEAR(WasiTime, Time, 1000000);
      }
    }
#else
// TODO: implement
#endif

    // invalid clockid
    {
      Env.init({}, "test"s, {}, {});
      writeDummyMemoryContent(MemInst);
      EXPECT_TRUE(
          WasiClockTimeGet.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   UINT32_C(4), UINT64_C(0), UINT32_C(0)},
                               Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_INVAL);
    }

    // invalid pointer
    {
      writeDummyMemoryContent(MemInst);
      EXPECT_TRUE(WasiClockTimeGet.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_CLOCKID_REALTIME), UINT64_C(0),
              UINT32_C(65536)},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_FAULT);
    }

    Env.fini();
  }
}

TEST(WasiTest, ProcExit) {
  WasmEdge::Host::WASI::Environ Env;
  WasmEdge::Runtime::Instance::ModuleInstance Mod("");
  Mod.addHostMemory(
      "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                    WasmEdge::AST::MemoryType(1)));
  auto *MemInstPtr = Mod.findMemoryExports("memory");
  ASSERT_TRUE(MemInstPtr != nullptr);
  WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

  WasmEdge::Host::WasiProcExit WasiProcExit(Env);

  Env.init({}, "test"s, {}, {});
  EXPECT_FALSE(WasiProcExit.run(
      CallFrame, std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0)}, {}));
  EXPECT_EQ(Env.getExitCode(), INT32_C(0));
  Env.fini();

  Env.init({}, "test"s, {}, {});
  EXPECT_FALSE(WasiProcExit.run(
      CallFrame, std::initializer_list<WasmEdge::ValVariant>{UINT32_C(1)}, {}));
  EXPECT_EQ(Env.getExitCode(), INT32_C(1));
  Env.fini();
}

TEST(WasiTest, Random) {
  WasmEdge::Host::WASI::Environ Env;
  WasmEdge::Runtime::Instance::ModuleInstance Mod("");
  Mod.addHostMemory(
      "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                    WasmEdge::AST::MemoryType(1)));
  auto *MemInstPtr = Mod.findMemoryExports("memory");
  ASSERT_TRUE(MemInstPtr != nullptr);
  auto &MemInst = *MemInstPtr;
  WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

  WasmEdge::Host::WasiRandomGet WasiRandomGet(Env);
  std::array<WasmEdge::ValVariant, 1> Errno;

  // valid pointer, zero size
  Env.init({}, "test"s, {}, {});
  writeDummyMemoryContent(MemInst);
  EXPECT_TRUE(WasiRandomGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(0)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
  EXPECT_EQ(
      WasmEdge::EndianValue(*MemInst.getPointer<const uint32_t *>(0)).le(),
      UINT32_C(0xa5a5a5a5));
  Env.fini();

  // valid pointer, size 1
  {
    Env.init({}, "test"s, {}, {});
    writeDummyMemoryContent(MemInst);
    EXPECT_TRUE(WasiRandomGet.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(1)},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    EXPECT_TRUE(std::all_of(MemInst.getPointer<const uint8_t *>(1),
                            MemInst.getPointer<const uint8_t *>(4),
                            [](uint8_t x) { return x == UINT8_C(0xa5); }));
    Env.fini();
  }

  // valid pointer, size 8
  {
    Env.init({}, "test"s, {}, {});
    writeDummyMemoryContent(MemInst);
    EXPECT_TRUE(WasiRandomGet.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(8)},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    EXPECT_NE(
        WasmEdge::EndianValue(*MemInst.getPointer<const uint64_t *>(0)).le(),
        UINT64_C(0xa5a5a5a5a5a5a5a5));
    EXPECT_EQ(
        WasmEdge::EndianValue(*MemInst.getPointer<const uint64_t *>(8)).le(),
        UINT64_C(0xa5a5a5a5a5a5a5a5));
    Env.fini();
  }

  // invalid pointer, zero size
  Env.init({}, "test"s, {}, {});
  EXPECT_TRUE(WasiRandomGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(65536), UINT32_C(0)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
  Env.fini();

  // invalid pointer, non zero size
  Env.init({}, "test"s, {}, {});
  EXPECT_TRUE(WasiRandomGet.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{UINT32_C(65536), UINT32_C(1)},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_FAULT);
  Env.fini();
}

TEST(WasiTest, Preopen) {
  // Test preopened directories.
  //
  //   1.  Read only preopen reduces child rights.
  //   2.  Read write preopen keeps child rights.
  //   3.  Double colon separator.
  //   4.  Keeps dot prefixed guest name.
  //   5.  Rejects unknown mode.

  // Read only preopen reduces child rights.
  {
    namespace fs = std::filesystem;

    const auto Root = fs::path(
        "wasmedge-wasi-readonly-" +
        std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    struct RootCleanup {
      fs::path Path;
      ~RootCleanup() {
        std::error_code Error;
        fs::remove_all(Path, Error);
      }
    } Cleanup{Root};
    std::error_code Error;
    fs::remove_all(Root, Error);
    Error.clear();
    ASSERT_TRUE(fs::create_directories(Root / "sub" / "empty", Error));
    ASSERT_FALSE(Error);
    {
      std::ofstream Data(Root / "sub" / "data.txt", std::ios::binary);
      ASSERT_TRUE(Data);
      Data << "read-only data";
    }
    {
      std::ofstream Unlink(Root / "sub" / "unlink.txt", std::ios::binary);
      ASSERT_TRUE(Unlink);
      Unlink << "keep this file";
    }
    const auto DataWriteTime =
        fs::last_write_time(Root / "sub" / "data.txt", Error);
    ASSERT_FALSE(Error);

    WasmEdge::Host::WASI::Environ Env;
    Env.init({"/:" + Root.string() + ":readonly"}, "test"s, {}, {});

    // The filesystem of the guest grants reading, but not writing.
    EXPECT_TRUE(Env.open("sub/data.txt", static_cast<__wasi_oflags_t>(0),
                         __WASI_RIGHTS_FD_READ,
                         static_cast<__wasi_fdflags_t>(0)));
    auto Write =
        Env.open("sub/data.txt", static_cast<__wasi_oflags_t>(0),
                 __WASI_RIGHTS_FD_WRITE, static_cast<__wasi_fdflags_t>(0));
    ASSERT_FALSE(Write);
    EXPECT_EQ(Write.error(), __WASI_ERRNO_NOTCAPABLE);

    constexpr __wasi_fd_t RootFd = 3;
    constexpr __wasi_rights_t CompatibleRequestedRights =
        __WASI_RIGHTS_FD_DATASYNC | __WASI_RIGHTS_FD_READ |
        __WASI_RIGHTS_FD_SEEK | __WASI_RIGHTS_FD_FDSTAT_SET_FLAGS |
        __WASI_RIGHTS_FD_SYNC | __WASI_RIGHTS_FD_TELL |
        __WASI_RIGHTS_FD_ADVISE | __WASI_RIGHTS_PATH_CREATE_DIRECTORY |
        __WASI_RIGHTS_PATH_CREATE_FILE | __WASI_RIGHTS_PATH_LINK_SOURCE |
        __WASI_RIGHTS_PATH_LINK_TARGET | __WASI_RIGHTS_PATH_OPEN |
        __WASI_RIGHTS_FD_READDIR | __WASI_RIGHTS_PATH_READLINK |
        __WASI_RIGHTS_PATH_RENAME_SOURCE | __WASI_RIGHTS_PATH_RENAME_TARGET |
        __WASI_RIGHTS_PATH_FILESTAT_GET | __WASI_RIGHTS_FD_FILESTAT_GET |
        __WASI_RIGHTS_FD_FILESTAT_SET_TIMES | __WASI_RIGHTS_PATH_SYMLINK |
        __WASI_RIGHTS_PATH_REMOVE_DIRECTORY | __WASI_RIGHTS_PATH_UNLINK_FILE |
        __WASI_RIGHTS_POLL_FD_READWRITE;
    constexpr __wasi_rights_t MutationRights =
        __WASI_RIGHTS_FD_WRITE | __WASI_RIGHTS_FD_ALLOCATE |
        __WASI_RIGHTS_FD_FILESTAT_SET_SIZE |
        __WASI_RIGHTS_FD_FILESTAT_SET_TIMES |
        __WASI_RIGHTS_PATH_CREATE_DIRECTORY | __WASI_RIGHTS_PATH_CREATE_FILE |
        __WASI_RIGHTS_PATH_LINK_SOURCE | __WASI_RIGHTS_PATH_LINK_TARGET |
        __WASI_RIGHTS_PATH_RENAME_SOURCE | __WASI_RIGHTS_PATH_RENAME_TARGET |
        __WASI_RIGHTS_PATH_FILESTAT_SET_SIZE |
        __WASI_RIGHTS_PATH_FILESTAT_SET_TIMES | __WASI_RIGHTS_PATH_SYMLINK |
        __WASI_RIGHTS_PATH_REMOVE_DIRECTORY | __WASI_RIGHTS_PATH_UNLINK_FILE;
    constexpr __wasi_rights_t CompatibleDirectoryBaseRights =
        __WASI_RIGHTS_PATH_CREATE_DIRECTORY | __WASI_RIGHTS_PATH_CREATE_FILE |
        __WASI_RIGHTS_PATH_LINK_SOURCE | __WASI_RIGHTS_PATH_LINK_TARGET |
        __WASI_RIGHTS_PATH_OPEN | __WASI_RIGHTS_FD_READDIR |
        __WASI_RIGHTS_PATH_READLINK | __WASI_RIGHTS_PATH_RENAME_SOURCE |
        __WASI_RIGHTS_PATH_RENAME_TARGET | __WASI_RIGHTS_PATH_FILESTAT_GET |
        __WASI_RIGHTS_FD_FILESTAT_GET | __WASI_RIGHTS_FD_FILESTAT_SET_TIMES |
        __WASI_RIGHTS_PATH_SYMLINK | __WASI_RIGHTS_PATH_REMOVE_DIRECTORY |
        __WASI_RIGHTS_PATH_UNLINK_FILE;
    constexpr __wasi_rights_t RequestedRights =
        CompatibleRequestedRights | __WASI_RIGHTS_FD_WRITE |
        __WASI_RIGHTS_FD_ALLOCATE | __WASI_RIGHTS_FD_FILESTAT_SET_SIZE |
        __WASI_RIGHTS_PATH_FILESTAT_SET_SIZE |
        __WASI_RIGHTS_PATH_FILESTAT_SET_TIMES;
    constexpr __wasi_rights_t DirectoryBaseRights =
        CompatibleDirectoryBaseRights | __WASI_RIGHTS_PATH_FILESTAT_SET_SIZE |
        __WASI_RIGHTS_PATH_FILESTAT_SET_TIMES;

    auto BroadDirResult =
        Env.pathOpen(RootFd, "sub", static_cast<__wasi_lookupflags_t>(0),
                     __WASI_OFLAGS_DIRECTORY, DirectoryBaseRights,
                     RequestedRights, static_cast<__wasi_fdflags_t>(0));
    EXPECT_TRUE(BroadDirResult);

    auto DirResult = Env.pathOpen(
        RootFd, "sub", static_cast<__wasi_lookupflags_t>(0),
        __WASI_OFLAGS_DIRECTORY, CompatibleDirectoryBaseRights,
        CompatibleRequestedRights, static_cast<__wasi_fdflags_t>(0));
    ASSERT_TRUE(DirResult);
    const auto DirFd = *DirResult;

    __wasi_fdstat_t DirStat{};
    ASSERT_TRUE(Env.fdFdstatGet(DirFd, DirStat));
    const auto DirBase = WasmEdge::EndianValue(DirStat.fs_rights_base).le();
    const auto DirInheriting =
        WasmEdge::EndianValue(DirStat.fs_rights_inheriting).le();
    EXPECT_EQ(DirBase & MutationRights, UINT64_C(0));
    EXPECT_EQ(DirInheriting & MutationRights, UINT64_C(0));

    std::array<uint8_t, 1024> DirectoryBuffer{};
    __wasi_size_t DirectorySize = 0;
    ASSERT_TRUE(Env.fdReaddir(DirFd, DirectoryBuffer, 0, DirectorySize));
    EXPECT_GT(DirectorySize, UINT32_C(0));

    auto FileResult = Env.pathOpen(
        DirFd, "data.txt", static_cast<__wasi_lookupflags_t>(0),
        static_cast<__wasi_oflags_t>(0), CompatibleRequestedRights,
        CompatibleRequestedRights, static_cast<__wasi_fdflags_t>(0));
    ASSERT_TRUE(FileResult);
    const auto FileFd = *FileResult;

    __wasi_fdstat_t FileStat{};
    ASSERT_TRUE(Env.fdFdstatGet(FileFd, FileStat));
    const auto FileBase = WasmEdge::EndianValue(FileStat.fs_rights_base).le();
    const auto FileInheriting =
        WasmEdge::EndianValue(FileStat.fs_rights_inheriting).le();
    EXPECT_EQ(FileBase & MutationRights, UINT64_C(0));
    EXPECT_EQ(FileInheriting & MutationRights, UINT64_C(0));

    std::array<uint8_t, 32> ReadBuffer{};
    std::array<WasmEdge::Span<uint8_t>, 1> ReadIOVs = {ReadBuffer};
    __wasi_size_t NRead = 0;
    ASSERT_TRUE(Env.fdRead(FileFd, ReadIOVs, NRead));
    EXPECT_EQ(std::string(ReadBuffer.begin(), ReadBuffer.begin() + NRead),
              "read-only data");

    const auto ExpectNotCapable = [](std::string_view Operation,
                                     const auto &Result) {
      SCOPED_TRACE(Operation);
      EXPECT_FALSE(Result);
      if (!Result) {
        EXPECT_EQ(Result.error(), __WASI_ERRNO_NOTCAPABLE);
      }
    };
    const std::array<uint8_t, 7> Replacement = {'c', 'h', 'a', 'n',
                                                'g', 'e', 'd'};
    std::array<WasmEdge::Span<const uint8_t>, 1> WriteIOVs = {Replacement};
    __wasi_size_t NWritten = 0;
    ExpectNotCapable(
        "fdFilestatSetTimes",
        Env.fdFilestatSetTimes(FileFd, 0, 0, __WASI_FSTFLAGS_MTIM));

    ExpectNotCapable(
        "pathOpen append",
        Env.pathOpen(DirFd, "data.txt", static_cast<__wasi_lookupflags_t>(0),
                     static_cast<__wasi_oflags_t>(0), __WASI_RIGHTS_FD_READ,
                     static_cast<__wasi_rights_t>(0), __WASI_FDFLAGS_APPEND));
    for (const auto &[Name, Flag] :
         std::array<std::pair<std::string_view, __wasi_fdflags_t>, 3>{
             {{"pathOpen dsync", __WASI_FDFLAGS_DSYNC},
              {"pathOpen rsync", __WASI_FDFLAGS_RSYNC},
              {"pathOpen sync", __WASI_FDFLAGS_SYNC}}}) {
      SCOPED_TRACE(Name);
      auto SyncResult =
          Env.pathOpen(DirFd, "data.txt", static_cast<__wasi_lookupflags_t>(0),
                       static_cast<__wasi_oflags_t>(0), __WASI_RIGHTS_FD_READ,
                       static_cast<__wasi_rights_t>(0), Flag);
      ASSERT_TRUE(SyncResult);
      __wasi_fdstat_t SyncStat{};
      ASSERT_TRUE(Env.fdFdstatGet(*SyncResult, SyncStat));
      EXPECT_EQ(WasmEdge::EndianValue(SyncStat.fs_rights_base).le(),
                __WASI_RIGHTS_FD_READ);
      EXPECT_TRUE(Env.fdClose(*SyncResult));
    }

    auto ImpliedDirResult =
        Env.pathOpen(RootFd, "sub", static_cast<__wasi_lookupflags_t>(0),
                     __WASI_OFLAGS_DIRECTORY,
                     __WASI_RIGHTS_PATH_OPEN | __WASI_RIGHTS_FD_READDIR,
                     __WASI_RIGHTS_FD_SEEK | __WASI_RIGHTS_FD_SYNC,
                     static_cast<__wasi_fdflags_t>(0));
    ASSERT_TRUE(ImpliedDirResult);
    auto ImpliedFileResult = Env.pathOpen(
        *ImpliedDirResult, "data.txt", static_cast<__wasi_lookupflags_t>(0),
        static_cast<__wasi_oflags_t>(0),
        __WASI_RIGHTS_FD_TELL | __WASI_RIGHTS_FD_DATASYNC,
        static_cast<__wasi_rights_t>(0), static_cast<__wasi_fdflags_t>(0));
    ASSERT_TRUE(ImpliedFileResult);
    __wasi_fdstat_t ImpliedFileStat{};
    ASSERT_TRUE(Env.fdFdstatGet(*ImpliedFileResult, ImpliedFileStat));
    EXPECT_EQ(WasmEdge::EndianValue(ImpliedFileStat.fs_rights_base).le(),
              __WASI_RIGHTS_FD_TELL | __WASI_RIGHTS_FD_DATASYNC);

    if (BroadDirResult) {
      const auto BroadDirFd = *BroadDirResult;
      __wasi_fdstat_t BroadDirStat{};
      ASSERT_TRUE(Env.fdFdstatGet(BroadDirFd, BroadDirStat));
      EXPECT_EQ(WasmEdge::EndianValue(BroadDirStat.fs_rights_base).le() &
                    MutationRights,
                UINT64_C(0));
      EXPECT_EQ(WasmEdge::EndianValue(BroadDirStat.fs_rights_inheriting).le() &
                    MutationRights,
                UINT64_C(0));
      auto BroadFileResult = Env.pathOpen(
          BroadDirFd, "data.txt", static_cast<__wasi_lookupflags_t>(0),
          static_cast<__wasi_oflags_t>(0), RequestedRights, RequestedRights,
          static_cast<__wasi_fdflags_t>(0));
      ASSERT_TRUE(BroadFileResult);
      const auto BroadFileFd = *BroadFileResult;
      __wasi_fdstat_t BroadFileStat{};
      ASSERT_TRUE(Env.fdFdstatGet(BroadFileFd, BroadFileStat));
      EXPECT_EQ(WasmEdge::EndianValue(BroadFileStat.fs_rights_base).le() &
                    MutationRights,
                UINT64_C(0));
      EXPECT_EQ(WasmEdge::EndianValue(BroadFileStat.fs_rights_inheriting).le() &
                    MutationRights,
                UINT64_C(0));
      ExpectNotCapable("fdWrite",
                       Env.fdWrite(BroadFileFd, WriteIOVs, NWritten));
      ExpectNotCapable("fdAllocate", Env.fdAllocate(BroadFileFd, 0, 64));
      ExpectNotCapable("fdFilestatSetSize",
                       Env.fdFilestatSetSize(BroadFileFd, 1));
    }

    auto CreateResult = Env.pathOpen(
        DirFd, "created.txt", static_cast<__wasi_lookupflags_t>(0),
        __WASI_OFLAGS_CREAT, __WASI_RIGHTS_FD_READ,
        static_cast<__wasi_rights_t>(0), static_cast<__wasi_fdflags_t>(0));
    ExpectNotCapable("pathOpen create", CreateResult);
    if (CreateResult) {
      EXPECT_TRUE(Env.fdClose(*CreateResult));
    }
    auto TruncateResult = Env.pathOpen(
        DirFd, "data.txt", static_cast<__wasi_lookupflags_t>(0),
        __WASI_OFLAGS_TRUNC, __WASI_RIGHTS_FD_READ,
        static_cast<__wasi_rights_t>(0), static_cast<__wasi_fdflags_t>(0));
    ExpectNotCapable("pathOpen truncate", TruncateResult);
    if (TruncateResult) {
      EXPECT_TRUE(Env.fdClose(*TruncateResult));
    }
    ExpectNotCapable("pathCreateDirectory",
                     Env.pathCreateDirectory(DirFd, "created-dir"));
    ExpectNotCapable(
        "pathFilestatSetTimes",
        Env.pathFilestatSetTimes(DirFd, "data.txt",
                                 static_cast<__wasi_lookupflags_t>(0), 0, 0,
                                 __WASI_FSTFLAGS_MTIM));
    Error.clear();
    const auto DataWriteTimeAfter =
        fs::last_write_time(Root / "sub" / "data.txt", Error);
    EXPECT_FALSE(Error);
    if (!Error) {
      EXPECT_EQ(DataWriteTimeAfter, DataWriteTime);
    }
    ExpectNotCapable("pathLink",
                     Env.pathLink(DirFd, "data.txt", DirFd, "linked.txt",
                                  static_cast<__wasi_lookupflags_t>(0)));
    ExpectNotCapable("pathSymlink",
                     Env.pathSymlink("data.txt", DirFd, "symlink.txt"));
    ExpectNotCapable("pathRename",
                     Env.pathRename(DirFd, "data.txt", DirFd, "renamed.txt"));
    ExpectNotCapable("pathUnlinkFile", Env.pathUnlinkFile(DirFd, "unlink.txt"));
    ExpectNotCapable("pathRemoveDirectory",
                     Env.pathRemoveDirectory(DirFd, "empty"));

    EXPECT_TRUE(fs::is_directory(Root / "sub" / "empty"));
    EXPECT_TRUE(fs::is_regular_file(Root / "sub" / "data.txt"));
    EXPECT_TRUE(fs::is_regular_file(Root / "sub" / "unlink.txt"));
    EXPECT_FALSE(fs::exists(Root / "sub" / "created.txt"));
    EXPECT_FALSE(fs::exists(Root / "sub" / "created-dir"));
    EXPECT_FALSE(fs::exists(Root / "sub" / "renamed.txt"));
    EXPECT_FALSE(fs::exists(Root / "sub" / "linked.txt"));
    EXPECT_FALSE(fs::exists(Root / "sub" / "symlink.txt"));
    {
      std::ifstream Data(Root / "sub" / "data.txt", std::ios::binary);
      const std::string Content((std::istreambuf_iterator<char>(Data)),
                                std::istreambuf_iterator<char>());
      EXPECT_EQ(Content, "read-only data");
    }

    Env.fini();
  }

  // Read write preopen keeps child rights.
  {
    namespace fs = std::filesystem;

    const auto Root = fs::path(
        "wasmedge-wasi-readwrite-" +
        std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    struct RootCleanup {
      fs::path Path;
      ~RootCleanup() {
        std::error_code Error;
        fs::remove_all(Path, Error);
      }
    } Cleanup{Root};
    std::error_code Error;
    fs::remove_all(Root, Error);
    Error.clear();
    ASSERT_TRUE(fs::create_directories(Root / "sub", Error));
    ASSERT_FALSE(Error);
    {
      std::ofstream Data(Root / "sub" / "data.txt", std::ios::binary);
      ASSERT_TRUE(Data);
      Data << "read-write data";
    }

    WasmEdge::Host::WASI::Environ Env;
    struct EnvCleanup {
      WasmEdge::Host::WASI::Environ &Env;
      ~EnvCleanup() { Env.fini(); }
    } EnvGuard{Env};
    Env.init({"/:" + Root.string()}, "test"s, {}, {});

    // The filesystem of the guest grants writing.
    EXPECT_TRUE(Env.open("sub/data.txt", static_cast<__wasi_oflags_t>(0),
                         __WASI_RIGHTS_FD_WRITE,
                         static_cast<__wasi_fdflags_t>(0)));

    constexpr __wasi_fd_t RootFd = 3;
    constexpr __wasi_rights_t RequestedRights =
        __WASI_RIGHTS_PATH_OPEN | __WASI_RIGHTS_FD_READDIR |
        __WASI_RIGHTS_PATH_CREATE_DIRECTORY |
        __WASI_RIGHTS_PATH_REMOVE_DIRECTORY;
    auto DirResult =
        Env.pathOpen(RootFd, "sub", static_cast<__wasi_lookupflags_t>(0),
                     __WASI_OFLAGS_DIRECTORY, RequestedRights, RequestedRights,
                     static_cast<__wasi_fdflags_t>(0));
    ASSERT_TRUE(DirResult);
    const auto DirFd = *DirResult;

    __wasi_fdstat_t DirStat{};
    ASSERT_TRUE(Env.fdFdstatGet(DirFd, DirStat));
    const auto DirBase = WasmEdge::EndianValue(DirStat.fs_rights_base).le();
    const auto DirInheriting =
        WasmEdge::EndianValue(DirStat.fs_rights_inheriting).le();
    EXPECT_EQ(DirBase & RequestedRights, RequestedRights);
    EXPECT_EQ(DirInheriting & RequestedRights, RequestedRights);

    for (const auto &[Name, Flag] :
         std::array<std::pair<std::string_view, __wasi_fdflags_t>, 4>{
             {{"pathOpen append", __WASI_FDFLAGS_APPEND},
              {"pathOpen dsync", __WASI_FDFLAGS_DSYNC},
              {"pathOpen rsync", __WASI_FDFLAGS_RSYNC},
              {"pathOpen sync", __WASI_FDFLAGS_SYNC}}}) {
      SCOPED_TRACE(Name);
      auto FlagResult = Env.pathOpen(
          RootFd, "sub/data.txt", static_cast<__wasi_lookupflags_t>(0),
          static_cast<__wasi_oflags_t>(0), __WASI_RIGHTS_FD_READ,
          static_cast<__wasi_rights_t>(0), Flag);
      ASSERT_TRUE(FlagResult);
      __wasi_fdstat_t FlagStat{};
      ASSERT_TRUE(Env.fdFdstatGet(*FlagResult, FlagStat));
      EXPECT_EQ(WasmEdge::EndianValue(FlagStat.fs_rights_base).le(),
                __WASI_RIGHTS_FD_READ);
      EXPECT_TRUE(Env.fdClose(*FlagResult));
    }

    ASSERT_TRUE(Env.pathCreateDirectory(DirFd, "created-dir"));
    EXPECT_TRUE(fs::is_directory(Root / "sub" / "created-dir"));
    ASSERT_TRUE(Env.pathRemoveDirectory(DirFd, "created-dir"));
    EXPECT_FALSE(fs::exists(Root / "sub" / "created-dir"));
  }

  // Double colon separator.
  {
    namespace fs = std::filesystem;

    const auto Root = fs::absolute(fs::path(
        "wasmedge-wasi-separator-" +
        std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count())));
    struct RootCleanup {
      fs::path Path;
      ~RootCleanup() {
        std::error_code Error;
        fs::remove_all(Path, Error);
      }
    } Cleanup{Root};
    std::error_code Error;
    ASSERT_TRUE(fs::create_directories(Root, Error));
    ASSERT_FALSE(Error);
    {
      std::ofstream Data(Root / "data.txt", std::ios::binary);
      ASSERT_TRUE(Data);
      Data << "data";
    }

    WasmEdge::Host::WASI::Environ Env;
    const auto NoFlags = static_cast<__wasi_oflags_t>(0);
    const auto NoFdFlags = static_cast<__wasi_fdflags_t>(0);

    {
      Env.init({"/::" + Root.string()}, "test"s, {}, {});
      EXPECT_TRUE(
          Env.open("data.txt", NoFlags, __WASI_RIGHTS_FD_WRITE, NoFdFlags));
      Env.fini();
    }

    // The filesystem of the guest grants reading, but not writing.
    {
      Env.init({"/::" + Root.string() + "::readonly"}, "test"s, {}, {});
      EXPECT_TRUE(
          Env.open("data.txt", NoFlags, __WASI_RIGHTS_FD_READ, NoFdFlags));
      auto Write =
          Env.open("data.txt", NoFlags, __WASI_RIGHTS_FD_WRITE, NoFdFlags);
      ASSERT_FALSE(Write);
      EXPECT_EQ(Write.error(), __WASI_ERRNO_NOTCAPABLE);
      Env.fini();
    }

    {
      ASSERT_TRUE(Env.initWithFds({"/::" + Root.string() + "::readonly"},
                                  "test"s, {}, {}, 1, 1, 2));
      EXPECT_TRUE(
          Env.open("data.txt", NoFlags, __WASI_RIGHTS_FD_READ, NoFdFlags));
      auto Write =
          Env.open("data.txt", NoFlags, __WASI_RIGHTS_FD_WRITE, NoFdFlags);
      ASSERT_FALSE(Write);
      EXPECT_EQ(Write.error(), __WASI_ERRNO_NOTCAPABLE);
      Env.fini();
    }

#if !WASMEDGE_OS_WINDOWS
    {
      ASSERT_TRUE(fs::create_directory(Root / "c:d", Error));
      ASSERT_FALSE(Error);
      {
        std::ofstream Data(Root / "c:d" / "inner.txt", std::ios::binary);
        ASSERT_TRUE(Data);
        Data << "data";
      }
      Env.init({"a:b::" + (Root / "c:d").string()}, "test"s, {}, {});
      EXPECT_TRUE(
          Env.open("a:b/inner.txt", NoFlags, __WASI_RIGHTS_FD_READ, NoFdFlags));
      __wasi_prestat_t PreStat{};
      ASSERT_TRUE(Env.fdPrestatGet(3, PreStat));
      std::array<uint8_t, 3> GuestName{};
      ASSERT_EQ(WasmEdge::EndianValue(PreStat.u.dir.pr_name_len).le(),
                GuestName.size());
      ASSERT_TRUE(Env.fdPrestatDirName(3, GuestName));
      EXPECT_EQ(
          std::string_view(reinterpret_cast<const char *>(GuestName.data()),
                           GuestName.size()),
          "a:b"sv);
      Env.fini();
    }
#endif
  }

  // Keeps dot prefixed guest name.
  {
    namespace fs = std::filesystem;

    const auto Root = fs::path(
        "wasmedge-wasi-dot-name-" +
        std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    struct RootCleanup {
      fs::path Path;
      ~RootCleanup() {
        std::error_code Error;
        fs::remove_all(Path, Error);
      }
    } Cleanup{Root};
    std::error_code Error;
    ASSERT_TRUE(fs::create_directories(Root, Error));
    ASSERT_FALSE(Error);
    {
      std::ofstream Data(Root / "data.txt", std::ios::binary);
      ASSERT_TRUE(Data);
      Data << "data";
    }

    WasmEdge::Host::WASI::Environ Env;
    const auto NoFlags = static_cast<__wasi_oflags_t>(0);
    const auto NoFdFlags = static_cast<__wasi_fdflags_t>(0);
    auto GuestName = [&Env]() {
      __wasi_prestat_t PreStat{};
      EXPECT_TRUE(Env.fdPrestatGet(3, PreStat));
      std::vector<uint8_t> Name(
          WasmEdge::EndianValue(PreStat.u.dir.pr_name_len).le());
      EXPECT_TRUE(Env.fdPrestatDirName(3, Name));
      return std::string(Name.begin(), Name.end());
    };

    // A component which begins with a dot is part of the guest name.
    {
      Env.init({"/root/.cache:" + Root.string()}, "test"s, {}, {});
      EXPECT_EQ(GuestName(), "root/.cache"sv);
      EXPECT_TRUE(Env.open("/root/.cache/data.txt", NoFlags,
                           __WASI_RIGHTS_FD_READ, NoFdFlags));
      auto NoPreopen =
          Env.open("/root/data.txt", NoFlags, __WASI_RIGHTS_FD_READ, NoFdFlags);
      ASSERT_FALSE(NoPreopen);
      EXPECT_EQ(NoPreopen.error(), __WASI_ERRNO_NOTCAPABLE);
      Env.fini();
    }

    // A "." component is still dropped.
    {
      Env.init({"/root/./cache:" + Root.string()}, "test"s, {}, {});
      EXPECT_EQ(GuestName(), "root/cache"sv);
      Env.fini();
    }
  }

  // Rejects unknown mode.
  {
    namespace fs = std::filesystem;

    const auto Root = fs::path(
        "wasmedge-wasi-mode-" +
        std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    struct RootCleanup {
      fs::path Path;
      ~RootCleanup() {
        std::error_code Error;
        fs::remove_all(Path, Error);
      }
    } Cleanup{Root};
    std::error_code Error;
    ASSERT_TRUE(fs::create_directories(Root / "a", Error));
    ASSERT_FALSE(Error);

    WasmEdge::Host::WASI::Environ Env;
    __wasi_fdstat_t Stat{};

    {
      Env.init({"/:" + Root.string() + ":ro"}, "test"s, {}, {});
      auto Res = Env.fdFdstatGet(3, Stat);
      ASSERT_FALSE(Res);
      EXPECT_EQ(Res.error(), __WASI_ERRNO_BADF);
      Env.fini();
    }

    {
      Env.init({"/:" + (Root / "a").string() + ":b"}, "test"s, {}, {});
      auto Res = Env.fdFdstatGet(3, Stat);
      ASSERT_FALSE(Res);
      EXPECT_EQ(Res.error(), __WASI_ERRNO_BADF);
      Env.fini();
    }

    {
      Env.init({"/::" + Root.string() + "::ro"}, "test"s, {}, {});
      auto Res = Env.fdFdstatGet(3, Stat);
      ASSERT_FALSE(Res);
      EXPECT_EQ(Res.error(), __WASI_ERRNO_BADF);
      Env.fini();
    }

    {
      ASSERT_TRUE(Env.initWithFds({"/:" + Root.string() + ":ro"}, "test"s, {},
                                  {}, 1, 1, 2));
      auto Res = Env.fdFdstatGet(3, Stat);
      ASSERT_FALSE(Res);
      EXPECT_EQ(Res.error(), __WASI_ERRNO_BADF);
      Env.fini();
    }
  }
}

TEST(WasiTest, FileSystemOfGuest) {
  namespace fs = std::filesystem;

  const auto Root = fs::path(
      "wasmedge-wasi-filesystem-" +
      std::to_string(
          std::chrono::steady_clock::now().time_since_epoch().count()));
  struct RootCleanup {
    fs::path Path;
    ~RootCleanup() {
      std::error_code Error;
      fs::remove_all(Path, Error);
    }
  } Cleanup{Root};
  std::error_code Error;
  ASSERT_TRUE(fs::create_directories(Root / "root" / "logs", Error));
  ASSERT_TRUE(fs::create_directories(Root / "logs", Error));

  WasmEdge::Host::WASI::Environ Env;
  Env.init(
      {"/:" + (Root / "root").string(), "/logs:" + (Root / "logs").string()},
      "test"s, {}, {});
  const WasmEdge::Host::FileSystem &FS = Env;
  const auto NoFlags = static_cast<__wasi_oflags_t>(0);
  const auto NoFdFlags = static_cast<__wasi_fdflags_t>(0);

  // The preopened directory with the longest guest name takes the path, and
  // the leading "/" and "./" of the path are not significant.
  auto File = FS.open("/logs/a.txt", __WASI_OFLAGS_CREAT,
                      __WASI_RIGHTS_FD_WRITE, NoFdFlags);
  ASSERT_TRUE(File);
  const std::string_view Content = "hello"sv;
  const WasmEdge::Span<const uint8_t> ContentBytes(
      reinterpret_cast<const uint8_t *>(Content.data()), Content.size());
  ASSERT_TRUE((*File)->write(ContentBytes));
  File->reset();
  EXPECT_EQ(fs::file_size(Root / "logs" / "a.txt", Error), Content.size());
  EXPECT_FALSE(fs::exists(Root / "root" / "logs" / "a.txt"));
  File = FS.open("./b.txt", __WASI_OFLAGS_CREAT, __WASI_RIGHTS_FD_WRITE,
                 NoFdFlags);
  ASSERT_TRUE(File);
  File->reset();
  EXPECT_TRUE(fs::exists(Root / "root" / "b.txt"));

  // The file is read back with seeking, which the directory grants on top. A
  // read ends at the end of the file, and the file has the rights asked for.
  File = FS.open("logs/a.txt", NoFlags, __WASI_RIGHTS_FD_READ, NoFdFlags);
  ASSERT_TRUE(File);
  auto Pos = (*File)->seek(1, __WASI_WHENCE_SET);
  ASSERT_TRUE(Pos);
  EXPECT_EQ(*Pos, 1U);
  std::array<uint8_t, 8> Buffer{};
  auto Read = (*File)->read(Buffer);
  ASSERT_TRUE(Read);
  EXPECT_EQ(*Read, 4U);
  EXPECT_EQ(std::string_view(reinterpret_cast<const char *>(Buffer.data()), 4),
            "ello"sv);
  auto Tell = (*File)->tell();
  ASSERT_TRUE(Tell);
  EXPECT_EQ(*Tell, 5U);
  Read = (*File)->read(Buffer);
  ASSERT_TRUE(Read);
  EXPECT_EQ(*Read, 0U);
  auto ReadOnly = (*File)->write(ContentBytes);
  ASSERT_FALSE(ReadOnly);
  EXPECT_EQ(ReadOnly.error(), __WASI_ERRNO_NOTCAPABLE);
  File->reset();
  auto Absent =
      FS.open("/logs/absent.txt", NoFlags, __WASI_RIGHTS_FD_READ, NoFdFlags);
  ASSERT_FALSE(Absent);
  EXPECT_EQ(Absent.error(), __WASI_ERRNO_NOENT);

  // Binary data is written whole, and read back until the buffer is full.
  std::vector<uint8_t> Data(200000);
  for (std::size_t I = 0; I < Data.size(); ++I) {
    Data[I] = static_cast<uint8_t>(I * 31U);
  }
  File = FS.open("/data.bin", __WASI_OFLAGS_CREAT | __WASI_OFLAGS_TRUNC,
                 __WASI_RIGHTS_FD_READ | __WASI_RIGHTS_FD_WRITE, NoFdFlags);
  ASSERT_TRUE(File);
  ASSERT_TRUE((*File)->write(Data));
  ASSERT_TRUE((*File)->seek(0, __WASI_WHENCE_SET));
  std::vector<uint8_t> DataRead(Data.size());
  Read = (*File)->read(DataRead);
  ASSERT_TRUE(Read);
  EXPECT_EQ(*Read, Data.size());
  EXPECT_EQ(DataRead, Data);
  File->reset();

  EXPECT_TRUE(FS.createDirectory("/logs/sub"));
  EXPECT_TRUE(fs::is_directory(Root / "logs" / "sub"));

  // The path of a preopened directory itself is the existing directory.
  auto Preopen = FS.createDirectory("/");
  ASSERT_FALSE(Preopen);
  EXPECT_EQ(Preopen.error(), __WASI_ERRNO_EXIST);
  auto DirFile = FS.open("logs/", NoFlags, __WASI_RIGHTS_FD_READ, NoFdFlags);
  ASSERT_FALSE(DirFile);
  EXPECT_EQ(DirFile.error(), __WASI_ERRNO_ISDIR);

  // A path leaving the preopened directories is denied.
  auto Escape = FS.open("/logs/../a.txt", __WASI_OFLAGS_CREAT,
                        __WASI_RIGHTS_FD_WRITE, NoFdFlags);
  ASSERT_FALSE(Escape);
  EXPECT_EQ(Escape.error(), __WASI_ERRNO_PERM);

#if !WASMEDGE_OS_WINDOWS
  // The file is not in the file descriptor table of the guest: releasing it
  // closes the descriptor of the host.
  File = FS.open("logs/a.txt", NoFlags, __WASI_RIGHTS_FD_READ, NoFdFlags);
  ASSERT_TRUE(File);
  auto Handle = (*File)->getNativeHandle();
  ASSERT_TRUE(Handle);
  EXPECT_NE(::fcntl(static_cast<int>(*Handle), F_GETFD), -1);
  File->reset();
  EXPECT_EQ(::fcntl(static_cast<int>(*Handle), F_GETFD), -1);

  // Creating exclusively fails on a dangling symbolic link, as open() does.
  fs::create_symlink("missing.txt", Root / "logs" / "dangling.txt", Error);
  ASSERT_FALSE(Error);
  auto Exclusive =
      FS.open("/logs/dangling.txt", __WASI_OFLAGS_CREAT | __WASI_OFLAGS_EXCL,
              __WASI_RIGHTS_FD_WRITE, NoFdFlags);
  ASSERT_FALSE(Exclusive);
  EXPECT_EQ(Exclusive.error(), __WASI_ERRNO_EXIST);
  EXPECT_FALSE(fs::exists(Root / "logs" / "missing.txt"));
#endif

  // Without a preopened directory containing the path, nothing is opened.
  WasmEdge::Host::WASI::Environ LogsEnv;
  LogsEnv.init({"/logs:" + (Root / "logs").string()}, "test"s, {}, {});
  auto NoPreopen =
      static_cast<const WasmEdge::Host::FileSystem &>(LogsEnv).open(
          "other/c.txt", __WASI_OFLAGS_CREAT, __WASI_RIGHTS_FD_WRITE,
          NoFdFlags);
  ASSERT_FALSE(NoPreopen);
  EXPECT_EQ(NoPreopen.error(), __WASI_ERRNO_NOTCAPABLE);
  EXPECT_FALSE(fs::exists(Root / "logs" / "other"));

  // Among the preopened directories of equal names, the last one takes the
  // path, as in the WASI libc.
  WasmEdge::Host::WASI::Environ TieEnv;
  TieEnv.init(
      {".:" + (Root / "root").string(), "/:" + (Root / "logs").string()},
      "test"s, {}, {});
  auto Tie = static_cast<const WasmEdge::Host::FileSystem &>(TieEnv).open(
      "tie.txt", __WASI_OFLAGS_CREAT, __WASI_RIGHTS_FD_WRITE, NoFdFlags);
  ASSERT_TRUE(Tie);
  Tie->reset();
  EXPECT_TRUE(fs::exists(Root / "logs" / "tie.txt"));
  EXPECT_FALSE(fs::exists(Root / "root" / "tie.txt"));
  Env.fini();
  LogsEnv.fini();
  TieEnv.fini();
}

TEST(WasiTest, InitialDescriptors) {
  // Test the initial descriptors of an environment.
  //
  //   1.  They keep what the environment started with.
  //   2.  After initWithFds.
  //   3.  They stay when initWithFds fails.
  //   4.  They are the table as init leaves it.
  //   5.  Only directories stay open.

  // They keep what the environment started with.
  {
    namespace fs = std::filesystem;
    const auto Root = fs::path(
        "wasmedge-wasi-initial-" +
        std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    struct RootCleanup {
      fs::path Path;
      ~RootCleanup() {
        std::error_code Error;
        fs::remove_all(Path, Error);
      }
    } Cleanup{Root};
    std::error_code Error;
    ASSERT_TRUE(fs::create_directories(Root / "ro", Error));
    ASSERT_TRUE(fs::create_directories(Root / "rw", Error));
    WasmEdge::Host::WASI::Environ Env;
    Env.init(std::array{"/ro:"s + (Root / "ro").string() + ":readonly"s,
                        "/rw:"s + (Root / "rw").string()},
             "test"s, {}, {});
    const auto Initial = Env.getInitialDescriptors();
    ASSERT_EQ(Initial.size(), 5U);
    for (size_t I = 0; I < 3; ++I) {
      const auto Node = Initial[I].Node.lock();
      ASSERT_NE(Node, nullptr);
      EXPECT_FALSE(Node->isDirectory());
    }
    for (size_t I = 3; I < 5; ++I) {
      const auto Node = Initial[I].Node.lock();
      ASSERT_NE(Node, nullptr);
      EXPECT_TRUE(Node->isDirectory());
    }
    const __wasi_rights_t Changing =
        __WASI_RIGHTS_FD_WRITE | __WASI_RIGHTS_PATH_CREATE_FILE |
        __WASI_RIGHTS_PATH_RENAME_SOURCE | __WASI_RIGHTS_PATH_UNLINK_FILE;
    const WasmEdge::Host::WASI::Environ::InitialDescriptor *Ro = nullptr;
    const WasmEdge::Host::WASI::Environ::InitialDescriptor *Rw = nullptr;
    for (const auto &D : Initial) {
      const auto Node = D.Node.lock();
      ASSERT_NE(Node, nullptr);
      if (Node->name() == "ro"sv) {
        Ro = &D;
      } else if (Node->name() == "rw"sv) {
        Rw = &D;
      } else {
        EXPECT_FALSE(Node->isDirectory());
      }
    }
    ASSERT_NE(Ro, nullptr);
    ASSERT_NE(Rw, nullptr);
    EXPECT_EQ((Ro->FsRightsBase | Ro->FsRightsInheriting) & Changing, 0U);
    EXPECT_NE(Rw->FsRightsBase & __WASI_RIGHTS_PATH_CREATE_FILE, 0U);
    EXPECT_NE(Rw->FsRightsInheriting & __WASI_RIGHTS_FD_WRITE, 0U);

    const auto RwBase = Rw->FsRightsBase;
    const auto RwInheriting = Rw->FsRightsInheriting;
    for (__wasi_fd_t Fd = 3; Fd < 5; ++Fd) {
      EXPECT_TRUE(Env.fdFdstatSetRights(Fd, static_cast<__wasi_rights_t>(0),
                                        static_cast<__wasi_rights_t>(0)));
      EXPECT_TRUE(Env.fdClose(Fd));
    }
    const auto After = Env.getInitialDescriptors();
    ASSERT_EQ(After.size(), 5U);
    EXPECT_EQ(Rw->FsRightsBase, RwBase);
    EXPECT_EQ(Rw->FsRightsInheriting, RwInheriting);
    ASSERT_NE(Rw->Node.lock(), nullptr);
    EXPECT_TRUE(Rw->Node.lock()->getNativeHandler());

    const std::vector<WasmEdge::Host::WASI::Environ::InitialDescriptor>
        Recorded(After.begin(), After.end());
    EXPECT_TRUE(Env.fdRenumber(2, 1));
    const auto Renumbered = Env.getInitialDescriptors();
    ASSERT_EQ(Renumbered.size(), Recorded.size());
    for (size_t I = 0; I < Recorded.size(); ++I) {
      EXPECT_EQ(Renumbered[I].Node.lock(), Recorded[I].Node.lock());
      EXPECT_EQ(Renumbered[I].FsRightsBase, Recorded[I].FsRightsBase);
      EXPECT_EQ(Renumbered[I].FsRightsInheriting,
                Recorded[I].FsRightsInheriting);
    }

    Env.fini();
    EXPECT_TRUE(Env.getInitialDescriptors().empty());
  }

  // After initWithFds.
  {
    WasmEdge::Host::WASI::Environ Env;
    ASSERT_TRUE(Env.initWithFds({}, "test"s, {}, {}, 1, 1, 2));
    EXPECT_EQ(Env.getInitialDescriptors().size(), 3U);
  }

  // They stay when initWithFds fails.
  {
    const int32_t InvalidFd = -1;
    WasmEdge::Host::WASI::Environ New;
    EXPECT_FALSE(New.initWithFds({}, "test"s, {}, {}, 0, 1, InvalidFd));
    EXPECT_FALSE(New.getNativeHandler(0));
    EXPECT_FALSE(New.getNativeHandler(1));
    EXPECT_TRUE(New.getInitialDescriptors().empty());

    // A second initialization that fails must not give the table a standard
    // output that the record does not have.
    WasmEdge::Host::WASI::Environ Env;
    ASSERT_TRUE(Env.initWithFds({}, "test"s, {}, {}, 0, 1, 2));
    ASSERT_TRUE(Env.fdClose(1));
    EXPECT_FALSE(Env.initWithFds({}, "test"s, {}, {}, 0, 1, InvalidFd));
    EXPECT_FALSE(Env.getNativeHandler(1));
    const auto Record = Env.getInitialDescriptors();
    ASSERT_EQ(Record.size(), 3U);
    EXPECT_EQ(Record[1].Node.lock(), nullptr);
    Env.fini();
  }

  // They are the table as init leaves it.
  {
    namespace fs = std::filesystem;
    const auto Root = fs::path(
        "wasmedge-wasi-table-" +
        std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    struct RootCleanup {
      fs::path Path;
      ~RootCleanup() {
        std::error_code Error;
        fs::remove_all(Path, Error);
      }
    } Cleanup{Root};
    std::error_code Error;
    ASSERT_TRUE(fs::create_directories(Root / "a", Error));
    ASSERT_TRUE(fs::create_directories(Root / "b", Error));
    const auto DirA = "/a:"s + (Root / "a").string();
    const auto DirB = "/b:"s + (Root / "b").string();
    WasmEdge::Host::WASI::Environ Env;
    const auto RecordedNames = [&Env]() {
      std::vector<std::string> Names;
      for (const auto &D : Env.getInitialDescriptors()) {
        if (D.Directory) {
          Names.push_back(D.Directory->name());
        }
      }
      return Names;
    };
    const auto TableNames = [&Env]() {
      std::vector<std::string> Names;
      __wasi_prestat_t PreStat{};
      for (__wasi_fd_t Fd = 3; Env.fdPrestatGet(Fd, PreStat); ++Fd) {
        std::vector<uint8_t> Buffer(
            WasmEdge::EndianValue(PreStat.u.dir.pr_name_len).le());
        EXPECT_TRUE(Env.fdPrestatDirName(Fd, Buffer));
        Names.emplace_back(reinterpret_cast<const char *>(Buffer.data()),
                           Buffer.size());
      }
      return Names;
    };

    Env.init({DirA}, "test"s, {}, {});
    EXPECT_EQ(RecordedNames(), std::vector<std::string>{"a"s});

    Env.init({DirB}, "test"s, {}, {});
    EXPECT_EQ(Env.getInitialDescriptors().size(), 3U + TableNames().size());
    EXPECT_EQ(RecordedNames(), TableNames());

    Env.fini();
    Env.init({DirB}, "test"s, {}, {});
    EXPECT_EQ(RecordedNames(), std::vector<std::string>{"b"s});
    EXPECT_EQ(Env.getInitialDescriptors().size(), 4U);
    Env.fini();
  }

  // Only directories stay open.
  {
    namespace fs = std::filesystem;
    const auto Root = fs::path(
        "wasmedge-wasi-kept-" +
        std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    struct RootCleanup {
      fs::path Path;
      ~RootCleanup() {
        std::error_code Error;
        fs::remove_all(Path, Error);
      }
    } Cleanup{Root};
    std::error_code Error;
    ASSERT_TRUE(fs::create_directories(Root / "rw", Error));
    const auto Dir = "/rw:"s + (Root / "rw").string();
    WasmEdge::Host::WASI::Environ Env;
    Env.init(std::array{Dir}, "test"s, {}, {});
    const auto File = Env.pathOpen(
        3, "file"sv, static_cast<__wasi_lookupflags_t>(0), __WASI_OFLAGS_CREAT,
        __WASI_RIGHTS_FD_READ | __WASI_RIGHTS_FD_WRITE,
        static_cast<__wasi_rights_t>(0), static_cast<__wasi_fdflags_t>(0));
    ASSERT_TRUE(File);
    // A second initialization without fini() keeps the file in the table, so
    // the record has it: three standard streams, the directory, and the file.
    Env.init(std::array{Dir}, "test"s, {}, {});
    const auto Before = Env.getInitialDescriptors();
    ASSERT_EQ(Before.size(), 5U);
    ASSERT_NE(Before[3].Node.lock(), nullptr);
    EXPECT_TRUE(Before[3].Node.lock()->isDirectory());
    ASSERT_NE(Before[4].Node.lock(), nullptr);
    EXPECT_FALSE(Before[4].Node.lock()->isDirectory());
    const auto FileHandle = Env.getNativeHandler(*File);
    const auto DirHandle = Env.getNativeHandler(3);
    ASSERT_TRUE(FileHandle);
    ASSERT_TRUE(DirHandle);

    ASSERT_TRUE(Env.fdClose(1));
    ASSERT_TRUE(Env.fdClose(3));
    ASSERT_TRUE(Env.fdClose(*File));

    // The record keeps a directory open, because a guest can keep a descriptor
    // below a directory that it closed. It keeps nothing else open.
    const auto After = Env.getInitialDescriptors();
    ASSERT_EQ(After.size(), 5U);
    EXPECT_EQ(After[1].Node.lock(), nullptr);
    EXPECT_EQ(After[4].Node.lock(), nullptr);
    ASSERT_NE(After[3].Node.lock(), nullptr);
    EXPECT_TRUE(After[3].Node.lock()->getNativeHandler());
#if !WASMEDGE_OS_WINDOWS
    EXPECT_EQ(::fcntl(static_cast<int>(*FileHandle), F_GETFD), -1);
    EXPECT_NE(::fcntl(static_cast<int>(*DirHandle), F_GETFD), -1);
#endif
    Env.fini();
  }
}

TEST(WasiTest, Directory) {
  WasmEdge::Host::WASI::Environ Env;
  WasmEdge::Runtime::Instance::ModuleInstance Mod("");
  Mod.addHostMemory(
      "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                    WasmEdge::AST::MemoryType(1)));
  auto *MemInstPtr = Mod.findMemoryExports("memory");
  ASSERT_TRUE(MemInstPtr != nullptr);
  auto &MemInst = *MemInstPtr;
  WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

  WasmEdge::Host::WasiPathCreateDirectory WasiPathCreateDirectory(Env);
  WasmEdge::Host::WasiPathRemoveDirectory WasiPathRemoveDirectory(Env);
  WasmEdge::Host::WasiPathFilestatGet WasiPathFilestatGet(Env);
  std::array<WasmEdge::ValVariant, 1> Errno = {UINT32_C(0)};

  const uint32_t Fd = 3;
  uint32_t PathPtr = 65536;

  // invalid pointer, zero size
  {
    Env.init({"/:."s}, "test"s, {}, {});
    EXPECT_TRUE(WasiPathCreateDirectory.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{Fd, PathPtr, UINT32_C(0)},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_NOENT);
    Env.fini();
  }

  // invalid pointer, non zero size
  {
    Env.init({"/:."s}, "test"s, {}, {});
    EXPECT_TRUE(WasiPathCreateDirectory.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{Fd, PathPtr, UINT32_C(1)},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_FAULT);
    Env.fini();
  }

  PathPtr = 0;
  // zero size path
  {
    Env.init({"/:."s}, "test"s, {}, {});
    const auto Path = ""sv;
    const uint32_t PathSize = static_cast<uint32_t>(Path.size());
    writeString(MemInst, Path, PathPtr);
    EXPECT_TRUE(WasiPathCreateDirectory.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{Fd, PathPtr, PathSize},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_NOENT);
    Env.fini();
  }

  // exists directory
  {
    Env.init({"/:."s}, "test"s, {}, {});
    const auto Path = "."sv;
    const uint32_t PathSize = static_cast<uint32_t>(Path.size());
    writeString(MemInst, Path, PathPtr);
    EXPECT_TRUE(WasiPathCreateDirectory.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{Fd, PathPtr, PathSize},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_EXIST);
    Env.fini();
  }

  // create directory, check type and remove normal directory
  {
    Env.init({"/:."s}, "test"s, {}, {});
    const auto Path = "tmp"sv;
    const uint32_t PathSize = static_cast<uint32_t>(Path.size());
    writeString(MemInst, Path, PathPtr);
    EXPECT_TRUE(WasiPathCreateDirectory.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{Fd, PathPtr, PathSize},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

    const uint32_t FilestatPtr = 8;
    EXPECT_TRUE(WasiPathFilestatGet.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            Fd, static_cast<uint32_t>(__WASI_LOOKUPFLAGS_SYMLINK_FOLLOW),
            PathPtr, PathSize, FilestatPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    const auto &Filestat =
        *MemInst.getPointer<const __wasi_filestat_t *>(FilestatPtr);
    EXPECT_EQ(Filestat.filetype, __WASI_FILETYPE_DIRECTORY);

    EXPECT_TRUE(WasiPathRemoveDirectory.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{Fd, PathPtr, PathSize},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    Env.fini();
  }
}

TEST(WasiTest, FdSyncDirectory) {
  WasmEdge::Host::WASI::Environ Env;
  WasmEdge::Runtime::Instance::ModuleInstance Mod("");
  Mod.addHostMemory(
      "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                    WasmEdge::AST::MemoryType(1)));

  auto *MemInstPtr = Mod.findMemoryExports("memory");
  ASSERT_TRUE(MemInstPtr != nullptr);

  WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);
  WasmEdge::Host::WasiFdSync WasiFdSync(Env);

  std::array<WasmEdge::ValVariant, 1> Errno = {UINT32_C(0)};

  // fd_sync on a directory must return BADF
  const uint32_t Fd = 3;
  {
    Env.init({"/:."s}, "test"s, {}, {});

    EXPECT_TRUE(WasiFdSync.run(
        CallFrame, std::initializer_list<WasmEdge::ValVariant>{Fd}, Errno));

    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_BADF);
    Env.fini();
  }
}

#if !WASMEDGE_OS_WINDOWS
TEST(WasiTest, SymbolicLink) {
  WasmEdge::Host::WASI::Environ Env;
  WasmEdge::Runtime::Instance::ModuleInstance Mod("");
  Mod.addHostMemory(
      "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                    WasmEdge::AST::MemoryType(1)));
  auto *MemInstPtr = Mod.findMemoryExports("memory");
  ASSERT_TRUE(MemInstPtr != nullptr);
  auto &MemInst = *MemInstPtr;
  WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

  WasmEdge::Host::WasiPathSymlink WasiPathSymlink(Env);
  WasmEdge::Host::WasiPathUnlinkFile WasiPathUnlinkFile(Env);
  WasmEdge::Host::WasiPathFilestatGet WasiPathFilestatGet(Env);
  WasmEdge::Host::WasiPathCreateDirectory WasiPathCreateDirectory(Env);
  WasmEdge::Host::WasiPathReadLink WasiPathReadLink(Env);
  WasmEdge::Host::WasiPathRemoveDirectory WasiPathRemoveDirectory(Env);
  std::array<WasmEdge::ValVariant, 1> Errno = {UINT32_C(0)};

  const uint32_t Fd = 3;
  uint32_t OldPathPtr = 65536;
  uint32_t NewPathPtr = 65552;

  // invalid pointer, zero size
  {
    Env.init({"/:."s}, "test"s, {}, {});
    EXPECT_TRUE(WasiPathSymlink.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{OldPathPtr, UINT32_C(0), Fd,
                                                    NewPathPtr, UINT32_C(0)},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_NOENT);
    Env.fini();
  }

  // invalid pointer, non zero size
  {
    Env.init({"/:."s}, "test"s, {}, {});
    EXPECT_TRUE(WasiPathSymlink.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{OldPathPtr, UINT32_C(0), Fd,
                                                    NewPathPtr, UINT32_C(1)},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_FAULT);
    EXPECT_TRUE(WasiPathSymlink.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{OldPathPtr, UINT32_C(1), Fd,
                                                    NewPathPtr, UINT32_C(0)},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_FAULT);
    EXPECT_TRUE(WasiPathSymlink.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{OldPathPtr, UINT32_C(1), Fd,
                                                    NewPathPtr, UINT32_C(1)},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_FAULT);
    Env.fini();
  }

  OldPathPtr = 0;
  NewPathPtr = 16;
  // zero size path
  {
    Env.init({"/:."s}, "test"s, {}, {});
    const auto OldPath = ""sv;
    const auto NewPath = ""sv;
    const uint32_t OldPathSize = OldPath.size();
    const uint32_t NewPathSize = NewPath.size();
    writeString(MemInst, OldPath, OldPathPtr);
    writeString(MemInst, NewPath, NewPathPtr);
    EXPECT_TRUE(WasiPathSymlink.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{OldPathPtr, OldPathSize, Fd,
                                                    NewPathPtr, NewPathSize},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_NOENT);
    Env.fini();
  }

  // exists file
  {
    Env.init({"/:."s}, "test"s, {}, {});
    const auto OldPath = "."sv;
    const auto NewPath = "."sv;
    const uint32_t OldPathSize = OldPath.size();
    const uint32_t NewPathSize = NewPath.size();
    writeString(MemInst, OldPath, OldPathPtr);
    writeString(MemInst, NewPath, NewPathPtr);
    EXPECT_TRUE(WasiPathSymlink.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{OldPathPtr, OldPathSize, Fd,
                                                    NewPathPtr, NewPathSize},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_EXIST);
    Env.fini();
  }

  // create symbolic link, check type and remove normal symbolic link
  {
    Env.init({"/:."s}, "test"s, {}, {});
    const auto OldPath = "."sv;
    const auto NewPath = "tmp"sv;
    const uint32_t OldPathSize = OldPath.size();
    const uint32_t NewPathSize = NewPath.size();
    writeString(MemInst, OldPath, OldPathPtr);
    writeString(MemInst, NewPath, NewPathPtr);
    EXPECT_TRUE(WasiPathSymlink.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{OldPathPtr, OldPathSize, Fd,
                                                    NewPathPtr, NewPathSize},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

    const uint32_t FilestatPtr = 32;
    const auto &Filestat =
        *MemInst.getPointer<const __wasi_filestat_t *>(FilestatPtr);

    EXPECT_TRUE(WasiPathFilestatGet.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            Fd, static_cast<uint32_t>(0), NewPathPtr, NewPathSize, FilestatPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    EXPECT_EQ(Filestat.filetype, __WASI_FILETYPE_SYMBOLIC_LINK);

    EXPECT_TRUE(WasiPathFilestatGet.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            Fd, static_cast<uint32_t>(__WASI_LOOKUPFLAGS_SYMLINK_FOLLOW),
            NewPathPtr, NewPathSize, FilestatPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    EXPECT_EQ(Filestat.filetype, __WASI_FILETYPE_DIRECTORY);

    EXPECT_TRUE(
        WasiPathUnlinkFile.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   Fd, NewPathPtr, NewPathSize},
                               Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    Env.fini();
  }

  // Targets outside the preopen root are rejected, in-bounds targets are kept
  // verbatim. The buffers are spaced so targets and link names do not overlap.
  OldPathPtr = 0;
  NewPathPtr = 64;
  const auto makeSymlink = [&](std::string_view OldPath,
                               std::string_view NewPath) {
    writeString(MemInst, OldPath, OldPathPtr);
    writeString(MemInst, NewPath, NewPathPtr);
    EXPECT_TRUE(WasiPathSymlink.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            OldPathPtr, static_cast<uint32_t>(OldPath.size()), Fd, NewPathPtr,
            static_cast<uint32_t>(NewPath.size())},
        Errno));
    return Errno[0].get<int32_t>();
  };
  // Read back the verbatim stored target of a link.
  const uint32_t LinkBufPtr = 256;
  const uint32_t NReadPtr = 600;
  const auto readSymlink = [&](std::string_view NewPath) {
    writeString(MemInst, NewPath, NewPathPtr);
    EXPECT_TRUE(WasiPathReadLink.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            Fd, NewPathPtr, static_cast<uint32_t>(NewPath.size()), LinkBufPtr,
            UINT32_C(256), NReadPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    const auto NRead = *MemInst.getPointer<const uint32_t *>(NReadPtr);
    return std::string(MemInst.getPointer<const char *>(LinkBufPtr), NRead);
  };
  const auto removeSymlink = [&](std::string_view NewPath) {
    writeString(MemInst, NewPath, NewPathPtr);
    EXPECT_TRUE(WasiPathUnlinkFile.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            Fd, NewPathPtr, static_cast<uint32_t>(NewPath.size())},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
  };

  // absolute target rejected (control)
  {
    Env.init({"/:."s}, "test"s, {}, {});
    EXPECT_EQ(makeSymlink("/etc/passwd"sv, "planted_abs_symlink"sv),
              __WASI_ERRNO_PERM);
    Env.fini();
  }

  // `..` targets at the preopen root escape and are rejected
  {
    Env.init({"/:."s}, "test"s, {}, {});
    EXPECT_EQ(makeSymlink("../../etc/passwd"sv, "escape_a"sv),
              __WASI_ERRNO_PERM);
    EXPECT_EQ(makeSymlink("foo/../../etc/passwd"sv, "escape_b"sv),
              __WASI_ERRNO_PERM);
    EXPECT_EQ(makeSymlink(".."sv, "escape_c"sv), __WASI_ERRNO_PERM);
    Env.fini();
  }

  // depth-1 link: in-bounds `..` accepted, deeper escape rejected
  {
    Env.init({"/:."s}, "test"s, {}, {});
    writeString(MemInst, "sub"sv, NewPathPtr);
    EXPECT_TRUE(
        WasiPathCreateDirectory.run(CallFrame,
                                    std::initializer_list<WasmEdge::ValVariant>{
                                        Fd, NewPathPtr, UINT32_C(3)},
                                    Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    // single `..` stays in bounds
    EXPECT_EQ(makeSymlink("../sibling"sv, "sub/keep"sv), __WASI_ERRNO_SUCCESS);
    EXPECT_EQ(readSymlink("sub/keep"sv), "../sibling");
    // deeper `..` escapes, rejected
    EXPECT_EQ(makeSymlink("../../../etc/passwd"sv, "sub/escape"sv),
              __WASI_ERRNO_PERM);
    removeSymlink("sub/keep"sv);
    writeString(MemInst, "sub"sv, NewPathPtr);
    EXPECT_TRUE(
        WasiPathRemoveDirectory.run(CallFrame,
                                    std::initializer_list<WasmEdge::ValVariant>{
                                        Fd, NewPathPtr, UINT32_C(3)},
                                    Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    Env.fini();
  }

  // in-bounds targets stored verbatim
  {
    Env.init({"/:."s}, "test"s, {}, {});
    EXPECT_EQ(makeSymlink("sibling_file"sv, "safe_same_dir"sv),
              __WASI_ERRNO_SUCCESS);
    EXPECT_EQ(readSymlink("safe_same_dir"sv), "sibling_file");
    EXPECT_EQ(makeSymlink("a/../sibling_file"sv, "safe_normalized"sv),
              __WASI_ERRNO_SUCCESS);
    EXPECT_EQ(readSymlink("safe_normalized"sv), "a/../sibling_file");
    removeSymlink("safe_same_dir"sv);
    removeSymlink("safe_normalized"sv);
    Env.fini();
  }

  // The new path's trailing link is not followed: linking onto an existing
  // link fails with EEXIST.
  {
    Env.init({"/:."s}, "test"s, {}, {});
    EXPECT_EQ(makeSymlink("target_x"sv, "existing_link"sv),
              __WASI_ERRNO_SUCCESS);
    EXPECT_EQ(makeSymlink("target_y"sv, "existing_link"sv), __WASI_ERRNO_EXIST);
    // the original link is untouched and no link named after its target exists
    EXPECT_EQ(readSymlink("existing_link"sv), "target_x");
    writeString(MemInst, "target_x"sv, NewPathPtr);
    EXPECT_TRUE(WasiPathReadLink.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            Fd, NewPathPtr, UINT32_C(8), LinkBufPtr, UINT32_C(256), NReadPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_NOENT);
    removeSymlink("existing_link"sv);
    Env.fini();
  }
}
#endif

namespace {
// A uniquely named directory used as the preopen root, removed on scope exit.
struct SymlinkTestRoot {
  std::filesystem::path Path;
  explicit SymlinkTestRoot(std::string_view Name)
      : Path(std::string(Name) + "-" +
             std::to_string(
                 std::chrono::steady_clock::now().time_since_epoch().count())) {
    std::error_code Error;
    std::filesystem::remove_all(Path, Error);
    std::filesystem::create_directories(Path, Error);
  }
  ~SymlinkTestRoot() {
    std::error_code Error;
    std::filesystem::remove_all(Path, Error);
  }
};

void writeFile(const std::filesystem::path &Path, std::string_view Content) {
  std::ofstream File(Path, std::ios::binary);
  File << Content;
}

std::string readFile(const std::filesystem::path &Path) {
  std::ifstream File(Path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(File), {});
}
} // namespace

// fd_write on an append fd leaves the offset at the end of the file, and
// fd_pwrite does not move it.
TEST(WasiTest, FdWriteAppendMovesOffsetToEnd) {
  SymlinkTestRoot Root("wasmedge-wasi-append-offset");
  WasmEdge::Host::WASI::Environ Env;
  Env.init({"/:" + Root.Path.string()}, "test"s, {}, {});
  constexpr __wasi_fd_t RootFd = 3;

  auto FdResult = Env.pathOpen(
      RootFd, "append.txt"sv, static_cast<__wasi_lookupflags_t>(0),
      __WASI_OFLAGS_CREAT | __WASI_OFLAGS_TRUNC,
      __WASI_RIGHTS_FD_WRITE | __WASI_RIGHTS_FD_SEEK | __WASI_RIGHTS_FD_TELL,
      static_cast<__wasi_rights_t>(0), __WASI_FDFLAGS_APPEND);
  ASSERT_TRUE(FdResult);
  const __wasi_fd_t Fd = *FdResult;

  const std::array<uint8_t, 2> Data = {'a', 'b'};
  std::array<WasmEdge::Span<const uint8_t>, 1> IOVs = {Data};
  __wasi_size_t NWritten = 0;
  __wasi_filesize_t Offset = 0;

  ASSERT_TRUE(Env.fdWrite(Fd, IOVs, NWritten));
  ASSERT_TRUE(Env.fdSeek(Fd, 0, __WASI_WHENCE_SET, Offset));
  ASSERT_TRUE(Env.fdWrite(Fd, IOVs, NWritten));
  ASSERT_TRUE(Env.fdTell(Fd, Offset));
  EXPECT_EQ(Offset, UINT64_C(4));

  ASSERT_TRUE(Env.fdPwrite(Fd, IOVs, 0, NWritten));
  ASSERT_TRUE(Env.fdTell(Fd, Offset));
  EXPECT_EQ(Offset, UINT64_C(4));

  EXPECT_TRUE(Env.fdClose(Fd));
  Env.fini();
}

TEST(WasiTest, FdReadEndOfFile) {
  SymlinkTestRoot Root("wasmedge-wasi-read-end");
  std::ofstream(Root.Path / "data.txt", std::ios::binary) << "hello";
  WasmEdge::Host::WASI::Environ Env;
  Env.init({"/:" + Root.Path.string()}, "test"s, {}, {});
  constexpr __wasi_fd_t RootFd = 3;

  auto FdResult = Env.pathOpen(
      RootFd, "data.txt"sv, static_cast<__wasi_lookupflags_t>(0),
      static_cast<__wasi_oflags_t>(0),
      __WASI_RIGHTS_FD_READ | __WASI_RIGHTS_FD_SEEK,
      static_cast<__wasi_rights_t>(0), static_cast<__wasi_fdflags_t>(0));
  ASSERT_TRUE(FdResult);
  const __wasi_fd_t Fd = *FdResult;

  // The second buffer starts at the end of the file, then nothing is left.
  std::array<uint8_t, 5> First{};
  std::array<uint8_t, 5> Second{};
  std::array<WasmEdge::Span<uint8_t>, 2> IOVs = {First, Second};
  __wasi_size_t NRead = 0;
  ASSERT_TRUE(Env.fdRead(Fd, IOVs, NRead));
  EXPECT_EQ(WasmEdge::EndianValue(NRead).le(), UINT32_C(5));
  EXPECT_EQ(std::string(First.begin(), First.end()), "hello");
  ASSERT_TRUE(Env.fdRead(Fd, IOVs, NRead));
  EXPECT_EQ(NRead, UINT32_C(0));

  ASSERT_TRUE(Env.fdPread(Fd, IOVs, 1, NRead));
  EXPECT_EQ(WasmEdge::EndianValue(NRead).le(), UINT32_C(4));
  ASSERT_TRUE(Env.fdPread(Fd, IOVs, 5, NRead));
  EXPECT_EQ(NRead, UINT32_C(0));

  EXPECT_TRUE(Env.fdClose(Fd));
  Env.fini();
}

TEST(WasiTest, PathOpenTruncate) {
  // Test path_open with the truncate flag and without the create flag.
  //
  //   1.  A file that exists is emptied.
  //   2.  A file that is missing is not created.
  SymlinkTestRoot Root("wasmedge-wasi-open-truncate");
  writeFile(Root.Path / "data.txt", "hello");
  WasmEdge::Host::WASI::Environ Env;
  Env.init({"/:" + Root.Path.string()}, "test"s, {}, {});
  constexpr __wasi_fd_t RootFd = 3;

  const auto Truncate = [&](std::string_view Name) -> __wasi_errno_t {
    auto Fd = Env.pathOpen(RootFd, Name, static_cast<__wasi_lookupflags_t>(0),
                           __WASI_OFLAGS_TRUNC, __WASI_RIGHTS_FD_WRITE,
                           static_cast<__wasi_rights_t>(0),
                           static_cast<__wasi_fdflags_t>(0));
    if (!Fd) {
      return Fd.error();
    }
    EXPECT_TRUE(Env.fdClose(*Fd));
    return __WASI_ERRNO_SUCCESS;
  };

  // A file that exists is emptied.
  EXPECT_EQ(Truncate("data.txt"sv), __WASI_ERRNO_SUCCESS);
  EXPECT_EQ(readFile(Root.Path / "data.txt"), "");

  // A file that is missing is not created.
  EXPECT_EQ(Truncate("none.txt"sv), __WASI_ERRNO_NOENT);
  EXPECT_FALSE(std::filesystem::exists(Root.Path / "none.txt"));

  Env.fini();
}

TEST(WasiTest, PathNoFollowSymlink) {
  // Test the path functions that must not follow symlinks.
  //
  //   1.  Path remove directory no follow symlink.
  //   2.  Path rename no follow symlink.
  //   3.  Path link no follow symlink.
  //   4.  Path create directory no follow symlink.
  //   5.  Path open exclusive no follow symlink.

  // path_remove_directory acts on a symlink itself and never removes its
  // target.
  {
    namespace fs = std::filesystem;
    SymlinkTestRoot Root("wasmedge-wasi-rmdir-symlink");
    std::error_code Error;
    ASSERT_TRUE(fs::create_directory(Root.Path / "realdir", Error));
    fs::create_directory_symlink("realdir", Root.Path / "dirlink", Error);
    if (Error) {
      GTEST_SKIP() << "cannot create symlinks in this environment";
    }
    fs::create_directory_symlink("realdir", Root.Path / "slashlink", Error);
    ASSERT_FALSE(Error);

    WasmEdge::Host::WASI::Environ Env;
    Env.init({"/:" + Root.Path.string()}, "test"s, {}, {});
    constexpr __wasi_fd_t RootFd = 3;

    [[maybe_unused]] auto Res = Env.pathRemoveDirectory(RootFd, "dirlink"sv);
    [[maybe_unused]] auto SlashRes =
        Env.pathRemoveDirectory(RootFd, "slashlink/"sv);
    EXPECT_TRUE(fs::is_directory(fs::symlink_status(Root.Path / "realdir")));
    // On Windows, RemoveDirectoryW removes a directory symlink itself.
#if !WASMEDGE_OS_WINDOWS
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), __WASI_ERRNO_NOTDIR);
    ASSERT_FALSE(SlashRes);
    EXPECT_EQ(SlashRes.error(), __WASI_ERRNO_NOTDIR);
    EXPECT_TRUE(fs::is_symlink(Root.Path / "dirlink"));
    EXPECT_TRUE(fs::is_symlink(Root.Path / "slashlink"));
#endif

    Env.fini();
  }

  // path_rename moves or replaces a symlink itself and never touches its
  // target.
  {
    namespace fs = std::filesystem;
    SymlinkTestRoot Root("wasmedge-wasi-rename-symlink");
    std::error_code Error;
    ASSERT_TRUE(fs::create_directory(Root.Path / "sub", Error));
    writeFile(Root.Path / "target", "target_content");
    fs::create_symlink("../target", Root.Path / "sub" / "link", Error);
    if (Error) {
      GTEST_SKIP() << "cannot create symlinks in this environment";
    }
    writeFile(Root.Path / "source", "source_content");
    writeFile(Root.Path / "dest_target", "dest_target_content");
    fs::create_symlink("dest_target", Root.Path / "dest_link", Error);
    ASSERT_FALSE(Error);
    fs::create_directory_symlink("sub", Root.Path / "dirlink", Error);
    ASSERT_FALSE(Error);

    WasmEdge::Host::WASI::Environ Env;
    Env.init({"/:" + Root.Path.string()}, "test"s, {}, {});
    constexpr __wasi_fd_t RootFd = 3;

    // The source is a symlink: the link moves, the target stays.
    ASSERT_TRUE(Env.pathRename(RootFd, "sub/link"sv, RootFd, "moved"sv));
    EXPECT_FALSE(fs::is_symlink(Root.Path / "sub" / "link"));
    EXPECT_TRUE(fs::is_symlink(Root.Path / "moved"));
    EXPECT_EQ(readFile(Root.Path / "target"), "target_content");

    // The destination is a symlink: the link is replaced, its target stays.
    ASSERT_TRUE(Env.pathRename(RootFd, "source"sv, RootFd, "dest_link"sv));
    EXPECT_FALSE(fs::is_symlink(Root.Path / "dest_link"));
    EXPECT_EQ(readFile(Root.Path / "dest_link"), "source_content");
    EXPECT_EQ(readFile(Root.Path / "dest_target"), "dest_target_content");

    // A trailing slash does not make the rename follow a directory symlink.
    auto Res = Env.pathRename(RootFd, "dirlink/"sv, RootFd, "moved_dir"sv);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), __WASI_ERRNO_NOTDIR);
    EXPECT_TRUE(fs::is_symlink(Root.Path / "dirlink"));
    EXPECT_TRUE(fs::is_directory(fs::symlink_status(Root.Path / "sub")));

    Env.fini();
  }

  // path_link never follows a symlink: SYMLINK_FOLLOW is rejected, and an
  // existing symlink at the new path is not replaced or followed.
  {
    namespace fs = std::filesystem;
    SymlinkTestRoot Root("wasmedge-wasi-link-symlink");
    std::error_code Error;
    writeFile(Root.Path / "file", "f");
    fs::create_symlink("elsewhere", Root.Path / "dlink", Error);
    if (Error) {
      GTEST_SKIP() << "cannot create symlinks in this environment";
    }

    WasmEdge::Host::WASI::Environ Env;
    Env.init({"/:" + Root.Path.string()}, "test"s, {}, {});
    constexpr __wasi_fd_t RootFd = 3;

    auto Res = Env.pathLink(RootFd, "file"sv, RootFd, "dlink"sv,
                            __WASI_LOOKUPFLAGS_SYMLINK_FOLLOW);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), __WASI_ERRNO_INVAL);
    EXPECT_TRUE(fs::is_symlink(Root.Path / "dlink"));
    EXPECT_FALSE(fs::exists(fs::symlink_status(Root.Path / "elsewhere")));

    Res = Env.pathLink(RootFd, "file"sv, RootFd, "dlink"sv,
                       static_cast<__wasi_lookupflags_t>(0));
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), __WASI_ERRNO_EXIST);
    EXPECT_TRUE(fs::is_symlink(Root.Path / "dlink"));
    EXPECT_FALSE(fs::exists(fs::symlink_status(Root.Path / "elsewhere")));

    Env.fini();
  }

  // path_create_directory on an existing symlink fails, even when it dangles.
  {
    namespace fs = std::filesystem;
    SymlinkTestRoot Root("wasmedge-wasi-mkdir-symlink");
    std::error_code Error;
    fs::create_symlink("newdir", Root.Path / "dangle", Error);
    if (Error) {
      GTEST_SKIP() << "cannot create symlinks in this environment";
    }

    WasmEdge::Host::WASI::Environ Env;
    Env.init({"/:" + Root.Path.string()}, "test"s, {}, {});
    constexpr __wasi_fd_t RootFd = 3;

    auto Res = Env.pathCreateDirectory(RootFd, "dangle"sv);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), __WASI_ERRNO_EXIST);
    EXPECT_TRUE(fs::is_symlink(Root.Path / "dangle"));
    EXPECT_FALSE(fs::exists(fs::symlink_status(Root.Path / "newdir")));

    Env.fini();
  }

  // path_open with CREAT and EXCL fails on a symlink, even when it dangles and
  // SYMLINK_FOLLOW is set.
  {
    namespace fs = std::filesystem;
    SymlinkTestRoot Root("wasmedge-wasi-excl-symlink");
    std::error_code Error;
    fs::create_symlink("newfile", Root.Path / "dangle", Error);
    if (Error) {
      GTEST_SKIP() << "cannot create symlinks in this environment";
    }

    WasmEdge::Host::WASI::Environ Env;
    Env.init({"/:" + Root.Path.string()}, "test"s, {}, {});
    constexpr __wasi_fd_t RootFd = 3;

    auto Res = Env.pathOpen(
        RootFd, "dangle"sv, __WASI_LOOKUPFLAGS_SYMLINK_FOLLOW,
        __WASI_OFLAGS_CREAT | __WASI_OFLAGS_EXCL, __WASI_RIGHTS_FD_WRITE,
        static_cast<__wasi_rights_t>(0), static_cast<__wasi_fdflags_t>(0));
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), __WASI_ERRNO_EXIST);
    EXPECT_TRUE(fs::is_symlink(Root.Path / "dangle"));
    EXPECT_FALSE(fs::exists(fs::symlink_status(Root.Path / "newfile")));

    Env.fini();
  }
}

// path_rename with a trailing slash on either path moves a directory only.
TEST(WasiTest, PathRenameTrailingSlash) {
  namespace fs = std::filesystem;
  SymlinkTestRoot Root("wasmedge-wasi-rename-slash");
  std::error_code Error;
  ASSERT_TRUE(fs::create_directory(Root.Path / "dir", Error));
  writeFile(Root.Path / "file", "f");
  fs::create_directory_symlink("dir", Root.Path / "dirlink", Error);
  ASSERT_FALSE(Error);

  WasmEdge::Host::WASI::Environ Env;
  Env.init({"/:" + Root.Path.string()}, "test"s, {}, {});
  constexpr __wasi_fd_t RootFd = 3;

  auto Res = Env.pathRename(RootFd, "file/"sv, RootFd, "moved"sv);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), __WASI_ERRNO_NOTDIR);
  Res = Env.pathRename(RootFd, "file"sv, RootFd, "moved/"sv);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), __WASI_ERRNO_NOTDIR);
  EXPECT_EQ(readFile(Root.Path / "file"), "f");
  EXPECT_FALSE(fs::exists(Root.Path / "moved"));
  Res = Env.pathRename(RootFd, "dirlink"sv, RootFd, "moved/"sv);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), __WASI_ERRNO_NOTDIR);
  EXPECT_TRUE(fs::is_symlink(Root.Path / "dirlink"));
  EXPECT_FALSE(fs::exists(fs::symlink_status(Root.Path / "moved")));

  ASSERT_TRUE(Env.pathRename(RootFd, "dir/"sv, RootFd, "moved/"sv));
  EXPECT_TRUE(fs::is_directory(Root.Path / "moved"));

  Env.fini();
}

TEST(WasiTest, SymbolicLinkResolution) {
  namespace fs = std::filesystem;
  SymlinkTestRoot Root("wasmedge-wasi-symlink-resolution");
  std::error_code Error;
  ASSERT_TRUE(fs::create_directories(Root.Path / "sub", Error));
  writeFile(Root.Path / "target", "t");

  fs::create_symlink("self", Root.Path / "self", Error);
  if (Error) {
    GTEST_SKIP() << "cannot create symlinks in this environment";
  }

  // Chains a1 -> a2 -> ... -> a40 -> target and b1 -> ... -> b41 -> target.
  const auto makeChain = [&](char Prefix, int Length) {
    for (int I = 1; I <= Length; ++I) {
      const auto Next =
          I == Length ? "target"s : Prefix + std::to_string(I + 1);
      fs::create_symlink(Next, Root.Path / (Prefix + std::to_string(I)), Error);
      ASSERT_FALSE(Error);
    }
  };
  makeChain('a', 40);
  makeChain('b', 41);
  fs::create_symlink("target", Root.Path / "filelink", Error);
  ASSERT_FALSE(Error);
  fs::create_symlink("missing", Root.Path / "dangle", Error);
  ASSERT_FALSE(Error);
  fs::create_directory_symlink("sub", Root.Path / "sublink", Error);
  ASSERT_FALSE(Error);

  WasmEdge::Host::WASI::Environ Env;
  Env.init({"/:" + Root.Path.string()}, "test"s, {}, {});
  constexpr __wasi_fd_t RootFd = 3;
  __wasi_filestat_t Filestat{};

  // At most 40 symlinks are followed in one resolution: the 41st fails with
  // LOOP.
  {
    auto Res = Env.pathFilestatGet(RootFd, "a1"sv,
                                   __WASI_LOOKUPFLAGS_SYMLINK_FOLLOW, Filestat);
    ASSERT_TRUE(Res);
    EXPECT_EQ(Filestat.filetype, __WASI_FILETYPE_REGULAR_FILE);
    Res = Env.pathFilestatGet(RootFd, "b1"sv, __WASI_LOOKUPFLAGS_SYMLINK_FOLLOW,
                              Filestat);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), __WASI_ERRNO_LOOP);
    Res = Env.pathFilestatGet(RootFd, "self"sv,
                              __WASI_LOOKUPFLAGS_SYMLINK_FOLLOW, Filestat);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), __WASI_ERRNO_LOOP);
  }

  // `..` cannot climb above the directory fd the resolution starts from, even
  // when the parent is still inside the preopen.
  {
    auto SubFd = Env.pathOpen(
        RootFd, "sub"sv, static_cast<__wasi_lookupflags_t>(0),
        __WASI_OFLAGS_DIRECTORY,
        __WASI_RIGHTS_PATH_OPEN | __WASI_RIGHTS_PATH_FILESTAT_GET |
            __WASI_RIGHTS_FD_READDIR,
        static_cast<__wasi_rights_t>(0), static_cast<__wasi_fdflags_t>(0));
    ASSERT_TRUE(SubFd);
    auto Res = Env.pathFilestatGet(
        *SubFd, "../target"sv, static_cast<__wasi_lookupflags_t>(0), Filestat);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), __WASI_ERRNO_PERM);
    EXPECT_TRUE(Env.fdClose(*SubFd));
  }

#if !WASMEDGE_OS_WINDOWS
  // The `..` check in path_symlink only holds at creation: a link moved to a
  // shallower directory escapes, and following it must still be rejected.
  {
    ASSERT_TRUE(Env.pathSymlink("../target"sv, RootFd, "sub/link"sv));
    auto Res = Env.pathFilestatGet(RootFd, "sub/link"sv,
                                   __WASI_LOOKUPFLAGS_SYMLINK_FOLLOW, Filestat);
    ASSERT_TRUE(Res);
    EXPECT_EQ(Filestat.filetype, __WASI_FILETYPE_REGULAR_FILE);

    fs::rename(Root.Path / "sub" / "link", Root.Path / "link", Error);
    ASSERT_FALSE(Error);
    EXPECT_EQ(fs::read_symlink(Root.Path / "link", Error),
              fs::path("../target"));
    EXPECT_FALSE(Error);
    Res = Env.pathFilestatGet(RootFd, "link"sv,
                              __WASI_LOOKUPFLAGS_SYMLINK_FOLLOW, Filestat);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), __WASI_ERRNO_PERM);
  }
#endif

  // A trailing slash after a symlink needs a directory behind the link: a
  // linked file is not reached, and a dangling link creates no target.
  {
    auto Res = Env.pathFilestatGet(RootFd, "filelink/"sv,
                                   __WASI_LOOKUPFLAGS_SYMLINK_FOLLOW, Filestat);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), __WASI_ERRNO_NOTDIR);
    Res = Env.pathUnlinkFile(RootFd, "filelink/"sv);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), __WASI_ERRNO_NOTDIR);
    EXPECT_EQ(readFile(Root.Path / "target"), "t");

    Res = Env.pathSymlink("target"sv, RootFd, "dangle/"sv);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), __WASI_ERRNO_NOENT);
    EXPECT_FALSE(fs::exists(fs::symlink_status(Root.Path / "missing")));

    Res = Env.pathFilestatGet(RootFd, "sublink/"sv,
                              static_cast<__wasi_lookupflags_t>(0), Filestat);
    ASSERT_TRUE(Res);
    EXPECT_EQ(Filestat.filetype, __WASI_FILETYPE_DIRECTORY);
  }

  Env.fini();
}

// A symlink with an empty target names nothing, alone or before more path.
TEST(WasiTest, SymbolicLinkEmptyTarget) {
  namespace fs = std::filesystem;
  SymlinkTestRoot Root("wasmedge-wasi-symlink-empty");
  std::error_code Error;
  writeFile(Root.Path / "file", "f");
  fs::create_symlink("", Root.Path / "empty", Error);
  if (Error) {
    GTEST_SKIP() << "cannot create an empty symlink in this environment";
  }

  WasmEdge::Host::WASI::Environ Env;
  Env.init({"/:" + Root.Path.string()}, "test"s, {}, {});
  constexpr __wasi_fd_t RootFd = 3;
  __wasi_filestat_t Filestat{};

  auto Res = Env.pathFilestatGet(RootFd, "empty"sv,
                                 __WASI_LOOKUPFLAGS_SYMLINK_FOLLOW, Filestat);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), __WASI_ERRNO_NOENT);
  Res = Env.pathFilestatGet(RootFd, "empty/file"sv,
                            __WASI_LOOKUPFLAGS_SYMLINK_FOLLOW, Filestat);
  ASSERT_FALSE(Res);
  EXPECT_EQ(Res.error(), __WASI_ERRNO_NOENT);

  Env.fini();
}

// `.` and `..` name the same directory with or without a trailing slash.
TEST(WasiTest, DotComponentResolution) {
  namespace fs = std::filesystem;
  SymlinkTestRoot Root("wasmedge-wasi-dot-resolution");
  std::error_code Error;
  ASSERT_TRUE(fs::create_directory(Root.Path / "sub", Error));
  writeFile(Root.Path / "in_root", "r");
  writeFile(Root.Path / "sub" / "in_sub", "s");

  WasmEdge::Host::WASI::Environ Env;
  Env.init({"/:" + Root.Path.string()}, "test"s, {}, {});
  constexpr __wasi_fd_t RootFd = 3;
  __wasi_filestat_t Filestat{};

  // Each path opens the directory that holds the marker file.
  for (const auto &[Path, Marker] :
       std::array<std::pair<std::string_view, std::string_view>, 7>{
           {{"."sv, "in_root"sv},
            {"./"sv, "in_root"sv},
            {"./sub"sv, "in_sub"sv},
            {"sub/."sv, "in_sub"sv},
            {"sub/./"sv, "in_sub"sv},
            {"sub/.."sv, "in_root"sv},
            {"sub/../"sv, "in_root"sv}}}) {
    SCOPED_TRACE(Path);
    auto Fd = Env.pathOpen(
        RootFd, Path, static_cast<__wasi_lookupflags_t>(0),
        __WASI_OFLAGS_DIRECTORY,
        __WASI_RIGHTS_PATH_OPEN | __WASI_RIGHTS_PATH_FILESTAT_GET |
            __WASI_RIGHTS_FD_READDIR,
        static_cast<__wasi_rights_t>(0), static_cast<__wasi_fdflags_t>(0));
    ASSERT_TRUE(Fd);
    EXPECT_TRUE(Env.pathFilestatGet(
        *Fd, Marker, static_cast<__wasi_lookupflags_t>(0), Filestat));
    EXPECT_TRUE(Env.fdClose(*Fd));
  }

  Env.fini();
}

namespace {
namespace fs = std::filesystem;
int openFileForWrite(const fs::path &Filename) {
  int Fd = -1;
  const std::string PathStr = WasmEdge::u8string(Filename);
#if WASMEDGE_OS_WINDOWS
  if (_sopen_s(&Fd, PathStr.c_str(),
               _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, _SH_DENYNO,
               _S_IREAD | _S_IWRITE) != 0) {
    return -1;
  }
#else
  Fd = open(PathStr.c_str(), O_WRONLY | O_CREAT | O_TRUNC, S_IRUSR | S_IWUSR);
#endif
  return Fd;
}

int openFileForRead(const fs::path &Filename) {
  int Fd = -1;
  const std::string PathStr = WasmEdge::u8string(Filename);
#if WASMEDGE_OS_WINDOWS
  if (_sopen_s(&Fd, PathStr.c_str(), _O_RDONLY | _O_BINARY, _SH_DENYNO, 0) !=
      0) {
    return -1;
  }
#else
  Fd = open(PathStr.c_str(), O_RDONLY);
#endif
  return Fd;
}

void closeFd(int Fd) {
  if (Fd == -1)
    return;
#if WASMEDGE_OS_WINDOWS
  _close(Fd);
#else
  close(Fd);
#endif
}

void flushFd(int Fd) {
  if (Fd == -1)
    return;
#if WASMEDGE_OS_WINDOWS
  _commit(Fd);
#else
  fsync(Fd);
#endif
}

bool isValidFd(int Fd) {
  if (Fd < 0)
    return false;
#if WASMEDGE_OS_WINDOWS
  return _get_osfhandle(Fd) != -1;
#else
  return fcntl(Fd, F_GETFD) != -1;
#endif
}
} // namespace

TEST(WasiTest, CustomFds) {
  WasmEdge::Host::WASI::Environ Env;
  WasmEdge::Runtime::Instance::ModuleInstance Mod("");
  Mod.addHostMemory(
      "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                    WasmEdge::AST::MemoryType(1)));
  auto *MemInstPtr = Mod.findMemoryExports("memory");
  ASSERT_TRUE(MemInstPtr != nullptr);
  auto &MemInst = *MemInstPtr;
  WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

  std::array<WasmEdge::ValVariant, 1> Errno;
  const fs::path TempPath = WasmEdge::u8path("wasi_custom_fd_test.tmp");

  auto SetupTestFile = [&](const std::string_view &TestString,
                           bool ForRead) -> int {
    if (ForRead) {
      std::ofstream Out(TempPath, std::ios::binary);
      Out << TestString;
      Out.close();
      return openFileForRead(TempPath);
    }
    return openFileForWrite(TempPath);
  };

  auto VerifyFileContent = [&](const std::string_view &Expected) {
    std::ifstream File(TempPath, std::ios::binary);
    if (!File.is_open()) {
      ADD_FAILURE() << "Failed to open temp file for verification";
      return;
    }
    std::string Content((std::istreambuf_iterator<char>(File)),
                        std::istreambuf_iterator<char>());
    File.close();
    EXPECT_EQ(Content, Expected);
    std::error_code Ec;
    fs::remove(TempPath, Ec);
    if (Ec) {
      ADD_FAILURE() << "Failed to remove temp file: " << Ec.message();
    }
  };

  auto Cleanup = [&](int TestFd) {
    closeFd(TestFd);
    std::error_code Ec;
    fs::remove(TempPath, Ec);
    if (Ec) {
      ADD_FAILURE() << "Failed to remove temp file in Cleanup: "
                    << Ec.message();
    }
  };

  // Test custom stdout
  {
    const std::string_view TestString = "hello from wasi stdout";
    int TestFd = SetupTestFile("", false);
    ASSERT_NE(TestFd, -1) << "Failed to create test file";
    ASSERT_TRUE(isValidFd(TestFd));

    auto InitResult = Env.initWithFds({}, "test"s, {}, {}, 1, TestFd, 3);
    ASSERT_TRUE(InitResult.has_value())
        << "Failed to initialize WASI with custom fds";

    WasmEdge::Host::WasiFdWrite WasiFdWrite(Env);
    const uint32_t IOVecPtr = 0;
    const uint32_t StrPtr = 16;
    const uint32_t NWrittenPtr = 8;
    writeString(MemInst, TestString, StrPtr);
    auto *IOVec = MemInst.getPointer<__wasi_ciovec_t *>(IOVecPtr);
    IOVec->buf = StrPtr;
    IOVec->buf_len = static_cast<__wasi_size_t>(TestString.length());

    EXPECT_TRUE(
        WasiFdWrite.run(CallFrame,
                        std::initializer_list<WasmEdge::ValVariant>{
                            UINT32_C(1), IOVecPtr, UINT32_C(1), NWrittenPtr},
                        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    EXPECT_EQ(*MemInst.getPointer<const uint32_t *>(NWrittenPtr),
              TestString.length());

    flushFd(TestFd);
    closeFd(TestFd);
    VerifyFileContent(TestString);
    Env.fini();
  }

  // Test custom stdin
  {
    const std::string_view TestString = "hello to wasi stdin";
    int TestFd = SetupTestFile(TestString, true);
    ASSERT_NE(TestFd, -1) << "Failed to create test file";
    ASSERT_TRUE(isValidFd(TestFd));

    auto InitResult = Env.initWithFds({}, "test"s, {}, {}, TestFd, 2, 3);
    ASSERT_TRUE(InitResult.has_value())
        << "Failed to initialize WASI with custom fds";

    WasmEdge::Host::WasiFdRead WasiFdRead(Env);
    const uint32_t IOVecPtr = 0;
    const uint32_t BufPtr = 16;
    const uint32_t NReadPtr = 8;
    auto *IOVec = MemInst.getPointer<__wasi_iovec_t *>(IOVecPtr);
    IOVec->buf = BufPtr;
    IOVec->buf_len = static_cast<__wasi_size_t>(TestString.length());

    EXPECT_TRUE(
        WasiFdRead.run(CallFrame,
                       std::initializer_list<WasmEdge::ValVariant>{
                           UINT32_C(0), IOVecPtr, UINT32_C(1), NReadPtr},
                       Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    EXPECT_EQ(*MemInst.getPointer<const uint32_t *>(NReadPtr),
              TestString.length());

    std::string_view ReadString(MemInst.getPointer<const char *>(BufPtr),
                                TestString.length());
    EXPECT_EQ(ReadString, TestString);

    // Nothing is left to read.
    EXPECT_TRUE(
        WasiFdRead.run(CallFrame,
                       std::initializer_list<WasmEdge::ValVariant>{
                           UINT32_C(0), IOVecPtr, UINT32_C(1), NReadPtr},
                       Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    EXPECT_EQ(*MemInst.getPointer<const uint32_t *>(NReadPtr), UINT32_C(0));

    Cleanup(TestFd);
    Env.fini();
  }

  // Test custom stderr
  {
    const std::string_view TestString = "hello from wasi stderr";
    int TestFd = SetupTestFile("", false);
    ASSERT_NE(TestFd, -1) << "Failed to create test file";
    ASSERT_TRUE(isValidFd(TestFd));

    auto InitResult = Env.initWithFds({}, "test"s, {}, {}, 1, 2, TestFd);
    ASSERT_TRUE(InitResult.has_value())
        << "Failed to initialize WASI with custom fds";

    WasmEdge::Host::WasiFdWrite WasiFdWrite(Env);
    const uint32_t IOVecPtr = 0;
    const uint32_t StrPtr = 16;
    const uint32_t NWrittenPtr = 8;
    writeString(MemInst, TestString, StrPtr);
    auto *IOVec = MemInst.getPointer<__wasi_ciovec_t *>(IOVecPtr);
    IOVec->buf = StrPtr;
    IOVec->buf_len = static_cast<__wasi_size_t>(TestString.length());

    EXPECT_TRUE(
        WasiFdWrite.run(CallFrame,
                        std::initializer_list<WasmEdge::ValVariant>{
                            UINT32_C(2), IOVecPtr, UINT32_C(1), NWrittenPtr},
                        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    EXPECT_EQ(*MemInst.getPointer<const uint32_t *>(NWrittenPtr),
              TestString.length());

    flushFd(TestFd);
    closeFd(TestFd);
    VerifyFileContent(TestString);
    Env.fini();
  }

  // Test invalid custom stdout
  {
    const int32_t InvalidFd = -1;
    auto InitResult = Env.initWithFds({}, "test"s, {}, {}, 0, InvalidFd, 2);
    EXPECT_FALSE(InitResult.has_value())
        << "Should fail to initialize with invalid stdout fd";
  }

  // Test invalid custom stdin
  {
    const int32_t InvalidFd = -1;
    auto InitResult = Env.initWithFds({}, "test"s, {}, {}, InvalidFd, 1, 2);
    EXPECT_FALSE(InitResult.has_value())
        << "Should fail to initialize with invalid stdin fd";
  }

  // Test invalid custom stderr
  {
    const int32_t InvalidFd = -1;
    auto InitResult = Env.initWithFds({}, "test"s, {}, {}, 0, 1, InvalidFd);
    EXPECT_FALSE(InitResult.has_value())
        << "Should fail to initialize with invalid stderr fd";
  }
}

#if !WASMEDGE_OS_WINDOWS
TEST(WasiTest, PollOneoffReuseAfterEmptyPoll) {
  WasmEdge::Host::WASI::Environ Env;
  WasmEdge::Runtime::Instance::ModuleInstance Mod("");
  Mod.addHostMemory(
      "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                    WasmEdge::AST::MemoryType(1)));
  auto *MemInstPtr = Mod.findMemoryExports("memory");
  ASSERT_TRUE(MemInstPtr != nullptr);
  auto &MemInst = *MemInstPtr;
  WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

  std::array<WasmEdge::ValVariant, 1> Errno;
  int PipeFds[2];
  ASSERT_EQ(::pipe(PipeFds), 0);
  ASSERT_TRUE(Env.initWithFds({}, "test"s, {}, {}, PipeFds[0], 1, 2));

  WasmEdge::Host::WasiPollOneoff<WasmEdge::Host::WASI::TriggerType::Level>
      WasiPollOneoff(Env);

  const uint32_t NEventsPtr = 0;
  const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
  const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * 2;

  auto PollReadTimeout = [&]() {
    const uint32_t Count = 2;
    auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
    Subscriptions[0].userdata = WasmEdge::EndianValue(0x1010101010101010).le();
    Subscriptions[0].u.tag =
        WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le();
    Subscriptions[0].u.u.fd_read.file_descriptor =
        WasmEdge::EndianValue<__wasi_fd_t>(0).le();
    Subscriptions[1].userdata = WasmEdge::EndianValue(0x2020202020202020).le();
    Subscriptions[1].u.tag = WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
    Subscriptions[1].u.u.clock.id =
        WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
    Subscriptions[1].u.u.clock.timeout =
        WasmEdge::EndianValue(
            std::chrono::nanoseconds(std::chrono::milliseconds(100)).count())
            .le();
    Subscriptions[1].u.u.clock.precision = WasmEdge::EndianValue(1).le();
    Subscriptions[1].u.u.clock.flags =
        WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
    EXPECT_TRUE(WasiPollOneoff.run(CallFrame,
                                   std::initializer_list<WasmEdge::ValVariant>{
                                       InPtr, OutPtr, Count, NEventsPtr},
                                   Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    __wasi_size_t NEvents;
    EXPECT_TRUE(MemInst.loadValue(NEvents, NEventsPtr));
    EXPECT_EQ(NEvents, 1);
    auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
    EXPECT_EQ(Events[0].type,
              WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le());
    EXPECT_EQ(Events[0].error, __WASI_ERRNO_SUCCESS);
    EXPECT_EQ(Events[0].userdata,
              WasmEdge::EndianValue(0x2020202020202020).le());
  };

  // poll read and 100 milliseconds, expect timeout
  PollReadTimeout();

  // poll nothing, only the reuse of the poller after it is checked
  EXPECT_TRUE(WasiPollOneoff.run(CallFrame,
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     InPtr, OutPtr, UINT32_C(0), NEventsPtr},
                                 Errno));

  // poll read and 100 milliseconds again on the reused poller, expect timeout
  PollReadTimeout();

  Env.fini();
  closeFd(PipeFds[0]);
  closeFd(PipeFds[1]);
}

TEST(WasiTest, PollOneoffFailedSubscriptionNoBlock) {
  WasmEdge::Host::WASI::Environ Env;
  WasmEdge::Runtime::Instance::ModuleInstance Mod("");
  Mod.addHostMemory(
      "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                    WasmEdge::AST::MemoryType(1)));
  auto *MemInstPtr = Mod.findMemoryExports("memory");
  ASSERT_TRUE(MemInstPtr != nullptr);
  auto &MemInst = *MemInstPtr;
  WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

  std::array<WasmEdge::ValVariant, 1> Errno;
  int PipeFds[2];
  ASSERT_EQ(::pipe(PipeFds), 0);
  ASSERT_TRUE(Env.initWithFds({}, "test"s, {}, {}, PipeFds[0], 1, 2));

  WasmEdge::Host::WasiPollOneoff<WasmEdge::Host::WASI::TriggerType::Level>
      WasiPollOneoff(Env);

  const uint32_t NEventsPtr = 0;
  const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
  const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * 2;
  const __wasi_fd_t BadFd = 100;

  auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
  Subscriptions[0].userdata = WasmEdge::EndianValue(0x1010101010101010).le();
  Subscriptions[0].u.tag = WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le();
  Subscriptions[0].u.u.fd_read.file_descriptor =
      WasmEdge::EndianValue(BadFd).le();
  Subscriptions[1].userdata = WasmEdge::EndianValue(0x2020202020202020).le();
  Subscriptions[1].u.tag = WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le();
  Subscriptions[1].u.u.fd_read.file_descriptor =
      WasmEdge::EndianValue<__wasi_fd_t>(0).le();

  struct sigaction Action = {};
  struct sigaction OldAction = {};
  Action.sa_handler = [](int) {};
  sigemptyset(&Action.sa_mask);
  ASSERT_EQ(::sigaction(SIGUSR1, &Action, &OldAction), 0);

  // run poll_oneoff on another thread, expect it to return within 2 seconds,
  // and interrupt a blocked wait with signals, aborting if it never returns
  auto PollWithoutBlocking = [&](uint32_t Count) {
    std::promise<void> Returned;
    auto ReturnedFuture = Returned.get_future();
    std::thread Poll([&]() {
      sigset_t Set;
      sigemptyset(&Set);
      sigaddset(&Set, SIGUSR1);
      ::pthread_sigmask(SIG_UNBLOCK, &Set, nullptr);
      EXPECT_TRUE(
          WasiPollOneoff.run(CallFrame,
                             std::initializer_list<WasmEdge::ValVariant>{
                                 InPtr, OutPtr, Count, NEventsPtr},
                             Errno));
      Returned.set_value();
    });
    const bool Blocked = ReturnedFuture.wait_for(std::chrono::seconds(2)) !=
                         std::future_status::ready;
    EXPECT_FALSE(Blocked);
    for (int I = 0;
         I < 200 && ReturnedFuture.wait_for(10ms) != std::future_status::ready;
         ++I) {
      ::pthread_kill(Poll.native_handle(), SIGUSR1);
    }
    if (ReturnedFuture.wait_for(0ms) != std::future_status::ready) {
      GTEST_LOG_(FATAL) << "poll_oneoff did not return";
    }
    Poll.join();
    return !Blocked;
  };
  auto ExpectBadFdEvent = [&](__wasi_size_t ExpectedCount) {
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    __wasi_size_t NEvents;
    ASSERT_TRUE(MemInst.loadValue(NEvents, NEventsPtr));
    ASSERT_EQ(NEvents, ExpectedCount);
    auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
    EXPECT_EQ(Events[0].type,
              WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le());
    EXPECT_EQ(Events[0].error, __WASI_ERRNO_BADF);
    EXPECT_EQ(Events[0].userdata,
              WasmEdge::EndianValue(0x1010101010101010).le());
  };

  // poll a bad fd and an idle pipe, expect only the error without blocking
  if (PollWithoutBlocking(2)) {
    ExpectBadFdEvent(1);
  }

  // poll a bad fd only, expect the error without blocking
  if (PollWithoutBlocking(1)) {
    ExpectBadFdEvent(1);
  }

  // poll a bad fd and a ready pipe, expect both results
  ASSERT_EQ(::write(PipeFds[1], "x", 1), 1);
  if (PollWithoutBlocking(2)) {
    ExpectBadFdEvent(2);
    auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
    EXPECT_EQ(Events[1].type,
              WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le());
    EXPECT_EQ(Events[1].error, __WASI_ERRNO_SUCCESS);
    EXPECT_EQ(Events[1].userdata,
              WasmEdge::EndianValue(0x2020202020202020).le());
  }

  EXPECT_EQ(::sigaction(SIGUSR1, &OldAction, nullptr), 0);
  Env.fini();
  closeFd(PipeFds[0]);
  closeFd(PipeFds[1]);
}

TEST(WasiTest, PollOneoffReuseAfterFailedModify) {
  WasmEdge::Host::WASI::Environ Env;
  WasmEdge::Runtime::Instance::ModuleInstance Mod("");
  Mod.addHostMemory(
      "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                    WasmEdge::AST::MemoryType(1)));
  auto *MemInstPtr = Mod.findMemoryExports("memory");
  ASSERT_TRUE(MemInstPtr != nullptr);
  auto &MemInst = *MemInstPtr;
  WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

  std::array<WasmEdge::ValVariant, 1> Errno;
  int PipeFds[2];
  int OtherPipeFds[2];
  ASSERT_EQ(::pipe(PipeFds), 0);
  ASSERT_EQ(::pipe(OtherPipeFds), 0);
  ASSERT_TRUE(Env.initWithFds({}, "test"s, {}, {}, PipeFds[0], 1, 2));

  WasmEdge::Host::WasiPollOneoff<WasmEdge::Host::WASI::TriggerType::Level>
      WasiPollOneoff(Env);

  const uint32_t NEventsPtr = 0;
  const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
  const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * 2;

  auto PollReadAndClock = [&](uint32_t Count) {
    auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
    Subscriptions[0].userdata = WasmEdge::EndianValue(0x1010101010101010).le();
    Subscriptions[0].u.tag =
        WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le();
    Subscriptions[0].u.u.fd_read.file_descriptor =
        WasmEdge::EndianValue<__wasi_fd_t>(0).le();
    Subscriptions[1].userdata = WasmEdge::EndianValue(0x2020202020202020).le();
    Subscriptions[1].u.tag = WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
    Subscriptions[1].u.u.clock.id =
        WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
    Subscriptions[1].u.u.clock.timeout =
        WasmEdge::EndianValue(
            std::chrono::nanoseconds(std::chrono::milliseconds(100)).count())
            .le();
    Subscriptions[1].u.u.clock.precision = WasmEdge::EndianValue(1).le();
    Subscriptions[1].u.u.clock.flags =
        WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
    EXPECT_TRUE(WasiPollOneoff.run(CallFrame,
                                   std::initializer_list<WasmEdge::ValVariant>{
                                       InPtr, OutPtr, Count, NEventsPtr},
                                   Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    __wasi_size_t NEvents;
    ASSERT_TRUE(MemInst.loadValue(NEvents, NEventsPtr));
    ASSERT_EQ(NEvents, 1);
  };
  auto PollClock = [&]() {
    auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
    Subscriptions[0].userdata = WasmEdge::EndianValue(0x2020202020202020).le();
    Subscriptions[0].u.tag = WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
    Subscriptions[0].u.u.clock.id =
        WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
    Subscriptions[0].u.u.clock.timeout =
        WasmEdge::EndianValue(
            std::chrono::nanoseconds(std::chrono::milliseconds(10)).count())
            .le();
    Subscriptions[0].u.u.clock.precision = WasmEdge::EndianValue(1).le();
    Subscriptions[0].u.u.clock.flags =
        WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();
    EXPECT_TRUE(WasiPollOneoff.run(CallFrame,
                                   std::initializer_list<WasmEdge::ValVariant>{
                                       InPtr, OutPtr, UINT32_C(1), NEventsPtr},
                                   Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    __wasi_size_t NEvents;
    ASSERT_TRUE(MemInst.loadValue(NEvents, NEventsPtr));
    ASSERT_EQ(NEvents, 1);
  };
  auto ExpectTimeout = [&]() {
    auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
    EXPECT_EQ(Events[0].type,
              WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le());
    EXPECT_EQ(Events[0].error, __WASI_ERRNO_SUCCESS);
  };

  // poll read and 100 milliseconds, expect timeout
  PollReadAndClock(2);
  ExpectTimeout();

  // replace the open file behind the fd, and keep the replaced open file
  // readable through another fd
  const int KeptFd = ::dup(PipeFds[0]);
  ASSERT_GE(KeptFd, 0);
  ASSERT_EQ(::dup2(OtherPipeFds[0], PipeFds[0]), PipeFds[0]);
  ASSERT_EQ(::write(PipeFds[1], "x", 1), 1);

  // poll read and 100 milliseconds, expect timeout without an event from the
  // replaced open file
  PollReadAndClock(2);
  ExpectTimeout();

  // poll read and 100 milliseconds again, expect timeout
  PollReadAndClock(2);
  ExpectTimeout();

  // poll read on the new open file, expect readable
  ASSERT_EQ(::write(OtherPipeFds[1], "x", 1), 1);
  PollReadAndClock(1);
  {
    auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
    EXPECT_EQ(Events[0].type,
              WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le());
    EXPECT_EQ(Events[0].error, __WASI_ERRNO_SUCCESS);
  }
  char Buffer;
  ASSERT_EQ(::read(OtherPipeFds[0], &Buffer, 1), 1);

  // put the readable replaced open file back behind the fd, and register it
  ASSERT_EQ(::dup2(KeptFd, PipeFds[0]), PipeFds[0]);
  PollReadAndClock(1);
  {
    auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
    EXPECT_EQ(Events[0].type,
              WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le());
    EXPECT_EQ(Events[0].error, __WASI_ERRNO_SUCCESS);
  }

  // replace the open file behind the fd again, and poll only a clock in the
  // next round, so the fd is not subscribed when its registration is removed
  ASSERT_EQ(::dup2(OtherPipeFds[0], PipeFds[0]), PipeFds[0]);
  PollClock();
  ExpectTimeout();

  // poll read and 100 milliseconds, expect timeout without an event from the
  // replaced open file, which is still readable
  PollReadAndClock(2);
  ExpectTimeout();

  Env.fini();
  closeFd(KeptFd);
  closeFd(PipeFds[0]);
  closeFd(PipeFds[1]);
  closeFd(OtherPipeFds[0]);
  closeFd(OtherPipeFds[1]);
}
#endif

#if WASMEDGE_OS_LINUX
namespace {
using WasmEdge::Host::WASI::FdHolder;
using WasmEdge::Host::WASI::TriggerType;

/// Polls the host fds behind the guest stdin and stdout.
template <TriggerType Trigger> class StdioPoller {
public:
  /// The type, error, flags, and nbytes of an event.
  using Result = std::tuple<uint32_t, uint32_t, uint32_t, uint64_t>;

  StdioPoller(int StdInFd, int StdOutFd) : Mod(""), CallFrame(nullptr, &Mod) {
    Mod.addHostMemory(
        "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                      WasmEdge::AST::MemoryType(1)));
    MemInst = Mod.findMemoryExports("memory");
    EXPECT_TRUE(Env.initWithFds({}, "test"s, {}, {}, StdInFd, StdOutFd, 2));
  }
  ~StdioPoller() { Env.fini(); }

  /// Polls stdin for reading and/or stdout for writing, with a clock as a
  /// deadline.
  std::vector<Result> poll(bool Read, bool Write,
                           std::chrono::nanoseconds Timeout = 5s) {
    const uint32_t NEventsPtr = 0;
    const uint32_t InPtr = 64;
    const uint32_t OutPtr = 512;
    auto Subscriptions = MemInst->getSpan<__wasi_subscription_t>(InPtr, 3);
    std::fill(Subscriptions.begin(), Subscriptions.end(),
              __wasi_subscription_t{});
    // Fill the events, so that a field that is not written is not zero.
    std::fill_n(MemInst->getPointer<uint8_t *>(OutPtr),
                sizeof(__wasi_event_t) * 3, UINT8_C(0xa5));
    uint32_t Count = 0;
    for (const auto Type : {__WASI_EVENTTYPE_FD_READ, __WASI_EVENTTYPE_FD_WRITE,
                            __WASI_EVENTTYPE_CLOCK}) {
      if ((Type == __WASI_EVENTTYPE_FD_READ && !Read) ||
          (Type == __WASI_EVENTTYPE_FD_WRITE && !Write)) {
        continue;
      }
      auto &Subscription = Subscriptions[Count++];
      Subscription.userdata = WasmEdge::EndianValue(UserData + Type).le();
      Subscription.u.tag = WasmEdge::EndianValue(Type).le();
      if (Type == __WASI_EVENTTYPE_CLOCK) {
        Subscription.u.u.clock.id =
            WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
        Subscription.u.u.clock.timeout =
            WasmEdge::EndianValue<__wasi_timestamp_t>(Timeout.count()).le();
      } else {
        Subscription.u.u.fd_read.file_descriptor =
            WasmEdge::EndianValue<__wasi_fd_t>(
                Type == __WASI_EVENTTYPE_FD_READ ? 0 : 1)
                .le();
      }
    }

    std::array<WasmEdge::ValVariant, 1> Errno;
    EXPECT_TRUE(WasiPollOneoff.run(CallFrame,
                                   std::initializer_list<WasmEdge::ValVariant>{
                                       InPtr, OutPtr, Count, NEventsPtr},
                                   Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    __wasi_size_t NEvents = 0;
    EXPECT_TRUE(MemInst->loadValue(NEvents, NEventsPtr));
    std::vector<Result> Results;
    for (const auto &Event :
         MemInst->getSpan<const __wasi_event_t>(OutPtr, NEvents)) {
      const auto Type = WasmEdge::EndianValue(Event.type).le();
      EXPECT_EQ(WasmEdge::EndianValue(Event.userdata).le(), UserData + Type);
      const bool IsClock = Type == __WASI_EVENTTYPE_CLOCK;
      Results.emplace_back(
          Type, WasmEdge::EndianValue(Event.error).le(),
          IsClock ? 0 : WasmEdge::EndianValue(Event.fd_readwrite.flags).le(),
          IsClock ? 0 : WasmEdge::EndianValue(Event.fd_readwrite.nbytes).le());
    }
    return Results;
  }

private:
  static constexpr __wasi_userdata_t UserData = UINT64_C(0x1010101010101010);
  WasmEdge::Host::WASI::Environ Env;
  WasmEdge::Runtime::Instance::ModuleInstance Mod;
  WasmEdge::Runtime::CallingFrame CallFrame;
  WasmEdge::Runtime::Instance::MemoryInstance *MemInst = nullptr;
  WasmEdge::Host::WasiPollOneoff<Trigger> WasiPollOneoff{Env};
};

testing::AssertionResult sysFailure(const char *Call) {
  return testing::AssertionFailure() << Call << ": " << std::strerror(errno);
}

testing::AssertionResult openPipe(FdHolder &Reader, FdHolder &Writer) {
  int Fds[2];
  if (::pipe(Fds) != 0) {
    return sysFailure("pipe");
  }
  Reader.emplace(Fds[0]);
  Writer.emplace(Fds[1]);
  return testing::AssertionSuccess();
}

/// Opens an IPv4 socket bound to a free loopback port.
testing::AssertionResult openInet(int Type, FdHolder &Socket,
                                  sockaddr_in &Address) {
  Address = {};
  Address.sin_family = AF_INET;
  Address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t Length = sizeof(Address);
  auto *AddressPtr = reinterpret_cast<sockaddr *>(&Address);
  Socket.emplace(::socket(AF_INET, Type, 0));
  if (!Socket.ok() || ::bind(Socket.Fd, AddressPtr, Length) != 0 ||
      ::getsockname(Socket.Fd, AddressPtr, &Length) != 0) {
    return sysFailure("open an IPv4 socket");
  }
  return testing::AssertionSuccess();
}

testing::AssertionResult connectInet(const FdHolder &Socket,
                                     const sockaddr_in &Address) {
  if (::connect(Socket.Fd, reinterpret_cast<const sockaddr *>(&Address),
                sizeof(Address)) != 0) {
    return sysFailure("connect");
  }
  return testing::AssertionSuccess();
}

testing::AssertionResult openTcpPair(FdHolder &Local, FdHolder &Peer) {
  FdHolder Listener;
  sockaddr_in Address, LocalAddress;
  if (auto Res = openInet(SOCK_STREAM, Listener, Address); !Res) {
    return Res;
  }
  if (::listen(Listener.Fd, 1) != 0) {
    return sysFailure("listen");
  }
  if (auto Res = openInet(SOCK_STREAM, Local, LocalAddress); !Res) {
    return Res;
  }
  if (auto Res = connectInet(Local, Address); !Res) {
    return Res;
  }
  Peer.emplace(::accept(Listener.Fd, nullptr, nullptr));
  return Peer.ok() ? testing::AssertionSuccess() : sysFailure("accept");
}

/// Writes until the fd has no space left.
testing::AssertionResult fill(const FdHolder &Holder) {
  const int Flags = ::fcntl(Holder.Fd, F_GETFL);
  if (Flags < 0 || ::fcntl(Holder.Fd, F_SETFL, Flags | O_NONBLOCK) != 0) {
    return sysFailure("fcntl");
  }
  const std::array<char, 4096> Data{};
  while (::write(Holder.Fd, Data.data(), Data.size()) > 0) {
  }
  return errno == EAGAIN ? testing::AssertionSuccess() : sysFailure("write");
}

/// Waits up to 5 seconds until the kernel reports exactly these events.
testing::AssertionResult waitForEvents(const FdHolder &Holder, short Requested,
                                       short Expected) {
  const auto Deadline = std::chrono::steady_clock::now() + 5s;
  pollfd PollFd{Holder.Fd, Requested, 0};
  do {
    if (::poll(&PollFd, 1, 0) < 0 && errno != EINTR) {
      return sysFailure("poll");
    }
    if (PollFd.revents == Expected) {
      return testing::AssertionSuccess();
    }
    std::this_thread::sleep_for(1ms);
  } while (std::chrono::steady_clock::now() < Deadline);
  return testing::AssertionFailure()
         << "fd " << Holder.Fd << " requested " << Requested << " expected "
         << Expected << " got " << PollFd.revents << " after 5 seconds";
}

template <TriggerType Trigger> void testPollErrorEvent() {
  SCOPED_TRACE(Trigger == TriggerType::Edge ? "edge trigger" : "level trigger");
  using Poller = StdioPoller<Trigger>;
  using Results = std::vector<typename Poller::Result>;
  const uint32_t Hangup = __WASI_EVENTRWFLAGS_FD_READWRITE_HANGUP;
  const typename Poller::Result ReadError{__WASI_EVENTTYPE_FD_READ,
                                          __WASI_ERRNO_IO, 0, 0};
  const typename Poller::Result WriteError{__WASI_EVENTTYPE_FD_WRITE,
                                           __WASI_ERRNO_IO, 0, 0};

  // full pipe whose reader closed, expect an error on each subscription
  {
    FdHolder Reader, Writer, OtherReader, OtherWriter;
    ASSERT_TRUE(openPipe(Reader, Writer));
    ASSERT_TRUE(openPipe(OtherReader, OtherWriter));
    ASSERT_TRUE(fill(Writer));
    Reader.reset();
    ASSERT_TRUE(waitForEvents(Writer, POLLOUT, POLLERR));
    Poller P(Writer.Fd, Writer.Fd);
    EXPECT_EQ(P.poll(false, true), Results{WriteError});
    EXPECT_EQ(P.poll(true, true), (Results{ReadError, WriteError}));
    EXPECT_EQ(P.poll(true, true), (Results{ReadError, WriteError}));
    EXPECT_EQ(P.poll(true, false), Results{ReadError});

    // replace the open file behind the fd, expect the rebuilt poller to report
    // the new pipe as writable
    const FdHolder Kept(::dup(Writer.Fd));
    ASSERT_TRUE(Kept.ok()) << std::strerror(errno);
    ASSERT_EQ(::dup2(OtherWriter.Fd, Writer.Fd), Writer.Fd)
        << std::strerror(errno);
    EXPECT_EQ(P.poll(false, true), (Results{{__WASI_EVENTTYPE_FD_WRITE,
                                             __WASI_ERRNO_SUCCESS, 0, 1}}));
  }

  // UDP socket with a refused datagram, expect a read error that keeps the
  // socket error for the guest, then expect the socket to receive. The other
  // socket refuses the datagram because it is connected to itself.
  {
    FdHolder Socket, Other;
    sockaddr_in Address, OtherAddress;
    ASSERT_TRUE(openInet(SOCK_DGRAM, Socket, Address));
    ASSERT_TRUE(openInet(SOCK_DGRAM, Other, OtherAddress));
    ASSERT_TRUE(connectInet(Other, OtherAddress));
    ASSERT_TRUE(connectInet(Socket, OtherAddress));
    ASSERT_EQ(::write(Socket.Fd, "x", 1), 1) << std::strerror(errno);
    ASSERT_TRUE(waitForEvents(Socket, POLLIN, POLLERR));
    Poller P(Socket.Fd, Socket.Fd);
    EXPECT_EQ(P.poll(true, false), Results{ReadError});
    char Data;
    EXPECT_EQ(::recv(Socket.Fd, &Data, 1, MSG_DONTWAIT), -1);
    EXPECT_EQ(errno, ECONNREFUSED);
    ASSERT_TRUE(connectInet(Other, Address));
    ASSERT_EQ(::write(Other.Fd, "abc", 3), 3) << std::strerror(errno);
    ASSERT_TRUE(waitForEvents(Socket, POLLIN, POLLIN));
    EXPECT_EQ(P.poll(true, false), (Results{{__WASI_EVENTTYPE_FD_READ,
                                             __WASI_ERRNO_SUCCESS, 0, 3}}));
  }

  // TCP socket with unread data that the peer reset, expect the data and a
  // hangup
  {
    FdHolder Local, Peer;
    ASSERT_TRUE(openTcpPair(Local, Peer));
    ASSERT_EQ(::write(Peer.Fd, "12345", 5), 5) << std::strerror(errno);
    ASSERT_TRUE(waitForEvents(Local, POLLIN, POLLIN));
    const linger Linger{1, 0};
    ASSERT_EQ(
        ::setsockopt(Peer.Fd, SOL_SOCKET, SO_LINGER, &Linger, sizeof(Linger)),
        0)
        << std::strerror(errno);
    Peer.reset();
    ASSERT_TRUE(waitForEvents(Local, POLLIN, POLLIN | POLLERR | POLLHUP));
    Poller P(Local.Fd, Local.Fd);
    const auto Events = P.poll(true, true);
    ASSERT_EQ(Events.size(), 2U);
    EXPECT_EQ(Events[0],
              (typename Poller::Result{__WASI_EVENTTYPE_FD_READ,
                                       __WASI_ERRNO_SUCCESS, Hangup, 5}));
    const auto [Type, Error, Flags, NBytes] = Events[1];
    EXPECT_EQ(Type, static_cast<uint32_t>(__WASI_EVENTTYPE_FD_WRITE));
    EXPECT_EQ(Error, static_cast<uint32_t>(__WASI_ERRNO_SUCCESS));
    EXPECT_EQ(Flags, Hangup);
  }

  // empty pipe whose writer closed, expect a hangup
  {
    FdHolder Reader, Writer;
    ASSERT_TRUE(openPipe(Reader, Writer));
    Writer.reset();
    Poller P(Reader.Fd, 1);
    EXPECT_EQ(
        P.poll(true, false),
        (Results{{__WASI_EVENTTYPE_FD_READ, __WASI_ERRNO_SUCCESS, Hangup, 0}}));
  }
}

template <TriggerType Trigger> void testPollPeerHalfClose(int Family) {
  SCOPED_TRACE(Trigger == TriggerType::Edge ? "edge trigger" : "level trigger");
  SCOPED_TRACE(Family == AF_UNIX ? "Unix socket" : "TCP socket");
  using Poller = StdioPoller<Trigger>;
  using Results = std::vector<typename Poller::Result>;
  const Results Timeout{{__WASI_EVENTTYPE_CLOCK, __WASI_ERRNO_SUCCESS, 0, 0}};
  const Results EndOfFile{
      {__WASI_EVENTTYPE_FD_READ, __WASI_ERRNO_SUCCESS, 0, 0}};
  auto Open = [Family](FdHolder &Local, FdHolder &Peer) {
    if (Family == AF_UNIX) {
      int Fds[2];
      ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, Fds), 0)
          << std::strerror(errno);
      Local.emplace(Fds[0]);
      Peer.emplace(Fds[1]);
    } else {
      ASSERT_TRUE(openTcpPair(Local, Peer));
    }
    ASSERT_TRUE(fill(Local));
    ASSERT_EQ(::shutdown(Peer.Fd, SHUT_WR), 0) << std::strerror(errno);
    ASSERT_TRUE(waitForEvents(Local, POLLIN | POLLOUT, POLLIN));
  };

  // full socket, expect a write to wait and a read to report the end of file
  FdHolder Local, Peer, OtherLocal, OtherPeer;
  ASSERT_NO_FATAL_FAILURE(Open(Local, Peer));
  ASSERT_NO_FATAL_FAILURE(Open(OtherLocal, OtherPeer));
  Poller P(Local.Fd, Local.Fd);
  EXPECT_EQ(P.poll(false, true, 50ms), Timeout);
  EXPECT_EQ(P.poll(true, true), EndOfFile);
  EXPECT_EQ(P.poll(false, true, 50ms), Timeout);

  // replace the open file behind the fd, expect the same from the rebuilt
  // poller
  const FdHolder Kept(::dup(Local.Fd));
  ASSERT_TRUE(Kept.ok()) << std::strerror(errno);
  ASSERT_EQ(::dup2(OtherLocal.Fd, Local.Fd), Local.Fd) << std::strerror(errno);
  EXPECT_EQ(P.poll(false, true, 50ms), Timeout);
  EXPECT_EQ(P.poll(true, true), EndOfFile);
}
} // namespace

TEST(WasiTest, PollOneoffErrorEvent) {
  // Test poll_oneoff when the kernel reports an error or a hangup.
  //
  // 1. Full pipe whose reader closed, then replaced by another pipe.
  // 2. UDP socket with a refused datagram, then reused.
  // 3. TCP socket with unread data that the peer reset.
  // 4. Empty pipe whose writer closed.
  testPollErrorEvent<TriggerType::Level>();
  testPollErrorEvent<TriggerType::Edge>();
}

TEST(WasiTest, PollOneoffPeerHalfClose) {
  // Test poll_oneoff on a full socket whose peer shut down its write half.
  //
  // 1. TCP socket.
  // 2. Unix socket.
  for (const int Family : {AF_INET, AF_UNIX}) {
    testPollPeerHalfClose<TriggerType::Level>(Family);
    testPollPeerHalfClose<TriggerType::Edge>(Family);
  }
}

TEST(WasiTest, PollOneoffInterruptedWait) {
  WasmEdge::Host::WASI::Environ Env;
  WasmEdge::Runtime::Instance::ModuleInstance Mod("");
  Mod.addHostMemory(
      "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                    WasmEdge::AST::MemoryType(1)));
  auto *MemInstPtr = Mod.findMemoryExports("memory");
  ASSERT_TRUE(MemInstPtr != nullptr);
  auto &MemInst = *MemInstPtr;
  WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

  std::array<WasmEdge::ValVariant, 1> Errno;
  int PipeFds[2];
  ASSERT_EQ(::pipe(PipeFds), 0);
  ASSERT_TRUE(Env.initWithFds({}, "test"s, {}, {}, PipeFds[0], 1, 2));

  WasmEdge::Host::WasiPollOneoff<WasmEdge::Host::WASI::TriggerType::Level>
      WasiPollOneoff(Env);

  struct sigaction Action = {};
  struct sigaction OldAction = {};
  Action.sa_handler = [](int) {};
  Action.sa_flags = SA_RESTART;
  ::sigemptyset(&Action.sa_mask);
  ASSERT_EQ(::sigaction(SIGUSR1, &Action, &OldAction), 0);

  const uint32_t NEventsPtr = 0;
  const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
  const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t) * 2;
  auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
  Subscriptions[0].userdata = WasmEdge::EndianValue(0x1010101010101010).le();
  Subscriptions[0].u.tag = WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le();
  Subscriptions[0].u.u.fd_read.file_descriptor =
      WasmEdge::EndianValue<__wasi_fd_t>(0).le();
  Subscriptions[1].userdata = WasmEdge::EndianValue(0x2020202020202020).le();
  Subscriptions[1].u.tag = WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le();
  Subscriptions[1].u.u.clock.id =
      WasmEdge::EndianValue(__WASI_CLOCKID_MONOTONIC).le();
  Subscriptions[1].u.u.clock.timeout =
      WasmEdge::EndianValue(
          std::chrono::nanoseconds(std::chrono::milliseconds(300)).count())
          .le();
  Subscriptions[1].u.u.clock.precision = WasmEdge::EndianValue(1).le();
  Subscriptions[1].u.u.clock.flags =
      WasmEdge::EndianValue(static_cast<__wasi_subclockflags_t>(0)).le();

  // poll read on an empty pipe and 300 milliseconds, interrupt the wait with a
  // signal, the timer ends the wait if no signal interrupts it
  std::atomic<bool> Done = false;
  std::thread Poll([&]() {
    sigset_t Set;
    ::sigemptyset(&Set);
    ::sigaddset(&Set, SIGUSR1);
    ::pthread_sigmask(SIG_UNBLOCK, &Set, nullptr);
    EXPECT_TRUE(WasiPollOneoff.run(CallFrame,
                                   std::initializer_list<WasmEdge::ValVariant>{
                                       InPtr, OutPtr, UINT32_C(2), NEventsPtr},
                                   Errno));
    Done = true;
  });
  for (int I = 0; !Done && I < 1000; ++I) {
    ::pthread_kill(Poll.native_handle(), SIGUSR1);
    std::this_thread::sleep_for(10ms);
  }
  Poll.join();
  EXPECT_EQ(::sigaction(SIGUSR1, &OldAction, nullptr), 0);

  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
  __wasi_size_t NEvents;
  EXPECT_TRUE(MemInst.loadValue(NEvents, NEventsPtr));
  ASSERT_EQ(NEvents, 2);
  auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
  EXPECT_EQ(Events[0].type,
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le());
  EXPECT_EQ(Events[0].error, __WASI_ERRNO_INTR);
  EXPECT_EQ(Events[0].userdata, WasmEdge::EndianValue(0x1010101010101010).le());
  EXPECT_EQ(Events[1].type, WasmEdge::EndianValue(__WASI_EVENTTYPE_CLOCK).le());
  EXPECT_EQ(Events[1].error, __WASI_ERRNO_INTR);
  EXPECT_EQ(Events[1].userdata, WasmEdge::EndianValue(0x2020202020202020).le());

  // let the timer of the interrupted round expire, then poll read on a ready
  // pipe with the same poller, expect only the read event
  std::this_thread::sleep_for(400ms);
  ASSERT_EQ(::write(PipeFds[1], "x", 1), 1);
  EXPECT_TRUE(WasiPollOneoff.run(CallFrame,
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     InPtr, OutPtr, UINT32_C(1), NEventsPtr},
                                 Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
  EXPECT_TRUE(MemInst.loadValue(NEvents, NEventsPtr));
  ASSERT_EQ(NEvents, 1);
  EXPECT_EQ(Events[0].type,
            WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_READ).le());
  EXPECT_EQ(Events[0].error, __WASI_ERRNO_SUCCESS);
  EXPECT_EQ(Events[0].userdata, WasmEdge::EndianValue(0x1010101010101010).le());

  Env.fini();
  closeFd(PipeFds[0]);
  closeFd(PipeFds[1]);
}

TEST(WasiTest, PollOneoffWriteReuseAfterFailedModify) {
  WasmEdge::Host::WASI::Environ Env;
  WasmEdge::Runtime::Instance::ModuleInstance Mod("");
  Mod.addHostMemory(
      "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                    WasmEdge::AST::MemoryType(1)));
  auto *MemInstPtr = Mod.findMemoryExports("memory");
  ASSERT_TRUE(MemInstPtr != nullptr);
  auto &MemInst = *MemInstPtr;
  WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

  std::array<WasmEdge::ValVariant, 1> Errno;
  int PipeFds[2];
  int OtherPipeFds[2];
  ASSERT_EQ(::pipe(PipeFds), 0);
  ASSERT_EQ(::pipe(OtherPipeFds), 0);
  ASSERT_TRUE(Env.initWithFds({}, "test"s, {}, {}, 0, PipeFds[1], 2));

  WasmEdge::Host::WasiPollOneoff<WasmEdge::Host::WASI::TriggerType::Level>
      WasiPollOneoff(Env);

  const uint32_t NEventsPtr = 0;
  const uint32_t InPtr = NEventsPtr + sizeof(__wasi_size_t) * 2;
  const uint32_t OutPtr = InPtr + sizeof(__wasi_subscription_t);

  auto PollWrite = [&](__wasi_errno_t Expected) {
    const uint32_t Count = 1;
    auto Subscriptions = MemInst.getPointer<__wasi_subscription_t *>(InPtr);
    Subscriptions[0].userdata = WasmEdge::EndianValue(0x1010101010101010).le();
    Subscriptions[0].u.tag =
        WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le();
    Subscriptions[0].u.u.fd_write.file_descriptor =
        WasmEdge::EndianValue<__wasi_fd_t>(1).le();
    EXPECT_TRUE(WasiPollOneoff.run(CallFrame,
                                   std::initializer_list<WasmEdge::ValVariant>{
                                       InPtr, OutPtr, Count, NEventsPtr},
                                   Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    __wasi_size_t NEvents;
    ASSERT_TRUE(MemInst.loadValue(NEvents, NEventsPtr));
    ASSERT_EQ(NEvents, 1);
    auto Events = MemInst.getPointer<__wasi_event_t *>(OutPtr);
    EXPECT_EQ(Events[0].type,
              WasmEdge::EndianValue(__WASI_EVENTTYPE_FD_WRITE).le());
    EXPECT_EQ(Events[0].error, Expected);
  };

  // poll write on an empty pipe, expect writable
  PollWrite(__WASI_ERRNO_SUCCESS);

  // replace the open file behind the fd, and keep the replaced open file
  // writable through another fd
  const int KeptFd = ::dup(PipeFds[1]);
  ASSERT_GE(KeptFd, 0);
  ASSERT_EQ(::dup2(OtherPipeFds[1], PipeFds[1]), PipeFds[1]);

  // poll write, expect the new open file to be registered and writable
  PollWrite(__WASI_ERRNO_SUCCESS);

  // poll write again, expect writable
  PollWrite(__WASI_ERRNO_SUCCESS);

  Env.fini();
  closeFd(KeptFd);
  closeFd(PipeFds[0]);
  closeFd(PipeFds[1]);
  closeFd(OtherPipeFds[0]);
  closeFd(OtherPipeFds[1]);
}
#endif

GTEST_API_ int main(int argc, char **argv) {
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

TEST(WasiTest, PointerAlignment) {
  WasmEdge::Host::WASI::Environ Env;
  WasmEdge::Runtime::Instance::ModuleInstance Mod("");
  Mod.addHostMemory(
      "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                    WasmEdge::AST::MemoryType(1)));
  auto *MemInstPtr = Mod.findMemoryExports("memory");
  ASSERT_TRUE(MemInstPtr != nullptr);
  auto &MemInst = *MemInstPtr;
  WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);
  std::array<WasmEdge::ValVariant, 1> Errno;

  // CustomFds pointer alignment tests
  const fs::path TempPath = WasmEdge::u8path("wasi_custom_fd_test.tmp");

  // Test WasiFdFdstatGet alignment checks
  {
    Env.init({}, "test"s, {}, {});
    WasmEdge::Host::WasiFdFdstatGet WasiFdFdstatGet(Env);
    const uint32_t MisalignedFdStatPtr = alignof(__wasi_fdstat_t) - 1;
    const uint32_t AlignedFdStatPtr =
        static_cast<uint32_t>(alignof(__wasi_fdstat_t) * 3);

    // Test misaligned FdStatPtr
    auto Res = WasiFdFdstatGet.run(CallFrame,
                                   std::initializer_list<WasmEdge::ValVariant>{
                                       static_cast<int32_t>(0), // stdin fd
                                       MisalignedFdStatPtr},    // misaligned
                                   Errno);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

    writeDummyMemoryContent(MemInst);
    // Test correctly aligned FdStatPtr (should succeed)
    EXPECT_TRUE(WasiFdFdstatGet.run(CallFrame,
                                    std::initializer_list<WasmEdge::ValVariant>{
                                        static_cast<int32_t>(0), // stdin fd
                                        AlignedFdStatPtr},       // aligned
                                    Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    Env.fini();
  }

  // Test WasiFdFilestatGet alignment checks
  {
    Env.init({}, "test"s, {}, {});
    WasmEdge::Host::WasiFdFilestatGet WasiFdFilestatGet(Env);
    const uint32_t MisalignedFilestatPtr = alignof(__wasi_filestat_t) - 1;
    const uint32_t AlignedFilestatPtr =
        static_cast<uint32_t>(alignof(__wasi_filestat_t) * 3);

    // Test misaligned FilestatPtr
    auto Res =
        WasiFdFilestatGet.run(CallFrame,
                              std::initializer_list<WasmEdge::ValVariant>{
                                  static_cast<int32_t>(0), // stdin fd
                                  MisalignedFilestatPtr},  // misaligned
                              Errno);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

    writeDummyMemoryContent(MemInst);
    // Test correctly aligned FilestatPtr (should succeed)
    EXPECT_TRUE(
        WasiFdFilestatGet.run(CallFrame,
                              std::initializer_list<WasmEdge::ValVariant>{
                                  static_cast<int32_t>(0), // stdin fd
                                  AlignedFilestatPtr},     // aligned
                              Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    Env.fini();
  }

  // Test WasiFdPread alignment checks
  {
    Env.init({}, "test"s, {}, {});
    WasmEdge::Host::WasiFdPread WasiFdPread(Env);
    const uint32_t MisalignedIOVsPtr = alignof(__wasi_iovec_t) - 1;
    const uint32_t MisalignedNReadPtr = alignof(__wasi_size_t) - 1;
    const uint32_t AlignedIOVsPtr =
        static_cast<uint32_t>(alignof(__wasi_iovec_t) * 3);
    const uint32_t AlignedNReadPtr =
        static_cast<uint32_t>(alignof(__wasi_size_t) * 4);

    // Test misaligned IOVsPtr
    auto Res = WasiFdPread.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   static_cast<int32_t>(0), // stdin fd
                                   MisalignedIOVsPtr, // misaligned IOVsPtr
                                   static_cast<uint32_t>(1), // IOVsLen
                                   static_cast<uint64_t>(0), // Offset
                                   AlignedNReadPtr},         // aligned NReadPtr
                               Errno);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

    // Test misaligned NReadPtr
    Res = WasiFdPread.run(CallFrame,
                          std::initializer_list<WasmEdge::ValVariant>{
                              static_cast<int32_t>(0),  // stdin fd
                              AlignedIOVsPtr,           // aligned IOVsPtr
                              static_cast<uint32_t>(1), // IOVsLen
                              static_cast<uint64_t>(0), // Offset
                              MisalignedNReadPtr},      // misaligned NReadPtr
                          Errno);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

    writeDummyMemoryContent(MemInst);
    // Test correctly aligned pointers (should pass alignment but may fail on
    // other validation)
    EXPECT_TRUE(WasiFdPread.run(CallFrame,
                                std::initializer_list<WasmEdge::ValVariant>{
                                    static_cast<int32_t>(0),  // stdin fd
                                    AlignedIOVsPtr,           // aligned IOVsPtr
                                    static_cast<uint32_t>(1), // IOVsLen
                                    static_cast<uint64_t>(0), // Offset
                                    AlignedNReadPtr}, // aligned NReadPtr
                                Errno));
    EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    Env.fini();
  }

  // Test WasiFdPrestatGet alignment checks
  {
    Env.init({".:."s}, "test"s, {}, {});
    WasmEdge::Host::WasiFdPrestatGet WasiFdPrestatGet(Env);
    const uint32_t MisalignedPreStatPtr = alignof(__wasi_prestat_t) - 1;
    const uint32_t AlignedPreStatPtr =
        static_cast<uint32_t>(alignof(__wasi_prestat_t) * 2);

    // Test misaligned PreStatPtr
    auto Res = WasiFdPrestatGet.run(CallFrame,
                                    std::initializer_list<WasmEdge::ValVariant>{
                                        static_cast<int32_t>(3), // preopen fd
                                        MisalignedPreStatPtr},   // misaligned
                                    Errno);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

    writeDummyMemoryContent(MemInst);
    // Test correctly aligned PreStatPtr (should succeed)
    EXPECT_TRUE(
        WasiFdPrestatGet.run(CallFrame,
                             std::initializer_list<WasmEdge::ValVariant>{
                                 static_cast<int32_t>(3), // preopen fd
                                 AlignedPreStatPtr},      // aligned
                             Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    Env.fini();
  }

  // Test WasiFdPwrite alignment checks
  {
    Env.init({}, "test"s, {}, {});
    WasmEdge::Host::WasiFdPwrite WasiFdPwrite(Env);
    const uint32_t MisalignedIOVsPtr = alignof(__wasi_ciovec_t) - 1;
    const uint32_t MisalignedNWrittenPtr = alignof(__wasi_size_t) - 1;
    const uint32_t AlignedNWrittenPtr =
        static_cast<uint32_t>(alignof(__wasi_size_t) * 4);
    const uint32_t AlignedIOVsPtr =
        static_cast<uint32_t>(alignof(__wasi_ciovec_t) * 2);

    // Test misaligned IOVsPtr
    auto Res = WasiFdPwrite.run(CallFrame,
                                std::initializer_list<WasmEdge::ValVariant>{
                                    static_cast<int32_t>(1), // stdout fd
                                    MisalignedIOVsPtr, // misaligned IOVsPtr
                                    static_cast<uint32_t>(1), // IOVsLen
                                    static_cast<uint64_t>(0), // Offset
                                    AlignedNWrittenPtr}, // aligned NWrittenPtr
                                Errno);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

    // Test misaligned NWrittenPtr
    Res = WasiFdPwrite.run(CallFrame,
                           std::initializer_list<WasmEdge::ValVariant>{
                               static_cast<int32_t>(1),  // stdout fd
                               AlignedIOVsPtr,           // aligned IOVsPtr
                               static_cast<uint32_t>(1), // IOVsLen
                               static_cast<uint64_t>(0), // Offset
                               MisalignedNWrittenPtr}, // misaligned NWrittenPtr
                           Errno);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

    writeDummyMemoryContent(MemInst);
    // Test correctly aligned pointers (should pass alignment but may fail on
    // other validation)
    EXPECT_TRUE(WasiFdPwrite.run(CallFrame,
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     static_cast<int32_t>(1), // stdout fd
                                     AlignedIOVsPtr,          // aligned IOVsPtr
                                     static_cast<uint32_t>(1), // IOVsLen
                                     static_cast<uint64_t>(0), // Offset
                                     AlignedNWrittenPtr}, // aligned NWrittenPtr
                                 Errno));
    EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    Env.fini();
  }

  // Test WasiFdRead alignment checks
  {
    Env.init({}, "test"s, {}, {});
    WasmEdge::Host::WasiFdRead WasiFdRead(Env);
    const uint32_t MisalignedIOVsPtr = alignof(__wasi_iovec_t) - 1;
    const uint32_t MisalignedNReadPtr = alignof(__wasi_size_t) - 1;
    const uint32_t AlignedIOVsPtr =
        static_cast<uint32_t>(alignof(__wasi_iovec_t) * 4);
    const uint32_t AlignedNReadPtr =
        static_cast<uint32_t>(alignof(__wasi_size_t) * 2);

    // Test misaligned IOVsPtr
    auto Res = WasiFdRead.run(CallFrame,
                              std::initializer_list<WasmEdge::ValVariant>{
                                  static_cast<int32_t>(0), // stdin fd
                                  MisalignedIOVsPtr,       // misaligned IOVsPtr
                                  static_cast<uint32_t>(1), // IOVsLen
                                  AlignedNReadPtr},         // aligned NReadPtr
                              Errno);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

    // Test misaligned NReadPtr
    Res = WasiFdRead.run(CallFrame,
                         std::initializer_list<WasmEdge::ValVariant>{
                             static_cast<int32_t>(0),  // stdin fd
                             AlignedIOVsPtr,           // aligned IOVsPtr
                             static_cast<uint32_t>(1), // IOVsLen
                             MisalignedNReadPtr},      // misaligned NReadPtr
                         Errno);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

    writeDummyMemoryContent(MemInst);
    // Test correctly aligned pointers (should pass alignment but may fail on
    // other validation)
    EXPECT_TRUE(WasiFdRead.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   static_cast<int32_t>(0),  // stdin fd
                                   AlignedIOVsPtr,           // aligned IOVsPtr
                                   static_cast<uint32_t>(1), // IOVsLen
                                   AlignedNReadPtr},         // aligned NReadPtr
                               Errno));
    EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    Env.fini();
  }

  // Test WasiFdReadDir alignment checks
  {
    Env.init({".:."s}, "test"s, {}, {});
    WasmEdge::Host::WasiFdReadDir WasiFdReadDir(Env);
    const uint32_t MisalignedNReadPtr = alignof(__wasi_size_t) - 1;
    const uint32_t AlignedNReadPtr =
        static_cast<uint32_t>(alignof(__wasi_size_t) * 2);

    // Test misaligned NReadPtr
    auto Res = WasiFdReadDir.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            static_cast<int32_t>(3),    // preopen directory fd
            static_cast<uint32_t>(64),  // BufPtr (no alignment requirement)
            static_cast<uint32_t>(256), // BufLen
            static_cast<uint64_t>(0),   // Cookie
            MisalignedNReadPtr},        // misaligned NReadPtr
        Errno);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

    writeDummyMemoryContent(MemInst);
    // Test correctly aligned NReadPtr (should succeed)
    EXPECT_TRUE(WasiFdReadDir.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            static_cast<int32_t>(3),    // preopen directory fd
            static_cast<uint32_t>(64),  // BufPtr (no alignment requirement)
            static_cast<uint32_t>(256), // BufLen
            static_cast<uint64_t>(0),   // Cookie
            AlignedNReadPtr},           // aligned NReadPtr
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    Env.fini();
  }

  // Test WasiFdSeek alignment checks
  {
    Env.init({}, "test"s, {}, {});
    WasmEdge::Host::WasiFdSeek WasiFdSeek(Env);
    const uint32_t MisalignedNewOffsetPtr = alignof(__wasi_filesize_t) - 1;
    const uint32_t AlignedNewOffsetPtr =
        static_cast<uint32_t>(alignof(__wasi_filesize_t) * 4);

    // Test misaligned NewOffsetPtr
    auto Res =
        WasiFdSeek.run(CallFrame,
                       std::initializer_list<WasmEdge::ValVariant>{
                           static_cast<int32_t>(0),                  // stdin fd
                           static_cast<int64_t>(0),                  // Offset
                           static_cast<uint32_t>(__WASI_WHENCE_SET), // Whence
                           MisalignedNewOffsetPtr}, // misaligned NewOffsetPtr
                       Errno);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

    writeDummyMemoryContent(MemInst);
    // Test correctly aligned NewOffsetPtr (should pass alignment but may fail
    // on other validation)
    EXPECT_TRUE(
        WasiFdSeek.run(CallFrame,
                       std::initializer_list<WasmEdge::ValVariant>{
                           static_cast<int32_t>(0),                  // stdin fd
                           static_cast<int64_t>(0),                  // Offset
                           static_cast<uint32_t>(__WASI_WHENCE_SET), // Whence
                           AlignedNewOffsetPtr}, // aligned NewOffsetPtr
                       Errno));
    EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    Env.fini();
  }

  // Test WasiFdTell alignment checks
  {
    Env.init({}, "test"s, {}, {});
    WasmEdge::Host::WasiFdTell WasiFdTell(Env);
    const uint32_t MisalignedOffsetPtr = alignof(__wasi_filesize_t) - 1;
    const uint32_t AlignedOffsetPtr =
        static_cast<uint32_t>(alignof(__wasi_filesize_t) * 2);

    // Test misaligned OffsetPtr
    auto Res = WasiFdTell.run(CallFrame,
                              std::initializer_list<WasmEdge::ValVariant>{
                                  static_cast<int32_t>(0), // stdin fd
                                  MisalignedOffsetPtr}, // misaligned OffsetPtr
                              Errno);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

    writeDummyMemoryContent(MemInst);
    // Test correctly aligned OffsetPtr (should pass alignment but may fail on
    // other validation)
    EXPECT_TRUE(WasiFdTell.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   static_cast<int32_t>(0), // stdin fd
                                   AlignedOffsetPtr},       // aligned OffsetPtr
                               Errno));
    EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    Env.fini();
  }

  // Test WasiFdWrite alignment checks
  {
    Env.init({}, "test"s, {}, {});
    // Declare WasiFdWrite object
    WasmEdge::Host::WasiFdWrite WasiFdWrite(Env);
    const uint32_t MisalignedIOVsPtr = alignof(__wasi_ciovec_t) - 1;
    const uint32_t MisalignedNWrittenPtr = alignof(__wasi_size_t) - 1;
    const uint32_t AlignedIOVsPtr =
        static_cast<uint32_t>(alignof(__wasi_ciovec_t) * 4);
    const uint32_t AlignedNWrittenPtr =
        static_cast<uint32_t>(alignof(__wasi_size_t) * 3);
    writeDummyMemoryContent(MemInst);

    // Test misaligned IOVsPtr
    auto ResIOVsPtr =
        WasiFdWrite.run(CallFrame,
                        std::initializer_list<WasmEdge::ValVariant>{
                            static_cast<uint32_t>(1), // stdout
                            MisalignedIOVsPtr,        // misaligned IOVsPtr
                            static_cast<uint32_t>(1), // IOVsLen
                            AlignedNWrittenPtr},      // aligned NWrittenPtr
                        Errno);
    ASSERT_FALSE(ResIOVsPtr);
    EXPECT_EQ(ResIOVsPtr.error(),
              WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

    writeDummyMemoryContent(MemInst);
    const uint32_t DataPtr = 64;
    const auto TestData = "test"sv;
    // Setup valid IOV structure
    auto *IOVec = MemInst.getPointer<__wasi_ciovec_t *>(AlignedIOVsPtr);
    IOVec->buf = WasmEdge::EndianValue(DataPtr).le();
    IOVec->buf_len =
        WasmEdge::EndianValue(static_cast<__wasi_size_t>(TestData.size())).le();
    writeString(MemInst, TestData, DataPtr);

    // Test misaligned NWrittenPtr
    auto ResNWritten =
        WasiFdWrite.run(CallFrame,
                        std::initializer_list<WasmEdge::ValVariant>{
                            static_cast<uint32_t>(1), // stdout
                            AlignedIOVsPtr,           // aligned IOVsPtr
                            static_cast<uint32_t>(1), // IOVsLen
                            MisalignedNWrittenPtr},   // misaligned NWrittenPtr
                        Errno);
    ASSERT_FALSE(ResNWritten);
    EXPECT_EQ(ResNWritten.error(),
              WasmEdge::ErrCode::Value::UnalignedAtomicAccess);
    Env.fini();
  }

  // Test WasiPathFilestatGet alignment checks
  {
    Env.init({}, "test"s, {}, {});
    WasmEdge::Host::WasiPathFilestatGet WasiPathFilestatGet(Env);
    const uint32_t MisalignedFilestatPtr = alignof(__wasi_filestat_t) - 1;
    const uint32_t AlignedFilestatPtr =
        static_cast<uint32_t>(alignof(__wasi_filestat_t) * 2);

    // Test misaligned FilestatPtr
    auto Res = WasiPathFilestatGet.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            static_cast<int32_t>(0),                                  // fd
            static_cast<uint32_t>(__WASI_LOOKUPFLAGS_SYMLINK_FOLLOW), // flags
            static_cast<uint32_t>(0), // path ptr
            static_cast<uint32_t>(4), // path len
            MisalignedFilestatPtr},   // misaligned FilestatPtr
        Errno);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

    writeDummyMemoryContent(MemInst);
    // Test correctly aligned FilestatPtr (should not fail due to alignment)
    EXPECT_TRUE(WasiPathFilestatGet.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            static_cast<int32_t>(0),                                  // fd
            static_cast<uint32_t>(__WASI_LOOKUPFLAGS_SYMLINK_FOLLOW), // flags
            static_cast<uint32_t>(0), // path ptr
            static_cast<uint32_t>(4), // path len
            AlignedFilestatPtr},      // aligned FilestatPtr
        Errno));
    // Should not be ADDRNOTAVAIL since alignment is correct
    EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    Env.fini();
  }

  // Test WasiPathOpen alignment checks
  {
    Env.init({}, "test"s, {}, {});
    WasmEdge::Host::WasiPathOpen WasiPathOpen(Env);
    const uint32_t MisalignedFdPtr = alignof(__wasi_fd_t) - 1;
    const uint32_t AlignedFdPtr =
        static_cast<uint32_t>(alignof(__wasi_fd_t) * 4);

    // Test misaligned FdPtr
    auto Res =
        WasiPathOpen.run(CallFrame,
                         std::initializer_list<WasmEdge::ValVariant>{
                             static_cast<int32_t>(0),  // DirFd
                             static_cast<uint32_t>(0), // DirFlags
                             static_cast<uint32_t>(0), // PathPtr
                             static_cast<uint32_t>(4), // PathLen
                             static_cast<uint32_t>(0), // OFlags
                             static_cast<uint64_t>(0), // FsRightsBase
                             static_cast<uint64_t>(0), // FsRightsInheriting
                             static_cast<uint32_t>(0), // FsFlags
                             MisalignedFdPtr},         // misaligned FdPtr
                         Errno);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

    writeDummyMemoryContent(MemInst);
    // Test correctly aligned FdPtr (should not fail due to alignment)
    EXPECT_TRUE(
        WasiPathOpen.run(CallFrame,
                         std::initializer_list<WasmEdge::ValVariant>{
                             static_cast<int32_t>(0),  // DirFd
                             static_cast<uint32_t>(0), // DirFlags
                             static_cast<uint32_t>(0), // PathPtr
                             static_cast<uint32_t>(4), // PathLen
                             static_cast<uint32_t>(0), // OFlags
                             static_cast<uint64_t>(0), // FsRightsBase
                             static_cast<uint64_t>(0), // FsRightsInheriting
                             static_cast<uint32_t>(0), // FsFlags
                             AlignedFdPtr},            // aligned FdPtr
                         Errno));
    // Should not be ADDRNOTAVAIL since alignment is correct
    EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    Env.fini();
  }

  // Test WasiPathReadLink alignment checks
  {
    Env.init({}, "test"s, {}, {});
    WasmEdge::Host::WasiPathReadLink WasiPathReadLink(Env);
    const uint32_t MisalignedNReadPtr = alignof(__wasi_size_t) - 1;
    const uint32_t AlignedNReadPtr =
        static_cast<uint32_t>(alignof(__wasi_size_t) * 2);

    // Test misaligned NReadPtr
    auto Res =
        WasiPathReadLink.run(CallFrame,
                             std::initializer_list<WasmEdge::ValVariant>{
                                 static_cast<int32_t>(0),  // Fd
                                 static_cast<uint32_t>(0), // PathPtr
                                 static_cast<uint32_t>(4), // PathLen
                                 static_cast<uint32_t>(0), // BufPtr
                                 static_cast<uint32_t>(4), // BufLen
                                 MisalignedNReadPtr}, // misaligned NReadPtr
                             Errno);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

    writeDummyMemoryContent(MemInst);
    // Test correctly aligned NReadPtr (should not fail due to alignment)
    EXPECT_TRUE(
        WasiPathReadLink.run(CallFrame,
                             std::initializer_list<WasmEdge::ValVariant>{
                                 static_cast<int32_t>(0),  // Fd
                                 static_cast<uint32_t>(0), // PathPtr
                                 static_cast<uint32_t>(4), // PathLen
                                 static_cast<uint32_t>(0), // BufPtr
                                 static_cast<uint32_t>(4), // BufLen
                                 AlignedNReadPtr},         // aligned NReadPtr
                             Errno));
    // Should not be ADDRNOTAVAIL since alignment is correct
    EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    Env.fini();
  }

  // WasiSocketAlignment tests
  {
    Env.init({}, "test"s, {}, {});

    const auto ExpectUnalignedTrap = [](const auto &Res) {
      EXPECT_FALSE(Res);
      if (!Res) {
        EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);
      }
    };

    // Test WasiSockOpenV1 RoFdPtr alignment
    {
      WasmEdge::Host::WasiSockOpenV1 WasiSockOpen(Env);
      const uint32_t MisalignedRoFdPtr = alignof(__wasi_fd_t) - 1;
      const uint32_t AlignedRoFdPtr =
          static_cast<uint32_t>(alignof(__wasi_fd_t) * 2);

      // Test misaligned RoFdPtr
      ExpectUnalignedTrap(WasiSockOpen.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_ADDRESS_FAMILY_INET4),
              static_cast<uint32_t>(__WASI_SOCK_TYPE_SOCK_STREAM),
              MisalignedRoFdPtr},
          Errno));

      // Test properly aligned RoFdPtr (should succeed)
      EXPECT_TRUE(WasiSockOpen.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_ADDRESS_FAMILY_INET4),
              static_cast<uint32_t>(__WASI_SOCK_TYPE_SOCK_STREAM),
              AlignedRoFdPtr},
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

      // Clean up the created socket
      __wasi_fd_t CreatedFd = 0;
      EXPECT_TRUE(MemInst.loadValue(CreatedFd, AlignedRoFdPtr));
      WasmEdge::Host::WasiFdClose WasiFdClose(Env);
      std::array<WasmEdge::ValVariant, 1> CloseErrno;
      EXPECT_TRUE(WasiFdClose.run(CallFrame,
                                  std::initializer_list<WasmEdge::ValVariant>{
                                      static_cast<int32_t>(CreatedFd)},
                                  CloseErrno));
      EXPECT_EQ(CloseErrno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    }

    // Test WasiSockBindV1 AddressPtr alignment
    {
      WasmEdge::Host::WasiSockBindV1 WasiSockBind(Env);
      const uint32_t MisalignedAddressPtr = alignof(__wasi_address_t) - 1;
      const uint32_t AlignedAddressPtr =
          static_cast<uint32_t>(alignof(__wasi_address_t) * 2);

      // Test misaligned AddressPtr
      ExpectUnalignedTrap(WasiSockBind.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3), // dummy fd
              MisalignedAddressPtr, static_cast<uint32_t>(8080)},
          Errno));

      // Test properly aligned AddressPtr (should pass alignment check but
      // fail on invalid fd)
      EXPECT_TRUE(
          WasiSockBind.run(CallFrame,
                           std::initializer_list<WasmEdge::ValVariant>{
                               static_cast<int32_t>(3), // dummy fd
                               AlignedAddressPtr, static_cast<uint32_t>(8080)},
                           Errno));
      EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    }

    // Test WasiSockAcceptV1 RoFdPtr alignment
    {
      WasmEdge::Host::WasiSockAcceptV1 WasiSockAccept(Env);
      const uint32_t MisalignedRoFdPtr = alignof(__wasi_fd_t) - 1;
      const uint32_t AlignedRoFdPtr =
          static_cast<uint32_t>(alignof(__wasi_fd_t) * 2);

      // Test misaligned RoFdPtr
      ExpectUnalignedTrap(
          WasiSockAccept.run(CallFrame,
                             std::initializer_list<WasmEdge::ValVariant>{
                                 static_cast<int32_t>(3), // dummy fd
                                 MisalignedRoFdPtr},
                             Errno));

      // Test properly aligned RoFdPtr (should pass alignment check but fail
      // on invalid fd)
      EXPECT_TRUE(
          WasiSockAccept.run(CallFrame,
                             std::initializer_list<WasmEdge::ValVariant>{
                                 static_cast<int32_t>(3), // dummy fd
                                 AlignedRoFdPtr},
                             Errno));
      EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    }

    // Test WasiSockAcceptV2 RoFdPtr alignment
    {
      WasmEdge::Host::WasiSockAcceptV2 WasiSockAccept(Env);
      const uint32_t MisalignedRoFdPtr = alignof(__wasi_fd_t) - 1;
      const uint32_t AlignedRoFdPtr =
          static_cast<uint32_t>(alignof(__wasi_fd_t) * 2);

      // Test misaligned RoFdPtr
      ExpectUnalignedTrap(
          WasiSockAccept.run(CallFrame,
                             std::initializer_list<WasmEdge::ValVariant>{
                                 static_cast<int32_t>(3),  // dummy fd
                                 static_cast<uint32_t>(0), // flags
                                 MisalignedRoFdPtr},
                             Errno));

      // Test properly aligned RoFdPtr (should pass alignment check but fail
      // on invalid fd)
      EXPECT_TRUE(
          WasiSockAccept.run(CallFrame,
                             std::initializer_list<WasmEdge::ValVariant>{
                                 static_cast<int32_t>(3),  // dummy fd
                                 static_cast<uint32_t>(0), // flags
                                 AlignedRoFdPtr},
                             Errno));
      EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    }

    // Test WasiSockConnectV1 AddressPtr alignment
    {
      WasmEdge::Host::WasiSockConnectV1 WasiSockConnect(Env);
      const uint32_t MisalignedAddressPtr = alignof(__wasi_address_t) - 1;
      const uint32_t AlignedAddressPtr =
          static_cast<uint32_t>(alignof(__wasi_address_t) * 2);

      // Test misaligned AddressPtr
      ExpectUnalignedTrap(WasiSockConnect.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3), // dummy fd
              MisalignedAddressPtr, static_cast<uint32_t>(8080)},
          Errno));

      // Test properly aligned AddressPtr (should pass alignment check but
      // fail on invalid fd)
      EXPECT_TRUE(WasiSockConnect.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3), // dummy fd
              AlignedAddressPtr, static_cast<uint32_t>(8080)},
          Errno));
      EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    }

    // Test WasiSockRecvV1 alignment for multiple parameters
    {
      WasmEdge::Host::WasiSockRecvV1 WasiSockRecv(Env);
      const uint32_t MisalignedRiDataPtr = alignof(__wasi_iovec_t) - 1;
      const uint32_t MisalignedRoDataLenPtr = alignof(__wasi_size_t) - 1;
      const uint32_t MisalignedRoFlagsPtr = alignof(__wasi_roflags_t) - 1;
      const uint32_t AlignedRiDataPtr =
          static_cast<uint32_t>(alignof(__wasi_iovec_t) * 2);
      const uint32_t AlignedRoDataLenPtr =
          static_cast<uint32_t>(alignof(__wasi_size_t) * 3);
      const uint32_t AlignedRoFlagsPtr =
          static_cast<uint32_t>(alignof(__wasi_roflags_t) * 4);

      // Test misaligned RiDataPtr
      ExpectUnalignedTrap(WasiSockRecv.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3),                       // dummy fd
              MisalignedRiDataPtr, static_cast<uint32_t>(1), // RiDataLen
              static_cast<uint32_t>(0),                      // RiFlags
              AlignedRoDataLenPtr, AlignedRoFlagsPtr},
          Errno));

      // Test misaligned RoDataLenPtr
      ExpectUnalignedTrap(WasiSockRecv.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3),                    // dummy fd
              AlignedRiDataPtr, static_cast<uint32_t>(1), // RiDataLen
              static_cast<uint32_t>(0),                   // RiFlags
              MisalignedRoDataLenPtr, AlignedRoFlagsPtr},
          Errno));

      // Test misaligned RoFlagsPtr
      ExpectUnalignedTrap(WasiSockRecv.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3),                    // dummy fd
              AlignedRiDataPtr, static_cast<uint32_t>(1), // RiDataLen
              static_cast<uint32_t>(0),                   // RiFlags
              AlignedRoDataLenPtr, MisalignedRoFlagsPtr},
          Errno));

      // Test properly aligned parameters (should pass alignment but fail on
      // invalid fd)
      EXPECT_TRUE(WasiSockRecv.run(CallFrame,
                                   std::initializer_list<WasmEdge::ValVariant>{
                                       static_cast<int32_t>(3), // dummy fd
                                       AlignedRiDataPtr,
                                       static_cast<uint32_t>(1), // RiDataLen
                                       static_cast<uint32_t>(0), // RiFlags
                                       AlignedRoDataLenPtr, AlignedRoFlagsPtr},
                                   Errno));
      EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    }

    // Test WasiSockSendV1 alignment for multiple parameters
    {
      WasmEdge::Host::WasiSockSendV1 WasiSockSend(Env);
      const uint32_t MisalignedSoDataLenPtr = alignof(__wasi_size_t) - 1;
      const uint32_t MisalignedSiDataPtr = alignof(__wasi_ciovec_t) - 1;
      const uint32_t AlignedSoDataLenPtr =
          static_cast<uint32_t>(alignof(__wasi_size_t) * 2);
      const uint32_t AlignedSiDataPtr =
          static_cast<uint32_t>(alignof(__wasi_ciovec_t) * 2);

      // Test misaligned SiDataPtr
      ExpectUnalignedTrap(
          WasiSockSend.run(CallFrame,
                           std::initializer_list<WasmEdge::ValVariant>{
                               static_cast<int32_t>(3), // dummy fd
                               MisalignedSiDataPtr,
                               static_cast<uint32_t>(1), // SiDataLen
                               static_cast<uint32_t>(0), // SiFlags
                               AlignedSoDataLenPtr},
                           Errno));

      // Test misaligned SoDataLenPtr
      ExpectUnalignedTrap(
          WasiSockSend.run(CallFrame,
                           std::initializer_list<WasmEdge::ValVariant>{
                               static_cast<int32_t>(3), // dummy fd
                               AlignedSiDataPtr,
                               static_cast<uint32_t>(1), // SiDataLen
                               static_cast<uint32_t>(0), // SiFlags
                               MisalignedSoDataLenPtr},
                           Errno));

      // Test properly aligned parameters (should pass alignment but fail on
      // invalid fd)
      EXPECT_TRUE(WasiSockSend.run(CallFrame,
                                   std::initializer_list<WasmEdge::ValVariant>{
                                       static_cast<int32_t>(3), // dummy fd
                                       AlignedSiDataPtr,
                                       static_cast<uint32_t>(1), // SiDataLen
                                       static_cast<uint32_t>(0), // SiFlags
                                       AlignedSoDataLenPtr},
                                   Errno));
      EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    }

    // Test WasiSockRecvFromV1 alignment for multiple parameters
    {
      WasmEdge::Host::WasiSockRecvFromV1 WasiSockRecvFrom(Env);
      const uint32_t MisalignedAddressPtr = alignof(__wasi_address_t) - 1;
      const uint32_t MisalignedRiDataPtr = alignof(__wasi_iovec_t) - 1;
      const uint32_t MisalignedRoDataLenPtr = alignof(__wasi_size_t) - 1;
      const uint32_t MisalignedRoFlagsPtr = alignof(__wasi_roflags_t) - 1;
      const uint32_t AlignedAddressPtr =
          static_cast<uint32_t>(alignof(__wasi_address_t) * 3);
      const uint32_t AlignedRiDataPtr =
          static_cast<uint32_t>(alignof(__wasi_iovec_t) * 2);
      const uint32_t AlignedRoDataLenPtr =
          static_cast<uint32_t>(alignof(__wasi_size_t) * 4);
      const uint32_t AlignedRoFlagsPtr =
          static_cast<uint32_t>(alignof(__wasi_roflags_t) * 5);

      // Test misaligned AddressPtr
      ExpectUnalignedTrap(WasiSockRecvFrom.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3),                        // dummy fd
              AlignedRiDataPtr, static_cast<uint32_t>(1),     // RiDataLen
              MisalignedAddressPtr, static_cast<uint32_t>(0), // RiFlags
              AlignedRoDataLenPtr, AlignedRoFlagsPtr},
          Errno));

      // Test misaligned RiDataPtr
      ExpectUnalignedTrap(WasiSockRecvFrom.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3),                       // dummy fd
              MisalignedRiDataPtr, static_cast<uint32_t>(1), // RiDataLen
              AlignedAddressPtr, static_cast<uint32_t>(0),   // RiFlags
              AlignedRoDataLenPtr, AlignedRoFlagsPtr},
          Errno));

      // Test misaligned RoDataLenPtr
      ExpectUnalignedTrap(WasiSockRecvFrom.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3),                     // dummy fd
              AlignedRiDataPtr, static_cast<uint32_t>(1),  // RiDataLen
              AlignedAddressPtr, static_cast<uint32_t>(0), // RiFlags
              MisalignedRoDataLenPtr, AlignedRoFlagsPtr},
          Errno));

      // Test misaligned RoFlagsPtr
      ExpectUnalignedTrap(WasiSockRecvFrom.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3),                     // dummy fd
              AlignedRiDataPtr, static_cast<uint32_t>(1),  // RiDataLen
              AlignedAddressPtr, static_cast<uint32_t>(0), // RiFlags
              AlignedRoDataLenPtr, MisalignedRoFlagsPtr},
          Errno));

      // Test properly aligned parameters (should pass alignment but fail on
      // invalid fd)
      EXPECT_TRUE(
          WasiSockRecvFrom.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   static_cast<int32_t>(3), // dummy fd
                                   AlignedRiDataPtr,
                                   static_cast<uint32_t>(1), // RiDataLen
                                   AlignedAddressPtr,
                                   static_cast<uint32_t>(0), // RiFlags
                                   AlignedRoDataLenPtr, AlignedRoFlagsPtr},
                               Errno));
      EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    }

    // Test WasiSockSendToV1 alignment for multiple parameters
    {
      WasmEdge::Host::WasiSockSendToV1 WasiSockSendTo(Env);
      const uint32_t MisalignedAddressPtr = alignof(__wasi_address_t) - 1;
      const uint32_t MisalignedSiDataPtr = alignof(__wasi_ciovec_t) - 1;
      const uint32_t MisalignedSoDataLenPtr = alignof(__wasi_size_t) - 1;
      const uint32_t AlignedSiDataPtr =
          static_cast<uint32_t>(alignof(__wasi_ciovec_t) * 2);
      const uint32_t AlignedAddressPtr =
          static_cast<uint32_t>(alignof(__wasi_address_t) * 3);
      const uint32_t AlignedSoDataLenPtr =
          static_cast<uint32_t>(alignof(__wasi_size_t) * 4);

      // Test misaligned AddressPtr
      ExpectUnalignedTrap(
          WasiSockSendTo.run(CallFrame,
                             std::initializer_list<WasmEdge::ValVariant>{
                                 static_cast<int32_t>(3), // dummy fd
                                 AlignedSiDataPtr,
                                 static_cast<uint32_t>(1), // SiDataLen
                                 MisalignedAddressPtr,
                                 static_cast<int32_t>(8080), // Port
                                 static_cast<uint32_t>(0),   // SiFlags
                                 AlignedSoDataLenPtr},
                             Errno));

      // Test misaligned SiDataPtr
      ExpectUnalignedTrap(
          WasiSockSendTo.run(CallFrame,
                             std::initializer_list<WasmEdge::ValVariant>{
                                 static_cast<int32_t>(3), // dummy fd
                                 MisalignedSiDataPtr,
                                 static_cast<uint32_t>(1), // SiDataLen
                                 AlignedAddressPtr,
                                 static_cast<int32_t>(8080), // Port
                                 static_cast<uint32_t>(0),   // SiFlags
                                 AlignedSoDataLenPtr},
                             Errno));

      // Test misaligned SoDataLenPtr
      ExpectUnalignedTrap(
          WasiSockSendTo.run(CallFrame,
                             std::initializer_list<WasmEdge::ValVariant>{
                                 static_cast<int32_t>(3), // dummy fd
                                 AlignedSiDataPtr,
                                 static_cast<uint32_t>(1), // SiDataLen
                                 AlignedAddressPtr,
                                 static_cast<int32_t>(8080), // Port
                                 static_cast<uint32_t>(0),   // SiFlags
                                 MisalignedSoDataLenPtr},
                             Errno));

      // Test properly aligned parameters (should pass alignment but fail on
      // invalid fd)
      EXPECT_TRUE(
          WasiSockSendTo.run(CallFrame,
                             std::initializer_list<WasmEdge::ValVariant>{
                                 static_cast<int32_t>(3), // dummy fd
                                 AlignedSiDataPtr,
                                 static_cast<uint32_t>(1), // SiDataLen
                                 AlignedAddressPtr,
                                 static_cast<int32_t>(8080), // Port
                                 static_cast<uint32_t>(0),   // SiFlags
                                 AlignedSoDataLenPtr},
                             Errno));
      EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    }

    // Test WasiSockGetAddrinfo alignment for multiple parameters
    {
      WasmEdge::Host::WasiSockGetAddrinfo WasiSockGetAddrinfo(Env);
      const uint32_t MisalignedHintsPtr = alignof(__wasi_addrinfo_t) - 1;
      const uint32_t MisalignedResPtr = alignof(uint8_t_ptr) - 1;
      const uint32_t MisalignedResLengthPtr = alignof(__wasi_size_t) - 1;
      const uint32_t AlignedHintsPtr =
          static_cast<uint32_t>(alignof(__wasi_addrinfo_t) * 2);
      const uint32_t AlignedResPtr =
          static_cast<uint32_t>(alignof(uint8_t_ptr) * 3);
      const uint32_t AlignedResLengthPtr =
          static_cast<uint32_t>(alignof(__wasi_size_t) * 4);

      // Test misaligned HintsPtr alignment
      ExpectUnalignedTrap(
          WasiSockGetAddrinfo.run(CallFrame,
                                  std::initializer_list<WasmEdge::ValVariant>{
                                      static_cast<uint32_t>(0), // NodePtr
                                      static_cast<uint32_t>(0), // NodeLen
                                      static_cast<uint32_t>(0), // ServicePtr
                                      static_cast<uint32_t>(0), // ServiceLen
                                      MisalignedHintsPtr, AlignedResPtr,
                                      static_cast<uint32_t>(1), // MaxResLength
                                      AlignedResLengthPtr},
                                  Errno));

      // Test misaligned ResPtr
      ExpectUnalignedTrap(
          WasiSockGetAddrinfo.run(CallFrame,
                                  std::initializer_list<WasmEdge::ValVariant>{
                                      static_cast<uint32_t>(0), // NodePtr
                                      static_cast<uint32_t>(0), // NodeLen
                                      static_cast<uint32_t>(0), // ServicePtr
                                      static_cast<uint32_t>(0), // ServiceLen
                                      AlignedHintsPtr, MisalignedResPtr,
                                      static_cast<uint32_t>(1), // MaxResLength
                                      AlignedResLengthPtr},
                                  Errno));

      // Test misaligned ResLengthPtr
      ExpectUnalignedTrap(
          WasiSockGetAddrinfo.run(CallFrame,
                                  std::initializer_list<WasmEdge::ValVariant>{
                                      static_cast<uint32_t>(0), // NodePtr
                                      static_cast<uint32_t>(0), // NodeLen
                                      static_cast<uint32_t>(0), // ServicePtr
                                      static_cast<uint32_t>(0), // ServiceLen
                                      AlignedHintsPtr, AlignedResPtr,
                                      static_cast<uint32_t>(1), // MaxResLength
                                      MisalignedResLengthPtr},
                                  Errno));

      // Test properly aligned parameters (should pass alignment but fail on
      // other validations)
      EXPECT_TRUE(
          WasiSockGetAddrinfo.run(CallFrame,
                                  std::initializer_list<WasmEdge::ValVariant>{
                                      static_cast<uint32_t>(0), // NodePtr
                                      static_cast<uint32_t>(0), // NodeLen
                                      static_cast<uint32_t>(0), // ServicePtr
                                      static_cast<uint32_t>(0), // ServiceLen
                                      AlignedHintsPtr, AlignedResPtr,
                                      static_cast<uint32_t>(1), // MaxResLength
                                      AlignedResLengthPtr},
                                  Errno));
      EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    }

    // Test WasiSockGetPeerAddrV1 alignment for multiple parameters
    {
      WasmEdge::Host::WasiSockGetPeerAddrV1 WasiSockGetPeerAddr(Env);
      const uint32_t MisalignedAddressPtr = alignof(__wasi_address_t) - 1;
      const uint32_t MisalignedAddressTypePtr = alignof(uint32_t) - 1;
      const uint32_t MisalignedPortPtr = alignof(uint32_t) - 1;
      const uint32_t AlignedAddressPtr =
          static_cast<uint32_t>(alignof(__wasi_address_t) * 2);
      const uint32_t AlignedAddressTypePtr =
          static_cast<uint32_t>(alignof(uint32_t) * 3);
      const uint32_t AlignedPortPtr =
          static_cast<uint32_t>(alignof(uint32_t) * 4);

      // Test misaligned AddressPtr
      ExpectUnalignedTrap(WasiSockGetPeerAddr.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3), // dummy fd
              MisalignedAddressPtr, AlignedAddressTypePtr, AlignedPortPtr},
          Errno));

      // Test misaligned AddressTypePtr
      ExpectUnalignedTrap(WasiSockGetPeerAddr.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3), // dummy fd
              AlignedAddressPtr, MisalignedAddressTypePtr, AlignedPortPtr},
          Errno));

      // Test misaligned PortPtr
      ExpectUnalignedTrap(WasiSockGetPeerAddr.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3), // dummy fd
              AlignedAddressPtr, AlignedAddressTypePtr, MisalignedPortPtr},
          Errno));

      // Test properly aligned parameters (should pass alignment but fail on
      // invalid fd)
      EXPECT_TRUE(WasiSockGetPeerAddr.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3), // dummy fd
              AlignedAddressPtr, AlignedAddressTypePtr, AlignedPortPtr},
          Errno));
      EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    }

    // Test WasiSockOpenV2 alignment for RoFdPtr parameter
    {
      WasmEdge::Host::WasiSockOpenV2 WasiSockOpen(Env);
      const uint32_t MisalignedRoFdPtr = alignof(__wasi_fd_t) - 1;
      const uint32_t AlignedRoFdPtr =
          static_cast<uint32_t>(alignof(__wasi_fd_t) * 2);

      // Test misaligned RoFdPtr
      ExpectUnalignedTrap(WasiSockOpen.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_ADDRESS_FAMILY_INET4),
              static_cast<uint32_t>(__WASI_SOCK_TYPE_SOCK_STREAM),
              MisalignedRoFdPtr},
          Errno));

      // Test properly aligned RoFdPtr (should pass alignment but fail on
      // other validations)
      EXPECT_TRUE(WasiSockOpen.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_ADDRESS_FAMILY_INET4),
              static_cast<uint32_t>(__WASI_SOCK_TYPE_SOCK_STREAM),
              AlignedRoFdPtr},
          Errno));
      EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    }

    // Test WasiSockBindV2 alignment for AddressPtr parameter
    {
      WasmEdge::Host::WasiSockBindV2 WasiSockBind(Env);
      const uint32_t MisalignedAddressPtr = alignof(__wasi_address_t) - 1;
      const uint32_t AlignedAddressPtr =
          static_cast<uint32_t>(alignof(__wasi_address_t) * 2);

      // Test misaligned AddressPtr
      ExpectUnalignedTrap(WasiSockBind.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3), // dummy fd
              MisalignedAddressPtr, static_cast<uint32_t>(8080)},
          Errno));

      // Test properly aligned AddressPtr (should pass alignment but fail on
      // invalid fd)
      EXPECT_TRUE(
          WasiSockBind.run(CallFrame,
                           std::initializer_list<WasmEdge::ValVariant>{
                               static_cast<int32_t>(3), // dummy fd
                               AlignedAddressPtr, static_cast<uint32_t>(8080)},
                           Errno));
      EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    }

    // Test WasiSockConnectV2 alignment for AddressPtr parameter
    {
      WasmEdge::Host::WasiSockConnectV2 WasiSockConnect(Env);
      const uint32_t MisalignedAddressPtr = alignof(__wasi_address_t) - 1;
      const uint32_t AlignedAddressPtr =
          static_cast<uint32_t>(alignof(__wasi_address_t) * 2);

      // Test misaligned AddressPtr
      ExpectUnalignedTrap(WasiSockConnect.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3), // dummy fd
              MisalignedAddressPtr, static_cast<uint32_t>(8080)},
          Errno));

      // Test properly aligned AddressPtr (should pass alignment but fail on
      // invalid fd)
      EXPECT_TRUE(WasiSockConnect.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3), // dummy fd
              AlignedAddressPtr, static_cast<uint32_t>(8080)},
          Errno));
      EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    }

    // Test WasiSockRecvV2 alignment for multiple parameters
    {
      WasmEdge::Host::WasiSockRecvV2 WasiSockRecv(Env);

      const uint32_t MisalignedRiDataPtr = alignof(__wasi_iovec_t) - 1;
      const uint32_t MisalignedRoDataLenPtr = alignof(__wasi_size_t) - 1;
      const uint32_t MisalignedRoFlagsPtr = alignof(__wasi_roflags_t) - 1;
      const uint32_t AlignedRiDataPtr =
          static_cast<uint32_t>(alignof(__wasi_iovec_t) * 2);
      const uint32_t AlignedRoDataLenPtr =
          static_cast<uint32_t>(alignof(__wasi_size_t) * 3);
      const uint32_t AlignedRoFlagsPtr =
          static_cast<uint32_t>(alignof(__wasi_roflags_t) * 4);

      // Test misaligned RiDataPtr
      ExpectUnalignedTrap(WasiSockRecv.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3),                       // dummy fd
              MisalignedRiDataPtr, static_cast<uint32_t>(1), // RiDataLen
              static_cast<uint32_t>(0),                      // RiFlags
              AlignedRoDataLenPtr, AlignedRoFlagsPtr},
          Errno));

      // Test misaligned RoDataLenPtr
      ExpectUnalignedTrap(WasiSockRecv.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3),                    // dummy fd
              AlignedRiDataPtr, static_cast<uint32_t>(1), // RiDataLen
              static_cast<uint32_t>(0),                   // RiFlags
              MisalignedRoDataLenPtr, AlignedRoFlagsPtr},
          Errno));

      // Test misaligned RoFlagsPtr
      ExpectUnalignedTrap(WasiSockRecv.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3),                    // dummy fd
              AlignedRiDataPtr, static_cast<uint32_t>(1), // RiDataLen
              static_cast<uint32_t>(0),                   // RiFlags
              AlignedRoDataLenPtr, MisalignedRoFlagsPtr},
          Errno));

      // Test properly aligned parameters (should pass alignment but fail on
      // invalid fd)
      EXPECT_TRUE(WasiSockRecv.run(CallFrame,
                                   std::initializer_list<WasmEdge::ValVariant>{
                                       static_cast<int32_t>(3), // dummy fd
                                       AlignedRiDataPtr,
                                       static_cast<uint32_t>(1), // RiDataLen
                                       static_cast<uint32_t>(0), // RiFlags
                                       AlignedRoDataLenPtr, AlignedRoFlagsPtr},
                                   Errno));
      EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    }

    // Test WasiSockRecvFromV2 alignment for multiple parameters
    {
      WasmEdge::Host::WasiSockRecvFromV2 WasiSockRecvFrom(Env);
      const uint32_t MisalignedRiDataPtr = alignof(__wasi_iovec_t) - 1;
      const uint32_t MisalignedAddressPtr = alignof(__wasi_address_t) - 1;
      const uint32_t MisalignedPortPtr = alignof(uint16_t) - 1;
      const uint32_t MisalignedRoDataLenPtr = alignof(__wasi_size_t) - 1;
      const uint32_t MisalignedRoFlagsPtr = alignof(__wasi_roflags_t) - 1;
      const uint32_t AlignedRiDataPtr =
          static_cast<uint32_t>(alignof(__wasi_iovec_t) * 2);
      const uint32_t AlignedAddressPtr =
          static_cast<uint32_t>(alignof(__wasi_address_t) * 3);
      const uint32_t AlignedPortPtr =
          static_cast<uint32_t>(alignof(uint16_t) * 4);
      const uint32_t AlignedRoDataLenPtr =
          static_cast<uint32_t>(alignof(__wasi_size_t) * 5);
      const uint32_t AlignedRoFlagsPtr =
          static_cast<uint32_t>(alignof(__wasi_roflags_t) * 6);

      // Test misaligned RiDataPtr
      ExpectUnalignedTrap(WasiSockRecvFrom.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3),                       // dummy fd
              MisalignedRiDataPtr, static_cast<uint32_t>(1), // RiDataLen
              AlignedAddressPtr, static_cast<uint32_t>(0),   // RiFlags
              AlignedPortPtr, AlignedRoDataLenPtr, AlignedRoFlagsPtr},
          Errno));

      // Test misaligned AddressPtr
      ExpectUnalignedTrap(WasiSockRecvFrom.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3),                        // dummy fd
              AlignedRiDataPtr, static_cast<uint32_t>(1),     // RiDataLen
              MisalignedAddressPtr, static_cast<uint32_t>(0), // RiFlags
              AlignedPortPtr, AlignedRoDataLenPtr, AlignedRoFlagsPtr},
          Errno));

      // Test misaligned PortPtr
      ExpectUnalignedTrap(WasiSockRecvFrom.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3),                     // dummy fd
              AlignedRiDataPtr, static_cast<uint32_t>(1),  // RiDataLen
              AlignedAddressPtr, static_cast<uint32_t>(0), // RiFlags
              MisalignedPortPtr, AlignedRoDataLenPtr, AlignedRoFlagsPtr},
          Errno));

      // Test misaligned RoDataLenPtr
      ExpectUnalignedTrap(WasiSockRecvFrom.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3),                     // dummy fd
              AlignedRiDataPtr, static_cast<uint32_t>(1),  // RiDataLen
              AlignedAddressPtr, static_cast<uint32_t>(0), // RiFlags
              AlignedPortPtr, MisalignedRoDataLenPtr, AlignedRoFlagsPtr},
          Errno));

      // Test misaligned RoFlagsPtr
      ExpectUnalignedTrap(WasiSockRecvFrom.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3),                     // dummy fd
              AlignedRiDataPtr, static_cast<uint32_t>(1),  // RiDataLen
              AlignedAddressPtr, static_cast<uint32_t>(0), // RiFlags
              AlignedPortPtr, AlignedRoDataLenPtr, MisalignedRoFlagsPtr},
          Errno));

      // Test properly aligned parameters (should pass alignment but fail on
      // invalid fd)
      EXPECT_TRUE(WasiSockRecvFrom.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3), // dummy fd
              AlignedRiDataPtr,
              static_cast<uint32_t>(1), // RiDataLen
              AlignedAddressPtr,
              static_cast<uint32_t>(0), // RiFlags
              AlignedPortPtr, AlignedRoDataLenPtr, AlignedRoFlagsPtr},
          Errno));
      EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    }

    // Test WasiSockSendV2 alignment for multiple parameters
    {
      WasmEdge::Host::WasiSockSendV2 WasiSockSend(Env);
      const uint32_t MisalignedSiDataPtr = alignof(__wasi_ciovec_t) - 1;
      const uint32_t MisalignedSoDataLenPtr = alignof(__wasi_size_t) - 1;
      const uint32_t AlignedSiDataPtr =
          static_cast<uint32_t>(alignof(__wasi_ciovec_t) * 2);
      const uint32_t AlignedSoDataLenPtr =
          static_cast<uint32_t>(alignof(__wasi_size_t) * 3);

      // Test misaligned SiDataPtr
      ExpectUnalignedTrap(
          WasiSockSend.run(CallFrame,
                           std::initializer_list<WasmEdge::ValVariant>{
                               static_cast<int32_t>(3), // dummy fd
                               MisalignedSiDataPtr,
                               static_cast<uint32_t>(1), // SiDataLen
                               static_cast<uint32_t>(0), // SiFlags
                               AlignedSoDataLenPtr},
                           Errno));

      // Test misaligned SoDataLenPtr
      ExpectUnalignedTrap(
          WasiSockSend.run(CallFrame,
                           std::initializer_list<WasmEdge::ValVariant>{
                               static_cast<int32_t>(3), // dummy fd
                               AlignedSiDataPtr,
                               static_cast<uint32_t>(1), // SiDataLen
                               static_cast<uint32_t>(0), // SiFlags
                               MisalignedSoDataLenPtr},
                           Errno));

      // Test properly aligned parameters (should pass alignment but fail on
      // invalid fd)
      EXPECT_TRUE(WasiSockSend.run(CallFrame,
                                   std::initializer_list<WasmEdge::ValVariant>{
                                       static_cast<int32_t>(3), // dummy fd
                                       AlignedSiDataPtr,
                                       static_cast<uint32_t>(1), // SiDataLen
                                       static_cast<uint32_t>(0), // SiFlags
                                       AlignedSoDataLenPtr},
                                   Errno));
      EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    }

    // Test WasiSockSendToV2 alignment for multiple parameters
    {
      WasmEdge::Host::WasiSockSendToV2 WasiSockSendTo(Env);

      const uint32_t MisalignedSiDataPtr = alignof(__wasi_ciovec_t) - 1;
      const uint32_t MisalignedAddressPtr = alignof(__wasi_address_t) - 1;
      const uint32_t MisalignedSoDataLenPtr = alignof(__wasi_size_t) - 1;
      const uint32_t AlignedSiDataPtr =
          static_cast<uint32_t>(alignof(__wasi_ciovec_t) * 2);
      const uint32_t AlignedAddressPtr =
          static_cast<uint32_t>(alignof(__wasi_address_t) * 3);
      const uint32_t AlignedSoDataLenPtr =
          static_cast<uint32_t>(alignof(__wasi_size_t) * 4);

      // Test misaligned SiDataPtr
      ExpectUnalignedTrap(
          WasiSockSendTo.run(CallFrame,
                             std::initializer_list<WasmEdge::ValVariant>{
                                 static_cast<int32_t>(3), // dummy fd
                                 MisalignedSiDataPtr,
                                 static_cast<uint32_t>(1), // SiDataLen
                                 AlignedAddressPtr,
                                 static_cast<int32_t>(8080), // Port
                                 static_cast<uint32_t>(0),   // SiFlags
                                 AlignedSoDataLenPtr},
                             Errno));

      // Test misaligned AddressPtr
      ExpectUnalignedTrap(
          WasiSockSendTo.run(CallFrame,
                             std::initializer_list<WasmEdge::ValVariant>{
                                 static_cast<int32_t>(3), // dummy fd
                                 AlignedSiDataPtr,
                                 static_cast<uint32_t>(1), // SiDataLen
                                 MisalignedAddressPtr,
                                 static_cast<int32_t>(8080), // Port
                                 static_cast<uint32_t>(0),   // SiFlags
                                 AlignedSoDataLenPtr},
                             Errno));

      // Test misaligned SoDataLenPtr
      ExpectUnalignedTrap(
          WasiSockSendTo.run(CallFrame,
                             std::initializer_list<WasmEdge::ValVariant>{
                                 static_cast<int32_t>(3), // dummy fd
                                 AlignedSiDataPtr,
                                 static_cast<uint32_t>(1), // SiDataLen
                                 AlignedAddressPtr,
                                 static_cast<int32_t>(8080), // Port
                                 static_cast<uint32_t>(0),   // SiFlags
                                 MisalignedSoDataLenPtr},
                             Errno));

      // Test properly aligned parameters (should pass alignment but fail on
      // invalid fd)
      EXPECT_TRUE(
          WasiSockSendTo.run(CallFrame,
                             std::initializer_list<WasmEdge::ValVariant>{
                                 static_cast<int32_t>(3), // dummy fd
                                 AlignedSiDataPtr,
                                 static_cast<uint32_t>(1), // SiDataLen
                                 AlignedAddressPtr,
                                 static_cast<int32_t>(8080), // Port
                                 static_cast<uint32_t>(0),   // SiFlags
                                 AlignedSoDataLenPtr},
                             Errno));
      EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    }

    {
      WasmEdge::Host::WasiSockGetOpt WasiSockGetOpt(Env);
      const uint32_t MisalignedFlagSizePtr = alignof(uint32_t) - 1;
      const uint32_t AlignedFlagSizePtr =
          static_cast<uint32_t>(alignof(uint32_t) * 4);
      const uint32_t FlagPtr = 64;

      ExpectUnalignedTrap(WasiSockGetOpt.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3),
              static_cast<uint32_t>(__WASI_SOCK_OPT_LEVEL_SOL_SOCKET),
              static_cast<uint32_t>(__WASI_SOCK_OPT_SO_TYPE), FlagPtr,
              MisalignedFlagSizePtr},
          Errno));

      EXPECT_TRUE(WasiSockGetOpt.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3),
              static_cast<uint32_t>(__WASI_SOCK_OPT_LEVEL_SOL_SOCKET),
              static_cast<uint32_t>(__WASI_SOCK_OPT_SO_TYPE), FlagPtr,
              AlignedFlagSizePtr},
          Errno));
      EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    }

    // Test WasiSockGetLocalAddrV2 alignment for multiple parameters
    {
      WasmEdge::Host::WasiSockGetLocalAddrV2 WasiSockGetLocalAddr(Env);

      const uint32_t MisalignedAddressPtr = alignof(__wasi_address_t) - 1;
      const uint32_t MisalignedPortPtr = alignof(uint32_t) - 1;
      const uint32_t AlignedAddressPtr =
          static_cast<uint32_t>(alignof(__wasi_address_t) * 2);
      const uint32_t AlignedPortPtr =
          static_cast<uint32_t>(alignof(uint32_t) * 3);

      // Test misaligned AddressPtr
      ExpectUnalignedTrap(
          WasiSockGetLocalAddr.run(CallFrame,
                                   std::initializer_list<WasmEdge::ValVariant>{
                                       static_cast<int32_t>(3), // dummy fd
                                       MisalignedAddressPtr, AlignedPortPtr},
                                   Errno));

      // Test misaligned PortPtr
      ExpectUnalignedTrap(
          WasiSockGetLocalAddr.run(CallFrame,
                                   std::initializer_list<WasmEdge::ValVariant>{
                                       static_cast<int32_t>(3), // dummy fd
                                       AlignedAddressPtr, MisalignedPortPtr},
                                   Errno));

      // Test properly aligned parameters (should pass alignment but fail on
      // invalid fd)
      EXPECT_TRUE(
          WasiSockGetLocalAddr.run(CallFrame,
                                   std::initializer_list<WasmEdge::ValVariant>{
                                       static_cast<int32_t>(3), // dummy fd
                                       AlignedAddressPtr, AlignedPortPtr},
                                   Errno));
      EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    }

    // Test WasiSockGetPeerAddrV2 alignment for multiple parameters
    {
      WasmEdge::Host::WasiSockGetPeerAddrV2 WasiSockGetPeerAddr(Env);
      const uint32_t MisalignedAddressPtr = alignof(__wasi_address_t) - 1;
      const uint32_t MisalignedPortPtr = alignof(uint32_t) - 1;
      const uint32_t AlignedAddressPtr =
          static_cast<uint32_t>(alignof(__wasi_address_t) * 2);
      const uint32_t AlignedPortPtr =
          static_cast<uint32_t>(alignof(uint32_t) * 3);

      // Test misaligned AddressPtr
      ExpectUnalignedTrap(
          WasiSockGetPeerAddr.run(CallFrame,
                                  std::initializer_list<WasmEdge::ValVariant>{
                                      static_cast<int32_t>(3), // dummy fd
                                      MisalignedAddressPtr, AlignedPortPtr},
                                  Errno));

      // Test misaligned PortPtr
      ExpectUnalignedTrap(
          WasiSockGetPeerAddr.run(CallFrame,
                                  std::initializer_list<WasmEdge::ValVariant>{
                                      static_cast<int32_t>(3), // dummy fd
                                      AlignedAddressPtr, MisalignedPortPtr},
                                  Errno));

      // Test properly aligned parameters (should pass alignment but fail on
      // invalid fd)
      EXPECT_TRUE(
          WasiSockGetPeerAddr.run(CallFrame,
                                  std::initializer_list<WasmEdge::ValVariant>{
                                      static_cast<int32_t>(3), // dummy fd
                                      AlignedAddressPtr, AlignedPortPtr},
                                  Errno));
      EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    }

    // Test WasiSockGetLocalAddrV1 alignment checks
    {
      WasmEdge::Host::WasiSockGetLocalAddrV1 WasiSockGetLocalAddr(Env);
      const uint32_t MisalignedAddressPtr = alignof(__wasi_address_t) - 1;
      const uint32_t MisalignedAddressTypePtr = alignof(uint32_t) - 1;
      const uint32_t MisalignedPortPtr = alignof(uint32_t) - 1;
      const uint32_t AlignedAddressPtr =
          static_cast<uint32_t>(alignof(__wasi_address_t) * 2);
      const uint32_t AlignedAddressTypePtr =
          static_cast<uint32_t>(alignof(uint32_t) * 2);
      const uint32_t AlignedPortPtr =
          static_cast<uint32_t>(alignof(uint32_t) * 3);

      // Test misaligned AddressPtr
      ExpectUnalignedTrap(WasiSockGetLocalAddr.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3), // dummy fd
              MisalignedAddressPtr, AlignedAddressTypePtr, AlignedPortPtr},
          Errno));

      // Test misaligned AddressTypePtr
      ExpectUnalignedTrap(WasiSockGetLocalAddr.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3), // dummy fd
              AlignedAddressPtr, MisalignedAddressTypePtr, AlignedPortPtr},
          Errno));

      // Test misaligned PortPtr
      ExpectUnalignedTrap(WasiSockGetLocalAddr.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3), // dummy fd
              AlignedAddressPtr, AlignedAddressTypePtr, MisalignedPortPtr},
          Errno));

      // Test properly aligned parameters (should pass alignment but fail on
      // invalid fd)
      EXPECT_TRUE(WasiSockGetLocalAddr.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<int32_t>(3), // dummy fd
              AlignedAddressPtr, AlignedAddressTypePtr, AlignedPortPtr},
          Errno));
      EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    }

    // Test WasiPollOneoff alignment checks
    {
      WasmEdge::Host::WasiPollOneoff<WasmEdge::Host::WASI::TriggerType::Level>
          WasiPollOneoff(Env);
      const uint32_t Count = 0;
      const uint32_t MisalignedInPtr = alignof(__wasi_subscription_t) - 1;
      const uint32_t MisalignedOutPtr = alignof(__wasi_event_t) - 1;
      const uint32_t MisalignedNEventsPtr = alignof(__wasi_size_t) - 1;
      const uint32_t AlignedInPtr =
          static_cast<uint32_t>(alignof(__wasi_subscription_t) * 2);
      const uint32_t AlignedOutPtr =
          static_cast<uint32_t>(alignof(__wasi_event_t) * 2);
      const uint32_t AlignedNEventsPtr =
          static_cast<uint32_t>(alignof(__wasi_size_t) * 3);

      // Test misaligned InPtr
      auto Res = WasiPollOneoff.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              MisalignedInPtr, AlignedOutPtr, Count, AlignedNEventsPtr},
          Errno);
      ASSERT_FALSE(Res);
      EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

      // Test misaligned OutPtr
      Res = WasiPollOneoff.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              AlignedInPtr, MisalignedOutPtr, Count, AlignedNEventsPtr},
          Errno);
      ASSERT_FALSE(Res);
      EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

      // Test misaligned for NEventsPtr
      Res = WasiPollOneoff.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              AlignedInPtr, AlignedOutPtr, Count, MisalignedNEventsPtr},
          Errno);
      ASSERT_FALSE(Res);
      EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

      // Test properly aligned parameters (should pass alignment but may fail
      // on subscription validation)
      EXPECT_TRUE(WasiPollOneoff.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              AlignedInPtr, AlignedOutPtr, Count, AlignedNEventsPtr},
          Errno));
      EXPECT_NE(Errno[0].get<int32_t>(), __WASI_ERRNO_ADDRNOTAVAIL);
    }

    Env.fini();
  }

  // WasiArgs Alignment tests
  {
    WasmEdge::Host::WasiArgsSizesGet WasiArgsSizesGet(Env);
    WasmEdge::Host::WasiArgsGet WasiArgsGet(Env);

    // Alignment check for WasiArgsGet
    Env.init({}, "test"s, {}, {});
    const uint32_t MisalignedArgvPtr = alignof(uint8_t_ptr) - 1;
    const uint32_t AlignedArgvPtr = static_cast<uint32_t>(alignof(uint8_t_ptr));

    // Test misaligned ArgvPtr
    auto Res = WasiArgsGet.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   MisalignedArgvPtr, static_cast<uint32_t>(0)},
                               Errno);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

    writeDummyMemoryContent(MemInst);
    // Test correctly aligned pointers (should succeed)
    EXPECT_TRUE(WasiArgsGet.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{AlignedArgvPtr, // aligned
                                                    static_cast<uint32_t>(0)},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    // Note: No need to test ArgvBufPtr alignment as it only needs 1-byte
    // alignment which is always satisfied
    Env.fini();

    // Alignment check for WasiArgsSizesGet
    Env.init({}, "test"s, {}, {});
    const uint32_t MisalignedArgcPtr = alignof(__wasi_size_t) - 1;
    const uint32_t MisalignedArgvBufSizePtr = alignof(__wasi_size_t) - 1;
    const uint32_t AlignedArgcPtr =
        static_cast<uint32_t>(alignof(__wasi_size_t) * 2);
    const uint32_t AlignedArgvBufSizePtr =
        static_cast<uint32_t>(alignof(__wasi_size_t) * 3);

    // Test misaligned ArgcPtr
    Res = WasiArgsSizesGet.run(CallFrame,
                               std::initializer_list<WasmEdge::ValVariant>{
                                   MisalignedArgcPtr, // misaligned
                                   AlignedArgvBufSizePtr},
                               Errno);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

    // Test misaligned ArgvBufSizePtr
    Res = WasiArgsSizesGet.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            AlignedArgcPtr, MisalignedArgvBufSizePtr}, // misaligned
        Errno);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

    writeDummyMemoryContent(MemInst);
    // Test properly aligned parameters (should succeed)
    EXPECT_TRUE(WasiArgsSizesGet.run(
        CallFrame, // both aligned
        std::initializer_list<WasmEdge::ValVariant>{
            AlignedArgcPtr, AlignedArgvBufSizePtr}, // aligned
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    Env.fini();
  }

  // WasiEnvs alignment tests
  {
    WasmEdge::Host::WasiEnvironSizesGet WasiEnvironSizesGet(Env);
    WasmEdge::Host::WasiEnvironGet WasiEnvironGet(Env);

    // Alignment check for WasiEnvironGet
    Env.init({}, "test"s, {}, {"a=b"s});
    const uint32_t MisalignedEnvPtr = alignof(uint8_t_ptr) - 1;
    const uint32_t AlignedEnvPtr =
        static_cast<uint32_t>(alignof(uint8_t_ptr) * 3);

    // Test misaligned EnvPtr
    auto Res = WasiEnvironGet.run(CallFrame,
                                  std::initializer_list<WasmEdge::ValVariant>{
                                      MisalignedEnvPtr, // misaligned
                                      static_cast<uint32_t>(0)},
                                  Errno);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

    writeDummyMemoryContent(MemInst);
    // Test correctly aligned pointers (should succeed)
    EXPECT_TRUE(WasiEnvironGet.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{AlignedEnvPtr, // aligned
                                                    static_cast<uint32_t>(0)},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    // Note: No need to test EnvBufPtr alignment as it only needs 1-byte
    // alignment which is always satisfied
    Env.fini();

    // Alignment check for WasiEnvironSizesGet
    Env.init({}, "test"s, {}, {"a=b"s});
    const uint32_t MisalignedEnvCntPtr = alignof(__wasi_size_t) - 1;
    const uint32_t MisalignedEnvBufSizePtr = alignof(__wasi_size_t) - 1;
    const uint32_t AlignedEnvCntPtr =
        static_cast<uint32_t>(alignof(__wasi_size_t) * 2);
    const uint32_t AlignedEnvBufSizePtr =
        static_cast<uint32_t>(alignof(__wasi_size_t) * 5);

    // Test misaligned EnvCntPtr
    Res = WasiEnvironSizesGet.run(CallFrame,
                                  std::initializer_list<WasmEdge::ValVariant>{
                                      MisalignedEnvCntPtr, // misaligned
                                      AlignedEnvBufSizePtr},
                                  Errno);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

    // Test misaligned EnvBufSizePtr
    Res = WasiEnvironSizesGet.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            AlignedEnvCntPtr, MisalignedEnvBufSizePtr}, // misaligned
        Errno);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

    writeDummyMemoryContent(MemInst);
    // Test correctly aligned pointers (should succeed)
    EXPECT_TRUE(WasiEnvironSizesGet.run(
        CallFrame, // both aligned
        std::initializer_list<WasmEdge::ValVariant>{
            AlignedEnvCntPtr, AlignedEnvBufSizePtr}, // aligned
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    Env.fini();
  }

  // ClockRes alignment tests
  {
    WasmEdge::Host::WasiClockResGet WasiClockResGet(Env);

    Env.init({}, "test"s, {}, {});
    {
      writeDummyMemoryContent(MemInst);
      const uint32_t MisalignedResolutionPtr = alignof(uint64_t) - 1;
      const uint32_t AlignedResolutionPtr =
          static_cast<uint32_t>(alignof(uint64_t) * 2);

      // Test misaligned ResolutionPtr
      auto Res = WasiClockResGet.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_CLOCKID_REALTIME),
              MisalignedResolutionPtr}, // misaligned
          Errno);
      ASSERT_FALSE(Res);
      EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

      writeDummyMemoryContent(MemInst);
      // Test correctly aligned pointer (should succeed)
      EXPECT_TRUE(WasiClockResGet.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_CLOCKID_REALTIME),
              AlignedResolutionPtr}, // aligned
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    }
    Env.fini();
  }

  // ClockTimeGet alignment tests
  {
    WasmEdge::Host::WasiClockTimeGet WasiClockTimeGet(Env);

    Env.init({}, "test"s, {}, {});
    // Alignment checks (common for both Windows and Linux)
    {
      writeDummyMemoryContent(MemInst);
      const uint32_t MisalignedTimePtr = alignof(uint64_t) - 1;
      const uint32_t AlignedTimePtr =
          static_cast<uint32_t>(alignof(uint64_t) * 3);

      // Test misaligned timestamp pointer
      auto Res = WasiClockTimeGet.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_CLOCKID_REALTIME), UINT64_C(0),
              MisalignedTimePtr}, // misaligned
          Errno);
      ASSERT_FALSE(Res);
      EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

      writeDummyMemoryContent(MemInst);
      // Test correctly aligned timestamp pointer (should succeed)
      EXPECT_TRUE(WasiClockTimeGet.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              static_cast<uint32_t>(__WASI_CLOCKID_REALTIME), UINT64_C(0),
              AlignedTimePtr}, // aligned
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    }

    Env.fini();
  }

  // PathFilestatGet alignment tests
  {
    WasmEdge::Host::WasiPathCreateDirectory WasiPathCreateDirectory(Env);
    WasmEdge::Host::WasiPathRemoveDirectory WasiPathRemoveDirectory(Env);
    WasmEdge::Host::WasiPathFilestatGet WasiPathFilestatGet(Env);
    const uint32_t Fd = 3;
    uint32_t PathPtr = 0;

    // Alignment test for WasiFileStatGet
    {
      Env.init({"/:."s}, "test"s, {}, {});
      const auto Path = "."sv;
      const uint32_t PathSize = static_cast<uint32_t>(Path.size());
      writeString(MemInst, Path, PathPtr);
      const uint32_t MisalignedFilestatPtr = alignof(__wasi_filestat_t) - 1;
      const uint32_t AlignedFilestatPtr =
          static_cast<uint32_t>(alignof(__wasi_filestat_t));

      // Test misaligned filestat pointer
      auto Res = WasiPathFilestatGet.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              Fd, static_cast<uint32_t>(__WASI_LOOKUPFLAGS_SYMLINK_FOLLOW),
              PathPtr, PathSize, MisalignedFilestatPtr}, // misaligned
          Errno);
      ASSERT_FALSE(Res);
      EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::UnalignedAtomicAccess);

      // Correctly aligned filestat pointer (should succeed)
      EXPECT_TRUE(WasiPathFilestatGet.run(
          CallFrame,
          std::initializer_list<WasmEdge::ValVariant>{
              Fd, static_cast<uint32_t>(__WASI_LOOKUPFLAGS_SYMLINK_FOLLOW),
              PathPtr, PathSize, AlignedFilestatPtr}, // aligned
          Errno));
      EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
      Env.fini();
    }
  }
}

TEST(WasiTest, MemoryExport) {
  // Test the memory export lookup of the WASI functions.
  //
  //   1.  The memory exported as "memory", not memory index 0.
  //   2.  A caller that does not export "memory".

  WasmEdge::Host::WASI::Environ Env;
  Env.init({}, "test"s, {}, {});
  WasmEdge::Host::WasiArgsSizesGet WasiArgsSizesGet(Env);
  WasmEdge::Host::WasiSchedYield WasiSchedYield(Env);
  std::array<WasmEdge::ValVariant, 1> Errno;

  // The memory exported as "memory", not memory index 0.
  {
    WasmEdge::Runtime::Instance::ModuleInstance Mod("");
    Mod.addHostMemory(
        "other", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                     WasmEdge::AST::MemoryType(1)));
    Mod.addHostMemory(
        "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                      WasmEdge::AST::MemoryType(1)));
    auto *OtherMemInst = Mod.findMemoryExports("other");
    auto *MemInst = Mod.findMemoryExports("memory");
    ASSERT_TRUE(OtherMemInst != nullptr);
    ASSERT_TRUE(MemInst != nullptr);
    writeDummyMemoryContent(*OtherMemInst);
    writeDummyMemoryContent(*MemInst);
    WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

    EXPECT_TRUE(WasiArgsSizesGet.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(4)},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    EXPECT_EQ(
        WasmEdge::EndianValue(*MemInst->getPointer<const uint32_t *>(0)).le(),
        UINT32_C(1));
    EXPECT_EQ(
        WasmEdge::EndianValue(*OtherMemInst->getPointer<const uint32_t *>(0))
            .le(),
        UINT32_C(0xa5a5a5a5));
  }

  // A caller that does not export "memory".
  {
    WasmEdge::Runtime::Instance::ModuleInstance Mod("");
    Mod.addHostMemory(
        "other", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                     WasmEdge::AST::MemoryType(1)));
    WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

    auto Res = WasiArgsSizesGet.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{UINT32_C(0), UINT32_C(4)},
        Errno);
    ASSERT_FALSE(Res);
    EXPECT_EQ(Res.error(), WasmEdge::ErrCode::Value::HostFuncError);

    EXPECT_TRUE(WasiSchedYield.run(
        CallFrame, std::initializer_list<WasmEdge::ValVariant>{}, Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
  }
  Env.fini();
}

// sock_accept with NONBLOCK must set the flag on the accepted socket, not on
// the listening socket.
TEST(WasiTest, SockAcceptNonblockFlag) {
  std::atomic_bool ServerReady(false);
  std::atomic_bool ServerDone(false);
  std::atomic_bool AcceptedFdIsNonblock(false);
  std::mutex Mutex;
  std::condition_variable ServerReadyCv;
  std::condition_variable ServerDoneCv;
  const std::array<uint8_t, 128> Address{1, 0, 127, 0, 0, 1};
  const uint32_t Port = 18100;

  // Server thread: open, bind, listen, accept with NONBLOCK, verify flag
  std::thread Server([&]() {
    WasmEdge::Host::WASI::Environ Env;
    WasmEdge::Runtime::Instance::ModuleInstance Mod("");
    Mod.addHostMemory(
        "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                      WasmEdge::AST::MemoryType(1)));
    auto *MemInstPtr = Mod.findMemoryExports("memory");
    ASSERT_TRUE(MemInstPtr != nullptr);
    auto &MemInst = *MemInstPtr;
    WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

    WasmEdge::Host::WasiFdClose WasiFdClose(Env);
    WasmEdge::Host::WasiFdFdstatGet WasiFdFdstatGet(Env);
    WasmEdge::Host::WasiSockAcceptV2 WasiSockAccept(Env);
    WasmEdge::Host::WasiSockBindV2 WasiSockBind(Env);
    WasmEdge::Host::WasiSockListenV2 WasiSockListen(Env);
    WasmEdge::Host::WasiSockOpenV2 WasiSockOpen(Env);
    WasmEdge::Host::WasiSockSetOpt WasiSockSetOpt(Env);

    std::array<WasmEdge::ValVariant, 1> Errno;
    const uint32_t FdPtr = 0;
    const uint32_t SrvAddressPtr = 4;
    const int32_t Backlog = 1;

    Env.init({}, "test"s, {}, {});

    int32_t ServerFd = -1;

    // open socket
    EXPECT_TRUE(WasiSockOpen.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            static_cast<uint32_t>(__WASI_ADDRESS_FAMILY_INET4),
            static_cast<uint32_t>(__WASI_SOCK_TYPE_SOCK_STREAM), FdPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    EXPECT_TRUE((MemInst.loadValue(ServerFd, FdPtr)));

    // set socket options (SO_REUSEADDR)
    const uint32_t SockOptionsPtr = 0;
    const uint32_t OneVal = 1;
    MemInst.storeValue(OneVal, SockOptionsPtr);
    EXPECT_TRUE(WasiSockSetOpt.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            ServerFd, static_cast<uint32_t>(__WASI_SOCK_OPT_LEVEL_SOL_SOCKET),
            static_cast<uint32_t>(__WASI_SOCK_OPT_SO_REUSEADDR),
            static_cast<uint32_t>(SockOptionsPtr),
            static_cast<uint32_t>(sizeof(OneVal))},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

    // bind port
    writeAddress(MemInst, Address, SrvAddressPtr);
    EXPECT_TRUE(WasiSockBind.run(CallFrame,
                                 std::initializer_list<WasmEdge::ValVariant>{
                                     ServerFd, SrvAddressPtr, Port},
                                 Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

    // listen
    EXPECT_TRUE(WasiSockListen.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{ServerFd, Backlog}, Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

    // Signal that server is ready for connection
    {
      std::lock_guard<std::mutex> Lock(Mutex);
      ServerReady.store(true);
    }
    ServerReadyCv.notify_one();

    // accept with NONBLOCK flag via the V2 API: (Fd, FsFlags, RoFdPtr)
    EXPECT_TRUE(WasiSockAccept.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{
            ServerFd, static_cast<uint32_t>(__WASI_FDFLAGS_NONBLOCK), FdPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
    int32_t ConnectionFd = -1;
    EXPECT_TRUE((MemInst.loadValue(ConnectionFd, FdPtr)));

    // Use FdFdstatGet to verify the accepted socket has NONBLOCK flag.
    // The FdStatPtr must be properly aligned for __wasi_fdstat_t.
    const uint32_t FdStatPtr =
        static_cast<uint32_t>(alignof(__wasi_fdstat_t) * 2);
    writeDummyMemoryContent(MemInst);
    EXPECT_TRUE(WasiFdFdstatGet.run(
        CallFrame,
        std::initializer_list<WasmEdge::ValVariant>{ConnectionFd, FdStatPtr},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

    // Read the fdstat and check that NONBLOCK is set on the accepted fd.
    auto *FdStat = MemInst.getPointer<const __wasi_fdstat_t *>(FdStatPtr);
    ASSERT_NE(FdStat, nullptr);
    __wasi_fdflags_t Flags = WasmEdge::EndianValue(FdStat->fs_flags).le();
    AcceptedFdIsNonblock.store((Flags & __WASI_FDFLAGS_NONBLOCK) != 0);
    EXPECT_TRUE((Flags & __WASI_FDFLAGS_NONBLOCK) != 0)
        << "Accepted socket should have NONBLOCK flag set, but fs_flags = "
        << Flags;

    // close accepted connection
    EXPECT_TRUE(WasiFdClose.run(
        CallFrame, std::initializer_list<WasmEdge::ValVariant>{ConnectionFd},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

    // close server socket
    EXPECT_TRUE(WasiFdClose.run(
        CallFrame, std::initializer_list<WasmEdge::ValVariant>{ServerFd},
        Errno));
    EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

    Env.fini();

    // Signal that server is done
    {
      std::lock_guard<std::mutex> Lock(Mutex);
      ServerDone.store(true);
    }
    ServerDoneCv.notify_one();
  });

  // Client side: wait for server, then connect to trigger accept
  WasmEdge::Host::WASI::Environ Env;
  WasmEdge::Runtime::Instance::ModuleInstance Mod("");
  Mod.addHostMemory(
      "memory", std::make_unique<WasmEdge::Runtime::Instance::MemoryInstance>(
                    WasmEdge::AST::MemoryType(1)));
  auto *MemInstPtr = Mod.findMemoryExports("memory");
  ASSERT_TRUE(MemInstPtr != nullptr);
  auto &MemInst = *MemInstPtr;
  WasmEdge::Runtime::CallingFrame CallFrame(nullptr, &Mod);

  WasmEdge::Host::WasiFdClose WasiFdClose(Env);
  WasmEdge::Host::WasiSockConnectV2 WasiSockConnect(Env);
  WasmEdge::Host::WasiSockOpenV2 WasiSockOpen(Env);

  std::array<WasmEdge::ValVariant, 1> Errno;
  const uint32_t FdPtr = 0;
  const uint32_t ClientAddressPtr = 4;

  Env.init({}, "test"s, {}, {});

  // open client socket
  EXPECT_TRUE(WasiSockOpen.run(
      CallFrame,
      std::initializer_list<WasmEdge::ValVariant>{
          static_cast<uint32_t>(__WASI_ADDRESS_FAMILY_INET4),
          static_cast<uint32_t>(__WASI_SOCK_TYPE_SOCK_STREAM), FdPtr},
      Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);
  int32_t ClientFd;
  EXPECT_TRUE((MemInst.loadValue(ClientFd, FdPtr)));

  // Wait for server to be ready
  {
    std::unique_lock<std::mutex> Lock(Mutex);
    ServerReadyCv.wait(Lock, [&]() { return ServerReady.load(); });
  }

  // connect to server to trigger the accept
  writeAddress(MemInst, Address, ClientAddressPtr);
  EXPECT_TRUE(WasiSockConnect.run(CallFrame,
                                  std::initializer_list<WasmEdge::ValVariant>{
                                      ClientFd, ClientAddressPtr, Port},
                                  Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

  // Wait for server to finish verification
  {
    std::unique_lock<std::mutex> Lock(Mutex);
    ServerDoneCv.wait(Lock, [&]() { return ServerDone.load(); });
  }

  // close client socket
  EXPECT_TRUE(WasiFdClose.run(
      CallFrame, std::initializer_list<WasmEdge::ValVariant>{ClientFd}, Errno));
  EXPECT_EQ(Errno[0].get<int32_t>(), __WASI_ERRNO_SUCCESS);

  Env.fini();
  Server.join();

  EXPECT_TRUE(AcceptedFdIsNonblock.load())
      << "The accepted socket fd should have NONBLOCK flag when "
         "sock_accept is called with __WASI_FDFLAGS_NONBLOCK";
}
