// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/http.h"
#include "core/net.h"
#include "testserver.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace WasmEdge::Agent;
using namespace std::literals;

// Feed a whole response and return the body, or the error text.
std::string readResponse(std::string_view Bytes, bool &Ended) {
  ResponseParser Parser;
  std::string Body;
  auto Res = Parser.feed(Bytes, Body);
  if (!Res) {
    Ended = false;
    return "ERR:" + Res.error();
  }
  Ended = *Res;
  return Body;
}

using AgentTest::SeenRequest;
using AgentTest::ServerScript;
using AgentTest::ServerStep;
using AgentTest::TestServer;
using Clock = std::chrono::steady_clock;

HttpRequest makeRequest(uint16_t Port, bool Tls = false,
                        std::string Body = "{}") {
  HttpRequest Request;
  Request.Target.Tls = Tls;
  Request.Target.Host = "127.0.0.1";
  Request.Target.Port = Port;
  Request.Target.Path = "/v1/chat";
  Request.Headers.emplace_back("Content-Type", "application/json");
  Request.Body = std::move(Body);
  return Request;
}

std::unique_ptr<PollWait> makeWait() {
  auto Res = PollWait::create();
  EXPECT_TRUE(Res);
  return Res ? std::move(*Res) : nullptr;
}

// Read the whole body, or the failure of the first read that fails.
cxx20::expected<std::string, HttpFailure> readAll(HttpExchange &Exchange,
                                                  IoWait &Wait) {
  std::string Body;
  while (true) {
    auto Res = Exchange.read(Wait);
    if (!Res) {
      return cxx20::unexpected(Res.error());
    }
    if (!*Res) {
      return Body;
    }
    Body += **Res;
  }
}

ServerScript respond(std::vector<ServerStep> Steps,
                     ServerScript::Read Mode = ServerScript::Read::Request) {
  ServerScript Script;
  Script.Mode = Mode;
  Script.Steps = std::move(Steps);
  return Script;
}

std::chrono::milliseconds since(Clock::time_point Start) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() -
                                                               Start);
}

// Test parseUrl and isLoopbackHost.
// 1. An https URL with a path.
// 2. A bracketed IPv6 host with a port and a query.
// 3. The default port of http and an empty path.
// 4. URLs that are refused.
// 5. Loopback hosts.
// 6. Bytes that are not allowed in a URL.
TEST(AgentHttpTest, Url) {
  // An https URL with a path.
  {
    auto Res = parseUrl("https://api.openai.com/v1");
    ASSERT_TRUE(Res);
    EXPECT_TRUE(Res->Tls);
    EXPECT_EQ(Res->Host, "api.openai.com");
    EXPECT_EQ(Res->Port, 443);
    EXPECT_EQ(Res->Path, "/v1");
  }
  // A bracketed IPv6 host with a port and a query.
  {
    auto Res = parseUrl("http://[::1]:8080/x?y=1");
    ASSERT_TRUE(Res);
    EXPECT_FALSE(Res->Tls);
    EXPECT_EQ(Res->Host, "::1");
    EXPECT_EQ(Res->Port, 8080);
    EXPECT_EQ(Res->Path, "/x?y=1");
  }
  // The default port of http and an empty path.
  {
    auto Res = parseUrl("http://h");
    ASSERT_TRUE(Res);
    EXPECT_EQ(Res->Port, 80);
    EXPECT_EQ(Res->Path, "/");
  }
  // URLs that are refused.
  EXPECT_FALSE(parseUrl("ftp://a"));
  EXPECT_FALSE(parseUrl("https://u@a/"));
  EXPECT_FALSE(parseUrl("https://a/#f"));
  EXPECT_FALSE(parseUrl("https://"));
  EXPECT_FALSE(parseUrl("https://a:99999/"));
  // Loopback hosts.
  EXPECT_TRUE(isLoopbackHost("LOCALHOST"));
  EXPECT_TRUE(isLoopbackHost("127.1.2.3"));
  EXPECT_TRUE(isLoopbackHost("::1"));
  EXPECT_TRUE(isLoopbackHost("0:0:0:0:0:0:0:1"));
  EXPECT_TRUE(isLoopbackHost("::ffff:127.0.0.1"));
  EXPECT_FALSE(isLoopbackHost("localhost.example"));
  EXPECT_FALSE(isLoopbackHost("128.0.0.1"));
  EXPECT_FALSE(isLoopbackHost("::2"));
  // Bytes that are not allowed in a URL.
  EXPECT_FALSE(parseUrl("https://a/b c"));
  EXPECT_FALSE(parseUrl("https://a/\r\nX: y"));
}

// Test encodeRequest.
// 1. A POST with a header and a body.
// 2. An IPv6 host with a port.
// 3. Control bytes and bad names are refused.
// 4. A tab in a header value is accepted.
// 5. A path with a control byte or no leading slash is refused.
TEST(AgentHttpTest, Request) {
  // A POST with a header and a body.
  {
    HttpRequest Req;
    auto Url = parseUrl("http://h:8080/p");
    ASSERT_TRUE(Url);
    Req.Target = *Url;
    Req.Headers.emplace_back("a", "b");
    Req.Body = "xy";
    auto Res = encodeRequest(Req);
    ASSERT_TRUE(Res);
    EXPECT_EQ(*Res, "POST /p HTTP/1.1\r\nHost: h:8080\r\nContent-Length: 2\r\n"
                    "Connection: close\r\nUser-Agent: wasmedge-agent\r\n"
                    "a: b\r\n\r\nxy");
  }
  // An IPv6 host with a port.
  {
    HttpRequest Req;
    Req.Target.Tls = false;
    Req.Target.Host = "::1";
    Req.Target.Port = 8080;
    auto Res = encodeRequest(Req);
    ASSERT_TRUE(Res);
    EXPECT_NE(Res->find("Host: [::1]:8080\r\n"), std::string::npos);
  }
  // Control bytes and bad names are refused.
  {
    HttpRequest Req;
    Req.Target.Host = "h";
    Req.Headers = {{"a", "x\r\nEvil: 1"}};
    EXPECT_FALSE(encodeRequest(Req));
    Req.Headers = {{"a:b", "x"}};
    EXPECT_FALSE(encodeRequest(Req));
    Req.Headers = {{"", "x"}};
    EXPECT_FALSE(encodeRequest(Req));
  }
  // A tab in a header value is accepted.
  {
    HttpRequest Req;
    Req.Target.Host = "h";
    Req.Headers = {{"a", "x\ty"}};
    EXPECT_TRUE(encodeRequest(Req));
  }
  // A path with a control byte or no leading slash is refused.
  {
    HttpRequest Req;
    Req.Target.Host = "h";
    Req.Target.Path = "/a\r\nb";
    EXPECT_FALSE(encodeRequest(Req));
    Req.Target.Path = "a";
    EXPECT_FALSE(encodeRequest(Req));
    Req.Target.Path = "";
    EXPECT_FALSE(encodeRequest(Req));
  }
}

// Test ResponseParser.
// 1. A Content-Length body.
// 2. A chunked body with an extension and a trailer.
// 3. A body until close, and a short body.
// 4. A 1xx response is skipped.
// 5. A 204 response has an empty body.
// 6. A head of exactly 64 KiB passes and one byte more fails.
// 7. 257 header lines fail and 256 pass.
// 8. The header lookup is case-insensitive.
// 9. Every split of a chunked response.
// 10. A chunk-size line of 2 KiB fails.
// 11. A chunk size that does not fit in 64 bits fails.
// 12. Bad status lines fail.
// 13. Many 1xx heads share the head budget.
// 14. Trailers of 70 KiB fail.
TEST(AgentHttpTest, Response) {
  const std::string Chunked =
      "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
      "5\r\nhello\r\n6;x=1\r\n world\r\n0\r\nT: v\r\n\r\n";
  bool Ended = false;
  // A Content-Length body.
  {
    ResponseParser Parser;
    std::string Body;
    auto Res =
        Parser.feed("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello", Body);
    ASSERT_TRUE(Res);
    EXPECT_TRUE(*Res);
    EXPECT_EQ(Body, "hello");
    EXPECT_TRUE(Parser.hasHead());
    EXPECT_EQ(Parser.head().Status, 200);
  }
  // A chunked body with an extension and a trailer.
  EXPECT_EQ(readResponse(Chunked, Ended), "hello world");
  EXPECT_TRUE(Ended);
  // A body until close.
  {
    ResponseParser Parser;
    std::string Body;
    auto Res = Parser.feed("HTTP/1.1 200 OK\n\nabc", Body);
    ASSERT_TRUE(Res);
    EXPECT_FALSE(*Res);
    EXPECT_TRUE(Parser.finishAtClose(Body));
    EXPECT_EQ(Body, "abc");
  }
  // A short Content-Length body.
  {
    ResponseParser Parser;
    std::string Body;
    auto Res =
        Parser.feed("HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhe", Body);
    ASSERT_TRUE(Res);
    EXPECT_FALSE(*Res);
    EXPECT_FALSE(Parser.finishAtClose(Body));
  }
  // A 1xx response is skipped.
  {
    ResponseParser Parser;
    std::string Body;
    auto Res = Parser.feed("HTTP/1.1 100 Continue\r\n\r\nHTTP/1.1 200 OK\r\n"
                           "Content-Length: 1\r\n\r\nz",
                           Body);
    ASSERT_TRUE(Res);
    EXPECT_TRUE(*Res);
    EXPECT_EQ(Parser.head().Status, 200);
    EXPECT_EQ(Body, "z");
  }
  // A 204 has an empty body.
  {
    ResponseParser Parser;
    std::string Body;
    auto Res = Parser.feed("HTTP/1.1 204 No Content\r\n\r\n", Body);
    ASSERT_TRUE(Res);
    EXPECT_TRUE(*Res);
  }
  // A head of exactly 64 KiB passes and one byte more fails.
  {
    const std::string Pre = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nX: ";
    const std::string Post = "\r\n\r\n";
    const size_t Pad = MaxHeadBytes - Pre.size() - Post.size();
    const std::string Fit = Pre + std::string(Pad, 'a') + Post;
    ASSERT_EQ(Fit.size(), MaxHeadBytes);
    EXPECT_EQ(readResponse(Fit, Ended).find("ERR:"), std::string::npos);
    EXPECT_TRUE(Ended);
    const std::string Over = Pre + std::string(Pad + 1, 'a') + Post;
    EXPECT_NE(readResponse(Over, Ended).find("ERR:"), std::string::npos);
    const std::string Huge =
        "HTTP/1.1 200 OK\r\nX: " + std::string(700000, 'a');
    EXPECT_NE(readResponse(Huge, Ended).find("ERR:"), std::string::npos);
  }
  // 257 header lines fail and 256 pass.
  {
    std::string Many = "HTTP/1.1 200 OK\r\n";
    for (int I = 0; I < 256; ++I) {
      Many += "X: y\r\n";
    }
    EXPECT_EQ(readResponse(Many + "\r\n", Ended).find("ERR:"),
              std::string::npos);
    Many += "X: y\r\n\r\n";
    EXPECT_NE(readResponse(Many, Ended).find("ERR:"), std::string::npos);
  }
  // The header lookup is case-insensitive.
  {
    ResponseParser Parser;
    std::string Body;
    ASSERT_TRUE(Parser.feed("HTTP/1.1 200 OK\r\nContent-Type: "
                            "text/plain\r\nContent-Length: 0\r\n\r\n",
                            Body));
    auto Value = Parser.head().header("content-type");
    ASSERT_TRUE(Value.has_value());
    EXPECT_EQ(*Value, "text/plain");
    EXPECT_FALSE(Parser.head().header("x-none").has_value());
  }
  // Every split of a chunked response.
  for (size_t Split = 0; Split <= Chunked.size(); ++Split) {
    ResponseParser Parser;
    std::string Body;
    ASSERT_TRUE(Parser.feed(std::string_view(Chunked).substr(0, Split), Body));
    auto Res = Parser.feed(std::string_view(Chunked).substr(Split), Body);
    ASSERT_TRUE(Res) << Split;
    EXPECT_TRUE(*Res) << Split;
    EXPECT_EQ(Body, "hello world") << Split;
  }
  // A chunk-size line of 2 KiB.
  {
    std::string Long =
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5;" +
        std::string(2048, 'x') + "\r\nhello\r\n0\r\n\r\n";
    EXPECT_NE(readResponse(Long, Ended).find("ERR:"), std::string::npos);
  }
  // A chunk size that does not fit in 64 bits.
  {
    std::string Big = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                      "FFFFFFFFFFFFFFFFF\r\n";
    EXPECT_NE(readResponse(Big, Ended).find("ERR:"), std::string::npos);
  }
  // Bad status lines fail.
  EXPECT_NE(readResponse("HTTP/1.1 600 X\r\n\r\n", Ended).find("ERR:"),
            std::string::npos);
  EXPECT_NE(readResponse("HTTP/1.1 099 X\r\n\r\n", Ended).find("ERR:"),
            std::string::npos);
  EXPECT_NE(readResponse("HTTP/1.X 200 OK\r\n\r\n", Ended).find("ERR:"),
            std::string::npos);
  EXPECT_NE(readResponse("HTTP/1. 200 OK\r\n\r\n", Ended).find("ERR:"),
            std::string::npos);
  // Many 1xx heads share the head budget.
  {
    std::string Many;
    for (int I = 0; I < 3000; ++I) {
      Many += "HTTP/1.1 100 Continue\r\n\r\n";
    }
    EXPECT_NE(readResponse(Many, Ended).find("ERR:"), std::string::npos);
  }
  // Trailers of 70 KiB.
  {
    std::string Trail = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                        "0\r\n";
    for (int I = 0; I < 70; ++I) {
      Trail += "T: " + std::string(1000, 'v') + "\r\n";
    }
    Trail += "\r\n";
    EXPECT_NE(readResponse(Trail, Ended).find("ERR:"), std::string::npos);
  }
}

// Test SseParser.
// 1. Two data lines and an event name.
// 2. A comment and a CRLF line end.
// 3. A field without a space, and an empty data value.
// 4. An event with no data line.
// 5. A BOM at the start.
// 6. Every split of a stream with UTF-8 and CR line ends.
// 7. An event of exactly 16 MiB passes.
// 8. An event one byte over fails.
// 9. An event over 16 MiB in many lines fails.
TEST(AgentHttpTest, Sse) {
  // Two data lines and an event name.
  {
    SseParser Parser;
    std::vector<SseEvent> Out;
    ASSERT_TRUE(Parser.feed("event: a\ndata: 1\ndata: 2\n\n", Out));
    ASSERT_EQ(Out.size(), 1U);
    EXPECT_EQ(Out[0].Event, "a");
    EXPECT_EQ(Out[0].Data, "1\n2");
  }
  // A comment and a CRLF line end.
  {
    SseParser Parser;
    std::vector<SseEvent> Out;
    ASSERT_TRUE(Parser.feed(": hi\n\ndata: x\r\n\r\n", Out));
    ASSERT_EQ(Out.size(), 1U);
    EXPECT_EQ(Out[0].Event, "message");
    EXPECT_EQ(Out[0].Data, "x");
  }
  // A field without a space, and an empty data value.
  {
    SseParser Parser;
    std::vector<SseEvent> Out;
    ASSERT_TRUE(Parser.feed("data:x\n\ndata\n\n", Out));
    ASSERT_EQ(Out.size(), 2U);
    EXPECT_EQ(Out[0].Data, "x");
    EXPECT_EQ(Out[1].Data, "");
  }
  // An event with no data line.
  {
    SseParser Parser;
    std::vector<SseEvent> Out;
    ASSERT_TRUE(Parser.feed("event: a\n\nid: 1\n\n", Out));
    EXPECT_TRUE(Out.empty());
  }
  // A BOM at the start.
  {
    SseParser Parser;
    std::vector<SseEvent> Out;
    ASSERT_TRUE(Parser.feed("\xEF\xBB\xBF"
                            "data: b\n\n",
                            Out));
    ASSERT_EQ(Out.size(), 1U);
    EXPECT_EQ(Out[0].Data, "b");
  }
  // Every split of a stream with UTF-8 and CR line ends.
  {
    const std::string Stream = "data: \xC3\xA9\r\n\r\ndata: b\r\r";
    for (size_t Split = 0; Split <= Stream.size(); ++Split) {
      SseParser Parser;
      std::vector<SseEvent> Out;
      ASSERT_TRUE(Parser.feed(std::string_view(Stream).substr(0, Split), Out));
      ASSERT_TRUE(Parser.feed(std::string_view(Stream).substr(Split), Out));
      ASSERT_EQ(Out.size(), 2U) << Split;
      EXPECT_EQ(Out[0].Data, "\xC3\xA9") << Split;
      EXPECT_EQ(Out[1].Data, "b") << Split;
    }
  }
  // An event of exactly 16 MiB passes.
  {
    SseParser Parser;
    std::vector<SseEvent> Out;
    const std::string Fit =
        "data: " + std::string(MaxSseEventBytes - 6, 'x') + "\n\n";
    ASSERT_TRUE(Parser.feed(Fit, Out));
    ASSERT_EQ(Out.size(), 1U);
    EXPECT_EQ(Out[0].Data.size(), MaxSseEventBytes - 6);
  }
  // An event one byte over fails.
  {
    SseParser Parser;
    std::vector<SseEvent> Out;
    const std::string Over =
        "data: " + std::string(MaxSseEventBytes - 5, 'x') + "\n\n";
    EXPECT_FALSE(Parser.feed(Over, Out));
  }
  // An event over 16 MiB in many lines fails.
  {
    SseParser Parser;
    std::vector<SseEvent> Out;
    const std::string Line = "data: " + std::string(1024 * 1024, 'x') + "\n";
    bool Failed = false;
    for (int I = 0; I < 17 && !Failed; ++I) {
      Failed = !Parser.feed(Line, Out);
    }
    EXPECT_TRUE(Failed);
  }
}

// Test HttpExchange.
// 1. A Content-Length response, and the request the server saw.
// 2. A chunked SSE body sent in three parts.
// 3. A port with no listener.
// 4. A name that does not resolve.
// 5. A server that sends the head and then nothing.
// 6. A deadline that passes while the server waits.
// 7. A cancel from another thread while the server waits.
// 8. A server that closes before the head.
// 9. A plain server behind an https URL.
// 10. A TLS server with a trusted certificate.
// 11. A TLS server with a certificate that is not trusted.
// 12. A server that answers 413 after the head of a large request.
// 13. A stream that goes past the total time.
// 14. A head that comes after the connect timeout.
TEST(AgentHttpTest, Exchange) {
  using Kind = HttpFailure::Kind;
  const std::string Head200 = "HTTP/1.1 200 OK\r\n";
  // A Content-Length response, and the request the server saw.
  {
    TestServer Server;
    Server.expect(
        respond({ServerStep::send(Head200 + "Content-Length: 5\r\n\r\nhello"),
                 ServerStep::close()}));
    auto Wait = makeWait();
    auto Exchange = HttpExchange::start(makeRequest(Server.port()), *Wait,
                                        HttpTimeouts{}, std::nullopt);
    ASSERT_TRUE(Exchange) << Exchange.error().Detail;
    EXPECT_EQ((*Exchange)->head().Status, 200);
    auto Body = readAll(**Exchange, *Wait);
    ASSERT_TRUE(Body) << Body.error().Detail;
    EXPECT_EQ(*Body, "hello");
    auto End = (*Exchange)->read(*Wait);
    ASSERT_TRUE(End);
    EXPECT_FALSE(*End);
    const std::vector<SeenRequest> Seen = Server.requests();
    ASSERT_EQ(Seen.size(), 1U);
    EXPECT_EQ(Seen[0].Head.substr(0, 24), "POST /v1/chat HTTP/1.1\r\n");
    EXPECT_NE(Seen[0].Head.find("\r\nHost: 127.0.0.1:" +
                                std::to_string(Server.port()) + "\r\n"),
              std::string::npos);
    EXPECT_EQ(Seen[0].Body, "{}");
  }
  // A chunked SSE body sent in three parts.
  {
    TestServer Server;
    Server.expect(respond(
        {ServerStep::send(Head200 + "Content-Type: text/event-stream\r\n"
                                    "Transfer-Encoding: chunked\r\n\r\n"
                                    "b\r\ndata: one\n\n"),
         ServerStep::sleep(std::chrono::milliseconds(20)),
         ServerStep::send("\r\nb\r\ndata: two\n\n"),
         ServerStep::sleep(std::chrono::milliseconds(20)),
         ServerStep::send("\r\n0\r\n\r\n")}));
    auto Wait = makeWait();
    auto Exchange = HttpExchange::start(makeRequest(Server.port()), *Wait,
                                        HttpTimeouts{}, std::nullopt);
    ASSERT_TRUE(Exchange) << Exchange.error().Detail;
    auto Body = readAll(**Exchange, *Wait);
    ASSERT_TRUE(Body) << Body.error().Detail;
    EXPECT_EQ(*Body, "data: one\n\ndata: two\n\n");
  }
  // A port with no listener.
  {
    const int Fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in Addr{};
    Addr.sin_family = AF_INET;
    Addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t Len = sizeof(Addr);
    ASSERT_EQ(::bind(Fd, reinterpret_cast<sockaddr *>(&Addr), sizeof(Addr)), 0);
    ASSERT_EQ(::getsockname(Fd, reinterpret_cast<sockaddr *>(&Addr), &Len), 0);
    auto Wait = makeWait();
    auto Exchange = HttpExchange::start(makeRequest(ntohs(Addr.sin_port)),
                                        *Wait, HttpTimeouts{}, std::nullopt);
    ::close(Fd);
    ASSERT_FALSE(Exchange);
    EXPECT_EQ(Exchange.error().Case, Kind::Connect);
  }
  // A name that does not resolve.
  {
    HttpRequest Request = makeRequest(80);
    Request.Target.Host = "nothing.invalid";
    HttpTimeouts Timeouts;
    Timeouts.Connect = std::chrono::milliseconds(500);
    auto Wait = makeWait();
    const auto Start = Clock::now();
    auto Exchange = HttpExchange::start(Request, *Wait, Timeouts, std::nullopt);
    ASSERT_FALSE(Exchange);
    EXPECT_EQ(Exchange.error().Case, Kind::Resolve);
    EXPECT_LT(since(Start), std::chrono::seconds(5));
  }
  // A server that sends the head and then nothing.
  {
    TestServer Server;
    Server.expect(respond({ServerStep::send(Head200 + "\r\n"),
                           ServerStep::sleep(std::chrono::seconds(10))}));
    HttpTimeouts Timeouts;
    Timeouts.Idle = std::chrono::milliseconds(200);
    auto Wait = makeWait();
    const auto Start = Clock::now();
    auto Exchange = HttpExchange::start(makeRequest(Server.port()), *Wait,
                                        Timeouts, std::nullopt);
    ASSERT_TRUE(Exchange) << Exchange.error().Detail;
    auto Body = (*Exchange)->read(*Wait);
    ASSERT_FALSE(Body);
    EXPECT_EQ(Body.error().Case, Kind::Idle);
    EXPECT_LT(since(Start), std::chrono::seconds(5));
  }
  // A deadline that passes while the server waits.
  {
    TestServer Server;
    Server.expect(respond({ServerStep::sleep(std::chrono::seconds(10))}));
    auto Wait = makeWait();
    const auto Start = Clock::now();
    auto Exchange =
        HttpExchange::start(makeRequest(Server.port()), *Wait, HttpTimeouts{},
                            Start + std::chrono::milliseconds(200));
    ASSERT_FALSE(Exchange);
    EXPECT_EQ(Exchange.error().Case, Kind::Deadline);
    EXPECT_LT(since(Start), std::chrono::seconds(5));
  }
  // A cancel from another thread while the server waits.
  {
    TestServer Server;
    Server.expect(respond({ServerStep::send(Head200 + "\r\n"),
                           ServerStep::sleep(std::chrono::seconds(10))}));
    auto Wait = makeWait();
    const auto Start = Clock::now();
    auto Exchange = HttpExchange::start(makeRequest(Server.port()), *Wait,
                                        HttpTimeouts{}, std::nullopt);
    ASSERT_TRUE(Exchange) << Exchange.error().Detail;
    std::thread Canceller([&Wait]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      Wait->cancel();
    });
    auto Body = (*Exchange)->read(*Wait);
    Canceller.join();
    ASSERT_FALSE(Body);
    EXPECT_EQ(Body.error().Case, Kind::Cancelled);
    EXPECT_TRUE(Wait->cancelled());
    EXPECT_LT(since(Start), std::chrono::seconds(5));
  }
  // A server that closes before the head.
  {
    TestServer Server;
    Server.expect(respond({ServerStep::close()}));
    auto Wait = makeWait();
    auto Exchange = HttpExchange::start(makeRequest(Server.port()), *Wait,
                                        HttpTimeouts{}, std::nullopt);
    ASSERT_FALSE(Exchange);
    EXPECT_EQ(Exchange.error().Case, Kind::Closed);
  }
  // A plain server behind an https URL.
  {
    TestServer Server;
    Server.expect(respond({ServerStep::send(Head200 + "\r\n")},
                          ServerScript::Read::Nothing));
    HttpTimeouts Timeouts;
    Timeouts.Connect = std::chrono::milliseconds(500);
    auto Wait = makeWait();
    auto Exchange = HttpExchange::start(makeRequest(Server.port(), true), *Wait,
                                        Timeouts, std::nullopt);
    ASSERT_FALSE(Exchange);
    EXPECT_EQ(Exchange.error().Case, Kind::Tls);
  }
  // A TLS server with a trusted certificate.
  {
    const std::filesystem::path CertPath =
        std::filesystem::temp_directory_path() /
        ("wasmedge-agent-cert-" + std::to_string(::getpid()) + ".pem");
    std::ofstream(CertPath) << AgentTest::TestCertPem;
    std::optional<std::string> Saved;
    if (const char *Old = std::getenv("SSL_CERT_FILE")) {
      Saved = Old;
    }
    ::setenv("SSL_CERT_FILE", CertPath.c_str(), 1);
    TestServer Server(true);
    Server.expect(respond(
        {ServerStep::send(Head200 + "Content-Length: 6\r\n\r\nsecret")}));
    auto Wait = makeWait();
    auto Exchange = HttpExchange::start(makeRequest(Server.port(), true), *Wait,
                                        HttpTimeouts{}, std::nullopt);
    if (Saved) {
      ::setenv("SSL_CERT_FILE", Saved->c_str(), 1);
    } else {
      ::unsetenv("SSL_CERT_FILE");
    }
    std::error_code Error;
    std::filesystem::remove(CertPath, Error);
    ASSERT_TRUE(Exchange) << Exchange.error().Detail;
    EXPECT_EQ((*Exchange)->head().Status, 200);
    auto Body = readAll(**Exchange, *Wait);
    ASSERT_TRUE(Body) << Body.error().Detail;
    EXPECT_EQ(*Body, "secret");
  }
  // A TLS server with a certificate that is not trusted.
  {
    TestServer Server(true);
    Server.expect(respond(
        {ServerStep::send(Head200 + "Content-Length: 6\r\n\r\nsecret")}));
    auto Wait = makeWait();
    auto Exchange = HttpExchange::start(makeRequest(Server.port(), true), *Wait,
                                        HttpTimeouts{}, std::nullopt);
    ASSERT_FALSE(Exchange);
    EXPECT_EQ(Exchange.error().Case, Kind::Tls);
  }
  // A server that answers 413 after the head of a large request.
  {
    TestServer Server;
    Server.expect(respond({ServerStep::send("HTTP/1.1 413 Payload Too Large\r\n"
                                            "Content-Length: 0\r\n\r\n"),
                           ServerStep::close()},
                          ServerScript::Read::Head));
    auto Wait = makeWait();
    auto Exchange = HttpExchange::start(
        makeRequest(Server.port(), false, std::string(4 * 1024 * 1024, 'x')),
        *Wait, HttpTimeouts{}, std::nullopt);
    ASSERT_TRUE(Exchange) << Exchange.error().Detail;
    EXPECT_EQ((*Exchange)->head().Status, 413);
  }
  // A stream that goes past the total time.
  {
    TestServer Server;
    std::vector<ServerStep> Steps{
        ServerStep::send(Head200 + "Content-Type: text/event-stream\r\n\r\n")};
    for (int I = 0; I < 40; ++I) {
      Steps.push_back(ServerStep::send(": ping\n\n"));
      Steps.push_back(ServerStep::sleep(std::chrono::milliseconds(50)));
    }
    Server.expect(respond(std::move(Steps)));
    HttpTimeouts Timeouts;
    Timeouts.Total = std::chrono::milliseconds(300);
    auto Wait = makeWait();
    auto Exchange = HttpExchange::start(makeRequest(Server.port()), *Wait,
                                        Timeouts, std::nullopt);
    ASSERT_TRUE(Exchange) << Exchange.error().Detail;
    auto Body = readAll(**Exchange, *Wait);
    ASSERT_FALSE(Body);
    EXPECT_EQ(Body.error().Case, Kind::TooLong);
  }
  // A head that comes after the connect timeout.
  {
    TestServer Server;
    Server.expect(
        respond({ServerStep::sleep(std::chrono::milliseconds(800)),
                 ServerStep::send(Head200 + "Content-Length: 2\r\n\r\nok")}));
    HttpTimeouts Timeouts;
    Timeouts.Connect = std::chrono::milliseconds(300);
    auto Wait = makeWait();
    auto Exchange = HttpExchange::start(makeRequest(Server.port()), *Wait,
                                        Timeouts, std::nullopt);
    ASSERT_TRUE(Exchange) << Exchange.error().Detail;
    EXPECT_EQ((*Exchange)->head().Status, 200);
    auto Body = readAll(**Exchange, *Wait);
    ASSERT_TRUE(Body) << Body.error().Detail;
    EXPECT_EQ(*Body, "ok");
  }
}

} // namespace
