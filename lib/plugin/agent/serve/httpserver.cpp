// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "serve/httpserver.h"

#include "common/defines.h"
#include "system/poll.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

namespace WasmEdge {
namespace Agent {

namespace {

using Clock = std::chrono::steady_clock;

// How long a connection with a complete answer drops input before it closes.
// A close with unread input is a reset, and the client can lose the answer.
constexpr std::chrono::milliseconds DrainTime{1000};
// The pause after a failed accept, such as one without a free descriptor.
constexpr std::chrono::milliseconds AcceptPause{100};
constexpr size_t ReadBytes = 64 * 1024;
constexpr std::string_view KeepAlive = ": keep-alive\n\n";
constexpr std::string_view Continue = "HTTP/1.1 100 Continue\r\n\r\n";
constexpr std::string_view StreamHead = "HTTP/1.1 200 OK\r\n"
                                        "Content-Type: text/event-stream\r\n"
                                        "Cache-Control: no-cache\r\n"
                                        "X-Accel-Buffering: no\r\n"
                                        "Connection: close\r\n\r\n";
#ifdef MSG_NOSIGNAL
constexpr int SendFlags = MSG_NOSIGNAL;
#else
constexpr int SendFlags = 0;
#endif

std::string_view reasonOf(uint16_t Status) noexcept {
  switch (Status) {
  case 200:
    return "OK";
  case 400:
    return "Bad Request";
  case 401:
    return "Unauthorized";
  case 403:
    return "Forbidden";
  case 404:
    return "Not Found";
  case 405:
    return "Method Not Allowed";
  case 408:
    return "Request Timeout";
  case 409:
    return "Conflict";
  case 413:
    return "Content Too Large";
  case 415:
    return "Unsupported Media Type";
  case 431:
    return "Request Header Fields Too Large";
  case 500:
    return "Internal Server Error";
  case 501:
    return "Not Implemented";
  case 503:
    return "Service Unavailable";
  case 504:
    return "Gateway Timeout";
  default:
    return "";
  }
}

std::string encodeReply(const HttpReply &Reply) {
  std::string Out = "HTTP/1.1 " + std::to_string(Reply.Status) + " ";
  Out += reasonOf(Reply.Status);
  Out += "\r\nContent-Type: application/json\r\nContent-Length: ";
  Out += std::to_string(Reply.Body.size());
  Out += "\r\nConnection: close\r\n";
  for (const auto &[Name, Value] : Reply.Headers) {
    Out += Name + ": " + Value + "\r\n";
  }
  Out += "\r\n";
  Out += Reply.Body;
  return Out;
}

bool isTransient(int Error) noexcept {
  return Error == EAGAIN || Error == EWOULDBLOCK || Error == EINTR;
}

std::string errorText(int Error) {
  return std::generic_category().message(Error);
}

/// A socket that closes itself.
class Socket {
public:
  explicit Socket(int F = -1) noexcept : Fd(F) {}
  Socket(Socket &&Other) noexcept : Fd(std::exchange(Other.Fd, -1)) {}
  Socket &operator=(Socket &&Other) noexcept {
    std::swap(Fd, Other.Fd);
    return *this;
  }
  ~Socket() noexcept { reset(); }

  void reset() noexcept {
    if (Fd >= 0) {
      ::close(Fd);
    }
    Fd = -1;
  }
  int get() const noexcept { return Fd; }
  explicit operator bool() const noexcept { return Fd >= 0; }

  bool set(int Level, int Option, int Value) const noexcept {
    return ::setsockopt(Fd, Level, Option, &Value, sizeof(Value)) == 0;
  }
  /// Make the socket non-blocking and close-on-exec, without SIGPIPE.
  bool prepare() const noexcept {
#ifdef SO_NOSIGPIPE
    if (!set(SOL_SOCKET, SO_NOSIGPIPE, 1)) {
      return false;
    }
#endif
    const int Flags = ::fcntl(Fd, F_GETFL);
    const int FdFlags = ::fcntl(Fd, F_GETFD);
    return Flags >= 0 && FdFlags >= 0 &&
           ::fcntl(Fd, F_SETFL, Flags | O_NONBLOCK) == 0 &&
           ::fcntl(Fd, F_SETFD, FdFlags | FD_CLOEXEC) == 0;
  }

private:
  int Fd;
};

Socket openSocket(const addrinfo &Address) noexcept {
#ifdef SOCK_CLOEXEC
  constexpr int Flags = SOCK_CLOEXEC;
#else
  constexpr int Flags = 0;
#endif
  return Socket(::socket(Address.ai_family, Address.ai_socktype | Flags,
                         Address.ai_protocol));
}

Socket acceptSocket(const Socket &Listener) noexcept {
#if WASMEDGE_OS_LINUX
  return Socket(::accept4(Listener.get(), nullptr, nullptr,
                          SOCK_NONBLOCK | SOCK_CLOEXEC));
#else
  return Socket(::accept(Listener.get(), nullptr, nullptr));
#endif
}

/// The IP address as text; empty when it has none.
std::string addressText(const sockaddr *Address, socklen_t Size) {
  std::array<char, NI_MAXHOST> Text;
  if (::getnameinfo(Address, Size, Text.data(),
                    static_cast<socklen_t>(Text.size()), nullptr, 0,
                    NI_NUMERICHOST) != 0) {
    return {};
  }
  return Text.data();
}

using AddressList = std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)>;

cxx20::expected<AddressList, std::string> resolve(const ServeAddress &Address) {
  addrinfo Hints{};
  Hints.ai_family = AF_UNSPEC;
  Hints.ai_socktype = SOCK_STREAM;
  Hints.ai_flags = AI_PASSIVE | AI_NUMERICSERV;
  addrinfo *Found = nullptr;
  if (const int Res =
          ::getaddrinfo(Address.Host.c_str(),
                        std::to_string(Address.Port).c_str(), &Hints, &Found);
      Res != 0) {
    return cxx20::unexpected("the host " + Address.Host +
                             " did not resolve: " + ::gai_strerror(Res));
  }
  return AddressList(Found, &::freeaddrinfo);
}

/// The first address of List that is not a loopback address, as text.
std::optional<std::string> remoteAddress(const AddressList &List) {
  for (const addrinfo *A = List.get(); A != nullptr; A = A->ai_next) {
    if (std::string Text = addressText(A->ai_addr, A->ai_addrlen);
        !isLoopbackHost(Text)) {
      return Text;
    }
  }
  return std::nullopt;
}

std::optional<ServeAddress> boundAddress(const Socket &Listener) {
  sockaddr_storage Address{};
  auto *Bound = reinterpret_cast<sockaddr *>(&Address);
  socklen_t Size = sizeof(Address);
  if (::getsockname(Listener.get(), Bound, &Size) != 0) {
    return std::nullopt;
  }
  const uint16_t Port =
      Address.ss_family == AF_INET6
          ? reinterpret_cast<const sockaddr_in6 *>(&Address)->sin6_port
          : reinterpret_cast<const sockaddr_in *>(&Address)->sin_port;
  return ServeAddress{addressText(Bound, Size), ntohs(Port)};
}

struct Connection {
  enum class Phase : uint8_t {
    /// Reads the request.
    Reading,
    /// Waits for the end of the answer and sends what is there.
    Answering,
    /// Out holds the end of the answer.
    Sending,
    /// Sent everything and drops input until the client closes.
    Draining
  };

  Socket Sock;
  Phase Cur = Phase::Reading;
  RequestParser Parser;
  /// Not set for a request that was refused.
  std::shared_ptr<Responder> Answer;
  std::string Out;
  size_t Sent = 0;
  bool InputEnded = false;
  bool Streams = false;
  bool Dead = false;
  /// The accept, then the last input after the head.
  Clock::time_point LastRead;
  /// The last output, or the start of the wait to send more.
  Clock::time_point LastSent;
  Clock::time_point DrainUntil;

  bool flushed() const noexcept { return Sent == Out.size(); }
  void put(std::string_view Bytes, Clock::time_point Now) {
    if (flushed()) {
      LastSent = Now;
    }
    Out += Bytes;
  }
};

} // namespace

void Responder::reply(HttpReply Reply) {
  std::string Bytes = encodeReply(Reply);
  {
    std::lock_guard<std::mutex> Lock(Mutex);
    if (Cur != Phase::Waiting) {
      return;
    }
    Queue = std::move(Bytes);
    Cur = Phase::Finished;
  }
  Wake->signal();
}

void Responder::startStream() {
  {
    std::lock_guard<std::mutex> Lock(Mutex);
    if (Cur != Phase::Waiting) {
      return;
    }
    Queue = StreamHead;
    Cur = Phase::Streaming;
  }
  Wake->signal();
}

void Responder::write(std::string Bytes) {
  {
    std::lock_guard<std::mutex> Lock(Mutex);
    if (Cur != Phase::Streaming) {
      return;
    }
    if (Held + Queue.size() + Bytes.size() > MaxUnread) {
      Cur = Phase::Gone;
      Queue = std::string();
    } else {
      Queue += Bytes;
    }
  }
  Wake->signal();
}

void Responder::finish() {
  {
    std::lock_guard<std::mutex> Lock(Mutex);
    if (Cur != Phase::Streaming) {
      return;
    }
    Cur = Phase::Finished;
  }
  Wake->signal();
}

bool Responder::gone() const noexcept {
  std::lock_guard<std::mutex> Lock(Mutex);
  return Cur == Phase::Gone;
}

Responder::Phase Responder::take(std::string &Out) {
  std::lock_guard<std::mutex> Lock(Mutex);
  if (Out.empty()) {
    Out = std::exchange(Queue, std::string());
    Held = Out.size();
  }
  return Cur == Phase::Finished && !Queue.empty() ? Phase::Streaming : Cur;
}

bool Responder::hold(size_t Bytes) noexcept {
  std::lock_guard<std::mutex> Lock(Mutex);
  Held = Bytes;
  return Bytes == 0 && !Queue.empty();
}

bool Responder::abandon() noexcept {
  std::lock_guard<std::mutex> Lock(Mutex);
  if (Cur == Phase::Finished) {
    return false;
  }
  Cur = Phase::Gone;
  Queue = std::string();
  return true;
}

struct HttpServer::Impl {
  using Phase = Connection::Phase;

  /// The work of one round and the time of the next one.
  struct Round {
    Clock::time_point Now;
    bool Closing = false;
    std::optional<Clock::time_point> Next;

    void wakeAt(Clock::time_point Time) noexcept {
      Next = Next ? std::min(*Next, Time) : Time;
    }
  };

  ServerLimits Limits;
  ServeAddress Address;
  std::shared_ptr<WakeSource> Wake;
  RequestHandler *Handler = nullptr;
  std::thread Thread;
  std::atomic<bool> NoAccept{false};
  std::atomic<bool> Closing{false};
  /// Written before Closing.
  Clock::time_point CloseUntil;

  // Only for the socket thread once it runs.
  Socket Listener;
  std::vector<std::unique_ptr<Connection>> Connections;
  std::vector<char> Buffer;
  std::optional<Clock::time_point> AcceptAgain;

  /// Send an answer to a request that gets no responder.
  void refuse(Connection &C, const HttpReply &Reply, Clock::time_point Now) {
    C.put(encodeReply(Reply), Now);
    C.Cur = Phase::Sending;
  }

  /// The client sends or takes no more. False when its answer was not
  /// complete, so that nothing is left to do.
  bool lose(Connection &C) {
    if (!C.Answer) {
      return C.Cur != Phase::Reading;
    }
    if (C.Answer->abandon()) {
      Handler->onGone(C.Answer);
      return false;
    }
    return true;
  }

  void acceptAll(Clock::time_point Now) {
    while (Connections.size() < Limits.Connections) {
      Socket Sock = acceptSocket(Listener);
      if (!Sock) {
        if (errno == EINTR || errno == ECONNABORTED) {
          continue;
        }
        if (!isTransient(errno)) {
          AcceptAgain = Now + AcceptPause;
        }
        return;
      }
      if (!Sock.prepare()) {
        continue;
      }
      Sock.set(IPPROTO_TCP, TCP_NODELAY, 1);
      auto C = std::make_unique<Connection>();
      C->Sock = std::move(Sock);
      C->LastRead = Now;
      C->LastSent = Now;
      Connections.push_back(std::move(C));
    }
  }

  /// Hand input to the parser and a whole request to the handler.
  void parse(Connection &C, std::string_view Bytes, Clock::time_point Now) {
    const bool HadHead = C.Parser.hasHead();
    auto Res = C.Parser.feed(Bytes);
    if (C.Parser.hasHead()) {
      C.LastRead = Now;
      if (!HadHead) {
        if (auto Refusal = Handler->onHead(C.Parser.head())) {
          refuse(C, *Refusal, Now);
          return;
        }
      }
    }
    if (!Res) {
      refuse(C, Res.error(), Now);
      return;
    }
    if (C.Parser.done()) {
      C.Cur = Phase::Answering;
      C.Answer = std::shared_ptr<Responder>(new Responder(Wake, Limits.Unread));
      Handler->onRequest(C.Parser.head(), C.Parser.takeBody(), C.Answer);
    } else if (!HadHead && C.Parser.hasHead() && C.Parser.expectsContinue()) {
      C.put(Continue, Now);
    }
  }

  /// Read once; false when the connection is over.
  bool receive(Connection &C, Clock::time_point Now) {
    const ssize_t Count = ::recv(C.Sock.get(), Buffer.data(), Buffer.size(), 0);
    if (Count < 0) {
      if (isTransient(errno)) {
        return true;
      }
      lose(C);
      return false;
    }
    if (Count == 0) {
      C.InputEnded = true;
      return lose(C) && C.Cur != Phase::Draining;
    }
    if (C.Cur == Phase::Reading) {
      parse(C, std::string_view(Buffer.data(), static_cast<size_t>(Count)),
            Now);
    }
    return true;
  }

  /// Send once; false when the client takes nothing any more.
  bool flush(Connection &C, Clock::time_point Now) {
    if (C.flushed()) {
      return true;
    }
    const ssize_t Count = ::send(C.Sock.get(), C.Out.data() + C.Sent,
                                 C.Out.size() - C.Sent, SendFlags);
    if (Count < 0) {
      return isTransient(errno) && Now < C.LastSent + Limits.Stall;
    }
    C.Sent += static_cast<size_t>(Count);
    C.LastSent = Now;
    if (C.flushed()) {
      C.Out = std::string();
      C.Sent = 0;
    }
    return true;
  }

  /// Answer a request that did not arrive in time.
  void checkArrival(Connection &C, Round &R) {
    const auto Limit =
        C.LastRead + (C.Parser.hasHead() ? Limits.Body : Limits.Head);
    if (R.Now < Limit) {
      R.wakeAt(Limit);
      return;
    }
    refuse(C,
           errorReply(408, "request_timeout",
                      "the request did not arrive in time"),
           R.Now);
  }

  /// Fill Out from the responder; false when the client was dropped.
  bool fill(Connection &C, Clock::time_point Now) {
    const bool WasFlushed = C.flushed();
    switch (C.Answer->take(C.Out)) {
    case Responder::Phase::Gone:
      return false;
    case Responder::Phase::Finished:
      C.Cur = Phase::Sending;
      break;
    case Responder::Phase::Streaming:
      if (C.flushed() && Now >= C.LastSent + Limits.Silence) {
        C.put(KeepAlive, Now);
      }
      C.Streams = true;
      break;
    case Responder::Phase::Waiting:
      break;
    }
    if (WasFlushed && !C.flushed()) {
      C.LastSent = Now;
    }
    return true;
  }

  /// Do the work that needs no input; false when the connection is over.
  bool advance(Connection &C, Round &R) {
    if (C.Dead) {
      return false;
    }
    if (C.Cur == Phase::Draining) {
      R.wakeAt(C.DrainUntil);
      return R.Now < C.DrainUntil;
    }
    if (C.Cur == Phase::Reading) {
      if (R.Closing) {
        return false;
      }
      checkArrival(C, R);
    }
    if ((C.Cur == Phase::Answering && !fill(C, R.Now)) || !flush(C, R.Now)) {
      lose(C);
      return false;
    }
    const bool More = C.Answer && C.Answer->hold(C.Out.size() - C.Sent);
    if (!C.flushed()) {
      R.wakeAt(C.LastSent + Limits.Stall);
      return true;
    }
    if (More) {
      R.wakeAt(R.Now);
      return true;
    }
    if (C.Cur == Phase::Sending) {
      ::shutdown(C.Sock.get(), SHUT_WR);
      C.Cur = Phase::Draining;
      C.DrainUntil = R.Now + DrainTime;
      R.wakeAt(C.DrainUntil);
      return !C.InputEnded;
    }
    if (C.Cur == Phase::Answering) {
      if (R.Closing) {
        // An answer that ended just now is still sent.
        R.wakeAt(R.Now);
        return !C.Answer->abandon();
      }
      if (C.Streams) {
        R.wakeAt(C.LastSent + Limits.Silence);
      }
    }
    return true;
  }

  /// Wait until Next, input, room for output or a wake, and take the input.
  void waitInput(Round &R) {
    std::vector<PollEntry> Entries{{Wake->getHandle(), false, false}};
    // The connection of each entry; none for the wake source and Listener.
    std::vector<Connection *> Owners{nullptr};
    auto Watch = [&](const Socket &Sock, bool Write, Connection *Owner) {
      Entries.push_back({static_cast<uint64_t>(Sock.get()), Write, false});
      Owners.push_back(Owner);
    };
    for (const auto &C : Connections) {
      if (!C->InputEnded) {
        Watch(C->Sock, false, C.get());
      }
      if (!C->flushed()) {
        Watch(C->Sock, true, C.get());
      }
    }
    if (AcceptAgain && R.Now >= *AcceptAgain) {
      AcceptAgain.reset();
    }
    if (Listener && Connections.size() < Limits.Connections) {
      if (AcceptAgain) {
        R.wakeAt(*AcceptAgain);
      } else {
        Watch(Listener, false, nullptr);
      }
    }
    Poll::wait(Entries, R.Next);

    // Before the state is read again, so that no signal is lost.
    Wake->drain();
    const auto Now = Clock::now();
    for (size_t I = 1; I < Entries.size(); ++I) {
      if (!Entries[I].Ready || Entries[I].Write) {
        continue;
      }
      if (Owners[I] == nullptr) {
        acceptAll(Now);
      } else {
        Owners[I]->Dead = !receive(*Owners[I], Now);
      }
    }
  }

  void run() {
    Buffer.resize(ReadBytes);
    while (true) {
      Round R;
      R.Now = Clock::now();
      R.Closing = Closing.load(std::memory_order_acquire);
      if (R.Closing || NoAccept.load(std::memory_order_acquire)) {
        Listener.reset();
      }
      Connections.erase(
          std::remove_if(Connections.begin(), Connections.end(),
                         [&](const auto &C) { return !advance(*C, R); }),
          Connections.end());
      if (R.Closing) {
        if (Connections.empty() || R.Now >= CloseUntil) {
          break;
        }
        R.wakeAt(CloseUntil);
      }
      if (const auto Time = Handler->onTimer(R.Now)) {
        R.wakeAt(*Time);
      }
      waitInput(R);
    }
    for (const auto &C : Connections) {
      if (C->Answer) {
        C->Answer->abandon();
      }
    }
    Connections.clear();
  }
};

cxx20::expected<bool, std::string> isLoopback(const ServeAddress &Address) {
  const auto Found = resolve(Address);
  if (!Found) {
    return cxx20::unexpected(Found.error());
  }
  return !remoteAddress(*Found);
}

HttpServer::HttpServer(std::unique_ptr<Impl> I) noexcept : Self(std::move(I)) {}

HttpServer::~HttpServer() noexcept { close(Clock::now()); }

cxx20::expected<std::unique_ptr<HttpServer>, std::string>
HttpServer::listen(const ServeAddress &Address, bool LoopbackOnly,
                   ServerLimits Limits) {
  const auto Found = resolve(Address);
  if (!Found) {
    return cxx20::unexpected(Found.error());
  }
  if (LoopbackOnly) {
    if (const auto Remote = remoteAddress(*Found)) {
      return cxx20::unexpected("the address " + *Remote + " of the host " +
                               Address.Host + " is not a loopback address");
    }
  }
  auto Wake = WakeSource::create();
  if (!Wake) {
    return cxx20::unexpected(std::string("the wake source could not open"));
  }
  std::string Problem = "the host has no address";
  for (const addrinfo *A = Found->get(); A != nullptr; A = A->ai_next) {
    Socket Sock = openSocket(*A);
    std::optional<ServeAddress> Bound;
    if (Sock && Sock.prepare() && Sock.set(SOL_SOCKET, SO_REUSEADDR, 1) &&
        ::bind(Sock.get(), A->ai_addr, A->ai_addrlen) == 0 &&
        ::listen(Sock.get(), SOMAXCONN) == 0) {
      Bound = boundAddress(Sock);
    }
    if (!Bound) {
      Problem = errorText(errno);
      continue;
    }
    auto I = std::make_unique<Impl>();
    I->Limits = Limits;
    I->Address = std::move(*Bound);
    I->Wake = std::make_shared<WakeSource>(std::move(*Wake));
    I->Listener = std::move(Sock);
    return std::unique_ptr<HttpServer>(new HttpServer(std::move(I)));
  }
  return cxx20::unexpected("could not listen on port " +
                           std::to_string(Address.Port) + " of " +
                           Address.Host + ": " + Problem);
}

const ServeAddress &HttpServer::address() const noexcept {
  return Self->Address;
}

void HttpServer::start(RequestHandler &Handler) {
  Self->Handler = &Handler;
  Self->Thread = std::thread([I = Self.get()]() { I->run(); });
}

void HttpServer::wake() const noexcept { Self->Wake->signal(); }

void HttpServer::stopAccepting() noexcept {
  Self->NoAccept.store(true, std::memory_order_release);
  wake();
}

void HttpServer::close(Clock::time_point Until) noexcept {
  if (Self->Thread.joinable()) {
    Self->CloseUntil = Until;
    Self->Closing.store(true, std::memory_order_release);
    wake();
    Self->Thread.join();
  }
  Self->Listener.reset();
}

} // namespace Agent
} // namespace WasmEdge
