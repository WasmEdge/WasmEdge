// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/http.h"

#include <cstdint>
#include <gtest/gtest.h>
#include <string>
#include <string_view>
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

} // namespace
