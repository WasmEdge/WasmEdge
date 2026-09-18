// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- test/host/wasi/WasiP2HttpTest.cpp - wasi:http 0.2.12 host ---------===//

#include "common/component_variant.h"
#include "common/defines.h"
#include "host/wasi/component/clocks.h"
#include "host/wasi/environ.h"
#include "host/wasi/p2/http.h"
#include "host/wasi/p2/io.h"
#include "hostcall.h"
#include "runtime/component/wit.h"

#include <gtest/gtest.h>

#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#if !WASMEDGE_OS_WINDOWS
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#ifdef WASMEDGE_TEST_OPENSSL
#include <cstdio>
#include <cstdlib>

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#endif

namespace {

using namespace WasmEdge;
using namespace Host::WasiComponent;
using namespace Host::WasiP2;
using HostTest::call;

std::vector<uint8_t> bytes(std::string_view S) {
  return std::vector<uint8_t>(S.begin(), S.end());
}

std::string getText(const std::vector<uint8_t> &B) {
  return std::string(B.begin(), B.end());
}

class WasiP2HttpTest : public testing::Test {
protected:
  void SetUp() override {
    Env.init({}, "prog", {}, {});
    Io = std::make_unique<IoHost>(Env);
    IoInsts = newIoInstances(*Io);
    Http = std::make_unique<HttpHost>(*Io);
    Insts = newHttpInstances(*Http);
    // The interfaces of one host form one tree, as the VM builds them.
    for (auto &Inst : IoInsts) {
      Inst->setParent(Family);
    }
    for (auto &Inst : Insts) {
      Inst->setParent(Family);
    }
    Types = Insts[0].get();
    Handler = Insts[1].get();
    Streams = IoInsts[2].get();
    Poll = IoInsts[1].get();
  }

  // One executor for the test, so a spawned exchange outlives its call.
  Expect<std::vector<ComponentValVariant>>
  call(Runtime::Instance::ComponentInstance &Inst, std::string_view Name,
       std::vector<ComponentValVariant> Args) {
    return HostTest::call(Exec, Inst, Name, std::move(Args));
  }

  ComponentValVariant fields(uint64_t Rep) {
    return Runtime::Component::Wit<Runtime::Component::Borrow<Fields>>::into(
        Runtime::Component::Borrow<Fields>{Rep});
  }
  ComponentValVariant str(std::string_view S) {
    return Runtime::Component::Wit<std::string>::into(std::string(S));
  }
  uint64_t newFields() {
    auto Res = call(*Types, "[constructor]fields", {});
    EXPECT_TRUE(Res);
    return Runtime::Component::Wit<Runtime::Component::Own<Fields>>::from(
               (*Res)[0])
        .Rep;
  }
  Expected<Runtime::Component::WitUnit, HeaderError>
  setField(uint64_t Rep, std::string_view Name, std::string_view Value) {
    auto Res =
        call(*Types, "[method]fields.set",
             {fields(Rep), str(Name),
              Runtime::Component::Wit<std::vector<std::vector<uint8_t>>>::into(
                  {bytes(Value)})});
    EXPECT_TRUE(Res);
    return Runtime::Component::Wit<
        Expected<Runtime::Component::WitUnit, HeaderError>>::from((*Res)[0]);
  }
  std::vector<std::string> getField(uint64_t Rep, std::string_view Name) {
    auto Res = call(*Types, "[method]fields.get", {fields(Rep), str(Name)});
    EXPECT_TRUE(Res);
    std::vector<std::string> Out;
    for (auto &V :
         Runtime::Component::Wit<std::vector<std::vector<uint8_t>>>::from(
             (*Res)[0])) {
      Out.push_back(getText(V));
    }
    return Out;
  }
  std::string readAll(uint64_t InRep) {
    std::string Out;
    while (true) {
      auto Res = call(
          *Streams, "[method]input-stream.blocking-read",
          {Runtime::Component::Wit<Runtime::Component::Borrow<InputStream>>::
               into(Runtime::Component::Borrow<InputStream>{InRep}),
           ComponentValVariant{uint64_t(4)}});
      EXPECT_TRUE(Res);
      auto Chunk =
          Runtime::Component::Wit<IoResult<std::vector<uint8_t>>>::from(
              (*Res)[0]);
      if (!Chunk) {
        EXPECT_TRUE(Chunk.error().isClosed());
        return Out;
      }
      Out += getText(*Chunk);
    }
  }
  void writeAll(uint64_t OutRep, std::string_view Data) {
    auto Res = call(
        *Streams, "[method]output-stream.blocking-write-and-flush",
        {Runtime::Component::Wit<Runtime::Component::Borrow<OutputStream>>::
             into(Runtime::Component::Borrow<OutputStream>{OutRep}),
         Runtime::Component::Wit<std::vector<uint8_t>>::into(bytes(Data))});
    ASSERT_TRUE(Res);
    EXPECT_TRUE(
        Runtime::Component::Wit<IoResult<Runtime::Component::WitUnit>>::from(
            (*Res)[0]));
  }

  // A POST request over `http` to the loopback server at Port with the headers
  // Headers.
  uint64_t newRequest(uint16_t Port, uint64_t Headers) {
    auto Req =
        call(*Types, "[constructor]outgoing-request",
             {Runtime::Component::Wit<Runtime::Component::Own<Fields>>::into(
                 Runtime::Component::Own<Fields>{Headers})});
    EXPECT_TRUE(Req);
    const uint64_t Rep =
        Runtime::Component::Wit<Runtime::Component::Own<OutgoingRequest>>::from(
            (*Req)[0])
            .Rep;
    auto Self =
        Runtime::Component::Wit<Runtime::Component::Borrow<OutgoingRequest>>::
            into(Runtime::Component::Borrow<OutgoingRequest>{Rep});
    Method Post;
    Post.Kind = MethodKind::Post;
    EXPECT_TRUE(
        call(*Types, "[method]outgoing-request.set-method",
             {Self, Runtime::Component::Wit<Method>::into(std::move(Post))}));
    EXPECT_TRUE(
        call(*Types, "[method]outgoing-request.set-scheme",
             {Self, Runtime::Component::Wit<std::optional<Scheme>>::into(
                        std::optional<Scheme>(Scheme()))}));
    EXPECT_TRUE(
        call(*Types, "[method]outgoing-request.set-authority",
             {Self, Runtime::Component::Wit<std::optional<std::string>>::into(
                        "127.0.0.1:" + std::to_string(Port))}));
    return Rep;
  }
  // The body of the request Req and the stream that writes it.
  std::pair<uint64_t, uint64_t> newBody(uint64_t Req) {
    auto Body = call(
        *Types, "[method]outgoing-request.body",
        {Runtime::Component::Wit<Runtime::Component::Borrow<OutgoingRequest>>::
             into(Runtime::Component::Borrow<OutgoingRequest>{Req})});
    EXPECT_TRUE(Body);
    const uint64_t BodyRep =
        Runtime::Component::Wit<
            Expected<Runtime::Component::Own<OutgoingBody>,
                     Runtime::Component::WitUnit>>::from((*Body)[0])
            ->Rep;
    auto Write = call(
        *Types, "[method]outgoing-body.write",
        {Runtime::Component::Wit<Runtime::Component::Borrow<OutgoingBody>>::
             into(Runtime::Component::Borrow<OutgoingBody>{BodyRep})});
    EXPECT_TRUE(Write);
    return {BodyRep,
            Runtime::Component::Wit<
                Expected<Runtime::Component::Own<OutputStream>,
                         Runtime::Component::WitUnit>>::from((*Write)[0])
                ->Rep};
  }
  // Finish the body Body once its stream Out is dropped.
  HttpResult<Runtime::Component::WitUnit> finishBody(uint64_t Body,
                                                     uint64_t Out) {
    Io->getOutputs().remove(Out);
    auto Res = call(
        *Types, "[static]outgoing-body.finish",
        {Runtime::Component::Wit<Runtime::Component::Own<OutgoingBody>>::into(
             Runtime::Component::Own<OutgoingBody>{Body}),
         Runtime::Component::Wit<std::optional<
             Runtime::Component::Own<Fields>>>::into(std::nullopt)});
    EXPECT_TRUE(Res);
    return Runtime::Component::Wit<
        HttpResult<Runtime::Component::WitUnit>>::from((*Res)[0]);
  }
  // Hand the request Req to the handler, with a first-byte and a
  // between-bytes timeout when Timeout is not zero: the future of its response.
  HttpResult<Runtime::Component::Own<FutureIncomingResponse>>
  handle(uint64_t Req, uint64_t Timeout = 0) {
    std::optional<Runtime::Component::Own<RequestOptions>> Options;
    if (Timeout != 0) {
      auto New = call(*Types, "[constructor]request-options", {});
      EXPECT_TRUE(New);
      Options = Runtime::Component::Wit<
          Runtime::Component::Own<RequestOptions>>::from((*New)[0]);
      for (const char *Name :
           {"[method]request-options.set-first-byte-timeout",
            "[method]request-options.set-between-bytes-timeout"}) {
        EXPECT_TRUE(call(
            *Types, Name,
            {Runtime::Component::
                 Wit<Runtime::Component::Borrow<RequestOptions>>::into(
                     Runtime::Component::Borrow<RequestOptions>{Options->Rep}),
             Runtime::Component::Wit<std::optional<uint64_t>>::into(Timeout)}));
      }
    }
    auto Handled = call(
        *Handler, "handle",
        {Runtime::Component::Wit<Runtime::Component::Own<OutgoingRequest>>::
             into(Runtime::Component::Own<OutgoingRequest>{Req}),
         Runtime::Component::
             Wit<std::optional<Runtime::Component::Own<RequestOptions>>>::into(
                 std::move(Options))});
    EXPECT_TRUE(Handled);
    return Runtime::Component::
        Wit<HttpResult<Runtime::Component::Own<FutureIncomingResponse>>>::from(
            (*Handled)[0]);
  }
  // Wait for the response the future Pending resolves to.
  HttpResult<Runtime::Component::Own<IncomingResponse>>
  getResponse(uint64_t Pending) {
    auto Self = Runtime::Component::
        Wit<Runtime::Component::Borrow<FutureIncomingResponse>>::into(
            Runtime::Component::Borrow<FutureIncomingResponse>{Pending});
    auto Sub =
        call(*Types, "[method]future-incoming-response.subscribe", {Self});
    EXPECT_TRUE(Sub);
    EXPECT_TRUE(call(
        *Poll, "[method]pollable.block",
        {Runtime::Component::Wit<Runtime::Component::Borrow<PollSource>>::into(
            Runtime::Component::Borrow<PollSource>{
                Runtime::Component::Wit<
                    Runtime::Component::Own<PollSource>>::from((*Sub)[0])
                    .Rep})}));
    auto Got = call(*Types, "[method]future-incoming-response.get", {Self});
    EXPECT_TRUE(Got);
    auto Result = Runtime::Component::
        Wit<FutureResult<Runtime::Component::Own<IncomingResponse>>>::from(
            (*Got)[0]);
    if (!Result || !*Result) {
      return Unexpected<HttpError>(
          HttpError(HttpErrorKind::InternalError, "no result"));
    }
    return **Result;
  }
  // Hand the request Req to the handler and wait for its response.
  HttpResult<Runtime::Component::Own<IncomingResponse>>
  exchange(uint64_t Req, uint64_t Timeout = 0) {
    auto Pending = handle(Req, Timeout);
    if (!Pending) {
      return Unexpected<HttpError>(Pending.error());
    }
    return getResponse(Pending->Rep);
  }
  // Let the guest wait a moment: the tasks of the host go on meanwhile.
  void pause() {
    const uint64_t Rep =
        Io->getPollables().add(std::make_unique<DeadlineSource>(
            *getClockTime(__WASI_CLOCKID_MONOTONIC) + 5000000));
    EXPECT_TRUE(call(
        *Poll, "[method]pollable.block",
        {Runtime::Component::Wit<Runtime::Component::Borrow<PollSource>>::into(
            Runtime::Component::Borrow<PollSource>{Rep})}));
    Io->getPollables().remove(Rep);
  }
  // The stream over the body of the response Resp.
  uint64_t bodyStream(uint64_t Resp) {
    auto Consumed = call(
        *Types, "[method]incoming-response.consume",
        {Runtime::Component::Wit<Runtime::Component::Borrow<IncomingResponse>>::
             into(Runtime::Component::Borrow<IncomingResponse>{Resp})});
    EXPECT_TRUE(Consumed);
    auto Stream = call(
        *Types, "[method]incoming-body.stream",
        {Runtime::Component::Wit<Runtime::Component::Borrow<
            IncomingBody>>::into(Runtime::Component::Borrow<IncomingBody>{
            Runtime::Component::Wit<
                Expected<Runtime::Component::Own<IncomingBody>,
                         Runtime::Component::WitUnit>>::from((*Consumed)[0])
                ->Rep})});
    EXPECT_TRUE(Stream);
    return Runtime::Component::Wit<
               Expected<Runtime::Component::Own<InputStream>,
                        Runtime::Component::WitUnit>>::from((*Stream)[0])
        ->Rep;
  }

  Host::WASI::Environ Env;
  Runtime::Instance::ComponentInstance Family{"wasi"};
  std::unique_ptr<IoHost> Io;
  std::unique_ptr<HttpHost> Http;
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> IoInsts;
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Insts;
  Runtime::Instance::ComponentInstance *Types = nullptr;
  Runtime::Instance::ComponentInstance *Handler = nullptr;
  Runtime::Instance::ComponentInstance *Streams = nullptr;
  Runtime::Instance::ComponentInstance *Poll = nullptr;
  // Declared last: its tasks go before the hosts they name.
  Configure Conf;
  Executor::Executor Core{Conf};
  Executor::ComponentExecutor Exec{Core};
};

TEST_F(WasiP2HttpTest, InstancesAndTypes) {
  ASSERT_EQ(Insts.size(), 2u);
  EXPECT_EQ(Types->getComponentName(), "wasi:http/types@0.2.12");
  EXPECT_EQ(Handler->getComponentName(), "wasi:http/outgoing-handler@0.2.12");
  EXPECT_NE(Types->findTypeResource("fields"), nullptr);
  EXPECT_EQ(Types->findTypeResource("headers"),
            Types->findTypeResource("fields"));
  EXPECT_EQ(Types->findTypeResource("trailers"),
            Types->findTypeResource("fields"));
  EXPECT_EQ(Handler->findTypeResource("outgoing-request"),
            Types->findTypeResource("outgoing-request"));
  EXPECT_EQ(Types->findTypeResource("input-stream"), Io->InputType);
  const auto *Err = Types->findType("error-code");
  ASSERT_NE(Err, nullptr);
  ASSERT_TRUE(Err->getDefValType().isVariantTy());
  const auto &Cases = Err->getDefValType().getVariant().Cases;
  ASSERT_EQ(Cases.size(), 39u);
  EXPECT_EQ(Cases[0].first, "DNS-timeout");
  EXPECT_TRUE(Cases[1].second.has_value());
  EXPECT_EQ(Cases[6].first, "connection-refused");
  EXPECT_FALSE(Cases[6].second.has_value());
  EXPECT_EQ(Cases[38].first, "internal-error");
  EXPECT_TRUE(Cases[38].second.has_value());
  const auto *M = Types->findType("method");
  ASSERT_NE(M, nullptr);
  ASSERT_TRUE(M->getDefValType().isVariantTy());
  EXPECT_EQ(M->getDefValType().getVariant().Cases.size(), 10u);
  const auto *SetPath =
      Types->findFunction("[method]outgoing-request.set-path-with-query");
  ASSERT_NE(SetPath, nullptr);
  EXPECT_EQ(SetPath->getFuncType().getParamList()[1].getLabel(),
            "path-with-query");
  const auto *SetAuthority =
      Types->findFunction("[method]outgoing-request.set-authority");
  ASSERT_NE(SetAuthority, nullptr);
  EXPECT_EQ(SetAuthority->getFuncType().getParamList()[1].getLabel(),
            "authority");
  EXPECT_NE(Types->findFunction("[static]response-outparam.set"), nullptr);
  EXPECT_NE(Handler->findFunction("handle"), nullptr);
}

TEST_F(WasiP2HttpTest, FieldsFollowHeaderRules) {
  const uint64_t F = newFields();
  ASSERT_TRUE(setField(F, "Content-Type", "text/plain"));
  auto Appended =
      call(*Types, "[method]fields.append",
           {fields(F), str("Accept"),
            Runtime::Component::Wit<std::vector<uint8_t>>::into(bytes("*/*"))});
  ASSERT_TRUE(Appended);
  EXPECT_TRUE(
      (Runtime::Component::Wit<Expected<Runtime::Component::WitUnit,
                                        HeaderError>>::from((*Appended)[0])));
  EXPECT_EQ(getField(F, "content-type"),
            (std::vector<std::string>{"text/plain"}));
  auto Has = call(*Types, "[method]fields.has", {fields(F), str("ACCEPT")});
  ASSERT_TRUE(Has);
  EXPECT_TRUE(std::get<bool>((*Has)[0]));

  auto Forbidden = setField(F, "Host", "x");
  ASSERT_FALSE(Forbidden);
  EXPECT_EQ(Forbidden.error(), HeaderError::Forbidden);
  // What a request may say about its transfer is no forbidden name.
  EXPECT_TRUE(setField(F, "TE", "trailers"));
  EXPECT_TRUE(call(*Types, "[method]fields.delete", {fields(F), str("te")}));
  auto Invalid = setField(F, "bad name", "x");
  ASSERT_FALSE(Invalid);
  EXPECT_EQ(Invalid.error(), HeaderError::InvalidSyntax);
  auto BadValue = setField(F, "X-Line", "a\r\nb");
  ASSERT_FALSE(BadValue);
  EXPECT_EQ(BadValue.error(), HeaderError::InvalidSyntax);

  // A name keeps the spelling of its first field.
  ASSERT_TRUE(call(
      *Types, "[method]fields.append",
      {fields(F), str("ACCEPT"),
       Runtime::Component::Wit<std::vector<uint8_t>>::into(bytes("a/b"))}));
  auto Entries = call(*Types, "[method]fields.entries", {fields(F)});
  ASSERT_TRUE(Entries);
  auto List = Runtime::Component::
      Wit<std::vector<std::tuple<std::string, std::vector<uint8_t>>>>::from(
          (*Entries)[0]);
  ASSERT_EQ(List.size(), 3u);
  EXPECT_EQ(std::get<0>(List[0]), "Content-Type");
  EXPECT_EQ(getText(std::get<1>(List[1])), "*/*");
  EXPECT_EQ(std::get<0>(List[2]), "Accept");
  EXPECT_EQ(getText(std::get<1>(List[2])), "a/b");

  auto Deleted =
      call(*Types, "[method]fields.delete", {fields(F), str("accept")});
  ASSERT_TRUE(Deleted);
  EXPECT_TRUE(getField(F, "accept").empty());

  auto FromList = call(
      *Types, "[static]fields.from-list",
      {Runtime::Component::Wit<
          std::vector<std::tuple<std::string, std::vector<uint8_t>>>>::
           into({std::tuple<std::string, std::vector<uint8_t>>{"a", bytes("1")},
                 std::tuple<std::string, std::vector<uint8_t>>{"b",
                                                               bytes("2")}})});
  ASSERT_TRUE(FromList);
  auto Made =
      Runtime::Component::Wit<Expected<Runtime::Component::Own<Fields>,
                                       HeaderError>>::from((*FromList)[0]);
  ASSERT_TRUE(Made);
  EXPECT_EQ(getField(Made->Rep, "b"), (std::vector<std::string>{"2"}));
  auto BadList =
      call(*Types, "[static]fields.from-list",
           {Runtime::Component::Wit<
               std::vector<std::tuple<std::string, std::vector<uint8_t>>>>::
                into({std::tuple<std::string, std::vector<uint8_t>>{
                    "connection", bytes("close")}})});
  ASSERT_TRUE(BadList);
  EXPECT_FALSE(
      (Runtime::Component::Wit<Expected<Runtime::Component::Own<Fields>,
                                        HeaderError>>::from((*BadList)[0])));

  // A forbidden name is told before a value that is no value.
  const uint64_t Checked = newFields();
  auto Both = setField(Checked, "Host", "a\r\nb");
  ASSERT_FALSE(Both);
  EXPECT_EQ(Both.error(), HeaderError::Forbidden);

  // A content-length is one decimal number that fits 64 bits, given once.
  for (std::string_view Length :
       {"abc", "+5", "", "5 ", "99999999999999999999"}) {
    auto NoNumber = setField(Checked, "Content-Length", Length);
    ASSERT_FALSE(NoNumber) << Length;
    EXPECT_EQ(NoNumber.error(), HeaderError::InvalidSyntax) << Length;
  }
  ASSERT_TRUE(setField(Checked, "Content-Length", "5"));
  auto Second =
      call(*Types, "[method]fields.append",
           {fields(Checked), str("content-length"),
            Runtime::Component::Wit<std::vector<uint8_t>>::into(bytes("5"))});
  ASSERT_TRUE(Second);
  auto SecondLength = Runtime::Component::Wit<
      Expected<Runtime::Component::WitUnit, HeaderError>>::from((*Second)[0]);
  ASSERT_FALSE(SecondLength);
  EXPECT_EQ(SecondLength.error(), HeaderError::InvalidSyntax);
  auto Twice =
      call(*Types, "[method]fields.set",
           {fields(Checked), str("Content-Length"),
            Runtime::Component::Wit<std::vector<std::vector<uint8_t>>>::into(
                {bytes("5"), bytes("5")})});
  ASSERT_TRUE(Twice);
  auto TwoLengths = Runtime::Component::Wit<
      Expected<Runtime::Component::WitUnit, HeaderError>>::from((*Twice)[0]);
  ASSERT_FALSE(TwoLengths);
  EXPECT_EQ(TwoLengths.error(), HeaderError::InvalidSyntax);
  EXPECT_EQ(getField(Checked, "content-length"),
            (std::vector<std::string>{"5"}));
  auto LengthList =
      call(*Types, "[static]fields.from-list",
           {Runtime::Component::Wit<
               std::vector<std::tuple<std::string, std::vector<uint8_t>>>>::
                into({std::tuple<std::string, std::vector<uint8_t>>{
                          "Content-Length", bytes("5")},
                      std::tuple<std::string, std::vector<uint8_t>>{
                          "content-length", bytes("5")}})});
  ASSERT_TRUE(LengthList);
  auto ListedTwice =
      Runtime::Component::Wit<Expected<Runtime::Component::Own<Fields>,
                                       HeaderError>>::from((*LengthList)[0]);
  ASSERT_FALSE(ListedTwice);
  EXPECT_EQ(ListedTwice.error(), HeaderError::InvalidSyntax);

  // Headers attached to a request are immutable; the clone is not.
  auto Req =
      call(*Types, "[constructor]outgoing-request",
           {Runtime::Component::Wit<Runtime::Component::Own<Fields>>::into(
               Runtime::Component::Own<Fields>{F})});
  ASSERT_TRUE(Req);
  const uint64_t ReqRep =
      Runtime::Component::Wit<Runtime::Component::Own<OutgoingRequest>>::from(
          (*Req)[0])
          .Rep;
  auto Headers = call(
      *Types, "[method]outgoing-request.headers",
      {Runtime::Component::Wit<Runtime::Component::Borrow<OutgoingRequest>>::
           into(Runtime::Component::Borrow<OutgoingRequest>{ReqRep})});
  ASSERT_TRUE(Headers);
  const uint64_t H =
      Runtime::Component::Wit<Runtime::Component::Own<Fields>>::from(
          (*Headers)[0])
          .Rep;
  EXPECT_EQ(getField(H, "content-type"),
            (std::vector<std::string>{"text/plain"}));
  auto Frozen = setField(H, "X-New", "1");
  ASSERT_FALSE(Frozen);
  EXPECT_EQ(Frozen.error(), HeaderError::Immutable);
  auto Clone = call(*Types, "[method]fields.clone", {fields(H)});
  ASSERT_TRUE(Clone);
  const uint64_t C =
      Runtime::Component::Wit<Runtime::Component::Own<Fields>>::from(
          (*Clone)[0])
          .Rep;
  EXPECT_TRUE(setField(C, "X-New", "1"));

  // A fields holds a bounded number of bytes: a change beyond them traps,
  // and a value that replaces a larger one fits.
  const uint64_t Large = newFields();
  ASSERT_TRUE(setField(Large, "X-Large", std::string(100000, 'a')));
  EXPECT_TRUE(setField(Large, "X-Large", std::string(120000, 'b')));
  EXPECT_FALSE(call(*Types, "[method]fields.append",
                    {fields(Large), str("X-More"),
                     Runtime::Component::Wit<std::vector<uint8_t>>::into(
                         bytes(std::string(20000, 'c')))}));
}

TEST_F(WasiP2HttpTest, Http11Codec) {
  // Test the HTTP/1.1 encoding of a request and decoding of a response.
  //
  //   1.  Lengths near the integer limit.
  //   2.  Content-length fields.
  //   3.  Chunks and trailers, also when they arrive in pieces.
  //   4.  Status lines and field lines.
  //   5.  Fields the host keeps to itself.
  //   6.  The head of a request.

  // The response of a head, and its body after the bytes that follow.
  auto Decode = [](std::string_view Head, std::string_view Rest) {
    auto Response = decodeHttp11Response(Head, false);
    if (Response) {
      (*Response)->Body->decode(bytes(Rest));
      (*Response)->Body->decodeEnd();
    }
    return Response;
  };

  // Lengths near the integer limit.
  {
    auto Chunked =
        Decode("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n",
               "ffffffffffffffff\r\nabc\r\n0\r\n\r\n");
    ASSERT_TRUE(Chunked);
    ASSERT_TRUE((*Chunked)->Body->Failure.has_value());
    EXPECT_EQ((*Chunked)->Body->Failure->Kind,
              HttpErrorKind::HttpResponseIncomplete);
    auto Wide = Decode("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n",
                       "fffffffffffffffff\r\nabc\r\n0\r\n\r\n");
    ASSERT_TRUE(Wide);
    ASSERT_TRUE((*Wide)->Body->Failure.has_value());
    EXPECT_EQ((*Wide)->Body->Failure->Kind, HttpErrorKind::HttpProtocolError);
    auto Huge = Decode(
        "HTTP/1.1 200 OK\r\nContent-Length: 18446744073709551615\r\n\r\n",
        "abc");
    ASSERT_TRUE(Huge);
    ASSERT_TRUE((*Huge)->Body->Failure.has_value());
    EXPECT_EQ((*Huge)->Body->Failure->Kind,
              HttpErrorKind::HttpResponseIncomplete);
    auto Overflow = Decode(
        "HTTP/1.1 200 OK\r\nContent-Length: 18446744073709551616\r\n\r\n",
        "abc");
    ASSERT_FALSE(Overflow);
    EXPECT_EQ(Overflow.error().Kind, HttpErrorKind::HttpProtocolError);
  }

  // Content-length fields.
  {
    auto Exact =
        Decode("HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\n", "abcdef");
    ASSERT_TRUE(Exact);
    EXPECT_FALSE((*Exact)->Body->Failure.has_value());
    EXPECT_EQ(getText((*Exact)->Body->Data), "abc");
    EXPECT_EQ((*Exact)->Body->Status, IncomingBodyState::Ended);
    auto Twice = Decode(
        "HTTP/1.1 200 OK\r\nContent-Length: 3\r\nContent-Length: 3\r\n\r\n",
        "abc");
    ASSERT_TRUE(Twice);
    EXPECT_EQ(getText((*Twice)->Body->Data), "abc");
    auto Differ = Decode(
        "HTTP/1.1 200 OK\r\nContent-Length: 3\r\nContent-Length: 4\r\n\r\n",
        "abc");
    ASSERT_FALSE(Differ);
    EXPECT_EQ(Differ.error().Kind, HttpErrorKind::HttpProtocolError);
    auto Empty = Decode("HTTP/1.1 200 OK\r\nContent-Length:\r\n\r\n", "abc");
    ASSERT_FALSE(Empty);
    EXPECT_EQ(Empty.error().Kind, HttpErrorKind::HttpProtocolError);
    auto ToClose = Decode("HTTP/1.1 200 OK\r\n\r\n", "abc");
    ASSERT_TRUE(ToClose);
    EXPECT_EQ(getText((*ToClose)->Body->Data), "abc");
    EXPECT_EQ((*ToClose)->Body->Status, IncomingBodyState::Ended);
    auto NoContent =
        Decode("HTTP/1.1 204 No Content\r\nContent-Length: 3\r\n\r\n", "abc");
    ASSERT_TRUE(NoContent);
    EXPECT_TRUE((*NoContent)->Body->Data.empty());
  }

  // Chunks and trailers, also when they arrive in pieces.
  {
    const std::string_view Head =
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
    const std::string_view Rest =
        "5;ext=1\r\nhello\r\n6\r\n world\r\n0\r\nX-Trailer: yes\r\n\r\nmore";
    auto Whole = Decode(Head, Rest);
    ASSERT_TRUE(Whole);
    EXPECT_FALSE((*Whole)->Body->Failure.has_value());
    EXPECT_EQ(getText((*Whole)->Body->Data), "hello world");
    ASSERT_TRUE((*Whole)->Body->Trailers.has_value());
    EXPECT_EQ((*Whole)->Body->Trailers->getFirst("x-trailer"), "yes");
    auto Pieces = decodeHttp11Response(Head, false);
    ASSERT_TRUE(Pieces);
    for (char C : Rest) {
      (*Pieces)->Body->decode(bytes(std::string_view(&C, 1)));
    }
    EXPECT_EQ((*Pieces)->Body->Status, IncomingBodyState::Ended);
    EXPECT_EQ(getText((*Pieces)->Body->Data), "hello world");
    // Blanks may follow the size of a chunk, more digits may not.
    auto Blank = Decode(Head, "5 \r\nhello\r\n6\t;ext\r\n world\r\n0\r\n\r\n");
    ASSERT_TRUE(Blank);
    EXPECT_FALSE((*Blank)->Body->Failure.has_value());
    EXPECT_EQ(getText((*Blank)->Body->Data), "hello world");
    auto Spaced = Decode(Head, "1 0\r\nabc\r\n0\r\n\r\n");
    ASSERT_TRUE(Spaced);
    ASSERT_TRUE((*Spaced)->Body->Failure.has_value());
    EXPECT_EQ((*Spaced)->Body->Failure->Kind, HttpErrorKind::HttpProtocolError);
    auto NoBreak = Decode(Head, "3\r\nabcX\r\n0\r\n\r\n");
    ASSERT_TRUE(NoBreak);
    ASSERT_TRUE((*NoBreak)->Body->Failure.has_value());
    EXPECT_EQ((*NoBreak)->Body->Failure->Kind,
              HttpErrorKind::HttpProtocolError);
    auto Short = Decode(Head, "3\r\nab");
    ASSERT_TRUE(Short);
    ASSERT_TRUE((*Short)->Body->Failure.has_value());
    EXPECT_EQ((*Short)->Body->Failure->Kind,
              HttpErrorKind::HttpResponseIncomplete);
    auto Coded =
        Decode("HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\n", "");
    ASSERT_FALSE(Coded);
    EXPECT_EQ(Coded.error().Kind, HttpErrorKind::HttpResponseTransferCoding);
  }

  // Status lines and field lines.
  for (std::string_view Head :
       {"HTTP/1.1 2000 OK\r\n\r\n", "HTTP/1.1 20 OK\r\n\r\n",
        "HTTP/1.1 099 Low\r\n\r\n", "HTTP/1.x 200 OK\r\n\r\n",
        "HTTX/9.9 oops\r\n\r\n", "HTTP/1.1 200 OK\r\nNo colon\r\n\r\n",
        "HTTP/1.1 200 OK\r\nX: a\nY: b\r\n\r\n",
        "HTTP/1.1 200 OK\r\nBad name: 1\r\n\r\n"}) {
    auto Bad = Decode(Head, "");
    ASSERT_FALSE(Bad) << Head;
    EXPECT_EQ(Bad.error().Kind, HttpErrorKind::HttpProtocolError) << Head;
  }

  // Fields the host keeps to itself.
  {
    auto Framed = Decode("HTTP/1.1 200\r\nConnection: close\r\n"
                         "Transfer-Encoding: chunked\r\nKeep-Alive: 1\r\n"
                         "Content-Type:  text/plain \r\n\r\n",
                         "0\r\n\r\n");
    ASSERT_TRUE(Framed);
    EXPECT_EQ((*Framed)->StatusCode, 200);
    EXPECT_TRUE((*Framed)->Headers.IsImmutable);
    ASSERT_EQ((*Framed)->Headers.Entries.size(), 1u);
    EXPECT_EQ((*Framed)->Headers.getFirst("content-type"), "text/plain");
  }

  // The head of a request.
  {
    OutgoingRequest Request;
    Request.ReqMethod.Kind = MethodKind::Post;
    Request.ReqScheme = Scheme();
    Request.Authority = "localhost";
    Request.Headers.Entries.emplace_back("content-length", bytes("3"));
    Request.Headers.Entries.emplace_back("content-length", bytes("0"));
    EXPECT_FALSE(Request.Headers.getContentLength());
    Request.Headers.Entries.pop_back();
    std::string Host;
    uint16_t Port = 0;
    auto Sized = encodeHttp11Request(Request, 3, Host, Port);
    ASSERT_TRUE(Sized);
    EXPECT_EQ(*Sized, "POST / HTTP/1.1\r\nHost: localhost\r\n"
                      "Connection: close\r\ncontent-length: 3\r\n\r\n");
    EXPECT_EQ(Host, "localhost");
    EXPECT_EQ(Port, 80);
    // The name of a user stays off the wire.
    Request.Authority = "user:pw@localhost:81";
    auto Private = encodeHttp11Request(Request, 3, Host, Port);
    ASSERT_TRUE(Private);
    EXPECT_EQ(*Private, "POST / HTTP/1.1\r\nHost: localhost:81\r\n"
                        "Connection: close\r\ncontent-length: 3\r\n\r\n");
    EXPECT_EQ(Host, "localhost");
    EXPECT_EQ(Port, 81);
    Request.Headers.Entries.clear();
    Request.Authority = "[::1]:8080";
    Request.PathWithQuery = "?x=1";
    auto Counted = encodeHttp11Request(Request, 0, Host, Port);
    ASSERT_TRUE(Counted);
    EXPECT_EQ(*Counted, "POST /?x=1 HTTP/1.1\r\nHost: [::1]:8080\r\n"
                        "Connection: close\r\nContent-Length: 0\r\n\r\n");
    EXPECT_EQ(Host, "::1");
    EXPECT_EQ(Port, 8080);
    auto Streamed = encodeHttp11Request(Request, std::nullopt, Host, Port);
    ASSERT_TRUE(Streamed);
    EXPECT_NE(Streamed->find("Transfer-Encoding: chunked\r\n\r\n"),
              std::string::npos);
    EXPECT_EQ(getText(encodeChunk(bytes("hello"))), "5\r\nhello\r\n");
    Fields Trailers;
    Trailers.Entries.emplace_back("x-sum", bytes("1"));
    auto Last = encodeLastChunk(Trailers);
    ASSERT_TRUE(Last);
    EXPECT_EQ(*Last, "0\r\nx-sum: 1\r\n\r\n");

    // A standard method under another spelling is that method.
    Request.ReqMethod.Kind = MethodKind::Other;
    Request.ReqMethod.Name = "PUT";
    auto Named = encodeHttp11Request(Request, 0, Host, Port);
    ASSERT_TRUE(Named);
    EXPECT_NE(Named->find("Content-Length: 0\r\n"), std::string::npos);

    // What may not go on the wire stops the request.
    Request.ReqMethod.Name = "CONNECT";
    auto Tunnel = encodeHttp11Request(Request, 0, Host, Port);
    ASSERT_FALSE(Tunnel);
    EXPECT_EQ(Tunnel.error().Kind, HttpErrorKind::HttpRequestDenied);
    Request.ReqMethod.Kind = MethodKind::Get;
    for (const auto &[Name, Value] :
         std::vector<std::pair<std::string, std::string>>{
             {"x-split", "a\r\nEvil: 1"},
             {"connection", "keep-alive"},
             {"bad name", "1"}}) {
      Request.Headers.Entries.clear();
      Request.Headers.Entries.emplace_back(Name, bytes(Value));
      auto Denied = encodeHttp11Request(Request, 0, Host, Port);
      ASSERT_FALSE(Denied) << Name;
      EXPECT_EQ(Denied.error().Kind, HttpErrorKind::HttpRequestDenied) << Name;
    }
    Trailers.Entries.emplace_back("connection", bytes("close"));
    EXPECT_FALSE(encodeLastChunk(Trailers));

    // A request that names no scheme is an `https` one.
    Request.Headers.Entries.clear();
    Request.Authority = "localhost";
    Request.ReqScheme.reset();
    auto Secure = encodeHttp11Request(Request, 0, Host, Port);
    if (WasmEdge::Host::WasiComponent::Connection::hasTls()) {
      ASSERT_TRUE(Secure);
      EXPECT_EQ(Port, 443);
    } else {
      ASSERT_FALSE(Secure);
      EXPECT_EQ(Secure.error().Kind, HttpErrorKind::InternalError);
    }
  }
}

#if !WASMEDGE_OS_WINDOWS
// A one-shot HTTP/1.1 server on the loopback that answers with chunks and a
// trailer, keeping what it received.
class OneShotServer {
public:
  bool start() {
    Fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (Fd < 0) {
      return false;
    }
    sockaddr_in Addr;
    std::memset(&Addr, 0, sizeof(Addr));
    Addr.sin_family = AF_INET;
    Addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    Addr.sin_port = 0;
    if (::bind(Fd, reinterpret_cast<sockaddr *>(&Addr), sizeof(Addr)) != 0 ||
        ::listen(Fd, 1) != 0) {
      return false;
    }
    socklen_t Len = sizeof(Addr);
    if (::getsockname(Fd, reinterpret_cast<sockaddr *>(&Addr), &Len) != 0) {
      return false;
    }
    Port = ntohs(Addr.sin_port);
    Thread = std::thread([this]() { serve(); });
    return true;
  }
  void join() {
    if (Thread.joinable()) {
      if (!Accepted) {
        // Wake the accept so a failed client does not hang the test.
        const int S = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in Addr;
        std::memset(&Addr, 0, sizeof(Addr));
        Addr.sin_family = AF_INET;
        Addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        Addr.sin_port = htons(Port);
        ::connect(S, reinterpret_cast<sockaddr *>(&Addr), sizeof(Addr));
        ::close(S);
      }
      Thread.join();
    }
    if (Fd >= 0) {
      ::close(Fd);
      Fd = -1;
    }
  }
  ~OneShotServer() { join(); }

  uint16_t Port = 0;
  std::string Received;
  std::string Reply =
      "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n"
      "Transfer-Encoding: chunked\r\n\r\n"
      "5\r\nhello\r\n6\r\n world\r\n0\r\nX-Trailer: yes\r\n\r\n";
  /// What follows the reply once the test releases the server, when held.
  std::string Tail;
  bool Hold = false;
  /// Answer the first bytes that arrive, whatever they are.
  bool Eager = false;
  std::atomic<bool> Release{false};
  /// True when the tail went out because the test released the server.
  std::atomic<bool> Released{false};
  /// True once the request arrived, and when the client left while the
  /// server held.
  std::atomic<bool> Heard{false};
  std::atomic<bool> Gone{false};
#ifdef WASMEDGE_TEST_OPENSSL
  /// The identity the server speaks TLS with, when set.
  SSL_CTX *Tls = nullptr;
#endif

private:
  void serve() {
    const int Client = ::accept(Fd, nullptr, nullptr);
    Accepted = true;
    if (Client < 0) {
      return;
    }
    // A client that sends no more and stays does not hang the test.
    timeval Patience;
    Patience.tv_sec = 3;
    Patience.tv_usec = 0;
    ::setsockopt(Client, SOL_SOCKET, SO_RCVTIMEO, &Patience, sizeof(Patience));
#ifdef WASMEDGE_TEST_OPENSSL
    SSL *Session = nullptr;
    if (Tls != nullptr) {
      Session = SSL_new(Tls);
      SSL_set_fd(Session, Client);
      if (SSL_accept(Session) <= 0) {
        SSL_free(Session);
        ::close(Client);
        return;
      }
    }
    auto Read = [Client, Session](char *Data, size_t Size) -> long {
      return Session != nullptr
                 ? SSL_read(Session, Data, static_cast<int>(Size))
                 : static_cast<long>(::read(Client, Data, Size));
    };
    auto Send = [Client, Session](const char *Data, size_t Size) -> long {
      return Session != nullptr
                 ? SSL_write(Session, Data, static_cast<int>(Size))
                 : static_cast<long>(::write(Client, Data, Size));
    };
#else
    auto Read = [Client](char *Data, size_t Size) -> long {
      return static_cast<long>(::read(Client, Data, Size));
    };
    auto Send = [Client](const char *Data, size_t Size) -> long {
      return static_cast<long>(::write(Client, Data, Size));
    };
#endif
    char Buffer[4096];
    while (true) {
      const auto N = Read(Buffer, sizeof(Buffer));
      if (N <= 0) {
        break;
      }
      Received.append(Buffer, static_cast<size_t>(N));
      const auto End = Received.find("\r\n\r\n");
      if (Eager) {
        break;
      }
      if (End == std::string::npos) {
        continue;
      }
      // A chunked body ends with its last chunk, another with its length.
      if (Received.find("Transfer-Encoding: chunked") < End) {
        if (Received.find("0\r\n", End + 4) == End + 4 ||
            Received.find("\r\n0\r\n", End + 4) != std::string::npos) {
          break;
        }
        continue;
      }
      size_t Length = 0;
      const auto CL = Received.find("Content-Length: ");
      if (CL < End) {
        Length = static_cast<size_t>(std::atoi(Received.c_str() + CL + 16));
      }
      if (Received.size() >= End + 4 + Length) {
        break;
      }
    }
    Heard = true;
    auto Write = [&Send](const std::string &Text) {
      size_t Off = 0;
      while (Off < Text.size()) {
        const auto N = Send(Text.data() + Off, Text.size() - Off);
        if (N <= 0) {
          break;
        }
        Off += static_cast<size_t>(N);
      }
    };
    Write(Reply);
    if (Hold) {
      // A client that never releases the server does not hang the test, and
      // one that leaves ends the hold; what it sends meanwhile is kept.
      for (uint32_t I = 0; I < 600 && !Release && !Gone; ++I) {
        pollfd Probe{Client, POLLIN, 0};
        if (::poll(&Probe, 1, 5) <= 0) {
          continue;
        }
        const auto N = Read(Buffer, sizeof(Buffer));
        if (N <= 0) {
          Gone = true;
        } else {
          Received.append(Buffer, static_cast<size_t>(N));
        }
      }
      Released = Release.load();
      Write(Tail);
    }
#ifdef WASMEDGE_TEST_OPENSSL
    if (Session != nullptr) {
      SSL_shutdown(Session);
      SSL_free(Session);
    }
#endif
    ::close(Client);
  }
  int Fd = -1;
  std::atomic<bool> Accepted{false};
  std::thread Thread;
};

TEST_F(WasiP2HttpTest, PostsOverLoopbackAndReadsChunks) {
  OneShotServer Server;
  ASSERT_TRUE(Server.start());

  const uint64_t F = newFields();
  ASSERT_TRUE(setField(F, "Content-Type", "text/plain"));
  auto Req =
      call(*Types, "[constructor]outgoing-request",
           {Runtime::Component::Wit<Runtime::Component::Own<Fields>>::into(
               Runtime::Component::Own<Fields>{F})});
  ASSERT_TRUE(Req);
  const uint64_t ReqRep =
      Runtime::Component::Wit<Runtime::Component::Own<OutgoingRequest>>::from(
          (*Req)[0])
          .Rep;
  auto Self =
      Runtime::Component::Wit<Runtime::Component::Borrow<OutgoingRequest>>::
          into(Runtime::Component::Borrow<OutgoingRequest>{ReqRep});
  Method Post;
  Post.Kind = MethodKind::Post;
  auto SetMethod =
      call(*Types, "[method]outgoing-request.set-method",
           {Self, Runtime::Component::Wit<Method>::into(std::move(Post))});
  ASSERT_TRUE(SetMethod);
  EXPECT_TRUE((Runtime::Component::Wit<
               Expected<Runtime::Component::WitUnit,
                        Runtime::Component::WitUnit>>::from((*SetMethod)[0])));
  Scheme Http;
  auto SetScheme =
      call(*Types, "[method]outgoing-request.set-scheme",
           {Self, Runtime::Component::Wit<std::optional<Scheme>>::into(
                      std::optional<Scheme>(Http))});
  ASSERT_TRUE(SetScheme);
  auto SetAuthority =
      call(*Types, "[method]outgoing-request.set-authority",
           {Self, Runtime::Component::Wit<std::optional<std::string>>::into(
                      "127.0.0.1:" + std::to_string(Server.Port))});
  ASSERT_TRUE(SetAuthority);
  EXPECT_TRUE(
      (Runtime::Component::Wit<
          Expected<Runtime::Component::WitUnit,
                   Runtime::Component::WitUnit>>::from((*SetAuthority)[0])));
  // A target starts at the root or at the query.
  for (const auto &[Target, IsValid] :
       std::vector<std::pair<std::string, bool>>{{"echo", false},
                                                 {"*", false},
                                                 {"http://localhost/", false},
                                                 {"/a b", false},
                                                 {"", true},
                                                 {"?x=1", true},
                                                 {"/echo?x=1", true}}) {
    auto SetPath =
        call(*Types, "[method]outgoing-request.set-path-with-query",
             {Self, Runtime::Component::Wit<std::optional<std::string>>::into(
                        std::string(Target))});
    ASSERT_TRUE(SetPath);
    EXPECT_EQ((Runtime::Component::Wit<
                   Expected<Runtime::Component::WitUnit,
                            Runtime::Component::WitUnit>>::from((*SetPath)[0]))
                  .has_value(),
              IsValid)
        << Target;
  }
  auto BadAuthority =
      call(*Types, "[method]outgoing-request.set-authority",
           {Self, Runtime::Component::Wit<std::optional<std::string>>::into(
                      std::string("host:port"))});
  ASSERT_TRUE(BadAuthority);
  EXPECT_FALSE(
      (Runtime::Component::Wit<
          Expected<Runtime::Component::WitUnit,
                   Runtime::Component::WitUnit>>::from((*BadAuthority)[0])));

  // The body is written after the request is handed to the handler.
  auto Body = call(*Types, "[method]outgoing-request.body", {Self});
  ASSERT_TRUE(Body);
  auto BodyRep = Runtime::Component::Wit<
      Expected<Runtime::Component::Own<OutgoingBody>,
               Runtime::Component::WitUnit>>::from((*Body)[0]);
  ASSERT_TRUE(BodyRep);
  auto Again = call(*Types, "[method]outgoing-request.body", {Self});
  ASSERT_TRUE(Again);
  EXPECT_FALSE((Runtime::Component::Wit<
                Expected<Runtime::Component::Own<OutgoingBody>,
                         Runtime::Component::WitUnit>>::from((*Again)[0])));
  auto Handled = call(
      *Handler, "handle",
      {Runtime::Component::Wit<Runtime::Component::Own<OutgoingRequest>>::into(
           Runtime::Component::Own<OutgoingRequest>{ReqRep}),
       Runtime::Component::Wit<std::optional<
           Runtime::Component::Own<RequestOptions>>>::into(std::nullopt)});
  ASSERT_TRUE(Handled);
  auto Future = Runtime::Component::
      Wit<HttpResult<Runtime::Component::Own<FutureIncomingResponse>>>::from(
          (*Handled)[0]);
  ASSERT_TRUE(Future);
  auto Write = call(
      *Types, "[method]outgoing-body.write",
      {Runtime::Component::Wit<Runtime::Component::Borrow<OutgoingBody>>::into(
          Runtime::Component::Borrow<OutgoingBody>{BodyRep->Rep})});
  ASSERT_TRUE(Write);
  auto Out = Runtime::Component::Wit<
      Expected<Runtime::Component::Own<OutputStream>,
               Runtime::Component::WitUnit>>::from((*Write)[0]);
  ASSERT_TRUE(Out);
  writeAll(Out->Rep, "ping");
  Io->getOutputs().remove(Out->Rep);
  auto Finish = call(
      *Types, "[static]outgoing-body.finish",
      {Runtime::Component::Wit<Runtime::Component::Own<OutgoingBody>>::into(
           Runtime::Component::Own<OutgoingBody>{BodyRep->Rep}),
       Runtime::Component::Wit<std::optional<Runtime::Component::Own<Fields>>>::
           into(std::nullopt)});
  ASSERT_TRUE(Finish);
  EXPECT_TRUE(
      Runtime::Component::Wit<HttpResult<Runtime::Component::WitUnit>>::from(
          (*Finish)[0]));

  auto FutureSelf = Runtime::Component::
      Wit<Runtime::Component::Borrow<FutureIncomingResponse>>::into(
          Runtime::Component::Borrow<FutureIncomingResponse>{Future->Rep});
  auto Sub =
      call(*Types, "[method]future-incoming-response.subscribe", {FutureSelf});
  ASSERT_TRUE(Sub);
  auto Block = call(
      *Poll, "[method]pollable.block",
      {Runtime::Component::Wit<Runtime::Component::Borrow<PollSource>>::into(
          Runtime::Component::Borrow<PollSource>{
              Runtime::Component::Wit<
                  Runtime::Component::Own<PollSource>>::from((*Sub)[0])
                  .Rep})});
  ASSERT_TRUE(Block);
  auto Got = call(*Types, "[method]future-incoming-response.get", {FutureSelf});
  ASSERT_TRUE(Got);
  auto Result = Runtime::Component::Wit<
      FutureResult<Runtime::Component::Own<IncomingResponse>>>::from((*Got)[0]);
  ASSERT_TRUE(Result);
  ASSERT_TRUE(*Result);
  ASSERT_TRUE(**Result);
  const uint64_t RespRep = (***Result).Rep;
  auto Twice =
      call(*Types, "[method]future-incoming-response.get", {FutureSelf});
  ASSERT_TRUE(Twice);
  auto Second = Runtime::Component::
      Wit<FutureResult<Runtime::Component::Own<IncomingResponse>>>::from(
          (*Twice)[0]);
  ASSERT_TRUE(Second);
  EXPECT_FALSE(*Second);

  Server.join();
  EXPECT_NE(Server.Received.find("POST /echo?x=1 HTTP/1.1\r\n"),
            std::string::npos);
  EXPECT_NE(Server.Received.find("Host: 127.0.0.1:"), std::string::npos);
  EXPECT_NE(Server.Received.find("Content-Type: text/plain\r\n"),
            std::string::npos);
  // The body left while it was written, so it went out in chunks.
  EXPECT_NE(Server.Received.find("Transfer-Encoding: chunked\r\n\r\n"
                                 "4\r\nping\r\n0\r\n\r\n"),
            std::string::npos);

  auto RespSelf =
      Runtime::Component::Wit<Runtime::Component::Borrow<IncomingResponse>>::
          into(Runtime::Component::Borrow<IncomingResponse>{RespRep});
  auto Status = call(*Types, "[method]incoming-response.status", {RespSelf});
  ASSERT_TRUE(Status);
  EXPECT_EQ(std::get<uint16_t>((*Status)[0]), 200u);
  auto Headers = call(*Types, "[method]incoming-response.headers", {RespSelf});
  ASSERT_TRUE(Headers);
  EXPECT_EQ(
      getField(Runtime::Component::Wit<Runtime::Component::Own<Fields>>::from(
                   (*Headers)[0])
                   .Rep,
               "content-type"),
      (std::vector<std::string>{"text/plain"}));
  auto Consumed = call(*Types, "[method]incoming-response.consume", {RespSelf});
  ASSERT_TRUE(Consumed);
  auto InBody = Runtime::Component::Wit<
      Expected<Runtime::Component::Own<IncomingBody>,
               Runtime::Component::WitUnit>>::from((*Consumed)[0]);
  ASSERT_TRUE(InBody);
  auto Stream = call(
      *Types, "[method]incoming-body.stream",
      {Runtime::Component::Wit<Runtime::Component::Borrow<IncomingBody>>::into(
          Runtime::Component::Borrow<IncomingBody>{InBody->Rep})});
  ASSERT_TRUE(Stream);
  auto In = Runtime::Component::Wit<
      Expected<Runtime::Component::Own<InputStream>,
               Runtime::Component::WitUnit>>::from((*Stream)[0]);
  ASSERT_TRUE(In);
  EXPECT_EQ(readAll(In->Rep), "hello world");
  Io->getInputs().remove(In->Rep);
  auto Trailers = call(
      *Types, "[static]incoming-body.finish",
      {Runtime::Component::Wit<Runtime::Component::Own<IncomingBody>>::into(
          Runtime::Component::Own<IncomingBody>{InBody->Rep})});
  ASSERT_TRUE(Trailers);
  auto TrailersSelf =
      Runtime::Component::Wit<Runtime::Component::Borrow<FutureTrailers>>::into(
          Runtime::Component::Borrow<FutureTrailers>{
              Runtime::Component::Wit<
                  Runtime::Component::Own<FutureTrailers>>::from((*Trailers)[0])
                  .Rep});
  auto GotTrailers =
      call(*Types, "[method]future-trailers.get", {TrailersSelf});
  ASSERT_TRUE(GotTrailers);
  auto T = Runtime::Component::
      Wit<FutureResult<std::optional<Runtime::Component::Own<Fields>>>>::from(
          (*GotTrailers)[0]);
  ASSERT_TRUE(T);
  ASSERT_TRUE(*T);
  ASSERT_TRUE(**T);
  ASSERT_TRUE(***T);
  EXPECT_EQ(getField((***T)->Rep, "x-trailer"),
            (std::vector<std::string>{"yes"}));
}

TEST_F(WasiP2HttpTest, ResponseArrivesAsItIsSent) {
  // The server answers with the head and a first chunk and holds the rest.
  OneShotServer Server;
  Server.Reply = "HTTP/1.1 100 Continue\r\n\r\n"
                 "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                 "5\r\nhello\r\n";
  Server.Tail = "6\r\n world\r\n0\r\n\r\n";
  Server.Hold = true;
  ASSERT_TRUE(Server.start());

  // An interim response is not the answer; the answer is there with its head.
  // Timeouts at the top of their range are no timeouts.
  auto Response = exchange(newRequest(Server.Port, newFields()),
                           std::numeric_limits<uint64_t>::max());
  ASSERT_TRUE(Response);
  auto Status = call(
      *Types, "[method]incoming-response.status",
      {Runtime::Component::Wit<Runtime::Component::Borrow<IncomingResponse>>::
           into(Runtime::Component::Borrow<IncomingResponse>{Response->Rep})});
  ASSERT_TRUE(Status);
  EXPECT_EQ(std::get<uint16_t>((*Status)[0]), 200u);
  const uint64_t In = bodyStream(Response->Rep);
  auto First = call(
      *Streams, "[method]input-stream.blocking-read",
      {Runtime::Component::Wit<Runtime::Component::Borrow<InputStream>>::into(
           Runtime::Component::Borrow<InputStream>{In}),
       ComponentValVariant{uint64_t(64)}});
  ASSERT_TRUE(First);
  auto Chunk = Runtime::Component::Wit<IoResult<std::vector<uint8_t>>>::from(
      (*First)[0]);
  ASSERT_TRUE(Chunk);
  EXPECT_EQ(getText(*Chunk), "hello");

  // The rest follows once the server sends it.
  Server.Release = true;
  EXPECT_EQ(readAll(In), " world");
  Server.join();
  EXPECT_TRUE(Server.Released);
}

TEST_F(WasiP2HttpTest, ResponseBeforeBodyEnd) {
  // Test a response that arrives while the request body is still open.
  //
  //   1.  The response is there at once.
  //   2.  The body goes on behind it, also once its future is gone.

  // The server answers the head of the request and reads on.
  OneShotServer Server;
  Server.Eager = true;
  Server.Hold = true;
  Server.Reply = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
  ASSERT_TRUE(Server.start());
  const uint64_t Req = newRequest(Server.Port, newFields());
  const auto [Body, Out] = newBody(Req);

  // The response is there at once.
  auto Future = handle(Req, 2000000000);
  ASSERT_TRUE(Future);
  auto Response = getResponse(Future->Rep);
  ASSERT_TRUE(Response);
  EXPECT_EQ(readAll(bodyStream(Response->Rep)), "ok");

  // The body goes on behind it, also once its future is gone.
  writeAll(Out, "one");
  Http->FutureIncomingResponseType->getHostDtor()(Future->Rep);
  writeAll(Out, "two");
  ASSERT_TRUE(finishBody(Body, Out));
  EXPECT_TRUE(Http->OutgoingBodies.get(Body) == nullptr);
  Server.Release = true;
  Server.join();
  EXPECT_NE(Server.Received.find("\r\n\r\n3\r\none\r\n3\r\ntwo\r\n0\r\n\r\n"),
            std::string::npos);
}

TEST_F(WasiP2HttpTest, SilentServerTimesOut) {
  // No first byte within the timeout: the exchange fails.
  {
    OneShotServer Server;
    Server.Reply.clear();
    Server.Hold = true;
    ASSERT_TRUE(Server.start());
    auto Response = exchange(newRequest(Server.Port, newFields()), 50000000);
    ASSERT_FALSE(Response);
    EXPECT_EQ(Response.error().Kind, HttpErrorKind::ConnectionReadTimeout);
    Server.Release = true;
  }

  // No further byte within the timeout: the body fails where it stopped.
  {
    OneShotServer Server;
    Server.Reply = "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nhello";
    Server.Hold = true;
    ASSERT_TRUE(Server.start());
    auto Response = exchange(newRequest(Server.Port, newFields()), 50000000);
    ASSERT_TRUE(Response);
    const uint64_t In = bodyStream(Response->Rep);
    auto Read = [this, In]() {
      auto Res = call(
          *Streams, "[method]input-stream.blocking-read",
          {Runtime::Component::Wit<Runtime::Component::Borrow<InputStream>>::
               into(Runtime::Component::Borrow<InputStream>{In}),
           ComponentValVariant{uint64_t(64)}});
      EXPECT_TRUE(Res);
      return Runtime::Component::Wit<IoResult<std::vector<uint8_t>>>::from(
          (*Res)[0]);
    };
    auto Got = Read();
    ASSERT_TRUE(Got);
    EXPECT_EQ(getText(*Got), "hello");
    auto Late = Read();
    ASSERT_FALSE(Late);
    ASSERT_FALSE(Late.error().isClosed());
    auto Code = call(
        *Types, "http-error-code",
        {Runtime::Component::Wit<Runtime::Component::Borrow<IoError>>::into(
            Runtime::Component::Borrow<IoError>{*Late.error().ErrorRep})});
    ASSERT_TRUE(Code);
    auto Mapped =
        Runtime::Component::Wit<std::optional<HttpError>>::from((*Code)[0]);
    ASSERT_TRUE(Mapped.has_value());
    EXPECT_EQ(Mapped->Kind, HttpErrorKind::ConnectionReadTimeout);
    // The failure is told once: the stream is closed after it.
    auto Again = Read();
    ASSERT_FALSE(Again);
    EXPECT_TRUE(Again.error().isClosed());
    Server.Release = true;
  }

  // The time for the first byte runs while the body is still open.
  {
    OneShotServer Server;
    Server.Reply.clear();
    Server.Hold = true;
    ASSERT_TRUE(Server.start());
    const uint64_t Req = newRequest(Server.Port, newFields());
    const auto [Body, Out] = newBody(Req);
    writeAll(Out, "ping");
    auto Response = exchange(Req, 50000000);
    ASSERT_FALSE(Response);
    EXPECT_EQ(Response.error().Kind, HttpErrorKind::ConnectionReadTimeout);
    EXPECT_TRUE(Http->OutgoingBodies.get(Body) != nullptr);
    Server.Release = true;
  }

  // A future the guest dropped ends its exchange: the connection goes.
  {
    OneShotServer Server;
    Server.Reply.clear();
    Server.Hold = true;
    ASSERT_TRUE(Server.start());
    auto Future = handle(newRequest(Server.Port, newFields()));
    ASSERT_TRUE(Future);
    // The request arrives, then the future goes as its resource does.
    for (uint32_t I = 0; I < 400 && !Server.Heard; ++I) {
      pause();
    }
    ASSERT_TRUE(Server.Heard);
    Http->FutureIncomingResponseType->getHostDtor()(Future->Rep);
    for (uint32_t I = 0; I < 400 && !Server.Gone; ++I) {
      pause();
    }
    EXPECT_TRUE(Server.Gone);
    Server.Release = true;
  }
}

TEST_F(WasiP2HttpTest, RequestBodyLength) {
  // Test the framing and the limits of a request body.
  //
  //   1.  A body finished before the request leaves goes with its length.
  //   2.  A body written while the response is awaited leaves at once.
  //   3.  A body must match the length its headers declare.
  //   4.  A body holds a window of bytes until they leave.

  // A body finished before the request leaves goes with its length.
  {
    OneShotServer Server;
    ASSERT_TRUE(Server.start());
    const uint64_t Req = newRequest(Server.Port, newFields());
    const auto [Body, Out] = newBody(Req);
    writeAll(Out, "ping");
    ASSERT_TRUE(finishBody(Body, Out));
    ASSERT_TRUE(exchange(Req));
    Server.join();
    EXPECT_NE(Server.Received.find("Content-Length: 4\r\n\r\nping"),
              std::string::npos);
    EXPECT_EQ(Server.Received.find("Transfer-Encoding"), std::string::npos);
  }

  // A body written while the response is awaited leaves at once.
  {
    OneShotServer Server;
    ASSERT_TRUE(Server.start());
    const uint64_t Req = newRequest(Server.Port, newFields());
    const auto [Body, Out] = newBody(Req);
    auto Future = handle(Req, 2000000000);
    ASSERT_TRUE(Future);
    // The exchange reaches its wait for the response while the guest waits.
    for (uint32_t I = 0; I < 4; ++I) {
      pause();
    }
    writeAll(Out, "ping");
    ASSERT_TRUE(finishBody(Body, Out));
    ASSERT_TRUE(getResponse(Future->Rep));
    Server.join();
    EXPECT_NE(Server.Received.find("\r\n\r\n4\r\nping\r\n0\r\n\r\n"),
              std::string::npos);
  }

  // A body must match the length its headers declare.
  {
    const uint64_t F = newFields();
    ASSERT_TRUE(setField(F, "Content-Length", "5"));
    const uint64_t Req = newRequest(1, F);
    const auto [Body, Out] = newBody(Req);
    writeAll(Out, "ping");
    auto Long = call(
        *Streams, "[method]output-stream.write",
        {Runtime::Component::Wit<Runtime::Component::Borrow<OutputStream>>::
             into(Runtime::Component::Borrow<OutputStream>{Out}),
         Runtime::Component::Wit<std::vector<uint8_t>>::into(bytes("!!"))});
    ASSERT_TRUE(Long);
    auto Refused =
        Runtime::Component::Wit<IoResult<Runtime::Component::WitUnit>>::from(
            (*Long)[0]);
    ASSERT_FALSE(Refused);
    ASSERT_FALSE(Refused.error().isClosed());
    auto Code = call(
        *Types, "http-error-code",
        {Runtime::Component::Wit<Runtime::Component::Borrow<IoError>>::into(
            Runtime::Component::Borrow<IoError>{*Refused.error().ErrorRep})});
    ASSERT_TRUE(Code);
    auto Mapped =
        Runtime::Component::Wit<std::optional<HttpError>>::from((*Code)[0]);
    ASSERT_TRUE(Mapped.has_value());
    EXPECT_EQ(Mapped->Kind, HttpErrorKind::HttpRequestBodySize);
    EXPECT_EQ(Mapped->Number, 6u);
    // The stream is closed after its failure, also for what would fit.
    for (const auto &[Name, Args] :
         std::vector<std::pair<const char *, std::vector<ComponentValVariant>>>{
             {"[method]output-stream.write",
              {Runtime::Component::Wit<std::vector<uint8_t>>::into(
                  bytes("!"))}},
             {"[method]output-stream.flush", {}},
             {"[method]output-stream.check-write", {}}}) {
      std::vector<ComponentValVariant> All{
          Runtime::Component::Wit<Runtime::Component::Borrow<OutputStream>>::
              into(Runtime::Component::Borrow<OutputStream>{Out})};
      All.insert(All.end(), Args.begin(), Args.end());
      auto Late = call(*Streams, Name, std::move(All));
      ASSERT_TRUE(Late) << Name;
      const auto &Result = getComponentVal<ResultVal>((*Late)[0]);
      ASSERT_FALSE(Result.IsOk) << Name;
      ASSERT_TRUE(Result.Payload.has_value()) << Name;
      EXPECT_EQ(getComponentVal<VariantVal>(*Result.Payload).Case, 1u) << Name;
    }
    auto Short = finishBody(Body, Out);
    ASSERT_FALSE(Short);
    EXPECT_EQ(Short.error().Kind, HttpErrorKind::HttpRequestBodySize);
    EXPECT_EQ(Short.error().Number, 6u);
    // An error that no http body made has no `error-code`.
    auto Other = call(
        *Types, "http-error-code",
        {Runtime::Component::Wit<Runtime::Component::Borrow<IoError>>::into(
            Runtime::Component::Borrow<IoError>{
                Io->getErrors().add(std::make_unique<IoError>(
                    IoError{__WASI_ERRNO_PIPE, "broken pipe"}))})});
    ASSERT_TRUE(Other);
    EXPECT_FALSE(
        Runtime::Component::Wit<std::optional<HttpError>>::from((*Other)[0])
            .has_value());
  }

  // A body holds a window of bytes until they leave.
  {
    const uint64_t Req = newRequest(1, newFields());
    const auto [Body, Out] = newBody(Req);
    auto Permit = [this, Stream = Out]() {
      auto Res = call(
          *Streams, "[method]output-stream.check-write",
          {Runtime::Component::Wit<Runtime::Component::Borrow<OutputStream>>::
               into(Runtime::Component::Borrow<OutputStream>{Stream})});
      EXPECT_TRUE(Res);
      return Runtime::Component::Wit<IoResult<uint64_t>>::from((*Res)[0]);
    };
    auto Room = Permit();
    ASSERT_TRUE(Room);
    ASSERT_GT(*Room, 0u);
    auto Fill = call(
        *Streams, "[method]output-stream.write",
        {Runtime::Component::Wit<Runtime::Component::Borrow<OutputStream>>::
             into(Runtime::Component::Borrow<OutputStream>{Out}),
         Runtime::Component::Wit<std::vector<uint8_t>>::into(
             std::vector<uint8_t>(static_cast<size_t>(*Room), 'x'))});
    ASSERT_TRUE(Fill);
    auto Full = Permit();
    ASSERT_TRUE(Full);
    EXPECT_EQ(*Full, 0u);
    EXPECT_TRUE(Http->OutgoingBodies.get(Body) != nullptr);
  }
}

TEST_F(WasiP2HttpTest, ResponseBodyLength) {
  // Test the framing of the response a server sends.
  //
  //   1.  A body that is whole goes with its length.
  //   2.  Length fields that agree go out as one.
  //   3.  A length that nothing meets stops the response.
  //   4.  A body longer than its length fails with the size of the response.

  // What the client receives for a response with these length fields and
  // this body, and how far the response got.
  auto Answer = [this](const std::vector<std::string> &Lengths,
                       const std::optional<std::string> &Text) {
    int Pair[2] = {-1, -1};
    EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, Pair), 0);
    // The fields hold what a copy of received headers may hold: a guest
    // cannot give a name two lengths itself.
    const uint64_t F = newFields();
    for (const auto &Length : Lengths) {
      Http->FieldsTable.get(F)->add("content-length", bytes(Length));
    }
    auto Resp =
        call(*Types, "[constructor]outgoing-response",
             {Runtime::Component::Wit<Runtime::Component::Own<Fields>>::into(
                 Runtime::Component::Own<Fields>{F})});
    EXPECT_TRUE(Resp);
    const uint64_t RespRep =
        Runtime::Component::Wit<
            Runtime::Component::Own<OutgoingResponse>>::from((*Resp)[0])
            .Rep;
    if (Text) {
      auto Body = call(
          *Types, "[method]outgoing-response.body",
          {Runtime::Component::
               Wit<Runtime::Component::Borrow<OutgoingResponse>>::into(
                   Runtime::Component::Borrow<OutgoingResponse>{RespRep})});
      EXPECT_TRUE(Body);
      const uint64_t BodyRep =
          Runtime::Component::Wit<
              Expected<Runtime::Component::Own<OutgoingBody>,
                       Runtime::Component::WitUnit>>::from((*Body)[0])
              ->Rep;
      auto Write = call(
          *Types, "[method]outgoing-body.write",
          {Runtime::Component::Wit<Runtime::Component::Borrow<OutgoingBody>>::
               into(Runtime::Component::Borrow<OutgoingBody>{BodyRep})});
      EXPECT_TRUE(Write);
      const uint64_t Out =
          Runtime::Component::Wit<
              Expected<Runtime::Component::Own<OutputStream>,
                       Runtime::Component::WitUnit>>::from((*Write)[0])
              ->Rep;
      writeAll(Out, *Text);
      finishBody(BodyRep, Out);
    }
    auto Node = Host::WASI::VINode::fromFd(Pair[0], __WASI_RIGHTS_FD_WRITE,
                                           __WASI_RIGHTS_FD_WRITE);
    EXPECT_TRUE(Node);
    auto Param = std::make_unique<ResponseOutparam>();
    Param->Conn = std::make_shared<Host::WasiComponent::Connection>(*Node);
    const uint64_t ParamRep = Http->Outparams.add(std::move(Param));
    EXPECT_TRUE(call(
        *Types, "[static]response-outparam.set",
        {Runtime::Component::Wit<Runtime::Component::Own<ResponseOutparam>>::
             into(Runtime::Component::Own<ResponseOutparam>{ParamRep}),
         Runtime::Component::
             Wit<HttpResult<Runtime::Component::Own<OutgoingResponse>>>::into(
                 HttpResult<Runtime::Component::Own<OutgoingResponse>>(
                     Runtime::Component::Own<OutgoingResponse>{RespRep}))}));
    Http->sendResponse(ParamRep);
    auto Left = Http->Outparams.remove(ParamRep);
    EXPECT_TRUE(Left);
    const auto At = Left ? Left->Status : ResponseOutparamState::Failed;
    if (Left && Left->Response && *Left->Response) {
      Http->OutgoingBodies.remove((**Left->Response).BodyRep);
    }
    Left.reset();
    ::close(Pair[0]);
    std::string Wire;
    char Buffer[512];
    for (auto N = ::read(Pair[1], Buffer, sizeof(Buffer)); N > 0;
         N = ::read(Pair[1], Buffer, sizeof(Buffer))) {
      Wire.append(Buffer, static_cast<size_t>(N));
    }
    ::close(Pair[1]);
    return std::make_pair(Wire, At);
  };
  // A body that is whole goes with its length.
  {
    const auto [Wire, At] = Answer({}, "pong");
    EXPECT_EQ(Wire, "HTTP/1.1 200 OK\r\ncontent-length: 4\r\n"
                    "connection: close\r\n\r\npong");
    EXPECT_EQ(At, ResponseOutparamState::Done);
  }

  // Length fields that agree go out as one.
  {
    const auto [Wire, At] = Answer({"4", "4"}, "pong");
    EXPECT_EQ(Wire, "HTTP/1.1 200 OK\r\ncontent-length: 4\r\n"
                    "connection: close\r\n\r\npong");
    EXPECT_EQ(At, ResponseOutparamState::Done);
    const auto [Empty, EmptyAt] = Answer({"0"}, std::nullopt);
    EXPECT_EQ(Empty, "HTTP/1.1 200 OK\r\ncontent-length: 0\r\n"
                     "connection: close\r\n\r\n");
    EXPECT_EQ(EmptyAt, ResponseOutparamState::Done);
  }

  // A length that nothing meets stops the response.
  for (const auto &[Lengths, Text] : std::vector<
           std::pair<std::vector<std::string>, std::optional<std::string>>>{
           {{"3", "4"}, "pong"},
           {{"x"}, "pong"},
           {{"5"}, std::nullopt},
           {{"5"}, "pong"}}) {
    const auto [Wire, At] = Answer(Lengths, Text);
    EXPECT_EQ(Wire, "") << Lengths[0];
    EXPECT_EQ(At, ResponseOutparamState::Head) << Lengths[0];
  }

  // A body longer than its length fails with the size of the response.
  {
    const uint64_t F = newFields();
    ASSERT_TRUE(setField(F, "Content-Length", "3"));
    auto Resp =
        call(*Types, "[constructor]outgoing-response",
             {Runtime::Component::Wit<Runtime::Component::Own<Fields>>::into(
                 Runtime::Component::Own<Fields>{F})});
    ASSERT_TRUE(Resp);
    auto Body = call(
        *Types, "[method]outgoing-response.body",
        {Runtime::Component::Wit<Runtime::Component::Borrow<OutgoingResponse>>::
             into(Runtime::Component::Borrow<OutgoingResponse>{
                 Runtime::Component::Wit<Runtime::Component::Own<
                     OutgoingResponse>>::from((*Resp)[0])
                     .Rep})});
    ASSERT_TRUE(Body);
    auto Write = call(
        *Types, "[method]outgoing-body.write",
        {Runtime::Component::Wit<Runtime::Component::Borrow<OutgoingBody>>::
             into(Runtime::Component::Borrow<OutgoingBody>{
                 Runtime::Component::Wit<
                     Expected<Runtime::Component::Own<OutgoingBody>,
                              Runtime::Component::WitUnit>>::from((*Body)[0])
                     ->Rep})});
    ASSERT_TRUE(Write);
    auto Long = call(
        *Streams, "[method]output-stream.write",
        {Runtime::Component::Wit<Runtime::Component::Borrow<OutputStream>>::
             into(Runtime::Component::Borrow<OutputStream>{
                 Runtime::Component::Wit<
                     Expected<Runtime::Component::Own<OutputStream>,
                              Runtime::Component::WitUnit>>::from((*Write)[0])
                     ->Rep}),
         Runtime::Component::Wit<std::vector<uint8_t>>::into(bytes("pong"))});
    ASSERT_TRUE(Long);
    auto Refused =
        Runtime::Component::Wit<IoResult<Runtime::Component::WitUnit>>::from(
            (*Long)[0]);
    ASSERT_FALSE(Refused);
    ASSERT_FALSE(Refused.error().isClosed());
    auto Code = call(
        *Types, "http-error-code",
        {Runtime::Component::Wit<Runtime::Component::Borrow<IoError>>::into(
            Runtime::Component::Borrow<IoError>{*Refused.error().ErrorRep})});
    ASSERT_TRUE(Code);
    auto Mapped =
        Runtime::Component::Wit<std::optional<HttpError>>::from((*Code)[0]);
    ASSERT_TRUE(Mapped.has_value());
    EXPECT_EQ(Mapped->Kind, HttpErrorKind::HttpResponseBodySize);
    EXPECT_EQ(Mapped->Number, 4u);
  }
}

TEST_F(WasiP2HttpTest, ResponseToSlowClient) {
  // Test the response of a server whose client is slow or gone.
  //
  //   1.  The response leaves as its body is written.
  //   2.  A stream the client holds back goes on once it reads.
  //   3.  A client that takes nothing for its time closes the stream.
  //   4.  Nothing holds the connection once the outparam is gone.
  //   5.  A client that left closes the stream.

  // A response set on a connection its outparam owns, for a client that may
  // take nothing for Patience: the descriptor of the client, the outparam,
  // the body and the stream of the body.
  auto Start = [this](uint64_t Patience) {
    int Pair[2] = {-1, -1};
    EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM, 0, Pair), 0);
    EXPECT_EQ(::fcntl(Pair[0], F_SETFL, O_NONBLOCK), 0);
    auto Param = std::make_unique<ResponseOutparam>();
    Param->Conn = std::make_shared<Host::WasiComponent::Connection>(
        std::make_shared<Host::WASI::VINode>(Host::WASI::INode(Pair[0]),
                                             __WASI_RIGHTS_FD_WRITE,
                                             __WASI_RIGHTS_FD_WRITE));
    Param->BetweenBytes = Patience;
    const uint64_t ParamRep = Http->Outparams.add(std::move(Param));
    auto Resp =
        call(*Types, "[constructor]outgoing-response",
             {Runtime::Component::Wit<Runtime::Component::Own<Fields>>::into(
                 Runtime::Component::Own<Fields>{newFields()})});
    EXPECT_TRUE(Resp);
    const uint64_t RespRep =
        Runtime::Component::Wit<
            Runtime::Component::Own<OutgoingResponse>>::from((*Resp)[0])
            .Rep;
    auto Body = call(
        *Types, "[method]outgoing-response.body",
        {Runtime::Component::Wit<Runtime::Component::Borrow<OutgoingResponse>>::
             into(Runtime::Component::Borrow<OutgoingResponse>{RespRep})});
    EXPECT_TRUE(Body);
    const uint64_t BodyRep =
        Runtime::Component::Wit<
            Expected<Runtime::Component::Own<OutgoingBody>,
                     Runtime::Component::WitUnit>>::from((*Body)[0])
            ->Rep;
    auto Write = call(
        *Types, "[method]outgoing-body.write",
        {Runtime::Component::Wit<Runtime::Component::Borrow<OutgoingBody>>::
             into(Runtime::Component::Borrow<OutgoingBody>{BodyRep})});
    EXPECT_TRUE(Write);
    const uint64_t Out =
        Runtime::Component::Wit<
            Expected<Runtime::Component::Own<OutputStream>,
                     Runtime::Component::WitUnit>>::from((*Write)[0])
            ->Rep;
    EXPECT_TRUE(call(
        *Types, "[static]response-outparam.set",
        {Runtime::Component::Wit<Runtime::Component::Own<ResponseOutparam>>::
             into(Runtime::Component::Own<ResponseOutparam>{ParamRep}),
         Runtime::Component::
             Wit<HttpResult<Runtime::Component::Own<OutgoingResponse>>>::into(
                 HttpResult<Runtime::Component::Own<OutgoingResponse>>(
                     Runtime::Component::Own<OutgoingResponse>{RespRep}))}));
    return std::make_tuple(Pair[1], ParamRep, BodyRep, Out);
  };
  // What the client receives until the connection is silent or, with IsEnded
  // set, closed.
  auto Receive = [](int Client, bool &IsEnded) {
    std::string Wire;
    char Buffer[4096];
    pollfd Probe{Client, POLLIN, 0};
    while (!IsEnded && ::poll(&Probe, 1, 200) > 0) {
      const auto N = ::read(Client, Buffer, sizeof(Buffer));
      if (N <= 0) {
        IsEnded = true;
      } else {
        Wire.append(Buffer, static_cast<size_t>(N));
      }
    }
    return Wire;
  };
  auto Permit = [this](uint64_t Stream) {
    auto Res = call(
        *Streams, "[method]output-stream.check-write",
        {Runtime::Component::Wit<Runtime::Component::Borrow<OutputStream>>::
             into(Runtime::Component::Borrow<OutputStream>{Stream})});
    EXPECT_TRUE(Res);
    return Runtime::Component::Wit<IoResult<uint64_t>>::from((*Res)[0]);
  };
  auto Put = [this](uint64_t Stream, std::vector<uint8_t> Data) {
    auto Res = call(
        *Streams, "[method]output-stream.write",
        {Runtime::Component::Wit<Runtime::Component::Borrow<OutputStream>>::
             into(Runtime::Component::Borrow<OutputStream>{Stream}),
         Runtime::Component::Wit<std::vector<uint8_t>>::into(std::move(Data))});
    EXPECT_TRUE(Res);
    return Runtime::Component::Wit<IoResult<Runtime::Component::WitUnit>>::from(
        (*Res)[0]);
  };
  // Write until the stream takes no more: the client holds the rest back.
  auto Fill = [&Permit, &Put](uint64_t Stream) {
    for (uint32_t I = 0; I < 64; ++I) {
      auto Room = Permit(Stream);
      if (!Room || *Room == 0) {
        return;
      }
      EXPECT_TRUE(
          Put(Stream, std::vector<uint8_t>(static_cast<size_t>(*Room), 'x')));
    }
  };
  auto Block = [this](uint64_t Stream) {
    auto Sub = call(
        *Streams, "[method]output-stream.subscribe",
        {Runtime::Component::Wit<Runtime::Component::Borrow<OutputStream>>::
             into(Runtime::Component::Borrow<OutputStream>{Stream})});
    EXPECT_TRUE(Sub);
    EXPECT_TRUE(call(
        *Poll, "[method]pollable.block",
        {Runtime::Component::Wit<Runtime::Component::Borrow<PollSource>>::into(
            Runtime::Component::Borrow<PollSource>{
                Runtime::Component::Wit<
                    Runtime::Component::Own<PollSource>>::from((*Sub)[0])
                    .Rep})}));
  };
  const std::string Head = "HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n"
                           "connection: close\r\n\r\n";
  const uint64_t Patient = UINT64_C(10000000000);

  // The response leaves as its body is written.
  {
    const auto [Client, ParamRep, BodyRep, Out] = Start(Patient);
    bool IsEnded = false;
    EXPECT_EQ(Receive(Client, IsEnded), Head);
    EXPECT_TRUE(Put(Out, bytes("ping")));
    EXPECT_EQ(Receive(Client, IsEnded), "4\r\nping\r\n");
    ASSERT_TRUE(finishBody(BodyRep, Out));
    EXPECT_EQ(Receive(Client, IsEnded), "0\r\n\r\n");
    EXPECT_FALSE(IsEnded);
    ASSERT_TRUE(Http->Outparams.get(ParamRep) != nullptr);
    EXPECT_EQ(Http->Outparams.get(ParamRep)->Status,
              ResponseOutparamState::Done);
    Http->Outparams.remove(ParamRep);
    Http->OutgoingBodies.remove(BodyRep);
    ::close(Client);
  }

  // A stream the client holds back goes on once it reads.
  {
    const auto [Client, ParamRep, BodyRep, Out] = Start(Patient);
    Fill(Out);
    auto Full = Permit(Out);
    ASSERT_TRUE(Full);
    ASSERT_EQ(*Full, 0u);
    bool IsEnded = false;
    std::string Wire;
    std::thread Reader([&Receive, &Wire, &IsEnded, Descriptor = Client]() {
      Wire = Receive(Descriptor, IsEnded);
    });
    Block(Out);
    auto Room = Permit(Out);
    ASSERT_TRUE(Room);
    EXPECT_GT(*Room, 0u);
    Reader.join();
    EXPECT_EQ(Wire.substr(0, Head.size()), Head);
    Http->Outparams.remove(ParamRep);
    Http->OutgoingBodies.remove(BodyRep);
    ::close(Client);
  }

  // A client that takes nothing for its time closes the stream.
  {
    const auto [Client, ParamRep, BodyRep, Out] = Start(50000000);
    Fill(Out);
    Block(Out);
    auto Late = Permit(Out);
    ASSERT_FALSE(Late);
    EXPECT_TRUE(Late.error().isClosed());
    ASSERT_TRUE(Http->Outparams.get(ParamRep) != nullptr);
    EXPECT_EQ(Http->Outparams.get(ParamRep)->Status,
              ResponseOutparamState::Failed);
    Http->Outparams.remove(ParamRep);
    Http->OutgoingBodies.remove(BodyRep);
    ::close(Client);
  }

  // Nothing holds the connection once the outparam is gone.
  {
    const auto [Client, ParamRep, BodyRep, Out] = Start(Patient);
    Fill(Out);
    auto Full = Permit(Out);
    ASSERT_TRUE(Full);
    ASSERT_EQ(*Full, 0u);
    Http->Outparams.remove(ParamRep);
    Http->OutgoingBodies.remove(BodyRep);
    bool IsEnded = false;
    const std::string Wire = Receive(Client, IsEnded);
    EXPECT_EQ(Wire.substr(0, Head.size()), Head);
    EXPECT_TRUE(IsEnded);
    ::close(Client);
  }

  // A client that left closes the stream.
  {
    auto *Saved = std::signal(SIGPIPE, SIG_IGN);
    const auto [Client, ParamRep, BodyRep, Out] = Start(Patient);
    ::close(Client);
    EXPECT_TRUE(Put(Out, bytes("ping")));
    auto Gone = Permit(Out);
    ASSERT_FALSE(Gone);
    EXPECT_TRUE(Gone.error().isClosed());
    ASSERT_TRUE(Http->Outparams.get(ParamRep) != nullptr);
    EXPECT_EQ(Http->Outparams.get(ParamRep)->Status,
              ResponseOutparamState::Failed);
    Http->Outparams.remove(ParamRep);
    Http->OutgoingBodies.remove(BodyRep);
    std::signal(SIGPIPE, Saved);
  }
}

TEST_F(WasiP2HttpTest, ReportsRefusedAndUnsupported) {
  auto Req =
      call(*Types, "[constructor]outgoing-request",
           {Runtime::Component::Wit<Runtime::Component::Own<Fields>>::into(
               Runtime::Component::Own<Fields>{newFields()})});
  ASSERT_TRUE(Req);
  const uint64_t ReqRep =
      Runtime::Component::Wit<Runtime::Component::Own<OutgoingRequest>>::from(
          (*Req)[0])
          .Rep;
  auto Self =
      Runtime::Component::Wit<Runtime::Component::Borrow<OutgoingRequest>>::
          into(Runtime::Component::Borrow<OutgoingRequest>{ReqRep});
  ASSERT_TRUE(call(*Types, "[method]outgoing-request.set-scheme",
                   {Self, Runtime::Component::Wit<std::optional<Scheme>>::into(
                              std::optional<Scheme>(Scheme()))}));
  ASSERT_TRUE(
      call(*Types, "[method]outgoing-request.set-authority",
           {Self, Runtime::Component::Wit<std::optional<std::string>>::into(
                      std::string("127.0.0.1:1"))}));
  auto Handled = call(
      *Handler, "handle",
      {Runtime::Component::Wit<Runtime::Component::Own<OutgoingRequest>>::into(
           Runtime::Component::Own<OutgoingRequest>{ReqRep}),
       Runtime::Component::Wit<std::optional<
           Runtime::Component::Own<RequestOptions>>>::into(std::nullopt)});
  ASSERT_TRUE(Handled);
  auto Future = Runtime::Component::
      Wit<HttpResult<Runtime::Component::Own<FutureIncomingResponse>>>::from(
          (*Handled)[0]);
  ASSERT_TRUE(Future);
  auto FutureSelf = Runtime::Component::
      Wit<Runtime::Component::Borrow<FutureIncomingResponse>>::into(
          Runtime::Component::Borrow<FutureIncomingResponse>{Future->Rep});
  auto Early =
      call(*Types, "[method]future-incoming-response.get", {FutureSelf});
  ASSERT_TRUE(Early);
  EXPECT_FALSE(
      Runtime::Component::
          Wit<FutureResult<Runtime::Component::Own<IncomingResponse>>>::from(
              (*Early)[0]));
  auto Sub =
      call(*Types, "[method]future-incoming-response.subscribe", {FutureSelf});
  ASSERT_TRUE(Sub);
  ASSERT_TRUE(call(
      *Poll, "[method]pollable.block",
      {Runtime::Component::Wit<Runtime::Component::Borrow<PollSource>>::into(
          Runtime::Component::Borrow<PollSource>{
              Runtime::Component::Wit<
                  Runtime::Component::Own<PollSource>>::from((*Sub)[0])
                  .Rep})}));
  auto Got = call(*Types, "[method]future-incoming-response.get", {FutureSelf});
  ASSERT_TRUE(Got);
  auto Result = Runtime::Component::Wit<
      FutureResult<Runtime::Component::Own<IncomingResponse>>>::from((*Got)[0]);
  ASSERT_TRUE(Result);
  ASSERT_TRUE(*Result);
  ASSERT_FALSE(**Result);
  EXPECT_EQ((**Result).error().Kind, HttpErrorKind::ConnectionRefused);

  // What is wrong with a request is the answer of `handle`: a scheme that is
  // no protocol of the client, a length without a body.
  {
    Scheme Ftp;
    Ftp.Kind = SchemeKind::Other;
    Ftp.Name = "ftp";
    for (const bool HasLength : {false, true}) {
      const uint64_t Headers = newFields();
      if (HasLength) {
        ASSERT_TRUE(setField(Headers, "content-length", "3"));
      }
      const uint64_t Bad = newRequest(1, Headers);
      if (!HasLength) {
        ASSERT_TRUE(
            call(*Types, "[method]outgoing-request.set-scheme",
                 {Runtime::Component::
                      Wit<Runtime::Component::Borrow<OutgoingRequest>>::into(
                          Runtime::Component::Borrow<OutgoingRequest>{Bad}),
                  Runtime::Component::Wit<std::optional<Scheme>>::into(
                      std::optional<Scheme>(Ftp))}));
      }
      auto Refused = call(
          *Handler, "handle",
          {Runtime::Component::Wit<Runtime::Component::Own<OutgoingRequest>>::
               into(Runtime::Component::Own<OutgoingRequest>{Bad}),
           Runtime::Component::Wit<std::optional<
               Runtime::Component::Own<RequestOptions>>>::into(std::nullopt)});
      ASSERT_TRUE(Refused);
      auto NoFuture =
          Runtime::Component::Wit<HttpResult<Runtime::Component::Own<
              FutureIncomingResponse>>>::from((*Refused)[0]);
      ASSERT_FALSE(NoFuture) << HasLength;
      EXPECT_EQ(NoFuture.error().Kind, HasLength
                                           ? HttpErrorKind::HttpRequestBodySize
                                           : HttpErrorKind::HttpProtocolError);
      if (HasLength) {
        EXPECT_EQ(NoFuture.error().Number, std::optional<uint64_t>(0));
      }
    }
  }

  // Without TLS at hand, no `https` request is made, named or by default.
  if (!Host::WasiComponent::Connection::hasTls()) {
    Scheme Https;
    Https.Kind = SchemeKind::Https;
    for (const auto &Named :
         {std::optional<Scheme>(Https), std::optional<Scheme>()}) {
      auto Req2 =
          call(*Types, "[constructor]outgoing-request",
               {Runtime::Component::Wit<Runtime::Component::Own<Fields>>::into(
                   Runtime::Component::Own<Fields>{newFields()})});
      ASSERT_TRUE(Req2);
      const uint64_t Rep2 =
          Runtime::Component::Wit<
              Runtime::Component::Own<OutgoingRequest>>::from((*Req2)[0])
              .Rep;
      auto Self2 =
          Runtime::Component::Wit<Runtime::Component::Borrow<OutgoingRequest>>::
              into(Runtime::Component::Borrow<OutgoingRequest>{Rep2});
      ASSERT_TRUE(
          call(*Types, "[method]outgoing-request.set-scheme",
               {Self2, Runtime::Component::Wit<std::optional<Scheme>>::into(
                           std::optional<Scheme>(Named))}));
      ASSERT_TRUE(call(
          *Types, "[method]outgoing-request.set-authority",
          {Self2, Runtime::Component::Wit<std::optional<std::string>>::into(
                      std::string("example.com"))}));
      auto Handled2 = call(
          *Handler, "handle",
          {Runtime::Component::Wit<Runtime::Component::Own<OutgoingRequest>>::
               into(Runtime::Component::Own<OutgoingRequest>{Rep2}),
           Runtime::Component::Wit<std::optional<
               Runtime::Component::Own<RequestOptions>>>::into(std::nullopt)});
      ASSERT_TRUE(Handled2);
      auto Future2 = Runtime::Component::Wit<HttpResult<Runtime::Component::Own<
          FutureIncomingResponse>>>::from((*Handled2)[0]);
      ASSERT_FALSE(Future2);
      EXPECT_EQ(Future2.error().Kind, HttpErrorKind::InternalError);
      ASSERT_TRUE(Future2.error().Text);
      EXPECT_EQ(*Future2.error().Text, "TLS is not supported: the host has no "
                                       "OpenSSL 1.1.1 or later loaded");
    }
  }
}

#ifdef WASMEDGE_TEST_OPENSSL
// A TLS identity of its own for `localhost`, trusted by the clients that are
// made while it lives.
class LocalIdentity {
public:
  LocalIdentity() {
    EVP_PKEY_CTX *Gen = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
    EVP_PKEY_keygen_init(Gen);
    EVP_PKEY_CTX_set_rsa_keygen_bits(Gen, 2048);
    EVP_PKEY_keygen(Gen, &Key);
    EVP_PKEY_CTX_free(Gen);
    Cert = X509_new();
    X509_set_version(Cert, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(Cert), 1);
    X509_gmtime_adj(X509_getm_notBefore(Cert), -60);
    X509_gmtime_adj(X509_getm_notAfter(Cert), 3600);
    X509_set_pubkey(Cert, Key);
    X509_NAME *Name = X509_NAME_new();
    X509_NAME_add_entry_by_txt(
        Name, "CN", MBSTRING_ASC,
        reinterpret_cast<const unsigned char *>("localhost"), -1, -1, 0);
    X509_set_subject_name(Cert, Name);
    X509_set_issuer_name(Cert, Name);
    X509_NAME_free(Name);
    X509V3_CTX Ext;
    X509V3_set_ctx_nodb(&Ext);
    X509V3_set_ctx(&Ext, Cert, Cert, nullptr, nullptr, 0);
    for (const auto &[Nid, Value] :
         {std::pair{NID_subject_alt_name, "DNS:localhost"},
          std::pair{NID_basic_constraints, "critical,CA:TRUE"}}) {
      X509_EXTENSION *Made = X509V3_EXT_conf_nid(nullptr, &Ext, Nid, Value);
      X509_add_ext(Cert, Made, -1);
      X509_EXTENSION_free(Made);
    }
    X509_sign(Cert, Key, EVP_sha256());
    Server = SSL_CTX_new(TLS_server_method());
    SSL_CTX_use_certificate(Server, Cert);
    SSL_CTX_use_PrivateKey(Server, Key);
    // The clients read the roots they trust from this file.
    Path = "wasmedge_p2_http_test_root.pem";
    if (FILE *File = std::fopen(Path.c_str(), "w")) {
      PEM_write_X509(File, Cert);
      std::fclose(File);
    }
    ::setenv("SSL_CERT_FILE", Path.c_str(), 1);
  }
  ~LocalIdentity() {
    ::unsetenv("SSL_CERT_FILE");
    std::remove(Path.c_str());
    SSL_CTX_free(Server);
    X509_free(Cert);
    EVP_PKEY_free(Key);
  }
  SSL_CTX *Server = nullptr;

private:
  EVP_PKEY *Key = nullptr;
  X509 *Cert = nullptr;
  std::string Path;
};
#endif

TEST_F(WasiP2HttpTest, TlsExchange) {
  // Test the requests of the `https` scheme.
  //
  //   1.  A server with a trusted certificate for the host of the request.
  //   2.  A certificate that names another host.
  //   3.  A server that speaks no TLS, also for a request without a scheme.
  //   4.  A server that answers the hello with an alert.
  if (!Host::WasiComponent::Connection::hasTls()) {
    GTEST_SKIP();
  }
  auto NewRequest = [this](const std::string &Authority,
                           bool HasScheme = true) {
    const uint64_t Req = newRequest(0, newFields());
    auto Self =
        Runtime::Component::Wit<Runtime::Component::Borrow<OutgoingRequest>>::
            into(Runtime::Component::Borrow<OutgoingRequest>{Req});
    Scheme Https;
    Https.Kind = SchemeKind::Https;
    EXPECT_TRUE(call(
        *Types, "[method]outgoing-request.set-scheme",
        {Self, Runtime::Component::Wit<std::optional<Scheme>>::into(
                   HasScheme ? std::optional<Scheme>(Https) : std::nullopt)}));
    EXPECT_TRUE(
        call(*Types, "[method]outgoing-request.set-authority",
             {Self, Runtime::Component::Wit<std::optional<std::string>>::into(
                        std::string(Authority))}));
    return Req;
  };

#ifdef WASMEDGE_TEST_OPENSSL
  LocalIdentity Identity;
  // A server with a trusted certificate for the host of the request.
  {
    OneShotServer Server;
    Server.Tls = Identity.Server;
    ASSERT_TRUE(Server.start());
    auto Response =
        exchange(NewRequest("localhost:" + std::to_string(Server.Port)));
    ASSERT_TRUE(Response);
    EXPECT_EQ(readAll(bodyStream(Response->Rep)), "hello world");
    Server.join();
    EXPECT_EQ(Server.Received.substr(0, 16), "POST / HTTP/1.1\r");
  }

  // A certificate that names another host.
  {
    OneShotServer Server;
    Server.Tls = Identity.Server;
    ASSERT_TRUE(Server.start());
    auto Response =
        exchange(NewRequest("127.0.0.1:" + std::to_string(Server.Port)));
    ASSERT_FALSE(Response);
    EXPECT_EQ(Response.error().Kind, HttpErrorKind::TlsCertificateError);
  }
#endif

  // A server that speaks no TLS.
  for (const bool HasScheme : {true, false}) {
    OneShotServer Server;
    Server.Reply = "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n";
    Server.Eager = true;
    ASSERT_TRUE(Server.start());
    auto Response = exchange(
        NewRequest("localhost:" + std::to_string(Server.Port), HasScheme));
    ASSERT_FALSE(Response);
    EXPECT_EQ(Response.error().Kind, HttpErrorKind::TlsProtocolError)
        << HasScheme;
  }

  // A server that answers the hello with an alert.
  {
    OneShotServer Server;
    Server.Reply = std::string("\x15\x03\x03\x00\x02\x02\x28", 7);
    Server.Eager = true;
    ASSERT_TRUE(Server.start());
    auto Response =
        exchange(NewRequest("localhost:" + std::to_string(Server.Port)));
    ASSERT_FALSE(Response);
    EXPECT_EQ(Response.error().Kind, HttpErrorKind::TlsAlertReceived);
    EXPECT_EQ(Response.error().Number, std::optional<uint64_t>(40));
  }
}
#endif

TEST_F(WasiP2HttpTest, IncomingSideServesHandler) {
  // The host puts a request in front of a handler and reads its response.
  auto R = std::make_unique<IncomingRequest>();
  R->ReqMethod.Kind = MethodKind::Put;
  R->PathWithQuery = "/items/1";
  R->Authority = "localhost";
  R->ReqScheme = Scheme();
  R->Headers.Entries.emplace_back("content-type", bytes("text/plain"));
  R->Body = std::make_unique<IncomingBody>();
  R->Body->Data = bytes("payload");
  const uint64_t ReqRep = Http->IncomingRequests.add(std::move(R));
  const uint64_t ParamRep =
      Http->Outparams.add(std::make_unique<ResponseOutparam>());

  auto Self =
      Runtime::Component::Wit<Runtime::Component::Borrow<IncomingRequest>>::
          into(Runtime::Component::Borrow<IncomingRequest>{ReqRep});
  auto M = call(*Types, "[method]incoming-request.method", {Self});
  ASSERT_TRUE(M);
  EXPECT_EQ(Runtime::Component::Wit<Method>::from((*M)[0]).Kind,
            MethodKind::Put);
  auto Path = call(*Types, "[method]incoming-request.path-with-query", {Self});
  ASSERT_TRUE(Path);
  EXPECT_EQ(
      Runtime::Component::Wit<std::optional<std::string>>::from((*Path)[0]),
      "/items/1");
  auto Auth = call(*Types, "[method]incoming-request.authority", {Self});
  ASSERT_TRUE(Auth);
  EXPECT_EQ(
      Runtime::Component::Wit<std::optional<std::string>>::from((*Auth)[0]),
      "localhost");
  auto Sch = call(*Types, "[method]incoming-request.scheme", {Self});
  ASSERT_TRUE(Sch);
  ASSERT_TRUE(Runtime::Component::Wit<std::optional<Scheme>>::from((*Sch)[0]));
  auto Headers = call(*Types, "[method]incoming-request.headers", {Self});
  ASSERT_TRUE(Headers);
  EXPECT_EQ(
      getField(Runtime::Component::Wit<Runtime::Component::Own<Fields>>::from(
                   (*Headers)[0])
                   .Rep,
               "Content-Type"),
      (std::vector<std::string>{"text/plain"}));
  auto Consumed = call(*Types, "[method]incoming-request.consume", {Self});
  ASSERT_TRUE(Consumed);
  auto InBody = Runtime::Component::Wit<
      Expected<Runtime::Component::Own<IncomingBody>,
               Runtime::Component::WitUnit>>::from((*Consumed)[0]);
  ASSERT_TRUE(InBody);
  auto Twice = call(*Types, "[method]incoming-request.consume", {Self});
  ASSERT_TRUE(Twice);
  EXPECT_FALSE((Runtime::Component::Wit<
                Expected<Runtime::Component::Own<IncomingBody>,
                         Runtime::Component::WitUnit>>::from((*Twice)[0])));
  auto Stream = call(
      *Types, "[method]incoming-body.stream",
      {Runtime::Component::Wit<Runtime::Component::Borrow<IncomingBody>>::into(
          Runtime::Component::Borrow<IncomingBody>{InBody->Rep})});
  ASSERT_TRUE(Stream);
  auto In = Runtime::Component::Wit<
      Expected<Runtime::Component::Own<InputStream>,
               Runtime::Component::WitUnit>>::from((*Stream)[0]);
  ASSERT_TRUE(In);
  EXPECT_EQ(readAll(In->Rep), "payload");
  // A body is finished once its stream is gone: before that is a trap.
  auto FinishIncoming = [this, &InBody]() {
    return call(
        *Types, "[static]incoming-body.finish",
        {Runtime::Component::Wit<Runtime::Component::Own<IncomingBody>>::into(
            Runtime::Component::Own<IncomingBody>{InBody->Rep})});
  };
  EXPECT_FALSE(FinishIncoming());
  Io->getInputs().remove(In->Rep);
  auto Finished = FinishIncoming();
  ASSERT_TRUE(Finished);
  auto NoTrailers = call(
      *Types, "[method]future-trailers.get",
      {Runtime::Component::Wit<Runtime::Component::Borrow<
          FutureTrailers>>::into(Runtime::Component::Borrow<FutureTrailers>{
          Runtime::Component::Wit<
              Runtime::Component::Own<FutureTrailers>>::from((*Finished)[0])
              .Rep})});
  ASSERT_TRUE(NoTrailers);
  auto Got = Runtime::Component::
      Wit<FutureResult<std::optional<Runtime::Component::Own<Fields>>>>::from(
          (*NoTrailers)[0]);
  ASSERT_TRUE(Got);
  ASSERT_TRUE(*Got);
  ASSERT_TRUE(**Got);
  EXPECT_FALSE(***Got);

  const uint64_t F = newFields();
  ASSERT_TRUE(setField(F, "X-Answer", "42"));
  auto Resp =
      call(*Types, "[constructor]outgoing-response",
           {Runtime::Component::Wit<Runtime::Component::Own<Fields>>::into(
               Runtime::Component::Own<Fields>{F})});
  ASSERT_TRUE(Resp);
  const uint64_t RespRep =
      Runtime::Component::Wit<Runtime::Component::Own<OutgoingResponse>>::from(
          (*Resp)[0])
          .Rep;
  auto RespSelf =
      Runtime::Component::Wit<Runtime::Component::Borrow<OutgoingResponse>>::
          into(Runtime::Component::Borrow<OutgoingResponse>{RespRep});
  auto SetStatus = call(*Types, "[method]outgoing-response.set-status-code",
                        {RespSelf, ComponentValVariant{uint16_t(201)}});
  ASSERT_TRUE(SetStatus);
  EXPECT_TRUE((Runtime::Component::Wit<
               Expected<Runtime::Component::WitUnit,
                        Runtime::Component::WitUnit>>::from((*SetStatus)[0])));
  auto Body = call(*Types, "[method]outgoing-response.body", {RespSelf});
  ASSERT_TRUE(Body);
  auto OutBody = Runtime::Component::Wit<
      Expected<Runtime::Component::Own<OutgoingBody>,
               Runtime::Component::WitUnit>>::from((*Body)[0]);
  ASSERT_TRUE(OutBody);
  auto Write = call(
      *Types, "[method]outgoing-body.write",
      {Runtime::Component::Wit<Runtime::Component::Borrow<OutgoingBody>>::into(
          Runtime::Component::Borrow<OutgoingBody>{OutBody->Rep})});
  ASSERT_TRUE(Write);
  auto Out = Runtime::Component::Wit<
      Expected<Runtime::Component::Own<OutputStream>,
               Runtime::Component::WitUnit>>::from((*Write)[0]);
  ASSERT_TRUE(Out);
  writeAll(Out->Rep, "pong");
  const uint64_t T = newFields();
  ASSERT_TRUE(setField(T, "X-Checksum", "abc"));
  auto FinishOutgoing = [this, &OutBody](
                            std::optional<Runtime::Component::Own<Fields>>
                                Last) {
    return call(
        *Types, "[static]outgoing-body.finish",
        {Runtime::Component::Wit<Runtime::Component::Own<OutgoingBody>>::into(
             Runtime::Component::Own<OutgoingBody>{OutBody->Rep}),
         Runtime::Component::Wit<std::optional<
             Runtime::Component::Own<Fields>>>::into(std::move(Last))});
  };
  EXPECT_FALSE(FinishOutgoing(std::nullopt));
  Io->getOutputs().remove(Out->Rep);
  auto Finish = FinishOutgoing(Runtime::Component::Own<Fields>{T});
  ASSERT_TRUE(Finish);
  EXPECT_TRUE(
      Runtime::Component::Wit<HttpResult<Runtime::Component::WitUnit>>::from(
          (*Finish)[0]));
  auto Set = call(
      *Types, "[static]response-outparam.set",
      {Runtime::Component::Wit<Runtime::Component::Own<ResponseOutparam>>::into(
           Runtime::Component::Own<ResponseOutparam>{ParamRep}),
       Runtime::Component::
           Wit<HttpResult<Runtime::Component::Own<OutgoingResponse>>>::into(
               HttpResult<Runtime::Component::Own<OutgoingResponse>>(
                   Runtime::Component::Own<OutgoingResponse>{RespRep}))});
  ASSERT_TRUE(Set);
  auto Param = Http->Outparams.remove(ParamRep);
  ASSERT_TRUE(Param);
  ASSERT_TRUE(Param->Response);
  ASSERT_TRUE(*Param->Response);
  const auto &Response = **Param->Response;
  EXPECT_EQ(Response.StatusCode, 201u);
  EXPECT_EQ(Response.Headers.getFirst("x-answer"), "42");
  auto Sent = Http->OutgoingBodies.remove(Response.BodyRep);
  ASSERT_TRUE(Sent);
  EXPECT_EQ(getText(Sent->Data), "pong");
  EXPECT_TRUE(Sent->IsFinished);
  ASSERT_TRUE(Sent->Trailers);
  EXPECT_EQ(Sent->Trailers->getFirst("x-checksum"), "abc");
  EXPECT_EQ(Http->Outparams.size(), 0u);
  EXPECT_EQ(Http->OutgoingBodies.size(), 0u);
}

} // namespace
