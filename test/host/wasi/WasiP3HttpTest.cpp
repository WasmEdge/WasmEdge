// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright The WasmEdge Authors

//===-- test/host/wasi/WasiP3HttpTest.cpp - wasi:http 0.3.3 host ----------===//

#include "common/component_variant.h"
#include "host/wasi/p3/http.h"
#include "hostcall.h"
#include "runtime/component/wit.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace {

using namespace WasmEdge;
using namespace Host::WasiComponent;
using namespace Host::WasiP3;
using HostTest::call;

std::vector<uint8_t> bytes(std::string_view S) {
  return std::vector<uint8_t>(S.begin(), S.end());
}

class WasiP3HttpTest : public testing::Test {
protected:
  void SetUp() override {
    Http = std::make_unique<HttpHost>();
    Insts = newHttpInstances(*Http);
    Types = Insts[0].get();
    Client = Insts[1].get();
    Handler = Insts[2].get();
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
  Expected<Runtime::Component::WitUnit, Host::WasiP3::HeaderError>
  setField(uint64_t Rep, std::string_view Name, std::string_view Value) {
    auto Res =
        call(*Types, "[method]fields.set",
             {fields(Rep), str(Name),
              Runtime::Component::Wit<std::vector<std::vector<uint8_t>>>::into(
                  {bytes(Value)})});
    EXPECT_TRUE(Res);
    return Runtime::Component::Wit<
        Expected<Runtime::Component::WitUnit,
                 Host::WasiP3::HeaderError>>::from((*Res)[0]);
  }

  std::unique_ptr<HttpHost> Http;
  std::vector<std::unique_ptr<Runtime::Instance::ComponentInstance>> Insts;
  Runtime::Instance::ComponentInstance *Types = nullptr;
  Runtime::Instance::ComponentInstance *Client = nullptr;
  Runtime::Instance::ComponentInstance *Handler = nullptr;
};

TEST_F(WasiP3HttpTest, InstancesAndTypes) {
  ASSERT_EQ(Insts.size(), 3u);
  EXPECT_EQ(Types->getComponentName(), "wasi:http/types@0.3.3");
  EXPECT_EQ(Client->getComponentName(), "wasi:http/client@0.3.3");
  EXPECT_EQ(Handler->getComponentName(), "wasi:http/handler@0.3.3");
  EXPECT_EQ(Types->findTypeResource("headers"),
            Types->findTypeResource("fields"));
  EXPECT_EQ(Client->findTypeResource("request"), Http->RequestType);
  EXPECT_EQ(Client->findTypeResource("response"), Http->ResponseType);
  const auto *Err = Types->findType("header-error");
  ASSERT_NE(Err, nullptr);
  ASSERT_TRUE(Err->getDefValType().isVariantTy());
  const auto &Cases = Err->getDefValType().getVariant().Cases;
  ASSERT_EQ(Cases.size(), 5u);
  EXPECT_EQ(Cases[3].first, "size-exceeded");
  EXPECT_EQ(Cases[4].first, "other");
  const auto *SetPath =
      Types->findFunction("[method]request.set-path-with-query");
  ASSERT_NE(SetPath, nullptr);
  EXPECT_EQ(SetPath->getFuncType().getParamList()[1].getLabel(),
            "path-with-query");
  const auto *SetAuthority =
      Types->findFunction("[method]request.set-authority");
  ASSERT_NE(SetAuthority, nullptr);
  EXPECT_EQ(SetAuthority->getFuncType().getParamList()[1].getLabel(),
            "authority");
  const auto *Send = Client->findFunction("send");
  ASSERT_NE(Send, nullptr);
  EXPECT_TRUE(Send->getFuncType().isAsync());
  EXPECT_EQ(Handler->findTypeResource("request"), Http->RequestType);
  EXPECT_EQ(Handler->findTypeResource("response"), Http->ResponseType);
  EXPECT_NE(Handler->findType("error-code"), nullptr);
  const auto *Handle = Handler->findFunction("handle");
  ASSERT_NE(Handle, nullptr);
  EXPECT_TRUE(Handle->getFuncType().isAsync());
  EXPECT_EQ(Handle->getFuncType().getParamList()[0].getLabel(), "request");
  EXPECT_NE(Types->findFunction("[static]request.consume-body"), nullptr);
  EXPECT_NE(Types->findFunction("[method]fields.get-and-delete"), nullptr);
}

TEST_F(WasiP3HttpTest, FieldsAndOptions) {
  const uint64_t F = newFields();
  ASSERT_TRUE(setField(F, "Accept", "text/plain"));
  auto Forbidden = setField(F, "Transfer-Encoding", "chunked");
  ASSERT_FALSE(Forbidden);
  EXPECT_EQ(Forbidden.error(), Host::WasiP3::HeaderError::Forbidden);
  auto Taken =
      call(*Types, "[method]fields.get-and-delete", {fields(F), str("accept")});
  ASSERT_TRUE(Taken);
  auto Values = Runtime::Component::Wit<
      Expected<std::vector<std::vector<uint8_t>>,
               Host::WasiP3::HeaderError>>::from((*Taken)[0]);
  ASSERT_TRUE(Values);
  ASSERT_EQ(Values->size(), 1u);
  EXPECT_EQ((*Values)[0], bytes("text/plain"));
  auto All = call(*Types, "[method]fields.copy-all", {fields(F)});
  ASSERT_TRUE(All);
  EXPECT_TRUE(
      (Runtime::Component::Wit<std::vector<
           std::tuple<std::string, std::vector<uint8_t>>>>::from((*All)[0]))
          .empty());

  // A name keeps its first spelling, and any spelling finds its values in
  // order.
  auto GetValues = [this](uint64_t Rep, std::string_view Name) {
    auto Res = call(*Types, "[method]fields.get", {fields(Rep), str(Name)});
    EXPECT_TRUE(Res);
    return Runtime::Component::Wit<std::vector<std::vector<uint8_t>>>::from(
        (*Res)[0]);
  };
  const uint64_t M = newFields();
  ASSERT_TRUE(setField(M, "X-Test-Mixed", "AbC-Case"));
  auto Original = call(*Types, "[method]fields.copy-all", {fields(M)});
  ASSERT_TRUE(Original);
  EXPECT_EQ((Runtime::Component::Wit<std::vector<std::tuple<
                 std::string, std::vector<uint8_t>>>>::from((*Original)[0])),
            (std::vector<std::tuple<std::string, std::vector<uint8_t>>>{
                {"X-Test-Mixed", bytes("AbC-Case")}}));
  auto Appended =
      call(*Types, "[method]fields.append",
           {fields(M), str("x-TEST-mIXED"),
            Runtime::Component::Wit<std::vector<uint8_t>>::into(bytes("dEf"))});
  ASSERT_TRUE(Appended);
  EXPECT_TRUE((Runtime::Component::Wit<
               Expected<Runtime::Component::WitUnit,
                        Host::WasiP3::HeaderError>>::from((*Appended)[0])));
  EXPECT_EQ(
      GetValues(M, "X-TEST-MIXED"),
      (std::vector<std::vector<uint8_t>>{bytes("AbC-Case"), bytes("dEf")}));
  auto Joined = call(*Types, "[method]fields.copy-all", {fields(M)});
  ASSERT_TRUE(Joined);
  EXPECT_EQ(
      (Runtime::Component::Wit<std::vector<
           std::tuple<std::string, std::vector<uint8_t>>>>::from((*Joined)[0])),
      (std::vector<std::tuple<std::string, std::vector<uint8_t>>>{
          {"X-Test-Mixed", bytes("AbC-Case")},
          {"X-Test-Mixed", bytes("dEf")}}));
  // `set` replaces every value of the name, and `delete` leaves none.
  auto Replaced =
      call(*Types, "[method]fields.set",
           {fields(M), str("x-TEST-mIXED"),
            Runtime::Component::Wit<std::vector<std::vector<uint8_t>>>::into(
                {bytes("nEw"), bytes("QrS")})});
  ASSERT_TRUE(Replaced);
  EXPECT_TRUE((Runtime::Component::Wit<
               Expected<Runtime::Component::WitUnit,
                        Host::WasiP3::HeaderError>>::from((*Replaced)[0])));
  EXPECT_EQ(GetValues(M, "X-Test-Mixed"),
            (std::vector<std::vector<uint8_t>>{bytes("nEw"), bytes("QrS")}));
  auto Renamed = call(*Types, "[method]fields.copy-all", {fields(M)});
  ASSERT_TRUE(Renamed);
  EXPECT_EQ(
      (Runtime::Component::Wit<std::vector<std::tuple<
           std::string, std::vector<uint8_t>>>>::from((*Renamed)[0])),
      (std::vector<std::tuple<std::string, std::vector<uint8_t>>>{
          {"x-TEST-mIXED", bytes("nEw")}, {"x-TEST-mIXED", bytes("QrS")}}));
  auto Deleted =
      call(*Types, "[method]fields.delete", {fields(M), str("x-test-mixed")});
  ASSERT_TRUE(Deleted);
  EXPECT_TRUE((Runtime::Component::Wit<
               Expected<Runtime::Component::WitUnit,
                        Host::WasiP3::HeaderError>>::from((*Deleted)[0])));
  EXPECT_TRUE(GetValues(M, "X-Test-Mixed").empty());

  // A forbidden name is told before a value that is no value.
  auto Both = setField(M, "Host", "a\r\nb");
  ASSERT_FALSE(Both);
  EXPECT_EQ(Both.error(), Host::WasiP3::HeaderError::Forbidden);

  // A content-length is one decimal number that fits 64 bits, given once.
  for (std::string_view Length :
       {"abc", "+5", "", "5 ", "99999999999999999999"}) {
    auto NoNumber = setField(M, "Content-Length", Length);
    ASSERT_FALSE(NoNumber) << Length;
    EXPECT_EQ(NoNumber.error(), Host::WasiP3::HeaderError::InvalidSyntax)
        << Length;
  }
  ASSERT_TRUE(setField(M, "Content-Length", "5"));
  auto Second =
      call(*Types, "[method]fields.append",
           {fields(M), str("content-length"),
            Runtime::Component::Wit<std::vector<uint8_t>>::into(bytes("5"))});
  ASSERT_TRUE(Second);
  auto SecondLength = Runtime::Component::Wit<
      Expected<Runtime::Component::WitUnit,
               Host::WasiP3::HeaderError>>::from((*Second)[0]);
  ASSERT_FALSE(SecondLength);
  EXPECT_EQ(SecondLength.error(), Host::WasiP3::HeaderError::InvalidSyntax);
  auto Twice =
      call(*Types, "[method]fields.set",
           {fields(M), str("Content-Length"),
            Runtime::Component::Wit<std::vector<std::vector<uint8_t>>>::into(
                {bytes("5"), bytes("5")})});
  ASSERT_TRUE(Twice);
  auto TwoLengths = Runtime::Component::Wit<
      Expected<Runtime::Component::WitUnit,
               Host::WasiP3::HeaderError>>::from((*Twice)[0]);
  ASSERT_FALSE(TwoLengths);
  EXPECT_EQ(TwoLengths.error(), Host::WasiP3::HeaderError::InvalidSyntax);
  EXPECT_EQ(GetValues(M, "content-length"),
            (std::vector<std::vector<uint8_t>>{bytes("5")}));

  // A fields holds a bounded number of bytes, and a value that replaces a
  // larger one fits.
  const uint64_t Large = newFields();
  ASSERT_TRUE(setField(Large, "X-Large", std::string(100000, 'a')));
  EXPECT_TRUE(setField(Large, "X-Large", std::string(120000, 'b')));
  auto More = call(*Types, "[method]fields.append",
                   {fields(Large), str("X-More"),
                    Runtime::Component::Wit<std::vector<uint8_t>>::into(
                        bytes(std::string(20000, 'c')))});
  ASSERT_TRUE(More);
  auto TooLarge = Runtime::Component::Wit<
      Expected<Runtime::Component::WitUnit,
               Host::WasiP3::HeaderError>>::from((*More)[0]);
  ASSERT_FALSE(TooLarge);
  EXPECT_EQ(TooLarge.error(), Host::WasiP3::HeaderError::SizeExceeded);
  auto Whole = setField(Large, "X-Whole", std::string(140000, 'd'));
  ASSERT_FALSE(Whole);
  EXPECT_EQ(Whole.error(), Host::WasiP3::HeaderError::SizeExceeded);
  EXPECT_TRUE(GetValues(Large, "X-More").empty());

  auto Opt = call(*Types, "[constructor]request-options", {});
  ASSERT_TRUE(Opt);
  const uint64_t O =
      Runtime::Component::Wit<Runtime::Component::Own<RequestOptions>>::from(
          (*Opt)[0])
          .Rep;
  auto OptSelf =
      Runtime::Component::Wit<Runtime::Component::Borrow<RequestOptions>>::into(
          Runtime::Component::Borrow<RequestOptions>{O});
  auto Set =
      call(*Types, "[method]request-options.set-connect-timeout",
           {OptSelf, Runtime::Component::Wit<std::optional<uint64_t>>::into(
                         std::optional<uint64_t>(5000))});
  ASSERT_TRUE(Set);
  EXPECT_TRUE((
      Runtime::Component::Wit<Expected<Runtime::Component::WitUnit,
                                       RequestOptionsError>>::from((*Set)[0])));
  auto Get =
      call(*Types, "[method]request-options.get-connect-timeout", {OptSelf});
  ASSERT_TRUE(Get);
  EXPECT_EQ(Runtime::Component::Wit<std::optional<uint64_t>>::from((*Get)[0]),
            5000u);
  auto Clone = call(*Types, "[method]request-options.clone", {OptSelf});
  ASSERT_TRUE(Clone);
  const uint64_t C =
      Runtime::Component::Wit<Runtime::Component::Own<RequestOptions>>::from(
          (*Clone)[0])
          .Rep;
  EXPECT_NE(C, O);
  auto Get2 = call(
      *Types, "[method]request-options.get-connect-timeout",
      {Runtime::Component::Wit<Runtime::Component::Borrow<RequestOptions>>::
           into(Runtime::Component::Borrow<RequestOptions>{C})});
  ASSERT_TRUE(Get2);
  EXPECT_EQ(Runtime::Component::Wit<std::optional<uint64_t>>::from((*Get2)[0]),
            5000u);

  // Options attached to a request are immutable.
  Http->RequestOptionsTable.get(O)->IsImmutable = true;
  auto Frozen =
      call(*Types, "[method]request-options.set-first-byte-timeout",
           {OptSelf, Runtime::Component::Wit<std::optional<uint64_t>>::into(
                         std::optional<uint64_t>(1))});
  ASSERT_TRUE(Frozen);
  auto Status = Runtime::Component::
      Wit<Expected<Runtime::Component::WitUnit, RequestOptionsError>>::from(
          (*Frozen)[0]);
  ASSERT_FALSE(Status);
  EXPECT_EQ(Status.error(), RequestOptionsError::Immutable);
}

TEST_F(WasiP3HttpTest, RequestAndResponseFields) {
  auto R = std::make_unique<Request>();
  R->Headers.Entries.emplace_back("x-a", bytes("1"));
  R->Options = RequestOptions{};
  R->Options->ConnectTimeout = 7;
  R->Options->IsImmutable = true;
  const uint64_t Rep = Http->Requests.add(std::move(R));
  auto Self =
      Runtime::Component::Wit<Runtime::Component::Borrow<Request>>::into(
          Runtime::Component::Borrow<Request>{Rep});
  Method Put;
  Put.Kind = MethodKind::Put;
  auto SetM =
      call(*Types, "[method]request.set-method",
           {Self, Runtime::Component::Wit<Method>::into(std::move(Put))});
  ASSERT_TRUE(SetM);
  auto GetM = call(*Types, "[method]request.get-method", {Self});
  ASSERT_TRUE(GetM);
  EXPECT_EQ(Runtime::Component::Wit<Method>::from((*GetM)[0]).Kind,
            MethodKind::Put);
  Method Bad;
  Bad.Kind = MethodKind::Other;
  Bad.Name = "no space";
  auto SetBad =
      call(*Types, "[method]request.set-method",
           {Self, Runtime::Component::Wit<Method>::into(std::move(Bad))});
  ASSERT_TRUE(SetBad);
  EXPECT_FALSE((Runtime::Component::Wit<
                Expected<Runtime::Component::WitUnit,
                         Runtime::Component::WitUnit>>::from((*SetBad)[0])));
  // A standard method or scheme under its own name is that method or scheme.
  Method Named;
  Named.Kind = MethodKind::Other;
  Named.Name = "DELETE";
  ASSERT_TRUE(
      call(*Types, "[method]request.set-method",
           {Self, Runtime::Component::Wit<Method>::into(std::move(Named))}));
  auto GetNamed = call(*Types, "[method]request.get-method", {Self});
  ASSERT_TRUE(GetNamed);
  EXPECT_EQ(Runtime::Component::Wit<Method>::from((*GetNamed)[0]).Kind,
            MethodKind::Delete);
  Scheme Spelled;
  Spelled.Kind = SchemeKind::Other;
  Spelled.Name = "http";
  ASSERT_TRUE(call(*Types, "[method]request.set-scheme",
                   {Self, Runtime::Component::Wit<std::optional<Scheme>>::into(
                              std::optional<Scheme>(Spelled))}));
  auto GetSpelled = call(*Types, "[method]request.get-scheme", {Self});
  ASSERT_TRUE(GetSpelled);
  auto Plain =
      Runtime::Component::Wit<std::optional<Scheme>>::from((*GetSpelled)[0]);
  ASSERT_TRUE(Plain);
  EXPECT_EQ(Plain->Kind, SchemeKind::Http);
  // A target starts at the root or at the query, and an empty one is the root.
  for (const auto &[Target, Got] :
       std::vector<std::pair<std::string, std::optional<std::string>>>{
           {"/a?b", "/a?b"},
           {"?b", "?b"},
           {"/\xC3\xA9", "/\xC3\xA9"},
           {"", "/"},
           {"a/b", std::nullopt},
           {"http://example.com", std::nullopt},
           {"/a b", std::nullopt},
           {"/<", std::nullopt}}) {
    auto SetP =
        call(*Types, "[method]request.set-path-with-query",
             {Self, Runtime::Component::Wit<std::optional<std::string>>::into(
                        std::string(Target))});
    ASSERT_TRUE(SetP) << Target;
    EXPECT_EQ(static_cast<bool>(
                  Runtime::Component::Wit<
                      Expected<Runtime::Component::WitUnit,
                               Runtime::Component::WitUnit>>::from((*SetP)[0])),
              Got.has_value())
        << Target;
    if (Got) {
      auto GetP = call(*Types, "[method]request.get-path-with-query", {Self});
      ASSERT_TRUE(GetP) << Target;
      EXPECT_EQ(
          Runtime::Component::Wit<std::optional<std::string>>::from((*GetP)[0]),
          Got)
          << Target;
    }
  }
  // An authority names a host, with a port and a user when they are given;
  // brackets hold an IPv6 address, and a host holds no escape.
  for (const auto &[Text, IsValid] : std::vector<std::pair<std::string, bool>>{
           {"user:pw%20@localhost:80", true},
           {"1.2.3.4", true},
           {"@@", false},
           {"@:", false},
           {":@", false},
           {"#", false},
           {"localhost:what", false},
           {"[", false},
           {"[]", false},
           {"[::1]:8080", true},
           {"[2001:db8::1]", true},
           {"[example.com]:80", false},
           {"[1.2.3.4]", false},
           {"exa%6dple.com", false}}) {
    auto Host =
        call(*Types, "[method]request.set-authority",
             {Self, Runtime::Component::Wit<std::optional<std::string>>::into(
                        std::string(Text))});
    ASSERT_TRUE(Host) << Text;
    EXPECT_EQ(static_cast<bool>(
                  Runtime::Component::Wit<
                      Expected<Runtime::Component::WitUnit,
                               Runtime::Component::WitUnit>>::from((*Host)[0])),
              IsValid)
        << Text;
  }
  auto SetA =
      call(*Types, "[method]request.set-authority",
           {Self, Runtime::Component::Wit<std::optional<std::string>>::into(
                      std::string("example.com:8080"))});
  ASSERT_TRUE(SetA);
  auto GetA = call(*Types, "[method]request.get-authority", {Self});
  ASSERT_TRUE(GetA);
  EXPECT_EQ(
      Runtime::Component::Wit<std::optional<std::string>>::from((*GetA)[0]),
      "example.com:8080");
  Scheme Https;
  Https.Kind = SchemeKind::Https;
  auto SetS = call(*Types, "[method]request.set-scheme",
                   {Self, Runtime::Component::Wit<std::optional<Scheme>>::into(
                              std::optional<Scheme>(Https))});
  ASSERT_TRUE(SetS);
  auto GetS = call(*Types, "[method]request.get-scheme", {Self});
  ASSERT_TRUE(GetS);
  auto S = Runtime::Component::Wit<std::optional<Scheme>>::from((*GetS)[0]);
  ASSERT_TRUE(S);
  EXPECT_EQ(S->Kind, SchemeKind::Https);
  auto Opts = call(*Types, "[method]request.get-options", {Self});
  ASSERT_TRUE(Opts);
  auto O = Runtime::Component::Wit<
      std::optional<Runtime::Component::Own<RequestOptions>>>::from((*Opts)[0]);
  ASSERT_TRUE(O);
  auto Timeout = call(
      *Types, "[method]request-options.get-connect-timeout",
      {Runtime::Component::Wit<Runtime::Component::Borrow<RequestOptions>>::
           into(Runtime::Component::Borrow<RequestOptions>{O->Rep})});
  ASSERT_TRUE(Timeout);
  EXPECT_EQ(
      Runtime::Component::Wit<std::optional<uint64_t>>::from((*Timeout)[0]),
      7u);
  auto H = call(*Types, "[method]request.get-headers", {Self});
  ASSERT_TRUE(H);
  const uint64_t HRep =
      Runtime::Component::Wit<Runtime::Component::Own<Fields>>::from((*H)[0])
          .Rep;
  auto Frozen = setField(HRep, "x-b", "2");
  ASSERT_FALSE(Frozen);
  EXPECT_EQ(Frozen.error(), Host::WasiP3::HeaderError::Immutable);

  const uint64_t RespRep = Http->Responses.add(std::make_unique<Response>());
  auto RespSelf =
      Runtime::Component::Wit<Runtime::Component::Borrow<Response>>::into(
          Runtime::Component::Borrow<Response>{RespRep});
  auto SetStatus = call(*Types, "[method]response.set-status-code",
                        {RespSelf, ComponentValVariant{uint16_t(404)}});
  ASSERT_TRUE(SetStatus);
  auto GetStatus = call(*Types, "[method]response.get-status-code", {RespSelf});
  ASSERT_TRUE(GetStatus);
  EXPECT_EQ(std::get<uint16_t>((*GetStatus)[0]), 404u);
  auto BadStatus = call(*Types, "[method]response.set-status-code",
                        {RespSelf, ComponentValVariant{uint16_t(42)}});
  ASSERT_TRUE(BadStatus);
  EXPECT_FALSE((Runtime::Component::Wit<
                Expected<Runtime::Component::WitUnit,
                         Runtime::Component::WitUnit>>::from((*BadStatus)[0])));
}

} // namespace
