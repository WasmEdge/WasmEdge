// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

#include "core/http.h"
#include "core/jsonread.h"
#include "serve/httprequest.h"

#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include <optional>
#include <string>
#include <string_view>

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

} // namespace
