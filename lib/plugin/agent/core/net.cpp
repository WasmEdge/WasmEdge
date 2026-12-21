// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/net.h"

#include "common/defines.h"
#include "common/span.h"
#include "host/wasi/component/connection.h"
#include "host/wasi/component/node.h"
#include "host/wasi/p3/sockets.h"
#include "system/poll.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <sys/socket.h>

namespace WasmEdge {
namespace Agent {

namespace {

using Clock = std::chrono::steady_clock;
using Connection = Host::WasiComponent::Connection;
namespace WasiP3 = Host::WasiP3;
namespace WASI = Host::WASI;

HttpFailure failure(HttpFailure::Kind Case, std::string Detail) {
  HttpFailure F;
  F.Case = Case;
  F.Detail = std::move(Detail);
  return F;
}

bool isIpLiteral(std::string_view Host) {
  if (Host.size() >= 2 && Host.front() == '[' && Host.back() == ']') {
    Host = Host.substr(1, Host.size() - 2);
  }
  const std::string Text(Host);
  std::array<unsigned char, 16> Bytes;
  return ::inet_pton(AF_INET, Text.c_str(), Bytes.data()) == 1 ||
         ::inet_pton(AF_INET6, Text.c_str(), Bytes.data()) == 1;
}

std::string errnoText(__wasi_errno_t Errno) {
  switch (Errno) {
  case __WASI_ERRNO_CONNREFUSED:
    return "the connection was refused";
  case __WASI_ERRNO_HOSTUNREACH:
  case __WASI_ERRNO_NETUNREACH:
    return "the host is not reachable";
  case __WASI_ERRNO_CONNRESET:
  case __WASI_ERRNO_PIPE:
    return "the connection was reset";
  default:
    return "the socket failed with error " +
           std::to_string(static_cast<uint32_t>(Errno));
  }
}

constexpr uint32_t MaxPendingLookups = 64;
std::atomic<uint32_t> PendingLookups{0};

bool isPeerGone(__wasi_errno_t Errno) noexcept {
  return Errno == __WASI_ERRNO_CONNRESET || Errno == __WASI_ERRNO_PIPE ||
         Errno == __WASI_ERRNO_NOTCONN || Errno == __WASI_ERRNO_CONNABORTED;
}

/// The state of one name lookup, shared with its thread.
struct Lookup {
  explicit Lookup(WakeSource W) noexcept : Wake(std::move(W)) {}
  std::mutex Mutex;
  bool Done = false;
  WASI::WasiExpect<std::vector<WasiP3::IpAddress>> Result;
  WakeSource Wake;
};

} // namespace

cxx20::expected<std::unique_ptr<PollWait>, std::string> PollWait::create() {
  auto Wake = WakeSource::create();
  if (!Wake) {
    return cxx20::unexpected(std::string("the wake source could not open"));
  }
  return std::unique_ptr<PollWait>(new PollWait(std::move(*Wake)));
}

WaitResult PollWait::wait(uint64_t Handle, bool Write,
                          Clock::time_point Until) noexcept {
  if (Cancel.load(std::memory_order_acquire)) {
    return WaitResult::Cancelled;
  }
  std::array<PollEntry, 2> Entries{PollEntry{Handle, Write, false},
                                   PollEntry{Wake.getHandle(), false, false}};
  Poll::wait(Entries, Until);
  if (Entries[1].Ready || Cancel.load(std::memory_order_acquire)) {
    return WaitResult::Cancelled;
  }
  return WaitResult::Ready;
}

bool PollWait::cancelled() const noexcept {
  return Cancel.load(std::memory_order_acquire);
}

void PollWait::cancel() noexcept {
  Cancel.store(true, std::memory_order_release);
  Wake.signal();
}

struct HttpExchange::State {
  HttpTimeouts Timeouts;
  std::optional<Clock::time_point> Deadline;
  Clock::time_point Start;
  Clock::time_point ConnectUntil;
  Clock::time_point LastProgress;
  /// The step a connect timeout names; Idle once the connection is ready.
  HttpFailure::Kind Step = HttpFailure::Kind::Resolve;
  std::shared_ptr<WASI::VINode> Node;
  std::unique_ptr<Connection> Conn;
  uint64_t Handle = 0;
  ResponseParser Parser;
  std::string Pending;
  size_t BodyBytes = 0;
  bool Ended = false;
  bool Shut = false;
  std::optional<HttpFailure> Failed;

  bool connecting() const noexcept {
    return Step == HttpFailure::Kind::Resolve ||
           Step == HttpFailure::Kind::Connect || Step == HttpFailure::Kind::Tls;
  }

  Clock::time_point limit() const noexcept {
    Clock::time_point Limit = Start + Timeouts.Total;
    if (Deadline) {
      Limit = std::min(Limit, *Deadline);
    }
    return std::min(Limit,
                    connecting() ? ConnectUntil : LastProgress + Timeouts.Idle);
  }

  HttpFailure timeout(Clock::time_point Now) const {
    using Kind = HttpFailure::Kind;
    if (Deadline && Now >= *Deadline) {
      return failure(Kind::Deadline, "the deadline passed");
    }
    if (Now >= Start + Timeouts.Total) {
      return failure(Kind::TooLong, "the exchange took too long");
    }
    switch (Step) {
    case Kind::Resolve:
      return failure(Kind::Resolve, "the host name lookup timed out");
    case Kind::Connect:
      return failure(Kind::Connect, "the connection timed out");
    case Kind::Tls:
      return failure(Kind::Tls, "the TLS handshake timed out");
    default:
      return failure(Kind::Idle, "no data moved in time");
    }
  }

  /// Park until Handle is ready; a failure once the wait cannot go on.
  std::optional<HttpFailure> park(IoWait &Wait, uint64_t On, bool Write) {
    const Clock::time_point Limit = limit();
    if (const Clock::time_point Now = Clock::now(); Now >= Limit) {
      return timeout(Now);
    }
    switch (Wait.wait(On, Write, Limit)) {
    case WaitResult::Cancelled:
      return failure(HttpFailure::Kind::Cancelled, "the call was cancelled");
    case WaitResult::Aborted: {
      HttpFailure F = failure(HttpFailure::Kind::Aborted, "the call aborted");
      F.Code = Wait.abortCode();
      return F;
    }
    case WaitResult::Ready:
      break;
    }
    if (Wait.cancelled()) {
      return failure(HttpFailure::Kind::Cancelled, "the call was cancelled");
    }
    return std::nullopt;
  }

  cxx20::expected<std::vector<WasiP3::IpAddress>, HttpFailure>
  resolve(const std::string &Host, IoWait &Wait) {
    using Kind = HttpFailure::Kind;
    auto NotFound = [&Host]() {
      return cxx20::unexpected(
          failure(Kind::Resolve, "the host " + Host + " did not resolve"));
    };
    if (isIpLiteral(Host)) {
      auto Res = WasiP3::resolveHostname(Host);
      if (!Res || Res->empty()) {
        return NotFound();
      }
      return std::move(*Res);
    }
    auto Wake = WakeSource::create();
    if (!Wake) {
      return cxx20::unexpected(
          failure(Kind::Resolve, "the wake source could not open"));
    }
    auto Shared = std::make_shared<Lookup>(std::move(*Wake));
    if (PendingLookups.fetch_add(1, std::memory_order_acq_rel) >=
        MaxPendingLookups) {
      PendingLookups.fetch_sub(1, std::memory_order_acq_rel);
      return cxx20::unexpected(
          failure(Kind::Resolve, "too many pending lookups"));
    }
    try {
      std::thread([Shared, Host]() {
        auto Res = WasiP3::resolveHostname(Host);
        {
          std::lock_guard<std::mutex> Lock(Shared->Mutex);
          Shared->Result = std::move(Res);
          Shared->Done = true;
        }
        Shared->Wake.signal();
        PendingLookups.fetch_sub(1, std::memory_order_acq_rel);
      }).detach();
    } catch (const std::system_error &) {
      PendingLookups.fetch_sub(1, std::memory_order_acq_rel);
      return cxx20::unexpected(
          failure(Kind::Resolve, "the lookup thread could not start"));
    }
    while (true) {
      {
        std::lock_guard<std::mutex> Lock(Shared->Mutex);
        if (Shared->Done) {
          if (!Shared->Result || Shared->Result->empty()) {
            return NotFound();
          }
          return std::move(*Shared->Result);
        }
      }
      if (auto F = park(Wait, Shared->Wake.getHandle(), false)) {
        return cxx20::unexpected(std::move(*F));
      }
    }
  }

  /// Connect to one address: the errno, SUCCESS once connected; a failure
  /// ends all attempts.
  cxx20::expected<__wasi_errno_t, HttpFailure>
  connectTo(const WasiP3::IpAddress &Address, uint16_t Port, IoWait &Wait) {
    WasiP3::IpSocketAddress Remote;
    Remote.Family = Address.Family;
    Remote.V4.Port = Port;
    Remote.V4.Address = Address.V4;
    Remote.V6.Port = Port;
    Remote.V6.Address = Address.V6;
    const WasiP3::RawAddress Raw = Remote.raw();
    auto Opened =
        WasiP3::newSocket(Address.Family, __WASI_SOCK_TYPE_SOCK_STREAM);
    if (!Opened) {
      return Opened.error();
    }
    std::shared_ptr<WASI::VINode> Sock = std::move(*Opened);
    auto Native = Sock->getNativeHandler();
    if (!Native) {
      return Native.error();
    }
#if WASMEDGE_OS_MACOS
    const int On = 1;
    ::setsockopt(static_cast<int>(*Native), SOL_SOCKET, SO_NOSIGPIPE, &On,
                 sizeof(On));
#endif
    auto Res = Sock->sockConnect(Raw.Family, Raw.bytes(), Raw.Port);
    if (!Res) {
      if (!Host::WasiComponent::isPending(Res.error())) {
        return Res.error();
      }
      while (true) {
        if (auto F = park(Wait, *Native, true)) {
          return cxx20::unexpected(std::move(*F));
        }
        if (Host::WasiComponent::isReady(*Sock, true)) {
          break;
        }
      }
      int32_t Error = 0;
      Span<uint8_t> Flag(reinterpret_cast<uint8_t *>(&Error), sizeof(Error));
      if (auto Got = Sock->sockGetOpt(__WASI_SOCK_OPT_LEVEL_SOL_SOCKET,
                                      __WASI_SOCK_OPT_SO_ERROR, Flag);
          !Got) {
        return Got.error();
      }
      if (Error != 0) {
        return static_cast<__wasi_errno_t>(Error);
      }
    }
    Node = std::move(Sock);
    Handle = *Native;
    return __WASI_ERRNO_SUCCESS;
  }

  /// Receive more bytes: none at the end of the connection.
  cxx20::expected<std::string, HttpFailure> receive(IoWait &Wait) {
    std::array<uint8_t, 16384> Buffer;
    while (true) {
      auto Res = Conn->recv(Span<uint8_t>(Buffer));
      if (Res) {
        if (*Res > 0) {
          LastProgress = Clock::now();
        }
        return std::string(reinterpret_cast<const char *>(Buffer.data()), *Res);
      }
      if (isPeerGone(Res.error())) {
        return std::string();
      }
      if (Res.error() == __WASI_ERRNO_PROTO) {
        return cxx20::unexpected(
            failure(HttpFailure::Kind::Protocol, "the TLS session failed"));
      }
      if (!Host::WasiComponent::isPending(Res.error())) {
        return cxx20::unexpected(
            failure(HttpFailure::Kind::Closed, errnoText(Res.error())));
      }
      if (auto F = park(Wait, Handle, Conn->wantsWrite())) {
        return cxx20::unexpected(std::move(*F));
      }
    }
  }

  /// Hand Bytes to the parser and keep the body it gives.
  std::optional<HttpFailure> feed(std::string_view Bytes) {
    std::string Body;
    auto Res = Parser.feed(Bytes, Body);
    if (!Res) {
      return failure(HttpFailure::Kind::Protocol, Res.error());
    }
    Ended = *Res;
    return take(std::move(Body));
  }

  std::optional<HttpFailure> take(std::string Body) {
    BodyBytes += Body.size();
    if (BodyBytes > MaxBodyBytes) {
      return failure(HttpFailure::Kind::Protocol,
                     "the response body is too large");
    }
    Pending += Body;
    return std::nullopt;
  }

  void shut() noexcept {
    Conn.reset();
    Node.reset();
  }
};

HttpExchange::HttpExchange(std::unique_ptr<State> S) noexcept
    : Impl(std::move(S)) {}

HttpExchange::~HttpExchange() noexcept { close(); }

cxx20::expected<std::unique_ptr<HttpExchange>, HttpFailure>
HttpExchange::start(const HttpRequest &Request, IoWait &Wait,
                    HttpTimeouts Timeouts,
                    std::optional<Clock::time_point> Deadline) {
  using Kind = HttpFailure::Kind;
  auto Encoded = encodeRequest(Request);
  if (!Encoded) {
    return cxx20::unexpected(failure(Kind::Protocol, Encoded.error()));
  }
  if (Wait.cancelled()) {
    return cxx20::unexpected(
        failure(Kind::Cancelled, "the call was cancelled"));
  }
  auto S = std::make_unique<State>();
  S->Timeouts = Timeouts;
  S->Deadline = Deadline;
  S->Start = Clock::now();
  S->ConnectUntil = S->Start + Timeouts.Connect;
  S->LastProgress = S->Start;
  const Url &Target = Request.Target;

  auto Addresses = S->resolve(Target.Host, Wait);
  if (!Addresses) {
    return cxx20::unexpected(std::move(Addresses.error()));
  }

  S->Step = Kind::Connect;
  std::string LastError = "no address to connect to";
  for (const auto &Address : *Addresses) {
    auto Res = S->connectTo(Address, Target.Port, Wait);
    if (!Res) {
      return cxx20::unexpected(std::move(Res.error()));
    }
    if (*Res == __WASI_ERRNO_SUCCESS) {
      break;
    }
    LastError = errnoText(*Res);
  }
  if (!S->Node) {
    return cxx20::unexpected(failure(Kind::Connect, LastError));
  }
  S->Conn = std::make_unique<Connection>(S->Node);

  if (Target.Tls) {
    S->Step = Kind::Tls;
    if (!S->Conn->startTls(Target.Host)) {
      return cxx20::unexpected(
          failure(Kind::Tls, "the TLS session could not start"));
    }
    while (true) {
      auto Res = S->Conn->handshake();
      if (Res) {
        break;
      }
      if (Host::WasiComponent::isPending(Res.error())) {
        if (auto F = S->park(Wait, S->Handle, S->Conn->wantsWrite())) {
          return cxx20::unexpected(std::move(*F));
        }
        continue;
      }
      if (Res.error() != __WASI_ERRNO_PROTO) {
        return cxx20::unexpected(failure(
            Kind::Tls, "the connection closed during the TLS handshake"));
      }
      const auto &Tls = S->Conn->getTlsFailure();
      switch (Tls.Case) {
      case Host::WasiComponent::TlsFailure::Certificate:
        return cxx20::unexpected(
            failure(Kind::Tls, "the server certificate is not trusted"));
      case Host::WasiComponent::TlsFailure::Alert:
        return cxx20::unexpected(failure(
            Kind::Tls, "the server sent the TLS alert " +
                           std::to_string(static_cast<unsigned>(Tls.AlertId))));
      default:
        return cxx20::unexpected(
            failure(Kind::Tls, "the TLS handshake failed"));
      }
    }
  }

  S->Step = Kind::Idle;
  S->LastProgress = Clock::now();
  Span<const uint8_t> Data(reinterpret_cast<const uint8_t *>(Encoded->data()),
                           Encoded->size());
  while (!Data.empty()) {
    auto Sent = S->Conn->send(Data);
    if (Sent) {
      if (*Sent == 0) {
        break;
      }
      Data = Data.subspan(*Sent);
      S->LastProgress = Clock::now();
      continue;
    }
    if (isPeerGone(Sent.error())) {
      break;
    }
    if (Sent.error() == __WASI_ERRNO_PROTO) {
      return cxx20::unexpected(
          failure(Kind::Protocol, "the TLS session failed"));
    }
    if (!Host::WasiComponent::isPending(Sent.error())) {
      return cxx20::unexpected(failure(Kind::Closed, errnoText(Sent.error())));
    }
    if (auto F = S->park(Wait, S->Handle, S->Conn->wantsWrite())) {
      return cxx20::unexpected(std::move(*F));
    }
  }

  while (!S->Parser.hasHead()) {
    auto Bytes = S->receive(Wait);
    if (!Bytes) {
      return cxx20::unexpected(std::move(Bytes.error()));
    }
    if (Bytes->empty()) {
      return cxx20::unexpected(failure(
          Kind::Closed, "the server closed the connection before the head"));
    }
    if (auto F = S->feed(*Bytes)) {
      return cxx20::unexpected(std::move(*F));
    }
  }
  return std::unique_ptr<HttpExchange>(new HttpExchange(std::move(S)));
}

const ResponseHead &HttpExchange::head() const noexcept {
  return Impl->Parser.head();
}

cxx20::expected<std::optional<std::string>, HttpFailure>
HttpExchange::read(IoWait &Wait) {
  State &S = *Impl;
  auto Fail = [&S](HttpFailure F) {
    S.Failed = F;
    S.shut();
    return cxx20::unexpected(std::move(F));
  };
  if (S.Failed) {
    return cxx20::unexpected(*S.Failed);
  }
  if (S.Shut) {
    return cxx20::unexpected(
        failure(HttpFailure::Kind::Closed, "the exchange is closed"));
  }
  if (Wait.cancelled()) {
    return Fail(
        failure(HttpFailure::Kind::Cancelled, "the call was cancelled"));
  }
  while (S.Pending.empty() && !S.Ended) {
    auto Bytes = S.receive(Wait);
    if (!Bytes) {
      return Fail(std::move(Bytes.error()));
    }
    if (Bytes->empty()) {
      std::string Body;
      if (auto Res = S.Parser.finishAtClose(Body); !Res) {
        return Fail(failure(HttpFailure::Kind::Closed, Res.error()));
      }
      S.Ended = true;
      if (auto F = S.take(std::move(Body))) {
        return Fail(std::move(*F));
      }
      break;
    }
    if (auto F = S.feed(*Bytes)) {
      return Fail(std::move(*F));
    }
  }
  if (!S.Pending.empty()) {
    return std::optional<std::string>(std::exchange(S.Pending, std::string()));
  }
  S.shut();
  return std::optional<std::string>();
}

void HttpExchange::close() noexcept {
  if (Impl) {
    Impl->Shut = true;
    Impl->shut();
  }
}

} // namespace Agent
} // namespace WasmEdge
