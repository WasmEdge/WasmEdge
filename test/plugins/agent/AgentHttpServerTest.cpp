// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/http.h"
#include "core/jsonread.h"
#include "serve/httprequest.h"
#include "serve/httpserver.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <gtest/gtest.h>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

using namespace WasmEdge::Agent;
using namespace std::literals;

struct Parsed {
  /// 200 for a whole request, 0 for a request that needs more bytes.
  uint16_t Status = 0;
  std::string Path;
  std::string Body;
};

// Feed the bytes in pieces of Step bytes.
Parsed parse(std::string_view Bytes, size_t Step = std::string_view::npos) {
  RequestParser Parser;
  while (!Bytes.empty()) {
    const std::string_view Piece = Bytes.substr(0, Step);
    Bytes.remove_prefix(Piece.size());
    if (auto Res = Parser.feed(Piece); !Res) {
      return {Res.error().Status, {}, std::move(Res.error().Body)};
    }
  }
  if (!Parser.done()) {
    return {};
  }
  return {200, Parser.head().Path, Parser.takeBody()};
}

// A POST with a Host header, the given header lines and the bytes after them.
std::string post(std::string_view Lines, std::string_view Rest = {}) {
  return "POST /run HTTP/1.1\r\nHost: a\r\n" + std::string(Lines) + "\r\n" +
         std::string(Rest);
}

uint16_t statusOf(std::string_view Bytes) { return parse(Bytes).Status; }

using Clock = std::chrono::steady_clock;

constexpr auto Patience = 20s;

bool eventually(const std::function<bool()> &Check) {
  const auto Until = Clock::now() + Patience;
  while (!Check()) {
    if (Clock::now() >= Until) {
      return false;
    }
    std::this_thread::sleep_for(1ms);
  }
  return true;
}

/// A plain socket to the server. Window limits the receive buffer.
class Client {
public:
  explicit Client(uint16_t Port, int Window = 0)
      : Fd(::socket(AF_INET, SOCK_STREAM, 0)) {
#ifdef SO_NOSIGPIPE
    const int On = 1;
    ::setsockopt(Fd, SOL_SOCKET, SO_NOSIGPIPE, &On, sizeof(On));
#endif
    if (Window > 0) {
      ::setsockopt(Fd, SOL_SOCKET, SO_RCVBUF, &Window, sizeof(Window));
    }
    sockaddr_in Address{};
    Address.sin_family = AF_INET;
    Address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    Address.sin_port = htons(Port);
    Connected = ::connect(Fd, reinterpret_cast<sockaddr *>(&Address),
                          sizeof(Address)) == 0;
  }
  Client(uint16_t Port, std::string_view Bytes) : Client(Port) { send(Bytes); }
  ~Client() { close(); }
  Client(const Client &) = delete;
  Client &operator=(const Client &) = delete;

  bool connected() const noexcept { return Connected; }

  bool send(std::string_view Bytes) {
#ifdef MSG_NOSIGNAL
    constexpr int Flags = MSG_NOSIGNAL;
#else
    constexpr int Flags = 0;
#endif
    while (!Bytes.empty()) {
      const ssize_t Count = ::send(Fd, Bytes.data(), Bytes.size(), Flags);
      if (Count <= 0) {
        return false;
      }
      Bytes.remove_prefix(static_cast<size_t>(Count));
    }
    return true;
  }

  /// Read until the text so far holds Text; false at the end or after Time.
  bool readUntil(std::string_view Text,
                 std::chrono::milliseconds Time = Patience) {
    const auto Until = Clock::now() + Time;
    while (Seen.find(Text) == std::string::npos) {
      if (!readSome(Until)) {
        return false;
      }
    }
    return true;
  }

  /// All bytes until the server closes; a reset or a timeout fails the test.
  std::string readAll() {
    const auto Until = Clock::now() + Patience;
    while (readSome(Until)) {
    }
    EXPECT_TRUE(Ended) << "the connection did not end cleanly";
    return Seen;
  }

  /// Whether the server closes, cleanly or with a reset, without a byte.
  bool closesEmpty() {
    const auto Until = Clock::now() + Patience;
    while (readSome(Until)) {
    }
    return (Ended || Reset) && Seen.empty();
  }

  const std::string &seen() const noexcept { return Seen; }

  void close() noexcept {
    if (Fd >= 0) {
      ::close(Fd);
    }
    Fd = -1;
  }

private:
  bool readSome(Clock::time_point Until) {
    const auto Left =
        std::chrono::ceil<std::chrono::milliseconds>(Until - Clock::now());
    pollfd Entry{Fd, POLLIN, 0};
    if (Left.count() <= 0 ||
        ::poll(&Entry, 1, static_cast<int>(Left.count())) <= 0) {
      return false;
    }
    std::array<char, 16384> Buffer;
    const ssize_t Count = ::recv(Fd, Buffer.data(), Buffer.size(), 0);
    Ended = Count == 0;
    Reset = Count < 0;
    if (Count <= 0) {
      return false;
    }
    Seen.append(Buffer.data(), static_cast<size_t>(Count));
    return true;
  }

  int Fd;
  bool Connected = false;
  bool Ended = false;
  bool Reset = false;
  std::string Seen;
};

/// Keeps what the server calls. A path /refuse is refused at the head, and
/// /echo gets its body back at once.
class Recorder final : public RequestHandler {
public:
  std::optional<HttpReply> onHead(const RequestHead &Head) override {
    ++Heads;
    if (Head.Path == "/refuse") {
      return errorReply(401, "unauthorized", "no");
    }
    return std::nullopt;
  }

  void onRequest(const RequestHead &Head, std::string Body,
                 std::shared_ptr<Responder> To) override {
    if (Head.Path == "/echo") {
      HttpReply Reply;
      Reply.Headers.emplace_back("X-Test", "1");
      Reply.Body = std::move(Body);
      To->reply(std::move(Reply));
    }
    std::lock_guard<std::mutex> Lock(Mutex);
    Waiting.push_back(std::move(To));
  }

  void onGone(const std::shared_ptr<Responder> &To) override {
    EXPECT_TRUE(To->gone());
    ++Gone;
  }

  std::optional<Clock::time_point> onTimer(Clock::time_point Now) override {
    std::lock_guard<std::mutex> Lock(Mutex);
    if (Alarm && Now >= *Alarm) {
      Alarm.reset();
      Rang = Now;
    }
    return Alarm;
  }

  void setAlarm(Clock::time_point Time) {
    std::lock_guard<std::mutex> Lock(Mutex);
    Alarm = Time;
  }

  std::optional<Clock::time_point> rang() {
    std::lock_guard<std::mutex> Lock(Mutex);
    return Rang;
  }

  /// The responder of the request with this index; waits for the request.
  std::shared_ptr<Responder> responder(size_t Index = 0) {
    std::shared_ptr<Responder> Out;
    EXPECT_TRUE(eventually([&]() {
      std::lock_guard<std::mutex> Lock(Mutex);
      if (Index < Waiting.size()) {
        Out = Waiting[Index];
      }
      return Out != nullptr;
    }));
    return Out;
  }

  std::atomic<int> Heads{0};
  std::atomic<int> Gone{0};

private:
  std::mutex Mutex;
  std::vector<std::shared_ptr<Responder>> Waiting;
  std::optional<Clock::time_point> Alarm;
  std::optional<Clock::time_point> Rang;
};

/// A running server on 127.0.0.1 with its handler.
struct Rig {
  explicit Rig(ServerLimits Limits = {}) {
    auto Res = HttpServer::listen({"127.0.0.1", 0}, true, Limits);
    if (!Res) {
      ADD_FAILURE() << Res.error();
      std::abort();
    }
    Server = std::move(*Res);
    Server->start(Handler);
  }
  uint16_t port() const noexcept { return Server->address().Port; }

  Recorder Handler;
  std::unique_ptr<HttpServer> Server;
};

std::string get(std::string_view Path) {
  return "GET " + std::string(Path) + " HTTP/1.1\r\nHost: a\r\n\r\n";
}

bool startsWith(std::string_view Text, std::string_view Start) {
  return Text.substr(0, Start.size()) == Start;
}

TEST(AgentHttpServerTest, Parser) {
  // Test the request parser.
  //   1.  A body with a length, whole and split at each byte
  //   2.  A chunked body with a trailer
  //   3.  Two forms of the body length
  //   4.  Lengths that are not valid
  //   5.  A transfer coding that is not known
  //   6.  A head that is too large
  //   7.  A body that is too large
  //   8.  Malformed lines
  //   9.  The Host header
  //   10. The Expect header
  //   11. The text of an error

  // 1. A body with a length, whole and split at each byte
  {
    const std::string Bytes = "POST /v1/responses?x=1 HTTP/1.1\r\nHost: a\r\n"
                              "Content-Length: 5\r\n\r\nhello";
    for (size_t Split = 0; Split <= Bytes.size(); ++Split) {
      RequestParser Parser;
      ASSERT_TRUE(Parser.feed(std::string_view(Bytes).substr(0, Split)));
      EXPECT_EQ(Parser.done(), Split == Bytes.size());
      ASSERT_TRUE(Parser.feed(std::string_view(Bytes).substr(Split)));
      ASSERT_TRUE(Parser.done()) << Split;
      EXPECT_EQ(Parser.head().Method, "POST");
      EXPECT_EQ(Parser.head().Path, "/v1/responses");
      EXPECT_EQ(Parser.head().header("content-LENGTH"), "5"sv);
      EXPECT_EQ(Parser.head().header("x-none"), std::nullopt);
      EXPECT_EQ(Parser.takeBody(), "hello");
    }
    EXPECT_EQ(parse(Bytes, 1).Body, "hello");
    EXPECT_EQ(statusOf("GET /x HTTP/1.1\r\nHost: a\r\n\r\n"), 200);
  }

  // 2. A chunked body with a trailer
  {
    const std::string Bytes =
        post("Transfer-Encoding: Chunked\r\n",
             "2\r\nhe\r\n3;a=b\r\nllo\r\n0\r\nX-Sum: 1\r\n\r\n");
    EXPECT_EQ(parse(Bytes).Body, "hello");
    EXPECT_EQ(parse(Bytes, 1).Body, "hello");
    EXPECT_EQ(statusOf(Bytes.substr(0, Bytes.size() - 2)), 0);
    EXPECT_EQ(statusOf(post("Transfer-Encoding: chunked\r\n", "2\r\nheX\r\n")),
              400);
  }

  // 3. Two forms of the body length
  EXPECT_EQ(
      statusOf(post("Content-Length: 5\r\nTransfer-Encoding: chunked\r\n")),
      400);
  EXPECT_EQ(statusOf(post("Content-Length: 5\r\nContent-Length: 6\r\n")), 400);
  EXPECT_EQ(
      parse(post("Content-Length: 5\r\nContent-Length: 5\r\n", "hello")).Body,
      "hello");

  // 4. Lengths that are not valid
  for (const auto Length :
       {"-1"sv, "+5"sv, "5x"sv, ""sv, "0x5"sv, "5, 5"sv,
        "10000000000000000000"sv, "99999999999999999999"sv}) {
    EXPECT_EQ(statusOf(post("Content-Length: " + std::string(Length) + "\r\n")),
              400)
        << Length;
  }
  for (const auto Size : {"10000000000000000"sv, "-1"sv, ""sv, "0x5"sv, "5 5"sv,
                          " 5"sv, "5;a\x01"sv}) {
    EXPECT_EQ(statusOf(post("Transfer-Encoding: chunked\r\n",
                            std::string(Size) + "\r\n")),
              400)
        << Size;
  }

  // 5. A transfer coding that is not known
  EXPECT_EQ(statusOf(post("Transfer-Encoding: gzip\r\n")), 501);
  EXPECT_EQ(statusOf(post("Transfer-Encoding: gzip, chunked\r\n")), 501);
  EXPECT_EQ(statusOf(post("Transfer-Encoding: gzip\r\n"
                          "Transfer-Encoding: chunked\r\n")),
            501);

  // 6. A head that is too large
  {
    const size_t Frame = post("X: \r\n").size();
    auto WithSize = [Frame](size_t Size) {
      return post("X: " + std::string(Size - Frame, 'a') + "\r\n");
    };
    EXPECT_EQ(statusOf(WithSize(MaxHeadBytes)), 200);
    EXPECT_EQ(statusOf(WithSize(MaxHeadBytes + 1)), 431);
    EXPECT_EQ(parse(WithSize(MaxHeadBytes + 1), 1000).Status, 431);
    std::string Lines;
    for (size_t I = 1; I < MaxHeaderLines; ++I) {
      Lines += "X: a\r\n";
    }
    EXPECT_EQ(statusOf(post(Lines)), 200);
    EXPECT_EQ(statusOf(post(Lines + "X: a\r\n")), 431);
    EXPECT_EQ(statusOf(post("Transfer-Encoding: chunked\r\n",
                            "0\r\nX: " + std::string(MaxHeadBytes, 'a'))),
              431);
  }

  // 7. A body that is too large
  {
    EXPECT_EQ(statusOf(post("Content-Length: 16777216\r\n")), 0);
    EXPECT_EQ(statusOf(post("Content-Length: 16777217\r\n")), 413);
    const std::string Half(MaxJsonBytes / 2, 'a');
    const std::string Chunks =
        "800000\r\n" + Half + "\r\n800000\r\n" + Half + "\r\n";
    const auto Whole =
        parse(post("Transfer-Encoding: chunked\r\n", Chunks + "0\r\n\r\n"));
    EXPECT_EQ(Whole.Status, 200);
    EXPECT_EQ(Whole.Body.size(), MaxJsonBytes);
    EXPECT_EQ(
        statusOf(post("Transfer-Encoding: chunked\r\n", Chunks + "1\r\n")),
        413);
    EXPECT_EQ(statusOf(post("Transfer-Encoding: chunked\r\n", "1000001\r\n")),
              413);
  }

  // 8. Malformed lines
  for (const auto Line :
       {"X : a\r\n"sv, "X: a\r\n b\r\n"sv, "X: a\nb\r\n"sv, "X: a\rb\r\n"sv,
        "X: a\0b\r\n"sv, "X\r\n"sv, ": a\r\n"sv, "X: a\n"sv}) {
    EXPECT_EQ(statusOf(post(Line)), 400) << Line;
  }
  for (const auto Line :
       {"GET / HTTP/2.0"sv, "GET / HTTP/1.2"sv, "GET / http/1.1"sv, "GET /"sv,
        "GET http://a/ HTTP/1.1"sv, "GET a HTTP/1.1"sv, "OPTIONS * HTTP/1.1"sv,
        "GET  / HTTP/1.1"sv, "GET / x HTTP/1.1"sv, " / HTTP/1.1"sv,
        "G(T / HTTP/1.1"sv, "GET /\t HTTP/1.1"sv, ""sv}) {
    EXPECT_EQ(statusOf(std::string(Line) + "\r\nHost: a\r\n\r\n"), 400) << Line;
  }

  // 9. The Host header
  EXPECT_EQ(statusOf("GET / HTTP/1.1\r\n\r\n"), 400);
  EXPECT_EQ(statusOf("GET / HTTP/1.1\r\nHost: a\r\nhost: a\r\n\r\n"), 400);
  EXPECT_EQ(statusOf("GET / HTTP/1.0\r\n\r\n"), 200);

  // 10. The Expect header
  {
    RequestParser Parser;
    ASSERT_TRUE(
        Parser.feed(post("Expect: 100-Continue\r\nContent-Length: 5\r\n")));
    EXPECT_TRUE(Parser.hasHead());
    EXPECT_FALSE(Parser.done());
    EXPECT_TRUE(Parser.expectsContinue());
    RequestParser Plain;
    ASSERT_TRUE(Plain.feed(post("Content-Length: 5\r\n")));
    EXPECT_FALSE(Plain.expectsContinue());
  }

  // 11. The text of an error
  {
    const auto Refused = parse(post("Content-Length: \xff\xfesecret\r\n"));
    EXPECT_EQ(Refused.Status, 400);
    EXPECT_EQ(Refused.Body.find("secret"), std::string::npos);
    EXPECT_EQ(Refused.Body.find('\xff'), std::string::npos);
    const auto Reply = errorReply(400, "bad", "a \"b\"", "input");
    EXPECT_EQ(Reply.Status, 400);
    EXPECT_EQ(Reply.Body,
              R"({"error":{"message":"a \"b\"","type":"invalid_request_error",)"
              R"("param":"input","code":"bad"}})");
    EXPECT_EQ(findHeader(Reply.Headers, "x-should-retry"), "false"sv);
    EXPECT_EQ(errorReply(503, "unavailable", "c").Body,
              R"({"error":{"message":"c","type":"server_error",)"
              R"("param":null,"code":"unavailable"}})");
  }
}

TEST(AgentHttpServerTest, Server) {
  // Test the HTTP server.
  //   1.  A reply
  //   2.  A refusal while the body is on its way
  //   3.  100 Continue
  //   4.  A stream from another thread
  //   5.  A comment line in a quiet stream
  //   6.  A client that leaves
  //   7.  A client that leaves too much unread
  //   8.  A client that stops reading
  //   9.  Requests that do not arrive in time
  //   10. More clients than connections
  //   11. No more clients
  //   12. The timer
  //   13. A close with answers in progress
  //   14. A parse error after the head

  // 1. A reply
  {
    Rig R;
    Client C(R.port(), "POST /echo HTTP/1.1\r\nHost: a\r\n"
                       "Content-Length: 2\r\n\r\n{}");
    EXPECT_EQ(C.readAll(), "HTTP/1.1 200 OK\r\n"
                           "Content-Type: application/json\r\n"
                           "Content-Length: 2\r\n"
                           "Connection: close\r\n"
                           "X-Test: 1\r\n\r\n{}");
    // A reply that needs many sends, to a client that sent too much.
    const std::string Big(4 * 1024 * 1024, 'a');
    Client D(R.port());
    std::thread Sender([&]() {
      D.send("POST /echo HTTP/1.1\r\nHost: a\r\nContent-Length: " +
             std::to_string(Big.size()) + "\r\n\r\n" + Big + "\r\n");
    });
    const std::string Seen = D.readAll();
    Sender.join();
    EXPECT_EQ(Seen.substr(Seen.find("\r\n\r\n") + 4), Big);
    C.close();
    D.close();
    R.Server->close(Clock::now() + Patience);
    EXPECT_EQ(R.Handler.Gone, 0);
  }

  // 2. A refusal while the body is on its way
  {
    Rig R;
    Client C(R.port());
    ASSERT_TRUE(C.send("POST /refuse HTTP/1.1\r\nHost: a\r\n"
                       "Content-Length: 1048576\r\n\r\n"));
    ASSERT_TRUE(C.readUntil("unauthorized"));
    EXPECT_TRUE(C.send(std::string(1048576, 'a')));
    const std::string Seen = C.readAll();
    EXPECT_TRUE(startsWith(Seen, "HTTP/1.1 401 Unauthorized\r\n")) << Seen;
    EXPECT_EQ(Seen.substr(Seen.size() - 2), "}}");
    // The whole body is there before the client reads.
    Client D(R.port());
    EXPECT_TRUE(D.send("POST /refuse HTTP/1.1\r\nHost: a\r\n"
                       "Content-Length: 1048576\r\n\r\n" +
                       std::string(1048576, 'a')));
    EXPECT_EQ(D.readAll(), Seen);
    EXPECT_EQ(R.Handler.Gone, 0);
  }

  // 3. 100 Continue
  {
    Rig R;
    const auto Lines = " HTTP/1.1\r\nHost: a\r\nExpect: 100-continue\r\n"
                       "Content-Length: 2\r\n\r\n"s;
    Client C(R.port(), "POST /echo" + Lines);
    ASSERT_TRUE(C.readUntil("\r\n\r\n"));
    EXPECT_EQ(C.seen(), "HTTP/1.1 100 Continue\r\n\r\n");
    EXPECT_EQ(R.Handler.Heads, 1);
    C.send("{}");
    EXPECT_NE(C.readAll().find("HTTP/1.1 200 OK"), std::string::npos);
    Client D(R.port(), "POST /refuse" + Lines);
    EXPECT_TRUE(startsWith(D.readAll(), "HTTP/1.1 401 "));
  }

  // 4. A stream from another thread
  {
    Rig R;
    Client C(R.port(), get("/stream"));
    auto To = R.Handler.responder();
    ASSERT_TRUE(To);
    std::thread([&]() {
      To->startStream();
      To->write("data: 1\n\n");
      To->write("data: 2\n\n");
      To->write("data: 3\n\n");
      To->finish();
      To->write("data: 4\n\n");
    }).join();
    EXPECT_EQ(C.readAll(), "HTTP/1.1 200 OK\r\n"
                           "Content-Type: text/event-stream\r\n"
                           "Cache-Control: no-cache\r\n"
                           "X-Accel-Buffering: no\r\n"
                           "Connection: close\r\n\r\n"
                           "data: 1\n\ndata: 2\n\ndata: 3\n\n");
    EXPECT_FALSE(To->gone());
  }

  // 5. A comment line in a quiet stream
  {
    ServerLimits Limits;
    Limits.Silence = 50ms;
    Rig R(Limits);
    Client C(R.port(), get("/stream"));
    auto To = R.Handler.responder();
    ASSERT_TRUE(To);
    // No status line before the answer starts.
    EXPECT_FALSE(C.readUntil("H", 100ms));
    To->startStream();
    EXPECT_TRUE(C.readUntil("\r\n\r\n:"));
    To->write("data: 1\n\n");
    EXPECT_TRUE(C.readUntil("\n\ndata: 1\n\n:"));
    To->finish();
    C.readAll();
  }

  // 6. A client that leaves
  {
    Rig R;
    Client C(R.port(), get("/stream"));
    Client D(R.port(), get("/wait"));
    auto First = R.Handler.responder(0);
    auto Second = R.Handler.responder(1);
    ASSERT_TRUE(First && Second);
    First->startStream();
    First->write("data: 1\n\n");
    const auto Start = Clock::now();
    C.close();
    D.close();
    EXPECT_TRUE(eventually([&]() { return R.Handler.Gone == 2; }));
    EXPECT_LT(Clock::now() - Start, 5s);
    EXPECT_TRUE(First->gone());
    EXPECT_TRUE(Second->gone());
    First->write("data: 2\n\n");
    First->finish();
    Second->reply({});
    R.Server->close(Clock::now() + Patience);
    EXPECT_EQ(R.Handler.Gone, 2);
    // The responder outlives the server.
    R.Server.reset();
    First->write("data: 3\n\n");
    EXPECT_TRUE(First->gone());
  }

  // 7. A client that leaves too much unread
  {
    ServerLimits Limits;
    Limits.Unread = 64 * 1024;
    Rig R(Limits);
    Client C(R.port(), 4096);
    C.send(get("/stream"));
    auto To = R.Handler.responder();
    ASSERT_TRUE(To);
    To->startStream();
    const auto Start = Clock::now();
    const std::string Piece(16 * 1024, 'a');
    EXPECT_TRUE(eventually([&]() {
      const auto Before = Clock::now();
      To->write(Piece);
      EXPECT_LT(Clock::now() - Before, 5s);
      return To->gone();
    }));
    EXPECT_TRUE(eventually([&]() { return R.Handler.Gone == 1; }));
    EXPECT_LT(Clock::now() - Start, Patience);
  }

  // 8. A client that stops reading
  {
    ServerLimits Limits;
    Limits.Stall = 100ms;
    Rig R(Limits);
    Client C(R.port(), 4096);
    C.send(get("/stream"));
    auto To = R.Handler.responder();
    ASSERT_TRUE(To);
    To->startStream();
    // Less than Unread, but more than the buffers of the sockets.
    To->write(std::string(12 * 1024 * 1024, 'a'));
    EXPECT_FALSE(To->gone());
    EXPECT_TRUE(eventually([&]() { return R.Handler.Gone == 1; }));
    EXPECT_TRUE(To->gone());
  }

  // 9. Requests that do not arrive in time
  {
    ServerLimits Limits;
    Limits.Head = 100ms;
    Limits.Body = 500ms;
    Rig R(Limits);
    Client C(R.port(), "GET / HT");
    Client D(R.port(), "POST / HTTP/1.1\r\nHost: a\r\n"
                       "Content-Length: 4\r\n\r\nab");
    EXPECT_TRUE(startsWith(C.readAll(), "HTTP/1.1 408 Request Timeout\r\n"));
    EXPECT_TRUE(startsWith(D.readAll(), "HTTP/1.1 408 Request Timeout\r\n"));
    // Progress of the body keeps the request for longer than the limit.
    Client E(R.port(), "POST /echo HTTP/1.1\r\nHost: a\r\n"
                       "Content-Length: 6\r\n\r\n");
    for (int I = 0; I < 6; ++I) {
      std::this_thread::sleep_for(100ms);
      E.send("a");
    }
    EXPECT_TRUE(startsWith(E.readAll(), "HTTP/1.1 200 "));
  }

  // 10. More clients than connections
  {
    ServerLimits Limits;
    Limits.Connections = 2;
    Rig R(Limits);
    Client C(R.port(), get("/wait"));
    Client D(R.port(), get("/wait"));
    auto First = R.Handler.responder(0);
    ASSERT_TRUE(First && R.Handler.responder(1));
    Client E(R.port(), get("/echo"));
    EXPECT_FALSE(E.readUntil("H", 100ms));
    EXPECT_EQ(R.Handler.Heads, 2);
    First->reply({});
    C.readAll();
    C.close();
    EXPECT_TRUE(startsWith(E.readAll(), "HTTP/1.1 200 "));
  }

  // 11. No more clients
  {
    Rig R;
    Client C(R.port(), get("/stream"));
    auto To = R.Handler.responder();
    ASSERT_TRUE(To);
    To->startStream();
    R.Server->stopAccepting();
    EXPECT_TRUE(eventually([&]() { return !Client(R.port()).connected(); }));
    To->write("data: 1\n\n");
    To->finish();
    EXPECT_NE(C.readAll().find("data: 1\n\n"), std::string::npos);
    EXPECT_EQ(R.Handler.Gone, 0);
  }

  // 12. The timer
  {
    Rig R;
    const auto Time = Clock::now() + 50ms;
    R.Handler.setAlarm(Time);
    R.Server->wake();
    EXPECT_TRUE(eventually([&]() { return R.Handler.rang().has_value(); }));
    EXPECT_GE(*R.Handler.rang(), Time);
    EXPECT_LT(*R.Handler.rang(), Time + 1s);
  }

  // 13. A close with answers in progress
  {
    Rig R;
    Client C(R.port(), get("/stream"));
    Client D(R.port(), get("/wait"));
    Client E(R.port(), "GET /half");
    auto First = R.Handler.responder(0);
    auto Second = R.Handler.responder(1);
    ASSERT_TRUE(First && Second);
    const std::string Big(4 * 1024 * 1024, 'a');
    std::thread Reader([&]() {
      EXPECT_NE(C.readAll().find(Big), std::string::npos);
      C.close();
    });
    std::thread([&]() {
      First->startStream();
      First->write(Big);
      First->finish();
    }).join();
    R.Server->close(Clock::now() + Patience);
    Reader.join();
    EXPECT_FALSE(First->gone());
    EXPECT_TRUE(Second->gone());
    EXPECT_EQ(D.readAll(), "");
    // The server did not read what E sent, so a reset is fine too.
    EXPECT_TRUE(E.closesEmpty());
    EXPECT_EQ(R.Handler.Gone, 0);
  }

  // 14. A parse error after the head
  {
    Rig R;
    const auto Lines =
        " HTTP/1.1\r\nHost: a\r\nContent-Length: 16777217\r\n\r\n"s;
    Client C(R.port(), "POST /echo" + Lines);
    EXPECT_TRUE(startsWith(C.readAll(), "HTTP/1.1 413 Content Too Large\r\n"));
    Client D(R.port(), "POST /refuse" + Lines);
    EXPECT_TRUE(startsWith(D.readAll(), "HTTP/1.1 401 "));
  }
}

TEST(AgentHttpServerTest, Listen) {
  // Test the listening socket.
  //   1. A free port
  //   2. An IPv6 address
  //   3. Addresses that are not loopback
  //   4. A port in use
  //   5. A host that does not resolve
  //   6. A name

  // 1. A free port
  auto First = HttpServer::listen({"127.0.0.1", 0}, true, {});
  ASSERT_TRUE(First) << First.error();
  EXPECT_EQ((*First)->address().Host, "127.0.0.1");
  EXPECT_NE((*First)->address().Port, 0);
  EXPECT_TRUE(Client((*First)->address().Port).connected());

  // 2. An IPv6 address
  {
    const int Fd = ::socket(AF_INET6, SOCK_STREAM, 0);
    sockaddr_in6 Address{};
    Address.sin6_family = AF_INET6;
    Address.sin6_addr = in6addr_loopback;
    if (Fd >= 0 && ::bind(Fd, reinterpret_cast<sockaddr *>(&Address),
                          sizeof(Address)) == 0) {
      auto Res = HttpServer::listen({"::1", 0}, true, {});
      ASSERT_TRUE(Res) << Res.error();
      EXPECT_EQ((*Res)->address().Host, "::1");
      EXPECT_NE((*Res)->address().Port, 0);
    }
    if (Fd >= 0) {
      ::close(Fd);
    }
  }

  // 3. Addresses that are not loopback
  {
    auto Res = HttpServer::listen({"0.0.0.0", 0}, true, {});
    ASSERT_FALSE(Res);
    EXPECT_NE(Res.error().find("0.0.0.0"), std::string::npos);
    EXPECT_EQ(isLoopback({"0.0.0.0", 0}), false);
    EXPECT_EQ(isLoopback({"127.0.0.1", 0}), true);
  }

  // 4. A port in use
  {
    const uint16_t Port = (*First)->address().Port;
    auto Res = HttpServer::listen({"127.0.0.1", Port}, true, {});
    ASSERT_FALSE(Res);
    EXPECT_NE(Res.error().find(std::to_string(Port)), std::string::npos);
    (*First)->close(Clock::now());
    EXPECT_TRUE(HttpServer::listen({"127.0.0.1", Port}, true, {}));
  }

  // 5. A host that does not resolve
  EXPECT_FALSE(HttpServer::listen({"127.0.0.1:80", 0}, true, {}));
  EXPECT_FALSE(isLoopback({"127.0.0.1:80", 0}));

  // 6. A name
  {
    auto Res = HttpServer::listen({"localhost", 0}, true, {});
    ASSERT_TRUE(Res) << Res.error();
    const std::string Host = (*Res)->address().Host;
    EXPECT_TRUE(Host == "::1" || startsWith(Host, "127.")) << Host;
  }
}

} // namespace
